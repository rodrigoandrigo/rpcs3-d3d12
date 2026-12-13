#pragma once
#include <optional>
#include <string>
#include <string_view>
namespace rsx
{
// One arithmetic translation table for GLSL and HLSL. Sampling remains backend
// specific because coordinate transforms, shadow references and bindings differ.
template <typename Function>
std::optional<std::string> common_math_expression(Function function, bool hlsl=false)
{
    std::string expression;
    switch(function)
    {
    case Function::DP2: expression="$Ty(dot($0.xy, $1.xy))";break;
    case Function::DP2A: expression="$Ty(dot($0.xy, $1.xy) + $2.x)";break;
    case Function::DP3: expression="$Ty(dot($0.xyz, $1.xyz))";break;
    case Function::DP3_PRECISE: expression="$Ty(fma($0.x, $1.x, fma($0.y, $1.y, $0.z * $1.z)))";break;
    case Function::DP4: expression="$Ty(dot($0, $1))";break;
    case Function::DPH: expression="$Ty(dot(vec4($0.xyz, 1.0), $1))";break;
    case Function::SFL: expression="$Ty(0.)";break;
    case Function::STR: expression="$Ty(1.)";break;
    case Function::FRACT: expression="fract($0)";break;
    case Function::REFL: expression="reflect($0, $1)";break;
    default:return std::nullopt;
    }
    if(hlsl){
        const auto replace=[&](std::string_view from,std::string_view to){size_t offset=0;while((offset=expression.find(from,offset))!=std::string::npos){expression.replace(offset,from.size(),to);offset+=to.size();}};
        replace("$Ty","float4");replace("vec4","float4");replace("fract(","frac(");
    }
    return expression;
}
}
