/***************************************************************************
            \file            muxerFFmpeg
            \brief           Base class for ffmpeg based muxer
                             -------------------

    copyright            : (C) 2009 by mean
    email                : fixounet@free.fr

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
#include "ADM_vidMisc.h"
#include "fourcc.h"
#include "ADM_rgb.h"
#include "ADM_coreMuxerFfmpeg.h"
#include "ADM_textConvert.h"
#include "ADM_muxerUtils.h"
#include "ADM_coreCodecMapping.h"
#include "ADM_audioXiphUtils.h"

extern "C" {
#include "libavformat/url.h"
#include "ADM_audioClock.h"
}

#if 1
#define aprintf(...) {}
#else
#define aprintf printf
#endif
/**
    \fn ffmpuxerSetExtradata
    \brief dupe the extradata if needed
*/
static bool ffmpuxerSetExtradata(AVCodecParameters *params, int size, const uint8_t *data)
{
    if(!size || !data)
    {
        params->extradata=NULL;
        params->extradata_size=0;
        return true;
    }
    uint8_t *copy=(uint8_t *)av_malloc(size + AV_INPUT_BUFFER_PADDING_SIZE);
    memcpy(copy,data,size);
    params->extradata=copy;
    params->extradata_size=size;
    copy += size;
    memset(copy, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    return true;
}

/**
    \fn muxerFFmpeg
*/
muxerFFmpeg::muxerFFmpeg()
{
    fmt=NULL;
    oc=NULL;
    for(int i=0;i<ADM_MAX_AUDIO_STREAM;i++)
        audio_st[i]=NULL;
    video_st=NULL;
    pkt=NULL;
    audioDelay=0;
    initialized=false;
    roundup=0;
    lavfError=0;
}
/**
    \fn closeMuxer
*/
bool muxerFFmpeg::closeMuxer()
{
    int res=0;
    if(oc)
    {
        if(initialized==true)
        {
            if(!addChapters()) ADM_warning("Cannot add chapters.\n");
            res=av_write_trailer(oc);
            if(res<0)
                ADM_warning("Error %d writing trailer.\n",res);
            avio_close(oc->pb);
        }
        avformat_free_context(oc);
        oc=NULL;
    }
    av_packet_free(&pkt);
    for(int i=0;i<ADM_MAX_AUDIO_STREAM;i++)
    {
        audio_st[i]=NULL;
    }
    video_st=NULL;
    text_st.clear();
    return res >= 0;
}
/**
    \fn muxerFFmpeg
*/
muxerFFmpeg::~muxerFFmpeg()
{
        closeMuxer();
}
/**
    \fn setupMuxer
    \brief open and do the base muxer setup
*/
bool muxerFFmpeg::setupMuxer(const char *format,const char *filename)
{
    fmt=av_guess_format(format, NULL, NULL);
    if(!fmt)
    {
            printf("[FF] guess format failed\n");
            return false;
    }
    oc = avformat_alloc_context();
    if (!oc)
    {
        printf("[FF] alloc format context failed\n");
        return false;
    }
    oc->oformat = fmt;
#if defined(__APPLE__)
 #define MAX_LEN 1024
#else
 #define MAX_LEN 4096
#endif
    uint32_t len=strlen(filename);
    if(len>MAX_LEN)
    {
        ADM_error("Filename length %u exceeds limit %u\n",len,MAX_LEN);
        return false;
    }
    char *url=(char *)ADM_alloc(len+8);
    snprintf(url,len+8,"file://%s",filename);
    url[len+7]=0;
    oc->url=url;
//#warning use AV METADATA
    printf("[FF] Muxer opened\n");
    return true;
}
/**
    \fn initVideo
    \brief setup video part of muxer
*/
bool muxerFFmpeg::initVideo(ADM_videoStream *stream)
{
    audioDelay=stream->getVideoDelay();
    printf("[muxerFFmpeg::initVideo] Initial audio delay: %" PRIu64" ms\n",audioDelay/1000);
    video_st = avformat_new_stream(oc, NULL);
    if (!video_st)
    {
        ADM_error("Cannot allocate new stream\n");
        return false;
    }
    if(!pkt)
    {
        pkt = av_packet_alloc();
        if(!pkt)
        {
            ADM_error("Cannot allocate AVPacket\n");
            return false;
        }
    }
    AVCodecParameters *par = video_st->codecpar;
    par->sample_aspect_ratio.num=1;
    par->sample_aspect_ratio.den=1;
    video_st->sample_aspect_ratio=par->sample_aspect_ratio;
    //par->bit_rate=9000*1000;
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->width = stream->getWidth();
    par->height =stream->getHeight();

    {
        uint32_t r,p,t,m;
        if(stream->getColorInfo(&r,&p,&t,&m))
        {
            par->color_range = (AVColorRange) validateColorRange(r);
            par->color_primaries = (AVColorPrimaries) validateColorPrimaries(p);
            par->color_trc = (AVColorTransferCharacteristic) validateColorTrC(t);
            par->color_space = (AVColorSpace) validateColorSpace(m);
        }
    }

    uint32_t videoExtraDataSize=0;
    uint8_t *videoExtraData = NULL;
    stream->getExtraData(&videoExtraDataSize,&videoExtraData);
    printf("[FF] Using %d bytes for video extradata\n",(int)videoExtraDataSize);
    ffmpuxerSetExtradata(par,videoExtraDataSize,videoExtraData);

    uint32_t fcc=stream->getFCC();

    if(isMpeg4Compatible(fcc))
        par->codec_id = AV_CODEC_ID_MPEG4;
    else if(isH264Compatible(fcc))
        par->codec_id = AV_CODEC_ID_H264;
    else if(isH265Compatible(fcc))
        par->codec_id = AV_CODEC_ID_HEVC;
    else if(fourCC::check(fcc, (uint8_t *)"MPEG"))
        par->codec_id = AV_CODEC_ID_MPEG2VIDEO;
    else if(fourCC::check(fcc, (uint8_t *)"mp1v"))
        par->codec_id = AV_CODEC_ID_MPEG1VIDEO;
    else if(isDVCompatible(fcc))
        par->codec_id = AV_CODEC_ID_DVVIDEO;
    else if(fourCC::check(fcc, (uint8_t *)"H263"))
        par->codec_id = AV_CODEC_ID_H263;
    else if(isVP6Compatible(fcc))
        par->codec_id = AV_CODEC_ID_VP6F;
    else if(fourCC::check(fcc, (uint8_t *)"FLV1"))
        par->codec_id = AV_CODEC_ID_FLV1;
    else
    {
        AVCodecID cid = ADM_codecIdFindByFourcc(fourCC::tostring(fcc));
        if(cid == AV_CODEC_ID_NONE)
        {
             printf("[muxerFFmpeg::initVideo] Unknown video codec \"%s\"\n", fourCC::tostring(fcc));
             return false;
        }
        par->codec_id = cid;
        par->codec_tag = fcc;
    }
    if(useGlobalHeader())
    {
        if(videoExtraDataSize)
            ADM_info("Video has extradata and muxer requires global header, assuming it is done so.\n");
        else
            ADM_warning("Video has no extradata, but muxer expects global header.\n");
    }

    lavfError = 0;
    printf("[muxerFFmpeg::initVideo] Video initialized\n");

    return true;
}
/*+
    \fn setChannelLayout
    \brief Set channel layout to default value based on number of channels
*/
static bool setChannelLayout(AVCodecParameters *par, uint16_t nb_channels)
{
    par->ch_layout.order = AV_CHANNEL_ORDER_UNSPEC;

    av_channel_layout_default(&par->ch_layout, nb_channels);

    bool got_layout = par->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC;
    char *desc;
#define INITIAL_SIZE 16
    int len, bufSize = INITIAL_SIZE;
retry:
    desc = new char[bufSize];
    memset(desc, 0, bufSize);
    len = av_channel_layout_describe(&par->ch_layout, desc, bufSize);
    if(len < 1)
        goto cleanup;
    if(len + 1 > bufSize)
    {
        if(bufSize > INITIAL_SIZE)
            goto cleanup;
#undef INITIAL_SIZE
        delete [] desc;
        desc = NULL;
        bufSize = len + 1;
        goto retry;
    }
    desc[len] = 0;
    if(got_layout)
        ADM_info("Using default channel layout \"%s\" for %u channels.\n", desc, nb_channels);
cleanup:
    delete [] desc;
    desc = NULL;
    if(!got_layout)
        ADM_warning("Cannot find a channel layout for %u channels.\n", nb_channels);
    return got_layout;
}
/**
    \fn initAudio
    \brief setup the audio parts if present
*/
bool muxerFFmpeg::initAudio(uint32_t nbAudioTrack,ADM_audioStream **audio)
{
    if(!nbAudioTrack)
    {
        ADM_info("FF: No audio\n");
        return true;
    }
    
    for(int i=0;i<nbAudioTrack;i++)
    {
        uint32_t audioextraSize = 0;
        uint8_t *audioextraData = NULL;

        audio[i]->getExtraData(&audioextraSize,&audioextraData);

        audio_st[i] = avformat_new_stream(oc, NULL);
        if (!audio_st[i])
        {
            ADM_error("Cannot allocate new stream for audio track %d / %u\n", i, nbAudioTrack);
            return false;
        }
        WAVHeader *audioheader = audio[i]->getInfo();
        AVCodecParameters *par = audio_st[i]->codecpar;
        par->frame_size = 1024; //For AAC mainly, sample per frame
        ADM_info("Track %d bitrate: %u kbps\n", i, (audioheader->byterate*8)/1000);
        par->sample_rate = audioheader->frequency;
        setChannelLayout(par, audioheader->channels);
        switch(audioheader->encoding)
        {
            case WAV_OGG_VORBIS:
                par->codec_id = AV_CODEC_ID_VORBIS;
                par->frame_size = 6*256;
                if(!strcmp(fmt->name,"mp4") || !strcmp(fmt->name,"psp")) // Need to translate from adm to xiph
                {
                    int xiphLen=(int)audioextraSize+(audioextraSize/255)+4+5;
                    uint8_t *xiph=new uint8_t[xiphLen+AV_INPUT_BUFFER_PADDING_SIZE];
                    memset(xiph,0,xiphLen+AV_INPUT_BUFFER_PADDING_SIZE);
                    xiphLen=ADMXiph::admExtraData2xiph(audioextraSize,audioextraData,xiph);
                    ffmpuxerSetExtradata(par,xiphLen,xiph);
                    delete [] xiph;
                    xiph=NULL;
                }else
                {
                    ffmpuxerSetExtradata(par,audioextraSize,audioextraData);
                }
                break;
            case WAV_FLAC:
                par->codec_id = AV_CODEC_ID_FLAC;
                // Do we already have the flac header ? FFmpeg will add it..
                // If we have it, skip it
                if(audioextraSize>=8 && audioextraData[0]==0x66 && audioextraData[1]==0x4c &&audioextraData[2]==0x61 && audioextraData[3]==0x43)
                    ffmpuxerSetExtradata(par,audioextraSize-8,audioextraData+8);
                else
                    ffmpuxerSetExtradata(par,audioextraSize,audioextraData);
                break;
            case WAV_DTS:
                par->codec_id = AV_CODEC_ID_DTS;
                break;
            case WAV_OPUS:
                par->codec_id = AV_CODEC_ID_OPUS;
                ffmpuxerSetExtradata(par,audioextraSize,audioextraData);
                break;
            case WAV_EAC3:
                par->codec_id = AV_CODEC_ID_EAC3;
                par->frame_size = 6*256;
                break;
            case WAV_AC3:
                par->codec_id = AV_CODEC_ID_AC3;
                par->frame_size = 6*256;
                break;
            case WAV_MP2:
                par->codec_id = AV_CODEC_ID_MP2;
                par->frame_size = 1152;
                break;
            case WAV_MP3:
//  #warning FIXME : Probe deeper
                par->codec_id = AV_CODEC_ID_MP3;
                par->frame_size = 1152;
                break;
            case WAV_LPCM:
            case WAV_PCM:
                //par->frame_size=4; // One chunk is 10 ms (1/100 of fq)
                par->frame_size = 0; // so does ffmpeg
                par->block_align = audioheader->blockalign;
                {
                    bool bigEndian = audioheader->encoding == WAV_LPCM;
                    switch(audioheader->bitspersample)
                    {
                        case 16: par->codec_id = bigEndian? AV_CODEC_ID_PCM_S16BE : AV_CODEC_ID_PCM_S16LE; break;
                        case 24: par->codec_id = bigEndian? AV_CODEC_ID_PCM_S24BE : AV_CODEC_ID_PCM_S24LE; break;
                        case 32: par->codec_id = bigEndian? AV_CODEC_ID_PCM_S32BE : AV_CODEC_ID_PCM_S32LE; break;
                        case 64: par->codec_id = bigEndian? AV_CODEC_ID_PCM_S64BE : AV_CODEC_ID_PCM_S64LE; break;
                        default: ADM_error("Track %d / %u: unsupported bits per sample value %u for PCM\n", i, nbAudioTrack, audioheader->bitspersample); return false;
                    }
                }
                break;
            case WAV_AAC:
            case WAV_AAC_HE:
                par->codec_id = AV_CODEC_ID_AAC;
                par->frame_size = audio[i]->getSamplesPerPacket();
                ffmpuxerSetExtradata(par,audioextraSize,audioextraData);
                break;
            case WAV_TRUEHD:
                par->codec_id = AV_CODEC_ID_TRUEHD;
                par->frame_size = 40;
                break;
            default:
                ADM_error("Unsupported audio for track %d / %u\n", i, nbAudioTrack);
                return false;
        } // switch(audioheader->encoding)
        par->codec_type = AVMEDIA_TYPE_AUDIO;
        par->bit_rate = audioheader->byterate*8;
        if(useGlobalHeader())
        {
            if(audioextraSize)
                ADM_info("Audio track %d / %u has extradata and muxer requires global header, assuming it is done so.\n", i, nbAudioTrack);
            else
                ADM_warning("Audio track %d / %u has no extradata, but muxer requires global header.\n", i, nbAudioTrack);
        }
        //set language
        const std::string lang = audio[i]->getLanguage();
        if(lang.size())
        {
            AVDictionary *dict = NULL;
            av_dict_set(&dict, "language", lang.c_str(), 0);
            audio_st[i]->metadata = dict;
            ADM_info("Language for track %d is %s\n",i,lang.c_str());
        }
    }
    ADM_info("FF: Audio initialized, %u tracks.\n", nbAudioTrack);
    return true;
}
/**
    \fn addChapters
    \brief FFmpeg writes them together with the header or, if there were none yet, when closing the file.
           The latter is better, the final delay is not known before encoding the first frame.
*/
bool muxerFFmpeg::addChapters(void)
{
    size_t index=0;
    while(index<textTracks.size() && textTracks[index].info.kind!=ADM_TEXT_CHAPTERS) index++;
    if(index==textTracks.size() || !supportsTextKind(ADM_TEXT_CHAPTERS) || oc->nb_chapters) return true;

    const ADM_textTrack &track=textTracks[index];
    const size_t nb=track.spans.size();
    if(!nb) return true;
    oc->chapters=(AVChapter **)av_calloc(nb,sizeof(AVChapter *));
    if(!oc->chapters) return false;
    for(size_t i=0;i<nb;i++)
    {
        AVChapter *chapter=(AVChapter *)av_mallocz(sizeof(AVChapter));
        if(!chapter) return false;
        chapter->id=(int64_t)i+1;
        chapter->time_base.num=1;
        chapter->time_base.den=1000*1000;
        // Encoders with b frames delay everything. There is no need to have a hole at the beginning.
        chapter->start=track.spans[i].start ? track.spans[i].start+audioDelay : 0;
        chapter->end=track.spans[i].stop+audioDelay;
        av_dict_set(&(chapter->metadata),"title",track.spans[i].payload.c_str(),0);
        oc->chapters[oc->nb_chapters++]=chapter;
    }
    ADM_info("FF: %d chapters added.\n",(int)nb);
    return true;
}
/**
    \fn makeChaptersSequential
    \brief Nested chapters often start at the same time, only keep the innermost ones
*/
void muxerFFmpeg::makeChaptersSequential(void)
{
    for(size_t i=0;i<textTracks.size();i++)
    {
        if(textTracks[i].info.kind!=ADM_TEXT_CHAPTERS) continue;
        ListOfTextSpans &spans=textTracks[i].spans;
        size_t keep=0;
        for(size_t k=0;k<spans.size();k++)
        {
            if(k+1<spans.size() && spans[k].stop>spans[k+1].start) spans[k].stop=spans[k+1].start;
            if(spans[k].stop<spans[k].start+1000) continue;
            if(keep!=k) spans[keep]=spans[k];
            keep++;
        }
        spans.resize(keep);
    }
}
/**
    \fn initText
    \brief Create the streams for the subtitles
*/
bool muxerFFmpeg::initText(bool chaptersInHeader)
{
    text_st.clear();
    for(size_t i=0;i<textTracks.size();i++)
    {
        const ADM_textTrack &track=textTracks[i];
        const ADM_textTrackInfo &info=track.info;
        if(!supportsTextKind(info.kind))
        {
            ADM_warning("%s not supported by this muxer, track ignored.\n",ADM_textKindToString(info.kind));
            continue;
        }
        AVCodecID codec=AV_CODEC_ID_NONE;
        switch(info.kind)
        {
            case ADM_TEXT_CHAPTERS:
                if(chaptersInHeader && !addChapters()) return false;
                continue;
            case ADM_TEXT_SRT:    codec=AV_CODEC_ID_SUBRIP;break;
            case ADM_TEXT_ASS:    codec=AV_CODEC_ID_ASS;break;
            case ADM_TEXT_WEBVTT: codec=AV_CODEC_ID_WEBVTT;break;
            case ADM_TEXT_TX3G:   codec=AV_CODEC_ID_MOV_TEXT;break;
            default:
                ADM_assert(0);
                break;
        }
        AVStream *st=avformat_new_stream(oc,NULL);
        if(!st)
        {
            ADM_error("Cannot allocate new stream for text track %d\n",(int)i);
            return false;
        }
        AVCodecParameters *par=st->codecpar;
        par->codec_type=AVMEDIA_TYPE_SUBTITLE;
        par->codec_id=codec;
        std::string header=info.codecHeader;
        if(info.kind==ADM_TEXT_TX3G)
        {
            if(header.empty()) header=ADM_defaultTextHeader(ADM_TEXT_TX3G);
            header[0]=(char)((header[0] & 0x3f)|(info.isForced ? 0x80 : 0)); // display flags, all samples are forced or not
        }
        ffmpuxerSetExtradata(par,(int)header.size(),(const uint8_t *)header.data());
        st->time_base.num=1;
        st->time_base.den=1000;
        if(info.language.size())
            av_dict_set(&(st->metadata),"language",info.language.c_str(),0);
        if(info.title.size())
            av_dict_set(&(st->metadata),"title",info.title.c_str(),0);
        if(info.isDefault) st->disposition|=AV_DISPOSITION_DEFAULT;
        if(info.isForced)  st->disposition|=AV_DISPOSITION_FORCED;
        if(info.isHearingImpaired)
        {
            st->disposition|=AV_DISPOSITION_HEARING_IMPAIRED;
            if(info.kind==ADM_TEXT_TX3G || info.kind==ADM_TEXT_WEBVTT)
                st->disposition|=AV_DISPOSITION_CAPTIONS; // mp4 and webm need this one
        }
        ADM_info("FF: Text track %d is stream %d, %s, language %s, %d spans\n",(int)i,st->index,
                ADM_textKindToString(info.kind),info.language.c_str(),(int)track.spans.size());
        text_st.push_back(muxerTextStream(st,i));
    }
    return true;
}
/**
    \fn writeTextSpan
*/
bool muxerFFmpeg::writeTextSpan(const muxerTextStream &text, const ADM_textSpan &span)
{
    const ADM_textKind kind=textTracks[text.track].info.kind;
    std::string payload=span.payload;
    std::string id,settings;

    if(kind==ADM_TEXT_ASS)
    {
        // ReadOrder must be unique, else players believe they already got that one
        char order[16];
        snprintf(order,sizeof(order),"%d,",(int)text.next);
        payload.insert(0,order);
    }else if(kind==ADM_TEXT_WEBVTT)
    {
        // These two are not part of the text
        size_t eol=payload.find('\n');
        if(eol!=std::string::npos)
        {
            id=payload.substr(0,eol);
            payload.erase(0,eol+1);
        }
        eol=payload.find('\n');
        if(eol!=std::string::npos)
        {
            settings=payload.substr(0,eol);
            payload.erase(0,eol+1);
        }
    }
    if(payload.empty()) return true;

    uint64_t start=rescaleLavPts(span.start+audioDelay,&(text.stream->time_base));
    uint64_t stop=rescaleLavPts(span.stop+audioDelay,&(text.stream->time_base));
    if(stop<=start) return true;

    av_packet_unref(pkt);
    if(id.size())
    {
        uint8_t *side=av_packet_new_side_data(pkt,AV_PKT_DATA_WEBVTT_IDENTIFIER,id.size());
        if(side) memcpy(side,id.data(),id.size());
    }
    if(settings.size())
    {
        uint8_t *side=av_packet_new_side_data(pkt,AV_PKT_DATA_WEBVTT_SETTINGS,settings.size());
        if(side) memcpy(side,settings.data(),settings.size());
    }
    pkt->dts=pkt->pts=start;
    pkt->duration=stop-start;
    pkt->stream_index=text.stream->index;
    pkt->data=(uint8_t *)payload.data();
    pkt->size=(int)payload.size();
    pkt->flags|=AV_PKT_FLAG_KEY;

    int er=av_write_frame(oc,pkt);
    av_packet_unref(pkt);
    if(er<0)
    {
        char str[AV_ERROR_MAX_STRING_SIZE]={0};
        av_make_error_string(str,AV_ERROR_MAX_STRING_SIZE,er);
        ADM_warning("Error %d (%s) writing text at %s\n",er,str,ADM_us2plain(span.start));
        return false;
    }
    return true;
}
/**
    \fn writeText
    \brief Write all spans starting not later than maxDts. Errors are not fatal.
*/
bool muxerFFmpeg::writeText(uint64_t maxDts)
{
    bool r=true;
    for(size_t i=0;i<text_st.size();i++)
    {
        const ListOfTextSpans &spans=textTracks[text_st[i].track].spans;
        const bool tx3g=textTracks[text_st[i].track].info.kind==ADM_TEXT_TX3G;
        for(size_t &next=text_st[i].next;next<spans.size();next++)
        {
            // libavformat ends a tx3g sample with an empty one when it gets something else in between
            const bool adjoining=tx3g && next && spans[next-1].stop==spans[next].start;
            if(!adjoining && maxDts!=ADM_NO_PTS && spans[next].start+audioDelay>maxDts) break;
            if(false==writeTextSpan(text_st[i],spans[next])) r=false;
        }
    }
    return r;
}
#define AUDIO_BUFFER_SIZE 48000*6*sizeof(float)
/**
 * \class MuxAudioPacket
 */
class MuxAudioPacket
{
public:
    MuxAudioPacket() {eof=false;dts=ADM_NO_PTS;present=false;size=0;clock=NULL;}
    ~MuxAudioPacket() 
    {
        if(clock) 
        {
            delete clock;
            clock=NULL;
        }
    }
    uint8_t     buffer[AUDIO_BUFFER_SIZE];
    uint32_t    size;
    bool        eof;
    bool        present;
    uint64_t    dts;
    uint32_t    samples;
    audioClock  *clock;
};

/**
    \fn saveLoop
*/
bool muxerFFmpeg::saveLoop(const char *title)
{
    printf("[FF] Saving\n");
    ADM_assert(pkt);
    uint32_t bufSize=vStream->getWidth()*vStream->getHeight()*3;
    uint8_t *buffer=new uint8_t[bufSize];
    uint64_t rawDts;
    uint64_t lastVideoDts=0;
    uint64_t lastVideoDtsLav=0;
    uint64_t videoIncrement;
    bool ret=true;
    uint32_t written=0;
    bool result=true;
    bool gotVideoPacket=true;
    int missingPts=0;
    
    float f=(float)vStream->getAvgFps1000();
    f=1000./f;
    f*=1000000;
    videoIncrement=(uint64_t)f;



    ADM_info("avg fps=%u\n",vStream->getAvgFps1000());
    uint64_t videoDuration=vStream->getVideoDuration();

    initUI(QT_TRANSLATE_NOOP("adm","Saving"));
    encoding->setContainer(getContainerName());
    MuxAudioPacket *audioPackets=new MuxAudioPacket[nbAStreams];
    for(int i=0;i<nbAStreams;i++) // ugly...
        audioPackets[i].clock=new audioClock(aStreams[i]->getInfo()->frequency);
    ADMBitstream out(bufSize);
    out.data=buffer;

    while(gotVideoPacket)
    {
        gotVideoPacket=vStream->getPacket(&out);
        uint64_t maxAudioDts;
        if(gotVideoPacket)
        {
            encoding->refresh();
            if(!encoding->isAlive())
            {
                result=false;
                break;
            }
            int64_t xpts=(int64_t)out.pts;
            int64_t xdts=(int64_t)out.dts;
            if(out.pts==ADM_NO_PTS) xpts=-1;
            if(out.dts==ADM_NO_PTS) xdts=-1;
            aprintf("[FF:V] Pts: %" PRId64" DTS:%" PRId64" ms\n",xpts/1000,xdts/1000);

            aprintf("[FF:V] LastDts:%08" PRIu64" Dts:%08" PRIu64" (%04" PRIu64") Delta : %" PRIu64"\n",
                lastVideoDts,out.dts,out.dts/1000000,out.dts-lastVideoDts);
            rawDts=out.dts;
            if(rawDts==ADM_NO_PTS)
            {
                ADM_warning("No DTS information for frame %" PRIu32"\n",written);
                lastVideoDts+=videoIncrement;
            }else if(lastVideoDts && rawDts<lastVideoDts)
            {
                ADM_warning("Duplicated or going back DTS for frame %" PRIu32"\n",written);
                out.dts=lastVideoDts;
            }else
            {
                lastVideoDts=out.dts;
            }
            maxAudioDts=lastVideoDts+audioDelay;
        }else
        {
            maxAudioDts=videoDuration;
        }

        if(written)
        {
            // Now send audio until they all have DTS > lastVideoDts
            for(int audio=0;audio<nbAStreams;audio++)
            {
                MuxAudioPacket *audioTrack=&(audioPackets[audio]);
                ADM_audioStream*a=aStreams[audio];
                WAVHeader *info=a->getInfo();
                if(!info) // no more track
                    continue;

                while(1)
                {
                    if(audioTrack->eof==true) break; // no more packet for this track
                    if(audioTrack->present==false)
                    {
                        if(false==a->getPacket(audioTrack->buffer,
                                            &(audioTrack->size),
                                            AUDIO_BUFFER_SIZE,
                                            &(audioTrack->samples),
                                            &(audioTrack->dts)))
                        {
                            audioTrack->eof=true;
                            ADM_info("No more audio packets for audio track %d\n",audio);
                            break;
                        }
                       // printf("Track %d , new audio packet DTS=%"PRId64" size=%"PRIu32"\n",audioTrack->dts,audioTrack->size);
                        audioTrack->present=true;
                        // Delay audio by the delay induce by encoder
                        if(audioTrack->dts!=ADM_NO_PTS) audioTrack->dts+=audioDelay;
                    }
                    if(audioTrack->dts!=ADM_NO_PTS)
                    {
                        //printf("Audio PTS:%"PRId64", limit=%"PRId64"\n",audioTrack->dts,lastVideoDts+videoIncrement);
                        if(audioTrack->dts>maxAudioDts) break; // This packet is in the future
                    }
                    // Write...
                    uint64_t rescaledDts;
                    rescaledDts=audioTrack->dts;
                    if(rescaledDts==ADM_NO_PTS)
                        rescaledDts=audioTrack->clock->getTimeUs(); // we assume the 1st one has a PTS/DTS..., can we ?
                    else
                        audioTrack->clock->setTimeUs(rescaledDts);
                    audioTrack->clock->advanceBySample(audioTrack->samples);
                    encoding->pushAudioFrame(audioTrack->size);
                    muxerRescaleAudioTime(audio,&rescaledDts,a->getInfo()->frequency);
                   //printf("[FF] A: Video frame  %d, audio Dts :%"PRIu64" size :%"PRIu32" nbSample : %"PRIu32" rescaled:%"PRIu64"\n",
                     //               written,audioTrack->dts,audioTrack->size,audioTrack->samples,rescaledDts);
                    av_packet_unref(pkt);

                    pkt->dts = rescaledDts;
                    pkt->pts = rescaledDts;
                    pkt->stream_index = 1+audio;
                    pkt->data = audioTrack->buffer;
                    pkt->size = audioTrack->size;
                    pkt->flags |= AV_PKT_FLAG_KEY; // Assume all audio are keyframe, which is slightly wrong

                    lavfError = av_write_frame(oc,pkt);

                    audioTrack->present=false; // consumed
                    if(lavfError)
                    {
                        ret = false;
                        if(lavfError < 0)
                        {
                            char er[AV_ERROR_MAX_STRING_SIZE]={0};
                            av_make_error_string(er, AV_ERROR_MAX_STRING_SIZE, lavfError);
                            printf("[muxerFFmpeg::saveLoop] Error %d (%s) writing audio packet\n",lavfError,er);
                        }
                        lavfError = 0; // errors from writing audio packets are nonfatal
                        break;
                    }
                   // printf("[FF] A:%"PRIu32" ms vs V: %"PRIu32" ms\n",(uint32_t)audioTrack->dts/1000,(uint32_t)(lastVideoDts+videoIncrement)/1000);
                }
            }
            // Same for text, all that is left is written after the last frame
            writeText(gotVideoPacket ? maxAudioDts : ADM_NO_PTS);
        }

        if(!gotVideoPacket) break;

        ret = true; // ignore possible errors from writing audio packets
        if(out.pts==ADM_NO_PTS)
        {
            ADM_warning("No PTS information for frame %" PRIu32"\n",written);
            missingPts++;
            out.pts=lastVideoDts;
        }
        if(out.pts<lastVideoDts)
        {
            ADM_warning("Bumping PTS to keep PTS >= DTS for frame %" PRIu32"\n",written);
            out.pts=lastVideoDts;
        }

        encoding->pushVideoFrame(out.len,out.out_quantizer,lastVideoDts);
        muxerRescaleVideoTimeDts(&(out.dts),lastVideoDts);
        if(!roundup && lastVideoDtsLav && out.dts==lastVideoDtsLav)
        {
            ADM_warning("Bumping lav DTS to avoid collision for frame %" PRIu32"\n",written);
            out.dts++;
        }
        lastVideoDtsLav=out.dts;
        muxerRescaleVideoTime(&(out.pts));
        if(out.dts>out.pts)
        {
            ADM_warning("Bumping lav PTS to keep PTS >= DTS for frame %" PRIu32"\n",written);
            out.pts=out.dts;
        }
        aprintf("[FF:V] RawDts:%lu Scaled Dts:%lu\n",rawDts,out.dts);
        aprintf("[FF:V] Rescaled: Len : %d flags:%x Pts:%" PRIu64" Dts:%" PRIu64"\n",out.len,out.flags,out.pts,out.dts);

        av_packet_unref(pkt);
        pkt->dts = out.dts;
        if(vStream->providePts()==true)
        {
            pkt->pts = out.pts;
        }else
        {
            pkt->pts = pkt->dts;
        }
        pkt->stream_index = 0;
        pkt->data = buffer;
        pkt->size = out.len;
        if(out.flags & 0x10) // FIXME AVI_KEY_FRAME
            pkt->flags |= AV_PKT_FLAG_KEY;

        lavfError = av_write_frame(oc,pkt);

        aprintf("[FF]Frame:%u, DTS=%08lu PTS=%08lu\n",written,out.dts,out.pts);
        if(lavfError)
        {
            ret = false;
            if(lavfError < 0)
            {
                char er[AV_ERROR_MAX_STRING_SIZE]={0};
                av_make_error_string(er, AV_ERROR_MAX_STRING_SIZE, lavfError);
                printf("[muxerFFmpeg::saveLoop] Error %d (%s) writing video packet\n",lavfError,er);
            }
            break;
        }
        if(!written)
        {
            audioDelay=vStream->getVideoDelay();
            printf("[muxerFFmpeg::saveLoop] Final audio delay: %" PRIu64" ms\n",audioDelay/1000);
        }
        written++;
    }
    delete [] buffer;
    if(false==ret)
    {
        char msg[512 + AV_ERROR_MAX_STRING_SIZE];
        snprintf(msg,512,QT_TRANSLATE_NOOP("adm",
            "The saved video is incomplete. "
            "The error occured at %s (%d\%). "
            "This may happen as result of invalid time stamps in the video."),
            ADM_us2plain(lastVideoDts),
            (int)(lastVideoDts*100/videoDuration));
        if(lavfError < 0)
        { // TODO: Replace hardcoded guess above with a more sensible solution.
            char *s = msg;
            s += strlen(msg);
            int left = 512 - strlen(msg);
            left += AV_ERROR_MAX_STRING_SIZE;
            char er[AV_ERROR_MAX_STRING_SIZE]={0};
            av_make_error_string(er, AV_ERROR_MAX_STRING_SIZE, lavfError);
            snprintf(s,left,"\n\nError %d (\"%s\")",lavfError,er);
        }
        GUI_Error_HIG(QT_TRANSLATE_NOOP("adm","Too short"),msg);
        result=false;
    }
    ADM_info("[FF] Wrote %d frames, nb audio streams %d\n",written,nbAStreams);
    ADM_info("[FF] Found %d missing PTS / %d total frames\n",missingPts,written);
    delete [] audioPackets;
    audioPackets=NULL;
    return result;
}
// EOF
