#pragma once
#include <d3d12.h>
#include <array>

namespace d3d12
{
enum class blend_constant { none, color, inverse_color, alpha, inverse_alpha };
struct blend_constants_plan
{
    D3D12_BLEND source, destination;
    std::array<float,4> value;
    bool exact;
};

inline blend_constants_plan plan_blend_constants(D3D12_BLEND source, D3D12_BLEND destination,
    blend_constant source_kind, blend_constant destination_kind, std::array<float,4> value,
    bool alpha_factor_supported)
{
    const auto fold=[&](D3D12_BLEND& factor,blend_constant& kind)
    {
        const bool alpha=kind==blend_constant::alpha||kind==blend_constant::inverse_alpha;
        const bool color=kind==blend_constant::color||kind==blend_constant::inverse_color;
        if(!alpha&&!color)return;
        const float v=alpha?value[3]:value[0];
        if((v!=0.f&&v!=1.f)||(!alpha&&(value[1]!=v||value[2]!=v)))return;
        const bool inverse=kind==blend_constant::inverse_alpha||kind==blend_constant::inverse_color;
        factor=(inverse?(1.f-v):v)==0.f?D3D12_BLEND_ZERO:D3D12_BLEND_ONE;
        kind=blend_constant::none;
    };
    fold(source,source_kind);fold(destination,destination_kind);
    const auto is_alpha=[](blend_constant kind){return kind==blend_constant::alpha||kind==blend_constant::inverse_alpha;};
    const auto is_color=[](blend_constant kind){return kind==blend_constant::color||kind==blend_constant::inverse_color;};
    const bool alpha=is_alpha(source_kind)||is_alpha(destination_kind);
    const bool color=is_color(source_kind)||is_color(destination_kind);
    if(alpha&&alpha_factor_supported)
    {
        const auto native=[](D3D12_BLEND& factor,blend_constant kind)
        {
            if(kind==blend_constant::alpha)factor=D3D12_BLEND_ALPHA_FACTOR;
            if(kind==blend_constant::inverse_alpha)factor=D3D12_BLEND_INV_ALPHA_FACTOR;
        };
        native(source,source_kind);native(destination,destination_kind);
    }
    else if(alpha&&!color)
        value[0]=value[1]=value[2]=value[3];
    const bool same=value[0]==value[3]&&value[1]==value[3]&&value[2]==value[3];
    return {source,destination,value,!alpha||!color||alpha_factor_supported||same};
}
}
