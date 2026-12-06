// Dual-position execution and motion-output policy adapted from ps3recomp (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include <string>
#include <string_view>
#include <optional>
#include <unordered_map>
#include <array>
#include <vector>
#include <cstring>
#include <stdexcept>
#include "D3D12MotionHistory.h"
namespace d3d12::temporal
{
// b1 remains the current root CBV. The two 8 KiB banks retain the existing
// branch-bit offset; previous scale/offset lives in its bank's unused tail.
struct alignas(256) motion_gpu_constants
{
    struct bank
    {
        std::array<float,468*4> vc{};
        std::uint32_t branches=0,padding[3]{};
        std::array<float,16> scale{};
        std::array<float,39*4> unused{};
    } current, previous;
};
static_assert(sizeof(motion_gpu_constants::bank)==8192);
static_assert(sizeof(motion_gpu_constants)==16384);
static_assert(offsetof(motion_gpu_constants::bank,branches)==468*16);
static_assert(offsetof(motion_gpu_constants::bank,scale)==469*16);
inline motion_gpu_constants pack_motion_constants(const motion_constants& current,
    const motion_constants& previous,const std::vector<std::uint16_t>& ids,bool indexed,std::uint32_t draw_id=0,std::array<float,2> clip_jitter={})
{
    if(draw_id>16384)throw std::invalid_argument("Motion draw ID exceeds frame budget");
    for(float value:clip_jitter)if(!std::isfinite(value)||std::fabs(value)>1)throw std::invalid_argument("Invalid clip jitter");
    motion_gpu_constants output{};
    auto pack=[&](auto& dst,const auto& src)
    {
        if(indexed||ids.empty())dst.vc=src.values;
        else
        {
            if(ids.size()>468)throw std::invalid_argument("Too many motion constant IDs");
            for(std::size_t i=0;i<ids.size();++i)
            {if(ids[i]>=468)throw std::invalid_argument("Invalid motion constant ID");std::memcpy(dst.vc.data()+4*i,src.values.data()+4*ids[i],16);}
        }
        dst.branches=src.branch_bits;dst.scale=src.scale_offset;
    };
    pack(output.current,current);pack(output.previous,previous);
    output.current.scale[0]=static_cast<float>(draw_id);
    output.current.scale[4]=clip_jitter[0];output.current.scale[5]=clip_jitter[1];return output;
}
inline bool replace_once(std::string& text,std::string_view from,std::string_view to)
{
    const auto at=text.find(from);if(at==std::string::npos||text.find(from,at+from.size())!=std::string::npos)return false;
    text.replace(at,from.size(),to);return true;
}
// Identifier-aware rename: do not alter comments, strings or longer names.
inline std::string rename_motion_tokens(std::string_view text,const std::unordered_map<std::string,std::string>& names)
{
    std::string out;
    for(std::size_t i=0;i<text.size();)
    {
        const auto start=i;
        if(i+1<text.size()&&text[i]=='/'&&(text[i+1]=='/'||text[i+1]=='*'))
        {
            const bool line=text[i+1]=='/';i+=2;
            while(i<text.size()) {if(line&&text[i]=='\n')break;if(!line&&i+1<text.size()&&text[i]=='*'&&text[i+1]=='/'){i+=2;break;}++i;}
        }
        else if(text[i]=='"'||text[i]=='\'')
        {const char quote=text[i++];while(i<text.size()){if(text[i]=='\\'){i+=2;continue;}if(text[i++]==quote)break;}if(i>text.size())i=text.size();}
        else if((text[i]>='a'&&text[i]<='z')||(text[i]>='A'&&text[i]<='Z')||text[i]=='_')
        {
            while(i<text.size()&&((text[i]>='a'&&text[i]<='z')||(text[i]>='A'&&text[i]<='Z')||(text[i]>='0'&&text[i]<='9')||text[i]=='_'))++i;
            const auto token=std::string(text.substr(start,i-start));const auto found=names.find(token);
            out+=found==names.end()?token:found->second;continue;
        }
        else ++i;
        out.append(text.substr(start,i-start));
    }
    return out;
}
inline std::optional<std::string> motion_vertex_source(std::string source)
{
    if(source.size()>1024*1024||source.find("RPCS3_MVCUR")!=std::string::npos||
        source.find("SamplerState")!=std::string::npos)return {}; // previous vertex textures need their own resource contract
    if(!replace_once(source,"\tuint transform_branch_bits;\n",R"(
    uint transform_branch_bits;uint3 temporal_pad;
    float4 temporal_current_tail[43];
    float4 temporal_previous_vc[468];
    uint temporal_previous_branch_bits;uint3 temporal_previous_pad;
    float4x4 temporal_previous_scale;
    float4 temporal_previous_tail[39];
)"))return {};
    if(!replace_once(source,"#define _fetch_constant(x) vc[x]\n","#define _fetch_constant(x) vc[x]\n#define _fetch_previous_constant(x) temporal_previous_vc[x]\n"))return {};
    if(!replace_once(source,"struct PixelInput\n{\n","struct PixelInput\n{\n    float4 temporal_current : RPCS3_MVCUR;\n    float4 temporal_previous : RPCS3_MVPREV;\n    nointerpolation uint temporal_draw : RPCS3_MVID;\n"))return {};
    const std::string signature="PixelInput main(uint vertex_id : SV_VertexID)\n";
    const auto at=source.find(signature);if(at==std::string::npos||source.find(signature,at+1)!=std::string::npos)return {};
    auto body=source.substr(at);
    if(!replace_once(body,"\treturn Out;\n","\treturn Out;\n"))return {};
    auto previous=rename_motion_tokens(body,{{"main","temporal_previous_main"},{"_fetch_constant","_fetch_previous_constant"},
        {"vc","temporal_previous_vc"},{"transform_branch_bits","temporal_previous_branch_bits"},{"scaleOffsetMat","temporal_previous_scale"}});
    if(!replace_once(body,signature,"PixelInput temporal_current_main(uint vertex_id : SV_VertexID)\n"))return {};
    source.resize(at);source+=previous;source+=body;
    source+=R"(
PixelInput main(uint vertex_id : SV_VertexID)
{
    PixelInput previous = temporal_previous_main(vertex_id);
    PixelInput current = temporal_current_main(vertex_id);
    current.temporal_current = current.dst_reg0;
    current.temporal_previous = previous.dst_reg0;
    current.temporal_draw = (uint)temporal_current_tail[0].x;
    // Both temporal clip positions stay unjittered. Only raster position moves.
    [branch] if(any(temporal_current_tail[1].xy != float2(0,0)))
        current.dst_reg0.xy += temporal_current_tail[1].xy * current.dst_reg0.w;
    return current;
}
)";
    return source;
}
// Depth/stencil passes keep the original output signature and ordinary PS.
// Adding motion varyings would move hardware signature registers and can break
// linkage even when the semantic names still match the original fragment shader.
inline std::optional<std::string> jitter_vertex_source(std::string source)
{
    if(source.size()>1024*1024||source.find("temporal_current_tail")!=std::string::npos||
        source.find("SamplerState")!=std::string::npos)return {};
    if(!replace_once(source,"\tuint transform_branch_bits;\n",R"(
    uint transform_branch_bits;uint3 temporal_pad;
    float4 temporal_current_tail[43];
)"))return {};
    if(!replace_once(source,"PixelInput main(uint vertex_id : SV_VertexID)\n",
        "PixelInput temporal_raster_main(uint vertex_id : SV_VertexID)\n"))return {};
    source+=R"(
PixelInput main(uint vertex_id : SV_VertexID)
{
    PixelInput current = temporal_raster_main(vertex_id);
    [branch] if(any(temporal_current_tail[1].xy != float2(0,0)))
        current.dst_reg0.xy += temporal_current_tail[1].xy * current.dst_reg0.w;
    return current;
}
)";
    return source;
}
inline std::optional<std::string> motion_fragment_source(std::string source,bool alpha_blended=false)
{
    if(source.size()>1024*1024||source.find("RPCS3_MVCUR")!=std::string::npos||
        source.find("SV_TARGET1")!=std::string::npos||source.find("SV_TARGET0")==std::string::npos)return {};
    if(!replace_once(source,"struct PixelInput\n{\n","struct PixelInput\n{\n    float4 temporal_current : RPCS3_MVCUR;\n    float4 temporal_previous : RPCS3_MVPREV;\n    nointerpolation uint temporal_draw : RPCS3_MVID;\n"))return {};
    if(!replace_once(source,"struct PixelOutput\n{\n","struct PixelOutput\n{\n    float4 temporal_motion : SV_TARGET1;\n"))return {};
    std::string velocity=R"(
    float2 temporal_v = (In.temporal_current.xy / In.temporal_current.w - In.temporal_previous.xy / In.temporal_previous.w) * float2(0.5,-0.5);
    Out.temporal_motion = (In.temporal_current.w > 1e-5 && In.temporal_previous.w > 1e-5 && all(isfinite(temporal_v))) ? float4(temporal_v,0,0) : float4(4096,0,0,0);
)";
    velocity+="    Out.temporal_motion.z = (float)In.temporal_draw;\n";
    if(alpha_blended)
    {
        const auto target=source.find(" : SV_TARGET0;");if(target==std::string::npos)return {};
        auto begin=target;
        while(begin && ((source[begin-1]>='a'&&source[begin-1]<='z') || (source[begin-1]>='0'&&source[begin-1]<='9') || source[begin-1]=='_'))--begin;
        if(begin==target)return {};
        const auto color="Out."+source.substr(begin,target-begin);
        if(source.find(color)==std::string::npos)return {};
        velocity+="    Out.temporal_motion.w = "+color+".a >= 0.5 ? 1.0 : 0.0;\n";
    }
    velocity+="\treturn Out;\n";
    if(!replace_once(source,"\treturn Out;\n",velocity))return {};
    return source;
}
}
