/***************************************************************************
    \file  ADM_textConvert.cpp
    \brief Create srt, ass, WebVTT and tx3g from styled text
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
#include <set>
#include <stdio.h>
#include "ADM_default.h"
#include "ADM_textConvert.h"

#define TX3G_MAX_TEXT 65535

/**
    \fn ADM_textWriter
*/
ADM_textWriter::ADM_textWriter(const ADM_textTrackInfo &info) : _kind(info.kind)
{
    _base = ADM_textParser(info).baseStyle();
}
/**
    \fn write
*/
std::string ADM_textWriter::write(const ADM_styledText &text) const
{
    switch (_kind)
    {
    case ADM_TEXT_SRT:
        return writeSrt(text);
    case ADM_TEXT_ASS:
        return writeAss(text);
    case ADM_TEXT_WEBVTT:
        return writeWebVtt(text);
    case ADM_TEXT_TX3G:
        return writeTx3g(text);
    default:
        break;
    }
    return text.plain();
}
/**
    \fn writeSrt
*/
std::string ADM_textWriter::writeSrt(const ADM_styledText &text) const
{
    std::string out;
    if (text.top)
        out = "{\\an8}";
    for (size_t i = 0; i < text.runs.size(); i++)
    {
        const ADM_textStyle &style = text.runs[i].style;
        if (style.hasColor)
        {
            char color[40];
            snprintf(color, sizeof(color), "<font color=\"#%06x\">", (unsigned int)(style.color & 0xFFFFFF));
            out += color;
        }
        if (style.bold)
            out += "<b>";
        if (style.italic)
            out += "<i>";
        if (style.underline)
            out += "<u>";
        out += text.runs[i].text;
        if (style.underline)
            out += "</u>";
        if (style.italic)
            out += "</i>";
        if (style.bold)
            out += "</b>";
        if (style.hasColor)
            out += "</font>";
    }
    return out;
}
/**
    \fn writeAss
*/
std::string ADM_textWriter::writeAss(const ADM_styledText &text) const
{
    std::string out("0,Default,,0,0,0,,");
    if (text.top != _base.top)
        out += text.top ? "{\\an8}" : "{\\an2}";
    ADM_textStyle current = _base.style;
    for (size_t i = 0; i < text.runs.size(); i++)
    {
        const ADM_textStyle &style = text.runs[i].style;
        std::string tags;
        if (style.bold != current.bold)
            tags += style.bold ? "\\b1" : "\\b0";
        if (style.italic != current.italic)
            tags += style.italic ? "\\i1" : "\\i0";
        if (style.underline != current.underline)
            tags += style.underline ? "\\u1" : "\\u0";
        if (style.hasColor != current.hasColor || (style.hasColor && style.color != current.color))
        {
            const uint32_t c = style.hasColor ? style.color : 0xFFFFFF;
            char color[32];
            snprintf(color, sizeof(color), "\\c&H%02X%02X%02X&", (unsigned int)(c & 0xFF),
                     (unsigned int)((c >> 8) & 0xFF), (unsigned int)((c >> 16) & 0xFF));
            tags += color;
        }
        current = style;
        if (!tags.empty())
            out += "{" + tags + "}";
        const std::string &s = text.runs[i].text;
        for (size_t k = 0; k < s.size(); k++)
        {
            switch (s[k])
            {
            case '\n':
                out += "\\N";
                break;
            case '{':
                out += "\\{";
                break;
            case '}':
                out += "\\}";
                break;
            case '\\': // there is no way to escape it, separate it from what follows
                out += "\\\xE2\x81\xA0";
                break;
            default:
                out += s[k];
                break;
            }
        }
    }
    return out;
}
/// Name of the closest color, WebVTT has only eight of them if there is no style sheet
static const char *closestVttColor(uint32_t rgb)
{
    static const struct
    {
        const char *name;
        uint32_t rgb;
    } colors[] = {{"white", 0xFFFFFF},  {"lime", 0x00FF00},    {"cyan", 0x00FFFF}, {"red", 0xFF0000},
                  {"yellow", 0xFFFF00}, {"magenta", 0xFF00FF}, {"blue", 0x0000FF}, {"black", 0x000000}};
    const char *best = NULL;
    int bestDistance = 0;
    for (size_t i = 0; i < sizeof(colors) / sizeof(colors[0]); i++)
    {
        int distance = 0;
        for (int shift = 0; shift < 24; shift += 8)
        {
            const int d = (int)((rgb >> shift) & 0xFF) - (int)((colors[i].rgb >> shift) & 0xFF);
            distance += d * d;
        }
        if (best && distance >= bestDistance)
            continue;
        best = colors[i].name;
        bestDistance = distance;
    }
    return best;
}
/**
    \fn writeWebVtt
*/
std::string ADM_textWriter::writeWebVtt(const ADM_styledText &text) const
{
    std::string out(text.top ? "\nline:0\n" : "\n\n");
    for (size_t i = 0; i < text.runs.size(); i++)
    {
        const ADM_textStyle &style = text.runs[i].style;
        if (style.hasColor)
            out += std::string("<c.") + closestVttColor(style.color) + ">";
        if (style.bold)
            out += "<b>";
        if (style.italic)
            out += "<i>";
        if (style.underline)
            out += "<u>";
        const std::string &s = text.runs[i].text;
        for (size_t k = 0; k < s.size(); k++)
        {
            if (s[k] == '&')
                out += "&amp;";
            else if (s[k] == '<')
                out += "&lt;";
            else if (s[k] == '>')
                out += "&gt;";
            else
                out += s[k];
        }
        if (style.underline)
            out += "</u>";
        if (style.italic)
            out += "</i>";
        if (style.bold)
            out += "</b>";
        if (style.hasColor)
            out += "</c>";
    }
    return out;
}

static void put16(std::string &out, uint32_t v)
{
    out += (char)((v >> 8) & 0xFF);
    out += (char)(v & 0xFF);
}
static void put32(std::string &out, uint32_t v)
{
    put16(out, v >> 16);
    put16(out, v & 0xFFFF);
}
/**
    \fn writeTx3g
*/
std::string ADM_textWriter::writeTx3g(const ADM_styledText &text) const
{
    std::string plain, records;
    uint32_t nbChars = 0, nbRecords = 0;
    for (size_t i = 0; i < text.runs.size(); i++)
    {
        const ADM_textStyle &style = text.runs[i].style;
        const std::string &s = text.runs[i].text;
        size_t len = s.size();
        if (len > TX3G_MAX_TEXT - plain.size())
        {
            len = TX3G_MAX_TEXT - plain.size();
            while (len && (s[len] & 0xC0) == 0x80) // do not split a character
                len--;
        }
        uint32_t chars = 0;
        for (size_t k = 0; k < len; k++)
            if ((s[k] & 0xC0) != 0x80)
                chars++;
        plain.append(s, 0, len);
        if (chars && !(style == _base.style))
        {
            put16(records, nbChars);
            put16(records, nbChars + chars);
            put16(records, 1); // font
            records += (char)((style.bold ? 1 : 0) + (style.italic ? 2 : 0) + (style.underline ? 4 : 0));
            records += (char)18; // size
            put32(records, ((style.hasColor ? style.color : 0xFFFFFF) << 8) + 0xFF);
            nbRecords++;
        }
        nbChars += chars;
        if (len < s.size())
        {
            ADM_warning("Text is too long for tx3g, truncated.\n");
            break;
        }
    }
    std::string out;
    put16(out, (uint32_t)plain.size());
    out += plain;
    if (nbRecords)
    {
        put32(out, (uint32_t)(10 + records.size()));
        out += "styl";
        put16(out, nbRecords);
        out += records;
    }
    return out;
}
/**
    \fn ADM_defaultTextHeader
*/
std::string ADM_defaultTextHeader(ADM_textKind kind)
{
    if (kind == ADM_TEXT_ASS)
        return "[Script Info]\r\n"
               "ScriptType: v4.00+\r\n"
               "PlayResX: 384\r\n"
               "PlayResY: 288\r\n"
               "ScaledBorderAndShadow: yes\r\n"
               "\r\n"
               "[V4+ Styles]\r\n"
               "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
               "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, "
               "Alignment, MarginL, MarginR, MarginV, Encoding\r\n"
               "Style: Default,Arial,16,&H00FFFFFF,&H00FFFFFF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,1,0,2,"
               "10,10,10,1\r\n"
               "\r\n"
               "[Events]\r\n"
               "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n";
    if (kind == ADM_TEXT_TX3G)
    {
        static const uint8_t header[] = {
            0,    0,    0,    0,                             // display flags
            1,    0xFF,                                      // centered, bottom
            0,    0,    0,    0,                             // background, transparent
            0,    0,    0,    0,   0,   0,   0,   0,         // box, the whole picture
            0,    0,    0,    0,                             // default style: characters
            0,    1,    0,    18,                            // font, face and size
            0xFF, 0xFF, 0xFF, 0xFF,                          // white
            0,    0,    0,    18,  'f', 't', 'a', 'b', 0, 1, // font table with one entry
            0,    1,    5,    'A', 'r', 'i', 'a', 'l'};
        return std::string((const char *)header, sizeof(header));
    }
    return std::string();
}
/**
    \fn ADM_convertTextTrack
*/
bool ADM_convertTextTrack(ADM_textTrack &track, ADM_textKind to, const std::string *header)
{
    if (track.info.kind == to)
        return true;
    if (track.info.kind == ADM_TEXT_CHAPTERS || to == ADM_TEXT_CHAPTERS)
        return false;

    const ADM_textParser parser(track.info);
    ADM_textTrackInfo info(track.info);
    info.kind = to;
    info.codecHeader = header ? *header : ADM_defaultTextHeader(to);
    const ADM_textWriter writer(info);

    int nbLossy = 0, nbDropped = 0;
    size_t keep = 0;
    for (size_t i = 0; i < track.spans.size(); i++)
    {
        ADM_styledText text;
        if (!parser.parse(track.spans[i].payload, text) || text.isBlank())
        {
            nbDropped++;
            continue;
        }
        if (text.lossy)
            nbLossy++;
        if (keep != i)
            track.spans[keep] = track.spans[i];
        track.spans[keep++].payload = writer.write(text);
    }
    track.spans.resize(keep);
    ADM_info("Converted %d spans from %s to %s, %d with formatting which could not be kept, %d without text dropped.\n",
             (int)keep, ADM_textKindToString(track.info.kind), ADM_textKindToString(to), nbLossy, nbDropped);
    track.info = info;
    return true;
}
/**
    \fn ADM_flattenTx3g
*/
void ADM_flattenTx3g(ADM_textTrack &track)
{
    if (track.info.kind != ADM_TEXT_TX3G)
        return;
    const ListOfTextSpans &in = track.spans;
    std::set<uint64_t> limits; // everywhere something changes
    for (size_t i = 0; i < in.size(); i++)
    {
        limits.insert(in[i].start);
        limits.insert(in[i].stop);
    }
    const ADM_textParser parser(track.info);
    const ADM_textWriter writer(track.info);
    ListOfTextSpans out;
    std::vector<size_t> active; // in the order of the track
    size_t next = 0;
    for (std::set<uint64_t>::const_iterator it = limits.begin(); it != limits.end(); ++it)
    {
        const uint64_t now = *it;
        std::set<uint64_t>::const_iterator after = it;
        ++after;
        if (after == limits.end())
            break;
        size_t keep = 0;
        for (size_t i = 0; i < active.size(); i++)
            if (in[active[i]].stop > now)
                active[keep++] = active[i];
        active.resize(keep);
        for (; next < in.size() && in[next].start <= now; next++)
            if (in[next].stop > now)
                active.push_back(next);
        if (active.empty())
            continue;

        ADM_textSpan span;
        span.start = now;
        span.stop = *after;
        span.order = (uint32_t)out.size();
        if (active.size() == 1)
        {
            span.payload = in[active[0]].payload;
        }
        else
        {
            ADM_styledText all;
            std::set<std::string> seen; // the same text is often there several times to get shadows and the like
            size_t total = 0;
            for (size_t i = 0; i < active.size() && total < TX3G_MAX_TEXT; i++)
            {
                ADM_styledText one;
                if (!parser.parse(in[active[i]].payload, one) || one.isBlank())
                    continue;
                const std::string plain = one.plain();
                if (!seen.insert(plain).second)
                    continue;
                if (!all.runs.empty())
                    all.append("\n", all.runs.back().style);
                total += plain.size() + 1;
                for (size_t r = 0; r < one.runs.size(); r++)
                    all.append(one.runs[r].text, one.runs[r].style);
            }
            if (all.runs.empty())
                continue;
            span.payload = writer.write(all);
        }
        out.push_back(span);
    }
    track.spans.swap(out);
}

/// The styles section of an ass header
class assStyleSection
{
  public:
    bool legacy;
    std::string format;             ///< without spaces, lower case
    std::vector<std::string> names; ///< names of the styles
    std::vector<std::string> lines; ///< the complete lines
    size_t insertAt;                ///< end of the last line
    bool found;
    assStyleSection(const std::string &header);
};
assStyleSection::assStyleSection(const std::string &header) : legacy(false), insertAt(0), found(false)
{
    bool inside = false;
    size_t pos = 0;
    while (pos < header.size())
    {
        size_t eol = header.find('\n', pos);
        const size_t next = (eol == std::string::npos) ? header.size() : eol + 1;
        std::string line = header.substr(pos, (eol == std::string::npos ? header.size() : eol) - pos);
        pos = next;
        while (!line.empty() && (line[line.size() - 1] == '\r' || line[line.size() - 1] == ' '))
            line.resize(line.size() - 1);
        std::string compact;
        for (size_t i = 0; i < line.size(); i++)
            if (line[i] != ' ' && line[i] != '\t')
                compact += (line[i] >= 'A' && line[i] <= 'Z') ? (char)(line[i] + 'a' - 'A') : line[i];
        if (!compact.empty() && compact[0] == '[')
        {
            legacy = inside ? legacy : compact == "[v4styles]";
            inside = compact == "[v4styles]" || compact == "[v4+styles]";
            continue;
        }
        if (!inside)
            continue;
        if (!compact.compare(0, 7, "format:"))
        {
            format = compact;
            insertAt = next;
            found = true;
        }
        else if (!compact.compare(0, 6, "style:"))
        {
            size_t from = line.find(':') + 1;
            size_t comma = line.find(',', from);
            if (comma == std::string::npos)
                continue;
            while (from < comma && (line[from] == ' ' || line[from] == '\t' || line[from] == '*'))
                from++;
            names.push_back(line.substr(from, comma - from));
            lines.push_back(line);
            insertAt = next;
        }
    }
}
/**
    \fn ADM_mergeAssStyles
*/
bool ADM_mergeAssStyles(std::string &header, const std::string &other)
{
    const assStyleSection mine(header), theirs(other);
    if (theirs.names.empty())
        return true;
    std::string add;
    for (size_t i = 0; i < theirs.names.size(); i++)
        if (std::find(mine.names.begin(), mine.names.end(), theirs.names[i]) == mine.names.end())
            add += theirs.lines[i] + "\r\n";
    if (add.empty())
        return true;
    if (!mine.found || !theirs.found || mine.legacy != theirs.legacy || mine.format != theirs.format)
    {
        ADM_warning("Styles are not compatible, the default style will be used instead of the missing ones.\n");
        return false;
    }
    if (mine.insertAt && header[mine.insertAt - 1] != '\n')
        add = "\r\n" + add;
    header.insert(mine.insertAt, add);
    return true;
}
/**
    \fn assTextOffset
    \brief Text is the last of 8 fields and may contain commas
*/
static size_t assTextOffset(const std::string &payload)
{
    size_t pos = 0;
    for (int i = 0; i < 7; i++)
    {
        pos = payload.find(',', pos);
        if (pos == std::string::npos)
            return pos;
        pos++;
    }
    return pos;
}
/**
    \fn firstAssStyle
*/
static std::string firstAssStyle(const std::string &header)
{
    size_t pos = 0;
    while (pos < header.size())
    {
        size_t eol = header.find('\n', pos);
        if (eol == std::string::npos)
            eol = header.size();
        if (!header.compare(pos, 6, "Style:"))
        {
            size_t start = header.find_first_not_of(" \t", pos + 6);
            size_t comma = header.find(',', pos);
            if (start < comma && comma < eol)
                return header.substr(start, comma - start);
        }
        pos = eol + 1;
    }
    return "Default";
}
/**
    \fn srtInfo
*/
static ADM_textTrackInfo srtInfo(void)
{
    ADM_textTrackInfo info;
    info.kind = ADM_TEXT_SRT;
    return info;
}
/**
    \fn ADM_textGetMarkup
*/
std::string ADM_textGetMarkup(const ADM_textTrackInfo &info, const std::string &payload)
{
    std::string out;
    switch (info.kind)
    {
    case ADM_TEXT_ASS: {
        const size_t pos = assTextOffset(payload);
        if (pos == std::string::npos)
            break;
        for (size_t i = pos; i < payload.size(); i++)
        {
            if (payload[i] == '\\' && i + 1 < payload.size() && payload[i + 1] == 'N')
            {
                out += '\n';
                i++;
            }
            else
            {
                out += payload[i];
            }
        }
        break;
    }
    case ADM_TEXT_WEBVTT: {
        size_t pos = payload.find('\n');
        if (pos != std::string::npos)
            pos = payload.find('\n', pos + 1);
        if (pos != std::string::npos)
            out = payload.substr(pos + 1);
        break;
    }
    case ADM_TEXT_TX3G: {
        ADM_styledText text;
        if (ADM_textParser(info).parse(payload, text))
            out = ADM_textWriter(srtInfo()).write(text);
        break;
    }
    default:
        out = payload;
        break;
    }
    // Some files use \r\n
    out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
    return out;
}
/**
    \fn ADM_textSetMarkup
*/
std::string ADM_textSetMarkup(const ADM_textTrackInfo &info, const std::string &payload, const std::string &markup)
{
    switch (info.kind)
    {
    case ADM_TEXT_ASS: {
        const size_t pos = assTextOffset(payload);
        std::string out =
            pos == std::string::npos ? "0," + firstAssStyle(info.codecHeader) + ",,0,0,0,," : payload.substr(0, pos);
        for (size_t i = 0; i < markup.size(); i++)
        {
            if (markup[i] == '\n')
                out += "\\N";
            else
                out += markup[i];
        }
        return out;
    }
    case ADM_TEXT_WEBVTT: {
        // An empty line would be the end of the cue
        std::string text = markup;
        size_t pos;
        while ((pos = text.find("\n\n")) != std::string::npos)
            text.erase(pos, 1);
        pos = payload.find('\n');
        if (pos != std::string::npos)
            pos = payload.find('\n', pos + 1);
        return (pos == std::string::npos ? std::string("\n\n") : payload.substr(0, pos + 1)) + text;
    }
    case ADM_TEXT_TX3G: {
        ADM_styledText text;
        ADM_textParser(srtInfo()).parse(markup, text);
        return ADM_textWriter(info).write(text);
    }
    case ADM_TEXT_CHAPTERS: {
        std::string title = markup;
        std::replace(title.begin(), title.end(), '\n', ' ');
        return title;
    }
    default:
        return markup;
    }
}
// EOF
