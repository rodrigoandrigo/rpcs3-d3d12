#pragma once
#include <d3d12.h>
#include <algorithm>
namespace d3d12
{
inline D3D12_FILTER configure_sampler_comparison(D3D12_FILTER filter,bool comparison)
{
    const auto base=static_cast<UINT>(filter)&~static_cast<UINT>(D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT);
    return static_cast<D3D12_FILTER>(base|(comparison?D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT:0));
}
inline void configure_sampler_anisotropy(D3D12_SAMPLER_DESC& sampler)
{
    // D3D12 anisotropic filtering implies linear minification/magnification.
    // Preserve point-filtered guest data/shadow lookups rather than widening them.
    const bool linear = D3D12_DECODE_MIN_FILTER(sampler.Filter) == D3D12_FILTER_TYPE_LINEAR &&
        D3D12_DECODE_MAG_FILTER(sampler.Filter) == D3D12_FILTER_TYPE_LINEAR;
    if (linear && sampler.MaxAnisotropy > 1)
    {
        sampler.MaxAnisotropy = (std::min)(sampler.MaxAnisotropy, 16u);
        sampler.Filter = D3D12_ENCODE_ANISOTROPIC_FILTER(D3D12_DECODE_FILTER_REDUCTION(sampler.Filter));
    }
    else sampler.MaxAnisotropy = 1;
}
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
