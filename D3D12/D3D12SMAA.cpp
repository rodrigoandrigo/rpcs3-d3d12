#include "D3D12SMAA.h"
#include "D3D12PostProcess.h"
#include "postprocess/rsx_smaa.h"
#include "postprocess/rsx_smaa_src.h"
namespace smaa_data {
#include "postprocess/AreaTex.h"
#include "postprocess/SearchTex.h"
}
namespace d3d12
{
std::shared_ptr<smaa_output> run_smaa(ID3D12Device* device,ID3D12GraphicsCommandList* commands,
    ID3D12Resource* source,D3D12_RESOURCE_STATES source_state,smaa_pipelines& cache)
{
    using Microsoft::WRL::ComPtr;
    if(!device||!commands||!source)throw std::invalid_argument("Missing SMAA input");
    const auto input=source->GetDesc();
    if(input.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||input.Format!=DXGI_FORMAT_R8G8B8A8_UNORM||input.SampleDesc.Count!=1||input.DepthOrArraySize!=1||input.MipLevels!=1)
        throw std::invalid_argument("SMAA requires a canonical RGBA8 frame");
    if(cache.device&&cache.device.Get()!=device)throw std::invalid_argument("SMAA cache device mismatch");cache.device=device;
    auto texture=[&](UINT width,UINT height,DXGI_FORMAT format,D3D12_RESOURCE_FLAGS flags,D3D12_RESOURCE_STATES state){
        auto desc=input;desc.Width=width;desc.Height=height;desc.Format=format;desc.Flags=flags;
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;ComPtr<ID3D12Resource> image;
        spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,state,nullptr,IID_PPV_ARGS(&image)));return image;
    };
    if(!cache.root)
    {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,0,0,0};D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;params[0].DescriptorTable={1,&range};
        params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;params[1].Constants={0,0,4};
        D3D12_STATIC_SAMPLER_DESC samplers[2]{};
        for(unsigned i=0;i<2;i++){
            samplers[i].Filter=i?D3D12_FILTER_MIN_MAG_MIP_POINT:D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            samplers[i].AddressU=samplers[i].AddressV=samplers[i].AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samplers[i].ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;samplers[i].MaxLOD=D3D12_FLOAT32_MAX;samplers[i].ShaderRegister=i;
        }
        D3D12_ROOT_SIGNATURE_DESC desc{};desc.NumParameters=2;desc.pParameters=params;desc.NumStaticSamplers=2;desc.pStaticSamplers=samplers;
        ComPtr<ID3DBlob> serialized,error;spatial_check(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,&error));
        spatial_check(device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),IID_PPV_ARGS(&cache.root)));
    }
    const DXGI_FORMAT formats[]={DXGI_FORMAT_R8G8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM};
    const char* vertex_entries[]={"smaa_edge_vs","smaa_weight_vs","smaa_blend_vs"};
    const char* pixel_entries[]={"smaa_edge_ps","smaa_weight_ps","smaa_blend_ps"};
    const std::string hlsl=std::string(rsx_smaa_head)+rsx_smaa_src+rsx_smaa_tail;
    for(unsigned i=0;i<3;i++)if(!cache.pipelines[i])
    {
        auto compile=[&](const char* entry,const char* profile){ComPtr<ID3DBlob> code,error;
            HRESULT hr=D3DCompile(hlsl.data(),hlsl.size(),"SMAA.hlsl",nullptr,nullptr,entry,profile,0,0,&code,&error);
            if(FAILED(hr))throw std::runtime_error(error?static_cast<const char*>(error->GetBufferPointer()):"SMAA compile failed");return code;};
        auto vs=compile(vertex_entries[i],"vs_5_0"),ps=compile(pixel_entries[i],"ps_5_0");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};desc.pRootSignature=cache.root.Get();desc.VS={vs->GetBufferPointer(),vs->GetBufferSize()};desc.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        desc.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;desc.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;desc.RasterizerState.DepthClipEnable=TRUE;
        auto& blend=desc.BlendState.RenderTarget[0];blend.SrcBlend=blend.SrcBlendAlpha=D3D12_BLEND_ONE;blend.DestBlend=blend.DestBlendAlpha=D3D12_BLEND_ZERO;
        blend.BlendOp=blend.BlendOpAlpha=D3D12_BLEND_OP_ADD;blend.RenderTargetWriteMask=i==2?7:15;
        desc.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;desc.NumRenderTargets=1;desc.RTVFormats[0]=formats[i];desc.SampleDesc.Count=1;desc.SampleMask=UINT_MAX;
        spatial_check(device->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&cache.pipelines[i])));
    }
    if(!cache.tables)
    {
        auto tables=std::make_shared<smaa_tables>();
        auto upload=[&](const unsigned char* data,UINT width,UINT height,UINT pitch,DXGI_FORMAT format,ComPtr<ID3D12Resource>& image,ComPtr<ID3D12Resource>& staging){
            image=texture(width,height,format,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COPY_DEST);
            auto desc=image->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};UINT64 bytes;device->GetCopyableFootprints(&desc,0,1,0,&fp,nullptr,nullptr,&bytes);
            D3D12_RESOURCE_DESC bd{};bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;bd.Width=bytes;bd.Height=1;bd.DepthOrArraySize=bd.MipLevels=1;bd.SampleDesc.Count=1;bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_UPLOAD;spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(staging.GetAddressOf())));
            void* mapped=nullptr;D3D12_RANGE no_read{0,0};spatial_check(staging->Map(0,&no_read,&mapped));
            for(UINT y=0;y<height;y++)std::memcpy(static_cast<char*>(mapped)+y*fp.Footprint.RowPitch,data+y*pitch,pitch);staging->Unmap(0,nullptr);
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=staging.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;from.PlacedFootprint=fp;to.pResource=image.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            commands->CopyTextureRegion(&to,0,0,0,&from,nullptr);spatial_transition(commands,image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        };
        upload(smaa_data::areaTexBytes,AREATEX_WIDTH,AREATEX_HEIGHT,AREATEX_PITCH,DXGI_FORMAT_R8G8_UNORM,tables->area,tables->area_upload);
        upload(smaa_data::searchTexBytes,SEARCHTEX_WIDTH,SEARCHTEX_HEIGHT,SEARCHTEX_PITCH,DXGI_FORMAT_R8_UNORM,tables->search,tables->search_upload);
        cache.tables=std::move(tables);
    }
    auto output=std::make_shared<smaa_output>();output->source=source;output->root=cache.root;output->pipelines=cache.pipelines;output->tables=cache.tables;
    const UINT width=UINT(input.Width),height=input.Height;
    output->edges=texture(width,height,formats[0],D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
    output->weights=texture(width,height,formats[1],D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_RENDER_TARGET);
    output->image=texture(width,height,formats[2],D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_DEST);
    spatial_transition(commands,source,source_state,D3D12_RESOURCE_STATE_COPY_SOURCE);commands->CopyResource(output->image.Get(),source);
    spatial_transition(commands,source,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    spatial_transition(commands,output->image.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,9,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&output->srv)));
    hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;hd.NumDescriptors=3;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;spatial_check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&output->rtv)));
    ID3D12Resource* images[]={output->edges.Get(),output->weights.Get(),output->image.Get()};
    ID3D12Resource* inputs[3][3]={{source,source,source},{output->edges.Get(),cache.tables->area.Get(),cache.tables->search.Get()},{source,output->weights.Get(),source}};
    const UINT srv_step=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),rtv_step=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    auto* srv_heap=output->srv.Get();commands->SetDescriptorHeaps(1,&srv_heap);commands->SetGraphicsRootSignature(output->root.Get());
    const float metrics[]={1.f/width,1.f/height,float(width),float(height)};commands->SetGraphicsRoot32BitConstants(1,4,metrics,0);
    D3D12_VIEWPORT vp{0,0,float(width),float(height),0,1};D3D12_RECT rect{0,0,LONG(width),LONG(height)};commands->RSSetViewports(1,&vp);commands->RSSetScissorRects(1,&rect);commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for(unsigned i=0;i<3;i++)
    {
        for(unsigned slot=0;slot<3;slot++){
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=inputs[i][slot]->GetDesc().Format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;srv.Texture2D.MipLevels=1;srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            auto cpu=output->srv->GetCPUDescriptorHandleForHeapStart();cpu.ptr+=(i*3+slot)*srv_step;device->CreateShaderResourceView(inputs[i][slot],&srv,cpu);
        }
        auto rtv=output->rtv->GetCPUDescriptorHandleForHeapStart();rtv.ptr+=i*rtv_step;device->CreateRenderTargetView(images[i],nullptr,rtv);
        if(i<2){const float clear[4]={};commands->ClearRenderTargetView(rtv,clear,0,nullptr);}
        auto gpu=output->srv->GetGPUDescriptorHandleForHeapStart();gpu.ptr+=i*3ull*srv_step;commands->SetGraphicsRootDescriptorTable(0,gpu);
        commands->SetPipelineState(output->pipelines[i].Get());commands->OMSetRenderTargets(1,&rtv,TRUE,nullptr);commands->DrawInstanced(3,1,0,0);
        spatial_transition(commands,images[i],D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    spatial_transition(commands,source,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,source_state);return output;
}
}
