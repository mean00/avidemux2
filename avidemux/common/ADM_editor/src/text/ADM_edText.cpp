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
#include <algorithm>

#include "ADM_cpp.h"
#include "ADM_default.h"
#include "ADM_edit.hxx"
#include "ADM_iso639.h"
#include "ADM_textConvert.h"
#include "ADM_textFile.h"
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
    \fn setText
*/
static void setText(ListOfTextTrackRefs &list, size_t index, const TextTrackRef track)
{
    if (list.size() <= index)
        list.resize(index + 1);
    list[index] = track;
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
    video->textOriginals.clear();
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
                    // Tracks created by the user are not related to any file
                    if (textTrackPool[k].added && !textTrackPool[k].isChapters())
                        continue;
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
        textTrackPool[target[i]].added = false;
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
        // Already sorted. The file may use the same number more than once, but we need something unique.
        for (size_t k = 0; k < copy->spans.size(); k++)
            copy->spans[k].order = (uint32_t)k;
        if (video->textOriginals.size() <= (size_t)target[i])
            video->textOriginals.resize(target[i] + 1);
        video->textOriginals[target[i]] = copy;
        ADM_info("Text track %d of file %d is now track %d: %s, language %s, title <%s>, %d spans\n", (int)i, (int)ref,
                 target[i], ADM_textKindToString(info.kind), info.language.c_str(), info.title.c_str(),
                 (int)copy->spans.size());
    }
    for (size_t i = 0; i < textTrackPool.size(); i++)
    {
        const int from = textTrackPool[i].duplicateOf;
        if (from < 0 || (size_t)from >= video->textOriginals.size())
            continue;
        setText(video->textOriginals, i, video->textOriginals[from]);
        textTrackPool[i].info.codecHeader = textTrackPool[from].info.codecHeader;
    }
    video->textTracks = video->textOriginals;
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
        const ListOfTextTrackRefs &tracks = _segments.getRefVideo(i)->textTracks;
        if (index < tracks.size() && tracks[index])
            ADM_projectText(*tracks[index], i, segments, entry.shiftMs * 1000LL, projected);
    }
    const TextTrackRef timeline = getTextOfFile(index, ADM_TEXT_TIMELINE);
    if (timeline) // there is nothing else then
        ADM_projectTimelineText(*timeline, entry.shiftMs * 1000LL, projected);
    ADM_sortProjectedText(projected);
    ADM_clipProjectedText(projected, entry.isChapters(), from, to, origin);
    for (size_t i = 0; i < projected.size(); i++)
    {
        const ADM_projectedSpan &p = projected[i];
        const ADM_textTrack *track =
            timeline ? timeline.get() : _segments.getRefVideo(p.reference)->textTracks[index].get();
        out.add(p.start, p.stop, track->spans[p.index].payload);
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
/**
    \fn textList
    \brief All tracks of a source file or of the edited video
*/
ListOfTextTrackRefs *ADM_Composer::textList(uint32_t ref, bool original)
{
    if (ref == ADM_TEXT_TIMELINE)
        return original ? &timelineOriginals : &timelineText;
    if (ref >= (uint32_t)_segments.getNbRefVideos())
        return NULL;
    _VIDEOS *video = _segments.getRefVideo(ref);
    return original ? &video->textOriginals : &video->textTracks;
}
/**
    \fn getTextOfFile
*/
TextTrackRef ADM_Composer::getTextOfFile(uint32_t index, uint32_t ref)
{
    const ListOfTextTrackRefs *tracks = textList(ref, false);
    return tracks && index < tracks->size() ? (*tracks)[index] : TextTrackRef();
}
/**
    \fn getOriginalTextOfFile
*/
TextTrackRef ADM_Composer::getOriginalTextOfFile(uint32_t index, uint32_t ref)
{
    const ListOfTextTrackRefs *tracks = textList(ref, true);
    return tracks && index < tracks->size() ? (*tracks)[index] : TextTrackRef();
}
/**
    \fn setTextOfFile
    \brief The track must be sorted, the member order of its spans must be unique
*/
bool ADM_Composer::setTextOfFile(uint32_t index, uint32_t ref, const TextTrackRef &track)
{
    ListOfTextTrackRefs *list = textList(ref, false);
    // A track has either times of source files or times of the edited video
    if (index >= textTrackPool.size() || !list ||
        textTrackPool[index].isTimeline() != (ref == ADM_TEXT_TIMELINE))
    {
        ADM_warning("No text track %d for file %d\n", (int)index, (int)ref);
        return false;
    }
    ListOfTextTrackRefs &tracks = *list;
    if (tracks.size() <= index)
        tracks.resize(index + 1);
    tracks[index] = track;
    return true;
}
/**
    \fn editableText
    \brief Get a track which can be modified. Copying it is only needed for the first change, unless
           the undo queue knows about it.
*/
ADM_textTrack *ADM_Composer::editableText(uint32_t index, uint32_t ref)
{
    ListOfTextTrackRefs *list = textList(ref, false);
    // A track has either times of source files or times of the edited video
    if (index >= textTrackPool.size() || !list ||
        textTrackPool[index].isTimeline() != (ref == ADM_TEXT_TIMELINE))
    {
        ADM_warning("No text track %d for file %d\n", (int)index, (int)ref);
        return NULL;
    }
    ListOfTextTrackRefs &tracks = *list;
    if (tracks.size() <= index)
        tracks.resize(index + 1);
    if (!tracks[index] || tracks[index].use_count() > 1)
    {
        std::shared_ptr<ADM_textTrack> copy(tracks[index] ? new ADM_textTrack(*tracks[index]) : new ADM_textTrack);
        copy->info = textTrackPool[index].info;
        tracks[index] = copy;
    }
    return const_cast<ADM_textTrack *>(tracks[index].get());
}
/**
    \fn languageOfFile
    \brief The language is often part of the name, such as movie.eng.srt
*/
static std::string languageOfFile(const std::string &name)
{
    const size_t end = name.find_last_of('.');
    const size_t start = end == std::string::npos || !end ? end : name.find_last_of('.', end - 1);
    if (start != std::string::npos)
    {
        const std::string code = name.substr(start + 1, end - start - 1);
        const int index = code.size() == 2 || code.size() == 3 ? ADM_getIndexForIso639(code.c_str()) : -1;
        if (index >= 0)
            return ADM_getLanguageList()[index].iso639_2;
    }
    return ADM_UNKNOWN_LANGUAGE;
}
/**
    \fn textAddExternal
*/
int ADM_Composer::textAddExternal(const std::string &name, const std::string &encoding, uint32_t ref)
{
    ListOfTextTrackRefs *tracks = textList(ref, false), *originals = textList(ref, true);
    std::string content, text;
    std::shared_ptr<ADM_textTrack> track(new ADM_textTrack);
    if (!tracks || !_segments.getNbRefVideos())
    {
        ADM_warning("There is no file %d\n", (int)ref);
        return -1;
    }
    if (!ADM_loadTextFile(name, content) || !ADM_textToUtf8(content, encoding, text) ||
        !ADM_parseTextFile(text, *track) || track->info.kind == ADM_TEXT_CHAPTERS)
    {
        ADM_warning("%s is not a subtitle file or uses another encoding\n", name.c_str());
        return -1;
    }
    if (ref != ADM_TEXT_TIMELINE)
        track->shift(textFileOffset(ref));
    track->finalize(0);
    track->info.language = languageOfFile(name);
    for (size_t i = 0; i < track->spans.size(); i++) // must be unique, sorted already
        track->spans[i].order = (uint32_t)i;

    ADM_edTextTrack entry;
    entry.info = entry.original = track->info;
    entry.added = true;
    entry.externalFile = name;
    entry.encoding = encoding;
    entry.externalRef = ref;
    textTrackPool.push_back(entry);
    tracks->resize(textTrackPool.size());
    originals->resize(textTrackPool.size());
    tracks->back() = originals->back() = track;
    ADM_info("%s added as text track %d: %s, language %s, %d spans\n", name.c_str(), (int)textTrackPool.size() - 1,
             ADM_textKindToString(track->info.kind), track->info.language.c_str(), (int)track->spans.size());
    return (int)textTrackPool.size() - 1;
}
/**
    \fn textAddChapterTrack
*/
int ADM_Composer::textAddChapterTrack(void)
{
    for (size_t i = 0; i < textTrackPool.size(); i++)
    {
        if (textTrackPool[i].isChapters())
            return (int)i;
    }
    ADM_edTextTrack entry;
    entry.info.kind = ADM_TEXT_CHAPTERS;
    entry.original = entry.info;
    entry.added = true;
    textTrackPool.push_back(entry);
    return (int)textTrackPool.size() - 1;
}
/**
    \fn textNewTrack
    \brief Muxers convert srt to what they need
*/
int ADM_Composer::textNewTrack(void)
{
    if (!_segments.getNbRefVideos())
        return -1;
    ADM_edTextTrack entry;
    entry.info.kind = ADM_TEXT_SRT;
    entry.original = entry.info;
    entry.added = true;
    textTrackPool.push_back(entry);
    return (int)textTrackPool.size() - 1;
}
/**
    \fn textDuplicateTrack
    \brief The copy has all changes made so far. Reverting it gives the text as loaded.
*/
int ADM_Composer::textDuplicateTrack(uint32_t index)
{
    if (index >= textTrackPool.size() || textTrackPool[index].isChapters())
    {
        ADM_warning("Cannot duplicate text track %d\n", (int)index);
        return -1;
    }
    ADM_edTextTrack entry = textTrackPool[index];
    entry.added = true;
    entry.active = true;
    if (entry.duplicateOf < 0)
        entry.duplicateOf = (int)index;
    const uint32_t copy = (uint32_t)textTrackPool.size();
    textTrackPool.push_back(entry);
    if (entry.isTimeline())
    {
        const TextTrackRef current = getTextOfFile(index, ADM_TEXT_TIMELINE);
        setText(timelineOriginals, copy, getOriginalTextOfFile(index, ADM_TEXT_TIMELINE));
        setText(timelineText, copy, current);
        for (size_t k = 0; k < undoQueue.size(); k++)
            setText(undoQueue[k].timelineText, copy, current);
        return (int)copy;
    }
    for (int i = 0; i < _segments.getNbRefVideos(); i++)
    {
        _VIDEOS *video = _segments.getRefVideo(i);
        const TextTrackRef current = getTextOfFile(index, i);
        setText(video->textOriginals, copy, getOriginalTextOfFile(index, i));
        setText(video->textTracks, copy, current);
        // Undo does not remove the track, it must not lose its text either
        for (size_t k = 0; k < undoQueue.size(); k++)
        {
            if ((size_t)i < undoQueue[k].text.size())
                setText(undoQueue[k].text[i], copy, current);
        }
    }
    return (int)copy;
}
/**
    \fn textAddChapter
    @param start time in the edited video
    @param stop time in the edited video, ADM_NO_PTS to go on until the next chapter. Updated if the chapter
           has to end earlier.
*/
bool ADM_Composer::textAddChapter(uint64_t start, uint64_t &stop, const std::string &title)
{
    int index = -1;
    for (size_t i = 0; i < textTrackPool.size(); i++)
    {
        if (textTrackPool[i].isChapters())
            index = (int)i;
    }
    uint32_t ref;
    uint64_t sourceStart, sourceStop;
    ListOfTextSegments segments;
    getTextSegments(segments);
    if (!ADM_unprojectRange(segments, start, stop, index >= 0 ? textTrackPool[index].shiftMs * 1000LL : 0, &ref,
                            &sourceStart, &sourceStop))
        return false;

    const TextTrackRef current = index >= 0 ? getTextOfFile(index, ref) : TextTrackRef();
    std::shared_ptr<ADM_textTrack> track(current ? new ADM_textTrack(*current) : new ADM_textTrack);
    track->info.kind = ADM_TEXT_CHAPTERS;
    // Never use a number again
    const TextTrackRef original = index >= 0 ? getOriginalTextOfFile(index, ref) : TextTrackRef();
    uint32_t order = original ? (uint32_t)original->spans.size() : 0;
    for (size_t i = 0; i < track->spans.size(); i++)
        order = std::max(order, track->spans[i].order + 1);
    const uint64_t duration = _segments.getRefVideo(ref)->_aviheader->getVideoDuration();
    if (!ADM_addChapter(*track, sourceStart, duration, order, title, sourceStop))
        return false;
    addToUndoQueue();
    return setTextOfFile(textAddChapterTrack(), ref, track);
}
/**
    \fn textFileOffset
    \brief The time zero of a subtitle file is the first picture. We often have to start a bit later because of
           reordered pictures. If it is more than that, the video really begins later than audio.
*/
uint64_t ADM_Composer::textFileOffset(uint32_t ref)
{
    const uint64_t first = _segments.getRefVideo(ref)->firstFramePts;
    return first <= 200 * 1000 ? first : 0;
}
/**
    \fn textImportChapters
    @param ref file the chapters belong to or ADM_TEXT_TIMELINE
*/
bool ADM_Composer::textImportChapters(ADM_textTrack chapters, uint32_t ref)
{
    const uint32_t nbFiles = (uint32_t)_segments.getNbRefVideos();
    const bool timeline = ref == ADM_TEXT_TIMELINE;
    if (chapters.spans.empty() || (!timeline && ref >= nbFiles))
        return false;
    chapters.info.kind = ADM_TEXT_CHAPTERS;
    int index = -1;
    for (size_t i = 0; i < textTrackPool.size(); i++)
    {
        if (textTrackPool[i].isChapters())
            index = (int)i;
    }
    const int64_t shiftUs = index >= 0 ? textTrackPool[index].shiftMs * 1000LL : 0;
    std::vector<std::shared_ptr<ADM_textTrack>> tracks(nbFiles);
    std::vector<uint32_t> order(nbFiles, 0);
    for (uint32_t i = 0; i < nbFiles; i++)
    {
        // Never use a number again
        const TextTrackRef original = index >= 0 ? getOriginalTextOfFile(index, i) : TextTrackRef();
        const TextTrackRef current = index >= 0 ? getTextOfFile(index, i) : TextTrackRef();
        order[i] = original ? (uint32_t)original->spans.size() : 0;
        for (size_t k = 0; current && k < current->spans.size(); k++)
            order[i] = std::max(order[i], current->spans[k].order + 1);
        tracks[i].reset(new ADM_textTrack);
        tracks[i]->info = index >= 0 ? textTrackPool[index].info : chapters.info;
    }
    ListOfTextSegments segments;
    getTextSegments(segments);
    int nb = 0;
    chapters.sort();
    for (size_t i = 0; i < chapters.spans.size(); i++)
    {
        const ADM_textSpan &span = chapters.spans[i];
        uint32_t file = ref;
        uint64_t start = span.start;
        if (timeline)
        {
            size_t s = 0;
            while (s < segments.size() && start >= segments[s].start + segments[s].duration)
                s++;
            if (s == segments.size()) // beyond the end
                break;
            file = segments[s].reference;
            if (!ADM_unprojectTime(segments, file, span.start, false, shiftUs, &start))
                continue;
        }
        else
        {
            const int64_t shifted = (int64_t)(start + textFileOffset(file)) - shiftUs;
            start = shifted > 0 ? shifted : 0;
        }
        const uint64_t duration = _segments.getRefVideo(file)->_aviheader->getVideoDuration();
        if (ADM_addChapter(*tracks[file], start, duration, order[file], span.payload))
        {
            order[file]++;
            nb++;
        }
    }
    ADM_info("%d of %d chapters imported\n", nb, (int)chapters.spans.size());
    if (!nb)
        return false;
    addToUndoQueue();
    index = textAddChapterTrack();
    for (uint32_t i = 0; i < nbFiles; i++)
    {
        if (timeline || i == ref)
            setTextOfFile(index, i, tracks[i]);
    }
    return true;
}
/**
    \fn insertSpan
    \brief Insert at the right position
*/
static void insertSpan(ADM_textTrack *track, const ADM_textSpan &span)
{
    ListOfTextSpans &spans = track->spans;
    size_t low = 0, high = spans.size();
    while (low < high)
    {
        const size_t mid = (low + high) / 2;
        const ADM_textSpan &s = spans[mid];
        if (s.start < span.start || (s.start == span.start && s.order < span.order))
            low = mid + 1;
        else
            high = mid;
    }
    spans.insert(spans.begin() + low, span);
}
/**
    \fn decodePayload
    \brief Tx3g is binary, scripts have it as hexadecimal numbers
*/
static bool decodePayload(ADM_textKind kind, const std::string &in, std::string &out)
{
    out = in;
    return kind != ADM_TEXT_TX3G || ADM_textFromHex(in, out);
}
/**
    \fn textSetSpan
*/
bool ADM_Composer::textSetSpan(uint32_t index, uint32_t ref, uint32_t span, uint64_t start, uint64_t stop,
                               const std::string &payload)
{
    ADM_textTrack *track = editableText(index, ref);
    ADM_textSpan changed;
    if (!track || start >= stop || !decodePayload(textTrackPool[index].info.kind, payload, changed.payload))
    {
        ADM_warning("Cannot change text %d of track %d\n", (int)span, (int)index);
        return false;
    }
    changed.start = start;
    changed.stop = stop;
    changed.order = span;
    ListOfTextSpans &spans = track->spans;
    for (size_t i = 0; i < spans.size(); i++)
    {
        if (spans[i].order != span)
            continue;
        if (spans[i].start == start)
        {
            spans[i] = changed;
            return true;
        }
        spans.erase(spans.begin() + i);
        insertSpan(track, changed);
        return true;
    }
    ADM_warning("No text %d in track %d of file %d\n", (int)span, (int)index, (int)ref);
    return false;
}
/**
    \fn textAddSpan
*/
bool ADM_Composer::textAddSpan(uint32_t index, uint32_t ref, uint64_t start, uint64_t stop, const std::string &payload)
{
    ADM_textTrack *track = editableText(index, ref);
    ADM_textSpan added;
    if (!track || start >= stop || !decodePayload(textTrackPool[index].info.kind, payload, added.payload))
    {
        ADM_warning("Cannot add text to track %d\n", (int)index);
        return false;
    }
    added.start = start;
    added.stop = stop;
    // Do not use again the number of a span which has been removed
    const TextTrackRef original = getOriginalTextOfFile(index, ref);
    added.order = original ? (uint32_t)original->spans.size() : 0;
    for (size_t i = 0; i < track->spans.size(); i++)
    {
        if (track->spans[i].order >= added.order)
            added.order = track->spans[i].order + 1;
    }
    insertSpan(track, added);
    return true;
}
/**
    \fn textRemoveSpan
*/
bool ADM_Composer::textRemoveSpan(uint32_t index, uint32_t ref, uint32_t span)
{
    ADM_textTrack *track = editableText(index, ref);
    if (!track)
        return false;
    for (size_t i = 0; i < track->spans.size(); i++)
    {
        if (track->spans[i].order == span)
        {
            track->spans.erase(track->spans.begin() + i);
            return true;
        }
    }
    ADM_warning("No text %d in track %d of file %d\n", (int)span, (int)index, (int)ref);
    return false;
}
// EOF
