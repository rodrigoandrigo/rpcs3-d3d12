#pragma once
#include <d3d12.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <stdexcept>
namespace d3d12
{
// ps3recomp's integer D3D12 conversion, retaining raw guest floats in the
// diagnostics (the PSO key uses effective raster state). See ps3recomp-LICENSE.txt (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet.
inline uint64_t polygon_offset(D3D12_RASTERIZER_DESC& raster,bool enabled,float factor,float units)
{
    raster.DepthBias=0;raster.DepthBiasClamp=0;raster.SlopeScaledDepthBias=0;
    if(!enabled)return 0;
    if(!std::isfinite(factor))throw std::invalid_argument("Non-finite RSX polygon slope offset");
    uint32_t f,u;std::memcpy(&f,&factor,4);std::memcpy(&u,&units,4);
    raster.SlopeScaledDepthBias=factor;
    const double value=units;
    if(std::isnan(value))raster.DepthBias=0;
    else if(value<=-2147483648.0)raster.DepthBias=(-2147483647-1);
    else if(value>=2147483647.0)raster.DepthBias=2147483647;
    else raster.DepthBias=static_cast<INT>(value+(value<0?-.5:.5));
    return (uint64_t(f)<<32)|u;
}
}
