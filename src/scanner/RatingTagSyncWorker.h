#pragma once

#include "app/StoreFile.h"

#include "core/Track.h"
#include "fs/LinkRoot.h"
#include "native/Signal.h"

#include <QMetaType>
#include <QString>
#include <QVector>

#include <atomic>

struct RatingTagSyncRequest {
    enum class Scope {
        Track,
        CurrentArtist,
        SavedRatedTracks,
        PendingWrites
    };

    Scope scope = Scope::Track;
    QVector<Track> tracks;
    QVector<LinkRoot> linkRoots;
};

// One per successfully-written file: lets the UI patch the affected rows in
// place instead of re-querying the library after a sync.
struct RatingTagSyncUpdate {
    QString path;
    int effectiveRating0To100 = -1;
};

struct RatingTagSyncSummary {
    int checked = 0;
    int written = 0;
    int noWritablePath = 0;
    int failed = 0;
    QVector<RatingTagSyncUpdate> updates;
};

Q_DECLARE_METATYPE(RatingTagSyncSummary)

class RatingTagSyncWorker final {
public:
    explicit RatingTagSyncWorker(StoreFile databasePath, RatingTagSyncRequest request);

    void run();
    void cancel();

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<int, int, const QString &> progress;
    muzaiten::native::Signal<RatingTagSyncSummary, QString> finished;

private:
    StoreFile m_databasePath;
    RatingTagSyncRequest m_request;
    std::atomic_bool m_cancel = false;
    muzaiten::native::AliveGuard m_alive;
};
