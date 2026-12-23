#pragma once

#include "app/StoreFile.h"
#include "core/Playlist.h"
#include "native/Signal.h"
#include "playlist/PlaylistImport.h"
#include "search/SearchIndex.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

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
    void skipPlaylist(std::int64_t playlistId);

    void runFiles(std::vector<std::string> paths);

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<std::vector<Playlist>> playlistsCreated;
    muzaiten::native::Signal<std::int64_t, std::vector<PlaylistItem>> itemsCommitted;
    muzaiten::native::Signal<std::int64_t> playlistFinished;
    muzaiten::native::Signal<bool> finished;
    muzaiten::native::Signal<std::string> error;

private:
    struct Job {
        std::int64_t playlistId;
        std::vector<PlaylistImport::ImportEntry> entries;
    };

    void run(const std::vector<Job> &jobs);
    bool ensureIndex();
    bool isSkipped(std::int64_t playlistId);
    bool ensurePlaylists();
    bool commitBatch(std::int64_t playlistId, std::vector<PlaylistItem> &items);

    StoreFile m_dbPath;
    Search::SearchIndex m_index;
    bool m_indexBuilt = false;
    Database *m_db = nullptr;  // opened on the worker thread
    StoreFile m_playlistDbPath;
    PlaylistDatabase *m_playlists = nullptr;
    std::shared_ptr<std::atomic_bool> m_stop = std::make_shared<std::atomic_bool>(false);
    std::mutex m_skipMutex;
    std::unordered_set<std::int64_t> m_skip;  // playlists to stop filling individually
    muzaiten::native::AliveGuard m_alive;
};
