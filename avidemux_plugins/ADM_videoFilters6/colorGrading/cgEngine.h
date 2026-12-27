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
/*
    Processing model (8 bit YV12 in, 8 bit YV12 out, in place):

    1. analyze()     measures a frame (letterbox excluded): luminance
                     histogram, log-average key, illuminant estimate (weighted
                     shades of gray), mean saturation, clipping. Only used by the analyzer read-out of the dialog.
    2. process()     a) all global operations are baked into a 3D LUT indexed
                        directly by Y,Cb,Cr (65x33x33, tetrahedral
                        interpolation, ordered dither at the output).
                        The LUT is only rebuilt when a parameter changes.
                     b) optional local stage (shadows, highlights, clarity):
                        edge-aware base layer (fast guided filter on a 1/4
                        resolution luma), per pixel gain in the gamma domain.

    Global per-node pipeline (scene linear = gamma 2.4 decoded R'G'B'):
        white balance + exposure (linear) -> luminance tone curve
        (blacks, whites, contrast, highlight roll-off) with ratio
        preservation -> lift / gamma / gain (3-way) -> hue, saturation,
        vibrance (luma preserving, skin protected) -> relative gamut fit.

    All operations are smoothly extended outside [0,1], so the neutral
    setting is an exact identity even for LUT nodes that are not valid colors.
*/
#pragma once
#include <stdint.h>
#include "colorGrading.h"

class ADMImage;

#define CG_HIST_BINS     1024
#define CG_LUT_NY        65
#define CG_LUT_NC        33

/**
    \struct cgFrameStats
    \brief  measurements of one frame
*/
typedef struct
{
    bool    valid;
    float   kr, kb;                 // luma coefficients used for the measurement
    float   hist[CG_HIST_BINS];    // normalized histogram of perceptual luminance p = L^(1/2.4), p in [0,1]
    float   logKey;                 // log2 of the trimmed geometric mean of linear luminance
    float   illum[3];               // illuminant estimate (linear RGB, luminance normalized)
    float   illumConfidence;        // 0..1, how many neutral pixels supported the estimate
    float   meanSat;                // mean chroma (max-min of R'G'B') of mid-tones
    float   clipLow, clipHigh;      // fraction of pixels at the black / white code
    int     cropTop, cropBottom, cropLeft, cropRight;  // detected letterbox (luma pixels)
} cgFrameStats;

class cgWorkerPool;
typedef void (*cgJobFn)(void *ctx, int job, int njobs);

/**
    \class ColorGradingEngine
*/
class ColorGradingEngine
{
  public:
                    ColorGradingEngine();
                    ~ColorGradingEngine();

    static void     resetParams(colorGrading *p);
    static bool     isNeutral(const colorGrading &p);

    // measure frame
    void            analyze(ADMImage *img, const colorGrading &p, cgFrameStats *st);
    // grade the image in place
    void            process(ADMImage *img, const colorGrading &p);

    // helpers for the analyzer / UI
    static float    percentile(const cgFrameStats &st, float fraction);   // returns p (perceptual)
    static void     matrixCoefficients(ADMImage *img, uint32_t matrixSel, float *kr, float *kb);

    // run fn(ctx, job, njobs) for job = 0..njobs-1 on the worker threads (the caller takes part)
    void            parallel(cgJobFn fn, void *ctx, int njobs);
    int             threads(void) const;

    static bool     useSimd;        // default true; false forces the C code (for comparisons / tests)

  public:
    struct resolved;    // fully resolved global pipeline parameters (opaque)

  private:
    cgWorkerPool    *pool;
    int16_t         *lut;           // CG_LUT_NY*CG_LUT_NC*CG_LUT_NC entries of 4 int16 (Y,U,V,pad) in 1/64 code units
    resolved        *lutKey;        // parameters the LUT was built for
    bool            lutValid;
    // local stage buffers
    int             lowW, lowH, lowCap;
    float           *lowY, *lowA, *lowB, *tmp1, *tmp2, *tmp3, *tmp4;

    void            buildLut(const resolved &r);
    void            applyLut(ADMImage *img, bool dither, bool mpeg);
    void            localStage(ADMImage *img, const colorGrading &p, bool mpeg);
    bool            allocLow(int w, int h);

  public: // thread job entry points (internal)
    static void     jobLut(void *ctx, int job, int njobs);
    static void     jobApply(void *ctx, int job, int njobs);
    static void     jobDown(void *ctx, int job, int njobs);
    static void     jobBoxH(void *ctx, int job, int njobs);
    static void     jobBoxV(void *ctx, int job, int njobs);
    static void     jobLocal(void *ctx, int job, int njobs);
};

/*
    SIMD: the SSE2 paths are in cgEngineSSE.cpp (inside ADM_CPU_HAS_SIMD, see ADM_cpuSIMD.h;
    SSE2 is part of x86_64, ARM64 goes through sse2neon). A C function "something" in cgEngine.cpp
    has its SSE counterpart "somethingSSE"; shared types are in cgEngineInternal.h.
    Both give the same output, bit for bit.
    ColorGradingEngine::useSimd = false forces the C code (for comparisons).
*/
