/***************************************************************************
    \file  Q_textTracks.cpp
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
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QSpinBox>
#include <QVBoxLayout>

#include "Q_textTracks.h"

#include "ADM_default.h"
#include "ADM_iso639.h"
#include "ADM_toolkitQt.h"
#include "avi_vars.h"

/**
    \fn textTracksDialog
*/
textTracksDialog::textTracksDialog(QWidget *parent) : QDialog(parent)
{
    setWindowTitle(QT_TRANSLATE_NOOP("qtexttracks", "Text Tracks"));
    QVBoxLayout *layout = new QVBoxLayout(this);

    const int nb = (int)video_body->getNbTextTracks();
    table = new QTableWidget(nb, colCount, this);
    QStringList header;
    header << QT_TRANSLATE_NOOP("qtexttracks", "Save") << QT_TRANSLATE_NOOP("qtexttracks", "Format")
           << QT_TRANSLATE_NOOP("qtexttracks", "Entries") << QT_TRANSLATE_NOOP("qtexttracks", "Language")
           << QT_TRANSLATE_NOOP("qtexttracks", "Title") << QT_TRANSLATE_NOOP("qtexttracks", "Default")
           << QT_TRANSLATE_NOOP("qtexttracks", "Forced") << QT_TRANSLATE_NOOP("qtexttracks", "Hearing impaired")
           << QT_TRANSLATE_NOOP("qtexttracks", "Shift (ms)");
    table->setHorizontalHeaderLabels(header);
    table->setSelectionMode(QAbstractItemView::NoSelection);
    for (int i = 0; i < nb; i++)
        addRow(i);
    table->resizeColumnsToContents();
    table->horizontalHeader()->setSectionResizeMode(colTitle, QHeaderView::Stretch);
    layout->addWidget(table);

    if (!nb)
        layout->addWidget(new QLabel(QT_TRANSLATE_NOOP("qtexttracks", "There are no subtitles or chapters."), this));

    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, SIGNAL(accepted()), this, SLOT(accept()));
    connect(buttons, SIGNAL(rejected()), this, SLOT(reject()));
    layout->addWidget(buttons);
    resize(900, 300);
}
/**
    \fn ~textTracksDialog
*/
textTracksDialog::~textTracksDialog()
{
}
/**
    \fn setCheck
*/
void textTracksDialog::setCheck(int row, int column, bool checked, bool available)
{
    QTableWidgetItem *item = new QTableWidgetItem();
    if (available)
    {
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        item->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
    }
    else
    {
        item->setFlags(Qt::NoItemFlags);
    }
    table->setItem(row, column, item);
}
/**
    \fn isChecked
*/
bool textTracksDialog::isChecked(int row, int column)
{
    return table->item(row, column)->checkState() == Qt::Checked;
}
/**
    \fn addRow
*/
void textTracksDialog::addRow(int row)
{
    const ADM_edTextTrack *track = video_body->getTextTrack(row);
    const ADM_textTrackInfo &info = track->info;
    const bool subtitle = !track->isChapters(); // The other properties make no sense for chapters

    setCheck(row, colKeep, track->active);

    QTableWidgetItem *item = new QTableWidgetItem(
        subtitle ? QString(ADM_textKindToString(info.kind)) : QString(QT_TRANSLATE_NOOP("qtexttracks", "Chapters")));
    item->setFlags(Qt::ItemIsEnabled);
    table->setItem(row, colFormat, item);

    ADM_textTrack edited;
    video_body->getEditedText(row, 0, video_body->getVideoDuration(), 0, edited);
    item = new QTableWidgetItem(QString::number(edited.spans.size()));
    item->setFlags(Qt::ItemIsEnabled);
    item->setToolTip(QT_TRANSLATE_NOOP("qtexttracks", "What is left after editing"));
    table->setItem(row, colSpans, item);

    if (subtitle)
    {
        QComboBox *combo = new QComboBox(table);
        const ADM_iso639_t *languages = ADM_getLanguageList();
        const int nbLanguages = ADM_getLanguageListSize();
        for (int i = 0; i < nbLanguages; i++)
            combo->addItem(languages[i].eng_name, QString(languages[i].iso639_2));
        int index = ADM_getIndexForIso639(info.language.c_str());
        combo->setCurrentIndex(index < 0 ? 0 : index); // 0 is unknown
        combo->setProperty("initial", combo->currentIndex());
        table->setCellWidget(row, colLanguage, combo);
    }
    else
    {
        setCheck(row, colLanguage, false, false);
    }

    item = new QTableWidgetItem(QString::fromUtf8(info.title.c_str()));
    item->setFlags(subtitle ? Qt::ItemIsEnabled | Qt::ItemIsEditable | Qt::ItemIsSelectable : Qt::NoItemFlags);
    table->setItem(row, colTitle, item);

    setCheck(row, colDefault, info.isDefault, subtitle);
    setCheck(row, colForced, info.isForced, subtitle);
    setCheck(row, colHearing, info.isHearingImpaired, subtitle);

    QSpinBox *spin = new QSpinBox(table);
    spin->setRange(-24 * 3600 * 1000, 24 * 3600 * 1000);
    spin->setSingleStep(100);
    spin->setValue(track->shiftMs);
    table->setCellWidget(row, colShift, spin);
}
/**
    \fn apply
*/
void textTracksDialog::apply(void)
{
    const int nb = table->rowCount();
    video_body->textClearTracks();
    for (int i = 0; i < nb; i++)
    {
        if (isChecked(i, colKeep))
            video_body->textAddTrack(i);
        video_body->textSetShift(i, qobject_cast<QSpinBox *>(table->cellWidget(i, colShift))->value());
        if (video_body->getTextTrack(i)->isChapters())
            continue;
        const QComboBox *combo = qobject_cast<QComboBox *>(table->cellWidget(i, colLanguage));
        // The file may use something not in our list
        if (combo->currentIndex() != combo->property("initial").toInt())
            video_body->textSetLanguage(i, combo->currentData().toString().toUtf8().constData());
        video_body->textSetTitle(i, table->item(i, colTitle)->text().toUtf8().constData());
        video_body->textSetFlags(i, isChecked(i, colDefault), isChecked(i, colForced), isChecked(i, colHearing));
    }
}
/**
    \fn DIA_textTracks
*/
bool DIA_textTracks(void)
{
    textTracksDialog dialog(qtLastRegisteredDialog());
    qtRegisterDialog(&dialog);
    const bool ok = dialog.exec() == QDialog::Accepted;
    if (ok)
        dialog.apply();
    qtUnregisterDialog(&dialog);
    return ok;
}
// EOF
