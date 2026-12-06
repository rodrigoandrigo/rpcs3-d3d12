// Adapted from ps3recomp rsxc_mv.inc and rsxc_shader.c (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include "D3D12TemporalCamera.h"
#include <algorithm>
#include <array>
#include <optional>
namespace d3d12::temporal
{
using std::acos;
using std::cos;
inline int camera_cut(double co, double sn, double pdeg, double pstep, int rate, int* widened)
{
    if (!std::isfinite(co)||!std::isfinite(sn)||!std::isfinite(pdeg)||!std::isfinite(pstep)||sn<0)
    { if(widened)*widened=0;return 1; }
    const int was = co < 0.9063f || sn > 2.0f;
    int cut = was;
    if (was && rate > 1 && (pdeg >= 6.0 || pstep >= 0.25)) {
        const double deg = acos(co < -1.0 ? -1.0 : co > 1.0 ? 1.0 : co) * 57.29578;
        if (deg <= 2.0 * pdeg + 6.0 && sn <= 2.0 * pstep + 0.5)
            cut = co < cos((rate > 3 ? 3 : rate) * 25.0 / 57.29578) || sn > 2.0f * (rate > 3 ? 3 : rate);
    }
    if (widened) *widened = was && !cut;
    return cut;
}

/* The pairing reach (rsxc_shader.h): a speed, not a length. The guard was set at 5 m a scene; an object that
 * moves that far in a 60th moves twice as far in a 30th, so a base of 30 fps lost its real matches past 5 m
 * (they fell to the camera's motion: a fast enemy ghosts). Clamped to 1..2 60ths, as the camera cut's rate. */
inline float pairing_reach(double dt)
{
    double r = dt * 60.0;
    /* (no time, NaN, or a 60 fps frame with the jitter of the clock it was read from: the plain reach) */
    if (!(r >= 1.1)) r = 1.0;
    else if (r > 2.0) r = 2.0;
    return (float)(5.0f * r);
}

struct camera_motion
{
    bool measured=false, cut=false, widened=false, reproject=false;
    std::array<float,3> step{};
    std::array<float,16> previous_clip_from_current{};
    float degrees=0, distance=0;
};
class motion_camera_history
{
    bool have_=false, gap_=false;
    camera_constants previous_{};
    double previous_time_=0;
    float prior_degrees_=0, prior_distance_=0;
    std::array<float,3> prediction_{};
public:
    void clear(){*this={};}
    const std::array<float,3>& prediction()const{return prediction_;}
    float reach(double now)const{return pairing_reach(have_?now-previous_time_:0);}
    void gap(){gap_=true;}
    camera_motion advance(const camera_constants& current,double now,
        const std::optional<std::array<float,3>>& measured)
    {
        camera_motion result{};
        scene_camera checked{};
        if(!std::isfinite(now)||!reconstruct_camera(current,checked)){clear();result.cut=true;return result;}
        for(float x:current.scale_offset)if(!std::isfinite(x)){clear();result.cut=true;return result;}
        double viewport_inverse[16];
        if(!invert_clip_matrix(current.scale_offset,viewport_inverse)){clear();result.cut=true;return result;}
        if(have_&&now<=previous_time_){clear();result.cut=true;}
        if(measured)
        {
            result.measured=true;result.step=*measured;
            for(float x:result.step)if(!std::isfinite(x)){clear();result={};result.cut=true;return result;}
        }
        if(have_)
        {
            double c[16],p[16];float cf[16];
            for(int r=0;r<4;r++)for(int j=0;j<4;j++)
            {c[r*4+j]=cf[r*4+j]=current.c[j*4+r];p[r*4+j]=previous_.c[j*4+r];}
            const double lc=std::sqrt(sc_dot3(c+12,c+12)),lp=std::sqrt(sc_dot3(p+12,p+12));
            const double cosine=std::clamp(sc_dot3(c+12,p+12)/(lc*lp),-1.0,1.0);
            // A multi-batch gap's measured translation is not one frame's step.
            const auto& step=(result.measured&&!gap_)?result.step:prediction_;
            double length=0;for(float x:step)length+=double(x)*x;
            result.degrees=static_cast<float>(std::acos(cosine)*57.29578);
            result.distance=static_cast<float>(std::sqrt(length));
            const double delta=now-previous_time_;
            const int rate=delta*60<1.5?1:delta*60<2.5?2:3;
            int widened=0;
            result.cut=camera_cut(cosine,result.distance,prior_degrees_,prior_distance_,rate,&widened)!=0;
            result.widened=widened!=0;
            // Guest c0-c3 precede the renderer viewport transform. The velocity
            // image is indexed in D3D clip/UV space, so compose BOTH viewports.
            double previous_clip[16]{};
            for(int r=0;r<4;r++)for(int j=0;j<4;j++)
            {
                double current_value=0;
                for(int k=0;k<4;k++)
                {
                    current_value+=current.scale_offset[r*4+k]*c[k*4+j];
                    previous_clip[r*4+j]+=previous_.scale_offset[r*4+k]*p[k*4+j];
                }
                cf[r*4+j]=static_cast<float>(current_value);
                if(!std::isfinite(cf[r*4+j]))result.cut=true;
            }
            std::copy(previous_clip,previous_clip+16,p);
            double inverse[16];
            if(!result.cut&&!invert_clip_matrix(cf,inverse))result.cut=true;
            if(!result.cut)
            {
                for(int r=0;r<4;r++)p[r*4+3]+=p[r*4]*step[0]+p[r*4+1]*step[1]+p[r*4+2]*step[2];
                result.reproject=true;
                for(int r=0;r<4;r++)for(int j=0;j<4;j++)
                {
                    double value=0;for(int k=0;k<4;k++)value+=p[r*4+k]*inverse[k*4+j];
                    auto& output=result.previous_clip_from_current[r*4+j];output=static_cast<float>(value);
                    if(!std::isfinite(output))result.reproject=false;
                }
                if(!result.reproject)result.previous_clip_from_current={};
            }
        }
        prior_degrees_=result.cut?0:result.degrees;prior_distance_=result.cut?0:result.distance;
        prediction_=(result.cut||gap_||!result.measured)?std::array<float,3>{}:result.step;
        previous_=current;previous_time_=now;have_=true;gap_=false;
        return result;
    }
};
}
