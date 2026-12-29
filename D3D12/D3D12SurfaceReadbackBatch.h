#pragma once

#include "D3D12Readback.h"
#include "D3D12SamplePositions.h"
#include "Emu/RSX/gcm_enums.h"
#include <optional>

struct resource_storage;

namespace d3d12
{
struct sample_pipeline_cache;
struct surface_readback_spec
{
    ID3D12Resource* image;
    D3D12_RESOURCE_STATES state;
    rsx::surface_color_format color;
    rsx::surface_depth_format2 depth;
    sample_pattern pattern;
    bool is_depth = false, stencil_only = false, include_stencil = true, preserve_d32 = false;
    std::optional<D3D12_BOX> rectangle;
};

// One bounded recording group; guest publication remains a separate operation.
// The existing resource slot retains this object until the completion fence.
struct surface_readback_batch
{
    struct packet { size_t first, count; bool merge_stencil; };
    std::vector<readback_request> planes;
    std::vector<packet> packets;
    UINT64 next_offset = 0;
};

void record_surface_readback(surface_readback_batch& batch, const surface_readback_spec& spec,
    ID3D12Device* device, ID3D12CommandQueue* queue, resource_storage& storage,
    ID3D12Resource* staging, sample_pipeline_cache* cache);

inline std::vector<std::vector<std::byte>> collect_surface_readbacks(surface_readback_batch& batch)
{
    std::vector<std::vector<std::byte>> result;
    result.reserve(batch.packets.size());
    for (const auto& packet : batch.packets)
    {
        if (!packet.count || packet.first >= batch.planes.size() || packet.count > batch.planes.size() - packet.first)
            throw std::logic_error("Invalid surface readback packet");
        auto bytes = collect_download_plane(batch.planes[packet.first]).bytes;
        if (packet.merge_stencil)
        {
            if (packet.count != 2) throw std::logic_error("Missing batched stencil plane");
            const auto stencil = collect_download_plane(batch.planes[packet.first + 1]);
            if (bytes.size() != stencil.bytes.size() * 4)
                throw std::logic_error("Inconsistent batched depth/stencil geometry");
            // Same guest-word assembly used by pack_bound_guest_grid.
            for (size_t i = 0; i < stencil.bytes.size(); ++i) bytes[4 * i + 3] = stencil.bytes[i];
        }
        result.push_back(std::move(bytes));
    }
    batch.planes.clear();
    batch.packets.clear();
    batch.next_offset = 0;
    return result;
}

inline std::vector<readback_payload> map_surface_readbacks(surface_readback_batch& batch)
{
    std::vector<readback_payload> result;
    result.reserve(batch.packets.size());
    for(const auto& packet:batch.packets)
    {
        if(!packet.count || packet.first>=batch.planes.size() || packet.count>batch.planes.size()-packet.first)
            throw std::logic_error("Invalid mapped surface packet");
        if(packet.merge_stencil)
        {
            if(packet.count!=2)throw std::logic_error("Missing mapped stencil plane");
            auto bytes=collect_download_plane(batch.planes[packet.first]).bytes;
            const auto stencil=readback_payload::collect(batch.planes[packet.first+1]);
            if(bytes.size()!=stencil.size()*4)throw std::logic_error("Mapped depth/stencil geometry");
            for(size_t i=0;i<stencil.size();++i)bytes[4*i+3]=stencil[i];
            result.emplace_back(std::move(bytes));
        }
        else
        {
            if(packet.count!=1)throw std::logic_error("Unexpected mapped plane count");
            result.push_back(readback_payload::collect(batch.planes[packet.first]));
        }
    }
    batch.planes.clear();batch.packets.clear();
    // Earlier mappings remain live until all producers have been compared and
    // published. Never recycle their offsets for a later recording group.
    return result;
}
}
