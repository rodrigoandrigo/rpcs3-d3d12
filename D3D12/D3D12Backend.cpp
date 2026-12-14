#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12GSRender.h"
#include "../rsx_methods.h"
#include "../Common/texture_cache_blit_helpers.h"

bool D3D12GSRender::on_framebuffer_bound(const rsx::framebuffer_layout& layout)
{
    m_targets_dirty |= !layout.ignore_change || !m_targets_bound;
    prepare_render_targets(get_current_resource_storage().command_list.Get());
    return m_targets_bound;
}

void D3D12GSRender::clear()
{
    const auto& clear = m_ctx->draw_state.clear;
    const u32 mask = clear.mask;
    clear_surface(mask);
}

void D3D12GSRender::on_unbind_context(rsx::context*)
{
    // Commit the old context before its registers/layout stop being current.
    while (!m_watched_surfaces.empty())
        synchronize_surface_memory(m_watched_surfaces.begin()->second.address, 1, true);
    m_targets_bound = false;
    m_targets_dirty = true;
}

void D3D12GSRender::on_bind_context(rsx::context*)
{
    // Descriptor metadata belongs to the bound RSX register context.
    for (auto& descriptor : m_fs_sampler_descriptors) descriptor.reset();
    for (auto& descriptor : m_vs_sampler_descriptors) descriptor.reset();
    for (auto& binding : m_cpu_texture_bindings) binding.sampler_registers_dirty = true;
    m_targets_bound = false;
    m_targets_dirty = true;
    m_current_vertex_shader = nullptr;
    m_current_fragment_shader = nullptr;
}

void D3D12GSRender::on_release_context_resources(rsx::context* ctx)
{
    if (ctx == m_ctx) on_unbind_context(ctx);
    if(m_active_query && m_active_query->ctx_id==ctx->id())m_active_query=nullptr;
    for(auto it=m_queries.begin();it!=m_queries.end();)
        if(u32(it->first>>32)==ctx->id())it=m_queries.erase(it);else ++it;
}


void D3D12GSRender::begin_occlusion_query(rsx::reports::occlusion_query_info* query)
{
    if(m_active_query && m_active_query->orphaned)discard_occlusion_query(m_active_query);
    ensure(!m_active_query);
    m_queries[query_key(query)]={};query->result=0;m_active_query=query;
    ++d3d12::runtime::occlusion_queries;
}
void D3D12GSRender::end_occlusion_query(rsx::reports::occlusion_query_info* query)
{
    ensure(m_active_query==query);m_active_query=nullptr;
}
bool D3D12GSRender::check_occlusion_query_status(rsx::reports::occlusion_query_info* query)
{
    auto found=m_queries.find(query_key(query));
    if(found==m_queries.end() || found->second.complete)return true;
    if(std::any_of(found->second.samples.begin(),found->second.samples.end(),[](const auto& t){return !t->fence;}))
        on_semaphore_acquire_wait();
    return std::all_of(found->second.samples.begin(),found->second.samples.end(),[&](const auto& t){return m_query_pool.ready(t);});
}
void D3D12GSRender::get_occlusion_query_result(rsx::reports::occlusion_query_info* query)
{
    auto found=m_queries.find(query_key(query));
    ensure(found!=m_queries.end());auto& group=found->second;
    if(group.complete){query->result=group.result;return;}
    if(!check_occlusion_query_status(query))for(const auto& t:group.samples)m_query_pool.wait(t);
    u64 result=0;for(const auto& t:group.samples)result+=m_query_pool.read(t);
    query->result=group.result=static_cast<u32>(std::min<u64>(result,0xfffffffeu));group.complete=true;group.samples.clear();
    ++d3d12::runtime::occlusion_results;
    if(!query->result)++d3d12::runtime::occlusion_zero_results;
}
void D3D12GSRender::discard_occlusion_query(rsx::reports::occlusion_query_info* query)
{
    if(m_active_query==query)m_active_query=nullptr;
    m_queries.erase(query_key(query));
}

bool D3D12GSRender::can_accelerate_scaled_image(const rsx::blit_src_info& src,const rsx::blit_dst_info& dst,bool linear)
{
    // Only preflight runs outside guest reservations. Finish queued CPU leases
    // and retire stale cache ranges before deciding that GPU data is current.
    process_surface_requests();apply_surface_invalidations();
    return can_blit_cached(src,dst,linear);
}
bool D3D12GSRender::can_blit_cached(const rsx::blit_src_info& src,const rsx::blit_dst_info& dst,bool) const
{
    if(dst.swizzled || dst.scale_x<=0 || dst.scale_y<=0 || !src.width || !src.height || !dst.width || !dst.height || !dst.clip_width || !dst.clip_height)return false;
    auto* source=m_rtts.get_texture_from_render_target_if_applicable(src.rsx_address);
    auto* destination=m_rtts.get_texture_from_render_target_if_applicable(dst.rsx_address);
    if(!source || !destination)return false;
    const auto si=m_watched_surfaces.find((1ull<<63)|reinterpret_cast<u64>(source));
    const auto di=m_watched_surfaces.find((1ull<<63)|reinterpret_cast<u64>(destination));
    if(si==m_watched_surfaces.end() || di==m_watched_surfaces.end())return false;
    if(si->second.pitch!=src.pitch || di->second.pitch!=dst.pitch || si->second.is_depth || di->second.is_depth)return false;
    const auto compatible=[](const auto& record,unsigned bpp)
    {
        return bpp==4 ? record.color==rsx::surface_color_format::a8r8g8b8 : bpp==2 && record.color==rsx::surface_color_format::r5g6b5;
    };
    if(!compatible(si->second,src.bpp) || !compatible(di->second,dst.bpp))return false;
    const auto sd=source->GetDesc(),dd=destination->GetDesc();
    if(sd.SampleDesc.Count!=1 || dd.SampleDesc.Count!=1)return false;
    const auto sg=d3d12::guest_size(source),dg=d3d12::guest_size(destination);
    if(u32(src.offset_x)+src.width>sg.width || u32(src.offset_y)+src.height>sg.height ||
       u32(dst.offset_x)+dst.width>dg.width || u32(dst.offset_y)+dst.height>dg.height ||
       u32(dst.clip_x)+dst.clip_width>dst.width || u32(dst.clip_y)+dst.clip_height>dst.height)return false;
    const bool copy=src.width==dst.width && src.height==dst.height;
    const auto transfer=rsx::blit_engine_helpers::configure_transfer_mode(src,dst,true,copy,src.bpp!=dst.bpp,false,false,
        src.width,src.height,dst.width,dst.height,dst.rsx_address);
    return !transfer.fall_back_to_cpu && !transfer.discard_dst_render_target;
}
bool D3D12GSRender::scaled_image_from_memory(const rsx::blit_src_info& src,const rsx::blit_dst_info& dst,bool linear)
{
    ++d3d12::runtime::blit_attempts;
    if(!can_blit_cached(src,dst,linear)){++d3d12::runtime::blit_cpu_fallbacks;return false;}
    auto* source=m_rtts.get_texture_from_render_target_if_applicable(src.rsx_address);
    auto* destination=m_rtts.get_texture_from_render_target_if_applicable(dst.rsx_address);
    auto& record=m_watched_surfaces.at((1ull<<63)|reinterpret_cast<u64>(destination));
    const auto state=[&](ID3D12Resource* r)
    {
        for(const auto& target:m_rtts.m_bound_render_targets)if(target.second==r)return D3D12_RESOURCE_STATE_RENDER_TARGET;
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    };
    const auto sg=d3d12::guest_size(source),dg=d3d12::guest_size(destination);
    const auto sd=source->GetDesc(),dd=destination->GetDesc();
    const float sx=float(sd.Width)/sg.width,sy=float(sd.Height)/sg.height,dx=float(dd.Width)/dg.width,dy=float(dd.Height)/dg.height;
    d3d12::blit_rect sr{src.offset_x*sx,src.offset_y*sy,src.width*sx,src.height*sy};
    d3d12::blit_rect dr{dst.offset_x*dx,dst.offset_y*dy,dst.width*dx,dst.height*dy};
    const D3D12_RECT guest_clip{LONG(dst.offset_x+dst.clip_x),LONG(dst.offset_y+dst.clip_y),LONG(dst.offset_x+dst.clip_x+dst.clip_width),LONG(dst.offset_y+dst.clip_y+dst.clip_height)};
    const auto clip=d3d12::scaled_rect(guest_clip,dg,{UINT(dd.Width),dd.Height});
    auto& storage=get_current_resource_storage();
    storage.temporary_passes.push_back(d3d12::gpu_blit(m_device.Get(),storage.command_list.Get(),source,destination,state(source),state(destination),sr,dr,clip,linear,m_blit_pipelines));
    storage.pending_gpu_work=true;
    const u32 length=record.pitch*dg.height;
    m_texture_cache.invalidate_range(record.address,length);
    record.dirty=true;m_guest_pages.set((1ull<<63)|reinterpret_cast<u64>(destination),record.address,length,d3d12::guest_protection::inaccessible,true);
    m_feedback_snapshots.invalidate(destination);m_depth_aliases.invalidate(destination);m_half_aliases.invalidate(destination);m_volume_aliases.invalidate(destination);
    m_targets_dirty=true;m_targets_bound=false;
    m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty;
    ++d3d12::runtime::blit_cache_hits;
    return true;
}
