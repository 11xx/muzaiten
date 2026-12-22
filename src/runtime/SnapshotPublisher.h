#pragma once

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "runtime/PlayerSnapshot.h"
#include <vector>

class AppCore;

class SnapshotPublisher final {
public:
    explicit SnapshotPublisher(AppCore &core);
    ~SnapshotPublisher() { m_alive.invalidate(); }

    SnapshotPublisher(const SnapshotPublisher &) = delete;
    SnapshotPublisher &operator=(const SnapshotPublisher &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    PlayerSnapshot snapshot() const;
    Async::Revision revision() const { return m_revision; }
    Async::Revision queueRevision() const;
    Async::Revision playlistDiffRevision() const { return m_playlistDiff.revision; }
    quint64 playlistDiffComputeCount() const { return m_playlistDiffComputeCount; }
    int resolveOccurrenceRow(const RowRef &row) const;
    bool accepts(const RowRef &row) const;
    bool accepts(const QVector<RowRef> &rows, Async::Revision revision) const;
    void publish();

    muzaiten::native::Signal<PlayerSnapshot> snapshotChanged;

private:
    struct PlaylistDiffCounts {
        int added = 0;
        int removed = 0;
        int moved = 0;
        int ephemeral = 0;
        bool operator==(const PlaylistDiffCounts &) const = default;
    };
    void invalidatePlaylistDiff();
    void refreshPlaylistDiffIfNeeded() const;

    AppCore &m_core;
    Async::Revision m_revision = 0;
    Async::Revision m_contentRevision = 1;
    quint64 m_queueResetSerial = 0;
    quint64 m_currentTrackSerial = 1;
    quint64 m_currentTrackUpdateSerial = 0;
    quint64 m_currentIndexSerial = 1;
    bool m_notifyScrobbler = true;
    bool m_userInitiated = false;
    QString m_technicalInfo;
    mutable DerivedValue<PlaylistDiffCounts> m_playlistDiff{};
    mutable bool m_playlistDiffDirty = true;
    mutable QString m_lastDiffSourceKind;
    mutable QString m_lastDiffPlayNextBoundaryOcc;
    mutable quint64 m_playlistDiffComputeCount = 0;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
};
