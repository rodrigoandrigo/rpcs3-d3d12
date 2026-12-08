#pragma once
#include <string_view>

namespace d3d12
{
inline constexpr std::string_view rsx_lighting = R"(
float4 _builtin_lit(float4 value)
{
    float2 t = max(value.xy, float2(0., 1.e-10));
    return float4(1., t.x, t.x > 0. ? exp2(value.w * log2(t.y)) : 0., 1.);
}
float4 _builtin_lif(float4 value)
{
    return float4(1., value.y, value.y > 0. ? exp2(value.w) : 0., 1.);
}
)";
// Match RSXFragmentPrologue's four-lane PKG/UPG conversions and thresholds.
inline constexpr std::string_view fragment_color_conversion = R"(
float4 linear_to_srgb(float4 value)
{
    float4 low = value * 12.92;
    float4 high = 1.055 * pow(value, 1. / 2.4) - 0.055;
    return saturate(float4(value.x < 0.0031308 ? low.x : high.x,
        value.y < 0.0031308 ? low.y : high.y,
        value.z < 0.0031308 ? low.z : high.z,
        value.w < 0.0031308 ? low.w : high.w));
}
float4 srgb_to_linear(float4 value)
{
    float4 low = value / 12.92;
    float4 high = pow((value + 0.055) / 1.055, 2.4);
    return float4(value.x > 0.04045 ? high.x : low.x,
        value.y > 0.04045 ? high.y : low.y,
        value.z > 0.04045 ? high.z : low.z,
        value.w > 0.04045 ? high.w : low.w);
}
)";
}
