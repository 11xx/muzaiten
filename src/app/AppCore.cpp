#include "app/AppCoreInternal.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "native/Utf8.h"
#include "native/Json.h"
#include "native/EventLoop.h"

#include <mutex>
#include <pthread.h>
#include <thread>

namespace muzaiten::app_core_detail {

bool admittedCoreTrack(const Track &track)
{
    return track.hasServiceSource() || track.localFile.has_value()
        || track.localCatalogue.has_value() || track.mpdCatalogue
        || !track.queueOccurrenceBody.empty();
}

} // namespace muzaiten::app_core_detail

bool AppCore::isAdmittedCoreTrack(const Track &track)
{
    return muzaiten::app_core_detail::admittedCoreTrack(track);
}

struct AppCore::FeatureIndexJob {
    std::shared_ptr<std::atomic_bool> cancel = std::make_shared<std::atomic_bool>(false);
    bool running = true;
    std::vector<std::function<void()>> onFinished;
};

namespace {

using namespace muzaiten::app_core_detail;

RepeatMode repeatModeFromString(const std::string &value)
{
    if (value == "all") {
        return RepeatMode::All;
    }
    if (value == "one") {
        return RepeatMode::One;
    }
    return RepeatMode::Off;
}

ShuffleMode shuffleModeFromString(const std::string &value)
{
    if (value == "queue") {
        return ShuffleMode::Queue;
    }
    if (value == "library") {
        return ShuffleMode::Library;
    }
    if (value == "radio") {
        return ShuffleMode::Radio;
    }
    return ShuffleMode::Off;
}

std::string repeatModeToString(RepeatMode mode)
{
    switch (mode) {
    case RepeatMode::All:
        return "all";
    case RepeatMode::One:
        return "one";
    case RepeatMode::Off:
        break;
    }
    return "off";
}

std::string shuffleModeToString(ShuffleMode mode)
{
    switch (mode) {
    case ShuffleMode::Queue:
        return "queue";
    case ShuffleMode::Library:
        return "library";
    case ShuffleMode::Radio:
        return "radio";
    case ShuffleMode::Off:
        break;
    }
    return "off";
}

// Lets startup I/O settle before the index run reads the whole `files` table.
constexpr int kFeatureIndexMaintenanceDelayMs = 2000;

} // namespace

struct AppCore::NativeWorkerThread {
    muzaiten::native::EventLoop loop;
    std::mutex mutex;
    bool stopping = false;
    bool finished = false;
    std::vector<std::function<void()>> onFinished;
    std::jthread thread;

    NativeWorkerThread(const char *name, muzaiten::native::EventLoop *ownerLoop, muzaiten::native::AliveToken ownerAlive)
    {
        thread = std::jthread([this, name, ownerLoop, ownerAlive = std::move(ownerAlive)]() {
            ::pthread_setname_np(::pthread_self(), name);
            loop.run();
            std::vector<std::function<void()>> cbs;
            {
                std::scoped_lock lock(mutex);
                finished = true;
                cbs = std::move(onFinished);
            }
            if (!cbs.empty() && ownerLoop != nullptr && ownerAlive.alive()) {
                muzaiten::native::postGuarded(*ownerLoop, ownerAlive, [this, cbs = std::move(cbs)]() mutable {
                    if (thread.joinable() && std::this_thread::get_id() != thread.get_id()) {
                        thread.join();
                    }
                    for (auto &cb : cbs) {
                        if (cb) cb();
                    }
                });
            }
        });
    }

    ~NativeWorkerThread()
    {
        quit();
        if (thread.joinable() && std::this_thread::get_id() != thread.get_id()) {
            thread.join();
        }
    }

    void quit(std::function<void()> done = {}, muzaiten::native::EventLoop *ownerLoop = nullptr,
              muzaiten::native::AliveToken ownerAlive = {})
    {
        bool alreadyFinished = false;
        bool shouldQuit = false;
        {
            std::scoped_lock lock(mutex);
            alreadyFinished = finished;
            if (!alreadyFinished && done) onFinished.push_back(std::move(done));
            if (!stopping && !finished) {
                stopping = true;
                shouldQuit = true;
            }
        }
        if (alreadyFinished) {
            if (thread.joinable() && std::this_thread::get_id() != thread.get_id()) {
                thread.join();
            }
            if (done && ownerLoop != nullptr) {
                muzaiten::native::postGuarded(*ownerLoop, ownerAlive, std::move(done));
            }
            return;
        }
        if (shouldQuit) {
            loop.quit();
        }
    }
};

AppCore::AppCore(StoreGeneration generation, PlaybackBackend *backend,
    const muzaiten::domain::HistoryPath *selected, bool demo)
    : m_loop(&muzaiten::native::EventLoop::requireCurrent()), m_stores(std::move(generation)), m_demo(demo)
{
    const auto *scanner = selected ? &selected->corePath() : nullptr;
    try {
        m_profileLease = std::make_unique<LegacySource::ProfileLease>(m_stores, true);
    } catch (const StoreGeneration::Refusal &failure) {
        StartupStorage::fail("profile", failure.path, failure.what());
    }
    StartupTiming::mark("profile_lease_ready");
    std::unique_ptr<FeatureStore> inspectedFeatures;
    const auto health = StartupStorage::inspect(m_stores, !scanner, &inspectedFeatures);
    if (!health.ok()) throw StartupStorage::Failure(health);
    if (selected)
        m_selectedHistory = std::make_shared<muzaiten::domain::HistoryPath>(*selected);
    initializeScrobbleDelivery();
    StartupTiming::mark("delivery_store_open");
    for (const auto &issue : health.issues) {
        m_storageWarnings.push_back(std::format("{}: {} ({})", issue.store, issue.error, issue.path));
    }
    // Open independent SQLite stores concurrently so WAL frame syncs coalesce
    // into a shared filesystem barrier instead of serializing across stores.
    const std::string statePathStd = m_stores.settings(false).path();
    const std::string playlistPathStd = playlistDatabasePath();
    const std::string historyPathStd = listenHistoryPath();

    std::unique_ptr<PlaylistDatabase> openedPlaylistDb;
    bool playlistOpenOk = true;
    SettingsStore::PreparedOpen preparedState;
    std::unique_ptr<ListenHistoryStore> openedHistory;

    std::jthread playlistWorker;
    std::jthread stateWorker;
    std::jthread historyWorker;
    if (!scanner) {
        openedPlaylistDb = std::make_unique<PlaylistDatabase>("playlists-" + muzaiten::native::randomUuidV4());
        playlistWorker = std::jthread([db = openedPlaylistDb.get(), &playlistPathStd, &playlistOpenOk]() {
            playlistOpenOk = db->open(playlistPathStd);
        });
    } else {
        openedPlaylistDb = std::make_unique<PlaylistDatabase>("playlists-" + muzaiten::native::randomUuidV4());
    }
    stateWorker = std::jthread([&statePathStd, &preparedState]() {
        preparedState = SettingsStore::openStorage(statePathStd);
    });
    if (!selected) {
        historyWorker = std::jthread([&historyPathStd, &openedHistory]() {
            openedHistory = std::make_unique<ListenHistoryStore>(historyPathStd);
        });
    }
    const auto joinStoreWorkers = [&]() {
        if (playlistWorker.joinable()) playlistWorker.join();
        if (stateWorker.joinable()) stateWorker.join();
        if (historyWorker.joinable()) historyWorker.join();
    };

    m_database = std::make_unique<Database>("main-" + muzaiten::native::randomUuidV4());
    if (!m_database->open(databasePath(), /*ensureWalFrame=*/true)) {
        joinStoreWorkers();
        StartupStorage::fail("library", databasePath(), m_database->lastError());
    }
    StartupTiming::mark("library_open");
    if (m_selectedHistory) {
        m_database->setRejectContentGroupPinWrites(true);
    }
    m_walCheckpointer = std::make_unique<WalCheckpointer>();
    m_radioBatchSize = std::clamp(
        parseIntOr(m_database->setting("radio.batchSize", std::to_string(kDefaultRadioBatchSize)), kDefaultRadioBatchSize),
        1, 100);
    m_radioRefillThreshold = std::clamp(
        parseIntOr(m_database->setting("radio.refillThreshold",
                                       std::to_string(kDefaultRadioRefillThreshold)), kDefaultRadioRefillThreshold),
        0, 100);

    if (playlistWorker.joinable()) playlistWorker.join();
    m_playlistDb = std::move(openedPlaylistDb);
    if (!scanner && !playlistOpenOk) {
        joinStoreWorkers();
        StartupStorage::fail("playlists", playlistPathStd, m_playlistDb->lastError());
    }

    if (stateWorker.joinable()) stateWorker.join();
    m_state = std::make_unique<SettingsStore>(std::move(preparedState));
    if (!m_state->isOpen()) {
        joinStoreWorkers();
        StartupStorage::fail("state", statePathStd, m_state->lastError());
    }
    StartupTiming::mark("settings_open");
    {
        const std::string excludedKey = "scan.excludedDirectories";
        const std::string persistedExcluded = m_state->setting(excludedKey);
        static const std::string kMissingSentinel(1, '\0');
        const std::string currentExcluded = m_database->setting(excludedKey, kMissingSentinel);
        if (persistedExcluded.empty()) {
            if (currentExcluded != kMissingSentinel) {
                m_database->removeSetting(excludedKey);
            }
        } else if (currentExcluded != persistedExcluded) {
            m_database->setSetting(excludedKey, persistedExcluded);
        }
    }
    m_state->mirror()->writeFailed.connect(m_alive.token(),
            [this](std::uint64_t, const std::string &error) {
                notice(std::format("Settings write failed: {}", error), 15000);
            });
    m_database->settingsMirror()->writeFailed.connect(m_alive.token(),
            [this](std::uint64_t, const std::string &error) {
                notice(std::format("Library settings write failed: {}", error), 15000);
            });
    if (!selected) {
        if (historyWorker.joinable()) historyWorker.join();
        m_listenHistory = std::move(openedHistory);
        if (!m_listenHistory || !m_listenHistory->isOpen())
            StartupStorage::fail("history", historyPathStd,
                                 m_listenHistory ? m_listenHistory->lastError() : std::string("History store unavailable"));
        m_historyWriter = new HistoryWriter(legacyHistoryFile(),
            m_deliveryPath.legacyBridge ? m_deliveryPath.file : StoreFile{});
        m_nativeConns.push_back(m_historyWriter->writeFailed.connectScoped(m_alive.token(),
            [this](std::uint64_t, const std::string &error) {
                notice(std::format("Listening history write failed: {}", error), 15000);
            }));
    }
    // Rating, volume, queue, radio pick and play-event writes commit on this
    // thread; checkpointing their WALs here would stall the interactive write
    // that happens to cross the threshold. The scan writer's own library
    // connection keeps its automatic checkpoints.
    if (m_walCheckpointer->watch(m_stores.library(false))) m_database->disableAutoCheckpoint();
    if (m_walCheckpointer->watch(m_stores.settings(false))) m_state->disableAutoCheckpoint();
    if (m_listenHistory && m_walCheckpointer->watch(legacyHistoryFile())) m_listenHistory->disableAutoCheckpoint();
    AppPaths::writeDefaultConfigIfMissing(m_stores.runtimeProfile());
    m_radioProfileStore.load(m_database->setting("radio.scoringWeights"));

    m_features = inspectedFeatures ? std::move(inspectedFeatures) : std::make_unique<FeatureStore>(featuresPath());
    if (pathExists(featuresPath()) && !m_features->isOpen()) {
        m_storageWarnings.push_back(std::format("Analysis features unavailable: {}", featuresPath()));
    }
    // Legacy startup can add the writer's indexes. A selected generation
    // opens the retained analysis store for reading.
    if (!m_selectedHistory && m_features->schemaVersion() == FeatureStore::maximumSchemaVersion
        && !m_features->missingIndexes().empty()) {
        m_loop->scheduleAfter(std::chrono::milliseconds(kFeatureIndexMaintenanceDelayMs),
            [this, alive = m_alive.token()] { if (alive) maintainFeatureIndexes(); });
    }
    StartupTiming::mark("operational_stores_open");
    if (!selected) StartupTiming::mark("storage_ready");
    const auto gstInitPolicy = isHeadlessRuntime()
        ? GStreamerPlaybackBackend::InitPolicy::Lazy
        : GStreamerPlaybackBackend::InitPolicy::Eager;
    m_player = new PlayerCore(backend != nullptr ? backend : new GStreamerPlaybackBackend(gstInitPolicy));
    m_playback = m_player->backend();
    // Every direct open asks which card the profile's identity names now. The
    // resolver lives as long as playback does, window or not.
    if (backend == nullptr) {
        m_directDevices = new DirectDeviceResolver();
        m_playback->setDirectDeviceCheck([this](const std::string &stableId, const std::string &savedDevice) {
            const AudioDeviceControl::DirectTarget target = m_directDevices->resolve(stableId, savedDevice);
            PlaybackBackend::DirectDevice device;
            device.available = target.status != AudioDeviceControl::DirectTarget::Status::Unavailable
                && !target.hwPath.empty();
            device.hwPath = target.hwPath;
            device.label = target.status == AudioDeviceControl::DirectTarget::Status::Resolved
                ? target.description : std::string();
            return device;
        });
        m_nativeConns.push_back(m_directDevices->cardsChanged.connectScoped(
            m_playback->aliveToken(), [this] { if (m_playback) m_playback->retryDirectDevice(); }));
    }
    m_nativeConns.push_back(m_playback->sharedEndpointChosenExternally.connectScoped(
        m_alive.token(), [this](const std::string &name, const std::string &label) {
            saveAdoptedSharedEndpoint(name, label);
        }));
    // Apply the saved output before anything can start playback (IPC, MPRIS,
    // a tray start): the window may not exist yet, or ever. The window loads
    // the same profile and finds nothing to change.
    {
        PlaybackProfile profile = playbackProfileFromJson(
            m_database->setting("playback.profile"));
        applyReplayGainSettings(profile, m_database->setting("playback.replayGainMode"),
                                m_database->setting("playback.replayGainPreampDb"));
        if (m_directDevices != nullptr && profile.mode == "bit-perfect" && !profile.deviceId.empty()) {
            const AudioDeviceControl::DirectTarget target = m_directDevices->resolve(profile.deviceId, profile.device);
            if (target.status == AudioDeviceControl::DirectTarget::Status::Resolved) {
                profile.device = target.hwPath;
            }
        }
        m_activePlaybackProfile = profile;
        m_playback->setProfile(profile);
    }
    m_output = new OutputController(m_player, m_playback, m_directDevices);
    m_output->setProfileSaver([this](const PlaybackProfile &profile, std::string *error) {
        const bool saved = saveActivePlaybackProfile(profile);
        if (error != nullptr) *error = playbackProfileSaveError();
        return saved;
    });
    m_output->initializeProfile(m_activePlaybackProfile);
    m_nativeConns.push_back(m_output->profileChanged.connectScoped(m_alive.token(), [this](const PlaybackProfile &profile) {
        m_activePlaybackProfile = profile;
    }));
    m_nativeConns.push_back(m_output->notice.connectScoped(m_alive.token(), [this](const std::string &msg, int ms) {
        notice(msg, ms);
    }));
    m_nativeConns.push_back(m_output->playbackResumed.connectScoped(m_alive.token(),
        [this](const Track &track, std::int64_t elapsedMs, bool playing) { resumeScrobblers(track, elapsedMs, playing); }));
    m_player->setPlaybackStartPlanner([this](const Track &track) {
        return m_output->playbackStartPlan(track);
    });
    m_player->setPathResolver([this, coreMode = bool(scanner)](const Track &track) -> std::string {
        if (coreMode) {
            return m_queueSession->corePlaybackPath(track);
        }
        if (track.path.empty() || (track.localFile && track.sampleRateHz <= 0 && track.channels <= 0)) {
            return {};
        }
        const std::vector<LinkRoot> roots = track.localFile ? std::vector<LinkRoot>{} : m_database->linkRoots();
        const PathResolver resolver(roots);
        const auto answer = m_playbackStorage.resolve(resolver, track.path, PathUse::Read);
        if (answer) return answer->preferredPath;
        // Not known to be missing. Opening it waits without holding up the player.
        return resolver.candidates(track.path, PathUse::Read).front();
    });
    if (scanner) {
        m_player->setTrackGuard(admittedCoreTrack);
    }
    m_player->setRandomTrackProvider([this](int count, const std::unordered_set<std::string> &excludePaths) {
        return radioSources().randomTracks(count, excludePaths);
    });

    m_queueSession = new QueueSession(*m_player, *m_database, *m_playlistDb, *m_state, !scanner);
    m_nativeConns.push_back(m_player->recommendationsAdded.connectScoped(
        m_alive.token(), [this](const std::vector<std::string> &ids) {
            if (m_queueSession) m_queueSession->markGenerated(ids);
        }));
    m_nativeConns.push_back(m_queueSession->autoplayRunChanged.connectScoped(
        m_alive.token(), [this] { dynamicQueueStateChanged(); }));
    m_nativeConns.push_back(m_player->playNextAdded.connectScoped(m_alive.token(), [this](const std::vector<std::string> &ids) {
        const std::vector<std::string> qIds = ids;
        if (m_queueSession->hasObservedLink()) m_queueSession->markDetours(qIds);
        if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == "finite") {
            for (const std::string &id : qIds) {
                if (!id.empty()) m_dynamicQueueContinuation->playNextDetours.insert(id);
            }
        }
    }));
    m_queueAutoplay = m_state != nullptr
        && m_state->setting("queue.autoplay", "0") == "1";
    if (m_state != nullptr) {
        const std::string storedSource = m_state->setting("queue.autoplay.source", "auto");
        m_queueAutoplaySourcePref = normalizeAutoplaySourcePreference(storedSource).value_or("auto");
    }
    loadExtensionMetadataCache();
    m_queueSession->setServiceRoutingProvider([this] { return serviceRouting(); });
    m_queueSession->setExtensionTrackHydrator(
        [this](std::vector<Track> &tracks) { hydrateExtensionTracks(tracks); },
        [this]() { scheduleExtensionQueueBackfill(); });
    m_nativeConns.push_back(m_queueSession->failed.connectScoped(
        m_alive.token(), [this](const std::string &error) { notice(error, 10000); }));
    m_playbackStateKeeper = new PlaybackStateKeeper(*m_player, *m_playback, *m_database,
                                                   *m_state, *m_queueSession);
    m_nativeConns.push_back(m_playbackStateKeeper->resumeScrobblers.connectScoped(
        m_alive.token(), [this](const Track &track, std::int64_t elapsedMs, bool playing) { resumeScrobblers(track, elapsedMs, playing); }));
    m_nativeConns.push_back(m_playbackStateKeeper->failed.connectScoped(m_alive.token(), [this](const std::string &error) {
        notice(std::format("Playback state save failed: {}", error), 15000);
    }));
    m_nativeConns.push_back(m_output->playbackResumed.connectScoped(m_alive.token(),
        [this](const Track &, std::int64_t, bool) { m_playbackStateKeeper->schedule(true); }));
    std::unique_ptr<ScanStore> scanStore;
    if (scanner) {
        auto core = std::make_unique<CoreScanStore>(*scanner, *m_database);
        m_coreScanStore = core.get();
        scanStore = std::move(core);
    } else {
        scanStore = std::make_unique<LegacyScanStore>(m_stores.library(false), *m_database, m_stores.playlists(false));
    }
    m_scanService = new ScanService(std::move(scanStore), *m_state);
    m_importService = new ImportService(m_stores.library(false), scanner ? StoreFile{} : m_stores.playlists(false),
        scanner != nullptr);
    m_ratingSyncService = new RatingSyncService(m_stores.library(false), *m_database, *m_player, scanner != nullptr);
    if (m_coreScanStore) {
        m_coreScanStore->setRootAvailableCallback([this] {
            if (m_ratingSyncService) m_ratingSyncService->startCoreRatingWorker();
            scheduleLegacyIdentityReconciliation();
        });
        m_nativeConns.push_back(m_scanService->finished.connectScoped(m_alive.token(), [this](const ScanOutcome &outcome) {
            if (outcome.error.empty() && !outcome.canceled) {
                if (outcome.background && outcome.indexed > 0 && m_ratingSyncService)
                    m_ratingSyncService->startCoreRatingWorker();
                scheduleLegacyIdentityReconciliation();
            }
        }));
    }
    m_analysisService = new AnalysisService(m_stores.library(false), m_stores.settings(false), featuresPath());
    m_nativeConns.push_back(m_scanService->busyChanged.connectScoped(m_alive.token(), [this](bool busy) {
        if (!busy) {
            m_activeScanState = {};
            m_fillSessionInitialPending = 0;
        }
        updateRecoveryBulkActivity();
    }));
    m_nativeConns.push_back(m_scanService->progress.connectScoped(m_alive.token(), [this](const ScanProgress &value) {
        m_activeScanState = {true, value.enumerated, value.total, value.processed, value.remaining, value.phase, value.background};
        if (!value.background) {
            m_fillSessionInitialPending = 0;
        } else if (value.phase == "filling") {
            const std::int64_t liveRemaining = m_scanService != nullptr
                ? std::max<std::int64_t>(value.remaining, m_scanService->pendingFillCount())
                : value.remaining;
            m_fillSessionInitialPending = std::max(m_fillSessionInitialPending, liveRemaining);
        }
    }));
    m_nativeConns.push_back(m_scanService->finished.connectScoped(m_alive.token(), [this](const ScanOutcome &outcome) {
        m_activeScanState = {};
        if (!outcome.background) m_fillSessionInitialPending = 0;
    }));
    m_nativeConns.push_back(m_scanService->notice.connectScoped(m_alive.token(), [this](const std::string &msg, int ms) { notice(msg, ms); }));
    m_nativeConns.push_back(m_importService->notice.connectScoped(m_alive.token(), [this](const std::string &msg, int ms) { notice(msg, ms); }));
    m_nativeConns.push_back(m_ratingSyncService->notice.connectScoped(m_alive.token(), [this](const std::string &msg, int ms) { notice(msg, ms); }));
    m_nativeConns.push_back(m_analysisService->notice.connectScoped(m_alive.token(), [this](const std::string &msg, int ms) { notice(msg, ms); }));
    ArtworkCodec::setRuntimeWarningHandler([this, loop = m_loop, alive = m_alive.token()](const std::string &message) {
        if (!alive) return;
        muzaiten::native::postGuarded(*loop, alive, [this, message = message]() {
            notice(message, 12000);
        });
    });
    m_nativeConns.push_back(m_scanService->tracksCommitted.connectScoped(m_alive.token(), [this](const std::vector<Track> &tracks) {
        if (m_player) m_player->patchTracksFromMetadata(std::vector<Track>(tracks.cbegin(), tracks.cend()));
    }));
    m_nativeConns.push_back(m_scanService->tracksMarkedMissing.connectScoped(m_alive.token(), [this](const std::vector<std::string> &paths) {
        if (m_player) m_player->markTracksMissing(paths);
    }));
    m_nativeConns.push_back(m_scanService->tracksMarkedPresent.connectScoped(m_alive.token(), [this](const std::vector<std::string> &paths) {
        if (m_player) m_player->markTracksPresent(paths);
    }));
    m_nativeConns.push_back(m_ratingSyncService->ratingEvent.connectScoped(m_alive.token(), [this](const RatingChange &change) {
        recordRatingEvent(change.track, change.hadOldUserRating, change.oldUserRating0To100,
                          change.oldEffectiveRating0To100, change.newRating0To100, change.sourceSurface, change.annotation);
    }));
    m_nativeConns.push_back(m_ratingSyncService->queueChanged.connectScoped(m_alive.token(), [this] {
        m_queueSession->scheduleQueueStateSave(); m_playbackStateKeeper->schedule();
    }));
    m_nativeConns.push_back(m_analysisService->statusChanged.connectScoped(m_alive.token(), [this](const AnalysisStatus &status) {
        m_analysisRunning = status.running;
    }));
    auto extensionPaths = ExtensionHost::defaultPaths(m_stores.profile().root.empty() ? m_stores.profile() : m_stores.runtimeProfile());
    const std::string releaseData = AppPaths::dataDir(m_stores.profile(), false);
    if (!releaseData.empty()) extensionPaths.managedRoot = joinPath(releaseData, "managed-extensions");
    m_extensions = new ExtensionHost(std::move(extensionPaths), *m_state, ExtensionHost::Timing{},
                                     nullptr, ExtensionHost::ApprovalStart::AfterRecovery);
    StartupTiming::mark("extension_host_constructed");
    for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
        if (it->first.starts_with("ext-owner|0|"))
            m_extensions->notePublicTrackMetadata(it->first, it->second.title, it->second.durationMs);
    }
    m_nativeConns.push_back(m_extensions->serviceRoutingChanged.connectScoped(m_alive.token(),
        [this, lastRouting = m_extensions->serviceRouting()](const auto &routing) mutable {
            if (m_shutdownStarted || !m_player) return;
            const auto next = routing ? routing : ServiceRoutingTable::empty();
            if (lastRouting && *lastRouting == *next) return;
            const bool wasChecking = lastRouting && lastRouting->checkingFingerprints();
            lastRouting = next;
            if (m_queueSession) m_queueSession->serviceRoutingChanged();
            m_player->serviceRoutingChanged(wasChecking && !next->checkingFingerprints());
            if (next->observationOwnersReady()) {
                rehydrateLiveQueueExtensionTracks(next);
            }
            if (!m_player->queue().empty()
                || m_queueAutoplaySourcePref.starts_with("extension:")) {
                dynamicQueueStateChanged();
                if (!m_player->queue().empty()) maybeTopUpDynamicQueue(m_player->queueIndex());
            }
        }));
    m_nativeConns.push_back(m_player->trackStartBlocked.connectScoped(m_alive.token(), [this](const std::string &message) {
        notice(message, 8000);
    }));
    m_nativeConns.push_back(m_extensions->extensionsChanged.connectScoped(m_alive.token(), [this]() {
        if (!m_shutdownStarted) {
            scheduleExtensionQueueBackfill();
            dynamicQueueStateChanged();
        }
    }));
    auto &settings = scrobbleSettings();
    ScrobbleSessions::RetainedSettings retained;
    if (m_deliveryPath.legacyBridge) retained = [this](const std::string &key) {
        return m_selectedHistory ? mapValue(m_retainedScrobbles, key)
                                 : m_database->setting(key);
    };
    m_scrobbleSessions = std::make_unique<ScrobbleSessions>(settings, scrobbleSecrets(),
        (m_operationalScrobbles ? m_scrobbleSettingsPath : databasePath()), std::move(retained));
    m_scrobbleSessions->sweepRetired();
    const auto vaultChanged = [this] {
        const bool unlocked = scrobbleSecrets().vaultState().unlocked;
        if (m_scrobbleVaultUnlocked != unlocked) {
            m_scrobbleVaultUnlocked = unlocked;
            if (!unlocked && m_lastFmAuthPermit && m_lastFmAuthBackend == ExtensionSecretBackend::Passphrase) {
                cancelLastFmAuthentication();
                lastFmAuthenticationFailed("The passphrase vault was locked.");
            }
            const auto destinations = scrobbleDestinations();
            for (const auto &item : destinations.items)
                if (m_scrobbleSessions->status(item.id).backend == ExtensionSecretBackend::Passphrase)
                    retryScrobbleCredential(item.id);
            if (unlocked) m_scrobbleSessions->sweepRetired();
        }
        scrobbleCredentialsChanged({});
    };
    if (m_bridgeSecrets) m_bridgeSecrets->vaultChanged = vaultChanged;
    else m_nativeConns.push_back(m_extensions->secretVaultChanged.connectScoped(m_alive.token(), vaultChanged));
    m_player->setMediaResolver(&m_extensions->resolver());
    m_extensions->bindPlaybackArtwork(*m_player);
    m_nativeConns.push_back(m_playback->playbackFingerprintReady.connectScoped(
        m_alive.token(), [this](const std::string &mediaUri, std::uint32_t alg, std::uint64_t durMs, const std::string &raw) {
            const auto *bytes = reinterpret_cast<const std::uint8_t *>(raw.data());
            admitPlaybackFingerprintEvidence(mediaUri, alg, durMs, std::vector<std::uint8_t>(bytes, bytes + raw.size()));
        }));
    m_extensions->setQueueBridge({
        .currentQueue = [this]() {
            if (!m_player) return std::vector<Track>{};
            const auto &q = m_player->queue();
            return std::vector<Track>(q.begin(), q.end());
        },
        .beginEnqueue = [this](bool playNext) { return m_queueSession->beginExtensionEnqueue(playNext); },
    });
    m_nativeConns.push_back(m_player->playbackSessionEvent.connectScoped(
        m_alive.token(), [this](const PlaybackSessionEvent &event) {
            if (m_extensions) m_extensions->recordSessionEvent(event);
        }));
    m_nativeConns.push_back(m_extensions->notice.connectScoped(m_alive.token(), [this](const std::string &message, int timeoutMs) {
        notice(message, timeoutMs);
    }));
    m_nativeConns.push_back(m_extensions->actionReady.connectScoped(m_alive.token(), [this](const ActionResult &result) {
        if (m_shutdownStarted) return;
        if (result.kind == "play-now") {
            const auto placement = resolvePlayPlacement(PlayItemClass::Item, PlayIntent::Default,
                                                        result.tracks.size() == 1);
            if (!result.tracks.empty() || placement == QueuePlacement::Replace) {
                if (placement != QueuePlacement::Replace) {
                    if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
                    m_queueSession->setPlaylistMirrorSuppressed(true);
                }
                submitQueueTracks(result.tracks, placement, /*play=*/true);
                if (placement != QueuePlacement::Replace) {
                    m_queueSession->setPlaylistMirrorSuppressed(false);
                }
            }
        } else if (result.kind == "play-next" || result.kind == "enqueue") {
            if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
            m_queueSession->setPlaylistMirrorSuppressed(true);
            if (result.kind == "play-next")
                m_player->playTracksNext(std::vector<Track>(result.tracks.cbegin(), result.tracks.cend()));
            else appendIntendedTracks(result.tracks);
            m_queueSession->setPlaylistMirrorSuppressed(false);
        }
        if (!result.message.empty()) notice(result.message, 7000);
    }));
    m_mpris = new MprisService(false, m_player);
    if (!scanner) m_mpris->setDatabase(m_database.get());

    m_listenTracker = new ListenTracker();
    m_scrobbleThreshold = ListenTracker::loadPolicy(
        scrobbleSettings().setting(ListenTracker::thresholdSettingKey()));
    m_listenTracker->setPolicy(m_scrobbleThreshold);
    if (m_playbackStateKeeper) {
        m_playbackStateKeeper->setListenTracker(m_listenTracker);
    }
    m_nativeConns.push_back(m_listenTracker->listenReached.connectScoped(m_alive.token(), [this](const Track &track, std::int64_t startedAtSecs) {
        if (m_playbackStateKeeper) {
            m_playbackStateKeeper->schedule(true);
        }
        // Only destinations enabled at this moment are owed the listen; one
        // enabled later must not inherit history it never saw.
        const ScrobbleDestinationSet destinations = scrobbleDestinations();
        std::vector<std::string> owed;
        for (const ScrobbleDestination &destination : destinations.items) {
            const std::string destId = destination.id;
            if (destination.enabled && !m_removingScrobblers.contains(destId)) {
                owed.push_back(destId);
            }
        }
        const auto accepted = [this, destinations] {
            if (m_shutdownStarted) return;
            for (const ScrobbleDestination &destination : destinations.items) {
                if (!destination.enabled) continue;
                if (destination.type == ScrobbleDestination::Type::LastFm) {
                    if (m_lastFmScrobbler) m_lastFmScrobbler->post([w = m_lastFmScrobbler]() { w->uploadBacklog(); });
                } else {
                    m_listenBrainzHub->uploadBacklog(destination.id);
                }
            }
        };
        if (m_selectedHistory) recordSelectedListen(track, startedAtSecs, owed, accepted);
        else {
            const std::string sessionId = m_player ? m_player->currentPlaybackSessionId() : std::string{};
            const std::string connectionId = m_player ? m_player->activeSource().connectionId : std::string{};
            std::string extensionId = m_player ? m_player->activeSource().extensionId : std::string{};
            if (extensionId.empty() && track.hasServiceSource()) {
                const auto route = serviceRouting()->routeTrack(track);
                if (route.status == ServiceRouteResult::Status::Routed) extensionId = route.extensionId;
            }
            if (extensionId.empty()) {
                if (const auto ref = MediaRef::fromUri(track.path)) extensionId = ref->extensionId;
            }
            m_historyWriter->recordListen(track, startedAtSecs, owed,
                [this, track, sessionId, connectionId, extensionId, accepted](Async::Result<std::int64_t> result) {
                    if (result.ok()) {
                        if (!extensionId.empty() && !sessionId.empty() && m_extensions) {
                            const std::string listenId = "legacy:" + std::to_string(*result.value);
                            if (m_player) m_player->attachListenId(sessionId, listenId);
                            m_extensions->correlateSessionListen(
                                extensionId, sessionId,
                                listenId,
                                track.localCatalogue ? track.localCatalogue->recording : std::string{},
                                track.queueOccurrenceId,
                                connectionId);
                        }
                        accepted();
                    }
                });
        }
    }));

    m_playEventRecorder = new PlayEventRecorder();
    m_nativeConns.push_back(m_playEventRecorder->playEventReady.connectScoped(m_alive.token(),
            [this](ListenHistoryStore::PlayEvent event) {
                if (!m_selectedHistory) {
                    m_historyWriter->recordPlayEvent(event);
                    return;
                }
                auto track = ListenHistoryStore::trackSnapshot(event.track);
                if (event.track.localCatalogue) track["recording"] = event.track.localCatalogue->recording;
                if (event.track.localFile) track["file"] = event.track.localFile->id;
                muzaiten::native::Json body{
                    {"started_at", event.startedAtSecs},
                    {"ended_at", event.endedAtSecs},
                    {"played_ms", event.playedMs},
                    {"duration_ms", event.durationMs},
                    {"completion", event.completion < 0 ? muzaiten::native::Json(nullptr) : muzaiten::native::Json(event.completion)},
                    {"outcome", event.outcome},
                    {"user_initiated", event.userInitiated},
                    {"source", event.source},
                    {"shuffle_mode", event.shuffleMode},
                    {"previous", event.previousTrackPath},
                    {"previous_recording", event.previousRecording},
                    {"session_id", event.sessionId},
                    {"track", std::move(track)},
                };
                if (recordSelectedHistoryEvent("play-event/1", body)) {
                    const std::string projPath = muzaiten::projections::historyAffinityProjectionPath(*m_selectedHistory);
                    if (const auto delta = muzaiten::projections::HistoryAffinityRegistry::deltaFor(projPath)) {
                        const std::string_view pathUtf8 = event.track.path;
                        const std::string_view fileUtf8 = event.track.localFile
                            ? std::string_view(event.track.localFile->id) : std::string_view{};
                        const std::string_view recUtf8 = event.track.localCatalogue
                            ? (!event.track.localCatalogue->canonicalRecording.empty()
                                  ? std::string_view(event.track.localCatalogue->canonicalRecording)
                                  : std::string_view(event.track.localCatalogue->recording))
                            : std::string_view{};
                        delta->recordPlay(
                            pathUtf8,
                            fileUtf8,
                            recUtf8,
                            event.startedAtSecs,
                            event.outcome == "finished",
                            WeightLearnerData::isEarlySkip(event.outcome, event.playedMs, event.durationMs));
                    }
                }
            }));
    // Seed the recorder with the current shuffle mode and keep it in sync so the
    // value at each track start is stamped into that track's play event.
    m_playEventRecorder->setShuffleMode(shuffleModeToString(m_player->shuffleMode()));
    const auto alive = m_alive.token();
    m_nativeConns.push_back(m_player->shuffleModeChanged.connectScoped(alive, [this](ShuffleMode mode) {
        m_playEventRecorder->setShuffleMode(shuffleModeToString(mode));
        syncRadioShuffleSession();
    }));
    // All three signals come before another song replaces the outgoing one, so a
    // listen that is due is still counted. A song that an extension reports needs
    // it before its session ends, because the listen names that session.
    m_nativeConns.push_back(m_player->sessionTracker()->ending.connectScoped(alive, [this] {
        m_listenTracker->checkListenProgress();
    }));
    m_nativeConns.push_back(m_player->currentIndexChanged.connectScoped(alive, [this](int, bool userInitiated) {
        m_listenTracker->checkListenProgress();
        m_nextStartUserInitiated = userInitiated;
        // currentTrackChanged follows this signal synchronously and advances
        // the radio session's rolling context. Queue the refill check so its
        // worker snapshot includes the track that just became current.
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this]() { maybeTopUpRadioQueue(); });
    }));
    m_nativeConns.push_back(m_player->queueChanged.connectScoped(alive, [this]() {
        if (m_player != nullptr && m_player->radioActive()) {
            ++m_radioQueueRevision;
        }
        reconcileRadioPendingState();
    }));
    m_nativeConns.push_back(m_player->queueReset.connectScoped(alive, [this]() {
        if (m_player != nullptr && m_player->radioActive()) {
            ++m_radioQueueRevision;
        }
        reconcileRadioPendingState();
    }));
    m_nativeConns.push_back(m_player->aboutToNavigateWithoutRejecting.connectScoped(alive, [this]() {
        m_nextTransitionIsNavigation = true;
    }));
    m_nativeConns.push_back(m_player->aboutToInjectLibraryTrack.connectScoped(alive, [this](const Track &track) {
        m_injectedOccurrence = track.queueOccurrenceId;
    }));
    m_nativeConns.push_back(m_player->trackFinished.connectScoped(alive, [this](const Track &track) {
        m_listenTracker->checkListenProgress();
        if (m_playEventRecorder) m_playEventRecorder->trackFinishedNaturally(track);
    }));
    m_nativeConns.push_back(m_player->playbackCleared.connectScoped(alive, [this]() {
        if (m_playEventRecorder) m_playEventRecorder->playbackCleared();
    }));
    m_nativeConns.push_back(m_player->playbackCleared.connectScoped(alive, [this]() {
        m_currentPlayingSource.clear();
    }));
    auto *mainLoop = &muzaiten::native::EventLoop::requireCurrent();
    m_listenBrainzHub = new ListenBrainzHub(mainLoop);

    m_lastFmWorker = std::make_unique<NativeWorkerThread>("mzt-lastfm", mainLoop, alive);
    m_lastFmScrobbler = new LastFmScrobbler(&m_lastFmWorker->loop);

    m_scrobbleBackfillWorker = std::make_unique<NativeWorkerThread>("mzt-backfill", mainLoop, alive);
    m_scrobbleBackfill = new ScrobbleBackfill(&m_scrobbleBackfillWorker->loop);
    if (m_selectedHistory) {
        auto *worker = m_scrobbleBackfill;
        const auto workerAlive = worker->aliveToken();
        m_scrobbleBackfill->selectHistory(m_deliveryPath,
            [this, mainLoop, alive, worker, workerAlive](std::string account, auto rows, auto reply) {
                if (!alive.alive()) return;
                muzaiten::native::postGuarded(*mainLoop, alive,
                    [this, worker, workerAlive, account = std::move(account), rows = std::move(rows),
                     reply = std::move(reply)]() mutable {
                        publishBackfillPage(std::move(account), std::move(rows),
                            [worker, workerAlive, reply = std::move(reply)](int count, std::string error) {
                                if (workerAlive.alive()) {
                                    worker->post([reply, count, error = std::move(error)]() {
                                        reply(count, error);
                                    });
                                }
                            });
                    });
            });
    }
    m_nativeConns.push_back(m_scrobbleBackfill->progress.connectScoped(alive,
            [this, mainLoop, alive](const std::string &source, int processed, int inserted, std::int64_t reachedTs, std::int64_t total) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, source, processed, inserted, reachedTs, total]() {
                    m_backfillStatus.service = source;
                    m_backfillStatus.running = true;
                    m_backfillStatus.processed = processed;
                    m_backfillStatus.inserted = inserted;
                    m_backfillStatus.reachedTs = reachedTs;
                    m_backfillStatus.totalListens = total;
                    // Per-run counters restart on every resume; the cumulative DB
                    // count is what users track across interruptions.
                    m_backfillStatus.storedTotal = m_listenHistory ? m_listenHistory->importedListenCount(source) : 0;
                    if (m_selectedHistory && source == ListenHistoryStore::ListenBrainz) {
                        const auto history = muzaiten::domain::HistoryStore::open(*m_selectedHistory);
                        if (history) m_backfillStatus.storedTotal = static_cast<int>(history->importedListenCount().value_or(0));
                    }
                    muzaiten::native::logInfof("scrobble-backfill[%s]: processed %d, stored %d this run (%d total)",
                          source.c_str(), processed, inserted, m_backfillStatus.storedTotal);
                    backfillStatusChanged();
                });
            }));
    m_nativeConns.push_back(m_scrobbleBackfill->finished.connectScoped(alive,
            [this, mainLoop, alive](const std::string &source, int processed, int inserted, std::int64_t total, const std::string &message) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, source, processed, inserted, total, message]() {
                    m_backfillRunning = false;
                    m_backfillStatus.service = source;
                    m_backfillStatus.running = false;
                    m_backfillStatus.processed = processed;
                    m_backfillStatus.inserted = inserted;
                    m_backfillStatus.totalListens = total;
                    m_backfillStatus.lastMessage = message;
                    muzaiten::native::logInfof("scrobble-backfill[%s]: done: %s (processed %d, stored %d)",
                          source.c_str(), message.c_str(), processed, inserted);
                    backfillStatusChanged();
                    const auto lb = ScrobbleDestinationConfig::listenBrainzId();
                    if (std::exchange(m_backfillResumePending, false)
                        && !m_shutdownStarted && !m_scrobbleSessions->busy(lb)
                        && !m_removingScrobblers.contains(lb)) {
                        maybeAutoResumeListenBrainzBackfill();
                    }
                });
            }));
    m_nativeConns.push_back(m_scrobbleBackfill->failed.connectScoped(alive,
            [this, mainLoop, alive](const std::string &source, const std::string &message) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, source, message]() {
                    m_backfillRunning = false;
                    m_backfillStatus.service = source;
                    m_backfillStatus.running = false;
                    m_backfillStatus.lastMessage = message;
                    muzaiten::native::logWarnf("scrobble-backfill[%s]: failed: %s", source.c_str(), message.c_str());
                    backfillStatusChanged();
                    const auto lb = ScrobbleDestinationConfig::listenBrainzId();
                    if (std::exchange(m_backfillResumePending, false)) {
                        if (!m_shutdownStarted && !m_scrobbleSessions->busy(lb)
                            && !m_removingScrobblers.contains(lb)) {
                            maybeAutoResumeListenBrainzBackfill();
                        }
                        return;
                    }
                    // Transient service trouble (ListenBrainz's deep-history pages
                    // are flaky) heals itself: try again later, exactly like the
                    // startup auto-resume. Explicit cancel is respected because
                    // maybeAutoResume re-checks the canceled flag when it fires.
                    if (source == ListenHistoryStore::ListenBrainz && message != "aborted") {
                        muzaiten::native::logInfof("scrobble-backfill[listenbrainz]: will retry in 10 minutes");
                        m_loop->scheduleAfter(std::chrono::minutes(10),
                            [this, tok = m_alive.token()]() { if (tok) maybeAutoResumeListenBrainzBackfill(); });
                    }
                });
            }));

    m_ipc = new IpcServer();
    {
        IpcServer::ClientLimits limits = m_ipc->limits();
        limits.maxRequestBytes = 512 * 1024;
        limits.maxOutboundBytes = 4 * 1024 * 1024;
        limits.maxReadyReplyBytes = 4 * 1024 * 1024;
        limits.maxPendingDeferredReplies = 128;
        limits.maxDeltaBacklog = 256;
        m_ipc->setLimits(limits);
    }
    m_runtimeIpcV2 = new RuntimeIpcV2(*this);

    setupMprisWiring();
    setupScrobbleWiring();
    m_nativeConns.push_back(m_lastFmScrobbler->authenticationUrlReady.connectScoped(alive,
            [this, mainLoop, alive](std::uint64_t attempt, const std::string &url) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, attempt, url = url]() {
                    if (attempt == m_lastFmAuthAttempt && m_lastFmAuthPermit && scrobbleCurrent(m_lastFmAuthPermit))
                        lastFmAuthenticationUrlReady(url);
                });
            }));
    m_nativeConns.push_back(m_lastFmScrobbler->authenticationFailed.connectScoped(alive,
            [this, mainLoop, alive](std::uint64_t attempt, const std::string &message) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, attempt, message = message]() {
                    if (attempt == m_lastFmAuthAttempt && m_lastFmAuthPermit && scrobbleCurrent(m_lastFmAuthPermit)) {
                        m_lastFmAuthPermit.reset();
                        lastFmAuthenticationFailed(message);
                    }
                });
            }));
    m_nativeConns.push_back(m_lastFmScrobbler->authenticationSucceeded.connectScoped(alive,
            [this, mainLoop, alive](std::uint64_t attempt, const std::string &username, const std::string &sessionKey) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, attempt, username, sessionKey]() {
                    if (attempt != m_lastFmAuthAttempt || !m_lastFmAuthPermit || !scrobbleCurrent(m_lastFmAuthPermit)) return;
                    const auto id = ScrobbleDestinationConfig::lastFmId();
                    const std::string idQ = id;
                    const std::string userQ = username;
                    m_scrobbleSessions->store(id, m_lastFmAuthBackend, ScrobbleSessions::secret(sessionKey),
                        [this, id, idQ, username, userQ, attempt](ScrobbleSessions::Result result) {
                        if (attempt != m_lastFmAuthAttempt) return;
                        m_lastFmAuthPermit.reset();
                        if (result != ScrobbleSessions::Result::Ok) {
                            const std::string message = "Could not save the Last.fm session. Check its credential storage.";
                            lastFmAuthenticationFailed(message);
                            // The request that opened the browser has already been answered.
                            notice(message, 7000);
                            scrobbleCredentialsChanged(idQ);
                            return;
                        }
                        scrobbleSettings().setSetting("lastfm.username", username);
                        auto destinations = scrobbleDestinations();
                        destinations.setEnabled(id, true);
                        invalidateScrobbleDestination(idQ);
                        if (m_configuredScrobblers.find(id) && m_configuredScrobblers.find(id)->enabled)
                            configureScrobbleDestination(*m_configuredScrobblers.find(id));
                        else setScrobbleDestinations(destinations);
                        scrobbleCredentialsChanged(idQ);
                        lastFmAuthenticationSucceeded(userQ);
                    }, m_lastFmAuthPermit, username);
                });
            }));
    m_nativeConns.push_back(m_lastFmScrobbler->disabledAfterFailures.connectScoped(alive,
            [this, mainLoop, alive](const std::string &message) {
                muzaiten::native::postGuarded(*mainLoop, alive, [this, message = message]() {
                    const auto id = ScrobbleDestinationConfig::lastFmId();
                    auto destinations = scrobbleDestinations();
                    destinations.setEnabled(id, false);
                    setScrobbleDestinations(destinations);
                    notice(message, 10000);
                    scrobbleDestinationDisabled(id, message);
                });
            }));
    m_nativeConns.push_back(m_listenBrainzHub->disabledAfterFailures.connectScoped(alive,
            [this](const std::string &destination, const std::string &message) {
                auto destinations = scrobbleDestinations();
                destinations.setEnabled(destination, false);
                setScrobbleDestinations(destinations);
                const std::string msgQ = message;
                notice(msgQ, 10000);
                scrobbleDestinationDisabled(destination, msgQ);
            }));
    if (!selected) {
        m_extensions->startReportStorage();
        sweepOrphanScrobbleTokens();
        StartupTiming::mark("recovery_ready");
        reconfigureScrobblers();
        restoreQueueSession();
    }
    updateMprisCapabilities();
    if (!selected && !publishExternalControls() && isHeadlessRuntime()) {
        StartupStorage::fail("ipc",
                             IpcSocket::serverPath(m_ipcStateDir),
                             m_ipc ? m_ipc->lastError() : "IPC socket unavailable");
    }

    // Eagerly resume an interrupted ListenBrainz backfill, but not immediately:
    // give startup I/O (library/db opens, scan resume, tray/mpris wiring) a
    // window to settle first so the import doesn't compete with it for disk
    // and CPU right as the app comes up.
    if (!selected) {
        m_loop->scheduleAfter(std::chrono::seconds(20),
            [this, tok = m_alive.token()] { if (tok) maybeAutoResumeListenBrainzBackfill(); });
    }
}

void AppCore::restoreQueueSession()
{
    if (m_catalogueOwner) {
        const auto roots = m_database->scanRoots();
        m_queueSession->setCoreSourceDirectories(std::vector<ScanRoot>(roots.begin(), roots.end()));
    }
    StartupTiming::mark("queue_restore_start");
    const bool loaded = m_queueSession->loadQueueState();
    // Volume and modes are settings of their own. Without them the next song
    // would start at full volume.
    restorePlaybackModes();
    if (!loaded) return;
    if (m_player->queueIndex() >= 0) {
        m_player->presentTrack(m_player->queue()[static_cast<std::size_t>(m_player->queueIndex())]);
        m_player->armBootPrefetchForRestoredCurrent();
    }
    if (!m_demo) {
        restoreSavedPlayback();
        maybeRestoreRadioSession();
    }
    StartupTiming::mark("queue_restored");
}

AppCore::~AppCore()
{
    ArtworkCodec::setRuntimeWarningHandler({});
    completeShutdownReplies(false);
    invalidateAllScrobbleUploadPermits();
    m_alive.invalidate();
    if (m_radioStartTimer) m_radioStartTimer->stop();
    m_pendingRadioStart.reset();
    m_mprisConns.clear();
    m_nativeConns.clear();
    m_portableDisconnectConn.disconnect();
    if (m_legacyIdentityCancel) m_legacyIdentityCancel->store(true, std::memory_order_release);
    if (m_legacyIdentityWorker.joinable()) m_legacyIdentityWorker.join();
    if (m_featuresMaintenanceCancel) m_featuresMaintenanceCancel->store(true, std::memory_order_release);
    if (m_featuresMaintenanceWorker.joinable()) m_featuresMaintenanceWorker.join();
    m_radioWorkStop->store(true, std::memory_order_release);
    m_radioWorkers.clear();
    m_recoveryFolder.reset();
    delete m_runtimeIpcV2;
    m_runtimeIpcV2 = nullptr;
    delete m_ipc;
    m_ipc = nullptr;
    delete m_mpris;
    m_mpris = nullptr;
    delete m_analysisService;
    m_analysisService = nullptr;
    delete m_ratingSyncService;
    m_ratingSyncService = nullptr;
    delete m_importService;
    m_importService = nullptr;
    delete m_scanService;
    m_scanService = nullptr;
    if (m_playbackStateKeeper) m_playbackStateKeeper->setListenTracker(nullptr);
    delete m_playbackStateKeeper;
    m_playbackStateKeeper = nullptr;
    delete m_queueSession;
    m_queueSession = nullptr;
    delete m_output;
    m_output = nullptr;
    delete m_directDevices;
    m_directDevices = nullptr;
    m_playback = nullptr;
    delete m_player;
    m_player = nullptr;
    for (auto *worker : {m_lastFmWorker.get(), m_scrobbleBackfillWorker.get()}) {
        if (!worker) continue;
        worker->quit();
        if (worker->thread.joinable()) worker->thread.join();
    }
    delete m_lastFmScrobbler;
    m_lastFmScrobbler = nullptr;
    m_lastFmWorker.reset();
    delete m_scrobbleBackfill;
    m_scrobbleBackfill = nullptr;
    m_scrobbleBackfillWorker.reset();
    delete m_listenBrainzHub;
    m_listenBrainzHub = nullptr;
    delete m_listenTracker;
    m_listenTracker = nullptr;
    delete m_playEventRecorder;
    m_playEventRecorder = nullptr;
    delete m_historyWriter;
    m_historyWriter = nullptr;
    m_scrobbleSessions.reset();
    delete m_extensions;
    m_extensions = nullptr;
}

void AppCore::setFrontendAvailable(bool available)
{
    if (available) ++m_frontendShowGeneration;
    m_output->setFrontendAvailable(available);
}

void AppCore::beginShutdown(std::function<void(bool)> done, std::chrono::milliseconds budget)
{
    if (m_shutdownStarted) return;
    m_shutdownStarted = true;
    const std::string markerPath = envVar("MUZAITEN_TEST_QUEUE_REFRESH_MARKER");
    if (!markerPath.empty() && m_queueSession->scheduleCoreSnapshotRefresh()) {
        const int fd = ::open(markerPath.data(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            (void)::write(fd, "posted\n", 7);
            ::close(fd);
        }
    }
    m_queueSession->stopRefreshing();
    m_backfillResumePending = false;
    if (m_recoveryFolder) m_recoveryFolder->stop();
    invalidateAllScrobbleUploadPermits();
    m_scrobbleSessions->invalidateAll();
    if (m_bridgeSecrets) m_bridgeSecrets->stop();
    m_quitting = true;
    m_legacyIdentityReconcilePending = false;
    if (m_legacyIdentityCancel) m_legacyIdentityCancel->store(true, std::memory_order_release);
    if (m_legacyIdentityRequest) m_legacyIdentityRequest->cancel();
    if (m_featuresMaintenanceCancel) m_featuresMaintenanceCancel->store(true, std::memory_order_release);
    if (m_adHocAdmissionCancel) m_adHocAdmissionCancel->store(true, std::memory_order_release);
    m_radioWorkStop->store(true, std::memory_order_release);
    ++m_radioRequestId;
    ++m_radioShuffleSyncId;
    discardPendingRadioStart(/*emitEvent=*/false, /*closeStashedCatalogue=*/false, /*pushBacklog=*/true);
    if (m_radioStartTimer) m_radioStartTimer->stop();
    cancelRadioStartPreparation();
    // The time heard ends here, so that what is counted and what is saved agree.
    m_listenTracker->playbackStateChanged(false);
    m_playbackStateKeeper->shutdown();
    saveWaitingListens();
    m_queueSession->saveQueueState();
    saveRadioSessionState();
    saveExtensionMetadataCache(true);
    if (m_extensions) m_extensions->closeCatalogue(m_extensionBackfillOwner);
    m_playEventRecorder->flushSessionEnd();
    m_player->finishPlaybackSession(PlaybackSessionEvent::EndReason::Shutdown);
    m_player->setMediaResolver(nullptr);
    m_output->shutdown();

    struct Drain {
        int pending = 1;
        bool clean = true;
        std::function<void(bool)> done;
    };
    const auto drain = std::make_shared<Drain>();
    drain->done = std::move(done);
    m_mpris->unregisterService();
    m_mprisConns.clear();
    const auto arrived = [this, drain] {
        if (--drain->pending != 0) return;
        // Every producer is stopped before the store barriers are posted.
        const auto flushStores = [this, drain] {
            // Flush Core queue before settings mirrors so any final queue.ephemeral
            // or queue.observed writes performed by flushCoreQueue land in state.sqlite too.
            m_queueSession->flushCoreQueue([this, drain](bool coreOk) {
                drain->clean = drain->clean && coreOk;
                const auto pending = std::make_shared<int>(m_operationalScrobbles ? 3 : 2);
                const auto stored = [this, drain, pending](bool ok) {
                    drain->clean = drain->clean && ok;
                    if (--*pending != 0) return;
                    const auto workers = std::make_shared<int>(2 + int(bool(m_historyWriter)) + int(bool(m_operationalScrobbles)));
                    const auto retired = [this, drain, workers] {
                        if (--*workers != 0) return;
                        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [drain] { if (drain->done) drain->done(drain->clean); });
                    };
                    drain->clean = drain->clean && !m_historyStorageFailed;
                    const auto connectOnce = [alive = m_alive.token()](muzaiten::native::Signal<> &sig, std::function<void()> fn) {
                        auto fired = std::make_shared<bool>(false);
                        sig.connect(alive, [fired, fn = std::move(fn)]() mutable {
                            if (*fired) return;
                            *fired = true;
                            fn();
                        });
                    };
                    if (m_historyWriter) {
                        connectOnce(m_historyWriter->stopped, retired);
                        m_historyWriter->stop();
                    }
                    connectOnce(m_state->mirror()->stopped, retired);
                    connectOnce(m_database->settingsMirror()->stopped, retired);
                    if (m_operationalScrobbles) {
                        const auto mirror = m_operationalScrobbles->settingsMirror();
                        connectOnce(mirror->stopped, retired);
                        mirror->stop();
                    }
                    m_state->mirror()->stop();
                    m_database->settingsMirror()->stop();
                };
                m_state->mirror()->flush(m_alive.token(), stored);
                m_database->settingsMirror()->flush(m_alive.token(), stored);
                if (m_operationalScrobbles) m_operationalScrobbles->settingsMirror()->flush(m_alive.token(), stored);
            });
        };
        if (m_ratingContextInFlight || !m_pendingRatingContextRecords.empty()) {
            m_ratingContextDrained = flushStores;
            pumpRatingContextRecords();
        } else {
            flushStores();
        }
    };

    const auto connectOnceVoid = [alive = m_alive.token()](muzaiten::native::Signal<> &sig, std::function<void()> fn) {
        auto fired = std::make_shared<bool>(false);
        sig.connect(alive, [fired, fn = std::move(fn)]() mutable {
            if (*fired) return;
            *fired = true;
            fn();
        });
    };
    const auto connectOnceBool = [alive = m_alive.token()](muzaiten::native::Signal<bool> &sig, std::function<void(bool)> fn) {
        auto fired = std::make_shared<bool>(false);
        sig.connect(alive, [fired, fn = std::move(fn)](bool value) mutable {
            if (*fired) return;
            *fired = true;
            fn(value);
        });
    };

    ++drain->pending;
    m_walCheckpointer->shutdown(m_alive.token(), arrived);
    if (!m_radioWorkers.empty()) {
        ++drain->pending;
        connectOnceVoid(radioWorkersIdle, arrived);
    }
    ++drain->pending;
    connectOnceVoid(m_scanService->stopped, arrived);
    m_scanService->shutdown();
    if (m_runtimeIpcV2 != nullptr) {
        ++drain->pending;
        m_runtimeIpcV2->beginShutdown(arrived);
    }
    ++drain->pending;
    connectOnceVoid(m_importService->stopped, arrived);
    m_importService->shutdown();
    ++drain->pending;
    connectOnceBool(m_ratingSyncService->stopped, [drain, arrived](bool clean) {
        drain->clean = drain->clean && clean;
        arrived();
    });
    m_ratingSyncService->shutdown();
    if (m_activeFlagSubmits > 0 || !m_queuedFlagBatches.empty()) {
        ++drain->pending;
        m_flagWritesDrained = arrived;
    }
    if (m_legacyIdentityReconciling) {
        ++drain->pending;
        m_legacyIdentityDrained = arrived;
    }
    if (m_featuresMaintenanceRunning) {
        ++drain->pending;
        m_featuresMaintenanceDrained = arrived;
    }
    if (m_activeAdHocAdmissions > 0) {
        ++drain->pending;
        m_adHocAdmissionsDrained = arrived;
    }
    ++drain->pending;
    connectOnceVoid(m_analysisService->stopped, arrived);
    m_analysisService->shutdown();
    ++drain->pending;
    m_extensions->shutdown(budget, [arrived, drain](bool clean) {
        drain->clean = drain->clean && clean;
        arrived();
    }, [this](std::function<void(bool)> stored) {
        if (m_catalogueOwner && !m_selectedSessionStarted) {
            // Correlations are admitted only after the selected stores open.
            stored(true);
        } else if (m_catalogueOwner) {
            m_catalogueOwner->flush(m_alive.token(), [this, stored = std::move(stored)](bool ok) {
                // A native listen acknowledgement can enqueue a paired retry.
                if (m_pendingSelectedListens) m_selectedListensDrained = [stored, ok] { stored(ok); };
                else stored(ok);
            });
        } else if (m_historyWriter) {
            m_historyWriter->flush(m_alive.token(), std::move(stored));
        } else {
            stored(false);
        }
    });
    ++drain->pending;
    m_listenBrainzHub->shutdown(arrived);
    auto *mainLoop = &muzaiten::native::EventLoop::requireCurrent();
    for (auto *worker : {m_lastFmWorker.get(), m_scrobbleBackfillWorker.get()}) {
        if (worker == nullptr) continue;
        ++drain->pending;
        worker->quit(arrived, mainLoop, m_alive.token());
    }
    if (m_featureIndexJob != nullptr && m_featureIndexJob->running) {
        ++drain->pending;
        auto finishedOnce = std::make_shared<bool>(false);
        auto completeIndexDrain = [finishedOnce, arrived] {
            if (std::exchange(*finishedOnce, true)) return;
            arrived();
        };
        m_featureIndexJob->onFinished.push_back(std::move(completeIndexDrain));
        m_featureIndexJob->cancel->store(true, std::memory_order_release);
    }
    arrived();
}

struct AppCore::LegacyIdentityReconcileRun {
    std::uint64_t expectedFrontier = 0;
    std::int64_t at = 0;
    std::vector<std::string> enabledRoots;
    std::vector<muzaiten::domain::LegacyIdentityLinkProof> links;
    std::size_t offset = 0;
    int retriesLeft = 0;
    std::shared_ptr<std::atomic_bool> cancel;
};

void AppCore::scheduleLegacyIdentityReconciliation()
{
    if (m_shutdownStarted || m_quitting || m_libraryRootsUpdateDepth > 0
        || !m_stores.legacyBridge() || !m_catalogueOwner || !m_selectedHistory)
        return;
    if (m_legacyIdentityReconciling) {
        m_legacyIdentityReconcilePending = true;
        return;
    }
    startLegacyIdentityReconciliation();
}

void AppCore::beginLibraryRootsUpdate(std::function<void()> ready)
{
    ++m_libraryRootsUpdateDepth;
    m_libraryRootsUpdating.store(true, std::memory_order_release);
    m_legacyIdentityReconcilePending = false;
    if (m_legacyIdentityCancel) m_legacyIdentityCancel->store(true, std::memory_order_release);
    if (m_legacyIdentityRequest) m_legacyIdentityRequest->cancel();
    if (m_adHocAdmissionCancel) {
        std::exchange(m_adHocAdmissionCancel, std::make_shared<std::atomic_bool>(false))
            ->store(true, std::memory_order_release);
    }
    if (m_catalogueOwner) {
        m_catalogueOwner->flush(m_alive.token(), [ready = std::move(ready)](bool) {
            if (ready) ready();
        });
        return;
    }
    if (ready) ready();
}

void AppCore::endLibraryRootsUpdate(std::optional<std::vector<ScanRoot>> updated)
{
    if (m_libraryRootsUpdateDepth > 0) --m_libraryRootsUpdateDepth;
    m_libraryRootsUpdating.store(m_libraryRootsUpdateDepth > 0, std::memory_order_release);
    if (updated) m_queueSession->setCoreSourceDirectories(*updated);
    if (m_libraryRootsUpdateDepth == 0) scheduleLegacyIdentityReconciliation();
}

void AppCore::startLegacyIdentityReconciliation(int retriesLeft)
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted || m_quitting || m_libraryRootsUpdateDepth > 0
        || !m_stores.legacyBridge() || !m_catalogueOwner || !m_selectedHistory) {
        finishLegacyIdentityReconciliation();
        return;
    }
    m_legacyIdentityIdle.store(false, std::memory_order_release);
    m_legacyIdentityReconciling = true;
    m_legacyIdentityReconcilePending = false;
    updateRecoveryBulkActivity();
    std::vector<std::string> roots;
    const auto enabled = m_database->enabledLibraryRoots();
    roots.reserve(enabled.size());
    std::vector<std::string> rootKeys;
    rootKeys.reserve(static_cast<std::ptrdiff_t>(enabled.size()));
    for (const auto &root : enabled) {
        roots.push_back(root.path);
        rootKeys.push_back(root.path);
    }
    std::ranges::sort(roots);
    const auto dup = std::ranges::unique(roots);
    roots.erase(dup.begin(), dup.end());
    std::ranges::sort(rootKeys);
    rootKeys.erase(std::ranges::unique(rootKeys).begin(), rootKeys.end());

    std::string cleanStamp;
    if (m_state) {
        if (const auto cut = m_catalogueOwner->currentCut()) {
            const auto corePath = m_selectedHistory->corePath();
            cleanStamp = std::format("carried|{}|{}|{}", corePath.generationId().text(), std::to_string(cut->coreFrontier), joinStrings(rootKeys, "\x1f"));
            if (m_state->setting("startup.legacyIdentityCleanStamp") == cleanStamp) {
                finishLegacyIdentityReconciliation();
                return;
            }
        }
    }
    auto cancel = std::make_shared<std::atomic_bool>(false);
    m_legacyIdentityCancel = cancel;
    auto result = std::make_shared<CoreResult<LegacySource::LegacyIdentityReconciliationPlan>>(
        LegacySource::LegacyIdentityReconciliationPlan{});
    auto carried = std::make_shared<std::vector<std::string>>();
    auto corePath = m_selectedHistory->corePath();
    if (m_legacyIdentityWorker.joinable()) m_legacyIdentityWorker.join();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    m_legacyIdentityWorker = std::jthread([this, loop, alive, corePath = std::move(corePath), roots = std::move(roots),
                                           cancel, result, carried, retriesLeft, cleanStamp]() mutable {
        try {
            const std::function<bool()> stopped = [cancel] { return cancel->load(std::memory_order_acquire); };
            // The listener waits for a list that builds now, and this check reads the same disk.
            (void)muzaiten::projections::CatalogueBuildTurn::wait(muzaiten::projections::catalogueProjectionPath(corePath), stopped);
            if (const auto core = CoreStore::open(corePath))
                if (auto rows = core->legacyFilesToCarry(roots, stopped)) *carried = std::move(*rows);
            // Reconciliation follows once every file has its placement.
            if (carried->empty())
                *result = LegacySource::planLegacyIdentityReconciliation(corePath, std::optional(roots), stopped);
        } catch (...) {
            *result = std::unexpected(CoreError{CoreErrorCode::Storage, "Legacy identity reconciliation failed"});
        }
        muzaiten::native::postGuarded(*loop, alive, [this, cancel, result, carried, roots, retriesLeft, cleanStamp] {
            if (m_legacyIdentityWorker.joinable()) m_legacyIdentityWorker.join();
            if (!carried->empty()) {
                carryLegacyFiles(roots, carried, 0, cancel);
                return;
            }
            if (m_shutdownStarted || m_libraryRootsUpdateDepth > 0
                || cancel->load(std::memory_order_acquire) || !m_catalogueOwner
                || !*result || (*result)->links.empty()) {
                if (!m_shutdownStarted && m_libraryRootsUpdateDepth == 0
                    && !cancel->load(std::memory_order_acquire) && *result && (*result)->links.empty()
                    && m_state && !cleanStamp.empty()) {
                    m_state->setSetting("startup.legacyIdentityCleanStamp", cleanStamp);
                }
                finishLegacyIdentityReconciliation();
                return;
            }
            auto run = std::make_shared<LegacyIdentityReconcileRun>();
            run->expectedFrontier = (*result)->frontier;
            run->at = (*result)->at;
            run->enabledRoots = std::move((*result)->enabledRoots);
            run->links = std::move((*result)->links);
            run->retriesLeft = retriesLeft;
            run->cancel = cancel;
            submitLegacyIdentityReconciliationChunk(std::move(run));
        });
    });
}

void AppCore::carryLegacyFiles(std::vector<std::string> roots, std::shared_ptr<const std::vector<std::string>> rows,
    std::size_t first, std::shared_ptr<std::atomic_bool> cancel)
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted || m_libraryRootsUpdateDepth > 0 || !m_catalogueOwner
        || cancel->load(std::memory_order_acquire)) {
        finishLegacyIdentityReconciliation();
        return;
    }
    if (first >= rows->size()) {
        if (m_legacyFilesCarried && m_queueSession) m_queueSession->locateQueueFiles();
        m_legacyIdentityReconcilePending = m_legacyFilesCarried;
        m_legacyFilesCarried = false;
        finishLegacyIdentityReconciliation();
        return;
    }
    const auto last = std::min(first + CarryLegacyFiles::maxBatchSize, rows->size());
    CoreCommand command{muzaiten::native::randomUuidV4(),
        CarryLegacyFiles{roots, {rows->begin() + static_cast<std::ptrdiff_t>(first),
            rows->begin() + static_cast<std::ptrdiff_t>(last)}}, {}};
    auto sent = m_catalogueOwner->submit(m_alive.token(), std::move(command),
        [this, roots, rows, last, cancel](CoreResult<CoreCommandOutcome> outcome) mutable {
            m_legacyIdentityRequest.reset();
            if (!outcome) {
                finishLegacyIdentityReconciliation();
                return;
            }
            m_legacyFilesCarried |= outcome->changed;
            carryLegacyFiles(std::move(roots), std::move(rows), last, std::move(cancel));
        });
    if (!sent) {
        finishLegacyIdentityReconciliation();
        return;
    }
    m_legacyIdentityRequest = std::move(*sent);
}

void AppCore::submitLegacyIdentityReconciliationChunk(std::shared_ptr<LegacyIdentityReconcileRun> run)
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted || m_libraryRootsUpdateDepth > 0 || !m_catalogueOwner
        || run->cancel->load(std::memory_order_acquire)
        || run->offset >= run->links.size()) {
        finishLegacyIdentityReconciliation();
        return;
    }
    std::vector<std::string> currentRoots;
    const auto enabled = m_database->enabledLibraryRoots();
    currentRoots.reserve(static_cast<std::size_t>(enabled.size()));
    for (const auto &root : enabled)
        currentRoots.push_back(root.path);
    std::ranges::sort(currentRoots);
    const auto dup = std::ranges::unique(currentRoots);
    currentRoots.erase(dup.begin(), dup.end());
    if (currentRoots != run->enabledRoots) {
        if (run->retriesLeft > 0 && !m_quitting && m_libraryRootsUpdateDepth == 0) {
            startLegacyIdentityReconciliation(run->retriesLeft - 1);
            return;
        }
        finishLegacyIdentityReconciliation();
        return;
    }
    const auto count = std::min(LegacySource::legacyIdentityReconcileBatchSize,
        run->links.size() - run->offset);
    std::vector<LegacyIdentityLinkProof> chunk;
    chunk.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        chunk.push_back(std::move(run->links[run->offset + i]));
    run->offset += count;
    CoreCommand command{
        muzaiten::native::randomUuidV4(),
        ReconcileLegacyIdentities{
            run->enabledRoots,
            std::move(chunk),
            run->at},
        run->expectedFrontier};
    auto sent = m_catalogueOwner->submit(m_alive.token(), std::move(command),
        [this, run](CoreResult<CoreCommandOutcome> outcome) {
            m_legacyIdentityRequest.reset();
            if (!outcome) {
                if (outcome.error().code == CoreErrorCode::StaleRevision && run->retriesLeft > 0
                    && !m_shutdownStarted && !m_quitting && m_libraryRootsUpdateDepth == 0
                    && !run->cancel->load(std::memory_order_acquire)) {
                    startLegacyIdentityReconciliation(run->retriesLeft - 1);
                    return;
                }
                finishLegacyIdentityReconciliation();
                return;
            }
            if (outcome->acceptedFrontier)
                run->expectedFrontier = *outcome->acceptedFrontier;
            submitLegacyIdentityReconciliationChunk(run);
        });
    if (!sent) {
        finishLegacyIdentityReconciliation();
        return;
    }
    m_legacyIdentityRequest = std::move(*sent);
}

void AppCore::finishLegacyIdentityReconciliation()
{
    m_legacyIdentityRequest.reset();
    m_legacyIdentityReconciling = false;
    if (m_legacyIdentityReconcilePending && !m_shutdownStarted && !m_quitting && m_libraryRootsUpdateDepth == 0) {
        startLegacyIdentityReconciliation();
        return;
    }
    m_legacyIdentityReconcilePending = false;
    m_legacyIdentityIdle.store(true, std::memory_order_release);
    updateRecoveryBulkActivity();
    if (m_legacyIdentityDrained) {
        auto drained = std::move(m_legacyIdentityDrained);
        drained();
    }
}

void AppCore::updateRecoveryBulkActivity()
{
    if (!m_recoveryFolder) return;
    const bool scanBusy = m_scanService && m_scanService->running();
    m_recoveryFolder->setBulkActivity(scanBusy || m_legacyIdentityReconciling);
}

PlayerCore *AppCore::player() const { return m_player; }
PlaybackBackend *AppCore::backend() const { return m_playback; }
Database *AppCore::database() const { return m_database.get(); }
PlaylistDatabase *AppCore::playlistDatabase() const { return m_playlistDb.get(); }
SettingsStore *AppCore::settings() const { return m_state.get(); }
QueueSession *AppCore::queueSession() const { return m_queueSession; }
FeatureStore *AppCore::features() const { return m_features.get(); }
ListenHistoryStore *AppCore::listenHistory() const { return m_listenHistory.get(); }
ListenTracker *AppCore::listenTracker() const { return m_listenTracker; }
PlayEventRecorder *AppCore::playEventRecorder() const { return m_playEventRecorder; }
MprisService *AppCore::mpris() const { return m_mpris; }
IpcServer *AppCore::ipc() const { return m_ipc; }
void AppCore::onCoreCatalogueBound()
{
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->onCoreCatalogueBound();
    }
}

void AppCore::notifyCoreCatalogueChanged()
{
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->notifyLibraryChanged();
    }
}

void AppCore::notifyCoreRatingsChanged()
{
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->notifyCoreRatingsChanged();
    }
}

void AppCore::notifyCorePlaylistsChanged()
{
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->notifyPlaylistsChanged();
    }
}

void AppCore::markStartupComplete()
{
    m_startupComplete.store(true, std::memory_order_release);
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->scheduleCorePlaylistCacheWarmup();
    }
}


void AppCore::initializeScrobbleDelivery()
{
    const std::string generation = m_selectedHistory
        ? m_selectedHistory->corePath().generationId().text() : std::string();
    try {
        if (const auto bridge = m_stores.legacyContinuityProfile()) {
            const std::string bridgeState = bridge->state;
            const std::string bridgeData = bridge->data;
            const std::string bridgeCache = bridge->cache;
            const auto lockPath = joinPath(bridgeState, ".legacy-delivery.lock");
            StorePaths::privateFile(StorePaths::absolute(lockPath));
            m_bridgeDeliveryLease = std::make_unique<muzaiten::native::LockFile>(std::filesystem::path(lockPath));
            m_bridgeDeliveryLease->setKernelOwnership();
            if (!m_bridgeDeliveryLease->tryLock())
                StartupStorage::fail("scrobble delivery", lockPath,
                    "Another runtime owns the installation's legacy delivery ledger");
            const auto file = m_stores.inputFile(joinPath(bridgeState, "scrobble-delivery.sqlite"));
            const std::string filePath = file.path();
            const ScrobbleDeliveryStore ledger({file, ScrobbleDeliveryStore::legacyGeneration});
            if (!ledger.isOpen())
                StartupStorage::fail("scrobble delivery", filePath, ledger.lastError());
            const auto original = ledger.metaValue("source");
            if (original.empty())
                StartupStorage::fail("scrobble delivery", filePath,
                    "The delivery ledger has no verified legacy source");
            if (!m_stores.matchesLegacySourceIdentity(original))
                StartupStorage::fail("scrobble delivery", filePath,
                    "The legacy installation does not own this delivery ledger");
            m_deliveryPath = {file, generation, true};
            const auto &home = m_stores.profile();
            if (m_selectedHistory) {
                const auto source = joinPath(home.data, "library.sqlite");
                const auto settingsCache = joinPath(bridgeState, muzaiten::domain::legacyScrobbleSettingsName);
                const bool settled =
                    StoreGeneration::legacyAdoption(home) == StoreGeneration::LegacyAdoption::Settled;
                m_retainedScrobbles = settled
                    ? LegacySource::readSettledScrobbleSettings(source, bridgeCache, settingsCache)
                    : LegacySource::readOriginalScrobbleSettings(source, bridgeCache, settingsCache);
                // On ordinary adopted profiles, ExtensionHost runs on home and owns the
                // shared ExtensionSecrets instance; only isolated roots need a separate one.
                if (!home.root.empty()) {
                    const std::string state = AppPaths::stateDir(home, false);
                    const std::string data = joinPath(AppPaths::dataDir(home, false),
                                                      "extensions-data");
                    m_bridgeSecrets = std::make_unique<ExtensionSecrets>(
                        std::vector<std::string>{home.root, home.config, state, data},
                        state, ExtensionSecretBackend::Keyring);
                }
            } else {
                m_scrobbleSettingsPath = joinPath(bridgeData, "library.sqlite");
                m_operationalScrobbles = std::make_unique<Database>(
                    "shared-scrobble-routes-" + muzaiten::native::randomHex(16));
                if (!m_operationalScrobbles->open(m_scrobbleSettingsPath))
                    StartupStorage::fail("scrobble routes",
                        m_scrobbleSettingsPath, m_operationalScrobbles->lastError());
            }
        }
    } catch (const StoreGeneration::Refusal &failure) {
        StartupStorage::fail("scrobble delivery", failure.path, failure.what());
    }
    if (!m_selectedHistory) return;
    if (m_deliveryPath.isEmpty()) m_deliveryPath = {m_stores.scrobbleDelivery(), generation};
    m_delivery = std::make_unique<ScrobbleDeliveryStore>(m_deliveryPath);
    if (!m_delivery->isOpen())
        StartupStorage::fail("scrobble delivery", m_deliveryPath.file.path(),
                             m_delivery->lastError());
}

Database &AppCore::scrobbleSettings() const
{
    return m_operationalScrobbles ? *m_operationalScrobbles : *m_database;
}

ExtensionSecrets &AppCore::scrobbleSecrets() const
{
    return m_bridgeSecrets ? *m_bridgeSecrets : m_extensions->nativeSecrets();
}

std::string AppCore::scrobbleApplicationSetting(const std::string &key) const
{
    if (key != "lastfm.apiKey" && key != "lastfm.sharedSecret") {
        return {};
    }
    const std::string keyStd = key;
    const auto configured = scrobbleSettings().setting(keyStd);
    if (!configured.empty()) return configured;
    if (m_deliveryPath.legacyBridge && m_selectedHistory) return mapValue(m_retainedScrobbles, key);
    return m_operationalScrobbles ? m_database->setting(keyStd) : std::string();
}

std::pair<std::string, std::string> AppCore::resolvedLastFmCredentials() const
{
    if (envVar("MUZAITEN_TEST_DISABLE_LASTFM_CREDENTIALS") == "1") return {};

    std::string key = muzaiten::native::trimUnicode(scrobbleApplicationSetting("lastfm.apiKey"));
    if (key.empty()) key = muzaiten::native::trimUnicode(envVar("LASTFM_API_KEY"));
    if (key.empty()) key = muzaiten::native::trimUnicode(LastFmCredentials::defaultApiKey());
    std::string secret = muzaiten::native::trimUnicode(scrobbleApplicationSetting("lastfm.sharedSecret"));
    if (secret.empty()) secret = muzaiten::native::trimUnicode(envVar("LASTFM_SHARED_SECRET"));
    if (secret.empty()) secret = muzaiten::native::trimUnicode(LastFmCredentials::defaultSharedSecret());
    return {key, secret};
}

void AppCore::setScrobbleOffline(bool offline)
{
    scrobbleSettings().setSetting("scrobble.offline", offline ? "true" : "false");
    reconfigureScrobblers();
}

ScrobbleDestinationSet AppCore::scrobbleDestinations() const
{
    return ScrobbleDestinationConfig::load(
        [this](const std::string &key) { return scrobbleSettings().setting(key); });
}

void AppCore::sweepOrphanScrobbleTokens()
{
    Database &settings = scrobbleSettings();
    const std::string document = settings.setting(ScrobbleDestinationConfig::documentSettingKey());
    const auto parsed = muzaiten::native::parseJsonObject(document);
    // Only a parseable destinations document is authoritative about which
    // custom token rows lack an owner; missing or malformed JSON preserves
    // existing token rows so manual recovery stays possible.
    const auto *destField = parsed ? muzaiten::native::findField(*parsed, "destinations") : nullptr;
    const bool authoritative = destField != nullptr && destField->is_array();
    if (!authoritative) {
        return;
    }
    const ScrobbleDestinationSet loaded = ScrobbleDestinationConfig::fromJson(document);
    const auto tokenKeys = settings.settingKeys(ScrobbleDestinationConfig::customTokenSettingPrefix());
    for (const std::string &key : ScrobbleDestinationConfig::orphanTokenKeys(tokenKeys, loaded)) {
        if (!settings.removeSetting(key)) {
            muzaiten::native::logWarnf("AppCore: failed to remove orphan scrobble token setting: %s", key.c_str());
        }
    }
}

void AppCore::setScrobbleDestinations(const ScrobbleDestinationSet &destinations)
{
    ScrobbleDestinationConfig::save(
        [this](const std::string &key, const std::string &value) { scrobbleSettings().setSetting(key, value); },
        destinations);
    reconfigureScrobblers();
}

ScrobbleSessions::SettingRows AppCore::scrobbleDestinationRows(const std::string &id,
                                                                const ScrobbleDestinationChange &change) const
{
    ScrobbleSessions::SettingRows rows;
    auto destinations = scrobbleDestinations();
    const auto found = std::ranges::find(destinations.items, id, &ScrobbleDestination::id);
    if (found == destinations.items.end() || m_removingScrobblers.contains(id)) return rows;
    if (change.apiRoot || change.name) {
        if (change.apiRoot) found->apiRoot = *change.apiRoot;
        if (change.name) found->name = *change.name;
        ScrobbleDestinationConfig::save(
            [&rows](const std::string &key, const std::string &value) { rows.emplace_back(key, value); }, destinations);
    }
    if (change.username) {
        rows.emplace_back(id == ScrobbleDestinationConfig::listenBrainzId() ? "listenbrainz.username"
                                                                          : "scrobble.destination." + id + ".username",
                          change.username->empty() ? std::nullopt : change.username);
    }
    return rows;
}

void AppCore::changeScrobbleDestination(const std::string &id, const ScrobbleDestinationChange &change)
{
    for (const auto &[key, value] : scrobbleDestinationRows(id, change)) {
        if (value) scrobbleSettings().setSetting(key, *value);
        else scrobbleSettings().removeSetting(key);
    }
    reconfigureScrobblers();
}

void AppCore::saveScrobbleDestination(const ScrobbleDestination &destination, bool newDestination)
{
    if (m_removingScrobblers.contains(destination.id)) return;
    auto destinations = scrobbleDestinations();
    auto found = std::ranges::find(destinations.items, destination.id, &ScrobbleDestination::id);
    if (found == destinations.items.end()) {
        if (!newDestination) return;
        destinations.items.push_back(destination);
    } else {
        *found = destination;
    }
    setScrobbleDestinations(destinations);
}

void AppCore::removeScrobbleDestination(const std::string &id)
{
    using Stage = ScrobbleRemovalStatus::Stage;
    using Result = ScrobbleSessions::Result;
    const std::string idStd = id;
    if (m_shutdownStarted || !ScrobbleDestinationConfig::isCustomId(idStd) || m_removingScrobblers.contains(id)) return;
    if (!scrobbleDestinations().find(idStd)) {
        scrobbleRemovalChanged(id, {Stage::Removed});
        return;
    }

    m_removingScrobblers.insert(id);
    scrobbleRemovalChanged(id, {Stage::Removing});
    const auto finish = [this, id, idStd](ScrobbleRemovalStatus status, bool syncDisconnected = false) {
        m_removingScrobblers.erase(id);
        if (syncDisconnected) {
            if (const auto *destination = m_configuredScrobblers.find(idStd)) {
                configureScrobbleDestination(*destination, /*preserveSameRouteInFlight=*/false);
            }
        }
        scrobbleRemovalChanged(id, status);
    };
    disconnectScrobbleCredential(id, [this, id, idStd, finish](Result result) {
        if (result != Result::Ok) {
            finish({Stage::CredentialFailed, result});
            restoreScrobblePermit(id);
            return;
        }
        const auto remove = [this, idStd, finish](bool cleaned) {
            if (!cleaned) {
                finish({Stage::HistoryFailed}, /*syncDisconnected=*/true);
                return;
            }
            auto destinations = scrobbleDestinations();
            const auto *current = destinations.find(idStd);
            if (!current) {
                finish({Stage::Removed});
                return;
            }
            const auto removed = *current;
            std::erase(destinations.items, removed);
            const auto key = ScrobbleDestinationConfig::documentSettingKey();
            if (!scrobbleSettings().setSetting(key, ScrobbleDestinationConfig::toJson(destinations))) {
                finish({Stage::ConfigurationFailed}, /*syncDisconnected=*/true);
                return;
            }
            reconfigureScrobblers();
            scrobbleSettings().settingsMirror()->flush(m_alive.token(), [this, key, removed, finish](bool saved) {
                if (!saved) {
                    auto latest = scrobbleDestinations();
                    // Keep a retryable, disconnected row and retain other edits.
                    latest.items.push_back(removed);
                    scrobbleSettings().setSetting(key, ScrobbleDestinationConfig::toJson(latest));
                    reconfigureScrobblers();
                }
                finish({saved ? Stage::Removed : Stage::ConfigurationFailed}, /*syncDisconnected=*/!saved);
            });
        };
        if (m_delivery) {
            const bool forgotten = m_delivery->forgetDestination(idStd) >= 0;
            if (forgotten) releaseWaitingListens({idStd});
            remove(forgotten);
        } else {
            // Legacy barriers order removal behind already accepted listens.
            m_historyWriter->forgetDestination(idStd,
                [remove](Async::Result<std::int64_t> cleaned) { remove(cleaned.ok()); });
        }
    });
}

void AppCore::retireScrobbleInFlight(const std::string &id)
{
    if (m_shutdownStarted) return;
    const std::string idStd = id;
    if (idStd == ScrobbleDestinationConfig::lastFmId()) {
        if (m_lastFmScrobbler) {
            m_lastFmScrobbler->post([w = m_lastFmScrobbler]() { w->retireInFlight(); });
        }
        return;
    }
    if (m_listenBrainzHub) {
        m_listenBrainzHub->retireInFlight(idStd);
    }
}

ScrobblePermit AppCore::scrobbleUploadPermit(const std::string &id)
{
    auto &permit = m_scrobbleUploadPermits[id];
    if (!permit) {
        permit = makeScrobblePermit();
    }
    return permit;
}

void AppCore::invalidateScrobbleUploadPermit(const std::string &id)
{
    if (auto permit = mapTake(m_scrobbleUploadPermits, id)) {
        revokeScrobblePermit(permit);
    }
}

void AppCore::invalidateAllScrobbleUploadPermits()
{
    for (const auto &[id, permit] : std::as_const(m_scrobbleUploadPermits)) {
        revokeScrobblePermit(permit);
    }
    m_scrobbleUploadPermits.clear();
}

void AppCore::invalidateScrobbleDestination(const std::string &id)
{
    invalidateScrobbleUploadPermit(id);
    const std::string idStd = id;
    m_scrobbleSessions->invalidate(idStd);
    if (idStd == ScrobbleDestinationConfig::listenBrainzId()
        && m_backfillStatus.service == ListenHistoryStore::ListenBrainz && m_backfillRunning) {
        if (m_scrobbleBackfill) m_scrobbleBackfill->post([w = m_scrobbleBackfill]() { w->abort(); });
    }
}

void AppCore::reconfigureScrobblers()
{
    if (m_shutdownStarted || !m_listenBrainzHub || !m_lastFmScrobbler) return;
    const auto previous = m_configuredScrobblers;
    const bool previousUploadAllowed = m_scrobbleUploadsAllowed;
    m_configuredScrobblers = scrobbleDestinations();
    const bool uploadAllowed = !scrobbleOffline();
    const bool offlineChanged = previousUploadAllowed != uploadAllowed;
    m_scrobbleUploadsAllowed = uploadAllowed;
    const auto resolvedLastFm = resolvedLastFmCredentials();
    const bool appCredentialsChanged = m_lastFmAppCredentials != resolvedLastFm;
    m_lastFmAppCredentials = resolvedLastFm;

    for (const auto &old : previous.items) {
        if (m_configuredScrobblers.find(old.id)) continue;
        invalidateScrobbleDestination(old.id);
        m_listenBrainzHub->removeDestination(old.id);
    }
    for (const auto &destination : m_configuredScrobblers.items) {
        const auto *old = previous.find(destination.id);
        const bool applicationChanged = old && destination.type == ScrobbleDestination::Type::LastFm && appCredentialsChanged;
        const bool addressChanged = old && old->apiRoot != destination.apiRoot;
        const bool paused = old && old->enabled && previousUploadAllowed && (!destination.enabled || !uploadAllowed);
        const std::string destIdQ = destination.id;
        if (applicationChanged && m_lastFmAuthPermit) cancelLastFmAuthentication();
        if (addressChanged || applicationChanged) invalidateScrobbleDestination(destIdQ);
        else if (paused) invalidateScrobbleUploadPermit(destIdQ);
        if (!old || offlineChanged || applicationChanged || *old != destination) {
            configureScrobbleDestination(destination, /*preserveSameRouteInFlight=*/!addressChanged && !applicationChanged);
        }
    }
}

void AppCore::configureScrobbleDestination(const ScrobbleDestination &destination, bool preserveSameRouteInFlight)
{
    if (m_shutdownStarted) return;
    const std::string destIdQ = destination.id;
    if (!preserveSameRouteInFlight) {
        retireScrobbleInFlight(destIdQ);
    }
    if (m_removingScrobblers.contains(destIdQ)) return;
    const auto sessionPermit = m_scrobbleSessions->epoch(destination.id);
    const auto uploadPermit = scrobbleUploadPermit(destIdQ);
    const auto configured = [this, destination, sessionPermit, uploadPermit, preserveSameRouteInFlight](ScrobbleSessions::Result result, std::string_view value) {
        const auto *active = m_configuredScrobblers.find(destination.id);
        if (!scrobbleCurrent(sessionPermit) || !scrobbleCurrent(uploadPermit)
            || m_shutdownStarted || !active || *active != destination) return;
        // Any inconclusive credential read pauses uploads while retaining an
        // in-flight submission or receipt until the route resolves or is
        // confirmed missing or disconnected.
        const bool credentialPending = result != ScrobbleSessions::Result::Ok
            && result != ScrobbleSessions::Result::Missing
            && !m_scrobbleSessions->hasConfirmedPendingDisconnect(destination.id);
        const std::string token = result == ScrobbleSessions::Result::Ok ? std::string(value) : std::string();
        const auto current = m_player->currentTrack();
        const bool playing = m_playback->state() == PlaybackBackend::State::Playing;
        const auto history = legacyHistoryFile();
        const auto delivery = m_deliveryPath;
        if (destination.type == ScrobbleDestination::Type::LastFm) {
            auto *worker = m_lastFmScrobbler;
            worker->post(
                [worker, permit = uploadPermit, enabled = destination.enabled, online = m_scrobbleUploadsAllowed,
                 apiKey = m_lastFmAppCredentials.first,
                 apiSecret = m_lastFmAppCredentials.second,
                 token, history, delivery, current, playing,
                 preserveSameRouteInFlight, credentialPending]() {
                if (!scrobbleCurrent(permit)) {
                    if (!preserveSameRouteInFlight) worker->retireInFlight();
                    return;
                }
                worker->configureWithPermit(permit, enabled, online, apiKey, apiSecret, token,
                                            history, delivery, preserveSameRouteInFlight, credentialPending);
                if (!current.path.empty()) worker->adoptCurrentTrack(current, playing);
            });
        } else {
            m_listenBrainzHub->configureDestination(destination, m_scrobbleUploadsAllowed, token, history, uploadPermit,
                                                    delivery, preserveSameRouteInFlight, credentialPending);
            if (!current.path.empty()) m_listenBrainzHub->adoptCurrentTrack(current, playing);
        }
    };
    if (destination.enabled && m_scrobbleUploadsAllowed) m_scrobbleSessions->read(destination.id, configured, true);
    else configured(ScrobbleSessions::Result::Missing, {});
}

void AppCore::scrobbleCredentialStatus(const std::string &id, ScrobbleCredentialReply reply)
{
    const std::string idStd = id;
    if (!scrobbleDestinations().find(idStd)) { reply({}); return; }
    const bool hadBackend = m_scrobbleSessions->status(idStd).backend.has_value();
    m_scrobbleSessions->read(idStd, [this, id, idStd, hadBackend, reply = std::move(reply)](auto result, std::string_view) mutable {
        using Result = ScrobbleSessions::Result;
        auto status = m_scrobbleSessions->status(idStd);
        if ((hadBackend || status.backend) && result != Result::Ok && result != Result::Busy && result != Result::Cancelled)
            invalidateScrobbleDestination(id);
        if (hadBackend && !status.backend && result == Result::Missing)
            retireScrobbleInFlight(id);
        status.result = result;
        reply(status);
    });
}

void AppCore::adoptScrobbleCredential(const std::string &id, ExtensionSecretBackend backend, ScrobbleSessions::Done done)
{
    using Result = ScrobbleSessions::Result;
    const std::string idStd = id;
    if (!scrobbleDestinations().find(idStd)) { done(Result::Cancelled); return; }
    if (m_removingScrobblers.contains(id)) { done(Result::Busy); return; }
    m_scrobbleSessions->adopt(idStd, backend, [this, id, done = std::move(done)](Result result) {
        if (result == Result::Ok) retryScrobbleCredential(id);
        done(result);
    });
}

void AppCore::moveScrobbleCredential(const std::string &id, ExtensionSecretBackend backend, ScrobbleSessions::Done done)
{
    using Result = ScrobbleSessions::Result;
    if (!scrobbleDestinations().find(id)) { done(Result::Cancelled); return; }
    if (m_removingScrobblers.contains(id)) { done(Result::Busy); return; }
    m_scrobbleSessions->move(id, backend, [this, id, done = std::move(done)](Result result) {
        if (result == Result::Ok) retryScrobbleCredential(id);
        done(result);
    });
}

void AppCore::storeScrobbleCredential(const std::string &id, ExtensionSecretBackend backend, ScrobbleSessions::Value value,
                                     ScrobbleSessions::Done done, ScrobbleDestinationChange change)
{
    using Result = ScrobbleSessions::Result;
    const std::string idStd = id;
    if (idStd == ScrobbleDestinationConfig::lastFmId() || !scrobbleDestinations().find(idStd)) {
        done(Result::Cancelled);
        return;
    }
    if (m_removingScrobblers.contains(id)) { done(Result::Busy); return; }
    m_scrobbleSessions->store(idStd, backend, std::move(value), [this, id, done = std::move(done)](Result result) {
        if (result == Result::Ok) {
            reconfigureScrobblers();
            retryScrobbleCredential(id);
        }
        done(result);
    }, {}, {}, [this, id, change = std::move(change)] { return scrobbleDestinationRows(id, change); });
}

void AppCore::disconnectScrobbleCredential(const std::string &id, ScrobbleSessions::Done done)
{
    using Result = ScrobbleSessions::Result;
    const std::string idStd = id;
    if (!scrobbleDestinations().find(idStd)) { done(Result::Cancelled); return; }
    if (m_scrobbleSessions->busy(idStd)) { done(Result::Busy); return; }
    if (idStd == ScrobbleDestinationConfig::lastFmId()) cancelLastFmAuthentication();
    if (idStd == ScrobbleDestinationConfig::listenBrainzId()) m_backfillResumePending = false;
    invalidateScrobbleDestination(id);
    m_scrobbleSessions->disconnect(idStd, [this, id, idStd, done = std::move(done)](Result result) {
        if (result == Result::Ok) {
            // Retire any in-flight submission as soon as credential deletion is
            // confirmed, independently of History cleanup or destination removal.
            retireScrobbleInFlight(id);
            if (idStd == ScrobbleDestinationConfig::lastFmId()) {
                scrobbleSettings().removeSetting("lastfm.username");
                auto destinations = scrobbleDestinations();
                destinations.setEnabled(idStd, false);
                setScrobbleDestinations(destinations);
                scrobbleDestinationDisabled(id, {});
            }
            finishScrobbleCredentialChange(id, /*preserveSameRouteInFlight=*/false);
        } else {
            if (m_scrobbleSessions->hasConfirmedPendingDisconnect(idStd)) {
                retireScrobbleInFlight(id);
            }
            restoreScrobblePermit(id);
        }
        done(result);
    });
}

void AppCore::restoreScrobblePermit(const std::string &id)
{
    const std::string idStd = id;
    if (m_shutdownStarted || m_removingScrobblers.contains(id) || m_scrobbleSessions->busy(idStd)) return;
    invalidateScrobbleDestination(id);
    if (const auto *destination = m_configuredScrobblers.find(idStd))
        configureScrobbleDestination(*destination, /*preserveSameRouteInFlight=*/true);
    if (idStd == ScrobbleDestinationConfig::listenBrainzId()) {
        if (m_backfillRunning || m_backfillCredentialPending) m_backfillResumePending = true;
        else maybeAutoResumeListenBrainzBackfill();
    }
}

void AppCore::finishScrobbleCredentialChange(const std::string &id, bool preserveSameRouteInFlight)
{
    if (m_shutdownStarted) return;
    const std::string idStd = id;
    if (!m_scrobbleSessions->busy(idStd)) {
        invalidateScrobbleDestination(id);
    }
    if (const auto *destination = m_configuredScrobblers.find(idStd)) {
        configureScrobbleDestination(*destination, preserveSameRouteInFlight);
    }
    scrobbleCredentialsChanged(id);
    if (idStd == ScrobbleDestinationConfig::listenBrainzId()) {
        if (m_backfillRunning || m_backfillCredentialPending) m_backfillResumePending = true;
        else maybeAutoResumeListenBrainzBackfill();
    }
}

void AppCore::retryScrobbleCredential(const std::string &id)
{
    finishScrobbleCredentialChange(id, /*preserveSameRouteInFlight=*/true);
}

void AppCore::testScrobbleCredential(const std::string &id, std::uint64_t requestId, const std::string &apiRoot)
{
    if (m_stores.legacyBridge() && !m_deliveryPath.legacyBridge) return;
    const std::string idStd = id;
    const std::string apiRootStd = apiRoot;
    const auto destinations = scrobbleDestinations();
    const auto *destination = destinations.find(idStd);
    if (!destination || destination->type != ScrobbleDestination::Type::ListenBrainzCompatible
        || destination->apiRoot != apiRootStd) return;
    const auto permit = m_scrobbleSessions->epoch(idStd);
    m_scrobbleSessions->read(idStd, [this, idStd, requestId, apiRootStd, permit](auto result, std::string_view value) {
        if (!scrobbleCurrent(permit)) return;
        if (result == ScrobbleSessions::Result::Ok) {
            m_listenBrainzHub->validateToken(idStd, requestId, apiRootStd, std::string(value), permit);
        } else {
            ScrobbleTestResult report;
            report.outcome = ScrobbleTestResult::Outcome::StorageUnavailable;
            report.error = "Check this destination’s credential storage.";
            m_listenBrainzHub->tokenValidated(idStd, requestId, report);
        }
    });
}

void AppCore::startLastFmAuthentication(ExtensionSecretBackend backend)
{
    const auto [key, secret] = resolvedLastFmCredentials();
    startLastFmAuthentication(key, secret, backend);
}

void AppCore::startLastFmAuthentication(const std::string &key, const std::string &secret, ExtensionSecretBackend backend)
{
    if (m_stores.legacyBridge() && !m_deliveryPath.legacyBridge) {
        lastFmAuthenticationFailed("Scrobbling is dormant for this legacy adoption.");
        return;
    }
    const std::string id = ScrobbleDestinationConfig::lastFmId();
    const auto status = m_scrobbleSessions->status(id);
    if (status.legacyActive) {
        lastFmAuthenticationFailed("Move the existing Last.fm session into private storage first.");
        return;
    }
    if (m_scrobbleSessions->busy(id)) {
        lastFmAuthenticationFailed("Last.fm credential storage is busy.");
        return;
    }
    cancelLastFmAuthentication();
    m_lastFmAuthBackend = backend;
    m_lastFmAuthPermit = makeScrobblePermit();
    const auto attempt = m_lastFmAuthAttempt;
    m_scrobbleSessions->probe(id, m_lastFmAuthBackend, [this, attempt, keyStd = key, secretStd = secret](auto result) {
        if (attempt != m_lastFmAuthAttempt || !m_lastFmAuthPermit || !scrobbleCurrent(m_lastFmAuthPermit)) return;
        if (result != ScrobbleSessions::Result::Ok && result != ScrobbleSessions::Result::Missing) {
            m_lastFmAuthPermit.reset();
            lastFmAuthenticationFailed("Last.fm credential storage is unavailable. Check Credentials.");
            return;
        }
        if (m_lastFmScrobbler) {
            m_lastFmScrobbler->post([w = m_lastFmScrobbler, keyStd, secretStd, attempt]() {
                w->startAuthentication(keyStd, secretStd, attempt);
            });
        }
    });
}

void AppCore::cancelLastFmAuthentication()
{
    ++m_lastFmAuthAttempt;
    revokeScrobblePermit(m_lastFmAuthPermit);
    m_lastFmAuthPermit.reset();
    if (m_lastFmScrobbler) {
        m_lastFmScrobbler->post([w = m_lastFmScrobbler]() { w->cancelAuthentication(); });
    }
}

ListenBrainzHub *AppCore::listenBrainzHub() const { return m_listenBrainzHub; }
LastFmScrobbler *AppCore::lastFmScrobbler() const { return m_lastFmScrobbler; }

std::string AppCore::databasePath() const
{
    return m_stores.library(false).path();
}

std::string AppCore::playlistDatabasePath() const
{
    return m_stores.playlists(false).path();
}

std::string AppCore::featuresPath() const
{
    return m_stores.features(false);
}

std::string AppCore::featuresBinary()
{
    const auto isExecFile = [](const std::filesystem::path &candidate) {
        struct stat st{};
        return ::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(candidate.c_str(), X_OK) == 0;
    };
    std::error_code selfEc;
    const auto selfExe = std::filesystem::read_symlink("/proc/self/exe", selfEc);
    if (!selfEc && !selfExe.empty()) {
        const auto sibling = selfExe.parent_path() / "muzaiten";
        if (isExecFile(sibling)) {
            return absoluteFilePath(sibling.string());
        }
    }
    const char *pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr || pathEnv[0] == '\0') return {};
    std::string_view remaining(pathEnv);
    while (!remaining.empty()) {
        const size_t sep = remaining.find(':');
        const std::string_view dir = (sep == std::string_view::npos) ? remaining : remaining.substr(0, sep);
        const auto candidate = (dir.empty() ? std::filesystem::path(".") : std::filesystem::path(dir)) / "muzaiten";
        if (isExecFile(candidate)) {
            return candidate.string();
        }
        if (sep == std::string_view::npos) break;
        remaining.remove_prefix(sep + 1);
    }
    return {};
}

bool AppCore::featureIndexMaintenanceRunning() const
{
    return m_featureIndexJob != nullptr && m_featureIndexJob->running;
}

void AppCore::maintainFeatureIndexes()
{
    if (m_shutdownStarted || m_featureIndexMaintenanceTried) {
        return;
    }
    m_featureIndexMaintenanceTried = true;
    // An analysis run creates every index when it opens the store.
    if (m_analysisRunning) {
        return;
    }
    const std::string binary = featuresBinary();
    if (binary.empty()) {
        muzaiten::core::ConsoleWriter(stderr) << "feature index maintenance skipped: muzaiten was not found next to the app or on PATH\n";
        return;
    }
    auto job = std::make_shared<FeatureIndexJob>();
    m_featureIndexJob = job;
    muzaiten::native::ProcessSpec spec;
    spec.executable = binary;
    spec.args = {"features", "indexes", "--features", featuresPath()};
    m_analysisService->setIndexMaintenanceRunning(true);
    featureIndexMaintenanceStarted();

    const auto cancel = job->cancel;
    muzaiten::native::ThreadPool::global().submitTo(
        *m_loop,
        m_alive.token(),
        [spec = std::move(spec), cancel]() {
            return muzaiten::native::runSync(
                spec,
                std::chrono::milliseconds{0},
                {},
                1024 * 1024,
                [cancel] { return cancel->load(std::memory_order_acquire); });
        },
        [this, job](muzaiten::native::ProcessResult res) {
            job->running = false;
            auto callbacks = std::move(job->onFinished);
            if (job == m_featureIndexJob) {
                std::string detail;
                if (!res.error.empty()) {
                    detail = res.error;
                } else if (res.cancelled) {
                    detail = "muzaiten features cancelled";
                } else if (res.termSignal != 0) {
                    detail = "muzaiten features crashed";
                } else if (res.exitCode != 0) {
                    detail = muzaiten::native::simplified(res.stderrData);
                    if (detail.empty()) {
                        detail = std::format("exit code {}", res.exitCode);
                    }
                }
                finishFeatureIndexMaintenance(detail);
            }
            for (auto &cb : callbacks) {
                if (cb) cb();
            }
        });
}

void AppCore::finishFeatureIndexMaintenance(const std::string &failure)
{
    if (!failure.empty()) {
        muzaiten::core::ConsoleWriter(stderr) << "feature index maintenance failed: " << failure << '\n';
    }
    m_featureIndexJob.reset();
    m_analysisService->setIndexMaintenanceRunning(false);
    featureIndexMaintenanceFinished();
}

std::string AppCore::listenHistoryPath() const
{
    return legacyHistoryFile().path();
}

bool AppCore::scrobbleOffline() const
{
    if (m_stores.legacyBridge() && !m_deliveryPath.legacyBridge) return true;
    if (m_demo) return true;
    return scrobbleSettings().setting("scrobble.offline", "false") == "true";
}

ListenTracker::Policy AppCore::scrobbleThreshold() const
{
    return m_scrobbleThreshold;
}

void AppCore::persistScrobbleThreshold(ListenTracker::Policy policy, muzaiten::native::AliveToken context,
                                       std::function<void(bool, std::string)> done)
{
    const bool hasContext = context.valid();
    auto finish = [hasContext, target = std::move(context), done = std::move(done)](bool ok, std::string error) mutable {
        if (!done) return;
        if (hasContext && !target) return;
        done(ok, std::move(error));
    };
    if (!policy.isValid()) {
        finish(false, "Invalid scrobble threshold.");
        return;
    }
    if (m_shutdownStarted) {
        finish(false, "Runtime is shutting down.");
        return;
    }
    scrobbleSettings().persistSetting(
        ListenTracker::thresholdSettingKey(),
        ListenTracker::policyToJson(policy),
        m_alive.token(),
        [this, policy, finish = std::move(finish)](bool ok, std::string error) mutable {
            if (ok) {
                m_scrobbleThreshold = policy;
                if (m_listenTracker) {
                    m_listenTracker->setPolicy(policy);
                }
            }
            finish(ok, error);
        });
}

bool AppCore::isQuitting() const
{
    return m_quitting;
}

void AppCore::showWindow()
{
    restoreInteractiveMemory();
    showWindowRequested();
}

void AppCore::releaseWindow()
{
    saveWindowState();
    releaseWindowRequested(m_frontendShowGeneration);
}

void AppCore::saveWindowState()
{
    m_queueSession->saveQueueState();
    saveRadioSessionState();
    saveExtensionMetadataCache(true);
    if (m_extensions) m_extensions->closeCatalogue(m_extensionBackfillOwner);
}

void AppCore::scheduleFileSummaryBackfill()
{
    if (m_shutdownStarted || !m_catalogueOwner) return;
    m_loop->scheduleAfter(std::chrono::seconds(3), [this, alive = m_alive.token()] {
        if (alive) pumpFileSummaryBackfill();
    });
}

void AppCore::pumpFileSummaryBackfill()
{
    if (m_shutdownStarted || !m_catalogueOwner) return;
    m_catalogueOwner->backfillFileSummaries(m_alive.token(), 500, [this](muzaiten::domain::CoreResult<std::size_t> filled) {
        if (m_shutdownStarted || !m_catalogueOwner) return;
        if (!filled) {
            if (filled.error().code == muzaiten::domain::CoreErrorCode::Busy) {
                m_loop->scheduleAfter(std::chrono::milliseconds(250), [this, alive = m_alive.token()] {
                    if (alive) pumpFileSummaryBackfill();
                });
            }
            return;
        }
        if (*filled > 0) {
            m_loop->scheduleAfter(std::chrono::milliseconds(50), [this, alive = m_alive.token()] {
                if (alive) pumpFileSummaryBackfill();
            });
        }
    });
}

void AppCore::scheduleFeaturesProjectionMaintenance()
{
    if (m_shutdownStarted || m_featuresMaintenanceRunning || !m_selectedHistory) return;
    const std::string featuresPath = m_stores.features(false);
    if (featuresPath.empty() || !pathExists(featuresPath)) return;
    const std::string cacheDir = m_stores.profile().cache;
    const std::string idxPath = muzaiten::projections::FeaturesProjection::defaultIndexPath(featuresPath, cacheDir);
    const auto corePath = m_selectedHistory->corePath();

    auto cancel = std::make_shared<std::atomic_bool>(false);
    m_featuresMaintenanceCancel = cancel;
    if (m_featuresMaintenanceWorker.joinable()) m_featuresMaintenanceWorker.join();
    m_featuresMaintenanceRunning = true;
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    m_featuresMaintenanceWorker = std::jthread([this, loop, alive, featuresPath, idxPath, corePath, cancel] {
        if (!cancel->load(std::memory_order_acquire)) {
            if (FeatureStoreProvenance::needsBackfill(featuresPath)) {
                if (auto core = muzaiten::domain::CoreStore::open(corePath)) {
                    std::vector<FeatureStoreProvenance::WitnessEntry> witnesses;
                    const auto isCancelled = [&cancel] { return cancel->load(std::memory_order_acquire); };
                    const auto visited = core->visitLocalFileSummaries(
                        std::nullopt,
                        [&](const muzaiten::domain::CoreStore::LocalFileSummaryRow &row) {
                            const std::string path = LocalCatalogue::representablePath(row.path);
                            if (!path.empty() && row.observed.signature.size >= 0) {
                                witnesses.push_back({path, row.observed});
                            }
                        },
                        isCancelled);
                    if (visited && !isCancelled() && !witnesses.empty()) {
                        (void)FeatureStoreProvenance::backfill(featuresPath, witnesses);
                    }
                }
            }
            if (!cancel->load(std::memory_order_acquire)) (void)FeatureStoreLock::shrinkLog(featuresPath);
            if (!cancel->load(std::memory_order_acquire) && !idxPath.empty() && muzaiten::projections::isPathMmapSafe(idxPath)) {
                if (!muzaiten::projections::FeaturesProjection::open(featuresPath, idxPath, /*qualifiedMode=*/true)) {
                    (void)muzaiten::projections::FeaturesProjection::build(featuresPath, idxPath, /*qualifiedMode=*/true);
                }
            }
        }
        muzaiten::native::postGuarded(*loop, alive, [this] {
            if (m_featuresMaintenanceWorker.joinable()) m_featuresMaintenanceWorker.join();
            m_featuresMaintenanceRunning = false;
            if (m_featuresMaintenanceDrained) {
                auto drained = std::exchange(m_featuresMaintenanceDrained, {});
                drained();
            }
        });
    });
}

void AppCore::releaseIdleMemory()
{
    if (m_database) {
        m_database->releaseCacheMemory();
    }
    if (m_playlistDb) {
        m_playlistDb->releaseCacheMemory();
    }
    if (m_state) {
        m_state->releaseCacheMemory();
    }
    if (m_listenHistory) {
        m_listenHistory->releaseCacheMemory();
    }
    if (m_catalogueOwner) {
        m_catalogueOwner->releaseIdleMemory();
    }

    muzaiten::AllocatorTuning::reclaimUnusedMemory();
}

void AppCore::trimMemoryCaches()
{
    if (m_database) {
        m_database->shrinkCacheMemory();
    }
    if (m_playlistDb) {
        m_playlistDb->releaseCacheMemory();
    }
    if (m_state) {
        m_state->releaseCacheMemory();
    }
    if (m_listenHistory) {
        m_listenHistory->releaseCacheMemory();
    }
    if (m_catalogueOwner) {
        m_catalogueOwner->releaseIdleMemory();
    }

    muzaiten::AllocatorTuning::reclaimUnusedMemory();
}

void AppCore::restoreInteractiveMemory()
{
    if (m_database) {
        m_database->restoreCacheMemory();
    }
}

void AppCore::quit()
{
    quitRequested();
}

void AppCore::setupMprisWiring()
{
    const auto alive = m_alive.token();
    const auto externalTransport = [this] {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
    };
    m_mprisConns.push_back(m_mpris->raiseRequested.connectScoped(alive, [this] { showWindow(); }));
    m_nativeConns.push_back(m_player->queueChanged.connectScoped(alive, [this] { updateMprisCapabilities(); }));
    m_nativeConns.push_back(m_player->queueReset.connectScoped(alive, [this] { updateMprisCapabilities(); }));
    m_mprisConns.push_back(m_mpris->previousRequested.connectScoped(alive, [this, externalTransport] {
        externalTransport(); m_player->previous();
    }));
    m_mprisConns.push_back(m_mpris->nextRequested.connectScoped(alive, [this, externalTransport] {
        externalTransport(); m_player->next();
    }));
    m_mprisConns.push_back(m_mpris->repeatModeRequested.connectScoped(
        alive, [this](RepeatMode mode) { m_player->setRepeatMode(mode); }));
    m_mprisConns.push_back(m_mpris->shuffleModeRequested.connectScoped(
        alive, [this](ShuffleMode mode) { m_player->setShuffleMode(mode); }));
    m_mprisConns.push_back(m_mpris->pauseRequested.connectScoped(alive, [this] { m_player->pause(); }));
    m_mprisConns.push_back(m_mpris->playPauseRequested.connectScoped(alive, [this] { m_player->togglePlayPause(); }));
    m_mprisConns.push_back(m_mpris->stopRequested.connectScoped(alive, [this, externalTransport] {
        externalTransport(); m_player->stop();
    }));
    m_mprisConns.push_back(m_mpris->playRequested.connectScoped(alive, [this] { m_player->play(); }));
    m_mprisConns.push_back(m_mpris->seekRequested.connectScoped(alive, [this](std::int64_t position) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->seek([&] { m_player->seekTo(position); });
    }));
    m_mprisConns.push_back(m_mpris->relativeSeekRequested.connectScoped(alive, [this](std::int64_t offset) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->seek([&] { m_player->seekRelative(offset); });
    }));
    m_mprisConns.push_back(m_mpris->volumeRequested.connectScoped(
        alive, [this](double vol) { m_player->setVolume(vol); }));

    m_nativeConns.push_back(m_player->repeatModeChanged.connectScoped(alive, [this](RepeatMode mode) {
        m_mpris->setRepeatMode(mode);
        updateMprisCapabilities();
        m_state->setSetting("playback.repeatMode", repeatModeToString(mode));
        if (!m_inIpcCommand && m_ipc) {
            ++m_ipcEffectWatermark;
            publishIpcCoveringDelta("playback", {"repeat"});
        }
    }));
    m_nativeConns.push_back(m_player->shuffleModeChanged.connectScoped(alive, [this](ShuffleMode mode) {
        m_mpris->setShuffleMode(mode);
        updateMprisCapabilities();
        m_state->setSetting("playback.shuffleMode", shuffleModeToString(mode));
        if (!m_inIpcCommand && m_ipc) {
            ++m_ipcEffectWatermark;
            publishIpcCoveringDelta("playback", {"shuffle"});
        }
    }));
    m_nativeConns.push_back(m_player->libraryShufflePercentChanged.connectScoped(alive, [this](int percent) {
        m_state->setSetting("playback.libraryShufflePercent", std::to_string(percent));
    }));
    m_nativeConns.push_back(m_player->radioShufflePercentChanged.connectScoped(alive, [this](int percent) {
        m_state->setSetting("playback.radioShufflePercent", std::to_string(percent));
    }));
    const auto publishMprisTrack = [this](const Track &track, const muzaiten::domain::CoreStore *core = nullptr) {
        using namespace muzaiten::domain;
        std::optional<CoreStore> reader;
        if (!core && m_selectedHistory && track.localFile) {
            if (auto opened = CoreStore::open(m_selectedHistory->corePath())) {
                reader.emplace(std::move(*opened));
                core = &*reader;
            }
        }
        MetadataBlob::FullMetadata metadata;
        if (core && track.localFile) {
            const auto capture = core->currentFileCapture(track.localFile->id);
            if (capture && *capture && (*capture)->version == track.localFile->placementVersion) {
                const auto &archive = (*capture)->archive;
                auto tags = MetadataBlob::decodeChecked(
                    std::span<const std::uint8_t>(archive.data(), archive.size()), (*capture)->archiveSize, 256 * 1024);
                if (tags) metadata = std::move(*tags);
            }
        }
        m_mpris->setTrack(track, std::move(metadata));
    };
    m_nativeConns.push_back(m_player->currentTrackChanged.connectScoped(alive,
            [this, publishMprisTrack, lastObservedAttempt = std::uint64_t{0}](const Track &track, bool) mutable {
        Track effectiveTrack = track;
        std::optional<muzaiten::domain::CoreStore> core;
        ExtensionObservationMatch extMatch;
        const bool prevInTrackChange = std::exchange(m_inCurrentTrackChanged, true);
        const auto restoreInTrackChange = muzaiten::native::makeScopeGuard([this, prevInTrackChange] {
            m_inCurrentTrackChanged = prevInTrackChange;
        });

        if (m_selectedHistory && !m_shutdownStarted && !track.path.empty()) {
            if (auto opened = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath())) {
                core.emplace(std::move(*opened));
            }
            if (core) {
                const auto routing = serviceRouting();
                std::string subject;
                if (track.hasServiceSource()) {
                    extMatch = resolveExtensionObservation(*core, *routing, track);
                }
                if (track.localCatalogue && !track.localCatalogue->canonicalRecording.empty()) {
                    subject = track.localCatalogue->canonicalRecording;
                } else if (track.localCatalogue && !track.localCatalogue->recording.empty()) {
                    const std::string &raw = track.localCatalogue->recording;
                    if (const auto grp = core->canonical(muzaiten::domain::AliasRelation::SameAs, raw);
                        grp && !grp->canonical.empty()) {
                        subject = grp->canonical;
                    } else {
                        subject = raw;
                    }
                } else if (extMatch.found()) {
                    if (const auto grp = core->canonical(muzaiten::domain::AliasRelation::SameAs, extMatch.recordingId);
                        grp && !grp->canonical.empty()) {
                        subject = grp->canonical;
                    } else {
                        subject = extMatch.recordingId;
                    }
                } else if (!track.hasServiceSource()) {
                    if (const auto sel = core->ratingSelection(track.path); sel && *sel && !(*sel)->recording.empty()) {
                        if (const auto grp = core->canonical(muzaiten::domain::AliasRelation::SameAs, (*sel)->recording);
                            grp && !grp->canonical.empty()) {
                            subject = grp->canonical;
                        } else {
                            subject = (*sel)->recording;
                        }
                    }
                }

                if (!subject.empty()) {
                    if (const auto install = core->installation(); install && !install->listener.empty()) {
                        const std::array subjects{subject};
                        if (const auto ratings = core->activeRatings(install->listener, subjects);
                            ratings && !ratings->empty()) {
                            const auto &r = ratings->front();
                            if (r.state == muzaiten::domain::PersonalState::Unobserved) {
                                effectiveTrack.hasUserRating = false;
                                effectiveTrack.effectiveRating0To100 = effectiveTrack.rating0To100;
                            } else {
                                LocalCatalogue::applyActiveRating(effectiveTrack, r);
                            }
                            if (effectiveTrack.effectiveRating0To100 != track.effectiveRating0To100
                                || effectiveTrack.hasUserRating != track.hasUserRating) {
                                const auto ownerKey = track.hasServiceSource()
                                    ? extensionTrackOwnerKey(track, routing.get())
                                    : std::nullopt;
                                m_player->updateTrackRating(
                                    track.path,
                                    effectiveTrack.effectiveRating0To100,
                                    effectiveTrack.hasUserRating,
                                    /*useFileFallback=*/!effectiveTrack.hasUserRating,
                                    subject,
                                    ownerKey);
                            }
                        }
                        if (const auto prefs = core->activePreferences(install->listener, subjects);
                            prefs && !prefs->empty()) {
                            LocalCatalogue::applyActivePreference(effectiveTrack, prefs->front());
                            if (effectiveTrack.hasCorePreference != track.hasCorePreference
                                || effectiveTrack.corePreference != track.corePreference) {
                                const auto ownerKey = track.hasServiceSource()
                                    ? extensionTrackOwnerKey(track, routing.get())
                                    : std::nullopt;
                                m_player->updateTrackPreference(
                                    track.path,
                                    effectiveTrack.corePreference.empty()
                                        ? std::string("clear")
                                        : effectiveTrack.corePreference,
                                    subject,
                                    ownerKey);
                            }
                        }
                    }
                }
            }
        }

        publishMprisTrack(effectiveTrack, core ? &*core : nullptr);
        m_mpris->setDurationMs(effectiveTrack.durationMs);
        m_mpris->setPositionMs(0);
        updateMprisCapabilities();
        if (m_runtimeIpcV2 != nullptr) {
            m_runtimeIpcV2->notifyCurrentTrackChanged(effectiveTrack);
        }
        if (track.hasServiceSource() && !m_shutdownStarted && m_selectedHistory) {
            const auto *corePtr = core ? &*core : nullptr;
            armPlaybackFingerprintIfNeeded(effectiveTrack, corePtr, extMatch.listingId);
            syncExtensionPreferenceOnPlayback(effectiveTrack, corePtr, extMatch.recordingId);
        } else {
            armPlaybackFingerprintIfNeeded(effectiveTrack);
            syncExtensionPreferenceOnPlayback(effectiveTrack);
        }
        if (track.hasServiceSource()) {
            const auto attempt = m_player->activeSource().timingAttempt;
            if (attempt != 0 && attempt != lastObservedAttempt) {
                lastObservedAttempt = attempt;
                PlaybackTiming::mark(attempt, "store-observation-done");
            }
        }
    }));
    m_nativeConns.push_back(m_player->currentTrackUpdated.connectScoped(alive, [this, publishMprisTrack](const Track &track) {
        if (m_inCurrentTrackChanged) return;
        publishMprisTrack(track);
        if (m_runtimeIpcV2 != nullptr) {
            m_runtimeIpcV2->notifyCurrentTrackUpdated(track);
        }
    }));
    m_nativeConns.push_back(m_player->extensionTrackMetadataBackfilled.connectScoped(
        alive, [this](const Track &track) { enrichExtensionTrackObservation(track); }));
    m_nativeConns.push_back(m_player->playbackCleared.connectScoped(alive, [this]() {
        m_mpris->setTrack({});
        if (m_runtimeIpcV2 != nullptr) {
            m_runtimeIpcV2->notifyCurrentTrackChanged(Track{});
        }
        m_armedFingerprintUri.clear();
        m_armedFingerprintTrack.reset();
        if (m_playback) m_playback->setPlaybackFingerprintTarget({});
        discardPendingRadioStart(/*emitEvent=*/true);
        clearDynamicQueueContinuation();
    }));
    m_nativeConns.push_back(m_player->queueReset.connectScoped(alive, [this]() {
        ++m_playbackIntent;
        ++m_transportIntent;
        if (!m_player->radioActive()) endRadioAutoplay();
        if (!m_settingDynamicQueue) {
            discardPendingRadioStart(/*emitEvent=*/true);
            clearDynamicQueueContinuation();
        }
    }));
    m_nativeConns.push_back(m_player->radioActiveChanged.connectScoped(alive, [this](bool active) {
        updateMprisCapabilities();
        if (active) {
            discardPendingRadioStart(/*emitEvent=*/true);
            clearDynamicQueueContinuation();
            startRadioAutoplay();
        } else endRadioAutoplay();
    }));
    m_nativeConns.push_back(m_player->queueUndoApplied.connectScoped(alive, [this](std::uint64_t opSeq) {
        handlePendingRadioUndoApplied(opSeq);
    }));
    m_nativeConns.push_back(m_player->queueEndedNaturally.connectScoped(alive, [this](const Track &track) {
        if (m_pendingRadioStart && m_pendingRadioStart->state == "pending"
            && !m_pendingRadioStart->userExplicitlyStopped
            && track.queueOccurrenceId == m_pendingRadioStart->seedOccurrenceId) {
            m_pendingRadioStart->pendingPlayOnArrival = true;
        }
    }));
    m_nativeConns.push_back(m_player->playbackStoppedExplicitly.connectScoped(alive, [this]() {
        if (m_pendingRadioStart) {
            m_pendingRadioStart->userExplicitlyStopped = true;
            m_pendingRadioStart->pendingPlayOnArrival = false;
        }
    }));
    const auto playbackIntentChanged = [this] {
        ++m_playbackIntent;
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
            if (!m_shutdownStarted && m_player) maybeTopUpDynamicQueue(m_player->queueIndex());
        });
    };
    const auto transportIntentChanged = [this, playbackIntentChanged] {
        ++m_transportIntent;
        playbackIntentChanged();
    };
    m_nativeConns.push_back(m_player->repeatModeChanged.connectScoped(
        alive, [transportIntentChanged](RepeatMode) { transportIntentChanged(); }));
    m_nativeConns.push_back(m_player->stopAfterChanged.connectScoped(alive, transportIntentChanged));
    m_nativeConns.push_back(m_player->shuffleModeChanged.connectScoped(
        alive, [transportIntentChanged](ShuffleMode) { transportIntentChanged(); }));
    m_nativeConns.push_back(m_player->queueChanged.connectScoped(alive, [this, playbackIntentChanged] {
        if (m_appendingContinuation || m_settingDynamicQueue) return;
        if (m_pendingRadioStart && m_player->activeUndoOpSeq() != 0
            && m_player->activeUndoOpSeq() == m_pendingRadioStart->initialUndoOpSeq) {
            return;
        }
        const auto &queue = m_player->queue();
        if (m_pendingRadioStart) {
            if (queue.empty() || m_player->indexOfOccurrence(m_pendingRadioStart->seedOccurrenceId) < 0) {
                discardPendingRadioStart(/*emitEvent=*/true);
            } else if (m_pendingRadioStart->state == "pending"
                       && (queue.size() != 1
                           || queue[0].queueOccurrenceId != m_pendingRadioStart->seedOccurrenceId)) {
                m_pendingRadioStart->editedSinceStart = true;
            }
        }
        const std::string tail = queue.empty() ? std::string{} : queue.back().queueOccurrenceId;
        bool dropContinuation = queue.empty() || (m_serviceRadio && m_serviceRadio->tail != tail);
        if (m_dynamicQueueContinuation) {
            if (m_dynamicQueueContinuation->kind == "finite") {
                const int lastFinite = lastFiniteOccurrenceIndex(*m_dynamicQueueContinuation);
                if (lastFinite < 0) {
                    dropContinuation = true;
                } else {
                    m_dynamicQueueContinuation->tail =
                        queue[static_cast<std::size_t>(lastFinite)].queueOccurrenceId;
                }
            } else if (m_dynamicQueueContinuation->tail != tail) {
                dropContinuation = true;
            }
        }
        if (dropContinuation) {
            clearDynamicQueueContinuation();
            if (!m_player->radioActive()) endRadioAutoplay();
        }
        if (!m_exhaustedTail.empty() && m_exhaustedTail != tail) {
            m_exhaustedTail.clear();
            m_exhaustedSeed.clear();
            m_exhaustedOrigin.clear();
            dynamicQueueStateChanged();
        }
        if (!m_player->radioActive()) playbackIntentChanged();
    }));
    m_nativeConns.push_back(m_player->currentIndexChanged.connectScoped(alive, [this, transportIntentChanged](int, bool user) {
        if (user) transportIntentChanged();
        else muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { maybeTopUpDynamicQueue(m_player->queueIndex()); });
    }));
    m_nativeConns.push_back(m_player->volumeChanged.connectScoped(alive, [this](double volume0To1) {
        const int percent = std::clamp(static_cast<int>(std::lround(volume0To1 * 100.0)), 0, 100);
        m_mpris->setVolume(static_cast<double>(percent) / 100.0);
        m_state->setSetting("volume", std::to_string(percent));
    }));
    m_nativeConns.push_back(m_playback->stateChanged.connectScoped(alive, [this](PlaybackBackend::State state) {
        const bool playing = state == PlaybackBackend::State::Playing;
        m_mpris->setPlaybackState(state);
        m_listenTracker->playbackStateChanged(playing);
        m_playEventRecorder->playbackStateChanged(playing);
        m_listenBrainzHub->playbackStateChanged(playing);
        if (m_lastFmScrobbler) {
            m_lastFmScrobbler->post([w = m_lastFmScrobbler, playing]() { w->playbackStateChanged(playing); });
        }
        updateMprisCapabilities();
        if (playing && m_player) {
            if (m_pendingRadioStart) {
                m_pendingRadioStart->pendingPlayOnArrival = false;
                m_pendingRadioStart->userExplicitlyStopped = false;
            }
            maybeTopUpDynamicQueue(m_player->queueIndex());
        } else {
            if (state == PlaybackBackend::State::Paused && m_pendingRadioStart) {
                m_pendingRadioStart->pendingPlayOnArrival = false;
            }
            ++m_playbackIntent;
            ++m_transportIntent;
        }
    }));
    m_nativeConns.push_back(m_playback->positionChanged.connectScoped(alive, [this](std::int64_t) {
        m_mpris->setPositionMs(std::max<std::int64_t>(0, m_playback->position()));
    }));
    m_nativeConns.push_back(m_playback->durationChanged.connectScoped(alive, [this](std::int64_t) {
        const std::int64_t dur = m_playback->duration();
        m_mpris->setDurationMs(dur);
        if (dur > 0) {
            if (m_player) m_player->backfillCurrentTrackDuration(dur);
            if (m_listenTracker) {
                const bool accountDuration = m_player
                    && (m_player->currentTrack().extensionAccountDisplayMask & Track::AccountDisplayDuration) != 0;
                const std::string supplierExt = m_player ? m_player->currentTrack().extensionAccountDisplayExtension : std::string{};
                const std::string supplierAcct = m_player ? m_player->currentTrack().extensionAccountDisplayAccount : std::string{};
                m_listenTracker->updateDuration(dur, accountDuration, supplierExt, supplierAcct);
            }
            if (m_runtimeIpcV2 != nullptr) {
                m_runtimeIpcV2->notifyDurationChanged(dur);
            }
        }
    }));
}

void AppCore::armPlaybackFingerprintIfNeeded(const Track &track,
                                             const muzaiten::domain::CoreStore *openedCore,
                                             std::string_view knownListingId)
{
    if (!m_playback) return;
    const auto disarm = [&] {
        m_armedFingerprintUri.clear();
        m_armedFingerprintTrack.reset();
        m_playback->setPlaybackFingerprintTarget({});
    };
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner || !track.hasServiceSource()) {
        disarm();
        return;
    }
    std::optional<MediaRef> ref;
    if (m_player && !m_player->activeSource().mediaPath.empty()) {
        ref = MediaRef::fromUri(m_player->activeSource().mediaPath);
    }
    if (!ref) {
        const auto route = serviceRouting()->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed) ref = MediaRef::fromUri(route.uri);
    }
    if (!ref) ref = MediaRef::fromUri(track.path);
    if (!ref) {
        disarm();
        return;
    }
    std::optional<muzaiten::domain::CoreStore> ownedCore;
    const muzaiten::domain::CoreStore *core = openedCore;
    std::string listingId(knownListingId);
    if (core == nullptr) {
        if (auto opened = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath())) {
            ownedCore.emplace(std::move(*opened));
            core = &*ownedCore;
        }
    }
    if (core != nullptr) {
        if (listingId.empty() && openedCore == nullptr) {
            const auto match = resolveExtensionObservation(*core, *serviceRouting(), track);
            listingId = match.listingId;
        }
        if (!listingId.empty()) {
            const auto indexed = core->hasIndexedChromaprint(listingId);
            if (indexed && *indexed) {
                disarm();
                return;
            }
        }
    }
    // Preload Chromaprint on the runtime thread before arming the backend so
    // the GStreamer sink caps pad probe never performs first-use dlopen().
    if (!muzaiten::features::AudioFingerprint::preload()) {
        disarm();
        return;
    }
    const std::string targetUri = ref->toUri();
    m_armedFingerprintUri = targetUri;
    m_armedFingerprintTrack = track;
    m_playback->setPlaybackFingerprintTarget(targetUri);
}

void AppCore::admitPlaybackFingerprintEvidence(const std::string &mediaUri, std::uint32_t algorithm,
                                               std::uint64_t durationMs, const std::vector<std::uint8_t> &rawFingerprint)
{
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner || !m_player) return;
    const std::string mediaUriStd = mediaUri;
    if (!isExtensionMedia(mediaUriStd) || algorithm != muzaiten::features::kChromaprintAlgorithm
        || durationMs == 0 || rawFingerprint.size() < 4 || rawFingerprint.size() % 4 != 0) {
        return;
    }
    const Track current = m_player->currentTrack();
    Track track;
    if (m_armedFingerprintTrack && m_armedFingerprintUri == mediaUri) {
        if (!m_armedFingerprintTrack->queueOccurrenceId.empty()
            && current.queueOccurrenceId == m_armedFingerprintTrack->queueOccurrenceId) {
            track = current;
        } else {
            track = *m_armedFingerprintTrack;
        }
    } else if (current.hasServiceSource()
               && (m_player->activeSource().mediaPath == mediaUriStd || current.path == mediaUriStd)) {
        track = current;
    } else {
        return;
    }
    if (track.durationMs <= 0) {
        track.durationMs = static_cast<std::int64_t>(durationMs);
        if (track.isPublicExtensionListing() && !m_player->activeSource().connectionId.empty()) {
            const auto &active = m_player->activeSource();
            const auto ref = MediaRef::fromUri(track.path);
            const std::string supplierExt = !active.extensionId.empty()
                ? active.extensionId
                : (ref ? ref->extensionId : std::string{});
            track.markAccountDisplayField(Track::AccountDisplayDuration, supplierExt, active.connectionId);
        }
    }

    const auto guardAlive = m_alive.token();
    admitExtensionTracks(m_alive.token(), {track},
        [guard = this, guardAlive, algorithm, durationMs, rawFingerprint](LocalFileAdmissionResult admitted) {
            if (!guardAlive || guard->m_shutdownStarted || !guard->m_catalogueOwner || !guard->m_selectedHistory) return;
            if (!admitted.error.empty() || admitted.items.empty()) return;
            const auto &item = admitted.items.front();
            if (!item.track || !item.track->localCatalogue || item.track->extensionListingId.empty()) return;

            const std::string listingId = item.track->extensionListingId;
            const std::string recordingId = item.track->localCatalogue->recording;
            muzaiten::musicdata::Bytes fpBytes(
                reinterpret_cast<const std::uint8_t *>(rawFingerprint.data()),
                reinterpret_cast<const std::uint8_t *>(rawFingerprint.data()) + rawFingerprint.size());

            muzaiten::domain::AdmitListingChromaprint cmd;
            cmd.listing = listingId;
            cmd.recording = recordingId;
            cmd.algorithm = algorithm;
            cmd.durationMs = durationMs;
            cmd.fingerprint = fpBytes;
            cmd.at = nowEpochMs();

            (void)guard->m_catalogueOwner->submit(guard->m_alive.token(), muzaiten::domain::CoreCommand{
                muzaiten::native::randomUuidV4(),
                std::move(cmd), {}},
                [guard, guardAlive, listingId, fpBytes](muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> res) {
                    if (!guardAlive || guard->m_shutdownStarted || !guard->m_catalogueOwner || !guard->m_selectedHistory) return;
                    if (!res || !res->evidenceId || res->evidenceId->empty()) return;
                    const std::string subjectEvId = *res->evidenceId;
                    const auto core = muzaiten::domain::CoreStore::open(guard->m_selectedHistory->corePath());
                    if (!core) return;
                    const auto peers = core->chromaprintLshCandidates(listingId, 64);
                    if (!peers || peers->empty()) return;
                    const auto subjectFrames = muzaiten::features::unpackRawFingerprint(fpBytes);
                    if (subjectFrames.empty()) return;

                    for (const auto &other : *peers) {
                        const auto otherFrames = muzaiten::features::unpackRawFingerprint(other.fingerprint);
                        if (otherFrames.empty()) continue;
                        const auto align = muzaiten::features::alignFingerprints(subjectFrames, otherFrames);
                        if (align.score < 8500 || align.overlapMs < 3000) continue;
                        muzaiten::domain::AdmitAudioMatch matchCmd;
                        matchCmd.subjectFile = listingId;
                        matchCmd.otherFile = other.fileId;
                        matchCmd.subjectFingerprintEvidence = subjectEvId;
                        matchCmd.otherFingerprintEvidence = other.evidenceId;
                        matchCmd.method = "chromaprint-lsh/1";
                        matchCmd.score = align.score;
                        matchCmd.overlapMs = align.overlapMs;
                        matchCmd.offsetMs = align.offsetMs;
                        matchCmd.allowAutoLink = true;
                        matchCmd.at = nowEpochMs();
                        (void)guard->m_catalogueOwner->submit(guard->m_alive.token(), muzaiten::domain::CoreCommand{
                            muzaiten::native::randomUuidV4(),
                            std::move(matchCmd), {}}, {});
                    }
                });
        });
}

void AppCore::setupScrobbleWiring()
{
    m_nativeConns.push_back(m_player->currentTrackChanged.connectScoped(m_alive.token(), [this](const Track &track, bool notifyScrobbler) {
        const std::string trackPathQ = track.path;
        if (!trackPathQ.empty()) {
            m_queueHeardPaths.insert(trackPathQ);
        }
        // Consume the attribution set by the preceding currentIndexChanged /
        // aboutToInjectLibraryTrack regardless of notifyScrobbler, so a silent
        // present/restore does not leave stale flags for the next real start.
        const bool userInitiated = m_nextStartUserInitiated;
        const bool injected = !m_injectedOccurrence.empty() && m_injectedOccurrence == track.queueOccurrenceId;
        const bool navigation = m_nextTransitionIsNavigation;
        m_injectedOccurrence.clear();
        m_nextTransitionIsNavigation = false;
        bool radioShuffleResynced = false;
        if (m_radioShuffleAwaitingInitialTrack
            && m_player->shuffleMode() == ShuffleMode::Radio
            && !m_player->radioActive()
            && !track.path.empty()) {
            syncRadioShuffleSession();
            radioShuffleResynced = !m_radioShuffleAwaitingInitialTrack;
        }
        // A silent present/restore (notifyScrobbler == false) must not open a
        // play event; only real track starts do. Consume transition attribution
        // anyway so it cannot leak into a later start.
        if (!notifyScrobbler) {
            return;
        }
        notifyScrobblersTrackStarted(track);
        const std::string source = (m_queueSession->generatedOccurrenceIds().contains(track.queueOccurrenceId)
                                || m_radioPickPaths.contains(trackPathQ))
            ? "radio"
            : (injected
                ? "library_shuffle"
                : (userInitiated ? "queue_manual" : "queue_auto"));
        m_currentPlayingSource = source;
        // Previous and direct row picks end the outgoing spin as navigation,
        // not as a skip/rejection. Next remains a genuine skip.
        m_playEventRecorder->trackStarted(
            track, userInitiated, source,
            navigation ? "navigated" : "skipped");
        // Advance the radio rolling context with every real track start while a
        // session is active: the seed, radio picks, and user-queued
        // interruptions alike (they all shape mood continuity).
        if (!radioShuffleResynced && m_radioSession
            && (m_player->radioActive() || m_radioShuffleSessionActive)) {
            m_radioSession->notePlayed(m_selectedHistory ? track : radioSources().withReleaseGroup(track));
            ++m_radioSessionRevision;
            saveRadioSessionState();
            reconcileRadioPendingState();
        }
    }));
}

bool AppCore::publishExternalControls()
{
    m_mpris->registerService();
    const bool ipcReady = setupIpcHandler();
    // Restored playback and due outbox work may launch helpers as soon as grants appear.
    m_extensions->beginApprovalChecks();
    return ipcReady;
}


bool AppCore::recordRatingEvent(const Track &track,
                                bool hadOldUserRating,
                                int oldUserRating0To100,
                                int oldEffectiveRating0To100,
                                int newRating0To100,
                                const std::string &sourceSurface, const std::string &annotation)
{
    if (!m_listenHistory && (!m_catalogueOwner || annotation.empty())) {
        return false;
    }

    ListenHistoryStore::RatingEvent event;
    event.occurredAtSecs = nowEpochSecs();
    event.track = track;
    event.hasOldUserRating = hadOldUserRating;
    event.oldUserRating0To100 = oldUserRating0To100;
    event.oldEffectiveRating0To100 = oldEffectiveRating0To100;
    event.newRating0To100 = newRating0To100;
    event.sourceSurface = sourceSurface;
    if (m_player != nullptr) {
        event.radioActive = m_player->radioActive();
        const bool activeSource = m_playback != nullptr
            && m_playback->hasSource()
            && m_playback->state() != PlaybackBackend::State::Stopped
            && m_playback->state() != PlaybackBackend::State::Error;
        if (activeSource) {
            const Track playing = m_player->currentTrack();
            event.playingTrackPath = playing.path;
            event.playingSource = playing.path.empty() ? std::string() : m_currentPlayingSource;
        }
    }
    if (m_historyWriter) return m_historyWriter->recordRatingEvent(event) != 0;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    auto value = object();
    const auto score = [](int rating) {
        return rating < 0 ? Value{} : Value{static_cast<std::uint64_t>(rating)};
    };
    setMember(value, "old_explicit", score(event.hasOldUserRating ? event.oldUserRating0To100 : -1));
    setMember(value, "old_effective", score(event.oldEffectiveRating0To100));
    setMember(value, "surface", stringValue(event.sourceSurface));
    setMember(value, "radio", Value{event.radioActive});
    if (!event.playingSource.empty()) setMember(value, "playing_source", stringValue(event.playingSource));
    if (!event.playingTrackPath.empty() && !m_acceptedPlayingListenId.empty())
        setMember(value, "listen", stringValue(m_acceptedPlayingListenId));
    const auto id = TypeId::mint("evidence").format();
    auto body = object();
    setMember(body, "id", stringValue(id));
    setMember(body, "subject", stringValue(annotation));
    setMember(body, "class", stringValue("private"));
    setMember(body, "kind", stringValue("rating-context/1"));
    setMember(body, "method", stringValue("runtime"));
    setMember(body, "at", Value{static_cast<std::uint64_t>(event.occurredAtSecs) * 1000});
    setMember(body, "attribution", object());
    setMember(body, "value", std::move(value));
    m_pendingRatingContextRecords.push_back({RecordKind::Evidence, encodeRecord(body)});
    pumpRatingContextRecords();
    return true;
}

void AppCore::pumpRatingContextRecords()
{
    using namespace muzaiten::domain;
    using muzaiten::musicdata::TypeId;
    if (m_ratingContextInFlight) return;
    if (m_pendingRatingContextRecords.empty()) {
        if (m_ratingContextDrained) {
            auto done = std::exchange(m_ratingContextDrained, {});
            done();
        }
        return;
    }
    if (!m_catalogueOwner) {
        m_pendingRatingContextRecords.clear();
        historyFailed("Generation owner is unavailable");
        if (m_ratingContextDrained) {
            auto done = std::exchange(m_ratingContextDrained, {});
            done();
        }
        return;
    }

    struct ContextBatch {
        std::vector<CatalogueItem> records;
        int busyRetries = 0;
    };
    auto batch = std::make_shared<ContextBatch>();
    std::size_t bytes = 0;
    while (!m_pendingRatingContextRecords.empty() && batch->records.size() < CatalogueBatch::maxRecords) {
        const std::size_t nextBytes = m_pendingRatingContextRecords.front().body.size();
        if (!batch->records.empty() && nextBytes > CatalogueBatch::maxBytes - bytes) break;
        bytes += nextBytes;
        batch->records.push_back(std::move(m_pendingRatingContextRecords.front()));
        m_pendingRatingContextRecords.pop_front();
    }

    m_ratingContextInFlight = true;
    auto submitBatch = std::make_shared<std::function<void()>>();
    const auto selfAlive = m_alive.token();
    *submitBatch = [self = this, selfAlive, batch, submitBatch]() {
        if (!selfAlive) {
            const auto finished = std::move(*submitBatch);
            return;
        }
        if (!self->m_catalogueOwner) {
            const auto finished = std::move(*submitBatch);
            self->m_ratingContextInFlight = false;
            self->m_pendingRatingContextRecords.clear();
            self->historyFailed("Generation owner is unavailable");
            self->pumpRatingContextRecords();
            return;
        }
        AdmitCatalogue commandBody;
        commandBody.records = batch->records;
        const auto id = TypeId::mint("evidence").format();
        auto sent = self->m_catalogueOwner->submit(self->m_alive.token(), CoreCommand{id, std::move(commandBody), {}},
            [self, selfAlive](CoreResult<CoreCommandOutcome> result) {
                if (!selfAlive) return;
                self->m_ratingContextInFlight = false;
                if (!result) self->historyFailed(result.error().detail);
                self->pumpRatingContextRecords();
            });
        if (!sent) {
            if (sent.error().code == CoreErrorCode::Busy && batch->busyRetries < 100) {
                ++batch->busyRetries;
                self->m_loop->scheduleAfter(std::chrono::milliseconds(10), [selfAlive, submitBatch] {
                    if (!selfAlive) {
                        const auto finished = std::move(*submitBatch);
                        return;
                    }
                    if (*submitBatch) (*submitBatch)();
                });
                return;
            }
            const auto finished = std::move(*submitBatch);
            self->m_ratingContextInFlight = false;
            self->historyFailed(sent.error().detail);
            self->pumpRatingContextRecords();
            return;
        }
        const auto finished = std::move(*submitBatch);
    };
    (*submitBatch)();
}

void AppCore::recordUserQueueRemovals(const std::vector<int> &rows)
{
    if (m_player == nullptr || (!m_listenHistory && !m_selectedHistory) || rows.empty()) {
        return;
    }

    const auto &queue = m_player->queue();
    if (queue.empty()) {
        return;
    }

    std::vector<int> sortedRows = rows;
    std::sort(sortedRows.begin(), sortedRows.end());
    sortedRows.erase(std::unique(sortedRows.begin(), sortedRows.end()), sortedRows.end());

    const std::int64_t nowSecs = nowEpochSecs();
    const bool radioActive = m_player->radioActive() || m_radioShuffleSessionActive;
    for (int row : sortedRows) {
        if (row < 0 || row >= static_cast<int>(queue.size())) {
            continue;
        }
        const Track &track = queue[static_cast<std::size_t>(row)];
        if (track.path.empty()) {
            continue;
        }
        const std::string trackPathQ = track.path;

        ListenHistoryStore::QueueRemovalEvent event;
        event.occurredAtSecs = nowSecs;
        event.track = track;
        event.wasRadioPick = m_radioPickPaths.contains(trackPathQ);
        event.wasUnheard = !m_queueHeardPaths.contains(trackPathQ);
        event.radioActive = radioActive;
        if (m_selectedHistory) {
            recordSelectedHistoryEvent("org.muzaiten.queue-removal/1", muzaiten::native::Json{
                {"occurred_at", static_cast<int64_t>(event.occurredAtSecs)},
                {"track", ListenHistoryStore::trackSnapshot(track)},
                {"recording", track.localCatalogue ? track.localCatalogue->recording : std::string()},
                {"occurrence", track.queueOccurrenceId},
                {"was_radio_pick", event.wasRadioPick},
                {"was_unheard", event.wasUnheard},
                {"radio_active", event.radioActive},
            });
        } else {
            m_historyWriter->recordQueueRemoval(event);
        }

        if (event.wasRadioPick) {
            m_radioPickPaths.erase(trackPathQ);
        }
    }
}

void AppCore::restorePlaybackModes()
{
    const int volume = std::clamp(parseIntOr(m_state->setting("volume", "100"), 100), 0, 100);
    m_player->setVolume(static_cast<double>(volume) / 100.0);
    m_player->setLibraryShufflePercent(std::clamp(
        parseIntOr(m_state->setting("playback.libraryShufflePercent", "20"), 20), 0, 100));
    m_player->setRadioShufflePercent(std::clamp(
        parseIntOr(m_state->setting("playback.radioShufflePercent", "80"), 80), 0, 100));
    m_player->setRepeatMode(repeatModeFromString(m_state->setting("playback.repeatMode")));
    m_player->setShuffleMode(shuffleModeFromString(m_state->setting("playback.shuffleMode")));
    m_mpris->setRepeatMode(m_player->repeatMode());
    m_mpris->setShuffleMode(m_player->shuffleMode());
}

void AppCore::restoreSavedPlayback()
{
    if (m_resumeDone) return;
    m_resumeDone = true;
    m_playbackStateKeeper->restore();
}

void AppCore::saveAdoptedSharedEndpoint(const std::string &name, const std::string &label)
{
    PlaybackProfile profile = m_activePlaybackProfile;
    profile.sharedEndpoint = name;
    profile.sharedEndpointLabel = label;
    if (!saveActivePlaybackProfile(profile)) {
        muzaiten::native::logWarnf("muzaiten: could not save mixer-chosen output: %s", (m_playbackProfileSaveError).c_str());
    }
}

bool AppCore::saveActivePlaybackProfile(const PlaybackProfile &profile)
{
    // Playback and the next DSD start use the current choice even if the store
    // cannot save it for a future process.
    m_activePlaybackProfile = profile;
    if (!m_database->setSetting("playback.profile", playbackProfileToJson(profile))) {
        m_playbackProfileSaveError = m_database->lastError();
        return false;
    }
    m_playbackProfileSaveError.clear();
    return true;
}

void AppCore::updateMprisCapabilities()
{
    const int row = m_player->queueIndex();
    const int rows = static_cast<int>(m_player->queue().size());
    // The same choices PlayerCore::next() has: Radio extends the queue,
    // Repeat all starts it over, and shuffle draws a row not heard yet or, in
    // its library modes, a song from outside the queue.
    bool canGoNext = row >= 0 && row < rows
        && (m_player->radioActive() || m_player->repeatMode() == RepeatMode::All);
    if (row >= 0 && !canGoNext) {
        switch (m_player->shuffleMode()) {
        case ShuffleMode::Off:
            canGoNext = row + 1 < rows;
            break;
        case ShuffleMode::Queue:
            canGoNext = m_player->shuffleHasPendingRows();
            break;
        case ShuffleMode::Library:
            canGoNext = m_player->shuffleHasPendingRows() || m_player->libraryShufflePercent() > 0;
            break;
        case ShuffleMode::Radio:
            canGoNext = m_player->shuffleHasPendingRows() || m_player->radioShufflePercent() > 0;
            break;
        }
    }
    m_mpris->setQueueCapabilities(row > 0, canGoNext,
                                  m_playback->hasSource() || !m_player->queue().empty());
}

void AppCore::notifyScrobblersTrackStarted(const Track &track)
{
    m_playingListenId.clear();
    m_acceptedPlayingListenId.clear();
    m_listenTracker->trackStarted(track, m_playback->state() == PlaybackBackend::State::Playing);
    m_listenBrainzHub->trackStarted(track);
    if (m_lastFmScrobbler) {
        m_lastFmScrobbler->post([w = m_lastFmScrobbler, track]() { w->trackStarted(track); });
    }
}

void AppCore::resumeScrobblers(const Track &track, std::int64_t elapsedMs, bool playing)
{
    m_playingListenId.clear();
    m_acceptedPlayingListenId.clear();
    std::int64_t heardMs = elapsedMs;
    if (const auto restored = m_playbackStateKeeper
            ? m_playbackStateKeeper->takeRestoredListenState(track)
            : std::nullopt) {
        heardMs = restored->heardMs.value_or(elapsedMs);
        m_listenTracker->resumeTrack(track, elapsedMs, playing, *restored);
    } else {
        m_listenTracker->resumeTrack(track, elapsedMs, playing);
    }
    m_playEventRecorder->resumeTrack(track, heardMs, playing, "resume");
    m_listenBrainzHub->resumeTrack(track, elapsedMs, playing);
    if (m_lastFmScrobbler) {
        m_lastFmScrobbler->post([w = m_lastFmScrobbler, track, elapsedMs, playing]() {
            w->resumeTrack(track, elapsedMs, playing);
        });
    }
}


ScrobbleBackfill::LibraryIndex AppCore::buildLibraryIndex() const
{
    ScrobbleBackfill::LibraryIndex index;
    if (m_database == nullptr) {
        return index;
    }
    const auto rows = m_database->trackMatchRows();
    index.byRecordingMbid.reserve(rows.size());
    index.byArtistTitle.reserve(rows.size());
    for (const auto &[path, artist, title, recordingMbid] : rows) {
        if (!recordingMbid.empty()) {
            index.byRecordingMbid[recordingMbid] = path;
        }
        index.byArtistTitle[ScrobbleBackfill::foldedArtistTitleKey(artist, title)] = path;
    }
    return index;
}

std::string AppCore::startBackfill(const std::string &service)
{
    if (m_stores.legacyBridge()) return "legacy-delivery-dormant";
    const std::string normalized = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(service));
    if (normalized != "listenbrainz" && normalized != "lastfm") {
        return "unknown-service";
    }
    if (m_backfillRunning || m_backfillCredentialPending) {
        return "already-running";
    }
    m_backfillResumePending = false;
    if (normalized == "listenbrainz") return startListenBrainzBackfill(true);

    const ScrobbleBackfill::LibraryIndex index = buildLibraryIndex();
    const StoreFile history = legacyHistoryFile();
    const std::string username = 
        muzaiten::native::trimUnicode(m_scrobbleSessions->status(ScrobbleDestinationConfig::lastFmId()).account);
    const std::string apiKey = resolvedLastFmCredentials().first;
    if (username.empty() || apiKey.empty()) {
        return "missing-credentials";
    }
    m_backfillRunning = true;
    m_backfillStatus = BackfillStatus{};
    m_backfillStatus.service = ListenHistoryStore::LastFm;
    m_backfillStatus.running = true;
    backfillStatusChanged();
    if (m_scrobbleBackfill) {
        m_scrobbleBackfill->post([w = m_scrobbleBackfill, apiKeyStd = apiKey,
                                  usernameStd = username, history, index]() {
            w->startLastFmCountSync(apiKeyStd, usernameStd, history, index);
        });
    }
    return "started";
}

std::string AppCore::startListenBrainzBackfill(bool manual)
{
    if (m_stores.legacyBridge()) return "legacy-delivery-dormant";
    using Result = ScrobbleSessions::Result;
    const auto id = ScrobbleDestinationConfig::listenBrainzId();
    const auto permit = m_scrobbleSessions->epoch(id);
    const auto request = ++m_backfillRequest;
    const auto answer = std::make_shared<std::string>("checking-credentials");
    m_backfillCredentialPending = true;
    backfillStatusChanged();
    m_scrobbleSessions->read(id, [this, id, answer, manual, request, permit](Result result, std::string_view token) {
        if (request != m_backfillRequest || m_shutdownStarted) return;
        m_backfillCredentialPending = false;
        if (!scrobbleCurrent(permit)) {
            backfillStatusChanged();
            if (std::exchange(m_backfillResumePending, false)
                && !m_scrobbleSessions->busy(id)
                && !m_removingScrobblers.contains(id)) {
                maybeAutoResumeListenBrainzBackfill();
            }
            return;
        }
        if (result != Result::Ok) {
            *answer = result == Result::Missing ? "missing-credentials"
                                                : "credential-storage-unavailable";
            if (manual) {
                m_backfillStatus = BackfillStatus{};
                m_backfillStatus.service = ListenHistoryStore::ListenBrainz;
                m_backfillStatus.lastMessage = result == Result::Missing
                    ? "Set a ListenBrainz token first"
                    : "ListenBrainz credential storage is unavailable. Check the Scrobblers panel.";
            }
            backfillStatusChanged();
            return;
        }
        if (manual) setBackfillMeta(ScrobbleBackfill::CanceledMetaKey, {});
        m_backfillRunning = true;
        m_backfillStatus = BackfillStatus{};
        m_backfillStatus.service = ListenHistoryStore::ListenBrainz;
        m_backfillStatus.running = true;
        backfillStatusChanged();
        auto *worker = m_scrobbleBackfill;
        if (worker) {
            worker->post([worker, tokenStr = std::string(token), history = legacyHistoryFile(), index = buildLibraryIndex(), permit]() {
                worker->startListenBrainzImport(tokenStr, history, index, permit);
            });
        }
        *answer = "started";
    });
    return *answer;
}

void AppCore::cancelBackfill()
{
    ++m_backfillRequest;
    const bool wasCredentialPending = std::exchange(m_backfillCredentialPending, false);
    m_backfillResumePending = false;
    const bool cancelingLastFm = !wasCredentialPending
        && m_backfillRunning
        && m_backfillStatus.service == ListenHistoryStore::LastFm;
    // Write the ListenBrainz canceled marker from the main thread's own store
    // instance so it survives even if the app quits before the worker
    // acknowledges the abort, without poisoning ListenBrainz when canceling
    // a Last.fm sync.
    if (!cancelingLastFm) {
        setBackfillMeta(ScrobbleBackfill::CanceledMetaKey, "1");
    }
    if (wasCredentialPending) {
        backfillStatusChanged();
    }
    if (m_scrobbleBackfill) m_scrobbleBackfill->post([w = m_scrobbleBackfill]() { w->abort(); });
}

std::string AppCore::resetBackfill(const std::string &service)
{
    const std::string normalized = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(service));
    if (normalized != "listenbrainz" && normalized != "lastfm") {
        return "unknown-service";
    }
    // Refuse mid-run or while loading credentials: the worker owns the live
    // cursor/marker, so clearing it now would race the import.
    if (m_backfillRunning || m_backfillCredentialPending) {
        return "already-running";
    }
    if (!m_listenHistory && !m_delivery) return "history-unavailable";
    if (normalized == "listenbrainz") {
        setBackfillMeta(ScrobbleBackfill::CompletedMetaKey, {});
        setBackfillMeta(ScrobbleBackfill::CanceledMetaKey, {});
        setBackfillMeta(ScrobbleBackfill::OldestTsMetaKey, {});
    } else {
        setBackfillMeta(ScrobbleBackfill::LastFmSyncedMetaKey, {});
    }
    return "reset";
}

void AppCore::maybeAutoResumeListenBrainzBackfill()
{
    if (m_shutdownStarted) return;
    if (m_demo) return;
    if (m_backfillRunning || m_backfillCredentialPending || !canResumeListenBrainzBackfill()) return;
    muzaiten::native::logInfof("scrobble-backfill: resuming interrupted ListenBrainz import");
    startListenBrainzBackfill(false);
}

