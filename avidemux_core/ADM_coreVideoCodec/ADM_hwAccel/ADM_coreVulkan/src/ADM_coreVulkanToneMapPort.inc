/***************************************************************************
    \file ADM_coreVulkanToneMapPort.inc
    \brief Colour science of the Vulkan tone mapper (host side)

    Verbatim copy of the file-internal helpers of
    avidemux_core/ADM_coreImage/src/ADM_toneMapper.cpp (as of upstream commit
    037b81d1d), so that the Vulkan tone mapper computes exactly the same tone
    curves, gamut mapping and peak smoothing as the software one.
    Copied section: colour science helpers ... chroma upsampling weights.
    Left out: frameParamsClose (3D LUT reuse) and evalPixel (the per pixel
    mapping), which runs on the GPU: its GLSL port is mapPixel in
    shaders/tm.comp.
    Keep in sync with ADM_toneMapper.cpp when that file changes.

    Included by ADM_coreVulkanToneMapCore.cpp only, inside namespace admVkTmPort.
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

namespace
{

const float SDR_WHITE    = 203.0f;  // PL_COLOR_SDR_WHITE
const float SDR_CONTRAST = 1000.0f; // PL_COLOR_SDR_CONTRAST
const float HDR_BLACK    = 1e-6f;   // PL_COLOR_HDR_BLACK
const float HLG_PEAK     = 1000.0f; // PL_COLOR_HLG_PEAK
const float HLG_REF      = 1000.0f / SDR_WHITE;

const float PQ_M1 = 2610./4096 * 1./4,
            PQ_M2 = 2523./4096 * 128,
            PQ_C1 = 3424./4096,
            PQ_C2 = 2413./4096 * 32,
            PQ_C3 = 2392./4096 * 32;

const float HLG_A = 0.17883277f,
            HLG_B = 0.28466892f,
            HLG_C = 0.55991073f;

// fminf/fmaxf are library calls unless NaN handling is disabled, these compile to minss/maxss
inline float fmax2(float a, float b) { return a > b ? a : b; }
inline float fmin2(float a, float b) { return a < b ? a : b; }
inline float clampf(float x, float lo, float hi) { return fmin2(fmax2(x, lo), hi); }
inline float mixf(float a, float b, float t) { return a + (b - a) * t; }
inline float max3f(float a, float b, float c) { return fmax2(a, fmax2(b, c)); }
inline float min3f(float a, float b, float c) { return fmin2(a, fmin2(b, c)); }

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
enum { FAST_LUT_BITS = 12, FAST_LUT_SIZE = 1 << FAST_LUT_BITS };
float fastPqEotfLut[FAST_LUT_SIZE + 2];   // x: PQ [0,1]
float fastPqInvLut[FAST_LUT_SIZE + 2];    // index: x^(1/4), x linear [0,1]
float fastPow24Lut[FAST_LUT_SIZE + 2];    // index: x^(1/4), value x^(1/2.4)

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
    if (x <= 0.0f) return fastPqInvLut[0];
    if (x > 1.0f) return pq_eotf_inv(x);
    return lutLerp(fastPqInvLut, sqrtf(sqrtf(x)));
}

/// linear (10000 nits = 1) -> PQ, for x in [0,1], table indexed by the float bits
/// (8 mantissa bits per octave, 2^-32 .. 1), no sqrt: used by the peak detection
enum { LOGPQ_MANT_BITS = 8, LOGPQ_OCTAVES = 32, LOGPQ_SIZE = (LOGPQ_OCTAVES << LOGPQ_MANT_BITS) + 1 };
float fastPqInvLogLut[LOGPQ_SIZE + 1];

void initLogPqLut(void)
{
    for (int i = 0; i <= LOGPQ_SIZE; i++)
    {
        int oct = i >> LOGPQ_MANT_BITS, mant = i & ((1 << LOGPQ_MANT_BITS) - 1);
        double x = ldexp(1.0 + mant / (double)(1 << LOGPQ_MANT_BITS), oct - LOGPQ_OCTAVES);
        if (x > 1.0) x = 1.0;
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
    union { float f; uint32_t u; } v;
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

enum Scaling { SCALE_NORM = 0, SCALE_SQRT, SCALE_NITS, SCALE_PQ };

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
        case SCALE_NORM: return x;
        case SCALE_SQRT: return sqrtf(x);
        case SCALE_NITS: return x * SDR_WHITE;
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

const Mat3 MAT3_IDENTITY = {{{1,0,0},{0,1,0},{0,0,1}}};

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
    double m00 = a.m[0][0], m01 = a.m[0][1], m02 = a.m[0][2],
           m10 = a.m[1][0], m11 = a.m[1][1], m12 = a.m[1][2],
           m20 = a.m[2][0], m21 = a.m[2][1], m22 = a.m[2][2];
    double a00 =  (m11 * m22 - m21 * m12);
    double a01 = -(m01 * m22 - m21 * m02);
    double a02 =  (m01 * m12 - m11 * m02);
    double a10 = -(m10 * m22 - m20 * m12);
    double a11 =  (m00 * m22 - m20 * m02);
    double a12 = -(m00 * m12 - m10 * m02);
    double a20 =  (m10 * m21 - m20 * m11);
    double a21 = -(m00 * m21 - m20 * m01);
    double a22 =  (m00 * m11 - m10 * m01);
    double det = m00 * a00 + m10 * a01 + m20 * a02;
    if (det == 0.0)
        return MAT3_IDENTITY;
    det = 1.0 / det;
    Mat3 r = {{
        { (float)(det * a00), (float)(det * a01), (float)(det * a02) },
        { (float)(det * a10), (float)(det * a11), (float)(det * a12) },
        { (float)(det * a20), (float)(det * a21), (float)(det * a22) },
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
const CieXY CIE_C   = {0.3100f, 0.3160f};
const CieXY CIE_E   = {1.0f/3.0f, 1.0f/3.0f};
const CieXY CIE_DCI = {0.3140f, 0.3510f};

const Primaries PRIM_BT709   = {{0.640f, 0.330f}, {0.300f, 0.600f}, {0.150f, 0.060f}, CIE_D65};
const Primaries PRIM_BT2020  = {{0.708f, 0.292f}, {0.170f, 0.797f}, {0.131f, 0.046f}, CIE_D65};
const Primaries PRIM_BT470M  = {{0.670f, 0.330f}, {0.210f, 0.710f}, {0.140f, 0.080f}, CIE_C};
const Primaries PRIM_BT601_525 = {{0.630f, 0.340f}, {0.310f, 0.595f}, {0.155f, 0.070f}, CIE_D65};
const Primaries PRIM_BT601_625 = {{0.640f, 0.330f}, {0.290f, 0.600f}, {0.150f, 0.060f}, CIE_D65};
const Primaries PRIM_FILM_C  = {{0.681f, 0.319f}, {0.243f, 0.692f}, {0.145f, 0.049f}, CIE_C};
const Primaries PRIM_CIE1931 = {{0.7347f, 0.2653f}, {0.2738f, 0.7174f}, {0.1666f, 0.0089f}, CIE_E};
const Primaries PRIM_DCI_P3  = {{0.680f, 0.320f}, {0.265f, 0.690f}, {0.150f, 0.060f}, CIE_DCI};
const Primaries PRIM_DISPLAY_P3 = {{0.680f, 0.320f}, {0.265f, 0.690f}, {0.150f, 0.060f}, CIE_D65};
const Primaries PRIM_EBU3213 = {{0.630f, 0.340f}, {0.295f, 0.605f}, {0.155f, 0.077f}, CIE_D65};

inline float cie_X(CieXY c) { return c.x / c.y; }
inline float cie_Z(CieXY c) { return (1 - c.x - c.y) / c.y; }

bool cie_xy_equal(CieXY a, CieXY b) { return a.x == b.x && a.y == b.y; }

bool primaries_equal(const Primaries &a, const Primaries &b)
{
    return cie_xy_equal(a.red, b.red) && cie_xy_equal(a.green, b.green) &&
           cie_xy_equal(a.blue, b.blue) && cie_xy_equal(a.white, b.white);
}

float test_point_line(CieXY p, CieXY a, CieXY b)
{
    return (p.x - b.x) * (a.y - b.y) - (a.x - b.x) * (p.y - b.y);
}

bool test_point_gamut(CieXY point, const Primaries &prim)
{
    float d1 = test_point_line(point, prim.red, prim.green),
          d2 = test_point_line(point, prim.green, prim.blue),
          d3 = test_point_line(point, prim.blue, prim.red);
    bool has_neg = d1 < -1e-6f || d2 < -1e-6f || d3 < -1e-6f,
         has_pos = d1 >  1e-6f || d2 >  1e-6f || d3 >  1e-6f;
    return !(has_neg && has_pos);
}

bool primaries_superset(const Primaries &a, const Primaries &b)
{
    return test_point_gamut(b.red, a) && test_point_gamut(b.green, a) && test_point_gamut(b.blue, a);
}

bool primaries_valid(const Primaries &prim)
{
    float d1 = test_point_line(prim.white, prim.red,   prim.green),
          d2 = test_point_line(prim.white, prim.green, prim.blue),
          d3 = test_point_line(prim.white, prim.blue,  prim.red);
    return (d1 >  1e-6f && d2 >  1e-6f && d3 >  1e-6f) ||
           (d1 < -1e-6f && d2 < -1e-6f && d3 < -1e-6f);
}

inline float xy_dist2(CieXY a, CieXY b)
{
    const float dx = a.x - b.x, dy = a.y - b.y;
    return dx * dx + dy * dy;
}

bool primaries_compatible(const Primaries &a, const Primaries &b)
{
    float RR = xy_dist2(a.red, b.red),   RG = xy_dist2(a.red, b.green),   RB = xy_dist2(a.red, b.blue);
    float GR = xy_dist2(a.green, b.red), GG = xy_dist2(a.green, b.green), GB = xy_dist2(a.green, b.blue);
    float BR = xy_dist2(a.blue, b.red),  BG = xy_dist2(a.blue, b.green),  BB = xy_dist2(a.blue, b.blue);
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
    r.red   = clip_point(src.green, src.red, src.blue, dst.green, dst.red, dst.blue);
    r.green = clip_point(src.blue, src.green, src.red, dst.blue, dst.green, dst.red);
    r.blue  = clip_point(src.red, src.blue, src.green, dst.red, dst.blue, dst.green);
    r.white = src.white;
    return r;
}

Mat3 get_rgb2xyz(const Primaries &prim)
{
    Mat3 out;
    float S[3], X[4], Z[4];
    X[0] = cie_X(prim.red);   Z[0] = cie_Z(prim.red);
    X[1] = cie_X(prim.green); Z[1] = cie_Z(prim.green);
    X[2] = cie_X(prim.blue);  Z[2] = cie_Z(prim.blue);
    X[3] = cie_X(prim.white); Z[3] = cie_Z(prim.white);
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
    {  0.401288, 0.650173, -0.051461 },
    { -0.250268, 1.204414,  0.045854 },
    { -0.002079, 0.048952,  0.953127 },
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
    Mat3 tmp = {{{0,0,0},{0,0,0},{0,0,0}}};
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
        {  0.40024, 0.70760, -0.08081 },
        { -0.22630, 1.16532,  0.04570 },
        {  0.00000, 0.00000,  0.91822 },
    }};
    const float c = 0.04f;
    Mat3 m = {{
        { 1 - 2*c,       c,       c },
        {       c, 1 - 2*c,       c },
        {       c,       c, 1 - 2*c },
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
    { 0.4000f,  0.4000f,  0.2000f },
    { 4.4550f, -4.8510f,  0.3960f },
    { 0.8056f,  0.3572f, -1.1628f },
};

const float IPT2LMS[3][3] = {
    { 1.0f,  0.097568930514613919f,  0.2052264331645916f  },
    { 1.0f, -0.11387648547314712f,   0.13321715836999806f },
    { 1.0f,  0.032615109917066409f, -0.67688718306917931f },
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
enum Transfer { TRC_BT1886 = 0, TRC_PQ, TRC_HLG };

struct Ootf
{
    float target_luma;
    float knee_x, knee_y;
    float anchors[15];
    int   num_anchors;
};

struct HdrMetadata
{
    Primaries prim;         // mastering display, all zero if unknown
    float min_luma, max_luma; // nits
    float max_cll, max_fall;  // nits
    float scene_max[3];     // nits, HDR10+ MaxSCL
    float scene_avg;        // nits, HDR10+ average maxRGB
    Ootf  ootf;             // HDR10+ Bezier curve
    float max_pq_y, avg_pq_y; // PQ, CIE Y style dynamic metadata
};

struct ColorSpace
{
    Primaries primaries; // container
    Transfer transfer;
    HdrMetadata hdr;
};

enum MetadataType { META_ANY = 0, META_NONE, META_HDR10, META_HDR10PLUS, META_CIE_Y };

inline bool transfer_is_hdr(Transfer t) { return t == TRC_PQ || t == TRC_HLG; }

bool metadata_contains(const HdrMetadata &d, MetadataType type)
{
    bool has_hdr10 = d.max_luma != 0;
    bool has_hdr10plus = d.scene_avg && (d.scene_max[0] || d.scene_max[1] || d.scene_max[2]);
    bool has_cie_y = d.max_pq_y && d.avg_pq_y;
    switch (type)
    {
        case META_NONE:      return true;
        case META_ANY:       return has_hdr10 || has_hdr10plus || has_cie_y;
        case META_HDR10:     return has_hdr10;
        case META_HDR10PLUS: return has_hdr10plus;
        case META_CIE_Y:     return has_cie_y;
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
    const float max_luma = coeffs[0] * csp.hdr.scene_max[0] +
                           coeffs[1] * csp.hdr.scene_max[1] +
                           coeffs[2] * csp.hdr.scene_max[2];
    const float coef = max_luma / maxscl;
    *out_max = hdr_rescale(SCALE_NITS, scaling, max_luma);
    *out_avg = hdr_rescale(SCALE_NITS, scaling, coef * csp.hdr.scene_avg);
}

void nominal_luma(const ColorSpace &csp, MetadataType metadata, Scaling scaling,
                  float *out_min, float *out_max, float *out_avg)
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
        } else
        {
            const float peak = hdr_rescale(scaling, SCALE_NITS, max_luma);
            min_luma = hdr_rescale(SCALE_NITS, scaling, peak / SDR_CONTRAST);
        }
    }
    if (avg_luma)
        avg_luma = clampf(avg_luma, min_luma, max_luma);
    if (out_min) *out_min = min_luma;
    if (out_max) *out_max = max_luma;
    if (out_avg) *out_avg = avg_luma;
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

const ToneConstants TONE_CONSTANTS_DEFAULT = {
    0.3f, 0.1f, 0.8f, 0.4f, 1.0f,
    1.5f, 0.2f, 0.5f, 0.15f,
    0.5f, 0.3f, 1.0f
};

struct ToneParams;
typedef void (*ToneMapFn)(float *lut, int n, const ToneParams &p);

struct ToneFunction
{
    Scaling   scaling;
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

inline float rescale_in(float x, const ToneParams &p)  { return (x - p.input_min) / (p.input_max - p.input_min); }
inline float rescale(float x, const ToneParams &p)     { return (x - p.input_min) / (p.output_max - p.output_min); }
inline float rescale_out(float x, const ToneParams &p) { return x * (p.output_max - p.output_min) + p.output_min; }

inline float bt1886_eotf(float x, float min, float max)
{
    const float lb = powf(min, 1/2.4f);
    const float lw = powf(max, 1/2.4f);
    return powf((lw - lb) * x + lb, 2.4f);
}

inline float bt1886_oetf(float x, float min, float max)
{
    const float lb = powf(min, 1/2.4f);
    const float lw = powf(max, 1/2.4f);
    return (powf(x, 1/2.4f) - lb) / (lw - lb);
}

void tm_noop(float *, int, const ToneParams &) {}

void st2094_pick_knee(float *out_src_knee, float *out_dst_knee, const ToneParams &p)
{
    const float src_min = hdr_rescale(p.input_scaling,  SCALE_PQ, p.input_min);
    const float src_max = hdr_rescale(p.input_scaling,  SCALE_PQ, p.input_max);
    const float src_avg = hdr_rescale(p.input_scaling,  SCALE_PQ, p.input_avg);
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
    {1,1},
    {1,2,1},
    {1,3,3,1},
    {1,4,6,4,1},
    {1,5,10,10,5,1},
    {1,6,15,20,15,6,1},
    {1,7,21,35,35,21,7,1},
    {1,8,28,56,70,56,28,8,1},
    {1,9,36,84,126,126,84,36,9,1},
    {1,10,45,120,210,252,210,120,45,10,1},
    {1,11,55,165,330,462,462,330,165,55,11,1},
    {1,12,66,220,495,792,924,792,495,220,66,12,1},
    {1,13,78,286,715,1287,1716,1716,1287,715,286,78,13,1},
    {1,14,91,364,1001,2002,3003,3432,3003,2002,1001,364,91,14,1},
    {1,15,105,455,1365,3003,5005,6435,6435,5005,3003,1365,455,105,15,1},
    {1,16,120,560,1820,4368,8008,11440,12870,11440,8008,4368,1820,560,120,16,1},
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
    } else
    {
        float src_knee, dst_knee;
        st2094_pick_knee(&src_knee, &dst_knee, p);
        Kx = src_knee / p.input_max;
        Ky = dst_knee / p.output_max;
        const float slope = Ky / Kx * (1 - Kx) / (1 - Ky);
        N = (int)ceilf(slope);
        if (N < 2) N = 2;
        if (N > 16) N = 16;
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
    } else if (D > T)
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
        } else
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
        { x2*x3*(y2 - y3), x1*x3*(y3 - y1), x1*x2*(y1 - y2) },
        { x3*y3 - x2*y2,   x1*y1 - x3*y3,   x2*y2 - x1*y1   },
        { x3 - x2,         x1 - x3,         x2 - x1         },
    };
    float coeffs[3];
    for (int i = 0; i < 3; i++)
        coeffs[i] = cmat[i][0] * y1 + cmat[i][1] * y2 + cmat[i][2] * y3;

    const float k = 1.0 / (x3*y3*(x1 - x2) + x2*y2*(x3 - x1) + x1*y1*(x2 - x3));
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
            float pb = (2 * tb3 - 3 * tb2 + 1) * ks +
                       (tb3 - 2 * tb2 + tb) * (1 - ks) +
                       (-2 * tb3 + 3 * tb2) * maxLum;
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
    const float phdr = 1 + 32 * powf(p.input_max / 10000, 1/2.4f);
    const float psdr = 1 + 32 * powf(p.output_max / 10000, 1/2.4f);
    for (int i = 0; i < n; i++)
    {
        float x = powf(rescale_in(lut[i], p), 1/2.4f);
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
    const float peak = rescale(p.input_max, p),
                contrast = p.constants.reinhard_contrast,
                offset = (1.0 - contrast) / contrast,
                scale = (peak + offset) / peak;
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
    const float peak = rescale(p.input_max, p),
                j = p.constants.linear_knee;
    const float a = -j*j * (peak - 1.0f) / (j*j - 2.0f * j + peak);
    const float b = (j*j - 2.0f * j * peak + peak) / fmax2(1e-6f, peak - 1.0f);
    const float scale = (b*b + 2.0f * b*j + j*j) / (b - a);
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
    return ((x * (A*x + C*B) + D*E) / (x * (A*x + B) + D*F)) - E/F;
}

void tm_hable(float *lut, int n, const ToneParams &p)
{
    const float peak = p.input_max / p.output_max,
                scale = 1.0f / hable(peak);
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
    const float peak = rescale(p.input_max, p),
                cutoff = p.constants.linear_knee,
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

const ToneFunction TONE_CLIP        = { SCALE_NORM, tm_noop,      tm_noop };
const ToneFunction TONE_ST2094_40   = { SCALE_NITS, tm_st2094_40, NULL };
const ToneFunction TONE_ST2094_10   = { SCALE_NITS, tm_st2094_10, NULL };
const ToneFunction TONE_BT2390      = { SCALE_PQ,   tm_bt2390,    NULL };
const ToneFunction TONE_BT2446A     = { SCALE_NITS, tm_bt2446a,   tm_bt2446a_inv };
const ToneFunction TONE_SPLINE      = { SCALE_PQ,   tm_spline,    tm_spline };
const ToneFunction TONE_REINHARD    = { SCALE_NORM, tm_reinhard,  NULL };
const ToneFunction TONE_MOBIUS      = { SCALE_NORM, tm_mobius,    NULL };
const ToneFunction TONE_HABLE       = { SCALE_NORM, tm_hable,     NULL };
const ToneFunction TONE_GAMMA       = { SCALE_NORM, tm_gamma,     NULL };
const ToneFunction TONE_LINEAR      = { SCALE_PQ,   tm_linear,    tm_linear };
const ToneFunction TONE_LINEARLIGHT = { SCALE_NORM, tm_linear,    tm_linear };

const ToneFunction *toneFunction(uint32_t method)
{
    switch (method)
    {
        case ADM_HDR_TONEMAP_BT2390:       return &TONE_BT2390;
        case ADM_HDR_TONEMAP_BT2446A:      return &TONE_BT2446A;
        case ADM_HDR_TONEMAP_ST2094_40:    return &TONE_ST2094_40;
        case ADM_HDR_TONEMAP_ST2094_10:    return &TONE_ST2094_10;
        case ADM_HDR_TONEMAP_REINHARD:     return &TONE_REINHARD;
        case ADM_HDR_TONEMAP_MOBIUS:       return &TONE_MOBIUS;
        case ADM_HDR_TONEMAP_HABLE:        return &TONE_HABLE;
        case ADM_HDR_TONEMAP_GAMMA:        return &TONE_GAMMA;
        case ADM_HDR_TONEMAP_LINEAR:       return &TONE_LINEAR;
        case ADM_HDR_TONEMAP_LINEAR_LIGHT: return &TONE_LINEARLIGHT;
        case ADM_HDR_TONEMAP_CLIP:         return &TONE_CLIP;
        case ADM_HDR_TONEMAP_SPLINE:
        default:                           return &TONE_SPLINE;
    }
}

void tone_fix_constants(ToneConstants &c)
{
    const float eps = 1e-6f;
    c.knee_adaptation   = clampf(c.knee_adaptation, 0.0f, 1.0f);
    c.knee_minimum      = clampf(c.knee_minimum, eps, 0.5f - eps);
    c.knee_maximum      = clampf(c.knee_maximum, 0.5f + eps, 1.0f - eps);
    c.knee_default      = clampf(c.knee_default, c.knee_minimum, c.knee_maximum);
    c.knee_offset       = clampf(c.knee_offset, 0.5f, 2.0f);
    c.slope_tuning      = clampf(c.slope_tuning, 0.0f, 10.0f);
    c.slope_offset      = clampf(c.slope_offset, 0.0f, 1.0f);
    c.spline_contrast   = clampf(c.spline_contrast, 0.0f, 1.5f);
    c.spline_shoulder   = clampf(c.spline_shoulder, 0.0f, 1.0f);
    c.reinhard_contrast = clampf(c.reinhard_contrast, eps, 1.0f - eps);
    c.linear_knee       = clampf(c.linear_knee, eps, 1.0f - eps);
    c.exposure          = clampf(c.exposure, eps, 10.0f);
}

bool tone_params_noop(const ToneParams &p)
{
    float in_min = hdr_rescale(p.input_scaling, SCALE_NITS, p.input_min);
    float in_max = hdr_rescale(p.input_scaling, SCALE_NITS, p.input_max);
    float out_min = hdr_rescale(p.output_scaling, SCALE_NITS, p.output_min);
    float out_max = hdr_rescale(p.output_scaling, SCALE_NITS, p.output_max);
    bool can_inverse = p.function->map_inverse != NULL;
    return fabs(in_min - out_min) < 1e-4 &&
           in_max < out_max + 1e-2 &&
           (out_max < in_max + 1e-2 || !can_inverse);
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
    fixed.input_min  = hdr_rescale(params.input_scaling,  fun->scaling, fixed.input_min);
    fixed.input_max  = hdr_rescale(params.input_scaling,  fun->scaling, fixed.input_max);
    fixed.input_avg  = hdr_rescale(params.input_scaling,  fun->scaling, fixed.input_avg);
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

const GamutConstants GAMUT_CONSTANTS_DEFAULT = { 1.80f, 0.70f, 0.35f, 0.30f, 0.80f };

struct GamutParams
{
    uint32_t mode;
    GamutConstants constants;
    Primaries input_gamut, output_gamut;
    float min_luma, max_luma; // PQ
};

enum { GAMUT_LUT_I = 48, GAMUT_LUT_C = 32, GAMUT_LUT_H = 256 };

struct RGBf { float R, G, B; };
struct IPTf { float I, P, T; };
struct IChf { float I, C, h; };

inline IChf ipt2ich(IPTf c)
{
    IChf r = { c.I, sqrtf(c.P * c.P + c.T * c.T), atan2f(c.T, c.P) };
    return r;
}

inline IPTf ich2ipt(IChf c)
{
    IPTf r = { c.I, c.C * cosf(c.h), c.C * sinf(c.h) };
    return r;
}

enum { GM_PQ_LUT_SIZE = 1024 };
float gm_pq_eotf_lut[GM_PQ_LUT_SIZE + 1];

inline float gm_pq_eotf(float x)
{
    float idxf  = fmin2(fmax2(x, 0.0f), 1.0f) * (GM_PQ_LUT_SIZE - 1);
    int ipart   = (int)floorf(idxf);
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
    base.min_rgb  = gm_pq_eotf(params.min_luma) - epsilon;
    base.max_rgb  = gm_pq_eotf(params.max_luma) + epsilon;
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
    if (Lp < g.min_luma || Lp > g.max_luma ||
        Mp < g.min_luma || Mp > g.max_luma ||
        Sp < g.min_luma || Sp > g.max_luma)
        return false;
    const float L = gm_pq_eotf(Lp), M = gm_pq_eotf(Mp), S = gm_pq_eotf(Sp);
    const float R = g.lms2rgb.m[0][0] * L + g.lms2rgb.m[0][1] * M + g.lms2rgb.m[0][2] * S;
    const float G = g.lms2rgb.m[1][0] * L + g.lms2rgb.m[1][1] * M + g.lms2rgb.m[1][2] * S;
    const float B = g.lms2rgb.m[2][0] * L + g.lms2rgb.m[2][1] * M + g.lms2rgb.m[2][2] * S;
    return R >= g.min_rgb && R <= g.max_rgb &&
           G >= g.min_rgb && G <= g.max_rgb &&
           B >= g.min_rgb && B <= g.max_rgb;
}

inline IChf mix_exp(IChf c, float x, float gamma, float base)
{
    IChf r = { base + (c.I - base) * powf(x, gamma), c.C * x, c.h };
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
        r.I = g.min_luma; r.C = 0; r.h = h;
        return r;
    }
    if (I >= g.max_luma)
    {
        r.I = g.max_luma; r.C = 0; r.h = h;
        return r;
    }
    const float maxDI = I * GM_MAX_DELTA;
    r.I = I; r.C = (Cmin + Cmax) / 2; r.h = h;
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

    IChf lo = { g.min_luma, 0, hue };
    IChf hi = { g.max_luma, 0, hue };
    float de = hi.I - lo.I;
    IChf a = { lo.I + invphi2 * de, 0, 0 };
    IChf b = { lo.I + invphi  * de, 0, 0 };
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
        } else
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
        IPTf r = { g.min_luma, 0, 0 };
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
    const float a = -j*j * (peak - 1.0f) / (j*j - 2.0f * j + peak);
    const float b = (j*j - 2.0f * j * peak + peak) / fmax2(1e-6f, peak - 1.0f);
    const float scale = (b*b + 2.0f * b*j + j*j) / (b - a);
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
        case ADM_HDR_GAMUT_ABSOLUTE:
            {
                Mat3 m;
                m = (get_adaptation_matrix(params.output_gamut.white, params.input_gamut.white));
                for (int i = 0; i < count; i++)
                {
                    RGBf rgb = ipt2rgb(it[i], dst);
                    float v[3] = { rgb.R, rgb.G, rgb.B };
                    m.apply(v, v);
                    RGBf o = { v[0], v[1], v[2] };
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
        case ADM_HDR_GAMUT_LINEAR:
            {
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
        case ADM_HDR_GAMUT_DARKEN:
            {
                const RGBf points[6] = {
                    {1, 0, 0}, {0, 1, 0}, {0, 0, 1},
                    {0, 1, 1}, {1, 0, 1}, {1, 1, 0},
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
    if (n > 64) n = 64;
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
    if (n < 1) n = 1;
    if (n > 64) n = 64;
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
           primaries_equal(a.input_gamut, b.input_gamut) &&
           primaries_equal(a.output_gamut, b.output_gamut) &&
           !memcmp(&a.constants, &b.constants, sizeof(a.constants));
}

void gamutLutRelease(GamutLut *lut)
{
    if (!lut) return;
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
            delete [] lut->data;
            delete lut;
        }
    }
    gamutLutMutex.unlock();
}

void initGamutPqLut(void)
{
    static bool done = false;
    if (done) return;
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
                IChf ich = { mixf(params.min_luma, params.max_luma, Ix), mixf(0.0f, 0.5f, Cx), mixf(-M_PI, M_PI, hx) };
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
    if (n > GAMUT_LUT_H) n = GAMUT_LUT_H;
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
        delete [] evicted->data;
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
    int iI = (int)fI; if (iI > GAMUT_LUT_I - 2) iI = GAMUT_LUT_I - 2;
    int iC = (int)fC; if (iC > GAMUT_LUT_C - 2) iC = GAMUT_LUT_C - 2;
    int iH = (int)fH; if (iH > GAMUT_LUT_H - 2) iH = GAMUT_LUT_H - 2;
    float dI = fI - iI, dC = fC - iC, dH = fH - iH;
    const int sI = 3, sC = GAMUT_LUT_I * 3, sH = GAMUT_LUT_C * GAMUT_LUT_I * 3;
    const float *p = lut + iH * sH + iC * sC + iI * sI;
    for (int k = 0; k < 3; k++)
    {
        float c00 = mixf(p[k],           p[k + sI],           dI);
        float c01 = mixf(p[k + sC],      p[k + sC + sI],      dI);
        float c10 = mixf(p[k + sH],      p[k + sH + sI],      dI);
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
enum { BN_SIZEB = 6, BN_SIZE = 1 << BN_SIZEB, BN_SIZE2 = BN_SIZE * BN_SIZE };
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
            gauss[BN_XY(gx, gy)] =
                gauss[BN_XY(gy, gx)] =
                gauss[BN_XY(gx, gauss_size - 1 - gy)] =
                gauss[BN_XY(gy, gauss_size - 1 - gx)] =
                gauss[BN_XY(gauss_size - 1 - gx, gy)] =
                gauss[BN_XY(gauss_size - 1 - gy, gx)] =
                gauss[BN_XY(gauss_size - 1 - gx, gauss_size - 1 - gy)] =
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
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; // xorshift32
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
    delete [] gauss;
    delete [] gaussmat;
    delete [] randomat;
    delete [] unimat;
    delete [] calcmat;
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
    PQ_BITS   = 14,
    PQ_MAX    = (1 << PQ_BITS) - 1,
    LIN_BITS  = 16,
    LIN_MAX   = (1 << LIN_BITS) - 1,
    HIST_BITS = 7,
    HIST_BIAS = 1 << (HIST_BITS - 1),
    HIST_BINS = (1 << HIST_BITS) - HIST_BIAS,
    WG_SIZE   = 16  // work group: 16x16 pixels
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
    void clear(void) { memset(this, 0, sizeof(*this)); }
    void merge(const PeakMeasurement &o)
    {
        wg_count += o.wg_count;
        wg_active += o.wg_active;
        sum_pq += o.sum_pq;
        sum_lin += o.sum_lin;
        if (o.max_pq > max_pq) max_pq = o.max_pq;
        if (o.max_rgb > max_rgb) max_rgb = o.max_rgb;
        for (int i = 0; i < HIST_BINS; i++)
            hist[i] += o.hist[i];
    }
};

struct PeakState
{
    float avg_pq, max_pq, scene_avg_pq, scene_max_pq, max_y_pq; // avg_pq == 0 means no data
    PeakParams params;
    void reset(void) { avg_pq = max_pq = scene_avg_pq = scene_max_pq = max_y_pq = 0; }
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
        const uint64_t count_low  = sum;
        const uint64_t count_high = next + 1;
        const float pq_low  = (float)HIST_PQ(i) / PQ_MAX;
        float pq_high       = (float)HIST_PQ(i + 1) / PQ_MAX;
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
    } else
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
    } else
    {
        const float epsilon = 1.0f / PQ_MAX;
        if (fabsf(avg_pq - st.avg_pq) < epsilon) avg_pq = st.avg_pq;
        if (fabsf(max_pq - st.max_pq) < epsilon) max_pq = st.max_pq;
        if (fabsf(scene_avg_pq - st.scene_avg_pq) < epsilon) scene_avg_pq = st.scene_avg_pq;
        if (fabsf(scene_max_pq - st.scene_max_pq) < epsilon) scene_max_pq = st.scene_max_pq;
        if (fabsf(max_y_pq - st.max_y_pq) < epsilon) max_y_pq = st.max_y_pq;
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
enum { TONE_LUT_SIZE = 256 };

struct FrameParams
{
    // linearization of the source
    int32_t transfer;
    float hlg_max, hlg_gamma, hlg_lift;
    float luma_src[3];          // container luma coefficients (HLG OOTF)
    // tone mapping space (mastering primaries or container)
    int32_t use_mast_space;
    Mat3 space_mat;            // container -> mastering
    Mat3 rgb2lms;              // of the tone mapping space
    Mat3 lms2rgb_src;          // of the tone mapping space
    Mat3 lms2rgb_out;          // LMS -> target RGB (includes the saturation fast path)
    Mat3 fast_mat;             // container RGB -> target RGB, if neither tone nor gamut mapping
    // mastering peak soft clip
    float mclip, m_norm;
    // tone mapping
    int32_t need_tone_map;
    int32_t tone_mode;          // 0: LUT, 1: clip, 2: linear (libplacebo's exact GLSL fast paths)
    float lin_a, lin_b, lin_c, lin_d;
    float tone_lut[TONE_LUT_SIZE];
    float in_min, in_max, out_min, out_max;
    float flare, knee_in, inv_knee_gain, film, exposure;
    // gamut mapping
    int32_t need_gamut_map;
    const void *gamut_lut;      // identity of the gamut LUT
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
    if (i > TONE_LUT_SIZE - 2) i = TONE_LUT_SIZE - 2;
    return mixf(fp.tone_lut[i], fp.tone_lut[i + 1], t - i);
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
        rgb[0] *= g; rgb[1] *= g; rgb[2] *= g;
    } else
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
        case ADM_COL_PRI_BT709:     return PRIM_BT709;
        case ADM_COL_PRI_BT470M:    return PRIM_BT470M;
        case ADM_COL_PRI_BT470BG:   return PRIM_BT601_625;
        case ADM_COL_PRI_SMPTE170M:
        case ADM_COL_PRI_SMPTE240M: return PRIM_BT601_525;
        case ADM_COL_PRI_FILM:      return PRIM_FILM_C;
        case ADM_COL_PRI_BT2020:    return PRIM_BT2020;
        case ADM_COL_PRI_SMPTE428:  return PRIM_CIE1931;
        case ADM_COL_PRI_SMPTE431:  return PRIM_DCI_P3;
        case ADM_COL_PRI_SMPTE432:  return PRIM_DISPLAY_P3;
        case ADM_COL_PRI_EBU3213:   return PRIM_EBU3213;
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
        case ADM_COL_SPC_BT709:     *kr = 0.2126f; *kb = 0.0722f; break;
        case ADM_COL_SPC_BT470BG:
        case ADM_COL_SPC_SMPTE170M: *kr = 0.2990f; *kb = 0.1140f; break;
        case ADM_COL_SPC_SMPTE240M: *kr = 0.2120f; *kb = 0.0870f; break;
        case ADM_COL_SPC_FCC:       *kr = 0.3000f; *kb = 0.1100f; break;
        default:                    *kr = 0.2627f; *kb = 0.0593f; break; // BT.2020 NCL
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
        p.red.x   = in.primaries[0][0]; p.red.y   = in.primaries[0][1];
        p.green.x = in.primaries[1][0]; p.green.y = in.primaries[1][1];
        p.blue.x  = in.primaries[2][0]; p.blue.y  = in.primaries[2][1];
        p.white.x = in.whitePoint[0];   p.white.y = in.whitePoint[1];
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
        if (in.hdr10PlusAppVersion == 1 && n == 9 &&
            in.percentilePercentage[1] == 5 && in.percentilePercentage[2] == 10)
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
            if (na > 15) na = 15;
            if (na < 0) na = 0;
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
    CHROMA_LANCZOS = 0,         // Lanczos-3 (mpv's default cscale), 6 taps
    CHROMA_BILINEAR             // 2 taps
};

struct SourceReader
{
    bool native;                // 4:2:0 read directly, else YUV444P16 planes
    bool simd;                  // use the SIMD paths
    int upsampling;             // chroma upsampling of native 4:2:0, ChromaUpsampling
    const uint8_t *src[3];
    int stride[3];
    const uint16_t *plane[3];
    int planeStride;
    uint32_t w;
    int cwN, chN;
    float yScale, yOffset, cScale, cOffset;
    int hBase[2], vBase[2];
    float hW[2][6], vW[2][6];
    float crR, cbG, crG, cbB;   // YCbCr -> R'G'B'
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
    float xoff = (chromaLoc == ADM_CHROMA_LOC_CENTER || chromaLoc == ADM_CHROMA_LOC_TOP || chromaLoc == ADM_CHROMA_LOC_BOTTOM) ? 0.5f : 0.0f;
    float yoff = (chromaLoc == ADM_CHROMA_LOC_TOPLEFT || chromaLoc == ADM_CHROMA_LOC_TOP) ? 0.0f :
                 (chromaLoc == ADM_CHROMA_LOC_BOTTOMLEFT || chromaLoc == ADM_CHROMA_LOC_BOTTOM) ? 1.0f : 0.5f;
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

} // anonymous namespace
// EOF
