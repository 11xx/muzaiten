#include "cli/SearchCli.h"

#include "db/Database.h"
#include "native/Crypto.h"
#include "projections/CatalogueCompiler.h"
#include "search/IndexCache.h"
#include "search/SearchRecord.h"
#include "search/SearchSource.h"

#include "native/ScopeGuard.h"

#include <filesystem>

namespace SearchCli {

namespace {

bool fileExists(const QString &p)
{
    std::error_code ec;
    return !p.isEmpty() && std::filesystem::exists(std::filesystem::path(p.toStdString()), ec);
}

bool removeFile(const QString &p)
{
    std::error_code ec;
    return !p.isEmpty() && std::filesystem::remove(std::filesystem::path(p.toStdString()), ec) && !ec;
}

} // namespace

QString cachePath(std::shared_ptr<const muzaiten::domain::CorePath> core)
{
    return Search::scopedCachePath(core.get());
}

bool clearCache(QString *path, std::shared_ptr<const muzaiten::domain::CorePath> core)
{
    const QString file = cachePath(core);
    if (path) {
        *path = file;
    }
    bool removed = fileExists(file) && removeFile(file);
    if (core) {
        const QString catPath = muzaiten::projections::catalogueProjectionPath(*core);
        muzaiten::projections::CatalogueRegistry::invalidate(catPath);
        if (fileExists(catPath) && removeFile(catPath)) removed = true;
    }
    return removed;
}

namespace {

// Drain the streaming cursor synchronously into one vector — the CLI has no
// event loop to interleave with, so a straight read is simplest.
QVector<Search::SearchRecord> readAll(const Database &db, QString *error)
{
    QVector<Search::SearchRecord> all;
    auto cursor = db.beginTrackSearchStream();
    if (!cursor) {
        return all;
    }
    QVector<Search::SearchRecord> batch;
    while (cursor->nextBatch(4096, batch)) {
        all.reserve(all.size() + batch.size());
        for (Search::SearchRecord &rec : batch) {
            all.push_back(std::move(rec));
        }
    }
    if (!cursor->lastError().isEmpty()) {
        *error = cursor->lastError();
        return {};
    }
    return all;
}

} // namespace

LoadResult loadIndex(const StoreFile &library, Search::SearchIndex &index, bool forceRefresh,
    std::shared_ptr<const muzaiten::domain::CorePath> core)
{
    LoadResult result;
    const QString path = QString::fromStdString(library.path());
    if (!fileExists(path)) {
        result.error = QStringLiteral("library database not found at %1").arg(path);
        return result;
    }
    Database db(QStringLiteral("search-load-") + QString::fromStdString(muzaiten::native::randomUuidV4()));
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
            const QString cache = cachePath(core);
            const QString catPath = muzaiten::projections::catalogueProjectionPath(*core);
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
                    result.trackCount = index.size();
                    result.cacheReason = QStringLiteral("hit");
                    result.usedCache = true;
                    result.ok = true;
                    return result;
                }
            }
            auto cached = forceRefresh ? Search::IndexCache::Loaded{} : Search::IndexCache::read(cache);
            result.cacheReason = forceRefresh ? QStringLiteral("forced-refresh") : cached.ok
                ? Search::IndexCache::mismatchReason(cached.signature, current)
                : fileExists(cache) ? QStringLiteral("invalid-cache") : QStringLiteral("missing-cache");
            const bool hit = cached.ok && cached.signature == current;
            auto records = hit ? std::move(cached.records) : source.read([] { return false; });
            db.rollbackTransaction();
            rollback.dismiss();
            auto prepared = hit ? nullptr : Search::IndexCache::prepare(cache, current, records);
            if (Search::liveSignature(db, core.get()) != current)
                throw std::runtime_error("Selected search sources changed during the read");
            if (prepared) prepared->publish();
            index.build(std::move(records));
            result.trackCount = index.size();
            result.usedCache = hit;
            result.wasStale = cached.ok && !hit;
            result.rebuilt = !hit;
            result.ok = true;
        } catch (const std::exception &error) {
            result.error = QString::fromUtf8(error.what());
        }
        return result;
    }
    const auto current = Search::IndexCache::currentSignature(db);
    if (!current.valid()) {
        result.error = QStringLiteral("Search content revision is unavailable");
        return result;
    }
    result.sourceRevision = current.contentRevision;
    result.cacheReason = QStringLiteral("forced-refresh");
    if (!forceRefresh) {
        auto cached = Search::IndexCache::read(cachePath());
        result.cacheReason = cached.ok ? Search::IndexCache::mismatchReason(cached.signature, current)
            : fileExists(cachePath()) ? QStringLiteral("invalid-cache") : QStringLiteral("missing-cache");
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
    if (!result.error.isEmpty()) return result;
    result.trackCount = static_cast<int>(records.size());
    index.build(std::move(records));
    Search::IndexCache::write(cachePath(), current, index.records());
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
    const QString path = QString::fromStdString(library.path());
    if (!fileExists(path)) {
        result.error = QStringLiteral("library database not found at %1").arg(path);
        return result;
    }
    Database db(QStringLiteral("search-stream-") + QString::fromStdString(muzaiten::native::randomUuidV4()));
    if (!db.open(path) || !db.beginTransaction()) {
        result.error = db.lastError();
        return result;
    }
    const auto rollback = muzaiten::native::makeScopeGuard([&db] { db.rollbackTransaction(); });
    const auto current = Search::IndexCache::currentSignature(db);
    if (!current.valid()) {
        result.error = QStringLiteral("Search content revision is unavailable");
        return result;
    }
    result.sourceRevision = current.contentRevision;
    result.cacheReason = QStringLiteral("forced-refresh");
    if (!forceRefresh) {
        Search::CacheSignature cached;
        const bool ok = Search::IndexCache::forEachRecord(cachePath(), &cached,
            [&](Search::SearchRecord record) {
                ++result.trackCount;
                sink(record);
            }, &current, Search::IndexCache::ReadMode::Ephemeral);
        if (ok) {
            result.ok = true;
            result.usedCache = true;
            result.cacheReason = QStringLiteral("hit");
            return result;
        }
        if (result.trackCount > 0) {
            result.error = QStringLiteral("Search cache is corrupt; retry with --refresh");
            return result;
        }
        result.wasStale = cached.valid() && cached != current;
        result.cacheReason = result.wasStale ? Search::IndexCache::mismatchReason(cached, current)
            : fileExists(cachePath()) ? QStringLiteral("invalid-cache") : QStringLiteral("missing-cache");
    }
    QVector<Search::SearchRecord> all;
    auto cursor = db.beginTrackSearchStream();
    QVector<Search::SearchRecord> batch;
    while (cursor->nextBatch(4096, batch)) {
        all.reserve(all.size() + batch.size());
        for (auto &record : batch) {
            sink(record);
            all.push_back(std::move(record));
        }
    }
    if (!cursor->lastError().isEmpty()) {
        result.error = cursor->lastError();
        return result;
    }
    Search::IndexCache::write(cachePath(), current, all);
    result.ok = true;
    result.rebuilt = true;
    result.trackCount = static_cast<int>(all.size());
    return result;
}

} // namespace SearchCli
