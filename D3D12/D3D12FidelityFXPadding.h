#pragma once
#include "D3D12FidelityFXInputs.h"
namespace d3d12::temporal
{
struct fidelityfx_padding_cache
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,3> pipelines;
};
struct fidelityfx_padding_frame
{
    std::shared_ptr<fidelityfx_inputs> inputs;
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>,3> images; // linear/depth/motion
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,3> pipelines;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
    UINT width=0,height=0;std::uint64_t allocation_bytes=0;bool recorded=false;
};
inline std::shared_ptr<fidelityfx_padding_frame> create_fidelityfx_padding(ID3D12Device* device,
    std::shared_ptr<fidelityfx_inputs> inputs,UINT width,UINT height,fidelityfx_padding_cache& cache)
{
    if(!device||!inputs||inputs->device.Get()!=device||width<inputs->width||height<inputs->height||
        width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("Invalid FidelityFX padded extent/device");
    if(cache.device.Get()!=device||!cache.pipelines[0])
    {
        constexpr char source[]=R"(
cbuffer K:register(b0){float4 extent;};
Texture2D<float4> color:register(t0);
Texture2D<float> depth:register(t1);
Texture2D<float4> motion:register(t2);
int3 coord(float4 p){return int3(min(int2(p.xy),int2(extent.xy)-1),0);}
float4 color_main(float4 p:SV_Position):SV_Target{return color.Load(coord(p));}
float depth_main(float4 p:SV_Position):SV_Target{return depth.Load(coord(p));}
float4 motion_main(float4 p:SV_Position):SV_Target{float4 v=motion.Load(coord(p));v.xy*=extent.zw;return v;}
)";
        Microsoft::WRL::ComPtr<ID3DBlob> vs,error;spatial_check(D3DCompile(rsx_taa_src,sizeof(rsx_taa_src)-1,nullptr,nullptr,nullptr,"vs_main","vs_5_0",0,0,&vs,&error));
        fidelityfx_padding_cache fresh;fresh.device=device;const char* entries[]{"color_main","depth_main","motion_main"};
        for(unsigned i=0;i<3;++i)
        {
            Microsoft::WRL::ComPtr<ID3DBlob> ps;spatial_check(D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,entries[i],"ps_5_0",0,0,&ps,&error));
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=inputs->root.Get();pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
            pd.SampleMask=~0u;pd.SampleDesc.Count=1;pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.NumRenderTargets=1;pd.RTVFormats[0]=i==1?DXGI_FORMAT_R32_FLOAT:DXGI_FORMAT_R16G16B16A16_FLOAT;
            pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pd.RasterizerState.DepthClipEnable=TRUE;
            auto& blend=pd.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=15;
            spatial_check(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&fresh.pipelines[i])));
        }
        cache=std::move(fresh);
    }
    auto frame=std::make_shared<fidelityfx_padding_frame>();frame->inputs=std::move(inputs);frame->pipelines=cache.pipelines;frame->width=width;frame->height=height;
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=width;desc.Height=height;desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;constexpr UINT64 budget=256ull*1024*1024;
    for(unsigned i=0;i<3;++i)
    {
        desc.Format=i==1?DXGI_FORMAT_R32_FLOAT:DXGI_FORMAT_R16G16B16A16_FLOAT;
        const auto bytes=device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
        if(frame->allocation_bytes>budget||bytes>budget-frame->allocation_bytes)throw std::invalid_argument("FidelityFX padding exceeds texture budget");frame->allocation_bytes+=bytes;
        spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&frame->images[i])));
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=3;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->rtv)));
    auto rtv=frame->rtv->GetCPUDescriptorHandleForHeapStart();for(const auto& image:frame->images){device->CreateRenderTargetView(image.Get(),nullptr,rtv);rtv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);}
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->srv)));
    auto srv=frame->srv->GetCPUDescriptorHandleForHeapStart();for(auto* image:{frame->inputs->linear.Get(),frame->inputs->depth.Get(),frame->inputs->motion.Get()}){device->CreateShaderResourceView(image,nullptr,srv);srv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);}
    return frame;
}
inline void record_fidelityfx_padding(ID3D12Device* device,ID3D12GraphicsCommandList* commands,fidelityfx_padding_frame& frame)
{
    if(!commands||!frame.inputs||frame.inputs->device.Get()!=device||!frame.inputs->recorded||frame.recorded)throw std::invalid_argument("Invalid/repeated FidelityFX padding");
    for(auto* image:{frame.inputs->linear.Get(),frame.inputs->depth.Get(),frame.inputs->motion.Get()})spatial_transition(commands,image,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[]{frame.srv.Get()};commands->SetDescriptorHeaps(1,heaps);commands->SetGraphicsRootSignature(frame.inputs->root.Get());
    std::array<float,32> constants{};constants[0]=float(frame.inputs->width);constants[1]=float(frame.inputs->height);constants[2]=float(frame.inputs->width)/frame.width;constants[3]=float(frame.inputs->height)/frame.height;
    commands->SetGraphicsRoot32BitConstants(1,32,constants.data(),0);commands->SetGraphicsRootDescriptorTable(0,frame.srv->GetGPUDescriptorHandleForHeapStart());
    D3D12_VIEWPORT viewport{0,0,float(frame.width),float(frame.height),0,1};D3D12_RECT scissor{0,0,LONG(frame.width),LONG(frame.height)};
    commands->RSSetViewports(1,&viewport);commands->RSSetScissorRects(1,&scissor);commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);auto rtv=frame.rtv->GetCPUDescriptorHandleForHeapStart();
    for(unsigned i=0;i<3;++i){commands->SetPipelineState(frame.pipelines[i].Get());commands->OMSetRenderTargets(1,&rtv,FALSE,nullptr);commands->DrawInstanced(3,1,0,0);spatial_transition(commands,frame.images[i].Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);rtv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);}
    for(auto* image:{frame.inputs->linear.Get(),frame.inputs->depth.Get(),frame.inputs->motion.Get()})spatial_transition(commands,image,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);frame.recorded=true;
}
}
