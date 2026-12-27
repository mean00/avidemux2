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
#pragma once
#include <stdint.h>

class ADMImage;

enum
{
    CG_SCOPE_HISTOGRAM = 0,
    CG_SCOPE_WAVEFORM,
    CG_SCOPE_PARADE,
    CG_SCOPE_VECTORSCOPE,
    CG_SCOPE_CUMULATIVE,    // cumulative distribution of R, G, B and luma
    CG_SCOPE_HISTOGRAM_RGB, // R, G and B histograms in three rows (whole square view)
    CG_SCOPE_HISTOGRAM_LUMA,// luma histogram only
    CG_SCOPE_WAVEFORM_RGB,  // R, G and B waveforms on top of each other (additive)
    CG_SCOPE_YCBCR_PARADE,  // Y, Cb, Cr side by side
    CG_SCOPE_SAT_WAVEFORM   // saturation (max - min of R'G'B') per image column
};

/// waveform types: level per image column, drawn with the waveform geometry
static inline bool cgScopeIsWaveform(int type)
{
    return type == CG_SCOPE_WAVEFORM || type == CG_SCOPE_PARADE || type == CG_SCOPE_WAVEFORM_RGB ||
           type == CG_SCOPE_YCBCR_PARADE || type == CG_SCOPE_SAT_WAVEFORM;
}

/// histogram types: the same data (hist / clip), drawn differently
static inline bool cgScopeIsHistogram(int type)
{
    return type == CG_SCOPE_HISTOGRAM || type == CG_SCOPE_HISTOGRAM_RGB || type == CG_SCOPE_HISTOGRAM_LUMA;
}

enum
{
    CG_OVERLAY_NONE = 0,
    CG_OVERLAY_CLIPPING,
    CG_OVERLAY_FALSECOLOR,
    CG_OVERLAY_GAMUT        // Y'CbCr that converts to R'G'B' outside [0,1]
};

#define CG_SCOPE_W 360     // logical width of the scope view; the view is square (vectorscope)
#define CG_SCOPE_H 240     // logical height used by the other scopes (top of the view)
// Histograms cover the levels CG_HIST_LO..CG_HIST_HI (10% beyond the valid range on both
// sides, so that clipped and out of range values are visible). 308 bins keep the bin width
// of 256 bins over 0..1 (bins as wide as an 8 bit code step would beat with it).
#define CG_HIST_N  308
#define CG_HIST_LO (-0.1f)
#define CG_HIST_HI 1.1f
/// histograms: horizontal position (fraction of the width) of a normalized level
static inline float cgHistX(float level)
{
    return (level - CG_HIST_LO) / (CG_HIST_HI - CG_HIST_LO);
}

/**
    \brief compute a scope of img.
    For waveform / parade / vectorscope the trace is rendered into trace (w x h, premultiplied
    ARGB, transparent background) with sub-pixel splatting; the graticule is drawn by the UI
    with the geometry helpers below. For the histogram, hist receives 4 x CG_HIST_N values
    (R, G, B, luma) over the levels CG_HIST_LO..CG_HIST_HI, in [0,1] (square root scaled,
    normalized on the valid range: bins outside it may be clamped at 1) and clip receives the fraction of clipped
    pixels at the low / high end per channel (4 x 2).
*/
class ColorGradingEngine;
/// pool: optional, its worker threads share the sampling (NULL: single threaded)
void cgComputeScope(int type, bool zoom, ADMImage *img, float kr, float kb,
                    int w, int h, uint32_t *trace, float *hist, float *clip, ColorGradingEngine *pool = NULL);

/// waveform types: vertical position (fraction of the height, 0 = top) of a normalized level (0 = black, 1 = white)
static inline float cgWaveformY(float level)
{
    const float lo = -0.07f, hi = 1.09f;
    return (hi - level) / (hi - lo);
}
/// parade: horizontal extent (fraction of the width) of panel 0..2
static inline void cgParadePanel(int panel, float *x0, float *x1)
{
    const float gap = 0.02f;
    float pw = (1.f - 2.f * gap) / 3.f;
    *x0 = panel * (pw + gap);
    *x1 = *x0 + pw;
}
/// vectorscope: center and scale (pixels per unit of Cb/Cr) for a w x h view
static inline void cgVectorscopeGeometry(float w, float h, bool zoom, float *cx, float *cy, float *scale)
{
    *cx = w * 0.5f;
    *cy = h * 0.5f;
    float r = ((w < h) ? w : h) * 0.46f;   // radius of 100% saturation (|C| = 0.5)
    *scale = r * 2.f * (zoom ? 2.f : 1.f);
}

/// Preview overlays, in place
void cgOverlay(int mode, ADMImage *img, float kr, float kb);
