#include "ADM_qtx.h"
#include "ADM_default.h"
#include <QApplication>
#include <QLibraryInfo>
#include <QVersionNumber>
#include <QWindow>
static bool engineDetected = false;
static QT_LINUX_WINDOW_ENGINE qtEngine = QT_NO_ENGINE;
extern QApplication *currentQApplication();
/**
 *
 *
 */
#if defined(__APPLE__) || defined(_WIN32)
QT_LINUX_WINDOW_ENGINE admDetectQtEngine()
{
    return QT_NO_ENGINE;
}
bool admQtHasWaylandSurface()
{
    return false;
}
void admSelectQtPlatform(int argc, char *const *argv)
{
}

#else
/**
    \fn admQtHasWaylandSurface
    \brief Since Qt 6.9, winId() is the wl_surface and remains valid while the window is hidden. Before, it was
           a mere counter and the surface, accessible only via private API, was destroyed on hiding the window.
           What matters is the version of Qt we are running with, not just the one we were built with.
*/
bool admQtHasWaylandSurface()
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0) // QWaylandApplication
    return QLibraryInfo::version() >= QVersionNumber(6, 9);
#else
    return false;
#endif
}
/**
    \fn admSelectQtPlatform
    \brief Prefer X11 (XWayland) in a Wayland session if Qt is too old for accelerated video display on Wayland.
           An explicit choice by the user (QT_QPA_PLATFORM or -platform) is always respected.
*/
void admSelectQtPlatform(int argc, char *const *argv)
{
#ifdef USING_QT6
    if (admQtHasWaylandSurface())
        return;
    if (qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY") && qgetenv("XDG_SESSION_TYPE") != "wayland")
        return;
    if (qEnvironmentVariableIsEmpty("DISPLAY") || !qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        return;
    for (int i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "-platform") || !strcmp(argv[i], "--platform"))
            return;
    }
    ADM_info("Qt %s is too old for accelerated video display on Wayland (6.9 needed), trying X11 first. "
             "Set QT_QPA_PLATFORM=wayland to override.\n",
             qVersion());
    qputenv("QT_QPA_PLATFORM", "xcb;wayland");
#endif
}
#ifdef USING_QT6
QT_LINUX_WINDOW_ENGINE admDetectQtEngine()
{
    if (engineDetected)
        return qtEngine;
    QString pname = currentQApplication()->platformName();
    ADM_info("Running on platform %s\n", pname.toLatin1().constData());
    // Don't rely on native interfaces here, they are not available if their revision has changed between
    // the version of Qt we were built with and the one we are running with (QWaylandApplication: 6.10 -> 6.11).
    if (pname.startsWith("xcb"))
    {
        ADM_info("Running on X11\n");
        qtEngine = QT_X11_ENGINE;
    }
    else if (pname.startsWith("wayland"))
    {
        ADM_info("Running on Wayland\n");
        qtEngine = QT_WAYLAND_ENGINE;
    }
    return qtEngine;
}
#else
// QT4 or 5 are only supporting X11
QT_LINUX_WINDOW_ENGINE admDetectQtEngine()
{
    return QT_X11_ENGINE;
}

#endif
#endif
