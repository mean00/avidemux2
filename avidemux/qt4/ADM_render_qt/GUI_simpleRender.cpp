/**
    \author mean fixounet@free.fr 2010
*/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#include "ADM_inttype.h" /* must be included prior to Qt headers for VC++ */

#include <QPaintEngine>
#include <QPainter>
#include <QWindow>
// clang format-off
#include "ADM_default.h"
#include "config.h"

#include "ADM_default.h"
#include "DIA_coreToolkit.h"
//
#include "GUI_accelRender.h"
#include "GUI_render.h"
#include "GUI_renderInternal.h"
#include "ADM_qtx.h"
#include "GUI_simpleRender.h"
// clang format-on
#include "GUI_nullRender.h"
#define SIMPLE_RENDER_SWSCALE_RESIZE
#define SIMPLE_RENDER_TARGET_SIZE_IN_DEVICE_PIXELS

extern void *MUI_getDrawWidget(void);

VideoRenderBase *spawnSimpleRender()
{
    return new simpleRender();
    // return new nullRender();
}

/**
    \fn simpleRender
*/
simpleRender::simpleRender()
{
    ADM_info("creating simple render.\n");
    videoBuffer = NULL;
    paintEngineType = -1;
    videoWidget = NULL;
    nativeWayland = false;
    backingStore = NULL;
}
/**
    \fn simpleRender
*/
simpleRender::~simpleRender()
{
    admScopedMutex autoLock(&lock);
    videoWidget->setDrawer(NULL);
    videoWidget->useExternalRedraw(true);
    delete backingStore;
    backingStore = NULL;
    ADM_info("Destroying simple render.\n");
    if (videoBuffer)
        delete[] videoBuffer;
    videoBuffer = NULL;
}

/**
    \fn stop
*/
bool simpleRender::stop(void)
{
    ADM_info("stopping simple render.\n");
    return true;
}
/**
    \fn refresh
*/
bool simpleRender::refresh(void)
{
    videoWidget->repaint();
    return true;
}
/**
    \fn displayImage
*/
bool simpleRender::displayImage(ADMImage *pic)
{
    scaler->convertImage(pic, videoBuffer);
    lock.lock();
#ifdef SIMPLE_RENDER_SWSCALE_RESIZE
    int stride = ADM_IMAGE_ALIGN(displayWidth * 4);
    myImage = QImage(videoBuffer, displayWidth, displayHeight, stride, QImage::Format_RGB32)
                  .copy(0, 0, displayWidth, displayHeight);
#else
    int stride = ADM_IMAGE_ALIGN(imageWidth * 4);
    myImage =
        QImage(videoBuffer, imageWidth, imageHeight, stride, QImage::Format_RGB32).copy(0, 0, imageWidth, imageHeight);
#endif
#if QT_VERSION >= QT_VERSION_CHECK(5, 5, 0)
    myImage.setDevicePixelRatio(info.scalingFactor);
#endif
    lock.unlock();
    refresh();
    return true;
}
// #if (ADM_UI_TYPE_BUILD == ADM_UI_QT4)
#define IVERT ADM_PIXFRMT_BGR32A
// #else
//     #define IVERT ADM_COLOR_RGB32A
// #endif
/**
    \fn cleanup
*/
bool simpleRender::cleanup(void)
{
    if (videoBuffer)
        delete[] videoBuffer;
    videoBuffer = NULL;
    if (scaler)
        delete scaler;
    scaler = NULL;
    return true;
}
/**
    \fn allocateStuff
*/
bool simpleRender::allocateStuff(void)
{
    cleanup();
#ifdef SIMPLE_RENDER_SWSCALE_RESIZE
    scaler = new ADMColorScalerFull(ADM_CS_BICUBIC, imageWidth, imageHeight, displayWidth, displayHeight,
                                    ADM_PIXFRMT_YV12, IVERT);
    uint32_t sz = ADM_IMAGE_ALIGN(displayWidth * 4);
    sz *= displayHeight;
#else
    scaler = new ADMColorScalerFull(ADM_CS_BICUBIC, imageWidth, imageHeight, imageWidth, imageHeight, ADM_PIXFRMT_YV12,
                                    IVERT);
    uint32_t sz = ADM_IMAGE_ALIGN(imageWidth * 4);
    sz *= imageHeight;
#endif
    videoBuffer = new uint8_t[sz];
    return true;
}

/**
    \fn changeZoom
*/
bool simpleRender::changeZoom(float newZoom)
{
    ADM_info("changing zoom, simple render.\n");
    calcDisplayFromZoom(newZoom);
#if QT_VERSION >= QT_VERSION_CHECK(5, 5, 0)
#ifdef SIMPLE_RENDER_TARGET_SIZE_IN_DEVICE_PIXELS
    displayWidth *= info.scalingFactor;
    displayHeight *= info.scalingFactor;
#endif
#endif
    currentZoom = newZoom;
#ifdef SIMPLE_RENDER_SWSCALE_RESIZE
    allocateStuff();
#endif
    return true;
}
/**
    \fn changeZoom
*/
bool simpleRender::init(GUI_WindowInfo *window, uint32_t w, uint32_t h, float zoom)
{
    info = *window;
    baseInit(w, h, zoom);
#if QT_VERSION >= QT_VERSION_CHECK(5, 5, 0)
#ifdef SIMPLE_RENDER_TARGET_SIZE_IN_DEVICE_PIXELS
    displayWidth *= info.scalingFactor;
    displayHeight *= info.scalingFactor;
#endif
#endif
    ADM_info("init, simple render. w=%d, h=%d,zoom=%.4f\n", (int)w, (int)h, zoom);
    allocateStuff();
    videoWidget = (ADM_Qvideo *)info.widget;
    // Once the video widget has got a native window, Qt copies the content of the widget from the backing store
    // of the main window to the wl_subsurface of the widget, but gets the source rectangle wrong with client-side
    // decorations (at least up to Qt 6.12) and with HiDPI (Qt < 6.10). Keep Qt out of it and use our own store.
    nativeWayland = admDetectQtEngine() == QT_WAYLAND_ENGINE && videoWidget->windowHandle();
    videoWidget->useExternalRedraw(nativeWayland);
    videoWidget->setDrawer(this);
    return true;
}

/**
 * \brief This is the callback called when the display wants to redraw
 * @param widget
 * @param ev
 * @return
 */
bool simpleRender::draw(QWidget *widget, QPaintEvent *ev)
{
    admScopedMutex autoLock(&lock);
    if (nativeWayland)
        return drawWayland(widget);
    QPainter painter(widget);
    if (painter.isActive())
    {
        // Not ev->rect(), this would squeeze the entire picture into the exposed area.
        painter.drawImage(widget->rect(), myImage);
    }
    else
    {
        ADM_warning("Painter inactive!\n");
    }
    return true;
}

/**
 * \brief Draw directly to the window of the video widget, bypassing the backing store of the main window
 * @param widget
 * @return
 */
bool simpleRender::drawWayland(QWidget *widget)
{
    QWindow *window = widget->windowHandle();
    if (!window || !window->isExposed() || widget->size().isEmpty())
        return true; // we'll get a paint event once exposed
    if (!backingStore)
        backingStore = new QBackingStore(window);
    if (backingStore->size() != widget->size())
        backingStore->resize(widget->size());
    const QRegion region(widget->rect());
    backingStore->beginPaint(region);
    {
        QPainter painter(backingStore->paintDevice());
        if (myImage.isNull()) // nothing decoded yet, the store is not initialized
            painter.fillRect(widget->rect(), Qt::black);
        else
            painter.drawImage(widget->rect(), myImage);
    }
    backingStore->endPaint();
    backingStore->flush(region);
    return true;
}
