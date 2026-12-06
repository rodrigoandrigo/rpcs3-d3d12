// Input passes adapted from ps3recomp rsxc_ffx.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include "D3D12TemporalAA.h"
namespace d3d12::temporal
{
struct fidelityfx_input_cache
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> linear;
};
struct fidelityfx_inputs
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12Resource> scene,input,depth,velocity,linear,motion;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,2> pipelines;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
    std::array<float,32> constants{};
    D3D12_RESOURCE_STATES scene_state=D3D12_RESOURCE_STATE_GENERIC_READ;
    UINT width=0,height=0;
    std::uint64_t allocation_bytes=0;
    bool recorded=false,reset=true;
};
inline std::shared_ptr<fidelityfx_inputs> create_fidelityfx_inputs(ID3D12Device* device,ID3D12Resource* scene,
    D3D12_RESOURCE_STATES scene_state,ID3D12Resource* depth,ID3D12Resource* velocity,
    const camera_motion& camera,const scene_camera& lens,const taa_jitter& jitter,bool reset,
    taa_pipeline_cache& temporal,fidelityfx_input_cache& cache)
{
    jitter.validate();if(!device||!scene||!depth||!velocity)throw std::invalid_argument("Missing FSR input");
    const auto source=scene->GetDesc();
    for(auto* input:{scene,depth,velocity})
    {
        const auto d=input->GetDesc();Microsoft::WRL::ComPtr<ID3D12Device> owner;
        spatial_check(input->GetDevice(IID_PPV_ARGS(&owner)));
        if(owner.Get()!=device||d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||d.Width!=source.Width||d.Height!=source.Height||
            !d.Width||!d.Height||d.Width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||d.Height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||
            d.DepthOrArraySize!=1||d.MipLevels!=1||d.SampleDesc.Count!=1)
            throw std::invalid_argument("Invalid FSR input device/shape");
    }
    if((source.Format!=DXGI_FORMAT_R8G8B8A8_UNORM&&source.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT)||
        depth->GetDesc().Format!=DXGI_FORMAT_R32_FLOAT||velocity->GetDesc().Format!=DXGI_FORMAT_R16G16_FLOAT||
        !std::isfinite(lens.zk[0])||!std::isfinite(lens.zk[1])||lens.zk[0]<=0)
        throw std::invalid_argument("Unsupported FSR input format/depth");
    prepare_taa_pipelines(device,temporal);
    if(cache.device.Get()!=device||!cache.linear)
    {
        constexpr char pixel[]=R"(
cbuffer K : register(b0) {float4 clip_rows[4];float4 sz;};
Texture2D<float4> color : register(t0);
float4 main(float4 pos:SV_Position):SV_Target
{
    float3 c=color.Load(int3(int2(pos.xy),0)).rgb;
    if(sz.w>.5)c=any(isnan(c))?0:clamp(c,0,65000);
    else {c=saturate(c);c=lerp(c/12.92,pow(max((c+.055)/1.055,0),2.4),step(.04045,c));}
    return float4(c,1);
}
)";
        Microsoft::WRL::ComPtr<ID3DBlob> vs,ps,error;
        spatial_check(D3DCompile(rsx_taa_src,sizeof(rsx_taa_src)-1,nullptr,nullptr,nullptr,"vs_main","vs_5_0",0,0,&vs,&error));
        spatial_check(D3DCompile(pixel,sizeof(pixel)-1,nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&ps,&error));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=temporal.root.Get();pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        pd.SampleMask=~0u;pd.SampleDesc.Count=1;pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.NumRenderTargets=1;pd.RTVFormats[0]=DXGI_FORMAT_R16G16B16A16_FLOAT;
        pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pd.RasterizerState.DepthClipEnable=TRUE;
        auto& blend=pd.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=15;
        fidelityfx_input_cache fresh;fresh.device=device;spatial_check(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&fresh.linear)));cache=std::move(fresh);
    }
    auto result=std::make_shared<fidelityfx_inputs>();result->device=device;result->scene=scene;result->depth=depth;result->velocity=velocity;
    result->scene_state=scene_state;result->root=temporal.root;result->pipelines={cache.linear,temporal.motion};
    result->width=static_cast<UINT>(source.Width);result->height=source.Height;
    bool follow=!reset&&camera.reproject&&!camera.cut;for(float x:camera.previous_clip_from_current)follow=follow&&std::isfinite(x);result->reset=!follow;
    result->constants=temporal_shader_constants(result->width,result->height,source.Format,camera,lens,{},jitter,follow);
    result->constants[18]=float(4u|(follow?11u:0u));
    auto copy_desc=source;copy_desc.Flags=D3D12_RESOURCE_FLAG_NONE;copy_desc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
    auto target_desc=copy_desc;target_desc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;target_desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const auto a=device->GetResourceAllocationInfo(0,1,&copy_desc),b=device->GetResourceAllocationInfo(0,1,&target_desc);
    constexpr UINT64 budget=256ull*1024*1024;
    if(a.SizeInBytes>budget||b.SizeInBytes>(budget-a.SizeInBytes)/2)throw std::invalid_argument("FSR inputs exceed texture budget");
    result->allocation_bytes=a.SizeInBytes+2*b.SizeInBytes;
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&copy_desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&result->input)));
    for(auto* output:{std::addressof(result->linear),std::addressof(result->motion)})spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&target_desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(output->ReleaseAndGetAddressOf())));
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=2;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&result->rtv)));
    auto rtv=result->rtv->GetCPUDescriptorHandleForHeapStart();for(auto* image:{result->linear.Get(),result->motion.Get()}){device->CreateRenderTargetView(image,nullptr,rtv);rtv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);}
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=6;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&result->srv)));
    auto srv=result->srv->GetCPUDescriptorHandleForHeapStart();for(auto* input:{result->input.Get(),depth,velocity,depth,velocity,result->input.Get()}){device->CreateShaderResourceView(input,nullptr,srv);srv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);}
    return result;
}
// Pin before use. Depth and velocity enter in PIXEL_SHADER_RESOURCE. Depth,
// linear and motion leave in NON_PIXEL_SHADER_RESOURCE, ready for SDK compute.
inline void record_fidelityfx_inputs(ID3D12Device* device,ID3D12GraphicsCommandList* commands,fidelityfx_inputs& frame)
{
    if(!commands||frame.device.Get()!=device||frame.recorded)throw std::invalid_argument("Invalid/repeated FSR input recording");
    spatial_transition(commands,frame.scene.Get(),frame.scene_state,D3D12_RESOURCE_STATE_COPY_SOURCE);commands->CopyResource(frame.input.Get(),frame.scene.Get());
    spatial_transition(commands,frame.scene.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,frame.scene_state);
    spatial_transition(commands,frame.input.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[]{frame.srv.Get()};commands->SetDescriptorHeaps(1,heaps);commands->SetGraphicsRootSignature(frame.root.Get());commands->SetGraphicsRoot32BitConstants(1,32,frame.constants.data(),0);
    const D3D12_VIEWPORT viewport{0,0,float(frame.width),float(frame.height),0,1};const D3D12_RECT scissor{0,0,LONG(frame.width),LONG(frame.height)};
    commands->RSSetViewports(1,&viewport);commands->RSSetScissorRects(1,&scissor);commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto srv=frame.srv->GetGPUDescriptorHandleForHeapStart();auto rtv=frame.rtv->GetCPUDescriptorHandleForHeapStart();ID3D12Resource* outputs[]{frame.linear.Get(),frame.motion.Get()};
    for(unsigned pass=0;pass<2;++pass)
    {
        commands->SetPipelineState(frame.pipelines[pass].Get());commands->SetGraphicsRootDescriptorTable(0,srv);commands->OMSetRenderTargets(1,&rtv,FALSE,nullptr);commands->DrawInstanced(3,1,0,0);
        spatial_transition(commands,outputs[pass],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        srv.ptr+=3*device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);rtv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    spatial_transition(commands,frame.depth.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);frame.recorded=true;
}
}
