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
#include <algorithm>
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
// Real SDK 2.4 / FSR 3.1.6 execution faults in the tested OS WARP driver.
// The renderer falls back to TAA on software devices; callback-only tests and
// explicit standalone diagnostics may still construct their own contexts.
inline bool fidelityfx_software_device(ID3D12Device* device)
{
    if(!device)throw std::invalid_argument("Missing FidelityFX device");
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if(FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))||FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(),IID_PPV_ARGS(&adapter))))
        throw std::runtime_error("Cannot establish FidelityFX adapter capability");
    DXGI_ADAPTER_DESC1 desc{};if(FAILED(adapter->GetDesc1(&desc)))throw std::runtime_error("Cannot query FidelityFX adapter");
    return (desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)!=0;
}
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
inline fidelityfx_size fidelityfx_sdk_size(fidelityfx_size size,unsigned major)
{
    // Compatible native-AA canvas is padded, not cropped: retain every scene pixel.
    // Higher-resolution landing is a separate contract and is unchanged here.
    if((major==2||major>=4)&&size.width==size.output_width&&size.height==size.output_height)
    {
        size.width=size.output_width=(std::max)(128u,(size.width+1u)&~1u);
        size.height=size.output_height=(std::max)(128u,(size.height+1u)&~1u);
    }
    return size;
}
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
// Numeric component prefixes preserve the donor's explicit version selection,
// without accidentally treating 3.1 as 3.10 or silently selecting another family.
struct fidelityfx_version_request
{
    std::array<unsigned,3> number{};unsigned components=0;
    explicit fidelityfx_version_request(const std::string& text)
    {
        if(text.empty()||text.size()>32)throw std::invalid_argument("Invalid FidelityFX version request");
        const char* at=text.data();const auto* end=at+text.size();
        while(at<end)
        {
            if(components==3)throw std::invalid_argument("Too many FidelityFX version components");
            const auto result=std::from_chars(at,end,number[components]);
            if(result.ec!=std::errc{}||result.ptr==at)throw std::invalid_argument("Invalid FidelityFX numeric version");
            ++components;at=result.ptr;if(at==end)break;
            if(*at!='.')throw std::invalid_argument("Invalid FidelityFX version separator");
            ++at;if(at==end&&components==3)throw std::invalid_argument("Invalid exact FidelityFX version");
        }
    }
    bool matches(const std::array<unsigned,3>& value)const
    {for(unsigned i=0;i<components;++i)if(number[i]!=value[i])return false;return true;}
};
inline fidelityfx_version select_fidelityfx_version(const fidelityfx_runtime& runtime,ID3D12Device* device,const std::string& requested="3.1.")
{
    const fidelityfx_version_request request(requested);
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
        if(!fidelityfx_version_number(names[i],version)||!request.matches(version))continue;
        if(!found||version>best.number){best={ids[i],names[i],version};found=true;}
    }
    if(!found)throw std::runtime_error("No FidelityFX provider matches explicit request "+requested);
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
    fidelityfx_size size_{},sdk_size_{};fidelityfx_version version_{};
    fidelityfx_context()=default;
public:
    ID3D12Device* device()const{return device_.Get();}
    bool healthy()const{return !failed_;}
    void invalidate()noexcept{failed_=true;}
    const fidelityfx_size& size()const{return size_;}
    const fidelityfx_size& sdk_size()const{return sdk_size_;}
    const fidelityfx_version& version()const{return version_;}
    fidelityfx_context(const fidelityfx_context&)=delete;
    fidelityfx_context& operator=(const fidelityfx_context&)=delete;
    static std::shared_ptr<fidelityfx_context> create(fidelityfx_runtime runtime,ID3D12Device* device,fidelityfx_size size,const std::string& requested="3.1.")
    {
        size.validate();const auto version=select_fidelityfx_version(runtime,device,requested);
        auto result=std::shared_ptr<fidelityfx_context>(new fidelityfx_context);
        result->runtime_=std::move(runtime);result->device_=device;result->size_=size;result->sdk_size_=fidelityfx_sdk_size(size,version.number[0]);result->version_=version;
        auto& cd=result->create_;cd.header={FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE,&result->api_.header};
        const auto& sdk=result->sdk_size_;
        cd.maxRenderSize={sdk.width,sdk.height};cd.maxUpscaleSize={sdk.output_width,sdk.output_height};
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
