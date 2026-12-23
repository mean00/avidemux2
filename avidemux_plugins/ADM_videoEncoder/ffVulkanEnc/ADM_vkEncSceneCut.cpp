/***************************************************************************
    \file ADM_vkEncSceneCut.cpp
    \brief Scene-cut detection for the Vulkan encoders (see ADM_vkEncSceneCut.h)

    Score of a picture against the previous one, from 0 (same) to about 1 (cut):
      - structure: mean absolute difference of the thumbnails once each is
        centred on its own mean, so fades and exposure changes do not count,
      - distribution: half the L1 distance of the normalized histograms, so
        motion inside the same scene (pans) counts little,
    combined as a geometric mean: a cut needs both to change.
    A cut is declared when the score is above an absolute threshold set by the
    sensitivity, and well above the recent average (fast action raises the bar),
    and at least minGop pictures after the last IDR.
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <math.h>
#include <string.h>
#include "ADM_default.h"
#include "ADM_image.h"
#include "ADM_vkEncSceneCut.h"

#define SAD_FULL 32.f   ///< mean deviation (luma units) scoring 1
#define HIST_FULL 0.5f  ///< histogram distance scoring 1
#define EMA_FACTOR 2.5f ///< a cut must score this much above the recent average
#define EMA_DECAY 0.9f

/**
    \fn ctor
*/
ADM_vkEncSceneCut::ADM_vkEncSceneCut(uint32_t sensitivity, uint32_t minG, uint32_t maxG)
{
    if (sensitivity < 1)
        sensitivity = 1;
    if (sensitivity > 100)
        sensitivity = 100;
    threshold = 0.75f - 0.006f * (float)sensitivity; // 40 -> 0.51, 100 -> 0.15
    maxGop = maxG ? maxG : 1;
    minGop = minG < maxGop ? minG : maxGop - 1;
    memset(&prev, 0, sizeof(prev));
    havePrev = false;
    ema = 0;
    sinceKey = 0;
    forced = 0;
    frameNo = 0;
}

/**
    \fn buildStats
    \brief Same definition as admVulkan::prepareEncodeFrame (shaders/encprep.comp)
*/
bool ADM_vkEncSceneCut::buildStats(ADMImage *img, vkSceneStats *st)
{
    const int w = img->_width, h = img->_height;
    const uint8_t *base = img->GetReadPtr(PLANAR_Y);
    const int pitch = img->GetPitch(PLANAR_Y);
    if (!base || w < VKSC_THUMB_W || h < VKSC_THUMB_H)
        return false;
    memset(st->hist, 0, sizeof(st->hist));
    for (int cy = 0; cy < VKSC_THUMB_H; cy++)
    {
        const int y0 = cy * h / VKSC_THUMB_H, y1 = (cy + 1) * h / VKSC_THUMB_H;
        for (int cx = 0; cx < VKSC_THUMB_W; cx++)
        {
            const int x0 = cx * w / VKSC_THUMB_W, x1 = (cx + 1) * w / VKSC_THUMB_W;
            uint32_t sum = 0, cnt = 0;
            for (int y = y0; y < y1; y += 2)
            {
                const uint8_t *line = base + (size_t)y * pitch;
                for (int x = x0; x < x1; x += 2)
                {
                    const uint32_t v = line[x];
                    sum += v;
                    cnt++;
                    st->hist[v >> 3]++;
                }
            }
            st->thumb[cy * VKSC_THUMB_W + cx] = cnt ? (uint16_t)((sum * 16 + cnt / 2) / cnt) : 0;
        }
    }
    return true;
}

/**
    \fn score
*/
float ADM_vkEncSceneCut::score(const vkSceneStats *a, const vkSceneStats *b)
{
    const int n = VKSC_THUMB_W * VKSC_THUMB_H;
    double ma = 0, mb = 0;
    for (int i = 0; i < n; i++)
    {
        ma += a->thumb[i];
        mb += b->thumb[i];
    }
    ma /= n;
    mb /= n;
    double sad = 0;
    for (int i = 0; i < n; i++)
        sad += fabs(((double)a->thumb[i] - ma) - ((double)b->thumb[i] - mb));
    sad /= 16. * n; // luma units

    double ta = 0, tb = 0;
    for (int i = 0; i < VKSC_HIST_BINS; i++)
    {
        ta += a->hist[i];
        tb += b->hist[i];
    }
    double hd = 0;
    if (ta > 0 && tb > 0)
    {
        for (int i = 0; i < VKSC_HIST_BINS; i++)
            hd += fabs(a->hist[i] / ta - b->hist[i] / tb);
        hd *= 0.5;
    }
    const float s = (float)(sad / SAD_FULL);
    const float d = (float)(hd / HIST_FULL);
    return sqrtf(s * d);
}

/**
    \fn advance
    \brief Track the distance to the last IDR. The encoder places one itself every maxGop pictures.
*/
void ADM_vkEncSceneCut::advance(bool key)
{
    if (key || frameNo == 0 || sinceKey + 1 >= maxGop)
        sinceKey = 0;
    else
        sinceKey++;
    frameNo++;
}

/**
    \fn isCut
*/
bool ADM_vkEncSceneCut::isCut(const vkSceneStats *st)
{
    bool cut = false;
    if (havePrev && frameNo > 0)
    {
        const float sc = score(&prev, st);
        const bool candidate = sc > threshold && sc > EMA_FACTOR * ema;
        if (candidate && sinceKey + 1 >= minGop)
        {
            cut = true;
            forced++;
            ADM_info("[ffVulkanEnc] Scene cut at picture %" PRIu64 " (score %.3f, average %.3f, %u since IDR)\n",
                     frameNo, sc, ema, sinceKey + 1);
        }
        if (!candidate) // a cut does not raise the bar for the next one
            ema = EMA_DECAY * ema + (1.f - EMA_DECAY) * sc;
    }
    prev = *st;
    havePrev = true;
    advance(cut);
    return cut;
}

/**
    \fn skip
*/
void ADM_vkEncSceneCut::skip(void)
{
    havePrev = false;
    advance(false);
}
// EOF
