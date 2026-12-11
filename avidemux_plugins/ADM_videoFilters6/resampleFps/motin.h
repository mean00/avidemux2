/***************************************************************************
                          Motion interpolation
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

#include "ADM_default.h"
#include "ADM_image.h"

struct motinPriv;

class motin
{
  private:
    motinPriv * priv;
  public:
    motin(int width, int height);
    ~motin();

    bool estimateMotion(ADMImage *imgA, ADMImage *imgB); // returns false when motion interpolation can not be used for this pair
    bool interpolate(ADMImage *dst, double t);
    bool sceneChanged(void);
};
