/***************************************************************************
    \file  ADM_textTrack.cpp
    \brief Text track: subtitles or chapters, held completely in memory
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
#include "ADM_textTrack.h"

/// Used if a subtitle does not say how long it must be displayed
#define ADM_TEXT_MAX_GUESSED_DURATION (5 * 1000 * 1000ULL)

ADM_textTrackInfo::ADM_textTrackInfo()
    : kind(ADM_TEXT_SRT), language(ADM_UNKNOWN_LANGUAGE), isDefault(false), isForced(false), isHearingImpaired(false)
{
}

static bool compareSpans(const ADM_textSpan &a, const ADM_textSpan &b)
{
    if (a.start != b.start)
        return a.start < b.start;
    return a.order < b.order;
}
/**
    \fn add
*/
void ADM_textTrack::add(uint64_t start, uint64_t stop, const std::string &payload)
{
    ADM_textSpan span;
    span.start = start;
    span.stop = stop;
    span.order = (uint32_t)spans.size();
    span.payload = payload;
    spans.push_back(span);
}
/**
    \fn sort
*/
void ADM_textTrack::sort(void)
{
    std::stable_sort(spans.begin(), spans.end(), compareSpans);
}
/**
    \fn finalize
*/
void ADM_textTrack::finalize(uint64_t duration)
{
    sort();
    const bool chapters = (info.kind == ADM_TEXT_CHAPTERS);
    uint64_t next = ADM_NO_PTS; // start of the closest span which begins later than the current one
    for (size_t i = spans.size(); i > 0; i--)
    {
        ADM_textSpan &span = spans[i - 1];
        if (i < spans.size() && spans[i].start > span.start)
            next = spans[i].start;
        if (span.stop != ADM_NO_PTS && span.stop > span.start)
            continue;
        uint64_t stop = next;
        if (chapters)
        {
            if (stop == ADM_NO_PTS)
                stop = duration;
        }
        else if (stop == ADM_NO_PTS || stop - span.start > ADM_TEXT_MAX_GUESSED_DURATION)
        {
            stop = span.start + ADM_TEXT_MAX_GUESSED_DURATION;
        }
        if (stop <= span.start) // chapter at the very end or duration not known
            stop = span.start + 1000;
        span.stop = stop;
    }
}
/**
    \fn shift
*/
void ADM_textTrack::shift(int64_t us)
{
    if (!us)
        return;
    for (size_t i = 0; i < spans.size(); i++)
    {
        int64_t start = (int64_t)spans[i].start + us;
        int64_t stop = (int64_t)spans[i].stop + us;
        spans[i].start = (start < 0) ? 0 : start;
        if (spans[i].stop != ADM_NO_PTS)
            spans[i].stop = (stop < 0) ? 0 : stop;
    }
}
/**
    \fn ADM_textKindToString
*/
const char *ADM_textKindToString(ADM_textKind kind)
{
    switch (kind)
    {
    case ADM_TEXT_SRT:
        return "SRT";
    case ADM_TEXT_ASS:
        return "ASS";
    case ADM_TEXT_WEBVTT:
        return "WebVTT";
    case ADM_TEXT_TX3G:
        return "tx3g";
    case ADM_TEXT_CHAPTERS:
        return "Chapters";
    default:
        break;
    }
    return "???";
}
/**
    \fn ADM_textToHex
*/
std::string ADM_textToHex(const std::string &in)
{
    static const char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(in.size() * 2);
    for (size_t i = 0; i < in.size(); i++)
    {
        const uint8_t c = (uint8_t)in[i];
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}
/**
    \fn ADM_textFromHex
*/
bool ADM_textFromHex(const std::string &in, std::string &out)
{
    std::string result;
    if (in.size() & 1)
        return false;
    for (size_t i = 0; i < in.size(); i++)
    {
        const char c = in[i];
        int v;
        if (c >= '0' && c <= '9')
            v = c - '0';
        else if (c >= 'a' && c <= 'f')
            v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            v = c - 'A' + 10;
        else
            return false;
        if (i & 1)
            result[i / 2] = (char)((uint8_t)result[i / 2] | v);
        else
            result += (char)(v << 4);
    }
    out = result;
    return true;
}
/**
    \fn ADM_addChapter
    @param duration duration of the file
*/
bool ADM_addChapter(ADM_textTrack &track, uint64_t start, uint64_t duration, uint32_t order, const std::string &title,
                    uint64_t stop)
{
    const uint64_t wanted = stop;
    if (wanted != ADM_NO_PTS && wanted <= start)
        return false;
    stop = duration;
    ADM_textSpan *parent = NULL;
    for (size_t i = 0; i < track.spans.size(); i++)
    {
        ADM_textSpan &span = track.spans[i];
        if (span.start == start)
            return false;
        if (span.start > start)
        {
            if (span.start < stop || stop <= start)
                stop = span.start;
            break;
        }
        if (span.stop > start)
            parent = &span;
    }
    if (parent && (wanted == ADM_NO_PTS || parent->stop <= wanted))
    {
        stop = parent->stop;
        parent->stop = start;
    }
    if (wanted != ADM_NO_PTS)
        stop = wanted;
    if (stop <= start) // beyond the end
        stop = start + 1000 * 1000;
    ADM_textSpan chapter;
    chapter.start = start;
    chapter.stop = stop;
    chapter.order = order;
    chapter.payload = title;
    track.spans.push_back(chapter);
    track.sort();
    return true;
}
// EOF
