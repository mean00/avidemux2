/***************************************************************************
    \file  Q_textTime.h
    \brief Change the times of a text span
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#ifndef Q_textTime_h
#define Q_textTime_h

#include <QDialog>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QLabel>
#include <QPushButton>

#include "Q_textModel.h"

/**
    \class textTimeEdit
    \brief Time or duration in milliseconds, shown the same way as in the table
*/
class textTimeEdit : public QDoubleSpinBox
{
    Q_OBJECT

  public:
    textTimeEdit(QWidget *parent);
    QString textFromValue(double value) const override;
    double valueFromText(const QString &text) const override;
    QValidator::State validate(QString &text, int &pos) const override;
    /// Hours, minutes, seconds or tenths of a second, depending on where the cursor is
    void stepBy(int steps) override;
    uint64_t time(void) const
    {
        return (uint64_t)value();
    }
    /// Does not send any signal
    void setTime(uint64_t ms);
};
/**
    \class textShiftEdit
    \brief Seconds, with either comma or dot. Else one of them would be ignored, 1,5 must not become 15.
*/
class textShiftEdit : public QDoubleSpinBox
{
    Q_OBJECT

  public:
    textShiftEdit(QWidget *parent);
    QValidator::State validate(QString &text, int &pos) const override;
};
/**
    \class textTimeDialog
    \brief Shift a span, change its duration, or change its start and end. Everything is updated at once.
*/
class textTimeDialog : public QDialog
{
    Q_OBJECT

  public:
    /// Row and column are the ones of the model
    textTimeDialog(QWidget *parent, const textModel *model, int row, int column);
    const textModel::spanTimes &getTimes(void) const
    {
        return times;
    }

  protected slots:
    void timeChanged(void);
    void shiftChanged(void);

  protected:
    class timeRow
    {
      public:
        QLabel *label;
        textTimeEdit *start, *stop, *duration;
    };
    const textModel *model;
    const int row;
    const textModel::spanTimes original;
    textModel::spanTimes times; ///< the last valid ones
    textModel::spanTimes base;  ///< the ones to shift
    timeRow source, edited;
    textShiftEdit *shift;
    QLabel *message;
    QPushButton *okButton;

    timeRow addTimes(QGridLayout *grid, int line, const char *name);
    void showTimes(const QObject *typing);
    void showResult(bool possible, const QString &reason);
};
#endif
