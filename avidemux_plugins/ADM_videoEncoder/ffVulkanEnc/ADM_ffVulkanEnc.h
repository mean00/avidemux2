/***************************************************************************
    \file ADM_ffVulkanEnc.h
    \brief Vulkan Video hardware encoders through libavcodec (h264_vulkan, hevc_vulkan, av1_vulkan)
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
#include "ADM_coreVideoEncoderFFmpeg.h"
#include "ffvulkanenc.h"
#include "ADM_vkEncSceneCut.h"

// Rate control
enum
{
    VKENC_RC_AUTO = 0,
    VKENC_RC_DRIVER = 1,
    VKENC_RC_CQP = 2,
    VKENC_RC_CBR = 3,
    VKENC_RC_VBR = 4
};
// Tuning, maps to VkVideoEncodeTuningModeKHR through the FFmpeg option names
enum
{
    VKENC_TUNE_DEFAULT = 0,
    VKENC_TUNE_HQ = 1,
    VKENC_TUNE_LL = 2,
    VKENC_TUNE_ULL = 3,
    VKENC_TUNE_LOSSLESS = 4
};
enum
{
    VKENC_USAGE_DEFAULT = 0,
    VKENC_USAGE_TRANSCODE = 1,
    VKENC_USAGE_STREAM = 2,
    VKENC_USAGE_RECORD = 3,
    VKENC_USAGE_CONFERENCE = 4
};
enum
{
    VKENC_CONTENT_DEFAULT = 0,
    VKENC_CONTENT_CAMERA = 1,
    VKENC_CONTENT_DESKTOP = 2,
    VKENC_CONTENT_RENDERED = 3
};
// Profiles: 0 = let the encoder decide
#if defined(AV1_ENCODER)
enum
{
    VKENC_PROFILE_AUTO = 0,
    VKENC_PROFILE_MAIN = 1
};
#define VKENC_MAX_QP 255
#define VKENC_DEFAULT_QP 110
#elif defined(H265_ENCODER)
enum
{
    VKENC_PROFILE_AUTO = 0,
    VKENC_PROFILE_MAIN = 1
    // Main10 needs a 10-bit source, encoders get 8-bit images for now
};
#define VKENC_MAX_QP 51
#define VKENC_DEFAULT_QP 24
#else
enum
{
    VKENC_PROFILE_AUTO = 0,
    VKENC_PROFILE_CONSTRAINED_BASELINE = 1,
    VKENC_PROFILE_MAIN = 2,
    VKENC_PROFILE_HIGH = 3
};
#define VKENC_MAX_QP 51
#define VKENC_DEFAULT_QP 24
#endif

#define VKENC_CONF_DEFAULT                                                                                             \
    {                                                                                                                  \
        VKENC_PROFILE_AUTO,    /* profile */                                                                           \
        VKENC_RC_CQP,          /* rc_mode */                                                                           \
        VKENC_DEFAULT_QP,      /* qp */                                                                                \
        8000,                  /* bitrate */                                                                           \
        12000,                 /* max_bitrate */                                                                       \
        0,                     /* quality */                                                                           \
        VKENC_TUNE_HQ,         /* tune */                                                                              \
        VKENC_USAGE_TRANSCODE, /* usage */                                                                             \
        VKENC_CONTENT_DEFAULT, /* content */                                                                           \
        250,                   /* gopsize */                                                                           \
        0,                     /* bframes */                                                                           \
        0,                     /* refs */                                                                              \
        40,                    /* scenecut */                                                                          \
        8,                     /* min_keyint */                                                                        \
        true                   /* cabac */                                                                             \
    }

/**
    \class ADM_ffVulkanEncoder
*/
class ADM_ffVulkanEncoder : public ADM_coreVideoEncoderFFmpeg
{
  protected:
    AVFrame *swFrame;
    AVFrame *hwFrame;
    admVkEncodePrep *gpuFeed;  ///< NULL: Vulkan frames are downloaded and uploaded again
    ADM_vkEncSceneCut *sceneCut; ///< NULL: IDRs at fixed intervals only
    vkSceneStats *stats;
    uint32_t nbGpu, nbCpu;     ///< pictures fed through each path

    bool feedCpu(void);

    virtual bool preEncode(void);
    virtual bool configureContext(void);

  public:
    ADM_ffVulkanEncoder(ADM_coreVideoFilter *src, bool globalHeader);
    virtual ~ADM_ffVulkanEncoder();

    virtual bool setup(void);
    virtual bool encode(ADMBitstream *out);
    virtual const char *getFourcc(void);
};
// EOF
