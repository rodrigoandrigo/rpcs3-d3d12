#pragma once
#include <d3d12.h>
#include <vector>
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <limits>
namespace d3d12
{
struct texture_upload_plan
{
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> rows;
    size_t bytes=0;
};
inline texture_upload_plan plan_texture_upload(ID3D12Device* device,const D3D12_RESOURCE_DESC& desc,UINT count)
{
    if(!device||!count)throw std::invalid_argument("Empty texture upload");
    texture_upload_plan plan;plan.footprints.resize(count);plan.rows.resize(count);
    UINT64 total=0;device->GetCopyableFootprints(&desc,0,count,0,plan.footprints.data(),plan.rows.data(),nullptr,&total);
    if(!total||total==UINT64_MAX)throw std::runtime_error("Invalid texture footprint");
    for(UINT i=0;i<count;++i)
    {
        const auto& f=plan.footprints[i];
        const UINT64 extent=UINT64(f.Footprint.RowPitch)*plan.rows[i]*f.Footprint.Depth;
        if(f.Offset>SIZE_MAX||extent>SIZE_MAX-f.Offset)throw std::overflow_error("Texture upload size overflow");
        plan.bytes=(std::max)(plan.bytes,static_cast<size_t>(f.Offset+extent));
    }
    return plan;
}
}
