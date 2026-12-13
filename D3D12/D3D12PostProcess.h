#pragma once
#include "D3D12ResourceStates.h"
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <memory>
#include <array>
#include <cstring>
#include <stdexcept>
#include <string>
#include "D3D12PostProcessSettings.h"
#include "postprocess/rsx_fxaa.h"
#include "postprocess/rsx_outfilter.h"
#include "postprocess/rsx_sharpen.h"
#include "D3D12Fsr1.h"

namespace d3d12
{
enum class spatial_pass { scale, fxaa, sharpen, fsr1, rcas, letterbox };
struct spatial_pipelines
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> scale, fxaa, sharpen, fsr1, rcas, letterbox;
};
struct spatial_output
{
    Microsoft::WRL::ComPtr<ID3D12Resource> source, image;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv, rtv;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
};
inline void spatial_check(HRESULT hr)
{
    if (FAILED(hr)) throw std::runtime_error("D3D12 spatial pass HRESULT " + std::to_string(static_cast<unsigned long>(hr)));
}
inline void spatial_transition(ID3D12GraphicsCommandList* commands,ID3D12Resource* resource,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to)
{
    if(from==to)return;D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition={resource,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,from,to};d3d12::barriers::record(commands,1,&b);
}
// Standalone native pass: caller retains this owner to its producer fence and
// restores graphics state afterward. Input state is restored before return.
inline std::shared_ptr<spatial_output> run_spatial_pass(ID3D12Device* device,
    ID3D12GraphicsCommandList* commands,ID3D12Resource* source,D3D12_RESOURCE_STATES source_state,
    UINT width,UINT height,spatial_pass mode,spatial_pipelines& cache,
    UINT mapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,float sharpness=0.f)
{
    using Microsoft::WRL::ComPtr;
    if(!device||!commands||!source||!width||!height)throw std::invalid_argument("Missing spatial pass input");
    const auto input=source->GetDesc();
    if(input.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||input.SampleDesc.Count!=1||input.DepthOrArraySize!=1||
       width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("Unsupported spatial pass layout");
    if(mode!=spatial_pass::fxaa&&mode!=spatial_pass::scale&&mode!=spatial_pass::sharpen&&mode!=spatial_pass::fsr1&&mode!=spatial_pass::rcas&&mode!=spatial_pass::letterbox)throw std::invalid_argument("Unknown spatial pass");
    if(!std::isfinite(sharpness)||sharpness<0||sharpness>1)throw std::invalid_argument("Invalid sharpening strength");
    const bool aa=mode==spatial_pass::fxaa;
    const bool filtered=mode==spatial_pass::fxaa||mode==spatial_pass::sharpen||mode==spatial_pass::rcas;
    if(filtered&&(input.MipLevels!=1||input.Format!=DXGI_FORMAT_R8G8B8A8_UNORM||input.Width!=width||input.Height!=height||mapping!=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING))
        throw std::invalid_argument("Spatial filtering requires a canonical RGBA8 snapshot of the same dimensions");
    if(!filtered&&(double(input.Width)/width>11.0||double(input.Height)/height>11.0))
        throw std::invalid_argument("Area scaling ratios over 11 require staged reduction");
    if(cache.device&&cache.device.Get()!=device)throw std::invalid_argument("Spatial pass cache device mismatch");
    cache.device=device;
    if(!cache.root)
    {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0};
        D3D12_ROOT_PARAMETER parameter[2]{};parameter[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;parameter[0].DescriptorTable={1,&range};
        parameter[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;parameter[1].Constants={0,0,8};
        D3D12_STATIC_SAMPLER_DESC sampler{};sampler.Filter=D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;sampler.MaxLOD=D3D12_FLOAT32_MAX;
        sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
        D3D12_ROOT_SIGNATURE_DESC desc{};desc.NumParameters=2;desc.pParameters=parameter;desc.NumStaticSamplers=1;desc.pStaticSamplers=&sampler;
        ComPtr<ID3DBlob> root,error;spatial_check(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&root,&error));
        spatial_check(device->CreateRootSignature(0,root->GetBufferPointer(),root->GetBufferSize(),IID_PPV_ARGS(cache.root.GetAddressOf())));
    }
    auto& pipeline=mode==spatial_pass::sharpen?cache.sharpen:aa?cache.fxaa:mode==spatial_pass::fsr1?cache.fsr1:mode==spatial_pass::rcas?cache.rcas:mode==spatial_pass::letterbox?cache.letterbox:cache.scale;
    if(!pipeline)
    {
        ComPtr<ID3DBlob> vs,ps,error;
        spatial_check(D3DCompile(rsx_fxaa_vs,std::strlen(rsx_fxaa_vs),nullptr,nullptr,nullptr,"main","vs_5_0",0,0,&vs,&error));
        const char* blit="Texture2D<float4> image:register(t0);cbuffer Params:register(b0){float4 p0;float4 p1;}float4 main(float4 p:SV_POSITION):SV_TARGET{return float4(image.Load(int3(int2(p.xy-p0.xy),0)).rgb,1);}";
        const char* pixel=mode==spatial_pass::sharpen?rsx_sharpen_ps:aa?rsx_fxaa_ps:mode==spatial_pass::fsr1?fsr1_easu_shader:mode==spatial_pass::rcas?fsr1_rcas_shader:mode==spatial_pass::letterbox?blit:rsx_outfilter_ps;
        fsr1_includes includes;
        HRESULT hr=D3DCompile(pixel,std::strlen(pixel),nullptr,nullptr,&includes,"main","ps_5_0",0,0,&ps,error.ReleaseAndGetAddressOf());
        if(FAILED(hr))throw std::runtime_error(error?static_cast<const char*>(error->GetBufferPointer()):"Spatial shader compilation failed");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};desc.pRootSignature=cache.root.Get();
        desc.VS={vs->GetBufferPointer(),vs->GetBufferSize()};desc.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        desc.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;desc.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;desc.RasterizerState.DepthClipEnable=TRUE;
        auto& blend=desc.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;
        blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=filtered?7:15;
        desc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;desc.NumRenderTargets=1;desc.RTVFormats[0]=DXGI_FORMAT_R8G8B8A8_UNORM;desc.SampleDesc.Count=1;desc.SampleMask=UINT_MAX;
        spatial_check(device->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(pipeline.GetAddressOf())));
    }
    auto result=std::make_shared<spatial_output>();result->source=source;result->root=cache.root;result->pipeline=pipeline;
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
    auto output=input;output.Width=width;output.Height=height;output.MipLevels=1;output.Format=DXGI_FORMAT_R8G8B8A8_UNORM;output.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    spatial_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&output,filtered?D3D12_RESOURCE_STATE_COPY_DEST:D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(result->image.GetAddressOf())));
    if(filtered)
    {
        spatial_transition(commands,source,source_state,D3D12_RESOURCE_STATE_COPY_SOURCE);commands->CopyResource(result->image.Get(),source);
        spatial_transition(commands,result->image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET);
        spatial_transition(commands,source,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    else spatial_transition(commands,source,source_state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(result->srv.GetAddressOf())));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(result->rtv.GetAddressOf())));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=input.Format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;srv.Texture2D.MipLevels=1;srv.Shader4ComponentMapping=mapping;
    device->CreateShaderResourceView(source,&srv,result->srv->GetCPUDescriptorHandleForHeapStart());
    auto rtv=result->rtv->GetCPUDescriptorHandleForHeapStart();device->CreateRenderTargetView(result->image.Get(),nullptr,rtv);
    auto* descriptors=result->srv.Get();commands->SetDescriptorHeaps(1,&descriptors);commands->SetGraphicsRootSignature(result->root.Get());commands->SetPipelineState(result->pipeline.Get());
    commands->SetGraphicsRootDescriptorTable(0,result->srv->GetGPUDescriptorHandleForHeapStart());
    std::array<float,8> constants{};
    if(filtered)constants={1.f/width,1.f/height,float(width),float(height),sharpness,0,0,0};
    else constants={0,0,float(input.Width)/width,float(input.Height)/height,float(input.Width),float(input.Height),float(width),float(height)};
    if(mode==spatial_pass::letterbox)
    {
        if(input.Width>width||input.Height>height)throw std::invalid_argument("Letterbox source exceeds canvas");
        constants[0]=float((width-UINT(input.Width))/2);constants[1]=float((height-input.Height)/2);
        const float black[]{0,0,0,1};commands->ClearRenderTargetView(rtv,black,0,nullptr);
    }
    commands->SetGraphicsRoot32BitConstants(1,8,constants.data(),0);
    D3D12_VIEWPORT vp{0,0,float(width),float(height),0,1};D3D12_RECT rect{0,0,LONG(width),LONG(height)};
    if(mode==spatial_pass::letterbox)vp={constants[0],constants[1],float(input.Width),float(input.Height),0,1};
    commands->RSSetViewports(1,&vp);commands->RSSetScissorRects(1,&rect);commands->OMSetRenderTargets(1,&rtv,TRUE,nullptr);
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);commands->DrawInstanced(3,1,0,0);
    spatial_transition(commands,result->image.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    spatial_transition(commands,source,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,source_state);
    return result;
}
}
