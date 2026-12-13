#pragma once
#include <d3d12.h>
#include "D3D12ResourceLifetime.h"
#include <wrl/client.h>
#include <vector>
#include <algorithm>
namespace d3d12
{
inline bool depth_may_write(bool test,bool write,bool stencil){return (test&&write)||stencil;}
class feedback_cache
{
    struct entry{Microsoft::WRL::ComPtr<ID3D12Resource> source,snapshot;bool fresh=true;uint64_t bytes=0;};
    std::vector<entry> entries;
    uint64_t bytes=0;
    uint64_t budget;
public:
    explicit feedback_cache(uint64_t byte_budget=128ull*1024*1024):budget(byte_budget){}
    ID3D12Resource* find(ID3D12Resource* source) const{for(const auto& e:entries)if(e.source.Get()==source&&e.fresh)return e.snapshot.Get();return nullptr;}
    ID3D12Resource* recycle(ID3D12Resource* source) const{for(const auto& e:entries)if(e.source.Get()==source)return e.snapshot.Get();return nullptr;}
    void store(ID3D12Resource* source,ID3D12Resource* snapshot)
    {
        for(auto& e:entries)if(e.source.Get()==source){e.snapshot=snapshot;e.fresh=true;return;}
        Microsoft::WRL::ComPtr<ID3D12Device> device;if(FAILED(snapshot->GetDevice(IID_PPV_ARGS(&device))))return;
        const auto allocation=resource_allocation_bytes(device.Get(),snapshot);
        if(allocation>budget)return;
        while(!entries.empty()&&(entries.size()>=8||bytes>budget-allocation)){bytes-=entries.front().bytes;entries.erase(entries.begin());}
        entries.push_back({source,snapshot,true,allocation});bytes+=allocation;
    }
    void invalidate(ID3D12Resource* source){for(auto& e:entries)if(e.source.Get()==source)e.fresh=false;}
    void invalidate_all(){for(auto& e:entries)e.fresh=false;}
    void clear(){entries.clear();bytes=0;}
};
}
