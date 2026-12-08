#pragma once
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <winrt/base.h>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <string_view>
#include <stdexcept>
#include "d3dx12.h"

namespace d3d12
{
// ClearRenderTargetView and ClearDepthStencilView ignore channel/stencil
// write masks. Rasterize partial clears so untouched bits survive.
struct masked_clear_cache
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3DBlob> vertex, pixel;
    std::unordered_map<std::uint64_t,Microsoft::WRL::ComPtr<ID3D12PipelineState>> pipelines;
};

inline void record_masked_clear(masked_clear_cache& cache, ID3D12Device* device,
    ID3D12GraphicsCommandList* commands, D3D12_CPU_DESCRIPTOR_HANDLE view,
    DXGI_FORMAT format, UINT samples, UINT width, UINT height, const D3D12_RECT& scissor,
    UINT color_mask, const std::array<float,4>& color, UINT stencil_mask=0, UINT stencil_ref=0)
{
    using Microsoft::WRL::ComPtr;
    if (!device || !commands || !view.ptr || !samples || !width || !height ||
        (color_mask && stencil_mask) || color_mask>15 || stencil_mask>255)
        throw std::invalid_argument("Invalid masked clear input");
    if (!color_mask && !stencil_mask) return;
    if (cache.device && cache.device.Get()!=device) throw std::invalid_argument("Masked clear device changed without draining");
    if (!cache.root)
    {
        cache.device=device;
        const CD3DX12_ROOT_PARAMETER parameter = []
        {
            CD3DX12_ROOT_PARAMETER p;
            p.InitAsConstants(4,0,0,D3D12_SHADER_VISIBILITY_PIXEL);
            return p;
        }();
        const CD3DX12_ROOT_SIGNATURE_DESC desc(1,&parameter,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
        ComPtr<ID3DBlob> bytes,error;
        winrt::check_hresult(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&bytes,&error));
        winrt::check_hresult(device->CreateRootSignature(0,bytes->GetBufferPointer(),bytes->GetBufferSize(),IID_PPV_ARGS(&cache.root)));
        constexpr std::string_view shader=R"(
cbuffer ClearColor : register(b0) { float4 color; }
float4 vs(uint id:SV_VertexID):SV_Position {
    float2 p=float2((id<<1)&2,id&2);
    return float4(p*float2(2,-2)+float2(-1,1),0,1);
}
float4 ps():SV_Target0 { return color; }
)";
        winrt::check_hresult(D3DCompile(shader.data(),shader.size(),"masked-clear",nullptr,nullptr,"vs","vs_5_0",0,0,&cache.vertex,&error));
        winrt::check_hresult(D3DCompile(shader.data(),shader.size(),"masked-clear",nullptr,nullptr,"ps","ps_5_0",0,0,&cache.pixel,error.ReleaseAndGetAddressOf()));
    }
    const std::uint64_t key=std::uint64_t(format)|(std::uint64_t(samples)<<16)|
        (std::uint64_t(color_mask)<<32)|(std::uint64_t(stencil_mask)<<40);
    auto& pipeline=cache.pipelines[key];
    if (!pipeline)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature=cache.root.Get();
        desc.VS={cache.vertex->GetBufferPointer(),cache.vertex->GetBufferSize()};
        desc.BlendState=CD3DX12_BLEND_DESC(D3D12_DEFAULT);
        desc.BlendState.RenderTarget[0].RenderTargetWriteMask=static_cast<UINT8>(color_mask);
        desc.RasterizerState=CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
        desc.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
        desc.RasterizerState.MultisampleEnable=samples>1;
        desc.DepthStencilState=CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
        desc.DepthStencilState.DepthEnable=FALSE;
        desc.DepthStencilState.DepthWriteMask=D3D12_DEPTH_WRITE_MASK_ZERO;
        desc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.SampleDesc.Count=samples; desc.SampleMask=UINT_MAX;
        if (color_mask)
        {
            desc.NumRenderTargets=1; desc.RTVFormats[0]=format;
            desc.PS={cache.pixel->GetBufferPointer(),cache.pixel->GetBufferSize()};
        }
        else
        {
            desc.DSVFormat=format;
            desc.DepthStencilState.StencilEnable=TRUE;
            desc.DepthStencilState.StencilWriteMask=static_cast<UINT8>(stencil_mask);
            desc.DepthStencilState.FrontFace={D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_REPLACE,D3D12_COMPARISON_FUNC_ALWAYS};
            desc.DepthStencilState.BackFace=desc.DepthStencilState.FrontFace;
        }
        winrt::check_hresult(device->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&pipeline)));
    }
    const D3D12_VIEWPORT viewport{0,0,float(width),float(height),0,1};
    commands->RSSetViewports(1,&viewport); commands->RSSetScissorRects(1,&scissor);
    commands->SetGraphicsRootSignature(cache.root.Get());
    commands->SetGraphicsRoot32BitConstants(0,4,color.data(),0);
    commands->SetPipelineState(pipeline.Get());
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (color_mask) commands->OMSetRenderTargets(1,&view,FALSE,nullptr);
    else {commands->OMSetRenderTargets(0,nullptr,FALSE,&view); commands->OMSetStencilRef(stencil_ref);}
    commands->DrawInstanced(3,1,0,0);
}
}
