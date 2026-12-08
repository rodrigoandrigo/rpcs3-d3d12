#pragma once
#include <string_view>
namespace d3d12
{
// Match RSXFragmentTextureOps: signed channels take precedence over gamma,
// then biased expansion. The emitter checks the RSX flag ABI.
inline constexpr std::string_view texel_conversion = R"(
static uint _texture_flag_override = 0;
static uint _texture_flag_erase = 0;
static bool _texture_bx2_active = false;
void _enable_texture_expand(uint index) { if ((asuint(texture_parameters[index*3+2].w)&(1u<<26))!=0u) { _texture_flag_override=((asuint(texture_parameters[index*3+2].z)>>16)&15u)<<6; _texture_flag_erase=15u; _texture_bx2_active=true; } }
void _disable_texture_expand() { _texture_flag_override=0; _texture_flag_erase=0; _texture_bx2_active=false; }
bool4 channel_mask(uint bits) { return (uint4(bits,bits,bits,bits)&uint4(2,4,8,1))!=0u; }
float4 process_texel(float4 rgba, uint control)
{
 control=(control&~_texture_flag_erase)|_texture_flag_override;
 if ((control&16u)!=0u && rgba.a<0.000001) discard;
 if ((control&32u)!=0u) rgba=floor(rgba*255.)/255.;
 uint channels=15u;
 uint mask=(control>>10)&15u;
 bool wide=(control&(1u<<28))!=0u;
 if(mask!=0u) {
   uint4 packed=(uint4)floor(rgba*(wide?65535.:255.)+.5);
   int4 signed_value=wide?(int4(packed<<16)>>16):(int4(packed<<24)>>24);
   rgba=_select(rgba,float4(signed_value)/(wide?32767.:127.),channel_mask(mask));
   channels&=~mask;
 }
 mask=control&channels&15u;
 if(mask!=0u) {
   rgba=_select(rgba,srgb_to_linear(rgba),channel_mask(mask));
   channels&=~mask;
 }
 mask=(control>>6)&channels&15u;
 if(mask!=0u) {
   float4 converted=_texture_bx2_active?rgba*2.-1.:
       (floor(rgba*(wide?65535.:255.)+.5)-(wide?32768.:128.))/(wide?32767.:127.);
   rgba=_select(rgba,converted,channel_mask(mask));
 }
 return rgba;
}
)";
}
