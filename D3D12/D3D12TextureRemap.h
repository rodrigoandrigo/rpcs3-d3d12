#pragma once
#include <d3d12.h>
#include <array>
#include <cstdint>
namespace d3d12
{
// Compose guest ARGB selectors with the format's native RGBA mapping. Keep
// constants from the underlying format and apply guest 0/1 overrides last.
inline UINT compose_texture_remap(UINT native, const std::array<std::uint8_t,4>& channels,
    const std::array<std::uint8_t,4>& controls)
{
    UINT result[4]{};
    for (UINT rgba=0;rgba<4;++rgba)
    {
        const UINT argb=(rgba+1)%4;
        const UINT source_rgba=(channels[argb]+3)%4;
        result[rgba]=controls[argb]==0?D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0:
            controls[argb]==1?D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1:
            D3D12_DECODE_SHADER_4_COMPONENT_MAPPING(source_rgba,native);
    }
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(result[0],result[1],result[2],result[3]);
}
}
