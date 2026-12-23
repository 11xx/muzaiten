#pragma once

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "runtime/PlayerSnapshot.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class AppCore;

class SnapshotPublisher final {
public:
    explicit SnapshotPublisher(AppCore &core);
    ~SnapshotPublisher() { m_alive.invalidate(); }

    SnapshotPublisher(const SnapshotPublisher &) = delete;
    SnapshotPublisher &operator=(const SnapshotPublisher &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setHostSink(std::function<bool()> hostHasListeners,
                     std::function<void(Async::Revision)> onRevisionPublished,
                     std::function<void(PlayerSnapshot)> onSnapshot);

    PlayerSnapshot snapshot() const;
    Async::Revision revision() const { return m_revision; }
    Async::Revision queueRevision() const;
    Async::Revision playlistDiffRevision() const { return m_playlistDiff.revision; }
    std::uint64_t playlistDiffComputeCount() const { return m_playlistDiffComputeCount; }
    std::uint64_t snapshotBuildCount() const { return m_snapshotBuildCount; }
    std::uint64_t queueCopyCount() const { return m_queueCopyCount; }
    int resolveOccurrenceRow(const RowRef &row) const;
    bool accepts(const RowRef &row) const;
    bool accepts(const std::vector<RowRef> &rows, Async::Revision revision) const;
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
    void invalidateQueueCache();
    void refreshPlaylistDiffIfNeeded() const;
    std::shared_ptr<const std::vector<Track>> cachedQueueTracks(Async::Revision currentQueueRevision) const;

    AppCore &m_core;
    Async::Revision m_revision = 0;
    Async::Revision m_contentRevision = 1;
    std::uint64_t m_queueResetSerial = 0;
    std::uint64_t m_currentTrackSerial = 1;
    std::uint64_t m_currentTrackUpdateSerial = 0;
    std::uint64_t m_currentIndexSerial = 1;
    bool m_notifyScrobbler = true;
    bool m_userInitiated = false;
    std::string m_technicalInfo;
    std::function<bool()> m_hostHasListeners;
    std::function<void(Async::Revision)> m_onRevisionPublished;
    std::function<void(PlayerSnapshot)> m_onHostSnapshot;
    mutable DerivedValue<PlaylistDiffCounts> m_playlistDiff{};
    mutable bool m_playlistDiffDirty = true;
    mutable std::string m_lastDiffSourceKind;
    mutable std::string m_lastDiffPlayNextBoundaryOcc;
    mutable std::uint64_t m_playlistDiffComputeCount = 0;
    mutable std::shared_ptr<const std::vector<Track>> m_cachedQueueTracks;
    mutable Async::Revision m_cachedQueueRevision = 0;
    mutable Async::Revision m_cachedContentRevision = 0;
    mutable std::uint64_t m_snapshotBuildCount = 0;
    mutable std::uint64_t m_queueCopyCount = 0;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
};
