#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <stdexcept>
#include <functional>
namespace d3d12
{
struct command_segment
{
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commands;
    std::uint64_t boundary=0,incarnation=0;
};
// Replace exactly the closed segment between two adjacent split boundaries.
// Without an accepted replacement, ordinary submission executes that segment.
struct command_replacement
{
    command_segment segment;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> expected_original;
    std::uint64_t before_boundary=0,expected_incarnation=0;
};
inline std::uint64_t command_segment_incarnation()
{
    static std::atomic<std::uint64_t> next{1};auto value=next.load(std::memory_order_relaxed);
    while(value!=UINT64_MAX)
        if(next.compare_exchange_weak(value,value+1,std::memory_order_relaxed))return value;
    return 0;
}
// One storage slot's pending prefix and GPU-retained command owners. Splitting
// never resets an allocator/list that owns an unsubmitted prefix. Callers retain
// resources/descriptors separately and clear retired owners only after a fence.
class command_segments
{
    std::array<command_segment,64> pending_{};
    std::array<command_segment,66> retired_{};
    std::size_t count_=0,retired_count_=0;
    std::size_t interval_index(std::uint64_t before,std::uint64_t after)const
    {
        for(std::size_t i=1;i<count_;++i)if(pending_[i-1].boundary==before&&pending_[i].boundary==after)return i;
        return count_;
    }
public:
    command_segments()=default;
    command_segments(const command_segments&)=delete;
    command_segments& operator=(const command_segments&)=delete;
    bool has_boundary(std::uint64_t tag)const{for(std::size_t i=0;i<count_;++i)if(pending_[i].boundary==tag)return true;return false;}
    bool has_interval(std::uint64_t before,std::uint64_t after)const{return interval_index(before,after)<count_;}
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> interval_commands(std::uint64_t before,std::uint64_t after)const
    {const auto index=interval_index(before,after);return index<count_?pending_[index].commands:Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>{};}
    std::uint64_t interval_incarnation(std::uint64_t before,std::uint64_t after)const
    {const auto index=interval_index(before,after);return index<count_?pending_[index].incarnation:0;}
    std::size_t pending()const{return count_;}
    std::size_t retained()const{return retired_count_;}
    HRESULT split(ID3D12Device* device,Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& allocator,
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>& current,std::uint64_t boundary)
    {
        if(!device||!allocator||!current)return E_INVALIDARG;
        if(count_+retired_count_>=pending_.size())return S_FALSE;
        for(std::size_t i=0;i<count_;++i)if(pending_[i].boundary==boundary)return S_FALSE;
        // Allocate first: allocation failure leaves the original list recording.
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> next_allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> next;
        HRESULT hr=device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&next_allocator));if(FAILED(hr))return hr;
        hr=device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,next_allocator.Get(),nullptr,IID_PPV_ARGS(&next));if(FAILED(hr))return hr;
        const auto incarnation=command_segment_incarnation();if(!incarnation)return E_FAIL;
        hr=current->Close();if(FAILED(hr))return hr;
        pending_[count_++]={allocator,current,boundary,incarnation};allocator=std::move(next_allocator);current=std::move(next);return S_OK;
    }
    // Tail and insertion must already be closed. An insertion is placed after
    // the matching closed prefix, before its following guest copy/HUD segment.
    // The complete batch is one Execute call, preserving cross-list ordering.
    bool submit(ID3D12CommandQueue* queue,ID3D12GraphicsCommandList* tail=nullptr,
        const command_segment* insertion=nullptr,const command_replacement* replacement=nullptr,
        const std::function<void(ID3D12CommandList* const*,UINT)>& on_submit={},
        const std::function<void(ID3D12GraphicsCommandList* const*,UINT)>& before_submit={})
    {
        if(!queue)throw std::invalid_argument("Missing command queue");
        bool found=!insertion;
        if(insertion)
        {
            if(!insertion->allocator||!insertion->commands)throw std::invalid_argument("Invalid command insertion owner");
            for(std::size_t i=0;i<count_;++i)found=found||pending_[i].boundary==insertion->boundary;
            if(!found)throw std::invalid_argument("Missing temporal command boundary");
        }
        std::size_t replaced=count_;
        if(replacement)
        {
            const auto& segment=replacement->segment;
            if(!segment.allocator||!segment.commands)throw std::invalid_argument("Invalid command replacement owner");
            replaced=interval_index(replacement->before_boundary,segment.boundary);
            if(replaced==count_)throw std::invalid_argument("Replacement is not an isolated pending interval");
            if(!replacement->expected_original||replacement->expected_original.Get()!=pending_[replaced].commands.Get()||
                !replacement->expected_incarnation||replacement->expected_incarnation!=pending_[replaced].incarnation)
                throw std::invalid_argument("Replacement does not identify the original command incarnation");
            if(segment.commands.Get()==tail||(insertion&&segment.commands.Get()==insertion->commands.Get()))
                throw std::invalid_argument("Aliased replacement/insertion/tail");
        }
        for(std::size_t i=0;i<count_;++i)
            if(pending_[i].commands.Get()==tail || (insertion&&pending_[i].commands.Get()==insertion->commands.Get())||
                (replacement&&pending_[i].commands.Get()==replacement->segment.commands.Get()))
                throw std::invalid_argument("Aliased command segment");
        if(insertion&&tail==insertion->commands.Get())throw std::invalid_argument("Aliased command insertion/tail");
        if(retired_count_+count_+(insertion?1:0)+(replacement?1:0)>retired_.size())throw std::logic_error("Command owner capacity exceeded");
        std::array<ID3D12CommandList*,66> lists{};UINT size=0;
        for(std::size_t i=0;i<count_;++i)
        {
            lists[size++]=i==replaced?replacement->segment.commands.Get():pending_[i].commands.Get();
            if(insertion&&pending_[i].boundary==insertion->boundary)lists[size++]=insertion->commands.Get();
        }
        if(tail)lists[size++]=tail;
        if(!size)return false;
        if(before_submit)
        {
            std::array<ID3D12GraphicsCommandList*,66> closed{};
            for(UINT i=0;i<size;++i)
                closed[i]=static_cast<ID3D12GraphicsCommandList*>(lists[i]); // all entries came from direct graphics lists
            before_submit(closed.data(),size);
        }
        queue->ExecuteCommandLists(size,lists.data());
        // Execute has already happened. Commit retained owners before a
        // fallible observer (such as the query/fence notifier) can throw.
        for(std::size_t i=0;i<count_;++i){retired_[retired_count_++]=std::move(pending_[i]);pending_[i]={};}
        count_=0;if(insertion)retired_[retired_count_++]=*insertion;
        if(replacement)retired_[retired_count_++]=replacement->segment;
        if(on_submit)on_submit(lists.data(),size);
        return true;
    }
    void clear_completed()
    {
        if(count_)throw std::logic_error("Unsubmitted command prefix cannot be reset");
        for(std::size_t i=0;i<retired_count_;++i)retired_[i]={};retired_count_=0;
    }
    // Shutdown only: the queue has completed, and the remaining unsubmitted
    // work is intentionally discarded rather than executed during destruction.
    void discard_after_completion()
    {for(std::size_t i=0;i<count_;++i)pending_[i]={};count_=0;clear_completed();}
};
}
