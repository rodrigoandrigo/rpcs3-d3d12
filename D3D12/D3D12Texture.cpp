#ifdef _MSC_VER
#include "stdafx.h"
#include "D3D12CpuProfile.h"
#include "Utilities/RuntimeMenuProbe.h"
#include "D3D12VolumeAlias.h"
#include "D3D12SamplerBank.h"
#include "D3D12TextureUpload.h"
#include "D3D12TextureConversion.h"
#include "D3D12ResourceStates.h"
#include "stdafx_d3d12.h"
#include "D3D12GSRender.h"
#include "D3D12TextureRemap.h"
#include "D3D12Readback.h"
#include "D3D12SamplerLod.h"
#include "d3dx12.h"
#include "../Common/TextureUtils.h"
// For clarity this code deals with texture but belongs to D3D12GSRender class
#include "D3D12Formats.h"
#include "D3D12MSAA.h"
#include "../rsx_methods.h"

bool is_dxtc_format(u32 texture_format)
{
	switch (texture_format)
	{
	case CELL_GCM_TEXTURE_COMPRESSED_DXT1:
	case CELL_GCM_TEXTURE_COMPRESSED_DXT23:
	case CELL_GCM_TEXTURE_COMPRESSED_DXT45:
		return true;
	default:
		return false;
	}
}

namespace
{
D3D12_COMPARISON_FUNC get_sampler_compare_func[] =
{
	D3D12_COMPARISON_FUNC_NEVER,
	D3D12_COMPARISON_FUNC_LESS,
	D3D12_COMPARISON_FUNC_EQUAL,
	D3D12_COMPARISON_FUNC_LESS_EQUAL,
	D3D12_COMPARISON_FUNC_GREATER,
	D3D12_COMPARISON_FUNC_NOT_EQUAL,
	D3D12_COMPARISON_FUNC_GREATER_EQUAL,
	D3D12_COMPARISON_FUNC_ALWAYS
};

template <typename Texture>
D3D12_SAMPLER_DESC get_sampler_desc(const Texture &texture)
{
	D3D12_SAMPLER_DESC samplerDesc = {};
	samplerDesc.Filter = get_texture_filter(texture.min_filter(), texture.mag_filter());
	samplerDesc.AddressU = get_texture_wrap_mode(texture.wrap_s());
	samplerDesc.AddressV = get_texture_wrap_mode(texture.wrap_t());
	samplerDesc.AddressW = get_texture_wrap_mode(texture.wrap_r());
	if constexpr (std::is_same_v<Texture, rsx::fragment_texture>)
	{
		samplerDesc.ComparisonFunc = get_sampler_compare_func[static_cast<u8>(texture.zfunc())];
		samplerDesc.MaxAnisotropy = get_texture_max_aniso(texture.max_aniso());
	}
	else
	{
		samplerDesc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		samplerDesc.MaxAnisotropy = 1;
	}
	samplerDesc.MipLODBias = texture.bias();
	const auto border = texture.remapped_border_color();
	samplerDesc.BorderColor[0] = border.r;
	samplerDesc.BorderColor[1] = border.g;
	samplerDesc.BorderColor[2] = border.b;
	samplerDesc.BorderColor[3] = border.a;
samplerDesc.MinLOD = texture.min_lod();
    samplerDesc.MaxLOD = texture.max_lod();
    if constexpr (std::is_same_v<Texture, rsx::fragment_texture>)
    {
        const auto filter = texture.min_filter();
        const bool mipmapped = filter != rsx::texture_minify_filter::nearest &&
            filter != rsx::texture_minify_filter::linear &&
            filter != rsx::texture_minify_filter::convolution_min;
        d3d12::configure_sampler_lod(samplerDesc, mipmapped, texture.get_exact_mipmap_count(),
            texture.min_lod(), texture.max_lod(), texture.bias());
    }
    d3d12::configure_sampler_anisotropy(samplerDesc);
	return samplerDesc;
}

namespace
{
	template <typename Texture>
CD3DX12_RESOURCE_DESC get_texture_description(const Texture &texture)
	{
		const u8 format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
		DXGI_FORMAT dxgi_format = get_texture_format(format);
		u16 width = texture.width();
		u16 height = texture.height();
		u16 depth = texture.depth();
		u16 miplevels = texture.get_exact_mipmap_count();

		// DXTC uses 4x4 block texture and align to multiple of 4.
		if (is_dxtc_format(format))
		{
			width = utils::align(width, 4);
			height = utils::align(height, 4);
		}

		switch (texture.get_extended_texture_dimension())
		{
		case rsx::texture_dimension_extended::texture_dimension_1d:
			return CD3DX12_RESOURCE_DESC::Tex1D(dxgi_format, width, 1, miplevels);
		case rsx::texture_dimension_extended::texture_dimension_2d:
			return CD3DX12_RESOURCE_DESC::Tex2D(dxgi_format, width, height, 1, miplevels);
		case rsx::texture_dimension_extended::texture_dimension_cubemap:
			return CD3DX12_RESOURCE_DESC::Tex2D(dxgi_format, width, height, 6, miplevels);
		case rsx::texture_dimension_extended::texture_dimension_3d:
			return CD3DX12_RESOURCE_DESC::Tex3D(dxgi_format, width, height, depth, miplevels);
		}
		fmt::throw_exception("Unknown texture dimension");
	}
}

namespace {
	/**
	 * Allocate buffer in texture_buffer_heap big enough and upload data into existing_texture which should be in COPY_DEST state
	 */
	template <typename Texture>
size_t update_existing_texture(const rsx::context* ctx,
		const Texture &texture,
		ID3D12GraphicsCommandList *command_list,
		d3d12_data_heap &texture_buffer_heap,
		ID3D12Resource *existing_texture, resource_storage& storage, d3d12::alias_pipelines& aliases)
	{
        d3d12::profile::scope profiling(d3d12::profile::texture_upload);
		const u8 format = texture.format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
        const auto input_layouts=rsx::get_subresources_layout(ctx,texture);
        const auto desc=existing_texture->GetDesc();
        ComPtr<ID3D12Device> device;CHECK_HRESULT(existing_texture->GetDevice(IID_PPV_ARGS(&device)));
        const auto plan=d3d12::plan_texture_upload(device.Get(),desc,static_cast<UINT>(input_layouts.size()));
        const auto& footprints=plan.footprints;const auto& rows=plan.rows;
        const size_t buffer_size=plan.bytes;
        const size_t heap_offset=texture_buffer_heap.alloc<D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT>(buffer_size);
        auto* mapped=texture_buffer_heap.map<std::byte>(CD3DX12_RANGE(heap_offset,heap_offset+buffer_size));
        std::memset(mapped,0,buffer_size);
        rsx::texture_uploader_capabilities capabilities{};capabilities.supports_dxt=true;
        capabilities.alignment=D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
        const bool is_swizzled=!(texture.format()&CELL_GCM_TEXTURE_LN);
        // Small uploads and depth expansion keep the existing CPU fallback.
        capabilities.supports_byteswap=buffer_size>=256*1024&&buffer_size<=64*1024*1024&&
            format!=CELL_GCM_TEXTURE_DEPTH16_FLOAT&&format!=CELL_GCM_TEXTURE_DEPTH24_D8&&format!=CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT;
        for(size_t level=0;level<input_layouts.size();++level)
        {
            auto placed=footprints[level];
            const size_t span_size=static_cast<size_t>(placed.Footprint.RowPitch)*rows[level]*placed.Footprint.Depth;
            // CPU conversion writes complete aligned rows, including final padding.
            ensure(placed.Offset+span_size<=buffer_size,"Texture CPU upload exceeds allocated footprint");
            const auto upload=d3d12::upload_texture(std::span<std::byte>(mapped+placed.Offset,span_size),input_layouts[level],format,is_swizzled,capabilities);
            ensure(!upload.require_upload&&!upload.require_deswizzle,"Incomplete CPU texture conversion");
            ID3D12Resource* copy_source=texture_buffer_heap.get_heap();
            if(upload.require_swap){
                d3d12::swap_texture_upload(device.Get(),command_list,copy_source,heap_offset+placed.Offset,::narrow<UINT>(span_size),upload.element_size,
                    storage.texture_conversion_scratch,aliases,[&](auto old){storage.recorded_objects.hold(old.Get());});
                copy_source=storage.texture_conversion_scratch.Get();placed.Offset=0;
                storage.recorded_objects.hold(copy_source);storage.recorded_objects.hold(aliases.upload_root.Get());storage.recorded_objects.hold(aliases.upload_swap.Get());
            }else placed.Offset+=heap_offset;
            command_list->CopyTextureRegion(d3d12::address_of(CD3DX12_TEXTURE_COPY_LOCATION(existing_texture,static_cast<UINT>(level))),0,0,0,
                d3d12::address_of(CD3DX12_TEXTURE_COPY_LOCATION(copy_source,placed)),nullptr);
            if(upload.require_swap)d3d12::alias_transition(command_list,copy_source,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
		texture_buffer_heap.unmap(CD3DX12_RANGE(heap_offset, heap_offset + buffer_size));

		d3d12::barriers::record(command_list,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(existing_texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_GENERIC_READ)));
		return buffer_size;
	}
}


/**
 * Create a texture residing in default heap and generate uploads commands in commandList,
 * using a temporary texture buffer.
 */
template <typename Texture>
ComPtr<ID3D12Resource> create_texture(
	const Texture &texture,
	ID3D12Device *device)
{
    const auto description=get_texture_description(texture);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{description.Format};
    const UINT dimension=description.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE1D?D3D12_FORMAT_SUPPORT1_TEXTURE1D:
        description.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE3D?D3D12_FORMAT_SUPPORT1_TEXTURE3D:D3D12_FORMAT_SUPPORT1_TEXTURE2D;
    const UINT required=dimension|D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
    if(FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof(support)))||(support.Support1&required)!=required)
        fmt::throw_exception("D3D12 unsupported sampled texture: guest=0x%x host=%u dimension=%u support1=0x%x required=0x%x",
            u32(texture.format()&~(CELL_GCM_TEXTURE_LN|CELL_GCM_TEXTURE_UN)),u32(description.Format),u32(description.Dimension),u32(support.Support1),required);
	ComPtr<ID3D12Resource> result;
	CHECK_HRESULT(device->CreateCommittedResource(
		d3d12::address_of(CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT)),
		D3D12_HEAP_FLAG_NONE,
		&description,
		D3D12_RESOURCE_STATE_COPY_DEST,
		nullptr,
		IID_PPV_ARGS(result.GetAddressOf())
		));

	return result;
}


template <typename Texture>
D3D12_SHADER_RESOURCE_VIEW_DESC get_srv_descriptor_with_dimensions(const Texture &tex)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC shared_resource_view_desc = {};
	switch (tex.get_extended_texture_dimension())
	{
	case rsx::texture_dimension_extended::texture_dimension_1d:
		shared_resource_view_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
		shared_resource_view_desc.Texture1D.MipLevels = tex.get_exact_mipmap_count();
		return shared_resource_view_desc;
	case rsx::texture_dimension_extended::texture_dimension_2d:
		shared_resource_view_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		shared_resource_view_desc.Texture2D.MipLevels = tex.get_exact_mipmap_count();
		return shared_resource_view_desc;
	case rsx::texture_dimension_extended::texture_dimension_cubemap:
		shared_resource_view_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		shared_resource_view_desc.TextureCube.MipLevels = tex.get_exact_mipmap_count();
		return shared_resource_view_desc;
	case rsx::texture_dimension_extended::texture_dimension_3d:
		shared_resource_view_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
		shared_resource_view_desc.Texture3D.MipLevels = tex.get_exact_mipmap_count();
		return shared_resource_view_desc;
	}
	fmt::throw_exception("Wrong texture dimension");
}
}

void D3D12GSRender::write_texture_binding(u32 slot, ID3D12Resource* resource,
	const D3D12_SHADER_RESOURCE_VIEW_DESC& view, const D3D12_SAMPLER_DESC& sampler,
	D3D12_CPU_DESCRIPTOR_HANDLE view_handle, D3D12_CPU_DESCRIPTOR_HANDLE sampler_handle)
{
	get_current_resource_storage().trace.note("TextureDescriptor",slot,static_cast<unsigned>(view.ViewDimension),static_cast<unsigned>(view.Format),resource?resource->GetDesc().Width:0);
	auto& cached=m_cpu_texture_bindings[slot];
	if (!cached.view_valid || cached.resource.Get()!=resource || cached.view_handle.ptr!=view_handle.ptr ||
		std::memcmp(&cached.view,&view,sizeof(view)))
	{
		m_cpu_descriptor_cache.write_view(m_device.Get(),resource,view,view_handle);
		cached.resource=resource; cached.view=view; cached.view_handle=view_handle; cached.view_valid=true;
	}
	if (!cached.sampler_valid || cached.sampler_handle.ptr!=sampler_handle.ptr ||
		std::memcmp(&cached.sampler,&sampler,sizeof(sampler)))
	{
		m_cpu_descriptor_cache.write_sampler(m_device.Get(),sampler,sampler_handle);
        ++d3d12::sampler_epoch();
		cached.sampler=sampler; cached.sampler_handle=sampler_handle; cached.sampler_valid=true;
	}
    cached.anisotropy_override=g_cfg.video.anisotropic_level_override.get();
    cached.lod_bias_override=g_cfg.video.texture_lod_bias.get();
    cached.strict_rendering=!!g_cfg.video.strict_rendering_mode;
    if(menu_probe::enabled())menu_probe::emit("gpu_sampler",fmt::format("{\"filter\":%u,\"anisotropy\":%u,\"bias\":%f,\"min_lod\":%f,\"max_lod\":%f}",u32(sampler.Filter),sampler.MaxAnisotropy,sampler.MipLODBias,sampler.MinLOD,sampler.MaxLOD));
}

template <typename Texture>
void D3D12GSRender::upload_texture_bank(ID3D12GraphicsCommandList *command_list, size_t texture_count,
	Texture* textures, ID3D12DescriptorHeap* texture_descriptors, ID3D12DescriptorHeap* sampler_descriptors)
{
    d3d12::profile::scope bank_profile(d3d12::profile::texture_bank);
	const u32 referenced = [&]
	{
		if constexpr (std::is_same_v<Texture, rsx::vertex_texture>) return m_ctx->program.vp_metadata.referenced_textures_mask;
		else return m_ctx->program.fp_metadata.referenced_textures_mask;
	}();
    static thread_local std::array<bool,20> guest_sampler{};
    const auto view_base=texture_descriptors->GetCPUDescriptorHandleForHeapStart();
    const auto sampler_base=sampler_descriptors->GetCPUDescriptorHandleForHeapStart();
	for (u32 i = 0; i < texture_count; ++i)
	{
		const u32 slot=i+(std::is_same_v<Texture,rsx::vertex_texture> ? 16u : 0u);
		const auto view_handle=CD3DX12_CPU_DESCRIPTOR_HANDLE(view_base,i,m_descriptor_stride_srv_cbv_uav);
		const auto sampler_handle=CD3DX12_CPU_DESCRIPTOR_HANDLE(sampler_base,i,m_descriptor_stride_samplers);
        const bool registers_dirty=m_cpu_texture_bindings[slot].sampler_registers_dirty || [&]{if constexpr(std::is_same_v<Texture,rsx::vertex_texture>)return bool(m_ctx->textures.vertex_textures_dirty&(1u<<i));else return bool(m_ctx->textures.fragment_textures_dirty&(1u<<i));}();
		// CPU invalidation is independent of changes to texture registers.
		// Revisit cache entries and attachment feedback on every draw.
		if (referenced & (1u << i))
		{
			if constexpr (std::is_same_v<Texture, rsx::vertex_texture>) m_ctx->textures.vertex_textures_dirty &= ~(1u << i);
			else m_ctx->textures.fragment_textures_dirty &= ~(1u << i);
		}

		if (!(referenced & (1u << i)) || !textures[i].enabled())
		{
			// Now fill remaining texture slots with dummy texture/sampler

			D3D12_SHADER_RESOURCE_VIEW_DESC shader_resource_view_desc = {};
			const auto dimension = [&]()
			{
				if constexpr (std::is_same_v<Texture, rsx::vertex_texture>) return m_ctx->program.vertex_program.get_texture_dimension(i);
				else return m_ctx->program.fragment_program.get_texture_dimension(i);
			}();
			switch (dimension)
			{
			case rsx::texture_dimension_extended::texture_dimension_1d:
				shader_resource_view_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
				shader_resource_view_desc.Texture1D.MipLevels = 1;
				break;
			case rsx::texture_dimension_extended::texture_dimension_2d:
				shader_resource_view_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				shader_resource_view_desc.Texture2D.MipLevels = 1;
				break;
			case rsx::texture_dimension_extended::texture_dimension_cubemap:
				shader_resource_view_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
				shader_resource_view_desc.TextureCube.MipLevels = 1;
				break;
			case rsx::texture_dimension_extended::texture_dimension_3d:
				shader_resource_view_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
				shader_resource_view_desc.Texture3D.MipLevels = 1;
				break;
			}
			shader_resource_view_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			shader_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);

			D3D12_SAMPLER_DESC sampler_desc = {};
			sampler_desc.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
			sampler_desc.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
			sampler_desc.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
			sampler_desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
			sampler_desc.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
			sampler_desc.MaxAnisotropy = 1;

            guest_sampler[slot]=false;
			write_texture_binding(slot,nullptr,shader_resource_view_desc,sampler_desc,view_handle,sampler_handle);

			continue;
		}
		size_t w = textures[i].width(), h = textures[i].height();

		
		if (!w || !h)
		{
			fmt::throw_exception("D3D12 texture upload requested with zero dimensions");
		}

        const bool profiling_enabled=d3d12::profile::enabled();
        auto stage_start=profiling_enabled?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
        auto mark=[&](d3d12::profile::stage stage){if(profiling_enabled){const auto end=std::chrono::steady_clock::now();auto& count=d3d12::profile::counters[stage];count.ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(end-stage_start).count();++count.calls;stage_start=end;}};
		const u32 texaddr = rsx::get_address(m_ctx, textures[i].offset(), textures[i].location());

		const u8 format = textures[i].format() & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);
        get_current_resource_storage().trace.note("GuestTexture",slot,format,w,h);
		bool is_swizzled = !(textures[i].format() & CELL_GCM_TEXTURE_LN);
		const u64 texture_layout = (u64(textures[i].pitch()) << 32) |
			(u64(static_cast<u8>(textures[i].get_extended_texture_dimension())) << 1) | !is_swizzled;

		ID3D12Resource *vram_texture;
		auto cached_texture = m_texture_cache.find_data_if_available(texaddr);
		bool is_render_target = false, is_depth_stencil_texture = false;

		const bool direct_surface = textures[i].get_extended_texture_dimension() == rsx::texture_dimension_extended::texture_dimension_2d;
        ID3D12Resource* volume_source=nullptr;
        if(textures[i].get_extended_texture_dimension()==rsx::texture_dimension_extended::texture_dimension_3d &&
            !is_swizzled && textures[i].border_type() && format==CELL_GCM_TEXTURE_A8R8G8B8 && textures[i].get_exact_mipmap_count()==1)
            volume_source=volume_alias_source(texaddr,static_cast<u32>(w),static_cast<u32>(h),textures[i].depth(),textures[i].pitch());
        if(volume_source)
        {
            vram_texture=m_volume_aliases.find(volume_source);
            if(vram_texture)
            {
                const auto shape=vram_texture->GetDesc();
                if(shape.Width!=w || shape.Height!=h || shape.DepthOrArraySize!=textures[i].depth())
                {m_volume_aliases.clear();vram_texture=nullptr;}
            }
            if(!vram_texture)
            {
                bool bound=false;for(const auto& target:m_rtts.m_bound_render_targets)bound|=target.second==volume_source;
                auto converted=d3d12::make_volume_alias(m_device.Get(),command_list,volume_source,
                    bound?D3D12_RESOURCE_STATE_RENDER_TARGET:D3D12_RESOURCE_STATE_GENERIC_READ,
                    static_cast<UINT>(w),static_cast<UINT>(h),textures[i].depth());
                vram_texture=converted->image.Get();m_volume_aliases.store(volume_source,vram_texture);
                auto& storage=get_current_resource_storage();storage.recorded_objects.hold(m_device.Get(),volume_source);
                storage.recorded_objects.hold(m_device.Get(),converted->planes.Get());storage.temporary_passes.push_back(std::move(converted));
            }
        }
        else 		if (direct_surface && (vram_texture = m_rtts.get_texture_from_render_target_if_applicable(texaddr)))
		{
			is_render_target = true;
            if constexpr (!std::is_same_v<Texture, rsx::vertex_texture>)
                m_scene_capture.sample(m_device.Get(),static_cast<unsigned>(i),vram_texture);

		}
		else if (direct_surface && (vram_texture = m_rtts.get_texture_from_depth_stencil_if_applicable(texaddr)))
		{
			is_depth_stencil_texture = true;
		}
		else if (cached_texture && (cached_texture->first == texture_entry(format, w, h, textures[i].depth(), textures[i].get_exact_mipmap_count(), texture_layout)))
		{
			if (cached_texture->first.m_is_dirty)
			{
				d3d12::barriers::record(command_list,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(cached_texture->second.Get(), D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_STATE_COPY_DEST)));
				m_texture_cache.protect_data(texaddr, texaddr, get_texture_size(textures[i]));
				m_timers.texture_upload_bytes += update_existing_texture(m_ctx, textures[i], command_list, m_buffer_data, cached_texture->second.Get(),get_current_resource_storage(),m_alias_pipelines);
			}
			vram_texture = cached_texture->second.Get();
		}
		else
		{
			if (cached_texture)
				get_current_resource_storage().dirty_textures.push_back(m_texture_cache.remove_from_cache(texaddr));
			ComPtr<ID3D12Resource> tex = create_texture(textures[i], m_device.Get());
			std::wstring name = L"texture_@" + std::to_wstring(texaddr);
			tex->SetName(name.c_str());
			vram_texture = tex.Get();
			m_texture_cache.store_and_protect_data(texaddr, texaddr, get_texture_size(textures[i]), format, w, h, textures[i].depth(), textures[i].get_exact_mipmap_count(), tex, texture_layout);
			// Protect before reading guest bytes, not after the upload. A CPU
			// write racing the copy must leave this entry dirty for the next draw.
			m_timers.texture_upload_bytes += update_existing_texture(m_ctx, textures[i], command_list, m_buffer_data, tex.Get(),get_current_resource_storage(),m_alias_pipelines);
		}

        mark(d3d12::profile::texture_lookup);
		D3D12_SHADER_RESOURCE_VIEW_DESC shared_resource_view_desc = get_srv_descriptor_with_dimensions(textures[i]);
        // Converted texels remain valid until a write to the source attachment.
        // Each mode has its own bounded cache; recorded passes retain scratch
        // resources until the corresponding command list has completed.
        ID3D12Resource* const alias_source = vram_texture;
        const auto convert_alias = [&](D3D12_RESOURCE_STATES state, d3d12::format_alias mode)
        {
            auto& cache = mode == d3d12::format_alias::depth24_to_rgba8 ? m_depth_aliases : m_half_aliases;
            if (auto* image = cache.find(alias_source)) return image;
            d3d12::profile::scope conversion_profiling(d3d12::profile::format_conversion);
            auto converted = mode==d3d12::format_alias::depth24_to_rgba8 && vram_texture->GetDesc().SampleDesc.Count>1
                ? d3d12::make_msaa_depth_alias(m_device.Get(),command_list,vram_texture,state,m_alias_pipelines,m_active_sample_pattern,cache.recycle(alias_source))
                : d3d12::make_format_alias(m_device.Get(), command_list, vram_texture, state, mode, m_alias_pipelines, cache.recycle(alias_source));
            auto* image = converted->image.Get();
            cache.store(alias_source, converted);
            auto& storage = get_current_resource_storage();
            storage.recorded_objects.hold(m_device.Get(), converted->source.Get());
            if (converted->planes) storage.recorded_objects.hold(m_device.Get(), converted->planes.Get());
            storage.temporary_passes.push_back(std::move(converted));
            return image;
        };
		if (is_render_target || is_depth_stencil_texture)
		{
			bool bound = is_depth_stencil_texture && m_rtts.m_bound_depth_stencil.second == vram_texture;
			for (const auto& target : m_rtts.m_bound_render_targets)
				bound |= target.second && target.second == vram_texture;
            if (is_depth_stencil_texture && (format == CELL_GCM_TEXTURE_A8R8G8B8 || format == CELL_GCM_TEXTURE_D8R8G8B8) &&
				(vram_texture->GetDesc().Format == DXGI_FORMAT_R24G8_TYPELESS ||
                 vram_texture->GetDesc().Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                 vram_texture->GetDesc().Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                 vram_texture->GetDesc().Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT))
			{
				const auto state = bound ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_GENERIC_READ;
                vram_texture = convert_alias(state, d3d12::format_alias::depth24_to_rgba8);
				// The alias now contains canonical RGBA, so use color remapping below.
				is_depth_stencil_texture = false;is_render_target = true;bound = false;
			}
			if (vram_texture->GetDesc().SampleDesc.Count > 1)
			{
                d3d12::profile::scope operation(d3d12::profile::msaa_expand);
				const auto source_state = bound
					? (is_depth_stencil_texture ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET)
					: D3D12_RESOURCE_STATE_GENERIC_READ;
				auto samples = d3d12::expand_samples(m_device.Get(), command_list, vram_texture, source_state, is_depth_stencil_texture, 0, &m_sample_pipeline_cache, m_active_sample_pattern);
				vram_texture = samples->image.Get();
				get_current_resource_storage().temporary_passes.push_back(std::move(samples));
			}
			else if (bound)
			{
                d3d12::profile::scope operation(is_depth_stencil_texture?d3d12::profile::feedback_depth:d3d12::profile::feedback_color);
                if(auto* cached_snapshot=m_feedback_snapshots.find(vram_texture))
                {
                    get_current_resource_storage().trace.note("FeedbackSnapshotReuse",reinterpret_cast<std::uintptr_t>(vram_texture),reinterpret_cast<std::uintptr_t>(cached_snapshot));
                    vram_texture=cached_snapshot;
                }
                else
                {
				// Sampling a currently writable attachment needs a snapshot, not
				// simultaneous SRV/RTV binding of the same subresource.
				const auto original=vram_texture;
				ComPtr<ID3D12Resource> snapshot=m_feedback_snapshots.recycle(original);
				auto desc = vram_texture->GetDesc();
				desc.Flags = D3D12_RESOURCE_FLAG_NONE;
                if(snapshot)
                {
                    d3d12::barriers::record(command_list,1,d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(snapshot.Get(),D3D12_RESOURCE_STATE_GENERIC_READ,D3D12_RESOURCE_STATE_COPY_DEST)));
                    get_current_resource_storage().trace.note("FeedbackSnapshotRecycle",reinterpret_cast<std::uintptr_t>(original),reinterpret_cast<std::uintptr_t>(snapshot.Get()));
                }
                else
                {
				CHECK_HRESULT(m_device->CreateCommittedResource(
					d3d12::address_of(CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT)), D3D12_HEAP_FLAG_NONE,
					&desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(snapshot.GetAddressOf())));
                }
				const auto write_state = is_depth_stencil_texture ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
				d3d12::barriers::record(command_list,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(vram_texture, write_state, D3D12_RESOURCE_STATE_COPY_SOURCE)));
				get_current_resource_storage().trace.note("CopyResource.feedback",reinterpret_cast<std::uintptr_t>(vram_texture),reinterpret_cast<std::uintptr_t>(snapshot.Get()),static_cast<unsigned>(write_state),static_cast<unsigned>(desc.Format));
				command_list->CopyResource(snapshot.Get(), vram_texture);
				d3d12::barriers::record(command_list,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(vram_texture, D3D12_RESOURCE_STATE_COPY_SOURCE, write_state)));
				d3d12::barriers::record(command_list,1, d3d12::address_of(CD3DX12_RESOURCE_BARRIER::Transition(snapshot.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_GENERIC_READ)));
                m_feedback_snapshots.store(original,snapshot.Get());
				vram_texture = snapshot.Get();
				get_current_resource_storage().dirty_textures.push_back(std::move(snapshot));
                }
			}
		}
		if (is_render_target && format == CELL_GCM_TEXTURE_Y16_X16_FLOAT &&
			(vram_texture->GetDesc().Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
			 vram_texture->GetDesc().Format == DXGI_FORMAT_B8G8R8A8_UNORM))
		{
            vram_texture = convert_alias(D3D12_RESOURCE_STATE_GENERIC_READ, d3d12::format_alias::rgba8_to_xy16f);
		}
        mark(d3d12::profile::texture_alias);
		shared_resource_view_desc.Format = get_texture_format(format);

		bool requires_remap = false;
		std::array<INT, 4> channel_mapping = {};

		switch (format)
		{
		default:
			rsx_log.error("Unimplemented mapping for texture format: 0x%x", format);
			break;
		
		case CELL_GCM_TEXTURE_COMPRESSED_DXT1:
		case CELL_GCM_TEXTURE_COMPRESSED_DXT23:
		case CELL_GCM_TEXTURE_COMPRESSED_DXT45:
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			break;
		case CELL_GCM_TEXTURE_DEPTH24_D8:
		case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
		case CELL_GCM_TEXTURE_DEPTH16:
		case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0,0,0,0);
			break;
		case CELL_GCM_TEXTURE_X32_FLOAT:
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0,0,0,0);
			break;
		case CELL_GCM_TEXTURE_W16_Z16_Y16_X16_FLOAT:
		case CELL_GCM_TEXTURE_W32_Z32_Y32_X32_FLOAT:
		case CELL_GCM_TEXTURE_R5G5B5A1:
		case CELL_GCM_TEXTURE_A1R5G5B5:
		case CELL_GCM_TEXTURE_A4R4G4B4:
		case CELL_GCM_TEXTURE_R5G6B5:
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			break;

		case CELL_GCM_TEXTURE_D1R5G5B5:
            shared_resource_view_desc.Shader4ComponentMapping=get_portable_texture_mapping(format);
            break;

		case CELL_GCM_TEXTURE_B8:
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
			break;

        case CELL_GCM_TEXTURE_G8B8:
        {
            if(!is_render_target||vram_texture->GetDesc().Format==DXGI_FORMAT_R8G8_UNORM)
            {
                shared_resource_view_desc.Shader4ComponentMapping=get_portable_texture_mapping(format);
                break;
            }
			u8 remap_a = textures[i].remap() & 0x3;
			u8 remap_r = (textures[i].remap() >> 2) & 0x3;
			u8 remap_g = (textures[i].remap() >> 4) & 0x3;
			u8 remap_b = (textures[i].remap() >> 6) & 0x3;

			if (is_render_target)
			{
				// ARGB format
				// Data comes from RTT, stored as RGBA already
				const int RemapValue[4] =
				{
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2
				};

				channel_mapping = { RemapValue[remap_r], RemapValue[remap_g], RemapValue[remap_b], RemapValue[remap_a] };
				requires_remap = true;
			}
			else
			{
				// ARGB format
				// Data comes from RSX mem, stored as ARGB already
				const int RemapValue[4] =
				{
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1
				};

				channel_mapping = { RemapValue[remap_r], RemapValue[remap_g], RemapValue[remap_b], RemapValue[remap_a] };
				requires_remap = true;
			}

			break;
		}

		case CELL_GCM_TEXTURE_R6G5B5: // TODO: Remap it to another format here, so it's not glitched out
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2,
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);
			break;

		case CELL_GCM_TEXTURE_X16:
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0);
			break;

        case CELL_GCM_TEXTURE_Y16_X16:
        case CELL_GCM_TEXTURE_COMPRESSED_HILO8:
        case CELL_GCM_TEXTURE_COMPRESSED_HILO_S8:
            shared_resource_view_desc.Shader4ComponentMapping=get_portable_texture_mapping(format);
            break;

		case CELL_GCM_TEXTURE_Y16_X16_FLOAT:
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
				D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1);
			break;

        case CELL_GCM_TEXTURE_COMPRESSED_B8R8_G8R8:
        case CELL_GCM_TEXTURE_COMPRESSED_R8B8_R8G8:
            // Common uploader already produces canonical BGRA8, including alpha.
            shared_resource_view_desc.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            break;

		case CELL_GCM_TEXTURE_D8R8G8B8:	
			shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
				is_render_target ? 0 : 2,
				1,
				is_render_target ? 2 : 0,
				D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
			break;
			
		case CELL_GCM_TEXTURE_A8R8G8B8:
		{
			u8 remap_a = textures[i].remap() & 0x3;
			u8 remap_r = (textures[i].remap() >> 2) & 0x3;
			u8 remap_g = (textures[i].remap() >> 4) & 0x3;
			u8 remap_b = (textures[i].remap() >> 6) & 0x3;

			if (is_render_target)
			{
				// ARGB format
				// Data comes from RTT, stored as RGBA already
				const int RemapValue[4] =
				{
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2
				};

				channel_mapping = { RemapValue[remap_r], RemapValue[remap_g], RemapValue[remap_b], RemapValue[remap_a] };
				requires_remap = true;
			}
			else if (is_depth_stencil_texture)
			{
				shared_resource_view_desc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
				shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0);
			}
			else
			{
				// ARGB format
				// The shared uploader swaps each 32-bit ARGB guest word to host
				// byte order. An RGBA8 view therefore sees B,G,R,A, not A,R,G,B.
				const int RemapValue[4] =
				{
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
					D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0
				};

				channel_mapping = { RemapValue[remap_r], RemapValue[remap_g], RemapValue[remap_b], RemapValue[remap_a] };
				requires_remap = true;
			}

			break;
		}
		}

		if (!requires_remap)
		{
			const auto decoded = textures[i].decoded_remap();
			shared_resource_view_desc.Shader4ComponentMapping = d3d12::compose_texture_remap(
				shared_resource_view_desc.Shader4ComponentMapping, decoded.channel_map, decoded.control_map);
		}
		if (requires_remap)
		{
			auto decoded_remap = textures[i].decoded_remap();
			u8 remapped_inputs[] = { decoded_remap.control_map[1], decoded_remap.control_map[2], decoded_remap.control_map[3], decoded_remap.control_map[0] };

			for (u8 channel = 0; channel < 4; channel++)
			{
				switch (remapped_inputs[channel])
				{
				default:
				case CELL_GCM_TEXTURE_REMAP_REMAP:
					break;
				case CELL_GCM_TEXTURE_REMAP_ONE:
					channel_mapping[channel] = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
					break;
				case CELL_GCM_TEXTURE_REMAP_ZERO:
					channel_mapping[channel] = D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
				}
			}

			shared_resource_view_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
				channel_mapping[0],
				channel_mapping[1],
				channel_mapping[2],
				channel_mapping[3]);
		}

		if (is_render_target || is_depth_stencil_texture)
		{
			ensure(shared_resource_view_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D,
				"D3D12 surface aliases require a 2D sampler");
			shared_resource_view_desc.Texture2D.MipLevels = 1;
			shared_resource_view_desc.Format = vram_texture->GetDesc().Format;
			if (is_depth_stencil_texture)
			{
				switch (shared_resource_view_desc.Format)
				{
				case DXGI_FORMAT_R16_TYPELESS: shared_resource_view_desc.Format = DXGI_FORMAT_R16_UNORM; break;
				case DXGI_FORMAT_R24G8_TYPELESS: shared_resource_view_desc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; break;
				case DXGI_FORMAT_R32_TYPELESS: shared_resource_view_desc.Format = DXGI_FORMAT_R32_FLOAT; break;
				case DXGI_FORMAT_R32_FLOAT: break;
				case DXGI_FORMAT_R32G8X24_TYPELESS: shared_resource_view_desc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; break;
				default: fmt::throw_exception("Unsupported D3D12 depth surface alias");
				}
			}
		}
		get_current_resource_storage().recorded_objects.hold(m_device.Get(), vram_texture);

        mark(d3d12::profile::texture_view);
        // CPU writes still revalidate texture contents above. Only the sampler
        // depends on both guest registers and the live menu overrides.
        auto& binding=m_cpu_texture_bindings[slot];
        const bool same_overrides=binding.anisotropy_override==g_cfg.video.anisotropic_level_override.get()&&
            binding.lod_bias_override==g_cfg.video.texture_lod_bias.get()&&binding.strict_rendering==!!g_cfg.video.strict_rendering_mode;
        auto sampler = !registers_dirty&&guest_sampler[slot]&&binding.sampler_valid&&same_overrides
            ? binding.sampler : get_sampler_desc(textures[i]);
        guest_sampler[slot]=true;
        binding.sampler_registers_dirty=false;
		if constexpr (std::is_same_v<Texture, rsx::fragment_texture>)
		{
			if (g_cfg.video.log_programs)
			{
				if (textures[i].get_extended_texture_dimension()==rsx::texture_dimension_extended::texture_dimension_cubemap)
				{
					auto& probe=d3d12::diagnostic_cube_capture();
					if (probe.active && probe.images.size()<8 && std::none_of(probe.images.begin(),probe.images.end(),[&](const auto& image){return image.resource.Get()==vram_texture;}))
					{
						d3d12::captured_cube image;image.resource=vram_texture;
						image.shader=m_current_fragment_shader->id;image.unit=u32(i);image.mapping=shared_resource_view_desc.Shader4ComponentMapping;
						probe.images.push_back(std::move(image));
					}
				}
				static std::vector<std::string> recorded;
				const auto control=m_ctx->program.fragment_program.texture_params[i].control;
				const auto details=fmt::format("fp=%u unit=%u guest=%x host=%u control=%x remap=%x mapping=%x two_sided=%u",
					m_current_fragment_shader->id,u32(i),u32(format),u32(shared_resource_view_desc.Format),
					control,textures[i].remap(),shared_resource_view_desc.Shader4ComponentMapping,m_ctx->program.fragment_program.two_sided_lighting);
				if (recorded.size()<512 && std::find(recorded.begin(),recorded.end(),details)==recorded.end())
				{
					recorded.push_back(details);
					rsx_log.notice("D3D12 material binding: %s",details);
				}
			}
		}
        bool comparison=false;
        if constexpr(std::is_same_v<Texture,rsx::fragment_texture>)comparison=bool(m_ctx->program.fragment_program.texture_state.shadow_textures&(1u<<i));
        sampler.Filter=d3d12::configure_sampler_comparison(sampler.Filter,comparison);
        mark(d3d12::profile::texture_sampler);
		write_texture_binding(slot,vram_texture,shared_resource_view_desc,sampler,view_handle,sampler_handle);
        mark(d3d12::profile::texture_binding);
	}
}
void D3D12GSRender::upload_textures(ID3D12GraphicsCommandList* command_list, size_t texture_count)
{
	upload_texture_bank(command_list, texture_count, m_ctx->register_state->fragment_textures.data(),
		m_current_texture_descriptors.Get(), m_current_sampler_descriptors.Get());
}

void D3D12GSRender::upload_vertex_textures(ID3D12GraphicsCommandList* command_list)
{
	upload_texture_bank(command_list, 4, m_ctx->register_state->vertex_textures.data(),
		m_current_vertex_texture_descriptors.Get(), m_current_vertex_sampler_descriptors.Get());
}
#endif
