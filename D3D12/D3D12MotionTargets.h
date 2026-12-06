// Velocity target/unset/far-camera policy adapted from ps3recomp (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include "D3D12MotionCamera.h"
#include "D3D12PostProcess.h"
#include <memory>
#include <vector>
namespace d3d12::temporal
{
inline constexpr float motion_unset=4096.f;
inline constexpr auto motion_raw_format=DXGI_FORMAT_R32G32B32A32_FLOAT;
inline constexpr auto motion_format=DXGI_FORMAT_R16G16_FLOAT;
struct motion_gpu_pipelines
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> far_fill;
};
// One immutable publication per scene/frame. Caller retains the complete owner
// through its producer fence. Source identity is a pinned resource incarnation.
class motion_targets
{
    friend std::shared_ptr<motion_targets> create_motion_targets(ID3D12Device*,ID3D12Resource*,std::uint64_t);
    friend std::shared_ptr<motion_targets> create_motion_snapshot(ID3D12Device*,const motion_targets&,std::uint64_t);
    friend void record_motion_snapshot(ID3D12GraphicsCommandList*,motion_targets&);
    friend void resolve_motion_targets(ID3D12Device*,ID3D12GraphicsCommandList*,motion_targets&,const camera_motion&,motion_gpu_pipelines&,const std::vector<std::uint32_t>&,std::array<float,2>);
    Microsoft::WRL::ComPtr<ID3D12Resource> scene_,raw_,image_,validity_,snapshot_source_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_,srv_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    D3D12_CPU_DESCRIPTOR_HANDLE raw_rtv_{};
    bool begun_=false,sealed_=false;
    std::uint64_t bytes_=0;
public:
    void begin(ID3D12GraphicsCommandList* commands)
    {
        if(!commands||begun_||sealed_)throw std::logic_error("Invalid motion target begin");
        const float unset[]{motion_unset,0,0,0};commands->ClearRenderTargetView(raw_rtv_,unset,0,nullptr);begun_=true;
    }
    std::uint64_t allocation_bytes()const{return bytes_;}
    ID3D12Resource* allocation_identity()const{return raw_.Get();}
    UINT width=0,height=0;
    bool camera_valid=false;
    ID3D12Resource* scene()const{return scene_.Get();}
    ID3D12Resource* raw()const{if(!begun_||sealed_)throw std::logic_error("Motion frame is not writable");return raw_.Get();}
    D3D12_CPU_DESCRIPTOR_HANDLE raw_rtv()const{if(!begun_||sealed_)throw std::logic_error("Motion frame is not writable");return raw_rtv_;}
    ID3D12Resource* image()const{if(!sealed_)throw std::logic_error("Motion frame is not resolved");return image_.Get();}
};
inline std::shared_ptr<motion_targets> create_motion_targets(ID3D12Device* device,ID3D12Resource* scene,std::uint64_t budget=256ull*1024*1024)
{
    if(!device||!scene)throw std::invalid_argument("Missing motion frame device/commands/scene");
    const auto source=scene->GetDesc();
    if(source.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||!source.Width||!source.Height||
        source.Width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||source.Height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||
        source.DepthOrArraySize!=1||source.SampleDesc.Count!=1||source.MipLevels!=1||
        (source.Format!=DXGI_FORMAT_R8G8B8A8_UNORM&&source.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT))
        throw std::invalid_argument("Motion target needs a single-sample 2D scene");
    auto result=std::make_shared<motion_targets>();result->scene_=scene;result->width=static_cast<UINT>(source.Width);result->height=source.Height;
    D3D12_RESOURCE_DESC desc=source;desc.Format=motion_format;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;desc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
    const auto footprint=device->GetResourceAllocationInfo(0,1,&desc);
    auto raw_desc=desc;raw_desc.Format=motion_raw_format;
    const auto raw_footprint=device->GetResourceAllocationInfo(0,1,&raw_desc);
    if(footprint.SizeInBytes>budget||raw_footprint.SizeInBytes>budget-footprint.SizeInBytes)throw std::invalid_argument("Motion frame exceeds 256 MiB raw/output budget");
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_CLEAR_VALUE clear{};clear.Format=motion_raw_format;clear.Color[0]=motion_unset;
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&raw_desc,D3D12_RESOURCE_STATE_RENDER_TARGET,&clear,IID_PPV_ARGS(&result->raw_)));
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&result->image_)));
    result->bytes_=footprint.SizeInBytes+raw_footprint.SizeInBytes;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=2;
    spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&result->rtv_)));
    result->raw_rtv_=result->rtv_->GetCPUDescriptorHandleForHeapStart();device->CreateRenderTargetView(result->raw_.Get(),nullptr,result->raw_rtv_);
    auto output=result->raw_rtv_;output.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    device->CreateRenderTargetView(result->image_.Get(),nullptr,output);
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=1;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&result->srv_)));
    device->CreateShaderResourceView(result->raw_.Get(),nullptr,result->srv_->GetCPUDescriptorHandleForHeapStart());
    return result;
}
// Allocate before recording and retain the destination owner before its first
// GPU use. The source raw texture stays writable for the recorded continuation.
inline std::shared_ptr<motion_targets> create_motion_snapshot(ID3D12Device* device,
    const motion_targets& source,std::uint64_t budget=256ull*1024*1024)
{
    auto* raw=source.raw();
    auto frame=create_motion_targets(device,source.scene(),budget);
    frame->snapshot_source_=raw;
    return frame;
}
inline void record_motion_snapshot(ID3D12GraphicsCommandList* commands,motion_targets& frame)
{
    if(!commands||frame.begun_||frame.sealed_||!frame.snapshot_source_)
        throw std::logic_error("Invalid motion snapshot recording");
    spatial_transition(commands,frame.snapshot_source_.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
    spatial_transition(commands,frame.raw_.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_DEST);
    commands->CopyResource(frame.raw_.Get(),frame.snapshot_source_.Get());
    spatial_transition(commands,frame.snapshot_source_.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET);
    spatial_transition(commands,frame.raw_.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET);
    frame.begun_=true;
}
inline void resolve_motion_targets(ID3D12Device* device,ID3D12GraphicsCommandList* commands,motion_targets& frame,const camera_motion& camera,motion_gpu_pipelines& cache,const std::vector<std::uint32_t>& validity={},std::array<float,2> current_clip_jitter={})
{
    if(!device||!commands||!frame.begun_||frame.sealed_)throw std::invalid_argument("Invalid/resolved motion frame");
    for(float x:current_clip_jitter)if(!std::isfinite(x)||std::fabs(x)>1)throw std::invalid_argument("Invalid motion clip jitter");
    if(cache.device.Get()!=device||!cache.far_fill)
    {
        motion_gpu_pipelines fresh;fresh.device=device;
        D3D12_DESCRIPTOR_RANGE range{};range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=1;
        D3D12_ROOT_PARAMETER params[3]{};params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;params[0].DescriptorTable={1,&range};params[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[1].Constants={0,0,24};params[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        params[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;params[2].Descriptor.ShaderRegister=1;params[2].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd{};rd.NumParameters=3;rd.pParameters=params;Microsoft::WRL::ComPtr<ID3DBlob> root,errors;
        spatial_check(D3D12SerializeRootSignature(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&root,&errors));
        spatial_check(device->CreateRootSignature(0,root->GetBufferPointer(),root->GetBufferSize(),IID_PPV_ARGS(&fresh.root)));
        constexpr char pixel[]=R"(
Texture2D<float4> raw_motion : register(t0);
ByteAddressBuffer valid_draws : register(t1);
cbuffer K : register(b0) { float2 inverse_size;uint far_ok;uint reserved;float4 m[4];float4 jitter; };
float2 main(float4 pos : SV_Position) : SV_Target
{
    if(far_ok & 2u)return float2(4096,0);
    float4 raw=raw_motion.Load(int3(int2(pos.xy),0));
    if(!isfinite(raw.z)||raw.z<0||raw.z>16384)return float2(4096,0);
    uint draw_id=(uint)raw.z;
    if(raw.z!=(float)draw_id)return float2(4096,0);
    [branch] if(draw_id)
    {
        [branch] if(draw_id>=reserved)return float2(4096,0);
        if(valid_draws.Load(draw_id*4)==0 || raw.x>1000.0)return float2(4096,0);
    }
    else if(reserved && raw.x<=1000.0)return float2(4096,0);
    float2 v=raw.xy;
    if(v.x>1000.0)
    {
        if(!(far_ok & 1u))return float2(4096,0);
        float2 uv=pos.xy*inverse_size;
        float4 c=float4(uv.x*2-1-jitter.x,1-uv.y*2-jitter.y,1,1);
        float4 old=float4(dot(m[0],c),dot(m[1],c),dot(m[2],c),dot(m[3],c));
        if(!(old.w>1e-6))return float2(4096,0);
        v=(c.xy-old.xy/old.w)*float2(.5,-.5);
    }
    return all(isfinite(v))&&all(abs(v)<=65504)?v:float2(4096,0);
}
)";
        Microsoft::WRL::ComPtr<ID3DBlob> vs,ps;
        spatial_check(D3DCompile(rsx_fxaa_vs,sizeof(rsx_fxaa_vs)-1,nullptr,nullptr,nullptr,"main","vs_5_0",0,0,&vs,&errors));
        spatial_check(D3DCompile(pixel,sizeof(pixel)-1,nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&ps,&errors));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=fresh.root.Get();pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        pd.SampleMask=~0u;pd.SampleDesc.Count=1;pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.NumRenderTargets=1;pd.RTVFormats[0]=motion_format;
        pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pd.RasterizerState.DepthClipEnable=TRUE;
        auto& blend=pd.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=15;
        spatial_check(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&fresh.far_fill)));cache=std::move(fresh);
    }
    if(validity.size()>16385)throw std::invalid_argument("Motion claim table exceeds draw budget");
    const auto words=validity.empty()?1:validity.size();
    D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=words*4;buffer.Height=1;buffer.DepthOrArraySize=buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES upload{};upload.Type=D3D12_HEAP_TYPE_UPLOAD;
    spatial_check(device->CreateCommittedResource(&upload,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&frame.validity_)));
    void* mapped=nullptr;spatial_check(frame.validity_->Map(0,nullptr,&mapped));
    if(validity.empty())std::memset(mapped,0,4);else std::memcpy(mapped,validity.data(),validity.size()*4);
    frame.validity_->Unmap(0,nullptr);
    frame.root_=cache.root;frame.pipeline_=cache.far_fill;
    bool valid=camera.reproject&&!camera.cut;for(float x:camera.previous_clip_from_current)valid=valid&&std::isfinite(x);
    struct constants {float inverse_size[2];UINT valid,reserved;float matrix[16];float jitter[4];} data{{1.f/frame.width,1.f/frame.height},(valid?1u:0u)|(camera.cut?2u:0u),static_cast<UINT>(validity.size()),{}};
    static_assert(sizeof(data)==96);std::memcpy(data.matrix,camera.previous_clip_from_current.data(),64);
    data.jitter[0]=current_clip_jitter[0];data.jitter[1]=current_clip_jitter[1];
    spatial_transition(commands,frame.raw_.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[]{frame.srv_.Get()};commands->SetDescriptorHeaps(1,heaps);commands->SetGraphicsRootSignature(frame.root_.Get());commands->SetPipelineState(frame.pipeline_.Get());
    commands->SetGraphicsRootDescriptorTable(0,frame.srv_->GetGPUDescriptorHandleForHeapStart());commands->SetGraphicsRoot32BitConstants(1,24,&data,0);commands->SetGraphicsRootShaderResourceView(2,frame.validity_->GetGPUVirtualAddress());
    auto output=frame.raw_rtv_;output.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    commands->OMSetRenderTargets(1,&output,FALSE,nullptr);D3D12_VIEWPORT viewport{0,0,float(frame.width),float(frame.height),0,1};D3D12_RECT scissor{0,0,LONG(frame.width),LONG(frame.height)};
    commands->RSSetViewports(1,&viewport);commands->RSSetScissorRects(1,&scissor);commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);commands->DrawInstanced(3,1,0,0);
    spatial_transition(commands,frame.image_.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    frame.camera_valid=valid;frame.sealed_=true;
}
}
