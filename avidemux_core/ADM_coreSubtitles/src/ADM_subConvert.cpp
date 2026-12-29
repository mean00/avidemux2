/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
/*
  Initial port from MPlayer by Moonz
  Mplayer version is Copyright (C) 2006 Evgeniy Stepanov <eugeni.stepanov@gmail.com>

*/


#include "ADM_default.h"
#include "ADM_coreSubtitles.h"
#include "ADM_vidMisc.h"
namespace ADM_sub
{


static const char *ADMus2Time(uint64_t ams)
{
static char buffer[256];
uint32_t ms=(uint32_t)(ams/1000);
    uint32_t hh,mm,ss,mms;
    if(ams==ADM_NO_PTS)
        sprintf(buffer,"xx:xx:xx.xx");
    else    
    {
        ms+=5;
        ms2time(ms,&hh,&mm,&ss,&mms);
        mms/=10;
        sprintf(buffer,"%01" PRIu32":%02" PRIu32":%02" PRIu32".%02" PRIu32,hh,mm,ss,mms);
    }
    return buffer;

}

#ifndef DIR_SEP
# ifdef WIN32
#   define DIR_SEP '\\'
#   define DEFAULT_FONT_DIR "c:"
# else
#   define DIR_SEP '/'
#   define DEFAULT_FONT_DIR "/usr/share/fonts/truetype/"
# endif
#endif
//*****************



/**
 * \fn srt2ssa
 * @param in
 * @param out
 * @return 
 * 
 *  Dialogue: 0,0:41:49.86,0:41:56.95,Default,,0000,0000,0000,,Transcript : www.ydy.com/bbs | Benj!\nResynchro : Benj!.
 * 
 */
bool srt2ssa(subtitleTextEntry &in,subtitleTextEntry &out)
{
    out.texts.clear();
    int m=in.texts.size();
    if(m)
    {
        std::string line("Dialogue: 0,");
        line+=ADMus2Time(in.start);
        line+=",";
        line+=ADMus2Time(in.stop);
        line+=",Default,,0000,0000,0000,,";
        line+=in.texts[0];
        for(int i=1;i<m;i++)
        {
            line+="\\N";
            line+=in.texts[i];
        }
        out.texts.push_back(line);
    }
    out.start=in.start;
    out.stop=in.stop;
    return true;
}

} // namespace

