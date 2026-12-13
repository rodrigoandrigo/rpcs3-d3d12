#pragma once
#include "D3D12FormatAlias.h"

namespace d3d12
{
inline bool volume_alias_supported(const D3D12_RESOURCE_DESC& source, UINT width, UINT height, UINT depth, UINT pitch, UINT surface_pitch)
{
    return width && height && depth && depth <= D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION &&
        width <= D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION && height <= D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION &&
        source.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && source.SampleDesc.Count == 1 &&
        source.DepthOrArraySize == 1 && source.MipLevels == 1 && source.Width == width &&
        UINT64(height)*depth <= source.Height &&
        UINT64((width*4+255)&~255u)*height*depth <= 32ull*1024*1024 && pitch == UINT64(width)*4 && surface_pitch == pitch &&
        (source.Format == DXGI_FORMAT_R8G8B8A8_UNORM || source.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
}
// A linear ARGB guest word is byte-swapped on both surface download and
// texture upload. Those operations cancel. Preserve the raw GPU bytes through
// a buffer, whose two footprints can legally use different typed formats.
inline std::shared_ptr<aliased_image> make_volume_alias(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
    ID3D12Resource* source, D3D12_RESOURCE_STATES state, UINT width, UINT height, UINT depth)
{
    const auto desc=source->GetDesc();
    if(!volume_alias_supported(desc,width,height,depth,width*4,width*4))throw std::invalid_argument("Unsupported GPU volume alias layout");
    auto result=std::make_shared<aliased_image>();result->source=source;
    D3D12_RESOURCE_DESC volume{};volume.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE3D;volume.Width=width;
    volume.Height=height;volume.DepthOrArraySize=static_cast<UINT16>(depth);volume.MipLevels=1;
    volume.Format=DXGI_FORMAT_R8G8B8A8_UNORM;volume.SampleDesc.Count=1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT destination{};UINT64 size=0;
    device->GetCopyableFootprints(&volume,0,1,0,&destination,nullptr,nullptr,&size);
    // Include the last row's padding: the flattened 2D footprint needs it.
    const UINT64 bytes=UINT64(destination.Footprint.RowPitch)*height*depth;
    if(!size || size==UINT64_MAX || bytes<size || bytes>32ull*1024*1024)throw std::length_error("GPU volume alias exceeds staging budget");
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    alias_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&volume,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&result->image)));
    D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=bytes;
    buffer.Height=1;buffer.DepthOrArraySize=buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    alias_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&result->planes)));
    auto flattened=destination;flattened.Footprint.Format=desc.Format;flattened.Footprint.Height=height*depth;flattened.Footprint.Depth=1;
    D3D12_TEXTURE_COPY_LOCATION from{},to{};
    from.pResource=source;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource=result->planes.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=flattened;
    const D3D12_BOX box{0,0,0,width,height*depth,1};
    alias_transition(commands,source,state,D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyTextureRegion(&to,0,0,0,&from,&box);
    alias_transition(commands,source,D3D12_RESOURCE_STATE_COPY_SOURCE,state);
    alias_transition(commands,result->planes.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);
    from=to;from.PlacedFootprint=destination;
    to={};to.pResource=result->image.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    commands->CopyTextureRegion(&to,0,0,0,&from,nullptr);
    alias_transition(commands,result->image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_GENERIC_READ);
    return result;
}
}
