#pragma once
#include "D3D12PostProcess.h"
#include "D3D12MotionCamera.h"
#include "postprocess/rsx_mblur.h"
namespace d3d12::temporal
{
struct motion_blur_settings
{
    float strength=1,shutter=1,max_percent=4;unsigned frame=0;
    bool allow_camera_fallback=false;
    void validate()const
    {
        if(!std::isfinite(strength)||strength<0||strength>64||!std::isfinite(shutter)||shutter<0||shutter>16||
            !std::isfinite(max_percent)||max_percent<.5f||max_percent>25)throw std::invalid_argument("Invalid motion blur settings");
    }
};
struct motion_blur_cache
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,5> pipelines; // row/tile/neighbour/gather8/gather16
};
struct motion_blur_frame
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12Resource> source,depth,velocity,input,image,row,tile,neighbour;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::array<Microsoft::WRL::ComPtr<ID3D12PipelineState>,4> pipelines;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
    std::array<float,32> constants{};
    UINT width=0,height=0,tile_width=0,tile_height=0,k=0;
    std::uint64_t allocation_bytes=0;bool recorded=false,external_target=false;
    D3D12_RESOURCE_STATES image_state=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
};
inline std::shared_ptr<motion_blur_frame> create_motion_blur(ID3D12Device* device,ID3D12Resource* source,
    ID3D12Resource* depth,ID3D12Resource* velocity,const camera_motion& camera,const motion_blur_settings& settings,motion_blur_cache& cache,
    ID3D12Resource* target=nullptr,D3D12_RESOURCE_STATES target_state=D3D12_RESOURCE_STATE_RENDER_TARGET)
{
    settings.validate();if(!device||!source||!velocity)throw std::invalid_argument("Missing motion blur inputs");
    const auto desc=source->GetDesc();
    for(auto* input:{source,velocity,depth,target})if(input)
    {
        const auto d=input->GetDesc();Microsoft::WRL::ComPtr<ID3D12Device> owner;spatial_check(input->GetDevice(IID_PPV_ARGS(&owner)));
        if(owner.Get()!=device||d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||!d.Width||!d.Height||d.Width>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||
            d.Height>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION||d.Width!=desc.Width||d.Height!=desc.Height||d.DepthOrArraySize!=1||d.MipLevels!=1||d.SampleDesc.Count!=1)
            throw std::invalid_argument("Invalid motion blur shape/device");
    }
    if((desc.Format!=DXGI_FORMAT_R8G8B8A8_UNORM&&desc.Format!=DXGI_FORMAT_R16G16B16A16_FLOAT)||
        velocity->GetDesc().Format!=DXGI_FORMAT_R16G16_FLOAT||(depth&&depth->GetDesc().Format!=DXGI_FORMAT_R32_FLOAT))
        throw std::invalid_argument("Unsupported motion blur formats");
    // A named guest pass reads a distinct scene copy and writes RGB to its
    // existing target. Never initialize that target from the source: its alpha
    // belongs to the guest and may differ from the source alpha.
    if(target&&(target==source||target==depth||target==velocity||target->GetDesc().Format!=desc.Format||
        !(target->GetDesc().Flags&D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)||
        (target_state!=D3D12_RESOURCE_STATE_RENDER_TARGET&&target_state!=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE&&target_state!=D3D12_RESOURCE_STATE_GENERIC_READ)))
        throw std::invalid_argument("Invalid motion blur destination/alias/state");
    if(cache.device.Get()!=device||!cache.root)
    {
        motion_blur_cache fresh;fresh.device=device;D3D12_DESCRIPTOR_RANGE range{};range.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;range.NumDescriptors=4;
        D3D12_ROOT_PARAMETER p[2]{};p[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;p[0].DescriptorTable={1,&range};p[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        p[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;p[1].Constants={0,0,32};p[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler{};sampler.Filter=D3D12_FILTER_MIN_MAG_MIP_POINT;sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;sampler.MaxLOD=D3D12_FLOAT32_MAX;sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;sampler.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd{};rd.NumParameters=2;rd.pParameters=p;rd.NumStaticSamplers=1;rd.pStaticSamplers=&sampler;Microsoft::WRL::ComPtr<ID3DBlob> root,error;
        spatial_check(D3D12SerializeRootSignature(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&root,&error));spatial_check(device->CreateRootSignature(0,root->GetBufferPointer(),root->GetBufferSize(),IID_PPV_ARGS(&fresh.root)));
        Microsoft::WRL::ComPtr<ID3DBlob> vs;spatial_check(D3DCompile(rsx_mblur_src,sizeof(rsx_mblur_src)-1,nullptr,nullptr,nullptr,"vs_main","vs_5_0",0,0,&vs,&error));
        const char* entries[]{"ps_row","ps_tile","ps_nbr","ps_gather","ps_gather"};
        for(unsigned i=0;i<5;++i)
        {
            Microsoft::WRL::ComPtr<ID3DBlob> ps;spatial_check(D3DCompile(rsx_mblur_src,sizeof(rsx_mblur_src)-1,nullptr,nullptr,nullptr,entries[i],"ps_5_0",0,0,&ps,&error));
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};pd.pRootSignature=fresh.root.Get();pd.VS={vs->GetBufferPointer(),vs->GetBufferSize()};pd.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
            pd.SampleMask=~0u;pd.SampleDesc.Count=1;pd.NumRenderTargets=1;pd.RTVFormats[0]=i<3?DXGI_FORMAT_R16G16_FLOAT:i==3?DXGI_FORMAT_R8G8B8A8_UNORM:DXGI_FORMAT_R16G16B16A16_FLOAT;
            pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;pd.RasterizerState.DepthClipEnable=TRUE;
            auto& blend=pd.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=i<3?15:7;
            spatial_check(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&fresh.pipelines[i])));
        }
        cache=std::move(fresh);
    }
    auto frame=std::make_shared<motion_blur_frame>();frame->device=device;frame->source=source;frame->depth=depth;frame->velocity=velocity;frame->root=cache.root;
    frame->width=static_cast<UINT>(desc.Width);frame->height=desc.Height;frame->k=(std::max)(4u,(std::min)(128u,static_cast<UINT>(frame->height*settings.max_percent*.01f+.5f)));
    frame->tile_width=(frame->width+frame->k-1)/frame->k;frame->tile_height=(frame->height+frame->k-1)/frame->k;
    frame->pipelines={cache.pipelines[0],cache.pipelines[1],cache.pipelines[2],cache.pipelines[desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM?3:4]};
    auto& k=frame->constants;std::copy(camera.previous_clip_from_current.begin(),camera.previous_clip_from_current.end(),k.begin());
    bool far_valid=settings.allow_camera_fallback&&camera.reproject&&!camera.cut;for(float x:camera.previous_clip_from_current)far_valid=far_valid&&std::isfinite(x);
    k[16]=float(frame->width);k[17]=float(frame->height);k[18]=float(frame->k);k[19]=camera.cut?0:settings.strength*(7.f/8.f)*settings.shutter*.5f;
    k[20]=far_valid?1.f:0.f;k[21]=float(frame->tile_width);k[22]=float(frame->tile_height);k[23]=float(settings.frame&255u);k[24]=depth?1.f:0.f;
    auto allocate=[&](Microsoft::WRL::ComPtr<ID3D12Resource>& out,UINT width,UINT height,DXGI_FORMAT format,D3D12_RESOURCE_FLAGS flags,D3D12_RESOURCE_STATES state)
    {
        auto d=desc;d.Width=width;d.Height=height;d.Format=format;d.Flags=flags;d.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
        constexpr UINT64 budget=256ull*1024*1024;const auto bytes=device->GetResourceAllocationInfo(0,1,&d).SizeInBytes;
        if(frame->allocation_bytes>budget||bytes>budget-frame->allocation_bytes)throw std::invalid_argument("Motion blur exceeds texture budget");frame->allocation_bytes+=bytes;
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,state,nullptr,IID_PPV_ARGS(&out)));
    };
    allocate(frame->input,frame->width,frame->height,desc.Format,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST);
    if(target){frame->image=target;frame->external_target=true;frame->image_state=target_state;}
    else allocate(frame->image,frame->width,frame->height,desc.Format,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_DEST);
    allocate(frame->row,frame->tile_width,frame->height,DXGI_FORMAT_R16G16_FLOAT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
    allocate(frame->tile,frame->tile_width,frame->tile_height,DXGI_FORMAT_R16G16_FLOAT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
    allocate(frame->neighbour,frame->tile_width,frame->tile_height,DXGI_FORMAT_R16G16_FLOAT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_DESCRIPTOR_HEAP_DESC hd{};hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=4;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->rtv)));
    auto rtv=frame->rtv->GetCPUDescriptorHandleForHeapStart();for(auto* image:{frame->row.Get(),frame->tile.Get(),frame->neighbour.Get(),frame->image.Get()}){device->CreateRenderTargetView(image,nullptr,rtv);rtv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);}
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;hd.NumDescriptors=16;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&frame->srv)));
    auto srv=frame->srv->GetCPUDescriptorHandleForHeapStart();ID3D12Resource* views[]{velocity,velocity,velocity,velocity,frame->row.Get(),frame->row.Get(),frame->row.Get(),frame->row.Get(),frame->tile.Get(),frame->tile.Get(),frame->tile.Get(),frame->tile.Get(),frame->input.Get(),depth?depth:frame->input.Get(),velocity,frame->neighbour.Get()};
    for(auto* image:views){device->CreateShaderResourceView(image,nullptr,srv);srv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);}
    return frame;
}
inline void record_motion_blur(ID3D12Device* device,ID3D12GraphicsCommandList* commands,motion_blur_frame& frame)
{
    if(!commands||frame.device.Get()!=device||frame.recorded)throw std::invalid_argument("Invalid/repeated motion blur recording");
    spatial_transition(commands,frame.source.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);commands->CopyResource(frame.input.Get(),frame.source.Get());
    if(!frame.external_target)commands->CopyResource(frame.image.Get(),frame.source.Get());
    spatial_transition(commands,frame.source.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);spatial_transition(commands,frame.input.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);spatial_transition(commands,frame.image.Get(),frame.external_target?frame.image_state:D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12DescriptorHeap* heaps[]{frame.srv.Get()};commands->SetDescriptorHeaps(1,heaps);commands->SetGraphicsRootSignature(frame.root.Get());commands->SetGraphicsRoot32BitConstants(1,32,frame.constants.data(),0);commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto srv=frame.srv->GetGPUDescriptorHandleForHeapStart();auto rtv=frame.rtv->GetCPUDescriptorHandleForHeapStart();ID3D12Resource* outputs[]{frame.row.Get(),frame.tile.Get(),frame.neighbour.Get(),frame.image.Get()};
    for(unsigned pass=0;pass<4;++pass)
    {
        const UINT width=pass==3?frame.width:frame.tile_width,height=pass==0?frame.height:pass==3?frame.height:frame.tile_height;
        D3D12_VIEWPORT viewport{0,0,float(width),float(height),0,1};D3D12_RECT scissor{0,0,LONG(width),LONG(height)};commands->RSSetViewports(1,&viewport);commands->RSSetScissorRects(1,&scissor);commands->SetPipelineState(frame.pipelines[pass].Get());commands->SetGraphicsRootDescriptorTable(0,srv);commands->OMSetRenderTargets(1,&rtv,FALSE,nullptr);commands->DrawInstanced(3,1,0,0);spatial_transition(commands,outputs[pass],D3D12_RESOURCE_STATE_RENDER_TARGET,pass==3?frame.image_state:D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        srv.ptr+=4*device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);rtv.ptr+=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    frame.recorded=true;
}
}
