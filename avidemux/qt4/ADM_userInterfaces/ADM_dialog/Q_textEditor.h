/***************************************************************************
    \file  Q_textEditor.h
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
#ifndef Q_textEditor_h
#define Q_textEditor_h

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSortFilterProxyModel>
#include <QTableView>

#include "Q_textModel.h"

/**
    \class textFilterProxy
    \brief Hide the inactive rows
*/
class textFilterProxy : public QSortFilterProxyModel
{
    Q_OBJECT

  public:
    textFilterProxy(QObject *parent) : QSortFilterProxyModel(parent), _hideInactive(false)
    {
    }
    void setHideInactive(bool hide)
    {
        _hideInactive = hide;
        invalidateFilter();
    }

  protected:
    bool _hideInactive;
    bool filterAcceptsRow(int row, const QModelIndex &parent) const override
    {
        return !_hideInactive ||
               sourceModel()->data(sourceModel()->index(row, 0, parent), textModel::ActiveRole).toBool();
    }
};

/**
    \class textEditorDialog
*/
class textEditorDialog : public QDialog
{
    Q_OBJECT

  public:
    /// Select the chapters if asked to, there does not need to be a track yet
    textEditorDialog(QWidget *parent, bool chapters);
    ~textEditorDialog();
    /// Store all changes
    void apply(void);

  protected slots:
    void trackChanged(int index);
    void currentRowChanged(void);
    void modelReset(void);
    void modelChanged(void);
    void textEdited(void);
    void showMessage(const QString &message);
    void addClicked(void);
    void addNextClicked(void);
    void deleteClicked(void);
    void revertClicked(void);
    void revertAllClicked(void);
    void undoClicked(void);
    void redoClicked(void);
    void findNext(void);
    void goToClicked(void);
    void editTimes(const QModelIndex &index);
    void hideInactiveToggled(bool hide);

  protected:
    void keyPressEvent(QKeyEvent *event);
    class track
    {
      public:
        int index; ///< in the pool, -1 if it has to be created
        textModel *model;
    };
    std::vector<track> tracks;
    textModel *model; ///< the one displayed
    textFilterProxy *proxy;
    bool hasCurrent;
    textModel::spanId current; ///< the one in the edit box

    QComboBox *trackBox;
    QCheckBox *hideInactive;
    QTableView *view;
    QPlainTextEdit *edit;
    QLineEdit *findEdit;
    QLabel *message;
    QPushButton *addButton, *addNextButton, *deleteButton, *revertButton, *revertAllButton, *undoButton, *redoButton, *goToButton;

    void addTrack(int index);
    int currentRow(void) const; ///< in the model, -1 if none
    void select(const textModel::spanId &id);
    QString newText(void) const;
    void editNew(const textModel::spanId &id);
    std::vector<textModel::spanId> selectedSpans(void) const;
    void updateEdit(void);
    void updateButtons(void);
    QPushButton *newButton(const char *text, const char *slot);
};
#endif
