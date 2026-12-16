/***************************************************************************
    \file ADM_coreVulkan.h
    \brief Shared Vulkan device for decoding, display and encoding
    \author (C) 2026

    One VkDevice, created through FFmpeg's hwcontext (AV_HWDEVICE_TYPE_VULKAN),
    is shared by the decoder, the display renderer and the encoders so frames
    can move between them without copies.
    libvulkan is never linked: FFmpeg dlopens the loader at runtime.

    This header does not need vulkan.h. See ADM_coreVulkanFuncs.h for the
    Vulkan objects and the function dispatch table.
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
#include <string>
#include <vector>
#include "ADM_coreVulkan_export.h"

struct AVBufferRef;
struct AVFrame;
class ADMImage;
class admVkFrameConverter;
class admVkEncodePrep;

/// Bins of the luma histogram of the encoder feed statistics (luma >> 3)
#define ADM_VK_ENCPREP_HIST_BINS 32

/**
    \struct admVkEncodeCaps
    \brief Encoder capabilities for one codec (8-bit 4:2:0, main profile)
*/
typedef struct
{
    bool     valid;            ///< false if the query failed: show every option, let FFmpeg reject bad ones
    uint32_t maxQualityLevels; ///< number of quality levels (>= 1)
    bool     rcDefault;        ///< driver default rate control
    bool     rcCQP;
    bool     rcCBR;
    bool     rcVBR;
    bool     bFrames;          ///< B-frames can be used
    uint32_t maxRefs;          ///< max L0 references (P frames)
    uint32_t maxWidth;
    uint32_t maxHeight;
} admVkEncodeCaps;

struct AVCodecContext;

/**
    \struct admVkDeviceInfo
    \brief One selectable physical device (Vulkan >= 1.3, no CPU devices)
*/
struct admVkDeviceInfo
{
    std::string name;
    bool videoDecode; ///< driver offers Vulkan Video decode
    bool videoEncode; ///< driver offers Vulkan Video encode
    bool inUse;       ///< the device avidemux currently uses
};

namespace admVulkan
{
/// Create the shared device on first call (thread-safe). Never needs a window.
/// Returns false if there is no Vulkan loader/driver or device creation failed. A failure is cached.
ADM_COREVULKAN6_EXPORT bool init(void);
ADM_COREVULKAN6_EXPORT bool isOperational(void);
/// Release our device reference. Users holding their own refs keep it alive until they release them.
ADM_COREVULKAN6_EXPORT void cleanup(void);
/// Mark the device as unusable (device lost): init() then fails, decoders/renderers fall back.
ADM_COREVULKAN6_EXPORT void markLost(void);
/// New reference to the AVHWDeviceContext (caller unrefs), NULL if not operational
ADM_COREVULKAN6_EXPORT AVBufferRef *getDeviceRef(void);
/// VkPhysicalDeviceProperties::deviceName, "" if not operational
ADM_COREVULKAN6_EXPORT const char *getDeviceName(void);
/// Devices that can be chosen in the preferences (empty if Vulkan is not operational)
ADM_COREVULKAN6_EXPORT bool listDevices(std::vector<admVkDeviceInfo> &devices);
ADM_COREVULKAN6_EXPORT bool hasDeviceExtension(const char *name);
ADM_COREVULKAN6_EXPORT bool hasInstanceExtension(const char *name);
/// avCodecId is an AVCodecID
ADM_COREVULKAN6_EXPORT bool canDecode(int avCodecId);
/// Can this particular stream (profile, bit depth, chroma, size, level) be decoded?
/// Same query as libavcodec's hwaccel init. why gets the reason when it returns false.
ADM_COREVULKAN6_EXPORT bool checkDecode(const AVCodecContext *avctx, std::string &why);
ADM_COREVULKAN6_EXPORT bool canEncode(int avCodecId);
ADM_COREVULKAN6_EXPORT bool queryEncodeCaps(int avCodecId, admVkEncodeCaps *caps);
/// Swapchain + a surface extension enabled, dynamic rendering/synchronization2 available, functions loaded
ADM_COREVULKAN6_EXPORT bool canPresent(void);
/// Graphics-capable queue family, -1 if none
ADM_COREVULKAN6_EXPORT int graphicsQueueFamily(void);
/// Serialize queue access with FFmpeg (AVVulkanDeviceContext::lock_queue)
ADM_COREVULKAN6_EXPORT void lockQueue(int family, int index);
ADM_COREVULKAN6_EXPORT void unlockQueue(int family, int index);
/// Wrap an AV_PIX_FMT_VULKAN frame into the ADMImage hw-ref descriptor (refType = ADM_HW_VULKAN).
/// The frame is referenced, the caller keeps ownership of vkFrame.
ADM_COREVULKAN6_EXPORT bool attachFrame(ADMImage *out, struct AVFrame *vkFrame);
/// The AVFrame held by an ADM_HW_VULKAN image (borrowed, do not free), NULL otherwise
ADM_COREVULKAN6_EXPORT struct AVFrame *getFrame(ADMImage *image);
/// Number of live Vulkan frame refs held by ADMImages (debug / tests)
ADM_COREVULKAN6_EXPORT int liveFrameRefs(void);
/// GPU conversion of decoded frames to 8 bit YUV420P (see ADM_coreVulkanToneMap.cpp). NULL if unavailable
/// (no compute queue, built without a shader compiler).
ADM_COREVULKAN6_EXPORT admVkFrameConverter *createFrameConverter(void);
ADM_COREVULKAN6_EXPORT void destroyFrameConverter(admVkFrameConverter *converter);
/// Convert a decoded NV12/P010/P012 AV_PIX_FMT_VULKAN frame into 'out' (a new AV_PIX_FMT_VULKAN frame,
/// sw_format YUV420P, same size). 10/12 bit HDR (tags: transfer, primaries, matrix, range, chroma location,
/// HDR metadata) is tone mapped with the settings of the software tone mapper; toneMapped tells whether it was.
/// Returns false if the frame cannot be converted on the GPU: the caller falls back to a download.
ADM_COREVULKAN6_EXPORT bool convertFrame(admVkFrameConverter *converter, struct AVFrame *in, const ADMImage *tags,
                                         struct AVFrame *out, bool *toneMapped);
/// GPU feed of the Vulkan encoders. encFrames: the encoder's NV12 frames context (even size, TRANSFER_DST usage).
/// thumbW x thumbH (<= 256 each): size of the scene-cut thumbnail. NULL if unavailable (no compute, no shader
/// compiler, frames that cannot be written by a copy): the encoder then downloads and uploads.
ADM_COREVULKAN6_EXPORT admVkEncodePrep *createEncodePrep(AVBufferRef *encFrames, int thumbW, int thumbH);
ADM_COREVULKAN6_EXPORT void destroyEncodePrep(admVkEncodePrep *prep);
/// Turn src, an ADM_HW_VULKAN image holding a YUV420P frame of the encoder's size, into the NV12 frame dst
/// (from encFrames, e.g. av_hwframe_get_buffer) without leaving the GPU. dst->color_range is set from src.
/// If not NULL, also computes the scene-cut statistics of the luma plane:
///   thumb: thumbW * thumbH cells, cell (cx, cy) covers x in [cx * w / thumbW, (cx + 1) * w / thumbW) and
///          y in [cy * h / thumbH, (cy + 1) * h / thumbH); its value is the mean of the luma samples at every
///          2nd column and every 2nd row from the cell origin, in 1/16 units, rounded: (sum * 16 + n / 2) / n
///   hist:  ADM_VK_ENCPREP_HIST_BINS counts of (luma >> 3) over the same samples.
/// Returns false if src cannot be used this way: the caller falls back to the download / upload path.
ADM_COREVULKAN6_EXPORT bool prepareEncodeFrame(admVkEncodePrep *prep, ADMImage *src, struct AVFrame *dst,
                                               uint16_t *thumb, uint32_t *hist);
} // namespace admVulkan

/// For main.cpp listOfHwCleanup
ADM_COREVULKAN6_EXPORT bool admVulkan_exitCleanup(void);
// EOF
