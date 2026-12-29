/***************************************************************************
            \file            ADM_coreMuxerFfmpeg.h
            \brief           Base class for ffmpeg based muxers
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
#ifndef ADM_COREMUXERFFMPEG_H
#define ADM_COREMUXERFFMPEG_H

#include "ADM_coreMuxer6_export.h"
#include "fourcc.h"
#include "ADM_muxer.h"
#include "ADM_muxerUtils.h"

extern "C"
{
    #include "libavutil/avutil.h"
    #include "libavutil/display.h"
    #include "libavformat/avformat.h"
};
#define ADM_MAX_AUDIO_STREAM 10
/**
    \class muxerTextStream
    \brief Subtitle track being written
*/
class muxerTextStream
{
public:
        AVStream *stream;
        size_t   track; // Index in textTracks
        size_t   next;  // Next span to write
        muxerTextStream(AVStream *s, size_t t) : stream(s),track(t),next(0) {}
};
/**
    \class muxerFFmpeg
*/
class ADM_COREMUXER6_EXPORT muxerFFmpeg : public ADM_muxer
{
protected:
        virtual bool muxerRescaleVideoTime(uint64_t *time)
        {
             AVRational *scale=&(video_st->time_base);
            *time=rescaleLavPts(*time,scale);
            // round up / down to the nearest to my timebase
            if(roundup)
            {
                *time=(*time+roundup/2)/(roundup);
                *time=*time*roundup;
            }
            return true;
        }
        virtual bool muxerRescaleAudioTime(int trk,uint64_t *time,uint32_t fq)
        {       
             AVRational *scale=&(audio_st[trk]->time_base);
            *time=rescaleLavPts(*time,scale);
            return true;
        }
        // On case the muxer does not accept ADM_NO_PTS we can use computedDts
        // The default is use ADM_NO_PTS
        virtual bool muxerRescaleVideoTimeDts(uint64_t *time,uint64_t computedDts)
        {
            return muxerRescaleVideoTime(time);
        }
        uint64_t audioDelay; // since video decoder can cause a delay, we have to delay also all audio tracks
                             // by this value. It will be 0 for copy or 0 bframe codec.
protected:
        bool saveLoop(const char *title);
        bool writeText(uint64_t maxDts);
        bool writeTextSpan(const muxerTextStream &text, const ADM_textSpan &span);
protected:
        const AVOutputFormat *fmt;
        AVFormatContext *oc;
        AVStream *audio_st[ADM_MAX_AUDIO_STREAM];
        AVStream *video_st;
        std::vector<muxerTextStream> text_st; // Come after the audio streams, chapters are not in there
        AVPacket *pkt;
        int roundup;
        int lavfError;
        double audio_pts, video_pts;

        bool closeMuxer(void);
        bool setupMuxer(const char *format,const char *filename);
        bool initVideo(ADM_videoStream *stream);
        bool initAudio(uint32_t nbAudioTrack,ADM_audioStream **audio);
        /// Create subtitle streams, to be called after initAudio
        /// Chapters are written at the end, set chaptersInHeader if the container is not able to do that
        bool initText(bool chaptersInHeader=false);
        bool addChapters(void);
        /// Chapters must not overlap in some containers
        void makeChaptersSequential(void);
        bool initialized;
  virtual   const char *getContainerName(void)=0;
public:
                muxerFFmpeg();
        virtual ~muxerFFmpeg();

};

#endif
