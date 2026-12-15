/***************************************************************************
    \file ADM_vkEncSceneCut.h
    \brief Scene-cut detection for the Vulkan encoders: Vulkan Video has no lookahead,
           the encoder only places IDRs every GOP. We force one on scene changes.

    Each picture is reduced to a luma thumbnail and a luma histogram, on the GPU
    by admVulkan::prepareEncodeFrame for Vulkan frames, on the CPU by buildStats
    for software images (same definition, see ADM_coreVulkan.h). Each picture is
    compared with the previous one only: no frame is held back.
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
#include <stdint.h>
#include "ADM_coreVulkan.h"

class ADMImage;

#define VKSC_THUMB_W 64
#define VKSC_THUMB_H 36
#define VKSC_HIST_BINS ADM_VK_ENCPREP_HIST_BINS

/**
    \struct vkSceneStats
*/
struct vkSceneStats
{
    uint16_t thumb[VKSC_THUMB_W * VKSC_THUMB_H]; ///< mean luma per cell, 1/16 units
    uint32_t hist[VKSC_HIST_BINS];               ///< luma >> 3
};

/**
    \class ADM_vkEncSceneCut
*/
class ADM_vkEncSceneCut
{
  public:
    /// sensitivity 1..100, minGop: minimum distance between two IDRs, maxGop: the encoder's GOP size
    ADM_vkEncSceneCut(uint32_t sensitivity, uint32_t minGop, uint32_t maxGop);
    /// CPU statistics of a software YV12 image
    static bool buildStats(ADMImage *img, vkSceneStats *st);
    /// Feed the statistics of the next picture (display order). True: force an IDR on it.
    bool isCut(const vkSceneStats *st);
    /// Feed a picture without statistics (they could not be computed): no cut, the history is dropped
    void skip(void);
    uint32_t nbForced(void) const { return forced; }

  private:
    vkSceneStats prev;
    bool havePrev;
    float threshold;
    float ema;
    uint32_t minGop, maxGop;
    uint32_t sinceKey; ///< pictures since the last IDR, ours or the encoder's
    uint32_t forced;
    uint64_t frameNo;

    float score(const vkSceneStats *a, const vkSceneStats *b);
    void advance(bool key);
};
// EOF
