// Adapted from ps3recomp rsxc_mblur.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
inline constexpr char rsx_mblur_src[]=R"MBLUR(Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);
Texture2D<float4> t3 : register(t3);
SamplerState pt : register(s0);
cbuffer K : register(b0) { float4 m0, m1, m2, m3; float4 sz; float4 tl; float4 o0; float4 o1; };
float4 vs_main(uint id : SV_VertexID) : SV_Position
{
    const float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float2 vel_px(int2 p)
{
    float2 v = t2.Load(int3(p, 0)).xy;
    if (v.x > 1000.0) {
        if (tl.x < 0.5) return float2(0.0, 0.0);
        const float2 uv = (float2(p) + 0.5) / sz.xy;
        const float4 c = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 1.0, 1.0);
        const float4 l = float4(dot(m0, c), dot(m1, c), dot(m2, c), dot(m3, c));
        v = l.w > 1e-6 ? (c.xy - l.xy / l.w) * float2(0.5, -0.5) : float2(0.0, 0.0);
    }
    if (any(isnan(v)) || any(isinf(v))) return float2(0.0, 0.0);
    const float2 b = v * sz.xy * sz.w;
    const float n = length(b);
    return (n > sz.z && n > 0.0) ? b * (sz.z / n) : b;
}
float4 ps_row(float4 pos : SV_Position) : SV_Target
{
    const int k = int(sz.z);
    const int2 p = int2(pos.xy);
    const int o = p.x * k, hi = int(sz.x) - 1;
    float2 best = float2(0.0, 0.0);
    float bl = 0.0;
    [loop] for (int x = 0; x < k; x++) {
        const float2 v = vel_px(int2(min(o + x, hi), p.y));
        const float l = dot(v, v);
        if (l > bl) { bl = l; best = v; }
    }
    return float4(best, 0.0, 1.0);
}
float4 ps_tile(float4 pos : SV_Position) : SV_Target
{
    const int k = int(sz.z);
    const int2 p = int2(pos.xy);
    const int o = p.y * k, hi = int(sz.y) - 1;
    float2 best = float2(0.0, 0.0);
    float bl = 0.0;
    [loop] for (int y = 0; y < k; y++) {
        const float2 v = t3.Load(int3(p.x, min(o + y, hi), 0)).xy;
        const float l = dot(v, v);
        if (l > bl) { bl = l; best = v; }
    }
    return float4(best, 0.0, 1.0);
}
float4 ps_nbr(float4 pos : SV_Position) : SV_Target
{
    const int2 p = int2(pos.xy);
    const int2 hi = int2(tl.yz) - 1;
    float2 best = float2(0.0, 0.0);
    float bl = 0.0;
    [unroll] for (int y = -1; y <= 1; y++)
        [unroll] for (int x = -1; x <= 1; x++) {
            const float2 v = t3.Load(int3(clamp(p + int2(x, y), int2(0, 0), hi), 0)).xy;
            const float l = dot(v, v);
            if (l > bl) { bl = l; best = v; }
        }
    return float4(best, 0.0, 1.0);
}
float lin_z(int2 p)
{
    if (o0.x < 0.5) return 1.0;
    float d=t1.Load(int3(p,0)).x; if(!isfinite(d)||d<0||d>1)return 60000.0; return 1.0/max(1.0-d,1e-5);
}
float cone(float d, float l) { return saturate(1.0 - d / max(l, 0.5)); }
float cyl(float d, float l) { const float m = max(l, 0.5); return 1.0 - smoothstep(0.95 * m, 1.05 * m, d); }
float4 ps_gather(float4 pos : SV_Position) : SV_Target
{
    const int2 p = int2(pos.xy);
    const float4 cx = t0.Load(int3(p, 0));
    const int2 tp = min(p / int(sz.z), int2(tl.yz) - 1);
    const float2 vn = t3.Load(int3(tp, 0)).xy;
    const float ln = length(vn);
    if (ln < 0.5) return cx;
    const float lx = length(vel_px(p));
    const float zx = lin_z(p);
    const float ext = 0.05 * zx;
    const float j = frac(52.9829189 * frac(dot(pos.xy + tl.w * float2(5.588, 3.0), float2(0.06711056, 0.00583715)))) - 0.5;
    const int2 hi = int2(sz.xy) - 1;
    float w = 4.0 / 17.0 * 4.0;
    float3 sum = cx.rgb * w;
    [unroll] for (int i = 0; i < 16; i++) {
        const float t = lerp(-1.0, 1.0, (float(i) + 0.5 + j) / 16.0);
        const int2 q = clamp(int2(floor(pos.xy + vn * t)), int2(0, 0), hi);
        const float d = abs(t) * ln;
        const float ly = length(vel_px(q));
        const float zy = lin_z(q);
        const float front = saturate(1.0 - (zy - zx) / ext);
        const float back = saturate(1.0 - (zx - zy) / ext);
        const float a = front * cone(d, ly) + back * cone(d, lx) + cyl(d, ly) * cyl(d, lx) * 2.0;
        w += a;
        sum += t0.Load(int3(q, 0)).rgb * a;
    }
    return float4(sum / w, cx.a);
}
)MBLUR";
