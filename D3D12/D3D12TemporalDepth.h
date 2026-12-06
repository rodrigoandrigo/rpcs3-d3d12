#pragma once
#include "D3D12PostProcess.h"
namespace d3d12::temporal
{
struct depth_snapshot_cache
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
};
struct depth_snapshot
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12Resource> source,copy,image;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
    D3D12_RESOURCE_STATES source_state{};
    UINT width=0,height=0;UINT64 allocation_bytes=0;
    bool recorded=false;
};
inline std::pair<DXGI_FORMAT,DXGI_FORMAT> depth_snapshot_formats(DXGI_FORMAT input)
{
    switch(input)
    {
    case DXGI_FORMAT_D16_UNORM:case DXGI_FORMAT_R16_TYPELESS:return {DXGI_FORMAT_R16_TYPELESS,DXGI_FORMAT_R16_UNORM};
    case DXGI_FORMAT_D24_UNORM_S8_UINT:case DXGI_FORMAT_R24G8_TYPELESS:return {DXGI_FORMAT_R24G8_TYPELESS,DXGI_FORMAT_R24_UNORM_X8_TYPELESS};
    case DXGI_FORMAT_D32_FLOAT:case DXGI_FORMAT_R32_TYPELESS:case DXGI_FORMAT_R32_FLOAT:return {DXGI_FORMAT_R32_TYPELESS,DXGI_FORMAT_R32_FLOAT};
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:case DXGI_FORMAT_R32G8X24_TYPELESS:return {DXGI_FORMAT_R32G8X24_TYPELESS,DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS};
    default:throw std::invalid_argument("Unsupported temporal depth format");
    }
}
inline void prepare_depth_snapshot(ID3D12Device* device,depth_snapshot_cache& cache)
{
    if(cache.device.Get()==device&&cache.pipeline)return;
    depth_snapshot_cache fresh;fresh.device=device;
    D3D12_DESCRIPTOR_RANGE range{};range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=1;
    D3D12_ROOT_PARAMETER parameter{};parameter.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;parameter.DescriptorTable={1,&range};parameter.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd{};rd.NumParameters=1;rd.pParameters=&parameter;Microsoft::WRL::ComPtr<ID3DBlob> root,error;
    spatial_check(D3D12SerializeRootSignature(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&root,&error));spatial_check(device->CreateRootSignature(0,root->GetBufferPointer(),root->GetBufferSize(),IID_PPV_ARGS(&fresh.root)));
    constexpr char pixel[]="Texture2D<float> depth : register(t0); float main(float4 position : SV_Position) : SV_Target { return depth.Load(int3(int2(position.xy),0)); }";
    Microsoft::WRL::ComPtr<ID3DBlob> vs,ps;
    spatial_check(D3DCompile(rsx_fxaa_vs,sizeof(rsx_fxaa_vs)-1,nullptr,nullptr,nullptr,"main","vs_5_0",0,0,&vs,&error));
    spatial_check(D3DCompile(pixel,sizeof(pixel)-1,nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&ps,&error));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=fresh.root.Get();pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};pd.NumRenderTargets=1;pd.RTVFormats[0]=DXGI_FORMAT_R32_FLOAT;
    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.SampleDesc.Count=1;pd.SampleMask=~0u;pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pd.RasterizerState.DepthClipEnable=TRUE;
    auto& blend=pd.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=1;
    spatial_check(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&fresh.pipeline)));cache=std::move(fresh);
}
// Command-free creation. Pin the owner before recording. A typeless copy makes
// typed or DENY_SHADER_RESOURCE depth sampleable without reinterpreting its bytes
// as R32 colour or creating an invalid SRV on the original DSV resource.
inline std::shared_ptr<depth_snapshot> create_depth_snapshot(ID3D12Device* device,ID3D12Resource* source,
    D3D12_RESOURCE_STATES state,depth_snapshot_cache& cache)
{
    if(!device||!source)throw std::invalid_argument("Missing temporal depth input");
    auto desc=source->GetDesc();
    if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||!desc.Width||!desc.Height||desc.DepthOrArraySize!=1||desc.MipLevels!=1||desc.SampleDesc.Count!=1)
        throw std::invalid_argument("Temporal depth requires single-sample 2D input");
    const auto formats=depth_snapshot_formats(desc.Format);
    Microsoft::WRL::ComPtr<ID3D12Device> source_device;spatial_check(source->GetDevice(IID_PPV_ARGS(&source_device)));if(source_device.Get()!=device)throw std::invalid_argument("Foreign depth input device");
    auto copy_desc=desc;copy_desc.Format=formats.first;copy_desc.Flags=(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)?D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL:D3D12_RESOURCE_FLAG_NONE;copy_desc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
    auto image_desc=copy_desc;image_desc.Format=DXGI_FORMAT_R32_FLOAT;image_desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const auto a=device->GetResourceAllocationInfo(0,1,&copy_desc),b=device->GetResourceAllocationInfo(0,1,&image_desc);
    constexpr UINT64 budget=256ull*1024*1024;if(a.SizeInBytes>budget||b.SizeInBytes>budget-a.SizeInBytes)throw std::invalid_argument("Temporal depth exceeds texture budget");
    prepare_depth_snapshot(device,cache);
    auto frame=std::make_shared<depth_snapshot>();frame->device=device;frame->source=source;frame->source_state=state;frame->width=static_cast<UINT>(desc.Width);frame->height=desc.Height;frame->allocation_bytes=a.SizeInBytes+b.SizeInBytes;frame->root=cache.root;frame->pipeline=cache.pipeline;
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&copy_desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&frame->copy)));
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&image_desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&frame->image)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=1;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->srv)));D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=formats.second;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2D.MipLevels=1;
    device->CreateShaderResourceView(frame->copy.Get(),&srv,frame->srv->GetCPUDescriptorHandleForHeapStart());
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->rtv)));device->CreateRenderTargetView(frame->image.Get(),nullptr,frame->rtv->GetCPUDescriptorHandleForHeapStart());return frame;
}
inline void record_depth_snapshot(ID3D12Device* device,ID3D12GraphicsCommandList* commands,depth_snapshot& frame)
{
    if(!device||frame.device.Get()!=device||!commands||frame.recorded)throw std::invalid_argument("Invalid/repeated depth recording");
    spatial_transition(commands,frame.source.Get(),frame.source_state,D3D12_RESOURCE_STATE_COPY_SOURCE);commands->CopyResource(frame.copy.Get(),frame.source.Get());
    spatial_transition(commands,frame.source.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,frame.source_state);
    spatial_transition(commands,frame.copy.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[]{frame.srv.Get()};commands->SetDescriptorHeaps(1,heaps);commands->SetGraphicsRootSignature(frame.root.Get());commands->SetPipelineState(frame.pipeline.Get());commands->SetGraphicsRootDescriptorTable(0,frame.srv->GetGPUDescriptorHandleForHeapStart());
    auto rtv=frame.rtv->GetCPUDescriptorHandleForHeapStart();commands->OMSetRenderTargets(1,&rtv,FALSE,nullptr);
    D3D12_VIEWPORT viewport{0,0,float(frame.width),float(frame.height),0,1};D3D12_RECT scissor{0,0,LONG(frame.width),LONG(frame.height)};commands->RSSetViewports(1,&viewport);commands->RSSetScissorRects(1,&scissor);commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);commands->DrawInstanced(3,1,0,0);
    spatial_transition(commands,frame.image.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);frame.recorded=true;
}
}
