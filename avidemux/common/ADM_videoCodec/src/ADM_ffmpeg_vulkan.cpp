/***************************************************************************
    \file       ADM_ffmpeg_vulkan.cpp
    \brief      Vulkan Video decoder (H.264, HEVC, AV1, VP9) through FFmpeg's hwaccel

    Decoded frames stay on the GPU: they are wrapped into ADMImage hw refs
    (ADM_HW_VULKAN, see ADM_coreVulkan) and only downloaded when something
    needs the pixels in system memory.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include "ADM_cpp.h"
#include <string>
#include "ADM_default.h"

#ifdef USE_VULKAN

extern "C"
{
#include "libavcodec/avcodec.h"
#include "libavutil/hwcontext.h"
#include "libavutil/pixdesc.h"
}

#include "ADM_codec.h"
#include "ADM_ffmp43.h"
#include "ADM_hwAccel.h"
#include "ADM_image.h"
#include "ADM_colorspace.h"
#include "ADM_coreVulkan.h"
#include "prefs.h"

#include "../private_inc/ADM_ffmpeg_vulkan_internal.h"

static bool isSupportedSwFormat(AVPixelFormat f)
{
    switch (f)
    {
    case AV_PIX_FMT_YUV420P:
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUV420P10:
    case AV_PIX_FMT_YUV420P12:
        return true;
    default:
        // 4:2:2 / 4:4:4 decode would work in FFmpeg, but the display path only handles 4:2:0 for now
        return false;
    }
}

/**
    \fn ctor
*/
decoderFFVulkan::decoderFFVulkan(AVCodecContext *avctx, decoderFF *parent) : ADM_acceleratedDecoderFF(avctx, parent)
{
    alive = (avctx->hw_device_ctx != NULL);
    converter = NULL;
    converterTried = false;
    converted = NULL;
    downloaded = NULL;
    swImage = NULL;
    swHigh = NULL;
    swHighW = swHighH = 0;
    scaler = NULL;
    scalerW = scalerH = scalerFmt = 0;
    ADM_info("[Vulkan] decoder spawned (hw device ctx %p)\n", avctx->hw_device_ctx);
}

/**
    \fn dtor
    \brief Images in the cache hold their own AVFrame references
*/
decoderFFVulkan::~decoderFFVulkan()
{
    ADM_info("[Vulkan] Destroying decoder\n");
    admVulkan::destroyFrameConverter(converter);
    converter = NULL;
    av_frame_free(&converted);
    av_frame_free(&downloaded);
    delete scaler;
    scaler = NULL;
    delete swImage;
    swImage = NULL;
    delete[] swHigh;
    swHigh = NULL;
}

/**
    \fn toYV12Gpu
    \brief Convert the decoded frame into a new 8 bit YUV420P Vulkan frame (HDR: tone mapped), attach it to out
*/
bool decoderFFVulkan::toYV12Gpu(AVFrame *frame, ADMImage *out)
{
    if (!converterTried)
    {
        converterTried = true;
        converter = admVulkan::createFrameConverter();
        if (!converter)
            ADM_warning("[Vulkan] No GPU frame conversion, frames are converted to YV12 on the CPU\n");
    }
    if (!converter)
        return false;
    if (!converted)
        converted = av_frame_alloc();
    if (!converted)
        return false;
    bool toneMapped = false;
    if (!admVulkan::convertFrame(converter, frame, out, converted, &toneMapped))
        return false;
    bool ok = admVulkan::attachFrame(out, converted);
    av_frame_unref(converted); // the image holds its own reference
    if (!ok)
        return false;
    out->_pixfrmt = ADM_PIXFRMT_YV12;
    if (toneMapped) // same tags as the software tone mapper
    {
        out->_range = ADM_COL_RANGE_MPEG;
        out->_colorPrim = ADM_COL_PRI_BT709;
        out->_colorTrc = ADM_COL_TRC_BT709;
        out->_colorSpace = ADM_COL_SPC_BT709;
        out->_chromaLoc = ADM_CHROMA_LOC_LEFT;
        out->_hdrInfo = ADM_HDR_Info();
    }
    return true;
}

/**
    \fn toYV12Cpu
    \brief Fallback: download, then convert to YV12 with the software tone mapper (ADMColorScalerSimple)
*/
bool decoderFFVulkan::toYV12Cpu(AVFrame *frame, ADMImage *out)
{
    if (!downloaded)
        downloaded = av_frame_alloc();
    if (!downloaded)
        return false;
    av_frame_unref(downloaded);
    if (av_hwframe_transfer_data(downloaded, frame, 0) < 0)
    {
        ADM_warning("[Vulkan] Cannot download the decoded frame\n");
        return false;
    }
    const int w = frame->width, h = frame->height;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    int bits;
    switch (downloaded->format)
    {
    case AV_PIX_FMT_NV12:
        bits = 8;
        break;
    case AV_PIX_FMT_P010:
        bits = 10;
        break;
    case AV_PIX_FMT_P012:
        bits = 12;
        break;
    default:
        ADM_warning("[Vulkan] Unsupported download format %s\n",
                    av_get_pix_fmt_name((AVPixelFormat)downloaded->format));
        av_frame_unref(downloaded);
        return false;
    }
    if (swImage && (swImage->_width != (uint32_t)w || swImage->_height != (uint32_t)h))
    {
        delete swImage;
        swImage = NULL;
    }
    if (!swImage)
        swImage = new ADMImageDefault(w, h);
    swImage->copyInfo(out); // colour tags of the source
    swImage->_pixfrmt = ADM_PIXFRMT_YV12;
    uint8_t *dst[3];
    int dstPitch[3];
    swImage->GetWritePlanes(dst);
    swImage->GetPitches(dstPitch);

    if (bits == 8)
    {
        for (int y = 0; y < h; y++)
            memcpy(dst[0] + y * dstPitch[0], downloaded->data[0] + y * downloaded->linesize[0], w);
        for (int y = 0; y < ch; y++)
        {
            const uint8_t *uv = downloaded->data[1] + y * downloaded->linesize[1];
            uint8_t *u = dst[1] + y * dstPitch[1], *v = dst[2] + y * dstPitch[2];
            for (int x = 0; x < cw; x++)
            {
                u[x] = uv[2 * x];
                v[x] = uv[2 * x + 1];
            }
        }
    }
    else
    {
        // Planar 10/12 bit, the layout of software decoding, so that the tone mapper takes its native path
        if (swHighW != w || swHighH != h)
        {
            delete[] swHigh;
            swHigh = new uint16_t[(size_t)w * h + 2 * (size_t)cw * ch];
            swHighW = w;
            swHighH = h;
        }
        uint16_t *py = swHigh, *pu = swHigh + (size_t)w * h, *pv = pu + (size_t)cw * ch;
        const int shift = 16 - bits;
        for (int y = 0; y < h; y++)
        {
            const uint16_t *s = (const uint16_t *)(downloaded->data[0] + y * downloaded->linesize[0]);
            for (int x = 0; x < w; x++)
                py[y * w + x] = s[x] >> shift;
        }
        for (int y = 0; y < ch; y++)
        {
            const uint16_t *s = (const uint16_t *)(downloaded->data[1] + y * downloaded->linesize[1]);
            for (int x = 0; x < cw; x++)
            {
                pu[y * cw + x] = s[2 * x] >> shift;
                pv[y * cw + x] = s[2 * x + 1] >> shift;
            }
        }
        const ADM_pixelFormat fmt = bits == 10 ? ADM_PIXFRMT_YUV420_10BITS : ADM_PIXFRMT_YUV420_12BITS;
        ADMImageRefWrittable src(w, h);
        src.copyInfo(out);
        src._pixfrmt = fmt;
        src._planes[0] = (uint8_t *)py;
        src._planes[1] = (uint8_t *)pu;
        src._planes[2] = (uint8_t *)pv;
        src._planeStride[0] = w * 2;
        src._planeStride[1] = cw * 2;
        src._planeStride[2] = cw * 2;
        if (scaler && (scalerW != w || scalerH != h || scalerFmt != (int)fmt))
        {
            delete scaler;
            scaler = NULL;
        }
        if (!scaler)
        {
            scaler = new ADMColorScalerSimple(w, h, fmt, ADM_PIXFRMT_YV12);
            scalerW = w;
            scalerH = h;
            scalerFmt = (int)fmt;
        }
        if (!scaler->convertImage(&src, swImage)) // sets the SDR tags when tone mapped
        {
            av_frame_unref(downloaded);
            return false;
        }
    }
    av_frame_unref(downloaded);

    // Hand over a plain software YV12 image
    int count = 0;
    while (out->refType != ADM_HW_NONE && count < 32)
    {
        out->hwDecRefCount();
        count++;
    }
    uint64_t pts = out->Pts;
    uint32_t flags = out->flags;
    if (out->isRef())
    {
        ADMImageRef *ref = out->castToRef();
        uint8_t *src[3];
        int pitch[3];
        swImage->GetReadPlanes(src);
        swImage->GetPitches(pitch);
        for (int i = 0; i < 3; i++)
        {
            ref->_planes[i] = src[i];
            ref->_planeStride[i] = pitch[i];
        }
        out->copyInfo(swImage);
    }
    else
    {
        out->duplicate(swImage);
    }
    out->Pts = pts;
    out->flags = flags;
    out->_pixfrmt = ADM_PIXFRMT_YV12;
    return true;
}

/**
    \fn uncompress
*/
bool decoderFFVulkan::uncompress(ADMCompressedImage *in, ADMImage *out)
{
    if (!_parent->getDrainingState() && !in->dataLength) // Null frame, silently skipped
    {
        out->_noPicture = 1;
        out->Pts = ADM_COMPRESSED_NO_PTS;
        ADM_info("[Vulkan] Nothing to decode -> no picture\n");
        return true;
    }

    out->Pts = in->demuxerPts;

    AVFrame *frame = _parent->getFramePointer();
    ADM_assert(frame);

    int ret = 0;
    if (_parent->getDrainingState())
    {
        _parent->sendPacket(NULL); // resubmit pending packets, then signal end of stream
    }
    else if (!handover)
    {
        // Packets refused with EAGAIN are kept and resubmitted by the parent
        ret = _parent->sendPacket(in);
        if (ret == AVERROR_UNKNOWN)
        {
            ADM_warning("[Vulkan] Unknown error from avcodec_send_packet, bailing out.\n");
            alive = false;
            return false;
        }
    }
    else
    {
        handover = false;
    }
    alive = true;

    ret = _parent->receiveFrame(frame);
    if (!_parent->decodeErrorHandler(ret))
        return false;

    if (frame->pict_type == AV_PICTURE_TYPE_NONE)
    {
        out->_noPicture = true;
        out->Pts = in->demuxerPts;
        ADM_info("[Vulkan] No picture\n");
        return false;
    }

    if (frame->format != AV_PIX_FMT_VULKAN)
    {
        // FFmpeg fell back to software internally, let the parent reopen in software
        ADM_warning("[Vulkan] No hw image in the AVFrame\n");
        av_frame_unref(frame);
        alive = false;
        return false;
    }

    if (_context->codec_id != AV_CODEC_ID_AV1)
        out->Pts = frame->pts;
    out->flags = admFrameTypeFromLav(frame);
    _parent->cloneColorInfo(frame, out); // the conversion reads the colour / HDR tags from out
    // What was decoded, before the conversion to YV12 (HDR detection, properties)
    bool swap = false;
    out->_srcPixfrmt = _parent->admPixFrmtFromLav(_context->sw_pix_fmt, &swap);
    out->_srcColorSpace = out->_colorSpace;

    // Hand over 8 bit YV12: converted on the GPU when possible, else on the CPU
    bool ok = toYV12Gpu(frame, out);
    if (!ok)
        ok = toYV12Cpu(frame, out);
    av_frame_unref(frame);
    if (!ok)
    {
        ADM_warning("[Vulkan] Cannot convert the decoded frame\n");
        return false;
    }
    return true;
}

/**
    \class ADM_hwAccelEntryVulkan
*/
class ADM_hwAccelEntryVulkan : public ADM_hwAccelEntry
{
  public:
    ADM_hwAccelEntryVulkan()
    {
        name = "Vulkan";
    }
    virtual bool canSupportThis(struct AVCodecContext *avctx, const enum AVPixelFormat *fmt,
                                enum AVPixelFormat &outputFormat);
    virtual ADM_acceleratedDecoderFF *spawn(struct AVCodecContext *avctx, const enum AVPixelFormat *fmt);
    virtual ~ADM_hwAccelEntryVulkan() {};
};

/**
    \fn canSupportThis
*/
bool ADM_hwAccelEntryVulkan::canSupportThis(struct AVCodecContext *avctx, const enum AVPixelFormat *fmt,
                                            enum AVPixelFormat &outputFormat)
{
    bool enabled = false;
    prefs->get(FEATURES_VULKAN, &enabled);
    if (!enabled)
    {
        ADM_info("[Vulkan] decoding not enabled\n");
        return false;
    }
    bool found = false;
    for (int i = 0; fmt[i] != AV_PIX_FMT_NONE; i++)
    {
        if (fmt[i] == AV_PIX_FMT_VULKAN)
        {
            found = true;
            break;
        }
    }
    if (!found)
        return false;

    switch (avctx->codec_id)
    {
    case AV_CODEC_ID_H264:
    case AV_CODEC_ID_HEVC:
    case AV_CODEC_ID_AV1:
    case AV_CODEC_ID_VP9:
        break;
    default:
        return false;
    }
    if (!admVulkan::init() || !admVulkan::canDecode(avctx->codec_id))
    {
        ADM_info("[Vulkan] %s decoding not supported by the device\n", avcodec_get_name(avctx->codec_id));
        return false;
    }
    if (!isSupportedSwFormat(avctx->sw_pix_fmt))
    {
        ADM_info("[Vulkan] Unsupported sw pixel format %s\n", av_get_pix_fmt_name(avctx->sw_pix_fmt));
        return false;
    }
    // Like VDPAU: the level is a throughput limit, and libavcodec compares HEVC levels in a different
    // unit (30 x level vs 10 x level), which would refuse nearly every HEVC stream.
    avctx->hwaccel_flags |= AV_HWACCEL_FLAG_IGNORE_LEVEL;
    std::string why;
    if (!admVulkan::checkDecode(avctx, why))
    {
        ADM_info("[Vulkan] %s %s %dx%d cannot be decoded on %s: %s\n", avcodec_get_name(avctx->codec_id),
                 av_get_pix_fmt_name(avctx->sw_pix_fmt), avctx->coded_width, avctx->coded_height,
                 admVulkan::getDeviceName(), why.c_str());
        return false;
    }
    if (!avctx->hw_device_ctx)
    {
        // Must be set before get_format returns, FFmpeg builds the frames context from it
        avctx->hw_device_ctx = admVulkan::getDeviceRef();
        if (!avctx->hw_device_ctx)
            return false;
    }
    outputFormat = AV_PIX_FMT_VULKAN;
    ADM_info("[Vulkan] %s %s %dx%d can be decoded on %s\n", avcodec_get_name(avctx->codec_id),
             av_get_pix_fmt_name(avctx->sw_pix_fmt), avctx->coded_width, avctx->coded_height,
             admVulkan::getDeviceName());
    return true;
}

/**
    \fn spawn
*/
ADM_acceleratedDecoderFF *ADM_hwAccelEntryVulkan::spawn(struct AVCodecContext *avctx, const enum AVPixelFormat *fmt)
{
    (void)fmt;
    decoderFF *ff = (decoderFF *)avctx->opaque;
    ADM_assert(ff);
    return new decoderFFVulkan(avctx, ff);
}

static ADM_hwAccelEntryVulkan vulkanEntry;

/**
    \fn vulkanProbe
    \brief True if a Vulkan device exists that can decode at least one supported codec
*/
bool vulkanProbe(void)
{
    if (!admCoreCodecSupports(ADM_CORE_CODEC_FEATURE_VULKAN))
    {
        ADM_info("[Vulkan] libavutil was built without Vulkan\n");
        return false;
    }
    if (!admVulkan::init())
        return false;
    static const AVCodecID ids[] = {AV_CODEC_ID_H264, AV_CODEC_ID_HEVC, AV_CODEC_ID_AV1, AV_CODEC_ID_VP9};
    bool any = false;
    for (int i = 0; i < 4; i++)
    {
        bool ok = admVulkan::canDecode(ids[i]);
        ADM_info("[Vulkan] %s decoding: %s\n", avcodec_get_name(ids[i]), ok ? "yes" : "no");
        any |= ok;
    }
    return any;
}

/**
    \fn initVulkanDecoder
*/
bool initVulkanDecoder(void)
{
    ADM_info("Registering Vulkan hw decoder\n");
    ADM_hwAccelManager::registerDecoder(&vulkanEntry);
    return true;
}
#endif
// EOF
