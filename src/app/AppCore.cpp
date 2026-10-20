#include "app/AppCore.h"
#include "app/StartupStorage.h"
#include <QScopedValueRollback>
#include <QStatusBar>
#include <QTextStream>

#include "app/AppPaths.h"
#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "db/WalCheckpointer.h"
#include "features/FeatureStore.h"
#include "features/QualityRank.h"
#include "features/SongIdentity.h"
#include "fs/LinkRoot.h"
#include "ipc/IpcServer.h"
#include "mpris/MprisService.h"
#include "playback/AudioDeviceControl.h"
#include "playback/DirectDeviceResolver.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/PlaybackBackend.h"
#include "playback/PlaybackProfileJson.h"
#include "player/PlayerCore.h"
#include "reco/AffinityPool.h"
#include "reco/ArtistRadio.h"
#include "reco/RadioFilters.h"
#include "reco/RadioMix.h"
#include "reco/RadioProfile.h"
#include "reco/RadioSession.h"
#include "reco/ReasonText.h"
#include "reco/TrackScorer.h"
#include "scanner/ArtworkCache.h"
#include "scrobble/LastFmCredentials.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/PlayEventRecorder.h"
#include "scrobble/ScrobbleBackfill.h"
#include "ui/MainWindow.h"
#include "ui/QueueSnapshotStore.h"

#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMenu>
#include <QProcess>
#include <QStandardPaths>
#include <QSystemTrayIcon>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QtConcurrentRun>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {

RepeatMode repeatModeFromString(const QString &value)
{
    if (value == QStringLiteral("all")) {
        return RepeatMode::All;
    }
    if (value == QStringLiteral("one")) {
        return RepeatMode::One;
    }
    return RepeatMode::Off;
}

ShuffleMode shuffleModeFromString(const QString &value)
{
    if (value == QStringLiteral("queue")) {
        return ShuffleMode::Queue;
    }
    if (value == QStringLiteral("library")) {
        return ShuffleMode::Library;
    }
    if (value == QStringLiteral("radio")) {
        return ShuffleMode::Radio;
    }
    return ShuffleMode::Off;
}

QString repeatModeToString(RepeatMode mode)
{
    switch (mode) {
    case RepeatMode::All:
        return QStringLiteral("all");
    case RepeatMode::One:
        return QStringLiteral("one");
    case RepeatMode::Off:
        break;
    }
    return QStringLiteral("off");
}

QString shuffleModeToString(ShuffleMode mode)
{
    switch (mode) {
    case ShuffleMode::Queue:
        return QStringLiteral("queue");
    case ShuffleMode::Library:
        return QStringLiteral("library");
    case ShuffleMode::Radio:
        return QStringLiteral("radio");
    case ShuffleMode::Off:
        break;
    }
    return QStringLiteral("off");
}

std::optional<Database::TrackFlag> trackFlagFromName(const QString &flag)
{
    if (flag == QStringLiteral("never_radio")) {
        return Database::TrackFlag::NeverRadio;
    }
    if (flag == QStringLiteral("no_learn")) {
        return Database::TrackFlag::NoLearn;
    }
    return std::nullopt;
}

// The IPC answer to an artist, mix or taste-seed radio start. Inside an IPC
// request the answer waits for the start's outcome ("started", the given
// unavailable word, or "canceled" when a later start or Stop superseded it);
// a direct call is answered "started" as soon as the start is accepted.
class DeferredRadioReply {
public:
    DeferredRadioReply(IpcServer *ipc, QString key, QString unavailable)
        : m_reply(ipc != nullptr ? ipc->deferReply() : IpcServer::Reply{})
        , m_key(std::move(key))
        , m_unavailable(std::move(unavailable))
    {
    }

    AppCore::RadioStartHooks hooks() const
    {
        if (!m_reply) {
            return {};
        }
        AppCore::RadioStartHooks hooks;
        hooks.finished = [reply = m_reply, key = m_key, unavailable = m_unavailable](
                             AppCore::RadioStartOutcome outcome) {
            QString word = QStringLiteral("started");
            if (outcome == AppCore::RadioStartOutcome::Unavailable) {
                word = unavailable;
            } else if (outcome == AppCore::RadioStartOutcome::Canceled) {
                word = QStringLiteral("canceled");
            }
            reply(QJsonObject{{key, word}});
        };
        return hooks;
    }

    QJsonObject accepted() const { return QJsonObject{{m_key, QStringLiteral("started")}}; }

    QJsonObject refused(const QString &word) const
    {
        const QJsonObject payload{{m_key, word}};
        if (m_reply) {
            m_reply(payload);
        }
        return payload;
    }

private:
    IpcServer::Reply m_reply;
    QString m_key;
    QString m_unavailable;
};

// Radio settings defaults/limits (plans/music-recommendation-plan.md, "Batch
// radio queue"). batchSize == 1 must reproduce the pre-batch, pure-JIT
// behaviour exactly -- see AppCore::startRadio/appendRadioBatch.
constexpr int kDefaultRadioExploration = 30;
constexpr int kDefaultRadioBatchSize = 15;
constexpr int kAdventurousExploration = 85;
constexpr int kDefaultRadioRefillThreshold = 5;

// Lets startup I/O settle before the index run reads the whole `files` table.
constexpr int kFeatureIndexMaintenanceDelayMs = 2000;

QSet<QString> stringSetFromJson(const QJsonValue &value)
{
    QSet<QString> strings;
    const QJsonArray array = value.toArray();
    strings.reserve(array.size());
    for (const QJsonValue &item : array) {
        const QString text = item.toString();
        if (!text.isEmpty()) {
            strings.insert(text);
        }
    }
    return strings;
}

QJsonObject trackJson(const Track &track, int index = -1)
{
    QJsonObject json{
        {QStringLiteral("path"), track.path},
        {QStringLiteral("title"), track.title.isEmpty() ? track.filename : track.title},
        {QStringLiteral("artist"), track.artistName},
        {QStringLiteral("album"), track.albumTitle},
        {QStringLiteral("duration"), std::round(static_cast<double>(track.durationMs) / 10.0) / 100.0},
    };
    if (index >= 0) {
        json.insert(QStringLiteral("index"), index);
    }
    if (track.effectiveRating0To100 >= 0) {
        json.insert(QStringLiteral("rating"), track.effectiveRating0To100);
    }
    return json;
}

QJsonArray reasonComponentsJson(const QList<TrackScorer::Component> &components)
{
    QJsonArray array;
    for (const TrackScorer::Component &component : components) {
        array.append(QJsonObject{
            {QStringLiteral("name"), component.name},
            {QStringLiteral("value"), component.value},
        });
    }
    return array;
}

} // namespace

AppCore::AppCore(QObject *parent)
    : AppCore(nullptr, parent)
{
}

AppCore::AppCore(PlaybackBackend *backend, QObject *parent)
    : QObject(parent)
{
    const auto health = StartupStorage::inspect();
    if (!health.ok()) throw StartupStorage::Failure(health);
    for (const auto &issue : health.issues) {
        m_storageWarnings.append(QStringLiteral("%1: %2 (%3)").arg(issue.store, issue.error, issue.path));
    }
    m_database = std::make_unique<Database>(QStringLiteral("main-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    if (!m_database->open(databasePath())) {
        StartupStorage::fail(QStringLiteral("library"), databasePath(), m_database->lastError());
    }
    // Opening a current library writes nothing, and the WAL is removed when the
    // last connection closes: without a frame here, the session's first rating
    // would pay the fresh WAL's syncs. Failing it only leaves them to that write.
    m_database->writeWalFrame();
    m_radioBatchSize = std::clamp(
        m_database->setting(QStringLiteral("radio.batchSize"), QString::number(kDefaultRadioBatchSize)).toInt(),
        1, 100);
    m_radioRefillThreshold = std::clamp(
        m_database->setting(QStringLiteral("radio.refillThreshold"),
                            QString::number(kDefaultRadioRefillThreshold)).toInt(),
        0, 100);

    m_playlistDb = std::make_unique<PlaylistDatabase>(QStringLiteral("playlists-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    if (!m_playlistDb->open(playlistDatabasePath())) {
        StartupStorage::fail(QStringLiteral("playlists"), playlistDatabasePath(), m_playlistDb->lastError());
    }

    const QString statePath = QDir(AppPaths::stateDir()).filePath(QStringLiteral("state.sqlite"));
    m_state = std::make_unique<SettingsStore>(statePath);
    if (!m_state->isOpen()) StartupStorage::fail(QStringLiteral("state"), statePath, m_state->lastError());
    m_listenHistory = std::make_unique<ListenHistoryStore>(listenHistoryPath());
    if (!m_listenHistory->isOpen()) StartupStorage::fail(QStringLiteral("history"), listenHistoryPath(), m_listenHistory->lastError());
    // Rating, volume, queue, radio pick and play-event writes commit on this
    // thread; checkpointing their WALs here would stall the interactive write
    // that happens to cross the threshold. The scan writer's own library
    // connection keeps its automatic checkpoints.
    m_walCheckpointer = std::make_unique<WalCheckpointer>();
    if (m_walCheckpointer->watch(databasePath())) m_database->disableAutoCheckpoint();
    if (m_walCheckpointer->watch(statePath)) m_state->disableAutoCheckpoint();
    if (m_walCheckpointer->watch(listenHistoryPath())) m_listenHistory->disableAutoCheckpoint();
    sweepOrphanScrobbleTokens();
    AppPaths::writeDefaultConfigIfMissing();
    m_radioProfileStore.load(m_database->setting(QStringLiteral("radio.scoringWeights")).toUtf8());

    const bool artworkUnavailable = std::ranges::any_of(health.issues, [](const auto &issue) { return issue.store == QStringLiteral("artwork"); });
    m_artworkCache = std::make_unique<ArtworkCache>(artworkUnavailable ? QString()
        : QDir(AppPaths::cacheDir()).filePath(QStringLiteral("artwork.sqlite")));
    connect(m_artworkCache.get(), &ArtworkCache::cacheUnavailable, this, [this](const QString &path, const QString &error) {
        const QString warning = QStringLiteral("Artwork cache unavailable: %1 (%2)").arg(error, path);
        m_storageWarnings.append(warning);
        QTextStream(stderr) << "storage warning: " << warning << '\n';
        if (m_window != nullptr) m_window->statusBar()->showMessage(warning, 15000);
    });
    QMetaObject::invokeMethod(m_artworkCache.get(), "reportStatus", Qt::QueuedConnection);

    m_features = std::make_unique<FeatureStore>(featuresPath());
    if (QFileInfo::exists(featuresPath()) && !m_features->isOpen()) {
        m_storageWarnings.append(QStringLiteral("Analysis features unavailable: %1").arg(featuresPath()));
    }
    // Only a store with the writer's own schema: `indexes` refuses any other,
    // and the next analysis run migrates it and creates the indexes itself.
    if (m_features->schemaVersion() == FeatureStore::maximumSchemaVersion && !m_features->missingIndexes().isEmpty()) {
        QTimer::singleShot(kFeatureIndexMaintenanceDelayMs, this, &AppCore::maintainFeatureIndexes);
    }
    m_player = new PlayerCore(backend != nullptr ? backend : new GStreamerPlaybackBackend(), this);
    m_playback = m_player->backend();
    // Every direct open asks which card the profile's identity names now. The
    // resolver lives as long as playback does, window or not.
    if (backend == nullptr) {
        m_directDevices = new DirectDeviceResolver(this);
        m_playback->setDirectDeviceCheck([this](const QString &stableId, const QString &savedDevice) {
            const AudioDeviceControl::DirectTarget target = m_directDevices->resolve(stableId, savedDevice);
            PlaybackBackend::DirectDevice device;
            device.available = target.status != AudioDeviceControl::DirectTarget::Status::Unavailable
                && !target.hwPath.isEmpty();
            device.hwPath = target.hwPath;
            device.label = target.status == AudioDeviceControl::DirectTarget::Status::Resolved
                ? target.description : QString();
            return device;
        });
        connect(m_directDevices, &DirectDeviceResolver::cardsChanged, m_playback, &PlaybackBackend::retryDirectDevice);
    }
    connect(m_playback, &PlaybackBackend::sharedEndpointChosenExternally, this, &AppCore::saveAdoptedSharedEndpoint);
    // Apply the saved output before anything can start playback (IPC, MPRIS,
    // a tray start): the window may not exist yet, or ever. The window loads
    // the same profile and finds nothing to change.
    {
        PlaybackProfile profile = playbackProfileFromJson(m_database->setting(QStringLiteral("playback.profile")));
        if (m_directDevices != nullptr && profile.mode == QStringLiteral("bit-perfect") && !profile.deviceId.isEmpty()) {
            const AudioDeviceControl::DirectTarget target = m_directDevices->resolve(profile.deviceId, profile.device);
            if (target.status == AudioDeviceControl::DirectTarget::Status::Resolved) {
                profile.device = target.hwPath;
            }
        }
        m_activePlaybackProfile = profile;
        m_playback->setProfile(profile);
    }
    m_player->setPlaybackStartPlanner([this](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (!isDsdTrack(track)) return plan;

        const auto skip = [](const QString &reason) {
            PlayerCore::PlaybackStartPlan rejected;
            rejected.action = PlayerCore::PlaybackStartPlan::Action::Skip;
            rejected.reason = reason;
            return rejected;
        };
        const PlaybackBackend::DsdSupport support = m_playback->dsdSupport();
        if (track.codec.compare(QStringLiteral("dff"), Qt::CaseInsensitive) == 0) {
            return skip(QStringLiteral("DFF/DSDIFF playback isn't supported by the installed GStreamer plugins (DSF only)"));
        }

        const PlaybackProfile &profile = m_activePlaybackProfile;
        if (profile.mode != QStringLiteral("bit-perfect") && profile.allowResample) {
            if (support.pcmDecode) return plan;
            return skip(QStringLiteral("DSD PCM playback needs gst-plugins-bad and gst-libav"));
        }
        if (!support.nativePassthrough) {
            return skip(QStringLiteral("Native DSD playback needs gst-plugins-bad and gst-libav"));
        }

        QString device = profile.device;
        if (profile.mode != QStringLiteral("bit-perfect")) {
            if (profile.deviceId.isEmpty()) {
                return skip(QStringLiteral("Choose a direct output device in Playback → Output profile before native DSD playback"));
            }
            const auto dev = AudioDeviceControl::findByStableId(profile.deviceId);
            if (!dev || dev->hwPath.isEmpty()) {
                return skip(QStringLiteral("The configured native DSD device is no longer available"));
            }
            device = dev->hwPath;
            if (dev->heldByPipeWire() && !m_window && m_windowCreatedOnce) {
                qInfo("muzaiten: native DSD takeover needs an open window; skipping the track");
                return skip(QStringLiteral("Open the window to approve native DSD device takeover"));
            }
            plan.device = device;
            plan.action = dev->heldByPipeWire()
                ? PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover
                : PlayerCore::PlaybackStartPlan::Action::NativeDsd;
            return plan;
        }

        if (device.isEmpty() && profile.deviceId.isEmpty()) {
            return skip(QStringLiteral("Choose a bit-perfect output device before native DSD playback"));
        }
        const AudioDeviceControl::DirectTarget target =
            m_directDevices->resolve(profile.deviceId, device);
        plan.action = PlayerCore::PlaybackStartPlan::Action::NativeDsd;
        plan.device = target.hwPath.isEmpty() ? device : target.hwPath;
        return plan;
    });
    m_player->setPathResolver([this](const Track &track) {
        if (track.path.isEmpty()) {
            return QString();
        }
        const PathResolver resolver(m_database->linkRoots());
        const PathResolution resolution = resolver.resolveLocalPath(track.path, PathUse::Read);
        return resolution.preferredPath;
    });
    m_player->setRandomTrackProvider([this](int count, const QSet<QString> &excludePaths) {
        return m_database ? m_database->randomTracks(count, excludePaths) : QVector<Track>{};
    });

    m_queueSession = new QueueSnapshotStore(*m_player, *m_database, *m_playlistDb, *m_state, this);
    m_mpris = new MprisService(this, false);
    m_mpris->setDatabase(m_database.get());

    m_listenTracker = new ListenTracker(this);
    connect(m_listenTracker, &ListenTracker::listenReached, this, [this](const Track &track, qint64 startedAtSecs) {
        // Only destinations enabled at this moment are owed the listen; one
        // enabled later must not inherit history it never saw.
        const ScrobbleDestinationSet destinations = scrobbleDestinations();
        QStringList owed;
        for (const ScrobbleDestination &destination : destinations.items) {
            if (destination.enabled) {
                owed << destination.id;
            }
        }
        m_listenHistory->recordListen(track, startedAtSecs, owed);
        // Poke every destination the listen is owed to, by type rather than by
        // reserved id: a custom server is owed its delivery as promptly as the
        // official one, not whenever its retry timer next comes around.
        for (const ScrobbleDestination &destination : destinations.items) {
            if (!destination.enabled) {
                continue;
            }
            if (destination.type == ScrobbleDestination::Type::LastFm) {
                QMetaObject::invokeMethod(m_lastFmScrobbler, "uploadBacklog", Qt::QueuedConnection);
            } else {
                m_listenBrainzHub->uploadBacklog(destination.id);
            }
        }
    });

    m_playEventRecorder = new PlayEventRecorder(this);
    connect(m_playEventRecorder, &PlayEventRecorder::playEventReady, this,
            [this](ListenHistoryStore::PlayEvent event) {
                m_listenHistory->recordPlayEvent(event);
            });
    // Seed the recorder with the current shuffle mode and keep it in sync so the
    // value at each track start is stamped into that track's play event.
    m_playEventRecorder->setShuffleMode(shuffleModeToString(m_player->shuffleMode()));
    connect(m_player, &PlayerCore::shuffleModeChanged, this, [this](ShuffleMode mode) {
        m_playEventRecorder->setShuffleMode(shuffleModeToString(mode));
        syncRadioShuffleSession();
    });
    connect(m_player, &PlayerCore::currentIndexChanged, this, [this](int, bool userInitiated) {
        m_nextStartUserInitiated = userInitiated;
        // currentTrackChanged follows this signal synchronously and advances
        // the radio session's rolling context. Queue the refill check so its
        // worker snapshot includes the track that just became current.
        QTimer::singleShot(0, this, [this]() { maybeTopUpRadioQueue(); });
    });
    connect(m_player, &PlayerCore::queueChanged, this, [this]() {
        if (m_player != nullptr && m_player->radioActive()) {
            ++m_radioQueueRevision;
        }
        reconcileRadioPendingState();
    });
    connect(m_player, &PlayerCore::queueReset, this, [this]() {
        if (m_player != nullptr && m_player->radioActive()) {
            ++m_radioQueueRevision;
        }
        reconcileRadioPendingState();
    });
    connect(m_player, &PlayerCore::aboutToNavigateWithoutRejecting, this, [this]() {
        m_nextTransitionIsNavigation = true;
    });
    connect(m_player, &PlayerCore::aboutToInjectLibraryTrack, this, [this](const Track &) {
        m_nextStartInjected = true;
    });
    connect(m_player, &PlayerCore::trackFinished, m_playEventRecorder,
            &PlayEventRecorder::trackFinishedNaturally);
    connect(m_player, &PlayerCore::playbackCleared, m_playEventRecorder,
            &PlayEventRecorder::playbackCleared);
    connect(m_player, &PlayerCore::playbackCleared, this, [this]() {
        m_currentPlayingSource.clear();
    });
    connect(qApp, &QCoreApplication::aboutToQuit, m_playEventRecorder,
            &PlayEventRecorder::flushSessionEnd);
    connect(qApp, &QCoreApplication::aboutToQuit, this, [this]() {
        saveRadioSessionState();
    });

    m_listenBrainzHub = new ListenBrainzHub(this);

    m_lastFmThread = new QThread(this);
    m_lastFmScrobbler = new LastFmScrobbler;
    m_lastFmScrobbler->moveToThread(m_lastFmThread);
    connect(m_lastFmThread, &QThread::finished, m_lastFmScrobbler, &QObject::deleteLater);
    m_lastFmThread->start();

    // LibraryIndex crosses the thread boundary via QueuedConnection.
    qRegisterMetaType<ScrobbleBackfill::LibraryIndex>();
    m_scrobbleBackfillThread = new QThread(this);
    m_scrobbleBackfill = new ScrobbleBackfill;
    m_scrobbleBackfill->moveToThread(m_scrobbleBackfillThread);
    connect(m_scrobbleBackfillThread, &QThread::finished, m_scrobbleBackfill, &QObject::deleteLater);
    connect(m_scrobbleBackfill, &ScrobbleBackfill::progress, this,
            [this](const QString &source, int processed, int inserted, qint64 reachedTs, qint64 total) {
                m_backfillStatus.service = source;
                m_backfillStatus.running = true;
                m_backfillStatus.processed = processed;
                m_backfillStatus.inserted = inserted;
                m_backfillStatus.reachedTs = reachedTs;
                m_backfillStatus.totalListens = total;
                // Per-run counters restart on every resume; the cumulative DB
                // count is what users track across interruptions.
                m_backfillStatus.storedTotal =
                    (m_listenHistory != nullptr && m_listenHistory->isOpen())
                        ? m_listenHistory->importedListenCount(source)
                        : 0;
                qInfo("scrobble-backfill[%s]: processed %d, stored %d this run (%d total)",
                      qPrintable(source), processed, inserted, m_backfillStatus.storedTotal);
                emit backfillStatusChanged();
            });
    connect(m_scrobbleBackfill, &ScrobbleBackfill::finished, this,
            [this](const QString &source, int processed, int inserted, qint64 total, const QString &message) {
                m_backfillRunning = false;
                m_backfillStatus.service = source;
                m_backfillStatus.running = false;
                m_backfillStatus.processed = processed;
                m_backfillStatus.inserted = inserted;
                m_backfillStatus.totalListens = total;
                m_backfillStatus.lastMessage = message;
                qInfo("scrobble-backfill[%s]: done: %s (processed %d, stored %d)",
                      qPrintable(source), qPrintable(message), processed, inserted);
                emit backfillStatusChanged();
            });
    connect(m_scrobbleBackfill, &ScrobbleBackfill::failed, this,
            [this](const QString &source, const QString &message) {
                m_backfillRunning = false;
                m_backfillStatus.service = source;
                m_backfillStatus.running = false;
                m_backfillStatus.lastMessage = message;
                qWarning("scrobble-backfill[%s]: failed: %s", qPrintable(source), qPrintable(message));
                emit backfillStatusChanged();
                // Transient service trouble (ListenBrainz's deep-history pages
                // are flaky) heals itself: try again later, exactly like the
                // startup auto-resume. Explicit cancel is respected because
                // maybeAutoResume re-checks the canceled flag when it fires.
                if (source == ListenHistoryStore::ListenBrainz
                    && message != QLatin1String("aborted")) {
                    qInfo("scrobble-backfill[listenbrainz]: will retry in 10 minutes");
                    QTimer::singleShot(10 * 60 * 1000, this,
                                       [this]() { maybeAutoResumeListenBrainzBackfill(); });
                }
            });
    m_scrobbleBackfillThread->start();

    m_ipc = new IpcServer(this);

    setupMprisWiring();
    setupScrobbleWiring();
    m_queueSession->loadQueueState();
    restorePlaybackModes();
    if (m_player->queueIndex() >= 0) {
        m_player->presentTrack(m_player->queue().at(m_player->queueIndex()));
    }
    if (qApp->property("muzaiten.demoScreensDir").toString().isEmpty()) {
        restoreSavedPlayback();
        maybeRestoreRadioSession();
    }
    updateMprisCapabilities();
    m_mpris->registerService();
    setupIpcHandler();
    setupTrayIcon();

    // Eagerly resume an interrupted ListenBrainz backfill, but not immediately:
    // give startup I/O (library/db opens, scan resume, tray/mpris wiring) a
    // window to settle first so the import doesn't compete with it for disk
    // and CPU right as the app comes up.
    QTimer::singleShot(20000, this, [this]() { maybeAutoResumeListenBrainzBackfill(); });
}

AppCore::~AppCore()
{
    m_quitting = true;
    if (m_featureIndexProcess != nullptr) {
        // Interrupted index creation rolls back; the next launch tries again.
        m_featureIndexProcess->disconnect(this);
        m_featureIndexProcess->kill();
        m_featureIndexProcess->waitForFinished(1000);
    }
    if (m_window != nullptr) {
        m_window->close();
        delete m_window;
        m_window = nullptr;
    }
    m_queueSession->saveQueueState();
    saveRadioSessionState();
    // Finalize any in-flight play event before teardown, defensively: the
    // aboutToQuit signal may not fire on every exit path.
    if (m_playEventRecorder != nullptr) {
        m_playEventRecorder->flushSessionEnd();
    }
    if (m_lastFmThread != nullptr) {
        m_lastFmThread->quit();
        m_lastFmThread->wait();
    }
    if (m_scrobbleBackfillThread != nullptr) {
        m_scrobbleBackfillThread->quit();
        m_scrobbleBackfillThread->wait();
    }
}

PlayerCore *AppCore::player() const { return m_player; }
PlaybackBackend *AppCore::backend() const { return m_playback; }
Database *AppCore::database() const { return m_database.get(); }
PlaylistDatabase *AppCore::playlistDatabase() const { return m_playlistDb.get(); }
SettingsStore *AppCore::settings() const { return m_state.get(); }
QueueSnapshotStore *AppCore::queueSession() const { return m_queueSession; }
ArtworkCache *AppCore::artworkCache() const { return m_artworkCache.get(); }
FeatureStore *AppCore::features() const { return m_features.get(); }
ListenHistoryStore *AppCore::listenHistory() const { return m_listenHistory.get(); }
ListenTracker *AppCore::listenTracker() const { return m_listenTracker; }
PlayEventRecorder *AppCore::playEventRecorder() const { return m_playEventRecorder; }
MprisService *AppCore::mpris() const { return m_mpris; }
IpcServer *AppCore::ipc() const { return m_ipc; }
MainWindow *AppCore::window() const { return m_window; }
ScrobbleDestinationSet AppCore::scrobbleDestinations() const
{
    return ScrobbleDestinationConfig::load(
        [this](const QString &key) { return m_database->setting(key); });
}

void AppCore::sweepOrphanScrobbleTokens()
{
    const QString document = m_database->setting(ScrobbleDestinationConfig::documentSettingKey());
    QJsonParseError parseError;
    const QJsonDocument parsed = QJsonDocument::fromJson(document.toUtf8(), &parseError);
    // Only a document that names its destinations can say which token rows
    // have no owner. A missing or malformed document sweeps nothing: the
    // owners of its tokens may still be recoverable by hand, and a deleted
    // token is not.
    const bool authoritative = parseError.error == QJsonParseError::NoError && parsed.isObject()
        && parsed.object().value(QStringLiteral("destinations")).isArray();
    if (!authoritative) {
        return;
    }
    const ScrobbleDestinationSet loaded = ScrobbleDestinationConfig::fromJson(document);
    const QStringList tokenKeys = m_database->settingKeys(ScrobbleDestinationConfig::customTokenSettingPrefix());
    for (const QString &key : ScrobbleDestinationConfig::orphanTokenKeys(tokenKeys, loaded)) {
        if (!m_database->removeSetting(key)) {
            qWarning("AppCore: failed to remove orphan scrobble token setting: %s", qPrintable(key));
        }
    }
}

void AppCore::setScrobbleDestinations(const ScrobbleDestinationSet &destinations)
{
    ScrobbleDestinationConfig::save(
        [this](const QString &key, const QString &value) { m_database->setSetting(key, value); },
        destinations);
}

ListenBrainzHub *AppCore::listenBrainzHub() const { return m_listenBrainzHub; }
LastFmScrobbler *AppCore::lastFmScrobbler() const { return m_lastFmScrobbler; }
QThread *AppCore::lastFmThread() const { return m_lastFmThread; }

QString AppCore::databasePath() const
{
    return QDir(AppPaths::dataDir()).filePath(QStringLiteral("library.sqlite"));
}

QString AppCore::playlistDatabasePath() const
{
    return QDir(AppPaths::dataDir()).filePath(QStringLiteral("playlists.sqlite"));
}

QString AppCore::featuresPath() const
{
    return QDir(AppPaths::dataDir()).filePath(QStringLiteral("features.sqlite"));
}

QString AppCore::featuresBinary()
{
    const QFileInfo sibling(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("muzaiten-features")));
    if (sibling.exists() && sibling.isExecutable()) {
        return sibling.absoluteFilePath();
    }
    return QStandardPaths::findExecutable(QStringLiteral("muzaiten-features"));
}

bool AppCore::featureIndexMaintenanceRunning() const
{
    return m_featureIndexProcess != nullptr;
}

void AppCore::maintainFeatureIndexes()
{
    if (m_featureIndexMaintenanceTried) {
        return;
    }
    m_featureIndexMaintenanceTried = true;
    // An analysis run creates every index when it opens the store.
    if (m_window != nullptr && m_window->audioAnalysisRunning()) {
        return;
    }
    const QString binary = featuresBinary();
    if (binary.isEmpty()) {
        QTextStream(stderr) << "feature index maintenance skipped: muzaiten-features was not found next to the app or on PATH\n";
        return;
    }
    auto *process = new QProcess(this);
    m_featureIndexProcess = process;
    process->setProgram(binary);
    process->setArguments({QStringLiteral("indexes"), QStringLiteral("--features"), featuresPath()});
    process->setStandardOutputFile(QProcess::nullDevice());
    connect(process, &QProcess::finished, this, [this, process](int exitCode, QProcess::ExitStatus exitStatus) {
        if (process != m_featureIndexProcess) {
            return;
        }
        if (exitStatus == QProcess::NormalExit && exitCode == 0) {
            finishFeatureIndexMaintenance({});
            return;
        }
        QString detail = QString::fromUtf8(process->readAllStandardError()).simplified();
        if (detail.isEmpty()) {
            detail = exitStatus == QProcess::CrashExit ? QStringLiteral("muzaiten-features crashed")
                                                       : QStringLiteral("exit code %1").arg(exitCode);
        }
        finishFeatureIndexMaintenance(detail);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (process == m_featureIndexProcess && error == QProcess::FailedToStart) {
            finishFeatureIndexMaintenance(process->errorString());
        }
    });
    process->start();
}

void AppCore::finishFeatureIndexMaintenance(const QString &failure)
{
    if (!failure.isEmpty()) {
        QTextStream(stderr) << "feature index maintenance failed: " << failure << '\n';
    }
    m_featureIndexProcess->deleteLater();
    m_featureIndexProcess = nullptr;
    emit featureIndexMaintenanceFinished();
}

QString AppCore::listenHistoryPath() const
{
    return QDir(AppPaths::dataDir()).filePath(QStringLiteral("history.sqlite"));
}

bool AppCore::scrobbleOffline() const
{
    if (!qApp->property("muzaiten.demoScreensDir").toString().isEmpty()) return true;
    return m_database->setting(QStringLiteral("scrobble.offline"), QStringLiteral("false")) == QStringLiteral("true");
}

bool AppCore::trayAvailable() const
{
    return m_tray != nullptr;
}

bool AppCore::isQuitting() const
{
    return m_quitting;
}

void AppCore::setTrayAlwaysVisible(bool visible)
{
    m_trayAlwaysVisible = visible;
    m_state->setSetting(QStringLiteral("tray.alwaysVisible"), visible ? QStringLiteral("true") : QStringLiteral("false"));
    if (m_tray) {
        m_tray->setVisible(visible || m_window == nullptr);
    }
}

void AppCore::showWindow()
{
    if (m_creatingWindow) return;
    if (!m_window) {
        QScopedValueRollback<bool> constructing(m_creatingWindow, true);
        restoreInteractiveMemory();
        m_window = new MainWindow(this);
        m_windowCreatedOnce = true;
    }
    m_window->show();
    m_window->raise();
    m_window->activateWindow();
    if (!m_storageWarnings.isEmpty() && !m_player->pendingDsdTakeoverRequest()) {
        m_window->statusBar()->showMessage(m_storageWarnings.join(QStringLiteral("; ")), 15000);
    }
    if (m_tray && !m_trayAlwaysVisible) {
        m_tray->hide();
    }
}

void AppCore::releaseWindow()
{
    if (!m_window) return;
    m_windowCreatedOnce = true;
    m_window->persistViewState();
    // Native DSD may have switched the card's PipeWire profile off. Keep its
    // small UI controller alive while tray-hidden so its pause/end timers can
    // return the card; destroying it would either leak the takeover or interrupt
    // active headless playback.
    if (m_window->hasTakenOverDsdDevice()) {
        m_window->hide();
        if (m_tray && !m_trayAlwaysVisible) {
            m_tray->show();
        }
        return;
    }
    connect(m_window, &QObject::destroyed, this, [this]() {
        if (m_window == nullptr) {
            releaseIdleMemory();
        }
    }, Qt::SingleShotConnection);
    m_window->deleteLater();
    m_window = nullptr;
    if (m_tray && !m_trayAlwaysVisible) {
        m_tray->show();
    }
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
    if (m_artworkCache) {
        QMetaObject::invokeMethod(m_artworkCache.get(), "releaseCacheMemory", Qt::QueuedConnection);
    }

#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

void AppCore::restoreInteractiveMemory()
{
    if (m_database) {
        m_database->restoreCacheMemory();
    }
}

void AppCore::quit()
{
    m_quitting = true;
    // close() runs MainWindow::closeEvent, which force-saves playback, queue,
    // explorer and view state. With m_quitting set, closeEvent accepts instead
    // of hiding/releasing. (If the window was already released to tray, its
    // state was saved when it closed, so there is nothing to do here.)
    if (m_window) {
        MainWindow *window = m_window;
        window->close();
        delete window;
        m_window = nullptr;
    }
    QApplication::quit();
}

void AppCore::setupMprisWiring()
{
    connect(m_mpris, &MprisService::raiseRequested, this, &AppCore::showWindow);
    connect(m_player, &PlayerCore::queueChanged, this, &AppCore::updateMprisCapabilities);
    connect(m_player, &PlayerCore::queueReset, this, &AppCore::updateMprisCapabilities);
    connect(m_mpris, &MprisService::previousRequested, m_player, &PlayerCore::previous);
    connect(m_mpris, &MprisService::nextRequested, m_player, &PlayerCore::next);
    connect(m_mpris, &MprisService::repeatModeRequested, m_player, &PlayerCore::setRepeatMode);
    connect(m_mpris, &MprisService::shuffleModeRequested, m_player, &PlayerCore::setShuffleMode);
    connect(m_mpris, &MprisService::pauseRequested, m_playback, &PlaybackBackend::pause);
    connect(m_mpris, &MprisService::playPauseRequested, m_player, &PlayerCore::togglePlayPause);
    connect(m_mpris, &MprisService::stopRequested, m_player, &PlayerCore::stop);
    connect(m_mpris, &MprisService::playRequested, m_player, &PlayerCore::play);
    connect(m_mpris, &MprisService::seekRequested, m_playback, &PlaybackBackend::seek);
    connect(m_mpris, &MprisService::relativeSeekRequested, m_player, &PlayerCore::seekRelative);
    connect(m_mpris, &MprisService::volumeRequested, m_player, &PlayerCore::setVolume);

    connect(m_player, &PlayerCore::repeatModeChanged, this, [this](RepeatMode mode) {
        m_mpris->setRepeatMode(mode);
        m_state->setSetting(QStringLiteral("playback.repeatMode"), repeatModeToString(mode));
    });
    connect(m_player, &PlayerCore::shuffleModeChanged, this, [this](ShuffleMode mode) {
        m_mpris->setShuffleMode(mode);
        m_state->setSetting(QStringLiteral("playback.shuffleMode"), shuffleModeToString(mode));
    });
    connect(m_player, &PlayerCore::libraryShufflePercentChanged, this, [this](int percent) {
        m_state->setSetting(QStringLiteral("playback.libraryShufflePercent"), QString::number(percent));
    });
    connect(m_player, &PlayerCore::radioShufflePercentChanged, this, [this](int percent) {
        m_state->setSetting(QStringLiteral("playback.radioShufflePercent"), QString::number(percent));
    });
    connect(m_player, &PlayerCore::currentTrackChanged, this, [this](const Track &track, bool) {
        m_mpris->setTrack(track);
        m_mpris->setDurationMs(track.durationMs);
        m_mpris->setPositionMs(0);
        updateMprisCapabilities();
    });
    connect(m_player, &PlayerCore::playbackCleared, this, [this]() {
        m_mpris->setTrack({});
    });
    connect(m_player, &PlayerCore::volumeChanged, this, [this](double volume0To1) {
        const int percent = std::clamp(static_cast<int>(std::lround(volume0To1 * 100.0)), 0, 100);
        m_mpris->setVolume(static_cast<double>(percent) / 100.0);
        m_state->setSetting(QStringLiteral("volume"), QString::number(percent));
    });
    connect(m_playback, &PlaybackBackend::stateChanged, this, [this](PlaybackBackend::State state) {
        const bool playing = state == PlaybackBackend::State::Playing;
        m_mpris->setPlaybackState(state);
        m_listenTracker->playbackStateChanged(playing);
        m_playEventRecorder->playbackStateChanged(playing);
        m_listenBrainzHub->playbackStateChanged(playing);
        QMetaObject::invokeMethod(m_lastFmScrobbler, "playbackStateChanged", Qt::QueuedConnection, Q_ARG(bool, playing));
        updateMprisCapabilities();
    });
    connect(m_playback, &PlaybackBackend::positionChanged, this, [this]() {
        m_mpris->setPositionMs(std::max<qint64>(0, m_playback->position()));
    });
    connect(m_playback, &PlaybackBackend::durationChanged, this, [this]() {
        m_mpris->setDurationMs(m_playback->duration());
    });
}

void AppCore::setupScrobbleWiring()
{
    connect(m_player, &PlayerCore::currentTrackChanged, this, [this](const Track &track, bool notifyScrobbler) {
        if (!track.path.isEmpty()) {
            m_queueHeardPaths.insert(track.path);
        }
        // Consume the attribution set by the preceding currentIndexChanged /
        // aboutToInjectLibraryTrack regardless of notifyScrobbler, so a silent
        // present/restore does not leave stale flags for the next real start.
        const bool userInitiated = m_nextStartUserInitiated;
        const bool injected = m_nextStartInjected;
        const bool navigation = m_nextTransitionIsNavigation;
        m_nextStartInjected = false;
        m_nextTransitionIsNavigation = false;
        bool radioShuffleResynced = false;
        if (m_radioShuffleAwaitingInitialTrack
            && m_player->shuffleMode() == ShuffleMode::Radio
            && !m_player->radioActive()
            && !track.path.isEmpty()) {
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
        // A radio pick's path is tracked in m_radioPickPaths regardless of how it
        // entered the queue: a JIT pick's start rides aboutToInjectLibraryTrack
        // (injected == true) but a batch-appended pick's start is a PLAIN
        // "advance to the next queued row" (the track was already in the queue),
        // so `injected` alone cannot distinguish "radio" from "queue_auto" here.
        const QString source = m_radioPickPaths.contains(track.path)
            ? QStringLiteral("radio")
            : (injected
                ? QStringLiteral("library_shuffle")
                : (userInitiated ? QStringLiteral("queue_manual") : QStringLiteral("queue_auto")));
        m_currentPlayingSource = source;
        // Previous and direct row picks end the outgoing spin as navigation,
        // not as a skip/rejection. Next remains a genuine skip.
        m_playEventRecorder->trackStarted(
            track, userInitiated, source,
            navigation ? QStringLiteral("navigated") : QStringLiteral("skipped"));
        // Advance the radio rolling context with every real track start while a
        // session is active — the seed, radio picks, and user-queued
        // interruptions alike (they all shape mood continuity).
        if (!radioShuffleResynced && m_radioSession
            && (m_player->radioActive() || m_radioShuffleSessionActive)) {
            m_radioSession->notePlayed(track);
            ++m_radioSessionRevision;
            saveRadioSessionState();
            reconcileRadioPendingState();
        }
    });
}

void AppCore::setupIpcHandler()
{
    m_ipc->setHandler([this](const QString &command, const QJsonObject &args) {
        return handleIpcCommand(command, args);
    });
    if (!m_ipc->listen()) {
        qWarning("muzaiten: IPC socket unavailable: %s", qPrintable(m_ipc->lastError()));
    }
}

bool AppCore::recordRatingEvent(const Track &track,
                                bool hadOldUserRating,
                                int oldUserRating0To100,
                                int oldEffectiveRating0To100,
                                int newRating0To100,
                                const QString &sourceSurface)
{
    if (m_listenHistory == nullptr) {
        return false;
    }

    ListenHistoryStore::RatingEvent event;
    event.occurredAtSecs = QDateTime::currentSecsSinceEpoch();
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
            event.playingSource = playing.path.isEmpty() ? QString() : m_currentPlayingSource;
        }
    }
    return m_listenHistory->recordRatingEvent(event);
}

void AppCore::recordUserQueueRemovals(const QVector<int> &rows)
{
    if (m_player == nullptr || m_listenHistory == nullptr || rows.isEmpty()) {
        return;
    }

    const QVector<Track> queue = m_player->queue();
    if (queue.isEmpty()) {
        return;
    }

    QVector<int> sortedRows = rows;
    std::sort(sortedRows.begin(), sortedRows.end());
    sortedRows.erase(std::unique(sortedRows.begin(), sortedRows.end()), sortedRows.end());

    const qint64 nowSecs = QDateTime::currentSecsSinceEpoch();
    const bool radioActive = m_player->radioActive() || m_radioShuffleSessionActive;
    for (int row : sortedRows) {
        if (row < 0 || row >= queue.size()) {
            continue;
        }
        const Track &track = queue.at(row);
        if (track.path.isEmpty()) {
            continue;
        }

        ListenHistoryStore::QueueRemovalEvent event;
        event.occurredAtSecs = nowSecs;
        event.track = track;
        event.wasRadioPick = m_radioPickPaths.contains(track.path);
        event.wasUnheard = !m_queueHeardPaths.contains(track.path);
        event.radioActive = radioActive;
        m_listenHistory->recordQueueRemoval(event);

        if (event.wasRadioPick) {
            m_radioPickPaths.remove(track.path);
        }
    }
}

void AppCore::setupTrayIcon()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        return;
    }
    QIcon icon = QApplication::windowIcon();
    if (icon.isNull()) {
        icon = QIcon(QStringLiteral(":/icons/muzaiten.svg"));
    }
    m_tray = new QSystemTrayIcon(icon, this);
    m_tray->setToolTip(QStringLiteral("muzaiten"));
    QApplication::setQuitOnLastWindowClosed(false);

    auto *menu = new QMenu;
    menu->addAction(QStringLiteral("Unhide"), this, &AppCore::showWindow);
    menu->addSeparator();
    menu->addAction(QStringLiteral("Play/Pause"), m_player, &PlayerCore::togglePlayPause);
    menu->addAction(QStringLiteral("Next"), m_player, &PlayerCore::next);
    menu->addAction(QStringLiteral("Previous"), m_player, &PlayerCore::previous);
    menu->addAction(QStringLiteral("Stop"), m_player, &PlayerCore::stop);
    menu->addSeparator();
    menu->addAction(QStringLiteral("Quit"), this, &AppCore::quit);
    m_tray->setContextMenu(menu);
    m_trayAlwaysVisible = m_state->setting(QStringLiteral("tray.alwaysVisible"), QStringLiteral("false")) == QStringLiteral("true");
    // Default: tray visible only while the window is hidden.  The window is
    // shown on startup, so start hidden unless the user prefers always-visible.
    m_tray->setVisible(m_trayAlwaysVisible);

    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        if (reason == QSystemTrayIcon::Trigger) {
            showWindow();
        } else if (reason == QSystemTrayIcon::MiddleClick) {
            m_player->togglePlayPause();
        }
    });
    connect(m_player, &PlayerCore::currentTrackChanged, this, [this](const Track &track, bool) {
        const QString title = track.title.isEmpty() ? track.filename : track.title;
        m_tray->setToolTip(track.path.isEmpty()
                               ? QStringLiteral("muzaiten")
                               : QStringLiteral("%1 - %2").arg(track.artistName, title));
    });
    connect(m_player, &PlayerCore::playbackCleared, this, [this]() {
        m_tray->setToolTip(QStringLiteral("muzaiten"));
    });
}

void AppCore::restorePlaybackModes()
{
    m_player->setLibraryShufflePercent(std::clamp(
        m_state->setting(QStringLiteral("playback.libraryShufflePercent"), QStringLiteral("20")).toInt(), 0, 100));
    m_player->setRadioShufflePercent(std::clamp(
        m_state->setting(QStringLiteral("playback.radioShufflePercent"), QStringLiteral("80")).toInt(), 0, 100));
    m_player->setRepeatMode(repeatModeFromString(m_state->setting(QStringLiteral("playback.repeatMode"))));
    m_player->setShuffleMode(shuffleModeFromString(m_state->setting(QStringLiteral("playback.shuffleMode"))));
    m_mpris->setRepeatMode(m_player->repeatMode());
    m_mpris->setShuffleMode(m_player->shuffleMode());
}

void AppCore::restoreSavedPlayback()
{
    if (m_resumeDone) return;
    m_resumeDone = true;

    const bool enabled = m_state->setting(QStringLiteral("playback.restoreStateEnabled"), QStringLiteral("true")) == QStringLiteral("true");
    if (!enabled) return;

    const QJsonObject root = QJsonDocument::fromJson(m_state->setting(QStringLiteral("playback.state")).toUtf8()).object();
    const int queueIndex = root.value(QStringLiteral("queueIndex")).toInt(-1);
    const QString trackPath = root.value(QStringLiteral("trackPath")).toString();
    const qint64 positionMs = root.value(QStringLiteral("positionMs")).toString().toLongLong();
    const QString state = root.value(QStringLiteral("state")).toString(QStringLiteral("stopped"));
    if (queueIndex < 0 || queueIndex >= m_player->queue().size() || trackPath.isEmpty()
        || m_player->queue().at(queueIndex).path != trackPath) {
        return;
    }
    if (state != QStringLiteral("playing") && state != QStringLiteral("paused")) {
        return;
    }
    m_player->playAt(queueIndex, false, state != QStringLiteral("playing"), false);
    if (positionMs > 0) {
        if (m_player->setPendingDsdResumePosition(positionMs)) return;
        // Only if nothing newer was asked of playback in the meantime.
        const quint64 transportRequests = m_playback->transportRequests();
        QTimer::singleShot(250, this, [this, positionMs, transportRequests, trackPath]() {
            if (transportRequests == m_playback->transportRequests()
                && m_player->currentTrack().path == trackPath) {
                m_playback->seek(positionMs);
            }
        });
    }
}

void AppCore::saveAdoptedSharedEndpoint(const QString &name, const QString &label)
{
    PlaybackProfile profile = m_activePlaybackProfile;
    profile.sharedEndpoint = name;
    profile.sharedEndpointLabel = label;
    if (!saveActivePlaybackProfile(profile)) {
        qWarning("muzaiten: could not save mixer-chosen output: %s", qPrintable(m_playbackProfileSaveError));
    }
}

bool AppCore::saveActivePlaybackProfile(const PlaybackProfile &profile)
{
    // Playback and the next DSD start use the current choice even if the store
    // cannot save it for a future process.
    m_activePlaybackProfile = profile;
    if (!m_database->setSetting(QStringLiteral("playback.profile"), playbackProfileToJson(profile))) {
        m_playbackProfileSaveError = m_database->lastError();
        return false;
    }
    m_playbackProfileSaveError.clear();
    return true;
}

void AppCore::updateMprisCapabilities()
{
    m_mpris->setQueueCapabilities(m_player->queueIndex() > 0,
                                  m_player->queueIndex() >= 0 && m_player->queueIndex() + 1 < m_player->queue().size(),
                                  m_playback->hasSource() || !m_player->queue().isEmpty());
}

void AppCore::notifyScrobblersTrackStarted(const Track &track)
{
    m_listenTracker->trackStarted(track);
    m_listenBrainzHub->trackStarted(track);
    QMetaObject::invokeMethod(m_lastFmScrobbler, "trackStarted", Qt::QueuedConnection, Q_ARG(Track, track));
}

void AppCore::resumeScrobblers(const Track &track, qint64 elapsedMs, bool playing)
{
    m_listenTracker->resumeTrack(track, elapsedMs, playing);
    m_playEventRecorder->resumeTrack(track, elapsedMs, playing, QStringLiteral("resume"));
    m_listenBrainzHub->resumeTrack(track, elapsedMs, playing);
    QMetaObject::invokeMethod(m_lastFmScrobbler, "resumeTrack", Qt::QueuedConnection,
                              Q_ARG(Track, track), Q_ARG(qint64, elapsedMs), Q_ARG(bool, playing));
}

QJsonObject AppCore::ipcStatus() const
{
    QJsonObject status = QJsonDocument::fromJson(m_mpris->currentTrackJson().toUtf8()).object();
    status.insert(QStringLiteral("radio"),
                  (m_player != nullptr && m_player->radioActive()) ? QStringLiteral("active")
                                                                   : QStringLiteral("inactive"));
    if (m_playback != nullptr) {
        const OutputStatus output = m_playback->outputStatus();
        static const QHash<OutputStatus::Route, QString> routeNames{
            {OutputStatus::Route::System, QStringLiteral("system")},
            {OutputStatus::Route::Preferred, QStringLiteral("preferred")},
            {OutputStatus::Route::Waiting, QStringLiteral("waiting")},
            {OutputStatus::Route::Fallback, QStringLiteral("fallback")},
            {OutputStatus::Route::Direct, QStringLiteral("direct")},
            {OutputStatus::Route::Unsupported, QStringLiteral("unsupported")},
        };
        QJsonObject object{
            {QStringLiteral("route"), routeNames.value(output.route)},
            {QStringLiteral("transport"), output.transport},
        };
        if (!output.transportNote.isEmpty()) {
            object.insert(QStringLiteral("transport_note"), output.transportNote);
        }
        if (!output.preferredEndpoint.isEmpty()) {
            object.insert(QStringLiteral("preferred"), output.preferredEndpoint);
            object.insert(QStringLiteral("preferred_label"), output.preferredLabel);
            object.insert(QStringLiteral("preferred_available"), output.preferredAvailable);
        }
        if (!output.currentEndpoint.isEmpty()) {
            object.insert(QStringLiteral("current"), output.currentEndpoint);
        }
        status.insert(QStringLiteral("output"), object);
    }
    return status;
}

QStringList AppCore::pathsForSongKeyOfTrack(const QString &trackPath) const
{
    if (m_database == nullptr || trackPath.isEmpty()) {
        return {};
    }

    QHash<QString, SongIdentity::TrackIdentity> identities;
    QStringList pendingPaths{trackPath};
    QStringList pendingMbids;
    QStringList pendingFallbacks;
    QSet<QString> scheduledPaths{trackPath};
    QSet<QString> scheduledMbids;
    QSet<QString> scheduledFallbacks;
    QSet<qint64> expandedGroups;

    const auto schedule = [](const QString &value, QStringList &pending, QSet<QString> &scheduled) {
        if (!value.isEmpty() && !scheduled.contains(value)) {
            scheduled.insert(value);
            pending.push_back(value);
        }
    };

    while (!pendingPaths.isEmpty() || !pendingMbids.isEmpty() || !pendingFallbacks.isEmpty()) {
        const auto rows = m_database->trackMatchRowsForIdentityKeys(
            std::exchange(pendingPaths, QStringList{}),
            std::exchange(pendingMbids, QStringList{}),
            std::exchange(pendingFallbacks, QStringList{}));
        QStringList rowPaths;
        rowPaths.reserve(rows.size());
        for (const auto &[path, artist, title, recordingMbid] : rows) {
            Q_UNUSED(artist);
            Q_UNUSED(title);
            Q_UNUSED(recordingMbid);
            if (!identities.contains(path)) {
                rowPaths.push_back(path);
            }
        }
        const QHash<QString, qint64> contentGroups =
            (m_features != nullptr && m_features->isOpen())
                ? m_features->contentGroupsForPaths(rowPaths)
                : QHash<QString, qint64>{};

        for (const auto &[path, artist, title, recordingMbid] : rows) {
            if (identities.contains(path)) {
                continue;
            }
            const SongIdentity::TrackIdentity identity{
                path,
                artist,
                title,
                recordingMbid,
                contentGroups.value(path, -1),
            };
            identities.insert(path, identity);

            if (!recordingMbid.isEmpty()) {
                schedule(recordingMbid, pendingMbids, scheduledMbids);
            } else {
                schedule(FoldKey::songKey({}, artist, title), pendingFallbacks, scheduledFallbacks);
            }
            if (identity.contentGroupId >= 0 && !expandedGroups.contains(identity.contentGroupId)) {
                expandedGroups.insert(identity.contentGroupId);
                for (const QString &groupPath : m_features->pathsInGroup(identity.contentGroupId)) {
                    schedule(groupPath, pendingPaths, scheduledPaths);
                }
            }
        }
    }

    const QStringList paths = SongIdentity::pathsConnectedToTrack(identities.values(), trackPath);
    return paths.isEmpty() ? QStringList{trackPath} : paths;
}

RadioSources AppCore::radioSources() const
{
    return RadioSources(m_database.get(), m_features.get(), m_listenHistory.get());
}

RadioStorePaths AppCore::radioStorePaths() const
{
    return RadioStorePaths{
        databasePath(),
        featuresPath(),
        listenHistoryPath(),
        m_features != nullptr && m_features->isOpen(),
    };
}

qint64 AppCore::liveLibraryRevision() const
{
    return m_database == nullptr ? -1 : m_database->searchContentState().revision;
}

bool AppCore::radioPreparationOutdated(qint64 snapshotRevision, int attempt) const
{
    return attempt < kRadioPreparationRetries && snapshotRevision != liveLibraryRevision();
}

TrackScorer::Weights AppCore::radioScoringWeights() const
{
    return m_radioProfileStore.activeProfile().weights;
}

TrackScorer::RadioSessionDecay AppCore::radioSessionDecay() const
{
    return m_radioProfileStore.activeProfile().sessionDecay;
}

const QVector<RadioProfile> &AppCore::radioProfiles() const
{
    return m_radioProfileStore.profiles();
}

const RadioProfile &AppCore::activeRadioProfile() const
{
    return m_radioProfileStore.activeProfile();
}

void AppCore::applyActiveRadioProfile()
{
    m_radioSessionWeights = radioScoringWeights();
    m_radioSessionDecay = radioSessionDecay();
    if (m_radioSession != nullptr) {
        m_radioSession->setWeights(m_radioSessionWeights);
        m_radioSession->setSessionDecay(m_radioSessionDecay);
        ++m_radioSessionRevision;
    }
}

bool AppCore::selectRadioProfile(const QString &name)
{
    if (!m_radioProfileStore.setActiveProfileName(name)) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::previewActiveRadioProfile(const RadioProfile &profile)
{
    if (!m_radioProfileStore.previewActiveProfile(profile)) {
        return false;
    }
    applyActiveRadioProfile();
    return true;
}

bool AppCore::commitActiveRadioProfilePreview()
{
    if (!m_radioProfileStore.commitActivePreview()) {
        return false;
    }
    return m_radioProfileStore.save();
}

bool AppCore::restoreActiveRadioProfile(const RadioProfile &profile)
{
    if (!m_radioProfileStore.restoreActiveProfile(profile)) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::undoRadioProfile()
{
    if (!m_radioProfileStore.undo()) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::redoRadioProfile()
{
    if (!m_radioProfileStore.redo()) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::canUndoRadioProfile() const { return m_radioProfileStore.canUndo(); }
bool AppCore::canRedoRadioProfile() const { return m_radioProfileStore.canRedo(); }

bool AppCore::createRadioProfile(const QString &name, bool duplicateActive)
{
    if (!m_radioProfileStore.createProfile(name, duplicateActive)) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::renameActiveRadioProfile(const QString &name)
{
    if (!m_radioProfileStore.renameActiveProfile(name)) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::deleteActiveRadioProfile()
{
    if (!m_radioProfileStore.deleteActiveProfile()) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::resetActiveRadioProfile()
{
    if (!m_radioProfileStore.resetActiveProfile()) {
        return false;
    }
    applyActiveRadioProfile();
    return m_radioProfileStore.save();
}

bool AppCore::importRadioProfile(const RadioProfile &profile, bool replace, QString *error)
{
    if (!m_radioProfileStore.importProfile(profile, replace, false, error)) {
        return false;
    }
    applyActiveRadioProfile();
    return true;
}

void AppCore::recordRadioPicks(const QVector<Track> &picks)
{
    if (m_listenHistory == nullptr || m_radioSession == nullptr || picks.isEmpty()) {
        return;
    }

    const qint64 nowSecs = QDateTime::currentSecsSinceEpoch();
    const QString sessionKind = m_radioSessionKind.isEmpty() ? QStringLiteral("anchorless") : m_radioSessionKind;
    const QByteArray weightsJson = TrackScorer::weightsToJson(m_radioSessionWeights);
    for (const Track &track : picks) {
        if (track.path.isEmpty()) {
            continue;
        }
        const QList<TrackScorer::Component> components = m_radioSession->reasonComponentsFor(track.path);
        QVector<ListenHistoryStore::RadioPickComponent> persistedComponents;
        persistedComponents.reserve(components.size());
        double score = 0.0;
        for (const TrackScorer::Component &component : components) {
            persistedComponents.push_back({component.name, component.value});
            score += component.value;
        }

        ListenHistoryStore::RadioPickEvent event;
        event.occurredAtSecs = nowSecs;
        event.track = track;
        event.sessionKind = sessionKind;
        event.exploration0To100 = m_radioSessionExploration;
        event.weightsJson = weightsJson;
        event.components = persistedComponents;
        event.score = score;
        m_listenHistory->recordRadioPick(event);
    }
}

Track AppCore::resolveRadioPick(const QString &path, const QSet<QString> &blockedPaths) const
{
    return radioSources().resolvePick(path, blockedPaths);
}

void AppCore::saveRadioSessionState()
{
    if (m_state == nullptr || m_player == nullptr || !m_player->radioActive() || !m_radioSession) {
        return;
    }

    QJsonObject root = m_radioSession->constraintState();
    root.insert(QStringLiteral("active"), true);
    root.insert(QStringLiteral("kind"), m_radioSessionKind.isEmpty() ? QStringLiteral("anchorless")
                                                                     : m_radioSessionKind);
    root.insert(QStringLiteral("seedPath"), m_radioSessionSeedPath);
    QJsonArray seedPaths;
    for (const QString &path : m_radioSessionSeedPaths) {
        seedPaths.append(path);
    }
    root.insert(QStringLiteral("seedPaths"), seedPaths);
    QStringList sortedRadioPickPaths = m_radioPickPaths.values();
    sortedRadioPickPaths.sort();
    QJsonArray radioPickPaths;
    for (const QString &path : sortedRadioPickPaths) {
        radioPickPaths.append(path);
    }
    root.insert(QStringLiteral("radioPickPaths"), radioPickPaths);
    root.insert(QStringLiteral("anchorMode"), m_radioSessionAnchorMode);
    root.insert(QStringLiteral("artistName"), m_radioSessionArtistName);
    root.insert(QStringLiteral("exploration"), m_radioSessionExploration);
    m_state->setSetting(QStringLiteral("radio.session.state"),
                        QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
}

void AppCore::clearRadioSessionState()
{
    if (m_state != nullptr) {
        m_state->removeSetting(QStringLiteral("radio.session.state"));
    }
}

void AppCore::reconcileRadioPendingState()
{
    if (m_radioSession == nullptr || m_player == nullptr || !m_player->radioActive()) {
        return;
    }

    QStringList orderedPaths;
    const QVector<Track> &queue = m_player->queue();
    const int firstPendingRow = std::max(0, m_player->queueIndex() + 1);
    for (int row = firstPendingRow; row < queue.size(); ++row) {
        const QString &path = queue.at(row).path;
        if (m_radioPickPaths.contains(path)) {
            orderedPaths.push_back(path);
        }
    }
    if (m_radioSession->retainPendingPaths(orderedPaths)) {
        ++m_radioSessionRevision;
        saveRadioSessionState();
    }
}

void AppCore::maybeRestoreRadioSession()
{
    if (m_radioRestoreDone) {
        return;
    }
    m_radioRestoreDone = true;
    if (m_state == nullptr || m_database == nullptr || m_player == nullptr) {
        return;
    }

    const QString rawState = m_state->setting(QStringLiteral("radio.session.state"));
    if (rawState.isEmpty()) {
        return;
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(rawState.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        qInfo("radio-restore: clearing malformed session state JSON");
        clearRadioSessionState();
        return;
    }
    const QJsonObject root = document.object();
    if (!root.value(QStringLiteral("active")).toBool(false)) {
        clearRadioSessionState();
        return;
    }

    RestoredRadioRequest request;
    request.state = root;
    request.kind = root.value(QStringLiteral("kind")).toString();
    request.anchorMode = root.value(QStringLiteral("anchorMode")).toString() == QLatin1String("drift")
        ? QStringLiteral("drift")
        : QStringLiteral("pinned");
    request.exploration = std::clamp(root.value(QStringLiteral("exploration")).toInt(kDefaultRadioExploration),
                                     0, 100);
    request.nowSecs = QDateTime::currentSecsSinceEpoch();
    request.weights = radioScoringWeights();
    request.sessionDecay = radioSessionDecay();
    request.currentPath = m_player->currentTrack().path;
    prepareRestoredRadioSession(request, m_radioRequestId, 0);
}

void AppCore::prepareRestoredRadioSession(const RestoredRadioRequest &request, quint64 requestId, int attempt)
{
    prepareRadioOnWorker<RestoredRadio>(
        [request](const RadioSources &sources) { return prepareRestoredRadio(sources, request); },
        [this, request, requestId, attempt](RadioPrepared<RestoredRadio> prepared) {
            // A start or Stop since the restore began owns radio and its saved state.
            if (requestId != m_radioRequestId || m_player == nullptr || m_player->radioActive()) {
                return;
            }
            if (!prepared.storesOpen) {
                qWarning("radio-restore: preparing on the GUI thread; worker stores unavailable: %s",
                         qPrintable(prepared.error));
                prepared.result = prepareRestoredRadio(radioSources(), request);
            } else if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareRestoredRadioSession(request, requestId, attempt + 1);
                return;
            }
            finishRestoredRadioSession(request, std::move(prepared.result));
        });
}

void AppCore::finishRestoredRadioSession(const RestoredRadioRequest &request, RestoredRadio restored)
{
    // The snapshot may predate the removal of the anchors the session needs.
    if (restored.session && request.kind == QLatin1String("seeded")) {
        for (const QString &path : std::as_const(restored.seedPaths)) {
            if (m_database->trackForPath(path).path.isEmpty()) {
                restored.session.reset();
                restored.discardReason = QStringLiteral("stale seeded session; an anchor is no longer in the library");
                break;
            }
        }
    } else if (restored.session && request.kind == QLatin1String("artist")
               && m_database->tracksForArtist(restored.artistName).isEmpty()) {
        restored.session.reset();
        restored.discardReason = QStringLiteral("stale artist session; artist is no longer in the library");
    }
    if (!restored.session) {
        if (!restored.discardReason.isEmpty()) {
            qInfo("radio-restore: clearing %s", qPrintable(restored.discardReason));
        }
        clearRadioSessionState();
        return;
    }

    const QJsonObject &root = request.state;
    replaceRadioSession(std::make_unique<RadioSession>(std::move(*restored.session)));
    m_radioSessionWeights = request.weights;
    m_radioSessionDecay = request.sessionDecay;
    m_radioSessionKind = request.kind;
    m_radioSessionSeedPaths = restored.seedPaths;
    m_radioSessionSeedPath = restored.seedPath;
    m_radioSessionAnchorMode = request.anchorMode;
    m_radioSessionArtistName = restored.artistName;
    m_radioSessionExploration = request.exploration;
    m_radioAdventurous = false;
    m_radioShuffleSessionActive = false;
    m_radioPickPaths.clear();
    const QSet<QString> persistedRadioPickPaths = root.contains(QStringLiteral("radioPickPaths"))
        ? stringSetFromJson(root.value(QStringLiteral("radioPickPaths")))
        : root.contains(QStringLiteral("pendingPaths"))
            ? stringSetFromJson(root.value(QStringLiteral("pendingPaths")))
            : stringSetFromJson(root.value(QStringLiteral("usedPaths")));
    const QSet<QString> anchorPaths(restored.seedPaths.cbegin(), restored.seedPaths.cend());
    for (const Track &track : m_player->queue()) {
        if (!anchorPaths.contains(track.path) && persistedRadioPickPaths.contains(track.path)) {
            m_radioPickPaths.insert(track.path);
        }
    }

    installRadioProvider(/*markPicksAsRadio=*/true);
    m_player->setRadioActive(true);
    reconcileRadioPendingState();
}

void AppCore::replaceRadioSession(std::unique_ptr<RadioSession> session)
{
    m_radioSession = std::move(session);
    m_radioProposal.reset();
    ++m_radioSessionRevision;
}

void AppCore::installRadioProvider(bool markPicksAsRadio)
{
    if (m_player == nullptr) {
        return;
    }
    m_radioProposal.reset();
    m_player->setRadioProvider(
        [this, markPicksAsRadio](int count, const QSet<QString> &excludePaths) {
            return proposeRadioPicks(count, excludePaths, markPicksAsRadio);
        },
        [this](const Track &pick) { return commitRadioPicks(pick); });
}

QVector<Track> AppCore::proposeRadioPicks(int count, const QSet<QString> &excludePaths, bool markPicksAsRadio)
{
    m_radioProposal.reset();
    if (!m_radioSession) {
        return {};
    }
    const QSet<QString> neverRadioPaths = m_database != nullptr
        ? m_database->flaggedPaths(Database::TrackFlag::NeverRadio)
        : QSet<QString>{};
    QSet<QString> blockedPaths = neverRadioPaths;
    blockedPaths.unite(excludePaths);
    auto proposed = std::make_unique<RadioSession>(*m_radioSession);
    const quint64 generationBefore = proposed->mutationGeneration();
    QVector<Track> picks = proposed->nextTracks(count, excludePaths, [this, blockedPaths](const QString &path) {
        return resolveRadioPick(path, blockedPaths);
    });
    if (!picks.isEmpty()) {
        m_radioProposal = RadioProposal{std::move(proposed), picks, m_radioSessionRevision, markPicksAsRadio};
        return picks;
    }
    // A draw whose every candidate failed to resolve still advanced the owned
    // RNG or consumed those candidates. Keep that, so the next draw moves past
    // them instead of failing the same way. An asynchronous batch already in
    // flight was scored against the state this replaces, hence the revision.
    if (proposed->mutationGeneration() != generationBefore) {
        *m_radioSession = std::move(*proposed);
        ++m_radioSessionRevision;
        saveRadioSessionState();
    }
    return {};
}

bool AppCore::commitRadioPicks(const Track &pick)
{
    // A proposal is stale once the session changed, or once its pick was
    // excluded from radio after it was drawn.
    std::optional<RadioProposal> proposal = std::exchange(m_radioProposal, std::nullopt);
    const bool current = proposal.has_value() && m_radioSession
        && proposal->sessionRevision == m_radioSessionRevision
        && std::ranges::any_of(proposal->picks, [&pick](const Track &track) { return track.path == pick.path; })
        && (m_database == nullptr || !m_database->trackFlag(pick.path, Database::TrackFlag::NeverRadio));
    if (!current) {
        return false;
    }
    *m_radioSession = std::move(*proposal->session);
    ++m_radioSessionRevision;
    recordRadioPicks(proposal->picks);
    if (proposal->markPicksAsRadio) {
        for (const Track &track : proposal->picks) {
            m_radioPickPaths.insert(track.path);
        }
    }
    // After the picks are marked, since the saved document carries the pick
    // set: saving earlier would persist a set one pick behind and a restart
    // would not recognize the newest pick as radio's.
    saveRadioSessionState();
    return true;
}

void AppCore::syncRadioShuffleSession()
{
    if (m_player == nullptr || m_database == nullptr) {
        return;
    }
    if (m_player->shuffleMode() != ShuffleMode::Radio || m_player->radioActive()) {
        ++m_radioShuffleSyncId;
        m_radioShuffleAwaitingInitialTrack = false;
        if (m_radioShuffleSessionActive) {
            m_radioShuffleSessionActive = false;
            replaceRadioSession({});
            m_radioSessionKind.clear();
            m_radioSessionSeedPaths.clear();
            m_radioSessionSeedPath.clear();
            m_radioSessionAnchorMode = QStringLiteral("pinned");
            m_radioSessionArtistName.clear();
            m_player->setRadioProvider({});
        }
        return;
    }

    const QString currentPath = m_player->currentTrack().path;
    m_radioShuffleAwaitingInitialTrack =
        currentPath.isEmpty() || m_database->trackForPath(currentPath).path.isEmpty();
    prepareRadioShuffleSession(currentPath, ++m_radioShuffleSyncId, 0);
}

void AppCore::prepareRadioShuffleSession(const QString &currentPath, quint64 syncId, int attempt)
{
    prepareRadioOnWorker<ShuffleRadioInputs>(
        [currentPath](const RadioSources &sources) { return prepareShuffleRadio(sources, currentPath); },
        [this, currentPath, syncId, attempt](RadioPrepared<ShuffleRadioInputs> prepared) {
            if (syncId != m_radioShuffleSyncId || m_player == nullptr
                || m_player->shuffleMode() != ShuffleMode::Radio || m_player->radioActive()) {
                return;
            }
            if (!prepared.storesOpen) {
                qWarning("radio shuffle: preparing on the GUI thread; worker stores unavailable: %s",
                         qPrintable(prepared.error));
                prepared.result = prepareShuffleRadio(radioSources(), currentPath);
            } else if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareRadioShuffleSession(currentPath, syncId, attempt + 1);
                return;
            }
            finishRadioShuffleSession(std::move(prepared.result));
        });
}

void AppCore::finishRadioShuffleSession(ShuffleRadioInputs inputs)
{
    if (inputs.pool.isEmpty()) {
        m_radioShuffleSessionActive = false;
        replaceRadioSession({});
        m_radioSessionKind.clear();
        m_radioSessionSeedPaths.clear();
        m_radioSessionSeedPath.clear();
        m_radioSessionAnchorMode = QStringLiteral("pinned");
        m_radioSessionArtistName.clear();
        m_player->setRadioProvider({});
        return;
    }

    m_radioSessionWeights = radioScoringWeights();
    m_radioSessionDecay = radioSessionDecay();
    replaceRadioSession(std::make_unique<RadioSession>(
        std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf), radioExploration(),
        QDateTime::currentSecsSinceEpoch(), nullptr, m_radioSessionWeights, std::move(inputs.embeddings),
        m_radioSessionDecay));
    m_radioSessionKind = QStringLiteral("anchorless");
    m_radioSessionSeedPaths.clear();
    m_radioSessionSeedPath.clear();
    m_radioSessionAnchorMode = QStringLiteral("pinned");
    m_radioSessionArtistName.clear();
    m_radioSessionExploration = radioExploration();
    m_radioShuffleSessionActive = true;
    installRadioProvider(/*markPicksAsRadio=*/false);
    if (!inputs.seed.path.isEmpty()) {
        m_radioSession->notePlayed(inputs.seed);
    }
}

bool AppCore::startRadio(const QString &seedPath)
{
    return startRadio(QStringList{seedPath});
}

bool AppCore::startRadio(const QStringList &requestedSeedPaths)
{
    if (m_database == nullptr || m_player == nullptr) {
        return false;
    }

    QStringList seedPaths;
    QVector<Track> seedTracks;
    QSet<QString> seenRequestedPaths;
    QSet<QString> seenResolvedPaths;
    for (const QString &requestedPath : requestedSeedPaths) {
        if (requestedPath.isEmpty() || seenRequestedPaths.contains(requestedPath)) {
            continue;
        }
        seenRequestedPaths.insert(requestedPath);
        const Track seed = m_database->trackForPath(requestedPath);
        if (seed.path.isEmpty()) {
            return false;
        }
        if (seenResolvedPaths.contains(seed.path)) {
            continue;
        }
        seenResolvedPaths.insert(seed.path);
        seedPaths.push_back(seed.path);
        seedTracks.push_back(seed);
    }
    if (seedTracks.isEmpty()) {
        return false;
    }

    const quint64 requestId = ++m_radioRequestId;
    ++m_radioQueueRevision;
    cancelRadioStartPreparation();
    replaceRadioSession({});
    m_radioPickPaths.clear();
    m_radioShuffleSessionActive = false;
    m_radioSessionKind = QStringLiteral("seeded");
    m_radioSessionSeedPaths = seedPaths;
    m_radioSessionSeedPath = seedPaths.first();
    m_radioSessionAnchorMode = radioAnchorMode();
    m_radioSessionArtistName.clear();
    m_radioBatchSize = std::clamp(
        m_database->setting(QStringLiteral("radio.batchSize"), QString::number(kDefaultRadioBatchSize)).toInt(),
        1, 100);
    m_radioRefillThreshold = std::clamp(
        m_database->setting(QStringLiteral("radio.refillThreshold"),
                            QString::number(kDefaultRadioRefillThreshold)).toInt(),
        0, 100);

    m_player->setRadioProvider({});
    m_player->setRadioActive(true);
    m_radioTopUpInProgress = false;
    const Track &seed = seedTracks.first();
    const bool seedAlreadyPlaying = m_player->currentTrack().path == seed.path
        && m_playback != nullptr && m_playback->hasSource()
        && m_playback->state() != PlaybackBackend::State::Stopped;
    if (seedAlreadyPlaying) {
        // Starting radio from the audible track is a queue-mode migration, not
        // a new play. Keep the backend and timeline untouched while replacing
        // the old queue tail with the radio tail that is about to arrive.
        m_player->clearKeepingCurrent();
    } else {
        m_player->clearAll();
        m_player->appendAndPlay(seed);
    }

    setRadioLoading(true);
    prepareSeededRadioStart(seedPaths, requestId, 0);
    return true;
}

template <typename Result, typename Prepare, typename Finish>
void AppCore::prepareRadioOnWorker(Prepare prepare, Finish finish)
{
    auto prepared = std::make_shared<RadioPrepared<Result>>();
    auto *watcher = new QFutureWatcher<void>(this);
    connect(watcher, &QFutureWatcher<void>::finished, this, [this, watcher, prepared, finish]() {
        watcher->deleteLater();
        if (m_radioPreparationFinishedHook) {
            m_radioPreparationFinishedHook();
        }
        finish(std::move(*prepared));
    });
    // The worker owns every connection it reads through and every
    // library-scale intermediate (the song-key map above all), so they are
    // opened, used and freed off the GUI thread.
    watcher->setFuture(QtConcurrent::run([paths = radioStorePaths(), prepared, prepare]() {
        const RadioWorkerStores stores(paths);
        if (!stores.isOpen()) {
            prepared->error = stores.error();
            return;
        }
        prepared->libraryRevision = stores.libraryRevision();
        prepared->result = prepare(stores.sources());
        prepared->storesOpen = true;
    }));
}

template <typename Result, typename Prepare, typename Usable, typename Install>
void AppCore::prepareRadioStart(Prepare prepare, Usable usable, Install install, RadioStartHooks hooks)
{
    cancelRadioStartPreparation();
    setRadioStartPreparing(true);
    prepareRadioStartAttempt<Result>(std::move(prepare), std::move(usable), std::move(install), std::move(hooks),
                                     m_radioRequestId, m_radioStartPreparationId, 0);
}

template <typename Result, typename Prepare, typename Usable, typename Install>
void AppCore::prepareRadioStartAttempt(Prepare prepare, Usable usable, Install install, RadioStartHooks hooks,
                                       quint64 requestId, quint64 preparationId, int attempt)
{
    prepareRadioOnWorker<Result>(
        prepare,
        [this, prepare, usable, install, hooks, requestId, preparationId, attempt](RadioPrepared<Result> prepared) {
            const auto report = [&hooks](RadioStartOutcome outcome) {
                if (hooks.finished) {
                    hooks.finished(outcome);
                }
            };
            if (requestId != m_radioRequestId || preparationId != m_radioStartPreparationId) {
                report(RadioStartOutcome::Canceled);
                return;
            }
            if (!prepared.storesOpen) {
                qWarning("radio: preparing on the GUI thread; worker stores unavailable: %s",
                         qPrintable(prepared.error));
                prepared.result = prepare(radioSources());
            } else if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareRadioStartAttempt<Result>(prepare, usable, install, hooks, requestId, preparationId,
                                                 attempt + 1);
                return;
            }
            setRadioStartPreparing(false);
            if (!usable(prepared.result)) {
                report(RadioStartOutcome::Unavailable);
                return;
            }
            if (hooks.beforeQueueReplaced) {
                hooks.beforeQueueReplaced();
            }
            install(std::move(prepared.result));
            report(RadioStartOutcome::Started);
        });
}

void AppCore::prepareSeededRadioStart(const QStringList &seedPaths, quint64 requestId, int attempt)
{
    prepareRadioOnWorker<SeededRadioInputs>(
        [seedPaths](const RadioSources &sources) { return prepareSeededRadio(sources, seedPaths); },
        [this, seedPaths, requestId, attempt](RadioPrepared<SeededRadioInputs> prepared) {
            if (requestId != m_radioRequestId || m_database == nullptr || m_player == nullptr
                || !m_player->radioActive()) {
                return;
            }
            if (!prepared.storesOpen) {
                qWarning("radio: preparing on the GUI thread; worker stores unavailable: %s",
                         qPrintable(prepared.error));
                finishSeededRadioStart(prepareSeededRadio(radioSources(), seedPaths));
                return;
            }
            if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareSeededRadioStart(seedPaths, requestId, attempt + 1);
                return;
            }
            finishSeededRadioStart(std::move(prepared.result));
        });
}

void AppCore::finishSeededRadioStart(SeededRadioInputs inputs)
{
    // The snapshot may predate a seed's removal; the pool needs no such check,
    // since resolveRadioPick drops a candidate that has left the library.
    const bool seedsLive = std::ranges::all_of(inputs.seedPaths, [this](const QString &path) {
        return !m_database->trackForPath(path).path.isEmpty();
    });
    if (inputs.seedsMissing || !seedsLive) {
        stopRadio();
        return;
    }

    // Dedicated exploration knob so radio never touches the shuffle settings.
    // An armed "adventurous" boost wins over the persisted value for this
    // session's start (one-shot: consumed below regardless of which branch fires).
    const int persistedExploration = std::clamp(
        m_database->setting(QStringLiteral("radio.exploration"), QString::number(kDefaultRadioExploration)).toInt(),
        0, 100);
    const int exploration = m_radioAdventurous ? kAdventurousExploration : persistedExploration;
    m_radioAdventurous = false;

    m_radioSessionSeedPaths = inputs.seedPaths;
    m_radioSessionSeedPath = inputs.seedPaths.first();
    m_radioSessionExploration = exploration;
    m_radioSessionWeights = radioScoringWeights();
    m_radioSessionDecay = radioSessionDecay();
    const QString anchorMode = m_radioSessionAnchorMode == QLatin1String("drift")
        ? QStringLiteral("drift")
        : QStringLiteral("pinned");
    if (anchorMode == QLatin1String("pinned") && inputs.anchors.size() == 1) {
        replaceRadioSession(std::make_unique<RadioSession>(
            std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
            inputs.anchors.first(), exploration, QDateTime::currentSecsSinceEpoch(), m_radioRng,
            m_radioSessionWeights, std::move(inputs.embeddings), m_radioSessionDecay));
    } else {
        const RadioSession::ContextMode contextMode = anchorMode == QLatin1String("drift")
            ? RadioSession::ContextMode::MovingContext
            : RadioSession::ContextMode::PermanentAnchor;
        replaceRadioSession(std::make_unique<RadioSession>(
            std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
            std::move(inputs.anchors), contextMode, exploration, QDateTime::currentSecsSinceEpoch(), m_radioRng,
            m_radioSessionWeights, std::move(inputs.embeddings), m_radioSessionDecay));
    }
    // Install the scored provider; it resolves each pick to a full Track by
    // path. Stays installed regardless of batch size: it is the safety net for
    // when the queue runs dry (e.g. the user deleted rows ahead of playback).
    installRadioProvider(/*markPicksAsRadio=*/true);
    const Track current = m_player->currentTrack();
    if (!current.path.isEmpty()) {
        m_radioSession->notePlayed(current);
        ++m_radioSessionRevision;
    }
    // batchSize == 1 reproduces the original just-in-time behaviour exactly: no
    // batch append here, and maybeTopUpRadioQueue() is a no-op in that mode too.
    // The JIT provider above is the only source of
    // picks, generated exactly when decideAutoNext() needs one.
    if (m_radioBatchSize > 1) {
        appendRadioBatch(m_radioBatchSize - 1);
    } else {
        setRadioLoading(false);
    }
    saveRadioSessionState();
}

bool AppCore::startArtistRadio(const QString &artistName, RadioStartHooks hooks)
{
    if (m_database == nullptr || m_player == nullptr) {
        return false;
    }
    const QString trimmedArtist = artistName.trimmed();
    if (trimmedArtist.isEmpty() || m_database->tracksForArtist(trimmedArtist).isEmpty()) {
        return false;
    }
    prepareRadioStart<ArtistRadioInputs>(
        [trimmedArtist](const RadioSources &sources) { return prepareArtistRadio(sources, trimmedArtist); },
        [this](ArtistRadioInputs &inputs) {
            // The representative opens the queue, so it must still be in the
            // library; the pool may keep tracks removed after the snapshot, as
            // resolveRadioPick drops them at pick time.
            if (!inputs.representative.path.isEmpty()) {
                inputs.representative = m_database->trackForPath(inputs.representative.path);
            }
            return !inputs.representative.path.isEmpty();
        },
        [this, trimmedArtist](ArtistRadioInputs inputs) { finishArtistRadioStart(trimmedArtist, std::move(inputs)); },
        std::move(hooks));
    return true;
}

void AppCore::finishArtistRadioStart(const QString &artistName, ArtistRadioInputs inputs)
{
    ++m_radioRequestId;
    ++m_radioQueueRevision;
    setRadioLoading(false);

    const int persistedExploration = std::clamp(
        m_database->setting(QStringLiteral("radio.exploration"), QString::number(kDefaultRadioExploration)).toInt(),
        0, 100);
    const int exploration = m_radioAdventurous ? kAdventurousExploration : persistedExploration;
    m_radioAdventurous = false;

    m_radioBatchSize = std::clamp(
        m_database->setting(QStringLiteral("radio.batchSize"), QString::number(kDefaultRadioBatchSize)).toInt(),
        1, 100);
    m_radioPickPaths.clear();
    m_radioPickPaths.insert(inputs.representative.path);
    m_radioShuffleSessionActive = false;
    m_radioSessionKind = QStringLiteral("artist");
    m_radioSessionSeedPaths.clear();
    m_radioSessionSeedPath.clear();
    m_radioSessionAnchorMode = radioAnchorMode();
    m_radioSessionArtistName = artistName;
    m_radioSessionExploration = exploration;

    m_radioSessionWeights = radioScoringWeights();
    m_radioSessionDecay = radioSessionDecay();
    if (m_radioSessionAnchorMode == QLatin1String("drift")) {
        replaceRadioSession(std::make_unique<RadioSession>(
            std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
            QVector<TrackScorer::Candidate>{inputs.seedCandidate}, RadioSession::ContextMode::MovingContext,
            exploration, QDateTime::currentSecsSinceEpoch(), m_radioRng, m_radioSessionWeights,
            std::move(inputs.embeddings), m_radioSessionDecay));
    } else {
        replaceRadioSession(std::make_unique<RadioSession>(
            std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf), inputs.seedCandidate,
            exploration, QDateTime::currentSecsSinceEpoch(), m_radioRng, m_radioSessionWeights,
            std::move(inputs.embeddings), m_radioSessionDecay));
    }
    installRadioProvider(/*markPicksAsRadio=*/true);
    m_player->setRadioActive(true);
    m_radioTopUpInProgress = true;
    m_player->clearAll();
    m_player->appendAndPlay(inputs.representative);
    m_radioTopUpInProgress = false;
    if (m_radioBatchSize > 1) {
        appendRadioBatch(m_radioBatchSize - 1);
    }
    saveRadioSessionState();
}

QString AppCore::activeTasteSeedName() const
{
    return m_radioSession == nullptr ? QString{} : m_radioSession->tasteProfileName();
}

AppCore::TasteRadioStart AppCore::startTasteRadio(const QString &name, RadioStartHooks hooks)
{
    QMap<QString, TasteProfile> profiles;
    QString error;
    if (!TasteProfiles::load(&profiles, &error) || !profiles.contains(name) || m_database == nullptr) {
        return TasteRadioStart::Unavailable;
    }
    // Alias canonicalization renormalizes shares, which can lengthen a seed
    // accepted near the bound past it. Say so instead of reporting the seed absent.
    if (TasteProfiles::exceedsBound(TasteProfiles::withAliases(profiles[name], m_database->genreAliases()))) {
        return TasteRadioStart::TooLarge;
    }
    return startPoolRadio(QStringLiteral("taste"), &profiles[name], name, std::move(hooks))
        ? TasteRadioStart::Started : TasteRadioStart::Unavailable;
}

bool AppCore::startMix(const QString &mode, RadioStartHooks hooks)
{
    if (!RadioMix::modeFromString(mode)) {
        return false;
    }
    return startPoolRadio(mode, nullptr, {}, std::move(hooks));
}

bool AppCore::startPoolRadio(const QString &mode, const TasteProfile *taste, const QString &name,
                             RadioStartHooks hooks)
{
    const std::optional<RadioMix::Mode> mixMode = RadioMix::modeFromString(mode);
    if ((!mixMode && taste == nullptr) || m_database == nullptr || m_player == nullptr) {
        return false;
    }

    PoolRadioRequest request;
    request.mode = mode;
    if (taste != nullptr) {
        request.taste = *taste;
    }
    request.tasteName = name;
    request.batchSize = std::clamp(
        m_database->setting(QStringLiteral("radio.batchSize"), QString::number(kDefaultRadioBatchSize)).toInt(),
        1, 100);
    const int persistedExploration = std::clamp(
        m_database->setting(QStringLiteral("radio.exploration"), QString::number(kDefaultRadioExploration)).toInt(),
        0, 100);
    request.exploration = m_radioAdventurous ? kAdventurousExploration : persistedExploration;
    request.weights = radioScoringWeights();
    request.sessionDecay = radioSessionDecay();
    request.nowSecs = QDateTime::currentSecsSinceEpoch();
    request.rng = m_radioRng;

    prepareRadioStart<PoolRadioStart>(
        [request](const RadioSources &sources) { return preparePoolRadio(sources, request); },
        [this](PoolRadioStart &start) {
            // The opening picks go straight to the queue, so each is resolved
            // again against the live library; the pool may keep tracks removed
            // after the snapshot, as resolveRadioPick drops them at pick time.
            if (start.session == nullptr) {
                return false;
            }
            const QSet<QString> neverRadioPaths = m_database->flaggedPaths(Database::TrackFlag::NeverRadio);
            QVector<Track> livePicks;
            for (const Track &pick : std::as_const(start.picks)) {
                Track live = resolveRadioPick(pick.path, neverRadioPaths);
                if (!live.path.isEmpty()) {
                    livePicks.push_back(std::move(live));
                }
            }
            start.picks = std::move(livePicks);
            return !start.picks.isEmpty();
        },
        [this, request](PoolRadioStart start) { finishPoolRadioStart(request, std::move(start)); },
        std::move(hooks));
    return true;
}

void AppCore::finishPoolRadioStart(const PoolRadioRequest &request, PoolRadioStart start)
{
    ++m_radioRequestId;
    ++m_radioQueueRevision;
    setRadioLoading(false);
    m_radioBatchSize = request.batchSize;
    m_radioSessionWeights = request.weights;
    m_radioSessionDecay = request.sessionDecay;
    m_radioAdventurous = false;
    m_radioPickPaths.clear();
    m_radioShuffleSessionActive = false;
    m_radioSessionKind = request.mode.trimmed().toLower();
    m_radioSessionSeedPaths.clear();
    m_radioSessionSeedPath.clear();
    m_radioSessionAnchorMode = QStringLiteral("pinned");
    m_radioSessionArtistName.clear();
    m_radioSessionExploration = request.exploration;
    replaceRadioSession(std::make_unique<RadioSession>(std::move(*start.session)));
    recordRadioPicks(start.picks);
    for (const Track &track : start.picks) {
        if (!track.path.isEmpty()) {
            m_radioPickPaths.insert(track.path);
        }
    }

    installRadioProvider(/*markPicksAsRadio=*/true);
    m_player->setRadioActive(true);
    m_radioTopUpInProgress = true;
    m_player->clearAll();
    m_player->injectTracks(start.picks);
    m_player->playAt(0, true, false, /*explicitJump=*/true);
    m_radioTopUpInProgress = false;
    saveRadioSessionState();
}

void AppCore::cancelRadioStartPreparation()
{
    ++m_radioStartPreparationId;
    setRadioStartPreparing(false);
}

void AppCore::stopRadio()
{
    ++m_radioRequestId;
    ++m_radioQueueRevision;
    cancelRadioStartPreparation();
    m_radioTopUpInProgress = false;
    setRadioLoading(false);
    if (m_player != nullptr) {
        m_player->setRadioActive(false);
        m_player->setRadioProvider({});
    }
    replaceRadioSession({});
    m_radioPickPaths.clear();
    m_radioSessionKind.clear();
    m_radioSessionSeedPaths.clear();
    m_radioSessionSeedPath.clear();
    m_radioSessionAnchorMode = QStringLiteral("pinned");
    m_radioSessionArtistName.clear();
    // "Resets when a session ends" -- see setRadioAdventurous's doc comment.
    m_radioAdventurous = false;
    clearRadioSessionState();
    syncRadioShuffleSession();
}

void AppCore::setRadioLoading(bool loading)
{
    m_radioBatchLoading = loading;
    setRadioStartPreparing(m_radioStartPreparing);
}

void AppCore::setRadioStartPreparing(bool preparing)
{
    m_radioStartPreparing = preparing;
    const bool loading = m_radioBatchLoading || m_radioStartPreparing;
    if (m_radioLoading == loading) {
        return;
    }
    m_radioLoading = loading;
    emit radioLoadingChanged(loading);
}

QString AppCore::radioPickReason(const QString &path) const
{
    if (!m_radioSession) {
        return {};
    }

    const QList<TrackScorer::Component> components = m_radioSession->reasonComponentsFor(path);
    if (components.isEmpty()) {
        return {};
    }

    const QString sentence = ReasonText::sentence(components);
    const QString breakdown = ReasonText::breakdown(components);
    if (sentence.isEmpty()) {
        return breakdown;
    }
    if (breakdown.isEmpty()) {
        return sentence;
    }
    return sentence + QLatin1Char('\n') + breakdown;
}

bool AppCore::trackFlag(const QString &trackPath, const QString &flag) const
{
    if (m_database == nullptr) {
        return false;
    }
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) {
        return false;
    }
    return m_database->trackFlag(trackPath, parsed.value());
}

bool AppCore::setTrackFlagForSong(const QString &trackPath, const QString &flag, bool on)
{
    if (m_database == nullptr) {
        return false;
    }
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) {
        return false;
    }

    const QStringList paths = pathsForSongKeyOfTrack(trackPath);
    if (paths.isEmpty()) {
        return false;
    }
    for (const QString &path : paths) {
        if (!m_database->setTrackFlag(path, parsed.value(), on)) {
            return false;
        }
    }
    return true;
}

int AppCore::forgetTrackBehaviorForSong(const QString &trackPath, bool includeImportedListens)
{
    if (m_listenHistory == nullptr) {
        return 0;
    }
    const QStringList paths = pathsForSongKeyOfTrack(trackPath);
    if (paths.isEmpty()) {
        return 0;
    }
    return m_listenHistory->forgetTrackBehavior(paths, includeImportedListens);
}

int AppCore::radioExploration() const
{
    return m_database
        ? std::clamp(m_database->setting(QStringLiteral("radio.exploration"),
                                         QString::number(kDefaultRadioExploration)).toInt(), 0, 100)
        : kDefaultRadioExploration;
}

void AppCore::setRadioExploration(int value0To100, bool persist)
{
    const int clamped = std::clamp(value0To100, 0, 100);
    if (m_radioSession) {
        m_radioSession->setExploration(clamped);
        m_radioSessionExploration = clamped;
        ++m_radioSessionRevision;
        saveRadioSessionState();
    }
    if (persist && m_database != nullptr) {
        m_database->setSetting(QStringLiteral("radio.exploration"), QString::number(clamped));
    }
}

int AppCore::radioBatchSize() const
{
    return m_radioBatchSize;
}

void AppCore::setRadioBatchSize(int value1To100)
{
    m_radioBatchSize = std::clamp(value1To100, 1, 100);
    if (m_database != nullptr) {
        m_database->setSetting(QStringLiteral("radio.batchSize"), QString::number(m_radioBatchSize));
    }
}

int AppCore::radioRefillThreshold() const
{
    return m_radioRefillThreshold;
}

void AppCore::setRadioRefillThreshold(int value0To100)
{
    m_radioRefillThreshold = std::clamp(value0To100, 0, 100);
    if (m_database != nullptr) {
        m_database->setSetting(QStringLiteral("radio.refillThreshold"),
                               QString::number(m_radioRefillThreshold));
    }
    maybeTopUpRadioQueue();
}

QString AppCore::radioAnchorMode() const
{
    if (m_database != nullptr
        && m_database->setting(QStringLiteral("radio.anchorMode")) == QLatin1String("drift")) {
        return QStringLiteral("drift");
    }
    return QStringLiteral("pinned");
}

void AppCore::setRadioAnchorMode(const QString &mode)
{
    if (m_database == nullptr) {
        return;
    }
    m_database->setSetting(QStringLiteral("radio.anchorMode"),
                           mode == QLatin1String("drift") ? QStringLiteral("drift")
                                                            : QStringLiteral("pinned"));
}

bool AppCore::radioAdventurous() const
{
    return m_radioAdventurous;
}

void AppCore::setRadioAdventurous(bool on)
{
    m_radioAdventurous = on;
    if (m_radioSession) {
        // Live session: reflect the toggle immediately. Turning it off falls
        // back to the persisted setting, not whatever the session started at.
        m_radioSessionExploration = on ? kAdventurousExploration : radioExploration();
        m_radioSession->setExploration(m_radioSessionExploration);
        ++m_radioSessionRevision;
        saveRadioSessionState();
    }
    // No session yet: just arms the next startRadio (consumed + reset there).
}

void AppCore::appendRadioBatch(int count)
{
    if (!m_radioSession || m_player == nullptr || count <= 0 || m_radioTopUpInProgress) {
        return;
    }
    QSet<QString> exclude;
    const QVector<Track> &queue = m_player->queue();
    exclude.reserve(queue.size());
    for (const Track &track : queue) {
        exclude.insert(track.path);
    }
    const quint64 requestId = m_radioRequestId;
    const quint64 sessionRevision = m_radioSessionRevision;
    const quint64 queueRevision = m_radioQueueRevision;
    auto session = std::make_shared<RadioSession>(*m_radioSession);
    auto candidatePicks = std::make_shared<QVector<Track>>();
    auto *watcher = new QFutureWatcher<void>(this);
    m_radioTopUpInProgress = true;
    setRadioLoading(true);
    connect(watcher, &QFutureWatcher<void>::finished, this,
            [this, watcher, session, candidatePicks, exclude, requestId, sessionRevision, queueRevision]() {
        watcher->deleteLater();
        // A newer radio start owns both the loading indicator and the shared
        // in-progress flag. Its batch may already be running, so an older
        // watcher's completion must not clear either one.
        if (requestId != m_radioRequestId) {
            return;
        }
        m_radioTopUpInProgress = false;
        if (sessionRevision != m_radioSessionRevision || queueRevision != m_radioQueueRevision
            || m_player == nullptr || !m_player->radioActive() || !m_radioSession) {
            if (m_player != nullptr && m_player->radioActive() && m_radioSession) {
                maybeTopUpRadioQueue();
                if (!m_radioTopUpInProgress) {
                    setRadioLoading(false);
                }
            } else {
                setRadioLoading(false);
            }
            return;
        }

        const QSet<QString> neverRadioPaths = m_database != nullptr
            ? m_database->flaggedPaths(Database::TrackFlag::NeverRadio)
            : QSet<QString>{};
        QSet<QString> blockedPaths = neverRadioPaths;
        blockedPaths.unite(exclude);
        QStringList orderedPendingPaths;
        const QVector<Track> &liveQueue = m_player->queue();
        const int firstPendingRow = std::max(0, m_player->queueIndex() + 1);
        for (int row = firstPendingRow; row < liveQueue.size(); ++row) {
            const QString &path = liveQueue.at(row).path;
            if (m_radioPickPaths.contains(path)) {
                orderedPendingPaths.push_back(path);
            }
        }
        QVector<Track> picks;
        picks.reserve(candidatePicks->size());
        for (const Track &candidate : *candidatePicks) {
            const Track resolved = resolveRadioPick(candidate.path, blockedPaths);
            if (resolved.path.isEmpty()) {
                continue;
            }
            session->aliasResolvedPath(candidate.path, resolved.path);
            blockedPaths.insert(resolved.path);
            picks.push_back(resolved);
            orderedPendingPaths.push_back(resolved.path);
        }
        session->retainPendingPaths(orderedPendingPaths);

        m_radioSession = std::make_unique<RadioSession>(*session);
        ++m_radioSessionRevision;
        recordRadioPicks(picks);
        for (const Track &track : picks) {
            m_radioPickPaths.insert(track.path);
        }
        if (!picks.isEmpty()) {
            // Radio picks are queue-only: PlayerCore::injectTracks reuses the
            // single-JIT injection signal without mirroring into a playlist.
            m_player->injectTracks(picks);
        }
        saveRadioSessionState();
        setRadioLoading(false);
    });
    watcher->setFuture(QtConcurrent::run([session, candidatePicks, count, exclude]() {
        *candidatePicks = session->nextTracks(count, exclude, [](const QString &path) {
            Track placeholder;
            placeholder.path = path;
            return placeholder;
        });
    }));
}

void AppCore::maybeTopUpRadioQueue()
{
    if (m_radioTopUpInProgress || !m_radioSession || m_player == nullptr || !m_player->radioActive()) {
        return;
    }
    if (m_radioBatchSize <= 1) {
        return; // pure JIT mode: no queued-ahead rows to keep topped up
    }
    const int remaining = static_cast<int>(m_player->queue().size()) - 1 - m_player->queueIndex();
    if (remaining > m_radioRefillThreshold) {
        return;
    }
    appendRadioBatch(m_radioBatchSize);
}

bool AppCore::refreshRadioPicksBelow(int queueRow)
{
    if (!m_radioSession || m_player == nullptr || !m_player->radioActive()
        || m_radioTopUpInProgress) {
        return false;
    }

    const QVector<Track> &queue = m_player->queue();
    const int currentIndex = m_player->queueIndex();
    if (queueRow < currentIndex || queueRow < 0 || queueRow >= queue.size()) {
        return false;
    }

    QVector<int> staleRows;
    QStringList stalePaths;
    for (int row = queueRow + 1; row < queue.size(); ++row) {
        if (m_radioPickPaths.contains(queue.at(row).path)) {
            staleRows.push_back(row);
            stalePaths.push_back(queue.at(row).path);
        }
    }
    if (staleRows.isEmpty()) {
        return false;
    }

    for (const QString &path : stalePaths) {
        m_radioPickPaths.remove(path);
    }
    m_player->removeRows(staleRows);
    appendRadioBatch(static_cast<int>(staleRows.size()));
    return true;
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
        if (!recordingMbid.isEmpty()) {
            index.byRecordingMbid.insert(recordingMbid, path);
        }
        index.byArtistTitle.insert(ScrobbleBackfill::foldedArtistTitleKey(artist, title), path);
    }
    return index;
}

QString AppCore::startBackfill(const QString &service)
{
    const QString normalized = service.trimmed().toLower();
    if (normalized != QLatin1String("listenbrainz") && normalized != QLatin1String("lastfm")) {
        return QStringLiteral("unknown-service");
    }
    if (m_backfillRunning) {
        return QStringLiteral("already-running");
    }

    const ScrobbleBackfill::LibraryIndex index = buildLibraryIndex();
    const QString historyPath = listenHistoryPath();
    if (normalized == QLatin1String("listenbrainz")) {
        const QString token = m_database->setting(QStringLiteral("listenbrainz.token")).trimmed();
        if (token.isEmpty()) {
            return QStringLiteral("missing-credentials");
        }
        // A fresh, explicit start (manual or auto-resumed) means any earlier
        // cancel no longer applies — clear it so a later interruption can
        // auto-resume again. Auto-resume itself only gets here when the flag
        // was already clear, so this is a no-op on that path.
        if (m_listenHistory != nullptr && m_listenHistory->isOpen()) {
            m_listenHistory->setMetaValue(ScrobbleBackfill::CanceledMetaKey, QString());
        }
        m_backfillRunning = true;
        m_backfillStatus = BackfillStatus{};
        m_backfillStatus.service = ListenHistoryStore::ListenBrainz;
        m_backfillStatus.running = true;
        emit backfillStatusChanged();
        QMetaObject::invokeMethod(m_scrobbleBackfill, "startListenBrainzImport", Qt::QueuedConnection,
                                  Q_ARG(QString, token), Q_ARG(QString, historyPath),
                                  Q_ARG(ScrobbleBackfill::LibraryIndex, index));
    } else {
        const QString username = m_database->setting(QStringLiteral("lastfm.username")).trimmed();
        // API key fallback chain, mirroring MainWindow::lastFmApiKey().
        QString apiKey = m_database->setting(QStringLiteral("lastfm.apiKey")).trimmed();
        if (apiKey.isEmpty()) {
            apiKey = QString::fromLocal8Bit(qgetenv("LASTFM_API_KEY")).trimmed();
        }
        if (apiKey.isEmpty()) {
            apiKey = QString::fromStdString(LastFmCredentials::defaultApiKey()).trimmed();
        }
        if (username.isEmpty() || apiKey.isEmpty()) {
            return QStringLiteral("missing-credentials");
        }
        m_backfillRunning = true;
        m_backfillStatus = BackfillStatus{};
        m_backfillStatus.service = ListenHistoryStore::LastFm;
        m_backfillStatus.running = true;
        emit backfillStatusChanged();
        QMetaObject::invokeMethod(m_scrobbleBackfill, "startLastFmCountSync", Qt::QueuedConnection,
                                  Q_ARG(QString, apiKey), Q_ARG(QString, username),
                                  Q_ARG(QString, historyPath),
                                  Q_ARG(ScrobbleBackfill::LibraryIndex, index));
    }
    return QStringLiteral("started");
}

void AppCore::cancelBackfill()
{
    // Write the flag first (and from the main thread's own store instance) so
    // it survives even if the app quits before the worker thread acknowledges
    // the abort. Harmless when nothing is running or the job is Last.fm — the
    // flag only gates ListenBrainz auto-resume.
    if (m_listenHistory != nullptr && m_listenHistory->isOpen()) {
        m_listenHistory->setMetaValue(ScrobbleBackfill::CanceledMetaKey, QStringLiteral("1"));
    }
    QMetaObject::invokeMethod(m_scrobbleBackfill, "abort", Qt::QueuedConnection);
}

QString AppCore::resetBackfill(const QString &service)
{
    const QString normalized = service.trimmed().toLower();
    if (normalized != QLatin1String("listenbrainz") && normalized != QLatin1String("lastfm")) {
        return QStringLiteral("unknown-service");
    }
    // Refuse mid-run: the worker owns the live cursor/marker, so clearing it now
    // would race the import. Only one backfill runs at a time (m_backfillRunning
    // is engine-wide), so this covers "a backfill for that service is running".
    if (m_backfillRunning) {
        return QStringLiteral("already-running");
    }
    if (m_listenHistory == nullptr || !m_listenHistory->isOpen()) {
        return QStringLiteral("history-unavailable");
    }
    ScrobbleBackfill::clearCompletedMarker(*m_listenHistory, normalized);
    return QStringLiteral("reset");
}

void AppCore::maybeAutoResumeListenBrainzBackfill()
{
    if (!qApp->property("muzaiten.demoScreensDir").toString().isEmpty()) return;
    if (m_backfillRunning || m_listenHistory == nullptr || !m_listenHistory->isOpen()) {
        return;
    }
    const QString cursor = m_listenHistory->metaValue(ScrobbleBackfill::OldestTsMetaKey);
    const QString canceled = m_listenHistory->metaValue(ScrobbleBackfill::CanceledMetaKey);
    const QString token = m_database->setting(QStringLiteral("listenbrainz.token")).trimmed();
    if (cursor.isEmpty() || !canceled.isEmpty() || token.isEmpty()) {
        return;
    }
    qInfo("scrobble-backfill: resuming interrupted ListenBrainz import");
    startBackfill(QStringLiteral("listenbrainz"));
}

QJsonObject AppCore::handleIpcCommand(const QString &command, const QJsonObject &args)
{
    const auto error = [](const QString &message) {
        return QJsonObject{{QStringLiteral("error"), message}};
    };
    const auto status = [this] {
        return QJsonObject{{QStringLiteral("status"), ipcStatus()}};
    };

    if (command == QLatin1String("status")) {
        return ipcStatus();
    }
    if (command == QLatin1String("raise")) {
        // Build/show the window after this IPC callback returns — showWindow()
        // constructs a whole MainWindow and would otherwise pump the event loop
        // from inside the socket read handler (re-entrancy → use-after-free).
        QMetaObject::invokeMethod(this, [this]() { showWindow(); }, Qt::QueuedConnection);
        return status();
    }
    if (command == QLatin1String("play")) {
        m_player->play();
        return status();
    }
    if (command == QLatin1String("pause")) {
        m_playback->pause();
        return status();
    }
    if (command == QLatin1String("play-pause")) {
        m_player->togglePlayPause();
        return status();
    }
    if (command == QLatin1String("stop")) {
        m_player->stop();
        return status();
    }
    if (command == QLatin1String("next")) {
        m_player->next();
        return status();
    }
    if (command == QLatin1String("prev")) {
        m_player->previous();
        return status();
    }
    if (command == QLatin1String("seek")) {
        if (args.contains(QStringLiteral("offset_ms")) || args.contains(QStringLiteral("offsetMs"))) {
            const QJsonValue offset = args.contains(QStringLiteral("offset_ms"))
                ? args.value(QStringLiteral("offset_ms"))
                : args.value(QStringLiteral("offsetMs"));
            m_player->seekRelative(static_cast<qint64>(offset.toDouble()));
        } else if (args.contains(QStringLiteral("ms"))) {
            m_playback->seek(std::max<qint64>(0, static_cast<qint64>(args.value(QStringLiteral("ms")).toDouble())));
        } else {
            return error(QStringLiteral("seek needs \"ms\" or \"offset_ms\""));
        }
        return status();
    }
    if (command == QLatin1String("volume")) {
        double percent = 0.0;
        if (args.contains(QStringLiteral("percent"))) {
            percent = args.value(QStringLiteral("percent")).toDouble();
        } else if (args.contains(QStringLiteral("delta_percent")) || args.contains(QStringLiteral("deltaPercent"))) {
            const QJsonValue delta = args.contains(QStringLiteral("delta_percent"))
                ? args.value(QStringLiteral("delta_percent"))
                : args.value(QStringLiteral("deltaPercent"));
            percent = m_player->volume() * 100.0 + delta.toDouble();
        } else {
            return error(QStringLiteral("volume needs \"percent\" or \"delta_percent\""));
        }
        m_player->setVolume(percent / 100.0);
        return status();
    }
    if (command == QLatin1String("queue")) {
        QJsonArray tracks;
        for (int i = 0; i < m_player->queue().size(); ++i) {
            tracks.append(trackJson(m_player->queue().at(i), i));
        }
        return QJsonObject{{QStringLiteral("index"), m_player->queueIndex()},
                           {QStringLiteral("tracks"), tracks}};
    }
    if (command == QLatin1String("queue-jump")) {
        const int index = args.value(QStringLiteral("index")).toInt(-1);
        if (index < 0 || index >= m_player->queue().size()) {
            return error(QStringLiteral("queue-jump needs \"index\" in 0..%1").arg(m_player->queue().size() - 1));
        }
        m_player->playAt(index, true, false, /*explicitJump=*/true);
        return status();
    }
    if (command == QLatin1String("search")) {
        const QString text = args.value(QStringLiteral("query")).toString().trimmed();
        if (text.isEmpty()) {
            return error(QStringLiteral("search needs a non-empty \"query\""));
        }
        const int limit = std::clamp(args.value(QStringLiteral("limit")).toInt(50), 1, 500);
        QJsonArray results;
        for (const Track &track : m_database->searchTracksLike(text, limit)) {
            results.append(trackJson(track));
        }
        return QJsonObject{{QStringLiteral("results"), results}};
    }
    if (command == QLatin1String("play-file")) {
        const QString path = QFileInfo(args.value(QStringLiteral("path")).toString()).absoluteFilePath();
        if (path.isEmpty() || !QFileInfo::exists(path)) {
            return error(QStringLiteral("play-file needs an existing \"path\""));
        }
        Track track = m_database->trackForPath(path);
        if (track.path.isEmpty()) {
            const QFileInfo info(path);
            track.path = path;
            track.parentDir = info.absolutePath();
            track.filename = info.fileName();
            track.title = info.completeBaseName();
        }
        m_player->appendAndPlay(track);
        return status();
    }
    if (command == QLatin1String("enqueue")) {
        const QJsonArray pathsJson = args.value(QStringLiteral("paths")).toArray();
        if (pathsJson.isEmpty()) {
            return error(QStringLiteral("enqueue needs a non-empty \"paths\" array"));
        }
        QVector<Track> tracks;
        tracks.reserve(static_cast<int>(pathsJson.size()));
        for (const QJsonValue &value : pathsJson) {
            const QString path = QFileInfo(value.toString()).absoluteFilePath();
            if (path.isEmpty() || !QFileInfo::exists(path)) {
                continue;
            }
            Track track = m_database->trackForPath(path);
            if (track.path.isEmpty()) {
                const QFileInfo info(path);
                track.path = path;
                track.parentDir = info.absolutePath();
                track.filename = info.fileName();
                track.title = info.completeBaseName();
            }
            tracks.push_back(track);
        }
        if (tracks.isEmpty()) {
            return error(QStringLiteral("enqueue: none of the given paths exist"));
        }
        const bool play = args.value(QStringLiteral("play")).toBool();
        const bool next = args.value(QStringLiteral("next")).toBool();
        const int startIndex = next ? m_player->queueIndex() + 1 : static_cast<int>(m_player->queue().size());
        if (next) {
            m_player->playTracksNext(tracks);
        } else {
            m_player->appendTracks(tracks);
        }
        if (play) {
            m_player->playAt(startIndex, true, false, /*explicitJump=*/true);
        }
        QJsonObject reply = status();
        reply.insert(QStringLiteral("enqueued"), static_cast<int>(tracks.size()));
        return reply;
    }
    if (command == QLatin1String("rate")) {
        if (m_player->currentTrack().path.isEmpty()) {
            return error(QStringLiteral("no current track to rate"));
        }
        int rating = -1;
        if (!args.value(QStringLiteral("clear")).toBool()) {
            rating = args.contains(QStringLiteral("rating"))
                ? args.value(QStringLiteral("rating")).toInt(-1)
                : args.value(QStringLiteral("rating0To100")).toInt(-1);
            if (rating < 0 || rating > 100) {
                return error(QStringLiteral("rate needs \"rating\" in 0..100 or \"clear\": true"));
            }
        }
        const Track rated = m_player->currentTrack();
        const auto oldRating = m_database->trackRatingSnapshot(rated.path);
        bool ok = false;
        if (rating >= 0) {
            ok = m_database->setUserTrackRating(rated.path, rating);
            if (ok) {
                m_database->setPendingTrackRatingWrite(rated.path, rating, QStringLiteral("pending"));
            }
        } else {
            ok = m_database->clearUserTrackRating(rated.path);
            if (ok) {
                m_database->clearPendingTrackRatingWrite(rated.path);
            }
        }
        if (!ok) {
            return error(QStringLiteral("rate failed: %1").arg(m_database->lastError()));
        }
        Track eventTrack = rated;
        if (eventTrack.musicBrainz.recordingId.isEmpty()) {
            eventTrack.musicBrainz.recordingId = oldRating.mbRecordingId;
        }
        recordRatingEvent(eventTrack,
                          oldRating.hasUserRating,
                          oldRating.userRating0To100,
                          oldRating.effectiveRating0To100,
                          rating,
                          QStringLiteral("ipc"));
        m_player->updateTrackRating(rated.path, rating >= 0 ? rating : rated.rating0To100, rating >= 0);
        return status();
    }
    if (command == QLatin1String("scrobble-backfill")) {
        const QString service = args.value(QStringLiteral("service")).toString().trimmed().toLower();
        if (service == QLatin1String("cancel")) {
            cancelBackfill();
            return QJsonObject{{QStringLiteral("backfill"), QStringLiteral("cancel-requested")}};
        }
        if (service == QLatin1String("reset")) {
            const QString target = args.value(QStringLiteral("target")).toString().trimmed().toLower();
            const QString result = resetBackfill(target);
            if (result == QLatin1String("unknown-service")) {
                return error(QStringLiteral("scrobble-backfill reset needs a service: listenbrainz or lastfm"));
            }
            if (result == QLatin1String("already-running")) {
                return error(QStringLiteral("cannot reset while a backfill is running; cancel it first"));
            }
            if (result == QLatin1String("history-unavailable")) {
                return error(QStringLiteral("listen history store is unavailable"));
            }
            return QJsonObject{{QStringLiteral("backfill"), result}, {QStringLiteral("service"), target}};
        }
        if (service == QLatin1String("status")) {
            const BackfillStatus current = backfillStatus();
            return QJsonObject{
                {QStringLiteral("service"), current.service},
                {QStringLiteral("running"), current.running},
                {QStringLiteral("processed"), current.processed},
                {QStringLiteral("inserted"), current.inserted},
                {QStringLiteral("reachedTs"), static_cast<double>(current.reachedTs)},
                {QStringLiteral("totalListens"), static_cast<double>(current.totalListens)},
                {QStringLiteral("message"), current.lastMessage},
            };
        }
        const QString result = startBackfill(service);
        if (result == QLatin1String("unknown-service")) {
            return error(QStringLiteral("scrobble-backfill needs \"service\": \"listenbrainz\", \"lastfm\", \"status\", or \"cancel\""));
        }
        return QJsonObject{{QStringLiteral("backfill"), result}, {QStringLiteral("service"), service}};
    }
    if (command == QLatin1String("start-taste-radio")) {
        const QString name = args.value(QStringLiteral("name")).toString();
        if (!TasteProfiles::validName(name)) {
            return error(QStringLiteral("start-taste-radio needs a local seed name."));
        }
        const QString unavailable = QStringLiteral("unavailable-taste-seed");
        DeferredRadioReply reply(m_ipc, QStringLiteral("radio"), unavailable);
        switch (startTasteRadio(name, reply.hooks())) {
        case TasteRadioStart::Started:
            return reply.accepted();
        case TasteRadioStart::TooLarge:
            return reply.refused(QStringLiteral("taste-seed-too-large"));
        case TasteRadioStart::Unavailable:
            break;
        }
        return reply.refused(unavailable);
    }
    if (command == QLatin1String("start-radio")) {
        const QString path = QFileInfo(args.value(QStringLiteral("path")).toString()).absoluteFilePath();
        if (path.isEmpty()) {
            return error(QStringLiteral("start-radio needs a \"path\""));
        }
        const bool started = startRadio(path);
        return QJsonObject{{QStringLiteral("radio"),
                            started ? QStringLiteral("started") : QStringLiteral("unknown-track")}};
    }
    if (command == QLatin1String("start-artist-radio")) {
        const QString artist = args.value(QStringLiteral("artist")).toString().trimmed();
        if (artist.isEmpty()) {
            return error(QStringLiteral("start-artist-radio needs an \"artist\""));
        }
        DeferredRadioReply reply(m_ipc, QStringLiteral("radio"), QStringLiteral("unknown-artist"));
        return startArtistRadio(artist, reply.hooks()) ? reply.accepted()
                                                       : reply.refused(QStringLiteral("unknown-artist"));
    }
    if (command == QLatin1String("start-mix")) {
        const QString mode = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
        if (!RadioMix::modeFromString(mode)) {
            return QJsonObject{{QStringLiteral("mix"), QStringLiteral("unknown-mode")}};
        }
        DeferredRadioReply reply(m_ipc, QStringLiteral("mix"), QStringLiteral("empty-pool"));
        return startMix(mode, reply.hooks()) ? reply.accepted() : reply.refused(QStringLiteral("empty-pool"));
    }
    if (command == QLatin1String("radio-reasons")) {
        QJsonArray picks;
        if (m_radioSession) {
            QHash<QString, Track> queuedTracks;
            for (const Track &track : m_player->queue()) {
                if (!track.path.isEmpty() && !queuedTracks.contains(track.path)) {
                    queuedTracks.insert(track.path, track);
                }
            }
            for (const RadioSession::PickReason &reason : m_radioSession->pickReasons()) {
                QJsonObject pick{
                    {QStringLiteral("path"), reason.path},
                    {QStringLiteral("components"), reasonComponentsJson(reason.components)},
                    {QStringLiteral("sentence"), ReasonText::sentence(reason.components)},
                    {QStringLiteral("breakdown"), ReasonText::breakdown(reason.components)},
                };
                const auto queued = queuedTracks.constFind(reason.path);
                if (queued != queuedTracks.constEnd()) {
                    pick.insert(QStringLiteral("artist"), queued->artistName);
                    pick.insert(QStringLiteral("title"), queued->title.isEmpty() ? queued->filename : queued->title);
                }
                picks.append(pick);
            }
        }
        return QJsonObject{
            {QStringLiteral("active"), static_cast<bool>(m_radioSession)},
            {QStringLiteral("kind"), m_radioSessionKind},
            {QStringLiteral("picks"), picks},
        };
    }
    if (command == QLatin1String("stop-radio")) {
        stopRadio();
        return QJsonObject{{QStringLiteral("radio"), QStringLiteral("stopped")}};
    }
    return error(QStringLiteral("unknown command \"%1\"").arg(command));
}
