/***************************************************************************
    \file ADM_toneMapper.h
    \brief HDR (PQ / HLG) to SDR (BT.709 / BT.1886) tone mapping

    The algorithm follows mpv's default "gpu-next" renderer (libplacebo):
    tone curves applied per LMS cone in the PQ domain with a hue preserving
    maxRGB gain and film response blend, IPT based gamut mapping, dynamic
    peak detection with temporal smoothing and blue noise dithering.
 ***************************************************************************/

/***************************************************************************
    copyright            : (C) 2007 by mean
    email                : fixounet@free.fr
    copyright (c) 2006 Michael Niedermayer <michaelni@gmx.at>
    copyright            : (C) 2021-2026 the Avidemux developers

    Contains code ported from libplacebo (https://code.videolan.org/videolan/libplacebo):
    src/tone_mapping.c, src/gamut_mapping.c, src/colorspace.c,
    src/shaders/colorspace.c, src/dither.c
        Copyright (C) the libplacebo authors (Niklas Haas and contributors)
    The blue noise generator (from src/dither.c, originally from mpv):
        Copyright (C) 2013 Wessel Dankers <wsl@fruit.je>

    libplacebo is licensed under the GNU Lesser General Public License,
    version 2.1 or (at your option) any later version. As permitted by
    section 3 of the LGPL v2.1, the ported code is distributed here under
    the terms of the GNU General Public License, version 2 or later.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#ifndef ADM_TONEMAPPER_H
#define ADM_TONEMAPPER_H

#include "ADM_coreImage6_export.h"
#include "ADM_rgb.h" // To have colors
#include "ADM_threads.h"

/// Tone mapping curves. 0 disables tone mapping. Values are stored in prefs and project scripts.
enum ADM_HDR_TONEMAP
{
    ADM_HDR_TONEMAP_DISABLED = 0,
    ADM_HDR_TONEMAP_SPLINE,         ///< default of mpv / libplacebo ("auto")
    ADM_HDR_TONEMAP_BT2390,
    ADM_HDR_TONEMAP_BT2446A,
    ADM_HDR_TONEMAP_ST2094_40,
    ADM_HDR_TONEMAP_ST2094_10,
    ADM_HDR_TONEMAP_REINHARD,
    ADM_HDR_TONEMAP_MOBIUS,
    ADM_HDR_TONEMAP_HABLE,
    ADM_HDR_TONEMAP_GAMMA,
    ADM_HDR_TONEMAP_LINEAR,
    ADM_HDR_TONEMAP_LINEAR_LIGHT,
    ADM_HDR_TONEMAP_CLIP,
    ADM_HDR_TONEMAP_NB
};

/// Gamut mapping modes. Values are stored in prefs and project scripts.
enum ADM_HDR_GAMUT
{
    ADM_HDR_GAMUT_PERCEPTUAL = 0,   ///< default of mpv / libplacebo ("auto")
    ADM_HDR_GAMUT_RELATIVE,
    ADM_HDR_GAMUT_SATURATION,
    ADM_HDR_GAMUT_ABSOLUTE,
    ADM_HDR_GAMUT_DESATURATE,
    ADM_HDR_GAMUT_DARKEN,
    ADM_HDR_GAMUT_CLIP,
    ADM_HDR_GAMUT_LINEAR,
    ADM_HDR_GAMUT_HIGHLIGHT,        ///< mpv "warn": highlights out of gamut pixels
    ADM_HDR_GAMUT_NB
};

/// Speed / quality trade-off of the tone mapper. Values are stored in prefs and project scripts.
enum ADM_HDR_QUALITY
{
    ADM_HDR_QUALITY_FAST = 0,       ///< preview: one 17^3 Y'CbCr -> Y'CbCr LUT in integer arithmetic, peak detection from luma, 4:2:0 processing
    ADM_HDR_QUALITY_BALANCED,       ///< 25^3 LUT, bilinear chroma, 4:2:0 processing
    ADM_HDR_QUALITY_HIGH,           ///< 65^3 LUT, Lanczos chroma, 4:4:4 processing
    ADM_HDR_QUALITY_NB
};

#define DEFAULT_TONEMAPPING_HDR         ADM_HDR_TONEMAP_DISABLED ///< tone mapping is opt-in; spline is mpv's default curve
#define DEFAULT_GAMUT_MAPPING_HDR       ADM_HDR_GAMUT_PERCEPTUAL
#define DEFAULT_TARGET_LUMINANCE_HDR    203.0   ///< nits, SDR reference white (ITU-R BT.2408), mpv default
#define DEFAULT_PEAK_DETECTION_HDR      true
#define DEFAULT_PEAK_PERCENTILE_HDR     100.0   ///< mpv default, its "high-quality" profile uses 99.995
#define DEFAULT_FILM_STRENGTH_HDR       0.3
#define DEFAULT_QUALITY_HDR             ADM_HDR_QUALITY_BALANCED

/**
    \class ADMToneMapperConfig
    \brief Tone mapping settings. The per-project settings are shared (static) by all instances,
           the target luminance always comes from the preferences.
*/
class ADM_COREIMAGE6_EXPORT ADMToneMapperConfig
{
  protected:
    static uint32_t method;
    static uint32_t gamut;
    static bool     peakDetection;
    static float    peakPercentile;
    static float    filmStrength;
    static uint32_t quality;
  public:
            ADMToneMapperConfig(bool init=false); ///< init=true resets the per-project settings to the defaults from the preferences
    void    getConfig(uint32_t * toneMappingMethod, uint32_t * gamutMethod, bool * peakDetect, float * percentile, float * film, uint32_t * qual, float * targetLuminance=NULL);
    void    setConfig(uint32_t toneMappingMethod, uint32_t gamutMethod, bool peakDetect, float percentile, float film, uint32_t qual);
};

class ADMImage;
struct ADMToneMapperPrivate;
/**
    \class ADMToneMapper
    \brief Converts a 10/12 bit HDR image to 8 bit SDR YV12. Keeps the peak detection state between frames.
*/
class ADM_COREIMAGE6_EXPORT ADMToneMapper
{
  protected:
    ADMToneMapperConfig     *config;
    ADMToneMapperPrivate    *priv;
  public :
                    ADMToneMapper(int sws_flag, int sw, int sh, int dw,int dh,ADM_pixelFormat from,ADM_pixelFormat to);
    /// Returns false if the source is not HDR or tone mapping is disabled, nothing is written then.
    bool            toneMap(ADMImage *sourceImage, ADMImage *destImage);
                    ~ADMToneMapper();
};

#endif
