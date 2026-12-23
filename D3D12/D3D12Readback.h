#pragma once
#include "D3D12ResourceStates.h"
#include "D3D12FormatContract.h"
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

// Flushes the supplied OPEN command list, including any preceding draws. The
// caller must replace/reset that list only after this function returns.
inline readback_plane download_plane(ID3D12Device* device, ID3D12CommandQueue* queue,
    ID3D12GraphicsCommandList* commands, ID3D12Resource* source,
    D3D12_RESOURCE_STATES state, UINT subresource,
    const std::function<void(ID3D12GraphicsCommandList*)>& submit={},
    ID3D12Resource* reusable_staging=nullptr, const D3D12_BOX* color_region=nullptr)
{
    using Microsoft::WRL::ComPtr;
    if (!device || !queue || !commands || !source)
        throw std::invalid_argument("Readback requires a device, queue, command list and source");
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
        // This overload only crops a typed, unsigned, uncompressed 2D
        // blit target. Depth/stencil, arrays and planar surfaces keep
        // their original per-subresource download.
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || subresource ||
            desc.DepthOrArraySize != 1 || desc.MipLevels != 1 ||
            (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_B5G6R5_UNORM) ||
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
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = size;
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
        if (reusable.Width >= size) staging = reusable_staging;
    }
    // Completion is fenced and all CPU bytes are copied before return. A
    // caller may borrow an idle readback heap at offset 0 on successive calls.
    // Planes larger than that heap retain the standalone allocation fallback.
    if (!staging)
        readback_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(staging.GetAddressOf())));
    ComPtr<ID3D12Fence> fence;
    readback_check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())));
    struct event_owner
    {
        HANDLE handle = CreateEventExW(nullptr, nullptr, 0, EVENT_MODIFY_STATE | SYNCHRONIZE);
        ~event_owner() { if (handle) CloseHandle(handle); }
    } event;
    if (!event.handle) readback_check(HRESULT_FROM_WIN32(GetLastError()));
    // Set up the completion event before submitting any work.
    readback_check(fence->SetEventOnCompletion(1, event.handle));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {source, subresource, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    d3d12::barriers::record(commands,1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = staging.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION origin{};
    origin.pResource = source;
    origin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    origin.SubresourceIndex = subresource;
    commands->CopyTextureRegion(&destination, 0, 0, 0, &origin, color_region);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    d3d12::barriers::record(commands,1, &barrier);
    readback_check(commands->Close());
    ID3D12CommandList* list = commands;
    if (submit)
        submit(commands); // The supplied submitter records its own category.
    else
    {
        rsx::frame_profile::scope operation(rsx::frame_profile::metric::d3d12_readback_direct_submit);
        queue->ExecuteCommandLists(1, &list);
    }
    readback_check(queue->Signal(fence.Get(), 1));
    // Do not release staging/allocators while healthy-device GPU work is pending.
    // Periodic checks retain the actual device-removal HRESULT rather than hanging
    // forever on an event that a removed device will never signal.
    while (fence->GetCompletedValue() < 1)
    {
        DWORD wait;
        {
            rsx::frame_profile::scope operation(rsx::frame_profile::metric::d3d12_readback_wait_event);
            wait = WaitForSingleObjectEx(event.handle, 1000, FALSE);
        }
        if (wait == WAIT_FAILED) readback_check(HRESULT_FROM_WIN32(GetLastError()));
        readback_check(device->GetDeviceRemovedReason());
    }
    readback_check(device->GetDeviceRemovedReason());
    readback_plane result;
    result.format = footprint.Footprint.Format;
    result.width = footprint.Footprint.Width;
    // Compressed formats have four pixel rows per storage row.
    result.height = footprint.Footprint.Height;
    result.row_bytes = static_cast<std::size_t>(row_bytes);
    const UINT64 total_rows = UINT64(rows) * footprint.Footprint.Depth;
    result.bytes.resize(result.row_bytes * static_cast<std::size_t>(total_rows));
    const D3D12_RANGE range{0, static_cast<SIZE_T>(size)};
    void* mapped = nullptr;
    readback_check(staging->Map(0, &range, &mapped));
    for (UINT64 row = 0; row < total_rows; ++row)
        std::memcpy(result.bytes.data() + static_cast<std::size_t>(row) * result.row_bytes,
            static_cast<const std::byte*>(mapped) + footprint.Offset + row * footprint.Footprint.RowPitch,
            result.row_bytes);
    const D3D12_RANGE no_writes{0, 0};
    staging->Unmap(0, &no_writes);
    rsx::frame_profile::count(rsx::frame_profile::metric::d3d12_readback_cpu_payload_bytes, result.bytes.size());
    return result;
}
}
