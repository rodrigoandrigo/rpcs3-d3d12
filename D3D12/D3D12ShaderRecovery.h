#pragma once
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <utility>

namespace d3d12
{
// ps3recomp policy: reject a disk blob, recompile the exact original source
// once, then retry. Device loss/OOM must not be treated as cache corruption.
// Create/recover run on the pipeline owner; workers never touch device caches.
template<class Create, class Recover>
HRESULT create_with_shader_recovery(ID3D12Device* device,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    Microsoft::WRL::ComPtr<ID3D12PipelineState>& output,
    bool vertex_disk, bool pixel_disk, Create&& create, Recover&& recover)
{
    HRESULT hr = create(desc, output);
    if (SUCCEEDED(hr) || (!vertex_disk && !pixel_disk) || hr == E_OUTOFMEMORY ||
        hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
        hr == DXGI_ERROR_DEVICE_HUNG || FAILED(device->GetDeviceRemovedReason()))
        return hr;
    output.Reset();
    if (vertex_disk)
    {
        hr = recover(true, desc.VS);
        if (FAILED(hr)) return hr;
    }
    if (pixel_disk)
    {
        hr = recover(false, desc.PS);
        if (FAILED(hr)) return hr;
    }
    return create(desc, output);
}
}
