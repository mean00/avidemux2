
/***************************************************************************
    Handle all redraw operation for QT4

    copyright            : (C) 2006/2015 by mean
    email                : fixounet@free.fr
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
// clang-format off
#include <QApplication>
#include <QFrame>
#include <QImage>
#include <QLibraryInfo>
#include <QPaintEngine>
#include <QPainter>
#include <QVersionNumber>
#include <QWindow>
#include <QMainWindow>
#include "ADM_qtx.h"
#if QT_VERSION < QT_VERSION_CHECK(6, 5, 0)
  #if !defined(__APPLE__)
    #include <QWindow>
    #if !defined(_WIN32)
typedef struct _XDisplay Display;
extern "C" Display *XOpenDisplay(const char *display_name);
    #endif
  #endif
#else
  #include <QGuiApplication>
  using namespace QNativeInterface;
#endif
#ifdef __APPLE__
#include <Carbon/Carbon.h>
#else
//
#ifndef _WIN32
// Linux
#if defined(HAVE_QPLATFORM_NATIVE)
#define USE_NATIVE_API 
#include <QtGui/qpa/qplatformnativeinterface.h>
#endif
#endif
#endif
//
#include "ADM_assert.h"
#include "DIA_coreToolkit.h"
#include "GUI_render.h"
#include "GUI_accelRender.h"
#include "GUI_ui.h"
#include "T_preview.h"
// clang-format on

void UI_QT4VideoWidget(QFrame *host);
extern QApplication *currentQApplication();
extern QWidget *QuiMainWindows;
static uint32_t displayW = 0, displayH = 0;
static ADM_Qvideo *videoWindow = NULL;

void DIA_previewInit(uint32_t width, uint32_t height)
{
}
uint8_t DIA_previewUpdate(uint8_t *data)
{
    return 1;
}
void DIA_previewEnd(void)
{
}
uint8_t DIA_previewStillAlive(void)
{
    return 1;
}
extern void callBackQtWindowDestroyed();

//****************************************************************************************************
/*
  Function to display
  Warning the incoming data are YUV!
  They are translated to RGB32 by the colorconv instance.
*/
//****************************************************************************************************
/*
  This is the class that will display the video images.
  It is a base QWidget where the image will be put by painter.

*/
bool ADM_QPreviewCleanup(void)
{
    return true;
}
/**
 *
 * @param z
 */
#ifdef __HAIKU__
ADM_Qvideo::ADM_Qvideo(QWidget *z) : QWidget(z)
{
}
#else
ADM_Qvideo::ADM_Qvideo(QFrame *z) : QWidget(z)
{
    useExternalRedraw(true);
    drawer = NULL;
    doOnce = false;
    _width = _height = 0;
    hostFrame = z;
    onWayland = admDetectQtEngine() == QT_WAYLAND_ENGINE;
    if (onWayland)
    {
        setAttribute(Qt::WA_DontCreateNativeAncestors);
        //setAttribute(Qt::WA_NativeWindow); // The result looks broken, don't try this for now.
    }
} //{setAutoFillBackground(false);}
#endif // Haiku

ADM_Qvideo::~ADM_Qvideo()
{
    printf("[Qvideo]Destroying QVideo\n");
    callBackQtWindowDestroyed();
}

/**
 *
 * @param ev
 */
void ADM_Qvideo::paintEvent(QPaintEvent *ev)
{
    if (onWayland)
    {
        if (windowHandle() && window())
        {
            QPoint wp = mapTo(window(), QPoint(0, 0));
            windowHandle()->setPosition(wp);
        }
    }
    // printf("Paint event\n");
    if (drawer)
    {
        drawer->draw(this, ev);
        return;
    }
    if (!doOnce)
    {
        printf("[QVideo] Using default redraw-------------->\n");
        QPainter painter(this);
        QColor blackColor(Qt::black);
        QImage allBlack(width(), height(), QImage::Format_RGB32);
        allBlack.fill(blackColor);
        painter.drawImage(0, 0, allBlack);
        printf("<--------------[QVideo]/ Using default redraw\n");
        doOnce = true;
    }
    else
    {
        renderExposeEventFromUI();
    }
}

bool ADM_Qvideo::eventFilter(QObject *obj, QEvent *event)
{
    if (onWayland)
    {
        if (event->type() == QEvent::Resize || event->type() == QEvent::Move || event->type() == QEvent::LayoutRequest)
        {
            if (windowHandle() && window())
            {
                windowHandle()->setPosition(mapTo(window(), QPoint(0, 0)));
            }
        }
    }
    return QWidget::eventFilter(obj, event);
}
/**
    \fn setADMSize
*/
void ADM_Qvideo::setADMSize(int width, int height)
{
    _width = width;
    _height = height;
#if 0 /* !defined(__APPLE__) && !defined(_WIN32) && defined(USING_QT6) */
    // Work around an issue with Qt 6.2.1 which results in video frame displaying
    // garbage for all subsequently loaded videos after its size was set to zero.
    static uint8_t workaround = 0;
#define RUNTIME_VERSION_CHECKED 1
#define WORKAROUND_NEEDED 2
    if (!(workaround & RUNTIME_VERSION_CHECKED))
    {
        char *runtimeQtVersion = ADM_strdup(qVersion()); // We need the runtime version, not the build version.
        if (runtimeQtVersion && strlen(runtimeQtVersion) > 2)
        {
            char *major = runtimeQtVersion;
            char *minor = strchr(runtimeQtVersion, '.');
            if (minor)
            {
                *minor++ = 0;
                if (!strcmp(major, "6") && strlen(minor) && atoi(minor) > 1)
                    workaround |= WORKAROUND_NEEDED;
            }
        }
        ADM_dealloc(runtimeQtVersion);
        runtimeQtVersion = NULL;
        workaround |= RUNTIME_VERSION_CHECKED;
    }
    if (workaround & WORKAROUND_NEEDED)
    {
        if (width < 1)
            width = 1;
        if (height < 1)
            height = 1;
    }
#endif
    hostFrame->setFixedSize(width, height);
    setFixedSize(width, height);
}

void UI_QT4VideoWidget(QFrame *host)
{
    videoWindow = new ADM_Qvideo(host);
    if (admDetectQtEngine() == QT_WAYLAND_ENGINE)
    {
        videoWindow->winId();
        if (videoWindow->windowHandle() && QuiMainWindows && QuiMainWindows->windowHandle())
        {
            videoWindow->windowHandle()->setParent(QuiMainWindows->windowHandle());
            // Hook layout events to force Wayland subsurface alignment when parents dynamically map and shift.
            // Watching the main window alone is not enough: it gets them before the layout has been applied, and
            // the video widget itself doesn't move relative to its parent. Without a paint event following by
            // chance, the video would stay at an outdated position.
            for (QWidget *w = videoWindow->parentWidget(); w; w = w->isWindow() ? NULL : w->parentWidget())
                w->installEventFilter(videoWindow);
        }
    }
    videoWindow->show();
}
//*************************
/**
    \brief return pointer to the drawing widget that displays video
*/
void *UI_getDrawWidget(void)
{
    return (void *)videoWindow;
}

/**
      \brief Resize the window
*/
void UI_updateDrawWindowSize(void *win, uint32_t w, uint32_t h)
{

    displayW = w;
    displayH = h;

    // Resizing a maximized window results in not refreshed areas where widgets
    // in the maximized state were drawn with Qt5 on Linux, try to avoid this.
    // Instead, resize the window later on restore event if necessary.
    if (!QuiMainWindows->isMaximized())
    {
        UI_setBlockZoomChangesFlag(true);
        UI_resize(w, h);
        UI_setBlockZoomChangesFlag(false);
        UI_setNeedsResizingFlag(false);
    }
    else
    {
        UI_setNeedsResizingFlag(true);
    }
    QSize restore = QuiMainWindows->size();
    videoWindow->setADMSize(w, h);
    if (!w || !h)
        QuiMainWindows->update(); // clean up the space previously occupied by the video window on closing
    UI_purge();

    printf("[RDR] Resizing to %u x %u\n", displayW, displayH);
    if (QuiMainWindows->size() != restore)
    {
        //ADM_info("Restoring main window size from %d x %d to %d x %d\n", QuiMainWindows->width(), QuiMainWindows->height(), restore.width(), restore.height());
        QuiMainWindows->resize(restore);
    }
}
/**
 *
 *
 */
static void *myDisplay = NULL;
static uint64_t mySystemWindowId = 0;
static void *myWindowOpaque = NULL;
/*
 * Apple, let them null
 *
 */
#if defined(__APPLE__)
static void systemWindowInfo_once()
{
}
#elif defined(_WIN32)
/*
 * Windows
 */
static void systemWindowInfo_once()
{
    myDisplay = (void *)videoWindow->winId();
    mySystemWindowId = videoWindow->winId();
}

#else // linux
typedef struct _XDisplay Display;
extern "C" Display *XOpenDisplay(const char *display_name);
/**
    \fn waylandWindowInfo
    \brief Get wl_display and wl_surface of a window, myWindowOpaque is left untouched on failure
*/
static void waylandWindowInfo(QWindow *handle)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    // Since Qt 6.9 winId() is the wl_surface, no private API needed. It was a mere counter before,
    // so what matters is the version of Qt we are running with, not the one we were built with.
    if (QLibraryInfo::version() >= QVersionNumber(6, 9))
    {
        auto *waylandApp = qApp->nativeInterface<QNativeInterface::QWaylandApplication>();
        if (waylandApp)
        {
            myDisplay = waylandApp->display();
            myWindowOpaque = reinterpret_cast<void *>(handle->winId());
        }
        return;
    }
#endif
#ifdef USE_NATIVE_API
    ADM_info("Trying to obtain QPlatformNativeInterface pointer.\n");
    QPlatformNativeInterface *native = currentQApplication()->platformNativeInterface();
    if (native)
    {
        myDisplay = native->nativeResourceForIntegration("display");
        myWindowOpaque = native->nativeResourceForWindow("surface", handle);
        ADM_info("Got native interface, pointer to wl_surface: %p\n", myWindowOpaque);
    } else
    {
        ADM_warning("Cannot obtain QPlatformNativeInterface pointer!\n");
    }
#endif
}

static void systemWindowInfo_once()
{
    // Always refresh surface and system IDs
    switch (admDetectQtEngine())
    {
    case QT_X11_ENGINE: {
        if (!myDisplay)
        {
#ifdef USE_NATIVE_API
            auto *x11App = qApp->nativeInterface<QNativeInterface::QX11Application>();
            if (x11App)
            {
                myDisplay = x11App->display();
            }
            else
            {
                myDisplay = XOpenDisplay(NULL);
            }
#else
            myDisplay = XOpenDisplay(NULL);
#endif
            ADM_assert(myDisplay);
            ADM_info("found x11 display\n");
        }
        mySystemWindowId = videoWindow->winId();
    }
    break;
    case QT_WAYLAND_ENGINE: {
        mySystemWindowId = 0;
        myWindowOpaque = NULL;
        if (videoWindow)
        {
            videoWindow->winId(); // Force handle creation
            if (videoWindow->windowHandle())
                waylandWindowInfo(videoWindow->windowHandle());
        }
        static bool warned = false;
        if (!myWindowOpaque && !warned)
        {
            warned = true;
            ADM_warning("No wl_surface for the video window, accelerated video display will not work on Wayland. "
                        "Built with Qt %s, running with Qt %s, Qt private API "
#ifndef USE_NATIVE_API
                        "not "
#endif
                        "available at build time.\n",
                        QT_VERSION_STR, qVersion());
        }
    }
    break;
    default:
        mySystemWindowId = 0;
        myWindowOpaque = NULL;
        break;
    }
}
#endif
/*
 *
 *
 */
static void systemWindowInfo(GUI_WindowInfo *xinfo)
{
    systemWindowInfo_once(); // Refresh info every time

    QWindow *window = QuiMainWindows->windowHandle();
    if (window)
        xinfo->scalingFactor = (double)window->devicePixelRatio();
    xinfo->systemWindowId = mySystemWindowId;
    xinfo->systemWindowId64 = mySystemWindowId;
    xinfo->display = myDisplay;
    xinfo->windowOpaquePointer = myWindowOpaque;
}

/**
      \brief Retrieve info from window, needed for accel layer
*/
void UI_getWindowInfo(void *draw, GUI_WindowInfo *xinfo)
{
    ADM_assert(videoWindow);
    xinfo->widget = videoWindow;
    xinfo->windowOpaquePointer = myWindowOpaque;
    xinfo->systemWindowId = 0;
    xinfo->systemWindowId64 = 0;
    xinfo->scalingFactor = 1.;
    QPoint localPoint(0, 0);
    QPoint windowPoint;

    if (admDetectQtEngine() == QT_WAYLAND_ENGINE)
    {
        windowPoint = videoWindow->mapTo(videoWindow->window(), localPoint);
        QWindow *handle = videoWindow->windowHandle();
        if (handle)
        {
            handle->setPosition(windowPoint);
        }
    }
    else
    {
        windowPoint = videoWindow->mapToGlobal(localPoint);
    }
    xinfo->x = windowPoint.x();
    xinfo->y = windowPoint.y();
    xinfo->width = displayW;
    xinfo->height = displayH;
    systemWindowInfo(xinfo);
}
/**
 * \brief DEPRECATED
 * @return
 */
void UI_rgbDraw(void *widg, uint32_t w, uint32_t h, uint8_t *ptr)
{
    videoWindow->repaint();
}

//****************************************************************************************************
// EOF
