#pragma once
#include "D3D12ResourceStates.h"
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <memory>
#include <cstring>
#include <stdexcept>
#include <string>
#include <cstdint>

namespace d3d12
{
// Adapted from ps3recomp rsx_texture_alias.h/rsx_d3d12_depth_alias.h (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
enum class format_alias { rgba8_to_xy16f, depth24_to_rgba8 };
struct alias_pipelines
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> xy16, depth24;
};
struct aliased_image
{
    Microsoft::WRL::ComPtr<ID3D12Resource> source, planes, image;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> descriptors;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
};
inline void alias_check(HRESULT hr)
{
    if (FAILED(hr)) throw std::runtime_error("D3D12 format alias HRESULT " + std::to_string(static_cast<unsigned long>(hr)));
}
inline void alias_transition(ID3D12GraphicsCommandList* commands, ID3D12Resource* image,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    if (before == after) return;
    D3D12_RESOURCE_BARRIER barrier{};barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {image, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    d3d12::barriers::record(commands,1, &barrier);
}
// Converts texels before sampling: filtering the packed bytes first is wrong.
// D24 uses raw depth+stencil plane copies, without float depth requantization.
// The caller restores graphics PSO/root tables after these compute commands.
inline std::shared_ptr<aliased_image> make_format_alias(ID3D12Device* device,
    ID3D12GraphicsCommandList* commands, ID3D12Resource* source,
    D3D12_RESOURCE_STATES source_state, format_alias mode, alias_pipelines& cache)
{
    using Microsoft::WRL::ComPtr;
    if (!device || !commands || !source) throw std::invalid_argument("Missing format alias input");
    const auto src = source->GetDesc();
    const bool depth = mode == format_alias::depth24_to_rgba8;
    const bool float_depth = src.Format == DXGI_FORMAT_R32G8X24_TYPELESS || src.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    const bool rgba = src.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
    const bool bgra = src.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    if (src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || src.SampleDesc.Count != 1 ||
        src.DepthOrArraySize != 1 || src.MipLevels != 1 || !src.Width || !src.Height || src.Width > UINT32_MAX ||
        (depth ? !float_depth && src.Format != DXGI_FORMAT_R24G8_TYPELESS && src.Format != DXGI_FORMAT_D24_UNORM_S8_UINT : !rgba && !bgra))
        throw std::invalid_argument("Unsupported format alias source/layout");
    if (cache.device && cache.device.Get() != device) throw std::invalid_argument("Format alias cache device mismatch");
    cache.device = device;
    if (!cache.root)
    {
        D3D12_DESCRIPTOR_RANGE range[2]{};
        range[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0};
        range[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,1};
        D3D12_ROOT_PARAMETER parameter[2]{};
        parameter[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter[0].DescriptorTable = {2,range};
        parameter[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameter[1].Constants = {0,0,4};
        D3D12_ROOT_SIGNATURE_DESC desc{};desc.NumParameters = 2;desc.pParameters = parameter;
        ComPtr<ID3DBlob> serialized, errors;
        alias_check(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&serialized,&errors));
        alias_check(device->CreateRootSignature(0,serialized->GetBufferPointer(),serialized->GetBufferSize(),IID_PPV_ARGS(cache.root.GetAddressOf())));
    }
    auto& pipeline = depth ? cache.depth24 : cache.xy16;
    if (!pipeline)
    {
        const char* hlsl = depth ?
            "ByteAddressBuffer source:register(t0);RWTexture2D<float4> target:register(u0);"
            "cbuffer Layout:register(b0){uint depth_pitch;uint stencil_offset;uint stencil_pitch;uint float_depth;}"
            "[numthreads(8,8,1)]void main(uint3 p:SV_DispatchThreadID){"
            "uint w,h;target.GetDimensions(w,h);if(p.x>=w||p.y>=h)return;"
            "uint z=source.Load(p.y*depth_pitch+p.x*4);z=float_depth?((z>>7)&0xffffff):(z&0xffffff);"
            "uint a=stencil_offset+p.y*stencil_pitch+p.x;"
            "uint s=(source.Load(a&~3u)>>((a&3)*8))&255;"
            "target[p.xy]=float4((z>>8)&255,z&255,s,(z>>16)&255)/255.;}" :
            "Texture2D<float4> source:register(t0);RWTexture2D<float2> target:register(u0);"
            "cbuffer Layout:register(b0){uint abgr;uint unused1;uint unused2;}"
            "[numthreads(8,8,1)]void main(uint3 p:SV_DispatchThreadID){"
            "uint w,h;target.GetDimensions(w,h);if(p.x>=w||p.y>=h)return;"
            "uint4 b=(uint4)round(saturate(source.Load(int3(p.xy,0)))*255.);"
            "uint x=abgr?b.z:b.x;uint y=abgr?b.x:b.z;"
            "target[p.xy]=float2(f16tof32((b.w<<8)|x),f16tof32((b.y<<8)|y));}";
        ComPtr<ID3DBlob> code, errors;
        const HRESULT hr = D3DCompile(hlsl,std::strlen(hlsl),nullptr,nullptr,nullptr,"main","cs_5_0",0,0,&code,&errors);
        if (FAILED(hr)) throw std::runtime_error(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "Alias shader compilation failed");
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};desc.pRootSignature = cache.root.Get();
        desc.CS = {code->GetBufferPointer(),code->GetBufferSize()};
        alias_check(device->CreateComputePipelineState(&desc,IID_PPV_ARGS(pipeline.GetAddressOf())));
    }
    auto result = std::make_shared<aliased_image>();result->source = source;
    result->root = cache.root;result->pipeline = pipeline;
    D3D12_HEAP_PROPERTIES heap{};heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto output = src;output.Format = depth ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32G32_FLOAT;
    output.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{output.Format};
    alias_check(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof(support)));
    if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) throw std::runtime_error("Alias format cannot be written by compute");
    alias_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(result->image.GetAddressOf())));
    D3D12_DESCRIPTOR_HEAP_DESC descriptors{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,2,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    alias_check(device->CreateDescriptorHeap(&descriptors,IID_PPV_ARGS(result->descriptors.GetAddressOf())));
    auto cpu = result->descriptors->GetCPUDescriptorHandleForHeapStart();
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    UINT constants[4]{};
    if (depth)
    {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2]{};UINT64 bytes = 0;
        device->GetCopyableFootprints(&src,0,2,0,footprints,nullptr,nullptr,&bytes);
        bytes = (bytes + 3) & ~UINT64(3);
        if (!bytes || bytes > UINT32_MAX) throw std::length_error("Depth alias footprint exceeds raw-buffer range");
        D3D12_RESOURCE_DESC buffer{};buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width = bytes;
        buffer.Height = 1;buffer.DepthOrArraySize = buffer.MipLevels = 1;buffer.SampleDesc.Count = 1;buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        alias_check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(result->planes.GetAddressOf())));
        alias_transition(commands,source,source_state,D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (UINT plane = 0; plane < 2; ++plane)
        {
            D3D12_TEXTURE_COPY_LOCATION from{},to{};
            from.pResource = source;from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;from.SubresourceIndex = plane;
            to.pResource = result->planes.Get();to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint = footprints[plane];
            commands->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        }
        alias_transition(commands,source,D3D12_RESOURCE_STATE_COPY_SOURCE,source_state);
        alias_transition(commands,result->planes.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        srv.Format = DXGI_FORMAT_R32_TYPELESS;srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Buffer.NumElements = UINT(bytes/4);srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(result->planes.Get(),&srv,cpu);
        constants[0] = footprints[0].Footprint.RowPitch;constants[1] = UINT(footprints[1].Offset);constants[2] = footprints[1].Footprint.RowPitch;
        constants[3] = float_depth;
    }
    else
    {
        alias_transition(commands,source,source_state,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        srv.Format = src.Format;srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(source,&srv,cpu);constants[0] = rgba ? 1 : 0;
    }
    cpu.ptr += step;D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};uav.Format = output.Format;uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(result->image.Get(),nullptr,&uav,cpu);
    auto* descriptor_heap = result->descriptors.Get();commands->SetDescriptorHeaps(1,&descriptor_heap);
    commands->SetComputeRootSignature(result->root.Get());commands->SetPipelineState(result->pipeline.Get());
    commands->SetComputeRootDescriptorTable(0,result->descriptors->GetGPUDescriptorHandleForHeapStart());
    commands->SetComputeRoot32BitConstants(1,4,constants,0);
    commands->Dispatch((UINT(src.Width)+7)/8,(src.Height+7)/8,1);
    alias_transition(commands,result->image.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!depth) alias_transition(commands,source,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,source_state);
    return result;
}
}
