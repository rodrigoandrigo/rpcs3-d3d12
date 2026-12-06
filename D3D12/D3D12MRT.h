// Adapted from ps3recomp rsx_d3d12_mrt.h (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet
// See ps3recomp-LICENSE.txt for the permission notice.
#pragma once
#include <d3d12.h>

inline void rsx_d3d12_write_masks(D3D12_BLEND_DESC* blend, unsigned count, unsigned masks)
{
    blend->IndependentBlendEnable = count > 1;
    for (unsigned i = 0; i < count; ++i)
        blend->RenderTarget[i].RenderTargetWriteMask = static_cast<UINT8>((masks >> (i * 4)) & 15);
}

inline void rsx_d3d12_blend_enables(D3D12_BLEND_DESC* blend, unsigned count, unsigned enables)
{
    for (unsigned i = 0; i < count; ++i)
        blend->RenderTarget[i].BlendEnable = (enables & (1u << i)) != 0;
}