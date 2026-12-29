/***************************************************************************
    \file  ADM_edTextTrack.h
    \brief Text tracks (subtitles and chapters) known by the editor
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
#include <memory>
#include <string>
#include <vector>
#include "ADM_textProject.h"
#include "ADM_textTrack.h"

/// Editing a track creates a new one, so they can be shared
typedef std::shared_ptr<const ADM_textTrack> TextTrackRef;
typedef std::vector<TextTrackRef> ListOfTextTrackRefs;

/// Used instead of the number of a file: these are times in the edited video
#define ADM_TEXT_TIMELINE 0xffffffffU

/**
    \class ADM_edTextTrack
    \brief Entry of the text track pool. The text itself is stored per source file, see _VIDEOS::textTracks,
           using the index in the pool.
*/
class ADM_edTextTrack
{
  public:
    ADM_textTrackInfo info;     ///< used when saving, the user may change language, title and flags
    ADM_textTrackInfo original; ///< as provided by the demuxer
    bool active;                ///< keep it when saving
    int32_t shiftMs;            ///< delay set by the user
    bool added;                 ///< not found in any video file, a script must create it
    int duplicateOf;            ///< track it is a copy of, never a copy itself, -1 if this is not a copy
    std::string externalFile;   ///< subtitle file added by the user, empty if it is something else
    std::string encoding;       ///< of that file, empty if it is unicode
    uint32_t externalRef;       ///< source file its times belong to or ADM_TEXT_TIMELINE
    ADM_edTextTrack() : active(true), shiftMs(0), added(false), duplicateOf(-1), externalRef(0)
    {
    }
    /// The times are the ones of the edited video, cuts have no influence
    bool isTimeline(void) const
    {
        return !externalFile.empty() && externalRef == ADM_TEXT_TIMELINE;
    }
    bool isChapters(void) const
    {
        return info.kind == ADM_TEXT_CHAPTERS;
    }
};
typedef std::vector<ADM_edTextTrack> ListOfEdTextTracks;
