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
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <vector>

#include "ADM_edTextTrack.h"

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

  protected slots:
    void newClicked(void);
    void duplicateClicked(void);
    void updateButtons(void);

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
    /// Tracks added by the user are only created by apply()
    class addedTrack
    {
      public:
        int row;
        int copyOf; ///< row, -1 for an empty track
    };
    std::vector<addedTrack> added;
    QTableWidget *table;
    QLabel *emptyLabel;
    QPushButton *duplicateButton;

    void addRow(const ADM_edTextTrack &track, int nbSpans);
    void addNew(const ADM_edTextTrack &track, int nbSpans, int copyOf);
    void setCheck(int row, int column, bool checked, bool available = true);
    bool isChecked(int row, int column);
};
#endif
