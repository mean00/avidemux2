/***************************************************************************
    \file  Q_textModel.cpp
    \brief Table model of the text track editor
 ***************************************************************************/

/***************************************************************************
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 ***************************************************************************/
#include <algorithm>

#include <QBrush>
#include <QPalette>
#include <QRegularExpression>
#include <QStringList>

#include "Q_textModel.h"

#include "ADM_default.h"

#define MAX_UNDO 50
#define NEW_TEXT_DURATION (2 * 1000 * 1000ULL)
#define NEW_TEXT_MIN_DURATION (500 * 1000ULL)

/**
    \fn textModel
*/
textModel::textModel(const ADM_textTrackInfo &info, const std::vector<sourceFile> &files,
                     const ListOfTextSegments &segments, int64_t shiftUs, QObject *parent)
    : QAbstractTableModel(parent), _info(info), _parser(info), _files(files), _segments(segments), _shiftUs(shiftUs),
      _timeline(false), _typing(false)
{
    _typingSpan.file = _typingSpan.order = 0;
    _initial = snapshot();
    computeRows(_rows);
}
textModel::textModel(const ADM_textTrackInfo &info, const sourceFile &track, int64_t shiftUs, QObject *parent)
    : QAbstractTableModel(parent), _info(info), _parser(info), _files(1, track), _shiftUs(shiftUs), _timeline(true),
      _typing(false)
{
    // Same as a single file without any cuts
    ADM_textSegment segment;
    segment.reference = 0;
    segment.refStart = segment.start = 0;
    segment.duration = track.duration;
    _segments.push_back(segment);
    _typingSpan.file = _typingSpan.order = 0;
    _initial = snapshot();
    computeRows(_rows);
}
/**
    \fn timelineTime
    \brief What we show, even if it is beyond the end of the video
*/
uint64_t textModel::timelineTime(uint64_t time) const
{
    const int64_t shifted = (int64_t)time + _shiftUs;
    return shifted > 0 ? shifted : 0;
}
/**
    \fn timeToString
*/
QString textModel::timeToString(uint64_t us)
{
    const uint64_t ms = us / 1000;
    return QString("%1:%2:%3.%4")
        .arg((qulonglong)(ms / 3600000), 2, 10, QChar('0'))
        .arg((qulonglong)(ms / 60000 % 60), 2, 10, QChar('0'))
        .arg((qulonglong)(ms / 1000 % 60), 2, 10, QChar('0'))
        .arg((qulonglong)(ms % 1000), 3, 10, QChar('0'));
}
/**
    \fn stringToTime
    \brief Hours and minutes are optional
*/
bool textModel::stringToTime(const QString &text, uint64_t *us)
{
    static const QRegularExpression expression("^\\s*(?:(?:(\\d{1,3}):)?(\\d{1,4}):)?(\\d{1,6})(?:[.,](\\d{1,6}))?\\s*$");
    const QRegularExpressionMatch match = expression.match(text);
    if (!match.hasMatch())
        return false;
    uint64_t time = match.captured(1).toULongLong() * 3600 + match.captured(2).toULongLong() * 60;
    time = (time + match.captured(3).toULongLong()) * 1000 * 1000;
    if (!match.captured(4).isEmpty())
        time += match.captured(4).leftJustified(6, '0').toULongLong();
    *us = time;
    return true;
}
/**
    \fn inactiveReason
*/
QString textModel::inactiveReason(bool tooShort)
{
    return tooShort ? QString(QT_TRANSLATE_NOOP("qtexteditor", "Less than 100 ms are left after cutting"))
                    : QString(QT_TRANSLATE_NOOP("qtexteditor", "Not part of the edited video"));
}
/**
    \fn indexOf
*/
int textModel::indexOf(const ADM_textTrack *track, uint32_t order)
{
    if (track)
    {
        for (size_t i = 0; i < track->spans.size(); i++)
        {
            if (track->spans[i].order == order)
                return (int)i;
        }
    }
    return -1;
}
/**
    \fn spanOf
*/
const ADM_textSpan &textModel::spanOf(const rowInfo &row) const
{
    return _files[row.file].track->spans[row.index];
}
/**
    \fn computeRows
    \brief Sorted by the start in the edited video. Inactive ones stay next to their neighbour in the source file.
*/
void textModel::computeRows(std::vector<rowInfo> &rows) const
{
    rows.clear();
    for (size_t f = 0; f < _files.size(); f++)
    {
        if (!_files[f].track)
            continue;
        const size_t first = rows.size();
        const ListOfTextSpans &spans = _files[f].track->spans;
        std::vector<bool> tooShort;
        ListOfProjectedSpans projected;
        ADM_projectText(*_files[f].track, (uint32_t)f, _segments, _shiftUs, projected, &tooShort);
        std::stable_sort(projected.begin(), projected.end(),
                         [](const ADM_projectedSpan &a, const ADM_projectedSpan &b) {
                             return a.index != b.index ? a.index < b.index : a.start < b.start;
                         });
        size_t next = 0;
        for (size_t i = 0; i < spans.size(); i++)
        {
            size_t last = next;
            while (last < projected.size() && projected[last].index == i)
                last++;
            rowInfo row;
            row.file = (uint32_t)f;
            row.index = (uint32_t)i;
            row.order = spans[i].order;
            row.active = last > next;
            row.tooShort = i < tooShort.size() && tooShort[i];
            row.start = row.stop = 0;
            row.appearance = 0;
            row.nbAppearances = (int)(last - next);
            if (!row.active)
                rows.push_back(row);
            for (; next < last; next++)
            {
                row.start = projected[next].start;
                row.stop = projected[next].stop;
                rows.push_back(row);
                row.appearance++;
            }
        }
        // Before the first active one there is nothing but the one after
        uint64_t position = ADM_NO_PTS;
        for (size_t i = first; i < rows.size() && position == ADM_NO_PTS; i++)
        {
            if (rows[i].active)
                position = rows[i].start;
        }
        for (size_t i = first; i < rows.size(); i++)
        {
            if (rows[i].active && !rows[i].appearance)
                position = rows[i].start;
            rows[i].position = rows[i].active ? rows[i].start : position;
        }
    }
    std::stable_sort(rows.begin(), rows.end(),
                     [](const rowInfo &a, const rowInfo &b) { return a.position < b.position; });
}
/**
    \fn refresh
    \brief To be called after any change. Selection and scroll position are lost only if needed.
*/
void textModel::refresh(void)
{
    std::vector<rowInfo> rows;
    computeRows(rows);
    bool same = rows.size() == _rows.size();
    for (size_t i = 0; same && i < rows.size(); i++)
        same = rows[i].file == _rows[i].file && rows[i].order == _rows[i].order;
    if (same)
    {
        _rows.swap(rows);
        if (!_rows.empty())
            emit dataChanged(index(0, 0), index((int)_rows.size() - 1, colCount - 1));
    }
    else
    {
        beginResetModel();
        _rows.swap(rows);
        endResetModel();
    }
    emit changed();
}
/**
    \fn snapshot
*/
textModel::Snapshot textModel::snapshot(void) const
{
    Snapshot snap;
    for (size_t i = 0; i < _files.size(); i++)
        snap.push_back(_files[i].track);
    return snap;
}
/**
    \fn restore
*/
void textModel::restore(const Snapshot &snap)
{
    // Rows refer to spans, both must change together
    std::vector<rowInfo> rows;
    beginResetModel();
    for (size_t i = 0; i < _files.size(); i++)
        _files[i].track = snap[i];
    computeRows(rows);
    _rows.swap(rows);
    endResetModel();
    _typing = false;
    emit changed();
}
/**
    \fn remember
    \brief To be called before any change
*/
void textModel::remember(void)
{
    _undo.push_back(snapshot());
    if (_undo.size() > MAX_UNDO)
        _undo.erase(_undo.begin());
    _redo.clear();
    _typing = false;
}
/**
    \fn undo
*/
void textModel::undo(void)
{
    if (_undo.empty())
        return;
    _redo.push_back(snapshot());
    const Snapshot snap = _undo.back();
    _undo.pop_back();
    restore(snap);
}
/**
    \fn redo
*/
void textModel::redo(void)
{
    if (_redo.empty())
        return;
    _undo.push_back(snapshot());
    const Snapshot snap = _redo.back();
    _redo.pop_back();
    restore(snap);
}
/**
    \fn isModified
*/
bool textModel::isModified(void) const
{
    return snapshot() != _initial;
}
/**
    \fn refuse
*/
bool textModel::refuse(const char *reason)
{
    emit refused(QString::fromUtf8(reason));
    return false;
}
/**
    \fn rowCount
*/
int textModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : (int)_rows.size();
}
/**
    \fn columnCount
*/
int textModel::columnCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : (int)colCount;
}
/**
    \fn headerData
*/
QVariant textModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (role != Qt::DisplayRole)
        return QVariant();
    if (orientation == Qt::Vertical)
        return section + 1;
    switch (section)
    {
    case colFile:
        return QString(QT_TRANSLATE_NOOP("qtexteditor", "File"));
    case colSourceStart:
        return QString(QT_TRANSLATE_NOOP("qtexteditor", "Source start"));
    case colSourceStop:
        return QString(QT_TRANSLATE_NOOP("qtexteditor", "Source end"));
    case colStart:
        return QString(QT_TRANSLATE_NOOP("qtexteditor", "Start after cuts"));
    case colStop:
        return QString(QT_TRANSLATE_NOOP("qtexteditor", "End after cuts"));
    case colActive:
        return QString(QT_TRANSLATE_NOOP("qtexteditor", "Active"));
    case colText:
        return QString(QT_TRANSLATE_NOOP("qtexteditor", "Text"));
    default:
        return QVariant();
    }
}
/**
    \fn plainText
*/
QString textModel::plainText(const rowInfo &row) const
{
    const std::string &payload = spanOf(row).payload;
    if (isChapters())
        return QString::fromUtf8(payload.data(), (int)payload.size());
    ADM_styledText text;
    if (!_parser.parse(payload, text))
        return QString();
    const std::string plain = text.plain();
    return QString::fromUtf8(plain.data(), (int)plain.size());
}
/**
    \fn data
*/
QVariant textModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() >= (int)_rows.size())
        return QVariant();
    const rowInfo &row = _rows[index.row()];
    const ADM_textSpan &span = spanOf(row);

    switch (role)
    {
    case ActiveRole:
        return row.active;
    case Qt::ForegroundRole:
        return row.active ? QVariant() : QVariant(QPalette().brush(QPalette::Disabled, QPalette::Text));
    case Qt::ToolTipRole:
        if (index.column() == colText)
            return plainText(row).toHtmlEscaped();
        if (!row.active)
            return inactiveReason(row.tooShort);
        if (row.nbAppearances > 1)
            return QString(QT_TRANSLATE_NOOP("qtexteditor", "Appears %1 times in the edited video, changing one of "
                                                            "them changes all"))
                .arg(row.nbAppearances);
        return QVariant();
    case PlainTextRole:
        return plainText(row);
    case Qt::DisplayRole:
        switch (index.column())
        {
        case colFile:
            return row.file + 1;
        case colSourceStart:
            return _timeline ? QString() : timeToString(span.start);
        case colSourceStop:
            return _timeline ? QString() : timeToString(span.stop);
        case colStart:
            if (_timeline)
                return timeToString(timelineTime(span.start));
            return row.active ? timeToString(row.start) : QString();
        case colStop:
            if (_timeline)
                return timeToString(timelineTime(span.stop));
            return row.active ? timeToString(row.stop) : QString();
        case colActive:
            if (!row.active)
                return QString(QT_TRANSLATE_NOOP("qtexteditor", "No"));
            if (row.nbAppearances > 1)
                return QString(QT_TRANSLATE_NOOP("qtexteditor", "Yes (%1 of %2)"))
                    .arg(row.appearance + 1)
                    .arg(row.nbAppearances);
            return QString(QT_TRANSLATE_NOOP("qtexteditor", "Yes"));
        case colText:
            return plainText(row).simplified().left(300);
        default:
            break;
        }
        break;
    default:
        break;
    }
    return QVariant();
}
/**
    \fn rowTimes
*/
textModel::spanTimes textModel::rowTimes(int row) const
{
    const rowInfo &info = _rows[row];
    spanTimes times;
    times.start = spanOf(info).start;
    times.stop = spanOf(info).stop;
    times.active = info.active;
    times.tooShort = info.tooShort;
    times.editedStart = _timeline ? timelineTime(times.start) : info.start;
    times.editedStop = _timeline ? timelineTime(times.stop) : info.stop;
    return times;
}
/**
    \fn project
    \brief Find out where the span would be in the edited video
*/
void textModel::project(const rowInfo &row, const spanTimes &times, ListOfProjectedSpans &projected,
                        bool *tooShort) const
{
    ADM_textTrack test;
    test.info = _info;
    test.spans.push_back(spanOf(row));
    test.spans[0].start = times.start;
    test.spans[0].stop = times.stop;
    std::vector<bool> dropped;
    ADM_projectText(test, row.file, _segments, _shiftUs, projected, &dropped);
    *tooShort = dropped[0];
}
/**
    \fn changeSourceTimes
*/
bool textModel::changeSourceTimes(int row, uint64_t start, uint64_t stop, spanTimes &times, QString &reason) const
{
    if (start >= stop)
    {
        reason = QT_TRANSLATE_NOOP("qtexteditor", "The start must be before the end");
        return false;
    }
    const rowInfo &info = _rows[row];
    ListOfProjectedSpans projected;
    times.start = start;
    times.stop = stop;
    project(info, times, projected, &times.tooShort);
    times.active = !projected.empty();
    if (_timeline)
    {
        times.editedStart = timelineTime(start);
        times.editedStop = timelineTime(stop);
        return true;
    }
    // If there are several appearances, stay with the one of this row
    const int64_t expected = (int64_t)info.start + ((int64_t)start - (int64_t)spanOf(info).start);
    int64_t best = -1;
    for (size_t i = 0; i < projected.size(); i++)
    {
        const int64_t distance = qAbs((int64_t)projected[i].start - expected);
        if (best >= 0 && distance >= best)
            continue;
        best = distance;
        times.editedStart = projected[i].start;
        times.editedStop = projected[i].stop;
    }
    return true;
}
/**
    \fn changeEditedTimes
    \brief Find out which source times give the requested ones
*/
bool textModel::changeEditedTimes(int row, uint64_t start, uint64_t stop, spanTimes &times, QString &reason) const
{
    const rowInfo &info = _rows[row];
    if (start >= stop)
    {
        reason = QT_TRANSLATE_NOOP("qtexteditor", "The start must be before the end");
        return false;
    }
    if (_timeline)
    {
        if ((start != times.editedStart && (int64_t)start < _shiftUs) || (int64_t)stop < _shiftUs)
        {
            reason = QT_TRANSLATE_NOOP("qtexteditor", "This is not possible with the shift of the track");
            return false;
        }
        return changeSourceTimes(row, start != times.editedStart ? start - _shiftUs : times.start,
                                 stop != times.editedStop ? stop - _shiftUs : times.stop, times, reason);
    }
    // The part of a span which has been cut out must not get lost by changing the other end
    spanTimes wanted = times;
    if ((start != times.editedStart &&
         !ADM_unprojectTime(_segments, info.file, start, false, _shiftUs, &wanted.start)) ||
        (stop != times.editedStop && !ADM_unprojectTime(_segments, info.file, stop, true, _shiftUs, &wanted.stop)))
    {
        reason = QT_TRANSLATE_NOOP("qtexteditor", "There is no video or it comes from another file at that time");
        return false;
    }
    // Make sure we get what the user wants to have
    ListOfProjectedSpans projected;
    if (wanted.start < wanted.stop)
        project(info, wanted, projected, &wanted.tooShort);
    for (size_t i = 0; i < projected.size(); i++)
    {
        if (projected[i].start != start || projected[i].stop != stop)
            continue;
        wanted.active = true;
        wanted.editedStart = start;
        wanted.editedStop = stop;
        times = wanted;
        return true;
    }
    reason = QT_TRANSLATE_NOOP("qtexteditor", "This is not possible with the current cuts");
    return false;
}
/**
    \fn setTimes
*/
void textModel::setTimes(int rowIndex, uint64_t start, uint64_t stop)
{
    const rowInfo row = _rows[rowIndex];
    if (start >= stop || (start == spanOf(row).start && stop == spanOf(row).stop))
        return;
    remember();
    std::shared_ptr<ADM_textTrack> track(new ADM_textTrack(*_files[row.file].track));
    ADM_textSpan &span = track->spans[row.index];
    const uint64_t before = span.start;
    span.start = start;
    span.stop = stop;
    if (isChapters() && start != before)
    {
        // No hole between this one and the previous one
        for (size_t i = 0; i < track->spans.size(); i++)
        {
            ADM_textSpan &previous = track->spans[i];
            if (i != row.index && previous.stop == before && previous.start < start)
                previous.stop = start;
        }
    }
    track->sort();
    // The spans may have a new order now, see restore
    Snapshot snap = snapshot();
    snap[row.file] = track;
    if (start == before)
    {
        _files[row.file].track = track;
        refresh();
    }
    else
    {
        restore(snap);
    }
}
/**
    \fn rowSpan
*/
textModel::spanId textModel::rowSpan(int row) const
{
    spanId id;
    id.file = _rows[row].file;
    id.order = _rows[row].order;
    return id;
}
/**
    \fn findRow
*/
int textModel::findRow(const spanId &id) const
{
    for (size_t i = 0; i < _rows.size(); i++)
    {
        if (_rows[i].file == id.file && _rows[i].order == id.order)
            return (int)i;
    }
    return -1;
}
/**
    \fn rowTime
*/
bool textModel::rowTime(int row, uint64_t *time) const
{
    *time = _rows[row].start;
    return _rows[row].active;
}
/**
    \fn markup
*/
QString textModel::markup(int row) const
{
    const std::string text = ADM_textGetMarkup(_info, spanOf(_rows[row]).payload);
    return QString::fromUtf8(text.data(), (int)text.size());
}
/**
    \fn setMarkup
    \brief Called for every key pressed, all of them together are one undo step
*/
bool textModel::setMarkup(int row, const QString &text)
{
    if (text == markup(row))
        return false;
    const rowInfo info = _rows[row];
    const spanId id = rowSpan(row);
    if (!_typing || !(_typingSpan == id))
        remember();
    _typing = true;
    _typingSpan = id;

    TrackRef &current = _files[info.file].track;
    if (current.use_count() > 1)
        current = TrackRef(new ADM_textTrack(*current));
    ADM_textSpan &span = const_cast<ADM_textTrack *>(current.get())->spans[info.index];
    span.payload = ADM_textSetMarkup(_info, span.payload, text.toUtf8().toStdString());
    for (size_t i = 0; i < _rows.size(); i++)
    {
        if (_rows[i].file == info.file && _rows[i].index == info.index)
            emit dataChanged(index((int)i, colText), index((int)i, colText));
    }
    emit changed();
    return true;
}
/**
    \fn newOrder
    \brief Never use a number again
*/
uint32_t textModel::newOrder(uint32_t file) const
{
    const sourceFile &f = _files[file];
    uint32_t order = f.original ? (uint32_t)f.original->spans.size() : 0;
    for (size_t i = 0; f.track && i < f.track->spans.size(); i++)
        order = std::max(order, f.track->spans[i].order + 1);
    return order;
}
/**
    \fn addSpan
*/
bool textModel::addSpan(uint64_t start, uint64_t &stop, const QString &text, spanId *id)
{
    uint32_t ref;
    uint64_t sourceStart, sourceStop, end = stop;
    if (stop == ADM_NO_PTS && !isChapters())
        end = start + NEW_TEXT_DURATION;
    if (!ADM_unprojectRange(_segments, start, end, _shiftUs, &ref, &sourceStart, &sourceStop) || ref >= _files.size())
        return refuse(QT_TRANSLATE_NOOP("qtexteditor", "There is no video at that time"));
    if (stop != ADM_NO_PTS)
        stop = end;

    const sourceFile &file = _files[ref];
    std::shared_ptr<ADM_textTrack> track(file.track ? new ADM_textTrack(*file.track) : new ADM_textTrack);
    track->info = _info;
    id->file = ref;
    id->order = newOrder(ref);
    const std::string payload = ADM_textSetMarkup(_info, std::string(), text.toUtf8().toStdString());
    if (isChapters())
    {
        if (!ADM_addChapter(*track, sourceStart, file.duration, id->order, payload, sourceStop))
            return refuse(QT_TRANSLATE_NOOP("qtexteditor", "There is a chapter already"));
    }
    else
    {
        ADM_textSpan span;
        span.start = sourceStart;
        span.stop = sourceStop;
        span.order = id->order;
        span.payload = payload;
        track->spans.push_back(span);
        track->sort();
    }
    remember();
    Snapshot snap = snapshot();
    snap[ref] = track;
    restore(snap);
    return true;
}
/**
    \fn addNext
    \brief Subtitles start where the one of the row ends. Chapters usually have no gap in between, split them then.
*/
bool textModel::addNext(int row, const QString &text, spanId *id)
{
    const spanTimes times = rowTimes(row);
    const uint64_t end = _segments.empty() ? 0 : _segments.back().start + _segments.back().duration;
    const uint64_t after = isChapters() ? times.editedStart + 1 : times.editedStop;
    uint64_t next = end;
    for (int i = 0; i < (int)_rows.size(); i++)
    {
        const spanTimes other = rowTimes(i);
        if (other.active && other.editedStart >= after)
            next = std::min(next, other.editedStart);
    }
    uint64_t start = times.editedStop, stop = ADM_NO_PTS;
    if (isChapters())
    {
        if (start >= next)
            start = times.editedStart + (next - times.editedStart) / 2;
    }
    else
    {
        stop = start + NEW_TEXT_DURATION;
        // Better overlap than being too short to be read
        if (next >= start + NEW_TEXT_MIN_DURATION)
            stop = std::min(stop, next);
        stop = std::min(stop, end);
    }
    return addSpan(start, stop, text, id);
}
/**
    \fn removeSpans
*/
void textModel::removeSpans(const std::vector<spanId> &ids)
{
    Snapshot snap = snapshot();
    for (size_t f = 0; f < _files.size(); f++)
    {
        std::vector<uint32_t> orders;
        for (size_t i = 0; i < ids.size(); i++)
        {
            if (ids[i].file == f)
                orders.push_back(ids[i].order);
        }
        if (orders.empty() || !snap[f])
            continue;
        std::sort(orders.begin(), orders.end());
        std::shared_ptr<ADM_textTrack> track(new ADM_textTrack);
        track->info = snap[f]->info;
        const ListOfTextSpans &spans = snap[f]->spans;
        for (size_t i = 0; i < spans.size(); i++)
        {
            if (!std::binary_search(orders.begin(), orders.end(), spans[i].order))
            {
                track->spans.push_back(spans[i]);
                continue;
            }
            // The previous chapter takes over
            if (isChapters() && !track->spans.empty() && track->spans.back().stop == spans[i].start)
                track->spans.back().stop = spans[i].stop;
        }
        snap[f] = track;
    }
    if (snap == snapshot())
        return;
    remember();
    restore(snap);
}
/**
    \fn revertSpans
*/
void textModel::revertSpans(const std::vector<spanId> &ids)
{
    Snapshot snap = snapshot();
    for (size_t i = 0; i < ids.size(); i++)
    {
        const sourceFile &file = _files[ids[i].file];
        const int from = indexOf(file.original.get(), ids[i].order);
        const int to = indexOf(snap[ids[i].file].get(), ids[i].order);
        if (from < 0 || to < 0) // added by the user
            continue;
        const ADM_textSpan &a = file.original->spans[from];
        const ADM_textSpan &b = snap[ids[i].file]->spans[to];
        if (a.start == b.start && a.stop == b.stop && a.payload == b.payload)
            continue;
        std::shared_ptr<ADM_textTrack> track(new ADM_textTrack(*snap[ids[i].file]));
        track->spans[to] = a;
        track->sort();
        snap[ids[i].file] = track;
    }
    if (snap == snapshot())
        return;
    remember();
    restore(snap);
}
/**
    \fn revertAll
*/
void textModel::revertAll(void)
{
    Snapshot snap;
    for (size_t i = 0; i < _files.size(); i++)
        snap.push_back(_files[i].original);
    if (snap == snapshot())
        return;
    remember();
    restore(snap);
}
// EOF
