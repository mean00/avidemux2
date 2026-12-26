/***************************************************************************
    \file ADM_coreVulkanFrame.cpp
    \brief ADMImage hw reference for AV_PIX_FMT_VULKAN frames

    Unlike the other hw decoders there is no back pointer to the decoder:
    the AVFrame reference keeps the AVHWFramesContext and the device alive,
    so an image in the editor cache stays valid after the decoder is gone.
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
#include "ADM_colorspace.h"
#include "ADM_coreVulkan_internal.h"
#include "ADM_default.h"
#include "ADM_image.h"
#include "ADM_threads.h"
#include <atomic>

extern "C"
{
#include "libavutil/frame.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_vulkan.h"
#include "libavutil/pixdesc.h"
}

/**
    \struct ADM_vkFrameRef
*/
typedef struct
{
    AVFrame *frame; ///< av_frame_ref of the AV_PIX_FMT_VULKAN frame
    std::atomic<int> refCount;
} ADM_vkFrameRef;

namespace
{
std::atomic<int> liveRefs(0);
std::atomic<bool> downloadLogged(false);

/**
    \class vkDownloader
    \brief Converters cached per size/format; a download may run on the filter thread
*/
class vkDownloader
{
  public:
    admMutex lock;
    ADMColorScalerSimple *scaler;
    int w, h;
    ADM_pixelFormat from;
    vkDownloader() : lock("Vulkan download"), scaler(NULL), w(0), h(0), from(ADM_PIXFRMT_INVALID)
    {
    }
    ~vkDownloader()
    {
        delete scaler;
    }
    ADMColorScalerSimple *get(int width, int height, ADM_pixelFormat f)
    {
        if (scaler && (w != width || h != height || from != f))
        {
            delete scaler;
            scaler = NULL;
        }
        if (!scaler)
        {
            scaler = new ADMColorScalerSimple(width, height, f, ADM_PIXFRMT_YV12);
            w = width;
            h = height;
            from = f;
        }
        return scaler;
    }
};
vkDownloader downloader;

bool vkMarkUsed(void *instance, void *cookie)
{
    (void)instance;
    ADM_vkFrameRef *ref = (ADM_vkFrameRef *)cookie;
    ADM_assert(ref);
    ref->refCount++;
    return true;
}

bool vkMarkUnused(void *instance, void *cookie)
{
    (void)instance;
    ADM_vkFrameRef *ref = (ADM_vkFrameRef *)cookie;
    ADM_assert(ref);
    int left = --ref->refCount;
    if (left > 0)
        return false;
    if (left < 0)
    {
        ADM_warning("[Vulkan] frame ref already released\n");
        return false;
    }
    av_frame_free(&ref->frame);
    delete ref;
    liveRefs--;
    return true;
}

/**
    \class vkGpuCopy
    \brief Download through our own vkCmdCopyImageToBuffer into a host-cached staging buffer.

    FFmpeg's av_hwframe_transfer_data() is slow here on most GPUs:
    - with ReBAR or unified memory (every non-NVIDIA driver) it uses VK_EXT_host_image_copy,
      i.e. the CPU reads (and detiles) the image straight from uncached device memory;
    - otherwise it imports a freshly malloc'ed frame as host memory for every download.
    The GPU copy engine writes linear data into cached system memory, which the CPU then reads
    at memory speed and converts to YV12 in one pass. All resources are kept between frames.
    Protected by downloader.lock.
*/
class vkGpuCopy
{
  public:
    VkDevice device;
    const admVkFuncs *vk;
    int qf;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkBuffer buf;
    VkDeviceMemory mem;
    VkDeviceSize size;
    bool coherent;
    uint8_t *mapped;
    bool failed; ///< setup failed once: keep using FFmpeg's path

    vkGpuCopy()
        : device(VK_NULL_HANDLE), vk(NULL), qf(-1), queue(VK_NULL_HANDLE), pool(VK_NULL_HANDLE), cmd(VK_NULL_HANDLE),
          fence(VK_NULL_HANDLE), buf(VK_NULL_HANDLE), mem(VK_NULL_HANDLE), size(0), coherent(false), mapped(NULL),
          failed(false)
    {
    }
    void releaseBuffer(void)
    {
        if (mapped)
            vk->UnmapMemory(device, mem);
        mapped = NULL;
        if (buf)
            vk->DestroyBuffer(device, buf, NULL);
        buf = VK_NULL_HANDLE;
        if (mem)
            vk->FreeMemory(device, mem, NULL);
        mem = VK_NULL_HANDLE;
        size = 0;
    }
    void release(void)
    {
        if (!device)
            return;
        releaseBuffer();
        if (fence)
            vk->DestroyFence(device, fence, NULL);
        if (pool)
            vk->DestroyCommandPool(device, pool, NULL); // frees cmd
        fence = VK_NULL_HANDLE;
        pool = VK_NULL_HANDLE;
        cmd = VK_NULL_HANDLE;
        queue = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
        vk = NULL;
    }
    bool setup(void)
    {
        if (device)
            return true;
        if (failed)
            return false;
        const admVkDevice *dev = admVulkan::getDevice();
        int family = admVulkan::graphicsQueueFamily(); // graphics queues always support transfers
        if (!dev || !dev->vk || family < 0)
        {
            failed = true;
            return false;
        }
        device = dev->device;
        vk = dev->vk;
        qf = family;
        queue = admVulkan::getQueue(qf, 0);
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = qf;
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        bool ok = queue != VK_NULL_HANDLE && vk->CreateCommandPool(device, &pci, NULL, &pool) == VK_SUCCESS;
        if (ok)
        {
            VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            ok = vk->AllocateCommandBuffers(device, &ai, &cmd) == VK_SUCCESS;
        }
        if (ok)
            ok = vk->CreateFence(device, &fci, NULL, &fence) == VK_SUCCESS;
        if (!ok)
        {
            ADM_warning("[Vulkan] Cannot set up GPU copy for downloads, using FFmpeg's path\n");
            release();
            failed = true;
        }
        return ok;
    }
    bool ensureBuffer(VkDeviceSize need)
    {
        if (buf && size >= need)
            return true;
        releaseBuffer();
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = need;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vk->CreateBuffer(device, &bci, NULL, &buf) != VK_SUCCESS)
        {
            buf = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements req;
        vk->GetBufferMemoryRequirements(device, buf, &req);
        // Cached memory is what makes the CPU read fast; uncached would be as slow as before
        const VkMemoryPropertyFlags tries[3] = {
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        int type = -1;
        int t;
        for (t = 0; t < 3 && type < 0; t++)
            type = admVulkan::findMemoryType(req.memoryTypeBits, tries[t]);
        if (type < 0)
        {
            releaseBuffer();
            return false;
        }
        if (t == 3)
            ADM_warning("[Vulkan] No host-cached memory for downloads, they may be slow\n");
        coherent = (t != 2);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type;
        void *ptr = NULL;
        if (vk->AllocateMemory(device, &mai, NULL, &mem) != VK_SUCCESS)
        {
            mem = VK_NULL_HANDLE;
            releaseBuffer();
            return false;
        }
        if (vk->BindBufferMemory(device, buf, mem, 0) != VK_SUCCESS ||
            vk->MapMemory(device, mem, 0, VK_WHOLE_SIZE, 0, &ptr) != VK_SUCCESS)
        {
            releaseBuffer();
            return false;
        }
        mapped = (uint8_t *)ptr;
        size = need;
        return true;
    }
};
vkGpuCopy gpuCopy;

/**
    \fn highBytePlane
    \brief 16-bit MSB-aligned samples (P010/P012) -> 8 bits
*/
void highBytePlane(uint8_t *dst, int dstStride, const uint8_t *src, int srcStride, int w, int h)
{
    for (int y = 0; y < h; y++)
    {
        const uint16_t *s = (const uint16_t *)(src + (size_t)y * srcStride);
        uint8_t *d = dst + (size_t)y * dstStride;
        for (int x = 0; x < w; x++)
            d[x] = (uint8_t)(s[x] >> 8);
    }
}

void highByteUV(uint8_t *u, int uStride, uint8_t *v, int vStride, const uint8_t *src, int srcStride, int w, int h)
{
    for (int y = 0; y < h; y++)
    {
        const uint16_t *s = (const uint16_t *)(src + (size_t)y * srcStride);
        uint8_t *du = u + (size_t)y * uStride;
        uint8_t *dv = v + (size_t)y * vStride;
        for (int x = 0; x < w; x++)
        {
            du[x] = (uint8_t)(s[2 * x] >> 8);
            dv[x] = (uint8_t)(s[2 * x + 1] >> 8);
        }
    }
}

void copyPlane8(uint8_t *dst, int dstStride, const uint8_t *src, int srcStride, int w, int h)
{
    for (int y = 0; y < h; y++)
        memcpy(dst + (size_t)y * dstStride, src + (size_t)y * srcStride, w);
}

/**
    \fn gpuDownload
    \brief Fast path. Returns false (nothing changed) when the frame can't take it: the caller
           then uses av_hwframe_transfer_data. Call with downloader.lock held.
*/
bool gpuDownload(ADMImage *image, AVFrame *f)
{
    if (!f->hw_frames_ctx || !gpuCopy.setup())
        return false;
    AVHWFramesContext *hwfc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    AVVulkanFramesContext *vkfc = (AVVulkanFramesContext *)hwfc->hwctx;
    AVVulkanDeviceContext *hwdev = (AVVulkanDeviceContext *)hwfc->device_ctx->hwctx;
    if (hwdev->act_dev != gpuCopy.device)
        return false; // frame from another device
    if (!(vkfc->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return false;

    int bytes;  // per sample
    int planes; // 2: Y + interleaved UV, 3: Y U V
    switch (hwfc->sw_format)
    {
    case AV_PIX_FMT_NV12:
        bytes = 1;
        planes = 2;
        break;
    case AV_PIX_FMT_P010:
    case AV_PIX_FMT_P012:
    case AV_PIX_FMT_P016:
        bytes = 2;
        planes = 2;
        break;
    case AV_PIX_FMT_YUV420P:
        bytes = 1;
        planes = 3;
        break;
    default:
        return false;
    }

    AVVkFrame *vkf = (AVVkFrame *)f->data[0];
    int nbImg = 0;
    while (nbImg < AV_NUM_DATA_POINTERS && vkf->img[nbImg])
        nbImg++;
    if (nbImg != 1 && nbImg != planes)
        return false;
    for (int i = 0; i < nbImg; i++)
        if (vkf->queue_family[i] != VK_QUEUE_FAMILY_IGNORED && (int)vkf->queue_family[i] != gpuCopy.qf)
            return false; // exclusively owned by another family: no release barrier from here

    const int w = image->_width;
    const int h = image->_height;
    if (w <= 0 || h <= 0 || (w & 1) || (h & 1) || w > hwfc->width || h > hwfc->height)
        return false; // odd sizes: FFmpeg's path
    const int cw = w / 2, ch = h / 2;

    // Tightly packed planes in the staging buffer, offsets aligned for any texel size
    VkBufferImageCopy reg[3];
    VkDeviceSize off = 0;
    for (int p = 0; p < planes; p++)
    {
        int pw = p ? cw : w;
        int ph = p ? ch : h;
        int texel = bytes * ((planes == 2 && p == 1) ? 2 : 1);
        VkBufferImageCopy r = {};
        r.bufferOffset = off;
        r.imageSubresource.aspectMask =
            nbImg == 1 ? (VkImageAspectFlags)(VK_IMAGE_ASPECT_PLANE_0_BIT << p) : VK_IMAGE_ASPECT_COLOR_BIT;
        r.imageSubresource.layerCount = 1;
        r.imageExtent.width = pw;
        r.imageExtent.height = ph;
        r.imageExtent.depth = 1;
        reg[p] = r;
        off += ((VkDeviceSize)pw * ph * texel + 255) & ~(VkDeviceSize)255;
    }
    if (!gpuCopy.ensureBuffer(off))
        return false;

    const admVkFuncs *vk = gpuCopy.vk;
    VkCommandBuffer cmd = gpuCopy.cmd;

    // Frame lock for record + submit: layout and semaphore value must not change meanwhile
    vkfc->lock_frame(hwfc, vkf);
    vk->ResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk->BeginCommandBuffer(cmd, &bi);

    VkImageMemoryBarrier2 bars[3];
    for (int i = 0; i < nbImg; i++)
    {
        VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = vkf->access[i];
        b.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        b.oldLayout = vkf->layout[i];
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = vkf->img[i];
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = 1;
        bars[i] = b;
    }
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = nbImg;
    di.pImageMemoryBarriers = bars;
    vk->CmdPipelineBarrier2(cmd, &di);

    for (int p = 0; p < planes; p++)
        vk->CmdCopyImageToBuffer(cmd, vkf->img[nbImg == 1 ? 0 : p], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, gpuCopy.buf,
                                 1, &reg[p]);

    // Make the copy visible to the host
    VkMemoryBarrier2 hb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    hb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    hb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    hb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    hb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo hdi = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    hdi.memoryBarrierCount = 1;
    hdi.pMemoryBarriers = &hb;
    vk->CmdPipelineBarrier2(cmd, &hdi);
    vk->EndCommandBuffer(cmd);

    VkSemaphoreSubmitInfo waits[3], signals[3];
    for (int i = 0; i < nbImg; i++)
    {
        VkSemaphoreSubmitInfo sw = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        sw.semaphore = vkf->sem[i];
        sw.value = vkf->sem_value[i];
        sw.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        waits[i] = sw;
        sw.value = vkf->sem_value[i] + 1;
        signals[i] = sw;
    }
    VkCommandBufferSubmitInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = nbImg;
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = nbImg;
    si.pSignalSemaphoreInfos = signals;

    vk->ResetFences(gpuCopy.device, 1, &gpuCopy.fence);
    admVulkan::lockQueue(gpuCopy.qf, 0);
    VkResult r = vk->QueueSubmit2(gpuCopy.queue, 1, &si, gpuCopy.fence);
    admVulkan::unlockQueue(gpuCopy.qf, 0);
    if (r == VK_SUCCESS)
    {
        for (int i = 0; i < nbImg; i++)
        {
            vkf->sem_value[i]++;
            vkf->layout[i] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            vkf->access[i] = VK_ACCESS_2_TRANSFER_READ_BIT;
        }
    }
    vkfc->unlock_frame(hwfc, vkf);
    if (r != VK_SUCCESS)
    {
        ADM_warning("[Vulkan] Download submit failed (%d), using FFmpeg's path\n", (int)r);
        if (r == VK_ERROR_DEVICE_LOST)
            admVulkan::markLost();
        return false;
    }
    r = vk->WaitForFences(gpuCopy.device, 1, &gpuCopy.fence, VK_TRUE, UINT64_MAX);
    if (r != VK_SUCCESS)
    {
        ADM_error("[Vulkan] Download wait failed (%d)\n", (int)r);
        if (r == VK_ERROR_DEVICE_LOST)
            admVulkan::markLost();
        return false;
    }
    if (!gpuCopy.coherent)
    {
        VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        mr.memory = gpuCopy.mem;
        mr.size = VK_WHOLE_SIZE;
        vk->InvalidateMappedMemoryRanges(gpuCopy.device, 1, &mr);
    }

    // Staging buffer -> YV12 in one pass
    const uint8_t *y = gpuCopy.mapped + reg[0].bufferOffset;
    const uint8_t *c1 = gpuCopy.mapped + reg[1].bufferOffset;
    uint8_t *du = image->GetWritePtr(PLANAR_U);
    uint8_t *dv = image->GetWritePtr(PLANAR_V);
    int pu = image->GetPitch(PLANAR_U);
    int pv = image->GetPitch(PLANAR_V);
    if (planes == 3)
    {
        copyPlane8(image->GetWritePtr(PLANAR_Y), image->GetPitch(PLANAR_Y), y, w, w, h);
        copyPlane8(du, pu, c1, cw, cw, ch);
        copyPlane8(dv, pv, gpuCopy.mapped + reg[2].bufferOffset, cw, cw, ch);
    }
    else if (bytes == 1)
    {
        image->convertFromNV12((uint8_t *)y, (uint8_t *)c1, w, 2 * cw);
    }
    else
    {
        highBytePlane(image->GetWritePtr(PLANAR_Y), image->GetPitch(PLANAR_Y), y, 2 * w, w, h);
        highByteUV(du, pu, dv, pv, c1, 4 * cw, cw, ch);
    }
    return true;
}

/**
    \fn vkDownload
    \brief GPU -> YV12 in image
*/
bool vkDownload(ADMImage *image, void *instance, void *cookie)
{
    (void)instance;
    ADM_vkFrameRef *ref = (ADM_vkFrameRef *)cookie;
    ADM_assert(ref);
    ADM_assert(image);
    if (!downloadLogged.exchange(true))
        ADM_info("[Vulkan] Downloading frames from GPU (logged once)\n");

    downloader.lock.lock();
    bool fast = gpuDownload(image, ref->frame);
    downloader.lock.unlock();
    if (fast)
        return true;

    AVFrame *tmp = av_frame_alloc();
    if (!tmp)
        return false;
    // format left unset: FFmpeg downloads to the frames context sw_format
    int ret = av_hwframe_transfer_data(tmp, ref->frame, 0);
    if (ret < 0)
    {
        char er[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_make_error_string(er, AV_ERROR_MAX_STRING_SIZE, ret);
        ADM_error("[Vulkan] Error %d downloading frame (\"%s\")\n", ret, er);
        av_frame_free(&tmp);
        return false;
    }

    ADM_pixelFormat from = ADM_PIXFRMT_INVALID;
    int nbPlanes = 2;
    switch (tmp->format)
    {
    case AV_PIX_FMT_NV12:
        from = ADM_PIXFRMT_NV12;
        break;
    case AV_PIX_FMT_P010:
        from = ADM_PIXFRMT_NV12_10BITS;
        break;
    case AV_PIX_FMT_YUV420P:
        from = ADM_PIXFRMT_YV12;
        nbPlanes = 3;
        break;
    default:
        ADM_warning("[Vulkan] Unhandled download format %d (%s)\n", tmp->format,
                    av_get_pix_fmt_name((AVPixelFormat)tmp->format));
        av_frame_free(&tmp);
        return false;
    }

    ADMImageRef src(image->_width, image->_height);
    src._pixfrmt = from;
    for (int i = 0; i < 3; i++)
    {
        src._planes[i] = (i < nbPlanes) ? tmp->data[i] : NULL;
        src._planeStride[i] = (i < nbPlanes) ? tmp->linesize[i] : 0;
    }
    if (from == ADM_PIXFRMT_YV12)
    { // ADM order is Y,V,U internally for YV12 refs: use the accessor-independent layout
        src._planes[1] = tmp->data[2];
        src._planeStride[1] = tmp->linesize[2];
        src._planes[2] = tmp->data[1];
        src._planeStride[2] = tmp->linesize[1];
    }
    downloader.lock.lock();
    ADMColorScalerSimple *s = downloader.get(image->_width, image->_height, from);
    bool r = s->convertImage(&src, image);
    downloader.lock.unlock();
    av_frame_free(&tmp);
    return r;
}
} // namespace

namespace admVulkan
{
/**
    \fn attachFrame
*/
bool attachFrame(ADMImage *out, AVFrame *f)
{
    if (!f || f->format != AV_PIX_FMT_VULKAN || !f->hw_frames_ctx || !f->data[0])
        return false;
    ADM_vkFrameRef *ref = new ADM_vkFrameRef;
    ref->frame = av_frame_alloc();
    if (!ref->frame || av_frame_ref(ref->frame, f) < 0)
    {
        av_frame_free(&ref->frame);
        delete ref;
        return false;
    }
    ref->refCount = 1;
    liveRefs++;
    out->hwDecRefCount(); // release what out held before
    out->refType = ADM_HW_VULKAN;
    out->refDescriptor.refCodec = NULL;
    out->refDescriptor.refHwImage = ref;
    out->refDescriptor.refMarkUsed = vkMarkUsed;
    out->refDescriptor.refMarkUnused = vkMarkUnused;
    out->refDescriptor.refDownload = vkDownload;
    return true;
}

AVFrame *getFrame(ADMImage *image)
{
    if (!image || image->refType != ADM_HW_VULKAN || !image->refDescriptor.refHwImage)
        return NULL;
    return ((ADM_vkFrameRef *)image->refDescriptor.refHwImage)->frame;
}

int liveFrameRefs(void)
{
    return liveRefs;
}
} // namespace admVulkan

/**
    \fn admVkDownloadRelease
    \brief Free the GPU copy resources, before the shared device is released
*/
void admVkDownloadRelease(void)
{
    downloader.lock.lock();
    gpuCopy.release();
    gpuCopy.failed = true; // no re-creation during shutdown
    downloader.lock.unlock();
}
// EOF
