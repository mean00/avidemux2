/***************************************************************************
    \file  ADM_edText.cpp
    \brief Handle subtitles and chapters of the loaded files
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include "ADM_cpp.h"
#include "ADM_default.h"
#include "ADM_edit.hxx"
#include "ADM_iso639.h"
#include "ADM_textConvert.h"
#include "prefs.h"

/**
    \fn sameLanguage
    \brief Some languages have two codes, mp4 and mkv often use a different one
*/
static bool sameLanguage(const std::string &a, const std::string &b)
{
    if (a == b)
        return true;
    const int index = ADM_getIndexForIso639(a.c_str());
    return index >= 0 && index == ADM_getIndexForIso639(b.c_str());
}
/**
    \fn addTextTracks
    \brief Get the text tracks of a file just loaded. The first file defines which tracks we have,
           the ones of the other files are assigned to them.
*/
void ADM_Composer::addTextTracks(uint32_t ref)
{
    _VIDEOS *video = _segments.getRefVideo(ref);
    ADM_assert(video);
    vidHeader *demuxer = video->_aviheader;
    const uint32_t nb = demuxer->getNbTextTracks();
    std::vector<int> target(nb, -1); // index in the pool

    video->textTracks.clear();
    if (ref)
    {
        std::vector<bool> used(textTrackPool.size(), false);
        // A track of the same language is the best match. If we don't know it, use the order.
        for (int pass = 0; pass < 2; pass++)
        {
            for (uint32_t i = 0; i < nb; i++)
            {
                const ADM_textTrack *track = demuxer->getTextTrack(i);
                if (!track || target[i] >= 0)
                    continue;
                for (size_t k = 0; k < textTrackPool.size(); k++)
                {
                    const ADM_textTrackInfo &mine = track->info;
                    const ADM_textTrackInfo &theirs = textTrackPool[k].original;
                    if (used[k] || (mine.kind == ADM_TEXT_CHAPTERS) != (theirs.kind == ADM_TEXT_CHAPTERS))
                        continue;
                    if (mine.kind != ADM_TEXT_CHAPTERS)
                    {
                        const bool unknown =
                            mine.language == ADM_UNKNOWN_LANGUAGE || theirs.language == ADM_UNKNOWN_LANGUAGE;
                        if (mine.isForced != theirs.isForced)
                            continue;
                        if (!sameLanguage(mine.language, theirs.language) && !(pass && unknown))
                            continue;
                    }
                    target[i] = (int)k;
                    used[k] = true;
                    break;
                }
            }
        }
    }
    for (uint32_t i = 0; i < nb; i++)
    {
        const ADM_textTrack *track = demuxer->getTextTrack(i);
        if (!track)
            continue;
        if (target[i] < 0)
        {
            if (ref && track->info.kind != ADM_TEXT_CHAPTERS)
            {
                ADM_warning("Text track %d (%s) of file %d matches none of the first file, ignored.\n", (int)i,
                            track->info.language.c_str(), (int)ref);
                continue;
            }
            // First file or chapters while there were none before
            ADM_edTextTrack entry;
            entry.info = entry.original = track->info;
            if (!prefs->get(FEATURES_KEEP_TEXT_TRACKS, &entry.active))
                entry.active = true;
            target[i] = (int)textTrackPool.size();
            textTrackPool.push_back(entry);
        }
        ADM_textTrackInfo &info = textTrackPool[target[i]].info;
        std::shared_ptr<ADM_textTrack> copy(new ADM_textTrack(*track));
        if (copy->info.kind == ADM_TEXT_ASS && info.kind == ADM_TEXT_ASS)
        {
            ADM_mergeAssStyles(info.codecHeader, copy->info.codecHeader);
        }
        else if (copy->info.kind == ADM_TEXT_TX3G && info.kind == ADM_TEXT_TX3G &&
                 copy->info.codecHeader != info.codecHeader)
        {
            // Styles depend on the header, write them again
            ADM_convertTextTrack(*copy, ADM_TEXT_SRT);
        }
        if (!ADM_convertTextTrack(*copy, info.kind, &info.codecHeader))
            continue;
        if (video->textTracks.size() <= (size_t)target[i])
            video->textTracks.resize(target[i] + 1);
        video->textTracks[target[i]] = copy;
        ADM_info("Text track %d of file %d is now track %d: %s, language %s, title <%s>, %d spans\n", (int)i, (int)ref,
                 target[i], ADM_textKindToString(info.kind), info.language.c_str(), info.title.c_str(),
                 (int)copy->spans.size());
    }
}
/**
    \fn getNbTextTracks
*/
uint32_t ADM_Composer::getNbTextTracks(void)
{
    return (uint32_t)textTrackPool.size();
}
/**
    \fn getTextTrack
*/
const ADM_edTextTrack *ADM_Composer::getTextTrack(uint32_t index)
{
    return index < textTrackPool.size() ? &textTrackPool[index] : NULL;
}
/**
    \fn getTextSegments
    \brief Get the segments in the form needed to compute the times of text
*/
void ADM_Composer::getTextSegments(ListOfTextSegments &segments)
{
    segments.clear();
    const int nb = _segments.getNbSegments();
    for (int i = 0; i < nb; i++)
    {
        const _SEGMENT *seg = _segments.getSegment(i);
        ADM_textSegment s;
        s.reference = seg->_reference;
        s.refStart = seg->_refStartTimeUs;
        s.start = seg->_startTimeUs;
        s.duration = seg->_durationUs;
        segments.push_back(s);
    }
}
/**
    \fn getEditedText
*/
bool ADM_Composer::getEditedText(uint32_t index, uint64_t from, uint64_t to, uint64_t origin, ADM_textTrack &out)
{
    out.spans.clear();
    if (index >= textTrackPool.size())
        return false;
    const ADM_edTextTrack &entry = textTrackPool[index];
    out.info = entry.info;

    ListOfTextSegments segments;
    ListOfProjectedSpans projected;
    getTextSegments(segments);
    const int nbVideos = _segments.getNbRefVideos();
    for (int i = 0; i < nbVideos; i++)
    {
        const std::vector<TextTrackRef> &tracks = _segments.getRefVideo(i)->textTracks;
        if (index < tracks.size() && tracks[index])
            ADM_projectText(*tracks[index], i, segments, entry.shiftMs * 1000LL, projected);
    }
    ADM_sortProjectedText(projected);
    ADM_clipProjectedText(projected, entry.isChapters(), from, to, origin);
    for (size_t i = 0; i < projected.size(); i++)
    {
        const ADM_projectedSpan &p = projected[i];
        out.add(p.start, p.stop, _segments.getRefVideo(p.reference)->textTracks[index]->spans[p.index].payload);
    }
    return true;
}
/**
    \fn textClearTracks
    \brief Do not save any text
*/
bool ADM_Composer::textClearTracks(void)
{
    for (size_t i = 0; i < textTrackPool.size(); i++)
        textTrackPool[i].active = false;
    return true;
}
/**
    \fn textAddTrack
    \brief Save that track
*/
bool ADM_Composer::textAddTrack(uint32_t index)
{
    if (index >= textTrackPool.size())
    {
        ADM_warning("No text track %d\n", (int)index);
        return false;
    }
    textTrackPool[index].active = true;
    return true;
}
/**
    \fn textSetLanguage
*/
bool ADM_Composer::textSetLanguage(uint32_t index, const std::string &language)
{
    if (index >= textTrackPool.size())
        return false;
    if (language != ADM_UNKNOWN_LANGUAGE && ADM_getIndexForIso639(language.c_str()) < 0)
    {
        ADM_warning("Unknown language <%s>\n", language.c_str());
        return false;
    }
    textTrackPool[index].info.language = language;
    return true;
}
/**
    \fn textSetTitle
*/
bool ADM_Composer::textSetTitle(uint32_t index, const std::string &title)
{
    if (index >= textTrackPool.size())
        return false;
    textTrackPool[index].info.title = title;
    return true;
}
/**
    \fn textSetFlags
*/
bool ADM_Composer::textSetFlags(uint32_t index, bool isDefault, bool isForced, bool isHearingImpaired)
{
    if (index >= textTrackPool.size())
        return false;
    ADM_textTrackInfo &info = textTrackPool[index].info;
    info.isDefault = isDefault;
    info.isForced = isForced;
    info.isHearingImpaired = isHearingImpaired;
    return true;
}
/**
    \fn textSetShift
*/
bool ADM_Composer::textSetShift(uint32_t index, int32_t shiftMs)
{
    if (index >= textTrackPool.size())
        return false;
    textTrackPool[index].shiftMs = shiftMs;
    return true;
}
// EOF
