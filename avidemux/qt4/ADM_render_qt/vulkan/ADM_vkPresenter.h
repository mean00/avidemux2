/***************************************************************************
    \file ADM_vkPresenter.h
    \brief Window independent Vulkan drawing core of the Vulkan renderer

    Draws an ADMImage into a VkImage (a swapchain image, or an offscreen
    image in tests). Two kinds of sources:
    - ADM_HW_VULKAN images (decoded by the Vulkan decoder): sampled in place,
      following the AVVkFrame synchronization contract (timeline semaphores,
      layout/access bookkeeping under lock_frame).
    - software YV12 images: uploaded through a staging buffer.
    YUV -> RGB conversion and scaling are done in the fragment shader.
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
#include "ADM_coreVulkanFuncs.h"

class ADMImage;
struct AVFrame;

/**
    \struct admVkPushConstants
    \brief Must match the push constant block of yuv_2plane.frag / yuv_3plane.frag
*/
typedef struct
{
    float yuv2rgb[16]; ///< column major mat4, applied to (y, cb, cr, 1)
    float lumaScale[2];
    float chromaScale[2];
    float chromaOffset[2];
    float lumaMax[2];
    float chromaMax[2];
} admVkPushConstants;

/**
    \struct admVkColorDesc
    \brief What the matrix depends on
*/
typedef struct
{
    int colorSpace;   ///< ADM_colorSpace
    int range;        ///< ADM_colorRange
    int chromaLoc;    ///< ADM_chromaLocation
    int bits;         ///< bit depth of the samples
    int containerBits;///< 8 or 16: bits per sample in the texture (MSB aligned)
    int height;       ///< visible height, to pick BT.601 / BT.709 when unspecified
} admVkColorDesc;

class ADM_vkPresenter
{
  public:
    enum
    {
        NB_SLOTS = 2
    };

    ADM_vkPresenter();
    ~ADM_vkPresenter();
    /// Create pipelines for the given target format. Needs admVulkan::canPresent() or at least a graphics queue.
    bool init(VkFormat targetFormat);
    void destroy(void);
    bool isInitialized(void) const
    {
        return initialized;
    }
    VkFormat targetFormat(void) const
    {
        return format;
    }
    int queueFamily(void) const
    {
        return qf;
    }
    VkQueue queue(void) const
    {
        return gfxQueue;
    }
    /// Wait until the current slot is free (fence), max ~1 s. Must be called before draw().
    bool beginFrame(void);
    /// True if a Vulkan hw image cannot be sampled in place and must be downloaded first
    bool needsDownload(ADMImage *pic);
    /**
        Record and submit drawing of pic into target, then advance to the next slot.
        The target content is discarded (UNDEFINED -> finalLayout).
        waitAcquire / signalDone are binary semaphores, may be VK_NULL_HANDLE.
    */
    bool draw(ADMImage *pic, VkImage target, VkImageView targetView, VkExtent2D extent, VkSemaphore waitAcquire,
              VkSemaphore signalDone, VkImageLayout finalLayout);
    /// Wait for all submitted work of the presenter (fences only, never vkDeviceWaitIdle)
    bool waitIdle(void);
    /// Release kept frame references (after waitIdle)
    void releaseFrames(void);

    // Helpers, also used by the test harness
    static void buildPushConstants(const admVkColorDesc &c, int visW, int visH, int texW, int texH, int texCW,
                                   int texCH, admVkPushConstants *pc);
    static void yuvCoefficients(int colorSpace, int height, double *kr, double *kb);

  private:
    struct Slot
    {
        VkCommandBuffer cmd;
        VkFence fence;
        VkDescriptorSet set;
        AVFrame *kept;
        VkImageView views[3];
        int nbViews;
        // software upload
        VkBuffer staging;
        VkDeviceMemory stagingMem;
        uint8_t *mapped;
        VkDeviceSize stagingSize;
        VkImage up[3];
        VkDeviceMemory upMem[3];
        VkImageView upView[3];
        uint32_t upW, upH;
    };

    bool initialized;
    VkFormat format;
    int qf;
    VkQueue gfxQueue;
    const admVkDevice *dev;
    const admVkFuncs *vk;
    VkShaderModule vert, frag2, frag3;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe2, pipe3;
    VkDescriptorPool pool;
    VkSampler samplerLinear, samplerNearest;
    bool r16Linear;
    VkCommandPool cmdPool;
    Slot slots[NB_SLOTS];
    int current;
    bool mutableWarned, qfWarned;

    bool createPipelines(void);
    void destroyPipelines(void);
    VkShaderModule makeShader(const uint32_t *code, size_t size);
    void releaseSlot(Slot &s);
    void destroyUpload(Slot &s);
    bool ensureUpload(Slot &s, uint32_t w, uint32_t h);
    bool hwPlanes(ADMImage *pic, int *nbPlanes, int *bits, bool *multiplane);
};
// EOF
