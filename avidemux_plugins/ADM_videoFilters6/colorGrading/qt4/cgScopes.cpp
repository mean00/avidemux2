/***************************************************************************
                    Color grading: scopes and preview overlays
        Copyright 2026 szlldm
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#define _USE_MATH_DEFINES
#include <cmath>
#include <string.h>
#include "ADM_default.h"
#include "ADM_image.h"
#include <vector>
#include "cgEngine.h"
#include "cgScopes.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static inline int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/**
    \struct cgSampler
    \brief subsampled access to the image as Y code and normalized R'G'B' / Cb Cr
*/
struct cgSampler
{
    const uint8_t *py, *pu, *pv;
    int sy, su, sv, w, h, cw, ch;
    float kr, kb, kg, ys, yo, cs;
    cgSampler(ADMImage *i, float r, float b)
    {
        py = i->GetReadPtr(PLANAR_Y);
        pu = i->GetReadPtr(PLANAR_U);
        pv = i->GetReadPtr(PLANAR_V);
        sy = i->GetPitch(PLANAR_Y);
        su = i->GetPitch(PLANAR_U);
        sv = i->GetPitch(PLANAR_V);
        w = i->GetWidth(PLANAR_Y);
        h = i->GetHeight(PLANAR_Y);
        cw = i->GetWidth(PLANAR_U);
        ch = i->GetHeight(PLANAR_U);
        kr = r; kb = b; kg = 1.f - r - b;
        bool mpeg = (i->_range != ADM_COL_RANGE_JPEG);
        yo = mpeg ? 16.f : 0.f;
        ys = mpeg ? 1.f / 219.f : 1.f / 255.f;
        cs = mpeg ? 1.f / 224.f : 1.f / 255.f;
    }
    inline void get(int x, int y, float *Y, float *rgb, float *cb, float *cr) const
    {
        int cx = x >> 1, cy = y >> 1;
        if(cx >= cw) cx = cw - 1;
        if(cy >= ch) cy = ch - 1;
        *Y = (py[y * sy + x] - yo) * ys;
        *cb = (pu[cy * su + cx] - 128) * cs;
        *cr = (pv[cy * sv + cx] - 128) * cs;
        rgb[0] = *Y + (2.f - 2.f * kr) * *cr;
        rgb[1] = *Y - (2.f * kb * (1.f - kb) / kg) * *cb - (2.f * kr * (1.f - kr) / kg) * *cr;
        rgb[2] = *Y + (2.f - 2.f * kb) * *cb;
    }
};

/**
    \fn jitter
    \brief reproducible pseudo random value in [-0.5, 0.5[ : spreads an 8 bit sample over its code width,
           otherwise the values form a visible lattice when the scope magnifies them
*/
static inline float jitter(uint32_t x, uint32_t y, uint32_t salt)
{
    uint32_t h = x * 0x9E3779B1u ^ (y + salt) * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    return (h & 0xFFFF) * (1.f / 65536.f) - 0.5f;
}

/**
    \fn splat
    \brief bilinear (sub-pixel) accumulation: traces are antialiased by construction
*/
static inline void splat(float *d, int w, int h, float x, float y, float v)
{
    x -= 0.5f;
    y -= 0.5f;
    int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float fx = x - x0, fy = y - y0;
    if(x0 >= 0 && x0 < w)
    {
        if(y0 >= 0 && y0 < h) d[y0 * w + x0] += v * (1.f - fx) * (1.f - fy);
        if(y0 + 1 >= 0 && y0 + 1 < h) d[(y0 + 1) * w + x0] += v * (1.f - fx) * fy;
    }
    if(x0 + 1 >= 0 && x0 + 1 < w)
    {
        if(y0 >= 0 && y0 < h) d[y0 * w + x0 + 1] += v * fx * (1.f - fy);
        if(y0 + 1 >= 0 && y0 + 1 < h) d[(y0 + 1) * w + x0 + 1] += v * fx * fy;
    }
}

static inline uint32_t premul(float a, float r, float g, float b)
{
    if(a < 0.f) a = 0.f;
    if(a > 1.f) a = 1.f;
    int A = (int)(a * 255.f + 0.5f);
    int R = clampi((int)(r * a * 255.f + 0.5f), 0, A);
    int G = clampi((int)(g * a * 255.f + 0.5f), 0, A);
    int B = clampi((int)(b * a * 255.f + 0.5f), 0, A);
    return ((uint32_t)A << 24) | ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
}

/*
    Trace brightness from the splat density d, relative to the mean lit density m (s = d / m).

    Waveform / parade: logarithmic, so the dense part of the trace keeps its gradation:
        x = ln(1 + G*s) / ln(1 + G*hi),   a = min(x,1) ^ toe
    hi = CG_WF_HEAD * (99.5th percentile of s), at least 1: only the densest few percent
    saturate (typically above ~5 m). toe > 1 keeps sparse samples dim.
    Typical values: s = 0.1 -> 0.04, 0.5 -> 0.2, 1 -> 0.4, 2.5 -> 0.7.

    Vectorscope: phosphor like exponential with a floor,
        a = floor + (1 - floor) * (1 - exp(-gain * s))
*/
#define CG_WF_LOG   8.0f    // G: curvature of the log curve
#define CG_WF_TOE   1.8f
#define CG_WF_HEAD  0.5f
#define CG_VS_GAIN  1.6f
#define CG_VS_FLOOR 0.15f

#define CG_PCT_BINS 1024
#define CG_PCT_MAX  64.f    // s range of the percentile histogram
/**
    \fn densityPercentile
    \brief percentile of the lit densities, relative to the mean
*/
static float densityPercentile(const float *d, int count, float mean, int lit, float fraction)
{
    uint32_t bins[CG_PCT_BINS];
    memset(bins, 0, sizeof(bins));
    const float scale = CG_PCT_BINS / CG_PCT_MAX / mean;
    for(int i = 0; i < count; i++)
        if(d[i] > 0.f)
            bins[clampi((int)(d[i] * scale), 0, CG_PCT_BINS - 1)]++;
    uint32_t target = (uint32_t)(fraction * lit), cum = 0;
    for(int i = 0; i < CG_PCT_BINS; i++)
    {
        cum += bins[i];
        if(cum > target)
            return (i + 0.5f) * CG_PCT_MAX / CG_PCT_BINS;
    }
    return CG_PCT_MAX;
}
/**
    \struct cgWfCurve
    \brief the waveform brightness curve, normalized on a density buffer
*/
struct cgWfCurve
{
    // a(u) = (ln(1 + G*hi*u) / ln(1 + G*hi)) ^ toe over u = d / (hi*mean) in [0,1], tabulated:
    // 4096 logf + powf per frame instead of one per scope pixel
    enum { N = 4096 };
    float invSat;           // 1 / (hi * mean): u per unit of density
    float tab[N + 2];
    cgWfCurve(const float *d, int count)
    {
        double sum = 0;
        int n = 0;
        for(int i = 0; i < count; i++)
            if(d[i] > 0.f) { sum += d[i]; n++; }
        float mean = n ? (float)(sum / n) : 1.f;
        float hi = n ? CG_WF_HEAD * densityPercentile(d, count, mean, n, 0.995f) : 1.f;
        if(hi < 1.f) hi = 1.f;
        invSat = 1.f / (hi * mean);
        float gh = CG_WF_LOG * hi;
        float norm = 1.f / logf(1.f + gh);
        for(int i = 0; i <= N; i++)
            tab[i] = powf(logf(1.f + gh * i / (float)N) * norm, CG_WF_TOE);
        tab[N] = tab[N + 1] = 1.f;
    }
    inline float operator()(float v) const
    {
        if(v <= 0.f) return 0.f;
        float u = v * invSat * (float)N;
        if(u >= (float)N) return 1.f;
        int i = (int)u;
        return tab[i] + (tab[i + 1] - tab[i]) * (u - i);
    }
};

/* trace colors */
static const float cgColR[3]  = { 1.f, 0.16f, 0.10f };
static const float cgColG[3]  = { 0.25f, 1.f, 0.25f };
static const float cgColB[3]  = { 0.08f, 0.38f, 1.f };     // a little green, no red: reads as blue, not purple
static const float cgColY[3]  = { 0.85f, 0.85f, 0.85f };
static const float cgColCb[3] = { 0.35f, 0.60f, 1.f };
static const float cgColCr[3] = { 1.f, 0.45f, 0.35f };
static const float cgColWf[3] = { 0.75f, 1.f, 0.80f };
static const float cgColSat[3] = { 1.f, 0.80f, 0.35f };

/**
    \fn toneMapTrace
    \brief single density buffer -> premultiplied ARGB
*/
static void toneMapTrace(const float *d, int w, int h, uint32_t *out, int type, bool zoom)
{
    bool wf = cgScopeIsWaveform(type);
    cgWfCurve curve(d, wf ? w * h : 0);
    float vsK = 1.f;
    if(!wf)
    {
        double sum = 0;
        int n = 0;
        for(int i = 0; i < w * h; i++)
            if(d[i] > 0.f) { sum += d[i]; n++; }
        vsK = CG_VS_GAIN / (n ? (float)(sum / n) : 1.f);
    }
    const float *panelCol[3] = { cgColWf, cgColWf, cgColWf };
    if(type == CG_SCOPE_PARADE)
    {
        panelCol[0] = cgColR; panelCol[1] = cgColG; panelCol[2] = cgColB;
    }else if(type == CG_SCOPE_YCBCR_PARADE)
    {
        panelCol[0] = cgColY; panelCol[1] = cgColCb; panelCol[2] = cgColCr;
    }else if(type == CG_SCOPE_SAT_WAVEFORM)
    {
        panelCol[0] = panelCol[1] = panelCol[2] = cgColSat;
    }
    bool paneled = (type == CG_SCOPE_PARADE || type == CG_SCOPE_YCBCR_PARADE);
    float p0, p1;
    cgParadePanel(1, &p0, &p1);
    float cx = 0, cy = 0, sc = 1;
    if(type == CG_SCOPE_VECTORSCOPE)
        cgVectorscopeGeometry((float)w, (float)h, zoom, &cx, &cy, &sc);
    for(int y = 0; y < h; y++)
    {
        for(int x = 0; x < w; x++)
        {
            float v = d[y * w + x];
            if(v <= 0.f) { out[y * w + x] = 0; continue; }
            float a;
            float r, g, b;
            if(wf)
            {
                a = curve(v);
                if(a < 0.5f / 255.f) { out[y * w + x] = 0; continue; }
                int panel = 0;
                if(paneled)
                {
                    float fx = (x + 0.5f) / w;
                    panel = (fx < p0) ? 0 : ((fx < p1 + 0.01f) ? 1 : 2);
                }
                r = panelCol[panel][0];
                g = panelCol[panel][1];
                b = panelCol[panel][2];
            }else
            {
                a = CG_VS_FLOOR + (1.f - CG_VS_FLOOR) * (1.f - expf(-vsK * v));
                // tint the trace with the hue it represents (BT.709-ish, only for display)
                float cb = (x + 0.5f - cx) / sc, cr = (cy - y - 0.5f) / sc;
                r = 0.75f + 1.2f * cr;
                g = 0.75f - 0.3f * cb - 0.6f * cr;
                b = 0.75f + 1.5f * cb;
                float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
                if(mx > 1.f) { r /= mx; g /= mx; b /= mx; }
                if(r < 0.2f) r = 0.2f;
                if(g < 0.2f) g = 0.2f;
                if(b < 0.2f) b = 0.2f;
            }
            out[y * w + x] = premul(a, r, g, b);
        }
    }
}

/**
    \fn toneMapRgb
    \brief three density buffers (R, G, B waveforms), one common curve, added up:
           where the channels coincide the trace turns white
*/
static void toneMapRgb(const float *d, int w, int h, uint32_t *out)
{
    int n = w * h;
    cgWfCurve curve(d, 3 * n);
    const float *col[3] = { cgColR, cgColG, cgColB };
    for(int i = 0; i < n; i++)
    {
        float c[3] = { 0.f, 0.f, 0.f };
        for(int k = 0; k < 3; k++)
        {
            float a = curve(d[k * n + i]);
            for(int j = 0; j < 3; j++)
                c[j] += a * col[k][j];
        }
        float A = c[0] > c[1] ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
        if(A < 0.5f / 255.f) { out[i] = 0; continue; }
        if(A > 1.f)
        {
            for(int j = 0; j < 3; j++)
                c[j] = c[j] > 1.f ? 1.f : c[j];
            A = 1.f;
        }
        // premultiplied: the color components are already the (alpha weighted) intensities
        int Ai = (int)(A * 255.f + 0.5f);
        int R = clampi((int)(c[0] * 255.f + 0.5f), 0, Ai);
        int G = clampi((int)(c[1] * 255.f + 0.5f), 0, Ai);
        int B = clampi((int)(c[2] * 255.f + 0.5f), 0, Ai);
        out[i] = ((uint32_t)Ai << 24) | ((uint32_t)R << 16) | ((uint32_t)G << 8) | (uint32_t)B;
    }
}

/**
    \struct scopeJob
    \brief the sampling is split over the worker threads by bands of image rows; each job
           has its own density buffer (or histogram accumulators), summed afterwards
*/
struct scopeJob
{
    const cgSampler *s;
    int     type, w, h, nbuf;
    bool    zoom;
    int     step, stepX, stepY;     // sample spacing: histogram/vectorscope (step), waveforms (stepX, stepY)
    int     rows;                   // sample rows
    float   p0[3], p1[3];
    float   *buf;                   // njobs x (w * h * nbuf)
    double  *hacc;                  // njobs x 4 x (CG_HIST_N + 2) + 8 clip counts + 1 sample count
    int     njobs;
};

#define CG_HACC_SIZE (4 * (CG_HIST_N + 2) + 8 + 1)

static void scopeHistJob(scopeJob *J, int job, int y0, int y1)
{
    const cgSampler &s = *J->s;
    double *acc = J->hacc + job * CG_HACC_SIZE;
    memset(acc, 0, CG_HACC_SIZE * sizeof(double));
    double *clipCnt = acc + 4 * (CG_HIST_N + 2);
    double n = 0;
    int step = J->step;
    for(int r = y0; r < y1; r++)
    {
        int y = r * step;
        for(int x = r % step; x < s.w; x += step)
        {
            float Y, rgb[3], cb, cr;
            s.get(x, y, &Y, rgb, &cb, &cr);
            float v[4] = { rgb[0], rgb[1], rgb[2], Y };
            for(int c = 0; c < 4; c++)
            {
                double *a = acc + c * (CG_HIST_N + 2);
                if(v[c] <= 0.f) clipCnt[c * 2] += 1.;
                else if(v[c] >= 1.f) clipCnt[c * 2 + 1] += 1.;
                float f = cgHistX(v[c]) * (CG_HIST_N - 1);
                if(f <= 0.f) { a[0] += 1.; continue; }
                if(f >= CG_HIST_N - 1) { a[CG_HIST_N - 1] += 1.; continue; }
                // linear splat between neighbor bins: no comb artifacts from the 8 bit -> RGB conversion
                int i = (int)f;
                float fr = f - i;
                a[i] += 1. - fr;
                a[i + 1] += fr;
            }
            n += 1.;
        }
    }
    clipCnt[8] = n;
}

static void scopeTraceJob(scopeJob *J, int job, int r0, int r1)
{
    const cgSampler &s = *J->s;
    const int w = J->w, h = J->h, type = J->type;
    float *d = J->buf + (size_t)job * w * h * J->nbuf;
    memset(d, 0, (size_t)w * h * J->nbuf * sizeof(float));
    if(cgScopeIsWaveform(type))
    {
        const float *p0 = J->p0, *p1 = J->p1;
        for(int r = r0; r < r1; r++)
        {
            int y = r * J->stepY;
            for(int x = 0; x < s.w; x += J->stepX)
            {
                float Y, rgb[3], cb, cr;
                s.get(x, y, &Y, rgb, &cb, &cr);
                float fx = (x + 0.5f) / s.w;
                float j = jitter(x, y, 1) * s.ys;
                switch(type)
                {
                    case CG_SCOPE_WAVEFORM:
                        splat(d, w, h, fx * w, cgWaveformY(Y + j) * h, 1.f);
                        break;
                    case CG_SCOPE_WAVEFORM_RGB:
                        for(int c = 0; c < 3; c++)
                            splat(d + c * w * h, w, h, fx * w, cgWaveformY(rgb[c] + j) * h, 1.f);
                        break;
                    case CG_SCOPE_PARADE:
                        for(int c = 0; c < 3; c++)
                            splat(d, w, h, (p0[c] + fx * (p1[c] - p0[c])) * w, cgWaveformY(rgb[c] + j) * h, 1.f);
                        break;
                    case CG_SCOPE_YCBCR_PARADE:
                    {
                        // Cb, Cr: -0.5..0.5 shown as 0..100% (50% = neutral)
                        float jc = jitter(x, y, 4) * s.cs;
                        float lv[3] = { Y + j, cb + 0.5f + jc, cr + 0.5f + jc };
                        for(int c = 0; c < 3; c++)
                            splat(d, w, h, (p0[c] + fx * (p1[c] - p0[c])) * w, cgWaveformY(lv[c]) * h, 1.f);
                        break;
                    }
                    default:    // saturation
                    {
                        float c3[3];
                        for(int c = 0; c < 3; c++)
                            c3[c] = rgb[c] < 0.f ? 0.f : (rgb[c] > 1.f ? 1.f : rgb[c]);
                        float mx = c3[0] > c3[1] ? (c3[0] > c3[2] ? c3[0] : c3[2]) : (c3[1] > c3[2] ? c3[1] : c3[2]);
                        float mn = c3[0] < c3[1] ? (c3[0] < c3[2] ? c3[0] : c3[2]) : (c3[1] < c3[2] ? c3[1] : c3[2]);
                        float sat = mx - mn;
                        if(sat > 0.f) sat += j;     // keep 0 at 0: neutral pixels form a clean base line
                        splat(d, w, h, fx * w, cgWaveformY(sat) * h, 1.f);
                        break;
                    }
                }
            }
        }
    }else
    {
        int step = J->step;
        float cx, cy, sc;
        cgVectorscopeGeometry((float)w, (float)h, J->zoom, &cx, &cy, &sc);
        for(int r = r0; r < r1; r++)
        {
            int y = r * step;
            for(int x = r % step; x < s.w; x += step)
            {
                float Y, rgb[3], cb, cr;
                s.get(x, y, &Y, rgb, &cb, &cr);
                cb += jitter(x, y, 2) * s.cs;
                cr += jitter(x, y, 3) * s.cs;
                splat(d, w, h, cx + cb * sc, cy - cr * sc, 1.f);
            }
        }
    }
}

static void scopeJobFn(void *ctx, int job, int njobs)
{
    scopeJob *J = (scopeJob *)ctx;
    int r0 = (int)((int64_t)J->rows * job / njobs);
    int r1 = (int)((int64_t)J->rows * (job + 1) / njobs);
    if(cgScopeIsHistogram(J->type) || J->type == CG_SCOPE_CUMULATIVE)
        scopeHistJob(J, job, r0, r1);
    else
        scopeTraceJob(J, job, r0, r1);
}

/// sum the job buffers into the first one, in parallel over the buffer
static void scopeMergeFn(void *ctx, int job, int njobs)
{
    scopeJob *J = (scopeJob *)ctx;
    size_t n = (size_t)J->w * J->h * J->nbuf;
    size_t i0 = n * job / njobs, i1 = n * (job + 1) / njobs;
    float *d = J->buf;
    for(int k = 1; k < J->njobs; k++)
    {
        const float *s = J->buf + k * n;
        for(size_t i = i0; i < i1; i++)
            d[i] += s[i];
    }
}

/**
    \fn cgComputeScope
*/
void cgComputeScope(int type, bool zoom, ADMImage *img, float kr, float kb,
                    int w, int h, uint32_t *trace, float *hist, float *clip, ColorGradingEngine *pool)
{
    if(!img) return;
    cgSampler s(img, kr, kb);
    scopeJob J;
    memset(&J, 0, sizeof(J));
    J.s = &s;
    J.type = type;
    J.zoom = zoom;
    J.w = w;
    J.h = h;
    J.nbuf = (type == CG_SCOPE_WAVEFORM_RGB) ? 3 : 1;
    J.njobs = pool ? pool->threads() : 1;
    if(J.njobs < 1) J.njobs = 1;
    bool histo = cgScopeIsHistogram(type) || type == CG_SCOPE_CUMULATIVE;
    if(cgScopeIsWaveform(type))
    {
        J.stepX = s.w / (w * 2);
        if(J.stepX < 1) J.stepX = 1;
        J.stepY = (int)((double)s.w * s.h / J.stepX / 400000.);
        if(J.stepY < 1) J.stepY = 1;
        J.rows = (s.h + J.stepY - 1) / J.stepY;
        for(int c = 0; c < 3; c++)
            cgParadePanel(c, &J.p0[c], &J.p1[c]);
    }else
    {
        J.step = (int)sqrt((double)s.w * s.h / 300000.);
        if(J.step < 1) J.step = 1;
        J.rows = (s.h + J.step - 1) / J.step;
    }
    if(J.njobs > J.rows) J.njobs = J.rows > 0 ? J.rows : 1;

    // scratch, reused: only called from the GUI thread
    static std::vector<float> bufStore;
    static std::vector<double> haccStore;
    if(histo)
    {
        haccStore.resize((size_t)J.njobs * CG_HACC_SIZE);
        J.hacc = &haccStore[0];
    }else
    {
        bufStore.resize((size_t)J.njobs * w * h * J.nbuf);
        J.buf = &bufStore[0];
    }
    if(pool && J.njobs > 1)
        pool->parallel(scopeJobFn, &J, J.njobs);
    else
        scopeJobFn(&J, 0, 1);

    if(histo)
    {
        // sum the jobs into the first accumulator set
        for(int k = 1; k < J.njobs; k++)
            for(int i = 0; i < CG_HACC_SIZE; i++)
                J.hacc[i] += J.hacc[k * CG_HACC_SIZE + i];
        const double *clipCnt = J.hacc + 4 * (CG_HIST_N + 2);
        double n = clipCnt[8];
        for(int c = 0; c < 4; c++)
        {
            const double *acc = J.hacc + c * (CG_HIST_N + 2);
            clip[c * 2] = n > 0 ? (float)(clipCnt[c * 2] / n) : 0.f;
            clip[c * 2 + 1] = n > 0 ? (float)(clipCnt[c * 2 + 1] / n) : 0.f;
            if(type == CG_SCOPE_CUMULATIVE)
            {
                double cum = 0;
                for(int i = 0; i < CG_HIST_N; i++)
                {
                    cum += acc[i];
                    hist[c * CG_HIST_N + i] = n > 0 ? (float)(cum / n) : 0.f;
                }
                continue;
            }
            float sm[CG_HIST_N];
            for(int i = 0; i < CG_HIST_N; i++)
            {
                double a = acc[i > 0 ? i - 1 : i], b = acc[i], d = acc[i < CG_HIST_N - 1 ? i + 1 : i];
                sm[i] = (float)((a + 2. * b + d) * 0.25);
            }
            // scale on the inside of the valid range: piles of clipped values at the range ends
            // or outside it don't squash the rest (they are clamped at full height instead)
            float mx = 1e-9f;
            int i0 = (int)ceilf(cgHistX(0.f) * (CG_HIST_N - 1)) + 2;
            int i1 = (int)floorf(cgHistX(1.f) * (CG_HIST_N - 1)) - 2;
            for(int i = i0; i <= i1; i++)
                if(sm[i] > mx) mx = sm[i];
            for(int i = 0; i < CG_HIST_N; i++)
            {
                float v = sqrtf(sm[i] / mx);
                hist[c * CG_HIST_N + i] = v > 1.f ? 1.f : v;
            }
        }
        return;
    }

    if(J.njobs > 1)
        pool->parallel(scopeMergeFn, &J, pool->threads());
    float *d = J.buf;
    if(type == CG_SCOPE_WAVEFORM_RGB)
        toneMapRgb(d, w, h, trace);
    else
        toneMapTrace(d, w, h, trace, type, zoom);
}

/**
    \fn cgOverlay
*/
void cgOverlay(int mode, ADMImage *img, float kr, float kb)
{
    if(mode == CG_OVERLAY_NONE || !img) return;
    bool mpeg = (img->_range != ADM_COL_RANGE_JPEG);
    int black = mpeg ? 16 : 0, white = mpeg ? 235 : 255;
    float range = (float)(white - black);
    float cs = mpeg ? 224.f : 255.f;
    uint8_t *py = img->GetWritePtr(PLANAR_Y);
    uint8_t *pu = img->GetWritePtr(PLANAR_U);
    uint8_t *pv = img->GetWritePtr(PLANAR_V);
    int sy = img->GetPitch(PLANAR_Y), su = img->GetPitch(PLANAR_U), sv = img->GetPitch(PLANAR_V);
    int w = img->GetWidth(PLANAR_Y), h = img->GetHeight(PLANAR_Y);
    int cw = img->GetWidth(PLANAR_U), ch = img->GetHeight(PLANAR_U);
    float kg = 1.f - kr - kb;

    if(mode == CG_OVERLAY_GAMUT)
    {
        // R'G'B' = Y + a*Cb + b*Cr; a 2x2 block is marked when one of its pixels leaves [0,1]
        // by more than the tolerance (about 2.5 codes: rounding and chroma subsampling noise).
        // Marked blocks get magenta diagonal stripes, the rest of the block keeps the image.
        const float tol = 0.01f;
        const float ys = 1.f / range, ycs = 1.f / cs;
        const float rCr = 2.f - 2.f * kr, bCb = 2.f - 2.f * kb;
        const float gCb = 2.f * kb * (1.f - kb) / kg, gCr = 2.f * kr * (1.f - kr) / kg;
        // magenta at 75%
        float mr = 0.75f, mg = 0.f, mb = 0.75f;
        float mY = kr * mr + kg * mg + kb * mb;
        uint8_t my = (uint8_t)clampi((int)(mY * range + black + 0.5f), 0, 255);
        uint8_t mu = (uint8_t)clampi((int)((mb - mY) / bCb * cs + 128.5f), 0, 255);
        uint8_t mv = (uint8_t)clampi((int)((mr - mY) / rCr * cs + 128.5f), 0, 255);
        for(int cy = 0; cy < ch; cy++)
        {
            for(int cx = 0; cx < cw; cx++)
            {
                float cb = (pu[cy * su + cx] - 128) * ycs;
                float cr = (pv[cy * sv + cx] - 128) * ycs;
                float dr = rCr * cr, dg = -gCb * cb - gCr * cr, db = bCb * cb;
                float lo = dr < dg ? (dr < db ? dr : db) : (dg < db ? dg : db);
                float hi = dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
                bool out = false;
                for(int k = 0; k < 4 && !out; k++)
                {
                    int x = 2 * cx + (k & 1), y = 2 * cy + (k >> 1);
                    if(x >= w || y >= h) continue;
                    float Y = (py[y * sy + x] - black) * ys;
                    out = (Y + lo < -tol) || (Y + hi > 1.f + tol);
                }
                if(!out || !(((cx + cy) >> 1) & 1))
                    continue;
                for(int k = 0; k < 4; k++)
                {
                    int x = 2 * cx + (k & 1), y = 2 * cy + (k >> 1);
                    if(x < w && y < h) py[y * sy + x] = my;
                }
                pu[cy * su + cx] = mu;
                pv[cy * sv + cx] = mv;
            }
        }
        return;
    }

    // zone table: per luma code -> (y, u, v) ; y < 0 keeps the original luma
    int zy[256], zu[256], zv[256];
    for(int c = 0; c < 256; c++)
    {
        float ire = (c - black) / range * 100.f;
        float r = -1, g = 0, b = 0;
        if(mode == CG_OVERLAY_CLIPPING)
        {
            if(c >= white - 1) { r = 1.0f; g = 0.0f; b = 0.0f; }        // clipped highlights
            else if(c <= black + 1) { r = 0.0f; g = 0.2f; b = 1.0f; }   // crushed shadows
        }else
        {
            // false color exposure zones
            if(ire < 2.5f)       { r = 0.5f; g = 0.0f;  b = 0.6f; }
            else if(ire < 10.f)  { r = 0.1f; g = 0.25f; b = 0.9f; }
            else if(ire < 20.f)  { r = 0.2f; g = 0.45f; b = 0.8f; }
            else if(ire >= 38.f && ire < 46.f) { r = 0.3f; g = 0.75f; b = 0.3f; }  // mid grey
            else if(ire >= 52.f && ire < 60.f) { r = 0.95f; g = 0.6f; b = 0.7f; }  // skin, one stop over
            else if(ire >= 90.f && ire < 97.f) { r = 0.95f; g = 0.9f; b = 0.2f; }
            else if(ire >= 97.f) { r = 1.0f; g = 0.1f; b = 0.1f; }
        }
        if(r < 0.f)
        {
            zy[c] = -1;
            zu[c] = zv[c] = 128;
            continue;
        }
        float Y = kr * r + kg * g + kb * b;
        zy[c] = clampi((int)(Y * range + black + 0.5f), 0, 255);
        zu[c] = clampi((int)((b - Y) / (2.f - 2.f * kb) * cs + 128.5f), 0, 255);
        zv[c] = clampi((int)((r - Y) / (2.f - 2.f * kr) * cs + 128.5f), 0, 255);
    }
    bool falseColor = (mode == CG_OVERLAY_FALSECOLOR);
    for(int cy = 0; cy < ch; cy++)
    {
        for(int cx = 0; cx < cw; cx++)
        {
            int marked = -1;
            for(int k = 0; k < 4; k++)
            {
                int x = 2 * cx + (k & 1), y = 2 * cy + (k >> 1);
                if(x >= w || y >= h) continue;
                uint8_t *p = py + y * sy + x;
                int c = *p;
                if(zy[c] >= 0)
                {
                    *p = (uint8_t)zy[c];
                    marked = c;
                }
            }
            if(marked >= 0)
            {
                pu[cy * su + cx] = (uint8_t)zu[marked];
                pv[cy * sv + cx] = (uint8_t)zv[marked];
            }else if(falseColor)
            {
                // everything outside the zones is shown as grey scale
                pu[cy * su + cx] = 128;
                pv[cy * sv + cx] = 128;
            }
        }
    }
}

// EOF
