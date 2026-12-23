#ifdef _MSC_VER
#include "stdafx.h"
#include "D3D12CpuProfile.h"
#include "D3D12VertexRange.h"
#include "D3D12ResourceStates.h"
#include "stdafx_d3d12.h"

#include <variant>

#include "D3D12GSRender.h"
#include "Emu/RSX/Core/RSXFrameProfile.h"
#include "Emu/Memory/vm_locking.h"
#include "D3D12ShaderConstants.h"
#include "D3D12VertexConstants.h"
#include "d3dx12.h"
#include "../Common/BufferUtils.h"
#include "D3D12Formats.h"
#include "D3D12Primitives.h"
#include "../rsx_methods.h"



void D3D12GSRender::upload_and_bind_scale_offset_matrix(size_t descriptorIndex, u32 vertex_guest_snapshots)
{
	constexpr auto allocation_size = d3d12::shader_constants_allocation_size;
	size_t heap_offset = m_buffer_data.alloc<D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT>(allocation_size);

	// Scale offset buffer
	// Separate constant buffer
	void *mapped_buffer = m_buffer_data.map<void>(CD3DX12_RANGE(heap_offset, heap_offset + allocation_size));
	std::memset(mapped_buffer, 0, allocation_size);
	d3d12::shader_constants constants{};
	m_ctx->draw_processor.fill_scale_offset_data(constants.scale_offset, true);
	if (g_cfg.video.log_programs && m_ctx->register_state->depth_test_enabled())
	{
		static u32 trace=0;
		if (trace++<64) rsx_log.notice("D3D12 transform: vp=%u fp=%u ctrl_vp=0x%x ctrl_fp=0x%x scale_z=%f offset_z=%f clip=%f,%f depth_format=%u depth_func=%u cull=%u",
			m_current_vertex_shader->id,m_current_fragment_shader->id,m_ctx->program.vertex_program.ctrl,m_ctx->program.fragment_program.ctrl,
			m_ctx->register_state->viewport_scale_z(),m_ctx->register_state->viewport_offset_z(),m_ctx->register_state->clip_min(),m_ctx->register_state->clip_max(),
			u32(m_ctx->register_state->surface_depth_fmt()),u32(m_ctx->register_state->depth_func()),m_ctx->register_state->cull_face_enabled());
	}
	if (g_cfg.video.debug_output)
	{
		static u32 trace = 0;
		if (trace++ < 8) rsx_log.warning("D3D12 scale trace: %f,%f,%f,%f translation=%f,%f,%f",
			constants.scale_offset[0], constants.scale_offset[5], constants.scale_offset[10], constants.scale_offset[15],
			constants.scale_offset[3], constants.scale_offset[7], constants.scale_offset[11]);
	}
	u32 clip_configuration = 0;
	m_ctx->draw_processor.fill_user_clip_data(&clip_configuration);
	d3d12::expand_clip_configuration(constants, clip_configuration);
	constants.fog_param0 = m_ctx->register_state->fog_params_0();
	constants.fog_param1 = m_ctx->register_state->fog_params_1();
	constants.fog_mode = static_cast<u32>(m_ctx->register_state->fog_equation());
	constants.alpha_test = m_ctx->register_state->alpha_test_enabled() ? 1 : 0;
	constants.alpha_ref = m_ctx->register_state->alpha_ref();
	constants.alpha_func = static_cast<u32>(m_ctx->register_state->alpha_func());
	const bool top_origin = m_ctx->register_state->shader_window_origin() == rsx::window_origin::top;
    if(auto* image=active_framebuffer())
    {const auto d=image->GetDesc();const auto guest=d3d12::guest_size(image);
     constants.framebuffer_inverse_scale[0]=float(guest.width)/float(d.Width);
     constants.framebuffer_inverse_scale[1]=float(guest.height)/float(d.Height);}
	constants.wpos_scale = top_origin ? 1.f : -1.f;
	constants.wpos_bias = top_origin ? 0.f : static_cast<float>(m_ctx->register_state->shader_window_height());
	static_assert(sizeof(constants.textures) == sizeof(m_ctx->program.fragment_program.texture_params));
	static_assert(sizeof(d3d12::texture_constants) == sizeof(rsx::fragment_program_texture_config::TIU_slot));
	static_assert(offsetof(d3d12::texture_constants, control) == offsetof(rsx::fragment_program_texture_config::TIU_slot, control));
	std::memcpy(constants.textures, &m_ctx->program.fragment_program.texture_params, sizeof(constants.textures));
	std::memcpy(constants.input_attributes, vertex_state().layout.data(), sizeof(constants.input_attributes));
	constants.vertex_index_offset = vertex_state().index_offset;
    constants.vertex_base_index = vertex_state().range_base;
	for (u32 unit = 0; unit < 4; ++unit)
	{
		const auto& texture = m_ctx->register_state->vertex_textures[unit];
		const float logical[] = {float(texture.width()), float(texture.height()), float(std::max<u16>(1, texture.depth()))};
		float physical[] = {logical[0], logical[1], logical[2]};
		if (!(vertex_guest_snapshots & (1u << unit)) && texture.enabled() &&
			texture.get_extended_texture_dimension() == rsx::texture_dimension_extended::texture_dimension_2d)
		{
			const auto address = rsx::get_address(m_ctx, texture.offset(), texture.location());
			auto* target = surface_cache().get_texture_from_render_target_if_applicable(address);
			if (!target) target = surface_cache().get_texture_from_depth_stencil_if_applicable(address);
			if (target)
			{
				physical[0] = float(d3d12::guest_size(target).width);
				physical[1] = float(d3d12::guest_size(target).height);
				if (target->GetDesc().SampleDesc.Count > 1)
				{
					physical[0] *= 2;
					physical[1] *= target->GetDesc().SampleDesc.Count / 2;
				}
			}
		}
		const bool unnormalized = (texture.format() & CELL_GCM_TEXTURE_UN) != 0;
		for (u32 axis = 0; axis < 3; ++axis)
			constants.vertex_texture_scale[unit][axis] = (unnormalized ? 1.f : logical[axis]) / std::max(1.f, physical[axis]);
	}
	std::memcpy(mapped_buffer, &constants, sizeof(constants));
	m_buffer_data.unmap(CD3DX12_RANGE(heap_offset, heap_offset + allocation_size));

	D3D12_CONSTANT_BUFFER_VIEW_DESC constant_buffer_view_desc = {
		m_buffer_data.get_heap()->GetGPUVirtualAddress() + heap_offset,
		allocation_size
	};
	m_device->CreateConstantBufferView(&constant_buffer_view_desc,
		CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetCPUDescriptorHandleForHeapStart())
		.Offset((INT)descriptorIndex, m_descriptor_stride_srv_cbv_uav));
}

void D3D12GSRender::upload_and_bind_vertex_shader_constants(size_t descriptor_index)
{
	size_t buffer_size = 512 * 4 * sizeof(float);

	size_t heap_offset = m_buffer_data.alloc<D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT>(buffer_size);

	void *mapped_buffer = m_buffer_data.map<void>(CD3DX12_RANGE(heap_offset, heap_offset + buffer_size));
	std::memset(mapped_buffer, 0, buffer_size);
	ensure(m_current_vertex_shader);
	const auto constant_ids = d3d12::vertex_constant_upload_ids(
		m_current_vertex_shader->vertex_constants_indexed, m_current_vertex_shader->vertex_constant_ids);
	m_ctx->draw_processor.fill_vertex_program_constants_data(mapped_buffer, constant_ids);
	if (g_cfg.video.debug_output)
	{
		static u32 trace = 0;
		if (trace++ < 8)
		{
			const auto* v = static_cast<const float*>(mapped_buffer);
			rsx_log.warning("D3D12 vertex constants: id=%u ids=%u c0=%f,%f,%f,%f c1=%f,%f,%f,%f c2=%f,%f,%f,%f",
				m_current_vertex_shader->id, u32(constant_ids.size()), v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],v[11]);
		}
	}
    if (m_scene_capture.active())
    {
        // Capture the full unrelocated CPU bank for a previous-object twin.
        // Do not read upload-heap memory back or confuse compact IDs with c0-c3.
        d3d12::temporal::motion_constants bank{};
        m_ctx->draw_processor.fill_vertex_program_constants_data(bank.values.data(),{});
        bank.zs = m_ctx->register_state->viewport_scale_z();
        bank.zo = m_ctx->register_state->viewport_offset_z();
        bank.branch_bits = m_ctx->register_state->transform_branch_bits();
        m_ctx->draw_processor.fill_scale_offset_data(bank.scale_offset.data(),true);
        m_pending_motion_constants = m_motion_history.keep(bank);
        d3d12::temporal::camera_constants camera{};
        std::memcpy(camera.c,bank.values.data(),sizeof(camera.c));
        camera.zs = bank.zs;camera.zo = bank.zo;
        std::memcpy(camera.scale_offset,bank.scale_offset.data(),sizeof(camera.scale_offset));
        m_scene_capture.camera(camera);
    }

	*(reinterpret_cast<u32*>((char *)mapped_buffer + (468 * 4 * sizeof(float)))) = m_ctx->register_state->transform_branch_bits();
	m_buffer_data.unmap(CD3DX12_RANGE(heap_offset, heap_offset + buffer_size));

	D3D12_CONSTANT_BUFFER_VIEW_DESC constant_buffer_view_desc = {
		m_buffer_data.get_heap()->GetGPUVirtualAddress() + heap_offset,
		(UINT)buffer_size
	};
	m_device->CreateConstantBufferView(&constant_buffer_view_desc,
		CD3DX12_CPU_DESCRIPTOR_HANDLE(get_current_resource_storage().descriptors_heap->GetCPUDescriptorHandleForHeapStart())
		.Offset((INT)descriptor_index, m_descriptor_stride_srv_cbv_uav));
}

D3D12_CONSTANT_BUFFER_VIEW_DESC D3D12GSRender::upload_fragment_shader_constants()
{
	// Get constant from fragment program
	ensure(m_current_fragment_shader);
	size_t buffer_size = std::max<size_t>(16, m_current_fragment_shader->constant_offsets.size() * 16);
	// Multiple of 256 never 0
	buffer_size = (buffer_size + 255) & ~255;

	size_t heap_offset = m_buffer_data.alloc<D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT>(buffer_size);

	size_t offset = 0;
	float *mapped_buffer = m_buffer_data.map<float>(CD3DX12_RANGE(heap_offset, heap_offset + buffer_size));
	std::memset(mapped_buffer, 0, buffer_size);
	m_pso_cache.fill_fragment_constants_buffer({ mapped_buffer, buffer_size / sizeof(float) }, *m_current_fragment_shader, m_ctx->program.fragment_program);
	m_buffer_data.unmap(CD3DX12_RANGE(heap_offset, heap_offset + buffer_size));

	return {
		m_buffer_data.get_heap()->GetGPUVirtualAddress() + heap_offset,
		(UINT)buffer_size
	};
}
std::tuple<bool, size_t, std::vector<D3D12_SHADER_RESOURCE_VIEW_DESC>>
D3D12GSRender::upload_and_set_vertex_index_data(ID3D12GraphicsCommandList* command_list)
{
    d3d12::profile::scope profiling(d3d12::profile::vertex_upload);
    auto& vertex = vertex_state();
    vertex.index_view = {};
    auto& clause = m_ctx->register_state->current_draw_clause;
    rsx::vertex_input_layout layout;
    layout.set_context(m_ctx);
    m_ctx->draw_processor.analyse_inputs_interleaved(layout, m_ctx->program.vp_metadata);
    u32 count = clause.command == rsx::draw_command::inlined_array
        ? 0 : clause.get_elements_count();
    u32 vertex_count = count;
    u32 minimum_vertex = 0;
    vertex.range_base = 0;
    bool indexed = clause.command == rsx::draw_command::indexed;
    const bool tiled_local_array = has_tiled_attachment() &&
        (clause.command == rsx::draw_command::array || indexed);
    vertex.index_offset = indexed || clause.command == rsx::draw_command::inlined_array
        ? 0 : clause.min_index();
    if (clause.command == rsx::draw_command::inlined_array)
    {
        ensure(!layout.interleaved_blocks.empty());
        const u32 stride = layout.interleaved_blocks[0]->attribute_stride;
        ensure(stride && clause.inline_vertex_array.size_bytes() % stride == 0);
        count = vertex_count = ::narrow<u32>(clause.inline_vertex_array.size_bytes() / stride);
    }
    // Assert the independent helper's ABI against the actual RSX enum.
#define CHECK_PRIMITIVE(name) static_assert(static_cast<unsigned>(rsx::primitive_type::name) == static_cast<unsigned>(d3d12::primitive::name))
    CHECK_PRIMITIVE(points);CHECK_PRIMITIVE(lines);CHECK_PRIMITIVE(line_loop);CHECK_PRIMITIVE(line_strip);
    CHECK_PRIMITIVE(triangles);CHECK_PRIMITIVE(triangle_strip);CHECK_PRIMITIVE(triangle_fan);
    CHECK_PRIMITIVE(quads);CHECK_PRIMITIVE(quad_strip);CHECK_PRIMITIVE(polygon);
#undef CHECK_PRIMITIVE
    vertex.topology = get_primitive_topology(clause.primitive);
    const auto mode = static_cast<d3d12::primitive>(clause.primitive);
    const bool expand = indexed || !is_primitive_native(clause.primitive) || clause.primitive == rsx::primitive_type::quad_strip;
    if (expand)
    {
        d3d12::assembled_indices assembled;
        if (indexed)
        {
            const auto& regs = *m_ctx->register_state;
            const auto type = clause.is_immediate_draw ? rsx::index_array_type::u32 : regs.index_type();
            const u32 word = get_index_type_size(type);
            std::optional<vm::mapped_range_pin> tiled_index_pin;
            u32 checked_address = 0, checked_size = 0;
            if (tiled_local_array)
            {
                // Mirror the common index accessor's alignment rule
                // with wide arithmetic. Prove the entire guest window
                // and hold it through endian decode/primitive assembly.
                ensure(!clause.is_immediate_draw && regs.index_array_location() == CELL_GCM_LOCATION_LOCAL);
                const u64 local_begin = rsx::constants::local_mem_base;
                const u64 local_end = local_begin + m_ctx->rsxthr->local_mem_size;
                const u32 base = (0u - word) & rsx::get_address(m_ctx, regs.index_array_address(), CELL_GCM_LOCATION_LOCAL);
                const u64 address = u64(base) + u64(clause.min_index()) * word;
                const u64 bytes = u64(clause.get_elements_count()) * word;
                if (base < local_begin || address > UINT32_MAX || !bytes || bytes > UINT32_MAX ||
                    address + bytes > std::min<u64>(local_end, 1ull << 32) ||
                    !m_guest_pages.surface_hits(static_cast<u32>(address), static_cast<u32>(bytes)).empty())
                    fmt::throw_exception("D3D12 tiled indexed draw requires an unowned LOCAL index window");
                checked_address = static_cast<u32>(address);
                checked_size = static_cast<u32>(bytes);
                if (!tiled_index_pin.emplace(checked_address, checked_size, false))
                    fmt::throw_exception("D3D12 tiled indexed draw could not pin the LOCAL index window");
            }

            const auto source = m_ctx->draw_processor.get_raw_index_array(clause);
            if (tiled_local_array)
            {
                // Reject any alternate source (including a push buffer)
                // that is not the exact window admitted above.
                if (source.data() != vm::_ptr<const std::byte>(checked_address) || source.size_bytes() != checked_size)
                    fmt::throw_exception("D3D12 tiled indexed draw resolved a different index source");
            }
            else if (m_has_detached_dirty_surfaces && !source.empty())
            {
                if (const auto [addr, in_guest] = vm::try_get_addr(source.data()); in_guest)
                    synchronize_surface_reads(+addr, ::narrow<u32>(source.size_bytes()));
                command_list = get_current_resource_storage().command_list.Get();
            }
            assembled = d3d12::assemble_big_endian(mode, source.data(), source.size_bytes(), word,
                m_ctx->register_state->restart_index_enabled(), m_ctx->register_state->restart_index());
            if (!assembled.values.empty())
            {
                ensure(assembled.maximum != UINT32_MAX, "RSX index cannot address a 2^32 vertex stream");
                vertex_count = assembled.maximum + 1;
                minimum_vertex = assembled.minimum;
            }
        }
        else
        {
            ensure(vertex_count <= UINT32_MAX - vertex.index_offset);
            vertex_count += vertex.index_offset;
            assembled = d3d12::assemble_arrays(mode, count);
        }
        count = ::narrow<u32>(assembled.values.size());
        if (!count) return {true, 0, {}};
        const usz bytes = assembled.values.size() * sizeof(u32);
        const auto offset = m_buffer_data.alloc<256>(bytes);
        auto* data = m_buffer_data.map<std::byte>(offset);
        std::memcpy(data, assembled.values.data(), bytes);
        m_buffer_data.unmap(CD3DX12_RANGE(offset, offset + bytes));
        const D3D12_INDEX_BUFFER_VIEW view{m_buffer_data.get_heap()->GetGPUVirtualAddress() + offset,
            ::narrow<UINT>(bytes), DXGI_FORMAT_R32_UINT};
        vertex.index_view=view;
        command_list->IASetIndexBuffer(&view);
        indexed = true;
        vertex.topology = assembled.topology;
    }
    else
    {
        ensure(vertex_count <= UINT32_MAX - vertex.index_offset);
        vertex_count += vertex.index_offset;
    }
    if (!count) return {indexed, 0, {}};
    if(!indexed)minimum_vertex=vertex.index_offset;
    // Emulated array primitives become indexed above, but retain the original
    // array origin in vertex_index_offset rather than in their generated indices.
    if(clause.command==rsx::draw_command::array)minimum_vertex=vertex.index_offset;
    static const bool full_window=[] {const char* root=std::getenv("RPCS3_XBOX_TEST_ROOT");return root&&std::ifstream(std::string(root)+"/vertex-window-off").good();}();
    bool compact=minimum_vertex && !full_window && !clause.is_immediate_draw &&
        clause.command!=rsx::draw_command::inlined_array && !m_ctx->register_state->vertex_data_base_index();
    // Keep division/modulo and immediate streams on their existing path. This
    // first optimization only rebases unit-frequency persistent array fetches.
    for(u32 i=0;compact&&i<16;++i)
        if((m_ctx->program.vp_metadata.referenced_inputs_mask&(1u<<i)) &&
            layout.attribute_placement[i]==rsx::attribute_buffer_placement::persistent)
        {
            const auto& attribute=m_ctx->register_state->vertex_arrays_info[i];
            if(attribute.stride() && attribute.frequency()>1)compact=false;
        }
    const u32 full_vertex_count=vertex_count;
    const auto window=d3d12::plan_vertex_window(minimum_vertex,vertex_count,compact);
    vertex.range_base=window.first;vertex_count=window.count;
    const auto [persistent_bytes, volatile_bytes] = m_ctx->draw_processor.calculate_memory_requirements(layout, window.first, vertex_count);
    std::array<std::optional<vm::mapped_range_pin>, 16> tiled_vertex_pins{};
    if (tiled_local_array)
    {
        // Use the actual compact/full range calculated for each common
        // RSX block. Never call surface synchronization while this
        // exclusive MAIN owner is active. LOCAL has no MAIN tile layout;
        // check other surface owners and pin each source until copied.
        ensure(!clause.is_immediate_draw && !g_cfg.video.multithreaded_rsx &&
            layout.interleaved_blocks.size() <= tiled_vertex_pins.size());
        u64 total = 0;
        usz i = 0;
        for (auto* block : layout.interleaved_blocks)
        {
            const auto range = block->calculate_required_range(window.first, vertex_count);
            const u64 bytes = u64(range.second) * block->attribute_stride;
            const u64 offset = u64(range.first) * block->attribute_stride;
            const u64 address = u64(block->real_offset_address) + offset;
            const u64 local_begin = rsx::constants::local_mem_base;
            const u64 local_end = local_begin + m_ctx->rsxthr->local_mem_size;
            if (block->memory_location != CELL_GCM_LOCATION_LOCAL || block->real_offset_address < local_begin ||
                !bytes || bytes > UINT32_MAX || offset > UINT32_MAX || address > UINT32_MAX ||
                address + bytes > std::min<u64>(local_end, 1ull << 32) ||
                !m_guest_pages.surface_hits(static_cast<u32>(address), static_cast<u32>(bytes)).empty() ||
                !tiled_vertex_pins[i++].emplace(static_cast<u32>(address), static_cast<u32>(bytes), false))
                fmt::throw_exception("D3D12 tiled array draw requires mapped, unowned LOCAL vertex streams");
            total += bytes;
        }
        if (total != persistent_bytes)
            fmt::throw_exception("D3D12 tiled array vertex memory requirements overflowed");
    }
    else if (m_has_detached_dirty_surfaces && persistent_bytes)
    {
        // Same range calculation as write_vertex_data_to_memory. Resolve
        // foreign GPU owners before any persistent stream is CPU-mapped.
        for (auto* block : layout.interleaved_blocks)
        {
            const auto range = block->calculate_required_range(window.first, vertex_count);
            const u64 bytes = u64(range.second) * block->attribute_stride;
            const u64 address = u64(block->real_offset_address) + u64(range.first) * block->attribute_stride;
            if (bytes && address <= 0xffffffffull && bytes <= 0xffffffffull && bytes <= (1ull << 32) - address)
                synchronize_surface_reads(static_cast<u32>(address), static_cast<u32>(bytes));
        }
        command_list = get_current_resource_storage().command_list.Get();
    }
    const usz volatile_base = utils::align(persistent_bytes, 4u);
    const usz total = std::max<usz>(4,utils::align(volatile_base + volatile_bytes, 4u));
	m_timers.buffer_upload_size += total;
    if(d3d12::profile::enabled())
    {
        uint64_t avoided=0;
        if(window.first)
        {
            const auto full=m_ctx->draw_processor.calculate_memory_requirements(layout,0,full_vertex_count);
            const usz full_bytes=std::max<usz>(4,utils::align(utils::align(full.first,4u)+full.second,4u));
            ensure(full_bytes>=total);avoided=full_bytes-total;
        }
        d3d12::profile::vertex_upload_stats(total,avoided,window.first!=0);
    }

    // Dynamic vertex streams are already written into the fenced upload arena.
    // Reading them there avoids a whole-buffer COPY_DEST/read transition pair
    // between every draw. The diagnostic marker keeps an A/B reference path.
    const bool copy_vertices=!m_direct_vertex_upload;
    if (copy_vertices)
    {
        if (!vertex.scratch)
        {
            const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
            const auto desc = CD3DX12_RESOURCE_DESC::Buffer((std::max<UINT64>)(64 * 1024, total));
            CHECK_HRESULT(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(vertex.scratch.GetAddressOf())));
        }
        d3d12::reserve_buffer(m_device.Get(), vertex.scratch, total,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, [this](ComPtr<ID3D12Resource> old)
            {
                get_current_resource_storage().dirty_textures.push_back(std::move(old));
            });
        vertex.bound = vertex.scratch;
        get_current_resource_storage().recorded_objects.hold(m_device.Get(), vertex.bound.Get());
    }
    const auto offset = m_buffer_data.alloc<256>(total);
    auto* data = m_buffer_data.map<std::byte>(offset);
    std::memset(data, 0, total);
    m_ctx->draw_processor.write_vertex_data_to_memory(layout, window.first, vertex_count,
        persistent_bytes ? data : nullptr, volatile_bytes ? data + volatile_base : nullptr);
    // No work was queued to the DMA worker for the tiled LOCAL subset.
    for (auto& pin : tiled_vertex_pins)
        pin.reset();
	if (g_cfg.video.debug_output && total >= 32)
	{
		static u32 trace = 0;
		if (trace++ < 8)
		{
			const auto* v = reinterpret_cast<const u32*>(data);
			rsx_log.warning("D3D12 vertex bytes: %08x %08x %08x %08x %08x %08x %08x %08x",v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7]);
		}
	}
    vertex.layout.fill(0);
    m_ctx->draw_processor.fill_vertex_layout_state(layout, m_ctx->program.vp_metadata, window.first, vertex_count,
        vertex.layout.data(), 0, ::narrow<u32>(volatile_base));
    m_buffer_data.unmap(CD3DX12_RANGE(offset, offset + total));
    rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_vertex_stage_bytes, total);
    if(copy_vertices)
    {
    const auto before = CD3DX12_RESOURCE_BARRIER::Transition(vertex.bound.Get(),
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    d3d12::barriers::record(command_list,1, &before);
    get_current_resource_storage().trace.note("CopyBufferRegion.vertex",total,offset,vertex.bound->GetDesc().Width,m_buffer_data.get_heap()->GetDesc().Width);
    command_list->CopyBufferRegion(vertex.bound.Get(), 0, m_buffer_data.get_heap(), offset, total);
    rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_vertex_copy_bytes, total);
    const auto after = CD3DX12_RESOURCE_BARRIER::Transition(vertex.bound.Get(),
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    d3d12::barriers::record(command_list,1, &after);
    }
    else
    {
        vertex.bound=m_buffer_data.get_heap();
        get_current_resource_storage().recorded_objects.hold(m_device.Get(), vertex.bound.Get());
        get_current_resource_storage().trace.note("VertexUploadDirect",total,offset,vertex.bound->GetDesc().Width,m_buffer_data.get_heap()->GetDesc().Width);
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R32_TYPELESS;
    view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Buffer.FirstElement=copy_vertices?0:offset/4;
    view.Buffer.NumElements = ::narrow<UINT>(total / 4);
    view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return {indexed, count, {view}};
}

#endif
