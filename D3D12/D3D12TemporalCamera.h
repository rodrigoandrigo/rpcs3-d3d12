// Adapted from ps3recomp rsxc_scene.inc and rsxc_mv.inc (MIT).
// Copyright (c) 2026 Ned Heller / sp00nznet. See ps3recomp-LICENSE.txt.
#pragma once
#include <cmath>
#include <cstring>

namespace d3d12::temporal
{
using std::sqrt;
using std::fabs;
using std::memcpy;
// Guest c0-c3, column-major, plus the actual viewport depth transform.
// The caller must establish that this program uses c0-c3 as a camera.
// Recognition is a candidate test; it cannot establish shader semantics.
struct alignas(16) camera_constants { float c[16]{}; float zs = 1.0f, zo = 0.0f;
    // Row-major column operator, exactly the CPU bytes used by mul(clip, scaleOffsetMat).
    float scale_offset[16]{1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1}; };
struct scene_camera
{
    float fx{}, fy{}, cx{}, cy{};
    float zk[2]{};
    float znear{}, zfar{}; // zfar == 0 means unbounded.
    float pos[3]{}, fwd[3]{};
    float m[16]{}, mi[16]{}, c[16]{};
};
inline double sc_dot3(const double* a, const double* b)
{ return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; }
inline bool invert_clip_matrix(const float* a, double* r)
{
    double m[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++) m[i][j] = j < 4 ? (double)a[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int i = c + 1; i < 4; i++) if (fabs(m[i][c]) > fabs(m[p][c])) p = i;
        if (fabs(m[p][c]) < 1e-12) return 0;
        if (p != c) for (int j = 0; j < 8; j++) { const double t = m[c][j]; m[c][j] = m[p][j]; m[p][j] = t; }
        const double iv = 1.0 / m[c][c];
        for (int j = 0; j < 8; j++) m[c][j] *= iv;
        for (int i = 0; i < 4; i++) {
            if (i == c || m[i][c] == 0.0) continue;
            const double f = m[i][c];
            for (int j = 0; j < 8; j++) m[i][j] -= f * m[c][j];
        }
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) r[i * 4 + j] = m[i][4 + j];
    return 1;
}

inline bool reconstruct_camera(const camera_constants& input, scene_camera& output)
{
    // Validate before any arithmetic and commit only a complete result.
    for (float x : input.c) if (!std::isfinite(x)) return false;
    if (!std::isfinite(input.zs) || !std::isfinite(input.zo) || input.zs == 0.0f) return false;
    scene_camera candidate{};
    const camera_constants* rec = &input;
    scene_camera* sc = &candidate;
    const float* c = rec->c;
    double M[4][4];
    for (int r = 0; r < 4; r++)
        for (int j = 0; j < 4; j++) M[r][j] = c[j * 4 + r];
    const double* f = M[3];
    const double lf = sqrt(sc_dot3(f, f));
    if (!(fabs(lf - 1.0) <= 0.02)) return 0;
    /* rows 0 and 1, less their part along the forward (the centre's offset) */
    double e[2][3], o[2], l[2];
    for (int r = 0; r < 2; r++) {
        o[r] = sc_dot3(M[r], f) / (lf * lf);
        for (int k = 0; k < 3; k++) e[r][k] = M[r][k] - o[r] * f[k];
        l[r] = sqrt(sc_dot3(e[r], e[r]));
        if (!(l[r] > 1e-3) || !(fabs(o[r]) < 0.5)) return 0;
    }
    if (fabs(sc_dot3(e[0], e[1])) > 0.02 * l[0] * l[1]) return 0;
    const double shape = l[1] / l[0];
    if (!(shape > 0.25 && shape < 4.0)) return 0;
    /* row 2 = a x row 3, less b in w */
    const double a = sc_dot3(M[2], f) / (lf * lf);
    double res[3];
    for (int k = 0; k < 3; k++) res[k] = M[2][k] - a * f[k];
    if (!(a > 0.0) || sqrt(sc_dot3(res, res)) > 0.02 * a) return 0;
    const double b = a * M[3][3] - M[2][3];
    if (!(b > 0.0)) return 0;
    const double zs = rec->zs, zo = rec->zo;
    const double k0 = b * zs, k1 = a * zs + zo;
    const double zn = k0 / k1;
    if (!(zn > 1e-4 && zn < 100.0)) return 0;
    const double fd = k1 - 1.0;   /* the far plane's: none (at infinity) when stored depth 1 is never reached */
    double zf = 0.0;
    if (fabs(fd) > 1e-7 * fabs(k1) && k0 / fd > zn) zf = k0 / fd;
    /* the place: rows 0, 1 and 3 give 0 there */
    const double A[3][3] = {{M[0][0], M[0][1], M[0][2]}, {M[1][0], M[1][1], M[1][2]}, {M[3][0], M[3][1], M[3][2]}};
    const double bv[3] = {-M[0][3], -M[1][3], -M[3][3]};
    const double det = A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1])
                     - A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0])
                     + A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    if (fabs(det) < 1e-12) return 0;
    double P[3];
    for (int k = 0; k < 3; k++) {
        double T[3][3];
        memcpy(T, A, sizeof T);
        for (int r = 0; r < 3; r++) T[r][k] = bv[r];
        P[k] = (T[0][0] * (T[1][1] * T[2][2] - T[1][2] * T[2][1])
              - T[0][1] * (T[1][0] * T[2][2] - T[1][2] * T[2][0])
              + T[0][2] * (T[1][0] * T[2][1] - T[1][1] * T[2][0])) / det;
    }
    float mf[16];
    for (int r = 0; r < 4; r++)
        for (int j = 0; j < 4; j++) mf[r * 4 + j] = (float)M[r][j];
    double Mi[16];
    if (!invert_clip_matrix(mf, Mi)) return 0;
    memcpy(sc->m, mf, sizeof mf);
    memcpy(sc->c, rec->c, sizeof sc->c);
    /* Mi x S, S taking (x, y, d, 1) to (x, y, (d - zo) / zs, 1) */
    for (int r = 0; r < 4; r++) {
        sc->mi[r * 4 + 0] = (float)Mi[r * 4 + 0];
        sc->mi[r * 4 + 1] = (float)Mi[r * 4 + 1];
        sc->mi[r * 4 + 2] = (float)(Mi[r * 4 + 2] / zs);
        sc->mi[r * 4 + 3] = (float)(Mi[r * 4 + 3] - Mi[r * 4 + 2] * zo / zs);
    }
    sc->fx = (float)l[0]; sc->fy = (float)l[1];
    sc->cx = (float)o[0]; sc->cy = (float)o[1];
    sc->zk[0] = (float)k0; sc->zk[1] = (float)k1;
    sc->znear = (float)zn; sc->zfar = (float)zf;
    for (int k = 0; k < 3; k++) { sc->pos[k] = (float)P[k]; sc->fwd[k] = (float)(f[k] / lf); }
    for (float x : sc->mi) if (!std::isfinite(x)) return false;
    for (float x : sc->pos) if (!std::isfinite(x)) return false;
    if (!std::isfinite(sc->znear) || !std::isfinite(sc->zfar) ||
        !std::isfinite(sc->zk[0]) || !std::isfinite(sc->zk[1])) return false;
    output = candidate;
    return true;
}

}
