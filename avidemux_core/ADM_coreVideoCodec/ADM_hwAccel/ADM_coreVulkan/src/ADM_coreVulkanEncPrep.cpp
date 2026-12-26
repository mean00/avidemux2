/***************************************************************************
    \file ADM_coreVulkanEncPrep.cpp
    \brief GPU feed of the Vulkan encoders (see admVulkan::prepareEncodeFrame)

    A YUV420P Vulkan frame of the shared device (decoder output after the frame
    converter, Vulkan filters) is turned into the encoder's NV12 frame without
    leaving the GPU, and the scene-cut statistics of the picture are computed
    on the way (shaders/encprep.comp):
      - pass 0 writes NV12 into a device local storage buffer,
      - pass 1 writes the luma thumbnail and the histograms into a host visible
        buffer,
      - the buffer is copied into the planes of the encoder frame.
    The encoder frame is written by a copy, not by storage image writes: NV12
    multi-planar formats seldom support storage, every encoder frame supports
    TRANSFER_DST (FFmpeg uploads that way).
    Synchronous like the frame converter: one submit, one fence wait.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include "ADM_inttype.h"
//
#include "ADM_coreVulkan.h"
#include "ADM_coreVulkanFilter.h"
#include "ADM_coreVulkan_internal.h"
#include "ADM_default.h"
#include "ADM_image.h"
#include <string.h>

extern "C"
{
#include "libavutil/frame.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_vulkan.h"
}

#ifdef ADM_VK_FRAME_CONVERTER // built with a shader compiler
#include "encprep_comp.spv.h"

namespace
{
enum
{
    NB_INPUTS = 3,
    NB_BINDINGS = NB_INPUTS + 2, ///< Y, U, V samplers + NV12 buffer + statistics buffer
    WG = 8                       ///< work group size of encprep.comp
};

/// Must match Push in shaders/encprep.comp
struct admVkEncPrepPush
{
    int32_t pass;
    int32_t w, h;
    int32_t pitch4;
    int32_t offC4;
    int32_t tw, th;
    int32_t histOff;
};

int nbImages(const AVVkFrame *vkf)
{
    int n = 0;
    while (n < AV_NUM_DATA_POINTERS && vkf->img[n])
        n++;
    return n;
}
} // namespace

/**
    \class admVkEncodePrep
*/
class admVkEncodePrep
{
  public:
    admVkEncodePrep();
    ~admVkEncodePrep();
    bool init(AVBufferRef *encFrames, int thumbW, int thumbH);
    bool prepare(ADMImage *src, AVFrame *dst, uint16_t *thumb, uint32_t *hist);

  private:
    const admVkFuncs *vk;
    VkDevice device;
    int qf;
    VkQueue queue;
    AVBufferRef *devRef;
    VkShaderModule shader;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkSampler sampler;
    VkDescriptorPool descPool;
    VkDescriptorSet set;
    VkCommandPool cmdPool;
    VkCommandBuffer cmd;
    VkFence fence;
    bool fencePending;
    admVkBuf nv12, stats;
    int tw, th;
    uint32_t statWgX, statWgY;
    bool failed;

    void release(void);
    bool usableSource(AVFrame *f, int w, int h);
    bool usableTarget(AVFrame *f, int w, int h, int *nbImg);
};

admVkEncodePrep::admVkEncodePrep()
{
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
    set = VK_NULL_HANDLE;
    cmdPool = VK_NULL_HANDLE;
    cmd = VK_NULL_HANDLE;
    fence = VK_NULL_HANDLE;
    fencePending = false;
    memset(&nv12, 0, sizeof(nv12));
    memset(&stats, 0, sizeof(stats));
    tw = th = 0;
    statWgX = statWgY = 0;
    failed = false;
}

admVkEncodePrep::~admVkEncodePrep()
{
    release();
}

/**
    \fn release
*/
void admVkEncodePrep::release(void)
{
    if (vk)
    {
        if (fence && fencePending)
            vk->WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        admVkDestroyBuffer(vk, device, nv12);
        admVkDestroyBuffer(vk, device, stats);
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
    set = VK_NULL_HANDLE;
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
bool admVkEncodePrep::init(AVBufferRef *encFrames, int thumbW, int thumbH)
{
    if (!encFrames || thumbW <= 0 || thumbH <= 0 || thumbW > 256 || thumbH > 256)
        return false;
    if (!admVulkan::canComputeFilter()) // compute on the graphics family, R8 sampled images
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

    AVHWFramesContext *fc = (AVHWFramesContext *)encFrames->data;
    AVVulkanFramesContext *vfc = (AVVulkanFramesContext *)fc->hwctx;
    AVVulkanDeviceContext *hwdev = (AVVulkanDeviceContext *)fc->device_ctx->hwctx;
    if (hwdev->act_dev != device || fc->sw_format != AV_PIX_FMT_NV12)
        return false;
    if (!(vfc->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
    {
        ADM_info("[Vulkan] Encoder frames cannot be written by a copy, no GPU feed\n");
        return false;
    }
    if ((fc->width & 1) || (fc->height & 1))
        return false;

    tw = thumbW;
    th = thumbH;
    statWgX = (tw + WG - 1) / WG;
    statWgY = (th + WG - 1) / WG;

    VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = sizeof(encprep_comp);
    smci.pCode = encprep_comp;
    if (vk->CreateShaderModule(device, &smci, NULL, &shader) != VK_SUCCESS)
        return false;

    VkDescriptorSetLayoutBinding binds[NB_BINDINGS];
    memset(binds, 0, sizeof(binds));
    for (int i = 0; i < NB_BINDINGS; i++)
    {
        binds[i].binding = i;
        binds[i].descriptorType =
            i < NB_INPUTS ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[i].descriptorCount = 1;
        binds[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dlci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = NB_BINDINGS;
    dlci.pBindings = binds;
    if (vk->CreateDescriptorSetLayout(device, &dlci, NULL, &dsl) != VK_SUCCESS)
        return false;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(admVkEncPrepPush)};
    VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &dsl;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vk->CreatePipelineLayout(device, &plci, NULL, &layout) != VK_SUCCESS)
        return false;
    VkComputePipelineCreateInfo cpci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = shader;
    cpci.stage.pName = "main";
    cpci.layout = layout;
    if (vk->CreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe) != VK_SUCCESS)
        return false;

    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vk->CreateSampler(device, &sci, NULL, &sampler) != VK_SUCCESS)
        return false;

    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NB_INPUTS},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
    VkDescriptorPoolCreateInfo dpci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = ps;
    if (vk->CreateDescriptorPool(device, &dpci, NULL, &descPool) != VK_SUCCESS)
        return false;
    VkDescriptorSetAllocateInfo dsai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &dsl;
    if (vk->AllocateDescriptorSets(device, &dsai, &set) != VK_SUCCESS)
        return false;

    // Buffers: the picture size is the encoder's, fixed
    const VkDeviceSize pitch = ((VkDeviceSize)fc->width + 3) & ~(VkDeviceSize)3;
    const VkDeviceSize nvSize = pitch * fc->height * 3 / 2;
    if (!admVkCreateBuffer(vk, device, nv12, nvSize,
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false))
        return false;
    const VkDeviceSize statSize =
        4 * ((VkDeviceSize)tw * th + (VkDeviceSize)statWgX * statWgY * ADM_VK_ENCPREP_HIST_BINS);
    if (!admVkCreateBuffer(vk, device, stats, statSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true))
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
    \fn usableSource
    \brief YUV420P, three R8 images at least w x h, our device, sampled usage, not owned by another queue family
*/
bool admVkEncodePrep::usableSource(AVFrame *f, int w, int h)
{
    if (!f || f->format != AV_PIX_FMT_VULKAN || !f->hw_frames_ctx || !f->data[0])
        return false;
    AVHWFramesContext *hwfc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    AVVulkanFramesContext *vkfc = (AVVulkanFramesContext *)hwfc->hwctx;
    AVVulkanDeviceContext *hwdev = (AVVulkanDeviceContext *)hwfc->device_ctx->hwctx;
    if (hwdev->act_dev != device || hwfc->sw_format != AV_PIX_FMT_YUV420P)
        return false;
    if (f->width != w || f->height != h || hwfc->width < w || hwfc->height < h)
        return false;
    if (!(vkfc->usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return false;
    const AVVkFrame *vkf = (const AVVkFrame *)f->data[0];
    if (nbImages(vkf) != NB_INPUTS)
        return false;
    for (int i = 0; i < NB_INPUTS; i++)
    {
        if (vkfc->format[i] != VK_FORMAT_UNDEFINED && vkfc->format[i] != VK_FORMAT_R8_UNORM)
            return false;
        if (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && (int)vkf->queue_family[i] != qf)
            return false;
    }
    return true;
}

/**
    \fn usableTarget
    \brief NV12 frame of our device, w x h, one multi-planar image or two images
*/
bool admVkEncodePrep::usableTarget(AVFrame *f, int w, int h, int *nbImg)
{
    if (!f || f->format != AV_PIX_FMT_VULKAN || !f->hw_frames_ctx || !f->data[0])
        return false;
    AVHWFramesContext *hwfc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    AVVulkanDeviceContext *hwdev = (AVVulkanDeviceContext *)hwfc->device_ctx->hwctx;
    if (hwdev->act_dev != device || hwfc->sw_format != AV_PIX_FMT_NV12 || hwfc->width != w || hwfc->height != h)
        return false;
    const AVVkFrame *vkf = (const AVVkFrame *)f->data[0];
    int n = nbImages(vkf);
    if (n != 1 && n != 2)
        return false;
    for (int i = 0; i < n; i++)
        if (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && (int)vkf->queue_family[i] != qf)
            return false;
    *nbImg = n;
    return true;
}

/**
    \fn prepare
*/
bool admVkEncodePrep::prepare(ADMImage *src, AVFrame *dst, uint16_t *thumb, uint32_t *hist)
{
    if (failed || !src || !dst || src->refType != ADM_HW_VULKAN || !admVulkan::isOperational())
        return false;
    const int w = src->_width, h = src->_height;
    AVFrame *in = admVulkan::getFrame(src);
    int nbOut = 0;
    if (!usableSource(in, w, h) || !usableTarget(dst, w, h, &nbOut))
        return false;

    AVHWFramesContext *ihw = (AVHWFramesContext *)in->hw_frames_ctx->data;
    AVVulkanFramesContext *ivk = (AVVulkanFramesContext *)ihw->hwctx;
    AVVkFrame *ivf = (AVVkFrame *)in->data[0];
    AVHWFramesContext *ohw = (AVHWFramesContext *)dst->hw_frames_ctx->data;
    AVVulkanFramesContext *ovk = (AVVulkanFramesContext *)ohw->hwctx;
    AVVkFrame *ovf = (AVVkFrame *)dst->data[0];

    VkImageView views[NB_INPUTS] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    bool ok = true;
    for (int i = 0; i < NB_INPUTS && ok; i++)
    {
        VkImageViewUsageCreateInfo uci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        uci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.pNext = &uci;
        vci.image = ivf->img[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8_UNORM;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        ok = vk->CreateImageView(device, &vci, NULL, &views[i]) == VK_SUCCESS;
    }

    VkResult vr = VK_SUCCESS;
    const uint32_t pitch = ((uint32_t)w + 3) & ~3u;
    const VkDeviceSize sizeY = (VkDeviceSize)pitch * h;
    if (ok)
    {
        VkDescriptorImageInfo ii[NB_INPUTS];
        VkDescriptorBufferInfo bi[2] = {{nv12.buf, 0, VK_WHOLE_SIZE}, {stats.buf, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet wr[NB_BINDINGS];
        for (int b = 0; b < NB_BINDINGS; b++)
        {
            VkWriteDescriptorSet x = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            x.dstSet = set;
            x.dstBinding = b;
            x.descriptorCount = 1;
            if (b < NB_INPUTS)
            {
                ii[b].sampler = sampler;
                ii[b].imageView = views[b];
                ii[b].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                x.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                x.pImageInfo = &ii[b];
            }
            else
            {
                x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                x.pBufferInfo = &bi[b - NB_INPUTS];
            }
            wr[b] = x;
        }
        vk->UpdateDescriptorSets(device, NB_BINDINGS, wr, 0, NULL);

        admVkEncPrepPush push;
        push.pass = 0;
        push.w = w;
        push.h = h;
        push.pitch4 = pitch / 4;
        push.offC4 = (int32_t)(sizeY / 4);
        push.tw = tw;
        push.th = th;
        push.histOff = tw * th;

        ivk->lock_frame(ihw, ivf);
        ovk->lock_frame(ohw, ovf);
        vk->ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk->BeginCommandBuffer(cmd, &cbbi);

        // Source to sampled, target to transfer destination (whole content replaced)
        VkImageMemoryBarrier2 bars[NB_INPUTS + 2];
        int nb = 0;
        for (int i = 0; i < NB_INPUTS; i++)
            bars[nb++] =
                admVkImageBarrier(ivf->img[i], ivf->layout[i], ivf->access[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        for (int i = 0; i < nbOut; i++)
            bars[nb++] = admVkImageBarrier(ovf->img[i], VK_IMAGE_LAYOUT_UNDEFINED, ovf->access[i],
                                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                                           VK_ACCESS_2_TRANSFER_WRITE_BIT);
        // No buffer barrier against the previous frame: its fence was waited for before the host read
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = nb;
        di.pImageMemoryBarriers = bars;
        vk->CmdPipelineBarrier2(cmd, &di);

        vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
        vk->CmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vk->CmdDispatch(cmd, ((w + 3) / 4 + WG - 1) / WG, (h / 2 + WG - 1) / WG, 1);
        if (thumb || hist)
        {
            push.pass = 1;
            vk->CmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            vk->CmdDispatch(cmd, statWgX, statWgY, 1);
        }

        // Shader writes -> copy into the encoder frame, and -> host reads of the statistics
        VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_HOST_READ_BIT;
        VkDependencyInfo dm = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dm.memoryBarrierCount = 1;
        dm.pMemoryBarriers = &mb;
        vk->CmdPipelineBarrier2(cmd, &dm);

        VkBufferImageCopy regions[2];
        memset(regions, 0, sizeof(regions));
        for (int p = 0; p < 2; p++)
        {
            VkBufferImageCopy &r = regions[p];
            r.bufferOffset = p ? sizeY : 0;
            r.bufferRowLength = p ? pitch / 2 : pitch; // texels: R8 / R8G8
            r.bufferImageHeight = p ? h / 2 : h;
            r.imageSubresource.aspectMask = nbOut == 1 ? (p ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT)
                                                       : VK_IMAGE_ASPECT_COLOR_BIT;
            r.imageSubresource.layerCount = 1;
            r.imageExtent.width = p ? w / 2 : w;
            r.imageExtent.height = p ? h / 2 : h;
            r.imageExtent.depth = 1;
            vk->CmdCopyBufferToImage(cmd, nv12.buf, ovf->img[nbOut == 1 ? 0 : p], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     1, &r);
        }
        vk->EndCommandBuffer(cmd);

        AVVkFrame *frames[2] = {ivf, ovf};
        int nbs[2] = {NB_INPUTS, nbOut};
        ok = admVkSubmitFrames(vk, device, queue, qf, cmd, fence, 2, frames, nbs, &vr);
        fencePending = ok;
        if (ok)
        {
            for (int i = 0; i < NB_INPUTS; i++)
            {
                ivf->layout[i] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                ivf->access[i] = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            }
            for (int i = 0; i < nbOut; i++) // what av_hwframe_transfer_data leaves too
            {
                ovf->layout[i] = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                ovf->access[i] = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            }
        }
        ovk->unlock_frame(ohw, ovf);
        ivk->unlock_frame(ihw, ivf);
        if (ok)
        {
            vr = vk->WaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
            ok = vr == VK_SUCCESS;
            if (ok)
                fencePending = false;
        }
    }
    for (int i = 0; i < NB_INPUTS; i++)
        if (views[i])
            vk->DestroyImageView(device, views[i], NULL);

    if (vr == VK_ERROR_DEVICE_LOST)
    {
        ADM_error("[Vulkan] Encoder feed: device lost\n");
        admVulkan::markLost();
        failed = true;
    }
    if (!ok)
    {
        if (vr != VK_SUCCESS)
            ADM_warning("[Vulkan] Encoder feed failed (%d)\n", (int)vr);
        return false;
    }

    const uint32_t *st = (const uint32_t *)stats.map;
    if (thumb)
        for (int i = 0; i < tw * th; i++)
            thumb[i] = (uint16_t)st[i];
    if (hist)
    {
        memset(hist, 0, ADM_VK_ENCPREP_HIST_BINS * sizeof(uint32_t));
        const uint32_t *hs = st + tw * th;
        for (uint32_t g = 0; g < statWgX * statWgY; g++)
            for (int b = 0; b < ADM_VK_ENCPREP_HIST_BINS; b++)
                hist[b] += hs[g * ADM_VK_ENCPREP_HIST_BINS + b];
    }
    dst->color_range = src->_range == ADM_COL_RANGE_JPEG ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    return true;
}

namespace admVulkan
{
/**
    \fn createEncodePrep
*/
admVkEncodePrep *createEncodePrep(AVBufferRef *encFrames, int thumbW, int thumbH)
{
    if (!isOperational())
        return NULL;
    admVkEncodePrep *p = new admVkEncodePrep;
    if (!p->init(encFrames, thumbW, thumbH))
    {
        ADM_info("[Vulkan] No GPU encoder feed, Vulkan frames are downloaded and uploaded again\n");
        delete p;
        return NULL;
    }
    return p;
}

void destroyEncodePrep(admVkEncodePrep *p)
{
    delete p;
}

bool prepareEncodeFrame(admVkEncodePrep *p, ADMImage *src, AVFrame *dst, uint16_t *thumb, uint32_t *hist)
{
    if (!p)
        return false;
    return p->prepare(src, dst, thumb, hist);
}
} // namespace admVulkan

#else // no shader compiler: no GPU feed, the encoders download and upload

namespace admVulkan
{
admVkEncodePrep *createEncodePrep(AVBufferRef *encFrames, int thumbW, int thumbH)
{
    (void)encFrames;
    (void)thumbW;
    (void)thumbH;
    return NULL;
}
void destroyEncodePrep(admVkEncodePrep *p)
{
    (void)p;
}
bool prepareEncodeFrame(admVkEncodePrep *p, ADMImage *src, AVFrame *dst, uint16_t *thumb, uint32_t *hist)
{
    (void)p;
    (void)src;
    (void)dst;
    (void)thumb;
    (void)hist;
    return false;
}
} // namespace admVulkan
#endif
// EOF
