#pragma once

// Standalone library search for muzaiten.
//
// Opens the library database directly (app-independent: works whether or not a
// muzaiten instance is running), loads the folded-index cache (or builds it from
// the DB on a miss / --refresh and writes it back), and exposes the in-memory
// SearchIndex. The non-interactive `search <text>` and the interactive fzf
// picker both build on this.

#include "app/StoreFile.h"
#include "search/SearchIndex.h"
#include "search/SearchRecord.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace muzaiten::domain { class CorePath; }

namespace SearchCli {

// Path to the on-disk search cache (shared with the GUI).
std::string cachePath(std::shared_ptr<const muzaiten::domain::CorePath> core = {});

// Delete the cache file. Returns true if a file was removed (false if absent);
// *path receives the cache path either way.
bool clearCache(std::string *path = nullptr, std::shared_ptr<const muzaiten::domain::CorePath> core = {});

struct LoadResult {
    bool ok = false;        // index is populated and queryable
    std::string error;      // populated when ok == false
    bool usedCache = false; // accepted a matching cache
    bool wasStale = false;  // encountered a cache with a different source signature
    bool rebuilt = false;   // built fresh from the DB and (re)wrote the cache
    int trackCount = 0;
    std::string cacheReason;
    std::int64_t sourceRevision = -1;
};

// Populate `index` from a matching cache or a consistent database read snapshot.
// Stale/missing/corrupt caches and forceRefresh trigger a rebuild.
LoadResult loadIndex(const StoreFile &library, Search::SearchIndex &index, bool forceRefresh,
    std::shared_ptr<const muzaiten::domain::CorePath> core = {});

// Like loadIndex, but streams each record to `sink` as it becomes available
// instead of materializing a SearchIndex, so the fzf picker can show rows
// immediately. From a matching cache it streams during deserialization; on a
// miss, stale cache or forceRefresh it streams a database snapshot instead.
LoadResult streamRecords(const StoreFile &library, const std::function<void(const Search::SearchRecord &)> &sink, bool forceRefresh,
    std::shared_ptr<const muzaiten::domain::CorePath> core = {});

} // namespace SearchCli
