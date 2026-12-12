// Dispatch parameters/resource contract adapted from ps3recomp rsxc_ffx.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include "D3D12ResourceStates.h"
#include "D3D12FidelityFX.h"
#include "D3D12FidelityFXInputs.h"
#include "D3D12FidelityFXPadding.h"
namespace d3d12::temporal
{
struct fidelityfx_dispatch_settings
{
    float elapsed_ms=16.6667f,sharpness=.5f,meters_per_unit=1.f;
    void validate()const
    {
        if(!std::isfinite(elapsed_ms)||elapsed_ms<=0||!std::isfinite(sharpness)||sharpness<0||sharpness>1||
            !std::isfinite(meters_per_unit)||meters_per_unit<=0)
            throw std::invalid_argument("Invalid FSR timing/sharpness/world scale");
    }
};
struct fidelityfx_dispatch_frame
{
    std::shared_ptr<fidelityfx_context> context;
    std::shared_ptr<fidelityfx_inputs> inputs;
    std::shared_ptr<fidelityfx_padding_frame> padding;
    Microsoft::WRL::ComPtr<ID3D12Resource> output;
    scene_camera camera{};
    fidelityfx_dispatch_settings settings{};
    std::uint64_t allocation_bytes=0;
    bool recorded=false,attempted=false,output_consumed=false;
};
inline FfxApiResource fidelityfx_resource(ID3D12Resource* image,UINT format,UINT usage,UINT state)
{
    const auto d=image->GetDesc();FfxApiResource result{};result.resource=image;
    result.description.type=FFX_API_RESOURCE_TYPE_TEXTURE2D;result.description.format=format;
    result.description.width=static_cast<UINT>(d.Width);result.description.height=d.Height;
    result.description.depth=1;result.description.mipCount=1;result.description.flags=FFX_API_RESOURCE_FLAGS_NONE;
    result.description.usage=usage;result.state=state;return result;
}
inline std::shared_ptr<fidelityfx_dispatch_frame> create_fidelityfx_dispatch(ID3D12Device* device,
    std::shared_ptr<fidelityfx_context> context,std::shared_ptr<fidelityfx_inputs> inputs,
    const scene_camera& camera,const fidelityfx_dispatch_settings& settings={},fidelityfx_padding_cache* padding_cache=nullptr)
{
    settings.validate();if(!device||!context||!inputs||context->device()!=device||inputs->device.Get()!=device||!context->healthy())
        throw std::invalid_argument("Missing/incompatible FSR dispatch owners");
    const auto& size=context->size();
    if(size.width!=inputs->width||size.height!=inputs->height||size.hdr!=(inputs->scene->GetDesc().Format==DXGI_FORMAT_R16G16B16A16_FLOAT)||
        !std::isfinite(camera.fy)||camera.fy<=0||!std::isfinite(camera.znear)||camera.znear<=0||
        !std::isfinite(camera.zfar)||camera.zfar<0||size.infinite!=(camera.zfar==0)||
        (camera.zfar!=0&&camera.zfar<=camera.znear))throw std::invalid_argument("FSR context/camera mismatch");
    for(unsigned a=0;a<2;++a)
    {
        const float offset=inputs->constants[28+a]*(a==0?float(size.width):float(size.height))*.5f;
        if(!std::isfinite(offset)||std::fabs(offset)>.5f)throw std::invalid_argument("FSR jitter is not subpixel");
    }
    D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=context->sdk_size().output_width;desc.Height=context->sdk_size().output_height;
    desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto bytes=device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;constexpr UINT64 budget=256ull*1024*1024;
    if(inputs->allocation_bytes>budget||bytes>budget-inputs->allocation_bytes)throw std::invalid_argument("FSR frame exceeds texture budget");
    auto frame=std::make_shared<fidelityfx_dispatch_frame>();frame->context=std::move(context);frame->inputs=std::move(inputs);
    frame->settings=settings;frame->camera=camera;frame->allocation_bytes=bytes;
    const auto& sdk=frame->context->sdk_size();
    if(sdk.width!=size.width||sdk.height!=size.height)
    {
        fidelityfx_padding_cache local_cache;
        frame->padding=create_fidelityfx_padding(device,frame->inputs,sdk.width,sdk.height,padding_cache?*padding_cache:local_cache);
        if(frame->padding->allocation_bytes>budget-frame->inputs->allocation_bytes-bytes)throw std::invalid_argument("Padded FSR frame exceeds texture budget");
        frame->allocation_bytes+=frame->padding->allocation_bytes;
    }
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    spatial_check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&frame->output)));
    return frame;
}
// Input preparation must have run on this queue before SDK compute. The SDK
// restores imported resource states by contract. Any failure taints this command
// list: discard its entire unsubmitted insertion, never copy failed output back.
inline ffxReturnCode_t record_fidelityfx_dispatch(ID3D12GraphicsCommandList* commands,fidelityfx_dispatch_frame& frame)
{
    if(!commands||!frame.context||!frame.inputs||!frame.inputs->recorded||frame.attempted||!frame.context->healthy())
        throw std::invalid_argument("Invalid/repeated/unprepared FSR dispatch");
    Microsoft::WRL::ComPtr<ID3D12Device> owner;spatial_check(commands->GetDevice(IID_PPV_ARGS(&owner)));
    if(owner.Get()!=frame.context->device())throw std::invalid_argument("Foreign FSR command device");
    const auto& size=frame.context->size();const auto& input=*frame.inputs;
    const auto& sdk=frame.context->sdk_size();
    if(frame.padding)record_fidelityfx_padding(owner.Get(),commands,*frame.padding);
    auto* linear=frame.padding?frame.padding->images[0].Get():input.linear.Get();
    auto* depth=frame.padding?frame.padding->images[1].Get():input.depth.Get();
    auto* motion=frame.padding?frame.padding->images[2].Get():input.motion.Get();
    ffxDispatchDescUpscale dd{};dd.header.type=FFX_API_DISPATCH_DESC_TYPE_UPSCALE;dd.commandList=commands;
    dd.color=fidelityfx_resource(linear,FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT,FFX_API_RESOURCE_USAGE_READ_ONLY,FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.depth=fidelityfx_resource(depth,FFX_API_SURFACE_FORMAT_R32_FLOAT,FFX_API_RESOURCE_USAGE_DEPTHTARGET,FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.motionVectors=fidelityfx_resource(motion,FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT,FFX_API_RESOURCE_USAGE_READ_ONLY,FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dd.output=fidelityfx_resource(frame.output.Get(),FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT,FFX_API_RESOURCE_USAGE_UAV,FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    dd.renderSize={sdk.width,sdk.height};dd.upscaleSize={sdk.output_width,sdk.output_height};
    dd.jitterOffset={input.constants[28]*float(size.width)*.5f,-input.constants[29]*float(size.height)*.5f};
    dd.motionVectorScale={float(sdk.width),float(sdk.height)};
    dd.enableSharpening=frame.settings.sharpness>0;dd.sharpness=frame.settings.sharpness;
    dd.frameTimeDelta=std::min(100.f,std::max(1.f,frame.settings.elapsed_ms));dd.preExposure=1;
    dd.reset=input.reset;dd.cameraNear=frame.camera.znear;dd.cameraFar=frame.camera.zfar>0?frame.camera.zfar:1e9f;
    dd.cameraFovAngleVertical=2*std::atan(float(sdk.height)/(frame.camera.fy*float(size.height)));dd.viewSpaceToMetersFactor=frame.settings.meters_per_unit;
    frame.attempted=true;d3d12::barriers::forget(commands);const auto result=frame.context->dispatch(dd);d3d12::barriers::forget(commands);
    if(result==FFX_API_RETURN_OK)
    {
        D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;barrier.UAV.pResource=frame.output.Get();d3d12::barriers::record(commands,1,&barrier);frame.recorded=true;
    }
    return result;
}
}
