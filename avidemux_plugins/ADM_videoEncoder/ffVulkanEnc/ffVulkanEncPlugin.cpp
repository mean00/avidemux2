/***************************************************************************
    \file ffVulkanEncPlugin.cpp
    \brief Plugin declaration of the Vulkan Video encoders (one binary per codec)
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include "ADM_default.h"
#include "ADM_ffVulkanEnc.h"
#include "ADM_coreVideoEncoderInternal.h"
#include "ADM_coreVulkan.h"
#include "ffvulkanenc_desc.cpp"
extern "C"
{
#include "libavcodec/avcodec.h"
}
extern bool ffVulkanEncConfigure(void);
extern ffvulkanenc_encoder VulkanEncSettings;

void resetConfigurationData()
{
    ffvulkanenc_encoder defaultConf = VKENC_CONF_DEFAULT;
    memcpy(&VulkanEncSettings, &defaultConf, sizeof(ffvulkanenc_encoder));
}

/**
    \fn vkEncProbe
    \brief No window needed: works in the CLI and the job runner as well
*/
static bool vkEncProbe(void)
{
    if (!admVulkan::init())
        return false;
#if defined(AV1_ENCODER)
    int codec = AV_CODEC_ID_AV1;
#elif defined(H265_ENCODER)
    int codec = AV_CODEC_ID_HEVC;
#else
    int codec = AV_CODEC_ID_H264;
#endif
    if (admVulkan::canEncode(codec))
        return true;
    ADM_info("[Vulkan] %s encoding not available on %s (needs VK_KHR_video_encode_%s, an encode queue and "
             "VK_KHR_video_maintenance1, see the \"Video extensions\" line above)\n",
             avcodec_get_name((AVCodecID)codec), admVulkan::getDeviceName(),
             codec == AV_CODEC_ID_AV1 ? "av1" : codec == AV_CODEC_ID_HEVC ? "h265" : "h264");
    return false;
}

// The internal names end up in project scripts and job files: never rename them
ADM_DECLARE_VIDEO_ENCODER_PREAMBLE(ADM_ffVulkanEncoder);
#if defined(AV1_ENCODER)
ADM_DECLARE_VIDEO_ENCODER_MAIN_EX("ffVulkanAV1", "Vulkan AV1", "Vulkan Video hardware encoder (any vendor)",
                                  ffVulkanEncConfigure, ADM_UI_ALL, 1, 0, 0, ffvulkanenc_encoder_param,
                                  &VulkanEncSettings, NULL, NULL, vkEncProbe);
#elif defined(H265_ENCODER)
ADM_DECLARE_VIDEO_ENCODER_MAIN_EX("ffVulkanHEVC", "Vulkan HEVC", "Vulkan Video hardware encoder (any vendor)",
                                  ffVulkanEncConfigure, ADM_UI_ALL, 1, 0, 0, ffvulkanenc_encoder_param,
                                  &VulkanEncSettings, NULL, NULL, vkEncProbe);
#else
ADM_DECLARE_VIDEO_ENCODER_MAIN_EX("ffVulkanH264", "Vulkan H.264", "Vulkan Video hardware encoder (any vendor)",
                                  ffVulkanEncConfigure, ADM_UI_ALL, 1, 0, 0, ffvulkanenc_encoder_param,
                                  &VulkanEncSettings, NULL, NULL, vkEncProbe);
#endif
// EOF
