/**/
/***************************************************************************
                          DIA_flyBlur
                             -------------------

			   Ui for Blur

    begin                : 08 Apr 2005
    copyright            : (C) 2004/7 by mean
    email                : fixounet@free.fr
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/

#include "ADM_default.h"
#include "DIA_flyBlur.h"
#include "ADM_vidBlur.h"

/************* COMMON PART *********************/

/**
 */
flyBlur::flyBlur (QDialog *parent,uint32_t width,uint32_t height,ADM_coreVideoFilter *in,
                                    ADM_QCanvas *canvas, ADM_flyNavSlider *slider) : ADM_flyDialogYuv(parent, width, height, in, canvas, slider, RESIZE_AUTO)
  {
    ADMVideoBlur::BlurCreateBuffers(_w, _h, &rgbBufStride, &rgbBufRaw, &rgbBufImage, &convertYuvToRgb, &convertRgbToYuv);
    rubber=new ADM_rubberControl(this,canvas);
    _ox=0;
    _oy=0;
    _ow=width;
    _oh=height;
  }
/**
 * 
 */
flyBlur::~flyBlur()
{
    ADMVideoBlur::BlurDestroyBuffers(rgbBufRaw, rgbBufImage, convertYuvToRgb, convertRgbToYuv);
    // rubber will be destroyed with canvas
}

static int bound(int val, int other, int maxx)
{
   int r=(int)maxx-(int)(val+other);
   if(r<0) 
        r=0;
   return r;
}

/**
 * \fn adjustRubber
 */
void flyBlur::adjustRubber(void)
{
    int x=(int)((double)left * _zoom + 0.49);
    int y=(int)((double)top * _zoom + 0.49);
    int w = bound(left,right,_w);
    int h = bound(top,bottom,_h);

    w = (int)((double)w * _zoom + 0.49);
    h = (int)((double)h * _zoom + 0.49);

    blockChanges(true);
    rubber->nestedIgnore++;
    rubber->move(x,y);
    rubber->resize(w,h);
    rubber->nestedIgnore--;
    blockChanges(false);
}

/**
 * \fn hideRubber
 */
void flyBlur::hideRubber(bool hide)
{
    rubber_is_hidden = hide;
    rubber->rubberband->setVisible(!rubber_is_hidden);
}

/**
 * \fn bandResized
 * @param x
 * @param y
 * @param w
 * @param h
 * @return 
 */
bool    flyBlur::bandResized(int x,int y,int w, int h)
{
    //aprintf("Rubber resized: x=%d, y=%d, w=%d, h=%d\n",x,y,w,h);

    const int edges = rubber->resizeEdges();
    if(!edges)
        return false;

    double halfzoom=_zoom/2-0.01;
    int normX, normY, normW, normH;
    normX=(int)(((double)x+halfzoom)/_zoom);
    normY=(int)(((double)y+halfzoom)/_zoom);
    normW=(int)(((double)w+halfzoom)/_zoom);
    normH=(int)(((double)h+halfzoom)/_zoom);
    if(normX<0) normX=0;
    if(normY<0) normY=0;

    // update only the edges dragged by the user
    if(edges & ADM_rubberControl::ADM_RUBBER_EDGE_LEFT)   left   = normX;
    if(edges & ADM_rubberControl::ADM_RUBBER_EDGE_TOP)    top    = normY;
    if(edges & ADM_rubberControl::ADM_RUBBER_EDGE_RIGHT)  right  = bound(normX,normW,_w);
    if(edges & ADM_rubberControl::ADM_RUBBER_EDGE_BOTTOM) bottom = bound(normY,normH,_h);

    upload(false,true); // keep rubberband in sync with the rounded values
    sameImage();
    return true; 
}
/**
 * \fn bandMoved
 * @param x
 * @param y
 * @param w
 * @param h
 * @return 
 */
bool    flyBlur::bandMoved(int x,int y,int w, int h)
{
    double halfzoom=_zoom/2-0.01;

    int normX, normY, normW, normH;
    normX=(int)(((double)x+halfzoom)/_zoom);
    normY=(int)(((double)y+halfzoom)/_zoom);
    normW=(int)(((double)w+halfzoom)/_zoom);
    normH=(int)(((double)h+halfzoom)/_zoom);

    // bound checks are done in rubber control

    right=bound(normX,normW,_w);
    bottom=bound(normY,normH,_h);

    if(normX<0) normX=0;
    if(normY<0) normY=0;

    top=normY;
    left=normX;

    upload(false,false);
    sameImage();
  
    return true; 
}


uint8_t  flyBlur::update(void)
{
    return 1;
}
/**
    \fn processYuv
*/
uint8_t   flyBlur::processYuv(ADMImage *in,ADMImage *out )
{
    out->duplicate(in);

    param.left = left;
    param.top = top;
    param.right = right;
    param.bottom = bottom;
    // Do it!
    ADMVideoBlur::BlurProcess_C(out,in->GetWidth(PLANAR_Y),in->GetHeight(PLANAR_Y),param, rgbBufStride, rgbBufRaw, rgbBufImage, convertYuvToRgb, convertRgbToYuv);
    return 1;
}

