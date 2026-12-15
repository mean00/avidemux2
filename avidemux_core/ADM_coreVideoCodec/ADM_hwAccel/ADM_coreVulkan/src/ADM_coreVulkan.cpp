/***************************************************************************
    \file ADM_coreVulkan.cpp
    \brief Shared Vulkan device: lifetime and capability queries
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <set>
#include <string>
#include <vector>
#include <string.h>
#include <stdlib.h>

#include "ADM_default.h"
#include "ADM_threads.h"
#include "prefs.h"
#include "ADM_coreVulkan_internal.h"

extern "C"
{
#include "libavcodec/avcodec.h"
#include "libavutil/dict.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_vulkan.h"
#include "libavutil/log.h"
#include "libavutil/pixdesc.h"
}

namespace
{
enum
{
    VK_STATE_NOT_TRIED = 0,
    VK_STATE_OK = 1,
    VK_STATE_FAILED = -1
};

admMutex vkMutex("Vulkan device");
int vkState = VK_STATE_NOT_TRIED;
AVBufferRef *devRef = NULL;
std::set<std::string> instExt;
std::set<std::string> devExt;
admVkFuncs funcs;
admVkDevice device;
std::string deviceName;
int graphicsQF = -1;
bool presentOk = false;

AVVulkanDeviceContext *hwctx(void)
{
    if (!devRef)
        return NULL;
    AVHWDeviceContext *ctx = (AVHWDeviceContext *)devRef->data;
    return (AVVulkanDeviceContext *)ctx->hwctx;
}

bool quietCreate = false; // fallback device attempts: no warnings

void logAvError(const char *what, int err)
{
    if (quietCreate)
        return;
    char er[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_make_error_string(er, AV_ERROR_MAX_STRING_SIZE, err);
    ADM_warning("[Vulkan] %s failed: %s\n", what, er);
}

/**
    \fn createDevice
    \brief Create an FFmpeg Vulkan device, NULL on failure
*/
AVBufferRef *createDevice(const char *selection)
{
    AVDictionary *opts = NULL;
#ifdef _WIN32
    av_dict_set(&opts, "instance_extensions", "VK_KHR_surface+VK_KHR_win32_surface", 0);
#else
    // Unsupported names are dropped by FFmpeg with a warning, listing all platforms is harmless
    av_dict_set(&opts, "instance_extensions",
                "VK_KHR_surface+VK_KHR_xlib_surface+VK_KHR_xcb_surface+VK_KHR_wayland_surface", 0);
#endif
    av_dict_set(&opts, "device_extensions", "VK_KHR_swapchain", 0);
    const char *dbg = getenv("ADM_VULKAN_DEBUG");
    if (dbg && *dbg)
        av_dict_set(&opts, "debug", dbg, 0);
    const char *noMp = getenv("ADM_VULKAN_DISABLE_MULTIPLANE");
    if (noMp && *noMp)
        av_dict_set(&opts, "disable_multiplane", noMp, 0);

    AVBufferRef *ref = NULL;
    int err = av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VULKAN, selection, opts, 0);
    av_dict_free(&opts);
    if (err < 0)
    {
        logAvError("av_hwdevice_ctx_create", err);
        return NULL;
    }
    return ref;
}

int typeScore(VkPhysicalDeviceType t)
{
    switch (t)
    {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
        return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
        return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:
        return 0;
    default:
        return 1;
    }
}

/**
    \fn probePhysical
    \brief Static properties of a physical device, through the instance of an existing FFmpeg device
*/
struct physInfo
{
    std::string name;
    VkPhysicalDeviceType type;
    uint32_t apiVersion;
    bool decode, encode;
};

static bool enumPhysical(AVVulkanDeviceContext *hw, std::vector<VkPhysicalDevice> &list, std::vector<physInfo> &info)
{
    PFN_vkEnumeratePhysicalDevices enumDev =
        (PFN_vkEnumeratePhysicalDevices)hw->get_proc_addr(hw->inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties getProps =
        (PFN_vkGetPhysicalDeviceProperties)hw->get_proc_addr(hw->inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getQf = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)hw->get_proc_addr(
        hw->inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkEnumerateDeviceExtensionProperties getExt =
        (PFN_vkEnumerateDeviceExtensionProperties)hw->get_proc_addr(hw->inst, "vkEnumerateDeviceExtensionProperties");
    if (!enumDev || !getProps)
        return false;
    uint32_t n = 0;
    if (enumDev(hw->inst, &n, NULL) != VK_SUCCESS || !n)
        return false;
    list.resize(n);
    if (enumDev(hw->inst, &n, list.data()) != VK_SUCCESS)
        return false;
    list.resize(n);
    info.resize(n);
    for (uint32_t i = 0; i < n; i++)
    {
        VkPhysicalDeviceProperties p;
        getProps(list[i], &p);
        info[i].name = p.deviceName;
        info[i].type = p.deviceType;
        info[i].apiVersion = p.apiVersion;
        bool qDec = false, qEnc = false, eDec = false, eEnc = false;
        if (getQf)
        {
            uint32_t nq = 0;
            getQf(list[i], &nq, NULL);
            std::vector<VkQueueFamilyProperties> q(nq);
            if (nq)
                getQf(list[i], &nq, q.data());
            for (uint32_t j = 0; j < nq; j++)
            {
                qDec |= !!(q[j].queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR);
                qEnc |= !!(q[j].queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR);
            }
        }
        if (getExt)
        {
            uint32_t ne = 0;
            getExt(list[i], NULL, &ne, NULL);
            std::vector<VkExtensionProperties> e(ne);
            if (ne)
                getExt(list[i], NULL, &ne, e.data());
            for (uint32_t j = 0; j < ne; j++)
            {
                eDec |= !strcmp(e[j].extensionName, "VK_KHR_video_decode_queue");
                eEnc |= !strcmp(e[j].extensionName, "VK_KHR_video_encode_queue");
            }
        }
        info[i].decode = qDec && eDec;
        info[i].encode = qEnc && eEnc;
    }
    return true;
}

/**
    \fn betterDeviceIndex
    \brief Without explicit selection FFmpeg takes device 0. Look for a better candidate:
           Vulkan Video decode first (it is what Vulkan is mostly used for here), then encode,
           then discrete > integrated > ..., Vulkan >= 1.3 required. Returns -1 to keep the current one.
*/
int betterDeviceIndex(AVBufferRef *ref)
{
    AVVulkanDeviceContext *hw = (AVVulkanDeviceContext *)((AVHWDeviceContext *)ref->data)->hwctx;
    std::vector<VkPhysicalDevice> list;
    std::vector<physInfo> info;
    if (!enumPhysical(hw, list, info) || list.size() < 2)
        return -1;
    int current = -1, best = -1, bestScore = -1, currentScore = -1;
    for (size_t i = 0; i < list.size(); i++)
    {
        int score = typeScore(info[i].type) + (info[i].decode ? 100 : 0) + (info[i].encode ? 10 : 0);
        if (info[i].apiVersion < VK_API_VERSION_1_3)
            score = -1;
        ADM_info("[Vulkan] Candidate %d: %s, video decode %d, video encode %d, score %d\n", (int)i,
                 info[i].name.c_str(), info[i].decode, info[i].encode, score);
        if (list[i] == hw->phys_dev)
        {
            current = (int)i;
            currentScore = score;
        }
        if (score > bestScore)
        {
            bestScore = score;
            best = (int)i;
        }
    }
    if (best < 0 || best == current || bestScore <= currentScore)
        return -1;
    return best;
}

/**
    \fn logVideoSupport
    \brief What the hardware/driver offers for video, vs. what FFmpeg enabled. Diagnostics only.
*/
void logVideoSupport(AVVulkanDeviceContext *hw)
{
    if (funcs.GetPhysicalDeviceQueueFamilyProperties)
    {
        uint32_t n = 0;
        funcs.GetPhysicalDeviceQueueFamilyProperties(hw->phys_dev, &n, NULL);
        std::vector<VkQueueFamilyProperties> qfp(n);
        if (n)
            funcs.GetPhysicalDeviceQueueFamilyProperties(hw->phys_dev, &n, qfp.data());
        for (uint32_t i = 0; i < n; i++)
        {
            VkQueueFlags f = qfp[i].queueFlags;
            ADM_info("[Vulkan] Hardware queue family %u: %u queue(s):%s%s%s%s%s\n", i, qfp[i].queueCount,
                     (f & VK_QUEUE_GRAPHICS_BIT) ? " graphics" : "", (f & VK_QUEUE_COMPUTE_BIT) ? " compute" : "",
                     (f & VK_QUEUE_TRANSFER_BIT) ? " transfer" : "",
                     (f & VK_QUEUE_VIDEO_DECODE_BIT_KHR) ? " video-decode" : "",
                     (f & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) ? " video-encode" : "");
        }
    }
    std::set<std::string> supported;
    if (funcs.EnumerateDeviceExtensionProperties)
    {
        uint32_t n = 0;
        funcs.EnumerateDeviceExtensionProperties(hw->phys_dev, NULL, &n, NULL);
        std::vector<VkExtensionProperties> ext(n);
        if (n)
            funcs.EnumerateDeviceExtensionProperties(hw->phys_dev, NULL, &n, ext.data());
        for (uint32_t i = 0; i < n; i++)
            supported.insert(ext[i].extensionName);
    }
    static const char *videoExt[] = {"VK_KHR_video_queue",        "VK_KHR_video_decode_queue",
                                     "VK_KHR_video_decode_h264",  "VK_KHR_video_decode_h265",
                                     "VK_KHR_video_decode_av1",   "VK_KHR_video_decode_vp9",
                                     "VK_KHR_video_encode_queue", "VK_KHR_video_encode_h264",
                                     "VK_KHR_video_encode_h265",  "VK_KHR_video_encode_av1",
                                     "VK_KHR_video_maintenance1"};
    std::string line;
    for (size_t i = 0; i < sizeof(videoExt) / sizeof(videoExt[0]); i++)
    {
        const char *e = videoExt[i];
        line += std::string(" ") + (e + 7) + "=" + (supported.count(e) ? "sup" : "no") +
                (devExt.count(e) ? "+on" : "");
    }
    ADM_info("[Vulkan] Video extensions (sup = driver offers it, +on = enabled):%s\n", line.c_str());
    if (!supported.count("VK_KHR_video_queue"))
        ADM_info("[Vulkan] The driver does not offer Vulkan Video, hardware decode/encode through Vulkan is "
                 "not possible with this driver. Mesa may need ANV_DEBUG=video-decode,video-encode (Intel) or "
                 "RADV_PERFTEST=video_decode,video_encode (AMD) set before starting avidemux\n");
}

/**
    \fn cacheDevice
*/
bool cacheDevice(void)
{
    AVVulkanDeviceContext *hw = hwctx();
    instExt.clear();
    devExt.clear();
    for (int i = 0; i < hw->nb_enabled_inst_extensions; i++)
        instExt.insert(hw->enabled_inst_extensions[i]);
    for (int i = 0; i < hw->nb_enabled_dev_extensions; i++)
        devExt.insert(hw->enabled_dev_extensions[i]);

    if (!admVkLoadFuncs(&funcs, hw->inst, hw->act_dev, hw->get_proc_addr))
    {
        ADM_warning("[Vulkan] some required functions are missing\n");
        return false;
    }
    VkPhysicalDeviceProperties props;
    funcs.GetPhysicalDeviceProperties(hw->phys_dev, &props);
    deviceName = props.deviceName;

    device.instance = hw->inst;
    device.physicalDevice = hw->phys_dev;
    device.device = hw->act_dev;
    device.getInstanceProcAddr = hw->get_proc_addr;
    device.alloc = hw->alloc;
    device.queueFlags = hw->queue_flags;
    device.apiVersion = props.apiVersion;
    device.vk = &funcs;

    ADM_info("[Vulkan] Device: %s, API %u.%u.%u, driver 0x%x, vendor 0x%04x\n", props.deviceName,
             VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
             VK_API_VERSION_PATCH(props.apiVersion), props.driverVersion, props.vendorID);

    graphicsQF = -1;
    for (int i = 0; i < hw->nb_qf; i++)
    {
        const AVVulkanDeviceQueueFamily &q = hw->qf[i];
        ADM_info("[Vulkan] FFmpeg uses queue family %d for%s%s%s%s%s (%d queue(s), video caps 0x%x)\n", q.idx,
                 (q.flags & VK_QUEUE_GRAPHICS_BIT) ? " graphics" : "", (q.flags & VK_QUEUE_COMPUTE_BIT) ? " compute" : "",
                 (q.flags & VK_QUEUE_TRANSFER_BIT) ? " transfer" : "",
                 (q.flags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) ? " decode" : "",
                 (q.flags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) ? " encode" : "", q.num, (unsigned)q.video_caps);
        if (graphicsQF < 0 && (q.flags & VK_QUEUE_GRAPHICS_BIT) && q.num > 0)
            graphicsQF = q.idx;
    }

    logVideoSupport(hw);

    // Features used by the renderer: dynamic rendering and synchronization2 (Vulkan 1.3)
    bool dynRendering = false, sync2 = false;
    const VkBaseInStructure *s = (const VkBaseInStructure *)hw->device_features.pNext;
    while (s)
    {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES)
        {
            const VkPhysicalDeviceVulkan13Features *f13 = (const VkPhysicalDeviceVulkan13Features *)s;
            dynRendering = !!f13->dynamicRendering;
            sync2 = !!f13->synchronization2;
        }
        s = s->pNext;
    }
    bool surfaceExt = instExt.count("VK_KHR_surface") &&
                      (instExt.count("VK_KHR_xlib_surface") || instExt.count("VK_KHR_xcb_surface") ||
                       instExt.count("VK_KHR_wayland_surface") || instExt.count("VK_KHR_win32_surface"));
    presentOk = funcs.swapchainLoaded && surfaceExt && devExt.count("VK_KHR_swapchain") && dynRendering &&
                sync2 && graphicsQF >= 0;
    ADM_info("[Vulkan] Presentation %s (surface ext %d, swapchain %d, dynamic rendering %d, sync2 %d, graphics "
             "queue %d)\n",
             presentOk ? "possible" : "not possible", surfaceExt, (int)devExt.count("VK_KHR_swapchain"),
             dynRendering, sync2, graphicsQF);
    return true;
}

bool hasVideoQueue(VkQueueFlags queueBit, uint32_t op)
{
    AVVulkanDeviceContext *hw = hwctx();
    if (!hw)
        return false;
    for (int i = 0; i < hw->nb_qf; i++)
    {
        if ((hw->qf[i].flags & queueBit) && (hw->qf[i].video_caps & op) && hw->qf[i].num > 0)
            return true;
    }
    return false;
}

bool lavHasVulkanHwaccel(AVCodecID id)
{
    const AVCodec *c = avcodec_find_decoder(id);
    if (!c)
        return false;
    for (int i = 0;; i++)
    {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(c, i);
        if (!cfg)
            break;
        if (cfg->device_type == AV_HWDEVICE_TYPE_VULKAN && cfg->pix_fmt == AV_PIX_FMT_VULKAN)
            return true;
    }
    return false;
}

const char *encoderName(int codec)
{
    switch (codec)
    {
    case AV_CODEC_ID_H264:
        return "h264_vulkan";
    case AV_CODEC_ID_HEVC:
        return "hevc_vulkan";
    case AV_CODEC_ID_AV1:
        return "av1_vulkan";
    default:
        return NULL;
    }
}
} // namespace

namespace admVulkan
{
/**
    \fn init
*/
bool init(void)
{
    vkMutex.lock();
    if (vkState != VK_STATE_NOT_TRIED)
    {
        bool r = (vkState == VK_STATE_OK);
        vkMutex.unlock();
        return r;
    }
    vkState = VK_STATE_FAILED;
    ADM_info("[Vulkan] Creating shared device\n");

    // Explicit choice: environment first, then the preference (a device name, matched as a substring)
    std::string wanted;
    const char *env = getenv("ADM_VULKAN_DEVICE");
    if (env && *env)
        wanted = env;
    else if (prefs)
        prefs->get(FEATURES_VULKAN_DEVICE, wanted);
    const char *sel = wanted.size() ? wanted.c_str() : NULL;
    if (sel)
        ADM_info("[Vulkan] Requested device \"%s\"\n", sel);
    AVBufferRef *ref = createDevice(sel);
    if (!ref && sel)
    {
        ADM_warning("[Vulkan] Requested device \"%s\" not usable, selecting automatically\n", sel);
        sel = NULL;
        ref = createDevice(NULL);
    }
    if (!ref && !sel)
    {
        // The default device (index 0) may be unusable (e.g. Vulkan < 1.3), try a few others.
        // The first attempt already logged FFmpeg's diagnostics, keep the retries quiet.
        int level = av_log_get_level();
        av_log_set_level(AV_LOG_FATAL);
        quietCreate = true;
        for (int i = 1; i < 4 && !ref; i++)
        {
            char idx[16];
            snprintf(idx, sizeof(idx), "%d", i);
            ref = createDevice(idx);
            if (ref)
                ADM_info("[Vulkan] Using device %s\n", idx);
        }
        quietCreate = false;
        av_log_set_level(level);
    }
    if (ref && !sel)
    {
        int better = betterDeviceIndex(ref);
        if (better >= 0)
        {
            char idx[16];
            snprintf(idx, sizeof(idx), "%d", better);
            ADM_info("[Vulkan] Switching to device %s\n", idx);
            AVBufferRef *other = createDevice(idx);
            if (other)
            {
                av_buffer_unref(&ref);
                ref = other;
            }
        }
    }
    if (!ref)
    {
        ADM_info("[Vulkan] No usable Vulkan device, Vulkan support disabled\n");
        vkMutex.unlock();
        return false;
    }
    devRef = ref;
    if (!cacheDevice())
    {
        av_buffer_unref(&devRef);
        vkMutex.unlock();
        return false;
    }
    vkState = VK_STATE_OK;
    vkMutex.unlock();
    return true;
}

/**
    \fn checkDecode
    \brief Mirrors vulkan_decode_get_profile() of libavcodec, so that we do not offer
           the hwaccel for a stream libavcodec will refuse (e.g. H.264 10 bits, 8K beyond the limits)
*/
bool checkDecode(const AVCodecContext *avctx, std::string &why)
{
    char buf[256];
    why.clear();
    if (!isOperational() || !funcs.GetPhysicalDeviceVideoCapabilitiesKHR)
    {
        why = "Vulkan not operational";
        return false;
    }
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(avctx->sw_pix_fmt);
    if (!desc)
    {
        why = "unknown pixel format";
        return false;
    }

    VkVideoDecodeH264ProfileInfoKHR h264p = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR};
    VkVideoDecodeH265ProfileInfoKHR h265p = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR};
    VkVideoDecodeVP9ProfileInfoKHR vp9p = {VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR};
    VkVideoDecodeAV1ProfileInfoKHR av1p = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PROFILE_INFO_KHR};
    VkVideoDecodeH264CapabilitiesKHR h264c = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR};
    VkVideoDecodeH265CapabilitiesKHR h265c = {VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR};
    VkVideoDecodeVP9CapabilitiesKHR vp9c = {VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR};
    VkVideoDecodeAV1CapabilitiesKHR av1c = {VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_CAPABILITIES_KHR};
    VkVideoDecodeUsageInfoKHR usage = {VK_STRUCTURE_TYPE_VIDEO_DECODE_USAGE_INFO_KHR};
    VkVideoProfileInfoKHR profile = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR};
    VkVideoDecodeCapabilitiesKHR dcaps = {VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR};
    VkVideoCapabilitiesKHR caps = {VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};

    int prof = avctx->profile;
    switch (avctx->codec_id)
    {
    case AV_CODEC_ID_H264:
        h264p.stdProfileIdc = (StdVideoH264ProfileIdc)(prof & ~(AV_PROFILE_H264_CONSTRAINED | AV_PROFILE_H264_INTRA));
        h264p.pictureLayout =
            (avctx->field_order == AV_FIELD_UNKNOWN || avctx->field_order == AV_FIELD_PROGRESSIVE)
                ? VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR
                : VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_INTERLACED_INTERLEAVED_LINES_BIT_KHR;
        usage.pNext = &h264p;
        dcaps.pNext = &h264c;
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        break;
    case AV_CODEC_ID_HEVC:
        h265p.stdProfileIdc = (StdVideoH265ProfileIdc)prof;
        usage.pNext = &h265p;
        dcaps.pNext = &h265c;
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        break;
    case AV_CODEC_ID_VP9:
        vp9p.stdProfile = (StdVideoVP9Profile)prof;
        usage.pNext = &vp9p;
        dcaps.pNext = &vp9c;
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
        break;
    case AV_CODEC_ID_AV1:
        av1p.stdProfile = (StdVideoAV1Profile)prof;
        av1p.filmGrainSupport = !(avctx->export_side_data & AV_CODEC_EXPORT_DATA_FILM_GRAIN);
        usage.pNext = &av1p;
        dcaps.pNext = &av1c;
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
        break;
    default:
        why = "codec not handled";
        return false;
    }
    usage.videoUsageHints = VK_VIDEO_DECODE_USAGE_DEFAULT_KHR;
    profile.pNext = &usage;
    if (desc->nb_components == 1)
        profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR;
    else if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 1)
        profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    else if (desc->log2_chroma_w == 1 && desc->log2_chroma_h == 0)
        profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
    else
        profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
    int depth = desc->comp[0].depth;
    profile.lumaBitDepth = depth == 8    ? VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR
                           : depth == 10 ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR
                           : depth == 12 ? VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR
                                         : VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR;
    profile.chromaBitDepth = profile.lumaBitDepth;
    caps.pNext = &dcaps;

    const char *pname = avcodec_profile_name(avctx->codec_id, prof);
    VkResult r = funcs.GetPhysicalDeviceVideoCapabilitiesKHR(device.physicalDevice, &profile, &caps);
    if (r == VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR)
    {
        snprintf(buf, sizeof(buf), "profile \"%s\" not supported by the device", pname ? pname : "?");
        why = buf;
        return false;
    }
    if (r == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR || r == VK_ERROR_FORMAT_NOT_SUPPORTED)
    {
        snprintf(buf, sizeof(buf), "%d-bit %s not supported by the device for profile \"%s\"", depth,
                 av_get_pix_fmt_name(avctx->sw_pix_fmt), pname ? pname : "?");
        why = buf;
        return false;
    }
    if (r != VK_SUCCESS)
    {
        snprintf(buf, sizeof(buf), "capability query failed (%d)", (int)r);
        why = buf;
        return false;
    }
    if (avctx->coded_width < (int)caps.minCodedExtent.width || avctx->coded_height < (int)caps.minCodedExtent.height ||
        avctx->coded_width > (int)caps.maxCodedExtent.width || avctx->coded_height > (int)caps.maxCodedExtent.height)
    {
        snprintf(buf, sizeof(buf), "size %dx%d outside the device range %ux%u .. %ux%u", avctx->coded_width,
                 avctx->coded_height, caps.minCodedExtent.width, caps.minCodedExtent.height,
                 caps.maxCodedExtent.width, caps.maxCodedExtent.height);
        why = buf;
        return false;
    }
    // Level, converted like libavcodec does (ff_vk_h26x_level_to_av)
    static const int h264Levels[] = {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
    static const int h265Levels[] = {10, 20, 21, 30, 31, 40, 41, 50, 51, 52, 60, 61, 62};
    int maxLevel = 0;
    switch (avctx->codec_id)
    {
    case AV_CODEC_ID_H264:
        maxLevel = (h264c.maxLevelIdc >= 0 && h264c.maxLevelIdc < 19) ? h264Levels[h264c.maxLevelIdc] : 62;
        break;
    case AV_CODEC_ID_HEVC:
        maxLevel = (h265c.maxLevelIdc >= 0 && h265c.maxLevelIdc < 13) ? h265Levels[h265c.maxLevelIdc] : 62;
        break;
    case AV_CODEC_ID_VP9:
        maxLevel = vp9c.maxLevel;
        break;
    case AV_CODEC_ID_AV1:
        maxLevel = av1c.maxLevel;
        break;
    default:
        break;
    }
    if (!(avctx->hwaccel_flags & AV_HWACCEL_FLAG_IGNORE_LEVEL) && avctx->level > maxLevel)
    {
        snprintf(buf, sizeof(buf), "stream level %d above the device maximum %d", avctx->level, maxLevel);
        why = buf;
        return false;
    }
    return true;
}

/**
    \fn listDevices
*/
bool listDevices(std::vector<admVkDeviceInfo> &out)
{
    out.clear();
    if (!isOperational())
        return false;
    AVVulkanDeviceContext *hw = hwctx();
    std::vector<VkPhysicalDevice> list;
    std::vector<physInfo> info;
    if (!enumPhysical(hw, list, info))
        return false;
    for (size_t i = 0; i < list.size(); i++)
    {
        if (info[i].type == VK_PHYSICAL_DEVICE_TYPE_CPU || info[i].apiVersion < VK_API_VERSION_1_3)
            continue;
        admVkDeviceInfo d;
        d.name = info[i].name;
        d.videoDecode = info[i].decode;
        d.videoEncode = info[i].encode;
        d.inUse = (list[i] == hw->phys_dev);
        out.push_back(d);
    }
    return true;
}

bool isOperational(void)
{
    return vkState == VK_STATE_OK && devRef;
}

/**
    \fn cleanup
*/
void cleanup(void)
{
    admVkDownloadRelease();
    vkMutex.lock();
    if (devRef)
    {
        ADM_info("[Vulkan] Releasing shared device\n");
        av_buffer_unref(&devRef);
    }
    if (vkState == VK_STATE_OK)
        vkState = VK_STATE_FAILED; // do not re-create during shutdown
    vkMutex.unlock();
}

void markLost(void)
{
    vkMutex.lock();
    if (vkState == VK_STATE_OK)
        ADM_warning("[Vulkan] Device lost, Vulkan disabled for this session\n");
    vkState = VK_STATE_FAILED;
    // Keep devRef: users still hold frames on it, they are released on cleanup
    vkMutex.unlock();
}

AVBufferRef *getDeviceRef(void)
{
    AVBufferRef *r = NULL;
    vkMutex.lock();
    if (vkState == VK_STATE_OK && devRef)
        r = av_buffer_ref(devRef);
    vkMutex.unlock();
    return r;
}

const char *getDeviceName(void)
{
    if (!isOperational())
        return "";
    return deviceName.c_str();
}

const admVkDevice *getDevice(void)
{
    if (!isOperational())
        return NULL;
    return &device;
}

bool hasDeviceExtension(const char *name)
{
    return isOperational() && devExt.count(name);
}

bool hasInstanceExtension(const char *name)
{
    return isOperational() && instExt.count(name);
}

/**
    \fn canDecode
*/
bool canDecode(int codec)
{
    if (!isOperational())
        return false;
    const char *ext = NULL;
    uint32_t op = 0;
    switch (codec)
    {
    case AV_CODEC_ID_H264:
        ext = "VK_KHR_video_decode_h264";
        op = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        break;
    case AV_CODEC_ID_HEVC:
        ext = "VK_KHR_video_decode_h265";
        op = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        break;
    case AV_CODEC_ID_AV1:
        ext = "VK_KHR_video_decode_av1";
        op = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
        break;
    case AV_CODEC_ID_VP9:
        ext = "VK_KHR_video_decode_vp9";
        op = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
        break;
    default:
        return false;
    }
    if (!devExt.count(ext))
        return false;
    if (!hasVideoQueue(VK_QUEUE_VIDEO_DECODE_BIT_KHR, op))
        return false;
    return lavHasVulkanHwaccel((AVCodecID)codec);
}

/**
    \fn canEncode
*/
bool canEncode(int codec)
{
    if (!isOperational())
        return false;
    const char *ext = NULL;
    uint32_t op = 0;
    switch (codec)
    {
    case AV_CODEC_ID_H264:
        ext = "VK_KHR_video_encode_h264";
        op = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        break;
    case AV_CODEC_ID_HEVC:
        ext = "VK_KHR_video_encode_h265";
        op = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        break;
    case AV_CODEC_ID_AV1:
        ext = "VK_KHR_video_encode_av1";
        op = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        break;
    default:
        return false;
    }
    if (!devExt.count(ext))
        return false;
    // libavcodec's Vulkan encoders refuse to open without video_maintenance1 (vulkan_encode.c)
    if (!devExt.count("VK_KHR_video_encode_queue") || !devExt.count("VK_KHR_video_maintenance1"))
        return false;
    if (!hasVideoQueue(VK_QUEUE_VIDEO_ENCODE_BIT_KHR, op))
        return false;
    return avcodec_find_encoder_by_name(encoderName(codec)) != NULL;
}

/**
    \fn queryEncodeCaps
    \brief 8-bit 4:2:0 main/high profile capabilities
*/
bool queryEncodeCaps(int codec, admVkEncodeCaps *out)
{
    memset(out, 0, sizeof(*out));
    out->maxQualityLevels = 1;
    if (!canEncode(codec) || !funcs.GetPhysicalDeviceVideoCapabilitiesKHR)
        return false;

    VkVideoEncodeH264ProfileInfoKHR h264Profile = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR};
    VkVideoEncodeH265ProfileInfoKHR h265Profile = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR};
    VkVideoEncodeAV1ProfileInfoKHR av1Profile = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR};
    VkVideoEncodeH264CapabilitiesKHR h264Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
    VkVideoEncodeH265CapabilitiesKHR h265Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
    VkVideoEncodeAV1CapabilitiesKHR av1Caps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR};

    VkVideoProfileInfoKHR profile = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR};
    profile.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    profile.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    profile.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

    VkVideoEncodeCapabilitiesKHR encCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR};
    VkVideoCapabilitiesKHR caps = {VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};
    caps.pNext = &encCaps;

    switch (codec)
    {
    case AV_CODEC_ID_H264:
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        h264Profile.stdProfileIdc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
        profile.pNext = &h264Profile;
        encCaps.pNext = &h264Caps;
        break;
    case AV_CODEC_ID_HEVC:
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        h265Profile.stdProfileIdc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
        profile.pNext = &h265Profile;
        encCaps.pNext = &h265Caps;
        break;
    case AV_CODEC_ID_AV1:
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        av1Profile.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
        profile.pNext = &av1Profile;
        encCaps.pNext = &av1Caps;
        break;
    default:
        return false;
    }
    VkResult r = funcs.GetPhysicalDeviceVideoCapabilitiesKHR(device.physicalDevice, &profile, &caps);
    if (r != VK_SUCCESS)
    {
        ADM_warning("[Vulkan] vkGetPhysicalDeviceVideoCapabilitiesKHR failed (%d)\n", (int)r);
        return false;
    }
    out->valid = true;
    out->maxQualityLevels = encCaps.maxQualityLevels ? encCaps.maxQualityLevels : 1;
    out->rcDefault = true;
    out->rcCQP = !!(encCaps.rateControlModes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
    out->rcCBR = !!(encCaps.rateControlModes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR);
    out->rcVBR = !!(encCaps.rateControlModes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR);
    out->maxWidth = caps.maxCodedExtent.width;
    out->maxHeight = caps.maxCodedExtent.height;
    switch (codec)
    {
    case AV_CODEC_ID_H264:
        out->bFrames = h264Caps.maxBPictureL0ReferenceCount > 0 || h264Caps.maxL1ReferenceCount > 0;
        out->maxRefs = h264Caps.maxPPictureL0ReferenceCount;
        break;
    case AV_CODEC_ID_HEVC:
        out->bFrames = h265Caps.maxBPictureL0ReferenceCount > 0 || h265Caps.maxL1ReferenceCount > 0;
        out->maxRefs = h265Caps.maxPPictureL0ReferenceCount;
        break;
    case AV_CODEC_ID_AV1:
        out->bFrames = av1Caps.maxBidirectionalCompoundReferenceCount > 0;
        out->maxRefs = av1Caps.maxSingleReferenceCount;
        break;
    default:
        break;
    }
    ADM_info("[Vulkan] Encode caps for %s: quality levels %u, rc modes 0x%x, B-frames %d, max refs %u, max %ux%u\n",
             encoderName(codec), out->maxQualityLevels, (unsigned)encCaps.rateControlModes, out->bFrames,
             out->maxRefs, out->maxWidth, out->maxHeight);
    return true;
}

bool canPresent(void)
{
    return isOperational() && presentOk;
}

int graphicsQueueFamily(void)
{
    if (!isOperational())
        return -1;
    return graphicsQF;
}

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
/**
    \fn lockQueue
    \brief FFmpeg's own lock. With VK_KHR_internally_synchronized_queues the driver also serializes,
           the lock is then a cheap no-op inside FFmpeg.
*/
void lockQueue(int family, int index)
{
#if FF_API_VULKAN_SYNC_QUEUES
    AVVulkanDeviceContext *hw = hwctx();
    if (hw && hw->lock_queue)
        hw->lock_queue((AVHWDeviceContext *)devRef->data, family, index);
#endif
}

void unlockQueue(int family, int index)
{
#if FF_API_VULKAN_SYNC_QUEUES
    AVVulkanDeviceContext *hw = hwctx();
    if (hw && hw->unlock_queue)
        hw->unlock_queue((AVHWDeviceContext *)devRef->data, family, index);
#endif
}
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

VkQueue getQueue(int family, int index)
{
    if (!isOperational() || family < 0)
        return VK_NULL_HANDLE;
    VkDeviceQueueInfo2 info = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2};
    info.flags = device.queueFlags;
    info.queueFamilyIndex = family;
    info.queueIndex = index;
    VkQueue q = VK_NULL_HANDLE;
    funcs.GetDeviceQueue2(device.device, &info, &q);
    return q;
}

int findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props)
{
    if (!isOperational())
        return -1;
    VkPhysicalDeviceMemoryProperties mp;
    funcs.GetPhysicalDeviceMemoryProperties(device.physicalDevice, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    {
        if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
            return (int)i;
    }
    return -1;
}
} // namespace admVulkan

bool admVulkan_exitCleanup(void)
{
    admVulkan::cleanup();
    return true;
}
// EOF
