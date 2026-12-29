/***************************************************************************
    \file  ADM_textProject.cpp
    \brief Convert the times of text spans between source files and edited video
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <algorithm>
#include "ADM_default.h"
#include "ADM_textProject.h"

/**
    \fn shiftSpan
    \brief Apply the shift, return false if nothing is left
*/
static bool shiftSpan(const ADM_textSpan &span, int64_t shiftUs, uint64_t &start, uint64_t &stop)
{
    int64_t a = (int64_t)span.start + shiftUs;
    int64_t b = (int64_t)span.stop + shiftUs;
    if (b <= 0)
        return false;
    if (a < 0)
        a = 0;
    if (b <= a)
        return false;
    start = a;
    stop = b;
    return true;
}
/**
    \fn ADM_projectText
*/
void ADM_projectText(const ADM_textTrack &track, uint32_t reference, const ListOfTextSegments &segments,
                     int64_t shiftUs, ListOfProjectedSpans &out, std::vector<bool> *tooShort)
{
    const bool chapters = (track.info.kind == ADM_TEXT_CHAPTERS);
    if (tooShort)
        tooShort->assign(track.spans.size(), false);

    for (size_t i = 0; i < track.spans.size(); i++)
    {
        uint64_t start, stop;
        if (!shiftSpan(track.spans[i], shiftUs, start, stop))
            continue;
        const size_t first = out.size();
        uint64_t covered = 0; // the last piece ends here in the source
        for (size_t s = 0; s < segments.size(); s++)
        {
            const ADM_textSegment &seg = segments[s];
            if (seg.reference != reference)
                continue;
            const uint64_t a = std::max(start, seg.refStart);
            const uint64_t b = std::min(stop, seg.refStart + seg.duration);
            if (a >= b)
                continue;
            ADM_projectedSpan p;
            p.start = seg.start + (a - seg.refStart);
            p.stop = seg.start + (b - seg.refStart);
            p.reference = reference;
            p.index = (uint32_t)i;
            p.firstSegment = p.lastSegment = (uint32_t)s;
            p.shortened = (a != start);
            // If only a part in the middle was removed, what is left is still one piece.
            if (out.size() > first && out.back().stop == p.start && out.back().lastSegment + 1 == s)
            {
                out.back().stop = p.stop;
                out.back().lastSegment = p.lastSegment;
                if (a != covered)
                    out.back().shortened = true;
            }
            else
            {
                if (out.size() > first && covered != stop)
                    out.back().shortened = true;
                out.push_back(p);
            }
            covered = b;
        }
        if (out.size() > first && covered != stop)
            out.back().shortened = true;
        // Check what is left once the pieces are complete.
        size_t keep = first;
        for (size_t k = first; k < out.size(); k++)
        {
            const uint64_t left = out[k].stop - out[k].start;
            if (!chapters && out[k].shortened && left < ADM_TEXT_MIN_REMAINING_US)
                continue;
            if (keep != k)
                out[keep] = out[k];
            keep++;
        }
        if (tooShort && keep == first && out.size() > first)
            (*tooShort)[i] = true;
        out.resize(keep);
    }
}
/**
    \fn ADM_projectTimelineText
*/
void ADM_projectTimelineText(const ADM_textTrack &track, int64_t shiftUs, ListOfProjectedSpans &out)
{
    for (size_t i = 0; i < track.spans.size(); i++)
    {
        ADM_projectedSpan p;
        if (!shiftSpan(track.spans[i], shiftUs, p.start, p.stop))
            continue;
        p.reference = 0;
        p.index = (uint32_t)i;
        p.firstSegment = p.lastSegment = 0;
        p.shortened = false;
        out.push_back(p);
    }
}

static bool compareProjected(const ADM_projectedSpan &a, const ADM_projectedSpan &b)
{
    if (a.start != b.start)
        return a.start < b.start;
    if (a.reference != b.reference)
        return a.reference < b.reference;
    return a.index < b.index; // The spans of a track are sorted
}
/**
    \fn ADM_sortProjectedText
*/
void ADM_sortProjectedText(ListOfProjectedSpans &spans)
{
    std::stable_sort(spans.begin(), spans.end(), compareProjected);
}
/**
    \fn ADM_clipProjectedText
*/
void ADM_clipProjectedText(ListOfProjectedSpans &spans, bool chapters, uint64_t from, uint64_t to, uint64_t origin)
{
    size_t keep = 0;
    for (size_t i = 0; i < spans.size(); i++)
    {
        ADM_projectedSpan p = spans[i];
        if (p.stop <= from || p.start >= to)
            continue;
        if (p.start < from)
        {
            p.start = from;
            p.shortened = true;
        }
        if (p.stop > to)
        {
            p.stop = to;
            p.shortened = true;
        }
        if (!chapters && p.shortened && p.stop - p.start < ADM_TEXT_MIN_REMAINING_US)
            continue;
        p.start -= origin;
        p.stop -= origin;
        spans[keep++] = p;
    }
    spans.resize(keep);
    ADM_sortProjectedText(spans);
}
/**
    \fn ADM_unprojectTime
*/
bool ADM_unprojectTime(const ListOfTextSegments &segments, uint32_t reference, uint64_t time, bool isStop,
                       int64_t shiftUs, uint64_t *refTime)
{
    for (size_t s = 0; s < segments.size(); s++)
    {
        const ADM_textSegment &seg = segments[s];
        const uint64_t end = seg.start + seg.duration;
        const bool match = isStop ? (time > seg.start && time <= end) : (time >= seg.start && time < end);
        if (!match)
            continue;
        if (seg.reference != reference)
            return false;
        const int64_t t = (int64_t)(time - seg.start + seg.refStart) - shiftUs;
        if (t < 0)
            return false;
        *refTime = t;
        return true;
    }
    return false;
}
/**
    \fn isUsed
    \brief Return true if some of that part of the source file is anywhere in the edited video
*/
static bool isUsed(const ListOfTextSegments &segments, uint32_t reference, uint64_t start, uint64_t stop)
{
    for (size_t i = 0; i < segments.size(); i++)
    {
        const ADM_textSegment &seg = segments[i];
        if (seg.reference == reference && std::max(start, seg.refStart) < std::min(stop, seg.refStart + seg.duration))
            return true;
    }
    return false;
}
/**
    \fn ADM_unprojectRange
*/
bool ADM_unprojectRange(const ListOfTextSegments &segments, uint64_t start, uint64_t &stop, int64_t shiftUs,
                        uint32_t *reference, uint64_t *refStart, uint64_t *refStop)
{
    size_t s = 0;
    while (s < segments.size() && start >= segments[s].start + segments[s].duration)
        s++;
    if (s == segments.size() || stop <= start)
        return false;
    const uint32_t ref = segments[s].reference;
    *reference = ref;
    *refStop = ADM_NO_PTS;
    if (!ADM_unprojectTime(segments, ref, start, false, shiftUs, refStart))
        return false;
    if (stop == ADM_NO_PTS)
        return true;
    // It cannot go on where another file begins or where we jump back
    while (s + 1 < segments.size() && segments[s + 1].start < stop && segments[s + 1].reference == ref &&
           segments[s + 1].refStart >= segments[s].refStart + segments[s].duration &&
           !isUsed(segments, ref, segments[s].refStart + segments[s].duration, segments[s + 1].refStart))
        s++;
    stop = std::min(stop, segments[s].start + segments[s].duration);
    return ADM_unprojectTime(segments, ref, stop, true, shiftUs, refStop);
}
// EOF
