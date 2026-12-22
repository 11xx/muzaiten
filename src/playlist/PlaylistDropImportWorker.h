#pragma once

#include "app/StoreFile.h"
#include "core/Playlist.h"
#include "native/Signal.h"
#include "playlist/PlaylistImport.h"
#include "search/SearchIndex.h"

#include <QSet>
#include <QString>
#include <QVector>

#include <atomic>
#include <memory>
#include <mutex>

class Database;
class PlaylistDatabase;

class PlaylistDropImportWorker {
public:
    PlaylistDropImportWorker(StoreFile dbPath, StoreFile playlistDbPath);
    ~PlaylistDropImportWorker();

    PlaylistDropImportWorker(const PlaylistDropImportWorker &) = delete;
    PlaylistDropImportWorker &operator=(const PlaylistDropImportWorker &) = delete;

    // Thread-safe: asks the run loop to stop after the current entry.
    void requestStop() { m_stop->store(true, std::memory_order_relaxed); }

    // Thread-safe: asks the run loop to stop filling just this playlist (and
    // skip it if it hasn't started yet), leaving the rest of the batch running.
    void skipPlaylist(qint64 playlistId);

    void runFiles(QStringList paths);

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<QVector<Playlist>> playlistsCreated;
    muzaiten::native::Signal<qint64, QVector<PlaylistItem>> itemsCommitted;
    muzaiten::native::Signal<qint64> playlistFinished;
    muzaiten::native::Signal<bool> finished;
    muzaiten::native::Signal<QString> error;

private:
    struct Job {
        qint64 playlistId;
        QVector<PlaylistImport::ImportEntry> entries;
    };

    void run(const QVector<Job> &jobs);
    bool ensureIndex();
    bool isSkipped(qint64 playlistId);
    bool ensurePlaylists();
    bool commitBatch(qint64 playlistId, QVector<PlaylistItem> &items);

    StoreFile m_dbPath;
    Search::SearchIndex m_index;
    bool m_indexBuilt = false;
    Database *m_db = nullptr;  // opened on the worker thread
    StoreFile m_playlistDbPath;
    PlaylistDatabase *m_playlists = nullptr;
    std::shared_ptr<std::atomic_bool> m_stop = std::make_shared<std::atomic_bool>(false);
    std::mutex m_skipMutex;
    QSet<qint64> m_skip;  // playlists to stop filling individually
    muzaiten::native::AliveGuard m_alive;
};
