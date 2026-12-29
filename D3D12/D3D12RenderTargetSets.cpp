#ifdef _MSC_VER
#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12RenderTargetSets.h"
#include "Emu/Memory/vm.h"
#include "Emu/System.h"
#include "Emu/RSX/Core/RSXRenderBackend.h"
#include "Emu/RSX/Core/RSXReservationLock.hpp"
#include "../rsx_methods.h"

#include <D3D12.h>
#include <cstdlib>
#include "D3D12GSRender.h"
#include "D3D12CpuProfile.h"
#include "D3D12RuntimeStatus.h"
#include "D3D12Formats.h"
#include "D3D12MaskedClear.h"
#include "D3D12ClearLoad.h"
#include "D3D12Readback.h"
#include "D3D12SurfaceReadbackBatch.h"
#include "D3D12MSAA.h"
#include "D3D12SamplePositions.h"
#include "D3D12SurfaceRestore.h"
#include "D3D12GuestSurfaceGrid.h"
#include "../Common/TextureUtils.h"

namespace d3d12
{
rsx::surface_scaling_config_t resolution_policy()
{
    return {static_cast<u16>(g_cfg.video.strict_rendering_mode?100:g_cfg.video.resolution_scale_percent.get()),
        static_cast<u16>(g_cfg.video.min_scalable_dimension.get())};
}
guest_extent host_size(UINT w,UINT h)
{
    const auto policy=resolution_policy();
    const UINT scale=std::max(w,h)>policy.min_scalable_dimension?policy.scale_percent:100;
    if(!w||!h||UINT64(w)*scale/100>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||UINT64(h)*scale/100>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("D3D12 scaled framebuffer exceeds texture dimension limit");
    const auto [x,y]=rsx::apply_resolution_scale<true>(policy,u16(w),u16(h));return {x,y};
}
}

namespace
{
	u32 get_max_depth_value(rsx::surface_depth_format2 format)
	{
		switch (format)
		{
		case rsx::surface_depth_format2::z16_uint:
		case rsx::surface_depth_format2::z16_float: return 0xFFFF;
		case rsx::surface_depth_format2::z24s8_uint:
		case rsx::surface_depth_format2::z24s8_float: return 0xFFFFFF;
		}
		fmt::throw_exception("Unknown depth format");
	}

	u8 get_clear_stencil(u32 register_value)
	{
		return register_value & 0xff;
	}

	size_t get_aligned_pitch(rsx::surface_color_format format, u32 width)
	{
		switch (format)
		{
		case rsx::surface_color_format::b8: return utils::align(width, 256);
		case rsx::surface_color_format::g8b8:
		case rsx::surface_color_format::x1r5g5b5_o1r5g5b5:
		case rsx::surface_color_format::x1r5g5b5_z1r5g5b5:
		case rsx::surface_color_format::r5g6b5: return utils::align(width * 2, 256);
		case rsx::surface_color_format::a8b8g8r8:
		case rsx::surface_color_format::x8b8g8r8_o8b8g8r8:
		case rsx::surface_color_format::x8b8g8r8_z8b8g8r8:
		case rsx::surface_color_format::x8r8g8b8_o8r8g8b8:
		case rsx::surface_color_format::x8r8g8b8_z8r8g8b8:
		case rsx::surface_color_format::x32:
		case rsx::surface_color_format::a8r8g8b8: return utils::align(width * 4, 256);
		case rsx::surface_color_format::w16z16y16x16: return utils::align(width * 8, 256);
		case rsx::surface_color_format::w32z32y32x32: return utils::align(width * 16, 256);
		}
		fmt::throw_exception("Unknown color surface format");
	}

	size_t get_packed_pitch(rsx::surface_color_format format, u32 width)
	{
		switch (format)
		{
		case rsx::surface_color_format::b8: return width;
		case rsx::surface_color_format::g8b8:
		case rsx::surface_color_format::x1r5g5b5_o1r5g5b5:
		case rsx::surface_color_format::x1r5g5b5_z1r5g5b5:
		case rsx::surface_color_format::r5g6b5: return width * 2;
		case rsx::surface_color_format::a8b8g8r8:
		case rsx::surface_color_format::x8b8g8r8_o8b8g8r8:
		case rsx::surface_color_format::x8b8g8r8_z8b8g8r8:
		case rsx::surface_color_format::x8r8g8b8_o8r8g8b8:
		case rsx::surface_color_format::x8r8g8b8_z8r8g8b8:
		case rsx::surface_color_format::x32:
		case rsx::surface_color_format::a8r8g8b8: return width * 4;
		case rsx::surface_color_format::w16z16y16x16: return width * 8;
		case rsx::surface_color_format::w32z32y32x32: return width * 16;
		}
		fmt::throw_exception("Unknown color surface format");
	}
}

namespace
{
	template <usz N = 4>
	std::array<u8, N> pack_guest_d24s8_clear_word(u32 z, u8 stencil)
	{
		return {static_cast<u8>(z >> 16), static_cast<u8>(z >> 8), static_cast<u8>(z), stencil};
	}

	u8 stored_native_clear_mask(rsx::surface_color_format format, u32 mask)
	{
		return d3d12::stored_color_write_mask(format, (mask & 0x10 ? D3D12_COLOR_WRITE_ENABLE_RED : 0) |
			(mask & 0x20 ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
			(mask & 0x40 ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) |
			(mask & 0x80 ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0));
	}

	bool matches_integer_guest_clear_local(const rsx::fw_device_state::tile_mapping_read_guard& mapping,
		u32 offset, const utils::address_range32& range, rsx::surface_row_span rows, bool is_d16)
	{
		static const bool adjacent_d16 = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH16_MSAA_GUEST_CLEAR_LOCAL_ADJACENT");
			return value && value[0] == '1' && !value[1];
		}();
		static const bool adjacent_d24 = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH24S8_MSAA_GUEST_CLEAR_LOCAL_ADJACENT");
			return value && value[0] == '1' && !value[1];
		}();
		if (is_d16 && ((offset | rows.pitch | rows.row_bytes) & 1))
			return false;
		return mapping.matches_unowned_transparent_local_tile(offset, range, rows.pitch, rows.row_bytes) ||
			((is_d16 ? adjacent_d16 : adjacent_d24) &&
				mapping.matches_unowned_adjacent_transparent_local_tiles(offset, range, rows.pitch, rows.row_bytes));
	}

	bool paired_msaa_adjacent_color()
	{
		static const bool enabled = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_PAIRED_MSAA_GUEST_CLEAR_ADJACENT_COLOR");
			return value && value[0] == '1' && !value[1];
		}();
		return enabled;
	}

	bool paired_msaa_adjacent_depth()
	{
		static const bool enabled = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_PAIRED_MSAA_GUEST_CLEAR_ADJACENT_DEPTH");
			return value && value[0] == '1' && !value[1];
		}();
		return enabled;
	}

	bool paired_msaa_disjoint_ea()
	{
		static const bool enabled = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_PAIRED_MSAA_GUEST_CLEAR_DISJOINT_EA");
			return value && value[0] == '1' && !value[1];
		}();
		return enabled;
	}

	bool d16_msaa_clear_main_adjacent()
	{
		static const bool enabled = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH16_MSAA_GUEST_CLEAR_ADJACENT");
			return value && value[0] == '1' && !value[1];
		}();
		return enabled;
	}

	bool d16_msaa_clear_main_disjoint()
	{
		static const bool enabled = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH16_MSAA_GUEST_CLEAR_DISJOINT_EA");
			return value && value[0] == '1' && !value[1];
		}();
		return enabled;
	}

	std::array<float, 4> tiled_rgb565_clear_value(u8 high, u8 low)
	{
		// NV4097 gives packed RGB565 in the low two register bytes.
		// Use each native UNORM's full precision, not 8-bit RGB expansion.
		const u16 value = (u16(high) << 8) | low;
		return {((value >> 11) & 31) / 31.f, ((value >> 5) & 63) / 63.f, (value & 31) / 31.f, 1.f};
	}
}

bool D3D12GSRender::eligible_tiled_integer_msaa_guest_clear(u32 arg)
{
	static const bool enable_d24 = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH24S8_MSAA_GUEST_CLEAR");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool enable_d16 = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH16_MSAA_GUEST_CLEAR");
		return value && value[0] == '1' && !value[1];
	}();
	const auto& layout = m_ctx->fb.layout;
	const auto& source = m_ctx->fb.memory_sources.zeta;
	const u32 samples = rsx::d3d12_sample_count(layout.aa_mode);
	auto& fw = *m_ctx->rsxthr;
	const u32 address = layout.zeta_address;
	const bool is_d16 = layout.depth_format == rsx::surface_depth_format2::z16_uint;
	const bool is_d24 = layout.depth_format == rsx::surface_depth_format2::z24s8_uint;
	const bool depth = (arg & 1u) != 0;
	const bool stencil = (arg & 2u) && m_ctx->draw_state.clear.stencil_write_mask;
	if (!(is_d16 ? enable_d16 && arg == 1u :
			is_d24 && enable_d24 && (depth || stencil) && !(arg & ~3u)) ||
		(samples != 2 && samples != 4) ||
		!d3d12::allow_shared_msaa() || !g_cfg.core.rsx_accurate_res_access ||
		!fw.is_current_thread() || d3d12::resolution_policy().scale_percent != 100 ||
		m_ctx->fb.current_context != rsx::context_clear_depth ||
		!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid) ||
		layout.raster_type != rsx::surface_raster_type::linear || !layout.width || !layout.height ||
		std::any_of(layout.color_addresses.begin(), layout.color_addresses.end(), [](u32 ea) { return ea != 0; }) ||
		!address || (!source.is_main_for(address) && !source.is_local_for(address)) ||
		has_tiled_attachment() || has_pending_tiled_vm_unmap() ||
		m_scene_capture_enabled || m_scene_capture.active() || fw.capture_current_frame || m_active_query ||
		m_ctx->cond_render.hw_cond_active)
		return false;

	if (m_targets_bound)
	{
		static const bool allow_prior_binding = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH24S8_MSAA_GUEST_CLEAR_TRACKED_BINDINGS");
			return value && value[0] == '1' && !value[1];
		}();
		if (!allow_prior_binding || is_d16)
			return false;
		const auto& cache = surface_cache();
		if (cache.transient_color_slots() || cache.m_shared_draw_color_count || cache.m_shared_guest_clear)
			return false;
		const auto tracked = [&](const auto& binding)
		{
			const auto& [ea, image] = binding;
			if (!image)
				return true;
			const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
			const auto it = m_watched_surfaces.find(key);
			if (it == m_watched_surfaces.end() || it->second.owner != m_ctx ||
				it->second.address != ea || it->second.resource.Get() != image ||
				it->second.tiled || it->second.shared_writeback_pending)
				return false;
			const auto grid = watched_grid(it->second);
			const u64 size = grid.occupied_bytes();
			if (!grid.valid() || !size || size > UINT32_MAX || u64(ea) + size > (1ull << 32))
				return false;
			const auto keys = m_guest_pages.surface_hits(ea, static_cast<u32>(size));
			return std::find(keys.begin(), keys.end(), key) != keys.end();
		};
		if (!tracked(cache.m_bound_depth_stencil) ||
			!std::all_of(cache.m_bound_render_targets.begin(), cache.m_bound_render_targets.end(), tracked))
			return false;
	}
	const auto rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_zeta_pitch,
		layout.color_format, layout.depth_format, true);
	const u64 length = rows.occupied_bytes();
	if (!rows.valid() || length > UINT32_MAX || u64(source.offset) + length > (1ull << 32))
		return false;
	if (is_d16 && source.is_main_for(address) && d16_msaa_clear_main_adjacent() && d16_msaa_clear_main_disjoint())
	{
		if (u64(address) + rows.row_bytes > rsx::constants::local_mem_base)
			return false;
		const auto first = utils::address_range32::start_length(address, rows.row_bytes);
		const auto mapping = fw.read_tile_mapping();
		const auto tile = mapping.find_contiguous_main_tile(first);
		return tile && d3d12::tile_transfer_matches_io(*tile, source.offset, first);
	}
	if (u64(address) + length > (1ull << 32))
		return false;
	const u32 bytes = static_cast<u32>(length);
	if (source.is_local_for(address))
	{
		static const bool enable_local = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH24S8_MSAA_GUEST_CLEAR_LOCAL");
			return value && value[0] == '1' && !value[1];
		}();
		static const bool enable_local_d16 = []
		{
			const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH16_MSAA_GUEST_CLEAR_LOCAL");
			return value && value[0] == '1' && !value[1];
		}();
		return (is_d16 ? enable_local_d16 : enable_local) &&
			matches_integer_guest_clear_local(fw.read_tile_mapping(), source.offset,
				utils::address_range32::start_length(address, bytes), rows, is_d16);
	}
	return fw.overlaps_main_io_tile(utils::address_range32::start_length(source.offset, bytes)) ||
		fw.overlaps_main_memory_tile(utils::address_range32::start_length(address, bytes));
}

bool D3D12GSRender::try_clear_tiled_integer_msaa_guest(u32 arg, const D3D12_RECT& scissor)
{
	if (!eligible_tiled_integer_msaa_guest_clear(arg))
		return false;
	const auto& layout = m_ctx->fb.layout;
	const auto& source = m_ctx->fb.memory_sources.zeta;
	const bool is_d16 = layout.depth_format == rsx::surface_depth_format2::z16_uint;
	const u32 word = is_d16 ? 2 : 4;
	const u32 samples = rsx::d3d12_sample_count(layout.aa_mode);
	const auto& fw = *m_ctx->rsxthr;
	const auto rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_zeta_pitch,
		layout.color_format, layout.depth_format, true);
	const auto bound = [](LONG edge, u16 limit) { return static_cast<u32>(std::clamp<LONG>(edge, 0, limit)); };
	const u32 x1 = bound(scissor.left, layout.width), x2 = bound(scissor.right, layout.width);
	const u32 y1 = bound(scissor.top, layout.height), y2 = bound(scissor.bottom, layout.height);
	const bool empty = x1 >= x2 || y1 >= y2;

	// A clear updates every sample within the clip. No conversion to
	// a floating-point depth or dependence on host sample positions.
	const u32 sy = samples / 2;
	const rsx::surface_grid_rect rect{x1 * 2, y1 * sy, empty ? 0u : (x2 - x1) * 2, empty ? 0u : (y2 - y1) * sy};
	const auto& clear = m_ctx->draw_state.clear;
	const u8 stencil_mask = (arg & 2u) ? clear.stencil_write_mask : 0;
	const u8 z_mask = (arg & 1u) ? 0xff : 0;
	const u32 z = z_mask ? m_ctx->register_state->z_clear_value(!is_d16) : 0;
	if (is_d16 && z > 0xffff)
		return false;
	const auto value = is_d16 ? std::array<u8, 4>{static_cast<u8>(z >> 8), static_cast<u8>(z)} :
		pack_guest_d24s8_clear_word(z, clear.stencil_value);
	const auto clear_word = std::span<const u8>(value).first(word);
	const rsx::surface_byte_authority mask = is_d16
		? rsx::surface_byte_authority{{0xff, 0xff}, 2}
		: rsx::surface_byte_authority{{z_mask, z_mask, z_mask, stencil_mask}, 4};
	if (source.is_local_for(layout.zeta_address))
	{
		const u32 address = layout.zeta_address;
		const u32 bytes = static_cast<u32>(rows.occupied_bytes());
		const auto range = utils::address_range32::start_length(address, bytes);
		if (!m_cpu_access_queue.can_read_protected_guest_baseline() ||
			!m_guest_pages.surface_hits(address, bytes).empty())
			return false;
		if (empty)
			return true;
		invalidate_context_textures(address, bytes);
		const vm::mapped_range_pin pin(address, bytes, true);
		if (!d3d12::pinned_private_guest_backing(pin, {address, bytes}))
			return false;
		const auto mapping = fw.read_tile_mapping();
		if (!matches_integer_guest_clear_local(mapping, source.offset, range, rows, is_d16))
			return false;

		// Firmware exposes LOCAL tile bytes transparently to CPU access.
		// Never apply the MAIN permutation to these physical rows.
		const u32 line_bytes = rect.width * word;
		const u32 first = address + rect.y * rows.pitch + rect.x * word;
		for (u32 y = 0; y < rect.height; ++y)
			if (!pin.prepare_host_write(first + y * rows.pitch, line_bytes))
				return false;
		for (u32 y = 0; y < rect.height; ++y)
		{
			const d3d12::tile_transfer_run run{first + y * rows.pitch, 0, line_bytes};
			d3d12::fill_prepared_tiled_runs(std::span<const d3d12::tile_transfer_run>(&run, 1), clear_word, mask);
		}
		return true;
	}

	const auto plan = d3d12::plan_tile_transfer(fw, source.offset, layout.zeta_address, rows, word);
	static const bool adjacent = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH24S8_MSAA_GUEST_CLEAR_ADJACENT");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool disjoint = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_DEPTH24S8_MSAA_GUEST_CLEAR_DISJOINT_EA");
		return value && value[0] == '1' && !value[1];
	}();
	const auto batch = !plan && (is_d16 ? d16_msaa_clear_main_adjacent() : adjacent)
		? d3d12::plan_adjacent_tile_transfer(fw, source.offset, layout.zeta_address, rows,
			word, is_d16 ? d16_msaa_clear_main_disjoint() : disjoint)
		: std::nullopt;
	if ((!plan && !batch) || !m_cpu_access_queue.can_read_protected_guest_baseline())
		return false;
	const usz count = plan ? 1 : batch->count;
	const auto part_for = [&](usz i) -> const d3d12::tile_transfer_plan& { return plan ? *plan : *batch->parts[i]; };
	rsx::main_reservation_spans ranges{};
	for (usz i = 0; i < count; ++i)
	{
		const auto& part = part_for(i);
		// Unrelated watches may remain. Refuse owners on the complete
		// physical descriptor before taking pins or the firmware guard.
		if (!m_guest_pages.surface_hits(part.tile.base_address, part.tile.descriptor.size).empty())
			return false;
		const auto range = d3d12::tile_transfer_pin_range(part);
		if (!range)
			return false;
		ranges[i] = utils::address_range32::start_length(range->address, static_cast<u32>(range->size));
	}
	if (empty)
		return true;
	const auto spans = rsx::plan_main_reservation_spans(ranges, 32 * 1024 * 1024);
	if (!spans)
		return false;

	for (usz i = 0; i < count; ++i)
		for (const auto& page : d3d12::tile_transfer_watch_ranges(part_for(i)))
			invalidate_context_textures(page.address, static_cast<u32>(page.size));

	const rsx::exact_main_reservation reserve(*spans);
	std::array<std::optional<vm::mapped_range_pin>, d3d12::adjacent_tile_transfer_plan::max_tiles> pins{};
	for (usz i = 0; i < count; ++i)
		pins[i].emplace(ranges[i].start, ranges[i].length(), true);
	const auto mapping = fw.read_tile_mapping();
	if (batch)
	{
		const auto pin_for = [&](usz i) -> const vm::mapped_range_pin& { return *pins[i]; };
		return d3d12::fill_adjacent_tiled_guest_words(mapping, *batch, pin_for, rect, clear_word, mask);
	}
	if (!d3d12::unique_tile_transfer_envelope(mapping, *plan))
		return false;
	const auto backing = d3d12::stamp_tile_transfer_backing(*pins[0], mapping, *plan);
	return backing && d3d12::fill_tiled_guest_words(*pins[0], mapping, *plan, *backing, rect, clear_word, mask);
}

std::optional<u8> D3D12GSRender::eligible_tiled_paired_msaa_guest_clear() const
{
	static const bool enabled = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_COLOR_D24S8_MSAA_GUEST_CLEAR");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool paired_d16 = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_COLOR_D16_MSAA_GUEST_CLEAR");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool local_depth = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_COLOR_D24S8_MSAA_GUEST_CLEAR_LOCAL_DEPTH");
		return value && value[0] == '1' && !value[1];
	}();
	const auto& layout = m_ctx->fb.layout;
	const auto& clear = m_ctx->draw_state.clear;
	const auto& sources = m_ctx->fb.memory_sources;
	const auto& fw = *m_ctx->rsxthr;
	const u32 samples = rsx::d3d12_sample_count(layout.aa_mode);
	const bool is_d16 = layout.depth_format == rsx::surface_depth_format2::z16_uint;
	const bool is_d24 = layout.depth_format == rsx::surface_depth_format2::z24s8_uint;
	if (!(is_d16 ? paired_d16 : (is_d24 && enabled)) ||
		(is_d16 && (clear.mask & 2u)) || (samples != 2 && samples != 4) || !(clear.mask & 1u) ||
		!stored_native_clear_mask(layout.color_format, clear.color_mask) ||
		m_ctx->fb.current_context != rsx::context_clear_all || !d3d12::allow_shared_msaa() ||
		!g_cfg.core.rsx_accurate_res_access || d3d12::resolution_policy().scale_percent != 100 ||
		!fw.is_current_thread() || !m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid) ||
		(layout.color_format != rsx::surface_color_format::a8r8g8b8 &&
		 layout.color_format != rsx::surface_color_format::a8b8g8r8) ||
		layout.raster_type != rsx::surface_raster_type::linear || !layout.width || !layout.height ||
		m_targets_bound || has_tiled_attachment() || has_pending_tiled_vm_unmap() ||
		m_scene_capture_enabled || m_scene_capture.active() || fw.capture_current_frame ||
		m_active_query || m_ctx->cond_render.hw_cond_active)
		return {};
	const auto slots = rsx::utility::get_rtt_indexes(layout.target);
	if (slots.size() != 1)
		return {};
	const u8 slot = slots.front();
	const auto overlaps_tile = [&](const rsx::framebuffer_memory_source& src, u32 address, u32 pitch, bool depth)
	{
		const auto rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, pitch,
			layout.color_format, layout.depth_format, depth);
		const u64 size = rows.occupied_bytes();
		if (!src.is_main_for(address) || !rows.valid() || size > UINT32_MAX ||
			u64(src.offset) + size > (1ull << 32))
			return false;
		if (paired_msaa_disjoint_ea() && (depth ? paired_msaa_adjacent_depth() : paired_msaa_adjacent_color()))
		{
			// Eligibility checks only the first mapped row. The full
			// planner walks subsequent rows in IO order, not by EA.
			if (u64(address) + rows.row_bytes > rsx::constants::local_mem_base)
				return false;
			const auto first = utils::address_range32::start_length(address, rows.row_bytes);
			const auto mapping = fw.read_tile_mapping();
			const auto tile = mapping.find_contiguous_main_tile(first);
			return tile && d3d12::tile_transfer_matches_io(*tile, src.offset, first);
		}
		if (u64(address) + size > (1ull << 32))
			return false;
		const u32 bytes = static_cast<u32>(size);
		return fw.overlaps_main_io_tile(utils::address_range32::start_length(src.offset, bytes)) ||
			fw.overlaps_main_memory_tile(utils::address_range32::start_length(address, bytes));
	};
	if (!overlaps_tile(sources.color[slot], layout.color_addresses[slot], layout.actual_color_pitch[slot], false))
		return {};
	if (!sources.zeta.is_local_for(layout.zeta_address))
		return overlaps_tile(sources.zeta, layout.zeta_address, layout.actual_zeta_pitch, true)
			? std::optional<u8>{slot} : std::nullopt;
	static const bool local_depth16 = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_COLOR_D16_MSAA_GUEST_CLEAR_LOCAL_DEPTH");
		return value && value[0] == '1' && !value[1];
	}();
	if (!(is_d16 ? local_depth16 : local_depth))
		return {};
	const auto rows = d3d12::guest_surface_rows(layout.width, layout.height, samples,
		layout.actual_zeta_pitch, layout.color_format, layout.depth_format, true);
	const u64 occupied = rows.occupied_bytes();
	if (!rows.valid() || occupied > UINT32_MAX || u64(layout.zeta_address) + occupied > (1ull << 32))
		return {};
	const auto range = utils::address_range32::start_length(layout.zeta_address, static_cast<u32>(occupied));
	const auto mapping = fw.read_tile_mapping();
	if ((is_d16 || !mapping.matches_unowned_linear_local_range(sources.zeta.offset, range)) &&
		!matches_integer_guest_clear_local(mapping, sources.zeta.offset, range, rows, is_d16))
		return {};
	return slot;
}

bool D3D12GSRender::try_clear_tiled_paired_msaa_guest(const D3D12_RECT& scissor)
{
	const auto slot = eligible_tiled_paired_msaa_guest_clear();
	if (!slot || !m_cpu_access_queue.can_read_protected_guest_baseline())
		return false;
	const auto& layout = m_ctx->fb.layout;
	const auto& sources = m_ctx->fb.memory_sources;
	const auto& clear = m_ctx->draw_state.clear;
	const auto& fw = *m_ctx->rsxthr;
	const u32 samples = rsx::d3d12_sample_count(layout.aa_mode);
	const bool is_d16 = layout.depth_format == rsx::surface_depth_format2::z16_uint;
	const u32 depth_bytes = is_d16 ? 2 : 4;
	const auto build = [&](const rsx::framebuffer_memory_source& src, u32 address, u32 pitch, bool depth)
	{
		return d3d12::plan_tile_transfer(fw, src.offset, address,
			d3d12::guest_surface_rows(layout.width, layout.height, samples, pitch,
				layout.color_format, layout.depth_format, depth), depth ? depth_bytes : 4);
	};
	const auto color = build(sources.color[*slot], layout.color_addresses[*slot], layout.actual_color_pitch[*slot], false);
	const auto color_batch = !color && paired_msaa_adjacent_color() ?
		d3d12::plan_adjacent_tile_transfer(fw, sources.color[*slot].offset, layout.color_addresses[*slot],
			d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_color_pitch[*slot],
				layout.color_format, layout.depth_format, false), 4, paired_msaa_disjoint_ea()) : std::nullopt;
	const bool depth_local = sources.zeta.is_local_for(layout.zeta_address);
	const auto depth_rows = d3d12::guest_surface_rows(layout.width, layout.height, samples,
		layout.actual_zeta_pitch, layout.color_format, layout.depth_format, true);
	const auto depth = depth_local ? std::nullopt :
		build(sources.zeta, layout.zeta_address, layout.actual_zeta_pitch, true);
	const auto depth_batch = !depth_local && !depth && paired_msaa_adjacent_depth() ?
		d3d12::plan_adjacent_tile_transfer(fw, sources.zeta.offset, layout.zeta_address,
			depth_rows, depth_bytes, paired_msaa_disjoint_ea()) : std::nullopt;
	if ((!color && !color_batch) || (!depth_local && !depth && !depth_batch))
		return false;
	const usz color_count = color ? 1 : color_batch->count;
	const usz depth_count = depth_local ? 0 : (depth ? 1 : depth_batch->count);
	const usz count = color_count + depth_count;
	rsx::main_reservation_spans ranges{};
	if (count > ranges.size())
		return false;
	const auto part_for = [&](usz i) -> const d3d12::tile_transfer_plan&
	{
		if (i < color_count)
			return color ? *color : *color_batch->parts[i];
		return depth ? *depth : *depth_batch->parts[i - color_count];
	};
	const auto envelope = [](const d3d12::tile_transfer_plan& plan)
	{
		return utils::address_range32::start_length(plan.tile.base_address, plan.tile.descriptor.size);
	};
	const auto dr = depth_local ? utils::address_range32::start_length(
		layout.zeta_address, static_cast<u32>(depth_rows.occupied_bytes())) : utils::address_range32{};
	if (depth_local && !m_guest_pages.surface_hits(dr.start, dr.length()).empty())
		return false;
	for (usz i = 0; i < count; ++i)
	{
		const auto& part = part_for(i);
		const auto current = envelope(part);
		if ((depth_local && current.overlaps(dr)) ||
			!m_guest_pages.surface_hits(current.start, current.length()).empty())
			return false;
		for (usz j = 0; j < i; ++j)
			if (part.tile.slot == part_for(j).tile.slot || current.overlaps(envelope(part_for(j))))
				return false;
		const auto region = d3d12::tile_transfer_pin_range(part);
		if (!region)
			return false;
		ranges[i] = utils::address_range32::start_length(region->address, static_cast<u32>(region->size));
	}
	const auto spans = rsx::plan_main_reservation_spans(ranges, 32 * 1024 * 1024);
	if (!spans)
		return false;
	const auto bound = [](LONG edge, u16 limit) { return static_cast<u32>(std::clamp<LONG>(edge, 0, limit)); };
	const u32 x1 = bound(scissor.left, layout.width), x2 = bound(scissor.right, layout.width);
	const u32 y1 = bound(scissor.top, layout.height), y2 = bound(scissor.bottom, layout.height);
	if (x1 >= x2 || y1 >= y2)
		return true;
	const u32 sy = samples / 2;
	const rsx::surface_grid_rect rect{x1 * 2, y1 * sy, (x2 - x1) * 2, (y2 - y1) * sy};
	const auto color_runs = color ? d3d12::select_tile_write_runs(*color, rect) : std::nullopt;
	auto depth_runs = depth ? d3d12::select_tile_write_runs(*depth, rect) :
		std::optional<std::vector<d3d12::tile_transfer_run>>{std::in_place};
	if (depth_local)
	{
		const u32 first = dr.start + rect.y * depth_rows.pitch + rect.x * depth_bytes;
		depth_runs->reserve(rect.height);
		for (u32 y = 0; y < rect.height; ++y)
			depth_runs->push_back({first + y * depth_rows.pitch, 0, rect.width * depth_bytes});
	}
	const auto color_mask = d3d12::shared_guest_color_authority(layout.color_format,
		stored_native_clear_mask(layout.color_format, clear.color_mask));
	if ((color && !color_runs) || !depth_runs || !color_mask || color_mask.word != 4)
		return false;

	const bool abgr = layout.color_format == rsx::surface_color_format::a8b8g8r8;
	const auto color_word = std::array<u8, 4>{clear.color_a, abgr ? clear.color_b : clear.color_r,
		clear.color_g, abgr ? clear.color_r : clear.color_b};
	const u32 z = m_ctx->register_state->z_clear_value(!is_d16);
	if (is_d16 && z > 0xffff)
		return false;
	const auto depth_word = is_d16 ? std::array<u8, 4>{static_cast<u8>(z >> 8), static_cast<u8>(z)} :
		pack_guest_d24s8_clear_word(z, clear.stencil_value);
	const u8 stencil_mask = (clear.mask & 2u) ? clear.stencil_write_mask : 0;
	const auto depth_mask = is_d16 ? rsx::surface_byte_authority{{0xff, 0xff}, 2} :
		rsx::surface_byte_authority{{0xff, 0xff, 0xff, stencil_mask}, 4};
	const auto invalidate = [&](const d3d12::tile_transfer_plan& plan)
	{
		for (const auto& page : d3d12::tile_transfer_watch_ranges(plan))
			invalidate_context_textures(page.address, static_cast<u32>(page.size));
	};
	for (usz i = 0; i < count; ++i)
		invalidate(part_for(i));
	if (depth_local)
		invalidate_context_textures(dr.start, dr.length());

	const rsx::exact_main_reservation reserve(*spans);
	std::array<std::optional<vm::mapped_range_pin>, d3d12::adjacent_tile_transfer_plan::max_tiles> pins{};
	for (usz i = 0; i < count; ++i)
		pins[i].emplace(ranges[i].start, ranges[i].length(), true);
	std::optional<vm::mapped_range_pin> local_pin;
	if (depth_local)
		local_pin.emplace(dr.start, dr.length(), true);
	const auto mapping = fw.read_tile_mapping();
	const auto pin_for = [&](usz i) -> const vm::mapped_range_pin& { return *pins[i]; };
	const auto color_batch_runs = color_batch ?
		d3d12::prepare_adjacent_tiled_guest_clear(mapping, *color_batch, pin_for, rect, color_mask.word) : std::nullopt;
	if (color_batch && !color_batch_runs)
		return false;
	if (color && (!d3d12::unique_tile_transfer_envelope(mapping, *color) ||
		!d3d12::stamp_tile_transfer_backing(pin_for(0), mapping, *color) ||
		!d3d12::prepare_tiled_host_writes(pin_for(0), *color_runs)))
		return false;
	const auto depth_pin_for = [&](usz i) -> const vm::mapped_range_pin& { return pin_for(color_count + i); };
	const auto depth_batch_runs = depth_batch ?
		d3d12::prepare_adjacent_tiled_guest_clear(mapping, *depth_batch, depth_pin_for, rect, depth_mask.word) : std::nullopt;
	if (depth_batch && !depth_batch_runs)
		return false;
	if (depth_local)
	{
		const auto& depth_pin = *local_pin;
		if (!d3d12::pinned_private_guest_backing(depth_pin, {dr.start, dr.length()}) ||
			((is_d16 || !mapping.matches_unowned_linear_local_range(sources.zeta.offset, dr)) &&
				!matches_integer_guest_clear_local(mapping, sources.zeta.offset, dr, depth_rows, is_d16)))
			return false;
		for (const auto& run : *depth_runs)
			if (!depth_pin.prepare_host_write(run.address, run.length))
				return false;
	}
	else if (depth && (!d3d12::unique_tile_transfer_envelope(mapping, *depth) ||
		!d3d12::stamp_tile_transfer_backing(depth_pin_for(0), mapping, *depth) ||
		!d3d12::prepare_tiled_host_writes(depth_pin_for(0), *depth_runs)))
		return false;
	// Both plans and every page are now ready. No operation after the
	// first store may fail or publish only one attachment.
	if (color_batch_runs)
	{
		for (const auto& part : *color_batch_runs)
			d3d12::fill_prepared_tiled_runs(part, color_word, color_mask);
	}
	else
		d3d12::fill_prepared_tiled_runs(*color_runs, color_word, color_mask);
	const auto depth_value = std::span<const u8>(depth_word).first(depth_bytes);
	if (depth_batch_runs)
	{
		for (const auto& part : *depth_batch_runs)
			d3d12::fill_prepared_tiled_runs(part, depth_value, depth_mask);
	}
	else
		d3d12::fill_prepared_tiled_runs(*depth_runs, depth_value, depth_mask);
	return true;
}

void D3D12GSRender::clear_surface(u32 arg)
{
    flush_deferred_blits();

	const auto& clear = m_ctx->draw_state.clear;
	const u8 native_color_mask = stored_native_clear_mask(m_ctx->register_state->surface_color(), clear.color_mask);
	arg = (clear.mask & 3u) | (native_color_mask ? clear.color_mask : 0u);
	if ((arg & 0xf3) == 0) return;
    m_feedback_snapshots.invalidate_all(); m_depth_aliases.invalidate_all(); m_half_aliases.invalidate_all(); m_volume_aliases.invalidate_all();
	const auto& clip = m_ctx->draw_state.scissor;
	D3D12_RECT scissor{clip.x1, clip.y1, clip.x2, clip.y2};
	const auto guest_start = steady_clock::now();
	if (try_clear_tiled_integer_msaa_guest(arg, scissor) || try_clear_tiled_paired_msaa_guest(scissor))
	{
		// Keep earlier views and their protections alive for pending GPU
		// uses, but never report them as the framebuffer for this layout.
		m_targets_bound = false;
		m_targets_dirty = true;
		++m_timers.draw_calls_count;
		m_timers.draw_calls_duration += std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - guest_start).count();
		return;
	}
	reclaim_batch_capacity();
    get_current_resource_storage().pending_gpu_work = true;

	std::chrono::time_point<steady_clock> start_duration = steady_clock::now();

	std::chrono::time_point<steady_clock> rtt_duration_start = steady_clock::now();
	prepare_render_targets(get_current_resource_storage().command_list.Get(), false, m_ctx->fb.current_context);
    if(auto* image=active_framebuffer())
    {const auto d=image->GetDesc();scissor=d3d12::scaled_rect(scissor,d3d12::guest_size(image),{UINT(d.Width),d.Height});}


	if (!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid)) return;
	if (has_tiled_attachment() && !set_tiled_attachment_write_rect(scissor))
	{
		// No clear commands or dirty marks for an empty tiled rectangle.
		if (!flush_and_retire_tiled_attachment())
			fmt::throw_exception("D3D12 could not retire the clipped tiled clear target");
		return;
	}
	if (const u64 depth_key = m_tiled_attachment_keys[0] ? 0 : m_tiled_attachment_keys[1])
	{
		const auto& watch = m_watched_surfaces.at(depth_key);
		const bool depth = (arg & 1u) != 0;
		const u8 stencil_mask = (arg & 2u) ? clear.stencil_write_mask : 0;
		ensure(!(arg & ~3u) && watch.tiled->write_rect &&
			(watch.resource->GetDesc().SampleDesc.Count == 1 ||
			 watch.depth == rsx::surface_depth_format2::z16_uint || !depth) &&
			(!stencil_mask || watch.depth == rsx::surface_depth_format2::z24s8_uint));
		if (depth || stencil_mask)
		{
			watch_bound_surfaces(true, clear_surface_writes{0, {depth, stencil_mask}});
			const auto shape = watch.resource->GetDesc();
			const auto samples = shape.SampleDesc.Count;
			if (samples > 1)
				d3d12::set_sample_positions(m_device.Get(), get_current_resource_storage().command_list.Get(), watch.pattern);
			const bool masked_stencil = stencil_mask && stencil_mask != 0xff;
			if (masked_stencil)
			{
				// ClearDepthStencilView has no bit mask. Use the existing
				// no-color, no-depth-write PSO for the stencil aspect.
				if (!m_masked_clear_cache)
					m_masked_clear_cache = std::make_shared<d3d12::masked_clear_cache>();
				d3d12::record_masked_clear(*m_masked_clear_cache, m_device.Get(),
					get_current_resource_storage().command_list.Get(), surface_cache().current_ds_handle,
					DXGI_FORMAT_D24_UNORM_S8_UINT, samples, static_cast<UINT>(shape.Width), shape.Height, scissor,
					0, {}, stencil_mask, clear.stencil_value);
			}
			const auto flags = static_cast<D3D12_CLEAR_FLAGS>((depth ? D3D12_CLEAR_FLAG_DEPTH : 0) |
				(stencil_mask == 0xff ? D3D12_CLEAR_FLAG_STENCIL : 0));
			if (flags)
				d3d12::common_surface_traits::record_bound_clear(get_current_resource_storage(), m_device.Get(),
					watch.resource.Get(), surface_cache().current_ds_handle, {}, clear.depth_value, clear.stencil_value, flags, &scissor);
			if (samples > 1)
				d3d12::set_sample_positions(m_device.Get(), get_current_resource_storage().command_list.Get(), {});
		}
		if (!flush_and_retire_tiled_attachment())
			fmt::throw_exception("D3D12 tiled depth clear writeback could not be completed");
		++m_timers.draw_calls_count;
		m_timers.draw_calls_duration += std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - start_duration).count();
		return;
	}
    if (m_object_motion_enabled && (arg & 0xf0))
        for (const auto& target : surface_cache().m_bound_render_targets)
            if (target.second && m_frame_motion_targets.contains(target.second))
                m_incomplete_motion_targets.insert(target.second);
	if (surface_cache().m_shared_guest_clear)
	{
		clear_shared_guest_color(D3D12_RECT{clip.x1, clip.y1, clip.x2, clip.y2});
		m_timers.draw_calls_duration += std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - start_duration).count();
		++m_timers.draw_calls_count;
		return;
	}
	const bool writes_stencil = (arg & 0x2) && clear.stencil_write_mask &&
		m_ctx->register_state->surface_depth_fmt() == rsx::surface_depth_format::z24s8;
	if (m_tiled_attachment_keys[1])
		ensure(m_tiled_attachment_keys[0] && ((arg & 1u) || writes_stencil) && native_color_mask);
	watch_bound_surfaces(true, clear_surface_writes{native_color_mask,
		{bool(arg & 0x1), static_cast<u8>(writes_stencil ? clear.stencil_write_mask : 0)}});

	std::chrono::time_point<steady_clock> rtt_duration_end = steady_clock::now();
	m_timers.prepare_rtt_duration += std::chrono::duration_cast<std::chrono::microseconds>(rtt_duration_end - rtt_duration_start).count();

	if ((arg & 0x3) && surface_cache().m_bound_depth_stencil.second)
	{
		if (!m_tiled_attachment_keys[1])
			get_current_resource_storage().depth_stencil_descriptor_heap_index++;

		const bool tiled_msaa = m_tiled_attachment_keys[1] &&
			surface_cache().m_bound_depth_stencil.second->GetDesc().SampleDesc.Count > 1;
		if (tiled_msaa)
			d3d12::set_sample_positions(m_device.Get(), get_current_resource_storage().command_list.Get(), m_active_sample_pattern);
		if (arg & 0x1)
		{
			d3d12::common_surface_traits::record_bound_clear(get_current_resource_storage(), m_device.Get(),
				surface_cache().m_bound_depth_stencil.second, surface_cache().current_ds_handle, {},
				clear.depth_value, 0, D3D12_CLEAR_FLAG_DEPTH, &scissor);
		}

		if ((arg & 0x2) && m_ctx->register_state->surface_depth_fmt() == rsx::surface_depth_format::z24s8)
		{
			if (clear.stencil_write_mask == 255)
				d3d12::common_surface_traits::record_bound_clear(get_current_resource_storage(), m_device.Get(),
					surface_cache().m_bound_depth_stencil.second, surface_cache().current_ds_handle, {},
					0.f, clear.stencil_value, D3D12_CLEAR_FLAG_STENCIL, &scissor);
			else if (clear.stencil_write_mask)
			{
				static unsigned trace=0;
				if (trace++<8) rsx_log.notice("D3D12 masked stencil clear: mask=0x%x value=0x%x",clear.stencil_write_mask,clear.stencil_value);
				if (!m_masked_clear_cache) m_masked_clear_cache=std::make_shared<d3d12::masked_clear_cache>();
				const auto desc=surface_cache().m_bound_depth_stencil.second->GetDesc();
				d3d12::record_masked_clear(*m_masked_clear_cache,m_device.Get(),get_current_resource_storage().command_list.Get(),
					surface_cache().current_ds_handle,get_depth_stencil_surface_format(m_ctx->register_state->surface_depth_fmt()),
					desc.SampleDesc.Count,static_cast<UINT>(desc.Width),desc.Height,scissor,0,{},clear.stencil_write_mask,clear.stencil_value);
			}
		}
		if (tiled_msaa)
			d3d12::set_sample_positions(m_device.Get(), get_current_resource_storage().command_list.Get(), {});
	}

	if (arg & 0xF0)
	{
		CD3DX12_CPU_DESCRIPTOR_HANDLE handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(surface_cache().current_rtts_handle);
		size_t rtt_index = surface_cache().m_bound_render_targets_config.second;
		if (!has_tiled_attachment())
			get_current_resource_storage().render_targets_descriptors_heap_index += rtt_index;
		std::array<float, 4> clear_color =
		{
			clear.color_r / 255.f,
			clear.color_g / 255.f,
			clear.color_b / 255.f,
			clear.color_a / 255.f,
		};
		if (has_tiled_attachment() && m_ctx->register_state->surface_color() == rsx::surface_color_format::r5g6b5)
			clear_color = tiled_rgb565_clear_value(m_ctx->register_state->clear_color_g(), m_ctx->register_state->clear_color_b());
		unsigned i=0;
		for (const auto& target:surface_cache().m_bound_render_targets)
		{
			if (!target.second) continue;
			const auto view=CD3DX12_CPU_DESCRIPTOR_HANDLE(handle,static_cast<INT>(i++),m_descriptor_stride_rtv);
			if (clear.color_mask_full)
				d3d12::common_surface_traits::record_bound_clear(get_current_resource_storage(), m_device.Get(),
					target.second, view, clear_color, 0.f, 0, static_cast<D3D12_CLEAR_FLAGS>(0), &scissor);
			else
			{
				static unsigned trace=0;
				if (trace++<8) rsx_log.notice("D3D12 masked color clear: mask=0x%x",clear.color_mask);
				if (!m_masked_clear_cache) m_masked_clear_cache=std::make_shared<d3d12::masked_clear_cache>();
				const auto desc=target.second->GetDesc();
				const UINT mask = native_color_mask;
				d3d12::record_masked_clear(*m_masked_clear_cache,m_device.Get(),get_current_resource_storage().command_list.Get(),
					view,get_color_surface_format(m_ctx->register_state->surface_color()),desc.SampleDesc.Count,
					static_cast<UINT>(desc.Width),desc.Height,scissor,mask,clear_color);
			}
		}
	}

	// A load elided during target setup is initialized only now, after the
	// native full clear has actually been recorded. A masked/clipped clear
	// never enters this list and keeps its restored untouched pixels/aspects.
	for(const u64 key:m_pending_clear_loads)
	{
		const auto found=m_watched_surfaces.find(key);
		if(found==m_watched_surfaces.end())continue;
		auto& record=found->second;
		ensure(record.owner==m_ctx && record.common && !record.tiled);
		record.common->note_full_depth_initialization(record.pattern);
		record.common->record_full_gpu_content();
		record.blit_view_stale=false;
		++m_clear_loads_avoided;
	}
	m_pending_clear_loads.clear();
	// Tiled clears publish eagerly.
	// Do not return to guest FIFO with a clean claim or pending color.
	if (has_tiled_attachment() && !flush_and_retire_tiled_attachment())
		fmt::throw_exception("D3D12 tiled clear writeback could not be completed");

	std::chrono::time_point<steady_clock> end_duration = steady_clock::now();
	m_timers.draw_calls_duration += std::chrono::duration_cast<std::chrono::microseconds>(end_duration - start_duration).count();
	m_timers.draw_calls_count++;

	if (g_cfg.video.debug_output)
	{
		CHECK_HRESULT(get_current_resource_storage().command_list->Close());
		get_current_resource_storage().execute(m_command_queue.Get());
		get_current_resource_storage().set_new_command_list();
	}
}

namespace
{
	struct guest_clear_word
	{
		u32 address = 0, pitch = 0;
		std::array<u8, 16> value{}, mask{};
		u8 word = 0;
		bool depth = false;
		u8 slot = 0;
	};

	struct guest_clear_plan
	{
		std::array<guest_clear_word, 5> entries{};
		u8 count = 0;
		u8 duplicate_color_slots = 0; // null RTV: identical grid and clear
		u8 mirrored_color_slots = 0; // separate RTV: same base, different grid
		u32 sample_x = 1, sample_y = 1;
	};

	bool can_copy_z16f_grid(ID3D12Device* device, u32 width, u32 height)
	{
		return width && height && d3d12::plan_raw_zeta_restore(device, CD3DX12_RESOURCE_DESC::Tex2D(
			DXGI_FORMAT_R32_TYPELESS, width, height, 1, 1, 1, 0,
			D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)).bytes != 0;
	}

	template <typename Registers, typename Clear>
	guest_clear_plan plan_shared_guest_clear(ID3D12Device* device, const rsx::framebuffer_layout& layout,
		rsx::framebuffer_creation_context context, const Registers& regs, const Clear& clear, const D3D12_RECT& scissor)
	{
		if (layout.raster_type != rsx::surface_raster_type::linear)
			return {};
		const u32 samples = rsx::d3d12_sample_count(layout.aa_mode);
		const bool integer_zeta = layout.depth_format == rsx::surface_depth_format2::z16_uint ||
			layout.depth_format == rsx::surface_depth_format2::z24s8_uint;
		if (samples != 1 && (!d3d12::allow_shared_msaa() ||
			(context != rsx::context_clear_color && (context != rsx::context_clear_all || !integer_zeta)) ||
			(layout.color_format != rsx::surface_color_format::a8r8g8b8 &&
			 layout.color_format != rsx::surface_color_format::a8b8g8r8)))
			return {};
		const bool include_zeta = context == rsx::context_clear_all;
		const u8 native = stored_native_clear_mask(layout.color_format, clear.color_mask);
		const auto authority = d3d12::shared_guest_color_authority(layout.color_format, native);
		// An inert color view does not write bits, but must still be
		// refreshed if a depth/stencil clear modifies its backing bytes.
		const bool float_color = layout.color_format == rsx::surface_color_format::x32 ||
			layout.color_format == rsx::surface_color_format::w16z16y16x16 ||
			layout.color_format == rsx::surface_color_format::w32z32y32x32;
		if (!authority.valid() || (!authority && !include_zeta) || (float_color && (authority || samples != 1)))
			return {}; // float color restoration is bitwise, not a color clear
		guest_clear_word color{layout.color_addresses[0], layout.actual_color_pitch[0], {}, {}, authority.word, false};
		for (u8 lane = 0; lane < color.word; ++lane)
			color.mask[lane] = authority.at(lane);
		if (layout.color_format == rsx::surface_color_format::b8)
			color.value = {clear.color_r};
		else if (layout.color_format == rsx::surface_color_format::g8b8)
			color.value = {clear.color_g, clear.color_r};
		else if (layout.color_format == rsx::surface_color_format::r5g6b5 ||
			layout.color_format == rsx::surface_color_format::x1r5g5b5_o1r5g5b5 ||
			layout.color_format == rsx::surface_color_format::x1r5g5b5_z1r5g5b5)
		{
			// The RSX clear decoder extracts packed RGB from the guest
			// register's low two bytes. Use those bits directly instead
			// of trying to invert its normalized eight-bit RGB values.
			u16 packed = (u16(regs.clear_color_g()) << 8) | regs.clear_color_b();
			if (layout.color_format != rsx::surface_color_format::r5g6b5)
				packed = (packed & 0x7fff) | (clear.color_a ? 0x8000 : 0);
			color.value = {static_cast<u8>(packed >> 8), static_cast<u8>(packed)};
		}
		else
		{
			const bool abgr = layout.color_format == rsx::surface_color_format::a8b8g8r8 ||
				layout.color_format == rsx::surface_color_format::x8b8g8r8_o8b8g8r8 ||
				layout.color_format == rsx::surface_color_format::x8b8g8r8_z8b8g8r8;
			color.value = {clear.color_a, abgr ? clear.color_b : clear.color_r, clear.color_g, abgr ? clear.color_r : clear.color_b};
		}
		if (context != rsx::context_clear_color && !include_zeta)
			return {};
		if (include_zeta != (layout.zeta_address != 0))
			return {};
		guest_clear_plan plan{};
		plan.sample_x = samples > 1 ? 2 : 1;
		plan.sample_y = samples / plan.sample_x;
		for (u8 slot : rsx::utility::get_rtt_indexes(layout.target))
		{
			if (!layout.color_addresses[slot]) return {};
			bool same_base = false, same_grid = false;
			for (u8 i = 0; i < plan.count; ++i)
			{
				const auto& previous = plan.entries[i];
				if (previous.address != layout.color_addresses[slot]) continue;
				same_base = true;
				same_grid |= previous.pitch == layout.actual_color_pitch[slot];
			}
			// Every clear slot uses the same encoding, mask and scissor.
			// Fold identical grids; preserve separately pitched views.
			if (same_grid)
			{
				plan.duplicate_color_slots |= 1u << slot;
				continue;
			}
			if (same_base)
				plan.mirrored_color_slots |= 1u << slot;
			auto& entry = plan.entries[plan.count++];
			entry = color;
			entry.address = layout.color_addresses[slot];
			entry.pitch = layout.actual_color_pitch[slot];
			entry.slot = slot;
		}
		if (!plan.count) return {};
		if (include_zeta)
		{
			auto& other = plan.entries[plan.count++];
			const u8 zmask = (clear.mask & 1) ? 0xff : 0;
			const bool float_stencil_only = layout.depth_format == rsx::surface_depth_format2::z24s8_float && !zmask;
			if (layout.depth_format == rsx::surface_depth_format2::z24s8_uint || float_stencil_only)
			{
				const u32 z = float_stencil_only ? 0 : regs.z_clear_value(true);
				const u8 smask = (clear.mask & 2) ? clear.stencil_write_mask : 0;
				if (!zmask && !smask) return {};
				other = {layout.zeta_address, layout.actual_zeta_pitch,
					pack_guest_d24s8_clear_word<16>(z, clear.stencil_value),
					{zmask, zmask, zmask, smask}, 4, true};
			}
			else if (zmask && (layout.depth_format == rsx::surface_depth_format2::z16_uint ||
				(layout.depth_format == rsx::surface_depth_format2::z16_float && samples == 1 &&
					can_copy_z16f_grid(device, layout.width, layout.height))))
			{
				const u32 z = regs.z_clear_value(false);
				if (z > 0xffff) return {};
				other = {layout.zeta_address, layout.actual_zeta_pitch,
					{static_cast<u8>(z >> 8), static_cast<u8>(z)}, {zmask, zmask}, 2, true};
			}
			else return {};
		}
		const auto bound = [](LONG edge, u16 limit) { return static_cast<u32>(std::clamp<LONG>(edge, 0, limit)); };
		const u32 x1 = bound(scissor.left, layout.width), x2 = bound(scissor.right, layout.width);
		const u32 y1 = bound(scissor.top, layout.height), y2 = bound(scissor.bottom, layout.height);
		const bool has_pixels = x1 < x2 && y1 < y2;
		std::array<rsx::surface_row_span, 5> grids{}, clears{};
		std::array<u32, 5> starts{};
		bool overlaps = plan.duplicate_color_slots != 0;
		for (u8 i = 0; i < plan.count; ++i)
		{
			const auto& current = plan.entries[i];
			grids[i] = d3d12::guest_surface_rows(layout.width, layout.height, samples, current.pitch,
				layout.color_format, layout.depth_format, current.depth);
			ensure(grids[i].row_bytes == u32(layout.width) * current.word * plan.sample_x);
			if (!grids[i].valid() || grids[i].occupied_bytes() > (1ull << 32) - current.address) return {};
			if (has_pixels)
			{
				// The clip starts at an entire texel, preserving the mask phase.
				const u64 start = u64(current.address) + u64(y1) * plan.sample_y * current.pitch +
					u64(x1) * plan.sample_x * current.word;
				clears[i] = {current.pitch, (x2 - x1) * plan.sample_x * current.word, (y2 - y1) * plan.sample_y};
				if (start > UINT32_MAX || clears[i].occupied_bytes() > (1ull << 32) - start)
					return {};
				starts[i] = static_cast<u32>(start);
			}
			for (u8 j = 0; j < i; ++j)
			{
				const auto& previous = plan.entries[j];
				if (current.address == previous.address && current.depth != previous.depth) return {};
				if (!grids[j].intersects(previous.address, grids[i], current.address)) continue;
				overlaps = true;
				// Bindings alias over the full grid, but only pixels that
				// both clears actually write need equal bits.
				if (has_pixels && !clears[j].visit_overlap(starts[j], clears[i], starts[i], [&](rsx::surface_row_overlap run)
				{
					const u32 period = std::max(previous.word, current.word);
					for (u32 lane = 0; lane < std::min(run.width, period); ++lane)
					{
						const u32 a = (run.first_x + lane) & (previous.word - 1);
						const u32 b = (run.second_x + lane) & (current.word - 1);
						if ((previous.value[a] ^ current.value[b]) & previous.mask[a] & current.mask[b])
							return false;
					}
					return true;
				}))
					return {};
			}
		}
		return overlaps ? plan : guest_clear_plan{};
	}
}

void D3D12GSRender::clear_shared_guest_color(const D3D12_RECT& scissor)
{
	const auto& layout = m_framebuffer_layout;
	// Reconstruct the plan from the unmodified RSX slots. The cached
	// native layout has its duplicate color addresses elided.
	const auto plan = plan_shared_guest_clear(m_device.Get(), m_ctx->fb.layout, m_ctx->fb.current_context,
		*m_ctx->register_state, m_ctx->draw_state.clear, scissor);
	ensure(plan.count >= (plan.duplicate_color_slots ? 1 : 2) && plan.count <= 5 &&
		plan.duplicate_color_slots == surface_cache().m_null_color_aliases &&
		plan.mirrored_color_slots == surface_cache().transient_color_slots());
	const auto clamp = [](LONG bound, u16 limit) { return static_cast<u32>(std::clamp<LONG>(bound, 0, limit)); };
	const u32 x1 = clamp(scissor.left, layout.width), x2 = clamp(scissor.right, layout.width);
	const u32 y1 = clamp(scissor.top, layout.height), y2 = clamp(scissor.bottom, layout.height);
	if (x1 >= x2 || y1 >= y2)
		return;

	std::array<u64, 5> keys{}, spans{}, refresh_keys{};
	std::array<rsx::surface_row_span, 5> grids{};
	std::array<d3d12::guest_draw_rows, 5> clips{};
	std::array<surface_writeback_plan, 5> prior_writes{};
	std::array<rsx::surface_byte_authority, 5> writes{};
	const auto all_view_bits = d3d12::guest_lane_authority(1, 1);
	std::array<bool, 5> previously_dirty{};
	std::vector<std::pair<u64, u32>> prior_owners;
	std::optional<u8> float_z24_slot;
	const u32 samples = plan.sample_x * plan.sample_y;
	for (u8 i = 0; i < plan.count; ++i)
	{
		const auto& word = plan.entries[i];
		const auto [address, image] = word.depth ? surface_cache().m_bound_depth_stencil :
			surface_cache().m_bound_render_targets[word.slot];
		keys[i] = (1ull << 63) | reinterpret_cast<u64>(image);
		const auto& record = m_watched_surfaces.at(keys[i]);
		spans[i] = u64(word.pitch) * layout.height * plan.sample_y;
		ensure(image && image->GetDesc().SampleDesc.Count == plan.sample_x * plan.sample_y &&
			record.pattern == m_active_sample_pattern && address == word.address &&
			record.address == address && record.pitch == word.pitch &&
			record.is_depth == word.depth && record.owner == m_ctx &&
			(!word.depth || plan.sample_x == 1 ||
				(record.common && record.common->depth_pattern_matches(record.pattern))) &&
			(!word.depth || record.depth != rsx::surface_depth_format2::z16_float ||
				(image->GetDesc().Width == layout.width && image->GetDesc().Height == layout.height &&
					d3d12::plan_raw_zeta_restore(m_device.Get(), image->GetDesc()).bytes != 0)) &&
			!record.shared_writeback_pending && spans[i] && spans[i] <= UINT32_MAX &&
			vm::check_addr(address, vm::page_readable | vm::page_writable, ::narrow<u32>(spans[i])));
		grids[i] = d3d12::guest_surface_rows(layout.width, layout.height, samples,
			word.pitch, layout.color_format, layout.depth_format, word.depth);
		clips[i] = d3d12::shared_draw_rows(word.address, grids[i], {layout.width, layout.height}, samples, word.word, scissor);
		writes[i] = {word.mask, word.word};
		if (record.is_depth && record.depth == rsx::surface_depth_format2::z24s8_float)
		{
			ensure(!float_z24_slot);
			float_z24_slot = i;
		}
		previously_dirty[i] = record.needs_writeback();
		if (previously_dirty[i])
		{
			const auto pending = describe_surface_writeback(record);
			ensure(pending.range.rows.valid());
			prior_writes[i] = pending;
			const std::pair<u64, u32> entry{keys[i], address};
			if (std::find(prior_owners.begin(), prior_owners.end(), entry) == prior_owners.end())
				prior_owners.push_back(entry);
		}
	}

	std::array<surface_writeback_plan, 10> publication{};
	u8 publish_count = 0;
	for (u8 i = 0; i < plan.count; ++i)
	{
		if (previously_dirty[i])
			publication[publish_count++] = prior_writes[i];
		if (writes[i])
			publication[publish_count++] = {clips[i], writes[i]};
	}
	const auto depth_bits = d3d12::guest_lane_authority(7, 4);
	const auto stencil_bits = d3d12::guest_lane_authority(8, 4);
	bool float_stencil_only = false;
	if (float_z24_slot && samples == 1)
	{
		const u8 slot = *float_z24_slot;
		const auto& record = m_watched_surfaces.at(keys[slot]);
		auto* image = record.resource.Get();
		const auto desc = image->GetDesc();
		const auto extent = d3d12::guest_size(image);
		const d3d12::guest_draw_rows float_grid{grids[slot], record.address, 0};
		// Examine the entire set, including earlier partial blits
		// and the new masked/scissored clear. Nobody may write depth.
		float_stencil_only = desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS &&
			desc.Width == extent.width && desc.Height == extent.height &&
			extent.width == layout.width && extent.height == layout.height &&
			d3d12::plan_raw_zeta_restore(m_device.Get(), desc).plane_count == 2 &&
			std::none_of(publication.begin(), publication.begin() + publish_count,
				[&](const auto& write) { return write.conflicts(float_grid, depth_bits); });
	}
	const bool exact_prior = (!float_z24_slot || float_stencil_only) && can_stage_exact_surface_batch(prior_owners);
	if (!exact_prior)
		for (u8 i = 0; i < plan.count; ++i)
			for (u8 j = 0; j < i; ++j)
				if (previously_dirty[i] && previously_dirty[j] && keys[i] != keys[j] &&
					prior_writes[i].conflicts(prior_writes[j]))
					fmt::throw_exception("D3D12 shared clear cannot publish overlapping pending GPU writers");

	const auto stale = collect_stale_shared_views(std::span<const u64>(keys.data(), plan.count),
		std::span<const surface_writeback_plan>(publication.data(), publish_count));
	if (!stale)
		fmt::throw_exception("D3D12 shared clear overlaps a live or dirty surface outside its attachments");
	// An identical image can still own GPU writes from a previous draw.
	// Commit old contents before applying the new CPU scissor/mask.
	// Stage every exact contributor before changing even one guest bit.
	if (exact_prior)
		require_exact_surface_batch(prior_owners, *stale, "shared clear");
	retire_stale_shared_views(*stale);
	if (!exact_prior)
		for (const auto& [key, address] : prior_owners)
			synchronize_surface_memory(address, 1, false, key);
	u8 refresh_count = 0;
	u64 zeta_key = 0;
	auto zeta_planes = d3d12::zeta_restore_planes::all;
	for (u8 i = 0; i < plan.count; ++i)
	{
		const u32 address = plan.entries[i].address;
		bool refresh = previously_dirty[i] || static_cast<bool>(writes[i]);
		for (u8 j = 0; j < plan.count && !refresh; ++j)
		{
			// Prior GPU writeback may cover more than this new clear.
			if (previously_dirty[j] && prior_writes[j].conflicts({grids[i], address, 0}, all_view_bits))
				refresh = true;
			else if (writes[j] && grids[i].conflicts_masked_bits(address, all_view_bits,
				clips[j].rows, clips[j].address, writes[j]))
				refresh = true;
		}
		if (refresh)
		{
			refresh_keys[refresh_count++] = keys[i];
			m_guest_pages.set(keys[i], address, spans[i], d3d12::guest_protection::inaccessible, true);
			const auto& record = m_watched_surfaces.at(keys[i]);
			if (float_stencil_only && float_z24_slot && *float_z24_slot == i)
			{
				// Also valid when this DSV previously owned stencil.
				// Leave the current native depth plane untouched.
				zeta_key = keys[i];
				zeta_planes = d3d12::zeta_restore_planes::stencil_only;
			}
			else if (record.is_depth && rsx::is_depth_stencil_format(record.depth))
			{
				// An older GPU owner was synchronized before the clear.
				// For a previously clean DSV, reason about its aspect
				// changes across both the old synchronization and this clear.
				bool depth_changed = false, stencil_changed = false;
				for (u8 j = 0; j < plan.count && !previously_dirty[i] && !(depth_changed && stencil_changed); ++j)
				{
					if (previously_dirty[j])
					{
						depth_changed |= prior_writes[j].conflicts({grids[i], address, 0}, depth_bits);
						stencil_changed |= prior_writes[j].conflicts({grids[i], address, 0}, stencil_bits);
					}
					if (!writes[j]) continue;
					depth_changed |= grids[i].conflicts_masked_bits(address, depth_bits,
						clips[j].rows, clips[j].address, writes[j]);
					stencil_changed |= grids[i].conflicts_masked_bits(address, stencil_bits,
						clips[j].rows, clips[j].address, writes[j]);
				}
				if (!previously_dirty[i] && depth_changed != stencil_changed)
				{
					const auto desc = record.resource->GetDesc();
					const auto extent = d3d12::guest_size(record.resource.Get());
					if (desc.Width == extent.width && desc.Height == extent.height &&
						d3d12::plan_raw_zeta_restore(m_device.Get(), desc).plane_count == 2)
					{
						zeta_key = keys[i];
						zeta_planes = depth_changed ? d3d12::zeta_restore_planes::depth_only : d3d12::zeta_restore_planes::stencil_only;
					}
				}
			}
		}
	}
	for (u8 i = 0; i < plan.count; ++i)
	{
		if (!writes[i]) continue;
		const auto& word = plan.entries[i];
		auto* dest = vm::get_super_ptr<u8>(word.address);
		const auto& grid = grids[i];
		for (u32 y = y1 * plan.sample_y; y < y2 * plan.sample_y; ++y)
			grid.for_each_texel_run(u64(y) * word.pitch + u64(x1) * plan.sample_x * word.word,
				u64(x2 - x1) * plan.sample_x * word.word,
				[&](u64 pitched, u64, u64 length)
				{
					for (u8 channel = 0; channel < word.word; ++channel)
					{
						const u8 mask = word.mask[channel];
						if (!mask)
							continue;
						for (u64 byte = channel; byte < length; byte += word.word)
						{
							auto& pixel = dest[pitched + byte];
							pixel = (pixel & ~mask) | (word.value[channel] & mask);
						}
					}
				});
	}
	if (refresh_count)
		refresh_merged_guest_views(std::span<const u64>(refresh_keys.data(), refresh_count), zeta_key, zeta_planes);
}

bool D3D12GSRender::should_defer_tiled_draw() const
{
	const auto policy = d3d12::resolution_policy();
	return eligible_tiled_color_slot(policy, rsx::context_draw).has_value() ||
		eligible_tiled_integer_depth(policy, rsx::context_draw) ||
		eligible_tiled_color_depth_pair(policy, rsx::context_draw).has_value();
}

bool D3D12GSRender::guarded_main_linear_color_enabled(rsx::framebuffer_creation_context operation)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool clear = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_COLOR_CLEAR");
	static const bool draw = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_COLOR_DRAW");
	return operation == rsx::context_clear_color ? clear : operation == rsx::context_draw && draw;
}

static bool tiled_main_color_enabled(rsx::framebuffer_creation_context operation)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool clear = flag("RSX_D3D12_TILED_COLOR_CLEAR");
	static const bool draw = flag("RSX_D3D12_TILED_COLOR_DRAW");
	return operation == rsx::context_clear_color ? clear : operation == rsx::context_draw && draw;
}

static bool guarded_local_color_enabled(rsx::framebuffer_creation_context operation, bool transparent_tile)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool linear_clear = flag("RSX_D3D12_GUARDED_LOCAL_COLOR_CLEAR");
	static const bool linear_draw = flag("RSX_D3D12_GUARDED_LOCAL_COLOR_DRAW");
	static const bool tiled_clear = flag("RSX_D3D12_GUARDED_LOCAL_TILE_COLOR_CLEAR");
	static const bool tiled_draw = flag("RSX_D3D12_GUARDED_LOCAL_TILE_COLOR_DRAW");
	return operation == rsx::context_clear_color ? (transparent_tile ? tiled_clear : linear_clear)
		: operation == rsx::context_draw && (transparent_tile ? tiled_draw : linear_draw);
}

static bool standard_local_tile_color_clear(rsx::framebuffer_creation_context operation,
	u32 samples, rsx::surface_color_format format)
{
	return g_cfg.video.handle_tiled_memory && operation == rsx::context_clear_color &&
		samples == 1 && format == rsx::surface_color_format::a8r8g8b8;
}

static bool guarded_linear_color_samples(rsx::framebuffer_creation_context operation,
	u32 samples, bool full_mask, const rsx::rsx_state& regs)
{
	if (samples == 1)
		return true;
	if ((samples != 2 && samples != 4) || !d3d12::allow_shared_msaa())
		return false;
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool clear = flag("RSX_D3D12_GUARDED_LINEAR_COLOR_MSAA_CLEAR");
	static const bool draw = flag("RSX_D3D12_GUARDED_LINEAR_COLOR_MSAA_DRAW");
	return operation == rsx::context_clear_color ? clear && full_mask : operation == rsx::context_draw && draw &&
		regs.msaa_enabled() && !regs.msaa_alpha_to_one_enabled() && !regs.msaa_alpha_to_coverage_enabled();
}

static bool tiled_main_color_samples(rsx::framebuffer_creation_context operation, u32 samples)
{
	if (samples == 1)
		return true;
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool clear = flag("RSX_D3D12_TILED_COLOR_MSAA_CLEAR");
	static const bool draw = flag("RSX_D3D12_TILED_COLOR_MSAA_DRAW");
	return operation == rsx::context_clear_color ? clear : operation == rsx::context_draw && draw;
}

std::optional<u8> D3D12GSRender::eligible_tiled_color_slot(const rsx::surface_scaling_config_t& policy,
	rsx::framebuffer_creation_context operation) const
{
	const bool main_tiled = tiled_main_color_enabled(operation);
	const bool main_linear = guarded_main_linear_color_enabled(operation);
	if (m_ctx->fb.current_context != operation || policy.scale_percent != 100 ||
		!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid))
		return {};
	const auto& layout = m_ctx->fb.layout;
	const auto samples = rsx::d3d12_sample_count(layout.aa_mode);
	const bool local_linear = guarded_local_color_enabled(operation, false);
	const bool local_tiled = guarded_local_color_enabled(operation, true);
	const bool standard_local_clear = standard_local_tile_color_clear(operation, samples, layout.color_format);
	const bool linear_samples = guarded_linear_color_samples(operation, samples, m_ctx->draw_state.clear.color_mask_full,
		*m_ctx->register_state);
	const bool allow_tiled_msaa = tiled_main_color_samples(operation, samples);
	const bool allow_msaa = allow_tiled_msaa || ((main_linear || local_linear || local_tiled) && linear_samples);
	if (layout.zeta_address || !d3d12::common_surface_traits::tiled_color_word(layout.color_format) ||
		layout.raster_type != rsx::surface_raster_type::linear ||
		(samples != 1 && (!allow_msaa || !d3d12::allow_shared_msaa() ||
			layout.color_format != rsx::surface_color_format::a8r8g8b8)))
		return {};

	if (operation == rsx::context_clear_color)
	{
		const auto& clear = m_ctx->draw_state.clear;
		if ((!main_tiled && !main_linear && !local_linear && !local_tiled && !standard_local_clear) || (clear.mask & 3u) ||
			!stored_native_clear_mask(layout.color_format, clear.color_mask))
			return {};
	}
	else if (operation == rsx::context_draw)
	{
		if ((!main_tiled && !main_linear && !local_linear && !local_tiled) || (layout.color_format != rsx::surface_color_format::a8r8g8b8 &&
			layout.color_format != rsx::surface_color_format::r5g6b5) ||
			m_taa_enabled || m_fsr_requested || m_object_motion_enabled ||
			m_scene_capture_enabled || m_scene_capture.active() || m_ctx->rsxthr->capture_current_frame ||
			m_active_query || m_ctx->cond_render.hw_cond_active)
			return {};

		// The graph binds before shader metadata is resolved.
		if (!tiled_draw_texture_gate(false))
			return {};
	}
	else
		return {};

	const auto slots = rsx::utility::get_rtt_indexes(layout.target);
	if (slots.size() != 1)
		return {};
	const auto slot = slots.front();
	if (operation == rsx::context_draw && (layout.color_format == rsx::surface_color_format::r5g6b5 || samples != 1))
	{
		// Admit native UNORM stores only in these subsets.
		const auto& regs = *m_ctx->register_state;
		if (regs.logic_op_enabled() || (regs.blend_enabled_mask() & (1u << slot)))
			return {};
		if (samples != 1 && (!regs.msaa_enabled() || regs.msaa_alpha_to_one_enabled() ||
			regs.msaa_alpha_to_coverage_enabled()))
			return {};
	}
	const u32 address = layout.color_addresses[slot];
	const auto& source = m_ctx->fb.memory_sources.color[slot];
	const auto rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_color_pitch[slot],
		layout.color_format, layout.depth_format, false);
	const u64 bytes = rows.occupied_bytes();
	if (!bytes || bytes > UINT32_MAX ||
		u64(source.offset) + bytes > (1ull << 32) || u64(address) + bytes > (1ull << 32))
		return {};
	const auto& fw = *m_ctx->rsxthr;
	const auto& regs = *m_ctx->register_state;
	const bool guarded_draw_ok = operation != rsx::context_draw ||
		(layout.color_write_enabled[slot] && !regs.logic_op_enabled() && !(regs.blend_enabled_mask() & (1u << slot)) &&
		 !regs.depth_test_enabled() && !regs.stencil_test_enabled());
	if (source.is_local_for(address))
	{
		const auto range = utils::address_range32::start_length(address, static_cast<u32>(bytes));
		if (guarded_draw_ok && linear_samples && (local_linear || local_tiled))
		{
			const auto mapping = fw.read_tile_mapping();
			if ((local_linear && mapping.matches_unowned_linear_local_range(source.offset, range)) ||
				(local_tiled && mapping.matches_unowned_transparent_local_tile(source.offset, range, rows.pitch, rows.row_bytes)))
				return slot;
		}
		// The user-facing tiling setting enables only the simple fresh
		// LOCAL color clear. Never force a cache handoff from this path.
		auto& cache = surface_cache();
		if (standard_local_clear && !has_tiled_attachment() && !cache.transient_color_slots() &&
			!cache.m_shared_draw_color_count && !cache.m_shared_guest_clear &&
			(policy == m_resolution_policy || m_watched_surfaces.empty()) &&
			!cache.get_texture_from_render_target_if_applicable(address) &&
			rows.packed_bytes() <= (8u << 20) && bytes <= (32u << 20) &&
			layout.width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION && layout.height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
			!((address | source.offset | rows.pitch) & 3) &&
			m_guest_pages.surface_hits(address, static_cast<u32>(bytes)).empty())
		{
			const vm::mapped_range_pin pin(address, static_cast<u32>(bytes), true);
			if (pin.has_private_backing(address, static_cast<u32>(bytes)))
			{
				const auto mapping = fw.read_tile_mapping();
				if (mapping.matches_unowned_transparent_local_tile(source.offset, range, rows.pitch, rows.row_bytes))
					return slot;
			}
		}
		return {};
	}
	if (!source.is_main_for(address))
		return {};
	if (main_linear && guarded_draw_ok && linear_samples &&
		layout.color_format == rsx::surface_color_format::a8r8g8b8 &&
		fw.read_tile_mapping().matches_unowned_linear_main_range(source.offset,
			utils::address_range32::start_length(address, static_cast<u32>(bytes))))
		return slot;
	if (!main_tiled || (samples != 1 && !allow_tiled_msaa))
		return {};
	if (!fw.overlaps_main_io_tile(utils::address_range32::start_length(source.offset, static_cast<u32>(bytes))) &&
		!fw.overlaps_main_memory_tile(utils::address_range32::start_length(address, static_cast<u32>(bytes))))
		return {};
	return slot;
}

bool D3D12GSRender::can_replace_cached_attachment_with_tiled(u32 address, ID3D12Resource* image, bool depth)
{
	if (!image)
		return true;
	// The tiled restore starts from guest bytes. A previous linear
	// attachment at this EA can have authority not described by the new
	// tile's physical runs, even when prepare_tiled_owner found no hits.
	const auto descriptor = surface_cache().descriptor_for(address, image, depth);
	if (!descriptor || descriptor->guest_needs_writeback() || !descriptor->old_contents.empty() ||
		descriptor->has_composite_inheritance())
		return false;
	const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
	const auto it = m_watched_surfaces.find(key);
	return it == m_watched_surfaces.end() ||
		(it->second.owner == m_ctx && it->second.address == address && it->second.is_depth == depth &&
			!it->second.tiled && !it->second.needs_writeback() && !it->second.shared_writeback_pending &&
			!it->second.merged_color_view && !it->second.pending_blit && !it->second.blit_view_stale &&
			!it->second.alias_stencil_reload_pending);
}

void D3D12GSRender::retire_clean_attachment_for_tiled(u32 address, ID3D12Resource* image, bool depth)
{
	if (!image)
		return;
	ensure(can_replace_cached_attachment_with_tiled(address, image, depth));
	const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
	ensure(surface_cache().invalidate_attachment(address, image, depth));
	m_feedback_snapshots.invalidate(image);
	m_depth_aliases.invalidate(image);
	m_half_aliases.invalidate(image);
	m_volume_aliases.invalidate(image);
	remove_watched_surface(key);
}

bool D3D12GSRender::prepare_tiled_color_target(u8 slot, const rsx::surface_scaling_config_t& policy)
{
	const auto& layout = m_ctx->fb.layout;
	const auto& source = m_ctx->fb.memory_sources.color[slot];
	const u32 address = layout.color_addresses[slot];
	const u32 pitch = layout.actual_color_pitch[slot];
	const u32 word = d3d12::common_surface_traits::tiled_color_word(layout.color_format);
	ensure(word);
	const auto samples = rsx::d3d12_sample_count(layout.aa_mode);
	const auto rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, pitch,
		layout.color_format, layout.depth_format, false);
	auto& cache = surface_cache();
	const auto record_rtv = [&](ID3D12Resource* image)
	{
		auto& frame = get_current_resource_storage();
		D3D12_RENDER_TARGET_VIEW_DESC view{};
		view.Format = get_color_surface_format(layout.color_format);
		view.ViewDimension = samples == 1 ? D3D12_RTV_DIMENSION_TEXTURE2D : D3D12_RTV_DIMENSION_TEXTURE2DMS;
		cache.current_rtts_handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(frame.render_targets_descriptors_heap->GetCPUDescriptorHandleForHeapStart())
			.Offset(static_cast<INT>(frame.render_targets_descriptors_heap_index++) * m_descriptor_stride_rtv);
		m_device->CreateRenderTargetView(image, &view, cache.current_rtts_handle);
		cache.m_bound_render_targets_config.second = 1;
	};
	if (has_tiled_attachment())
	{
		// A clear can prepare the same unmodified target twice,
		// once in on_framebuffer_bound and once in clear_surface.
		const u64 key = m_tiled_attachment_keys[0];
		if (!key)
			fmt::throw_exception("D3D12 cannot replace an active tiled attachment with a color target");
		const auto& watch = m_watched_surfaces.at(key);
		const auto* main = watch.tiled->main_seed();
		if (!main)
			fmt::throw_exception("D3D12 attempted to replace an active LOCAL depth pair");
		const auto& plan = main->plan;
		if (m_targets_bound && !watch.needs_writeback() &&
			watch.resource.Get() == cache.m_bound_render_targets[slot].second &&
			watch.color == layout.color_format && plan.word == word &&
			plan.logical_range.start == address && plan.io_offset == source.offset &&
			plan.tile.descriptor.pitch == pitch && plan.rows == rows.rows && plan.row_bytes == rows.row_bytes)
		{
			// Capacity reclamation may have replaced the active list
			// between framebuffer bind and the actual clear.
			record_rtv(watch.resource.Get());
			return false;
		}
		fmt::throw_exception("D3D12 attempted to replace an active tiled color owner");
	}

	if (cache.transient_color_slots() || cache.m_shared_draw_color_count || cache.m_shared_guest_clear ||
		(policy != m_resolution_policy && !m_watched_surfaces.empty()) ||
		!m_cpu_access_queue.can_read_protected_guest_baseline())
		fmt::throw_exception("D3D12 tiled color needs an exclusive target and an idle CPU lease queue");

	// Preflight physical-page ownership and the IO/VM stamp before
	// releasing any native binding. No linear restore is allowed.
	namespace formats = d3d12::format_contract;
	const auto typed = get_color_surface_format(layout.color_format);
	const auto caps = formats::query(m_device.Get(), typed);
	if (!formats::native_view(caps, D3D12_RESOURCE_DIMENSION_TEXTURE2D, formats::view_role::render_target))
		fmt::throw_exception("D3D12 tiled color needs native render-target support for format %u", static_cast<u32>(typed));
	if (samples != 1 && (!formats::query_samples(m_device.Get(), typed, samples).quality_levels ||
		!formats::native_view(caps, D3D12_RESOURCE_DIMENSION_TEXTURE2D, formats::view_role::multisample_shader_load) ||
		!rows.valid() || rows.row_bytes / word > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		rows.rows > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION))
		fmt::throw_exception("D3D12 tiled color needs native multisample render and expansion support");
	auto* old = cache.get_texture_from_render_target_if_applicable(address);
	if (!can_replace_cached_attachment_with_tiled(address, old, false))
		fmt::throw_exception("D3D12 tiled target would replace unresolved cached guest content");
	const u64 previous_key = old ? (1ull << 63) | reinterpret_cast<u64>(old) : 0;
	using traits = d3d12::common_surface_traits;
	std::optional<exclusive_attachment_seed> seed;
	if (source.is_local_for(address))
	{
		const auto operation = m_ctx->fb.current_context;
		const bool tiled_enabled = guarded_local_color_enabled(operation, true) ||
			standard_local_tile_color_clear(operation, samples, layout.color_format);
		ensure(guarded_linear_color_samples(operation, samples, m_ctx->draw_state.clear.color_mask_full, *m_ctx->register_state) &&
			(tiled_enabled || guarded_local_color_enabled(operation, false)));
		if (tiled_enabled)
		{
			if (auto prepared = traits::prepare_local_color_owner(*m_ctx->rsxthr, source, address, rows,
				layout.color_format, m_guest_pages, true, false, previous_key))
				seed.emplace(std::move(*prepared));
		}
		if (!seed && guarded_local_color_enabled(operation, false))
		{
			if (auto prepared = traits::prepare_local_color_owner(*m_ctx->rsxthr, source, address, rows,
				layout.color_format, m_guest_pages, false, false, previous_key))
				seed.emplace(std::move(*prepared));
		}
	}
	else
	{
		const auto operation = m_ctx->fb.current_context;
		const auto& regs = *m_ctx->register_state;
		const bool guarded_draw_ok = operation != rsx::context_draw ||
			(layout.color_write_enabled[slot] && !regs.logic_op_enabled() && !(regs.blend_enabled_mask() & (1u << slot)) &&
			 !regs.depth_test_enabled() && !regs.stencil_test_enabled());
		if (guarded_main_linear_color_enabled(operation) && guarded_draw_ok &&
			guarded_linear_color_samples(operation, samples, m_ctx->draw_state.clear.color_mask_full, *m_ctx->register_state) &&
			layout.color_format == rsx::surface_color_format::a8r8g8b8)
		{
			if (auto prepared = traits::prepare_local_color_owner(*m_ctx->rsxthr, source, address, rows,
				layout.color_format, m_guest_pages, false, true, previous_key))
				seed.emplace(std::move(*prepared));
		}
		if (!seed && tiled_main_color_enabled(operation) && tiled_main_color_samples(operation, samples))
		{
			if (auto prepared = traits::prepare_tiled_color_owner(*m_ctx->rsxthr, source, address, rows,
				layout.color_format, m_guest_pages, previous_key))
				seed.emplace(std::move(*prepared));
		}
	}
	if (!seed)
		fmt::throw_exception("D3D12 cannot prepare a private, contiguous tiled color target @0x%08x", address);
	auto& storage = get_current_resource_storage();
	cache.detach_bindings(storage.command_list.Get());
	retire_clean_attachment_for_tiled(address, old, false);

	const auto& regs = *m_ctx->register_state;
	const auto& clear = m_ctx->draw_state.clear;
	const std::array<float, 4> clear_color = layout.color_format == rsx::surface_color_format::r5g6b5
		? tiled_rgb565_clear_value(regs.clear_color_g(), regs.clear_color_b())
		: std::array<float, 4>{clear.color_r / 255.f, clear.color_g / 255.f,
			clear.color_b / 255.f, clear.color_a / 255.f};
	std::array<u32, 4> addresses{};
	addresses[slot] = address;
	m_targets_bound = false;
	m_targets_dirty = true;
	cache.prepare_render_target(storage, layout.color_format, layout.depth_format, layout.width, layout.height,
		layout.target, layout.aa_mode, addresses, 0, layout.actual_color_pitch, 0,
		m_ctx, policy, m_device.Get(), clear_color, 1.f, 0);
	auto* image = cache.m_bound_render_targets[slot].second;
	try
	{
		if (!image || !arm_tiled_attachment_watch(image, std::move(*seed), layout.color_format))
			fmt::throw_exception("D3D12 could not restore a tiled color target @0x%08x", address);
	}
	catch (...)
	{
		// No clear was recorded, so the candidate can be withdrawn
		// without destroying guest-visible GPU results.
		if (image && !has_tiled_attachment())
			cache.invalidate_attachment(address, image, false);
		throw;
	}
	m_framebuffer_layout = layout;
	m_resolution_policy = policy;
	m_active_sample_pattern = m_watched_surfaces.at(m_tiled_attachment_keys[0]).pattern;
	d3d12::set_sample_positions(m_device.Get(), storage.command_list.Get(), m_active_sample_pattern);

	record_rtv(image);
	storage.pending_gpu_work = true;
	m_targets_bound = true;
	m_targets_dirty = false;
	m_ctx->graphics_state.clear(rsx::pipeline_state::rtt_config_dirty);
	return true;
}

static bool tiled_depth_draw_can_write(const rsx::rsx_state& regs, u32 word)
{
	const bool z_test = regs.depth_test_enabled();
	const bool z_write = regs.depth_write_enabled();
	const bool s_test = regs.stencil_test_enabled();
	const bool z_only = z_test && z_write && !s_test;
	if (regs.depth_bounds_test_enabled())
		return false;
	if (word == 2)
		return z_only;
	if (word != 4)
		return false;
	if (z_only)
		return true;

	if (!s_test || !regs.stencil_mask() || (!z_test && z_write))
		return false;
	const bool two_sided = regs.two_sided_stencil_test_enabled();
	// The legacy PSO has one reference and one pair of masks.
	if (two_sided && (regs.stencil_mask() != regs.back_stencil_mask() ||
		regs.stencil_func_mask() != regs.back_stencil_func_mask() ||
		regs.stencil_func_ref() != regs.back_stencil_func_ref()))
		return false;

	using compare = rsx::comparison_function;
	const bool depth_always = !z_test || regs.depth_func() == compare::always;
	const bool depth_never = z_test && regs.depth_func() == compare::never;
	const auto may_write_stencil = [&](compare func, rsx::stencil_op fail,
		rsx::stencil_op pass, rsx::stencil_op zfail)
	{
		const auto writes = [](rsx::stencil_op op) -> u8 { return op != rsx::stencil_op::keep; };
		return d3d12::reachable_stencil_op_bits(writes(fail), writes(pass), writes(zfail),
			func == compare::always, func == compare::never, depth_always, depth_never) != 0;
	};
	const bool stencil_writes = may_write_stencil(regs.stencil_func(), regs.stencil_op_fail(),
		regs.stencil_op_zpass(), regs.stencil_op_zfail()) ||
		(two_sided && may_write_stencil(regs.back_stencil_func(), regs.back_stencil_op_fail(),
			regs.back_stencil_op_zpass(), regs.back_stencil_op_zfail()));
	const bool stencil_blocks_z = regs.stencil_func() == compare::never &&
		(!two_sided || regs.back_stencil_func() == compare::never);
	return stencil_writes || (z_test && z_write && !depth_never && !stencil_blocks_z);
}

static bool guarded_local_integer_clear_enabled(u32 word, bool transparent_tile)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool linear_d16 = flag("RSX_D3D12_GUARDED_LOCAL_DEPTH16_CLEAR");
	static const bool tiled_d16 = flag("RSX_D3D12_GUARDED_LOCAL_TILE_DEPTH16_CLEAR");
	static const bool linear_d24 = flag("RSX_D3D12_GUARDED_LOCAL_DEPTH24S8_CLEAR");
	static const bool tiled_d24 = flag("RSX_D3D12_GUARDED_LOCAL_TILE_DEPTH24S8_CLEAR");
	return word == 2 ? (transparent_tile ? tiled_d16 : linear_d16) :
		word == 4 && (transparent_tile ? tiled_d24 : linear_d24);
}

static bool guarded_local_integer_draw_enabled(u32 word, bool transparent_tile)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool linear_d16 = flag("RSX_D3D12_GUARDED_LOCAL_DEPTH16_DRAW");
	static const bool tiled_d16 = flag("RSX_D3D12_GUARDED_LOCAL_TILE_DEPTH16_DRAW");
	static const bool linear_d24 = flag("RSX_D3D12_GUARDED_LOCAL_DEPTH24S8_DRAW");
	static const bool tiled_d24 = flag("RSX_D3D12_GUARDED_LOCAL_TILE_DEPTH24S8_DRAW");
	return word == 2 ? (transparent_tile ? tiled_d16 : linear_d16) :
		word == 4 && (transparent_tile ? tiled_d24 : linear_d24);
}

static bool guarded_main_linear_integer_clear_enabled(u32 word)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool d16 = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_DEPTH16_CLEAR");
	static const bool d24 = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_DEPTH24S8_CLEAR");
	return word == 2 ? d16 : word == 4 && d24;
}

static bool guarded_main_linear_integer_draw_enabled(u32 word)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool d16 = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_DEPTH16_DRAW");
	static const bool d24 = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_DEPTH24S8_DRAW");
	return word == 2 ? d16 : word == 4 && d24;
}

static bool tiled_main_integer_draw_enabled(u32 word)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool d16 = flag("RSX_D3D12_TILED_DEPTH16_DRAW");
	static const bool d24 = flag("RSX_D3D12_TILED_DEPTH24S8_DRAW");
	return word == 2 ? d16 : word == 4 && d24;
}

static bool tiled_main_integer_clear_enabled(u32 word)
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool d16 = flag("RSX_D3D12_TILED_DEPTH16_CLEAR");
	static const bool d24 = flag("RSX_D3D12_TILED_DEPTH24S8_CLEAR");
	return word == 2 ? d16 : word == 4 && d24;
}

static bool guarded_linear_d16_draw_samples(u32 samples, const rsx::rsx_state& regs, bool main)
{
	if (samples == 1)
		return true;
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool local_msaa = flag("RSX_D3D12_GUARDED_LOCAL_DEPTH16_MSAA_DRAW");
	static const bool main_msaa = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_DEPTH16_MSAA_DRAW");
	return (main ? main_msaa : local_msaa) && (samples == 2 || samples == 4) && d3d12::allow_shared_msaa() &&
		regs.msaa_enabled() && !regs.msaa_alpha_to_one_enabled() && !regs.msaa_alpha_to_coverage_enabled();
}

static bool guarded_linear_depth_draw_supported(u32 word, u32 samples, const rsx::rsx_state& regs, bool main)
{
	if (regs.depth_bounds_test_enabled())
		return false;
	if (word == 2)
		return guarded_linear_d16_draw_samples(samples, regs, main) && regs.depth_test_enabled() &&
			regs.depth_write_enabled() && !regs.stencil_test_enabled();
	if (word != 4 || !tiled_depth_draw_can_write(regs, word))
		return false;
	if (samples == 1)
		return true;
	// Permit only a stencil producer on the expanded grid. We have
	// an exact integer stencil SRV, not a bit-exact D24 MSAA readback.
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool local_stencil = flag("RSX_D3D12_GUARDED_LOCAL_DEPTH24S8_MSAA_STENCIL_DRAW");
	static const bool main_stencil = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_DEPTH24S8_MSAA_STENCIL_DRAW");
	return (main ? main_stencil : local_stencil) && (samples == 2 || samples == 4) &&
		d3d12::allow_shared_msaa() && regs.msaa_enabled() && regs.stencil_test_enabled() &&
		!regs.depth_test_enabled() && !regs.depth_write_enabled() &&
		!regs.msaa_alpha_to_one_enabled() && !regs.msaa_alpha_to_coverage_enabled();
}

static bool guarded_linear_depth_clear_samples(u32 word, u32 samples, bool main, u32 aspects, u8 stencil_mask)
{
	if (samples == 1)
		return true;
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool local_msaa = flag("RSX_D3D12_GUARDED_LOCAL_DEPTH16_MSAA_CLEAR");
	static const bool main_msaa = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_DEPTH16_MSAA_CLEAR");
	static const bool local_stencil = flag("RSX_D3D12_GUARDED_LOCAL_DEPTH24S8_MSAA_STENCIL_CLEAR");
	static const bool main_stencil = flag("RSX_D3D12_GUARDED_MAIN_LINEAR_DEPTH24S8_MSAA_STENCIL_CLEAR");
	if ((samples != 2 && samples != 4) || !d3d12::allow_shared_msaa())
		return false;
	if (word == 2)
		return aspects == 1 && (main ? main_msaa : local_msaa);
	// Admit the native full-mask stencil clear only. D24 depth is
	// never downloaded or scattered through the stencil-only route.
	return word == 4 && aspects == 2 && stencil_mask == 0xff &&
		(main ? main_stencil : local_stencil);
}

static bool tiled_main_depth_clear_samples(u32 word, u32 samples, u32 aspects, u8 stencil_mask)
{
	if (samples == 1)
		return true;
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool d16 = flag("RSX_D3D12_TILED_DEPTH16_MSAA_CLEAR");
	static const bool d24 = flag("RSX_D3D12_TILED_DEPTH24S8_MSAA_STENCIL_CLEAR");
	return (samples == 2 || samples == 4) && d3d12::allow_shared_msaa() &&
		((word == 2 && d16) || (word == 4 && d24 && aspects == 2 && stencil_mask));
}

static bool tiled_main_depth_draw_samples(u32 word, u32 samples, const rsx::rsx_state& regs)
{
	if (samples == 1)
		return true;
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool d16 = flag("RSX_D3D12_TILED_DEPTH16_MSAA_DRAW");
	static const bool d24 = flag("RSX_D3D12_TILED_DEPTH24S8_MSAA_STENCIL_DRAW");
	return (samples == 2 || samples == 4) && d3d12::allow_shared_msaa() && regs.msaa_enabled() &&
		!regs.depth_bounds_test_enabled() && !regs.msaa_alpha_to_one_enabled() &&
		!regs.msaa_alpha_to_coverage_enabled() && ((word == 2 && d16) ||
			(word == 4 && d24 && regs.stencil_test_enabled() &&
				!regs.depth_test_enabled() && !regs.depth_write_enabled()));
}

bool D3D12GSRender::eligible_tiled_integer_depth(const rsx::surface_scaling_config_t& policy,
	rsx::framebuffer_creation_context operation) const
{
	const auto flag = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool native = flag("RSX_D3D12_NATIVE_ZETA_RESTORE");
	const auto& layout = m_ctx->fb.layout;
	const auto& clear = m_ctx->draw_state.clear;
	const auto& source = m_ctx->fb.memory_sources.zeta;
	const u32 word = d3d12::common_surface_traits::tiled_integer_depth_word(layout.depth_format);
	const u32 aspects = clear.mask & 3u;
	const auto samples = rsx::d3d12_sample_count(layout.aa_mode);
	const auto& regs = *m_ctx->register_state;
	const bool msaa_admitted = samples == 1 || (operation == rsx::context_draw
		? tiled_main_depth_draw_samples(word, samples, regs)
		: operation == rsx::context_clear_depth &&
			tiled_main_depth_clear_samples(word, samples, aspects, clear.stencil_write_mask));
	const bool local_depth = source.is_local_for(layout.zeta_address);
	const bool local_owned_draw = local_depth && operation == rsx::context_draw &&
		guarded_linear_depth_draw_supported(word, samples, regs, false) &&
		(guarded_local_integer_draw_enabled(word, false) || guarded_local_integer_draw_enabled(word, true));
	const bool local_owned_clear = operation == rsx::context_clear_depth && local_depth &&
		guarded_linear_depth_clear_samples(word, samples, false, aspects, clear.stencil_write_mask) &&
		(guarded_local_integer_clear_enabled(word, false) || guarded_local_integer_clear_enabled(word, true)) &&
		((aspects & 1u) || (word == 4 && (aspects & 2u) && clear.stencil_write_mask));
	const bool main_tiled_draw = tiled_main_integer_draw_enabled(word);
	const bool main_linear_draw = source.is_main_for(layout.zeta_address) && operation == rsx::context_draw &&
		guarded_main_linear_integer_draw_enabled(word) && guarded_linear_depth_draw_supported(word, samples, regs, true);
	const auto draw_planes = [&]
	{
		if (local_owned_draw || main_linear_draw)
			return true;
		return main_tiled_draw && (word == 2
			? regs.depth_test_enabled() && regs.depth_write_enabled() && !regs.stencil_test_enabled()
			: word == 4 && tiled_depth_draw_can_write(regs, word));
	};
	const bool main_linear_clear = operation == rsx::context_clear_depth &&
		guarded_linear_depth_clear_samples(word, samples, true, aspects, clear.stencil_write_mask) &&
		source.is_main_for(layout.zeta_address) && guarded_main_linear_integer_clear_enabled(word) &&
		((aspects & 1u) || (word == 4 && (aspects & 2u) && clear.stencil_write_mask));
	const bool main_tiled_clear = tiled_main_integer_clear_enabled(word);
	const bool clear_allowed = main_tiled_clear || local_owned_clear || main_linear_clear;
	const bool admitted = operation == rsx::context_clear_depth
		? (!clear.color_mask && clear_allowed && (word == 2 ? aspects == 1 : word == 4 && aspects))
		: operation == rsx::context_draw && draw_planes() &&
			layout.target == rsx::surface_target::none &&
			!m_taa_enabled && !m_fsr_requested && !m_object_motion_enabled &&
			!m_scene_capture_enabled && !m_scene_capture.active() && !m_ctx->rsxthr->capture_current_frame &&
			!m_active_query && !m_ctx->cond_render.hw_cond_active && tiled_draw_texture_gate(false, local_owned_draw);
	if (!native || !admitted || policy.scale_percent != 100 || m_ctx->fb.current_context != operation ||
		!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid) ||
		layout.raster_type != rsx::surface_raster_type::linear ||
		(!msaa_admitted && !local_owned_draw && !main_linear_draw && !local_owned_clear && !main_linear_clear) ||
		!layout.width || !layout.height ||
		std::any_of(layout.color_addresses.begin(), layout.color_addresses.end(), [](u32 ea) { return ea != 0; }) ||
		!layout.zeta_address || (!source.is_main_for(layout.zeta_address) && !local_owned_clear && !local_owned_draw))
		return false;

	const auto rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_zeta_pitch,
		layout.color_format, layout.depth_format, true);
	const u64 bytes = rows.occupied_bytes();
	if (!rows.valid() || bytes > UINT32_MAX || u64(layout.zeta_address) + bytes > (1ull << 32) ||
		u64(source.offset) + bytes > (1ull << 32))
		return false;
	const auto& fw = *m_ctx->rsxthr;
	const auto range = utils::address_range32::start_length(layout.zeta_address, static_cast<u32>(bytes));
	if (local_owned_clear || local_owned_draw)
	{
		// Both layouts are CPU-linear. Transparent bound tiles need
		// a separate opt-in and a proof for the entire tile envelope.
		const auto mapping = fw.read_tile_mapping();
		const bool allow_linear = local_owned_draw ? guarded_local_integer_draw_enabled(word, false)
			: guarded_local_integer_clear_enabled(word, false);
		const bool allow_tile = local_owned_draw ? guarded_local_integer_draw_enabled(word, true)
			: guarded_local_integer_clear_enabled(word, true);
		return (allow_linear && mapping.matches_unowned_linear_local_range(source.offset, range)) ||
			(allow_tile && mapping.matches_unowned_transparent_local_tile(source.offset, range, rows.pitch, rows.row_bytes));
	}
	if ((main_linear_clear || main_linear_draw) &&
		fw.read_tile_mapping().matches_unowned_linear_main_range(source.offset, range))
		return true;
	if (!msaa_admitted || (operation == rsx::context_clear_depth ? !main_tiled_clear : !main_tiled_draw))
		return false;
	return fw.overlaps_main_io_tile(utils::address_range32::start_length(source.offset, static_cast<u32>(bytes))) ||
		fw.overlaps_main_memory_tile(range);
}

bool D3D12GSRender::prepare_tiled_integer_depth_target(const rsx::surface_scaling_config_t& policy)
{
	const auto& layout = m_ctx->fb.layout;
	const auto& source = m_ctx->fb.memory_sources.zeta;
	const u32 address = layout.zeta_address;
	const u32 word = d3d12::common_surface_traits::tiled_integer_depth_word(layout.depth_format);
	ensure(word);
	const auto typed = get_depth_stencil_surface_format(layout.depth_format);
	const auto samples = rsx::d3d12_sample_count(layout.aa_mode);
	const auto rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_zeta_pitch,
		layout.color_format, layout.depth_format, true);
	auto& cache = surface_cache();
	const auto record_dsv = [&](ID3D12Resource* image)
	{
		auto& frame = get_current_resource_storage();
		D3D12_DEPTH_STENCIL_VIEW_DESC view{};
		view.Format = typed;
		view.ViewDimension = samples == 1 ? D3D12_DSV_DIMENSION_TEXTURE2D : D3D12_DSV_DIMENSION_TEXTURE2DMS;
		cache.current_ds_handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(frame.depth_stencil_descriptor_heap->GetCPUDescriptorHandleForHeapStart())
			.Offset(static_cast<INT>(frame.depth_stencil_descriptor_heap_index++) * m_descriptor_stride_dsv);
		m_device->CreateDepthStencilView(image, &view, cache.current_ds_handle);
	};
	if (has_tiled_attachment())
	{
		const u64 key = m_tiled_attachment_keys[1];
		if (!key)
			fmt::throw_exception("D3D12 cannot replace an active tiled attachment with a depth target");
		const auto& watch = m_watched_surfaces.at(key);
		const auto* main = watch.tiled->main_seed();
		if (!main)
			fmt::throw_exception("D3D12 attempted to replace an active LOCAL depth pair");
		const auto& plan = main->plan;
		if (!m_targets_bound || !watch.is_depth || watch.depth != layout.depth_format || watch.needs_writeback() ||
			watch.resource.Get() != cache.m_bound_depth_stencil.second ||
			plan.logical_range.start != address || plan.io_offset != source.offset ||
			plan.tile.descriptor.pitch != rows.pitch || plan.rows != rows.rows || plan.row_bytes != rows.row_bytes)
			fmt::throw_exception("D3D12 attempted to replace an active tiled depth owner");
		record_dsv(watch.resource.Get());
		return false;
	}

	if (cache.transient_color_slots() || cache.m_shared_draw_color_count || cache.m_shared_guest_clear ||
		(policy != m_resolution_policy && !m_watched_surfaces.empty()) ||
		!m_cpu_access_queue.can_read_protected_guest_baseline())
		fmt::throw_exception("D3D12 tiled integer depth needs an exclusive target and an idle CPU lease queue");
	namespace formats = d3d12::format_contract;
	if (!formats::native_view(formats::query(m_device.Get(), typed),
		D3D12_RESOURCE_DIMENSION_TEXTURE2D, formats::view_role::depth_stencil))
		fmt::throw_exception("D3D12 tiled integer depth requires native DSV support");
	const auto sample_plane = word == 2 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_X24_TYPELESS_G8_UINT;
	if (samples != 1 && (!formats::query_samples(m_device.Get(), typed, samples).quality_levels ||
		!formats::native_view(formats::query(m_device.Get(), sample_plane),
			D3D12_RESOURCE_DIMENSION_TEXTURE2D, formats::view_role::multisample_shader_load) ||
		!rows.valid() || rows.row_bytes / word > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		rows.rows > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION))
		fmt::throw_exception("D3D12 tiled D16 needs native multisample depth and expansion support");

	auto* old = cache.get_texture_from_depth_stencil_if_applicable(address);
	if (!can_replace_cached_attachment_with_tiled(address, old, true))
		fmt::throw_exception("D3D12 tiled target would replace unresolved cached guest content");
	const u64 previous_key = old ? (1ull << 63) | reinterpret_cast<u64>(old) : 0;
	using traits = d3d12::common_surface_traits;
	const bool local = source.is_local_for(address);
	std::optional<exclusive_attachment_seed> seed;
	const auto& clear = m_ctx->draw_state.clear;
	const u32 clear_aspects = clear.mask & 3u;
	if (local)
	{
		const bool depth_clear = m_ctx->fb.current_context == rsx::context_clear_depth;
		ensure((depth_clear && guarded_linear_depth_clear_samples(word, samples, false, clear_aspects, clear.stencil_write_mask)) ||
			(m_ctx->fb.current_context == rsx::context_draw &&
			 guarded_linear_depth_draw_supported(word, samples, *m_ctx->register_state, false)));
		const auto enabled = [&](bool tile) { return depth_clear ? guarded_local_integer_clear_enabled(word, tile)
			: guarded_local_integer_draw_enabled(word, tile); };
		if (enabled(true))
		{
			if (auto prepared = traits::prepare_local_depth_owner(*m_ctx->rsxthr, source, address,
				rows, layout.depth_format, m_guest_pages, true, false, previous_key))
				seed.emplace(std::move(*prepared));
		}
		if (!seed && enabled(false))
		{
			if (auto prepared = traits::prepare_local_depth_owner(*m_ctx->rsxthr, source, address,
				rows, layout.depth_format, m_guest_pages, false, false, previous_key))
				seed.emplace(std::move(*prepared));
		}
	}
	else
	{
		const bool depth_clear = m_ctx->fb.current_context == rsx::context_clear_depth;
		const auto& regs = *m_ctx->register_state;
		const bool linear_draw = m_ctx->fb.current_context == rsx::context_draw &&
			guarded_main_linear_integer_draw_enabled(word) && guarded_linear_depth_draw_supported(word, samples, regs, true);
		if (depth_clear ? (guarded_linear_depth_clear_samples(word, samples, true, clear_aspects, clear.stencil_write_mask) &&
			guarded_main_linear_integer_clear_enabled(word)) : linear_draw)
		{
			if (auto prepared = traits::prepare_local_depth_owner(*m_ctx->rsxthr, source, address,
				rows, layout.depth_format, m_guest_pages, false, true, previous_key))
				seed.emplace(std::move(*prepared));
		}
		if (!seed && (depth_clear ? (tiled_main_integer_clear_enabled(word) &&
			tiled_main_depth_clear_samples(word, samples, clear_aspects, clear.stencil_write_mask)) :
			(tiled_main_integer_draw_enabled(word) && tiled_main_depth_draw_samples(word, samples, regs))))
		{
			if (auto prepared = traits::prepare_tiled_owner(*m_ctx->rsxthr, source, address, rows, word, m_guest_pages, previous_key))
				seed.emplace(std::move(*prepared));
		}
	}
	if (!seed)
		fmt::throw_exception("D3D12 cannot acquire a private integer depth target");
	auto& storage = get_current_resource_storage();
	cache.detach_bindings(storage.command_list.Get());
	retire_clean_attachment_for_tiled(address, old, true);

	m_targets_bound = false;
	m_targets_dirty = true;
	const std::array<u32, 4> no_colors{};
	const std::array<float, 4> no_clear_color{};
	cache.prepare_render_target(storage, layout.color_format, layout.depth_format, layout.width, layout.height,
		rsx::surface_target::none, layout.aa_mode, no_colors, address, no_colors, rows.pitch,
		m_ctx, policy, m_device.Get(), no_clear_color, m_ctx->draw_state.clear.depth_value,
		word == 4 ? m_ctx->draw_state.clear.stencil_value : 0);
	auto* image = cache.m_bound_depth_stencil.second;
	try
	{
		if (!image || !arm_tiled_attachment_watch(image, std::move(*seed), std::nullopt))
			fmt::throw_exception("D3D12 could not restore a tiled integer depth target");
	}
	catch (...)
	{
		if (image && !has_tiled_attachment())
			cache.invalidate_attachment(address, image, true);
		throw;
	}
	m_framebuffer_layout = layout;
	m_resolution_policy = policy;
	m_active_sample_pattern = m_watched_surfaces.at(m_tiled_attachment_keys[1]).pattern;
	record_dsv(image);
	storage.pending_gpu_work = true;
	m_targets_bound = true;
	m_targets_dirty = false;
	m_ctx->graphics_state.clear(rsx::pipeline_state::rtt_config_dirty);
	return true;
}

static bool tiled_pair_blend_supported(const rsx::rsx_state& regs)
{
	using factor = rsx::blend_factor;
	using equation = rsx::blend_equation;
	const auto native_factor = [](factor value)
	{
		return value == factor::zero || value == factor::one ||
			value == factor::src_alpha || value == factor::one_minus_src_alpha ||
			value == factor::dst_alpha || value == factor::one_minus_dst_alpha;
	};
	const auto native_equation = [](equation value)
	{
		return value == equation::add || value == equation::subtract || value == equation::reverse_subtract;
	};
	// No blend constant approximation or special factors in this subset.
	return native_factor(regs.blend_func_sfactor_rgb()) && native_factor(regs.blend_func_dfactor_rgb()) &&
		native_factor(regs.blend_func_sfactor_a()) && native_factor(regs.blend_func_dfactor_a()) &&
		native_equation(regs.blend_equation_rgb()) && native_equation(regs.blend_equation_a());
}

static bool paired_transparent_local_depth_enabled(u32 depth_word, u32 samples)
{
	static const bool enabled = []
	{
		const auto* value = std::getenv("RSX_D3D12_TILED_COLOR_LOCAL_TRANSPARENT_DEPTH");
		return value && value[0] == '1' && !value[1];
	}();
	return enabled && samples == 1 && (depth_word == 2 || depth_word == 4);
}

std::optional<u8> D3D12GSRender::eligible_tiled_color_depth_pair(const rsx::surface_scaling_config_t& policy,
	rsx::framebuffer_creation_context operation) const
{
	const auto yes = [](const char* name)
	{
		const auto* value = std::getenv(name);
		return value && value[0] == '1' && !value[1];
	};
	static const bool native = yes("RSX_D3D12_NATIVE_ZETA_RESTORE");
	static const bool clear_enabled = yes("RSX_D3D12_TILED_COLOR_DEPTH_CLEAR");
	static const bool local_pair_clear = yes("RSX_D3D12_GUARDED_LOCAL_TILED_PAIR_CLEAR");
	static const bool local_pair_d24_clear = yes("RSX_D3D12_GUARDED_LOCAL_TILED_PAIR_D24S8_CLEAR");
	static const bool local_pair_draw = yes("RSX_D3D12_GUARDED_LOCAL_TILED_PAIR_DRAW");
	static const bool local_depth_clear = yes("RSX_D3D12_TILED_COLOR_LOCAL_DEPTH_CLEAR");
	static const bool local_d24_clear = yes("RSX_D3D12_TILED_COLOR_LOCAL_D24S8_CLEAR");
	static const bool local_d24_draw = yes("RSX_D3D12_TILED_COLOR_LOCAL_D24S8_DRAW");
	static const bool local_d24_msaa_clear = yes("RSX_D3D12_TILED_COLOR_LOCAL_D24S8_MSAA_CLEAR");
	static const bool local_d24_msaa_draw = yes("RSX_D3D12_TILED_COLOR_LOCAL_D24S8_MSAA_DRAW");
	static const bool local_depth_msaa_clear = yes("RSX_D3D12_TILED_COLOR_LOCAL_DEPTH_MSAA_CLEAR");
	static const bool local_depth_draw = yes("RSX_D3D12_TILED_COLOR_LOCAL_DEPTH_DRAW");
	static const bool local_depth_msaa_draw = yes("RSX_D3D12_TILED_COLOR_LOCAL_DEPTH_MSAA_DRAW");
	static const bool msaa_clear = yes("RSX_D3D12_TILED_COLOR_DEPTH_MSAA_CLEAR");
	static const bool msaa_draw = yes("RSX_D3D12_TILED_COLOR_DEPTH_MSAA_DRAW");
	static const bool msaa_s_clear = yes("RSX_D3D12_TILED_DEPTH24S8_MSAA_STENCIL_CLEAR");
	static const bool msaa_s_draw = yes("RSX_D3D12_TILED_DEPTH24S8_MSAA_STENCIL_DRAW");
	static const bool draw_enabled = yes("RSX_D3D12_TILED_COLOR_DEPTH_DRAW");
	const auto& layout = m_ctx->fb.layout;
	const auto& clear = m_ctx->draw_state.clear;
	using traits = d3d12::common_surface_traits;
	const u32 depth_word = traits::tiled_integer_depth_word(layout.depth_format);
	const u32 color_word = traits::tiled_color_word(layout.color_format);
	const auto samples = rsx::d3d12_sample_count(layout.aa_mode);
	const bool allow_msaa = operation == rsx::context_clear_all ? msaa_clear :
		operation == rsx::context_draw && msaa_draw;
	const auto& regs = *m_ctx->register_state;
	using sop = rsx::stencil_op;
	// A mixed color draw may consume D24S8 purely as a stencil test.
	// No authority is granted to the scratch MSAA depth or stencil.
	const bool read_only_local_stencil = operation == rsx::context_draw && depth_word == 4 &&
		m_ctx->fb.memory_sources.zeta.is_local_for(layout.zeta_address) &&
		regs.stencil_test_enabled() && !regs.depth_test_enabled() && !regs.depth_write_enabled() &&
		!regs.depth_bounds_test_enabled() && !regs.two_sided_stencil_test_enabled() &&
		regs.stencil_op_fail() == sop::keep && regs.stencil_op_zpass() == sop::keep &&
		regs.stencil_op_zfail() == sop::keep;
	const bool stencil_only_msaa = depth_word == 4 &&
		((operation == rsx::context_clear_all && msaa_s_clear && (clear.mask & 3u) == 2u && clear.stencil_write_mask) ||
		 (operation == rsx::context_draw && msaa_s_draw && regs.stencil_test_enabled() &&
			!regs.depth_test_enabled() && !regs.depth_write_enabled()));
	const bool msaa_admitted = samples == 1 || (allow_msaa && d3d12::allow_shared_msaa() &&
		(depth_word == 2 || stencil_only_msaa) && layout.color_format == rsx::surface_color_format::a8r8g8b8);
	const bool writes_zeta = (clear.mask & 1u) || (depth_word == 4 && (clear.mask & 2u) && clear.stencil_write_mask);
	if (!native || m_ctx->fb.current_context != operation || !depth_word ||
		policy.scale_percent != 100 || !m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid) ||
		!color_word ||
		layout.raster_type != rsx::surface_raster_type::linear || !msaa_admitted)
		return {};

	const auto slots = rsx::utility::get_rtt_indexes(layout.target);
	if (slots.size() != 1)
		return {};
	const u8 slot = slots.front();
	if (operation == rsx::context_clear_all)
	{
		if (!clear_enabled || !writes_zeta || !stored_native_clear_mask(layout.color_format, clear.color_mask))
			return {};
	}
	else if (operation == rsx::context_draw)
	{
		if (!draw_enabled || (layout.color_format != rsx::surface_color_format::a8r8g8b8 &&
			layout.color_format != rsx::surface_color_format::r5g6b5) ||
			!layout.color_write_enabled[slot] || (!tiled_depth_draw_can_write(regs, depth_word) && !read_only_local_stencil) ||
			regs.logic_op_enabled() ||
			((regs.blend_enabled_mask() & (1u << slot)) &&
				(layout.color_format != rsx::surface_color_format::a8r8g8b8 || !tiled_pair_blend_supported(regs))) ||
			(samples != 1 && (!regs.msaa_enabled() || regs.msaa_alpha_to_one_enabled() ||
				regs.msaa_alpha_to_coverage_enabled())) ||
			m_taa_enabled || m_fsr_requested || m_object_motion_enabled ||
			m_scene_capture_enabled || m_scene_capture.active() || m_ctx->rsxthr->capture_current_frame ||
			m_active_query || m_ctx->cond_render.hw_cond_active || !tiled_draw_texture_gate(false))
			return {};
	}
	else
		return {};
	const auto& sources = m_ctx->fb.memory_sources;
	const auto& fw = *m_ctx->rsxthr;
	const auto overlaps = [&](u32 address, const rsx::framebuffer_memory_source& source, rsx::surface_row_span rows)
	{
		const u64 bytes = rows.occupied_bytes();
		if (!address || !source.is_main_for(address) || !bytes || bytes > UINT32_MAX ||
			u64(address) + bytes > (1ull << 32) || u64(source.offset) + bytes > (1ull << 32))
			return false;
		const auto size = static_cast<u32>(bytes);
		return fw.overlaps_main_io_tile(utils::address_range32::start_length(source.offset, size)) ||
			fw.overlaps_main_memory_tile(utils::address_range32::start_length(address, size));
	};
	const auto color_rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_color_pitch[slot],
		layout.color_format, layout.depth_format, false);
	const auto depth_rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_zeta_pitch,
		layout.color_format, layout.depth_format, true);
	const u32 color_address = layout.color_addresses[slot];
	if (sources.color[slot].is_local_for(color_address))
	{
		const bool d16 = layout.depth_format == rsx::surface_depth_format2::z16_uint;
		const bool d24 = layout.depth_format == rsx::surface_depth_format2::z24s8_uint;
		const bool admits_local_pair = operation == rsx::context_clear_all
			? local_pair_clear && ((d16 && (clear.mask & 3u) == 1u) || (d24 && local_pair_d24_clear && writes_zeta))
			: operation == rsx::context_draw && local_pair_draw && d16 && regs.depth_test_enabled() &&
				regs.depth_write_enabled() && !regs.depth_bounds_test_enabled() && !regs.stencil_test_enabled() &&
				!(regs.blend_enabled_mask() & (1u << slot)) && tiled_draw_texture_gate(false, true);
		if (!admits_local_pair || samples != 1 || layout.color_format != rsx::surface_color_format::a8r8g8b8 ||
			!sources.zeta.is_local_for(layout.zeta_address))
			return {};
		const auto tile_range = [](u32 address, rsx::surface_row_span rows) -> std::optional<utils::address_range32>
		{
			const u64 bytes = rows.occupied_bytes();
			if (!rows.valid() || !bytes || bytes > UINT32_MAX || u64(address) + bytes > (1ull << 32))
				return {};
			return utils::address_range32::start_length(address, static_cast<u32>(bytes));
		};
		const auto color_range = tile_range(color_address, color_rows);
		const auto depth_range = tile_range(layout.zeta_address, depth_rows);
		if (!color_range || !depth_range || color_range->overlaps(*depth_range))
			return {};
		const auto mapping = fw.read_tile_mapping();
		const auto color_tile = mapping.unowned_transparent_local_tile_envelope(sources.color[slot].offset,
			*color_range, color_rows.pitch, color_rows.row_bytes);
		const auto depth_tile = mapping.unowned_transparent_local_tile_envelope(sources.zeta.offset,
			*depth_range, depth_rows.pitch, depth_rows.row_bytes);
		const auto page_envelope = [](const auto& tile)
		{
			return utils::address_range32::start_end(tile.start & ~4095u, tile.end | 4095u);
		};
		if (!color_tile || !depth_tile || page_envelope(*color_tile).overlaps(page_envelope(*depth_tile)))
			return {};
		return slot;
	}
	if (!overlaps(color_address, sources.color[slot], color_rows))
		return {};
	if (sources.zeta.is_local_for(layout.zeta_address))
	{
		const bool d16 = layout.depth_format == rsx::surface_depth_format2::z16_uint;
		const bool d24 = layout.depth_format == rsx::surface_depth_format2::z24s8_uint;
		const bool d24_single = d24 && samples == 1;
		const bool d24_stencil_clear = d24 && samples != 1 && local_d24_msaa_clear &&
			local_depth_msaa_clear && stencil_only_msaa;
		const bool d24_stencil_draw = d24 && samples != 1 && local_d24_msaa_draw &&
			local_depth_msaa_draw && stencil_only_msaa;
		const bool supported = operation == rsx::context_clear_all
			? local_depth_clear && ((local_d24_clear && (d24_single || d24_stencil_clear)) ||
				(d16 && (samples == 1 || local_depth_msaa_clear) && (clear.mask & 3u) == 1u))
			: local_depth_draw && operation == rsx::context_draw && tiled_draw_texture_gate(false, true) &&
				// The common pair gate and the native PSO validate D24 test/write
				// semantics and the ARGB8 blend subset before any draw.
				((local_d24_draw && (d24_single || d24_stencil_draw)) ||
					(d16 && (samples == 1 || local_depth_msaa_draw) && !regs.stencil_test_enabled()));
		if (!supported || (samples != 1 && samples != 2 && samples != 4) ||
			layout.color_format != rsx::surface_color_format::a8r8g8b8 ||
			!depth_rows.valid() || !color_rows.valid())
			return {};
		if (paired_transparent_local_depth_enabled(depth_word, samples))
		{
			const u64 bytes = depth_rows.occupied_bytes();
			if (bytes > UINT32_MAX || u64(layout.zeta_address) + bytes > (1ull << 32))
				return {};
			const auto range = utils::address_range32::start_length(layout.zeta_address, static_cast<u32>(bytes));
			const auto mapping = fw.read_tile_mapping();
			if (!mapping.matches_unowned_linear_local_range(sources.zeta.offset, range) &&
				!mapping.matches_unowned_transparent_local_tile(sources.zeta.offset, range, depth_rows.pitch, depth_rows.row_bytes))
				return {};
		}
	}
	else if (!overlaps(layout.zeta_address, sources.zeta, depth_rows))
		return {};
	return slot;
}

bool D3D12GSRender::prepare_tiled_color_depth_targets(u8 slot, const rsx::surface_scaling_config_t& policy)
{
	auto& cache = surface_cache();
	if (has_tiled_attachment() || cache.transient_color_slots() || cache.m_shared_draw_color_count ||
		cache.m_shared_guest_clear || (policy != m_resolution_policy && !m_watched_surfaces.empty()) ||
		!m_cpu_access_queue.can_read_protected_guest_baseline())
		fmt::throw_exception("D3D12 tiled color/depth pair requires unowned targets");

	const auto& layout = m_ctx->fb.layout;
	const auto& sources = m_ctx->fb.memory_sources;
	const auto& clear = m_ctx->draw_state.clear;
	const auto rtv = get_color_surface_format(layout.color_format);
	const auto dsv = get_depth_stencil_surface_format(layout.depth_format);
	namespace formats = d3d12::format_contract;
	const auto rtv_caps = formats::query(m_device.Get(), rtv);
	const bool blending = m_ctx->fb.current_context == rsx::context_draw &&
		(m_ctx->register_state->blend_enabled_mask() & (1u << slot));
	if (!formats::native_view(rtv_caps, D3D12_RESOURCE_DIMENSION_TEXTURE2D, formats::view_role::render_target) ||
		(blending && !(rtv_caps.support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE)) ||
		!formats::native_view(formats::query(m_device.Get(), dsv),
		D3D12_RESOURCE_DIMENSION_TEXTURE2D, formats::view_role::depth_stencil))
		fmt::throw_exception("D3D12 tiled color/depth pair requires native views");

	const u32 color_address = layout.color_addresses[slot];
	const u32 depth_address = layout.zeta_address;
	using traits = d3d12::common_surface_traits;
	const u32 depth_word = traits::tiled_integer_depth_word(layout.depth_format);
	const u32 color_word = traits::tiled_color_word(layout.color_format);
	ensure(depth_word && color_word);
	const auto samples = rsx::d3d12_sample_count(layout.aa_mode);
	const auto color_rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_color_pitch[slot],
		layout.color_format, layout.depth_format, false);
	const auto depth_rows = d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_zeta_pitch,
		layout.color_format, layout.depth_format, true);
	const auto sample_plane = depth_word == 2 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_X24_TYPELESS_G8_UINT;
	if (samples != 1 && (layout.color_format != rsx::surface_color_format::a8r8g8b8 ||
		!formats::query_samples(m_device.Get(), rtv, samples).quality_levels ||
		!formats::query_samples(m_device.Get(), dsv, samples).quality_levels ||
		!formats::native_view(rtv_caps, D3D12_RESOURCE_DIMENSION_TEXTURE2D, formats::view_role::multisample_shader_load) ||
		!formats::native_view(formats::query(m_device.Get(), sample_plane),
			D3D12_RESOURCE_DIMENSION_TEXTURE2D, formats::view_role::multisample_shader_load) ||
		!color_rows.valid() || !depth_rows.valid() || color_rows.row_bytes / color_word > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		color_rows.rows > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION))
		fmt::throw_exception("D3D12 tiled color/depth pair requires multisample render and expansion support");

	auto* old_color = cache.get_texture_from_render_target_if_applicable(color_address);
	auto* old_depth = cache.get_texture_from_depth_stencil_if_applicable(depth_address);
	if (!can_replace_cached_attachment_with_tiled(color_address, old_color, false) ||
		!can_replace_cached_attachment_with_tiled(depth_address, old_depth, true))
		fmt::throw_exception("D3D12 tiled color/depth pair would replace unresolved cached guest content");

	const u64 previous_color = old_color ? (1ull << 63) | reinterpret_cast<u64>(old_color) : 0;
	const u64 previous_depth = old_depth ? (1ull << 63) | reinterpret_cast<u64>(old_depth) : 0;
	const bool both_local = sources.color[slot].is_local_for(color_address);
	auto color_seed = both_local ? std::optional<traits::tiled_owner_seed>{} :
		traits::prepare_tiled_owner(*m_ctx->rsxthr, sources.color[slot], color_address,
			color_rows, color_word, m_guest_pages, previous_color);
	auto local_color_seed = both_local
		? traits::prepare_local_color_owner(*m_ctx->rsxthr, sources.color[slot], color_address,
			color_rows, layout.color_format, m_guest_pages, true, false, previous_color)
		: std::optional<traits::local_color_owner_seed>{};
	const bool mixed = sources.zeta.is_local_for(depth_address);
	auto depth_seed = mixed ? std::optional<traits::tiled_owner_seed>{} :
		traits::prepare_tiled_owner(*m_ctx->rsxthr, sources.zeta, depth_address, depth_rows, depth_word, m_guest_pages, previous_depth);
	auto local_seed = [&]() -> std::optional<traits::local_depth_owner_seed>
	{
		if (!mixed)
			return {};
		if (both_local)
			return traits::prepare_local_depth_owner(*m_ctx->rsxthr, sources.zeta, depth_address,
				depth_rows, layout.depth_format, m_guest_pages, true, false, previous_depth);
		if (paired_transparent_local_depth_enabled(depth_word, samples))
		{
			if (auto tile = traits::prepare_local_depth_owner(*m_ctx->rsxthr, sources.zeta, depth_address,
				depth_rows, layout.depth_format, m_guest_pages, true, false, previous_depth))
				return tile;
		}
		return traits::prepare_local_depth_owner(*m_ctx->rsxthr, sources.zeta, depth_address,
			depth_rows, layout.depth_format, m_guest_pages, false, false, previous_depth);
	}();
	if (both_local ? (!local_color_seed || !local_seed) : (!color_seed || !(depth_seed || local_seed)))
		fmt::throw_exception("D3D12 tiled color/depth pair could not acquire both private mappings");
	if (depth_seed && !traits::disjoint_tiled_attachment_plans(color_seed->plan, depth_seed->plan))
		fmt::throw_exception("D3D12 tiled color/depth pair requires disjoint tile envelopes and logical ranges");
	const auto& regs = *m_ctx->register_state;
	const bool clear_stencil_only = m_ctx->fb.current_context == rsx::context_clear_all &&
		(clear.mask & 3u) == 2u && clear.stencil_write_mask;
	const bool draw_stencil_only = m_ctx->fb.current_context == rsx::context_draw &&
		regs.stencil_test_enabled() && !regs.depth_test_enabled() && !regs.depth_write_enabled();
	if (local_seed && !both_local && ((samples != 1 && samples != 2 && samples != 4) ||
		(m_ctx->fb.current_context != rsx::context_clear_all && m_ctx->fb.current_context != rsx::context_draw) ||
		(layout.depth_format != rsx::surface_depth_format2::z16_uint &&
			(layout.depth_format != rsx::surface_depth_format2::z24s8_uint ||
				(samples != 1 && !clear_stencil_only && !draw_stencil_only))) ||
		layout.color_format != rsx::surface_color_format::a8r8g8b8 ||
		u64(color_seed->plan.tile.base_address) + color_seed->plan.tile.descriptor.size > local_seed->plan.range.start ||
		color_seed->plan.logical_range.overlaps(local_seed->plan.range)))
		fmt::throw_exception("D3D12 mixed framebuffer requires compatible ARGB8/integer ZETA and disjoint MAIN/LOCAL ranges");
	auto& frame = get_current_resource_storage();
	cache.detach_bindings(frame.command_list.Get());
	m_targets_bound = false;
	m_targets_dirty = true;
	retire_clean_attachment_for_tiled(color_address, old_color, false);
	retire_clean_attachment_for_tiled(depth_address, old_depth, true);

	std::array<u32, 4> addresses{};
	addresses[slot] = color_address;
	const auto value = layout.color_format == rsx::surface_color_format::r5g6b5
		? tiled_rgb565_clear_value(regs.clear_color_g(), regs.clear_color_b())
		: std::array<float, 4>{clear.color_r / 255.f, clear.color_g / 255.f, clear.color_b / 255.f, clear.color_a / 255.f};
	try
	{
		cache.prepare_render_target(frame, layout.color_format, layout.depth_format, layout.width, layout.height,
			layout.target, layout.aa_mode, addresses, depth_address, layout.actual_color_pitch, layout.actual_zeta_pitch,
			m_ctx, policy, m_device.Get(), value, clear.depth_value, depth_word == 4 ? clear.stencil_value : 0);
		std::array<tiled_attachment_request, 2> requests{{
			{cache.m_bound_render_targets[slot].second, both_local ? exclusive_attachment_seed{std::move(*local_color_seed)} :
				exclusive_attachment_seed{std::move(*color_seed)}, layout.color_format},
			{cache.m_bound_depth_stencil.second, mixed ? exclusive_attachment_seed{std::move(*local_seed)} :
				exclusive_attachment_seed{std::move(*depth_seed)}, std::nullopt}}};
		if (!arm_tiled_attachment_group(requests))
			fmt::throw_exception("D3D12 tiled color/depth pair could not restore both targets");
	}
	catch (...)
	{
		// No clear was recorded. Only these freshly bound resources
		// can be retired here; existing GPU authority is never replaced.
		ensure(!has_tiled_attachment());
		if (auto* view = cache.get_texture_from_render_target_if_applicable(color_address))
			cache.invalidate_attachment(color_address, view, false);
		if (auto* view = cache.get_texture_from_depth_stencil_if_applicable(depth_address))
			cache.invalidate_attachment(depth_address, view, true);
		throw;
	}

	D3D12_RENDER_TARGET_VIEW_DESC color_view{};
	color_view.Format = rtv;
	color_view.ViewDimension = samples == 1 ? D3D12_RTV_DIMENSION_TEXTURE2D : D3D12_RTV_DIMENSION_TEXTURE2DMS;
	cache.current_rtts_handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(frame.render_targets_descriptors_heap->GetCPUDescriptorHandleForHeapStart())
		.Offset(static_cast<INT>(frame.render_targets_descriptors_heap_index++) * m_descriptor_stride_rtv);
	m_device->CreateRenderTargetView(cache.m_bound_render_targets[slot].second, &color_view, cache.current_rtts_handle);
	D3D12_DEPTH_STENCIL_VIEW_DESC depth_view{};
	depth_view.Format = dsv;
	depth_view.ViewDimension = samples == 1 ? D3D12_DSV_DIMENSION_TEXTURE2D : D3D12_DSV_DIMENSION_TEXTURE2DMS;
	cache.current_ds_handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(frame.depth_stencil_descriptor_heap->GetCPUDescriptorHandleForHeapStart())
		.Offset(static_cast<INT>(frame.depth_stencil_descriptor_heap_index++) * m_descriptor_stride_dsv);
	m_device->CreateDepthStencilView(cache.m_bound_depth_stencil.second, &depth_view, cache.current_ds_handle);

	m_framebuffer_layout = layout;
	m_resolution_policy = policy;
	m_active_sample_pattern = m_watched_surfaces.at(m_tiled_attachment_keys[1]).pattern;
	frame.pending_gpu_work = true;
	m_targets_bound = true;
	m_targets_dirty = false;
	m_ctx->graphics_state.clear(rsx::pipeline_state::rtt_config_dirty);
	return true;
}

static bool tiled_draw_has_supported_input(const rsx::rsx_state& regs)
{
	const auto& clause = regs.current_draw_clause;
	// The common upload path verifies and pins each actual LOCAL index
	// and vertex window. An eligible array clause must keep DMA synchronous.
	const bool supported = clause.command == rsx::draw_command::inlined_array ||
		(!clause.is_immediate_draw && !g_cfg.video.multithreaded_rsx &&
			(clause.command == rsx::draw_command::array ||
				(clause.command == rsx::draw_command::indexed &&
					regs.index_array_location() == CELL_GCM_LOCATION_LOCAL)));
	return supported && !clause.empty() && clause.pass_count() == 1;
}

bool D3D12GSRender::guard_linear_local_framebuffers()
{
	static const bool enabled = []
	{
		const auto* value = std::getenv("RSX_D3D12_GUARD_LINEAR_LOCAL_FRAMEBUFFERS");
		return value && value[0] == '1' && !value[1];
	}();
	return enabled;
}

bool D3D12GSRender::guard_linear_main_framebuffers()
{
	static const bool enabled = []
	{
		const auto* value = std::getenv("RSX_D3D12_GUARD_LINEAR_MAIN_FRAMEBUFFERS");
		return value && value[0] == '1' && !value[1];
	}();
	return enabled;
}

bool D3D12GSRender::prepare_render_targets(ID3D12GraphicsCommandList *copycmdlist,
	bool reconcile_sampled, std::optional<rsx::framebuffer_creation_context> tiled_operation)
{
    const auto policy=d3d12::resolution_policy();
	if (has_pending_tiled_vm_unmap())
		fmt::throw_exception("D3D12 tiled framebuffer cannot be drawn before pending VM writeback");
	apply_surface_invalidations();
	if (tiled_operation)
	{
		if (const auto slot = eligible_tiled_color_depth_pair(policy, *tiled_operation))
		{
			if (*tiled_operation == rsx::context_draw)
			{
				const bool local = m_ctx->fb.memory_sources.zeta.is_local_for(m_ctx->fb.layout.zeta_address);
				const auto& regs = *m_ctx->register_state;
				if (!tiled_draw_has_supported_input(regs) || !tiled_draw_texture_gate(true, local))
					fmt::throw_exception("D3D12 tiled color/depth draw needs one supported pass and texture state");
			}
			return prepare_tiled_color_depth_targets(*slot, policy);
		}
		if (eligible_tiled_integer_depth(policy, *tiled_operation))
		{
			if (*tiled_operation == rsx::context_draw)
			{
				const auto& regs = *m_ctx->register_state;
				const bool local = m_ctx->fb.memory_sources.zeta.is_local_for(m_ctx->fb.layout.zeta_address);
				if (!tiled_draw_has_supported_input(regs) || !tiled_draw_texture_gate(true, local))
					fmt::throw_exception("D3D12 integer depth draw needs one supported pass and texture state");
			}
			return prepare_tiled_integer_depth_target(policy);
		}
		if (const auto slot = eligible_tiled_color_slot(policy, *tiled_operation))
		{
			if (*tiled_operation == rsx::context_draw)
			{
				const auto& regs = *m_ctx->register_state;
				if (!tiled_draw_has_supported_input(regs) || !tiled_draw_texture_gate(true))
					fmt::throw_exception("D3D12 tiled color draw needs one supported pass and texture state");
			}
			return prepare_tiled_color_target(*slot, policy);
		}
	}
	if (has_tiled_attachment())
		fmt::throw_exception("D3D12 tiled color owner cannot be used as a normal framebuffer");
	// If a selective float-DSV reload failed after publication, retry
	// against the original bound image before generic rebinding can
	// re-import depth. Never consume a page from an unfinished batch.
	const auto [zeta_address, zeta_image] = surface_cache().m_bound_depth_stencil;
	if (zeta_image)
	{
		const u64 key = (1ull << 63) | reinterpret_cast<u64>(zeta_image);
		const auto found = m_watched_surfaces.find(key);
		if (found != m_watched_surfaces.end() && found->second.alias_stencil_reload_pending)
		{
			auto& record = found->second;
			const auto grid = watched_grid(record);
			const auto size = grid.occupied_bytes();
			ensure(record.blit_view_stale && record.is_depth && record.depth == rsx::surface_depth_format2::z24s8_float &&
				record.owner == m_ctx && record.address == zeta_address && record.common &&
				record.common->use() == d3d12::attachment_use::depth_write &&
				grid.valid() && size && size <= UINT32_MAX && size <= (1ull << 32) - zeta_address);
			for (const auto page_key : m_guest_pages.surface_hits(zeta_address, static_cast<u32>(size)))
			{
				const auto& owner = m_watched_surfaces.at(page_key);
				ensure(!owner.needs_writeback() && !owner.shared_writeback_pending);
			}
			reload_bound_alias_view(record, {});
		}
	}
	auto layout = m_ctx->fb.layout;
	const auto target_slots = rsx::utility::get_rtt_indexes(layout.target);
	static const bool allow_dormant_aliases = []
	{
		const auto* value = std::getenv("RSX_D3D12_DORMANT_COLOR_ALIASES");
		return value && value[0] == '1' && !value[1];
	}();
	u8 null_color_aliases = 0;
	if (allow_dormant_aliases && m_ctx->fb.current_context == rsx::context_draw &&
		m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid) &&
		layout.raster_type == rsx::surface_raster_type::linear && target_slots.size() > 1 &&
		!m_ctx->register_state->logic_op_enabled() && !m_ctx->register_state->msaa_alpha_to_coverage_enabled())
	{
		const auto samples = rsx::d3d12_sample_count(layout.aa_mode);
		std::array<rsx::surface_row_span, 4> grids{};
		u8 selected = 0, writable = 0;
		bool missing = false, interior_hole = false;
		for (usz i = 0; i < target_slots.size(); ++i)
		{
			const auto slot = target_slots[static_cast<u32>(i)];
			if (!layout.color_addresses[slot])
			{
				missing = true;
				continue;
			}
			interior_hole |= missing; // keep old handling for unrelated holes
			selected |= 1u << slot;
			if (m_ctx->register_state->color_write_enabled(slot) ||
				m_ctx->register_state->color_write_enabled(static_cast<int>(i)))
				writable |= 1u << slot;
			grids[slot] = d3d12::guest_surface_rows(layout.width, layout.height, samples,
				layout.actual_color_pitch[slot], layout.color_format, layout.depth_format, false);
		}
		if (!interior_hole)
		{
			const auto zeta = layout.zeta_address
				? d3d12::guest_surface_rows(layout.width, layout.height, samples, layout.actual_zeta_pitch,
					layout.color_format, layout.depth_format, true)
				: rsx::surface_row_span{};
			// Z/S keeps its native view and remains available for tests.
			// Only a proven no-write color output loses its guest ownership.
			null_color_aliases = rsx::find_dormant_color_aliases(layout.color_addresses, grids, selected, writable,
				layout.zeta_address, zeta);
		}
	}
	// Resolve overlapping native color attachments to one guest image
	// after the draw. The full candidate set must be proven before binding.
	static const bool allow_disjoint_writers = []
	{
		const auto* value = std::getenv("RSX_D3D12_BYTE_DISJOINT_MRT");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool allow_equal_color_writes = []
	{
		const auto* value = std::getenv("RSX_D3D12_EQUAL_MRT");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool allow_equal_zeta_writes = []
	{
		const auto* value = std::getenv("RSX_D3D12_EQUAL_ZETA");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool allow_exact_base_draw = []
	{
		const auto* value = std::getenv("RSX_D3D12_EXACT_BASE_MRT");
		return value && value[0] == '1' && !value[1];
	}();
	u8 mirrored_color_slots = 0;
	u8 shared_draw_color_count = 0, shared_draw_blend_mask = 0;
	bool shared_color_blocked_by_tests = false;
	std::array<u8, 4> shared_draw_guest_slots{};
	std::array<u8, 4> disjoint_color_writes{};
	bool equal_color_writes = false, equal_zeta_writes = false;
	const auto& regs = *m_ctx->register_state;
	const auto color_count = target_slots.size();
	const UINT draw_samples = m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid)
		? rsx::d3d12_sample_count(layout.aa_mode) : 1;
	u8 blend_mask = 0;
	for (u8 i = 0; i < color_count; ++i)
		if (regs.blend_enabled_mask() & (1u << target_slots[i]))
			blend_mask |= 1u << i;
	u8 disjoint_zeta = 0, disjoint_zeta_writes = 0, shared_stencil_read_mask = 0;
	u8 shared_stencil_op_read_mask = 0;
	bool shared_stencil_compare_reads = false, shared_depth_compare_reads = false;
	const bool has_zeta = layout.zeta_address != 0;
	const bool z_test = regs.depth_test_enabled();
	const bool s_test = regs.stencil_test_enabled();
	const bool z16 = d3d12::shared_zeta_is_16bit(layout.depth_format);
	const u8 zeta_read_lanes = (z_test ? (z16 ? 0x3 : 0x7) : 0) | (s_test ? 0x8 : 0);
	const u8 depth_word = z16 ? 2 : 4;
	const bool two_sided = s_test && regs.two_sided_stencil_test_enabled();
	// The current D3D12 PSO shares masks and the reference between
	// faces, but already carries distinct operations and comparisons.
	const bool shared_stencil_state = !two_sided ||
		(regs.stencil_mask() == regs.back_stencil_mask() &&
		 regs.stencil_func_mask() == regs.back_stencil_func_mask() &&
		 regs.stencil_func_ref() == regs.back_stencil_func_ref());
	using compare_func = rsx::comparison_function;
	const bool depth_always = !z_test || regs.depth_func() == compare_func::always;
	const bool depth_never = z_test && regs.depth_func() == compare_func::never;
	const bool stencil_never = s_test && regs.stencil_func() == compare_func::never &&
		(!two_sided || regs.back_stencil_func() == compare_func::never);
	const bool color_blocked_by_tests = has_zeta && (depth_never || stencil_never);
	const auto stencil_bits = [&](auto op_mask, auto compare, auto fail, auto pass, auto zfail)
	{
		return d3d12::reachable_stencil_op_bits(op_mask(fail), op_mask(pass), op_mask(zfail),
			compare == compare_func::always, compare == compare_func::never, depth_always, depth_never);
	};
	const auto all_stencil_bits = [&](auto op_mask) -> u8
	{
		if (!s_test || !regs.stencil_mask())
			return 0;
		return stencil_bits(op_mask, regs.stencil_func(), regs.stencil_op_fail(), regs.stencil_op_zpass(), regs.stencil_op_zfail()) |
			(two_sided ? stencil_bits(op_mask, regs.back_stencil_func(), regs.back_stencil_op_fail(),
				regs.back_stencil_op_zpass(), regs.back_stencil_op_zfail()) : 0);
	};
	const u8 stencil_op_bits = all_stencil_bits([&](auto op)
	{
		return d3d12::stencil_op_read_mask(op, regs.stencil_mask());
	});
	const u8 stencil_write_mask = all_stencil_bits([&](auto op) -> u8
	{
		return op == rsx::stencil_op::keep ? 0 : regs.stencil_mask();
	});
	const d3d12::guest_z24s8_writes zeta_guest_writes{
		z_test && !color_blocked_by_tests && regs.depth_write_enabled(), stencil_write_mask};
	// In the new Z16F writer case preflight the same unscaled, single
	// sample D32 descriptor used by the target allocator. Do not rely
	// on shader depth restoration for this extension.
	const bool exact_z16f = has_zeta && zeta_guest_writes.depth &&
		layout.depth_format == rsx::surface_depth_format2::z16_float &&
		draw_samples == 1 && policy.scale_percent == 100 && can_copy_z16f_grid(m_device.Get(), layout.width, layout.height);
	const bool valid_zeta = !has_zeta || (zeta_read_lanes && (!z16 || !s_test) &&
		d3d12::supports_shared_guest_zeta(layout.depth_format, zeta_guest_writes.byte_lanes(z16), exact_z16f) &&
		shared_stencil_state && !regs.depth_bounds_test_enabled());
	const auto zg = d3d12::guest_surface_rows(layout.width, layout.height, draw_samples,
		layout.actual_zeta_pitch, layout.color_format, layout.depth_format, true);
	// Existing per-sample expansion can publish integer Z16 or only
	// the stencil plane of integer Z24S8. Keep multisample Z24 writes
	// out of aliased draws until its depth precision is covered.
	const bool msaa_integer_zeta = layout.depth_format == rsx::surface_depth_format2::z16_uint ||
		(layout.depth_format == rsx::surface_depth_format2::z24s8_uint && !zeta_guest_writes.depth);
	const bool valid_color_samples = draw_samples == 1 ||
		(d3d12::allow_shared_msaa() && (!has_zeta || msaa_integer_zeta) &&
		 (layout.color_format == rsx::surface_color_format::a8r8g8b8 ||
		  layout.color_format == rsx::surface_color_format::a8b8g8r8));
	const bool stencil_compare_reads = s_test && (d3d12::comparison_reads_old(regs.stencil_func()) ||
		(two_sided && d3d12::comparison_reads_old(regs.back_stencil_func())));
	const bool depth_compare_reads = z_test && d3d12::comparison_reads_old(regs.depth_func());
	const u8 compared_lanes = (depth_compare_reads ? (zeta_read_lanes & 7) : 0) | (zeta_read_lanes & 8);
	const auto zeta_reads = d3d12::guest_zeta_test_authority(compared_lanes, depth_word,
		stencil_compare_reads ? regs.stencil_func_mask() : 0, stencil_op_bits);
	if (allow_disjoint_writers && !null_color_aliases && m_ctx->fb.current_context == rsx::context_draw &&
		m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid) &&
		color_count >= (has_zeta ? 1u : 2u) && color_count <= 4 && valid_zeta && (!has_zeta || zg.valid()) &&
		layout.raster_type == rsx::surface_raster_type::linear && policy.scale_percent == 100 &&
		valid_color_samples &&
		!regs.logic_op_enabled() &&
		!regs.msaa_alpha_to_coverage_enabled())
	{
		std::array<u8, 4> native{};
		std::array<rsx::surface_byte_authority, 4> owners{}, blend_reads{};
		std::array<rsx::surface_row_span, 4> grids{};
		std::array<d3d12::guest_draw_rows, 4> draw_rows{};
		const auto& clip = m_ctx->draw_state.scissor;
		const D3D12_RECT draw_clip{clip.x1, clip.y1, clip.x2, clip.y2};
		const d3d12::guest_extent extent{layout.width, layout.height};
		const auto zeta_rows = d3d12::shared_draw_rows(layout.zeta_address, zg, extent, draw_samples, depth_word, draw_clip);
		bool valid = true, overlap = false, compare = false, compare_zeta = false;
		// Prove native restore for D24 depth and for D32S8 where
		// stencil must be refreshed without touching floating depth.
		const bool float_z24 = layout.depth_format == rsx::surface_depth_format2::z24s8_float;
		const bool raw_z24_restore = allow_equal_zeta_writes && draw_samples == 1 && layout.width && layout.height &&
			((layout.depth_format == rsx::surface_depth_format2::z24s8_uint && zeta_guest_writes.depth) ||
			 (float_z24 && zeta_guest_writes.stencil_mask)) &&
			d3d12::plan_raw_zeta_restore(m_device.Get(), CD3DX12_RESOURCE_DESC::Tex2D(
				float_z24 ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS,
				layout.width, layout.height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)).plane_count == 2;
		const bool comparable_zeta = allow_equal_zeta_writes &&
			d3d12::supports_equal_guest_zeta(layout.depth_format, draw_samples, zeta_guest_writes, raw_z24_restore);
		bool colors_preserve_float_z24_depth = true;
		const auto depth_bytes = d3d12::guest_lane_authority(7, 4);
		u8 duplicate_slots = 0;
		for (u8 i = 0; i < color_count && valid; ++i)
		{
			// B-only already binds guest B as native RTV 0. Prove the
			// guest geometry and masks using B without moving the output.
			const u8 guest_slot = target_slots[i];
			const u32 address = layout.color_addresses[guest_slot];
			native[i] = (regs.color_mask_r(guest_slot) ? D3D12_COLOR_WRITE_ENABLE_RED : 0) |
				(regs.color_mask_g(guest_slot) ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
				(regs.color_mask_b(guest_slot) ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) |
				(regs.color_mask_a(guest_slot) ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0);
			native[i] = color_blocked_by_tests ? 0 : d3d12::stored_color_write_mask(layout.color_format, native[i]);
			owners[i] = d3d12::shared_guest_color_authority(layout.color_format, native[i]);
			grids[i] = d3d12::guest_surface_rows(layout.width, layout.height, draw_samples,
				layout.actual_color_pitch[guest_slot], layout.color_format, layout.depth_format, false);
			valid = address && owners[i].valid() && (!native[i] || owners[i]) && grids[i].valid();
			draw_rows[i] = d3d12::shared_draw_rows(address, grids[i], extent, draw_samples, owners[i].word, draw_clip);
			const auto& curr = draw_rows[i];
			const u8 read_channels = valid && (blend_mask & (1u << i))
				? d3d12::shared_guest_blend_read_channels(layout.color_format, regs, native[i]) : 0;
			blend_reads[i] = d3d12::shared_blend_read_authority(layout.color_format, read_channels, owners[i].word);
			if (valid && has_zeta)
			{
				if (address == layout.zeta_address) { valid = false; break; }
				if (grids[i].intersects(address, zg, layout.zeta_address))
				{
					overlap = true;
					if (float_z24 && comparable_zeta &&
						curr.rows.conflicts_masked_bits(curr.address, owners[i], zg, layout.zeta_address, depth_bytes))
						colors_preserve_float_z24_depth = false;
					// Agreement after the draw cannot waive either
					// direction of a destination read hazard.
					const auto zeta_writes = d3d12::guest_zeta_write_authority(zeta_guest_writes, depth_word);
					valid = !curr.rows.conflicts_masked_bits(curr.address, owners[i], zeta_rows.rows, zeta_rows.address, zeta_reads) &&
						!curr.rows.conflicts_masked_bits(curr.address, blend_reads[i], zeta_rows.rows, zeta_rows.address, zeta_writes);
					if (valid && curr.rows.conflicts_masked_bits(curr.address, owners[i], zeta_rows.rows, zeta_rows.address, zeta_writes))
					{
						valid = comparable_zeta;
						compare_zeta = true;
					}
				}
			}
			for (u8 j = 0; j < i && valid; ++j)
			{
				const u32 previous = layout.color_addresses[target_slots[j]];
				if (address == previous)
				{
					// Duplicate bases may not bind one native image twice.
					// Each mirror keeps its own guest pitch and is restored
					// from RAM, so the row proof below can cover both grids.
					valid = allow_exact_base_draw && (draw_samples == 1 || !has_zeta);
					if (!valid) break;
					duplicate_slots |= 1u << guest_slot;
				}
				if (!grids[i].intersects(address, grids[j], previous)) continue;
				overlap = true;
				const auto& prior = draw_rows[j];
				if (curr.rows.conflicts_masked_bits(curr.address, blend_reads[i], prior.rows, prior.address, owners[j]) ||
					curr.rows.conflicts_masked_bits(curr.address, owners[i], prior.rows, prior.address, blend_reads[j]))
				{
					valid = false;
					break; // equal final values cannot prove destination reads
				}
				if (curr.rows.conflicts_masked_bits(curr.address, owners[i], prior.rows, prior.address, owners[j]))
				{
					valid = allow_equal_color_writes;
					compare = true; // color results must agree before any publication
				}
			}
		}
		if (valid && overlap && (!compare_zeta || colors_preserve_float_z24_depth))
		{
			mirrored_color_slots = duplicate_slots;
			shared_draw_color_count = static_cast<u8>(color_count);
			shared_draw_blend_mask = blend_mask;
			shared_color_blocked_by_tests = color_blocked_by_tests;
			for (u8 i = 0; i < shared_draw_color_count; ++i)
				shared_draw_guest_slots[i] = target_slots[i];
			disjoint_color_writes = native;
			equal_color_writes = compare;
			equal_zeta_writes = compare_zeta;
			if (has_zeta)
			{
				disjoint_zeta = zeta_read_lanes;
				shared_stencil_read_mask = s_test ? regs.stencil_func_mask() : 0;
				shared_stencil_op_read_mask = stencil_op_bits;
				shared_stencil_compare_reads = stencil_compare_reads;
				shared_depth_compare_reads = depth_compare_reads;
				disjoint_zeta_writes = zeta_guest_writes.byte_lanes(z16);
			}
		}
	}
	const auto& clip = m_ctx->draw_state.scissor;
	const D3D12_RECT guest_scissor{clip.x1, clip.y1, clip.x2, clip.y2};
	const auto guest_clear = allow_disjoint_writers && policy.scale_percent == 100 &&
		m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid)
		? plan_shared_guest_clear(m_device.Get(), layout, m_ctx->fb.current_context, regs, m_ctx->draw_state.clear, guest_scissor)
		: guest_clear_plan{};
	const bool shared_guest_clear = guest_clear.count != 0 &&
		(!guest_clear.mirrored_color_slots || allow_exact_base_draw);
	if (shared_guest_clear)
	{
		null_color_aliases = guest_clear.duplicate_color_slots;
		mirrored_color_slots = guest_clear.mirrored_color_slots;
	}

	// Check even when the existing native bindings can be reused. The
	// framebuffer's recorded EA alone cannot prove its original DMA
	// window is still linear. Tiled owners were considered first.
	const bool strict_local_framebuffers = guard_linear_local_framebuffers();
	const bool strict_main_framebuffers = guard_linear_main_framebuffers();
	const auto& fw = *m_ctx->rsxthr;
	const UINT samples = rsx::d3d12_sample_count(layout.aa_mode);
	const u64 rows = u64(layout.height) * (samples > 1 ? samples / 2 : 1);
	if ((strict_main_framebuffers || strict_local_framebuffers) &&
		m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid))
	{
		// One firmware snapshot for the complete set. The guard is
		// released before subsequent reconciliation or GPU work.
		const auto mapping = fw.read_tile_mapping();
		const auto check = [&](u32 address, u32 pitch, const rsx::framebuffer_memory_source& source)
		{
			if (!address)
				return;
			constexpr u64 local_base = rsx::constants::local_mem_base;
			const u64 bytes = u64(pitch) * rows;
			const bool main = source.is_main_for(address) || address < local_base;
			const bool local = source.is_local_for(address) ||
				(fw.local_mem_size && address < local_base + fw.local_mem_size &&
				 (address >= local_base || bytes > local_base - address));
			if ((!strict_main_framebuffers || !main) && (!strict_local_framebuffers || !local))
				return;
			if (!bytes || bytes > UINT32_MAX || bytes > (1ull << 32) - address)
				fmt::throw_exception("Invalid D3D12 framebuffer pitched span @0x%x", address);
			const auto range = utils::address_range32::start_length(address, static_cast<u32>(bytes));
			// Use the same mapping contract as the ordinary-watch
			// provenance capture. A valid reverse entry does not exclude
			// a second direct IO alias or an active firmware write lease.
			if (strict_main_framebuffers && main &&
				(!source.is_main_for(address) || !mapping.matches_unowned_linear_main_range(source.offset, range)))
				fmt::throw_exception("D3D12 guarded framebuffer needs an unaliased, unowned linear MAIN mapping @0x%x", address);
			if (strict_local_framebuffers && local &&
				(!source.is_local_for(address) || !mapping.matches_unowned_linear_local_range(source.offset, range)))
				fmt::throw_exception("D3D12 guarded framebuffer needs an unaliased, unowned linear LOCAL mapping @0x%x", address);
		};
		for (const auto slot : target_slots)
			if (!(null_color_aliases & (1u << slot)))
				check(layout.color_addresses[slot], layout.actual_color_pitch[slot], m_ctx->fb.memory_sources.color[slot]);
		check(layout.zeta_address, layout.actual_zeta_pitch, m_ctx->fb.memory_sources.zeta);
	}

	if (policy == m_resolution_policy && !m_targets_dirty &&
		shared_guest_clear == surface_cache().m_shared_guest_clear &&
		disjoint_zeta == surface_cache().m_byte_disjoint_zeta &&
		shared_stencil_read_mask == surface_cache().m_shared_stencil_read_mask &&
		shared_stencil_op_read_mask == surface_cache().m_shared_stencil_op_read_mask &&
		shared_stencil_compare_reads == surface_cache().m_shared_stencil_compare_reads &&
		shared_depth_compare_reads == surface_cache().m_shared_depth_compare_reads &&
		disjoint_zeta_writes == surface_cache().m_byte_disjoint_zeta_writes &&
		equal_color_writes == surface_cache().m_equal_overlap_color_writes &&
		equal_zeta_writes == surface_cache().m_equal_overlap_zeta_writes &&
		shared_draw_color_count == surface_cache().m_shared_draw_color_count &&
		shared_draw_blend_mask == surface_cache().m_shared_draw_blend_mask &&
		shared_color_blocked_by_tests == surface_cache().m_shared_color_blocked_by_tests &&
		shared_draw_guest_slots == surface_cache().m_shared_draw_guest_slots &&
		mirrored_color_slots == surface_cache().transient_color_slots() &&
		disjoint_color_writes == surface_cache().m_byte_disjoint_color_writes &&
		null_color_aliases == surface_cache().m_null_color_aliases &&
		!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_dirty))
	{
		if (!reconcile_sampled)
			return false;
		const auto watched_count = m_watched_surfaces.size();
		for (const auto key : sampled_2d_reconciliation_candidates())
			reconcile_unbound_stale_blit_view(key, true);

		// The reconciliation cannot retire a bound view. Synchronous
		// download resets the command list, not the RTV/DSV heaps or
		// their indices. Keep these handles; refresh samplers for all
		// slots only if reconciliation actually removed a watched view.
		const bool texture_views_changed = watched_count != m_watched_surfaces.size();
		if (texture_views_changed)
			get_current_resource_storage().pending_gpu_work = true;
		return texture_views_changed;
	}

	std::array<float, 4> clear_color =
	{
		m_ctx->register_state->clear_color_r() / 255.f,
		m_ctx->register_state->clear_color_g() / 255.f,
		m_ctx->register_state->clear_color_b() / 255.f,
		m_ctx->register_state->clear_color_a() / 255.f,
	};

	if (!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid))
	{
		m_targets_dirty = false;
		m_ctx->graphics_state.clear(rsx::pipeline_state::rtt_config_dirty);
		return false;
	}
	if (layout.raster_type != rsx::surface_raster_type::linear)
		fmt::throw_exception("D3D12 surface coherence requires a linear guest raster layout");

	// A framebuffer switch is not a CPU write. Keep compatible GPU-owned
	// surfaces resident; only conflicting aliases must be committed to RAM.
	auto requested_sample_pattern = d3d12::sample_pattern::center;
	switch (layout.aa_mode)
	{
	case rsx::surface_antialiasing::center_1_sample: requested_sample_pattern = d3d12::sample_pattern::center; break;
	case rsx::surface_antialiasing::diagonal_centered_2_samples: requested_sample_pattern = d3d12::sample_pattern::diagonal; break;
	case rsx::surface_antialiasing::square_centered_4_samples: requested_sample_pattern = d3d12::sample_pattern::square; break;
	case rsx::surface_antialiasing::square_rotated_4_samples: requested_sample_pattern = d3d12::sample_pattern::rotated; break;
	}
	// Only real images acquire guest ownership. Keep the omitted slots
	// in the native RTV array so later fragment outputs never move.
	for (const auto slot : target_slots)
		if (null_color_aliases & (1u << slot))
			layout.color_addresses[slot] = 0;

	struct requested_attachment
	{
		u32 address, pitch;
		bool depth;
		rsx::framebuffer_memory_source source;
	};
	std::array<requested_attachment, 5> requested{};
	std::array<rsx::surface_row_span, 5> requested_runs{};
	usz count = 0;
	for (const auto slot : target_slots)
		if (layout.color_addresses[slot])
			requested[count++] = {layout.color_addresses[slot], layout.actual_color_pitch[slot], false, m_ctx->fb.memory_sources.color[slot]};
	if (layout.zeta_address)
		requested[count++] = {layout.zeta_address, layout.actual_zeta_pitch, true, m_ctx->fb.memory_sources.zeta};

	// Resolve the whole requested set before releasing any watched
	// image, allocating attachments, or publishing a new binding.
	// The common graph engine has already applied exact-address zeta
	// arbitration. Do not guess the result of simultaneous pixel writes.
	bool pitched_ranges_disjoint = true;
	for (usz i = 0; i < count; ++i)
	{
		const auto& [address, pitch, depth, source] = requested[i];
		const u64 span = u64(pitch) * rows;
		auto& runs = requested_runs[i];
		runs = d3d12::guest_surface_rows(layout.width, layout.height, samples, pitch,
			layout.color_format, layout.depth_format, depth);
		if (!runs.valid() || !span || span > UINT32_MAX || span > (1ull << 32) - address ||
			!vm::check_addr(address, vm::page_writable, static_cast<u32>(span)))
			fmt::throw_exception("Invalid or unmapped D3D12 framebuffer guest geometry @0x%x", address);
		const auto bytes = static_cast<u32>(span);
		const auto range = utils::address_range32::start_length(address, bytes);
		const bool io_tiled = source.is_main_for(address) && u64(source.offset) + bytes <= (1ull << 32) &&
			fw.overlaps_main_io_tile(utils::address_range32::start_length(source.offset, bytes));
		if (io_tiled || fw.overlaps_main_memory_tile(range))
			fmt::throw_exception("D3D12 guest surface tiling/coherence is not implemented");
		for (usz j = 0; j < i; ++j)
		{
			const auto& previous = requested[j];
			if (!shared_guest_clear && !shared_draw_color_count && runs.intersects(address, requested_runs[j], previous.address))
				fmt::throw_exception("D3D12 simultaneous overlapping guest attachments @0x%x and @0x%x",
					address, previous.address);
			pitched_ranges_disjoint &= u64(address) + span <= previous.address ||
				u64(previous.address) + u64(previous.pitch) * rows <= address;
		}
	}

	const auto is_current_mirror = [&](const watched_surface& record)
	{
		return record.owner == m_ctx && surface_cache().is_transient_color_view(record.resource.Get());
	};
	for (const auto& [key, record] : m_watched_surfaces)
		if (is_current_mirror(record))
			ensure(!record.needs_writeback() && !record.shared_writeback_pending);

	if (policy != m_resolution_policy)
	{
		// Commit old GPU-owned contents using their own geometry only
		// after the incoming framebuffer has passed preflight.
		std::vector<std::pair<u64, u32>> previous;
		for (const auto& [key, record] : m_watched_surfaces)
			if (!is_current_mirror(record))
				previous.emplace_back(key, record.address);
		preflight_surface_retirement(previous);
		for (const auto& [key, address] : previous)
			synchronize_surface_memory(address, 1, true, key);
		copycmdlist = get_current_resource_storage().command_list.Get();
		m_resolution_policy = policy;
	}

	// Narrow opt-in migration: move the same resource and its guest watch
	// across stores instead of materializing a redundant readback/restore.
	// No reinterpretation, overlapping attachments, or MSAA transfer.
	static const bool allow_native_handoff = []
	{
		const auto* value = std::getenv("RSX_D3D12_SURFACE_HANDOFF");
		return value && value[0] == '1' && !value[1];
	}();
	if (allow_native_handoff && m_lazy_context_surfaces && samples == 1 && pitched_ranges_disjoint)
	{
		std::array<rsx::render_targets::attachment_move, 5> moves{};
		std::array<watched_surface*, 5> moved_watches{};
		usz pending_moves = 0;
		bool ready = true;
		for (usz i = 0; i < count && ready; ++i)
		{
			const auto& [address, pitch, depth, unused_source] = requested[i];
			(void)unused_source;
			const u64 span = u64(pitch) * rows;
			const auto indexed = m_watched_surface_ranges.find(address);
			if (indexed == m_watched_surface_ranges.end())
			{
				ready = false;
				break;
			}
			const auto watch = m_watched_surfaces.find(indexed->second);
			ensure(watch != m_watched_surfaces.end());
			auto& record = watch->second;
			if (!record.owner || !record.owner->resources || record.is_depth != depth || record.blit_view_stale ||
				record.address != address || record.pitch != pitch || record.pattern != requested_sample_pattern ||
				!record.common || record.common->guest_pitched_bytes() != span ||
				!(record.common->get_resolution_scaling_config() == m_resolution_policy))
			{
				ready = false;
				break;
			}
			const bool native_match = depth
				? rsx::render_target_traits::ds_has_format_width_height(record.resource.Get(), layout.depth_format, layout.width, layout.height)
				: rsx::render_target_traits::rtt_has_format_width_height(record.resource.Get(), layout.color_format, layout.width, layout.height);
			const bool guest_match = depth
				? d3d12::common_surface_traits::matches_guest_properties(*record.common, layout.depth_format, layout.width, layout.height, layout.aa_mode)
				: d3d12::common_surface_traits::matches_guest_properties(*record.common, layout.color_format, layout.width, layout.height, layout.aa_mode);
			if (!native_match || !guest_match || !d3d12::matches_guest_attachment_key(record.resource.Get(),
				{pitch, UINT(layout.aa_mode), depth ? UINT(layout.depth_format) : UINT(layout.color_format)}))
			{
				ready = false;
				break;
			}
			if (record.owner == m_ctx)
				continue;

			auto& previous = static_cast<d3d12::context_resources&>(*record.owner->resources).surfaces;
			moves[pending_moves] = {&previous, address, record.resource.Get(), span, depth};
			moved_watches[pending_moves++] = &record;
		}
		if (ready && pending_moves)
		{
			// Handoff is optional and mutates ownership before the
			// ordinary retirement search. Decline it if any pending
			// publication could stale a retained view, even if the two
			// owners do not write the same bits.
			const auto all_bits = d3d12::guest_lane_authority(1, 1);
			for (const auto& [key, record] : m_watched_surfaces)
			{
				if (!ready) break;
				if (record.shared_writeback_pending)
				{
					ready = false;
					break;
				}
				if (!record.needs_writeback()) continue;
				const auto write = describe_surface_writeback(record);
				ready = write.range.rows.valid() &&
					std::none_of(m_watched_surfaces.begin(), m_watched_surfaces.end(), [&](const auto& entry)
					{
						if (entry.first == key || is_current_mirror(entry.second)) return false;
						const auto& other = entry.second;
						const auto extent = d3d12::guest_size(other.resource.Get());
						const auto rows = d3d12::guest_surface_rows(extent.width, extent.height,
							other.resource->GetDesc().SampleDesc.Count, other.pitch, other.color, other.depth, other.is_depth);
						return write.conflicts({rows, other.address, 0}, all_bits);
					});
			}
		}
		if (ready && pending_moves && surface_cache().adopt_detached_attachments(std::span(moves).first(pending_moves), m_ctx))
		{
			// Publication is one serialized change. No calls that might
			// invalidate caches occur until every watch names the new owner.
			for (usz i = 0; i < pending_moves; ++i)
			{
				moved_watches[i]->owner = m_ctx;
				moved_watches[i]->common->ctx = m_ctx;
			}
			for (usz i = 0; i < pending_moves; ++i)
				invalidate_context_textures(moves[i].address, ::narrow<u32>(moves[i].span));
		}
	}
	u64 resident_bytes = 0;
	for (const auto& [key, record] : m_watched_surfaces)
    {
        const auto desc=record.resource->GetDesc();
        const u32 pixel_bytes=record.is_depth?
            (desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS?8:desc.Format==DXGI_FORMAT_R32_TYPELESS?4:2):
            rsx::get_format_block_size_in_bytes(record.color);
        // Eviction budgets count physical GPU storage; coherence ranges below
        // still count original guest pitch/height. Scaling must not hide VRAM.
        resident_bytes+=u64(desc.Width)*desc.Height*pixel_bytes*desc.SampleDesc.Count;
    }
	const bool trim = resident_bytes > 256ull * 1024 * 1024 || m_watched_surfaces.size() > 64;
	static const bool compare_surface_metadata = []
	{
		const auto* value = std::getenv("RSX_D3D12_SURFACE_COMPARE");
		return value && value[0] == '1' && !value[1];
	}();
	// Opt in while the rest of the common store is still under migration.
	// Start with one unscaled, single-sample color attachment, no other
	// watched ranges, compatible formats and a proven pixel rectangle.
	static const bool allow_color_inheritance = []
	{
		const auto* value = std::getenv("RSX_D3D12_SURFACE_INHERIT");
		return value && value[0] == '1' && !value[1];
	}();
	static const bool allow_partial_inheritance = []
	{
		const auto* value = std::getenv("RSX_D3D12_SURFACE_PARTIAL_INHERIT");
		return value && value[0] == '1' && !value[1];
	}();
	u64 inheritance_key = 0;
	d3d12::guest_color_overlap inherited_overlap;
	d3d12::exact_color_run_plan inherited_runs;
	if (allow_color_inheritance && !trim && m_resolution_policy.scale_percent == 100 &&
		samples == 1 && !layout.zeta_address && target_slots.size() == 1 && m_watched_surfaces.size() == 1)
	{
		const u8 slot = target_slots.front();
		const auto& [key, record] = *m_watched_surfaces.begin();
		const auto address = layout.color_addresses[slot];
		const auto pitch = layout.actual_color_pitch[slot];
		const u64 span = u64(pitch) * rows;
		if (record.common && record.owner == m_ctx && !is_current_mirror(record) && !record.is_depth &&
			!record.blit_view_stale && record.needs_writeback() &&
			!record.pending_blit && !record.common->dirty() && record.pattern == requested_sample_pattern &&
			d3d12::exact_guest_color_authority(record.color, record.resource.Get(), record.pending_color).full() &&
			d3d12::color_inheritance_formats_compatible(record.color, layout.color_format) &&
			address && record.common->get_spp() == 1 &&
			record.common->width() == record.common->get_surface_width() &&
			record.common->height() == record.common->get_surface_height() &&
			(address != record.address || pitch != record.pitch || record.color != layout.color_format || record.common->width() != layout.width ||
				record.common->height() != layout.height) &&
			layout.height <= UINT16_MAX && span && span <= UINT32_MAX && span <= (1ull << 32) - address &&
			vm::check_addr(address, vm::page_writable | vm::page_readable, static_cast<u32>(span)) &&
			!m_ctx->rsxthr->overlaps_main_memory_tile(utils::address_range32::start_length(address, static_cast<u32>(span))))
		{
			const auto src = d3d12::guest_surface_rows(record.common->get_surface_width(),
				record.common->get_surface_height(), 1, record.pitch, record.color, record.depth, false);
			const auto dst = d3d12::guest_surface_rows(layout.width, layout.height, 1, pitch,
				layout.color_format, layout.depth_format, false);
			inherited_overlap = d3d12::rectangular_color_overlap(address, dst, record.address, src, layout.color_format);
			if (inherited_overlap && (allow_partial_inheritance ||
				inherited_overlap.covers_source(record.common->get_surface_width(), record.common->get_surface_height())))
				inheritance_key = key;
			else if (!inherited_overlap)
			{
				inherited_runs = d3d12::complete_color_overlap(address, dst, record.address, src, layout.color_format);
				if (inherited_runs.count)
					inheritance_key = key;
			}
		}
	}
	// Each source either transfers its entire dirty grid or commits
	// the complement of one exact rectangle. Destination pieces must
	// be disjoint, including when pitch changes produce multiple runs.
	struct inherited_source
	{
		u64 key;
		d3d12::guest_color_overlap overlap;
		d3d12::exact_color_run_plan runs;
		rsx::surface_row_span complement_grid{}; // full layout used to write only the complement

		std::span<const d3d12::guest_color_overlap> regions() const
		{
			return runs.count ? runs.regions() : std::span(&overlap, 1);
		}
	};
	constexpr usz max_inherited_sources = 4;
	std::array<inherited_source, max_inherited_sources> inherited_batch{};
	usz inherited_count = 0;
	constexpr u64 complement_budget = 128ull * 1024 * 1024;
	u64 complement_bytes = 0;
	if (allow_color_inheritance && !trim && m_resolution_policy.scale_percent == 100 &&
		samples == 1 && !layout.zeta_address && target_slots.size() == 1 && count == 1 && m_watched_surfaces.size() > 1)
	{
		const auto& [address, pitch, depth, unused_source] = requested[0];
		(void)unused_source;
		ensure(!depth);
		for (const auto& [key, record] : m_watched_surfaces)
		{
			const auto& src = record.common;
			if (!src || record.owner != m_ctx || is_current_mirror(record) || record.is_depth ||
				record.blit_view_stale || !record.needs_writeback() ||
				record.pending_blit || src->dirty() ||
				!d3d12::exact_guest_color_authority(record.color, record.resource.Get(), record.pending_color).full() ||
				src->get_spp() != 1 || record.pattern != requested_sample_pattern ||
				!d3d12::color_inheritance_formats_compatible(record.color, layout.color_format))
				continue;
			const auto source_runs = d3d12::guest_surface_rows(src->get_surface_width(), src->get_surface_height(),
				1, record.pitch, record.color, record.depth, false);
			inherited_source candidate{key, d3d12::rectangular_color_overlap(address, requested_runs[0],
				record.address, source_runs, layout.color_format), {}};
			if (!candidate.overlap ||
				!candidate.overlap.covers_source(src->get_surface_width(), src->get_surface_height()))
			{
				if (!candidate.overlap)
					candidate.runs = d3d12::exact_color_overlap(address, requested_runs[0],
						record.address, source_runs, layout.color_format);
				if (!candidate.overlap && !candidate.runs.count)
					continue;
				if (!candidate.runs.covers_source(source_runs))
				{
					const auto occupied = source_runs.occupied_bytes();
					if (!allow_partial_inheritance || !occupied || occupied > UINT32_MAX ||
						occupied > (1ull << 32) - record.address ||
						source_runs.packed_bytes() > complement_budget - complement_bytes ||
						!vm::check_addr(record.address, vm::page_writable, static_cast<u32>(occupied)))
						continue;
					candidate.complement_grid = source_runs;
				}
			}
			bool disjoint = true;
			for (usz i = 0; i < inherited_count && disjoint; ++i)
				for (const auto& earlier : inherited_batch[i].regions())
					for (const auto& next : candidate.regions())
						disjoint &= !earlier.destination.intersects(next.destination);
			if (!disjoint || inherited_count == inherited_batch.size())
			{
				inherited_count = 0;
				break;
			}
			if (candidate.complement_grid.valid())
				complement_bytes += candidate.complement_grid.packed_bytes();
			inherited_batch[inherited_count++] = candidate;
		}
		if (inherited_count < 2)
			inherited_count = 0;
	}
	const auto batch = std::span(inherited_batch).first(inherited_count);
	std::vector<std::pair<u64, u32>> retire;
	for (const auto& [key, record] : m_watched_surfaces)
	{
		if (is_current_mirror(record)) continue;
		const auto desc = record.resource->GetDesc();
		const u64 old_size = record.common ? record.common->guest_pitched_bytes()
			: u64(record.pitch) * d3d12::guest_size(record.resource.Get()).height * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
		const auto guest = d3d12::guest_size(record.resource.Get());
		const auto old_runs = d3d12::guest_surface_rows(guest.width, guest.height, desc.SampleDesc.Count,
			record.pitch, record.color, record.depth, record.is_depth);
		bool conflict = false, reused = false;
		const auto consider = [&](u32 address, u32 pitch, bool depth)
		{
			if (!address || u64(record.address) >= u64(address) + u64(pitch) * rows || u64(address) >= u64(record.address) + old_size) return;
			const auto requested_runs = d3d12::guest_surface_rows(layout.width, layout.height, samples,
				pitch, layout.color_format, layout.depth_format, depth);
			if (old_runs.valid() && requested_runs.valid() &&
				!old_runs.intersects(record.address, requested_runs, address))
				return;

			const bool same_binding = record.owner == m_ctx && address == record.address && record.is_depth == depth &&
				record.pitch == pitch && record.pattern == requested_sample_pattern;
			bool compatible = false;
			if (same_binding && !record.blit_view_stale)
			{
				const auto legacy = [&]
				{
					const auto guest = d3d12::guest_size(record.resource.Get());
					return guest.width == layout.width && guest.height == layout.height && desc.SampleDesc.Count == samples &&
						(depth ? record.depth == layout.depth_format : record.color == layout.color_format);
				};
				compatible = depth
					? surface_cache().can_reuse_attachment(address, record.resource.Get(), layout.depth_format,
						layout.width, layout.height, pitch, layout.aa_mode, m_resolution_policy)
					: surface_cache().can_reuse_attachment(address, record.resource.Get(), layout.color_format,
						layout.width, layout.height, pitch, layout.aa_mode, m_resolution_policy);
				if (compare_surface_metadata && compatible != legacy())
					rsx_log.warning("D3D12 surface binding mismatch @0x%x: exact reuse=%u; following binding decision",
						address, u32(compatible));
			}
			reused |= compatible;
			conflict |= !compatible;
		};
		for (auto slot : target_slots) consider(layout.color_addresses[slot], layout.actual_color_pitch[slot], false);
		consider(layout.zeta_address, layout.actual_zeta_pitch, true);
		const bool in_batch = std::any_of(batch.begin(), batch.end(), [key](const auto& source) { return source.key == key; });
		if (key != inheritance_key && !in_batch && (conflict || (trim && !reused)))
			retire.emplace_back(key, record.address);
	}
	// Include the later materializations in the same preflight. An
	// inheritance path can fall back to RAM after allocation, and an
	// exact-base group initializes its mirrors from the old owner.
	auto publication = retire;
	const auto include = [&](u64 key, u32 address)
	{
		if (std::none_of(publication.begin(), publication.end(),
			[key](const auto& entry) { return entry.first == key; }))
			publication.emplace_back(key, address);
	};
	if (inheritance_key)
		include(inheritance_key, m_watched_surfaces.at(inheritance_key).address);
	for (const auto& source : batch)
		include(source.key, m_watched_surfaces.at(source.key).address);
	std::vector<std::pair<u64, u32>> canonical;
	if (mirrored_color_slots)
		for (const auto& [key, record] : m_watched_surfaces)
			if (!is_current_mirror(record) && record.owner == m_ctx &&
				(record.needs_writeback() || record.shared_writeback_pending) &&
				std::any_of(requested.begin(), requested.begin() + count, [&](const auto& attachment)
				{
					return record.address == attachment.address && record.is_depth == attachment.depth;
				}))
			{
				canonical.emplace_back(key, record.address);
				include(key, record.address);
			}
	// A compatible retained view is not necessarily still current:
	// an older owner can publish only a few channels into its grid.
	// Close over affected, independently writable owners before
	// committing any bytes. Each extra dirty key is added only once.
	std::vector<std::pair<u64, surface_writeback_plan>> changed;
	for (const auto& [key, address] : publication)
	{
		const auto& record = m_watched_surfaces.at(key);
		if (record.needs_writeback())
			changed.emplace_back(key, describe_surface_writeback(record));
	}
	const auto scheduled = [](const auto& list, u64 key)
	{
		return std::any_of(list.begin(), list.end(), [key](const auto& entry) { return entry.first == key; });
	};
	std::vector<u64> reload;
	bool requires_exact_publication = false;
	if (!changed.empty())
	{
		const auto all_bits = d3d12::guest_lane_authority(1, 1);
		std::shared_lock lock(m_context_cache_mutex);
		for (usz next = 0; next < changed.size(); ++next)
		{
			// Copy before growing the worklist: callbacks must not use a
			// reference into a potentially reallocated vector.
			const auto source = changed[next];
			for (const auto& [key, record] : m_watched_surfaces)
			{
				if (source.first == key || is_current_mirror(record) || scheduled(retire, key) ||
					key == inheritance_key || std::find(reload.begin(), reload.end(), key) != reload.end() ||
					std::any_of(batch.begin(), batch.end(), [key](const auto& item) { return item.key == key; }))
					continue;
				const auto desc = record.resource->GetDesc();
				const auto size = d3d12::guest_size(record.resource.Get());
				const auto rows = d3d12::guest_surface_rows(size.width, size.height, desc.SampleDesc.Count,
					record.pitch, record.color, record.depth, record.is_depth);
				if (!source.second.conflicts({rows, record.address, 0}, all_bits))
					continue;
				// The current context is rebinding. Never unlink a
				// retained attachment another context has bound.
				const auto context = m_context_caches.find(record.owner);
				if (record.owner != m_ctx && context != m_context_caches.end())
				{
					const auto& surfaces = context->second->surfaces;
					auto* image = record.resource.Get();
					if (surfaces.m_bound_depth_stencil.second == image ||
						std::any_of(surfaces.m_bound_render_targets.begin(), surfaces.m_bound_render_targets.end(),
							[image](const auto& target) { return target.second == image; }))
						fmt::throw_exception("D3D12 framebuffer writeback would stale another context's bound attachment");
				}
				if (record.shared_writeback_pending)
					fmt::throw_exception("D3D12 framebuffer writeback would stale an unresolved shared attachment");
				if (record.needs_writeback() && !scheduled(canonical, key))
				{
					const auto pending = describe_surface_writeback(record);
					const auto zeta = record.pending_z24s8;
					// Use only the standalone writeback paths that
					// decode one aspect. Never import the other native
					// plane into RAM as part of closing this batch.
					const bool separate_zeta = pending.exact_z24s8 &&
						(!zeta.depth ? zeta.stencil_mask != 0 :
							!zeta.stencil_mask && record.depth == rsx::surface_depth_format2::z24s8_uint);
					const bool legacy_exact = record.is_depth ? separate_zeta : pending.exact_color;
					const bool supported_by_batch = !inheritance_key && batch.empty() &&
						can_publish_exact_single_sample(record, pending);
					if (record.owner != m_ctx || desc.SampleDesc.Count != 1 || (!legacy_exact && !supported_by_batch))
						fmt::throw_exception("D3D12 framebuffer writeback would stale a retained dirty attachment");
					requires_exact_publication |= !legacy_exact;
					// Publish only this owner's own bits/clip, not any
					// stale channels the previous owner will change.
					canonical.emplace_back(key, record.address);
					include(key, record.address);
					changed.emplace_back(key, pending);
				}
				reload.push_back(key);
			}
		}
	}
	// If an exact producer feeds a replacement integer DSV, preserve
	// its words across the rebind by requiring native restore of the
	// entire new subresource. Do not attempt a partial DSV texture copy.
	bool require_exact_integer_zeta = false;
	const bool integer_zeta = layout.depth_format == rsx::surface_depth_format2::z16_uint ||
		layout.depth_format == rsx::surface_depth_format2::z24s8_uint;
	if (layout.zeta_address && integer_zeta && samples == 1 && m_resolution_policy.scale_percent == 100)
	{
		const d3d12::guest_draw_rows zeta_grid{requested_runs[count - 1], layout.zeta_address, 0};
		const auto native = CD3DX12_RESOURCE_DESC::Tex2D(get_depth_stencil_typeless_surface_format(layout.depth_format),
			layout.width, layout.height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
		require_exact_integer_zeta = std::any_of(changed.begin(), changed.end(), [&](const auto& source)
		{
			const auto& producer = m_watched_surfaces.at(source.first);
			return can_publish_exact_single_sample(producer, source.second) &&
				source.second.conflicts(zeta_grid, d3d12::guest_lane_authority(1, 1));
		}) && d3d12::plan_raw_zeta_restore(m_device.Get(), native).bytes != 0;
	}
	// Inheritance can keep data GPU-side, so it must not participate
	// in a batch that publishes every dirty owner to RAM immediately.
	std::vector<std::pair<u64, u32>> dirty_publication;
	if (!inheritance_key && batch.empty())
		for (const auto& entry : publication)
		{
			const auto& record = m_watched_surfaces.at(entry.first);
			if (record.needs_writeback() || record.shared_writeback_pending)
				dirty_publication.push_back(entry);
		}
	if (can_stage_exact_surface_batch(dirty_publication))
	{
		// The closure already identified all retained views that would
		// become stale. Also check the soon-to-be-retired slot-local
		// mirrors before changing RAM or withdrawing any binding.
		for (const auto& [key, record] : m_watched_surfaces)
			if (is_current_mirror(record) && (record.needs_writeback() || record.shared_writeback_pending))
				fmt::throw_exception("D3D12 framebuffer writeback cannot retire an unresolved slot-local view");
		auto stale_on_commit = reload;
		for (const auto& [key, address] : retire)
			stale_on_commit.push_back(key);
		require_exact_surface_batch(dirty_publication, stale_on_commit, "framebuffer rebind");
	}
	else
	{
		// A view admitted only by the exact batch may not leak into
		// sequential publication if a later owner is not exact.
		if (requires_exact_publication)
			fmt::throw_exception("D3D12 framebuffer rebind requires an exact batch for retained dirty attachments");
		preflight_surface_retirement(publication);
	}
	for (const auto& [key, address] : retire)
		synchronize_surface_memory(address, 1, true, key);
	// A rejected preflight must not hide even a clean slot-local view.
	retire_transient_color_views(surface_cache());
	for (const auto& [key, address] : canonical)
		if (m_watched_surfaces.contains(key))
			synchronize_surface_memory(address, 1, false, key);
	retire_stale_shared_views(reload);

	auto primary_addresses = layout.color_addresses;
	std::array<rsx::render_targets::surface_storage_type, 4> transient_views{};
	for (u8 slot = 0; slot < transient_views.size(); ++slot)
		if (mirrored_color_slots & (1u << slot))
		{
			transient_views[slot] = rsx::render_target_traits::create_new_surface(
				layout.color_addresses[slot], layout.color_format, layout.width, layout.height,
				layout.actual_color_pitch[slot], layout.aa_mode, m_device.Get(), clear_color, 1.f, 0);
			primary_addresses[slot] = 0;
		}
    copycmdlist=get_current_resource_storage().command_list.Get();
	std::vector<u64> preserved;
	for (const auto& [key, record] : m_watched_surfaces) preserved.push_back(key);
	m_targets_dirty = false;
	m_ctx->graphics_state.clear(rsx::pipeline_state::rtt_config_dirty);
	m_active_sample_pattern = requested_sample_pattern;
	d3d12::set_sample_positions(m_device.Get(), copycmdlist, m_active_sample_pattern);

	surface_cache().prepare_render_target(get_current_resource_storage(),
		layout.color_format, layout.depth_format,
		layout.width, layout.height,
		layout.target, layout.aa_mode,
		primary_addresses, layout.zeta_address,
		layout.actual_color_pitch, layout.actual_zeta_pitch,
		m_ctx, m_resolution_policy, m_device.Get(), clear_color, 1.f, 0);
	surface_cache().m_transient_color_views = std::move(transient_views);
	for (u8 slot = 0; slot < 4; ++slot)
		if (auto* image = surface_cache().m_transient_color_views[slot].Get())
			surface_cache().m_bound_render_targets[slot] = {layout.color_addresses[slot], image};
	// Commit the exact layout used for the new resources before coherence,
	// watch/readback and layout notification consume the cached member.
	m_framebuffer_layout = layout;
	surface_cache().m_null_color_aliases = null_color_aliases;
	surface_cache().m_shared_draw_color_count = shared_draw_color_count;
	surface_cache().m_shared_draw_blend_mask = shared_draw_blend_mask;
	surface_cache().m_shared_color_blocked_by_tests = shared_color_blocked_by_tests;
	surface_cache().m_shared_draw_guest_slots = shared_draw_guest_slots;
	surface_cache().m_byte_disjoint_color_writes = disjoint_color_writes;
	surface_cache().m_equal_overlap_color_writes = equal_color_writes;
	surface_cache().m_equal_overlap_zeta_writes = equal_zeta_writes;
	surface_cache().m_byte_disjoint_zeta = disjoint_zeta;
	surface_cache().m_shared_stencil_read_mask = shared_stencil_read_mask;
	surface_cache().m_shared_stencil_op_read_mask = shared_stencil_op_read_mask;
	surface_cache().m_shared_stencil_compare_reads = shared_stencil_compare_reads;
	surface_cache().m_shared_depth_compare_reads = shared_depth_compare_reads;
	surface_cache().m_byte_disjoint_zeta_writes = disjoint_zeta_writes;
	surface_cache().m_shared_guest_clear = shared_guest_clear;
	m_targets_bound = true;
	if (inheritance_key)
	{
		const auto [address, image] = surface_cache().m_bound_render_targets[target_slots.front()];
		auto& previous = m_watched_surfaces.at(inheritance_key);
		auto destination = surface_cache().descriptor_for(address, image, false);
		auto& storage = get_current_resource_storage();
		storage.pending_gpu_work = true; // the binding recorded barriers before either branch below
		const bool ready = destination && (inherited_runs.count
			? d3d12::common_surface_traits::accepts_color_run_plan(*previous.common, *destination, inherited_runs)
			: d3d12::common_surface_traits::accepts_color_inheritance(*previous.common, *destination, inherited_overlap));
		if (ready)
		{
			const u64 new_key = (1ull << 63) | reinterpret_cast<u64>(image);
			// Protect all new pages before loading the extension, and retain
			// the old protection until the new image and pending writeback
			// are recorded. CPU requests are serviced on the serialized RSX path.
			m_guest_pages.set(new_key, address, destination->guest_pitched_bytes(),
				d3d12::guest_protection::inaccessible, true);
			try
			{
				d3d12::common_surface_traits::color_region_copy_plan copy{};
				if (!inherited_runs.count)
					copy = d3d12::common_surface_traits::prepare_color_region_copy(m_device.Get(), *previous.common, *destination,
						d3d12::common_surface_traits::inherited_color_region(*previous.common, *destination, inherited_overlap));
				const auto bridge = d3d12::common_surface_traits::reserve_color_copy_bridge(m_device.Get(), copy.bridge_bytes);
				if (!inherited_runs.count && !inherited_overlap.covers_source(
						previous.common->get_surface_width(), previous.common->get_surface_height()))
				{
					// The overlap stays GPU-owned. Publish the complementary
					// source runs before withdrawing the old watch. A full
					// packed readback is still needed on this path.
					const auto bytes = d3d12::common_surface_traits::pack_bound_guest_grid(storage, m_device.Get(),
						m_command_queue.Get(), m_readback_resources, previous.resource.Get(),
						D3D12_RESOURCE_STATE_GENERIC_READ, previous.pattern, &m_sample_pipeline_cache,
						previous.color, previous.depth, false);
					ensure(bytes.size() == u64(previous.common->get_native_pitch()) * previous.common->guest_rows());
					const auto committed = d3d12::commit_guest_color_grid(previous.address, bytes, previous.pitch,
						previous.common->guest_rows(), previous.color, previous.resource.Get(),
						previous.pending_color, inherited_overlap.source);
					d3d12::runtime::surface_readback_bytes += bytes.size();
					rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_surface_writeback_bytes, committed);
					invalidate_context_textures(previous.address, ::narrow<u32>(previous.common->guest_pitched_bytes()));
				}
				if (inherited_runs.count)
					d3d12::common_surface_traits::inherit_color_runs(get_current_resource_storage(), m_device.Get(),
						*previous.common, *destination, &m_sample_pipeline_cache, inherited_runs);
				else
					d3d12::common_surface_traits::inherit_color_overlap(get_current_resource_storage(), m_device.Get(),
						*previous.common, *destination, &m_sample_pipeline_cache, inherited_overlap, copy, bridge.Get());
			}
			catch (...)
			{
				m_guest_pages.remove(new_key);
				m_targets_bound = false;
				m_targets_dirty = true;
				m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
					rsx::pipeline_state::fragment_program_state_dirty | rsx::pipeline_state::vertex_program_state_dirty;
				throw;
			}
			invalidate_context_textures(address, ::narrow<u32>(destination->guest_pitched_bytes()));
			preserved.push_back(new_key); // don't overwrite the inherited pixels with the generic restore
		}
		else
		{
			// The previous watch stays authoritative until its exact grid
			// is copied to guest RAM. The new bound resource has not been written.
			synchronize_surface_memory(previous.address, 1, false, inheritance_key);
		}
		m_feedback_snapshots.invalidate(previous.resource.Get());
		m_depth_aliases.invalidate(previous.resource.Get());
		m_half_aliases.invalidate(previous.resource.Get());
		m_volume_aliases.invalidate(previous.resource.Get());
		// An offset source may still have an exact cache entry; same-base
		// replacement has already removed it. Never retire the new image.
		surface_cache().invalidate_attachment(previous.address, previous.resource.Get(), false);
		remove_watched_surface(inheritance_key);
	}
	if (!batch.empty())
	{
		const auto [address, image] = surface_cache().m_bound_render_targets[target_slots.front()];
		auto destination = surface_cache().descriptor_for(address, image, false);
		auto& storage = get_current_resource_storage();
		storage.pending_gpu_work = true;
		const bool ready = destination && std::all_of(batch.begin(), batch.end(), [&](const auto& source)
		{
			auto& previous = m_watched_surfaces.at(source.key);
			return source.runs.count
				? d3d12::common_surface_traits::accepts_color_run_plan(*previous.common, *destination,
					source.runs, source.complement_grid.valid())
				: d3d12::common_surface_traits::accepts_color_inheritance(*previous.common, *destination, source.overlap);
		});
		if (ready)
		{
			std::array<d3d12::guest_color_overlay,
				max_inherited_sources * d3d12::exact_color_run_plan::max_regions> overlays{};
			usz exclusions = 0;
			for (const auto& source : batch)
				for (const auto& region : source.regions())
					overlays[exclusions++] = region.destination;
			const auto guest_exclusions = std::span(overlays).first(exclusions);
			// The RAM restore walks exclusions left to right on each
			// row. Does not affect GPU order: these copies are disjoint.
			std::sort(guest_exclusions.begin(), guest_exclusions.end(),
				[](auto first, auto second) { return first.x < second.x; });
			const u64 new_key = (1ull << 63) | reinterpret_cast<u64>(image);
			try
			{
				m_guest_pages.set(new_key, address, destination->guest_pitched_bytes(),
					d3d12::guest_protection::inaccessible, true);
				std::array<d3d12::common_surface_traits::color_region_copy_plan,
					max_inherited_sources * d3d12::exact_color_run_plan::max_regions> copies{};
				usz copy_count = 0;
				u64 bridge_bytes = 0;
				for (const auto& source : batch)
				{
					auto& previous = *m_watched_surfaces.at(source.key).common;
					for (const auto& overlap : source.regions())
					{
						const auto region = d3d12::common_surface_traits::inherited_color_region(previous, *destination, overlap);
						auto& copy = copies[copy_count++];
						copy = d3d12::common_surface_traits::prepare_color_region_copy(m_device.Get(), previous, *destination, region);
						bridge_bytes = std::max(bridge_bytes, copy.bridge_bytes);
					}
				}
				const auto bridge = d3d12::common_surface_traits::reserve_color_copy_bridge(m_device.Get(), bridge_bytes);
				std::array<std::vector<std::byte>, max_inherited_sources> staged{};
				std::array<std::array<d3d12::guest_color_overlay, d3d12::exact_color_run_plan::max_regions>,
					max_inherited_sources> exclusions_by_source{};
				std::array<std::span<d3d12::guest_color_overlay>, max_inherited_sources> source_exclusions{};
				for (usz i = 0; i < batch.size(); ++i)
				{
					const auto& source = batch[i];
					if (!source.complement_grid.valid())
						continue;
					const auto& previous = m_watched_surfaces.at(source.key);
					const auto regions = source.regions();
					auto& exclusions = source_exclusions[i];
					exclusions = std::span(exclusions_by_source[i]).first(regions.size());
					std::transform(regions.begin(), regions.end(), exclusions.begin(),
						[](const auto& region) { return region.source; });
					std::sort(exclusions.begin(), exclusions.end(),
						[](auto first, auto second) { return first.x < second.x; });
					ensure(d3d12::valid_guest_color_exclusions(source.complement_grid,
						rsx::get_format_block_size_in_bytes(previous.color), exclusions));
					staged[i] = d3d12::common_surface_traits::pack_bound_guest_grid(storage, m_device.Get(),
						m_command_queue.Get(), m_readback_resources, previous.resource.Get(),
						D3D12_RESOURCE_STATE_GENERIC_READ, previous.pattern, &m_sample_pipeline_cache,
						previous.color, previous.depth, false);
					ensure(staged[i].size() == source.complement_grid.packed_bytes());
				}
				// Check all writable grids after staging and keep the old
				// watches until the replacement is recorded. The complement
				// lies outside the new grid; no padding is published.
				for (const auto& source : batch)
					if (source.complement_grid.valid())
						ensure(vm::check_addr(m_watched_surfaces.at(source.key).address, vm::page_writable,
							::narrow<u32>(source.complement_grid.occupied_bytes())));
				for (usz i = 0; i < batch.size(); ++i)
				{
					if (staged[i].empty())
						continue;
					const auto& source = batch[i];
					const auto& previous = m_watched_surfaces.at(source.key);
					auto* guest = vm::get_super_ptr<std::byte>(previous.address);
					u64 copied = 0;
					d3d12::for_each_guest_gap(source.complement_grid,
						rsx::get_format_block_size_in_bytes(previous.color), source_exclusions[i],
						[&](u64 pitched, u64 packed, u64 count)
						{
							std::memcpy(guest + pitched, staged[i].data() + packed, count);
							copied += count;
						});
					d3d12::runtime::surface_readback_bytes += staged[i].size();
					rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_surface_writeback_bytes, copied);
					invalidate_context_textures(previous.address, ::narrow<u32>(source.complement_grid.occupied_bytes()));
				}
				d3d12::common_surface_traits::record_bound_guest_load(storage, m_device.Get(), image, address,
					destination->get_rsx_pitch(), layout.color_format, layout.depth_format, false,
					&m_sample_pipeline_cache, {}, guest_exclusions);
				usz copy_index = 0;
				for (const auto& source : batch)
				{
					auto& previous = *m_watched_surfaces.at(source.key).common;
					for (const auto& overlap : source.regions())
					{
						const auto region = d3d12::common_surface_traits::inherited_color_region(previous, *destination, overlap);
						d3d12::common_surface_traits::copy_color_region(storage, m_device.Get(), previous,
							*destination, region, copies[copy_index++], bridge.Get());
					}
				}
				destination->record_composed_gpu_content();
			}
			catch (...)
			{
				m_guest_pages.remove(new_key);
				m_targets_bound = false;
				m_targets_dirty = true;
				m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
					rsx::pipeline_state::fragment_program_state_dirty | rsx::pipeline_state::vertex_program_state_dirty;
				throw;
			}
			invalidate_context_textures(address, ::narrow<u32>(destination->guest_pitched_bytes()));
			preserved.push_back(new_key);
		}
		for (const auto& source : batch)
		{
			auto& previous = m_watched_surfaces.at(source.key);
			if (!ready)
				synchronize_surface_memory(previous.address, 1, false, source.key);
			m_feedback_snapshots.invalidate(previous.resource.Get());
			m_depth_aliases.invalidate(previous.resource.Get());
			m_half_aliases.invalidate(previous.resource.Get());
			m_volume_aliases.invalidate(previous.resource.Get());
			surface_cache().invalidate_attachment(previous.address, previous.resource.Get(), false);
			remove_watched_surface(source.key);
		}
	}
	try
	{
		watch_bound_surfaces(false);
		u64 exact_zeta_key = 0;
		if (require_exact_integer_zeta)
		{
			auto* image = surface_cache().m_bound_depth_stencil.second;
			ensure(image);
			exact_zeta_key = (1ull << 63) | reinterpret_cast<u64>(image);
		}
		restore_bound_surfaces(preserved, 0, d3d12::zeta_restore_planes::all, exact_zeta_key,
			m_ctx->fb.current_context != rsx::context_draw);
	}
	catch (...)
	{
		m_pending_clear_loads.clear();
		m_targets_bound = false;
		m_targets_dirty = true;
		m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
			rsx::pipeline_state::fragment_program_state_dirty | rsx::pipeline_state::vertex_program_state_dirty;
		{
			// Never let a failed restore make a new watch reusable.
			// Keep old validated and inherited views; drop only fresh
			// bindings, whether this was an alias group or a single DSV.
			for (const auto& [address, image] : surface_cache().m_bound_render_targets)
			{
				const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
				if (!image || std::find(preserved.begin(), preserved.end(), key) != preserved.end())
					continue;
				surface_cache().invalidate_attachment(address, image, false);
				remove_watched_surface(key);
			}
			const auto [address, image] = surface_cache().m_bound_depth_stencil;
			const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
			if (image && std::find(preserved.begin(), preserved.end(), key) == preserved.end())
			{
				surface_cache().invalidate_attachment(address, image, true);
				remove_watched_surface(key);
			}
		}
		throw;
	}
	// Retiring a candidate can also retire another view in the list.
	// Snapshot keys only and resolve each under the current ownership.
	std::vector<u64> stale_texture_views;
	for (const auto& [key, record] : m_watched_surfaces)
		if (record.owner == m_ctx && record.blit_view_stale)
			stale_texture_views.push_back(key);
	for (const auto key : stale_texture_views)
		reconcile_unbound_stale_blit_view(key);
	if (reconcile_sampled)
		for (const auto key : sampled_2d_reconciliation_candidates())
			reconcile_unbound_stale_blit_view(key, true);

    get_current_resource_storage().pending_gpu_work = true;

	// write descriptors
	DXGI_FORMAT dxgi_format = get_color_surface_format(m_ctx->register_state->surface_color());
	D3D12_RENDER_TARGET_VIEW_DESC rtt_view_desc = {};
	rtt_view_desc.ViewDimension = rsx::d3d12_sample_count(layout.aa_mode) > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
	rtt_view_desc.Format = dxgi_format;

	surface_cache().current_rtts_handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().render_targets_descriptors_heap->GetCPUDescriptorHandleForHeapStart())
		.Offset((INT)get_current_resource_storage().render_targets_descriptors_heap_index * m_descriptor_stride_rtv);
	size_t rtt_index = 0;
	for (u8 i : rsx::utility::get_rtt_indexes(m_ctx->register_state->surface_color_target()))
	{
		if (!surface_cache().has_native_color_slot(i))
			continue;
		m_device->CreateRenderTargetView(std::get<1>(surface_cache().m_bound_render_targets[i]), &rtt_view_desc,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(surface_cache().current_rtts_handle).Offset((INT)rtt_index * m_descriptor_stride_rtv));
		rtt_index++;
	}
	get_current_resource_storage().render_targets_descriptors_heap_index += rtt_index;
	surface_cache().m_bound_render_targets_config.second = ::narrow<u8>(rtt_index);

	if (std::get<1>(surface_cache().m_bound_depth_stencil) == nullptr)
		return true;
	surface_cache().current_ds_handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().depth_stencil_descriptor_heap->GetCPUDescriptorHandleForHeapStart())
		.Offset((INT)get_current_resource_storage().depth_stencil_descriptor_heap_index * m_descriptor_stride_dsv);
	get_current_resource_storage().depth_stencil_descriptor_heap_index += 1;
	D3D12_DEPTH_STENCIL_VIEW_DESC depth_stencil_view_desc = {};
	depth_stencil_view_desc.Format = get_depth_stencil_surface_format(m_ctx->register_state->surface_depth_fmt());
	depth_stencil_view_desc.ViewDimension = rsx::d3d12_sample_count(layout.aa_mode) > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
	m_device->CreateDepthStencilView(std::get<1>(surface_cache().m_bound_depth_stencil), &depth_stencil_view_desc, surface_cache().current_ds_handle);
	return true;
}

void D3D12GSRender::restore_bound_surfaces(std::span<const u64> preserved, u64 zeta_key,
	d3d12::zeta_restore_planes planes, u64 exact_integer_zeta_key, bool upcoming_clear)
{
	for (auto& [key, record] : m_watched_surfaces)
	{
		if (std::find(preserved.begin(), preserved.end(), key) != preserved.end()) continue;
        // Binding changes alone do not alter texels. Restoring a newly
        // allocated attachment does, so invalidate only that resource.
        m_feedback_snapshots.invalidate(record.resource.Get()); m_depth_aliases.invalidate(record.resource.Get());
        m_half_aliases.invalidate(record.resource.Get()); m_volume_aliases.invalidate(record.resource.Get());
		const auto& clear = m_ctx->draw_state.clear;
		const auto& clip = m_ctx->draw_state.scissor;
		const auto guest = d3d12::guest_size(record.resource.Get());
		const bool bound = record.is_depth ? surface_cache().m_bound_depth_stencil.second == record.resource.Get() :
			std::any_of(surface_cache().m_bound_render_targets.begin(),surface_cache().m_bound_render_targets.end(),
				[&](const auto& target){return target.second==record.resource.Get();});
		if(upcoming_clear && bound && record.owner==m_ctx && record.common && !record.tiled &&
			!record.shared_writeback_pending && !record.alias_stencil_reload_pending && !has_tiled_attachment() &&
			!surface_cache().m_shared_guest_clear && !surface_cache().m_shared_draw_color_count && !zeta_key &&
			m_resolution_policy.scale_percent==100 &&
			d3d12::clear_replaces_guest_load(record.resource->GetDesc(),guest.width,guest.height,
				{clip.x1,clip.y1,clip.x2,clip.y2},(clear.mask&0xf0) && clear.color_mask_full,
				(clear.mask&1)!=0,(clear.mask&2)?clear.stencil_write_mask:0))
		{
			// Only target setup for this already decoded clear may elide a
			// load. No publication/retirement is skipped. Metadata becomes
			// initialized only after clear_surface records the native clear.
			m_pending_clear_loads.push_back(key);
			continue;
		}
		// Synchronous alias readback can reset the command list. Establish
		// the DSV's pattern before its initializing clear and draws.
		if (record.is_depth && record.resource->GetDesc().SampleDesc.Count > 1)
			d3d12::set_sample_positions(m_device.Get(), get_current_resource_storage().command_list.Get(), record.pattern);
		const auto restored = d3d12::common_surface_traits::record_bound_guest_load(get_current_resource_storage(),
			m_device.Get(), record.resource.Get(), record.address, record.pitch, record.color, record.depth,
			record.is_depth, &m_sample_pipeline_cache, {}, {}, key == zeta_key ? planes : d3d12::zeta_restore_planes::all,
			key == exact_integer_zeta_key);
		record.blit_view_stale = false;
		if (d3d12::profile::enabled())
		{
			static thread_local std::ofstream stats = [] {
				std::ofstream out(std::string(std::getenv("RPCS3_XBOX_TEST_ROOT")) + "/renderer-restores.csv");
				out << "tick_ms,depth,draws,width,height,samples\n";
				return out;
			}();
			const auto desc = record.resource->GetDesc();
			stats << GetTickCount64() << ',' << record.is_depth << ',' << restored->draw_count << ',' << desc.Width << ',' << desc.Height << ',' << desc.SampleDesc.Count << '\n';
		}
		if (record.common)
		{
			record.common->note_full_depth_initialization(record.pattern);
			record.common->record_guest_visibility();
		}
	}
}

void D3D12GSRender::set_rtt_and_ds(ID3D12GraphicsCommandList *command_list)
{
	UINT num_rtt = surface_cache().m_bound_render_targets_config.second;
	D3D12_CPU_DESCRIPTOR_HANDLE* ds_handle = (std::get<1>(surface_cache().m_bound_depth_stencil) != nullptr) ? &surface_cache().current_ds_handle : nullptr;
	command_list->OMSetRenderTargets((UINT)num_rtt, &surface_cache().current_rtts_handle, true, ds_handle);
}

std::shared_ptr<d3d12::common_surface> rsx::render_target_traits::describe_attachment(surface_type image,
	context* owner, u32 address, surface_color_format format, u32 pitch, surface_antialiasing aa, const surface_scaling_config_t& scale)
{
	return d3d12::common_surface_traits::describe_existing(image, owner, address, format, pitch, aa, scale);
}

std::shared_ptr<d3d12::common_surface> rsx::render_target_traits::describe_attachment(surface_type image,
	context* owner, u32 address, surface_depth_format2 format, u32 pitch, surface_antialiasing aa, const surface_scaling_config_t& scale)
{
	return d3d12::common_surface_traits::describe_existing(image, owner, address, format, pitch, aa, scale);
}

void rsx::render_target_traits::transition_cached_attachment(command_list_type commands,
	surface_type image, d3d12::common_surface* common, bool depth, bool to_attachment)
{
	using d3d12::attachment_use;
	const auto attachment = depth ? attachment_use::depth_write : attachment_use::color_write;
	const auto expected = to_attachment ? attachment_use::sampling : attachment;
	const auto next = to_attachment ? attachment : attachment_use::sampling;
	if (common)
	{
		// A cached image and its watch share this same state tracker.
		// Temporary copy/readback operations must return to their entry state.
		ensure(common->image() == image && common->use() == expected);
		common->transition(commands, next);
	}
	else
		d3d12::transition_attachment(commands, image, expected, next);
}

namespace
{
	bool common_surface_store_enabled()
	{
		static const bool enabled = []
		{
			const auto* value = std::getenv("RSX_D3D12_SURFACE_STORE");
			return !(value && value[0] == '0' && !value[1]);
		}();
		return enabled;
	}

	template <typename Format>
	rsx::render_target_traits::created_common_owner create_common_attachment(
		std::shared_ptr<d3d12::exact_surface_store>& store, resource_storage& storage, rsx::context* context,
		u32 address, Format format, usz width, usz height, usz pitch, rsx::surface_antialiasing aa,
		const rsx::surface_scaling_config_t& scale, ID3D12Device* device, const std::array<float, 4>& clear,
		float clear_depth, u8 clear_stencil)
	{
		if (!common_surface_store_enabled() || !d3d12::common_surface::accepts_guest_geometry(address, format, width, height, pitch, aa))
			return {};
		if (!store)
			store = std::make_shared<d3d12::exact_surface_store>(context);
		auto descriptor = store->create(storage, address, format, width, height, pitch, aa, scale,
			device, clear, clear_depth, clear_stencil);
		return {descriptor->image(), std::move(descriptor)};
	}
}

rsx::render_target_traits::created_common_owner rsx::render_target_traits::create_common_owner(
	std::shared_ptr<d3d12::exact_surface_store>& store, resource_storage& storage, context* owner, u32 address,
	surface_color_format format, usz width, usz height, usz pitch, surface_antialiasing aa,
	const surface_scaling_config_t& scale, ID3D12Device* device, const std::array<float, 4>& clear, float z, u8 s)
{
	return create_common_attachment(store, storage, owner, address, format, width, height, pitch, aa, scale, device, clear, z, s);
}

rsx::render_target_traits::created_common_owner rsx::render_target_traits::create_common_owner(
	std::shared_ptr<d3d12::exact_surface_store>& store, resource_storage& storage, context* owner, u32 address,
	surface_depth_format2 format, usz width, usz height, usz pitch, surface_antialiasing aa,
	const surface_scaling_config_t& scale, ID3D12Device* device, const std::array<float, 4>& clear, float z, u8 s)
{
	return create_common_attachment(store, storage, owner, address, format, width, height, pitch, aa, scale, device, clear, z, s);
}

std::shared_ptr<d3d12::common_surface> rsx::render_target_traits::lookup_common_owner(
	const std::shared_ptr<d3d12::exact_surface_store>& store, u32 address, bool depth, surface_type expected)
{
	ensure(store && expected);
	const auto descriptor = store->lookup(address, depth);
	return descriptor && descriptor->image() == expected ? descriptor : nullptr;
}

bool rsx::render_target_traits::matches_common_owner(
	const std::shared_ptr<d3d12::exact_surface_store>& store, u32 address, surface_type expected,
	surface_color_format format, usz width, usz height, usz pitch, surface_antialiasing aa, const surface_scaling_config_t& scale)
{
	return store && store->matches(address, expected, format, width, height, pitch, aa, scale);
}

bool rsx::render_target_traits::matches_common_owner(
	const std::shared_ptr<d3d12::exact_surface_store>& store, u32 address, surface_type expected,
	surface_depth_format2 format, usz width, usz height, usz pitch, surface_antialiasing aa, const surface_scaling_config_t& scale)
{
	return store && store->matches(address, expected, format, width, height, pitch, aa, scale);
}

bool rsx::render_target_traits::reserve_common_handoff(std::shared_ptr<d3d12::exact_surface_store>& destination,
	context* owner, const std::shared_ptr<d3d12::exact_surface_store>& source,
	u32 address, bool depth, surface_type expected)
{
	const auto descriptor = lookup_common_owner(source, address, depth, expected);
	if (!descriptor || !owner || destination == source)
		return false;
	if (!destination)
		destination = std::make_shared<d3d12::exact_surface_store>(owner);
	return destination->reserve_handoff(descriptor);
}

void rsx::render_target_traits::cancel_common_handoff(const std::shared_ptr<d3d12::exact_surface_store>& destination,
	u32 address, bool depth, surface_type expected)
{
	const auto descriptor = lookup_common_owner(destination, address, depth, expected);
	ensure(descriptor);
	destination->release_handoff(address, depth, descriptor.get());
}

void rsx::render_target_traits::publish_common_handoff(const std::shared_ptr<d3d12::exact_surface_store>& destination,
	const std::shared_ptr<d3d12::exact_surface_store>& source, u32 address, bool depth, surface_type expected)
{
	const auto descriptor = lookup_common_owner(destination, address, depth, expected);
	ensure(descriptor && source);
	destination->publish_handoff(*source, address, depth, descriptor.get());
}

void rsx::render_target_traits::withdraw_common_owner(
	const std::shared_ptr<d3d12::exact_surface_store>& store, u32 address, bool depth, d3d12::common_surface* image)
{
	ensure(store && image);
	store->detach(address, depth, image);
}

void rsx::render_targets::init(ID3D12Device *device)
{
	g_descriptor_stride_rtv = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
}


namespace
{
    d3d12::raw_zeta_restore_plan plan_native_d24_msaa_readback(ID3D12Device* device,
        const D3D12_RESOURCE_DESC& source, d3d12::guest_extent guest)
    {
        const auto samples = source.SampleDesc.Count;
        if (!d3d12::allow_shared_msaa() || source.Format != DXGI_FORMAT_R24G8_TYPELESS ||
            source.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            source.DepthOrArraySize != 1 || source.MipLevels != 1 ||
            !(source.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
            (source.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
            (samples != 2 && samples != 4) || !guest.width || !guest.height ||
            source.Width != guest.width || source.Height != guest.height ||
            source.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION / 2 ||
            source.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION / (samples / 2))
            return {};

        namespace formats = d3d12::format_contract;
        const auto srv = formats::query(device, DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
        const auto dsv = formats::query(device, DXGI_FORMAT_D24_UNORM_S8_UINT);
        if (!formats::native_view(srv, source.Dimension, formats::view_role::multisample_shader_load) ||
            !formats::native_view(dsv, source.Dimension, formats::view_role::depth_stencil) ||
            formats::subresource_count(device, source) != 2)
            return {};

        auto expanded = source;
        expanded.Width *= 2;
        expanded.Height *= samples / 2;
        expanded.SampleDesc = {1, 0};
        expanded.Alignment = 0;
        expanded.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        const auto plan = d3d12::plan_raw_zeta_restore(device, expanded);
        constexpr u64 native_budget = 128ull * 1024 * 1024;
        return plan.depth_bytes && plan.bytes <= native_budget && plan.depth_word == 4 && plan.plane_count == 2
            ? plan : d3d12::raw_zeta_restore_plan{};
    }

    d3d12::readback_request record_surface_download(ID3D12Resource* surface, ID3D12Device* device,
        ID3D12CommandQueue* queue, resource_storage& storage, D3D12_RESOURCE_STATES state, UINT plane, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache = nullptr, ID3D12Resource* staging = nullptr, bool raw = false, bool preserve_d32_bits = false, bool native_d24 = false, d3d12::transfer_codec codec = d3d12::transfer_codec::copy, UINT64 staging_offset=0)
    {
        const auto desc=surface->GetDesc();const auto guest=d3d12::guest_size(surface);
        const UINT sx=desc.SampleDesc.Count>1?2:1,sy=desc.SampleDesc.Count>1?desc.SampleDesc.Count/2:1;
        const d3d12::transfer_transform transform{raw?UINT(desc.Width)*sx:guest.width*sx,
            raw?desc.Height*sy:guest.height*sy,desc.SampleDesc.Count,codec};
        // Diagnostic raw/cubemap dumps retain their native (possibly compressed) footprint.
        const auto* processing=(codec!=d3d12::transfer_codec::copy||(!raw&&desc.DepthOrArraySize==1))?&transform:nullptr;

        if (surface->GetDesc().SampleDesc.Count > 1)
        {
            const bool depth = (surface->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
            auto samples = d3d12::expand_samples(device, storage.command_list.Get(), surface, state, depth, plane, cache, pattern, preserve_d32_bits, native_d24, true);
            const auto output_state = native_d24 ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_GENERIC_READ;
            auto result = d3d12::record_download_plane(device, storage.command_list.Get(), samples->image.Get(), output_state, 0,staging,nullptr,processing,staging_offset);
            result.temporary=samples;
            result.on_completed=[samples]{samples->readback_retired=true;};
            return result;
        }
        auto result = d3d12::record_download_plane(device, storage.command_list.Get(), surface, state, plane,staging,nullptr,processing,staging_offset);
        return result;
    }

    d3d12::readback_plane download(ID3D12Resource* surface, ID3D12Device* device,
        ID3D12CommandQueue* queue, resource_storage& storage, D3D12_RESOURCE_STATES state, UINT plane,
        d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache=nullptr,
        ID3D12Resource* staging=nullptr,bool raw=false,bool preserve_d32_bits=false,bool native_d24=false,
        d3d12::transfer_codec codec=d3d12::transfer_codec::copy)
    {
        d3d12::profile::scope download_profiling(d3d12::profile::surface_download);
        auto request=record_surface_download(surface,device,queue,storage,state,plane,pattern,cache,staging,raw,preserve_d32_bits,native_d24,codec);
        d3d12::complete_download_planes(device,queue,storage.command_list.Get(),std::span<d3d12::readback_request>(&request,1),
            [&](auto* commands){ensure(commands==storage.command_list.Get());storage.execute(queue);});
        storage.set_new_command_list(true);
        return d3d12::collect_download_plane(request);
    }

}

void d3d12::record_surface_readback(surface_readback_batch& batch, const surface_readback_spec& spec,
    ID3D12Device* device, ID3D12CommandQueue* queue, resource_storage& storage,
    ID3D12Resource* staging, sample_pipeline_cache* cache)
{
    using C = transfer_codec;
    const auto desc = spec.image->GetDesc();
    const auto guest = guest_size(spec.image);
    const auto samples = desc.SampleDesc.Count;
    const size_t first = batch.planes.size();
    const auto keep = [&](readback_request request)
    {
        if (request.staging.Get() == staging)
            batch.next_offset = (request.staging_offset + request.staging_size + 511) & ~UINT64{511};
        batch.planes.push_back(std::move(request));
    };
    const auto record = [&](UINT plane, C codec, bool raw = false, bool native_d24 = false)
    {
        keep(record_surface_download(spec.image, device, queue, storage, spec.state, plane,
            spec.pattern, cache, staging, raw, spec.preserve_d32 && plane == 0, native_d24, codec, batch.next_offset));
    };
    if (spec.rectangle)
    {
        ensure(!spec.is_depth && samples == 1 && desc.Width == guest.width && desc.Height == guest.height &&
            desc.Format == get_color_surface_format(spec.color));
        const auto& box = *spec.rectangle;
        const auto word = guest_color_component_bytes(spec.color);
        const transfer_transform transform{box.right-box.left, box.bottom-box.top, 1,
            word == 4 ? C::swap32 : word == 2 ? C::swap16 : C::copy};
        keep(record_download_plane(device, storage.command_list.Get(), spec.image, spec.state, 0,
            staging, &box, &transform, batch.next_offset));
    }
    else if (!spec.is_depth)
    {
        const auto word = guest_color_component_bytes(spec.color);
        record(0, word == 4 ? C::swap32 : word == 2 ? C::swap16 : C::copy);
    }
    else if (spec.stencil_only)
    {
        ensure(rsx::is_depth_stencil_format(spec.depth));
        record(1, samples > 1 ? C::copy : desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? C::stencil8 : C::stencil4);
    }
    else
    {
        ensure(!spec.preserve_d32 || (spec.depth == rsx::surface_depth_format2::z24s8_float &&
            desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS && (samples == 2 || samples == 4) &&
            desc.Width == guest.width && desc.Height == guest.height));
        const auto native = spec.depth == rsx::surface_depth_format2::z24s8_uint
            ? plan_native_d24_msaa_readback(device, desc, guest) : raw_zeta_restore_plan{};
        const bool d24 = native.depth_bytes != 0;
        const auto codec = spec.depth == rsx::surface_depth_format2::z16_float ? C::e4m12 :
            spec.depth == rsx::surface_depth_format2::z16_uint ? (samples > 1 ? C::unorm16 : C::swap16) :
            spec.depth == rsx::surface_depth_format2::z24s8_float ? C::float24 :
            samples > 1 && !d24 ? C::unorm24 : C::raw24;
        record(0, codec, spec.preserve_d32 || d24, d24);
        if (spec.include_stencil && rsx::is_depth_stencil_format(spec.depth))
            record(1, samples > 1 ? C::copy : desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? C::stencil8 : C::stencil4);
    }
    const auto count = batch.planes.size() - first;
    batch.packets.push_back({first, count, count == 2});
}

void D3D12GSRender::dump_diagnostic_targets()
{
    const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT");
    if (!root || !*root) return;
    const std::string cube_request=std::string(root)+"/dump_cubes";
    auto& cubes=d3d12::diagnostic_cube_capture();
    if (!fs::is_file(cube_request))
    {
        cubes.active=false;cubes.images.clear();
    }
    else if (!cubes.active) cubes.active=true;
    else if (!cubes.images.empty())
    {
        const std::string cube_folder=std::string(root)+fmt::format("/cubes-%llu/",GetTickCount64());
        fs::create_path(cube_folder);
        fs::file metadata(cube_folder+"surfaces.csv",fs::rewrite);
        metadata.write(std::string("id,address,depth,bound,source_format,plane_format,width,height,row_bytes,samples,file,shader,unit,face,mapping\n"));
        u32 serial=0;
        for (const auto& image:cubes.images)
        {
            const auto desc=image.resource->GetDesc();
            for (u32 face=0;face<6;++face)
            {
                const auto plane=download(image.resource.Get(),m_device.Get(),m_command_queue.Get(),get_current_resource_storage(),D3D12_RESOURCE_STATE_GENERIC_READ,face*desc.MipLevels,m_active_sample_pattern);
                const auto file=fmt::format("surface-%u.bin",serial);
                fs::file output(cube_folder+file,fs::rewrite);output.write(plane.bytes.data(),plane.bytes.size());
                metadata.write(fmt::format("%u,0,0,0,%u,%u,%u,%u,%llu,1,%s,%u,%u,%u,%u\n",serial++,u32(desc.Format),u32(plane.format),plane.width,plane.height,u64(plane.row_bytes),file,image.shader,image.unit,face,image.mapping));
            }
        }
        fs::remove_file(cube_request);cubes.active=false;cubes.images.clear();
        rsx_log.notice("D3D12 diagnostic cubemaps: %u faces, %s",serial,cube_folder);
    }
    const std::string request=std::string(root)+"/dump_targets";
    if (!fs::is_file(request)) return;
    fs::remove_file(request);
    const std::string folder=std::string(root)+fmt::format("/targets-%llu/",GetTickCount64());
    fs::create_path(folder);
    fs::file manifest(folder+"surfaces.csv",fs::rewrite);
    manifest.write(std::string("id,address,depth,bound,source_format,plane_format,width,height,row_bytes,samples,file,guest_width,guest_height\n"));
    u32 index=0, skipped_stale=0;
    u64 bytes=0;
    for (const auto& [key,record]:m_watched_surfaces)
    {
        if (index>=128 || bytes>=256ull*1024*1024) break;
        if (record.blit_view_stale)
        {
            ++skipped_stale;
            continue; // An exact pending producer need not be a complete read image.
        }
        const auto desc=record.resource->GetDesc();
        bool bound=surface_cache().m_bound_depth_stencil.second==record.resource.Get();
        for (const auto& target:surface_cache().m_bound_render_targets) bound|=target.second==record.resource.Get();
        const auto state=bound?(record.is_depth?D3D12_RESOURCE_STATE_DEPTH_WRITE:D3D12_RESOURCE_STATE_RENDER_TARGET):D3D12_RESOURCE_STATE_GENERIC_READ;
        const auto plane=download(record.resource.Get(),m_device.Get(),m_command_queue.Get(),get_current_resource_storage(),state,0,m_active_sample_pattern,nullptr,nullptr,true);
        const std::string file=fmt::format("surface-%u.bin",index);
        fs::file output(folder+file,fs::rewrite);
        output.write(plane.bytes.data(),plane.bytes.size());
        manifest.write(fmt::format("%u,%u,%u,%u,%u,%u,%u,%u,%llu,%u,%s,%u,%u\n",index,record.address,
            record.is_depth,bound,u32(desc.Format),u32(plane.format),plane.width,plane.height,
            u64(plane.row_bytes),desc.SampleDesc.Count,file,d3d12::guest_size(record.resource.Get()).width,d3d12::guest_size(record.resource.Get()).height));
        bytes+=plane.bytes.size(); ++index;
    }
    rsx_log.notice("D3D12 diagnostic targets: %u surfaces, %u stale skipped, %llu bytes, %s",index,skipped_stale,bytes,folder);
}

std::vector<std::byte> rsx::download_color_surface(ID3D12Resource* surface, surface_color_format format,
    ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage, D3D12_RESOURCE_STATES state, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache)
{
    const auto bytes=d3d12::guest_color_component_bytes(format);
    const auto codec=bytes==4?d3d12::transfer_codec::swap32:bytes==2?d3d12::transfer_codec::swap16:d3d12::transfer_codec::copy;
    auto result = download(surface, device, queue, storage, state, 0, pattern, cache, readback.get_heap(),false,false,false,codec);
    return std::move(result.bytes);
}

std::vector<std::byte> rsx::download_blit_rectangle(ID3D12Resource* surface, surface_color_format format,
    ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage,
    D3D12_RESOURCE_STATES state, const D3D12_BOX& box)
{
    d3d12::profile::scope download_profiling(d3d12::profile::surface_download);
    const auto desc = surface->GetDesc();
    const auto extent = d3d12::guest_size(surface);
    ensure(desc.Width == extent.width && desc.Height == extent.height && desc.Format == get_color_surface_format(format));
    const auto component=d3d12::guest_color_component_bytes(format);
    const d3d12::transfer_transform transform{box.right-box.left,box.bottom-box.top,1,
        component==4?d3d12::transfer_codec::swap32:component==2?d3d12::transfer_codec::swap16:d3d12::transfer_codec::copy};
    auto result = d3d12::download_plane(device, queue, storage.command_list.Get(), surface, state, 0,
        [&](auto* commands){ensure(commands == storage.command_list.Get()); storage.execute(queue);}, readback.get_heap(), &box,&transform);
    storage.set_new_command_list(true);
    ensure(result.width == box.right - box.left && result.height == box.bottom - box.top &&
        result.row_bytes == usz(result.width) * rsx::get_format_block_size_in_bytes(format) &&
        result.bytes.size() == result.row_bytes * result.height);
    return std::move(result.bytes);
}

std::vector<std::byte> rsx::download_expanded_argb8_rectangle(ID3D12Resource* surface,
    ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage,
    D3D12_RESOURCE_STATES state, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache,
    const D3D12_BOX& box)
{
    d3d12::profile::scope download_profiling(d3d12::profile::surface_download);
    constexpr auto format = surface_color_format::a8r8g8b8;
    const auto desc = surface->GetDesc();
    const auto extent = d3d12::guest_size(surface);
    const auto count = desc.SampleDesc.Count;
    ensure(desc.Format == get_color_surface_format(format) && (count == 2 || count == 4) &&
        desc.Width == extent.width && desc.Height == extent.height &&
        box.left < box.right && box.top < box.bottom && box.front == 0 && box.back == 1 &&
        box.right <= u64(extent.width) * 2 && box.bottom <= u64(extent.height) * (count / 2));
    // Reuse the usual expansion, including its RSX sample order. This is
    // a crop of the single-sample scratch image, not an MSAA resolve.
    auto expanded = d3d12::expand_samples(device, storage.command_list.Get(), surface, state, false, 0, cache, pattern);
    const d3d12::transfer_transform transform{box.right-box.left,box.bottom-box.top,1,d3d12::transfer_codec::swap32};
    auto result = d3d12::download_plane(device, queue, storage.command_list.Get(), expanded->image.Get(),
        D3D12_RESOURCE_STATE_GENERIC_READ, 0,
        [&](auto* commands){ensure(commands == storage.command_list.Get()); storage.execute(queue);},
        readback.get_heap(), &box,&transform);
    storage.set_new_command_list(true);
    ensure(result.format == desc.Format && result.width == box.right - box.left &&
        result.height == box.bottom - box.top && result.row_bytes == usz(result.width) * 4 &&
        result.bytes.size() == result.row_bytes * result.height);
    return std::move(result.bytes);
}

std::vector<std::byte> rsx::download_stencil_surface(ID3D12Resource* surface, ID3D12Device* device,
    ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage, D3D12_RESOURCE_STATES state,
    d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache)
{
    const auto desc=surface->GetDesc();
    const auto codec=desc.SampleDesc.Count>1?d3d12::transfer_codec::copy:
        desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS?d3d12::transfer_codec::stencil8:d3d12::transfer_codec::stencil4;
    auto plane = download(surface, device, queue, storage, state, 1, pattern, cache, readback.get_heap(),false,false,false,codec);
    const auto extent = d3d12::guest_size(surface);
    const auto samples = surface->GetDesc().SampleDesc.Count;
    const auto sx = samples > 1 ? 2u : 1u;
    ensure((samples == 1 || samples == 2 || samples == 4) &&
        plane.width == extent.width * sx && plane.height == extent.height * (samples / sx));
    ensure(plane.bytes.size()==usz(plane.width)*plane.height);
    return std::move(plane.bytes);
}

namespace
{
    d3d12::readback_plane download_expanded_integer_zeta_rectangle(ID3D12Resource* surface,
        ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage,
        D3D12_RESOURCE_STATES state, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache,
        const D3D12_BOX& box, bool stencil)
    {
        d3d12::profile::scope download_profiling(d3d12::profile::surface_download);
        const auto desc = surface->GetDesc();
        const auto extent = d3d12::guest_size(surface);
        const auto count = desc.SampleDesc.Count;
        const auto input_format = stencil ? DXGI_FORMAT_R24G8_TYPELESS : DXGI_FORMAT_R16_TYPELESS;
        const auto output_format = stencil ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R32_FLOAT;
        const usz output_word = stencil ? 1 : sizeof(u16);
        ensure(desc.Format == input_format && (count == 2 || count == 4) &&
            desc.Width == extent.width && desc.Height == extent.height &&
            box.left < box.right && box.top < box.bottom && box.front == 0 && box.back == 1 &&
            box.right <= u64(extent.width) * 2 && box.bottom <= u64(extent.height) * (count / 2));
        auto expanded = d3d12::expand_samples(device, storage.command_list.Get(), surface, state, true, stencil ? 1 : 0, cache, pattern);
        ensure(expanded->image->GetDesc().Format == output_format);
        const d3d12::transfer_transform transform{box.right-box.left,box.bottom-box.top,1,
            stencil?d3d12::transfer_codec::copy:d3d12::transfer_codec::unorm16};
        auto result = d3d12::download_plane(device, queue, storage.command_list.Get(), expanded->image.Get(),
            D3D12_RESOURCE_STATE_GENERIC_READ, 0,
            [&](auto* commands){ensure(commands == storage.command_list.Get()); storage.execute(queue);},
            readback.get_heap(), &box,&transform);
        storage.set_new_command_list(true);
        ensure(result.format == output_format && result.width == box.right - box.left &&
            result.height == box.bottom - box.top && result.row_bytes == usz(result.width) * output_word &&
            result.bytes.size() == result.row_bytes * result.height);
        return result;
    }

}

std::vector<std::byte> rsx::download_expanded_stencil_rectangle(ID3D12Resource* surface,
    ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage,
    D3D12_RESOURCE_STATES state, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache,
    const D3D12_BOX& box)
{
    auto result = download_expanded_integer_zeta_rectangle(surface, device, queue, readback, storage, state, pattern, cache, box, true);
    return std::move(result.bytes);
}

std::vector<std::byte> rsx::download_expanded_d16_rectangle(ID3D12Resource* surface,
    ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage,
    D3D12_RESOURCE_STATES state, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache,
    const D3D12_BOX& box)
{
    auto result = download_expanded_integer_zeta_rectangle(surface, device, queue, readback, storage, state, pattern, cache, box, false);
    return std::move(result.bytes);
}

std::array<std::vector<std::byte>, 2> rsx::download_depth_surface(ID3D12Resource* surface, surface_depth_format2 format,
    ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage,
    D3D12_RESOURCE_STATES state, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache, bool include_stencil, bool preserve_d32_bits)
{
    d3d12::profile::scope download_profiling(d3d12::profile::surface_download);
    const auto desc = surface->GetDesc();
    const auto samples = desc.SampleDesc.Count;
    const auto guest = d3d12::guest_size(surface);
    ensure(!preserve_d32_bits ||
        (format == surface_depth_format2::z24s8_float && desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS &&
            (samples == 2 || samples == 4) && desc.Width == guest.width && desc.Height == guest.height));
    ensure(include_stencil || (rsx::is_depth_stencil_format(format) &&
        (samples == 1 || samples == 2 || samples == 4)));
    // Keep a D24 sample in the same native format through the
    // graphics pipeline when enabled. Do not use the R32_FLOAT
    // intermediate and CPU rounding as authority for exact batches.
    const auto d24_plan = format == surface_depth_format2::z24s8_uint
        ? plan_native_d24_msaa_readback(device, desc, guest) : d3d12::raw_zeta_restore_plan{};
    const bool native_d24 = d24_plan.depth_bytes != 0;
    using C=d3d12::transfer_codec;
    const auto codec=format==surface_depth_format2::z16_float?C::e4m12:
        format==surface_depth_format2::z16_uint?(samples>1?C::unorm16:C::swap16):
        format==surface_depth_format2::z24s8_float?C::float24:
        (samples>1&&!native_d24?C::unorm24:C::raw24);
    std::array<d3d12::readback_request,2> requests;
    const bool stencil=include_stencil && rsx::is_depth_stencil_format(format);
    requests[0]=record_surface_download(surface,device,queue,storage,state,0,pattern,cache,readback.get_heap(),
        preserve_d32_bits||native_d24,preserve_d32_bits,native_d24,codec);
    if(stencil)
    {
        // Both copies are pending: use disjoint aligned regions of the
        // reusable heap. Oversized planes keep a standalone fallback.
        const auto stencil_codec=samples>1?C::copy:
            desc.Format==DXGI_FORMAT_R32G8X24_TYPELESS?C::stencil8:C::stencil4;
        const UINT64 offset=(requests[0].staging_size+D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT-1)&~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT-1);
        requests[1]=record_surface_download(surface,device,queue,storage,state,1,pattern,cache,readback.get_heap(),false,false,false,stencil_codec,offset);
    }
    d3d12::complete_download_planes(device,queue,storage.command_list.Get(),
        std::span<d3d12::readback_request>(requests.data(),stencil?2:1),
        [&](auto* commands){ensure(commands==storage.command_list.Get());storage.execute(queue);});
    storage.set_new_command_list(true);
    auto depth=d3d12::collect_download_plane(requests[0]);
    if (native_d24)
        ensure(depth.format == d24_plan.planes[0].Footprint.Format &&
            depth.width == d24_plan.width && depth.height == d24_plan.height &&
            depth.row_bytes == usz(depth.width) * d24_plan.depth_word);
    if (preserve_d32_bits)
        ensure(depth.format == DXGI_FORMAT_R32_UINT && depth.width == guest.width * 2 &&
            depth.height == guest.height * (samples / 2) && depth.row_bytes == usz(depth.width) * sizeof(u32));
    std::array<std::vector<std::byte>, 2> result;
    result[0]=std::move(depth.bytes);
    if(stencil)result[1]=std::move(d3d12::collect_download_plane(requests[1]).bytes);
    return result;
}

void D3D12GSRender::copy_render_target_to_dma_location()
{
	// A label must publish the exact watched guest layout, including
	// corrected pitch and the owner's sample pattern. Reuse ordinary
	// coherence rather than reinterpret the current register values.
	std::vector<std::pair<u64, u32>> publish;
	const auto collect = [&](u32 address, ID3D12Resource* image, bool depth)
	{
		if (!image)
			return;
		const u64 key = (1ull << 63) | reinterpret_cast<u64>(image);
		const auto watch = m_watched_surfaces.find(key);
		ensure(watch != m_watched_surfaces.end() && watch->second.address == address &&
			watch->second.resource.Get() == image && watch->second.owner == m_ctx && watch->second.is_depth == depth);
		if (watch->second.needs_writeback() || watch->second.shared_writeback_pending)
		{
			const std::pair<u64, u32> entry{key, address};
			if (std::find(publish.begin(), publish.end(), entry) == publish.end())
				publish.emplace_back(entry);
		}
	};
	if (g_cfg.video.write_color_buffers)
		for (const auto& [address, image] : surface_cache().m_bound_render_targets)
			collect(address, image, false);
	if (g_cfg.video.write_depth_buffer)
	{
		const auto [address, image] = surface_cache().m_bound_depth_stencil;
		collect(address, image, true);
	}

	if (publish.empty())
		return;
	constexpr auto scope = exact_batch_scope::label_msaa_stencil;
	const bool exact_batch = can_stage_exact_surface_batch(publish, scope);
	if (!exact_batch)
		preflight_surface_retirement(publish);

	// Whether a label uses the staged comparator or independent
	// writes, it must not invalidate a live bound alias. The
	// independent path already rejected all shared written bits,
	// so any overlap with another selected live view is unsafe.
	std::vector<u64> keys;
	std::vector<surface_writeback_plan> writes;
	keys.reserve(publish.size());
	writes.reserve(publish.size());
	for (const auto& entry : publish)
	{
		const auto& record = m_watched_surfaces.at(entry.first);
		if (record.blit_view_stale)
			fmt::throw_exception("D3D12 label cannot publish from a stale bound image");
		keys.push_back(entry.first);
		writes.push_back(describe_surface_writeback(record));
	}
	for (usz i = 0; i < keys.size(); ++i)
		for (usz j = 0; j < keys.size(); ++j)
			if (i != j && !preserves_bound_writeback_view(m_watched_surfaces.at(keys[i]), writes[i],
				m_watched_surfaces.at(keys[j]), writes[j]))
				fmt::throw_exception("D3D12 label would stale a selected bound image");
	auto stale = collect_stale_shared_views(keys, writes);
	if (!stale)
		fmt::throw_exception("D3D12 label would stale another live or dirty image");

	if (exact_batch)
		require_exact_surface_batch(publish, *stale, "label", scope);
	else
	{
		// Do not leave a clean unbound alias usable if a later
		// independent publication fails after an earlier commit.
		// Reclamation waits until all writes have succeeded.
		if (std::any_of(stale->begin(), stale->end(), [this](u64 key)
			{ return !m_watched_surfaces.at(key).owner; }))
			fmt::throw_exception("D3D12 label cannot invalidate a view without an owner");
		for (const auto key : *stale)
			note_blit_view_stale(key);
		for (const auto& [key, address] : publish)
			synchronize_surface_memory(address, 1, false, key);
	}
	retire_stale_shared_views(*stale);
}

#endif
