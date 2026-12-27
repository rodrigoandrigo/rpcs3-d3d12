#pragma once
#include "D3D12ResourceStates.h"
#include "D3D12FormatContract.h"
#include "D3D12TransferCompute.h"
#include "Emu/RSX/Core/RSXFrameProfileCounters.h"

#include <d3d12.h>
#include <wrl/client.h>
#include <cstddef>
#include <functional>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>
#include <span>

namespace d3d12
{
// Script-triggered probe. Accessed only by the renderer command thread.
struct captured_cube
{
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    UINT shader=0, unit=0, mapping=0;
};
struct cube_capture_state
{
    bool active=false;
    std::vector<captured_cube> images;
};
inline cube_capture_state& diagnostic_cube_capture()
{
    static cube_capture_state state;
    return state;
}
struct readback_plane
{
    std::vector<std::byte> bytes;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT width = 0, height = 0;
    std::size_t row_bytes = 0;
};

inline void readback_check(HRESULT result)
{
    if (FAILED(result)) throw std::runtime_error("D3D12 readback failed: " + std::to_string(static_cast<unsigned long>(result)));
}

// Recording and collection are separate so independent native planes share
// one queue submission and one fence. Each request owns its staging and compute
// resources until completion; two pending planes must never alias staging.
struct readback_request
{
    Microsoft::WRL::ComPtr<ID3D12Resource> source, staging;
    std::shared_ptr<gpu_transfer> processing;
    std::shared_ptr<void> temporary;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows=0;
    UINT64 row_bytes=0, staging_size=0;
    bool completed=false;
};
inline thread_local std::uint64_t readback_submissions=0, readback_planes=0;
inline readback_request record_download_plane(ID3D12Device* device,
    ID3D12GraphicsCommandList* commands, ID3D12Resource* source,
    D3D12_RESOURCE_STATES state, UINT subresource,
    ID3D12Resource* reusable_staging=nullptr, const D3D12_BOX* color_region=nullptr,
    const transfer_transform* transform=nullptr)
{
    using Microsoft::WRL::ComPtr;
    if (!device || !commands || !source)
        throw std::invalid_argument("Readback requires a device, command list and source");
    const auto desc = source->GetDesc();
    if (desc.SampleDesc.Count != 1) throw std::runtime_error("Readback requires a single-sample surface");
    if (subresource >= format_contract::subresource_count(device, desc))
        throw std::invalid_argument("Readback subresource outside mips, layers or planes");
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_bytes = 0, size = 0;
    auto layout = desc;
    if (color_region)
    {
        const auto& box = *color_region;
        // Only typed, uncompressed 2D color targets can be cropped:
        // blit color or typed R8_UINT/R32_FLOAT expanded sample scratch.
        // Native depth/stencil, arrays and planar surfaces remain whole.
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || subresource ||
            desc.DepthOrArraySize != 1 || desc.MipLevels != 1 ||
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
            (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM &&
                desc.Format != DXGI_FORMAT_B5G6R5_UNORM && desc.Format != DXGI_FORMAT_R8G8_UNORM &&
                desc.Format != DXGI_FORMAT_R8_UINT && desc.Format != DXGI_FORMAT_R32_FLOAT) ||
            box.front != 0 || box.back != 1 || box.left >= box.right || box.top >= box.bottom ||
            box.right > desc.Width || box.bottom > desc.Height)
            throw std::invalid_argument("Invalid D3D12 color readback rectangle");
        layout.Width = box.right - box.left;
        layout.Height = box.bottom - box.top;
    }
    device->GetCopyableFootprints(&layout, subresource, 1, 0, &footprint, &rows, &row_bytes, &size);
    UINT64 padded_end = 0;
    if (size > SIZE_MAX || !format_contract::checked_footprint(footprint, rows, row_bytes, size, padded_end))
        throw std::runtime_error("Invalid D3D12 readback footprint");
    auto processing=transform?prepare_gpu_transfer(device,footprint,rows,row_bytes,size,*transform):nullptr;
    const auto staging_size=processing?processing->aligned_bytes:size;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = staging_size;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> staging;
    if (reusable_staging)
    {
        D3D12_HEAP_PROPERTIES properties{};
        readback_check(reusable_staging->GetHeapProperties(&properties,nullptr));
        const auto reusable = reusable_staging->GetDesc();
        if (properties.Type != D3D12_HEAP_TYPE_READBACK || reusable.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
            throw std::invalid_argument("Reusable readback staging must be a READBACK buffer");
        ComPtr<ID3D12Device> owner;
        readback_check(reusable_staging->GetDevice(IID_PPV_ARGS(owner.GetAddressOf())));
        if (owner.Get() != device)
        {
            ComPtr<IUnknown> owner_identity, device_identity;
            readback_check(owner.As(&owner_identity));
            readback_check(device->QueryInterface(IID_PPV_ARGS(device_identity.GetAddressOf())));
            if (owner_identity != device_identity)
                throw std::invalid_argument("Reusable readback staging belongs to another device");
        }
        if (reusable.Width >= staging_size) staging = reusable_staging;
    }
    // Completion is fenced and all CPU bytes are copied before return. A
    // caller may borrow an idle readback heap at offset 0 on successive calls.
    // Planes larger than that heap retain the standalone allocation fallback.
    if (!staging)
        readback_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(staging.GetAddressOf())));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {source, subresource, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    d3d12::barriers::record(commands,1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = processing?processing->input.Get():staging.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION origin{};
    origin.pResource = source;
    origin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    origin.SubresourceIndex = subresource;
    commands->CopyTextureRegion(&destination, 0, 0, 0, &origin, color_region);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    d3d12::barriers::record(commands,1, &barrier);
    if(processing)
    {
        record_gpu_transfer(commands,*processing);
        commands->CopyBufferRegion(staging.Get(),0,processing->output.Get(),0,processing->aligned_bytes);
    }
    return {source,staging,processing,{},footprint,rows,row_bytes,staging_size,false};
}

inline void complete_download_planes(ID3D12Device* device, ID3D12CommandQueue* queue,
    ID3D12GraphicsCommandList* commands, std::span<readback_request> requests,
    const std::function<void(ID3D12GraphicsCommandList*)>& submit={})
{
    if(requests.empty())return;
    for(const auto& request:requests)
        if(request.completed)throw std::logic_error("Readback batch was already collected");
    struct completion_context
    {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        HANDLE event=nullptr;
        UINT64 value=0;
        ~completion_context(){if(event)CloseHandle(event);}
    };
    static thread_local completion_context completion;
    if(completion.device.Get()!=device)
    {
        if(completion.event){CloseHandle(completion.event);completion.event=nullptr;}
        completion.fence.Reset();completion.device=device;completion.value=0;
        readback_check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&completion.fence)));
        completion.event=CreateEventExW(nullptr,nullptr,0,EVENT_MODIFY_STATE|SYNCHRONIZE);
        if(!completion.event)readback_check(HRESULT_FROM_WIN32(GetLastError()));
    }
    auto* fence=completion.fence.Get();const UINT64 target=++completion.value;
    readback_check(fence->SetEventOnCompletion(target,completion.event));
    readback_check(commands->Close());
    ID3D12CommandList* list = commands;
    if (submit)
        submit(commands); // The supplied submitter records its own category.
    else
    {
        rsx::frame_profile::scope operation(rsx::frame_profile::metric::d3d12_readback_direct_submit);
        queue->ExecuteCommandLists(1, &list);
    }
    readback_check(queue->Signal(fence, target));
    // Do not release staging/allocators while healthy-device GPU work is pending.
    // Periodic checks retain the actual device-removal HRESULT rather than hanging
    // forever on an event that a removed device will never signal.
    while (fence->GetCompletedValue() != UINT64_MAX && fence->GetCompletedValue() < target)
    {
        DWORD wait;
        {
            rsx::frame_profile::scope operation(rsx::frame_profile::metric::d3d12_readback_wait_event);
            wait = WaitForSingleObjectEx(completion.event, 1000, FALSE);
        }
        if (wait == WAIT_FAILED) readback_check(HRESULT_FROM_WIN32(GetLastError()));
        readback_check(device->GetDeviceRemovedReason());
    }
    readback_check(device->GetDeviceRemovedReason());
    if(fence->GetCompletedValue()==UINT64_MAX)throw std::runtime_error("Invalid readback completion fence");
    ++readback_submissions;readback_planes+=requests.size();
    for(auto& request:requests)request.completed=true;
}

inline readback_plane collect_download_plane(const readback_request& request)
{
    if(!request.completed)throw std::logic_error("Readback collection before GPU completion");
    const auto& footprint=request.footprint;const auto rows=request.rows;
    const auto row_bytes=request.row_bytes, staging_size=request.staging_size;
    const auto& processing=request.processing;const auto& staging=request.staging;
    readback_plane result;
    result.format = footprint.Footprint.Format;
    result.width = footprint.Footprint.Width;
    // Compressed formats have four pixel rows per storage row.
    result.height = footprint.Footprint.Height;
    result.row_bytes = static_cast<std::size_t>(row_bytes);
    const UINT64 total_rows = UINT64(rows) * footprint.Footprint.Depth;
    if(processing)
    {
        result.width=processing->constants[2];result.height=processing->constants[3];
        result.row_bytes=processing->constants[12];
    }
    result.bytes.resize(processing?size_t(processing->bytes):result.row_bytes * static_cast<std::size_t>(total_rows));
    const D3D12_RANGE range{0, static_cast<SIZE_T>(staging_size)};
    void* mapped = nullptr;
    readback_check(staging->Map(0, &range, &mapped));
    if(processing)std::memcpy(result.bytes.data(),mapped,result.bytes.size());
    else for (UINT64 row = 0; row < total_rows; ++row)
        std::memcpy(result.bytes.data() + static_cast<std::size_t>(row) * result.row_bytes,
            static_cast<const std::byte*>(mapped) + footprint.Offset + row * footprint.Footprint.RowPitch,
            result.row_bytes);
    const D3D12_RANGE no_writes{0, 0};
    staging->Unmap(0, &no_writes);
    rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_readback_cpu_payload_bytes, result.bytes.size());
    return result;
}
// Compatibility path for one independently consumed plane.
inline readback_plane download_plane(ID3D12Device* device, ID3D12CommandQueue* queue,
    ID3D12GraphicsCommandList* commands, ID3D12Resource* source,
    D3D12_RESOURCE_STATES state, UINT subresource,
    const std::function<void(ID3D12GraphicsCommandList*)>& submit={},
    ID3D12Resource* reusable_staging=nullptr, const D3D12_BOX* color_region=nullptr,
    const transfer_transform* transform=nullptr)
{
    auto request=record_download_plane(device,commands,source,state,subresource,reusable_staging,color_region,transform);
    complete_download_planes(device,queue,commands,std::span<readback_request>(&request,1),submit);
    return collect_download_plane(request);
}

}
