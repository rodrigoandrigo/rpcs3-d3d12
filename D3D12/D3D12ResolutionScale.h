#pragma once
#include <d3d12.h>
#include <algorithm>
#include <vector>
#include <span>
#include <cstring>
#include <stdexcept>
#include <cstdint>

namespace d3d12
{
// Guest geometry belongs to the resource, not the current scale setting. Old
// attachments can outlive a setting change and command submissions retain them.
struct guest_extent { UINT width, height; };
inline constexpr GUID guest_extent_id{0x8a98045e,0x2016,0x468c,{0xb0,0x31,0x70,0x7f,0xb7,0x32,0x7e,0xac}};
inline guest_extent guest_size(ID3D12Resource* image)
{
    auto desc=image->GetDesc();guest_extent size{UINT(desc.Width),desc.Height};UINT bytes=sizeof(size);
    image->GetPrivateData(guest_extent_id,&bytes,&size);return size;
}
guest_extent host_size(UINT w,UINT h);
inline void set_guest_size(ID3D12Resource* image,UINT w,UINT h)
{
    const guest_extent size{w,h};
    if(FAILED(image->SetPrivateData(guest_extent_id,sizeof(size),&size)))throw std::runtime_error("D3D12 framebuffer metadata failed");
}
// Nearest pixel-centre transfer preserves opaque packed color/depth/stencil
// bits. In MSAA grids select a pixel first, then preserve its sample index.
inline std::vector<std::byte> resize_guest_grid(std::span<const std::byte> src,
    UINT sw,UINT sh,UINT dw,UINT dh,UINT pixel_bytes,UINT samples=1)
{
    const UINT sx=samples>1?2:1,sy=samples>1?samples/2:1;
    if(!sw||!sh||!dw||!dh||!pixel_bytes||src.size()!=size_t(sw)*sh*sx*sy*pixel_bytes)
        throw std::invalid_argument("D3D12 invalid scaled surface transfer");
    std::vector<std::byte> out(size_t(dw)*dh*sx*sy*pixel_bytes);
    for(UINT y=0;y<dh;++y)for(UINT x=0;x<dw;++x)
    {
        const UINT px=std::min(sw-1,UINT((UINT64(x)*2+1)*sw/(UINT64(dw)*2)));
        const UINT py=std::min(sh-1,UINT((UINT64(y)*2+1)*sh/(UINT64(dh)*2)));
        for(UINT j=0;j<sy;++j)
            std::memcpy(out.data()+((size_t(y*sy+j)*dw+x)*sx)*pixel_bytes,
                src.data()+((size_t(py*sy+j)*sw+px)*sx)*pixel_bytes,size_t(sx)*pixel_bytes);
    }
    return out;
}
inline D3D12_RECT scaled_rect(D3D12_RECT r,guest_extent guest,guest_extent host)
{
    auto edge=[](LONG v,UINT g,UINT h){return LONG(std::clamp<int64_t>(int64_t(v)*h/g,0,h));};
    return {edge(r.left,guest.width,host.width),edge(r.top,guest.height,host.height),
        edge(r.right,guest.width,host.width),edge(r.bottom,guest.height,host.height)};
}
}
