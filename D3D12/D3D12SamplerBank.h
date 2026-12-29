#pragma once
#include <d3d12.h>
#include <cstdint>
#include "D3D12ResourceLifetime.h"
#include <array>
#include <cstring>
namespace d3d12
{
// Extends the current CPU descriptor cache. Its immutable source descriptors
// occupy spare slots in the existing CPU heaps; GPU-visible banks stay unchanged.
class cpu_descriptor_cache
{
    static constexpr UINT capacity=64;
    struct view_entry {Microsoft::WRL::ComPtr<ID3D12Resource> resource; D3D12_SHADER_RESOURCE_VIEW_DESC desc{}; bool valid=false;};
    std::array<view_entry,capacity> views{};
    std::array<D3D12_SAMPLER_DESC,capacity> samplers{};
    UINT sampler_count=0,sampler_next=0;
    cache_budget usage;
    ID3D12DescriptorHeap* view_heap=nullptr;
    ID3D12DescriptorHeap* sampler_heap=nullptr;
    UINT base=16;
    static constexpr uint64_t budget=64ull*1024*1024;
    D3D12_CPU_DESCRIPTOR_HANDLE handle(ID3D12DescriptorHeap* heap,UINT index,UINT stride) const
    {auto h=heap->GetCPUDescriptorHandleForHeapStart();h.ptr+=SIZE_T(base+index)*stride;return h;}
public:
    uint64_t view_hits=0,sampler_hits=0,view_creates=0,sampler_creates=0;
    void init(ID3D12DescriptorHeap* resources,ID3D12DescriptorHeap* states,UINT reserved=16)
    {view_heap=resources;sampler_heap=states;base=reserved;}
    void write_view(ID3D12Device* device,ID3D12Resource* resource,const D3D12_SHADER_RESOURCE_VIEW_DESC& desc,D3D12_CPU_DESCRIPTOR_HANDLE destination)
    {
        const UINT stride=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        for(UINT i=0;i<capacity;++i)if(views[i].valid&&views[i].resource.Get()==resource&&!std::memcmp(&views[i].desc,&desc,sizeof(desc)))
        {usage.touch(i);++view_hits;device->CopyDescriptorsSimple(1,destination,handle(view_heap,i,stride),D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);return;}
        const uint64_t bytes=resource?resource_allocation_bytes(device,resource):0;
        ++view_creates;
        if(bytes>budget){device->CreateShaderResourceView(resource,&desc,destination);return;}
        auto evict=[&]{const auto oldest=usage.oldest();if(!oldest)throw std::logic_error("Descriptor cache accounting");views[*oldest]={};usage.erase(*oldest);};
        while(usage.bytes()>budget-bytes)evict();
        UINT index=0;while(index<capacity&&views[index].valid)++index;
        if(index==capacity){index=static_cast<UINT>(*usage.oldest());evict();}
        auto source=handle(view_heap,index,stride);device->CreateShaderResourceView(resource,&desc,source);
        views[index]={resource,desc,true};usage.record(index,bytes);
        device->CopyDescriptorsSimple(1,destination,source,D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    void write_sampler(ID3D12Device* device,const D3D12_SAMPLER_DESC& desc,D3D12_CPU_DESCRIPTOR_HANDLE destination)
    {
        const UINT stride=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for(UINT i=0;i<sampler_count;++i)if(!std::memcmp(&samplers[i],&desc,sizeof(desc)))
        {++sampler_hits;device->CopyDescriptorsSimple(1,destination,handle(sampler_heap,i,stride),D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);return;}
        const UINT index=sampler_count<capacity?sampler_count++:sampler_next++%capacity;
        const auto source=handle(sampler_heap,index,stride);device->CreateSampler(&desc,source);samplers[index]=desc;++sampler_creates;
        device->CopyDescriptorsSimple(1,destination,source,D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }
};
inline constexpr GUID sampler_bank_tag{0x7297429e,0x0184,0x4f09,{0xb0,0x22,0x70,0x44,0x27,0x6c,0x03,0x43}};
inline constexpr GUID texture_bank_tag{0x7297429f,0x0184,0x4f09,{0xb0,0x22,0x70,0x44,0x27,0x6c,0x03,0x43}};
inline std::uint64_t& sampler_epoch(){static thread_local std::uint64_t epoch=1;return epoch;}
inline std::uint64_t& texture_epoch(){static thread_local std::uint64_t epoch=1;return epoch;}
inline thread_local std::uint64_t texture_bank_copies=0,texture_bank_reuses=0;
struct sampler_bank {std::uint64_t epoch=0,offset=0;};
struct sampler_selection {size_t offset;bool copy;};
inline sampler_selection select_descriptor_bank(ID3D12DescriptorHeap* heap,size_t next,REFGUID tag,std::uint64_t epoch)
{
    sampler_bank bank{};UINT bytes=sizeof(bank);
    if(SUCCEEDED(heap->GetPrivateData(tag,&bytes,&bank))&&bytes==sizeof(bank)&&bank.epoch==epoch)
        return {static_cast<size_t>(bank.offset),false};
    return {next,true};
}
inline sampler_selection select_sampler_bank(ID3D12DescriptorHeap* heap,size_t next)
{return select_descriptor_bank(heap,next,sampler_bank_tag,sampler_epoch());}
inline sampler_selection select_texture_bank(ID3D12DescriptorHeap* heap,size_t next)
{
    auto result=select_descriptor_bank(heap,next,texture_bank_tag,texture_epoch());
    if(result.copy)++texture_bank_copies;else ++texture_bank_reuses;
    return result;
}
inline void commit_sampler_bank(ID3D12DescriptorHeap* heap,size_t offset)
{const sampler_bank bank{sampler_epoch(),offset};heap->SetPrivateData(sampler_bank_tag,sizeof(bank),&bank);}
inline void reset_sampler_bank(ID3D12DescriptorHeap* heap){if(heap)heap->SetPrivateData(sampler_bank_tag,0,nullptr);}
inline void commit_texture_bank(ID3D12DescriptorHeap* heap,size_t offset)
{const sampler_bank bank{texture_epoch(),offset};heap->SetPrivateData(texture_bank_tag,sizeof(bank),&bank);}
inline void reset_texture_bank(ID3D12DescriptorHeap* heap){if(heap)heap->SetPrivateData(texture_bank_tag,0,nullptr);}
}
