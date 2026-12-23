#pragma once

#include "app/StoreFile.h"
#include "native/Signal.h"

// Background matcher for playlist imports. Builds the search index once from
// the library DB, then resolves a whole batch of ImportEntry rows through
// PlaylistMatcher, emitting progress along the way.

#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistMatcher.h"
#include "playlist/PlaylistParseWorker.h"
#include "search/SearchIndex.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

class Database;

// One resolved import row: the source entry plus the matcher's verdict.
struct PlaylistImportMatch {
    PlaylistImport::ImportEntry entry;
    PlaylistMatcher::Outcome outcome;
};

class PlaylistImportWorker {
public:
    explicit PlaylistImportWorker(StoreFile dbPath);
    ~PlaylistImportWorker();

    PlaylistImportWorker(const PlaylistImportWorker &) = delete;
    PlaylistImportWorker &operator=(const PlaylistImportWorker &) = delete;

    void requestInterruption() { m_interrupted.store(true, std::memory_order_release); }

    void matchEntries(std::uint64_t generation, std::vector<PlaylistImport::ImportEntry> entries,
                      bool exactOnly, const PlaylistImportCancellation &cancelled);

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<std::uint64_t, int, int> progress;
    muzaiten::native::Signal<std::uint64_t, PlaylistImportMatch> matched;
    muzaiten::native::Signal<std::uint64_t> finished;
    muzaiten::native::Signal<std::uint64_t, std::string> error;

private:
    bool ensureIndex(std::uint64_t generation, const PlaylistImportCancellation &cancelled);

    StoreFile m_dbPath;
    Search::SearchIndex m_index;
    bool m_indexBuilt = false;
    Database *m_db = nullptr;  // opened on the worker thread
    std::atomic<bool> m_interrupted{false};
    muzaiten::native::AliveGuard m_alive;
};
