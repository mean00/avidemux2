/***************************************************************************
                    Color grading engine, SSE code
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
    SSE counterparts of the C code in cgEngine.cpp: "something" there is "somethingSSE" here.
    Only built where ADM_CPU_HAS_SIMD is defined (see ADM_cpuSIMD.h: SSE2 is part of x86_64,
    ARM64 goes through sse2neon); the dispatch is in cgEngine.cpp (ColorGradingEngine::useSimd).
    Same operations in the same order as the C code: the output is identical, bit for bit.
*/
#include <cmath>
#include <string.h>
#include "ADM_default.h"
#include "cgEngineInternal.h"

#ifdef ADM_CPU_HAS_SIMD

/* ----------------------------------------------------------------------
                            LUT pass
   ---------------------------------------------------------------------- */
/**
    \fn tetraSSE
    \brief same as tetra, result as int32 lanes (Y, U, V, 0). LUT entries are 0..16320 and the
           weights 0..256, so the 16 bit multiply-add is exact.
*/
static inline __m128i tetraSSE(const int16_t *c0, int fy, int fu, int fv)
{
    const int16_t *c1, *c2;
    int w[4];
    tetraSelect(c0, fy, fu, fv, &c1, &c2, w);
    const int16_t *c3 = c0 + TETRA_DY + TETRA_DU + TETRA_DV;
    __m128i a = _mm_unpacklo_epi16(_mm_loadl_epi64((const __m128i *)c0), _mm_loadl_epi64((const __m128i *)c1));
    __m128i b = _mm_unpacklo_epi16(_mm_loadl_epi64((const __m128i *)c2), _mm_loadl_epi64((const __m128i *)c3));
    __m128i wa = _mm_set1_epi32((w[1] << 16) | w[0]);
    __m128i wb = _mm_set1_epi32((w[3] << 16) | w[2]);
    return _mm_add_epi32(_mm_madd_epi16(a, wa), _mm_madd_epi16(b, wb));
}

/**
    \fn tetraBlockSSE
    \brief same as tetraBlock
*/
static inline void tetraBlockSSE(const applyJob *a, const int16_t *base, const int *yy, int fu, int fv,
                                 int *res, int *su, int *sv)
{
    // written out: with a loop, GCC lays out the LUT pass ~10% slower (as measured with -O2)
    __m128i o0 = tetraSSE(base + a->idxY[yy[0]], a->frY[yy[0]], fu, fv);
    __m128i o1 = tetraSSE(base + a->idxY[yy[1]], a->frY[yy[1]], fu, fv);
    __m128i o2 = tetraSSE(base + a->idxY[yy[2]], a->frY[yy[2]], fu, fv);
    __m128i o3 = tetraSSE(base + a->idxY[yy[3]], a->frY[yy[3]], fu, fv);
    res[0] = (_mm_cvtsi128_si32(o0) + 128) >> 8;   // 1/64 code units
    res[1] = (_mm_cvtsi128_si32(o1) + 128) >> 8;
    res[2] = (_mm_cvtsi128_si32(o2) + 128) >> 8;
    res[3] = (_mm_cvtsi128_si32(o3) + 128) >> 8;
    __m128i acc = _mm_add_epi32(_mm_add_epi32(o0, o1), _mm_add_epi32(o2, o3));   // integer: exact in any order
    *su = _mm_cvtsi128_si32(_mm_srli_si128(acc, 4));
    *sv = _mm_cvtsi128_si32(_mm_srli_si128(acc, 8));
}

/**
    \fn applyRowsSSE
*/
void applyRowsSSE(const applyJob *a, int cy0, int cy1)
{
    applyRowsTemplate<tetraBlockSSE>(a, cy0, cy1);
}

/* ----------------------------------------------------------------------
                    local stage (shadows / highlights / clarity)
   ---------------------------------------------------------------------- */
static inline __m128 load4u8SSE(const uint8_t *p)
{
    int32_t v;
    memcpy(&v, p, 4);
    __m128i z = _mm_setzero_si128();
    __m128i b = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(v), z), z);
    return _mm_cvtepi32_ps(b);
}

static inline void store4u8SSE(uint8_t *p, __m128 f)
{
    // f is clamped to [0, 255.99]: truncation as (int), then saturating packs
    __m128i i = _mm_cvttps_epi32(f);
    i = _mm_packs_epi32(i, i);
    i = _mm_packus_epi16(i, i);
    int32_t v = _mm_cvtsi128_si32(i);
    memcpy(p, &v, 4);
}

/**
    \fn localLumaSSE
    \brief pixels x = 4k..4k+3 for k = 1..kEnd-1 (the low-res columns k-1..k+2 exist and are
           not clamped there): xi = k-1, k-1, k, k and xw = 0.625, 0.875, 0.125, 0.375.
           Same operations in the same order as localLumaPixel, so the same result.
*/
void localLumaSSE(const localRow &c, uint8_t *yr, const float *rowA, const float *rowB,
                  const float *dRow, float *gainRow, int kEnd)
{
    const __m128 xw = _mm_setr_ps(0.625f, 0.875f, 0.125f, 0.375f);
    const __m128 black = _mm_set1_ps(c.black), invRange = _mm_set1_ps(c.invRange), range = _mm_set1_ps(c.range);
    const __m128 zero = _mm_setzero_ps(), tab = _mm_set1_ps((float)CG_TONE_TAB), half = _mm_set1_ps(0.5f);
    const __m128 knee = _mm_set1_ps(0.9f), yLo = _mm_set1_ps(c.yLo), yHi = _mm_set1_ps(c.yHi);
    // locals: stores through yr may alias anything reached through c
    const float *gTab = c.gTab, *kTab = c.kTab;
    for(int k = 1; k < kEnd; k++)
    {
        int x = 4 * k;
        __m128 va = _mm_loadu_ps(rowA + k - 1), vb = _mm_loadu_ps(rowB + k - 1);
        __m128 a0 = _mm_shuffle_ps(va, va, _MM_SHUFFLE(1, 1, 0, 0)), a1 = _mm_shuffle_ps(va, va, _MM_SHUFFLE(2, 2, 1, 1));
        __m128 b0 = _mm_shuffle_ps(vb, vb, _MM_SHUFFLE(1, 1, 0, 0)), b1 = _mm_shuffle_ps(vb, vb, _MM_SHUFFLE(2, 2, 1, 1));
        __m128 A = _mm_add_ps(a0, _mm_mul_ps(_mm_sub_ps(a1, a0), xw));
        __m128 B = _mm_add_ps(b0, _mm_mul_ps(_mm_sub_ps(b1, b0), xw));
        __m128 yv = _mm_mul_ps(_mm_sub_ps(load4u8SSE(yr + x), black), invRange);
        __m128 base = _mm_add_ps(_mm_mul_ps(A, yv), B);
        __m128 bi = _mm_min_ps(_mm_max_ps(_mm_mul_ps(base, tab), zero), tab);
        int32_t ii[4];
        _mm_storeu_si128((__m128i *)ii, _mm_cvttps_epi32(_mm_add_ps(bi, half)));
        __m128 G = _mm_setr_ps(gTab[ii[0]], gTab[ii[1]], gTab[ii[2]], gTab[ii[3]]);
        __m128 K = _mm_setr_ps(kTab[ii[0]], kTab[ii[1]], kTab[ii[2]], kTab[ii[3]]);
        __m128 yo = _mm_mul_ps(G, _mm_add_ps(base, _mm_mul_ps(_mm_sub_ps(yv, base), K)));
        int over = _mm_movemask_ps(_mm_cmpgt_ps(yo, knee));
        if(over)
        {
            float t[4];
            _mm_storeu_ps(t, yo);
            for(int l = 0; l < 4; l++)
                if(over & (1 << l))
                    t[l] = 0.9f + 0.1f * tanhf((t[l] - 0.9f) * 10.f);
            yo = _mm_loadu_ps(t);
        }
        _mm_storeu_ps(gainRow + x, G);
        __m128 code = _mm_add_ps(_mm_add_ps(_mm_mul_ps(yo, range), black), _mm_loadu_ps(dRow + (x & 7)));
        store4u8SSE(yr + x, _mm_min_ps(_mm_max_ps(code, yLo), yHi));
    }
}

/**
    \fn localChromaSSE
    \brief chroma columns cx = 4m..4m+3 for m < mEnd (both luma columns of each exist).
           Same operations in the same order as localChromaPixel.
*/
void localChromaSSE(const localRow &c, uint8_t *u, uint8_t *v, const float *gainRow, int mEnd)
{
    const __m128 half = _mm_set1_ps(0.5f), gMax = _mm_set1_ps(1.6f), c128 = _mm_set1_ps(128.f);
    const __m128 lo = _mm_set1_ps(c.cLo), hi = _mm_set1_ps(c.cHi);
    for(int m = 0; m < mEnd; m++)
    {
        int cx = 4 * m;
        __m128 g0 = _mm_loadu_ps(gainRow + 2 * cx), g1 = _mm_loadu_ps(gainRow + 2 * cx + 4);
        __m128 even = _mm_shuffle_ps(g0, g1, _MM_SHUFFLE(2, 0, 2, 0));
        __m128 odd = _mm_shuffle_ps(g0, g1, _MM_SHUFFLE(3, 1, 3, 1));
        __m128 g = _mm_min_ps(_mm_mul_ps(half, _mm_add_ps(even, odd)), gMax);
        __m128 uu = _mm_add_ps(_mm_add_ps(c128, _mm_mul_ps(_mm_sub_ps(load4u8SSE(u + cx), c128), g)), half);
        __m128 vv = _mm_add_ps(_mm_add_ps(c128, _mm_mul_ps(_mm_sub_ps(load4u8SSE(v + cx), c128), g)), half);
        store4u8SSE(u + cx, _mm_min_ps(_mm_max_ps(uu, lo), hi));
        store4u8SSE(v + cx, _mm_min_ps(_mm_max_ps(vv, lo), hi));
    }
}

#endif // ADM_CPU_HAS_SIMD
// EOF
