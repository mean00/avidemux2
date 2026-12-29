/***************************************************************************
    \file  ADM_mkvChapters.cpp
    \brief Read chapters
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include "ADM_default.h"
#include "ADM_mkv.h"

#define MKV_MAX_CHAPTERS 10000
#define MKV_MAX_CHAPTER_DEPTH 8

/**
    \fn findChapters
    \brief Go to the content of the chapters element
*/
bool mkvHeader::findChapters(ADM_ebml_file *parser, uint64_t *len)
{
    uint64_t id;
    if (_chapterPosition && _chapterPosition < parser->getFileSize())
    {
        parser->seek(_chapterPosition);
        return parser->readElemId(&id, len) && id == MKV_CHAPTERS;
    }
    if (_seekHeadFound || !_segmentPosition)
        return false;
    // No table of content, look at everything stored in the segment.
    parser->seek(_segmentPosition);
    while (!parser->finished())
    {
        if (!parser->readElemId(&id, len))
            continue;
        if (id == MKV_CHAPTERS)
            return true;
        if (*len > parser->getFileSize()) // size not known
            return false;
        parser->skip(*len);
    }
    return false;
}
/**
    \fn readChapters
    \brief Use the default edition and add its chapters as text track
*/
bool mkvHeader::readChapters(ADM_ebml_file *parser)
{
    uint64_t id, len;
    if (!findChapters(parser, &len))
    {
        ADM_info("No chapters\n");
        return false;
    }
    mkvTextTrack chapters;
    chapters.track.info.kind = ADM_TEXT_CHAPTERS;
    bool gotDefault = false;

    ADM_ebml_file father(parser, len);
    while (!father.finished() && !gotDefault)
    {
        if (!father.readElemId(&id, &len))
            continue;
        if (id != MKV_EDITION_ENTRY)
        {
            father.skip(len);
            continue;
        }
        ADM_textTrack edition;
        edition.info.kind = ADM_TEXT_CHAPTERS;
        bool hidden, isDefault;
        readEdition(&father, len, edition, &hidden, &isDefault);
        if (hidden || edition.spans.empty())
            continue;
        if (chapters.track.spans.empty() || isDefault) // use the first one if there is no default
            chapters.track.spans.swap(edition.spans);
        gotDefault = isDefault;
    }
    if (chapters.track.spans.empty())
        return false;
    ADM_info("Found %d chapters\n", (int)chapters.track.spans.size());
    _textTracks.push_back(chapters);
    return true;
}
/**
    \fn readEdition
*/
bool mkvHeader::readEdition(ADM_ebml_file *parser, uint64_t len, ADM_textTrack &chapters, bool *hidden, bool *isDefault)
{
    ADM_ebml_file father(parser, len);
    uint64_t id;
    *hidden = *isDefault = false;
    while (!father.finished())
    {
        if (!father.readElemId(&id, &len))
            continue;
        switch (id)
        {
        case MKV_EDITION_FLAG_HIDDEN:
            *hidden = !!father.readUnsignedInt(len);
            break;
        case MKV_EDITION_FLAG_DEFAULT:
            *isDefault = !!father.readUnsignedInt(len);
            break;
        case MKV_EDITION_FLAG_ORDERED:
            if (father.readUnsignedInt(len))
                ADM_warning("Ordered chapters are not supported, using them as normal ones.\n");
            break;
        case MKV_CHAPTER_ATOM:
            readChapterAtom(&father, len, 0, chapters);
            break;
        default:
            father.skip(len);
            break;
        }
    }
    return true;
}
/**
    \fn readChapterAtom
    \brief Add a chapter and the ones it contains, unless it is hidden or disabled
*/
void mkvHeader::readChapterAtom(ADM_ebml_file *parser, uint64_t len, int depth, ADM_textTrack &chapters)
{
    ADM_ebml_file father(parser, len);
    if (depth > MKV_MAX_CHAPTER_DEPTH || chapters.spans.size() >= MKV_MAX_CHAPTERS)
        return;
    const size_t mine = chapters.spans.size(); // The parent goes first
    chapters.add(0, ADM_NO_PTS, std::string());
    bool visible = true, gotTitle = false, gotStart = false;
    uint64_t id;
    while (!father.finished())
    {
        if (!father.readElemId(&id, &len))
            continue;
        switch (id)
        {
        case MKV_CHAPTER_TIME_START: // in ns, regardless of the time base
            chapters.spans[mine].start = father.readUnsignedInt(len) / 1000;
            gotStart = true;
            break;
        case MKV_CHAPTER_TIME_END:
            chapters.spans[mine].stop = father.readUnsignedInt(len) / 1000;
            break;
        case MKV_CHAPTER_FLAG_HIDDEN:
            if (father.readUnsignedInt(len))
                visible = false;
            break;
        case MKV_CHAPTER_FLAG_ENABLED:
            if (!father.readUnsignedInt(len))
                visible = false;
            break;
        case MKV_CHAPTER_ATOM:
            readChapterAtom(&father, len, depth + 1, chapters);
            break;
        case MKV_CHAPTER_DISPLAY: {
            // One per language, the first is the main one
            ADM_ebml_file display(&father, len);
            while (!display.finished())
            {
                if (!display.readElemId(&id, &len))
                    continue;
                if (id == MKV_CHAPTER_STRING && !gotTitle)
                    gotTitle = ADM_mkvReadString(&display, len, 4096, chapters.spans[mine].payload);
                else
                    display.skip(len);
            }
            break;
        }
        default:
            father.skip(len);
            break;
        }
    }
    if (!visible || !gotStart)
        chapters.spans.resize(mine); // including the children
}
// EOF
