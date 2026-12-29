#pragma once
#include <d3d12.h>
#include <array>
#include <bit>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <functional>

namespace d3d12
{
// Canonicalize only disabled/unused output-merger state. Write masks of
// active targets and every enabled blend/depth/stencil operation survive.
inline void canonicalize_inactive_pipeline_state(D3D12_BLEND_DESC& blend,
    D3D12_DEPTH_STENCIL_DESC& depth, UINT targets)
{
    const D3D12_RENDER_TARGET_BLEND_DESC inactive{FALSE,FALSE,
        D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE,D3D12_BLEND_ZERO,D3D12_BLEND_OP_ADD,D3D12_LOGIC_OP_NOOP,0};
    for (UINT i=0;i<8;++i)
    {
        auto& target=blend.RenderTarget[i];
        if (i>=targets || (i && !blend.IndependentBlendEnable))
        { target=inactive; continue; }
        if (!target.BlendEnable)
        {
            target.SrcBlend=target.SrcBlendAlpha=D3D12_BLEND_ONE;
            target.DestBlend=target.DestBlendAlpha=D3D12_BLEND_ZERO;
            target.BlendOp=target.BlendOpAlpha=D3D12_BLEND_OP_ADD;
        }
        if (!target.LogicOpEnable) target.LogicOp=D3D12_LOGIC_OP_NOOP;
    }
    if (!depth.DepthEnable)
    {
        depth.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO;
        depth.DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    }
    if (!depth.StencilEnable)
    {
        depth.StencilReadMask=depth.StencilWriteMask=0xff;
        depth.FrontFace=depth.BackFace={D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,
            D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};
    }
}
inline thread_local std::uint64_t pipeline_state_reuses=0,pipeline_state_lookups=0;
}

struct D3D12PipelineProperties
{
    D3D12_PRIMITIVE_TOPOLOGY_TYPE Topology;
    DXGI_FORMAT DepthStencilFormat;
    DXGI_FORMAT RenderTargetsFormat;
    D3D12_BLEND_DESC Blend;
    unsigned numMRT : 3;
    D3D12_DEPTH_STENCIL_DESC DepthStencil;
    D3D12_RASTERIZER_DESC Rasterization;
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE CutValue;
    UINT SampleCount = 1;
    UINT SampleMask = UINT_MAX;
    std::uint64_t PolygonOffset = 0;

    // D3D12 descriptors contain padding (notably blend write masks and stencil
    // masks). Never compare/hash their object representation: assignment may
    // copy indeterminate padding from an otherwise identical descriptor.
    auto key(bool normalize=true) const
    {
        auto blend=Blend;
        auto depth=DepthStencil;
        if(normalize) d3d12::canonicalize_inactive_pipeline_state(blend,depth,numMRT);
        std::array<std::uint32_t, 114> result{};
        std::size_t n = 0;
        const auto put = [&](auto value) { result[n++] = static_cast<std::uint32_t>(value); };
        put(Topology); put(DepthStencilFormat); put(RenderTargetsFormat); put(numMRT);
        put(CutValue); put(SampleCount); put(SampleMask);
        // PolygonOffset retains guest floats for diagnostics. Only the actual
        // rasterizer bias enters a PSO: distinct guest units can quantize to
        // the same D3D12 integer bias and must share that pipeline.
        put(blend.AlphaToCoverageEnable); put(blend.IndependentBlendEnable);
        for (const auto& t : blend.RenderTarget)
        {
            put(t.BlendEnable); put(t.LogicOpEnable); put(t.SrcBlend); put(t.DestBlend); put(t.BlendOp);
            put(t.SrcBlendAlpha); put(t.DestBlendAlpha); put(t.BlendOpAlpha); put(t.LogicOp); put(t.RenderTargetWriteMask);
        }
        put(depth.DepthEnable); put(depth.DepthWriteMask); put(depth.DepthFunc);
        put(depth.StencilEnable); put(depth.StencilReadMask); put(depth.StencilWriteMask);
        for (const auto& face : {depth.FrontFace, depth.BackFace})
        {
            put(face.StencilFailOp); put(face.StencilDepthFailOp); put(face.StencilPassOp); put(face.StencilFunc);
        }
        put(Rasterization.FillMode); put(Rasterization.CullMode); put(Rasterization.FrontCounterClockwise);
        put(Rasterization.DepthBias); put(std::bit_cast<std::uint32_t>(Rasterization.DepthBiasClamp));
        put(std::bit_cast<std::uint32_t>(Rasterization.SlopeScaledDepthBias));
        put(Rasterization.DepthClipEnable); put(Rasterization.MultisampleEnable);
        put(Rasterization.AntialiasedLineEnable); put(Rasterization.ForcedSampleCount); put(Rasterization.ConservativeRaster);
        return result;
    }
    bool operator==(const D3D12PipelineProperties& other) const { return key() == other.key(); }
};

namespace d3d12
{
// Persistent PSO keys also copy these descriptors. Zero their SDK padding
// before hashing the copy; no field or submitted descriptor is modified.
inline void canonicalize_pipeline_state_padding(D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc)
{
    for (auto& target : desc.BlendState.RenderTarget)
    {
        constexpr auto begin = offsetof(D3D12_RENDER_TARGET_BLEND_DESC, RenderTargetWriteMask) + sizeof(target.RenderTargetWriteMask);
        std::memset(reinterpret_cast<char*>(&target) + begin, 0, sizeof(target) - begin);
    }
    constexpr auto begin = offsetof(D3D12_DEPTH_STENCIL_DESC, StencilWriteMask) + sizeof(desc.DepthStencilState.StencilWriteMask);
    constexpr auto end = offsetof(D3D12_DEPTH_STENCIL_DESC, FrontFace);
    std::memset(reinterpret_cast<char*>(&desc.DepthStencilState) + begin, 0, end - begin);
}
}

namespace std
{
template<> struct hash<D3D12PipelineProperties>
{
    size_t operator()(const D3D12PipelineProperties& value) const
    {
        std::uint64_t hash = 14695981039346656037ull;
        // Ordered mixing retains distinctions that the old XOR-of-bytes lost,
        // e.g. swapping source/destination factors or changing two equal slots.
        for (const auto field : value.key()) { hash ^= field; hash *= 1099511628211ull; }
        return static_cast<size_t>(hash);
    }
};
}
