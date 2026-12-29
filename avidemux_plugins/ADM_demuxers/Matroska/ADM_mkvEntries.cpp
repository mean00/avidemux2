/***************************************************************************
    copyright            : (C) 2006 by mean
    email                : fixounet@free.fr
 *
 * Some AAC extradata code borrowed from mplayer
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
#include <math.h>

#include "ADM_Video.h"
#include "ADM_default.h"

#include "ADM_codecType.h"
#include "ADM_mkv.h"
#include "ADM_videoInfoExtractor.h"
#include "fourcc.h"

#include "ADM_aacinfo.h"
#include "ADM_iso639.h"
#include "mkv_tags.h"

#define UNSUPPORTED_COMPRESSION 1
#define UNSUPPORTED_ENCRYPTION 2
#define UNSUPPORTED_CHECK_PENDING 4

class entryDesc
{
  public:
    uint32_t trackNo;
    uint32_t trackType;
    uint32_t extraDataLen;

    uint32_t fcc;
    uint32_t w, h, fps;
    uint32_t fq, chan, bpp;
    uint32_t colflags, colrange, colprim, coltc, colmcoeff;
    ADM_HDR_Info hdrInfo;
    uint32_t defaultDuration;
    float trackScale;
    uint8_t *extraData;
    std::string codecId;
    std::string language;
    uint32_t unsupported;
    void dump(void);
    uint32_t headerRepeatSize;
    uint8_t headerRepeat[MKV_MAX_REPEAT_HEADER_SIZE];
    std::string name;
    bool flagDefault, flagForced, flagHearingImpaired;
    int nbEncodings;
    uint32_t encodingScope;
    int compression; // -1 if none, else like in mkv, 0 = zlib, 3 = header stripping
    entryDesc()
    {
        flagDefault = true;
        flagForced = flagHearingImpaired = false;
        nbEncodings = 0;
        encodingScope = 1;
        compression = -1;
        language = "und";
        trackNo = 0;
        trackType = 0;
        extraDataLen = 0;
        fcc = w = h = fps = fq = chan = bpp = colflags = colrange = defaultDuration = 0;
        colprim = coltc = colmcoeff = 2;
        trackScale = 0;
        extraData = NULL;
        unsupported = 0;
        headerRepeatSize = 0;
    }
};
/* Prototypes */
static uint8_t entryWalk(ADM_ebml_file *head, uint64_t headlen, entryDesc *entry);
uint32_t ADM_mkvCodecToFourcc(const char *codec);

#define AAC_SYNC_EXTENSION_TYPE 0x02b7
static int aac_get_sample_rate_index(uint32_t sample_rate)
{
    static const int srates[] = {92017, 75132, 55426, 46009, 37566, 27713, 23004, 18783, 13856, 11502, 9391, 0};
    int i = 0;
    while (sample_rate < srates[i])
        i++;
    ADM_info("Found index of %d for aac fq of %d\n", i, sample_rate);
    return i;
}

/**
 *
 * @param haystack
 * @param needle
 * @return
 */
static bool hasNeedle(const char *haystack, const char *needle)
{
    if (strstr((char *)haystack, needle))
        return true;
    return false;
}
/**
 * \brief recreate codec extra data as soon as possible to detect / deal with sbr
 * strongly derived from mplayer code
 * @param codec
 * @param entry
 */
static void createAACExtraData(const char *codec, entryDesc *entry)
{
    int profile = 3;
    int sampleRateIndex = aac_get_sample_rate_index(entry->fq);
    if (hasNeedle(codec, "MAIN"))
        profile = 0;
    else if (hasNeedle(codec, "LC"))
        profile = 1;
    else if (hasNeedle(codec, "SSR"))
        profile = 2;
    uint8_t *e = entry->extraData;
    e[0] = ((profile + 1) << 3) | ((sampleRateIndex & 0xE) >> 1);
    e[1] = ((sampleRateIndex & 0x1) << 7) | (entry->chan << 3);
    entry->extraDataLen = 2;
    if (hasNeedle(codec, "SBR"))
    {
        entry->extraDataLen = 5;
        entry->fq *= 2;
        sampleRateIndex = aac_get_sample_rate_index(entry->fq);
        e[2] = AAC_SYNC_EXTENSION_TYPE >> 3;
        e[3] = ((AAC_SYNC_EXTENSION_TYPE & 0x07) << 5) | 5;
        e[4] = (1 << 7) | (sampleRateIndex << 3);
    }
    ADM_info("Created %d bytes\n", entry->extraDataLen);
    mixDump(entry->extraData, entry->extraDataLen);
}

/**
    \fn audioCodecIdToString
    \brief Smuggle AAC LATM into codec names known to the core
*/
static const char *audioCodecIdToString(uint32_t codec)
{
    if (codec == MKV_MUX_LATM)
        return "AAC LATM";
    return getStrFromAudioCodec(codec);
}

/**
    \fn entryDesc::dump
    \brief Dump the track entry
*/
void entryDesc::dump(void)
{
    printf("*** TRACK SUMMARY **\n");
#define PRINT(x) printf(#x " :%u\n", x)
    PRINT(trackNo);
    switch (trackType)
    {
    case 1: // Video
        PRINT(trackType);
        printf("==>Video\n");
        PRINT(extraDataLen);
        PRINT(fcc);
        printf("%s\n", fourCC::tostring(fcc));
        PRINT(w);
        PRINT(h);
        PRINT(fps);
        break;
    case 2:
        printf("==>Audio\n");
        PRINT(extraDataLen);
        PRINT(fcc);
        PRINT(fq);
        PRINT(chan);
        PRINT(bpp);
        break;
    case 17:
        printf("==>Subtitle\n");
        printf("%s, %s, <%s>\n", codecId.c_str(), language.c_str(), name.c_str());
        PRINT(extraDataLen);
        break;
    default:
        printf("Unkown track type (%d)\n", trackType);
    }

    if (unsupported)
        printf("*** This track uses unsupported features and will be skipped ***\n");
}

/**
    \fn addTextTrack
    \brief Add a subtitle track. Contrary to audio and video, zlib compression is supported.
*/
void mkvHeader::addTextTrack(const entryDesc *entry)
{
    mkvTextTrack text;
    ADM_textTrackInfo &info = text.track.info;
    if (_textTracks.size() >= ADM_MKV_MAX_TEXT_TRACKS)
        return;
    if (!ADM_mkvCodecToTextKind(entry->codecId, &info.kind))
    {
        ADM_info("Subtitle format %s is not supported, skipping track.\n", entry->codecId.c_str());
        return;
    }
    const bool stripped = entry->compression == 3 && !(entry->unsupported & UNSUPPORTED_COMPRESSION);
    if ((entry->unsupported & UNSUPPORTED_ENCRYPTION) || entry->nbEncodings > 1 ||
        !(entry->compression <= 0 || stripped))
    {
        ADM_warning("Subtitle track is encrypted or uses unsupported compression, skipping it.\n");
        return;
    }
    text.streamIndex = entry->trackNo;
    text.zlib = !entry->compression;
    if (stripped)
    {
        text.headerRepeatSize = entry->headerRepeatSize;
        memcpy(text.headerRepeat, entry->headerRepeat, entry->headerRepeatSize);
    }
    info.language = entry->language;
    info.title = entry->name;
    info.isDefault = entry->flagDefault;
    info.isForced = entry->flagForced;
    text.inlineSettings = !entry->codecId.compare(0, 9, "D_WEBVTT/");
    info.isHearingImpaired = entry->flagHearingImpaired || entry->codecId == "D_WEBVTT/CAPTIONS";
    if (entry->extraData && entry->extraDataLen)
    {
        info.codecHeader.assign((const char *)entry->extraData, entry->extraDataLen);
        std::string inflated;
        if (text.zlib && (entry->encodingScope & 2) && ADM_mkvInflate(info.codecHeader, inflated))
            info.codecHeader = inflated;
    }
    _textTracks.push_back(text);
}

/**
      \fn analyzeOneTrack
      \brief Grab info about the track (it is a recursive function !)

*/
uint8_t mkvHeader::analyzeOneTrack(void *head, uint32_t headlen)
{
    entryDesc entry;

    /* Set some defaults value */
    entry.chan = 1;

    entryWalk((ADM_ebml_file *)head, headlen, &entry);
    entry.dump();

    if (entry.trackType == 17)
    {
        addTextTrack(&entry);
        if (entry.extraData)
            delete[] entry.extraData;
        entry.extraData = NULL;
        return 1;
    }
    if (entry.unsupported)
    {
        if (entry.extraData)
        {
            delete[] entry.extraData;
            entry.extraData = NULL;
        }
        return 0;
    }

    //***************** First video track *****************
    if (entry.trackType == 1 && !_isvideopresent)
    {
        _isvideopresent = 1;
        if (entry.defaultDuration)
        {
            _tracks[0]._defaultFrameDuration = entry.defaultDuration;
            double inv = entry.defaultDuration; // in us
            inv = 1 / inv;
            inv *= 1000.;
            inv *= 1000.;
            inv *= 1000.;
            _videostream.dwScale = 1000;
            _videostream.dwRate = (uint32_t)inv;
        }
        else
        {
            printf("[MKV] No duration, assuming 25 fps\n");
            _videostream.dwScale = 1000;
            _videostream.dwRate = 25000;
            _tracks[0]._defaultFrameDuration = 40000;
        }

        _mainaviheader.dwMicroSecPerFrame = _tracks[0]._defaultFrameDuration;
        _videostream.fccType = fourCC::get((uint8_t *)"vids");
        _video_bih.biBitCount = 24;
        _videostream.dwInitialFrames = 0;
        _videostream.dwStart = 0;
        _video_bih.biWidth = _mainaviheader.dwWidth = entry.w;
        _video_bih.biHeight = _mainaviheader.dwHeight = entry.h;
        _videostream.fccHandler = _video_bih.biCompression = entry.fcc;
        _videoColFlags = entry.colflags;
        _videoColRange = entry.colrange;
        _videoColPrimaries = entry.colprim;
        _videoColTransferCharacteristic = entry.coltc;
        _videoColMatrixCoefficients = entry.colmcoeff;
        _videoColHDRInfo = entry.hdrInfo;

#define AV1_EXTRADATA_OFFSET 4

        // if it is vfw...
        if (fourCC::check(entry.fcc, (uint8_t *)"VFWX") && entry.extraData &&
            entry.extraDataLen >= sizeof(ADM_BITMAPINFOHEADER))
        {
            ADM_info("VFW compatibility header, data=%d bytes\n", (int)entry.extraDataLen);
            memcpy(&_video_bih, entry.extraData, sizeof(ADM_BITMAPINFOHEADER));

            _videostream.fccHandler = _video_bih.biCompression;
            _mainaviheader.dwWidth = _video_bih.biWidth;
            _mainaviheader.dwHeight = _video_bih.biHeight;
            if (entry.extraDataLen > sizeof(ADM_BITMAPINFOHEADER))
            {
                uint32_t l = entry.extraDataLen - sizeof(ADM_BITMAPINFOHEADER);
                _tracks[0].extraData = new uint8_t[l];
                _tracks[0].extraDataLen = l;
                memcpy(_tracks[0].extraData, entry.extraData + sizeof(ADM_BITMAPINFOHEADER), l);
                ADM_info("VFW Header+%u bytes of extradata\n", l);
                mixDump(_tracks[0].extraData, l);
            }
            delete[] entry.extraData;
            entry.extraData = NULL;
            entry.extraDataLen = 0;
        }
        else if (fourCC::check(entry.fcc, (uint8_t *)"av01") && entry.extraData &&
                 entry.extraDataLen > AV1_EXTRADATA_OFFSET)
        {
            _tracks[0].extraDataLen = entry.extraDataLen - AV1_EXTRADATA_OFFSET;
            _tracks[0].extraData = new uint8_t[_tracks[0].extraDataLen];
            memcpy(_tracks[0].extraData, entry.extraData + AV1_EXTRADATA_OFFSET, _tracks[0].extraDataLen);
            delete[] entry.extraData;
            entry.extraData = NULL;
            entry.extraDataLen = 0;
        }
        else
        {
            _tracks[0].extraData = entry.extraData;
            _tracks[0].extraDataLen = entry.extraDataLen;
            if (fourCC::check(entry.fcc, (uint8_t *)"av01") && !entry.extraDataLen)
                _tracks[0]._needExtraData = 1; // try to extract it from the first keyframe during indexing
        }
        if (isH264Compatible(entry.fcc) && _tracks[0].extraData && _tracks[0].extraDataLen > 8 // FIXME
            && (_tracks[0].extraData[5] & 0x1F) == 1)                                          // 1x SPS
        {
            ADM_SPSInfo info;
            if (extractSPSInfo_mp4Header(_tracks[0].extraData, _tracks[0].extraDataLen, &info))
            {
                uint32_t sz = sizeof(ADM_SPSInfo);
                if (_tracks[0].infoCache)
                    delete[] _tracks[0].infoCache;
                _tracks[0].infoCache = new uint8_t[sz];
                memcpy(_tracks[0].infoCache, &info, sz);
                _tracks[0].infoCacheSize = sz;
                // now copy SPS to the raw parameter sets cache
                uint8_t *p = _tracks[0].extraData;
                sz = (*(p + 6) << 8) + *(p + 7);
                if (_tracks[0].extraDataLen > sz + 8)
                {
                    if (_tracks[0].paramCache)
                        delete[] _tracks[0].paramCache;
                    _tracks[0].paramCache = new uint8_t[sz];
                    memcpy(_tracks[0].paramCache, p + 8, sz);
                    _tracks[0].paramCacheSize = sz;
                }
            }
        }
        _tracks[0].streamIndex = entry.trackNo;

        uint32_t hdr = entry.headerRepeatSize;
        if (hdr)
        {
            _tracks[0].headerRepeatSize = entry.headerRepeatSize;
            memcpy(_tracks[0].headerRepeat, entry.headerRepeat, hdr);
            ADM_info("video has %d bytes of repeated headers\n", hdr);
        }
        return 1;
    }
    //***************** Audio tracks *****************
    if (entry.trackType == 2 && _nbAudioTrack < ADM_MKV_MAX_TRACKS)
    {
        mkvTrak *t = &(_tracks[1 + _nbAudioTrack]);
        t->language = entry.language;
        if (!entry.bpp)
            entry.bpp = 16;
        t->wavHeader.bitspersample = entry.bpp;
        t->wavHeader.blockalign = 1;
        t->wavHeader.byterate = 0; // to be set later
        // MS/ACM : ACMX
        if (0x100001 == entry.fcc)
        {
            int l = entry.extraDataLen;
            int wavSize = sizeof(WAVHeader);
            ADM_info("Found ACM compatibility header (%d / %d)\n", l, wavSize);
            if (l >= wavSize) // we need at least a wavheader
            {
                mixDump(entry.extraData, l);
                memcpy(&(t->wavHeader), entry.extraData, wavSize);
                ADM_info("Encoding : %d\n", t->wavHeader.encoding);
                wavSize += 2; // size of WAVEFORMATEX
                int x = l - wavSize;

                if (t->wavHeader.encoding == 0xfffe) // WAVEFORMATEXTENSIBLE
                {
                    if (l < 40)
                    {
                        ADM_warning(
                            "Not enough data for WAVEFORMATEXTENSIBLE header, need 40, got %d, skipping track.\n", l);
                        delete[] entry.extraData;
                        return 0;
                    }
                    uint8_t *ptr = entry.extraData;
                    ptr += wavSize + 6; // offset of GUID
                    typedef struct
                    {
                        uint32_t data1;
                        uint16_t data2;
                        uint16_t data3;
                        uint8_t data4[8];
                    } msGuid;
                    typedef struct
                    {
                        uint16_t tag;
                        msGuid guid;
                    } tag2guid;
#define NB_GUIDS 8
                    const tag2guid supportedGuids[NB_GUIDS] = {
                        {WAV_PCM,
                         {0x1,
                          0x0,
                          0x10,
                          {0x80, 0x0, 0x0, 0xaa, 0x0, 0x38, 0x9b, 0x71}} /* KSDATAFORMAT_SUBTYPE_PCM */},
                        {WAV_MSADPCM,
                         {0x2,
                          0x0,
                          0x10,
                          {0x80, 0x0, 0x0, 0xaa, 0x0, 0x38, 0x9b, 0x71}} /* KSDATAFORMAT_SUBTYPE_ADPCM */},
                        {WAV_ALAW,
                         {0x6,
                          0x0,
                          0x10,
                          {0x80, 0x0, 0x0, 0xaa, 0x0, 0x38, 0x9b, 0x71}} /* KSDATAFORMAT_SUBTYPE_ALAW */},
                        {WAV_ULAW,
                         {0x7,
                          0x0,
                          0x10,
                          {0x80, 0x0, 0x0, 0xaa, 0x0, 0x38, 0x9b, 0x71}} /* KSDATAFORMAT_SUBTYPE_MULAW */},
                        {WAV_LPCM,
                         {0xe06d8032,
                          0xdb46,
                          0x11cf,
                          {0xb4, 0xd1, 0x0, 0x80, 0x5f, 0x6c, 0xbb, 0xea}} /* KSDATAFORMAT_SUBTYPE_LPCM_AUDIO */},
                        {WAV_AC3,
                         {0xe06d802c,
                          0xdb46,
                          0x11cf,
                          {0xb4, 0xd1, 0x0, 0x80, 0x5f, 0x6c, 0xbb, 0xea}} /* KSDATAFORMAT_SUBTYPE_AC3_AUDIO */},
                        {WAV_MP2,
                         {0xe06d802b,
                          0xdb46,
                          0x11cf,
                          {0xb4, 0xd1, 0x0, 0x80, 0x5f, 0x6c, 0xbb, 0xea}} /* ,KSDATAFORMAT_SUBTYPE_MPEG2_AUDIO */},
                        {MKV_MUX_LATM,
                         {0x1602,
                          0x0,
                          0x10,
                          {0x80, 0x0, 0x0, 0xaa, 0x0, 0x38, 0x9b, 0x71}} /* MEDIASUBTYPE_MPEG_LOAS */}};
                    for (int i = 0; i < NB_GUIDS; i++)
                    {
                        const msGuid *v1 = (msGuid *)ptr;
                        const msGuid *v2 = &(supportedGuids[i].guid);
                        if (v1->data1 == v2->data1 && v1->data2 == v2->data2 && !memcmp(v1->data4, v2->data4, 8))
                        {
                            t->wavHeader.encoding = supportedGuids[i].tag;
                            ADM_info("Encoding set from SubFormat GUID to 0x%x (%s)\n", t->wavHeader.encoding,
                                     audioCodecIdToString(t->wavHeader.encoding));
                            break;
                        }
                    }
                    if (t->wavHeader.encoding == 0xfffe) // unassigned
                    {
                        ADM_warning("SubFormat GUID not recognized, skipping track.\n");
                        delete[] entry.extraData;
                        return 0;
                    }
                }
                else if (x > 0) // If we have more than WAVEFORMATEX but no WAVEFORMATEXTENSIBLE tag, it is extradata
                {
                    ADM_info("Found %d bytes of extradata\n", x);
                    t->extraData = new uint8_t[x];
                    t->extraDataLen = x;
                    memcpy(t->extraData, entry.extraData + wavSize, x);
                }
                if (t->wavHeader.encoding == MKV_MUX_LATM)
                {
                    t->wavHeader.byterate = 0;   // to be set later
                    t->wavHeader.blockalign = 1; // restore default
                }
                delete[] entry.extraData;
                t->streamIndex = entry.trackNo;
                if (entry.defaultDuration)
                    t->_defaultFrameDuration = entry.defaultDuration;
                else
                    t->_defaultFrameDuration = 0;
                // In ACM mode we should not have the stripped header stuff..
                _nbAudioTrack++;
                return 1;
            }
        }
        if (entry.fcc == WAV_AAC)
        {
            if (!entry.extraDataLen)
            {
                ADM_info("Recreating aac extradata..\n");
                entry.extraData = new uint8_t[5];
                createAACExtraData(entry.codecId.c_str(), &entry);
            }
            else
            {
                // check AAC infoata
                AacAudioInfo info;
                if (ADM_getAacInfoFromConfig(entry.extraDataLen, entry.extraData, info))
                {
                    ADM_info("Decoding AAC extra data gives :\n");
                    ADM_info("Fq= %d\n", info.frequency);
                    ADM_info("channels= %d\n", info.channels);
                    ADM_info("SBR= %d\n", info.sbr);
                    entry.chan = info.channels;
                    entry.fq = info.frequency;
                }
            }
        }
        if (entry.fcc == WAV_PCM || entry.fcc == WAV_LPCM)
        {
            t->wavHeader.blockalign = entry.chan * t->wavHeader.bitspersample >> 3;
            t->wavHeader.byterate = t->wavHeader.blockalign * entry.fq;
        }
        t->wavHeader.encoding = entry.fcc;
        t->wavHeader.channels = entry.chan;
        t->wavHeader.frequency = entry.fq;
        t->streamIndex = entry.trackNo;
        if (entry.defaultDuration)
            t->_defaultFrameDuration = entry.defaultDuration;
        else
            t->_defaultFrameDuration = 0;
        uint32_t hdr = entry.headerRepeatSize;
        if (hdr)
        {
            t->headerRepeatSize = entry.headerRepeatSize;
            memcpy(t->headerRepeat, entry.headerRepeat, hdr);
        }
        t->extraData = entry.extraData;
        t->extraDataLen = entry.extraDataLen;
        ADM_info("This track has %d bytes of extradata\n", t->extraDataLen);

        _nbAudioTrack++;
        return 1;
    }
    // Other tracks, ignored...
    if (entry.extraData)
    {
        ADM_info("Ignoring extradata\n");
        delete[] entry.extraData;
    }
    return 1;
}

/**
    \fn entryWalk
    \brief walk a trackEntry atom and grabs all infos. Store them in entry
*/
uint8_t entryWalk(ADM_ebml_file *head, uint64_t headlen, entryDesc *entry)
{
    ADM_ebml_file father(head, headlen);
    uint64_t id, len;
    ADM_MKV_TYPE type;
    const char *ss;
    bool ietfLanguageTagFound = false;

    while (!father.finished())
    {
        if (!father.readElemId(&id, &len))
            continue;
        if (!ADM_searchMkvTag((MKV_ELEM_ID)id, &ss, &type))
        {
            printf("[MKV/entryWalk] Tag 0x%" PRIx64 " not found (len %" PRIu64 ")\n", id, len);
            father.skip(len);
            continue;
        }
        switch (id)
        {
        case MKV_CONTENT_ONE_ENCODING:
            entry->nbEncodings++;
            entry->compression = 0; // zlib is the default
            // fall through
        case MKV_CONTENT_ENCODINGS:
        case MKV_CONTENT_COMPRESSION:
            // Set unsupported flag proactively as in case of zlib compression, ContentCompression elem. may be empty.
            entry->unsupported |= UNSUPPORTED_CHECK_PENDING;
            entryWalk(&father, len, entry);
            break;
        case MKV_CONTENT_ENCODING_SCOPE:
            entry->encodingScope = father.readUnsignedInt(len);
            break;
        case MKV_CONTENT_ENCODING_TYPE:
            if (father.readUnsignedInt(len))
            {
                ADM_warning("Content encryption is indicated, rejecting the track\n");
                entry->unsupported |= UNSUPPORTED_ENCRYPTION;
            }
            break;
        case MKV_CONTENT_COMPRESSION_ALGO:
            entry->unsupported &= ~UNSUPPORTED_CHECK_PENDING;
            entry->compression = father.readUnsignedInt(len);
            if (entry->compression != 3) // not header stripping
            {
                entry->unsupported |= UNSUPPORTED_COMPRESSION;
                ADM_warning("Unsupported content compression indicated, rejecting the track\n");
            }
            break;
        case MKV_CONTENT_COMPRESSION_SETTINGS:
            if (entry->unsupported)
            {
                father.skip(len);
                break;
            }
            if (len > MKV_MAX_REPEAT_HEADER_SIZE)
            {
                ADM_warning("Header repeat size out of bounds: %" PRIu64 " vs %d\n", len, MKV_MAX_REPEAT_HEADER_SIZE);
                entry->unsupported |= UNSUPPORTED_COMPRESSION;
                father.skip(len);
            }
            else
            {
                father.readBin(entry->headerRepeat, len);
                entry->headerRepeatSize = len;
                printf("[MKV/entryWalk] Header repeat size: %" PRIu64 "\n", len);
            }
            break;
        case MKV_TRACK_NUMBER:
            entry->trackNo = father.readUnsignedInt(len);
            break;
        case MKV_TRACK_TYPE:
            entry->trackType = father.readUnsignedInt(len);
            break;

        case MKV_NAME:
            if (!ADM_mkvReadString(&father, len, 1024, entry->name))
                entry->name.clear();
            break;
        case MKV_FLAG_DEFAULT:
            entry->flagDefault = !!father.readUnsignedInt(len);
            break;
        case MKV_FLAG_FORCED:
            entry->flagForced = !!father.readUnsignedInt(len);
            break;
        case MKV_FLAG_HEARING_IMPAIRED:
            entry->flagHearingImpaired = !!father.readUnsignedInt(len);
            break;

        case MKV_AUDIO_FREQUENCY:
            entry->fq = (uint32_t)floor(father.readFloat(len));
            break;
        // case MKV_AUDIO_OUT_FREQUENCY:entry->fq=(uint32_t)floor(father.readFloat(len));break;
        case MKV_AUDIO_BITS_PER_SAMPLE:
            entry->bpp = father.readUnsignedInt(len);
            break;
        case MKV_VIDEO_WIDTH:
            entry->w = father.readUnsignedInt(len);
            break;
        case MKV_VIDEO_HEIGHT:
            entry->h = father.readUnsignedInt(len);
            break;

        case MKV_VIDEO_COLOUR_MATRIX_COEFF:
            entry->colmcoeff = father.readUnsignedInt(len);
            entry->colflags |= ADM_COL_FLAG_MATRIX_COEFF_SET;
            ADM_info("MatrixCoefficients: %u\n", entry->colmcoeff);
            break;
        case MKV_VIDEO_COLOUR_RANGE:
            entry->colrange = father.readUnsignedInt(len);
            entry->colflags |= ADM_COL_FLAG_RANGE_SET;
            ADM_info("Range: %u\n", entry->colflags);
            break;
        case MKV_VIDEO_COLOUR_TRANSFER:
            entry->coltc = father.readUnsignedInt(len);
            entry->colflags |= ADM_COL_FLAG_TRANSFER_SET;
            ADM_info("TransferCharacteristics: %u\n", entry->coltc);
            break;
        case MKV_VIDEO_COLOUR_PRIMARIES:
            entry->colprim = father.readUnsignedInt(len);
            entry->colflags |= ADM_COL_FLAG_PRIMARIES_SET;
            ADM_info("Primaries: %u\n", entry->colprim);
            break;
        case MKV_VIDEO_COLOUR_MAX_CLL: {
            uint32_t val = father.readUnsignedInt(len);
            ADM_info("MaxCLL: %u\n", val);
            entry->hdrInfo.maxCLL = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_MAX_FALL: {
            uint32_t val = father.readUnsignedInt(len);
            ADM_info("MaxFALL: %u\n", val);
            entry->hdrInfo.maxFALL = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_RED_X: {
            double val = father.readFloat(len);
            if (val < 0. || val > 1.) // invalid data
            {
                ADM_warning("Red X out of range\n");
                break;
            }
            ADM_info("Red X: %f\n", val);
            entry->hdrInfo.primaries[0][0] = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_RED_Y: {
            double val = father.readFloat(len);
            if (val < 0. || val > 1.) // invalid data
            {
                ADM_warning("Red Y out of range\n");
                break;
            }
            ADM_info("Red Y: %f\n", val);
            entry->hdrInfo.primaries[0][1] = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_GREEN_X: {
            double val = father.readFloat(len);
            if (val < 0. || val > 1.) // invalid data
            {
                ADM_warning("Green X out of range\n");
                break;
            }
            ADM_info("Green X: %f\n", val);
            entry->hdrInfo.primaries[1][0] = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_GREEN_Y: {
            double val = father.readFloat(len);
            if (val < 0. || val > 1.) // invalid data
            {
                ADM_warning("Green Y out of range\n");
                break;
            }
            ADM_info("Green Y: %f\n", val);
            entry->hdrInfo.primaries[1][1] = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_BLUE_X: {
            double val = father.readFloat(len);
            if (val < 0. || val > 1.) // invalid data
            {
                ADM_warning("Blue X out of range\n");
                break;
            }
            ADM_info("Blue X: %f\n", val);
            entry->hdrInfo.primaries[2][0] = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_BLUE_Y: {
            double val = father.readFloat(len);
            if (val < 0. || val > 1.) // invalid data
            {
                ADM_warning("Blue Y out of range\n");
                break;
            }
            ADM_info("Blue Y: %f\n", val);
            entry->hdrInfo.primaries[2][1] = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_WHITE_X: {
            double val = father.readFloat(len);
            if (val < 0. || val > 1.) // invalid data
            {
                ADM_warning("White point X out of range\n");
                break;
            }
            ADM_info("White point X: %f\n", val);
            entry->hdrInfo.whitePoint[0] = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_WHITE_Y: {
            double val = father.readFloat(len);
            if (val < 0. || val > 1.) // invalid data
            {
                ADM_warning("White point Y out of range\n");
                break;
            }
            ADM_info("White point Y: %f\n", val);
            entry->hdrInfo.whitePoint[1] = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_MAX_LUM: {
            double val = father.readFloat(len);
            if (val < 0.) // invalid data
            {
                ADM_warning("Max. luminance out of range\n");
                break;
            }
            ADM_info("Max. luminance: %f\n", val);
            entry->hdrInfo.maxLuminance = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;
        case MKV_VIDEO_COLOUR_MIN_LUM: {
            double val = father.readFloat(len);
            if (val < 0.) // invalid data
            {
                ADM_warning("Min. luminance out of range\n");
                break;
            }
            ADM_info("Min. luminance: %f\n", val);
            entry->hdrInfo.minLuminance = val;
        }
            entry->colflags |= ADM_COL_FLAG_HDR_INFO_SET;
            break;

        case MKV_DISPLAY_HEIGHT:
            ADM_info("Display Height:%d\n", (int)father.readUnsignedInt(len));
            break;
        case MKV_DISPLAY_WIDTH:
            ADM_info("Display Width:%d\n", (int)father.readUnsignedInt(len));
            break;

        case MKV_AUDIO_CHANNELS:
            entry->chan = father.readUnsignedInt(len);
            break;
        case MKV_TIMECODE_SCALE:
        case MKV_TRACK_TIMECODESCALE: {
            ADM_warning("[Mkv] TimeCodeScale=%" PRIu64 "\n", father.readUnsignedInt(len));
        };
        break; // FIXME

        case MKV_FRAME_DEFAULT_DURATION:
            entry->defaultDuration = father.readUnsignedInt(len) / 1000;
            break; // In us
        case MKV_CODEC_EXTRADATA: {
            if (len > UINT32_MAX)
            {
                ADM_warning("[Mkv] Extradata too large: %" PRIu64 "\n", len);
                father.skip(len);
                break;
            }
            uint8_t *data = new uint8_t[len];
            if (!father.readBin(data, (uint32_t)len))
            {
                delete[] data;
                break;
            }
            entry->extraData = data;
            entry->extraDataLen = (uint32_t)len;
            break;
        }
        case MKV_AUDIO_SETTINGS:
        case MKV_VIDEO_SETTINGS:
        case MKV_VIDEO_COLOUR:
        case MKV_VIDEO_COLOUR_MASTERING_META:
            entryWalk(&father, len, entry);
            break;
        case MKV_LANGUAGE:
        case MKV_LANGUAGE_IETF: {
            if (ietfLanguageTagFound)
                break;
#define LANG_DESC_BUF_LEN 100
            char s[LANG_DESC_BUF_LEN] = {0};
            uint32_t sublen = (len < LANG_DESC_BUF_LEN - 1) ? len : LANG_DESC_BUF_LEN - 1;
            sublen = father.readString(s, sublen);
            if (len >= LANG_DESC_BUF_LEN)
                ADM_warning("Language descriptor too long: %" PRIu64 ", damaged file?\n", len);
            if (len > sublen)
            {
                father.skip(len - sublen); // consume
                ADM_info("Skipping %" PRIu64 " bytes after language descriptor.\n", len - sublen);
            }
            if (!strlen(s))
                strcpy(s, "eng");      // english is default
            if (!strcmp(s, "unknown")) // we were using "unknown", which is not a valid ISO 639 code
            {
                memset(s, 0, LANG_DESC_BUF_LEN);
#undef LANG_DESC_BUF_LEN
                std::string und = ADM_UNKNOWN_LANGUAGE;
                strcpy(s, und.c_str());
                ADM_info("Found 'unknown' as language code, replacing it with '%s'\n", und.c_str());
            }
            else
            {
                ADM_info("Found language  = %s\n", s);
                if (id == MKV_LANGUAGE_IETF)
                {
                    s[2] = 0; // hack, we don't support BCP 47 yet, so we strip it down to ISO-639-1
                    if (!strcmp(s, "un"))
                        break;
                    const ADM_iso639_t *langTable = ADM_getLanguageList();
                    int ix = ADM_getIndexForIso639(s);
                    if (ix < 0 || ix >= ADM_getLanguageListSize())
                        break; // maybe we have got valid ISO-639-2 and could use it
                    ADM_info("Deriving language code from BCP 47: %s --> %s\n", s, langTable[ix].iso639_2);
                    entry->language = langTable[ix].iso639_2;
                    ietfLanguageTagFound = true;
                    break;
                }
            }
            entry->language = s;
        }
        break;
        case MKV_CODEC_ID: {
#define CODEC_ID_BUF_LEN 1024
            char codec[CODEC_ID_BUF_LEN] = {0};
            uint32_t sublen = (len < CODEC_ID_BUF_LEN - 1) ? len : CODEC_ID_BUF_LEN - 1;
            sublen = father.readString(codec, sublen);
            if (len >= CODEC_ID_BUF_LEN)
                ADM_warning("Codec ID too long: %" PRIu64 " bytes, damaged file?\n", len);
            if (len > sublen)
            {
                father.skip(len - sublen); // consume
                ADM_warning("Skipped %" PRIu64 " bytes after codec ID.\n", len - sublen);
            }
            entry->codecId = codec;
            entry->fcc = ADM_mkvCodecToFourcc(codec);
        }
        break;
        default:
            printf("[MKV]not handled %s\n", ss);
            father.skip(len);
        }
    }
    return 1;
} // EOF
