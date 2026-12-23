#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace d3d12
{
// Allocation geometry is immutable for an existing resource. Store the driver's
// result on that COM identity rather than querying layout again every frame.
inline constexpr GUID allocation_size_tag{0xcdb004bc,0xc978,0x45b6,{0x82,0x96,0x51,0x19,0xb5,0x8e,0x03,0x43}};
inline uint64_t resource_allocation_bytes(ID3D12Device* device,ID3D12Resource* resource)
{
    uint64_t bytes=0;UINT size=sizeof(bytes);
    if(SUCCEEDED(resource->GetPrivateData(allocation_size_tag,&size,&bytes))&&size==sizeof(bytes)&&bytes)return bytes;
    const auto desc=resource->GetDesc();bytes=device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
    if(!bytes||bytes==UINT64_MAX)throw std::runtime_error("Invalid GPU allocation footprint");
    resource->SetPrivateData(allocation_size_tag,sizeof(bytes),&bytes);return bytes;
}
// Adapted retirement/budget policy from ps3recomp: caches may forget an object,
// but recording/executing commands retain it to a verified completion boundary.
class gpu_references
{
    struct item { Microsoft::WRL::ComPtr<IUnknown> object; uint64_t bytes; };
    std::unordered_map<IUnknown*, item> objects;
    std::unordered_map<const void*, std::shared_ptr<const void>> retirement_tokens;
    uint64_t total = 0;
public:
    void hold(IUnknown* object, uint64_t bytes = 0)
    {
        if (!object || objects.find(object) != objects.end()) return;
        if (bytes > (std::numeric_limits<uint64_t>::max)() - total)
            throw std::overflow_error("GPU reference byte accounting overflow");
        objects.emplace(object, item{object, bytes});
        total += bytes;
    }
    void hold(ID3D12Device* device, ID3D12Resource* object)
    {
        if (!object || objects.find(object) != objects.end()) return;
        hold(object, resource_allocation_bytes(device,object));
    }
    // One token per logical owner across all slots that recorded it.
    // Each slot releases its copy at the same completion boundary as COM refs.
    void hold_retirement_token(const std::shared_ptr<const void>& token)
    {
        if (token) retirement_tokens.try_emplace(token.get(), token);
    }
    uint64_t bytes() const { return total; }
    size_t size() const { return objects.size(); }
    // Caller must have completed all commands borrowing these objects.
    void clear_completed() { objects.clear(); retirement_tokens.clear(); total = 0; }
};

// Counts cache-owned allocation footprints, not driver residency. Active GPU
// ownership is separate, so eviction never invalidates recorded commands.
class cache_budget
{
    struct entry { uint64_t bytes; std::list<uint64_t>::iterator age; };
    std::list<uint64_t> ages;
    std::unordered_map<uint64_t, entry> entries;
    uint64_t total = 0;
public:
    cache_budget() = default;
    cache_budget(const cache_budget&) = delete;
    cache_budget& operator=(const cache_budget&) = delete;
    void touch(uint64_t key)
    {
        auto it = entries.find(key);
        if (it != entries.end()) ages.splice(ages.end(), ages, it->second.age);
    }
    void erase(uint64_t key)
    {
        auto it = entries.find(key);
        if (it == entries.end()) return;
        total -= it->second.bytes; ages.erase(it->second.age); entries.erase(it);
    }
    void record(uint64_t key, uint64_t bytes)
    {
        auto it = entries.find(key);
        const uint64_t previous = it == entries.end() ? 0 : it->second.bytes;
        if (bytes > (std::numeric_limits<uint64_t>::max)() - (total - previous))
            throw std::overflow_error("Cache byte accounting overflow");
        if (it != entries.end())
        {
            total = total - previous + bytes; it->second.bytes = bytes; touch(key);
            return;
        }
        ages.push_back(key);
        try { entries.emplace(key, entry{bytes, std::prev(ages.end())}); }
        catch (...) { ages.pop_back(); throw; }
        total += bytes;
    }
    uint64_t bytes() const { return total; }
    std::optional<uint64_t> oldest() const
    {
        return ages.empty() ? std::nullopt : std::optional<uint64_t>(ages.front());
    }
};
}
