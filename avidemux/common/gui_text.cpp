/***************************************************************************
    \file  gui_text.cpp
    \brief Save and load subtitles and chapters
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

#include <algorithm>

#include "ADM_default.h"

#include "ADM_edit.hxx"
#include "ADM_misc.h"
#include "ADM_textConvert.h"
#include "ADM_textFile.h"
#include "ADM_vidMisc.h"
#include "DIA_coreToolkit.h"
#include "DIA_factory.h"
#include "DIA_fileSel.h"
#include "avi_vars.h"

#define MAX_NAME 2048

/**
    \class textMenu
    \brief List of choices for the dialog factory
*/
class textMenu
{
  public:
    std::vector<diaMenuEntryDynamic *> entries;
    ~textMenu()
    {
        for (size_t i = 0; i < entries.size(); i++)
            delete entries[i];
    }
    void add(const std::string &name)
    {
        entries.push_back(new diaMenuEntryDynamic((uint32_t)entries.size(), name.c_str(), NULL));
    }
};
/**
    \fn trackName
*/
static std::string trackName(uint32_t index)
{
    const ADM_edTextTrack *track = video_body->getTextTrack(index);
    if (track->isChapters())
        return QT_TRANSLATE_NOOP("adm", "Chapters");
    std::string name = std::to_string(index + 1) + ": " + ADM_textKindToString(track->info.kind) + ", " +
                       track->info.language;
    if (!track->info.title.empty())
        name += ", " + track->info.title;
    return name;
}
/**
    \fn addTimingChoices
    \brief The first ones are the source files, the last one is the edited video
*/
static void addTimingChoices(textMenu &menu)
{
    const uint32_t nb = video_body->getVideoCount();
    for (uint32_t i = 0; i < nb; i++)
    {
        std::string name = QT_TRANSLATE_NOOP("adm", "Source file, follows cuts");
        if (nb > 1)
            name += " (" + ADM_getFileName(video_body->getRefVideo(i)->_aviheader->getMyName()) + ")";
        menu.add(name);
    }
    menu.add(QT_TRANSLATE_NOOP("adm", "Edited video"));
}
/**
    \fn baseName
    \brief Without extension
*/
static std::string baseName(const std::string &file)
{
    const size_t slash = file.find_last_of("/\\");
    const size_t dot = file.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return file;
    return file.substr(0, dot);
}
/**
    \fn A_textSaveTrack
    \brief Save a track after editing. As with audio, only what is between the markers.
*/
void A_textSaveTrack(void)
{
    textMenu tracks;
    const uint32_t nb = video_body->getNbTextTracks();
    for (uint32_t i = 0; i < nb; i++)
        tracks.add(trackName(i));
    if (!nb)
    {
        GUI_Error_HIG(QT_TRANSLATE_NOOP("adm", "Text"), QT_TRANSLATE_NOOP("adm", "There are no subtitles or chapters"));
        return;
    }
    static const ADM_textKind kinds[] = {ADM_TEXT_SRT, ADM_TEXT_ASS, ADM_TEXT_WEBVTT};
    static const diaMenuEntry formats[] = {{0, QT_TRANSLATE_NOOP("adm", "Same as the track"), NULL},
                                           {1, "SRT", NULL},
                                           {2, "ASS", NULL},
                                           {3, "WebVTT", NULL}};
    uint32_t index = 0, format = 0;
    diaElemMenuDynamic trackMenu(&index, QT_TRANSLATE_NOOP("adm", "_Track:"), nb, &tracks.entries[0]);
    diaElemMenu formatMenu(&format, QT_TRANSLATE_NOOP("adm", "_Format of subtitles:"), 4, formats);
    diaElem *elems[] = {&trackMenu, &formatMenu};
    if (!diaFactoryRun(QT_TRANSLATE_NOOP("adm", "Save Text Track"), 2, elems))
        return;

    uint64_t a = video_body->getMarkerAPts(), b = video_body->getMarkerBPts();
    if (a > b)
        std::swap(a, b);
    ADM_textTrack track;
    video_body->getEditedText(index, a, b, a, track);
    if (track.spans.empty())
    {
        GUI_Error_HIG(QT_TRANSLATE_NOOP("adm", "Text"), QT_TRANSLATE_NOOP("adm", "There is nothing left to save"));
        return;
    }
    if (format && track.info.kind != ADM_TEXT_CHAPTERS && !ADM_convertTextTrack(track, kinds[format - 1]))
    {
        GUI_Error_HIG(QT_TRANSLATE_NOOP("adm", "Text"), QT_TRANSLATE_NOOP("adm", "Cannot convert this track"));
        return;
    }
    char name[MAX_NAME] = {0};
    const char *extension = ADM_textFileExtension(track.info.kind);
    if (!FileSel_SelectWrite(QT_TRANSLATE_NOOP("adm", "Select File to Save Text"), name, MAX_NAME, NULL, extension))
        return;
    if (!ADM_saveTextFile(name, track))
        GUI_Error_HIG(QT_TRANSLATE_NOOP("adm", "Text"), QT_TRANSLATE_NOOP("adm", "Cannot write the file"));
}
/**
    \fn A_textSaveSidecars
    \brief video.eng.srt next to video.avi
*/
bool A_textSaveSidecars(const std::string &video, const std::vector<ADM_textTrack> &tracks)
{
    const std::string base = baseName(video);
    std::vector<std::string> names;
    bool ok = true;
    for (size_t i = 0; i < tracks.size(); i++)
    {
        const ADM_textTrackInfo &info = tracks[i].info;
        const std::string start = base + "." + (info.kind == ADM_TEXT_CHAPTERS ? "chapters" : info.language);
        const std::string extension = std::string(".") + ADM_textFileExtension(info.kind);
        std::string name = start + extension;
        for (int n = 2; std::find(names.begin(), names.end(), name) != names.end(); n++)
            name = start + "." + std::to_string(n) + extension;
        names.push_back(name);
        if (ADM_fileExist(name.c_str()) &&
            !GUI_Question((name + "\n" + QT_TRANSLATE_NOOP("adm", "This file exists already. Overwrite it?")).c_str()))
            continue;
        ADM_info("Saving text to %s\n", name.c_str());
        ok &= ADM_saveTextFile(name, tracks[i]);
    }
    return ok;
}
/**
    \fn A_textImportChapters
*/
void A_textImportChapters(void)
{
    char name[MAX_NAME] = {0};
    if (!FileSel_SelectRead(QT_TRANSLATE_NOOP("adm", "Select Chapter File"), name, MAX_NAME, NULL, "txt"))
        return;
    std::string content;
    ADM_textTrack chapters;
    if (!ADM_loadTextFile(name, content))
    {
        GUI_Error_HIG(QT_TRANSLATE_NOOP("adm", "Chapters"), QT_TRANSLATE_NOOP("adm", "Cannot read the file"));
        return;
    }
    if (!ADM_isUtf8(content) || !ADM_parseChapters(content, chapters))
    {
        GUI_Error_HIG(QT_TRANSLATE_NOOP("adm", "Chapters"),
                      QT_TRANSLATE_NOOP("adm", "There are no chapters in that file, or it is not UTF-8 encoded"));
        return;
    }
    textMenu timing;
    addTimingChoices(timing);
    uint32_t choice = 0;
    diaElemMenuDynamic timingMenu(&choice, QT_TRANSLATE_NOOP("adm", "_Times belong to:"), (uint32_t)timing.entries.size(),
                                  &timing.entries[0]);
    diaElem *elems[] = {&timingMenu};
    if (!diaFactoryRun(QT_TRANSLATE_NOOP("adm", "Import Chapters"), 1, elems))
        return;
    if (!video_body->textImportChapters(chapters, choice < video_body->getVideoCount() ? choice : ADM_TEXT_TIMELINE))
        GUI_Error_HIG(QT_TRANSLATE_NOOP("adm", "Chapters"), QT_TRANSLATE_NOOP("adm", "The chapters are not part of the video"));
}
// EOF
