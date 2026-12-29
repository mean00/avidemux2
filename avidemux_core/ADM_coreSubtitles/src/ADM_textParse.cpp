/***************************************************************************
    \file  ADM_textParse.cpp
    \brief Convert srt, ass, WebVTT and tx3g to styled text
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
#include "ADM_default.h"
#include "ADM_textConvert.h"

#define WHITE 0xFFFFFF

/**
    \fn append
    \brief Add text, extend the last run if the formatting is the same
*/
void ADM_styledText::append(const std::string &text, const ADM_textStyle &style)
{
    if (text.empty())
        return;
    if (!runs.empty() && runs.back().style == style)
    {
        runs.back().text += text;
        return;
    }
    ADM_textRun run;
    run.text = text;
    run.style = style;
    runs.push_back(run);
}
/**
    \fn plain
*/
std::string ADM_styledText::plain(void) const
{
    std::string r;
    for (size_t i = 0; i < runs.size(); i++)
        r += runs[i].text;
    return r;
}
/**
    \fn isBlank
*/
bool ADM_styledText::isBlank(void) const
{
    for (size_t i = 0; i < runs.size(); i++)
        if (runs[i].text.find_first_not_of(" \t\r\n") != std::string::npos)
            return false;
    return true;
}

static std::string toLower(const std::string &in)
{
    std::string out(in);
    for (size_t i = 0; i < out.size(); i++)
        if (out[i] >= 'A' && out[i] <= 'Z')
            out[i] += 'a' - 'A';
    return out;
}
static std::string trim(const std::string &in)
{
    size_t a = in.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return std::string();
    size_t b = in.find_last_not_of(" \t\r\n");
    return in.substr(a, b - a + 1);
}
/// Remove the carriage returns, and the empty lines at the end
static std::string normalizeLines(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); i++)
        if (in[i] != '\r' && in[i] != 0)
            out += in[i];
    while (!out.empty() && out[out.size() - 1] == '\n')
        out.resize(out.size() - 1);
    return out;
}
static void setColor(ADM_textStyle &style, uint32_t rgb)
{
    style.color = rgb & 0xFFFFFF;
    style.hasColor = style.color != WHITE; // This is what is used without color
}

/// Split at commas, the last field gets everything left
static std::vector<std::string> splitFields(const std::string &line, size_t maxFields)
{
    std::vector<std::string> r;
    size_t pos = 0;
    while (r.size() + 1 < maxFields)
    {
        size_t comma = line.find(',', pos);
        if (comma == std::string::npos)
            break;
        r.push_back(line.substr(pos, comma - pos));
        pos = comma + 1;
    }
    r.push_back(line.substr(pos));
    return r;
}

/// Accepts &HAABBGGRR&, &HBBGGRR and decimal values
static bool parseAssColor(const std::string &in, uint32_t *rgb)
{
    std::string s = trim(in);
    size_t pos = 0;
    int base = 10;
    while (pos < s.size() && (s[pos] == '&' || s[pos] == 'H' || s[pos] == 'h'))
    {
        base = 16;
        pos++;
    }
    if (pos >= s.size())
        return false;
    const char *start = s.c_str() + pos;
    char *end = NULL;
    uint32_t bgr = (uint32_t)strtoll(start, &end, base);
    if (end == start)
        return false;
    *rgb = ((bgr & 0xFF) << 16) + (bgr & 0xFF00) + ((bgr >> 16) & 0xFF);
    return true;
}

/**
    \fn ADM_textParser
*/
ADM_textParser::ADM_textParser(const ADM_textTrackInfo &info) : _kind(info.kind)
{
    if (_kind == ADM_TEXT_ASS)
        parseAssHeader(info.codecHeader);
    if (_kind == ADM_TEXT_TX3G)
        parseTx3gHeader(info.codecHeader);
}
/**
    \fn baseStyle
*/
ADM_textParser::assStyle ADM_textParser::baseStyle(void) const
{
    assStyle base;
    if (_kind == ADM_TEXT_TX3G)
        base.style = _tx3gStyle;
    std::map<std::string, assStyle>::const_iterator it = _assStyles.find("Default");
    if (_kind == ADM_TEXT_ASS && it != _assStyles.end())
        base = it->second;
    return base;
}
/**
    \fn parse
*/
bool ADM_textParser::parse(const std::string &payload, ADM_styledText &out) const
{
    out = ADM_styledText();
    switch (_kind)
    {
    case ADM_TEXT_SRT:
        parseSrt(payload, out);
        return true;
    case ADM_TEXT_ASS:
        parseAss(payload, out);
        return true;
    case ADM_TEXT_WEBVTT:
        parseWebVtt(payload, out);
        return true;
    case ADM_TEXT_TX3G:
        return parseTx3g(payload, out);
    case ADM_TEXT_CHAPTERS:
        out.append(normalizeLines(payload), ADM_textStyle());
        return true;
    default:
        break;
    }
    return false;
}
/**
    \fn parseAssHeader
    \brief Look for the styles
*/
void ADM_textParser::parseAssHeader(const std::string &header)
{
    std::vector<std::string> names;
    bool inStyles = false, legacy = false;
    size_t pos = 0;
    while (pos < header.size())
    {
        size_t eol = header.find('\n', pos);
        if (eol == std::string::npos)
            eol = header.size();
        std::string line = trim(header.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty())
            continue;
        std::string low = toLower(line);
        if (line[0] == '[')
        {
            legacy = low.find("[v4 styles]") == 0;
            inStyles = legacy || low.find("[v4+ styles]") == 0;
            continue;
        }
        if (!inStyles)
            continue;
        if (!low.compare(0, 7, "format:"))
        {
            names = splitFields(low.substr(7), 100);
            for (size_t i = 0; i < names.size(); i++)
                names[i] = trim(names[i]);
        }
        else if (!low.compare(0, 6, "style:"))
        {
            std::vector<std::string> values = splitFields(line.substr(6), 100);
            assStyle st;
            std::string name;
            for (size_t i = 0; i < values.size() && i < names.size(); i++)
            {
                std::string v = trim(values[i]);
                int n = atoi(v.c_str());
                uint32_t rgb;
                if (names[i] == "name")
                    name = v;
                else if (names[i] == "bold")
                    st.style.bold = n != 0;
                else if (names[i] == "italic")
                    st.style.italic = n != 0;
                else if (names[i] == "underline")
                    st.style.underline = n != 0;
                else if (names[i] == "primarycolour" && parseAssColor(v, &rgb))
                    setColor(st.style, rgb);
                else if (names[i] == "alignment")
                    st.top = legacy ? (n >= 5 && n <= 7) : (n >= 7 && n <= 9);
            }
            if (!name.empty() && name[0] == '*')
                name.erase(0, 1);
            _assStyles[name] = st;
        }
    }
}
/**
    \fn assOverride
    \brief Process the content of an override block, i.e. what is between { and }
*/
bool ADM_textParser::assOverride(const std::string &tags, const assStyle &base, ADM_textStyle &style,
                                 ADM_styledText &out, bool &drawing) const
{
    size_t pos = tags.find('\\');
    if (pos == std::string::npos)
        return false; // comment
    while (pos != std::string::npos && pos < tags.size())
    {
        // Get one tag, including its parameters in parentheses. They may have tags inside.
        size_t end = pos + 1;
        int depth = 0;
        while (end < tags.size() && (depth || tags[end] != '\\'))
        {
            if (tags[end] == '(')
                depth++;
            if (tags[end] == ')' && depth)
                depth--;
            end++;
        }
        std::string tag = trim(tags.substr(pos + 1, end - pos - 1));
        pos = end;
        if (tag.empty())
            continue;
        size_t len = 0; // length of the name
        if (tag[0] >= '1' && tag[0] <= '4')
            len++;
        while (len < tag.size() && ((tag[len] >= 'a' && tag[len] <= 'z') || (tag[len] >= 'A' && tag[len] <= 'Z')))
            len++;
        std::string name = tag.substr(0, len);
        std::string value = trim(tag.substr(len));
        const bool hasValue = !value.empty();
        const int n = atoi(value.c_str());
        uint32_t rgb;
        // The name of the style directly follows, there is no other tag starting with r
        if (tag[0] == 'r')
        {
            std::map<std::string, assStyle>::const_iterator it = _assStyles.find(tag.substr(1));
            style = (it != _assStyles.end()) ? it->second.style : base.style;
        }
        else if (name == "b")
            style.bold = hasValue ? (n == 1 || n >= 600) : base.style.bold;
        else if (name == "i")
            style.italic = hasValue ? n != 0 : base.style.italic;
        else if (name == "u")
            style.underline = hasValue ? n != 0 : base.style.underline;
        else if (name == "c" || name == "1c")
        {
            // The hex marker is no letter of the name
            if (parseAssColor(value, &rgb))
                setColor(style, rgb);
            else
            {
                style.hasColor = base.style.hasColor;
                style.color = base.style.color;
            }
        }
        else if (name == "an")
        {
            out.top = n >= 7 && n <= 9;
            if (n != 2 && n != 8)
                out.lossy = true;
        }
        else if (name == "a")
        {
            out.top = n >= 5 && n <= 7;
            if (n != 2 && n != 6)
                out.lossy = true;
        }
        else if (name == "p")
        {
            drawing = n > 0;
            out.lossy = true;
        }
        else
            out.lossy = true;
    }
    return true;
}
/**
    \fn parseAss
*/
void ADM_textParser::parseAss(const std::string &payload, ADM_styledText &out) const
{
    std::vector<std::string> fields = splitFields(normalizeLines(payload), 8);
    if (fields.size() < 8)
        return;
    assStyle base;
    std::string name = trim(fields[1]);
    if (!name.empty() && name[0] == '*')
        name.erase(0, 1);
    std::map<std::string, assStyle>::const_iterator it = _assStyles.find(name);
    base = (it != _assStyles.end()) ? it->second : baseStyle();
    out.top = base.top;
    ADM_textStyle style = base.style;
    const std::string &text = fields[7];
    std::string pending;
    bool drawing = false;
    size_t pos = 0;
    while (pos < text.size())
    {
        const char c = text[pos];
        if (c == '{')
        {
            size_t end = text.find('}', pos);
            if (end != std::string::npos)
            {
                if (!drawing)
                    out.append(pending, style);
                pending.clear();
                assOverride(text.substr(pos + 1, end - pos - 1), base, style, out, drawing);
                pos = end + 1;
                continue;
            }
        }
        if (c == '\\' && pos + 1 < text.size())
        {
            const char n = text[pos + 1];
            const char *replacement = NULL;
            switch (n)
            {
            case 'N':
            case 'n':
                replacement = "\n";
                break;
            case 'h':
                replacement = "\xC2\xA0";
                break;
            case '{':
                replacement = "{";
                break;
            case '}':
                replacement = "}";
                break;
            case '\xE2': // word joiner, put there to get a real backslash
                if (!text.compare(pos + 1, 3, "\xE2\x81\xA0"))
                {
                    pending += '\\';
                    pos += 4;
                    continue;
                }
                break;
            default:
                break;
            }
            if (replacement)
            {
                pending += replacement;
                pos += 2;
                continue;
            }
        }
        pending += c;
        pos++;
    }
    if (!drawing)
        out.append(pending, style);
}

/// Find the value of an html attribute, quotes are optional
static bool getAttribute(const std::string &tag, const char *name, std::string &value)
{
    std::string low = toLower(tag);
    size_t pos = low.find(name);
    if (pos == std::string::npos)
        return false;
    pos = tag.find_first_not_of(" \t", pos + strlen(name));
    if (pos == std::string::npos || tag[pos] != '=')
        return false;
    pos = tag.find_first_not_of(" \t", pos + 1);
    if (pos == std::string::npos)
        return false;
    size_t end;
    if (tag[pos] == '"' || tag[pos] == '\'')
    {
        end = tag.find(tag[pos], pos + 1);
        pos++;
    }
    else
        end = tag.find_first_of(" \t", pos);
    if (end == std::string::npos)
        end = tag.size();
    value = tag.substr(pos, end - pos);
    return true;
}
typedef struct
{
    const char *name;
    uint32_t rgb;
} namedColor;
// The first eight are the classes known by WebVTT
static const namedColor colorNames[] = {{"white", 0xFFFFFF},  {"lime", 0x00FF00},   {"cyan", 0x00FFFF},
                                        {"red", 0xFF0000},    {"yellow", 0xFFFF00}, {"magenta", 0xFF00FF},
                                        {"blue", 0x0000FF},   {"black", 0x000000},  {"green", 0x008000},
                                        {"gray", 0x808080},   {"grey", 0x808080},   {"silver", 0xC0C0C0},
                                        {"orange", 0xFFA500}, {"purple", 0x800080}, {"pink", 0xFFC0CB},
                                        {"maroon", 0x800000}, {"olive", 0x808000},  {"navy", 0x000080},
                                        {"teal", 0x008080},   {"aqua", 0x00FFFF},   {"fuchsia", 0xFF00FF}};

static bool parseHtmlColor(const std::string &in, uint32_t *rgb)
{
    std::string s = toLower(trim(in));
    for (size_t i = 0; i < sizeof(colorNames) / sizeof(colorNames[0]); i++)
        if (s == colorNames[i].name)
        {
            *rgb = colorNames[i].rgb;
            return true;
        }
    if (!s.empty() && s[0] == '#')
        s.erase(0, 1);
    if (s.size() != 6 || s.find_first_not_of("0123456789abcdef") != std::string::npos)
        return false;
    *rgb = (uint32_t)strtoul(s.c_str(), NULL, 16);
    return true;
}
/**
    \fn parseSrt
    \brief The usual html tags, plus ass override tags as many files have them
*/
void ADM_textParser::parseSrt(const std::string &payload, ADM_styledText &out) const
{
    const std::string text = normalizeLines(payload);
    int bold = 0, italic = 0, underline = 0;
    std::vector<ADM_textStyle> fonts; // colors only
    ADM_textStyle over;               // set by override tags
    std::string pending;
    size_t pos = 0;
    while (pos < text.size())
    {
        ADM_textStyle style = over;
        style.bold |= bold > 0;
        style.italic |= italic > 0;
        style.underline |= underline > 0;
        if (!fonts.empty())
        {
            style.hasColor = fonts.back().hasColor;
            style.color = fonts.back().color;
        }
        if (text[pos] == '{' && pos + 1 < text.size() && text[pos + 1] == '\\')
        {
            size_t end = text.find('}', pos);
            if (end != std::string::npos)
            {
                bool drawing = false;
                out.append(pending, style);
                pending.clear();
                assOverride(text.substr(pos + 1, end - pos - 1), assStyle(), over, out, drawing);
                pos = end + 1;
                continue;
            }
        }
        if (text[pos] == '<')
        {
            size_t end = text.find('>', pos);
            if (end != std::string::npos)
            {
                std::string tag = text.substr(pos + 1, end - pos - 1);
                std::string low = toLower(trim(tag));
                const int delta = (!low.empty() && low[0] == '/') ? -1 : 1;
                if (delta < 0)
                    low.erase(0, 1);
                int *counter = NULL;
                if (low == "b")
                    counter = &bold;
                else if (low == "i")
                    counter = &italic;
                else if (low == "u")
                    counter = &underline;
                const bool font = low == "font" || !low.compare(0, 5, "font ");
                const bool strike = low == "s";
                if (counter || font || strike)
                {
                    out.append(pending, style);
                    pending.clear();
                    if (counter)
                    {
                        *counter += delta;
                        if (*counter < 0)
                            *counter = 0;
                    }
                    if (strike)
                        out.lossy = true;
                    if (font && delta < 0)
                    {
                        if (!fonts.empty())
                            fonts.pop_back();
                    }
                    if (font && delta > 0)
                    {
                        ADM_textStyle color;
                        std::string value;
                        uint32_t rgb;
                        if (!fonts.empty())
                            color = fonts.back();
                        if (getAttribute(tag, "color", value) && parseHtmlColor(value, &rgb))
                            setColor(color, rgb);
                        if (getAttribute(tag, "face", value) || getAttribute(tag, "size", value))
                            out.lossy = true;
                        fonts.push_back(color);
                    }
                    pos = end + 1;
                    continue;
                }
            }
        }
        // Not a tag we know, show it as it is
        pending += text[pos++];
        if (pos >= text.size())
        {
            out.append(pending, style);
            pending.clear();
        }
    }
    // Only reached with something left if the last thing was a tag, then it is empty
}
/**
    \fn parseWebVtt
*/
void ADM_textParser::parseWebVtt(const std::string &payload, ADM_styledText &out) const
{
    size_t eol = payload.find('\n');
    if (eol == std::string::npos)
        return;
    size_t eol2 = payload.find('\n', eol + 1);
    if (eol2 == std::string::npos)
        return;
    const std::string settings = payload.substr(eol + 1, eol2 - eol - 1);
    const std::string text = normalizeLines(payload.substr(eol2 + 1));

    size_t line = settings.find("line:");
    if (line != std::string::npos)
    {
        const char *value = settings.c_str() + line + 5;
        const int n = atoi(value);
        const size_t digits = strspn(value, "0123456789.");
        out.top = digits && (value[digits] == '%' ? n < 50 : n < 5); // percent or line number from the top
    }
    if (settings.find("align:") != std::string::npos || settings.find("position:") != std::string::npos ||
        settings.find("vertical:") != std::string::npos || settings.find("region:") != std::string::npos)
        out.lossy = true;

    std::vector<std::pair<std::string, ADM_textStyle> > stack; // open tags with the style to go back to
    ADM_textStyle style;
    std::string pending;
    size_t pos = 0;
    while (pos < text.size())
    {
        if (text[pos] == '<')
        {
            size_t end = text.find('>', pos);
            if (end == std::string::npos)
                break; // the rest is an incomplete tag
            std::string tag = text.substr(pos + 1, end - pos - 1);
            pos = end + 1;
            out.append(pending, style);
            pending.clear();
            if (tag.empty())
                continue;
            if (tag[0] == '/')
            {
                std::string name = tag.substr(1);
                for (size_t i = stack.size(); i > 0; i--)
                {
                    if (stack[i - 1].first != name && !name.empty())
                        continue;
                    style = stack[i - 1].second;
                    stack.resize(i - 1);
                    break;
                }
                continue;
            }
            if (tag[0] >= '0' && tag[0] <= '9')
            {
                out.lossy = true; // karaoke
                continue;
            }
            std::string name = tag.substr(0, tag.find_first_of(". \t\n"));
            stack.push_back(std::make_pair(name, style));
            if (name == "b")
                style.bold = true;
            else if (name == "i")
                style.italic = true;
            else if (name == "u")
                style.underline = true;
            else
            {
                std::string classes = tag.substr(0, tag.find_first_of(" \t\n"));
                bool known = false;
                size_t dot = classes.find('.');
                while (dot != std::string::npos)
                {
                    size_t next = classes.find('.', dot + 1);
                    std::string cls =
                        classes.substr(dot + 1, next == std::string::npos ? std::string::npos : next - dot - 1);
                    for (int i = 0; i < 8; i++)
                        if (cls == colorNames[i].name)
                        {
                            setColor(style, colorNames[i].rgb);
                            known = true;
                        }
                    dot = next;
                }
                if (!known)
                    out.lossy = true;
            }
            continue;
        }
        if (text[pos] == '&')
        {
            static const struct
            {
                const char *entity;
                const char *value;
            } entities[] = {{"&amp;", "&"},         {"&lt;", "<"},          {"&gt;", ">"},
                            {"&nbsp;", "\xC2\xA0"}, {"&lrm;", "\xE2\x80\x8E"}, {"&rlm;", "\xE2\x80\x8F"},
                            {"&quot;", "\""},       {"&apos;", "'"}};
            bool found = false;
            for (size_t i = 0; i < sizeof(entities) / sizeof(entities[0]) && !found; i++)
            {
                const size_t len = strlen(entities[i].entity);
                if (text.compare(pos, len, entities[i].entity))
                    continue;
                pending += entities[i].value;
                pos += len;
                found = true;
            }
            if (found)
                continue;
        }
        pending += text[pos++];
    }
    out.append(pending, style);
}

static inline uint32_t read16(const std::string &s, size_t pos)
{
    return ((uint32_t)(uint8_t)s[pos] << 8) + (uint8_t)s[pos + 1];
}
static inline uint32_t read32(const std::string &s, size_t pos)
{
    return (read16(s, pos) << 16) + read16(s, pos + 2);
}
static ADM_textStyle tx3gStyle(const std::string &s, size_t face)
{
    ADM_textStyle style;
    const uint8_t flags = s[face];
    style.bold = flags & 1;
    style.italic = flags & 2;
    style.underline = flags & 4;
    const uint32_t rgba = read32(s, face + 2);
    if (rgba & 0xFF) // ignore if invisible, this is never intended
        setColor(style, rgba >> 8);
    return style;
}
/**
    \fn parseTx3gHeader
    \brief Get the default formatting: flags (4), justification (2), background (4), box (8), style record (12)
*/
void ADM_textParser::parseTx3gHeader(const std::string &header)
{
    if (header.size() >= 30)
        _tx3gStyle = tx3gStyle(header, 24);
}

static void appendUtf8(std::string &out, uint32_t c)
{
    if (c < 0x80)
        out += (char)c;
    else if (c < 0x800)
    {
        out += (char)(0xC0 | (c >> 6));
        out += (char)(0x80 | (c & 0x3F));
    }
    else if (c < 0x10000)
    {
        out += (char)(0xE0 | (c >> 12));
        out += (char)(0x80 | ((c >> 6) & 0x3F));
        out += (char)(0x80 | (c & 0x3F));
    }
    else
    {
        out += (char)(0xF0 | (c >> 18));
        out += (char)(0x80 | ((c >> 12) & 0x3F));
        out += (char)(0x80 | ((c >> 6) & 0x3F));
        out += (char)(0x80 | (c & 0x3F));
    }
}
/**
    \fn parseTx3g
*/
bool ADM_textParser::parseTx3g(const std::string &payload, ADM_styledText &out) const
{
    if (payload.size() < 2)
        return false;
    const size_t textLen = read16(payload, 0);
    if (textLen + 2 > payload.size())
        return false;
    // Split into characters, this is what the style records refer to
    std::vector<std::string> chars;
    if (textLen >= 2 && (read16(payload, 2) == 0xFEFF || read16(payload, 2) == 0xFFFE))
    { // utf-16
        const bool little = read16(payload, 2) == 0xFFFE;
        for (size_t i = 4; i + 1 < textLen + 2; i += 2)
        {
            uint32_t c = read16(payload, i);
            if (little)
                c = ((c & 0xFF) << 8) + (c >> 8);
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < textLen + 2)
            {
                uint32_t d = read16(payload, i + 2);
                if (little)
                    d = ((d & 0xFF) << 8) + (d >> 8);
                if (d >= 0xDC00 && d < 0xE000)
                {
                    c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
                    i += 2;
                }
            }
            std::string s;
            appendUtf8(s, c);
            chars.push_back(s);
        }
    }
    else
    {
        for (size_t i = 2; i < textLen + 2; i++)
        {
            if ((payload[i] & 0xC0) == 0x80 && !chars.empty())
                chars.back() += payload[i];
            else
                chars.push_back(std::string(1, payload[i]));
        }
    }
    std::vector<ADM_textStyle> styles(chars.size(), _tx3gStyle);
    size_t pos = textLen + 2;
    while (pos + 8 <= payload.size())
    {
        const uint32_t size = read32(payload, pos);
        if (size < 8 || size > payload.size() - pos)
            break;
        const std::string type = payload.substr(pos + 4, 4);
        if (type == "styl" && size >= 10)
        {
            const uint32_t count = read16(payload, pos + 8);
            for (uint32_t i = 0; i < count && 10 + 12 * (i + 1) <= size; i++)
            {
                const size_t rec = pos + 10 + 12 * i;
                const uint32_t last = read16(payload, rec + 2);
                const ADM_textStyle st = tx3gStyle(payload, rec + 6);
                for (uint32_t c = read16(payload, rec); c < last && c < styles.size(); c++)
                    styles[c] = st;
            }
        }
        else if (type != "encd")
            out.lossy = true;
        pos += size;
    }
    for (size_t i = 0; i < chars.size(); i++)
    {
        if (chars[i] == "\r")
        {
            if (i + 1 >= chars.size() || chars[i + 1] != "\n")
                out.append("\n", styles[i]);
            continue;
        }
        if (chars[i][0])
            out.append(chars[i], styles[i]);
    }
    return true;
}
// EOF
