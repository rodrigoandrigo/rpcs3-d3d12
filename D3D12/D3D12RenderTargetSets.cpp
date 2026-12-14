#ifdef _MSC_VER
#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12RenderTargetSets.h"
#include "Emu/Memory/vm.h"
#include "Emu/System.h"
#include "Emu/RSX/Core/RSXRenderBackend.h"
#include "../rsx_methods.h"

#include <D3D12.h>
#include "D3D12GSRender.h"
#include "D3D12DepthPacking.h"
#include "D3D12CpuProfile.h"
#include "D3D12Formats.h"
#include "D3D12MaskedClear.h"
#include "D3D12Readback.h"
#include "D3D12ByteOrder.h"
#include "D3D12MSAA.h"
#include "D3D12SamplePositions.h"
#include "D3D12SurfaceRestore.h"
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

	UINT get_num_rtt(rsx::surface_target color_target)
	{
		switch (color_target)
		{
		case rsx::surface_target::none: return 0;
		case rsx::surface_target::surface_a:
		case rsx::surface_target::surface_b: return 1;
		case rsx::surface_target::surfaces_a_b: return 2;
		case rsx::surface_target::surfaces_a_b_c: return 3;
		case rsx::surface_target::surfaces_a_b_c_d: return 4;
		}
		fmt::throw_exception("Unknown color target");
	}

	std::vector<u8> get_rtt_indexes(rsx::surface_target color_target)
	{
		switch (color_target)
		{
		case rsx::surface_target::none: return{};
		case rsx::surface_target::surface_a: return{ 0 };
		case rsx::surface_target::surface_b: return{ 1 };
		case rsx::surface_target::surfaces_a_b: return{ 0, 1 };
		case rsx::surface_target::surfaces_a_b_c: return{ 0, 1, 2 };
		case rsx::surface_target::surfaces_a_b_c_d: return{ 0, 1, 2, 3 };
		}
		fmt::throw_exception("Unknown color target");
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

std::vector<u8> rsx::utility::get_d3d12_rtt_indexes(surface_target target)
{
	return ::get_rtt_indexes(target);
}

void D3D12GSRender::clear_surface(u32 arg)
{

	const auto& clear = m_ctx->draw_state.clear;
	arg = (clear.mask & 3u) | clear.color_mask;
	if ((arg & 0xf3) == 0) return;
    m_feedback_snapshots.invalidate_all(); m_depth_aliases.invalidate_all(); m_half_aliases.invalidate_all(); m_volume_aliases.invalidate_all();
	const auto& clip = m_ctx->draw_state.scissor;
	D3D12_RECT scissor{clip.x1, clip.y1, clip.x2, clip.y2};
	reclaim_batch_capacity();
    get_current_resource_storage().pending_gpu_work = true;

	std::chrono::time_point<steady_clock> start_duration = steady_clock::now();

	std::chrono::time_point<steady_clock> rtt_duration_start = steady_clock::now();
	prepare_render_targets(get_current_resource_storage().command_list.Get());
    if(auto* image=active_framebuffer())
    {const auto d=image->GetDesc();scissor=d3d12::scaled_rect(scissor,d3d12::guest_size(image),{UINT(d.Width),d.Height});}


	if (!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid)) return;
    if (m_object_motion_enabled && (arg & 0xf0))
        for (const auto& target : m_rtts.m_bound_render_targets)
            if (target.second && m_frame_motion_targets.contains(target.second))
                m_incomplete_motion_targets.insert(target.second);
	watch_bound_surfaces(true,true);

	std::chrono::time_point<steady_clock> rtt_duration_end = steady_clock::now();
	m_timers.prepare_rtt_duration += std::chrono::duration_cast<std::chrono::microseconds>(rtt_duration_end - rtt_duration_start).count();

	if ((arg & 0x3) && m_rtts.m_bound_depth_stencil.second)
	{
		get_current_resource_storage().depth_stencil_descriptor_heap_index++;

		if (arg & 0x1)
		{
			get_current_resource_storage().command_list->ClearDepthStencilView(m_rtts.current_ds_handle, D3D12_CLEAR_FLAG_DEPTH, clear.depth_value, 0,
				1, &scissor);
		}

		if ((arg & 0x2) && m_ctx->register_state->surface_depth_fmt() == rsx::surface_depth_format::z24s8)
		{
			if (clear.stencil_write_mask == 255)
				get_current_resource_storage().command_list->ClearDepthStencilView(m_rtts.current_ds_handle, D3D12_CLEAR_FLAG_STENCIL, 0.f, clear.stencil_value,1,&scissor);
			else if (clear.stencil_write_mask)
			{
				static unsigned trace=0;
				if (trace++<8) rsx_log.notice("D3D12 masked stencil clear: mask=0x%x value=0x%x",clear.stencil_write_mask,clear.stencil_value);
				if (!m_masked_clear_cache) m_masked_clear_cache=std::make_shared<d3d12::masked_clear_cache>();
				const auto desc=m_rtts.m_bound_depth_stencil.second->GetDesc();
				d3d12::record_masked_clear(*m_masked_clear_cache,m_device.Get(),get_current_resource_storage().command_list.Get(),
					m_rtts.current_ds_handle,get_depth_stencil_surface_format(m_ctx->register_state->surface_depth_fmt()),
					desc.SampleDesc.Count,static_cast<UINT>(desc.Width),desc.Height,scissor,0,{},clear.stencil_write_mask,clear.stencil_value);
			}
		}
	}

	if (arg & 0xF0)
	{
		CD3DX12_CPU_DESCRIPTOR_HANDLE handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(m_rtts.current_rtts_handle);
		size_t rtt_index = m_rtts.m_bound_render_targets_config.second;
		get_current_resource_storage().render_targets_descriptors_heap_index += rtt_index;
		std::array<float, 4> clear_color =
		{
			clear.color_r / 255.f,
			clear.color_g / 255.f,
			clear.color_b / 255.f,
			clear.color_a / 255.f,
		};
		unsigned i=0;
		for (const auto& target:m_rtts.m_bound_render_targets)
		{
			if (!target.second) continue;
			const auto view=CD3DX12_CPU_DESCRIPTOR_HANDLE(handle,static_cast<INT>(i++),m_descriptor_stride_rtv);
			if (clear.color_mask_full)
				get_current_resource_storage().command_list->ClearRenderTargetView(view,clear_color.data(),1,&scissor);
			else
			{
				static unsigned trace=0;
				if (trace++<8) rsx_log.notice("D3D12 masked color clear: mask=0x%x",clear.color_mask);
				if (!m_masked_clear_cache) m_masked_clear_cache=std::make_shared<d3d12::masked_clear_cache>();
				const auto desc=target.second->GetDesc();
				const UINT mask=(clear.color_mask & 0x10 ? D3D12_COLOR_WRITE_ENABLE_RED : 0) |
					(clear.color_mask & 0x20 ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
					(clear.color_mask & 0x40 ? D3D12_COLOR_WRITE_ENABLE_BLUE : 0) |
					(clear.color_mask & 0x80 ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0);
				d3d12::record_masked_clear(*m_masked_clear_cache,m_device.Get(),get_current_resource_storage().command_list.Get(),
					view,get_color_surface_format(m_ctx->register_state->surface_color()),desc.SampleDesc.Count,
					static_cast<UINT>(desc.Width),desc.Height,scissor,mask,clear_color);
			}
		}
	}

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

void D3D12GSRender::prepare_render_targets(ID3D12GraphicsCommandList *copycmdlist)
{
    const auto policy=d3d12::resolution_policy();
    if(policy!=m_resolution_policy)
    {
        // Commit GPU-owned contents with each resource's old guest geometry
        // before retiring it. Settings never reinterpret outstanding resources.
        std::vector<u32> addresses;
        for(const auto& [key,record]:m_watched_surfaces)addresses.push_back(record.address);
        for(auto address:addresses)synchronize_surface_memory(address,1,true);
        copycmdlist=get_current_resource_storage().command_list.Get();
        m_resolution_policy=policy;m_targets_dirty=true;
    }
	apply_surface_invalidations();
	// Exit early if there is no rtt changes
	if (!m_targets_dirty && !m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_dirty))
		return;
	m_targets_dirty = false;
	m_ctx->graphics_state.clear(rsx::pipeline_state::rtt_config_dirty);

	std::array<float, 4> clear_color =
	{
		m_ctx->register_state->clear_color_r() / 255.f,
		m_ctx->register_state->clear_color_g() / 255.f,
		m_ctx->register_state->clear_color_b() / 255.f,
		m_ctx->register_state->clear_color_a() / 255.f,
	};

	const auto layout = m_ctx->fb.layout;
	if (!m_ctx->graphics_state.test(rsx::pipeline_state::rtt_config_valid))
		return;
	if (layout.raster_type != rsx::surface_raster_type::linear)
		fmt::throw_exception("D3D12 surface coherence requires a linear guest raster layout");

	// A framebuffer switch is not a CPU write. Keep compatible GPU-owned
	// surfaces resident; only conflicting aliases must be committed to RAM.
	const UINT samples = rsx::d3d12_sample_count(layout.aa_mode);
	const u64 rows = u64(layout.height) * (samples > 1 ? samples / 2 : 1);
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
	std::vector<u32> retire;
	for (const auto& [key, record] : m_watched_surfaces)
	{
		const auto desc = record.resource->GetDesc();
		const u64 old_size = u64(record.pitch) * d3d12::guest_size(record.resource.Get()).height * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
		bool conflict = false, reused = false;
		const auto consider = [&](u32 address, u32 pitch, bool depth)
		{
			if (!address || u64(record.address) >= u64(address) + u64(pitch) * rows || u64(address) >= u64(record.address) + old_size) return;
			const bool compatible = address == record.address && record.is_depth == depth && record.pitch == pitch &&
				d3d12::guest_size(record.resource.Get()).width == layout.width && d3d12::guest_size(record.resource.Get()).height == layout.height && desc.SampleDesc.Count == samples &&
				(depth ? record.depth == layout.depth_format : record.color == layout.color_format);
			reused |= compatible;
			conflict |= !compatible;
		};
		for (auto slot : rsx::utility::get_d3d12_rtt_indexes(layout.target)) consider(layout.color_addresses[slot], layout.actual_color_pitch[slot], false);
		consider(layout.zeta_address, layout.actual_zeta_pitch, true);
		if (conflict || (trim && !reused)) retire.push_back(record.address);
	}
	for (u32 address : retire) synchronize_surface_memory(address, 1, true);
    copycmdlist=get_current_resource_storage().command_list.Get();
	std::vector<u64> preserved;
	for (const auto& [key, record] : m_watched_surfaces) preserved.push_back(key);
	m_targets_dirty = false;
	m_ctx->graphics_state.clear(rsx::pipeline_state::rtt_config_dirty);
	switch (layout.aa_mode)
	{
	case rsx::surface_antialiasing::center_1_sample: m_active_sample_pattern = d3d12::sample_pattern::center; break;
	case rsx::surface_antialiasing::diagonal_centered_2_samples: m_active_sample_pattern = d3d12::sample_pattern::diagonal; break;
	case rsx::surface_antialiasing::square_centered_4_samples: m_active_sample_pattern = d3d12::sample_pattern::square; break;
	case rsx::surface_antialiasing::square_rotated_4_samples: m_active_sample_pattern = d3d12::sample_pattern::rotated; break;
	}
	d3d12::set_sample_positions(m_device.Get(), copycmdlist, m_active_sample_pattern);

	m_rtts.prepare_render_target(copycmdlist,
		layout.color_format, layout.depth_format,
		layout.width, layout.height,
		layout.target, layout.aa_mode,
		layout.color_addresses, layout.zeta_address,
		layout.actual_color_pitch, layout.actual_zeta_pitch,
		m_device.Get(), clear_color, 1.f, 0);
	// Commit the exact layout used for the new resources before coherence,
	// watch/readback and layout notification consume the cached member.
	m_framebuffer_layout = layout;
	m_targets_bound = true;
	watch_bound_surfaces(false);
	restore_bound_surfaces(preserved);
    get_current_resource_storage().pending_gpu_work = true;

	// write descriptors
	DXGI_FORMAT dxgi_format = get_color_surface_format(m_ctx->register_state->surface_color());
	D3D12_RENDER_TARGET_VIEW_DESC rtt_view_desc = {};
	rtt_view_desc.ViewDimension = rsx::d3d12_sample_count(layout.aa_mode) > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
	rtt_view_desc.Format = dxgi_format;

	m_rtts.current_rtts_handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().render_targets_descriptors_heap->GetCPUDescriptorHandleForHeapStart())
		.Offset((INT)get_current_resource_storage().render_targets_descriptors_heap_index * m_descriptor_stride_rtv);
	size_t rtt_index = 0;
	for (u8 i : get_rtt_indexes(m_ctx->register_state->surface_color_target()))
	{
		if (std::get<1>(m_rtts.m_bound_render_targets[i]) == nullptr)
			continue;
		m_device->CreateRenderTargetView(std::get<1>(m_rtts.m_bound_render_targets[i]), &rtt_view_desc,
			CD3DX12_CPU_DESCRIPTOR_HANDLE(m_rtts.current_rtts_handle).Offset((INT)rtt_index * m_descriptor_stride_rtv));
		rtt_index++;
	}
	get_current_resource_storage().render_targets_descriptors_heap_index += rtt_index;

	if (std::get<1>(m_rtts.m_bound_depth_stencil) == nullptr)
		return;
	m_rtts.current_ds_handle = CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().depth_stencil_descriptor_heap->GetCPUDescriptorHandleForHeapStart())
		.Offset((INT)get_current_resource_storage().depth_stencil_descriptor_heap_index * m_descriptor_stride_dsv);
	get_current_resource_storage().depth_stencil_descriptor_heap_index += 1;
	D3D12_DEPTH_STENCIL_VIEW_DESC depth_stencil_view_desc = {};
	depth_stencil_view_desc.Format = get_depth_stencil_surface_format(m_ctx->register_state->surface_depth_fmt());
	depth_stencil_view_desc.ViewDimension = rsx::d3d12_sample_count(layout.aa_mode) > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
	m_device->CreateDepthStencilView(std::get<1>(m_rtts.m_bound_depth_stencil), &depth_stencil_view_desc, m_rtts.current_ds_handle);
}

void D3D12GSRender::restore_bound_surfaces(std::span<const u64> preserved)
{
	for (const auto& [key, record] : m_watched_surfaces)
	{
		if (std::find(preserved.begin(), preserved.end(), key) != preserved.end()) continue;
        // Binding changes alone do not alter texels. Restoring a newly
        // allocated attachment does, so invalidate only that resource.
        m_feedback_snapshots.invalidate(record.resource.Get()); m_depth_aliases.invalidate(record.resource.Get());
        m_half_aliases.invalidate(record.resource.Get()); m_volume_aliases.invalidate(record.resource.Get());
		const auto desc = record.resource->GetDesc();
		const u32 sx = desc.SampleDesc.Count > 1 ? 2 : 1;
		const u32 sy = desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1;
		const auto guest_size=d3d12::guest_size(record.resource.Get());
		const usz width = guest_size.width * sx, rows = guest_size.height * sy;
		const usz pixel_size = record.is_depth
			? (record.depth == rsx::surface_depth_format2::z16_uint || record.depth == rsx::surface_depth_format2::z16_float ? 2 : 4)
			: rsx::get_format_block_size_in_bytes(record.color);
		ensure(width * pixel_size <= record.pitch);
		std::vector<std::byte> guest(width * rows * pixel_size);
		const auto* source = vm::get_super_ptr<std::byte>(record.address);
		for (usz y = 0; y < rows; ++y)
			std::memcpy(guest.data() + y * width * pixel_size, source + y * record.pitch, width * pixel_size);
		std::vector<std::byte> pixels, stencil;
		if (!record.is_depth)
		{
			const usz component = record.color == rsx::surface_color_format::w16z16y16x16 ? 2
				: record.color == rsx::surface_color_format::w32z32y32x32 ? 4 : pixel_size;
			for (usz i = 0; i < guest.size(); i += component)
				std::reverse(guest.begin() + i, guest.begin() + i + component);
			pixels = std::move(guest);
		}
		else
		{
			pixels.resize(width * rows * 4);
			if (pixel_size == 4) stencil.resize(width * rows);
			for (usz i = 0; i < width * rows; ++i)
			{
				u32 value = (u32(std::to_integer<u8>(guest[i * pixel_size])) << 8) | std::to_integer<u8>(guest[i * pixel_size + 1]);
				float depth;
				if (pixel_size == 4)
				{
					value = (value << 8) | std::to_integer<u8>(guest[i * 4 + 2]);
					stencil[i] = guest[i * 4 + 3];
					if (record.depth == rsx::surface_depth_format2::z24s8_float)
					{ const u32 bits = value << 7; std::memcpy(&depth, &bits, 4); }
					else depth = float(double(value) / 16777215.);
				}
				else if (record.depth == rsx::surface_depth_format2::z16_float)
				{ const u32 bits = (value << 11) + (120u << 23); std::memcpy(&depth, &bits, 4); }
				else depth = float(value) / 65535.f;
				std::memcpy(pixels.data() + i * 4, &depth, 4);
			}
		}
        if(guest_size.width!=desc.Width||guest_size.height!=desc.Height)
        {
            pixels=d3d12::resize_guest_grid(pixels,guest_size.width,guest_size.height,UINT(desc.Width),desc.Height,record.is_depth?4:UINT(pixel_size),desc.SampleDesc.Count);
            if(!stencil.empty())stencil=d3d12::resize_guest_grid(stencil,guest_size.width,guest_size.height,UINT(desc.Width),desc.Height,1,desc.SampleDesc.Count);
        }
		auto restored = d3d12::restore_surface(m_device.Get(), get_current_resource_storage().command_list.Get(),
			record.resource.Get(), record.is_depth ? get_depth_stencil_surface_format(record.depth) : get_color_surface_format(record.color), pixels, stencil, &m_sample_pipeline_cache);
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
		get_current_resource_storage().temporary_passes.push_back(std::move(restored));
	}
}

void D3D12GSRender::set_rtt_and_ds(ID3D12GraphicsCommandList *command_list)
{
	UINT num_rtt = m_rtts.m_bound_render_targets_config.second;
	D3D12_CPU_DESCRIPTOR_HANDLE* ds_handle = (std::get<1>(m_rtts.m_bound_depth_stencil) != nullptr) ? &m_rtts.current_ds_handle : nullptr;
	command_list->OMSetRenderTargets((UINT)num_rtt, &m_rtts.current_rtts_handle, true, ds_handle);
}

void rsx::render_targets::init(ID3D12Device *device)
{
	g_descriptor_stride_rtv = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
}


namespace
{
    d3d12::readback_plane normalize(ID3D12Resource* image,d3d12::readback_plane plane)
    {
        const auto desc=image->GetDesc();const auto guest=d3d12::guest_size(image);
        if(guest.width==desc.Width&&guest.height==desc.Height)return plane;
        const UINT sx=desc.SampleDesc.Count>1?2:1,sy=desc.SampleDesc.Count>1?desc.SampleDesc.Count/2:1;
        const UINT bytes=UINT(plane.bytes.size()/(size_t(plane.width)*plane.height));
        plane.bytes=d3d12::resize_guest_grid(plane.bytes,UINT(desc.Width),desc.Height,guest.width,guest.height,bytes,desc.SampleDesc.Count);
        plane.width=guest.width*sx;plane.height=guest.height*sy;plane.row_bytes=size_t(plane.width)*bytes;
        return plane;
    }
    d3d12::readback_plane download(ID3D12Resource* surface, ID3D12Device* device,
        ID3D12CommandQueue* queue, resource_storage& storage, D3D12_RESOURCE_STATES state, UINT plane, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache = nullptr, ID3D12Resource* staging = nullptr, bool raw = false)
    {
        d3d12::profile::scope download_profiling(d3d12::profile::surface_download);
        if (surface->GetDesc().SampleDesc.Count > 1)
        {
            const bool depth = (surface->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
            auto samples = d3d12::expand_samples(device, storage.command_list.Get(), surface, state, depth, plane, cache, pattern);
            auto result = d3d12::download_plane(device, queue, storage.command_list.Get(), samples->image.Get(), D3D12_RESOURCE_STATE_GENERIC_READ, 0,[&](auto* commands){ensure(commands==storage.command_list.Get());storage.execute(queue);},staging);
            storage.set_new_command_list(true);
            return raw?std::move(result):normalize(surface,std::move(result));
        }
        auto result = d3d12::download_plane(device, queue, storage.command_list.Get(), surface, state, plane,[&](auto* commands){ensure(commands==storage.command_list.Get());storage.execute(queue);},staging);
        storage.set_new_command_list(true);
        return raw?std::move(result):normalize(surface,std::move(result));
    }
    void reverse_components(std::vector<std::byte>& bytes, usz size)
    {
        d3d12::reverse_components(bytes.data(), bytes.size(), size);
    }
    void write_pitched(u32 address, const std::vector<std::byte>& bytes, usz row_bytes, usz pitch, usz rows)
    {
        ensure(row_bytes && pitch >= row_bytes && bytes.size() == row_bytes * rows);
        ensure(rows && pitch <= UINT32_MAX / rows && address <= UINT32_MAX - pitch * rows);
        ensure(vm::check_addr(address, vm::page_writable, ::narrow<u32>(pitch * rows)));
        auto* destination = vm::get_super_ptr<std::byte>(address);
        for (usz row = 0; row < rows; ++row)
            std::memcpy(destination + row * pitch, bytes.data() + row * row_bytes, row_bytes);
    }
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
    u32 index=0;
    u64 bytes=0;
    for (const auto& [key,record]:m_watched_surfaces)
    {
        if (index>=128 || bytes>=256ull*1024*1024) break;
        const auto desc=record.resource->GetDesc();
        bool bound=m_rtts.m_bound_depth_stencil.second==record.resource.Get();
        for (const auto& target:m_rtts.m_bound_render_targets) bound|=target.second==record.resource.Get();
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
    rsx_log.notice("D3D12 diagnostic targets: %u surfaces, %llu bytes, %s",index,bytes,folder);
}

std::vector<std::byte> rsx::download_color_surface(ID3D12Resource* surface, surface_color_format format,
    ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage, D3D12_RESOURCE_STATES state, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache)
{
    auto result = download(surface, device, queue, storage, state, 0, pattern, cache, readback.get_heap());
    const auto pixel_size = rsx::get_format_block_size_in_bytes(format);
    const usz component_size = format == surface_color_format::w16z16y16x16 ? 2
        : format == surface_color_format::w32z32y32x32 ? 4 : pixel_size;
    reverse_components(result.bytes, component_size);
    return std::move(result.bytes);
}

std::array<std::vector<std::byte>, 2> rsx::download_depth_surface(ID3D12Resource* surface, surface_depth_format2 format,
    ID3D12Device* device, ID3D12CommandQueue* queue, d3d12_data_heap& readback, resource_storage& storage, D3D12_RESOURCE_STATES state, d3d12::sample_pattern pattern, d3d12::sample_pipeline_cache* cache)
{
    auto depth = download(surface, device, queue, storage, state, 0, pattern, cache, readback.get_heap());
    std::array<std::vector<std::byte>, 2> result;
    if (format == surface_depth_format2::z16_float)
    {
        ensure(depth.bytes.size() % 4 == 0);
        result[0].resize(depth.bytes.size() / 2);
        for (usz i = 0; i < depth.bytes.size() / 4; ++i)
        {
            u32 bits;
            std::memcpy(&bits, depth.bytes.data() + i * 4, 4);
            const auto value = d3d12::pack_depth_e4m12(bits);
            result[0][i * 2] = std::byte(value >> 8);
            result[0][i * 2 + 1] = std::byte(value & 255);
        }
        return result;
    }
    if (format == surface_depth_format2::z16_uint)
    {
        if (surface->GetDesc().SampleDesc.Count > 1)
        {
            result[0].resize(depth.bytes.size() / 2);
            for (usz i = 0; i < depth.bytes.size() / 4; ++i)
            {
                float sample;
                std::memcpy(&sample, depth.bytes.data() + i * 4, 4);
                const u16 value = static_cast<u16>(std::lround(std::clamp(sample, 0.f, 1.f) * 65535.f));
                result[0][i * 2] = std::byte(value >> 8);
                result[0][i * 2 + 1] = std::byte(value & 255);
            }
            return result;
        }
        result[0] = std::move(depth.bytes);
        reverse_components(result[0], 2);
        return result;
    }
    auto stencil = download(surface, device, queue, storage, state, 1, pattern, cache, readback.get_heap());
    const usz pixels = static_cast<usz>(depth.width) * depth.height;
    ensure(depth.bytes.size() == pixels * sizeof(u32));
    ensure(pixels && stencil.bytes.size() % pixels == 0);
    const usz stride = stencil.bytes.size() / pixels;
    ensure(stride == 1 || stride == 4 || stride == 8);
    d3d12::profile::scope packing_profiling(d3d12::profile::depth_pack);
    result[0].resize(pixels * 4);
    result[1].resize(pixels);
    const bool expanded_unorm = format == surface_depth_format2::z24s8_uint && surface->GetDesc().SampleDesc.Count > 1;
    if (expanded_unorm)
        d3d12::pack_unorm24_samples(depth.bytes.data(), result[0].data(), pixels);
    else
        d3d12::pack_raw24_samples(depth.bytes.data(), result[0].data(), pixels, format == surface_depth_format2::z24s8_float);
    d3d12::unpack_stencil_samples(stencil.bytes.data(), result[1].data(), pixels, stride);
    return result;
}

void D3D12GSRender::copy_render_target_to_dma_location()
{
    if (g_cfg.video.write_color_buffers)
    {
        auto colors = copy_render_targets_to_memory();
        for (usz i = 0; i < colors.size(); ++i)
        {
            auto [address, surface] = m_rtts.m_bound_render_targets[i];
            if (!surface || colors[i].empty()) continue;
            const auto desc = surface->GetDesc();
            const UINT rows = d3d12::guest_size(surface).height * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
            invalidate_address(address);
            write_pitched(address, colors[i], colors[i].size() / rows,
                m_ctx->register_state->surface_pitch(::narrow<u32>(i)), rows);
        }
    }
    if (g_cfg.video.write_depth_buffer && m_rtts.m_bound_depth_stencil.second)
    {
        auto data = copy_depth_stencil_buffer_to_memory();
        auto [address, surface] = m_rtts.m_bound_depth_stencil;
        const auto desc = surface->GetDesc();
        const UINT rows = d3d12::guest_size(surface).height * (desc.SampleDesc.Count > 1 ? desc.SampleDesc.Count / 2 : 1);
        if (!data[1].empty())
            for (usz i = 0; i < data[1].size(); ++i) data[0][i * 4 + 3] = data[1][i];
        invalidate_address(address);
        write_pitched(address, data[0], data[0].size() / rows,
            m_ctx->register_state->surface_z_pitch(), rows);
    }
}


std::array<std::vector<std::byte>, 4> D3D12GSRender::copy_render_targets_to_memory()
{
	int clip_w = m_ctx->register_state->surface_clip_width();
	int clip_h = m_ctx->register_state->surface_clip_height();
	return m_rtts.get_render_targets_data(m_ctx->register_state->surface_color(), clip_w, clip_h, m_device.Get(), m_command_queue.Get(), m_readback_resources, get_current_resource_storage(), D3D12_RESOURCE_STATE_RENDER_TARGET, m_active_sample_pattern, &m_sample_pipeline_cache);
}

std::array<std::vector<std::byte>, 2> D3D12GSRender::copy_depth_stencil_buffer_to_memory()
{
	int clip_w = m_ctx->register_state->surface_clip_width();
	int clip_h = m_ctx->register_state->surface_clip_height();
	return m_rtts.get_depth_stencil_data(m_ctx->register_state->surface_depth_fmt(), clip_w, clip_h, m_device.Get(), m_command_queue.Get(), m_readback_resources, get_current_resource_storage(), D3D12_RESOURCE_STATE_DEPTH_WRITE, m_active_sample_pattern, &m_sample_pipeline_cache);
}
#endif
