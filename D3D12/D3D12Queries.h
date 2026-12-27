#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>
#include <memory>
#include <algorithm>
#include <stdexcept>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <iterator>
#include <cstring>
#include "D3D12RuntimeStatus.h"

namespace d3d12
{
// Query results are eight-byte GPU reports, never a download of a depth image.
// A slot can be recycled only after both its consumer and its GPU fence retire.
class query_pool
{
    template<class T> using ComPtr=Microsoft::WRL::ComPtr<T>;
    static void check(HRESULT hr) { if (FAILED(hr)) throw std::runtime_error("D3D12 occlusion query HRESULT " + std::to_string(unsigned(hr))); }
    struct page
    {
        ComPtr<ID3D12QueryHeap> heap;
        ComPtr<ID3D12Resource> results;
        const std::byte* mapped=nullptr;
        unsigned used=0;
        ~page()
        {
            if(mapped){const D3D12_RANGE written{0,0};results->Unmap(0,&written);}
        }
    };
public:
    struct sample
    {
        std::shared_ptr<page> owner;
        unsigned index=0;
        ID3D12CommandList* commands=nullptr;
        std::uint64_t fence=0;
        bool ended=false;
        bool deferred=false;
    };
    using ticket=std::shared_ptr<sample>;
private:
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t sequence=0;
    std::vector<std::shared_ptr<page>> pages;
    std::vector<ticket> retired;
    // Retired owns these samples until a submission assigns a fence. Keeping
    // this frontier separate avoids revisiting all consumer-held GPU reports
    // on every semaphore submission.
    std::vector<sample*> unsubmitted;
    std::size_t current_page=SIZE_MAX;
    std::uint64_t result_maps=0,retirement_visits=0,submission_visits=0;
    bool deferred_resolve=true;
    ID3D12GraphicsCommandList* recording_commands=nullptr;
    unsigned recording_queries=0;
    static constexpr unsigned inline_query_limit=32;
    struct resolve_batch
    {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        std::uint64_t fence=0;
    };
    std::vector<resolve_batch> resolve_batches;
    std::uint64_t resolve_calls=0,auxiliary_submissions=0;
public:
    struct statistics {std::uint64_t result_maps,retirement_visits,submission_visits,resolve_calls,auxiliary_submissions;std::size_t pages,resolve_batches;};
    statistics stats() const{return {result_maps,retirement_visits,submission_visits,resolve_calls,auxiliary_submissions,pages.size(),resolve_batches.size()};}
    void init(ID3D12Device* d,bool batch_resolves=true)
    {
        if (device) return;
        device=d;
        deferred_resolve=batch_resolves;
        check(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
    }
    ticket begin(ID3D12GraphicsCommandList* commands)
    {
        std::shared_ptr<page> selected;
        if(current_page<pages.size() && pages[current_page]->used<256)
            selected=pages[current_page];
        else
        {
            // Recycle whole pages only at an allocation boundary. Scanning
            // every retained sample for every draw made this path quadratic.
            const auto completed=fence->GetCompletedValue();
            if(completed==UINT64_MAX){check(device->GetDeviceRemovedReason());throw std::runtime_error("Invalid D3D12 query fence");}
            retired.erase(std::remove_if(retired.begin(),retired.end(),[&](const ticket& t)
            { ++retirement_visits;return t.use_count()==1 && t->fence && t->fence<=completed; }),retired.end());
            for(std::size_t i=0;i<pages.size();++i)
            {
                auto& p=pages[i];
                if(p.use_count()==1)p->used=0;
                if(p->used<256){selected=p;current_page=i;break;}
            }
        }
        if (!selected)
        {
            selected=std::make_shared<page>();
            D3D12_QUERY_HEAP_DESC q{};q.Type=D3D12_QUERY_HEAP_TYPE_OCCLUSION;q.Count=256;
            check(device->CreateQueryHeap(&q,IID_PPV_ARGS(&selected->heap)));
            D3D12_HEAP_PROPERTIES h{};h.Type=D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC b{};b.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;b.Width=256*8;b.Height=1;b.DepthOrArraySize=1;b.MipLevels=1;b.SampleDesc.Count=1;b.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            check(device->CreateCommittedResource(&h,D3D12_HEAP_FLAG_NONE,&b,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&selected->results)));
            // READBACK heaps support persistent mapping. The submission fence
            // still gates every CPU load; Map/Unmap are not GPU synchronization.
            const D3D12_RANGE read{0,256*8};void* mapped=nullptr;
            check(selected->results->Map(0,&read,&mapped));
            selected->mapped=static_cast<const std::byte*>(mapped);++result_maps;
            current_page=pages.size();
            pages.push_back(selected);
        }
        auto t=std::make_shared<sample>();t->owner=selected;t->index=selected->used++;t->commands=commands;
        if(recording_commands!=commands){recording_commands=commands;recording_queries=0;}
        // Small report-dependent submissions should not pay for another
        // ExecuteCommandLists. Defer only the dense suffix of a recording.
        t->deferred=deferred_resolve && ++recording_queries>inline_query_limit;
        retired.push_back(t);
        unsubmitted.push_back(t.get());
        commands->BeginQuery(selected->heap.Get(),D3D12_QUERY_TYPE_OCCLUSION,t->index);
        ++runtime::occlusion_segments;
        return t;
    }
    void end(ID3D12GraphicsCommandList* commands,const ticket& t)
    {
        if(t->commands!=commands || t->ended || t->fence)throw std::logic_error("Mismatched D3D12 query end");
        commands->EndQuery(t->owner->heap.Get(),D3D12_QUERY_TYPE_OCCLUSION,t->index);
        t->ended=true;
        if(!t->deferred)
        {
            commands->ResolveQueryData(t->owner->heap.Get(),D3D12_QUERY_TYPE_OCCLUSION,t->index,1,t->owner->results.Get(),t->index*8);
            ++resolve_calls;
        }
    }
    void submitted(ID3D12CommandQueue* queue,ID3D12CommandList* const* lists,unsigned count)
    {
        if(unsubmitted.empty() || !count)return;
        const auto matches=[&](const sample* t){return std::find(lists,lists+count,t->commands)!=lists+count;};
        std::vector<sample*> pending;
        for(auto* t:unsubmitted)
        {
            ++submission_visits;
            if(!matches(t))continue;
            if(!t->ended)throw std::logic_error("Submitting an open D3D12 query");
            pending.push_back(t);
        }
        if(pending.empty())return;
        if(std::any_of(pending.begin(),pending.end(),[](const sample* t){return t->deferred;}))
        {
            pending.erase(std::remove_if(pending.begin(),pending.end(),[](const sample* t){return !t->deferred;}),pending.end());
            // Resolve after all producer lists in this submission. Resolving
            // after each individual draw serializes the GPU query pipeline.
            // Query indices from other/unsubmitted lists are never included.
            std::sort(pending.begin(),pending.end(),[](const sample* a,const sample* b)
            {return a->owner.get()==b->owner.get()?a->index<b->index:std::less<page*>{}(a->owner.get(),b->owner.get());});
            const auto completed=fence->GetCompletedValue();
            if(completed==UINT64_MAX){check(device->GetDeviceRemovedReason());throw std::runtime_error("Invalid D3D12 query fence");}
            auto available=std::find_if(resolve_batches.begin(),resolve_batches.end(),[&](const resolve_batch& b){return b.fence<=completed;});
            if(available==resolve_batches.end() && resolve_batches.size()>=64)
            {
                auto oldest=std::min_element(resolve_batches.begin(),resolve_batches.end(),[](const auto& a,const auto& b){return a.fence<b.fence;});
                auto completion=std::make_shared<sample>();completion->fence=oldest->fence;wait(completion);
                available=oldest;
            }
            if(available==resolve_batches.end())
            {
                resolve_batch batch;
                check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&batch.allocator)));
                check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,batch.allocator.Get(),nullptr,IID_PPV_ARGS(&batch.commands)));
                resolve_batches.push_back(std::move(batch));available=std::prev(resolve_batches.end());
            }
            else
            {
                check(available->allocator->Reset());
                check(available->commands->Reset(available->allocator.Get(),nullptr));
            }
            for(std::size_t first=0;first<pending.size();)
            {
                auto last=first+1;
                while(last<pending.size() && pending[last]->owner==pending[first]->owner && pending[last]->index==pending[last-1]->index+1)++last;
                const auto* t=pending[first];
                available->commands->ResolveQueryData(t->owner->heap.Get(),D3D12_QUERY_TYPE_OCCLUSION,t->index,static_cast<UINT>(last-first),t->owner->results.Get(),t->index*8);
                ++resolve_calls;first=last;
            }
            check(available->commands->Close());
            ID3D12CommandList* resolving[]{available->commands.Get()};queue->ExecuteCommandLists(1,resolving);
            ++auxiliary_submissions;
            available->fence=sequence+1;
        }
        check(queue->Signal(fence.Get(),sequence+1));++sequence;
        if(recording_commands && std::find(lists,lists+count,recording_commands)!=lists+count)
        {recording_commands=nullptr;recording_queries=0;}
        unsubmitted.erase(std::remove_if(unsubmitted.begin(),unsubmitted.end(),[&](sample* t)
        {if(!matches(t))return false;t->fence=sequence;return true;}),unsubmitted.end());
    }
    bool ready(const ticket& t) const { const auto completed=fence->GetCompletedValue();if(completed==UINT64_MAX){check(device->GetDeviceRemovedReason());throw std::runtime_error("Invalid D3D12 query fence");}return t->fence && completed>=t->fence; }
    void wait(const ticket& t)
    {
        if (!t->fence) throw std::logic_error("Unsubmitted D3D12 occlusion query");
        if (ready(t)) return;
        ++runtime::occlusion_waits;
        HANDLE event=CreateEventExW(nullptr,nullptr,0,EVENT_ALL_ACCESS);
        if (!event) check(HRESULT_FROM_WIN32(GetLastError()));
        const auto hr=fence->SetEventOnCompletion(t->fence,event);
        const auto result=SUCCEEDED(hr)?WaitForSingleObjectEx(event,10000,FALSE):WAIT_FAILED;
        CloseHandle(event);check(hr);check(device->GetDeviceRemovedReason());
        if (result!=WAIT_OBJECT_0) throw std::runtime_error("D3D12 occlusion fence timeout");
    }
    std::uint64_t read(const ticket& t)
    {
        if (!ready(t)) throw std::logic_error("D3D12 occlusion result before GPU completion");
        const SIZE_T offset=t->index*8;std::uint64_t value;
        std::memcpy(&value,t->owner->mapped+offset,8);
        runtime::occlusion_readback_bytes+=8;
        return value;
    }
};
}
