/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#pragma once
#include "ADM_hwAccel.h"

#ifdef USE_VULKAN
/**
 *  \class decoderFFVulkan
 *  \brief Vulkan Video decoding through FFmpeg's hwaccel, frames stay on the GPU
 */
class admVkFrameConverter;
class ADMColorScalerSimple;
class ADMImageDefault;
class decoderFFVulkan : public ADM_acceleratedDecoderFF
{
  protected:
    bool alive;
    // Output is always 8 bit YV12: converted (HDR: tone mapped) on the GPU, else downloaded and converted on the CPU
    admVkFrameConverter *converter;
    bool converterTried;
    AVFrame *converted;
    AVFrame *downloaded;
    ADMImageDefault *swImage;      // CPU fallback output
    uint16_t *swHigh;              // CPU fallback: 10/12 bit planar copy of the download
    int swHighW, swHighH;
    ADMColorScalerSimple *scaler;  // CPU fallback: 10/12 bit -> YV12, tone mapping included
    int scalerW, scalerH, scalerFmt;

    bool toYV12Gpu(AVFrame *frame, ADMImage *out);
    bool toYV12Cpu(AVFrame *frame, ADMImage *out);

  public:
    decoderFFVulkan(AVCodecContext *avctx, decoderFF *parent);
    ~decoderFFVulkan();

    virtual bool uncompress(ADMCompressedImage *in, ADMImage *out);
    virtual const char *getName(void)
    {
        return "Vulkan";
    }
    virtual bool isAlive(void)
    {
        return alive;
    }
};
#endif
// EOF
