/***************************************************************************
                    Color grading engine, internal declarations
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
/*
    Shared by cgEngine.cpp (C code, dispatch) and cgEngineSSE.cpp (SSE code).
    Naming: a C function "something" has its SSE counterpart "somethingSSE".
    Both give the same output, bit for bit.
*/
#pragma once
#include <stdint.h>
#include "ADM_cpuSIMD.h"
#include "cgEngine.h"

/* ----------------------------------------------------------------------
                            LUT pass
   ---------------------------------------------------------------------- */
static const uint8_t bayer8[64] =
{
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21
};

typedef struct
{
    const int16_t *lut;
    uint8_t *py, *pu, *pv;
    int     sy, su, sv;
    int     w, h, cw, ch;
    bool    dither;
    int     idxY[256], frY[256];
    int     idxU[256], idxV[256], frC[256];
} applyJob;

#define TETRA_DY 4
#define TETRA_DU (4 * CG_LUT_NY)
#define TETRA_DV (4 * CG_LUT_NY * CG_LUT_NC)

/**
    \fn tetraSelect
    \brief tetrahedral interpolation: the 4 corners and weights (sum 256) of the tetrahedron
           containing (fy, fu, fv), all in 1/256
*/
static inline void tetraSelect(const int16_t *c0, int fy, int fu, int fv, const int16_t **c1, const int16_t **c2, int *w)
{
    if(fy >= fu)
    {
        if(fu >= fv)      { *c1 = c0 + TETRA_DY; *c2 = *c1 + TETRA_DU; w[0] = 256 - fy; w[1] = fy - fu; w[2] = fu - fv; w[3] = fv; }
        else if(fy >= fv) { *c1 = c0 + TETRA_DY; *c2 = *c1 + TETRA_DV; w[0] = 256 - fy; w[1] = fy - fv; w[2] = fv - fu; w[3] = fu; }
        else              { *c1 = c0 + TETRA_DV; *c2 = *c1 + TETRA_DY; w[0] = 256 - fv; w[1] = fv - fy; w[2] = fy - fu; w[3] = fu; }
    }else
    {
        if(fv >= fu)      { *c1 = c0 + TETRA_DV; *c2 = *c1 + TETRA_DU; w[0] = 256 - fv; w[1] = fv - fu; w[2] = fu - fy; w[3] = fy; }
        else if(fv >= fy) { *c1 = c0 + TETRA_DU; *c2 = *c1 + TETRA_DV; w[0] = 256 - fu; w[1] = fu - fv; w[2] = fv - fy; w[3] = fy; }
        else              { *c1 = c0 + TETRA_DU; *c2 = *c1 + TETRA_DY; w[0] = 256 - fu; w[1] = fu - fy; w[2] = fy - fv; w[3] = fv; }
    }
}

/// interpolation of the 4 luma pixels of a 2x2 block: res = luma in 1/64 code units, su / sv = chroma sums
typedef void (*cgTetraBlockFn)(const applyJob *a, const int16_t *base, const int *yy, int fu, int fv,
                               int *res, int *su, int *sv);

/**
    \fn applyRowsTemplate
    \brief LUT pass over chroma rows cy0..cy1-1, shared by applyRows (C) and applyRowsSSE:
           only the interpolation (BLOCK) differs. Rounding and dither are done here.
*/
template <cgTetraBlockFn BLOCK>
static inline void applyRowsTemplate(const applyJob *a, int cy0, int cy1)
{
    for(int cy = cy0; cy < cy1; cy++)
    {
        uint8_t *u = a->pu + cy * a->su;
        uint8_t *v = a->pv + cy * a->sv;
        int ly0 = 2 * cy;
        int ly1 = 2 * cy + 1;
        bool two = (ly1 < a->h);
        uint8_t *y0 = a->py + ly0 * a->sy;
        uint8_t *y1 = a->py + (two ? ly1 : ly0) * a->sy;
        const uint8_t *dRow0 = bayer8 + ((ly0 & 7) << 3);
        const uint8_t *dRow1 = bayer8 + ((ly1 & 7) << 3);
        const uint8_t *dRowC = bayer8 + (((cy + 3) & 7) << 3);
        for(int cx = 0; cx < a->cw; cx++)
        {
            int uc = u[cx], vc = v[cx];
            int fu = a->frC[uc], fv = a->frC[vc];
            const int16_t *base = a->lut + a->idxU[uc] + a->idxV[vc];
            int lx0 = 2 * cx;
            int lx1 = 2 * cx + 1;
            if(lx1 >= a->w) lx1 = lx0;
            int su, sv;
            int yy[4] = { y0[lx0], y0[lx1], y1[lx0], y1[lx1] };
            int res[4];
            BLOCK(a, base, yy, fu, fv, res, &su, &sv);
            if(a->dither)
            {
                int dx0 = lx0 & 7, dx1 = lx1 & 7;
                y0[lx0] = (uint8_t)((res[0] + dRow0[dx0]) >> 6);
                if(lx1 != lx0) y0[lx1] = (uint8_t)((res[1] + dRow0[dx1]) >> 6);
                if(two)
                {
                    y1[lx0] = (uint8_t)((res[2] + dRow1[dx0]) >> 6);
                    if(lx1 != lx0) y1[lx1] = (uint8_t)((res[3] + dRow1[dx1]) >> 6);
                }
                int dc = dRowC[(cx + 5) & 7];
                u[cx] = (uint8_t)((((su + 512) >> 10) + dc) >> 6);
                v[cx] = (uint8_t)((((sv + 512) >> 10) + (63 - dc)) >> 6);
            }else
            {
                y0[lx0] = (uint8_t)((res[0] + 32) >> 6);
                if(lx1 != lx0) y0[lx1] = (uint8_t)((res[1] + 32) >> 6);
                if(two)
                {
                    y1[lx0] = (uint8_t)((res[2] + 32) >> 6);
                    if(lx1 != lx0) y1[lx1] = (uint8_t)((res[3] + 32) >> 6);
                }
                u[cx] = (uint8_t)((su + 32768) >> 16);
                v[cx] = (uint8_t)((sv + 32768) >> 16);
            }
        }
    }
}

/* ----------------------------------------------------------------------
                    local stage (shadows / highlights / clarity)
   ---------------------------------------------------------------------- */
#define CG_TONE_TAB 4096

/**
    \struct localRow
    \brief per row constants of the local stage pixel loops
*/
struct localRow
{
    float black, range, invRange, yLo, yHi, cLo, cHi;
    const float *gTab, *kTab;
};

/* ----------------------------------------------------------------------
                    SSE counterparts (cgEngineSSE.cpp)
   ---------------------------------------------------------------------- */
#ifdef ADM_CPU_HAS_SIMD
/// LUT pass over chroma rows cy0..cy1-1 (C: applyRows)
void applyRowsSSE(const applyJob *a, int cy0, int cy1);
/// luma pixels x = 4k..4k+3 for k = 1..kEnd-1 (C: localLuma)
void localLumaSSE(const localRow &c, uint8_t *yr, const float *rowA, const float *rowB,
                  const float *dRow, float *gainRow, int kEnd);
/// chroma columns cx = 4m..4m+3 for m < mEnd (C: localChroma)
void localChromaSSE(const localRow &c, uint8_t *u, uint8_t *v, const float *gainRow, int mEnd);
#endif
