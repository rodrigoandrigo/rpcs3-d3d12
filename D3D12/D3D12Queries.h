#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>
#include <memory>
#include <algorithm>
#include <stdexcept>
#include <cstdint>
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
        unsigned used=0;
    };
public:
    struct sample
    {
        std::shared_ptr<page> owner;
        unsigned index=0;
        ID3D12CommandList* commands=nullptr;
        std::uint64_t fence=0;
    };
    using ticket=std::shared_ptr<sample>;
private:
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t sequence=0;
    std::vector<std::shared_ptr<page>> pages;
    std::vector<ticket> retired;
public:
    void init(ID3D12Device* d)
    {
        if (device) return;
        device=d;
        check(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
    }
    ticket begin(ID3D12GraphicsCommandList* commands)
    {
        // Recycle whole pages, so pending query indices never alias new draws.
        const auto completed=fence->GetCompletedValue();
        if(completed==UINT64_MAX)check(device->GetDeviceRemovedReason());
        retired.erase(std::remove_if(retired.begin(),retired.end(),[&](const ticket& t)
        { return t.use_count()==1 && t->fence && t->fence<=completed; }),retired.end());
        std::shared_ptr<page> selected;
        for (auto& p:pages)
        {
            if (p.use_count()==1) p->used=0;
            if (p->used<256) { selected=p; break; }
        }
        if (!selected)
        {
            selected=std::make_shared<page>();
            D3D12_QUERY_HEAP_DESC q{};q.Type=D3D12_QUERY_HEAP_TYPE_OCCLUSION;q.Count=256;
            check(device->CreateQueryHeap(&q,IID_PPV_ARGS(&selected->heap)));
            D3D12_HEAP_PROPERTIES h{};h.Type=D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC b{};b.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;b.Width=256*8;b.Height=1;b.DepthOrArraySize=1;b.MipLevels=1;b.SampleDesc.Count=1;b.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            check(device->CreateCommittedResource(&h,D3D12_HEAP_FLAG_NONE,&b,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&selected->results)));
            pages.push_back(selected);
        }
        auto t=std::make_shared<sample>();t->owner=selected;t->index=selected->used++;t->commands=commands;
        retired.push_back(t);
        commands->BeginQuery(selected->heap.Get(),D3D12_QUERY_TYPE_OCCLUSION,t->index);
        ++runtime::occlusion_segments;
        return t;
    }
    void end(ID3D12GraphicsCommandList* commands,const ticket& t)
    {
        commands->EndQuery(t->owner->heap.Get(),D3D12_QUERY_TYPE_OCCLUSION,t->index);
        commands->ResolveQueryData(t->owner->heap.Get(),D3D12_QUERY_TYPE_OCCLUSION,t->index,1,t->owner->results.Get(),t->index*8);
    }
    void submitted(ID3D12CommandQueue* queue,ID3D12CommandList* const* lists,unsigned count)
    {
        bool any=false;
        for (auto& t:retired)
            if (!t->fence && std::find(lists,lists+count,t->commands)!=lists+count)
            { t->fence=sequence+1;any=true; }
        if (any) check(queue->Signal(fence.Get(),++sequence));
    }
    bool ready(const ticket& t) const { const auto completed=fence->GetCompletedValue();if(completed==UINT64_MAX)check(device->GetDeviceRemovedReason());return t->fence && completed>=t->fence; }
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
        const SIZE_T offset=t->index*8;D3D12_RANGE range{offset,offset+8};void* data=nullptr;
        check(t->owner->results->Map(0,&range,&data));std::uint64_t value;
        std::memcpy(&value,static_cast<const char*>(data)+offset,8);
        const D3D12_RANGE written{0,0};t->owner->results->Unmap(0,&written);
        runtime::occlusion_readback_bytes+=8;
        return value;
    }
};
}
