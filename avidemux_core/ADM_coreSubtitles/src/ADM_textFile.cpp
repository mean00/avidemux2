/***************************************************************************
    \file  ADM_textFile.cpp
    \brief Write subtitles and chapters to files, read chapters
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ADM_textFile.h"

#include "ADM_default.h"
#include "ADM_textConvert.h"

#define MAX_TEXT_FILE (64 * 1024 * 1024)

/**
    \fn ADM_textFileExtension
*/
const char *ADM_textFileExtension(ADM_textKind kind)
{
    switch (kind)
    {
    case ADM_TEXT_ASS:
        return "ass";
    case ADM_TEXT_WEBVTT:
        return "vtt";
    case ADM_TEXT_CHAPTERS:
        return "txt";
    default:
        return "srt";
    }
}
/**
    \fn printTime
    @param digits number of digits of the hours
    @param fraction resolution in us
*/
static std::string printTime(uint64_t us, int digits, char separator, uint32_t fraction)
{
    char buffer[64];
    const uint64_t units = us / fraction;
    const uint32_t perSecond = 1000000 / fraction;
    const uint64_t seconds = units / perSecond;
    snprintf(buffer, sizeof(buffer), "%0*u:%02u:%02u%c%0*u", digits, (unsigned)(seconds / 3600),
             (unsigned)(seconds / 60 % 60), (unsigned)(seconds % 60), separator, perSecond == 1000 ? 3 : 2,
             (unsigned)(units % perSecond));
    return buffer;
}
/**
    \fn fileTimes
    \brief Round to what the format is able to store, nothing must vanish
*/
static void fileTimes(const ADM_textSpan &span, uint32_t fraction, uint64_t *start, uint64_t *stop)
{
    *start = (span.start + fraction / 2) / fraction * fraction;
    *stop = (span.stop + fraction / 2) / fraction * fraction;
    if (*stop <= *start)
        *stop = *start + fraction;
}
/**
    \fn withoutBlankLines
    \brief A blank line would end the text, use one with a space instead. It is removed again when reading.
*/
static std::string withoutBlankLines(const std::string &text)
{
    std::string out;
    size_t pos = 0;
    while (pos < text.size())
    {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos)
            eol = text.size();
        size_t length = eol - pos;
        if (length && text[eol - 1] == '\r')
            length--;
        if (length)
            out.append(text, pos, length);
        else
            out += ' ';
        out += '\n';
        pos = eol + 1;
    }
    return out;
}
/**
    \fn replaceAll
*/
static void replaceAll(std::string &text, const char *from, const char *to)
{
    const size_t fromSize = strlen(from), toSize = strlen(to);
    for (size_t pos = text.find(from); pos != std::string::npos; pos = text.find(from, pos + toSize))
        text.replace(pos, fromSize, to);
}
/**
    \fn formatSrt
*/
static void formatSrt(const ADM_textTrack &track, std::string &out)
{
    unsigned number = 1;
    for (size_t i = 0; i < track.spans.size(); i++)
    {
        const ADM_textSpan &span = track.spans[i];
        uint64_t start, stop;
        fileTimes(span, 1000, &start, &stop);
        out += std::to_string(number++) + "\n" + printTime(start, 2, ',', 1000) + " --> " +
               printTime(stop, 2, ',', 1000) + "\n" + withoutBlankLines(span.payload) + "\n";
    }
}
/**
    \fn formatAss
*/
static void formatAss(const ADM_textTrack &track, std::string &out)
{
    std::string header = track.info.codecHeader.empty() ? ADM_defaultTextHeader(ADM_TEXT_ASS) : track.info.codecHeader;
    replaceAll(header, "\r\n", "\n");
    while (!header.empty() && !header.back()) // some muxers add a zero
        header.pop_back();
    const size_t events = header.find("[Events]");
    if (events != std::string::npos)
        header.erase(events);
    while (!header.empty() && header.back() == '\n')
        header.pop_back();
    const bool ssa = header.find("[V4 Styles]") != std::string::npos;
    out = header + "\n\n[Events]\nFormat: " + (ssa ? "Marked" : "Layer") +
          ", Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
    for (size_t i = 0; i < track.spans.size(); i++)
    {
        const ADM_textSpan &span = track.spans[i];
        const size_t comma = span.payload.find(',');
        if (comma == std::string::npos)
            continue;
        uint64_t start, stop;
        fileTimes(span, 10000, &start, &stop);
        std::string text = span.payload.substr(comma);
        replaceAll(text, "\r\n", "\\N");
        replaceAll(text, "\n", "\\N");
        out += "Dialogue: " + (ssa ? std::string("Marked=0") : span.payload.substr(0, comma)) + "," +
               printTime(start, 1, '.', 10000) + "," + printTime(stop, 1, '.', 10000) + text + "\n";
    }
}
/**
    \fn formatWebVtt
*/
static void formatWebVtt(const ADM_textTrack &track, std::string &out)
{
    std::string header = track.info.codecHeader;
    replaceAll(header, "\r\n", "\n");
    if (header.compare(0, 6, "WEBVTT"))
        header = header.empty() ? "WEBVTT" : "WEBVTT\n\n" + header;
    while (!header.empty() && (header.back() == '\n' || !header.back()))
        header.pop_back();
    out = header + "\n\n";
    for (size_t i = 0; i < track.spans.size(); i++)
    {
        const ADM_textSpan &span = track.spans[i];
        const size_t eol = span.payload.find('\n');
        const size_t eol2 = eol == std::string::npos ? eol : span.payload.find('\n', eol + 1);
        if (eol2 == std::string::npos)
            continue;
        uint64_t start, stop;
        fileTimes(span, 1000, &start, &stop);
        if (eol)
            out += span.payload.substr(0, eol + 1);
        out += printTime(start, 2, '.', 1000) + " --> " + printTime(stop, 2, '.', 1000);
        if (eol2 > eol + 1)
            out += " " + span.payload.substr(eol + 1, eol2 - eol - 1);
        std::string text = span.payload.substr(eol2 + 1);
        replaceAll(text, "-->", "--&gt;"); // not allowed
        out += "\n" + withoutBlankLines(text) + "\n";
    }
}
/**
    \fn formatChapters
*/
static void formatChapters(const ADM_textTrack &track, std::string &out)
{
    for (size_t i = 0; i < track.spans.size(); i++)
    {
        char name[32];
        snprintf(name, sizeof(name), "CHAPTER%02u", (unsigned)(i + 1));
        std::string title = track.spans[i].payload;
        for (size_t k = 0; k < title.size(); k++)
        {
            if (title[k] == '\n' || title[k] == '\r')
                title[k] = ' ';
        }
        uint64_t start, stop;
        fileTimes(track.spans[i], 1000, &start, &stop);
        out += std::string(name) + "=" + printTime(start, 2, '.', 1000) + "\n" + name + "NAME=" + title + "\n";
    }
}
/**
    \fn ADM_formatTextFile
*/
bool ADM_formatTextFile(const ADM_textTrack &track, std::string &content)
{
    content.clear();
    switch (track.info.kind)
    {
    case ADM_TEXT_SRT:
        formatSrt(track, content);
        return true;
    case ADM_TEXT_ASS:
        formatAss(track, content);
        return true;
    case ADM_TEXT_WEBVTT:
        formatWebVtt(track, content);
        return true;
    case ADM_TEXT_CHAPTERS:
        formatChapters(track, content);
        return true;
    case ADM_TEXT_TX3G: {
        ADM_textTrack srt = track;
        if (!ADM_convertTextTrack(srt, ADM_TEXT_SRT))
            return false;
        formatSrt(srt, content);
        return true;
    }
    default:
        return false;
    }
}
/**
    \fn ADM_saveTextFile
*/
bool ADM_saveTextFile(const std::string &name, const ADM_textTrack &track)
{
    std::string content;
    if (!ADM_formatTextFile(track, content))
        return false;
    FILE *f = ADM_fopen(name.c_str(), "wb");
    if (!f)
    {
        ADM_error("Cannot create %s\n", name.c_str());
        return false;
    }
    bool ok = content.empty() || fwrite(content.data(), content.size(), 1, f) == 1;
    if (fclose(f))
        ok = false;
    if (!ok)
        ADM_error("Cannot write %s\n", name.c_str());
    return ok;
}
/**
    \fn ADM_loadTextFile
*/
bool ADM_loadTextFile(const std::string &name, std::string &content)
{
    content.clear();
    FILE *f = ADM_fopen(name.c_str(), "rb");
    if (!f)
    {
        ADM_error("Cannot open %s\n", name.c_str());
        return false;
    }
    std::vector<char> buffer(64 * 1024);
    size_t got;
    while (content.size() <= MAX_TEXT_FILE && (got = fread(buffer.data(), 1, buffer.size(), f)) > 0)
        content.append(buffer.data(), got);
    const bool ok = !ferror(f) && content.size() <= MAX_TEXT_FILE;
    fclose(f);
    if (!ok)
        ADM_error("Cannot read %s, or it is too large\n", name.c_str());
    return ok;
}
/**
    \fn ADM_isUtf8
*/
bool ADM_isUtf8(const std::string &text)
{
    const uint8_t *p = (const uint8_t *)text.data();
    const uint8_t *end = p + text.size();
    while (p < end)
    {
        const uint8_t c = *p++;
        if (c < 0x80)
            continue;
        const int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
        if (c < 0xc2 || c > 0xf4 || end - p < more)
            return false;
        // Neither overlong ones, nor surrogates, nor above 0x10ffff
        if ((c == 0xe0 && p[0] < 0xa0) || (c == 0xed && p[0] > 0x9f) || (c == 0xf0 && p[0] < 0x90) ||
            (c == 0xf4 && p[0] > 0x8f))
            return false;
        for (int i = 0; i < more; i++)
        {
            if ((*p++ & 0xc0) != 0x80)
                return false;
        }
    }
    return true;
}
/**
    \fn readNumber
*/
static bool readNumber(const char *&text, int maxDigits, uint64_t *value)
{
    int digits = 0;
    *value = 0;
    while (*text >= '0' && *text <= '9' && digits < maxDigits)
    {
        *value = *value * 10 + (*text++ - '0');
        digits++;
    }
    return digits > 0 && !(*text >= '0' && *text <= '9');
}
/**
    \fn ADM_parseTextTime
*/
bool ADM_parseTextTime(const char *&text, uint64_t *us)
{
    const char *p = text;
    uint64_t fields[3];
    int nb = 0;
    while (true)
    {
        if (!readNumber(p, 6, &fields[nb++]))
            return false;
        if (nb == 3 || *p != ':')
            break;
        p++;
    }
    if (nb < 2)
        return false;
    const uint64_t hours = nb == 3 ? fields[0] : 0;
    uint64_t time = ((hours * 60 + fields[nb - 2]) * 60 + fields[nb - 1]) * 1000 * 1000;
    if (*p == '.' || *p == ',')
    {
        p++;
        uint64_t scale = 100 * 1000;
        while (*p >= '0' && *p <= '9')
        {
            time += scale * (*p++ - '0');
            scale /= 10;
        }
    }
    text = p;
    *us = time;
    return true;
}
/**
    \fn ADM_parseChapters
    \brief CHAPTER01=00:00:00.000 and CHAPTER01NAME=title, both have the same number
*/
bool ADM_parseChapters(const std::string &content, ADM_textTrack &track)
{
    track = ADM_textTrack();
    track.info.kind = ADM_TEXT_CHAPTERS;
    size_t pos = content.compare(0, 3, "\xef\xbb\xbf") ? 0 : 3;
    uint64_t current = 0; // number of the last chapter
    while (pos < content.size())
    {
        size_t eol = content.find_first_of("\r\n", pos);
        if (eol == std::string::npos)
            eol = content.size();
        const std::string line = content.substr(pos, eol - pos);
        pos = eol + 1;
        if (line.compare(0, 7, "CHAPTER"))
            continue;
        const char *p = line.c_str() + 7;
        uint64_t number;
        if (!readNumber(p, 9, &number))
            continue;
        if (*p == '=')
        {
            uint64_t start;
            p++;
            while (*p == ' ')
                p++;
            if (!ADM_parseTextTime(p, &start))
            {
                ADM_warning("Invalid chapter: %s\n", line.c_str());
                continue;
            }
            track.add(start, ADM_NO_PTS, std::string());
            current = number;
        }
        else if (!strncmp(p, "NAME=", 5) && !track.spans.empty() && number == current)
        {
            track.spans.back().payload = p + 5;
        }
    }
    return !track.spans.empty();
}
// EOF
