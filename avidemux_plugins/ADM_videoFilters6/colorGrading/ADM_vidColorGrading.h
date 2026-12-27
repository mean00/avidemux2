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
#pragma once
#include "colorGrading.h"
#include "cgEngine.h"

/**
    \class ADMVideoColorGrading
*/
class ADMVideoColorGrading : public ADM_coreVideoFilter
{
  protected:
    colorGrading        _param;
    ColorGradingEngine  *engine;

  public:
                        ADMVideoColorGrading(ADM_coreVideoFilter *in, CONFcouple *couples);
                        ~ADMVideoColorGrading();

    virtual const char  *getConfiguration(void);
    virtual bool        getNextFrame(uint32_t *fn, ADMImage *image);
    virtual bool        getCoupledConf(CONFcouple **couples);
    virtual void        setCoupledConf(CONFcouple *couples);
    virtual bool        configure(void);
};
