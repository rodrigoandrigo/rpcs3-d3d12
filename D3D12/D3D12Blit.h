#pragma once
#include "D3D12PostProcess.h"
#include <map>
#include <optional>

namespace d3d12
{
struct blit_pipelines
{
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    std::map<DXGI_FORMAT,Microsoft::WRL::ComPtr<ID3D12PipelineState>> pipelines;
};
struct blit_work
{
    Microsoft::WRL::ComPtr<ID3D12Resource> source,destination,snapshot;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srv,rtv;
};
struct blit_rect { float x,y,width,height; };
inline std::optional<D3D12_BOX> direct_blit_source_box(const D3D12_RESOURCE_DESC& sd,
    const D3D12_RESOURCE_DESC& dd, blit_rect src, blit_rect dst, D3D12_RECT clip)
{
    if (sd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1 ||
        src.width <= 0 || src.height <= 0 || dst.width <= 0 || dst.height <= 0)
        return std::nullopt;
    const bool exact=sd.Format==dd.Format && src.width==dst.width && src.height==dst.height &&
        std::floor(src.x)==src.x && std::floor(src.y)==src.y && std::floor(dst.x)==dst.x && std::floor(dst.y)==dst.y &&
        std::floor(src.width)==src.width && std::floor(src.height)==src.height && std::floor(dst.width)==dst.width && std::floor(dst.height)==dst.height &&
        src.x>=0 && src.y>=0 && dst.x>=0 && dst.y>=0 &&
        src.x+src.width<=sd.Width && src.y+src.height<=sd.Height &&
        dst.x+dst.width<=dd.Width && dst.y+dst.height<=dd.Height &&
        clip.left>=dst.x && clip.top>=dst.y && clip.right<=dst.x+dst.width && clip.bottom<=dst.y+dst.height &&
        clip.left<clip.right && clip.top<clip.bottom;
    if (!exact)
        return std::nullopt;
    // Translate the destination scissor into source texels. This is
    // the actual copy box, with no filter samples outside its edges.
    const UINT left = UINT(src.x) + (UINT(clip.left) - UINT(dst.x));
    const UINT top = UINT(src.y) + (UINT(clip.top) - UINT(dst.y));
    return D3D12_BOX{left, top, 0, left + UINT(clip.right - clip.left),
        top + UINT(clip.bottom - clip.top), 1};
}

inline std::shared_ptr<blit_work> gpu_blit(ID3D12Device* device,ID3D12GraphicsCommandList* commands,
    ID3D12Resource* source,ID3D12Resource* destination,D3D12_RESOURCE_STATES source_state,
    D3D12_RESOURCE_STATES destination_state,blit_rect src,blit_rect dst,D3D12_RECT clip,bool linear,blit_pipelines& cache)
{
    auto work=std::make_shared<blit_work>();work->source=source;work->destination=destination;
    const auto sd=source->GetDesc(),dd=destination->GetDesc();
    if(sd.SampleDesc.Count!=1 || dd.SampleDesc.Count!=1 || src.width<=0 || src.height<=0 || dst.width<=0 || dst.height<=0)
        throw std::invalid_argument("Invalid GPU blit geometry/sample count");
    if (const auto source_box = direct_blit_source_box(sd, dd, src, dst, clip))
    {
        D3D12_TEXTURE_COPY_LOCATION from{},to{};
        from.pResource=source;
        to.pResource=destination;
        from.Type=to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const auto& box = *source_box;
        const UINT width = box.right - box.left, height = box.bottom - box.top;
        if (source == destination)
        {
            // A GPU copy cannot use the same subresource as both inputs.
            // Snapshot only the requested source box before updating it.
            auto snap = sd;
            snap.Width = width;
            snap.Height = height;
            snap.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            spatial_check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &snap,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&work->snapshot)));
            auto scratch = to;
            scratch.pResource = work->snapshot.Get();
            spatial_transition(commands, source, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands->CopyTextureRegion(&scratch, 0, 0, 0, &from, &box);
            spatial_transition(commands, source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            spatial_transition(commands, scratch.pResource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands->CopyTextureRegion(&to, UINT(clip.left), UINT(clip.top), 0, &scratch, nullptr);
            spatial_transition(commands, destination, D3D12_RESOURCE_STATE_COPY_DEST, destination_state);
        }
        else
        {
            spatial_transition(commands, source, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            spatial_transition(commands, destination, destination_state, D3D12_RESOURCE_STATE_COPY_DEST);
            commands->CopyTextureRegion(&to, UINT(clip.left), UINT(clip.top), 0, &from, &box);
            spatial_transition(commands, source, D3D12_RESOURCE_STATE_COPY_SOURCE, source_state);
            spatial_transition(commands, destination, D3D12_RESOURCE_STATE_COPY_DEST, destination_state);
        }
        ++runtime::blit_gpu_copies;return work;
    }
    if(!cache.root)
    {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0};
        D3D12_ROOT_PARAMETER params[2]{};params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;params[0].DescriptorTable={1,&range};
        params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[1].Constants={0,0,16};
        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        for(unsigned i=0;i<2;++i){auto& s=samplers[i];s.Filter=i?D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT:D3D12_FILTER_MIN_MAG_MIP_POINT;s.AddressU=s.AddressV=s.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;s.MaxLOD=D3D12_FLOAT32_MAX;s.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;s.ShaderRegister=i;}
        D3D12_ROOT_SIGNATURE_DESC desc{};desc.NumParameters=2;desc.pParameters=params;desc.NumStaticSamplers=2;desc.pStaticSamplers=samplers;
        Microsoft::WRL::ComPtr<ID3DBlob> blob,error;spatial_check(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&error));
        spatial_check(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&cache.root)));
    }
    auto& pipeline=cache.pipelines[dd.Format];
    if(!pipeline)
    {
        const char* ps=R"(Texture2D<float4> image:register(t0);SamplerState nearest:register(s0);SamplerState filtered:register(s1);
cbuffer Params:register(b0){float4 sourceRect;float4 destinationRect;float4 sizeFilter;float4 unused;}
float4 main(float4 p:SV_POSITION):SV_TARGET{
 float2 texel=sourceRect.xy+(p.xy-destinationRect.xy)*sourceRect.zw/destinationRect.zw;
 texel=clamp(texel,sourceRect.xy+0.5,sourceRect.xy+sourceRect.zw-0.5);
 float2 uv=texel/sizeFilter.xy;
 return sizeFilter.z!=0?image.SampleLevel(filtered,uv,0):image.SampleLevel(nearest,uv,0);})";
        Microsoft::WRL::ComPtr<ID3DBlob> vs,pixel,error;
        spatial_check(D3DCompile(rsx_fxaa_vs,std::strlen(rsx_fxaa_vs),nullptr,nullptr,nullptr,"main","vs_5_0",0,0,&vs,&error));
        spatial_check(D3DCompile(ps,std::strlen(ps),nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&pixel,&error));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};p.pRootSignature=cache.root.Get();p.VS={vs->GetBufferPointer(),vs->GetBufferSize()};p.PS={pixel->GetBufferPointer(),pixel->GetBufferSize()};
        p.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;p.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;p.RasterizerState.DepthClipEnable=TRUE;
        p.DepthStencilState.DepthFunc=D3D12_COMPARISON_FUNC_ALWAYS;
        p.DepthStencilState.FrontFace=p.DepthStencilState.BackFace={D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};
        auto& b=p.BlendState.RenderTarget[0];b.SrcBlend=b.SrcBlendAlpha=D3D12_BLEND_ONE;b.DestBlend=b.DestBlendAlpha=D3D12_BLEND_ZERO;b.BlendOp=b.BlendOpAlpha=D3D12_BLEND_OP_ADD;b.RenderTargetWriteMask=15;
        p.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;p.NumRenderTargets=1;p.RTVFormats[0]=dd.Format;p.SampleDesc.Count=1;p.SampleMask=UINT_MAX;
        spatial_check(device->CreateGraphicsPipelineState(&p,IID_PPV_ARGS(&pipeline)));
    }
    if(source==destination)
    {
        auto snap=sd;snap.Flags=D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        spatial_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&snap,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&work->snapshot)));
        spatial_transition(commands,source,source_state,D3D12_RESOURCE_STATE_COPY_SOURCE);commands->CopyResource(work->snapshot.Get(),source);
        spatial_transition(commands,source,D3D12_RESOURCE_STATE_COPY_SOURCE,destination_state);
        source=work->snapshot.Get();source_state=D3D12_RESOURCE_STATE_COPY_DEST;
    }
    D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    spatial_check(device->CreateDescriptorHeap(&h,IID_PPV_ARGS(&work->srv)));h.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;h.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    spatial_check(device->CreateDescriptorHeap(&h,IID_PPV_ARGS(&work->rtv)));
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};view.Format=sd.Format;view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;view.Texture2D.MipLevels=1;view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    device->CreateShaderResourceView(source,&view,work->srv->GetCPUDescriptorHandleForHeapStart());
    const auto target=work->rtv->GetCPUDescriptorHandleForHeapStart();device->CreateRenderTargetView(destination,nullptr,target);
    spatial_transition(commands,source,source_state,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    spatial_transition(commands,destination,destination_state,D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto* descriptors=work->srv.Get();commands->SetDescriptorHeaps(1,&descriptors);commands->SetGraphicsRootSignature(cache.root.Get());commands->SetPipelineState(pipeline.Get());
    commands->SetGraphicsRootDescriptorTable(0,work->srv->GetGPUDescriptorHandleForHeapStart());
    const float constants[]{src.x,src.y,src.width,src.height,dst.x,dst.y,dst.width,dst.height,float(sd.Width),float(sd.Height),linear?1.f:0.f,0,0,0,0,0};
    commands->SetGraphicsRoot32BitConstants(1,16,constants,0);
    const D3D12_VIEWPORT vp{dst.x,dst.y,dst.width,dst.height,0,1};commands->RSSetViewports(1,&vp);commands->RSSetScissorRects(1,&clip);commands->OMSetRenderTargets(1,&target,FALSE,nullptr);
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);commands->DrawInstanced(3,1,0,0);
    spatial_transition(commands,source,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,source_state);
    spatial_transition(commands,destination,D3D12_RESOURCE_STATE_RENDER_TARGET,destination_state);
    ++runtime::blit_gpu_scaled;return work;
}
}
