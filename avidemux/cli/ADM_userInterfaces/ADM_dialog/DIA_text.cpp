/***************************************************************************
    \file  DIA_text.cpp
    \brief Text dialogs, not available without GUI
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <string>

#include "ADM_default.h"

/**
    \fn DIA_textTracks
*/
bool DIA_textTracks(void)
{
    return false;
}
/**
    \fn DIA_textEditor
*/
bool DIA_textEditor(bool chapters)
{
    return false;
}
/**
    \fn DIA_chapterTitle
*/
bool DIA_chapterTitle(const std::string &range, std::string &title)
{
    return false;
}
// EOF
