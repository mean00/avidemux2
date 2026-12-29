/***************************************************************************
    \file  ADM_textFile.h
    \brief Subtitle and chapter files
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

/// Extension without dot of files used for that kind, tx3g is converted to srt
ADM_CORESUBTITLES6_EXPORT const char *ADM_textFileExtension(ADM_textKind kind);
/// Content of a file, UTF-8. Chapters are written OGM style.
ADM_CORESUBTITLES6_EXPORT bool ADM_formatTextFile(const ADM_textTrack &track, std::string &content);
ADM_CORESUBTITLES6_EXPORT bool ADM_saveTextFile(const std::string &name, const ADM_textTrack &track);

/// Load the complete file as it is, return false if there is none or if it is too large to be text
ADM_CORESUBTITLES6_EXPORT bool ADM_loadTextFile(const std::string &name, std::string &content);
ADM_CORESUBTITLES6_EXPORT bool ADM_isUtf8(const std::string &text);
/// OGM style chapters. The start is the only time known, ADM_textTrack::finalize() must be called afterwards.
ADM_CORESUBTITLES6_EXPORT bool ADM_parseChapters(const std::string &content, ADM_textTrack &track);
/// [hours:]minutes:seconds[.fraction], move text behind what has been read
ADM_CORESUBTITLES6_EXPORT bool ADM_parseTextTime(const char *&text, uint64_t *us);
