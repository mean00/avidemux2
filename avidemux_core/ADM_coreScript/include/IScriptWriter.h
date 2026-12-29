#ifndef IScriptWriter_h
#define IScriptWriter_h

#include <iostream>
#include <string>

#include "ADM_inttype.h"
#include "audiofilter_normalize_param.h"
#include "ADM_audiodef.h"
#include "audioencoderInternal.h"
#include "ADM_coreVideoFilter.h"

class ADM_videoEncoder6;
class ADM_dynMuxer;
class EditableAudioTrack;

class IScriptWriter
{
public:
    virtual ~IScriptWriter() {}
    virtual void addAudioOutput(int trackIndex, ADM_audioEncoder *encoder, EditableAudioTrack* track) = 0;
    virtual void addSegment(uint32_t videoIndex, uint64_t startTime, uint64_t duration) = 0;
    virtual void addVideoFilter(ADM_vf_plugin *plugin, ADM_VideoFilterElement *element) = 0;
    virtual void appendVideo(const char* path) = 0;
    virtual void clearAudioTracks() = 0;
    virtual void clearSegments() = 0;
    virtual void closeVideo() = 0;
    virtual void connectStream(std::iostream& stream) = 0;
    virtual void disconnectStream() = 0;
    virtual void loadVideo(const char* path) = 0;
    virtual void setAudioGain(int trackIndex, ADM_GAINMode gainMode, int32_t gainValue, int32_t maxLevel) = 0;
    virtual void setAudioMixer(int trackIndex, CHANNEL_CONF mixer) = 0;
    virtual void setAudioResample(int trackIndex, uint32_t resample) = 0;
    virtual void setMarkers(uint64_t markerA, uint64_t markerB) = 0;
    virtual void setMuxer(ADM_dynMuxer *muxer) = 0;
    virtual void setPostProcessing(uint32_t type, uint32_t strength, uint32_t swapUv) = 0;
    virtual void setHDRConfig(uint32_t toneMappingMethod, uint32_t gamutMethod, bool peakDetection, float peakPercentile, float filmStrength, uint32_t quality) = 0;
    virtual void setVideoEncoder(ADM_videoEncoder6* videoEncoder) = 0;
    virtual void stretchAudio(int trackIndex, FILMCONV fps) = 0;
    virtual void stretchAudioCustom(int trackIndex, double tempo, double pitch) = 0;
    virtual void setAudioDrc(int trackIndex, bool active, int normalize, float nFloor, float attTime, float decTime, float ratio, float thresDB) = 0;
    virtual void setAudioEq(int trackIndex, bool active, float lo, float md, float hi, float lmcut, float mhcut) = 0;
    virtual void setAudioChannelGains(int trackIndex, float fL, float fR, float fC, float sL, float sR, float rL, float rR, float rC, float LFE) = 0;
    virtual void setAudioChannelDelays(int trackIndex, int fL, int fR, int fC, int sL, int sR, int rL, int rR, int rC, int LFE) = 0;
    virtual void setAudioChannelRemap(int trackIndex, bool active, int fL, int fR, int fC, int sL, int sR, int rL, int rR, int rC, int LFE) = 0;
    virtual void setAudioShift(int trackIndex, bool active,int32_t shiftMs) = 0;
    virtual void setAudioPoolLanguage(int trackIndex, const char *lang)=0; // ! from pool, not activeAudioTrack
    virtual void addExternalAudioTrack(int trackIndex,const char *file)=0;
    // Text, i.e. subtitles and chapters. The index is the one in the pool.
    virtual void clearTextTracks() {}
    virtual void addTextTrack(int trackIndex) {}
    virtual void setTextLanguage(int trackIndex, const std::string &language) {}
    virtual void setTextTitle(int trackIndex, const std::string &title) {}
    virtual void setTextFlags(int trackIndex, bool isDefault, bool isForced, bool isHearingImpaired) {}
    virtual void setTextShift(int trackIndex, int32_t shiftMs) {}
    virtual void addChapterTrack() {}
    virtual void newTextTrack() {}
    virtual void duplicateTextTrack(int trackIndex) {}
    virtual void addExternalText(const std::string &file, const std::string &encoding, int videoFile) {}
    virtual void setTextSpan(int trackIndex, int file, int span, uint64_t start, uint64_t stop, const std::string &text) {}
    virtual void addTextSpan(int trackIndex, int file, uint64_t start, uint64_t stop, const std::string &text) {}
    virtual void removeTextSpan(int trackIndex, int file, int span) {}
};

#endif
