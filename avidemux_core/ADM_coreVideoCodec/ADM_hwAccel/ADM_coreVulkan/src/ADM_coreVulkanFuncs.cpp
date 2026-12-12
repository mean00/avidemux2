/***************************************************************************
    \file ADM_coreVulkanFuncs.cpp
    \brief Load the Vulkan dispatch table through FFmpeg's get_proc_addr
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
#include "ADM_default.h"
#include "ADM_coreVulkan_internal.h"

/**
    \fn admVkLoadFuncs
*/
bool admVkLoadFuncs(admVkFuncs *f, VkInstance inst, VkDevice dev, PFN_vkGetInstanceProcAddr gipa)
{
    memset(f, 0, sizeof(*f));
    if (!gipa || !inst || !dev)
        return false;
    bool ok = true;
#define LOAD_INST(name)                                                                                                \
    f->name = (PFN_vk##name)gipa(inst, "vk" #name);                                                                    \
    if (!f->name)                                                                                                      \
    {                                                                                                                  \
        ADM_warning("[Vulkan] missing instance function vk" #name "\n");                                               \
        ok = false;                                                                                                    \
    }
#define LOAD_INST_OPT(name) f->name = (PFN_vk##name)gipa(inst, "vk" #name);
#define LOAD_INST_VOID(name) f->name = gipa(inst, "vk" #name);
    ADM_VK_INSTANCE_FUNCS(LOAD_INST)
    ADM_VK_INSTANCE_FUNCS_OPT(LOAD_INST_OPT)
    ADM_VK_SURFACE_FUNCS(LOAD_INST_VOID)
    if (!f->GetDeviceProcAddr)
        return false;
#define LOAD_DEV(name)                                                                                                 \
    f->name = (PFN_vk##name)f->GetDeviceProcAddr(dev, "vk" #name);                                                     \
    if (!f->name)                                                                                                      \
    {                                                                                                                  \
        ADM_warning("[Vulkan] missing device function vk" #name "\n");                                                 \
        ok = false;                                                                                                    \
    }
#define LOAD_DEV_OPT(name) f->name = (PFN_vk##name)f->GetDeviceProcAddr(dev, "vk" #name);
    ADM_VK_DEVICE_FUNCS(LOAD_DEV)
    ADM_VK_DEVICE_FUNCS_OPT(LOAD_DEV_OPT)
#undef LOAD_INST
#undef LOAD_INST_OPT
#undef LOAD_INST_VOID
#undef LOAD_DEV
#undef LOAD_DEV_OPT
    f->requiredLoaded = ok;
    f->swapchainLoaded = f->DestroySurfaceKHR && f->GetPhysicalDeviceSurfaceSupportKHR &&
                         f->GetPhysicalDeviceSurfaceCapabilitiesKHR && f->GetPhysicalDeviceSurfaceFormatsKHR &&
                         f->GetPhysicalDeviceSurfacePresentModesKHR && f->CreateSwapchainKHR &&
                         f->DestroySwapchainKHR && f->GetSwapchainImagesKHR && f->AcquireNextImageKHR &&
                         f->QueuePresentKHR;
    return ok;
}
// EOF
