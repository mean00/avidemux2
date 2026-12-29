/***************************************************************************
    \file  Q_textModel.h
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
#ifndef Q_textModel_h
#define Q_textModel_h

#include <QAbstractTableModel>
#include <memory>
#include <vector>

#include "ADM_textConvert.h"
#include "ADM_textProject.h"

/**
    \class textModel
    \brief One row per appearance of a span in the edited video, a span cut out has a row, too.
           Only the times in the source files are stored, the ones after cutting are always computed.
*/
class textModel : public QAbstractTableModel
{
    Q_OBJECT

  public:
    enum Columns
    {
        colFile = 0,
        colSourceStart,
        colSourceStop,
        colStart,
        colStop,
        colActive,
        colText,
        colCount
    };
    enum Roles
    {
        PlainTextRole = Qt::UserRole,
        ActiveRole
    };
    typedef std::shared_ptr<const ADM_textTrack> TrackRef;
    class sourceFile
    {
      public:
        TrackRef track;    ///< may be empty
        TrackRef original; ///< may be empty
        uint64_t duration;
        sourceFile() : duration(0)
        {
        }
    };
    /// Identifies a span
    class spanId
    {
      public:
        uint32_t file;
        uint32_t order;
        bool operator==(const spanId &other) const
        {
            return file == other.file && order == other.order;
        }
    };

    /// Times of a span and of one of its appearances
    class spanTimes
    {
      public:
        uint64_t start; ///< in the source file
        uint64_t stop;
        bool active;
        bool tooShort;
        uint64_t editedStart; ///< in the edited video, only if active or isTimeline
        uint64_t editedStop;
    };

    textModel(const ADM_textTrackInfo &info, const std::vector<sourceFile> &files, const ListOfTextSegments &segments,
              int64_t shiftUs, QObject *parent = NULL);
    /// For a track using the times of the edited video. It has no source times.
    textModel(const ADM_textTrackInfo &info, const sourceFile &track, int64_t shiftUs, QObject *parent = NULL);
    bool isTimeline(void) const
    {
        return _timeline;
    }

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

    bool isChapters(void) const
    {
        return _info.kind == ADM_TEXT_CHAPTERS;
    }
    spanId rowSpan(int row) const;
    /// Return -1 if there is none
    int findRow(const spanId &id) const;
    /// Start in the edited video, return false if cut out
    bool rowTime(int row, uint64_t *time) const;
    static bool isTimeColumn(int column)
    {
        return column >= colSourceStart && column <= colStop;
    }
    spanTimes rowTimes(int row) const;
    /// Compute what times would be after changing the ones in the source file. Return false and leave times
    /// alone if that is not possible. Nothing is stored.
    bool changeSourceTimes(int row, uint64_t start, uint64_t stop, spanTimes &times, QString &reason) const;
    /// Same with times in the edited video
    bool changeEditedTimes(int row, uint64_t start, uint64_t stop, spanTimes &times, QString &reason) const;
    /// Store times in the source file
    void setTimes(int row, uint64_t start, uint64_t stop);
    QString markup(int row) const;
    bool setMarkup(int row, const QString &text);

    /// Times in the edited video. Stop is updated if the span has to end earlier, ADM_NO_PTS gives the default.
    /// Return the new span in id.
    bool addSpan(uint64_t start, uint64_t &stop, const QString &text, spanId *id);
    /// Add one after an active row
    bool addNext(int row, const QString &text, spanId *id);
    void removeSpans(const std::vector<spanId> &ids);
    void revertSpans(const std::vector<spanId> &ids);
    void revertAll(void);

    bool isModified(void) const;
    const std::vector<sourceFile> &getFiles(void) const
    {
        return _files;
    }
    bool canUndo(void) const
    {
        return !_undo.empty();
    }
    bool canRedo(void) const
    {
        return !_redo.empty();
    }
    void undo(void);
    void redo(void);

    static QString timeToString(uint64_t us);
    static bool stringToTime(const QString &text, uint64_t *us);
    static QString inactiveReason(bool tooShort);

  signals:
    /// The change made by the user is not possible
    void refused(const QString &reason);
    void changed(void);

  protected:
    class rowInfo
    {
      public:
        uint32_t file;
        uint32_t index; ///< in the spans of that file
        uint32_t order;
        bool active;
        bool tooShort;
        uint64_t start; ///< in the edited video, only if active
        uint64_t stop;
        int appearance; ///< which one
        int nbAppearances;
        uint64_t position; ///< sort key
    };
    typedef std::vector<TrackRef> Snapshot;

    ADM_textTrackInfo _info;
    ADM_textParser _parser;
    std::vector<sourceFile> _files;
    std::vector<TrackRef> _initial;
    ListOfTextSegments _segments;
    int64_t _shiftUs;
    bool _timeline;
    std::vector<rowInfo> _rows;
    std::vector<Snapshot> _undo, _redo;
    bool _typing; ///< the last step was a change of the text of _typingSpan
    spanId _typingSpan;

    void computeRows(std::vector<rowInfo> &rows) const;
    void refresh(void);
    Snapshot snapshot(void) const;
    void restore(const Snapshot &snap);
    void remember(void);
    const ADM_textSpan &spanOf(const rowInfo &row) const;
    static int indexOf(const ADM_textTrack *track, uint32_t order);
    uint32_t newOrder(uint32_t file) const;
    void project(const rowInfo &row, const spanTimes &times, ListOfProjectedSpans &projected, bool *tooShort) const;
    uint64_t timelineTime(uint64_t time) const;
    bool refuse(const char *reason);
    QString plainText(const rowInfo &row) const;
};
#endif
