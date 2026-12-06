#pragma once
#include "D3D12PostProcess.h"
#include "postprocess/rsxc_hdr_pq.h"
namespace d3d12
{
struct hdr_pipelines
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,2> pipelines;
};
struct hdr_output
{
    Microsoft::WRL::ComPtr<ID3D12Resource> source,image;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
};
// Explicit host opt-in. Linear RGB 1.0 means reference-white nits, scRGB 1.0
// means 80 nits; HDR10 uses the donor's BT.709->2020/PQ encode plus 10-bit dither.
// No scene reconstruction, inverse tone map, or display capability guess occurs.
inline std::shared_ptr<hdr_output> run_hdr_pass(ID3D12Device* device,ID3D12GraphicsCommandList* commands,
    ID3D12Resource* source,D3D12_RESOURCE_STATES source_state,UINT width,UINT height,
    const postprocess_settings& settings,hdr_pipelines& cache,UINT mapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
{
    using Microsoft::WRL::ComPtr;settings.validate();
    if(!device||!commands||!source||!width||!height||settings.color_space==output_color_space::srgb||
       width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("Invalid HDR output request");
    const auto input=source->GetDesc();
    if(input.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||input.DepthOrArraySize!=1||input.MipLevels!=1||input.SampleDesc.Count!=1||
       (input.Format!=DXGI_FORMAT_R8G8B8A8_UNORM&&input.Format!=DXGI_FORMAT_B8G8R8A8_UNORM&&input.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT&&input.Format!=DXGI_FORMAT_R32G32B32A32_FLOAT))
        throw std::invalid_argument("Unsupported HDR input layout/format");
    const bool pq=settings.color_space==output_color_space::hdr10;const unsigned index=pq?1:0;
    const DXGI_FORMAT output_format=pq?DXGI_FORMAT_R10G10B10A2_UNORM:DXGI_FORMAT_R16G16B16A16_FLOAT;
    if(cache.device&&cache.device.Get()!=device)throw std::invalid_argument("HDR cache device mismatch");cache.device=device;
    if(!cache.root)
    {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0};D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;params[0].DescriptorTable={1,&range};
        params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[1].Constants={0,0,8};
        D3D12_STATIC_SAMPLER_DESC sampler{};sampler.Filter=D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;sampler.MaxLOD=D3D12_FLOAT32_MAX;sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
        D3D12_ROOT_SIGNATURE_DESC desc{};desc.NumParameters=2;desc.pParameters=params;desc.NumStaticSamplers=1;desc.pStaticSamplers=&sampler;
        ComPtr<ID3DBlob> code,error;spatial_check(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&code,&error));
        spatial_check(device->CreateRootSignature(0,code->GetBufferPointer(),code->GetBufferSize(),IID_PPV_ARGS(&cache.root)));
    }
    if(!cache.pipelines[index])
    {
        const std::string hlsl=std::string(HDR_PQ_HLSL)+
            "Texture2D<float4> source:register(t0);SamplerState s:register(s0);"
            "cbuffer K:register(b0){float white;float linear_input;float pq_output;float unused;float2 output_reciprocal;float2 padding;}"
            "float decode(float v){return v<=.04045?v/12.92:pow((v+.055)/1.055,2.4);}"
            "float4 main(float4 pos:SV_Position):SV_Target{uint w,h;source.GetDimensions(w,h);"
            "float3 c=source.SampleLevel(s,pos.xy*output_reciprocal,0).rgb;"
            "if(any(isnan(c)))c=0;c=clamp(c,-65000.,65000.);"
            "if(linear_input<.5)c=float3(decode(saturate(c.r)),decode(saturate(c.g)),decode(saturate(c.b)));"
            "if(pq_output>.5)return float4(hw_pq_encode(c,white,pos.xy),1);"
            "return float4(clamp(c*(white/80.),-65000.,65000.),1);}";
        const auto& pixel=hlsl;
        ComPtr<ID3DBlob> vs,ps,error;spatial_check(D3DCompile(rsx_fxaa_vs,std::strlen(rsx_fxaa_vs),nullptr,nullptr,nullptr,"main","vs_5_0",0,0,&vs,&error));
        HRESULT hr=D3DCompile(pixel.data(),pixel.size(),nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&ps,error.ReleaseAndGetAddressOf());
        if(FAILED(hr))throw std::runtime_error(error?static_cast<const char*>(error->GetBufferPointer()):"HDR shader compile failed");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};desc.pRootSignature=cache.root.Get();desc.VS={vs->GetBufferPointer(),vs->GetBufferSize()};desc.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        desc.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;desc.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;desc.RasterizerState.DepthClipEnable=TRUE;
        auto& blend=desc.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=15;
        desc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;desc.NumRenderTargets=1;desc.RTVFormats[0]=output_format;desc.SampleDesc.Count=1;desc.SampleMask=UINT_MAX;
        spatial_check(device->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&cache.pipelines[index])));
    }
    auto output=std::make_shared<hdr_output>();output->source=source;output->root=cache.root;output->pipeline=cache.pipelines[index];
    auto desc=input;desc.Width=width;desc.Height=height;desc.Format=output_format;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&output->image)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&output->srv)));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&output->rtv)));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=input.Format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;srv.Texture2D.MipLevels=1;srv.Shader4ComponentMapping=mapping;
    device->CreateShaderResourceView(source,&srv,output->srv->GetCPUDescriptorHandleForHeapStart());auto rtv=output->rtv->GetCPUDescriptorHandleForHeapStart();device->CreateRenderTargetView(output->image.Get(),nullptr,rtv);
    spatial_transition(commands,source,source_state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    auto* heap=output->srv.Get();commands->SetDescriptorHeaps(1,&heap);commands->SetGraphicsRootSignature(output->root.Get());commands->SetPipelineState(output->pipeline.Get());commands->SetGraphicsRootDescriptorTable(0,output->srv->GetGPUDescriptorHandleForHeapStart());
    const float constants[]={settings.white_nits,settings.transfer==source_transfer::linear?1.f:0.f,pq?1.f:0.f,0,1.f/width,1.f/height,0,0};
    commands->SetGraphicsRoot32BitConstants(1,8,constants,0);
    D3D12_VIEWPORT vp{0,0,float(width),float(height),0,1};D3D12_RECT rect{0,0,LONG(width),LONG(height)};commands->RSSetViewports(1,&vp);commands->RSSetScissorRects(1,&rect);commands->OMSetRenderTargets(1,&rtv,TRUE,nullptr);
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);commands->DrawInstanced(3,1,0,0);
    spatial_transition(commands,output->image.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);spatial_transition(commands,source,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,source_state);return output;
}
}
