/**
 *      \file ADM_muxer.h
 *      \brief External interface for muxers
 *      (c) Mean 2008
 *
 */
#ifndef ADM_muxer_H
#define ADM_muxer_H

#include "ADM_coreMuxer6_export.h"
#include "ADM_audioStream.h"
#include "DIA_working.h"
#include "DIA_coreToolkit.h"
#include "DIA_encoding.h"
#include "ADM_bitstream.h"
#include "ADM_textTrack.h"

/**
    \class ADM_videoStream

*/
class ADM_videoStream
{
protected:
            uint32_t width,height,averageFps1000;
            uint32_t timeBaseDen,timeBaseNum;
            uint32_t fourCC;
            bool     isCFR;
            uint64_t videoDelay;
            uint64_t frameIncrement;

            bool     colorInfoPresent;
            uint32_t colorRange;
            uint32_t colorPrimaries;
            uint32_t colorTransferCharacteristic;
            uint32_t colorMatrixCoefficients;
public:
                      ADM_videoStream() {videoDelay=0;colorInfoPresent=false;}
            virtual ~ADM_videoStream() {};
            uint32_t getWidth(void) {return width;}
            uint32_t getHeight(void) {return height;}
            uint32_t getFCC(void) {return fourCC;}
            bool     getIsCfr(void) {return isCFR;}
            uint32_t getAvgFps1000(void) {return averageFps1000;}
            uint64_t getVideoDelay(void) {return videoDelay;}
            uint64_t getFrameIncrement(void) {return frameIncrement;}
            uint32_t getTimeBaseDen(void) {return timeBaseDen;}
            uint32_t getTimeBaseNum(void) {return timeBaseNum;}
virtual     bool     getPacket(ADMBitstream *out)=0;
virtual     bool     getExtraData(uint32_t *extraLen, uint8_t **extraData) {*extraLen=0;*extraData=NULL;return true;};
virtual     bool     providePts(void) {return false;}
virtual     uint64_t getVideoDuration(void) {return 1;}

virtual     bool     getColorInfo(uint32_t *range, uint32_t *prim, uint32_t *transfer, uint32_t *mcoeff)
                     {
                         if(!colorInfoPresent) return false;
                         if(!range || !prim || !transfer || !mcoeff) return false;
                         *range=colorRange; *prim=colorPrimaries; *transfer=colorTransferCharacteristic; *mcoeff=colorMatrixCoefficients;
                         return true;
                     }
virtual     bool     setColorInfo(uint32_t range, uint32_t prim, uint32_t transfer, uint32_t mcoeff)
                     {
                         colorRange=range; colorPrimaries=prim; colorTransferCharacteristic=transfer; colorMatrixCoefficients=mcoeff; colorInfoPresent=true;
                         return true;
                     }
            void     invalidateColorInfo(void) {colorInfoPresent=false;}
};
/**
 *      \class ADM_muxer
 *
 */
class ADM_COREMUXER6_EXPORT ADM_muxer
{
protected:
                ADM_videoStream *vStream;       // Internal copy of the parameters
                ADM_audioStream  **aStreams;
                uint32_t         nbAStreams;
                std::vector<ADM_textTrack> textTracks; // Subtitles and chapters, timed like the output


                uint64_t videoIncrement; // Used/set by initUI
                uint64_t videoDuration;
                DIA_encodingBase *encoding;
                std::string outputFileName;

public:
                          ADM_muxer() {vStream=NULL;aStreams=NULL;nbAStreams=0;encoding=NULL;}
        virtual           ~ADM_muxer() {closeUI();}
        virtual bool      open(const char *filename,   ADM_videoStream *videoStream,
                                uint32_t nbAudioTrack, ADM_audioStream **audioStreams)=0;

                          /// To be called before open(), only with the kinds supported by the muxer
                void      setTextTracks(const std::vector<ADM_textTrack> &tracks) {textTracks=tracks;}
        virtual  bool     supportsTextKind(ADM_textKind kind) {return false;}

        virtual  bool     save(void)=0;
        virtual  bool     close(void)=0; 
        virtual  DIA_encodingBase *getEncoding(void) { return encoding; };
        virtual  void     setOutputFileName(const char * fn) { outputFileName = fn; }
        virtual  bool     initUI(const char *title);
        virtual  bool     createUI(uint64_t duration);
        virtual  bool     updateUI(void);
        virtual  bool     closeUI(void);
        virtual  bool     useGlobalHeader(void) {return false;}
        virtual  bool     preferH264AnnexB(void) {return false;};
        virtual  bool     canDealWithTimeStamps(void) {return true;}; // If yes, muxer can deal with track not starting at 0 + discontinuous

};
#endif

