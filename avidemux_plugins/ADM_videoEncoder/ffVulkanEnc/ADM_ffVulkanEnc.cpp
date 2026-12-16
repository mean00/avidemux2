/***************************************************************************
    \file ADM_ffVulkanEnc.cpp
    \brief Vulkan Video hardware encoders through libavcodec (h264_vulkan, hevc_vulkan, av1_vulkan)

    The source images (8-bit YV12, system memory) are converted to NV12 and
    uploaded into a Vulkan frames context on the shared avidemux Vulkan device.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <string>
#include "ADM_default.h"
#include "ADM_ffVulkanEnc.h"
#include "ADM_coreVulkan.h"
#undef ADM_MINIMAL_UI_INTERFACE // we need the full UI
#include "DIA_factory.h"

extern "C"
{
#include "libavutil/opt.h"
#include "libavutil/hwcontext.h"
}

#if 1
#define aprintf(...)                                                                                                   \
    {                                                                                                                  \
    }
#else
#define aprintf printf
#endif

#if defined(AV1_ENCODER)
#define VKENC_CODEC_ID AV_CODEC_ID_AV1
#define VKENC_LAVC_NAME "av1_vulkan"
#define VKENC_TAG "[ffVulkanAV1]"
#elif defined(H265_ENCODER)
#define VKENC_CODEC_ID AV_CODEC_ID_HEVC
#define VKENC_LAVC_NAME "hevc_vulkan"
#define VKENC_TAG "[ffVulkanHEVC]"
#else
#define VKENC_CODEC_ID AV_CODEC_ID_H264
#define VKENC_LAVC_NAME "h264_vulkan"
#define VKENC_TAG "[ffVulkanH264]"
#endif

#define CLEARTEXT(x)                                                                                                   \
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};                                                                          \
    av_make_error_string(buf, AV_ERROR_MAX_STRING_SIZE, x);

ffvulkanenc_encoder VulkanEncSettings = VKENC_CONF_DEFAULT;

static const char *tuneNames[] = {"default", "hq", "ll", "ull", "lossless"};
static const char *usageNames[] = {"default", "transcode", "stream", "record", "conference"};
static const char *contentNames[] = {"default", "camera", "desktop", "rendered"};
#define NB_NAMES(x) (sizeof(x) / sizeof(x[0]))

/**
    \fn ctor
*/
ADM_ffVulkanEncoder::ADM_ffVulkanEncoder(ADM_coreVideoFilter *src, bool globalHeader)
    : ADM_coreVideoEncoderFFmpeg(src, NULL, globalHeader)
{
    ADM_info(VKENC_TAG " Creating.\n");
    swFrame = NULL;
    hwFrame = NULL;
    gpuFeed = NULL;
    sceneCut = NULL;
    stats = NULL;
    nbGpu = nbCpu = 0;
}

/**
    \fn dtor
*/
ADM_ffVulkanEncoder::~ADM_ffVulkanEncoder()
{
    ADM_info(VKENC_TAG " Destroying.\n");
    if (nbGpu || nbCpu)
        ADM_info(VKENC_TAG " Pictures fed from the GPU: %u, from the CPU: %u\n", nbGpu, nbCpu);
    if (sceneCut)
        ADM_info(VKENC_TAG " IDRs forced on scene cuts: %u\n", sceneCut->nbForced());
    delete sceneCut;
    sceneCut = NULL;
    delete stats;
    stats = NULL;
    admVulkan::destroyEncodePrep(gpuFeed);
    gpuFeed = NULL;
    if (swFrame)
        av_frame_free(&swFrame);
    if (hwFrame)
        av_frame_free(&hwFrame);
}

/**
    \fn getFourcc
*/
const char *ADM_ffVulkanEncoder::getFourcc(void)
{
#if defined(AV1_ENCODER)
    return "av01";
#elif defined(H265_ENCODER)
    return "HEVC";
#else
    return "H264";
#endif
}

/**
    \fn configureContext
    \brief pre-open: frames context on the shared device + options
*/
bool ADM_ffVulkanEncoder::configureContext(void)
{
    ffvulkanenc_encoder *cfg = &VulkanEncSettings;
    if (!admVulkan::init())
    {
        ADM_error(VKENC_TAG " No Vulkan device\n");
        return false;
    }
    admVkEncodeCaps caps;
    if (admVulkan::queryEncodeCaps(VKENC_CODEC_ID, &caps) && caps.valid)
    {
        // Silently fix settings the device cannot do (they may come from a project or another machine)
        if (cfg->quality >= caps.maxQualityLevels)
        {
            ADM_warning(VKENC_TAG " Quality level %u not supported, using %u\n", cfg->quality,
                        caps.maxQualityLevels - 1);
            cfg->quality = caps.maxQualityLevels - 1;
        }
        if (cfg->bframes && !caps.bFrames)
        {
            ADM_warning(VKENC_TAG " B-frames not supported by the device, disabling them\n");
            cfg->bframes = 0;
        }
        bool rcOk = true;
        switch (cfg->rc_mode)
        {
        case VKENC_RC_DRIVER:
            rcOk = caps.rcDefault;
            break;
        case VKENC_RC_CQP:
            rcOk = caps.rcCQP;
            break;
        case VKENC_RC_CBR:
            rcOk = caps.rcCBR;
            break;
        case VKENC_RC_VBR:
            rcOk = caps.rcVBR;
            break;
        default:
            break;
        }
        if (!rcOk)
        {
            ADM_warning(VKENC_TAG " Rate control mode %u not supported, using auto\n", cfg->rc_mode);
            cfg->rc_mode = VKENC_RC_AUTO;
        }
        FilterInfo *fo = source->getInfo();
        if (caps.maxWidth && (fo->width > caps.maxWidth || fo->height > caps.maxHeight))
        {
            ADM_error(VKENC_TAG " %ux%u exceeds the encoder limit %ux%u\n", fo->width, fo->height, caps.maxWidth,
                      caps.maxHeight);
            return false;
        }
    }

    FilterInfo *fo = source->getInfo();
    _context->pix_fmt = AV_PIX_FMT_VULKAN;

    AVBufferRef *dev = admVulkan::getDeviceRef();
    if (!dev)
        return false;
    AVBufferRef *framesRef = av_hwframe_ctx_alloc(dev);
    av_buffer_unref(&dev);
    if (!framesRef)
    {
        ADM_error(VKENC_TAG " Cannot allocate frames context\n");
        return false;
    }
    AVHWFramesContext *fc = (AVHWFramesContext *)framesRef->data;
    fc->format = AV_PIX_FMT_VULKAN;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = fo->width;
    fc->height = fo->height;
    fc->initial_pool_size = 0; // Vulkan pools grow on demand
    // Usage: hwcontext_vulkan adds VIDEO_ENCODE_SRC and the profile independent flag by itself
    // when the device has an encode queue and video_maintenance1 (required by the encoder anyway).
    int err = av_hwframe_ctx_init(framesRef);
    if (err < 0)
    {
        CLEARTEXT(err)
        ADM_error(VKENC_TAG " Cannot initialize frames context (%d, %s)\n", err, buf);
        av_buffer_unref(&framesRef);
        return false;
    }
    _context->hw_frames_ctx = framesRef; // ownership moves to the codec context
    // Vulkan frames (decoder, Vulkan filters) go to the encoder without a round trip through system memory
    gpuFeed = admVulkan::createEncodePrep(_context->hw_frames_ctx, VKSC_THUMB_W, VKSC_THUMB_H);

    // With scene-cut detection, the GOP size is the maximum distance between two IDRs
    _context->gop_size = cfg->gopsize;
    if (cfg->scenecut && cfg->gopsize > 1)
    {
        uint32_t minGop = cfg->min_keyint < cfg->gopsize ? cfg->min_keyint : cfg->gopsize - 1;
        sceneCut = new ADM_vkEncSceneCut(cfg->scenecut, minGop, cfg->gopsize);
        stats = new vkSceneStats;
    }
    _context->refs = cfg->refs;
    _context->max_b_frames = cfg->bframes;
#if !defined(H265_ENCODER) && !defined(AV1_ENCODER)
    if (cfg->profile == VKENC_PROFILE_CONSTRAINED_BASELINE)
        _context->max_b_frames = 0;
#endif
    _context->bit_rate = 0;
    _context->rc_max_rate = 0;

    switch (cfg->rc_mode)
    {
    case VKENC_RC_DRIVER:
        av_dict_set(&_options, "rc_mode", "driver", 0);
        break;
    case VKENC_RC_CQP:
        av_dict_set(&_options, "rc_mode", "cqp", 0);
        av_dict_set_int(&_options, "qp", cfg->qp > VKENC_MAX_QP ? VKENC_MAX_QP : cfg->qp, 0);
        break;
    case VKENC_RC_CBR:
        av_dict_set(&_options, "rc_mode", "cbr", 0);
        _context->bit_rate = (int64_t)cfg->bitrate * 1000;
        _context->rc_max_rate = _context->bit_rate;
        _context->rc_buffer_size = (int)(2 * _context->bit_rate);
        break;
    case VKENC_RC_VBR:
        av_dict_set(&_options, "rc_mode", "vbr", 0);
        _context->bit_rate = (int64_t)cfg->bitrate * 1000;
        _context->rc_max_rate = (int64_t)(cfg->max_bitrate > cfg->bitrate ? cfg->max_bitrate : cfg->bitrate) * 1000;
        _context->rc_buffer_size = (int)(2 * _context->rc_max_rate);
        break;
    default: // auto
        break;
    }
    av_dict_set_int(&_options, "quality", cfg->quality, 0);
    if (cfg->tune < NB_NAMES(tuneNames))
        av_dict_set(&_options, "tune", tuneNames[cfg->tune], 0);
    if (cfg->usage < NB_NAMES(usageNames))
        av_dict_set(&_options, "usage", usageNames[cfg->usage], 0);
    if (cfg->content < NB_NAMES(contentNames))
        av_dict_set(&_options, "content", contentNames[cfg->content], 0);

#if defined(AV1_ENCODER)
    if (cfg->profile == VKENC_PROFILE_MAIN)
        av_dict_set(&_options, "profile", "main", 0);
#elif defined(H265_ENCODER)
    if (cfg->profile == VKENC_PROFILE_MAIN)
        av_dict_set(&_options, "profile", "main", 0);
#else
    switch (cfg->profile)
    {
    case VKENC_PROFILE_CONSTRAINED_BASELINE:
        av_dict_set(&_options, "profile", "constrained_baseline", 0);
        break;
    case VKENC_PROFILE_MAIN:
        av_dict_set(&_options, "profile", "main", 0);
        break;
    case VKENC_PROFILE_HIGH:
        av_dict_set(&_options, "profile", "high", 0);
        break;
    default:
        break;
    }
    // CAVLC is the only option in constrained baseline
    av_dict_set(&_options, "coder",
                (cfg->cabac && cfg->profile != VKENC_PROFILE_CONSTRAINED_BASELINE) ? "cabac" : "vlc", 0);
#endif

    {
        AVDictionaryEntry *t = NULL;
        std::string s;
        while ((t = av_dict_get(_options, "", t, AV_DICT_IGNORE_SUFFIX)))
        {
            if (s.size())
                s += ", ";
            s += std::string(t->key) + "=" + t->value;
        }
        ADM_info(VKENC_TAG " Options: %s ; bit_rate=%" PRId64 " max_rate=%" PRId64
                           " gop=%d refs=%d bframes=%d scenecut=%u min_gop=%u gpu_feed=%d\n",
                 s.c_str(), (int64_t)_context->bit_rate, (int64_t)_context->rc_max_rate, _context->gop_size,
                 _context->refs, _context->max_b_frames, sceneCut ? cfg->scenecut : 0,
                 sceneCut ? cfg->min_keyint : 0, gpuFeed ? 1 : 0);
    }

    swFrame = av_frame_alloc();
    hwFrame = av_frame_alloc();
    if (!swFrame || !hwFrame)
        return false;
    swFrame->width = fo->width;
    swFrame->height = fo->height;
    swFrame->format = AV_PIX_FMT_NV12;
    err = av_frame_get_buffer(swFrame, 64);
    if (err < 0)
    {
        CLEARTEXT(err)
        ADM_error(VKENC_TAG " Cannot allocate the upload frame (%d, %s)\n", err, buf);
        return false;
    }
    encoderDelay = _context->max_b_frames ? fo->frameIncrement * 2 : 0;
    return true;
}

/**
    \fn setup
*/
bool ADM_ffVulkanEncoder::setup(void)
{
    if (false == ADM_coreVideoEncoderFFmpeg::setupByName(VKENC_LAVC_NAME))
    {
        ADM_warning(VKENC_TAG " Setup failed\n");
        return false;
    }
    ADM_info(VKENC_TAG " Setup ok on %s\n", admVulkan::getDeviceName());
    return true;
}

/**
    \fn feedCpu
    \brief Software path: (download), convert to NV12, upload into hwFrame. Scene statistics on the CPU.
*/
bool ADM_ffVulkanEncoder::feedCpu(void)
{
    if (image->refType != ADM_HW_NONE && !image->hwDownloadFromRef())
    {
        ADM_warning(VKENC_TAG " Cannot download the picture\n");
        return false;
    }
    if (sceneCut)
    {
        if (ADM_vkEncSceneCut::buildStats(image, stats))
            hwFrame->pict_type = sceneCut->isCut(stats) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        else
            sceneCut->skip();
    }
    if (av_frame_make_writable(swFrame) < 0)
        return false;
    image->convertToNV12(swFrame->data[0], swFrame->data[1], swFrame->linesize[0], swFrame->linesize[1]);
    int err = av_hwframe_transfer_data(hwFrame, swFrame, 0);
    if (err < 0)
    {
        CLEARTEXT(err)
        ADM_warning(VKENC_TAG " Upload failed (%d, %s)\n", err, buf);
        return false;
    }
    hwFrame->color_range = image->_range == ADM_COL_RANGE_JPEG ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    nbCpu++;
    return true;
}

/**
    \fn preEncode
    \brief Get the next picture into a Vulkan frame of the encoder, decide whether it starts a new scene
*/
bool ADM_ffVulkanEncoder::preEncode(void)
{
    uint32_t nb;
    if (false == source->getNextFrame(&nb, image))
    {
        ADM_warning(VKENC_TAG " Cannot get next image\n");
        return false;
    }
    FilterInfo *fo = source->getInfo();
    if (fo->width != image->_width || fo->height != image->_height)
    {
        ADM_error(VKENC_TAG " Input picture size mismatch: expected %d x %d, got %d x %d\n", fo->width, fo->height,
                  image->_width, image->_height);
        return false;
    }

    av_frame_unref(hwFrame); // also clears pict_type
    int err = av_hwframe_get_buffer(_context->hw_frames_ctx, hwFrame, 0);
    if (err < 0)
    {
        CLEARTEXT(err)
        ADM_warning(VKENC_TAG " Cannot get a hw frame (%d, %s)\n", err, buf);
        return false;
    }
    // A Vulkan frame (decoder without filters, Vulkan filters) is converted in place on the GPU
    bool fed = false;
    if (gpuFeed && image->refType == ADM_HW_VULKAN &&
        admVulkan::prepareEncodeFrame(gpuFeed, image, hwFrame, stats ? stats->thumb : NULL,
                                      stats ? stats->hist : NULL))
    {
        if (!nbGpu)
            ADM_info(VKENC_TAG " Pictures are fed from the GPU\n");
        nbGpu++;
        if (sceneCut)
            hwFrame->pict_type = sceneCut->isCut(stats) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        fed = true;
    }
    if (!fed && !feedCpu())
        return false;

    uint64_t p = image->Pts;
    queueOfDts.push_back(p);
    aprintf("Incoming frame PTS=%" PRIu64 ", delay=%" PRIu64 "\n", p, getEncoderDelay());
    p += getEncoderDelay();
    hwFrame->pts = timingToLav(p);

    ADM_timeMapping map; // Store real PTS <-> lav value mapping
    map.realTS = p;
    map.internalTS = hwFrame->pts;
    mapper.push_back(map);
    return true;
}

/**
    \fn encode
*/
bool ADM_ffVulkanEncoder::encode(ADMBitstream *out)
{
    int sz;
again:
    sz = 0;
    if (false == preEncode()) // flush the frames delayed by B-frames / async depth
    {
        sz = encodeWrapper(NULL, out);
        if (sz <= 0)
        {
            if (sz < 0)
                ADM_info(VKENC_TAG " Error %d encoding video\n", sz);
            return false;
        }
        ADM_info(VKENC_TAG " Popping delayed frames (%d)\n", sz);
        goto link;
    }
    sz = encodeWrapper(hwFrame, out);
    if (sz < 0)
    {
        CLEARTEXT(sz)
        ADM_warning(VKENC_TAG " Error %d (%s) encoding video\n", sz, buf);
        return false;
    }
    if (sz == 0) // no packet yet (pipeline filling)
        goto again;
link:
    return postEncode(out, sz);
}

/**
    \fn ffVulkanEncConfigure
    \brief Configuration dialog, options the device does not support are greyed out
*/
bool ffVulkanEncConfigure(void)
{
    ffvulkanenc_encoder *conf = &VulkanEncSettings;
    admVkEncodeCaps caps;
    memset(&caps, 0, sizeof(caps));
    bool haveCaps = admVulkan::init() && admVulkan::queryEncodeCaps(VKENC_CODEC_ID, &caps) && caps.valid;
    std::string devName = admVulkan::isOperational() ? admVulkan::getDeviceName() : "?";

#define PX(x) &(conf->x)
#define MZ(x) (sizeof(x) / sizeof(diaMenuEntry))

    // Rate control menu: only what the device advertises (auto is always there)
    diaMenuEntry meRcAll[] = {
        {VKENC_RC_AUTO, QT_TRANSLATE_NOOP("ffvulkanenc", "Automatic"), NULL},
        {VKENC_RC_DRIVER, QT_TRANSLATE_NOOP("ffvulkanenc", "Driver default"), NULL},
        {VKENC_RC_CQP, QT_TRANSLATE_NOOP("ffvulkanenc", "Constant QP"), NULL},
        {VKENC_RC_CBR, QT_TRANSLATE_NOOP("ffvulkanenc", "Constant bitrate"), NULL},
        {VKENC_RC_VBR, QT_TRANSLATE_NOOP("ffvulkanenc", "Variable bitrate"), NULL}};
    bool rcAllowed[5] = {true, !haveCaps || caps.rcDefault, !haveCaps || caps.rcCQP, !haveCaps || caps.rcCBR,
                         !haveCaps || caps.rcVBR};
    diaMenuEntry meRc[5];
    int nbRc = 0;
    for (int i = 0; i < 5; i++)
        if (rcAllowed[i])
            meRc[nbRc++] = meRcAll[i];
    if (conf->rc_mode > VKENC_RC_VBR || !rcAllowed[conf->rc_mode])
        conf->rc_mode = VKENC_RC_AUTO;

    diaMenuEntry meTune[] = {{VKENC_TUNE_DEFAULT, QT_TRANSLATE_NOOP("ffvulkanenc", "Default"), NULL},
                             {VKENC_TUNE_HQ, QT_TRANSLATE_NOOP("ffvulkanenc", "High quality"), NULL},
                             {VKENC_TUNE_LL, QT_TRANSLATE_NOOP("ffvulkanenc", "Low latency"), NULL},
                             {VKENC_TUNE_ULL, QT_TRANSLATE_NOOP("ffvulkanenc", "Ultra low latency"), NULL},
                             {VKENC_TUNE_LOSSLESS, QT_TRANSLATE_NOOP("ffvulkanenc", "Lossless"), NULL}};
    diaMenuEntry meUsage[] = {{VKENC_USAGE_DEFAULT, QT_TRANSLATE_NOOP("ffvulkanenc", "Default"), NULL},
                              {VKENC_USAGE_TRANSCODE, QT_TRANSLATE_NOOP("ffvulkanenc", "Transcoding"), NULL},
                              {VKENC_USAGE_STREAM, QT_TRANSLATE_NOOP("ffvulkanenc", "Streaming"), NULL},
                              {VKENC_USAGE_RECORD, QT_TRANSLATE_NOOP("ffvulkanenc", "Recording"), NULL},
                              {VKENC_USAGE_CONFERENCE, QT_TRANSLATE_NOOP("ffvulkanenc", "Conferencing"), NULL}};
    diaMenuEntry meContent[] = {{VKENC_CONTENT_DEFAULT, QT_TRANSLATE_NOOP("ffvulkanenc", "Default"), NULL},
                                {VKENC_CONTENT_CAMERA, QT_TRANSLATE_NOOP("ffvulkanenc", "Camera"), NULL},
                                {VKENC_CONTENT_DESKTOP, QT_TRANSLATE_NOOP("ffvulkanenc", "Desktop"), NULL},
                                {VKENC_CONTENT_RENDERED, QT_TRANSLATE_NOOP("ffvulkanenc", "Rendered"), NULL}};
#if defined(AV1_ENCODER) || defined(H265_ENCODER)
    diaMenuEntry meProfile[] = {{VKENC_PROFILE_AUTO, QT_TRANSLATE_NOOP("ffvulkanenc", "Automatic"), NULL},
                                {VKENC_PROFILE_MAIN, QT_TRANSLATE_NOOP("ffvulkanenc", "Main"), NULL}};
#else
    diaMenuEntry meProfile[] = {
        {VKENC_PROFILE_AUTO, QT_TRANSLATE_NOOP("ffvulkanenc", "Automatic"), NULL},
        {VKENC_PROFILE_CONSTRAINED_BASELINE, QT_TRANSLATE_NOOP("ffvulkanenc", "Constrained baseline"), NULL},
        {VKENC_PROFILE_MAIN, QT_TRANSLATE_NOOP("ffvulkanenc", "Main"), NULL},
        {VKENC_PROFILE_HIGH, QT_TRANSLATE_NOOP("ffvulkanenc", "High"), NULL}};
#endif

    uint32_t maxQuality = (haveCaps && caps.maxQualityLevels) ? caps.maxQualityLevels - 1 : 7;
    if (conf->quality > maxQuality)
        conf->quality = maxQuality;
    if (haveCaps && !caps.bFrames)
        conf->bframes = 0;

    diaElemMenu rcMode(PX(rc_mode), QT_TRANSLATE_NOOP("ffvulkanenc", "Rate control:"), nbRc, meRc);
    diaElemUInteger qp(PX(qp), QT_TRANSLATE_NOOP("ffvulkanenc", "Quantizer:"), 0, VKENC_MAX_QP);
    diaElemUInteger bitrate(PX(bitrate), QT_TRANSLATE_NOOP("ffvulkanenc", "Bitrate (kbps):"), 1, 500000);
    diaElemUInteger maxBitrate(PX(max_bitrate), QT_TRANSLATE_NOOP("ffvulkanenc", "Max bitrate (kbps):"), 1, 500000);

    diaElemUInteger quality(PX(quality), QT_TRANSLATE_NOOP("ffvulkanenc", "Quality level (higher is slower):"), 0,
                            maxQuality);
    diaElemMenu tune(PX(tune), QT_TRANSLATE_NOOP("ffvulkanenc", "Tuning:"), MZ(meTune), meTune);
    diaElemMenu usage(PX(usage), QT_TRANSLATE_NOOP("ffvulkanenc", "Usage:"), MZ(meUsage), meUsage);
    diaElemMenu content(PX(content), QT_TRANSLATE_NOOP("ffvulkanenc", "Content:"), MZ(meContent), meContent);
    diaElemMenu profile(PX(profile), QT_TRANSLATE_NOOP("ffvulkanenc", "Profile:"), MZ(meProfile), meProfile);
#if !defined(H265_ENCODER) && !defined(AV1_ENCODER)
    diaElemToggle cabac(PX(cabac), QT_TRANSLATE_NOOP("ffvulkanenc", "CABAC entropy coding"));
#endif

    diaElemUInteger gopSize(PX(gopsize), QT_TRANSLATE_NOOP("ffvulkanenc", "Maximum GOP size:"), 1, 1000);
    if (conf->scenecut > 100)
        conf->scenecut = 100;
    diaElemUInteger sceneCut(PX(scenecut), QT_TRANSLATE_NOOP("ffvulkanenc", "Scene cut sensitivity (0 = off):"), 0,
                             100);
    diaElemUInteger minGop(PX(min_keyint), QT_TRANSLATE_NOOP("ffvulkanenc", "Minimum GOP size:"), 1, 1000);
    diaElemUInteger bFrames(PX(bframes), QT_TRANSLATE_NOOP("ffvulkanenc", "Maximum consecutive B-frames:"), 0, 4);
    uint32_t maxRefs = (haveCaps && caps.maxRefs) ? caps.maxRefs : 16;
    if (conf->refs > maxRefs)
        conf->refs = maxRefs;
    diaElemUInteger refs(PX(refs), QT_TRANSLATE_NOOP("ffvulkanenc", "Reference frames (0 = driver default):"), 0,
                         maxRefs);

    diaElemReadOnlyText device(devName.c_str(), QT_TRANSLATE_NOOP("ffvulkanenc", "Device:"));

    diaElemFrame rateControl(QT_TRANSLATE_NOOP("ffvulkanenc", "Rate Control"));
    rateControl.swallow(&rcMode);
    rateControl.swallow(&qp);
    rateControl.swallow(&bitrate);
    rateControl.swallow(&maxBitrate);
    for (int i = 0; i < nbRc; i++)
    {
        switch (meRc[i].val)
        {
        case VKENC_RC_CQP:
            rcMode.link(meRc + i, 1, &qp);
            break;
        case VKENC_RC_CBR:
            rcMode.link(meRc + i, 1, &bitrate);
            break;
        case VKENC_RC_VBR:
            rcMode.link(meRc + i, 1, &bitrate);
            rcMode.link(meRc + i, 1, &maxBitrate);
            break;
        default:
            break;
        }
    }

    diaElemFrame encoderFrame(QT_TRANSLATE_NOOP("ffvulkanenc", "Encoder"));
    encoderFrame.swallow(&profile);
#if !defined(H265_ENCODER) && !defined(AV1_ENCODER)
    encoderFrame.swallow(&cabac);
    profile.link(meProfile + 0, 1, &cabac);
    profile.link(meProfile + 2, 1, &cabac);
    profile.link(meProfile + 3, 1, &cabac);
#endif
    encoderFrame.swallow(&quality);
    encoderFrame.swallow(&tune);
    encoderFrame.swallow(&usage);
    encoderFrame.swallow(&content);

    diaElemFrame gopFrame(QT_TRANSLATE_NOOP("ffvulkanenc", "GOP"));
    gopFrame.swallow(&gopSize);
    gopFrame.swallow(&sceneCut);
    gopFrame.swallow(&minGop);
    gopFrame.swallow(&bFrames);
    gopFrame.swallow(&refs);

#define NB_ELEM(x) (sizeof(x) / sizeof(diaElem *))
    diaElem *basics[] = {&device, &rateControl};
    diaElemTabs tabBasic(QT_TRANSLATE_NOOP("ffvulkanenc", "Rate Control"), NB_ELEM(basics), basics);
    diaElem *encoder[] = {&encoderFrame};
    diaElemTabs tabEncoder(QT_TRANSLATE_NOOP("ffvulkanenc", "Encoder"), NB_ELEM(encoder), encoder);
    diaElem *gop[] = {&gopFrame};
    diaElemTabs tabGop(QT_TRANSLATE_NOOP("ffvulkanenc", "GOP"), NB_ELEM(gop), gop);
    diaElemTabs *tabs[] = {&tabBasic, &tabEncoder, &tabGop};

    void *cookie = diaFactoryRunTabsPrepare(
#if defined(AV1_ENCODER)
        QT_TRANSLATE_NOOP("ffvulkanenc", "Vulkan AV1 configuration"),
#elif defined(H265_ENCODER)
        QT_TRANSLATE_NOOP("ffvulkanenc", "Vulkan HEVC configuration"),
#else
        QT_TRANSLATE_NOOP("ffvulkanenc", "Vulkan H.264 configuration"),
#endif
        3, tabs);
    quality.enable(maxQuality > 0);
    bFrames.enable(!haveCaps || caps.bFrames);
    return diaFactoryRunTabsFinish(cookie);
}
// EOF
