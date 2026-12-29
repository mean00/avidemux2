
/***************************************************************************
    \brief Class to handle native (QT/Gtk render)
    \author (C) 2010 by mean  email                : fixounet@free.fr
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
#include "../../qt4/ADM_userInterfaces/ADM_gui/T_preview.h"
#include "ADM_threads.h"
#include <QBackingStore>
#include <QImage>
#include <QWidget>
/**
    \fn class simpleRender
*/
class simpleRender : public VideoRenderBase, public ADM_QvideoDrawer
{
  protected:
    GUI_WindowInfo info;
    uint8_t *videoBuffer;
    void *handle;
    int paintEngineType;
    bool cleanup(void);
    bool allocateStuff(void);
    QImage myImage;
    ADM_Qvideo *videoWidget;
    bool nativeWayland;          // the video widget is a wl_subsurface
    QBackingStore *backingStore; // used only if nativeWayland
    admMutex lock;

  public:
    simpleRender(void);
    ~simpleRender();
    virtual bool init(GUI_WindowInfo *window, uint32_t w, uint32_t h, float zoom);
    virtual bool stop(void);
    virtual bool displayImage(ADMImage *pic);
    virtual bool changeZoom(float newZoom);
    virtual bool refresh(void);
    virtual bool usingUIRedraw(void)
    {
        return true;
    };
    const char *getName()
    {
        return "RGB";
    }
    bool draw(QWidget *widget, QPaintEvent *ev);
    bool drawWayland(QWidget *widget);
};
