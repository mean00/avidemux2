/***************************************************************************
    \file ADM_coreVulkan_internal.h
    \brief Private helpers of ADM_coreVulkan6
 ***************************************************************************/
#pragma once
#include "ADM_coreVulkanFuncs.h"

/// Load the dispatch table. Returns false if a required function is missing.
bool admVkLoadFuncs(admVkFuncs *f, VkInstance inst, VkDevice dev, PFN_vkGetInstanceProcAddr gipa);
/// Free the download path's Vulkan objects (ADM_coreVulkanFrame.cpp), before the device goes away
void admVkDownloadRelease(void);
