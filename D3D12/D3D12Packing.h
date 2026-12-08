#pragma once
#include <string_view>
namespace d3d12
{
// GLSL/RSX packing places x in the least significant bits. Signed unpacking
// sign-extends each lane before normalization; alpha is independent of z.
// Explicit nearest-even half conversion matches the reference packHalf2x16;
// do not rely on the implicit rounding of the HLSL f32tof16 instruction.
inline constexpr std::string_view fragment_packing=R"(
uint4 rsx_pack_half4(float4 v) {
 uint4 bits=asuint(v),sign=(bits>>16)&32768u,mag=bits&0x7fffffffu;
 // Round the discarded mantissa to nearest-even before rebiasing normals.
 uint4 normal=((mag+4095u+((mag>>13)&1u))-0x38000000u)>>13;
 // Scale subnormals exactly by a power of two. Clamp the unused path so
 // infinities/NaNs never reach the float-to-integer conversion.
 uint4 sub=(uint4)round(asfloat(min(mag,0x38800000u))*16777216.0);
 uint4 value=mag<0x38800000u?sub:normal;
 value=mag>=0x477ff000u?0x7c00u:value;
 value=mag>0x7f800000u?(0x7e00u|((mag&0x7fffffu)>>13)):value;
 return sign|value;
}
uint packHalf2x16(float2 v){uint2 h=rsx_pack_half4(float4(v,0.,0.)).xy;return h.x|(h.y<<16);}
float2 unpackHalf2x16(uint v){return float2(f16tof32(v&65535u),f16tof32(v>>16));}
float4 rsx_half_round(float4 v){return f16tof32(rsx_pack_half4(v));}
uint packUnorm4x8(float4 v) {
 uint4 b=(uint4)round(saturate(v)*255.);
 return b.x|(b.y<<8)|(b.z<<16)|(b.w<<24);
}
float4 unpackUnorm4x8(uint v) {return float4(uint4(v,v>>8,v>>16,v>>24)&255u)/255.;}
uint packSnorm4x8(float4 v) {
 uint4 b=(uint4)(int4)round(clamp(v,-1.,1.)*127.);
 b&=255u;return b.x|(b.y<<8)|(b.z<<16)|(b.w<<24);
}
float4 unpackSnorm4x8(uint v) {
 int4 b=int4(uint4(v,v>>8,v>>16,v>>24)<<24)>>24;
 return max(float4(b)/127.,-1.);
}
uint packUnorm2x16(float2 v) {uint2 b=(uint2)round(saturate(v)*65535.);return b.x|(b.y<<16);}
float2 unpackUnorm2x16(uint v) {return float2(uint2(v,v>>16)&65535u)/65535.;}
uint packSnorm2x16(float2 v) {uint2 b=(uint2)(int2)round(clamp(v,-1.,1.)*32767.);b&=65535u;return b.x|(b.y<<16);}
float2 unpackSnorm2x16(uint v) {int2 b=int2(uint2(v,v>>16)<<16)>>16;return max(float2(b)/32767.,-1.);}
)";
}
