/***************************************************************************
    \file  Q_textEditor.cpp
    \brief Text track editor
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
#include <QKeyEvent>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include "Q_textEditor.h"
#include "Q_textTime.h"

#include "ADM_default.h"
#include "ADM_toolkitQt.h"
#include "ADM_vidMisc.h"
#include "avi_vars.h"

extern void GUI_GoToTextTime(uint64_t time);
extern void GUI_getMarkedRange(uint64_t &start, uint64_t &stop);

/**
    \fn newButton
*/
QPushButton *textEditorDialog::newButton(const char *text, const char *slot)
{
    QPushButton *button = new QPushButton(QString::fromUtf8(text), this);
    button->setAutoDefault(false); // Enter is used to search
    connect(button, SIGNAL(clicked()), this, slot);
    return button;
}
/**
    \fn textEditorDialog
*/
textEditorDialog::textEditorDialog(QWidget *parent, bool chapters) : QDialog(parent), model(NULL), hasCurrent(false)
{
    setWindowTitle(QT_TRANSLATE_NOOP("qtexteditor", "Text Editor"));
    current.file = current.order = 0;
    QVBoxLayout *layout = new QVBoxLayout(this);

    QHBoxLayout *top = new QHBoxLayout();
    trackBox = new QComboBox(this);
    top->addWidget(new QLabel(QT_TRANSLATE_NOOP("qtexteditor", "Track:"), this));
    top->addWidget(trackBox, 1);
    hideInactive = new QCheckBox(QT_TRANSLATE_NOOP("qtexteditor", "Hide inactive"), this);
    hideInactive->setChecked(true);
    top->addWidget(hideInactive);
    findEdit = new QLineEdit(this);
    findEdit->setPlaceholderText(QT_TRANSLATE_NOOP("qtexteditor", "Find text"));
    top->addWidget(findEdit);
    top->addWidget(newButton(QT_TRANSLATE_NOOP("qtexteditor", "Find next"), SLOT(findNext())));
    layout->addLayout(top);

    proxy = new textFilterProxy(this);
    proxy->setHideInactive(hideInactive->isChecked());
    view = new QTableView(this);
    view->setModel(proxy);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->horizontalHeader()->setStretchLastSection(true);
    view->horizontalHeader()->setSectionsClickable(false); // the order is fixed
    view->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed); // Much faster for long tracks
    view->verticalHeader()->setDefaultSectionSize(view->fontMetrics().height() + 6);
    view->setWordWrap(false);
    layout->addWidget(view, 1);

    edit = new QPlainTextEdit(this);
    edit->setTabChangesFocus(true);
    edit->setMaximumHeight(edit->fontMetrics().height() * 5);
    layout->addWidget(edit);

    QHBoxLayout *actions = new QHBoxLayout();
    actions->addWidget(addButton = newButton(QT_TRANSLATE_NOOP("qtexteditor", "Add at Current Position"), SLOT(addClicked())));
    addButton->setToolTip(
        QT_TRANSLATE_NOOP("qtexteditor", "Uses the times of the markers A and B, the current frame if they are not set"));
    actions->addWidget(addNextButton = newButton(QT_TRANSLATE_NOOP("qtexteditor", "Add Next"), SLOT(addNextClicked())));
    addNextButton->setToolTip(QT_TRANSLATE_NOOP("qtexteditor", "Add an entry after the selected one"));
    actions->addWidget(deleteButton = newButton(QT_TRANSLATE_NOOP("qtexteditor", "Delete"), SLOT(deleteClicked())));
    actions->addWidget(goToButton = newButton(QT_TRANSLATE_NOOP("qtexteditor", "Go To"), SLOT(goToClicked())));
    actions->addStretch(1);
    actions->addWidget(undoButton = newButton(QT_TRANSLATE_NOOP("qtexteditor", "Undo"), SLOT(undoClicked())));
    actions->addWidget(redoButton = newButton(QT_TRANSLATE_NOOP("qtexteditor", "Redo"), SLOT(redoClicked())));
    actions->addWidget(revertButton = newButton(QT_TRANSLATE_NOOP("qtexteditor", "Revert"), SLOT(revertClicked())));
    actions->addWidget(revertAllButton = newButton(QT_TRANSLATE_NOOP("qtexteditor", "Revert All"), SLOT(revertAllClicked())));
    layout->addLayout(actions);

    message = new QLabel(this);
    layout->addWidget(message);

    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, SIGNAL(accepted()), this, SLOT(accept()));
    connect(buttons, SIGNAL(rejected()), this, SLOT(reject()));
    foreach (QAbstractButton *button, buttons->buttons())
    {
        QPushButton *push = qobject_cast<QPushButton *>(button);
        if (push)
        {
            push->setAutoDefault(false);
            push->setDefault(false);
        }
    }
    layout->addWidget(buttons);

    const int nb = (int)video_body->getNbTextTracks();
    int first = -1;
    for (int i = 0; i < nb; i++)
    {
        if (chapters && video_body->getTextTrack(i)->isChapters())
            first = i;
        addTrack(i);
    }
    if (chapters && first < 0)
    {
        first = nb;
        addTrack(-1);
    }
    if (first >= 0)
        trackBox->setCurrentIndex(first);

    connect(trackBox, SIGNAL(currentIndexChanged(int)), this, SLOT(trackChanged(int)));
    connect(hideInactive, SIGNAL(toggled(bool)), this, SLOT(hideInactiveToggled(bool)));
    connect(findEdit, SIGNAL(returnPressed()), this, SLOT(findNext()));
    connect(edit, SIGNAL(textChanged()), this, SLOT(textEdited()));
    connect(view, SIGNAL(doubleClicked(QModelIndex)), this, SLOT(editTimes(QModelIndex)));
    connect(view->selectionModel(), SIGNAL(currentRowChanged(QModelIndex, QModelIndex)), this,
            SLOT(currentRowChanged()));
    connect(view->selectionModel(), SIGNAL(selectionChanged(QItemSelection, QItemSelection)), this,
            SLOT(modelChanged()));
    trackChanged(trackBox->currentIndex());
    resize(1000, 600);
}
/**
    \fn ~textEditorDialog
*/
textEditorDialog::~textEditorDialog()
{
}
/**
    \fn addTrack
*/
void textEditorDialog::addTrack(int index)
{
    ADM_edTextTrack newChapters;
    newChapters.info.kind = ADM_TEXT_CHAPTERS;
    const ADM_edTextTrack *entry = index < 0 ? &newChapters : video_body->getTextTrack(index);
    const uint32_t nbFiles = video_body->getVideoCount();
    std::vector<textModel::sourceFile> files(nbFiles);
    for (uint32_t i = 0; i < nbFiles; i++)
    {
        if (index >= 0)
        {
            files[i].track = video_body->getTextOfFile(index, i);
            files[i].original = video_body->getOriginalTextOfFile(index, i);
        }
        files[i].duration = video_body->getRefVideo(i)->_aviheader->getVideoDuration();
    }
    ListOfTextSegments segments;
    video_body->getTextSegments(segments);

    track t;
    t.index = index;
    if (entry->isTimeline())
    {
        textModel::sourceFile timeline;
        timeline.track = video_body->getTextOfFile(index, ADM_TEXT_TIMELINE);
        timeline.original = video_body->getOriginalTextOfFile(index, ADM_TEXT_TIMELINE);
        timeline.duration = video_body->getVideoDuration();
        t.model = new textModel(entry->info, timeline, entry->shiftMs * 1000LL, this);
    }
    else
    {
        t.model = new textModel(entry->info, files, segments, entry->shiftMs * 1000LL, this);
    }
    connect(t.model, SIGNAL(refused(QString)), this, SLOT(showMessage(QString)));
    connect(t.model, SIGNAL(changed()), this, SLOT(modelChanged()));
    connect(t.model, SIGNAL(modelReset()), this, SLOT(modelReset()));
    tracks.push_back(t);

    QString name;
    if (entry->isChapters())
    {
        name = QT_TRANSLATE_NOOP("qtexteditor", "Chapters");
    }
    else
    {
        name = QString("%1: %2, %3").arg(index + 1).arg(ADM_textKindToString(entry->info.kind), entry->info.language.c_str());
        if (!entry->info.title.empty())
            name += QString(", ") + QString::fromUtf8(entry->info.title.c_str());
    }
    trackBox->addItem(name);
}
/**
    \fn trackChanged
*/
void textEditorDialog::trackChanged(int index)
{
    hasCurrent = false;
    model = index >= 0 && index < (int)tracks.size() ? tracks[index].model : NULL;
    proxy->setSourceModel(model);
    message->clear();
    if (model)
    {
        view->setColumnHidden(textModel::colFile, model->isTimeline() || video_body->getVideoCount() < 2);
        for (int i = 0; i < textModel::colText; i++)
            view->resizeColumnToContents(i);
        if (proxy->rowCount())
            view->setCurrentIndex(proxy->index(0, textModel::colSourceStart));
    }
    updateEdit();
    updateButtons();
}
/**
    \fn currentRow
*/
int textEditorDialog::currentRow(void) const
{
    const QModelIndex index = proxy->mapToSource(view->currentIndex());
    return model && index.isValid() ? index.row() : -1;
}
/**
    \fn currentRowChanged
*/
void textEditorDialog::currentRowChanged(void)
{
    message->clear();
    updateEdit();
    updateButtons();
}
/**
    \fn modelReset
    \brief Rows may have moved, stay where we are
*/
void textEditorDialog::modelReset(void)
{
    if (sender() != model)
        return;
    if (hasCurrent)
        select(current);
    updateEdit();
}
/**
    \fn modelChanged
*/
void textEditorDialog::modelChanged(void)
{
    updateButtons();
}
/**
    \fn select
*/
void textEditorDialog::select(const textModel::spanId &id)
{
    const int row = model->findRow(id);
    if (row < 0)
        return;
    const QModelIndex index = proxy->mapFromSource(model->index(row, textModel::colSourceStart));
    if (!index.isValid())
        return;
    view->setCurrentIndex(index);
    view->scrollTo(index);
}
/**
    \fn updateEdit
    \brief Show the text of the current row
*/
void textEditorDialog::updateEdit(void)
{
    const QSignalBlocker blocker(edit);
    const int row = currentRow();
    hasCurrent = row >= 0;
    edit->setEnabled(hasCurrent);
    if (!hasCurrent)
    {
        edit->clear();
        return;
    }
    current = model->rowSpan(row);
    const QString text = model->markup(row);
    if (edit->toPlainText() != text) // Keep the cursor
        edit->setPlainText(text);
}
/**
    \fn textEdited
*/
void textEditorDialog::textEdited(void)
{
    const int row = currentRow();
    if (row >= 0)
        model->setMarkup(row, edit->toPlainText());
}
/**
    \fn showMessage
*/
void textEditorDialog::showMessage(const QString &text)
{
    message->setText(QString("<b>%1</b>").arg(text.toHtmlEscaped()));
}
/**
    \fn selectedSpans
*/
std::vector<textModel::spanId> textEditorDialog::selectedSpans(void) const
{
    std::vector<textModel::spanId> ids;
    if (!model)
        return ids;
    const QModelIndexList rows = view->selectionModel()->selectedRows(textModel::colSourceStart);
    for (int i = 0; i < rows.size(); i++)
        ids.push_back(model->rowSpan(proxy->mapToSource(rows[i]).row()));
    return ids;
}
/**
    \fn updateButtons
*/
void textEditorDialog::updateButtons(void)
{
    const bool selected = model && view->selectionModel()->hasSelection();
    const int row = currentRow();
    uint64_t time;
    addButton->setEnabled(model != NULL);
    deleteButton->setEnabled(selected);
    revertButton->setEnabled(selected);
    revertAllButton->setEnabled(model != NULL);
    goToButton->setEnabled(row >= 0 && model->rowTime(row, &time));
    addNextButton->setEnabled(goToButton->isEnabled());
    undoButton->setEnabled(model && model->canUndo());
    redoButton->setEnabled(model && model->canRedo());
}
/**
    \fn newText
*/
QString textEditorDialog::newText(void) const
{
    return model->isChapters() ? QString(QT_TRANSLATE_NOOP("qtexteditor", "Chapter"))
                               : QString(QT_TRANSLATE_NOOP("qtexteditor", "New text"));
}
/**
    \fn editNew
    \brief The user only has to type the text
*/
void textEditorDialog::editNew(const textModel::spanId &id)
{
    const textModel::spanTimes times = model->rowTimes(model->findRow(id));
    if (!times.active && hideInactive->isChecked())
    {
        // Do not let the user type into another entry
        showMessage(QString(QT_TRANSLATE_NOOP("qtexteditor", "The new entry is hidden: %1"))
                        .arg(textModel::inactiveReason(times.tooShort)));
        return;
    }
    select(id);
    edit->setFocus();
    edit->selectAll();
}
/**
    \fn addClicked
*/
void textEditorDialog::addClicked(void)
{
    textModel::spanId id;
    uint64_t start, stop;
    message->clear();
    GUI_getMarkedRange(start, stop);
    const uint64_t wanted = stop;
    if (!model->addSpan(start, stop, newText(), &id))
        return;
    editNew(id);
    if (stop != wanted && message->text().isEmpty())
        showMessage(QString(QT_TRANSLATE_NOOP("qtexteditor",
                                              "It ends at %1, the video does not continue in the source file"))
                        .arg(textModel::timeToString(stop)));
}
/**
    \fn addNextClicked
*/
void textEditorDialog::addNextClicked(void)
{
    textModel::spanId id;
    message->clear();
    if (model->addNext(currentRow(), newText(), &id))
        editNew(id);
}
/**
    \fn deleteClicked
*/
void textEditorDialog::deleteClicked(void)
{
    const int row = view->currentIndex().row();
    message->clear();
    model->removeSpans(selectedSpans());
    const int nb = proxy->rowCount();
    if (nb)
        view->setCurrentIndex(proxy->index(qBound(0, row, nb - 1), textModel::colSourceStart));
}
/**
    \fn revertClicked
*/
void textEditorDialog::revertClicked(void)
{
    message->clear();
    model->revertSpans(selectedSpans());
}
/**
    \fn revertAllClicked
*/
void textEditorDialog::revertAllClicked(void)
{
    message->clear();
    model->revertAll();
}
/**
    \fn undoClicked
*/
void textEditorDialog::undoClicked(void)
{
    message->clear();
    model->undo();
}
/**
    \fn redoClicked
*/
void textEditorDialog::redoClicked(void)
{
    message->clear();
    model->redo();
}
/**
    \fn hideInactiveToggled
*/
void textEditorDialog::hideInactiveToggled(bool hide)
{
    proxy->setHideInactive(hide);
    updateEdit();
    updateButtons();
}
/**
    \fn keyPressEvent
    \brief Finishing a search with Enter must not close the dialog
*/
void textEditorDialog::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)
    {
        event->accept();
        return;
    }
    QDialog::keyPressEvent(event);
}
/**
    \fn findNext
*/
void textEditorDialog::findNext(void)
{
    const QString text = findEdit->text();
    const int nb = proxy->rowCount();
    message->clear();
    if (text.isEmpty())
        return;
    const int first = view->currentIndex().isValid() ? view->currentIndex().row() + 1 : 0;
    for (int i = 0; i < nb; i++)
    {
        const QModelIndex index = proxy->index((first + i) % nb, textModel::colText);
        if (proxy->data(index, textModel::PlainTextRole).toString().contains(text, Qt::CaseInsensitive))
        {
            view->setCurrentIndex(index);
            view->scrollTo(index);
            return;
        }
    }
    for (int i = 0; i < model->rowCount() && hideInactive->isChecked(); i++)
    {
        const QModelIndex index = model->index(i, textModel::colText);
        if (model->data(index, textModel::PlainTextRole).toString().contains(text, Qt::CaseInsensitive))
        {
            showMessage(QT_TRANSLATE_NOOP("qtexteditor", "Only found in inactive entries, which are hidden"));
            return;
        }
    }
    showMessage(QT_TRANSLATE_NOOP("qtexteditor", "Text not found"));
}
/**
    \fn goToClicked
*/
void textEditorDialog::goToClicked(void)
{
    uint64_t time;
    const int row = currentRow();
    if (row >= 0 && model->rowTime(row, &time))
        GUI_GoToTextTime(time);
}
/**
    \fn editTimes
    \brief A time was double clicked
*/
void textEditorDialog::editTimes(const QModelIndex &index)
{
    const QModelIndex cell = proxy->mapToSource(index);
    if (!model || !cell.isValid() || !textModel::isTimeColumn(cell.column()))
        return;
    message->clear();
    textTimeDialog dialog(this, model, cell.row(), cell.column());
    if (dialog.exec() == QDialog::Accepted)
    {
        model->setTimes(cell.row(), dialog.getTimes().start, dialog.getTimes().stop);
        if (!dialog.getTimes().active && hideInactive->isChecked())
            showMessage(QT_TRANSLATE_NOOP("qtexteditor", "The entry is hidden, it is not active any more"));
    }
}
/**
    \fn apply
*/
void textEditorDialog::apply(void)
{
    bool modified = false;
    for (size_t i = 0; i < tracks.size(); i++)
        modified |= tracks[i].model->isModified();
    if (!modified)
        return;
    video_body->addToUndoQueue();
    for (size_t i = 0; i < tracks.size(); i++)
    {
        if (!tracks[i].model->isModified())
            continue;
        const std::vector<textModel::sourceFile> &files = tracks[i].model->getFiles();
        const int index = tracks[i].index < 0 ? video_body->textAddChapterTrack() : tracks[i].index;
        for (size_t k = 0; k < files.size(); k++)
            video_body->setTextOfFile(index, tracks[i].model->isTimeline() ? ADM_TEXT_TIMELINE : (uint32_t)k,
                                      files[k].track);
    }
}
/**
    \fn DIA_textEditor
    \brief Return true if the user accepted the changes
*/
bool DIA_textEditor(bool chapters)
{
    textEditorDialog dialog(qtLastRegisteredDialog(), chapters);
    qtRegisterDialog(&dialog);
    const bool ok = dialog.exec() == QDialog::Accepted;
    if (ok)
        dialog.apply();
    qtUnregisterDialog(&dialog);
    return ok;
}
/**
    \fn DIA_chapterTitle
    \brief Ask for the title of a new chapter
    @param range the times, for information
    @param title the proposed one, replaced by the one the user wants to have
*/
bool DIA_chapterTitle(const std::string &range, std::string &title)
{
    QInputDialog dialog(qtLastRegisteredDialog());
    dialog.setWindowTitle(QT_TRANSLATE_NOOP("qtexteditor", "Add Chapter"));
    dialog.setLabelText(QString::fromUtf8(range.c_str()) + "\n\n" + QT_TRANSLATE_NOOP("qtexteditor", "Title:"));
    dialog.setTextValue(QString::fromUtf8(title.c_str()));
    qtRegisterDialog(&dialog);
    const bool ok = dialog.exec() == QDialog::Accepted;
    qtUnregisterDialog(&dialog);
    if (ok)
        title = dialog.textValue().toUtf8().toStdString();
    return ok;
}
// EOF
