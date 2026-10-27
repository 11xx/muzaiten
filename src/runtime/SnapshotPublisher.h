#pragma once

#include "runtime/PlayerSnapshot.h"
#include <QObject>

class AppCore;

class SnapshotPublisher final : public QObject {
    Q_OBJECT
public:
    explicit SnapshotPublisher(AppCore &core, QObject *parent = nullptr);
    PlayerSnapshot snapshot() const;
    Async::Revision queueRevision() const { return m_queueRevision; }
    bool accepts(const RowRef &row) const;
    bool accepts(const QVector<RowRef> &rows, Async::Revision revision) const;
    void publish();
signals:
    void snapshotChanged(PlayerSnapshot snapshot);
private:
    AppCore &m_core;
    Async::Revision m_revision = 0;
    Async::Revision m_queueRevision = 1;
    Async::Revision m_contentRevision = 1;
    quint64 m_queueResetSerial = 0;
    quint64 m_currentTrackSerial = 1;
    quint64 m_currentTrackUpdateSerial = 0;
    quint64 m_currentIndexSerial = 1;
    bool m_notifyScrobbler = true;
    bool m_userInitiated = false;
    QString m_technicalInfo;
};
