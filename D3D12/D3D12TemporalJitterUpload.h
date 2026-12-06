#pragma once
#include "D3D12MotionShader.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <map>
namespace d3d12::temporal
{
struct jitter_upload_bank
{
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    std::uint64_t offset=0; // beginning of the immutable twin CBV allocation
};
// Keep mapped through submission: abandonment restores the exact old bytes
// without a second Map which could fail. Never use with already-submitted banks.
class jitter_upload_patch
{
    struct view { jitter_upload_bank bank;void* mapped=nullptr;std::array<float,2> old{}; };
    std::vector<view> views_;
    static constexpr std::size_t relative=offsetof(motion_gpu_constants::bank,scale)+4*sizeof(float);
    void release(bool restore)noexcept
    {
        for(auto& v:views_)if(v.mapped)
        {
            if(restore)std::memcpy(static_cast<char*>(v.mapped)+v.bank.offset+relative,v.old.data(),sizeof(v.old));
            D3D12_RANGE written{static_cast<SIZE_T>(v.bank.offset+relative),static_cast<SIZE_T>(v.bank.offset+relative+sizeof(v.old))};
            v.bank.resource->Unmap(0,&written);v.mapped=nullptr;
        }
    }
public:
    jitter_upload_patch(const jitter_upload_patch&)=delete;
    jitter_upload_patch& operator=(const jitter_upload_patch&)=delete;
    jitter_upload_patch(ID3D12Device* device,const std::vector<jitter_upload_bank>& banks,
        std::uint64_t recorded_epoch,std::uint64_t current_epoch,std::array<float,2> jitter)
    {
        if(!device||recorded_epoch!=current_epoch||banks.size()>16384)
            throw std::invalid_argument("Invalid/submitted jitter bank batch");
        for(float x:jitter)if(!std::isfinite(x)||std::fabs(x)>1)throw std::invalid_argument("Invalid bank jitter");
        std::map<ID3D12Resource*,std::map<std::uint64_t,bool>> ranges;
        for(const auto& bank:banks)
        {
            if(!bank.resource||bank.offset%256)throw std::invalid_argument("Invalid jitter bank alignment");
            const auto desc=bank.resource->GetDesc();
            if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER||bank.offset>desc.Width||sizeof(motion_gpu_constants)>desc.Width-bank.offset)
                throw std::invalid_argument("Jitter bank outside upload allocation");
            D3D12_HEAP_PROPERTIES hp{};D3D12_HEAP_FLAGS flags{};
            if(FAILED(bank.resource->GetHeapProperties(&hp,&flags))||hp.Type!=D3D12_HEAP_TYPE_UPLOAD)
                throw std::invalid_argument("Jitter requires an upload heap");
            Microsoft::WRL::ComPtr<ID3D12Device> owner;
            if(FAILED(bank.resource->GetDevice(IID_PPV_ARGS(&owner)))||owner.Get()!=device)
                throw std::invalid_argument("Foreign jitter upload device");
            if(!ranges[bank.resource.Get()].emplace(bank.offset,true).second)
                throw std::invalid_argument("Duplicate jitter bank");
        }
        for(const auto& resource:ranges)
        {
            std::uint64_t end=0;
            for(const auto& range:resource.second)
            {
                if(range.first<end)throw std::invalid_argument("Overlapping jitter banks");
                end=range.first+sizeof(motion_gpu_constants);
            }
        }
        views_.reserve(banks.size());
        try
        {
            // All metadata and maps succeed before the first byte is changed.
            for(const auto& bank:banks)
            {
                views_.push_back({bank});auto& v=views_.back();
                D3D12_RANGE read{static_cast<SIZE_T>(bank.offset+relative),static_cast<SIZE_T>(bank.offset+relative+sizeof(v.old))};
                if(FAILED(bank.resource->Map(0,&read,&v.mapped)))throw std::runtime_error("Cannot map jitter bank");
                std::memcpy(v.old.data(),static_cast<char*>(v.mapped)+bank.offset+relative,sizeof(v.old));
            }
        }
        catch(...){release(false);throw;}
        for(auto& v:views_)std::memcpy(static_cast<char*>(v.mapped)+v.bank.offset+relative,jitter.data(),sizeof(jitter));
    }
    // Call immediately after successful ExecuteCommandLists, before destruction.
    void submitted()noexcept{release(false);}
    ~jitter_upload_patch(){release(true);}
};
}
