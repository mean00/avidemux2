/***************************************************************************
                          Color grading filter, preview
        Copyright 2026 szlldm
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
#include <vector>
#include "colorGrading.h"
#include "cgEngine.h"
#include "cgScopes.h"

class Ui_colorGradingWindow;

/**
    \class flyColorGrading
*/
class flyColorGrading : public ADM_flyDialogYuv
{
  public:
    colorGrading            param;
    ColorGradingEngine      *engine;
    cgFrameStats            stats;          // measurements of the shown frame
    bool                    statsOriginal;  // stats (and scope) are of the original ("Peek Original" held)
    float                   kr, kb;
    int                     overlayMode;    // CG_OVERLAY_xxx, preview only
    int                     scopeType;      // CG_SCOPE_xxx
    bool                    scopeZoom;
    std::vector<uint32_t>   trace;          // scope trace, traceW x traceH device pixels
    int                     traceW, traceH;
    float                   hist[4 * CG_HIST_N];
    float                   clip[8];
    double                  lastMs;
    Ui_colorGradingWindow   *window;

    uint8_t     processYuv(ADMImage *in, ADMImage *out);
    virtual bool process(void);         // also feeds the scopes while "Peek Original" is held
    void        renderScope(ADMImage *img, bool original);   // also measures img for the info text
    uint8_t     download(void);
    uint8_t     upload(void);
    void        setTabOrder(std::vector<QWidget *> &controls);

                flyColorGrading(QDialog *parent, uint32_t width, uint32_t height, ADM_coreVideoFilter *in,
                                ADM_QCanvas *canvas, ADM_flyNavSlider *slider);
    virtual     ~flyColorGrading();
};
