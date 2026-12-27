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
#include <QElapsedTimer>
#include "DIA_flyDialogQt4.h"
#include "ADM_default.h"
#include "DIA_flyColorGrading.h"
#include "Q_colorGrading.h"

/**
    \fn ctor
*/
flyColorGrading::flyColorGrading(QDialog *parent, uint32_t width, uint32_t height, ADM_coreVideoFilter *in,
                                 ADM_QCanvas *canvas, ADM_flyNavSlider *slider)
    : ADM_flyDialogYuv(parent, width, height, in, canvas, slider, RESIZE_AUTO)
{
    ColorGradingEngine::resetParams(&param);
    engine = new ColorGradingEngine();
    memset(&stats, 0, sizeof(stats));
    kr = 0.2126f;
    kb = 0.0722f;
    overlayMode = CG_OVERLAY_NONE;
    scopeType = CG_SCOPE_HISTOGRAM_LUMA;
    scopeZoom = false;
    traceW = traceH = 0;
    memset(hist, 0, sizeof(hist));
    memset(clip, 0, sizeof(clip));
    lastMs = 0;
    window = NULL;
    statsOriginal = false;
}
/**
    \fn dtor
*/
flyColorGrading::~flyColorGrading()
{
    delete engine;
    engine = NULL;
}
/**
    \fn processYuv
*/
uint8_t flyColorGrading::processYuv(ADMImage *in, ADMImage *out)
{
    out->duplicate(in);
    ColorGradingEngine::matrixCoefficients(in, param.matrix, &kr, &kb);

    QElapsedTimer timer;
    timer.start();
    engine->process(out, param);
    lastMs = timer.nsecsElapsed() / 1e6;

    renderScope(out, false);
    cgOverlay(overlayMode, out, kr, kb);
    return 1;
}
/**
    \fn renderScope
    \brief scope and measurements (info text) of the shown frame: graded, or the original
           while "Peek Original" is held
*/
void flyColorGrading::renderScope(ADMImage *img, bool original)
{
    if(!window) return;
    engine->analyze(img, param, &stats);
    statsOriginal = original;
    window->scopeTraceSize(scopeType, &traceW, &traceH);
    if(traceW < 1 || traceH < 1) { traceW = CG_SCOPE_W; traceH = CG_SCOPE_H; }
    trace.resize((size_t)traceW * traceH);
    cgComputeScope(scopeType, scopeZoom, img, kr, kb, traceW, traceH, &trace[0], hist, clip, engine);
    window->updateAnalyzer();
}
/**
    \fn process
    \brief while "Peek Original" is held the filter is bypassed (processYuv is not called):
           the scopes and the measurements then show the original frame as well
*/
bool flyColorGrading::process(void)
{
    bool r = ADM_flyDialogYuv::process();
    if(_bypassFilter && _gotPic)
    {
        ColorGradingEngine::matrixCoefficients(_yuvBuffer, param.matrix, &kr, &kb);
        renderScope(_yuvBuffer, true);
    }
    return r;
}
/**
    \fn upload
*/
uint8_t flyColorGrading::upload(void)
{
    if(window)
        window->paramsToUi(param);
    return 1;
}
/**
    \fn download
*/
uint8_t flyColorGrading::download(void)
{
    if(window)
        window->uiToParams(&param);
    return 1;
}
/**
    \fn setTabOrder
*/
void flyColorGrading::setTabOrder(std::vector<QWidget *> &controls)
{
    Ui_colorGradingDialog *w = (Ui_colorGradingDialog *)_cookie;
    controls.insert(controls.end(), buttonList.begin(), buttonList.end());
    controls.push_back(w->horizontalSlider);
    for(size_t i = 0; i + 1 < controls.size(); i++)
        _parent->setTabOrder(controls[i], controls[i + 1]);
}
// EOF
