#pragma once

#include <array>

#include "D3D12GuestPages.h"
#include "D3D12TileDma.h"
#include "Emu/Memory/vm_locking.h"
#include "Emu/RSX/Common/surface_row_span.hpp"
#include "Emu/RSX/Common/tiled_dma_copy.hpp"
#include "Emu/RSX/NV47/FW/context.h"
#include "Emu/RSX/Core/RSXReservationLock.hpp"

namespace d3d12
{
	struct tile_transfer_run
	{
		u32 address = 0; // physical guest EA
		u32 packed = 0; // byte offset in dense linear payload
		u32 length = 0;
	};

	struct tile_transfer_plan
	{
		rsx::contiguous_tile_mapping tile;
		std::vector<tile_transfer_run> physical_runs;
		u32 packed_bytes = 0;
		utils::address_range32 logical_range;
		u32 word = 0;
		u32 io_offset = 0; // original RSX IO identity, never inferred from an EA alone
		u32 row_bytes = 0, rows = 0;
	};

	inline bool tile_transfer_matches_io(const rsx::contiguous_tile_mapping& tile,
		u32 io_offset, const utils::address_range32& ea_range)
	{
		return ea_range.valid() && io_offset >= tile.descriptor.offset &&
			ea_range.start >= tile.base_address &&
			io_offset - tile.descriptor.offset == ea_range.start - tile.base_address &&
			u64(io_offset) + ea_range.length() <= u64(tile.descriptor.offset) + tile.descriptor.size;
	}

	enum class tile_transfer_intent
	{
		ordinary,
		reference_c32_2x1_texture_read,
	};

	// Geometry only: do not read VM or grant writeback authority.
	// Until publication is wired up, callers must retain the existing
	// tiled-surface guard. Revalidate the mapping and guard its pages
	// throughout the eventual transfer.
	inline std::optional<tile_transfer_plan> plan_tile_transfer(const rsx::fw_device_state& fw,
		u32 io_offset, u32 address, rsx::surface_row_span grid, u32 bpp,
		tile_transfer_intent intent = tile_transfer_intent::ordinary)
	{
		constexpr u32 max_texels = 4 * 1024 * 1024;
		constexpr usz max_runs = 256 * 1024;
		constexpr u32 page_mask = 4095;
		if (!grid.valid() || (bpp != 2 && bpp != 4) || grid.row_bytes % bpp ||
			grid.packed_bytes() > u64(max_texels) * bpp ||
			grid.occupied_bytes() > UINT32_MAX || u64(address) + grid.occupied_bytes() > (1ull << 32))
			return {};
		const auto range = utils::address_range32::start_length(address, static_cast<u32>(grid.occupied_bytes()));
		const auto mapping = fw.read_tile_mapping().find_contiguous_main_tile(range);
		if (!mapping || mapping->descriptor.pitch != grid.pitch ||
			!tile_transfer_matches_io(*mapping, io_offset, range))
			return {};
		const auto& tile = mapping->descriptor;
		// The supplied Vulkan texture detiler passes pitch/bank/word size
		// without compression parameters. The shared software C32_2X1
		// branch likewise does not change the row payload. Limit this
		// compatibility interpretation to opt-in 32-bit texture gathers;
		// it is not a decoder for compressed GPU render-target storage.
		if (tile.comp != gcm::CELL_GCM_COMPMODE_DISABLED &&
			(intent != tile_transfer_intent::reference_c32_2x1_texture_read ||
			 bpp != 4 || tile.comp != gcm::CELL_GCM_COMPMODE_C32_2X1))
			return {};
		const auto [prime, factor] = rsx::tiled_dma_pitch_factors(tile.pitch);
		const rsx::detiler_config config{prime, factor, prime * factor, mapping->base_address,
			tile.size, address - mapping->base_address, 0, tile.pitch, tile.bank,
			grid.row_bytes / bpp, grid.rows, grid.row_bytes, bpp};

		tile_transfer_plan plan{*mapping, {}, static_cast<u32>(grid.packed_bytes()), range, bpp, io_offset, grid.row_bytes, grid.rows};
		for (u32 y = 0; y < grid.rows; ++y)
			for (u32 x = 0; x < config.image_width; ++x)
			{
				rsx::tiled_dma_texel_offsets offsets;
				if (!rsx::plan_tiled_dma_texel(y, x, config, tile.size, plan.packed_bytes, offsets))
					return {};
				const u32 ea = mapping->base_address + offsets.tiled;
				if ((ea & page_mask) + bpp > page_mask + 1)
					return {};
				if (!plan.physical_runs.empty())
				{
					auto& prev = plan.physical_runs.back();
					if (u64(prev.address) + prev.length == ea && prev.packed + prev.length == offsets.linear &&
						(prev.address & ~page_mask) == (ea & ~page_mask))
					{
						prev.length += bpp;
						continue;
					}
				}
				if (plan.physical_runs.size() == max_runs)
					return {};
				plan.physical_runs.push_back({ea, offsets.linear, bpp});
			}

		std::sort(plan.physical_runs.begin(), plan.physical_runs.end(),
			[](const auto& a, const auto& b) { return a.address < b.address; });
		u64 end = 0;
		for (const auto& run : plan.physical_runs)
		{
			if (run.address < end)
				return {}; // no two logical lanes may claim one physical byte
			end = u64(run.address) + run.length;
		}
		return plan;
	}

	struct adjacent_tile_transfer_plan
	{
		static constexpr usz max_tiles = 4;
		std::array<std::optional<tile_transfer_plan>, max_tiles> parts{};
		usz count = 0;
		u32 base = 0;
		u64 envelope_size = 0;
		bool contiguous_ea = true;
	};

	// Geometry only. Separately validate the complete envelopes under
	// VM and firmware guards before accessing any guest bytes.
	inline std::optional<adjacent_tile_transfer_plan> plan_adjacent_tile_transfer(
		const rsx::fw_device_state& fw, u32 io_offset, u32 address,
		rsx::surface_row_span grid, u32 word, bool allow_noncontiguous_ea)
	{
		constexpr u64 max_bytes = 32ull * 1024 * 1024;
		if (!grid.valid() || grid.rows < 2 || grid.packed_bytes() > max_bytes || grid.occupied_bytes() > max_bytes)
			return {};
		adjacent_tile_transfer_plan result{};
		auto& plans = result.parts;
		auto& count = result.count;
		u32 remaining = grid.rows;
		auto& base = result.base;
		u64 end = 0, packed_size = 0;
		auto& envelope_size = result.envelope_size;
		auto& contiguous_ea = result.contiguous_ea;
		while (remaining)
		{
			if (count == plans.size())
				return {};
			const auto tile = [&]() -> std::optional<rsx::contiguous_tile_mapping>
			{
				const auto mapping = fw.read_tile_mapping();
				if (count && allow_noncontiguous_ea)
					return mapping.find_contiguous_main_tile_at_io_start(io_offset);
				if (u64(address) + grid.row_bytes > rsx::constants::local_mem_base)
					return {};
				return mapping.find_contiguous_main_tile(utils::address_range32::start_length(address, grid.row_bytes));
			}();
			if (!tile || (count && tile->descriptor.offset != io_offset))
				return {};
			if (count && allow_noncontiguous_ea)
				address = tile->base_address;
			if (count)
				contiguous_ea &= tile->base_address == end;
			else
				base = tile->base_address;
			const u64 tile_end = u64(tile->base_address) + tile->descriptor.size;
			envelope_size += tile->descriptor.size;
			if (tile_end <= address || tile_end > rsx::constants::local_mem_base ||
				envelope_size > max_bytes || (!contiguous_ea && !allow_noncontiguous_ea))
				return {};
			for (usz i = 0; i < count; ++i)
			{
				const auto& previous = plans[i]->tile;
				if (previous.slot == tile->slot ||
					(previous.base_address < tile_end &&
					 tile->base_address < u64(previous.base_address) + previous.descriptor.size))
					return {};
			}
			const u64 available = tile_end - address;
			u32 rows = remaining;
			if (rsx::surface_row_span{grid.pitch, grid.row_bytes, rows}.occupied_bytes() > available)
			{
				// The boundary between descriptors must fall between whole logical rows.
				if (available % grid.pitch || u64(io_offset) + available > UINT32_MAX)
					return {};
				rows = static_cast<u32>(available / grid.pitch);
				if (!rows || rows >= remaining)
					return {};
			}

			auto plan = plan_tile_transfer(fw, io_offset, address,
				{grid.pitch, grid.row_bytes, rows}, word);
			if (!plan || plan->tile.slot != tile->slot || plan->tile.revision != tile->revision ||
				plan->tile.base_address != tile->base_address ||
				plan->tile.descriptor.size != tile->descriptor.size)
				return {};

			packed_size += plan->packed_bytes;
			plans[count++] = std::move(plan);
			end = tile_end;
			remaining -= rows;
			if (remaining)
			{
				address = static_cast<u32>(end);
				io_offset = static_cast<u32>(u64(io_offset) + available);
			}
		}

		if (count < 2 || packed_size != grid.packed_bytes())
			return {};
		return result;
	}

	// The planner sorts runs by physical EA and keeps them page-local.
	// A watch needs the physical pages, not the dense/logical extent.
	inline std::vector<guest_pages::range> transfer_run_watch_ranges(std::span<const tile_transfer_run> runs)
	{
		constexpr u32 page_size = 4096;
		std::vector<guest_pages::range> pages;
		for (const auto& run : runs)
		{
			const auto page = run.address & ~(page_size - 1);
			if (!pages.empty())
			{
				auto& last = pages.back();
				const u64 end = u64(last.address) + last.size;
				if (page < end)
					continue;
				if (page == end)
				{
					last.size += page_size;
					continue;
				}
			}
			pages.push_back({page, page_size});
		}
		return pages;
	}

	inline std::vector<guest_pages::range> tile_transfer_watch_ranges(const tile_transfer_plan& plan)
	{
		return transfer_run_watch_ranges(plan.physical_runs);
	}

	struct local_linear_transfer_plan
	{
		utils::address_range32 range;
		rsx::surface_row_span grid;
		u32 offset;
		u32 word;
		std::vector<tile_transfer_run> runs;
	};

	// Linear integer ZETA uses the same dense-payload/page-run
	// representation as MAIN, but never invent a tile slot for LOCAL.
	inline std::optional<local_linear_transfer_plan> plan_local_linear_transfer(u32 offset, u32 address,
		rsx::surface_row_span grid, u32 word)
	{
		constexpr u32 max_payload = 8 * 1024 * 1024;
		constexpr u32 max_envelope = 32 * 1024 * 1024;
		if ((word != 2 && word != 4) || !grid.valid() ||
			((address | offset | grid.pitch | grid.row_bytes) & (word - 1)) ||
			grid.packed_bytes() > max_payload || grid.occupied_bytes() > max_envelope ||
			u64(address) + grid.occupied_bytes() > (1ull << 32))
			return {};
		local_linear_transfer_plan plan{
			utils::address_range32::start_length(address, static_cast<u32>(grid.occupied_bytes())), grid, offset, word, {}};
		for (u32 row = 0; row < grid.rows; ++row)
		{
			u32 ea = address + row * grid.pitch, packed = row * grid.row_bytes;
			u32 remaining = grid.row_bytes;
			while (remaining)
			{
				const u32 length = std::min(remaining, 4096u - (ea & 4095u));
				if (plan.runs.size() == 256 * 1024)
					return {};
				plan.runs.push_back({ea, packed, length});
				remaining -= length;
				ea += length;
				packed += length;
			}
		}
		return plan;
	}

	struct tiled_sample_writes
	{
		u8 count;
		u8 mask;
	};

	inline u32 expanded_sample_index(u32 column, u32 row, u32 count)
	{
		return column % 2 + 2 * (row % (count / 2));
	}

	// LOCAL runs retain their row span even with a sparse sample mask.
	// This keeps bookkeeping proportional to rows/pages, not texels.
	inline u32 local_linear_run_sample_bytes(const tile_transfer_run& run, u32 row_bytes, u32 word,
		std::optional<tiled_sample_writes> samples)
	{
		if (!samples)
			return run.length;
		const u32 row = run.packed / row_bytes;
		const u32 column = (run.packed % row_bytes) / word;
		const u32 words = run.length / word;
		const auto enabled = [&](u32 col)
		{
			return !!(samples->mask & (1u << expanded_sample_index(col, row, samples->count)));
		};
		return word * ((words / 2) * (u32(enabled(column)) + u32(enabled(column + 1))) +
			(words % 2 && enabled(column)));
	}

	inline std::optional<std::vector<tile_transfer_run>> local_linear_write_runs(
		const local_linear_transfer_plan& plan, rsx::surface_grid_rect rect, std::optional<tiled_sample_writes> samples)
	{
		if ((plan.word != 2 && plan.word != 4) || !plan.grid.valid() || !rect.width || !rect.height ||
			u64(rect.x) + rect.width > plan.grid.row_bytes / plan.word ||
			u64(rect.y) + rect.height > plan.grid.rows)
			return {};
		if (samples && ((samples->count != 2 && samples->count != 4) || !samples->mask ||
			(samples->mask & ~((1u << samples->count) - 1)) || rect.x % 2 || rect.width % 2 ||
			rect.y % (samples->count / 2) || rect.height % (samples->count / 2)))
			return {};
		std::vector<tile_transfer_run> copies;
		u64 covered = 0;
		for (const auto& run : plan.runs)
		{
			const u32 row = run.packed / plan.grid.row_bytes;
			if (row < rect.y || row >= rect.y + rect.height)
				continue;
			const u32 x = run.packed % plan.grid.row_bytes;
			const u32 begin = std::max(x, rect.x * plan.word);
			const u32 end = std::min(x + run.length, (rect.x + rect.width) * plan.word);
			if (begin < end)
			{
				const u32 offset = begin - x;
				covered += end - begin;
				const tile_transfer_run clipped{run.address + offset, run.packed + offset, end - begin};
				if (local_linear_run_sample_bytes(clipped, plan.grid.row_bytes, plan.word, samples))
					copies.push_back(clipped);
			}
		}
		if (copies.empty() || covered != u64(rect.width) * rect.height * plan.word)
			return {};
		return copies;
	}

	// Compare a subrange to the original backing, using MAIN bucket
	// or LOCAL page indexing. This checks identity, not write authority.
	inline bool linear_backing_revisions_match(const vm::mapped_range_pin& pin,
		const utils::address_range32& range, std::span<const u64> revisions, bool main, u32 address, u32 size)
	{
		const u32 shift = main ? vm::mapped_range_pin::backing_shift : vm::mapped_range_pin::video_backing_shift;
		const u32 page_size = 1u << shift;
		const u64 end = u64(address) + size;
		if (!range.valid() || !size || address < range.start || end > u64(range.end) + 1)
			return false;
		const u32 first_page = range.start >> shift;
		for (u64 cursor = address; cursor < end;)
		{
			const u64 next = std::min(end, (cursor & ~(u64(page_size) - 1)) + page_size);
			const auto index = (cursor >> shift) - first_page;
			u64 revision = 0;
			const auto begin = static_cast<u32>(cursor), length = static_cast<u32>(next - cursor);
			const std::span<u64> output(&revision, 1);
			const bool ok = main ? pin.read_private_backing_revisions(begin, length, output)
				: pin.read_private_video_backing_revisions(begin, length, output);
			if (!ok || index >= revisions.size() || revision != revisions[index])
				return false;
			cursor = next;
		}
		return true;
	}

	struct linear_vm_survivor_spans
	{
		std::array<utils::address_range32, 8> ranges{};
		usz count = 0;
		bool pin_capacity_exceeded = false;
	};

	// Require whole original backing units (MAIN 1 MiB, LOCAL 4 KiB),
	// clipped only at the owner's outer envelope. A 4 KiB-aligned
	// MAIN loss alone cannot prove that the old backing bucket died.
	// Validate even when no surviving byte will be written.
	inline std::optional<linear_vm_survivor_spans> plan_linear_vm_survivor_spans(
		const utils::address_range32& envelope, const rsx::tile_io_invalidations& losses, bool main)
	{
		if (!envelope.valid() || losses.all || losses.count > losses.ranges.size())
			return {};
		const u32 shift = main ? vm::mapped_range_pin::backing_shift : vm::mapped_range_pin::video_backing_shift;
		const u64 mask = (1ull << shift) - 1;
		linear_vm_survivor_spans result{};
		const auto append = [&](u64 begin, u64 end)
		{
			if (begin == end)
				return;
			if (result.count == result.ranges.size())
			{
				result.pin_capacity_exceeded = true;
				return;
			}
			result.ranges[result.count++] = utils::address_range32::start_end(
				static_cast<u32>(begin), static_cast<u32>(end - 1));
		};
		u64 cursor = envelope.start;
		const u64 limit = u64(envelope.end) + 1;
		for (usz i = 0; i < losses.count; ++i)
		{
			const auto& loss = losses.ranges[i];
			const u64 end = u64(loss.end) + 1;
			if (!loss.valid() || loss.start < cursor || end > limit ||
				(loss.start != envelope.start && (loss.start & mask)) ||
				(end != limit && (end & mask)))
				return {};
			append(cursor, loss.start);
			cursor = end;
		}
		append(cursor, limit);
		return result;
	}

	// If the full surviving envelope is too fragmented to pin at once,
	// only pin pages containing selected writes. The caller must first
	// validate the entire loss journal and remove every destroyed run.
	inline std::optional<linear_vm_survivor_spans> plan_linear_publication_write_spans(
		const utils::address_range32& envelope, std::span<const tile_transfer_run> copies, bool main)
	{
		if (!envelope.valid() || copies.empty())
			return {};
		linear_vm_survivor_spans result{};
		const auto pages = transfer_run_watch_ranges(copies);
		const usz capacity = main ? 4 : result.ranges.size();
		if (pages.empty() || pages.size() > capacity)
			return {};
		for (const auto& page : pages)
		{
			const u64 begin = std::max<u64>(page.address, envelope.start);
			const u64 end = std::min(u64(page.address) + page.size, u64(envelope.end) + 1);
			if (begin >= end)
				return {};
			result.ranges[result.count++] = utils::address_range32::start_end(
				static_cast<u32>(begin), static_cast<u32>(end - 1));
		}
		return result;
	}

	// VM removes whole host guest pages. The firmware clips its journal
	// to the LOCAL envelope, so a clipped boundary can be inside the
	// first/last page but may not bisect one of these page-local runs.
	inline bool filter_local_vm_survivors(std::vector<tile_transfer_run>& runs,
		const rsx::tile_io_invalidations& losses, u64& discarded)
	{
		if (losses.all || losses.count > losses.ranges.size())
			return false;
		auto removed = losses.ranges.begin();
		const auto end = removed + losses.count;
		auto out = runs.begin();
		discarded = 0;
		for (const auto& run : runs)
		{
			while (removed != end && removed->end < run.address)
				++removed;
			const u64 limit = u64(run.address) + run.length;
			if (removed == end || removed->start >= limit)
			{
				*out++ = run;
				continue;
			}
			if (removed->start > run.address || u64(removed->end) + 1 < limit)
				return false;
			discarded += run.length;
		}
		runs.erase(out, runs.end());
		return true;
	}

	inline bool same_local_vm_losses(const rsx::tile_io_invalidations& a, const rsx::tile_io_invalidations& b)
	{
		return !a.all && !b.all && a.count == b.count && a.count <= a.ranges.size() &&
			std::equal(a.ranges.begin(), a.ranges.begin() + a.count, b.ranges.begin(), [](const auto& x, const auto& y)
			{
				return x.start == y.start && x.end == y.end;
			});
	}

	// A single bounded pin can cover all runs of a contiguous MAIN tile.
	// Gaps in the envelope are not watched, read or written by the copy.
	inline std::optional<guest_pages::range> tile_transfer_pin_range(const tile_transfer_plan& plan)
	{
		constexpr u64 max_pin_bytes = 32ull * 1024 * 1024;
		if (plan.physical_runs.empty())
			return {};
		const auto& front = plan.physical_runs.front();
		const auto& back = plan.physical_runs.back();
		const u64 end = u64(back.address) + back.length;
		if (end <= front.address || end > (1ull << 32) || end - front.address > max_pin_bytes)
			return {};
		return guest_pages::range{front.address, end - front.address};
	}

	template <typename RunCheck>
	inline bool validate_tile_runs(const tile_transfer_plan& plan, RunCheck&& check)
	{
		if (!plan.row_bytes || !plan.rows || u64(plan.row_bytes) * plan.rows != plan.packed_bytes ||
			(plan.word != 2 && plan.word != 4))
			return false;
		u64 end = plan.tile.base_address, covered = 0;
		const u64 tile_end = end + plan.tile.descriptor.size;
		for (const auto& run : plan.physical_runs)
		{
			if (!run.length || run.address < end || u64(run.address) + run.length > tile_end ||
				run.length % plan.word || run.packed % plan.word ||
				u64(run.packed) + run.length > plan.packed_bytes ||
				(run.address & 4095u) + u64(run.length) > 4096 || !check(run))
				return false;
			end = u64(run.address) + run.length;
			covered += run.length;
		}
		return covered == plan.packed_bytes;
	}

	// The VM pin must be acquired before the firmware read guard and
	// both must outlive the copy. Writes still require renderer ownership
	// and exclusion of CPU leases; neither guard grants content authority.
	inline bool validate_tile_transfer(const vm::mapped_range_pin& pin,
		const rsx::fw_device_state::tile_mapping_read_guard& mapping, const tile_transfer_plan& plan, bool write)
	{
		if (!pin || !plan.packed_bytes || (plan.word != 2 && plan.word != 4) ||
			(write && plan.tile.descriptor.comp != gcm::CELL_GCM_COMPMODE_DISABLED))
			return false;
		const auto current = mapping.find_contiguous_main_tile(plan.logical_range);
		if (!current || current->revision != plan.tile.revision ||
			current->slot != plan.tile.slot || current->base_address != plan.tile.base_address ||
			!tile_transfer_matches_io(*current, plan.io_offset, plan.logical_range))
			return false;
		const auto& a = current->descriptor;
		const auto& b = plan.tile.descriptor;
		if (a.bound != b.bound || a.location != b.location || a.offset != b.offset ||
			a.size != b.size || a.pitch != b.pitch || a.comp != b.comp || a.base != b.base || a.bank != b.bank)
			return false;

		return validate_tile_runs(plan, [&](const tile_transfer_run& run)
		{
			return pin.covers(run.address, run.length, write);
		});
	}

    inline tile_dma_layout make_tile_dma(const tile_transfer_plan& part)
    {
        if(!validate_tile_runs(part,[](const auto&){return true;}) || part.tile.descriptor.size>32u*1024*1024)
            throw std::invalid_argument("Invalid GPU DMA tile runs");
        tile_dma_layout result{part.tile.descriptor.size,part.packed_bytes,{}};
        for(const auto& run:part.physical_runs)
            result.runs.push_back({run.address-part.tile.base_address,run.packed,run.length});
        validate_tile_dma(result);return result;
    }

    // Translate the already proven host plan into GPU buffer copy offsets.
    // No pixel bytes are read, written or permuted on the host here.
    inline tile_dma_layout make_adjacent_tile_dma(const adjacent_tile_transfer_plan& batch)
    {
        if(batch.count < 2 || batch.count > batch.parts.size())
            throw std::invalid_argument("Invalid adjacent GPU DMA tile count");
        tile_dma_layout result;
        for(usz i=0;i<batch.count;++i)
        {
            if(!batch.parts[i]) throw std::invalid_argument("Missing adjacent GPU DMA tile");
            const auto& part=*batch.parts[i];
            if(!validate_tile_runs(part, [](const auto&){return true;}) ||
                u64(result.physical_bytes)+part.tile.descriptor.size > 32u*1024*1024 ||
                u64(result.packed_bytes)+part.packed_bytes > 32u*1024*1024)
                throw std::invalid_argument("Invalid adjacent GPU DMA tile runs");
            for(const auto& run:part.physical_runs)
                result.runs.push_back({result.physical_bytes+run.address-part.tile.base_address,
                    result.packed_bytes+run.packed,run.length});
            result.physical_bytes+=part.tile.descriptor.size;
            result.packed_bytes+=part.packed_bytes;
        }
        validate_tile_dma(result);
        return result;
    }

	// A logical subrectangle is insufficient: the tiling permutation
	// can access bytes anywhere in this descriptor's envelope.
	inline bool unique_tile_transfer_envelope(const rsx::fw_device_state::tile_mapping_read_guard& mapping,
		const tile_transfer_plan& plan)
	{
		const auto live = mapping.find_contiguous_main_tile_at_io_start(plan.tile.descriptor.offset);
		return live && live->slot == plan.tile.slot && live->revision == plan.tile.revision &&
			live->base_address == plan.tile.base_address && live->descriptor.size == plan.tile.descriptor.size;
	}

	inline bool gather_tile_transfer(const vm::mapped_range_pin& pin,
		const rsx::fw_device_state::tile_mapping_read_guard& mapping, const tile_transfer_plan& plan,
		std::span<std::byte> packed)
	{
		if (packed.size() != plan.packed_bytes || !validate_tile_transfer(pin, mapping, plan, false))
			return false;
		for (const auto& run : plan.physical_runs)
			std::memcpy(packed.data() + run.packed, vm::get_super_ptr<const std::byte>(run.address), run.length);
		return true;
	}

	// Pack in original IO order. Callers supply held private pins and
	// keep their reservation/watch checks outside the firmware guard.
	template <typename PinFor>
	bool gather_adjacent_tile_transfer(const rsx::fw_device_state::tile_mapping_read_guard& mapping,
		const adjacent_tile_transfer_plan& batch, PinFor&& pin_for, std::span<std::byte> packed)
	{
		if (batch.count < 2 || batch.count > batch.parts.size())
			return false;
		u64 bytes = 0;
		for (usz i = 0; i < batch.count; ++i)
		{
			if (!batch.parts[i])
				return false;
			const auto& part = *batch.parts[i];
			if (!unique_tile_transfer_envelope(mapping, part) ||
				!validate_tile_transfer(pin_for(i), mapping, part, false))
				return false;
			bytes += part.packed_bytes;
		}
		if (bytes != packed.size())
			return false;
		for (usz i = 0; i < batch.count; ++i)
		{
			const auto& part = *batch.parts[i];
			for (const auto& run : part.physical_runs)
				std::memcpy(packed.data() + run.packed, vm::get_super_ptr<const std::byte>(run.address), run.length);
			packed = packed.subspan(part.packed_bytes);
		}
		return true;
	}

	// Synchronous full-word store, not GPU ownership writeback. No
	// guest pixel changes until every mapping and host write is ready.
	template <typename PinFor>
	bool scatter_adjacent_tile_transfer(const rsx::fw_device_state::tile_mapping_read_guard& mapping,
		const adjacent_tile_transfer_plan& batch, PinFor&& pin_for, std::span<const std::byte> packed)
	{
		if (batch.count < 2 || batch.count > batch.parts.size())
			return false;
		u64 bytes = 0;
		for (usz i = 0; i < batch.count; ++i)
		{
			if (!batch.parts[i])
				return false;
			const auto& part = *batch.parts[i];
			if (!unique_tile_transfer_envelope(mapping, part) ||
				!validate_tile_transfer(pin_for(i), mapping, part, true))
				return false;
			bytes += part.packed_bytes;
		}
		if (bytes != packed.size())
			return false;
		for (usz i = 0; i < batch.count; ++i)
			for (const auto& run : batch.parts[i]->physical_runs)
				if (!pin_for(i).prepare_host_write(run.address, run.length))
					return false;
		for (usz i = 0; i < batch.count; ++i)
		{
			const auto& part = *batch.parts[i];
			for (const auto& run : part.physical_runs)
				std::memcpy(vm::get_super_ptr<std::byte>(run.address), packed.data() + run.packed, run.length);
			packed = packed.subspan(part.packed_bytes);
		}
		return true;
	}

	// An EA comparison alone cannot exclude a different mapping of
	// the same memory. Use the held VM pin to refuse shareable backing.
	inline bool pinned_private_guest_backing(const vm::mapped_range_pin& pin, const guest_pages::range& range)
	{
		if (!range.size || range.size > UINT32_MAX || range.size > (1ull << 32) - range.address)
			return false;
		std::array<u64, rsx::tile_write_vm_losses::max_buckets> revisions{};
		const u32 size = static_cast<u32>(range.size);
		const u32 count = vm::mapped_range_pin::backing_revision_count(range.address, size);
		return count && count <= revisions.size() &&
			pin.read_private_backing_revisions(range.address, size, std::span<u64>(revisions).first(count));
	}

	enum class local_snapshot_extent
	{
		active_rows,
		full_pitch,
	};

	// The RSX renderer checks for watched pages before entering;
	// take no renderer locks and issue no GPU calls during the copy.
	// Transparent LOCAL tiles already use linear CPU row ordering.
	inline bool snapshot_unowned_local_rows(const rsx::fw_device_state& fw, u32 offset, u32 address,
		rsx::surface_row_span rows, local_snapshot_extent extent, bool allow_tile, bool allow_adjacent,
		std::span<std::byte> packed)
	{
		const bool full_pitch = extent == local_snapshot_extent::full_pitch;
		const u64 bytes = full_pitch ? u64(rows.pitch) * rows.rows : rows.occupied_bytes();
		if (!rows.valid() || !bytes || bytes > UINT32_MAX || bytes > (1ull << 32) - address ||
			packed.size() != rows.packed_bytes())
			return false;
		const u32 span = static_cast<u32>(bytes);
		const vm::mapped_range_pin pin(address, span, false);
		// This is a single pinned copy, not a persistent MAIN tile
		// stamp. Its caller's byte budget applies, not the stamp's
		// fixed 33-bucket storage capacity.
		if (!pin.has_private_backing(address, span))
			return false;
		const auto mapping = fw.read_tile_mapping();
		const auto range = utils::address_range32::start_length(address, span);
		const u32 tile_row_width = full_pitch ? rows.pitch : rows.row_bytes;
		if (!mapping.matches_unowned_linear_local_range(offset, range) &&
			(!allow_tile || (!mapping.matches_unowned_transparent_local_tile(offset, range, rows.pitch, tile_row_width) &&
				(!allow_adjacent || !mapping.matches_unowned_adjacent_transparent_local_tiles(
					offset, range, rows.pitch, tile_row_width)))))
			return false;
		const auto* src = vm::get_super_ptr<const std::byte>(address);
		for (u32 row = 0; row < rows.rows; ++row)
			std::memcpy(packed.data() + usz(row) * rows.row_bytes, src + usz(row) * rows.pitch, rows.row_bytes);
		return true;
	}

	struct tile_transfer_backing_stamp
	{
		// Maximum 32 MiB envelope can straddle 33 1 MiB buckets.
		std::array<u64, rsx::tile_write_vm_losses::max_buckets> revisions{};
		u64 tile_revision = 0;
		u32 slot = 0, io = 0;
		utils::address_range32 logical_range;
		u32 address = 0, bytes = 0;
		u32 word = 0, row_bytes = 0, rows = 0;
	};

	// Capture at write-owner admission, before recording GPU work.
	// The stamp is not write ownership and must never be refreshed
	// at writeback to make a stale owner appear current.
	inline std::optional<tile_transfer_backing_stamp> stamp_tile_transfer_backing(const vm::mapped_range_pin& pin,
		const rsx::fw_device_state::tile_mapping_read_guard& mapping, const tile_transfer_plan& plan)
	{
		const auto range = tile_transfer_pin_range(plan);
		if (!range || !validate_tile_transfer(pin, mapping, plan, true) ||
			!pin.covers(range->address, static_cast<u32>(range->size), true) ||
			!vm::check_addr(range->address, vm::page_readable | vm::page_writable | vm::page_1m_size, static_cast<u32>(range->size)))
			return {}; // VM eviction evidence is only complete for these buckets
		tile_transfer_backing_stamp stamp{};
		stamp.address = range->address;
		stamp.bytes = static_cast<u32>(range->size);
		stamp.tile_revision = plan.tile.revision;
		stamp.slot = plan.tile.slot;
		stamp.io = plan.io_offset;
		stamp.logical_range = plan.logical_range;
		stamp.word = plan.word;
		stamp.row_bytes = plan.row_bytes;
		stamp.rows = plan.rows;
		const u32 count = vm::mapped_range_pin::backing_revision_count(stamp.address, stamp.bytes);
		if (!count || count > stamp.revisions.size() ||
			!pin.read_private_backing_revisions(stamp.address, stamp.bytes, std::span<u64>(stamp.revisions).first(count)))
			return {};
		return stamp;
	}

	inline bool tile_transfer_stamp_matches_plan(const tile_transfer_plan& plan, const tile_transfer_backing_stamp& stamp)
	{
		const auto range = tile_transfer_pin_range(plan);
		return range && range->address == stamp.address && range->size == stamp.bytes &&
			stamp.tile_revision == plan.tile.revision && stamp.slot == plan.tile.slot && stamp.io == plan.io_offset &&
			stamp.logical_range.start == plan.logical_range.start && stamp.logical_range.end == plan.logical_range.end &&
			stamp.word == plan.word && stamp.row_bytes == plan.row_bytes && stamp.rows == plan.rows;
	}

	inline bool tile_transfer_backing_matches(const vm::mapped_range_pin& pin,
		const tile_transfer_plan& plan, const tile_transfer_backing_stamp& stamp)
	{
		if (!tile_transfer_stamp_matches_plan(plan, stamp))
			return false;
		std::array<u64, rsx::tile_write_vm_losses::max_buckets> current{};
		const u32 count = vm::mapped_range_pin::backing_revision_count(stamp.address, stamp.bytes);
		return count && count <= current.size() &&
			pin.read_private_backing_revisions(stamp.address, stamp.bytes, std::span<u64>(current).first(count)) &&
			std::equal(current.begin(), current.begin() + count, stamp.revisions.begin());
	}

	inline u64 scatter_preflighted_tile_run(const tile_transfer_run& run, std::span<const std::byte> packed,
		const rsx::surface_byte_authority& authority)
	{
		const auto* source = packed.data() + run.packed;
		auto* dest = vm::get_super_ptr<u8>(run.address);
		if (authority.full())
		{
			std::memcpy(dest, source, run.length);
			return run.length;
		}
		u64 committed = 0;
		for (u32 i = 0; i < run.length; ++i)
		{
			const u8 mask = authority.at(run.packed + i);
			if (mask)
			{
				dest[i] = (dest[i] & ~mask) | (std::to_integer<u8>(source[i]) & mask);
				++committed;
			}
		}
		return committed;
	}

	inline u64 tile_write_payload_size(const tile_transfer_plan& plan,
		std::optional<rsx::surface_grid_rect> rect)
	{
		if (!rect)
			return plan.packed_bytes;
		if (!rect->width || !rect->height || !plan.word || !plan.row_bytes ||
			(u64(rect->x) + rect->width) * plan.word > plan.row_bytes ||
			u64(rect->y) + rect->height > plan.rows)
			return 0;
		return u64(rect->width) * rect->height * plan.word;
	}

	// Keep destinations in the original tile but address the readback
	// relative to the compact crop. Every cut is on a whole-word
	// boundary, so rebasing cannot shift a per-word channel mask.
	inline std::optional<std::vector<tile_transfer_run>> select_tile_write_runs(
		const tile_transfer_plan& plan, const rsx::surface_grid_rect& rect,
		std::optional<tiled_sample_writes> samples = {})
	{
		const auto expected = tile_write_payload_size(plan, rect);
		if (!expected)
			return {};
		if (samples && ((samples->count != 2 && samples->count != 4) || !samples->mask ||
			(samples->mask & ~((1u << samples->count) - 1)) ||
			(rect.x % 2) || (rect.width % 2) ||
			(rect.y % (samples->count / 2)) || (rect.height % (samples->count / 2))))
			return {};
		const u32 left = rect.x * plan.word;
		const u32 bytes = rect.width * plan.word;
		const u32 bottom = rect.y + rect.height;
		std::vector<tile_transfer_run> selected;
		u64 covered = 0;
		for (const auto& run : plan.physical_runs)
		{
			const u32 end = run.packed + run.length;
			const u32 first = std::max(rect.y, run.packed / plan.row_bytes);
			const u32 last = std::min(bottom, (end - 1) / plan.row_bytes + 1);
			for (u32 row = first; row < last; ++row)
			{
				const u32 start = row * plan.row_bytes + left;
				const u32 begin = std::max(run.packed, start);
				const u32 finish = std::min(end, start + bytes);
				if (begin >= finish)
					continue;
				const u32 packed = (row - rect.y) * bytes + (begin - start);
				const u32 length = finish - begin;
				if (packed % plan.word || length % plan.word || u64(packed) + length > expected)
					return {};
				covered += length;
				const u32 address = run.address + (begin - run.packed);
				if (!samples)
				{
					selected.push_back({address, packed, length});
					continue;
				}
				// Index from the original expanded coordinates, never
				// from the physical address or the cropped byte origin.
				for (u32 offset = 0; offset < length; offset += plan.word)
				{
					const u32 column = ((begin + offset) % plan.row_bytes) / plan.word;
					const u32 index = expanded_sample_index(column, row, samples->count);
					if (samples->mask & (1u << index))
						selected.push_back({address + offset, packed + offset, plan.word});
				}
			}
		}
		if (covered != expected)
			return {};
		return selected;
	}

	inline bool prepare_tiled_host_writes(const vm::mapped_range_pin& pin, std::span<const tile_transfer_run> writes)
	{
#if defined(_WIN32) && defined(RPCS3_UWP)
		// These runs are sorted and page-local. Precommit a host page
		// just once, before any byte of the operation is changed.
		u32 prepared_page = umax;
		for (const auto& run : writes)
		{
			const u32 page = run.address >> 12;
			if (page != prepared_page)
			{
				if (!pin.prepare_host_write(run.address, run.length))
					return false;
				prepared_page = page;
			}
		}
#else
		(void)pin;
		(void)writes;
#endif
		return true;
	}

	inline void fill_prepared_tiled_runs(std::span<const tile_transfer_run> writes,
		std::span<const u8> word, const rsx::surface_byte_authority& authority)
	{
		for (const auto& run : writes)
		{
			auto* output = vm::get_super_ptr<u8>(run.address);
			for (u32 i = 0; i < run.length; ++i)
			{
				const u32 lane = (run.packed + i) & (authority.word - 1);
				const u8 mask = authority.at(lane);
				if (mask == 0xff)
					output[i] = word[lane];
				else if (mask)
					output[i] = (output[i] & ~mask) | (word[lane] & mask);
			}
		}
	}

	// Write a repeated guest word without allocating a dense image.
	// This synchronous path does not grant any GPU-side authority.
	inline bool fill_tiled_guest_words(const vm::mapped_range_pin& pin,
		const rsx::fw_device_state::tile_mapping_read_guard& mapping, const tile_transfer_plan& plan,
		const tile_transfer_backing_stamp& stamp, const rsx::surface_grid_rect& rect,
		std::span<const u8> word, const rsx::surface_byte_authority& authority)
	{
		if (!authority || word.size() != plan.word || authority.word != plan.word ||
			!validate_tile_transfer(pin, mapping, plan, true) || !tile_transfer_backing_matches(pin, plan, stamp))
			return false;
		const auto writes = select_tile_write_runs(plan, rect);
		if (!writes || !prepare_tiled_host_writes(pin, *writes))
			return false;

		fill_prepared_tiled_runs(*writes, word, authority);
		return true;
	}

	// Split the expanded clip while keeping the original logical row
	// order. No source image is materialized, and no tile publishes
	// until the complete batch has been checked and prepared.
	using adjacent_guest_clear_runs = std::array<std::vector<tile_transfer_run>, adjacent_tile_transfer_plan::max_tiles>;
	template <typename PinFor>
	std::optional<adjacent_guest_clear_runs> prepare_adjacent_tiled_guest_clear(const rsx::fw_device_state::tile_mapping_read_guard& mapping,
		const adjacent_tile_transfer_plan& batch, PinFor&& pin_for, const rsx::surface_grid_rect& rect,
		u32 word)
	{
		if ((word != 2 && word != 4) || batch.count < 2 ||
			batch.count > batch.parts.size() || !rect.width || !rect.height)
			return {};
		const u64 bottom = u64(rect.y) + rect.height;
		adjacent_guest_clear_runs runs{};
		u64 row = 0;
		for (usz i = 0; i < batch.count; ++i)
		{
			if (!batch.parts[i])
				return {};
			const auto& part = *batch.parts[i];
			const auto& pin = pin_for(i);
			if (part.word != word || (u64(rect.x) + rect.width) * part.word > part.row_bytes ||
				!unique_tile_transfer_envelope(mapping, part) ||
				!stamp_tile_transfer_backing(pin, mapping, part))
				return {};
			const u64 first = std::max<u64>(row, rect.y);
			const u64 end = std::min<u64>(row + part.rows, bottom);
			if (first < end)
			{
				const rsx::surface_grid_rect local{rect.x, static_cast<u32>(first - row),
					rect.width, static_cast<u32>(end - first)};
				auto selected = select_tile_write_runs(part, local);
				if (!selected || selected->empty())
					return {};
				runs[i] = std::move(*selected);
			}
			row += part.rows;
		}
		if (bottom > row)
			return {};
		for (usz i = 0; i < batch.count; ++i)
			if (!prepare_tiled_host_writes(pin_for(i), runs[i]))
				return {};
		return runs;
	}

	template <typename PinFor>
	bool fill_adjacent_tiled_guest_words(const rsx::fw_device_state::tile_mapping_read_guard& mapping,
		const adjacent_tile_transfer_plan& batch, PinFor&& pin_for, const rsx::surface_grid_rect& rect,
		std::span<const u8> word, const rsx::surface_byte_authority& authority)
	{
		if (!authority || word.size() != authority.word)
			return false;
		const auto runs = prepare_adjacent_tiled_guest_clear(mapping, batch, pin_for, rect, authority.word);
		if (!runs)
			return false;
		for (const auto& part : *runs)
			fill_prepared_tiled_runs(part, word, authority);
		return true;
	}

	inline std::optional<u64> scatter_tile_transfer(const vm::mapped_range_pin& pin,
		const rsx::fw_device_state::tile_mapping_read_guard& mapping, const tile_transfer_plan& plan,
		const tile_transfer_backing_stamp& stamp, std::span<const std::byte> packed,
		const rsx::surface_byte_authority& authority, std::optional<rsx::surface_grid_rect> dirty_rect = {},
		std::optional<tiled_sample_writes> samples = {})
	{
		if (packed.empty() || packed.size() != tile_write_payload_size(plan, dirty_rect) || !authority.valid() || plan.word % authority.word ||
			!validate_tile_transfer(pin, mapping, plan, true) || !tile_transfer_backing_matches(pin, plan, stamp))
			return {};
		if (!authority)
			return u64{0};
		if (samples && !dirty_rect)
			return {};
		const auto selected = dirty_rect ? select_tile_write_runs(plan, *dirty_rect, samples) : std::nullopt;
		if (dirty_rect && !selected)
			return {};
		const auto writes = std::span<const tile_transfer_run>(selected ? *selected : plan.physical_runs);

		if (!prepare_tiled_host_writes(pin, writes))
			return {};

		u64 committed = 0;
		for (const auto& run : writes)
			committed += scatter_preflighted_tile_run(run, packed, authority);
		return committed;
	}

	struct tiled_survivor_transfer
	{
		u64 committed_bytes = 0;
		u64 destroyed_payload_bytes = 0;
	};

	// The only stale-translation exception is confirmed native VM
	// destruction under an unchanged firmware writer claim. Never infer
	// discard from a failed pin, a lost reverse alias or a new allocation.
	inline std::optional<tiled_survivor_transfer> scatter_tiled_vm_survivors(const rsx::fw_device_state& fw,
		const rsx::fw_device_state::tile_write_mapping_lease& lease, const tile_transfer_plan& plan,
		const tile_transfer_backing_stamp& stamp, guest_pages& pages, u64 key, std::span<const std::byte> packed,
		const rsx::surface_byte_authority& authority, std::optional<rsx::surface_grid_rect> dirty_rect = {},
		std::optional<tiled_sample_writes> samples = {})
	{
		constexpr auto limit = rsx::tile_write_vm_losses::max_buckets;
		if (packed.empty() || packed.size() != tile_write_payload_size(plan, dirty_rect) || !authority.valid() || !authority ||
			!tile_transfer_stamp_matches_plan(plan, stamp) || plan.word % authority.word)
			return {};
		const auto observed = fw.read_tile_mapping().vm_losses(lease, plan.tile, plan.logical_range, plan.io_offset);
		const u32 count = vm::mapped_range_pin::backing_revision_count(stamp.address, stamp.bytes);
		if (!observed || !observed->destroyed || !count || count > limit ||
			observed->first != stamp.address >> vm::mapped_range_pin::backing_shift || observed->count != count ||
			observed->envelope_begin != stamp.address ||
			u64(observed->envelope_end) + 1 != u64(stamp.address) + stamp.bytes)
			return {};

		std::array<utils::address_range32, limit> survivors{};
		tiled_survivor_transfer result{};
		const auto bucket = [&](const tile_transfer_run& run)
		{
			return (run.address >> vm::mapped_range_pin::backing_shift) - observed->first;
		};
		const auto lost = [&](u32 index) { return (observed->destroyed & (1ull << index)) != 0; };
		if (!validate_tile_runs(plan, [&](const tile_transfer_run& run) { return bucket(run) < count; }))
			return {};
		if (samples && !dirty_rect)
			return {};
		const auto selected = dirty_rect ? select_tile_write_runs(plan, *dirty_rect, samples) : std::nullopt;
		if (dirty_rect && !selected)
			return {};
		const auto writes = std::span<const tile_transfer_run>(selected ? *selected : plan.physical_runs);
		if (std::any_of(writes.begin(), writes.end(), [&](const auto& run) { return !lost(bucket(run)); }))
		{
			std::vector<tile_transfer_run> surviving_runs;
			for (const auto& run : plan.physical_runs)
				if (!lost(bucket(run)))
					surviving_runs.push_back(run);
			const auto watched = transfer_run_watch_ranges(surviving_runs);
			if (watched.empty() || !pages.has_exclusive_surface_ranges(key, watched))
				return {};
		}
		for (const auto& run : writes)
		{
			const u32 index = bucket(run);
			if (lost(index))
				result.destroyed_payload_bytes += run.length;
			else
				survivors[index].set_min_max(utils::address_range32::start_length(run.address, run.length));
		}

		// Acquire exact MAIN reservation blocks before VM pins. Skip
		// destroyed buckets entirely; never lock a gap across an unmap.
		std::optional<rsx::exact_main_reservation> reservation;
		if (g_cfg.core.rsx_accurate_res_access)
		{
			rsx::main_reservation_spans reservation_ranges{};
			usz used = 0;
			bool new_window = true;
			for (u32 i = 0; i < count; ++i)
			{
				if (lost(i))
				{
					new_window = true;
					continue;
				}
				const auto& span = survivors[i];
				if (!span.valid())
					continue;
				if (new_window)
				{
					if (used == reservation_ranges.size())
						return {};
					reservation_ranges[used++] = span;
					new_window = false;
				}
				else
					reservation_ranges[used - 1].set_min_max(span);
			}
			if (used)
			{
				const auto planned = rsx::plan_main_reservation_spans(reservation_ranges, 33u << 20);
				if (!planned)
					return {};
				reservation.emplace(*planned);
			}
		}

		// Pin every survivor before taking firmware exclusion. If one
		// fails, release all others without any guest stores.
		std::array<std::optional<vm::mapped_range_pin>, limit> pins{};
		for (u32 i = 0; i < count; ++i)
		{
			const auto& span = survivors[i];
			if (!span.valid())
				continue;
			auto& pin = pins[i].emplace(span.start, span.length(), true);
			u64 revision = 0;
			if (!pin || !pin.read_private_backing_revisions(span.start, span.length(), std::span<u64>(&revision, 1)) ||
				revision != stamp.revisions[i])
				return {};
		}

		const auto mapping = fw.read_tile_mapping();
		const auto current = mapping.vm_losses(lease, plan.tile, plan.logical_range, plan.io_offset);
		if (!current || *current != *observed)
			return {};

#if defined(_WIN32) && defined(RPCS3_UWP)
		u32 prepared_page = umax;
		for (const auto& run : writes)
		{
			const auto index = bucket(run);
			const u32 page = run.address >> 12;
			if (!lost(index) && page != prepared_page)
			{
				if (!pins[index]->prepare_host_write(run.address, run.length))
					return {};
				prepared_page = page;
			}
		}
#endif

		for (const auto& run : writes)
			if (!lost(bucket(run)))
				result.committed_bytes += scatter_preflighted_tile_run(run, packed, authority);
		return result;
	}
}
