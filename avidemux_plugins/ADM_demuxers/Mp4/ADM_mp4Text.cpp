/***************************************************************************
    \file  ADM_mp4Text.cpp
    \brief Read subtitles and chapters. As this is only optional, a damaged file must not be a problem here.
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
#include <string.h>

#include "ADM_default.h"
#include "ADM_mp4.h"
#include "ADM_textConvert.h"
#include "fourcc.h"

#define MAX_MOOV_SIZE (512 * 1024 * 1024LL)
#define MAX_SAMPLES (1000 * 1000)
#define MAX_SAMPLE_SIZE (1024 * 1024)
#define MAX_TOTAL_SIZE (64 * 1024 * 1024)
#define MAX_TEXT_TRACKS 200

namespace
{
/**
    \class mp4Reader
    \brief Read big endian numbers. Zero is returned beyond the end.
*/
class mp4Reader
{
  public:
    const uint8_t *data;
    uint64_t left;

    mp4Reader() : data(NULL), left(0)
    {
    }
    mp4Reader(const uint8_t *d, uint64_t size) : data(d), left(size)
    {
    }
    uint64_t read(int bytes)
    {
        uint64_t v = 0;
        if (left < (uint64_t)bytes)
        {
            left = 0;
            return 0;
        }
        for (int i = 0; i < bytes; i++)
            v = (v << 8) + data[i];
        skip(bytes);
        return v;
    }
    void skip(uint64_t bytes)
    {
        bytes = std::min(bytes, left);
        data += bytes;
        left -= bytes;
    }
    std::string str(void) const
    {
        return std::string((const char *)data, left);
    }
    /// Read the next box, all of its content must be there
    bool nextBox(uint32_t &fcc, mp4Reader &box)
    {
        if (left < 8)
            return false;
        uint64_t header = 8;
        uint64_t size = read(4);
        fcc = (uint32_t)read(4);
        if (size == 1)
        {
            header = 16;
            if (left < 8)
                return false;
            size = read(8);
        }
        else if (!size) // up to the end
        {
            size = left + header;
        }
        if (size < header || size - header > left)
            return false;
        box = mp4Reader(data, size - header);
        skip(box.left);
        return true;
    }
    /// Find the first box of that type
    bool find(uint32_t wanted, mp4Reader &box) const
    {
        mp4Reader copy(*this);
        uint32_t fcc;
        while (copy.nextBox(fcc, box))
        {
            if (fcc == wanted)
                return true;
        }
        return false;
    }
};
/**
    \class mp4TextTrack
*/
class mp4TextTrack
{
  public:
    uint32_t id;
    uint32_t handler;
    uint32_t scale;
    uint32_t format; // fourcc of the sample description
    bool enabled;
    bool isForced;
    bool isHearingImpaired;
    std::string language;
    std::string title;
    std::string header;
    int64_t delay;       // in movie time scale
    int64_t startOffset; // in track time scale
    std::vector<uint32_t> chapterRefs;
    mp4Reader stbl;

    mp4TextTrack()
        : id(0), handler(0), scale(0), format(0), enabled(false), isForced(false), isHearingImpaired(false), delay(0),
          startOffset(0)
    {
    }
};
/**
    \fn trim
*/
std::string trim(std::string s)
{
    while (!s.empty() && (!s[s.size() - 1] || s[s.size() - 1] == ' '))
        s.erase(s.size() - 1);
    const size_t zero = s.find('\0');
    return zero == std::string::npos ? s : s.substr(0, zero);
}
/**
    \fn handlerTitle
    \brief The name of the handler usually is not something set by the user
*/
std::string handlerTitle(mp4Reader hdlr)
{
    hdlr.skip(24); // version, flags, type, subtype, reserved
    std::string name = hdlr.str();
    // Quicktime has the length first
    if (!name.empty() && (uint8_t)name[0] < 32 && (size_t)(uint8_t)name[0] <= name.size() - 1)
        name = name.substr(1, (uint8_t)name[0]);
    name = trim(name);
    std::string lower = name;
    for (size_t i = 0; i < lower.size(); i++)
    {
        if (lower[i] >= 'A' && lower[i] <= 'Z')
            lower[i] += 'a' - 'A';
    }
    if (lower.find("handler") != std::string::npos || lower.find("media") != std::string::npos || lower == "subtitle" ||
        lower == "subtitles" || lower == "text")
        return std::string();
    return name;
}
/**
    \fn parseEditList
    \brief Same rules as MP4Header::parseElst
*/
void parseEditList(mp4Reader elst, mp4TextTrack &track)
{
    const int version = (int)elst.read(1);
    int64_t duration[2] = {0, 0}, mediaTime[2] = {0, 0};
    elst.skip(3);
    const uint32_t nb = (uint32_t)elst.read(4);
    if (!nb || nb > 2)
        return;
    for (uint32_t i = 0; i < nb; i++)
    {
        duration[i] = version == 1 ? (int64_t)elst.read(8) : (int64_t)(int32_t)elst.read(4);
        mediaTime[i] = version == 1 ? (int64_t)elst.read(8) : (int64_t)(int32_t)elst.read(4);
        elst.skip(4); // speed
    }
    if (nb == 1)
    {
        if (mediaTime[0] > 0)
            track.startOffset = mediaTime[0];
    }
    else if (mediaTime[0] == -1)
    {
        track.delay = duration[0];
        track.startOffset = mediaTime[1];
    }
}
/**
    \fn parseTextTrack
    \brief Get what we need to know, no matter what kind of track it is
*/
void parseTextTrack(const mp4Reader &trak, mp4TextTrack &track)
{
    mp4Reader box, sub, udta;
    uint32_t fcc;
    if (trak.find(MKFCCR('t', 'k', 'h', 'd'), box))
    {
        const int version = (int)box.read(1);
        track.enabled = box.read(3) & 1;
        box.skip(version == 1 ? 16 : 8);
        track.id = (uint32_t)box.read(4);
    }
    if (trak.find(MKFCCR('t', 'r', 'e', 'f'), box) && box.find(MKFCCR('c', 'h', 'a', 'p'), sub))
    {
        while (sub.left >= 4)
            track.chapterRefs.push_back((uint32_t)sub.read(4));
    }
    if (trak.find(MKFCCR('e', 'd', 't', 's'), box) && box.find(MKFCCR('e', 'l', 's', 't'), sub))
        parseEditList(sub, track);

    mp4Reader mdia, minf;
    if (!trak.find(MKFCCR('m', 'd', 'i', 'a'), mdia))
        return;
    track.language = ADM_UNKNOWN_LANGUAGE;
    if (mdia.find(MKFCCR('m', 'd', 'h', 'd'), box))
    {
        const int version = (int)box.read(1);
        box.skip(3 + (version == 1 ? 16 : 8));
        track.scale = (uint32_t)box.read(4);
        box.skip(version == 1 ? 8 : 4);
        if (box.left >= 2)
            track.language = langCodeToIso639((uint16_t)box.read(2));
    }
    if (mdia.find(MKFCCR('h', 'd', 'l', 'r'), box))
    {
        track.title = handlerTitle(box);
        box.skip(8);
        track.handler = (uint32_t)box.read(4);
    }
    if (trak.find(MKFCCR('u', 'd', 't', 'a'), udta))
    {
        while (udta.nextBox(fcc, sub))
        {
            if (fcc == MKFCCR('n', 'a', 'm', 'e'))
            {
                track.title = trim(sub.str());
            }
            else if (fcc == MKFCCR('k', 'i', 'n', 'd'))
            {
                sub.skip(4); // version and flags
                const std::string kind = sub.str();
                if (kind.find("forced-subtitle") != std::string::npos)
                    track.isForced = true;
                if (kind.find("caption") != std::string::npos)
                    track.isHearingImpaired = true;
            }
        }
    }
    if (!mdia.find(MKFCCR('m', 'i', 'n', 'f'), minf) || !minf.find(MKFCCR('s', 't', 'b', 'l'), track.stbl))
        return;
    if (track.stbl.find(MKFCCR('s', 't', 's', 'd'), box))
    {
        box.skip(8); // version, flags, number of entries. We only support one.
        if (box.nextBox(track.format, sub))
        {
            sub.skip(8); // reserved, data reference
            track.header = sub.str();
        }
    }
}
/**
    \class mp4SampleTable
    \brief Location of the samples of a track
*/
class mp4SampleTable
{
  public:
    class sample
    {
      public:
        uint64_t offset;
        uint32_t size;
        uint64_t start; // in track scale
        uint64_t duration;
    };
    std::vector<sample> samples;

    bool load(const mp4Reader &stbl)
    {
        mp4Reader stsz, stts, stsc, stco;
        if (!stbl.find(MKFCCR('s', 't', 's', 'z'), stsz) || !stbl.find(MKFCCR('s', 't', 't', 's'), stts) ||
            !stbl.find(MKFCCR('s', 't', 's', 'c'), stsc))
            return false;
        int offsetSize = 4;
        if (!stbl.find(MKFCCR('s', 't', 'c', 'o'), stco))
        {
            offsetSize = 8;
            if (!stbl.find(MKFCCR('c', 'o', '6', '4'), stco))
                return false;
        }
        stsz.skip(4);
        const uint32_t sameSize = (uint32_t)stsz.read(4);
        uint64_t nb = stsz.read(4);
        if (!sameSize)
            nb = std::min(nb, stsz.left / 4);
        if (nb > MAX_SAMPLES)
        {
            ADM_warning("Too many text samples\n");
            return false;
        }
        stts.skip(8);
        stsc.skip(8);
        stco.skip(4);
        const uint64_t nbChunks = std::min(stco.read(4), stco.left / offsetSize);

        uint64_t time = 0;
        uint32_t sameDuration = 0, duration = 0;
        uint32_t perChunk = 0, nextFirst = 0, nextPerChunk = 0;
        if (stsc.left >= 12)
        {
            nextFirst = (uint32_t)stsc.read(4);
            nextPerChunk = (uint32_t)stsc.read(4);
            stsc.skip(4);
        }
        for (uint64_t chunk = 1; chunk <= nbChunks && samples.size() < nb; chunk++)
        {
            while (nextFirst && nextFirst <= chunk)
            {
                perChunk = nextPerChunk;
                nextFirst = 0;
                if (stsc.left >= 12)
                {
                    nextFirst = (uint32_t)stsc.read(4);
                    nextPerChunk = (uint32_t)stsc.read(4);
                    stsc.skip(4);
                }
            }
            uint64_t offset = stco.read(offsetSize);
            for (uint32_t i = 0; i < perChunk && samples.size() < nb; i++)
            {
                while (!sameDuration)
                {
                    if (stts.left < 8)
                        return !samples.empty();
                    sameDuration = (uint32_t)stts.read(4);
                    duration = (uint32_t)stts.read(4);
                }
                sample s;
                s.offset = offset;
                s.size = sameSize ? sameSize : (uint32_t)stsz.read(4);
                s.start = time;
                s.duration = duration;
                samples.push_back(s);
                offset += s.size;
                time += duration;
                sameDuration--;
            }
        }
        return true;
    }
};
/**
    \fn sampleToText
    \brief Get rid of the formatting, titles of chapters are a single line
*/
std::string sampleToText(const std::string &payload, bool singleLine)
{
    ADM_textTrackInfo info;
    info.kind = ADM_TEXT_TX3G;
    ADM_styledText text;
    if (!ADM_textParser(info).parse(payload, text))
        return std::string();
    std::string title = text.plain();
    std::replace(title.begin(), title.end(), '\r', '\n');
    if (singleLine)
        std::replace(title.begin(), title.end(), '\n', ' ');
    return title;
}
/**
    \fn scaleToUs
*/
int64_t scaleToUs(int64_t value, uint32_t scale)
{
    return scale ? (int64_t)((double)value * 1000. * 1000. / scale + (value < 0 ? -0.5 : 0.5)) : 0;
}
/**
    \fn readMoov
    \brief Load the whole atom in memory
*/
bool readMoov(FILE *fd, uint64_t fileSize, std::vector<uint8_t> &out)
{
    uint64_t pos = 0;
    while (pos + 8 <= fileSize)
    {
        uint8_t head[16] = {0};
        if (fseeko(fd, pos, SEEK_SET) || fread(head, 1, 16, fd) < 8)
            return false;
        mp4Reader reader(head, 16);
        uint64_t header = 8, size = reader.read(4);
        const uint32_t fcc = (uint32_t)reader.read(4);
        if (size == 1)
        {
            header = 16;
            size = reader.read(8);
        }
        else if (!size)
        {
            size = fileSize - pos;
        }
        if (size < header || size > fileSize - pos)
            return false;
        if (fcc == MKFCCR('m', 'o', 'o', 'v'))
        {
            if (size - header > MAX_MOOV_SIZE)
                return false;
            out.resize(size - header);
            return !out.empty() && !fseeko(fd, pos + header, SEEK_SET) && fread(&out[0], out.size(), 1, fd) == 1;
        }
        pos += size;
    }
    return false;
}
} // namespace

/**
    \fn loadTextTracks
    \brief To be called once the timing of all other tracks is final
*/
void MP4Header::loadTextTracks(uint64_t fileSize)
{
    std::vector<uint8_t> buffer;
    _textTracks.clear();
    if (!readMoov(_fd, fileSize, buffer))
    {
        ADM_warning("Cannot load moov to look for text tracks\n");
        fseeko(_fd, 0, SEEK_SET);
        return;
    }
    const mp4Reader moov(&buffer[0], buffer.size());
    std::vector<mp4TextTrack> tracks;
    std::vector<uint32_t> chapterRefs;
    mp4Reader box, sub, boxes(moov);
    uint32_t fcc, movieScale = 1000;

    if (moov.find(MKFCCR('m', 'v', 'h', 'd'), box))
    {
        const int version = (int)box.read(1);
        box.skip(3 + (version == 1 ? 16 : 8));
        movieScale = (uint32_t)box.read(4);
    }
    while (boxes.nextBox(fcc, box))
    {
        if (fcc != MKFCCR('t', 'r', 'a', 'k'))
            continue;
        mp4TextTrack track;
        parseTextTrack(box, track);
        chapterRefs.insert(chapterRefs.end(), track.chapterRefs.begin(), track.chapterRefs.end());
        if (track.handler == MKFCCR('s', 'b', 't', 'l') || track.handler == MKFCCR('t', 'e', 'x', 't') ||
            track.handler == MKFCCR('s', 'u', 'b', 't'))
        {
            if (tracks.size() < MAX_TEXT_TRACKS)
                tracks.push_back(track);
        }
    }

    ADM_textTrack chapters;
    chapters.info.kind = ADM_TEXT_CHAPTERS;
    uint64_t total = 0;
    for (size_t i = 0; i < tracks.size(); i++)
    {
        const mp4TextTrack &track = tracks[i];
        const bool isChapters = std::find(chapterRefs.begin(), chapterRefs.end(), track.id) != chapterRefs.end();
        const bool isTx3g = track.format == MKFCCR('t', 'x', '3', 'g');
        if ((!isTx3g && track.format != MKFCCR('t', 'e', 'x', 't')) || !track.scale)
        {
            ADM_warning("Text track %d: format %s not supported\n", (int)i, fourCC::tostringBE(track.format));
            continue;
        }
        if (isChapters && !chapters.spans.empty()) // same in another language
            continue;
        mp4SampleTable table;
        if (!table.load(track.stbl))
        {
            ADM_warning("Text track %d: cannot read the index\n", (int)i);
            continue;
        }

        ADM_textTrack out;
        ADM_textTrackInfo &info = out.info;
        // Quicktime text tracks have a different header, only use the text
        info.kind = isChapters ? ADM_TEXT_CHAPTERS : (isTx3g ? ADM_TEXT_TX3G : ADM_TEXT_SRT);
        if (!isChapters)
        {
            info.language = track.language;
            info.title = track.title;
            info.isDefault = track.enabled;
            info.isForced = track.isForced;
            info.isHearingImpaired = track.isHearingImpaired;
            if (isTx3g)
            {
                info.codecHeader = track.header;
                if (!track.header.empty() && (track.header[0] & 0x80)) // all samples are forced
                    info.isForced = true;
            }
        }
        const int64_t shift = _textShift + scaleToUs(track.delay, movieScale) - scaleToUs(track.startOffset, track.scale);
        for (size_t k = 0; k < table.samples.size(); k++)
        {
            const mp4SampleTable::sample &sample = table.samples[k];
            const int64_t start = scaleToUs((int64_t)sample.start, track.scale) + shift;
            const int64_t stop = scaleToUs((int64_t)(sample.start + sample.duration), track.scale) + shift;
            if (sample.size <= 2 || stop <= 0) // nothing to display
                continue;
            if (sample.size > MAX_SAMPLE_SIZE || total + sample.size > MAX_TOTAL_SIZE ||
                sample.offset > fileSize || sample.size > fileSize - sample.offset)
            {
                ADM_warning("Text track %d: invalid sample %d ignored\n", (int)i, (int)k);
                continue;
            }
            std::string payload(sample.size, '\0');
            if (fseeko(_fd, sample.offset, SEEK_SET) || fread(&payload[0], sample.size, 1, _fd) != 1)
            {
                ADM_warning("Text track %d: cannot read sample %d\n", (int)i, (int)k);
                continue;
            }
            total += sample.size;
            if (!payload[0] && !payload[1]) // empty text with additional boxes
                continue;
            if (!isTx3g || isChapters)
                payload = sampleToText(payload, isChapters);
            if (!payload.empty())
                out.add(start > 0 ? start : 0, stop > start ? (uint64_t)stop : ADM_NO_PTS, payload);
        }
        out.finalize(_movieDuration * 1000LL);
        ADM_info("Text track %d: %s, language %s, %d spans\n", (int)_textTracks.size(), ADM_textKindToString(info.kind),
                 info.language.c_str(), (int)out.spans.size());
        if (isChapters)
            chapters = out;
        else
            _textTracks.push_back(out);
    }
    fseeko(_fd, 0, SEEK_SET);

    // Nero chapters
    if (chapters.spans.empty() && moov.find(MKFCCR('u', 'd', 't', 'a'), box) &&
        box.find(MKFCCR('c', 'h', 'p', 'l'), sub))
    {
        const int version = (int)sub.read(1);
        sub.skip(3);
        if (version)
            sub.skip(4);
        const int nb = (int)sub.read(1);
        for (int i = 0; i < nb && sub.left >= 9; i++)
        {
            const int64_t start = (int64_t)(sub.read(8) / 10) + _textShift;
            const uint64_t length = std::min(sub.read(1), sub.left);
            const std::string title((const char *)sub.data, length);
            sub.skip(length);
            chapters.add(start > 0 ? start : 0, ADM_NO_PTS, trim(title));
        }
        chapters.finalize(_movieDuration * 1000LL);
        ADM_info("Found %d Nero chapters\n", (int)chapters.spans.size());
    }
    if (!chapters.spans.empty())
        _textTracks.push_back(chapters);
}
// EOF
