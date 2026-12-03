//
// Author: szlldm, (C) 2021
//
// Copyright: See COPYING file that comes with this distribution
//
//

#include "ADM_default.h"

#include "DIA_factory.h"
#include "ADM_toneMapper.h"

int DIA_getHDRParams(uint32_t *toneMappingMethod, uint32_t *gamutMethod, bool *peakDetection, float *peakPercentile,
                     float *filmStrength, uint32_t *quality)
{
    diaMenuEntry toneMapEntries[] = {
        {ADM_HDR_TONEMAP_DISABLED, QT_TRANSLATE_NOOP("adm", "Disabled"), NULL},
        {ADM_HDR_TONEMAP_SPLINE, QT_TRANSLATE_NOOP("adm", "Spline (default)"), NULL},
        {ADM_HDR_TONEMAP_BT2390, QT_TRANSLATE_NOOP("adm", "ITU-R BT.2390 EETF"), NULL},
        {ADM_HDR_TONEMAP_BT2446A, QT_TRANSLATE_NOOP("adm", "ITU-R BT.2446 Method A"), NULL},
        {ADM_HDR_TONEMAP_ST2094_40, QT_TRANSLATE_NOOP("adm", "SMPTE ST 2094-40 (HDR10+)"), NULL},
        {ADM_HDR_TONEMAP_ST2094_10, QT_TRANSLATE_NOOP("adm", "SMPTE ST 2094-10"), NULL},
        {ADM_HDR_TONEMAP_REINHARD, QT_TRANSLATE_NOOP("adm", "Reinhard"), NULL},
        {ADM_HDR_TONEMAP_MOBIUS, QT_TRANSLATE_NOOP("adm", "Mobius"), NULL},
        {ADM_HDR_TONEMAP_HABLE, QT_TRANSLATE_NOOP("adm", "Hable (filmic)"), NULL},
        {ADM_HDR_TONEMAP_GAMMA, QT_TRANSLATE_NOOP("adm", "Gamma"), NULL},
        {ADM_HDR_TONEMAP_LINEAR, QT_TRANSLATE_NOOP("adm", "Linear (perceptual)"), NULL},
        {ADM_HDR_TONEMAP_LINEAR_LIGHT, QT_TRANSLATE_NOOP("adm", "Linear light"), NULL},
        {ADM_HDR_TONEMAP_CLIP, QT_TRANSLATE_NOOP("adm", "Clip"), NULL}};

    diaMenuEntry gamutMapEntries[] = {
        {ADM_HDR_GAMUT_PERCEPTUAL, QT_TRANSLATE_NOOP("adm", "Perceptual (default)"), NULL},
        {ADM_HDR_GAMUT_RELATIVE, QT_TRANSLATE_NOOP("adm", "Relative colorimetric"), NULL},
        {ADM_HDR_GAMUT_SATURATION, QT_TRANSLATE_NOOP("adm", "Saturation"), NULL},
        {ADM_HDR_GAMUT_ABSOLUTE, QT_TRANSLATE_NOOP("adm", "Absolute colorimetric"), NULL},
        {ADM_HDR_GAMUT_DESATURATE, QT_TRANSLATE_NOOP("adm", "Desaturate"), NULL},
        {ADM_HDR_GAMUT_DARKEN, QT_TRANSLATE_NOOP("adm", "Darken"), NULL},
        {ADM_HDR_GAMUT_CLIP, QT_TRANSLATE_NOOP("adm", "Clip"), NULL},
        {ADM_HDR_GAMUT_LINEAR, QT_TRANSLATE_NOOP("adm", "Linear desaturation"), NULL},
        {ADM_HDR_GAMUT_HIGHLIGHT, QT_TRANSLATE_NOOP("adm", "Highlight out of gamut pixels"), NULL}};

    diaMenuEntry qualityEntries[] = {
        {ADM_HDR_QUALITY_FAST, QT_TRANSLATE_NOOP("adm", "Fast preview"), NULL},
        {ADM_HDR_QUALITY_BALANCED, QT_TRANSLATE_NOOP("adm", "Balanced"), NULL},
        {ADM_HDR_QUALITY_HIGH, QT_TRANSLATE_NOOP("adm", "High (slow)"), NULL}};

    ELEM_TYPE_FLOAT dPercentile = *peakPercentile;
    ELEM_TYPE_FLOAT dFilm = *filmStrength;

    diaElemMenu menuToneMap(toneMappingMethod, QT_TRANSLATE_NOOP("adm", "_Tone mapping:"),
                            sizeof(toneMapEntries) / sizeof(diaMenuEntry), toneMapEntries);
    diaElemMenu menuGamutMap(gamutMethod, QT_TRANSLATE_NOOP("adm", "_Gamut mapping:"),
                             sizeof(gamutMapEntries) / sizeof(diaMenuEntry), gamutMapEntries);
    diaElemMenu menuQuality(quality, QT_TRANSLATE_NOOP("adm", "_Quality:"),
                            sizeof(qualityEntries) / sizeof(diaMenuEntry), qualityEntries);
    diaElemToggle togglePeak(peakDetection, QT_TRANSLATE_NOOP("adm", "Dynamic _peak detection"),
                             QT_TRANSLATE_NOOP("adm", "Measure the brightness of each frame, used where the video has no dynamic metadata"));
    diaElemFloatResettable floatPercentile(&dPercentile, QT_TRANSLATE_NOOP("adm", "Peak _percentile:"), 90., 100.,
                                           DEFAULT_PEAK_PERCENTILE_HDR,
                                           QT_TRANSLATE_NOOP("adm", "100 uses the brightest pixel, 99.995 ignores small specular highlights"), 3);
    diaElemFloatResettable floatFilm(&dFilm, QT_TRANSLATE_NOOP("adm", "_Film response strength:"), 0., 2.,
                                     DEFAULT_FILM_STRENGTH_HDR,
                                     QT_TRANSLATE_NOOP("adm", "0 preserves the chromaticity of highlights, higher values desaturate them towards white"));

    // Everything but the tone mapping menu is disabled while tone mapping is disabled. A menu holds at most
    // MENU_MAX_lINK (64) links: 12 entries x 4 widgets. The percentile follows the peak detection toggle
    // (only one controller per element), a disabled toggle disables it too.
    for (int i = 1; i < sizeof(toneMapEntries) / sizeof(diaMenuEntry); i++)
    {
        menuToneMap.link(toneMapEntries + i, 1, &menuQuality);
        menuToneMap.link(toneMapEntries + i, 1, &menuGamutMap);
        menuToneMap.link(toneMapEntries + i, 1, &togglePeak);
        menuToneMap.link(toneMapEntries + i, 1, &floatFilm);
    }
    togglePeak.link(1, &floatPercentile);

    diaElem *elems[] = {&menuToneMap, &menuQuality, &menuGamutMap, &togglePeak, &floatPercentile, &floatFilm};

    if (diaFactoryRun(QT_TRANSLATE_NOOP("adm", "HDR tone mapping"), sizeof(elems) / sizeof(diaElem *), elems))
    {
        *peakPercentile = dPercentile;
        *filmStrength = dFilm;
        return 1;
    }
    return 0;
}
