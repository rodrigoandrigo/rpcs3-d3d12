#include "stdafx.h"
#include "Emu/RSX/Utils/algorithm.hpp"
#include "Emu/RSX/gcm_enums.h"
#include "Emu/system_config.h"
#include "context.h"

#include <algorithm>
#include <mutex>
#include <span>
#include <utility>

namespace rsx
{
	GCM_tile_reference fw_device_state::get_tiled_memory_region(const utils::address_range32& range) const
	{
		if (rsx::get_location(range.start) != CELL_GCM_LOCATION_MAIN)
		{
			// Local mem can be tiled but access is transparent from the memory controller
			return {};
		}

		if (!g_cfg.video.handle_tiled_memory)
		{
			// Tiled memory sections will simply be ignored if the option is disabled.
			// TODO: This option should never be needed.
			return {};
		}

		reader_lock lock(m_tile_mapping_mutex);
		for (const auto& tile : tiles)
		{
			if (!tile.bound || tile.location != CELL_GCM_LOCATION_MAIN)
			{
				continue;
			}

			const auto tile_base_address = iomap_table.get_addr(tile.offset);
			if (tile_base_address == umax)
				continue;
			const auto tile_range = utils::address_range32::start_length(tile_base_address, tile.size);

			// NOTE: Some games will use contiguous ranges over multiple tiles.
			// For such reasons, checking range.inside(tile_range) is not good enough.
			// Instead, check for the first tile in the sequence.
			if (range.overlaps(tile_range) && tile_range.overlaps(range.start))
			{
				return { .base_address = tile_base_address, .tile = tile };
			}
		}

		return {};
	}

	namespace
	{
		template <typename Visitor>
		bool any_mapped_tile_range(const fw_device_state& fw, const GcmTileInfo& tile, Visitor&& visit)
		{
			const u64 end = u64(tile.offset) + tile.size;
			constexpr u64 guest_limit = 1ull << 32;
			if (!tile.bound || !tile.size || end > guest_limit)
				return false;

			if (tile.location == CELL_GCM_LOCATION_LOCAL)
			{
				return end <= fw.local_mem_size && constants::local_mem_base + end <= guest_limit &&
					visit(utils::address_range32::start_length(constants::local_mem_base + tile.offset, tile.size));
			}
			if (tile.location != CELL_GCM_LOCATION_MAIN)
				return false;

			// An IO tile can span noncontiguous guest pages. Walk the
			// mapped intersections without inferring guest adjacency.
			constexpr u64 io_page = 1ull << 20;
			for (u64 offset = tile.offset; offset < end;)
			{
				const u64 next = std::min(end, (offset & ~(io_page - 1)) + io_page);
				const auto length = static_cast<u32>(next - offset);
				const u32 address = fw.iomap_table.get_addr(static_cast<u32>(offset));
				if (address != umax && u64(address) + length <= guest_limit &&
					visit(utils::address_range32::start_length(address, length)))
					return true;
				offset = next;
			}
			return false;
		}

		constexpr u32 all_tile_slots = static_cast<u32>((1ull << limits::tiles_count) - 1);

		void add_io_invalidation(tile_io_invalidations& ranges, utils::address_range32 range)
		{
			if (ranges.all)
				return;
			auto begin = ranges.ranges.begin();
			auto end = begin + ranges.count;
			auto first = begin;
			while (first != end && u64(first->end) + 1 < range.start)
				++first;
			auto last = first;
			while (last != end && last->start <= u64(range.end) + 1)
			{
				range.set_min_max(*last);
				++last;
			}

			// A full address-space interval has no u32 length.
			if ((first == last && ranges.count == ranges.ranges.size()) ||
				(range.start == 0 && range.end == umax))
			{
				ranges.count = 0;
				ranges.all = true;
				return;
			}

			if (first == last)
			{
				std::move_backward(first, end, end + 1);
				++ranges.count;
			}
			else if (last != first + 1)
			{
				std::move(last, end, first + 1);
				ranges.count -= last - (first + 1);
			}
			*first = range;
		}

		void add_io_page(tile_io_invalidations& ranges, u32 ea)
		{
			if (ea != umax)
				add_io_invalidation(ranges, utils::address_range32::start_length(ea, 1u << 20));
		}

		template <typename PageChanged>
		u32 affected_main_tiles(std::span<const GcmTileInfo> tiles, u32 first_io, u32 count, PageChanged&& changed)
		{
			static_assert(limits::tiles_count <= 32);
			u32 affected = 0;
			for (u32 slot = 0; slot < tiles.size(); ++slot)
			{
				const auto& tile = tiles[slot];
				const u64 end = u64(tile.offset) + tile.size;
				if (!tile.bound || tile.location != CELL_GCM_LOCATION_MAIN || !tile.size || end > (1ull << 32))
					continue;
				const u32 from = std::max(first_io, tile.offset >> 20);
				const u32 to = std::min(first_io + count, static_cast<u32>(((end - 1) >> 20) + 1));
				for (u32 io = from; io < to; ++io)
				{
					if (changed(io))
					{
						affected |= 1u << slot;
						break;
					}
				}
			}
			return affected;
		}
	}

	std::array<GcmTileInfo, limits::tiles_count> fw_device_state::snapshot_tiles() const
	{
		reader_lock lock(m_tile_mapping_mutex);
		std::array<GcmTileInfo, limits::tiles_count> result;
		std::copy_n(tiles, result.size(), result.begin());
		return result;
	}

	tile_mapping_changes fw_device_state::replace_tile(u32 slot, GcmTileInfo descriptor, bool keep_binding)
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		if (keep_binding)
			descriptor.bound = tiles[slot].bound;
		return replace_tile_locked(slot, descriptor);
	}

	tile_mapping_changes fw_device_state::set_tile_bound(u32 slot, bool bound)
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		auto descriptor = tiles[slot];
		descriptor.bound = bound;
		return replace_tile_locked(slot, descriptor);
	}

	tile_mapping_changes fw_device_state::replace_tile_locked(u32 slot, const GcmTileInfo& descriptor)
	{
		auto& tile = tiles[slot];
		tile_mapping_changes result;
		if (tile.bound == descriptor.bound &&
			(!descriptor.bound ||
				(tile.location == descriptor.location && tile.offset == descriptor.offset &&
					tile.size == descriptor.size && tile.pitch == descriptor.pitch &&
					tile.comp == descriptor.comp && tile.base == descriptor.base && tile.bank == descriptor.bank)))
		{
			// HLE can configure an unbound slot before binding it.
			if (!descriptor.bound)
				tile = descriptor;
			return result;
		}

		const auto snapshot = [&](auto& ranges, const GcmTileInfo& current)
		{
			if (!current.bound)
				return;
			ranges.emplace();
			any_mapped_tile_range(*this, current, [&](const auto& range)
			{
				ranges->push_back(range);
				return false;
			});
		};
		snapshot(result.old_ranges, tile);
		snapshot(result.new_ranges, descriptor);

		tile_io_invalidations physical;
		if (result.old_ranges && tile.location == CELL_GCM_LOCATION_MAIN)
			for (const auto& range : *result.old_ranges)
				add_io_invalidation(physical, range);
		if (result.new_ranges && descriptor.location == CELL_GCM_LOCATION_MAIN)
			for (const auto& range : *result.new_ranges)
				add_io_invalidation(physical, range);
		const u32 affected = (1u << slot) | tiles_overlapping_physical_ranges_locked(physical);
		const auto& protected_local = m_local_write_tile_footprint ? m_local_write_tile_footprint : m_local_write_range;
		const auto intersects_local_writer = [&](const auto& range) { return range.overlaps(*protected_local); };
		const bool blocks_local_writer = protected_local &&
			(any_mapped_tile_range(*this, descriptor, intersects_local_writer) ||
			 (m_local_write_tile_footprint && any_mapped_tile_range(*this, tile, intersects_local_writer)));
		if ((affected & m_active_tile_writers) || blocks_local_writer)
		{
			tile_mapping_changes blocked;
			blocked.blocked = true;
			return blocked;
		}
		tile = descriptor;
		advance_tile_revisions_locked(affected);
		return result;
	}

	fw_device_state::tile_write_mapping_lease::tile_write_mapping_lease(tile_write_mapping_lease&& other) noexcept
		: m_fw(std::exchange(other.m_fw, nullptr)), m_revision(other.m_revision), m_slot(other.m_slot),
		  m_io_offset(other.m_io_offset), m_ea(other.m_ea)
	{
	}

	fw_device_state::tile_write_mapping_lease& fw_device_state::tile_write_mapping_lease::operator=(
		tile_write_mapping_lease&& other) noexcept
	{
		if (this != &other)
		{
			if (m_fw)
				m_fw->release_tile_write_mapping(m_slot);
			m_fw = std::exchange(other.m_fw, nullptr);
			m_revision = other.m_revision;
			m_slot = other.m_slot;
			m_io_offset = other.m_io_offset;
			m_ea = other.m_ea;
		}
		return *this;
	}

	fw_device_state::tile_write_mapping_lease::~tile_write_mapping_lease()
	{
		if (m_fw)
			m_fw->release_tile_write_mapping(m_slot);
	}

	std::optional<fw_device_state::tile_write_mapping_lease> fw_device_state::acquire_tile_write_mapping(
		const contiguous_tile_mapping& plan, const utils::address_range32& ea, u32 io_offset,
		const utils::address_range32& physical_envelope)
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		const auto live = find_contiguous_main_tile_locked(ea);
		if (!live || live->slot != plan.slot || live->revision != plan.revision ||
			live->base_address != plan.base_address || !physical_envelope.valid() ||
			physical_envelope.start < live->base_address ||
			u64(physical_envelope.end) >= u64(live->base_address) + live->descriptor.size ||
			io_offset < live->descriptor.offset ||
			u64(io_offset) + ea.length() > u64(live->descriptor.offset) + live->descriptor.size ||
			io_offset - live->descriptor.offset != ea.start - live->base_address)
			return {};

		// Logical rows and the physical envelope can differ under the
		// permutation. Do not grant a writer on an aliased descriptor.
		const auto whole = find_contiguous_main_tile_at_io_start_locked(live->descriptor.offset);
		if (!whole || whole->slot != live->slot || whole->revision != live->revision)
			return {};

		const u32 bit = 1u << live->slot;
		if (m_active_tile_writers & bit)
			return {}; // one exclusive writer per tile in the initial subset
		const u32 first = physical_envelope.start >> 20;
		const u32 count = (physical_envelope.end >> 20) - first + 1;
		if (count > tile_write_vm_losses::max_buckets)
			return {};
		m_lost_tile_backing[live->slot] = {0, first, count};
		m_active_tile_writers |= bit;
		return tile_write_mapping_lease(*this, live->slot, live->revision, ea, io_offset);
	}

	void fw_device_state::release_tile_write_mapping(u32 slot)
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		m_active_tile_writers &= ~(1u << slot);
		m_lost_tile_backing[slot] = {};
	}

	fw_device_state::local_write_mapping_lease::local_write_mapping_lease(local_write_mapping_lease&& other) noexcept
		: m_fw(std::exchange(other.m_fw, nullptr)), m_revision(other.m_revision),
		  m_pitch(other.m_pitch), m_row_bytes(other.m_row_bytes)
	{
	}

	fw_device_state::local_write_mapping_lease::~local_write_mapping_lease()
	{
		if (m_fw)
			m_fw->release_local_write_mapping();
	}

	std::optional<fw_device_state::local_write_mapping_lease> fw_device_state::acquire_local_write_mapping(
		u32 local_offset, const utils::address_range32& range, u32 tile_pitch, u32 row_bytes)
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		if (m_local_write_range)
			return {};
		const auto footprint = tile_pitch ? transparent_local_tile_locked(local_offset, range, tile_pitch, row_bytes) :
			std::optional<utils::address_range32>{};
		if (tile_pitch ? !footprint : (!matches_linear_local_range_locked(local_offset, range) ||
			main_io_points_into_locked(range)))
			return {};
		const u32 first = range.start >> 20;
		const u32 count = (range.end >> 20) - first + 1;
		if (count > tile_write_vm_losses::max_buckets)
			return {};
		m_local_write_range = range;
		m_local_write_tile_footprint = footprint;
		m_lost_local_backing = {};
		m_local_write_revision = ++m_tile_revision_clock;
		return local_write_mapping_lease(*this, m_local_write_revision, tile_pitch, row_bytes);
	}

	void fw_device_state::release_local_write_mapping()
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		m_local_write_range.reset();
		m_local_write_tile_footprint.reset();
		m_local_write_revision = 0;
		m_lost_local_backing = {};
	}

	bool fw_device_state::local_write_overlaps_locked(const tile_io_invalidations& ranges) const
	{
		const auto& locked = m_local_write_tile_footprint ? m_local_write_tile_footprint : m_local_write_range;
		return locked && (ranges.all ||
			std::any_of(ranges.ranges.begin(), ranges.ranges.begin() + ranges.count,
				[&](const auto& range) { return range.overlaps(*locked); }));
	}

	void fw_device_state::reset_tile_translation_locked()
	{
		// A savestate restore is never evidence of selectively lost pages.
		m_lost_tile_backing = {};
		// Invalidate the lease without letting another writer acquire
		// the slot while the previous handle still has authority.
		m_local_write_revision = 0;
		m_lost_local_backing = {};
		advance_tile_revisions_locked(all_tile_slots);
		m_tile_io_invalidations.count = 0;
		m_tile_io_invalidations.all = true;
		m_tile_io_pending.release(true);
	}

	void fw_device_state::advance_tile_revisions_locked(u32 affected)
	{
		// Even changes outside bound tiles can replace a linear texture's
		// forward or reverse IO mapping. Keep the batch stamp monotonic
		// without revoking existing per-slot proofs for unaffected tiles.
		const u64 revision = ++m_tile_revision_clock;
		for (u32 slot = 0; slot < limits::tiles_count; ++slot)
			if (affected & (1u << slot))
				m_tile_revisions[slot] = revision;
	}

	u32 fw_device_state::tiles_overlapping_physical_ranges_locked(const tile_io_invalidations& ranges) const
	{
		if (ranges.all)
			return all_tile_slots;
		if (!ranges.count)
			return 0;

		u32 affected = 0;
		const auto end = ranges.ranges.begin() + ranges.count;
		for (u32 slot = 0; slot < limits::tiles_count; ++slot)
		{
			const auto& tile = tiles[slot];
			if (!tile.bound || tile.location != CELL_GCM_LOCATION_MAIN)
				continue;

			if (any_mapped_tile_range(*this, tile, [&](const auto& mapped)
			{
				// The ranges are in address order and do not overlap.
				const auto hit = std::lower_bound(ranges.ranges.begin(), end, mapped.start,
					[](const auto& range, u32 start) { return range.end < start; });
				return hit != end && hit->start <= mapped.end;
			}))
				affected |= 1u << slot;
		}
		return affected;
	}

	void fw_device_state::collect_tile_io_ranges_locked(u32 affected, tile_io_invalidations& ranges) const
	{
		for (u32 slot = 0; slot < limits::tiles_count && !ranges.all; ++slot)
		{
			if (!(affected & (1u << slot)) || !tiles[slot].bound ||
				tiles[slot].location != CELL_GCM_LOCATION_MAIN)
				continue;
			any_mapped_tile_range(*this, tiles[slot], [&](const auto& range)
			{
				add_io_invalidation(ranges, range);
				return ranges.all;
			});
		}
	}

	void fw_device_state::queue_tile_io_ranges_locked(const tile_io_invalidations& ranges)
	{
		if (ranges.all)
		{
			m_tile_io_invalidations.count = 0;
			m_tile_io_invalidations.all = true;
		}
		else
		{
			for (usz i = 0; i < ranges.count && !m_tile_io_invalidations.all; ++i)
				add_io_invalidation(m_tile_io_invalidations, ranges.ranges[i]);
		}
		if (m_tile_io_invalidations.count || m_tile_io_invalidations.all)
			m_tile_io_pending.release(true);
	}

	std::optional<tile_io_invalidations> fw_device_state::take_tile_io_invalidations()
	{
		if (!m_tile_io_pending.load())
			return {};
		std::lock_guard lock(m_tile_mapping_mutex);
		if (!m_tile_io_invalidations.count && !m_tile_io_invalidations.all)
			return {};
		auto result = m_tile_io_invalidations;
		m_tile_io_invalidations.count = 0;
		m_tile_io_invalidations.all = false;
		m_tile_io_pending.release(false);
		return result;
	}

	bool fw_device_state::map_io_pages(u32 first_io, u32 first_ea, u32 count)
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		tile_io_invalidations physical;
		for (u32 i = 0; i < count && !physical.all; ++i)
		{
			const u32 prev = iomap_table.ea[first_io + i];
			const u32 next = (first_ea + i) << 20;
			if (prev != next || iomap_table.io[first_ea + i] != ((first_io + i) << 20))
			{
				add_io_page(physical, prev);
				add_io_page(physical, next);
			}
		}
		u32 affected = affected_main_tiles(tiles, first_io, count, [&](u32 io)
		{
			return iomap_table.ea[io] != ((first_ea + io - first_io) << 20);
		});
		affected |= tiles_overlapping_physical_ranges_locked(physical);
		if ((affected & m_active_tile_writers) || local_write_overlaps_locked(physical))
			return false;
		// Include the changed EA pages even when no tile slots were
		// affected: a renderer can still cache their linear contents.
		auto interpretations = physical;
		collect_tile_io_ranges_locked(affected, interpretations);

		for (u32 i = 0; i < count; ++i)
		{
			const u32 io_page = first_io + i;
			const u32 ea_page = first_ea + i;
			const u32 prev_ea = iomap_table.ea[io_page];
			iomap_table.ea[io_page].release(ea_page << 20);
			// A later alias or an earlier page in this batch can
			// already own the reverse entry. Only clear our own.
			if (prev_ea != umax && iomap_table.io[prev_ea >> 20] == (io_page << 20))
				iomap_table.io[prev_ea >> 20].release(-1);
			iomap_table.io[ea_page].release(io_page << 20);
		}

		affected |= tiles_overlapping_physical_ranges_locked(physical);
		collect_tile_io_ranges_locked(affected, interpretations);
		advance_tile_revisions_locked(affected);
		queue_tile_io_ranges_locked(interpretations);
		return true;
	}

	bool fw_device_state::unmap_io_pages(u32 first_io, u32 count)
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		tile_io_invalidations physical;
		for (u32 i = 0; i < count && !physical.all; ++i)
			add_io_page(physical, iomap_table.ea[first_io + i]);
		const u32 affected = tiles_overlapping_physical_ranges_locked(physical) |
			affected_main_tiles(tiles, first_io, count, [&](u32 io) { return iomap_table.ea[io] != umax; });
		if ((affected & m_active_tile_writers) || local_write_overlaps_locked(physical))
			return false;
		auto interpretations = physical;
		collect_tile_io_ranges_locked(affected, interpretations);

		for (u32 i = 0; i < count; ++i)
		{
			const u32 io_page = first_io + i;
			const u32 ea = iomap_table.ea[io_page];
			if (ea == umax)
				continue;
			iomap_table.ea[io_page].release(-1);
			if (iomap_table.io[ea >> 20] == (io_page << 20))
				iomap_table.io[ea >> 20].release(-1);
		}

		collect_tile_io_ranges_locked(affected, interpretations);
		advance_tile_revisions_locked(affected);
		queue_tile_io_ranges_locked(interpretations);
		return true;
	}

	bool fw_device_state::record_local_vm_unmap(u32 address, u32 size)
	{
		if (!size || address < constants::local_mem_base || u64(address) + size > (1ull << 32))
			return false;
		std::lock_guard lock(m_tile_mapping_mutex);
		const auto range = utils::address_range32::start_length(address, size);
		if (!m_local_write_range || !m_local_write_range->overlaps(range))
			return false;
		if (m_local_write_revision)
		{
			const auto& owned = *m_local_write_range;
			add_io_invalidation(m_lost_local_backing, utils::address_range32::start_end(
				std::max(owned.start, range.start), std::min(owned.end, range.end)));
		}
		return true;
	}

	fw_device_state::guest_io_unmap_mask fw_device_state::unmap_whole_io_pages_for_guest(u32 first_ea, u32 count)
	{
		guest_io_unmap_mask removed{};
		constexpr u32 page_size = 1u << 20;
		if (!count || first_ea >= constants::local_mem_base / page_size ||
			count > constants::local_mem_base / page_size - first_ea)
			return removed;

		std::lock_guard lock(m_tile_mapping_mutex);
		const u32 end_ea = first_ea + count;
		for (u32 slot = 0; slot < limits::tiles_count; ++slot)
		{
			if (!(m_active_tile_writers & (1u << slot)))
				continue;
			auto& loss = m_lost_tile_backing[slot];
			const u32 end = std::min(end_ea, loss.first + loss.count);
			for (u32 page = std::max(first_ea, loss.first); page < end; ++page)
				loss.destroyed |= 1ull << (page - loss.first);
		}

		tile_io_invalidations physical;
		add_io_invalidation(physical, utils::address_range32::start_length(first_ea * page_size, count * page_size));
		const u32 affected = tiles_overlapping_physical_ranges_locked(physical);
		auto interpretations = physical;
		collect_tile_io_ranges_locked(affected, interpretations);

		// The VM backing has been destroyed. Invalidate every direct
		// IO mapping to it, even if another alias owns the reverse entry.
		for (u32 io_page = 0; io_page < iomap_table.ea.size(); ++io_page)
		{
			const u32 mapped = iomap_table.ea[io_page];
			if (mapped == umax || (mapped >> 20) < first_ea || (mapped >> 20) >= end_ea)
				continue;
			iomap_table.ea[io_page].release(-1);
			if (io_page / 64 < removed.size())
				removed[io_page / 64] |= 1ull << (io_page & 63);
		}
		for (u32 ea_page = first_ea; ea_page < end_ea; ++ea_page)
			iomap_table.io[ea_page].release(-1);

		collect_tile_io_ranges_locked(affected, interpretations);
		advance_tile_revisions_locked(affected);
		queue_tile_io_ranges_locked(interpretations);
		return removed;
	}

	u32 fw_device_state::unmap_io_page_for_guest(u32 ea_page)
	{
		std::lock_guard lock(m_tile_mapping_mutex);
		const u32 io = iomap_table.io[ea_page];
		const u32 ea = ea_page << 20;
		tile_io_invalidations physical;
		add_io_page(physical, ea);
		constexpr u32 io_page_mask = (1u << 20) - 1;
		if (io == umax || (io & io_page_mask) || iomap_table.ea[io >> 20] != ea)
		{
			// An old reverse entry can point at an IO page that
			// already maps a different EA. Remove only this stale
			// entry and report the lost EA, never that other page.
			if (io != umax)
				iomap_table.io[ea_page].release(-1);
			const u32 affected = tiles_overlapping_physical_ranges_locked(physical);
			auto interpretations = physical;
			collect_tile_io_ranges_locked(affected, interpretations);
			advance_tile_revisions_locked(affected);
			queue_tile_io_ranges_locked(interpretations);
			return umax;
		}
		const u32 io_page = io >> 20;
		add_io_page(physical, iomap_table.ea[io_page]);
		const u32 affected = tiles_overlapping_physical_ranges_locked(physical) |
			affected_main_tiles(tiles, io_page, 1, [](u32) { return true; });
		auto interpretations = physical;
		collect_tile_io_ranges_locked(affected, interpretations);
		iomap_table.io[ea_page].release(-1);
		iomap_table.ea[io_page].release(-1);
		collect_tile_io_ranges_locked(affected, interpretations);
		advance_tile_revisions_locked(affected);
		queue_tile_io_ranges_locked(interpretations);
		return io_page;
	}

	bool fw_device_state::overlaps_main_memory_tile(const utils::address_range32& range) const
	{
		if (!range.valid() || !g_cfg.video.handle_tiled_memory)
			return false;
		reader_lock lock(m_tile_mapping_mutex);
		return overlaps_main_memory_tile_locked(range);
	}

	bool fw_device_state::overlaps_main_memory_tile_locked(const utils::address_range32& range) const
	{
		for (const auto& tile : tiles)
		{
			if (tile.bound && tile.location == CELL_GCM_LOCATION_MAIN &&
				any_mapped_tile_range(*this, tile, [&](const auto& mapped) { return mapped.overlaps(range); }))
				return true;
		}
		return false;
	}

	bool fw_device_state::overlaps_main_io_tile(const utils::address_range32& offsets) const
	{
		if (!offsets.valid() || !g_cfg.video.handle_tiled_memory)
			return false;
		reader_lock lock(m_tile_mapping_mutex);
		return overlaps_main_io_tile_locked(offsets);
	}

	bool fw_device_state::overlaps_main_io_tile_locked(const utils::address_range32& offsets) const
	{
		return std::any_of(std::begin(tiles), std::end(tiles), [&](const GcmTileInfo& tile)
		{
			return tile.bound && tile.location == CELL_GCM_LOCATION_MAIN && tile.size &&
				u64(tile.offset) + tile.size <= (1ull << 32) &&
				offsets.overlaps(utils::address_range32::start_length(tile.offset, tile.size));
		});
	}

	std::optional<contiguous_tile_mapping> fw_device_state::tile_mapping_read_guard::find_contiguous_main_tile(
		const utils::address_range32& range) const
	{
		return m_fw.find_contiguous_main_tile_locked(range);
	}

	std::optional<contiguous_tile_mapping> fw_device_state::tile_mapping_read_guard::find_contiguous_main_tile_at_io_start(
		u32 io_offset) const
	{
		return m_fw.find_contiguous_main_tile_at_io_start_locked(io_offset);
	}

	std::optional<contiguous_tile_mapping> fw_device_state::find_contiguous_main_tile_at_io_start_locked(
		u32 io_offset) const
	{
		const u32 ea = iomap_table.get_addr(io_offset);
		if (ea >= constants::local_mem_base)
			return {};
		const auto tile = find_contiguous_main_tile_locked(utils::address_range32::start_length(ea, 1));
		if (!tile || tile->descriptor.offset != io_offset || tile->base_address != ea ||
			u64(ea) + tile->descriptor.size > constants::local_mem_base)
			return {};
		const auto whole = find_contiguous_main_tile_locked(
			utils::address_range32::start_length(ea, tile->descriptor.size));
		if (!whole || whole->slot != tile->slot)
			return {};
		// Require every page's reverse entry to agree with the original
		// IO window as well as with the forward contiguous mapping.
		constexpr u64 io_page = 1ull << 20;
		const u64 io_end = u64(io_offset) + tile->descriptor.size;
		for (u64 offset = io_offset; offset < io_end; offset = (offset & ~(io_page - 1)) + io_page)
		{
			const u32 addr = static_cast<u32>(u64(ea) + offset - io_offset);
			if (iomap_table.get_addr(static_cast<u32>(offset)) != addr ||
				iomap_table.io[addr >> 20] != static_cast<u32>(offset & ~(io_page - 1)))
				return {};
		}
		// A matching reverse entry identifies the selected IO page, not
		// all forward aliases. Another IO window must not reach any
		// byte in this tile envelope, including unused row padding.
		if (main_io_points_into_locked(utils::address_range32::start_length(ea, tile->descriptor.size),
			static_cast<u32>(io_offset / io_page), static_cast<u32>((io_end - 1) / io_page)))
			return {};
		return whole;
	}

	bool fw_device_state::tile_mapping_read_guard::matches_linear_main_range(u32 io_offset,
		const utils::address_range32& range) const
	{
		constexpr u64 io_page = 1ull << 20;
		if (!range.valid() || range.end >= constants::local_mem_base ||
			u64(io_offset) + range.length() > (1ull << 32))
			return false;
		const auto io = utils::address_range32::start_length(io_offset, range.length());
		if (m_fw.overlaps_main_io_tile_locked(io) || m_fw.overlaps_main_memory_tile_locked(range))
			return false;

		// Verify at each crossed IO page, not just at the first byte.
		// The reverse check also refuses an EA whose primary IO identity
		// differs from the command's original DMA window.
		for (u64 offset = io.start; offset <= io.end; offset = (offset & ~(io_page - 1)) + io_page)
		{
			const u32 ea = static_cast<u32>(u64(range.start) + offset - io.start);
			if (m_fw.iomap_table.get_addr(static_cast<u32>(offset)) != ea ||
				m_fw.iomap_table.io[ea >> 20] != static_cast<u32>(offset & ~(io_page - 1)))
				return false;
		}
		return true;
	}

	bool fw_device_state::tile_mapping_read_guard::matches_unaliased_linear_main_range(u32 io_offset,
		const utils::address_range32& range) const
	{
		return matches_linear_main_range(io_offset, range) &&
			!m_fw.main_io_points_into_locked(range, io_offset >> 20,
				static_cast<u32>((u64(io_offset) + range.length() - 1) >> 20));
	}

	bool fw_device_state::tile_mapping_read_guard::matches_linear_local_range(u32 local_offset,
		const utils::address_range32& range) const
	{
		return m_fw.matches_linear_local_range_locked(local_offset, range);
	}

	bool fw_device_state::tile_mapping_read_guard::matches_unowned_linear_local_range(u32 local_offset,
		const utils::address_range32& range) const
	{
		const auto& writer = m_fw.m_local_write_range;
		return (!writer || !writer->overlaps(range)) &&
			m_fw.matches_linear_local_range_locked(local_offset, range) && !m_fw.main_io_points_into_locked(range);
	}

	bool fw_device_state::tile_mapping_read_guard::matches_unowned_transparent_local_tile(u32 local_offset,
		const utils::address_range32& range, u32 pitch, u32 row_bytes) const
	{
		const auto envelope = m_fw.transparent_local_tile_locked(local_offset, range, pitch, row_bytes);
		const auto& writer = m_fw.m_local_write_tile_footprint ? m_fw.m_local_write_tile_footprint : m_fw.m_local_write_range;
		return envelope && (!writer || !writer->overlaps(*envelope));
	}

	std::optional<utils::address_range32> fw_device_state::transparent_local_tile_locked(u32 local_offset,
		const utils::address_range32& range, u32 pitch, u32 row_bytes) const
	{
		const u64 base = constants::local_mem_base;
		if (!g_cfg.video.handle_tiled_memory || !range.valid() || base + local_offset != range.start ||
			range.end >= base + local_mem_size || !pitch || row_bytes > pitch ||
			(row_bytes && range.length() % pitch != row_bytes % pitch))
			return {};
		// Callers without an active width still require a row-aligned
		// origin. The CPU blit provides its exact active row width.
		const u32 used_row_bytes = row_bytes ? row_bytes : pitch;

		utils::address_range32 envelope;
		for (const auto& tile : tiles)
		{
			if (!tile.bound || !tile.size || tile.location != CELL_GCM_LOCATION_LOCAL)
				continue;
			const u64 first = base + tile.offset, end = first + tile.size;
			if (first > range.end || end <= range.start)
				continue;
			if (envelope.valid() || end > base + local_mem_size || end > (1ull << 32) ||
				first > range.start || end <= range.end ||
				tile.pitch != pitch || used_row_bytes > pitch - (local_offset - tile.offset) % pitch ||
				tile.comp != gcm::CELL_GCM_COMPMODE_DISABLED)
				return {};
			envelope = utils::address_range32::start_length(static_cast<u32>(first), tile.size);
		}
		if (!envelope.valid() || main_io_points_into_locked(envelope))
			return {};
		// Check for aliases anywhere in the tile envelope, including
		// outside the texture rows. LOCAL CPU access itself stays linear.
		u32 overlapping = 0;
		for (const auto& tile : tiles)
		{
			if (tile.bound && tile.size && tile.location == CELL_GCM_LOCATION_LOCAL &&
				base + tile.offset <= envelope.end && base + tile.offset + tile.size > envelope.start)
				++overlapping;
		}
		return overlapping == 1 ? std::optional{envelope} : std::nullopt;
	}

	bool fw_device_state::tile_mapping_read_guard::matches_unowned_adjacent_transparent_local_tiles(
		u32 local_offset, const utils::address_range32& range, u32 pitch, u32 row_bytes) const
	{
		const u64 base = constants::local_mem_base;
		if (!range.valid() || base + local_offset != range.start ||
			range.end >= base + m_fw.local_mem_size || !row_bytes || !pitch || row_bytes > pitch ||
			range.length() < row_bytes || (range.length() - row_bytes) % pitch)
			return false;

		u64 first = range.start;
		const u64 limit = u64(range.end) + 1;
		for (u32 count = 1; count <= 4; ++count)
		{
			u64 tile_end = 0;
			for (const auto& tile : m_fw.tiles)
			{
				if (!tile.bound || !tile.size || tile.location != CELL_GCM_LOCATION_LOCAL)
					continue;
				const u64 start = base + tile.offset;
				const u64 end = start + tile.size;
				if (start <= first && first < end)
				{
					if (tile_end || (count > 1 && start != first))
						return false;
					tile_end = end;
				}
			}
			if (!tile_end)
				return false;

			// A crossing follows a complete logical row, including
			// the gap up to the next row. Exclude that gap from the
			// checked active range; the callee still proves the envelope.
			const bool last = limit <= tile_end;
			const u64 span = last ? limit - first : tile_end - first;
			if (!last && (span < pitch || span % pitch))
				return false;
			const u64 used = last ? span : span - pitch + row_bytes;
			const auto active = utils::address_range32::start_length(static_cast<u32>(first), static_cast<u32>(used));
			if (!matches_unowned_transparent_local_tile(static_cast<u32>(first - base), active, pitch, row_bytes))
				return false;
			if (last)
				return count > 1;
			first = tile_end;
		}
		return false;
	}

	std::optional<tile_io_invalidations> fw_device_state::tile_mapping_read_guard::local_vm_losses(
		const local_write_mapping_lease& lease, u32 local_offset, const utils::address_range32& range) const
	{
		const auto& live = m_fw.m_local_write_range;
		if (lease.m_fw != &m_fw || !m_fw.m_local_write_revision ||
			lease.m_revision != m_fw.m_local_write_revision || !live ||
			range.start != live->start || range.end != live->end)
			return {};
		if (const auto& owned_tile = m_fw.m_local_write_tile_footprint)
		{
			const auto tile = m_fw.transparent_local_tile_locked(local_offset, range, lease.m_pitch, lease.m_row_bytes);
			if (!tile || tile->start != owned_tile->start || tile->end != owned_tile->end)
				return {};
		}
		else if (!m_fw.matches_linear_local_range_locked(local_offset, range))
			return {};
		return m_fw.m_lost_local_backing;
	}

	bool fw_device_state::main_io_points_into_locked(const utils::address_range32& range,
		u32 first_proven_page, u32 last_proven_page) const
	{
		// A primary reverse entry does not rule out another forward page.
		// Ignore only the pages already proved to belong to this window.
		for (u32 page = 0; page < iomap_table.ea.size(); ++page)
		{
			if (page >= first_proven_page && page <= last_proven_page)
				continue;
			const u32 ea = iomap_table.ea[page].load();
			if (ea != umax && u64(ea) + (1u << 20) > range.start && ea <= range.end)
				return true;
		}
		return false;
	}

	bool fw_device_state::matches_linear_local_range_locked(u32 local_offset,
		const utils::address_range32& range) const
	{
		const u64 local_base = constants::local_mem_base;
		if (!range.valid() || local_base + local_offset != range.start ||
			u64(range.end) >= local_base + local_mem_size ||
			overlaps_main_memory_tile_locked(range))
			return false;

		return std::none_of(std::begin(tiles), std::end(tiles), [&](const GcmTileInfo& tile)
		{
			return tile.location == CELL_GCM_LOCATION_LOCAL &&
				any_mapped_tile_range(*this, tile, [&](const auto& mapped) { return mapped.overlaps(range); });
		});
	}

	std::optional<tile_write_vm_losses> fw_device_state::tile_mapping_read_guard::vm_losses(
		const tile_write_mapping_lease& lease, const contiguous_tile_mapping& plan,
		const utils::address_range32& ea, u32 io_offset) const
	{
		return m_fw.tile_vm_losses_locked(lease, plan, ea, io_offset);
	}

	std::optional<tile_write_vm_losses> fw_device_state::tile_vm_losses_locked(const tile_write_mapping_lease& lease,
		const contiguous_tile_mapping& plan, const utils::address_range32& ea, u32 io_offset) const
	{
		if (!g_cfg.video.handle_tiled_memory || !lease.covers(*this, plan, ea, io_offset) ||
			plan.slot >= limits::tiles_count ||
			!(m_active_tile_writers & (1u << plan.slot)))
			return {};
		const auto& recorded = m_lost_tile_backing[plan.slot];
		const auto& live = tiles[plan.slot];
		const auto& old = plan.descriptor;
		if (!recorded.count || !live.bound || live.location != old.location || live.offset != old.offset ||
			live.size != old.size || live.pitch != old.pitch || live.comp != old.comp ||
			live.base != old.base || live.bank != old.bank)
			return {};
		if (!recorded.destroyed)
			return m_tile_revisions[plan.slot] == plan.revision ? std::optional{recorded} : std::nullopt;

		// Slots with a claim cannot be changed by regular IO/tile calls.
		// The exact IO→EA identity of each surviving bucket is still
		// checked; a lost reverse alias is not proof that another EA died.
		for (u32 i = 0; i < recorded.count; ++i)
		{
			if (recorded.destroyed & (1ull << i))
				continue;
			const u32 begin = std::max((recorded.first + i) << 20, plan.base_address);
			const u64 offset = u64(live.offset) + begin - plan.base_address;
			if (offset >= u64(live.offset) + live.size || iomap_table.get_addr(static_cast<u32>(offset)) != begin)
				return {};
		}
		return recorded;
	}

	std::optional<contiguous_tile_mapping> fw_device_state::find_contiguous_main_tile_locked(
		const utils::address_range32& range) const
	{
		if (!range.valid() || !g_cfg.video.handle_tiled_memory)
			return {};
		std::optional<contiguous_tile_mapping> match;
		for (u32 slot = 0; slot < limits::tiles_count; ++slot)
		{
			const auto& tile = tiles[slot];
			if (!tile.bound || tile.location != CELL_GCM_LOCATION_MAIN)
				continue;

			const u32 base = iomap_table.get_addr(tile.offset);
			u64 covered = 0;
			bool contiguous = base != umax;
			bool overlaps = false;
			any_mapped_tile_range(*this, tile, [&](const auto& mapped)
			{
				overlaps |= mapped.overlaps(range);
				contiguous &= u64(base) + covered == mapped.start;
				covered += mapped.length();
				return false;
			});
			if (!overlaps)
				continue;
			if (match || !contiguous || covered != tile.size ||
				range.start < base || u64(range.end) >= u64(base) + tile.size)
				return {};
			match = contiguous_tile_mapping{tile, base, slot, m_tile_revisions[slot]};
		}
		return match;
	}

	utils::address_range32 GCM_tile_reference::tile_align(const utils::address_range32& range) const
	{
		const auto alignment = 64 * tile->pitch;
		const u32 start_offset = rsx::align_down2(range.start - base_address, alignment);
		const u32 end_offset = rsx::align2(range.end - base_address + 1, alignment);

		return utils::address_range32::start_length(start_offset + base_address, end_offset - start_offset);
	}
}
