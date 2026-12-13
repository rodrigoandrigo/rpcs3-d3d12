#pragma once
#include <d3d12.h>
#include <array>
#include <bit>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <functional>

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
    auto key() const
    {
        std::array<std::uint32_t, 114> result{};
        std::size_t n = 0;
        const auto put = [&](auto value) { result[n++] = static_cast<std::uint32_t>(value); };
        put(Topology); put(DepthStencilFormat); put(RenderTargetsFormat); put(numMRT);
        put(CutValue); put(SampleCount); put(SampleMask);
        // PolygonOffset retains guest floats for diagnostics. Only the actual
        // rasterizer bias enters a PSO: distinct guest units can quantize to
        // the same D3D12 integer bias and must share that pipeline.
        put(Blend.AlphaToCoverageEnable); put(Blend.IndependentBlendEnable);
        for (const auto& t : Blend.RenderTarget)
        {
            put(t.BlendEnable); put(t.LogicOpEnable); put(t.SrcBlend); put(t.DestBlend); put(t.BlendOp);
            put(t.SrcBlendAlpha); put(t.DestBlendAlpha); put(t.BlendOpAlpha); put(t.LogicOp); put(t.RenderTargetWriteMask);
        }
        put(DepthStencil.DepthEnable); put(DepthStencil.DepthWriteMask); put(DepthStencil.DepthFunc);
        put(DepthStencil.StencilEnable); put(DepthStencil.StencilReadMask); put(DepthStencil.StencilWriteMask);
        for (const auto& face : {DepthStencil.FrontFace, DepthStencil.BackFace})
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
