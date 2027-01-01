#include "runtime/LibraryReader.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "runtime/CoreErrorClassify.h"
#include "runtime/HistoryFilterIndex.h"
#include "runtime/LocalCatalogue.h"

#include "app/LegacyConversion.h"
#include "core/AllocatorTuning.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "core/MediaRef.h"
#include "core/ScanReadWitness.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "native/Crypto.h"
#include "native/SqliteDb.h"
#include "core/MetadataBlob.h"
#include "domain/CoreStore.h"
#include "domain/PortableReadBarrier.h"
#include "domain/FilePlacementsSql.h"
#include "domain/HistoryStore.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ServiceRouting.h"
#include "features/FeatureStore.h"
#include "musicdata/ReaderRules.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"
#include "projections/CatalogueCompiler.h"
#include "projections/HistoryAffinityProjection.h"
#include "reco/SelectedRadioLibrary.h"
#include "search/SearchSource.h"
#include "scanner/DirectoryExclusion.h"
#include "scrobble/ListenHistoryStore.h"


#include <mutex>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <sys/stat.h>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {
using namespace LocalCatalogue;

template<class T>
T requireCoreRead(muzaiten::domain::CoreResult<T> result, const std::string &operation = "library_read")
{
    if (!result) throw AsyncStoreRejection(Async::errorFromCore(result.error(), operation));
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

} // namespace

struct LibraryReader::CoreCache final {
    struct Handle {
        muzaiten::domain::CoreStore &core;
        muzaiten::domain::CoreStore::ReadSnapshotScope snapshot;
    };

    muzaiten::domain::CoreResult<Handle> tryAcquire(const muzaiten::domain::CorePath &path)
    {
        using namespace muzaiten::domain;
        if (store && store->matchesPath(path)) {
            if (auto snap = store->beginSnapshot(path))
                return Handle{*store, std::move(*snap)};
            else if (snap.error().code == CoreErrorCode::Cancelled)
                return std::unexpected(std::move(snap.error()));
            store.reset();
        } else {
            store.reset();
        }
        auto opened = CoreStore::openReusableReader(path);
        if (!opened) return std::unexpected(std::move(opened.error()));
        store.emplace(std::move(*opened));
        auto snap = store->beginSnapshot(path);
        if (!snap) {
            store.reset();
            return std::unexpected(std::move(snap.error()));
        }
        return Handle{*store, std::move(*snap)};
    }

    Handle acquire(const muzaiten::domain::CorePath &path, const std::string &operation = "library_read")
    {
        return requireCoreRead(tryAcquire(path), operation);
    }

    void shrinkMemory()
    {
        if (store) store->shrinkMemory();
    }

    std::optional<muzaiten::domain::CoreStore> store;
};

namespace {

// Row orders of recent track listings over one immutable catalogue snapshot.
// rows[0, sortedRows) is the final order; the rest holds every other matching
// row in no particular order, each of which sorts after the prefix.
struct TrackOrderMemo {
    struct Entry {
        std::weak_ptr<const muzaiten::projections::CatalogueSnapshot> snapshot;
        std::string scope;
        MusicSort::SortField field = MusicSort::SortField::TrackNumber;
        bool descending = false;
        bool reverseGroups = false;
        bool oneFilePerSlot = false;
        std::vector<std::uint32_t> rows;
        std::size_t sortedRows = 0;
    };
    static constexpr std::size_t maxEntries = 4;
    std::vector<Entry> entries; // most recently used last
};

class ReadStores final {
public:
    ReadStores(LibraryReader::Paths storePaths, const std::string &coreFile)
        : importLane(coreFile.empty() && storePaths.selectedHistory
                         ? storePaths.selectedHistory->corePath().filePath()
                         : coreFile,
                     [this] { core.store.reset(); }), paths(std::move(storePaths)),
          library(muzaiten::native::randomUuidV4()),
          playlists(muzaiten::native::randomUuidV4()), m_featuresStamp(featureStamp(this->paths.features))
    {
    }
    bool open(std::string &error)
    {
        if (libraryReady) return true;
        if (!library.openReadOnly(paths.library.path())) {
            error = library.lastError();
            return false;
        }
        libraryReady = true;
        return true;
    }

    void openLegacy()
    {
        refreshFeatures();
        if (ready) return;
        if (!paths.playlists.isEmpty() && !playlists.openReadOnly(paths.playlists.path())) {
            throw std::runtime_error(playlists.lastError());
        }
        history = std::make_unique<ListenHistoryStore>(paths.history.path(), ListenHistoryStore::Access::ReadOnly);
        if (!paths.history.isEmpty() && !history->isOpen()) {
            throw std::runtime_error(history->lastError());
        }
        if (!paths.selectedHistory && paths.delivery.legacyBridge && !paths.history.isEmpty() &&
            !history->bindBridgedDeliveries(paths.delivery.file.path()))
            throw std::runtime_error("Could not read the legacy delivery ledger");
        ready = true;
    }
    ScrobbleDeliveryStore *ensureDelivery()
    {
        if (delivery) return delivery.get();
        if (paths.delivery.generation.empty() || paths.delivery.isEmpty()) return nullptr;
        auto opened = std::make_unique<ScrobbleDeliveryStore>(paths.delivery);
        if (!opened->isOpen()) throw std::runtime_error(opened->lastError());
        delivery = std::move(opened);
        return delivery.get();
    }
    // features.sqlite appears only after the first analysis run. A lane keeps
    // its stores across requests, so the feature store reopens when the file
    // arrives (or is replaced) instead of staying closed for the session.
    FeatureStore &featureStore()
    {
        refreshFeatures();
        return *m_features;
    }
    void releaseIdleMemory(bool dropBrowseIndex)
    {
        if (dropBrowseIndex) {
            browse = {};
            browseExcludedKey.clear();
            browseBuiltAt = {};
            browseBuildDuration = std::chrono::milliseconds{0};
            browseScanEpoch = 0;
        }
        trackOrders = {};
        if (libraryReady) library.shrinkCacheMemory();
        if (ready) {
            playlists.releaseCacheMemory();
            if (history) history->releaseCacheMemory();
        }
        delivery.reset();
        if (m_features) m_features->releaseCacheMemory();
        core.shrinkMemory();
        muzaiten::AllocatorTuning::reclaimUnusedMemory();
    }
    muzaiten::domain::PortableReadLane importLane;
    LibraryReader::Paths paths;
    Database library;
    PlaylistDatabase playlists;
    std::unique_ptr<ListenHistoryStore> history;
    std::unique_ptr<ScrobbleDeliveryStore> delivery;
    bool ready = false;
    bool libraryReady = false;
    BrowseIndex browse;
    std::string browseExcludedKey;
    std::chrono::steady_clock::time_point browseBuiltAt{};
    std::chrono::milliseconds browseBuildDuration{0};
    std::uint64_t browseScanEpoch = 0;
    TrackOrderMemo trackOrders;
    LibraryReader::CoreCache core;
private:
    static std::int64_t featureStamp(const std::string &path)
    {
        if (path.empty()) return 0;
        struct stat st{};
        const std::string native = path;
        if (::stat(native.c_str(), &st) != 0) return 0;
        const std::int64_t mtimeMs = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000
            + static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1'000'000;
        return mtimeMs ^ static_cast<std::int64_t>(st.st_size);
    }
    void refreshFeatures()
    {
        const std::int64_t stamp = featureStamp(paths.features);
        if (!m_features || (!m_features->isOpen() && stamp != m_featuresStamp)) {
            m_features = std::make_unique<FeatureStore>(paths.features);
            m_featuresStamp = stamp;
        }
    }
    std::unique_ptr<FeatureStore> m_features;
    std::int64_t m_featuresStamp = 0;
};
}

namespace {
struct BudgetState {
    mutable std::mutex mutex;
    LibraryReader::ReadBudgets value;
    std::atomic_bool reindexPending{false};

    LibraryReader::ReadBudgets snapshot() const
    {
        std::scoped_lock lock(mutex);
        return value;
    }

    void set(LibraryReader::ReadBudgets next)
    {
        {
            std::scoped_lock lock(mutex);
            value = next;
        }
        reindexPending.store(true);
    }

    bool consumeReindex()
    {
        return reindexPending.exchange(false);
    }
};

struct RoutingState {
    mutable std::mutex mutex;
    std::shared_ptr<const ServiceRoutingTable> value = ServiceRoutingTable::empty();

    std::shared_ptr<const ServiceRoutingTable> snapshot() const
    {
        std::scoped_lock lock(mutex);
        return value ? value : ServiceRoutingTable::empty();
    }

    void set(std::shared_ptr<const ServiceRoutingTable> next)
    {
        std::scoped_lock lock(mutex);
        value = next ? std::move(next) : ServiceRoutingTable::empty();
    }
};

struct ScanActivityState {
    std::atomic_bool running{false};
    std::atomic_uint64_t finishedEpoch{0};

    void setRunning(bool active)
    {
        const bool wasRunning = running.exchange(active, std::memory_order_acq_rel);
        if (wasRunning && !active) {
            finishedEpoch.fetch_add(1, std::memory_order_acq_rel);
        }
    }
};

struct PublishBrowsePayload {
    LocalCatalogue::BrowseIndex browse;
    std::string excludedKey;
    // Held from the start of the browse index until its projection is stored.
    std::shared_ptr<muzaiten::projections::CatalogueBuildTurn> turn;
};
}

class LibraryReader::Impl final {
public:
    Impl(muzaiten::native::EventLoop &loop, muzaiten::native::AliveToken ownerAlive, Paths paths, const std::string &coreFile)
        : workers(loop, ownerAlive, 2, [paths, coreFile] { return std::make_unique<ReadStores>(paths, coreFile); })
        , budgets(std::make_shared<BudgetState>())
        , routing(std::make_shared<RoutingState>())
        , scanActivity(std::make_shared<ScanActivityState>())
        , historyFilter(std::make_shared<HistoryFilterCache>())
    {
        if (!coreFile.empty()) catalogue = std::make_unique<AsyncStoreWorker<ReadStores>>(loop, std::move(ownerAlive), 1,
            [paths = std::move(paths), coreFile] { return std::make_unique<ReadStores>(paths, coreFile); });
    }
    AsyncStoreWorker<ReadStores> workers;
    std::unique_ptr<AsyncStoreWorker<ReadStores>> catalogue;
    std::shared_ptr<BudgetState> budgets;
    std::shared_ptr<RoutingState> routing;
    std::shared_ptr<ScanActivityState> scanActivity;
    std::shared_ptr<HistoryFilterCache> historyFilter;
    std::function<void()> catalogueStored;
    muzaiten::native::AliveGuard projectionContext;
    Async::Revision buildRevision = 0;
    muzaiten::native::AliveGuard persistContext;
    Async::Revision persistRevision = 0;
    muzaiten::native::NativeTimer persistTimer;
    std::optional<std::chrono::steady_clock::time_point> persistDeadline;

    // A change postpones the write, so a run of changes costs one file.
    static constexpr std::chrono::seconds persistQuiet{5};
    static constexpr std::chrono::minutes persistLimit{2};

    void schedulePersist(const std::shared_ptr<const muzaiten::domain::CorePath> &path)
    {
        using std::chrono::milliseconds;
        const auto now = std::chrono::steady_clock::now();
        if (!persistDeadline) persistDeadline = now + persistLimit;
        const auto wait = std::min(std::chrono::duration_cast<milliseconds>(persistQuiet),
            std::chrono::duration_cast<milliseconds>(*persistDeadline - now));
        persistTimer.setSingleShot(true);
        persistTimer.onTimeout([this, path] {
            persistDeadline.reset();
            if (scanActivity->running.load(std::memory_order_acquire)) schedulePersist(path);
            else persist(path);
        });
        persistTimer.start(static_cast<int>(std::max<std::int64_t>(0, wait.count())));
    }

    void persist(const std::shared_ptr<const muzaiten::domain::CorePath> &path)
    {
        workers.submitCancellable(persistContext.token(), ++persistRevision,
            [path](ReadStores &owned, const auto &cancelled) {
                using namespace muzaiten::projections;
                const auto cleanupWorker = muzaiten::native::makeScopeGuard([&] {
                    owned.core.shrinkMemory();
                    owned.library.shrinkCacheMemory();
                    muzaiten::AllocatorTuning::reclaimUnusedMemory();
                });
                auto [core, snapshot] = owned.core.acquire(*path);
                // Without a projection to continue, the next page builds one.
                if (!currentCatalogue(owned.library, *path, core, cancelled) || cancelled()) return;
                if (persistCatalogue(catalogueProjectionPath(*path)) == PersistedCatalogue::NeedsBuild)
                    (void)compileCatalogueProjection(owned.library, *path, core, {}, cancelled);
            }, [](Async::RequestId, Async::Revision, Async::Status, Async::Error) {});
    }

    void publishBrowse(const std::shared_ptr<const muzaiten::domain::CorePath> &path, PublishBrowsePayload payload)
    {
        if (scanActivity->running.load(std::memory_order_acquire)) return;
        // The serialized catalogue lane stays available to answer the other panes.
        // Superseding a build cancels its remaining reads and uncommitted output.
        const auto publishedRevision = payload.browse.revision;
        const auto publishedRoots = payload.browse.roots;
        const auto publishedExcludedKey = payload.excludedKey;
        auto publishedMapped = std::make_shared<bool>(false);
        workers.submitCancellable(projectionContext.token(), ++buildRevision,
            [path, payload = std::move(payload), activity = scanActivity, publishedMapped](ReadStores &owned, const auto &cancelled) mutable {
                const auto dest = muzaiten::projections::catalogueProjectionPath(*path);
                auto turn = std::exchange(payload.turn, nullptr);
                const auto cleanupWorker = muzaiten::native::makeScopeGuard([&] {
                    payload = {};
                    owned.core.shrinkMemory();
                    owned.library.shrinkCacheMemory();
                    muzaiten::AllocatorTuning::reclaimUnusedMemory();
                });
                if (cancelled() || activity->running.load(std::memory_order_acquire)) return;
                if (!turn) turn = muzaiten::projections::CatalogueBuildTurn::wait(dest, cancelled);
                if (!turn) return;
                auto [core, snapshot] = owned.core.acquire(*path);
                if (cancelled() || activity->running.load(std::memory_order_acquire)) return;
                const auto stamp = muzaiten::projections::buildCatalogueStamp(owned.library, *path, core);
                if (stamp.empty() || cancelled() || activity->running.load(std::memory_order_acquire)) return;
                using muzaiten::projections::OpenFailure;
                OpenFailure failure = OpenFailure::None;
                const auto cached = muzaiten::projections::CatalogueRegistry::openCached(dest, stamp, {}, &failure);
                if (cached && cached->hasBrowseSection()) {
                    *publishedMapped = true;
                    return;
                }
                if (failure == OpenFailure::DisabledByEnv
                    || failure == OpenFailure::NotRegularFile || !muzaiten::projections::isPathMmapSafe(dest))
                    return;
                const auto outcome = muzaiten::projections::compileCatalogueProjection(
                    owned.library, *path, core, {}, cancelled, true, &payload.browse, payload.excludedKey);
                if (outcome.ok && outcome.snapshot && outcome.snapshot->hasBrowseSection()) {
                    *publishedMapped = true;
                }
            },
            [this, publishedMapped, publishedRevision, publishedRoots, publishedExcludedKey](
                Async::RequestId, Async::Revision, Async::Status status, Async::Error) {
                if (status != Async::Status::Ok || !*publishedMapped || !catalogue) return;
                if (catalogueStored) catalogueStored();
                // The shared zero-copy mmap snapshot now covers this default browse scope;
                // drop the superseded heap BrowseIndex on the catalogue lane immediately.
                catalogue->forEachLane([publishedRevision, publishedRoots, publishedExcludedKey](ReadStores &owned) {
                    if (!owned.browse.showPlaceholders
                        && owned.browse.groupMode == BrowseGroupMode::AlbumArtist
                        && owned.browse.revision == publishedRevision
                        && owned.browse.roots == publishedRoots
                        && owned.browseExcludedKey == publishedExcludedKey) {
                        owned.browse = {};
                        owned.browseExcludedKey.clear();
                        owned.browseBuiltAt = {};
                        owned.browseBuildDuration = std::chrono::milliseconds{0};
                        owned.browseScanEpoch = 0;
                        owned.core.shrinkMemory();
                        owned.library.shrinkCacheMemory();
                        muzaiten::AllocatorTuning::reclaimUnusedMemory();
                    }
                });
            });
    }
};

LibraryReader::LibraryReader(Paths paths)
    : LibraryReader(std::move(paths), {})
{
}

LibraryReader::LibraryReader(Paths paths, std::shared_ptr<const muzaiten::domain::CorePath> catalogue)
    : m_catalogue(std::move(catalogue))
    , m_impl(std::make_unique<Impl>(muzaiten::native::EventLoop::requireCurrent(), m_alive.token(), std::move(paths),
                                    m_catalogue ? m_catalogue->filePath() : std::string()))
{
}

void LibraryReader::setReadBudgets(ReadBudgets budgets)
{
    m_impl->budgets->set(budgets);
}

LibraryReader::ReadBudgets LibraryReader::readBudgets() const
{
    return m_impl->budgets->snapshot();
}

void LibraryReader::setServiceRouting(std::shared_ptr<const ServiceRoutingTable> routing)
{
    m_impl->routing->set(std::move(routing));
}

std::shared_ptr<const ServiceRoutingTable> LibraryReader::serviceRouting() const
{
    return m_impl->routing->snapshot();
}

void LibraryReader::onCatalogueStored(std::function<void()> stored)
{
    m_impl->catalogueStored = std::move(stored);
}

void LibraryReader::setScanRunning(bool running)
{
    m_impl->scanActivity->setRunning(running);
}

void LibraryReader::noteCatalogueChange()
{
    if (m_catalogue) m_impl->schedulePersist(m_catalogue);
}

static std::optional<std::int64_t> listenSeconds(const muzaiten::musicdata::Value &body)
{
    using namespace muzaiten::musicdata;
    const auto *utc = member(member(body, "at"), "utc");
    if (const auto *positive = get<std::uint64_t>(utc))
        return static_cast<std::int64_t>(*positive / 1000);
    if (const auto *negative = get<Negative>(utc))
        return -1 - static_cast<std::int64_t>(negative->argument / 1000);
    return std::nullopt;
}

std::expected<std::vector<ScrobbleDeliveryStore::Listen>, std::string> LibraryReader::selectedListens(
    const muzaiten::domain::HistoryPath &path, const std::vector<std::string> &ids)
{
    const auto history = muzaiten::domain::HistoryStore::open(path);
    if (!history) return std::unexpected(Async::errorFromCore(history.error()).message);
    std::vector<std::string> keys;
    for (const auto &id : ids) keys.push_back(id);
    const auto rows = history->nativeListens(keys);
    if (!rows) return std::unexpected(Async::errorFromCore(rows.error()).message);
    std::vector<ScrobbleDeliveryStore::Listen> result;
    try {
        for (const auto &row : *rows) {
            const auto seconds = listenSeconds(muzaiten::musicdata::decodeRecord(row.listen.body));
            const auto snapshot = muzaiten::native::parseJsonObject(row.snapshot);
            if (!seconds || !snapshot || snapshot->empty())
                return std::unexpected("Selected listen is missing its time or track");
            result.push_back({*row.listen.id, *seconds,
                           ListenHistoryStore::trackFromSnapshot(*snapshot)});
        }
    } catch (const muzaiten::musicdata::CodecError &) {
        return std::unexpected("Could not decode the selected listen");
    }
    return result;
}

namespace {

// Reads recording titles for listens that carry none of their own. Core opens
// on the first such listen and stays pinned to one snapshot.
class ListenTitles final {
public:
    ListenTitles(const muzaiten::domain::HistoryPath &history, LibraryReader::CoreCache *cache)
        : m_history(history), m_cache(cache) {}

    std::string title(const muzaiten::musicdata::Value &listen)
    {
        using namespace muzaiten;
        const auto id = musicdata::textMember(listen, "recording");
        if (id.empty()) return {};
        m_consulted = true;
        auto *core = open();
        if (!core) return {};
        const auto recording = core->find(id);
        if (!recording) m_failed = true;
        if (!recording || !*recording) return {};
        return std::string(musicdata::textMember(musicdata::decodeRecord((*recording)->body), "title"));
    }

    // Every change to a held recording advances the Core frontier. An
    // unavailable Core has its own empty stamp, because it yields no titles.
    std::string stamp()
    {
        auto *core = open();
        if (!core) return {};
        const auto installation = core->installation();
        if (!installation) {
            m_failed = true;
            return {};
        }
        return installation->writerOrigin + ':' + std::to_string(installation->frontier);
    }

    bool consulted() const { return m_consulted; }
    bool failed() const { return m_failed; }

    // Where the queried recordings can be played from now, by query index. A
    // recording without a file on this computer stays empty. shownTitles holds
    // the title of each listen.
    std::vector<std::string> paths(std::span<const muzaiten::domain::CoreStore::PlaylistRecordingQuery> queries,
        std::span<const std::string> shownTitles, const std::optional<std::vector<std::string>> &roots,
        const std::function<bool()> &cancelled)
    {
        std::vector<std::string> found(queries.size());
        auto *core = queries.empty() ? nullptr : open();
        if (!core) return found;
        resolve(*core, queries, roots, cancelled, [&](std::size_t query, std::string path, const auto *) {
            found[query] = std::move(path);
        });

        // The first scan after a restore records the files as new ones, so the
        // recording of an old listen holds none. Its file record still says
        // where the file was. The song there now is the same one if it has the
        // title of the listen.
        std::vector<std::optional<muzaiten::domain::RatingSelection>> now(queries.size());
        std::vector<muzaiten::domain::CoreStore::PlaylistRecordingQuery> moved;
        std::vector<std::size_t> indexes;
        for (std::size_t i = 0; i < queries.size(); ++i) {
            if (!found[i].empty() || queries[i].boundSource.empty() || shownTitles[i].empty()) continue;
            if (cancelled && cancelled()) return found;
            now[i] = recordedNow(*core, queries[i].boundSource);
            if (!now[i]) continue;
            moved.push_back({now[i]->recording, now[i]->file});
            indexes.push_back(i);
        }
        resolve(*core, moved, roots, cancelled, [&](std::size_t query, std::string path, const auto *summary) {
            const auto i = indexes[query];
            if (summary && summary->hasSummary && summary->title == shownTitles[i]) found[i] = std::move(path);
        });
        return found;
    }

private:
    // Calls visit(query, path, summary) for each query with a file. A failed
    // read leaves the rest without a path.
    template <class Visit>
    static void resolve(const muzaiten::domain::CoreStore &core,
        std::span<const muzaiten::domain::CoreStore::PlaylistRecordingQuery> queries,
        const std::optional<std::vector<std::string>> &roots, const std::function<bool()> &cancelled, Visit visit)
    {
        if (queries.empty()) return;
        (void)core.resolvePlaylistRecordings(queries, roots,
            [&](std::size_t query, std::string_view, const muzaiten::domain::CoreStore::LocalFileSummaryRow *summary,
                const muzaiten::domain::LocalDirectoryFile *adHoc) {
                if (summary) visit(query, LocalCatalogue::representablePath(summary->path), summary);
                else if (adHoc) visit(query, LocalCatalogue::representablePath(adHoc->path), summary);
            }, cancelled);
    }

    // What Core holds now at the path that the file record names.
    static std::optional<muzaiten::domain::RatingSelection> recordedNow(const muzaiten::domain::CoreStore &core,
        std::string_view file)
    {
        const auto locator = core.fileLocator(file);
        if (!locator || !*locator) return std::nullopt;
        const auto path = (*locator)->starts_with("file:")
            ? muzaiten::native::localPathFromFileUrl(**locator) : *locator;
        if (!path || !path->starts_with('/')) return std::nullopt;
        auto current = core.ratingSelection(*path);
        return current ? std::move(*current) : std::nullopt;
    }

    muzaiten::domain::CoreStore *open()
    {
        if (m_cached) return &m_cached->core;
        if (m_opened) return &*m_opened;
        if (m_attempted) return nullptr;
        m_attempted = true;
        if (m_cache) {
            if (auto acquired = m_cache->tryAcquire(m_history.corePath())) {
                m_cached.emplace(std::move(*acquired));
                return &m_cached->core;
            }
            return nullptr;
        }
        if (auto opened = muzaiten::domain::CoreStore::open(m_history.corePath())) {
            m_opened.emplace(std::move(*opened));
            return &*m_opened;
        }
        return nullptr;
    }

    const muzaiten::domain::HistoryPath &m_history;
    LibraryReader::CoreCache *m_cache;
    std::optional<LibraryReader::CoreCache::Handle> m_cached;
    std::optional<muzaiten::domain::CoreStore> m_opened;
    bool m_attempted = false;
    bool m_consulted = false;
    bool m_failed = false;
};

std::string listenDisplayText(const muzaiten::musicdata::Value &listen, const char *name)
{
    using namespace muzaiten;
    const auto *value = musicdata::get<std::string>(musicdata::member(musicdata::member(listen, "display"), name));
    return value ? *value : std::string();
}

ListenHistoryStore::HistoryRow selectedHistoryRow(const muzaiten::domain::HistoryDisplayRow &displayed,
    ListenTitles &titles, ScrobbleDeliveryStore *delivery)
{
    using namespace muzaiten;
    const auto &entry = displayed.entry;
    const auto body = musicdata::decodeRecord(entry.listen.body);
    const auto seconds = listenSeconds(body);
    ListenHistoryStore::HistoryRow row;
    row.locallyRecorded = displayed.locallyRecorded;
    row.timeKnown = seconds.has_value();
    row.listenId = *entry.listen.id;
    row.listenedAtSecs = seconds.value_or(0);
    const auto parsedSnap = muzaiten::native::parseJsonObject(entry.snapshot);
    row.track = ListenHistoryStore::trackFromSnapshot(parsedSnap ? *parsedSnap : muzaiten::native::Json::object());
    if (entry.snapshot.empty()) {
        row.track.title = listenDisplayText(body, "title");
        row.track.artistName = listenDisplayText(body, "artist");
        row.track.albumTitle = listenDisplayText(body, "album");
        if (const auto *duration = musicdata::get<std::uint64_t>(
                musicdata::member(musicdata::member(body, "display"), "duration_ms"));
                duration && *duration <= INT64_MAX)
            row.track.durationMs = static_cast<std::int64_t>(*duration);
    }
    if (row.track.title.empty()) row.track.title = titles.title(body);
    if (delivery) row.deliveries = delivery->deliveries(row.listenId);
    return row;
}

// A listen without a snapshot, such as an imported or a restored one, still
// names its recording and often its file. Rows as shown on one page get the
// path from there. Longer reads are totals, which do not need it.
constexpr std::size_t maxRowsWithPaths = 2000;

class HistoryRowPaths final {
public:
    void add(std::size_t row, const muzaiten::domain::HistoryDisplayRow &displayed)
    {
        using namespace muzaiten;
        if (!displayed.entry.snapshot.empty()) return;
        const auto body = musicdata::decodeRecord(displayed.entry.listen.body);
        std::string recording(musicdata::textMember(body, "recording"));
        if (recording.empty()) return;
        const auto *source = musicdata::member(body, "source");
        const auto *file = source ? musicdata::get<std::string>(musicdata::member(*source, "file")) : nullptr;
        m_wanted.push_back({row, std::move(recording), file ? *file : std::string()});
    }

    void fill(std::vector<ListenHistoryStore::HistoryRow> &rows, ListenTitles &titles, const Database &library,
        const std::function<bool()> &cancelled) const
    {
        if (m_wanted.empty() || rows.size() > maxRowsWithPaths) return;
        std::vector<muzaiten::domain::CoreStore::PlaylistRecordingQuery> queries;
        std::vector<std::string> shownTitles;
        queries.reserve(m_wanted.size());
        shownTitles.reserve(m_wanted.size());
        for (const auto &wanted : m_wanted) {
            queries.push_back({wanted.recording, wanted.file});
            shownTitles.push_back(rows[wanted.row].track.title);
        }
        const auto paths = titles.paths(queries, shownTitles, LocalCatalogue::configuredLocalRoots(library, {}), cancelled);
        for (std::size_t i = 0; i < m_wanted.size(); ++i) {
            if (paths[i].empty()) continue;
            Track &track = rows[m_wanted[i].row].track;
            const std::filesystem::path path(paths[i]);
            track.path = paths[i];
            track.parentDir = path.parent_path().string();
            track.filename = path.filename().string();
        }
    }

private:
    struct Wanted {
        std::size_t row;
        std::string recording, file;
    };
    std::vector<Wanted> m_wanted;
};

// Adds the text selectedHistoryRow displays, without building the whole row.
void indexSelectedListen(HistoryFilterIndex &index, const muzaiten::domain::HistoryStore::ListenText &listen,
    ListenTitles &titles)
{
    using namespace muzaiten;
    std::string title, artist, album;
    std::optional<musicdata::Value> body;
    if (listen.snapshot.empty()) {
        body.emplace(musicdata::decodeRecord(listen.body));
        title = listenDisplayText(*body, "title");
        artist = listenDisplayText(*body, "artist");
        album = listenDisplayText(*body, "album");
    } else if (const auto snapshot = muzaiten::native::parseJsonObject(listen.snapshot)) {
        title = muzaiten::native::getString(*snapshot, "title");
        artist = muzaiten::native::getString(*snapshot, "artist");
        album = muzaiten::native::getString(*snapshot, "album");
    }
    if (title.empty()) {
        if (!body) body.emplace(musicdata::decodeRecord(listen.body));
        title = titles.title(*body);
    }
    index.add(listen.row, title, artist, album);
}

[[noreturn]] void throwReadCancelled()
{
    Async::Error error;
    error.kind = Async::ErrorKind::Cancelled;
    error.code = Async::errorKindCode(error.kind);
    error.operation = "listen_history";
    error.message = "The history read was cancelled";
    throw AsyncStoreRejection(std::move(error));
}

// The page's rows out of every match, or nullopt when the index cannot answer.
struct MatchedPage {
    int total = 0;
    std::vector<std::int64_t> rows;
};

std::optional<MatchedPage> matchedPage(const HistoryFilterIndex &index, const std::string &filter,
    const LibraryReader::Stores::HistorySlice &slice)
{
    const auto found = index.matches(filter);
    if (!found) return std::nullopt;
    MatchedPage page;
    page.total = static_cast<int>(found->size());
    const auto [start, end] = slice(page.total);
    if (end > start) page.rows.assign(found->begin() + start, found->begin() + end);
    return page;
}

} // namespace

std::vector<ListenHistoryStore::HistoryRow> LibraryReader::Stores::historyRows(int limit, int offset) const
{
    const int safeOffset = std::max(0, offset);
    if (!selectedHistory) {
        const int effectiveLimit = limit > 0 ? limit : history.totalCount();
        if (effectiveLimit <= 0) return {};
        const auto rows = history.historyRows(effectiveLimit, safeOffset);
        return std::vector<ListenHistoryStore::HistoryRow>(rows.begin(), rows.end());
    }
    using namespace muzaiten;
    const auto snapshot = domain::HistoryStore::open(*selectedHistory);
    if (!snapshot) throw AsyncStoreRejection(Async::errorFromCore(snapshot.error(), "listen_history"));
    std::vector<ListenHistoryStore::HistoryRow> rows;
    ListenTitles titles(*selectedHistory, coreCache);
    HistoryRowPaths paths;
    ScrobbleDeliveryStore *activeDelivery = delivery ? delivery : (ensureDelivery ? ensureDelivery() : nullptr);
    const auto visited = snapshot->visitRecentListens(
        static_cast<std::uint64_t>(safeOffset),
        limit > 0 ? static_cast<std::uint64_t>(limit) : std::uint64_t{0},
        [&](domain::HistoryDisplayRow &&displayed) -> bool {
            if (rows.size() < maxRowsWithPaths) paths.add(rows.size(), displayed);
            rows.push_back(selectedHistoryRow(displayed, titles, activeDelivery));
            return true;
        });
    if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), "listen_history"));
    paths.fill(rows, titles, library, cancelled);
    return rows;
}

std::optional<LibraryReader::Stores::FilteredHistory> LibraryReader::Stores::filteredHistory(
    const std::string &filter, const HistorySlice &slice) const
{
    if (!filterCache || filter.empty()) return std::nullopt;
    if (!selectedHistory) {
        const auto extent = history.listenExtent();
        if (!extent) return std::nullopt;
        const HistoryFilterIndex::Stamp stamp{{}, static_cast<std::uint64_t>(extent->newestId),
            static_cast<std::uint64_t>(extent->count)};
        auto index = filterCache->get();
        if (!index || index->stamp() != stamp) {
            const std::scoped_lock lock(filterCache->building);
            index = filterCache->get();
            if (!index || index->stamp() != stamp) {
                auto built = std::make_shared<HistoryFilterIndex>();
                const bool complete = history.visitListenText([&](std::int64_t id, const std::string &title,
                                                                 const std::string &artist, const std::string &album) {
                    if (cancelled && cancelled()) throwReadCancelled();
                    built->add(id, title, artist, album);
                    return true;
                });
                if (!complete) return std::nullopt;
                built->finish(stamp, std::nullopt);
                index = std::move(built);
                filterCache->set(index);
            }
        }
        const auto page = matchedPage(*index, filter, slice);
        if (!page) return std::nullopt;
        return FilteredHistory{page->total, history.historyRowsAt(page->rows)};
    }

    using namespace muzaiten;
    const auto snapshot = domain::HistoryStore::open(*selectedHistory);
    if (!snapshot) throw AsyncStoreRejection(Async::errorFromCore(snapshot.error(), "listen_history"));
    const auto installation = snapshot->installation();
    if (!installation) throw AsyncStoreRejection(Async::errorFromCore(installation.error(), "listen_history"));
    const HistoryFilterIndex::Stamp stamp{installation->writerOrigin, installation->frontier, 0};
    ListenTitles titles(*selectedHistory, coreCache);
    const auto current = [&](const std::shared_ptr<const HistoryFilterIndex> &candidate) {
        return candidate && candidate->stamp() == stamp
            && (!candidate->titleStamp() || *candidate->titleStamp() == titles.stamp());
    };
    auto index = filterCache->get();
    if (!current(index)) {
        const std::scoped_lock lock(filterCache->building);
        index = filterCache->get();
        if (!current(index)) {
            auto built = std::make_shared<HistoryFilterIndex>();
            const auto visited = snapshot->visitListenText(
                [&](const domain::HistoryStore::ListenText &listen) { indexSelectedListen(*built, listen, titles); },
                cancelled);
            if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), "listen_history"));
            std::optional<std::string> titleStamp;
            if (titles.consulted()) titleStamp = titles.stamp();
            built->finish(stamp, std::move(titleStamp));
            index = std::move(built);
            // A failed title read answers this request and is retried by the next.
            if (!titles.failed()) filterCache->set(index);
        }
    }
    const auto page = matchedPage(*index, filter, slice);
    if (!page) return std::nullopt;
    FilteredHistory result{page->total, {}};
    result.rows.reserve(page->rows.size());
    ScrobbleDeliveryStore *activeDelivery = delivery ? delivery : (ensureDelivery ? ensureDelivery() : nullptr);
    HistoryRowPaths paths;
    const auto visited = snapshot->visitListensAt(page->rows, [&](domain::HistoryDisplayRow &&displayed) {
        if (result.rows.size() < maxRowsWithPaths) paths.add(result.rows.size(), displayed);
        result.rows.push_back(selectedHistoryRow(displayed, titles, activeDelivery));
    });
    if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), "listen_history"));
    paths.fill(result.rows, titles, library, cancelled);
    return result;
}

int LibraryReader::Stores::totalListens() const
{
    if (!selectedHistory) return history.totalCount();
    const auto snapshot = muzaiten::domain::HistoryStore::open(*selectedHistory);
    if (!snapshot) throw AsyncStoreRejection(Async::errorFromCore(snapshot.error(), "listen_history"));
    const auto count = snapshot->listenCount();
    if (!count) throw AsyncStoreRejection(Async::errorFromCore(count.error(), "listen_history"));
    return static_cast<int>(*count);
}

int LibraryReader::Stores::deliveryCount(const std::string &destination, bool sent) const
{
    const std::string dest = destination;
    ScrobbleDeliveryStore *activeDelivery = delivery ? delivery : (ensureDelivery ? ensureDelivery() : nullptr);
    if (activeDelivery) return activeDelivery->countWithLegacy(dest, sent);
    return sent ? history.sentCount(dest) : history.pendingCount(dest);
}

LibraryReader::~LibraryReader()
{
    m_alive.invalidate();
    m_impl.reset();
}

Async::RequestId LibraryReader::enqueue(muzaiten::native::AliveToken context, Async::Revision revision,
                                        std::function<void(Stores &)> work, Completion done)
{
    return m_impl->workers.submitCancellable(std::move(context), revision,
        [work = std::move(work), catalogue = m_catalogue, historyFilter = m_impl->historyFilter](
            ReadStores &owned, const auto &cancelled) {
            owned.openLegacy();
            muzaiten::native::SqliteErrorCapture nativeFailures;
            Stores stores{owned.library, owned.playlists, *owned.history, owned.featureStore(),
                owned.paths.selectedHistory.get(), owned.delivery.get(), catalogue.get(), &owned.core,
                [&owned] { return owned.ensureDelivery(); }, historyFilter.get(), cancelled};
            work(stores);
            if (!nativeFailures.error().empty())
                throw AsyncStoreFault(Async::classifyStorageMessage(nativeFailures.error(), "library_read"));
        }, [this, done = std::move(done)](Async::RequestId id, Async::Revision rev,
                                          Async::Status status, Async::Error error) mutable {
            if (status == Async::Status::Failed) readFailed(id, error.message);
            done(id, rev, status, std::move(error));
        }, /*cancelOnStop=*/false);
}

namespace {

using namespace muzaiten::domain;

template<class T>
T requireRead(CoreResult<T> result, const std::string &operation = "library_read")
{
    if (!result) throw AsyncStoreRejection(Async::errorFromCore(result.error(), operation));
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

struct DirectoryBudget {
    std::size_t limit = 64 * 1024 * 1024;
    std::string operation = "local_directory";
    std::string message = "The local directory exceeds the explorer's memory limit";
    std::size_t observed = 0;

    void accept(std::ptrdiff_t bytes)
    {
        if (bytes > 0) observed += static_cast<std::size_t>(bytes);
        if (observed > limit) {
            Async::Error err;
            err.kind = Async::ErrorKind::BudgetRefused;
            err.code = Async::errorKindCode(err.kind);
            err.operation = operation;
            err.resourceKind = "memory";
            err.unit = "bytes";
            err.budget = static_cast<std::int64_t>(limit);
            err.observed = static_cast<std::int64_t>(observed);
            err.message = message;
            throw AsyncStoreRejection(std::move(err));
        }
    }
};

// A renamed file shows the rating of the song it was.
void applyFileRating(const CoreStore &core, Track &track, const LocalDirectoryFile &file,
    const std::function<bool()> &cancelled)
{
    if (file.recording.empty()) return;
    applyLocalRating(core, track, requireRead(core.standingRecording(file.id, file.recording)), cancelled);
}

LibraryReader::DirectoryRows selectedDirectory(const CorePath &path, ReadStores &owned,
    const std::string &directory, const LibraryReader::ReadBudgets &budgets, const std::function<bool()> &cancelled)
{
    const auto scope = configuredLocalRoots(owned.library, directory);
    const auto excluded = owned.library.effectiveExcludedDirectories();
    if (cancelled()) return {};
    auto [core, snapshot] = owned.core.acquire(path, "local_directory");
    LibraryReader::DirectoryRows rows;
    std::unordered_set<std::string> directories;
    std::unordered_set<std::string> files;
    DirectoryBudget budget{budgets.directoryMemoryBytes, "local_directory",
        "The local directory exceeds the explorer's memory limit"};
    const auto addDirectory = [&](std::string_view native) {
        const auto display = representablePath(native);
        if (display.empty()) {
            budget.accept(sizeof(std::string) + static_cast<std::ptrdiff_t>(native.size()));
            rows.hasUnrepresentableNames = true;
            return;
        }
        const std::string displayQ = display;
        if (directories.contains(displayQ)) return;
        struct stat st{};
        if (::lstat(display.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return;
        budget.accept(sizeof(std::string) + displayQ.size() * sizeof(char16_t));
        directories.insert(displayQ);
    };
    const std::string name = directory;
    struct stat parentSt{};
    const bool canOpen = directory.empty()
        || (::lstat(name.c_str(), &parentSt) == 0 && !S_ISLNK(parentSt.st_mode) && S_ISDIR(parentSt.st_mode));
    if (canOpen) requireRead(core.visitLocalDirectory(name, scope, {addDirectory, [&](const LocalDirectoryFile &file) {
        const auto display = representablePath(file.path);
        if (display.empty()) {
            rows.hasUnrepresentableNames = true;
            return;
        }
        if (files.contains(display)) return;
        auto projected = projectLocalFile(file, display);
        auto &track = projected.first;
        applyFileRating(core, track, file, cancelled);
        budget.accept(sizeof(Track) + static_cast<std::ptrdiff_t>(display.size()) * sizeof(char16_t) * 3
            + std::max<std::int64_t>(file.archiveSize, 0));
        files.insert(display);
        rows.hasPendingFiles = rows.hasPendingFiles || file.pending;
        rows.tracks.push_back(std::move(track));
    }}, cancelled, &excluded));
    const auto directoryLess = [](const std::string &a, const std::string &b) {
        const int order = muzaiten::native::compareCollate(a, b);
        return order == 0 ? a < b : order < 0;
    };
    const auto sortDirectories = [&] {
        std::vector<std::string> result(directories.begin(), directories.end());
        std::sort(result.begin(), result.end(), directoryLess);
        return result;
    };
    rows.directories = sortDirectories();
    if (!directory.empty() && rows.directories.empty() && rows.tracks.empty()) {
        requireRead(core.visitLocalDirectory({}, configuredLocalRoots(owned.library, {}), {addDirectory, {}}, cancelled, &excluded));
        rows.rootDirectories = sortDirectories();
    }
    std::sort(rows.tracks.begin(), rows.tracks.end(), [](const Track &a, const Track &b) {
        return std::tuple(a.discNumber, a.trackNumber, muzaiten::native::toLowerAscii(a.filename), a.path)
            < std::tuple(b.discNumber, b.trackNumber, muzaiten::native::toLowerAscii(b.filename), b.path);
    });
    return rows;
}

constexpr std::size_t kMaxDirectoryTreeFiles = 200'000;

// Groups recorded file paths by the immediate child directory that holds them.
class DirectoryChildren {
public:
    explicit DirectoryChildren(const std::string &directory)
        : m_prefix(directory == "/" ? directory : directory + '/')
    {
    }

    void add(std::string_view path)
    {
        if (!path.starts_with(m_prefix)) return;
        const auto slash = path.find('/', m_prefix.size());
        if (slash == std::string_view::npos) return;
        // Overlapping source roots record one file twice.
        if (!m_seen.insert(std::hash<std::string_view>{}(path)).second) return;
        const std::string child(path.substr(0, slash));
        auto [it, added] = m_byPath.try_emplace(child);
        if (added) it->second.path = representablePath(child);
        ++it->second.trackCount;
        if (it->second.representativePath.empty()) it->second.representativePath = representablePath(path);
    }

    std::vector<LibraryReader::DirectoryChild> take()
    {
        std::vector<LibraryReader::DirectoryChild> children;
        children.reserve(m_byPath.size());
        for (auto &[native, child] : m_byPath) {
            if (!child.path.empty()) children.push_back(std::move(child));
        }
        m_byPath.clear();
        m_seen.clear();
        return children;
    }

private:
    std::string m_prefix;
    std::map<std::string, LibraryReader::DirectoryChild> m_byPath;
    std::unordered_set<std::size_t> m_seen;
};

LibraryReader::DirectoryCatalogue selectedRecordedDirectory(const CorePath &path, ReadStores &owned,
    const std::string &directory, bool includeRows, const LibraryReader::ReadBudgets &budgets,
    const std::function<bool()> &cancelled)
{
    LibraryReader::DirectoryCatalogue catalogue;
    if (directory.empty()) return catalogue;
    const auto scope = configuredLocalRoots(owned.library, directory);
    const auto excluded = owned.library.effectiveExcludedDirectories();
    if (cancelled()) return catalogue;
    auto [core, snapshot] = owned.core.acquire(path, "local_directory");
    if (includeRows) {
        DirectoryBudget budget{budgets.directoryMemoryBytes, "local_directory",
            "The local directory exceeds the explorer's memory limit"};
        std::unordered_set<std::string> directories;
        std::unordered_set<std::string> files;
        auto &rows = catalogue.rows;
        const LocalDirectoryVisitor visitor{
            [&](std::string_view native) {
                const std::string display = representablePath(native);
                if (display.empty()) {
                    rows.hasUnrepresentableNames = true;
                    return;
                }
                if (!directories.insert(display).second) return;
                budget.accept(static_cast<std::ptrdiff_t>(sizeof(std::string) + display.size()));
                rows.directories.push_back(display);
            },
            [&](const LocalDirectoryFile &file) {
                const std::string display = representablePath(file.path);
                if (display.empty()) {
                    rows.hasUnrepresentableNames = true;
                    return;
                }
                if (!files.insert(display).second) return;
                auto track = projectLocalFile(file, display).first;
                applyFileRating(core, track, file, cancelled);
                budget.accept(static_cast<std::ptrdiff_t>(sizeof(Track) + display.size() * 3)
                    + static_cast<std::ptrdiff_t>(std::max<std::int64_t>(file.archiveSize, 0)));
                rows.hasPendingFiles = rows.hasPendingFiles || file.pending;
                rows.tracks.push_back(std::move(track));
            },
            /*recordedOnly=*/true};
        requireRead(core.visitLocalDirectory(directory, scope, visitor, cancelled, &excluded));
        std::sort(rows.directories.begin(), rows.directories.end(), [](const std::string &a, const std::string &b) {
            const int order = muzaiten::native::compareCollate(a, b);
            return order == 0 ? a < b : order < 0;
        });
    }
    DirectoryChildren children(directory);
    catalogue.childrenKnown = requireRead(core.visitLocalDirectoryTree(directory, scope, kMaxDirectoryTreeFiles,
        [&](std::string_view file) { children.add(file); }, cancelled, &excluded));
    if (catalogue.childrenKnown) catalogue.children = children.take();
    return catalogue;
}

int parseFourDigitYearSv(std::string_view sv) noexcept
{
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    if (sv.size() < 4) return 0;
    int year = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const char ch = sv[i];
        if (ch < '0' || ch > '9') return 0;
        year = year * 10 + (ch - '0');
    }
    return year;
}

int yearOfSv(std::string_view originalDate, std::string_view date) noexcept
{
    if (const int y = parseFourDigitYearSv(originalDate); y > 0) return y;
    return parseFourDigitYearSv(date);
}

int cmpInt64(std::int64_t a, std::int64_t b) noexcept
{
    return a < b ? -1 : (a > b ? 1 : 0);
}

int cmpUtf8Natural(std::string_view a, std::string_view b)
{
    return muzaiten::native::compareNaturalCaseInsensitive(a, b);
}

bool containsAsciiCi(std::string_view haystack, std::string_view needleLower) noexcept
{
    if (needleLower.empty()) return true;
    if (needleLower.size() > haystack.size()) return false;
    const std::size_t limit = haystack.size() - needleLower.size();
    for (std::size_t i = 0; i <= limit; ++i) {
        std::size_t j = 0;
        while (j < needleLower.size()) {
            unsigned char ch = static_cast<unsigned char>(haystack[i + j]);
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<unsigned char>(ch - 'A' + 'a');
            if (static_cast<char>(ch) != needleLower[j]) break;
            ++j;
        }
        if (j == needleLower.size()) return true;
    }
    return false;
}

struct TrackFilterMatcher {
    bool isEmpty = true;
    bool isAscii = true;
    std::string asciiLower;
    std::string wide;

    explicit TrackFilterMatcher(const std::string &filter)
        : isEmpty(filter.empty())
        , wide(filter)
    {
        if (isEmpty) return;
        asciiLower.reserve(static_cast<std::size_t>(filter.size()));
        for (const char ch : filter) {
            const unsigned char u = static_cast<unsigned char>(ch);
            if (u >= 0x80) {
                isAscii = false;
                asciiLower.clear();
                break;
            }
            char c = ch;
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            asciiLower.push_back(c);
        }
    }

    bool matches(std::string_view fieldUtf8) const
    {
        if (isEmpty) return true;
        if (fieldUtf8.empty()) return false;
        if (isAscii) return containsAsciiCi(fieldUtf8, asciiLower);
        return muzaiten::native::containsCaseInsensitive(fieldUtf8, wide);
    }
};

bool albumMatchesFilter(const Album &album, const TrackFilterMatcher &matcher)
{
    if (matcher.isEmpty) return true;
    return matcher.matches(album.title)
        || matcher.matches(album.albumArtistName)
        || matcher.matches(album.date);
}

bool trackMatchesFilter(const Track &track, const TrackFilterMatcher &matcher)
{
    if (matcher.isEmpty) return true;
    return matcher.matches(track.title)
        || matcher.matches(track.artistName)
        || matcher.matches(track.albumTitle)
        || matcher.matches(track.albumArtistName)
        || matcher.matches(track.filename);
}

struct AlbumRatings {
    std::map<std::string, ActiveRating, std::less<>> releases;
    CoreStore::LegacyAlbumRatings legacy;
};

// The ratings that these albums can have.
AlbumRatings readAlbumRatings(const CoreStore &core, const std::string &listener,
    std::span<const BrowseAlbum *const> albums, const std::function<bool()> &cancelled)
{
    std::vector<std::string> releases;
    for (const auto *album : albums) {
        for (const auto &source : album->sources) {
            if (auto release = album->releaseId(source); !release.empty()) releases.push_back(std::move(release));
        }
    }
    const auto active = requireRead(core.activeRatings(listener, releases, {}, {{}, cancelled}));
    AlbumRatings result{{}, requireRead(core.legacyAlbumRatings())};
    for (std::size_t i = 0; i < releases.size(); ++i) {
        if (active[i].state != PersonalState::Unobserved) result.releases.emplace(std::move(releases[i]), active[i]);
    }
    return result;
}

// The rating of an album lies on the releases of its songs. Songs can join an
// album or leave it later, so the newest act among them counts. Without one,
// a rating of the legacy library counts, which belongs to the names of an album.
std::optional<ActiveRating> albumRating(const AlbumRatings &ratings, const BrowseAlbum &album)
{
    const ActiveRating *newest = nullptr;
    for (const auto &source : album.sources) {
        if (ratings.releases.empty()) break;
        const auto held = ratings.releases.find(album.releaseId(source));
        if (held == ratings.releases.end()) continue;
        if (!newest || std::tie(newest->at, newest->revision) < std::tie(held->second.at, held->second.revision))
            newest = &held->second;
    }
    if (newest) return *newest;
    const auto legacy = ratings.legacy.find({album.display.albumArtistName, album.display.title});
    if (legacy == ratings.legacy.end()) return {};
    ActiveRating rating;
    rating.state = PersonalState::Set;
    rating.score = legacy->second;
    return rating;
}

std::pair<int, int> computeSliceBounds(int total, const LibraryReader::CatalogueQuery &query) noexcept
{
    const int offset = std::clamp(query.sliceOffset.value_or(0), 0, total);
    const int limit = query.sliceLimit.value_or(0);
    if (limit <= 0) {
        return {offset, total};
    }
    const int remaining = total - offset;
    return {offset, offset + std::min(remaining, limit)};
}

// Every query part that decides which snapshot rows a track listing holds.
// Lengths keep adjacent parts from running into each other.
std::string trackOrderScope(const LibraryReader::CatalogueQuery &query, bool allArtists)
{
    std::string scope = allArtists ? "*" : "=";
    const auto add = [&scope](std::string_view part) {
        scope += std::to_string(part.size());
        scope += ':';
        scope += part;
    };
    add(query.artist);
    add(query.filter);
    add(query.sourceFile);
    for (const auto &album : query.albums) add(album);
    return scope;
}

// Extends the sorted prefix of rows to cover [0, end). Growing it by a multiple
// keeps the total cost of reading every page close to that of one full sort.
template<class Less>
void extendSortedRows(std::vector<std::uint32_t> &rows, std::size_t &sortedRows, std::size_t end, const Less &less)
{
    if (end <= sortedRows) return;
    const std::size_t target = std::min(rows.size(), std::max({end, sortedRows * 4, std::size_t{4096}}));
    const auto first = rows.begin() + static_cast<std::ptrdiff_t>(sortedRows);
    const auto last = rows.begin() + static_cast<std::ptrdiff_t>(target);
    if (target < rows.size()) std::nth_element(first, last, rows.end(), less);
    std::sort(first, last, less);
    sortedRows = target;
}

int effectivePackedTrackRating(const muzaiten::projections::CatalogueSnapshot &snap,
                               const muzaiten::projections::CatalogueDelta::Snapshot &delta,
                               const muzaiten::projections::PackedTrack &tr)
{
    if (!delta.isEmpty()) {
        if (const auto edit = delta.ratingFor(snap.string(tr.path), snap.string(tr.recording),
                                              snap.string(tr.canonicalRecording), snap.string(tr.observedRecording))) {
            return edit->effectiveRating;
        }
    }
    return tr.effectiveRating;
}

int comparePackedTrackField(MusicSort::SortField field,
                            const muzaiten::projections::CatalogueSnapshot &snap,
                            const muzaiten::projections::CatalogueDelta::Snapshot &delta,
                            const muzaiten::projections::PackedTrack &a,
                            const muzaiten::projections::PackedTrack &b)
{
    using S = MusicSort::SortField;
    auto cmpRef = [&](muzaiten::projections::StringRef ra, muzaiten::projections::StringRef rb) {
        if (ra == rb) return 0;
        return cmpUtf8Natural(snap.string(ra), snap.string(rb));
    };
    switch (field) {
    case S::Year:
        return cmpInt64(yearOfSv(snap.string(a.originalDate), snap.string(a.date)),
                        yearOfSv(snap.string(b.originalDate), snap.string(b.date)));
    case S::Title:       return cmpRef(a.title, b.title);
    case S::AlbumTitle:  return cmpRef(a.albumTitle, b.albumTitle);
    case S::AlbumArtist: return cmpRef(a.albumArtistName, b.albumArtistName);
    case S::Artist:      return cmpRef(a.artistName, b.artistName);
    case S::DiscNumber:  return cmpInt64(a.discNumber, b.discNumber);
    case S::TrackNumber: return cmpInt64(a.trackNumber, b.trackNumber);
    case S::Rating:      return cmpInt64(effectivePackedTrackRating(snap, delta, a),
                                         effectivePackedTrackRating(snap, delta, b));
    case S::Duration:    return cmpInt64(a.durationMs, b.durationMs);
    case S::DateAdded:   return cmpInt64(a.fileMtime, b.fileMtime);
    case S::FileName:    return cmpRef(a.filename, b.filename);
    case S::FileSize:    return cmpInt64(a.fileSize, b.fileSize);
    case S::TrackCount:  return 0;
    }
    return 0;
}

bool comparePackedTracksStrict(const muzaiten::projections::CatalogueSnapshot &snap,
                               const muzaiten::projections::CatalogueDelta::Snapshot &delta,
                               MusicSort::SortField primary,
                               bool descending,
                               bool reverseGroups,
                               std::uint32_t idxA,
                               std::uint32_t idxB)
{
    const auto tracks = snap.tracks();
    const auto &a = tracks[idxA];
    const auto &b = tracks[idxB];
    int c = comparePackedTrackField(primary, snap, delta, a, b);
    if (descending) c = -c;
    if (c != 0) return c < 0;
    for (const MusicSort::SortField field : MusicSort::tiebreakChainFor(primary)) {
        int t = comparePackedTrackField(field, snap, delta, a, b);
        if (reverseGroups) t = -t;
        if (t != 0) return t < 0;
    }
    return idxA < idxB;
}

struct CompactBrowseSourceRef {
    const BrowseAlbum *album = nullptr;
    std::size_t sourceIdx = 0;
    std::string filename;
    std::string title;
    std::size_t origOrder = 0;
    // Known only after the file summaries are read.
    std::string artist = {};
    std::int64_t durationMs = 0;
    std::int64_t fileSize = 0;
    std::int64_t fileMtime = 0;
    int rating = Rating::unset;
};

// Whether a sort reads a value that the browse index does not hold.
bool sortReadsFileSummary(MusicSort::SortField field)
{
    using S = MusicSort::SortField;
    return field == S::Artist || field == S::Duration || field == S::FileSize
        || field == S::DateAdded || field == S::Rating;
}

int compareCompactSourceField(MusicSort::SortField field,
                              const CompactBrowseSourceRef &a,
                              const CompactBrowseSourceRef &b)
{
    using S = MusicSort::SortField;
    const auto &sa = a.album->sources[a.sourceIdx];
    const auto &sb = b.album->sources[b.sourceIdx];
    const auto &da = a.album->display;
    const auto &db = b.album->display;
    const auto effectiveTitle = [](const CompactBrowseSourceRef &ref) -> std::string_view {
        return ref.title.empty() ? std::string_view(ref.filename) : std::string_view(ref.title);
    };
    switch (field) {
    case S::Year:        return cmpInt64(yearOfSv(da.originalDate, da.date),
                                         yearOfSv(db.originalDate, db.date));
    case S::Title:       return cmpUtf8Natural(effectiveTitle(a), effectiveTitle(b));
    case S::AlbumTitle:  return cmpUtf8Natural(da.title, db.title);
    case S::AlbumArtist: return cmpUtf8Natural(da.albumArtistName, db.albumArtistName);
    case S::Artist:      return cmpUtf8Natural(a.artist, b.artist);
    case S::DiscNumber:  return cmpInt64(sa.medium, sb.medium);
    case S::TrackNumber: return cmpInt64(sa.position, sb.position);
    case S::DateAdded:   return cmpInt64(a.fileMtime, b.fileMtime);
    case S::FileName:    return cmpUtf8Natural(a.filename, b.filename);
    case S::Rating:      return cmpInt64(a.rating, b.rating);
    case S::Duration:    return cmpInt64(a.durationMs, b.durationMs);
    case S::FileSize:    return cmpInt64(a.fileSize, b.fileSize);
    case S::TrackCount:  return 0;
    }
    return 0;
}

bool compareCompactSourcesStrict(MusicSort::SortField primary,
                                 bool descending,
                                 bool reverseGroups,
                                 const CompactBrowseSourceRef &a,
                                 const CompactBrowseSourceRef &b)
{
    int c = compareCompactSourceField(primary, a, b);
    if (descending) c = -c;
    if (c != 0) return c < 0;
    for (const MusicSort::SortField field : MusicSort::tiebreakChainFor(primary)) {
        int t = compareCompactSourceField(field, a, b);
        if (reverseGroups) t = -t;
        if (t != 0) return t < 0;
    }
    return a.origOrder < b.origOrder;
}

LibraryReader::CatalogueRows selectedCatalogue(const CorePath &path, ReadStores &owned,
    const LibraryReader::CatalogueQuery &query, BudgetState &budgetState, const ScanActivityState &scanActivity,
    const std::function<bool()> &cancelled, std::optional<PublishBrowsePayload> &toPublish)
{
    using Page = LibraryReader::CatalogueQuery::Page;
    const auto budgets = budgetState.snapshot();
    auto roots = configuredLocalRoots(owned.library, {});
    if (roots) std::ranges::sort(*roots);
    const auto excluded = owned.library.effectiveExcludedDirectories();
    const std::string excludedKey = muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(excluded);
    const std::string candidatePath = muzaiten::projections::catalogueProjectionPath(path);
    auto overlayBefore = muzaiten::projections::CatalogueRegistry::deltaFor(candidatePath)->version();
    std::optional<LibraryReader::CoreCache::Handle> held(owned.core.acquire(path, "local_catalogue"));
    auto revision = requireRead(held->core.localCatalogueRevision(), "local_catalogue");
    const bool reindexRequested = budgetState.consumeReindex();
    const bool needsBrowse = query.selectedFiles.empty();

    // Shared zero-copy mmap path: when a fresh catalogue.idx covers the default
    // AlbumArtist browse view without placeholders, serve Artists / Albums / Tracks
    // straight from the process-wide CatalogueSnapshot without allocating a per-lane
    // heap BrowseIndex.
    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> mappedBrowse;
    std::string mappedProjectionPath;
    if (needsBrowse && !reindexRequested && !query.showPlaceholders
        && query.groupMode == BrowseGroupMode::AlbumArtist) {
        for (int attempt = 0; attempt < 3 && !mappedBrowse; ++attempt) {
            auto candidate = muzaiten::projections::currentCatalogue(owned.library, path, held->core, cancelled, nullptr, overlayBefore);
            if (cancelled()) return {};
            if (candidate && candidate->hasBrowseSection()) {
                mappedBrowse = std::move(candidate);
                mappedProjectionPath = candidatePath;
                const bool hadHeapBrowse = !owned.browse.albums.empty() || !owned.browse.artists.empty();
                owned.browse = {};
                owned.browseExcludedKey.clear();
                owned.browseBuiltAt = {};
                owned.browseBuildDuration = std::chrono::milliseconds{0};
                owned.browseScanEpoch = 0;
                if (hadHeapBrowse) {
                    owned.core.shrinkMemory();
                    muzaiten::AllocatorTuning::reclaimUnusedMemory();
                }
                break;
            }
            // Another reader can publish a revision newer than this read.
            const auto latest = muzaiten::projections::CatalogueRegistry::latest(candidatePath);
            if (!latest || latest->coreGeneration() != revision.localGeneration
                || latest->meta().catalogueRevision <= revision.revision) break;
            held.reset();
            overlayBefore = muzaiten::projections::CatalogueRegistry::deltaFor(candidatePath)->version();
            held.emplace(owned.core.acquire(path, "local_catalogue"));
            revision = requireRead(held->core.localCatalogueRevision(), "local_catalogue");
        }
    }
    auto &core = held->core;

    const bool isScanActive = scanActivity.running.load(std::memory_order_acquire);
    const std::uint64_t currentScanEpoch = scanActivity.finishedEpoch.load(std::memory_order_acquire);
    const bool scopeMatches = owned.browse.roots == roots
        && owned.browseExcludedKey == excludedKey
        && owned.browse.showPlaceholders == query.showPlaceholders
        && owned.browse.groupMode == query.groupMode;
    const bool hasPopulatedBrowse = owned.browse.revision.revision >= 0
        && owned.browseBuiltAt.time_since_epoch().count() > 0;
    const auto now = std::chrono::steady_clock::now();
    const bool reuseDuringScan = isScanActive
        && (now - owned.browseBuiltAt) < std::chrono::seconds(8);
    const bool reuseDuringBackgroundChurn = !isScanActive
        && owned.browseScanEpoch == currentScanEpoch
        && owned.browseBuildDuration >= std::chrono::milliseconds(200)
        && (now - owned.browseBuiltAt) < std::chrono::milliseconds(1500);
    const bool browseCurrent = !mappedBrowse
        && !reindexRequested
        && scopeMatches
        && (owned.browse.revision == revision
            || (hasPopulatedBrowse && (reuseDuringScan || reuseDuringBackgroundChurn)));
    if (needsBrowse && !mappedBrowse && !browseCurrent) {
        const auto buildStart = std::chrono::steady_clock::now();
        owned.browse = {};
        owned.browseExcludedKey.clear();
        owned.browseBuiltAt = {};
        owned.browseBuildDuration = std::chrono::milliseconds{0};
        // A request for artists can populate the lane before the first sliced page.
        // Skip background projection compilation while a scan is active to avoid
        // write/read contention with the scanner.
        const bool publishes = !isScanActive && !reindexRequested && !query.showPlaceholders
            && query.groupMode == BrowseGroupMode::AlbumArtist
            && budgets.browseMemoryBytes == LibraryReader::ReadBudgets{}.browseMemoryBytes;
        std::shared_ptr<muzaiten::projections::CatalogueBuildTurn> turn;
        if (publishes) turn = muzaiten::projections::CatalogueBuildTurn::take(candidatePath);
        CoreStore::ExcludedDirectoriesScope excludedScope(core, &excluded);
        auto refreshed = makeBrowseIndex(core, std::move(revision), roots, query.showPlaceholders, cancelled,
            budgets.browseMemoryBytes, query.groupMode);
        if (cancelled()) return {};
        const auto buildEnd = std::chrono::steady_clock::now();
        owned.browse = std::move(refreshed);
        owned.browseExcludedKey = excludedKey;
        owned.browseBuiltAt = buildEnd;
        owned.browseBuildDuration = std::chrono::duration_cast<std::chrono::milliseconds>(buildEnd - buildStart);
        owned.browseScanEpoch = currentScanEpoch;
        if (publishes && !owned.browse.albums.empty())
            toPublish.emplace(PublishBrowsePayload{owned.browse, excludedKey, std::move(turn)});
        muzaiten::AllocatorTuning::reclaimUnusedMemory();
    }

    LibraryReader::CatalogueRows result;
    if (query.page == Page::Artists) {
        if (mappedBrowse) {
            const auto artists = mappedBrowse->browseArtists();
            result.artists.reserve(static_cast<std::ptrdiff_t>(artists.size()));
            for (std::size_t i = 0; i < artists.size(); ++i) {
                result.artists.push_back(mappedBrowse->materializeBrowseArtist(static_cast<std::uint32_t>(i)));
            }
        } else {
            for (const auto &[k, artist] : owned.browse.artists) result.artists.push_back(artist.display);
        }
        if (query.groupMode == BrowseGroupMode::Year) {
            std::stable_sort(result.artists.begin(), result.artists.end(), [](const Artist &a, const Artist &b) {
                const bool unknownA = a.browseId == "core-unknown-year";
                const bool unknownB = b.browseId == "core-unknown-year";
                if (unknownA != unknownB) return !unknownA;
                if (a.name != b.name) return a.name > b.name;
                return a.browseId < b.browseId;
            });
        } else {
            std::stable_sort(result.artists.begin(), result.artists.end(), [](const Artist &a, const Artist &b) {
                const int order = muzaiten::native::compareCollate(a.name, b.name);
                return order != 0 ? order < 0 : a.browseId < b.browseId;
            });
        }
        return result;
    }
    const bool editions = query.page == Page::PlaylistEditions;
    DirectoryBudget budget{editions ? budgets.playlistMemoryBytes : budgets.directoryMemoryBytes, "local_catalogue_tracks",
        "The selected track list exceeds the memory limit"};
    std::unordered_set<std::string> acceptedKeys;
    const std::string sourceFileStr(query.sourceFile.data(), static_cast<std::size_t>(query.sourceFile.size()));
    const auto matchesSelectedFile = [&](const LocalDirectoryFile &file, const Track &expected) {
        if (file.placementVersion == expected.localFile->placementVersion)
            return scanWitnessMatchesPersisted(expected.localFile->observed, file.observed);
        if (file.placementVersion < expected.localFile->placementVersion || file.pending || file.archive.empty())
            return false;
        if (expected.localCatalogue && !expected.localCatalogue->observedRecording.empty()
            && file.recording != expected.localCatalogue->observedRecording
            && requireRead(core.standingRecording(file.id, file.recording)) != expected.localCatalogue->observedRecording)
            return false;
        return requireRead(core.isRatingPublicationSuccessor(file.id, expected.localFile->observed, file.observed));
    };
    const auto append = [&](const BrowseAlbum &album, const Track *expected,
                            const std::vector<std::size_t> *matchingIndices = nullptr) {
        const auto start = result.tracks.size();
        std::unordered_set<std::string> acceptedSlots;
        const auto processSource = [&](const BrowseFile &source) {
            if (cancelled()) return;
            if (!sourceFileStr.empty() && sourceFileStr != source.file) return;
            if (query.oneFilePerSlot && !source.slot.empty() && acceptedSlots.contains(source.slot)) return;
            if (expected && (!expected->localFile || expected->localFile->id != source.file
                || expected->path != source.path || expected->localCatalogue != album.identity(source))) return;
            const auto minVersion = expected ? expected->localFile->placementVersion : source.version;
            requireRead(core.visitLocalFile(source.path,
                {source.file, minVersion}, [&](const LocalDirectoryFile &file) {
                    if (file.pending && query.oneFilePerSlot) return;
                    if (expected && !matchesSelectedFile(file, *expected)) return;
                    auto track = projectBrowseFile(file, source, album);
                    if (!editions && acceptedKeys.contains(track.selectionKey())) return;
                    budget.accept(sizeof(Track) + 6 * static_cast<std::ptrdiff_t>(source.path.size()) + std::max<std::int64_t>(file.archiveSize, 0));
                    if (!editions) acceptedKeys.insert(track.selectionKey());
                    if (!source.slot.empty()) acceptedSlots.insert(source.slot);
                    result.tracks.push_back(std::move(track));
                }, /*allowNewerVersion=*/!editions, expected ? FileCheck::Live : FileCheck::Recorded));
        };
        if (matchingIndices && !matchingIndices->empty()) {
            for (const std::size_t idx : *matchingIndices) {
                if (idx < album.sources.size()) processSource(album.sources[idx]);
                if (cancelled()) return;
            }
        } else {
            for (const auto &source : album.sources) {
                processSource(source);
                if (cancelled()) return;
            }
        }
        if (!expected && album.display.browseId.starts_with("core-obs-album/")) {
            std::sort(result.tracks.begin() + start, result.tracks.end(), [](const Track &a, const Track &b) {
                return std::tie(a.discNumber, a.trackNumber, a.path, a.localFile->id, a.localCatalogue->slot, a.localCatalogue->recording)
                    < std::tie(b.discNumber, b.trackNumber, b.path, b.localFile->id, b.localCatalogue->slot, b.localCatalogue->recording);
            });
        }
    };
    if (editions) {
        result.frontier = requireRead(core.installation()).frontier;
        // One source per slot, in release order. A recording can occupy several slots.
        const auto include = [&](const BrowseAlbum &album, const std::string &key) {
            if (album.display.selectionKey() != key || album.display.trackCount <= 0)
                throw AsyncStoreRejection("Album edition is unavailable");
            const auto start = result.tracks.size();
            append(album, nullptr);
            if (static_cast<int>(result.tracks.size() - start) != album.display.trackCount)
                throw AsyncStoreRejection("Album edition is incomplete");
        };
        for (const auto &keyQ : query.albums) {
            if (cancelled()) return {};
            const std::string key = keyQ;
            if (mappedBrowse) {
                const auto index = mappedBrowse->findBrowseAlbum(key);
                if (!index) throw AsyncStoreRejection("Album edition is unavailable");
                include(muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, *index), key);
            } else {
                const auto it = owned.browse.albums.find(key);
                if (it == owned.browse.albums.end()) throw AsyncStoreRejection("Album edition is unavailable");
                include(it->second, key);
            }
        }
        for (const auto &track : std::as_const(result.tracks)) {
            if (track.path.empty() || !track.localFile || track.localFile->id.empty() ||
                !track.localCatalogue || track.localCatalogue->recording.empty())
                throw AsyncStoreRejection("Album track has no local recording");
        }
        return result;
    }
    const auto applyPendingRatings = [&](const std::vector<std::pair<std::ptrdiff_t, std::string>> &pendingRatings) {
        if (cancelled() || pendingRatings.empty()) return;
        std::vector<std::string> subjects;
        std::unordered_map<std::string, std::vector<std::ptrdiff_t>> tracksBySubject;
        for (const auto &[trackIdx, rec] : pendingRatings) {
            if (rec.empty() || trackIdx < 0 || trackIdx >= static_cast<std::ptrdiff_t>(result.tracks.size())) continue;
            auto &indices = tracksBySubject[rec];
            if (indices.empty()) subjects.push_back(rec);
            indices.push_back(trackIdx);
        }
        if (subjects.empty()) return;
        const auto install = requireRead(core.installation());
        const auto active = requireRead(core.activeRatings(install.listener, subjects, {}, {{}, cancelled}));
        for (std::size_t i = 0; i < subjects.size(); ++i) {
            const auto it = tracksBySubject.find(subjects[i]);
            if (it == tracksBySubject.end()) continue;
            for (const std::ptrdiff_t idx : it->second) applyActiveRating(result.tracks[idx], active[i]);
        }
    };
    if (!query.selectedFiles.empty()) {
        std::vector<std::pair<std::ptrdiff_t, std::string>> pendingRatings;
        for (const auto &track : query.selectedFiles) {
            if (cancelled()) return {};
            if (!track.localFile) {
                if (!track.localCatalogue) result.tracks.push_back(track);
                continue;
            }
            if (track.localCatalogue && !track.localCatalogue->albumKey.empty() && !reindexRequested
                && owned.browse.revision == revision && owned.browse.roots == roots
                && owned.browseExcludedKey == excludedKey
                && owned.browse.showPlaceholders == query.showPlaceholders) {
                acceptedKeys.clear();
                const auto before = result.tracks.size();
                const auto album = owned.browse.albums.find(track.localCatalogue->albumKey);
                if (album != owned.browse.albums.end()) append(album->second, &track);
                for (std::ptrdiff_t i = before; i < static_cast<std::ptrdiff_t>(result.tracks.size()); ++i) {
                    if (result.tracks[i].localCatalogue)
                        pendingRatings.push_back({i, result.tracks[i].localCatalogue->recording});
                }
                continue;
            }
            const auto &native = track.path;
            if (representablePath(native) != track.path
                || (!track.localFile->adHoc && roots && std::ranges::none_of(*roots, [&](const auto &root) {
                    return native.starts_with(root == "/" ? root : root + '/');
                }))) continue;
            requireRead(core.visitLocalFile(native, {track.localFile->id, track.localFile->placementVersion},
                [&](const LocalDirectoryFile &file) {
                    if (!matchesSelectedFile(file, track)) return;
                    auto current = projectLocalFile(file, track.path).first;
                    const std::string observed(file.recording);
                    auto recording = observed;
                    if (track.localCatalogue) {
                        const auto &held = track.localCatalogue->recording;
                        if (!track.localCatalogue->albumKey.empty()) {
                            if (track.localCatalogue->observedRecording.empty() != observed.empty()) return;
                            if (!held.empty() && held != observed) {
                                bool sameSource = false;
                                const auto canonical = requireRead(core.resolvePlaylistRecording(held,
                                    track.localFile->id, roots, [&](const LocalDirectoryFile &candidate) {
                                        sameSource = candidate.id == file.id && candidate.observed == file.observed;
                                    }, cancelled));
                                if (!sameSource) return;
                                current.localCatalogue = *track.localCatalogue;
                                current.localCatalogue->canonicalRecording = canonical;
                            } else {
                                current.localCatalogue = *track.localCatalogue;
                            }
                            recording = held;
                            if (!track.albumArtistName.empty()) current.albumArtistName = track.albumArtistName;
                            if (!track.albumTitle.empty()) current.albumTitle = track.albumTitle;
                            if (!track.date.empty()) current.date = track.date;
                            if (!track.originalDate.empty()) current.originalDate = track.originalDate;
                            if (track.trackNumber > 0) current.trackNumber = track.trackNumber;
                            if (track.discNumber > 0) current.discNumber = track.discNumber;
                            if (!track.title.empty()) current.title = track.title;
                        } else {
                            bool sameSource = false;
                            const auto canonical = requireRead(core.resolvePlaylistRecording(held,
                                track.localFile->id, roots, [&](const LocalDirectoryFile &candidate) {
                                    sameSource = candidate.id == file.id && candidate.observed == file.observed;
                                }, cancelled));
                            if (!sameSource) return;
                            recording = held;
                            current.localCatalogue = *track.localCatalogue;
                            current.localCatalogue->canonicalRecording = canonical;
                        }
                    } else if (query.resolveSelectedRecordings && !observed.empty()) {
                        auto &identity = current.localCatalogue.emplace();
                        identity.recording = observed;
                        identity.observedRecording = observed;
                    }
                    current.queueOccurrenceId = track.queueOccurrenceId;
                    current.queueOccurrenceBody = track.queueOccurrenceBody;
                    pendingRatings.push_back({result.tracks.size(), recording});
                    result.tracks.push_back(std::move(current));
                }, /*allowNewerVersion=*/true));
        }
        applyPendingRatings(pendingRatings);
        return result;
    }
    const bool allArtistsMode = query.allArtists && query.artist.empty();
    const TrackFilterMatcher filterMatcher(query.filter);

    if (mappedBrowse) {
        const auto allBrowseAlbums = mappedBrowse->browseAlbums();
        const auto allArtistAlbums = mappedBrowse->browseArtistAlbums();
        std::span<const std::uint32_t> artistAlbums;
        if (!allArtistsMode) {
            const std::string artistKeyUtf8 = query.artist;
            auto artIdxOpt = mappedBrowse->findBrowseArtist(artistKeyUtf8);
            if (!artIdxOpt && !artistKeyUtf8.empty()) {
                const auto allArtists = mappedBrowse->browseArtists();
                for (std::size_t i = 0; i < allArtists.size(); ++i) {
                    if (mappedBrowse->string(allArtists[i].name) == artistKeyUtf8) {
                        artIdxOpt = static_cast<std::uint32_t>(i);
                        break;
                    }
                }
            }
            if (!artIdxOpt) {
                if (query.applySlice) result.totalCount = 0;
                return result;
            }
            const auto &packedArtist = mappedBrowse->browseArtists()[*artIdxOpt];
            if (packedArtist.albumsLen == 0 || packedArtist.albumsOff > allArtistAlbums.size()
                || packedArtist.albumsLen > allArtistAlbums.size() - packedArtist.albumsOff) {
                if (query.applySlice) result.totalCount = 0;
                return result;
            }
            artistAlbums = allArtistAlbums.subspan(packedArtist.albumsOff, packedArtist.albumsLen);
        }

        const auto deltaHandle = mappedProjectionPath.empty()
            ? std::shared_ptr<muzaiten::projections::CatalogueDelta>{}
            : muzaiten::projections::CatalogueRegistry::deltaFor(mappedProjectionPath);
        const auto deltaSnap = deltaHandle
            ? deltaHandle->snapshot()
            : muzaiten::projections::CatalogueDelta::Snapshot{};
        // An order by rating reads the store, as the shown ratings do. Rating
        // edits leave a saved index current, and only a running search worker
        // adds them to the shared delta.
        const auto ratings = [&] {
            muzaiten::projections::CatalogueDelta stored;
            if (query.applySlice && query.sortField == MusicSort::SortField::Rating)
                stored.applyStoredRatings(*mappedBrowse, Search::readStoredRatings(core, cancelled));
            return stored.snapshot();
        }();

        if (query.page == Page::Albums) {
            const auto attachMappedAlbumRatings = [&](const std::vector<BrowseAlbum> &ownedAlbums) -> bool {
                if (ownedAlbums.empty()) return true;
                const auto install = requireRead(core.installation());

                struct PersonalRatingSummary {
                    PersonalState state = PersonalState::Unobserved;
                    std::optional<unsigned> score;
                };
                std::vector<const BrowseAlbum *> shown;
                shown.reserve(ownedAlbums.size());
                for (const auto &album : ownedAlbums) shown.push_back(&album);
                const auto albumRatings = readAlbumRatings(core, install.listener, shown, cancelled);
                if (cancelled()) return false;

                struct TrackEntry {
                    std::ptrdiff_t albumRow = 0;
                    const BrowseFile *source = nullptr;
                    std::ptrdiff_t recordingIndex = -1;
                };
                std::vector<TrackEntry> entries;
                std::vector<std::string> recordingSubjects;
                std::unordered_map<std::string, std::ptrdiff_t> recordingIndexById;
                for (std::ptrdiff_t row = 0; row < static_cast<std::ptrdiff_t>(ownedAlbums.size()); ++row) {
                    if (cancelled()) return false;
                    const auto &album = ownedAlbums[row];
                    const std::size_t count = album.sources.size();
                    std::unordered_set<std::string> seenSlots;
                    if (count > 1) seenSlots.reserve(count);
                    for (const auto &source : album.sources) {
                        if (cancelled()) return false;
                        if (count > 1) {
                            const std::string &slotKey = source.slot.empty() ? source.file : source.slot;
                            if (seenSlots.contains(slotKey)) continue;
                            seenSlots.insert(slotKey);
                        }
                        std::ptrdiff_t recIdx = -1;
                        auto recording = album.recordingId(source);
                        if (!recording.empty()) {
                            const auto it = recordingIndexById.find(recording);
                            if (it != recordingIndexById.end()) {
                                recIdx = it->second;
                            } else {
                                recIdx = static_cast<std::ptrdiff_t>(recordingSubjects.size());
                                recordingIndexById.emplace(recording, recIdx);
                                recordingSubjects.push_back(std::move(recording));
                            }
                        }
                        entries.push_back({row, &source, recIdx});
                    }
                }
                std::vector<PersonalRatingSummary> recordingRatings(recordingSubjects.size());
                if (!recordingSubjects.empty()) {
                    const auto active = requireRead(core.activeRatings(install.listener, recordingSubjects, {}, {{}, cancelled}));
                    for (std::size_t i = 0; i < recordingSubjects.size(); ++i) {
                        recordingRatings[i] = {active[i].state, active[i].score};
                    }
                }
                if (cancelled()) return false;

                std::vector<std::int64_t> ratingSums(result.albums.size(), 0);
                std::vector<int> ratingCounts(result.albums.size(), 0);
                std::vector<FilePlacementHandle> unobservedFiles;
                std::vector<std::ptrdiff_t> unobservedAlbumRows;
                for (const auto &entry : entries) {
                    if (cancelled()) return false;
                    if (entry.recordingIndex >= 0) {
                        const auto &rating = recordingRatings[static_cast<std::size_t>(entry.recordingIndex)];
                        if (rating.state == PersonalState::Set && rating.score) {
                            ratingSums[entry.albumRow] += static_cast<std::int64_t>(*rating.score);
                            ++ratingCounts[entry.albumRow];
                            continue;
                        }
                        if (rating.state != PersonalState::Unobserved) continue;
                    }
                    unobservedFiles.push_back({entry.source->file, entry.source->version});
                    unobservedAlbumRows.push_back(entry.albumRow);
                }
                if (!unobservedFiles.empty()) {
                    requireRead(core.visitLocalFileRatings(unobservedFiles,
                        [&](std::size_t index, int rating) {
                            if (rating >= 0) {
                                const std::ptrdiff_t albumRow = unobservedAlbumRows[index];
                                ratingSums[albumRow] += rating;
                                ++ratingCounts[albumRow];
                            }
                        },
                        [&](std::size_t index, muzaiten::musicdata::ByteView archive, std::int64_t archiveSize) {
                            const int rating = capturedFileRating(archive, archiveSize);
                            if (rating >= 0) {
                                const std::ptrdiff_t albumRow = unobservedAlbumRows[index];
                                ratingSums[albumRow] += rating;
                                ++ratingCounts[albumRow];
                            }
                        }, cancelled));
                    if (cancelled()) return false;
                }
                for (std::ptrdiff_t row = 0; row < static_cast<std::ptrdiff_t>(result.albums.size()); ++row) {
                    auto &album = result.albums[row];
                    album.knownRatingCount = ratingCounts[row];
                    album.averageRating0To100 = ratingCounts[row] > 0
                        ? static_cast<int>((ratingSums[row] * 2 + ratingCounts[row]) / (static_cast<std::int64_t>(ratingCounts[row]) * 2))
                        : Rating::unset;
                    const auto personal = albumRating(albumRatings, ownedAlbums[static_cast<std::size_t>(row)]);
                    if (personal) {
                        const auto &release = *personal;
                        if (release.state == PersonalState::Set && release.score) {
                            album.hasUserRating = true;
                            album.effectiveRating0To100 = static_cast<int>(*release.score);
                        } else if (release.state == PersonalState::Unobserved) {
                            album.hasUserRating = false;
                            album.effectiveRating0To100 = album.averageRating0To100;
                        } else {
                            album.hasUserRating = false;
                            album.effectiveRating0To100 = Rating::unset;
                        }
                    } else {
                        album.hasUserRating = false;
                        album.effectiveRating0To100 = album.averageRating0To100;
                    }
                }
                return true;
            };

            if (!query.applySlice) {
                const std::size_t albumCount = allArtistsMode ? allBrowseAlbums.size() : artistAlbums.size();
                std::vector<BrowseAlbum> ownedAlbums;
                ownedAlbums.reserve(static_cast<std::ptrdiff_t>(albumCount));
                result.albums.reserve(static_cast<std::ptrdiff_t>(albumCount));
                result.albumRepresentativePaths.reserve(static_cast<std::ptrdiff_t>(albumCount));
                for (std::size_t i = 0; i < albumCount; ++i) {
                    if (cancelled()) return {};
                    const std::uint32_t albIdx = allArtistsMode ? static_cast<std::uint32_t>(i) : artistAlbums[i];
                    ownedAlbums.push_back(muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, albIdx));
                    result.albums.push_back(ownedAlbums.back().display);
                    result.albumRepresentativePaths.push_back(
                        ownedAlbums.back().sources.empty() ? std::string{} : ownedAlbums.back().sources.front().path);
                }
                if (!attachMappedAlbumRatings(ownedAlbums)) return {};
                return result;
            }

            // Sliced path: filter and sort compact Album summaries without
            // allocating per-album BrowseFile vectors; materialize + attach live
            // ratings only for [start, end).
            struct AlbumCandidate {
                std::uint32_t albIdx = 0;
                Album display;
                std::size_t origOrder = 0;
            };
            const std::size_t scopeCount = allArtistsMode ? allBrowseAlbums.size() : artistAlbums.size();
            std::vector<AlbumCandidate> candidates;
            candidates.reserve(scopeCount);
            for (std::size_t i = 0; i < scopeCount; ++i) {
                if ((i & 1023u) == 0 && cancelled()) return {};
                const std::uint32_t albIdx = allArtistsMode ? static_cast<std::uint32_t>(i) : artistAlbums[i];
                Album display = mappedBrowse->materializeBrowseAlbum(albIdx);
                if (!albumMatchesFilter(display, filterMatcher)) continue;
                candidates.push_back({albIdx, std::move(display), candidates.size()});
            }

            const int total = static_cast<int>(candidates.size());
            result.totalCount = total;
            const auto [start, end] = computeSliceBounds(total, query);
            if (start >= end) return result;

            if (query.sortField == MusicSort::SortField::Rating) {
                std::unordered_map<std::string_view, std::size_t> candByBrowseId;
                candByBrowseId.reserve(candidates.size());
                for (std::size_t row = 0; row < candidates.size(); ++row) {
                    const auto &pba = allBrowseAlbums[candidates[row].albIdx];
                    const std::string_view bid = mappedBrowse->string(pba.browseId);
                    if (!bid.empty()) candByBrowseId.emplace(bid, row);
                }
                struct RatedSlot {
                    std::size_t candRow = 0;
                    std::uint32_t slotOff = 0;
                    std::uint32_t slotLen = 0;
                    int rating = 0;
                };
                std::vector<RatedSlot> ratedSlots;
                const auto allTracks = mappedBrowse->tracks();
                for (std::size_t ti = 0; ti < allTracks.size(); ++ti) {
                    if ((ti & 4095u) == 0 && cancelled()) return {};
                    const auto &tr = allTracks[ti];
                    if ((tr.flags & muzaiten::projections::TrackFlagMpd) != 0) continue;
                    const int eff = effectivePackedTrackRating(*mappedBrowse, ratings, tr);
                    if (eff < 0) continue;
                    const auto it = candByBrowseId.find(mappedBrowse->string(tr.albumKey));
                    if (it == candByBrowseId.end()) continue;
                    const auto slotRef = tr.slot.empty() ? tr.fileId : tr.slot;
                    ratedSlots.push_back({it->second, slotRef.off, slotRef.len, eff});
                }
                std::sort(ratedSlots.begin(), ratedSlots.end(), [](const RatedSlot &a, const RatedSlot &b) {
                    return std::tie(a.candRow, a.slotOff, a.slotLen) < std::tie(b.candRow, b.slotOff, b.slotLen);
                });
                std::vector<std::int64_t> sums(candidates.size(), 0);
                std::vector<int> counts(candidates.size(), 0);
                for (std::size_t r = 0; r < ratedSlots.size(); ++r) {
                    if (r > 0 && ratedSlots[r].candRow == ratedSlots[r - 1].candRow
                        && ratedSlots[r].slotOff == ratedSlots[r - 1].slotOff
                        && ratedSlots[r].slotLen == ratedSlots[r - 1].slotLen) {
                        continue;
                    }
                    sums[ratedSlots[r].candRow] += ratedSlots[r].rating;
                    ++counts[ratedSlots[r].candRow];
                }
                for (std::size_t row = 0; row < candidates.size(); ++row) {
                    candidates[row].display.effectiveRating0To100 = counts[row] > 0
                        ? static_cast<int>((sums[row] * 2 + counts[row]) / (static_cast<std::int64_t>(counts[row]) * 2))
                        : Rating::unset;
                }
                const AlbumRatings albumRatings{requireRead(core.allActiveRatings(
                    requireRead(core.installation()).listener, {}, {{}, cancelled}, "release")), requireRead(core.legacyAlbumRatings())};
                const bool rated = !albumRatings.releases.empty() || !albumRatings.legacy.empty();
                for (std::size_t row = 0; rated && row < candidates.size(); ++row) {
                    if (cancelled()) return {};
                    const auto personal = albumRating(albumRatings,
                        muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, candidates[row].albIdx));
                    if (!personal) continue;
                    candidates[row].display.effectiveRating0To100 = personal->state == PersonalState::Set && personal->score
                        ? static_cast<int>(*personal->score) : Rating::unset;
                }
            }

            const auto cmpAlbum = MusicSort::makeComparator<Album>(
                query.sortField,
                query.sortDescending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending,
                query.reverseGroups);
            const auto cmpCand = [&cmpAlbum](const AlbumCandidate &a, const AlbumCandidate &b) {
                if (cmpAlbum(a.display, b.display)) return true;
                if (cmpAlbum(b.display, a.display)) return false;
                return a.origOrder < b.origOrder;
            };
            if (start > 0 && start < total) {
                std::nth_element(candidates.begin(), candidates.begin() + start, candidates.end(), cmpCand);
            }
            std::partial_sort(candidates.begin() + start, candidates.begin() + end, candidates.end(), cmpCand);

            const std::ptrdiff_t sliceLen = static_cast<std::ptrdiff_t>(end - start);
            std::vector<BrowseAlbum> ownedAlbums;
            ownedAlbums.reserve(sliceLen);
            result.albums.reserve(sliceLen);
            result.albumRepresentativePaths.reserve(sliceLen);
            for (int i = start; i < end; ++i) {
                if (cancelled()) return {};
                ownedAlbums.push_back(muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, candidates[static_cast<std::size_t>(i)].albIdx));
                result.albums.push_back(ownedAlbums.back().display);
                result.albumRepresentativePaths.push_back(
                    ownedAlbums.back().sources.empty() ? std::string{} : ownedAlbums.back().sources.front().path);
            }
            if (!attachMappedAlbumRatings(ownedAlbums)) return {};
            return result;
        }

        if (query.applySlice) {
            const auto cmpIdx = [&](std::uint32_t idxA, std::uint32_t idxB) {
                return comparePackedTracksStrict(*mappedBrowse, ratings,
                    query.sortField, query.sortDescending, query.reverseGroups, idxA, idxB);
            };
            const auto materializePage = [&](const std::vector<std::uint32_t> &rows, int start, int end) -> bool {
                const std::ptrdiff_t sliceLen = static_cast<std::ptrdiff_t>(end - start);
                result.tracks.reserve(static_cast<std::size_t>(sliceLen));
                std::vector<std::pair<std::ptrdiff_t, std::string>> pendingRatings;
                pendingRatings.reserve(static_cast<std::size_t>(sliceLen));
                for (int i = start; i < end; ++i) {
                    if (cancelled()) return false;
                    Track t = mappedBrowse->materializeTrack(rows[static_cast<std::size_t>(i)], deltaSnap);
                    if (t.localCatalogue && !t.localCatalogue->recording.empty()) {
                        t.hasUserRating = false;
                        t.effectiveRating0To100 = t.rating0To100;
                        pendingRatings.push_back({static_cast<std::ptrdiff_t>(result.tracks.size()), t.localCatalogue->recording});
                    }
                    result.tracks.push_back(std::move(t));
                }
                applyPendingRatings(pendingRatings);
                return true;
            };

            // Rating edits live outside the snapshot, so an order that reads
            // them is never remembered.
            const bool rememberOrder = query.sortField != MusicSort::SortField::Rating
                && std::ranges::find(MusicSort::tiebreakChainFor(query.sortField), MusicSort::SortField::Rating)
                    == MusicSort::tiebreakChainFor(query.sortField).end();
            auto &orders = owned.trackOrders.entries;
            std::string orderScope;
            if (rememberOrder) {
                std::erase_if(orders, [&](const TrackOrderMemo::Entry &entry) {
                    return entry.snapshot.lock() != mappedBrowse;
                });
                orderScope = trackOrderScope(query, allArtistsMode);
                const auto held = std::ranges::find_if(orders, [&](const TrackOrderMemo::Entry &entry) {
                    return entry.field == query.sortField && entry.descending == query.sortDescending
                        && entry.reverseGroups == query.reverseGroups
                        && entry.oneFilePerSlot == query.oneFilePerSlot && entry.scope == orderScope;
                });
                if (held != orders.end()) {
                    std::rotate(held, held + 1, orders.end());
                    auto &entry = orders.back();
                    const int total = static_cast<int>(entry.rows.size());
                    result.totalCount = total;
                    const auto [start, end] = computeSliceBounds(total, query);
                    if (start >= end) return result;
                    extendSortedRows(entry.rows, entry.sortedRows, static_cast<std::size_t>(end), cmpIdx);
                    if (!materializePage(entry.rows, start, end)) return {};
                    return result;
                }
            }

            std::unordered_set<std::string_view> allowedAlbumBrowseIds;
            bool filterByAlbumIds = false;
            if (!allArtistsMode) {
                filterByAlbumIds = true;
                if (query.albums.empty()) {
                    allowedAlbumBrowseIds.reserve(artistAlbums.size());
                    for (const std::uint32_t albIdx : artistAlbums) {
                        allowedAlbumBrowseIds.insert(mappedBrowse->string(allBrowseAlbums[albIdx].browseId));
                    }
                } else {
                    for (const auto &keyQ : query.albums) {
                        const std::string keyUtf8 = keyQ;
                        auto albIdxOpt = mappedBrowse->findBrowseAlbum(keyUtf8);
                        if (albIdxOpt && std::ranges::find(artistAlbums, *albIdxOpt) != artistAlbums.end()) {
                            allowedAlbumBrowseIds.insert(mappedBrowse->string(allBrowseAlbums[*albIdxOpt].browseId));
                            continue;
                        }
                        for (const std::uint32_t albIdx : artistAlbums) {
                            const auto &pba = allBrowseAlbums[albIdx];
                            if (mappedBrowse->string(pba.title) == keyUtf8 || mappedBrowse->string(pba.browseId) == keyUtf8) {
                                allowedAlbumBrowseIds.insert(mappedBrowse->string(pba.browseId));
                            }
                        }
                    }
                }
            } else if (!query.albums.empty()) {
                filterByAlbumIds = true;
                std::unordered_set<std::string> wanted;
                for (const auto &a : query.albums) wanted.insert(a);
                for (const auto &pba : allBrowseAlbums) {
                    if (wanted.contains(std::string(mappedBrowse->string(pba.key)))
                        || wanted.contains(std::string(mappedBrowse->string(pba.browseId)))
                        || wanted.contains(std::string(mappedBrowse->string(pba.title)))) {
                        allowedAlbumBrowseIds.insert(mappedBrowse->string(pba.browseId));
                    }
                }
            }

            if (filterByAlbumIds && allowedAlbumBrowseIds.empty()) {
                result.totalCount = 0;
                return result;
            }

            const TrackFilterMatcher matcher(query.filter);
            const auto allTracks = mappedBrowse->tracks();
            std::vector<std::uint32_t> indices;
            if (!filterByAlbumIds && matcher.isEmpty) {
                indices.reserve(allTracks.size());
            }
            std::unordered_set<std::uint64_t> seenAlbumSlots;
            for (std::size_t i = 0; i < allTracks.size(); ++i) {
                if ((i & 4095u) == 0 && cancelled()) return {};
                const auto &tr = allTracks[i];
                if ((tr.flags & muzaiten::projections::TrackFlagMpd) != 0) continue;
                if (query.oneFilePerSlot && (tr.flags & muzaiten::projections::TrackFlagPending) != 0) continue;
                if (!sourceFileStr.empty() && mappedBrowse->string(tr.fileId) != sourceFileStr) continue;
                if (filterByAlbumIds && !allowedAlbumBrowseIds.contains(mappedBrowse->string(tr.albumKey))) continue;
                if (query.oneFilePerSlot && !tr.slot.empty()) {
                    const std::uint64_t slotKey = (static_cast<std::uint64_t>(tr.albumKey.off) << 32) | tr.slot.off;
                    if (!seenAlbumSlots.insert(slotKey).second) continue;
                }
                if (!matcher.isEmpty) {
                    if (!matcher.matches(mappedBrowse->string(tr.title))
                        && !matcher.matches(mappedBrowse->string(tr.artistName))
                        && !matcher.matches(mappedBrowse->string(tr.albumTitle))
                        && !matcher.matches(mappedBrowse->string(tr.albumArtistName))
                        && !matcher.matches(mappedBrowse->string(tr.filename))) {
                        continue;
                    }
                }
                indices.push_back(static_cast<std::uint32_t>(i));
            }

            const int total = static_cast<int>(indices.size());
            result.totalCount = total;
            const auto [start, end] = computeSliceBounds(total, query);
            if (start >= end) return result;

            if (start > 0 && start < total) {
                std::nth_element(indices.begin(), indices.begin() + start, indices.end(), cmpIdx);
            }
            std::partial_sort(indices.begin() + start, indices.begin() + end, indices.end(), cmpIdx);
            if (!materializePage(indices, start, end)) return {};
            if (rememberOrder) {
                // Only a page that starts at the top leaves a sorted prefix behind.
                const std::size_t sortedRows = start == 0 ? static_cast<std::size_t>(end) : 0;
                if (orders.size() >= TrackOrderMemo::maxEntries) orders.erase(orders.begin());
                orders.push_back({mappedBrowse, std::move(orderScope), query.sortField, query.sortDescending,
                    query.reverseGroups, query.oneFilePerSlot, std::move(indices), sortedRows});
            }
            return result;
        }

        if (allArtistsMode) {
            if (query.albums.empty()) {
                for (std::size_t i = 0; i < allBrowseAlbums.size(); ++i) {
                    const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, static_cast<std::uint32_t>(i));
                    append(album, nullptr);
                }
            } else {
                std::unordered_set<std::string> wanted;
                for (const auto &a : query.albums) wanted.insert(a);
                for (std::size_t i = 0; i < allBrowseAlbums.size(); ++i) {
                    const auto &pba = allBrowseAlbums[i];
                    if (wanted.contains(std::string(mappedBrowse->string(pba.key)))
                        || wanted.contains(std::string(mappedBrowse->string(pba.title)))) {
                        const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, static_cast<std::uint32_t>(i));
                        append(album, nullptr);
                    }
                }
            }
        } else if (query.albums.empty()) {
            for (const std::uint32_t albIdx : artistAlbums) {
                const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, albIdx);
                append(album, nullptr);
            }
        } else {
            for (const auto &keyQ : query.albums) {
                const std::string keyUtf8 = keyQ;
                auto albIdxOpt = mappedBrowse->findBrowseAlbum(keyUtf8);
                if (albIdxOpt && std::ranges::find(artistAlbums, *albIdxOpt) != artistAlbums.end()) {
                    const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, *albIdxOpt);
                    append(album, nullptr);
                    continue;
                }
                for (const std::uint32_t albIdx : artistAlbums) {
                    const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, albIdx);
                    if (album.display.title == keyUtf8) {
                        append(album, nullptr);
                    }
                }
            }
        }
        if (!result.tracks.empty()) {
            std::vector<std::pair<std::ptrdiff_t, std::string>> pendingRatings;
            pendingRatings.reserve(static_cast<std::size_t>(result.tracks.size()));
            for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(result.tracks.size()); ++i) {
                if (result.tracks[i].localCatalogue)
                    pendingRatings.push_back({i, result.tracks[i].localCatalogue->recording});
            }
            applyPendingRatings(pendingRatings);
        }
        return result;
    }

    const std::string queryArtistStd = query.artist;
    auto artist = allArtistsMode ? owned.browse.artists.cend() : owned.browse.artists.find(queryArtistStd);
    if (!allArtistsMode && artist == owned.browse.artists.cend() && !queryArtistStd.empty()) {
        for (auto it = owned.browse.artists.cbegin(); it != owned.browse.artists.cend(); ++it) {
            if (it->second.display.name == queryArtistStd) {
                artist = it;
                break;
            }
        }
    }
    if (!allArtistsMode && artist == owned.browse.artists.cend()) {
        if (query.applySlice) result.totalCount = 0;
        return result;
    }
    if (query.page == Page::Albums) {
        struct AlbumViewRef {
            const BrowseAlbum *album = nullptr;
            const std::vector<std::size_t> *matching = nullptr;
        };
        const auto attachHeapAlbumRatings = [&](const std::vector<AlbumViewRef> &browseAlbums) -> bool {
            if (browseAlbums.empty()) return true;
            const auto install = requireRead(core.installation());

            struct PersonalRatingSummary {
                PersonalState state = PersonalState::Unobserved;
                std::optional<unsigned> score;
            };
            std::vector<const BrowseAlbum *> shown;
            for (const auto &view : browseAlbums) {
                if (!view.matching) shown.push_back(view.album);
            }
            const auto albumRatings = readAlbumRatings(core, install.listener, shown, cancelled);
            if (cancelled()) return false;

            struct TrackEntry {
                std::ptrdiff_t albumRow = 0;
                const BrowseFile *source = nullptr;
                std::ptrdiff_t recordingIndex = -1;
            };
            std::vector<TrackEntry> entries;
            std::vector<std::string> recordingSubjects;
            std::unordered_map<std::string, std::ptrdiff_t> recordingIndexById;
            for (std::ptrdiff_t row = 0; row < static_cast<std::ptrdiff_t>(browseAlbums.size()); ++row) {
                if (cancelled()) return false;
                const auto &album = *browseAlbums[row].album;
                const auto *matching = browseAlbums[row].matching;
                const std::size_t count = matching ? matching->size() : album.sources.size();
                std::unordered_set<std::string> seenSlots;
                if (count > 1) seenSlots.reserve(count);
                const auto consider = [&](const BrowseFile &source) {
                    if (count > 1) {
                        const std::string &slotKey = source.slot.empty() ? source.file : source.slot;
                        if (seenSlots.contains(slotKey)) return;
                        seenSlots.insert(slotKey);
                    }
                    std::ptrdiff_t recIdx = -1;
                    auto recording = album.recordingId(source);
                    if (!recording.empty()) {
                        const auto it = recordingIndexById.find(recording);
                        if (it != recordingIndexById.end()) {
                            recIdx = it->second;
                        } else {
                            recIdx = static_cast<std::ptrdiff_t>(recordingSubjects.size());
                            recordingIndexById.emplace(recording, recIdx);
                            recordingSubjects.push_back(std::move(recording));
                        }
                    }
                    entries.push_back({row, &source, recIdx});
                };
                if (matching) {
                    for (const std::size_t idx : *matching) {
                        if (cancelled()) return false;
                        if (idx < album.sources.size()) consider(album.sources[idx]);
                    }
                } else {
                    for (const auto &source : album.sources) {
                        if (cancelled()) return false;
                        consider(source);
                    }
                }
            }

            std::vector<PersonalRatingSummary> recordingRatings(recordingSubjects.size());
            if (!recordingSubjects.empty()) {
                const auto active = requireRead(core.activeRatings(install.listener, recordingSubjects, {}, {{}, cancelled}));
                for (std::size_t i = 0; i < recordingSubjects.size(); ++i) {
                    recordingRatings[i] = {active[i].state, active[i].score};
                }
            }
            if (cancelled()) return false;

            std::vector<std::int64_t> ratingSums(result.albums.size(), 0);
            std::vector<int> ratingCounts(result.albums.size(), 0);
            std::vector<FilePlacementHandle> unobservedFiles;
            std::vector<std::ptrdiff_t> unobservedAlbumRows;
            for (const auto &entry : entries) {
                if (cancelled()) return false;
                if (entry.recordingIndex >= 0) {
                    const auto &rating = recordingRatings[static_cast<std::size_t>(entry.recordingIndex)];
                    if (rating.state == PersonalState::Set && rating.score) {
                        ratingSums[entry.albumRow] += static_cast<std::int64_t>(*rating.score);
                        ++ratingCounts[entry.albumRow];
                        continue;
                    }
                    if (rating.state != PersonalState::Unobserved) {
                        continue;
                    }
                }
                unobservedFiles.push_back({entry.source->file, entry.source->version});
                unobservedAlbumRows.push_back(entry.albumRow);
            }

            if (!unobservedFiles.empty()) {
                requireRead(core.visitLocalFileRatings(unobservedFiles,
                    [&](std::size_t index, int rating) {
                        if (rating >= 0) {
                            const std::ptrdiff_t albumRow = unobservedAlbumRows[index];
                            ratingSums[albumRow] += rating;
                            ++ratingCounts[albumRow];
                        }
                    },
                    [&](std::size_t index, muzaiten::musicdata::ByteView archive, std::int64_t archiveSize) {
                        const int rating = capturedFileRating(archive, archiveSize);
                        if (rating >= 0) {
                            const std::ptrdiff_t albumRow = unobservedAlbumRows[index];
                            ratingSums[albumRow] += rating;
                            ++ratingCounts[albumRow];
                        }
                    }, cancelled));
                if (cancelled()) return false;
            }

            for (std::ptrdiff_t row = 0; row < static_cast<std::ptrdiff_t>(result.albums.size()); ++row) {
                auto &album = result.albums[row];
                album.knownRatingCount = ratingCounts[row];
                album.averageRating0To100 = ratingCounts[row] > 0
                    ? static_cast<int>((ratingSums[row] * 2 + ratingCounts[row]) / (static_cast<std::int64_t>(ratingCounts[row]) * 2))
                    : Rating::unset;
                const auto personal = browseAlbums[row].matching ? std::nullopt
                    : albumRating(albumRatings, *browseAlbums[row].album);
                if (personal) {
                    const auto &release = *personal;
                    if (release.state == PersonalState::Set && release.score) {
                        album.hasUserRating = true;
                        album.effectiveRating0To100 = static_cast<int>(*release.score);
                    } else if (release.state == PersonalState::Unobserved) {
                        album.hasUserRating = false;
                        album.effectiveRating0To100 = album.averageRating0To100;
                    } else {
                        album.hasUserRating = false;
                        album.effectiveRating0To100 = Rating::unset;
                    }
                } else {
                    album.hasUserRating = false;
                    album.effectiveRating0To100 = album.averageRating0To100;
                }
            }
            return true;
        };

        struct HeapAlbumRow {
            AlbumViewRef ref;
            Album display;
            std::string repPath;
            std::size_t origOrder = 0;
        };
        std::vector<HeapAlbumRow> heapRows;
        if (allArtistsMode) {
            heapRows.reserve(owned.browse.albums.size());
            for (auto albumIt = owned.browse.albums.cbegin(); albumIt != owned.browse.albums.cend(); ++albumIt) {
                if (cancelled()) return {};
                if (query.applySlice && !albumMatchesFilter(albumIt->second.display, filterMatcher)) continue;
                heapRows.push_back({{&albumIt->second, nullptr}, albumIt->second.display,
                    albumIt->second.sources.empty() ? std::string{} : albumIt->second.sources.front().path, heapRows.size()});
            }
        } else {
            heapRows.reserve(artist->second.albums.size());
            for (auto it = artist->second.albums.cbegin(); it != artist->second.albums.cend(); ++it) {
                if (cancelled()) return {};
                const auto albumIt = owned.browse.albums.find(it->first);
                if (albumIt == owned.browse.albums.cend()) continue;
                const auto *matching = it->second.empty() ? nullptr : &it->second;
                Album display = albumIt->second.display;
                std::string repPath;
                if (matching) {
                    std::unordered_set<std::string> slotsSeen;
                    slotsSeen.reserve(matching->size());
                    for (const std::size_t idx : *matching) {
                        if (idx >= albumIt->second.sources.size()) continue;
                        const auto &source = albumIt->second.sources[idx];
                        if (repPath.empty()) repPath = source.path;
                        slotsSeen.insert(source.slot.empty() ? source.file : source.slot);
                    }
                    display.trackCount = static_cast<int>(slotsSeen.size());
                } else if (!albumIt->second.sources.empty()) {
                    repPath = albumIt->second.sources.front().path;
                }
                if (query.applySlice && !albumMatchesFilter(display, filterMatcher)) continue;
                heapRows.push_back({{&albumIt->second, matching}, std::move(display), std::move(repPath), heapRows.size()});
            }
        }

        if (!query.applySlice) {
            std::vector<AlbumViewRef> browseAlbums;
            browseAlbums.reserve(static_cast<std::ptrdiff_t>(heapRows.size()));
            result.albums.reserve(static_cast<std::ptrdiff_t>(heapRows.size()));
            result.albumRepresentativePaths.reserve(static_cast<std::ptrdiff_t>(heapRows.size()));
            for (auto &row : heapRows) {
                browseAlbums.push_back(row.ref);
                result.albums.push_back(std::move(row.display));
                result.albumRepresentativePaths.push_back(std::move(row.repPath));
            }
            if (!attachHeapAlbumRatings(browseAlbums)) return {};
            return result;
        }

        const int total = static_cast<int>(heapRows.size());
        result.totalCount = total;
        const auto [start, end] = computeSliceBounds(total, query);
        if (start >= end) return result;

        const auto cmpAlbum = MusicSort::makeComparator<Album>(
            query.sortField,
            query.sortDescending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending,
            query.reverseGroups);
        if (query.sortField != MusicSort::SortField::Rating) {
            const auto cmpRow = [&cmpAlbum](const HeapAlbumRow &a, const HeapAlbumRow &b) {
                if (cmpAlbum(a.display, b.display)) return true;
                if (cmpAlbum(b.display, a.display)) return false;
                return a.origOrder < b.origOrder;
            };
            if (start > 0 && start < total) {
                std::nth_element(heapRows.begin(), heapRows.begin() + start, heapRows.end(), cmpRow);
            }
            std::partial_sort(heapRows.begin() + start, heapRows.begin() + end, heapRows.end(), cmpRow);
            const std::ptrdiff_t sliceLen = static_cast<std::ptrdiff_t>(end - start);
            std::vector<AlbumViewRef> browseAlbums;
            browseAlbums.reserve(sliceLen);
            result.albums.reserve(sliceLen);
            result.albumRepresentativePaths.reserve(sliceLen);
            for (int i = start; i < end; ++i) {
                auto &row = heapRows[static_cast<std::size_t>(i)];
                browseAlbums.push_back(row.ref);
                result.albums.push_back(std::move(row.display));
                result.albumRepresentativePaths.push_back(std::move(row.repPath));
            }
            if (!attachHeapAlbumRatings(browseAlbums)) return {};
            return result;
        }

        std::vector<AlbumViewRef> browseAlbums;
        browseAlbums.reserve(static_cast<std::ptrdiff_t>(heapRows.size()));
        result.albums.reserve(static_cast<std::ptrdiff_t>(heapRows.size()));
        result.albumRepresentativePaths.reserve(static_cast<std::ptrdiff_t>(heapRows.size()));
        for (auto &row : heapRows) {
            browseAlbums.push_back(row.ref);
            result.albums.push_back(std::move(row.display));
            result.albumRepresentativePaths.push_back(std::move(row.repPath));
        }
        if (!attachHeapAlbumRatings(browseAlbums)) return {};
        std::vector<std::ptrdiff_t> order(static_cast<std::size_t>(result.albums.size()));
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = static_cast<std::ptrdiff_t>(i);
        const auto cmpRated = [&](std::ptrdiff_t a, std::ptrdiff_t b) {
            if (cmpAlbum(result.albums[a], result.albums[b])) return true;
            if (cmpAlbum(result.albums[b], result.albums[a])) return false;
            return a < b;
        };
        if (start > 0 && start < total) {
            std::nth_element(order.begin(), order.begin() + start, order.end(), cmpRated);
        }
        std::partial_sort(order.begin() + start, order.begin() + end, order.end(), cmpRated);
        std::vector<Album> slicedAlbums;
        std::vector<std::string> slicedPaths;
        slicedAlbums.reserve(static_cast<std::ptrdiff_t>(end - start));
        slicedPaths.reserve(static_cast<std::ptrdiff_t>(end - start));
        for (int i = start; i < end; ++i) {
            const std::ptrdiff_t idx = order[static_cast<std::size_t>(i)];
            slicedAlbums.push_back(std::move(result.albums[idx]));
            slicedPaths.push_back(std::move(result.albumRepresentativePaths[idx]));
        }
        result.albums = std::move(slicedAlbums);
        result.albumRepresentativePaths = std::move(slicedPaths);
        return result;
    }

    if (query.applySlice) {
        struct AlbumSelection {
            const BrowseAlbum *album = nullptr;
            const std::vector<std::size_t> *matching = nullptr;
        };
        std::vector<AlbumSelection> selectedAlbums;
        if (allArtistsMode) {
            if (query.albums.empty()) {
                selectedAlbums.reserve(owned.browse.albums.size());
                for (auto it = owned.browse.albums.cbegin(); it != owned.browse.albums.cend(); ++it) {
                    selectedAlbums.push_back({&it->second, nullptr});
                }
            } else {
                std::unordered_set<std::string> wanted;
                for (const auto &a : query.albums) wanted.insert(a);
                for (auto it = owned.browse.albums.cbegin(); it != owned.browse.albums.cend(); ++it) {
                    if (wanted.contains(it->first) || wanted.contains(it->second.display.title)) {
                        selectedAlbums.push_back({&it->second, nullptr});
                    }
                }
            }
        } else if (query.albums.empty()) {
            selectedAlbums.reserve(artist->second.albums.size());
            for (auto it = artist->second.albums.cbegin(); it != artist->second.albums.cend(); ++it) {
                const auto album = owned.browse.albums.find(it->first);
                if (album != owned.browse.albums.cend()) {
                    selectedAlbums.push_back({&album->second, it->second.empty() ? nullptr : &it->second});
                }
            }
        } else {
            for (const auto &keyQ : query.albums) {
                const std::string key = keyQ;
                const auto matchIt = artist->second.albums.find(key);
                if (matchIt != artist->second.albums.cend()) {
                    const auto album = owned.browse.albums.find(key);
                    if (album != owned.browse.albums.cend()) {
                        selectedAlbums.push_back({&album->second, matchIt->second.empty() ? nullptr : &matchIt->second});
                    }
                    continue;
                }
                for (auto it = artist->second.albums.cbegin(); it != artist->second.albums.cend(); ++it) {
                    const auto album = owned.browse.albums.find(it->first);
                    if (album != owned.browse.albums.cend() && album->second.display.title == key) {
                        selectedAlbums.push_back({&album->second, it->second.empty() ? nullptr : &it->second});
                    }
                }
            }
        }

        std::size_t estimatedSources = 0;
        for (const auto &sel : selectedAlbums) {
            estimatedSources += sel.matching ? sel.matching->size() : sel.album->sources.size();
        }
        constexpr std::size_t kSmallMaterializeThreshold = 2000;
        if (estimatedSources <= kSmallMaterializeThreshold) {
            for (const auto &sel : selectedAlbums) {
                append(*sel.album, nullptr, sel.matching);
                if (cancelled()) return {};
            }
            if (!result.tracks.empty()) {
                std::vector<std::pair<std::ptrdiff_t, std::string>> pendingRatings;
                pendingRatings.reserve(static_cast<std::size_t>(result.tracks.size()));
                for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(result.tracks.size()); ++i) {
                    if (result.tracks[i].localCatalogue)
                        pendingRatings.push_back({i, result.tracks[i].localCatalogue->recording});
                }
                applyPendingRatings(pendingRatings);
            }
            if (!filterMatcher.isEmpty) {
                std::vector<Track> matched;
                matched.reserve(result.tracks.size());
                for (Track &t : result.tracks) {
                    if (trackMatchesFilter(t, filterMatcher)) matched.push_back(std::move(t));
                }
                result.tracks = std::move(matched);
            }
            const auto cmpTrack = MusicSort::makeComparator<Track>(
                query.sortField,
                query.sortDescending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending,
                query.reverseGroups);
            std::stable_sort(result.tracks.begin(), result.tracks.end(), cmpTrack);
            const int total = static_cast<int>(result.tracks.size());
            result.totalCount = total;
            const auto [start, end] = computeSliceBounds(total, query);
            if (start >= end) {
                result.tracks.clear();
                return result;
            }
            std::vector<Track> sliced;
            sliced.reserve(static_cast<std::ptrdiff_t>(end - start));
            for (int i = start; i < end; ++i) sliced.push_back(std::move(result.tracks[i]));
            result.tracks = std::move(sliced);
            return result;
        }

        // Large unmapped fallback: collect lightweight BrowseFile references,
        // filter and sort compactly, and materialize only [start, end) tracks
        // from SQLite so DirectoryBudget is never exhausted.
        std::vector<CompactBrowseSourceRef> refs;
        refs.reserve(estimatedSources);
        for (const auto &sel : selectedAlbums) {
            if (cancelled()) return {};
            const auto &album = *sel.album;
            std::unordered_set<std::string> seenSlots;
            const auto considerSource = [&](std::size_t idx) {
                if (idx >= album.sources.size()) return;
                const auto &src = album.sources[idx];
                if (!sourceFileStr.empty() && sourceFileStr != src.file) return;
                if (query.oneFilePerSlot && !src.slot.empty()) {
                    if (seenSlots.contains(src.slot)) return;
                    seenSlots.insert(src.slot);
                }
                const auto slash = src.path.rfind('/');
                std::string filename = slash != std::string::npos ? src.path.substr(slash + 1) : src.path;
                refs.push_back({&album, idx, std::move(filename), src.title, refs.size()});
            };
            if (sel.matching) {
                for (const std::size_t idx : *sel.matching) considerSource(idx);
            } else {
                for (std::size_t idx = 0; idx < album.sources.size(); ++idx) considerSource(idx);
            }
        }

        // Scanner slots may lack a layout title, and the index holds no track
        // artist, duration, size or rating. Read the values that the displayed
        // track will have before choosing the page, even on a cache miss.
        const bool readsEveryFile = !filterMatcher.isEmpty || sortReadsFileSummary(query.sortField);
        if (readsEveryFile || query.sortField == MusicSort::SortField::Title) {
            std::unordered_multimap<std::string_view, std::size_t> wanted;
            for (std::size_t i = 0; i < refs.size(); ++i) {
                const auto &ref = refs[i];
                if (!readsEveryFile && !ref.title.empty()) continue;
                wanted.emplace(ref.album->sources[ref.sourceIdx].file, i);
            }
            if (!wanted.empty()) {
                requireRead(core.visitLocalFileSummaries(roots, [&](const CoreStore::LocalFileSummaryRow &row) {
                    const auto [first, last] = wanted.equal_range(row.fileId);
                    for (auto it = first; it != last; ++it) {
                        auto &ref = refs[it->second];
                        const auto &src = ref.album->sources[ref.sourceIdx];
                        if (src.version != row.placementVersion || src.path != representablePath(row.path)) continue;
                        auto shown = projectLocalSummary(row, src.path);
                        if (ref.title.empty()) ref.title = std::move(shown.title);
                        ref.artist = std::move(shown.artistName);
                        ref.durationMs = shown.durationMs;
                        ref.fileSize = shown.fileSize;
                        ref.fileMtime = shown.fileMtime;
                        ref.rating = shown.effectiveRating0To100;
                    }
                }, cancelled));
            }
            if (!filterMatcher.isEmpty) {
                std::erase_if(refs, [&](const CompactBrowseSourceRef &ref) {
                    return !filterMatcher.matches(ref.title)
                        && !filterMatcher.matches(ref.artist)
                        && !filterMatcher.matches(ref.album->display.title)
                        && !filterMatcher.matches(ref.album->display.albumArtistName)
                        && !filterMatcher.matches(ref.filename);
                });
            }
        }
        if (query.sortField == MusicSort::SortField::Rating && !refs.empty()) {
            std::vector<std::string> subjects;
            std::vector<std::size_t> rows;
            for (std::size_t i = 0; i < refs.size(); ++i) {
                auto recording = refs[i].album->recordingId(refs[i].album->sources[refs[i].sourceIdx]);
                if (recording.empty()) continue;
                subjects.push_back(std::move(recording));
                rows.push_back(i);
            }
            if (!subjects.empty()) {
                const auto install = requireRead(core.installation());
                const auto active = requireRead(core.activeRatings(install.listener, subjects, {}, {{}, cancelled}));
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    if (active[i].state == PersonalState::Unobserved) continue;
                    refs[rows[i]].rating = active[i].score ? static_cast<int>(*active[i].score) : Rating::unset;
                }
            }
        }
        const int total = static_cast<int>(refs.size());
        result.totalCount = total;
        const auto [start, end] = computeSliceBounds(total, query);
        if (start >= end) return result;

        const auto cmpRef = [&](const CompactBrowseSourceRef &a, const CompactBrowseSourceRef &b) {
            return compareCompactSourcesStrict(query.sortField, query.sortDescending, query.reverseGroups, a, b);
        };
        if (start > 0 && start < total) {
            std::nth_element(refs.begin(), refs.begin() + start, refs.end(), cmpRef);
        }
        std::partial_sort(refs.begin() + start, refs.begin() + end, refs.end(), cmpRef);

        result.tracks.reserve(static_cast<std::ptrdiff_t>(end - start));
        std::vector<std::pair<std::ptrdiff_t, std::string>> pendingRatings;
        pendingRatings.reserve(static_cast<std::size_t>(end - start));
        for (int i = start; i < end; ++i) {
            if (cancelled()) return {};
            const auto &ref = refs[static_cast<std::size_t>(i)];
            const auto &album = *ref.album;
            const auto &source = album.sources[ref.sourceIdx];
            requireRead(core.visitLocalFile(source.path,
                {source.file, source.version}, [&](const LocalDirectoryFile &file) {
                    if (file.pending && query.oneFilePerSlot) return;
                    auto track = projectBrowseFile(file, source, album);
                    if (acceptedKeys.contains(track.selectionKey())) return;
                    budget.accept(sizeof(Track) + 6 * static_cast<std::ptrdiff_t>(source.path.size()) + std::max<std::int64_t>(file.archiveSize, 0));
                    acceptedKeys.insert(track.selectionKey());
                    if (track.localCatalogue)
                        pendingRatings.push_back({result.tracks.size(), track.localCatalogue->recording});
                    result.tracks.push_back(std::move(track));
                }, /*allowNewerVersion=*/true, FileCheck::Recorded));
        }
        applyPendingRatings(pendingRatings);
        return result;
    }

    if (allArtistsMode) {
        if (query.albums.empty()) {
            for (auto it = owned.browse.albums.cbegin(); it != owned.browse.albums.cend(); ++it) {
                append(it->second, nullptr, nullptr);
            }
        } else {
            std::unordered_set<std::string> wanted;
            for (const auto &a : query.albums) wanted.insert(a);
            for (auto it = owned.browse.albums.cbegin(); it != owned.browse.albums.cend(); ++it) {
                if (wanted.contains(it->first) || wanted.contains(it->second.display.title)) {
                    append(it->second, nullptr, nullptr);
                }
            }
        }
    } else if (query.albums.empty()) {
        for (auto it = artist->second.albums.cbegin(); it != artist->second.albums.cend(); ++it) {
            const auto album = owned.browse.albums.find(it->first);
            if (album != owned.browse.albums.cend())
                append(album->second, nullptr, it->second.empty() ? nullptr : &it->second);
        }
    } else {
        for (const auto &keyQ : query.albums) {
            const std::string key = keyQ;
            const auto matchIt = artist->second.albums.find(key);
            if (matchIt != artist->second.albums.cend()) {
                const auto album = owned.browse.albums.find(key);
                if (album != owned.browse.albums.cend())
                    append(album->second, nullptr, matchIt->second.empty() ? nullptr : &matchIt->second);
                continue;
            }
            for (auto it = artist->second.albums.cbegin(); it != artist->second.albums.cend(); ++it) {
                const auto album = owned.browse.albums.find(it->first);
                if (album != owned.browse.albums.cend() && album->second.display.title == key)
                    append(album->second, nullptr, it->second.empty() ? nullptr : &it->second);
            }
        }
    }
    if (!result.tracks.empty()) {
        std::vector<std::pair<std::ptrdiff_t, std::string>> pendingRatings;
        pendingRatings.reserve(static_cast<std::size_t>(result.tracks.size()));
        for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(result.tracks.size()); ++i) {
            if (result.tracks[i].localCatalogue)
                pendingRatings.push_back({i, result.tracks[i].localCatalogue->recording});
        }
        applyPendingRatings(pendingRatings);
    }
    return result;
}

template<class Visit>
void readSelectedFile(const CorePath &path, ReadStores &owned, const Track &track, bool acceptCompletedCapture,
    const std::function<bool()> &cancelled, Visit visit)
{
    const auto &native = track.path;
    if (representablePath(native) != track.path) return;
    std::error_code ec;
    const auto parentFs = std::filesystem::absolute(std::filesystem::path(native), ec).lexically_normal().parent_path();
    std::string parentStr = parentFs.string();
    if (parentStr.empty()) parentStr = "/";
    while (parentStr.size() > 1 && parentStr.back() == '/') parentStr.pop_back();
    struct stat parentSt{};
    if (::lstat(parentStr.c_str(), &parentSt) != 0 || S_ISLNK(parentSt.st_mode) || !S_ISDIR(parentSt.st_mode)) return;
    if (!track.localFile->adHoc) {
        const auto scope = configuredLocalRoots(owned.library, parentStr);
        if (scope && std::ranges::none_of(*scope, [&](const auto &root) {
            return native.starts_with(root == "/" ? root : root + '/');
        })) return;
    }
    if (cancelled()) return;

    auto [core, snapshot] = owned.core.acquire(path);
    const auto &selected = *track.localFile;
    FilePlacementHandle handle{selected.id, selected.placementVersion};
    bool found = false;
    const auto project = [&](const LocalDirectoryFile &file) {
        if (file.placementVersion == selected.placementVersion) {
            if (!scanWitnessMatchesPersisted(selected.observed, file.observed)) return;
        } else if (file.placementVersion < selected.placementVersion || file.pending || file.archive.empty()) {
            return;
        } else if (track.localCatalogue && !track.localCatalogue->observedRecording.empty()
            && file.recording != track.localCatalogue->observedRecording
            && requireRead(core.standingRecording(file.id, file.recording)) != track.localCatalogue->observedRecording) {
            return;
        } else if (!acceptCompletedCapture && !scanWitnessMatchesPersisted(selected.observed, file.observed)) {
            if (!requireRead(core.isRatingPublicationSuccessor(file.id, selected.observed, file.observed))) return;
            const auto live = scanPathWitness(native);
            if (!live || *live != file.observed) return;
        }
        found = true;
        auto details = projectLocalFile(file, track.path);
        const std::string recording = track.localCatalogue ? track.localCatalogue->recording
            : std::string(file.recording);
        applyLocalRating(core, details.first, recording, cancelled);
        visit(std::move(details), file.pending);
    };
    requireRead(core.visitLocalFile(native, handle, project, /*allowNewerVersion=*/true));
    if (!found && acceptCompletedCapture && handle.version < std::numeric_limits<std::int64_t>::max() && !cancelled()) {
        ++handle.version;
        requireRead(core.visitLocalFile(native, handle, project, /*allowNewerVersion=*/true));
    }
}

template<class T>
Async::Result<T> localResult(Async::RequestId id, Async::Revision revision, Async::Status status, Async::Error error, T value)
{
    return {id, revision, status, status == Async::Status::Ok ? std::make_optional(std::move(value)) : std::nullopt,
        std::move(error)};
}

} // namespace

void LibraryReader::localDirectory(muzaiten::native::AliveToken context, Async::Revision revision, std::string directory,
    std::function<void(Async::Result<DirectoryRows>)> done)
{
    if (!m_catalogue) {
        read(context, revision, [directory](Stores &stores) {
            DirectoryRows rows;
            const std::string dirStd = directory;
            for (const auto &d : stores.library.localLibraryDirectories(dirStd))
                rows.directories.push_back(d);
            if (!directory.empty()) {
                const auto tracks = stores.library.tracksForDirectory(dirStd);
                rows.tracks = std::vector<Track>(tracks.begin(), tracks.end());
                if (rows.directories.empty() && rows.tracks.empty()) {
                    for (const auto &d : stores.library.localLibraryDirectories())
                        rows.rootDirectories.push_back(d);
                }
            }
            return rows;
        }, std::move(done));
        return;
    }
    auto value = std::make_shared<DirectoryRows>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, budgets = m_impl->budgets, value, directory = std::move(directory)](ReadStores &owned, const auto &cancelled) {
            *value = selectedDirectory(*path, owned, directory, budgets->snapshot(), cancelled);
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

void LibraryReader::recordedDirectory(muzaiten::native::AliveToken context, Async::Revision revision,
    std::string directory, bool includeRows, std::function<void(Async::Result<DirectoryCatalogue>)> done)
{
    if (!m_catalogue) {
        read(std::move(context), revision, [directory = std::move(directory), includeRows](Stores &stores) {
            DirectoryCatalogue catalogue;
            if (directory.empty()) return catalogue;
            if (includeRows) {
                catalogue.rows.directories = stores.library.localLibraryDirectories(directory);
                catalogue.rows.tracks = stores.library.tracksForDirectory(directory);
            }
            DirectoryChildren children(directory);
            catalogue.childrenKnown = stores.library.visitDirectoryTree(directory, kMaxDirectoryTreeFiles,
                [&](const std::string &file) { children.add(file); });
            if (catalogue.childrenKnown) catalogue.children = children.take();
            return catalogue;
        }, std::move(done));
        return;
    }
    auto value = std::make_shared<DirectoryCatalogue>();
    m_impl->workers.submitCancellable(std::move(context), revision,
        [path = m_catalogue, budgets = m_impl->budgets, value, directory = std::move(directory), includeRows](
            ReadStores &owned, const auto &cancelled) {
            *value = selectedRecordedDirectory(*path, owned, directory, includeRows, budgets->snapshot(), cancelled);
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

void LibraryReader::localFileDetails(muzaiten::native::AliveToken context, Track track,
    std::function<void(Async::Result<LocalFileDetails>)> done)
{
    assert(m_catalogue && track.localFile);
    auto value = std::make_shared<LocalFileDetails>();
    m_impl->workers.submitCancellable(context, 1,
        [path = m_catalogue, value, track = std::move(track)](ReadStores &owned, const auto &cancelled) {
            readSelectedFile(*path, owned, track, false, cancelled,
                [&](auto details, bool) { *value = std::move(details); });
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

void LibraryReader::localFileForPlayback(muzaiten::native::AliveToken context, Async::Revision revision, Track track,
    std::function<void(Async::Result<std::optional<PlaybackFile>>)> done)
{
    assert(m_catalogue && track.localFile);
    auto value = std::make_shared<std::optional<PlaybackFile>>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, value, track = std::move(track)](ReadStores &owned, const auto &cancelled) {
            const bool mayHaveBeenPending = track.sampleRateHz <= 0 && track.channels <= 0;
            readSelectedFile(*path, owned, track, mayHaveBeenPending, cancelled,
                [&](auto details, bool pending) { value->emplace(std::move(details.first), pending); });
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

namespace {
template<class Call>
auto readCoreStore(LibraryReader::CoreCache *cache, const CorePath &path, Call call)
{
    if (cache) {
        auto [core, snapshot] = cache->acquire(path);
        return call(core);
    }
    auto core = requireRead(CoreStore::open(path));
    return call(core);
}
}

LibraryReader::Stores::TrackPlays LibraryReader::Stores::trackPlays(const Track &track) const
{
    if (!selectedHistory) {
        const auto rows = history.trackAffinities();
        const auto it = rows.find(track.path);
        if (it == rows.end()) return {};
        return {std::max(it->second.listenCount, it->second.playEvents), it->second.lastPlayedAtSecs};
    }
    using namespace muzaiten::projections;
    return readCoreStore(coreCache, selectedHistory->corePath(), [&](const CoreStore &core) -> TrackPlays {
        const auto compiled = openOrCompileHistoryAffinity(*selectedHistory, core, nullptr, cancelled);
        if (!compiled.ok) {
            throw AsyncStoreRejection(compiled.error.empty() ? "Listen history could not be read" : compiled.error);
        }
        AffinityTrackTarget target;
        target.path = track.path;
        if (track.localFile) target.fileId = track.localFile->id;
        const auto canonical = [&](const std::string &recording) {
            return recording.empty() ? recording : requireRead(core.canonicalRecordings({&recording, 1})).front();
        };
        if (track.localCatalogue) {
            target.canonicalRecording = canonical(track.localCatalogue->recording);
            target.observedCanonicalRecording = canonical(track.localCatalogue->observedRecording);
        }
        // Plays reach the delta and history.sqlite together, so a table compiled
        // just now already holds what the delta would add.
        const auto delta = compiled.fromCache
            ? HistoryAffinityRegistry::deltaFor(historyAffinityProjectionPath(*selectedHistory)) : nullptr;
        const auto rows = compiled.snapshot
            ? compiled.snapshot->resolveForLibrary({&target, 1}, {}, delta.get())
            : resolveHistoryAffinityFallback(*compiled.fallback, {&target, 1}, {}, delta.get());
        const auto it = rows.find(track.path);
        if (it == rows.end()) return {};
        return {std::max(it->second.listenCount, it->second.playEvents), it->second.lastPlayedAtSecs};
    });
}

std::int64_t LibraryReader::Stores::mpdSourceId() const
{
    if (!selectedCatalogue) return library.mpdSourceId();
    return readCoreStore(coreCache, *selectedCatalogue, [](const CoreStore &core) {
        return requireRead(core.mpdSourceId());
    });
}

std::vector<Artist> LibraryReader::Stores::mpdAlbumArtists() const
{
    if (!selectedCatalogue) {
        const auto v = library.mpdAlbumArtists();
        return std::vector<Artist>(v.begin(), v.end());
    }
    return readCoreStore(coreCache, *selectedCatalogue, [](const CoreStore &core) {
        const auto rows = requireRead(core.mpdAlbumArtists());
        std::vector<Artist> out;
        out.reserve(static_cast<std::ptrdiff_t>(rows.size()));
        for (const auto &r : rows) {
            Artist a;
            a.name = r.name;
            a.albumCount = r.albumCount;
            out.push_back(std::move(a));
        }
        return out;
    });
}

std::vector<Album> LibraryReader::Stores::mpdAlbumsForArtist(const std::string &artist, const std::string &musicDirectory) const
{
    if (!selectedCatalogue) {
        const auto v = library.mpdAlbumsForArtist(artist, musicDirectory);
        return std::vector<Album>(v.begin(), v.end());
    }
    return readCoreStore(coreCache, *selectedCatalogue, [&](const CoreStore &core) {
        const auto rows = requireRead(core.mpdAlbumsForArtist(artist));
        std::vector<Album> out;
        out.reserve(static_cast<std::ptrdiff_t>(rows.size()));
        for (const auto &r : rows) {
            Album a;
            a.title = r.title;
            a.albumArtistName = r.albumArtistName;
            a.date = r.date;
            a.representativeDir = r.representativeDir;
            a.trackCount = r.trackCount;
            out.push_back(std::move(a));
        }
        return out;
    });
}

std::vector<Track> LibraryReader::Stores::mpdTracksForArtist(const std::string &artist, const std::string &musicDirectory,
    const std::vector<std::string> &albums) const
{
    std::vector<std::string> stdAlbums;
    stdAlbums.reserve(static_cast<std::size_t>(albums.size()));
    for (const std::string &a : albums) stdAlbums.push_back(a);
    if (!selectedCatalogue) {
        const auto v = library.mpdTracksForArtist(artist, musicDirectory, stdAlbums);
        return std::vector<Track>(v.begin(), v.end());
    }
    return readCoreStore(coreCache, *selectedCatalogue, [&](const CoreStore &core) {
        const auto rows = requireRead(core.mpdTracksForArtist(artist, stdAlbums));
        std::vector<Track> out;
        out.reserve(static_cast<std::ptrdiff_t>(rows.size()));
        for (const auto &r : rows) {
            Track t;
            t.path = r.path;
            t.parentDir = r.parentDir;
            t.filename = r.filename;
            t.title = r.title;
            t.artistName = r.artistName;
            t.albumArtistName = r.albumArtistName;
            t.albumTitle = r.albumTitle;
            t.trackNumber = r.trackNumber;
            t.discNumber = r.discNumber;
            t.durationMs = r.durationMs;
            t.date = r.date;
            t.musicBrainz.artistId = r.mbArtistId;
            t.musicBrainz.albumArtistId = r.mbAlbumArtistId;
            t.musicBrainz.releaseId = r.mbReleaseId;
            t.musicBrainz.recordingId = r.mbRecordingId;
            t.musicBrainz.trackId = r.mbTrackId;
            out.push_back(std::move(t));
        }
        return out;
    });
}

void LibraryReader::localCatalogue(muzaiten::native::AliveToken context, Async::Revision revision, CatalogueQuery query,
    std::function<void(Async::Result<CatalogueRows>)> done)
{
    assert(m_catalogue);
    auto value = std::make_shared<CatalogueRows>();
    auto toPublish = std::make_shared<std::optional<PublishBrowsePayload>>();
    m_impl->catalogue->submitCancellable(context, revision,
        [path = m_catalogue, budgets = m_impl->budgets, scanActivity = m_impl->scanActivity, value, toPublish,
         query = std::move(query)](ReadStores &owned, const auto &cancelled) {
            *value = selectedCatalogue(*path, owned, query, *budgets, *scanActivity, cancelled, *toPublish);
        }, [this, value, toPublish, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            if (status == Async::Status::Ok && *toPublish
                && !m_impl->scanActivity->running.load(std::memory_order_acquire))
                m_impl->publishBrowse(m_catalogue, std::move(**toPublish));
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

LibraryReader::CoreFileStamp LibraryReader::statCoreFileStamp(const std::string &coreFilePath)
{
    const auto statOne = [](const std::string &path) -> FileStatStamp {
        FileStatStamp out;
        if (path.empty()) return out;
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0) return out;
        out.exists = true;
        out.dev = static_cast<std::uint64_t>(st.st_dev);
        out.ino = static_cast<std::uint64_t>(st.st_ino);
        out.size = static_cast<std::int64_t>(st.st_size);
        out.mtimeSec = static_cast<std::int64_t>(st.st_mtim.tv_sec);
        out.mtimeNsec = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
        return out;
    };
    CoreFileStamp stamp;
    stamp.mainFile = statOne(coreFilePath);
    if (!coreFilePath.empty()) {
        stamp.walFile = statOne(coreFilePath + "-wal");
    }
    return stamp;
}

void LibraryReader::corePlaylists(muzaiten::native::AliveToken context, Async::Revision revision, std::optional<std::string> playlist,
    bool includeItems, std::function<void(Async::Result<PlaylistSnapshot>)> done)
{
    assert(m_catalogue);
    auto snapshot = std::make_shared<PlaylistSnapshot>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, budgets = m_impl->budgets, routing = m_impl->routing, snapshot, playlist = std::move(playlist), includeItems](ReadStores &owned, const auto &cancelled) {
            using namespace muzaiten::musicdata;
            const auto limits = budgets->snapshot();
            const auto serviceRouting = routing->snapshot();
            const auto text = [](const Value &body, std::string_view key) {
                return std::string(textMember(body, key));
            };
            const auto number = [](const Value &body, std::string_view key) -> std::int64_t {
                const auto *field = get<std::uint64_t>(member(body, key));
                return field && std::in_range<std::int64_t>(*field) ? static_cast<std::int64_t>(*field) : 0;
            };
            const CoreFileStamp beforeStamp = statCoreFileStamp(path->filePath());
            auto [core, coreSnapshot] = owned.core.acquire(*path, "core_playlists");
            const auto recordFileStamp = muzaiten::native::makeScopeGuard([&] {
                if (!cancelled() && beforeStamp.mainFile.exists) {
                    const CoreFileStamp afterStamp = statCoreFileStamp(path->filePath());
                    if (beforeStamp == afterStamp) {
                        snapshot->fileStamp = beforeStamp;
                    }
                }
            });
            std::vector<CorePlaylist> playlists;
            if (playlist) {
                auto row = requireRead(core.playlist(*playlist), "core_playlists");
                if (row) playlists.push_back(std::move(*row));
            } else {
                playlists = requireRead(core.playlists(), "core_playlists");
            }
            const auto roots = includeItems ? configuredLocalRoots(owned.library, {}) : std::nullopt;
            const auto installation = includeItems ? std::optional(requireRead(core.installation(), "core_playlists")) : std::nullopt;
            if (installation) snapshot->frontier = installation->frontier;
            std::optional<LegacySource::PlaybackWitnesses> bridge;
            bool hasLegacyWitnesses = false;
            if (includeItems) {
                bridge.emplace(*path);
                hasLegacyWitnesses = bridge->hasWitnesses();
            }
            DirectoryBudget budget{limits.playlistMemoryBytes, "core_playlists",
                "The playlist view exceeds the memory limit"};
            for (const auto &[row, header, count] : playlists) {
                if (cancelled()) return;
                const auto id = text(header, "playlist");
                snapshot->playlists.push_back(Playlist{row, text(header, "name"), text(header, "description"),
                    number(header, "created_at"), number(header, "updated_at"), static_cast<int>(count), id, text(header, "ordering"), text(header, "revision")});
                if (!includeItems) continue;
                auto &items = snapshot->items[row];
                struct PendingResolved {
                    std::ptrdiff_t itemIndex = 0;
                    std::string recording;
                    std::string boundSource;
                    std::string connectionId;
                    bool hasConnection = false;
                };
                std::vector<PendingResolved> pendingResolved;
                requireRead(core.visitPlaylistEditorRows(id, [&](const PlaylistEditorRow &editorRow) {
                    const auto rowId = editorRow.row;
                    const auto place = editorRow.place;
                    const auto bytes = editorRow.body;
                    const auto privateMatch = editorRow.legacyMatch;
                    const auto editorMetadata = editorRow.editorMetadata;
                    budget.accept(sizeof(PlaylistItem) + static_cast<std::ptrdiff_t>(bytes.size() + privateMatch.size() + editorMetadata.size()));
                    const auto body = decodeRecord(bytes);
                    const auto *display = member(body, "display");
                    const auto *extensions = member(body, "extensions");
                    const auto *details = member(extensions, "org.muzaiten");
                    const auto *legacySource = member(extensions, "org.muzaiten.legacy-source.v1");
                    PlaylistItem item;
                    item.id = rowId;
                    item.playlistId = row;
                    item.ordinal = static_cast<int>(place);
                    item.occurrenceId = text(body, "id");
                    item.recordingId = text(body, "recording");
                    item.boundSourceId = text(body, "bound_to");
                    item.sourceText = text(body, "text");
                    if (details) {
                        item.comment = text(*details, "comment");
                        item.query = text(*details, "query");
                        item.externalId = text(*details, "external_id");
                        item.addedAt = number(*details, "added_at");
                        item.modifiedAt = number(*details, "modified_at");
                    }
                    if (legacySource && item.comment.empty())
                        item.comment = text(*legacySource, "comment");
                    if (!privateMatch.empty()) {
                        const auto evidence = decodeRecord(privateMatch);
                        const auto *value = member(evidence, "value");
                        if (textMember(evidence, "class") == "private" && get<Value::Map>(value)) {
                            if (!member(body, "text")) item.sourceText = text(*value, "source_text");
                            if (!member(details, "query")) item.query = text(*value, "query");
                            if (!member(details, "external_id")) item.externalId = text(*value, "external_id");
                            if (!member(details, "added_at")) item.addedAt = number(*value, "added_at");
                            if (!member(details, "modified_at")) item.modifiedAt = number(*value, "modified_at");
                            for (const auto &candidate : muzaiten::musicdata::items(member(value, "candidates"))) {
                                if (const auto *locator = get<std::string>(&candidate)) {
                                    budget.accept(sizeof(std::string) + static_cast<std::ptrdiff_t>(locator->size()));
                                    item.candidatePaths.push_back(*locator);
                                }
                            }
                        }
                    }
                    std::string reviewStatus;
                    if (!editorMetadata.empty()) {
                        const auto evidence = decodeRecord(editorMetadata);
                        const auto *value = member(evidence, "value");
                        if (textMember(evidence, "class") == "private" && get<Value::Map>(value)) {
                            if (member(*value, "query")) item.query = text(*value, "query");
                            if (member(*value, "external_id")) item.externalId = text(*value, "external_id");
                            if (member(*value, "added_at")) item.addedAt = number(*value, "added_at");
                            if (member(*value, "modified_at")) item.modifiedAt = number(*value, "modified_at");
                            if (const auto *cleared = get<bool>(member(*value, "candidates_cleared")); cleared && *cleared)
                                item.candidatePaths.clear();
                            if (const auto *paths = get<Value::Array>(member(*value, "candidates"))) {
                                item.candidatePaths.clear();
                                for (const auto &candidate : *paths) {
                                    if (const auto *locator = get<std::string>(&candidate)) {
                                        budget.accept(sizeof(std::string) + static_cast<std::ptrdiff_t>(locator->size()));
                                        item.candidatePaths.push_back(*locator);
                                    }
                                }
                            }
                            reviewStatus = text(*value, "review_status");
                            if (const auto t = text(*value, "supplied_title"); !t.empty())
                                item.extensionSuppliedDisplay.title = t;
                            if (const auto a = text(*value, "supplied_artist"); !a.empty())
                                item.extensionSuppliedDisplay.artist = a;
                            if (const auto al = text(*value, "supplied_album"); !al.empty())
                                item.extensionSuppliedDisplay.album = al;
                            if (const auto dur = number(*value, "supplied_duration_ms"); dur > 0)
                                item.extensionSuppliedDisplay.durationMs = dur;
                        }
                    }
                    if (editorRow.comment) {
                        budget.accept(static_cast<std::ptrdiff_t>(editorRow.comment->size()));
                        item.comment = *editorRow.comment;
                    }
                    if (display) {
                        item.titleSnapshot = text(*display, "title");
                        item.artistSnapshot = text(*display, "artist");
                        item.albumSnapshot = text(*display, "album");
                        item.durationMs = number(*display, "duration_ms");
                    }
                    item.coreBody.assign(bytes.begin(), bytes.end());
                    const auto status = textMember(body, "status");
                    item.status = status == "unresolved" ? PlaylistItemStatus::Pending : PlaylistItemStatus::Missing;
                    if (status == "resolved" && reviewStatus == "approximate")
                        item.status = PlaylistItemStatus::Approximate;
                    if (status == "unresolved" && (reviewStatus == "multi_match"
                        || (reviewStatus.empty() && !item.candidatePaths.empty())))
                        item.status = PlaylistItemStatus::MultiMatch;
                    const std::ptrdiff_t itemIndex = items.size();
                    if (status == "resolved") {
                        const std::string connId(textMember(body, "connection"));
                        pendingResolved.push_back({itemIndex, item.recordingId,
                            item.boundSourceId, connId, !connId.empty()});
                    }
                    items.push_back(std::move(item));
                }, cancelled));

                if (cancelled()) return;
                if (pendingResolved.empty()) continue;

                struct ResolvedSlot {
                    std::ptrdiff_t itemIndex = 0;
                    std::string canonical;
                    std::string connectionId;
                    Track track;
                };
                std::vector<ResolvedSlot> resolvedSlots;
                resolvedSlots.reserve(pendingResolved.size());
                std::vector<std::size_t> coreQueryIndexes;
                std::vector<CoreStore::PlaylistRecordingQuery> coreQueries;
                coreQueryIndexes.reserve(pendingResolved.size());
                coreQueries.reserve(pendingResolved.size());
                std::vector<std::size_t> originalSlots;
                std::vector<std::string> originalRecordings;
                CoreStore::ResolvedSubjects subjects;

                for (std::size_t idx = 0; idx < pendingResolved.size(); ++idx) {
                    if (cancelled()) return;
                    const auto &entry = pendingResolved[idx];
                    auto &item = items[entry.itemIndex];
                    Track track;
                    bool matchedOriginal = false;
                    if (hasLegacyWitnesses && !entry.hasConnection) {
                        const auto project = [&](const LocalDirectoryFile &file) {
                            const auto displayPath = representablePath(file.path);
                            if (displayPath.empty()) return;
                            budget.accept(sizeof(Track) + 6 * static_cast<std::ptrdiff_t>(displayPath.size()) + std::max<std::int64_t>(0, file.archiveSize));
                            track = projectLocalFile(file, displayPath).first;
                            auto &identity = track.localCatalogue.emplace();
                            identity.recording = item.recordingId;
                            identity.observedRecording = std::string(file.recording);
                        };
                        matchedOriginal = bridge->visitOriginal(core, entry.recording, entry.boundSource, roots, project,
                                FileCheck::Recorded)
                            && track.localFile.has_value();
                    }
                    const std::size_t slotPos = resolvedSlots.size();
                    if (matchedOriginal) {
                        originalSlots.push_back(slotPos);
                        originalRecordings.push_back(entry.recording);
                        resolvedSlots.push_back({entry.itemIndex, {}, entry.connectionId, std::move(track)});
                    } else {
                        resolvedSlots.push_back({entry.itemIndex, {}, entry.connectionId, {}});
                        coreQueryIndexes.push_back(slotPos);
                        coreQueries.push_back({entry.recording, entry.boundSource});
                    }
                }

                if (!originalRecordings.empty()) {
                    auto canonicals = requireRead(core.canonicalRecordings(originalRecordings, cancelled, &subjects),
                        "core_playlists");
                    for (std::size_t i = 0; i < originalSlots.size(); ++i)
                        resolvedSlots[originalSlots[i]].canonical = std::move(canonicals[i]);
                }
                if (!coreQueries.empty()) {
                    requireRead(core.resolvePlaylistRecordings(coreQueries, roots,
                        [&](std::size_t qIdx, std::string_view canonical,
                            const CoreStore::LocalFileSummaryRow *summary, const LocalDirectoryFile *adHoc) {
                            auto &slot = resolvedSlots[coreQueryIndexes[qIdx]];
                            slot.canonical.assign(canonical);
                            const auto &item = items[slot.itemIndex];
                            if (summary) {
                                const auto displayPath = representablePath(summary->path);
                                if (displayPath.empty()) return;
                                const std::int64_t payloadBytes = summary->hasSummary
                                    ? static_cast<std::int64_t>((summary->title.size() + summary->artistName.size()
                                        + summary->albumTitle.size()) * sizeof(char16_t))
                                    : std::max<std::int64_t>(0, summary->archiveSize);
                                budget.accept(sizeof(Track) + 6 * static_cast<std::ptrdiff_t>(displayPath.size()) + payloadBytes);
                                slot.track = projectLocalSummary(*summary, displayPath);
                                auto &identity = slot.track.localCatalogue.emplace();
                                identity.recording = item.recordingId;
                                identity.observedRecording = std::string(summary->recording);
                            } else if (adHoc) {
                                const auto displayPath = representablePath(adHoc->path);
                                if (displayPath.empty()) return;
                                budget.accept(sizeof(Track) + 6 * static_cast<std::ptrdiff_t>(displayPath.size()) + std::max<std::int64_t>(0, adHoc->archiveSize));
                                slot.track = projectLocalFile(*adHoc, displayPath).first;
                                auto &identity = slot.track.localCatalogue.emplace();
                                identity.recording = item.recordingId;
                                identity.observedRecording = std::string(adHoc->recording);
                            }
                        }, cancelled, &subjects, FileCheck::Recorded), "core_playlists");
                }

                if (cancelled()) return;
                std::vector<std::string> ratingSubjects;
                std::unordered_map<std::string_view, std::size_t> ratingSubjectIndex;
                ratingSubjects.reserve(resolvedSlots.size());
                ratingSubjectIndex.reserve(resolvedSlots.size());
                for (const auto &slot : resolvedSlots) {
                    if (slot.canonical.empty()) continue;
                    if (ratingSubjectIndex.try_emplace(slot.canonical, ratingSubjects.size()).second) {
                        ratingSubjects.push_back(slot.canonical);
                    }
                }
                const auto activeRatings = ratingSubjects.empty()
                    ? std::vector<ActiveRating>{}
                    : requireRead(core.activeRatings(installation->listener, ratingSubjects, {}, {{}, cancelled}, &subjects),
                        "core_playlists");
                const auto activePreferences = ratingSubjects.empty()
                    ? std::vector<ActivePreference>{}
                    : requireRead(core.activePreferences(installation->listener, ratingSubjects, {{}, cancelled}, &subjects),
                        "core_playlists");
                if (cancelled()) return;

                const auto failureFromRoute = [](const ServiceRouteResult &route) {
                    ListingRouteFailure failure;
                    switch (route.status) {
                    case ServiceRouteResult::Status::Ambiguous:
                        failure.kind = ListingRouteFailure::Kind::Ambiguous;
                        break;
                    case ServiceRouteResult::Status::AccountNotSignedIn:
                        failure.kind = ListingRouteFailure::Kind::AccountNotSignedIn;
                        break;
                    case ServiceRouteResult::Status::ChooseAccount:
                        failure.kind = ListingRouteFailure::Kind::ChooseAccount;
                        break;
                    case ServiceRouteResult::Status::ExtensionDisabled:
                        failure.kind = ListingRouteFailure::Kind::ExtensionDisabled;
                        break;
                    case ServiceRouteResult::Status::ConnectionsLoading:
                    case ServiceRouteResult::Status::NoProvider:
                        failure.kind = ListingRouteFailure::Kind::NoProvider;
                        break;
                    case ServiceRouteResult::Status::Routed:
                        failure.kind = ListingRouteFailure::Kind::None;
                        break;
                    }
                    failure.service = route.service;
                    failure.extensionId = route.extensionId;
                    failure.connectionId = route.connectionId;
                    failure.candidates = route.candidates;
                    failure.message = route.message;
                    return failure;
                };
                const auto failurePriority = [](ServiceRouteResult::Status status) {
                    switch (status) {
                    case ServiceRouteResult::Status::Ambiguous: return 4;
                    case ServiceRouteResult::Status::AccountNotSignedIn:
                    case ServiceRouteResult::Status::ChooseAccount: return 3;
                    case ServiceRouteResult::Status::ExtensionDisabled: return 2;
                    case ServiceRouteResult::Status::ConnectionsLoading:
                    case ServiceRouteResult::Status::NoProvider: return 1;
                    case ServiceRouteResult::Status::Routed: return 0;
                    }
                    return 0;
                };
                struct HeldListing {
                    TrackListingIdentity identity;
                    ServiceRouteResult route;
                };
                const auto routeHeldListing = [&](const std::string &listingId, bool allowAccount = true,
                    const std::string &savedConnectionPin = {}) -> std::optional<HeldListing> {
                    const auto held = core.find(listingId);
                    if (!held || !*held || (*held)->body.empty()) return std::nullopt;
                    try {
                        const auto body = decodeRecord((*held)->body);
                        Track candidate;
                        candidate.extensionConnectionId = savedConnectionPin;
                        auto &identity = candidate.extensionListing.emplace(TrackListingIdentity{
                            .service = text(body, "service"),
                            .key = text(body, "key"),
                            .ownerExtension = {},
                            .ownerAccount = {},
                            .instance = text(body, "instance"),
                        });
                        const std::string scope = text(body, "scope");
                        if (scope == "account") {
                            if (!allowAccount) return std::nullopt;
                            identity.accountScoped = true;
                            const auto owner = core.listingObservationOwner(listingId);
                            if (!owner) {
                                candidate.extensionListingError = "Could not verify account listing ownership.";
                            } else if (*owner) {
                                identity.ownerExtension = (*owner)->extension;
                                identity.ownerAccount = (*owner)->account;
                            }
                        } else if (scope != "public") {
                            if (!allowAccount) return std::nullopt;
                            candidate.extensionListingError = "Listing has an unsupported scope.";
                        }
                        auto route = serviceRouting->routeTrack(candidate);
                        return HeldListing{std::move(identity), std::move(route)};
                    } catch (const CodecError &) {
                        return std::nullopt;
                    }
                };
                const auto applyRoutedListing = [&](ResolvedSlot &slot, PlaylistItem &item,
                    const std::string &canonicalId, const std::string &listingId, const HeldListing &listing,
                    const std::string &savedConnectionPin = {}) {
                    const auto &route = listing.route;
                    slot.track.path = route.uri;
                    slot.track.title = item.titleSnapshot;
                    slot.track.artistName = item.artistSnapshot;
                    slot.track.albumTitle = item.albumSnapshot;
                    slot.track.durationMs = item.durationMs;
                    slot.track.extensionListingId = listingId;
                    slot.track.extensionListing = listing.identity;
                    if (listing.identity.accountScoped) {
                        slot.track.extensionConnectionId = route.connectionId;
                    } else if (!savedConnectionPin.empty()) {
                        slot.track.extensionConnectionId = savedConnectionPin;
                    }
                    LocalCatalogueIdentity identity;
                    identity.recording = item.recordingId;
                    identity.observedRecording = item.recordingId;
                    identity.canonicalRecording = canonicalId.empty() ? item.recordingId : canonicalId;
                    slot.track.localCatalogue = identity;
                    if (item.status != PlaylistItemStatus::Approximate)
                        item.status = PlaylistItemStatus::Matched;
                    item.localCatalogue = std::move(identity);
                    item.trackPath = route.uri;
                    item.routeIssue = {};
                    const auto wait = serviceRouting->playbackWaitReason(slot.track, route);
                    if (!wait.empty()) {
                        item.routeIssue.kind = ListingRouteFailure::Kind::NoProvider;
                        item.routeIssue.message = wait;
                    }
                    snapshot->tracks[item.occurrenceId] = std::move(slot.track);
                };

                for (auto &slot : resolvedSlots) {
                    auto &item = items[slot.itemIndex];
                    const std::string &canonicalId = slot.canonical;
                    slot.track.queueOccurrenceBody = item.coreBody;
                    slot.track.extensionSuppliedDisplay = item.extensionSuppliedDisplay;
                    if (!slot.canonical.empty()) {
                        const auto ratingIt = ratingSubjectIndex.find(slot.canonical);
                        if (ratingIt != ratingSubjectIndex.end()) {
                            applyActiveRating(slot.track, activeRatings[ratingIt->second]);
                            if (ratingIt->second < activePreferences.size()) {
                                applyActivePreference(slot.track, activePreferences[ratingIt->second]);
                            }
                        }
                    }
                    item.fileRating0To100 = slot.track.rating0To100;
                    item.effectiveRating0To100 = slot.track.effectiveRating0To100;
                    if (slot.track.localFile) {
                        if (item.status != PlaylistItemStatus::Approximate)
                            item.status = PlaylistItemStatus::Matched;
                        slot.track.localCatalogue->canonicalRecording = canonicalId;
                        item.localFile = slot.track.localFile;
                        item.localCatalogue = slot.track.localCatalogue;
                        item.trackPath = slot.track.path;
                        item.routeIssue = {};
                        snapshot->tracks[item.occurrenceId] = std::move(slot.track);
                    } else if (item.boundSourceId.starts_with("listing_")) {
                        const std::string &savedConnectionPin = slot.connectionId;
                        if (const auto routed = routeHeldListing(item.boundSourceId, /*allowAccount=*/true, savedConnectionPin)) {
                            if (routed->route.status == ServiceRouteResult::Status::Routed && !routed->route.uri.empty()) {
                                applyRoutedListing(slot, item, canonicalId, item.boundSourceId, *routed, savedConnectionPin);
                            } else if (!routed->identity.accountScoped && savedConnectionPin.empty()) {
                                // Preserve the original bound listing ID while routing an eligible
                                // public same-as alias member; never widen to account listings.
                                struct AliasCandidate {
                                    std::string listingId;
                                    HeldListing listing;
                                    bool isPrimary = false;
                                };
                                std::vector<AliasCandidate> aliasCandidates;
                                ServiceRouteResult bestFailure = routed->route;
                                if (const auto aliasGroup = core.canonical(
                                        AliasRelation::SameAs, item.boundSourceId);
                                    aliasGroup && aliasGroup->members.size() > 1) {
                                    for (const auto &memberId : aliasGroup->members) {
                                        if (cancelled()) return;
                                        if (memberId == item.boundSourceId) continue;
                                        const auto memberRouted = routeHeldListing(memberId, /*allowAccount=*/false);
                                        if (!memberRouted) continue;
                                        if (memberRouted->route.status == ServiceRouteResult::Status::Routed
                                            && !memberRouted->route.uri.empty()) {
                                            const bool isPrimary = serviceRouting->primaryService(memberRouted->route.extensionId)
                                                == memberRouted->route.service;
                                            aliasCandidates.push_back({memberId, *memberRouted, isPrimary});
                                        } else if (failurePriority(memberRouted->route.status) > failurePriority(bestFailure.status)) {
                                            bestFailure = memberRouted->route;
                                        }
                                    }
                                }
                                if (!aliasCandidates.empty()) {
                                    std::ranges::sort(aliasCandidates, [](const auto &a, const auto &b) {
                                        if (a.isPrimary != b.isPrimary) return a.isPrimary > b.isPrimary;
                                        if (a.listing.route.service != b.listing.route.service)
                                            return a.listing.route.service < b.listing.route.service;
                                        return a.listingId < b.listingId;
                                    });
                                    applyRoutedListing(slot, item, canonicalId, item.boundSourceId,
                                        aliasCandidates.front().listing);
                                } else {
                                    item.routeIssue = failureFromRoute(bestFailure);
                                }
                            } else {
                                item.routeIssue = failureFromRoute(routed->route);
                            }
                        }
                        if (item.trackPath.empty()) {
                            item.trackPath.clear();
                            LocalCatalogueIdentity identity;
                            identity.recording = item.recordingId;
                            identity.canonicalRecording = canonicalId;
                            item.localCatalogue = std::move(identity);
                        }
                    } else if (item.boundSourceId.empty()) {
                        const std::string targetRec = !slot.canonical.empty()
                            ? slot.canonical
                            : item.recordingId;
                        if (!targetRec.empty()) {
                            if (const auto sources = core.recordingSources(targetRec, {{}, cancelled})) {
                                struct ListingCandidate {
                                    std::string listingId;
                                    HeldListing listing;
                                    bool isPrimary = false;
                                };
                                std::vector<ListingCandidate> routedCandidates;
                                std::optional<ServiceRouteResult> bestFailure;
                                const auto considerPublicListing = [&](const std::string &candidateId) {
                                    const auto routed = routeHeldListing(candidateId, /*allowAccount=*/false,
                                        slot.connectionId);
                                    if (!routed) return false;
                                    if (routed->route.status == ServiceRouteResult::Status::Routed
                                        && !routed->route.uri.empty()) {
                                        const bool isPrimary = serviceRouting->primaryService(routed->route.extensionId)
                                            == routed->route.service;
                                        routedCandidates.push_back({candidateId, *routed, isPrimary});
                                        return true;
                                    }
                                    if (!bestFailure
                                        || failurePriority(routed->route.status) > failurePriority(bestFailure->status)) {
                                        bestFailure = routed->route;
                                    }
                                    return false;
                                };
                                for (const auto &source : *sources) {
                                    if (cancelled()) return;
                                    if (source.kind != RecordingSourceKind::Listing || source.privateSource) continue;
                                    if (considerPublicListing(source.id)) continue;
                                    if (const auto aliasGroup = core.canonical(
                                            AliasRelation::SameAs, source.id);
                                        aliasGroup && aliasGroup->members.size() > 1) {
                                        for (const auto &memberId : aliasGroup->members) {
                                            if (cancelled()) return;
                                            if (memberId == source.id) continue;
                                            (void)considerPublicListing(memberId);
                                        }
                                    }
                                }
                                if (!routedCandidates.empty()) {
                                    std::ranges::sort(routedCandidates, [](const auto &a, const auto &b) {
                                        if (a.isPrimary != b.isPrimary) return a.isPrimary > b.isPrimary;
                                        if (a.listing.route.service != b.listing.route.service) return a.listing.route.service < b.listing.route.service;
                                        return a.listingId < b.listingId;
                                    });
                                    const auto &chosen = routedCandidates.front();
                                    applyRoutedListing(slot, item, canonicalId, chosen.listingId, chosen.listing, slot.connectionId);
                                } else if (bestFailure) {
                                    item.routeIssue = failureFromRoute(*bestFailure);
                                }
                            }
                        }
                        if (item.trackPath.empty()) {
                            item.trackPath.clear();
                            LocalCatalogueIdentity identity;
                            identity.recording = item.recordingId;
                            identity.canonicalRecording = canonicalId;
                            item.localCatalogue = std::move(identity);
                        }
                    } else {
                        LocalCatalogueIdentity identity;
                        identity.recording = item.recordingId;
                        identity.canonicalRecording = canonicalId;
                        item.localCatalogue = std::move(identity);
                    }
                    if (item.status == PlaylistItemStatus::Approximate && item.trackPath.empty()
                        && item.routeIssue.kind == ListingRouteFailure::Kind::None)
                        item.status = PlaylistItemStatus::Missing;
                }
            }
        }, [snapshot, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*snapshot)));
        });
}

Async::RequestId LibraryReader::tracksForPaths(muzaiten::native::AliveToken context, Async::Revision revision,
    std::vector<std::string> paths, std::function<void(Async::Result<std::vector<Track>>)> done)
{
    return read(context, revision, [paths = std::move(paths)](Stores &stores) {
        std::vector<std::string> stdPaths;
        stdPaths.reserve(static_cast<std::size_t>(paths.size()));
        for (const auto &p : paths) stdPaths.push_back(p);
        const auto v = stores.library.tracksForPaths(stdPaths);
        return std::vector<Track>(v.begin(), v.end());
    }, std::move(done));
}

void LibraryReader::localPlaylistCandidates(muzaiten::native::AliveToken context, Async::Revision revision, std::vector<std::string> paths,
    std::function<void(Async::Result<std::vector<Track>>)> done)
{
    localPlaylistFiles(context, revision, std::move(paths), PlaylistLookup::Candidates,
        [done = std::move(done)](auto result, auto) { done(std::move(result)); });
}

void LibraryReader::localPlaylistFiles(muzaiten::native::AliveToken context, Async::Revision revision, std::vector<std::string> paths,
    PlaylistLookup lookup, std::function<void(Async::Result<std::vector<Track>>, std::uint64_t)> done)
{
    assert(m_catalogue);
    auto frontier = std::make_shared<std::uint64_t>();
    auto result = std::make_shared<std::vector<Track>>();
    m_impl->workers.submitCancellable(context, revision,
        [selected = m_catalogue, budgets = m_impl->budgets, result, frontier, lookup, paths = std::move(paths)](ReadStores &owned, const auto &cancelled) {
            const auto limits = budgets->snapshot();
            const auto roots = configuredLocalRoots(owned.library, {});
            auto [core, snapshot] = owned.core.acquire(*selected, "playlist_candidates");
            DirectoryBudget budget{limits.playlistMemoryBytes, "playlist_candidates",
                "The playlist candidates exceed the memory limit"};
            const bool complete = lookup == PlaylistLookup::Occurrences;
            if (complete) *frontier = requireRead(core.installation()).frontier;
            std::unordered_map<std::string, std::ptrdiff_t> seen;
            for (const auto &path : paths) {
                if (cancelled()) return;
                if (const auto it = seen.find(path); it != seen.cend()) {
                    if (complete) {
                        budget.accept(sizeof(Track));
                        const auto copy = result->at(static_cast<std::size_t>(it->second));
                        result->push_back(copy);
                    }
                    continue;
                }
                seen[path] = static_cast<std::ptrdiff_t>(result->size());
                const auto native = path;
                std::string cleanedNative = std::filesystem::path(native).lexically_normal().string();
                while (cleanedNative.size() > 1 && cleanedNative.back() == '/') cleanedNative.pop_back();
                if (!path.starts_with('/') || path.contains('\0') || cleanedNative != native
                    || native.size() > muzaiten::domain::detail::maxScanPathBytes || representablePath(native) != native) {
                    if (complete) throw AsyncStoreRejection("Invalid playlist path");
                    continue;
                }
                if (roots && std::ranges::none_of(*roots, [&](const auto &root) {
                    return native.starts_with(root == "/" ? root : root + '/');
                })) {
                    if (complete) throw AsyncStoreRejection("Playlist path outside library roots");
                    continue;
                }
                const auto start = result->size();
                requireRead(core.visitCapturedLocalFile(native, {}, [&](const LocalDirectoryFile &file) {
                    budget.accept(sizeof(Track) + path.size() * sizeof(char16_t) + file.archiveSize);
                    auto track = projectLocalFile(file, native).first;
                    auto &identity = track.localCatalogue.emplace();
                    identity.observedRecording = std::string(file.recording);
                    identity.recording = identity.observedRecording;
                    if (const auto held = core.ratingSelection(native); held && *held
                        && (*held)->file == file.id && (*held)->version == file.placementVersion
                        && (!(*held)->selectedSource || scanWitnessMatchesPersisted(*(*held)->selectedSource, file.observed))
                        && !(*held)->recording.empty()) {
                        identity.recording = (*held)->recording;
                    }
                    result->push_back(std::move(track));
                }));
                if (complete && (result->size() != start + 1 || !result->back().localFile
                    || result->back().localFile->id.empty() || result->back().localCatalogue->recording.empty()))
                    throw AsyncStoreRejection("Playlist file is missing or ambiguous");
            }
        }, [result, frontier, done = std::move(done)](auto id, auto finished, auto status, auto error) {
            done(localResult(id, finished, status, std::move(error), std::move(*result)), *frontier);
        });
}

void LibraryReader::trackFlags(muzaiten::native::AliveToken context, Async::Revision revision, std::vector<Track> tracks,
    std::function<void(Async::Result<TrackFlagBatch>)> done)
{
    auto value = std::make_shared<TrackFlagBatch>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, budgets = m_impl->budgets, routing = m_impl->routing, value, tracks = std::move(tracks)]
        (ReadStores &owned, const auto &cancelled) {
            const auto limits = budgets->snapshot();
            const auto checkFlagBudget = [&](std::ptrdiff_t observed) {
                if (observed > static_cast<std::ptrdiff_t>(limits.trackFlagEntries)) {
                    Async::Error err;
                    err.kind = Async::ErrorKind::BudgetRefused;
                    err.code = Async::errorKindCode(err.kind);
                    err.operation = "track_flags";
                    err.resourceKind = "entries";
                    err.unit = "tracks";
                    err.budget = static_cast<std::int64_t>(limits.trackFlagEntries);
                    err.observed = static_cast<std::int64_t>(observed);
                    err.message = "Track flag lookup exceeded the entry limit";
                    throw AsyncStoreRejection(std::move(err));
                }
            };
            if (!path) {
                if (!owned.library.beginTransaction())
                    throw AsyncStoreRejection(Async::classifyStorageMessage(owned.library.lastError(), "track_flags"));
                const auto rollback = muzaiten::native::makeScopeGuard([&] { owned.library.rollbackTransaction(); });
                muzaiten::native::SqliteErrorCapture errors;
                for (const auto &track : tracks) {
                    if (cancelled()) return;
                    if (track.path.empty()) continue;
                    const std::string qPath = track.path;
                    if (value->contains(qPath)) continue;
                    checkFlagBudget(value->size() + 1);
                    value->insert_or_assign(qPath, TrackFlags{owned.library.trackFlag(track.path, Database::TrackFlag::NeverRadio),
                        owned.library.trackFlag(track.path, Database::TrackFlag::NoLearn)});
                }
                if (!errors.error().empty())
                    throw AsyncStoreRejection(Async::classifyStorageMessage(errors.error(), "track_flags"));
                return;
            }

            auto [core, snapshot] = owned.core.acquire(*path, "track_flags");
            const auto installation = requireRead(core.installation(), "track_flags");
            const auto roots = configuredLocalRoots(owned.library, {});
            const auto serviceRouting = routing->snapshot();
            std::unordered_set<std::string> resolved;
            for (const auto &track : tracks) {
                if (cancelled()) return;
                if (track.path.empty()) continue;
                const std::string key = trackFlagCacheKey(track, serviceRouting.get());
                if (key.empty() || resolved.contains(key)) continue;
                checkFlagBudget(value->size() + 1);
                auto subject = requireRead(SelectedRadioLibrary::observedRecording(core, track, roots),
                    "track_flags");
                if (subject.empty() && track.hasServiceSource()) {
                    if (track.localCatalogue && !track.localCatalogue->recording.empty()) {
                        const std::string &held = track.localCatalogue->recording;
                        if (const auto found = core.find(held); found && *found)
                            subject = held;
                    }
                    if (subject.empty()) {
                        const auto match = resolveExtensionObservation(core, *serviceRouting, track);
                        if (match.found()) subject = match.recordingId;
                    }
                }
                auto &flags = (*value)[key];
                if (subject.empty()) continue;
                flags.neverRadio = requireRead(
                    SelectedRadioLibrary::readFlag(core, installation, subject, RadioAnnotation::NeverRadio),
                    "track_flags");
                flags.noLearn = requireRead(
                    SelectedRadioLibrary::readFlag(core, installation, subject, RadioAnnotation::NoLearn),
                    "track_flags");
                resolved.insert(key);
            }
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

Async::RequestId LibraryReader::playlistItems(muzaiten::native::AliveToken context, Async::Revision revision,
    std::int64_t playlistId, std::function<void(Async::Result<std::vector<PlaylistItem>>)> done)
{
    return read(context, revision, [playlistId](Stores &stores) {
        auto items = stores.playlists.items(playlistId);
        std::vector<std::string> paths;
        paths.reserve(items.size());
        for (const auto &item : items) paths.push_back(item.trackPath);
        const auto tracks = stores.library.tracksForPaths(paths);
        if (tracks.size() != items.size())
            throw std::runtime_error("Playlist track lookup returned an incomplete result");
        for (std::size_t i = 0; i < items.size(); ++i) {
            items[i].fileRating0To100 = tracks.at(i).rating0To100;
            items[i].effectiveRating0To100 = tracks.at(i).effectiveRating0To100;
        }
        return std::vector<PlaylistItem>(items.begin(), items.end());
    }, std::move(done));
}

void LibraryReader::personalAnnotations(muzaiten::native::AliveToken context, Async::Revision revision, std::string subject, Track file,
    std::function<void(Async::Result<PersonalAnnotations>)> done)
{
    assert(m_catalogue);
    auto result = std::make_shared<PersonalAnnotations>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, routing = m_impl->routing, result, subject = std::move(subject), file = std::move(file)]
        (ReadStores &owned, const auto &cancelled) {
            auto [core, snapshot] = owned.core.acquire(*path);
            const auto install = requireRead(core.installation());
            const auto serviceRouting = routing->snapshot();
            auto original = subject;
            if (original.empty() && file.hasServiceSource()) {
                const auto match = resolveExtensionObservation(core, *serviceRouting, file);
                if (match.found()) original = match.recordingId;
            }
            if (original.empty() && !file.localFile) {
                throw AsyncStoreRejection("Extension track has no Core annotations yet");
            }
            if (original.empty() && file.localFile) {
                if (file.localFile->adHoc) {
                    const auto capture = requireRead(core.currentFileCapture(file.localFile->id));
                    if (!capture || capture->recording.empty())
                        throw AsyncStoreRejection("The selected Core file or binding has changed");
                    original = capture->recording;
                } else {
                    const auto &native = file.path;
                    if (representablePath(native) != file.path) throw AsyncStoreRejection("The file has no Core recording");
                    const auto held = requireRead(core.ratingSelection(native));
                    const auto liveWitness = scanPathWitness(native);
                    const bool witnessMatch = [&] {
                        if (!held || held->file != file.localFile->id
                            || held->version < file.localFile->placementVersion
                            || !liveWitness)
                            return false;
                        if (held->version == file.localFile->placementVersion)
                            return scanWitnessMatchesPersisted(file.localFile->observed, *liveWitness)
                                && (!held->selectedSource || scanWitnessMatchesPersisted(*held->selectedSource, *liveWitness));
                        if (!held->selectedSource || !scanWitnessMatchesPersisted(*held->selectedSource, *liveWitness))
                            return false;
                        return requireRead(core.isRatingPublicationSuccessor(
                            held->file, file.localFile->observed, *liveWitness));
                    }();
                    if (!witnessMatch)
                        throw AsyncStoreRejection("The selected Core file or binding has changed");
                    original = held->recording;
                }
            }
            const std::array subjects{std::move(original)};
            auto views = requireRead(core.personalViews(install.listener, subjects, {}, {{}, cancelled}));
            *result = {std::make_shared<const PersonalView>(std::move(views.front()))};
        }, [result, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*result)));
        });
}

void LibraryReader::supersede(muzaiten::native::AliveToken context, Async::Revision revision)
{
    m_impl->workers.supersede(context, revision);
    if (m_impl->catalogue) m_impl->catalogue->supersede(context, revision);
}
void LibraryReader::cancel(Async::RequestId request) { m_impl->workers.cancel(request); }
void LibraryReader::releaseIdleMemory(bool dropBrowseIndex)
{
    m_impl->historyFilter->set(nullptr);
    const auto trim = [dropBrowseIndex](ReadStores &owned) {
        owned.releaseIdleMemory(dropBrowseIndex);
    };
    m_impl->workers.forEachLane(trim);
    if (m_impl->catalogue) m_impl->catalogue->forEachLane(trim);
}
void LibraryReader::stop()
{
    auto remaining = std::make_shared<int>(m_impl->catalogue ? 2 : 1);
    const auto drained = [this, remaining] { if (--*remaining == 0) stopped(); };
    m_impl->workers.stop(drained);
    if (m_impl->catalogue) m_impl->catalogue->stop(drained);
}
