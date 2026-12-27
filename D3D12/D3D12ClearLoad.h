#pragma once
#include <d3d12.h>

namespace d3d12
{
// A native full clear replaces every sample and aspect. Partial color/stencil
// masks and clipped clears still need their untouched guest contents loaded.
inline bool clear_replaces_guest_load(const D3D12_RESOURCE_DESC& image, UINT guest_width, UINT guest_height,
    const D3D12_RECT& rect, bool color_full, bool depth, UINT stencil_mask)
{
    if(image.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || image.DepthOrArraySize!=1 || image.MipLevels!=1 ||
        !guest_width || !guest_height || guest_width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        guest_height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || !image.Width || !image.Height ||
        (image.SampleDesc.Count!=1 && image.SampleDesc.Count!=2 && image.SampleDesc.Count!=4) ||
        rect.left>0 || rect.top>0 || rect.right<static_cast<LONG>(guest_width) || rect.bottom<static_cast<LONG>(guest_height))
        return false;
    if(image.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    {
        switch(image.Format)
        {
        case DXGI_FORMAT_R16_TYPELESS:case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R32_TYPELESS:case DXGI_FORMAT_D32_FLOAT:return depth;
        case DXGI_FORMAT_R24G8_TYPELESS:case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:return depth && stencil_mask==0xff;
        default:return false;
        }
    }
    return (image.Flags&D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && color_full;
}
}
