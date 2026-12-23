#pragma once
#include "Emu/RSX/Core/RSXFrameProfileCounters.h"
#include "D3D12Presentation.h"
#include "D3D12HostDraw.h"
#include <functional>
#include <chrono>
#include <cstdio>
#include <dxgi1_2.h>

namespace d3d12::host
{
// D3D12 -> shared GPU texture -> D3D11 composition. Two independent shared
// fences prevent a later producer signal from satisfying an earlier consumer
// completion. Slots never reset an allocator or overwrite a texture in flight.
class gpu_presenter
{
    template<class T>using ptr=Microsoft::WRL::ComPtr<T>;
    struct slot
    {
        ptr<ID3D12Resource> image,source;ptr<ID3D11Texture2D> shared;
        ptr<ID3D11ShaderResourceView> view;ptr<ID3D12CommandAllocator> allocator;
        ptr<ID3D12GraphicsCommandList> commands;UINT64 ready=0,done=0;
    };
    std::array<slot,3> slots;
    ptr<ID3D12Device> device;ptr<ID3D12CommandQueue> queue;
    ptr<ID3D12Fence> ready,done;ptr<ID3D11Fence> ready11,done11;
    ptr<ID3D11Device5> host;ptr<ID3D11DeviceContext4> context;
    ptr<ID3D11Device> host_base;
    ptr<ID3D11Texture2D> output;ptr<ID3D11RenderTargetView> target;
    UINT64 next_ready=0,next_done=0,serial=0;UINT width=0,height=0;DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;
    renderer drawing;
    void share_fence(ID3D12Fence* source,ptr<ID3D11Fence>& destination)
    {
        HANDLE handle=nullptr;check(device->CreateSharedHandle(source,nullptr,GENERIC_ALL,nullptr,&handle));
        HRESULT hr=host->OpenSharedFence(handle,IID_PPV_ARGS(&destination));CloseHandle(handle);check(hr);
    }
    static void wait(ID3D12Fence* fence,UINT64 value)
    {
        if(!fence||!value||fence->GetCompletedValue()>=value)return;
        HANDLE event=CreateEventEx(nullptr,nullptr,0,EVENT_MODIFY_STATE|SYNCHRONIZE);
        if(!event)throw std::runtime_error("GPU host fence event failed");
        HRESULT hr=fence->SetEventOnCompletion(value,event);DWORD result=FAILED(hr)?WAIT_FAILED:WaitForSingleObjectEx(event,10000,FALSE);CloseHandle(event);check(hr);
        if(result!=WAIT_OBJECT_0)throw std::runtime_error("GPU host teardown fence failed");
    }
    void reset()
    {
        if(context)context->Flush();
        wait(ready.Get(),next_ready);wait(done.Get(),next_done);
        slots={};output.Reset();target.Reset();ready11.Reset();done11.Reset();ready.Reset();done.Reset();device.Reset();queue.Reset();serial=0;
    }
    void setup(const presentation_context::published_frame& frame,ID3D11Device* d,ID3D11DeviceContext* c)
    {
        reset();host_base=d;check(d->QueryInterface(IID_PPV_ARGS(&host)));check(c->QueryInterface(IID_PPV_ARGS(&context)));
        ptr<IDXGIDevice> dx;ptr<IDXGIAdapter> adapter;check(d->QueryInterface(IID_PPV_ARGS(&dx)));check(dx->GetAdapter(&adapter));DXGI_ADAPTER_DESC desc{};check(adapter->GetDesc(&desc));
        const auto luid=frame.device->GetAdapterLuid();if(std::memcmp(&luid,&desc.AdapterLuid,sizeof(luid)))throw std::runtime_error("GPU presenter adapter mismatch");
        device=frame.device;queue=frame.queue;auto image_desc=frame.image->GetDesc();width=UINT(image_desc.Width);height=image_desc.Height;format=image_desc.Format;
        check(device->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&ready)));check(device->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&done)));
        next_ready=next_done=0;share_fence(ready.Get(),ready11);share_fence(done.Get(),done11);
        for(auto& s:slots)
        {
            D3D11_TEXTURE2D_DESC td{};td.Width=width;td.Height=height;td.MipLevels=td.ArraySize=1;td.Format=format;td.SampleDesc.Count=1;td.Usage=D3D11_USAGE_DEFAULT;td.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;td.MiscFlags=D3D11_RESOURCE_MISC_SHARED_NTHANDLE|D3D11_RESOURCE_MISC_SHARED;
            check(host->CreateTexture2D(&td,nullptr,&s.shared));
            ptr<IDXGIResource1> resource;check(s.shared.As(&resource));
            HANDLE handle=nullptr;check(resource->CreateSharedHandle(nullptr,DXGI_SHARED_RESOURCE_READ|DXGI_SHARED_RESOURCE_WRITE,nullptr,&handle));
            HRESULT hr=device->OpenSharedHandle(handle,IID_PPV_ARGS(&s.image));CloseHandle(handle);check(hr);
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};view.Format=format;view.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2DARRAY;view.Texture2DArray.MipLevels=1;view.Texture2DArray.ArraySize=1;
            check(host->CreateShaderResourceView(s.shared.Get(),&view,&s.view));
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&s.allocator)));
            check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,s.allocator.Get(),nullptr,IID_PPV_ARGS(&s.commands)));check(s.commands->Close());
        }
        D3D11_TEXTURE2D_DESC td{};td.Width=width;td.Height=height;td.MipLevels=td.ArraySize=1;td.Format=DXGI_FORMAT_B8G8R8A8_UNORM;td.SampleDesc.Count=1;td.Usage=D3D11_USAGE_DEFAULT;td.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
        check(d->CreateTexture2D(&td,nullptr,&output));check(d->CreateRenderTargetView(output.Get(),nullptr,&target));drawing.init(d);
    }
public:
    UINT64 copied=0,busy_skips=0;
    ~gpu_presenter(){try{reset();}catch(...){}}
    struct result {ID3D11Texture2D* texture=nullptr;bool fresh=false;UINT width=0,height=0;UINT64 serial=0;};
    result update(presentation_context& publication,ID3D11Device* d,ID3D11DeviceContext* c,
        const std::function<void(renderer&,ID3D11DeviceContext*,ID3D11RenderTargetView*,std::shared_ptr<ui::snapshot>)>& overlay={})
    {
        auto frame=publication.acquire_color_frame();
        if(!frame.image||!frame.device||!frame.queue)return {};
        if(frame.color_space!=output_color_space::srgb)throw std::runtime_error("GPU host expects SDR publication");
        const auto desc=frame.image->GetDesc();
        if(device.Get()!=frame.device.Get()||queue.Get()!=frame.queue.Get()||host_base.Get()!=d||width!=desc.Width||height!=desc.Height||format!=desc.Format)setup(frame,d,c);
        if(serial==frame.serial)return {output.Get(),false,width,height,serial};
        slot* selected=nullptr;
        for(auto& s:slots)if(ready->GetCompletedValue()>=s.ready&&done->GetCompletedValue()>=s.done){selected=&s;break;}
        if(!selected){++busy_skips;return {serial?output.Get():nullptr,false,width,height,serial};}
        auto& s=*selected;s.source=frame.image;check(s.allocator->Reset());check(s.commands->Reset(s.allocator.Get(),nullptr));
        auto transition=[](ID3D12Resource* image,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to){D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition={image,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,from,to};return b;};
        std::array barriers{transition(frame.image.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE),transition(s.image.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST)};
        s.commands->ResourceBarrier(2,barriers.data());s.commands->CopyResource(s.image.Get(),frame.image.Get());
        for(auto& b:barriers)std::swap(b.Transition.StateBefore,b.Transition.StateAfter);s.commands->ResourceBarrier(2,barriers.data());check(s.commands->Close());
        ID3D12CommandList* lists[]{s.commands.Get()};
        {
            rsx::frame_profile::scope operation(rsx::frame_profile::metric::d3d12_gpu_host_present_submit);
            queue->ExecuteCommandLists(1, lists);
        }
        s.ready=++next_ready;check(queue->Signal(ready.Get(),s.ready));
        check(context->Wait(ready11.Get(),s.ready));drawing.blit(c,target.Get(),s.view.Get(),width,height);
        if(overlay)overlay(drawing,c,target.Get(),frame.overlay);
        ID3D11ShaderResourceView* null=nullptr;c->PSSetShaderResources(0,1,&null);c->OMSetRenderTargets(0,nullptr,nullptr);
        s.done=++next_done;check(context->Signal(done11.Get(),s.done));c->Flush();serial=frame.serial;++copied;publication.set_gpu_consumer(true);
        return {output.Get(),true,width,height,serial};
    }
};
}
