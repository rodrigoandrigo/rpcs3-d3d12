#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12GSRender.h"
#include "../rsx_methods.h"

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
    m_targets_bound = false;
    m_targets_dirty = true;
    m_current_vertex_shader = nullptr;
    m_current_fragment_shader = nullptr;
}

void D3D12GSRender::on_release_context_resources(rsx::context* ctx)
{
    if (ctx == m_ctx) on_unbind_context(ctx);
}
