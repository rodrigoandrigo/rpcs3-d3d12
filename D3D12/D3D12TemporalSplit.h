#pragma once
#include "D3D12TemporalScene.h"
#include "D3D12CommandSegments.h"
#include <optional>
namespace d3d12::temporal
{
struct copy_boundary
{
    std::uint64_t tag=0,submission_epoch=0;
    std::size_t motion_candidates=0,jitter_draws=0;
    Microsoft::WRL::ComPtr<ID3D12Resource> display,scene,depth,motion_raw;
    D3D12_RESOURCE_STATES scene_state=D3D12_RESOURCE_STATE_GENERIC_READ;
    D3D12_RESOURCE_STATES depth_state=D3D12_RESOURCE_STATE_GENERIC_READ;
};
// Selection must describe the same resource incarnations at the same final
// copy. Any prior submission prevents later patching of a suffix's jitter.
inline std::optional<copy_boundary> select_copy_boundary(const std::vector<copy_boundary>& boundaries,
    const selected_scene& scene,ID3D12Resource* display,std::uint64_t frame_epoch,
    std::uint64_t current_epoch,const d3d12::command_segments& commands,bool previous_frame_pending=false)
{
    if(previous_frame_pending||!display||frame_epoch!=current_epoch)return {};
    for(const auto& boundary:boundaries)
        if(boundary.tag==scene.copy_draw&&boundary.submission_epoch==frame_epoch&&
            boundary.display.Get()==display&&reinterpret_cast<std::uintptr_t>(boundary.scene.Get())==scene.surface.id&&
            reinterpret_cast<std::uintptr_t>(boundary.depth.Get())==scene.depth&&commands.has_boundary(boundary.tag))return boundary;
    return {};
}
}
