/***************************************************************************
                          Color grading filter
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
#include <string>
#include "ADM_default.h"
#include "ADM_coreVideoFilter.h"
#include "ADM_coreVideoFilterInternal.h"
#include "DIA_factory.h"
#include "colorGrading.h"
#include "colorGrading_desc.cpp"
#include "ADM_vidColorGrading.h"

extern uint8_t DIA_getColorGrading(colorGrading *param, ADM_coreVideoFilter *in);

DECLARE_VIDEO_FILTER_PARTIALIZABLE(   ADMVideoColorGrading,     // Class
                                      1,0,0,                    // Version
                                      ADM_UI_TYPE_BUILD,        // UI
                                      VF_COLORS,                // Category
                                      "colorGrading",           // internal name (must be uniq!)
                                      QT_TRANSLATE_NOOP("colorGrading","Color grading"),            // Display name
                                      QT_TRANSLATE_NOOP("colorGrading","Exposure, contrast, white balance, shadows/highlights, and 3-way color.") // Description
                                  );

/**
    \fn ctor
*/
ADMVideoColorGrading::ADMVideoColorGrading(ADM_coreVideoFilter *in, CONFcouple *couples) : ADM_coreVideoFilter(in, couples)
{
    ColorGradingEngine::resetParams(&_param);
    if(couples)
        ADM_paramLoadPartial(couples, colorGrading_param, &_param);
    engine = new ColorGradingEngine();
}
/**
    \fn dtor
*/
ADMVideoColorGrading::~ADMVideoColorGrading()
{
    delete engine;
    engine = NULL;
}
/**
    \fn configure
*/
bool ADMVideoColorGrading::configure(void)
{
    return DIA_getColorGrading(&_param, previousFilter);
}
/**
    \fn getConfiguration
*/
const char *ADMVideoColorGrading::getConfiguration(void)
{
    static char s[1536];
    std::string out;
    char tmp[128];
#define ADD(...) { snprintf(tmp, sizeof(tmp), __VA_ARGS__); if(out.size()) out += ", "; out += tmp; }
    if(_param.exposure != 0.f) ADD("Exposure %+.2f EV", _param.exposure);
    if(_param.contrast != 0.f) ADD("Contrast %+.0f", _param.contrast * 100.f);
    if(_param.highlights != 0.f) ADD("Highlights %+.0f", _param.highlights * 100.f);
    if(_param.shadows != 0.f) ADD("Shadows %+.0f", _param.shadows * 100.f);
    if(_param.whites != 0.f) ADD("Whites %+.0f", _param.whites * 100.f);
    if(_param.blacks != 0.f) ADD("Blacks %+.0f", _param.blacks * 100.f);
    if(_param.clarity != 0.f) ADD("Clarity %+.0f", _param.clarity * 100.f);
    if(_param.temperature != 0.f) ADD("Temperature %+.0f", _param.temperature * 100.f);
    if(_param.tint != 0.f) ADD("Tint %+.0f", _param.tint * 100.f);
    if(_param.vibrance != 0.f) ADD("Vibrance %+.0f", _param.vibrance * 100.f);
    if(_param.saturation != 0.f) ADD("Saturation %+.0f", _param.saturation * 100.f);
    if(_param.hueShift != 0.f) ADD("Hue %+.0f\xC2\xB0", _param.hueShift);   // UTF-8 degree sign
    if(_param.liftAmount != 0.f || _param.liftLuma != 0.f || _param.gammaAmount != 0.f || _param.gammaLuma != 0.f
        || _param.gainAmount != 0.f || _param.gainLuma != 0.f
        || _param.liftSat != 0.f || _param.gammaSat != 0.f || _param.gainSat != 0.f)
        ADD("3-way color");
#undef ADD
    if(!out.size()) out = "Neutral";
    snprintf(s, sizeof(s), "%s", out.c_str());
    return s;
}
/**
    \fn getCoupledConf
*/
bool ADMVideoColorGrading::getCoupledConf(CONFcouple **couples)
{
    return ADM_paramSave(couples, colorGrading_param, &_param);
}
/**
    \fn setCoupledConf
*/
void ADMVideoColorGrading::setCoupledConf(CONFcouple *couples)
{
    ADM_paramLoadPartial(couples, colorGrading_param, &_param);
}
/**
    \fn getNextFrame
*/
bool ADMVideoColorGrading::getNextFrame(uint32_t *fn, ADMImage *image)
{
    if(!previousFilter->getNextFrame(fn, image)) return false;
    engine->process(image, _param);
    return true;
}
// EOF
