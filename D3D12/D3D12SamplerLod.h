#pragma once
#include <d3d12.h>
#include <algorithm>
namespace d3d12
{
inline void configure_sampler_lod(D3D12_SAMPLER_DESC& sampler, bool mipmapped,
    UINT levels, float minimum, float maximum, float bias)
{
    // RSX nearest/linear/convolution filters disable mip selection, including
    // explicit shader LOD. Merely choosing POINT mip interpolation is insufficient.
    const float last = mipmapped && levels > 1 ? float(levels - 1) : 0.f;
    sampler.MinLOD = (std::min)(minimum, last);
    sampler.MaxLOD = (std::min)(maximum, last);
    sampler.MipLODBias = last > 0.f ? bias : 0.f;
}
}
