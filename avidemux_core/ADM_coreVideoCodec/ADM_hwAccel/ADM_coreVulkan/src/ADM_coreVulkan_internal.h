/***************************************************************************
    \file ADM_coreVulkan_internal.h
    \brief Private helpers of ADM_coreVulkan6
 ***************************************************************************/
#pragma once
#include "ADM_inttype.h"
//
#include "ADM_coreVulkanFuncs.h"

struct AVVkFrame;

/// Load the dispatch table. Returns false if a required function is missing.
bool admVkLoadFuncs(admVkFuncs *f, VkInstance inst, VkDevice dev, PFN_vkGetInstanceProcAddr gipa);
/// Free the download path's Vulkan objects (ADM_coreVulkanFrame.cpp), before the device goes away
void admVkDownloadRelease(void);

/**
    \struct admVkBuf
    \brief A buffer with its own memory, persistently mapped if host visible (ADM_coreVulkanUtil.cpp)
*/
struct admVkBuf
{
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    VkDeviceSize size;
};

/// Create b (destroying what it held). host: HOST_VISIBLE | HOST_COHERENT and mapped, else DEVICE_LOCAL if possible
bool admVkCreateBuffer(const admVkFuncs *vk, VkDevice device, admVkBuf &b, VkDeviceSize size, VkBufferUsageFlags usage,
                       bool host);
void admVkDestroyBuffer(const admVkFuncs *vk, VkDevice device, admVkBuf &b);
/// Whole-image colour barrier, source stage ALL_COMMANDS, no queue family transfer
VkImageMemoryBarrier2 admVkImageBarrier(VkImage img, VkImageLayout oldLayout, VkAccessFlags2 srcAccess,
                                        VkImageLayout newLayout, VkPipelineStageFlags2 dstStage,
                                        VkAccessFlags2 dstAccess);
/// Submit cmd on queue (family qf, index 0) with fence, waiting on the timeline semaphores of the first
/// nbImgs[f] images of every frame and signalling them +1. The semaphore values are bumped on success.
/// The caller holds the frames' locks.
bool admVkSubmitFrames(const admVkFuncs *vk, VkDevice device, VkQueue queue, int qf, VkCommandBuffer cmd, VkFence fence,
                       int nbFrames, AVVkFrame *const *frames, const int *nbImgs, VkResult *result);
