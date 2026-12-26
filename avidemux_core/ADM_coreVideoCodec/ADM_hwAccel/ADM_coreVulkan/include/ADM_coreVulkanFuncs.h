/***************************************************************************
    \file ADM_coreVulkanFuncs.h
    \brief Vulkan objects of the shared device and the function dispatch table

    Includes vulkan.h with VK_NO_PROTOTYPES: nothing links against libvulkan,
    every entry point is loaded through FFmpeg's get_proc_addr.
    Window-system specific entry points are stored as PFN_vkVoidFunction so
    that the structure layout does not depend on VK_USE_PLATFORM_* macros;
    the renderer casts them to the proper type.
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
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "ADM_coreVulkan.h"
#include <vulkan/vulkan.h>

// Instance level entry points, all required
#define ADM_VK_INSTANCE_FUNCS(X)                                                                                       \
    X(GetDeviceProcAddr)                                                                                               \
    X(EnumeratePhysicalDevices)                                                                                        \
    X(GetPhysicalDeviceProperties)                                                                                     \
    X(GetPhysicalDeviceMemoryProperties)                                                                               \
    X(GetPhysicalDeviceFormatProperties)

// Instance level entry points, optional (NULL if missing)
#define ADM_VK_INSTANCE_FUNCS_OPT(X)                                                                                   \
    X(GetPhysicalDeviceQueueFamilyProperties)                                                                          \
    X(EnumerateDeviceExtensionProperties)                                                                              \
    X(DestroySurfaceKHR)                                                                                               \
    X(GetPhysicalDeviceSurfaceSupportKHR)                                                                              \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR)                                                                         \
    X(GetPhysicalDeviceSurfaceFormatsKHR)                                                                              \
    X(GetPhysicalDeviceSurfacePresentModesKHR)                                                                         \
    X(GetPhysicalDeviceVideoCapabilitiesKHR)

// Window system surface creation, stored as PFN_vkVoidFunction (optional)
#define ADM_VK_SURFACE_FUNCS(X)                                                                                        \
    X(CreateXlibSurfaceKHR)                                                                                            \
    X(CreateXcbSurfaceKHR)                                                                                             \
    X(CreateWaylandSurfaceKHR)                                                                                         \
    X(CreateWin32SurfaceKHR)

// Device level entry points, required (all core 1.0-1.3)
#define ADM_VK_DEVICE_FUNCS(X)                                                                                         \
    X(GetDeviceQueue2)                                                                                                 \
    X(DeviceWaitIdle)                                                                                                  \
    X(CreateImageView)                                                                                                 \
    X(DestroyImageView)                                                                                                \
    X(CreateSampler)                                                                                                   \
    X(DestroySampler)                                                                                                  \
    X(CreateShaderModule)                                                                                              \
    X(DestroyShaderModule)                                                                                             \
    X(CreatePipelineLayout)                                                                                            \
    X(DestroyPipelineLayout)                                                                                           \
    X(CreateGraphicsPipelines)                                                                                         \
    X(CreateComputePipelines)                                                                                          \
    X(DestroyPipeline)                                                                                                 \
    X(CreateDescriptorSetLayout)                                                                                       \
    X(DestroyDescriptorSetLayout)                                                                                      \
    X(CreateDescriptorPool)                                                                                            \
    X(DestroyDescriptorPool)                                                                                           \
    X(AllocateDescriptorSets)                                                                                          \
    X(UpdateDescriptorSets)                                                                                            \
    X(CreateCommandPool)                                                                                               \
    X(DestroyCommandPool)                                                                                              \
    X(AllocateCommandBuffers)                                                                                          \
    X(FreeCommandBuffers)                                                                                              \
    X(BeginCommandBuffer)                                                                                              \
    X(EndCommandBuffer)                                                                                                \
    X(ResetCommandBuffer)                                                                                              \
    X(CmdPipelineBarrier2)                                                                                             \
    X(CmdBeginRendering)                                                                                               \
    X(CmdEndRendering)                                                                                                 \
    X(CmdBindPipeline)                                                                                                 \
    X(CmdBindDescriptorSets)                                                                                           \
    X(CmdPushConstants)                                                                                                \
    X(CmdSetViewport)                                                                                                  \
    X(CmdSetScissor)                                                                                                   \
    X(CmdDraw)                                                                                                         \
    X(CmdDispatch)                                                                                                     \
    X(CmdCopyBuffer)                                                                                                   \
    X(CmdCopyBufferToImage)                                                                                            \
    X(CmdCopyImageToBuffer)                                                                                            \
    X(CmdClearColorImage)                                                                                              \
    X(QueueSubmit2)                                                                                                    \
    X(QueueWaitIdle)                                                                                                   \
    X(CreateFence)                                                                                                     \
    X(DestroyFence)                                                                                                    \
    X(WaitForFences)                                                                                                   \
    X(ResetFences)                                                                                                     \
    X(GetFenceStatus)                                                                                                  \
    X(CreateSemaphore)                                                                                                 \
    X(DestroySemaphore)                                                                                                \
    X(WaitSemaphores)                                                                                                  \
    X(CreateBuffer)                                                                                                    \
    X(DestroyBuffer)                                                                                                   \
    X(CreateImage)                                                                                                     \
    X(DestroyImage)                                                                                                    \
    X(AllocateMemory)                                                                                                  \
    X(FreeMemory)                                                                                                      \
    X(MapMemory)                                                                                                       \
    X(UnmapMemory)                                                                                                     \
    X(BindBufferMemory)                                                                                                \
    X(BindImageMemory)                                                                                                 \
    X(GetBufferMemoryRequirements)                                                                                     \
    X(InvalidateMappedMemoryRanges)                                                                                    \
    X(GetImageMemoryRequirements)

// Device level entry points, optional (swapchain)
#define ADM_VK_DEVICE_FUNCS_OPT(X)                                                                                     \
    X(CreateSwapchainKHR)                                                                                              \
    X(DestroySwapchainKHR)                                                                                             \
    X(GetSwapchainImagesKHR)                                                                                           \
    X(AcquireNextImageKHR)                                                                                             \
    X(QueuePresentKHR)

// winbase.h defines CreateSemaphore -> CreateSemaphoreA, which collides with admVkFuncs::CreateSemaphore
#ifdef CreateSemaphore
#undef CreateSemaphore
#endif

/**
    \struct admVkFuncs
    \brief Dispatch table, fields are named after the function without the "vk" prefix
*/
typedef struct
{
#define ADM_VK_DECL(name) PFN_vk##name name;
#define ADM_VK_DECL_VOID(name) PFN_vkVoidFunction name;
    ADM_VK_INSTANCE_FUNCS(ADM_VK_DECL)
    ADM_VK_INSTANCE_FUNCS_OPT(ADM_VK_DECL)
    ADM_VK_SURFACE_FUNCS(ADM_VK_DECL_VOID)
    ADM_VK_DEVICE_FUNCS(ADM_VK_DECL)
    ADM_VK_DEVICE_FUNCS_OPT(ADM_VK_DECL)
#undef ADM_VK_DECL
#undef ADM_VK_DECL_VOID
    bool requiredLoaded;  ///< every required instance and device function is present
    bool swapchainLoaded; ///< surface queries + swapchain functions are present
} admVkFuncs;

/**
    \struct admVkDevice
    \brief The shared device, valid while admVulkan::isOperational()
*/
typedef struct
{
    VkInstance instance;
    VkPhysicalDevice physicalDevice;
    VkDevice device;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr;
    const VkAllocationCallbacks *alloc;
    VkDeviceQueueCreateFlags queueFlags; ///< pass to vkGetDeviceQueue2
    uint32_t apiVersion;
    const admVkFuncs *vk;
} admVkDevice;

namespace admVulkan
{
/// NULL if not operational
ADM_COREVULKAN6_EXPORT const admVkDevice *getDevice(void);
/// vkGetDeviceQueue2 with the flags the device was created with, VK_NULL_HANDLE on error
ADM_COREVULKAN6_EXPORT VkQueue getQueue(int family, int index);
/// Memory type index matching typeBits with all 'props' flags, -1 if none
ADM_COREVULKAN6_EXPORT int findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props);
} // namespace admVulkan

// EOF
