#pragma once
#include "D3D12PostProcess.h"
#include "D3D12MotionCamera.h"
#include "postprocess/rsx_taa.h"
#include <limits>
namespace d3d12::temporal
{
struct taa_settings
{
    float blend=.1f,tolerance=.1f,sharpness=.5f,gamma=1.f;
    void validate()const
    {
        if(!std::isfinite(blend)||blend<.02f||blend>1||!std::isfinite(tolerance)||tolerance<0||tolerance>10||
            !std::isfinite(sharpness)||sharpness<0||sharpness>1||!std::isfinite(gamma)||gamma<.25f||gamma>4)
            throw std::invalid_argument("Invalid temporal AA settings");
    }
};
struct taa_jitter
{
    std::array<float,2> current_clip{},previous_clip{};
    void validate()const
    {
        for(const auto& sample:{current_clip,previous_clip})for(float x:sample)
            if(!std::isfinite(x)||std::fabs(x)>1)throw std::invalid_argument("Invalid TAA clip jitter");
    }
};
struct taa_pipeline_cache
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> motion,resolve,out8,out16;
};
struct taa_frame
{
    // Immutable after record_taa_frame. Retain the entire owner to its fence.
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12Resource> source,depth,velocity,previous,motion,history,image;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,3> pipelines;
    std::array<float,32> constants{};
    UINT width=0,height=0;
    DXGI_FORMAT format=DXGI_FORMAT_UNKNOWN;
    bool recorded=false,follow=false;
    std::uint64_t allocation_bytes=0;
};
// Publication identity is supplied by the caller's actual scene/queue contract.
// A resource alone does not establish temporal continuity.
struct taa_identity { std::uint64_t sequence=0,scene=0,epoch=0; };
class taa_history
{
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12Resource> image_;
    taa_identity identity_{};UINT width_=0,height_=0;DXGI_FORMAT format_=DXGI_FORMAT_UNKNOWN;
public:
    void forget(){device_.Reset();image_.Reset();identity_={};width_=height_=0;format_=DXGI_FORMAT_UNKNOWN;}
    Microsoft::WRL::ComPtr<ID3D12Resource> previous(ID3D12Device* device,const D3D12_RESOURCE_DESC& scene,
        taa_identity id,bool camera_valid)const
    {
        if(!camera_valid||!image_||device_.Get()!=device||!id.scene||id.scene!=identity_.scene||id.epoch!=identity_.epoch||
            identity_.sequence==UINT64_MAX||id.sequence!=identity_.sequence+1||scene.Width!=width_||scene.Height!=height_||scene.Format!=format_)return {};
        return image_;
    }
    // Call only after the producer commands were actually submitted. Store the
    // history texture directly, avoiding an unbounded chain of frame owners.
    void commit(ID3D12Device* device,const taa_frame& frame,taa_identity id)
    {
        if(!device||frame.device.Get()!=device||!frame.recorded||!id.scene)throw std::invalid_argument("Unsubmitted/invalid TAA history publication");
        device_=device;image_=frame.history;identity_=id;width_=frame.width;height_=frame.height;format_=frame.format;
    }
};
inline void prepare_taa_pipelines(ID3D12Device* device,taa_pipeline_cache& cache)
{
    if(cache.device.Get()==device&&cache.out16)return;
    taa_pipeline_cache fresh;fresh.device=device;
    D3D12_DESCRIPTOR_RANGE range{};range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=3;
    D3D12_ROOT_PARAMETER params[2]{};params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;params[0].DescriptorTable={1,&range};params[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[1].Constants={0,0,32};params[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};sampler.Filter=D3D12_FILTER_MIN_MAG_MIP_LINEAR;sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;sampler.MaxLOD=D3D12_FLOAT32_MAX;sampler.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    D3D12_ROOT_SIGNATURE_DESC rd{};rd.NumParameters=2;rd.pParameters=params;rd.NumStaticSamplers=1;rd.pStaticSamplers=&sampler;
    Microsoft::WRL::ComPtr<ID3DBlob> root,error;spatial_check(D3D12SerializeRootSignature(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&root,&error));
    spatial_check(device->CreateRootSignature(0,root->GetBufferPointer(),root->GetBufferSize(),IID_PPV_ARGS(&fresh.root)));
    auto compile=[&](const char* entry,const char* profile){Microsoft::WRL::ComPtr<ID3DBlob> code;spatial_check(D3DCompile(rsx_taa_src,sizeof(rsx_taa_src)-1,nullptr,nullptr,nullptr,entry,profile,0,0,&code,&error));return code;};
    auto vs=compile("vs_main","vs_5_0");
    auto pipeline=[&](const char* entry,DXGI_FORMAT format,unsigned mask)
    {
        auto ps=compile(entry,"ps_5_0");D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=fresh.root.Get();pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        pd.SampleMask=~0u;pd.SampleDesc.Count=1;pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.NumRenderTargets=1;pd.RTVFormats[0]=format;
        pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pd.RasterizerState.DepthClipEnable=TRUE;
        auto& blend=pd.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=static_cast<UINT8>(mask);
        Microsoft::WRL::ComPtr<ID3D12PipelineState> result;spatial_check(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&result)));return result;
    };
    fresh.motion=pipeline("ps_motion",DXGI_FORMAT_R16G16B16A16_FLOAT,15);fresh.resolve=pipeline("ps_resolve",DXGI_FORMAT_R16G16B16A16_FLOAT,15);
    fresh.out8=pipeline("ps_out",DXGI_FORMAT_R8G8B8A8_UNORM,7);fresh.out16=pipeline("ps_out",DXGI_FORMAT_R16G16B16A16_FLOAT,7);cache=std::move(fresh);
}
inline std::array<float,32> temporal_shader_constants(UINT width,UINT height,DXGI_FORMAT format,
    const camera_motion& camera,const scene_camera& lens,const taa_settings& settings,const taa_jitter& jitter,bool follow)
{
    std::array<float,32> k{};std::copy(camera.previous_clip_from_current.begin(),camera.previous_clip_from_current.end(),k.begin());
    k[16]=float(width);k[17]=float(height);k[18]=follow?11.f:0.f;k[19]=format==DXGI_FORMAT_R16G16B16A16_FLOAT?1.f:0.f;
    k[20]=lens.zk[0];k[21]=lens.zk[1];
    k[22]=(jitter.previous_clip[0]-jitter.current_clip[0])*.5f;
    k[23]=(jitter.current_clip[1]-jitter.previous_clip[1])*.5f;
    k[28]=jitter.current_clip[0];k[29]=jitter.current_clip[1];
    k[30]=jitter.previous_clip[0];k[31]=jitter.previous_clip[1];
    k[24]=settings.blend;k[25]=settings.tolerance;k[26]=settings.sharpness;k[27]=settings.gamma;
    return k;
}
inline std::shared_ptr<taa_frame> create_taa_frame(ID3D12Device* device,ID3D12Resource* scene,ID3D12Resource* depth,
    ID3D12Resource* velocity,ID3D12Resource* previous,const camera_motion& camera,const scene_camera& lens,
    const taa_settings& settings,taa_pipeline_cache& cache,const taa_jitter& jitter={})
{
    settings.validate();jitter.validate();if(!device||!scene||!depth||!velocity)throw std::invalid_argument("Missing TAA input");
    const auto source=scene->GetDesc();
    auto matches=[&](ID3D12Resource* input){const auto d=input->GetDesc();return d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D&&d.Width==source.Width&&d.Height==source.Height&&d.SampleDesc.Count==1&&d.MipLevels==1&&d.DepthOrArraySize==1;};
    if(!matches(scene)||!matches(depth)||!matches(velocity)||!source.Width||!source.Height||
        (source.Format!=DXGI_FORMAT_R8G8B8A8_UNORM&&source.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT)||
        depth->GetDesc().Format!=DXGI_FORMAT_R32_FLOAT||velocity->GetDesc().Format!=DXGI_FORMAT_R16G16_FLOAT||
        !std::isfinite(lens.zk[0])||!std::isfinite(lens.zk[1])||lens.zk[0]<=0)throw std::invalid_argument("Unsupported TAA input/depth convention");
    if(previous&&(!matches(previous)||previous->GetDesc().Format!=DXGI_FORMAT_R16G16B16A16_FLOAT))throw std::invalid_argument("Invalid TAA history texture");
    for(auto* input:{scene,depth,velocity,previous})
        if(input){Microsoft::WRL::ComPtr<ID3D12Device> owner;spatial_check(input->GetDevice(IID_PPV_ARGS(&owner)));if(owner.Get()!=device)throw std::invalid_argument("Foreign TAA input device");}
    prepare_taa_pipelines(device,cache);
    auto frame=std::make_shared<taa_frame>();frame->device=device;frame->source=scene;frame->depth=depth;frame->velocity=velocity;frame->previous=previous;
    frame->width=static_cast<UINT>(source.Width);frame->height=source.Height;frame->format=source.Format;frame->root=cache.root;
    frame->pipelines={cache.motion,cache.resolve,source.Format==DXGI_FORMAT_R8G8B8A8_UNORM?cache.out8:cache.out16};
    bool follow=previous&&camera.reproject&&!camera.cut;for(float x:camera.previous_clip_from_current)follow=follow&&std::isfinite(x);frame->follow=follow;
    frame->constants=temporal_shader_constants(frame->width,frame->height,source.Format,camera,lens,settings,jitter,follow);
    D3D12_RESOURCE_DESC desc=source;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;desc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;desc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    auto output_desc=desc;output_desc.Format=source.Format;
    const auto a=device->GetResourceAllocationInfo(0,1,&desc),b=device->GetResourceAllocationInfo(0,1,&output_desc);
    constexpr UINT64 budget=256ull*1024*1024;if(a.SizeInBytes>budget/2||b.SizeInBytes>budget-2*a.SizeInBytes)throw std::invalid_argument("TAA frame exceeds texture budget");
    frame->allocation_bytes=2*a.SizeInBytes+b.SizeInBytes;
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&frame->motion)));
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&frame->history)));
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&output_desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&frame->image)));
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=3;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->rtv)));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=9;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->srv)));
    ID3D12Resource* targets[]{frame->motion.Get(),frame->history.Get(),frame->image.Get()};
    auto rtv=frame->rtv->GetCPUDescriptorHandleForHeapStart();for(auto* target:targets){device->CreateRenderTargetView(target,nullptr,rtv);rtv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);}
    ID3D12Resource* inputs[]{depth,velocity,scene,scene,frame->motion.Get(),previous?previous:scene,frame->history.Get(),scene,scene};
    auto srv=frame->srv->GetCPUDescriptorHandleForHeapStart();for(auto* input:inputs){device->CreateShaderResourceView(input,nullptr,srv);srv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);}
    return frame;
}
// All inputs must be in PIXEL_SHADER_RESOURCE and remain immutable through the
// producer fence. Creation is command-free: pin owner before this first use.
inline void record_taa_frame(ID3D12Device* device,ID3D12GraphicsCommandList* commands,taa_frame& frame)
{
    if(!device||frame.device.Get()!=device||!commands||frame.recorded)throw std::invalid_argument("Invalid/repeated TAA recording");
    spatial_transition(commands,frame.source.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);commands->CopyResource(frame.image.Get(),frame.source.Get());
    spatial_transition(commands,frame.source.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    spatial_transition(commands,frame.image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12DescriptorHeap* heaps[]{frame.srv.Get()};commands->SetDescriptorHeaps(1,heaps);commands->SetGraphicsRootSignature(frame.root.Get());commands->SetGraphicsRoot32BitConstants(1,32,frame.constants.data(),0);
    D3D12_VIEWPORT viewport{0,0,float(frame.width),float(frame.height),0,1};D3D12_RECT scissor{0,0,LONG(frame.width),LONG(frame.height)};
    commands->RSSetViewports(1,&viewport);commands->RSSetScissorRects(1,&scissor);commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto srv=frame.srv->GetGPUDescriptorHandleForHeapStart();auto rtv=frame.rtv->GetCPUDescriptorHandleForHeapStart();
    ID3D12Resource* outputs[]{frame.motion.Get(),frame.history.Get(),frame.image.Get()};
    for(unsigned pass=0;pass<3;++pass)
    {
        commands->SetPipelineState(frame.pipelines[pass].Get());commands->SetGraphicsRootDescriptorTable(0,srv);commands->OMSetRenderTargets(1,&rtv,FALSE,nullptr);commands->DrawInstanced(3,1,0,0);
        spatial_transition(commands,outputs[pass],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        srv.ptr+=3*device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);rtv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    frame.recorded=true;
}
// A guest colour target may be rewritten by the continuation. Own an immutable
// input copy and copy back the completed RGB/alpha result before that continuation.
struct taa_scene_pass
{
    Microsoft::WRL::ComPtr<ID3D12Resource> scene,input;
    std::shared_ptr<taa_frame> frame;
    D3D12_RESOURCE_STATES scene_state=D3D12_RESOURCE_STATE_GENERIC_READ;
    std::uint64_t allocation_bytes=0;
    bool recorded=false;
};
inline std::shared_ptr<taa_scene_pass> create_taa_scene_pass(ID3D12Device* device,ID3D12Resource* scene,
    D3D12_RESOURCE_STATES scene_state,ID3D12Resource* depth,ID3D12Resource* velocity,
    ID3D12Resource* previous,const camera_motion& camera,const scene_camera& lens,
    const taa_settings& settings,taa_pipeline_cache& cache,const taa_jitter& jitter={})
{
    if(!device||!scene)throw std::invalid_argument("Missing TAA scene");
    Microsoft::WRL::ComPtr<ID3D12Device> owner;spatial_check(scene->GetDevice(IID_PPV_ARGS(&owner)));
    if(owner.Get()!=device)throw std::invalid_argument("Foreign TAA scene device");
    auto pass=std::make_shared<taa_scene_pass>();pass->scene=scene;pass->scene_state=scene_state;
    auto desc=scene->GetDesc();desc.Flags=D3D12_RESOURCE_FLAG_NONE;desc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
    const auto bytes=device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
    constexpr UINT64 budget=256ull*1024*1024;
    if(bytes>budget)throw std::invalid_argument("TAA scene copy exceeds budget");
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&pass->input)));
    pass->frame=create_taa_frame(device,pass->input.Get(),depth,velocity,previous,camera,lens,settings,cache,jitter);
    if(pass->frame->allocation_bytes>budget-bytes)throw std::invalid_argument("TAA scene pass exceeds budget");
    pass->allocation_bytes=bytes+pass->frame->allocation_bytes;return pass;
}
inline void record_taa_scene_pass(ID3D12Device* device,ID3D12GraphicsCommandList* commands,taa_scene_pass& pass)
{
    if(!commands||!pass.frame||pass.recorded||pass.frame->recorded||pass.frame->device.Get()!=device)
        throw std::invalid_argument("Invalid/repeated TAA scene recording");
    spatial_transition(commands,pass.scene.Get(),pass.scene_state,D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyResource(pass.input.Get(),pass.scene.Get());
    spatial_transition(commands,pass.input.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    record_taa_frame(device,commands,*pass.frame);
    spatial_transition(commands,pass.scene.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
    spatial_transition(commands,pass.frame->image.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands->CopyResource(pass.scene.Get(),pass.frame->image.Get());
    spatial_transition(commands,pass.scene.Get(),D3D12_RESOURCE_STATE_COPY_DEST,pass.scene_state);
    spatial_transition(commands,pass.frame->image.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    pass.recorded=true;
}

}
