/***************************************************************************
    \file ADM_coreVulkanUtil.cpp
    \brief Small helpers shared by the GPU frame converter and the compute filters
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
#include "ADM_coreVulkan_internal.h"
#include "ADM_default.h"
#include <string.h>

extern "C"
{
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_vulkan.h"
}

/**
    \fn admVkCreateBuffer
*/
bool admVkCreateBuffer(const admVkFuncs *vk, VkDevice device, admVkBuf &b, VkDeviceSize size, VkBufferUsageFlags usage,
                       bool host)
{
    admVkDestroyBuffer(vk, device, b);
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk->CreateBuffer(device, &bci, NULL, &b.buf) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req;
    vk->GetBufferMemoryRequirements(device, b.buf, &req);
    int type;
    if (host)
        type = admVulkan::findMemoryType(req.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    else
    {
        type = admVulkan::findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type < 0)
            type = admVulkan::findMemoryType(req.memoryTypeBits, 0);
    }
    if (type < 0)
    {
        vk->DestroyBuffer(device, b.buf, NULL);
        b.buf = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (vk->AllocateMemory(device, &mai, NULL, &b.mem) != VK_SUCCESS)
    {
        vk->DestroyBuffer(device, b.buf, NULL);
        b.buf = VK_NULL_HANDLE;
        return false;
    }
    if (vk->BindBufferMemory(device, b.buf, b.mem, 0) != VK_SUCCESS ||
        (host && vk->MapMemory(device, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map) != VK_SUCCESS))
    {
        admVkDestroyBuffer(vk, device, b);
        return false;
    }
    b.size = size;
    return true;
}

/**
    \fn admVkDestroyBuffer
*/
void admVkDestroyBuffer(const admVkFuncs *vk, VkDevice device, admVkBuf &b)
{
    if (b.map)
        vk->UnmapMemory(device, b.mem);
    if (b.buf)
        vk->DestroyBuffer(device, b.buf, NULL);
    if (b.mem)
        vk->FreeMemory(device, b.mem, NULL);
    memset(&b, 0, sizeof(b));
}

/**
    \fn admVkImageBarrier
*/
VkImageMemoryBarrier2 admVkImageBarrier(VkImage img, VkImageLayout oldLayout, VkAccessFlags2 srcAccess,
                                        VkImageLayout newLayout, VkPipelineStageFlags2 dstStage,
                                        VkAccessFlags2 dstAccess)
{
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = srcAccess;
    b.dstStageMask = dstStage;
    b.dstAccessMask = dstAccess;
    b.oldLayout = oldLayout;
    b.newLayout = newLayout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    return b;
}

/**
    \fn admVkSubmitFrames
*/
bool admVkSubmitFrames(const admVkFuncs *vk, VkDevice device, VkQueue queue, int qf, VkCommandBuffer cmd, VkFence fence,
                       int nbFrames, AVVkFrame *const *frames, const int *nbImgs, VkResult *result)
{
    enum
    {
        MAX_SEMS = 12
    };
    VkSemaphoreSubmitInfo waits[MAX_SEMS], signals[MAX_SEMS];
    int n = 0;
    for (int f = 0; f < nbFrames; f++)
        for (int i = 0; i < nbImgs[f]; i++)
        {
            ADM_assert(n < MAX_SEMS);
            VkSemaphoreSubmitInfo s = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            s.semaphore = frames[f]->sem[i];
            s.value = frames[f]->sem_value[i];
            s.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            waits[n] = s;
            s.value++;
            signals[n] = s;
            n++;
        }
    VkCommandBufferSubmitInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = n;
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = n;
    si.pSignalSemaphoreInfos = signals;
    vk->ResetFences(device, 1, &fence);
    admVulkan::lockQueue(qf, 0);
    VkResult r = vk->QueueSubmit2(queue, 1, &si, fence);
    admVulkan::unlockQueue(qf, 0);
    *result = r;
    if (r != VK_SUCCESS)
        return false;
    for (int f = 0; f < nbFrames; f++)
        for (int i = 0; i < nbImgs[f]; i++)
            frames[f]->sem_value[i]++;
    return true;
}
// EOF
