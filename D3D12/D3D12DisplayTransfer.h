#pragma once
#include <d3d12.h>
namespace d3d12
{
inline UINT display_extent(UINT configured, UINT client, UINT guest)
{
    return configured ? configured : client ? client : guest;
}

// A PS3 display buffer's alpha is guest scratch/ROP data, not window opacity.
// Keep its RGB bits and force opacity only at the host presentation boundary.
inline UINT display_component_mapping(bool guest_argb_bytes = false)
{
    return guest_argb_bytes ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(1,2,3,5)
        : D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0,1,2,5);
}
}
