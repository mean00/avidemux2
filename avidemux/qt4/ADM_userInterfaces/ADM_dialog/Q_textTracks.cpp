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
#include <QHBoxLayout>
#include <QHeaderView>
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
    table = new QTableWidget(0, colCount, this);
    QStringList header;
    header << QT_TRANSLATE_NOOP("qtexttracks", "Save") << QT_TRANSLATE_NOOP("qtexttracks", "Format")
           << QT_TRANSLATE_NOOP("qtexttracks", "Entries") << QT_TRANSLATE_NOOP("qtexttracks", "Language")
           << QT_TRANSLATE_NOOP("qtexttracks", "Title") << QT_TRANSLATE_NOOP("qtexttracks", "Default")
           << QT_TRANSLATE_NOOP("qtexttracks", "Forced") << QT_TRANSLATE_NOOP("qtexttracks", "Hearing impaired")
           << QT_TRANSLATE_NOOP("qtexttracks", "Shift (ms)");
    table->setHorizontalHeaderLabels(header);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    for (int i = 0; i < nb; i++)
    {
        ADM_textTrack edited;
        video_body->getEditedText(i, 0, video_body->getVideoDuration(), 0, edited);
        addRow(*video_body->getTextTrack(i), (int)edited.spans.size());
    }
    table->resizeColumnsToContents();
    table->horizontalHeader()->setSectionResizeMode(colTitle, QHeaderView::Stretch);
    layout->addWidget(table);

    emptyLabel = new QLabel(QT_TRANSLATE_NOOP("qtexttracks", "There are no subtitles or chapters."), this);
    emptyLabel->setVisible(!nb);
    layout->addWidget(emptyLabel);

    QHBoxLayout *actions = new QHBoxLayout();
    QPushButton *newButton = new QPushButton(QT_TRANSLATE_NOOP("qtexttracks", "New Subtitle Track"), this);
    newButton->setToolTip(QT_TRANSLATE_NOOP("qtexttracks", "Add an empty track, use Edit Track to fill it"));
    duplicateButton = new QPushButton(QT_TRANSLATE_NOOP("qtexttracks", "Duplicate Track"), this);
    duplicateButton->setToolTip(QT_TRANSLATE_NOOP("qtexttracks", "Add a copy of the selected track, e.g. to translate it"));
    newButton->setAutoDefault(false);
    duplicateButton->setAutoDefault(false);
    connect(newButton, SIGNAL(clicked()), this, SLOT(newClicked()));
    connect(duplicateButton, SIGNAL(clicked()), this, SLOT(duplicateClicked()));
    connect(table, SIGNAL(currentCellChanged(int, int, int, int)), this, SLOT(updateButtons()));
    actions->addWidget(newButton);
    actions->addWidget(duplicateButton);
    actions->addStretch(1);
    layout->addLayout(actions);

    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, SIGNAL(accepted()), this, SLOT(accept()));
    connect(buttons, SIGNAL(rejected()), this, SLOT(reject()));
    layout->addWidget(buttons);
    if (nb)
        table->setCurrentCell(0, colFormat);
    updateButtons();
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
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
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
void textTracksDialog::addRow(const ADM_edTextTrack &track, int nbSpans)
{
    const int row = table->rowCount();
    table->insertRow(row);
    const ADM_textTrackInfo &info = track.info;
    const bool subtitle = !track.isChapters(); // The other properties make no sense for chapters

    setCheck(row, colKeep, track.active);

    QTableWidgetItem *item = new QTableWidgetItem(
        subtitle ? QString(ADM_textKindToString(info.kind)) : QString(QT_TRANSLATE_NOOP("qtexttracks", "Chapters")));
    item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
    table->setItem(row, colFormat, item);

    item = new QTableWidgetItem(QString::number(nbSpans));
    item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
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
    spin->setValue(track.shiftMs);
    table->setCellWidget(row, colShift, spin);
}
/**
    \fn addNew
*/
void textTracksDialog::addNew(const ADM_edTextTrack &track, int nbSpans, int copyOf)
{
    addedTrack t;
    t.row = table->rowCount();
    t.copyOf = copyOf;
    added.push_back(t);
    addRow(track, nbSpans);
    emptyLabel->hide();
    table->setCurrentCell(t.row, colFormat);
    table->scrollToBottom();
}
/**
    \fn newClicked
*/
void textTracksDialog::newClicked(void)
{
    addNew(ADM_edTextTrack(), 0, -1);
}
/**
    \fn duplicateClicked
    \brief Use what the dialog shows, it may not be stored yet
*/
void textTracksDialog::duplicateClicked(void)
{
    const int row = table->currentRow();
    const QComboBox *combo = qobject_cast<QComboBox *>(table->cellWidget(row, colLanguage));
    if (!combo)
        return;
    ADM_edTextTrack copy;
    // Only the format is taken from the track itself, a row added before has the one of its source
    int source = row;
    for (size_t i = added.size(); i > 0; i--)
    {
        if (added[i - 1].row == source && added[i - 1].copyOf >= 0)
            source = added[i - 1].copyOf;
    }
    if (source < (int)video_body->getNbTextTracks())
        copy.info.kind = video_body->getTextTrack(source)->info.kind;
    copy.info.title = table->item(row, colTitle)->text().toUtf8().constData();
    copy.info.isForced = isChecked(row, colForced);
    copy.info.isHearingImpaired = isChecked(row, colHearing);
    copy.shiftMs = qobject_cast<QSpinBox *>(table->cellWidget(row, colShift))->value();
    addNew(copy, table->item(row, colSpans)->text().toInt(), row);
    QComboBox *mine = qobject_cast<QComboBox *>(table->cellWidget(table->rowCount() - 1, colLanguage));
    mine->setCurrentIndex(combo->currentIndex());
    mine->setProperty("initial", combo->property("initial"));
}
/**
    \fn updateButtons
*/
void textTracksDialog::updateButtons(void)
{
    // There is only one track for chapters
    duplicateButton->setEnabled(table->currentRow() >= 0 && table->cellWidget(table->currentRow(), colLanguage));
}
/**
    \fn apply
*/
void textTracksDialog::apply(void)
{
    const int nb = table->rowCount();
    // The copies must have the properties their source has now, see "initial"
    for (size_t i = 0; i < added.size(); i++)
    {
        const int index =
            added[i].copyOf < 0 ? video_body->textNewTrack() : video_body->textDuplicateTrack(added[i].copyOf);
        ADM_assert(index == added[i].row);
    }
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
