/***************************************************************************
    \file  ADM_mkvText.cpp
    \brief Read subtitle tracks, they are loaded completely while indexing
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
#include <zlib.h>
#include "ADM_default.h"
#include "ADM_mkv.h"
#include "ADM_metaToFile.h"

#define MKV_MAX_TEXT_BLOCK (4 * 1024 * 1024)   // One span
#define MKV_MAX_TEXT_TOTAL (256 * 1024 * 1024) // All tracks

/**
    \fn ADM_mkvCodecToTextKind
*/
bool ADM_mkvCodecToTextKind(const std::string &codec, ADM_textKind *kind)
{
    static const struct
    {
        const char *name;
        ADM_textKind kind;
    } codecs[] = {{"S_TEXT/UTF8", ADM_TEXT_SRT},    {"S_TEXT/ASCII", ADM_TEXT_SRT}, {"S_TEXT/ASS", ADM_TEXT_ASS},
                  {"S_TEXT/SSA", ADM_TEXT_ASS},     {"S_ASS", ADM_TEXT_ASS},        {"S_SSA", ADM_TEXT_ASS},
                  {"S_TEXT/WEBVTT", ADM_TEXT_WEBVTT},
                  {"D_WEBVTT/SUBTITLES", ADM_TEXT_WEBVTT}, {"D_WEBVTT/CAPTIONS", ADM_TEXT_WEBVTT}};
    for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++)
    {
        if (codec != codecs[i].name)
            continue;
        *kind = codecs[i].kind;
        return true;
    }
    return false;
}
/**
    \fn ADM_mkvWebmVttPayload
    \brief D_WEBVTT blocks are identifier EOL settings EOL text, EOL is LF or CR LF. We only use LF.
*/
bool ADM_mkvWebmVttPayload(const std::string &in, std::string &out)
{
    out.clear();
    size_t pos = 0;
    for (int i = 0; i < 2; i++)
    {
        const size_t eol = in.find('\n', pos);
        if (eol == std::string::npos)
            return false;
        const bool cr = eol > pos && in[eol - 1] == '\r';
        out.append(in, pos, eol - pos - (cr ? 1 : 0));
        out += '\n';
        pos = eol + 1;
    }
    const size_t end = in.find_last_not_of("\r\n");
    if (end != std::string::npos && end >= pos)
        out.append(in, pos, end + 1 - pos);
    return true;
}
/**
    \fn ADM_mkvInflate
    \brief Decompress zlib data. The size is limited, we don't know where the file comes from.
*/
bool ADM_mkvInflate(const std::string &in, std::string &out)
{
    z_stream z;
    memset(&z, 0, sizeof(z));
    if (inflateInit(&z) != Z_OK)
        return false;
    z.next_in = (Bytef *)in.data();
    z.avail_in = (uInt)in.size();
    out.clear();
    int r = Z_OK;
    while (r == Z_OK && out.size() <= MKV_MAX_TEXT_BLOCK)
    {
        uint8_t chunk[4096];
        z.next_out = chunk;
        z.avail_out = sizeof(chunk);
        r = inflate(&z, Z_NO_FLUSH);
        out.append((const char *)chunk, sizeof(chunk) - z.avail_out);
    }
    inflateEnd(&z);
    return r == Z_STREAM_END && out.size() <= MKV_MAX_TEXT_BLOCK;
}
/**
    \fn ADM_mkvReadString
    \brief Read len bytes. If that is too much, skip them and return false
*/
bool ADM_mkvReadString(ADM_ebml_file *parser, uint64_t len, uint64_t maxLen, std::string &out)
{
    out.clear();
    if (!len)
        return true;
    if (len > maxLen)
    {
        if (len <= INT64_MAX)
            parser->skip(len);
        return false;
    }
    out.resize(len);
    if (!parser->readBin((uint8_t *)&out[0], (uint32_t)len))
        return false;
    const size_t zero = out.find('\0'); // may be padded
    if (zero != std::string::npos)
        out.resize(zero);
    return true;
}
/**
    \fn searchTextTrackFromTid
*/
int mkvHeader::searchTextTrackFromTid(uint32_t tid)
{
    for (size_t i = 0; i < _textTracks.size(); i++)
        if (_textTracks[i].streamIndex == tid && _textTracks[i].track.info.kind != ADM_TEXT_CHAPTERS)
            return (int)i;
    return -1;
}
/**
    \fn addTextBlock
    \brief Read the text, the parser is just behind the track number. The duration is not known yet.
*/
void mkvHeader::addTextBlock(ADM_ebml_file *parser, int textTrack, uint64_t tail, uint32_t clusterTimeCodeMs)
{
    mkvTextTrack &text = _textTracks[textTrack];
    _lastTextTrack = -1;
    const uint64_t begin = parser->tell();
    if (tail < begin + 3)
        return;
    const int16_t timecode = parser->readSignedInt(2);
    const uint8_t flags = parser->readu8();
    if (flags & 6)
    {
        ADM_warning("Lacing is not supported for subtitles, skipping block.\n");
        return;
    }
    const uint64_t size = tail - begin - 3;
    if (size > MKV_MAX_TEXT_BLOCK || _textBytes + size > MKV_MAX_TEXT_TOTAL)
    {
        ADM_warning("Subtitle is too large, skipping it.\n");
        return;
    }
    std::string payload((const char *)text.headerRepeat, text.headerRepeatSize);
    if (size)
    {
        payload.resize(text.headerRepeatSize + size);
        if (!parser->readBin((uint8_t *)&payload[text.headerRepeatSize], (uint32_t)size))
            return;
    }
    if (text.zlib)
    {
        std::string inflated;
        if (!ADM_mkvInflate(payload, inflated))
        {
            ADM_warning("Cannot decompress subtitle, skipping it.\n");
            return;
        }
        payload.swap(inflated);
    }
    _textBytes += payload.size();
    if (_textBytes > MKV_MAX_TEXT_TOTAL)
        return;

    uint32_t order = (uint32_t)text.track.spans.size();
    if (text.track.info.kind == ADM_TEXT_ASS)
    {
        // Get rid of the read order, it is written anew when saving. The same text may be there twice then.
        const size_t comma = payload.find(',');
        if (comma == std::string::npos)
        {
            ADM_warning("Invalid ass event, skipping it.\n");
            return;
        }
        order = (uint32_t)atoi(payload.c_str());
        payload.erase(0, comma + 1);
    }
    if (text.inlineSettings)
    {
        std::string cue;
        if (!ADM_mkvWebmVttPayload(payload, cue))
        {
            ADM_warning("Invalid WebVTT block, skipping it.\n");
            return;
        }
        payload.swap(cue);
    }
    else if (text.track.info.kind == ADM_TEXT_WEBVTT)
        payload.insert(0, "\n\n"); // identifier and settings may follow in the block additions
    int64_t start = (int64_t)clusterTimeCodeMs + timecode;
    if (start < 0)
        start = 0;
    text.track.add(start * _timeBase, ADM_NO_PTS, payload);
    text.track.spans.back().order = order;
    _lastTextTrack = textTrack;
}
/**
    \fn completeTextBlock
    \brief The block group has been read, now we have the duration and the additions
*/
void mkvHeader::completeTextBlock(uint64_t duration, const std::string &additional)
{
    if (_lastTextTrack < 0)
        return;
    ADM_textTrack &track = _textTracks[_lastTextTrack].track;
    const bool inlineSettings = _textTracks[_lastTextTrack].inlineSettings;
    ADM_textSpan &span = track.spans.back();
    _lastTextTrack = -1;
    if (duration && duration < UINT32_MAX)
        span.stop = span.start + duration * _timeBase;
    if (track.info.kind == ADM_TEXT_WEBVTT && !inlineSettings && !additional.empty())
    {
        // settings LF identifier LF comments
        const size_t eol = additional.find('\n');
        const std::string settings = additional.substr(0, eol);
        std::string id;
        if (eol != std::string::npos)
        {
            const size_t eol2 = additional.find('\n', eol + 1);
            id = additional.substr(eol + 1, eol2 == std::string::npos ? std::string::npos : eol2 - eol - 1);
        }
        span.payload.replace(0, 2, id + "\n" + settings + "\n");
    }
}
/**
    \fn readBlockAdditions
    \brief Get the content of the block addition with id 1
*/
bool mkvHeader::readBlockAdditions(ADM_ebml_file *parser, uint64_t len, std::string &additional)
{
    ADM_ebml_file additions(parser, len);
    uint64_t id;
    while (!additions.finished())
    {
        if (!additions.readElemId(&id, &len))
            break;
        if (id != MKV_BLOCK_MORE)
        {
            additions.skip(len);
            continue;
        }
        ADM_ebml_file more(&additions, len);
        uint64_t addId = 1;
        std::string content;
        while (!more.finished())
        {
            if (!more.readElemId(&id, &len))
                break;
            if (id == MKV_BLOCK_ADD_ID)
                addId = more.readUnsignedInt(len);
            else if (id == MKV_BLOCK_ADDITIONAL)
                ADM_mkvReadString(&more, len, 65536, content);
            else
                more.skip(len);
        }
        if (addId == 1)
        {
            additional = content;
            return true;
        }
    }
    return false;
}
/**
    \fn finalizeText
    \brief Everything has been loaded and the duration is known
*/
void mkvHeader::finalizeText(uint64_t duration)
{
    for (size_t i = 0; i < _textTracks.size(); i++)
    {
        ADM_textTrack &track = _textTracks[i].track;
        track.finalize(duration);
        ADM_info("Text track %d: %s, language %s, %d spans\n", (int)i, ADM_textKindToString(track.info.kind),
                 track.info.language.c_str(), (int)track.spans.size());
    }
}
/**
    \fn saveTextIndex
*/
void mkvHeader::saveTextIndex(metaToFile &m)
{
    m.writeUnsignedInt(_textTracks.size());
    for (size_t t = 0; t < _textTracks.size(); t++)
    {
        const ADM_textTrack &track = _textTracks[t].track;
        m.writeUnsignedInt(_textTracks[t].streamIndex);
        m.writeUnsignedInt(track.info.kind);
        m.writeUnsignedInt(track.spans.size());
        for (size_t i = 0; i < track.spans.size(); i++)
        {
            const ADM_textSpan &span = track.spans[i];
            m.writeUnsignedInt(span.start);
            m.writeUnsignedInt(span.stop);
            m.writeUnsignedInt(span.order);
            m.writeByteArray((uint8_t *)span.payload.data(), (uint32_t)span.payload.size());
        }
        m.writeUnsignedInt(ADM_MKV_INDEX_MAGICMARK);
    }
}
/**
    \fn loadTextIndex
    \brief The subtitle tracks are already known from the track entries, the chapters are not
*/
void mkvHeader::loadTextIndex(metaToFile &m)
{
    ListOfMkvTextTracks tracks(_textTracks);
    const uint64_t nb = m.readUnsignedInt();
    if (nb < tracks.size() || nb > tracks.size() + 1)
        throw "Number of text tracks does not match";
    for (uint64_t t = 0; t < nb; t++)
    {
        const uint32_t streamIndex = m.readUnsignedInt();
        const uint32_t kind = m.readUnsignedInt();
        if (t == tracks.size() && kind == ADM_TEXT_CHAPTERS)
        {
            tracks.push_back(mkvTextTrack());
            tracks[t].track.info.kind = ADM_TEXT_CHAPTERS;
        }
        if (t >= tracks.size() || tracks[t].streamIndex != streamIndex || tracks[t].track.info.kind != kind)
            throw "Text track does not match";
        const uint64_t count = m.readUnsignedInt();
        for (uint64_t i = 0; i < count; i++)
        {
            ADM_textSpan span;
            span.start = m.readUnsignedInt();
            span.stop = m.readUnsignedInt();
            span.order = m.readUnsignedInt();
            uint8_t *data = NULL;
            const uint32_t len = m.readByteArrayWithNew(&data, MKV_MAX_TEXT_BLOCK + 1024);
            if (data)
                span.payload.assign((const char *)data, len);
            delete[] data;
            tracks[t].track.spans.push_back(span);
        }
        if (m.readUnsignedInt() != ADM_MKV_INDEX_MAGICMARK)
            throw "Invalid index structure";
    }
    _textTracks.swap(tracks);
}
// EOF
