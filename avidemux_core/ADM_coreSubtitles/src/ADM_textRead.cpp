/***************************************************************************
    \file  ADM_textRead.cpp
    \brief Read subtitle files
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <stdlib.h>
#include <string.h>

#include "ADM_textFile.h"

#include "ADM_default.h"

typedef std::vector<std::string> ListOfLines;

// 0x80 to 0xff
static const uint16_t cp1250[128] = {
    0x20AC, 0, 0x201A, 0, 0x201E, 0x2026, 0x2020, 0x2021,
    0, 0x2030, 0x0160, 0x2039, 0x015A, 0x0164, 0x017D, 0x0179,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0, 0x2122, 0x0161, 0x203A, 0x015B, 0x0165, 0x017E, 0x017A,
    0x00A0, 0x02C7, 0x02D8, 0x0141, 0x00A4, 0x0104, 0x00A6, 0x00A7,
    0x00A8, 0x00A9, 0x015E, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x017B,
    0x00B0, 0x00B1, 0x02DB, 0x0142, 0x00B4, 0x00B5, 0x00B6, 0x00B7,
    0x00B8, 0x0105, 0x015F, 0x00BB, 0x013D, 0x02DD, 0x013E, 0x017C,
    0x0154, 0x00C1, 0x00C2, 0x0102, 0x00C4, 0x0139, 0x0106, 0x00C7,
    0x010C, 0x00C9, 0x0118, 0x00CB, 0x011A, 0x00CD, 0x00CE, 0x010E,
    0x0110, 0x0143, 0x0147, 0x00D3, 0x00D4, 0x0150, 0x00D6, 0x00D7,
    0x0158, 0x016E, 0x00DA, 0x0170, 0x00DC, 0x00DD, 0x0162, 0x00DF,
    0x0155, 0x00E1, 0x00E2, 0x0103, 0x00E4, 0x013A, 0x0107, 0x00E7,
    0x010D, 0x00E9, 0x0119, 0x00EB, 0x011B, 0x00ED, 0x00EE, 0x010F,
    0x0111, 0x0144, 0x0148, 0x00F3, 0x00F4, 0x0151, 0x00F6, 0x00F7,
    0x0159, 0x016F, 0x00FA, 0x0171, 0x00FC, 0x00FD, 0x0163, 0x02D9};
// 0x80 to 0x9f, the rest is the same as in unicode
static const uint16_t cp1252[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};
/**
    \fn appendUtf8
*/
static void appendUtf8(std::string &out, uint32_t c)
{
    if (c < 0x80)
    {
        out += (char)c;
        return;
    }
    if (c < 0x800)
    {
        out += (char)(0xc0 | (c >> 6));
    }
    else
    {
        if (c < 0x10000)
        {
            out += (char)(0xe0 | (c >> 12));
        }
        else
        {
            out += (char)(0xf0 | (c >> 18));
            out += (char)(0x80 | ((c >> 12) & 0x3f));
        }
        out += (char)(0x80 | ((c >> 6) & 0x3f));
    }
    out += (char)(0x80 | (c & 0x3f));
}
/**
    \fn utf16ToUtf8
*/
static void utf16ToUtf8(const uint8_t *in, size_t size, bool bigEndian, std::string &out)
{
    for (size_t i = 0; i + 1 < size; i += 2)
    {
        uint32_t c = bigEndian ? (in[i] << 8) | in[i + 1] : in[i] | (in[i + 1] << 8);
        if (c >= 0xd800 && c < 0xe000)
        {
            const uint32_t low =
                i + 3 >= size ? 0 : bigEndian ? (in[i + 2] << 8) | in[i + 3] : in[i + 2] | (in[i + 3] << 8);
            if (c < 0xdc00 && low >= 0xdc00 && low < 0xe000)
            {
                c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
                i += 2;
            }
            else
            {
                c = 0xfffd; // replacement character
            }
        }
        appendUtf8(out, c);
    }
}
/**
    \fn ADM_textToUtf8
*/
bool ADM_textToUtf8(const std::string &content, const std::string &encoding, std::string &out)
{
    const uint8_t *in = (const uint8_t *)content.data();
    const size_t size = content.size();
    out.clear();
    if (encoding.empty())
    {
        if (size >= 2 && ((in[0] == 0xff && in[1] == 0xfe) || (in[0] == 0xfe && in[1] == 0xff)))
        {
            utf16ToUtf8(in + 2, size - 2, in[0] == 0xfe, out);
            return true;
        }
        if (!ADM_isUtf8(content))
            return false;
        out = content.compare(0, 3, "\xef\xbb\xbf") ? content : content.substr(3);
        return true;
    }
    const bool is1250 = encoding == ADM_TEXT_ENCODING_CP1250;
    if (!is1250 && encoding != ADM_TEXT_ENCODING_CP1252)
    {
        ADM_warning("Unknown encoding %s\n", encoding.c_str());
        return false;
    }
    for (size_t i = 0; i < size; i++)
    {
        uint32_t c = in[i];
        if (is1250 && c >= 0x80)
            c = cp1250[c - 0x80];
        else if (!is1250 && c >= 0x80 && c < 0xa0)
            c = cp1252[c - 0x80];
        appendUtf8(out, c || !in[i] ? c : 0xfffd);
    }
    return true;
}
/**
    \fn splitLines
    \brief Lines end with LF, CR LF or CR
*/
static void splitLines(const std::string &content, ListOfLines &lines)
{
    size_t pos = 0;
    while (pos < content.size())
    {
        size_t eol = content.find_first_of("\r\n", pos);
        if (eol == std::string::npos)
            eol = content.size();
        lines.push_back(content.substr(pos, eol - pos));
        pos = eol + 1;
        if (eol + 1 < content.size() && content[eol] == '\r' && content[eol + 1] == '\n')
            pos++;
    }
}
/**
    \fn skipSpaces
*/
static void skipSpaces(const char *&p)
{
    while (*p == ' ' || *p == '\t')
        p++;
}
/**
    \fn parseTiming
    \brief start --> stop, rest is what follows
*/
static bool parseTiming(const std::string &line, uint64_t *start, uint64_t *stop, std::string &rest)
{
    const char *p = line.c_str();
    skipSpaces(p);
    if (*p < '0' || *p > '9' || !ADM_parseTextTime(p, start))
        return false;
    skipSpaces(p);
    if (strncmp(p, "-->", 3))
        return false;
    p += 3;
    skipSpaces(p);
    if (!ADM_parseTextTime(p, stop))
        return false;
    skipSpaces(p);
    rest = p;
    return true;
}
/**
    \fn joinLines
    \brief Get the text of lines from..to-1. See withoutBlankLines in ADM_textFile.cpp for the lines with a space.
*/
static std::string joinLines(const ListOfLines &lines, size_t from, size_t to)
{
    std::string text;
    while (to > from && lines[to - 1].empty())
        to--;
    for (size_t i = from; i < to; i++)
    {
        if (i > from)
            text += '\n';
        if (lines[i] != " ")
            text += lines[i];
    }
    return text;
}
/**
    \fn isNumber
*/
static bool isNumber(const std::string &line)
{
    const char *p = line.c_str();
    skipSpaces(p);
    if (*p < '0' || *p > '9')
        return false;
    while (*p >= '0' && *p <= '9')
        p++;
    skipSpaces(p);
    return !*p;
}
/**
    \fn parseSrt
    \brief Blank lines are only seen as the end if there is another entry or nothing at all behind them
*/
static void parseSrt(const ListOfLines &lines, ADM_textTrack &track)
{
    track.info.kind = ADM_TEXT_SRT;
    uint64_t start = 0, stop = 0;
    size_t first = 0; // first line of the text, zero if there was no entry yet
    for (size_t i = 0; i <= lines.size(); i++)
    {
        uint64_t nextStart = 0, nextStop = 0;
        std::string rest;
        if (i < lines.size() && !parseTiming(lines[i], &nextStart, &nextStop, rest))
            continue;
        if (first)
        {
            size_t last = i;
            // The number belongs to the next entry
            if (i < lines.size() && last > first && isNumber(lines[last - 1]) &&
                (last - 1 == first || lines[last - 2].empty()))
                last--;
            const std::string text = joinLines(lines, first, last);
            if (!text.empty())
                track.add(start, stop, text);
        }
        start = nextStart;
        stop = nextStop;
        first = i + 1;
    }
}
/**
    \fn parseWebVtt
*/
static void parseWebVtt(const ListOfLines &lines, ADM_textTrack &track)
{
    track.info.kind = ADM_TEXT_WEBVTT;
    size_t i = 1;
    while (i < lines.size() && !lines[i].empty()) // the rest of the file header
        i++;
    while (i < lines.size())
    {
        if (lines[i].empty())
        {
            i++;
            continue;
        }
        size_t end = i;
        while (end < lines.size() && !lines[end].empty())
            end++;
        uint64_t start, stop;
        std::string settings, id;
        size_t text = 0;
        if (parseTiming(lines[i], &start, &stop, settings))
        {
            text = i + 1;
        }
        else if (i + 1 < end && parseTiming(lines[i + 1], &start, &stop, settings))
        {
            id = lines[i];
            text = i + 2;
        }
        if (text)
        {
            const std::string payload = joinLines(lines, text, end);
            if (!payload.empty())
                track.add(start, stop, id + "\n" + settings + "\n" + payload);
        }
        else if ((!lines[i].compare(0, 5, "STYLE") || !lines[i].compare(0, 6, "REGION")) && track.spans.empty())
        {
            std::string &header = track.info.codecHeader;
            header += header.empty() ? "WEBVTT\n" : "";
            for (size_t k = i; k < end; k++)
                header += "\n" + lines[k];
            header += "\n";
        }
        i = end;
    }
}
/**
    \fn trim
*/
static std::string trim(const std::string &text)
{
    const size_t first = text.find_first_not_of(" \t");
    if (first == std::string::npos)
        return std::string();
    return text.substr(first, text.find_last_not_of(" \t") + 1 - first);
}
/**
    \fn splitFields
    \brief The last one gets the rest, whatever is in there
*/
static std::vector<std::string> splitFields(const std::string &text, size_t max)
{
    std::vector<std::string> fields;
    size_t pos = 0;
    while (fields.size() + 1 < max)
    {
        const size_t comma = text.find(',', pos);
        if (comma == std::string::npos)
            break;
        fields.push_back(trim(text.substr(pos, comma - pos)));
        pos = comma + 1;
    }
    fields.push_back(text.substr(pos));
    return fields;
}
/**
    \fn parseAss
*/
static void parseAss(const ListOfLines &lines, ADM_textTrack &track)
{
    // Payload as in matroska, without the read order
    static const char *names[] = {"Layer", "Style", "Name", "MarginL", "MarginR", "MarginV", "Effect", "Text"};
    static const int nbNames = 8;
    enum
    {
        sectionHeader,
        sectionEvents,
        sectionIgnored
    } section = sectionHeader;
    std::string &header = track.info.codecHeader;
    std::vector<std::string> format = splitFields("Layer,Start,End,Style,Name,MarginL,MarginR,MarginV,Effect,Text", 10);
    bool ssa = false;

    track.info.kind = ADM_TEXT_ASS;
    for (size_t i = 0; i < lines.size(); i++)
    {
        const std::string &line = lines[i];
        if (!line.empty() && line[0] == '[')
        {
            if (!line.compare(0, 8, "[Events]"))
                section = sectionEvents;
            else if (!line.compare(0, 7, "[Script") || !line.compare(0, 3, "[V4"))
                section = sectionHeader;
            else
            {
                section = sectionIgnored; // e.g. fonts, we cannot attach them
                ADM_info("Skipping section %s\n", line.c_str());
            }
            ssa |= !line.compare(0, 11, "[V4 Styles]");
        }
        if (section == sectionHeader)
            header += line + "\r\n";
        if (section != sectionEvents)
            continue;
        if (!line.compare(0, 7, "Format:"))
        {
            const std::vector<std::string> fields = splitFields(line.substr(7), 100);
            if (fields.size() >= 3)
            {
                format = fields;
                format.back() = trim(format.back());
            }
            continue;
        }
        if (line.compare(0, 9, "Dialogue:"))
            continue;
        const std::vector<std::string> fields = splitFields(line.substr(9), format.size());
        if (fields.size() != format.size())
        {
            ADM_warning("Invalid line: %s\n", line.c_str());
            continue;
        }
        std::string payload;
        uint64_t start = 0, stop = 0;
        bool hasStart = false, hasStop = false;
        for (int n = 0; n < nbNames; n++)
        {
            std::string value = n == 0 || (n >= 3 && n <= 5) ? "0" : n == 1 ? "Default" : "";
            for (size_t k = 0; k < format.size(); k++)
            {
                const char *p = fields[k].c_str();
                if (format[k] == names[n] || (n == 2 && format[k] == "Actor"))
                    value = fields[k];
                else if (!n && format[k] == "Start")
                    hasStart = ADM_parseTextTime(p, &start);
                else if (!n && format[k] == "End")
                    hasStop = ADM_parseTextTime(p, &stop);
            }
            if (n)
                payload += ",";
            payload += value;
        }
        if (!hasStart || !hasStop)
        {
            ADM_warning("Invalid times: %s\n", line.c_str());
            continue;
        }
        track.add(start, stop, payload);
    }
    while (header.size() >= 4 && !header.compare(header.size() - 4, 4, "\r\n\r\n"))
        header.erase(header.size() - 2);
    header += std::string("\r\n[Events]\r\nFormat: ") + (ssa ? "Marked" : "Layer") +
              ", Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n";
}
/**
    \fn ADM_parseTextFile
*/
bool ADM_parseTextFile(const std::string &content, ADM_textTrack &track)
{
    track = ADM_textTrack();
    ListOfLines lines;
    splitLines(content, lines);
    if (lines.empty())
        return false;
    if (!lines[0].compare(0, 6, "WEBVTT"))
    {
        parseWebVtt(lines, track);
        return !track.spans.empty();
    }
    for (size_t i = 0; i < lines.size(); i++)
    {
        const std::string &line = lines[i];
        if (!line.compare(0, 13, "[Script Info]") || !line.compare(0, 8, "[Events]"))
        {
            parseAss(lines, track);
            return !track.spans.empty();
        }
        if (!line.compare(0, 7, "CHAPTER") && line.find('=') != std::string::npos)
            return ADM_parseChapters(content, track);
        if (line.find("-->") != std::string::npos)
            break;
    }
    parseSrt(lines, track);
    return !track.spans.empty();
}
// EOF
