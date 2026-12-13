#pragma once
#include <d3dcompiler.h>
#include <cstring>
#include "postprocess/fsr1_assets.h"
namespace d3d12
{
class fsr1_includes final : public ID3DInclude
{
public:
    HRESULT __stdcall Open(D3D_INCLUDE_TYPE,LPCSTR name,LPCVOID,LPCVOID* data,UINT* bytes) override
    {
        if(!std::strcmp(name,"ffx_a.h")){*data=fsr1_assets::ffx_a;*bytes=sizeof(fsr1_assets::ffx_a);return S_OK;}
        if(!std::strcmp(name,"ffx_fsr1.h")){*data=fsr1_assets::ffx_fsr1;*bytes=sizeof(fsr1_assets::ffx_fsr1);return S_OK;}
        return E_FAIL;
    }
    HRESULT __stdcall Close(LPCVOID) override {return S_OK;}
};
inline constexpr const char* fsr1_easu_shader=R"hlsl(
#define A_GPU 1
#define A_HLSL 1
#define FSR_EASU_F 1
#include "ffx_a.h"
#include "ffx_fsr1.h"
Texture2D<float4> image:register(t0);SamplerState smp:register(s0);
cbuffer Params:register(b0){float4 p0;float4 p1;}
AF4 FsrEasuRF(AF2 p){return image.GatherRed(smp,p);}
AF4 FsrEasuGF(AF2 p){return image.GatherGreen(smp,p);}
AF4 FsrEasuBF(AF2 p){return image.GatherBlue(smp,p);}
float4 main(float4 pos:SV_POSITION):SV_TARGET {
 uint4 c0,c1,c2,c3;FsrEasuCon(c0,c1,c2,c3,p1.x,p1.y,p1.x,p1.y,p1.z,p1.w);
 float3 rgb;FsrEasuF(rgb,uint2(pos.xy),c0,c1,c2,c3);return float4(rgb,1);
}
)hlsl";
inline constexpr const char* fsr1_rcas_shader=R"hlsl(
#define A_GPU 1
#define A_HLSL 1
#define FSR_RCAS_F 1
#include "ffx_a.h"
#include "ffx_fsr1.h"
Texture2D<float4> image:register(t0);
cbuffer Params:register(b0){float4 p0;float4 p1;}
AF4 FsrRcasLoadF(ASU2 p){return image.Load(int3(clamp(p,int2(0,0),int2(p0.zw)-1),0));}
void FsrRcasInputF(inout AF1 r,inout AF1 g,inout AF1 b){}
float4 main(float4 pos:SV_POSITION):SV_TARGET {
 uint4 c;FsrRcasCon(c,(1-p1.x)*2);float3 rgb;
 FsrRcasF(rgb.r,rgb.g,rgb.b,uint2(pos.xy),c);return float4(rgb,1);
}
)hlsl";
}
