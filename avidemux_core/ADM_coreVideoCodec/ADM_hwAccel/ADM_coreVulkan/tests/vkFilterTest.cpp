/***************************************************************************
    \file vkFilterTest.cpp
    \brief Self test of admVkComputeFilter (not installed)

    Runs the template shader (src/shaders/filter_template.comp) through every
    input path of the backend and checks the results:
      - software YV12 input, even and odd sizes: copy must be bit-exact,
      - Vulkan input sampled in place (output of a previous run), bit-exact,
      - YUV420P Vulkan frame from a foreign pool (FFmpeg upload), bit-exact,
      - NV12 Vulkan frame (not usable in place: download + upload), bit-exact,
      - bilinear resampling vs swscale bilinear on a smooth picture (PSNR),
      - the frame converter (shares the submit / barrier / buffer helpers):
        8 bit NV12 -> YUV420P must be bit-exact,
      - no Vulkan frame reference left at the end.
    Exit code: 0 all passed, 1 a check failed, 77 no usable Vulkan device (skip).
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
#include <stdio.h>
#include <stdlib.h>
#include "ADM_default.h"
#include "ADM_cpuCap.h"
#include "ADM_image.h"
#include "ADM_colorspace.h"
#include "ADM_coreVulkan.h"
#include "ADM_coreVulkanFilter.h"
#include "filter_template_comp.spv.h"

extern "C"
{
#include "libavutil/frame.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_vulkan.h"
}

static int failures = 0;

#define CHECK(cond, ...)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(cond))                                                                                                   \
        {                                                                                                              \
            printf("FAIL: " __VA_ARGS__);                                                                              \
            printf("\n");                                                                                              \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

static const ADM_PLANE planes[3] = {PLANAR_Y, PLANAR_U, PLANAR_V};

/// Noise (for exactness) or a smooth pattern (for resampling)
static void fill(ADMImage *img, bool smooth, uint32_t seed)
{
    for (int p = 0; p < 3; p++)
    {
        int w = img->GetWidth(planes[p]), h = img->GetHeight(planes[p]);
        uint8_t *d = img->GetWritePtr(planes[p]);
        int pitch = img->GetPitch(planes[p]);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                int v;
                if (smooth)
                {
                    double fx = (double)x / w, fy = (double)y / h;
                    v = (int)(128 + 90 * sin(2 * M_PI * (fx * 1.5 + p * 0.3)) * cos(2 * M_PI * fy * 1.2));
                }
                else
                {
                    seed = seed * 1664525u + 1013904223u;
                    v = seed >> 24;
                }
                d[y * pitch + x] = (uint8_t)v;
            }
    }
}

/// Number of differing samples (planes as the ADMImage holds them)
static long diff(ADMImage *a, ADMImage *b)
{
    long n = 0;
    for (int p = 0; p < 3; p++)
    {
        int w = a->GetWidth(planes[p]), h = a->GetHeight(planes[p]);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                if (a->GetReadPtr(planes[p])[y * a->GetPitch(planes[p]) + x] !=
                    b->GetReadPtr(planes[p])[y * b->GetPitch(planes[p]) + x])
                    n++;
    }
    return n;
}

static double lumaMean(ADMImage *a)
{
    double s = 0;
    for (int y = 0; y < a->_height; y++)
        for (int x = 0; x < (int)a->_width; x++)
            s += a->GetReadPtr(PLANAR_Y)[y * a->GetPitch(PLANAR_Y) + x];
    return s / ((double)a->_width * a->_height);
}

static double psnr(ADMImage *a, ADMImage *b)
{
    double se = 0;
    long n = 0;
    for (int p = 0; p < 3; p++)
    {
        int w = a->GetWidth(planes[p]), h = a->GetHeight(planes[p]);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                double d = (double)a->GetReadPtr(planes[p])[y * a->GetPitch(planes[p]) + x] -
                           (double)b->GetReadPtr(planes[p])[y * b->GetPitch(planes[p]) + x];
                se += d * d;
                n++;
            }
    }
    if (se == 0)
        return 99;
    return 10 * log10(255. * 255. / (se / n));
}

/// Upload img into a new Vulkan frame of the shared device with the given sw_format (FFmpeg's path)
static bool makeVulkanImage(ADMImage *img, AVPixelFormat swFormat, ADMImage *out)
{
    const int w = img->_width, h = img->_height;
    AVBufferRef *dev = admVulkan::getDeviceRef();
    AVBufferRef *fr = dev ? av_hwframe_ctx_alloc(dev) : NULL;
    av_buffer_unref(&dev);
    if (!fr)
        return false;
    AVHWFramesContext *fc = (AVHWFramesContext *)fr->data;
    fc->format = AV_PIX_FMT_VULKAN;
    fc->sw_format = swFormat;
    fc->width = w;
    fc->height = h;
    AVVulkanFramesContext *vfc = (AVVulkanFramesContext *)fc->hwctx;
    vfc->usage = (VkImageUsageFlagBits)(VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (swFormat == AV_PIX_FMT_YUV420P)
        vfc->flags = (AVVkFrameFlags)(vfc->flags | AV_VK_FRAME_FLAG_DISABLE_MULTIPLANE);
    bool ok = av_hwframe_ctx_init(fr) >= 0;
    AVFrame *sw = av_frame_alloc();
    AVFrame *hw = av_frame_alloc();
    if (ok)
    {
        sw->format = swFormat;
        sw->width = w;
        sw->height = h;
        ok = av_frame_get_buffer(sw, 0) >= 0;
    }
    if (ok)
    {
        // Y
        for (int y = 0; y < h; y++)
            memcpy(sw->data[0] + y * sw->linesize[0], img->GetReadPtr(PLANAR_Y) + y * img->GetPitch(PLANAR_Y), w);
        const int cw = w / 2, ch = h / 2;
        const uint8_t *u = img->GetReadPtr(PLANAR_U), *v = img->GetReadPtr(PLANAR_V);
        const int up = img->GetPitch(PLANAR_U), vp = img->GetPitch(PLANAR_V);
        for (int y = 0; y < ch; y++)
            for (int x = 0; x < cw; x++)
            {
                if (swFormat == AV_PIX_FMT_NV12)
                {
                    sw->data[1][y * sw->linesize[1] + 2 * x] = u[y * up + x];
                    sw->data[1][y * sw->linesize[1] + 2 * x + 1] = v[y * vp + x];
                }
                else
                {
                    sw->data[1][y * sw->linesize[1] + x] = u[y * up + x];
                    sw->data[2][y * sw->linesize[2] + x] = v[y * vp + x];
                }
            }
        ok = av_hwframe_get_buffer(fr, hw, 0) >= 0 && av_hwframe_transfer_data(hw, sw, 0) >= 0;
    }
    if (ok)
        ok = admVulkan::attachFrame(out, hw);
    av_frame_free(&sw);
    av_frame_free(&hw);
    av_buffer_unref(&fr);
    return ok;
}

static void copyCase(admVkComputeFilter *f, int w, int h)
{
    ADMImageDefault src(w, h), dst(w, h), again(w, h);
    fill(&src, false, w * 31 + h);
    src.Pts = 1234;
    src._range = ADM_COL_RANGE_JPEG;

    // SW -> GPU -> SW
    CHECK(f->process(&src, &dst, NULL, true), "%dx%d: SW process", w, h);
    CHECK(dst.refType == ADM_HW_NONE, "%dx%d: wantSoftware left a hw ref", w, h);
    CHECK(diff(&src, &dst) == 0, "%dx%d: SW copy not exact (%ld)", w, h, diff(&src, &dst));
    CHECK(dst.Pts == 1234 && dst._range == ADM_COL_RANGE_JPEG, "%dx%d: frame info not copied", w, h);
    double up, gpu, down;
    f->lastTimings(&up, &gpu, &down);
    printf("  %dx%d SW: upload %.2f ms, GPU %.2f ms, download %.2f ms\n", w, h, up, gpu, down);

    // SW -> GPU (kept) -> in place -> SW
    ADMImageDefault mid(w, h);
    CHECK(f->process(&src, &mid, NULL, false), "%dx%d: process to GPU", w, h);
    CHECK(mid.refType == ADM_HW_VULKAN, "%dx%d: result is not a Vulkan ref", w, h);
    CHECK(f->process(&mid, &again, NULL, true), "%dx%d: in place process", w, h);
    CHECK(mid.refType == ADM_HW_VULKAN, "%dx%d: in place input was downloaded", w, h);
    f->lastTimings(&up, &gpu, &down);
    CHECK(up == 0, "%dx%d: in place input was uploaded", w, h);
    CHECK(diff(&src, &again) == 0, "%dx%d: in place copy not exact (%ld)", w, h, diff(&src, &again));
    mid.hwDecRefCount();

    // Foreign Vulkan frames: YUV420P (in place) and NV12 (download + upload). FFmpeg's transfer needs even sizes.
    if (!(w & 1) && !(h & 1))
    {
        const AVPixelFormat fmts[2] = {AV_PIX_FMT_YUV420P, AV_PIX_FMT_NV12};
        for (int i = 0; i < 2; i++)
        {
            ADMImageDefault vin(w, h), res(w, h);
            bool made = makeVulkanImage(&src, fmts[i], &vin);
            CHECK(made, "%dx%d: cannot make a %s Vulkan frame", w, h, i ? "NV12" : "YUV420P");
            if (!made)
                continue;
            CHECK(f->process(&vin, &res, NULL, true), "%dx%d: process %s frame", w, h, i ? "NV12" : "YUV420P");
            f->lastTimings(&up, &gpu, &down);
            if (i == 0)
                CHECK(up == 0 && vin.refType == ADM_HW_VULKAN, "%dx%d: YUV420P frame not used in place", w, h);
            else
                CHECK(vin.refType == ADM_HW_NONE, "%dx%d: NV12 frame was not downloaded", w, h);
            CHECK(diff(&src, &res) == 0, "%dx%d: %s copy not exact (%ld)", w, h, i ? "NV12" : "YUV420P",
                  diff(&src, &res));
            vin.hwDecRefCount();
        }
    }
}

static void resizeCase(admVkComputeFilter *f, int sw, int sh, int dw, int dh)
{
    ADMImageDefault src(sw, sh), gpu(dw, dh), ref(dw, dh);
    fill(&src, true, 0);
    CHECK(f->process(&src, &gpu, NULL, true), "resize %dx%d -> %dx%d", sw, sh, dw, dh);
    ADMColorScalerFull scaler(ADM_CS_BILINEAR, sw, sh, dw, dh, ADM_PIXFRMT_YV12, ADM_PIXFRMT_YV12);
    scaler.convertImage(&src, &ref);
    double db = psnr(&gpu, &ref);
    double ms = lumaMean(&src), mg = lumaMean(&gpu);
    printf("  resize %dx%d -> %dx%d: %.1f dB vs swscale bilinear (luma mean %.2f -> %.2f)\n", sw, sh, dw, dh, db, ms,
           mg);
    CHECK(fabs(ms - mg) < 2, "resize %dx%d -> %dx%d: luma mean %.2f vs %.2f", sw, sh, dw, dh, ms, mg);
    CHECK(db >= 40, "resize %dx%d -> %dx%d: %.1f dB", sw, sh, dw, dh, db);
}

/// Frame converter regression: 8 bit NV12 is copied exactly
static void converterCase(int w, int h)
{
    admVkFrameConverter *conv = admVulkan::createFrameConverter();
    CHECK(conv, "cannot create the frame converter");
    if (!conv)
        return;
    ADMImageDefault src(w, h), vin(w, h), res(w, h);
    fill(&src, false, 7);
    if (makeVulkanImage(&src, AV_PIX_FMT_NV12, &vin))
    {
        AVFrame *out = av_frame_alloc();
        bool tm = true;
        bool ok = admVulkan::convertFrame(conv, admVulkan::getFrame(&vin), &src, out, &tm);
        CHECK(ok && !tm, "converter %dx%d: conversion failed", w, h);
        if (ok)
        {
            CHECK(admVulkan::attachFrame(&res, out), "converter: attach");
            CHECK(res.hwDownloadFromRef(), "converter: download");
            CHECK(diff(&src, &res) == 0, "converter %dx%d: NV12 copy not exact (%ld)", w, h, diff(&src, &res));
        }
        av_frame_free(&out);
    }
    else
        CHECK(false, "converter: cannot make an NV12 frame");
    admVulkan::destroyFrameConverter(conv);
    printf("  converter %dx%d NV12 -> YUV420P checked\n", w, h);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    CpuCaps::init();
    if (!admVulkan::init() || !admVulkan::canComputeFilter())
    {
        printf("SKIP: no Vulkan device able to run compute filters\n");
        return 77;
    }
    printf("Device: %s\n", admVulkan::getDeviceName());
    {
        // The filter manager creates and destroys instances that never process a frame
        printf("Create and delete without processing\n");
        fflush(stdout);
        delete admVkComputeFilter::create(filter_template_comp, sizeof(filter_template_comp), 0, false, "unused");
        admVulkan::destroyFrameConverter(admVulkan::createFrameConverter());
    }
    {
        admVkComputeFilter *nearest =
            admVkComputeFilter::create(filter_template_comp, sizeof(filter_template_comp), 0, false, "test copy");
        admVkComputeFilter *linear =
            admVkComputeFilter::create(filter_template_comp, sizeof(filter_template_comp), 0, true, "test bilinear");
        CHECK(nearest && linear, "create");
        CHECK(!admVkComputeFilter::create(filter_template_comp, sizeof(filter_template_comp),
                                          ADM_VK_FILTER_MAX_PARAMS + 4, false, "too big"),
              "oversized parameters accepted");
        if (nearest && linear)
        {
            copyCase(nearest, 640, 360);
            copyCase(nearest, 333, 201);
            copyCase(nearest, 1920, 1080);
            resizeCase(linear, 1280, 720, 640, 360);
            resizeCase(linear, 640, 360, 1280, 720);
            resizeCase(linear, 720, 576, 1024, 576);
            converterCase(640, 360);
        }
        delete nearest;
        delete linear;
    }
    CHECK(admVulkan::liveFrameRefs() == 0, "%d Vulkan frame refs left", admVulkan::liveFrameRefs());
    admVulkan::cleanup();
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
