// Native-AA output conversion adapted from ps3recomp rsxc_ffx.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include "D3D12FidelityFXDispatch.h"
namespace d3d12::temporal
{
struct fidelityfx_output_cache
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> out8,out16;
};
struct fidelityfx_output_frame
{
    std::shared_ptr<fidelityfx_dispatch_frame> dispatch;
    Microsoft::WRL::ComPtr<ID3D12Resource> image;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    std::uint64_t allocation_bytes=0;
    bool recorded=false;
};
inline std::shared_ptr<fidelityfx_output_frame> create_fidelityfx_output(ID3D12Device* device,
    std::shared_ptr<fidelityfx_dispatch_frame> dispatch,fidelityfx_output_cache& cache)
{
    if(!device||!dispatch||!dispatch->inputs||!dispatch->context||dispatch->context->device()!=device)
        throw std::invalid_argument("Missing/foreign FSR output owner");
    const auto& inputs=*dispatch->inputs;const auto& size=dispatch->context->size();
    if(size.output_width!=inputs.width||size.output_height!=inputs.height)
        throw std::invalid_argument("Scene copyback requires native-AA dimensions");
    if(cache.device.Get()!=device||!cache.out8||!cache.out16)
    {
        constexpr char pixel[]=R"(
cbuffer K : register(b0) {float4 rows[4];float4 sz;};
Texture2D<float4> color : register(t0);
float4 main(float4 pos:SV_Position):SV_Target
{
    float3 c=color.Load(int3(int2(pos.xy),0)).rgb;
    if(sz.w<.5){c=saturate(c);c=lerp(c*12.92,1.055*pow(max(c,0),1.0/2.4)-.055,step(.0031308,c));}
    return float4(c,1);
}
)";
        Microsoft::WRL::ComPtr<ID3DBlob> vs,ps,error;
        spatial_check(D3DCompile(rsx_taa_src,sizeof(rsx_taa_src)-1,nullptr,nullptr,nullptr,"vs_main","vs_5_0",0,0,&vs,&error));
        spatial_check(D3DCompile(pixel,sizeof(pixel)-1,nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&ps,&error));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=inputs.root.Get();pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        pd.SampleMask=~0u;pd.SampleDesc.Count=1;pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.NumRenderTargets=1;
        pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pd.RasterizerState.DepthClipEnable=TRUE;
        auto& blend=pd.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=7;
        fidelityfx_output_cache fresh;fresh.device=device;pd.RTVFormats[0]=DXGI_FORMAT_R8G8B8A8_UNORM;
        spatial_check(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&fresh.out8)));pd.RTVFormats[0]=DXGI_FORMAT_R16G16B16A16_FLOAT;
        spatial_check(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&fresh.out16)));cache=std::move(fresh);
    }
    auto desc=inputs.scene->GetDesc();desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;desc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
    const auto bytes=device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;constexpr UINT64 budget=256ull*1024*1024;
    if(inputs.allocation_bytes>budget||dispatch->allocation_bytes>budget-inputs.allocation_bytes||
        bytes>budget-inputs.allocation_bytes-dispatch->allocation_bytes)throw std::invalid_argument("FSR copyback exceeds frame texture budget");
    auto frame=std::make_shared<fidelityfx_output_frame>();frame->dispatch=std::move(dispatch);frame->root=inputs.root;
    frame->pipeline=desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM?cache.out8:cache.out16;frame->allocation_bytes=bytes;
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&frame->image)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=1;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->rtv)));
    device->CreateRenderTargetView(frame->image.Get(),nullptr,frame->rtv->GetCPUDescriptorHandleForHeapStart());
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=3;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->srv)));
    auto srv=frame->srv->GetCPUDescriptorHandleForHeapStart();for(unsigned i=0;i<3;++i){device->CreateShaderResourceView(frame->dispatch->output.Get(),nullptr,srv);srv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);}
    return frame;
}
// Retain the full owner before first recording. A failed dispatch cannot land.
// Rebind every graphics input: an external SDK may change heaps/root/PSO/state.
inline void record_fidelityfx_output(ID3D12Device* device,ID3D12GraphicsCommandList* commands,fidelityfx_output_frame& frame)
{
    if(!commands||!frame.dispatch||!frame.dispatch->recorded||frame.dispatch->output_consumed||frame.recorded||frame.dispatch->context->device()!=device)
        throw std::invalid_argument("Invalid/repeated/failed FSR output copyback");
    const auto& inputs=*frame.dispatch->inputs;
    spatial_transition(commands,inputs.input.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyResource(frame.image.Get(),inputs.input.Get());
    spatial_transition(commands,inputs.input.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    spatial_transition(commands,frame.image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET);
    spatial_transition(commands,frame.dispatch->output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[]{frame.srv.Get()};commands->SetDescriptorHeaps(1,heaps);commands->SetGraphicsRootSignature(frame.root.Get());commands->SetPipelineState(frame.pipeline.Get());
    commands->SetGraphicsRoot32BitConstants(1,32,inputs.constants.data(),0);commands->SetGraphicsRootDescriptorTable(0,frame.srv->GetGPUDescriptorHandleForHeapStart());
    const D3D12_VIEWPORT viewport{0,0,float(inputs.width),float(inputs.height),0,1};const D3D12_RECT scissor{0,0,LONG(inputs.width),LONG(inputs.height)};
    commands->RSSetViewports(1,&viewport);commands->RSSetScissorRects(1,&scissor);commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const auto rtv=frame.rtv->GetCPUDescriptorHandleForHeapStart();commands->OMSetRenderTargets(1,&rtv,FALSE,nullptr);commands->DrawInstanced(3,1,0,0);
    spatial_transition(commands,frame.image.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
    spatial_transition(commands,inputs.scene.Get(),inputs.scene_state,D3D12_RESOURCE_STATE_COPY_DEST);commands->CopyResource(inputs.scene.Get(),frame.image.Get());
    spatial_transition(commands,inputs.scene.Get(),D3D12_RESOURCE_STATE_COPY_DEST,inputs.scene_state);
    spatial_transition(commands,frame.image.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    frame.dispatch->output_consumed=true;frame.recorded=true;
}
}
