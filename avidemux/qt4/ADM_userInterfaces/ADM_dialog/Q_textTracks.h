/***************************************************************************
    \file  Q_textTracks.h
    \brief Select the text tracks to be saved and change their properties
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#ifndef Q_textTracks_h
#define Q_textTracks_h

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QTableWidget>

/**
    \class textTracksDialog
*/
class textTracksDialog : public QDialog
{
    Q_OBJECT

  public:
    textTracksDialog(QWidget *parent);
    ~textTracksDialog();
    /// Store the settings
    void apply(void);

  protected:
    enum Columns
    {
        colKeep = 0,
        colFormat,
        colSpans,
        colLanguage,
        colTitle,
        colDefault,
        colForced,
        colHearing,
        colShift,
        colCount
    };
    QTableWidget *table;

    void addRow(int row);
    void setCheck(int row, int column, bool checked, bool available = true);
    bool isChecked(int row, int column);
};
#endif
