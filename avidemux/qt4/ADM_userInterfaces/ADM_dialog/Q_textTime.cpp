/***************************************************************************
    \file  Q_textTime.cpp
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
#include <QDialogButtonBox>
#include <QLineEdit>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include "Q_textTime.h"

#include "ADM_default.h"

/**
    \fn textTimeEdit
*/
textTimeEdit::textTimeEdit(QWidget *parent) : QDoubleSpinBox(parent)
{
    setDecimals(0);
    setRange(0, 1000. * 3600 * 1000 - 1);
    setAlignment(Qt::AlignRight);
}
/**
    \fn textFromValue
*/
QString textTimeEdit::textFromValue(double value) const
{
    return textModel::timeToString((uint64_t)value * 1000);
}
/**
    \fn valueFromText
*/
double textTimeEdit::valueFromText(const QString &text) const
{
    uint64_t us;
    return textModel::stringToTime(text, &us) ? (double)(us / 1000) : value();
}
/**
    \fn validate
*/
QValidator::State textTimeEdit::validate(QString &text, int &pos) const
{
    UNUSED_ARG(pos);
    static const QRegularExpression allowed("^[0-9:., ]*$");
    uint64_t us;
    if (textModel::stringToTime(text, &us))
        return us / 1000 <= (uint64_t)maximum() ? QValidator::Acceptable : QValidator::Invalid;
    return allowed.match(text).hasMatch() ? QValidator::Intermediate : QValidator::Invalid;
}
/**
    \fn stepBy
*/
void textTimeEdit::stepBy(int steps)
{
    const int fromEnd = (int)lineEdit()->text().size() - lineEdit()->cursorPosition();
    const double unit = fromEnd < 4 ? 100 : fromEnd < 7 ? 1000 : fromEnd < 10 ? 60 * 1000 : 3600 * 1000;
    setValue(value() + steps * unit);
    lineEdit()->setCursorPosition(lineEdit()->text().size() - fromEnd);
}
/**
    \fn setTime
*/
void textTimeEdit::setTime(uint64_t ms)
{
    const QSignalBlocker blocker(this);
    setValue((double)ms);
}
/**
    \fn textShiftEdit
*/
textShiftEdit::textShiftEdit(QWidget *parent) : QDoubleSpinBox(parent)
{
    setDecimals(3);
    setRange(-1000. * 3600, 1000. * 3600);
    setSingleStep(0.1);
    setSuffix(QT_TRANSLATE_NOOP("qtexteditor", " s"));
    setAlignment(Qt::AlignRight);
}
/**
    \fn validate
*/
QValidator::State textShiftEdit::validate(QString &text, int &pos) const
{
    const QString point(locale().decimalPoint());
    text.replace(point == "," ? "." : ",", point);
    return QDoubleSpinBox::validate(text, pos);
}
/**
    \fn textTimeDialog
*/
textTimeDialog::textTimeDialog(QWidget *parent, const textModel *model, int row, int column)
    : QDialog(parent), model(model), row(row), original(model->rowTimes(row)), times(original), base(original)
{
    setWindowTitle(QT_TRANSLATE_NOOP("qtexteditor", "Edit Times"));
    QVBoxLayout *layout = new QVBoxLayout(this);

    QLabel *text = new QLabel(this);
    text->setTextFormat(Qt::PlainText);
    text->setText(text->fontMetrics().elidedText(model->data(model->index(row, textModel::colText)).toString(),
                                                 Qt::ElideRight, 400));
    layout->addWidget(text);

    QGridLayout *grid = new QGridLayout();
    grid->addWidget(new QLabel(QT_TRANSLATE_NOOP("qtexteditor", "Start"), this), 0, 1);
    grid->addWidget(new QLabel(QT_TRANSLATE_NOOP("qtexteditor", "End"), this), 0, 2);
    grid->addWidget(new QLabel(QT_TRANSLATE_NOOP("qtexteditor", "Duration"), this), 0, 3);
    source = addTimes(grid, 1, QT_TRANSLATE_NOOP("qtexteditor", "Source file:"));
    edited = addTimes(grid, 2, QT_TRANSLATE_NOOP("qtexteditor", "After cuts:"));

    shift = new textShiftEdit(this);
    shift->setToolTip(QT_TRANSLATE_NOOP("qtexteditor", "Move start and end, keep the duration"));
    connect(shift, SIGNAL(valueChanged(double)), this, SLOT(shiftChanged()));
    grid->addWidget(new QLabel(QT_TRANSLATE_NOOP("qtexteditor", "Shift by:"), this), 3, 0);
    grid->addWidget(shift, 3, 1);
    layout->addLayout(grid);

    message = new QLabel(this);
    layout->addWidget(message);

    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    okButton = buttons->button(QDialogButtonBox::Ok);
    okButton->setDefault(true);
    connect(buttons, SIGNAL(accepted()), this, SLOT(accept()));
    connect(buttons, SIGNAL(rejected()), this, SLOT(reject()));
    layout->addWidget(buttons);

    showTimes(NULL);
    showResult(true, QString());

    if (model->isTimeline())
    {
        QWidget *widgets[] = {source.label, source.start, source.stop, source.duration};
        for (int i = 0; i < 4; i++)
            widgets[i]->hide();
    }

    // Start with the time the user clicked at
    const bool isEdited = column == textModel::colStart || column == textModel::colStop;
    const timeRow &clicked = model->isTimeline() || (times.active && isEdited) ? edited : source;
    textTimeEdit *first =
        column == textModel::colSourceStop || column == textModel::colStop ? clicked.stop : clicked.start;
    first->setFocus();
    first->selectAll();
}
/**
    \fn addTimes
*/
textTimeDialog::timeRow textTimeDialog::addTimes(QGridLayout *grid, int line, const char *name)
{
    timeRow r;
    r.label = new QLabel(QString::fromUtf8(name), this);
    r.start = new textTimeEdit(this);
    r.stop = new textTimeEdit(this);
    r.duration = new textTimeEdit(this);
    grid->addWidget(r.label, line, 0);
    grid->addWidget(r.start, line, 1);
    grid->addWidget(r.stop, line, 2);
    grid->addWidget(r.duration, line, 3);
    connect(r.start, SIGNAL(valueChanged(double)), this, SLOT(timeChanged()));
    connect(r.stop, SIGNAL(valueChanged(double)), this, SLOT(timeChanged()));
    connect(r.duration, SIGNAL(valueChanged(double)), this, SLOT(timeChanged()));
    return r;
}
/**
    \fn microseconds
    \brief We only show milliseconds, don't lose the rest if nothing was changed
*/
static uint64_t microseconds(uint64_t ms, uint64_t current, uint64_t original)
{
    if (ms == current / 1000)
        return current;
    return ms == original / 1000 ? original : ms * 1000;
}
/**
    \fn timeChanged
*/
void textTimeDialog::timeChanged(void)
{
    const bool isEdited = sender() == edited.start || sender() == edited.stop || sender() == edited.duration;
    const timeRow &r = isEdited ? edited : source;
    // Keep all three consistent, even if we have to refuse them
    if (sender() == r.duration)
        r.stop->setTime(r.start->time() + r.duration->time());
    else
        r.duration->setTime(r.stop->time() > r.start->time() ? r.stop->time() - r.start->time() : 0);

    QString reason;
    bool possible;
    if (isEdited)
    {
        possible = model->changeEditedTimes(row, microseconds(r.start->time(), times.editedStart, original.editedStart),
                                            microseconds(r.stop->time(), times.editedStop, original.editedStop), times,
                                            reason);
    }
    else
    {
        possible = model->changeSourceTimes(row, microseconds(r.start->time(), times.start, original.start),
                                            microseconds(r.stop->time(), times.stop, original.stop), times, reason);
    }
    if (possible)
    {
        const QSignalBlocker blocker(shift);
        base = times;
        shift->setValue(0);
        showTimes(sender());
    }
    showResult(possible, reason);
}
/**
    \fn shiftChanged
*/
void textTimeDialog::shiftChanged(void)
{
    const int64_t us = qRound64(shift->value() * 1000) * 1000;
    QString reason;
    bool possible = false;
    if ((int64_t)base.start + us < 0)
        reason = QT_TRANSLATE_NOOP("qtexteditor", "The start would be before the beginning");
    else
        possible = model->changeSourceTimes(row, base.start + us, base.stop + us, times, reason);
    if (possible)
        showTimes(NULL);
    showResult(possible, reason);
}
/**
    \fn showTimes
    @param typing leave this one alone
*/
void textTimeDialog::showTimes(const QObject *typing)
{
    for (int i = 0; i < 2; i++)
    {
        const timeRow &r = i ? edited : source;
        const uint64_t start = (i ? times.editedStart : times.start) / 1000;
        const uint64_t stop = (i ? times.editedStop : times.stop) / 1000;
        const bool available = !i || times.active || model->isTimeline();
        textTimeEdit *edits[] = {r.start, r.stop, r.duration};
        const uint64_t values[] = {start, stop, stop - start};
        for (int k = 0; k < 3; k++)
        {
            edits[k]->setEnabled(available);
            if (!available)
            {
                const QSignalBlocker blocker(edits[k]);
                edits[k]->clear();
            }
            else if (edits[k] != typing)
            {
                edits[k]->setTime(values[k]);
            }
        }
    }
}
/**
    \fn showResult
*/
void textTimeDialog::showResult(bool possible, const QString &reason)
{
    okButton->setEnabled(possible);
    if (!possible)
        message->setText(QString("<b>%1</b>").arg(reason.toHtmlEscaped()));
    else
        message->setText(times.active ? QString() : textModel::inactiveReason(times.tooShort));
}
// EOF
