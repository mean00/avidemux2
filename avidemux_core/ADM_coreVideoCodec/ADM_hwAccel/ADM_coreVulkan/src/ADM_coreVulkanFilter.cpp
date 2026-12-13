/***************************************************************************
    \file ADM_coreVulkanFilter.cpp
    \brief Compute shader filters on the shared Vulkan device (see ADM_coreVulkanFilter.h)

    Per call:
      - the input is a YUV420P Vulkan frame of the shared device, sampled in place,
        or a YV12 picture copied into a host visible staging buffer and uploaded
        into a pooled YUV420P frame by the same command buffer,
      - the shader runs once per output plane into a pooled YUV420P frame created
        with STORAGE usage (three R8 images),
      - synchronisation follows the AVVkFrame contract: frames locked while the
        command buffer is recorded and submitted, wait on the images' timeline
        semaphores and signal them +1, layout/access bookkeeping updated,
      - the fence is waited for (synchronous, like the frame converter), the
        output frame is attached to the destination image.
    The output is left in GENERAL layout with SHADER_STORAGE_WRITE access; the
    renderer and the download path transition from vkf->layout / vkf->access.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <string.h>
#include <string>
#include <vector>
#include <atomic>
#include "ADM_default.h"
#include "ADM_image.h"
#include "ADM_coreVulkanFilter.h"
#include "ADM_coreVulkan_internal.h"

extern "C"
{
#include "libavutil/frame.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_vulkan.h"
#include "libavutil/time.h"
}

namespace
{
enum
{
    NB_INPUTS = 3,
    NB_BINDINGS = NB_INPUTS + 1, ///< Y, U, V samplers + the output plane
    NB_PLANES = 3
};

/**
    \struct admVkFilterPush
    \brief Push constant block, the header part must match the shader contract
*/
struct admVkFilterPush
{
    int32_t plane;
    int32_t inW, inH;
    int32_t outW, outH;
    int32_t fullRange;
    int32_t lumaInW, lumaInH;
    uint8_t params[ADM_VK_FILTER_MAX_PARAMS];
};
static_assert(offsetof(admVkFilterPush, params) == ADM_VK_FILTER_HEADER_SIZE, "push header size");

/// Number of images of a frame (1 = multi-planar)
int frameImages(const AVVkFrame *vkf)
{
    int n = 0;
    while (n < AV_NUM_DATA_POINTERS && vkf->img[n])
        n++;
    return n;
}

double msSince(int64_t start)
{
    return (double)(av_gettime_relative() - start) / 1000.;
}

/// Capability check result for the current device: 0 not checked, 1 yes, -1 no
std::atomic<int> computeState(0);
VkDevice computeDevice = VK_NULL_HANDLE;
} // namespace

/**
    \class admVkComputeFilterImpl
*/
class admVkComputeFilterImpl
{
  public:
    admVkComputeFilterImpl();
    ~admVkComputeFilterImpl();
    bool init(const uint32_t *spirv, size_t bytes, uint32_t paramSize, bool linearSampler, const char *name);
    bool process(ADMImage *src, ADMImage *dst, const void *params, bool wantSoftware);

    double tUp, tGpu, tDown;

  private:
    std::string name;
    const admVkFuncs *vk;
    VkDevice device;
    int qf;
    VkQueue queue;
    AVBufferRef *devRef; ///< keeps the device alive as long as our Vulkan objects
    VkShaderModule shader;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkSampler sampler;
    VkDescriptorPool descPool;
    VkDescriptorSet sets[NB_PLANES];
    VkCommandPool cmdPool;
    VkCommandBuffer cmd;
    VkFence fence;
    bool fencePending; ///< a submit signals the fence and was not waited for yet
    admVkBuf staging;
    AVBufferRef *upFrames, *outFrames;
    int upW, upH, outW, outH;
    uint32_t pushSize, paramSize;
    bool failed;

    void release(void);
    bool ensureFrames(AVBufferRef **frames, int *curW, int *curH, int w, int h, bool storage);
    bool usableInPlace(AVFrame *f, int w, int h);
    bool fillStaging(ADMImage *src, VkBufferImageCopy *regions);
};

admVkComputeFilterImpl::admVkComputeFilterImpl()
{
    tUp = tGpu = tDown = 0;
    vk = NULL;
    device = VK_NULL_HANDLE;
    qf = -1;
    queue = VK_NULL_HANDLE;
    devRef = NULL;
    shader = VK_NULL_HANDLE;
    dsl = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    pipe = VK_NULL_HANDLE;
    sampler = VK_NULL_HANDLE;
    descPool = VK_NULL_HANDLE;
    for (int i = 0; i < NB_PLANES; i++)
        sets[i] = VK_NULL_HANDLE;
    cmdPool = VK_NULL_HANDLE;
    cmd = VK_NULL_HANDLE;
    fence = VK_NULL_HANDLE;
    fencePending = false;
    memset(&staging, 0, sizeof(staging));
    upFrames = outFrames = NULL;
    upW = upH = outW = outH = 0;
    pushSize = paramSize = 0;
    failed = false;
}

admVkComputeFilterImpl::~admVkComputeFilterImpl()
{
    release();
}

/**
    \fn release
*/
void admVkComputeFilterImpl::release(void)
{
    av_buffer_unref(&upFrames);
    av_buffer_unref(&outFrames);
    if (vk)
    {
        // Only wait for a submit still in flight: the fence is unsignaled when nothing was
        // submitted yet (instances the filter manager creates and deletes) or when the
        // last submit failed after resetting it, waiting would never return.
        if (fence && fencePending)
            vk->WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        admVkDestroyBuffer(vk, device, staging);
        if (fence)
            vk->DestroyFence(device, fence, NULL);
        if (cmdPool)
            vk->DestroyCommandPool(device, cmdPool, NULL);
        if (descPool)
            vk->DestroyDescriptorPool(device, descPool, NULL);
        if (sampler)
            vk->DestroySampler(device, sampler, NULL);
        if (pipe)
            vk->DestroyPipeline(device, pipe, NULL);
        if (layout)
            vk->DestroyPipelineLayout(device, layout, NULL);
        if (dsl)
            vk->DestroyDescriptorSetLayout(device, dsl, NULL);
        if (shader)
            vk->DestroyShaderModule(device, shader, NULL);
    }
    fence = VK_NULL_HANDLE;
    fencePending = false;
    cmdPool = VK_NULL_HANDLE;
    cmd = VK_NULL_HANDLE;
    descPool = VK_NULL_HANDLE;
    for (int i = 0; i < NB_PLANES; i++)
        sets[i] = VK_NULL_HANDLE;
    sampler = VK_NULL_HANDLE;
    pipe = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    dsl = VK_NULL_HANDLE;
    shader = VK_NULL_HANDLE;
    vk = NULL;
    av_buffer_unref(&devRef);
}

/**
    \fn init
*/
bool admVkComputeFilterImpl::init(const uint32_t *spirv, size_t bytes, uint32_t params, bool linearSampler,
                                  const char *nm)
{
    name = nm ? nm : "filter";
    if (!spirv || !bytes || (bytes & 3) || params > ADM_VK_FILTER_MAX_PARAMS)
    {
        ADM_warning("[Vulkan] %s: invalid shader or parameter size\n", name.c_str());
        return false;
    }
    if (!admVulkan::canComputeFilter())
        return false;
    const admVkDevice *dev = admVulkan::getDevice();
    devRef = admVulkan::getDeviceRef();
    if (!dev || !devRef)
        return false;
    vk = dev->vk;
    device = dev->device;
    qf = admVulkan::graphicsQueueFamily();
    queue = admVulkan::getQueue(qf, 0);
    if (qf < 0 || !queue)
        return false;
    paramSize = params;
    pushSize = (ADM_VK_FILTER_HEADER_SIZE + params + 3) & ~3u;

    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = bytes;
    smci.pCode = spirv;
    if (vk->CreateShaderModule(device, &smci, NULL, &shader) != VK_SUCCESS)
        return false;

    VkDescriptorSetLayoutBinding binds[NB_BINDINGS];
    memset(binds, 0, sizeof(binds));
    for (int i = 0; i < NB_BINDINGS; i++)
    {
        binds[i].binding = i;
        binds[i].descriptorType =
            i < NB_INPUTS ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dlci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = NB_BINDINGS;
    dlci.pBindings = binds;
    if (vk->CreateDescriptorSetLayout(device, &dlci, NULL, &dsl) != VK_SUCCESS)
        return false;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, pushSize};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &dsl;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vk->CreatePipelineLayout(device, &plci, NULL, &layout) != VK_SUCCESS)
        return false;

    uint32_t spec[2] = {ADM_VK_FILTER_WG, ADM_VK_FILTER_WG};
    VkSpecializationMapEntry me[2] = {{0, 0, 4}, {1, 4, 4}};
    VkSpecializationInfo si = {2, me, sizeof(spec), spec};
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = shader;
    cpci.stage.pName = "main";
    cpci.stage.pSpecializationInfo = &si;
    cpci.layout = layout;
    if (vk->CreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe) != VK_SUCCESS)
    {
        ADM_warning("[Vulkan] %s: cannot create the compute pipeline\n", name.c_str());
        return false;
    }

    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = linearSampler ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vk->CreateSampler(device, &sci, NULL, &sampler) != VK_SUCCESS)
        return false;

    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NB_INPUTS * NB_PLANES},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, NB_PLANES}};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = NB_PLANES;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = ps;
    if (vk->CreateDescriptorPool(device, &dpci, NULL, &descPool) != VK_SUCCESS)
        return false;
    VkDescriptorSetLayout layouts[NB_PLANES] = {dsl, dsl, dsl};
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool;
    dsai.descriptorSetCount = NB_PLANES;
    dsai.pSetLayouts = layouts;
    if (vk->AllocateDescriptorSets(device, &dsai, sets) != VK_SUCCESS)
        return false;

    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = qf;
    if (vk->CreateCommandPool(device, &cpi, NULL, &cmdPool) != VK_SUCCESS)
        return false;
    VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vk->AllocateCommandBuffers(device, &cbai, &cmd) != VK_SUCCESS)
        return false;
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk->CreateFence(device, &fci, NULL, &fence) != VK_SUCCESS)
        return false;
    return true;
}

/**
    \fn ensureFrames
    \brief Pool of w x h YUV420P frames, one R8 image per plane
*/
bool admVkComputeFilterImpl::ensureFrames(AVBufferRef **frames, int *curW, int *curH, int w, int h, bool storage)
{
    if (*frames && *curW == w && *curH == h)
        return true;
    av_buffer_unref(frames);
    AVBufferRef *ref = av_hwframe_ctx_alloc(devRef);
    if (!ref)
        return false;
    AVHWFramesContext *fc = (AVHWFramesContext *)ref->data;
    AVVulkanFramesContext *vfc = (AVVulkanFramesContext *)fc->hwctx;
    fc->format = AV_PIX_FMT_VULKAN;
    fc->sw_format = AV_PIX_FMT_YUV420P;
    fc->width = w;
    fc->height = h;
    vfc->tiling = VK_IMAGE_TILING_OPTIMAL;
    VkImageUsageFlags usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (storage)
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    vfc->usage = (VkImageUsageFlagBits)usage;
    vfc->flags = (AVVkFrameFlags)(vfc->flags | AV_VK_FRAME_FLAG_DISABLE_MULTIPLANE);
    int r = av_hwframe_ctx_init(ref);
    if (r < 0)
    {
        char er[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_make_error_string(er, AV_ERROR_MAX_STRING_SIZE, r);
        ADM_warning("[Vulkan] %s: cannot create a %dx%d YUV420P frames context (%s)\n", name.c_str(), w, h, er);
        av_buffer_unref(&ref);
        return false;
    }
    *frames = ref;
    *curW = w;
    *curH = h;
    return true;
}

/**
    \fn usableInPlace
    \brief Can this frame be sampled directly? YUV420P, three R8 images of exactly w x h, our device,
           sampled usage, not owned by another queue family.
*/
bool admVkComputeFilterImpl::usableInPlace(AVFrame *f, int w, int h)
{
    if (!f || f->format != AV_PIX_FMT_VULKAN || !f->hw_frames_ctx || !f->data[0])
        return false;
    AVHWFramesContext *hwfc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    AVVulkanFramesContext *vkfc = (AVVulkanFramesContext *)hwfc->hwctx;
    AVVulkanDeviceContext *hwdev = (AVVulkanDeviceContext *)hwfc->device_ctx->hwctx;
    if (hwdev->act_dev != device || hwfc->sw_format != AV_PIX_FMT_YUV420P)
        return false;
    // Shaders rely on textureSize() being the plane size
    if (hwfc->width != w || hwfc->height != h || f->width != w || f->height != h)
        return false;
    if (!(vkfc->usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return false;
    const AVVkFrame *vkf = (const AVVkFrame *)f->data[0];
    if (frameImages(vkf) != NB_PLANES)
        return false;
    for (int i = 0; i < NB_PLANES; i++)
    {
        if (vkfc->format[i] != VK_FORMAT_UNDEFINED && vkfc->format[i] != VK_FORMAT_R8_UNORM)
            return false;
        if (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && (int)vkf->queue_family[i] != qf)
            return false;
    }
    return true;
}

/**
    \fn fillStaging
    \brief Copy a YV12 picture into the staging buffer, planes Y U V tightly packed.
           ADMImage chroma planes are w/2 x h/2: for odd sizes the last column / row is repeated.
*/
bool admVkComputeFilterImpl::fillStaging(ADMImage *src, VkBufferImageCopy *regions)
{
    const int w = src->_width, h = src->_height;
    const ADM_PLANE planes[NB_PLANES] = {PLANAR_Y, PLANAR_U, PLANAR_V};
    VkDeviceSize off = 0;
    for (int p = 0; p < NB_PLANES; p++)
    {
        const int pw = p ? (w + 1) / 2 : w;
        const int ph = p ? (h + 1) / 2 : h;
        VkBufferImageCopy r = {};
        r.bufferOffset = off;
        r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r.imageSubresource.layerCount = 1;
        r.imageExtent.width = pw;
        r.imageExtent.height = ph;
        r.imageExtent.depth = 1;
        regions[p] = r;
        off += ((VkDeviceSize)pw * ph + 255) & ~(VkDeviceSize)255;
    }
    if (staging.size < off &&
        !admVkCreateBuffer(vk, device, staging, off, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true))
    {
        ADM_warning("[Vulkan] %s: cannot allocate the upload buffer\n", name.c_str());
        return false;
    }
    for (int p = 0; p < NB_PLANES; p++)
    {
        const int pw = regions[p].imageExtent.width;
        const int ph = regions[p].imageExtent.height;
        const int sw = p ? w / 2 : w; // what the ADMImage holds
        const int sh = p ? h / 2 : h;
        const uint8_t *s = src->GetReadPtr(planes[p]);
        const int pitch = src->GetPitch(planes[p]);
        if (!s || sw <= 0 || sh <= 0)
            return false;
        uint8_t *d = (uint8_t *)staging.map + regions[p].bufferOffset;
        for (int y = 0; y < ph; y++)
        {
            const uint8_t *line = s + (size_t)pitch * (y < sh ? y : sh - 1);
            memcpy(d, line, sw);
            if (pw > sw)
                d[sw] = line[sw - 1];
            d += pw;
        }
    }
    return true;
}

/**
    \fn process
*/
bool admVkComputeFilterImpl::process(ADMImage *src, ADMImage *dst, const void *params, bool wantSoftware)
{
    if (failed || !src || !dst || src == dst || !admVulkan::isOperational())
        return false;
    const int iw = src->_width, ih = src->_height;
    const int ow = dst->_width, oh = dst->_height;
    if (iw <= 0 || ih <= 0 || ow <= 0 || oh <= 0)
        return false;

    int64_t t0 = av_gettime_relative();
    double up = 0, down = 0;

    // Input: in place, else upload
    AVFrame *in = NULL;
    if (src->refType == ADM_HW_VULKAN && usableInPlace(admVulkan::getFrame(src), iw, ih))
        in = admVulkan::getFrame(src);
    AVFrame *upFrame = NULL;
    VkBufferImageCopy regions[NB_PLANES];
    if (!in)
    {
        if (src->refType != ADM_HW_NONE && !src->hwDownloadFromRef())
            return false;
        if (src->_pixfrmt != ADM_PIXFRMT_YV12)
        {
            ADM_warning("[Vulkan] %s: unsupported input pixel format %d\n", name.c_str(), (int)src->_pixfrmt);
            return false;
        }
        if (!ensureFrames(&upFrames, &upW, &upH, iw, ih, false))
            return false;
        if (!fillStaging(src, regions))
            return false;
        upFrame = av_frame_alloc();
        if (!upFrame || av_hwframe_get_buffer(upFrames, upFrame, 0) < 0)
        {
            av_frame_free(&upFrame);
            return false;
        }
        in = upFrame;
        up = msSince(t0);
    }
    int64_t t1 = av_gettime_relative();

    if (!ensureFrames(&outFrames, &outW, &outH, ow, oh, true))
    {
        av_frame_free(&upFrame);
        return false;
    }
    AVFrame *outFrame = av_frame_alloc();
    if (!outFrame || av_hwframe_get_buffer(outFrames, outFrame, 0) < 0)
    {
        av_frame_free(&outFrame);
        av_frame_free(&upFrame);
        return false;
    }

    AVHWFramesContext *ihw = (AVHWFramesContext *)in->hw_frames_ctx->data;
    AVVulkanFramesContext *ivk = (AVVulkanFramesContext *)ihw->hwctx;
    AVVkFrame *ivf = (AVVkFrame *)in->data[0];
    AVHWFramesContext *ohw = (AVHWFramesContext *)outFrame->hw_frames_ctx->data;
    AVVulkanFramesContext *ovk = (AVVulkanFramesContext *)ohw->hwctx;
    AVVkFrame *ovf = (AVVkFrame *)outFrame->data[0];
    if (frameImages(ivf) != NB_PLANES || frameImages(ovf) != NB_PLANES)
    {
        ADM_warning("[Vulkan] %s: YUV420P frames without 3 images\n", name.c_str());
        failed = true;
        av_frame_free(&outFrame);
        av_frame_free(&upFrame);
        return false;
    }

    // Views: input planes for sampling, output planes for storage
    VkImageView views[2 * NB_PLANES];
    memset(views, 0, sizeof(views));
    bool ok = true;
    for (int i = 0; i < 2 * NB_PLANES && ok; i++)
    {
        const bool isOut = i >= NB_PLANES;
        VkImageViewUsageCreateInfo uci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        uci.usage = isOut ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.pNext = &uci;
        vci.image = isOut ? ovf->img[i - NB_PLANES] : ivf->img[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8_UNORM;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        ok = vk->CreateImageView(device, &vci, NULL, &views[i]) == VK_SUCCESS;
    }

    VkResult vr = VK_SUCCESS;
    if (ok)
    {
        // One set per output plane: all the inputs + that plane
        VkDescriptorImageInfo ii[NB_INPUTS], oi[NB_PLANES];
        VkWriteDescriptorSet wr[NB_PLANES * NB_BINDINGS];
        int nw = 0;
        for (int i = 0; i < NB_INPUTS; i++)
        {
            ii[i].sampler = sampler;
            ii[i].imageView = views[i];
            ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        for (int p = 0; p < NB_PLANES; p++)
        {
            oi[p].sampler = VK_NULL_HANDLE;
            oi[p].imageView = views[NB_PLANES + p];
            oi[p].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            for (int b = 0; b < NB_BINDINGS; b++)
            {
                VkWriteDescriptorSet x = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                x.dstSet = sets[p];
                x.dstBinding = b;
                x.descriptorCount = 1;
                if (b < NB_INPUTS)
                {
                    x.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    x.pImageInfo = &ii[b];
                }
                else
                {
                    x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    x.pImageInfo = &oi[p];
                }
                wr[nw++] = x;
            }
        }
        vk->UpdateDescriptorSets(device, nw, wr, 0, NULL);

        admVkFilterPush push;
        memset(&push, 0, sizeof(push));
        push.fullRange = src->_range == ADM_COL_RANGE_JPEG ? 1 : 0;
        push.lumaInW = iw;
        push.lumaInH = ih;
        if (paramSize && params)
            memcpy(push.params, params, paramSize);

        ivk->lock_frame(ihw, ivf);
        ovk->lock_frame(ohw, ovf);
        vk->ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk->BeginCommandBuffer(cmd, &cbbi);

        VkImageMemoryBarrier2 bars[2 * NB_PLANES];
        int nb = 0;
        for (int i = 0; i < NB_PLANES; i++)
        {
            if (upFrame) // fresh image, content replaced by the copy
                bars[nb++] = admVkImageBarrier(ivf->img[i], VK_IMAGE_LAYOUT_UNDEFINED, ivf->access[i],
                                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                                               VK_ACCESS_2_TRANSFER_WRITE_BIT);
            else
                bars[nb++] = admVkImageBarrier(ivf->img[i], ivf->layout[i], ivf->access[i],
                                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                               VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            bars[nb++] = admVkImageBarrier(ovf->img[i], VK_IMAGE_LAYOUT_UNDEFINED, ovf->access[i],
                                           VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                           VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        }
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = nb;
        di.pImageMemoryBarriers = bars;
        vk->CmdPipelineBarrier2(cmd, &di);

        if (upFrame)
        {
            for (int i = 0; i < NB_PLANES; i++)
                vk->CmdCopyBufferToImage(cmd, staging.buf, ivf->img[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                         &regions[i]);
            nb = 0;
            for (int i = 0; i < NB_PLANES; i++)
                bars[nb++] = admVkImageBarrier(ivf->img[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                               VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                               VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            di.imageMemoryBarrierCount = nb;
            vk->CmdPipelineBarrier2(cmd, &di);
        }

        vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        for (int p = 0; p < NB_PLANES; p++)
        {
            push.plane = p;
            push.inW = p ? (iw + 1) / 2 : iw;
            push.inH = p ? (ih + 1) / 2 : ih;
            push.outW = p ? (ow + 1) / 2 : ow;
            push.outH = p ? (oh + 1) / 2 : oh;
            vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &sets[p], 0, NULL);
            vk->CmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, pushSize, &push);
            vk->CmdDispatch(cmd, (push.outW + ADM_VK_FILTER_WG - 1) / ADM_VK_FILTER_WG,
                            (push.outH + ADM_VK_FILTER_WG - 1) / ADM_VK_FILTER_WG, 1);
        }
        vk->EndCommandBuffer(cmd);

        AVVkFrame *frames[2] = {ivf, ovf};
        int nbs[2] = {NB_PLANES, NB_PLANES};
        ok = admVkSubmitFrames(vk, device, queue, qf, cmd, fence, 2, frames, nbs, &vr);
        fencePending = ok;
        if (ok)
            for (int i = 0; i < NB_PLANES; i++)
            {
                ivf->layout[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                ivf->access[i] = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                ovf->layout[i] = VK_IMAGE_LAYOUT_GENERAL;
                ovf->access[i] = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            }
        ovk->unlock_frame(ohw, ovf);
        ivk->unlock_frame(ihw, ivf);
        // Synchronous: descriptor sets, staging buffer and views are reused / destroyed right after
        if (ok)
        {
            vr = vk->WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
            ok = vr == VK_SUCCESS;
            if (ok)
                fencePending = false;
        }
    }
    for (int i = 0; i < 2 * NB_PLANES; i++)
        if (views[i])
            vk->DestroyImageView(device, views[i], NULL);
    av_frame_free(&upFrame);

    if (vr == VK_ERROR_DEVICE_LOST)
    {
        ADM_error("[Vulkan] %s: device lost\n", name.c_str());
        admVulkan::markLost();
        failed = true;
    }
    if (!ok)
    {
        if (vr != VK_SUCCESS)
            ADM_warning("[Vulkan] %s: processing failed (%d)\n", name.c_str(), (int)vr);
        av_frame_free(&outFrame);
        return false;
    }
    outFrame->width = ow;
    outFrame->height = oh;
    bool attached = admVulkan::attachFrame(dst, outFrame); // takes its own reference
    av_frame_free(&outFrame);
    if (!attached)
        return false;
    double gpu = msSince(t1);
    if (wantSoftware)
    {
        int64_t t2 = av_gettime_relative();
        if (!dst->hwDownloadFromRef())
            return false;
        down = msSince(t2);
    }
    dst->copyInfo(src); // after the download: its converter may set the range
    tUp = up;
    tGpu = gpu;
    tDown = down;
    return true;
}

//*****************************************************************************
// Public wrapper
//*****************************************************************************
admVkComputeFilter::admVkComputeFilter(admVkComputeFilterImpl *i) : impl(i)
{
}

admVkComputeFilter::~admVkComputeFilter()
{
    delete impl;
    impl = NULL;
}

admVkComputeFilter *admVkComputeFilter::create(const uint32_t *spirv, size_t bytes, uint32_t paramSize,
                                               bool linearSampler, const char *name)
{
    admVkComputeFilterImpl *i = new admVkComputeFilterImpl;
    if (!i->init(spirv, bytes, paramSize, linearSampler, name))
    {
        ADM_warning("[Vulkan] Cannot set up the compute filter \"%s\"\n", name ? name : "");
        delete i;
        return NULL;
    }
    return new admVkComputeFilter(i);
}

bool admVkComputeFilter::process(ADMImage *src, ADMImage *dst, const void *params, bool wantSoftware)
{
    return impl->process(src, dst, params, wantSoftware);
}

void admVkComputeFilter::lastTimings(double *uploadMs, double *gpuMs, double *downloadMs)
{
    if (uploadMs)
        *uploadMs = impl->tUp;
    if (gpuMs)
        *gpuMs = impl->tGpu;
    if (downloadMs)
        *downloadMs = impl->tDown;
}

namespace admVulkan
{
/**
    \fn canComputeFilter
*/
bool canComputeFilter(void)
{
    if (!init())
        return false;
    const admVkDevice *dev = getDevice();
    if (!dev)
        return false;
    if (computeState != 0 && computeDevice == dev->device)
        return computeState > 0;

    const admVkFuncs *vk = dev->vk;
    bool ok = vk && vk->CreateComputePipelines && vk->CmdDispatch && vk->CmdPushConstants;
    const char *why = "functions missing";
    int qf = graphicsQueueFamily();
    if (ok && (qf < 0 || !vk->GetPhysicalDeviceQueueFamilyProperties))
    {
        ok = false;
        why = "no graphics queue family";
    }
    if (ok)
    {
        uint32_t n = 0;
        vk->GetPhysicalDeviceQueueFamilyProperties(dev->physicalDevice, &n, NULL);
        std::vector<VkQueueFamilyProperties> props(n);
        vk->GetPhysicalDeviceQueueFamilyProperties(dev->physicalDevice, &n, props.data());
        if ((uint32_t)qf >= n || !(props[qf].queueFlags & VK_QUEUE_COMPUTE_BIT))
        {
            ok = false;
            why = "the graphics queue family has no compute";
        }
    }
    if (ok)
    {
        VkFormatProperties fp;
        vk->GetPhysicalDeviceFormatProperties(dev->physicalDevice, VK_FORMAT_R8_UNORM, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ((fp.optimalTilingFeatures & need) != need)
        {
            ok = false;
            why = "R8 images cannot be used as storage / linear sampled";
        }
    }
    if (ok)
    {
        AVBufferRef *ref = getDeviceRef();
        if (!ref)
            ok = false;
        else
        {
            AVHWDeviceContext *ctx = (AVHWDeviceContext *)ref->data;
            AVVulkanDeviceContext *hw = (AVVulkanDeviceContext *)ctx->hwctx;
            if (!hw->device_features.features.shaderStorageImageWriteWithoutFormat)
            {
                ok = false;
                why = "shaderStorageImageWriteWithoutFormat not enabled";
            }
            av_buffer_unref(&ref);
        }
    }
    if (ok)
        ADM_info("[Vulkan] Compute filters available\n");
    else
        ADM_info("[Vulkan] Compute filters not available: %s\n", why);
    computeDevice = dev->device;
    computeState = ok ? 1 : -1;
    return ok;
}
} // namespace admVulkan
// EOF
