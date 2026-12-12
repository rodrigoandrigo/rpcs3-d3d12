#pragma once
#include "../Common/TextureUtils.h"
#include <bit>
#include <cstring>
#include <span>
#include <vector>
namespace d3d12
{
// The common uploader handles guest endian, swizzle, pitch and border first.
// Only memory textures use this path; attachment SRVs retain their native depth format.
inline rsx::texture_memory_info upload_texture(std::span<std::byte> destination,
    const rsx::subresource_layout& layout,u8 format,bool swizzled,rsx::texture_uploader_capabilities& caps)
{
    const bool f16=format==CELL_GCM_TEXTURE_DEPTH16_FLOAT;
    const bool d24=format==CELL_GCM_TEXTURE_DEPTH24_D8;
    const bool f24=format==CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT;
    const size_t pitch16=(size_t(layout.width_in_texel)*2+caps.alignment-1)/caps.alignment*caps.alignment;
    const size_t pitch32=(size_t(layout.width_in_texel)*4+caps.alignment-1)/caps.alignment*caps.alignment;
    std::vector<std::byte> temporary;
    if(f16)temporary.resize(pitch16*layout.height_in_texel*layout.depth);
    const auto decoded=f16?std::span<std::byte>(temporary):destination;
    rsx::io_buffer buffer(decoded);
    auto result=rsx::upload_texture_subresource(buffer,layout,format,swizzled,caps);
    if(result.require_upload||result.require_swap||result.require_deswizzle)return result;
    if(!f16&&!d24&&!f24)return result;
    ensure(pitch32*layout.height_in_texel*layout.depth<=destination.size(),"Depth texture conversion exceeds host footprint");
    for(size_t z=0;z<layout.depth;++z)for(size_t y=0;y<layout.height_in_texel;++y)for(size_t x=0;x<layout.width_in_texel;++x)
    {
        const auto row=z*layout.height_in_texel+y;u32 raw=0;
        std::memcpy(&raw,decoded.data()+row*(f16?pitch16:pitch32)+x*(f16?2:4),f16?2:4);
        float value;
        if(f16)value=rsx::get_depth_clear_value(rsx::surface_depth_format2::z16_float,raw);
        else if(d24)value=float(raw>>8)/float(0xffffffu);
        else value=rsx::get_depth_clear_value(rsx::surface_depth_format2::z24s8_float,raw>>8);
        std::memcpy(destination.data()+row*pitch32+x*4,&value,4);
    }
    return result;
}
}
