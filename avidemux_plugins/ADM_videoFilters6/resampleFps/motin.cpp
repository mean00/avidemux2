/***************************************************************************

                          Motion interpolation
        Copyright 2026 szlldm

    Optical flow: DIS (Dense Inverse Search)
        T. Kroeger, R. Timofte, D. Dai, L. Van Gool:
        "Fast Optical Flow using Dense Inverse Search", ECCV 2016
    Frame synthesis: flow splatting + occlusion reasoning, vector selection
        S. Baker, D. Scharstein, J.P. Lewis, S. Roth, M.J. Black, R. Szeliski:
        "A Database and Evaluation Methodology for Optical Flow", IJCV 2011
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#include <math.h>
#include <float.h>
#include <stddef.h>
#include <pthread.h>
#include <atomic>
#include "motin.h"
#include "ADM_cpuCap.h"
#include "ADM_cpuSIMD.h"

/* ---------------------------------------------------------------------------
    Tunables
--------------------------------------------------------------------------- */
#define MOTIN_PATCH         8       // DIS patch size (kernels assume 8)
#define MOTIN_PSTRIDE       4       // DIS patch stride (50% overlap)
#define MOTIN_STRIPE_ROWS   8       // patch rows per search stripe
#define MOTIN_PAD           16      // border of the pyramid images
#define MOTIN_MAX_LEVELS    12
#define MOTIN_MAX_THREADS   32
#define MOTIN_MIN_SIZE      64      // smaller images are not handled

#ifndef MOTIN_WORK_AREA
#define MOTIN_WORK_AREA     (1280*720)  // the finest flow level is at most this large
#endif
#ifndef MOTIN_ITERS
#define MOTIN_ITERS         12      // gradient descent iterations per pass
#endif
#ifndef MOTIN_CONVERGED
#define MOTIN_CONVERGED     1e-3f   // squared step length (pixels) to stop the descent
#endif
#ifndef MOTIN_MAX_STEP
#define MOTIN_MAX_STEP      1.0f    // max. descent step (pixels of the level)
#endif
#ifndef MOTIN_SELECT_DIST
#define MOTIN_SELECT_DIST   2       // distance of the neighbour candidates (working pixels)
#endif
#ifndef MOTIN_SELECT_BIAS
#define MOTIN_SELECT_BIAS   0.8f    // preference of the splatted vector
#endif
#ifndef MOTIN_SELECT_SMOOTH
#define MOTIN_SELECT_SMOOTH 4.0f    // vector selection: penalty of deviating from the neighbourhood median
#endif
#ifndef MOTIN_OCC_PENALTY
#define MOTIN_OCC_PENALTY   32.0f   // splat priority penalty of occluded pixels
#endif
#ifndef MOTIN_FAIL_LOW
#define MOTIN_FAIL_LOW      10.0f   // local compensation error: start fading to blend
#endif
#ifndef MOTIN_FAIL_HIGH
#define MOTIN_FAIL_HIGH     30.0f   // local compensation error: fully blended
#endif
#ifndef MOTIN_FAIL_VECTOR
#define MOTIN_FAIL_VECTOR   2.0f    // weight of the vector field irregularity in the reliability
#endif
#ifndef MOTIN_FAIL_RADIUS
#define MOTIN_FAIL_RADIUS   8       // box radius of the reliability measure (working pixels)
#endif
#ifndef MOTIN_OCC_RADIUS
#define MOTIN_OCC_RADIUS    2       // box radius of the occlusion map smoothing
#endif
#ifndef MOTIN_SCENE_OCC
#define MOTIN_SCENE_OCC     0.8f    // occluded fraction above this is a scene change
#endif

// Padded float plane
struct motinPlane
{
    float   *mem;
    float   *data;      // points to pixel (0,0)
    int     w, h, stride;

    motinPlane() : mem(NULL), data(NULL), w(0), h(0), stride(0) {}
    void alloc(int ww, int hh)
    {
        w = ww;
        h = hh;
        stride = (w + 2 * MOTIN_PAD + 3) & ~3;
        mem = (float *)ADM_alloc(sizeof(float) * (size_t)stride * (h + 2 * MOTIN_PAD));
        memset(mem, 0, sizeof(float) * (size_t)stride * (h + 2 * MOTIN_PAD));
        data = mem + (size_t)MOTIN_PAD * stride + MOTIN_PAD;
    }
    void release()
    {
        if (mem) ADM_dealloc(mem);
        mem = data = NULL;
    }
    inline float *row(int y) const { return data + (ptrdiff_t)y * stride; }
    // replicate the edge pixels into the border
    void extend()
    {
        for (int y = 0; y < h; y++)
        {
            float *r = row(y);
            float l = r[0], rr = r[w - 1];
            for (int i = 1; i <= MOTIN_PAD; i++)
            {
                r[-i] = l;
                r[w - 1 + i] = rr;
            }
        }
        size_t len = sizeof(float) * (w + 2 * MOTIN_PAD);
        for (int i = 1; i <= MOTIN_PAD; i++)
        {
            memcpy(row(-i) - MOTIN_PAD, row(0) - MOTIN_PAD, len);
            memcpy(row(h - 1 + i) - MOTIN_PAD, row(h - 1) - MOTIN_PAD, len);
        }
    }
};

// One pyramid level. Index [d]: 0 = frame A, 1 = frame B. Flow direction: reference frame d, target frame 1-d.
struct motinLevel
{
    int         w, h;
    motinPlane  img[2];
    float       *gx[2], *gy[2];     // Sobel gradients, w*h
    int         nx, ny;             // patch grid
    int         *px, *py;           // patch top-left coordinates
    float       *pu[2], *pv[2];     // sparse (per patch) flow
    float       *pinfo[2];          // per patch: mean gx, mean gy, inverse Hessian (3)
    float       *fu[2], *fv[2];     // dense flow, w*h
};

#define MOTIN_PINFO 5

typedef void (*motinPatchEvalFn)(const float *i0, const float *i1, int stride,
                                 const float *gx, const float *gy, int gstride,
                                 float fx, float fy, float *sums);
typedef void (*motinDensifyFn)(const float *i0, const float *i1, int stride,
                               float fx, float fy, float u, float v,
                               float *accU, float *accV, float *accW);

struct motinPriv;
typedef void (*motinJob)(motinPriv *p, void *arg, int idx, int count);

struct motinWorker
{
    motinPriv   *p;
    int         idx;
};

struct motinPriv
{
    int         W, H;               // frame size
    int         fs, cs;             // finest / coarsest pyramid level index
    float       scale, invScale;    // full resolution / finest level
    int         threads;
    bool        enabled;
    bool        valid;              // estimation done and usable
    bool        sceneChange;
    ADMImage    *frame[2];          // source frames, owned by the caller (see estimateMotion)
    motinLevel  lv[MOTIN_MAX_LEVELS];
    // working (finest level) resolution maps
    int         ww, wh;
    float       *occ[2];            // 0 = visible in the other frame, 1 = occluded
    float       *err[2];            // photometric matching error
    std::atomic<uint64_t> *splat[2];    // splat buffers: priority (high 32 bits) | source pixel
    float       *mx, *my;           // motion field at time t (A->B motion)
    float       *fail;              // 0 = compensation reliable, 1 = use blend
    float       *tmpA, *tmpB, *tmpC, *boxTmp;
    int         *holes, *holes2;
    float       *acc;               // per thread densification accumulators (3*ww each)
    double      *rowSum;            // per row sums (scene change test)
    // persistent worker threads, see motinParallel
    motinWorker     worker[MOTIN_MAX_THREADS];
    pthread_t       th[MOTIN_MAX_THREADS];
    int             nworkers;
    pthread_mutex_t poolMutex;
    pthread_cond_t  poolStart, poolDone;
    unsigned int    poolGen;        // incremented for each job
    int             poolPending;    // workers still running the current job
    bool            poolQuit;
    motinJob        poolFn;
    void            *poolArg;
    int             poolCount;
    motinPatchEvalFn    patchEval;
    motinDensifyFn      densify;
    bool                simd;
};

////////////////////
// Threading helpers

static void *motinWorkerEntry(void *ptr)
{
    motinWorker *w = (motinWorker *)ptr;
    motinPriv *p = w->p;
    unsigned int seen = 0;
    pthread_mutex_lock(&p->poolMutex);
    for (;;)
    {
        while (p->poolGen == seen && !p->poolQuit)
            pthread_cond_wait(&p->poolStart, &p->poolMutex);
        if (p->poolQuit)
            break;
        seen = p->poolGen;
        if (w->idx < p->poolCount)
        {
            motinJob fn = p->poolFn;
            void *arg = p->poolArg;
            int count = p->poolCount;
            pthread_mutex_unlock(&p->poolMutex);
            fn(p, arg, w->idx, count);
            pthread_mutex_lock(&p->poolMutex);
            if (--p->poolPending == 0)
                pthread_cond_signal(&p->poolDone);
        }
    }
    pthread_mutex_unlock(&p->poolMutex);
    return NULL;
}

static void motinPoolStart(motinPriv *p)
{
    pthread_mutex_init(&p->poolMutex, NULL);
    pthread_cond_init(&p->poolStart, NULL);
    pthread_cond_init(&p->poolDone, NULL);
    p->poolGen = 0;
    p->poolPending = 0;
    p->poolQuit = false;
    p->poolFn = NULL;
    p->poolArg = NULL;
    p->poolCount = 0;
    p->nworkers = 0;
    for (int i = 1; i < p->threads; i++)
    {
        p->worker[i].p = p;
        p->worker[i].idx = i;
        if (pthread_create(&p->th[i], NULL, motinWorkerEntry, &p->worker[i]))
            break;
        p->nworkers++;
    }
    p->threads = 1 + p->nworkers;   // the caller's thread is worker 0
}

static void motinPoolStop(motinPriv *p)
{
    pthread_mutex_lock(&p->poolMutex);
    p->poolQuit = true;
    pthread_cond_broadcast(&p->poolStart);
    pthread_mutex_unlock(&p->poolMutex);
    for (int i = 1; i <= p->nworkers; i++)
        pthread_join(p->th[i], NULL);
    pthread_cond_destroy(&p->poolDone);
    pthread_cond_destroy(&p->poolStart);
    pthread_mutex_destroy(&p->poolMutex);
}

// run fn(p, arg, idx, count) for idx = 0..count-1 in parallel, returns when all are done
static void motinParallel(motinPriv *p, motinJob fn, void *arg, int count = 0)
{
    if (count <= 0 || count > p->threads)
        count = p->threads;
    if (count == 1)
    {
        fn(p, arg, 0, 1);
        return;
    }
    pthread_mutex_lock(&p->poolMutex);
    p->poolFn = fn;
    p->poolArg = arg;
    p->poolCount = count;
    p->poolPending = count - 1;
    p->poolGen++;
    pthread_cond_broadcast(&p->poolStart);
    pthread_mutex_unlock(&p->poolMutex);
    fn(p, arg, 0, count);
    pthread_mutex_lock(&p->poolMutex);
    while (p->poolPending)
        pthread_cond_wait(&p->poolDone, &p->poolMutex);
    pthread_mutex_unlock(&p->poolMutex);
}

/////////////////////
// C Sampling helpers

static inline float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

// bilinear sample of an unpadded float map, coordinates clamped to the map
static inline float sampleMap(const float *m, int w, int h, float x, float y)
{
    x = clampf(x, 0.f, (float)(w - 1));
    y = clampf(y, 0.f, (float)(h - 1));
    int ix = (int)x, iy = (int)y;
    float fx = x - ix, fy = y - iy;
    int ix1 = (ix < w - 1) ? ix + 1 : ix;
    int iy1 = (iy < h - 1) ? iy + 1 : iy;
    const float *r0 = m + (size_t)iy * w;
    const float *r1 = m + (size_t)iy1 * w;
    float a = r0[ix] + (r0[ix1] - r0[ix]) * fx;
    float b = r1[ix] + (r1[ix1] - r1[ix]) * fx;
    return a + (b - a) * fy;
}

// bilinear sample of a padded plane, coordinates clamped to the image
static inline float samplePlane(const motinPlane &pl, float x, float y)
{
    x = clampf(x, 0.f, (float)(pl.w - 1));
    y = clampf(y, 0.f, (float)(pl.h - 1));
    int ix = (int)x, iy = (int)y;
    float fx = x - ix, fy = y - iy;
    const float *r0 = pl.row(iy) + ix;
    const float *r1 = r0 + pl.stride;   // border is replicated, +1 is always valid
    float a = r0[0] + (r0[1] - r0[0]) * fx;
    float b = r1[0] + (r1[1] - r1[0]) * fx;
    return a + (b - a) * fy;
}

// bilinear sample of an 8 bit plane, coordinates clamped to the plane
static inline float sample8(const uint8_t *p, int stride, int w, int h, float x, float y)
{
    x = clampf(x, 0.f, (float)(w - 1));
    y = clampf(y, 0.f, (float)(h - 1));
    int ix = (int)x, iy = (int)y;
    float fx = x - ix, fy = y - iy;
    int ix1 = (ix < w - 1) ? 1 : 0;
    int iy1 = (iy < h - 1) ? stride : 0;
    const uint8_t *r0 = p + (size_t)iy * stride + ix;
    float a = r0[0] + (r0[ix1] - r0[0]) * fx;
    float b = r0[iy1] + (r0[iy1 + ix1] - r0[iy1]) * fx;
    return a + (b - a) * fy;
}

static inline uint8_t toByte(float v)
{
    int i = (int)(v + 0.5f);
    return (uint8_t)((i < 0) ? 0 : ((i > 255) ? 255 : i));
}

////////////////////////
// SSE2 sampling helpers
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
static inline __m128 lerp_ps(__m128 a, __m128 b, __m128 f)
{
    return _mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), f));
}

static inline __m128 select_ps(__m128 mask, __m128 a, __m128 b) // mask ? a : b
{
    return _mm_or_ps(_mm_and_ps(mask, a), _mm_andnot_ps(mask, b));
}

// floor of 4 small coordinates: integer part and fraction
static inline __m128i floor_epi32(__m128 v, __m128 &frac)
{
    __m128i i = _mm_cvttps_epi32(v);
    __m128 f = _mm_cvtepi32_ps(i);
    i = _mm_add_epi32(i, _mm_castps_si128(_mm_cmpgt_ps(f, v)));  // -1 where truncated up
    frac = _mm_sub_ps(v, _mm_cvtepi32_ps(i));
    return i;
}

// clamp 4 positions to [0,w-1]x[0,h-1], split into integer part and fraction
static inline void clampSplit_SSE2(__m128 x, __m128 y, int w, int h, int *ix, int *iy, __m128 &fx, __m128 &fy)
{
    x = _mm_min_ps(_mm_max_ps(x, _mm_setzero_ps()), _mm_set1_ps((float)(w - 1)));
    y = _mm_min_ps(_mm_max_ps(y, _mm_setzero_ps()), _mm_set1_ps((float)(h - 1)));
    __m128i xi = _mm_cvttps_epi32(x), yi = _mm_cvttps_epi32(y);    // non negative: truncation is floor
    fx = _mm_sub_ps(x, _mm_cvtepi32_ps(xi));
    fy = _mm_sub_ps(y, _mm_cvtepi32_ps(yi));
    _mm_storeu_si128((__m128i *)ix, xi);
    _mm_storeu_si128((__m128i *)iy, yi);
}

// samplePlane for 4 positions
static inline __m128 samplePlane_SSE2(const motinPlane &pl, __m128 x, __m128 y)
{
    int ix[4], iy[4];
    __m128 fx, fy;
    clampSplit_SSE2(x, y, pl.w, pl.h, ix, iy, fx, fy);
    float v00[4], v01[4], v10[4], v11[4];
    for (int k = 0; k < 4; k++)
    {
        const float *r = pl.row(iy[k]) + ix[k];
        v00[k] = r[0];
        v01[k] = r[1];
        v10[k] = r[pl.stride];
        v11[k] = r[pl.stride + 1];
    }
    return lerp_ps(lerp_ps(_mm_loadu_ps(v00), _mm_loadu_ps(v01), fx),
                   lerp_ps(_mm_loadu_ps(v10), _mm_loadu_ps(v11), fx), fy);
}
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

/////////////
// C kernels

// Bilinear warp of an 8x8 patch
static void patchEval_C(const float *i0, const float *i1, int stride,
                        const float *gx, const float *gy, int gstride,
                        float fx, float fy, float *sums)
{
    float w00 = (1.f - fx) * (1.f - fy), w01 = fx * (1.f - fy);
    float w10 = (1.f - fx) * fy, w11 = fx * fy;
    float sd = 0, sd2 = 0, sx = 0, sy = 0;
    for (int r = 0; r < MOTIN_PATCH; r++)
    {
        const float *a = i1 + r * stride;
        const float *b = a + stride;
        const float *t = i0 + r * stride;
        const float *gxr = gx + r * gstride;
        const float *gyr = gy + r * gstride;
        for (int c = 0; c < MOTIN_PATCH; c++)
        {
            float d = w00 * a[c] + w01 * a[c + 1] + w10 * b[c] + w11 * b[c + 1] - t[c];
            sd += d;
            sd2 += d * d;
            sx += gxr[c] * d;
            sy += gyr[c] * d;
        }
    }
    sums[0] = sd;
    sums[1] = sd2;
    sums[2] = sx;
    sums[3] = sy;
}

// Accumulate the contribution of one patch to one row of 8 pixels
static void densify_C(const float *i0, const float *i1, int stride,
                      float fx, float fy, float u, float v,
                      float *accU, float *accV, float *accW)
{
    float w00 = (1.f - fx) * (1.f - fy), w01 = fx * (1.f - fy);
    float w10 = (1.f - fx) * fy, w11 = fx * fy;
    const float *b = i1 + stride;
    for (int c = 0; c < MOTIN_PATCH; c++)
    {
        float d = w00 * i1[c] + w01 * i1[c + 1] + w10 * b[c] + w11 * b[c + 1] - i0[c];
        d = fabsf(d);
        float wt = 1.f / ((d > 1.f) ? d : 1.f);
        accU[c] += wt * u;
        accV[c] += wt * v;
        accW[c] += wt;
    }
}

///////////////
// SSE2 kernels
#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86

static inline float hsum_ps(__m128 v)
{
    __m128 t = _mm_add_ps(v, _mm_movehl_ps(v, v));
    t = _mm_add_ss(t, _mm_shuffle_ps(t, t, 1));
    return _mm_cvtss_f32(t);
}

static void patchEval_SSE2(const float *i0, const float *i1, int stride,
                           const float *gx, const float *gy, int gstride,
                           float fx, float fy, float *sums)
{
    const __m128 w00 = _mm_set1_ps((1.f - fx) * (1.f - fy));
    const __m128 w01 = _mm_set1_ps(fx * (1.f - fy));
    const __m128 w10 = _mm_set1_ps((1.f - fx) * fy);
    const __m128 w11 = _mm_set1_ps(fx * fy);
    __m128 sd = _mm_setzero_ps(), sd2 = _mm_setzero_ps();
    __m128 sx = _mm_setzero_ps(), sy = _mm_setzero_ps();
    for (int r = 0; r < MOTIN_PATCH; r++)
    {
        const float *a = i1 + r * stride;
        const float *b = a + stride;
        const float *t = i0 + r * stride;
        const float *gxr = gx + r * gstride;
        const float *gyr = gy + r * gstride;
        for (int c = 0; c < MOTIN_PATCH; c += 4)
        {
            __m128 v = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(w00, _mm_loadu_ps(a + c)), _mm_mul_ps(w01, _mm_loadu_ps(a + c + 1))),
                _mm_add_ps(_mm_mul_ps(w10, _mm_loadu_ps(b + c)), _mm_mul_ps(w11, _mm_loadu_ps(b + c + 1))));
            __m128 d = _mm_sub_ps(v, _mm_loadu_ps(t + c));
            sd = _mm_add_ps(sd, d);
            sd2 = _mm_add_ps(sd2, _mm_mul_ps(d, d));
            sx = _mm_add_ps(sx, _mm_mul_ps(_mm_loadu_ps(gxr + c), d));
            sy = _mm_add_ps(sy, _mm_mul_ps(_mm_loadu_ps(gyr + c), d));
        }
    }
    sums[0] = hsum_ps(sd);
    sums[1] = hsum_ps(sd2);
    sums[2] = hsum_ps(sx);
    sums[3] = hsum_ps(sy);
}

static void densify_SSE2(const float *i0, const float *i1, int stride,
                         float fx, float fy, float u, float v,
                         float *accU, float *accV, float *accW)
{
    const __m128 w00 = _mm_set1_ps((1.f - fx) * (1.f - fy));
    const __m128 w01 = _mm_set1_ps(fx * (1.f - fy));
    const __m128 w10 = _mm_set1_ps((1.f - fx) * fy);
    const __m128 w11 = _mm_set1_ps(fx * fy);
    const __m128 one = _mm_set1_ps(1.f);
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    const __m128 vu = _mm_set1_ps(u), vv = _mm_set1_ps(v);
    const float *b = i1 + stride;
    for (int c = 0; c < MOTIN_PATCH; c += 4)
    {
        __m128 s = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(w00, _mm_loadu_ps(i1 + c)), _mm_mul_ps(w01, _mm_loadu_ps(i1 + c + 1))),
            _mm_add_ps(_mm_mul_ps(w10, _mm_loadu_ps(b + c)), _mm_mul_ps(w11, _mm_loadu_ps(b + c + 1))));
        __m128 d = _mm_and_ps(_mm_sub_ps(s, _mm_loadu_ps(i0 + c)), absMask);
        __m128 wt = _mm_div_ps(one, _mm_max_ps(d, one));
        _mm_storeu_ps(accU + c, _mm_add_ps(_mm_loadu_ps(accU + c), _mm_mul_ps(wt, vu)));
        _mm_storeu_ps(accV + c, _mm_add_ps(_mm_loadu_ps(accV + c), _mm_mul_ps(wt, vv)));
        _mm_storeu_ps(accW + c, _mm_add_ps(_mm_loadu_ps(accW + c), wt));
    }
}

#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

//////////
// Pyramid

struct motinPyrArg
{
    int     level;
};

// finest level from the 8 bit luma of both frames (box average of 2^fs blocks)
static void jobPyramidBase(motinPriv *p, void *arg, int idx, int count)
{
    motinLevel &L = p->lv[p->fs];
    int f = 1 << p->fs;
    float norm = 1.f / (f * f);
    for (int d = 0; d < 2; d++)
    {
        const uint8_t *src = p->frame[d]->GetReadPtr(PLANAR_Y);
        int sstride = p->frame[d]->GetPitch(PLANAR_Y);
        for (int y = idx; y < L.h; y += count)
        {
            float *dst = L.img[d].row(y);
            if (f == 1)
            {
                const uint8_t *s = src + (size_t)y * sstride;
                for (int x = 0; x < L.w; x++)
                    dst[x] = s[x];
                continue;
            }
            for (int x = 0; x < L.w; x++)
            {
                int sum = 0;
                for (int j = 0; j < f; j++)
                {
                    const uint8_t *s = src + (size_t)(y * f + j) * sstride + x * f;
                    for (int i = 0; i < f; i++)
                        sum += s[i];
                }
                dst[x] = sum * norm;
            }
        }
    }
}

// 2x2 box downsample from level-1
static void jobPyramidDown(motinPriv *p, void *arg, int idx, int count)
{
    int k = ((motinPyrArg *)arg)->level;
    motinLevel &L = p->lv[k];
    motinLevel &S = p->lv[k - 1];
    for (int d = 0; d < 2; d++)
    {
        for (int y = idx; y < L.h; y += count)
        {
            const float *s0 = S.img[d].row(2 * y);
            const float *s1 = S.img[d].row(2 * y + 1);
            float *dst = L.img[d].row(y);
            for (int x = 0; x < L.w; x++)
                dst[x] = 0.25f * (s0[2 * x] + s0[2 * x + 1] + s1[2 * x] + s1[2 * x + 1]);
        }
    }
}

// Sobel gradients (/8), needs the extended (padded) image
static void jobGradients(motinPriv *p, void *arg, int idx, int count)
{
    int k = ((motinPyrArg *)arg)->level;
    motinLevel &L = p->lv[k];
    for (int d = 0; d < 2; d++)
    {
        for (int y = idx; y < L.h; y += count)
        {
            const float *a = L.img[d].row(y - 1);
            const float *b = L.img[d].row(y);
            const float *c = L.img[d].row(y + 1);
            float *gx = L.gx[d] + (size_t)y * L.w;
            float *gy = L.gy[d] + (size_t)y * L.w;
            for (int x = 0; x < L.w; x++)
            {
                gx[x] = 0.125f * ((a[x + 1] + 2.f * b[x + 1] + c[x + 1]) - (a[x - 1] + 2.f * b[x - 1] + c[x - 1]));
                gy[x] = 0.125f * ((c[x - 1] + 2.f * c[x] + c[x + 1]) - (a[x - 1] + 2.f * a[x] + a[x + 1]));
            }
        }
    }
}

///////////////////////
// Patch inverse search
struct motinLevelArg
{
    int     level;
    bool    coarsest;
};

// per patch template statistics and inverse Hessian; initial flow
static void jobPatchInit(motinPriv *p, void *arg, int idx, int count)
{
    motinLevelArg *la = (motinLevelArg *)arg;
    motinLevel &L = p->lv[la->level];
    const int n = MOTIN_PATCH * MOTIN_PATCH;
    for (int j = idx; j < L.ny; j += count)
    {
        for (int i = 0; i < L.nx; i++)
        {
            int pi = j * L.nx + i;
            int x0 = L.px[i], y0 = L.py[j];
            for (int d = 0; d < 2; d++)
            {
                float sgx = 0, sgy = 0, sxx = 0, sxy = 0, syy = 0;
                for (int r = 0; r < MOTIN_PATCH; r++)
                {
                    const float *gx = L.gx[d] + (size_t)(y0 + r) * L.w + x0;
                    const float *gy = L.gy[d] + (size_t)(y0 + r) * L.w + x0;
                    for (int c = 0; c < MOTIN_PATCH; c++)
                    {
                        sgx += gx[c];
                        sgy += gy[c];
                        sxx += gx[c] * gx[c];
                        sxy += gx[c] * gy[c];
                        syy += gy[c] * gy[c];
                    }
                }
                float mx = sgx / n, my = sgy / n;
                // zero mean gradients (mean normalized SSD -> brightness change robustness)
                float h00 = sxx - n * mx * mx + 1.f;
                float h01 = sxy - n * mx * my;
                float h11 = syy - n * my * my + 1.f;
                float det = h00 * h11 - h01 * h01;
                if (det < 1e-6f) det = 1e-6f;
                float *info = L.pinfo[d] + (size_t)pi * MOTIN_PINFO;
                info[0] = mx;
                info[1] = my;
                info[2] = h11 / det;
                info[3] = -h01 / det;
                info[4] = h00 / det;

                // initial flow from the coarser level dense flow
                float u = 0, v = 0;
                if (!la->coarsest)
                {
                    motinLevel &C = p->lv[la->level + 1];
                    float cx = (x0 + 0.5f * MOTIN_PATCH - 0.5f + 0.5f) * 0.5f - 0.5f;
                    float cy = (y0 + 0.5f * MOTIN_PATCH - 0.5f + 0.5f) * 0.5f - 0.5f;
                    u = 2.f * sampleMap(C.fu[d], C.w, C.h, cx, cy);
                    v = 2.f * sampleMap(C.fv[d], C.w, C.h, cx, cy);
                }
                L.pu[d][pi] = u;
                L.pv[d][pi] = v;
            }
        }
    }
}

struct motinPatchCtx
{
    const motinLevel    *L;
    int                 d;
    int                 x0, y0;
    const float         *t;         // template (reference image at patch)
    const float         *gx, *gy;
    const float         *info;
    float               umin, umax, vmin, vmax;
    motinPatchEvalFn    eval;
};

static inline void patchSetup(motinPatchCtx &c, const motinLevel &L, int d, int i, int j, motinPatchEvalFn eval)
{
    c.L = &L;
    c.d = d;
    c.x0 = L.px[i];
    c.y0 = L.py[j];
    c.t = L.img[d].row(c.y0) + c.x0;
    c.gx = L.gx[d] + (size_t)c.y0 * L.w + c.x0;
    c.gy = L.gy[d] + (size_t)c.y0 * L.w + c.x0;
    c.info = L.pinfo[d] + (size_t)(j * L.nx + i) * MOTIN_PINFO;
    // keep the warped patch (+1 for bilinear) inside the padded image
    c.umin = (float)(1 - MOTIN_PAD - c.x0);
    c.umax = (float)(L.w + MOTIN_PAD - MOTIN_PATCH - 1 - c.x0);
    c.vmin = (float)(1 - MOTIN_PAD - c.y0);
    c.vmax = (float)(L.h + MOTIN_PAD - MOTIN_PATCH - 1 - c.y0);
    c.eval = eval;
}

static inline void patchCompute(const motinPatchCtx &c, float u, float v, float *sums)
{
    float X = c.x0 + u, Y = c.y0 + v;
    int ix = (int)floorf(X), iy = (int)floorf(Y);
    const motinPlane &I1 = c.L->img[1 - c.d];
    c.eval(c.t, I1.row(iy) + ix, I1.stride, c.gx, c.gy, c.L->w, X - ix, Y - iy, sums);
}

// cost at (u,v), which are clamped in place; the patch sums are returned too
static inline float patchCost(const motinPatchCtx &c, float &u, float &v, float *s)
{
    u = clampf(u, c.umin, c.umax);
    v = clampf(v, c.vmin, c.vmax);
    patchCompute(c, u, v, s);
    return s[1] - s[0] * s[0] * (1.f / (MOTIN_PATCH * MOTIN_PATCH));
}

// Inverse compositional gradient descent, keeps the best visited position.
// u/v must be clamped already (patchCost), sums0 are the patch sums there.
static float patchDescent(const motinPatchCtx &c, float &u, float &v, const float *sums0, int iters)
{
    const float invN = 1.f / (MOTIN_PATCH * MOTIN_PATCH);
    const float *info = c.info;
    float best = FLT_MAX, bu = u, bv = v;
    const float u0 = u, v0 = v;
    for (int it = 0; it <= iters; it++)
    {
        float sc[4];
        const float *s = sums0;     // first iteration: the sums are known
        if (it)
        {
            patchCompute(c, u, v, sc);
            s = sc;
        }
        float ssd = s[1] - s[0] * s[0] * invN;
        if (ssd < best)
        {
            best = ssd;
            bu = u;
            bv = v;
        }
        if (it == iters)
            break;
        float bx = s[2] - info[0] * s[0];
        float by = s[3] - info[1] * s[0];
        float du = info[2] * bx + info[3] * by;
        float dv = info[3] * bx + info[4] * by;
        // trust region: ill conditioned (flat) patches must not jump away
        float st = du * du + dv * dv;
        if (st > MOTIN_MAX_STEP * MOTIN_MAX_STEP)
        {
            st = MOTIN_MAX_STEP / sqrtf(st);
            du *= st;
            dv *= st;
        }
        u = clampf(u - du, c.umin, c.umax);
        v = clampf(v - dv, c.vmin, c.vmax);
        if (du * du + dv * dv < MOTIN_CONVERGED)
            iters = it + 1;     // converged: evaluate the new position, then stop
    }
    // moved further than a patch size: not trustworthy, keep the start position
    if ((bu - u0) * (bu - u0) + (bv - v0) * (bv - v0) > (float)(MOTIN_PATCH * MOTIN_PATCH))
    {
        u = u0;
        v = v0;
        return FLT_MAX;
    }
    u = bu;
    v = bv;
    return best;
}

// Stripes of patch rows, forward pass (propagation from left/top), then
// backward pass (propagation from right/bottom). The stripe layout is fixed,
// so the result does not depend on the number of threads.
static void patchSearchStripe(motinPriv *p, motinLevel &L, int j0, int j1);

static void jobPatchSearch(motinPriv *p, void *arg, int idx, int count)
{
    motinLevelArg *la = (motinLevelArg *)arg;
    motinLevel &L = p->lv[la->level];
    int nstripes = (L.ny + MOTIN_STRIPE_ROWS - 1) / MOTIN_STRIPE_ROWS;
    for (int s = idx; s < nstripes; s += count)
    {
        int j0 = s * MOTIN_STRIPE_ROWS;
        int j1 = j0 + MOTIN_STRIPE_ROWS;
        if (j1 > L.ny) j1 = L.ny;
        patchSearchStripe(p, L, j0, j1);
    }
}

static void patchSearchStripe(motinPriv *p, motinLevel &L, int j0, int j1)
{
    motinPatchCtx c;
    for (int d = 0; d < 2; d++)
    {
        float *pu = L.pu[d], *pv = L.pv[d];
        for (int pass = 0; pass < 2; pass++)
        {
            for (int jj = j0; jj < j1; jj++)
            {
                int j = pass ? (j1 - 1 - (jj - j0)) : jj;
                for (int ii = 0; ii < L.nx; ii++)
                {
                    int i = pass ? (L.nx - 1 - ii) : ii;
                    int pi = j * L.nx + i;
                    patchSetup(c, L, d, i, j, p->patchEval);
                    float u = pu[pi], v = pv[pi];
                    float sums[4], cs[4];
                    float cost = patchCost(c, u, v, sums);
                    // spatial propagation
                    int ni = pass ? i + 1 : i - 1;
                    int nj = pass ? j + 1 : j - 1;
                    if (ni >= 0 && ni < L.nx)
                    {
                        float cu = pu[j * L.nx + ni], cv = pv[j * L.nx + ni];
                        float cc = patchCost(c, cu, cv, cs);
                        if (cc < cost)
                        {
                            cost = cc;
                            u = cu;
                            v = cv;
                            memcpy(sums, cs, sizeof(sums));
                        }
                    }
                    if (nj >= j0 && nj < j1)
                    {
                        float cu = pu[nj * L.nx + i], cv = pv[nj * L.nx + i];
                        float cc = patchCost(c, cu, cv, cs);
                        if (cc < cost)
                        {
                            cost = cc;
                            u = cu;
                            v = cv;
                            memcpy(sums, cs, sizeof(sums));
                        }
                    }
                    patchDescent(c, u, v, sums, MOTIN_ITERS);
                    pu[pi] = u;
                    pv[pi] = v;
                }
            }
        }
    }
}

// sparse patch flow -> dense flow, photometric error weighted averaging
static void jobDensify(motinPriv *p, void *arg, int idx, int count)
{
    motinLevelArg *la = (motinLevelArg *)arg;
    motinLevel &L = p->lv[la->level];
    float *accU = p->acc + (size_t)idx * 3 * p->ww;
    float *accV = accU + p->ww;
    float *accW = accV + p->ww;
    const int P = MOTIN_PATCH;
    for (int d = 0; d < 2; d++)
    {
        const motinPlane &I0 = L.img[d];
        const motinPlane &I1 = L.img[1 - d];
        for (int y = idx; y < L.h; y += count)
        {
            memset(accU, 0, sizeof(float) * L.w);
            memset(accV, 0, sizeof(float) * L.w);
            memset(accW, 0, sizeof(float) * L.w);
            int jlo = (y - P + 1) / MOTIN_PSTRIDE - 1;
            if (jlo < 0) jlo = 0;
            for (int j = jlo; j < L.ny; j++)
            {
                int py = L.py[j];
                if (py > y) break;
                if (py + P <= y) continue;
                const float *t = I0.row(y);
                for (int i = 0; i < L.nx; i++)
                {
                    int pi = j * L.nx + i;
                    float u = L.pu[d][pi], v = L.pv[d][pi];
                    int px = L.px[i];
                    float X = px + u, Y = y + v;
                    int ix = (int)floorf(X), iy = (int)floorf(Y);
                    p->densify(t + px, I1.row(iy) + ix, I1.stride, X - ix, Y - iy, u, v,
                               accU + px, accV + px, accW + px);
                }
            }
            float *fu = L.fu[d] + (size_t)y * L.w;
            float *fv = L.fv[d] + (size_t)y * L.w;
            for (int x = 0; x < L.w; x++)
            {
                float iw = (accW[x] > 0.f) ? 1.f / accW[x] : 0.f;
                fu[x] = accU[x] * iw;
                fv[x] = accV[x] * iw;
            }
        }
    }
}

////////////
// Occlusion
static inline void mapsPixel(motinPriv *p, const motinLevel &L, int d, int x, int y)
{
    const float *fu = L.fu[d], *fv = L.fv[d];
    const float *bu = L.fu[1 - d], *bv = L.fv[1 - d];
    size_t o = (size_t)y * L.w + x;
    float u = fu[o], v = fv[o];
    float tx = x + u, ty = y + v;
    float ub = sampleMap(bu, L.w, L.h, tx, ty);
    float vb = sampleMap(bv, L.w, L.h, tx, ty);
    float ex = u + ub, ey = v + vb;
    float e = ex * ex + ey * ey;
    float th = 0.01f * (u * u + v * v + ub * ub + vb * vb) + 0.5f;
    float oc = e / th - 1.f;
    // pointing outside of the frame: no counterpart
    if (tx < -0.5f || ty < -0.5f || tx > L.w - 0.5f || ty > L.h - 0.5f)
        oc = 1.f;
    p->occ[d][o] = clampf(oc, 0.f, 1.f);
    p->err[d][o] = fabsf(L.img[d].row(y)[x] - samplePlane(L.img[1 - d], tx, ty));
}

#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
// mapsPixel for x..x+3, same arithmetic
static inline void mapsQuad_SSE2(motinPriv *p, const motinLevel &L, int d, int x, int y)
{
    const int w = L.w, h = L.h;
    const float *bu = L.fu[1 - d], *bv = L.fv[1 - d];
    const motinPlane &I1 = L.img[1 - d];
    const __m128 one = _mm_set1_ps(1.f), zero = _mm_setzero_ps();
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    size_t o = (size_t)y * w + x;
    __m128 u = _mm_loadu_ps(L.fu[d] + o), v = _mm_loadu_ps(L.fv[d] + o);
    __m128 tx = _mm_add_ps(_mm_add_ps(_mm_set1_ps((float)x), _mm_setr_ps(0.f, 1.f, 2.f, 3.f)), u);
    __m128 ty = _mm_add_ps(_mm_set1_ps((float)y), v);
    // the backward flow maps and the other image share the sample position
    int ix[4], iy[4];
    __m128 fx, fy;
    clampSplit_SSE2(tx, ty, w, h, ix, iy, fx, fy);
    float u00[4], u01[4], u10[4], u11[4], v00[4], v01[4], v10[4], v11[4];
    float i00[4], i01[4], i10[4], i11[4];
    for (int k = 0; k < 4; k++)
    {
        int dx = (ix[k] < w - 1) ? 1 : 0;
        int dy = (iy[k] < h - 1) ? w : 0;
        size_t m = (size_t)iy[k] * w + ix[k];
        u00[k] = bu[m]; u01[k] = bu[m + dx]; u10[k] = bu[m + dy]; u11[k] = bu[m + dy + dx];
        v00[k] = bv[m]; v01[k] = bv[m + dx]; v10[k] = bv[m + dy]; v11[k] = bv[m + dy + dx];
        const float *r = I1.row(iy[k]) + ix[k];
        i00[k] = r[0]; i01[k] = r[1]; i10[k] = r[I1.stride]; i11[k] = r[I1.stride + 1];
    }
    __m128 ub = lerp_ps(lerp_ps(_mm_loadu_ps(u00), _mm_loadu_ps(u01), fx),
                        lerp_ps(_mm_loadu_ps(u10), _mm_loadu_ps(u11), fx), fy);
    __m128 vb = lerp_ps(lerp_ps(_mm_loadu_ps(v00), _mm_loadu_ps(v01), fx),
                        lerp_ps(_mm_loadu_ps(v10), _mm_loadu_ps(v11), fx), fy);
    __m128 sp = lerp_ps(lerp_ps(_mm_loadu_ps(i00), _mm_loadu_ps(i01), fx),
                        lerp_ps(_mm_loadu_ps(i10), _mm_loadu_ps(i11), fx), fy);
    __m128 ex = _mm_add_ps(u, ub), ey = _mm_add_ps(v, vb);
    __m128 e = _mm_add_ps(_mm_mul_ps(ex, ex), _mm_mul_ps(ey, ey));
    __m128 q = _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(u, u), _mm_mul_ps(v, v)), _mm_mul_ps(ub, ub)), _mm_mul_ps(vb, vb));
    __m128 th = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(0.01f), q), _mm_set1_ps(0.5f));
    __m128 oc = _mm_sub_ps(_mm_div_ps(e, th), one);
    const __m128 mhalf = _mm_set1_ps(-0.5f);
    __m128 out = _mm_or_ps(_mm_or_ps(_mm_cmplt_ps(tx, mhalf), _mm_cmplt_ps(ty, mhalf)),
                           _mm_or_ps(_mm_cmpgt_ps(tx, _mm_set1_ps(w - 0.5f)), _mm_cmpgt_ps(ty, _mm_set1_ps(h - 0.5f))));
    oc = select_ps(out, one, oc);
    _mm_storeu_ps(p->occ[d] + o, _mm_min_ps(_mm_max_ps(oc, zero), one));
    _mm_storeu_ps(p->err[d] + o, _mm_and_ps(_mm_sub_ps(_mm_loadu_ps(L.img[d].row(y) + x), sp), absMask));
}
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

static void jobMaps(motinPriv *p, void *arg, int idx, int count)
{
    motinLevel &L = p->lv[p->fs];
    for (int d = 0; d < 2; d++)
    {
        for (int y = idx; y < L.h; y += count)
        {
            int x = 0;
#ifdef ADM_CPU_HAS_SIMD
 #ifdef ADM_CPU_X86
            if (p->simd)
            {
                for (; x + 4 <= L.w; x += 4)
                    mapsQuad_SSE2(p, L, d, x, y);
            }
 #endif
#endif
            for (; x < L.w; x++)
                mapsPixel(p, L, d, x, y);
        }
    }
}

////////////
// Splatting
struct motinTimeArg
{
    float   t;
};

// Splatting runs on all threads: each target pixel keeps the minimum of (priority << 32 | source pixel index), updated atomically.
#define MOTIN_SPLAT_EMPTY   (~(uint64_t)0)

// float <-> unsigned key with the same ordering (negative values too: the box
// blurred occlusion map can be slightly negative). Callers turn -0 into +0.
static inline uint32_t floatKey(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return (u & 0x80000000u) ? ~u : (u | 0x80000000u);
}

static inline float keyFloat(uint32_t k)
{
    uint32_t u = (k & 0x80000000u) ? (k & 0x7fffffffu) : ~k;
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static inline void atomicMin64(std::atomic<uint64_t> &a, uint64_t v)
{
    uint64_t cur = a.load(std::memory_order_relaxed);
    while (v < cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed))
        ;
}

static void jobSplatClear(motinPriv *p, void *arg, int idx, int count)
{
    int n = p->ww * p->wh;
    int i0 = (int)(((int64_t)n * idx) / count);
    int i1 = (int)(((int64_t)n * (idx + 1)) / count);
    for (int d = 0; d < 2; d++)
        for (int i = i0; i < i1; i++)
            p->splat[d][i].store(MOTIN_SPLAT_EMPTY, std::memory_order_relaxed);
}

static void jobSplat(motinPriv *p, void *arg, int idx, int count)
{
    float t = ((motinTimeArg *)arg)->t;
    motinLevel &L = p->lv[p->fs];
    const int w = L.w, h = L.h;
    for (int d = 0; d < 2; d++)
    {
        std::atomic<uint64_t> *sp = p->splat[d];
        // A pixel moves by t*f, B pixel by (1-t)*f (f = B->A); motion stored as A->B
        float tt = d ? (1.f - t) : t;
        for (int y = idx; y < h; y += count)
        {
            for (int x = 0; x < w; x++)
            {
                size_t o = (size_t)y * w + x;
                float u = L.fu[d][o], v = L.fv[d][o];
                float X = x + tt * u, Y = y + tt * v;
                if (X <= -1.f || Y <= -1.f || X >= w || Y >= h)
                    continue;
                float z = p->err[d][o] + MOTIN_OCC_PENALTY * p->occ[d][o];
                if (!(z < FLT_MAX))
                    continue;
                // +0.f turns -0 into +0 (they compare equal as floats)
                uint64_t key = ((uint64_t)floatKey(z + 0.f) << 32) | (uint32_t)o;
                int x0 = (int)floorf(X), y0 = (int)floorf(Y);
                for (int yy = y0; yy <= y0 + 1; yy++)
                {
                    if (yy < 0 || yy >= h) continue;
                    for (int xx = x0; xx <= x0 + 1; xx++)
                    {
                        if (xx < 0 || xx >= w) continue;
                        atomicMin64(sp[(size_t)yy * w + xx], key);
                    }
                }
            }
        }
    }
}

static void jobSplatMerge(motinPriv *p, void *arg, int idx, int count)
{
    const motinLevel &L = p->lv[p->fs];
    int n = p->ww * p->wh;
    int i0 = (int)(((int64_t)n * idx) / count);
    int i1 = (int)(((int64_t)n * (idx + 1)) / count);
    for (int i = i0; i < i1; i++)
    {
        uint64_t k0 = p->splat[0][i].load(std::memory_order_relaxed);
        uint64_t k1 = p->splat[1][i].load(std::memory_order_relaxed);
        float z0 = (k0 == MOTIN_SPLAT_EMPTY) ? FLT_MAX : keyFloat((uint32_t)(k0 >> 32));
        float z1 = (k1 == MOTIN_SPLAT_EMPTY) ? FLT_MAX : keyFloat((uint32_t)(k1 >> 32));
        int s = (z1 < z0) ? 1 : 0;
        uint64_t k = s ? k1 : k0;
        if (k == MOTIN_SPLAT_EMPTY)
        {
            p->mx[i] = 0.f;     // hole, filled later
            p->my[i] = 0.f;
            p->tmpA[i] = 0.f;   // valid flag
            continue;
        }
        uint32_t src = (uint32_t)k;
        float sgn = s ? -1.f : 1.f;
        p->mx[i] = sgn * L.fu[s][src];
        p->my[i] = sgn * L.fv[s][src];
        p->tmpA[i] = 1.f;
    }
}

// fill the pixels nothing was splatted to, from the outside in
static void fillHoles(motinPriv *p)
{
    const int w = p->ww, h = p->wh;
    float *valid = p->tmpA;
    int nh = 0;
    for (int i = 0; i < w * h; i++)
        if (valid[i] == 0.f)
            p->holes[nh++] = i;
    for (int pass = 0; nh && pass < 64; pass++)
    {
        int nh2 = 0, nfilled = 0;
        // compute fills without committing (order independent)
        for (int k = 0; k < nh; k++)
        {
            int i = p->holes[k];
            int x = i % w, y = i / w;
            float su = 0, sv = 0, sw = 0;
            for (int yy = y - 1; yy <= y + 1; yy++)
            {
                if (yy < 0 || yy >= h) continue;
                for (int xx = x - 1; xx <= x + 1; xx++)
                {
                    if (xx < 0 || xx >= w) continue;
                    int q = yy * w + xx;
                    if (valid[q] == 1.f)
                    {
                        su += p->mx[q];
                        sv += p->my[q];
                        sw += 1.f;
                    }
                }
            }
            if (sw > 0.f)
            {
                p->tmpB[i] = su / sw;
                p->tmpC[i] = sv / sw;
                p->holes[nfilled++] = i;     // reuse the front of the list for filled ones
            }
            else
                p->holes2[nh2++] = i;
        }
        for (int k = 0; k < nfilled; k++)
        {
            int i = p->holes[k];
            p->mx[i] = p->tmpB[i];
            p->my[i] = p->tmpC[i];
            valid[i] = 1.f;
        }
        if (!nfilled)
            break;
        memcpy(p->holes, p->holes2, sizeof(int) * nh2);
        nh = nh2;
    }
    for (int k = 0; k < nh; k++)
    {
        p->mx[p->holes[k]] = 0.f;
        p->my[p->holes[k]] = 0.f;
    }
}

//////////////////////
// Generic map filters

#define MOTIN_BOX_BAND  64  // rows per band of the vertical box filter pass

struct motinBoxArg
{
    const float *src;
    float       *dst;
    int         radius;
    int         pass;
};

// separable, normalized box filter: pass 0 src -> boxTmp (rows), pass 1 boxTmp -> dst (columns)
static void jobBox(motinPriv *p, void *arg, int idx, int count)
{
    motinBoxArg *ba = (motinBoxArg *)arg;
    const int w = p->ww, h = p->wh, R = ba->radius;
    const float norm = 1.f / (2 * R + 1);
    if (ba->pass == 0)
    {
        for (int y = idx; y < h; y += count)
        {
            const float *r = ba->src + (size_t)y * w;
            float *o = p->boxTmp + (size_t)y * w;
            float s = 0;
            for (int x = -R; x <= R; x++)
                s += r[x < 0 ? 0 : (x >= w ? w - 1 : x)];
            for (int x = 0; x < w; x++)
            {
                o[x] = s * norm;
                int xa = x + R + 1, xr = x - R;
                s += r[xa >= w ? w - 1 : xa] - r[xr < 0 ? 0 : xr];
            }
        }
    }
    else
    {
        // vertical: row bands, sliding column sums (cache friendly).
        const float *src = p->boxTmp;
        float *cs = p->acc + (size_t)idx * 3 * p->ww;
        const int nb = (h + MOTIN_BOX_BAND - 1) / MOTIN_BOX_BAND;
        for (int band = idx; band < nb; band += count)
        {
            int y0 = band * MOTIN_BOX_BAND;
            int y1 = (y0 + MOTIN_BOX_BAND < h) ? y0 + MOTIN_BOX_BAND : h;
            memset(cs, 0, sizeof(float) * w);
            for (int y = y0 - R; y <= y0 + R; y++)
            {
                const float *r = src + (size_t)(y < 0 ? 0 : (y >= h ? h - 1 : y)) * w;
                for (int x = 0; x < w; x++)
                    cs[x] += r[x];
            }
            for (int y = y0; y < y1; y++)
            {
                float *o = ba->dst + (size_t)y * w;
                int ya = y + R + 1, yr = y - R;
                const float *ra = src + (size_t)(ya >= h ? h - 1 : ya) * w;
                const float *rr = src + (size_t)(yr < 0 ? 0 : yr) * w;
                int x = 0;
#ifdef ADM_CPU_HAS_SIMD
 #ifdef ADM_CPU_X86
                if (p->simd)
                {
                    const __m128 vn = _mm_set1_ps(norm);
                    for (; x + 4 <= w; x += 4)
                    {
                        __m128 c = _mm_loadu_ps(cs + x);
                        _mm_storeu_ps(o + x, _mm_mul_ps(c, vn));
                        _mm_storeu_ps(cs + x, _mm_add_ps(c, _mm_sub_ps(_mm_loadu_ps(ra + x), _mm_loadu_ps(rr + x))));
                    }
                }
 #endif
#endif
                for (; x < w; x++)
                {
                    o[x] = cs[x] * norm;
                    cs[x] += ra[x] - rr[x];
                }
            }
        }
    }
}

static void boxBlur(motinPriv *p, const float *src, float *dst, int radius)
{
    motinBoxArg ba;
    ba.src = src;
    ba.dst = dst;
    ba.radius = radius;
    ba.pass = 0;
    motinParallel(p, jobBox, &ba);
    ba.pass = 1;
    motinParallel(p, jobBox, &ba);
}

#define MOTIN_SORT2(a, b) { if (a > b) { float tmp_ = a; a = b; b = tmp_; } }
static inline float median9(float *v)
{
    MOTIN_SORT2(v[1], v[2]); MOTIN_SORT2(v[4], v[5]); MOTIN_SORT2(v[7], v[8]);
    MOTIN_SORT2(v[0], v[1]); MOTIN_SORT2(v[3], v[4]); MOTIN_SORT2(v[6], v[7]);
    MOTIN_SORT2(v[1], v[2]); MOTIN_SORT2(v[4], v[5]); MOTIN_SORT2(v[7], v[8]);
    MOTIN_SORT2(v[0], v[3]); MOTIN_SORT2(v[5], v[8]); MOTIN_SORT2(v[4], v[7]);
    MOTIN_SORT2(v[3], v[6]); MOTIN_SORT2(v[1], v[4]); MOTIN_SORT2(v[2], v[5]);
    MOTIN_SORT2(v[4], v[7]); MOTIN_SORT2(v[4], v[2]); MOTIN_SORT2(v[6], v[4]);
    MOTIN_SORT2(v[4], v[2]);
    return v[4];
}

#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
#define MOTIN_SORT2_PS(a, b) { __m128 tmp_ = _mm_min_ps(a, b); b = _mm_max_ps(a, b); a = tmp_; }
static inline __m128 median9_ps(__m128 *v)
{
    MOTIN_SORT2_PS(v[1], v[2]); MOTIN_SORT2_PS(v[4], v[5]); MOTIN_SORT2_PS(v[7], v[8]);
    MOTIN_SORT2_PS(v[0], v[1]); MOTIN_SORT2_PS(v[3], v[4]); MOTIN_SORT2_PS(v[6], v[7]);
    MOTIN_SORT2_PS(v[1], v[2]); MOTIN_SORT2_PS(v[4], v[5]); MOTIN_SORT2_PS(v[7], v[8]);
    MOTIN_SORT2_PS(v[0], v[3]); MOTIN_SORT2_PS(v[5], v[8]); MOTIN_SORT2_PS(v[4], v[7]);
    MOTIN_SORT2_PS(v[3], v[6]); MOTIN_SORT2_PS(v[1], v[4]); MOTIN_SORT2_PS(v[2], v[5]);
    MOTIN_SORT2_PS(v[4], v[7]); MOTIN_SORT2_PS(v[4], v[2]); MOTIN_SORT2_PS(v[6], v[4]);
    MOTIN_SORT2_PS(v[4], v[2]);
    return v[4];
}
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

static inline float median3x3At(const float *m, int w, int h, int x, int y)
{
    int ys[3] = { y > 0 ? y - 1 : 0, y, y < h - 1 ? y + 1 : h - 1 };
    int xs[3] = { x > 0 ? x - 1 : 0, x, x < w - 1 ? x + 1 : w - 1 };
    float v[9];
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < 3; i++)
            v[j * 3 + i] = m[(size_t)ys[j] * w + xs[i]];
    return median9(v);
}

// 3x3 median of the motion field components: mx,my -> tmpB,tmpC
static void jobMedian(motinPriv *p, void *arg, int idx, int count)
{
    const int w = p->ww, h = p->wh;
    for (int c = 0; c < 2; c++)
    {
        const float *src = c ? p->my : p->mx;
        float *dst = c ? p->tmpC : p->tmpB;
        for (int y = idx; y < h; y += count)
        {
            float *o = dst + (size_t)y * w;
            int x = 0;
#ifdef ADM_CPU_HAS_SIMD
 #ifdef ADM_CPU_X86
            if (p->simd && y > 0 && y < h - 1)
            {
                o[0] = median3x3At(src, w, h, 0, y);
                const float *r0 = src + (size_t)(y - 1) * w;
                const float *r1 = r0 + w;
                const float *r2 = r1 + w;
                for (x = 1; x + 5 <= w; x += 4)
                {
                    __m128 v[9];
                    v[0] = _mm_loadu_ps(r0 + x - 1); v[1] = _mm_loadu_ps(r0 + x); v[2] = _mm_loadu_ps(r0 + x + 1);
                    v[3] = _mm_loadu_ps(r1 + x - 1); v[4] = _mm_loadu_ps(r1 + x); v[5] = _mm_loadu_ps(r1 + x + 1);
                    v[6] = _mm_loadu_ps(r2 + x - 1); v[7] = _mm_loadu_ps(r2 + x); v[8] = _mm_loadu_ps(r2 + x + 1);
                    _mm_storeu_ps(o + x, median9_ps(v));
                }
            }
 #endif
#endif
            for (; x < w; x++)
                o[x] = median3x3At(src, w, h, x, y);
        }
    }
}

/////////////////////////////
// Vector selection at time t

// floor of a (clamped, small) coordinate
static inline int floorToInt(float v)
{
    int i = (int)v;
    return i - (v < (float)i);
}

// Coordinates of the 5 tap cross are clamped into the replicated border of the padded plane
#define MOTIN_CROSS_BORDER  (MOTIN_PAD / 2)

// bilinear samples of a padded plane at (x,y) and its 4 neighbours
static inline void sampleCross(const motinPlane &pl, float x, float y, float *tap)
{
    x = clampf(x, (float)-MOTIN_CROSS_BORDER, (float)(pl.w - 1 + MOTIN_CROSS_BORDER));
    y = clampf(y, (float)-MOTIN_CROSS_BORDER, (float)(pl.h - 1 + MOTIN_CROSS_BORDER));
    int ix = floorToInt(x), iy = floorToInt(y);
    float fx = x - (float)ix, fy = y - (float)iy;
    const float *r0 = pl.row(iy) + ix;
    const float *ru = r0 - pl.stride;
    const float *r1 = r0 + pl.stride;
    const float *rd = r1 + pl.stride;
    float u0 = ru[0] + (ru[1] - ru[0]) * fx;
    float hl = r0[-1] + (r0[0] - r0[-1]) * fx;
    float hc = r0[0] + (r0[1] - r0[0]) * fx;
    float hr = r0[1] + (r0[2] - r0[1]) * fx;
    float gl = r1[-1] + (r1[0] - r1[-1]) * fx;
    float gc = r1[0] + (r1[1] - r1[0]) * fx;
    float gr = r1[1] + (r1[2] - r1[1]) * fx;
    float d0 = rd[0] + (rd[1] - rd[0]) * fx;
    tap[0] = hc + (gc - hc) * fy;
    tap[1] = hl + (gl - hl) * fy;
    tap[2] = hr + (gr - hr) * fy;
    tap[3] = u0 + (hc - u0) * fy;
    tap[4] = gc + (d0 - gc) * fy;
}

// sum of absolute differences of the 5 tap crosses of A at p - t*m and B at p + (1-t)*m
static inline float bilateralCost(const motinLevel &L, float x, float y, float t, float m, float n)
{
    float ta[5], tb[5];
    sampleCross(L.img[0], x - t * m, y - t * n, ta);
    sampleCross(L.img[1], x + (1.f - t) * m, y + (1.f - t) * n, tb);
    float c = fabsf(ta[0] - tb[0]);
    c += fabsf(ta[1] - tb[1]);
    c += fabsf(ta[2] - tb[2]);
    c += fabsf(ta[3] - tb[3]);
    c += fabsf(ta[4] - tb[4]);
    return c;
}

static const int selCx[8] = { -1, 1, 0, 0, -1, 1, -1, 1 };
static const int selCy[8] = { 0, 0, -1, 1, -1, -1, 1, 1 };

static void selectPixel(motinPriv *p, const motinLevel &L, float t, int x, int y)
{
    const int w = L.w, h = L.h, D = MOTIN_SELECT_DIST;
    size_t o = (size_t)y * w + x;
    float bm = p->mx[o], bn = p->my[o];
    float best = bilateralCost(L, x, y, t, bm, bn) * MOTIN_SELECT_BIAS;
    float cm[11], cn[11];
    int nc = 0;
    for (int k = 0; k < 8; k++)
    {
        int xx = x + selCx[k] * D, yy = y + selCy[k] * D;
        if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
        size_t q = (size_t)yy * w + xx;
        cm[nc] = p->mx[q];
        cn[nc++] = p->my[q];
    }
    // neighbourhood median (component wise) as smoothness reference
    float rm = bm, rn = bn;
    if (nc == 8)
    {
        float t1v[9], t2v[9];
        for (int k = 0; k < 8; k++) { t1v[k] = cm[k]; t2v[k] = cn[k]; }
        t1v[8] = bm; t2v[8] = bn;
        rm = median9(t1v);
        rn = median9(t2v);
    }
    best += MOTIN_SELECT_SMOOTH * (fabsf(bm - rm) + fabsf(bn - rn));
    cm[nc] = 0; cn[nc++] = 0;
    cm[nc] = L.fu[0][o]; cn[nc++] = L.fv[0][o];
    cm[nc] = -L.fu[1][o]; cn[nc++] = -L.fv[1][o];
    float om = bm, on = bn;
    for (int k = 0; k < nc; k++)
    {
        float dm = cm[k] - om, dn = cn[k] - on;
        if (dm * dm + dn * dn < 0.25f) continue;   // same vector
        float c = bilateralCost(L, x, y, t, cm[k], cn[k]);
        c += MOTIN_SELECT_SMOOTH * (fabsf(cm[k] - rm) + fabsf(cn[k] - rn));
        if (c < best)
        {
            best = c;
            bm = cm[k];
            bn = cn[k];
        }
    }
    p->tmpB[o] = bm;
    p->tmpC[o] = bn;
}

#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
static inline void sampleCross_SSE2(const motinPlane &pl, __m128 x, __m128 y, __m128 *tap)
{
    x = _mm_min_ps(_mm_max_ps(x, _mm_set1_ps((float)-MOTIN_CROSS_BORDER)), _mm_set1_ps((float)(pl.w - 1 + MOTIN_CROSS_BORDER)));
    y = _mm_min_ps(_mm_max_ps(y, _mm_set1_ps((float)-MOTIN_CROSS_BORDER)), _mm_set1_ps((float)(pl.h - 1 + MOTIN_CROSS_BORDER)));
    __m128 fx, fy;
    int ix[4], iy[4];
    _mm_storeu_si128((__m128i *)ix, floor_epi32(x, fx));
    _mm_storeu_si128((__m128i *)iy, floor_epi32(y, fy));
    const int s = pl.stride;
    __m128 r0[4], r1[4], ud[4];
    for (int k = 0; k < 4; k++)
    {
        const float *c = pl.row(iy[k]) + ix[k];
        r0[k] = _mm_loadu_ps(c - 1);                     // row  0: columns -1..2
        r1[k] = _mm_loadu_ps(c + s - 1);                 // row +1: columns -1..2
        ud[k] = _mm_loadh_pi(_mm_loadl_pi(_mm_setzero_ps(), (const __m64 *)(c - s)),
                             (const __m64 *)(c + 2 * s));   // row -1 and row +2: columns 0..1
    }
    _MM_TRANSPOSE4_PS(r0[0], r0[1], r0[2], r0[3]);
    _MM_TRANSPOSE4_PS(r1[0], r1[1], r1[2], r1[3]);
    _MM_TRANSPOSE4_PS(ud[0], ud[1], ud[2], ud[3]);
    __m128 u0 = lerp_ps(ud[0], ud[1], fx);
    __m128 hl = lerp_ps(r0[0], r0[1], fx);
    __m128 hc = lerp_ps(r0[1], r0[2], fx);
    __m128 hr = lerp_ps(r0[2], r0[3], fx);
    __m128 gl = lerp_ps(r1[0], r1[1], fx);
    __m128 gc = lerp_ps(r1[1], r1[2], fx);
    __m128 gr = lerp_ps(r1[2], r1[3], fx);
    __m128 d0 = lerp_ps(ud[2], ud[3], fx);
    tap[0] = lerp_ps(hc, gc, fy);
    tap[1] = lerp_ps(hl, gl, fy);
    tap[2] = lerp_ps(hr, gr, fy);
    tap[3] = lerp_ps(u0, hc, fy);
    tap[4] = lerp_ps(gc, d0, fy);
}

static inline __m128 bilateralCost_SSE2(const motinLevel &L, __m128 x, __m128 y, __m128 t, __m128 t1, __m128 m, __m128 n)
{
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    __m128 ta[5], tb[5];
    sampleCross_SSE2(L.img[0], _mm_sub_ps(x, _mm_mul_ps(t, m)), _mm_sub_ps(y, _mm_mul_ps(t, n)), ta);
    sampleCross_SSE2(L.img[1], _mm_add_ps(x, _mm_mul_ps(t1, m)), _mm_add_ps(y, _mm_mul_ps(t1, n)), tb);
    __m128 c = _mm_and_ps(_mm_sub_ps(ta[0], tb[0]), absMask);
    for (int k = 1; k < 5; k++)
        c = _mm_add_ps(c, _mm_and_ps(_mm_sub_ps(ta[k], tb[k]), absMask));
    return c;
}

// SSE2 selectPixel
static void selectQuad_SSE2(motinPriv *p, const motinLevel &L, float t, int x, int y)
{
    const int w = L.w, D = MOTIN_SELECT_DIST;
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    const __m128 signMask = _mm_castsi128_ps(_mm_set1_epi32(0x80000000));
    const __m128 smooth = _mm_set1_ps(MOTIN_SELECT_SMOOTH);
    const __m128 vt = _mm_set1_ps(t), vt1 = _mm_set1_ps(1.f - t);
    const __m128 vx = _mm_add_ps(_mm_set1_ps((float)x), _mm_setr_ps(0.f, 1.f, 2.f, 3.f));
    const __m128 vy = _mm_set1_ps((float)y);
    size_t o = (size_t)y * w + x;

    __m128 bm = _mm_loadu_ps(p->mx + o), bn = _mm_loadu_ps(p->my + o);
    __m128 best = _mm_mul_ps(bilateralCost_SSE2(L, vx, vy, vt, vt1, bm, bn), _mm_set1_ps(MOTIN_SELECT_BIAS));
    __m128 cm[11], cn[11];
    for (int k = 0; k < 8; k++)
    {
        size_t q = o + (ptrdiff_t)selCy[k] * D * w + selCx[k] * D;
        cm[k] = _mm_loadu_ps(p->mx + q);
        cn[k] = _mm_loadu_ps(p->my + q);
    }
    __m128 v[9];
    for (int k = 0; k < 8; k++) v[k] = cm[k];
    v[8] = bm;
    __m128 rm = median9_ps(v);
    for (int k = 0; k < 8; k++) v[k] = cn[k];
    v[8] = bn;
    __m128 rn = median9_ps(v);
    best = _mm_add_ps(best, _mm_mul_ps(smooth, _mm_add_ps(_mm_and_ps(_mm_sub_ps(bm, rm), absMask),
                                                          _mm_and_ps(_mm_sub_ps(bn, rn), absMask))));
    cm[8] = _mm_setzero_ps();                       cn[8] = _mm_setzero_ps();
    cm[9] = _mm_loadu_ps(L.fu[0] + o);              cn[9] = _mm_loadu_ps(L.fv[0] + o);
    cm[10] = _mm_xor_ps(_mm_loadu_ps(L.fu[1] + o), signMask);
    cn[10] = _mm_xor_ps(_mm_loadu_ps(L.fv[1] + o), signMask);
    const __m128 om = bm, on = bn, quarter = _mm_set1_ps(0.25f);
    for (int k = 0; k < 11; k++)
    {
        __m128 dm = _mm_sub_ps(cm[k], om), dn = _mm_sub_ps(cn[k], on);
        __m128 active = _mm_cmpnlt_ps(_mm_add_ps(_mm_mul_ps(dm, dm), _mm_mul_ps(dn, dn)), quarter);
        if (!_mm_movemask_ps(active)) continue;   // same vector in all 4 pixels
        __m128 c = bilateralCost_SSE2(L, vx, vy, vt, vt1, cm[k], cn[k]);
        c = _mm_add_ps(c, _mm_mul_ps(smooth, _mm_add_ps(_mm_and_ps(_mm_sub_ps(cm[k], rm), absMask),
                                                        _mm_and_ps(_mm_sub_ps(cn[k], rn), absMask))));
        __m128 upd = _mm_and_ps(active, _mm_cmplt_ps(c, best));
        best = select_ps(upd, c, best);
        bm = select_ps(upd, cm[k], bm);
        bn = select_ps(upd, cn[k], bn);
    }
    _mm_storeu_ps(p->tmpB + o, bm);
    _mm_storeu_ps(p->tmpC + o, bn);
}
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

static void jobSelect(motinPriv *p, void *arg, int idx, int count)
{
    float t = ((motinTimeArg *)arg)->t;
    motinLevel &L = p->lv[p->fs];
    const int w = L.w, h = L.h, D = MOTIN_SELECT_DIST;
    for (int y = idx; y < h; y += count)
    {
        int x = 0;
#ifdef ADM_CPU_HAS_SIMD
 #ifdef ADM_CPU_X86
        if (p->simd && y >= D && y < h - D)
        {
            for (; x < D; x++)
                selectPixel(p, L, t, x, y);
            for (; x + 3 + D < w; x += 4)
                selectQuad_SSE2(p, L, t, x, y);
        }
 #endif
#endif
        for (; x < w; x++)
            selectPixel(p, L, t, x, y);
    }
}

////////////
// Residuals

#define MOTIN_IRR_DIST  2   // distance of the neighbours of the vector field irregularity

static inline void residualPixel(motinPriv *p, const motinLevel &L, float t, int x, int y)
{
    const int w = L.w, h = L.h, R = MOTIN_IRR_DIST;
    size_t o = (size_t)y * w + x;
    float m = p->mx[o], n = p->my[o];
    float ax = x - t * m, ay = y - t * n;
    float bx = x + (1.f - t) * m, by = y + (1.f - t) * n;
    float sa = samplePlane(L.img[0], ax, ay);
    float sb = samplePlane(L.img[1], bx, by);
    // both predictions are mixed, so any disagreement is visible
    float r = fabsf(sa - sb);
    // vector field irregularity: torn regions have chaotic vectors
    float dmax = 0;
    static const int dx[4] = { -R, R, 0, 0 }, dy[4] = { 0, 0, -R, R };
    for (int k = 0; k < 4; k++)
    {
        int xx = x + dx[k], yy = y + dy[k];
        if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
        size_t q = (size_t)yy * w + xx;
        float d = fabsf(p->mx[q] - m) + fabsf(p->my[q] - n);
        if (d > dmax) dmax = d;
    }
    r += MOTIN_FAIL_VECTOR * dmax;
    p->tmpB[o] = r;
}

#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
// residualPixel for x..x+3, all neighbours must be inside
static inline void residualQuad_SSE2(motinPriv *p, const motinLevel &L, float t, int x, int y)
{
    const int w = L.w, R = MOTIN_IRR_DIST;
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    size_t o = (size_t)y * w + x;
    __m128 m = _mm_loadu_ps(p->mx + o), n = _mm_loadu_ps(p->my + o);
    __m128 vx = _mm_add_ps(_mm_set1_ps((float)x), _mm_setr_ps(0.f, 1.f, 2.f, 3.f));
    __m128 vy = _mm_set1_ps((float)y);
    __m128 vt = _mm_set1_ps(t), vt1 = _mm_set1_ps(1.f - t);
    __m128 sa = samplePlane_SSE2(L.img[0], _mm_sub_ps(vx, _mm_mul_ps(vt, m)), _mm_sub_ps(vy, _mm_mul_ps(vt, n)));
    __m128 sb = samplePlane_SSE2(L.img[1], _mm_add_ps(vx, _mm_mul_ps(vt1, m)), _mm_add_ps(vy, _mm_mul_ps(vt1, n)));
    __m128 r = _mm_and_ps(_mm_sub_ps(sa, sb), absMask);
    const ptrdiff_t off[4] = { -R, R, -(ptrdiff_t)R * w, (ptrdiff_t)R * w };
    __m128 dmax = _mm_setzero_ps();
    for (int k = 0; k < 4; k++)
    {
        __m128 d = _mm_add_ps(_mm_and_ps(_mm_sub_ps(_mm_loadu_ps(p->mx + o + off[k]), m), absMask),
                              _mm_and_ps(_mm_sub_ps(_mm_loadu_ps(p->my + o + off[k]), n), absMask));
        dmax = select_ps(_mm_cmpgt_ps(d, dmax), d, dmax);
    }
    r = _mm_add_ps(r, _mm_mul_ps(_mm_set1_ps(MOTIN_FAIL_VECTOR), dmax));
    _mm_storeu_ps(p->tmpB + o, r);
}
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

static void jobResidual(motinPriv *p, void *arg, int idx, int count)
{
    float t = ((motinTimeArg *)arg)->t;
    motinLevel &L = p->lv[p->fs];
    const int w = L.w, h = L.h, R = MOTIN_IRR_DIST;
    for (int y = idx; y < h; y += count)
    {
        int x = 0;
#ifdef ADM_CPU_HAS_SIMD
 #ifdef ADM_CPU_X86
        if (p->simd && y >= R && y < h - R)
        {
            for (; x < R; x++)
                residualPixel(p, L, t, x, y);
            for (; x + 3 + R < w; x += 4)
                residualQuad_SSE2(p, L, t, x, y);
        }
 #endif
#endif
        for (; x < w; x++)
            residualPixel(p, L, t, x, y);
    }
}

static void jobFailMap(motinPriv *p, void *arg, int idx, int count)
{
    int n = p->ww * p->wh;
    int i0 = (int)(((int64_t)n * idx) / count);
    int i1 = (int)(((int64_t)n * (idx + 1)) / count);
    for (int i = i0; i < i1; i++)
        p->fail[i] = clampf((p->tmpC[i] - MOTIN_FAIL_LOW) / (MOTIN_FAIL_HIGH - MOTIN_FAIL_LOW), 0.f, 1.f);
}

//////////////////
// Final synthesis

struct motinSynthArg
{
    float       t;
    ADMImage    *dst;
};

struct motinSynthRow
{
    const uint8_t   *A, *B;         // planes of the two frames
    int             as, bs;         // their pitches
    int             pw, ph;         // plane size
    const uint8_t   *arow, *brow;   // row y of A and B
    uint8_t         *drow;          // row y of the destination
    const int       *tix;           // map column of x
    const float     *tfx;           // map column fraction of x
    const float     *vm, *vn, *vf;  // vertically interpolated map rows (ww+1 entries)
    float           ly;             // luma row coordinate
    float           t, t1, sc, sub, isub;
};

static inline void synthPixel(const motinSynthRow &r, int x)
{
    int ix = r.tix[x];
    float fx = r.tfx[x];
    float m = (r.vm[ix] + (r.vm[ix + 1] - r.vm[ix]) * fx) * r.sc;   // full res luma pixels
    float n = (r.vn[ix] + (r.vn[ix + 1] - r.vn[ix]) * fx) * r.sc;
    float f = r.vf[ix] + (r.vf[ix + 1] - r.vf[ix]) * fx;
    float lx = ((float)x + 0.5f) * r.sub - 0.5f;
    // sample positions in luma coordinates
    float alx = lx - r.t * m, aly = r.ly - r.t * n;
    float blx = lx + r.t1 * m, bly = r.ly + r.t1 * n;
    // Both predictions are always mixed: the occlusion maps are not
    // reliable enough on real footage to drop a side per pixel (that
    // produced isolated wrong / black pixels).
    float va = sample8(r.A, r.as, r.pw, r.ph, (alx + 0.5f) * r.isub - 0.5f, (aly + 0.5f) * r.isub - 0.5f);
    float vb = sample8(r.B, r.bs, r.pw, r.ph, (blx + 0.5f) * r.isub - 0.5f, (bly + 0.5f) * r.isub - 0.5f);
    float mc = r.t1 * va + r.t * vb;
    float bl = r.t1 * r.arow[x] + r.t * r.brow[x];
    mc += f * (bl - mc);
    r.drow[x] = toByte(mc);
}

#ifdef ADM_CPU_HAS_SIMD
#ifdef ADM_CPU_X86
// 4 bytes -> 4 floats
static inline __m128 load4u8_ps(const uint8_t *s)
{
    int32_t v;
    memcpy(&v, s, 4);
    __m128i z = _mm_setzero_si128();
    __m128i i = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(v), z), z);
    return _mm_cvtepi32_ps(i);
}

// lerp of a map row at 4 columns
static inline __m128 mapLerp_SSE2(const float *v, const int *ix, __m128 fx)
{
    __m128 a = _mm_setr_ps(v[ix[0]], v[ix[1]], v[ix[2]], v[ix[3]]);
    __m128 b = _mm_setr_ps(v[ix[0] + 1], v[ix[1] + 1], v[ix[2] + 1], v[ix[3] + 1]);
    return lerp_ps(a, b, fx);
}

// sample8 for 4 positions, same arithmetic as the C version
static inline __m128 sample8_SSE2(const uint8_t *p, int stride, int w, int h, __m128 x, __m128 y)
{
    x = _mm_min_ps(_mm_max_ps(x, _mm_setzero_ps()), _mm_set1_ps((float)(w - 1)));
    y = _mm_min_ps(_mm_max_ps(y, _mm_setzero_ps()), _mm_set1_ps((float)(h - 1)));
    __m128i ixv = _mm_cvttps_epi32(x), iyv = _mm_cvttps_epi32(y);   // non negative: truncation is floor
    __m128 fx = _mm_sub_ps(x, _mm_cvtepi32_ps(ixv));
    __m128 fy = _mm_sub_ps(y, _mm_cvtepi32_ps(iyv));
    int ix[4], iy[4];
    _mm_storeu_si128((__m128i *)ix, ixv);
    _mm_storeu_si128((__m128i *)iy, iyv);
    int v00[4], v01[4], v10[4], v11[4];
    for (int k = 0; k < 4; k++)
    {
        int dx = (ix[k] < w - 1) ? 1 : 0;
        int dy = (iy[k] < h - 1) ? stride : 0;
        const uint8_t *r0 = p + (size_t)iy[k] * stride + ix[k];
        v00[k] = r0[0];
        v01[k] = r0[dx];
        v10[k] = r0[dy];
        v11[k] = r0[dy + dx];
    }
    __m128 a = lerp_ps(_mm_cvtepi32_ps(_mm_loadu_si128((const __m128i *)v00)),
                       _mm_cvtepi32_ps(_mm_loadu_si128((const __m128i *)v01)), fx);
    __m128 b = lerp_ps(_mm_cvtepi32_ps(_mm_loadu_si128((const __m128i *)v10)),
                       _mm_cvtepi32_ps(_mm_loadu_si128((const __m128i *)v11)), fx);
    return lerp_ps(a, b, fy);
}

static inline void synthQuad_SSE2(const motinSynthRow &r, int x)
{
    const __m128 half = _mm_set1_ps(0.5f);
    const __m128 vt = _mm_set1_ps(r.t), vt1 = _mm_set1_ps(r.t1);
    const __m128 vsc = _mm_set1_ps(r.sc), vsub = _mm_set1_ps(r.sub), visub = _mm_set1_ps(r.isub);
    const __m128 vly = _mm_set1_ps(r.ly);
    __m128 fx = _mm_loadu_ps(r.tfx + x);
    const int *ix = r.tix + x;
    __m128 m = _mm_mul_ps(mapLerp_SSE2(r.vm, ix, fx), vsc);
    __m128 n = _mm_mul_ps(mapLerp_SSE2(r.vn, ix, fx), vsc);
    __m128 f = mapLerp_SSE2(r.vf, ix, fx);
    __m128 vx = _mm_add_ps(_mm_set1_ps((float)x), _mm_setr_ps(0.f, 1.f, 2.f, 3.f));
    __m128 lx = _mm_sub_ps(_mm_mul_ps(_mm_add_ps(vx, half), vsub), half);
    __m128 alx = _mm_sub_ps(lx, _mm_mul_ps(vt, m)), aly = _mm_sub_ps(vly, _mm_mul_ps(vt, n));
    __m128 blx = _mm_add_ps(lx, _mm_mul_ps(vt1, m)), bly = _mm_add_ps(vly, _mm_mul_ps(vt1, n));
    __m128 va = sample8_SSE2(r.A, r.as, r.pw, r.ph,
                             _mm_sub_ps(_mm_mul_ps(_mm_add_ps(alx, half), visub), half),
                             _mm_sub_ps(_mm_mul_ps(_mm_add_ps(aly, half), visub), half));
    __m128 vb = sample8_SSE2(r.B, r.bs, r.pw, r.ph,
                             _mm_sub_ps(_mm_mul_ps(_mm_add_ps(blx, half), visub), half),
                             _mm_sub_ps(_mm_mul_ps(_mm_add_ps(bly, half), visub), half));
    __m128 mc = _mm_add_ps(_mm_mul_ps(vt1, va), _mm_mul_ps(vt, vb));
    __m128 bl = _mm_add_ps(_mm_mul_ps(vt1, load4u8_ps(r.arow + x)), _mm_mul_ps(vt, load4u8_ps(r.brow + x)));
    mc = lerp_ps(mc, bl, f);
    __m128i i = _mm_cvttps_epi32(_mm_add_ps(mc, half));
    i = _mm_packs_epi32(i, i);
    i = _mm_packus_epi16(i, i);
    int32_t out = _mm_cvtsi128_si32(i);
    memcpy(r.drow + x, &out, 4);
}
#endif // ADM_CPU_X86
#endif // ADM_CPU_HAS_SIMD

static void jobSynth(motinPriv *p, void *arg, int idx, int count)
{
    motinSynthArg *sa = (motinSynthArg *)arg;
    const float isc = p->invScale;
    const int ww = p->ww, wh = p->wh;
    int *tix = new int[p->W];
    float *tfx = new float[p->W];
    float *vrow = new float[3 * (ww + 1)];
    float *vm = vrow, *vn = vrow + ww + 1, *vf = vrow + 2 * (ww + 1);
    const float *maps[3] = { p->mx, p->my, p->fail };
    float *vmaps[3] = { vm, vn, vf };

    motinSynthRow r;
    r.t = sa->t;
    r.t1 = 1.f - sa->t;
    r.sc = p->scale;
    r.tix = tix;
    r.tfx = tfx;
    r.vm = vm;
    r.vn = vn;
    r.vf = vf;

    for (int pl = 0; pl < 3; pl++)
    {
        ADM_PLANE plane = (ADM_PLANE)pl;
        r.A = p->frame[0]->GetReadPtr(plane);
        r.B = p->frame[1]->GetReadPtr(plane);
        r.as = p->frame[0]->GetPitch(plane);
        r.bs = p->frame[1]->GetPitch(plane);
        uint8_t *D = sa->dst->GetWritePtr(plane);
        int ds = sa->dst->GetPitch(plane);
        r.pw = p->frame[0]->GetWidth(plane);
        r.ph = p->frame[0]->GetHeight(plane);
        // luma pixel units per plane pixel
        r.sub = pl ? 2.f : 1.f;
        r.isub = 1.f / r.sub;

        // map columns (the clamped right edge has fraction 0, so ix + 1 is harmless there)
        for (int x = 0; x < r.pw; x++)
        {
            float lx = ((float)x + 0.5f) * r.sub - 0.5f;
            float qx = clampf((lx + 0.5f) * isc - 0.5f, 0.f, (float)(ww - 1));
            tix[x] = (int)qx;
            tfx[x] = qx - (float)tix[x];
        }

        for (int y = idx; y < r.ph; y += count)
        {
            r.drow = D + (size_t)y * ds;
            r.arow = r.A + (size_t)y * r.as;
            r.brow = r.B + (size_t)y * r.bs;
            r.ly = ((float)y + 0.5f) * r.sub - 0.5f;                   // luma coordinate
            float qy = clampf((r.ly + 0.5f) * isc - 0.5f, 0.f, (float)(wh - 1)); // working coordinate
            int iy = (int)qy;
            float fy = qy - (float)iy;
            int iy1 = (iy < wh - 1) ? iy + 1 : iy;
            for (int k = 0; k < 3; k++)
            {
                const float *r0 = maps[k] + (size_t)iy * ww;
                const float *r1 = maps[k] + (size_t)iy1 * ww;
                float *v = vmaps[k];
                int i = 0;
#ifdef ADM_CPU_HAS_SIMD
 #ifdef ADM_CPU_X86
                if (p->simd)
                {
                    __m128 vfy = _mm_set1_ps(fy);
                    for (; i + 4 <= ww; i += 4)
                        _mm_storeu_ps(v + i, lerp_ps(_mm_loadu_ps(r0 + i), _mm_loadu_ps(r1 + i), vfy));
                }
 #endif
#endif
                for (; i < ww; i++)
                    v[i] = r0[i] + (r1[i] - r0[i]) * fy;
                v[ww] = v[ww - 1];
            }

            int x = 0;
#ifdef ADM_CPU_HAS_SIMD
 #ifdef ADM_CPU_X86
            if (p->simd)
            {
                for (; x + 4 <= r.pw; x += 4)
                    synthQuad_SSE2(r, x);
            }
 #endif
#endif
            for (; x < r.pw; x++)
                synthPixel(r, x);
        }
    }
    delete [] tix;
    delete [] tfx;
    delete [] vrow;
}

motin::motin(int width, int height)
{
    priv = new motinPriv;
    motinPriv *p = priv;
    p->W = width;
    p->H = height;
    p->valid = false;
    p->sceneChange = false;
    p->enabled = (width >= MOTIN_MIN_SIZE) && (height >= MOTIN_MIN_SIZE);
    p->frame[0] = p->frame[1] = NULL;

    p->patchEval = patchEval_C;
    p->densify = densify_C;
    p->simd = false;
#ifdef ADM_CPU_HAS_SIMD
 #ifdef ADM_CPU_X86
    if (CpuCaps::hasSSE2())
    {
        p->patchEval = patchEval_SSE2;
        p->densify = densify_SSE2;
        p->simd = true;
    }
 #endif
#endif

    p->threads = ADM_cpu_num_processors();
    if (p->threads < 1) p->threads = 1;
    if (p->threads > MOTIN_MAX_THREADS) p->threads = MOTIN_MAX_THREADS;

    if (!p->enabled)
        return;

    // finest flow level: limit the working area
    p->fs = 0;
    while ((int64_t)(width >> p->fs) * (height >> p->fs) > MOTIN_WORK_AREA)
        p->fs++;
    // coarsest level: still at least 2 patches in both directions
    p->cs = p->fs;
    while (p->cs + 1 < MOTIN_MAX_LEVELS &&
           (width >> (p->cs + 1)) >= 2 * MOTIN_PATCH && (height >> (p->cs + 1)) >= 2 * MOTIN_PATCH)
        p->cs++;
    p->scale = (float)(1 << p->fs);
    p->invScale = 1.f / p->scale;

    for (int k = p->fs; k <= p->cs; k++)
    {
        motinLevel &L = p->lv[k];
        L.w = width >> k;
        L.h = height >> k;
        size_t n = (size_t)L.w * L.h;
        L.nx = (L.w - MOTIN_PATCH + MOTIN_PSTRIDE - 1) / MOTIN_PSTRIDE + 1;
        L.ny = (L.h - MOTIN_PATCH + MOTIN_PSTRIDE - 1) / MOTIN_PSTRIDE + 1;
        L.px = new int[L.nx];
        L.py = new int[L.ny];
        for (int i = 0; i < L.nx; i++)
        {
            L.px[i] = i * MOTIN_PSTRIDE;
            if (L.px[i] > L.w - MOTIN_PATCH) L.px[i] = L.w - MOTIN_PATCH;
        }
        for (int j = 0; j < L.ny; j++)
        {
            L.py[j] = j * MOTIN_PSTRIDE;
            if (L.py[j] > L.h - MOTIN_PATCH) L.py[j] = L.h - MOTIN_PATCH;
        }
        size_t np = (size_t)L.nx * L.ny;
        for (int d = 0; d < 2; d++)
        {
            L.img[d].alloc(L.w, L.h);
            L.gx[d] = new float[n];
            L.gy[d] = new float[n];
            L.fu[d] = new float[n];
            L.fv[d] = new float[n];
            L.pu[d] = new float[np];
            L.pv[d] = new float[np];
            L.pinfo[d] = new float[np * MOTIN_PINFO];
        }
    }

    p->ww = p->lv[p->fs].w;
    p->wh = p->lv[p->fs].h;
    size_t n = (size_t)p->ww * p->wh;
    for (int d = 0; d < 2; d++)
    {
        p->occ[d] = new float[n];
        p->err[d] = new float[n];
        p->splat[d] = new std::atomic<uint64_t>[n];
    }
    p->mx = new float[n];
    p->my = new float[n];
    p->fail = new float[n];
    p->tmpA = new float[n];
    p->tmpB = new float[n];
    p->tmpC = new float[n];
    p->boxTmp = new float[n];
    p->holes = new int[n];
    p->holes2 = new int[n];
    p->acc = new float[(size_t)p->threads * 3 * p->ww + MOTIN_PATCH];
    p->rowSum = new double[p->wh];
    motinPoolStart(p);
}

motin::~motin()
{
    motinPriv *p = priv;
    if (p->enabled)
    {
        motinPoolStop(p);
        for (int k = p->fs; k <= p->cs; k++)
        {
            motinLevel &L = p->lv[k];
            delete [] L.px;
            delete [] L.py;
            for (int d = 0; d < 2; d++)
            {
                L.img[d].release();
                delete [] L.gx[d];
                delete [] L.gy[d];
                delete [] L.fu[d];
                delete [] L.fv[d];
                delete [] L.pu[d];
                delete [] L.pv[d];
                delete [] L.pinfo[d];
            }
        }
        for (int d = 0; d < 2; d++)
        {
            delete [] p->occ[d];
            delete [] p->err[d];
            delete [] p->splat[d];
        }
        delete [] p->mx;
        delete [] p->my;
        delete [] p->fail;
        delete [] p->tmpA;
        delete [] p->tmpB;
        delete [] p->tmpC;
        delete [] p->boxTmp;
        delete [] p->holes;
        delete [] p->holes2;
        delete [] p->acc;
        delete [] p->rowSum;
    }
    delete p;
    priv = NULL;
}

bool motin::sceneChanged(void)
{
    return priv->sceneChange;
}

// per row sums of both occlusion maps (fixed order: independent of the threading)
static void jobOccRows(motinPriv *p, void *arg, int idx, int count)
{
    const int w = p->ww;
    for (int y = idx; y < p->wh; y += count)
    {
        const float *o0 = p->occ[0] + (size_t)y * w;
        const float *o1 = p->occ[1] + (size_t)y * w;
        double s = 0.0;
        for (int x = 0; x < w; x++)
            s += o0[x] + o1[x];
        p->rowSum[y] = s;
    }
}

bool motin::estimateMotion(ADMImage *imgA, ADMImage *imgB)
{
    motinPriv *p = priv;
    p->valid = false;
    p->sceneChange = false;
    if (!p->enabled)
        return false;

    // no copy: imgA / imgB are only read, here and in interpolate()
    p->frame[0] = imgA;
    p->frame[1] = imgB;

    // pyramid
    motinParallel(p, jobPyramidBase, NULL);
    for (int k = p->fs; k <= p->cs; k++)
    {
        motinPyrArg pa;
        pa.level = k;
        if (k > p->fs)
            motinParallel(p, jobPyramidDown, &pa);
        p->lv[k].img[0].extend();
        p->lv[k].img[1].extend();
        motinParallel(p, jobGradients, &pa);
    }

    // DIS, coarse to fine
    for (int k = p->cs; k >= p->fs; k--)
    {
        motinLevelArg la;
        la.level = k;
        la.coarsest = (k == p->cs);
        motinParallel(p, jobPatchInit, &la);
        motinParallel(p, jobPatchSearch, &la);
        motinParallel(p, jobDensify, &la);
    }

    motinParallel(p, jobMaps, NULL);
    if (MOTIN_OCC_RADIUS > 0)
    {
        boxBlur(p, p->occ[0], p->occ[0], MOTIN_OCC_RADIUS);
        boxBlur(p, p->occ[1], p->occ[1], MOTIN_OCC_RADIUS);
    }

    // too much unmatched content: scene change
    size_t n = (size_t)p->ww * p->wh;
    motinParallel(p, jobOccRows, NULL);
    double occSum = 0.0;
    for (int y = 0; y < p->wh; y++)
        occSum += p->rowSum[y];
    if (occSum / (2.0 * n) > MOTIN_SCENE_OCC)
    {
        p->sceneChange = true;
        return false;
    }

    p->valid = true;
    return true;
}

bool motin::interpolate(ADMImage *dst, double t)
{
    motinPriv *p = priv;
    if (!p->valid)
        return false;
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;

    motinTimeArg ta;
    ta.t = (float)t;
    motinParallel(p, jobSplatClear, NULL);
    motinParallel(p, jobSplat, &ta);
    motinParallel(p, jobSplatMerge, NULL);
    fillHoles(p);

    motinParallel(p, jobMedian, NULL);
    float *swp;
    swp = p->mx; p->mx = p->tmpB; p->tmpB = swp;
    swp = p->my; p->my = p->tmpC; p->tmpC = swp;

    motinParallel(p, jobSelect, &ta);
    swp = p->mx; p->mx = p->tmpB; p->tmpB = swp;
    swp = p->my; p->my = p->tmpC; p->tmpC = swp;

    motinParallel(p, jobResidual, &ta);
    boxBlur(p, p->tmpB, p->tmpC, MOTIN_FAIL_RADIUS);
    motinParallel(p, jobFailMap, NULL);

    motinSynthArg sa;
    sa.t = (float)t;
    sa.dst = dst;
    motinParallel(p, jobSynth, &sa);
    return true;
}
