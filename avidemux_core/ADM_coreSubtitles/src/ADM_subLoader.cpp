/**
 * \author mean fixounet@free.fr
 * 
 * \brief loader for .srt format
 * 7
 * 00:00:25,400 --> 00:00:30,800
 * La prison m'a permis de rencontrer beaucoup de personnes
 * 
 * @param in
 * @param string
 * @return 
 */
/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include "ADM_default.h"
#include "ADM_coreSubtitles.h"

#define HOLD_ON_TIMER (3*1000*1000LL)

namespace ADM_sub
{

typedef enum
{
    STATE_IDLE=0,
    STATE_LINENO,
    STATE_TIMING,
    STATE_DATA
}SRT_STATE;

/**
 * \fn splitSrtTiming
 * @param start
 * @param end
 * @param str
 * @return 
 *                                                                                                                                                                      
 * 00:00:43,800 --> 00:00:48,000

 */
static uint64_t split2us(const int h2,const int m2,const int s2,const int ms2)
{
    uint64_t r=h2;
    r=(r*60)+m2;
    r=(r*60)+s2;
    r=(r*1000)+ms2;
    r=r*1000;
    return r;
}
/**
 * \fn splitSrtTiming
 * @param str
 * @param start
 * @param end
 * @return 
 */
static bool splitSrtTiming(const char *str,uint64_t &start,uint64_t &end )
{
    int h1,h2,m1,m2,s1,s2,ms1,ms2;
    int n=sscanf(str,"%d:%d:%d,%d --> %d:%d:%d,%d",&h1,&m1,&s1,&ms1,&h2,&m2,&s2,&ms2);
    if(n!=8)
    {
        n=sscanf(str,"%d:%d:%d.%d --> %d:%d:%d.%d",&h1,&m1,&s1,&ms1,&h2,&m2,&s2,&ms2);
        if(n==8)
            ADM_warning("Wrong decimal separator in .srt file, should be comma, not period.\n");
        else
            return false;
    }
    start=split2us(h1,m1,s1,ms1);
    end=split2us(h2,m2,s2,ms2);
    return true;
}


/**
 *      \fn updateTiming // unused
 *      \brief srt does not provide 'end display' timeing information, make a guess
 */
#if 0
static bool updateSrtTiming(ListOfSubtitleLines &lines)
{
    int n=lines.size();
    for(int i=0;i<n-1;i++)
    {
        subtitleTextEntry &current=lines.at(i);
        subtitleTextEntry &next=lines.at(i+1);
        uint64_t limit=current.stop;        
        if(limit+10000>=next.start) limit=next.start-10000;
        lines.at(i).stop=limit;
    }
    if(n)
        lines[n-1].stop=lines[n-1].start+HOLD_ON_TIMER;
    return true;
}
#endif
/**
 * \fn readWholeFile
 * \brief Read the complete file into a string, return false if it cannot be read
 */
static bool readWholeFile(const char *file, std::string &content)
{
    FILE *fd=ADM_fopen(file,"rb");
    if(!fd)
    {
        ADM_warning("Cannot open subtitle %s\n",file);
        return false;
    }
    content.clear();
    char chunk[4096];
    size_t n;
    while((n=fread(chunk,1,sizeof(chunk),fd))>0)
        content.append(chunk,n);
    bool r=!ferror(fd);
    fclose(fd);
    if(!r)
        ADM_warning("Error reading subtitle %s\n",file);
    return r;
}
/**
 * \fn nextLine
 * \brief Get the line starting at pos without its CR/LF and advance pos, return false at the end
 */
static bool nextLine(const std::string &content, size_t &pos, std::string &line)
{
    if(pos>=content.size()) return false;
    size_t eol=content.find('\n',pos);
    size_t next=content.size();
    if(eol==std::string::npos)
        eol=next;
    else
        next=eol+1;
    while(eol>pos && content[eol-1]=='\r') eol--;
    line.assign(content,pos,eol-pos);
    pos=next;
    return true;
}
/**
 * \fn loadSrt
 * @param file
 * @param lines
 * @return 
 */
bool loadSrt(const char *file,ListOfSubtitleLines &lines)
{
    std::string content;
    if(!readWholeFile(file,content))
        return false;

    SRT_STATE state=STATE_LINENO;
    subtitleTextEntry entry;
    std::string line;
    size_t pos=0;
    while(nextLine(content,pos,line))
    {
        switch(state)
        {
            case STATE_LINENO: 
                        if(line.empty()) continue;
                        state=STATE_TIMING;
                        break;
            case STATE_TIMING:
                        if(line.empty())
                        { 
                            ADM_warning("Inconsistent file\n");
                            break;
                        }
                        uint64_t start,end;
                        if(!splitSrtTiming(line.c_str(),start,end))
                        {
                             ADM_warning("Inconsistent timing line\n");
                             break;
                        }
                        entry.start=start;
                        entry.stop=end;
                        entry.texts.clear();
                        state=STATE_DATA;
                        break;
            case STATE_DATA:
                        if(line.empty())
                        {
                            lines.push_back(entry);
                            entry.texts.clear();
                            state=STATE_LINENO;
                            break;
                        }
                        entry.texts.push_back(line);
                        break;
            case STATE_IDLE: break;                        
        }
    }
    if(entry.texts.size())
        lines.push_back(entry);
    ADM_info("%d entries loaded\n",(int)lines.size());
    //updateSrtTiming(lines);
    return true;
}
}
