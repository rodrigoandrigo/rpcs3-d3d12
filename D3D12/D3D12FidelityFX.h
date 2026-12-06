// Context/version lifecycle adapted from ps3recomp rsxc_ffx.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#pragma push_macro("FFX_API_ENTRY")
#undef FFX_API_ENTRY
#define FFX_API_ENTRY
#include "ffx/api/include/dx12/ffx_api_dx12.h"
#include "ffx/upscalers/include/ffx_upscale.h"
#pragma pop_macro("FFX_API_ENTRY")
#include <wrl/client.h>
#include <array>
#include <charconv>
#include <cstring>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
namespace d3d12::temporal
{
struct fidelityfx_runtime
{
    // The module/host owner must keep all four entry points callable until the
    // last context and its GPU-producing frame have retired.
    std::shared_ptr<void> owner;
    PfnFfxCreateContext create=nullptr;
    PfnFfxDestroyContext destroy=nullptr;
    PfnFfxQuery query=nullptr;
    PfnFfxDispatch dispatch=nullptr;
    bool available()const{return owner&&create&&destroy&&query&&dispatch;}
};
struct fidelityfx_size
{
    UINT width=0,height=0,output_width=0,output_height=0;
    bool hdr=false,infinite=false;
    void validate()const
    {
        for(auto x:{width,height,output_width,output_height})
            if(!x||x>D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)throw std::invalid_argument("Invalid FSR dimensions");
        if(output_width<width||output_height<height)throw std::invalid_argument("FSR output is smaller than render size");
    }
};
struct fidelityfx_version {std::uint64_t id=0;std::string name;std::array<unsigned,3> number{};};
inline bool fidelityfx_version_number(const char* name,std::array<unsigned,3>& out)
{
    if(!name)return false;
    const auto len=strnlen(name,256);if(!len||len==256)return false;
    const char* at=name;const char* end=name+len;
    for(unsigned i=0;i<3;++i)
    {
        const auto number=std::from_chars(at,end,out[i]);if(number.ec!=std::errc{}||number.ptr==at)return false;
        at=number.ptr;if(i<2){if(at==end||*at!='.')return false;++at;}
    }
    return at==end;
}
inline fidelityfx_version select_fidelityfx_version(const fidelityfx_runtime& runtime,ID3D12Device* device)
{
    if(!device||!runtime.available())throw std::invalid_argument("Missing owned FidelityFX runtime/device");
    std::uint64_t count=0;
    ffxQueryDescGetVersions query{};query.header.type=FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType=FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;query.device=device;query.outputCount=&count;
    if(runtime.query(nullptr,&query.header)!=FFX_API_RETURN_OK||!count||count>64)
        throw std::runtime_error("Unavailable/unbounded FidelityFX version list");
    const auto capacity=count;std::vector<std::uint64_t> ids(static_cast<std::size_t>(count));
    std::vector<const char*> names(static_cast<std::size_t>(count));query.versionIds=ids.data();query.versionNames=names.data();
    if(runtime.query(nullptr,&query.header)!=FFX_API_RETURN_OK||count>capacity)
        throw std::runtime_error("FidelityFX version query changed capacity");
    fidelityfx_version best{};bool found=false;
    for(std::size_t i=0;i<count;++i)
    {
        std::array<unsigned,3> version{};
        if(!fidelityfx_version_number(names[i],version)||version[0]!=3||version[1]!=1)continue;
        if(!found||version>best.number){best={ids[i],names[i],version};found=true;}
    }
    if(!found)throw std::runtime_error("No compatible FSR 3.1 provider");
    return best;
}
// A frame that records SDK work must own this context through the producer
// fence. Creation descriptors stay alive as in the donor. No global mutable
// context can be destroyed beneath an older GPU frame when dimensions change.
class fidelityfx_context
{
    fidelityfx_runtime runtime_;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    ffxContext context_=nullptr;
    bool failed_=false;
    ffxCreateContextDescUpscale create_{};
    ffxCreateContextDescUpscaleVersion api_{};
    ffxCreateBackendDX12Desc backend_{};
    ffxOverrideVersion override_{};
    fidelityfx_size size_{};fidelityfx_version version_{};
    fidelityfx_context()=default;
public:
    ID3D12Device* device()const{return device_.Get();}
    bool healthy()const{return !failed_;}
    const fidelityfx_size& size()const{return size_;}
    const fidelityfx_version& version()const{return version_;}
    fidelityfx_context(const fidelityfx_context&)=delete;
    fidelityfx_context& operator=(const fidelityfx_context&)=delete;
    static std::shared_ptr<fidelityfx_context> create(fidelityfx_runtime runtime,ID3D12Device* device,fidelityfx_size size)
    {
        size.validate();const auto version=select_fidelityfx_version(runtime,device);
        auto result=std::shared_ptr<fidelityfx_context>(new fidelityfx_context);
        result->runtime_=std::move(runtime);result->device_=device;result->size_=size;result->version_=version;
        auto& cd=result->create_;cd.header={FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE,&result->api_.header};
        cd.maxRenderSize={size.width,size.height};cd.maxUpscaleSize={size.output_width,size.output_height};
        cd.flags=FFX_UPSCALE_ENABLE_AUTO_EXPOSURE|(size.hdr?FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE:0)|
            (size.infinite?FFX_UPSCALE_ENABLE_DEPTH_INFINITE:0);
        result->api_.header={FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION,&result->backend_.header};result->api_.version=FFX_UPSCALER_VERSION;
        result->backend_.header={FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12,&result->override_.header};result->backend_.device=device;
        result->override_.header.type=FFX_API_DESC_TYPE_OVERRIDE_VERSION;result->override_.versionId=version.id;
        const auto status=result->runtime_.create(&result->context_,&cd.header,nullptr);
        if(status!=FFX_API_RETURN_OK||!result->context_)throw std::runtime_error("FidelityFX context creation failed");
        return result;
    }
    ~fidelityfx_context(){if(context_)runtime_.destroy(&context_,nullptr);}
    // Descriptor validation/recording and history publication are separate work;
    // the SDK may mutate graphics/compute bindings and resource states.
    ffxReturnCode_t dispatch(const ffxDispatchDescUpscale& description)
    {
        if(description.header.type!=FFX_API_DISPATCH_DESC_TYPE_UPSCALE||!description.commandList)
            throw std::invalid_argument("Invalid FSR dispatch descriptor");
        if(failed_)return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        const auto status=runtime_.dispatch(&context_,&description.header);
        if(status!=FFX_API_RETURN_OK)failed_=true;
        return status;
    }
};
}
