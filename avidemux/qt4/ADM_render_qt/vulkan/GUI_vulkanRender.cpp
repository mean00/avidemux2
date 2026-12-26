/***************************************************************************
    \file GUI_vulkanRender.cpp
    \brief Vulkan video renderer: swapchain on the preview widget

    The window system specific bits (VK_USE_PLATFORM_*) are confined to this
    file, the build sets them on this translation unit only.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// winbase.h defines CreateSemaphore -> CreateSemaphoreA, which collides with admVkFuncs::CreateSemaphore
#undef CreateSemaphore
#endif
#include "ADM_coreVulkanFuncs.h" // pulls vulkan.h with the platform headers enabled for this TU
#include "ADM_default.h"
#include "GUI_vulkanRender.h"
#include <stdlib.h>
#include <string.h>

#if defined(VK_USE_PLATFORM_XLIB_KHR)
#include <vulkan/vulkan_xlib.h>
#endif

/**
    \fn spawnVulkanRender
*/
VideoRenderBase *spawnVulkanRender(void)
{
    return new vulkanRender();
}

vulkanRender::vulkanRender(void)
{
    dev = NULL;
    surface = VK_NULL_HANDLE;
    swapchain = VK_NULL_HANDLE;
    swapFormat = VK_FORMAT_UNDEFINED;
    swapColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    presentMode = VK_PRESENT_MODE_FIFO_KHR;
    extent.width = extent.height = 0;
    nbImages = 0;
    memset(images, 0, sizeof(images));
    memset(views, 0, sizeof(views));
    memset(doneSem, 0, sizeof(doneSem));
    memset(acquireSem, 0, sizeof(acquireSem));
    frame = 0;
    needRecreate = false;
    last = NULL;
    lastValid = false;
    memset(&info, 0, sizeof(info));
}

vulkanRender::~vulkanRender()
{
    stop();
}

/**
    \fn createSurface
*/
bool vulkanRender::createSurface(void)
{
    const admVkFuncs *vk = dev->vk;
    VkResult r = VK_ERROR_EXTENSION_NOT_PRESENT;
#if defined(_WIN32)
    if (vk->CreateWin32SurfaceKHR && info.display)
    {
        VkWin32SurfaceCreateInfoKHR ci = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        ci.hinstance = GetModuleHandle(NULL);
        ci.hwnd = (HWND)info.display;
        r = ((PFN_vkCreateWin32SurfaceKHR)vk->CreateWin32SurfaceKHR)(dev->instance, &ci, dev->alloc, &surface);
    }
#else
#if defined(VK_USE_PLATFORM_WAYLAND_KHR)
    if (info.windowOpaquePointer && info.display && vk->CreateWaylandSurfaceKHR)
    {
        VkWaylandSurfaceCreateInfoKHR ci = {VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR};
        ci.display = (struct wl_display *)info.display;
        ci.surface = (struct wl_surface *)info.windowOpaquePointer;
        r = ((PFN_vkCreateWaylandSurfaceKHR)vk->CreateWaylandSurfaceKHR)(dev->instance, &ci, dev->alloc, &surface);
        if (r == VK_SUCCESS)
            ADM_info("[VulkanRender] Wayland surface\n");
    }
#endif
#if defined(VK_USE_PLATFORM_XLIB_KHR)
    if (surface == VK_NULL_HANDLE && info.systemWindowId64 && info.display && vk->CreateXlibSurfaceKHR)
    {
        VkXlibSurfaceCreateInfoKHR ci = {VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR};
        ci.dpy = (Display *)info.display;
        ci.window = (Window)info.systemWindowId64;
        r = ((PFN_vkCreateXlibSurfaceKHR)vk->CreateXlibSurfaceKHR)(dev->instance, &ci, dev->alloc, &surface);
        if (r == VK_SUCCESS)
            ADM_info("[VulkanRender] Xlib surface\n");
    }
#endif
#endif
    if (r != VK_SUCCESS || surface == VK_NULL_HANDLE)
    {
        ADM_warning("[VulkanRender] Cannot create a surface for this window system (%d)\n", (int)r);
        surface = VK_NULL_HANDLE;
        return false;
    }
    VkBool32 supported = VK_FALSE;
    vk->GetPhysicalDeviceSurfaceSupportKHR(dev->physicalDevice, presenter.queueFamily(), surface, &supported);
    if (!supported)
    {
        ADM_warning("[VulkanRender] Graphics queue family %d cannot present to this surface\n",
                    presenter.queueFamily());
        return false;
    }
    return true;
}

/**
    \fn wantedExtent
*/
VkExtent2D vulkanRender::wantedExtent(const VkSurfaceCapabilitiesKHR &caps)
{
    VkExtent2D e;
    if (caps.currentExtent.width != 0xFFFFFFFFu)
    {
        e = caps.currentExtent; // X11 / Win32: the window decides
    }
    else
    {
        // Wayland: we decide, buffer scale 1 (the compositor scales on HiDPI)
        e.width = displayWidth;
        e.height = displayHeight;
    }
    if (e.width < caps.minImageExtent.width)
        e.width = caps.minImageExtent.width;
    if (e.height < caps.minImageExtent.height)
        e.height = caps.minImageExtent.height;
    if (e.width > caps.maxImageExtent.width)
        e.width = caps.maxImageExtent.width;
    if (e.height > caps.maxImageExtent.height)
        e.height = caps.maxImageExtent.height;
    return e;
}

/**
    \fn destroySwapchain
    \param keepHandle keep the swapchain handle (to pass as oldSwapchain), views and semaphores are destroyed
*/
void vulkanRender::destroySwapchain(bool keepHandle)
{
    if (!dev)
        return;
    const admVkFuncs *vk = dev->vk;
    presenter.waitIdle();
    for (uint32_t i = 0; i < MAX_IMAGES; i++)
    {
        if (views[i])
            vk->DestroyImageView(dev->device, views[i], dev->alloc);
        if (doneSem[i])
            vk->DestroySemaphore(dev->device, doneSem[i], dev->alloc);
        views[i] = VK_NULL_HANDLE;
        doneSem[i] = VK_NULL_HANDLE;
        images[i] = VK_NULL_HANDLE;
    }
    nbImages = 0;
    if (!keepHandle && swapchain)
    {
        // Presentation may still read the images: let the queue drain first
        admVulkan::lockQueue(presenter.queueFamily(), 0);
        vk->QueueWaitIdle(presenter.queue());
        admVulkan::unlockQueue(presenter.queueFamily(), 0);
        vk->DestroySwapchainKHR(dev->device, swapchain, dev->alloc);
        swapchain = VK_NULL_HANDLE;
    }
}

/**
    \fn createSwapchain
*/
bool vulkanRender::createSwapchain(void)
{
    const admVkFuncs *vk = dev->vk;
    VkSurfaceCapabilitiesKHR caps;
    if (vk->GetPhysicalDeviceSurfaceCapabilitiesKHR(dev->physicalDevice, surface, &caps) != VK_SUCCESS)
        return false;
    VkExtent2D e = wantedExtent(caps);
    if (!e.width || !e.height)
    {
        // Minimized / not mapped yet: try again on the next draw
        needRecreate = true;
        return true;
    }
    if (swapFormat == VK_FORMAT_UNDEFINED)
    {
        uint32_t n = 0;
        vk->GetPhysicalDeviceSurfaceFormatsKHR(dev->physicalDevice, surface, &n, NULL);
        if (!n)
            return false;
        VkSurfaceFormatKHR *fmts = new VkSurfaceFormatKHR[n];
        vk->GetPhysicalDeviceSurfaceFormatsKHR(dev->physicalDevice, surface, &n, fmts);
        // UNORM targets: the shader outputs (gamma encoded) video RGB as is
        static const VkFormat pref[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                                        VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32};
        for (int p = 0; p < 4 && swapFormat == VK_FORMAT_UNDEFINED; p++)
            for (uint32_t i = 0; i < n; i++)
                if (fmts[i].format == pref[p] && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                {
                    swapFormat = fmts[i].format;
                    swapColorSpace = fmts[i].colorSpace;
                    break;
                }
        if (swapFormat == VK_FORMAT_UNDEFINED)
            ADM_warning("[VulkanRender] No UNORM sRGB-nonlinear surface format among %u\n", n);
        delete[] fmts;
        if (swapFormat == VK_FORMAT_UNDEFINED)
            return false;

        // Present mode: MAILBOX > IMMEDIATE > FIFO, overridable with ADM_VULKAN_PRESENT=fifo|mailbox|immediate
        vk->GetPhysicalDeviceSurfacePresentModesKHR(dev->physicalDevice, surface, &n, NULL);
        VkPresentModeKHR *modes = new VkPresentModeKHR[n ? n : 1];
        vk->GetPhysicalDeviceSurfacePresentModesKHR(dev->physicalDevice, surface, &n, modes);
        bool hasMailbox = false, hasImmediate = false;
        for (uint32_t i = 0; i < n; i++)
        {
            if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR)
                hasMailbox = true;
            if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR)
                hasImmediate = true;
        }
        delete[] modes;
        presentMode = VK_PRESENT_MODE_FIFO_KHR;
        const char *env = getenv("ADM_VULKAN_PRESENT");
        if (env && !strcmp(env, "fifo"))
            presentMode = VK_PRESENT_MODE_FIFO_KHR;
        else if (env && !strcmp(env, "immediate") && hasImmediate)
            presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (hasMailbox)
            presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        else if (hasImmediate)
            presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        if (!presenter.init(swapFormat))
            return false;
    }

    uint32_t count = caps.minImageCount + 1;
    if (count < 3)
        count = 3;
    if (caps.maxImageCount && count > caps.maxImageCount)
        count = caps.maxImageCount;
    if (count > MAX_IMAGES)
        count = MAX_IMAGES;

    VkSwapchainKHR old = swapchain;
    destroySwapchain(true);
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface;
    ci.minImageCount = count;
    ci.imageFormat = swapFormat;
    ci.imageColorSpace = swapColorSpace;
    ci.imageExtent = e;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                          ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                          : caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
    {
        static const VkCompositeAlphaFlagBitsKHR alt[] = {VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
                                                          VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                                          VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR};
        for (int i = 0; i < 3; i++)
            if (caps.supportedCompositeAlpha & alt[i])
            {
                ci.compositeAlpha = alt[i];
                break;
            }
    }
    ci.presentMode = presentMode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = vk->CreateSwapchainKHR(dev->device, &ci, dev->alloc, &sc);
    if (old)
    {
        admVulkan::lockQueue(presenter.queueFamily(), 0);
        vk->QueueWaitIdle(presenter.queue());
        admVulkan::unlockQueue(presenter.queueFamily(), 0);
        vk->DestroySwapchainKHR(dev->device, old, dev->alloc);
    }
    swapchain = VK_NULL_HANDLE;
    if (r != VK_SUCCESS)
    {
        ADM_warning("[VulkanRender] vkCreateSwapchainKHR failed (%d)\n", (int)r);
        return false;
    }
    swapchain = sc;
    uint32_t n = 0;
    vk->GetSwapchainImagesKHR(dev->device, swapchain, &n, NULL);
    if (n > MAX_IMAGES)
    {
        ADM_warning("[VulkanRender] Too many swapchain images (%u)\n", n);
        return false;
    }
    vk->GetSwapchainImagesKHR(dev->device, swapchain, &n, images);
    nbImages = n;
    for (uint32_t i = 0; i < n; i++)
    {
        VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = images[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = swapFormat;
        vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        if (vk->CreateImageView(dev->device, &vci, dev->alloc, &views[i]) != VK_SUCCESS)
            return false;
        VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vk->CreateSemaphore(dev->device, &sci, dev->alloc, &doneSem[i]) != VK_SUCCESS)
            return false;
    }
    extent = e;
    needRecreate = false;
    ADM_info("[VulkanRender] Swapchain %ux%u, %u images, format %d, present mode %d\n", e.width, e.height, n,
             (int)swapFormat, (int)presentMode);
    return true;
}

void vulkanRender::recreateAcquire(int slot)
{
    const admVkFuncs *vk = dev->vk;
    if (acquireSem[slot])
        vk->DestroySemaphore(dev->device, acquireSem[slot], dev->alloc);
    acquireSem[slot] = VK_NULL_HANDLE;
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vk->CreateSemaphore(dev->device, &sci, dev->alloc, &acquireSem[slot]);
}

/**
    \fn init
*/
bool vulkanRender::init(GUI_WindowInfo *window, uint32_t w, uint32_t h, float zoom)
{
    ADM_info("[VulkanRender] Init %ux%u zoom %.2f\n", w, h, zoom);
    info = *window;
    baseInit(w, h, zoom);
    if (!admVulkan::init() || !admVulkan::canPresent())
    {
        ADM_warning("[VulkanRender] No Vulkan device able to present\n");
        return false;
    }
    dev = admVulkan::getDevice();
    if (!dev || !dev->vk->swapchainLoaded)
        return false;
    // The presenter is needed for the queue family, the pipelines need the swapchain format: created there
    if (!presenter.init(VK_FORMAT_B8G8R8A8_UNORM))
        return false;
    if (!createSurface())
        goto fail;
    swapFormat = VK_FORMAT_UNDEFINED;
    if (!createSwapchain())
        goto fail;
    for (int i = 0; i < ADM_vkPresenter::NB_SLOTS; i++)
    {
        recreateAcquire(i);
        if (!acquireSem[i])
            goto fail;
    }
    last = new ADMImageDefault(w, h);
    lastValid = false;
    return true;
fail:
    stop();
    return false;
}

/**
    \fn stop
*/
bool vulkanRender::stop(void)
{
    if (!dev)
        return true;
    const admVkFuncs *vk = dev->vk;
    presenter.waitIdle();
    destroySwapchain(false);
    for (int i = 0; i < ADM_vkPresenter::NB_SLOTS; i++)
    {
        if (acquireSem[i])
            vk->DestroySemaphore(dev->device, acquireSem[i], dev->alloc);
        acquireSem[i] = VK_NULL_HANDLE;
    }
    presenter.destroy();
    if (surface)
        vk->DestroySurfaceKHR(dev->instance, surface, dev->alloc);
    surface = VK_NULL_HANDLE;
    if (last)
        delete last; // drops the GPU frame ref
    last = NULL;
    lastValid = false;
    dev = NULL;
    return true;
}

/**
    \fn draw
*/
bool vulkanRender::draw(ADMImage *pic)
{
    if (!dev || !surface || !admVulkan::isOperational())
        return false;
    const admVkFuncs *vk = dev->vk;
    if (needRecreate || !swapchain)
    {
        if (!createSwapchain())
            return false;
        if (!swapchain || needRecreate)
            return true; // nothing visible to draw on
    }
    if (presenter.needsDownload(pic))
        pic->hwDownloadFromRef();
    if (!presenter.beginFrame())
        return false;
    int slot = frame % ADM_vkPresenter::NB_SLOTS;
    uint32_t index = 0;
    VkResult r = vk->AcquireNextImageKHR(dev->device, swapchain, 100ULL * 1000ULL * 1000ULL, acquireSem[slot],
                                         VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR)
    {
        // Window resized under us: recreate and retry once (the semaphore was not signaled)
        if (!createSwapchain() || !swapchain || needRecreate)
            return false;
        r = vk->AcquireNextImageKHR(dev->device, swapchain, 100ULL * 1000ULL * 1000ULL, acquireSem[slot],
                                    VK_NULL_HANDLE, &index);
        if (r == VK_ERROR_OUT_OF_DATE_KHR)
        {
            needRecreate = true;
            return false;
        }
    }
    if (r == VK_TIMEOUT || r == VK_NOT_READY)
        return false;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
    {
        ADM_warning("[VulkanRender] vkAcquireNextImageKHR failed (%d)\n", (int)r);
        if (r == VK_ERROR_SURFACE_LOST_KHR || r == VK_ERROR_DEVICE_LOST)
            admVulkan::markLost();
        return false;
    }
    if (!presenter.draw(pic, images[index], views[index], extent, acquireSem[slot], doneSem[index],
                        VK_IMAGE_LAYOUT_PRESENT_SRC_KHR))
    {
        // The acquire semaphore is signaled (or pending) and was never waited on: replace it
        presenter.waitIdle();
        recreateAcquire(slot);
        needRecreate = true; // the acquired image cannot be released without presenting
        return false;
    }
    frame++;
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &doneSem[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &index;
    admVulkan::lockQueue(presenter.queueFamily(), 0);
    VkResult pr = vk->QueuePresentKHR(presenter.queue(), &pi);
    admVulkan::unlockQueue(presenter.queueFamily(), 0);
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR || r == VK_SUBOPTIMAL_KHR)
        needRecreate = true;
    else if (pr != VK_SUCCESS)
    {
        ADM_warning("[VulkanRender] vkQueuePresentKHR failed (%d)\n", (int)pr);
        if (pr == VK_ERROR_DEVICE_LOST || pr == VK_ERROR_SURFACE_LOST_KHR)
            admVulkan::markLost();
        return false;
    }
    return true;
}

/**
    \fn displayImage
*/
bool vulkanRender::displayImage(ADMImage *pic)
{
    if (!last)
        return false;
    // Keep it for refresh(): a GPU frame only costs a reference
    last->duplicate(pic);
    lastValid = true;
    return draw(last);
}

/**
    \fn refresh
*/
bool vulkanRender::refresh(void)
{
    if (!lastValid)
        return true;
    // Window size may have changed (expose after resize)
    if (dev && surface && swapchain)
    {
        VkSurfaceCapabilitiesKHR caps;
        if (dev->vk->GetPhysicalDeviceSurfaceCapabilitiesKHR(dev->physicalDevice, surface, &caps) == VK_SUCCESS)
        {
            VkExtent2D e = wantedExtent(caps);
            if (e.width != extent.width || e.height != extent.height)
                needRecreate = true;
        }
    }
    return draw(last);
}

/**
    \fn changeZoom
*/
bool vulkanRender::changeZoom(float newZoom)
{
    ADM_info("[VulkanRender] Zoom %.2f\n", newZoom);
    calcDisplayFromZoom(newZoom);
    currentZoom = newZoom;
    needRecreate = true; // the widget is resized right after, the next draw picks up the new size
    return true;
}
// EOF
