#pragma once
// Spatial color kernel adapted from ps3recomp rsxcore/rsxc_sharp.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ../ps3recomp-LICENSE.txt.
// This final-frame variant has no scene depth/projection or pre-HUD split.
// It retains the two-radius blur, contrast adaptation, grain rejection and
// neighborhood clamp, without inventing depth attenuation inputs.
static const char rsx_sharpen_ps[] =
 "Texture2D<float4> src:register(t0);"
 "cbuffer K:register(b0){float2 reciprocal;float2 size;float amount;float3 pad;}"
 "float3 tap(int2 p){return src.Load(int3(clamp(p,int2(0,0),int2(size)-1),0)).rgb;}"
 "float4 main(float4 pos:SV_Position):SV_Target{int2 p=int2(pos.xy);"
 "float3 e=tap(p),b=tap(p+int2(0,-1)),d=tap(p+int2(-1,0)),f=tap(p+int2(1,0)),h=tap(p+int2(0,1));"
 "float3 avg4=.25*(b+d+f+h);float3 avgw=.25*(tap(p+int2(0,-2))+tap(p+int2(-2,0))+tap(p+int2(2,0))+tap(p+int2(0,2)));"
 "float3 avg=lerp(avg4,avgw,.5);float3 lw=float3(.25,.5,.25);"
 "float lb=dot(b,lw),ld=dot(d,lw),lf=dot(f,lw),lh=dot(h,lw),le=dot(e,lw);"
 "float rng=max(max(max(lb,ld),max(lf,lh)),le)-min(min(min(lb,ld),min(lf,lh)),le);"
 "float adapt=1.-.2*saturate(rng*2.5);float gain=amount*adapt*smoothstep(.002,.008,abs(le-dot(avg,lw)));"
 "float3 lo=min(min(min(b,d),min(f,h)),e),hi=max(max(max(b,d),max(f,h)),e);"
 "float3 full=clamp(e+6.*(e-avg),lo,hi);return float4(saturate(lerp(e,full,saturate(gain))),1.);}";
