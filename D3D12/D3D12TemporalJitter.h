// Adapted from ps3recomp rsxc_jit.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include "D3D12TemporalScene.h"
#include <algorithm>
#include <stdexcept>
#include <unordered_map>
namespace d3d12::temporal
{
struct jitter_sample
{
    std::array<float,2> pixels{},clip{};
    unsigned phase=0;bool valid=false,held=false;
};
inline float jitter_halton(unsigned i,unsigned base)
{
    if(base<2)throw std::invalid_argument("Invalid Halton base");
    float f=1,r=0;while(i){f/=float(base);r+=f*float(i%base);i/=base;}return r;
}
class jitter_sequence
{
    unsigned length_=8,next_=0;
    bool hold_=true,have_=false,last_held_=false;
    std::uint64_t flip_=0;jitter_sample last_{};
public:
    void configure(unsigned requested=1,bool hold_repeated=true)
    {
        const auto length=requested==0?0:requested==1?8:std::min(64u,std::max(2u,requested));
        if(length!=length_||hold_!=hold_repeated){next_=0;have_=last_held_=false;last_={};}
        length_=length;hold_=hold_repeated;
    }
    void reset(){next_=0;have_=last_held_=false;last_={};}
    jitter_sample sample(std::uint64_t flip,unsigned width,unsigned height,bool scene_valid)
    {
        if(!length_||!width||!height||!scene_valid)return {};
        const bool hold=have_&&flip==flip_&&hold_&&!last_held_;
        jitter_sample out=hold?last_:jitter_sample{};
        if(!hold)
        {
            out.phase=next_+1;next_=(next_+1)%length_;
            out.pixels={jitter_halton(out.phase,2)-.5f,jitter_halton(out.phase,3)-.5f};
        }
        out.clip={2*out.pixels[0]/float(width),-2*out.pixels[1]/float(height)};
        out.valid=true;out.held=hold;flip_=flip;have_=true;last_held_=hold;last_=out;return out;
    }
};
struct jitter_draw
{
    std::uint64_t color=0,depth=0,bank=0;
    unsigned color_mask=0,viewport_x=0,viewport_y=0,viewport_width=0,viewport_height=0;
    bool vertex=true,clear=false,reads_c03=false;
    camera_constants camera{};
};
struct jitter_plan
{
    std::vector<std::uint8_t> eligible;
    std::size_t selected=0,shared_banks=0;
    bool complete=false;
};
// Plan BEFORE GPU bank writes. A physical bank shared by scene and non-scene
// consumers is left untouched. CPU constant dedup is not a physical bank ID.
inline jitter_plan plan_jitter(const selected_scene& scene,const std::vector<jitter_draw>& draws)
{
    jitter_plan result;if(draws.size()>16384)return result;result.eligible.resize(draws.size(),0);
    if(!scene.surface.id||!scene.depth||!scene.surface.width||!scene.surface.height||
        !std::isfinite(scene.camera.fx)||!std::isfinite(scene.camera.fy)||scene.camera.fx<=0||scene.camera.fy<=0)return result;
    const float shape=scene.camera.fy/scene.camera.fx;
    if(!std::isfinite(shape)||shape<=0)return result;
    std::unordered_map<std::uint64_t,unsigned> banks;
    for(std::size_t i=0;i<draws.size();i++)
    {
        const auto& draw=draws[i];if(!draw.vertex||draw.clear||!draw.bank)continue;
        bool want=draw.reads_c03&&(draw.color==scene.surface.id||(!(draw.color_mask&15)&&draw.depth==scene.depth));
        scene_camera camera{};
        want=want&&reconstruct_camera(draw.camera,camera)&&std::fabs(camera.fy/camera.fx-shape)<.01f*shape;
        // The native renderer knows the actual viewport. Unknown viewport data
        // cannot establish eligibility; it must be supplied before live use.
        want=want&&!draw.viewport_x&&!draw.viewport_y&&draw.viewport_width==scene.surface.width&&draw.viewport_height==scene.surface.height;
        result.eligible[i]=want?1:0;banks[draw.bank]|=want?1u:2u;
    }
    for(const auto& bank:banks)if(bank.second==3)++result.shared_banks;
    for(std::size_t i=0;i<draws.size();i++)
        if(result.eligible[i]){if(banks[draws[i].bank]!=1)result.eligible[i]=0;else ++result.selected;}
    result.complete=result.selected>0;
    for(std::size_t i=0;i<draws.size();++i)
    {
        const auto& draw=draws[i];
        if(draw.clear||!draw.vertex)continue;
        const bool relevant=(draw.color==scene.surface.id&&(draw.color_mask&15))||
            (!(draw.color_mask&15)&&draw.depth==scene.depth);
        if(relevant&&!result.eligible[i])result.complete=false;
    }
    return result;
}
}
