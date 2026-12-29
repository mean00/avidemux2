/***************************************************************************
    \file  ADM_textProject.h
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
#pragma once
#include "ADM_textTrack.h"

/**
    \class ADM_textSegment
    \brief The part of an editor segment we need. Segments must be listed in timeline order without gap.
*/
class ADM_textSegment
{
  public:
    uint32_t reference; ///< source file
    uint64_t refStart;  ///< start time in the source file
    uint64_t start;     ///< start time in the edited video
    uint64_t duration;
};
typedef std::vector<ADM_textSegment> ListOfTextSegments;

/**
    \class ADM_projectedSpan
    \brief One appearance of a span in the edited video
*/
class ADM_projectedSpan
{
  public:
    uint64_t start; ///< in the edited video
    uint64_t stop;
    uint32_t reference;    ///< source file
    uint32_t index;        ///< index of the span in the track of that file
    uint32_t firstSegment; ///< segments covered by this appearance
    uint32_t lastSegment;
    bool shortened; ///< a part of the span has been cut out
};
typedef std::vector<ADM_projectedSpan> ListOfProjectedSpans;

/// Subtitles are removed if there is less than this left after cutting. Not used for chapters.
#define ADM_TEXT_MIN_REMAINING_US (100 * 1000ULL)

/**
    \fn ADM_projectText
    \brief Append all appearances of the spans of a track to out
    @param track     track of one source file
    @param reference which source file
    @param segments  the editing
    @param shiftUs   delay added to the spans
    @param tooShort  optional, set to true for all spans dropped only because too little was left of them
*/
ADM_CORESUBTITLES6_EXPORT void ADM_projectText(const ADM_textTrack &track, uint32_t reference,
                                               const ListOfTextSegments &segments, int64_t shiftUs,
                                               ListOfProjectedSpans &out, std::vector<bool> *tooShort = NULL);
/// Same for tracks which are already timed to the edited video
ADM_CORESUBTITLES6_EXPORT void ADM_projectTimelineText(const ADM_textTrack &track, int64_t shiftUs,
                                                       ListOfProjectedSpans &out);
/// Sort by start time, spans starting at the same time keep the order they have in their source
ADM_CORESUBTITLES6_EXPORT void ADM_sortProjectedText(ListOfProjectedSpans &spans);
/// Only keep what is between from and to and make the times relative to origin (origin <= from)
ADM_CORESUBTITLES6_EXPORT void ADM_clipProjectedText(ListOfProjectedSpans &spans, bool chapters, uint64_t from,
                                                     uint64_t to, uint64_t origin);
/**
    \fn ADM_unprojectTime
    \brief Convert a time in the edited video to the time in the source file, before shift.
    @param isStop at the boundary between two segments, a stop time belongs to the first and a start time to the second
    @return false if the source at that time is not reference
*/
ADM_CORESUBTITLES6_EXPORT bool ADM_unprojectTime(const ListOfTextSegments &segments, uint32_t reference, uint64_t time,
                                                 bool isStop, int64_t shiftUs, uint64_t *refTime);
/**
    \fn ADM_unprojectRange
    \brief Convert an interval in the edited video to the source file it starts in
    @param stop updated if the video does not continue in that file, may be ADM_NO_PTS
    @param refStop ADM_NO_PTS if stop is
    @return false if there is nothing at that time
*/
ADM_CORESUBTITLES6_EXPORT bool ADM_unprojectRange(const ListOfTextSegments &segments, uint64_t start, uint64_t &stop,
                                                  int64_t shiftUs, uint32_t *reference, uint64_t *refStart,
                                                  uint64_t *refStop);
