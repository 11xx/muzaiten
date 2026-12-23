#include "runtime/LibraryReader.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LocalCatalogue.h"

#include "app/LegacyConversion.h"
#include "core/AllocatorTuning.h"
#include "core/JsonQt.h"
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
#include "reco/SelectedRadioLibrary.h"
#include "scanner/DirectoryExclusion.h"
#include "scrobble/ListenHistoryStore.h"

#include <QHash>
#include <QMap>
#include <QSet>
#include <QVarLengthArray>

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
T requireCoreRead(muzaiten::domain::CoreResult<T> result, const QString &operation = QStringLiteral("library_read"))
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

    Handle acquire(const muzaiten::domain::CorePath &path, const QString &operation = QStringLiteral("library_read"))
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

class ReadStores final {
public:
    ReadStores(LibraryReader::Paths storePaths, const QString &coreFile)
        : importLane(coreFile.isEmpty() && storePaths.selectedHistory
                         ? storePaths.selectedHistory->corePath().filePath()
                         : coreFile.toStdString(),
                     [this] { core.store.reset(); }), paths(std::move(storePaths)),
          library(QString::fromStdString(muzaiten::native::randomUuidV4())),
          playlists(QString::fromStdString(muzaiten::native::randomUuidV4())), m_featuresStamp(featureStamp(this->paths.features))
    {
    }
    bool open(QString &error)
    {
        if (libraryReady) return true;
        if (!library.openReadOnly(QString::fromStdString(paths.library.path()))) {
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
        if (!paths.playlists.isEmpty() && !playlists.openReadOnly(QString::fromStdString(paths.playlists.path()))) {
            throw std::runtime_error(playlists.lastError().toStdString());
        }
        history = std::make_unique<ListenHistoryStore>(QString::fromStdString(paths.history.path()), ListenHistoryStore::Access::ReadOnly);
        if (!paths.history.isEmpty() && !history->isOpen()) {
            throw std::runtime_error(history->lastError().toStdString());
        }
        if (!paths.selectedHistory && paths.delivery.legacyBridge && !paths.history.isEmpty() &&
            !history->bindBridgedDeliveries(QString::fromStdString(paths.delivery.file.path())))
            throw std::runtime_error("Could not read the legacy delivery ledger");
        ready = true;
    }
    ScrobbleDeliveryStore *ensureDelivery()
    {
        if (delivery) return delivery.get();
        if (paths.delivery.generation.isEmpty() || paths.delivery.isEmpty()) return nullptr;
        auto opened = std::make_unique<ScrobbleDeliveryStore>(paths.delivery);
        if (!opened->isOpen()) throw std::runtime_error(opened->lastError().toStdString());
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
    LibraryReader::CoreCache core;
private:
    static qint64 featureStamp(const QString &path)
    {
        if (path.isEmpty()) return 0;
        struct stat st{};
        const std::string native = path.toStdString();
        if (::stat(native.c_str(), &st) != 0) return 0;
        const qint64 mtimeMs = static_cast<qint64>(st.st_mtim.tv_sec) * 1000
            + static_cast<qint64>(st.st_mtim.tv_nsec) / 1'000'000;
        return mtimeMs ^ static_cast<qint64>(st.st_size);
    }
    void refreshFeatures()
    {
        const qint64 stamp = featureStamp(paths.features);
        if (!m_features || (!m_features->isOpen() && stamp != m_featuresStamp)) {
            m_features = std::make_unique<FeatureStore>(paths.features);
            m_featuresStamp = stamp;
        }
    }
    std::unique_ptr<FeatureStore> m_features;
    qint64 m_featuresStamp = 0;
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
};
}

class LibraryReader::Impl final {
public:
    Impl(muzaiten::native::EventLoop &loop, muzaiten::native::AliveToken ownerAlive, Paths paths, const QString &coreFile)
        : workers(loop, ownerAlive, 2, [paths, coreFile] { return std::make_unique<ReadStores>(paths, coreFile); })
        , budgets(std::make_shared<BudgetState>())
        , routing(std::make_shared<RoutingState>())
        , scanActivity(std::make_shared<ScanActivityState>())
    {
        if (!coreFile.isEmpty()) catalogue = std::make_unique<AsyncStoreWorker<ReadStores>>(loop, std::move(ownerAlive), 1,
            [paths = std::move(paths), coreFile] { return std::make_unique<ReadStores>(paths, coreFile); });
    }
    AsyncStoreWorker<ReadStores> workers;
    std::unique_ptr<AsyncStoreWorker<ReadStores>> catalogue;
    std::shared_ptr<BudgetState> budgets;
    std::shared_ptr<RoutingState> routing;
    std::shared_ptr<ScanActivityState> scanActivity;
    muzaiten::native::AliveGuard projectionContext;
    Async::Revision buildRevision = 0;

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
                const auto cleanupWorker = muzaiten::native::makeScopeGuard([&] {
                    payload = {};
                    owned.core.shrinkMemory();
                    owned.library.shrinkCacheMemory();
                    muzaiten::AllocatorTuning::reclaimUnusedMemory();
                });
                if (cancelled() || activity->running.load(std::memory_order_acquire)) return;
                auto [core, snapshot] = owned.core.acquire(*path);
                if (cancelled() || activity->running.load(std::memory_order_acquire)) return;
                const auto dest = muzaiten::projections::catalogueProjectionPath(*path);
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
                    || failure == OpenFailure::NotRegularFile || !muzaiten::projections::isPathMmapSafe(dest.toStdString()))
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
                                    m_catalogue ? QString::fromStdString(m_catalogue->filePath()) : QString()))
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

void LibraryReader::setScanRunning(bool running)
{
    m_impl->scanActivity->setRunning(running);
}

static std::optional<qint64> listenSeconds(const muzaiten::musicdata::Value &body)
{
    using namespace muzaiten::musicdata;
    const auto *utc = member(member(body, "at"), "utc");
    if (const auto *positive = get<std::uint64_t>(utc))
        return static_cast<qint64>(*positive / 1000);
    if (const auto *negative = get<Negative>(utc))
        return -1 - static_cast<qint64>(negative->argument / 1000);
    return std::nullopt;
}

std::expected<QList<ScrobbleDeliveryStore::Listen>, QString> LibraryReader::selectedListens(
    const muzaiten::domain::HistoryPath &path, const QStringList &ids)
{
    const auto history = muzaiten::domain::HistoryStore::open(path);
    if (!history) return std::unexpected(Async::errorFromCore(history.error()).message);
    std::vector<std::string> keys;
    for (const auto &id : ids) keys.push_back(id.toStdString());
    const auto rows = history->nativeListens(keys);
    if (!rows) return std::unexpected(Async::errorFromCore(rows.error()).message);
    QList<ScrobbleDeliveryStore::Listen> result;
    try {
        for (const auto &row : *rows) {
            const auto seconds = listenSeconds(muzaiten::musicdata::decodeRecord(row.listen.body));
            const auto snapshot = muzaiten::jsonqt::parseJsonObject(row.snapshot);
            if (!seconds || !snapshot || snapshot->empty())
                return std::unexpected(QStringLiteral("Selected listen is missing its time or track"));
            result.append({QString::fromStdString(*row.listen.id), *seconds,
                           ListenHistoryStore::trackFromSnapshot(*snapshot)});
        }
    } catch (const muzaiten::musicdata::CodecError &) {
        return std::unexpected(QStringLiteral("Could not decode the selected listen"));
    }
    return result;
}

QList<ListenHistoryStore::HistoryRow> LibraryReader::Stores::historyRows(int limit, int offset) const
{
    const int safeOffset = std::max(0, offset);
    if (!selectedHistory) {
        const int effectiveLimit = limit > 0 ? limit : history.totalCount();
        if (effectiveLimit <= 0) return {};
        return history.historyRows(effectiveLimit, safeOffset);
    }
    using namespace muzaiten;
    const auto snapshot = domain::HistoryStore::open(*selectedHistory);
    if (!snapshot) throw AsyncStoreRejection(Async::errorFromCore(snapshot.error(), QStringLiteral("listen_history")));
    QList<ListenHistoryStore::HistoryRow> rows;
    std::optional<LibraryReader::CoreCache::Handle> cachedCore;
    std::optional<domain::CoreStore> fallbackCore;
    bool coreAttempted = false;
    const auto resolveCore = [&]() -> domain::CoreStore * {
        if (cachedCore) return &cachedCore->core;
        if (fallbackCore) return &*fallbackCore;
        if (coreAttempted) return nullptr;
        coreAttempted = true;
        if (coreCache) {
            if (auto acquired = coreCache->tryAcquire(selectedHistory->corePath())) {
                cachedCore.emplace(std::move(*acquired));
                return &cachedCore->core;
            }
            return nullptr;
        }
        if (auto opened = domain::CoreStore::open(selectedHistory->corePath())) {
            fallbackCore.emplace(std::move(*opened));
            return &*fallbackCore;
        }
        return nullptr;
    };
    ScrobbleDeliveryStore *activeDelivery = delivery ? delivery : (ensureDelivery ? ensureDelivery() : nullptr);
    const auto visited = snapshot->visitRecentListens(
        static_cast<std::uint64_t>(safeOffset),
        limit > 0 ? static_cast<std::uint64_t>(limit) : std::uint64_t{0},
        [&](domain::HistoryDisplayRow &&displayed) -> bool {
            const auto &entry = displayed.entry;
            const auto body = musicdata::decodeRecord(entry.listen.body);
            const auto seconds = listenSeconds(body);
            ListenHistoryStore::HistoryRow row;
            row.locallyRecorded = displayed.locallyRecorded;
            row.timeKnown = seconds.has_value();
            row.listenId = QString::fromStdString(*entry.listen.id);
            row.listenedAtSecs = seconds.value_or(0);
            const auto parsedSnap = muzaiten::jsonqt::parseJsonObject(
                QByteArray::fromRawData(entry.snapshot.data(), static_cast<qsizetype>(entry.snapshot.size())));
            row.track = ListenHistoryStore::trackFromSnapshot(
                parsedSnap ? *parsedSnap : muzaiten::native::Json::object());
            if (entry.snapshot.empty()) {
                const auto *display = musicdata::member(body, "display");
                const auto text = [display](const char *name) {
                    const auto *value = musicdata::get<std::string>(musicdata::member(display, name));
                    return value ? QString::fromStdString(*value) : QString();
                };
                row.track.title = text("title");
                row.track.artistName = text("artist");
                row.track.albumTitle = text("album");
                if (const auto *duration = musicdata::get<std::uint64_t>(musicdata::member(display, "duration_ms"));
                        duration && *duration <= INT64_MAX)
                    row.track.durationMs = static_cast<qint64>(*duration);
            }
            if (row.track.title.isEmpty()) {
                const auto id = musicdata::textMember(body, "recording");
                if (!id.empty()) {
                    if (auto *core = resolveCore()) {
                        const auto recording = core->find(id);
                        if (recording && *recording)
                            row.track.title = QString::fromStdString(std::string(musicdata::textMember(
                                musicdata::decodeRecord((*recording)->body), "title")));
                    }
                }
            }
            if (activeDelivery) row.deliveries = activeDelivery->deliveries(row.listenId);
            rows.push_back(std::move(row));
            return true;
        });
    if (!visited) throw AsyncStoreRejection(Async::errorFromCore(visited.error(), QStringLiteral("listen_history")));
    return rows;
}

int LibraryReader::Stores::totalListens() const
{
    if (!selectedHistory) return history.totalCount();
    const auto snapshot = muzaiten::domain::HistoryStore::open(*selectedHistory);
    if (!snapshot) throw AsyncStoreRejection(Async::errorFromCore(snapshot.error(), QStringLiteral("listen_history")));
    const auto count = snapshot->listenCount();
    if (!count) throw AsyncStoreRejection(Async::errorFromCore(count.error(), QStringLiteral("listen_history")));
    return static_cast<int>(*count);
}

int LibraryReader::Stores::deliveryCount(const QString &destination, bool sent) const
{
    ScrobbleDeliveryStore *activeDelivery = delivery ? delivery : (ensureDelivery ? ensureDelivery() : nullptr);
    if (activeDelivery) return activeDelivery->countWithLegacy(destination, sent);
    return sent ? history.sentCount(destination) : history.pendingCount(destination);
}

LibraryReader::~LibraryReader()
{
    m_alive.invalidate();
    m_impl.reset();
}

Async::RequestId LibraryReader::enqueue(muzaiten::native::AliveToken context, Async::Revision revision,
                                        std::function<void(Stores &)> work, Completion done)
{
    return m_impl->workers.submit(std::move(context), revision,
        [work = std::move(work), catalogue = m_catalogue](ReadStores &owned) {
            owned.openLegacy();
            muzaiten::native::SqliteErrorCapture nativeFailures;
            Stores stores{owned.library, owned.playlists, *owned.history, owned.featureStore(),
                owned.paths.selectedHistory.get(), owned.delivery.get(), catalogue.get(), &owned.core,
                [&owned] { return owned.ensureDelivery(); }};
            work(stores);
            if (!nativeFailures.error().empty())
                throw AsyncStoreFault(Async::classifyStorageMessage(QString::fromStdString(nativeFailures.error()), QStringLiteral("library_read")));
        }, [this, done = std::move(done)](Async::RequestId id, Async::Revision rev,
                                          Async::Status status, Async::Error error) mutable {
            if (status == Async::Status::Failed) readFailed(id, error.message);
            done(id, rev, status, std::move(error));
        });
}

namespace {

using namespace muzaiten::domain;

template<class T>
T requireRead(CoreResult<T> result, const QString &operation = QStringLiteral("library_read"))
{
    if (!result) throw AsyncStoreRejection(Async::errorFromCore(result.error(), operation));
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

struct DirectoryBudget {
    qsizetype limit = 64 * 1024 * 1024;
    QString operation = QStringLiteral("local_directory");
    QString message = QStringLiteral("The local directory exceeds the explorer's memory limit");
    qsizetype observed = 0;

    void accept(qsizetype bytes)
    {
        observed += bytes;
        if (observed > limit) {
            Async::Error err;
            err.kind = Async::ErrorKind::BudgetRefused;
            err.code = Async::errorKindCode(err.kind);
            err.operation = operation;
            err.resourceKind = QStringLiteral("memory");
            err.unit = QStringLiteral("bytes");
            err.budget = static_cast<qint64>(limit);
            err.observed = static_cast<qint64>(observed);
            err.message = message;
            throw AsyncStoreRejection(std::move(err));
        }
    }
};

LibraryReader::DirectoryRows selectedDirectory(const CorePath &path, ReadStores &owned,
    const QString &directory, const LibraryReader::ReadBudgets &budgets, const std::function<bool()> &cancelled)
{
    const auto scope = configuredLocalRoots(owned.library, directory);
    const auto excluded = owned.library.effectiveExcludedDirectories();
    if (cancelled()) return {};
    auto [core, snapshot] = owned.core.acquire(path, QStringLiteral("local_directory"));
    LibraryReader::DirectoryRows rows;
    QSet<QString> directories, files;
    DirectoryBudget budget{budgets.directoryMemoryBytes, QStringLiteral("local_directory"),
        QStringLiteral("The local directory exceeds the explorer's memory limit")};
    const auto addDirectory = [&](std::string_view native) {
        const auto display = representablePath(native);
        if (display.isEmpty()) {
            budget.accept(sizeof(QString) + static_cast<qsizetype>(native.size()));
            rows.hasUnrepresentableNames = true;
            return;
        }
        if (directories.contains(display)) return;
        struct stat st{};
        const std::string displayNative = display.toStdString();
        if (::lstat(displayNative.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return;
        budget.accept(sizeof(QString) + display.size() * sizeof(QChar));
        directories.insert(display);
    };
    const std::string name = directory.toStdString();
    struct stat parentSt{};
    const bool canOpen = directory.isEmpty()
        || (::lstat(name.c_str(), &parentSt) == 0 && !S_ISLNK(parentSt.st_mode) && S_ISDIR(parentSt.st_mode));
    if (canOpen) requireRead(core.visitLocalDirectory(name, scope, {addDirectory, [&](const LocalDirectoryFile &file) {
        const auto display = representablePath(file.path);
        if (display.isEmpty()) {
            rows.hasUnrepresentableNames = true;
            return;
        }
        if (files.contains(display)) return;
        auto projected = projectLocalFile(file, display);
        auto &track = projected.first;
        applyLocalRating(core, track, QString::fromUtf8(file.recording.data(), file.recording.size()), cancelled);
        budget.accept(sizeof(Track) + display.size() * sizeof(QChar) * 3
            + std::max<qint64>(file.archiveSize, 0));
        files.insert(display);
        rows.hasPendingFiles = rows.hasPendingFiles || file.pending;
        rows.tracks.push_back(std::move(track));
    }}, cancelled, &excluded));
    const auto directoryLess = [](const QString &a, const QString &b) {
        const auto order = QString::localeAwareCompare(a, b);
        return order == 0 ? a < b : order < 0;
    };
    const auto sortDirectories = [&] {
        auto result = directories.values();
        std::sort(result.begin(), result.end(), directoryLess);
        return result;
    };
    rows.directories = sortDirectories();
    if (!directory.isEmpty() && rows.directories.isEmpty() && rows.tracks.isEmpty()) {
        requireRead(core.visitLocalDirectory({}, configuredLocalRoots(owned.library, {}), {addDirectory, {}}, cancelled, &excluded));
        rows.rootDirectories = sortDirectories();
    }
    std::sort(rows.tracks.begin(), rows.tracks.end(), [](const Track &a, const Track &b) {
        return std::tuple(a.discNumber, a.trackNumber, a.filename.toLower(), a.path)
            < std::tuple(b.discNumber, b.trackNumber, b.filename.toLower(), b.path);
    });
    return rows;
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

int yearOfQString(const QString &originalDate, const QString &date)
{
    for (const QString &candidate : {originalDate, date}) {
        const QString y = candidate.trimmed().left(4);
        if (!y.isEmpty()) {
            bool ok = false;
            const int year = y.toInt(&ok);
            if (ok && year > 0) return year;
        }
    }
    return 0;
}

int cmpInt64(qint64 a, qint64 b) noexcept
{
    return a < b ? -1 : (a > b ? 1 : 0);
}

int cmpQStringNatural(const QString &a, const QString &b)
{
    if (a == b) return 0;
    const QByteArray utf8A = a.toUtf8();
    const QByteArray utf8B = b.toUtf8();
    return muzaiten::native::compareNaturalCaseInsensitive(
        std::string_view(utf8A.constData(), static_cast<std::size_t>(utf8A.size())),
        std::string_view(utf8B.constData(), static_cast<std::size_t>(utf8B.size())));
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
    QString wide;

    explicit TrackFilterMatcher(const QString &filter)
        : isEmpty(filter.isEmpty())
        , wide(filter)
    {
        if (isEmpty) return;
        asciiLower.reserve(static_cast<std::size_t>(filter.size()));
        for (const QChar ch : filter) {
            const ushort u = ch.unicode();
            if (u >= 0x80) {
                isAscii = false;
                asciiLower.clear();
                break;
            }
            char c = static_cast<char>(u);
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            asciiLower.push_back(c);
        }
    }

    bool matches(std::string_view fieldUtf8) const
    {
        if (isEmpty) return true;
        if (fieldUtf8.empty()) return false;
        if (isAscii) return containsAsciiCi(fieldUtf8, asciiLower);
        return QString::fromUtf8(fieldUtf8.data(), static_cast<qsizetype>(fieldUtf8.size()))
            .contains(wide, Qt::CaseInsensitive);
    }
};

bool albumMatchesFilter(const Album &album, const QString &filter)
{
    if (filter.isEmpty()) return true;
    return album.title.contains(filter, Qt::CaseInsensitive)
        || album.albumArtistName.contains(filter, Qt::CaseInsensitive)
        || album.date.contains(filter, Qt::CaseInsensitive);
}

bool trackMatchesFilter(const Track &track, const QString &filter)
{
    if (filter.isEmpty()) return true;
    return track.title.contains(filter, Qt::CaseInsensitive)
        || track.artistName.contains(filter, Qt::CaseInsensitive)
        || track.albumTitle.contains(filter, Qt::CaseInsensitive)
        || track.albumArtistName.contains(filter, Qt::CaseInsensitive)
        || track.filename.contains(filter, Qt::CaseInsensitive);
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
    qsizetype sourceIdx = 0;
    QString filename;
    QString title;
    std::size_t origOrder = 0;
};

int compareCompactSourceField(MusicSort::SortField field,
                              const CompactBrowseSourceRef &a,
                              const CompactBrowseSourceRef &b)
{
    using S = MusicSort::SortField;
    const auto &sa = a.album->sources[a.sourceIdx];
    const auto &sb = b.album->sources[b.sourceIdx];
    const auto &da = a.album->display;
    const auto &db = b.album->display;
    const auto effectiveTitle = [](const CompactBrowseSourceRef &ref) -> const QString & {
        return ref.title.isEmpty() ? ref.filename : ref.title;
    };
    switch (field) {
    case S::Year:        return cmpInt64(yearOfQString(da.originalDate, da.date),
                                         yearOfQString(db.originalDate, db.date));
    case S::Title:       return cmpQStringNatural(effectiveTitle(a), effectiveTitle(b));
    case S::AlbumTitle:  return cmpQStringNatural(da.title, db.title);
    case S::AlbumArtist:
    case S::Artist:      return cmpQStringNatural(da.albumArtistName, db.albumArtistName);
    case S::DiscNumber:  return cmpInt64(sa.medium, sb.medium);
    case S::TrackNumber: return cmpInt64(sa.position, sb.position);
    case S::DateAdded:   return cmpInt64(da.addedMtime, db.addedMtime);
    case S::FileName:    return cmpQStringNatural(a.filename, b.filename);
    case S::Rating:
    case S::Duration:
    case S::FileSize:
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
    auto [core, snapshot] = owned.core.acquire(path, QStringLiteral("local_catalogue"));
    auto revision = requireRead(core.localCatalogueRevision(), QStringLiteral("local_catalogue"));
    const bool reindexRequested = budgetState.consumeReindex();
    const bool needsBrowse = query.selectedFiles.isEmpty();

    // Shared zero-copy mmap path: when a fresh catalogue.idx covers the default
    // AlbumArtist browse view without placeholders, serve Artists / Albums / Tracks
    // straight from the process-wide CatalogueSnapshot without allocating a per-lane
    // heap BrowseIndex.
    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> mappedBrowse;
    QString mappedProjectionPath;
    if (needsBrowse && !reindexRequested && !query.showPlaceholders
        && query.groupMode == BrowseGroupMode::AlbumArtist) {
        const std::string expectedStamp = muzaiten::projections::buildCatalogueStamp(owned.library, path, core);
        if (!expectedStamp.empty()) {
            const QString candidatePath = muzaiten::projections::catalogueProjectionPath(path);
            auto candidate = muzaiten::projections::CatalogueRegistry::openCached(candidatePath, expectedStamp);
            if (candidate && candidate->hasBrowseSection()) {
                mappedBrowse = std::move(candidate);
                mappedProjectionPath = candidatePath;
                const bool hadHeapBrowse = !owned.browse.albums.isEmpty() || !owned.browse.artists.isEmpty();
                owned.browse = {};
                owned.browseExcludedKey.clear();
                owned.browseBuiltAt = {};
                owned.browseBuildDuration = std::chrono::milliseconds{0};
                owned.browseScanEpoch = 0;
                if (hadHeapBrowse) {
                    owned.core.shrinkMemory();
                    muzaiten::AllocatorTuning::reclaimUnusedMemory();
                }
            }
        }
    }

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
        // A request for artists can populate the lane before the first sliced page.
        // Skip background projection compilation while a scan is active to avoid
        // write/read contention with the scanner.
        if (!isScanActive && !reindexRequested && !query.showPlaceholders && query.groupMode == BrowseGroupMode::AlbumArtist
            && budgets.browseMemoryBytes == LibraryReader::ReadBudgets{}.browseMemoryBytes
            && !owned.browse.albums.isEmpty())
            toPublish.emplace(PublishBrowsePayload{owned.browse, excludedKey});
        muzaiten::AllocatorTuning::reclaimUnusedMemory();
    }

    LibraryReader::CatalogueRows result;
    if (query.page == Page::Artists) {
        if (mappedBrowse) {
            const auto artists = mappedBrowse->browseArtists();
            result.artists.reserve(static_cast<qsizetype>(artists.size()));
            for (std::size_t i = 0; i < artists.size(); ++i) {
                result.artists.push_back(mappedBrowse->materializeBrowseArtist(static_cast<std::uint32_t>(i)));
            }
        } else {
            for (const auto &artist : owned.browse.artists) result.artists.push_back(artist.display);
        }
        if (query.groupMode == BrowseGroupMode::Year) {
            std::stable_sort(result.artists.begin(), result.artists.end(), [](const Artist &a, const Artist &b) {
                const bool unknownA = a.browseId == QLatin1String("core-unknown-year");
                const bool unknownB = b.browseId == QLatin1String("core-unknown-year");
                if (unknownA != unknownB) return !unknownA;
                if (a.name != b.name) return a.name > b.name;
                return a.browseId < b.browseId;
            });
        } else {
            std::stable_sort(result.artists.begin(), result.artists.end(), [](const Artist &a, const Artist &b) {
                const int order = QString::localeAwareCompare(a.name, b.name);
                return order != 0 ? order < 0 : a.browseId < b.browseId;
            });
        }
        return result;
    }
    const bool editions = query.page == Page::PlaylistEditions;
    DirectoryBudget budget{editions ? budgets.playlistMemoryBytes : budgets.directoryMemoryBytes, QStringLiteral("local_catalogue_tracks"),
        QStringLiteral("The selected track list exceeds the memory limit")};
    QSet<QString> acceptedKeys;
    const auto matchesSelectedFile = [&](const LocalDirectoryFile &file, const Track &expected) {
        if (file.placementVersion == expected.localFile->placementVersion)
            return scanWitnessMatchesPersisted(expected.localFile->observed, file.observed);
        if (file.placementVersion < expected.localFile->placementVersion || file.pending || file.archive.empty())
            return false;
        if (expected.localCatalogue && !expected.localCatalogue->observedRecording.isEmpty()
            && QString::fromUtf8(file.recording.data(), file.recording.size()) != expected.localCatalogue->observedRecording)
            return false;
        return requireRead(core.isRatingPublicationSuccessor(file.id, expected.localFile->observed, file.observed));
    };
    const auto append = [&](const BrowseAlbum &album, const Track *expected,
                            const QVector<qsizetype> *matchingIndices = nullptr) {
        const auto start = result.tracks.size();
        QSet<QByteArray> acceptedSlots;
        const auto processSource = [&](const BrowseFile &source) {
            if (cancelled()) return;
            if (!query.sourceFile.isEmpty() && query.sourceFile != source.file) return;
            if (query.oneFilePerSlot && !source.slot.isEmpty() && acceptedSlots.contains(source.slot)) return;
            if (expected && (!expected->localFile || expected->localFile->id.toUtf8() != source.file
                || expected->path != source.path || expected->localCatalogue != album.identity(source))) return;
            const auto minVersion = expected ? expected->localFile->placementVersion : source.version;
            requireRead(core.visitLocalFile(source.path.toStdString(),
                {source.file.toStdString(), minVersion}, [&](const LocalDirectoryFile &file) {
                    if (file.pending && query.oneFilePerSlot) return;
                    if (expected && !matchesSelectedFile(file, *expected)) return;
                    auto track = projectBrowseFile(file, source, album);
                    if (!editions && acceptedKeys.contains(track.selectionKey())) return;
                    budget.accept(sizeof(Track) + 6 * source.path.size() + std::max<qint64>(file.archiveSize, 0));
                    if (!editions) acceptedKeys.insert(track.selectionKey());
                    if (!source.slot.isEmpty()) acceptedSlots.insert(source.slot);
                    result.tracks.push_back(std::move(track));
                }, /*allowNewerVersion=*/!editions));
        };
        if (matchingIndices && !matchingIndices->isEmpty()) {
            for (const qsizetype idx : *matchingIndices) {
                if (idx >= 0 && idx < album.sources.size()) processSource(album.sources[idx]);
                if (cancelled()) return;
            }
        } else {
            for (const auto &source : album.sources) {
                processSource(source);
                if (cancelled()) return;
            }
        }
        if (!expected && album.display.browseId.startsWith(QStringLiteral("core-obs-album/"))) {
            std::sort(result.tracks.begin() + start, result.tracks.end(), [](const Track &a, const Track &b) {
                return std::tie(a.discNumber, a.trackNumber, a.path, a.localFile->id, a.localCatalogue->slot, a.localCatalogue->recording)
                    < std::tie(b.discNumber, b.trackNumber, b.path, b.localFile->id, b.localCatalogue->slot, b.localCatalogue->recording);
            });
        }
    };
    if (editions) {
        result.frontier = requireRead(core.installation()).frontier;
        // One source per slot, in release order. A recording can occupy several slots.
        const auto include = [&](const BrowseAlbum &album, const QString &key) {
            if (album.display.selectionKey() != key || album.display.trackCount <= 0)
                throw AsyncStoreRejection("Album edition is unavailable");
            const auto start = result.tracks.size();
            append(album, nullptr);
            if (result.tracks.size() - start != album.display.trackCount)
                throw AsyncStoreRejection("Album edition is incomplete");
        };
        for (const auto &key : query.albums) {
            if (cancelled()) return {};
            if (mappedBrowse) {
                const auto index = mappedBrowse->findBrowseAlbum(key.toStdString());
                if (!index) throw AsyncStoreRejection("Album edition is unavailable");
                include(muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, *index), key);
            } else {
                const auto it = owned.browse.albums.constFind(key);
                if (it == owned.browse.albums.cend()) throw AsyncStoreRejection("Album edition is unavailable");
                include(*it, key);
            }
        }
        for (const auto &track : std::as_const(result.tracks)) {
            if (track.path.isEmpty() || !track.localFile || track.localFile->id.isEmpty() ||
                !track.localCatalogue || track.localCatalogue->recording.isEmpty())
                throw AsyncStoreRejection("Album track has no local recording");
        }
        return result;
    }
    const auto applyPendingRatings = [&](const QVector<std::pair<qsizetype, QString>> &pendingRatings) {
        if (cancelled() || pendingRatings.isEmpty()) return;
        std::vector<std::string> subjects;
        QHash<QString, QVector<qsizetype>> tracksBySubject;
        for (const auto &[trackIdx, rec] : pendingRatings) {
            if (rec.isEmpty() || trackIdx < 0 || trackIdx >= result.tracks.size()) continue;
            auto &indices = tracksBySubject[rec];
            if (indices.isEmpty()) subjects.push_back(rec.toStdString());
            indices.push_back(trackIdx);
        }
        if (subjects.empty()) return;
        const auto install = requireRead(core.installation());
        const auto active = requireRead(core.activeRatings(install.listener, subjects, {}, {{}, cancelled}));
        for (std::size_t i = 0; i < subjects.size(); ++i) {
            const auto indices = tracksBySubject.value(QString::fromStdString(subjects[i]));
            for (const qsizetype idx : indices) applyActiveRating(result.tracks[idx], active[i]);
        }
    };
    if (!query.selectedFiles.isEmpty()) {
        QVector<std::pair<qsizetype, QString>> pendingRatings;
        for (const auto &track : query.selectedFiles) {
            if (cancelled()) return {};
            if (!track.localFile) {
                if (!track.localCatalogue) result.tracks.push_back(track);
                continue;
            }
            if (track.localCatalogue && !track.localCatalogue->albumKey.isEmpty() && !reindexRequested
                && owned.browse.revision == revision && owned.browse.roots == roots
                && owned.browseExcludedKey == excludedKey
                && owned.browse.showPlaceholders == query.showPlaceholders) {
                acceptedKeys.clear();
                const auto before = result.tracks.size();
                const auto album = owned.browse.albums.constFind(track.localCatalogue->albumKey);
                if (album != owned.browse.albums.cend()) append(*album, &track);
                for (qsizetype i = before; i < result.tracks.size(); ++i) {
                    if (result.tracks[i].localCatalogue)
                        pendingRatings.push_back({i, result.tracks[i].localCatalogue->recording});
                }
                continue;
            }
            const auto native = track.path.toStdString();
            if (representablePath(native) != track.path
                || (!track.localFile->adHoc && roots && std::ranges::none_of(*roots, [&](const auto &root) {
                    return native.starts_with(root == "/" ? root : root + '/');
                }))) continue;
            requireRead(core.visitLocalFile(native, {track.localFile->id.toStdString(), track.localFile->placementVersion},
                [&](const LocalDirectoryFile &file) {
                    if (!matchesSelectedFile(file, track)) return;
                    auto current = projectLocalFile(file, track.path).first;
                    const auto observed = QString::fromUtf8(file.recording.data(), file.recording.size());
                    auto recording = observed;
                    if (track.localCatalogue) {
                        const auto &held = track.localCatalogue->recording;
                        if (!track.localCatalogue->albumKey.isEmpty()) {
                            if (track.localCatalogue->observedRecording.isEmpty() != observed.isEmpty()) return;
                            if (!held.isEmpty() && held != observed) {
                                bool sameSource = false;
                                const auto canonical = requireRead(core.resolvePlaylistRecording(held.toStdString(),
                                    track.localFile->id.toStdString(), roots, [&](const LocalDirectoryFile &candidate) {
                                        sameSource = candidate.id == file.id && candidate.observed == file.observed;
                                    }, cancelled));
                                if (!sameSource) return;
                                current.localCatalogue = *track.localCatalogue;
                                current.localCatalogue->canonicalRecording = QString::fromStdString(canonical);
                            } else {
                                current.localCatalogue = *track.localCatalogue;
                            }
                            recording = held;
                            if (!track.albumArtistName.isEmpty()) current.albumArtistName = track.albumArtistName;
                            if (!track.albumTitle.isEmpty()) current.albumTitle = track.albumTitle;
                            if (!track.date.isEmpty()) current.date = track.date;
                            if (!track.originalDate.isEmpty()) current.originalDate = track.originalDate;
                            if (track.trackNumber > 0) current.trackNumber = track.trackNumber;
                            if (track.discNumber > 0) current.discNumber = track.discNumber;
                            if (!track.title.isEmpty()) current.title = track.title;
                        } else {
                            bool sameSource = false;
                            const auto canonical = requireRead(core.resolvePlaylistRecording(held.toStdString(),
                                track.localFile->id.toStdString(), roots, [&](const LocalDirectoryFile &candidate) {
                                    sameSource = candidate.id == file.id && candidate.observed == file.observed;
                                }, cancelled));
                            if (!sameSource) return;
                            recording = held;
                            current.localCatalogue = *track.localCatalogue;
                            current.localCatalogue->canonicalRecording = QString::fromStdString(canonical);
                        }
                    } else if (query.resolveSelectedRecordings && !observed.isEmpty()) {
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
    const bool allArtistsMode = query.allArtists && query.artist.isEmpty();

    if (mappedBrowse) {
        const auto allBrowseAlbums = mappedBrowse->browseAlbums();
        const auto allArtistAlbums = mappedBrowse->browseArtistAlbums();
        std::span<const std::uint32_t> artistAlbums;
        if (!allArtistsMode) {
            const QByteArray artistKeyUtf8 = query.artist.toUtf8();
            auto artIdxOpt = mappedBrowse->findBrowseArtist(
                std::string_view(artistKeyUtf8.constData(), static_cast<std::size_t>(artistKeyUtf8.size())));
            if (!artIdxOpt && !query.artist.isEmpty()) {
                const auto allArtists = mappedBrowse->browseArtists();
                for (std::size_t i = 0; i < allArtists.size(); ++i) {
                    if (mappedBrowse->qstring(allArtists[i].name) == query.artist) {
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

        const auto deltaHandle = mappedProjectionPath.isEmpty()
            ? std::shared_ptr<muzaiten::projections::CatalogueDelta>{}
            : muzaiten::projections::CatalogueRegistry::deltaFor(mappedProjectionPath);
        const auto deltaSnap = deltaHandle
            ? deltaHandle->snapshot()
            : muzaiten::projections::CatalogueDelta::Snapshot{};

        if (query.page == Page::Albums) {
            const auto attachMappedAlbumRatings = [&](const QVector<BrowseAlbum> &ownedAlbums) -> bool {
                if (ownedAlbums.isEmpty()) return true;
                const auto install = requireRead(core.installation());

                struct PersonalRatingSummary {
                    PersonalState state = PersonalState::Unobserved;
                    std::optional<unsigned> score;
                };
                QHash<qsizetype, PersonalRatingSummary> releaseRatings;
                std::vector<std::string> releaseSubjects;
                QVector<qsizetype> releaseRows;
                for (qsizetype row = 0; row < result.albums.size(); ++row) {
                    if (cancelled()) return false;
                    const auto &key = result.albums[row].browseId;
                    if (!key.startsWith(QLatin1String("release_"))) continue;
                    releaseSubjects.push_back(key.toStdString());
                    releaseRows.push_back(row);
                }
                if (!releaseSubjects.empty()) {
                    const auto active = requireRead(core.activeRatings(install.listener, releaseSubjects, {}, {{}, cancelled}));
                    for (qsizetype i = 0; i < releaseRows.size(); ++i) {
                        const auto &rating = active[static_cast<std::size_t>(i)];
                        releaseRatings.insert(releaseRows[i], {rating.state, rating.score});
                    }
                }
                if (cancelled()) return false;

                struct TrackEntry {
                    qsizetype albumRow = 0;
                    const BrowseFile *source = nullptr;
                    qsizetype recordingIndex = -1;
                };
                std::vector<TrackEntry> entries;
                std::vector<std::string> recordingSubjects;
                QHash<QByteArray, qsizetype> recordingIndexById;
                for (qsizetype row = 0; row < ownedAlbums.size(); ++row) {
                    if (cancelled()) return false;
                    const auto &album = ownedAlbums[row];
                    const qsizetype count = album.sources.size();
                    QSet<QByteArray> seenSlots;
                    if (count > 1) seenSlots.reserve(count);
                    for (const auto &source : album.sources) {
                        if (cancelled()) return false;
                        if (count > 1) {
                            const QByteArray &slotKey = source.slot.isEmpty() ? source.file : source.slot;
                            if (seenSlots.contains(slotKey)) continue;
                            seenSlots.insert(slotKey);
                        }
                        qsizetype recIdx = -1;
                        auto recording = album.recordingId(source);
                        if (!recording.empty()) {
                            const QByteArray key(recording.data(), static_cast<qsizetype>(recording.size()));
                            const auto it = recordingIndexById.constFind(key);
                            if (it != recordingIndexById.cend()) {
                                recIdx = it.value();
                            } else {
                                recIdx = static_cast<qsizetype>(recordingSubjects.size());
                                recordingIndexById.insert(key, recIdx);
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

                QVector<qint64> ratingSums(result.albums.size(), 0);
                QVector<int> ratingCounts(result.albums.size(), 0);
                std::vector<FilePlacementHandle> unobservedFiles;
                std::vector<qsizetype> unobservedAlbumRows;
                for (const auto &entry : entries) {
                    if (cancelled()) return false;
                    if (entry.recordingIndex >= 0) {
                        const auto &rating = recordingRatings[static_cast<std::size_t>(entry.recordingIndex)];
                        if (rating.state == PersonalState::Set && rating.score) {
                            ratingSums[entry.albumRow] += static_cast<qint64>(*rating.score);
                            ++ratingCounts[entry.albumRow];
                            continue;
                        }
                        if (rating.state != PersonalState::Unobserved) continue;
                    }
                    unobservedFiles.push_back({entry.source->file.toStdString(), entry.source->version});
                    unobservedAlbumRows.push_back(entry.albumRow);
                }
                if (!unobservedFiles.empty()) {
                    requireRead(core.visitLocalFileRatings(unobservedFiles,
                        [&](std::size_t index, int rating) {
                            if (rating >= 0) {
                                const qsizetype albumRow = unobservedAlbumRows[index];
                                ratingSums[albumRow] += rating;
                                ++ratingCounts[albumRow];
                            }
                        },
                        [&](std::size_t index, muzaiten::musicdata::ByteView archive, std::int64_t archiveSize) {
                            const int rating = capturedFileRating(archive, archiveSize);
                            if (rating >= 0) {
                                const qsizetype albumRow = unobservedAlbumRows[index];
                                ratingSums[albumRow] += rating;
                                ++ratingCounts[albumRow];
                            }
                        }, cancelled));
                    if (cancelled()) return false;
                }
                for (qsizetype row = 0; row < result.albums.size(); ++row) {
                    auto &album = result.albums[row];
                    album.knownRatingCount = ratingCounts[row];
                    album.averageRating0To100 = ratingCounts[row] > 0
                        ? static_cast<int>((ratingSums[row] * 2 + ratingCounts[row]) / (static_cast<qint64>(ratingCounts[row]) * 2))
                        : Rating::unset;
                    const auto explicitIt = releaseRatings.constFind(row);
                    if (explicitIt != releaseRatings.cend()) {
                        const auto &release = explicitIt.value();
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
                QVector<BrowseAlbum> ownedAlbums;
                ownedAlbums.reserve(static_cast<qsizetype>(albumCount));
                result.albums.reserve(static_cast<qsizetype>(albumCount));
                result.albumRepresentativePaths.reserve(static_cast<qsizetype>(albumCount));
                for (std::size_t i = 0; i < albumCount; ++i) {
                    if (cancelled()) return {};
                    const std::uint32_t albIdx = allArtistsMode ? static_cast<std::uint32_t>(i) : artistAlbums[i];
                    ownedAlbums.push_back(muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, albIdx));
                    result.albums.push_back(ownedAlbums.back().display);
                    result.albumRepresentativePaths.push_back(
                        ownedAlbums.back().sources.isEmpty() ? QString{} : ownedAlbums.back().sources.front().path);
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
                if (!albumMatchesFilter(display, query.filter)) continue;
                candidates.push_back({albIdx, std::move(display), candidates.size()});
            }

            const int total = static_cast<int>(candidates.size());
            result.totalCount = total;
            const auto [start, end] = computeSliceBounds(total, query);
            if (start >= end) return result;

            if (query.sortField == MusicSort::SortField::Rating) {
                std::unordered_map<std::string_view, std::size_t> candByBrowseId;
                candByBrowseId.reserve(candidates.size());
                std::vector<std::string> releaseSubjects;
                std::vector<std::size_t> releaseCandRows;
                for (std::size_t row = 0; row < candidates.size(); ++row) {
                    const auto &pba = allBrowseAlbums[candidates[row].albIdx];
                    const std::string_view bid = mappedBrowse->string(pba.browseId);
                    if (!bid.empty()) candByBrowseId.emplace(bid, row);
                    if (bid.starts_with("release_")) {
                        releaseSubjects.emplace_back(bid);
                        releaseCandRows.push_back(row);
                    }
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
                    const int eff = effectivePackedTrackRating(*mappedBrowse, deltaSnap, tr);
                    if (eff < 0) continue;
                    const auto it = candByBrowseId.find(mappedBrowse->string(tr.albumKey));
                    if (it == candByBrowseId.end()) continue;
                    const auto slotRef = tr.slot.empty() ? tr.fileId : tr.slot;
                    ratedSlots.push_back({it->second, slotRef.off, slotRef.len, eff});
                }
                std::sort(ratedSlots.begin(), ratedSlots.end(), [](const RatedSlot &a, const RatedSlot &b) {
                    return std::tie(a.candRow, a.slotOff, a.slotLen) < std::tie(b.candRow, b.slotOff, b.slotLen);
                });
                std::vector<qint64> sums(candidates.size(), 0);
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
                        ? static_cast<int>((sums[row] * 2 + counts[row]) / (static_cast<qint64>(counts[row]) * 2))
                        : Rating::unset;
                }
                if (!releaseSubjects.empty()) {
                    const auto install = requireRead(core.installation());
                    const auto active = requireRead(core.activeRatings(install.listener, releaseSubjects, {}, {{}, cancelled}));
                    if (cancelled()) return {};
                    for (std::size_t i = 0; i < releaseCandRows.size(); ++i) {
                        auto &alb = candidates[releaseCandRows[i]].display;
                        if (active[i].state == PersonalState::Set && active[i].score) {
                            alb.effectiveRating0To100 = static_cast<int>(*active[i].score);
                        } else if (active[i].state != PersonalState::Unobserved) {
                            alb.effectiveRating0To100 = Rating::unset;
                        }
                    }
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

            const qsizetype sliceLen = static_cast<qsizetype>(end - start);
            QVector<BrowseAlbum> ownedAlbums;
            ownedAlbums.reserve(sliceLen);
            result.albums.reserve(sliceLen);
            result.albumRepresentativePaths.reserve(sliceLen);
            for (int i = start; i < end; ++i) {
                if (cancelled()) return {};
                ownedAlbums.push_back(muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, candidates[static_cast<std::size_t>(i)].albIdx));
                result.albums.push_back(ownedAlbums.back().display);
                result.albumRepresentativePaths.push_back(
                    ownedAlbums.back().sources.isEmpty() ? QString{} : ownedAlbums.back().sources.front().path);
            }
            if (!attachMappedAlbumRatings(ownedAlbums)) return {};
            return result;
        }

        if (query.applySlice) {
            std::unordered_set<std::string_view> allowedAlbumBrowseIds;
            bool filterByAlbumIds = false;
            if (!allArtistsMode) {
                filterByAlbumIds = true;
                if (query.albums.isEmpty()) {
                    allowedAlbumBrowseIds.reserve(artistAlbums.size());
                    for (const std::uint32_t albIdx : artistAlbums) {
                        allowedAlbumBrowseIds.insert(mappedBrowse->string(allBrowseAlbums[albIdx].browseId));
                    }
                } else {
                    for (const auto &key : query.albums) {
                        const QByteArray keyUtf8 = key.toUtf8();
                        auto albIdxOpt = mappedBrowse->findBrowseAlbum(
                            std::string_view(keyUtf8.constData(), static_cast<std::size_t>(keyUtf8.size())));
                        if (albIdxOpt && std::ranges::find(artistAlbums, *albIdxOpt) != artistAlbums.end()) {
                            allowedAlbumBrowseIds.insert(mappedBrowse->string(allBrowseAlbums[*albIdxOpt].browseId));
                            continue;
                        }
                        for (const std::uint32_t albIdx : artistAlbums) {
                            const auto &pba = allBrowseAlbums[albIdx];
                            if (mappedBrowse->qstring(pba.title) == key || mappedBrowse->qstring(pba.browseId) == key) {
                                allowedAlbumBrowseIds.insert(mappedBrowse->string(pba.browseId));
                            }
                        }
                    }
                }
            } else if (!query.albums.isEmpty()) {
                filterByAlbumIds = true;
                const QSet<QString> wanted(query.albums.cbegin(), query.albums.cend());
                for (const auto &pba : allBrowseAlbums) {
                    if (wanted.contains(mappedBrowse->qstring(pba.key))
                        || wanted.contains(mappedBrowse->qstring(pba.browseId))
                        || wanted.contains(mappedBrowse->qstring(pba.title))) {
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
                if (!query.sourceFile.isEmpty() && mappedBrowse->string(tr.fileId) !=
                    std::string_view(query.sourceFile.constData(), query.sourceFile.size())) continue;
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

            const auto cmpIdx = [&](std::uint32_t idxA, std::uint32_t idxB) {
                return comparePackedTracksStrict(*mappedBrowse, deltaSnap,
                    query.sortField, query.sortDescending, query.reverseGroups, idxA, idxB);
            };
            if (start > 0 && start < total) {
                std::nth_element(indices.begin(), indices.begin() + start, indices.end(), cmpIdx);
            }
            std::partial_sort(indices.begin() + start, indices.begin() + end, indices.end(), cmpIdx);

            const qsizetype sliceLen = static_cast<qsizetype>(end - start);
            result.tracks.reserve(sliceLen);
            QVector<std::pair<qsizetype, QString>> pendingRatings;
            pendingRatings.reserve(sliceLen);
            for (int i = start; i < end; ++i) {
                if (cancelled()) return {};
                Track t = mappedBrowse->materializeTrack(indices[static_cast<std::size_t>(i)], deltaSnap);
                if (t.localCatalogue && !t.localCatalogue->recording.isEmpty()) {
                    t.hasUserRating = false;
                    t.effectiveRating0To100 = t.rating0To100;
                    pendingRatings.push_back({result.tracks.size(), t.localCatalogue->recording});
                }
                result.tracks.push_back(std::move(t));
            }
            applyPendingRatings(pendingRatings);
            return result;
        }

        if (allArtistsMode) {
            if (query.albums.isEmpty()) {
                for (std::size_t i = 0; i < allBrowseAlbums.size(); ++i) {
                    const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, static_cast<std::uint32_t>(i));
                    append(album, nullptr);
                }
            } else {
                const QSet<QString> wanted(query.albums.cbegin(), query.albums.cend());
                for (std::size_t i = 0; i < allBrowseAlbums.size(); ++i) {
                    const auto &pba = allBrowseAlbums[i];
                    if (wanted.contains(mappedBrowse->qstring(pba.key))
                        || wanted.contains(mappedBrowse->qstring(pba.title))) {
                        const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, static_cast<std::uint32_t>(i));
                        append(album, nullptr);
                    }
                }
            }
        } else if (query.albums.isEmpty()) {
            for (const std::uint32_t albIdx : artistAlbums) {
                const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, albIdx);
                append(album, nullptr);
            }
        } else {
            for (const auto &key : query.albums) {
                const QByteArray keyUtf8 = key.toUtf8();
                auto albIdxOpt = mappedBrowse->findBrowseAlbum(
                    std::string_view(keyUtf8.constData(), static_cast<std::size_t>(keyUtf8.size())));
                if (albIdxOpt && std::ranges::find(artistAlbums, *albIdxOpt) != artistAlbums.end()) {
                    const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, *albIdxOpt);
                    append(album, nullptr);
                    continue;
                }
                for (const std::uint32_t albIdx : artistAlbums) {
                    const auto album = muzaiten::projections::browseAlbumFromSnapshot(*mappedBrowse, albIdx);
                    if (album.display.title == key) {
                        append(album, nullptr);
                    }
                }
            }
        }
        if (!result.tracks.isEmpty()) {
            QVector<std::pair<qsizetype, QString>> pendingRatings;
            pendingRatings.reserve(result.tracks.size());
            for (qsizetype i = 0; i < result.tracks.size(); ++i) {
                if (result.tracks[i].localCatalogue)
                    pendingRatings.push_back({i, result.tracks[i].localCatalogue->recording});
            }
            applyPendingRatings(pendingRatings);
        }
        return result;
    }

    auto artist = allArtistsMode ? owned.browse.artists.cend() : owned.browse.artists.constFind(query.artist);
    if (!allArtistsMode && artist == owned.browse.artists.cend() && !query.artist.isEmpty()) {
        for (auto it = owned.browse.artists.cbegin(); it != owned.browse.artists.cend(); ++it) {
            if (it->display.name == query.artist) {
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
            const QVector<qsizetype> *matching = nullptr;
        };
        const auto attachHeapAlbumRatings = [&](const QVector<AlbumViewRef> &browseAlbums) -> bool {
            if (browseAlbums.isEmpty()) return true;
            const auto install = requireRead(core.installation());

            struct PersonalRatingSummary {
                PersonalState state = PersonalState::Unobserved;
                std::optional<unsigned> score;
            };
            QHash<qsizetype, PersonalRatingSummary> releaseRatings;
            std::vector<std::string> releaseSubjects;
            QVector<qsizetype> releaseRows;
            for (qsizetype row = 0; row < result.albums.size(); ++row) {
                if (cancelled()) return false;
                if (browseAlbums[row].matching) continue;
                const auto &key = result.albums[row].browseId;
                if (!key.startsWith(QLatin1String("release_"))) continue;
                releaseSubjects.push_back(key.toStdString());
                releaseRows.push_back(row);
            }
            if (!releaseSubjects.empty()) {
                const auto active = requireRead(core.activeRatings(install.listener, releaseSubjects, {}, {{}, cancelled}));
                for (qsizetype i = 0; i < releaseRows.size(); ++i) {
                    const auto &rating = active[static_cast<std::size_t>(i)];
                    releaseRatings.insert(releaseRows[i], {rating.state, rating.score});
                }
            }
            if (cancelled()) return false;

            struct TrackEntry {
                qsizetype albumRow = 0;
                const BrowseFile *source = nullptr;
                qsizetype recordingIndex = -1;
            };
            std::vector<TrackEntry> entries;
            std::vector<std::string> recordingSubjects;
            QHash<QByteArray, qsizetype> recordingIndexById;
            for (qsizetype row = 0; row < browseAlbums.size(); ++row) {
                if (cancelled()) return false;
                const auto &album = *browseAlbums[row].album;
                const auto *matching = browseAlbums[row].matching;
                const qsizetype count = matching ? matching->size() : album.sources.size();
                QSet<QByteArray> seenSlots;
                if (count > 1) seenSlots.reserve(count);
                const auto consider = [&](const BrowseFile &source) {
                    if (count > 1) {
                        const QByteArray &slotKey = source.slot.isEmpty() ? source.file : source.slot;
                        if (seenSlots.contains(slotKey)) return;
                        seenSlots.insert(slotKey);
                    }
                    qsizetype recIdx = -1;
                    auto recording = album.recordingId(source);
                    if (!recording.empty()) {
                        const QByteArray key(recording.data(), static_cast<qsizetype>(recording.size()));
                        const auto it = recordingIndexById.constFind(key);
                        if (it != recordingIndexById.cend()) {
                            recIdx = it.value();
                        } else {
                            recIdx = static_cast<qsizetype>(recordingSubjects.size());
                            recordingIndexById.insert(key, recIdx);
                            recordingSubjects.push_back(std::move(recording));
                        }
                    }
                    entries.push_back({row, &source, recIdx});
                };
                if (matching) {
                    for (const qsizetype idx : *matching) {
                        if (cancelled()) return false;
                        if (idx >= 0 && idx < album.sources.size()) consider(album.sources[idx]);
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

            QVector<qint64> ratingSums(result.albums.size(), 0);
            QVector<int> ratingCounts(result.albums.size(), 0);
            std::vector<FilePlacementHandle> unobservedFiles;
            std::vector<qsizetype> unobservedAlbumRows;
            for (const auto &entry : entries) {
                if (cancelled()) return false;
                if (entry.recordingIndex >= 0) {
                    const auto &rating = recordingRatings[static_cast<std::size_t>(entry.recordingIndex)];
                    if (rating.state == PersonalState::Set && rating.score) {
                        ratingSums[entry.albumRow] += static_cast<qint64>(*rating.score);
                        ++ratingCounts[entry.albumRow];
                        continue;
                    }
                    if (rating.state != PersonalState::Unobserved) {
                        continue;
                    }
                }
                unobservedFiles.push_back({entry.source->file.toStdString(), entry.source->version});
                unobservedAlbumRows.push_back(entry.albumRow);
            }

            if (!unobservedFiles.empty()) {
                requireRead(core.visitLocalFileRatings(unobservedFiles,
                    [&](std::size_t index, int rating) {
                        if (rating >= 0) {
                            const qsizetype albumRow = unobservedAlbumRows[index];
                            ratingSums[albumRow] += rating;
                            ++ratingCounts[albumRow];
                        }
                    },
                    [&](std::size_t index, muzaiten::musicdata::ByteView archive, std::int64_t archiveSize) {
                        const int rating = capturedFileRating(archive, archiveSize);
                        if (rating >= 0) {
                            const qsizetype albumRow = unobservedAlbumRows[index];
                            ratingSums[albumRow] += rating;
                            ++ratingCounts[albumRow];
                        }
                    }, cancelled));
                if (cancelled()) return false;
            }

            for (qsizetype row = 0; row < result.albums.size(); ++row) {
                auto &album = result.albums[row];
                album.knownRatingCount = ratingCounts[row];
                album.averageRating0To100 = ratingCounts[row] > 0
                    ? static_cast<int>((ratingSums[row] * 2 + ratingCounts[row]) / (static_cast<qint64>(ratingCounts[row]) * 2))
                    : Rating::unset;
                const auto explicitIt = releaseRatings.constFind(row);
                if (explicitIt != releaseRatings.cend()) {
                    const auto &release = explicitIt.value();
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
            QString repPath;
            std::size_t origOrder = 0;
        };
        std::vector<HeapAlbumRow> heapRows;
        if (allArtistsMode) {
            heapRows.reserve(static_cast<std::size_t>(owned.browse.albums.size()));
            for (auto albumIt = owned.browse.albums.cbegin(); albumIt != owned.browse.albums.cend(); ++albumIt) {
                if (cancelled()) return {};
                if (query.applySlice && !albumMatchesFilter(albumIt->display, query.filter)) continue;
                heapRows.push_back({{&albumIt.value(), nullptr}, albumIt->display,
                    albumIt->sources.isEmpty() ? QString{} : albumIt->sources.front().path, heapRows.size()});
            }
        } else {
            heapRows.reserve(static_cast<std::size_t>(artist->albums.size()));
            for (auto it = artist->albums.cbegin(); it != artist->albums.cend(); ++it) {
                if (cancelled()) return {};
                const auto albumIt = owned.browse.albums.constFind(it.key());
                if (albumIt == owned.browse.albums.cend()) continue;
                const auto *matching = it.value().isEmpty() ? nullptr : &it.value();
                Album display = albumIt->display;
                QString repPath;
                if (matching) {
                    QSet<QByteArray> slotsSeen;
                    slotsSeen.reserve(matching->size());
                    for (const qsizetype idx : *matching) {
                        if (idx < 0 || idx >= albumIt->sources.size()) continue;
                        const auto &source = albumIt->sources[idx];
                        if (repPath.isEmpty()) repPath = source.path;
                        slotsSeen.insert(source.slot.isEmpty() ? source.file : source.slot);
                    }
                    display.trackCount = static_cast<int>(slotsSeen.size());
                } else if (!albumIt->sources.isEmpty()) {
                    repPath = albumIt->sources.front().path;
                }
                if (query.applySlice && !albumMatchesFilter(display, query.filter)) continue;
                heapRows.push_back({{&albumIt.value(), matching}, std::move(display), std::move(repPath), heapRows.size()});
            }
        }

        if (!query.applySlice) {
            QVector<AlbumViewRef> browseAlbums;
            browseAlbums.reserve(static_cast<qsizetype>(heapRows.size()));
            result.albums.reserve(static_cast<qsizetype>(heapRows.size()));
            result.albumRepresentativePaths.reserve(static_cast<qsizetype>(heapRows.size()));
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
            const qsizetype sliceLen = static_cast<qsizetype>(end - start);
            QVector<AlbumViewRef> browseAlbums;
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

        QVector<AlbumViewRef> browseAlbums;
        browseAlbums.reserve(static_cast<qsizetype>(heapRows.size()));
        result.albums.reserve(static_cast<qsizetype>(heapRows.size()));
        result.albumRepresentativePaths.reserve(static_cast<qsizetype>(heapRows.size()));
        for (auto &row : heapRows) {
            browseAlbums.push_back(row.ref);
            result.albums.push_back(std::move(row.display));
            result.albumRepresentativePaths.push_back(std::move(row.repPath));
        }
        if (!attachHeapAlbumRatings(browseAlbums)) return {};
        std::vector<qsizetype> order(static_cast<std::size_t>(result.albums.size()));
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = static_cast<qsizetype>(i);
        const auto cmpRated = [&](qsizetype a, qsizetype b) {
            if (cmpAlbum(result.albums[a], result.albums[b])) return true;
            if (cmpAlbum(result.albums[b], result.albums[a])) return false;
            return a < b;
        };
        if (start > 0 && start < total) {
            std::nth_element(order.begin(), order.begin() + start, order.end(), cmpRated);
        }
        std::partial_sort(order.begin() + start, order.begin() + end, order.end(), cmpRated);
        QVector<Album> slicedAlbums;
        QVector<QString> slicedPaths;
        slicedAlbums.reserve(static_cast<qsizetype>(end - start));
        slicedPaths.reserve(static_cast<qsizetype>(end - start));
        for (int i = start; i < end; ++i) {
            const qsizetype idx = order[static_cast<std::size_t>(i)];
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
            const QVector<qsizetype> *matching = nullptr;
        };
        std::vector<AlbumSelection> selectedAlbums;
        if (allArtistsMode) {
            if (query.albums.isEmpty()) {
                selectedAlbums.reserve(static_cast<std::size_t>(owned.browse.albums.size()));
                for (auto it = owned.browse.albums.cbegin(); it != owned.browse.albums.cend(); ++it) {
                    selectedAlbums.push_back({&it.value(), nullptr});
                }
            } else {
                const QSet<QString> wanted(query.albums.cbegin(), query.albums.cend());
                for (auto it = owned.browse.albums.cbegin(); it != owned.browse.albums.cend(); ++it) {
                    if (wanted.contains(it.key()) || wanted.contains(it->display.title)) {
                        selectedAlbums.push_back({&it.value(), nullptr});
                    }
                }
            }
        } else if (query.albums.isEmpty()) {
            selectedAlbums.reserve(static_cast<std::size_t>(artist->albums.size()));
            for (auto it = artist->albums.cbegin(); it != artist->albums.cend(); ++it) {
                const auto album = owned.browse.albums.constFind(it.key());
                if (album != owned.browse.albums.cend()) {
                    selectedAlbums.push_back({&album.value(), it.value().isEmpty() ? nullptr : &it.value()});
                }
            }
        } else {
            for (const auto &key : query.albums) {
                const auto matchIt = artist->albums.constFind(key);
                if (matchIt != artist->albums.cend()) {
                    const auto album = owned.browse.albums.constFind(key);
                    if (album != owned.browse.albums.cend()) {
                        selectedAlbums.push_back({&album.value(), matchIt.value().isEmpty() ? nullptr : &matchIt.value()});
                    }
                    continue;
                }
                for (auto it = artist->albums.cbegin(); it != artist->albums.cend(); ++it) {
                    const auto album = owned.browse.albums.constFind(it.key());
                    if (album != owned.browse.albums.cend() && album->display.title == key) {
                        selectedAlbums.push_back({&album.value(), it.value().isEmpty() ? nullptr : &it.value()});
                    }
                }
            }
        }

        qsizetype estimatedSources = 0;
        for (const auto &sel : selectedAlbums) {
            estimatedSources += sel.matching ? sel.matching->size() : sel.album->sources.size();
        }
        constexpr qsizetype kSmallMaterializeThreshold = 2000;
        if (estimatedSources <= kSmallMaterializeThreshold) {
            for (const auto &sel : selectedAlbums) {
                append(*sel.album, nullptr, sel.matching);
                if (cancelled()) return {};
            }
            if (!result.tracks.isEmpty()) {
                QVector<std::pair<qsizetype, QString>> pendingRatings;
                pendingRatings.reserve(result.tracks.size());
                for (qsizetype i = 0; i < result.tracks.size(); ++i) {
                    if (result.tracks[i].localCatalogue)
                        pendingRatings.push_back({i, result.tracks[i].localCatalogue->recording});
                }
                applyPendingRatings(pendingRatings);
            }
            if (!query.filter.isEmpty()) {
                QVector<Track> matched;
                matched.reserve(result.tracks.size());
                for (Track &t : result.tracks) {
                    if (trackMatchesFilter(t, query.filter)) matched.push_back(std::move(t));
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
            QVector<Track> sliced;
            sliced.reserve(static_cast<qsizetype>(end - start));
            for (int i = start; i < end; ++i) sliced.push_back(std::move(result.tracks[i]));
            result.tracks = std::move(sliced);
            return result;
        }

        // Large unmapped fallback: collect lightweight BrowseFile references,
        // filter and sort compactly, and materialize only [start, end) tracks
        // from SQLite so DirectoryBudget is never exhausted.
        std::vector<CompactBrowseSourceRef> refs;
        refs.reserve(static_cast<std::size_t>(estimatedSources));
        for (const auto &sel : selectedAlbums) {
            if (cancelled()) return {};
            const auto &album = *sel.album;
            QSet<QByteArray> seenSlots;
            const auto considerSource = [&](qsizetype idx) {
                if (idx < 0 || idx >= album.sources.size()) return;
                const auto &src = album.sources[idx];
                if (!query.sourceFile.isEmpty() && query.sourceFile != src.file) return;
                if (query.oneFilePerSlot && !src.slot.isEmpty()) {
                    if (seenSlots.contains(src.slot)) return;
                    seenSlots.insert(src.slot);
                }
                const qsizetype slash = src.path.lastIndexOf(u'/');
                QString filename = slash >= 0 ? src.path.mid(slash + 1) : src.path;
                refs.push_back({&album, idx, std::move(filename), src.title, refs.size()});
            };
            if (sel.matching) {
                for (const qsizetype idx : *sel.matching) considerSource(idx);
            } else {
                for (qsizetype idx = 0; idx < album.sources.size(); ++idx) considerSource(idx);
            }
        }

        // Scanner slots may lack a layout title. Use the same captured title
        // as the displayed track before choosing the page, even on a cache miss.
        if (query.sortField == MusicSort::SortField::Title || !query.filter.isEmpty()) {
            std::unordered_multimap<std::string_view, std::size_t> missing;
            for (std::size_t i = 0; i < refs.size(); ++i) {
                const auto &ref = refs[i];
                if (!ref.title.isEmpty()) continue;
                const auto &id = ref.album->sources[ref.sourceIdx].file;
                missing.emplace(std::string_view(id.constData(), static_cast<std::size_t>(id.size())), i);
            }
            if (!missing.empty()) {
                requireRead(core.visitLocalFileSummaries(roots, [&](const CoreStore::LocalFileSummaryRow &row) {
                    const auto [first, last] = missing.equal_range(row.fileId);
                    for (auto it = first; it != last; ++it) {
                        auto &ref = refs[it->second];
                        const auto &src = ref.album->sources[ref.sourceIdx];
                        if (src.version != row.placementVersion || src.path != representablePath(row.path)) continue;
                        if (row.hasSummary) {
                            ref.title = QString::fromUtf8(row.title.data(), static_cast<qsizetype>(row.title.size()));
                        } else if (!row.archive.empty()) {
                            const auto decoded = MetadataBlob::decodeChecked(
                                std::span<const std::uint8_t>(row.archive.data(), row.archive.size()),
                                row.archiveSize, 256 * 1024);
                            if (decoded) {
                                ref.title = QString::fromStdString(
                                    MetadataBlob::summarizeCaptured(*decoded, ref.filename.toStdString()).title);
                            }
                        }
                    }
                }, cancelled));
            }
            if (!query.filter.isEmpty()) {
                std::erase_if(refs, [&](const CompactBrowseSourceRef &ref) {
                    return !ref.title.contains(query.filter, Qt::CaseInsensitive)
                        && !ref.album->display.title.contains(query.filter, Qt::CaseInsensitive)
                        && !ref.album->display.albumArtistName.contains(query.filter, Qt::CaseInsensitive)
                        && !ref.filename.contains(query.filter, Qt::CaseInsensitive);
                });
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

        result.tracks.reserve(static_cast<qsizetype>(end - start));
        QVector<std::pair<qsizetype, QString>> pendingRatings;
        pendingRatings.reserve(static_cast<qsizetype>(end - start));
        for (int i = start; i < end; ++i) {
            if (cancelled()) return {};
            const auto &ref = refs[static_cast<std::size_t>(i)];
            const auto &album = *ref.album;
            const auto &source = album.sources[ref.sourceIdx];
            requireRead(core.visitLocalFile(source.path.toStdString(),
                {source.file.toStdString(), source.version}, [&](const LocalDirectoryFile &file) {
                    if (file.pending && query.oneFilePerSlot) return;
                    auto track = projectBrowseFile(file, source, album);
                    if (acceptedKeys.contains(track.selectionKey())) return;
                    budget.accept(sizeof(Track) + 6 * source.path.size() + std::max<qint64>(file.archiveSize, 0));
                    acceptedKeys.insert(track.selectionKey());
                    if (track.localCatalogue)
                        pendingRatings.push_back({result.tracks.size(), track.localCatalogue->recording});
                    result.tracks.push_back(std::move(track));
                }, /*allowNewerVersion=*/true));
        }
        applyPendingRatings(pendingRatings);
        return result;
    }

    if (allArtistsMode) {
        if (query.albums.isEmpty()) {
            for (auto it = owned.browse.albums.cbegin(); it != owned.browse.albums.cend(); ++it) {
                append(it.value(), nullptr, nullptr);
            }
        } else {
            const QSet<QString> wanted(query.albums.cbegin(), query.albums.cend());
            for (auto it = owned.browse.albums.cbegin(); it != owned.browse.albums.cend(); ++it) {
                if (wanted.contains(it.key()) || wanted.contains(it->display.title)) {
                    append(it.value(), nullptr, nullptr);
                }
            }
        }
    } else if (query.albums.isEmpty()) {
        for (auto it = artist->albums.cbegin(); it != artist->albums.cend(); ++it) {
            const auto album = owned.browse.albums.constFind(it.key());
            if (album != owned.browse.albums.cend())
                append(*album, nullptr, it.value().isEmpty() ? nullptr : &it.value());
        }
    } else {
        for (const auto &key : query.albums) {
            const auto matchIt = artist->albums.constFind(key);
            if (matchIt != artist->albums.cend()) {
                const auto album = owned.browse.albums.constFind(key);
                if (album != owned.browse.albums.cend())
                    append(*album, nullptr, matchIt.value().isEmpty() ? nullptr : &matchIt.value());
                continue;
            }
            for (auto it = artist->albums.cbegin(); it != artist->albums.cend(); ++it) {
                const auto album = owned.browse.albums.constFind(it.key());
                if (album != owned.browse.albums.cend() && album->display.title == key)
                    append(*album, nullptr, it.value().isEmpty() ? nullptr : &it.value());
            }
        }
    }
    if (!result.tracks.isEmpty()) {
        QVector<std::pair<qsizetype, QString>> pendingRatings;
        pendingRatings.reserve(result.tracks.size());
        for (qsizetype i = 0; i < result.tracks.size(); ++i) {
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
    const auto native = track.path.toStdString();
    if (representablePath(native) != track.path) return;
    std::error_code ec;
    const auto parentFs = std::filesystem::absolute(std::filesystem::path(native), ec).lexically_normal().parent_path();
    std::string parentStr = parentFs.string();
    if (parentStr.empty()) parentStr = "/";
    while (parentStr.size() > 1 && parentStr.back() == '/') parentStr.pop_back();
    struct stat parentSt{};
    if (::lstat(parentStr.c_str(), &parentSt) != 0 || S_ISLNK(parentSt.st_mode) || !S_ISDIR(parentSt.st_mode)) return;
    const QString parentPath = QString::fromStdString(parentStr);
    if (!track.localFile->adHoc) {
        const auto scope = configuredLocalRoots(owned.library, parentPath);
        if (scope && std::ranges::none_of(*scope, [&](const auto &root) {
            return native.starts_with(root == "/" ? root : root + '/');
        })) return;
    }
    if (cancelled()) return;

    auto [core, snapshot] = owned.core.acquire(path);
    const auto &selected = *track.localFile;
    FilePlacementHandle handle{selected.id.toStdString(), selected.placementVersion};
    bool found = false;
    const auto project = [&](const LocalDirectoryFile &file) {
        if (file.placementVersion == selected.placementVersion) {
            if (!scanWitnessMatchesPersisted(selected.observed, file.observed)) return;
        } else if (file.placementVersion < selected.placementVersion || file.pending || file.archive.empty()) {
            return;
        } else if (track.localCatalogue && !track.localCatalogue->observedRecording.isEmpty()
            && QString::fromUtf8(file.recording.data(), file.recording.size()) != track.localCatalogue->observedRecording) {
            return;
        } else if (!acceptCompletedCapture && !scanWitnessMatchesPersisted(selected.observed, file.observed)) {
            if (!requireRead(core.isRatingPublicationSuccessor(file.id, selected.observed, file.observed))) return;
            const auto live = scanPathWitness(native);
            if (!live || *live != file.observed) return;
        }
        found = true;
        auto details = projectLocalFile(file, track.path);
        const auto recording = track.localCatalogue ? track.localCatalogue->recording
            : QString::fromUtf8(file.recording.data(), file.recording.size());
        applyLocalRating(core, details.first, recording, cancelled);
        visit(std::move(details), file.pending);
    };
    requireRead(core.visitLocalFile(native, handle, project, /*allowNewerVersion=*/true));
    if (!found && acceptCompletedCapture && handle.version < std::numeric_limits<qint64>::max() && !cancelled()) {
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

void LibraryReader::localDirectory(muzaiten::native::AliveToken context, Async::Revision revision, QString directory,
    std::function<void(Async::Result<DirectoryRows>)> done)
{
    if (!m_catalogue) {
        read(context, revision, [directory](Stores &stores) {
            DirectoryRows rows;
            rows.directories = stores.library.localLibraryDirectories(directory);
            if (!directory.isEmpty()) {
                rows.tracks = stores.library.tracksForDirectory(directory);
                if (rows.directories.isEmpty() && rows.tracks.isEmpty())
                    rows.rootDirectories = stores.library.localLibraryDirectories();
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

void LibraryReader::localFileDetails(muzaiten::native::AliveToken context, Track track,
    std::function<void(Async::Result<LocalFileDetails>)> done)
{
    Q_ASSERT(m_catalogue && track.localFile);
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
    Q_ASSERT(m_catalogue && track.localFile);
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

qint64 LibraryReader::Stores::mpdSourceId() const
{
    if (!selectedCatalogue) return library.mpdSourceId();
    return readCoreStore(coreCache, *selectedCatalogue, [](const CoreStore &core) {
        return requireRead(core.mpdSourceId());
    });
}

QVector<Artist> LibraryReader::Stores::mpdAlbumArtists() const
{
    if (!selectedCatalogue) return library.mpdAlbumArtists();
    return readCoreStore(coreCache, *selectedCatalogue, [](const CoreStore &core) {
        const auto rows = requireRead(core.mpdAlbumArtists());
        QVector<Artist> out;
        out.reserve(static_cast<qsizetype>(rows.size()));
        for (const auto &r : rows) {
            Artist a;
            a.name = QString::fromStdString(r.name);
            a.albumCount = r.albumCount;
            out.push_back(std::move(a));
        }
        return out;
    });
}

QVector<Album> LibraryReader::Stores::mpdAlbumsForArtist(const QString &artist, const QString &musicDirectory) const
{
    if (!selectedCatalogue) return library.mpdAlbumsForArtist(artist, musicDirectory);
    return readCoreStore(coreCache, *selectedCatalogue, [&](const CoreStore &core) {
        const auto rows = requireRead(core.mpdAlbumsForArtist(artist.toStdString()));
        QVector<Album> out;
        out.reserve(static_cast<qsizetype>(rows.size()));
        for (const auto &r : rows) {
            Album a;
            a.title = QString::fromStdString(r.title);
            a.albumArtistName = QString::fromStdString(r.albumArtistName);
            a.date = QString::fromStdString(r.date);
            a.representativeDir = QString::fromStdString(r.representativeDir);
            a.trackCount = r.trackCount;
            out.push_back(std::move(a));
        }
        return out;
    });
}

QVector<Track> LibraryReader::Stores::mpdTracksForArtist(const QString &artist, const QString &musicDirectory,
    const QStringList &albums) const
{
    if (!selectedCatalogue) return library.mpdTracksForArtist(artist, musicDirectory, albums);
    std::vector<std::string> stdAlbums;
    stdAlbums.reserve(static_cast<std::size_t>(albums.size()));
    for (const QString &a : albums) stdAlbums.push_back(a.toStdString());
    return readCoreStore(coreCache, *selectedCatalogue, [&](const CoreStore &core) {
        const auto rows = requireRead(core.mpdTracksForArtist(artist.toStdString(), stdAlbums));
        QVector<Track> out;
        out.reserve(static_cast<qsizetype>(rows.size()));
        for (const auto &r : rows) {
            Track t;
            t.path = QString::fromStdString(r.path);
            t.parentDir = QString::fromStdString(r.parentDir);
            t.filename = QString::fromStdString(r.filename);
            t.title = QString::fromStdString(r.title);
            t.artistName = QString::fromStdString(r.artistName);
            t.albumArtistName = QString::fromStdString(r.albumArtistName);
            t.albumTitle = QString::fromStdString(r.albumTitle);
            t.trackNumber = r.trackNumber;
            t.discNumber = r.discNumber;
            t.durationMs = r.durationMs;
            t.date = QString::fromStdString(r.date);
            t.musicBrainz.artistId = QString::fromStdString(r.mbArtistId);
            t.musicBrainz.albumArtistId = QString::fromStdString(r.mbAlbumArtistId);
            t.musicBrainz.releaseId = QString::fromStdString(r.mbReleaseId);
            t.musicBrainz.recordingId = QString::fromStdString(r.mbRecordingId);
            t.musicBrainz.trackId = QString::fromStdString(r.mbTrackId);
            out.push_back(std::move(t));
        }
        return out;
    });
}

void LibraryReader::localCatalogue(muzaiten::native::AliveToken context, Async::Revision revision, CatalogueQuery query,
    std::function<void(Async::Result<CatalogueRows>)> done)
{
    Q_ASSERT(m_catalogue);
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

void LibraryReader::corePlaylists(muzaiten::native::AliveToken context, Async::Revision revision, std::optional<QString> playlist,
    bool includeItems, std::function<void(Async::Result<PlaylistSnapshot>)> done)
{
    Q_ASSERT(m_catalogue);
    auto snapshot = std::make_shared<PlaylistSnapshot>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, budgets = m_impl->budgets, routing = m_impl->routing, snapshot, playlist = std::move(playlist), includeItems](ReadStores &owned, const auto &cancelled) {
            using namespace muzaiten::musicdata;
            const auto limits = budgets->snapshot();
            const auto serviceRouting = routing->snapshot();
            const auto text = [](const Value &body, std::string_view key) {
                const auto value = textMember(body, key);
                return QString::fromUtf8(value.data(), value.size());
            };
            const auto number = [](const Value &body, std::string_view key) -> qint64 {
                const auto *field = get<std::uint64_t>(member(body, key));
                return field && std::in_range<qint64>(*field) ? static_cast<qint64>(*field) : 0;
            };
            auto [core, coreSnapshot] = owned.core.acquire(*path, QStringLiteral("core_playlists"));
            std::vector<CorePlaylist> playlists;
            if (playlist) {
                auto row = requireRead(core.playlist(playlist->toStdString()), QStringLiteral("core_playlists"));
                if (row) playlists.push_back(std::move(*row));
            } else {
                playlists = requireRead(core.playlists(), QStringLiteral("core_playlists"));
            }
            const auto roots = includeItems ? configuredLocalRoots(owned.library, {}) : std::nullopt;
            const auto installation = includeItems ? std::optional(requireRead(core.installation(), QStringLiteral("core_playlists"))) : std::nullopt;
            if (installation) snapshot->frontier = installation->frontier;
            LegacySource::PlaybackWitnesses bridge(*path);
            const bool hasLegacyWitnesses = includeItems && bridge.hasWitnesses();
            DirectoryBudget budget{limits.playlistMemoryBytes, QStringLiteral("core_playlists"),
                QStringLiteral("The playlist view exceeds the memory limit")};
            for (const auto &[row, header, count] : playlists) {
                if (cancelled()) return;
                const auto id = text(header, "playlist");
                snapshot->playlists.push_back(Playlist{row, text(header, "name"), text(header, "description"),
                    number(header, "created_at"), number(header, "updated_at"), static_cast<int>(count), id, text(header, "ordering")});
                if (!includeItems) continue;
                auto &items = snapshot->items[row];
                struct PendingResolved {
                    qsizetype itemIndex = 0;
                    std::string recording;
                    std::string boundSource;
                    std::string connectionId;
                    bool hasConnection = false;
                };
                std::vector<PendingResolved> pendingResolved;
                requireRead(core.visitPlaylistEditorRows(id.toStdString(), [&](const PlaylistEditorRow &editorRow) {
                    const auto rowId = editorRow.row;
                    const auto place = editorRow.place;
                    const auto bytes = editorRow.body;
                    const auto privateMatch = editorRow.legacyMatch;
                    const auto editorMetadata = editorRow.editorMetadata;
                    budget.accept(sizeof(PlaylistItem) + bytes.size() + privateMatch.size() + editorMetadata.size());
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
                    if (legacySource && item.comment.isEmpty())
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
                                    budget.accept(sizeof(QString) + locator->size() * sizeof(QChar));
                                    item.candidatePaths.append(QString::fromStdString(*locator));
                                }
                            }
                        }
                    }
                    QString reviewStatus;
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
                                        budget.accept(sizeof(QString) + locator->size() * sizeof(QChar));
                                        item.candidatePaths.append(QString::fromStdString(*locator));
                                    }
                                }
                            }
                            reviewStatus = text(*value, "review_status");
                            if (const auto t = text(*value, "supplied_title"); !t.isEmpty())
                                item.extensionSuppliedDisplay.title = t;
                            if (const auto a = text(*value, "supplied_artist"); !a.isEmpty())
                                item.extensionSuppliedDisplay.artist = a;
                            if (const auto al = text(*value, "supplied_album"); !al.isEmpty())
                                item.extensionSuppliedDisplay.album = al;
                            if (const auto dur = number(*value, "supplied_duration_ms"); dur > 0)
                                item.extensionSuppliedDisplay.durationMs = dur;
                        }
                    }
                    if (editorRow.comment) {
                        budget.accept(editorRow.comment->size() * sizeof(QChar));
                        item.comment = QString::fromUtf8(editorRow.comment->data(),
                            static_cast<qsizetype>(editorRow.comment->size()));
                    }
                    if (display) {
                        item.titleSnapshot = text(*display, "title");
                        item.artistSnapshot = text(*display, "artist");
                        item.albumSnapshot = text(*display, "album");
                        item.durationMs = number(*display, "duration_ms");
                    }
                    item.coreBody = QByteArray(reinterpret_cast<const char *>(bytes.data()), bytes.size());
                    const auto status = textMember(body, "status");
                    item.status = status == "unresolved" ? PlaylistItemStatus::Pending : PlaylistItemStatus::Missing;
                    if (status == "resolved" && reviewStatus == QLatin1String("approximate"))
                        item.status = PlaylistItemStatus::Approximate;
                    if (status == "unresolved" && (reviewStatus == QLatin1String("multi_match")
                        || (reviewStatus.isEmpty() && !item.candidatePaths.isEmpty())))
                        item.status = PlaylistItemStatus::MultiMatch;
                    const qsizetype itemIndex = items.size();
                    if (status == "resolved") {
                        const std::string connId(textMember(body, "connection"));
                        pendingResolved.push_back({itemIndex, item.recordingId.toStdString(),
                            item.boundSourceId.toStdString(), connId, !connId.empty()});
                    }
                    items.push_back(std::move(item));
                }, cancelled));

                if (cancelled()) return;
                if (pendingResolved.empty()) continue;

                struct ResolvedSlot {
                    qsizetype itemIndex = 0;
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

                for (std::size_t idx = 0; idx < pendingResolved.size(); ++idx) {
                    if (cancelled()) return;
                    const auto &entry = pendingResolved[idx];
                    auto &item = items[entry.itemIndex];
                    Track track;
                    bool matchedOriginal = false;
                    if (hasLegacyWitnesses && !entry.hasConnection) {
                        const auto project = [&](const LocalDirectoryFile &file) {
                            const auto displayPath = representablePath(file.path);
                            if (displayPath.isEmpty()) return;
                            budget.accept(sizeof(Track) + 6 * displayPath.size() + std::max<qint64>(0, file.archiveSize));
                            track = projectLocalFile(file, displayPath).first;
                            auto &identity = track.localCatalogue.emplace();
                            identity.recording = item.recordingId;
                            identity.observedRecording = QString::fromUtf8(file.recording.data(), file.recording.size());
                        };
                        matchedOriginal = bridge.visitOriginal(core, entry.recording, entry.boundSource, roots, project)
                            && track.localFile.has_value();
                    }
                    const std::size_t slotPos = resolvedSlots.size();
                    if (matchedOriginal) {
                        auto canonical = requireRead(core.canonical(AliasRelation::SameAs, entry.recording),
                            QStringLiteral("core_playlists")).canonical;
                        resolvedSlots.push_back({entry.itemIndex, std::move(canonical), entry.connectionId, std::move(track)});
                    } else {
                        resolvedSlots.push_back({entry.itemIndex, {}, entry.connectionId, {}});
                        coreQueryIndexes.push_back(slotPos);
                        coreQueries.push_back({entry.recording, entry.boundSource});
                    }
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
                                if (displayPath.isEmpty()) return;
                                const qint64 payloadBytes = summary->hasSummary
                                    ? static_cast<qint64>((summary->title.size() + summary->artistName.size()
                                        + summary->albumTitle.size()) * sizeof(QChar))
                                    : std::max<qint64>(0, summary->archiveSize);
                                budget.accept(sizeof(Track) + 6 * displayPath.size() + payloadBytes);
                                slot.track = projectLocalSummary(*summary, displayPath);
                                auto &identity = slot.track.localCatalogue.emplace();
                                identity.recording = item.recordingId;
                                identity.observedRecording = QString::fromUtf8(
                                    summary->recording.data(), static_cast<qsizetype>(summary->recording.size()));
                            } else if (adHoc) {
                                const auto displayPath = representablePath(adHoc->path);
                                if (displayPath.isEmpty()) return;
                                budget.accept(sizeof(Track) + 6 * displayPath.size() + std::max<qint64>(0, adHoc->archiveSize));
                                slot.track = projectLocalFile(*adHoc, displayPath).first;
                                auto &identity = slot.track.localCatalogue.emplace();
                                identity.recording = item.recordingId;
                                identity.observedRecording = QString::fromUtf8(
                                    adHoc->recording.data(), static_cast<qsizetype>(adHoc->recording.size()));
                            }
                        }, cancelled), QStringLiteral("core_playlists"));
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
                    : requireRead(core.activeRatings(installation->listener, ratingSubjects, {}, {{}, cancelled}),
                        QStringLiteral("core_playlists"));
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
                const auto routeHeldListing = [&](const QString &listingId, bool allowAccount = true,
                    const QString &savedConnectionPin = {}) -> std::optional<HeldListing> {
                    const auto held = core.find(listingId.toStdString());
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
                        const QString scope = text(body, "scope");
                        if (scope == QLatin1String("account")) {
                            if (!allowAccount) return std::nullopt;
                            identity.accountScoped = true;
                            const auto owner = core.listingObservationOwner(listingId.toStdString());
                            if (!owner) {
                                candidate.extensionListingError = QStringLiteral("Could not verify account listing ownership.");
                            } else if (*owner) {
                                identity.ownerExtension = QString::fromStdString((*owner)->extension);
                                identity.ownerAccount = QString::fromStdString((*owner)->account);
                            }
                        } else if (scope != QLatin1String("public")) {
                            if (!allowAccount) return std::nullopt;
                            candidate.extensionListingError = QStringLiteral("Listing has an unsupported scope.");
                        }
                        auto route = serviceRouting->routeTrack(candidate);
                        return HeldListing{std::move(identity), std::move(route)};
                    } catch (const CodecError &) {
                        return std::nullopt;
                    }
                };
                const auto applyRoutedListing = [&](ResolvedSlot &slot, PlaylistItem &item,
                    const QString &canonicalId, const QString &listingId, const HeldListing &listing,
                    const QString &savedConnectionPin = {}) {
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
                    } else if (!savedConnectionPin.isEmpty()) {
                        slot.track.extensionConnectionId = savedConnectionPin;
                    }
                    LocalCatalogueIdentity identity;
                    identity.recording = item.recordingId;
                    identity.observedRecording = item.recordingId;
                    identity.canonicalRecording = canonicalId.isEmpty() ? item.recordingId : canonicalId;
                    slot.track.localCatalogue = identity;
                    if (item.status != PlaylistItemStatus::Approximate)
                        item.status = PlaylistItemStatus::Matched;
                    item.localCatalogue = std::move(identity);
                    item.trackPath = route.uri;
                    item.routeIssue = {};
                    const auto wait = serviceRouting->playbackWaitReason(slot.track, route);
                    if (!wait.isEmpty()) {
                        item.routeIssue.kind = ListingRouteFailure::Kind::NoProvider;
                        item.routeIssue.message = wait;
                    }
                    snapshot->tracks.insert(item.occurrenceId, std::move(slot.track));
                };

                for (auto &slot : resolvedSlots) {
                    auto &item = items[slot.itemIndex];
                    const QString canonicalId = QString::fromStdString(slot.canonical);
                    slot.track.queueOccurrenceBody = item.coreBody;
                    slot.track.extensionSuppliedDisplay = item.extensionSuppliedDisplay;
                    if (!slot.canonical.empty()) {
                        const auto ratingIt = ratingSubjectIndex.find(slot.canonical);
                        if (ratingIt != ratingSubjectIndex.end()) {
                            applyActiveRating(slot.track, activeRatings[ratingIt->second]);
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
                        snapshot->tracks.insert(item.occurrenceId, std::move(slot.track));
                    } else if (item.boundSourceId.startsWith(QLatin1String("listing_"))) {
                        const QString savedConnectionPin = QString::fromStdString(slot.connectionId);
                        if (const auto routed = routeHeldListing(item.boundSourceId, /*allowAccount=*/true, savedConnectionPin)) {
                            if (routed->route.status == ServiceRouteResult::Status::Routed && !routed->route.uri.isEmpty()) {
                                applyRoutedListing(slot, item, canonicalId, item.boundSourceId, *routed, savedConnectionPin);
                            } else if (!routed->identity.accountScoped && savedConnectionPin.isEmpty()) {
                                // Preserve the original bound listing ID while routing an eligible
                                // public same-as alias member; never widen to account listings.
                                struct AliasCandidate {
                                    QString listingId;
                                    HeldListing listing;
                                    bool isPrimary = false;
                                };
                                std::vector<AliasCandidate> aliasCandidates;
                                ServiceRouteResult bestFailure = routed->route;
                                if (const auto aliasGroup = core.canonical(
                                        AliasRelation::SameAs, item.boundSourceId.toStdString());
                                    aliasGroup && aliasGroup->members.size() > 1) {
                                    for (const auto &memberId : aliasGroup->members) {
                                        if (cancelled()) return;
                                        const QString memberListingId = QString::fromStdString(memberId);
                                        if (memberListingId == item.boundSourceId) continue;
                                        const auto memberRouted = routeHeldListing(memberListingId, /*allowAccount=*/false);
                                        if (!memberRouted) continue;
                                        if (memberRouted->route.status == ServiceRouteResult::Status::Routed
                                            && !memberRouted->route.uri.isEmpty()) {
                                            const bool isPrimary = serviceRouting->primaryService(memberRouted->route.extensionId)
                                                == memberRouted->route.service;
                                            aliasCandidates.push_back({memberListingId, *memberRouted, isPrimary});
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
                        if (item.trackPath.isEmpty()) {
                            item.trackPath.clear();
                            LocalCatalogueIdentity identity;
                            identity.recording = item.recordingId;
                            identity.canonicalRecording = canonicalId;
                            item.localCatalogue = std::move(identity);
                        }
                    } else if (item.boundSourceId.isEmpty()) {
                        const std::string targetRec = !slot.canonical.empty()
                            ? slot.canonical
                            : item.recordingId.toStdString();
                        if (!targetRec.empty()) {
                            if (const auto sources = core.recordingSources(targetRec, {{}, cancelled})) {
                                struct ListingCandidate {
                                    QString listingId;
                                    HeldListing listing;
                                    bool isPrimary = false;
                                };
                                std::vector<ListingCandidate> routedCandidates;
                                std::optional<ServiceRouteResult> bestFailure;
                                const auto considerPublicListing = [&](const QString &candidateId) {
                                    const auto routed = routeHeldListing(candidateId, /*allowAccount=*/false,
                                        QString::fromStdString(slot.connectionId));
                                    if (!routed) return false;
                                    if (routed->route.status == ServiceRouteResult::Status::Routed
                                        && !routed->route.uri.isEmpty()) {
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
                                    const QString listingId = QString::fromStdString(source.id);
                                    if (considerPublicListing(listingId)) continue;
                                    if (const auto aliasGroup = core.canonical(
                                            AliasRelation::SameAs, source.id);
                                        aliasGroup && aliasGroup->members.size() > 1) {
                                        for (const auto &memberId : aliasGroup->members) {
                                            if (cancelled()) return;
                                            const QString memberListingId = QString::fromStdString(memberId);
                                            if (memberListingId == listingId) continue;
                                            (void)considerPublicListing(memberListingId);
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
                                    const QString savedConnectionPin = QString::fromStdString(slot.connectionId);
                                    applyRoutedListing(slot, item, canonicalId, chosen.listingId, chosen.listing, savedConnectionPin);
                                } else if (bestFailure) {
                                    item.routeIssue = failureFromRoute(*bestFailure);
                                }
                            }
                        }
                        if (item.trackPath.isEmpty()) {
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
                    if (item.status == PlaylistItemStatus::Approximate && item.trackPath.isEmpty()
                        && item.routeIssue.kind == ListingRouteFailure::Kind::None)
                        item.status = PlaylistItemStatus::Missing;
                }
            }
        }, [snapshot, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*snapshot)));
        });
}

Async::RequestId LibraryReader::tracksForPaths(muzaiten::native::AliveToken context, Async::Revision revision,
    QStringList paths, std::function<void(Async::Result<QVector<Track>>)> done)
{
    return read(context, revision, [paths = std::move(paths)](Stores &stores) {
        return stores.library.tracksForPaths(paths);
    }, std::move(done));
}

void LibraryReader::localPlaylistCandidates(muzaiten::native::AliveToken context, Async::Revision revision, QStringList paths,
    std::function<void(Async::Result<QVector<Track>>)> done)
{
    localPlaylistFiles(context, revision, std::move(paths), PlaylistLookup::Candidates,
        [done = std::move(done)](auto result, auto) { done(std::move(result)); });
}

void LibraryReader::localPlaylistFiles(muzaiten::native::AliveToken context, Async::Revision revision, QStringList paths,
    PlaylistLookup lookup, std::function<void(Async::Result<QVector<Track>>, std::uint64_t)> done)
{
    Q_ASSERT(m_catalogue);
    auto frontier = std::make_shared<std::uint64_t>();
    auto result = std::make_shared<QVector<Track>>();
    m_impl->workers.submitCancellable(context, revision,
        [selected = m_catalogue, budgets = m_impl->budgets, result, frontier, lookup, paths = std::move(paths)](ReadStores &owned, const auto &cancelled) {
            const auto limits = budgets->snapshot();
            const auto roots = configuredLocalRoots(owned.library, {});
            auto [core, snapshot] = owned.core.acquire(*selected, QStringLiteral("playlist_candidates"));
            DirectoryBudget budget{limits.playlistMemoryBytes, QStringLiteral("playlist_candidates"),
                QStringLiteral("The playlist candidates exceed the memory limit")};
            const bool complete = lookup == PlaylistLookup::Occurrences;
            if (complete) *frontier = requireRead(core.installation()).frontier;
            QHash<QString, qsizetype> seen;
            for (const auto &path : paths) {
                if (cancelled()) return;
                if (const auto it = seen.constFind(path); it != seen.cend()) {
                    if (complete) {
                        budget.accept(sizeof(Track));
                        const auto copy = result->at(*it);
                        result->push_back(copy);
                    }
                    continue;
                }
                seen.insert(path, result->size());
                const auto native = path.toStdString();
                std::string cleanedNative = std::filesystem::path(native).lexically_normal().string();
                while (cleanedNative.size() > 1 && cleanedNative.back() == '/') cleanedNative.pop_back();
                if (!path.startsWith('/') || path.contains(QChar::Null) || cleanedNative != native
                    || native.size() > muzaiten::domain::detail::maxScanPathBytes || representablePath(native) != path) {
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
                    budget.accept(sizeof(Track) + path.size() * sizeof(QChar) + file.archiveSize);
                    auto track = projectLocalFile(file, path).first;
                    auto &identity = track.localCatalogue.emplace();
                    identity.observedRecording = QString::fromStdString(std::string(file.recording));
                    identity.recording = identity.observedRecording;
                    if (const auto held = core.ratingSelection(native); held && *held
                        && (*held)->file == file.id && (*held)->version == file.placementVersion
                        && (!(*held)->selectedSource || scanWitnessMatchesPersisted(*(*held)->selectedSource, file.observed))
                        && !(*held)->recording.empty()) {
                        identity.recording = QString::fromStdString((*held)->recording);
                    }
                    result->push_back(std::move(track));
                }));
                if (complete && (result->size() != start + 1 || !result->last().localFile
                    || result->last().localFile->id.isEmpty() || result->last().localCatalogue->recording.isEmpty()))
                    throw AsyncStoreRejection("Playlist file is missing or ambiguous");
            }
        }, [result, frontier, done = std::move(done)](auto id, auto finished, auto status, auto error) {
            done(localResult(id, finished, status, std::move(error), std::move(*result)), *frontier);
        });
}

void LibraryReader::trackFlags(muzaiten::native::AliveToken context, Async::Revision revision, QVector<Track> tracks,
    std::function<void(Async::Result<TrackFlagBatch>)> done)
{
    auto value = std::make_shared<TrackFlagBatch>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, budgets = m_impl->budgets, routing = m_impl->routing, value, tracks = std::move(tracks)]
        (ReadStores &owned, const auto &cancelled) {
            const auto limits = budgets->snapshot();
            const auto checkFlagBudget = [&](qsizetype observed) {
                if (observed > limits.trackFlagEntries) {
                    Async::Error err;
                    err.kind = Async::ErrorKind::BudgetRefused;
                    err.code = Async::errorKindCode(err.kind);
                    err.operation = QStringLiteral("track_flags");
                    err.resourceKind = QStringLiteral("entries");
                    err.unit = QStringLiteral("tracks");
                    err.budget = static_cast<qint64>(limits.trackFlagEntries);
                    err.observed = static_cast<qint64>(observed);
                    err.message = QStringLiteral("Track flag lookup exceeded the entry limit");
                    throw AsyncStoreRejection(std::move(err));
                }
            };
            if (!path) {
                if (!owned.library.beginTransaction())
                    throw AsyncStoreRejection(Async::classifyStorageMessage(owned.library.lastError(), QStringLiteral("track_flags")));
                const auto rollback = muzaiten::native::makeScopeGuard([&] { owned.library.rollbackTransaction(); });
                muzaiten::native::SqliteErrorCapture errors;
                for (const auto &track : tracks) {
                    if (cancelled()) return;
                    if (track.path.isEmpty() || value->contains(track.path)) continue;
                    checkFlagBudget(value->size() + 1);
                    value->insert(track.path, {owned.library.trackFlag(track.path, Database::TrackFlag::NeverRadio),
                        owned.library.trackFlag(track.path, Database::TrackFlag::NoLearn)});
                }
                if (!errors.error().empty())
                    throw AsyncStoreRejection(Async::classifyStorageMessage(QString::fromStdString(errors.error()), QStringLiteral("track_flags")));
                return;
            }

            auto [core, snapshot] = owned.core.acquire(*path, QStringLiteral("track_flags"));
            const auto installation = requireRead(core.installation(), QStringLiteral("track_flags"));
            const auto roots = configuredLocalRoots(owned.library, {});
            const auto serviceRouting = routing->snapshot();
            QSet<QString> resolved;
            for (const auto &track : tracks) {
                if (cancelled()) return;
                if (track.path.isEmpty()) continue;
                const QString key = trackFlagCacheKey(track, serviceRouting.get());
                if (key.isEmpty() || resolved.contains(key)) continue;
                checkFlagBudget(value->size() + 1);
                auto subject = requireRead(SelectedRadioLibrary::observedRecording(core, track, roots),
                    QStringLiteral("track_flags"));
                if (subject.empty() && track.hasServiceSource()) {
                    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
                        const std::string held = track.localCatalogue->recording.toStdString();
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
                    QStringLiteral("track_flags"));
                flags.noLearn = requireRead(
                    SelectedRadioLibrary::readFlag(core, installation, subject, RadioAnnotation::NoLearn),
                    QStringLiteral("track_flags"));
                resolved.insert(key);
            }
        }, [value, done = std::move(done)](auto id, auto completedRevision, auto status, auto error) {
            done(localResult(id, completedRevision, status, std::move(error), std::move(*value)));
        });
}

Async::RequestId LibraryReader::playlistItems(muzaiten::native::AliveToken context, Async::Revision revision,
    qint64 playlistId, std::function<void(Async::Result<QVector<PlaylistItem>>)> done)
{
    return read(context, revision, [playlistId](Stores &stores) {
        auto items = stores.playlists.items(playlistId);
        QStringList paths;
        paths.reserve(items.size());
        for (const auto &item : items) paths.push_back(item.trackPath);
        const auto tracks = stores.library.tracksForPaths(paths);
        if (tracks.size() != items.size())
            throw std::runtime_error("Playlist track lookup returned an incomplete result");
        for (qsizetype i = 0; i < items.size(); ++i) {
            items[i].fileRating0To100 = tracks.at(i).rating0To100;
            items[i].effectiveRating0To100 = tracks.at(i).effectiveRating0To100;
        }
        return items;
    }, std::move(done));
}

void LibraryReader::personalAnnotations(muzaiten::native::AliveToken context, Async::Revision revision, QString subject, Track file,
    std::function<void(Async::Result<PersonalAnnotations>)> done)
{
    Q_ASSERT(m_catalogue);
    auto result = std::make_shared<PersonalAnnotations>();
    m_impl->workers.submitCancellable(context, revision,
        [path = m_catalogue, routing = m_impl->routing, result, subject = std::move(subject), file = std::move(file)]
        (ReadStores &owned, const auto &cancelled) {
            auto [core, snapshot] = owned.core.acquire(*path);
            const auto install = requireRead(core.installation());
            const auto serviceRouting = routing->snapshot();
            auto original = subject.toStdString();
            if (original.empty() && file.hasServiceSource()) {
                const auto match = resolveExtensionObservation(core, *serviceRouting, file);
                if (match.found()) original = match.recordingId;
            }
            if (original.empty() && !file.localFile) {
                throw AsyncStoreRejection("Extension track has no Core annotations yet");
            }
            if (original.empty() && file.localFile) {
                if (file.localFile->adHoc) {
                    const auto capture = requireRead(core.currentFileCapture(file.localFile->id.toStdString()));
                    if (!capture || capture->recording.empty())
                        throw AsyncStoreRejection("The selected Core file or binding has changed");
                    original = capture->recording;
                } else {
                    const auto native = file.path.toStdString();
                    if (representablePath(native) != file.path) throw AsyncStoreRejection("The file has no Core recording");
                    const auto held = requireRead(core.ratingSelection(native));
                    const auto liveWitness = scanPathWitness(native);
                    const bool witnessMatch = [&] {
                        if (!held || held->file != file.localFile->id.toStdString()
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
