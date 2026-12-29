/***************************************************************************
    \file  ADM_textTrack.h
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
#pragma once
#include <string>
#include <vector>
#include <stdint.h>
#include "ADM_coreSubtitles_export.h"
#include "ADM_default.h"
#include "ADM_language.h"

/**
    \enum ADM_textKind
    \brief Defines how the payload of the spans must be understood.
           The values are stored in index files, do not reorder.
*/
typedef enum
{
    ADM_TEXT_SRT = 0,     ///< Text with srt tags, lines are separated by LF
    ADM_TEXT_ASS = 1,     ///< "Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text", styles are in codecHeader
    ADM_TEXT_WEBVTT = 2,  ///< "identifier LF cue settings LF text", first two may be empty
    ADM_TEXT_TX3G = 3,    ///< Raw sample as found in mp4: 16 bit text length, text, optional style boxes. Binary!
    ADM_TEXT_CHAPTERS = 4 ///< Plain utf-8 title
} ADM_textKind;

/**
    \class ADM_textSpan
    \brief One piece of text shown during an interval. Spans of a track may overlap.
*/
class ADM_textSpan
{
  public:
    uint64_t start;      ///< in us
    uint64_t stop;       ///< in us, always > start once ADM_textTrack::finalize() has been called
    uint32_t order;      ///< position in the source, decides if several spans start at the same time
    std::string payload; ///< In native format of the track. May contain zeroes, always use size()
    ADM_textSpan() : start(0), stop(0), order(0)
    {
    }
};

/**
    \class ADM_textTrackInfo
    \brief Metadata of a track, as provided by the demuxer
*/
class ADM_CORESUBTITLES6_EXPORT ADM_textTrackInfo
{
  public:
    ADM_textKind kind;
    std::string language;
    std::string title;
    bool isDefault;
    bool isForced;
    bool isHearingImpaired;
    std::string codecHeader; ///< ass: script info and styles, tx3g: sample description. May be binary.
    ADM_textTrackInfo();
};

typedef std::vector<ADM_textSpan> ListOfTextSpans;

/**
    \class ADM_textTrack
*/
class ADM_CORESUBTITLES6_EXPORT ADM_textTrack
{
  public:
    ADM_textTrackInfo info;
    ListOfTextSpans spans; ///< sorted by start, then by order

    /// Add a span at the end, use ADM_NO_PTS as stop if it is not known
    void add(uint64_t start, uint64_t stop, const std::string &payload);
    /// Sort the spans, set missing stop times. Must be called once all spans have been added.
    /// duration is the duration of the file or zero if unknown
    void finalize(uint64_t duration);
    void sort(void);
    /// Move all spans, times are never negative
    void shift(int64_t us);
};

/// Add a chapter, the one it is part of is split. Return false if there is one already at that time.
/// Without stop, it lasts until the next one. With stop, a chapter which goes on after that is not split.
ADM_CORESUBTITLES6_EXPORT bool ADM_addChapter(ADM_textTrack &track, uint64_t start, uint64_t duration, uint32_t order,
                                              const std::string &title, uint64_t stop = ADM_NO_PTS);
/// Name of the kind, for display and log
ADM_CORESUBTITLES6_EXPORT const char *ADM_textKindToString(ADM_textKind kind);
/// Printable form of binary payloads
ADM_CORESUBTITLES6_EXPORT std::string ADM_textToHex(const std::string &in);
ADM_CORESUBTITLES6_EXPORT bool ADM_textFromHex(const std::string &in, std::string &out);
