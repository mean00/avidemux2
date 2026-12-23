/***************************************************************************
                          Color grading engine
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
#include <atomic>
#include <string.h>
#include <pthread.h>
#include "ADM_default.h"
#include "ADM_image.h"
#include "ADM_cpuCap.h"
#include "cgEngine.h"
#include "cgEngineInternal.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CG_PIVOT        0.48953f    // 0.18^(1/2.4), perceptual mid grey
#define CG_GAMMA        2.4f
#define CG_INVGAMMA     (1.0f/2.4f)
#define CG_MAX_THREADS  64

/* ======================================================================
                              worker pool
   ====================================================================== */

/**
    \class cgWorkerPool
    \brief persistent threads, the calling thread takes part in the work
*/
class cgWorkerPool
{
  public:
    explicit cgWorkerPool(int n);
    ~cgWorkerPool();
    void run(cgJobFn fn, void *ctx, int njobs);
    int  threads(void) const { return nThreads; }
  private:
    int                 nThreads;       // including the caller
    pthread_t           th[CG_MAX_THREADS];
    pthread_mutex_t     mtx;
    pthread_cond_t      cvStart, cvDone;
    cgJobFn             fn;
    void                *ctx;
    int                 njobs;
    std::atomic<int>    next;
    int                 active;
    uint32_t            generation;
    bool                quit;

    void        work(void);
    static void *entry(void *arg);
};

cgWorkerPool::cgWorkerPool(int n)
{
    if(n < 1) n = 1;
    if(n > CG_MAX_THREADS) n = CG_MAX_THREADS;
    nThreads = n;
    fn = NULL;
    ctx = NULL;
    njobs = 0;
    next = 0;
    active = 0;
    generation = 0;
    quit = false;
    pthread_mutex_init(&mtx, NULL);
    pthread_cond_init(&cvStart, NULL);
    pthread_cond_init(&cvDone, NULL);
    for(int i = 1; i < nThreads; i++)
    {
        if(pthread_create(&th[i], NULL, entry, this))
        {
            nThreads = i;   // run with what we have
            break;
        }
    }
}

cgWorkerPool::~cgWorkerPool()
{
    pthread_mutex_lock(&mtx);
    quit = true;
    pthread_cond_broadcast(&cvStart);
    pthread_mutex_unlock(&mtx);
    for(int i = 1; i < nThreads; i++)
        pthread_join(th[i], NULL);
    pthread_cond_destroy(&cvStart);
    pthread_cond_destroy(&cvDone);
    pthread_mutex_destroy(&mtx);
}

void *cgWorkerPool::entry(void *arg)
{
    ((cgWorkerPool *)arg)->work();
    return NULL;
}

void cgWorkerPool::work(void)
{
    uint32_t seen = 0;
    while(true)
    {
        pthread_mutex_lock(&mtx);
        while(!quit && generation == seen)
            pthread_cond_wait(&cvStart, &mtx);
        if(quit)
        {
            pthread_mutex_unlock(&mtx);
            break;
        }
        seen = generation;
        cgJobFn f = fn;
        void *c = ctx;
        int n = njobs;
        pthread_mutex_unlock(&mtx);

        int j;
        while((j = next.fetch_add(1)) < n)
            f(c, j, n);

        pthread_mutex_lock(&mtx);
        if(--active == 0)
            pthread_cond_signal(&cvDone);
        pthread_mutex_unlock(&mtx);
    }
}

void cgWorkerPool::run(cgJobFn f, void *c, int n)
{
    if(n <= 0) return;
    if(nThreads == 1 || n == 1)
    {
        for(int j = 0; j < n; j++)
            f(c, j, n);
        return;
    }
    pthread_mutex_lock(&mtx);
    fn = f;
    ctx = c;
    njobs = n;
    next = 0;
    active = nThreads - 1;
    generation++;
    pthread_cond_broadcast(&cvStart);
    pthread_mutex_unlock(&mtx);

    int j;
    while((j = next.fetch_add(1)) < n)
        f(c, j, n);

    pthread_mutex_lock(&mtx);
    while(active > 0)
        pthread_cond_wait(&cvDone, &mtx);
    pthread_mutex_unlock(&mtx);
}

/* ======================================================================
                              helpers
   ====================================================================== */
static inline float clampf(float x, float lo, float hi)
{
    return (x < lo) ? lo : ((x > hi) ? hi : x);
}
/**
    \fn spow
    \brief sign preserving power, the smooth extension of x^e outside [0,inf[
*/
static inline float spow(float x, float e)
{
    return (x >= 0.f) ? powf(x, e) : -powf(-x, e);
}
static inline float smoothstepf(float e0, float e1, float x)
{
    float t = clampf((x - e0) / (e1 - e0), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}
static inline bool nearZero(float x)
{
    return fabsf(x) < 1e-4f;
}

/**
    \fn planckXY
    \brief Planckian locus (Kim et al. approximation), 1667K..25000K
*/
static void planckXY(double T, double *x, double *y)
{
    if(T < 1667.) T = 1667.;
    if(T > 25000.) T = 25000.;
    double t = 1e3 / T, t2 = t * t, t3 = t2 * t;
    double xc, yc;
    if(T <= 4000.)
        xc = -0.2661239 * t3 - 0.2343589 * t2 + 0.8776956 * t + 0.179910;
    else
        xc = -3.0258469 * t3 + 2.1070379 * t2 + 0.2226347 * t + 0.240390;
    double x2 = xc * xc, x3 = x2 * xc;
    if(T <= 2222.)
        yc = -1.1063814 * x3 - 1.34811020 * x2 + 2.18555832 * xc - 0.20219683;
    else if(T <= 4000.)
        yc = -0.9549476 * x3 - 1.37418593 * x2 + 2.09137015 * xc - 0.16748867;
    else
        yc = 3.0817580 * x3 - 5.87338670 * x2 + 3.75112997 * xc - 0.37001483;
    *x = xc;
    *y = yc;
}

static void xyToLinearRgb(double x, double y, double *rgb)
{
    double X = x / y, Y = 1.0, Z = (1.0 - x - y) / y;
    rgb[0] =  3.2404542 * X - 1.5371385 * Y - 0.4985314 * Z;
    rgb[1] = -0.9692660 * X + 1.8760108 * Y + 0.0415560 * Z;
    rgb[2] =  0.0556434 * X - 0.2040259 * Y + 1.0572252 * Z;
}

/**
    \fn temperatureGains
    \brief t in [-1,1], positive = warmer. Gains are ratios of Planckian whites.
*/
static void temperatureGains(float t, float *g)
{
    g[0] = g[1] = g[2] = 1.f;
    if(nearZero(t)) return;
    double mired = 1e6 / 6500. + 110. * t;
    double ref[3], tgt[3], x, y;
    planckXY(6500., &x, &y);
    xyToLinearRgb(x, y, ref);
    planckXY(1e6 / mired, &x, &y);
    xyToLinearRgb(x, y, tgt);
    for(int i = 0; i < 3; i++)
        g[i] = (float)(tgt[i] / ref[i]);
}

/**
    \fn wheelDir
    \brief zero mean RGB direction of a hue (degrees, 0 = red, 120 = green, 240 = blue)
*/
static void wheelDir(float hueDeg, float *d)
{
    float h = hueDeg * (float)(M_PI / 180.0);
    d[0] = cosf(h);
    d[1] = cosf(h - (float)(2.0 * M_PI / 3.0));
    d[2] = cosf(h - (float)(4.0 * M_PI / 3.0));
}

/* ======================================================================
                         resolved global pipeline
   ====================================================================== */
struct ColorGradingEngine::resolved
{
    float   kr, kg, kb;
    int32_t mpeg;
    float   gainLin[3];         // white balance * exposure, linear
    float   blacks, whites, contrast;
    int32_t rolloff;
    float   pmax;
    int32_t anchor;             // keep source white at white when exposure darkens
    float   anchorPW;           // where source white lands after exposure (perceptual, < 1)
    float   expo;               // exposure gain alone (linear)
    float   lift[3], gain[3], gexp[3];
    int32_t hueOn;
    float   hueCos, hueSin;
    float   sat, vib;
    int32_t rangeSatOn;
    float   rangeSat[3];        // saturation of shadows / midtones / highlights (3-way wheels)
};

typedef ColorGradingEngine::resolved cgResolved;

#define CG_ANCHOR_KNEE 0.55f
/**
    \fn anchorMap
    \brief smooth expansion of [knee,pw] to [knee,1], slope 1 at the knee
*/
static inline float anchorMap(float p, float pw)
{
    const float K = CG_ANCHOR_KNEE;
    if(p <= K || pw <= K + 0.01f) return p;
    float a = (pw - K) / (1.f - K);
    float x = (p - K) / (pw - K);
    return K + (1.f - K) * (a * x + (1.f - a) * x * x);
}

/**
    \fn toneCurve
    \brief perceptual domain luminance tone curve
*/
static inline float toneCurve(const cgResolved &r, float p, bool withRolloff)
{
    if(r.anchor)
        p = anchorMap(p, r.anchorPW);
    // blacks: affects [0,0.5[, linear extension below 0
    if(r.blacks != 0.f && p < 0.5f)
    {
        if(p < 0.f)
            p += 0.12f * r.blacks * (1.f - 4.f * p);
        else
        {
            float q = 1.f - 2.f * p;
            p += 0.12f * r.blacks * q * q;
        }
    }
    // whites: affects ]0.5,1], linear extension above 1
    if(r.whites != 0.f && p > 0.5f)
    {
        if(p > 1.f)
            p += 0.12f * r.whites * (4.f * p - 3.f);
        else
        {
            float q = 2.f * p - 1.f;
            p += 0.12f * r.whites * q * q;
        }
    }
    // contrast around mid grey
    if(r.contrast > 0.f)
    {
        if(p > 0.f && p < 1.f)
        {
            float s;
            if(p < CG_PIVOT)
            {
                float q = p / CG_PIVOT;
                s = CG_PIVOT * q * q;
            }else
            {
                float q = (1.f - p) / (1.f - CG_PIVOT);
                s = 1.f - (1.f - CG_PIVOT) * q * q;
            }
            p += 0.85f * r.contrast * (s - p);
        }
    }else if(r.contrast < 0.f)
    {
        p = CG_PIVOT + (p - CG_PIVOT) * (1.f + 0.5f * r.contrast);
    }
    // highlight roll-off (extended Reinhard above the knee, maps pmax to 1)
    if(withRolloff && r.rolloff)
    {
        const float K = 0.75f;
        if(p > K)
        {
            float x = (p - K) / (1.f - K);
            float xm = (r.pmax - K) / (1.f - K);
            float y = x * (1.f + x / (xm * xm)) / (1.f + x);
            p = K + (1.f - K) * y;
        }
    }
    return p;
}

/**
    \fn resolveParams
*/
static void resolveParams(const colorGrading &p, float kr, float kb, bool mpeg, cgResolved *r)
{
    memset(r, 0, sizeof(*r));   // padding must be deterministic, resolved structs are compared with memcmp
    r->kr = kr;
    r->kb = kb;
    r->kg = 1.f - kr - kb;
    r->mpeg = mpeg ? 1 : 0;

    // white balance: temperature / tint
    float g[3];
    temperatureGains(clampf(p.temperature, -1.f, 1.f), g);
    g[1] *= exp2f(-0.35f * clampf(p.tint, -1.f, 1.f));
    float n = r->kr * g[0] + r->kg * g[1] + r->kb * g[2];
    if(n <= 0.f) n = 1.f;
    float e = exp2f(clampf(p.exposure, -5.f, 5.f));
    for(int i = 0; i < 3; i++)
        r->gainLin[i] = g[i] / n * e;
    r->expo = e;
    if(p.highlightRolloff && e < 0.999f)
    {
        r->anchor = 1;
        r->anchorPW = powf(e, CG_INVGAMMA);
    }

    r->blacks = clampf(p.blacks, -1.f, 1.f);
    r->whites = clampf(p.whites, -1.f, 1.f);
    r->contrast = clampf(p.contrast, -1.f, 1.f);

    if(p.highlightRolloff)
    {
        float lw = r->gainLin[0];
        if(r->gainLin[1] > lw) lw = r->gainLin[1];
        if(r->gainLin[2] > lw) lw = r->gainLin[2];
        float pm = toneCurve(*r, spow(lw, CG_INVGAMMA), false);
        if(pm > 1.0005f)
        {
            r->rolloff = 1;
            r->pmax = pm;
        }
    }

    // 3-way
    float d[3];
    wheelDir(p.liftHue, d);
    for(int i = 0; i < 3; i++)
        r->lift[i] = 0.15f * clampf(p.liftLuma, -1.f, 1.f) + 0.10f * clampf(p.liftAmount, 0.f, 1.f) * d[i];
    wheelDir(p.gammaHue, d);
    for(int i = 0; i < 3; i++)
        r->gexp[i] = exp2f(-(0.6f * clampf(p.gammaLuma, -1.f, 1.f) + 0.35f * clampf(p.gammaAmount, 0.f, 1.f) * d[i]));
    wheelDir(p.gainHue, d);
    for(int i = 0; i < 3; i++)
        r->gain[i] = exp2f(clampf(p.gainLuma, -1.f, 1.f)) * (1.f + 0.25f * clampf(p.gainAmount, 0.f, 1.f) * d[i]);

    if(!nearZero(p.hueShift))
    {
        r->hueOn = 1;
        float a = clampf(p.hueShift, -180.f, 180.f) * (float)(M_PI / 180.0);
        r->hueCos = cosf(a);
        r->hueSin = sinf(a);
    }
    r->sat = 1.f + clampf(p.saturation, -1.f, 1.f);
    r->vib = clampf(p.vibrance, -1.f, 1.f);
    r->rangeSat[0] = clampf(p.liftSat, -1.f, 1.f);
    r->rangeSat[1] = clampf(p.gammaSat, -1.f, 1.f);
    r->rangeSat[2] = clampf(p.gainSat, -1.f, 1.f);
    r->rangeSatOn = (r->rangeSat[0] != 0.f || r->rangeSat[1] != 0.f || r->rangeSat[2] != 0.f) ? 1 : 0;
}

/**
    \fn gradeNode
    \brief the global pipeline for one YCbCr value (normalized, Y 0..1, C -0.5..0.5)
*/
static void gradeNode(const cgResolved &r, float Y, float Cb, float Cr, float *out)
{
    const float kr = r.kr, kg = r.kg, kb = r.kb;
    float in[3];
    in[0] = Y + (2.f - 2.f * kr) * Cr;
    in[1] = Y - (2.f * kb * (1.f - kb) / kg) * Cb - (2.f * kr * (1.f - kr) / kg) * Cr;
    in[2] = Y + (2.f - 2.f * kb) * Cb;

    // to scene linear, white balance + exposure
    float lin[3];
    for(int i = 0; i < 3; i++)
        lin[i] = spow(in[i], CG_GAMMA) * r.gainLin[i];
    // clipped source highlights carry no color information: white balance
    // fades out there, otherwise clipped whites would turn tinted
    float mxIn = in[0];
    if(in[1] > mxIn) mxIn = in[1];
    if(in[2] > mxIn) mxIn = in[2];
    float clip = smoothstepf(0.90f, 1.0f, mxIn);
    if(clip > 0.f)
    {
        for(int i = 0; i < 3; i++)
            lin[i] += clip * (spow(in[i], CG_GAMMA) * r.expo - lin[i]);
    }

    // luminance tone curve, ratio preserving (additive near black)
    float L = kr * lin[0] + kg * lin[1] + kb * lin[2];
    float p = spow(L, CG_INVGAMMA);
    float L2 = spow(toneCurve(r, p, true), CG_GAMMA);
    float m = smoothstepf(0.f, 0.002f, L);
    if(m > 0.f)
    {
        float ratio = L2 / L;
        for(int i = 0; i < 3; i++)
            lin[i] = m * lin[i] * ratio + (1.f - m) * (lin[i] + L2 - L);
    }else
    {
        for(int i = 0; i < 3; i++)
            lin[i] += L2 - L;
    }

    // back to gamma domain, 3-way corrector
    float g[3];
    for(int i = 0; i < 3; i++)
    {
        float x = spow(lin[i], CG_INVGAMMA);
        x = (x * (1.f - r.lift[i]) + r.lift[i]) * r.gain[i];
        if(r.gexp[i] != 1.f)
            x = spow(x, r.gexp[i]);
        g[i] = x;
    }

    // hue / saturation / vibrance, luma preserving
    float yg = kr * g[0] + kg * g[1] + kb * g[2];
    float c[3] = { g[0] - yg, g[1] - yg, g[2] - yg };
    if(r.hueOn)
    {
        // Rodrigues rotation around the grey axis
        const float s3 = 0.57735027f;
        float dot = (c[0] + c[1] + c[2]) * s3;
        float cx[3] = { s3 * (c[2] - c[1]), s3 * (c[0] - c[2]), s3 * (c[1] - c[0]) }; // n x c
        float t[3];
        for(int i = 0; i < 3; i++)
            t[i] = c[i] * r.hueCos + cx[i] * r.hueSin + s3 * dot * (1.f - r.hueCos);
        float ty = kr * t[0] + kg * t[1] + kb * t[2];
        for(int i = 0; i < 3; i++)
            c[i] = t[i] - ty;
    }
    float f = r.sat;
    if(r.rangeSatOn)
    {
        // tonal weights of the wheels: (1-t)^2 shadows, 4t(1-t) midtones, t^2 highlights
        float t = clampf(yg, 0.f, 1.f);
        float u = 1.f - t;
        float fr = 1.f + r.rangeSat[0] * u * u + r.rangeSat[1] * 4.f * t * u + r.rangeSat[2] * t * t;
        f *= (fr > 0.f) ? fr : 0.f;
    }
    if(r.vib != 0.f)
    {
        float mx = g[0], mn = g[0];
        for(int i = 1; i < 3; i++)
        {
            if(g[i] > mx) mx = g[i];
            if(g[i] < mn) mn = g[i];
        }
        float s = clampf((mx - mn) / 0.7f, 0.f, 1.f);
        if(r.vib > 0.f)
        {
            // skin protection: hue close to (0.85, 0.6, 0.45)
            const float sd[3] = { 0.8053f, -0.1206f, -0.6847f };
            float mean = (g[0] + g[1] + g[2]) * (1.f / 3.f);
            float cm[3] = { g[0] - mean, g[1] - mean, g[2] - mean };
            float len = sqrtf(cm[0] * cm[0] + cm[1] * cm[1] + cm[2] * cm[2]);
            float skin = 0.f;
            if(len > 1e-5f)
            {
                float cs = (cm[0] * sd[0] + cm[1] * sd[1] + cm[2] * sd[2]) / len;
                cs = clampf((cs - 0.8f) / 0.2f, 0.f, 1.f);
                skin = cs * cs;
            }
            float w = 1.f - s;
            f *= 1.f + r.vib * w * w * (1.f - 0.6f * skin);
        }else
        {
            f *= 1.f + r.vib * (1.f - 0.5f * s);
        }
    }
    for(int i = 0; i < 3; i++)
        c[i] *= f;

    // relative gamut fit: never push a channel further outside [0,1] than the input was
    float k = 1.f;
    for(int i = 0; i < 3; i++)
    {
        float hi = (in[i] > 1.f) ? in[i] : 1.f;
        float lo = (in[i] < 0.f) ? in[i] : 0.f;
        float v = yg + c[i];
        if(v > hi && c[i] > 0.f)
        {
            float kk = (hi - yg) / c[i];
            if(kk < k) k = kk;
        }else if(v < lo && c[i] < 0.f)
        {
            float kk = (lo - yg) / c[i];
            if(kk < k) k = kk;
        }
    }
    if(k < 0.f) k = 0.f;
    float o[3];
    for(int i = 0; i < 3; i++)
    {
        o[i] = yg + k * c[i];
    }

    float yo = kr * o[0] + kg * o[1] + kb * o[2];
    out[0] = yo;
    out[1] = (o[2] - yo) / (2.f - 2.f * kb);
    out[2] = (o[0] - yo) / (2.f - 2.f * kr);
}

/* ======================================================================
                              engine
   ====================================================================== */
ColorGradingEngine::ColorGradingEngine()
{
    int n = ADM_cpu_num_processors();
    if(n < 1) n = 1;
    if(n > 32) n = 32;
    pool = new cgWorkerPool(n);
    lut = (int16_t *)ADM_alloc(CG_LUT_NY * CG_LUT_NC * CG_LUT_NC * 4 * sizeof(int16_t));
    lutKey = new resolved;
    memset(lutKey, 0, sizeof(*lutKey));
    lutValid = false;
    lowW = lowH = lowCap = 0;
    lowY = lowA = lowB = tmp1 = tmp2 = tmp3 = tmp4 = NULL;
}

bool ColorGradingEngine::useSimd = true;

void ColorGradingEngine::parallel(cgJobFn fn, void *ctx, int njobs)
{
    pool->run(fn, ctx, njobs);
}

int ColorGradingEngine::threads(void) const
{
    return pool->threads();
}

ColorGradingEngine::~ColorGradingEngine()
{
    delete pool;
    pool = NULL;
    ADM_dezalloc(lut);
    lut = NULL;
    delete lutKey;
    lutKey = NULL;
    ADM_dezalloc(lowY);
    ADM_dezalloc(lowA);
    ADM_dezalloc(lowB);
    ADM_dezalloc(tmp1);
    ADM_dezalloc(tmp2);
    ADM_dezalloc(tmp3);
    ADM_dezalloc(tmp4);
}

/**
    \fn resetParams
*/
void ColorGradingEngine::resetParams(colorGrading *p)
{
    memset(p, 0, sizeof(*p));
    p->highlightRolloff = true;
    p->liftHue = 200.f;     // cool shadows
    p->gammaHue = 40.f;
    p->gainHue = 40.f;      // warm highlights
    p->matrix = 0;
    p->dither = true;
}

/**
    \fn isNeutral
*/
bool ColorGradingEngine::isNeutral(const colorGrading &p)
{
    if(!nearZero(p.exposure) || !nearZero(p.contrast) || !nearZero(p.highlights) || !nearZero(p.shadows)) return false;
    if(!nearZero(p.whites) || !nearZero(p.blacks) || !nearZero(p.clarity)) return false;
    if(!nearZero(p.temperature) || !nearZero(p.tint) || !nearZero(p.vibrance) || !nearZero(p.saturation) || !nearZero(p.hueShift)) return false;
    if(!nearZero(p.liftAmount) || !nearZero(p.liftLuma) || !nearZero(p.gammaAmount) || !nearZero(p.gammaLuma)) return false;
    if(!nearZero(p.gainAmount) || !nearZero(p.gainLuma)) return false;
    if(!nearZero(p.liftSat) || !nearZero(p.gammaSat) || !nearZero(p.gainSat)) return false;
    return true;
}

/**
    \fn matrixCoefficients
*/
void ColorGradingEngine::matrixCoefficients(ADMImage *img, uint32_t sel, float *kr, float *kb)
{
    if(sel == 0 && img)
    {
        switch(img->_colorSpace)
        {
            case ADM_COL_SPC_BT709:         sel = 2; break;
            case ADM_COL_SPC_FCC:
            case ADM_COL_SPC_BT470BG:
            case ADM_COL_SPC_SMPTE170M:
            case ADM_COL_SPC_SMPTE240M:     sel = 1; break;
            case ADM_COL_SPC_BT2020_NCL:
            case ADM_COL_SPC_BT2020_CL:     sel = 3; break;
            default:
                sel = (img->GetHeight(PLANAR_Y) >= 600 || img->GetWidth(PLANAR_Y) >= 1024) ? 2 : 1;
                break;
        }
    }
    switch(sel)
    {
        case 1:  *kr = 0.299f;  *kb = 0.114f;  break;
        case 3:  *kr = 0.2627f; *kb = 0.0593f; break;
        default: *kr = 0.2126f; *kb = 0.0722f; break;
    }
}

/* ----------------------------------------------------------------------
                              analysis
   ---------------------------------------------------------------------- */
/**
    \fn analyze
*/
void ColorGradingEngine::analyze(ADMImage *img, const colorGrading &p, cgFrameStats *st)
{
    memset(st, 0, sizeof(*st));
    int w = img->GetWidth(PLANAR_Y);
    int h = img->GetHeight(PLANAR_Y);
    if(w < 16 || h < 16) return;
    bool mpeg = (img->_range != ADM_COL_RANGE_JPEG);
    float kr, kb;
    matrixCoefficients(img, p.matrix, &kr, &kb);
    float kg = 1.f - kr - kb;
    st->kr = kr;
    st->kb = kb;

    const uint8_t *py = img->GetReadPtr(PLANAR_Y);
    const uint8_t *pu = img->GetReadPtr(PLANAR_U);
    const uint8_t *pv = img->GetReadPtr(PLANAR_V);
    int sy = img->GetPitch(PLANAR_Y);
    int su = img->GetPitch(PLANAR_U);
    int sv = img->GetPitch(PLANAR_V);
    int cw = img->GetWidth(PLANAR_U);
    int ch = img->GetHeight(PLANAR_U);

    int black = mpeg ? 16 : 0;
    int white = mpeg ? 235 : 255;
    float yScale = 1.f / (white - black);
    float cScale = mpeg ? (1.f / 224.f) : (1.f / 255.f);

    // letterbox / pillarbox detection
    int thr = black + 12;
#define ROW_DARK(row, res) { const uint8_t *r_ = py + (row) * sy; int mx_ = 0, sum_ = 0, n_ = 0; \
        for(int x_ = 0; x_ < w; x_ += 4) { int v_ = r_[x_]; if(v_ > mx_) mx_ = v_; sum_ += v_; n_++; } \
        res = (mx_ <= thr + 12) && (sum_ <= (thr) * n_); }
#define COL_DARK(col, res) { int mx_ = 0, sum_ = 0, n_ = 0; \
        for(int y_ = top; y_ < h - bottom; y_ += 4) { int v_ = py[y_ * sy + (col)]; if(v_ > mx_) mx_ = v_; sum_ += v_; n_++; } \
        res = (n_ > 0) && (mx_ <= thr + 12) && (sum_ <= (thr) * n_); }
    int top = 0, bottom = 0, left = 0, right = 0;
    bool d;
    while(top < h / 3)    { ROW_DARK(top, d); if(!d) break; top++; }
    while(bottom < h / 3) { ROW_DARK(h - 1 - bottom, d); if(!d) break; bottom++; }
    if(top >= h / 3 || bottom >= h / 3) { top = bottom = 0; }    // probably a dark frame, not a letterbox
    while(left < w / 3)   { COL_DARK(left, d); if(!d) break; left++; }
    while(right < w / 3)  { COL_DARK(w - 1 - right, d); if(!d) break; right++; }
    if(left >= w / 3 || right >= w / 3) { left = right = 0; }
#undef ROW_DARK
#undef COL_DARK
    // keep a small safety margin
    if(top) top += 2;
    if(bottom) bottom += 2;
    if(left) left += 2;
    if(right) right += 2;
    st->cropTop = top;
    st->cropBottom = bottom;
    st->cropLeft = left;
    st->cropRight = right;

    int x0 = left, x1 = w - right, y0 = top, y1 = h - bottom;
    double area = (double)(x1 - x0) * (y1 - y0);
    int step = (int)sqrt(area / 50000.);
    if(step < 1) step = 1;

    double hist[CG_HIST_BINS];
    memset(hist, 0, sizeof(hist));
    double wb4[3] = {0, 0, 0}, wbW = 0;
    double satSum = 0, satN = 0;
    double clipLo = 0, clipHi = 0, n = 0;

    // linearization table on [0,1]
    float linTab[257];
    for(int i = 0; i <= 256; i++)
        linTab[i] = powf(i / 256.f, CG_GAMMA);

    for(int y = y0; y < y1; y += step)
    {
        const uint8_t *ry = py + y * sy;
        int cy = y >> 1;
        if(cy >= ch) cy = ch - 1;
        const uint8_t *ru = pu + cy * su;
        const uint8_t *rv = pv + cy * sv;
        for(int x = x0; x < x1; x += step)
        {
            int cx = x >> 1;
            if(cx >= cw) cx = cw - 1;
            int yc = ry[x];
            float Y = (yc - black) * yScale;
            float Cb = (ru[cx] - 128) * cScale;
            float Cr = (rv[cx] - 128) * cScale;
            float g[3];
            g[0] = Y + (2.f - 2.f * kr) * Cr;
            g[1] = Y - (2.f * kb * (1.f - kb) / kg) * Cb - (2.f * kr * (1.f - kr) / kg) * Cr;
            g[2] = Y + (2.f - 2.f * kb) * Cb;
            float l[3];
            float mx = -1.f, mn = 2.f;
            for(int i = 0; i < 3; i++)
            {
                float v = clampf(g[i], 0.f, 1.f);
                g[i] = v;
                if(v > mx) mx = v;
                if(v < mn) mn = v;
                float fi = v * 256.f;
                int ii = (int)fi;
                if(ii > 255) ii = 255;
                float fr = fi - ii;
                l[i] = linTab[ii] + (linTab[ii + 1] - linTab[ii]) * fr;
            }
            float L = kr * l[0] + kg * l[1] + kb * l[2];
            float pp = powf(L > 0.f ? L : 0.f, CG_INVGAMMA);
            int bin = (int)(pp * CG_HIST_BINS);
            if(bin >= CG_HIST_BINS) bin = CG_HIST_BINS - 1;
            if(bin < 0) bin = 0;
            hist[bin] += 1.;
            n += 1.;
            if(yc <= black + 1) clipLo += 1.;
            if(yc >= white - 1) clipHi += 1.;
            float chroma = mx - mn;
            if(pp > 0.1f && pp < 0.9f)
            {
                satSum += chroma;
                satN += 1.;
            }
            // neutral-ish, not clipped, not too dark pixels drive the illuminant estimate
            if(mx < 0.96f && L > 0.004f)
            {
                float rel = chroma / (mx + 1e-3f);
                float ww = 1.f - clampf(rel / 0.5f, 0.f, 1.f);
                ww *= ww;
                if(ww > 0.f)
                {
                    for(int i = 0; i < 3; i++)
                    {
                        double q = l[i] * l[i];
                        wb4[i] += ww * q * q;
                    }
                    wbW += ww;
                }
            }
        }
    }
    if(n < 1.) return;

    for(int i = 0; i < CG_HIST_BINS; i++)
        st->hist[i] = (float)(hist[i] / n);
    st->clipLow = (float)(clipLo / n);
    st->clipHigh = (float)(clipHi / n);
    st->meanSat = satN > 0. ? (float)(satSum / satN) : 0.f;

    // trimmed (1%..99%) log average
    double cum = 0, lsum = 0, lw = 0;
    for(int i = 0; i < CG_HIST_BINS; i++)
    {
        double f = st->hist[i];
        double a = cum, b = cum + f;
        cum = b;
        double lo = a < 0.01 ? 0.01 : a;
        double hi = b > 0.99 ? 0.99 : b;
        if(hi <= lo) continue;
        double L = pow((i + 0.5) / CG_HIST_BINS, (double)CG_GAMMA);
        if(L < 1e-4) L = 1e-4;
        lsum += (hi - lo) * log2(L);
        lw += hi - lo;
    }
    st->logKey = lw > 0. ? (float)(lsum / lw) : -2.474f;

    if(wbW > 0.)
    {
        float e[3];
        for(int i = 0; i < 3; i++)
        {
            e[i] = (float)pow(wb4[i] / wbW, 0.25);
            if(e[i] < 1e-5f) e[i] = 1e-5f;
        }
        float lum = kr * e[0] + kg * e[1] + kb * e[2];
        for(int i = 0; i < 3; i++)
            st->illum[i] = e[i] / lum;
        st->illumConfidence = clampf((float)(wbW / (0.10 * n)), 0.f, 1.f);
    }else
    {
        st->illum[0] = st->illum[1] = st->illum[2] = 1.f;
        st->illumConfidence = 0.f;
    }
    st->valid = true;
}

/**
    \fn percentile
*/
float ColorGradingEngine::percentile(const cgFrameStats &st, float fraction)
{
    float cum = 0.f;
    for(int i = 0; i < CG_HIST_BINS; i++)
    {
        float f = st.hist[i];
        if(cum + f >= fraction && f > 0.f)
        {
            float t = (fraction - cum) / f;
            return (i + clampf(t, 0.f, 1.f)) / CG_HIST_BINS;
        }
        cum += f;
    }
    return 1.f;
}

/* ----------------------------------------------------------------------
                              3D LUT
   ---------------------------------------------------------------------- */
typedef struct
{
    const cgResolved *r;
    int16_t          *lut;
} lutJob;

void ColorGradingEngine::jobLut(void *ctx, int job, int njobs)
{
    lutJob *j = (lutJob *)ctx;
    const cgResolved &r = *j->r;
    // Output is only clamped to the code space, so that out of range input
    // (super black / super white) survives a neutral setting untouched.
    float yLo, yS, cS;
    if(r.mpeg)
    {
        yLo = 16.f; yS = 219.f; cS = 224.f;
    }else
    {
        yLo = 0.f; yS = 255.f; cS = 255.f;
    }
    int iv = job;   // one V plane per job
    float cr = (iv * 255.f / (CG_LUT_NC - 1) - 128.f) / cS;
    for(int iu = 0; iu < CG_LUT_NC; iu++)
    {
        float cb = (iu * 255.f / (CG_LUT_NC - 1) - 128.f) / cS;
        int16_t *o = j->lut + ((iv * CG_LUT_NC + iu) * CG_LUT_NY) * 4;
        for(int iy = 0; iy < CG_LUT_NY; iy++)
        {
            float Y = (iy * 255.f / (CG_LUT_NY - 1) - yLo) / yS;
            float res[3];
            gradeNode(r, Y, cb, cr, res);
            float vy = clampf(res[0] * yS + yLo, 0.f, 255.f);
            float vu = clampf(res[1] * cS + 128.f, 0.f, 255.f);
            float vv = clampf(res[2] * cS + 128.f, 0.f, 255.f);
            o[0] = (int16_t)lrintf(vy * 64.f);
            o[1] = (int16_t)lrintf(vu * 64.f);
            o[2] = (int16_t)lrintf(vv * 64.f);
            o[3] = 0;
            o += 4;
        }
    }
}

/**
    \fn lutReusable
    \brief true if the LUT built for b is visually identical for a
*/
static bool lutReusable(const cgResolved &a, const cgResolved &b)
{
    if(a.mpeg != b.mpeg || a.rolloff != b.rolloff || a.anchor != b.anchor || a.hueOn != b.hueOn || a.rangeSatOn != b.rangeSatOn)
        return false;
    const float tol = 4e-4f;
#define CG_CLOSE(f) if(fabsf(a.f - b.f) > tol) return false;
    CG_CLOSE(kr) CG_CLOSE(kg) CG_CLOSE(kb)
    for(int i = 0; i < 3; i++)
    {
        if(fabsf(a.gainLin[i] - b.gainLin[i]) > tol * (a.gainLin[i] > 1.f ? a.gainLin[i] : 1.f)) return false;
        CG_CLOSE(lift[i]) CG_CLOSE(gain[i]) CG_CLOSE(gexp[i])
    }
    CG_CLOSE(blacks) CG_CLOSE(whites) CG_CLOSE(contrast)
    CG_CLOSE(pmax) CG_CLOSE(anchorPW) CG_CLOSE(expo) CG_CLOSE(hueCos) CG_CLOSE(hueSin)
    CG_CLOSE(sat) CG_CLOSE(vib)
    CG_CLOSE(rangeSat[0]) CG_CLOSE(rangeSat[1]) CG_CLOSE(rangeSat[2])
#undef CG_CLOSE
    return true;
}

void ColorGradingEngine::buildLut(const resolved &r)
{
    if(lutValid && lutReusable(r, *lutKey))
        return;
    lutJob j;
    j.r = &r;
    j.lut = lut;
    pool->run(jobLut, &j, CG_LUT_NC);
    memcpy(lutKey, &r, sizeof(r));
    lutValid = true;
}

static inline void tetra(const int16_t *c0, int fy, int fu, int fv, int *o)
{
    const int16_t *c1, *c2;
    int w[4];
    tetraSelect(c0, fy, fu, fv, &c1, &c2, w);
    const int16_t *c3 = c0 + TETRA_DY + TETRA_DU + TETRA_DV;
    o[0] = c0[0] * w[0] + c1[0] * w[1] + c2[0] * w[2] + c3[0] * w[3];
    o[1] = c0[1] * w[0] + c1[1] * w[1] + c2[1] * w[2] + c3[1] * w[3];
    o[2] = c0[2] * w[0] + c1[2] * w[1] + c2[2] * w[2] + c3[2] * w[3];
}

/**
    \fn tetraBlock
    \brief the 4 luma pixels of a 2x2 block (luma in 1/64 code units, chroma summed)
*/
static inline void tetraBlock(const applyJob *a, const int16_t *base, const int *yy, int fu, int fv,
                              int *res, int *su, int *sv)
{
    int o[3];
    int u = 0, v = 0;
    for(int k = 0; k < 4; k++)
    {
        tetra(base + a->idxY[yy[k]], a->frY[yy[k]], fu, fv, o);
        res[k] = (o[0] + 128) >> 8;   // 1/64 code units
        u += o[1];
        v += o[2];
    }
    *su = u;
    *sv = v;
}

/**
    \fn applyRows
    \brief LUT pass over chroma rows cy0..cy1-1 (C); applyRowsSSE in cgEngineSSE.cpp
*/
static void applyRows(const applyJob *a, int cy0, int cy1)
{
    applyRowsTemplate<tetraBlock>(a, cy0, cy1);
}

void ColorGradingEngine::jobApply(void *ctx, int job, int njobs)
{
    applyJob *a = (applyJob *)ctx;
    int cy0 = (int)((int64_t)a->ch * job / njobs);
    int cy1 = (int)((int64_t)a->ch * (job + 1) / njobs);
#ifdef ADM_CPU_HAS_SIMD
    if(useSimd)
    {
        applyRowsSSE(a, cy0, cy1);
        return;
    }
#endif
    applyRows(a, cy0, cy1);
}

void ColorGradingEngine::applyLut(ADMImage *img, bool dither, bool mpeg)
{
    applyJob a;
    a.lut = lut;
    a.py = img->GetWritePtr(PLANAR_Y);
    a.pu = img->GetWritePtr(PLANAR_U);
    a.pv = img->GetWritePtr(PLANAR_V);
    a.sy = img->GetPitch(PLANAR_Y);
    a.su = img->GetPitch(PLANAR_U);
    a.sv = img->GetPitch(PLANAR_V);
    a.w = img->GetWidth(PLANAR_Y);
    a.h = img->GetHeight(PLANAR_Y);
    a.cw = img->GetWidth(PLANAR_U);
    a.ch = img->GetHeight(PLANAR_U);
    a.dither = dither;
    for(int c = 0; c < 256; c++)
    {
        int i, f;
        // luma axis
        int num = c * (CG_LUT_NY - 1);
        i = num / 255;
        f = ((num - i * 255) * 256 + 127) / 255;
        if(i >= CG_LUT_NY - 1) { i = CG_LUT_NY - 2; f = 256; }
        a.idxY[c] = i * TETRA_DY;
        a.frY[c] = f;
        // chroma axes
        num = c * (CG_LUT_NC - 1);
        i = num / 255;
        f = ((num - i * 255) * 256 + 127) / 255;
        if(i >= CG_LUT_NC - 1) { i = CG_LUT_NC - 2; f = 256; }
        a.idxU[c] = i * TETRA_DU;
        a.idxV[c] = i * TETRA_DV;
        a.frC[c] = f;
    }
    int njobs = pool->threads() * 4;
    if(njobs > a.ch) njobs = a.ch;
    pool->run(jobApply, &a, njobs);
}

/* ----------------------------------------------------------------------
                    local stage (shadows / highlights / clarity)
   ---------------------------------------------------------------------- */
bool ColorGradingEngine::allocLow(int w, int h)
{
    int need = w * h;
    lowW = w;
    lowH = h;
    if(need <= lowCap) return true;
    float **bufs[7] = { &lowY, &lowA, &lowB, &tmp1, &tmp2, &tmp3, &tmp4 };
    for(int i = 0; i < 7; i++)
    {
        ADM_dezalloc(*bufs[i]);
        *bufs[i] = (float *)ADM_alloc(need * sizeof(float));
        if(!*bufs[i])
        {
            lowCap = 0;
            return false;
        }
    }
    lowCap = need;
    return true;
}

typedef struct
{
    // downsample
    const uint8_t *py;
    int     sy, w, h;
    float   black, invRange;
    float   *low;
    int     lw, lh;
    // box filter: up to 2 planes
    const float *src[2];
    float   *dst[2];
    int     planes;
    int     radius;
} lowJob;

void ColorGradingEngine::jobDown(void *ctx, int job, int njobs)
{
    lowJob *j = (lowJob *)ctx;
    int r0 = (int)((int64_t)j->lh * job / njobs);
    int r1 = (int)((int64_t)j->lh * (job + 1) / njobs);
    for(int ly = r0; ly < r1; ly++)
    {
        int ya = ly * 4, yb = ya + 4;
        if(yb > j->h) yb = j->h;
        float *o = j->low + ly * j->lw;
        for(int lx = 0; lx < j->lw; lx++)
        {
            int xa = lx * 4, xb = xa + 4;
            if(xb > j->w) xb = j->w;
            int sum = 0, n = 0;
            for(int y = ya; y < yb; y++)
            {
                const uint8_t *r = j->py + y * j->sy;
                for(int x = xa; x < xb; x++)
                    sum += r[x];
                n += xb - xa;
            }
            o[lx] = ((float)sum / n - j->black) * j->invRange;
        }
    }
}

void ColorGradingEngine::jobBoxH(void *ctx, int job, int njobs)
{
    lowJob *j = (lowJob *)ctx;
    int W = j->lw, R = j->radius;
    int r0 = (int)((int64_t)j->lh * job / njobs);
    int r1 = (int)((int64_t)j->lh * (job + 1) / njobs);
    for(int p = 0; p < j->planes; p++)
    {
        for(int y = r0; y < r1; y++)
        {
            const float *s = j->src[p] + y * W;
            float *d = j->dst[p] + y * W;
            double acc = 0;
            int lo = 0, hi = -1;    // current window [lo,hi]
            for(int x = 0; x < W; x++)
            {
                int nlo = x - R; if(nlo < 0) nlo = 0;
                int nhi = x + R; if(nhi > W - 1) nhi = W - 1;
                while(hi < nhi) acc += s[++hi];
                while(lo < nlo) acc -= s[lo++];
                d[x] = (float)(acc / (hi - lo + 1));
            }
        }
    }
}

void ColorGradingEngine::jobBoxV(void *ctx, int job, int njobs)
{
    lowJob *j = (lowJob *)ctx;
    int W = j->lw, H = j->lh, R = j->radius;
    int x0 = (int)((int64_t)W * job / njobs);
    int x1 = (int)((int64_t)W * (job + 1) / njobs);
    int cols = x1 - x0;
    if(cols <= 0) return;
    double *acc = new double[cols];
    for(int p = 0; p < j->planes; p++)
    {
        const float *s = j->src[p];
        float *d = j->dst[p];
        for(int i = 0; i < cols; i++) acc[i] = 0;
        int lo = 0, hi = -1;
        for(int y = 0; y < H; y++)
        {
            int nlo = y - R; if(nlo < 0) nlo = 0;
            int nhi = y + R; if(nhi > H - 1) nhi = H - 1;
            while(hi < nhi)
            {
                hi++;
                const float *row = s + hi * W + x0;
                for(int i = 0; i < cols; i++) acc[i] += row[i];
            }
            while(lo < nlo)
            {
                const float *row = s + lo * W + x0;
                for(int i = 0; i < cols; i++) acc[i] -= row[i];
                lo++;
            }
            double inv = 1.0 / (hi - lo + 1);
            float *o = d + y * W + x0;
            for(int i = 0; i < cols; i++) o[i] = (float)(acc[i] * inv);
        }
    }
    delete [] acc;
}

typedef struct
{
    uint8_t *py, *pu, *pv;
    int     sy, su, sv, w, h, cw, ch;
    const float *A, *B;
    int     lw, lh;
    float   black, range, invRange;
    float   cLo, cHi, yLo, yHi;
    bool    dither;
    float   gTab[CG_TONE_TAB + 1];
    float   kTab[CG_TONE_TAB + 1];
    int     *xi;        // per luma column: low-res index
    float   *xw;        // per luma column: weight of xi+1
} localJob;

/**
    \fn localLumaPixel
    \brief one luma pixel of the local stage
*/
static inline uint8_t localLumaPixel(const localRow &c, float A, float B, int y, float d, float *gain)
{
    float yv = (y - c.black) * c.invRange;
    float base = A * yv + B;
    float bi = base * (float)CG_TONE_TAB;
    if(bi < 0.f) bi = 0.f;
    if(bi > (float)CG_TONE_TAB) bi = (float)CG_TONE_TAB;
    int ii = (int)(bi + 0.5f);
    float G = c.gTab[ii];
    float yo = G * (base + (yv - base) * c.kTab[ii]);
    if(yo > 0.9f)
        yo = 0.9f + 0.1f * tanhf((yo - 0.9f) * 10.f);
    *gain = G;
    float code = yo * c.range + c.black + d;
    if(code < c.yLo) code = c.yLo;
    if(code > c.yHi) code = c.yHi;
    return (uint8_t)(int)code;
}

/**
    \fn localChromaPixel
    \brief one chroma sample (U and V) of the local stage, g = mean gain of the 2 luma columns
*/
static inline void localChromaPixel(const localRow &c, float g, uint8_t *u, uint8_t *v)
{
    if(g > 1.6f) g = 1.6f;
    float uu = 128.f + (*u - 128.f) * g + 0.5f;
    float vv = 128.f + (*v - 128.f) * g + 0.5f;
    if(uu < c.cLo) uu = c.cLo;
    if(uu > c.cHi) uu = c.cHi;
    if(vv < c.cLo) vv = c.cLo;
    if(vv > c.cHi) vv = c.cHi;
    *u = (uint8_t)(int)uu;
    *v = (uint8_t)(int)vv;
}

/**
    \fn localLuma
    \brief luma pixels x0..x1-1 of one row (C); localLumaSSE in cgEngineSSE.cpp does the interior
           4 pixels at a time
*/
static inline void localLuma(const localRow &rc, uint8_t *yr, const float *rowA, const float *rowB,
                             const int *xIdx, const float *xWgt, const float *dRow, float *gainRow, int x0, int x1)
{
    const localRow c = rc;  // local copy: stores through yr may alias anything reached by reference
    for(int x = x0; x < x1; x++)
    {
        int xi = xIdx[x];
        float xw = xWgt[x];
        float A = rowA[xi] + (rowA[xi + 1] - rowA[xi]) * xw;
        float B = rowB[xi] + (rowB[xi + 1] - rowB[xi]) * xw;
        yr[x] = localLumaPixel(c, A, B, yr[x], dRow[x & 7], gainRow + x);
    }
}

/**
    \fn localChroma
    \brief chroma columns cx0..cx1-1 of one row (C); localChromaSSE in cgEngineSSE.cpp
*/
static inline void localChroma(const localRow &rc, uint8_t *u, uint8_t *v, const float *gainRow, int w, int cx0, int cx1)
{
    const localRow c = rc;
    for(int cx = cx0; cx < cx1; cx++)
    {
        int x1 = 2 * cx + 1;
        if(x1 >= w) x1 = 2 * cx;
        localChromaPixel(c, 0.5f * (gainRow[2 * cx] + gainRow[x1]), u + cx, v + cx);
    }
}

void ColorGradingEngine::jobLocal(void *ctx, int job, int njobs)
{
    const localJob *j = (const localJob *)ctx;
    // everything used in the pixel loops goes to locals: stores through uint8_t pointers
    // may alias anything, which would otherwise force reloads on every pixel
    const int w = j->w, h = j->h, lw = j->lw, lh = j->lh, cw = j->cw;
    const float black = j->black, range = j->range, invRange = j->invRange;
    const float yLo = j->yLo, yHi = j->yHi + 0.99f, cLo = j->cLo, cHi = j->cHi + 0.99f;
    localRow rc;
    rc.black = black; rc.range = range; rc.invRange = invRange;
    rc.yLo = yLo; rc.yHi = yHi; rc.cLo = cLo; rc.cHi = cHi;
    rc.gTab = j->gTab; rc.kTab = j->kTab;
    const int *xIdx = j->xi;
    const float *xWgt = j->xw;
    const bool dither = j->dither;
    int cy0 = (int)((int64_t)j->ch * job / njobs);
    int cy1 = (int)((int64_t)j->ch * (job + 1) / njobs);
    float *rowA = new float[lw * 2];
    float *rowB = rowA + lw;
    float *gainRow = new float[w];
    float ditherTab[64];
    for(int i = 0; i < 64; i++)
        ditherTab[i] = dither ? (bayer8[i] + 0.5f) * (1.f / 64.f) : 0.5f;
    for(int cy = cy0; cy < cy1; cy++)
    {
        for(int k = 0; k < 2; k++)
        {
            int ly = 2 * cy + k;
            if(ly >= h) break;
            // vertical interpolation of the guided filter coefficients
            float fy = (ly + 0.5f) * 0.25f - 0.5f;
            int y0 = (int)floorf(fy);
            float wy = fy - y0;
            if(y0 < 0) { y0 = 0; wy = 0.f; }
            if(y0 >= lh - 1) { y0 = lh - 1; wy = 0.f; }
            int y1 = (y0 + 1 < lh) ? y0 + 1 : y0;
            const float *a0 = j->A + y0 * lw, *a1 = j->A + y1 * lw;
            const float *b0 = j->B + y0 * lw, *b1 = j->B + y1 * lw;
            for(int i = 0; i < lw; i++)
            {
                rowA[i] = a0[i] + (a1[i] - a0[i]) * wy;
                rowB[i] = b0[i] + (b1[i] - b0[i]) * wy;
            }
            uint8_t *yr = j->py + ly * j->sy;
            const float *dRow = ditherTab + (((ly + 2) & 7) << 3);
            int xs = 0, xe = 0;     // [xs, xe[ done by the SSE code
#ifdef ADM_CPU_HAS_SIMD
            if(useSimd)
            {
                int kEnd = lw - 2;              // the 4 low-res columns k-1..k+2 must exist
                if(kEnd > w / 4) kEnd = w / 4;  // and the 4 pixels
                if(kEnd > 1)
                {
                    localLumaSSE(rc, yr, rowA, rowB, dRow, gainRow, kEnd);
                    xs = 4;
                    xe = 4 * kEnd;
                }
            }
#endif
            localLuma(rc, yr, rowA, rowB, xIdx, xWgt, dRow, gainRow, 0, xs);
            localLuma(rc, yr, rowA, rowB, xIdx, xWgt, dRow, gainRow, xe > xs ? xe : 0, w);
            // chroma follows the gain (gamma domain scaling keeps saturation)
            if(k == 1 || 2 * cy + 1 >= h)
            {
                uint8_t *u = j->pu + cy * j->su;
                uint8_t *v = j->pv + cy * j->sv;
                int cs = 0;
#ifdef ADM_CPU_HAS_SIMD
                if(useSimd)
                {
                    int mEnd = (w / 2) / 4;     // 4 chroma columns with both luma columns each
                    if(mEnd > cw / 4) mEnd = cw / 4;
                    localChromaSSE(rc, u, v, gainRow, mEnd);
                    cs = 4 * mEnd;
                }
#endif
                localChroma(rc, u, v, gainRow, w, cs, cw);
            }
        }
    }
    delete [] gainRow;
    delete [] rowA;
}

void ColorGradingEngine::localStage(ADMImage *img, const colorGrading &p, bool mpeg)
{
    float sh = clampf(p.shadows, -1.f, 1.f);
    float hl = clampf(p.highlights, -1.f, 1.f);
    float cl = clampf(p.clarity, -1.f, 1.f);
    if(nearZero(sh) && nearZero(hl) && nearZero(cl))
        return;

    int w = img->GetWidth(PLANAR_Y);
    int h = img->GetHeight(PLANAR_Y);
    int lw = (w + 3) / 4, lh = (h + 3) / 4;
    if(lw < 4 || lh < 4) return;
    if(!allocLow(lw, lh)) return;

    float black = mpeg ? 16.f : 0.f;
    float range = mpeg ? 219.f : 255.f;
    int njobs = pool->threads() * 2;

    // 1. low resolution luma
    lowJob lj;
    memset(&lj, 0, sizeof(lj));
    lj.py = img->GetReadPtr(PLANAR_Y);
    lj.sy = img->GetPitch(PLANAR_Y);
    lj.w = w;
    lj.h = h;
    lj.black = black;
    lj.invRange = 1.f / range;
    lj.low = lowY;
    lj.lw = lw;
    lj.lh = lh;
    pool->run(jobDown, &lj, (njobs < lh) ? njobs : lh);

    // 2. fast guided filter (self guided), coefficients a,b
    int radius = (int)lrintf(lh / 22.f);
    if(radius < 2) radius = 2;
    lj.radius = radius;
    int n = lw * lh;
    for(int i = 0; i < n; i++)
        tmp1[i] = lowY[i] * lowY[i];
    lj.planes = 2;
    lj.src[0] = lowY; lj.src[1] = tmp1;
    lj.dst[0] = tmp2; lj.dst[1] = tmp3;
    pool->run(jobBoxH, &lj, (njobs < lh) ? njobs : lh);
    lj.src[0] = tmp2; lj.src[1] = tmp3;
    lj.dst[0] = lowA; lj.dst[1] = tmp4;      // mean I, mean II
    pool->run(jobBoxV, &lj, (njobs < lw) ? njobs : lw);
    const float eps = 0.012f;
    for(int i = 0; i < n; i++)
    {
        float m = lowA[i];
        float var = tmp4[i] - m * m;
        if(var < 0.f) var = 0.f;
        float a = var / (var + eps);
        tmp1[i] = a;
        tmp2[i] = m - a * m;
    }
    lj.src[0] = tmp1; lj.src[1] = tmp2;
    lj.dst[0] = tmp3; lj.dst[1] = tmp4;
    pool->run(jobBoxH, &lj, (njobs < lh) ? njobs : lh);
    lj.src[0] = tmp3; lj.src[1] = tmp4;
    lj.dst[0] = lowA; lj.dst[1] = lowB;
    pool->run(jobBoxV, &lj, (njobs < lw) ? njobs : lw);

    // 3. per pixel
    localJob *J = new localJob;
    J->py = img->GetWritePtr(PLANAR_Y);
    J->pu = img->GetWritePtr(PLANAR_U);
    J->pv = img->GetWritePtr(PLANAR_V);
    J->sy = img->GetPitch(PLANAR_Y);
    J->su = img->GetPitch(PLANAR_U);
    J->sv = img->GetPitch(PLANAR_V);
    J->w = w;
    J->h = h;
    J->cw = img->GetWidth(PLANAR_U);
    J->ch = img->GetHeight(PLANAR_U);
    J->A = lowA;
    J->B = lowB;
    J->lw = lw;
    J->lh = lh;
    J->black = black;
    J->range = range;
    J->invRange = 1.f / range;
    J->yLo = 0.f;
    J->yHi = 255.f;
    J->cLo = 0.f;
    J->cHi = 255.f;
    J->dither = p.dither;
    for(int i = 0; i <= CG_TONE_TAB; i++)
    {
        float b = (float)i / CG_TONE_TAB;
        float ws = 1.f - smoothstepf(0.f, 0.6f, b);
        float wh = smoothstepf(0.4f, 1.f, b);
        float ev = 1.5f * sh * ws + 1.5f * hl * wh;
        J->gTab[i] = exp2f(ev / CG_GAMMA);
        float wc = clampf(4.f * b * (1.f - b), 0.f, 1.f);
        J->kTab[i] = 1.f + 0.9f * cl * wc;
    }
    J->xi = new int[w];
    J->xw = new float[w];
    for(int x = 0; x < w; x++)
    {
        float fx = (x + 0.5f) * 0.25f - 0.5f;
        int xi = (int)floorf(fx);
        float xw = fx - xi;
        if(xi < 0) { xi = 0; xw = 0.f; }
        if(xi >= lw - 1) { xi = lw - 2; xw = 1.f; }
        J->xi[x] = xi;
        J->xw[x] = xw;
    }
    int nj = pool->threads() * 4;
    if(nj > J->ch) nj = J->ch;
    pool->run(jobLocal, J, nj);
    delete [] J->xi;
    delete [] J->xw;
    delete J;
}

/**
    \fn process
*/
void ColorGradingEngine::process(ADMImage *img, const colorGrading &p)
{
    if(!img || !lut) return;
    if(isNeutral(p)) return;
    bool mpeg = (img->_range != ADM_COL_RANGE_JPEG);
    float kr, kb;
    matrixCoefficients(img, p.matrix, &kr, &kb);

    // skip the LUT pass if the global part is an identity
    colorGrading pNoLocal = p;
    pNoLocal.shadows = 0.f;
    pNoLocal.highlights = 0.f;
    pNoLocal.clarity = 0.f;
    if(!isNeutral(pNoLocal))
    {
        resolved r;
        resolveParams(p, kr, kb, mpeg, &r);
        buildLut(r);
        applyLut(img, p.dither, mpeg);
    }
    localStage(img, p, mpeg);
}
// EOF
