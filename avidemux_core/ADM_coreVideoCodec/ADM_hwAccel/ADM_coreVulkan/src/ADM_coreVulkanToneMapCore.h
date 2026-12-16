/***************************************************************************
    \file ADM_coreVulkanToneMapCore.h
    \brief Host side of the Vulkan HDR tone mapper

    Same pipeline as ADMToneMapper (ADM_coreImage) at its best quality, split
    so that the pixel work runs on the GPU:
      beginFrame()  : settings + source tags -> per frame setup for the shaders
      (GPU)         : peak measurement, one record per 16x16 work group
      submitPeak()  : temporal peak smoothing (same reduction as the CPU)
      finishFrame() : tone / gamut parameters of the frame; the GPU then maps
                      every pixel directly (evalPixel), there is no 3D LUT.
    The quality setting of the software tone mapper does not apply: always
    Lanczos chroma, R'G'B' peak detection and the filtered 4:2:0 output.
    The colour science is a copy of ADM_toneMapper.cpp's, see
    ADM_coreVulkanToneMapPort.inc; evalPixel is also ported to shaders/tm.comp.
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
#include <stddef.h>
#include <stdint.h>

class ADMImage;

namespace admVkTm
{
enum
{
    PQ_BITS = 14,
    LIN_BITS = 16,
    HIST_BITS = 7,
    HIST_BINS = (1 << HIST_BITS) - (1 << (HIST_BITS - 1)),
    WG_SIZE = 16,
    BN_SIZE = 64,
    FAST_LUT_SIZE = 4096,                 ///< fast PQ EOTF table: FAST_LUT_SIZE + 2 entries
    LOGPQ_MANT_BITS = 8,
    LOGPQ_OCTAVES = 32,
    LOGPQ_SIZE = (LOGPQ_OCTAVES << LOGPQ_MANT_BITS) + 1, ///< log PQ table: LOGPQ_SIZE + 1 entries
    TONE_LUT_SIZE = 256,                  ///< 1D tone curve
    GAMUT_LUT_I = 48,                     ///< gamut LUT: GAMUT_LUT_H x GAMUT_LUT_C x GAMUT_LUT_I x 3 floats, I fastest
    GAMUT_LUT_C = 32,
    GAMUT_LUT_H = 256,
    GAMUT_LUT_FLOATS = GAMUT_LUT_H * GAMUT_LUT_C * GAMUT_LUT_I * 3
};

/// One peak detection work group (16x16 measured pixels), as accumulated by the CPU tone mapper
struct WgRecord
{
    uint32_t sumPq, sumLin, maxPq, maxRgb, black, count;
};

/// Per frame values the shaders need before the peak is known
struct FrameSetup
{
    int bits; ///< source sample bits (10, 12)
    uint32_t w, h;
    // sample normalization (Y' in [0,1], C in [-0.5,0.5]) and Y'CbCr -> R'G'B'
    float yScale, yOffset, cScale, cOffset;
    float crR, cbG, crG, cbB;
    // Lanczos-3 chroma upsampling, two phases per axis
    int hBase[2], vBase[2];
    float hW[2][6], vW[2][6];
    // linearization
    bool isPQ;
    bool mast;         ///< apply spaceMat (mastering primaries)
    float spaceMat[9]; ///< row major
    float lumaSrc[3];
    float hlgMax, hlgGamma, hlgLift;
    // peak detection
    bool detect;
    bool histogram;
    uint32_t dec; ///< decimation of the measured grid (1 or 2)
    uint32_t mw, mh;
    float lumaSpace[3];
};

/// The colour mapping of a frame (FrameParams of ADM_toneMapper.cpp), for the per pixel evaluation
struct MapParams
{
    bool needTone, needGamut;
    float fastMat[9], rgb2lms[9], lms2rgbSrc[9], lms2rgbOut[9]; ///< row major
    float mclip, mNorm;
    int toneMode; ///< 0: tone curve table, 1: clip, 2: linear
    float linA, linB, linC, linD;
    float inMin, inMax;
    float flare, kneeIn, invKneeGain, film, exposure;
    float gMinLuma, gMaxLuma;
    float dstAInv, dstB;
    float toneLut[TONE_LUT_SIZE];
    const float *gamutLut; ///< GAMUT_LUT_FLOATS, NULL without gamut mapping
    uint64_t gamutSerial;  ///< changes whenever gamutLut changes
};

/**
    \class Core
    \brief Per stream state: peak smoothing, gamut LUT
*/
class Core
{
  public:
    Core();
    ~Core();
    /// False if the frame is not tone mapped (tone mapping disabled, not PQ/HLG): use a plain conversion.
    bool beginFrame(const ADMImage *tags, int bits, uint32_t w, uint32_t h, FrameSetup *out);
    /// After beginFrame() with detect set. hist: HIST_BINS bins (black pixels included in bin 0), or NULL.
    void submitPeak(const WgRecord *records, uint32_t count, const uint32_t *hist);
    bool finishFrame(MapParams *out);
    /// Forget the peak history (seek)
    void resetPeak(void);

    // Shared tables (initialized by the first Core)
    static const float *blueNoise(void);         ///< BN_SIZE * BN_SIZE, [0,1)
    static const float *fastPqEotfTable(void);   ///< FAST_LUT_SIZE + 2
    static const float *fastPqInvLogTable(void); ///< LOGPQ_SIZE + 1
    static float fastPqInvZero(void);            ///< fast_pq_eotf_inv(0)

  private:
    struct Priv;
    Priv *p;
};
} // namespace admVkTm
// EOF
