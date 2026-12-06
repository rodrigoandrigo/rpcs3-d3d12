/*
 * ps3recomp rsxcore - HDR10's encode (rsxc_hdr.inc, "HDR10 instead of scRGB"):
 * the HLSL the HDR blit ends with when the swap chain is HDR10, and the same
 * maths in C for the tests (libs/video/tests/test_rsx_hdr_pq.c).
 *
 * From scRGB (linear BT.709, 1.0 = `unit` nits: 80 on Windows): BT.709 to
 * BT.2020 by BT.2087's matrix, nits over 10000, the ST 2084 (PQ) curve. The
 * blit adds a dither of half a 10-bit step (interleaved gradient noise on the
 * pixel) before the R10G10B10A2 target rounds it; the C side has none.
 */
#ifndef RSXC_HDR_PQ_H
#define RSXC_HDR_PQ_H

#include <math.h>

/* ST 2084's constants. */
#define HDR_PQ_M1 0.1593017578125   /* 2610 / 16384 */
#define HDR_PQ_M2 78.84375          /* 2523 / 4096 x 128 */
#define HDR_PQ_C1 0.8359375         /* 3424 / 4096 */
#define HDR_PQ_C2 18.8515625        /* 2413 / 4096 x 32 */
#define HDR_PQ_C3 18.6875           /* 2392 / 4096 x 32 */

/* BT.2087's BT.709 to BT.2020 matrix (linear light), by rows. */
static const float hdr_pq_m709_2020[9] = {
    0.6274040f, 0.3292820f, 0.0433136f,
    0.0690970f, 0.9195400f, 0.0113612f,
    0.0163916f, 0.0880132f, 0.8955950f,
};

#define HDR_PQ_HLSL \
    "// scRGB (1.0 = unit nits) to HDR10: BT.709 to BT.2020 (BT.2087), nits over 10000, the ST 2084\n" \
    "// curve, and a dither of half a 10-bit step (interleaved gradient noise on the pixel).\n" \
    "float3 hw_pq_encode(float3 l, float unit, float2 pos) {\n" \
    "    float3x3 m = float3x3(0.6274040, 0.3292820, 0.0433136,\n" \
    "                          0.0690970, 0.9195400, 0.0113612,\n" \
    "                          0.0163916, 0.0880132, 0.8955950);\n" \
    "    float3 y = saturate(mul(m, l) * (unit / 10000.0));\n" \
    "    float3 p = pow(y, 0.1593017578125);\n" \
    "    float3 e = pow((0.8359375 + 18.8515625 * p) / (1.0 + 18.6875 * p), 78.84375);\n" \
    "    float d = frac(52.9829189 * frac(dot(pos, float2(0.06711056, 0.00583715)))) - 0.5;\n" \
    "    return saturate(e + d / 1023.0);\n" \
    "}\n"

/* One channel's PQ code (0..1) for a luminance in nits; and back. */
static inline double hdr_pq_of_nits(double nits)
{
    double y = nits / 10000.0;
    if (y < 0.0) y = 0.0;
    if (y > 1.0) y = 1.0;
    const double p = pow(y, HDR_PQ_M1);
    return pow((HDR_PQ_C1 + HDR_PQ_C2 * p) / (1.0 + HDR_PQ_C3 * p), HDR_PQ_M2);
}
static inline double hdr_pq_to_nits(double e)
{
    if (e <= 0.0) return 0.0;
    const double p = pow(e, 1.0 / HDR_PQ_M2);
    double n = p - HDR_PQ_C1;
    if (n < 0.0) n = 0.0;
    return 10000.0 * pow(n / (HDR_PQ_C2 - HDR_PQ_C3 * p), 1.0 / HDR_PQ_M1);
}

/* BT.2020 back to BT.709 (the inverse of hdr_pq_m709_2020), by rows. */
static const float hdr_pq_m2020_709[9] = {
     1.6604910f, -0.5876411f, -0.0728499f,
    -0.1245505f,  1.1328999f, -0.0083494f,
    -0.0181508f, -0.1005789f,  1.1187297f,
};

/* The blit's encode without the dither: scRGB rgb (1.0 = unit nits) to PQ codes. */
static inline void hdr_pq_encode(const float l[3], float unit, float out[3])
{
    for (int i = 0; i < 3; i++) {
        const double v = (double)hdr_pq_m709_2020[3 * i] * l[0] + (double)hdr_pq_m709_2020[3 * i + 1] * l[1] +
                         (double)hdr_pq_m709_2020[3 * i + 2] * l[2];
        out[i] = (float)hdr_pq_of_nits(v * unit);
    }
}

/* And back: PQ codes (0..1) to scRGB rgb (1.0 = unit nits; RSX_HDR_SNAP's summary and the tests). */
static inline void hdr_pq_decode(const float e[3], float unit, float out[3])
{
    double n[3];
    for (int i = 0; i < 3; i++) n[i] = hdr_pq_to_nits(e[i]);
    for (int i = 0; i < 3; i++)
        out[i] = (float)(((double)hdr_pq_m2020_709[3 * i] * n[0] + (double)hdr_pq_m2020_709[3 * i + 1] * n[1] +
                          (double)hdr_pq_m2020_709[3 * i + 2] * n[2]) / unit);
}

#endif
