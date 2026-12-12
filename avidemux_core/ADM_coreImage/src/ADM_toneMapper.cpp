/***************************************************************************
    \file ADM_toneMapper.cpp
    \brief HDR (PQ / HLG) to SDR (BT.709 / BT.1886) tone mapping

    CPU port of the color mapping pipeline of mpv's "gpu-next" renderer,
    i.e. libplacebo (src/shaders/colorspace.c, src/tone_mapping.c,
    src/gamut_mapping.c, src/dither.c, LGPL-2.1+), with its default settings:

    - source luminance from HDR10 / HDR10+ / Dolby Vision metadata, filled in
      by dynamic peak detection (temporal smoothing, scene change detection)
    - tone curve (spline by default) applied per LMS cone in the PQ domain,
      blended with a hue preserving maxRGB gain by the "film response"
    - dynamic tone mapping target with exposure for very bright scenes
    - mastering peak soft clip
    - perceptual gamut mapping in IPT, baked into a 3D LUT over (I, C, h)
    - BT.1886 output, blue noise dithering to 8 bit

    Everything that is a per-pixel function of the input R'G'B' is baked into
    a 3D LUT, rebuilt whenever the frame parameters change. Peak detection
    measures every pixel of the current frame before it is mapped.

    Quality levels (speed trade-offs, ADM_HDR_QUALITY):
    - High: the above with a 65^3 LUT, Lanczos chroma upsampling, peak
      detection from R'G'B', 4:4:4 output chroma filtered down to 4:2:0
    - Balanced: 25^3 LUT, bilinear chroma, output chroma taken at the 4:2:0 sites
    - Fast preview: one 17^3 LUT from source Y'CbCr to target Y'CbCr in
      integer arithmetic, peak detection from the source luma (a table per
      source code), no chroma upsampling (4:2:0 blocks)
 ***************************************************************************/

/***************************************************************************
    copyright            : (C) 2007 by mean
    email                : fixounet@free.fr
    copyright            : (C) 2021-2026 the Avidemux developers

    Contains code ported from libplacebo (https://code.videolan.org/videolan/libplacebo):
    src/tone_mapping.c, src/gamut_mapping.c, src/colorspace.c,
    src/shaders/colorspace.c, src/dither.c
        Copyright (C) the libplacebo authors (Niklas Haas and contributors)
    The blue noise generator (from src/dither.c, originally from mpv):
        Copyright (C) 2013 Wessel Dankers <wsl@fruit.je>

    libplacebo is licensed under the GNU Lesser General Public License,
    version 2.1 or (at your option) any later version. As permitted by
    section 3 of the LGPL v2.1, the ported code is distributed here under
    the terms of the GNU General Public License, version 2 or later.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#include "ADM_toneMapper.h"
#include "ADM_colorspace.h"
#include "ADM_cpuCap.h"
#include "ADM_cpuSIMD.h"
#include "ADM_default.h"
#include "ADM_image.h"
#include "prefs.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>

#ifdef ADM_TONEMAPPER_PROFILE // timing of the stages, for development only
#include <chrono>
#define TM_PROF_START                                                                                                  \
    auto tmProfT0 = std::chrono::steady_clock::now();                                                                  \
    auto tmProfT = tmProfT0;
#define TM_PROF(name)                                                                                                  \
    {                                                                                                                  \
        auto n = std::chrono::steady_clock::now();                                                                     \
        printf("  [tm] %-12s %7.1f ms\n", name, std::chrono::duration<double, std::milli>(n - tmProfT).count());       \
        tmProfT = n;                                                                                                   \
    }
#else
#define TM_PROF_START
#define TM_PROF(name)
#endif

extern "C"
{
#include "libavutil/avutil.h"
#include "libavutil/frame.h"
#include "libavutil/pixdesc.h"
#include "libswscale/swscale.h"
}

/// Can the SIMD paths be used? Evaluated once per frame, honors the CPU caps preferences.
/// The SIMD code is x86 (SSE2) only, other CPUs use the plain C paths.
static bool toneMapperUseSimd(void)
{
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
    return CpuCaps::hasSSE2() != 0;
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
    return false;
}

//*****************************************************************************
// Configuration
//*****************************************************************************

uint32_t ADMToneMapperConfig::method = DEFAULT_TONEMAPPING_HDR;
uint32_t ADMToneMapperConfig::gamut = DEFAULT_GAMUT_MAPPING_HDR;
bool ADMToneMapperConfig::peakDetection = DEFAULT_PEAK_DETECTION_HDR;
float ADMToneMapperConfig::peakPercentile = DEFAULT_PEAK_PERCENTILE_HDR;
float ADMToneMapperConfig::filmStrength = DEFAULT_FILM_STRENGTH_HDR;
uint32_t ADMToneMapperConfig::quality = DEFAULT_QUALITY_HDR;

ADMToneMapperConfig::ADMToneMapperConfig(bool init)
{
    if (!init)
        return;

    if (!prefs->get(HDR_TONE_MAPPING, &method) || method >= ADM_HDR_TONEMAP_NB)
        method = DEFAULT_TONEMAPPING_HDR;
    if (!prefs->get(HDR_GAMUT_MAPPING, &gamut) || gamut >= ADM_HDR_GAMUT_NB)
        gamut = DEFAULT_GAMUT_MAPPING_HDR;
    if (!prefs->get(HDR_PEAK_DETECTION, &peakDetection))
        peakDetection = DEFAULT_PEAK_DETECTION_HDR;
    if (!prefs->get(HDR_QUALITY, &quality) || quality >= ADM_HDR_QUALITY_NB)
        quality = DEFAULT_QUALITY_HDR;
    peakPercentile = DEFAULT_PEAK_PERCENTILE_HDR;
    filmStrength = DEFAULT_FILM_STRENGTH_HDR;
}

void ADMToneMapperConfig::getConfig(uint32_t *toneMappingMethod, uint32_t *gamutMethod, bool *peakDetect,
                                    float *percentile, float *film, uint32_t *qual, float *targetLuminance)
{
    if (toneMappingMethod)
        *toneMappingMethod = method;
    if (gamutMethod)
        *gamutMethod = gamut;
    if (peakDetect)
        *peakDetect = peakDetection;
    if (percentile)
        *percentile = peakPercentile;
    if (film)
        *film = filmStrength;
    if (qual)
        *qual = quality;
    if (targetLuminance)
    {
        float lum;
        if (!prefs->get(HDR_TARGET_PEAK, &lum) || !(lum >= 1.0f))
            lum = DEFAULT_TARGET_LUMINANCE_HDR;
        *targetLuminance = lum;
    }
}

void ADMToneMapperConfig::setConfig(uint32_t toneMappingMethod, uint32_t gamutMethod, bool peakDetect, float percentile,
                                    float film, uint32_t qual)
{
    method = (toneMappingMethod < ADM_HDR_TONEMAP_NB) ? toneMappingMethod : (uint32_t)DEFAULT_TONEMAPPING_HDR;
    gamut = (gamutMethod < ADM_HDR_GAMUT_NB) ? gamutMethod : (uint32_t)DEFAULT_GAMUT_MAPPING_HDR;
    peakDetection = peakDetect;
    // like libplacebo: values outside of ]0,100[ disable the histogram, i.e. use the frame maximum
    peakPercentile = (percentile > 0.0f && percentile <= 100.0f) ? percentile : 100.0f;
    filmStrength = (film >= 0.0f && film <= 2.0f) ? film : DEFAULT_FILM_STRENGTH_HDR;
    quality = (qual < ADM_HDR_QUALITY_NB) ? qual : (uint32_t)DEFAULT_QUALITY_HDR;
}

//*****************************************************************************
// Color science helpers (ported from libplacebo src/colorspace.c)
//*****************************************************************************
namespace
{

const float SDR_WHITE = 203.0f;     // PL_COLOR_SDR_WHITE
const float SDR_CONTRAST = 1000.0f; // PL_COLOR_SDR_CONTRAST
const float HDR_BLACK = 1e-6f;      // PL_COLOR_HDR_BLACK
const float HLG_PEAK = 1000.0f;     // PL_COLOR_HLG_PEAK
const float HLG_REF = 1000.0f / SDR_WHITE;

const float PQ_M1 = 2610. / 4096 * 1. / 4, PQ_M2 = 2523. / 4096 * 128, PQ_C1 = 3424. / 4096, PQ_C2 = 2413. / 4096 * 32,
            PQ_C3 = 2392. / 4096 * 32;

const float HLG_A = 0.17883277f, HLG_B = 0.28466892f, HLG_C = 0.55991073f;

// fminf/fmaxf are library calls unless NaN handling is disabled, these compile to minss/maxss
inline float fmax2(float a, float b)
{
    return a > b ? a : b;
}
inline float fmin2(float a, float b)
{
    return a < b ? a : b;
}
inline float clampf(float x, float lo, float hi)
{
    return fmin2(fmax2(x, lo), hi);
}
inline float mixf(float a, float b, float t)
{
    return a + (b - a) * t;
}
inline float max3f(float a, float b, float c)
{
    return fmax2(a, fmax2(b, c));
}
inline float min3f(float a, float b, float c)
{
    return fmin2(a, fmin2(b, c));
}

inline float smoothstepf(float edge0, float edge1, float x)
{
    if (edge0 == edge1)
        return x >= edge0;
    x = (x - edge0) / (edge1 - edge0);
    x = clampf(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

// SMPTE ST 2084, [0,1] relative to 10000 nits
inline float pq_eotf(float x)
{
    x = powf(clampf(x, 0.0f, 1.0f), 1.0f / PQ_M2);
    x = fmax2(x - PQ_C1, 0.0f) / (PQ_C2 - PQ_C3 * x);
    return powf(x, 1.0f / PQ_M1);
}

inline float pq_eotf_inv(float x)
{
    x = powf(fmax2(x, 0.0f), PQ_M1);
    x = (PQ_C1 + PQ_C2 * x) / (1.0f + PQ_C3 * x);
    return powf(x, PQ_M2);
}

inline float hlg_oetf_inv(float x)
{
    return (0.5f < x) ? expf((x - HLG_C) * (1.0f / HLG_A)) + HLG_B : 4.0f * x * x;
}

//------------------------------------------------------------------------------
// Fast versions of the transfer functions for the per pixel / per LUT node work.
// Tabulated with linear interpolation; inputs outside of the table use the exact
// function. Errors are around 1e-6 (relative), far below the 8 bit output step.
//------------------------------------------------------------------------------
enum
{
    FAST_LUT_BITS = 12,
    FAST_LUT_SIZE = 1 << FAST_LUT_BITS
};
float fastPqEotfLut[FAST_LUT_SIZE + 2]; // x: PQ [0,1]
float fastPqInvLut[FAST_LUT_SIZE + 2];  // index: x^(1/4), x linear [0,1]
float fastPow24Lut[FAST_LUT_SIZE + 2];  // index: x^(1/4), value x^(1/2.4)

void initFastLuts(void)
{
    for (int i = 0; i <= FAST_LUT_SIZE; i++)
    {
        double t = (double)i / FAST_LUT_SIZE;
        double x = t * t * t * t;
        fastPqEotfLut[i] = pq_eotf((float)t);
        double q = pow(x, (double)PQ_M1);
        q = (PQ_C1 + PQ_C2 * q) / (1.0 + PQ_C3 * q);
        fastPqInvLut[i] = (float)pow(q, (double)PQ_M2);
        fastPow24Lut[i] = (float)pow(x, 1.0 / 2.4);
    }
    fastPqEotfLut[FAST_LUT_SIZE + 1] = fastPqEotfLut[FAST_LUT_SIZE];
    fastPqInvLut[FAST_LUT_SIZE + 1] = fastPqInvLut[FAST_LUT_SIZE];
    fastPow24Lut[FAST_LUT_SIZE + 1] = fastPow24Lut[FAST_LUT_SIZE];
}

inline float lutLerp(const float *lut, float t) // t in [0,1]
{
    float f = t * FAST_LUT_SIZE;
    int i = (int)f;
    return lut[i] + (lut[i + 1] - lut[i]) * (f - i);
}

/// PQ -> linear (10000 nits = 1), clamped to [0,1] like pq_eotf()
inline float fast_pq_eotf(float x)
{
    return lutLerp(fastPqEotfLut, clampf(x, 0.0f, 1.0f));
}

/// linear (10000 nits = 1) -> PQ
inline float fast_pq_eotf_inv(float x)
{
    if (x <= 0.0f)
        return fastPqInvLut[0];
    if (x > 1.0f)
        return pq_eotf_inv(x);
    return lutLerp(fastPqInvLut, sqrtf(sqrtf(x)));
}

/// linear (10000 nits = 1) -> PQ, for x in [0,1], table indexed by the float bits
/// (8 mantissa bits per octave, 2^-32 .. 1), no sqrt: used by the peak detection
enum
{
    LOGPQ_MANT_BITS = 8,
    LOGPQ_OCTAVES = 32,
    LOGPQ_SIZE = (LOGPQ_OCTAVES << LOGPQ_MANT_BITS) + 1
};
float fastPqInvLogLut[LOGPQ_SIZE + 1];

void initLogPqLut(void)
{
    for (int i = 0; i <= LOGPQ_SIZE; i++)
    {
        int oct = i >> LOGPQ_MANT_BITS, mant = i & ((1 << LOGPQ_MANT_BITS) - 1);
        double x = ldexp(1.0 + mant / (double)(1 << LOGPQ_MANT_BITS), oct - LOGPQ_OCTAVES);
        if (x > 1.0)
            x = 1.0;
        double q = pow(x, (double)PQ_M1);
        q = (PQ_C1 + PQ_C2 * q) / (1.0 + PQ_C3 * q);
        fastPqInvLogLut[i] = (float)pow(q, (double)PQ_M2);
    }
}

inline float fast_pq_eotf_inv_log(float x)
{
    const float lowest = 1.0f / 4294967296.0f; // 2^-32
    if (!(x > lowest))
        return x > 0.0f ? fastPqInvLogLut[0] : fastPqInvLut[0];
    if (x >= 1.0f)
        return fastPqInvLogLut[LOGPQ_SIZE - 1];
    union {
        float f;
        uint32_t u;
    } v;
    v.f = x;
    // exponent and top mantissa bits form the index, the remaining mantissa bits the fraction
    const int shift = 23 - LOGPQ_MANT_BITS;
    uint32_t idx = (v.u >> shift) - ((uint32_t)(127 - LOGPQ_OCTAVES) << LOGPQ_MANT_BITS);
    float frac = (float)(v.u & ((1u << shift) - 1)) * (1.0f / (1 << shift));
    return fastPqInvLogLut[idx] + (fastPqInvLogLut[idx + 1] - fastPqInvLogLut[idx]) * frac;
}

/// x^(1/2.4), odd extension for negative values
inline float fast_pow_inv24(float x)
{
    float a = fabsf(x);
    float r = (a > 1.0f) ? powf(a, 1.0f / 2.4f) : lutLerp(fastPow24Lut, sqrtf(sqrtf(a)));
    return x < 0.0f ? -r : r;
}

enum Scaling
{
    SCALE_NORM = 0,
    SCALE_SQRT,
    SCALE_NITS,
    SCALE_PQ
};

float hdr_rescale(Scaling from, Scaling to, float x)
{
    if (from == to)
        return x;
    if (!x)
        return x;
    x = fmax2(x, 0.0f);
    switch (from)
    {
    case SCALE_PQ:
        x = powf(fmin2(x, 1.0f), 1.0f / PQ_M2);
        x = fmax2(x - PQ_C1, 0.0f) / (PQ_C2 - PQ_C3 * x);
        x = powf(x, 1.0f / PQ_M1);
        x *= 10000.0f;
        // fall through
    case SCALE_NITS:
        x /= SDR_WHITE;
        // fall through
    case SCALE_NORM:
        break;
    case SCALE_SQRT:
        x *= x;
        break;
    }
    switch (to)
    {
    case SCALE_NORM:
        return x;
    case SCALE_SQRT:
        return sqrtf(x);
    case SCALE_NITS:
        return x * SDR_WHITE;
    case SCALE_PQ:
        x *= SDR_WHITE / 10000.0f;
        x = powf(x, PQ_M1);
        x = (PQ_C1 + PQ_C2 * x) / (1.0f + PQ_C3 * x);
        return powf(x, PQ_M2);
    }
    return x;
}

// Clip values below HDR_BLACK, they mean "infinite contrast"
inline float signal_black(float min, Scaling scaling)
{
    return min <= hdr_rescale(SCALE_NITS, scaling, HDR_BLACK) ? 0 : min;
}

//------------------------------------------------------------------------------
// 3x3 matrices (row major, act on column vectors). Single precision storage and
// products, double precision inversion, exactly like libplacebo: the gamut cusp
// searches are sensitive enough for this to matter.
//------------------------------------------------------------------------------
struct Mat3
{
    float m[3][3];
    inline void apply(const float *in, float *out) const
    {
        float x = in[0], y = in[1], z = in[2];
        out[0] = m[0][0] * x + m[0][1] * y + m[0][2] * z;
        out[1] = m[1][0] * x + m[1][1] * y + m[1][2] * z;
        out[2] = m[2][0] * x + m[2][1] * y + m[2][2] * z;
    }
};

const Mat3 MAT3_IDENTITY = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};

Mat3 mat3_mul(const Mat3 &a, const Mat3 &b) // a * b
{
    Mat3 r;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
    return r;
}

Mat3 mat3_invert(const Mat3 &a)
{
    double m00 = a.m[0][0], m01 = a.m[0][1], m02 = a.m[0][2], m10 = a.m[1][0], m11 = a.m[1][1], m12 = a.m[1][2],
           m20 = a.m[2][0], m21 = a.m[2][1], m22 = a.m[2][2];
    double a00 = (m11 * m22 - m21 * m12);
    double a01 = -(m01 * m22 - m21 * m02);
    double a02 = (m01 * m12 - m11 * m02);
    double a10 = -(m10 * m22 - m20 * m12);
    double a11 = (m00 * m22 - m20 * m02);
    double a12 = -(m00 * m12 - m10 * m02);
    double a20 = (m10 * m21 - m20 * m11);
    double a21 = -(m00 * m21 - m20 * m01);
    double a22 = (m00 * m11 - m10 * m01);
    double det = m00 * a00 + m10 * a01 + m20 * a02;
    if (det == 0.0)
        return MAT3_IDENTITY;
    det = 1.0 / det;
    Mat3 r = {{
        {(float)(det * a00), (float)(det * a01), (float)(det * a02)},
        {(float)(det * a10), (float)(det * a11), (float)(det * a12)},
        {(float)(det * a20), (float)(det * a21), (float)(det * a22)},
    }};
    return r;
}

//------------------------------------------------------------------------------
// Primaries
//------------------------------------------------------------------------------
struct CieXY
{
    float x, y;
};

struct Primaries
{
    CieXY red, green, blue, white;
};

const CieXY CIE_D65 = {0.3127f, 0.3290f};
const CieXY CIE_C = {0.3100f, 0.3160f};
const CieXY CIE_E = {1.0f / 3.0f, 1.0f / 3.0f};
const CieXY CIE_DCI = {0.3140f, 0.3510f};

const Primaries PRIM_BT709 = {{0.640f, 0.330f}, {0.300f, 0.600f}, {0.150f, 0.060f}, CIE_D65};
const Primaries PRIM_BT2020 = {{0.708f, 0.292f}, {0.170f, 0.797f}, {0.131f, 0.046f}, CIE_D65};
const Primaries PRIM_BT470M = {{0.670f, 0.330f}, {0.210f, 0.710f}, {0.140f, 0.080f}, CIE_C};
const Primaries PRIM_BT601_525 = {{0.630f, 0.340f}, {0.310f, 0.595f}, {0.155f, 0.070f}, CIE_D65};
const Primaries PRIM_BT601_625 = {{0.640f, 0.330f}, {0.290f, 0.600f}, {0.150f, 0.060f}, CIE_D65};
const Primaries PRIM_FILM_C = {{0.681f, 0.319f}, {0.243f, 0.692f}, {0.145f, 0.049f}, CIE_C};
const Primaries PRIM_CIE1931 = {{0.7347f, 0.2653f}, {0.2738f, 0.7174f}, {0.1666f, 0.0089f}, CIE_E};
const Primaries PRIM_DCI_P3 = {{0.680f, 0.320f}, {0.265f, 0.690f}, {0.150f, 0.060f}, CIE_DCI};
const Primaries PRIM_DISPLAY_P3 = {{0.680f, 0.320f}, {0.265f, 0.690f}, {0.150f, 0.060f}, CIE_D65};
const Primaries PRIM_EBU3213 = {{0.630f, 0.340f}, {0.295f, 0.605f}, {0.155f, 0.077f}, CIE_D65};

inline float cie_X(CieXY c)
{
    return c.x / c.y;
}
inline float cie_Z(CieXY c)
{
    return (1 - c.x - c.y) / c.y;
}

bool cie_xy_equal(CieXY a, CieXY b)
{
    return a.x == b.x && a.y == b.y;
}

bool primaries_equal(const Primaries &a, const Primaries &b)
{
    return cie_xy_equal(a.red, b.red) && cie_xy_equal(a.green, b.green) && cie_xy_equal(a.blue, b.blue) &&
           cie_xy_equal(a.white, b.white);
}

float test_point_line(CieXY p, CieXY a, CieXY b)
{
    return (p.x - b.x) * (a.y - b.y) - (a.x - b.x) * (p.y - b.y);
}

bool test_point_gamut(CieXY point, const Primaries &prim)
{
    float d1 = test_point_line(point, prim.red, prim.green), d2 = test_point_line(point, prim.green, prim.blue),
          d3 = test_point_line(point, prim.blue, prim.red);
    bool has_neg = d1 < -1e-6f || d2 < -1e-6f || d3 < -1e-6f, has_pos = d1 > 1e-6f || d2 > 1e-6f || d3 > 1e-6f;
    return !(has_neg && has_pos);
}

bool primaries_superset(const Primaries &a, const Primaries &b)
{
    return test_point_gamut(b.red, a) && test_point_gamut(b.green, a) && test_point_gamut(b.blue, a);
}

bool primaries_valid(const Primaries &prim)
{
    float d1 = test_point_line(prim.white, prim.red, prim.green),
          d2 = test_point_line(prim.white, prim.green, prim.blue),
          d3 = test_point_line(prim.white, prim.blue, prim.red);
    return (d1 > 1e-6f && d2 > 1e-6f && d3 > 1e-6f) || (d1 < -1e-6f && d2 < -1e-6f && d3 < -1e-6f);
}

inline float xy_dist2(CieXY a, CieXY b)
{
    const float dx = a.x - b.x, dy = a.y - b.y;
    return dx * dx + dy * dy;
}

bool primaries_compatible(const Primaries &a, const Primaries &b)
{
    float RR = xy_dist2(a.red, b.red), RG = xy_dist2(a.red, b.green), RB = xy_dist2(a.red, b.blue);
    float GR = xy_dist2(a.green, b.red), GG = xy_dist2(a.green, b.green), GB = xy_dist2(a.green, b.blue);
    float BR = xy_dist2(a.blue, b.red), BG = xy_dist2(a.blue, b.green), BB = xy_dist2(a.blue, b.blue);
    return RR < RG && RR < RB && GG < GR && GG < GB && BB < BR && BB < BG;
}

CieXY intersection(CieXY a, CieXY b, CieXY c, CieXY d)
{
    float det = (a.x - b.x) * (c.y - d.y) - (a.y - b.y) * (c.x - d.x);
    float t = ((a.x - c.x) * (c.y - d.y) - (a.y - c.y) * (c.x - d.x)) / det;
    CieXY r;
    r.x = t ? a.x + t * (b.x - a.x) : 0.0f;
    r.y = t ? a.y + t * (b.y - a.y) : 0.0f;
    return r;
}

CieXY clip_point(CieXY x, CieXY y, CieXY z, CieXY a, CieXY b, CieXY c)
{
    const float d1 = test_point_line(y, a, b);
    const float d2 = test_point_line(y, b, c);
    if (d1 <= 0.0f && d2 <= 0.0f)
        return y;
    else if (d1 > 0.0f && d2 > 0.0f)
        return b;
    else if (d1 > 0.0f)
        return intersection(a, b, y, z);
    else
        return intersection(x, y, b, c);
}

Primaries primaries_clip(const Primaries &src, const Primaries &dst)
{
    Primaries r;
    r.red = clip_point(src.green, src.red, src.blue, dst.green, dst.red, dst.blue);
    r.green = clip_point(src.blue, src.green, src.red, dst.blue, dst.green, dst.red);
    r.blue = clip_point(src.red, src.blue, src.green, dst.red, dst.blue, dst.green);
    r.white = src.white;
    return r;
}

Mat3 get_rgb2xyz(const Primaries &prim)
{
    Mat3 out;
    float S[3], X[4], Z[4];
    X[0] = cie_X(prim.red);
    Z[0] = cie_Z(prim.red);
    X[1] = cie_X(prim.green);
    Z[1] = cie_Z(prim.green);
    X[2] = cie_X(prim.blue);
    Z[2] = cie_Z(prim.blue);
    X[3] = cie_X(prim.white);
    Z[3] = cie_Z(prim.white);
    for (int i = 0; i < 3; i++)
    {
        out.m[0][i] = X[i];
        out.m[1][i] = 1;
        out.m[2][i] = Z[i];
    }
    out = mat3_invert(out);
    for (int i = 0; i < 3; i++)
        S[i] = out.m[i][0] * X[3] + out.m[i][1] * 1 + out.m[i][2] * Z[3];
    for (int i = 0; i < 3; i++)
    {
        out.m[0][i] = S[i] * X[i];
        out.m[1][i] = S[i] * 1;
        out.m[2][i] = S[i] * Z[i];
    }
    return out;
}

const Mat3 M_CAT16 = {{
    {0.401288, 0.650173, -0.051461},
    {-0.250268, 1.204414, 0.045854},
    {-0.002079, 0.048952, 0.953127},
}};

// mat := mat * CA(src -> dest), von Kries with the CAT16 matrix
void apply_chromatic_adaptation(CieXY src, CieXY dest, Mat3 &mat)
{
    if (fabs(src.x - dest.x) < 1e-6 && fabs(src.y - dest.y) < 1e-6)
        return;
    float C[3][2];
    for (int i = 0; i < 3; i++)
    {
        C[i][0] = M_CAT16.m[i][0] * cie_X(src) + M_CAT16.m[i][1] * 1 + M_CAT16.m[i][2] * cie_Z(src);
        C[i][1] = M_CAT16.m[i][0] * cie_X(dest) + M_CAT16.m[i][1] * 1 + M_CAT16.m[i][2] * cie_Z(dest);
    }
    Mat3 tmp = {{{0, 0, 0}, {0, 0, 0}, {0, 0, 0}}};
    for (int i = 0; i < 3; i++)
        tmp.m[i][i] = C[i][1] / C[i][0];
    tmp = mat3_mul(tmp, M_CAT16);
    mat = mat3_mul(mat, mat3_invert(M_CAT16));
    mat = mat3_mul(mat, tmp);
}

// Relative colorimetric linear RGB -> linear RGB
Mat3 get_color_mapping_matrix(const Primaries &src, const Primaries &dst)
{
    Mat3 xyz2rgb_d = mat3_invert(get_rgb2xyz(dst));
    apply_chromatic_adaptation(src.white, dst.white, xyz2rgb_d);
    return mat3_mul(xyz2rgb_d, get_rgb2xyz(src));
}

Mat3 get_adaptation_matrix(CieXY src, CieXY dst)
{
    Primaries csp = PRIM_BT709;
    csp.white = src;
    Mat3 rgb2xyz = get_rgb2xyz(csp);
    Mat3 xyz2rgb = mat3_invert(rgb2xyz);
    apply_chromatic_adaptation(src, dst, xyz2rgb);
    return mat3_mul(xyz2rgb, rgb2xyz);
}

Mat3 ipt_rgb2lms(const Primaries &prim)
{
    const Mat3 hpe = {{
        {0.40024, 0.70760, -0.08081},
        {-0.22630, 1.16532, 0.04570},
        {0.00000, 0.00000, 0.91822},
    }};
    const float c = 0.04f;
    Mat3 m = {{
        {1 - 2 * c, c, c},
        {c, 1 - 2 * c, c},
        {c, c, 1 - 2 * c},
    }};
    m = mat3_mul(m, hpe);
    apply_chromatic_adaptation(prim.white, CIE_D65, m);
    return mat3_mul(m, get_rgb2xyz(prim));
}

Mat3 ipt_lms2rgb(const Primaries &prim)
{
    return mat3_invert(ipt_rgb2lms(prim));
}

const float LMS2IPT[3][3] = {
    {0.4000f, 0.4000f, 0.2000f},
    {4.4550f, -4.8510f, 0.3960f},
    {0.8056f, 0.3572f, -1.1628f},
};

const float IPT2LMS[3][3] = {
    {1.0f, 0.097568930514613919f, 0.2052264331645916f},
    {1.0f, -0.11387648547314712f, 0.13321715836999806f},
    {1.0f, 0.032615109917066409f, -0.67688718306917931f},
};

void luma_coeffs(const Primaries &prim, float out[3])
{
    Mat3 m = get_rgb2xyz(prim);
    for (int i = 0; i < 3; i++)
        out[i] = m.m[1][i];
}

//------------------------------------------------------------------------------
// Color spaces and HDR metadata (pl_color_space, pl_hdr_metadata)
//------------------------------------------------------------------------------
enum Transfer
{
    TRC_BT1886 = 0,
    TRC_PQ,
    TRC_HLG
};

struct Ootf
{
    float target_luma;
    float knee_x, knee_y;
    float anchors[15];
    int num_anchors;
};

struct HdrMetadata
{
    Primaries prim;           // mastering display, all zero if unknown
    float min_luma, max_luma; // nits
    float max_cll, max_fall;  // nits
    float scene_max[3];       // nits, HDR10+ MaxSCL
    float scene_avg;          // nits, HDR10+ average maxRGB
    Ootf ootf;                // HDR10+ Bezier curve
    float max_pq_y, avg_pq_y; // PQ, CIE Y style dynamic metadata
};

struct ColorSpace
{
    Primaries primaries; // container
    Transfer transfer;
    HdrMetadata hdr;
};

enum MetadataType
{
    META_ANY = 0,
    META_NONE,
    META_HDR10,
    META_HDR10PLUS,
    META_CIE_Y
};

inline bool transfer_is_hdr(Transfer t)
{
    return t == TRC_PQ || t == TRC_HLG;
}

bool metadata_contains(const HdrMetadata &d, MetadataType type)
{
    bool has_hdr10 = d.max_luma != 0;
    bool has_hdr10plus = d.scene_avg && (d.scene_max[0] || d.scene_max[1] || d.scene_max[2]);
    bool has_cie_y = d.max_pq_y && d.avg_pq_y;
    switch (type)
    {
    case META_NONE:
        return true;
    case META_ANY:
        return has_hdr10 || has_hdr10plus || has_cie_y;
    case META_HDR10:
        return has_hdr10;
    case META_HDR10PLUS:
        return has_hdr10plus;
    case META_CIE_Y:
        return has_cie_y;
    }
    return false;
}

inline bool metadata_compat(MetadataType metadata, MetadataType compat)
{
    return metadata == META_ANY || metadata == compat;
}

void luma_from_maxrgb(const ColorSpace &csp, Scaling scaling, float *out_max, float *out_avg)
{
    const float maxscl = max3f(csp.hdr.scene_max[0], csp.hdr.scene_max[1], csp.hdr.scene_max[2]);
    if (!maxscl)
        return;
    Primaries prim = primaries_valid(csp.hdr.prim) ? csp.hdr.prim : csp.primaries;
    float coeffs[3];
    luma_coeffs(prim, coeffs);
    const float max_luma =
        coeffs[0] * csp.hdr.scene_max[0] + coeffs[1] * csp.hdr.scene_max[1] + coeffs[2] * csp.hdr.scene_max[2];
    const float coef = max_luma / maxscl;
    *out_max = hdr_rescale(SCALE_NITS, scaling, max_luma);
    *out_avg = hdr_rescale(SCALE_NITS, scaling, coef * csp.hdr.scene_avg);
}

void nominal_luma(const ColorSpace &csp, MetadataType metadata, Scaling scaling, float *out_min, float *out_max,
                  float *out_avg)
{
    float min_luma = 0, max_luma = 0, avg_luma = 0;
    if (metadata != META_NONE)
    {
        min_luma = hdr_rescale(SCALE_NITS, scaling, csp.hdr.min_luma);
        max_luma = hdr_rescale(SCALE_NITS, scaling, csp.hdr.max_luma);
        if (!max_luma && csp.hdr.max_cll)
            max_luma = hdr_rescale(SCALE_NITS, scaling, csp.hdr.max_cll);
    }
    if (metadata_compat(metadata, META_HDR10PLUS) && metadata_contains(csp.hdr, META_HDR10PLUS))
        luma_from_maxrgb(csp, scaling, &max_luma, &avg_luma);
    if (metadata_compat(metadata, META_CIE_Y) && metadata_contains(csp.hdr, META_CIE_Y))
    {
        max_luma = hdr_rescale(SCALE_PQ, scaling, csp.hdr.max_pq_y);
        avg_luma = hdr_rescale(SCALE_PQ, scaling, csp.hdr.avg_pq_y);
    }

    const float hdr_min = hdr_rescale(SCALE_NITS, scaling, HDR_BLACK);
    const float hdr_max = hdr_rescale(SCALE_PQ, scaling, 1.0f);
    max_luma = max_luma ? clampf(max_luma, hdr_min, hdr_max) : 0;
    min_luma = min_luma ? clampf(min_luma, hdr_min, hdr_max) : 0;
    if ((max_luma && min_luma >= max_luma) || min_luma >= hdr_max)
        min_luma = max_luma = 0;

    if (!max_luma)
    {
        if (csp.transfer == TRC_HLG)
            max_luma = hdr_rescale(SCALE_NITS, scaling, HLG_PEAK);
        else if (csp.transfer == TRC_PQ)
            max_luma = hdr_rescale(SCALE_NORM, scaling, 10000.0f / SDR_WHITE);
        else
            max_luma = hdr_rescale(SCALE_NORM, scaling, 1.0f);
    }
    if (!min_luma)
    {
        if (transfer_is_hdr(csp.transfer))
        {
            min_luma = hdr_min;
        }
        else
        {
            const float peak = hdr_rescale(scaling, SCALE_NITS, max_luma);
            min_luma = hdr_rescale(SCALE_NITS, scaling, peak / SDR_CONTRAST);
        }
    }
    if (avg_luma)
        avg_luma = clampf(avg_luma, min_luma, max_luma);
    if (out_min)
        *out_min = min_luma;
    if (out_max)
        *out_max = max_luma;
    if (out_avg)
        *out_avg = avg_luma;
}

void color_space_infer(ColorSpace &csp)
{
    float mn, mx;
    nominal_luma(csp, META_HDR10, SCALE_NITS, &mn, &mx, NULL);
    csp.hdr.max_luma = mx;
    if (!csp.hdr.min_luma)
        csp.hdr.min_luma = mn;
    if (!primaries_valid(csp.hdr.prim))
        csp.hdr.prim = csp.primaries;
}

//*****************************************************************************
// Tone curves (ported from libplacebo src/tone_mapping.c)
//*****************************************************************************
struct ToneConstants
{
    float knee_adaptation, knee_minimum, knee_maximum, knee_default, knee_offset;
    float slope_tuning, slope_offset, spline_contrast, spline_shoulder;
    float reinhard_contrast, linear_knee, exposure;
};

const ToneConstants TONE_CONSTANTS_DEFAULT = {0.3f, 0.1f, 0.8f, 0.4f, 1.0f, 1.5f, 0.2f, 0.5f, 0.15f, 0.5f, 0.3f, 1.0f};

struct ToneParams;
typedef void (*ToneMapFn)(float *lut, int n, const ToneParams &p);

struct ToneFunction
{
    Scaling scaling;
    ToneMapFn map;
    ToneMapFn map_inverse; // NULL if the curve can not expand
};

struct ToneParams
{
    const ToneFunction *function;
    ToneConstants constants;
    Scaling input_scaling, output_scaling;
    float input_min, input_max, input_avg;
    float output_min, output_max;
    Ootf ootf;
};

inline float rescale_in(float x, const ToneParams &p)
{
    return (x - p.input_min) / (p.input_max - p.input_min);
}
inline float rescale(float x, const ToneParams &p)
{
    return (x - p.input_min) / (p.output_max - p.output_min);
}
inline float rescale_out(float x, const ToneParams &p)
{
    return x * (p.output_max - p.output_min) + p.output_min;
}

inline float bt1886_eotf(float x, float min, float max)
{
    const float lb = powf(min, 1 / 2.4f);
    const float lw = powf(max, 1 / 2.4f);
    return powf((lw - lb) * x + lb, 2.4f);
}

inline float bt1886_oetf(float x, float min, float max)
{
    const float lb = powf(min, 1 / 2.4f);
    const float lw = powf(max, 1 / 2.4f);
    return (powf(x, 1 / 2.4f) - lb) / (lw - lb);
}

void tm_noop(float *, int, const ToneParams &)
{
}

void st2094_pick_knee(float *out_src_knee, float *out_dst_knee, const ToneParams &p)
{
    const float src_min = hdr_rescale(p.input_scaling, SCALE_PQ, p.input_min);
    const float src_max = hdr_rescale(p.input_scaling, SCALE_PQ, p.input_max);
    const float src_avg = hdr_rescale(p.input_scaling, SCALE_PQ, p.input_avg);
    const float dst_min = hdr_rescale(p.output_scaling, SCALE_PQ, p.output_min);
    const float dst_max = hdr_rescale(p.output_scaling, SCALE_PQ, p.output_max);

    const float min_knee = p.constants.knee_minimum;
    const float max_knee = p.constants.knee_maximum;
    const float def_knee = p.constants.knee_default;
    const float src_knee_min = mixf(src_min, src_max, min_knee);
    const float src_knee_max = mixf(src_min, src_max, max_knee);
    const float dst_knee_min = mixf(dst_min, dst_max, min_knee);
    const float dst_knee_max = mixf(dst_min, dst_max, max_knee);

    float src_knee = src_avg ? src_avg : mixf(src_min, src_max, def_knee);
    src_knee = clampf(src_knee, src_knee_min, src_knee_max);

    float target = (src_knee - src_min) / (src_max - src_min);
    float adapted = mixf(dst_min, dst_max, target);

    float adaptation = p.constants.knee_adaptation;
    adaptation = mixf(1.0f, adaptation, smoothstepf(dst_min, dst_knee_min, src_knee));

    float dst_knee = mixf(fmin2(src_knee, dst_knee_max), adapted, adaptation);
    dst_knee = fmax2(dst_knee, dst_knee_min);

    *out_src_knee = hdr_rescale(SCALE_PQ, p.input_scaling, src_knee);
    *out_dst_knee = hdr_rescale(SCALE_PQ, p.output_scaling, dst_knee);
}

const uint16_t BINOM[17][17] = {
    {1},
    {1, 1},
    {1, 2, 1},
    {1, 3, 3, 1},
    {1, 4, 6, 4, 1},
    {1, 5, 10, 10, 5, 1},
    {1, 6, 15, 20, 15, 6, 1},
    {1, 7, 21, 35, 35, 21, 7, 1},
    {1, 8, 28, 56, 70, 56, 28, 8, 1},
    {1, 9, 36, 84, 126, 126, 84, 36, 9, 1},
    {1, 10, 45, 120, 210, 252, 210, 120, 45, 10, 1},
    {1, 11, 55, 165, 330, 462, 462, 330, 165, 55, 11, 1},
    {1, 12, 66, 220, 495, 792, 924, 792, 495, 220, 66, 12, 1},
    {1, 13, 78, 286, 715, 1287, 1716, 1716, 1287, 715, 286, 78, 13, 1},
    {1, 14, 91, 364, 1001, 2002, 3003, 3432, 3003, 2002, 1001, 364, 91, 14, 1},
    {1, 15, 105, 455, 1365, 3003, 5005, 6435, 6435, 5005, 3003, 1365, 455, 105, 15, 1},
    {1, 16, 120, 560, 1820, 4368, 8008, 11440, 12870, 11440, 8008, 4368, 1820, 560, 120, 16, 1},
};

inline float st2094_intercept(int N, float Kx, float Ky)
{
    if (Kx <= 0 || Ky >= 1)
        return 1.0f / N;
    const float slope = Ky / Kx * (1 - Kx) / (1 - Ky);
    return fmin2(slope / N, 1.0f);
}

void tm_st2094_40(float *lut, int n, const ToneParams &p)
{
    const float D = p.output_max;
    float P[17], Kx, Ky, T;
    int N;

    if (p.ootf.num_anchors)
    {
        Kx = clampf(p.ootf.knee_x, 0, 1);
        Ky = clampf(p.ootf.knee_y, 0, 1);
        T = clampf(p.ootf.target_luma, p.input_min, p.input_max);
        N = p.ootf.num_anchors + 1;
        memcpy(P + 1, p.ootf.anchors, (N - 1) * sizeof(*P));
        P[0] = 0.0f;
        P[N] = 1.0f;
    }
    else
    {
        float src_knee, dst_knee;
        st2094_pick_knee(&src_knee, &dst_knee, p);
        Kx = src_knee / p.input_max;
        Ky = dst_knee / p.output_max;
        const float slope = Ky / Kx * (1 - Kx) / (1 - Ky);
        N = (int)ceilf(slope);
        if (N < 2)
            N = 2;
        if (N > 16)
            N = 16;
        P[0] = 0.0f;
        P[1] = st2094_intercept(N, Kx, Ky);
        for (int i = 2; i <= N; i++)
            P[i] = 1.0f;
        T = D;
    }

    if (D < T)
    {
        const float Dmin = 0.0f, u = fmax2(0.0f, (D - Dmin) / (T - Dmin));
        Kx *= u;
        Ky *= u;
        const float beta = N * Kx / (1 - Kx);
        const float Kxy = fmin2(Kx * p.input_max / D, beta / (beta + 1));
        Ky = mixf(Kxy, Ky, u);
        for (int i = 2; i <= N; i++)
            P[i] = mixf(1.0f, P[i], u);
        P[1] = mixf(st2094_intercept(N, Kx, Ky), P[1], u);
    }
    else if (D > T)
    {
        const float w = powf(1 - (D - T) / (p.input_max - T), 1.4f);
        Ky *= T / D;
        float Kxy = Kx * D / p.input_max;
        Ky = mixf(Kxy, Ky, w);
        for (int i = 2; i < N; i++)
        {
            float anchor_lin = (float)i / N;
            P[i] = mixf(anchor_lin, P[i], w);
        }
        P[1] = mixf(st2094_intercept(N, Kx, Ky), P[1], w);
    }

    for (int i = 0; i < n; i++)
    {
        float x = lut[i];
        x = bt1886_oetf(x, p.input_min, p.input_max);
        x = bt1886_eotf(x, 0.0f, 1.0f);
        if (x <= Kx && Kx)
        {
            x *= Ky / Kx;
        }
        else
        {
            const float t = (x - Kx) / (1 - Kx);
            x = 0;
            for (int k = 0; k <= N; k++)
                x += BINOM[N][k] * powf(t, k) * powf(1 - t, N - k) * P[k];
            x = Ky + (1 - Ky) * x;
        }
        x = bt1886_oetf(x, 0.0f, 1.0f);
        x = bt1886_eotf(x, p.output_min, p.output_max);
        lut[i] = x;
    }
}

void tm_st2094_10(float *lut, int n, const ToneParams &p)
{
    float src_knee, dst_knee;
    st2094_pick_knee(&src_knee, &dst_knee, p);

    const float x1 = p.input_min, x3 = p.input_max, x2 = src_knee;
    const float y1 = p.output_min, y3 = p.output_max, y2 = dst_knee;

    const float cmat[3][3] = {
        {x2 * x3 * (y2 - y3), x1 * x3 * (y3 - y1), x1 * x2 * (y1 - y2)},
        {x3 * y3 - x2 * y2, x1 * y1 - x3 * y3, x2 * y2 - x1 * y1},
        {x3 - x2, x1 - x3, x2 - x1},
    };
    float coeffs[3];
    for (int i = 0; i < 3; i++)
        coeffs[i] = cmat[i][0] * y1 + cmat[i][1] * y2 + cmat[i][2] * y3;

    const float k = 1.0 / (x3 * y3 * (x1 - x2) + x2 * y2 * (x3 - x1) + x1 * y1 * (x2 - x3));
    const float c1 = k * coeffs[0], c2 = k * coeffs[1], c3 = k * coeffs[2];
    for (int i = 0; i < n; i++)
        lut[i] = (c1 + c2 * lut[i]) / (1 + c3 * lut[i]);
}

void tm_bt2390(float *lut, int n, const ToneParams &p)
{
    const float minLum = rescale_in(p.output_min, p);
    const float maxLum = rescale_in(p.output_max, p);
    const float offset = p.constants.knee_offset;
    const float ks = (1 + offset) * maxLum - offset;
    const float bp = minLum > 0 ? fmin2(1 / minLum, 4) : 4;
    const float gain_inv = 1 + minLum / maxLum * powf(1 - maxLum, bp);
    const float gain = maxLum < 1 ? 1 / gain_inv : 1;

    for (int i = 0; i < n; i++)
    {
        float x = rescale_in(lut[i], p);
        if (ks < 1)
        {
            float tb = (x - ks) / (1 - ks);
            float tb2 = tb * tb;
            float tb3 = tb2 * tb;
            float pb = (2 * tb3 - 3 * tb2 + 1) * ks + (tb3 - 2 * tb2 + tb) * (1 - ks) + (-2 * tb3 + 3 * tb2) * maxLum;
            x = x < ks ? x : pb;
        }
        if (x < 1)
        {
            x += minLum * powf(1 - x, bp);
            x = gain * (x - minLum) + minLum;
        }
        lut[i] = x * (p.input_max - p.input_min) + p.input_min;
    }
}

void tm_bt2446a(float *lut, int n, const ToneParams &p)
{
    const float phdr = 1 + 32 * powf(p.input_max / 10000, 1 / 2.4f);
    const float psdr = 1 + 32 * powf(p.output_max / 10000, 1 / 2.4f);
    for (int i = 0; i < n; i++)
    {
        float x = powf(rescale_in(lut[i], p), 1 / 2.4f);
        x = logf(1 + (phdr - 1) * x) / logf(phdr);
        if (x <= 0.7399f)
            x = 1.0770f * x;
        else if (x < 0.9909f)
            x = (-1.1510f * x + 2.7811f) * x - 0.6302f;
        else
            x = 0.5f * x + 0.5f;
        x = (powf(psdr, x) - 1) / (psdr - 1);
        lut[i] = bt1886_eotf(x, p.output_min, p.output_max);
    }
}

void tm_bt2446a_inv(float *lut, int n, const ToneParams &p)
{
    for (int i = 0; i < n; i++)
    {
        float x = bt1886_oetf(lut[i], p.input_min, p.input_max);
        x *= 255.0;
        if (x > 70)
            x = powf(x, (2.8305e-6f * x - 7.4622e-4f) * x + 1.2528f);
        else
            x = powf(x, (1.8712e-5f * x - 2.7334e-3f) * x + 1.3141f);
        x = powf(x / 1000, 2.4f);
        lut[i] = rescale_out(x, p);
    }
}

void tm_spline(float *lut, int n, const ToneParams &p)
{
    float src_pivot, dst_pivot;
    st2094_pick_knee(&src_pivot, &dst_pivot, p);

    float slope = (dst_pivot - p.output_min) / (src_pivot - p.input_min);
    float ratio = p.input_max / p.output_max - 1.0f;
    ratio = clampf(p.constants.slope_tuning * ratio, p.constants.slope_offset, 1.0f + p.constants.slope_offset);
    slope = powf(slope, (1.0f - p.constants.spline_contrast) * ratio);

    const float in_min = p.input_min - src_pivot;
    const float in_max = p.input_max - src_pivot;
    const float out_min = p.output_min - dst_pivot;
    const float out_max = p.output_max - dst_pivot;

    const float linear = 0.9f * p.constants.spline_shoulder;
    const float xu = slope * in_max > out_max ? linear * out_max / slope : 0.0f;
    const float yu = slope * xu;

    const float Pk = (slope * in_min - out_min) / (out_min * in_min);
    const float Qk = (slope * (in_max - xu) - (out_max - yu)) / ((out_max - yu) * (in_max - xu));

    for (int i = 0; i < n; i++)
    {
        float x = lut[i] - src_pivot;
        if (x > xu)
            x = yu + slope * (x - xu) / (1.0f + Qk * (x - xu));
        else if (x > 0)
            x *= slope;
        else
            x = slope * x / (1.0f + Pk * x);
        lut[i] = x + dst_pivot;
    }
}

void tm_reinhard(float *lut, int n, const ToneParams &p)
{
    const float peak = rescale(p.input_max, p), contrast = p.constants.reinhard_contrast,
                offset = (1.0 - contrast) / contrast, scale = (peak + offset) / peak;
    for (int i = 0; i < n; i++)
    {
        float x = rescale(lut[i], p);
        x = x / (x + offset);
        x *= scale;
        lut[i] = rescale_out(x, p);
    }
}

void tm_mobius(float *lut, int n, const ToneParams &p)
{
    const float peak = rescale(p.input_max, p), j = p.constants.linear_knee;
    const float a = -j * j * (peak - 1.0f) / (j * j - 2.0f * j + peak);
    const float b = (j * j - 2.0f * j * peak + peak) / fmax2(1e-6f, peak - 1.0f);
    const float scale = (b * b + 2.0f * b * j + j * j) / (b - a);
    for (int i = 0; i < n; i++)
    {
        float x = rescale(lut[i], p);
        x = x <= j ? x : scale * (x + a) / (x + b);
        lut[i] = rescale_out(x, p);
    }
}

inline float hable(float x)
{
    const float A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;
    return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F;
}

void tm_hable(float *lut, int n, const ToneParams &p)
{
    const float peak = p.input_max / p.output_max, scale = 1.0f / hable(peak);
    for (int i = 0; i < n; i++)
    {
        float x = bt1886_oetf(lut[i], p.input_min, p.input_max);
        x = bt1886_eotf(x, 0, peak);
        x = scale * hable(x);
        x = bt1886_oetf(x, 0, 1);
        lut[i] = bt1886_eotf(x, p.output_min, p.output_max);
    }
}

void tm_gamma(float *lut, int n, const ToneParams &p)
{
    const float peak = rescale(p.input_max, p), cutoff = p.constants.linear_knee,
                gamma = logf(cutoff) / logf(cutoff / peak);
    for (int i = 0; i < n; i++)
    {
        float x = rescale(lut[i], p);
        x = x > cutoff ? powf(x / peak, gamma) : x;
        lut[i] = rescale_out(x, p);
    }
}

void tm_linear(float *lut, int n, const ToneParams &p)
{
    const float gain = p.constants.exposure;
    for (int i = 0; i < n; i++)
    {
        float x = rescale_in(lut[i], p);
        x *= gain;
        lut[i] = rescale_out(x, p);
    }
}

const ToneFunction TONE_CLIP = {SCALE_NORM, tm_noop, tm_noop};
const ToneFunction TONE_ST2094_40 = {SCALE_NITS, tm_st2094_40, NULL};
const ToneFunction TONE_ST2094_10 = {SCALE_NITS, tm_st2094_10, NULL};
const ToneFunction TONE_BT2390 = {SCALE_PQ, tm_bt2390, NULL};
const ToneFunction TONE_BT2446A = {SCALE_NITS, tm_bt2446a, tm_bt2446a_inv};
const ToneFunction TONE_SPLINE = {SCALE_PQ, tm_spline, tm_spline};
const ToneFunction TONE_REINHARD = {SCALE_NORM, tm_reinhard, NULL};
const ToneFunction TONE_MOBIUS = {SCALE_NORM, tm_mobius, NULL};
const ToneFunction TONE_HABLE = {SCALE_NORM, tm_hable, NULL};
const ToneFunction TONE_GAMMA = {SCALE_NORM, tm_gamma, NULL};
const ToneFunction TONE_LINEAR = {SCALE_PQ, tm_linear, tm_linear};
const ToneFunction TONE_LINEARLIGHT = {SCALE_NORM, tm_linear, tm_linear};

const ToneFunction *toneFunction(uint32_t method)
{
    switch (method)
    {
    case ADM_HDR_TONEMAP_BT2390:
        return &TONE_BT2390;
    case ADM_HDR_TONEMAP_BT2446A:
        return &TONE_BT2446A;
    case ADM_HDR_TONEMAP_ST2094_40:
        return &TONE_ST2094_40;
    case ADM_HDR_TONEMAP_ST2094_10:
        return &TONE_ST2094_10;
    case ADM_HDR_TONEMAP_REINHARD:
        return &TONE_REINHARD;
    case ADM_HDR_TONEMAP_MOBIUS:
        return &TONE_MOBIUS;
    case ADM_HDR_TONEMAP_HABLE:
        return &TONE_HABLE;
    case ADM_HDR_TONEMAP_GAMMA:
        return &TONE_GAMMA;
    case ADM_HDR_TONEMAP_LINEAR:
        return &TONE_LINEAR;
    case ADM_HDR_TONEMAP_LINEAR_LIGHT:
        return &TONE_LINEARLIGHT;
    case ADM_HDR_TONEMAP_CLIP:
        return &TONE_CLIP;
    case ADM_HDR_TONEMAP_SPLINE:
    default:
        return &TONE_SPLINE;
    }
}

void tone_fix_constants(ToneConstants &c)
{
    const float eps = 1e-6f;
    c.knee_adaptation = clampf(c.knee_adaptation, 0.0f, 1.0f);
    c.knee_minimum = clampf(c.knee_minimum, eps, 0.5f - eps);
    c.knee_maximum = clampf(c.knee_maximum, 0.5f + eps, 1.0f - eps);
    c.knee_default = clampf(c.knee_default, c.knee_minimum, c.knee_maximum);
    c.knee_offset = clampf(c.knee_offset, 0.5f, 2.0f);
    c.slope_tuning = clampf(c.slope_tuning, 0.0f, 10.0f);
    c.slope_offset = clampf(c.slope_offset, 0.0f, 1.0f);
    c.spline_contrast = clampf(c.spline_contrast, 0.0f, 1.5f);
    c.spline_shoulder = clampf(c.spline_shoulder, 0.0f, 1.0f);
    c.reinhard_contrast = clampf(c.reinhard_contrast, eps, 1.0f - eps);
    c.linear_knee = clampf(c.linear_knee, eps, 1.0f - eps);
    c.exposure = clampf(c.exposure, eps, 10.0f);
}

bool tone_params_noop(const ToneParams &p)
{
    float in_min = hdr_rescale(p.input_scaling, SCALE_NITS, p.input_min);
    float in_max = hdr_rescale(p.input_scaling, SCALE_NITS, p.input_max);
    float out_min = hdr_rescale(p.output_scaling, SCALE_NITS, p.output_min);
    float out_max = hdr_rescale(p.output_scaling, SCALE_NITS, p.output_max);
    bool can_inverse = p.function->map_inverse != NULL;
    return fabs(in_min - out_min) < 1e-4 && in_max < out_max + 1e-2 && (out_max < in_max + 1e-2 || !can_inverse);
}

void tone_params_infer(ToneParams &p)
{
    tone_fix_constants(p.constants);
    float sdr = hdr_rescale(p.output_scaling, p.input_scaling, p.output_max);
    sdr = fmin2(sdr, hdr_rescale(SCALE_NITS, p.input_scaling, 100));
    p.input_max = fmax2(p.input_max, sdr);
    if (!p.function->map_inverse)
    {
        float scaled_input_max = hdr_rescale(p.input_scaling, p.output_scaling, p.input_max);
        p.output_max = fmin2(p.output_max, scaled_input_max);
    }
}

ToneParams tone_fix_params(const ToneParams &params)
{
    ToneParams fixed = params;
    tone_params_infer(fixed);
    const ToneFunction *fun = fixed.function;
    fixed.input_scaling = fun->scaling;
    fixed.output_scaling = fun->scaling;
    fixed.input_min = hdr_rescale(params.input_scaling, fun->scaling, fixed.input_min);
    fixed.input_max = hdr_rescale(params.input_scaling, fun->scaling, fixed.input_max);
    fixed.input_avg = hdr_rescale(params.input_scaling, fun->scaling, fixed.input_avg);
    fixed.output_min = hdr_rescale(params.output_scaling, fun->scaling, fixed.output_min);
    fixed.output_max = hdr_rescale(params.output_scaling, fun->scaling, fixed.output_max);
    return fixed;
}

void tone_map_lut(float *lut, int n, const ToneParams &p)
{
    if (p.output_max > p.input_max + 1e-4)
        p.function->map_inverse(lut, n, p);
    else
        p.function->map(lut, n, p);
}

void tone_map_generate(float *out, int n, const ToneParams &params)
{
    ToneParams fixed = tone_fix_params(params);
    for (int i = 0; i < n; i++)
    {
        float x = (float)i / (n - 1);
        x = mixf(params.input_min, params.input_max, x);
        out[i] = hdr_rescale(params.input_scaling, fixed.function->scaling, x);
    }
    tone_map_lut(out, n, fixed);
    for (int i = 0; i < n; i++)
    {
        float x = clampf(out[i], fixed.output_min, fixed.output_max);
        out[i] = hdr_rescale(fixed.function->scaling, params.output_scaling, x);
    }
}

float tone_map_sample(float x, const ToneParams &params)
{
    ToneParams fixed = tone_fix_params(params);
    x = clampf(x, params.input_min, params.input_max);
    x = hdr_rescale(params.input_scaling, fixed.function->scaling, x);
    tone_map_lut(&x, 1, fixed);
    x = clampf(x, fixed.output_min, fixed.output_max);
    return hdr_rescale(fixed.function->scaling, params.output_scaling, x);
}

//*****************************************************************************
// Gamut mapping (ported from libplacebo src/gamut_mapping.c)
//*****************************************************************************
struct GamutConstants
{
    float colorimetric_gamma, softclip_knee, softclip_desat, perceptual_deadzone, perceptual_strength;
};

const GamutConstants GAMUT_CONSTANTS_DEFAULT = {1.80f, 0.70f, 0.35f, 0.30f, 0.80f};

struct GamutParams
{
    uint32_t mode;
    GamutConstants constants;
    Primaries input_gamut, output_gamut;
    float min_luma, max_luma; // PQ
};

enum
{
    GAMUT_LUT_I = 48,
    GAMUT_LUT_C = 32,
    GAMUT_LUT_H = 256
};

struct RGBf
{
    float R, G, B;
};
struct IPTf
{
    float I, P, T;
};
struct IChf
{
    float I, C, h;
};

inline IChf ipt2ich(IPTf c)
{
    IChf r = {c.I, sqrtf(c.P * c.P + c.T * c.T), atan2f(c.T, c.P)};
    return r;
}

inline IPTf ich2ipt(IChf c)
{
    IPTf r = {c.I, c.C * cosf(c.h), c.C * sinf(c.h)};
    return r;
}

enum
{
    GM_PQ_LUT_SIZE = 1024
};
float gm_pq_eotf_lut[GM_PQ_LUT_SIZE + 1];

inline float gm_pq_eotf(float x)
{
    float idxf = fmin2(fmax2(x, 0.0f), 1.0f) * (GM_PQ_LUT_SIZE - 1);
    int ipart = (int)floorf(idxf);
    float fpart = idxf - ipart;
    return mixf(gm_pq_eotf_lut[ipart], gm_pq_eotf_lut[ipart + 1], fpart);
}

inline float gm_pq_oetf(float x)
{
    double t = pow(fmax(x, 0.0), PQ_M1);
    t = (PQ_C1 + PQ_C2 * t) / (1.0 + PQ_C3 * t);
    return pow(t, PQ_M2);
}

struct Gamut
{
    Mat3 lms2rgb, rgb2lms;
    float min_luma, max_luma;
    float min_rgb, max_rgb;
    IChf *peak_cache;
};

struct GamutCache
{
    IChf src_cache, dst_cache;
};

void get_gamuts(Gamut *dst, Gamut *src, GamutCache *cache, const GamutParams &params)
{
    const float epsilon = 1e-6f;
    memset(cache, 0, sizeof(*cache));
    Gamut base;
    base.min_luma = params.min_luma;
    base.max_luma = params.max_luma;
    base.min_rgb = gm_pq_eotf(params.min_luma) - epsilon;
    base.max_rgb = gm_pq_eotf(params.max_luma) + epsilon;
    base.peak_cache = NULL;
    if (dst)
    {
        *dst = base;
        dst->rgb2lms = (ipt_rgb2lms(params.output_gamut));
        dst->lms2rgb = (ipt_lms2rgb(params.output_gamut));
        dst->peak_cache = &cache->dst_cache;
    }
    if (src)
    {
        *src = base;
        src->rgb2lms = (ipt_rgb2lms(params.input_gamut));
        src->lms2rgb = (ipt_lms2rgb(params.input_gamut));
        src->peak_cache = &cache->src_cache;
    }
}

inline IPTf rgb2ipt(RGBf c, const Gamut &g)
{
    const float L = g.rgb2lms.m[0][0] * c.R + g.rgb2lms.m[0][1] * c.G + g.rgb2lms.m[0][2] * c.B;
    const float M = g.rgb2lms.m[1][0] * c.R + g.rgb2lms.m[1][1] * c.G + g.rgb2lms.m[1][2] * c.B;
    const float S = g.rgb2lms.m[2][0] * c.R + g.rgb2lms.m[2][1] * c.G + g.rgb2lms.m[2][2] * c.B;
    const float Lp = gm_pq_oetf(L), Mp = gm_pq_oetf(M), Sp = gm_pq_oetf(S);
    IPTf r = {
        0.4000f * Lp + 0.4000f * Mp + 0.2000f * Sp,
        4.4550f * Lp - 4.8510f * Mp + 0.3960f * Sp,
        0.8056f * Lp + 0.3572f * Mp - 1.1628f * Sp,
    };
    return r;
}

inline RGBf ipt2rgb(IPTf c, const Gamut &g)
{
    const float Lp = c.I + 0.097568930514613919f * c.P + 0.2052264331645916f * c.T;
    const float Mp = c.I - 0.11387648547314712f * c.P + 0.13321715836999806f * c.T;
    const float Sp = c.I + 0.032615109917066409f * c.P - 0.67688718306917931f * c.T;
    const float L = gm_pq_eotf(Lp), M = gm_pq_eotf(Mp), S = gm_pq_eotf(Sp);
    RGBf r = {
        g.lms2rgb.m[0][0] * L + g.lms2rgb.m[0][1] * M + g.lms2rgb.m[0][2] * S,
        g.lms2rgb.m[1][0] * L + g.lms2rgb.m[1][1] * M + g.lms2rgb.m[1][2] * S,
        g.lms2rgb.m[2][0] * L + g.lms2rgb.m[2][1] * M + g.lms2rgb.m[2][2] * S,
    };
    return r;
}

inline bool ingamut(IPTf c, const Gamut &g)
{
    const float Lp = c.I + 0.097568930514613919f * c.P + 0.2052264331645916f * c.T;
    const float Mp = c.I - 0.11387648547314712f * c.P + 0.13321715836999806f * c.T;
    const float Sp = c.I + 0.032615109917066409f * c.P - 0.67688718306917931f * c.T;
    if (Lp < g.min_luma || Lp > g.max_luma || Mp < g.min_luma || Mp > g.max_luma || Sp < g.min_luma || Sp > g.max_luma)
        return false;
    const float L = gm_pq_eotf(Lp), M = gm_pq_eotf(Mp), S = gm_pq_eotf(Sp);
    const float R = g.lms2rgb.m[0][0] * L + g.lms2rgb.m[0][1] * M + g.lms2rgb.m[0][2] * S;
    const float G = g.lms2rgb.m[1][0] * L + g.lms2rgb.m[1][1] * M + g.lms2rgb.m[1][2] * S;
    const float B = g.lms2rgb.m[2][0] * L + g.lms2rgb.m[2][1] * M + g.lms2rgb.m[2][2] * S;
    return R >= g.min_rgb && R <= g.max_rgb && G >= g.min_rgb && G <= g.max_rgb && B >= g.min_rgb && B <= g.max_rgb;
}

inline IChf mix_exp(IChf c, float x, float gamma, float base)
{
    IChf r = {base + (c.I - base) * powf(x, gamma), c.C * x, c.h};
    return r;
}

inline float scale_gamma(float gamma, IChf ich, IChf peak, const Gamut &g)
{
    const float Imin = g.min_luma;
    const float Irel = fmax2((ich.I - Imin) / (peak.I - Imin), 0.0f);
    return gamma * powf(Irel, 3) * fmin2(ich.C / peak.C, 1.0f);
}

const float GM_MAX_DELTA = 5e-5f;

IChf desat_bounded(float I, float h, float Cmin, float Cmax, const Gamut &g)
{
    IChf r;
    if (I <= g.min_luma)
    {
        r.I = g.min_luma;
        r.C = 0;
        r.h = h;
        return r;
    }
    if (I >= g.max_luma)
    {
        r.I = g.max_luma;
        r.C = 0;
        r.h = h;
        return r;
    }
    const float maxDI = I * GM_MAX_DELTA;
    r.I = I;
    r.C = (Cmin + Cmax) / 2;
    r.h = h;
    do
    {
        if (ingamut(ich2ipt(r), g))
            Cmin = r.C;
        else
            Cmax = r.C;
        r.C = (Cmin + Cmax) / 2;
    } while (Cmax - Cmin > maxDI);
    return r;
}

IChf saturate(float hue, const Gamut &g)
{
    if (g.peak_cache->I && fabsf(g.peak_cache->h - hue) < 1e-3)
        return *g.peak_cache;

    const float invphi = 0.6180339887498948f;
    const float invphi2 = 0.38196601125010515f;

    IChf lo = {g.min_luma, 0, hue};
    IChf hi = {g.max_luma, 0, hue};
    float de = hi.I - lo.I;
    IChf a = {lo.I + invphi2 * de, 0, 0};
    IChf b = {lo.I + invphi * de, 0, 0};
    a = desat_bounded(a.I, hue, 0.0f, 0.5f, g);
    b = desat_bounded(b.I, hue, 0.0f, 0.5f, g);

    while (de > GM_MAX_DELTA)
    {
        de *= invphi;
        if (a.C > b.C)
        {
            hi = b;
            b = a;
            a.I = lo.I + invphi2 * de;
            a = desat_bounded(a.I, hue, lo.C - GM_MAX_DELTA, 0.5f, g);
        }
        else
        {
            lo = a;
            a = b;
            b.I = lo.I + invphi * de;
            b = desat_bounded(b.I, hue, hi.C - GM_MAX_DELTA, 0.5f, g);
        }
    }

    IChf peak = a.C > b.C ? a : b;
    *g.peak_cache = peak;
    return peak;
}

IPTf clip_gamma(IPTf ipt, float gamma, const Gamut &g)
{
    if (ipt.I <= g.min_luma)
    {
        IPTf r = {g.min_luma, 0, 0};
        return r;
    }
    if (ingamut(ipt, g))
        return ipt;

    IChf ich = ipt2ich(ipt);
    if (!gamma)
        return ich2ipt(desat_bounded(ich.I, ich.h, 0.0f, ich.C, g));

    const float maxDI = fmax2(ich.I * GM_MAX_DELTA, 1e-7f);
    IChf peak = saturate(ich.h, g);
    gamma = scale_gamma(gamma, ich, peak, g);
    float lo = 0.0f, hi = 1.0f, x = 0.5f;
    do
    {
        IChf test = mix_exp(ich, x, gamma, peak.I);
        if (ingamut(ich2ipt(test), g))
            lo = x;
        else
            hi = x;
        x = (lo + hi) / 2.0f;
    } while (hi - lo > maxDI);

    return ich2ipt(mix_exp(ich, x, gamma, peak.I));
}

float gm_softclip(float value, float source, float target, const GamutConstants &c)
{
    if (!target)
        return 0.0f;
    const float peak = source / target;
    const float x = fmin2(value / target, peak);
    const float j = c.softclip_knee;
    if (x <= j || peak <= 1.0)
        return value;
    const float a = -j * j * (peak - 1.0f) / (j * j - 2.0f * j + peak);
    const float b = (j * j - 2.0f * j * peak + peak) / fmax2(1e-6f, peak - 1.0f);
    const float scale = (b * b + 2.0f * b * j + j * j) / (b - a);
    return scale * (x + a) / (x + b) * target;
}

bool gamut_bidirectional(uint32_t mode)
{
    return mode == ADM_HDR_GAMUT_PERCEPTUAL || mode == ADM_HDR_GAMUT_SATURATION;
}

bool gamut_params_noop(const GamutParams &params)
{
    if (params.mode == ADM_HDR_GAMUT_CLIP)
        return true;
    const Primaries &src = params.input_gamut, &dst = params.output_gamut;
    if (!primaries_compatible(dst, src))
        return true;
    bool need_map = !primaries_superset(dst, src);
    need_map |= !cie_xy_equal(src.white, dst.white);
    if (gamut_bidirectional(params.mode))
        need_map |= !primaries_equal(dst, src);
    return !need_map;
}

/// Maps 'count' IPT triplets in place, nodes are expected in (I fastest, then C, then h) order like libplacebo
void gamut_map_ipt(float *lut, int count, const GamutParams &params)
{
    const GamutConstants &c = params.constants;
    GamutCache cache;
    Gamut dst, src;
    get_gamuts(&dst, &src, &cache, params);
    IPTf *it = (IPTf *)lut;

    switch (params.mode)
    {
    case ADM_HDR_GAMUT_PERCEPTUAL:
        for (int i = 0; i < count; i++)
        {
            IPTf ipt = it[i];
            IChf ich = ipt2ich(ipt);
            IChf src_peak = saturate(ich.h, src);
            IChf dst_peak = saturate(ich.h, dst);
            IPTf mapped = rgb2ipt(ipt2rgb(ipt, src), dst);

            const float maxC = fmax2(src_peak.C, dst_peak.C);
            float k = smoothstepf(c.perceptual_deadzone, 1.0f, ich.C / maxC);
            k *= c.perceptual_strength;
            ipt.I = mixf(ipt.I, mapped.I, k);
            ipt.P = mixf(ipt.P, mapped.P, k);
            ipt.T = mixf(ipt.T, mapped.T, k);

            RGBf speak = ipt2rgb(ich2ipt(src_peak), dst);
            RGBf rgb = ipt2rgb(ipt, dst);
            const float mx = max3f(rgb.R, rgb.G, rgb.B);
            const float mn = min3f(rgb.R, rgb.G, rgb.B);
            const float sat = 1.0f - fmax2(mn, 0.0f) / fmax2(mx, 1e-6f);
            const float ext = fmax2(max3f(speak.R, speak.G, speak.B), mx);
            rgb.R = mixf(rgb.R, gm_softclip(rgb.R, ext, dst.max_rgb, c), sat);
            rgb.G = mixf(rgb.G, gm_softclip(rgb.G, ext, dst.max_rgb, c), sat);
            rgb.B = mixf(rgb.B, gm_softclip(rgb.B, ext, dst.max_rgb, c), sat);
            rgb.R = clampf(rgb.R, dst.min_rgb, dst.max_rgb);
            rgb.G = clampf(rgb.G, dst.min_rgb, dst.max_rgb);
            rgb.B = clampf(rgb.B, dst.min_rgb, dst.max_rgb);
            it[i] = rgb2ipt(rgb, dst);
        }
        break;
    case ADM_HDR_GAMUT_RELATIVE:
        for (int i = 0; i < count; i++)
            it[i] = clip_gamma(it[i], c.colorimetric_gamma, dst);
        break;
    case ADM_HDR_GAMUT_DESATURATE:
        for (int i = 0; i < count; i++)
            it[i] = clip_gamma(it[i], 0.0f, dst);
        break;
    case ADM_HDR_GAMUT_SATURATION:
        for (int i = 0; i < count; i++)
            it[i] = rgb2ipt(ipt2rgb(it[i], src), dst);
        break;
    case ADM_HDR_GAMUT_ABSOLUTE: {
        Mat3 m;
        m = (get_adaptation_matrix(params.output_gamut.white, params.input_gamut.white));
        for (int i = 0; i < count; i++)
        {
            RGBf rgb = ipt2rgb(it[i], dst);
            float v[3] = {rgb.R, rgb.G, rgb.B};
            m.apply(v, v);
            RGBf o = {v[0], v[1], v[2]};
            it[i] = clip_gamma(rgb2ipt(o, dst), c.colorimetric_gamma, dst);
        }
    }
    break;
    case ADM_HDR_GAMUT_HIGHLIGHT:
        for (int i = 0; i < count; i++)
        {
            IPTf ipt = it[i];
            if (!ingamut(ipt, dst))
            {
                ipt.I = fmin2(ipt.I + 0.1f, 1.0f);
                ipt.P = clampf(-1.2f * ipt.P, -0.5f, 0.5f);
                ipt.T = clampf(-1.2f * ipt.T, -0.5f, 0.5f);
            }
            it[i] = ipt;
        }
        break;
    case ADM_HDR_GAMUT_LINEAR: {
        float gain = 1.0f;
        for (float hue = -M_PI; hue < M_PI; hue += 0.1f)
            gain = fmin2(gain, saturate(hue, dst).C / saturate(hue, src).C);
        for (int i = 0; i < count; i++)
        {
            IChf ich = ipt2ich(it[i]);
            ich.C *= gain;
            it[i] = ich2ipt(ich);
        }
    }
    break;
    case ADM_HDR_GAMUT_DARKEN: {
        const RGBf points[6] = {
            {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 1, 1}, {1, 0, 1}, {1, 1, 0},
        };
        float gain = 1.0f;
        for (int i = 0; i < 6; i++)
        {
            const RGBf p = ipt2rgb(rgb2ipt(points[i], src), dst);
            const float maxRGB = max3f(p.R, p.G, p.B);
            gain = fmin2(gain, 1.0 / maxRGB);
        }
        for (int i = 0; i < count; i++)
        {
            RGBf rgb = ipt2rgb(it[i], dst);
            rgb.R *= gain;
            rgb.G *= gain;
            rgb.B *= gain;
            it[i] = clip_gamma(rgb2ipt(rgb, dst), c.colorimetric_gamma, dst);
        }
    }
    break;
    case ADM_HDR_GAMUT_CLIP:
    default:
        break;
    }
}

//------------------------------------------------------------------------------
// Threading helper, runs fn(threadIndex) on n threads (the caller is thread 0)
//------------------------------------------------------------------------------
struct ThreadJob
{
    const std::function<void(int)> *fn;
    int index;
};

void *threadTrampoline(void *arg)
{
    ThreadJob *job = (ThreadJob *)arg;
    (*job->fn)(job->index);
    return NULL;
}

void runThreads(int n, const std::function<void(int)> &fn)
{
    if (n > 64)
        n = 64;
    if (n <= 1)
    {
        fn(0);
        return;
    }
    pthread_t threads[64];
    ThreadJob jobs[64];
    bool started[64];
    for (int i = 1; i < n; i++)
    {
        jobs[i].fn = &fn;
        jobs[i].index = i;
        started[i] = !pthread_create(&threads[i], NULL, threadTrampoline, &jobs[i]);
        if (!started[i])
            fn(i);
    }
    fn(0);
    for (int i = 1; i < n; i++)
        if (started[i])
            pthread_join(threads[i], NULL);
}

int processorCount(void)
{
    int n = ADM_cpu_num_processors();
    if (n < 1)
        n = 1;
    if (n > 64)
        n = 64;
    return n;
}

//------------------------------------------------------------------------------
// Gamut LUT cache: the gamut mapping is static per (mode, gamuts, luma range),
// generating it takes a fraction of a second, so share it between instances.
//------------------------------------------------------------------------------
struct GamutLut
{
    GamutParams params;
    float *data; // GAMUT_LUT_H x GAMUT_LUT_C x GAMUT_LUT_I x 3, I fastest
    int refs;
};

#define GAMUT_LUT_CACHE_SIZE 2
admMutex gamutLutMutex;
GamutLut *gamutLutCache[GAMUT_LUT_CACHE_SIZE];

bool gamut_params_equal(const GamutParams &a, const GamutParams &b)
{
    return a.mode == b.mode && a.min_luma == b.min_luma && a.max_luma == b.max_luma &&
           primaries_equal(a.input_gamut, b.input_gamut) && primaries_equal(a.output_gamut, b.output_gamut) &&
           !memcmp(&a.constants, &b.constants, sizeof(a.constants));
}

void gamutLutRelease(GamutLut *lut)
{
    if (!lut)
        return;
    gamutLutMutex.lock();
    lut->refs--;
    if (!lut->refs)
    {
        bool cached = false;
        for (int i = 0; i < GAMUT_LUT_CACHE_SIZE; i++)
            if (gamutLutCache[i] == lut)
                cached = true;
        if (!cached)
        {
            delete[] lut->data;
            delete lut;
        }
    }
    gamutLutMutex.unlock();
}

void initGamutPqLut(void)
{
    static bool done = false;
    if (done)
        return;
    for (int i = 0; i < GM_PQ_LUT_SIZE; i++)
    {
        // double precision, like the table hardcoded in libplacebo
        double x = pow((double)i / (GM_PQ_LUT_SIZE - 1), 1.0 / (double)PQ_M2);
        x = fmax(x - (double)PQ_C1, 0.0) / ((double)PQ_C2 - (double)PQ_C3 * x);
        gm_pq_eotf_lut[i] = (float)pow(x, 1.0 / (double)PQ_M1);
    }
    gm_pq_eotf_lut[GM_PQ_LUT_SIZE] = 1.0f;
    done = true;
}

GamutLut *gamutLutAcquire(const GamutParams &params, int threads)
{
    gamutLutMutex.lock();
    initGamutPqLut();
    for (int i = 0; i < GAMUT_LUT_CACHE_SIZE; i++)
    {
        GamutLut *l = gamutLutCache[i];
        if (l && gamut_params_equal(l->params, params))
        {
            l->refs++;
            gamutLutMutex.unlock();
            return l;
        }
    }

    GamutLut *lut = new GamutLut;
    lut->params = params;
    lut->refs = 1;
    const int nodesPerHue = GAMUT_LUT_I * GAMUT_LUT_C;
    lut->data = new float[GAMUT_LUT_H * nodesPerHue * 3];
    float *data = lut->data;
    for (int h = 0; h < GAMUT_LUT_H; h++)
    {
        for (int C = 0; C < GAMUT_LUT_C; C++)
        {
            for (int I = 0; I < GAMUT_LUT_I; I++)
            {
                float Ix = (float)I / (GAMUT_LUT_I - 1);
                float Cx = (float)C / (GAMUT_LUT_C - 1);
                float hx = (float)h / (GAMUT_LUT_H - 1);
                IChf ich = {mixf(params.min_luma, params.max_luma, Ix), mixf(0.0f, 0.5f, Cx), mixf(-M_PI, M_PI, hx)};
                IPTf ipt = ich2ipt(ich);
                float *o = data + ((h * GAMUT_LUT_C + C) * GAMUT_LUT_I + I) * 3;
                o[0] = ipt.I;
                o[1] = ipt.P;
                o[2] = ipt.T;
            }
        }
    }
    // Workers take contiguous hue ranges, as the per hue caches expect
    int n = threads;
    if (n > GAMUT_LUT_H)
        n = GAMUT_LUT_H;
    runThreads(n, [&](int t) {
        int start = (GAMUT_LUT_H * t) / n;
        int end = (GAMUT_LUT_H * (t + 1)) / n;
        if (end > start)
            gamut_map_ipt(data + start * nodesPerHue * 3, (end - start) * nodesPerHue, params);
    });

    // Insert into the cache, evicting the oldest entry
    GamutLut *evicted = gamutLutCache[GAMUT_LUT_CACHE_SIZE - 1];
    for (int i = GAMUT_LUT_CACHE_SIZE - 1; i > 0; i--)
        gamutLutCache[i] = gamutLutCache[i - 1];
    gamutLutCache[0] = lut;
    if (evicted && !evicted->refs)
    {
        delete[] evicted->data;
        delete evicted;
    }
    lut->refs++; // reference held by the cache, never dropped
    gamutLutMutex.unlock();
    return lut;
}

/// Trilinear lookup in the gamut LUT, idx in [0,1]^3 (I, C, h)
inline void gamutLutSample(const float *lut, float idxI, float idxC, float idxH, float out[3])
{
    float fI = clampf(idxI, 0.0f, 1.0f) * (GAMUT_LUT_I - 1);
    float fC = clampf(idxC, 0.0f, 1.0f) * (GAMUT_LUT_C - 1);
    float fH = clampf(idxH, 0.0f, 1.0f) * (GAMUT_LUT_H - 1);
    int iI = (int)fI;
    if (iI > GAMUT_LUT_I - 2)
        iI = GAMUT_LUT_I - 2;
    int iC = (int)fC;
    if (iC > GAMUT_LUT_C - 2)
        iC = GAMUT_LUT_C - 2;
    int iH = (int)fH;
    if (iH > GAMUT_LUT_H - 2)
        iH = GAMUT_LUT_H - 2;
    float dI = fI - iI, dC = fC - iC, dH = fH - iH;
    const int sI = 3, sC = GAMUT_LUT_I * 3, sH = GAMUT_LUT_C * GAMUT_LUT_I * 3;
    const float *p = lut + iH * sH + iC * sC + iI * sI;
    for (int k = 0; k < 3; k++)
    {
        float c00 = mixf(p[k], p[k + sI], dI);
        float c01 = mixf(p[k + sC], p[k + sC + sI], dI);
        float c10 = mixf(p[k + sH], p[k + sH + sI], dI);
        float c11 = mixf(p[k + sH + sC], p[k + sH + sC + sI], dI);
        float c0 = mixf(c00, c01, dC);
        float c1 = mixf(c10, c11, dC);
        out[k] = mixf(c0, c1, dH);
    }
}

//------------------------------------------------------------------------------
// Blue noise (port of libplacebo / mpv pl_generate_blue_noise), 64x64,
// with a fixed pseudo random sequence so that the output is reproducible
//------------------------------------------------------------------------------
enum
{
    BN_SIZEB = 6,
    BN_SIZE = 1 << BN_SIZEB,
    BN_SIZE2 = BN_SIZE * BN_SIZE
};
float blueNoise[BN_SIZE2];
uint16_t blueNoiseInt[BN_SIZE2]; // the same, * 4096 (a permutation of 0 .. 4095)

void generateBlueNoise(float *data)
{
    const unsigned size = BN_SIZE, size2 = BN_SIZE2;
    const unsigned gauss_radius = size / 2 - 1;
    const unsigned gauss_size = gauss_radius * 2 + 1;
    const unsigned gauss_size2 = gauss_size * gauss_size;
#define BN_XY(x, y) ((unsigned)((x) | ((y) << BN_SIZEB)))
#define BN_WRAP(x) ((unsigned)(x) & (size2 - 1))
    const unsigned gauss_middle = BN_XY(gauss_radius, gauss_radius);
    uint64_t *gauss = new uint64_t[size2];
    uint64_t *gaussmat = new uint64_t[size2];
    unsigned *randomat = new unsigned[size2];
    unsigned *unimat = new unsigned[size2];
    bool *calcmat = new bool[size2];
    memset(gauss, 0, size2 * sizeof(uint64_t));
    memset(gaussmat, 0, size2 * sizeof(uint64_t));
    memset(calcmat, 0, size2 * sizeof(bool));

    double sigma = -log(1.5 / (double)UINT64_MAX * gauss_size2) / gauss_radius;
    for (unsigned gy = 0; gy <= gauss_radius; gy++)
    {
        for (unsigned gx = 0; gx <= gy; gx++)
        {
            int cx = (int)gx - gauss_radius;
            int cy = (int)gy - gauss_radius;
            int sq = cx * cx + cy * cy;
            double e = exp(-sqrt((double)sq) * sigma);
            uint64_t v = e / gauss_size2 * (double)UINT64_MAX;
            gauss[BN_XY(gx, gy)] = gauss[BN_XY(gy, gx)] = gauss[BN_XY(gx, gauss_size - 1 - gy)] =
                gauss[BN_XY(gy, gauss_size - 1 - gx)] = gauss[BN_XY(gauss_size - 1 - gx, gy)] =
                    gauss[BN_XY(gauss_size - 1 - gy, gx)] = gauss[BN_XY(gauss_size - 1 - gx, gauss_size - 1 - gy)] =
                        gauss[BN_XY(gauss_size - 1 - gy, gauss_size - 1 - gx)] = v;
        }
    }

    uint32_t rng = 0x12345678u;
    for (unsigned c = 0; c < size2; c++)
    {
        // getmin
        uint64_t min = UINT64_MAX;
        unsigned resnum = 0;
        for (unsigned k = 0; k < size2; k++)
        {
            if (calcmat[k])
                continue;
            uint64_t total = gaussmat[k];
            if (total <= min)
            {
                if (total != min)
                {
                    min = total;
                    resnum = 0;
                }
                randomat[resnum++] = k;
            }
        }
        unsigned r;
        if (resnum == 1)
            r = randomat[0];
        else if (resnum == size2)
            r = size2 / 2;
        else
        {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5; // xorshift32
            r = randomat[rng % resnum];
        }
        // setbit
        calcmat[r] = true;
        uint64_t *m = gaussmat;
        uint64_t *me = gaussmat + size2;
        uint64_t *g = gauss + BN_WRAP(gauss_middle + size2 - r);
        uint64_t *ge = gauss + size2;
        while (g < ge)
            *m++ += *g++;
        g = gauss;
        while (m < me)
            *m++ += *g++;
        unimat[r] = c;
    }
    for (unsigned y = 0; y < size; y++)
        for (unsigned x = 0; x < size; x++)
            data[x + y * size] = unimat[BN_XY(x, y)] / (float)size2;
#undef BN_XY
#undef BN_WRAP
    delete[] gauss;
    delete[] gaussmat;
    delete[] randomat;
    delete[] unimat;
    delete[] calcmat;
}

void initStatics(void)
{
    static bool done = false;
    gamutLutMutex.lock();
    if (!done)
    {
        generateBlueNoise(blueNoise);
        for (int i = 0; i < BN_SIZE2; i++)
            blueNoiseInt[i] = (uint16_t)lrintf(blueNoise[i] * 4096.0f);
        initFastLuts();
        initLogPqLut();
        done = true;
    }
    gamutLutMutex.unlock();
}

//*****************************************************************************
// Peak detection (port of pl_shader_detect_peak / update_peak_buf)
//*****************************************************************************
enum
{
    PQ_BITS = 14,
    PQ_MAX = (1 << PQ_BITS) - 1,
    LIN_BITS = 16,
    LIN_MAX = (1 << LIN_BITS) - 1,
    HIST_BITS = 7,
    HIST_BIAS = 1 << (HIST_BITS - 1),
    HIST_BINS = (1 << HIST_BITS) - HIST_BIAS,
    WG_SIZE = 16 // work group: 16x16 pixels
};
#define HIST_PQ(bin) (((bin) + HIST_BIAS) << (PQ_BITS - HIST_BITS))

struct PeakParams
{
    float smoothing_period, scene_threshold_low, scene_threshold_high, percentile, black_cutoff;
};

struct PeakMeasurement
{
    uint64_t wg_count, wg_active;
    uint64_t sum_pq, sum_lin;
    uint32_t max_pq, max_rgb;
    uint64_t hist[HIST_BINS];
    void clear(void)
    {
        memset(this, 0, sizeof(*this));
    }
    void merge(const PeakMeasurement &o)
    {
        wg_count += o.wg_count;
        wg_active += o.wg_active;
        sum_pq += o.sum_pq;
        sum_lin += o.sum_lin;
        if (o.max_pq > max_pq)
            max_pq = o.max_pq;
        if (o.max_rgb > max_rgb)
            max_rgb = o.max_rgb;
        for (int i = 0; i < HIST_BINS; i++)
            hist[i] += o.hist[i];
    }
};

struct PeakState
{
    float avg_pq, max_pq, scene_avg_pq, scene_max_pq, max_y_pq; // avg_pq == 0 means no data
    PeakParams params;
    void reset(void)
    {
        avg_pq = max_pq = scene_avg_pq = scene_max_pq = max_y_pq = 0;
    }
};

inline float iir_coeff(float rate)
{
    if (!rate)
        return 1.0f;
    return 1.0f - expf(-1.0f / rate);
}

float measure_peak(const PeakMeasurement &data, float percentile, float frame_max)
{
    if (percentile <= 0 || percentile >= 100)
        return frame_max;
    uint64_t total_pixels = 0;
    for (int i = 0; i < HIST_BINS; i++)
        total_pixels += data.hist[i];
    if (!total_pixels)
        return frame_max;

    const uint64_t target_pixel = (uint64_t)ceilf(percentile / 100.0f * total_pixels);
    if (target_pixel >= total_pixels)
        return frame_max;

    uint64_t sum = 0;
    for (int i = 0; i < HIST_BINS; i++)
    {
        uint64_t next = sum + data.hist[i];
        if (next < target_pixel)
        {
            sum = next;
            continue;
        }
        const uint64_t count_low = sum;
        const uint64_t count_high = next + 1;
        const float pq_low = (float)HIST_PQ(i) / PQ_MAX;
        float pq_high = (float)HIST_PQ(i + 1) / PQ_MAX;
        if (count_high > total_pixels)
            pq_high = fmax2(frame_max, pq_low);
        const float ratio = (float)(target_pixel - count_low) / (count_high - count_low);
        return mixf(pq_low, pq_high, ratio);
    }
    return frame_max;
}

void update_peak_state(PeakState &st, const PeakMeasurement &data)
{
    const PeakParams &params = st.params;
    float avg_pq, max_pq, scene_avg_pq, scene_max_pq, max_y_pq;
    if (data.wg_active)
    {
        max_y_pq = (float)data.max_pq / PQ_MAX;
        scene_avg_pq = hdr_rescale(SCALE_NITS, SCALE_PQ, 10000.0f * data.sum_lin / (data.wg_active * (float)LIN_MAX));
        avg_pq = (float)data.sum_pq / (data.wg_active * PQ_MAX);
        max_pq = hdr_rescale(SCALE_NITS, SCALE_PQ, 10000.0f * data.max_rgb / (float)LIN_MAX);
        max_pq = measure_peak(data, params.percentile, max_pq);
        scene_max_pq = max_pq;
    }
    else
    {
        avg_pq = max_pq = scene_avg_pq = scene_max_pq = max_y_pq = HDR_BLACK;
    }

    if (!st.avg_pq)
    {
        st.avg_pq = avg_pq;
        st.max_pq = max_pq;
        st.scene_avg_pq = scene_avg_pq;
        st.scene_max_pq = scene_max_pq;
        st.max_y_pq = max_y_pq;
    }
    else
    {
        const float epsilon = 1.0f / PQ_MAX;
        if (fabsf(avg_pq - st.avg_pq) < epsilon)
            avg_pq = st.avg_pq;
        if (fabsf(max_pq - st.max_pq) < epsilon)
            max_pq = st.max_pq;
        if (fabsf(scene_avg_pq - st.scene_avg_pq) < epsilon)
            scene_avg_pq = st.scene_avg_pq;
        if (fabsf(scene_max_pq - st.scene_max_pq) < epsilon)
            scene_max_pq = st.scene_max_pq;
        if (fabsf(max_y_pq - st.max_y_pq) < epsilon)
            max_y_pq = st.max_y_pq;
    }

    const float coeff = iir_coeff(params.smoothing_period);
    st.avg_pq += coeff * (avg_pq - st.avg_pq);
    st.max_pq += coeff * (max_pq - st.max_pq);
    st.scene_avg_pq += coeff * (scene_avg_pq - st.scene_avg_pq);
    st.scene_max_pq += coeff * (scene_max_pq - st.scene_max_pq);
    st.max_y_pq += coeff * (max_y_pq - st.max_y_pq);

    if (params.scene_threshold_low > 0 && params.scene_threshold_high > 0 && data.wg_count)
    {
        const float log10_pq = 1e-2f;
        const float thresh_low = params.scene_threshold_low * log10_pq;
        const float thresh_high = params.scene_threshold_high * log10_pq;
        const float bias = (float)data.wg_active / data.wg_count;
        const float delta = bias * fabsf(avg_pq - st.avg_pq);
        const float mix_coeff = smoothstepf(thresh_low, thresh_high, delta);
        st.avg_pq = mixf(st.avg_pq, avg_pq, mix_coeff);
        st.max_pq = mixf(st.max_pq, max_pq, mix_coeff);
        st.scene_avg_pq = mixf(st.scene_avg_pq, scene_avg_pq, mix_coeff);
        st.scene_max_pq = mixf(st.scene_max_pq, scene_max_pq, mix_coeff);
        st.max_y_pq = mixf(st.max_y_pq, max_y_pq, mix_coeff);
    }
}

//*****************************************************************************
// Per-frame pipeline parameters (everything the 3D LUT depends on)
//*****************************************************************************
enum
{
    TONE_LUT_SIZE = 256
};

struct FrameParams
{
    // linearization of the source
    int32_t transfer;
    float hlg_max, hlg_gamma, hlg_lift;
    float luma_src[3]; // container luma coefficients (HLG OOTF)
    // tone mapping space (mastering primaries or container)
    int32_t use_mast_space;
    Mat3 space_mat;   // container -> mastering
    Mat3 rgb2lms;     // of the tone mapping space
    Mat3 lms2rgb_src; // of the tone mapping space
    Mat3 lms2rgb_out; // LMS -> target RGB (includes the saturation fast path)
    Mat3 fast_mat;    // container RGB -> target RGB, if neither tone nor gamut mapping
    // mastering peak soft clip
    float mclip, m_norm;
    // tone mapping
    int32_t need_tone_map;
    int32_t tone_mode; // 0: LUT, 1: clip, 2: linear (libplacebo's exact GLSL fast paths)
    float lin_a, lin_b, lin_c, lin_d;
    float tone_lut[TONE_LUT_SIZE];
    float in_min, in_max, out_min, out_max;
    float flare, knee_in, inv_knee_gain, film, exposure;
    // gamut mapping
    int32_t need_gamut_map;
    const void *gamut_lut; // identity of the gamut LUT
    float g_min_luma, g_max_luma;
    // BT.1886 output
    float dst_a_inv, dst_b;
};

inline float toneMapLut(const FrameParams &fp, float x)
{
    if (fp.tone_mode == 1)
        return clampf(x, fp.in_min, fp.in_max);
    if (fp.tone_mode == 2)
        return clampf(fp.lin_a * x + fp.lin_b, 0.0f, 1.0f) * fp.lin_c + fp.lin_d;
    float t = (x - fp.in_min) / (fp.in_max - fp.in_min);
    t = clampf(t, 0.0f, 1.0f) * (TONE_LUT_SIZE - 1);
    int i = (int)t;
    if (i > TONE_LUT_SIZE - 2)
        i = TONE_LUT_SIZE - 2;
    return mixf(fp.tone_lut[i], fp.tone_lut[i + 1], t - i);
}

/// True if a 3D LUT built with 'built' can be reused for 'now': everything static is identical and
/// the per frame values (peak detection, dynamic metadata) moved by less than ~0.05 of an 8 bit code
bool frameParamsClose(const FrameParams &now, const FrameParams &built)
{
    FrameParams a = now, b = built;
    // compare the static part bitwise
    memset(a.tone_lut, 0, sizeof(a.tone_lut));
    memset(b.tone_lut, 0, sizeof(b.tone_lut));
    a.in_min = b.in_min = a.in_max = b.in_max = a.out_min = b.out_min = a.out_max = b.out_max = 0;
    a.flare = b.flare = a.knee_in = b.knee_in = a.inv_knee_gain = b.inv_knee_gain = a.exposure = b.exposure = 0;
    a.mclip = b.mclip = a.m_norm = b.m_norm = 0;
    a.lin_a = b.lin_a = a.lin_b = b.lin_b = a.lin_c = b.lin_c = a.lin_d = b.lin_d = 0;
    if (memcmp(&a, &b, sizeof(a)))
        return false;
    const float tolPq = 1e-4f, tolRel = 1e-4f;
    for (int i = 0; i < TONE_LUT_SIZE; i++)
        if (fabsf(now.tone_lut[i] - built.tone_lut[i]) > tolPq)
            return false;
    if (fabsf(now.in_min - built.in_min) > tolPq || fabsf(now.in_max - built.in_max) > tolPq ||
        fabsf(now.out_min - built.out_min) > tolPq || fabsf(now.out_max - built.out_max) > tolPq)
        return false;
    const float rel[][2] = {
        {now.flare, built.flare},       {now.knee_in, built.knee_in}, {now.inv_knee_gain, built.inv_knee_gain},
        {now.exposure, built.exposure}, {now.m_norm, built.m_norm},   {now.lin_a, built.lin_a},
        {now.lin_b, built.lin_b},       {now.lin_c, built.lin_c},     {now.lin_d, built.lin_d}};
    for (size_t i = 0; i < sizeof(rel) / sizeof(rel[0]); i++)
        if (fabsf(rel[i][0] - rel[i][1]) > tolRel * fmax2(fabsf(rel[i][0]), fabsf(rel[i][1])))
            return false;
    if (fabsf(now.mclip - built.mclip) > 1e-3f)
        return false;
    return true;
}

/// Linearize an encoded source pixel to NORM (1.0 = 203 nits), container primaries
inline void linearizeSource(const FrameParams &fp, const float *e, float *rgb)
{
    if (fp.transfer == TRC_HLG)
    {
        for (int k = 0; k < 3; k++)
        {
            float v = fmax2(e[k], 0.0f);
            v = (1 - fp.hlg_lift) * v + fp.hlg_lift;
            rgb[k] = hlg_oetf_inv(v) * (1.0f / 12.0f);
        }
        float luma = fp.luma_src[0] * rgb[0] + fp.luma_src[1] * rgb[1] + fp.luma_src[2] * rgb[2];
        float g = luma > 0.0f ? fp.hlg_max * powf(luma, fp.hlg_gamma - 1) : 0.0f;
        rgb[0] *= g;
        rgb[1] *= g;
        rgb[2] *= g;
    }
    else
    {
        for (int k = 0; k < 3; k++)
            rgb[k] = fast_pq_eotf(e[k]) * (10000.0f / SDR_WHITE);
    }
}

inline void rgbToIpt(const FrameParams &fp, const float *rgb, float *lms, float *lmspq, float *ipt)
{
    fp.rgb2lms.apply(rgb, lms);
    for (int k = 0; k < 3; k++)
        lmspq[k] = fast_pq_eotf_inv(SDR_WHITE / 10000.0f * lms[k]);
    for (int k = 0; k < 3; k++)
        ipt[k] = LMS2IPT[k][0] * lmspq[0] + LMS2IPT[k][1] * lmspq[1] + LMS2IPT[k][2] * lmspq[2];
}

/// The whole color mapping of one pixel: encoded source R'G'B' -> encoded target R'G'B', not clamped
void evalPixel(const FrameParams &fp, const float *gamutLut, const float *e, float *out)
{
    float rgb[3];
    linearizeSource(fp, e, rgb);

    if (!fp.need_tone_map && !fp.need_gamut_map)
    {
        fp.fast_mat.apply(rgb, rgb);
    }
    else
    {
        if (fp.use_mast_space)
            fp.space_mat.apply(rgb, rgb);

        if (fp.mclip > 1e-3f)
        {
            const float knee = 0.95f;
            for (int k = 0; k < 3; k++)
            {
                float mcn = rgb[k] * (1.0f / fp.m_norm);
                float mct = fmax2(mcn - knee, 0.0f) * (1.0f / (1.0f - knee));
                mcn = fmin2(mcn, knee) + (1.0f - knee) * mct / (1.0f + mct);
                rgb[k] = mixf(rgb[k], fp.m_norm * mcn, fp.mclip);
            }
        }

        float lms[3], lmspq[3], ipt[3];
        rgbToIpt(fp, rgb, lms, lmspq, ipt);

        if (fp.need_tone_map)
        {
            float o[3];
            for (int k = 0; k < 3; k++)
                o[k] = fast_pq_eotf(toneMapLut(fp, lmspq[k]));
            const float lx = clampf(SDR_WHITE / 10000.0f * max3f(rgb[0], rgb[1], rgb[2]), 0.0f, 1.0f);
            const float vx = fast_pq_eotf_inv(lx);
            const float ox = fast_pq_eotf(toneMapLut(fp, vx));
            const float fl = fp.flare;
            const float ga = fmax2(ox - fl, 0.0f) / fmax2(lx, 1e-9f);
            float u = lx > fp.knee_in ? clampf(1.0f - ga * fp.inv_knee_gain, 0.0f, 1.0f) : 0.0f;
            u *= u;
            const float lmax = 1.0f / fmax2(max3f(lms[0], lms[1], lms[2]), 1e-9f);
            float r[3];
            for (int k = 0; k < 3; k++)
            {
                float s = clampf(lms[k] * lmax, 0.0f, 1.0f);
                float w = fp.film * mixf(s, 1.0f, u);
                r[k] = fl + mixf(lms[k] * (ga * SDR_WHITE / 10000.0f), o[k] - fl, w);
            }
            fp.lms2rgb_src.apply(r, rgb);
            for (int k = 0; k < 3; k++)
                rgb[k] *= fp.exposure;
            rgbToIpt(fp, rgb, lms, lmspq, ipt);
        }

        if (fp.need_gamut_map)
        {
            float idxI = (ipt[0] - fp.g_min_luma) / (fp.g_max_luma - fp.g_min_luma);
            float idxC = 2.0f * sqrtf(ipt[1] * ipt[1] + ipt[2] * ipt[2]);
            float idxH = (float)(0.5 / M_PI) * atan2f(ipt[2], ipt[1]) + 0.5f;
            gamutLutSample(gamutLut, idxI, idxC, idxH, ipt);
        }

        for (int k = 0; k < 3; k++)
        {
            lmspq[k] = IPT2LMS[k][0] * ipt[0] + IPT2LMS[k][1] * ipt[1] + IPT2LMS[k][2] * ipt[2];
            lms[k] = fast_pq_eotf(lmspq[k]) * (10000.0f / SDR_WHITE);
        }
        fp.lms2rgb_out.apply(lms, rgb);
    }

    // BT.1886 delinearization. The output clamps to [0,1], but the values are kept
    // unclamped here (odd extension below black): the clamp is a kink that the 3D LUT
    // could not interpolate, it is applied after the lookup instead.
    for (int k = 0; k < 3; k++)
    {
        out[k] = fast_pow_inv24(fp.dst_a_inv * rgb[k]) - fp.dst_b;
    }
}

/// Output encoded R'G'B' -> clamped -> BT.709 Y'CbCr (Y' in [0,1], C in [-0.5,0.5])
inline void encodedToYCbCr(const float *e, float *out)
{
    const float r = clampf(e[0], 0.0f, 1.0f), g = clampf(e[1], 0.0f, 1.0f), b = clampf(e[2], 0.0f, 1.0f);
    const float Y = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    out[0] = Y;
    out[1] = (b - Y) * (1.0f / 1.8556f);
    out[2] = (r - Y) * (1.0f / 1.5748f);
}

//------------------------------------------------------------------------------
// Mapping of avidemux color properties
//------------------------------------------------------------------------------
Primaries primariesFromAdm(ADM_colorPrimaries p, bool hdr)
{
    switch (p)
    {
    case ADM_COL_PRI_BT709:
        return PRIM_BT709;
    case ADM_COL_PRI_BT470M:
        return PRIM_BT470M;
    case ADM_COL_PRI_BT470BG:
        return PRIM_BT601_625;
    case ADM_COL_PRI_SMPTE170M:
    case ADM_COL_PRI_SMPTE240M:
        return PRIM_BT601_525;
    case ADM_COL_PRI_FILM:
        return PRIM_FILM_C;
    case ADM_COL_PRI_BT2020:
        return PRIM_BT2020;
    case ADM_COL_PRI_SMPTE428:
        return PRIM_CIE1931;
    case ADM_COL_PRI_SMPTE431:
        return PRIM_DCI_P3;
    case ADM_COL_PRI_SMPTE432:
        return PRIM_DISPLAY_P3;
    case ADM_COL_PRI_EBU3213:
        return PRIM_EBU3213;
    default:
        // HDR video in an unknown container gamut is BT.2020 in practice
        return hdr ? PRIM_BT2020 : PRIM_BT709;
    }
}

/// Luma coefficients (Kr, Kb) of the YCbCr matrix
void matrixCoeffsFromAdm(ADM_colorSpace cs, float *kr, float *kb)
{
    switch (cs)
    {
    case ADM_COL_SPC_BT709:
        *kr = 0.2126f;
        *kb = 0.0722f;
        break;
    case ADM_COL_SPC_BT470BG:
    case ADM_COL_SPC_SMPTE170M:
        *kr = 0.2990f;
        *kb = 0.1140f;
        break;
    case ADM_COL_SPC_SMPTE240M:
        *kr = 0.2120f;
        *kb = 0.0870f;
        break;
    case ADM_COL_SPC_FCC:
        *kr = 0.3000f;
        *kb = 0.1100f;
        break;
    default:
        *kr = 0.2627f;
        *kb = 0.0593f;
        break; // BT.2020 NCL
    }
}

inline float finiteOrZero(double v)
{
    return std::isfinite(v) ? (float)v : 0.0f;
}

/// Equivalent of mpv/libplacebo pl_map_hdr_metadata() + pl_map_avdovi_metadata()
void hdrMetadataFromAdm(const ADM_HDR_Info &in, HdrMetadata &out)
{
    memset(&out, 0, sizeof(out));
    // Mastering display
    float mx = finiteOrZero(in.maxLuminance);
    float mn = finiteOrZero(in.minLuminance);
    if (mx > 0)
    {
        out.max_luma = mx;
        out.min_luma = mn;
        if (out.max_luma < 5.0f || out.min_luma >= out.max_luma)
            out.max_luma = out.min_luma = 0;
    }
    bool primOk = true;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 2; j++)
            if (!std::isfinite(in.primaries[i][j]))
                primOk = false;
    if (!std::isfinite(in.whitePoint[0]) || !std::isfinite(in.whitePoint[1]))
        primOk = false;
    if (primOk)
    {
        Primaries p;
        p.red.x = in.primaries[0][0];
        p.red.y = in.primaries[0][1];
        p.green.x = in.primaries[1][0];
        p.green.y = in.primaries[1][1];
        p.blue.x = in.primaries[2][0];
        p.blue.y = in.primaries[2][1];
        p.white.x = in.whitePoint[0];
        p.white.y = in.whitePoint[1];
        if (primaries_valid(p))
            out.prim = p;
    }
    // Content light level
    out.max_cll = finiteOrZero(in.maxCLL);
    out.max_fall = finiteOrZero(in.maxFALL);

    // HDR10+
    if (in.hdr10PlusAppVersion >= 0 && in.hdr10PlusAppVersion < 2)
    {
        for (int i = 0; i < 3; i++)
            out.scene_max[i] = 10000.0f * finiteOrZero(in.maxSCL[i]);
        out.scene_avg = 10000.0f * finiteOrZero(in.avgMaxRGB);
        int n = in.numPercentiles;
        float scene_max_hist = n > 0 ? 10000.0f * finiteOrZero(in.percentileMaxRGB[n - 1]) : 0;
        for (int i = 0; i < 3; i++)
            if (!out.scene_max[i])
                out.scene_max[i] = scene_max_hist;
        if (in.hdr10PlusAppVersion == 1 && n == 9 && in.percentilePercentage[1] == 5 &&
            in.percentilePercentage[2] == 10)
        {
            const float v1 = finiteOrZero(in.percentileMaxRGB[1]);
            if (v1 > 1e-6f)
            {
                const float y99_nits = 10000 * v1;
                out.max_pq_y = hdr_rescale(SCALE_NITS, SCALE_PQ, y99_nits);
                float m = max3f(out.scene_max[0], out.scene_max[1], out.scene_max[2]);
                if (m > 0 && out.scene_avg)
                {
                    const float coef = y99_nits / m;
                    out.avg_pq_y = hdr_rescale(SCALE_NITS, SCALE_PQ, coef * out.scene_avg);
                }
            }
        }
        if (in.toneMappingFlag)
        {
            out.ootf.target_luma = finiteOrZero(in.targetMaxLuminance);
            out.ootf.knee_x = finiteOrZero(in.kneePoint[0]);
            out.ootf.knee_y = finiteOrZero(in.kneePoint[1]);
            int na = in.numBezierAnchors;
            if (na > 15)
                na = 15;
            if (na < 0)
                na = 0;
            for (int i = 0; i < na; i++)
                out.ootf.anchors[i] = finiteOrZero(in.bezierCurveAnchors[i]);
            out.ootf.num_anchors = na;
        }
    }

    // Dolby Vision RPU (the reshaping itself is not applied)
    if (in.doviProfile >= 0)
    {
        if (std::isfinite(in.doviSourceMinPQ) && std::isfinite(in.doviSourceMaxPQ))
        {
            out.min_luma = hdr_rescale(SCALE_PQ, SCALE_NITS, in.doviSourceMinPQ);
            out.max_luma = hdr_rescale(SCALE_PQ, SCALE_NITS, in.doviSourceMaxPQ);
        }
        if (std::isfinite(in.doviL1MaxPQ) && std::isfinite(in.doviL1AvgPQ))
        {
            out.max_pq_y = in.doviL1MaxPQ;
            out.avg_pq_y = in.doviL1AvgPQ;
        }
    }
}

//------------------------------------------------------------------------------
// Per pixel kernels. All parameters are copied into local structs by the
// callers: with captured references, every byte store would force reloads.
//------------------------------------------------------------------------------
enum ChromaUpsampling
{
    CHROMA_LANCZOS = 0, // Lanczos-3 (mpv's default cscale), 6 taps
    CHROMA_BILINEAR     // 2 taps
};

struct SourceReader
{
    bool native;    // 4:2:0 read directly, else YUV444P16 planes
    bool simd;      // use the SIMD paths
    int upsampling; // chroma upsampling of native 4:2:0, ChromaUpsampling
    const uint8_t *src[3];
    int stride[3];
    const uint16_t *plane[3];
    int planeStride;
    uint32_t w;
    int cwN, chN;
    float yScale, yOffset, cScale, cOffset;
    int hBase[2], vBase[2];
    float hW[2][6], vW[2][6];
    float crR, cbG, crG, cbB; // YCbCr -> R'G'B'
};

/// Chroma upsampling of 4:2:0, 2x per axis: two fixed phases per axis. Lanczos-3 (mpv's default cscale)
/// or bilinear (the first two of the six weights, the others are zero). Nearest needs no weights.
void setupChromaUpsampling(SourceReader &r, uint32_t w, uint32_t h, int chromaLoc, int upsampling)
{
    r.upsampling = upsampling;
    const bool bilinear = (upsampling == CHROMA_BILINEAR);
    r.w = w;
    r.cwN = (int)(w + 1) / 2;
    r.chN = (int)(h + 1) / 2;
    // chroma sample position, in luma pixels
    float xoff =
        (chromaLoc == ADM_CHROMA_LOC_CENTER || chromaLoc == ADM_CHROMA_LOC_TOP || chromaLoc == ADM_CHROMA_LOC_BOTTOM)
            ? 0.5f
            : 0.0f;
    float yoff = (chromaLoc == ADM_CHROMA_LOC_TOPLEFT || chromaLoc == ADM_CHROMA_LOC_TOP)         ? 0.0f
                 : (chromaLoc == ADM_CHROMA_LOC_BOTTOMLEFT || chromaLoc == ADM_CHROMA_LOC_BOTTOM) ? 1.0f
                                                                                                  : 0.5f;
    for (int axis = 0; axis < 2; axis++)
    {
        float off = axis ? yoff : xoff;
        for (int par = 0; par < 2; par++)
        {
            // luma coordinate 2k+par -> chroma coordinate k + q
            float q = (par - off) * 0.5f;
            float fl = floorf(q);
            float frac = q - fl;
            float *wt = axis ? r.vW[par] : r.hW[par];
            if (bilinear)
            {
                for (int t = 0; t < 6; t++)
                    wt[t] = 0.0f;
                wt[0] = 1.0f - frac;
                wt[1] = frac;
                (axis ? r.vBase : r.hBase)[par] = (int)fl;
                continue;
            }
            float sum = 0;
            for (int t = 0; t < 6; t++)
            {
                float d = fabsf(frac - (t - 2));
                if (d < 1e-6f)
                    wt[t] = 1.0f;
                else if (d >= 3.0f)
                    wt[t] = 0.0f;
                else
                {
                    float pd = (float)M_PI * d;
                    wt[t] = 3.0f * sinf(pd) * sinf(pd / 3.0f) / (pd * pd);
                }
                sum += wt[t];
            }
            for (int t = 0; t < 6; t++)
                wt[t] /= sum;
            (axis ? r.vBase : r.hBase)[par] = (int)fl - 2;
        }
    }
}

/// Reads the luma of source row y as normalized floats (Y' in [0,1]), native 4:2:0 only
void readLumaRow(const SourceReader &c, uint32_t y, float *Y)
{
    const uint32_t w = c.w;
    const float yScale = c.yScale, yOffset = c.yOffset;
    const uint16_t *py = (const uint16_t *)(c.src[0] + (size_t)y * c.stride[0]);
    uint32_t x0 = 0;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
    if (c.simd)
    {
        const __m128 vs = _mm_set1_ps(yScale), vo = _mm_set1_ps(yOffset);
        const __m128i zero = _mm_setzero_si128();
        for (; x0 + 8 <= w; x0 += 8)
        {
            __m128i v = _mm_loadu_si128((const __m128i *)(py + x0));
            __m128 lo = _mm_cvtepi32_ps(_mm_unpacklo_epi16(v, zero));
            __m128 hi = _mm_cvtepi32_ps(_mm_unpackhi_epi16(v, zero));
            _mm_storeu_ps(Y + x0, _mm_add_ps(_mm_mul_ps(lo, vs), vo));
            _mm_storeu_ps(Y + x0 + 4, _mm_add_ps(_mm_mul_ps(hi, vs), vo));
        }
    }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
    for (uint32_t x = x0; x < w; x++)
        Y[x] = py[x] * yScale + yOffset;
}

/// Reads source row y as normalized floats (Y' in [0,1], C in [-0.5,0.5]). tmp: 2 * (cwN + 8) floats.
void readSourceRow(const SourceReader &c, uint32_t y, float *Y, float *U, float *V, float *tmp)
{
    const uint32_t w = c.w;
    const float yScale = c.yScale, yOffset = c.yOffset, cScale = c.cScale, cOffset = c.cOffset;
    if (c.native)
    {
        readLumaRow(c, y, Y);
        const int cwN = c.cwN, chN = c.chN;
        const int par = y & 1;
        const int j0 = (int)(y >> 1) + c.vBase[par];
        float *tu = tmp + 4, *tv = tmp + (cwN + 8) + 4;
        for (int i = 0; i < cwN; i++)
            tu[i] = tv[i] = 0.0f;
        for (int t = 0; t < 6; t++)
        {
            const float wt = c.vW[par][t];
            if (wt == 0.0f)
                continue;
            int r = j0 + t;
            r = r < 0 ? 0 : (r >= chN ? chN - 1 : r);
            const uint16_t *pu = (const uint16_t *)(c.src[1] + (size_t)r * c.stride[1]);
            const uint16_t *pv = (const uint16_t *)(c.src[2] + (size_t)r * c.stride[2]);
            int i0 = 0;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
            if (c.simd)
            {
                const __m128 vw = _mm_set1_ps(wt);
                const __m128i zero = _mm_setzero_si128();
                for (; i0 + 8 <= cwN; i0 += 8)
                {
                    __m128i a = _mm_loadu_si128((const __m128i *)(pu + i0));
                    __m128i b = _mm_loadu_si128((const __m128i *)(pv + i0));
                    _mm_storeu_ps(tu + i0, _mm_add_ps(_mm_loadu_ps(tu + i0),
                                                      _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(a, zero)), vw)));
                    _mm_storeu_ps(tu + i0 + 4,
                                  _mm_add_ps(_mm_loadu_ps(tu + i0 + 4),
                                             _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpackhi_epi16(a, zero)), vw)));
                    _mm_storeu_ps(tv + i0, _mm_add_ps(_mm_loadu_ps(tv + i0),
                                                      _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(b, zero)), vw)));
                    _mm_storeu_ps(tv + i0 + 4,
                                  _mm_add_ps(_mm_loadu_ps(tv + i0 + 4),
                                             _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpackhi_epi16(b, zero)), vw)));
                }
            }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
            for (int i = i0; i < cwN; i++)
            {
                tu[i] += wt * pu[i];
                tv[i] += wt * pv[i];
            }
        }
        for (int k = 1; k <= 4; k++) // replicate the edges for the horizontal taps
        {
            tu[-k] = tu[0];
            tu[cwN - 1 + k] = tu[cwN - 1];
            tv[-k] = tv[0];
            tv[cwN - 1 + k] = tv[cwN - 1];
        }
        if (c.upsampling == CHROMA_BILINEAR)
        {
            const float h00 = c.hW[0][0] * cScale, h01 = c.hW[0][1] * cScale;
            const float h10 = c.hW[1][0] * cScale, h11 = c.hW[1][1] * cScale;
            const int b0 = c.hBase[0], b1 = c.hBase[1];
            uint32_t xs = 0;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
            if (c.simd)
            {
                // 4 even and 4 odd outputs at a time, interleaved into 8 consecutive pixels
                const __m128 e0 = _mm_set1_ps(h00), e1 = _mm_set1_ps(h01);
                const __m128 o0 = _mm_set1_ps(h10), o1 = _mm_set1_ps(h11);
                const __m128 off = _mm_set1_ps(cOffset);
                for (; xs + 8 <= w; xs += 8)
                {
                    const int k = xs >> 1;
                    for (int ch = 0; ch < 2; ch++)
                    {
                        const float *t = ch ? tv : tu;
                        const float *a = t + k + b0, *b = t + k + b1;
                        __m128 ev = _mm_add_ps(_mm_mul_ps(e0, _mm_loadu_ps(a)), _mm_mul_ps(e1, _mm_loadu_ps(a + 1)));
                        __m128 od = _mm_add_ps(_mm_mul_ps(o0, _mm_loadu_ps(b)), _mm_mul_ps(o1, _mm_loadu_ps(b + 1)));
                        ev = _mm_add_ps(ev, off);
                        od = _mm_add_ps(od, off);
                        float *dstRow = ch ? V : U;
                        _mm_storeu_ps(dstRow + xs, _mm_unpacklo_ps(ev, od));
                        _mm_storeu_ps(dstRow + xs + 4, _mm_unpackhi_ps(ev, od));
                    }
                }
            }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
            for (uint32_t x = xs; x + 1 < w; x += 2)
            {
                const int k = x >> 1;
                const float *a = tu + k + b0, *b = tv + k + b0;
                U[x] = h00 * a[0] + h01 * a[1] + cOffset;
                V[x] = h00 * b[0] + h01 * b[1] + cOffset;
                a = tu + k + b1;
                b = tv + k + b1;
                U[x + 1] = h10 * a[0] + h11 * a[1] + cOffset;
                V[x + 1] = h10 * b[0] + h11 * b[1] + cOffset;
            }
            if (w & 1)
            {
                const uint32_t x = w - 1;
                const int k = x >> 1;
                const float *a = tu + k + b0, *b = tv + k + b0;
                U[x] = h00 * a[0] + h01 * a[1] + cOffset;
                V[x] = h00 * b[0] + h01 * b[1] + cOffset;
            }
            return;
        }
        const float h00 = c.hW[0][0] * cScale, h01 = c.hW[0][1] * cScale, h02 = c.hW[0][2] * cScale,
                    h03 = c.hW[0][3] * cScale, h04 = c.hW[0][4] * cScale, h05 = c.hW[0][5] * cScale;
        const float h10 = c.hW[1][0] * cScale, h11 = c.hW[1][1] * cScale, h12 = c.hW[1][2] * cScale,
                    h13 = c.hW[1][3] * cScale, h14 = c.hW[1][4] * cScale, h15 = c.hW[1][5] * cScale;
        const int b0 = c.hBase[0], b1 = c.hBase[1];
        uint32_t xs = 0;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
        if (c.simd)
        {
            // 4 even and 4 odd outputs at a time, interleaved into 8 consecutive pixels
            const __m128 e0 = _mm_set1_ps(h00), e1 = _mm_set1_ps(h01), e2 = _mm_set1_ps(h02), e3 = _mm_set1_ps(h03),
                         e4 = _mm_set1_ps(h04), e5 = _mm_set1_ps(h05);
            const __m128 o0 = _mm_set1_ps(h10), o1 = _mm_set1_ps(h11), o2 = _mm_set1_ps(h12), o3 = _mm_set1_ps(h13),
                         o4 = _mm_set1_ps(h14), o5 = _mm_set1_ps(h15);
            const __m128 off = _mm_set1_ps(cOffset);
            for (; xs + 8 <= w; xs += 8)
            {
                const int k = xs >> 1;
                for (int ch = 0; ch < 2; ch++)
                {
                    const float *t = ch ? tv : tu;
                    const float *a = t + k + b0, *b = t + k + b1;
                    // same (sequential) summation order as the C version
                    __m128 ev = _mm_add_ps(_mm_mul_ps(e0, _mm_loadu_ps(a)), _mm_mul_ps(e1, _mm_loadu_ps(a + 1)));
                    ev = _mm_add_ps(ev, _mm_mul_ps(e2, _mm_loadu_ps(a + 2)));
                    ev = _mm_add_ps(ev, _mm_mul_ps(e3, _mm_loadu_ps(a + 3)));
                    ev = _mm_add_ps(ev, _mm_mul_ps(e4, _mm_loadu_ps(a + 4)));
                    ev = _mm_add_ps(ev, _mm_mul_ps(e5, _mm_loadu_ps(a + 5)));
                    __m128 od = _mm_add_ps(_mm_mul_ps(o0, _mm_loadu_ps(b)), _mm_mul_ps(o1, _mm_loadu_ps(b + 1)));
                    od = _mm_add_ps(od, _mm_mul_ps(o2, _mm_loadu_ps(b + 2)));
                    od = _mm_add_ps(od, _mm_mul_ps(o3, _mm_loadu_ps(b + 3)));
                    od = _mm_add_ps(od, _mm_mul_ps(o4, _mm_loadu_ps(b + 4)));
                    od = _mm_add_ps(od, _mm_mul_ps(o5, _mm_loadu_ps(b + 5)));
                    ev = _mm_add_ps(ev, off);
                    od = _mm_add_ps(od, off);
                    float *dstRow = ch ? V : U;
                    _mm_storeu_ps(dstRow + xs, _mm_unpacklo_ps(ev, od));
                    _mm_storeu_ps(dstRow + xs + 4, _mm_unpackhi_ps(ev, od));
                }
            }
        }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
        for (uint32_t x = xs; x + 1 < w; x += 2)
        {
            const int k = x >> 1;
            const float *a = tu + k + b0, *b = tv + k + b0;
            U[x] = h00 * a[0] + h01 * a[1] + h02 * a[2] + h03 * a[3] + h04 * a[4] + h05 * a[5] + cOffset;
            V[x] = h00 * b[0] + h01 * b[1] + h02 * b[2] + h03 * b[3] + h04 * b[4] + h05 * b[5] + cOffset;
            a = tu + k + b1;
            b = tv + k + b1;
            U[x + 1] = h10 * a[0] + h11 * a[1] + h12 * a[2] + h13 * a[3] + h14 * a[4] + h15 * a[5] + cOffset;
            V[x + 1] = h10 * b[0] + h11 * b[1] + h12 * b[2] + h13 * b[3] + h14 * b[4] + h15 * b[5] + cOffset;
        }
        if (w & 1)
        {
            const uint32_t x = w - 1;
            const int k = x >> 1;
            const float *a = tu + k + b0, *b = tv + k + b0;
            U[x] = h00 * a[0] + h01 * a[1] + h02 * a[2] + h03 * a[3] + h04 * a[4] + h05 * a[5] + cOffset;
            V[x] = h00 * b[0] + h01 * b[1] + h02 * b[2] + h03 * b[3] + h04 * b[4] + h05 * b[5] + cOffset;
        }
    }
    else
    {
        const uint16_t *py = c.plane[0] + (size_t)y * c.planeStride;
        const uint16_t *pu = c.plane[1] + (size_t)y * c.planeStride;
        const uint16_t *pv = c.plane[2] + (size_t)y * c.planeStride;
        uint32_t x0 = 0;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
        if (c.simd)
        {
            const __m128 ys = _mm_set1_ps(yScale), yo = _mm_set1_ps(yOffset);
            const __m128 cs = _mm_set1_ps(cScale), co = _mm_set1_ps(cOffset);
            const __m128i zero = _mm_setzero_si128();
            for (; x0 + 8 <= w; x0 += 8)
            {
                __m128i a = _mm_loadu_si128((const __m128i *)(py + x0));
                __m128i b = _mm_loadu_si128((const __m128i *)(pu + x0));
                __m128i d = _mm_loadu_si128((const __m128i *)(pv + x0));
                _mm_storeu_ps(Y + x0, _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(a, zero)), ys), yo));
                _mm_storeu_ps(Y + x0 + 4, _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_unpackhi_epi16(a, zero)), ys), yo));
                _mm_storeu_ps(U + x0, _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(b, zero)), cs), co));
                _mm_storeu_ps(U + x0 + 4, _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_unpackhi_epi16(b, zero)), cs), co));
                _mm_storeu_ps(V + x0, _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(d, zero)), cs), co));
                _mm_storeu_ps(V + x0 + 4, _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_unpackhi_epi16(d, zero)), cs), co));
            }
        }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
        for (uint32_t x = x0; x < w; x++)
        {
            Y[x] = py[x] * yScale + yOffset;
            U[x] = pu[x] * cScale + cOffset;
            V[x] = pv[x] * cScale + cOffset;
        }
    }
}

inline void sourceToRGB(const SourceReader &c, float Y, float U, float V, float *e)
{
    e[0] = clampf(Y + c.crR * V, 0.0f, 1.0f);
    e[1] = clampf(Y + c.cbG * U + c.crG * V, 0.0f, 1.0f);
    e[2] = clampf(Y + c.cbB * U, 0.0f, 1.0f);
}

struct Lut3D
{
    const float *lut;
    int N;
    float scaleN;
    bool simd;
    int sR, sG, sB;
    int cornerOff[8][2]; // [order case] -> offsets of the 2nd and 3rd corner
};

enum
{
    LUT3D_NODE = 4
}; // floats per node: R', G', B', padding

void lut3dSetup(Lut3D &l, const float *lut, int N, bool simd)
{
    l.simd = simd;
    l.lut = lut;
    l.N = N;
    l.scaleN = (float)(N - 1);
    l.sB = LUT3D_NODE;
    l.sG = N * LUT3D_NODE;
    l.sR = N * N * LUT3D_NODE;
    const int off[3] = {l.sR, l.sG, l.sB};
    for (int c = 0; c < 8; c++)
    {
        // c: bit0 = r>=g, bit1 = g>=b, bit2 = r>=b
        bool rg = c & 1, gb = c & 2, rb = c & 4;
        int order[3]; // channel indices from largest to smallest fraction
        if (rg && gb)
        {
            order[0] = 0;
            order[1] = 1;
            order[2] = 2;
        }
        else if (rg && rb)
        {
            order[0] = 0;
            order[1] = 2;
            order[2] = 1;
        }
        else if (rg)
        {
            order[0] = 2;
            order[1] = 0;
            order[2] = 1;
        }
        else if (!gb && !rb)
        {
            order[0] = 2;
            order[1] = 1;
            order[2] = 0;
        }
        else if (gb && !rb)
        {
            order[0] = 1;
            order[1] = 2;
            order[2] = 0;
        }
        else
        {
            order[0] = 1;
            order[1] = 0;
            order[2] = 2;
        }
        l.cornerOff[c][0] = off[order[0]];
        l.cornerOff[c][1] = off[order[0]] + off[order[1]];
    }
}

/// Tetrahedral interpolation without branches (corners picked by the order of the fractions),
/// then clamp and conversion to BT.709 Y'CbCr
inline void lut3dLookup(const Lut3D &l, const float *e, float *o)
{
    const int Nm2 = l.N - 2;
    float fr = e[0] * l.scaleN, fg = e[1] * l.scaleN, fb = e[2] * l.scaleN;
    int ir = (int)fr, ig = (int)fg, ib = (int)fb;
    ir = ir > Nm2 ? Nm2 : ir;
    ig = ig > Nm2 ? Nm2 : ig;
    ib = ib > Nm2 ? Nm2 : ib;
    const float dr = fr - ir, dg = fg - ig, db = fb - ib;
    const int c = (dr >= dg) | ((dg >= db) << 1) | ((dr >= db) << 2);
    const float mx = fmax2(dr, fmax2(dg, db));
    const float mn = fmin2(dr, fmin2(dg, db));
    const float md = dr + dg + db - mx - mn;
    const float *c000 = l.lut + ir * l.sR + ig * l.sG + ib * l.sB;
    const float *c1 = c000 + l.cornerOff[c][0];
    const float *c2 = c000 + l.cornerOff[c][1];
    const float *c111 = c000 + l.sR + l.sG + l.sB;
    const float w0 = 1.0f - mx, w1 = mx - md, w2 = md - mn, w3 = mn;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
    if (l.simd)
    {
        __m128 v = _mm_mul_ps(_mm_loadu_ps(c000), _mm_set1_ps(w0));
        v = _mm_add_ps(v, _mm_mul_ps(_mm_loadu_ps(c1), _mm_set1_ps(w1)));
        v = _mm_add_ps(v, _mm_mul_ps(_mm_loadu_ps(c2), _mm_set1_ps(w2)));
        v = _mm_add_ps(v, _mm_mul_ps(_mm_loadu_ps(c111), _mm_set1_ps(w3)));
        v = _mm_min_ps(_mm_max_ps(v, _mm_setzero_ps()), _mm_set1_ps(1.0f));
        float rgb[4];
        _mm_storeu_ps(rgb, v);
        const float Y = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
        o[0] = Y;
        o[1] = (rgb[2] - Y) * (1.0f / 1.8556f);
        o[2] = (rgb[0] - Y) * (1.0f / 1.5748f);
        return;
    }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
    float v[3];
    for (int k = 0; k < 3; k++)
        v[k] = w0 * c000[k] + w1 * c1[k] + w2 * c2[k] + w3 * c111[k];
    encodedToYCbCr(v, o);
}

#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
/// Weighted sum of the 4 tetrahedron corners of lane k (weights broadcast from the registers)
template <int k>
inline __m128 lut3dCorners(const Lut3D &l, const int32_t *ofs, const int32_t *cs, int cor111, __m128 w0, __m128 w1,
                           __m128 w2, __m128 w3)
{
    const float *c000 = l.lut + ofs[k];
    const int *co = l.cornerOff[cs[k]];
    __m128 v = _mm_mul_ps(_mm_loadu_ps(c000), _mm_shuffle_ps(w0, w0, _MM_SHUFFLE(k, k, k, k)));
    v = _mm_add_ps(v, _mm_mul_ps(_mm_loadu_ps(c000 + co[0]), _mm_shuffle_ps(w1, w1, _MM_SHUFFLE(k, k, k, k))));
    v = _mm_add_ps(v, _mm_mul_ps(_mm_loadu_ps(c000 + co[1]), _mm_shuffle_ps(w2, w2, _MM_SHUFFLE(k, k, k, k))));
    v = _mm_add_ps(v, _mm_mul_ps(_mm_loadu_ps(c000 + cor111), _mm_shuffle_ps(w3, w3, _MM_SHUFFLE(k, k, k, k))));
    return v;
}
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

//------------------------------------------------------------------------------
// Row kernels of the apply pass. The SIMD versions keep the exact operation
// order of the C versions, so both paths give identical results.
//------------------------------------------------------------------------------

/// Source row (normalized Y'CbCr) -> R'G'B' -> 3D LUT -> clamp -> BT.709 Y'CbCr.
/// The outputs may be the input buffers (each group is read before it is written).
void mapRow(const SourceReader &rd, const Lut3D &l, const float *Y, const float *U, const float *V, float *oY,
            float *oCb, float *oCr, uint32_t w)
{
    uint32_t x = 0;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
    if (l.simd)
    {
        const __m128 zero = _mm_setzero_ps(), one = _mm_set1_ps(1.0f);
        const __m128 crR = _mm_set1_ps(rd.crR), cbG = _mm_set1_ps(rd.cbG), crG = _mm_set1_ps(rd.crG),
                     cbB = _mm_set1_ps(rd.cbB);
        const __m128 scale = _mm_set1_ps(l.scaleN), nm2 = _mm_set1_ps((float)(l.N - 2));
        const __m128 sR = _mm_set1_ps((float)l.sR), sG = _mm_set1_ps((float)l.sG), sB = _mm_set1_ps((float)l.sB);
        const __m128i bit1 = _mm_set1_epi32(1), bit2 = _mm_set1_epi32(2), bit4 = _mm_set1_epi32(4);
        const __m128 kr = _mm_set1_ps(0.2126f), kg = _mm_set1_ps(0.7152f), kb = _mm_set1_ps(0.0722f);
        const __m128 icb = _mm_set1_ps(1.0f / 1.8556f), icr = _mm_set1_ps(1.0f / 1.5748f);
        const int cor111 = l.sR + l.sG + l.sB;
        alignas(16) int32_t ofs[4];
        alignas(16) int32_t cs[4];
        for (; x + 4 <= w; x += 4)
        {
            const __m128 vy = _mm_loadu_ps(Y + x), vu = _mm_loadu_ps(U + x), vv = _mm_loadu_ps(V + x);
            // LUT coordinates in [0,1]
            const __m128 er = _mm_min_ps(_mm_max_ps(_mm_add_ps(vy, _mm_mul_ps(crR, vv)), zero), one);
            const __m128 eg =
                _mm_min_ps(_mm_max_ps(_mm_add_ps(_mm_add_ps(vy, _mm_mul_ps(cbG, vu)), _mm_mul_ps(crG, vv)), zero), one);
            const __m128 eb = _mm_min_ps(_mm_max_ps(_mm_add_ps(vy, _mm_mul_ps(cbB, vu)), zero), one);
            const __m128 fr = _mm_mul_ps(er, scale), fg = _mm_mul_ps(eg, scale), fb = _mm_mul_ps(eb, scale);
            // values are >= 0: truncation is floor; clamp to N-2 before, like the C version after
            const __m128 ir = _mm_cvtepi32_ps(_mm_cvttps_epi32(_mm_min_ps(fr, nm2)));
            const __m128 ig = _mm_cvtepi32_ps(_mm_cvttps_epi32(_mm_min_ps(fg, nm2)));
            const __m128 ib = _mm_cvtepi32_ps(_mm_cvttps_epi32(_mm_min_ps(fb, nm2)));
            const __m128 dr = _mm_sub_ps(fr, ir), dg = _mm_sub_ps(fg, ig), db = _mm_sub_ps(fb, ib);
            __m128i c = _mm_and_si128(_mm_castps_si128(_mm_cmpge_ps(dr, dg)), bit1);
            c = _mm_or_si128(c, _mm_and_si128(_mm_castps_si128(_mm_cmpge_ps(dg, db)), bit2));
            c = _mm_or_si128(c, _mm_and_si128(_mm_castps_si128(_mm_cmpge_ps(dr, db)), bit4));
            const __m128 mx = _mm_max_ps(dr, _mm_max_ps(dg, db));
            const __m128 mn = _mm_min_ps(dr, _mm_min_ps(dg, db));
            const __m128 md = _mm_sub_ps(_mm_sub_ps(_mm_add_ps(_mm_add_ps(dr, dg), db), mx), mn);
            // node offsets are below 2^24, exact in float (SSE2 has no 32 bit integer multiply)
            const __m128 of = _mm_add_ps(_mm_add_ps(_mm_mul_ps(ir, sR), _mm_mul_ps(ig, sG)), _mm_mul_ps(ib, sB));
            _mm_store_si128((__m128i *)ofs, _mm_cvttps_epi32(of));
            _mm_store_si128((__m128i *)cs, c);
            const __m128 w0 = _mm_sub_ps(one, mx), w1 = _mm_sub_ps(mx, md), w2 = _mm_sub_ps(md, mn), w3 = mn;
            __m128 res[4];
            res[0] = lut3dCorners<0>(l, ofs, cs, cor111, w0, w1, w2, w3);
            res[1] = lut3dCorners<1>(l, ofs, cs, cor111, w0, w1, w2, w3);
            res[2] = lut3dCorners<2>(l, ofs, cs, cor111, w0, w1, w2, w3);
            res[3] = lut3dCorners<3>(l, ofs, cs, cor111, w0, w1, w2, w3);
            for (int k = 0; k < 4; k++)
                res[k] = _mm_min_ps(_mm_max_ps(res[k], zero), one);
            _MM_TRANSPOSE4_PS(res[0], res[1], res[2], res[3]); // -> R, G, B, padding
            const __m128 oy =
                _mm_add_ps(_mm_add_ps(_mm_mul_ps(kr, res[0]), _mm_mul_ps(kg, res[1])), _mm_mul_ps(kb, res[2]));
            _mm_storeu_ps(oY + x, oy);
            _mm_storeu_ps(oCb + x, _mm_mul_ps(_mm_sub_ps(res[2], oy), icb));
            _mm_storeu_ps(oCr + x, _mm_mul_ps(_mm_sub_ps(res[0], oy), icr));
        }
    }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
    for (; x < w; x++)
    {
        float e[3], o[3];
        sourceToRGB(rd, Y[x], U[x], V[x], e);
        lut3dLookup(l, e, o);
        oY[x] = o[0];
        oCb[x] = o[1];
        oCr[x] = o[2];
    }
}

//------------------------------------------------------------------------------
// Fast preview: the Y'CbCr LUT in integer arithmetic, 8 pixels per step in 16
// bit lanes. A source code maps to its LUT position by a multiply (high half)
// and an add: cell << wb | fraction, wb = the fraction bits that fit 15 bits.
// The LUT holds the output codes * 64 as int16, the tetrahedral weights sum to
// 1 << wb: a blend has wb + 6 fractional bits, dithering and quantization are
// an add and a shift.
//------------------------------------------------------------------------------
enum
{
    ILUT_VBITS = 6,
    ILUT_MAX_N = 90
}; // node value fraction bits; node offsets (N * N * 4) must fit int16

struct ILutCtx
{
    const int16_t *lut;
    int N, wb, fbits;    // fraction bits of a position and of a blend (wb + ILUT_VBITS)
    int codeShift;       // codes are shifted up to 16 bits before the multiply
    uint16_t maxCode;    // codes above the nominal range are clamped
    uint16_t mulY, mulC; // position = ((code << codeShift) * mul >> 16) + add, clamped to [0, maxPos]
    int16_t addY, addC;
    int16_t maxPos, Nm2;
    int sR, sG; // node strides in LUT elements (sB = 4)
    int cornerOff[8][2], cor111;
};

/// Sets up the integer lookup for the LUT l (Y'CbCr, N <= ILUT_MAX_N) and the source normalization
void ilutSetup(ILutCtx &c, const Lut3D &l, const int16_t *lut, int bits, float yScale, float yOffset, float cScale,
               float cOffset)
{
    c.lut = lut;
    c.N = l.N;
    int k = 0;
    while ((1 << k) < l.N - 1)
        k++;
    c.wb = 14 - k; // (N - 1) << wb <= 2^14
    c.fbits = c.wb + ILUT_VBITS;
    c.codeShift = 16 - bits;
    c.maxCode = (uint16_t)((1 << bits) - 1);
    c.maxPos = (int16_t)((l.N - 1) << c.wb);
    c.Nm2 = (int16_t)(l.N - 2);
    // position per normalized unit, the codes are scaled by 2^codeShift
    const double unit = (double)((l.N - 1) << c.wb);
    c.mulY = (uint16_t)(std::min)(65535L, lrint(yScale * unit * 65536.0 / (1 << c.codeShift)));
    c.mulC = (uint16_t)(std::min)(65535L, lrint(cScale * unit * 65536.0 / (1 << c.codeShift)));
    c.addY = (int16_t)lrint(yOffset * unit);
    c.addC = (int16_t)lrint((cOffset + 0.5f) * unit);
    c.sR = l.sR;
    c.sG = l.sG;
    memcpy(c.cornerOff, l.cornerOff, sizeof(c.cornerOff));
    c.cor111 = l.sR + l.sG + l.sB;
}

/// C version of a position: identical to the SIMD one
inline int ilutPos(const ILutCtx &c, uint32_t code, uint32_t mul, int add)
{
    code = code > c.maxCode ? c.maxCode : code;
    int p = (int)((((code << c.codeShift) & 0xFFFF) * mul) >> 16) + add;
    p = p < -32768 ? -32768 : (p > 32767 ? 32767 : p); // saturating add
    return p < 0 ? 0 : (p > c.maxPos ? c.maxPos : p);
}

/// C version of one pixel: Y', Cb, Cr with fbits fractional bits
inline void ilutPixelC(const ILutCtx &c, uint32_t cy, uint32_t cu, uint32_t cv, int32_t *out)
{
    const int pr = ilutPos(c, cy, c.mulY, c.addY), pg = ilutPos(c, cu, c.mulC, c.addC),
              pb = ilutPos(c, cv, c.mulC, c.addC);
    int ir = pr >> c.wb, ig = pg >> c.wb, ib = pb >> c.wb;
    ir = ir > c.Nm2 ? c.Nm2 : ir;
    ig = ig > c.Nm2 ? c.Nm2 : ig;
    ib = ib > c.Nm2 ? c.Nm2 : ib;
    const int fr = pr - (ir << c.wb), fg = pg - (ig << c.wb), fb = pb - (ib << c.wb);
    const int cs = (fr >= fg) | ((fg >= fb) << 1) | ((fr >= fb) << 2);
    const int mx = (std::max)(fr, (std::max)(fg, fb)), mn = (std::min)(fr, (std::min)(fg, fb));
    const int md = fr + fg + fb - mx - mn;
    const int w0 = (1 << c.wb) - mx, w1 = mx - md, w2 = md - mn, w3 = mn;
    const int16_t *c0 = c.lut + ir * c.sR + ig * c.sG + ib * 4;
    const int16_t *c1 = c0 + c.cornerOff[cs][0], *c2 = c0 + c.cornerOff[cs][1], *c3 = c0 + c.cor111;
    for (int k = 0; k < 3; k++)
        out[k] = (w0 * c0[k] + w1 * c1[k]) + (w2 * c2[k] + w3 * c3[k]);
}

#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
/// Blend of lane k (0..3) of the weight pairs: Y', Cb, Cr, 0 as int32
template <int k>
inline __m128i ilutCorners(const ILutCtx &c, const int32_t *off, const int16_t *cs, int i, __m128i w01, __m128i w23)
{
    const int16_t *c0 = c.lut + off[i];
    const int *co = c.cornerOff[cs[i]];
    const __m128i a =
        _mm_unpacklo_epi16(_mm_loadl_epi64((const __m128i *)c0), _mm_loadl_epi64((const __m128i *)(c0 + co[0])));
    const __m128i b = _mm_unpacklo_epi16(_mm_loadl_epi64((const __m128i *)(c0 + co[1])),
                                         _mm_loadl_epi64((const __m128i *)(c0 + c.cor111)));
    return _mm_add_epi32(_mm_madd_epi16(a, _mm_shuffle_epi32(w01, _MM_SHUFFLE(k, k, k, k))),
                         _mm_madd_epi16(b, _mm_shuffle_epi32(w23, _MM_SHUFFLE(k, k, k, k))));
}
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

/// One source row of codes -> output luma (8 bit dithered, or 16 bit when out16) and the chroma blends of
/// every pixel (cb, cr). pu, pv: chroma codes, pixel x reads index x >> cshift (cshift 0 or 1).
void mapRowInt(const ILutCtx &c, const uint16_t *py, const uint16_t *pu, const uint16_t *pv, int cshift, uint32_t w,
               const uint16_t *noise, uint8_t *out8, uint16_t *out16, int32_t *cb, int32_t *cr, bool simd)
{
    uint32_t x = 0;
    const int fb = c.fbits;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
    if (simd)
    {
        const __m128i sgn = _mm_set1_epi16((short)0x8000), maxCode = _mm_set1_epi16((short)(c.maxCode ^ 0x8000));
        const __m128i shCode = _mm_cvtsi32_si128(c.codeShift), shWb = _mm_cvtsi32_si128(c.wb);
        const __m128i shF = _mm_cvtsi32_si128(fb), shF16 = _mm_cvtsi32_si128(fb - 8);
        const __m128i mulY = _mm_set1_epi16((short)c.mulY), mulC = _mm_set1_epi16((short)c.mulC);
        const __m128i addY = _mm_set1_epi16(c.addY), addC = _mm_set1_epi16(c.addC);
        const __m128i zero = _mm_setzero_si128(), maxPos = _mm_set1_epi16(c.maxPos), nm2 = _mm_set1_epi16(c.Nm2);
        const __m128i one = _mm_set1_epi16(1), wsum = _mm_set1_epi16((short)(1 << c.wb));
        const __m128i strRG = _mm_set1_epi32((c.sR & 0xFFFF) | (c.sG << 16));
        const __m128i lo = _mm_set1_epi8(16), hi = _mm_set1_epi8((char)235);
        const __m128i round16 = _mm_set1_epi32(1 << (fb - 9)), bias = _mm_set1_epi32(32768),
                      sgn16 = _mm_set1_epi16((short)0x8000);
        alignas(16) int32_t off[8];
        alignas(16) int16_t cs[8];
        auto pos = [&](__m128i code, __m128i mul, __m128i add) {
            // clamp the code (unsigned, via the sign flip), scale to 16 bits, multiply, offset, clamp
            code = _mm_xor_si128(_mm_min_epi16(_mm_xor_si128(code, sgn), maxCode), sgn);
            __m128i p = _mm_adds_epi16(_mm_mulhi_epu16(_mm_sll_epi16(code, shCode), mul), add);
            return _mm_min_epi16(_mm_max_epi16(p, zero), maxPos);
        };
        for (; x + 8 <= w; x += 8)
        {
            const __m128i vy = _mm_loadu_si128((const __m128i *)(py + x));
            __m128i vu, vv;
            if (cshift)
            {
                const __m128i u4 = _mm_loadl_epi64((const __m128i *)(pu + (x >> 1)));
                const __m128i v4 = _mm_loadl_epi64((const __m128i *)(pv + (x >> 1)));
                vu = _mm_unpacklo_epi16(u4, u4);
                vv = _mm_unpacklo_epi16(v4, v4);
            }
            else
            {
                vu = _mm_loadu_si128((const __m128i *)(pu + x));
                vv = _mm_loadu_si128((const __m128i *)(pv + x));
            }
            const __m128i pr = pos(vy, mulY, addY), pg = pos(vu, mulC, addC), pb = pos(vv, mulC, addC);
            const __m128i ir = _mm_min_epi16(_mm_sra_epi16(pr, shWb), nm2);
            const __m128i ig = _mm_min_epi16(_mm_sra_epi16(pg, shWb), nm2);
            const __m128i ib = _mm_min_epi16(_mm_sra_epi16(pb, shWb), nm2);
            const __m128i fr = _mm_sub_epi16(pr, _mm_sll_epi16(ir, shWb));
            const __m128i fg = _mm_sub_epi16(pg, _mm_sll_epi16(ig, shWb));
            const __m128i fbv = _mm_sub_epi16(pb, _mm_sll_epi16(ib, shWb));
            const __m128i mx = _mm_max_epi16(fr, _mm_max_epi16(fg, fbv));
            const __m128i mn = _mm_min_epi16(fr, _mm_min_epi16(fg, fbv));
            const __m128i md = _mm_sub_epi16(_mm_sub_epi16(_mm_add_epi16(_mm_add_epi16(fr, fg), fbv), mx), mn);
            const __m128i w0 = _mm_sub_epi16(wsum, mx), w1 = _mm_sub_epi16(mx, md), w2 = _mm_sub_epi16(md, mn);
            // order case: bit0 fr >= fg, bit1 fg >= fb, bit2 fr >= fb
            __m128i k = _mm_andnot_si128(_mm_cmpgt_epi16(fg, fr), one);
            k = _mm_or_si128(k, _mm_slli_epi16(_mm_andnot_si128(_mm_cmpgt_epi16(fbv, fg), one), 1));
            k = _mm_or_si128(k, _mm_slli_epi16(_mm_andnot_si128(_mm_cmpgt_epi16(fbv, fr), one), 2));
            _mm_store_si128((__m128i *)cs, k);
            // node offsets: ir * sR + ig * sG + ib * 4
            const __m128i rgLo = _mm_unpacklo_epi16(ir, ig), rgHi = _mm_unpackhi_epi16(ir, ig);
            _mm_store_si128((__m128i *)off, _mm_add_epi32(_mm_madd_epi16(rgLo, strRG),
                                                          _mm_slli_epi32(_mm_unpacklo_epi16(ib, zero), 2)));
            _mm_store_si128((__m128i *)(off + 4), _mm_add_epi32(_mm_madd_epi16(rgHi, strRG),
                                                                _mm_slli_epi32(_mm_unpackhi_epi16(ib, zero), 2)));
            const __m128i w01lo = _mm_unpacklo_epi16(w0, w1), w01hi = _mm_unpackhi_epi16(w0, w1);
            const __m128i w23lo = _mm_unpacklo_epi16(w2, mn), w23hi = _mm_unpackhi_epi16(w2, mn);
            __m128i r0 = ilutCorners<0>(c, off, cs, 0, w01lo, w23lo), r1 = ilutCorners<1>(c, off, cs, 1, w01lo, w23lo);
            __m128i r2 = ilutCorners<2>(c, off, cs, 2, w01lo, w23lo), r3 = ilutCorners<3>(c, off, cs, 3, w01lo, w23lo);
            __m128i r4 = ilutCorners<0>(c, off, cs, 4, w01hi, w23hi), r5 = ilutCorners<1>(c, off, cs, 5, w01hi, w23hi);
            __m128i r6 = ilutCorners<2>(c, off, cs, 6, w01hi, w23hi), r7 = ilutCorners<3>(c, off, cs, 7, w01hi, w23hi);
            // transpose: Y', Cb, Cr of 4 pixels each
            __m128 t0 = _mm_castsi128_ps(r0), t1 = _mm_castsi128_ps(r1), t2 = _mm_castsi128_ps(r2),
                   t3 = _mm_castsi128_ps(r3);
            _MM_TRANSPOSE4_PS(t0, t1, t2, t3);
            __m128 u0 = _mm_castsi128_ps(r4), u1 = _mm_castsi128_ps(r5), u2 = _mm_castsi128_ps(r6),
                   u3 = _mm_castsi128_ps(r7);
            _MM_TRANSPOSE4_PS(u0, u1, u2, u3);
            const __m128i yA = _mm_castps_si128(t0), yB = _mm_castps_si128(u0);
            _mm_storeu_si128((__m128i *)(cb + x), _mm_castps_si128(t1));
            _mm_storeu_si128((__m128i *)(cb + x + 4), _mm_castps_si128(u1));
            _mm_storeu_si128((__m128i *)(cr + x), _mm_castps_si128(t2));
            _mm_storeu_si128((__m128i *)(cr + x + 4), _mm_castps_si128(u2));
            if (out16)
            {
                // (Y + round) >> (fbits - 8), saturated to 0..65535 (packs on the value - 32768)
                const __m128i a = _mm_sub_epi32(_mm_sra_epi32(_mm_add_epi32(yA, round16), shF16), bias);
                const __m128i b = _mm_sub_epi32(_mm_sra_epi32(_mm_add_epi32(yB, round16), shF16), bias);
                _mm_storeu_si128((__m128i *)(out16 + x), _mm_xor_si128(_mm_packs_epi32(a, b), sgn16));
            }
            else
            {
                const __m128i nz = _mm_loadu_si128((const __m128i *)(noise + (x & (BN_SIZE - 1)))); // 8 | 64: no wrap
                const __m128i shN = _mm_cvtsi32_si128(fb - 12);
                const __m128i a =
                    _mm_sra_epi32(_mm_add_epi32(yA, _mm_sll_epi32(_mm_unpacklo_epi16(nz, zero), shN)), shF);
                const __m128i b =
                    _mm_sra_epi32(_mm_add_epi32(yB, _mm_sll_epi32(_mm_unpackhi_epi16(nz, zero), shN)), shF);
                __m128i v8 = _mm_packus_epi16(_mm_packs_epi32(a, b), zero);
                v8 = _mm_min_epu8(_mm_max_epu8(v8, lo), hi);
                _mm_storel_epi64((__m128i *)(out8 + x), v8);
            }
        }
    }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
    (void)simd;
    for (; x < w; x++)
    {
        int32_t o[3];
        ilutPixelC(c, py[x], pu[x >> cshift], pv[x >> cshift], o);
        cb[x] = o[1];
        cr[x] = o[2];
        if (out16)
        {
            int32_t v = (o[0] + (1 << (fb - 9))) >> (fb - 8);
            out16[x] = (uint16_t)(v > 65535 ? 65535 : (v < 0 ? 0 : v));
        }
        else
        {
            int32_t v = (o[0] + ((int32_t)noise[x & (BN_SIZE - 1)] << (fb - 12))) >> fb;
            out8[x] = (uint8_t)(v < 16 ? 16 : (v > 235 ? 235 : v));
        }
    }
}

/// Dithered 8 bit (or 16 bit) output chroma of one chroma row: the sum of the two rows' blends at the left
/// column of each site
void chromaOutInt(const ILutCtx &c, const int32_t *cb0, const int32_t *cr0, const int32_t *cb1, const int32_t *cr1,
                  uint32_t cw, const uint16_t *noiseU, const uint16_t *noiseV, uint8_t *outU, uint8_t *outV,
                  uint16_t *out16U, uint16_t *out16V)
{
    const int fb = c.fbits + 1; // two rows
    for (uint32_t cx = 0; cx < cw; cx++)
    {
        const int32_t su = cb0[2 * cx] + cb1[2 * cx], sv = cr0[2 * cx] + cr1[2 * cx];
        if (out16U)
        {
            const int32_t u = (su + (1 << (fb - 9))) >> (fb - 8);
            const int32_t v = (sv + (1 << (fb - 9))) >> (fb - 8);
            out16U[cx] = (uint16_t)(u > 65535 ? 65535 : (u < 0 ? 0 : u));
            out16V[cx] = (uint16_t)(v > 65535 ? 65535 : (v < 0 ? 0 : v));
        }
        else
        {
            const int32_t u = (su + ((int32_t)noiseU[(cx + 16) & (BN_SIZE - 1)] << (fb - 12))) >> fb;
            const int32_t v = (sv + ((int32_t)noiseV[(cx + 48) & (BN_SIZE - 1)] << (fb - 12))) >> fb;
            outU[cx] = (uint8_t)(u < 16 ? 16 : (u > 240 ? 240 : u));
            outV[cx] = (uint8_t)(v < 16 ? 16 : (v > 240 ? 240 : v));
        }
    }
}

/// Dither (blue noise row of 64, starting at noiseOff, a multiple of 16) and quantize to limited range 8 bit:
/// luma scale 219, offset 16, max 235; chroma scale 224, offset 128, max 240
void quantizeRow(const float *in, const float *noise, uint32_t noiseOff, uint8_t *out, uint32_t n, float scale,
                 float offset, int maxCode, bool simd)
{
    uint32_t x = 0;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
    if (simd)
    {
        const __m128 ks = _mm_set1_ps(scale), ko = _mm_set1_ps(offset);
        const __m128i lo = _mm_set1_epi8(16), hi = _mm_set1_epi8((char)maxCode);
        for (; x + 16 <= n; x += 16)
        {
            const float *nz = noise + ((x + noiseOff) & (BN_SIZE - 1)); // 16 | 64: no wrap inside
            __m128i i0 =
                _mm_cvttps_epi32(_mm_add_ps(_mm_add_ps(_mm_mul_ps(ks, _mm_loadu_ps(in + x)), ko), _mm_loadu_ps(nz)));
            __m128i i1 = _mm_cvttps_epi32(
                _mm_add_ps(_mm_add_ps(_mm_mul_ps(ks, _mm_loadu_ps(in + x + 4)), ko), _mm_loadu_ps(nz + 4)));
            __m128i i2 = _mm_cvttps_epi32(
                _mm_add_ps(_mm_add_ps(_mm_mul_ps(ks, _mm_loadu_ps(in + x + 8)), ko), _mm_loadu_ps(nz + 8)));
            __m128i i3 = _mm_cvttps_epi32(
                _mm_add_ps(_mm_add_ps(_mm_mul_ps(ks, _mm_loadu_ps(in + x + 12)), ko), _mm_loadu_ps(nz + 12)));
            __m128i b = _mm_packus_epi16(_mm_packs_epi32(i0, i1), _mm_packs_epi32(i2, i3));
            b = _mm_min_epu8(_mm_max_epu8(b, lo), hi);
            _mm_storeu_si128((__m128i *)(out + x), b);
        }
    }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
    for (; x < n; x++)
    {
        int v = (int)(scale * in[x] + offset + noise[(x + noiseOff) & (BN_SIZE - 1)]); // > 0, truncation == floor
        out[x] = (uint8_t)(v < 16 ? 16 : (v > maxCode ? maxCode : v));
    }
}

/// Chroma: 4:2:0 sited left (MPEG-2), [1 2 1]/4 horizontally on the even columns,
/// average of the two rows, then dither and quantize to limited range 8 bit
void chromaRow420(const float *cb0, const float *cr0, const float *cb1, const float *cr1, const float *noiseU,
                  const float *noiseV, uint8_t *outU, uint8_t *outV, uint32_t w, uint32_t cw, bool simd)
{
    auto one = [&](uint32_t cx) {
        uint32_t x = 2 * cx;
        uint32_t xl = x ? x - 1 : 0;
        uint32_t xr = (x + 1 < w) ? x + 1 : w - 1;
        float u = 0.125f * (cb0[xl] + 2.0f * cb0[x] + cb0[xr] + cb1[xl] + 2.0f * cb1[x] + cb1[xr]);
        float v = 0.125f * (cr0[xl] + 2.0f * cr0[x] + cr0[xr] + cr1[xl] + 2.0f * cr1[x] + cr1[xr]);
        int iu = (int)(224.0f * u + 128.0f + noiseU[(cx + 16) & (BN_SIZE - 1)]);
        int iv = (int)(224.0f * v + 128.0f + noiseV[(cx + 48) & (BN_SIZE - 1)]);
        outU[cx] = (uint8_t)(iu < 16 ? 16 : (iu > 240 ? 240 : iu));
        outV[cx] = (uint8_t)(iv < 16 ? 16 : (iv > 240 ? 240 : iv));
    };
    uint32_t cx = 0;
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
    if (simd)
    {
        // first group in C (left edge), then 4 at a time while x+7 < w
        for (; cx < 4 && cx < cw; cx++)
            one(cx);
        const __m128 two = _mm_set1_ps(2.0f), eighth = _mm_set1_ps(0.125f);
        const __m128 k224 = _mm_set1_ps(224.0f), k128 = _mm_set1_ps(128.0f);
        const __m128i lo = _mm_set1_epi8(16), hi = _mm_set1_epi8((char)240);
        for (; cx + 4 <= cw && 2 * cx + 8 <= w; cx += 4)
        {
            const uint32_t x = 2 * cx;
            __m128 res[2];
            for (int ch = 0; ch < 2; ch++)
            {
                const float *r0 = ch ? cr0 : cb0, *r1 = ch ? cr1 : cb1;
                __m128 a = _mm_loadu_ps(r0 + x), b = _mm_loadu_ps(r0 + x + 4);
                __m128 c = _mm_loadu_ps(r0 + x - 1), d = _mm_loadu_ps(r0 + x + 3);
                const __m128 ev0 = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
                const __m128 rt0 = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
                const __m128 lf0 = _mm_shuffle_ps(c, d, _MM_SHUFFLE(2, 0, 2, 0));
                a = _mm_loadu_ps(r1 + x);
                b = _mm_loadu_ps(r1 + x + 4);
                c = _mm_loadu_ps(r1 + x - 1);
                d = _mm_loadu_ps(r1 + x + 3);
                const __m128 ev1 = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
                const __m128 rt1 = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
                const __m128 lf1 = _mm_shuffle_ps(c, d, _MM_SHUFFLE(2, 0, 2, 0));
                __m128 sum = _mm_add_ps(lf0, _mm_mul_ps(two, ev0));
                sum = _mm_add_ps(sum, rt0);
                sum = _mm_add_ps(sum, lf1);
                sum = _mm_add_ps(sum, _mm_mul_ps(two, ev1));
                sum = _mm_add_ps(sum, rt1);
                res[ch] = _mm_mul_ps(eighth, sum);
            }
            const __m128 nu = _mm_loadu_ps(noiseU + ((cx + 16) & (BN_SIZE - 1))); // 4 | 64: no wrap inside
            const __m128 nv = _mm_loadu_ps(noiseV + ((cx + 48) & (BN_SIZE - 1)));
            __m128i iu = _mm_cvttps_epi32(_mm_add_ps(_mm_add_ps(_mm_mul_ps(k224, res[0]), k128), nu));
            __m128i iv = _mm_cvttps_epi32(_mm_add_ps(_mm_add_ps(_mm_mul_ps(k224, res[1]), k128), nv));
            __m128i bu = _mm_packus_epi16(_mm_packs_epi32(iu, iu), _mm_packs_epi32(iu, iu));
            __m128i bv = _mm_packus_epi16(_mm_packs_epi32(iv, iv), _mm_packs_epi32(iv, iv));
            bu = _mm_min_epu8(_mm_max_epu8(bu, lo), hi);
            bv = _mm_min_epu8(_mm_max_epu8(bv, lo), hi);
            int32_t pu = _mm_cvtsi128_si32(bu), pv = _mm_cvtsi128_si32(bv);
            memcpy(outU + cx, &pu, 4);
            memcpy(outV + cx, &pv, 4);
        }
    }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
    for (; cx < cw; cx++)
        one(cx);
}

} // namespace

//*****************************************************************************
// ADMToneMapper
//*****************************************************************************
//------------------------------------------------------------------------------
// Peak detection from the source luma (Fast preview). The (non constant
// luminance) Y' stands in for the luminance and for maxRGB, saturated
// highlights are underestimated.
//------------------------------------------------------------------------------

/// Y' in [0,1] -> luma (PQ) and maxRGB (linear light, 10000 nits = 1)
inline void peakFromLuma(const FrameParams &fp, bool isPQ, float yv, float &luma, float &mrgb)
{
    if (isPQ)
    {
        luma = yv;
        mrgb = fast_pq_eotf(yv);
    }
    else
    {
        const float ys = hlg_oetf_inv((1 - fp.hlg_lift) * yv + fp.hlg_lift) * (1.0f / 12.0f);
        const float lin = ys > 0.0f ? fp.hlg_max * powf(ys, fp.hlg_gamma) * (SDR_WHITE / 10000.0f) : 0.0f;
        mrgb = clampf(lin, 0.0f, 1.0f);
        luma = fast_pq_eotf_inv_log(mrgb);
    }
}

/// The quantized values one pixel adds to its work group: luma (PQ), maxRGB (linear),
/// and (hist) the histogram bin of the maxRGB PQ value (mpqDirect if >= 0, else from mrgb)
inline void peakQuantize(float luma, float mrgb, float mpqDirect, bool hist, uint32_t &y_pq, uint32_t &m_lin, int &bin)
{
    const float cutoff = 1.0f * 1e-2f;
    m_lin = (uint32_t)(LIN_MAX * mrgb);
    if (luma < cutoff)
        luma *= smoothstepf(0.0f, cutoff, luma);
    y_pq = (uint32_t)(PQ_MAX * luma);
    bin = 0;
    if (hist)
    {
        float mpq = mpqDirect >= 0.0f ? mpqDirect : fast_pq_eotf_inv_log(mrgb);
        bin = ((int)(PQ_MAX * mpq) >> (PQ_BITS - HIST_BITS)) - HIST_BIAS;
        if (bin < 0)
            bin = 0;
        if (bin > HIST_BINS - 1)
            bin = HIST_BINS - 1;
        if (y_pq == 0)
            bin = 0;
    }
}

/// Fast preview: the luma peak values of the source codes, at most 4096 entries (12 bits). Sources of
/// up to 12 bits are indexed by the code: one entry per code, exact. Deeper ones by the code shifted
/// down to 12 bits, each entry computed for the code at the centre of its step.
/// Both values rise with the code (checked when built): the largest values of a work group are those of
/// its largest code, and its black pixels (luma 0) are the codes up to blackCode.
enum
{
    LUMA_TAB_BITS = 12,
    LUMA_TAB_SIZE = 1 << LUMA_TAB_BITS
};
struct PeakLumaTable
{
    bool valid;
    int bits;
    bool isPQ;
    float yScale, yOffset, hlg_lift, hlg_max, hlg_gamma;
    int shift;                 // code >> shift = index
    uint32_t maxIndex;         // codes above the nominal range: clamped, as their normalized value is
    bool monotonic;            // y_pq and m_lin never decrease with the code
    int32_t blackCode;         // monotonic: the largest code with y_pq == 0, -1 if none
    uint64_t e[LUMA_TAB_SIZE]; // y_pq | m_lin << 32: a work group row (16 pixels) sums both at once
    uint8_t bin[LUMA_TAB_SIZE];
};

void peakLumaTableUpdate(PeakLumaTable &t, const FrameParams &fp, bool isPQ, int bits, float yScale, float yOffset)
{
    if (t.valid && t.bits == bits && t.isPQ == isPQ && t.yScale == yScale && t.yOffset == yOffset &&
        (isPQ || (t.hlg_lift == fp.hlg_lift && t.hlg_max == fp.hlg_max && t.hlg_gamma == fp.hlg_gamma)))
        return;
    static_assert(PQ_BITS <= 16 && LIN_BITS <= 16 && HIST_BINS <= 256, "peak values must fit the table");
    const int shift = bits > LUMA_TAB_BITS ? bits - LUMA_TAB_BITS : 0;
    const uint32_t n = 1u << (bits - shift);
    for (uint32_t i = 0; i < n; i++)
    {
        // the source code this entry stands for, normalized exactly like the per pixel paths do it
        const uint32_t code = shift ? ((i << shift) | (1u << (shift - 1))) : i;
        const float yv = clampf(code * yScale + yOffset, 0.0f, 1.0f);
        float luma, mrgb;
        peakFromLuma(fp, isPQ, yv, luma, mrgb);
        uint32_t y_pq, m_lin;
        int bin;
        peakQuantize(luma, mrgb, luma, true, y_pq, m_lin, bin);
        t.e[i] = (uint64_t)y_pq | ((uint64_t)m_lin << 32);
        t.bin[i] = (uint8_t)bin;
    }
    t.shift = shift;
    t.maxIndex = n - 1;
    t.monotonic = true;
    t.blackCode = -1;
    for (uint32_t i = 0; i < n; i++)
    {
        if (i && ((uint32_t)t.e[i] < (uint32_t)t.e[i - 1] || (t.e[i] >> 32) < (t.e[i - 1] >> 32)))
            t.monotonic = false;
        if ((uint32_t)t.e[i] == 0)
            t.blackCode = (int32_t)(((i + 1) << shift) - 1); // the last code of this entry
    }
    if (t.blackCode == (int32_t)(((t.maxIndex + 1) << shift) - 1))
        t.blackCode = 0xFFFF; // the clamped codes above the range are black too
    t.valid = true;
    t.bits = bits;
    t.isPQ = isPQ;
    t.yScale = yScale;
    t.yOffset = yOffset;
    t.hlg_lift = fp.hlg_lift;
    t.hlg_max = fp.hlg_max;
    t.hlg_gamma = fp.hlg_gamma;
}

/// Largest code and count of codes above blackCode among the n codes p[0], p[step], ... (step 1 or 2).
/// avail: samples readable from p.
inline void lumaCodeMaxAbove(const uint16_t *p, uint32_t n, uint32_t step, uint32_t avail, int32_t blackCode, bool simd,
                             uint32_t &maxCode, uint32_t &above)
{
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
    if (simd && n == 16 && step <= 2 && 16 * step <= avail)
    {
        // unsigned 16 bit compares as signed ones after flipping the sign bit; with step 2 the odd lanes
        // become the minimum and are not counted
        const __m128i sgn = _mm_set1_epi16((short)0x8000);
        const __m128i keep = step == 2 ? _mm_set1_epi32(0xFFFF) : _mm_set1_epi32(-1);
        const __m128i thr = _mm_set1_epi16((short)((blackCode < 0 ? 0 : blackCode) ^ 0x8000));
        __m128i mx = _mm_set1_epi16((short)0x8000), cnt = _mm_setzero_si128();
        for (uint32_t k = 0; k < 2 * step; k++)
        {
            const __m128i v = _mm_xor_si128(_mm_and_si128(_mm_loadu_si128((const __m128i *)(p + 8 * k)), keep), sgn);
            mx = _mm_max_epi16(mx, v);
            cnt = _mm_sub_epi16(cnt, _mm_and_si128(_mm_cmpgt_epi16(v, thr), keep)); // +1 (low half) per code above
        }
        mx = _mm_max_epi16(mx, _mm_shuffle_epi32(mx, _MM_SHUFFLE(1, 0, 3, 2)));
        mx = _mm_max_epi16(mx, _mm_shuffle_epi32(mx, _MM_SHUFFLE(2, 3, 0, 1)));
        mx = _mm_max_epi16(mx, _mm_shufflelo_epi16(mx, _MM_SHUFFLE(2, 3, 0, 1)));
        maxCode = ((uint32_t)_mm_cvtsi128_si32(mx) & 0xFFFF) ^ 0x8000;
        if (blackCode < 0)
        {
            above = n;
            return;
        }
        cnt = _mm_sad_epu8(_mm_and_si128(cnt, _mm_set1_epi16(0xFF)), _mm_setzero_si128()); // lanes <= 4
        above = (uint32_t)_mm_cvtsi128_si32(cnt) + (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(cnt, 8));
        return;
    }
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD
    (void)avail;
    (void)simd;
    uint32_t m = 0, a = 0;
    for (uint32_t k = 0; k < n; k++)
    {
        const uint32_t c = p[k * step];
        m = c > m ? c : m;
        a += (int32_t)c > blackCode;
    }
    maxCode = m;
    above = a;
}

struct ADMToneMapperPrivate
{
    int swsFlag;
    uint32_t srcWidth, srcHeight, dstWidth, dstHeight;
    ADM_pixelFormat fromPixFrmt;
    int threads;

    SwsContext *ctxIn;           // source -> YUV444P16
    AVFrame *frameIn, *frameOut; // wrappers (no own buffers) for the threaded sws_scale_frame
    SwsContext *ctxOut;          // YUV444P16 / YUV420P16 -> YV12, only when resizing
    int ctxOutFmt;               // source format of ctxOut
    uint16_t *plane[3];          // YUV444P16 working planes
    int planeStride;             // in samples
    uint16_t *outChroma[2];      // 4:2:0 processing and resizing: 16 bit output chroma planes
    int outChromaStride;         // in samples

    float *rowBuffers; // per thread working rows (source rows, output chroma rows)

    // 3D LUT: encoded source R'G'B' -> encoded target R'G'B' (unclamped),
    // or (fast preview) normalized source Y'CbCr -> target Y'CbCr (clamped)
    int lutSize;
    bool lutYcc;
    float lutMatrix[4]; // YCbCr -> R'G'B' coefficients baked into a Y'CbCr LUT
    float *lut3d;
    int16_t *lut3dInt; // Fast preview: the Y'CbCr LUT as output codes * 64
    int32_t *intRows;  // Fast preview: per thread, the chroma blends of two rows
    bool lutValid;
    FrameParams lutParams;

    GamutLut *gamutLut;
    PeakState peak;
    PeakLumaTable *peakLumaTab; // Fast preview

    bool warnedMatrix;
};

/// 3D LUT nodes per axis of the quality levels
static int lut3dSizeFor(uint32_t quality)
{
    switch (quality)
    {
    case ADM_HDR_QUALITY_FAST:
        return 17; // at most ILUT_MAX_N (integer apply)
    case ADM_HDR_QUALITY_BALANCED:
        return 25;
    default:
        return 65;
    }
}

/**
    \fn  ADMToneMapper
    \brief Ctor
*/
ADMToneMapper::ADMToneMapper(int sws_flag, int sw, int sh, int dw, int dh, ADM_pixelFormat from, ADM_pixelFormat to)
{
    ADM_assert(to == ADM_PIXFRMT_YV12);
    config = new ADMToneMapperConfig();
    priv = new ADMToneMapperPrivate;
    ADMToneMapperPrivate *p = priv;
    p->swsFlag = sws_flag;
    p->srcWidth = sw;
    p->srcHeight = sh;
    p->dstWidth = dw;
    p->dstHeight = dh;
    p->fromPixFrmt = from;
    p->threads = processorCount();
    p->ctxIn = NULL;
    p->frameIn = av_frame_alloc();
    p->frameOut = av_frame_alloc();
    p->ctxOut = NULL;
    p->ctxOutFmt = AV_PIX_FMT_NONE;
    p->planeStride = ADM_IMAGE_ALIGN(sw);
    for (int i = 0; i < 3; i++)
        p->plane[i] = NULL;
    p->outChroma[0] = p->outChroma[1] = NULL;
    p->outChromaStride = ADM_IMAGE_ALIGN((sw + 1) / 2);
    p->rowBuffers = NULL;
    p->lutSize = 0;
    p->lutYcc = false;
    memset(p->lutMatrix, 0, sizeof(p->lutMatrix));
    p->lut3d = NULL;
    p->lut3dInt = NULL;
    p->intRows = NULL;
    p->lutValid = false;
    memset(&p->lutParams, 0, sizeof(p->lutParams));
    p->gamutLut = NULL;
    p->peakLumaTab = NULL;
    p->peak.reset();
    memset(&p->peak.params, 0, sizeof(p->peak.params));
    p->warnedMatrix = false;
}

/**
    \fn  ~ADMToneMapper
    \brief Destructor
*/
ADMToneMapper::~ADMToneMapper()
{
    ADMToneMapperPrivate *p = priv;
    if (p->ctxIn)
        sws_freeContext(p->ctxIn);
    av_frame_free(&p->frameIn);
    av_frame_free(&p->frameOut);
    if (p->ctxOut)
        sws_freeContext(p->ctxOut);
    for (int i = 0; i < 3; i++)
        delete[] p->plane[i];
    delete[] p->outChroma[0];
    delete[] p->outChroma[1];
    delete[] p->rowBuffers;
    delete[] p->lut3d;
    delete[] p->lut3dInt;
    delete[] p->intRows;
    delete p->peakLumaTab;
    gamutLutRelease(p->gamutLut);
    delete p;
    priv = NULL;
    delete config;
}

/**
    \fn toneMap
*/
bool ADMToneMapper::toneMap(ADMImage *sourceImage, ADMImage *destImage)
{
    ADMToneMapperPrivate *p = priv;

    uint32_t method, gamutMode, quality;
    bool peakDetect;
    float percentile, film, targetLuminance;
    config->getConfig(&method, &gamutMode, &peakDetect, &percentile, &film, &quality, &targetLuminance);
    if (quality >= ADM_HDR_QUALITY_NB)
        quality = DEFAULT_QUALITY_HDR;
    // Quality levels. High: Lanczos chroma, 65^3 R'G'B' LUT, peak detection from R'G'B', 4:4:4 output chroma
    // filtered down to 4:2:0. Balanced: bilinear chroma, 25^3 LUT, output chroma taken at the 4:2:0 sites
    // without filtering. Fast preview: peak detection from the source luma (table per code), a 17^3 Y'CbCr ->
    // Y'CbCr LUT applied in integer arithmetic without chroma upsampling (each 2x2 block uses its chroma sample).
    const bool q420 = (quality != ADM_HDR_QUALITY_HIGH);
    const int upsampling = (quality == ADM_HDR_QUALITY_HIGH) ? CHROMA_LANCZOS : CHROMA_BILINEAR;
    const bool lumaPeakTable = (quality == ADM_HDR_QUALITY_FAST); // luma peak values from a table
    const bool yccLut = (quality == ADM_HDR_QUALITY_FAST);        // integer apply

    if (method == ADM_HDR_TONEMAP_DISABLED || method >= ADM_HDR_TONEMAP_NB)
        return false;

    // Only PQ and HLG sources. An untagged transfer with a BT.2020 matrix is assumed to be PQ.
    Transfer trc;
    if (sourceImage->_colorTrc == ADM_COL_TRC_SMPTE2084)
        trc = TRC_PQ;
    else if (sourceImage->_colorTrc == ADM_COL_TRC_ARIB_STD_B67)
        trc = TRC_HLG;
    else if (sourceImage->_colorTrc == ADM_COL_TRC_UNSPECIFIED &&
             (sourceImage->_colorSpace == ADM_COL_SPC_BT2020_NCL || sourceImage->_colorSpace == ADM_COL_SPC_BT2020_CL))
        trc = TRC_PQ;
    else
        return false;

    if (sourceImage->_width != p->srcWidth || sourceImage->_height != p->srcHeight)
        return false;

    const uint32_t w = p->srcWidth, h = p->srcHeight;
    TM_PROF_START
    initStatics();

    //--------------------------------------------------------------------------
    // Source access. 4:2:0 10/12 bit (software decoding) is read directly, with
    // Lanczos (mpv's default cscale) or bilinear chroma upsampling at
    // the tagged chroma location (default: left). Other formats are converted to
    // YUV444P16 by swscale first.
    //--------------------------------------------------------------------------
    int chromaLoc = sourceImage->_chromaLoc;
    if (chromaLoc == ADM_CHROMA_LOC_UNSPECIFIED)
        chromaLoc = ADM_CHROMA_LOC_LEFT;
    const bool fullRange = (sourceImage->_range == ADM_COL_RANGE_JPEG);
    const bool native = (p->fromPixFrmt == ADM_PIXFRMT_YUV420_10BITS || p->fromPixFrmt == ADM_PIXFRMT_YUV420_12BITS);
    const bool resize = (p->dstWidth != w || p->dstHeight != h);
    uint8_t *srcData[3];
    int srcStride[3];
    sourceImage->GetReadPlanes(srcData); // high bit depth images: Y, U, V
    sourceImage->GetPitches(srcStride);
    if ((!native || resize) && !p->plane[0])
    {
        for (int i = 0; i < 3; i++)
            p->plane[i] = new uint16_t[(size_t)p->planeStride * h];
    }
    if (q420 && resize && !p->outChroma[0])
    {
        for (int i = 0; i < 2; i++)
            p->outChroma[i] = new uint16_t[(size_t)p->outChromaStride * ((h + 1) / 2)];
    }
    const size_t rowFloats = 12 * ((size_t)w + 16);
    if (!p->rowBuffers)
        p->rowBuffers = new float[(size_t)p->threads * rowFloats];

    if (!native)
    {
        // The context is used without sws_init_context(): sws_scale_frame() then configures itself
        // from the frame properties (incl. the chroma location), writes into our buffers directly
        // and runs on several threads.
        if (!p->ctxIn)
        {
            p->ctxIn = sws_alloc_context();
            if (!p->ctxIn)
                return false;
            p->ctxIn->flags = p->swsFlag | SWS_ACCURATE_RND;
            p->ctxIn->threads = p->threads;
        }
        AVFrame *fi = p->frameIn, *fo = p->frameOut;
        fi->format = ADMPixFrmt2LAVPixFmt(p->fromPixFrmt);
        fi->width = w;
        fi->height = h;
        fi->color_range = fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        fi->chroma_location = (enum AVChromaLocation)chromaLoc;
        fo->format = AV_PIX_FMT_YUV444P16;
        fo->width = w;
        fo->height = h;
        fo->color_range = fi->color_range;
        fo->chroma_location = fi->chroma_location;
        for (int i = 0; i < 3; i++)
        {
            fi->data[i] = srcData[i];
            fi->linesize[i] = srcStride[i];
            fo->data[i] = (uint8_t *)p->plane[i];
            fo->linesize[i] = p->planeStride * 2;
        }
        if (sws_scale_frame(p->ctxIn, fo, fi) < 0)
        {
            ADM_warning("Tone mapper: cannot convert the source image\n");
            return false;
        }
        TM_PROF("input")
    }

    // YCbCr -> encoded R'G'B'
    float kr, kb;
    if (sourceImage->_colorSpace != ADM_COL_SPC_BT2020_NCL && sourceImage->_colorSpace != ADM_COL_SPC_BT709 &&
        sourceImage->_colorSpace != ADM_COL_SPC_BT470BG && sourceImage->_colorSpace != ADM_COL_SPC_SMPTE170M &&
        sourceImage->_colorSpace != ADM_COL_SPC_SMPTE240M && sourceImage->_colorSpace != ADM_COL_SPC_FCC &&
        sourceImage->_colorSpace != ADM_COL_SPC_UNSPECIFIED && !p->warnedMatrix)
    {
        ADM_warning("Tone mapper: unsupported YCbCr matrix %d, using BT.2020 NCL\n", (int)sourceImage->_colorSpace);
        p->warnedMatrix = true;
    }
    matrixCoeffsFromAdm(sourceImage->_colorSpace, &kr, &kb);
    const float kg = 1.0f - kr - kb;
    const float crR = 2.0f * (1.0f - kr);
    const float cbG = -2.0f * (1.0f - kb) * kb / kg;
    const float crG = -2.0f * (1.0f - kr) * kr / kg;
    const float cbB = 2.0f * (1.0f - kb);

    // Normalization of the samples: Y' in [0,1], C in [-0.5,0.5]
    float yScale, yOffset, cScale, cOffset;
    const int srcBits = native ? (p->fromPixFrmt == ADM_PIXFRMT_YUV420_12BITS ? 12 : 10) : 16; // of the samples read
    {
        const int bits = srcBits;
        const float maxCode = (float)((1 << bits) - 1);
        const float k = (float)(1 << (bits - 8));
        if (fullRange)
        {
            yScale = 1.0f / maxCode;
            yOffset = 0.0f;
            cScale = 1.0f / maxCode;
            cOffset = -(float)(1 << (bits - 1)) / maxCode;
        }
        else
        {
            yScale = 1.0f / (k * 219.0f);
            yOffset = -16.0f / 219.0f;
            cScale = 1.0f / (k * 224.0f);
            cOffset = -128.0f / 224.0f;
        }
    }

    SourceReader reader;
    memset(&reader, 0, sizeof(reader));
    reader.native = native;
    reader.simd = toneMapperUseSimd();
    setupChromaUpsampling(reader, w, h, chromaLoc, upsampling);
    for (int i = 0; i < 3; i++)
    {
        reader.src[i] = srcData[i];
        reader.stride[i] = srcStride[i];
        reader.plane[i] = p->plane[i];
    }
    reader.planeStride = p->planeStride;
    reader.yScale = yScale;
    reader.yOffset = yOffset;
    reader.cScale = cScale;
    reader.cOffset = cOffset;
    reader.crR = crR;
    reader.cbG = cbG;
    reader.crG = crG;
    reader.cbB = cbB;

    //--------------------------------------------------------------------------
    // Source and target color spaces
    //--------------------------------------------------------------------------
    ColorSpace src, dst;
    memset(&src, 0, sizeof(src));
    memset(&dst, 0, sizeof(dst));
    src.primaries = primariesFromAdm(sourceImage->_colorPrim, true);
    src.transfer = trc;
    hdrMetadataFromAdm(sourceImage->_hdrInfo, src.hdr);
    dst.primaries = PRIM_BT709;
    dst.transfer = TRC_BT1886;
    dst.hdr.max_luma = targetLuminance;

    // pl_color_space_infer_map: a black scaled source (HLG) without a tagged black
    // takes the black level of the target. (The HLG peak is only tuned for HDR targets.)
    const bool unknownSrcContrast = !src.hdr.min_luma;
    color_space_infer(dst);
    color_space_infer(src);
    if (unknownSrcContrast && trc == TRC_HLG)
        src.hdr.min_luma = dst.hdr.min_luma;

    // Tone mapping space
    Mat3 space_mat = MAT3_IDENTITY;
    bool use_mast_space = false;
    if (primaries_valid(src.hdr.prim) && !primaries_equal(src.hdr.prim, src.primaries))
    {
        Mat3 m2c = get_color_mapping_matrix(src.hdr.prim, src.primaries);
        use_mast_space = true;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                if (m2c.m[i][j] < -0.01)
                    use_mast_space = false;
        if (use_mast_space)
            space_mat = get_color_mapping_matrix(src.primaries, src.hdr.prim);
    }
    const Primaries src_space = use_mast_space ? src.hdr.prim : src.primaries;

    // Linearization parameters
    FrameParams fp;
    memset(&fp, 0, sizeof(fp));
    fp.transfer = trc;
    {
        float csp_min, csp_max;
        nominal_luma(src, META_HDR10, SCALE_NORM, &csp_min, &csp_max, NULL);
        csp_min = signal_black(csp_min, SCALE_NORM);
        fp.hlg_max = csp_max;
        fp.hlg_gamma = 1.2f * powf(1.111f, log2f(csp_max / HLG_REF));
        fp.hlg_lift = sqrtf(3 * powf(csp_min / csp_max, 1 / fp.hlg_gamma));
        luma_coeffs(src.primaries, fp.luma_src);
    }
    fp.use_mast_space = use_mast_space;
    fp.space_mat = (space_mat);

    //--------------------------------------------------------------------------
    // Peak detection (pl_renderer hdr_update_peak + pl_shader_detect_peak)
    //--------------------------------------------------------------------------
    bool detect = peakDetect;
    {
        float max_peak = (trc == TRC_HLG) ? src.hdr.max_luma : 10000.0f;
        if (max_peak <= dst.hdr.max_luma + 1e-6)
            detect = false;
        if (metadata_contains(src.hdr, META_HDR10PLUS) && metadata_contains(src.hdr, META_CIE_Y))
            detect = false;
        if (method == ADM_HDR_TONEMAP_ST2094_40 && src.hdr.ootf.num_anchors)
            detect = false;
    }
    PeakParams peakParams = {20.0f, 1.0f, 3.0f, percentile, 1.0f};
    if (!detect)
    {
        p->peak.reset();
    }
    else
    {
        if (memcmp(&peakParams, &p->peak.params, sizeof(peakParams)))
        {
            p->peak.reset();
            p->peak.params = peakParams;
        }
        const bool useHistogram = percentile > 0 && percentile < 100;
        // Fast preview: the luma values from a table indexed by the source code
        const PeakLumaTable *lumaTab = NULL;
        if (lumaPeakTable)
        {
            if (!p->peakLumaTab)
            {
                p->peakLumaTab = new PeakLumaTable;
                p->peakLumaTab->valid = false;
            }
            peakLumaTableUpdate(*p->peakLumaTab, fp, trc == TRC_PQ, srcBits, yScale, yOffset);
            lumaTab = p->peakLumaTab;
        }
        float lumaSpace[3];
        luma_coeffs(src_space, lumaSpace);
        // mpv measures after scaling to the display: UHD sources are measured on a 2x2 decimated grid
        const uint32_t dec = (w > 2560) ? 2 : 1;
        const uint32_t mw = (w + dec - 1) / dec, mh = (h + dec - 1) / dec;
        const int blocksX = (mw + WG_SIZE - 1) / WG_SIZE;
        const int blocksY = (mh + WG_SIZE - 1) / WG_SIZE;
        const int nt = p->threads;
        PeakMeasurement *partial = new PeakMeasurement[nt];
        runThreads(nt, [&](int t) {
            const SourceReader rd = reader;
            const FrameParams fpl = fp;
            const bool isPQ = (trc == TRC_PQ), mast = use_mast_space, hist = useHistogram;
            const PeakLumaTable *tab = lumaTab;
            const float lum0 = lumaSpace[0], lum1 = lumaSpace[1], lum2 = lumaSpace[2];
            const uint32_t decl = dec, mwl = mw;
            PeakMeasurement &acc = partial[t];
            acc.clear();
            float *rowY = p->rowBuffers + (size_t)t * rowFloats;
            float *rowU = rowY + w + 16, *rowV = rowU + w + 16, *tmp = rowV + w + 16;
            uint64_t *wgSum = new uint64_t[blocksX], *wgLin = new uint64_t[blocksX];
            uint32_t *wgMax = new uint32_t[blocksX], *wgRgb = new uint32_t[blocksX];
            uint32_t *wgBlack = new uint32_t[blocksX], *wgCount = new uint32_t[blocksX];
            uint32_t *wgHist = useHistogram ? new uint32_t[(size_t)blocksX * HIST_BINS] : NULL;
            for (int by = t; by < blocksY; by += nt)
            {
                memset(wgSum, 0, blocksX * sizeof(uint64_t));
                memset(wgLin, 0, blocksX * sizeof(uint64_t));
                memset(wgMax, 0, blocksX * sizeof(uint32_t));
                memset(wgRgb, 0, blocksX * sizeof(uint32_t));
                memset(wgBlack, 0, blocksX * sizeof(uint32_t));
                memset(wgCount, 0, blocksX * sizeof(uint32_t));
                if (useHistogram)
                    memset(wgHist, 0, (size_t)blocksX * HIST_BINS * sizeof(uint32_t));
                const uint32_t my0 = by * WG_SIZE, my1 = (std::min)(my0 + WG_SIZE, mh);
                for (uint32_t my = my0; my < my1; my++)
                {
                    const uint32_t sy = my * decl;
                    if (tab)
                    {
                        const uint16_t *py = rd.native ? (const uint16_t *)(rd.src[0] + (size_t)sy * rd.stride[0])
                                                       : rd.plane[0] + (size_t)sy * rd.planeStride;
                        const uint64_t *te = tab->e;
                        const uint8_t *tb = tab->bin;
                        const int tshift = tab->shift;
                        const uint32_t tmax = tab->maxIndex;
                        for (int bx = 0; bx < blocksX; bx++)
                        {
                            const uint32_t mx0 = bx * WG_SIZE, mx1 = (std::min)(mx0 + WG_SIZE, mwl), n = mx1 - mx0;
                            const uint16_t *pb = py + (size_t)mx0 * decl;
                            uint32_t *hb = hist ? wgHist + bx * HIST_BINS : NULL;
                            uint64_t acc = 0; // n <= 16: neither half overflows
                            for (uint32_t k = 0; k < n; k++)
                            {
                                uint32_t i = (uint32_t)pb[k * decl] >> tshift;
                                i = i > tmax ? tmax : i;
                                acc += te[i];
                                if (hist)
                                    hb[tb[i]]++;
                            }
                            uint32_t mxPq = 0, mxLin = 0, black = 0;
                            if (tab->monotonic)
                            {
                                uint32_t maxCode, above;
                                lumaCodeMaxAbove(pb, n, decl, w - mx0 * decl, tab->blackCode, rd.simd, maxCode, above);
                                uint32_t i = maxCode >> tshift;
                                i = i > tmax ? tmax : i;
                                mxPq = (uint32_t)te[i];
                                mxLin = (uint32_t)(te[i] >> 32);
                                black = n - above;
                            }
                            else
                            {
                                for (uint32_t k = 0; k < n; k++)
                                {
                                    uint32_t i = (uint32_t)pb[k * decl] >> tshift;
                                    i = i > tmax ? tmax : i;
                                    const uint32_t y_pq = (uint32_t)te[i], m_lin = (uint32_t)(te[i] >> 32);
                                    if (y_pq > mxPq)
                                        mxPq = y_pq;
                                    if (m_lin > mxLin)
                                        mxLin = m_lin;
                                    black += (y_pq == 0);
                                }
                            }
                            wgSum[bx] += (uint32_t)acc;
                            wgLin[bx] += acc >> 32;
                            if (mxPq > wgMax[bx])
                                wgMax[bx] = mxPq;
                            if (mxLin > wgRgb[bx])
                                wgRgb[bx] = mxLin;
                            wgBlack[bx] += black;
                            wgCount[bx] += n;
                        }
                        continue;
                    }
                    readSourceRow(rd, sy, rowY, rowU, rowV, tmp);
                    for (uint32_t mx = 0; mx < mwl; mx++)
                    {
                        const int bx = mx / WG_SIZE;
                        float luma, mrgb; // luma: PQ, mrgb: linear light, 10000 nits = 1
                        float mpqDirect = -1.0f;
                        float e[3], lin[3]; // lin: linear light, 10000 nits = 1
                        sourceToRGB(rd, rowY[mx * decl], rowU[mx * decl], rowV[mx * decl], e);
                        if (isPQ)
                        {
                            for (int k = 0; k < 3; k++)
                                lin[k] = fast_pq_eotf(e[k]);
                            // PQ is monotonic: the PQ value of maxRGB is the largest encoded channel
                            if (!mast)
                                mpqDirect = max3f(e[0], e[1], e[2]);
                        }
                        else
                        {
                            linearizeSource(fpl, e, lin);
                            for (int k = 0; k < 3; k++)
                                lin[k] *= SDR_WHITE / 10000.0f;
                        }
                        if (mast)
                            fpl.space_mat.apply(lin, lin);
                        luma = lum0 * lin[0] + lum1 * lin[1] + lum2 * lin[2];
                        mrgb = clampf(max3f(lin[0], lin[1], lin[2]), 0.0f, 1.0f);
                        luma = fast_pq_eotf_inv_log(clampf(luma, 0.0f, 1.0f));
                        uint32_t y_pq, m_lin;
                        int bin;
                        peakQuantize(luma, mrgb, mpqDirect, hist, y_pq, m_lin, bin);
                        if (hist)
                            wgHist[bx * HIST_BINS + bin]++;
                        wgSum[bx] += y_pq;
                        if (y_pq > wgMax[bx])
                            wgMax[bx] = y_pq;
                        wgLin[bx] += m_lin;
                        if (m_lin > wgRgb[bx])
                            wgRgb[bx] = m_lin;
                        if (y_pq == 0)
                            wgBlack[bx]++;
                        wgCount[bx]++;
                    }
                }
                for (int bx = 0; bx < blocksX; bx++)
                {
                    if (useHistogram)
                    {
                        uint32_t *hb = wgHist + bx * HIST_BINS;
                        hb[0] -= wgBlack[bx];
                        for (int i = 0; i < HIST_BINS; i++)
                            acc.hist[i] += hb[i];
                    }
                    uint32_t num = wgCount[bx] - wgBlack[bx];
                    acc.wg_count++;
                    if (num > 0)
                    {
                        acc.wg_active++;
                        acc.sum_pq += wgSum[bx] / num;
                        acc.sum_lin += wgLin[bx] / num;
                        if (wgMax[bx] > acc.max_pq)
                            acc.max_pq = wgMax[bx];
                        if (wgRgb[bx] > acc.max_rgb)
                            acc.max_rgb = wgRgb[bx];
                    }
                }
            }
            delete[] wgSum;
            delete[] wgLin;
            delete[] wgMax;
            delete[] wgRgb;
            delete[] wgBlack;
            delete[] wgCount;
            delete[] wgHist;
        });
        PeakMeasurement total;
        total.clear();
        for (int t = 0; t < nt; t++)
            total.merge(partial[t]);
        delete[] partial;
        update_peak_state(p->peak, total);
        TM_PROF("peak detect")
    }

    // Authored dynamic metadata takes precedence over the measurement
    if (detect && p->peak.avg_pq)
    {
        const float scene_avg = hdr_rescale(SCALE_PQ, SCALE_NITS, p->peak.scene_avg_pq);
        const float scene_max = hdr_rescale(SCALE_PQ, SCALE_NITS, p->peak.scene_max_pq);
        if (!src.hdr.max_pq_y)
            src.hdr.max_pq_y = fmin2(p->peak.max_y_pq, p->peak.max_pq);
        if (!src.hdr.avg_pq_y)
            src.hdr.avg_pq_y = p->peak.avg_pq;
        if (!src.hdr.scene_avg)
            src.hdr.scene_avg = scene_avg;
        for (int i = 0; i < 3; i++)
            if (!src.hdr.scene_max[i])
                src.hdr.scene_max[i] = scene_max;
    }

    //--------------------------------------------------------------------------
    // Tone mapping parameters (pl_shader_color_map_ex)
    //--------------------------------------------------------------------------
    ToneParams tone;
    memset(&tone, 0, sizeof(tone));
    tone.function = toneFunction(method);
    tone.constants = TONE_CONSTANTS_DEFAULT;
    tone.input_scaling = SCALE_PQ;
    tone.output_scaling = SCALE_PQ;
    tone.ootf = src.hdr.ootf;
    nominal_luma(src, META_ANY, SCALE_PQ, &tone.input_min, &tone.input_max, &tone.input_avg);
    nominal_luma(dst, META_HDR10, SCALE_PQ, &tone.output_min, &tone.output_max, NULL);
    tone_params_infer(tone);
    if (fabs(tone.input_max - tone.output_max) < 1e-6)
        tone.output_max = tone.input_max;
    if (fabs(tone.input_min - tone.output_min) < 1e-6)
        tone.output_min = tone.input_min;
    tone.input_min = signal_black(tone.input_min, tone.input_scaling);
    tone.output_min = signal_black(tone.output_min, tone.output_scaling);
    tone.input_max = fmax2(tone.input_max, tone.output_max);
    {
        const float scene_max = max3f(src.hdr.scene_max[0], src.hdr.scene_max[1], src.hdr.scene_max[2]);
        if (scene_max > 0)
            tone.input_max = fmax2(tone.input_max, hdr_rescale(SCALE_NITS, tone.input_scaling, scene_max));
    }

    // Dynamic tone mapping target ("virtual target" + exposure)
    const float out_min_phys = tone.output_min;
    float dt_exposure = 1.0f;
    float scene_avg = src.hdr.scene_avg;
    if (!(scene_avg > 0) && src.hdr.avg_pq_y > 0)
        scene_avg = hdr_rescale(SCALE_PQ, SCALE_NITS, src.hdr.avg_pq_y);
    if (scene_avg > 0 && tone.input_max > tone.output_max + 1e-4f)
    {
        const float dt_dim = 0.09f, dt_soft = 0.04f;
        const float p_pq = tone.output_max;
        const float s_pq = tone.input_max;
        const float p_nits = hdr_rescale(SCALE_PQ, SCALE_NITS, p_pq);
        const float f_pq = hdr_rescale(SCALE_NITS, SCALE_PQ, scene_avg);
        const float dt_u = p_pq;
        const float dt_v = f_pq - dt_dim;
        const float t_pq = clampf(0.5f * (dt_u + dt_v) + hypotf(0.5f * (dt_u - dt_v), dt_soft), p_pq, s_pq);
        if (t_pq > p_pq + 1e-4f && t_pq < s_pq - 1e-4f)
        {
            const float t_nits = hdr_rescale(SCALE_PQ, SCALE_NITS, t_pq);
            dt_exposure = p_nits / t_nits;
            tone.output_max = t_pq;
            tone.output_min =
                hdr_rescale(SCALE_NITS, SCALE_PQ, hdr_rescale(SCALE_PQ, SCALE_NITS, out_min_phys) / dt_exposure);
        }
    }

    // Gamut mapping parameters
    GamutParams gamut;
    memset(&gamut, 0, sizeof(gamut));
    gamut.mode = gamutMode;
    gamut.constants = GAMUT_CONSTANTS_DEFAULT;
    gamut.input_gamut = src_space;
    gamut.output_gamut = dst.hdr.prim;
    nominal_luma(dst, META_HDR10, SCALE_PQ, &gamut.min_luma, &gamut.max_luma, NULL);
    gamut.min_luma = signal_black(gamut.min_luma, SCALE_PQ);
    if (gamut_bidirectional(gamut.mode) && primaries_compatible(gamut.input_gamut, gamut.output_gamut))
        gamut.output_gamut = primaries_clip(gamut.output_gamut, gamut.input_gamut);

    const bool need_tone_map = !tone_params_noop(tone) || dt_exposure != 1.0f;
    bool need_gamut_map = !gamut_params_noop(gamut);

    Mat3 lms2rgb = ipt_lms2rgb(dst.primaries);
    if (need_gamut_map && gamut.mode == ADM_HDR_GAMUT_SATURATION)
    {
        // libplacebo fast path: reuse the RGB values of the source gamut as is
        lms2rgb = mat3_mul(lms2rgb, ipt_rgb2lms(gamut.output_gamut));
        lms2rgb = mat3_mul(lms2rgb, ipt_lms2rgb(gamut.input_gamut));
        need_gamut_map = false;
    }
    fp.lms2rgb_out = (lms2rgb);
    fp.fast_mat = (mat3_mul(ipt_lms2rgb(dst.primaries), ipt_rgb2lms(src.primaries)));
    fp.rgb2lms = (ipt_rgb2lms(src_space));
    fp.lms2rgb_src = (ipt_lms2rgb(src_space));

    // Mastering peak soft clip
    {
        float mclip = 1.0f;
        const float master_nits = src.hdr.max_luma; // after inference, before the detected values, like libplacebo
        if (master_nits > 0.0f && master_nits < 9999.0f && detect && p->peak.max_y_pq > 0.0f)
        {
            const float measured = hdr_rescale(SCALE_PQ, SCALE_NITS, p->peak.max_y_pq);
            mclip *= 1.0f - smoothstepf(1.1f, 1.4f, measured / master_nits);
        }
        else
        {
            mclip = 0.0f;
        }
        if (mclip > 1e-3f && (need_tone_map || need_gamut_map))
        {
            fp.mclip = mclip;
            fp.m_norm = hdr_rescale(SCALE_NITS, SCALE_NORM, master_nits);
        }
    }

    fp.need_tone_map = need_tone_map;
    if (need_tone_map)
    {
        if (method == ADM_HDR_TONEMAP_CLIP)
        {
            fp.tone_mode = 1;
        }
        else if (method == ADM_HDR_TONEMAP_LINEAR)
        {
            const float gain = tone.constants.exposure;
            const float scale = tone.input_max - tone.input_min;
            fp.tone_mode = 2;
            fp.lin_a = gain / scale;
            fp.lin_b = -gain / scale * tone.input_min;
            fp.lin_c = tone.output_max - tone.output_min;
            fp.lin_d = tone.output_min;
        }
        else
        {
            tone_map_generate(fp.tone_lut, TONE_LUT_SIZE, tone);
        }
        fp.in_min = tone.input_min;
        fp.in_max = tone.input_max;
        fp.out_min = tone.output_min;
        fp.out_max = tone.output_max;
        const float flare_nits = hdr_rescale(SCALE_PQ, SCALE_NITS, tone.output_min);
        fp.flare = flare_nits / 10000.0f;
        fp.film = clampf(film, 0.0f, 2.0f);
        ToneConstants tc = tone.constants;
        tone_fix_constants(tc);
        float knee = tone.input_avg ? tone.input_avg : mixf(tone.input_min, tone.input_max, tc.knee_default);
        knee = clampf(knee, mixf(tone.input_min, tone.input_max, tc.knee_minimum),
                      mixf(tone.input_min, tone.input_max, tc.knee_maximum));
        fp.knee_in = hdr_rescale(SCALE_PQ, SCALE_NITS, knee) / 10000.0f;
        const float knee_out = hdr_rescale(SCALE_PQ, SCALE_NITS, tone_map_sample(knee, tone)) / 10000.0f;
        const float knee_gain = fmax2(knee_out - fp.flare, 1e-9f) / fmax2(fp.knee_in, 1e-9f);
        fp.inv_knee_gain = 1.0f / knee_gain;
        fp.exposure = dt_exposure * 10000.0f / SDR_WHITE;
    }

    fp.need_gamut_map = need_gamut_map;
    if (need_gamut_map)
    {
        if (!p->gamutLut || !gamut_params_equal(p->gamutLut->params, gamut))
        {
            gamutLutRelease(p->gamutLut);
            p->gamutLut = gamutLutAcquire(gamut, p->threads);
        }
        fp.gamut_lut = p->gamutLut;
        fp.g_min_luma = gamut.min_luma;
        fp.g_max_luma = gamut.max_luma;
    }

    // BT.1886 target
    {
        float csp_min, csp_max;
        nominal_luma(dst, META_HDR10, SCALE_NORM, &csp_min, &csp_max, NULL);
        csp_min = signal_black(csp_min, SCALE_NORM);
        const float lb = powf(csp_min, 1 / 2.4f);
        const float lw = powf(csp_max, 1 / 2.4f);
        const float a = powf(lw - lb, 2.4f);
        fp.dst_a_inv = 1.0f / a;
        fp.dst_b = lb / (lw - lb);
    }

    //--------------------------------------------------------------------------
    // (Re)build the 3D LUT if anything changed
    //--------------------------------------------------------------------------
    const int N = lut3dSizeFor(quality);
    if (N != p->lutSize)
    {
        delete[] p->lut3d;
        p->lut3d = NULL;
        delete[] p->lut3dInt;
        p->lut3dInt = NULL;
        p->lutSize = N;
        p->lutValid = false;
    }
    if (!p->lut3d)
        p->lut3d = new float[(size_t)N * N * N * LUT3D_NODE];
    const float yccMatrix[4] = {crR, cbG, crG, cbB};
    if (yccLut != p->lutYcc || (yccLut && memcmp(yccMatrix, p->lutMatrix, sizeof(yccMatrix))))
        p->lutValid = false;
    if (!p->lutValid || !frameParamsClose(fp, p->lutParams))
    {
        const float *glut = need_gamut_map ? p->gamutLut->data : NULL;
        float *lut = p->lut3d;
        runThreads(p->threads, [&](int t) {
            for (int r = t; r < N; r += p->threads)
            {
                for (int g = 0; g < N; g++)
                {
                    for (int b = 0; b < N; b++)
                    {
                        float e[3] = {(float)r / (N - 1), (float)g / (N - 1), (float)b / (N - 1)};
                        float *node = lut + (((size_t)r * N + g) * N + b) * LUT3D_NODE;
                        if (yccLut)
                        {
                            // nodes over normalized Y'CbCr (Cb, Cr shifted by +0.5): the source matrix,
                            // the R'G'B' clamps and the output matrix are baked in
                            float rgb[3], o[3];
                            sourceToRGB(reader, e[0], e[1] - 0.5f, e[2] - 0.5f, rgb);
                            evalPixel(fp, glut, rgb, o);
                            encodedToYCbCr(o, node);
                        }
                        else
                        {
                            evalPixel(fp, glut, e, node);
                        }
                        node[3] = 0.0f;
                    }
                }
            }
        });
        p->lutParams = fp;
        p->lutYcc = yccLut;
        memcpy(p->lutMatrix, yccMatrix, sizeof(yccMatrix));
        if (yccLut)
        {
            // integer copy: output codes * 64 (Y' 16..235, C 16..240, the LUT holds clamped values)
            if (!p->lut3dInt)
                p->lut3dInt = new int16_t[(size_t)N * N * N * LUT3D_NODE];
            const size_t nodes = (size_t)N * N * N;
            for (size_t i = 0; i < nodes; i++)
            {
                const float *f = p->lut3d + i * LUT3D_NODE;
                int16_t *o = p->lut3dInt + i * LUT3D_NODE;
                o[0] = (int16_t)lrintf((219.0f * f[0] + 16.0f) * (1 << ILUT_VBITS));
                o[1] = (int16_t)lrintf((224.0f * f[1] + 128.0f) * (1 << ILUT_VBITS));
                o[2] = (int16_t)lrintf((224.0f * f[2] + 128.0f) * (1 << ILUT_VBITS));
                o[3] = 0;
            }
        }
        p->lutValid = true;
        TM_PROF("3D LUT")
    }

    Lut3D lut3d;
    lut3dSetup(lut3d, p->lut3d, N, reader.simd);
    ILutCtx ilut;
    if (yccLut) // Fast preview: integer apply
    {
        ADM_assert(N <= ILUT_MAX_N);
        ilutSetup(ilut, lut3d, p->lut3dInt, srcBits, yScale, yOffset, cScale, cOffset);
        if (!p->intRows)
            p->intRows = new int32_t[(size_t)p->threads * 4 * (w + 16)];
    }

    if (q420)
    {
        //--------------------------------------------------------------------------
        // Apply, 4:2:0 output: YCbCr -> R'G'B' -> 3D LUT (tetrahedral) -> clamp ->
        // Y'CbCr, or (Fast preview) in one step with the integer Y'CbCr LUT. The
        // chroma is taken at the 4:2:0 sites (left column, mean of the two rows).
        //--------------------------------------------------------------------------
        const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        uint8_t *dY = NULL, *dU = NULL, *dV = NULL;
        int pY = 0, pU = 0, pV = 0;
        if (!resize)
        {
            dY = destImage->GetWritePtr(PLANAR_Y);
            dU = destImage->GetWritePtr(PLANAR_U);
            dV = destImage->GetWritePtr(PLANAR_V);
            pY = destImage->GetPitch(PLANAR_Y);
            pU = destImage->GetPitch(PLANAR_U);
            pV = destImage->GetPitch(PLANAR_V);
        }
        runThreads(p->threads, [&](int t) {
            const SourceReader rd = reader;
            const Lut3D lt = lut3d;
            const bool toPlanes = resize;
            const size_t S = w + 16;
            float *base = p->rowBuffers + (size_t)t * rowFloats;
            float *rowY[2] = {base, base + 3 * S}, *rowU[2] = {base + S, base + 4 * S},
                  *rowV[2] = {base + 2 * S, base + 5 * S};
            float *tmp = base + 6 * S;                   // 2 rows
            float *sU = base + 8 * S, *sV = sU + cw + 4; // 2 * (cw + 4) <= 1 row
            const bool intPath = yccLut;
            int32_t *iRows = intPath ? p->intRows + (size_t)t * 4 * S : NULL;
            for (uint32_t cy = t; cy < ch; cy += p->threads)
            {
                if (intPath)
                {
                    // Fast preview, integer: source codes -> LUT positions -> tetrahedral blend -> dither
                    int32_t *cbRow[2] = {iRows, iRows + 2 * S}, *crRow[2] = {iRows + S, iRows + 3 * S};
                    const uint32_t nr = (2 * cy + 1 < h) ? 2 : 1;
                    for (uint32_t r = 0; r < nr; r++)
                    {
                        const uint32_t y = 2 * cy + r;
                        const uint16_t *py, *pu, *pv;
                        int cshift;
                        if (rd.native)
                        {
                            const uint32_t cr = cy >= (uint32_t)rd.chN ? rd.chN - 1 : cy;
                            py = (const uint16_t *)(rd.src[0] + (size_t)y * rd.stride[0]);
                            pu = (const uint16_t *)(rd.src[1] + (size_t)cr * rd.stride[1]);
                            pv = (const uint16_t *)(rd.src[2] + (size_t)cr * rd.stride[2]);
                            cshift = 1;
                        }
                        else
                        {
                            py = rd.plane[0] + (size_t)y * rd.planeStride;
                            pu = rd.plane[1] + (size_t)y * rd.planeStride;
                            pv = rd.plane[2] + (size_t)y * rd.planeStride;
                            cshift = 0;
                        }
                        // when resizing, the 16 bit luma replaces the source row in place (read before written)
                        mapRowInt(ilut, py, pu, pv, cshift, w, blueNoiseInt + (y & (BN_SIZE - 1)) * BN_SIZE,
                                  toPlanes ? NULL : dY + (size_t)y * pY,
                                  toPlanes ? p->plane[0] + (size_t)y * p->planeStride : NULL, cbRow[r], crRow[r],
                                  lt.simd);
                    }
                    if (nr == 1)
                    {
                        cbRow[1] = cbRow[0];
                        crRow[1] = crRow[0];
                    }
                    chromaOutInt(ilut, cbRow[0], crRow[0], cbRow[1], crRow[1], cw,
                                 blueNoiseInt + ((cy + 32) & (BN_SIZE - 1)) * BN_SIZE,
                                 blueNoiseInt + ((cy + 17) & (BN_SIZE - 1)) * BN_SIZE,
                                 toPlanes ? NULL : dU + (size_t)cy * pU, toPlanes ? NULL : dV + (size_t)cy * pV,
                                 toPlanes ? p->outChroma[0] + (size_t)cy * p->outChromaStride : NULL,
                                 toPlanes ? p->outChroma[1] + (size_t)cy * p->outChromaStride : NULL);
                    continue;
                }
                for (int r = 0; r < 2; r++)
                {
                    const uint32_t y = 2 * cy + r;
                    if (y >= h) // odd height: repeat the last row for chroma
                    {
                        memcpy(rowU[1], rowU[0], w * sizeof(float));
                        memcpy(rowV[1], rowV[0], w * sizeof(float));
                        break;
                    }
                    readSourceRow(rd, y, rowY[r], rowU[r], rowV[r], tmp);
                    mapRow(rd, lt, rowY[r], rowU[r], rowV[r], rowY[r], rowU[r], rowV[r], w); // in place
                    if (toPlanes)
                    {
                        uint16_t *py = p->plane[0] + (size_t)y * p->planeStride;
                        for (uint32_t x = 0; x < w; x++)
                            py[x] = (uint16_t)(clampf((219.0f * rowY[r][x] + 16.0f) * 256.0f, 0.0f, 65535.0f) + 0.5f);
                    }
                    else
                    {
                        quantizeRow(rowY[r], blueNoise + (y & (BN_SIZE - 1)) * BN_SIZE, 0, dY + (size_t)y * pY, w,
                                    219.0f, 16.0f, 235, lt.simd);
                    }
                }
                for (uint32_t cx = 0; cx < cw; cx++)
                {
                    sU[cx] = 0.5f * (rowU[0][2 * cx] + rowU[1][2 * cx]);
                    sV[cx] = 0.5f * (rowV[0][2 * cx] + rowV[1][2 * cx]);
                }
                if (toPlanes)
                {
                    uint16_t *pu = p->outChroma[0] + (size_t)cy * p->outChromaStride;
                    uint16_t *pv = p->outChroma[1] + (size_t)cy * p->outChromaStride;
                    for (uint32_t cx = 0; cx < cw; cx++)
                    {
                        pu[cx] = (uint16_t)(clampf((224.0f * sU[cx] + 128.0f) * 256.0f, 0.0f, 65535.0f) + 0.5f);
                        pv[cx] = (uint16_t)(clampf((224.0f * sV[cx] + 128.0f) * 256.0f, 0.0f, 65535.0f) + 0.5f);
                    }
                }
                else
                {
                    quantizeRow(sU, blueNoise + ((cy + 32) & (BN_SIZE - 1)) * BN_SIZE, 16, dU + (size_t)cy * pU, cw,
                                224.0f, 128.0f, 240, lt.simd);
                    quantizeRow(sV, blueNoise + ((cy + 17) & (BN_SIZE - 1)) * BN_SIZE, 48, dV + (size_t)cy * pV, cw,
                                224.0f, 128.0f, 240, lt.simd);
                }
            }
        });
    }
    else if (!resize)
    {
        //--------------------------------------------------------------------------
        // Apply, 4:4:4 processing: YCbCr -> R'G'B' -> 3D LUT (tetrahedral) -> clamp
        // -> Y'CbCr, then 4:2:0 + dither
        //--------------------------------------------------------------------------
        uint8_t *dY = destImage->GetWritePtr(PLANAR_Y);
        uint8_t *dU = destImage->GetWritePtr(PLANAR_U);
        uint8_t *dV = destImage->GetWritePtr(PLANAR_V);
        const int pY = destImage->GetPitch(PLANAR_Y);
        const int pU = destImage->GetPitch(PLANAR_U);
        const int pV = destImage->GetPitch(PLANAR_V);
        const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
        runThreads(p->threads, [&](int t) {
            const SourceReader rd = reader;
            const Lut3D lt = lut3d;
            float *rowY = p->rowBuffers + (size_t)t * rowFloats;
            float *rowU = rowY + w + 16, *rowV = rowU + w + 16;
            float *cb0 = rowV + w + 16, *cr0 = cb0 + w + 16, *cb1 = cr0 + w + 16, *cr1 = cb1 + w + 16;
            float *tmp = cr1 + w + 16;
            for (uint32_t cy = t; cy < ch; cy += p->threads)
            {
                for (int r = 0; r < 2; r++)
                {
                    uint32_t y = 2 * cy + r;
                    if (y >= h)
                        y = h - 1; // odd height: repeat the last row for chroma
                    readSourceRow(rd, y, rowY, rowU, rowV, tmp);
                    float *cb = r ? cb1 : cb0, *cr = r ? cr1 : cr0;
                    mapRow(rd, lt, rowY, rowU, rowV, rowY, cb, cr, w); // output luma in place
                    if ((2 * cy + r) < h)
                        quantizeRow(rowY, blueNoise + (y & (BN_SIZE - 1)) * BN_SIZE, 0, dY + (size_t)y * pY, w, 219.0f,
                                    16.0f, 235, lt.simd);
                }
                chromaRow420(cb0, cr0, cb1, cr1, blueNoise + ((cy + 32) & (BN_SIZE - 1)) * BN_SIZE,
                             blueNoise + ((cy + 17) & (BN_SIZE - 1)) * BN_SIZE, dU + (size_t)cy * pU,
                             dV + (size_t)cy * pV, w, cw, lt.simd);
            }
        });
    }
    else
    {
        // Resizing: write 16 bit 4:4:4 SDR into the working planes, let swscale scale and subsample
        runThreads(p->threads, [&](int t) {
            const SourceReader rd = reader;
            const Lut3D lt = lut3d;
            float *rowY = p->rowBuffers + (size_t)t * rowFloats;
            float *rowU = rowY + w + 16, *rowV = rowU + w + 16, *tmp = rowV + w + 16;
            for (uint32_t y = t; y < h; y += p->threads)
            {
                readSourceRow(rd, y, rowY, rowU, rowV, tmp);
                mapRow(rd, lt, rowY, rowU, rowV, rowY, rowU, rowV, w); // in place
                uint16_t *py = p->plane[0] + (size_t)y * p->planeStride;
                uint16_t *pu = p->plane[1] + (size_t)y * p->planeStride;
                uint16_t *pv = p->plane[2] + (size_t)y * p->planeStride;
                for (uint32_t x = 0; x < w; x++)
                {
                    py[x] = (uint16_t)(clampf((219.0f * rowY[x] + 16.0f) * 256.0f, 0.0f, 65535.0f) + 0.5f);
                    pu[x] = (uint16_t)(clampf((224.0f * rowU[x] + 128.0f) * 256.0f, 0.0f, 65535.0f) + 0.5f);
                    pv[x] = (uint16_t)(clampf((224.0f * rowV[x] + 128.0f) * 256.0f, 0.0f, 65535.0f) + 0.5f);
                }
            }
        });
    }
    if (resize)
    {
        // Scale (and subsample) the 16 bit SDR planes with swscale
        const int fmt = q420 ? AV_PIX_FMT_YUV420P16 : AV_PIX_FMT_YUV444P16;
        if (p->ctxOut && p->ctxOutFmt != fmt)
        {
            sws_freeContext(p->ctxOut);
            p->ctxOut = NULL;
        }
        if (!p->ctxOut)
        {
            p->ctxOut = sws_getContext(w, h, (AVPixelFormat)fmt, p->dstWidth, p->dstHeight, AV_PIX_FMT_YUV420P,
                                       p->swsFlag, NULL, NULL, NULL);
            if (!p->ctxOut)
                return false;
            p->ctxOutFmt = fmt;
        }
        const uint8_t *srcPl[3] = {(uint8_t *)p->plane[0], (uint8_t *)p->plane[1], (uint8_t *)p->plane[2]};
        int srcPitch[3] = {p->planeStride * 2, p->planeStride * 2, p->planeStride * 2};
        if (q420)
        {
            srcPl[1] = (uint8_t *)p->outChroma[0];
            srcPl[2] = (uint8_t *)p->outChroma[1];
            srcPitch[1] = srcPitch[2] = p->outChromaStride * 2;
        }
        uint8_t *dstData[3] = {destImage->GetWritePtr(PLANAR_Y), destImage->GetWritePtr(PLANAR_U),
                               destImage->GetWritePtr(PLANAR_V)};
        int dstStride[3] = {(int)destImage->GetPitch(PLANAR_Y), (int)destImage->GetPitch(PLANAR_U),
                            (int)destImage->GetPitch(PLANAR_V)};
        sws_scale(p->ctxOut, srcPl, srcPitch, 0, h, dstData, dstStride);
    }

    TM_PROF("apply")
    // Tag the output as SDR, the HDR metadata no longer applies
    destImage->_pixfrmt = ADM_PIXFRMT_YV12;
    destImage->_range = ADM_COL_RANGE_MPEG;
    destImage->_colorPrim = ADM_COL_PRI_BT709;
    destImage->_colorTrc = ADM_COL_TRC_BT709;
    destImage->_colorSpace = ADM_COL_SPC_BT709;
    destImage->_chromaLoc = ADM_CHROMA_LOC_LEFT;
    destImage->_hdrInfo = ADM_HDR_Info();
    return true;
}
// EOF
