#pragma once
#include <d3d12.h>
#include <optional>
#include "D3D12MotionTargets.h"
namespace d3d12::temporal
{
inline bool motion_alpha_blend_supported(const D3D12_RENDER_TARGET_BLEND_DESC& blend)
{
    return blend.BlendEnable && !blend.LogicOpEnable && blend.SrcBlend==D3D12_BLEND_SRC_ALPHA &&
        blend.DestBlend==D3D12_BLEND_INV_SRC_ALPHA && blend.BlendOp==D3D12_BLEND_OP_ADD;
}
// Replace the ordinary draw once, preserving all guest colour/depth/stencil
// state. No replay of colour blending or depth/stencil side effects is allowed.
inline std::optional<D3D12_GRAPHICS_PIPELINE_STATE_DESC> motion_pipeline_desc(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& base,D3D12_SHADER_BYTECODE vertex,D3D12_SHADER_BYTECODE fragment)
{
    if(base.NumRenderTargets!=1||base.SampleDesc.Count!=1||
        (base.BlendState.RenderTarget[0].BlendEnable&&!motion_alpha_blend_supported(base.BlendState.RenderTarget[0]))||
        base.BlendState.RenderTarget[0].LogicOpEnable||!vertex.pShaderBytecode||!fragment.pShaderBytecode)return {};
    auto result=base;result.VS=vertex;result.PS=fragment;result.NumRenderTargets=2;
    result.RTVFormats[1]=motion_raw_format;result.BlendState.IndependentBlendEnable=TRUE;
    auto& motion=result.BlendState.RenderTarget[1];motion={};motion.SrcBlend=motion.SrcBlendAlpha=D3D12_BLEND_ONE;
    motion.DestBlend=motion.DestBlendAlpha=D3D12_BLEND_ZERO;motion.BlendOp=motion.BlendOpAlpha=D3D12_BLEND_OP_ADD;
    if(base.BlendState.RenderTarget[0].BlendEnable)
    {
        // The fragment twin emits binary source alpha at the donor 0.5 cutoff.
        // RGB and the exact draw ID are selected whole, never averaged.
        motion.BlendEnable=TRUE;motion.SrcBlend=D3D12_BLEND_SRC_ALPHA;motion.DestBlend=D3D12_BLEND_INV_SRC_ALPHA;
    }
    motion.LogicOp=D3D12_LOGIC_OP_NOOP;motion.RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    return result;
}
// Depth/stencil prepasses keep their ordinary PS (including discard/alpha test),
// target layout and every fixed-function state. Only the VS gains its tail bank.
inline std::optional<D3D12_GRAPHICS_PIPELINE_STATE_DESC> jitter_depth_pipeline_desc(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& base,D3D12_SHADER_BYTECODE vertex)
{
    if(!vertex.pShaderBytecode||base.SampleDesc.Count!=1||base.DSVFormat==DXGI_FORMAT_UNKNOWN||base.NumRenderTargets>8)return {};
    for(UINT i=0;i<base.NumRenderTargets;++i)
    {
        const auto slot=base.BlendState.IndependentBlendEnable?i:0;
        if(base.BlendState.RenderTarget[slot].RenderTargetWriteMask)return {};
    }
    auto result=base;result.VS=vertex;return result;
}

}
