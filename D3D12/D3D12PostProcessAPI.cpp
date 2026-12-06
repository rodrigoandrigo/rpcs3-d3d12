#define RPCS3_D3D12_POSTPROCESS_IMPLEMENTATION
#include "D3D12PostProcessAPI.h"
#include "D3D12Presentation.h"
#include "D3D12FidelityFXRegistry.h"
#include <new>
extern "C" int32_t rpcs3_core_set_d3d12_postprocess(uint32_t flags,uint32_t width,uint32_t height)
{
    if(flags & ~(RPCS3_D3D12_POST_FXAA|RPCS3_D3D12_POST_AREA_BICUBIC|RPCS3_D3D12_POST_SMAA))return E_INVALIDARG;
    try
    {
        d3d12::postprocess_settings settings;
        settings.fxaa=(flags & RPCS3_D3D12_POST_FXAA)!=0;
        settings.high_quality_scale=(flags & RPCS3_D3D12_POST_AREA_BICUBIC)!=0;
        settings.smaa=(flags & RPCS3_D3D12_POST_SMAA)!=0;
        settings.width=width;settings.height=height;
        d3d12::presentation().set_postprocess(settings,true);return S_OK;
    }
    catch(const std::invalid_argument&) { return E_INVALIDARG; }
    catch(const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch(...) { return E_FAIL; }
}

extern "C" int32_t rpcs3_core_set_d3d12_sharpening(float strength)
{
    try { d3d12::presentation().set_sharpening(strength);return S_OK; }
    catch(const std::invalid_argument&) { return E_INVALIDARG; }
    catch(...) { return E_FAIL; }
}

extern "C" int32_t rpcs3_core_set_d3d12_hdr(uint32_t output_space,uint32_t transfer,float white_nits)
{
    try { d3d12::presentation().set_hdr(static_cast<d3d12::output_color_space>(output_space),static_cast<d3d12::source_transfer>(transfer),white_nits);return S_OK; }
    catch(const std::invalid_argument&) { return E_INVALIDARG; }
    catch(...) { return E_FAIL; }
}
extern "C" int32_t rpcs3_core_acquire_d3d12_frame_ex(void** resource,rpcs3_d3d12_frame_info* info)
{
    static_assert(sizeof(rpcs3_d3d12_frame_info)==32,"Frame metadata ABI layout");
    if(resource)*resource=nullptr;
    if(!resource||!info||info->size!=sizeof(*info))return E_INVALIDARG;
    try
    {
        auto frame=d3d12::presentation().acquire_color_frame();
        rpcs3_d3d12_frame_info result{};result.size=sizeof(result);result.serial=frame.serial;
        result.color_space=static_cast<uint32_t>(frame.color_space);result.white_nits=frame.white_nits;
        if(frame.image)
        {
            auto desc=frame.image->GetDesc();result.dxgi_format=desc.Format;result.width=static_cast<uint32_t>(desc.Width);result.height=desc.Height;
            *resource=frame.image.Detach();*info=result;return S_OK;
        }
        *info=result;return S_FALSE;
    }
    catch(...) { return E_FAIL; }
}

extern "C" int32_t rpcs3_core_set_d3d12_fidelityfx_runtime(const rpcs3_d3d12_ffx_runtime* registration)
{
    try
    {
        d3d12::temporal::fidelityfx_runtime runtime;
        if(registration)
        {
            if(registration->size!=sizeof(*registration)||registration->version!=1)return E_INVALIDARG;
            const auto source=*registration; // host callbacks may reenter the API
            if(!source.owner||!source.retain||!source.release||!source.create_context||!source.destroy_context||!source.query||!source.dispatch)return E_INVALIDARG;
            source.retain(source.owner);
            runtime.owner=std::shared_ptr<void>(source.owner,source.release);
            runtime.create=reinterpret_cast<PfnFfxCreateContext>(source.create_context);
            runtime.destroy=reinterpret_cast<PfnFfxDestroyContext>(source.destroy_context);
            runtime.query=reinterpret_cast<PfnFfxQuery>(source.query);
            runtime.dispatch=reinterpret_cast<PfnFfxDispatch>(source.dispatch);
        }
        d3d12::temporal::fidelityfx_registry().set(std::move(runtime));return S_OK;
    }
    catch(const std::invalid_argument&){return E_INVALIDARG;}
    catch(const std::bad_alloc&){return E_OUTOFMEMORY;}
    catch(...){return E_FAIL;}
}
