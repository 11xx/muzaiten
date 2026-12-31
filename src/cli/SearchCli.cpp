#include "cli/SearchCli.h"

#include "db/Database.h"
#include "domain/CoreStore.h"
#include "native/Crypto.h"
#include "native/ScopeGuard.h"
#include "projections/CatalogueCompiler.h"
#include "search/IndexCache.h"
#include "search/SearchRecord.h"
#include "search/SearchSource.h"

#include <filesystem>
#include <format>

namespace SearchCli {

namespace {

bool fileExists(const std::string &p)
{
    std::error_code ec;
    return !p.empty() && std::filesystem::exists(std::filesystem::path(p), ec);
}

bool removeFile(const std::string &p)
{
    std::error_code ec;
    return !p.empty() && std::filesystem::remove(std::filesystem::path(p), ec) && !ec;
}

// Drain the streaming cursor synchronously into one vector: the CLI has no
// event loop to interleave with, so a straight read is simplest.
std::vector<Search::SearchRecord> readAll(const Database &db, std::string *error)
{
    std::vector<Search::SearchRecord> all;
    auto cursor = db.beginTrackSearchStream();
    if (!cursor) {
        return all;
    }
    std::vector<Search::SearchRecord> batch;
    while (cursor->nextBatch(4096, batch)) {
        all.reserve(all.size() + batch.size());
        for (Search::SearchRecord &rec : batch) {
            all.push_back(std::move(rec));
        }
    }
    if (!cursor->lastError().empty()) {
        *error = cursor->lastError();
        return {};
    }
    return all;
}

} // namespace

std::string cachePath(std::shared_ptr<const muzaiten::domain::CorePath> core)
{
    return Search::scopedCachePath(core.get());
}

bool clearCache(std::string *path, std::shared_ptr<const muzaiten::domain::CorePath> core)
{
    const std::string file = Search::scopedCachePath(core.get());
    if (path) {
        *path = file;
    }
    bool removed = fileExists(file) && removeFile(file);
    if (core) {
        const std::string catPath = muzaiten::projections::catalogueProjectionPath(*core);
        muzaiten::projections::CatalogueRegistry::invalidate(catPath);
        if (fileExists(catPath) && removeFile(catPath)) removed = true;
    }
    return removed;
}

LoadResult loadIndex(const StoreFile &library, Search::SearchIndex &index, bool forceRefresh,
    std::shared_ptr<const muzaiten::domain::CorePath> core)
{
    LoadResult result;
    const std::string &path = library.path();
    if (!fileExists(path)) {
        result.error = std::format("library database not found at {}", path);
        return result;
    }
    Database db("search-load-" + muzaiten::native::randomUuidV4());
    if (!(core ? db.openReadOnly(path) : db.open(path)) || !db.beginTransaction()) {
        result.error = db.lastError();
        return result;
    }
    auto rollback = muzaiten::native::makeScopeGuard([&db] { db.rollbackTransaction(); });
    if (core) {
        try {
            const Search::SelectedSearchSource source(db, *core);
            const auto current = source.signature();
            if (!current.valid()) throw std::runtime_error("Selected search content revision is unavailable");
            result.sourceRevision = current.catalogueRevision;
            // Rating edits do not move the revision that keeps a saved index current.
            const auto store = muzaiten::domain::CoreStore::open(*core);
            if (!store) throw std::runtime_error(store.error().detail);
            const auto ratings = Search::readStoredRatings(*store);
            const std::string cache = Search::scopedCachePath(core.get());
            const std::string catPath = muzaiten::projections::catalogueProjectionPath(*core);
            const std::string expectedStamp = muzaiten::projections::catalogueStampFromSignature(current);
            bool legacyDisagrees = false;
            if (!forceRefresh && fileExists(cache)) {
                Search::CacheSignature legacySig;
                legacyDisagrees = !Search::IndexCache::readHeaderSignature(cache, &legacySig) || legacySig != current;
            }
            if (!forceRefresh && !legacyDisagrees && !expectedStamp.empty()) {
                auto mapped = muzaiten::projections::CatalogueRegistry::openCached(catPath, expectedStamp);
                if (mapped) {
                    db.rollbackTransaction();
                    rollback.dismiss();
                    index.attachMapped(std::move(mapped));
                    index.applyStoredRatings(ratings);
                    result.trackCount = index.size();
                    result.cacheReason = "hit";
                    result.usedCache = true;
                    result.ok = true;
                    return result;
                }
            }
            auto cached = forceRefresh ? Search::IndexCache::Loaded{} : Search::IndexCache::read(cache);
            result.cacheReason = forceRefresh ? std::string("forced-refresh") : cached.ok
                ? Search::IndexCache::mismatchReason(cached.signature, current)
                : fileExists(cache) ? std::string("invalid-cache") : std::string("missing-cache");
            const bool hit = cached.ok && cached.signature == current;
            auto records = hit ? std::move(cached.records) : source.read([] { return false; });
            db.rollbackTransaction();
            rollback.dismiss();
            auto prepared = hit ? nullptr : Search::IndexCache::prepare(cache, current, records);
            if (Search::liveSignature(db, core.get()) != current)
                throw std::runtime_error("Selected search sources changed during the read");
            if (prepared) prepared->publish();
            index.build(std::move(records));
            if (hit) index.applyStoredRatings(ratings);
            result.trackCount = index.size();
            result.usedCache = hit;
            result.wasStale = cached.ok && !hit;
            result.rebuilt = !hit;
            result.ok = true;
        } catch (const std::exception &error) {
            result.error = error.what();
        }
        return result;
    }
    const auto current = Search::IndexCache::currentSignature(db);
    if (!current.valid()) {
        result.error = "Search content revision is unavailable";
        return result;
    }
    result.sourceRevision = current.contentRevision;
    result.cacheReason = "forced-refresh";
    const std::string cache = Search::scopedCachePath(nullptr);
    if (!forceRefresh) {
        auto cached = Search::IndexCache::read(cache);
        result.cacheReason = cached.ok ? Search::IndexCache::mismatchReason(cached.signature, current)
            : fileExists(cache) ? std::string("invalid-cache") : std::string("missing-cache");
        if (cached.ok && cached.signature == current) {
            result.usedCache = true;
            index.build(std::move(cached.records));
            result.ok = true;
            result.trackCount = index.size();
            return result;
        }
        result.wasStale = cached.ok;
    }
    auto records = readAll(db, &result.error);
    if (!result.error.empty()) return result;
    result.trackCount = static_cast<int>(records.size());
    index.build(std::move(records));
    Search::IndexCache::write(cache, current, index.records());
    result.ok = true;
    result.rebuilt = true;
    return result;
}

LoadResult streamRecords(const StoreFile &library, const std::function<void(const Search::SearchRecord &)> &sink, bool forceRefresh,
    std::shared_ptr<const muzaiten::domain::CorePath> core)
{
    if (core) {
        Search::SearchIndex index;
        auto result = loadIndex(library, index, forceRefresh, core);
        if (result.ok) {
            for (const auto &record : index.records()) sink(record);
        }
        return result;
    }
    LoadResult result;
    const std::string &path = library.path();
    if (!fileExists(path)) {
        result.error = std::format("library database not found at {}", path);
        return result;
    }
    Database db("search-stream-" + muzaiten::native::randomUuidV4());
    if (!db.open(path) || !db.beginTransaction()) {
        result.error = db.lastError();
        return result;
    }
    const auto rollback = muzaiten::native::makeScopeGuard([&db] { db.rollbackTransaction(); });
    const auto current = Search::IndexCache::currentSignature(db);
    if (!current.valid()) {
        result.error = "Search content revision is unavailable";
        return result;
    }
    result.sourceRevision = current.contentRevision;
    result.cacheReason = "forced-refresh";
    const std::string cache = Search::scopedCachePath(nullptr);
    if (!forceRefresh) {
        Search::CacheSignature cached;
        const bool ok = Search::IndexCache::forEachRecord(cache, &cached,
            [&](Search::SearchRecord record) {
                ++result.trackCount;
                sink(record);
            }, &current, Search::IndexCache::ReadMode::Ephemeral);
        if (ok) {
            result.ok = true;
            result.usedCache = true;
            result.cacheReason = "hit";
            return result;
        }
        if (result.trackCount > 0) {
            result.error = "Search cache is corrupt; retry with --refresh";
            return result;
        }
        result.wasStale = cached.valid() && cached != current;
        result.cacheReason = result.wasStale ? Search::IndexCache::mismatchReason(cached, current)
            : fileExists(cache) ? std::string("invalid-cache") : std::string("missing-cache");
    }
    std::vector<Search::SearchRecord> all;
    auto cursor = db.beginTrackSearchStream();
    std::vector<Search::SearchRecord> batch;
    while (cursor->nextBatch(4096, batch)) {
        all.reserve(all.size() + batch.size());
        for (auto &record : batch) {
            sink(record);
            all.push_back(std::move(record));
        }
    }
    if (!cursor->lastError().empty()) {
        result.error = cursor->lastError();
        return result;
    }
    Search::IndexCache::write(cache, current, all);
    result.ok = true;
    result.rebuilt = true;
    result.trackCount = static_cast<int>(all.size());
    return result;
}

} // namespace SearchCli
