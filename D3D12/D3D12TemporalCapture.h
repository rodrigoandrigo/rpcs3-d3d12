#pragma once
#include "D3D12TemporalScene.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <unordered_map>
namespace d3d12::temporal
{
// Optional CPU scene diagnostics. Pins prevent resource-pointer reuse while the
// CPU records refer to an incarnation. They do not replace command/fence owners.
class scene_capture
{
    bool enabled_ = false, incomplete_ = false;
    std::vector<scene_draw> draws_;
    std::unordered_map<ID3D12Resource*, Microsoft::WRL::ComPtr<ID3D12Resource>> pins_;
    std::uint64_t bytes_ = 0;
    scene_draw pending_{};
public:
    static constexpr std::size_t max_draws = 16384, max_resources = 128;
    static constexpr std::uint64_t max_bytes = 512ull * 1024 * 1024;
    void enable(bool enabled) { reset(); enabled_ = enabled; }
    bool active() const { return enabled_ && !incomplete_; }
    bool incomplete() const { return incomplete_; }
    std::size_t draw_count() const { return draws_.size(); }
    std::size_t resource_count() const { return pins_.size(); }
    void invalidate() { if(enabled_) incomplete_ = true; }
    void invalidate_if_pinned(ID3D12Resource* image)
    {
        if (pins_.contains(image)) invalidate();
    }
    void reset() { draws_.clear(); pins_.clear(); bytes_ = 0; pending_ = {}; incomplete_ = false; }
    void begin_draw() { if (!active()) return; pending_ = {}; if (draws_.size() >= max_draws) invalidate(); }
    std::uint64_t identify(ID3D12Device* device, ID3D12Resource* resource)
    {
        if (!active() || !resource) return 0;
        if (pins_.find(resource) == pins_.end())
        {
            const auto desc = resource->GetDesc();
            const auto allocation = device->GetResourceAllocationInfo(0,1,&desc);
            if (pins_.size() >= max_resources || allocation.SizeInBytes > max_bytes - bytes_)
            { invalidate(); return 0; }
            pins_.emplace(resource,resource); bytes_ += allocation.SizeInBytes;
        }
        return reinterpret_cast<std::uintptr_t>(resource);
    }
    void sample(ID3D12Device* device, unsigned slot, ID3D12Resource* resource)
    {
        if (!active() || slot >= pending_.sampled.size() || !resource) return;
        const auto desc = resource->GetDesc();
        const bool format = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
            desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
        pending_.sampled[slot] = {identify(device,resource),static_cast<std::uint32_t>(desc.Width),desc.Height,format};
    }
    void camera(const camera_constants& value) { if(active()) {pending_.camera = value; pending_.camera_present = true;} }
    void commit(ID3D12Device* device, ID3D12Resource* color, ID3D12Resource* depth,
        bool test, bool write, bool blend, unsigned mask)
    {
        if (!active()) return;
        pending_.color = identify(device,color); pending_.depth = identify(device,depth);
        pending_.depth_test = test; pending_.depth_write = write;
        pending_.blend = blend; pending_.color_mask = mask;
        if(active()) draws_.push_back(pending_);
    }
    Microsoft::WRL::ComPtr<ID3D12Resource> resource(std::uint64_t id)const
    {
        const auto found=pins_.find(reinterpret_cast<ID3D12Resource*>(static_cast<std::uintptr_t>(id)));
        return found==pins_.end()?Microsoft::WRL::ComPtr<ID3D12Resource>{}:found->second;
    }
    // Inspect a prospective copy before its GPU draw. The temporary record is
    // removed on every return; the actual draw will later occupy the same index.
    scene_status provisional_copy(ID3D12Device* device,ID3D12Resource* display,unsigned mask,
        unsigned width,unsigned height,selected_scene& output)
    {
        output={};if(!active()||draws_.size()>=max_draws)return scene_status::no_scene;
        auto copy=pending_;copy.color=identify(device,display);copy.color_mask=mask;
        copy.depth=0;copy.depth_test=copy.depth_write=copy.blend=false;copy.camera_present=false;
        if(!active())return scene_status::no_scene;
        draws_.push_back(copy);
        struct pop_guard{std::vector<scene_draw>& draws;~pop_guard(){draws.pop_back();}} pop{draws_};
        return select_scene(draws_,reinterpret_cast<std::uintptr_t>(display),width,height,output);
    }
    scene_status select(ID3D12Resource* display, unsigned width, unsigned height, selected_scene& output) const
    {
        output = {};
        if (!active()) return scene_status::no_scene;
        return select_scene(draws_,reinterpret_cast<std::uintptr_t>(display),width,height,output);
    }
};
}
