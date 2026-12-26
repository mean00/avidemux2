/***************************************************************************
    \file ADM_coreVulkanToneMapCore.cpp
    \brief Host side of the Vulkan HDR tone mapper

    beginFrame / submitPeak / finishFrame are ADMToneMapper::toneMap()
    (ADM_toneMapper.cpp, upstream commit 037b81d1d) at High quality, without
    the 3D LUT and the pixel loops: the GPU evaluates every pixel directly
    (shaders/tm.comp).
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif
#include "ADM_inttype.h"
//
#include "ADM_coreVulkanToneMapCore.h"
#include "ADM_default.h"
#include "ADM_image.h"
#include "ADM_threads.h"
#include "ADM_toneMapper.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <pthread.h>

namespace admVkTmPort
{
#include "ADM_coreVulkanToneMapPort.inc"
} // namespace admVkTmPort

using namespace admVkTmPort;

namespace admVkTm
{
static_assert((int)HIST_BINS == (int)admVkTmPort::HIST_BINS, "histogram size");
static_assert((int)WG_SIZE == (int)admVkTmPort::WG_SIZE, "work group size");
static_assert((int)BN_SIZE == (int)admVkTmPort::BN_SIZE, "blue noise size");
static_assert((int)FAST_LUT_SIZE == (int)admVkTmPort::FAST_LUT_SIZE, "fast PQ table size");
static_assert((int)LOGPQ_SIZE == (int)admVkTmPort::LOGPQ_SIZE, "log PQ table size");
static_assert((int)TONE_LUT_SIZE == (int)admVkTmPort::TONE_LUT_SIZE, "tone curve size");
static_assert((int)GAMUT_LUT_I == (int)admVkTmPort::GAMUT_LUT_I && (int)GAMUT_LUT_C == (int)admVkTmPort::GAMUT_LUT_C &&
                  (int)GAMUT_LUT_H == (int)admVkTmPort::GAMUT_LUT_H,
              "gamut LUT size");

/**
    \struct Core::Priv
*/
struct Core::Priv
{
    int threads;
    GamutLut *gamutLut;
    uint64_t gamutSerial;
    PeakState peak;
    bool warnedMatrix;

    // between beginFrame and finishFrame
    bool inFrame;
    uint32_t method, gamutMode;
    bool peakDetect;
    float percentile, film, targetLuminance;
    Transfer trc;
    bool detect;
    ColorSpace src, dst;
    Primaries src_space;
    FrameParams fp;
    SourceReader reader;
};

Core::Core()
{
    initStatics();
    p = new Priv;
    p->threads = processorCount();
    p->gamutLut = NULL;
    p->gamutSerial = 1;
    p->peak.reset();
    memset(&p->peak.params, 0, sizeof(p->peak.params));
    p->warnedMatrix = false;
    p->inFrame = false;
}

Core::~Core()
{
    gamutLutRelease(p->gamutLut);
    delete p;
    p = NULL;
}

void Core::resetPeak(void)
{
    p->peak.reset();
}

const float *Core::blueNoise(void)
{
    initStatics();
    return admVkTmPort::blueNoise;
}

const float *Core::fastPqEotfTable(void)
{
    initStatics();
    return fastPqEotfLut;
}

const float *Core::fastPqInvLogTable(void)
{
    initStatics();
    return fastPqInvLogLut;
}

float Core::fastPqInvZero(void)
{
    initStatics();
    return fastPqInvLut[0];
}

/**
    \fn beginFrame
    \brief toneMap() up to the peak detection
*/
bool Core::beginFrame(const ADMImage *sourceImage, int bits, uint32_t w, uint32_t h, FrameSetup *out)
{
    p->inFrame = false;
    ADMToneMapperConfig config;
    uint32_t method, gamutMode;
    bool peakDetect;
    float percentile, film, targetLuminance;
    // The quality setting is for the CPU: the GPU always does the High pipeline
    config.getConfig(&method, &gamutMode, &peakDetect, &percentile, &film, NULL, &targetLuminance);

    if (method == ADM_HDR_TONEMAP_DISABLED || method >= ADM_HDR_TONEMAP_NB)
        return false;
    if (bits != 10 && bits != 12)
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

    initStatics();
    const int upsampling = CHROMA_LANCZOS;
    int chromaLoc = sourceImage->_chromaLoc;
    if (chromaLoc == ADM_CHROMA_LOC_UNSPECIFIED)
        chromaLoc = ADM_CHROMA_LOC_LEFT;
    const bool fullRange = (sourceImage->_range == ADM_COL_RANGE_JPEG);

    // YCbCr -> encoded R'G'B'
    if (sourceImage->_colorSpace != ADM_COL_SPC_BT2020_NCL && sourceImage->_colorSpace != ADM_COL_SPC_BT709 &&
        sourceImage->_colorSpace != ADM_COL_SPC_BT470BG && sourceImage->_colorSpace != ADM_COL_SPC_SMPTE170M &&
        sourceImage->_colorSpace != ADM_COL_SPC_SMPTE240M && sourceImage->_colorSpace != ADM_COL_SPC_FCC &&
        sourceImage->_colorSpace != ADM_COL_SPC_UNSPECIFIED && !p->warnedMatrix)
    {
        ADM_warning("[Vulkan] Tone mapper: unsupported YCbCr matrix %d, using BT.2020 NCL\n",
                    (int)sourceImage->_colorSpace);
        p->warnedMatrix = true;
    }
    float kr, kb;
    matrixCoeffsFromAdm(sourceImage->_colorSpace, &kr, &kb);
    const float kg = 1.0f - kr - kb;
    const float crR = 2.0f * (1.0f - kr);
    const float cbG = -2.0f * (1.0f - kb) * kb / kg;
    const float crG = -2.0f * (1.0f - kr) * kr / kg;
    const float cbB = 2.0f * (1.0f - kb);

    // Normalization of the samples: Y' in [0,1], C in [-0.5,0.5]
    float yScale, yOffset, cScale, cOffset;
    {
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

    SourceReader &reader = p->reader;
    memset(&reader, 0, sizeof(reader));
    reader.native = true;
    reader.simd = false;
    setupChromaUpsampling(reader, w, h, chromaLoc, upsampling);
    reader.yScale = yScale;
    reader.yOffset = yOffset;
    reader.cScale = cScale;
    reader.cOffset = cOffset;
    reader.crR = crR;
    reader.cbG = cbG;
    reader.crG = crG;
    reader.cbB = cbB;

    // Source and target color spaces
    ColorSpace &src = p->src, &dst = p->dst;
    memset(&src, 0, sizeof(src));
    memset(&dst, 0, sizeof(dst));
    src.primaries = primariesFromAdm(sourceImage->_colorPrim, true);
    src.transfer = trc;
    hdrMetadataFromAdm(sourceImage->_hdrInfo, src.hdr);
    dst.primaries = PRIM_BT709;
    dst.transfer = TRC_BT1886;
    dst.hdr.max_luma = targetLuminance;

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
    p->src_space = use_mast_space ? src.hdr.prim : src.primaries;

    // Linearization parameters
    FrameParams &fp = p->fp;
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
    fp.space_mat = space_mat;

    // Peak detection decision (pl_renderer hdr_update_peak)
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
    memset(out, 0, sizeof(*out));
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
        float lumaSpace[3];
        luma_coeffs(p->src_space, lumaSpace);
        for (int i = 0; i < 3; i++)
            out->lumaSpace[i] = lumaSpace[i];
        // mpv measures after scaling to the display: UHD sources are measured on a 2x2 decimated grid
        out->dec = (w > 2560) ? 2 : 1;
        out->mw = (w + out->dec - 1) / out->dec;
        out->mh = (h + out->dec - 1) / out->dec;
        out->histogram = percentile > 0 && percentile < 100;
    }

    out->bits = bits;
    out->w = w;
    out->h = h;
    out->yScale = yScale;
    out->yOffset = yOffset;
    out->cScale = cScale;
    out->cOffset = cOffset;
    out->crR = crR;
    out->cbG = cbG;
    out->crG = crG;
    out->cbB = cbB;
    for (int i = 0; i < 2; i++)
    {
        out->hBase[i] = reader.hBase[i];
        out->vBase[i] = reader.vBase[i];
        for (int t = 0; t < 6; t++)
        {
            out->hW[i][t] = reader.hW[i][t];
            out->vW[i][t] = reader.vW[i][t];
        }
    }
    out->detect = detect;
    out->isPQ = (trc == TRC_PQ);
    out->mast = use_mast_space;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            out->spaceMat[i * 3 + j] = space_mat.m[i][j];
    for (int i = 0; i < 3; i++)
        out->lumaSrc[i] = fp.luma_src[i];
    out->hlgMax = fp.hlg_max;
    out->hlgGamma = fp.hlg_gamma;
    out->hlgLift = fp.hlg_lift;

    p->method = method;
    p->gamutMode = gamutMode;
    p->peakDetect = peakDetect;
    p->percentile = percentile;
    p->film = film;
    p->targetLuminance = targetLuminance;
    p->trc = trc;
    p->detect = detect;
    p->inFrame = true;
    return true;
}

/**
    \fn submitPeak
    \brief The reduction of the CPU measurement loop, then update_peak_state
*/
void Core::submitPeak(const WgRecord *records, uint32_t count, const uint32_t *hist)
{
    if (!p->inFrame || !p->detect)
        return;
    PeakMeasurement total;
    total.clear();
    uint64_t black = 0;
    for (uint32_t i = 0; i < count; i++)
    {
        const WgRecord &r = records[i];
        black += r.black;
        uint32_t num = r.count - r.black;
        total.wg_count++;
        if (num > 0)
        {
            total.wg_active++;
            total.sum_pq += r.sumPq / num;
            total.sum_lin += r.sumLin / num;
            if (r.maxPq > total.max_pq)
                total.max_pq = r.maxPq;
            if (r.maxRgb > total.max_rgb)
                total.max_rgb = r.maxRgb;
        }
    }
    if (hist)
    {
        for (int i = 0; i < HIST_BINS; i++)
            total.hist[i] = hist[i];
        total.hist[0] -= black; // the black pixels counted in bin 0
    }
    update_peak_state(p->peak, total);
}

/**
    \fn finishFrame
    \brief toneMap() from the peak values up to the FrameParams of the 3D LUT, which the GPU evaluates per pixel
*/
bool Core::finishFrame(MapParams *out)
{
    if (!p->inFrame)
        return false;
    p->inFrame = false;
    const uint32_t method = p->method, gamutMode = p->gamutMode;
    const float film = p->film;
    const bool detect = p->detect;
    ColorSpace &src = p->src, &dst = p->dst;
    FrameParams &fp = p->fp;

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

    // Tone mapping parameters (pl_shader_color_map_ex)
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
    gamut.input_gamut = p->src_space;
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
    fp.lms2rgb_out = lms2rgb;
    fp.fast_mat = mat3_mul(ipt_lms2rgb(dst.primaries), ipt_rgb2lms(src.primaries));
    fp.rgb2lms = ipt_rgb2lms(p->src_space);
    fp.lms2rgb_src = ipt_lms2rgb(p->src_space);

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
            p->gamutSerial++;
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

    // Hand over the mapping
    memset(out, 0, sizeof(*out));
    out->needTone = fp.need_tone_map != 0;
    out->needGamut = fp.need_gamut_map != 0;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
        {
            out->fastMat[i * 3 + j] = fp.fast_mat.m[i][j];
            out->rgb2lms[i * 3 + j] = fp.rgb2lms.m[i][j];
            out->lms2rgbSrc[i * 3 + j] = fp.lms2rgb_src.m[i][j];
            out->lms2rgbOut[i * 3 + j] = fp.lms2rgb_out.m[i][j];
        }
    out->mclip = fp.mclip;
    out->mNorm = fp.m_norm;
    out->toneMode = fp.tone_mode;
    out->linA = fp.lin_a;
    out->linB = fp.lin_b;
    out->linC = fp.lin_c;
    out->linD = fp.lin_d;
    out->inMin = fp.in_min;
    out->inMax = fp.in_max;
    out->flare = fp.flare;
    out->kneeIn = fp.knee_in;
    out->invKneeGain = fp.inv_knee_gain;
    out->film = fp.film;
    out->exposure = fp.exposure;
    out->gMinLuma = fp.g_min_luma;
    out->gMaxLuma = fp.g_max_luma;
    out->dstAInv = fp.dst_a_inv;
    out->dstB = fp.dst_b;
    memcpy(out->toneLut, fp.tone_lut, sizeof(out->toneLut));
    out->gamutLut = need_gamut_map ? p->gamutLut->data : NULL;
    out->gamutSerial = p->gamutSerial;
    return true;
}
} // namespace admVkTm
// EOF
