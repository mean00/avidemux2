/***************************************************************************
    \file  ADM_textConvert.h
    \brief Convert subtitles between text formats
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
#include <map>
#include "ADM_textTrack.h"

/**
    \class ADM_textStyle
    \brief The formatting we can carry over from one format to another
*/
class ADM_textStyle
{
  public:
    bool bold;
    bool italic;
    bool underline;
    bool hasColor;
    uint32_t color; ///< 0xRRGGBB
    ADM_textStyle() : bold(false), italic(false), underline(false), hasColor(false), color(0)
    {
    }
    bool operator==(const ADM_textStyle &o) const
    {
        return bold == o.bold && italic == o.italic && underline == o.underline && hasColor == o.hasColor &&
               (!hasColor || color == o.color);
    }
    bool isPlain(void) const
    {
        return !bold && !italic && !underline && !hasColor;
    }
};
/**
    \class ADM_textRun
    \brief Piece of text using the same formatting, lines are separated by LF
*/
class ADM_textRun
{
  public:
    std::string text;
    ADM_textStyle style;
};
/**
    \class ADM_styledText
    \brief Format independent form of a span. Only used temporarily, it does not hold everything ass is able to do.
*/
class ADM_CORESUBTITLES6_EXPORT ADM_styledText
{
  public:
    std::vector<ADM_textRun> runs;
    bool top;   ///< display at the top of the picture
    bool lossy; ///< the original had formatting not kept here
    ADM_styledText() : top(false), lossy(false)
    {
    }
    void append(const std::string &text, const ADM_textStyle &style);
    /// The text without any formatting
    std::string plain(void) const;
    /// Nothing visible in there
    bool isBlank(void) const;
};
/**
    \class ADM_textParser
    \brief Convert payloads of a track to styled text
*/
class ADM_CORESUBTITLES6_EXPORT ADM_textParser
{
  public:
    ADM_textParser(const ADM_textTrackInfo &info);
    bool parse(const std::string &payload, ADM_styledText &out) const;

    class assStyle
    {
      public:
        ADM_textStyle style;
        bool top;
        assStyle() : top(false)
        {
        }
    };
    /// What is used by spans without own formatting
    assStyle baseStyle(void) const;

  protected:
    ADM_textKind _kind;
    std::map<std::string, assStyle> _assStyles;
    ADM_textStyle _tx3gStyle;

    void parseAssHeader(const std::string &header);
    void parseTx3gHeader(const std::string &header);
    void parseSrt(const std::string &payload, ADM_styledText &out) const;
    void parseAss(const std::string &payload, ADM_styledText &out) const;
    void parseWebVtt(const std::string &payload, ADM_styledText &out) const;
    bool parseTx3g(const std::string &payload, ADM_styledText &out) const;
    bool assOverride(const std::string &tags, const assStyle &base, ADM_textStyle &style, ADM_styledText &out,
                     bool &drawing) const;
};

/**
    \class ADM_textWriter
    \brief Create payloads for a track. The header of the track matters, text without formatting would
           otherwise get the one of the default style.
*/
class ADM_CORESUBTITLES6_EXPORT ADM_textWriter
{
  public:
    ADM_textWriter(const ADM_textTrackInfo &info);
    std::string write(const ADM_styledText &text) const;

  protected:
    ADM_textKind _kind;
    ADM_textParser::assStyle _base;

    std::string writeSrt(const ADM_styledText &text) const;
    std::string writeAss(const ADM_styledText &text) const;
    std::string writeWebVtt(const ADM_styledText &text) const;
    std::string writeTx3g(const ADM_styledText &text) const;
};

/// Header to be used for a new track
ADM_CORESUBTITLES6_EXPORT std::string ADM_defaultTextHeader(ADM_textKind kind);
/// Convert the complete track, return false if it is not possible. The default header is used if there is none given.
ADM_CORESUBTITLES6_EXPORT bool ADM_convertTextTrack(ADM_textTrack &track, ADM_textKind to,
                                                    const std::string *header = NULL);
/// Tx3g samples cannot overlap, split the spans so that everything visible at a given time is in one sample
ADM_CORESUBTITLES6_EXPORT void ADM_flattenTx3g(ADM_textTrack &track);
/// The part of a payload the user can edit, line breaks are always \n. Tx3g is shown with srt tags.
ADM_CORESUBTITLES6_EXPORT std::string ADM_textGetMarkup(const ADM_textTrackInfo &info, const std::string &payload);
/// Change that part and keep the rest, use an empty payload to create a new one
ADM_CORESUBTITLES6_EXPORT std::string ADM_textSetMarkup(const ADM_textTrackInfo &info, const std::string &payload,
                                                        const std::string &markup);
/// Add the styles of other missing in header, return false if they are not compatible
ADM_CORESUBTITLES6_EXPORT bool ADM_mergeAssStyles(std::string &header, const std::string &other);
