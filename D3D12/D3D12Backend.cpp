#include "stdafx.h"
#include "stdafx_d3d12.h"
#include "D3D12GSRender.h"
#include "D3D12TileTransfer.h"
#include "Emu/RSX/Core/RSXReservationLock.hpp"
#include "Emu/RSX/Utils/image_utils.hpp"

#include <cmath>
#include "../rsx_methods.h"
#include "../Common/texture_cache_blit_helpers.h"
#include <cstdlib>

std::unique_ptr<rsx::context_resources> D3D12GSRender::create_context_resources(rsx::context* ctx)
{
    auto owner = std::make_unique<d3d12::context_resources>();
    owner->surfaces.init(m_device.Get());
    std::unique_lock lock(m_context_cache_mutex);
    if (m_next_texture_namespace == 0x7fffffffu)
        fmt::throw_exception("D3D12 context protection namespace exhausted");
    owner->textures.attach_guest_pages(m_guest_pages, ++m_next_texture_namespace);
    const auto [_, inserted] = m_context_caches.emplace(ctx, owner.get());
    ensure(inserted);
    return owner;
}

bool D3D12GSRender::invalidate_context_textures(u32 address, u32 length)
{
    std::shared_lock lock(m_context_cache_mutex);
    bool handled = false;
    for (const auto& [_, owner] : m_context_caches)
        handled |= owner->textures.invalidate_range(address, length);
    return handled;
}

void D3D12GSRender::invalidate_context_surfaces(u32 address, u32 length)
{
    std::unique_lock lock(m_context_cache_mutex);
    const auto preserve = tiled_attachment_images();
    for (const auto& [ctx, owner] : m_context_caches)
        if (owner->surfaces.invalidate_memory_range(address, length, preserve))
            ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
                rsx::pipeline_state::vertex_program_state_dirty | rsx::pipeline_state::fragment_program_state_dirty;
}

bool D3D12GSRender::invalidate_watched_attachment(const watched_surface& watch)
{
    std::unique_lock lock(m_context_cache_mutex);
    const auto owner = m_context_caches.find(watch.owner);
    if (owner == m_context_caches.end() ||
        !owner->second->surfaces.invalidate_attachment(watch.address, watch.resource.Get(), watch.is_depth))
        return false;
    owner->first->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
        rsx::pipeline_state::vertex_program_state_dirty | rsx::pipeline_state::fragment_program_state_dirty;
    return true;
}

void D3D12GSRender::collect_retired_surfaces(resource_storage& retiring_slot)
{
    // Transfer to the slot that owns the actual batch (not the latest
    // completed fence). Capacity reclaim submits that batch before waiting;
    // flip fences it after submission. A detached context need not rebind.
    std::unique_lock lock(m_context_cache_mutex);
    auto& retire = retiring_slot.retired_surfaces;
    for (const auto& entry : m_context_caches)
        retire.splice(retire.end(), entry.second->surfaces.invalidated_resources);
}

void D3D12GSRender::trim_context_textures(bool all_contexts)
{
    std::shared_lock lock(m_context_cache_mutex);
    if (m_context_caches.empty())
        return;
    const u64 budget = (512ull * 1024 * 1024) / m_context_caches.size();
    if (!all_contexts)
    {
        texture_cache().trim_to_budget(budget);
        return;
    }
    for (const auto& [_, owner] : m_context_caches)
        owner->textures.trim_to_budget(budget);
}

u64 D3D12GSRender::texture_cache_owned_bytes()
{
    std::shared_lock lock(m_context_cache_mutex);
    u64 bytes = 0;
    for (const auto& [_, owner] : m_context_caches)
        bytes += owner->textures.owned_bytes();
    return bytes;
}

bool D3D12GSRender::on_framebuffer_bound(const rsx::framebuffer_layout& layout)
{
    flush_deferred_blits();
    m_targets_dirty |= !layout.ignore_change || !m_targets_bound;
    const auto operation = m_ctx->fb.current_context;
    if (operation == rsx::context_draw && should_defer_tiled_draw())
    {
        // A skipped draw never calls end_draw. Do not acquire a tiled
        // watch until emit_draw has the final clause and shader metadata.
        ensure(!has_tiled_attachment());
        m_targets_bound = false;
        m_targets_dirty = true;
        return true;
    }
    if ((operation == rsx::context_clear_depth &&
        eligible_tiled_integer_msaa_guest_clear(m_ctx->draw_state.clear.mask & 0xf3u)) ||
        (operation == rsx::context_clear_all && eligible_tiled_paired_msaa_guest_clear()))
    {
        // The guest clear requires no native DSV. Defer binding so
        // the generic path cannot reject or import this tiled layout first.
        m_targets_dirty = true;
        return true;
    }
    if ((operation == rsx::context_clear_color &&
        (guarded_main_linear_color_enabled(operation) ||
         std::any_of(m_ctx->fb.memory_sources.color.begin(), m_ctx->fb.memory_sources.color.end(),
             [](const auto& source) { return source.is_local_for(source.ea); })) &&
        eligible_tiled_color_slot(d3d12::resolution_policy(), operation)) ||
        (operation == rsx::context_clear_depth && eligible_tiled_integer_depth(d3d12::resolution_policy(), operation)) ||
        (operation == rsx::context_clear_all && eligible_tiled_color_depth_pair(d3d12::resolution_policy(), operation)))
    {
        // Claim tiled clear attachments only when clear_surface runs.
        ensure(!has_tiled_attachment());
        m_targets_bound = false;
        m_targets_dirty = true;
        return true;
    }
    prepare_render_targets(get_current_resource_storage().command_list.Get(), false,
        (operation == rsx::context_clear_color || operation == rsx::context_clear_depth)
            ? std::optional{operation} : std::nullopt);
    return m_targets_bound;
}

void D3D12GSRender::clear()
{
    const auto& clear = m_ctx->draw_state.clear;
    const u32 mask = clear.mask;
    clear_surface(mask);
}

void D3D12GSRender::on_unbind_context(rsx::context* ctx)
{
    // A removed device cannot preserve its GPU-local history. Drop the
    // affected protections rather than asking the dead queue for readback.
    const bool device_lost = check_device_status() == rsx::device_status::lost;
    if (device_lost)
    {
        m_deferred_blits.abandon();
        m_guest_pages.clear();
        m_watched_surfaces.clear();
        m_watched_surface_ranges.clear();
        m_tiled_attachment_keys = {};
    }
    else if (has_tiled_attachment() && !flush_and_retire_tiled_attachment())
        fmt::throw_exception("D3D12 could not retire tiled color on context switch");

    if(!device_lost)flush_deferred_blits();

    if (!device_lost && m_lazy_context_surfaces && ctx && ctx->resources)
    {
        auto& storage = get_current_resource_storage();
        auto& surfaces = static_cast<d3d12::context_resources&>(*ctx->resources).surfaces;
        retire_transient_color_views(surfaces);
        const bool has_bindings = surfaces.m_bound_depth_stencil.second ||
            std::any_of(surfaces.m_bound_render_targets.begin(), surfaces.m_bound_render_targets.end(),
                [](const auto& binding) { return binding.second != nullptr; });
        if (has_bindings)
        {
            for (const auto& target : surfaces.m_bound_render_targets)
                storage.recorded_objects.hold(m_device.Get(), target.second);
            storage.recorded_objects.hold(m_device.Get(), surfaces.m_bound_depth_stencil.second);
            surfaces.detach_bindings(storage.command_list.Get());
            storage.pending_gpu_work = true;
        }
    }
    else if (!device_lost)
    {
        // Conservative rollback: commit every watched surface on a switch.
        while (!m_watched_surfaces.empty())
            synchronize_surface_memory(m_watched_surfaces.begin()->second.address, 1, true);
    }
    m_targets_bound = false;
    m_targets_dirty = true;
}

void D3D12GSRender::on_bind_context(rsx::context* ctx)
{
    // Avoid extra per-read watch scans on the common single-context path.
    m_has_detached_dirty_surfaces = m_lazy_context_surfaces &&
        std::any_of(m_watched_surfaces.begin(), m_watched_surfaces.end(), [ctx](const auto& watched)
        {
            return watched.second.owner != ctx && watched.second.needs_writeback();
        });
    // Descriptor metadata belongs to the bound RSX register context.
    for (auto& descriptor : m_fs_sampler_descriptors) descriptor.reset();
    for (auto& descriptor : m_vs_sampler_descriptors) descriptor.reset();
    for (auto& binding : m_cpu_texture_bindings) binding = {};
    trim_context_textures(true);
    m_targets_bound = false;
    m_targets_dirty = true;
    m_current_vertex_shader = nullptr;
    m_current_fragment_shader = nullptr;
}

void D3D12GSRender::on_release_context_resources(rsx::context* ctx)
{
    if (ctx == m_ctx) on_unbind_context(ctx);
    if (m_lazy_context_surfaces && check_device_status() != rsx::device_status::lost)
        retire_context_surfaces(ctx);
    {
        std::unique_lock lock(m_context_cache_mutex);
        if (const auto owner = m_context_caches.find(ctx); owner != m_context_caches.end())
        {
            owner->second->textures.unprotect_all();
            auto& retired = get_current_resource_storage().retired_surfaces;
            retired.splice(retired.end(), owner->second->surfaces.invalidated_resources);
            m_context_caches.erase(owner);
        }
    }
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

bool D3D12GSRender::native_view_is_stale(ID3D12Resource* image) const
{
    const auto found = m_watched_surfaces.find((1ull << 63) | reinterpret_cast<u64>(image));
    return found != m_watched_surfaces.end() && found->second.blit_view_stale;
}

void D3D12GSRender::note_blit_view_stale(u64 key)
{
    auto& record = m_watched_surfaces.at(key);
    record.blit_view_stale = true;
    m_scene_capture.invalidate_if_pinned(record.resource.Get());
    // A bound source still needs replacement if the layout has
    // not changed. Leave the recorded resource and pending writes
    // alone here; framebuffer preparation owns retirement.
    record.owner->graphics_state |= rsx::pipeline_state::rtt_config_dirty |
        rsx::pipeline_state::vertex_program_state_dirty | rsx::pipeline_state::fragment_program_state_dirty;
    if (record.owner == m_ctx)
        m_targets_dirty = true;
}

namespace
{
    bool main_blit_dma(u32 dma)
    {
        return dma == CELL_GCM_LOCATION_MAIN || dma == CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER;
    }

    bool local_blit_dma(u32 dma)
    {
        return dma == CELL_GCM_LOCATION_LOCAL || dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER;
    }

    // Checking both identities covers a noncontiguous IO tile whose
    // effective-address projection alone would miss the touched pages.
    template <typename Endpoint>
    bool reaches_main_tile(const rsx::fw_device_state& fw, const Endpoint& endpoint, u32 height,
        u32 clip_x = 0, u32 clip_y = 0, u32 clip_width = 0, u32 clip_height = 0)
    {
        if (!main_blit_dma(endpoint.dma) || !endpoint.pitch || !height)
            return false;
        const u64 delta = u64(endpoint.offset_y) * endpoint.pitch + u64(endpoint.offset_x) * endpoint.bpp;
        const u64 span = u64(endpoint.pitch) * height;
        const u64 clipped_delta = delta + u64(clip_y) * endpoint.pitch + u64(clip_x) * endpoint.bpp;
        const u64 clipped_span = clip_width && clip_height
            ? u64(clip_height - 1) * endpoint.pitch + u64(clip_width) * endpoint.bpp : 0;
        const auto overlaps = [&](u64 base, u64 length, bool io)
        {
            if (!length || length > UINT32_MAX || base + length > (1ull << 32))
                return false;
            const auto range = utils::address_range32::start_length(static_cast<u32>(base), static_cast<u32>(length));
            return io ? fw.overlaps_main_io_tile(range) : fw.overlaps_main_memory_tile(range);
        };
        const auto reaches = [&](u32 base, bool io)
        {
            return overlaps(base, span, io) || overlaps(u64(base) + delta, span, io) ||
                overlaps(u64(base) + clipped_delta, clipped_span, io);
        };
        return (endpoint.dma_offset != umax && reaches(endpoint.dma_offset, true)) ||
            reaches(endpoint.rsx_address, false);
    }

    struct exact_blit_endpoint
    {
        rsx::surface_row_span rows;
        u32 address;
        u32 io_offset;
    };

    // Keep the DMA and EA origins paired; the tile planner must prove
    // that they still name the same live bytes. Never wrap at a pitch,
    // slide into another page by u32 overflow, or trust decoded pointers.
    template <typename Endpoint>
    std::optional<exact_blit_endpoint> exact_blit_subregion(const Endpoint& endpoint,
        u32 x, u32 y, u32 width, u32 height)
    {
        const u64 begin_x = (u64(endpoint.offset_x) + x) * endpoint.bpp;
        const u64 row_bytes = u64(width) * endpoint.bpp;
        if (endpoint.dma_offset == umax || !row_bytes || begin_x + row_bytes > endpoint.pitch)
            return {};
        const rsx::surface_row_span rows{endpoint.pitch, static_cast<u32>(row_bytes), height};
        const u64 bytes = rows.occupied_bytes();
        const u64 delta = (u64(endpoint.offset_y) + y) * endpoint.pitch + begin_x;
        const u64 address = u64(endpoint.rsx_address) + delta;
        const u64 io_offset = u64(endpoint.dma_offset) + delta;
        if (!rows.valid() || bytes > UINT32_MAX ||
            address + bytes > (1ull << 32) || io_offset + bytes > (1ull << 32))
            return {};
        return exact_blit_endpoint{rows, static_cast<u32>(address), static_cast<u32>(io_offset)};
    }

    constexpr u64 max_blit_reservation_span = 32ull * 1024 * 1024;

    bool gather_private_blit_tile(const vm::mapped_range_pin& pin,
        const rsx::fw_device_state::tile_mapping_read_guard& mapping,
        const d3d12::tile_transfer_plan& plan, const d3d12::guest_pages::range& range,
        std::span<std::byte> dense)
    {
        return d3d12::pinned_private_guest_backing(pin, range) && d3d12::gather_tile_transfer(pin, mapping, plan, dense);
    }
}

bool D3D12GSRender::try_tiled_image_copy(const rsx::blit_src_info& src, const rsx::blit_dst_info& dst)
{
    flush_deferred_blits();
    static const bool enabled = []
    {
        const auto* value = std::getenv("RSX_D3D12_TILED_COPY");
        return value && value[0] == '1' && !value[1];
    }();
    if (!enabled)
        return false;
    auto& fw = *m_ctx->rsxthr;
    const bool src_tiled = reaches_main_tile(fw, src, src.height,
        dst.clip_x, dst.clip_y, dst.clip_width, dst.clip_height);
    const bool dst_tiled = reaches_main_tile(fw, dst, dst.clip_height);
    static const bool guarded_local_blit = []
    {
        const auto* value = std::getenv("RSX_D3D12_GUARDED_LOCAL_BLIT");
        return value && value[0] == '1' && !value[1];
    }();
    const bool local_pair = guarded_local_blit && local_blit_dma(src.dma) && local_blit_dma(dst.dma);
    if (!src_tiled && !dst_tiled && !local_pair)
        return false;

    // MAIN tile to/from CPU-transparent LOCAL or another MAIN.
    // Scaling/conversion uses one proven mapping per endpoint,
    // at least one tiled. Crop the transformed image before
    // publication; mirrors and swizzled destinations are excluded.
    // Never reinterpret a rejected tile linearly.
    const bool both_tiled = src_tiled && dst_tiled;
    const u32 other_dma = src_tiled ? dst.dma : src.dma;
    const bool other_main = main_blit_dma(other_dma);
    static const bool transparent_local = []
    {
        const auto* value = std::getenv("RSX_D3D12_TILED_COPY_LOCAL_TRANSPARENT");
        return value && value[0] == '1' && !value[1];
    }();
    static const bool adjacent_locally_tiled_endpoint = []
    {
        const auto* value = std::getenv("RSX_D3D12_TILED_COPY_LOCAL_TRANSPARENT_ADJACENT");
        return value && value[0] == '1' && !value[1];
    }();
    const auto proven_transparent_local = [&](const rsx::fw_device_state::tile_mapping_read_guard& mapping,
        const exact_blit_endpoint& ep, const utils::address_range32& range)
    {
        return transparent_local &&
            (mapping.matches_unowned_transparent_local_tile(ep.io_offset, range, ep.rows.pitch, ep.rows.row_bytes) ||
                (adjacent_locally_tiled_endpoint && mapping.matches_unowned_adjacent_transparent_local_tiles(
                    ep.io_offset, range, ep.rows.pitch, ep.rows.row_bytes)));
    };
    const bool source_argb = src.format == rsx::blit_engine::transfer_source_format::a8r8g8b8 && src.bpp == 4;
    const bool source_rgb565 = src.format == rsx::blit_engine::transfer_source_format::r5g6b5 && src.bpp == 2;
    const bool destination_argb = dst.format == rsx::blit_engine::transfer_destination_format::a8r8g8b8 && dst.bpp == 4;
    const bool destination_rgb565 = dst.format == rsx::blit_engine::transfer_destination_format::r5g6b5 && dst.bpp == 2;
    const bool converted = source_argb != destination_argb;
    const bool transform = converted || dst.scale_x != 1.f || dst.scale_y != 1.f;
    if ((!both_tiled && !other_main && !local_blit_dma(other_dma)) ||
        (!source_argb && !source_rgb565) || (!destination_argb && !destination_rgb565) || dst.swizzled)
        fmt::throw_exception("D3D12 tiled CPU copy requires supported linear-format color rectangles");
    if (transform)
    {
        const auto& regs = *m_ctx->register_state;
        constexpr u32 max_transform_extent = 2048;
        // A cropped output is supported only when common NV3089
        // would actually take its post-conversion clip branch.
        const bool partial_output = dst.clip_width != dst.width || dst.clip_height != dst.height;
        const bool common_clip = dst.clip_width != src.width || dst.clip_height != src.height ||
            dst.clip_x || dst.clip_y;
        if ((other_main && !g_cfg.core.rsx_accurate_res_access) ||
            !std::isfinite(dst.scale_x) || !std::isfinite(dst.scale_y) ||
            dst.scale_x <= 0.f || dst.scale_y <= 0.f ||
            (!converted && rsx::fcmp(dst.scale_x, 1.f) && rsx::fcmp(dst.scale_y, 1.f)) ||
            (partial_output && !common_clip) ||
            u32(dst.clip_x) + dst.clip_width > dst.width ||
            u32(dst.clip_y) + dst.clip_height > dst.height ||
            regs.blit_engine_output_width() != dst.width || regs.blit_engine_output_height() != dst.height ||
            src.width > max_transform_extent || src.height > max_transform_extent ||
            dst.width > max_transform_extent || dst.height > max_transform_extent ||
            std::ceil(static_cast<f32>(u32(dst.clip_y) + dst.clip_height) / dst.scale_y) != src.height)
            fmt::throw_exception("D3D12 tiled scaling/conversion requires a full input slice and a bounded output clip");
    }
    else if (u32(dst.clip_x) + dst.clip_width > src.width || u32(dst.clip_y) + dst.clip_height > src.height)
        fmt::throw_exception("D3D12 tiled CPU copy has an invalid source clip");

    // NV3089 clips from the unconverted source for an exact copy,
    // or from the scaler's temporary output for a transform. Neither
    // operation adds the clip origin to the guest destination.
    const auto source = transform ? exact_blit_subregion(src, 0, 0, src.width, src.height)
        : exact_blit_subregion(src, dst.clip_x, dst.clip_y, dst.clip_width, dst.clip_height);
    const auto destination = exact_blit_subregion(dst, 0, 0, dst.clip_width, dst.clip_height);
    if (!source || !destination)
        fmt::throw_exception("D3D12 tiled CPU copy extends past a row or guest address range");

    const u32 source_row_bytes = source->rows.row_bytes;
    const u32 destination_row_bytes = destination->rows.row_bytes;
    const u32 source_stage_pitch = transform ? (source_row_bytes + 63u) & ~63u : 0;
    const u32 stage_row_bytes = transform ? u32(dst.width) * dst.bpp : 0;
    const u32 destination_stage_pitch = transform ? (stage_row_bytes + 63u) & ~63u : 0;
    const usz clip_stage_offset = usz(dst.clip_y) * destination_stage_pitch + usz(dst.clip_x) * dst.bpp;
    // Keep SIMD padding private. Only active source bytes are staged
    // and only active output bytes can be published to guest memory.
    std::vector<u8> source_stage(transform ? usz(source_stage_pitch) * src.height + 64 : 0);
    std::vector<u8> destination_stage(transform ? usz(destination_stage_pitch) * dst.height + 64 : 0);
    const auto scale_snapshot = [&](const std::byte* input, u32 input_pitch)
    {
        for (u32 row = 0; row < src.height; ++row)
            std::memcpy(source_stage.data() + usz(row) * source_stage_pitch,
                input + usz(row) * input_pitch, source_row_bytes);
        const auto input_format = source_argb ? AV_PIX_FMT_ARGB : AV_PIX_FMT_RGB565BE;
        const auto output_format = destination_argb ? AV_PIX_FMT_ARGB : AV_PIX_FMT_RGB565BE;
        const bool interpolate = m_ctx->register_state->blit_engine_input_inter() == rsx::blit_engine::transfer_interpolator::foh;
        return rsx::try_convert_scale_image(destination_stage.data(), output_format, dst.width, dst.height, destination_stage_pitch,
            source_stage.data(), input_format, src.width, src.height, source_stage_pitch, src.height, interpolate);
    };
    const auto compact_scaled_output = [&](std::span<std::byte> output)
    {
        ensure(output.size() == destination->rows.packed_bytes());
        for (u32 row = 0; row < destination->rows.rows; ++row)
            std::memcpy(output.data() + usz(row) * destination_row_bytes,
                destination_stage.data() + clip_stage_offset + usz(row) * destination_stage_pitch, destination_row_bytes);
    };

    process_surface_requests();
    apply_surface_invalidations();
    if (local_pair)
    {
        static const bool adjacent_local_blit = []
        {
            const auto* value = std::getenv("RSX_D3D12_GUARDED_LOCAL_BLIT_ADJACENT");
            return value && value[0] == '1' && !value[1];
        }();
        const auto endpoint_ok = [&](const exact_blit_endpoint& ep)
        {
            return ep.address >= rsx::constants::local_mem_base &&
                u64(ep.address) + ep.rows.occupied_bytes() <= u64(rsx::constants::local_mem_base) + fw.local_mem_size &&
                m_guest_pages.surface_hits(ep.address, static_cast<u32>(ep.rows.occupied_bytes())).empty();
        };
        const auto src_span = static_cast<u32>(source->rows.occupied_bytes());
        const auto dst_span = static_cast<u32>(destination->rows.occupied_bytes());
        if (!fw.is_current_thread() || u64(src_span) + dst_span > max_blit_reservation_span ||
            !m_cpu_access_queue.can_read_protected_guest_baseline() || !endpoint_ok(*source) || !endpoint_ok(*destination))
            fmt::throw_exception("D3D12 guarded LOCAL blit requires private, unowned LOCAL endpoints");

        std::vector<std::byte> dense(destination->rows.packed_bytes());
        invalidate_context_textures(destination->address, dst_span);
        const bool copied = [&]
        {
            const vm::mapped_range_pin from(source->address, src_span, false);
            const vm::mapped_range_pin to(destination->address, dst_span, true);
            if (!d3d12::pinned_private_guest_backing(from, {source->address, src_span}) ||
                !d3d12::pinned_private_guest_backing(to, {destination->address, dst_span}))
                return false;

            const auto mapping = fw.read_tile_mapping();
            const auto current = [&](const exact_blit_endpoint& ep, u32 span)
            {
                const auto range = utils::address_range32::start_length(ep.address, span);
                return mapping.matches_unowned_linear_local_range(ep.io_offset, range) ||
                    mapping.matches_unowned_transparent_local_tile(ep.io_offset, range, ep.rows.pitch, ep.rows.row_bytes) ||
                    (adjacent_local_blit && mapping.matches_unowned_adjacent_transparent_local_tiles(
                        ep.io_offset, range, ep.rows.pitch, ep.rows.row_bytes));
            };
            if (!current(*source, src_span) || !current(*destination, dst_span))
                return false;

            const auto* input = vm::get_super_ptr<const std::byte>(source->address);
            if (transform)
            {
                if (!scale_snapshot(input, source->rows.pitch))
                    return false;
                compact_scaled_output(dense);
            }
            else
            {
                for (u32 row = 0; row < source->rows.rows; ++row)
                    std::memcpy(dense.data() + usz(row) * destination_row_bytes,
                        input + usz(row) * source->rows.pitch, destination_row_bytes);
            }

            // Finish the whole source snapshot and all host-write
            // preparation first, including when guest rectangles overlap.
            for (u32 row = 0; row < destination->rows.rows; ++row)
                if (!to.prepare_host_write(destination->address + row * destination->rows.pitch, destination_row_bytes))
                    return false;
            auto* output = vm::get_super_ptr<std::byte>(destination->address);
            for (u32 row = 0; row < destination->rows.rows; ++row)
                std::memcpy(output + usz(row) * destination->rows.pitch,
                    dense.data() + usz(row) * destination_row_bytes, destination_row_bytes);
            return true;
        }();
        if (!copied)
            fmt::throw_exception("D3D12 guarded LOCAL blit could not retain both mappings");
        return true;
    }
    if (both_tiled)
    {
        const auto from = d3d12::plan_tile_transfer(fw, source->io_offset, source->address, source->rows, src.bpp);
        const auto to = d3d12::plan_tile_transfer(fw, destination->io_offset, destination->address, destination->rows, dst.bpp);
        if (!from || !to)
        {
            static const bool adjacent_main_source = []
            {
                const auto* value = std::getenv("RSX_D3D12_TILED_COPY_ADJACENT_MAIN_SOURCE");
                return value && value[0] == '1' && !value[1];
            }();
            static const bool adjacent_main_destination = []
            {
                const auto* value = std::getenv("RSX_D3D12_TILED_COPY_ADJACENT_MAIN_DESTINATION");
                return value && value[0] == '1' && !value[1];
            }();
            static const bool disjoint_source = []
            {
                const auto* value = std::getenv("RSX_D3D12_TILED_COPY_DISJOINT_EA_MAIN_SOURCE");
                return value && value[0] == '1' && !value[1];
            }();
            static const bool disjoint_destination = []
            {
                const auto* value = std::getenv("RSX_D3D12_TILED_COPY_DISJOINT_EA_MAIN_DESTINATION");
                return value && value[0] == '1' && !value[1];
            }();
            if ((!from && !adjacent_main_source) || (!to && !adjacent_main_destination) ||
                !g_cfg.core.rsx_accurate_res_access || !fw.is_current_thread() ||
                !m_cpu_access_queue.can_read_protected_guest_baseline())
                fmt::throw_exception("D3D12 MAIN tiled batch copy needs enabled operands and accurate guest reservations");

            const auto from_batch = from ? std::nullopt : d3d12::plan_adjacent_tile_transfer(
                fw, source->io_offset, source->address, source->rows, src.bpp, disjoint_source);
            const auto to_batch = to ? std::nullopt : d3d12::plan_adjacent_tile_transfer(
                fw, destination->io_offset, destination->address, destination->rows, dst.bpp, disjoint_destination);
            if ((!from && !from_batch) || (!to && !to_batch) ||
                (!transform && source->rows.packed_bytes() != destination->rows.packed_bytes()))
                fmt::throw_exception("D3D12 MAIN tiled batch copy requires exact source and destination grids");

            const usz from_count = from ? 1 : from_batch->count;
            const usz to_count = to ? 1 : to_batch->count;
            rsx::main_reservation_spans ranges{};
            if (from_count + to_count > ranges.size())
                fmt::throw_exception("D3D12 MAIN tiled batch copy exceeds the combined tile budget");
            using plan_type = d3d12::tile_transfer_plan;
            std::array<const plan_type*, std::tuple_size_v<rsx::main_reservation_spans>> plans{};
            for (usz i = 0; i < from_count; ++i)
                plans[i] = from ? &*from : &*from_batch->parts[i];
            for (usz i = 0; i < to_count; ++i)
                plans[from_count + i] = to ? &*to : &*to_batch->parts[i];

            // Unlike the single-tile overlap path, distinct layouts
            // in a batch must not share physical memory or descriptor slots.
            auto full_layouts = ranges;
            for (usz i = 0; i < from_count + to_count; ++i)
            {
                const auto& tile = plans[i]->tile;
                const auto layout = utils::address_range32::start_length(tile.base_address, tile.descriptor.size);
                if (!m_guest_pages.surface_hits(layout.start, layout.length()).empty())
                    fmt::throw_exception("D3D12 MAIN tiled batch copy cannot use GPU-owned tiles");
                for (usz j = 0; j < i; ++j)
                    if (plans[j]->tile.slot == tile.slot || full_layouts[j].overlaps(layout))
                        fmt::throw_exception("D3D12 MAIN tiled batch copy cannot use overlapping tiles");
                full_layouts[i] = layout;
                if ((from && i == 0) || (to && i == from_count))
                {
                    const auto active = d3d12::tile_transfer_pin_range(*plans[i]);
                    if (!active)
                        fmt::throw_exception("D3D12 MAIN tiled batch copy could not determine the single-tile pages");
                    ranges[i] = utils::address_range32::start_length(active->address, static_cast<u32>(active->size));
                }
                else
                    ranges[i] = layout;
            }
            const auto spans = rsx::plan_main_reservation_spans(ranges, max_blit_reservation_span);
            if (!spans)
                fmt::throw_exception("D3D12 MAIN tiled batch copy exceeds the reservation budget");

            std::vector<std::byte> dense(source->rows.packed_bytes());
            std::vector<std::byte> scaled_output(transform ? destination->rows.packed_bytes() : 0);
            for (usz i = from_count; i < from_count + to_count; ++i)
                for (const auto& page : d3d12::tile_transfer_watch_ranges(*plans[i]))
                    invalidate_context_textures(page.address, static_cast<u32>(page.size));

            const bool copied = [&]
            {
                const rsx::exact_main_reservation reserve(*spans);
                std::array<std::optional<vm::mapped_range_pin>, std::tuple_size_v<rsx::main_reservation_spans>> pins{};
                for (usz i = 0; i < from_count + to_count; ++i)
                {
                    const auto& range = ranges[i];
                    pins[i].emplace(range.start, range.length(), i >= from_count);
                    if (!d3d12::pinned_private_guest_backing(*pins[i], {range.start, range.length()}))
                        return false;
                }

                const auto mapping = fw.read_tile_mapping();
                const auto read_pin = [&](usz i) -> const vm::mapped_range_pin& { return *pins[i]; };
                const auto write_pin = [&](usz i) -> const vm::mapped_range_pin& { return *pins[from_count + i]; };
                if (from_batch)
                {
                    if (!d3d12::gather_adjacent_tile_transfer(mapping, *from_batch, read_pin, dense))
                        return false;
                }
                else if (!d3d12::unique_tile_transfer_envelope(mapping, *from) ||
                    !d3d12::gather_tile_transfer(read_pin(0), mapping, *from, dense))
                    return false;

                if (transform)
                {
                    if (!scale_snapshot(dense.data(), source_row_bytes))
                        return false;
                    compact_scaled_output(scaled_output);
                }
                const auto& payload = transform ? scaled_output : dense;
                if (to_batch)
                    return d3d12::scatter_adjacent_tile_transfer(mapping, *to_batch, write_pin, payload);

                if (!d3d12::unique_tile_transfer_envelope(mapping, *to))
                    return false;
                const auto& pin = write_pin(0);
                const auto target = d3d12::stamp_tile_transfer_backing(pin, mapping, *to);
                const auto authority = d3d12::guest_lane_authority(0xf, dst.bpp);
                return target && d3d12::scatter_tile_transfer(pin, mapping, *to, *target, payload, authority).has_value();
            }();
            if (!copied)
                fmt::throw_exception("D3D12 MAIN tiled batch copy could not retain every source and destination tile");
            return true;
        }
        if (!from || !to || (!transform && from->packed_bytes != to->packed_bytes) || !g_cfg.core.rsx_accurate_res_access)
            fmt::throw_exception("D3D12 MAIN tiled copy requires exact tile mappings and accurate RSX reservation access");

        const auto from_layout = utils::address_range32::start_length(from->tile.base_address, from->tile.descriptor.size);
        const auto to_layout = utils::address_range32::start_length(to->tile.base_address, to->tile.descriptor.size);
        const auto from_pin_range = d3d12::tile_transfer_pin_range(*from);
        const auto to_pin_range = d3d12::tile_transfer_pin_range(*to);
        const bool same_tile = from->tile.slot == to->tile.slot;
        // A same-slot overlap is unambiguous only for the same layout
        // revision. Different tile interpretations may not share backing.
        const bool invalid_pair = same_tile
            ? from->tile.revision != to->tile.revision || from_layout.start != to_layout.start ||
                from_layout.end != to_layout.end
            : from_layout.overlaps(to_layout);
        if (!from_pin_range || !to_pin_range || invalid_pair ||
            !m_cpu_access_queue.can_read_protected_guest_baseline() ||
            !m_guest_pages.surface_hits(from_layout.start, from_layout.length()).empty() ||
            !m_guest_pages.surface_hits(to_layout.start, to_layout.length()).empty())
            fmt::throw_exception("D3D12 MAIN tiled copy cannot use aliased or GPU-owned memory");

        const auto spans = rsx::plan_main_reservation_spans(
            utils::address_range32::start_length(from_pin_range->address, static_cast<u32>(from_pin_range->size)),
            utils::address_range32::start_length(to_pin_range->address, static_cast<u32>(to_pin_range->size)),
            max_blit_reservation_span);
        if (!spans)
            fmt::throw_exception("D3D12 MAIN tiled copy exceeds the reservation budget");

        for (const auto& page : d3d12::tile_transfer_watch_ranges(*to))
            invalidate_context_textures(page.address, static_cast<u32>(page.size));
        std::vector<std::byte> dense(from->packed_bytes);
        std::vector<std::byte> scaled_output(transform ? to->packed_bytes : 0);
        const bool copied = [&]
        {
            const rsx::exact_main_reservation reserve(*spans);
            const vm::mapped_range_pin from_pin(from_pin_range->address, static_cast<u32>(from_pin_range->size), false);
            const vm::mapped_range_pin to_pin(to_pin_range->address, static_cast<u32>(to_pin_range->size), true);
            if (!from_pin || !to_pin)
                return false;
            const auto mapping = fw.read_tile_mapping();
            if (!d3d12::unique_tile_transfer_envelope(mapping, *from) ||
                (!same_tile && !d3d12::unique_tile_transfer_envelope(mapping, *to)))
                return false;
            const auto target = d3d12::stamp_tile_transfer_backing(to_pin, mapping, *to);
            if (!target || !gather_private_blit_tile(from_pin, mapping, *from, *from_pin_range, dense))
                return false;
            // All input is already in the packed buffer, so in-tile
            // overlaps do not observe writes from earlier rows or runs.
            // Scatter checks both the destination identity and every
            // destination page before storing any payload.
            if (transform)
            {
                if (!scale_snapshot(dense.data(), source_row_bytes))
                    return false;
                compact_scaled_output(scaled_output);
            }
            const auto& payload = transform ? scaled_output : dense;
            const auto authority = d3d12::guest_lane_authority(0xf, dst.bpp);
            return d3d12::scatter_tile_transfer(to_pin, mapping, *to, *target, payload, authority).has_value();
        }();
        if (!copied)
            fmt::throw_exception("D3D12 MAIN tiled copy could not retain both guest mappings");
        return true;
    }

    const auto& tiled = src_tiled ? *source : *destination;
    const auto& linear = src_tiled ? *destination : *source;
    const auto& linear_rows = linear.rows;
    const u32 row_bytes = linear_rows.row_bytes;
    const u64 linear_bytes = linear_rows.occupied_bytes();
    const u32 linear_size = static_cast<u32>(linear_bytes);
    const u64 linear_end = u64(linear.address) + linear_bytes;
    if (other_main ? (linear_end > rsx::constants::local_mem_base || !g_cfg.core.rsx_accurate_res_access)
        : (linear.address < rsx::constants::local_mem_base ||
            linear_end > u64(rsx::constants::local_mem_base) + fw.local_mem_size))
        fmt::throw_exception("D3D12 tiled CPU copy has an invalid linear range or reservation mode");

    const u32 tiled_word = src_tiled ? src.bpp : dst.bpp;
    const auto plan = d3d12::plan_tile_transfer(fw, tiled.io_offset, tiled.address, tiled.rows, tiled_word);
    if (!plan)
    {
        static const bool split_destination_enabled = []
        {
            const auto* value = std::getenv("RSX_D3D12_TILED_COPY_ADJACENT_DESTINATION");
            return value && value[0] == '1' && !value[1];
        }();
        static const bool split_destination_ea = []
        {
            const auto* value = std::getenv("RSX_D3D12_TILED_COPY_DISJOINT_EA_DESTINATION");
            return value && value[0] == '1' && !value[1];
        }();
        if (split_destination_enabled && !src_tiled && !other_main && g_cfg.core.rsx_accurate_res_access)
        {
            const auto batch = d3d12::plan_adjacent_tile_transfer(fw, tiled.io_offset, tiled.address, tiled.rows, tiled_word, split_destination_ea);
            if (!batch || !fw.is_current_thread() || !m_cpu_access_queue.can_read_protected_guest_baseline() ||
                (!transform && tiled.rows.packed_bytes() != linear_rows.packed_bytes()) ||
                !m_guest_pages.surface_hits(linear.address, linear_size).empty())
                fmt::throw_exception("D3D12 tiled CPU copy requires an unowned adjacent destination");

            const auto src_range = utils::address_range32::start_length(linear.address, linear_size);
            rsx::main_reservation_spans destination_ranges{};
            for (usz i = 0; i < batch->count; ++i)
            {
                const auto& tile = batch->parts[i]->tile;
                if (!m_guest_pages.surface_hits(tile.base_address, tile.descriptor.size).empty())
                    fmt::throw_exception("D3D12 tiled CPU copy cannot write a GPU-owned destination tile");
                destination_ranges[i] = utils::address_range32::start_length(tile.base_address, tile.descriptor.size);
            }
            const auto spans = rsx::plan_main_reservation_spans(destination_ranges, max_blit_reservation_span);
            if (!spans)
                fmt::throw_exception("D3D12 tiled CPU copy cannot reserve the adjacent destination");

            std::vector<std::byte> dense(tiled.rows.packed_bytes());
            for (usz i = 0; i < batch->count; ++i)
                for (const auto& page : d3d12::tile_transfer_watch_ranges(*batch->parts[i]))
                    invalidate_context_textures(page.address, static_cast<u32>(page.size));

            const bool copied = [&]
            {
                const rsx::exact_main_reservation reserve(*spans);
                const vm::mapped_range_pin from(linear.address, linear_size, false);
                if (!d3d12::pinned_private_guest_backing(from, {linear.address, linear_size}))
                    return false;
                std::array<std::optional<vm::mapped_range_pin>, d3d12::adjacent_tile_transfer_plan::max_tiles> to{};
                for (usz i = 0; i < batch->count; ++i)
                {
                    const auto& tile = batch->parts[i]->tile;
                    to[i].emplace(tile.base_address, tile.descriptor.size, true);
                    if (!d3d12::pinned_private_guest_backing(*to[i], {tile.base_address, tile.descriptor.size}))
                        return false;
                }

                const auto mapping = fw.read_tile_mapping();
                if (!mapping.matches_unowned_linear_local_range(linear.io_offset, src_range) &&
                    !proven_transparent_local(mapping, linear, src_range))
                    return false;

                const auto* input = vm::get_super_ptr<const std::byte>(linear.address);
                if (transform)
                {
                    // Transform and clip the full logical image once;
                    // partition the compact output along destination seams.
                    if (!scale_snapshot(input, linear_rows.pitch))
                        return false;
                    compact_scaled_output(dense);
                }
                else
                {
                    for (u32 y = 0; y < linear_rows.rows; ++y)
                        std::memcpy(dense.data() + usz(y) * row_bytes, input + usz(y) * linear_rows.pitch, row_bytes);
                }
                const auto pin_for = [&](usz i) -> const vm::mapped_range_pin& { return *to[i]; };
                return d3d12::scatter_adjacent_tile_transfer(mapping, *batch, pin_for, dense);
            }();
            if (!copied)
                fmt::throw_exception("D3D12 tiled CPU copy could not retain the adjacent destination mappings");
            return true;
        }
        static const bool split_source_enabled = []
        {
            const auto* value = std::getenv("RSX_D3D12_TILED_COPY_ADJACENT_SOURCE");
            return value && value[0] == '1' && !value[1];
        }();
        if (!split_source_enabled || !src_tiled || other_main || !g_cfg.core.rsx_accurate_res_access)
            fmt::throw_exception("D3D12 tiled CPU copy could not resolve the exact IO tile");

        static const bool split_ea = []
        {
            const auto* value = std::getenv("RSX_D3D12_TILED_COPY_DISJOINT_EA_SOURCE");
            return value && value[0] == '1' && !value[1];
        }();
        const auto batch = d3d12::plan_adjacent_tile_transfer(fw, tiled.io_offset, tiled.address, tiled.rows, tiled_word, split_ea);
        if (!batch || !m_cpu_access_queue.can_read_protected_guest_baseline() ||
            !m_guest_pages.surface_hits(linear.address, linear_size).empty())
            fmt::throw_exception("D3D12 tiled CPU copy requires a private source and unowned destination");

        rsx::main_reservation_spans source_ranges{};
        for (usz i = 0; i < batch->count; ++i)
        {
            const auto& tile = batch->parts[i]->tile;
            if (!m_guest_pages.surface_hits(tile.base_address, tile.descriptor.size).empty())
                fmt::throw_exception("D3D12 tiled CPU copy cannot read a GPU-owned source tile");
            source_ranges[i] = utils::address_range32::start_length(tile.base_address, tile.descriptor.size);
        }
        const auto dst_range = utils::address_range32::start_length(linear.address, linear_size);
        const auto spans = rsx::plan_main_reservation_spans(source_ranges, max_blit_reservation_span);
        if (!spans || !fw.is_current_thread())
            fmt::throw_exception("D3D12 tiled CPU copy cannot reserve the adjacent source");

        std::vector<std::byte> dense(tiled.rows.packed_bytes());
        std::vector<std::byte> scaled_output(transform ? linear_rows.packed_bytes() : 0);
        invalidate_context_textures(linear.address, linear_size);
        const bool copied = [&]
        {
            const rsx::exact_main_reservation reserve(*spans);
            std::array<std::optional<vm::mapped_range_pin>, d3d12::adjacent_tile_transfer_plan::max_tiles> from{};
            for (usz i = 0; i < batch->count; ++i)
            {
                const auto& tile = batch->parts[i]->tile;
                from[i].emplace(tile.base_address, tile.descriptor.size, false);
                if (!d3d12::pinned_private_guest_backing(*from[i], {tile.base_address, tile.descriptor.size}))
                    return false;
            }
            const vm::mapped_range_pin to(linear.address, linear_size, true);
            if (!d3d12::pinned_private_guest_backing(to, {linear.address, linear_size}))
                return false;

            const auto mapping = fw.read_tile_mapping();
            if (!mapping.matches_unowned_linear_local_range(linear.io_offset, dst_range) &&
                !proven_transparent_local(mapping, linear, dst_range))
                return false;
            const auto pin_for = [&](usz i) -> const vm::mapped_range_pin& { return *from[i]; };
            if (!d3d12::gather_adjacent_tile_transfer(mapping, *batch, pin_for, dense))
                return false;
            if (transform)
            {
                // Scale the complete logical image, not each tile, so
                // the interpolator can see adjacent rows across a seam.
                if (!scale_snapshot(dense.data(), source_row_bytes))
                    return false;
                compact_scaled_output(scaled_output);
            }
            const auto& payload = transform ? scaled_output : dense;
            if (payload.size() != linear_rows.packed_bytes())
                return false;
            for (u32 row = 0; row < linear_rows.rows; ++row)
                if (!to.prepare_host_write(linear.address + row * linear_rows.pitch, row_bytes))
                    return false;
            auto* output = vm::get_super_ptr<std::byte>(linear.address);
            for (u32 row = 0; row < linear_rows.rows; ++row)
                std::memcpy(output + usz(row) * linear_rows.pitch, payload.data() + usz(row) * row_bytes, row_bytes);
            return true;
        }();
        if (!copied)
            fmt::throw_exception("D3D12 tiled CPU copy lost an adjacent source or LOCAL destination");
        return true;
    }
    const auto range = d3d12::tile_transfer_pin_range(*plan);
    const auto linear_range = utils::address_range32::start_length(linear.address, linear_size);
    const auto tile_layout = utils::address_range32::start_length(plan->tile.base_address, plan->tile.descriptor.size);
    if (!range || tile_layout.overlaps(linear_range) || !m_cpu_access_queue.can_read_protected_guest_baseline() ||
        !m_guest_pages.surface_hits(tile_layout.start, tile_layout.length()).empty() ||
        !m_guest_pages.surface_hits(linear.address, linear_size).empty())
        fmt::throw_exception("D3D12 tiled CPU copy requires disjoint guest memory without GPU surface owners");

    const auto spans = rsx::plan_main_reservation_spans(
        utils::address_range32::start_length(range->address, static_cast<u32>(range->size)),
        other_main ? linear_range : utils::address_range32{}, max_blit_reservation_span);
    if (!spans)
        fmt::throw_exception("D3D12 tiled CPU copy exceeds the reservation budget");

    // Invalidate old texture interpretations before the stores and
    // before acquiring VM/firmware guards. This does not retire surfaces.
    if (src_tiled)
        invalidate_context_textures(linear.address, linear_size);
    else
        for (const auto& page : d3d12::tile_transfer_watch_ranges(*plan))
            invalidate_context_textures(page.address, static_cast<u32>(page.size));

    std::vector<std::byte> dense(plan->packed_bytes);
    const bool copied = [&]
    {
        // Acquire the complete MAIN reservation before either VM pin.
        // LOCAL is CPU-transparent; the MAIN linear endpoint is not
        // accepted until the held FW guard proves its exact IO mapping.
        const rsx::exact_main_reservation reserve(*spans);
        const vm::mapped_range_pin tile_pin(range->address, static_cast<u32>(range->size), !src_tiled);
        const vm::mapped_range_pin linear_pin(linear.address, linear_size, src_tiled);
        if (!tile_pin || !linear_pin)
            return false;
        const auto mapping = fw.read_tile_mapping();
        if (!d3d12::unique_tile_transfer_envelope(mapping, *plan))
            return false;
        if (!d3d12::pinned_private_guest_backing(linear_pin, {linear.address, linear_size}))
            return false;
        if (other_main)
        {
            if (!mapping.matches_unowned_linear_main_range(linear.io_offset, linear_range))
                return false;
        }
        else if (!mapping.matches_unowned_linear_local_range(linear.io_offset, linear_range))
        {
            // LOCAL is CPU-transparent, not an operand of the MAIN
            // address permutation. Validate the active row width so a
            // clipped horizontal start can never wrap across a row.
            if (!proven_transparent_local(mapping, linear, linear_range))
                return false;
        }

        auto* linear_bytes_ptr = vm::get_super_ptr<std::byte>(linear.address);
        if (src_tiled)
        {
            if (!gather_private_blit_tile(tile_pin, mapping, *plan, *range, dense))
                return false;
            const auto* output = reinterpret_cast<const u8*>(dense.data());
            u32 output_pitch = row_bytes;
            if (transform)
            {
                if (!scale_snapshot(dense.data(), source_row_bytes))
                    return false;
                output = destination_stage.data() + clip_stage_offset;
                output_pitch = destination_stage_pitch;
            }
            for (u32 row = 0; row < linear_rows.rows; ++row)
                if (!linear_pin.prepare_host_write(linear.address + row * linear_rows.pitch, row_bytes))
                    return false;
            for (u32 row = 0; row < linear_rows.rows; ++row)
                std::memcpy(linear_bytes_ptr + u64(row) * linear_rows.pitch, output + u64(row) * output_pitch, row_bytes);
            return true;
        }

        const auto target = d3d12::stamp_tile_transfer_backing(tile_pin, mapping, *plan);
        if (!target)
            return false;
        if (transform)
        {
            // The source is linear; the tile plan describes the
            // output. Compact only the scaled output rows into its
            // payload, without handing padding to the guest scatter.
            if (!scale_snapshot(linear_bytes_ptr, linear_rows.pitch))
                return false;
            compact_scaled_output(dense);
        }
        else
        {
            for (u32 row = 0; row < linear_rows.rows; ++row)
                std::memcpy(dense.data() + u64(row) * row_bytes, linear_bytes_ptr + u64(row) * linear_rows.pitch, row_bytes);
        }
        const auto authority = d3d12::guest_lane_authority(0xf, dst.bpp);
        return d3d12::scatter_tile_transfer(tile_pin, mapping, *plan, *target, dense, authority).has_value();
    }();
    if (!copied)
        fmt::throw_exception("D3D12 tiled CPU copy could not retain the expected guest mapping");
    return true;
}

bool D3D12GSRender::try_gpu_memory_blit(const rsx::blit_src_info& src,const rsx::blit_dst_info& dst,bool linear,u32 out_w,u32 out_h)
{
    if(g_cfg.video.force_cpu_blit_processing)return false;
    process_surface_requests();apply_surface_invalidations();
    u64 stale=0;
    if(resolve_cached_blit(src,dst,&stale)[0].image){
        // Preserve the existing no-readback surface path and its guest reservation.
        const rsx::reservation_lock<true> reserve(dst.rsx_address,dst.pitch*dst.clip_height,src.rsx_address,src.pitch*src.height);
        if(!scaled_image_from_memory(src,dst,linear))fmt::throw_exception("D3D12 cached blit changed after preflight");
        return true;
    }
    if(stale)note_blit_view_stale(stale);
    auto& fw=*m_ctx->rsxthr;
    d3d12::memory_blit_config config{};
    const bool convert=src.bpp!=dst.bpp||!rsx::fcmp(std::abs(dst.scale_x),1.f)||!rsx::fcmp(std::abs(dst.scale_y),1.f);
    const bool clip=dst.clip_width!=src.width||dst.clip_height!=src.height||dst.clip_x||dst.clip_y||dst.width!=out_w||dst.height!=out_h;
    config.sw=src.width;config.sh=src.height;config.spitch=src.pitch;config.sbpp=src.bpp;
    config.dw=clip?dst.width:out_w;config.dh=clip?dst.height:out_h;config.dbpp=dst.bpp;
    config.cx=clip?dst.clip_x:0;config.cy=clip?dst.clip_y:0;config.cw=clip?dst.clip_width:out_w;config.ch=clip?dst.clip_height:out_h;
    config.flags=(convert?d3d12::blit_resample:0)|(linear?d3d12::blit_linear:0)|(dst.scale_x<0?d3d12::blit_flip_x:0)|(dst.scale_y<0?d3d12::blit_flip_y:0);
    config.dpitch=dst.pitch;
    if(dst.swizzled){config.flags|=d3d12::blit_swizzled;config.swizzle_w=std::bit_ceil(out_w);config.swizzle_h=std::bit_ceil(out_h);}
    if(!src.height||!config.ch||!src.pitch||!dst.pitch||!std::isfinite(dst.scale_x)||!std::isfinite(dst.scale_y))fmt::throw_exception("D3D12 GPU blit has invalid decoded geometry");
    struct endpoint {
        u32 address=0,size=0,io=0,logical=0,logical_io=0,pitch=0,row_bytes=0,rows=0;
        bool main=false;
        std::optional<rsx::contiguous_tile_mapping> tile;
        std::optional<d3d12::adjacent_tile_transfer_plan> adjacent;
        std::optional<d3d12::tile_dma_layout> dma;
        std::vector<utils::address_range32> ranges;
    };
    const auto plan=[&](const auto& info,bool source)->endpoint{
        const u64 delta=u64(info.offset_y)*info.pitch+u64(info.offset_x)*info.bpp;
        const u64 back=source&&dst.scale_y<0?u64(src.height-1)*src.pitch:0;
        if(info.dma_offset==umax||u64(info.rsx_address)+delta<back||u64(info.dma_offset)+delta<back)fmt::throw_exception("D3D12 GPU blit origin underflow");
        const u64 address=u64(info.rsx_address)+delta-back,io=u64(info.dma_offset)+delta-back;
        const u32 w=source?config.sw:config.cw,h=source?config.sh:config.ch;
        const u64 span=!source&&dst.swizzled?u64(config.swizzle_w)*config.swizzle_h*info.bpp:u64(h-1)*info.pitch+u64(w)*info.bpp;
        if(!span||span>512ull*1024*1024||address+span>(1ull<<32)||io+span>(1ull<<32))fmt::throw_exception("D3D12 GPU blit range overflow");
        endpoint result;result.logical=result.address=u32(address);result.logical_io=result.io=u32(io);result.size=u32(span);result.main=main_blit_dma(info.dma);result.pitch=info.pitch;result.row_bytes=w*info.bpp;result.rows=h;
        const auto range=utils::address_range32::start_length(result.address,result.size);
        if(result.main&&g_cfg.video.handle_tiled_memory&&(fw.overlaps_main_memory_tile(range)||fw.overlaps_main_io_tile(utils::address_range32::start_length(result.io,result.size)))){
            result.tile=fw.read_tile_mapping().find_contiguous_main_tile(range);
            if(!result.tile){
                if(dst.swizzled)fmt::throw_exception("D3D12 swizzled GPU blit crosses an unproven tile mapping");
                result.adjacent=d3d12::plan_adjacent_tile_transfer(fw,result.io,result.address,{result.pitch,result.row_bytes,result.rows},info.bpp,true);
                if(!result.adjacent)fmt::throw_exception("D3D12 GPU blit cannot prove adjacent tile mappings");
                result.size=result.row_bytes*result.rows;
                for(usz i=0;i<result.adjacent->count;++i){const auto& part=*result.adjacent->parts[i];result.ranges.push_back(utils::address_range32::start_length(part.tile.base_address,part.tile.descriptor.size));}
            }else{
                const auto& tile=*result.tile;
                if(tile.descriptor.comp!=gcm::CELL_GCM_COMPMODE_DISABLED||!d3d12::tile_transfer_matches_io(tile,result.io,range))fmt::throw_exception("D3D12 GPU blit rejects compressed or aliased tile storage");
                result.address=tile.base_address;result.size=tile.descriptor.size;result.io=tile.descriptor.offset;
                const auto [prime,factor]=rsx::tiled_dma_pitch_factors(tile.descriptor.pitch);
                auto& conf=source?config.source_tile:config.destination_tile;
                conf={prime,factor,prime*factor,tile.base_address,tile.descriptor.size,result.logical-tile.base_address,0,tile.descriptor.pitch,tile.descriptor.bank,w,h,result.row_bytes,info.bpp};
                config.flags|=source?d3d12::blit_source_tile:d3d12::blit_destination_tile;
            }
        }
        if(result.ranges.empty())result.ranges.push_back(utils::address_range32::start_length(result.address,result.size));
        if(result.adjacent){result.dma=d3d12::make_adjacent_tile_dma(*result.adjacent);if(source)config.spitch=result.row_bytes;else config.dpitch=result.row_bytes;}
        return result;
    };
    const auto input=plan(src,true),output=plan(dst,false);config.source_bytes=input.size;config.output_bytes=output.size;
    d3d12::validate_memory_blit(config);
    m_deferred_blits.collect();
    if(!m_deferred_blits.has_budget(output.size))flush_deferred_blits();
    const bool source_destination_pages_overlap=(u64(input.address)&~4095ull)<((u64(output.address)+output.size+4095)&~4095ull)&&
        (u64(output.address)&~4095ull)<((u64(input.address)+input.size+4095)&~4095ull);
    const auto gpu_source=(!input.tile&&!input.adjacent&&!source_destination_pages_overlap)?m_deferred_blits.exact(input.address,input.size):nullptr;
    if(!gpu_source)for(const auto& range:input.ranges)request_surface_memory(range.start,range.length(),false);
    for(const auto& range:output.ranges){request_surface_memory(range.start,range.length(),true);invalidate_context_textures(range.start,range.length());invalidate_context_surfaces(range.start,range.length());}
    // Reservations cover the physical envelopes, in canonical ascending order.
    rsx::main_reservation_spans spans{};usz count=0;
    const auto add=[&](const endpoint& ep){if(!ep.main)return;auto envelope=ep.ranges.front();for(const auto& r:ep.ranges)envelope=envelope.get_min_max(r);spans[count++]=envelope;};add(input);add(output);
    std::optional<rsx::exact_main_reservation> reserved;
    if(count&&g_cfg.core.rsx_accurate_res_access){const auto planned=rsx::plan_main_reservation_spans(spans,512u*1024*1024);if(!planned)fmt::throw_exception("D3D12 GPU blit reservation outside budget");reserved.emplace(*planned);}
    std::vector<std::unique_ptr<vm::mapped_range_pin>> source_pins,destination_pins;
    for(const auto& r:input.ranges){source_pins.push_back(std::make_unique<vm::mapped_range_pin>(r.start,r.length(),false));if(!*source_pins.back())fmt::throw_exception("D3D12 GPU blit source mapping changed");}
    for(const auto& r:output.ranges){destination_pins.push_back(std::make_unique<vm::mapped_range_pin>(r.start,r.length(),true));if(!*destination_pins.back()||!destination_pins.back()->prepare_host_write(r.start,r.length()))fmt::throw_exception("D3D12 GPU blit destination mapping changed");}
    const auto current=[&](const auto& mapping,const endpoint& ep,bool write){
        if(ep.adjacent){for(usz i=0;i<ep.adjacent->count;i++){
            const auto& pin=write?*destination_pins[i]:*source_pins[i];
            if(!d3d12::unique_tile_transfer_envelope(mapping,*ep.adjacent->parts[i])||
                !d3d12::validate_tile_transfer(pin,mapping,*ep.adjacent->parts[i],write)||
                !pin.covers(ep.ranges[i].start,ep.ranges[i].length(),write))return false;
        }return true;}
        if(ep.tile){const auto live=mapping.find_contiguous_main_tile_at_io_start(ep.tile->descriptor.offset);return live&&live->slot==ep.tile->slot&&live->revision==ep.tile->revision&&live->base_address==ep.tile->base_address;}
        const auto range=ep.ranges[0];return ep.main?mapping.matches_unaliased_linear_main_range(ep.io,range):
            mapping.matches_unowned_local_byte_range(ep.io,range);
    };
    const bool omit_previous=!output.dma&&d3d12::memory_blit_overwrites_output(config);
    std::vector<std::byte> source(gpu_source?0:input.dma?input.dma->physical_bytes:input.size),previous(omit_previous?0:output.dma?output.dma->physical_bytes:output.size);
    const auto snapshot=[](const endpoint& ep,std::span<std::byte> bytes){
        usz offset=0;for(const auto& range:ep.ranges){std::memcpy(bytes.data()+offset,vm::get_super_ptr<const std::byte>(range.start),range.length());offset+=range.length();}
        ensure(offset==bytes.size());
    };
    if(gpu_source&&!m_deferred_blits.validate_exact(input.address,input.size,[&](const auto& page){u64 revision=0;
        return source_pins[0]->read_private_video_backing_revisions(page.address,page.length,std::span<u64>(&revision,1))&&revision==page.revision;}))
        fmt::throw_exception("D3D12 resident blit source backing changed; reuse refused");
    std::optional<u64> deferred;
    // LOCAL video has private backing identities at the same 4 KiB granularity
    // as unmap notifications. Keep MAIN/tiled destinations on proven eager writeback.
    if(!output.main&&!output.tile&&!output.adjacent&&input.size<=8u*1024*1024&&
        m_cpu_access_queue.can_read_protected_guest_baseline()){
        const auto count=vm::mapped_range_pin::video_backing_revision_count(output.address,output.size);
        std::vector<u64> revisions(count);
        if(count&&destination_pins[0]->read_private_video_backing_revisions(output.address,output.size,revisions))
            deferred=m_deferred_blits.reserve(output.address,output.size,revisions);
    }
    try{
    {
        const auto mapping=fw.read_tile_mapping();if(!current(mapping,input,false)||!current(mapping,output,true))fmt::throw_exception("D3D12 GPU blit IO identity changed before snapshot");
        if(!gpu_source)snapshot(input,source);if(!omit_previous)snapshot(output,previous);
    }
    // No firmware guard or CPU ownership callback is held across GPU submission/completion.
    auto work=d3d12::submit_memory_blit(m_device.Get(),m_command_queue.Get(),m_memory_blit_cache,config,source,previous,input.dma?&*input.dma:nullptr,output.dma?&*output.dma:nullptr,gpu_source?gpu_source->result():nullptr);
    if(deferred){m_deferred_blits.finish(*deferred,std::move(work));++d3d12::runtime::blit_attempts;++d3d12::runtime::blit_gpu_scaled;return true;}
    const auto result=d3d12::readback_memory_blit(*work);
    {
        const auto mapping=fw.read_tile_mapping();if(!current(mapping,input,false)||!current(mapping,output,true))fmt::throw_exception("D3D12 GPU blit IO identity changed before publication");
        // The GPU already scattered into the physical tile snapshots. Host publication
        // is one raw copy per descriptor, with no run-by-run permutation on the CPU.
        usz offset=0;for(const auto& range:output.ranges){std::memcpy(vm::get_super_ptr<std::byte>(range.start),result.data()+offset,range.length());offset+=range.length();}
        ensure(offset==result.size());
    }
    ++d3d12::runtime::blit_attempts;++d3d12::runtime::blit_gpu_scaled;
    return true;
    }catch(...){if(deferred)m_deferred_blits.cancel(*deferred);throw;}
}

rsx::scaled_image_preflight D3D12GSRender::preflight_scaled_image(
    const rsx::blit_src_info& src, const rsx::blit_dst_info& dst, bool)
{
    // Only preflight runs outside guest reservations. Finish queued CPU leases
    // and retire stale cache ranges before deciding that GPU data is current.
    process_surface_requests();
    apply_surface_invalidations();
    u64 stale_source = 0;
    if (resolve_cached_blit(src, dst, &stale_source)[0].image)
        return rsx::scaled_image_preflight::gpu_without_readback;
    // The common CPU path can clear the other owner's dirty flag
    // without refreshing this image. Keep declining future copies
    // involving it until it is recreated or restored from guest RAM.
    if (stale_source)
        note_blit_view_stale(stale_source);
    return rsx::scaled_image_preflight::cpu_fallback;
}

D3D12GSRender::cached_blit_view D3D12GSRender::resolve_cached_blit_view(
    u32 address, u32 pitch, u8 bpp, u32 x, u32 y, u32 width, u32 height, bool subregion, bool read_only,
    bool allow_partial_aliases, ID3D12Resource* allowed_self_destination) const
{
    if (!pitch || (bpp != 2 && bpp != 4)) return {};
    const auto format = bpp == 4 ? rsx::surface_color_format::a8r8g8b8 : rsx::surface_color_format::r5g6b5;
    const auto checked_view = [&](const watched_surface& record, u32 left, u32 top) -> cached_blit_view
    {
        auto* image = record.resource.Get();
        if (!image || record.tiled || record.owner != m_ctx || record.is_depth || record.pitch != pitch ||
            record.color != format || record.shared_writeback_pending || record.blit_view_stale ||
            (record.merged_color_view && ((!read_only && image != allowed_self_destination) ||
                (read_only && subregion && !allow_partial_aliases) || record.needs_writeback())))
            return {};
        const auto desc = image->GetDesc();
        const auto guest = d3d12::guest_size(image);
        if (desc.SampleDesc.Count != 1 || desc.Format != get_color_surface_format(format) ||
            (record.merged_color_view && subregion && (desc.Width != guest.width || desc.Height != guest.height)) ||
            u64(left) + width > guest.width || u64(top) + height > guest.height)
            return {};
        return {image, left, top};
    };

    if (!subregion)
    {
        const auto* image = surface_cache().get_texture_from_render_target_if_applicable(address);
        const auto watch = m_watched_surfaces.find((1ull << 63) | reinterpret_cast<u64>(image));
        if (!image || watch == m_watched_surfaces.end() || watch->second.address != address) return {};
        return checked_view(watch->second, x, y);
    }

    const u64 first = u64(address) + u64(y) * pitch + u64(x) * bpp;
    if (u64(width) * bpp > UINT32_MAX)
        return {};
    const rsx::surface_row_span requested{pitch, width * bpp, height};
    const u64 occupied = requested.occupied_bytes();
    if (!occupied || first > UINT32_MAX || occupied > (1ull << 32) - first)
        return {};
    const u32 start = static_cast<u32>(first);
    cached_blit_view result{};
    bool passed_partial_alias = false;
    bool reconciled_source = false;
    for (const auto& [key, record] : m_watched_surfaces)
    {
        auto* image = record.resource.Get();
        const auto extent = d3d12::guest_size(image);
        const auto grid = d3d12::guest_surface_rows(extent.width, extent.height, image->GetDesc().SampleDesc.Count,
            record.pitch, record.color, record.depth, record.is_depth);
        if (!grid.intersects(record.address, requested, start))
            continue;
        // A partial clean overlap cannot supply the entire rectangle.
        // The reconciled-source path may handle it after picking the
        // unique complete owner, using the write clip to retire aliases.
        // A second complete owner is always ambiguous.
        if (!grid.covers_rows(record.address, requested, start, 1))
        {
            if (allow_partial_aliases && !record.needs_writeback() && !record.shared_writeback_pending)
            {
                passed_partial_alias = true;
                continue;
            }
            return {};
        }
        if (result.image || start < record.address || record.pitch != pitch)
            return {};
        const u32 relative = start - record.address;
        const u32 byte_x = relative % pitch;
        if (byte_x % bpp || u64(byte_x) + requested.row_bytes > grid.row_bytes)
            return {};
        result = checked_view(record, byte_x / bpp, relative / pitch);
        if (!result.image)
            return {};
        reconciled_source = read_only && record.merged_color_view;
    }
    // Keep the strict proof for ordinary sources. A reconciled
    // source has current guest contents, including in its overlap
    // with a clean partial alias. A dirty alias was rejected above.
    if (read_only && passed_partial_alias && !reconciled_source)
        return {};
    return result;
}

std::array<D3D12GSRender::cached_blit_view, 2> D3D12GSRender::resolve_cached_blit(
    const rsx::blit_src_info& src, const rsx::blit_dst_info& dst, u64* stale_source)
{
    if (reaches_main_tile(*m_ctx->rsxthr, src, src.height,
            dst.clip_x, dst.clip_y, dst.clip_width, dst.clip_height) ||
        reaches_main_tile(*m_ctx->rsxthr, dst, dst.clip_height))
        return {}; // native cached views are not evidence of linear tiled contents
    if (dst.swizzled || dst.scale_x <= 0 || dst.scale_y <= 0 ||
        !src.width || !src.height || !dst.width || !dst.height || !dst.clip_width || !dst.clip_height ||
        u32(dst.clip_x) + dst.clip_width > dst.width || u32(dst.clip_y) + dst.clip_height > dst.height)
        return {};
    static const bool allow_subregion = []
    {
        const auto* flag = std::getenv("RSX_D3D12_BLIT_SUBREGION");
        return flag && flag[0] == '1' && !flag[1];
    }();
    const bool source_subregion = allow_subregion &&
        !surface_cache().get_texture_from_render_target_if_applicable(src.rsx_address);
    const bool destination_subregion = allow_subregion &&
        !surface_cache().get_texture_from_render_target_if_applicable(dst.rsx_address);
    // Local linear owner mappings are already validated as part of surface
    // registration. Keep remapped/tiled main-memory inputs out of this path.
    if ((source_subregion || destination_subregion) &&
        (src.dma != CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER || dst.dma != CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER))
        return {};
    const bool local_copy = allow_subregion &&
        src.dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER && dst.dma == CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER &&
        src.width == dst.width && src.height == dst.height && dst.scale_x == 1.f && dst.scale_y == 1.f;
    auto source = resolve_cached_blit_view(src.rsx_address, src.pitch, src.bpp, src.offset_x, src.offset_y,
        src.width, src.height, source_subregion, true, local_copy && source_subregion);
    if (!source.image)
        return {};
    const u64 source_key = (1ull << 63) | reinterpret_cast<u64>(source.image);
    const auto& source_record = m_watched_surfaces.at(source_key);
    const auto source_extent = d3d12::guest_size(source.image);
    const auto source_rows = d3d12::guest_surface_rows(source_extent.width, source_extent.height, 1, source_record.pitch,
        source_record.color, source_record.depth, false);
    if (!source_rows.valid() || source_rows.occupied_bytes() > (1ull << 32) - source_record.address)
        return {};
    const bool local_reconciled_copy = local_copy && source_record.merged_color_view;
    auto destination = resolve_cached_blit_view(dst.rsx_address, dst.pitch, dst.bpp, dst.offset_x, dst.offset_y,
        dst.width, dst.height, source_subregion || destination_subregion, false,
        local_reconciled_copy && destination_subregion, local_reconciled_copy ? source.image : nullptr);
    if (!destination.image)
        return {};
    if (destination_subregion && !source_subregion && !source_record.merged_color_view)
    {
        // Preserve the original two-sided ownership proof for ordinary
        // sources. Only the reconciled immutable source has its own proof.
        const auto proven = resolve_cached_blit_view(src.rsx_address, src.pitch, src.bpp, src.offset_x, src.offset_y,
            src.width, src.height, true, true);
        if (proven.image != source.image || proven.x != source.x || proven.y != source.y)
            return {};
    }
    const u64 destination_key = (1ull << 63) | reinterpret_cast<u64>(destination.image);
    const auto& dest_record = m_watched_surfaces.at(destination_key);
    const auto dest_extent = d3d12::guest_size(destination.image);
    const auto dest_rows = d3d12::guest_surface_rows(dest_extent.width, dest_extent.height, 1, dest_record.pitch,
        dest_record.color, dest_record.depth, false);
    if (!dest_rows.valid() || dest_rows.occupied_bytes() > (1ull << 32) - dest_record.address)
        return {};
    const d3d12::guest_color_overlay dest_clip{
        destination.x + dst.clip_x, destination.y + dst.clip_y, dst.clip_width, dst.clip_height};

    const d3d12::guest_draw_rows full_source{source_rows, source_record.address, 0};
    auto source_read = full_source;
    const auto source_desc = source.image->GetDesc(), dest_desc = destination.image->GetDesc();
    if (local_copy && source_desc.Width == source_extent.width && source_desc.Height == source_extent.height &&
        dest_desc.Width == dest_extent.width && dest_desc.Height == dest_extent.height)
    {
        const auto box = d3d12::direct_blit_source_box(source_desc, dest_desc,
            {float(source.x), float(source.y), float(src.width), float(src.height)},
            {float(destination.x), float(destination.y), float(dst.width), float(dst.height)},
            {LONG(dest_clip.x), LONG(dest_clip.y), LONG(dest_clip.x + dest_clip.width), LONG(dest_clip.y + dest_clip.height)});
        if (box)
        {
            const auto rows = d3d12::shared_draw_rows(source_record.address, source_rows, source_extent, 1, src.bpp,
                {LONG(box->left), LONG(box->top), LONG(box->right), LONG(box->bottom)});
            if (rows.rows.valid() && rows.rows.row_bytes == u64(box->right - box->left) * src.bpp &&
                rows.rows.rows == box->bottom - box->top)
                source_read = rows;
        }
    }

    const auto all_bits = d3d12::guest_lane_authority(1, 1);
    for (const auto& [key, record] : m_watched_surfaces)
    {
        if (key == source_key || (!record.needs_writeback() && !record.shared_writeback_pending))
            continue;
        bool full_overlap = false, read_overlap = false;
        if (record.shared_writeback_pending)
        {
            // An unresolved shared draw has no per-attachment mask.
            auto* image = record.resource.Get();
            const auto extent = d3d12::guest_size(image);
            const auto grid = d3d12::guest_surface_rows(extent.width, extent.height, image->GetDesc().SampleDesc.Count,
                record.pitch, record.color, record.depth, record.is_depth);
            if (!grid.valid())
                return {};
            full_overlap = source_rows.intersects(source_record.address, grid, record.address);
            read_overlap = source_read.rows.intersects(source_read.address, grid, record.address);
        }
        else
        {
            const auto pending = describe_surface_writeback(record);
            if (!pending.range.rows.valid())
                return {};
            full_overlap = pending.conflicts(full_source, all_bits);
            read_overlap = pending.conflicts(source_read, all_bits);
        }
        if (full_overlap && stale_source)
            *stale_source = source_key; // if a later check selects CPU fallback
        if (read_overlap)
            return {};
        // This box is safe even if a different row is not. Keep the
        // stale marker for subsequent operations after we record it.
        source.stale_outside_read |= full_overlap;
    }

    if (!source_record.merged_color_view)
    {
        // An exact address lookup proves identity, not authority to
        // overwrite another cached image. A clean native target can
        // publish only its clip; a dirty destination may also need to
        // publish earlier writes, so keep the whole-grid proof then.
        const auto clip = !dest_record.needs_writeback()
            ? d3d12::native_blit_transfer_rows(destination.image, dest_record.address, dest_rows, dest_record.color,
                dest_clip, false)
            : d3d12::guest_draw_rows{};
        const auto written = clip.rows.valid() ? clip : d3d12::guest_draw_rows{dest_rows, dest_record.address, 0};
        bool related_view_would_stale = false;
        for (const auto& [key, record] : m_watched_surfaces)
        {
            if (key == destination_key)
                continue;
            auto* image = record.resource.Get();
            const auto extent = d3d12::guest_size(image);
            const auto grid = d3d12::guest_surface_rows(extent.width, extent.height, image->GetDesc().SampleDesc.Count,
                record.pitch, record.color, record.depth, record.is_depth);
            if (!grid.valid())
                return {};
            if (written.rows.intersects(written.address, grid, record.address))
                related_view_would_stale = true;
        }
        if (related_view_would_stale)
        {
            // Give the ordinary exact-address path the same narrow
            // early publication rule as a reconciled source. This is
            // still a native, local 1:1 copy, not a conversion or scale.
            const auto source_desc = source.image->GetDesc();
            if (!local_copy || !clip.rows.valid() || source_desc.Format != destination.image->GetDesc().Format ||
                source_desc.Width != source_extent.width || source_desc.Height != source_extent.height)
                return {};
            const surface_writeback_plan write{clip, all_bits};
            auto stale = collect_stale_shared_views(std::span<const u64>(&destination_key, 1),
                std::span<const surface_writeback_plan>(&write, 1));
            if (!stale)
                return {};
            destination.publish_clip_now = true;
            destination.stale_views = std::move(*stale);
        }
    }
    else
    {
        // The canonical source was refreshed from merged guest RAM.
        // Keep its native contents immutable until the recorded copy
        // reads them. If the clip makes the unbound source obsolete,
        // it can be retired with the other stale views after recording.
        const bool same_image = source.image == destination.image;
        // Keep the whole-grid proof unless a clean native destination can
        // publish exactly this clip before returning to the guest.
        const auto desc = destination.image->GetDesc();
        const bool allow_clip_proof = local_reconciled_copy && desc.Width == dest_extent.width &&
            desc.Height == dest_extent.height && !dest_record.needs_writeback();
        const auto clipped = allow_clip_proof
            ? d3d12::native_blit_transfer_rows(destination.image, dest_record.address, dest_rows, dest_record.color,
                dest_clip, false)
            : d3d12::guest_draw_rows{};
        if (same_image)
        {
            // gpu_blit snapshots same-image copies into a different
            // resource before writing. Still require the native exact
            // clip and publish it before this canonical view is reused.
            if (!clipped.rows.valid())
                return {};
            destination.publish_clip_now = true;
        }
        for (const auto& [key, record] : m_watched_surfaces)
        {
            auto* image = record.resource.Get();
            if (image == destination.image) continue;
            const auto extent = d3d12::guest_size(image);
            const auto grid = d3d12::guest_surface_rows(extent.width, extent.height, image->GetDesc().SampleDesc.Count,
                record.pitch, record.color, record.depth, record.is_depth);
            if (!grid.valid())
                return {};
            if (!dest_rows.intersects(dest_record.address, grid, record.address))
                continue;
            if (!clipped.rows.valid() || record.needs_writeback() || record.shared_writeback_pending)
                return {};
            destination.publish_clip_now = true;
        }
        if (destination.publish_clip_now)
        {
            const surface_writeback_plan write{clipped, d3d12::guest_lane_authority(1, 1)};
            auto stale = collect_stale_shared_views(std::span<const u64>(&destination_key, 1),
                std::span<const surface_writeback_plan>(&write, 1));
            if (!stale)
                return {};
            destination.stale_views = std::move(*stale);
        }
    }
    const bool copy = src.width == dst.width && src.height == dst.height;
    const auto transfer = rsx::blit_engine_helpers::configure_transfer_mode(src, dst, true, copy, src.bpp != dst.bpp,
        false, false, src.width, src.height, dst.width, dst.height, dst.rsx_address);
    if (transfer.fall_back_to_cpu || transfer.discard_dst_render_target)
        return {};
    return {source, destination};
}

bool D3D12GSRender::scaled_image_from_memory(const rsx::blit_src_info& src,const rsx::blit_dst_info& dst,bool linear)
{
    ++d3d12::runtime::blit_attempts;
    const auto [source_view, destination_view] = resolve_cached_blit(src, dst);
    if (!source_view.image) { ++d3d12::runtime::blit_cpu_fallbacks; return false; }
    auto* source = source_view.image;
    auto* destination = destination_view.image;
    const u64 destination_key = (1ull << 63) | reinterpret_cast<u64>(destination);
    auto& record = m_watched_surfaces.at(destination_key);
    // Keep pending rectangle authority bounded. A second blit publishes
    // the earlier rectangle before recording new commands.
    if (record.pending_blit)
        synchronize_surface_memory(record.address, 1, false, destination_key);
    const auto state=[&](ID3D12Resource* r)
    {
        for(const auto& target:surface_cache().m_bound_render_targets)if(target.second==r)return D3D12_RESOURCE_STATE_RENDER_TARGET;
        return D3D12_RESOURCE_STATE_GENERIC_READ;
    };
    const auto sg=d3d12::guest_size(source),dg=d3d12::guest_size(destination);
    const auto sd=source->GetDesc(),dd=destination->GetDesc();
    const float sx=float(sd.Width)/sg.width,sy=float(sd.Height)/sg.height,dx=float(dd.Width)/dg.width,dy=float(dd.Height)/dg.height;
    d3d12::blit_rect sr{source_view.x*sx,source_view.y*sy,src.width*sx,src.height*sy};
    d3d12::blit_rect dr{destination_view.x*dx,destination_view.y*dy,dst.width*dx,dst.height*dy};
    const LONG clip_x = LONG(destination_view.x + dst.clip_x), clip_y = LONG(destination_view.y + dst.clip_y);
    const D3D12_RECT guest_clip{clip_x, clip_y, clip_x + dst.clip_width, clip_y + dst.clip_height};
    const auto clip=d3d12::scaled_rect(guest_clip,dg,{UINT(dd.Width),dd.Height});
    auto& storage=get_current_resource_storage();
    storage.recorded_objects.hold(m_device.Get(), source);
    storage.recorded_objects.hold(m_device.Get(), destination);
    storage.temporary_passes.push_back(d3d12::gpu_blit(m_device.Get(),storage.command_list.Get(),source,destination,state(source),state(destination),sr,dr,clip,linear,m_blit_pipelines));
    storage.pending_gpu_work=true;
    if (source_view.stale_outside_read)
        note_blit_view_stale((1ull << 63) | reinterpret_cast<u64>(source));
    const u32 length=record.pitch*dg.height;
    invalidate_context_textures(record.address,length);
    const bool exact_grid = dd.Width == dg.width && dd.Height == dg.height;
    record.mark_blit_write(exact_grid
        ? d3d12::guest_color_overlay{u32(clip_x), u32(clip_y), dst.clip_width, dst.clip_height}
        : d3d12::guest_color_overlay{});
    m_guest_pages.set(destination_key,record.address,length,d3d12::guest_protection::inaccessible,true);
    m_feedback_snapshots.invalidate(destination);m_depth_aliases.invalidate(destination);m_half_aliases.invalidate(destination);m_volume_aliases.invalidate(destination);
    m_targets_dirty=true;m_targets_bound=false;
    m_ctx->graphics_state |= rsx::pipeline_state::rtt_config_dirty;
    if (destination_view.publish_clip_now)
    {
        // The batch holds the source even if the destination
        // now makes that unbound view stale. Native contents survive
        // until the command reads them and the slot fence completes.
        retire_stale_shared_views(destination_view.stale_views);
        synchronize_surface_memory(record.address, 1, false, destination_key);
    }
    ++d3d12::runtime::blit_cache_hits;
    return true;
}
