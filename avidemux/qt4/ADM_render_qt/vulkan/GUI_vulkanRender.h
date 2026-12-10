/***************************************************************************
    \file GUI_vulkanRender.h
    \brief Vulkan video renderer: swapchain on the preview widget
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
#include "GUI_accelRender.h"
#include "ADM_vkPresenter.h"

/**
    \class vulkanRender
*/
class vulkanRender : public VideoRenderBase
{
  public:
    vulkanRender(void);
    virtual ~vulkanRender();
    virtual bool init(GUI_WindowInfo *window, uint32_t w, uint32_t h, float zoom);
    virtual bool stop(void);
    virtual bool displayImage(ADMImage *pic);
    virtual bool changeZoom(float newzoom);
    virtual bool refresh(void);
    virtual bool usingUIRedraw(void)
    {
        return false;
    }
    virtual ADM_HW_IMAGE getPreferedImage(void)
    {
        return ADM_HW_VULKAN;
    }
    const char *getName()
    {
        return "Vulkan";
    }

  protected:
    enum
    {
        MAX_IMAGES = 8
    };
    GUI_WindowInfo info;
    ADM_vkPresenter presenter;
    const admVkDevice *dev;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat swapFormat;
    VkColorSpaceKHR swapColorSpace;
    VkPresentModeKHR presentMode;
    VkExtent2D extent;
    uint32_t nbImages;
    VkImage images[MAX_IMAGES];
    VkImageView views[MAX_IMAGES];
    VkSemaphore doneSem[MAX_IMAGES];                     ///< per swapchain image
    VkSemaphore acquireSem[ADM_vkPresenter::NB_SLOTS]; ///< per frame in flight, in step with the presenter
    int frame;
    bool needRecreate;
    ADMImage *last; ///< last displayed image (keeps a ref on a GPU frame), for refresh()
    bool lastValid;

    bool createSurface(void);
    bool createSwapchain(void);
    void destroySwapchain(bool keepHandle);
    VkExtent2D wantedExtent(const VkSurfaceCapabilitiesKHR &caps);
    bool draw(ADMImage *pic);
    void recreateAcquire(int slot);
};
// EOF
