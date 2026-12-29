#include <algorithm>
#include "ADM_assert.h"
#include "ADM_edScriptGenerator.h"
#include "ADM_videoFilters.h"
#include "ADM_videoFilterApi.h"
#include "ADM_edAudioTrackExternal.h"
#include "audioEncoderApi.h"
#include "GUI_ui.h"
#include "ADM_muxerProto.h"
#include "ADM_coreVideoFilterFunc.h"
/**
 * 
 * @param editor
 * @param scriptWriter
 */
ADM_ScriptGenerator::ADM_ScriptGenerator(IEditor *editor, IScriptWriter* scriptWriter)
{
	this->_editor = editor;
	this->_scriptWriter = scriptWriter;
}
/**
 * 
 * @param stream
 * @param type
 */
void ADM_ScriptGenerator::generateScript(std::iostream& stream,const GeneratorType &type)
{
    if (!this->_editor->getNbSegment() && type==GENERATE_ALL)
	{
        return;
	}
    init(stream);	
	this->_scriptWriter->closeVideo();
    if(type==GENERATE_ALL)
    {
        printf("Scripting video streams\n");

        for (uint32_t i = 0; i < this->_editor->getVideoCount(); i++)
        {
            const char *nm = ADM_cleanupPath(this->_editor->getRefVideo(i)->_aviheader->getMyName());

            if (i)
            {
                this->_scriptWriter->appendVideo(nm);
            }
            else
            {
                this->_scriptWriter->loadVideo(nm);
            }

            ADM_dealloc(nm);
        }

        printf("Scripting segments\n");

        this->_scriptWriter->clearSegments();

        for (uint32_t i = 0; i < this->_editor->getNbSegment(); i++)
        {
            _SEGMENT *seg = this->_editor->getSegment(i);

            this->_scriptWriter->addSegment(seg->_reference, seg->_refStartTimeUs, seg->_durationUs);
        }

        // Markers
        printf("Scripting markers\n");
        this->_scriptWriter->setMarkers(this->_editor->getMarkerAPts(), this->_editor->getMarkerBPts());

        // postproc
        printf("Scripting post-processing\n");

        uint32_t pptype, ppstrength;
        bool ppswap;

        this->_editor->getPostProc(&pptype, &ppstrength, &ppswap);

        if (pptype || ppstrength || ppswap)
        {
            this->_scriptWriter->setPostProcessing(pptype, ppstrength, ppswap);
        }
        
        // HDR config
        printf("Scripting HDR tone mapping config\n");
        uint32_t toneMappingMethod,gamutMethod,quality;
        bool peakDetection;
        float peakPercentile, filmStrength;
        if(this->_editor->getHDRConfig(&toneMappingMethod, &gamutMethod, &peakDetection, &peakPercentile, &filmStrength, &quality))
            this->_scriptWriter->setHDRConfig(toneMappingMethod, gamutMethod, peakDetection, peakPercentile, filmStrength, quality);
        else
            printf("No HDR tone mapping config available, skipping.\n");

        // Video codec
    }
    printf("Scripting video encoder\n");
    this->_scriptWriter->setVideoEncoder(this->_editor->getCurrentVideoEncoder());
    if(type==GENERATE_ALL)
    {
        // Video filters....        
        printf("Scripting video filters\n");
        saveVideoFilters();
  

        printf("Scripting audio tracks\n");

        this->_scriptWriter->clearAudioTracks();
        ActiveAudioTracks* activeAudioTracks = this->_editor->getPoolOfActiveAudioTrack();
        // Add external audio tracks to pool if needed
        // and set language 
        PoolOfAudioTracks *pool= this->_editor->getPoolOfAudioTrack();
        for (int i = 0; i < pool->size(); i++)
        {

            if(pool->at(i)->getTrackType()==ADM_EDAUDIO_EXTERNAL)
            {
                 const char *audnm = ADM_cleanupPath(pool->at(i)->castToExternal()->getMyName().c_str());
                 this->_scriptWriter->addExternalAudioTrack(i, audnm);
                 ADM_dealloc(audnm);
            }
            const std::string lang=pool->at(i)->getLanguage();            
            this->_scriptWriter->setAudioPoolLanguage(i, lang.c_str());
        }

        // Active Audio now
        for (int i = 0; i < activeAudioTracks->size(); i++)
        {
            EditableAudioTrack* track = this->_editor->getEditableAudioTrackAt(i);
            this->_scriptWriter->addAudioOutput(i,ListOfAudioEncoder[track->encoderIndex],track);
            // Mixer
            CHANNEL_CONF channel = track->audioEncodingConfig.audioFilterGetMixer();

            if (channel != CHANNEL_INVALID)
            {
                    this->_scriptWriter->setAudioMixer(i, channel);
            }

            // Resample
            uint32_t x = track->audioEncodingConfig.audioFilterGetResample();

            if (x)
            {
                    this->_scriptWriter->setAudioResample(i, track->audioEncodingConfig.audioFilterGetResample());
            }
            bool drcActive;
            int drcNormalize;
            float drcNFloor, drcAttTime, drcDecTime, drcRatio, drcThresDB;
            track->audioEncodingConfig.audioFilterGetDrcConfig(&drcActive, &drcNormalize, &drcNFloor, &drcAttTime, &drcDecTime, &drcRatio, &drcThresDB);
            this->_scriptWriter->setAudioDrc(i, drcActive, drcNormalize, drcNFloor, drcAttTime, drcDecTime, drcRatio, drcThresDB);
            
            bool eqActive;
            float eqLo, eqMd, eqHi, eqLmcut, eqMhcut;
            track->audioEncodingConfig.audioFilterGetEqConfig(&eqActive, &eqLo, &eqMd, &eqHi, &eqLmcut, &eqMhcut);
            this->_scriptWriter->setAudioEq(i, eqActive, eqLo, eqMd, eqHi, eqLmcut, eqMhcut);

            float chf[9];
            track->audioEncodingConfig.audioFilterGetChannelGains(chf+0, chf+1, chf+2, chf+3, chf+4, chf+5, chf+6, chf+7, chf+8);
            this->_scriptWriter->setAudioChannelGains(i, chf[0], chf[1], chf[2], chf[3], chf[4], chf[5], chf[6], chf[7], chf[8]);

            int chint[9];
            track->audioEncodingConfig.audioFilterGetChannelDelays(chint+0, chint+1, chint+2, chint+3, chint+4, chint+5, chint+6, chint+7, chint+8);
            this->_scriptWriter->setAudioChannelDelays(i, chint[0], chint[1], chint[2], chint[3], chint[4], chint[5], chint[6], chint[7], chint[8]);

            bool remapActive;
            track->audioEncodingConfig.audioFilterGetChannelRemap(&remapActive, chint+0, chint+1, chint+2, chint+3, chint+4, chint+5, chint+6, chint+7, chint+8);
            this->_scriptWriter->setAudioChannelRemap(i, remapActive, chint[0], chint[1], chint[2], chint[3], chint[4], chint[5], chint[6], chint[7], chint[8]);
            
            bool shiftEnabled=false;
            int32_t shiftValue=0;
            track->audioEncodingConfig.audioFilterGetShift(&shiftEnabled,&shiftValue);
            this->_scriptWriter->setAudioShift(i,shiftEnabled,shiftValue);
                    // Change fps?
                    FILMCONV fps = track->audioEncodingConfig.audioFilterGetFrameRate();

                    if (fps == FILMCONV_PAL2FILM || fps == FILMCONV_FILM2PAL)
                    {
                            this->_scriptWriter->stretchAudio(i, fps);
                    }
                    if (fps == FILMCONV_CUSTOM)
                    {
                        double tempo, pitch;
                        if (!track->audioEncodingConfig.audioFilterGetCustomFrameRate(&tempo, &pitch))
                        {
                            tempo = pitch = 1.0;
                        }
                        this->_scriptWriter->stretchAudioCustom(i, tempo, pitch);
                    }

                    // --------- Normalize ----------------
            ADM_GAINMode mode;
            int32_t gain, maxlevel;

            track->audioEncodingConfig.audioFilterGetNormalize(&mode, &gain, &maxlevel);

            if (mode != ADM_NO_GAIN)
            {
                            this->_scriptWriter->setAudioGain(i, mode, gain, maxlevel);
            }
        }
    }
    if(type==GENERATE_ALL)
        saveTextTracks();
	// -------- Muxer -----------------------
	printf("Scripting muxer\n");
	this->_scriptWriter->setMuxer(this->_editor->getCurrentMuxer());
	end();
}
/**
 * \fn saveVideoFilters
 * @param stream
 */
bool ADM_ScriptGenerator::saveVideoFilters()
{
    int nbFilter = ADM_vf_getSize();

    for (int i = 0; i < nbFilter; i++)
    {
		ADM_VideoFilterElement *element = &ADM_VideoFilters[i];
		if(!element->enabled) continue;
		this->_scriptWriter->addVideoFilter(ADM_vf_getPluginFromTag(element->tag), element);
    }
    return true;
}
/**
 * \fn saveTextTracks
 * \brief Subtitles and chapters, only what differs from the source files
 */
void ADM_ScriptGenerator::saveTextTracks()
{
    const uint32_t nb = _editor->getNbTextTracks();
    if (!nb) return;
    printf("Scripting text tracks\n");
    // The script has the tracks of all video files first
    int target = 0;
    std::vector<int> indices(nb, 0);
    for (int added = 0; added < 2; added++)
    {
        for (uint32_t i = 0; i < nb; i++)
        {
            const ADM_edTextTrack *track = _editor->getTextTrack(i);
            if (track->added != !!added) continue;
            if (track->duplicateOf >= 0) _scriptWriter->duplicateTextTrack(indices[track->duplicateOf]);
            else if (added && !track->externalFile.empty())
                _scriptWriter->addExternalText(track->externalFile, track->encoding,
                                               track->isTimeline() ? -1 : (int)track->externalRef);
            else if (added && track->isChapters()) _scriptWriter->addChapterTrack();
            else if (added) _scriptWriter->newTextTrack();
            indices[i] = target++;
        }
    }
    _scriptWriter->clearTextTracks();
    for (uint32_t i = 0; i < nb; i++)
    {
        const ADM_edTextTrack *track = _editor->getTextTrack(i);
        const ADM_textTrackInfo &info = track->info;
        const ADM_textTrackInfo &original = track->original;
        const int index = indices[i];
        if (info.language != original.language)
            _scriptWriter->setTextLanguage(index, info.language);
        if (info.title != original.title)
            _scriptWriter->setTextTitle(index, info.title);
        if (info.isDefault != original.isDefault || info.isForced != original.isForced ||
            info.isHearingImpaired != original.isHearingImpaired)
            _scriptWriter->setTextFlags(index, info.isDefault, info.isForced, info.isHearingImpaired);
        if (track->shiftMs)
            _scriptWriter->setTextShift(index, track->shiftMs);
        for (uint32_t file = 0; file < _editor->getVideoCount(); file++)
            saveTextSpans(i, index, file);
        if (track->isTimeline())
            saveTextSpans(i, index, -1);
        if (track->active)
            _scriptWriter->addTextTrack(index);
    }
}
/**
 * \fn saveTextSpans
 * \brief Only write the spans changed by the user
 * @param file -1 stands for the edited video, same as ADM_TEXT_TIMELINE
 */
void ADM_ScriptGenerator::saveTextSpans(int track, int scriptTrack, int file)
{
    const TextTrackRef edited = _editor->getTextOfFile(track, file);
    const TextTrackRef original = _editor->getOriginalTextOfFile(track, file);
    if (edited == original) return;

    const bool binary = _editor->getTextTrack(track)->info.kind == ADM_TEXT_TX3G;
    const size_t nbOriginal = original ? original->spans.size() : 0;
    std::vector<bool> found(nbOriginal, false);
    std::vector<const ADM_textSpan *> added;
    for (size_t i = 0; edited && i < edited->spans.size(); i++)
    {
        const ADM_textSpan &span = edited->spans[i];
        if (span.order >= nbOriginal)
        {
            added.push_back(&span);
            continue;
        }
        found[span.order] = true;
        const ADM_textSpan &before = original->spans[span.order];
        if (span.start != before.start || span.stop != before.stop || span.payload != before.payload)
            _scriptWriter->setTextSpan(scriptTrack, file, span.order, span.start, span.stop,
                                       binary ? ADM_textToHex(span.payload) : span.payload);
    }
    for (size_t i = 0; i < nbOriginal; i++)
    {
        if (!found[i])
            _scriptWriter->removeTextSpan(scriptTrack, file, (int)i);
    }
    // Same order as before, so that spans starting at the same time stay as they are
    std::sort(added.begin(), added.end(),
              [](const ADM_textSpan *a, const ADM_textSpan *b) { return a->order < b->order; });
    for (size_t i = 0; i < added.size(); i++)
        _scriptWriter->addTextSpan(scriptTrack, file, added[i]->start, added[i]->stop,
                                   binary ? ADM_textToHex(added[i]->payload) : added[i]->payload);
}
/**
 * \fn init
 * @param stream
 */
bool ADM_ScriptGenerator::init(std::iostream& stream)
{
  this->_scriptWriter->connectStream(stream);
  return true;
}
/**
 * \fn end
 * @return 
 */
bool ADM_ScriptGenerator::end()
{
        this->_scriptWriter->disconnectStream();
        return true;
}
