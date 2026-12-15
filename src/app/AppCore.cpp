#include "app/AppCore.h"
#include "core/StartupTiming.h"
#include "core/AllocatorTuning.h"

#include "domain/DomainCoordinator.h"
#include "app/RecoveryFolder.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "app/StartupStorage.h"
#include "app/TimingControl.h"
#include "app/LegacyConversion.h"
#include "app/LegacySource.h"
#include <QCryptographicHash>
#include <QFile>
#include <QPointer>
#include <QScopedValueRollback>
#include <QTextStream>
#include <QFutureWatcher>
#include <cstring>

#include "app/AppPaths.h"
#include "core/FoldKey.h"
#include "core/MediaRef.h"
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "db/WalCheckpointer.h"
#include "scanner/ArtworkCodec.h"
#include "features/AudioFingerprint.h"
#include "features/FeatureStore.h"
#include "features/FeatureStoreProvenance.h"
#include "features/QualityRank.h"
#include "features/SongIdentity.h"
#include "projections/FeaturesProjection.h"
#include "projections/HistoryAffinityProjection.h"
#include "fs/LinkRoot.h"
#include "core/SecretRedactor.h"
#include "core/TimingHistory.h"
#include "core/Version.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "runtime/LocalFileError.h"
#include "runtime/RuntimeIpcV2.h"
#include "core/PlaybackTiming.h"
#include "mpris/MprisService.h"
#include "core/TrackJson.h"
#include "search/SearchIndex.h"
#include "search/SearchSource.h"
#include "playback/AudioDeviceControl.h"
#include "playback/DirectDeviceResolver.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/PlaybackBackend.h"
#include "playback/PlaybackProfileJson.h"
#include "player/PlayerCore.h"
#include "reco/AffinityPool.h"
#include "reco/ArtistRadio.h"
#include "reco/WeightLearnerData.h"
#include "reco/RadioFilters.h"
#include "reco/RadioMix.h"
#include "reco/RadioProfile.h"
#include "reco/RadioSession.h"
#include "reco/ReasonText.h"
#include "reco/TrackScorer.h"
#include "scrobble/LastFmCredentials.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/PlayEventRecorder.h"
#include "scrobble/ScrobbleBackfill.h"
#include "runtime/QueueSession.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/ObservedPlayback.h"
#include "runtime/LocalCatalogue.h"
#include <QScopeGuard>
#include "runtime/OutputController.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/ScanService.h"
#include "scanner/CoreScanStore.h"
#include "scanner/LegacyScanStore.h"
#include "scanner/TagReader.h"
#include "runtime/ImportService.h"
#include "runtime/RatingSyncService.h"
#include "runtime/AnalysisService.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/CatalogueObservation.h"
#include "scrobble/HistoryWriter.h"
#include "db/SettingsMirror.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QDir>
#include <QLockFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QProcess>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <ranges>
#include <cerrno>
#include <cmath>
#include <fcntl.h>
#include <linux/openat2.h>
#include <optional>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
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

constexpr int kDefaultDeferredRadioTimeoutMs = 30000;
constexpr int kMaxDeferredRadioTimeoutMs = 300000;

bool parseDeferredRadioTimeoutMs(const QJsonObject &args, int *outMs, QString *outError)
{
    if (!args.contains(QStringLiteral("timeout_ms"))) {
        *outMs = kDefaultDeferredRadioTimeoutMs;
        return true;
    }
    const QJsonValue value = args.value(QStringLiteral("timeout_ms"));
    if (!value.isDouble()) {
        *outError = QStringLiteral("timeout_ms must be a positive number");
        return false;
    }
    const double ms = value.toDouble();
    if (!std::isfinite(ms) || ms <= 0.0) {
        *outError = QStringLiteral("timeout_ms must be a positive number");
        return false;
    }
    if (ms > static_cast<double>(kMaxDeferredRadioTimeoutMs)) {
        *outError = QStringLiteral("timeout_ms must not exceed %1 ms").arg(kMaxDeferredRadioTimeoutMs);
        return false;
    }
    *outMs = std::max(1, static_cast<int>(std::ceil(ms)));
    return true;
}

// The IPC answer to an artist, mix or taste-seed radio start. Inside an IPC
// request the answer waits for the start's outcome ("started", the given
// unavailable word, or "canceled" when a later start, Stop, client disconnect,
// or server deadline ended it); a direct call is answered "started" as soon as
// the start is accepted.
class DeferredRadioReply {
public:
    DeferredRadioReply(QObject *owner, IpcServer *ipc, QString key, QString unavailable,
                       std::function<void(quint64)> cancelPreparation,
                       int deadlineMs = kDefaultDeferredRadioTimeoutMs)
        : m_key(std::move(key))
        , m_deadlineMs(deadlineMs > 0 ? std::min(deadlineMs, kMaxDeferredRadioTimeoutMs)
                                      : kDefaultDeferredRadioTimeoutMs)
    {
        if (ipc == nullptr) {
            return;
        }
        auto state = std::make_shared<State>();
        state->owner = owner;
        state->ipc = ipc;
        state->requester = ipc->requester();
        state->key = m_key;
        state->unavailable = std::move(unavailable);
        state->cancelPreparation = std::move(cancelPreparation);
        state->deadline = QDeadlineTimer(m_deadlineMs, Qt::PreciseTimer);
        state->reply = ipc->deferReply([state]() {
            state->disconnected = true;
            state->stopTimer();
            if (!state->committed && state->cancelPreparation && state->preparationId != 0) {
                state->cancelPreparation(state->preparationId);
            }
        });
        if (state->reply) {
            m_state = std::move(state);
        } else if (ipc->isCurrentCallDeferralRefused()) {
            m_refused = true;
        }
    }

    bool refusedDeferral() const { return m_refused; }

    AppCore::RadioStartHooks hooks() const
    {
        if (!m_state) {
            return {};
        }
        AppCore::RadioStartHooks hooks;
        hooks.stillAccepted = [state = m_state]() {
            if (state->disconnected || state->replied || state->expireIfOverdue()) {
                return false;
            }
            return state->ipc != nullptr
                && state->ipc->isRequesterConnected(state->requester);
        };
        hooks.commitAcceptance = [state = m_state]() {
            return state->commit();
        };
        hooks.finished = [state = m_state](AppCore::RadioStartOutcome outcome) {
            if (!state->committed && state->expireIfOverdue()) {
                return;
            }
            state->stopTimer();
            if (state->replied || state->disconnected || state->timedOut) {
                return;
            }
            state->replied = true;
            QString word = QStringLiteral("started");
            if (outcome == AppCore::RadioStartOutcome::Unavailable) {
                word = state->unavailable;
            } else if (outcome == AppCore::RadioStartOutcome::Canceled) {
                word = QStringLiteral("canceled");
            }
            state->reply(QJsonObject{{state->key, word}});
        };
        return hooks;
    }

    QJsonObject accepted(quint64 preparationId) const
    {
        if (m_state) {
            m_state->preparationId = preparationId;
            if (!m_state->expireIfOverdue() && m_state->owner != nullptr) {
                auto *timer = new QTimer(m_state->owner);
                timer->setSingleShot(true);
                timer->setTimerType(Qt::PreciseTimer);
                m_state->timer = timer;
                QObject::connect(timer, &QTimer::timeout, m_state->owner, [state = m_state]() {
                    if (state->replied || state->disconnected || state->timedOut || state->committed) {
                        state->stopTimer();
                        return;
                    }
                    if (!state->expireIfOverdue() && state->timer != nullptr) {
                        const qint64 remaining = state->deadline.remainingTime();
                        state->timer->start(static_cast<int>(std::clamp<qint64>(remaining, 1, kMaxDeferredRadioTimeoutMs)));
                    }
                });
                const qint64 remaining = m_state->deadline.remainingTime();
                timer->start(static_cast<int>(std::clamp<qint64>(remaining, 0, kMaxDeferredRadioTimeoutMs)));
            }
        }
        return QJsonObject{{m_key, QStringLiteral("started")}};
    }

    QJsonObject refused(const QString &word) const
    {
        const QJsonObject payload{{m_key, word}};
        if (m_state && !m_state->replied) {
            m_state->stopTimer();
            m_state->replied = true;
            m_state->reply(payload);
        }
        return payload;
    }

private:
    struct State {
        QPointer<QObject> owner;
        QPointer<IpcServer> ipc;
        QPointer<QObject> requester;
        IpcServer::Reply reply;
        QPointer<QTimer> timer;
        QDeadlineTimer deadline;
        std::function<void(quint64)> cancelPreparation;
        QString key;
        QString unavailable;
        quint64 preparationId = 0;
        bool committed = false;
        bool disconnected = false;
        bool timedOut = false;
        bool replied = false;

        bool commit()
        {
            if (committed) {
                return true;
            }
            if (disconnected || replied || expireIfOverdue()) {
                return false;
            }
            if (ipc == nullptr || !ipc->isRequesterConnected(requester)) {
                disconnected = true;
                stopTimer();
                return false;
            }
            committed = true;
            stopTimer();
            return true;
        }

        bool expireIfOverdue()
        {
            if (committed) {
                return false;
            }
            if (timedOut) {
                return true;
            }
            if (deadline.isForever() || !deadline.hasExpired()) {
                return false;
            }
            stopTimer();
            timedOut = true;
            if (!replied && !disconnected) {
                replied = true;
                if (cancelPreparation && preparationId != 0) {
                    cancelPreparation(preparationId);
                }
                reply(QJsonObject{{QStringLiteral("error"),
                                  QStringLiteral("radio start timed out")}});
            }
            return true;
        }

        void stopTimer()
        {
            if (timer != nullptr) {
                timer->stop();
                timer->deleteLater();
                timer = nullptr;
            }
        }
    };

    std::shared_ptr<State> m_state;
    QString m_key;
    int m_deadlineMs = kDefaultDeferredRadioTimeoutMs;
    bool m_refused = false;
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

QJsonObject trackJson(const Track &track, int index = -1, const RuntimeIpcV2::TrackJsonContext *ctx = nullptr)
{
    return RuntimeIpcV2::trackToJson(track, index, ctx);
}

bool admittedCoreTrack(const Track &track)
{
    return track.hasServiceSource() || track.localFile.has_value()
        || track.localCatalogue.has_value() || track.mpdCatalogue
        || !track.queueOccurrenceBody.isEmpty();
}

// A sync row identifies a live occurrence. Its display fields cannot reconstruct
// the private catalogue, service routing or queue data needed for playback.
bool resolveQueueOccurrences(const QJsonArray &rows, const QVector<Track> &queue, QVector<Track> &out)
{
    QHash<QString, const Track *> remaining;
    remaining.reserve(queue.size());
    for (const Track &track : queue) {
        if (!track.queueOccurrenceId.isEmpty()) remaining.insert(track.queueOccurrenceId, &track);
    }
    out.reserve(rows.size());
    for (const auto &row : rows) {
        const auto requested = row.toObject();
        const auto *track = remaining.take(requested.value(QStringLiteral("occurrence_id")).toString());
        if (!track || track->path.isEmpty() || requested.value(QStringLiteral("path")) != track->path)
            return false;
        const auto live = trackJson(*track);
        for (const auto &key : {QStringLiteral("portable"), QStringLiteral("source_file"),
                                QStringLiteral("source_version"), QStringLiteral("source_album"),
                                QStringLiteral("source_track"), QStringLiteral("extension_connection_id"),
                                QStringLiteral("extension_id")}) {
            if (requested.contains(key) && requested.value(key) != live.value(key)) return false;
        }
        out.append(*track);
    }
    return true;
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

AppCore::AppCore(StoreGeneration generation, PlaybackBackend *backend, QObject *parent,
    const muzaiten::domain::HistoryPath *selected, bool demo)
    : QObject(parent), m_stores(std::move(generation)), m_demo(demo)
{
    const auto *scanner = selected ? &selected->corePath() : nullptr;
    try {
        m_profileLease = std::make_unique<LegacySource::ProfileLease>(m_stores, true);
    } catch (const StoreGeneration::Refusal &failure) {
        StartupStorage::fail(QStringLiteral("profile"), failure.path, QString::fromUtf8(failure.what()));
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
        m_storageWarnings.append(QStringLiteral("%1: %2 (%3)").arg(issue.store, issue.error, issue.path));
    }
    m_database = std::make_unique<Database>(QStringLiteral("main-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    if (!m_database->open(databasePath())) {
        StartupStorage::fail(QStringLiteral("library"), databasePath(), m_database->lastError());
    }
    StartupTiming::mark("library_open");
    if (m_selectedHistory) {
        m_database->setRejectContentGroupPinWrites(true);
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
    if (!scanner && !m_playlistDb->open(playlistDatabasePath())) {
        StartupStorage::fail(QStringLiteral("playlists"), playlistDatabasePath(), m_playlistDb->lastError());
    }

    const QString statePath = m_stores.settings(false).path();
    m_state = std::make_unique<SettingsStore>(statePath);
    if (!m_state->isOpen()) StartupStorage::fail(QStringLiteral("state"), statePath, m_state->lastError());
    StartupTiming::mark("settings_open");
    {
        const QString excludedKey = QStringLiteral("scan.excludedDirectories");
        const QString persistedExcluded = m_state->setting(excludedKey);
        if (persistedExcluded.isEmpty()) {
            m_database->removeSetting(excludedKey);
        } else {
            m_database->setSetting(excludedKey, persistedExcluded);
        }
    }
    connect(m_state->mirror().get(), &SettingsMirror::writeFailed, this,
            [this](quint64, const QString &error) { emit notice(QStringLiteral("Settings write failed: %1").arg(error), 15000); });
    connect(m_database->settingsMirror().get(), &SettingsMirror::writeFailed, this,
            [this](quint64, const QString &error) { emit notice(QStringLiteral("Library settings write failed: %1").arg(error), 15000); });
    if (!selected) {
        m_listenHistory = std::make_unique<ListenHistoryStore>(listenHistoryPath());
        if (!m_listenHistory->isOpen())
            StartupStorage::fail(QStringLiteral("history"), listenHistoryPath(), m_listenHistory->lastError());
        m_historyWriter = new HistoryWriter(legacyHistoryFile(),
            m_deliveryPath.legacyBridge ? m_deliveryPath.file : StoreFile{}, this);
        connect(m_historyWriter, &HistoryWriter::writeFailed, this, [this](quint64, const QString &error) {
            emit notice(QStringLiteral("Listening history write failed: %1").arg(error), 15000);
        });
    }
    // Rating, volume, queue, radio pick and play-event writes commit on this
    // thread; checkpointing their WALs here would stall the interactive write
    // that happens to cross the threshold. The scan writer's own library
    // connection keeps its automatic checkpoints.
    m_walCheckpointer = std::make_unique<WalCheckpointer>();
    if (m_walCheckpointer->watch(m_stores.library(false))) m_database->disableAutoCheckpoint();
    if (m_walCheckpointer->watch(m_stores.settings(false))) m_state->disableAutoCheckpoint();
    if (m_listenHistory && m_walCheckpointer->watch(legacyHistoryFile())) m_listenHistory->disableAutoCheckpoint();
    AppPaths::writeDefaultConfigIfMissing(m_stores.runtimeProfile());
    m_radioProfileStore.load(m_database->setting(QStringLiteral("radio.scoringWeights")).toUtf8());

    m_features = inspectedFeatures ? std::move(inspectedFeatures) : std::make_unique<FeatureStore>(featuresPath());
    if (QFileInfo::exists(featuresPath()) && !m_features->isOpen()) {
        m_storageWarnings.append(QStringLiteral("Analysis features unavailable: %1").arg(featuresPath()));
    }
    // Legacy startup can add the writer's indexes. A selected generation
    // opens the retained analysis store for reading.
    if (!m_selectedHistory && m_features->schemaVersion() == FeatureStore::maximumSchemaVersion
        && !m_features->missingIndexes().isEmpty()) {
        QTimer::singleShot(kFeatureIndexMaintenanceDelayMs, this, &AppCore::maintainFeatureIndexes);
    }
    StartupTiming::mark("operational_stores_open");
    if (!selected) StartupTiming::mark("storage_ready");
    const auto gstInitPolicy = isHeadlessRuntime()
        ? GStreamerPlaybackBackend::InitPolicy::Lazy
        : GStreamerPlaybackBackend::InitPolicy::Eager;
    m_player = new PlayerCore(backend != nullptr ? backend : new GStreamerPlaybackBackend(nullptr, gstInitPolicy), this);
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
    m_output = new OutputController(m_player, m_playback, m_directDevices, this);
    m_output->setProfileSaver([this](const PlaybackProfile &profile, QString *error) {
        const bool saved = saveActivePlaybackProfile(profile);
        if (error != nullptr) *error = playbackProfileSaveError();
        return saved;
    });
    m_output->initializeProfile(m_activePlaybackProfile);
    connect(m_output, &OutputController::profileChanged, this, [this](const PlaybackProfile &profile) {
        m_activePlaybackProfile = profile;
    });
    connect(m_output, &OutputController::notice, this, &AppCore::notice);
    connect(m_output, &OutputController::playbackResumed, this, &AppCore::resumeScrobblers);
    m_player->setPlaybackStartPlanner([this](const Track &track) {
        return m_output->playbackStartPlan(track);
    });
    m_player->setPathResolver([this, coreMode = bool(scanner)](const Track &track) {
        if (coreMode) {
            return m_queueSession->corePlaybackPath(track);
        }
        if (track.path.isEmpty() || (track.localFile && track.sampleRateHz <= 0 && track.channels <= 0)) {
            return QString();
        }
        const PathResolver resolver(track.localFile ? QVector<LinkRoot>{} : m_database->linkRoots());
        const PathResolution resolution = resolver.resolveLocalPath(track.path, PathUse::Read);
        return resolution.preferredPath;
    });
    if (scanner) {
        m_player->setTrackGuard(admittedCoreTrack);
    }
    m_player->setRandomTrackProvider([this](int count, const QSet<QString> &excludePaths) {
        return radioSources().randomTracks(count, excludePaths);
    });

    m_queueSession = new QueueSession(*m_player, *m_database, *m_playlistDb, *m_state, this, !scanner);
    connect(m_player, &PlayerCore::recommendationsAdded, m_queueSession, &QueueSession::markGenerated);
    connect(m_queueSession, &QueueSession::autoplayRunChanged, this, &AppCore::dynamicQueueStateChanged);
    connect(m_player, &PlayerCore::playNextAdded, this, [this](const QStringList &ids) {
        if (m_queueSession->hasObservedLink()) m_queueSession->markDetours(ids);
        if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == QLatin1String("finite")) {
            for (const QString &id : ids) {
                if (!id.isEmpty()) m_dynamicQueueContinuation->playNextDetours.insert(id);
            }
        }
    });
    m_queueAutoplay = m_state != nullptr
        && m_state->setting(QStringLiteral("queue.autoplay"), QStringLiteral("0")) == QStringLiteral("1");
    if (m_state != nullptr) {
        const QString storedSource = m_state->setting(QStringLiteral("queue.autoplay.source"), QStringLiteral("auto"));
        m_queueAutoplaySourcePref = normalizeAutoplaySourcePreference(storedSource).value_or(QStringLiteral("auto"));
    }
    loadExtensionMetadataCache();
    m_queueSession->setServiceRoutingProvider([this] { return serviceRouting(); });
    m_queueSession->setExtensionTrackHydrator(
        [this](QVector<Track> &tracks) { hydrateExtensionTracks(tracks); },
        [this]() { scheduleExtensionQueueBackfill(); });
    connect(m_queueSession, &QueueSession::failed, this, [this](const QString &error) { emit notice(error, 10000); });
    m_playbackStateKeeper = new PlaybackStateKeeper(*m_player, *m_playback, *m_database,
                                                   *m_state, *m_queueSession, this);
    connect(m_playbackStateKeeper, &PlaybackStateKeeper::resumeScrobblers, this, &AppCore::resumeScrobblers);
    connect(m_playbackStateKeeper, &PlaybackStateKeeper::failed, this, [this](const QString &error) {
        emit notice(QStringLiteral("Playback state save failed: %1").arg(error), 15000);
    });
    connect(m_output, &OutputController::playbackResumed, this, [this] { m_playbackStateKeeper->schedule(true); });
    std::unique_ptr<ScanStore> scanStore;
    if (scanner) {
        auto core = std::make_unique<CoreScanStore>(*scanner, *m_database);
        m_coreScanStore = core.get();
        scanStore = std::move(core);
    } else {
        scanStore = std::make_unique<LegacyScanStore>(m_stores.library(false), *m_database, m_stores.playlists(false));
    }
    m_scanService = new ScanService(std::move(scanStore), *m_state, this);
    m_importService = new ImportService(m_stores.library(false), scanner ? StoreFile{} : m_stores.playlists(false),
        scanner != nullptr, this);
    m_ratingSyncService = new RatingSyncService(m_stores.library(false), *m_database, *m_player, this, scanner != nullptr);
    if (m_coreScanStore) {
        m_coreScanStore->setRootAvailableCallback([this] {
            if (m_ratingSyncService) m_ratingSyncService->startCoreRatingWorker();
            scheduleLegacyIdentityReconciliation();
        });
        connect(m_scanService, &ScanService::finished, this, [this](const ScanOutcome &outcome) {
            if (outcome.error.isEmpty() && !outcome.canceled) {
                if (outcome.background && outcome.indexed > 0 && m_ratingSyncService)
                    m_ratingSyncService->startCoreRatingWorker();
                scheduleLegacyIdentityReconciliation();
            }
        });
    }
    m_analysisService = new AnalysisService(m_stores.library(false), m_stores.settings(false), featuresPath(), this);
    connect(m_scanService, &ScanService::busyChanged, this, [this](bool busy) {
        if (!busy) {
            m_activeScanState = {};
            m_fillSessionInitialPending = 0;
        }
        updateRecoveryBulkActivity();
    });
    connect(m_scanService, &ScanService::progress, this, [this](const ScanProgress &value) {
        m_activeScanState = {true, value.enumerated, value.total, value.processed, value.remaining, value.phase, value.background};
        if (!value.background) {
            m_fillSessionInitialPending = 0;
        } else if (value.phase == QLatin1String("filling")) {
            const qint64 liveRemaining = m_scanService != nullptr
                ? std::max<qint64>(value.remaining, m_scanService->pendingFillCount())
                : value.remaining;
            m_fillSessionInitialPending = std::max(m_fillSessionInitialPending, liveRemaining);
        }
    });
    connect(m_scanService, &ScanService::finished, this, [this](const ScanOutcome &outcome) {
        m_activeScanState = {};
        if (!outcome.background) m_fillSessionInitialPending = 0;
    });
    connect(m_scanService, &ScanService::notice, this, &AppCore::notice);
    connect(m_importService, &ImportService::notice, this, &AppCore::notice);
    connect(m_ratingSyncService, &RatingSyncService::notice, this, &AppCore::notice);
    connect(m_analysisService, &AnalysisService::notice, this, &AppCore::notice);
    QPointer<AppCore> guard(this);
    ArtworkCodec::setRuntimeWarningHandler([guard](const QString &message) {
        if (!guard) return;
        QMetaObject::invokeMethod(guard, [guard, message]() {
            if (guard) emit guard->notice(message, 12000);
        }, Qt::QueuedConnection);
    });
    connect(m_scanService, &ScanService::tracksCommitted, m_player, &PlayerCore::patchTracksFromMetadata);
    connect(m_scanService, &ScanService::tracksMarkedMissing, m_player, &PlayerCore::markTracksMissing);
    connect(m_scanService, &ScanService::tracksMarkedPresent, m_player, &PlayerCore::markTracksPresent);
    connect(m_ratingSyncService, &RatingSyncService::ratingEvent, this, [this](const RatingChange &change) {
        recordRatingEvent(change.track, change.hadOldUserRating, change.oldUserRating0To100,
                          change.oldEffectiveRating0To100, change.newRating0To100, change.sourceSurface, change.annotation);
    });
    connect(m_ratingSyncService, &RatingSyncService::queueChanged, this, [this] {
        m_queueSession->scheduleQueueStateSave(); m_playbackStateKeeper->schedule();
    });
    connect(m_analysisService, &AnalysisService::statusChanged, this, [this](const AnalysisStatus &status) {
        m_analysisRunning = status.running;
    });
    auto extensionPaths = ExtensionHost::defaultPaths(m_stores.profile().root.isEmpty() ? m_stores.profile() : m_stores.runtimeProfile());
    const auto releaseData = AppPaths::dataDir(m_stores.profile(), false);
    if (!releaseData.isEmpty()) extensionPaths.managedRoot = QDir(releaseData).filePath(QStringLiteral("managed-extensions"));
    m_extensions = new ExtensionHost(std::move(extensionPaths), *m_state, ExtensionHost::Timing{},
                                     this, ExtensionHost::ApprovalStart::AfterRecovery);
    StartupTiming::mark("extension_host_constructed");
    for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
        if (it.key().startsWith(QStringLiteral("ext-owner|0|")))
            m_extensions->notePublicTrackMetadata(it.key(), it.value().title, it.value().durationMs);
    }
    connect(m_extensions, &ExtensionHost::serviceRoutingChanged, m_player,
        [this, lastRouting = m_extensions->serviceRouting()](const auto &routing) mutable {
            if (m_shutdownStarted) return;
            const auto next = routing ? routing : ServiceRoutingTable::empty();
            if (lastRouting && *lastRouting == *next) return;
            const bool wasChecking = lastRouting && lastRouting->checkingFingerprints();
            lastRouting = next;
            if (m_queueSession) m_queueSession->serviceRoutingChanged();
            m_player->serviceRoutingChanged(wasChecking && !next->checkingFingerprints());
            if (!m_player->queue().isEmpty()
                || m_queueAutoplaySourcePref.startsWith(QLatin1String("extension:"))) {
                emit dynamicQueueStateChanged();
                if (!m_player->queue().isEmpty()) maybeTopUpDynamicQueue(m_player->queueIndex());
            }
        });
    connect(m_player, &PlayerCore::trackStartBlocked, this, [this](const QString &message) {
        emit notice(message, 8000);
    });
    connect(m_extensions, &ExtensionHost::extensionsChanged, this, [this]() {
        if (!m_shutdownStarted) {
            scheduleExtensionQueueBackfill();
            emit dynamicQueueStateChanged();
        }
    });
    auto &settings = scrobbleSettings();
    ScrobbleSessions::RetainedSettings retained;
    if (m_deliveryPath.legacyBridge) retained = [this](const QString &key) {
        return m_selectedHistory ? m_retainedScrobbles.value(key) : m_database->setting(key);
    };
    m_scrobbleSessions = std::make_unique<ScrobbleSessions>(settings, scrobbleSecrets(),
        m_operationalScrobbles ? m_scrobbleSettingsPath : databasePath(), std::move(retained));
    const auto vaultChanged = [this] {
        const bool unlocked = scrobbleSecrets().vaultState().unlocked;
        if (m_scrobbleVaultUnlocked != unlocked) {
            m_scrobbleVaultUnlocked = unlocked;
            if (!unlocked && m_lastFmAuthPermit && m_lastFmAuthBackend == ExtensionSecretBackend::Passphrase) {
                cancelLastFmAuthentication();
                emit lastFmAuthenticationFailed(QStringLiteral("The passphrase vault was locked."));
            }
            const auto destinations = scrobbleDestinations();
            for (const auto &item : destinations.items)
                if (m_scrobbleSessions->status(item.id).backend == ExtensionSecretBackend::Passphrase)
                    retryScrobbleCredential(item.id);
        }
        emit scrobbleCredentialsChanged({});
    };
    if (m_bridgeSecrets) m_bridgeSecrets->vaultChanged = vaultChanged;
    else connect(m_extensions, &ExtensionHost::secretVaultChanged, this, vaultChanged);
    m_player->setMediaResolver(&m_extensions->resolver());
    m_extensions->bindPlaybackArtwork(*m_player);
    connect(m_playback, &PlaybackBackend::playbackFingerprintReady, this, &AppCore::admitPlaybackFingerprintEvidence);
    m_extensions->setQueueBridge({
        .currentQueue = [this]() { return m_player ? m_player->queue() : QVector<Track>{}; },
        .beginEnqueue = [this](bool playNext) { return m_queueSession->beginExtensionEnqueue(playNext); },
    });
    connect(m_player, &PlayerCore::playbackSessionEvent, m_extensions, &ExtensionHost::recordSessionEvent);
    connect(m_extensions, &ExtensionHost::notice, this, &AppCore::notice);
    connect(m_extensions, &ExtensionHost::actionReady, this, [this](const ActionResult &result) {
        if (m_shutdownStarted) return;
        if (result.kind == QStringLiteral("play-now")) {
            const auto placement = resolvePlayPlacement(PlayItemClass::Item, PlayIntent::Default,
                                                        result.tracks.size() == 1);
            if (!result.tracks.isEmpty() || placement == QueuePlacement::Replace) {
                if (placement != QueuePlacement::Replace) {
                    if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
                    m_queueSession->setPlaylistMirrorSuppressed(true);
                }
                submitQueueTracks(result.tracks, placement, /*play=*/true);
                if (placement != QueuePlacement::Replace) {
                    m_queueSession->setPlaylistMirrorSuppressed(false);
                }
            }
        } else if (result.kind == QStringLiteral("play-next") || result.kind == QStringLiteral("enqueue")) {
            if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
            m_queueSession->setPlaylistMirrorSuppressed(true);
            if (result.kind == QStringLiteral("play-next")) m_player->playTracksNext(result.tracks);
            else appendIntendedTracks(result.tracks);
            m_queueSession->setPlaylistMirrorSuppressed(false);
        }
        if (!result.message.isEmpty()) emit notice(result.message, 7000);
    });
    m_mpris = new MprisService(this, false, m_player);
    if (!scanner) m_mpris->setDatabase(m_database.get());

    m_listenTracker = new ListenTracker(this);
    m_scrobbleThreshold = ListenTracker::loadPolicy(
        scrobbleSettings().setting(ListenTracker::thresholdSettingKey()));
    m_listenTracker->setPolicy(m_scrobbleThreshold);
    if (m_playbackStateKeeper) {
        m_playbackStateKeeper->setListenTracker(m_listenTracker);
    }
    connect(m_listenTracker, &ListenTracker::listenReached, this, [this](const Track &track, qint64 startedAtSecs) {
        if (m_playbackStateKeeper) {
            m_playbackStateKeeper->schedule(true);
        }
        // Only destinations enabled at this moment are owed the listen; one
        // enabled later must not inherit history it never saw.
        const ScrobbleDestinationSet destinations = scrobbleDestinations();
        QStringList owed;
        for (const ScrobbleDestination &destination : destinations.items) {
            if (destination.enabled && !m_removingScrobblers.contains(destination.id)) {
                owed << destination.id;
            }
        }
        const auto accepted = [this, destinations] {
            if (m_shutdownStarted) return;
            for (const ScrobbleDestination &destination : destinations.items) {
                if (!destination.enabled) continue;
                if (destination.type == ScrobbleDestination::Type::LastFm)
                    QMetaObject::invokeMethod(m_lastFmScrobbler, "uploadBacklog", Qt::QueuedConnection);
                else m_listenBrainzHub->uploadBacklog(destination.id);
            }
        };
        if (m_selectedHistory) recordSelectedListen(track, startedAtSecs, owed, accepted);
        else {
            const QString sessionId = m_player ? m_player->currentPlaybackSessionId() : QString{};
            const QString connectionId = m_player ? m_player->activeSource().connectionId : QString{};
            QString extensionId = m_player ? m_player->activeSource().extensionId : QString{};
            if (extensionId.isEmpty() && track.hasServiceSource()) {
                const auto route = serviceRouting()->routeTrack(track);
                if (route.status == ServiceRouteResult::Status::Routed) extensionId = route.extensionId;
            }
            if (extensionId.isEmpty()) {
                if (const auto ref = MediaRef::fromUri(track.path)) extensionId = ref->extensionId;
            }
            m_historyWriter->recordListen(track, startedAtSecs, owed,
                [this, track, sessionId, connectionId, extensionId, accepted](Async::Result<qint64> result) {
                    if (result.ok()) {
                        if (!extensionId.isEmpty() && !sessionId.isEmpty() && m_extensions) {
                            const QString listenId = QStringLiteral("legacy:%1").arg(*result.value);
                            if (m_player) m_player->attachListenId(sessionId, listenId);
                            m_extensions->correlateSessionListen(extensionId, sessionId, listenId,
                                track.localCatalogue ? track.localCatalogue->recording : QString{},
                                track.queueOccurrenceId, connectionId);
                        }
                        accepted();
                    }
                });
        }
    });

    m_playEventRecorder = new PlayEventRecorder(this);
    connect(m_playEventRecorder, &PlayEventRecorder::playEventReady, this,
            [this](ListenHistoryStore::PlayEvent event) {
                if (!m_selectedHistory) {
                    m_historyWriter->recordPlayEvent(event);
                    return;
                }
                auto track = ListenHistoryStore::trackSnapshot(event.track);
                if (event.track.localCatalogue) track.insert(QStringLiteral("recording"), event.track.localCatalogue->recording);
                if (event.track.localFile) track.insert(QStringLiteral("file"), event.track.localFile->id);
                if (recordSelectedHistoryEvent("play-event/1", {
                        {QStringLiteral("started_at"), event.startedAtSecs},
                        {QStringLiteral("ended_at"), event.endedAtSecs},
                        {QStringLiteral("played_ms"), event.playedMs},
                        {QStringLiteral("duration_ms"), event.durationMs},
                        {QStringLiteral("completion"), event.completion < 0 ? QJsonValue() : QJsonValue(event.completion)},
                        {QStringLiteral("outcome"), event.outcome},
                        {QStringLiteral("user_initiated"), event.userInitiated},
                        {QStringLiteral("source"), event.source},
                        {QStringLiteral("shuffle_mode"), event.shuffleMode},
                        {QStringLiteral("previous"), event.previousTrackPath},
                        {QStringLiteral("previous_recording"), event.previousRecording},
                        {QStringLiteral("session_id"), event.sessionId},
                        {QStringLiteral("track"), track}
                    })) {
                    const QString projPath = muzaiten::projections::historyAffinityProjectionPath(*m_selectedHistory);
                    if (const auto delta = muzaiten::projections::HistoryAffinityRegistry::deltaFor(projPath)) {
                        const QByteArray pathUtf8 = event.track.path.toUtf8();
                        const QByteArray fileUtf8 = event.track.localFile ? event.track.localFile->id.toUtf8() : QByteArray{};
                        const QByteArray recUtf8 = event.track.localCatalogue
                            ? (!event.track.localCatalogue->canonicalRecording.isEmpty()
                                  ? event.track.localCatalogue->canonicalRecording.toUtf8()
                                  : event.track.localCatalogue->recording.toUtf8())
                            : QByteArray{};
                        delta->recordPlay(
                            std::string_view(pathUtf8.constData(), static_cast<std::size_t>(pathUtf8.size())),
                            std::string_view(fileUtf8.constData(), static_cast<std::size_t>(fileUtf8.size())),
                            std::string_view(recUtf8.constData(), static_cast<std::size_t>(recUtf8.size())),
                            event.startedAtSecs,
                            event.outcome == QLatin1String("finished"),
                            WeightLearnerData::isEarlySkip(event.outcome, event.playedMs, event.durationMs));
                    }
                }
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
    connect(m_player, &PlayerCore::aboutToInjectLibraryTrack, this, [this](const Track &track) {
        m_injectedOccurrence = track.queueOccurrenceId;
    });
    connect(m_player, &PlayerCore::trackFinished, m_playEventRecorder,
            &PlayEventRecorder::trackFinishedNaturally);
    connect(m_player, &PlayerCore::playbackCleared, m_playEventRecorder,
            &PlayEventRecorder::playbackCleared);
    connect(m_player, &PlayerCore::playbackCleared, this, [this]() {
        m_currentPlayingSource.clear();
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
    if (m_selectedHistory) {
        m_scrobbleBackfill->selectHistory(m_deliveryPath,
            [this, worker = QPointer(m_scrobbleBackfill)](QString account, auto rows, auto reply) {
                QMetaObject::invokeMethod(this, [this, worker, account = std::move(account), rows = std::move(rows),
                    reply = std::move(reply)]() mutable {
                    publishBackfillPage(account, std::move(rows),
                        [worker, reply = std::move(reply)](int count, QString error) {
                            if (worker) QMetaObject::invokeMethod(worker, [reply, count, error = std::move(error)] {
                                reply(count, error);
                            }, Qt::QueuedConnection);
                        });
                }, Qt::QueuedConnection);
            });
    }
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
                m_backfillStatus.storedTotal = m_listenHistory ? m_listenHistory->importedListenCount(source) : 0;
                if (m_selectedHistory && source == ListenHistoryStore::ListenBrainz) {
                    const auto history = muzaiten::domain::HistoryStore::open(*m_selectedHistory);
                    if (history) m_backfillStatus.storedTotal = static_cast<int>(history->importedListenCount().value_or(0));
                }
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
                const auto lb = ScrobbleDestinationConfig::listenBrainzId();
                if (std::exchange(m_backfillResumePending, false)
                    && !m_shutdownStarted && !m_scrobbleSessions->busy(lb) && !m_removingScrobblers.contains(lb)) {
                    maybeAutoResumeListenBrainzBackfill();
                }
            });
    connect(m_scrobbleBackfill, &ScrobbleBackfill::failed, this,
            [this](const QString &source, const QString &message) {
                m_backfillRunning = false;
                m_backfillStatus.service = source;
                m_backfillStatus.running = false;
                m_backfillStatus.lastMessage = message;
                qWarning("scrobble-backfill[%s]: failed: %s", qPrintable(source), qPrintable(message));
                emit backfillStatusChanged();
                const auto lb = ScrobbleDestinationConfig::listenBrainzId();
                if (std::exchange(m_backfillResumePending, false)) {
                    if (!m_shutdownStarted && !m_scrobbleSessions->busy(lb) && !m_removingScrobblers.contains(lb)) {
                        maybeAutoResumeListenBrainzBackfill();
                    }
                    return;
                }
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
    {
        IpcServer::ClientLimits limits = m_ipc->limits();
        limits.maxRequestBytes = 512 * 1024;
        limits.maxOutboundBytes = 4 * 1024 * 1024;
        limits.maxReadyReplyBytes = 4 * 1024 * 1024;
        limits.maxPendingDeferredReplies = 128;
        limits.maxDeltaBacklog = 256;
        m_ipc->setLimits(limits);
    }
    m_runtimeIpcV2 = new RuntimeIpcV2(*this, this);

    setupMprisWiring();
    setupScrobbleWiring();
    connect(m_lastFmScrobbler, &LastFmScrobbler::authenticationUrlReady, this,
            [this](quint64 attempt, const QUrl &url) {
        if (attempt == m_lastFmAuthAttempt && m_lastFmAuthPermit && scrobbleCurrent(m_lastFmAuthPermit))
            emit lastFmAuthenticationUrlReady(url);
    });
    connect(m_lastFmScrobbler, &LastFmScrobbler::authenticationFailed, this,
            [this](quint64 attempt, const QString &message) {
        if (attempt == m_lastFmAuthAttempt && m_lastFmAuthPermit && scrobbleCurrent(m_lastFmAuthPermit)) {
            m_lastFmAuthPermit.reset();
            emit lastFmAuthenticationFailed(message);
        }
    });
    connect(m_lastFmScrobbler, &LastFmScrobbler::authenticationSucceeded, this,
            [this](quint64 attempt, const QString &username, const QString &sessionKey) {
        if (attempt != m_lastFmAuthAttempt || !m_lastFmAuthPermit || !scrobbleCurrent(m_lastFmAuthPermit)) return;
        const auto id = ScrobbleDestinationConfig::lastFmId();
        m_scrobbleSessions->store(id, m_lastFmAuthBackend, ScrobbleSessions::secret(sessionKey),
            [this, id, username, attempt](ScrobbleSessions::Result result) {
            if (attempt != m_lastFmAuthAttempt) return;
            m_lastFmAuthPermit.reset();
            if (result != ScrobbleSessions::Result::Ok) {
                emit lastFmAuthenticationFailed(QStringLiteral("Could not save the Last.fm session. Check its credential storage."));
                emit scrobbleCredentialsChanged(id);
                return;
            }
            scrobbleSettings().setSetting(QStringLiteral("lastfm.username"), username);
            auto destinations = scrobbleDestinations();
            destinations.setEnabled(id, true);
            invalidateScrobbleDestination(id);
            if (m_configuredScrobblers.find(id) && m_configuredScrobblers.find(id)->enabled)
                configureScrobbleDestination(*m_configuredScrobblers.find(id));
            else setScrobbleDestinations(destinations);
            emit scrobbleCredentialsChanged(id);
            emit lastFmAuthenticationSucceeded(username);
        }, m_lastFmAuthPermit, username);
    });
    connect(m_lastFmScrobbler, &LastFmScrobbler::disabledAfterFailures, this, [this](const QString &message) {
        auto destinations = scrobbleDestinations();
        destinations.setEnabled(ScrobbleDestinationConfig::lastFmId(), false);
        setScrobbleDestinations(destinations);
        emit notice(message, 10000);
        emit scrobbleDestinationDisabled(ScrobbleDestinationConfig::lastFmId(), message);
    });
    connect(m_listenBrainzHub, &ListenBrainzHub::disabledAfterFailures, this,
            [this](const QString &destination, const QString &message) {
        auto destinations = scrobbleDestinations();
        destinations.setEnabled(destination, false);
        setScrobbleDestinations(destinations);
        emit notice(message, 10000);
        emit scrobbleDestinationDisabled(destination, message);
    });
    if (!selected) {
        m_extensions->startReportStorage();
        sweepOrphanScrobbleTokens();
        StartupTiming::mark("recovery_ready");
        reconfigureScrobblers();
        restoreQueueSession();
    }
    updateMprisCapabilities();
    if (!selected && !publishExternalControls() && isHeadlessRuntime()) {
        StartupStorage::fail(QStringLiteral("ipc"), IpcSocket::serverPath(m_ipcStateDir),
                             m_ipc ? m_ipc->lastError() : QStringLiteral("IPC socket unavailable"));
    }

    // Eagerly resume an interrupted ListenBrainz backfill, but not immediately:
    // give startup I/O (library/db opens, scan resume, tray/mpris wiring) a
    // window to settle first so the import doesn't compete with it for disk
    // and CPU right as the app comes up.
    if (!selected) QTimer::singleShot(20000, this, &AppCore::maybeAutoResumeListenBrainzBackfill);
}

void AppCore::restoreQueueSession()
{
    if (m_catalogueOwner) m_queueSession->setCoreSourceDirectories(m_database->scanRoots());
    StartupTiming::mark("queue_restore_start");
    if (!m_queueSession->loadQueueState()) return;
    restorePlaybackModes();
    if (m_player->queueIndex() >= 0) {
        m_player->presentTrack(m_player->queue().at(m_player->queueIndex()));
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
    // Normal destruction follows beginShutdown. A caller that releases a core
    // directly still cannot destroy a live QThread or join its event loop.
    for (QThread *thread : {m_lastFmThread, m_scrobbleBackfillThread}) {
        if (thread != nullptr && thread->isRunning()) {
            thread->setParent(nullptr);
            connect(thread, &QThread::finished, thread, &QObject::deleteLater);
            thread->quit();
        }
    }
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
    const QByteArray markerPath = qgetenv("MUZAITEN_TEST_QUEUE_REFRESH_MARKER");
    if (!markerPath.isEmpty() && m_queueSession->scheduleCoreSnapshotRefresh()) {
        QFile marker(QString::fromLocal8Bit(markerPath));
        if (marker.open(QIODevice::WriteOnly)) marker.write("posted\n");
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
    ++m_radioRequestId;
    ++m_radioShuffleSyncId;
    cancelRadioStartPreparation();
    m_playbackStateKeeper->shutdown();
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
    disconnect(m_mpris, nullptr, this, nullptr);
    disconnect(m_mpris, nullptr, m_player, nullptr);
    const auto arrived = [this, drain] {
        if (--drain->pending != 0) return;
        // Every producer is stopped before the store barriers are posted.
        const auto flushStores = [this, drain] {
            const auto pending = std::make_shared<int>(m_operationalScrobbles ? 4 : 3);
            const auto stored = [this, drain, pending](bool ok) {
                drain->clean = drain->clean && ok;
                if (--*pending != 0) return;
                const auto workers = std::make_shared<int>(2 + int(bool(m_historyWriter)) + int(bool(m_operationalScrobbles)));
                const auto retired = [this, drain, workers] {
                    if (--*workers != 0) return;
                    QTimer::singleShot(0, this, [drain] { if (drain->done) drain->done(drain->clean); });
                };
                drain->clean = drain->clean && !m_historyStorageFailed;
                if (m_historyWriter) {
                    connect(m_historyWriter, &HistoryWriter::stopped, this, retired, Qt::SingleShotConnection);
                    m_historyWriter->stop();
                }
                connect(m_state->mirror().get(), &SettingsMirror::stopped, this, retired, Qt::SingleShotConnection);
                connect(m_database->settingsMirror().get(), &SettingsMirror::stopped, this, retired, Qt::SingleShotConnection);
                if (m_operationalScrobbles) {
                    const auto mirror = m_operationalScrobbles->settingsMirror();
                    connect(mirror.get(), &SettingsMirror::stopped, this, retired, Qt::SingleShotConnection);
                    mirror->stop();
                }
                m_state->mirror()->stop();
                m_database->settingsMirror()->stop();
            };
            m_state->mirror()->flush(this, stored);
            m_database->settingsMirror()->flush(this, stored);
            if (m_operationalScrobbles) m_operationalScrobbles->settingsMirror()->flush(this, stored);
            m_queueSession->flushCoreQueue(stored);
        };
        if (m_ratingContextInFlight || !m_pendingRatingContextRecords.empty()) {
            m_ratingContextDrained = flushStores;
            pumpRatingContextRecords();
        } else {
            flushStores();
        }
    };

    ++drain->pending;
    m_walCheckpointer->shutdown(this, arrived);
    if (!m_radioWorkers.isEmpty()) {
        ++drain->pending;
        connect(this, &AppCore::radioWorkersIdle, this, arrived, Qt::SingleShotConnection);
    }
    ++drain->pending;
    connect(m_scanService, &ScanService::stopped, this, arrived, Qt::SingleShotConnection);
    m_scanService->shutdown();
    if (m_runtimeIpcV2 != nullptr) {
        ++drain->pending;
        m_runtimeIpcV2->beginShutdown(arrived);
    }
    ++drain->pending;
    connect(m_importService, &ImportService::stopped, this, arrived, Qt::SingleShotConnection);
    m_importService->shutdown();
    ++drain->pending;
    connect(m_ratingSyncService, &RatingSyncService::stopped, this, [drain, arrived](bool clean) {
        drain->clean = drain->clean && clean;
        arrived();
    }, Qt::SingleShotConnection);
    m_ratingSyncService->shutdown();
    if (m_activeFlagSubmits > 0 || !m_queuedFlagBatches.empty()) {
        ++drain->pending;
        m_flagWritesDrained = arrived;
    }
    if (m_legacyIdentityReconciling) {
        ++drain->pending;
        m_legacyIdentityDrained = arrived;
    }
    if (m_featuresMaintenanceWorker != nullptr) {
        ++drain->pending;
        m_featuresMaintenanceDrained = arrived;
    }
    if (m_activeAdHocAdmissions > 0) {
        ++drain->pending;
        m_adHocAdmissionsDrained = arrived;
    }
    ++drain->pending;
    connect(m_analysisService, &AnalysisService::stopped, this, arrived, Qt::SingleShotConnection);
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
            m_catalogueOwner->flush(this, [this, stored = std::move(stored)](bool ok) {
                // A native listen acknowledgement can enqueue a paired retry.
                if (m_pendingSelectedListens) m_selectedListensDrained = [stored, ok] { stored(ok); };
                else stored(ok);
            });
        } else if (m_historyWriter) {
            m_historyWriter->flush(this, std::move(stored));
        } else {
            stored(false);
        }
    });
    ++drain->pending;
    m_listenBrainzHub->shutdown(arrived);
    for (QThread *thread : {m_lastFmThread, m_scrobbleBackfillThread}) {
        if (thread == nullptr || !thread->isRunning()) continue;
        ++drain->pending;
        connect(thread, &QThread::finished, this, [thread, arrived] {
            thread->wait();
            arrived();
        }, Qt::SingleShotConnection);
        thread->quit();
    }
    if (m_featureIndexProcess != nullptr) {
        ++drain->pending;
        connect(m_featureIndexProcess, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                this, arrived, Qt::SingleShotConnection);
        if (m_featureIndexProcess->state() == QProcess::NotRunning) arrived();
        else m_featureIndexProcess->kill();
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
        m_catalogueOwner->flush(this, [ready = std::move(ready)](bool) {
            if (ready) ready();
        });
        return;
    }
    if (ready) ready();
}

void AppCore::endLibraryRootsUpdate(std::optional<QVector<ScanRoot>> updated)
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
    roots.reserve(static_cast<std::size_t>(enabled.size()));
    QStringList rootKeys;
    rootKeys.reserve(enabled.size());
    for (const auto &root : enabled) {
        const QByteArray encoded = QFile::encodeName(root.path);
        roots.push_back(encoded.toStdString());
        rootKeys.push_back(root.path);
    }
    std::ranges::sort(roots);
    const auto dup = std::ranges::unique(roots);
    roots.erase(dup.begin(), dup.end());
    rootKeys.sort();
    rootKeys.removeDuplicates();

    QString cleanStamp;
    if (m_state) {
        if (const auto cut = m_catalogueOwner->currentCut()) {
            const auto corePath = m_selectedHistory->corePath();
            cleanStamp = QStringLiteral("%1|%2|%3").arg(
                QString::fromStdString(corePath.generationId().text()),
                QString::number(cut->coreFrontier),
                rootKeys.join(QLatin1Char('\x1f')));
            if (m_state->setting(QStringLiteral("startup.legacyIdentityCleanStamp")) == cleanStamp) {
                finishLegacyIdentityReconciliation();
                return;
            }
        }
    }
    auto cancel = std::make_shared<std::atomic_bool>(false);
    m_legacyIdentityCancel = cancel;
    auto result = std::make_shared<CoreResult<LegacySource::LegacyIdentityReconciliationPlan>>(
        LegacySource::LegacyIdentityReconciliationPlan{});
    auto corePath = m_selectedHistory->corePath();
    auto *worker = QThread::create([corePath = std::move(corePath), roots = std::move(roots), cancel, result] {
        try {
            *result = LegacySource::planLegacyIdentityReconciliation(
                corePath, std::optional(roots), [cancel] { return cancel->load(std::memory_order_acquire); });
        } catch (...) {
            *result = std::unexpected(CoreError{CoreErrorCode::Storage, "Legacy identity reconciliation failed"});
        }
    });
    worker->setObjectName(QStringLiteral("muzaiten-legacy-identity"));
    m_legacyIdentityWorker = worker;
    connect(worker, &QThread::finished, this, [this, worker, cancel, result, retriesLeft, cleanStamp] {
        worker->wait();
        if (m_legacyIdentityWorker == worker) m_legacyIdentityWorker = nullptr;
        worker->deleteLater();
        if (m_shutdownStarted || m_libraryRootsUpdateDepth > 0
            || cancel->load(std::memory_order_acquire) || !m_catalogueOwner
            || !*result || (*result)->links.empty()) {
            if (!m_shutdownStarted && m_libraryRootsUpdateDepth == 0
                && !cancel->load(std::memory_order_acquire) && *result && (*result)->links.empty()
                && m_state && !cleanStamp.isEmpty()) {
                m_state->setSetting(QStringLiteral("startup.legacyIdentityCleanStamp"), cleanStamp);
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
    worker->start();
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
        currentRoots.push_back(QFile::encodeName(root.path).toStdString());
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
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
        ReconcileLegacyIdentities{
            run->enabledRoots,
            std::move(chunk),
            run->at},
        run->expectedFrontier};
    auto sent = m_catalogueOwner->submit(this, std::move(command),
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

QString AppCore::ipcStoreGeneration() const
{
    if (m_selectedHistory) {
        return QString::fromStdString(m_selectedHistory->corePath().generationId().text());
    }
    return m_ipcStoreGeneration;
}

void AppCore::setIpcStoreGeneration(QString generation)
{
    m_ipcStoreGeneration = std::move(generation);
}

void AppCore::bumpIpcIncarnation()
{
    ++m_ipcIncarnation;
    m_ipcDedupWindows.clear();
    m_ipcDedupActorLru.clear();
    m_ipcDedupGlobalEntries.clear();
    m_ipcDedupTotalBytes = 0;
}

void AppCore::setIpcClock(std::function<qint64()> clock)
{
    m_ipcClock = std::move(clock);
}

void AppCore::setIpcDedupPolicy(qint64 windowMs, int maxEntriesPerActor)
{
    m_ipcDedupWindowMs = windowMs;
    m_ipcDedupMaxEntries = std::max(1, maxEntriesPerActor);
}

void AppCore::setIpcDedupBounds(int maxActors, qsizetype maxTotalBytes)
{
    m_ipcDedupMaxActors = std::max(1, maxActors);
    m_ipcDedupMaxTotalBytes = std::max<qsizetype>(1024, maxTotalBytes);
    enforceIpcDedupBounds(0);
}

AppCore::IpcDedupStats AppCore::ipcDedupStats() const
{
    return {
        static_cast<int>(m_ipcDedupWindows.size()),
        static_cast<int>(m_ipcDedupGlobalEntries.size()),
        m_ipcDedupTotalBytes,
        m_ipcDedupMaxActors,
        m_ipcDedupMaxTotalBytes,
    };
}

void AppCore::evictIpcDedupEntry(const QString &dedupKey, quint64 commandId, bool updateFloor)
{
    auto windowIt = m_ipcDedupWindows.find(dedupKey);
    if (windowIt == m_ipcDedupWindows.end()) {
        return;
    }
    auto entryIt = windowIt->entries.find(commandId);
    if (entryIt == windowIt->entries.end()) {
        return;
    }
    m_ipcDedupGlobalEntries.erase(entryIt->globalIt);
    const qsizetype bytes = entryIt->estimatedBytes;
    windowIt->totalBytes = std::max<qsizetype>(0, windowIt->totalBytes - bytes);
    m_ipcDedupTotalBytes = std::max<qsizetype>(0, m_ipcDedupTotalBytes - bytes);
    if (updateFloor) {
        windowIt->evictedFloorId = std::max(windowIt->evictedFloorId, commandId);
    }
    windowIt->entries.erase(entryIt);
    while (!windowIt->order.empty() && !windowIt->entries.contains(windowIt->order.front())) {
        windowIt->order.pop_front();
    }
}

void AppCore::sweepExpiredIpcDedupEntries(qint64 nowMs)
{
    if (m_ipcDedupWindowMs < 0) {
        return;
    }
    while (!m_ipcDedupGlobalEntries.empty()) {
        const IpcDedupGlobalRef front = m_ipcDedupGlobalEntries.front();
        if (nowMs - front.recordedAtMs <= m_ipcDedupWindowMs) {
            break;
        }
        const auto sizeBefore = m_ipcDedupGlobalEntries.size();
        evictIpcDedupEntry(front.dedupKey, front.commandId, /*updateFloor=*/true);
        if (m_ipcDedupGlobalEntries.size() == sizeBefore) {
            m_ipcDedupGlobalEntries.pop_front();
        }
    }
}

void AppCore::evictOldestIpcDedupActor()
{
    if (m_ipcDedupActorLru.empty()) {
        return;
    }
    const QString victimKey = m_ipcDedupActorLru.back();
    m_ipcDedupActorLru.pop_back();
    auto victimIt = m_ipcDedupWindows.find(victimKey);
    if (victimIt == m_ipcDedupWindows.end()) {
        return;
    }
    for (auto it = victimIt->entries.begin(); it != victimIt->entries.end(); ++it) {
        m_ipcDedupGlobalEntries.erase(it->globalIt);
    }
    m_ipcDedupTotalBytes = std::max<qsizetype>(0, m_ipcDedupTotalBytes - victimIt->totalBytes);
    m_ipcDedupWindows.erase(victimIt);
}

void AppCore::enforceIpcDedupBounds(qsizetype incomingBytes)
{
    while (static_cast<int>(m_ipcDedupWindows.size()) > m_ipcDedupMaxActors && !m_ipcDedupActorLru.empty()) {
        evictOldestIpcDedupActor();
    }
    while (!m_ipcDedupGlobalEntries.empty()
           && m_ipcDedupTotalBytes + incomingBytes > m_ipcDedupMaxTotalBytes) {
        const IpcDedupGlobalRef front = m_ipcDedupGlobalEntries.front();
        const auto sizeBefore = m_ipcDedupGlobalEntries.size();
        evictIpcDedupEntry(front.dedupKey, front.commandId, /*updateFloor=*/true);
        if (m_ipcDedupGlobalEntries.size() == sizeBefore) {
            m_ipcDedupGlobalEntries.pop_front();
        }
    }
}

qint64 AppCore::ipcNowMs() const
{
    return m_ipcClock ? m_ipcClock() : QDateTime::currentMSecsSinceEpoch();
}

QJsonObject AppCore::ipcPromptJson() const
{
    if (!m_output) return {};
    const auto active = m_output->activePrompt();
    if (!active.has_value()) return {};
    QJsonArray allowedTiers;
    for (const auto tier : active->allowedTiers) {
        allowedTiers.append(muzaiten::accessTierName(tier));
    }
    return {
        {QStringLiteral("request_id"), static_cast<qint64>(active->requestId)},
        {QStringLiteral("kind"), QStringLiteral("dsd-takeover")},
        {QStringLiteral("device_label"), active->deviceLabel},
        {QStringLiteral("issued_monotonic_ms"), static_cast<qint64>(active->issuedMonotonicMs)},
        {QStringLiteral("deadline_monotonic_ms"), static_cast<qint64>(active->deadlineMonotonicMs)},
        {QStringLiteral("default_action"), active->defaultAction == muzaiten::RuntimePrompt::Action::Accept
            ? QStringLiteral("accept") : QStringLiteral("decline")},
        {QStringLiteral("allowed_tiers"), allowedTiers},
    };
}

bool AppCore::isHeadlessRuntime() const
{
    const auto *app = QCoreApplication::instance();
    if (!app) return true;
    if (app->property("muzaiten.headlessRuntime").isValid()) {
        return app->property("muzaiten.headlessRuntime").toBool();
    }
    return !app->inherits("QGuiApplication");
}

void AppCore::completeShutdownReplies(bool clean)
{
    const auto replies = std::exchange(m_pendingShutdownReplies, {});
    if (replies.isEmpty()) return;
    const QJsonObject payload{
        {QStringLiteral("requested"), true},
        {QStringLiteral("drained"), true},
        {QStringLiteral("clean"), clean},
        {QStringLiteral("exit_code"), clean ? 0 : 1},
        {QStringLiteral("pid"), QCoreApplication::applicationPid()},
    };
    for (const auto &reply : replies) {
        if (reply) reply(payload);
    }
}

QJsonObject AppCore::ipcRuntimeInfo() const
{
    bool startupComplete = m_startupComplete.load(std::memory_order_acquire);
    if (!startupComplete) {
        const QJsonArray rows = TimingHistory::instance().timeline();
        for (auto it = rows.end(); it != rows.begin();) {
            const QJsonObject row = (*--it).toObject();
            if (row.value(QStringLiteral("phase")).toString() == QLatin1String("runtime_ready")) {
                startupComplete = row.value(QStringLiteral("ok")).toBool();
                break;
            }
        }
    }
    const QString stateDir = !m_ipcStateDir.isEmpty()
        ? m_ipcStateDir
        : AppPaths::stateDir(m_stores.profile(), false);
    QString version = QCoreApplication::applicationVersion();
    if (version.isEmpty()) {
        version = QString::fromLatin1(muzaiten::buildVersion);
    }
    return {
        {QStringLiteral("protocol_version"), RuntimeIpcV2::kProtocolVersion},
        {QStringLiteral("multiplexed_requests"), true},
        {QStringLiteral("v2_capabilities"), RuntimeIpcV2::v2Capabilities()},
        {QStringLiteral("pid"), QCoreApplication::applicationPid()},
        {QStringLiteral("headless"), isHeadlessRuntime()},
        {QStringLiteral("version"), version},
        {QStringLiteral("profile"), IpcSocket::profileId(stateDir)},
        {QStringLiteral("generation"), ipcStoreGeneration()},
        {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
        {QStringLiteral("startup_complete"), startupComplete},
        {QStringLiteral("runtime_socket"), m_ipc ? m_ipc->serverPath() : QString{}},
        {QStringLiteral("connected_clients"), m_ipc ? m_ipc->connectedClientCount() : 0},
        {QStringLiteral("queue_total_count"), m_player ? static_cast<int>(m_player->queue().size()) : 0},
    };
}

QJsonArray AppCore::ipcQueueArray() const
{
    QJsonArray tracks;
    if (!m_player) return tracks;
    RuntimeIpcV2::TrackJsonContext ctx;
    ctx.radioPickPaths = &m_radioPickPaths;
    ctx.generatedOccurrenceIds = m_queueSession ? &m_queueSession->generatedOccurrenceIds() : nullptr;
    ctx.core = this;
    for (int i = 0; i < m_player->queue().size(); ++i) {
        const auto &track = m_player->queue().at(i);
        auto json = trackJson(track, i, &ctx);
        if (m_runtimeIpcV2) {
            m_runtimeIpcV2->addTrackNavigation(json, track);
            m_runtimeIpcV2->addQueueTrackIndicators(json, track, i, m_player->queueIndex(),
                                                     m_player->playNextInsertIndex());
        }
        tracks.append(std::move(json));
    }
    return tracks;
}

QJsonArray AppCore::ipcQueueSlice(const QJsonObject &args, bool defaultSliced, QueueSliceSpec &spec) const
{
    constexpr int kMaxSliceLimit = 1000;
    constexpr int kDefaultSliceLimit = 200;

    const int total = m_player ? static_cast<int>(m_player->queue().size()) : 0;
    const bool hasOffset = args.contains(QStringLiteral("offset"));
    const bool hasLimit = args.contains(QStringLiteral("limit"));
    const bool aroundCurrent = args.value(QStringLiteral("around_current")).toBool(false);
    const bool sliced = defaultSliced || hasOffset || hasLimit || aroundCurrent;

    spec.totalCount = total;
    spec.sliced = sliced;

    if (!sliced) {
        spec.offset = 0;
        spec.limit = 0;
        spec.hasMore = false;
        return ipcQueueArray();
    }

    const qint64 rawLimit = hasLimit
        ? args.value(QStringLiteral("limit")).toInteger(kDefaultSliceLimit)
        : kDefaultSliceLimit;
    const int limit = static_cast<int>(std::clamp<qint64>(rawLimit, 0, kMaxSliceLimit));

    int offset = 0;
    if (aroundCurrent) {
        const int current = m_player ? m_player->queueIndex() : -1;
        const int anchor = (current >= 0 && current < total) ? current : 0;
        const int maxStart = std::max(0, total - limit);
        offset = std::clamp(anchor - (limit / 2), 0, maxStart);
    } else {
        const qint64 rawOffset = args.value(QStringLiteral("offset")).toInteger(0);
        offset = static_cast<int>(std::clamp<qint64>(rawOffset, 0, total));
    }

    const int end = std::min(total, offset + limit);
    spec.offset = offset;
    spec.limit = limit;
    spec.hasMore = end < total;

    QJsonArray tracks;
    if (!m_player || offset >= end) {
        return tracks;
    }
    const auto &queue = m_player->queue();
    RuntimeIpcV2::TrackJsonContext ctx;
    ctx.radioPickPaths = &m_radioPickPaths;
    ctx.generatedOccurrenceIds = m_queueSession ? &m_queueSession->generatedOccurrenceIds() : nullptr;
    ctx.core = this;
    for (int i = offset; i < end; ++i) {
        const auto &track = queue.at(i);
        auto json = trackJson(track, i, &ctx);
        if (m_runtimeIpcV2) {
            m_runtimeIpcV2->addTrackNavigation(json, track);
            m_runtimeIpcV2->addQueueTrackIndicators(json, track, i, m_player->queueIndex(),
                                                     m_player->playNextInsertIndex());
        }
        tracks.append(std::move(json));
    }
    return tracks;
}

void AppCore::publishIpcCoveringDelta(const QString &domain, const QStringList &changedKeys,
                                      const QString &actorId, quint64 commandId)
{
    if (!m_ipc) return;
    QJsonObject delta{
        {QStringLiteral("type"), QStringLiteral("delta")},
        {QStringLiteral("domain"), domain},
        {QStringLiteral("revision"), static_cast<qint64>(m_ipcEffectWatermark)},
        {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
        {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
        {QStringLiteral("queue_size"), static_cast<int>(m_player ? m_player->queue().size() : 0)},
        {QStringLiteral("queue_index"), m_player ? m_player->queueIndex() : -1},
        {QStringLiteral("current_occurrence_id"), m_player ? m_player->currentOccurrenceId() : QString{}},
        {QStringLiteral("changed_keys"), QJsonArray::fromStringList(changedKeys)},
        {QStringLiteral("status"), ipcStatus()},
    };
    if (!actorId.isEmpty()) delta.insert(QStringLiteral("actor_id"), actorId);
    if (commandId != 0) delta.insert(QStringLiteral("command_id"), static_cast<qint64>(commandId));
    m_ipc->publishEvent(domain, m_ipcEffectWatermark, delta);
}

void AppCore::publishIpcMilestone(const QString &stage, quint64 commandId, const QString &actorId,
                                  quint64 watermark, const QString &playInstanceId,
                                  const QString &supersededBy, quint64 supersededByCommandId,
                                  const QString &reportingSessionId,
                                  const QString &errorCode, const QString &errorMessage)
{
    if (!m_ipc) return;
    QJsonObject milestone{
        {QStringLiteral("type"), QStringLiteral("milestone")},
        {QStringLiteral("domain"), QStringLiteral("milestones")},
        {QStringLiteral("stage"), stage},
        {QStringLiteral("effect_watermark"), static_cast<qint64>(watermark)},
        {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
        {QStringLiteral("actor_id"), actorId},
    };
    if (commandId != 0) milestone.insert(QStringLiteral("command_id"), static_cast<qint64>(commandId));
    if (!playInstanceId.isEmpty()) milestone.insert(QStringLiteral("play_instance_id"), playInstanceId);
    if (!supersededBy.isEmpty()) milestone.insert(QStringLiteral("superseded_by_play_instance_id"), supersededBy);
    if (supersededByCommandId != 0) milestone.insert(QStringLiteral("superseded_by_command_id"), static_cast<qint64>(supersededByCommandId));
    if (!reportingSessionId.isEmpty()) milestone.insert(QStringLiteral("reporting_session_id"), reportingSessionId);
    if (!errorCode.isEmpty()) milestone.insert(QStringLiteral("error_code"), errorCode);
    if (!errorMessage.isEmpty()) milestone.insert(QStringLiteral("error"), errorMessage);
    m_ipc->publishEvent(QStringLiteral("milestones"), watermark, milestone);
}

QJsonObject AppCore::ipcDiagnosticStatus() const
{
    QJsonObject ipcDiag = m_ipc ? m_ipc->diagnosticsJson(m_ipcEffectWatermark) : QJsonObject{};
    QJsonArray pins = ipcDiag.value(QStringLiteral("external_pins")).toArray();
    if (const auto transfer = m_portableActive.lock()) {
        pins.append(QJsonObject{
            {QStringLiteral("pin_id"), QStringLiteral("portable-transfer-staging")},
            {QStringLiteral("owner"), QStringLiteral("portable-ipc")},
            {QStringLiteral("reason"), QStringLiteral("Active portable bundle staging directory")},
            {QStringLiteral("base_generation"), ipcStoreGeneration()},
            {QStringLiteral("bytes_held"), 0},
            {QStringLiteral("reclaimable"), false},
        });
        ipcDiag.insert(QStringLiteral("external_pins"), pins);
    }

    QJsonObject out{
        {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
        {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
        {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
        {QStringLiteral("status"), ipcStatus()},
        {QStringLiteral("ipc"), ipcDiag},
        {QStringLiteral("dedup_cache"), QJsonObject{
            {QStringLiteral("tracked_actors"), static_cast<int>(m_ipcDedupWindows.size())},
            {QStringLiteral("total_entries"), static_cast<int>(m_ipcDedupGlobalEntries.size())},
            {QStringLiteral("total_bytes"), static_cast<qint64>(m_ipcDedupTotalBytes)},
            {QStringLiteral("max_actors"), m_ipcDedupMaxActors},
            {QStringLiteral("max_total_bytes"), static_cast<qint64>(m_ipcDedupMaxTotalBytes)},
        }},
        {QStringLiteral("external_pins"), pins},
        {QStringLiteral("timing"), QJsonObject{
            {QStringLiteral("startup"), TimingHistory::instance().timeline()},
            {QStringLiteral("playback"), TimingHistory::instance().playback({}, false)},
        }},
    };
    const QString gen = ipcStoreGeneration();
    if (!gen.isEmpty()) {
        out.insert(QStringLiteral("generation"), gen);
    }
    if (m_extensions != nullptr) {
        out.insert(QStringLiteral("extensions"), m_extensions->handleIpc(QStringLiteral("extensions-status"), {}));
    }
    return muzaiten::SecretRedactor::global().redactJson(out);
}
void AppCore::initializeScrobbleDelivery()
{
    const auto generation = m_selectedHistory
        ? QString::fromStdString(m_selectedHistory->corePath().generationId().text()) : QString();
    try {
        if (const auto bridge = m_stores.legacyContinuityProfile()) {
            const auto lockPath = QDir(bridge->state).filePath(QStringLiteral(".legacy-delivery.lock"));
            StorePaths::privateFile(StorePaths::absolute(lockPath));
            m_bridgeDeliveryLease = std::make_unique<QLockFile>(lockPath);
            m_bridgeDeliveryLease->setStaleLockTime(0);
            if (!m_bridgeDeliveryLease->tryLock(0))
                StartupStorage::fail(QStringLiteral("scrobble delivery"), lockPath,
                    QStringLiteral("Another runtime owns the installation's legacy delivery ledger"));
            const auto file = m_stores.inputFile(QDir(bridge->state).filePath(QStringLiteral("scrobble-delivery.sqlite")));
            const ScrobbleDeliveryStore ledger({file, ScrobbleDeliveryStore::legacyGeneration});
            if (!ledger.isOpen())
                StartupStorage::fail(QStringLiteral("scrobble delivery"), file.path(), ledger.lastError());
            const auto original = ledger.metaValue(QStringLiteral("source"));
            if (original.isEmpty())
                StartupStorage::fail(QStringLiteral("scrobble delivery"), file.path(),
                    QStringLiteral("The delivery ledger has no verified legacy source"));
            if (!m_stores.matchesLegacySourceIdentity(original))
                StartupStorage::fail(QStringLiteral("scrobble delivery"), file.path(),
                    QStringLiteral("The legacy installation does not own this delivery ledger"));
            m_deliveryPath = {file, generation, true};
            const auto &home = m_stores.profile();
            if (m_selectedHistory) {
                const auto source = QDir(home.data).filePath(QStringLiteral("library.sqlite"));
                const auto settingsCache = QDir(bridge->state).filePath(QStringLiteral(".legacy-scrobble-settings.cache"));
                m_retainedScrobbles = LegacySource::readOriginalScrobbleSettings(source, bridge->cache, settingsCache);
                // On ordinary adopted profiles, ExtensionHost runs on home and owns the
                // shared ExtensionSecrets instance; only isolated roots need a separate one.
                if (!home.root.isEmpty()) {
                    const auto state = AppPaths::stateDir(home, false);
                    const auto data = QDir(AppPaths::dataDir(home, false)).filePath(QStringLiteral("extensions-data"));
                    m_bridgeSecrets = std::make_unique<ExtensionSecrets>(
                        QStringList{home.root, home.config, state, data}, state, ExtensionSecretBackend::Keyring);
                }
            } else {
                m_scrobbleSettingsPath = QDir(bridge->data).filePath(QStringLiteral("library.sqlite"));
                m_operationalScrobbles = std::make_unique<Database>(QStringLiteral("shared-scrobble-routes"));
                if (!m_operationalScrobbles->open(m_scrobbleSettingsPath))
                    StartupStorage::fail(QStringLiteral("scrobble routes"),
                        m_scrobbleSettingsPath, m_operationalScrobbles->lastError());
            }
        }
    } catch (const StoreGeneration::Refusal &failure) {
        StartupStorage::fail(QStringLiteral("scrobble delivery"), failure.path, QString::fromUtf8(failure.what()));
    }
    if (!m_selectedHistory) return;
    if (m_deliveryPath.isEmpty()) m_deliveryPath = {m_stores.scrobbleDelivery(), generation};
    m_delivery = std::make_unique<ScrobbleDeliveryStore>(m_deliveryPath);
    if (!m_delivery->isOpen())
        StartupStorage::fail(QStringLiteral("scrobble delivery"), m_deliveryPath.file.path(), m_delivery->lastError());
}

Database &AppCore::scrobbleSettings() const
{
    return m_operationalScrobbles ? *m_operationalScrobbles : *m_database;
}

ExtensionSecrets &AppCore::scrobbleSecrets() const
{
    return m_bridgeSecrets ? *m_bridgeSecrets : m_extensions->nativeSecrets();
}

QString AppCore::scrobbleApplicationSetting(const QString &key) const
{
    if (key != QLatin1String("lastfm.apiKey") && key != QLatin1String("lastfm.sharedSecret")) {
        return {};
    }
    const auto configured = scrobbleSettings().setting(key);
    if (!configured.isEmpty()) return configured;
    if (m_deliveryPath.legacyBridge && m_selectedHistory) return m_retainedScrobbles.value(key);
    return m_operationalScrobbles ? m_database->setting(key) : QString();
}

QPair<QString, QString> AppCore::resolvedLastFmCredentials() const
{
    if (qgetenv("MUZAITEN_TEST_DISABLE_LASTFM_CREDENTIALS") == "1") return {};

    QString key = scrobbleApplicationSetting(QStringLiteral("lastfm.apiKey")).trimmed();
    if (key.isEmpty()) key = QString::fromLocal8Bit(qgetenv("LASTFM_API_KEY")).trimmed();
    if (key.isEmpty()) key = QString::fromStdString(LastFmCredentials::defaultApiKey()).trimmed();
    QString secret = scrobbleApplicationSetting(QStringLiteral("lastfm.sharedSecret")).trimmed();
    if (secret.isEmpty()) secret = QString::fromLocal8Bit(qgetenv("LASTFM_SHARED_SECRET")).trimmed();
    if (secret.isEmpty()) secret = QString::fromStdString(LastFmCredentials::defaultSharedSecret()).trimmed();
    return {key, secret};
}

void AppCore::setScrobbleOffline(bool offline)
{
    scrobbleSettings().setSetting(QStringLiteral("scrobble.offline"), offline ? QStringLiteral("true") : QStringLiteral("false"));
    reconfigureScrobblers();
}

ScrobbleDestinationSet AppCore::scrobbleDestinations() const
{
    return ScrobbleDestinationConfig::load(
        [this](const QString &key) { return scrobbleSettings().setting(key); });
}

void AppCore::sweepOrphanScrobbleTokens()
{
    Database &settings = scrobbleSettings();
    const QString document = settings.setting(ScrobbleDestinationConfig::documentSettingKey());
    QJsonParseError parseError;
    const QJsonDocument parsed = QJsonDocument::fromJson(document.toUtf8(), &parseError);
    // Only a parseable destinations document is authoritative about which
    // custom token rows lack an owner; missing or malformed JSON preserves
    // existing token rows so manual recovery stays possible.
    const bool authoritative = parseError.error == QJsonParseError::NoError && parsed.isObject()
        && parsed.object().value(QStringLiteral("destinations")).isArray();
    if (!authoritative) {
        return;
    }
    const ScrobbleDestinationSet loaded = ScrobbleDestinationConfig::fromJson(document);
    const QStringList tokenKeys = settings.settingKeys(ScrobbleDestinationConfig::customTokenSettingPrefix());
    for (const QString &key : ScrobbleDestinationConfig::orphanTokenKeys(tokenKeys, loaded)) {
        if (!settings.removeSetting(key)) {
            qWarning("AppCore: failed to remove orphan scrobble token setting: %s", qPrintable(key));
        }
    }
}

void AppCore::setScrobbleDestinations(const ScrobbleDestinationSet &destinations)
{
    ScrobbleDestinationConfig::save(
        [this](const QString &key, const QString &value) { scrobbleSettings().setSetting(key, value); },
        destinations);
    reconfigureScrobblers();
}

void AppCore::saveScrobbleDestination(const ScrobbleDestination &destination, bool newDestination)
{
    if (m_removingScrobblers.contains(destination.id)) return;
    auto destinations = scrobbleDestinations();
    auto found = std::ranges::find(destinations.items, destination.id, &ScrobbleDestination::id);
    if (found == destinations.items.end()) {
        if (!newDestination) return;
        destinations.items.append(destination);
    } else {
        *found = destination;
    }
    setScrobbleDestinations(destinations);
}

void AppCore::removeScrobbleDestination(const QString &id)
{
    using Stage = ScrobbleRemovalStatus::Stage;
    using Result = ScrobbleSessions::Result;
    if (m_shutdownStarted || !ScrobbleDestinationConfig::isCustomId(id) || m_removingScrobblers.contains(id)) return;
    if (!scrobbleDestinations().find(id)) {
        emit scrobbleRemovalChanged(id, {Stage::Removed});
        return;
    }

    m_removingScrobblers.insert(id);
    emit scrobbleRemovalChanged(id, {Stage::Removing});
    const auto finish = [this, id](ScrobbleRemovalStatus status, bool syncDisconnected = false) {
        m_removingScrobblers.remove(id);
        if (syncDisconnected) {
            if (const auto *destination = m_configuredScrobblers.find(id)) {
                configureScrobbleDestination(*destination, /*preserveSameRouteInFlight=*/false);
            }
        }
        emit scrobbleRemovalChanged(id, status);
    };
    disconnectScrobbleCredential(id, [this, id, finish](Result result) {
        if (result != Result::Ok) {
            finish({Stage::CredentialFailed, result});
            restoreScrobblePermit(id);
            return;
        }
        const auto remove = [this, id, finish](bool cleaned) {
            if (!cleaned) {
                finish({Stage::HistoryFailed}, /*syncDisconnected=*/true);
                return;
            }
            auto destinations = scrobbleDestinations();
            const auto *current = destinations.find(id);
            if (!current) {
                finish({Stage::Removed});
                return;
            }
            const auto removed = *current;
            destinations.items.removeAll(removed);
            const auto key = ScrobbleDestinationConfig::documentSettingKey();
            if (!scrobbleSettings().setSetting(key, ScrobbleDestinationConfig::toJson(destinations))) {
                finish({Stage::ConfigurationFailed}, /*syncDisconnected=*/true);
                return;
            }
            reconfigureScrobblers();
            scrobbleSettings().settingsMirror()->flush(this, [this, key, removed, finish](bool saved) {
                if (!saved) {
                    auto latest = scrobbleDestinations();
                    // Keep a retryable, disconnected row and retain other edits.
                    latest.items.append(removed);
                    scrobbleSettings().setSetting(key, ScrobbleDestinationConfig::toJson(latest));
                    reconfigureScrobblers();
                }
                finish({saved ? Stage::Removed : Stage::ConfigurationFailed}, /*syncDisconnected=*/!saved);
            });
        };
        if (m_delivery) {
            remove(m_delivery->forgetDestination(id) >= 0);
        } else {
            // Legacy barriers order removal behind already accepted listens.
            m_historyWriter->write([id](ListenHistoryStore &store) { return store.forgetDestination(id); },
                [remove](Async::Result<qint64> cleaned) { remove(cleaned.ok()); });
        }
    });
}

void AppCore::retireScrobbleInFlight(const QString &id)
{
    if (m_shutdownStarted) return;
    if (id == ScrobbleDestinationConfig::lastFmId()) {
        if (m_lastFmScrobbler) {
            QMetaObject::invokeMethod(m_lastFmScrobbler, &LastFmScrobbler::retireInFlight, Qt::QueuedConnection);
        }
        return;
    }
    if (m_listenBrainzHub) {
        m_listenBrainzHub->retireInFlight(id);
    }
}

ScrobblePermit AppCore::scrobbleUploadPermit(const QString &id)
{
    auto &permit = m_scrobbleUploadPermits[id];
    if (!permit) {
        permit = makeScrobblePermit();
    }
    return permit;
}

void AppCore::invalidateScrobbleUploadPermit(const QString &id)
{
    if (auto permit = m_scrobbleUploadPermits.take(id)) {
        revokeScrobblePermit(permit);
    }
}

void AppCore::invalidateAllScrobbleUploadPermits()
{
    for (const auto &permit : std::as_const(m_scrobbleUploadPermits)) {
        revokeScrobblePermit(permit);
    }
    m_scrobbleUploadPermits.clear();
}

void AppCore::invalidateScrobbleDestination(const QString &id)
{
    invalidateScrobbleUploadPermit(id);
    m_scrobbleSessions->invalidate(id);
    if (id == ScrobbleDestinationConfig::listenBrainzId()
        && m_backfillStatus.service == ListenHistoryStore::ListenBrainz && m_backfillRunning) {
        QMetaObject::invokeMethod(m_scrobbleBackfill, "abort", Qt::QueuedConnection);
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
        if (applicationChanged && m_lastFmAuthPermit) cancelLastFmAuthentication();
        if (addressChanged || applicationChanged) invalidateScrobbleDestination(destination.id);
        else if (paused) invalidateScrobbleUploadPermit(destination.id);
        if (!old || offlineChanged || applicationChanged || *old != destination) {
            configureScrobbleDestination(destination, /*preserveSameRouteInFlight=*/!addressChanged && !applicationChanged);
        }
    }
}

void AppCore::configureScrobbleDestination(const ScrobbleDestination &destination, bool preserveSameRouteInFlight)
{
    if (m_shutdownStarted) return;
    if (!preserveSameRouteInFlight) {
        retireScrobbleInFlight(destination.id);
    }
    if (m_removingScrobblers.contains(destination.id)) return;
    const auto sessionPermit = m_scrobbleSessions->epoch(destination.id);
    const auto uploadPermit = scrobbleUploadPermit(destination.id);
    const auto configured = [this, destination, sessionPermit, uploadPermit, preserveSameRouteInFlight](ScrobbleSessions::Result result, QByteArrayView value) {
        const auto *active = m_configuredScrobblers.find(destination.id);
        if (!scrobbleCurrent(sessionPermit) || !scrobbleCurrent(uploadPermit)
            || m_shutdownStarted || !active || *active != destination) return;
        // Any inconclusive credential read pauses uploads while retaining an
        // in-flight submission or receipt until the route resolves or is
        // confirmed missing or disconnected.
        const bool credentialPending = result != ScrobbleSessions::Result::Ok
            && result != ScrobbleSessions::Result::Missing
            && !m_scrobbleSessions->hasConfirmedPendingDisconnect(destination.id);
        const auto token = result == ScrobbleSessions::Result::Ok ? QString::fromUtf8(value) : QString();
        const auto current = m_player->currentTrack();
        const bool playing = m_playback->state() == PlaybackBackend::State::Playing;
        const auto history = legacyHistoryFile();
        const auto delivery = m_deliveryPath;
        if (destination.type == ScrobbleDestination::Type::LastFm) {
            auto *worker = m_lastFmScrobbler;
            QMetaObject::invokeMethod(worker,
                [worker, permit = uploadPermit, enabled = destination.enabled, online = m_scrobbleUploadsAllowed,
                 credentials = m_lastFmAppCredentials, token, history, delivery, current, playing,
                 preserveSameRouteInFlight, credentialPending] {
                if (!scrobbleCurrent(permit)) {
                    if (!preserveSameRouteInFlight) worker->retireInFlight();
                    return;
                }
                worker->configureWithPermit(permit, enabled, online, credentials.first, credentials.second, token,
                                            history, delivery, preserveSameRouteInFlight, credentialPending);
                if (!current.path.isEmpty()) worker->adoptCurrentTrack(current, playing);
            }, Qt::QueuedConnection);
        } else {
            m_listenBrainzHub->configureDestination(destination, m_scrobbleUploadsAllowed, token, history, uploadPermit,
                                                    delivery, preserveSameRouteInFlight, credentialPending);
            if (!current.path.isEmpty()) m_listenBrainzHub->adoptCurrentTrack(current, playing);
        }
    };
    if (destination.enabled && m_scrobbleUploadsAllowed) m_scrobbleSessions->read(destination.id, configured, true);
    else configured(ScrobbleSessions::Result::Missing, {});
}

void AppCore::scrobbleCredentialStatus(const QString &id, ScrobbleCredentialReply reply)
{
    if (!scrobbleDestinations().find(id)) { reply({}); return; }
    const bool hadBackend = m_scrobbleSessions->status(id).backend.has_value();
    m_scrobbleSessions->read(id, [this, id, hadBackend, reply = std::move(reply)](auto result, QByteArrayView) mutable {
        using Result = ScrobbleSessions::Result;
        auto status = m_scrobbleSessions->status(id);
        if ((hadBackend || status.backend) && result != Result::Ok && result != Result::Busy && result != Result::Cancelled)
            invalidateScrobbleDestination(id);
        if (hadBackend && !status.backend && result == Result::Missing)
            retireScrobbleInFlight(id);
        status.result = result;
        reply(status);
    });
}

void AppCore::adoptScrobbleCredential(const QString &id, ExtensionSecretBackend backend, ScrobbleSessions::Done done)
{
    using Result = ScrobbleSessions::Result;
    if (!scrobbleDestinations().find(id)) { done(Result::Cancelled); return; }
    if (m_removingScrobblers.contains(id)) { done(Result::Busy); return; }
    m_scrobbleSessions->adopt(id, backend, [this, id, done = std::move(done)](Result result) {
        if (result == Result::Ok) retryScrobbleCredential(id);
        done(result);
    });
}

void AppCore::storeScrobbleCredential(const QString &id, ExtensionSecretBackend backend, ScrobbleSessions::Value value,
                                     ScrobbleSessions::Done done)
{
    using Result = ScrobbleSessions::Result;
    if (id == ScrobbleDestinationConfig::lastFmId() || !scrobbleDestinations().find(id)) {
        done(Result::Cancelled);
        return;
    }
    if (m_removingScrobblers.contains(id)) { done(Result::Busy); return; }
    m_scrobbleSessions->store(id, backend, std::move(value), [this, id, done = std::move(done)](Result result) {
        if (result == Result::Ok) retryScrobbleCredential(id);
        done(result);
    });
}

void AppCore::disconnectScrobbleCredential(const QString &id, ScrobbleSessions::Done done)
{
    using Result = ScrobbleSessions::Result;
    if (!scrobbleDestinations().find(id)) { done(Result::Cancelled); return; }
    if (m_scrobbleSessions->busy(id)) { done(Result::Busy); return; }
    if (id == ScrobbleDestinationConfig::lastFmId()) cancelLastFmAuthentication();
    if (id == ScrobbleDestinationConfig::listenBrainzId()) m_backfillResumePending = false;
    invalidateScrobbleDestination(id);
    m_scrobbleSessions->disconnect(id, [this, id, done = std::move(done)](Result result) {
        if (result == Result::Ok) {
            // Retire any in-flight submission as soon as credential deletion is
            // confirmed, independently of History cleanup or destination removal.
            retireScrobbleInFlight(id);
            if (id == ScrobbleDestinationConfig::lastFmId()) {
                scrobbleSettings().removeSetting(QStringLiteral("lastfm.username"));
                auto destinations = scrobbleDestinations();
                destinations.setEnabled(id, false);
                setScrobbleDestinations(destinations);
                emit scrobbleDestinationDisabled(id, {});
            }
            finishScrobbleCredentialChange(id, /*preserveSameRouteInFlight=*/false);
        } else {
            if (m_scrobbleSessions->hasConfirmedPendingDisconnect(id)) {
                retireScrobbleInFlight(id);
            }
            restoreScrobblePermit(id);
        }
        done(result);
    });
}

void AppCore::restoreScrobblePermit(const QString &id)
{
    if (m_shutdownStarted || m_removingScrobblers.contains(id) || m_scrobbleSessions->busy(id)) return;
    invalidateScrobbleDestination(id);
    if (const auto *destination = m_configuredScrobblers.find(id))
        configureScrobbleDestination(*destination, /*preserveSameRouteInFlight=*/true);
    if (id == ScrobbleDestinationConfig::listenBrainzId()) {
        if (m_backfillRunning || m_backfillCredentialPending) m_backfillResumePending = true;
        else maybeAutoResumeListenBrainzBackfill();
    }
}

void AppCore::finishScrobbleCredentialChange(const QString &id, bool preserveSameRouteInFlight)
{
    if (m_shutdownStarted) return;
    if (!m_scrobbleSessions->busy(id)) {
        invalidateScrobbleDestination(id);
    }
    if (const auto *destination = m_configuredScrobblers.find(id)) {
        configureScrobbleDestination(*destination, preserveSameRouteInFlight);
    }
    emit scrobbleCredentialsChanged(id);
    if (id == ScrobbleDestinationConfig::listenBrainzId()) {
        if (m_backfillRunning || m_backfillCredentialPending) m_backfillResumePending = true;
        else maybeAutoResumeListenBrainzBackfill();
    }
}

void AppCore::retryScrobbleCredential(const QString &id)
{
    finishScrobbleCredentialChange(id, /*preserveSameRouteInFlight=*/true);
}

void AppCore::testScrobbleCredential(const QString &id, quint64 requestId, const QString &apiRoot)
{
    if (m_stores.legacyBridge() && !m_deliveryPath.legacyBridge) return;
    const auto destinations = scrobbleDestinations();
    const auto *destination = destinations.find(id);
    if (!destination || destination->type != ScrobbleDestination::Type::ListenBrainzCompatible
        || destination->apiRoot != apiRoot) return;
    const auto permit = m_scrobbleSessions->epoch(id);
    m_scrobbleSessions->read(id, [this, id, requestId, apiRoot, permit](auto result, QByteArrayView value) {
        if (!scrobbleCurrent(permit)) return;
        if (result == ScrobbleSessions::Result::Ok) {
            m_listenBrainzHub->validateToken(id, requestId, apiRoot, QString::fromUtf8(value), permit);
        } else {
            ScrobbleTestResult report;
            report.outcome = ScrobbleTestResult::Outcome::StorageUnavailable;
            report.error = QStringLiteral("Check this destination’s credential storage.");
            emit m_listenBrainzHub->tokenValidated(id, requestId, report);
        }
    });
}

void AppCore::startLastFmAuthentication(ExtensionSecretBackend backend)
{
    const auto [key, secret] = resolvedLastFmCredentials();
    startLastFmAuthentication(key, secret, backend);
}

void AppCore::startLastFmAuthentication(const QString &key, const QString &secret, ExtensionSecretBackend backend)
{
    if (m_stores.legacyBridge() && !m_deliveryPath.legacyBridge) {
        emit lastFmAuthenticationFailed(QStringLiteral("Scrobbling is dormant for this legacy adoption."));
        return;
    }
    const QString id = ScrobbleDestinationConfig::lastFmId();
    const auto status = m_scrobbleSessions->status(id);
    if (status.legacyActive) {
        emit lastFmAuthenticationFailed(QStringLiteral("Move the existing Last.fm session into private storage first."));
        return;
    }
    if (m_scrobbleSessions->busy(id)) {
        emit lastFmAuthenticationFailed(QStringLiteral("Last.fm credential storage is busy."));
        return;
    }
    cancelLastFmAuthentication();
    m_lastFmAuthBackend = status.backend.value_or(backend);
    m_lastFmAuthPermit = makeScrobblePermit();
    const auto attempt = m_lastFmAuthAttempt;
    m_scrobbleSessions->probe(id, m_lastFmAuthBackend, [this, attempt, key, secret](auto result) {
        if (attempt != m_lastFmAuthAttempt || !m_lastFmAuthPermit || !scrobbleCurrent(m_lastFmAuthPermit)) return;
        if (result != ScrobbleSessions::Result::Ok && result != ScrobbleSessions::Result::Missing) {
            m_lastFmAuthPermit.reset();
            emit lastFmAuthenticationFailed(QStringLiteral("Last.fm credential storage is unavailable. Check Credentials."));
            return;
        }
        QMetaObject::invokeMethod(m_lastFmScrobbler, "startAuthentication", Qt::QueuedConnection,
                                  Q_ARG(QString, key), Q_ARG(QString, secret), Q_ARG(quint64, attempt));
    });
}

void AppCore::cancelLastFmAuthentication()
{
    ++m_lastFmAuthAttempt;
    revokeScrobblePermit(m_lastFmAuthPermit);
    m_lastFmAuthPermit.reset();
    QMetaObject::invokeMethod(m_lastFmScrobbler, "cancelAuthentication", Qt::QueuedConnection);
}

ListenBrainzHub *AppCore::listenBrainzHub() const { return m_listenBrainzHub; }
LastFmScrobbler *AppCore::lastFmScrobbler() const { return m_lastFmScrobbler; }
QThread *AppCore::lastFmThread() const { return m_lastFmThread; }

QString AppCore::databasePath() const
{
    return m_stores.library(false).path();
}

QString AppCore::playlistDatabasePath() const
{
    return m_stores.playlists(false).path();
}

QString AppCore::featuresPath() const
{
    return m_stores.features(false);
}

QString AppCore::featuresBinary()
{
    const QFileInfo sibling(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("muzaiten")));
    if (sibling.exists() && sibling.isExecutable()) {
        return sibling.absoluteFilePath();
    }
    return QStandardPaths::findExecutable(QStringLiteral("muzaiten"));
}

bool AppCore::featureIndexMaintenanceRunning() const
{
    return m_featureIndexProcess != nullptr;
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
    const QString binary = featuresBinary();
    if (binary.isEmpty()) {
        QTextStream(stderr) << "feature index maintenance skipped: muzaiten was not found next to the app or on PATH\n";
        return;
    }
    auto *process = new QProcess(this);
    m_featureIndexProcess = process;
    process->setProgram(binary);
    process->setArguments({QStringLiteral("features"), QStringLiteral("indexes"), QStringLiteral("--features"), featuresPath()});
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
            detail = exitStatus == QProcess::CrashExit ? QStringLiteral("muzaiten features crashed")
                                                       : QStringLiteral("exit code %1").arg(exitCode);
        }
        finishFeatureIndexMaintenance(detail);
    });
    connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
        if (process == m_featureIndexProcess && error == QProcess::FailedToStart) {
            finishFeatureIndexMaintenance(process->errorString());
        }
    });
    m_analysisService->setIndexMaintenanceRunning(true);
    process->start();
    emit featureIndexMaintenanceStarted();
}

void AppCore::finishFeatureIndexMaintenance(const QString &failure)
{
    if (!failure.isEmpty()) {
        QTextStream(stderr) << "feature index maintenance failed: " << failure << '\n';
    }
    m_featureIndexProcess->deleteLater();
    m_featureIndexProcess = nullptr;
    m_analysisService->setIndexMaintenanceRunning(false);
    emit featureIndexMaintenanceFinished();
}

QString AppCore::listenHistoryPath() const
{
    return legacyHistoryFile().path();
}

bool AppCore::scrobbleOffline() const
{
    if (m_stores.legacyBridge() && !m_deliveryPath.legacyBridge) return true;
    if (m_demo) return true;
    return scrobbleSettings().setting(QStringLiteral("scrobble.offline"), QStringLiteral("false")) == QStringLiteral("true");
}

ListenTracker::Policy AppCore::scrobbleThreshold() const
{
    return m_scrobbleThreshold;
}

void AppCore::persistScrobbleThreshold(ListenTracker::Policy policy, QObject *context,
                                       std::function<void(bool, QString)> done)
{
    const bool hasContext = context != nullptr;
    const QPointer<QObject> target(context);
    auto finish = [hasContext, target, done = std::move(done)](bool ok, QString error) mutable {
        if (!done) return;
        if (hasContext && !target) return;
        done(ok, std::move(error));
    };
    if (!policy.isValid()) {
        finish(false, QStringLiteral("Invalid scrobble threshold."));
        return;
    }
    if (m_shutdownStarted) {
        finish(false, QStringLiteral("Runtime is shutting down."));
        return;
    }
    scrobbleSettings().persistSetting(
        ListenTracker::thresholdSettingKey(),
        ListenTracker::policyToJson(policy),
        this,
        [this, policy, finish = std::move(finish)](bool ok, QString error) mutable {
            if (ok) {
                m_scrobbleThreshold = policy;
                if (m_listenTracker) {
                    m_listenTracker->setPolicy(policy);
                }
            }
            finish(ok, std::move(error));
        });
}

bool AppCore::isQuitting() const
{
    return m_quitting;
}

void AppCore::showWindow()
{
    restoreInteractiveMemory();
    emit showWindowRequested();
}

void AppCore::releaseWindow()
{
    saveWindowState();
    emit releaseWindowRequested(m_frontendShowGeneration);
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
    QTimer::singleShot(3000, this, &AppCore::pumpFileSummaryBackfill);
}

void AppCore::pumpFileSummaryBackfill()
{
    if (m_shutdownStarted || !m_catalogueOwner) return;
    m_catalogueOwner->backfillFileSummaries(this, 500, [this](muzaiten::domain::CoreResult<std::size_t> filled) {
        if (m_shutdownStarted || !m_catalogueOwner) return;
        if (!filled) {
            if (filled.error().code == muzaiten::domain::CoreErrorCode::Busy) {
                QTimer::singleShot(250, this, &AppCore::pumpFileSummaryBackfill);
            }
            return;
        }
        if (*filled > 0) {
            QTimer::singleShot(50, this, &AppCore::pumpFileSummaryBackfill);
        }
    });
}

void AppCore::scheduleFeaturesProjectionMaintenance()
{
    if (m_shutdownStarted || m_featuresMaintenanceWorker != nullptr || !m_selectedHistory) return;
    const QString featuresPath = m_stores.features(false);
    if (featuresPath.isEmpty() || !QFileInfo::exists(featuresPath)) return;
    const QString cacheDir = m_stores.profile().cache;
    const QString idxPath = muzaiten::projections::FeaturesProjection::defaultIndexPath(featuresPath, cacheDir);
    const auto corePath = m_selectedHistory->corePath();

    auto cancel = std::make_shared<std::atomic_bool>(false);
    m_featuresMaintenanceCancel = cancel;
    auto *worker = QThread::create([featuresPath, idxPath, corePath, cancel] {
        if (cancel->load(std::memory_order_acquire)) return;
        if (FeatureStoreProvenance::needsBackfill(featuresPath)) {
            if (auto core = muzaiten::domain::CoreStore::open(corePath)) {
                QList<FeatureStoreProvenance::WitnessEntry> witnesses;
                const auto isCancelled = [&cancel] { return cancel->load(std::memory_order_acquire); };
                const auto visited = core->visitLocalFileSummaries(
                    std::nullopt,
                    [&](const muzaiten::domain::CoreStore::LocalFileSummaryRow &row) {
                        const QString path = LocalCatalogue::representablePath(row.path);
                        if (!path.isEmpty() && row.observed.signature.size >= 0) {
                            witnesses.push_back({path, row.observed});
                        }
                    },
                    isCancelled);
                if (visited && !isCancelled() && !witnesses.isEmpty()) {
                    (void)FeatureStoreProvenance::backfill(featuresPath, witnesses);
                }
            }
        }
        if (cancel->load(std::memory_order_acquire)) return;
        if (!idxPath.isEmpty() && muzaiten::projections::isPathMmapSafe(idxPath)) {
            if (!muzaiten::projections::FeaturesProjection::open(featuresPath, idxPath, /*qualifiedMode=*/true)) {
                (void)muzaiten::projections::FeaturesProjection::build(featuresPath, idxPath, /*qualifiedMode=*/true);
            }
        }
    });
    worker->setObjectName(QStringLiteral("muzaiten-feature-proj"));
    m_featuresMaintenanceWorker = worker;
    connect(worker, &QThread::finished, this, [this, worker] {
        worker->wait();
        if (m_featuresMaintenanceWorker == worker) m_featuresMaintenanceWorker = nullptr;
        worker->deleteLater();
        if (m_featuresMaintenanceDrained) {
            auto drained = std::exchange(m_featuresMaintenanceDrained, {});
            drained();
        }
    });
    worker->start(QThread::LowPriority);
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
    emit quitRequested();
}

void AppCore::setupMprisWiring()
{
    const auto externalTransport = [this] {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
    };
    connect(m_mpris, &MprisService::raiseRequested, this, &AppCore::showWindow);
    connect(m_player, &PlayerCore::queueChanged, this, &AppCore::updateMprisCapabilities);
    connect(m_player, &PlayerCore::queueReset, this, &AppCore::updateMprisCapabilities);
    connect(m_mpris, &MprisService::previousRequested, this, [this, externalTransport] {
        externalTransport(); m_player->previous();
    });
    connect(m_mpris, &MprisService::nextRequested, this, [this, externalTransport] {
        externalTransport(); m_player->next();
    });
    connect(m_mpris, &MprisService::repeatModeRequested, m_player, &PlayerCore::setRepeatMode);
    connect(m_mpris, &MprisService::shuffleModeRequested, m_player, &PlayerCore::setShuffleMode);
    connect(m_mpris, &MprisService::pauseRequested, m_player, &PlayerCore::pause);
    connect(m_mpris, &MprisService::playPauseRequested, m_player, &PlayerCore::togglePlayPause);
    connect(m_mpris, &MprisService::stopRequested, this, [this, externalTransport] {
        externalTransport(); m_player->stop();
    });
    connect(m_mpris, &MprisService::playRequested, m_player, &PlayerCore::play);
    connect(m_mpris, &MprisService::seekRequested, this, [this, externalTransport](qint64 position) {
        externalTransport(); m_player->seekTo(position);
    });
    connect(m_mpris, &MprisService::relativeSeekRequested, this, [this, externalTransport](qint64 offset) {
        externalTransport(); m_player->seekRelative(offset);
    });
    connect(m_mpris, &MprisService::volumeRequested, m_player, &PlayerCore::setVolume);

    connect(m_player, &PlayerCore::repeatModeChanged, this, [this](RepeatMode mode) {
        m_mpris->setRepeatMode(mode);
        m_state->setSetting(QStringLiteral("playback.repeatMode"), repeatModeToString(mode));
        if (!m_inIpcCommand && m_ipc) {
            ++m_ipcEffectWatermark;
            publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("repeat")});
        }
    });
    connect(m_player, &PlayerCore::shuffleModeChanged, this, [this](ShuffleMode mode) {
        m_mpris->setShuffleMode(mode);
        m_state->setSetting(QStringLiteral("playback.shuffleMode"), shuffleModeToString(mode));
        if (!m_inIpcCommand && m_ipc) {
            ++m_ipcEffectWatermark;
            publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("shuffle")});
        }
    });
    connect(m_player, &PlayerCore::libraryShufflePercentChanged, this, [this](int percent) {
        m_state->setSetting(QStringLiteral("playback.libraryShufflePercent"), QString::number(percent));
    });
    connect(m_player, &PlayerCore::radioShufflePercentChanged, this, [this](int percent) {
        m_state->setSetting(QStringLiteral("playback.radioShufflePercent"), QString::number(percent));
    });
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
            const auto capture = core->currentFileCapture(track.localFile->id.toStdString());
            if (capture && *capture && (*capture)->version == track.localFile->placementVersion) {
                const auto &archive = (*capture)->archive;
                const auto bytes = QByteArray::fromRawData(reinterpret_cast<const char *>(archive.data()), archive.size());
                auto tags = MetadataBlob::decodeChecked(bytes, (*capture)->archiveSize, 256 * 1024);
                if (tags) metadata = std::move(*tags);
            }
        }
        m_mpris->setTrack(track, std::move(metadata));
    };
    connect(m_player, &PlayerCore::currentTrackChanged, this,
            [this, publishMprisTrack, lastObservedAttempt = quint64{0}](const Track &track, bool) mutable {
        Track effectiveTrack = track;
        std::optional<muzaiten::domain::CoreStore> core;
        ExtensionObservationMatch extMatch;
        const bool prevInTrackChange = std::exchange(m_inCurrentTrackChanged, true);
        const auto restoreInTrackChange = qScopeGuard([this, prevInTrackChange] {
            m_inCurrentTrackChanged = prevInTrackChange;
        });

        if (m_selectedHistory && !m_shutdownStarted && !track.path.isEmpty()) {
            if (auto opened = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath())) {
                core.emplace(std::move(*opened));
            }
            if (core) {
                const auto routing = serviceRouting();
                std::string subject;
                if (track.hasServiceSource()) {
                    extMatch = resolveExtensionObservation(*core, *routing, track);
                }
                if (track.localCatalogue && !track.localCatalogue->canonicalRecording.isEmpty()) {
                    subject = track.localCatalogue->canonicalRecording.toStdString();
                } else if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
                    const std::string raw = track.localCatalogue->recording.toStdString();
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
                    const auto native = QFile::encodeName(track.path).toStdString();
                    if (const auto sel = core->ratingSelection(native); sel && *sel && !(*sel)->recording.empty()) {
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
                                    QString::fromStdString(subject),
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
    });
    connect(m_player, &PlayerCore::currentTrackUpdated, this, [this, publishMprisTrack](const Track &track) {
        if (m_inCurrentTrackChanged) return;
        publishMprisTrack(track);
        if (m_runtimeIpcV2 != nullptr) {
            m_runtimeIpcV2->notifyCurrentTrackUpdated(track);
        }
    });
    connect(m_player, &PlayerCore::extensionTrackMetadataBackfilled, this, &AppCore::enrichExtensionTrackObservation);
    connect(m_player, &PlayerCore::playbackCleared, this, [this]() {
        m_mpris->setTrack({});
        if (m_runtimeIpcV2 != nullptr) {
            m_runtimeIpcV2->notifyCurrentTrackChanged(Track{});
        }
        m_armedFingerprintUri.clear();
        m_armedFingerprintTrack.reset();
        if (m_playback) m_playback->setPlaybackFingerprintTarget({});
        clearDynamicQueueContinuation();
    });
    connect(m_player, &PlayerCore::queueReset, this, [this]() {
        ++m_playbackIntent;
        ++m_transportIntent;
        if (!m_player->radioActive()) endRadioAutoplay();
        if (!m_settingDynamicQueue) clearDynamicQueueContinuation();
    });
    connect(m_player, &PlayerCore::radioActiveChanged, this, [this](bool active) {
        if (active) {
            clearDynamicQueueContinuation();
            startRadioAutoplay();
        } else endRadioAutoplay();
    });
    const auto playbackIntentChanged = [this] {
        ++m_playbackIntent;
        QTimer::singleShot(0, this, [this] {
            if (!m_shutdownStarted && m_player) maybeTopUpDynamicQueue(m_player->queueIndex());
        });
    };
    const auto transportIntentChanged = [this, playbackIntentChanged] {
        ++m_transportIntent;
        playbackIntentChanged();
    };
    connect(m_player, &PlayerCore::repeatModeChanged, this, transportIntentChanged);
    connect(m_player, &PlayerCore::stopAfterChanged, this, transportIntentChanged);
    connect(m_player, &PlayerCore::shuffleModeChanged, this, transportIntentChanged);
    connect(m_player, &PlayerCore::queueChanged, this, [this, playbackIntentChanged] {
        if (m_appendingContinuation || m_settingDynamicQueue) return;
        const auto &queue = m_player->queue();
        const QString tail = queue.isEmpty() ? QString{} : queue.last().queueOccurrenceId;
        bool dropContinuation = queue.isEmpty() || (m_serviceRadio && m_serviceRadio->tail != tail);
        if (m_dynamicQueueContinuation) {
            if (m_dynamicQueueContinuation->kind == QLatin1String("finite")) {
                const int lastFinite = lastFiniteOccurrenceIndex(*m_dynamicQueueContinuation);
                if (lastFinite < 0) {
                    dropContinuation = true;
                } else {
                    m_dynamicQueueContinuation->tail = queue.at(lastFinite).queueOccurrenceId;
                }
            } else if (m_dynamicQueueContinuation->tail != tail) {
                dropContinuation = true;
            }
        }
        if (dropContinuation) {
            clearDynamicQueueContinuation();
            if (!m_player->radioActive()) endRadioAutoplay();
        }
        if (!m_exhaustedTail.isEmpty() && m_exhaustedTail != tail) {
            m_exhaustedTail.clear();
            m_exhaustedSeed.clear();
            m_exhaustedOrigin.clear();
            emit dynamicQueueStateChanged();
        }
        if (!m_player->radioActive()) playbackIntentChanged();
    });
    connect(m_player, &PlayerCore::currentIndexChanged, this, [this, transportIntentChanged](int, bool user) {
        if (user) transportIntentChanged();
        else QTimer::singleShot(0, this, [this] { maybeTopUpDynamicQueue(m_player->queueIndex()); });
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
        if (playing && m_player) {
            maybeTopUpDynamicQueue(m_player->queueIndex());
        } else {
            ++m_playbackIntent;
            ++m_transportIntent;
        }
    });
    connect(m_playback, &PlaybackBackend::positionChanged, this, [this]() {
        m_mpris->setPositionMs(std::max<qint64>(0, m_playback->position()));
    });
    connect(m_playback, &PlaybackBackend::durationChanged, this, [this]() {
        const qint64 dur = m_playback->duration();
        m_mpris->setDurationMs(dur);
        if (dur > 0) {
            if (m_player) m_player->backfillCurrentTrackDuration(dur);
            if (m_listenTracker) {
                const bool accountDuration = m_player
                    && (m_player->currentTrack().extensionAccountDisplayMask & Track::AccountDisplayDuration) != 0;
                const QString supplierExt = m_player ? m_player->currentTrack().extensionAccountDisplayExtension : QString{};
                const QString supplierAcct = m_player ? m_player->currentTrack().extensionAccountDisplayAccount : QString{};
                m_listenTracker->updateDuration(dur, accountDuration, supplierExt, supplierAcct);
            }
            if (m_runtimeIpcV2 != nullptr) {
                m_runtimeIpcV2->notifyDurationChanged(dur);
            }
        }
    });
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
    if (m_player && !m_player->activeSource().mediaPath.isEmpty()) {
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
    const QString targetUri = ref->toUri();
    m_armedFingerprintUri = targetUri;
    m_armedFingerprintTrack = track;
    m_playback->setPlaybackFingerprintTarget(targetUri);
}

void AppCore::admitPlaybackFingerprintEvidence(const QString &mediaUri, quint32 algorithm,
                                               quint64 durationMs, const QByteArray &rawFingerprint)
{
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner || !m_player) return;
    if (!isExtensionMedia(mediaUri) || algorithm != muzaiten::features::kChromaprintAlgorithm
        || durationMs == 0 || rawFingerprint.size() < 4 || rawFingerprint.size() % 4 != 0) {
        return;
    }
    const Track current = m_player->currentTrack();
    Track track;
    if (m_armedFingerprintTrack && m_armedFingerprintUri == mediaUri) {
        if (!m_armedFingerprintTrack->queueOccurrenceId.isEmpty()
            && current.queueOccurrenceId == m_armedFingerprintTrack->queueOccurrenceId) {
            track = current;
        } else {
            track = *m_armedFingerprintTrack;
        }
    } else if (current.hasServiceSource()
               && (m_player->activeSource().mediaPath == mediaUri || current.path == mediaUri)) {
        track = current;
    } else {
        return;
    }
    if (track.durationMs <= 0) {
        track.durationMs = static_cast<qint64>(durationMs);
        if (track.isPublicExtensionListing() && !m_player->activeSource().connectionId.isEmpty()) {
            const auto &active = m_player->activeSource();
            const auto ref = MediaRef::fromUri(track.path);
            const QString supplierExt = !active.extensionId.isEmpty()
                ? active.extensionId
                : (ref ? ref->extensionId : QString{});
            track.markAccountDisplayField(Track::AccountDisplayDuration, supplierExt, active.connectionId);
        }
    }

    const QPointer<AppCore> guard(this);
    admitExtensionTracks(this, {track},
        [guard, algorithm, durationMs, rawFingerprint](LocalFileAdmissionResult admitted) {
            if (!guard || guard->m_shutdownStarted || !guard->m_catalogueOwner || !guard->m_selectedHistory) return;
            if (!admitted.error.isEmpty() || admitted.items.isEmpty()) return;
            const auto &item = admitted.items.first();
            if (!item.track || !item.track->localCatalogue || item.track->extensionListingId.isEmpty()) return;

            const std::string listingId = item.track->extensionListingId.toStdString();
            const std::string recordingId = item.track->localCatalogue->recording.toStdString();
            muzaiten::musicdata::Bytes fpBytes(
                reinterpret_cast<const std::uint8_t *>(rawFingerprint.constData()),
                reinterpret_cast<const std::uint8_t *>(rawFingerprint.constData()) + rawFingerprint.size());

            muzaiten::domain::AdmitListingChromaprint cmd;
            cmd.listing = listingId;
            cmd.recording = recordingId;
            cmd.algorithm = algorithm;
            cmd.durationMs = durationMs;
            cmd.fingerprint = fpBytes;
            cmd.at = QDateTime::currentMSecsSinceEpoch();

            (void)guard->m_catalogueOwner->submit(guard, muzaiten::domain::CoreCommand{
                QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                std::move(cmd), {}},
                [guard, listingId, fpBytes](muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> res) {
                    if (!guard || guard->m_shutdownStarted || !guard->m_catalogueOwner || !guard->m_selectedHistory) return;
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
                        matchCmd.at = QDateTime::currentMSecsSinceEpoch();
                        (void)guard->m_catalogueOwner->submit(guard, muzaiten::domain::CoreCommand{
                            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                            std::move(matchCmd), {}}, {});
                    }
                });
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
        const bool injected = !m_injectedOccurrence.isEmpty() && m_injectedOccurrence == track.queueOccurrenceId;
        const bool navigation = m_nextTransitionIsNavigation;
        m_injectedOccurrence.clear();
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
        const QString source = (m_queueSession->generatedOccurrenceIds().contains(track.queueOccurrenceId)
                                || m_radioPickPaths.contains(track.path))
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

bool AppCore::publishExternalControls()
{
    m_mpris->registerService();
    const bool ipcReady = setupIpcHandler();
    // Restored playback and due outbox work may launch helpers as soon as grants appear.
    m_extensions->beginApprovalChecks();
    return ipcReady;
}

bool AppCore::setupIpcHandler()
{
    m_ipc->setHandler([this](const QString &command, const QJsonObject &args) {
        return handleIpcCommand(command, args);
    });
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->wireSignals();
    }
    if (!m_ipcWired && m_player != nullptr) {
        m_ipcWired = true;
        connect(m_player, &PlayerCore::playInstanceChanged, this,
            [this](const muzaiten::PlayInstanceId &playInstanceId, muzaiten::PlayInstanceState piState, const QString &) {
                if (m_inIpcCommand && !playInstanceId.isEmpty()
                    && (piState == muzaiten::PlayInstanceState::Pending
                        || piState == muzaiten::PlayInstanceState::Audible)
                    && m_ipcMintedPlayInstanceId.isEmpty()) {
                    m_ipcMintedPlayInstanceId = playInstanceId;
                    m_ipcTrackedPlayInstances.insert(playInstanceId, IpcTrackedPlayInstance{
                        m_ipcActiveCommandId,
                        m_ipcActiveActorId,
                        playInstanceId,
                        false,
                        false,
                    });
                    return;
                }
                if (!m_inIpcCommand) {
                    ++m_ipcEffectWatermark;
                    publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance")});
                }
            });
        connect(m_player, &PlayerCore::playInstanceDurable, this,
            [this](const muzaiten::PlayInstanceId &playInstanceId, const QString &sessionId) {
                auto it = m_ipcTrackedPlayInstances.find(playInstanceId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted || it->durableEmitted) return;
                it->durableEmitted = true;
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("durable"), it->commandId, it->actorId,
                                                       playInstanceId, {}, 0, sessionId, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("durable")},
                                        it->actorId, it->commandId);
                publishIpcMilestone(QStringLiteral("durable"), it->commandId, it->actorId, m_ipcEffectWatermark,
                                    playInstanceId, {}, 0, sessionId);
            });
        connect(m_player, &PlayerCore::playInstanceFirstAudible, this,
            [this](const muzaiten::PlayInstanceId &playInstanceId) {
                auto it = m_ipcTrackedPlayInstances.find(playInstanceId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("first-audible"), cmdId, actor,
                                                       playInstanceId, {}, 0, {}, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("first_audible")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("first-audible"), cmdId, actor, m_ipcEffectWatermark, playInstanceId);
            });
        connect(m_player, &PlayerCore::playInstanceSuperseded, this,
            [this](const muzaiten::PlayInstanceId &playInstanceId,
                   const muzaiten::PlayInstanceId &supersededByPlayInstanceId) {
                auto it = m_ipcTrackedPlayInstances.find(playInstanceId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                const quint64 byCmd = m_inIpcCommand ? m_ipcActiveCommandId : 0;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("superseded"), cmdId, actor,
                                                       playInstanceId, supersededByPlayInstanceId, byCmd, {}, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("superseded")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("superseded"), cmdId, actor, m_ipcEffectWatermark,
                                    playInstanceId, supersededByPlayInstanceId, byCmd);
            });
        connect(m_player, &PlayerCore::playInstanceFailed, this,
            [this](const muzaiten::PlayInstanceId &playInstanceId,
                   const QString &errorCode, const QString &errorMessage) {
                auto it = m_ipcTrackedPlayInstances.find(playInstanceId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("failed"), cmdId, actor,
                                                       playInstanceId, {}, 0, {}, errorCode, errorMessage});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("failed")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("failed"), cmdId, actor, m_ipcEffectWatermark,
                                    playInstanceId, {}, 0, {}, errorCode, errorMessage);
            });
        const auto notifyQueueDelta = [this](const QString &key) {
            if (m_inIpcCommand) return;
            ++m_ipcEffectWatermark;
            publishIpcCoveringDelta(QStringLiteral("queue"), {key});
        };
        connect(m_player, &PlayerCore::queueChanged, this, [notifyQueueDelta] { notifyQueueDelta(QStringLiteral("queue")); });
        connect(m_player, &PlayerCore::queueReset, this, [notifyQueueDelta] { notifyQueueDelta(QStringLiteral("queue_reset")); });
        connect(m_player, &PlayerCore::volumeChanged, this, [notifyQueueDelta](double) { notifyQueueDelta(QStringLiteral("volume")); });
        if (m_output != nullptr) {
            connect(m_output, &OutputController::runtimePromptOpened, this, [this](const muzaiten::RuntimePrompt &) {
                ++m_ipcEffectWatermark;
                if (m_ipc) {
                    m_ipc->publishEvent(QStringLiteral("prompts"), m_ipcEffectWatermark, {
                        {QStringLiteral("type"), QStringLiteral("prompt-opened")},
                        {QStringLiteral("prompt"), ipcPromptJson()},
                    });
                }
            });
            connect(m_output, &OutputController::takeoverPromptClosed, this, [this](quint64 requestId) {
                ++m_ipcEffectWatermark;
                if (m_ipc) {
                    m_ipc->publishEvent(QStringLiteral("prompts"), m_ipcEffectWatermark, {
                        {QStringLiteral("type"), QStringLiteral("prompt-closed")},
                        {QStringLiteral("request_id"), static_cast<qint64>(requestId)},
                    });
                }
            });
        }
    }
    m_ipcStateDir = AppPaths::stateDir(m_stores.profile(), true);
    if (!m_ipc->listenForRuntime(m_ipcStateDir)) {
        qWarning("muzaiten: IPC socket unavailable: %s", qPrintable(m_ipc->lastError()));
        return false;
    }
    return true;
}

bool AppCore::recordRatingEvent(const Track &track,
                                bool hadOldUserRating,
                                int oldUserRating0To100,
                                int oldEffectiveRating0To100,
                                int newRating0To100,
                                const QString &sourceSurface, const QString &annotation)
{
    if (!m_listenHistory && (!m_catalogueOwner || annotation.isEmpty())) {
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
    if (m_historyWriter) return m_historyWriter->recordRatingEvent(event) != 0;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    auto value = object();
    const auto score = [](int rating) {
        return rating < 0 ? Value{} : Value{static_cast<std::uint64_t>(rating)};
    };
    setMember(value, "old_explicit", score(event.hasOldUserRating ? event.oldUserRating0To100 : -1));
    setMember(value, "old_effective", score(event.oldEffectiveRating0To100));
    setMember(value, "surface", stringValue(event.sourceSurface.toStdString()));
    setMember(value, "radio", Value{event.radioActive});
    if (!event.playingSource.isEmpty()) setMember(value, "playing_source", stringValue(event.playingSource.toStdString()));
    if (!event.playingTrackPath.isEmpty() && !m_acceptedPlayingListenId.isEmpty())
        setMember(value, "listen", stringValue(m_acceptedPlayingListenId.toStdString()));
    const auto id = TypeId::mint("evidence").format();
    auto body = object();
    setMember(body, "id", stringValue(id));
    setMember(body, "subject", stringValue(annotation.toStdString()));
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
        historyFailed(QStringLiteral("Generation owner is unavailable"));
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
    *submitBatch = [this, batch, submitBatch]() {
        if (!m_catalogueOwner) {
            m_ratingContextInFlight = false;
            m_pendingRatingContextRecords.clear();
            historyFailed(QStringLiteral("Generation owner is unavailable"));
            pumpRatingContextRecords();
            return;
        }
        AdmitCatalogue commandBody;
        commandBody.records = batch->records;
        const auto id = TypeId::mint("evidence").format();
        auto sent = m_catalogueOwner->submit(this, CoreCommand{id, std::move(commandBody), {}},
            [this](CoreResult<CoreCommandOutcome> result) {
                m_ratingContextInFlight = false;
                if (!result) historyFailed(QString::fromStdString(result.error().detail));
                pumpRatingContextRecords();
            });
        if (!sent) {
            if (sent.error().code == CoreErrorCode::Busy && batch->busyRetries < 100) {
                ++batch->busyRetries;
                QTimer::singleShot(10, this, [submitBatch] { (*submitBatch)(); });
                return;
            }
            m_ratingContextInFlight = false;
            historyFailed(QString::fromStdString(sent.error().detail));
            pumpRatingContextRecords();
        }
    };
    (*submitBatch)();
}

void AppCore::recordUserQueueRemovals(const QVector<int> &rows)
{
    if (m_player == nullptr || (!m_listenHistory && !m_selectedHistory) || rows.isEmpty()) {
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
        if (m_selectedHistory) {
            recordSelectedHistoryEvent("org.muzaiten.queue-removal/1", {
                {QStringLiteral("occurred_at"), event.occurredAtSecs},
                {QStringLiteral("track"), ListenHistoryStore::trackSnapshot(track)},
                {QStringLiteral("recording"), track.localCatalogue ? track.localCatalogue->recording : QString()},
                {QStringLiteral("occurrence"), track.queueOccurrenceId},
                {QStringLiteral("was_radio_pick"), event.wasRadioPick},
                {QStringLiteral("was_unheard"), event.wasUnheard},
                {QStringLiteral("radio_active"), event.radioActive}
            });
        } else {
            m_historyWriter->recordQueueRemoval(event);
        }

        if (event.wasRadioPick) {
            m_radioPickPaths.remove(track.path);
        }
    }
}

void AppCore::restorePlaybackModes()
{
    const int volume = std::clamp(m_state->setting(QStringLiteral("volume"), QStringLiteral("100")).toInt(), 0, 100);
    m_player->setVolume(static_cast<double>(volume) / 100.0);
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
    m_playbackStateKeeper->restore();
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
    m_playingListenId.clear();
    m_acceptedPlayingListenId.clear();
    m_listenTracker->trackStarted(track);
    m_listenBrainzHub->trackStarted(track);
    QMetaObject::invokeMethod(m_lastFmScrobbler, "trackStarted", Qt::QueuedConnection, Q_ARG(Track, track));
}

void AppCore::resumeScrobblers(const Track &track, qint64 elapsedMs, bool playing)
{
    m_playingListenId.clear();
    m_acceptedPlayingListenId.clear();
    if (const auto restored = m_playbackStateKeeper
            ? m_playbackStateKeeper->takeRestoredListenState(track)
            : std::nullopt) {
        m_listenTracker->resumeTrack(track, elapsedMs, playing, *restored);
    } else {
        m_listenTracker->resumeTrack(track, elapsedMs, playing);
    }
    m_playEventRecorder->resumeTrack(track, elapsedMs, playing, QStringLiteral("resume"));
    m_listenBrainzHub->resumeTrack(track, elapsedMs, playing);
    QMetaObject::invokeMethod(m_lastFmScrobbler, "resumeTrack", Qt::QueuedConnection,
                              Q_ARG(Track, track), Q_ARG(qint64, elapsedMs), Q_ARG(bool, playing));
}

QJsonObject AppCore::ipcStatus() const
{
    QJsonObject status = QJsonDocument::fromJson(m_mpris->currentTrackJson(m_playback->state()).toUtf8()).object();
    status.insert(QStringLiteral("portable_annotations"), m_selectedHistory != nullptr);

    bool mprisTrackStale = false;
    qint64 authoritativeDurationMs = 0;
    if (m_player != nullptr) {
        const Track cur = m_player->currentTrack();
        const QString curPath = TrackJson::publicPath(cur.path);
        const bool isService = cur.hasServiceSource() || isExtensionMedia(curPath);
        QString curTitle = cur.title.trimmed();
        if (curTitle.isEmpty() && !curPath.isEmpty() && !isService) {
            curTitle = cur.filename.trimmed().isEmpty() ? QFileInfo(curPath).fileName() : cur.filename.trimmed();
        }
        const QString curArtist = cur.artistName.trimmed().isEmpty()
            ? cur.albumArtistName.trimmed()
            : cur.artistName.trimmed();
        const bool hasCurrentTrack = !curPath.isEmpty() || !curTitle.isEmpty() || !cur.queueOccurrenceId.isEmpty();

        if (hasCurrentTrack) {
            const QJsonObject mprisTrack = status.value(QStringLiteral("track")).toObject();
            const QString mprisPath = status.value(QStringLiteral("file")).toObject().value(QStringLiteral("path")).toString();
            const QString mprisTitle = mprisTrack.value(QStringLiteral("title")).toString();
            const QString mprisOcc = status.value(QStringLiteral("portable")).toObject().value(QStringLiteral("occurrence_id")).toString();
            mprisTrackStale = (!curPath.isEmpty() && curPath != mprisPath)
                || (!curTitle.isEmpty() && curTitle != mprisTitle)
                || (!cur.queueOccurrenceId.isEmpty() && cur.queueOccurrenceId != mprisOcc)
                || (!curArtist.isEmpty() && curArtist != mprisTrack.value(QStringLiteral("artist")).toString())
                || (!cur.albumTitle.trimmed().isEmpty()
                    && cur.albumTitle.trimmed() != mprisTrack.value(QStringLiteral("album")).toString());

            // During mid-transition signals and currentTrackChanged (before the
            // backend opens the new URI), m_playback->duration() can still belong
            // to the outgoing track; prefer the new track's known duration.
            if ((mprisTrackStale || m_inCurrentTrackChanged) && cur.durationMs > 0) {
                authoritativeDurationMs = cur.durationMs;
            } else {
                authoritativeDurationMs = (m_playback != nullptr && m_playback->duration() > 0)
                    ? m_playback->duration()
                    : cur.durationMs;
            }
            const double curDurationSec =
                std::round(static_cast<double>(std::max<qint64>(0, authoritativeDurationMs)) / 10.0) / 100.0;
            Track effectiveCur = cur;
            if (isService && effectiveCur.extensionArtworkRef.isEmpty()) {
                const auto hint = lookupCachedExtensionArtwork(
                    cur.path, cur.isPublicExtensionListing() ? QString{} : cur.extensionConnectionId);
                if (hint && (cur.extensionAlbumKey.isEmpty() || hint->albumKey.isEmpty()
                             || cur.extensionAlbumKey == hint->albumKey)) {
                    mergeExtensionArtwork(effectiveCur, hint->artworkRef, hint->artworkSha256,
                        hint->width, hint->height, hint->provisional, false,
                        hint->isPublic && !cur.isPublicExtensionListing(), false);
                    if (effectiveCur.extensionListingId.isEmpty() && !hint->listingId.isEmpty()) {
                        effectiveCur.extensionListingId = hint->listingId;
                    }
                }
            }
            const QString curArtworkKey = RuntimeIpcV2::artworkKeyForTrack(effectiveCur);
            const QString dateSource = !cur.date.trimmed().isEmpty() ? cur.date.trimmed() : cur.originalDate.trimmed();
            const QString curYear = dateSource.size() >= 4 ? dateSource.left(4) : QString{};

            QJsonObject trackObj = mprisTrackStale ? QJsonObject{} : mprisTrack;
            const auto setNonEmpty = [](QJsonObject &obj, const QString &k, const QString &v) {
                const QString trimmed = v.trimmed();
                if (!trimmed.isEmpty()) obj.insert(k, trimmed);
            };
            if (mprisTrackStale) {
                setNonEmpty(trackObj, QStringLiteral("title"), curTitle);
                setNonEmpty(trackObj, QStringLiteral("artist"), curArtist);
                setNonEmpty(trackObj, QStringLiteral("album_artist"), cur.albumArtistName);
                setNonEmpty(trackObj, QStringLiteral("album"), cur.albumTitle);
                setNonEmpty(trackObj, QStringLiteral("date"), cur.date);
                setNonEmpty(trackObj, QStringLiteral("original_date"), cur.originalDate);
                if (cur.trackNumber > 0) trackObj.insert(QStringLiteral("track_number"), cur.trackNumber);
                if (cur.trackTotal > 0) trackObj.insert(QStringLiteral("track_total"), cur.trackTotal);
                if (cur.discNumber > 0) trackObj.insert(QStringLiteral("disc_number"), cur.discNumber);
                if (cur.discTotal > 0) trackObj.insert(QStringLiteral("disc_total"), cur.discTotal);
            }
            setNonEmpty(trackObj, QStringLiteral("year"), curYear);
            setNonEmpty(trackObj, QStringLiteral("path"), curPath);
            if (authoritativeDurationMs > 0) {
                trackObj.insert(QStringLiteral("duration_ms"), authoritativeDurationMs);
                trackObj.insert(QStringLiteral("duration_sec"), curDurationSec);
            }
            setNonEmpty(trackObj, QStringLiteral("occurrence_id"), cur.queueOccurrenceId);
            setNonEmpty(trackObj, QStringLiteral("artwork_key"), curArtworkKey);
            trackObj.insert(QStringLiteral("effective_rating"),
                            cur.effectiveRating0To100 >= 0
                                ? QJsonValue(cur.effectiveRating0To100)
                                : QJsonValue(QJsonValue::Null));
            QString extId;
            if (const auto media = MediaRef::fromUri(cur.path)) {
                extId = media->extensionId;
            } else if (cur.extensionListing && !cur.extensionListing->ownerExtension.isEmpty()) {
                extId = cur.extensionListing->ownerExtension;
            }
            setNonEmpty(trackObj, QStringLiteral("extension_id"), extId);
            setNonEmpty(trackObj, QStringLiteral("extension_connection_id"), effectiveCur.extensionConnectionId);
            setNonEmpty(trackObj, QStringLiteral("extension_artwork_ref"), effectiveCur.extensionArtworkRef);
            setNonEmpty(trackObj, QStringLiteral("extension_artwork_sha256"), effectiveCur.extensionArtworkSha256);
            setNonEmpty(trackObj, QStringLiteral("extension_album_key"), effectiveCur.extensionAlbumKey);
            setNonEmpty(trackObj, QStringLiteral("listing_id"), effectiveCur.extensionListingId);
            if (cur.localCatalogue) {
                const QString recId = !cur.localCatalogue->canonicalRecording.isEmpty()
                    ? cur.localCatalogue->canonicalRecording
                    : cur.localCatalogue->recording;
                setNonEmpty(trackObj, QStringLiteral("recording_id"), recId);
                setNonEmpty(trackObj, QStringLiteral("release_id"), cur.localCatalogue->release);
            }
            if (cur.extensionLikeStatus == QLatin1String("like")
                || cur.extensionLikeStatus == QLatin1String("dislike")) {
                trackObj.insert(QStringLiteral("preference"), cur.extensionLikeStatus);
            }
            if (m_runtimeIpcV2) m_runtimeIpcV2->addTrackNavigation(trackObj, cur);
            status.insert(QStringLiteral("track"), trackObj);

            if (mprisTrackStale) {
                QJsonObject fileObj;
                if (!curPath.isEmpty()) {
                    fileObj.insert(QStringLiteral("path"), curPath);
                    fileObj.insert(QStringLiteral("url"), isService ? curPath : QUrl::fromLocalFile(curPath).toString());
                    if (!isService) {
                        const QString parentDir = !cur.parentDir.isEmpty()
                            ? cur.parentDir
                            : QFileInfo(curPath).absolutePath();
                        setNonEmpty(fileObj, QStringLiteral("parent_dir"), parentDir);
                        setNonEmpty(fileObj, QStringLiteral("name"),
                                    cur.filename.isEmpty() ? QFileInfo(curPath).fileName() : cur.filename);
                    }
                }
                if (cur.fileSize > 0) fileObj.insert(QStringLiteral("size"), cur.fileSize);
                if (cur.fileMtime > 0) fileObj.insert(QStringLiteral("mtime"), cur.fileMtime);
                status.insert(QStringLiteral("file"), fileObj);

                QJsonObject audioObj;
                setNonEmpty(audioObj, QStringLiteral("codec"), cur.codec);
                if (cur.sampleRateHz > 0) audioObj.insert(QStringLiteral("sample_rate_hz"), cur.sampleRateHz);
                if (cur.bitrateKbps > 0) audioObj.insert(QStringLiteral("bitrate_kbps"), cur.bitrateKbps);
                if (cur.channels > 0) audioObj.insert(QStringLiteral("channels"), cur.channels);
                if (cur.bitDepth > 0) audioObj.insert(QStringLiteral("bit_depth"), cur.bitDepth);
                status.insert(QStringLiteral("audio"), audioObj);

                QJsonObject libObj = status.value(QStringLiteral("library")).toObject();
                libObj.remove(QStringLiteral("rating"));
                libObj.remove(QStringLiteral("rating_stars"));
                libObj.remove(QStringLiteral("effective_rating"));
                libObj.remove(QStringLiteral("effective_rating_stars"));
                libObj.remove(QStringLiteral("play_count"));
                if (cur.rating0To100 >= 0) {
                    libObj.insert(QStringLiteral("rating"), cur.rating0To100);
                    libObj.insert(QStringLiteral("rating_stars"), std::round((cur.rating0To100 / 20.0) * 100.0) / 100.0);
                }
                if (cur.effectiveRating0To100 >= 0) {
                    libObj.insert(QStringLiteral("effective_rating"), cur.effectiveRating0To100);
                    libObj.insert(QStringLiteral("effective_rating_stars"),
                                  std::round((cur.effectiveRating0To100 / 20.0) * 100.0) / 100.0);
                }
                libObj.insert(QStringLiteral("has_user_rating"), cur.hasUserRating);
                if (cur.playCount > 0) libObj.insert(QStringLiteral("play_count"), cur.playCount);
                status.insert(QStringLiteral("library"), libObj);

                const QJsonObject portable = TrackJson::portable(cur);
                if (!portable.isEmpty()) {
                    status.insert(QStringLiteral("portable"), portable);
                } else {
                    status.remove(QStringLiteral("portable"));
                }

                QJsonObject playbackObj = status.value(QStringLiteral("playback")).toObject();
                playbackObj.insert(QStringLiteral("duration"), curDurationSec);
                playbackObj.insert(QStringLiteral("can_seek"), authoritativeDurationMs > 0);
                const qint64 elapsedMs = std::clamp<qint64>(
                    m_playback != nullptr ? m_playback->position() : 0, 0, std::max<qint64>(0, authoritativeDurationMs));
                const double elapsedSec = std::round(static_cast<double>(elapsedMs) / 10.0) / 100.0;
                const double elapsedPct = curDurationSec > 0.0
                    ? std::round((elapsedSec / curDurationSec) * 10000.0) / 100.0
                    : 0.0;
                playbackObj.insert(QStringLiteral("elapsed"), elapsedSec);
                playbackObj.insert(QStringLiteral("elapsed_percent"), elapsedPct);
                status.insert(QStringLiteral("playback"), playbackObj);
            } else if (authoritativeDurationMs > 0) {
                QJsonObject playbackObj = status.value(QStringLiteral("playback")).toObject();
                playbackObj.insert(QStringLiteral("duration"), curDurationSec);
                playbackObj.insert(QStringLiteral("can_seek"), true);
                status.insert(QStringLiteral("playback"), playbackObj);
            }
        }

        const QString errorCode = m_player->playbackErrorCode();
        const QString errorMessage = m_player->playbackErrorMessage();
        if (!errorCode.isEmpty() || !errorMessage.isEmpty()) {
            QJsonObject playback = status.value(QStringLiteral("playback")).toObject();
            if (!errorCode.isEmpty()) playback.insert(QStringLiteral("error_code"), errorCode);
            if (!errorMessage.isEmpty()) playback.insert(QStringLiteral("error"), errorMessage);
            status.insert(QStringLiteral("playback"), playback);
        }
    }
    if (const QString generation = ipcStoreGeneration(); !generation.isEmpty()) {
        status.insert(QStringLiteral("generation"), generation);
    }
    status.insert(QStringLiteral("queue_revision"), static_cast<qint64>(m_player->queueRevision()));
    status.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark));
    status.insert(QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation));
    if (m_player != nullptr) {
        const auto piId = m_player->playInstanceId();
        if (!piId.isEmpty()) {
            status.insert(QStringLiteral("play_instance_id"), piId);
        }
        QString piStateName = QStringLiteral("none");
        switch (m_player->playInstanceState()) {
        case muzaiten::PlayInstanceState::None: piStateName = QStringLiteral("none"); break;
        case muzaiten::PlayInstanceState::Pending: piStateName = QStringLiteral("pending"); break;
        case muzaiten::PlayInstanceState::Audible: piStateName = QStringLiteral("audible"); break;
        case muzaiten::PlayInstanceState::Paused: piStateName = QStringLiteral("paused"); break;
        case muzaiten::PlayInstanceState::Ended: piStateName = QStringLiteral("ended"); break;
        case muzaiten::PlayInstanceState::Refused: piStateName = QStringLiteral("refused"); break;
        }
        status.insert(QStringLiteral("play_instance_state"), piStateName);
    }
    status.insert(QStringLiteral("radio"),
                  (m_player != nullptr && m_player->radioActive()) ? QStringLiteral("active")
                                                                   : QStringLiteral("inactive"));
    if (m_playback != nullptr) {
        status.insert(QStringLiteral("opening_cache"), QJsonObject{
            {QStringLiteral("used_bytes"), m_playback->serviceOpeningCacheBytes()},
            {QStringLiteral("budget_bytes"), m_playback->serviceOpeningCacheBudgetBytes()}});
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
    if (m_player != nullptr) {
        const auto tb = m_player->timebaseSnapshot();
        const qint64 durationMs = ((mprisTrackStale || m_inCurrentTrackChanged) && authoritativeDurationMs > 0)
            ? authoritativeDurationMs
            : ((m_playback != nullptr && m_playback->duration() > 0)
                   ? m_playback->duration()
                   : m_player->currentTrack().durationMs);
        const qint64 positionMs = tb.monotonicAtMs > 0
            ? tb.positionMs
            : (m_playback != nullptr ? m_playback->position() : 0);
        const qint64 monotonicMs = tb.monotonicAtMs > 0
            ? tb.monotonicAtMs
            : std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now().time_since_epoch()).count();
        QString tbState = QStringLiteral("stopped");
        if (m_playback != nullptr) {
            switch (m_playback->state()) {
            case PlaybackBackend::State::Playing:
            case PlaybackBackend::State::Buffering:
                tbState = QStringLiteral("playing");
                break;
            case PlaybackBackend::State::Paused:
                tbState = QStringLiteral("paused");
                break;
            case PlaybackBackend::State::Stopped:
            case PlaybackBackend::State::Error:
                tbState = QStringLiteral("stopped");
                break;
            }
        } else if (tb.state == muzaiten::PlayInstanceState::Audible) {
            tbState = QStringLiteral("playing");
        } else if (tb.state == muzaiten::PlayInstanceState::Paused) {
            tbState = QStringLiteral("paused");
        }
        status.insert(QStringLiteral("timebase"), QJsonObject{
            {QStringLiteral("position_ms"), positionMs},
            {QStringLiteral("duration_ms"), durationMs},
            {QStringLiteral("rate"), tb.rate},
            {QStringLiteral("monotonic_at_ms"), monotonicMs},
            {QStringLiteral("state"), tbState},
        });
        status.insert(QStringLiteral("play_next_insert_index"), m_player->playNextInsertIndex());
        const QString stall = m_player->playbackStallReason().trimmed();
        status.insert(QStringLiteral("stalled_occurrence_id"), stall.isEmpty()
                          ? QString{} : m_player->currentOccurrenceId());
        status.insert(QStringLiteral("stall_message"), stall);

        const auto sa = m_player->stopAfterStatus();
        QString saKind = QStringLiteral("none");
        if (sa.mode == PlayerCore::StopAfterMode::Deadline) saKind = QStringLiteral("minutes");
        else if (sa.mode == PlayerCore::StopAfterMode::NaturalCompletions) saKind = QStringLiteral("completions");
        status.insert(QStringLiteral("stop_after"), QJsonObject{
            {QStringLiteral("active"), sa.mode != PlayerCore::StopAfterMode::None},
            {QStringLiteral("kind"), saKind},
            {QStringLiteral("remaining_ms"), sa.remainingMs},
            {QStringLiteral("remaining_tracks"), sa.remainingCompletions},
        });
        status.insert(QStringLiteral("library_shuffle_percent"), m_player->libraryShufflePercent());
        status.insert(QStringLiteral("radio_shuffle_percent"), m_player->radioShufflePercent());
        status.insert(QStringLiteral("can_undo"), m_player->canUndoQueueEdit());
        status.insert(QStringLiteral("can_redo"), m_player->canRedoQueueEdit());
    }
    const bool dynHasMore = dynamicQueueHasMore();
    const bool dynLoading = dynamicQueueLoading();
    const bool dynGenerated = dynamicQueueIsGenerated();
    const bool canGenerate = queueCanGenerate();
    const QString continuationKind = queueContinuationKind();
    const QString autoplaySource = queueAutoplaySource();
    const QString autoplaySourceId = queueAutoplaySourceId();
    const QString autoplayPref = queueAutoplayPreference();
    const QString autoplayLabel = queueAutoplayLabel();
    const QString autoplayReason = queueAutoplayReason();
    const QJsonArray autoplaySources = queueAutoplaySourcesJson();
    const QString autoplayRun = queueAutoplayRun();
    const QString observedId = m_queueSession ? m_queueSession->observedId() : QString{};
    QJsonObject queueObj{
        {QStringLiteral("revision"), static_cast<qint64>(m_player != nullptr ? m_player->queueRevision() : 0)},
        {QStringLiteral("count"), m_player != nullptr ? static_cast<int>(m_player->queue().size()) : 0},
        {QStringLiteral("current_index"), m_player != nullptr ? m_player->queueIndex() : -1},
        {QStringLiteral("play_next_insert_index"), m_player != nullptr ? m_player->playNextInsertIndex() : -1},
        {QStringLiteral("can_undo"), m_player != nullptr && m_player->canUndoQueueEdit()},
        {QStringLiteral("can_redo"), m_player != nullptr && m_player->canRedoQueueEdit()},
        {QStringLiteral("autoplay"), queueAutoplay()},
        {QStringLiteral("queue_observed_id"), observedId},
        {QStringLiteral("queue_can_generate"), canGenerate},
        {QStringLiteral("queue_continuation_kind"), continuationKind},
        {QStringLiteral("queue_autoplay_source"), autoplaySource},
        {QStringLiteral("queue_autoplay_source_id"), autoplaySourceId},
        {QStringLiteral("queue_autoplay_preference"), autoplayPref},
        {QStringLiteral("queue_autoplay_label"), autoplayLabel},
        {QStringLiteral("queue_autoplay_reason"), autoplayReason},
        {QStringLiteral("queue_autoplay_sources"), autoplaySources},
        {QStringLiteral("queue_autoplay_run"), autoplayRun},
        {QStringLiteral("queue_generated_start_index"), queueGeneratedStartIndex()},
        {QStringLiteral("dynamic_queue_has_more"), dynHasMore},
        {QStringLiteral("dynamic_queue_loading"), dynLoading},
        {QStringLiteral("dynamic_queue_generated"), dynGenerated},
    };
    const bool playlistSourced = queueIsPlaylistSourced();
    if (m_queueSession != nullptr) {
        const bool liveMirror = m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror;
        status.insert(QStringLiteral("queue_source"), QJsonObject{
            {QStringLiteral("id"), m_queueSession->queueId()},
            {QStringLiteral("kind"), m_queueSession->sourceKind()},
            {QStringLiteral("name"), m_queueSession->sourceName()},
            {QStringLiteral("playlist_id"), m_queueSession->sourcePlaylistId()},
            {QStringLiteral("core_id"), m_queueSession->sourcePlaylistCoreId()},
            {QStringLiteral("live_mirror"), liveMirror},
            {QStringLiteral("queue_is_playlist_sourced"), playlistSourced},
        });
        queueObj.insert(QStringLiteral("live_mirror"), liveMirror);
        queueObj.insert(QStringLiteral("source_kind"), m_queueSession->sourceKind());
        queueObj.insert(QStringLiteral("source_name"), m_queueSession->sourceName());
        queueObj.insert(QStringLiteral("source_playlist_id"), m_queueSession->sourcePlaylistId());
        queueObj.insert(QStringLiteral("source_playlist_core_id"), m_queueSession->sourcePlaylistCoreId());
    }
    queueObj.insert(QStringLiteral("queue_is_playlist_sourced"), playlistSourced);
    status.insert(QStringLiteral("queue_is_playlist_sourced"), playlistSourced);
    status.insert(QStringLiteral("queue"), queueObj);
    status.insert(QStringLiteral("autoplay"), queueAutoplay());
    status.insert(QStringLiteral("queue_observed_id"), observedId);
    status.insert(QStringLiteral("queue_can_generate"), canGenerate);
    status.insert(QStringLiteral("queue_continuation_kind"), continuationKind);
    status.insert(QStringLiteral("queue_autoplay_source"), autoplaySource);
    status.insert(QStringLiteral("queue_autoplay_source_id"), autoplaySourceId);
    status.insert(QStringLiteral("queue_autoplay_preference"), autoplayPref);
    status.insert(QStringLiteral("queue_autoplay_label"), autoplayLabel);
    status.insert(QStringLiteral("queue_autoplay_reason"), autoplayReason);
    status.insert(QStringLiteral("queue_autoplay_sources"), autoplaySources);
    status.insert(QStringLiteral("queue_autoplay_run"), autoplayRun);
    status.insert(QStringLiteral("dynamic_queue_has_more"), dynHasMore);
    status.insert(QStringLiteral("dynamic_queue_loading"), dynLoading);
    status.insert(QStringLiteral("dynamic_queue_generated"), dynGenerated);
    status.insert(QStringLiteral("active_jobs"), ipcActiveJobsJson());
    status.insert(QStringLiteral("active_prompt"), ipcPromptJson());
    const QString artKey = m_runtimeIpcV2 != nullptr
        ? m_runtimeIpcV2->currentArtworkKey()
        : (m_player != nullptr ? RuntimeIpcV2::artworkKeyForTrack(m_player->currentTrack()) : QString{});
    const QString artPath = m_runtimeIpcV2 != nullptr ? m_runtimeIpcV2->currentArtworkPath() : QString{};
    status.insert(QStringLiteral("artwork_key"), artKey);
    status.insert(QStringLiteral("artwork_path"), artPath);
    return muzaiten::SecretRedactor::global().redactJson(status);
}

bool AppCore::queueIsPlaylistSourced() const
{
    if (m_queueSession == nullptr) {
        return false;
    }
    return m_queueSession->sourceKind() == QStringLiteral("playlist")
        && (m_selectedHistory ? !m_queueSession->sourcePlaylistCoreId().isEmpty()
                              : m_queueSession->sourcePlaylistId() > 0);
}

QJsonObject AppCore::ipcActiveJobsJson() const
{
    // 1. Library scan / background metadata fill
    const bool scanRunning = m_scanService != nullptr && m_scanService->running();
    const int scanPendingFillCount = m_scanService != nullptr ? std::max(0, m_scanService->pendingFillCount()) : 0;
    const bool scanFillPaused = m_scanService != nullptr && m_scanService->fillPaused() && scanPendingFillCount > 0;
    const bool scanSettling = m_scanService != nullptr && m_scanService->settling();
    QString scanText;
    double scanProgress = -1.0;
    if (scanRunning) {
        if (scanSettling) {
            scanText = QStringLiteral("Finishing scan...");
            scanProgress = -1.0;
        } else if (m_activeScanState.hasProgress) {
            if (m_activeScanState.background) {
                const qint64 liveRemaining = scanPendingFillCount > 0
                    ? static_cast<qint64>(scanPendingFillCount)
                    : m_activeScanState.remaining;
                if (m_activeScanState.phase == QLatin1String("filling")
                    && (m_activeScanState.total > 0 || liveRemaining > 0)) {
                    scanText = QStringLiteral("Filling metadata: %1 tracks remaining").arg(liveRemaining);
                    if (liveRemaining <= 0) {
                        scanProgress = 1.0;
                    } else {
                        const qint64 initial = std::max<qint64>(
                            m_fillSessionInitialPending, liveRemaining + m_activeScanState.processed);
                        if (initial > 0) {
                            const qint64 done = std::max<qint64>(0, initial - liveRemaining);
                            scanProgress = std::clamp(
                                static_cast<double>(done) / static_cast<double>(initial), 0.0, 0.99);
                        }
                    }
                } else {
                    scanText = QStringLiteral("Filling metadata...");
                }
            } else if (m_activeScanState.phase == QLatin1String("enumerating")) {
                scanText = QStringLiteral("Scanning: enumerating files...");
            } else if (m_activeScanState.total > 0) {
                scanText = QStringLiteral("Scanning: %1 of %2 (%3 found)")
                    .arg(m_activeScanState.processed)
                    .arg(m_activeScanState.total)
                    .arg(m_activeScanState.enumerated);
                scanProgress = std::clamp(
                    static_cast<double>(m_activeScanState.processed) / static_cast<double>(m_activeScanState.total),
                    0.0, 1.0);
            } else {
                scanText = QStringLiteral("Scanning: %1 files found").arg(m_activeScanState.enumerated);
            }
        } else {
            scanText = QStringLiteral("Scanning library...");
        }
    }

    // 2. Scrobble backfill
    const bool backfillRunning = m_backfillStatus.running || m_backfillCredentialPending;
    QString backfillText;
    double backfillProgress = -1.0;
    if (m_backfillStatus.running) {
        const bool isListenBrainz = m_backfillStatus.service == ListenHistoryStore::ListenBrainz;
        const QString label = isListenBrainz ? QStringLiteral("ListenBrainz import") : QStringLiteral("Last.fm sync");
        const int storedCount = m_backfillStatus.storedTotal > 0 ? m_backfillStatus.storedTotal : m_backfillStatus.inserted;
        QString storedStr = QString::number(storedCount);
        if (m_backfillStatus.totalListens > 0) {
            storedStr += QStringLiteral(" of ~%1").arg(m_backfillStatus.totalListens);
            const double numerator = static_cast<double>(storedCount > 0 ? storedCount : m_backfillStatus.processed);
            backfillProgress = std::clamp(numerator / static_cast<double>(m_backfillStatus.totalListens), 0.0, 1.0);
        }
        backfillText = QStringLiteral("%1: %2 processed, %3 stored")
            .arg(label)
            .arg(m_backfillStatus.processed)
            .arg(storedStr);
    } else if (m_backfillCredentialPending) {
        backfillText = QStringLiteral("Loading scrobble credentials...");
    }

    // 3. Audio / feature analysis and feature index maintenance
    const bool serviceRunning = m_analysisService != nullptr && m_analysisService->running();
    const bool indexMaint = featureIndexMaintenanceRunning();
    const bool analysisRunning = m_analysisRunning || serviceRunning || indexMaint;
    QString analysisText;
    double analysisProgress = -1.0;
    if (analysisRunning) {
        if (serviceRunning) {
            const AnalysisStatus st = m_analysisService->status();
            if (st.cancelRequested) {
                analysisText = QStringLiteral("Canceling analysis...");
            } else {
                const double completed = st.progress.value(QStringLiteral("completed")).toDouble(-1.0);
                const double total = st.progress.value(QStringLiteral("total")).toDouble(-1.0);
                if (total > 0.0 && completed >= 0.0) {
                    analysisProgress = std::clamp(completed / total, 0.0, 1.0);
                }
                const QString phase = st.phase.trimmed().toLower();
                QString phaseText = QStringLiteral("Analyzing audio");
                if (phase == QLatin1String("grouping")) {
                    phaseText = QStringLiteral("Grouping tracks");
                } else if (phase == QLatin1String("scalar-features") || phase == QLatin1String("features")) {
                    phaseText = QStringLiteral("Writing audio features");
                } else if (phase == QLatin1String("semantic-embeddings")) {
                    phaseText = QStringLiteral("Generating semantic embeddings");
                } else if (phase == QLatin1String("semantic-neighbors")) {
                    phaseText = QStringLiteral("Building similarity neighbors");
                } else if (phase == QLatin1String("model-download")) {
                    phaseText = QStringLiteral("Downloading semantic model");
                } else if (phase == QLatin1String("model-convert")) {
                    phaseText = QStringLiteral("Preparing semantic model");
                }
                if (total > 0.0 && completed >= 0.0) {
                    if (phase == QLatin1String("model-download")) {
                        analysisText = QStringLiteral("%1: %2%").arg(phaseText).arg(analysisProgress * 100.0, 0, 'f', 1);
                    } else {
                        analysisText = QStringLiteral("%1: %2/%3")
                            .arg(phaseText)
                            .arg(static_cast<qint64>(std::llround(completed)))
                            .arg(static_cast<qint64>(std::llround(total)));
                    }
                } else {
                    analysisText = phaseText + QStringLiteral("...");
                }
            }
        } else if (indexMaint) {
            analysisText = QStringLiteral("Updating feature store indexes...");
        } else {
            analysisText = QStringLiteral("Analyzing audio features...");
        }
    }

    return {
        {QStringLiteral("scan_running"), scanRunning},
        {QStringLiteral("scan_text"), scanText},
        {QStringLiteral("scan_progress"), scanProgress},
        {QStringLiteral("scan_pending_fill_count"), scanPendingFillCount},
        {QStringLiteral("scan_fill_paused"), scanFillPaused},
        {QStringLiteral("scan_settling"), scanSettling},
        {QStringLiteral("backfill_running"), backfillRunning},
        {QStringLiteral("backfill_text"), backfillText},
        {QStringLiteral("backfill_progress"), backfillProgress},
        {QStringLiteral("analysis_running"), analysisRunning},
        {QStringLiteral("analysis_text"), analysisText},
        {QStringLiteral("analysis_progress"), analysisProgress},
    };
}

QStringList AppCore::pathsForSongKeyOfTrack(const QString &trackPath) const
{
    if (m_database == nullptr || trackPath.isEmpty()) {
        return {};
    }

    if (m_selectedHistory) {
        const auto keys = radioSources().resolvedSongKeys();
        const auto selected = keys.constFind(trackPath);
        if (selected == keys.cend()) return {};
        auto paths = keys.keys(selected.value());
        paths.sort();
        return paths;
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
    if (m_selectedHistory) return RadioSources(m_database.get(), m_features.get(), m_selectedHistory, m_radioGroupPeers);
    return RadioSources(m_database.get(), m_features.get(), m_listenHistory.get());
}

RadioStorePaths AppCore::radioStorePaths() const
{
    return RadioStorePaths{
        m_stores.library(false),
        featuresPath(),
        legacyHistoryFile(),
        m_features != nullptr && m_features->isOpen(),
        m_selectedHistory,
    };
}

qint64 AppCore::liveLibraryRevision() const
{
    return radioSources().revision();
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
    if ((!m_listenHistory && !m_selectedHistory) || m_radioSession == nullptr || picks.isEmpty()) {
        return;
    }

    const qint64 nowSecs = QDateTime::currentSecsSinceEpoch();
    const QString sessionKind = m_radioSessionKind.isEmpty() ? QStringLiteral("anchorless") : m_radioSessionKind;
    const QByteArray weightsJson = TrackScorer::weightsToJson(m_radioSessionWeights);
    QVector<ListenHistoryStore::RadioPickEvent> events;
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
        events.append(std::move(event));
    }
    if (m_selectedHistory) {
        for (const auto &event : events) {
            QJsonArray components;
            for (const auto &component : event.components)
                components.append(QJsonObject{{QStringLiteral("name"), component.name}, {QStringLiteral("value"), component.value}});
            recordSelectedHistoryEvent("org.muzaiten.radio-pick/1", {
                {QStringLiteral("occurred_at"), event.occurredAtSecs},
                {QStringLiteral("track"), ListenHistoryStore::trackSnapshot(event.track)},
                {QStringLiteral("recording"), event.track.localCatalogue ? event.track.localCatalogue->recording : QString()},
                {QStringLiteral("occurrence"), event.track.queueOccurrenceId},
                {QStringLiteral("session_kind"), event.sessionKind},
                {QStringLiteral("exploration"), event.exploration0To100},
                {QStringLiteral("weights"), QJsonDocument::fromJson(event.weightsJson).object()},
                {QStringLiteral("components"), components},
                {QStringLiteral("score"), event.score}
            });
        }
        return;
    }
    m_historyWriter->write([events = std::move(events)](ListenHistoryStore &store) {
        qint64 count = 0;
        for (const auto &event : events) {
            if (!store.recordRadioPick(event)) return qint64(-1);
            ++count;
        }
        return count;
    });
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

void AppCore::prepareRestoredRadioSession(const RestoredRadioRequest &request, quint64 requestId,
                                          int attempt, int artistRevalidations)
{
    prepareRadioOnWorker<RestoredRadio>(
        [request](const RadioSources &sources) { return prepareRestoredRadio(sources, request); },
        [this, request, requestId, attempt, artistRevalidations](RadioPrepared<RestoredRadio> prepared) {
            // A start or Stop since the restore began owns radio and its saved state.
            if (requestId != m_radioRequestId || m_player == nullptr || m_player->radioActive()) {
                return;
            }
            if (!prepared.storesOpen) {
                if (m_selectedHistory) {
                    qWarning("radio-restore: worker stores unavailable (%s); skipping selected restore",
                             qPrintable(prepared.error));
                    return;
                }
                qWarning("radio-restore: preparing on the runtime thread; worker stores unavailable: %s",
                         qPrintable(prepared.error));
                prepared.result = prepareRestoredRadio(radioSources(), request);
            } else if (radioPreparationOutdated(prepared.libraryRevision, attempt)) {
                prepareRestoredRadioSession(request, requestId, attempt + 1, artistRevalidations);
                return;
            } else if (m_selectedHistory && prepared.result.session && request.kind == QLatin1String("artist")) {
                const auto sources = radioSources();
                const Track liveRep = prepared.result.representativePath.isEmpty()
                    ? Track{}
                    : sources.trackForPath(prepared.result.representativePath);
                const bool repValid = !liveRep.path.isEmpty()
                    && liveRep.albumArtistName == prepared.result.artistName;
                if (!repValid && artistRevalidations < kRadioArtistRestoreRevalidations) {
                    prepareRestoredRadioSession(request, requestId, attempt, artistRevalidations + 1);
                    return;
                }
            }
            finishRestoredRadioSession(request, std::move(prepared.result));
        });
}

void AppCore::finishRestoredRadioSession(const RestoredRadioRequest &request, RestoredRadio restored)
{
    // The snapshot may predate the removal of the anchors the session needs.
    const auto sources = radioSources();
    if (restored.session && request.kind == QLatin1String("seeded")) {
        for (const QString &path : std::as_const(restored.seedPaths)) {
            if (sources.trackForPath(path).path.isEmpty()) {
                restored.session.reset();
                restored.discardReason = QStringLiteral("stale seeded session; an anchor is no longer in the library");
                break;
            }
        }
    } else if (restored.session && request.kind == QLatin1String("artist")) {
        bool artistPresent = false;
        if (m_selectedHistory) {
            QStringList witnesses = restored.artistWitnessPaths;
            if (!restored.representativePath.isEmpty() && !witnesses.contains(restored.representativePath)) {
                witnesses.prepend(restored.representativePath);
            }
            for (const QString &path : witnesses) {
                const Track live = sources.trackForPath(path);
                if (!live.path.isEmpty() && live.albumArtistName == restored.artistName) {
                    artistPresent = true;
                    break;
                }
            }
        } else {
            artistPresent = !sources.tracksForArtist(restored.artistName).isEmpty();
        }
        if (!artistPresent) {
            restored.session.reset();
            restored.discardReason = QStringLiteral("stale artist session; artist is no longer in the library");
        }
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
    if (!restored.groupPeers.isEmpty()) {
        m_radioGroupPeers = std::make_shared<const QHash<qint64, QStringList>>(std::move(restored.groupPeers));
    }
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
    m_radioGroupPeers.reset();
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
        [this](const Track &pick) { return commitRadioPicks(pick); },
        [this](const Track &pick) { return canCommitRadioPick(pick); });
}

QVector<Track> AppCore::proposeRadioPicks(int count, const QSet<QString> &excludePaths, bool markPicksAsRadio)
{
    m_radioProposal.reset();
    if (!m_radioSession || (markPicksAsRadio && !automaticAdvanceAllowed())) {
        return {};
    }
    const auto sources = radioSources();
    QSet<QString> blockedPaths = m_selectedHistory
        ? QSet<QString>{}
        : sources.flaggedPaths(Database::TrackFlag::NeverRadio);
    blockedPaths.unite(excludePaths);
    auto proposed = std::make_unique<RadioSession>(*m_radioSession);
    QVector<Track> picks = proposed->nextTracks(count, excludePaths, [&sources, &blockedPaths](const QString &path) {
        return sources.resolvePick(path, blockedPaths);
    });
    if (!picks.isEmpty()) {
        m_radioProposal = RadioProposal{std::move(proposed), picks, m_radioSessionRevision, markPicksAsRadio};
        return picks;
    }
    return {};
}

bool AppCore::canCommitRadioPick(const Track &pick) const
{
    return m_radioProposal.has_value() && m_radioSession
        && (!m_radioProposal->markPicksAsRadio || automaticAdvanceAllowed())
        && m_radioProposal->sessionRevision == m_radioSessionRevision
        && std::ranges::any_of(m_radioProposal->picks, [&pick](const Track &track) { return track.path == pick.path; })
        && (m_database == nullptr || !radioSources().trackFlag(pick, Database::TrackFlag::NeverRadio));
}

bool AppCore::commitRadioPicks(const Track &pick)
{
    // A proposal is stale once the session changed, or once its pick was
    // excluded from radio after it was drawn.
    const bool current = canCommitRadioPick(pick);
    std::optional<RadioProposal> proposal = std::exchange(m_radioProposal, std::nullopt);
    if (!current || !proposal.has_value()) {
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
    if (m_shutdownStarted) return;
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
        currentPath.isEmpty() || radioSources().trackForPath(currentPath).path.isEmpty();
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
                if (m_selectedHistory) {
                    qWarning("radio shuffle: worker stores unavailable (%s); skipping selected shuffle preparation",
                             qPrintable(prepared.error));
                    finishRadioShuffleSession({});
                    return;
                }
                qWarning("radio shuffle: preparing on the runtime thread; worker stores unavailable: %s",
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
    if (!inputs.groupPeers.isEmpty()) {
        m_radioGroupPeers = std::make_shared<const QHash<qint64, QStringList>>(std::move(inputs.groupPeers));
    }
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
    return startRadio(QStringList{seedPath}, false);
}

bool AppCore::startRadio(const QStringList &requestedSeedPaths, bool preserveQueueHistory)
{
    if (m_database == nullptr || m_player == nullptr) {
        return false;
    }

    QStringList seedPaths;
    QVector<Track> seedTracks;
    QSet<QString> seenRequestedPaths;
    QSet<QString> seenResolvedPaths;
    const auto sources = radioSources();
    for (const QString &requestedPath : requestedSeedPaths) {
        if (requestedPath.isEmpty() || seenRequestedPaths.contains(requestedPath)) {
            continue;
        }
        seenRequestedPaths.insert(requestedPath);
        const Track seed = sources.trackForPath(requestedPath);
        if (seed.path.isEmpty() || (m_selectedHistory && seed.missing)) {
            if (m_selectedHistory) continue;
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

    m_queueSession->pushQueueSnapshotToBacklog(
        m_queueSession->captureCurrentQueueSnapshot(QStringLiteral("radio")));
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
        if (!preserveQueueHistory) {
            // Starting radio from the audible track is a queue-mode migration, not
            // a new play. Keep the backend and timeline untouched while replacing
            // the old queue tail with the radio tail that is about to arrive.
            m_player->clearKeepingCurrent();
        }
    } else {
        m_player->clearAll();
        m_player->appendAndPlay(seed);
    }

    setRadioLoading(true);
    prepareSeededRadioStart(seedPaths, requestId, 0);
    return true;
}

void AppCore::startRadioWork(std::function<void()> work, std::function<void()> finished)
{
    if (m_shutdownStarted) return;
    auto *worker = QThread::create([work = std::move(work)] {
        try { work(); }
        catch (...) { /* The preparation result remains unavailable. */ }
    });
    worker->setObjectName(QStringLiteral("muzaiten-radio"));
    m_radioWorkers.insert(worker);
    connect(worker, &QThread::finished, this, [this, worker, finished = std::move(finished)] {
        worker->wait();
        m_radioWorkers.remove(worker);
        if (!m_shutdownStarted && finished) finished();
        if (m_radioWorkers.isEmpty()) emit radioWorkersIdle();
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

template <typename Result, typename Prepare, typename Finish>
void AppCore::prepareRadioOnWorker(Prepare prepare, Finish finish)
{
    auto prepared = std::make_shared<RadioPrepared<Result>>();
    startRadioWork([paths = radioStorePaths(), prepared, prepare, workerHook = m_radioPreparationWorkerHook] {
        const RadioWorkerStores stores(paths);
        if (!stores.isOpen()) {
            prepared->error = stores.error();
            return;
        }
        prepared->libraryRevision = stores.libraryRevision();
        const auto sources = stores.sources();
        prepared->result = prepare(sources);
        prepared->storesOpen = sources.isOpen();
        prepared->error = sources.error();
        if (workerHook) workerHook();
    }, [this, prepared, finish] {
        if (m_radioPreparationFinishedHook) m_radioPreparationFinishedHook();
        finish(std::move(*prepared));
    });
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
            if (hooks.stillAccepted && !hooks.stillAccepted()) {
                cancelRadioStartPreparation(preparationId);
                report(RadioStartOutcome::Canceled);
                return;
            }
            if (!prepared.storesOpen) {
                if (m_selectedHistory) {
                    qWarning("radio: worker stores unavailable (%s); failing selected radio start",
                             qPrintable(prepared.error));
                    setRadioStartPreparing(false);
                    report(RadioStartOutcome::Unavailable);
                    return;
                }
                qWarning("radio: preparing on the runtime thread; worker stores unavailable: %s",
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
            const QJsonObject backlogSnapshot = m_queueSession->captureCurrentQueueSnapshot(QStringLiteral("radio"));
            if (m_radioPreparationBeforeCommitHook) {
                m_radioPreparationBeforeCommitHook();
            }
            const bool accepted = hooks.commitAcceptance
                ? hooks.commitAcceptance()
                : (!hooks.stillAccepted || hooks.stillAccepted());
            if (!accepted) {
                cancelRadioStartPreparation(preparationId);
                report(RadioStartOutcome::Canceled);
                return;
            }
            m_queueSession->pushQueueSnapshotToBacklog(backlogSnapshot);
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
                if (m_selectedHistory) {
                    qWarning("radio: worker stores unavailable (%s); stopping selected seeded radio start",
                             qPrintable(prepared.error));
                    stopRadio();
                    return;
                }
                qWarning("radio: preparing on the runtime thread; worker stores unavailable: %s",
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
    const auto sources = radioSources();
    const bool seedsLive = std::ranges::all_of(inputs.seedPaths, [&sources](const QString &path) {
        return !sources.trackForPath(path).path.isEmpty();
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
    if (!inputs.groupPeers.isEmpty()) {
        m_radioGroupPeers = std::make_shared<const QHash<qint64, QStringList>>(std::move(inputs.groupPeers));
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
    if (trimmedArtist.isEmpty() || (!m_selectedHistory && radioSources().tracksForArtist(trimmedArtist).isEmpty())) {
        return false;
    }
    prepareRadioStart<ArtistRadioInputs>(
        [trimmedArtist](const RadioSources &sources) { return prepareArtistRadio(sources, trimmedArtist); },
        [this, trimmedArtist](ArtistRadioInputs &inputs) {
            // The representative opens the queue, so it must still be in the
            // library; the pool may keep tracks removed after the snapshot, as
            // resolveRadioPick drops them at pick time.
            if (!inputs.representative.path.isEmpty()) {
                inputs.representative = radioSources().trackForPath(inputs.representative.path);
            }
            return !inputs.representative.path.isEmpty()
                && (!m_selectedHistory || inputs.representative.albumArtistName == trimmedArtist);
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
    if (!inputs.groupPeers.isEmpty()) {
        m_radioGroupPeers = std::make_shared<const QHash<qint64, QStringList>>(std::move(inputs.groupPeers));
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
    const auto settings = radioSources().genreSettings();
    if (!settings) return TasteRadioStart::Unavailable;
    if (TasteProfiles::exceedsBound(TasteProfiles::withAliases(profiles[name], settings->aliases))) {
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
            const auto peers = m_selectedHistory && !start.groupPeers.isEmpty()
                ? std::make_shared<const QHash<qint64, QStringList>>(start.groupPeers)
                : std::shared_ptr<const QHash<qint64, QStringList>>{};
            const auto sources = m_selectedHistory
                ? RadioSources(m_database.get(), m_features.get(), m_selectedHistory, peers)
                : radioSources();
            QSet<QString> blocked = m_selectedHistory
                ? QSet<QString>{}
                : sources.flaggedPaths(Database::TrackFlag::NeverRadio);
            QVector<Track> livePicks;
            for (const Track &pick : std::as_const(start.picks)) {
                Track live = m_selectedHistory ? sources.bestCopyForPick(pick, blocked) : resolveRadioPick(pick.path, blocked);
                if (m_selectedHistory && !live.path.isEmpty()) blocked.insert(live.path);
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
    if (!start.groupPeers.isEmpty()) {
        m_radioGroupPeers = std::make_shared<const QHash<qint64, QStringList>>(std::move(start.groupPeers));
    }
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
    if (m_queueSession) m_queueSession->beginGeneratedBatch(QStringLiteral("radio"), true);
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

void AppCore::cancelRadioStartPreparation(quint64 preparationId)
{
    if (preparationId == 0 || preparationId != m_radioStartPreparationId) {
        return;
    }
    cancelRadioStartPreparation();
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
    if (m_player && m_player->radioActive()) emit dynamicQueueStateChanged();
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

QHash<QString, QString> AppCore::radioPickReasonsForPaths(const QSet<QString> &paths) const
{
    QHash<QString, QString> reasons;
    if (!m_radioSession) return reasons;
    for (const auto &path : paths) {
        const auto reason = radioPickReason(path);
        if (!reason.isEmpty()) reasons.insert(path, reason);
    }
    return reasons;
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
    return radioSources().trackFlag(trackPath, *parsed);
}

void AppCore::editGenreSettings(muzaiten::domain::GenreSettingsEdit edit, QObject *requester,
    std::function<void(muzaiten::domain::CoreResult<QString>)> reply)
{
    using namespace muzaiten::domain;
    if (!m_catalogueOwner || m_shutdownStarted) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "The selected genre settings owner is unavailable"}));
        return;
    }
    auto submitted = m_catalogueOwner->submit(requester, std::move(edit), reply);
    if (!submitted) reply(std::unexpected(submitted.error()));
}

void AppCore::editContentGroupPin(qint64 groupId, const QString &path, QObject *requester,
    std::function<void(muzaiten::domain::CoreResult<void>)> reply)
{
    using namespace muzaiten::domain;
    if (!m_selectedHistory || !m_catalogueOwner || m_shutdownStarted || !m_database) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "The selected Core library owner is unavailable"}));
        return;
    }
    if (groupId < 0) {
        reply(std::unexpected(CoreError{CoreErrorCode::Rejected, "Content group id must be non-negative"}));
        return;
    }
    FeatureStore features(featuresPath());
    if (!features.isOpen()) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "Analysis features are unavailable"}));
        return;
    }
    const auto corePath = m_selectedHistory->corePath();
    const auto core = CoreStore::open(corePath);
    if (!core) {
        reply(std::unexpected(core.error()));
        return;
    }
    const auto files = SelectedRadioLibrary::read(*core, *m_database, &corePath);
    if (!files) {
        reply(std::unexpected(files.error()));
        return;
    }
    const auto analysis = SelectedRadioLibrary::analysis(features, *files);
    if (!analysis || !analysis->isOpen()) {
        reply(std::unexpected(CoreError{CoreErrorCode::Storage, "Selected analysis view is unavailable"}));
        return;
    }
    EditRadioAnnotations edit{RadioAnnotation::ContentPin, QDateTime::currentMSecsSinceEpoch(), {}};
    QSet<QString> seenFiles;
    bool matched = path.isEmpty();
    for (const auto &member : analysis->pathsInGroup(groupId)) {
        const auto file = files->constFind(member);
        if (file == files->cend() || !file->track.localFile) continue;
        const QString &fileId = file->track.localFile->id;
        if (fileId.isEmpty() || seenFiles.contains(fileId)) continue;
        seenFiles.insert(fileId);
        const bool chosen = member == path;
        matched |= chosen;
        edit.values.emplace_back(fileId.toStdString(), chosen);
    }
    if (!matched) {
        reply(std::unexpected(CoreError{CoreErrorCode::Rejected, "The selected copy is not a current Core file in this content group"}));
        return;
    }
    if (edit.values.empty()) {
        reply({});
        return;
    }
    const auto commandId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    const auto submitted = m_catalogueOwner->submit(requester,
        muzaiten::domain::CoreCommand{commandId, std::move(edit), {}},
        [reply](CoreResult<CoreCommandOutcome> saved) {
            if (!reply) return;
            if (!saved) reply(std::unexpected(saved.error()));
            else reply({});
        });
    if (!submitted && reply) reply(std::unexpected(submitted.error()));
}

std::optional<muzaiten::domain::CorePath> AppCore::selectedCorePath() const
{
    if (!m_selectedHistory) return std::nullopt;
    return m_selectedHistory->corePath();
}

std::string AppCore::resolveExtensionFlagRecording(const muzaiten::domain::CoreStore &core,
                                                   const ServiceRoutingTable &routing,
                                                   const TrackFlagEdit &edit) const
{
    if (!routing.observationOwnersReady()) return {};
    const auto heldInCore = [&](const QString &raw) -> std::string {
        if (raw.isEmpty()) return {};
        const std::string id = raw.toStdString();
        if (const auto found = core.find(id); found && *found) return id;
        return {};
    };
    const auto resolveTrack = [&](const Track &candidate) -> std::string {
        if (candidate.localCatalogue) {
            if (auto id = heldInCore(candidate.localCatalogue->recording); !id.empty()) return id;
            if (auto id = heldInCore(candidate.localCatalogue->observedRecording); !id.empty()) return id;
        }
        const auto match = resolveExtensionObservation(core, routing, candidate);
        return match.found() ? match.recordingId : std::string{};
    };

    if (auto id = heldInCore(edit.recordingId); !id.empty()) return id;

    const bool hasExplicitOwner = edit.ownerKey.has_value()
        || !edit.extensionListingId.isEmpty()
        || !edit.queueOccurrenceId.isEmpty();

    if (hasExplicitOwner) {
        if (m_player) {
            const auto checkCandidate = [&](const Track &candidate) -> std::string {
                if (!candidate.hasServiceSource()) return {};
                if (!edit.queueOccurrenceId.isEmpty()) {
                    if (candidate.queueOccurrenceId != edit.queueOccurrenceId) return {};
                    if (edit.ownerKey && edit.ownerKey->valid()) {
                        const auto candOwner = extensionTrackOwnerKey(candidate, &routing);
                        if (candOwner && *candOwner != *edit.ownerKey) return {};
                    }
                    return resolveTrack(candidate);
                }
                if (edit.ownerKey && edit.ownerKey->valid()) {
                    const auto candOwner = extensionTrackOwnerKey(candidate, &routing);
                    if (!candOwner || *candOwner != *edit.ownerKey) return {};
                    if (!edit.extensionListingId.isEmpty() && !candidate.extensionListingId.isEmpty()
                        && candidate.extensionListingId != edit.extensionListingId) {
                        return {};
                    }
                    return resolveTrack(candidate);
                }
                if (!edit.extensionListingId.isEmpty() && candidate.extensionListingId == edit.extensionListingId) {
                    return resolveTrack(candidate);
                }
                return {};
            };
            if (auto id = checkCandidate(m_player->currentTrack()); !id.empty()) return id;
            for (const Track &queued : m_player->queue()) {
                if (auto id = checkCandidate(queued); !id.empty()) return id;
            }
        }
        Track probe;
        probe.path = (edit.ownerKey && !edit.ownerKey->uri.isEmpty()) ? edit.ownerKey->uri : edit.path;
        probe.extensionListingId = edit.extensionListingId;
        if (edit.ownerKey && edit.ownerKey->valid()) {
            const auto ref = MediaRef::fromUri(edit.ownerKey->uri);
            const QString key = ref ? ref->item : QString{};
            const QString primarySvc = routing.primaryService(edit.ownerKey->extension);
            const QString service = !primarySvc.isEmpty() ? primarySvc : edit.ownerKey->extension;
            if (edit.ownerKey->isPublic()) {
                probe.extensionListing = TrackListingIdentity{
                    .service = service,
                    .key = key,
                    .ownerExtension = {},
                    .ownerAccount = {},
                    .instance = {},
                    .accountScoped = false,
                };
            } else if (edit.ownerKey->account == ExtensionCatalogue::extensionOwnerAccountToken
                       || edit.ownerKey->account == QLatin1String("media")) {
                probe.extensionListing = TrackListingIdentity{
                    .service = service,
                    .key = key,
                    .ownerExtension = edit.ownerKey->extension,
                    .ownerAccount = edit.ownerKey->account,
                    .instance = {},
                    .accountScoped = true,
                };
            } else {
                probe.extensionConnectionId = edit.ownerKey->account;
            }
        }
        const auto match = resolveExtensionObservation(core, routing, probe);
        return match.found() ? match.recordingId : std::string{};
    }

    const auto ref = MediaRef::fromUri(edit.path);
    if (!ref) return {};
    if (m_player) {
        std::optional<ExtensionTrackOwnerKey> uniqueOwner;
        std::string uniqueRec;
        bool sawMatch = false;
        bool ambiguous = false;
        const auto inspectLive = [&](const Track &candidate) {
            if (ambiguous || !candidate.hasServiceSource()) return;
            bool pathMatches = candidate.path == edit.path;
            if (!pathMatches) {
                const auto route = routing.routeTrack(candidate, ServiceRoutingTable::TrackUse::ExtensionAction);
                pathMatches = route.status == ServiceRouteResult::Status::Routed && route.uri == edit.path;
            }
            if (!pathMatches) return;
            const auto owner = extensionTrackOwnerKey(candidate, &routing);
            const std::string rec = resolveTrack(candidate);
            if (!sawMatch) {
                sawMatch = true;
                uniqueOwner = owner;
                uniqueRec = rec;
            } else {
                if (owner != uniqueOwner || (!rec.empty() && !uniqueRec.empty() && rec != uniqueRec)) {
                    ambiguous = true;
                } else if (uniqueRec.empty() && !rec.empty()) {
                    uniqueRec = rec;
                }
            }
        };
        inspectLive(m_player->currentTrack());
        for (const Track &queued : m_player->queue()) {
            inspectLive(queued);
        }
        if (ambiguous) return {};
        if (!uniqueRec.empty()) return uniqueRec;
    }
    const auto match = resolveExtensionObservation(core, routing, *ref);
    return match.found() ? match.recordingId : std::string{};
}

bool AppCore::setTrackFlagForSong(const Track &track, const QString &flag, bool on, QStringList *changedPaths)
{
    if (!track.hasServiceSource()) {
        return setTrackFlagForSong(track.path, flag, on, changedPaths);
    }
    if (m_database == nullptr) return false;
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) return false;
    if (!m_selectedHistory || !m_catalogueOwner || m_shutdownStarted) return false;

    using namespace muzaiten::domain;
    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return false;
    const auto routing = serviceRouting();
    TrackFlagEdit flagEdit;
    flagEdit.path = track.path;
    flagEdit.on = on;
    flagEdit.ownerKey = extensionTrackOwnerKey(track, routing.get());
    if (track.localCatalogue) {
        flagEdit.recordingId = !track.localCatalogue->recording.isEmpty()
            ? track.localCatalogue->recording
            : track.localCatalogue->observedRecording;
    }
    flagEdit.extensionListingId = track.extensionListingId;
    flagEdit.queueOccurrenceId = track.queueOccurrenceId;
    std::string recordingId = resolveExtensionFlagRecording(*core, *routing, flagEdit);
    if (recordingId.empty()) return false;

    const auto key = *parsed == Database::TrackFlag::NeverRadio ? RadioAnnotation::NeverRadio : RadioAnnotation::NoLearn;
    EditRadioAnnotations edit{key, QDateTime::currentMSecsSinceEpoch(), {}};
    edit.values.emplace_back(std::move(recordingId), on);

    QEventLoop loop;
    bool committed = false;
    bool finished = false;
    QObject::connect(m_catalogueOwner, &QObject::destroyed, &loop, &QEventLoop::quit);
    const auto command = CoreCommand{QUuid::createUuid().toString().toStdString(), std::move(edit), {}};
    const auto sent = m_catalogueOwner->submit(&loop, command, [&](CoreResult<CoreCommandOutcome> outcome) {
        committed = outcome.has_value();
        finished = true;
        loop.quit();
    });
    if (sent && !finished) loop.exec();
    if (committed && changedPaths) *changedPaths = QStringList{track.path};
    return committed;
}

bool AppCore::setTrackFlagForSong(const QString &trackPath, const QString &flag, bool on, QStringList *changedPaths)
{
    if (m_database == nullptr) {
        return false;
    }
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) {
        return false;
    }

    const QStringList paths = pathsForSongKeyOfTrack(trackPath);
    if (paths.isEmpty() && !isExtensionMedia(trackPath)) {
        return false;
    }
    if (m_selectedHistory) {
        using namespace muzaiten::domain;
        if (!m_catalogueOwner || m_shutdownStarted) return false;
        const auto key = *parsed == Database::TrackFlag::NeverRadio ? RadioAnnotation::NeverRadio : RadioAnnotation::NoLearn;
        EditRadioAnnotations edit{key, QDateTime::currentMSecsSinceEpoch(), {}};
        if (paths.isEmpty()) {
            const auto core = CoreStore::open(m_selectedHistory->corePath());
            if (!core) return false;
            const auto routing = serviceRouting();
            TrackFlagEdit flagEdit;
            flagEdit.path = trackPath;
            flagEdit.on = on;
            std::string recordingId = resolveExtensionFlagRecording(*core, *routing, flagEdit);
            if (recordingId.empty()) return false;
            edit.values.emplace_back(std::move(recordingId), on);
        } else {
            const auto sources = radioSources();
            QSet<QString> subjects;
            for (const auto &path : paths) {
                const auto track = sources.trackForPath(path);
                if (!track.localCatalogue) return false;
                const auto &recording = track.localCatalogue->observedRecording;
                if (!subjects.contains(recording)) {
                    subjects.insert(recording);
                    edit.values.emplace_back(recording.toStdString(), on);
                }
            }
        }
        QEventLoop loop;
        bool committed = false;
        bool finished = false;
        QObject::connect(m_catalogueOwner, &QObject::destroyed, &loop, &QEventLoop::quit);
        const auto command = CoreCommand{QUuid::createUuid().toString().toStdString(), std::move(edit), {}};
        const auto sent = m_catalogueOwner->submit(&loop, command, [&](CoreResult<CoreCommandOutcome> outcome) {
            committed = outcome.has_value();
            finished = true;
            loop.quit();
        });
        if (sent && !finished) loop.exec();
        if (committed && changedPaths) *changedPaths = paths.isEmpty() ? QStringList{trackPath} : paths;
        return committed;
    }
    for (const QString &path : paths) {
        if (!m_database->setTrackFlag(path, parsed.value(), on)) {
            return false;
        }
    }
    if (changedPaths) *changedPaths = paths;
    return true;
}

void AppCore::setTrackFlagForSongAsync(const QString &trackPath, const QString &flag, bool on,
                                       std::function<void(bool, QStringList)> reply)
{
    setTrackFlagsForSongsAsync(flag, {{trackPath, on}},
        [reply = std::move(reply)](QVector<TrackFlagEditResult> results) {
            if (!reply) return;
            if (!results.isEmpty() && results.first().ok) reply(true, results.first().changedPaths);
            else reply(false, {});
        });
}

void AppCore::setTrackFlagsForSongsAsync(const QString &flag, const QVector<TrackFlagEdit> &edits,
                                         std::function<void(QVector<TrackFlagEditResult>)> reply)
{
    const auto failAll = [&] {
        if (!reply) return;
        QVector<TrackFlagEditResult> results;
        results.reserve(edits.size());
        for (const auto &edit : edits) results.push_back({edit.path, false, {}});
        reply(std::move(results));
    };
    if (edits.isEmpty()) {
        if (reply) reply({});
        return;
    }
    if (m_database == nullptr || m_shutdownStarted) {
        failAll();
        return;
    }
    const std::optional<Database::TrackFlag> parsed = trackFlagFromName(flag);
    if (!parsed.has_value()) {
        failAll();
        return;
    }
    if (!m_selectedHistory) {
        QVector<TrackFlagEditResult> results;
        results.reserve(edits.size());
        for (const auto &edit : edits) {
            const QStringList paths = pathsForSongKeyOfTrack(edit.path);
            bool ok = !paths.isEmpty();
            for (const QString &path : paths) {
                if (!m_database->setTrackFlag(path, parsed.value(), edit.on)) {
                    ok = false;
                    break;
                }
            }
            results.push_back({edit.path, ok, ok ? paths : QStringList{}});
        }
        if (reply) reply(std::move(results));
        return;
    }
    if (!m_catalogueOwner) {
        failAll();
        return;
    }
    m_queuedFlagBatches.push_back({flag, edits, std::move(reply)});
    pumpFlagBatches();
}

struct AppCore::FlagBatchRun {
    QString flag;
    muzaiten::domain::RadioAnnotation key;
    std::vector<std::pair<std::string, bool>> values;
    std::size_t offset = 0;
    int busyRetries = 0;
    QVector<TrackFlagEditResult> results;
    QVector<qsizetype> validIndices;
    QVector<QStringList> validChangedPaths;
    std::function<void(QVector<TrackFlagEditResult>)> reply;
};

void AppCore::pumpFlagBatches()
{
    using namespace muzaiten::domain;
    for (;;) {
        auto nextIt = std::find_if(m_queuedFlagBatches.begin(), m_queuedFlagBatches.end(),
            [this](const QueuedFlagBatch &queued) { return !m_inFlightFlagKinds.contains(queued.flag); });
        if (nextIt == m_queuedFlagBatches.end()) break;

        QueuedFlagBatch batch = std::move(*nextIt);
        m_queuedFlagBatches.erase(nextIt);

        QVector<TrackFlagEditResult> results;
        results.reserve(batch.edits.size());
        for (const auto &edit : batch.edits) results.push_back({edit.path, false, {}});

        const std::optional<Database::TrackFlag> parsed = trackFlagFromName(batch.flag);
        if (!m_catalogueOwner || !m_database || !parsed.has_value()) {
            if (batch.reply) batch.reply(std::move(results));
            continue;
        }

        const auto key = *parsed == Database::TrackFlag::NeverRadio
            ? RadioAnnotation::NeverRadio : RadioAnnotation::NoLearn;
        const auto sources = radioSources();
        std::vector<std::pair<std::string, bool>> values;
        QHash<QString, std::size_t> subjectIndex;
        QVector<qsizetype> validIndices;
        QVector<QStringList> validChangedPaths;
        validIndices.reserve(batch.edits.size());
        validChangedPaths.reserve(batch.edits.size());

        for (qsizetype i = 0; i < batch.edits.size(); ++i) {
            const auto &edit = batch.edits.at(i);
            const QStringList paths = pathsForSongKeyOfTrack(edit.path);
            if (paths.isEmpty()) {
                const bool isServiceEdit = isExtensionMedia(edit.path)
                    || edit.ownerKey.has_value()
                    || !edit.extensionListingId.isEmpty()
                    || !edit.recordingId.isEmpty();
                if (isServiceEdit && m_selectedHistory) {
                    if (const auto core = CoreStore::open(m_selectedHistory->corePath())) {
                        const auto routing = serviceRouting();
                        std::string recordingId = resolveExtensionFlagRecording(*core, *routing, edit);
                        if (!recordingId.empty()) {
                            const QString recId = QString::fromStdString(recordingId);
                            const auto existing = subjectIndex.constFind(recId);
                            if (existing != subjectIndex.cend()) {
                                values[*existing].second = edit.on;
                            } else {
                                subjectIndex.insert(recId, values.size());
                                values.emplace_back(std::move(recordingId), edit.on);
                            }
                            validIndices.push_back(i);
                            validChangedPaths.push_back({edit.path});
                        }
                    }
                }
                continue;
            }
            QVector<QString> recordings;
            recordings.reserve(paths.size());
            bool resolvedAll = true;
            for (const auto &path : paths) {
                const auto track = sources.trackForPath(path);
                if (!track.localCatalogue || track.localCatalogue->observedRecording.isEmpty()) {
                    resolvedAll = false;
                    break;
                }
                recordings.push_back(track.localCatalogue->observedRecording);
            }
            if (!resolvedAll) continue;
            for (const auto &recording : recordings) {
                const auto existing = subjectIndex.constFind(recording);
                if (existing != subjectIndex.cend()) {
                    values[*existing].second = edit.on;
                } else {
                    subjectIndex.insert(recording, values.size());
                    values.emplace_back(recording.toStdString(), edit.on);
                }
            }
            validIndices.push_back(i);
            validChangedPaths.push_back(paths);
        }

        if (values.empty()) {
            if (batch.reply) batch.reply(std::move(results));
            continue;
        }

        auto run = std::make_shared<FlagBatchRun>();
        run->flag = batch.flag;
        run->key = key;
        run->values = std::move(values);
        run->results = std::move(results);
        run->validIndices = std::move(validIndices);
        run->validChangedPaths = std::move(validChangedPaths);
        run->reply = std::move(batch.reply);

        m_inFlightFlagKinds.insert(run->flag);
        ++m_activeFlagSubmits;
        submitFlagBatchChunk(std::move(run));
    }

    if (m_activeFlagSubmits == 0 && m_queuedFlagBatches.empty() && m_flagWritesDrained) {
        auto done = std::exchange(m_flagWritesDrained, {});
        done();
    }
}

void AppCore::finishFlagBatchRun(const std::shared_ptr<FlagBatchRun> &run, bool ok)
{
    if (ok) {
        for (qsizetype idx = 0; idx < run->validIndices.size(); ++idx) {
            auto &res = run->results[run->validIndices.at(idx)];
            res.ok = true;
            res.changedPaths = run->validChangedPaths.at(idx);
        }
    }
    auto reply = std::move(run->reply);
    auto results = std::move(run->results);
    if (reply) reply(std::move(results));
    m_inFlightFlagKinds.remove(run->flag);
    Q_ASSERT(m_activeFlagSubmits > 0);
    --m_activeFlagSubmits;
    pumpFlagBatches();
}

void AppCore::submitFlagBatchChunk(std::shared_ptr<FlagBatchRun> run)
{
    using namespace muzaiten::domain;
    if (!m_catalogueOwner) {
        finishFlagBatchRun(run, false);
        return;
    }
    const std::size_t chunkEnd = std::min(run->values.size(), run->offset + CatalogueBatch::maxRecords);
    EditRadioAnnotations edit{run->key, QDateTime::currentMSecsSinceEpoch(), {}};
    edit.values.assign(run->values.begin() + static_cast<std::ptrdiff_t>(run->offset),
                       run->values.begin() + static_cast<std::ptrdiff_t>(chunkEnd));
    const auto command = CoreCommand{QUuid::createUuid().toString().toStdString(), std::move(edit), {}};
    const auto sent = m_catalogueOwner->submit(this, command,
        [this, run, chunkEnd](CoreResult<CoreCommandOutcome> outcome) {
            if (!outcome.has_value()) {
                finishFlagBatchRun(run, false);
                return;
            }
            run->offset = chunkEnd;
            if (run->offset < run->values.size()) {
                submitFlagBatchChunk(std::move(run));
            } else {
                finishFlagBatchRun(run, true);
            }
        });
    if (!sent) {
        if (sent.error().code == CoreErrorCode::Busy && run->busyRetries < 40) {
            ++run->busyRetries;
            QTimer::singleShot(10, this, [this, run = std::move(run)]() mutable {
                submitFlagBatchChunk(std::move(run));
            });
            return;
        }
        finishFlagBatchRun(run, false);
    }
}

int AppCore::forgetTrackBehaviorForSong(const QString &trackPath, bool includeImportedListens)
{
    const QStringList paths = pathsForSongKeyOfTrack(trackPath);
    if (paths.isEmpty()) return 0;
    if (m_selectedHistory) {
        const auto track = radioSources().trackForPath(trackPath);
        const qint64 occurredAt = QDateTime::currentSecsSinceEpoch();
        QJsonObject body{
            {QStringLiteral("occurred_at"), occurredAt},
            {QStringLiteral("paths"), QJsonArray::fromStringList(paths)},
            {QStringLiteral("include_imported"), includeImportedListens}
        };
        std::vector<std::string> recsUtf8;
        if (track.localCatalogue) {
            const auto &identity = *track.localCatalogue;
            body.insert(QStringLiteral("recording"), identity.recording);
            if (!identity.canonicalRecording.isEmpty()) recsUtf8.push_back(identity.canonicalRecording.toStdString());
            if (!identity.recording.isEmpty()) recsUtf8.push_back(identity.recording.toStdString());
            if (identity.observedRecording != identity.recording) {
                body.insert(QStringLiteral("observed_recording"), identity.observedRecording);
                if (!identity.observedRecording.isEmpty()) recsUtf8.push_back(identity.observedRecording.toStdString());
            }
        }
        if (!recordSelectedHistoryEvent("org.muzaiten.forget-behavior/1", body)) return 0;
        const QString projPath = muzaiten::projections::historyAffinityProjectionPath(*m_selectedHistory);
        if (const auto delta = muzaiten::projections::HistoryAffinityRegistry::deltaFor(projPath)) {
            std::vector<std::string> pathsUtf8;
            pathsUtf8.reserve(static_cast<std::size_t>(paths.size()));
            for (const QString &p : paths) pathsUtf8.push_back(p.toUtf8().toStdString());
            delta->recordForget(pathsUtf8, recsUtf8, occurredAt, includeImportedListens);
        }
        return static_cast<int>(paths.size());
    }
    return m_listenHistory ? m_listenHistory->forgetTrackBehavior(paths, includeImportedListens) : 0;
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

void AppCore::appendRadioBatch(int count, bool automatic)
{
    if (m_shutdownStarted) return;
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
    m_radioTopUpInProgress = true;
    setRadioLoading(true);
    startRadioWork([session, candidatePicks, count, exclude] {
        *candidatePicks = session->nextTracks(count, exclude, [](const QString &path) {
            Track placeholder;
            placeholder.path = path;
            return placeholder;
        });
    }, [this, session, candidatePicks, exclude, requestId, sessionRevision, queueRevision,
        automatic, intent = m_playbackIntent] {
        // A newer radio start owns both the loading indicator and the shared
        // in-progress flag. Its batch may already be running, so an older
        // worker's completion must not clear either one.
        if (requestId != m_radioRequestId) {
            return;
        }
        m_radioTopUpInProgress = false;
        if (automatic && (intent != m_playbackIntent || !automaticAdvanceAllowed())) {
            setRadioLoading(false);
            return;
        }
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

        const auto sources = radioSources();
        auto blockedPaths = m_selectedHistory
            ? QSet<QString>{}
            : sources.flaggedPaths(Database::TrackFlag::NeverRadio);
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
            const Track resolved = m_selectedHistory ? sources.bestCopyForPick(candidate, blockedPaths)
                                                      : resolveRadioPick(candidate.path, blockedPaths);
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
            if (m_queueSession) m_queueSession->beginGeneratedBatch(QStringLiteral("radio"), false);
            m_player->injectTracks(picks);
        }
        saveRadioSessionState();
        setRadioLoading(false);
    });
}

void AppCore::maybeTopUpRadioQueue()
{
    if (m_radioTopUpInProgress || !m_radioSession || m_player == nullptr || !m_player->radioActive()
        || !automaticAdvanceAllowed()) {
        return;
    }
    if (m_radioBatchSize <= 1) {
        return; // pure JIT mode: no queued-ahead rows to keep topped up
    }
    const int remaining = static_cast<int>(m_player->queue().size()) - 1 - m_player->queueIndex();
    if (remaining > m_radioRefillThreshold) {
        return;
    }
    appendRadioBatch(m_radioBatchSize, true);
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
    if (m_stores.legacyBridge()) return QStringLiteral("legacy-delivery-dormant");
    const QString normalized = service.trimmed().toLower();
    if (normalized != QLatin1String("listenbrainz") && normalized != QLatin1String("lastfm")) {
        return QStringLiteral("unknown-service");
    }
    if (m_backfillRunning || m_backfillCredentialPending) {
        return QStringLiteral("already-running");
    }
    m_backfillResumePending = false;
    if (normalized == QLatin1String("listenbrainz")) return startListenBrainzBackfill(true);

    const ScrobbleBackfill::LibraryIndex index = buildLibraryIndex();
    const StoreFile history = legacyHistoryFile();
    const QString username = m_scrobbleSessions->status(ScrobbleDestinationConfig::lastFmId()).account.trimmed();
    const QString apiKey = resolvedLastFmCredentials().first;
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
                              Q_ARG(StoreFile, history),
                              Q_ARG(ScrobbleBackfill::LibraryIndex, index));
    return QStringLiteral("started");
}

QString AppCore::startListenBrainzBackfill(bool manual)
{
    if (m_stores.legacyBridge()) return QStringLiteral("legacy-delivery-dormant");
    using Result = ScrobbleSessions::Result;
    const auto id = ScrobbleDestinationConfig::listenBrainzId();
    const auto permit = m_scrobbleSessions->epoch(id);
    const auto request = ++m_backfillRequest;
    const auto answer = std::make_shared<QString>(QStringLiteral("checking-credentials"));
    m_backfillCredentialPending = true;
    emit backfillStatusChanged();
    m_scrobbleSessions->read(id, [this, id, answer, manual, request, permit](Result result, QByteArrayView token) {
        if (request != m_backfillRequest || m_shutdownStarted) return;
        m_backfillCredentialPending = false;
        if (!scrobbleCurrent(permit)) {
            emit backfillStatusChanged();
            if (std::exchange(m_backfillResumePending, false)
                && !m_scrobbleSessions->busy(id) && !m_removingScrobblers.contains(id)) {
                maybeAutoResumeListenBrainzBackfill();
            }
            return;
        }
        if (result != Result::Ok) {
            *answer = result == Result::Missing ? QStringLiteral("missing-credentials")
                                                : QStringLiteral("credential-storage-unavailable");
            if (manual) {
                m_backfillStatus = BackfillStatus{};
                m_backfillStatus.service = ListenHistoryStore::ListenBrainz;
                m_backfillStatus.lastMessage = result == Result::Missing
                    ? QStringLiteral("Set a ListenBrainz token first")
                    : QStringLiteral("ListenBrainz credential storage is unavailable. Check the Scrobblers panel.");
            }
            emit backfillStatusChanged();
            return;
        }
        if (manual) setBackfillMeta(ScrobbleBackfill::CanceledMetaKey, {});
        m_backfillRunning = true;
        m_backfillStatus = BackfillStatus{};
        m_backfillStatus.service = ListenHistoryStore::ListenBrainz;
        m_backfillStatus.running = true;
        emit backfillStatusChanged();
        auto *worker = m_scrobbleBackfill;
        QMetaObject::invokeMethod(worker,
            [worker, token = QString::fromUtf8(token), history = legacyHistoryFile(), index = buildLibraryIndex(), permit] {
                worker->startListenBrainzImport(token, history, index, permit);
            }, Qt::QueuedConnection);
        *answer = QStringLiteral("started");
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
        setBackfillMeta(ScrobbleBackfill::CanceledMetaKey, QStringLiteral("1"));
    }
    if (wasCredentialPending) {
        emit backfillStatusChanged();
    }
    QMetaObject::invokeMethod(m_scrobbleBackfill, "abort", Qt::QueuedConnection);
}

QString AppCore::resetBackfill(const QString &service)
{
    const QString normalized = service.trimmed().toLower();
    if (normalized != QLatin1String("listenbrainz") && normalized != QLatin1String("lastfm")) {
        return QStringLiteral("unknown-service");
    }
    // Refuse mid-run or while loading credentials: the worker owns the live
    // cursor/marker, so clearing it now would race the import.
    if (m_backfillRunning || m_backfillCredentialPending) {
        return QStringLiteral("already-running");
    }
    if (!m_listenHistory && !m_delivery) return QStringLiteral("history-unavailable");
    if (normalized == QLatin1String("listenbrainz")) {
        setBackfillMeta(ScrobbleBackfill::CompletedMetaKey, {});
        setBackfillMeta(ScrobbleBackfill::CanceledMetaKey, {});
        setBackfillMeta(ScrobbleBackfill::OldestTsMetaKey, {});
    } else {
        setBackfillMeta(ScrobbleBackfill::LastFmSyncedMetaKey, {});
    }
    return QStringLiteral("reset");
}

void AppCore::maybeAutoResumeListenBrainzBackfill()
{
    if (m_shutdownStarted) return;
    if (m_demo) return;
    if (m_backfillRunning || m_backfillCredentialPending || !canResumeListenBrainzBackfill()) return;
    qInfo("scrobble-backfill: resuming interrupted ListenBrainz import");
    startListenBrainzBackfill(false);
}

namespace {
void applyReleaseArtwork(Track &track, const QString &albumKey, bool isPublic,
                         const ExtensionCatalogue::Artwork &art)
{
    if (albumKey.isEmpty() || (!track.extensionAlbumKey.isEmpty() && track.extensionAlbumKey != albumKey)
        || (!isPublic && (track.isPublicExtensionListing() || track.extensionConnectionId.isEmpty()))) return;
    if (mergeExtensionArtwork(track, art.ref, art.sha256 ? QString::fromLatin1(art.sha256->toHex()) : QString{},
            art.width.value_or(0), art.height.value_or(0), art.provisional, false,
            isPublic && !track.isPublicExtensionListing(), false)) {
        track.extensionAlbumKey = albumKey;
    }
}

AppCore::PlayItemClass classifyCataloguePlayItemClass(ExtensionCatalogue::SubjectKind kind,
                                                      const QString &collectionKind,
                                                      bool isDynamic)
{
    if (isDynamic || collectionKind == QLatin1String("generated")
        || kind == ExtensionCatalogue::SubjectKind::Playlist) {
        return AppCore::PlayItemClass::Collection;
    }
    return AppCore::PlayItemClass::Item;
}
} // namespace

std::optional<AppCore::PlayIntent> AppCore::parsePlayIntent(const QString &value)
{
    const QString norm = value.trimmed().toLower();
    if (norm.isEmpty() || norm == QLatin1String("default")) return PlayIntent::Default;
    if (norm == QLatin1String("append")) return PlayIntent::Append;
    if (norm == QLatin1String("replace")) return PlayIntent::Replace;
    return std::nullopt;
}

QString AppCore::queuePlayItemsMode() const
{
    if (!m_state) return QStringLiteral("append");
    const QString mode = m_state->setting(QStringLiteral("queue.play.items"), QStringLiteral("append"))
                             .trimmed().toLower();
    return mode == QLatin1String("replace") ? QStringLiteral("replace") : QStringLiteral("append");
}

QString AppCore::queuePlayCollectionsMode() const
{
    if (!m_state) return QStringLiteral("replace");
    const QString mode = m_state->setting(QStringLiteral("queue.play.collections"), QStringLiteral("replace"))
                             .trimmed().toLower();
    return mode == QLatin1String("append") ? QStringLiteral("append") : QStringLiteral("replace");
}

QJsonObject AppCore::queuePlayConfigJson() const
{
    return {
        {QStringLiteral("items"), queuePlayItemsMode()},
        {QStringLiteral("collections"), queuePlayCollectionsMode()},
    };
}

AppCore::QueuePlacement AppCore::resolvePlayPlacement(PlayItemClass itemClass, PlayIntent intent,
                                                      bool singleTrack) const
{
    QString mode;
    switch (intent) {
    case PlayIntent::Append:
        mode = QStringLiteral("append");
        break;
    case PlayIntent::Replace:
        mode = QStringLiteral("replace");
        break;
    case PlayIntent::Default:
        mode = itemClass == PlayItemClass::Item ? queuePlayItemsMode() : queuePlayCollectionsMode();
        break;
    }
    if (mode == QLatin1String("replace")) {
        return QueuePlacement::Replace;
    }
    return singleTrack ? QueuePlacement::Play : QueuePlacement::Append;
}

void AppCore::submitCatalogueAction(ExtensionCatalogue::ActionSelection selection, QJsonObject input,
    std::function<void(QJsonObject)> reply, PlayIntent intent)
{
    using namespace ExtensionCatalogue;
    using enum Component::Action;
    const auto reject = [reply](const QString &message) { reply({{QStringLiteral("error"), message}}); };
    const auto checked = m_extensions->checkedCatalogueAction(selection);
    if (m_shutdownStarted || !checked) return reject(QStringLiteral("Catalogue action is stale or unavailable."));
    if (const auto error = queuePrecondition({{QStringLiteral("revision"), static_cast<qint64>(selection.revision)}});
        !error.isEmpty()) return reject(error);
    if (checked->component.action != Invoke && !input.isEmpty())
        return reject(QStringLiteral("Unexpected catalogue action input."));
    if (checked->component.action == Rate || checked->component.action == Prefer) {
        if (!m_selectedHistory || !checked->item.isTrackLike() || checked->item.isBatchWrapper())
            return reject(QStringLiteral("Catalogue annotations need an accepted Core recording."));
        const auto core = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath());
        if (!core) return reject(QStringLiteral("Core recordings are unavailable."));
        const auto routing = serviceRouting();
        const auto recording = resolveCatalogueItemObservation(
            *core, *routing, selection.session, checked->item,
            muzaiten::musicdata::RecordKind::Recording);
        if (!recording || recording->empty()) return reject(QStringLiteral("Unknown Core recording."));
        Track target;
        if (auto projected = projectTrackFromItem(selection.session.extension, selection.session.connection.id,
                                                  routing.get(), checked->item, false)) {
            target = std::move(*projected);
        } else {
            target.path = MediaRef{selection.session.extension, checked->item.source.ref.key}.toUri();
            applyEffectiveCatalogueScope(target, routing.get(), selection.session.extension,
                                         selection.session.connection.id, checked->item.source, /*playable=*/true);
        }
        return editPortableAnnotation(target, QString::fromStdString(*recording), checked->component.preference,
                                      checked->component.rating, reply);
    }

    const auto submitTracks = [this, selection, reply, reject](QVector<Track> tracks, QueuePlacement placement,
                                                               bool play = false,
                                                               std::optional<DynamicQueueContinuation> continuation = {}) {
        if (m_shutdownStarted || (placement != QueuePlacement::Replace && selection.revision != m_player->queueRevision()))
            return reject(QStringLiteral("Queue changed before the catalogue action completed."));
        if (tracks.isEmpty()) return reject(QStringLiteral("Catalogue item has no playable source."));
        if (placement != QueuePlacement::Replace) {
            if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
            m_queueSession->setPlaylistMirrorSuppressed(true);
        }
        QScopedValueRollback setting(m_settingDynamicQueue, placement == QueuePlacement::Replace && continuation.has_value());
        auto receipt = submitQueueTracks(tracks, placement, play);
        m_queueSession->setPlaylistMirrorSuppressed(false);
        if (placement == QueuePlacement::Replace) {
            if (continuation && !m_player->queue().isEmpty()) {
                installDynamicQueueContinuation(std::move(*continuation));
            } else {
                clearDynamicQueueContinuation();
            }
        }
        receipt.insert(QStringLiteral("status"), ipcStatus());
        reply(receipt);
    };

    const auto enqueue = [submitTracks, selection, reject, item = checked->item,
                          routing = serviceRouting()](QueuePlacement placement, bool play = false) {
        auto track = projectTrackFromItem(selection.session.extension, selection.session.connection.id,
                                          routing.get(), item, true);
        if (!track) return reject(QStringLiteral("Catalogue item has no playable source."));
        submitTracks({std::move(*track)}, placement, play);
    };

    if (checked->component.action == Invoke) {
        const bool isStartRadio = checked->component.target == QLatin1String("start-radio");
        const bool isPlayCollection = checked->component.target == QLatin1String("play-collection");
        const auto actionSession = selection.session;
        const auto subjectRef = checked->item.source.ref;
        const auto subjectKind = checked->item.kind;
        const auto subjectArtwork = checked->item.artwork;
        const auto routing = serviceRouting();
        const bool publicArt = isEffectivePublicCatalogueSource(*routing, actionSession.extension, checked->item.source)
            && isPublicCatalogueSubject(routing->declaredServices(actionSession.extension), checked->item);
        m_extensions->invokeCatalogueAction(std::move(selection), std::move(input),
            [this, submitTracks, enqueue, reply, isStartRadio, isPlayCollection, actionSession, subjectRef, subjectKind,
             subjectArtwork, publicArt, intent,
             revision = m_player->queueRevision(), playing = m_player->currentOccurrenceId(),
             extId = actionSession.extension, connId = actionSession.connection.id](QJsonObject result) {
                if (isStartRadio && (m_shutdownStarted || revision != m_player->queueRevision()
                    || playing != m_player->currentOccurrenceId()))
                    return reply({{QStringLiteral("error"), QStringLiteral("Queue changed before radio started.")}});
                const auto queue = result.value(QStringLiteral("queue"));
                const bool isEnqueue = queue == QLatin1String("enqueue");
                const bool isPlayNext = queue == QLatin1String("play-next");
                const bool isPlayNow = queue == QLatin1String("play-now");
                if (!isEnqueue && !isPlayNext && !isPlayNow) return reply(std::move(result));
                const auto rawItems = result.value(QStringLiteral("items")).toArray();
                if (rawItems.isEmpty()) {
                    if (isEnqueue) return enqueue(QueuePlacement::Append, false);
                    if (isPlayNext) return enqueue(QueuePlacement::Next, false);
                    const auto itemClass = classifyCataloguePlayItemClass(
                        subjectKind,
                        result.value(QStringLiteral("collection_kind")).toString(),
                        result.value(QStringLiteral("is_dynamic")).toBool());
                    const auto placement = isStartRadio
                        ? QueuePlacement::Replace
                        : resolvePlayPlacement(itemClass, intent, itemClass == PlayItemClass::Item);
                    return enqueue(placement, true);
                }
                QVector<Track> tracks;
                tracks.reserve(rawItems.size());
                const auto actionRouting = serviceRouting();
                for (const auto &entry : rawItems) {
                    const auto obj = entry.toObject();
                    const QString itemKey = obj.value(QStringLiteral("item")).toString();
                    Track track;
                    track.title = obj.value(QStringLiteral("title")).toString().trimmed();
                    if (itemKey.isEmpty() || track.title.isEmpty()) continue;
                    track.path = MediaRef{extId, itemKey}.toUri();
                    const QString itemScope = obj.value(QStringLiteral("scope")).toString().trimmed();
                    const QString itemService = obj.value(QStringLiteral("service")).toString().trimmed();
                    const QString itemListing = obj.value(QStringLiteral("listing")).toString().trimmed();
                    if (!itemListing.isEmpty()) track.extensionListingId = itemListing;
                    applyEffectiveActionItemScope(track, actionRouting.get(), extId, connId,
                                                  itemScope, itemService, itemKey, itemListing);
                    track.artistName = obj.value(QStringLiteral("artist")).toString().trimmed();
                    track.albumArtistName = obj.value(QStringLiteral("album_artist")).toString().trimmed();
                    track.albumTitle = obj.value(QStringLiteral("album")).toString().trimmed();
                    track.date = obj.value(QStringLiteral("date")).toString().trimmed();
                    track.codec = obj.value(QStringLiteral("codec")).toString().trimmed();
                    track.durationMs = std::max<qint64>(0, obj.value(QStringLiteral("duration_ms")).toInteger());
                    track.trackNumber = std::max(0, obj.value(QStringLiteral("track_number")).toInt());
                    track.discNumber = std::max(0, obj.value(QStringLiteral("disc_number")).toInt());
                    track.sampleRateHz = std::max(0, obj.value(QStringLiteral("sample_rate_hz")).toInt());
                    track.bitDepth = std::max(0, obj.value(QStringLiteral("bit_depth")).toInt());
                    track.channels = std::max(0, obj.value(QStringLiteral("channels")).toInt());
                    const QString likeStatus = obj.value(QStringLiteral("like_status")).toString().trimmed().toLower();
                    if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
                        || likeStatus == QLatin1String("indifferent")) {
                        track.extensionLikeStatus = likeStatus;
                    }
                    track.extensionAlbumKey = obj.value(QStringLiteral("album_key")).toString().trimmed();
                    track.extensionArtistKey = obj.value(QStringLiteral("artist_key")).toString().trimmed();
                    const QString isrc = obj.value(QStringLiteral("isrc")).toString().trimmed();
                    if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
                        track.isrc = isrc;
                    if (const auto art = obj.value(QStringLiteral("artwork")).toObject(); !art.isEmpty()) {
                        track.extensionArtworkRef = art.value(QStringLiteral("ref")).toString();
                        track.extensionArtworkSha256 = art.value(QStringLiteral("sha256")).toString();
                        track.extensionArtworkWidth = std::max(0, art.value(QStringLiteral("w")).toInt());
                        track.extensionArtworkHeight = std::max(0, art.value(QStringLiteral("h")).toInt());
                        track.extensionArtworkProvisional = art.value(QStringLiteral("provisional")).isBool()
                            && art.value(QStringLiteral("provisional")).toBool();
                    }
                    if (isPlayCollection && subjectKind == SubjectKind::Release && subjectArtwork) {
                        applyReleaseArtwork(track, subjectRef.key, publicArt, *subjectArtwork);
                    }
                    tracks.append(std::move(track));
                }
                QueuePlacement placement = QueuePlacement::Append;
                if (isPlayNext) {
                    placement = QueuePlacement::Next;
                } else if (isPlayNow) {
                    if (isStartRadio) {
                        placement = QueuePlacement::Replace;
                    } else {
                        const auto itemClass = classifyCataloguePlayItemClass(
                            subjectKind,
                            result.value(QStringLiteral("collection_kind")).toString(),
                            result.value(QStringLiteral("is_dynamic")).toBool());
                        placement = resolvePlayPlacement(itemClass, intent,
                                                         tracks.size() == 1 && itemClass == PlayItemClass::Item);
                    }
                }
                std::optional<DynamicQueueContinuation> cont;
                const QString nextWire = result.value(QStringLiteral("next")).toString();
                if (placement == QueuePlacement::Replace && !nextWire.isEmpty() && !subjectRef.key.isEmpty()) {
                    const auto seeded = m_extensions->seedDetailContinuationCursor(
                        m_dynamicQueueOwner, actionSession, subjectRef, subjectKind, 50, nextWire,
                        isStartRadio ? QJsonObject{} : result);
                    if (!seeded.isNull()) {
                        DynamicQueueContinuation c;
                        c.extensionId = extId;
                        c.connection = actionSession.connection;
                        c.detailRef = subjectRef;
                        c.detailKind = subjectKind;
                        c.nextCursor = seeded;
                        c.limit = 50;
                        c.kind = isStartRadio || result.value(QStringLiteral("is_dynamic")).toBool()
                            ? QStringLiteral("generated")
                            : result.value(QStringLiteral("collection_kind")).toString(QStringLiteral("unknown"));
                        cont = std::move(c);
                    }
                }
                if (isStartRadio && placement == QueuePlacement::Replace) {
                    const QString seed = MediaRef{extId, subjectRef.key}.toUri();
                    return reply(installServiceRadio(std::move(tracks), seed, actionSession, std::move(cont)));
                }
                submitTracks(std::move(tracks), placement, isPlayNow, std::move(cont));
            });
        return;
    }
    const auto action = checked->component.action;
    if (action == Enqueue) {
        enqueue(QueuePlacement::Append, false);
    } else if (action == PlayNext) {
        enqueue(QueuePlacement::Next, false);
    } else {
        const auto itemClass = classifyCataloguePlayItemClass(checked->item.kind, {}, false);
        const auto placement = resolvePlayPlacement(itemClass, intent, itemClass == PlayItemClass::Item);
        enqueue(placement, true);
    }
}

void AppCore::submitDirectCatalogueAction(ExtensionCatalogue::DirectActionSelection selection,
    std::function<void(QJsonObject)> reply, QString observedRevision, PlayIntent intent)
{
    using namespace ExtensionCatalogue;
    const auto reject = [reply](const QString &message) { reply({{QStringLiteral("error"), message}}); };
    if (m_shutdownStarted || !m_extensions) return reject(QStringLiteral("Catalogue runtime is unavailable."));

    const auto directRouting = serviceRouting();
    const auto trackFromItem = [directRouting](const Session &session, const Item &item) -> std::optional<Track> {
        return projectTrackFromItem(session.extension, session.connection.id, directRouting.get(), item, true);
    };

    const auto submitTracks = [this, reply, reject](QVector<Track> tracks, QueuePlacement placement,
                                                    bool play = false,
                                                    int startIndex = 0,
                                                    std::optional<DynamicQueueContinuation> continuation = {},
                                                    const QJsonObject &observed = {}, const QStringList &keys = {},
                                                    const QVector<qsizetype> &sourceRows = {}) {
        if (m_shutdownStarted) return reject(QStringLiteral("Runtime is shutting down."));
        if (tracks.isEmpty()) return reject(QStringLiteral("Selected items have no playable source."));
        if (placement == QueuePlacement::Replace && !m_queueSession->detachObservedQueue())
            return reject(QStringLiteral("Could not save the playlist draft."));
        if (placement != QueuePlacement::Replace) {
            if (!m_queueSession->hasObservedLink()) m_queueSession->markQueueAsSpontaneous();
            m_queueSession->setPlaylistMirrorSuppressed(true);
        }
        QScopedValueRollback setting(m_settingDynamicQueue, placement == QueuePlacement::Replace && continuation.has_value());
        auto receipt = submitQueueTracks(tracks, placement, play, startIndex);
        if (placement == QueuePlacement::Replace && !observed.isEmpty()) {
            m_queueSession->linkObserved(observed, keys, sourceRows);
        }
        m_queueSession->setPlaylistMirrorSuppressed(false);
        if (placement == QueuePlacement::Replace) {
            if (continuation && !m_player->queue().isEmpty()) {
                installDynamicQueueContinuation(std::move(*continuation));
            } else {
                clearDynamicQueueContinuation();
            }
        }
        receipt.insert(QStringLiteral("status"), ipcStatus());
        reply(receipt);
    };

    if (selection.action == QLatin1String("play_now")
        || selection.action == QLatin1String("play_next")
        || selection.action == QLatin1String("enqueue")) {
        const auto resolved = m_extensions->resolveDirectCatalogueItems(selection);
        if (!resolved || resolved->isEmpty())
            return reject(QStringLiteral("Selected items are stale or unavailable."));
        QVector<Track> tracks;
        tracks.reserve(resolved->size());
        int mappedStart = 0;
        QStringList occurrenceKeys;
        QVector<qsizetype> sourceRows;
        for (int i = 0; i < resolved->size(); ++i) {
            if (auto t = trackFromItem(selection.session, resolved->at(i))) {
                if (i == selection.startIndex) mappedStart = static_cast<int>(tracks.size());
                occurrenceKeys.append(resolved->at(i).occurrenceKey);
                sourceRows.append(i < selection.items.size() ? selection.items.at(i).row.value_or(-1) : -1);
                tracks.append(std::move(*t));
            }
        }
        const bool isPlayNow = selection.action == QLatin1String("play_now");
        QueuePlacement placement = QueuePlacement::Append;
        if (selection.action == QLatin1String("play_next")) {
            placement = QueuePlacement::Next;
        } else if (isPlayNow) {
            const bool isGenerated = selection.continuationDynamic
                || selection.collectionKind == QLatin1String("generated");
            const bool isPlaylistDetail = selection.detail
                && selection.continuationDetailKind == SubjectKind::Playlist;
            const bool isLikedCollection = !selection.detail
                && tracks.size() > 1
                && selection.continuationDestination.compare(QLatin1String("liked"), Qt::CaseInsensitive) == 0;
            const PlayItemClass itemClass = (isGenerated || isPlaylistDetail || isLikedCollection)
                ? PlayItemClass::Collection
                : PlayItemClass::Item;
            const bool singleTrack = tracks.size() == 1 && itemClass == PlayItemClass::Item;
            placement = resolvePlayPlacement(itemClass, intent, singleTrack);
        }
        std::optional<DynamicQueueContinuation> cont;
        if (placement == QueuePlacement::Replace && !selection.continuationNext.isNull()) {
            const auto forkedCursor = m_extensions->forkCatalogueCursor(
                m_dynamicQueueOwner, selection.route, selection.detail, selection.continuationNext);
            if (!forkedCursor.isNull()) {
                DynamicQueueContinuation c;
                c.extensionId = selection.session.extension;
                c.connection = selection.session.connection;
                c.destination = selection.continuationDestination;
                c.search = selection.continuationSearch;
                c.detailRef = selection.continuationDetailRef;
                c.detailKind = selection.continuationDetailKind;
                c.nextCursor = forkedCursor;
                c.limit = std::clamp(selection.continuationLimit, 1, 200);
                c.kind = selection.continuationDynamic ? QStringLiteral("generated") : selection.collectionKind;
                if (c.kind.isEmpty()) c.kind = QStringLiteral("unknown");
                cont = std::move(c);
            }
        }
        QJsonObject observed;
        if (placement == QueuePlacement::Replace && selection.detail && !observedRevision.isEmpty() && selection.continuationDetailRef
            && selection.continuationDetailKind == SubjectKind::Playlist) {
            const auto &ref = *selection.continuationDetailRef;
            const auto provider = ObservedPlayback::activeProvider(*directRouting, selection.session.extension);
            if (provider && provider->activeConnectionId == selection.session.connection.id)
                observed = ObservedPlaylists(m_stores.profile()).lookup(ref.service, provider->activeAccountId, ref.key);
            if (observed.value(QStringLiteral("extension")).toString() != selection.session.extension
                || observed.value(QStringLiteral("latest_observation")) != observedRevision)
                observed = {};
            if (cont && !observed.isEmpty() && cont->kind != QLatin1String("generated")) {
                cont->observedId = observed.value(QStringLiteral("id")).toString();
                cont->observedRevision = observedRevision;
                cont->observedSession = selection.session;
            }
            // A row coordinate proves identity only in the selected source revision.
            if (observed.value(QStringLiteral("revision")) != observedRevision && occurrenceKeys.contains(QString{}))
                observed = {};
        }
        submitTracks(std::move(tracks), placement, isPlayNow, mappedStart, std::move(cont), observed, occurrenceKeys, sourceRows);
        return;
    }

    const auto session = selection.session;
    const bool isStartRadio = selection.action == QLatin1String("start-radio");
    const bool isPlayCollection = selection.action == QLatin1String("play-collection");
    const Reference subjectRef = selection.items.isEmpty() ? Reference{} : selection.items.first().subject;
    SubjectKind subjectKind = (subjectRef.item == QLatin1String("release")
                               || subjectRef.item == QLatin1String("release_group")
                               || subjectRef.item == QLatin1String("album"))
        ? SubjectKind::Release
        : (subjectRef.item == QLatin1String("artist")
               ? SubjectKind::Artist
               : ((subjectRef.item == QLatin1String("recording") || subjectRef.item == QLatin1String("track"))
                      ? SubjectKind::Recording
                      : SubjectKind::Playlist));
    bool publicArt = false;
    std::optional<ExtensionCatalogue::Artwork> subjectArtwork;
    if (const auto resolvedSubject = m_extensions->resolveDirectCatalogueItems(selection);
        resolvedSubject && !resolvedSubject->isEmpty()) {
        subjectKind = resolvedSubject->first().kind;
        subjectArtwork = resolvedSubject->first().artwork;
        const auto routing = serviceRouting();
        publicArt = isEffectivePublicCatalogueSource(*routing, session.extension, resolvedSubject->first().source)
            && isPublicCatalogueSubject(routing->declaredServices(session.extension), resolvedSubject->first());
    } else if (selection.detail) {
        subjectKind = selection.continuationDetailKind;
    }
    m_extensions->invokeDirectCatalogueAction(std::move(selection),
        [this, submitTracks, reply, isStartRadio, isPlayCollection, session, subjectRef, subjectKind,
         subjectArtwork, publicArt, intent,
         revision = m_player->queueRevision(), playing = m_player->currentOccurrenceId(),
         extId = session.extension, connId = session.connection.id](QJsonObject result) {
            if (isStartRadio && (m_shutdownStarted || revision != m_player->queueRevision()
                || playing != m_player->currentOccurrenceId()))
                return reply({{QStringLiteral("error"), QStringLiteral("Queue changed before radio started.")}});
            const auto queue = result.value(QStringLiteral("queue"));
            const bool isEnqueue = queue == QLatin1String("enqueue");
            const bool isPlayNext = queue == QLatin1String("play-next");
            const bool isPlayNow = queue == QLatin1String("play-now");
            if (!isEnqueue && !isPlayNext && !isPlayNow) return reply(std::move(result));
            const auto rawItems = result.value(QStringLiteral("items")).toArray();
            if (rawItems.isEmpty()) return reply({{QStringLiteral("error"), QStringLiteral("Extension returned no playable tracks.")}});
            QVector<Track> tracks;
            tracks.reserve(rawItems.size());
            const auto actionRouting = serviceRouting();
            for (const auto &entry : rawItems) {
                const auto obj = entry.toObject();
                const QString itemKey = obj.value(QStringLiteral("item")).toString();
                Track track;
                track.title = obj.value(QStringLiteral("title")).toString().trimmed();
                if (itemKey.isEmpty() || track.title.isEmpty()) continue;
                track.path = MediaRef{extId, itemKey}.toUri();
                const QString itemScope = obj.value(QStringLiteral("scope")).toString().trimmed();
                const QString itemService = obj.value(QStringLiteral("service")).toString().trimmed();
                const QString itemListing = obj.value(QStringLiteral("listing")).toString().trimmed();
                if (!itemListing.isEmpty()) track.extensionListingId = itemListing;
                applyEffectiveActionItemScope(track, actionRouting.get(), extId, connId,
                                              itemScope, itemService, itemKey, itemListing);
                track.artistName = obj.value(QStringLiteral("artist")).toString().trimmed();
                track.albumArtistName = obj.value(QStringLiteral("album_artist")).toString().trimmed();
                track.albumTitle = obj.value(QStringLiteral("album")).toString().trimmed();
                track.date = obj.value(QStringLiteral("date")).toString().trimmed();
                track.codec = obj.value(QStringLiteral("codec")).toString().trimmed();
                track.durationMs = std::max<qint64>(0, obj.value(QStringLiteral("duration_ms")).toInteger());
                track.trackNumber = std::max(0, obj.value(QStringLiteral("track_number")).toInt());
                track.discNumber = std::max(0, obj.value(QStringLiteral("disc_number")).toInt());
                track.sampleRateHz = std::max(0, obj.value(QStringLiteral("sample_rate_hz")).toInt());
                track.bitDepth = std::max(0, obj.value(QStringLiteral("bit_depth")).toInt());
                track.channels = std::max(0, obj.value(QStringLiteral("channels")).toInt());
                const QString likeStatus = obj.value(QStringLiteral("like_status")).toString().trimmed().toLower();
                if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
                    || likeStatus == QLatin1String("indifferent")) {
                    track.extensionLikeStatus = likeStatus;
                }
                track.extensionAlbumKey = obj.value(QStringLiteral("album_key")).toString().trimmed();
                track.extensionArtistKey = obj.value(QStringLiteral("artist_key")).toString().trimmed();
                const QString isrc = obj.value(QStringLiteral("isrc")).toString().trimmed();
                if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
                    track.isrc = isrc;
                if (const auto art = obj.value(QStringLiteral("artwork")).toObject(); !art.isEmpty()) {
                    track.extensionArtworkRef = art.value(QStringLiteral("ref")).toString();
                    track.extensionArtworkSha256 = art.value(QStringLiteral("sha256")).toString();
                    track.extensionArtworkWidth = std::max(0, art.value(QStringLiteral("w")).toInt());
                    track.extensionArtworkHeight = std::max(0, art.value(QStringLiteral("h")).toInt());
                    track.extensionArtworkProvisional = art.value(QStringLiteral("provisional")).isBool()
                        && art.value(QStringLiteral("provisional")).toBool();
                }
                if (isPlayCollection && subjectKind == SubjectKind::Release && subjectArtwork) {
                    applyReleaseArtwork(track, subjectRef.key, publicArt, *subjectArtwork);
                }
                tracks.append(std::move(track));
            }
            QueuePlacement placement = QueuePlacement::Append;
            if (isPlayNext) {
                placement = QueuePlacement::Next;
            } else if (isPlayNow) {
                if (isStartRadio) {
                    placement = QueuePlacement::Replace;
                } else {
                    const auto itemClass = classifyCataloguePlayItemClass(
                        subjectKind,
                        result.value(QStringLiteral("collection_kind")).toString(),
                        result.value(QStringLiteral("is_dynamic")).toBool());
                    placement = resolvePlayPlacement(itemClass, intent,
                                                     tracks.size() == 1 && itemClass == PlayItemClass::Item);
                }
            }
            std::optional<DynamicQueueContinuation> cont;
            const QString nextWire = result.value(QStringLiteral("next")).toString();
            if (placement == QueuePlacement::Replace && !nextWire.isEmpty() && !subjectRef.key.isEmpty()) {
                const auto seeded = m_extensions->seedDetailContinuationCursor(
                    m_dynamicQueueOwner, session, subjectRef, subjectKind, 50, nextWire,
                    isStartRadio ? QJsonObject{} : result);
                if (!seeded.isNull()) {
                    DynamicQueueContinuation c;
                    c.extensionId = extId;
                    c.connection = session.connection;
                    c.detailRef = subjectRef;
                    c.detailKind = subjectKind;
                    c.nextCursor = seeded;
                    c.limit = 50;
                    c.kind = isStartRadio || result.value(QStringLiteral("is_dynamic")).toBool()
                        ? QStringLiteral("generated")
                        : result.value(QStringLiteral("collection_kind")).toString(QStringLiteral("unknown"));
                    cont = std::move(c);
                }
            }
            if (isStartRadio && placement == QueuePlacement::Replace) {
                const QString seed = MediaRef{extId, subjectRef.key}.toUri();
                return reply(installServiceRadio(std::move(tracks), seed, session, std::move(cont)));
            }
            submitTracks(std::move(tracks), placement, isPlayNow, 0, std::move(cont));
        });
}

namespace {
void assignExtensionIdentity(Track &track, const muzaiten::domain::CoreStore *core,
                             const std::string &recording, const std::string &listing)
{
    using muzaiten::domain::AliasRelation;
    LocalCatalogueIdentity identity;
    identity.recording = QString::fromStdString(recording);
    identity.observedRecording = identity.recording;
    identity.canonicalRecording = identity.recording;
    if (core) {
        const auto canonical = core->canonical(AliasRelation::SameAs, recording);
        if (canonical && !canonical->canonical.empty())
            identity.canonicalRecording = QString::fromStdString(canonical->canonical);
    }
    track.localCatalogue = std::move(identity);
    if (!listing.empty()) track.extensionListingId = QString::fromStdString(listing);
}
}

std::expected<AppCore::ExtensionAdmission, QString> AppCore::prepareExtensionAdmission(Track track)
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner)
        return std::unexpected(QStringLiteral("Core extension track admission is unavailable"));

    const auto routing = serviceRouting();
    std::optional<MediaRef> ref;
    ServiceRouteResult route;
    if (track.hasServiceSource()) {
        route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status == ServiceRouteResult::Status::Routed) ref = MediaRef::fromUri(route.uri);
    }
    if (!ref) ref = MediaRef::fromUri(track.path);
    if (!ref) return std::unexpected(QStringLiteral("Track is not a valid extension media item"));
    track.path = ref->toUri();

    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return std::unexpected(QStringLiteral("Core store is unavailable"));
    const auto match = resolveExtensionObservation(*core, *routing, track);
    if (match.collisionRefused) return std::unexpected(QStringLiteral("observation_identity_collision"));

    auto owner = extensionTrackOwnerKey(track, routing.get(), &route);
    if (match.found()) {
        using enum ExtensionCatalogue::ObservationScope;
        if (match.scope == Public) {
            if (!owner || !owner->valid()) {
                owner = ExtensionTrackOwnerKey{track.path, Public, ref->extensionId, {}};
            }
        } else if (!owner || owner->isPublic()) {
            Track accountTrack = track;
            accountTrack.extensionListing.reset();
            if (accountTrack.extensionConnectionId.isEmpty() && !match.account.isEmpty()
                && match.account != QLatin1String("media")
                && match.account != ExtensionCatalogue::extensionOwnerAccountToken) {
                accountTrack.extensionConnectionId = match.account;
            }
            owner = extensionTrackOwnerKey(accountTrack, routing.get());
        }
        assignExtensionIdentity(track, &*core, match.recordingId, match.listingId);
        return ExtensionAdmission{std::move(track), std::move(owner), {}};
    }
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
        const auto recording = track.localCatalogue->recording.toStdString();
        if (const auto held = core->find(recording); held && *held) {
            assignExtensionIdentity(track, &*core, recording, track.extensionListingId.toStdString());
            return ExtensionAdmission{std::move(track), std::move(owner), {}};
        }
    }
    if (!m_extensions) return std::unexpected(QStringLiteral("Extension host is unavailable"));
    auto prepared = m_extensions->prepareExtensionTrackObservation(track);
    if (!prepared) return std::unexpected(prepared.error());
    if (const auto *selection = prepared->selection()) {
        const auto scope = selection->effectiveScope();
        owner = ExtensionTrackOwnerKey{track.path, scope, ref->extensionId,
            scope == ExtensionCatalogue::ObservationScope::Public ? QString{} : selection->subjectIdentity().account};
    }
    return ExtensionAdmission{std::move(track), std::move(owner), std::move(*prepared)};
}

void AppCore::patchAdmittedExtensionTrack(const ExtensionAdmission &admission)
{
    if (m_player && admission.owner && admission.owner->valid() && admission.track.localCatalogue)
        m_player->patchExtensionIdentity(*admission.owner, *admission.track.localCatalogue, admission.track.extensionListingId);
}

void AppCore::admitExtensionTracks(QObject *requester, QVector<Track> tracks, LocalFileAdmissionReply reply,
    std::function<bool()> cancelled)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    const QPointer<QObject> interest(requester ? requester : this);
    auto failImmediate = [interest, &reply](const QString &message) {
        if (interest && reply) reply({{}, message});
    };
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner) {
        failImmediate(QStringLiteral("Core extension track admission is unavailable"));
        return;
    }
    if (tracks.isEmpty()) {
        if (interest && reply) reply({});
        return;
    }
    if (tracks.size() > 5000) {
        failImmediate(QStringLiteral("Too many extension tracks requested for admission"));
        return;
    }

    struct State {
        QVector<Track> tracks;
        QVector<LocalFileAdmissionItem> items;
        qsizetype next = 0;
        std::function<bool()> cancelled;
        LocalFileAdmissionReply reply;
        QPointer<QObject> interest;
        std::optional<DomainRequest> activeRequest;
        QMetaObject::Connection cancelWatcher;
        ~State() {
            if (cancelWatcher) QObject::disconnect(cancelWatcher);
        }
    };
    auto state = std::make_shared<State>();
    state->tracks = std::move(tracks);
    state->items.resize(state->tracks.size());
    state->cancelled = std::move(cancelled);
    state->reply = std::move(reply);
    state->interest = interest;

    auto step = std::make_shared<std::function<void()>>();
    std::weak_ptr<std::function<void()>> weakStep = step;
    auto finish = [state, weakStep](LocalFileAdmissionResult res) {
        if (state->cancelWatcher) {
            QObject::disconnect(state->cancelWatcher);
            state->cancelWatcher = {};
        }
        state->activeRequest.reset();
        auto done = std::move(state->reply);
        auto reqInterest = state->interest;
        if (auto live = weakStep.lock()) {
            *live = nullptr;
        }
        if (reqInterest && done) {
            done(std::move(res));
        }
    };

    *step = [this, state, weakStep, finish]() {
        const auto isCancelled = [&]() {
            return m_shutdownStarted || (state->cancelled && state->cancelled());
        };
        if (isCancelled()) {
            finish({{}, QStringLiteral("Cancelled")});
            return;
        }
        while (state->next < state->tracks.size()) {
            if (isCancelled()) {
                finish({{}, QStringLiteral("Cancelled")});
                return;
            }
            const qsizetype idx = state->next++;
            state->items[idx].path = state->tracks.at(idx).path;
            auto prepared = prepareExtensionAdmission(state->tracks.at(idx));
            if (isCancelled()) {
                finish({{}, QStringLiteral("Cancelled")});
                return;
            }
            if (!prepared) {
                state->items[idx].error = prepared.error();
                continue;
            }
            if (!prepared->command) {
                patchAdmittedExtensionTrack(*prepared);
                state->items[idx].track = std::move(prepared->track);
                continue;
            }
            auto liveStep = weakStep.lock();
            CoreCommand command{QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                std::move(*prepared->command), {}};
            prepared->command.reset();
            const auto sent = m_catalogueOwner->submit(this, std::move(command),
                [this, state, liveStep, finish, idx, prepared = std::move(*prepared)](CoreResult<CoreCommandOutcome> outcome) mutable {
                    if (state->cancelWatcher) {
                        QObject::disconnect(state->cancelWatcher);
                        state->cancelWatcher = {};
                    }
                    state->activeRequest.reset();
                    if (m_shutdownStarted || (state->cancelled && state->cancelled())) {
                        finish({{}, QStringLiteral("Cancelled")});
                        return;
                    }
                    if (!outcome) {
                        state->items[idx].error = QString::fromStdString(outcome.error().detail);
                    } else if (!outcome->observation || outcome->observation->subject.empty()) {
                        state->items[idx].error = QStringLiteral("Extension recording was not returned after admission");
                    } else if (const auto admittedCore = CoreStore::open(m_selectedHistory->corePath())) {
                        const auto &obs = *outcome->observation;
                        assignExtensionIdentity(prepared.track, &*admittedCore, obs.subject, obs.listing);
                        patchAdmittedExtensionTrack(prepared);
                        state->items[idx].track = std::move(prepared.track);
                    } else {
                        state->items[idx].error = QStringLiteral("Core store is unavailable");
                    }
                    if (liveStep && *liveStep) (*liveStep)();
                });
            if (!sent) {
                state->items[idx].error = QString::fromStdString(sent.error().detail);
                continue;
            }
            state->activeRequest = *sent;
            if (state->cancelled) {
                if (state->cancelled()) {
                    state->activeRequest->cancel();
                } else if (m_player != nullptr) {
                    state->cancelWatcher = QObject::connect(m_player, &PlayerCore::queueChanged, this, [state]() {
                        if (state->activeRequest && state->cancelled && state->cancelled()) {
                            state->activeRequest->cancel();
                        }
                    });
                }
            }
            return;
        }
        finish({std::move(state->items), {}});
    };
    (*step)();
}

void AppCore::admitLocalFiles(QObject *requester, QStringList paths, LocalFileAdmissionReply reply,
    std::function<bool()> cancelled)
{
    using namespace muzaiten::domain;
    const QPointer<QObject> interest(requester ? requester : this);
    auto failImmediate = [interest, &reply](const QString &message) {
        if (interest && reply) reply({{}, message});
    };
    if (m_shutdownStarted || !m_selectedHistory || !m_catalogueOwner) {
        failImmediate(QStringLiteral("Core local file admission is unavailable"));
        return;
    }
    if (paths.isEmpty()) {
        if (interest && reply) reply({});
        return;
    }
    if (paths.size() > 5000) {
        failImmediate(QStringLiteral("Too many local files requested for admission"));
        return;
    }

    struct PreparedItem {
        QString requestedPath{};
        QString cleanedPath{};
        std::optional<Track> resolvedTrack{};
        std::optional<AdmitAdHocLocalFile> command{};
        std::optional<Track> readTrack{};
        QString error{};
    };

    ++m_activeAdHocAdmissions;
    auto shutdownCancel = m_adHocAdmissionCancel;
    const auto isCancelled = [shutdownCancel, cancelled = std::move(cancelled)]() {
        return (shutdownCancel && shutdownCancel->load(std::memory_order_acquire))
            || (cancelled && cancelled());
    };
    auto finishRequest = [this, interest, reply = std::move(reply)](LocalFileAdmissionResult result) mutable {
        Q_ASSERT(m_activeAdHocAdmissions > 0);
        if (--m_activeAdHocAdmissions == 0) {
            if (auto drained = std::exchange(m_adHocAdmissionsDrained, {})) drained();
        }
        if (interest && reply) reply(std::move(result));
    };

    const auto corePath = m_selectedHistory->corePath();
    const auto enabledRoots = LocalCatalogue::configuredLocalRoots(*m_database, {});

    auto prepared = std::make_shared<std::vector<PreparedItem>>();
    prepared->reserve(static_cast<std::size_t>(paths.size()));
    for (const QString &path : paths) {
        PreparedItem item;
        item.requestedPath = path;
        prepared->push_back(std::move(item));
    }

    auto readWitness = [](const std::string &native,
                          const std::optional<std::vector<std::string>> &roots,
                          QString &error) -> std::optional<ScanReadWitness> {
        const open_how how{O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
        const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, native.c_str(), &how, sizeof how));
        if (fd < 0) {
            const int err = errno;
            error = LocalFileError::classifyOpenError(err, native, roots);
            return std::nullopt;
        }
        struct stat info{};
        const auto witness = ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
        ::close(fd);
        if (!witness || witness->signature.size <= 0) {
            error = LocalFileError::unreadableRegularFileReason();
            return std::nullopt;
        }
        return witness;
    };

    auto applyPersonalRating = [](const CoreStore &core, const CoreInstallation &install,
                                  Track &track, const std::string &subject) {
        if (subject.empty()) return;
        const std::array subjects{subject};
        const auto views = core.personalViews(install.listener, subjects, {});
        if (!views || views->empty()) return;
        const auto &rating = views->front().active;
        if (rating.state == PersonalState::Unobserved) {
            track.hasUserRating = false;
            return;
        }
        track.hasUserRating = rating.state == PersonalState::Set || rating.state == PersonalState::Cleared;
        track.effectiveRating0To100 = rating.score ? static_cast<int>(*rating.score) : Rating::unset;
    };

    (void)QtConcurrent::run([this, life = QPointer(this), corePath, enabledRoots, prepared,
                             isCancelled, readWitness, applyPersonalRating,
                             finishRequest = std::move(finishRequest)]() mutable {
        std::optional<CoreStore> core;
        std::optional<CoreInstallation> install;
        if (auto opened = CoreStore::open(corePath)) {
            if (auto inst = opened->installation()) {
                install = std::move(*inst);
                core.emplace(std::move(*opened));
            }
        }
        TagReader reader;
        for (auto &item : *prepared) {
            if (isCancelled()) break;
            if (item.requestedPath.isEmpty() || TrackJson::publicPath(item.requestedPath) != item.requestedPath
                || isExtensionMedia(item.requestedPath)) {
                item.error = QStringLiteral("invalid local file path.");
                continue;
            }
            const QString cleaned = QDir::cleanPath(QFileInfo(item.requestedPath).absoluteFilePath());
            if (cleaned.isEmpty() || !cleaned.startsWith(u'/') || cleaned.startsWith(QLatin1String("//"))
                || cleaned.contains(QChar::Null)) {
                item.error = QStringLiteral("invalid local file path.");
                continue;
            }
            const std::string native = QFile::encodeName(cleaned).toStdString();
            if (native.empty() || native.size() > 4096 || LocalCatalogue::representablePath(native) != cleaned) {
                item.error = QStringLiteral("file path isn't supported.");
                continue;
            }
            item.cleanedPath = cleaned;
            const auto witness = readWitness(native, enabledRoots, item.error);
            if (!witness) continue;

            if (core && install) {
                Track matched;
                const auto lookup = core->visitLocalCatalogueFile(native, enabledRoots,
                    [&](const LocalDirectoryFile &capture,
                        const std::vector<LocalCatalogueFile::Membership> &memberships) {
                        if (capture.pending || capture.archive.empty() || capture.observed != *witness) return;
                        matched = LocalCatalogue::projectLocalFile(capture, cleaned).first;
                        auto &identity = matched.localCatalogue.emplace();
                        const QString observedRec = QString::fromUtf8(capture.recording.data(), capture.recording.size());
                        identity.observedRecording = observedRec;
                        if (!memberships.empty()) {
                            identity.recording = QString::fromStdString(memberships.front().recording);
                            identity.canonicalRecording = QString::fromStdString(memberships.front().canonicalRecording);
                        } else if (!observedRec.isEmpty()) {
                            identity.recording = observedRec;
                            if (const auto canon = core->canonical(AliasRelation::SameAs, capture.recording))
                                identity.canonicalRecording = QString::fromStdString(canon->canonical);
                            else
                                identity.canonicalRecording = observedRec;
                        }
                        if (!identity.recording.isEmpty()) {
                            const auto subject = !identity.canonicalRecording.isEmpty()
                                ? identity.canonicalRecording.toStdString()
                                : identity.recording.toStdString();
                            applyPersonalRating(*core, *install, matched, subject);
                        }
                    });
                if (lookup && *lookup == LocalCatalogueFileLookup::Matched && matched.localFile
                    && matched.localCatalogue && !matched.localCatalogue->recording.isEmpty()) {
                    item.resolvedTrack = std::move(matched);
                    continue;
                }
            }

            Track readTrack;
            MetadataBlob::FullMetadata fullMetadata;
            const auto observed = reader.readObserved(
                native, witness->signature, readTrack, fullMetadata, /*rejectSymlinkAncestors=*/true);
            if (!observed || !readTrack.scanError.isEmpty()
                || (readTrack.sampleRateHz <= 0 && readTrack.channels <= 0)) {
                item.error = !readTrack.scanError.isEmpty()
                    ? readTrack.scanError : QStringLiteral("file isn't playable audio.");
                continue;
            }
            const auto encoded = MetadataBlob::encode(fullMetadata);
            constexpr qsizetype maxArchiveBytes = 256 * 1024;
            if (encoded.data.isEmpty() || encoded.data.size() > maxArchiveBytes || encoded.rawSize > maxArchiveBytes) {
                item.error = QStringLiteral("file metadata is too large.");
                continue;
            }
            readTrack.path = cleaned;
            readTrack.parentDir = QFileInfo(cleaned).absolutePath();
            readTrack.filename = QFileInfo(cleaned).fileName();
            readTrack.fileSize = observed->signature.size;
            readTrack.fileMtime = observed->signature.mtimeSeconds;
            readTrack.fullMetadataBlob = encoded.data;
            readTrack.fullMetadataRawSize = encoded.rawSize;
            readTrack.missing = false;
            readTrack.scanError.clear();
            const auto adHocProof = binding::readAdHocContentProof(native, *observed);
            item.command.emplace(AdmitAdHocLocalFile{native, *observed, FileTagCapture(readTrack), enabledRoots, adHocProof});
            item.readTrack = std::move(readTrack);
        }

        core.reset();
        if (!life) return;
        QMetaObject::invokeMethod(life.data(), [this, life, corePath, prepared, isCancelled,
                                              applyPersonalRating,
                                              finishRequest = std::move(finishRequest)]() mutable {
            if (!life) return;
            if (m_shutdownStarted || !m_catalogueOwner || isCancelled()) {
                finishRequest({{}, QStringLiteral("Ad-hoc file admission cancelled")});
                return;
            }
            auto finishHolder = std::make_shared<decltype(finishRequest)>(std::move(finishRequest));
            auto pump = std::make_shared<std::function<void(std::size_t, int)>>();
            *pump = [this, life, corePath, prepared, isCancelled, applyPersonalRating,
                     finishHolder, pump](std::size_t index, int busyRetries) mutable {
                if (!life) return;
                if (m_shutdownStarted || !m_catalogueOwner || isCancelled()) {
                    (*finishHolder)({{}, QStringLiteral("Ad-hoc file admission cancelled")});
                    *pump = {};
                    return;
                }
                while (index < prepared->size() && !(*prepared)[index].command) {
                    ++index;
                }
                if (index >= prepared->size()) {
                    std::optional<CoreStore> hydrateCore;
                    std::optional<CoreInstallation> hydrateInstall;
                    if (auto opened = CoreStore::open(corePath)) {
                        if (auto inst = opened->installation()) {
                            hydrateInstall = std::move(*inst);
                            hydrateCore.emplace(std::move(*opened));
                        }
                    }
                    LocalFileAdmissionResult out;
                    out.items.reserve(static_cast<qsizetype>(prepared->size()));
                    for (auto &item : *prepared) {
                        if (item.resolvedTrack && item.resolvedTrack->localCatalogue && hydrateCore && hydrateInstall
                            && item.command) {
                            const auto &cat = *item.resolvedTrack->localCatalogue;
                            const auto subject = !cat.canonicalRecording.isEmpty()
                                ? cat.canonicalRecording.toStdString()
                                : cat.recording.toStdString();
                            applyPersonalRating(*hydrateCore, *hydrateInstall, *item.resolvedTrack, subject);
                        }
                        out.items.push_back({item.requestedPath, std::move(item.resolvedTrack), std::move(item.error)});
                    }
                    (*finishHolder)(std::move(out));
                    *pump = {};
                    return;
                }

                auto &item = (*prepared)[index];
                CoreCommand cmd{QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(), *item.command, {}};
                const auto sent = m_catalogueOwner->submit(this, std::move(cmd),
                    [life, prepared, index, pump](CoreResult<CoreCommandOutcome> outcome) {
                        if (!life) return;
                        auto &slot = (*prepared)[index];
                        if (!outcome || !outcome->adHocFile) {
                            slot.error = !outcome
                                ? QString::fromStdString(outcome.error().detail)
                                : QStringLiteral("Ad-hoc file admission did not return an identity");
                        } else {
                            const auto &admitted = *outcome->adHocFile;
                            Track hydrated = *slot.readTrack;
                            hydrated.missing = false;
                            hydrated.scanError.clear();
                            hydrated.localFile = LocalFileIdentity{
                                QString::fromStdString(admitted.file),
                                admitted.version,
                                admitted.witness,
                                !admitted.managed,
                            };
                            auto &cat = hydrated.localCatalogue.emplace();
                            cat.recording = QString::fromStdString(admitted.recording);
                            cat.canonicalRecording = QString::fromStdString(admitted.canonicalRecording);
                            cat.observedRecording = cat.recording;
                            slot.resolvedTrack = std::move(hydrated);
                        }
                        if (*pump) (*pump)(index + 1, 0);
                    });
                if (!sent) {
                    if (sent.error().code == CoreErrorCode::Busy && busyRetries < 40) {
                        QTimer::singleShot(15, this, [life, index, busyRetries, pump] {
                            if (life && *pump) (*pump)(index, busyRetries + 1);
                        });
                        return;
                    }
                    item.error = QString::fromStdString(sent.error().detail);
                    if (*pump) (*pump)(index + 1, 0);
                }
            };
            (*pump)(0, 0);
        }, Qt::QueuedConnection);
    });
}

Track AppCore::ipcPathTrack(const RadioSources &sources, const QString &input) const
{
    if (input.isEmpty() || TrackJson::publicPath(input) != input || isExtensionMedia(input)) return {};
    const QFileInfo info(input);
    if (!info.isFile()) return {};
    const auto path = info.absoluteFilePath();
    auto track = sources.trackForPath(path);
    if (m_selectedHistory) return track;
    if (track.path.isEmpty()) {
        track.path = path;
        track.parentDir = info.absolutePath();
        track.filename = info.fileName();
        track.title = info.completeBaseName();
    }
    return track;
}

QString AppCore::queuePrecondition(const QJsonObject &args) const
{
    const auto expected = args.value(QStringLiteral("revision"));
    if (expected.isUndefined()) return {};
    const auto revision = expected.toInteger(-1);
    if (revision < 0 || static_cast<quint64>(revision) != m_player->queueRevision())
        return QStringLiteral("Queue revision is stale or invalid");
    return {};
}

QVector<Track> AppCore::portableTracks(const QString &kind, const QString &id) const
{
    using namespace muzaiten::domain;
    using muzaiten::musicdata::textMember;
    if (!m_selectedHistory || id.isEmpty() || id.size() > 128) return {};
    if (kind == QLatin1String("occurrence")) {
        const auto &queue = m_player->queue();
        const auto row = std::ranges::find(queue, id, &Track::queueOccurrenceId);
        return row == queue.end() || row->path.isEmpty() ? QVector<Track>{} : QVector<Track>{*row};
    }
    const auto corePath = m_selectedHistory->corePath();
    const auto core = CoreStore::open(corePath);
    if (!core) return {};
    const auto files = SelectedRadioLibrary::read(*core, *m_database, &corePath);
    if (!files) return {};
    const auto recordingMatch = [](const Track &track, const QString &recording) {
        return track.localCatalogue && (track.localCatalogue->recording == recording
            || track.localCatalogue->canonicalRecording == recording
            || track.localCatalogue->observedRecording == recording);
    };
    if (kind == QLatin1String("file") || kind == QLatin1String("recording")) {
        for (const auto &file : *files) {
            const auto &track = file.track;
            if (!QFileInfo(track.path).isFile()) continue;
            if (kind == QLatin1String("file") ? (track.localFile && track.localFile->id == id) : recordingMatch(track, id))
                return {track};
        }
        return {};
    }
    if (kind != QLatin1String("playlist")) return {};
    const auto rows = core->playlistOccurrences(id.toStdString());
    if (!rows || rows->empty() || rows->size() > 5000) return {};
    QVector<Track> tracks;
    tracks.reserve(static_cast<qsizetype>(rows->size()));
    const auto roots = LocalCatalogue::configuredLocalRoots(*m_database, {});
    for (const auto &row : *rows) {
        const auto recording = textMember(row.body, "recording");
        if (textMember(row.body, "status") != "resolved" || recording.empty()) return {};
        Track track;
        const auto canonical = core->resolvePlaylistRecording(recording, textMember(row.body, "bound_to"),
            roots, [&](const LocalDirectoryFile &capture) {
                const auto path = LocalCatalogue::representablePath(capture.path);
                const auto file = files->constFind(path);
                if (file != files->cend() && QFileInfo(path).isFile()) track = file->track;
            }, {});
        if (!canonical || track.path.isEmpty()) return {};
        tracks.push_back(std::move(track));
    }
    return tracks;
}

int AppCore::intendedAppendRow() const
{
    const auto &queue = m_player->queue();
    const auto &generated = m_queueSession->generatedOccurrenceIds();
    int row = static_cast<int>(queue.size());
    while (row > m_player->queueIndex() + 1 && generated.contains(queue.at(row - 1).queueOccurrenceId)) --row;
    return row;
}

int AppCore::appendIntendedTracks(const QVector<Track> &tracks, const QString &actor)
{
    const auto &queue = m_player->queue();
    const int row = intendedAppendRow();
    if (row == queue.size()) m_player->appendTracks(tracks, actor);
    else m_player->insertTracksAt(row, tracks, actor);
    return row;
}

QJsonObject AppCore::submitQueueTracks(const QVector<Track> &tracks, QueuePlacement placement, bool play,
                                       int replaceStartIndex, const QString &actorId)
{
    QVector<Track> hydrated = tracks;
    hydrateExtensionTracks(hydrated);
    const bool replace = placement == QueuePlacement::Replace;
    const bool next = placement == QueuePlacement::Next;
    const bool start = replace || placement == QueuePlacement::Play || play;
    int startIndex = replace
        ? std::clamp(replaceStartIndex, 0, std::max(0, static_cast<int>(hydrated.size()) - 1))
        : static_cast<int>(m_player->queue().size());
    if (next && m_player->queueIndex() >= 0) {
        const int nextIndex = m_player->playNextInsertIndex();
        startIndex = nextIndex > m_player->queueIndex() && nextIndex <= m_player->queue().size()
            ? nextIndex : m_player->queueIndex() + 1;
    }
    if (start) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
    }
    if (replace) {
        m_queueSession->snapshotCurrentQueueAsPrevious();
        stopRadio();
        m_queueSession->markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
        m_player->resetQueue(hydrated, startIndex, -1, PlayerCore::QueueResetIntent::IntentionalReplace, actorId, false);
    } else if (placement == QueuePlacement::Play && hydrated.size() == 1) {
        m_player->appendAndPlay(hydrated.front(), actorId, intendedAppendRow());
    } else if (next) {
        m_player->playTracksNext(hydrated, actorId);
    } else {
        const int appendBase = appendIntendedTracks(hydrated, actorId);
        const int offset = hydrated.isEmpty()
            ? 0
            : std::clamp(replaceStartIndex, 0, static_cast<int>(hydrated.size()) - 1);
        startIndex = appendBase + offset;
    }
    quint64 attempt = 0;
    if (start && !(placement == QueuePlacement::Play && hydrated.size() == 1)) {
        attempt = PlaybackTiming::request(startIndex >= 0 && startIndex < m_player->queue().size());
        m_player->playAt(startIndex, true, false, /*explicitJump=*/true, true, ResolvePurpose::Play, attempt);
    }
    scheduleExtensionQueueBackfill();
    QJsonObject receipt{{QStringLiteral("status"), ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())}};
    if (attempt) receipt.insert(QStringLiteral("correlation"), QString::fromLatin1(PlaybackTiming::attemptToken(attempt)));
    return receipt;
}

bool AppCore::dynamicQueueHasMore() const
{
    return (m_serviceRadio.has_value() && resolveQueueAutoplay().continueServiceRadio)
        || (m_dynamicQueueContinuation && !m_dynamicQueueContinuation->nextCursor.isNull());
}

bool AppCore::dynamicQueueLoading() const
{
    return m_queueRequest.has_value() || (m_player && m_player->radioActive() && radioLoading());
}

bool AppCore::dynamicQueueIsGenerated() const
{
    return queueContinuationKind() == QLatin1String("generated");
}

QString AppCore::queueContinuationKind() const
{
    if ((m_serviceRadio && resolveQueueAutoplay().continueServiceRadio)
        || (m_player && m_player->radioActive())) {
        return QStringLiteral("generated");
    }
    return m_dynamicQueueContinuation ? m_dynamicQueueContinuation->kind : QStringLiteral("none");
}

int AppCore::queueGeneratedStartIndex() const
{
    if (m_player == nullptr) {
        return -1;
    }
    const auto &queue = m_player->queue();
    if (queue.size() < 2) {
        return -1;
    }
    const auto *generated = m_queueSession != nullptr ? &m_queueSession->generatedOccurrenceIds() : nullptr;
    const auto isGenerated = [this, generated](const Track &track) {
        if (generated != nullptr && !track.queueOccurrenceId.isEmpty()
            && generated->contains(track.queueOccurrenceId)) {
            return true;
        }
        return !track.path.isEmpty() && m_radioPickPaths.contains(track.path);
    };
    bool prevGenerated = isGenerated(queue.at(0));
    for (int i = 1; i < queue.size(); ++i) {
        const bool curGenerated = isGenerated(queue.at(i));
        if (!prevGenerated && curGenerated) {
            return i;
        }
        prevGenerated = curGenerated;
    }
    return -1;
}

std::optional<QString> AppCore::normalizeAutoplaySourcePreference(const QString &raw)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty() || trimmed.compare(QLatin1String("auto"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("auto");
    }
    if (trimmed.compare(QLatin1String("local"), Qt::CaseInsensitive) == 0) {
        return QStringLiteral("local");
    }
    if (trimmed.startsWith(QLatin1String("extension:"))) {
        const QString extId = trimmed.mid(10);
        if (extId.isEmpty() || extId.size() > 64) return std::nullopt;
        const QChar first = extId.at(0);
        const bool firstOk = (first >= QLatin1Char('a') && first <= QLatin1Char('z'))
            || (first >= QLatin1Char('0') && first <= QLatin1Char('9'));
        if (!firstOk) return std::nullopt;
        for (qsizetype i = 1; i < extId.size(); ++i) {
            const QChar c = extId.at(i);
            const bool ok = (c >= QLatin1Char('a') && c <= QLatin1Char('z'))
                || (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
                || c == QLatin1Char('.') || c == QLatin1Char('-');
            if (!ok) return std::nullopt;
        }
        return QStringLiteral("extension:") + extId;
    }
    return std::nullopt;
}

bool AppCore::isGeneratedQueueRow(const Track &track) const
{
    if (m_queueSession != nullptr && !track.queueOccurrenceId.isEmpty()
        && m_queueSession->generatedOccurrenceIds().contains(track.queueOccurrenceId)) {
        return true;
    }
    return !track.path.isEmpty() && m_radioPickPaths.contains(track.path);
}

bool AppCore::isEligibleLocalAutoplaySeed(const Track &track) const
{
    if (track.hasServiceSource() || track.missing || track.path.isEmpty()) return false;
    // Selected queues carry admitted library identity. Opening the catalogue
    // for each status event would put storage reads on the playback path.
    if (m_selectedHistory) return track.localFile && !track.localFile->adHoc && track.localCatalogue;
    const auto local = radioSources().trackForPath(track.path);
    return !local.path.isEmpty() && !local.missing && !local.hasServiceSource();
}

QString AppCore::extensionIdForTrack(const Track &track) const
{
    if (const auto media = MediaRef::fromUri(track.path)) {
        if (!media->extensionId.isEmpty()) return media->extensionId;
    }
    if (track.extensionListing && !track.extensionListing->ownerExtension.isEmpty()) {
        return track.extensionListing->ownerExtension;
    }
    if (track.hasServiceSource() && m_extensions) {
        if (const auto session = m_extensions->readyTrackSession(track, QStringLiteral("radio"))) {
            return session->extension;
        }
        const auto route = serviceRouting()->routeTrack(track);
        if (!route.extensionId.isEmpty()) return route.extensionId;
        if (const auto routed = MediaRef::fromUri(route.uri)) return routed->extensionId;
    }
    return {};
}

QString AppCore::extensionDisplayName(const QString &extensionId) const
{
    if (extensionId.isEmpty()) return {};
    if (m_extensions) {
        for (const auto &st : m_extensions->extensions()) {
            if (st.id == extensionId) {
                const QString display = st.name.trimmed();
                return display.isEmpty() ? extensionId : display;
            }
        }
    }
    return extensionId;
}

QString AppCore::extensionRecommendationLabel(const QString &extensionId) const
{
    if (extensionId.isEmpty() || !m_extensions) return {};
    for (const auto &st : m_extensions->extensions()) {
        if (st.id == extensionId) return st.recommendationLabel;
    }
    return {};
}

AppCore::AutoplayResolution AppCore::resolveQueueAutoplay() const
{
    AutoplayResolution out;
    if (!m_player || m_shutdownStarted) return out;

    if (m_player->radioActive()) {
        out.canGenerate = true;
        out.explicitStartRadio = true;
        out.origin = QStringLiteral("local");
        out.sourceName = QStringLiteral("Local Radio");
        return out;
    }

    const auto extensionRadioProblem = [this](const QString &extId) -> QString {
        if (!m_extensions) return QStringLiteral("Extensions are unavailable");
        const auto statuses = m_extensions->extensions();
        const ExtensionStatus *found = nullptr;
        for (const auto &st : statuses) {
            if (st.id == extId) {
                found = &st;
                break;
            }
        }
        if (!found) {
            return QStringLiteral("Selected Autoplay source (%1) is not installed").arg(extId);
        }
        const QString name = found->name.trimmed().isEmpty() ? extId : found->name.trimmed();
        if (!extensionCanInvokeActions(found->state)) {
            if (found->state == ExtensionStatus::State::Disabled) {
                return QStringLiteral("%1 is disabled").arg(name);
            }
            if (found->state == ExtensionStatus::State::NeedsApproval) {
                return QStringLiteral("%1 needs approval").arg(name);
            }
            if (found->state == ExtensionStatus::State::NeedsUpdate) {
                return QStringLiteral("%1 needs an update").arg(name);
            }
            return QStringLiteral("%1 is unavailable").arg(name);
        }
        if (!found->granted.contains(QStringLiteral("radio"))
            || !found->granted.contains(QStringLiteral("media.resolve"))) {
            return QStringLiteral("%1 does not provide radio recommendations").arg(name);
        }
        if (found->state == ExtensionStatus::State::NeedsSignIn) {
            return QStringLiteral("%1 needs sign-in").arg(name);
        }
        for (const auto &r : found->readiness) {
            if (r.capability != QLatin1String("radio") && r.capability != QLatin1String("media.resolve")) {
                continue;
            }
            if (r.state == ExtensionReadiness::State::NeedsSignIn) {
                return QStringLiteral("%1 needs sign-in").arg(name);
            }
            if (r.state == ExtensionReadiness::State::Degraded
                || r.state == ExtensionReadiness::State::Unavailable) {
                return QStringLiteral("%1 recommendations are unavailable").arg(name);
            }
        }
        if (found->granted.contains(QStringLiteral("connections"))
            && m_extensions->activeConnectionId(extId).isEmpty()) {
            return QStringLiteral("%1 is not connected").arg(name);
        }
        return {};
    };

    const auto &queue = m_player->queue();
    const bool explicitServiceRadio = m_radioAutoplay.has_value();
    const QString &pref = m_queueAutoplaySourcePref;
    const bool isAuto = pref.isEmpty() || pref == QLatin1String("auto");
    const bool isLocalPref = pref == QLatin1String("local");
    const QString prefExtId = pref.startsWith(QLatin1String("extension:")) ? pref.mid(10) : QString{};

    // Explicit Start Radio stays explicit regardless of Autoplay source preference.
    if (explicitServiceRadio) {
        if (m_serviceRadio) {
            const QString &extId = m_serviceRadio->session.extension;
            out.canGenerate = true;
            out.continueServiceRadio = true;
            out.explicitStartRadio = true;
            out.seedIndex = m_player->continuationSeedIndex();
            out.origin = QStringLiteral("extension:") + extId;
            out.extensionId = extId;
            out.sourceName = extensionDisplayName(extId);
            out.label = extensionRecommendationLabel(extId);
            return out;
        }
        if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == QLatin1String("generated")
            && !m_dynamicQueueContinuation->extensionId.isEmpty()) {
            const QString &extId = m_dynamicQueueContinuation->extensionId;
            out.canGenerate = true;
            out.continueGeneratedCatalogue = true;
            out.explicitStartRadio = true;
            out.seedIndex = m_player->continuationSeedIndex();
            out.origin = QStringLiteral("extension:") + extId;
            out.extensionId = extId;
            out.sourceName = extensionDisplayName(extId);
            out.label = extensionRecommendationLabel(extId);
            return out;
        }
    }

    // Finite or unknown collection continuations run ahead of Autoplay generation.
    if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind != QLatin1String("generated")) {
        return out;
    }

    // Continue an intact generated Autoplay session when compatible with current preference.
    if (m_serviceRadio) {
        const QString &extId = m_serviceRadio->session.extension;
        const QString radioOrigin = QStringLiteral("extension:") + extId;
        if (isAuto || pref == radioOrigin) {
            out.origin = radioOrigin;
            out.extensionId = extId;
            out.sourceName = extensionDisplayName(extId);
            out.label = extensionRecommendationLabel(extId);
            const QString problem = extensionRadioProblem(extId);
            if (!problem.isEmpty()) {
                out.reason = problem;
                return out;
            }
            const int tailIdx = m_player->continuationSeedIndex();
            if (tailIdx >= 0 && tailIdx < queue.size()) {
                const auto liveSession = m_extensions
                    ? m_extensions->readyTrackSession(queue.at(tailIdx), QStringLiteral("radio"))
                    : std::nullopt;
                if (liveSession && *liveSession == m_serviceRadio->session) {
                    out.canGenerate = true;
                    out.continueServiceRadio = true;
                    out.seedIndex = tailIdx;
                    return out;
                }
            }
            out.reason = QStringLiteral("%1 radio session is no longer active").arg(out.sourceName);
            return out;
        }
    }
    if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == QLatin1String("generated")
        && !m_dynamicQueueContinuation->extensionId.isEmpty()) {
        const QString &extId = m_dynamicQueueContinuation->extensionId;
        const QString contOrigin = QStringLiteral("extension:") + extId;
        if (isAuto || pref == contOrigin) {
            out.canGenerate = true;
            out.continueGeneratedCatalogue = true;
            out.seedIndex = m_player->continuationSeedIndex();
            out.origin = contOrigin;
            out.extensionId = extId;
            out.sourceName = extensionDisplayName(extId);
            out.label = extensionRecommendationLabel(extId);
            return out;
        }
    }

    if (queue.isEmpty()) return out;

    const int tailIdx = m_player->continuationSeedIndex();
    const QString tailOcc = (tailIdx >= 0 && tailIdx < queue.size())
        ? queue.at(tailIdx).queueOccurrenceId : QString{};

    // Polling transport status normally needs just the tail. Iterate lazily
    // and visit the final shuffled row first without copying the whole queue.
    const int count = static_cast<int>(queue.size());
    const int shuffledLast = m_player->shuffleMode() != ShuffleMode::Off && !m_player->radioActive()
        && m_player->queueIndex() >= 0 && m_player->queueIndex() < count && !m_player->shuffleHasPendingRows()
        ? m_player->queueIndex() : -1;
    const auto scanOrder = std::views::iota(0, count) | std::views::transform([count, shuffledLast](int offset) {
        if (shuffledLast < 0) return count - offset - 1;
        if (offset == 0) return shuffledLast;
        const int row = count - offset;
        return row > shuffledLast ? row : row - 1;
    });

    const auto isPlayableRow = [](const Track &track) {
        return !track.missing && !track.path.isEmpty() && track.extensionListingError.isEmpty();
    };
    const auto originForTrack = [this](const Track &track) -> QString {
        if (!track.hasServiceSource()) return QStringLiteral("local");
        const QString extId = extensionIdForTrack(track);
        return extId.isEmpty() ? QString{} : (QStringLiteral("extension:") + extId);
    };
    const auto isExhausted = [&](const QString &origin, const QString &seedOcc) {
        if (m_exhaustedTail.isEmpty() || tailOcc.isEmpty() || m_exhaustedTail != tailOcc) return false;
        if (!m_exhaustedOrigin.isEmpty() && m_exhaustedOrigin != origin) return false;
        if (!m_exhaustedSeed.isEmpty() && m_exhaustedSeed != seedOcc) return false;
        return true;
    };

    if (isLocalPref) {
        out.origin = QStringLiteral("local");
        out.sourceName = QStringLiteral("Local Radio");
        bool sawLocal = false;
        bool sawMissingLocal = false;
        for (int idx : scanOrder) {
            const Track &track = queue.at(idx);
            if (isGeneratedQueueRow(track) || track.hasServiceSource()) continue;
            sawLocal = true;
            if (!isPlayableRow(track)) {
                sawMissingLocal = true;
                continue;
            }
            if (!isEligibleLocalAutoplaySeed(track)) continue;
            if (isExhausted(out.origin, track.queueOccurrenceId)) {
                out.reason = QStringLiteral("No more recommendations from Local Radio");
                return out;
            }
            out.canGenerate = true;
            out.seedIndex = idx;
            return out;
        }
        if (sawLocal) {
            out.reason = sawMissingLocal
                ? QStringLiteral("Local tracks in the queue are unavailable for Local Radio")
                : QStringLiteral("Local tracks in the queue are not in the library");
        } else {
            out.reason = QStringLiteral("No local library track in the queue");
        }
        return out;
    }

    if (!prefExtId.isEmpty()) {
        out.origin = pref;
        out.extensionId = prefExtId;
        out.sourceName = extensionDisplayName(prefExtId);
        out.label = extensionRecommendationLabel(prefExtId);
        const QString problem = extensionRadioProblem(prefExtId);
        if (!problem.isEmpty()) {
            out.reason = problem;
            return out;
        }
        const QString activeConnId = m_extensions ? m_extensions->activeConnectionId(prefExtId) : QString{};
        bool sawOrigin = false;
        bool sawMissing = false;
        bool sawOtherAccount = false;
        for (int idx : scanOrder) {
            const Track &track = queue.at(idx);
            if (isGeneratedQueueRow(track) || !track.hasServiceSource()) continue;
            if (extensionIdForTrack(track) != prefExtId) continue;
            sawOrigin = true;
            if (!isPlayableRow(track)) {
                sawMissing = true;
                continue;
            }
            if (m_extensions && m_extensions->canStartTrackRadio(track)) {
                if (isExhausted(out.origin, track.queueOccurrenceId)) {
                    out.reason = QStringLiteral("No more recommendations from %1").arg(out.sourceName);
                    return out;
                }
                out.canGenerate = true;
                out.seedIndex = idx;
                return out;
            }
            if (!track.extensionConnectionId.isEmpty() && !activeConnId.isEmpty()
                && track.extensionConnectionId != activeConnId) {
                sawOtherAccount = true;
            }
        }
        if (sawOtherAccount) {
            out.reason = QStringLiteral("%1 tracks in the queue belong to another account").arg(out.sourceName);
        } else if (sawOrigin && sawMissing) {
            out.reason = QStringLiteral("%1 tracks in the queue are unavailable").arg(out.sourceName);
        } else if (sawOrigin) {
            out.reason = QStringLiteral("No eligible %1 track in the queue").arg(out.sourceName);
        } else {
            out.reason = QStringLiteral("No %1 track in the queue").arg(out.sourceName);
        }
        return out;
    }

    int explicitIdx = -1;
    for (int idx : scanOrder) {
        const Track &track = queue.at(idx);
        if (!isGeneratedQueueRow(track) && isPlayableRow(track)) {
            explicitIdx = idx;
            break;
        }
    }
    int chosenIdx = tailIdx;
    if (explicitIdx >= 0 && tailIdx >= 0 && tailIdx < queue.size() && isGeneratedQueueRow(queue.at(tailIdx))) {
        const QString tailOrigin = originForTrack(queue.at(tailIdx));
        const QString explicitOrigin = originForTrack(queue.at(explicitIdx));
        if (!explicitOrigin.isEmpty() && tailOrigin != explicitOrigin) {
            chosenIdx = explicitIdx;
        }
    } else if (chosenIdx < 0 || chosenIdx >= queue.size() || !isPlayableRow(queue.at(chosenIdx))) {
        chosenIdx = explicitIdx;
    }

    if (chosenIdx < 0 || chosenIdx >= queue.size()) {
        out.reason = QStringLiteral("No playable track in the queue");
        return out;
    }
    const Track &seed = queue.at(chosenIdx);
    const QString seedOrigin = originForTrack(seed);

    if (seed.hasServiceSource()) {
        const QString extId = extensionIdForTrack(seed);
        out.origin = seedOrigin;
        out.extensionId = extId;
        out.sourceName = extensionDisplayName(extId);
        out.label = extensionRecommendationLabel(extId);
        if (isExhausted(out.origin, seed.queueOccurrenceId)) {
            out.reason = QStringLiteral("No more recommendations from %1").arg(out.sourceName);
            return out;
        }
        if (m_extensions && m_extensions->canStartTrackRadio(seed)) {
            out.canGenerate = true;
            out.seedIndex = chosenIdx;
            return out;
        }
        if (!extId.isEmpty()) {
            const QString problem = extensionRadioProblem(extId);
            if (!problem.isEmpty()) {
                out.reason = problem;
            } else {
                const QString activeConnId = m_extensions ? m_extensions->activeConnectionId(extId) : QString{};
                if (!seed.extensionConnectionId.isEmpty() && !activeConnId.isEmpty()
                    && seed.extensionConnectionId != activeConnId) {
                    out.reason = QStringLiteral("%1 track belongs to another account").arg(out.sourceName);
                } else {
                    out.reason = QStringLiteral("%1 cannot start radio from this track").arg(out.sourceName);
                }
            }
        } else {
            out.reason = QStringLiteral("Extension radio is unavailable for this track");
        }
        return out;
    }

    out.origin = QStringLiteral("local");
    out.sourceName = QStringLiteral("Local Radio");
    if (isExhausted(out.origin, seed.queueOccurrenceId)) {
        out.reason = QStringLiteral("No more recommendations from Local Radio");
        return out;
    }
    if (isEligibleLocalAutoplaySeed(seed)) {
        out.canGenerate = true;
        out.seedIndex = chosenIdx;
        return out;
    }
    out.reason = QStringLiteral("Track is not in the library");
    return out;
}

bool AppCore::queueCanGenerate() const
{
    return resolveQueueAutoplay().canGenerate;
}

QString AppCore::queueAutoplaySource() const
{
    const auto resolved = resolveQueueAutoplay();
    if (resolved.canGenerate && !resolved.sourceName.isEmpty()) {
        return resolved.sourceName;
    }
    if (m_serviceRadio && resolved.continueServiceRadio) {
        return extensionDisplayName(m_serviceRadio->session.extension);
    }
    if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == QLatin1String("generated")
        && !m_dynamicQueueContinuation->extensionId.isEmpty()) {
        return extensionDisplayName(m_dynamicQueueContinuation->extensionId);
    }
    if (m_player && m_player->radioActive()) {
        return QStringLiteral("Local Radio");
    }
    if (m_player && m_queueSession) {
        const auto &generated = m_queueSession->generatedOccurrenceIds();
        if (!generated.isEmpty()) {
            const auto &queue = m_player->queue();
            bool hasLocalGenerated = false;
            for (qsizetype i = queue.size(); i-- > 0;) {
                const auto &track = queue.at(i);
                if (track.queueOccurrenceId.isEmpty() || !generated.contains(track.queueOccurrenceId)) {
                    continue;
                }
                const QString extId = extensionIdForTrack(track);
                if (!extId.isEmpty()) {
                    return extensionDisplayName(extId);
                }
                hasLocalGenerated = true;
            }
            if (hasLocalGenerated) {
                return QStringLiteral("Local Radio");
            }
        }
    }
    if (m_player && !m_radioPickPaths.isEmpty()) {
        for (const auto &track : m_player->queue()) {
            if (m_radioPickPaths.contains(track.path)) {
                return QStringLiteral("Local Radio");
            }
        }
    }
    return {};
}

QString AppCore::queueAutoplaySourceId() const
{
    const auto resolved = resolveQueueAutoplay();
    if (resolved.canGenerate && !resolved.origin.isEmpty()) {
        return resolved.origin;
    }
    if (m_player && m_player->radioActive()) {
        return QStringLiteral("local");
    }
    if (m_player && m_queueSession) {
        const auto &generated = m_queueSession->generatedOccurrenceIds();
        if (!generated.isEmpty()) {
            const auto &queue = m_player->queue();
            bool hasLocalGenerated = false;
            for (qsizetype i = queue.size(); i-- > 0;) {
                const auto &track = queue.at(i);
                if (track.queueOccurrenceId.isEmpty() || !generated.contains(track.queueOccurrenceId)) {
                    continue;
                }
                const QString extId = extensionIdForTrack(track);
                if (!extId.isEmpty()) {
                    return QStringLiteral("extension:") + extId;
                }
                hasLocalGenerated = true;
            }
            if (hasLocalGenerated) return QStringLiteral("local");
        }
    }
    return {};
}

QString AppCore::queueAutoplayLabel() const
{
    const QString sourceId = queueAutoplaySourceId();
    if (sourceId.startsWith(QLatin1String("extension:"))) {
        return extensionRecommendationLabel(sourceId.mid(10));
    }
    return {};
}

QString AppCore::queueAutoplayReason() const
{
    const auto resolved = resolveQueueAutoplay();
    return resolved.canGenerate ? QString{} : resolved.reason;
}

QJsonArray AppCore::queueAutoplaySourcesJson() const
{
    QJsonArray out;
    const QString &pref = m_queueAutoplaySourcePref;
    out.append(QJsonObject{
        {QStringLiteral("id"), QStringLiteral("auto")},
        {QStringLiteral("label"), QStringLiteral("Automatic")},
        {QStringLiteral("recommendation_label"), QString{}},
        {QStringLiteral("available"), true},
        {QStringLiteral("selected"), pref.isEmpty() || pref == QLatin1String("auto")},
        {QStringLiteral("reason"), QString{}},
    });
    out.append(QJsonObject{
        {QStringLiteral("id"), QStringLiteral("local")},
        {QStringLiteral("label"), QStringLiteral("Local Radio")},
        {QStringLiteral("recommendation_label"), QString{}},
        {QStringLiteral("available"), true},
        {QStringLiteral("selected"), pref == QLatin1String("local")},
        {QStringLiteral("reason"), QString{}},
    });
    const QString prefExtId = pref.startsWith(QLatin1String("extension:")) ? pref.mid(10) : QString{};
    bool prefIncluded = pref.isEmpty() || pref == QLatin1String("auto") || pref == QLatin1String("local");
    if (m_extensions) {
        auto statuses = m_extensions->extensions();
        std::ranges::sort(statuses, [](const ExtensionStatus &a, const ExtensionStatus &b) {
            const QString na = a.name.trimmed().isEmpty() ? a.id : a.name.trimmed();
            const QString nb = b.name.trimmed().isEmpty() ? b.id : b.name.trimmed();
            const int cmp = na.compare(nb, Qt::CaseInsensitive);
            return cmp != 0 ? cmp < 0 : a.id < b.id;
        });
        for (const auto &st : statuses) {
            const bool isSelected = !prefExtId.isEmpty() && st.id == prefExtId;
            const bool enabled = extensionCanInvokeActions(st.state);
            const bool hasRadio = st.granted.contains(QStringLiteral("radio"))
                && st.granted.contains(QStringLiteral("media.resolve"));
            if ((!enabled || !hasRadio) && !isSelected) continue;
            const QString name = st.name.trimmed().isEmpty() ? st.id : st.name.trimmed();
            QString reason;
            if (!enabled) {
                reason = st.state == ExtensionStatus::State::Disabled
                    ? QStringLiteral("Disabled") : QStringLiteral("Unavailable");
            } else if (!hasRadio) {
                reason = QStringLiteral("Radio not granted");
            } else if (st.state == ExtensionStatus::State::NeedsSignIn) {
                reason = QStringLiteral("Needs sign-in");
            } else {
                for (const auto &r : st.readiness) {
                    if (r.capability != QLatin1String("radio")
                        && r.capability != QLatin1String("media.resolve")) {
                        continue;
                    }
                    if (r.state == ExtensionReadiness::State::NeedsSignIn) {
                        reason = QStringLiteral("Needs sign-in");
                        break;
                    }
                    if (r.state == ExtensionReadiness::State::Degraded
                        || r.state == ExtensionReadiness::State::Unavailable) {
                        reason = QStringLiteral("Unavailable");
                        break;
                    }
                }
                if (reason.isEmpty() && st.granted.contains(QStringLiteral("connections"))
                    && m_extensions->activeConnectionId(st.id).isEmpty()) {
                    reason = QStringLiteral("Not connected");
                }
            }
            out.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("extension:") + st.id},
                {QStringLiteral("label"), name},
                {QStringLiteral("recommendation_label"), st.recommendationLabel},
                {QStringLiteral("available"), reason.isEmpty()},
                {QStringLiteral("selected"), isSelected},
                {QStringLiteral("reason"), reason},
            });
            if (isSelected) prefIncluded = true;
        }
    }
    if (!prefIncluded && !prefExtId.isEmpty()) {
        out.append(QJsonObject{
            {QStringLiteral("id"), pref},
            {QStringLiteral("label"), prefExtId},
            {QStringLiteral("recommendation_label"), QString{}},
            {QStringLiteral("available"), false},
            {QStringLiteral("selected"), true},
            {QStringLiteral("reason"), QStringLiteral("Not installed")},
        });
    }
    return out;
}

bool AppCore::setQueueAutoplaySource(const QString &source, QString *error)
{
    const auto normalized = normalizeAutoplaySourcePreference(source);
    if (!normalized) {
        if (error) *error = QStringLiteral("Invalid Autoplay source");
        return false;
    }
    if (m_queueAutoplaySourcePref == *normalized) return true;
    if (m_state && !m_state->setSetting(QStringLiteral("queue.autoplay.source"), *normalized)) {
        if (error) *error = QStringLiteral("Could not save the Autoplay source");
        return false;
    }
    m_queueAutoplaySourcePref = *normalized;
    ++m_playbackIntent;
    m_exhaustedTail.clear();
    m_exhaustedSeed.clear();
    m_exhaustedOrigin.clear();
    if (!m_radioAutoplay) {
        m_serviceRadio.reset();
        if (m_dynamicQueueContinuation && m_dynamicQueueContinuation->kind == QLatin1String("generated")) {
            m_dynamicQueueContinuation.reset();
            if (m_extensions) m_extensions->closeCatalogue(m_dynamicQueueOwner);
        }
    }
    emit dynamicQueueStateChanged();
    if (queueAutoplay() && m_player && !m_player->radioActive()) {
        maybeTopUpDynamicQueue(m_player->queueIndex());
    }
    return true;
}

QString AppCore::queueAutoplayRun() const
{
    return m_queueSession ? m_queueSession->autoplayRun() : QString{};
}

void AppCore::startRadioAutoplay()
{
    ++m_playbackIntent;
    m_radioAutoplay = true;
    emit queueAutoplayChanged(true);
}

void AppCore::endRadioAutoplay()
{
    if (!m_radioAutoplay) return;
    ++m_playbackIntent;
    m_radioAutoplay.reset();
    emit queueAutoplayChanged(queueAutoplay());
}

void AppCore::setQueueAutoplay(bool enabled)
{
    if (queueAutoplay() == enabled) return;
    ++m_playbackIntent;
    if (m_radioAutoplay) {
        m_radioAutoplay = enabled;
    } else {
        m_queueAutoplay = enabled;
        if (m_state)
            m_state->setSetting(QStringLiteral("queue.autoplay"), enabled ? QStringLiteral("1") : QStringLiteral("0"));
    }
    emit queueAutoplayChanged(enabled);
    if (m_player && m_player->radioActive() && m_radioSession) installRadioProvider(true);
    if (enabled && m_player) {
        maybeTopUpRadioQueue();
        maybeTopUpDynamicQueue(m_player->queueIndex());
    }
}

void AppCore::enrichExtensionTrackObservation(const Track &track)
{
    using namespace muzaiten::domain;
    if (m_shutdownStarted || !track.hasServiceSource()) return;
    Track routed = track;
    const auto routing = serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    const bool explicitPublicListing = routed.extensionListing && !routed.extensionListing->accountScoped;
    if (route.status == ServiceRouteResult::Status::Routed && !route.uri.isEmpty()) {
        routed.path = route.uri;
        if (!explicitPublicListing && routed.extensionConnectionId.isEmpty() && !route.connectionId.isEmpty())
            routed.extensionConnectionId = route.connectionId;
    }
    if (!isExtensionMedia(routed.path)) return;
    // Playback metadata backfill can originate from an account-authenticated stream resolution;
    // never prime a public cache key from it, and resolve public catalogue enrichment display
    // through the fail-closed Shared helper.
    if (!explicitPublicListing) {
        rememberExtensionTrackMetadata(routed);
    }
    if (!m_selectedHistory || !m_catalogueOwner || !m_extensions) return;

    const auto ref = MediaRef::fromUri(routed.path);
    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return;

    const auto ownerForDisplay = extensionTrackOwnerKey(routed, routing.get(), &route);
    const auto display = (explicitPublicListing || (ownerForDisplay && ownerForDisplay->isPublic()))
        ? sharedExtensionDisplayFields(routed, &*core, routing.get(), m_extensions->publicMetadataCacheLookup())
        : routed.persistedDisplayFields(Track::Destination::Private);

    const auto patchHeldIdentity = [&](const std::string &recordingId, const std::string &listingId,
                                       const std::optional<ExtensionTrackOwnerKey> &patchOwnerKey) {
        if (!m_player || recordingId.empty() || !patchOwnerKey || !patchOwnerKey->valid()) return;
        const QString observed = QString::fromStdString(recordingId);
        QString canonical = observed;
        if (const auto canon = core->canonical(AliasRelation::SameAs, recordingId);
            canon && !canon->canonical.empty()) {
            canonical = QString::fromStdString(canon->canonical);
        }
        LocalCatalogueIdentity identity;
        identity.recording = observed;
        identity.observedRecording = observed;
        identity.canonicalRecording = canonical;
        m_player->patchExtensionIdentity(*patchOwnerKey, identity, QString::fromStdString(listingId));
    };

    const auto existing = resolveExtensionObservation(*core, *routing, routed);
    if (existing.collisionRefused) return;

    std::string heldRecordingId;
    std::string heldListingId;
    std::optional<ExtensionTrackOwnerKey> heldOwnerKey = extensionTrackOwnerKey(routed, routing.get(), &route);
    if (existing.found()) {
        heldRecordingId = existing.recordingId;
        heldListingId = existing.listingId;
        if (ref) {
            if (existing.scope == ExtensionCatalogue::ObservationScope::Public) {
                if (!heldOwnerKey || !heldOwnerKey->valid()) {
                    heldOwnerKey = ExtensionTrackOwnerKey{routed.path, ExtensionCatalogue::ObservationScope::Public, ref->extensionId, {}};
                }
            } else if (!heldOwnerKey || heldOwnerKey->isPublic()) {
                Track acctTrack = routed;
                acctTrack.extensionListing.reset();
                if (acctTrack.extensionConnectionId.isEmpty() && !existing.account.isEmpty()
                    && existing.account != QLatin1String("media")
                    && existing.account != ExtensionCatalogue::extensionOwnerAccountToken) {
                    acctTrack.extensionConnectionId = existing.account;
                }
                heldOwnerKey = extensionTrackOwnerKey(acctTrack, routing.get());
            }
        }
        patchHeldIdentity(heldRecordingId, heldListingId, heldOwnerKey);
    } else if (routed.localCatalogue && !routed.localCatalogue->recording.isEmpty()) {
        const std::string recId = routed.localCatalogue->recording.toStdString();
        if (const auto found = core->find(recId); found && *found) {
            heldRecordingId = recId;
            heldListingId = routed.extensionListingId.toStdString();
            patchHeldIdentity(heldRecordingId, heldListingId, heldOwnerKey);
        }
    }

    if (explicitPublicListing && track.hasAccountDisplayMetadata()
        && display.title.isEmpty() && display.artistName.isEmpty() && routed.date.isEmpty()
        && routed.isrc.isEmpty() && display.durationMs <= 0) {
        return;
    }

    auto prepared = m_extensions->prepareExtensionTrackObservation(routed);
    if (!prepared) return;

    const auto *sel = prepared->selection();
    if (!sel) return;
    const bool accountObservation = sel->effectiveScope() == ExtensionCatalogue::ObservationScope::Account;
    const auto accountAuthorizedFor = [&](const std::string &recordingId) -> bool {
        if (!accountObservation) return true;
        if (recordingId.empty()) return false;
        const auto owned = core->accountOwnsSubject(
            sel->subjectIdentity().extension.toStdString(),
            sel->subjectIdentity().account.toStdString(),
            recordingId);
        return owned && *owned;
    };
    if (!heldRecordingId.empty()) {
        // Reuse an authorized held pair (legacy row or held listing) without minting a fresh coordinate.
        // Account observations write metadata only onto subjects owned by that account; reusing a held
        // recording does not authorize attaching account metadata onto a public subject.
        if (accountObservation && !accountAuthorizedFor(heldRecordingId)) return;
        const auto canonHeld = core->canonical(AliasRelation::SameAs, heldRecordingId);
        const std::string heldCanon = (canonHeld && !canonHeld->canonical.empty())
            ? canonHeld->canonical : heldRecordingId;
        const auto resolveTarget = [&](const ExtensionCatalogue::ObservationIdentity &coord) -> std::optional<std::string> {
            if (const auto direct = core->observationIdentity(coord); direct && *direct) return *direct;
            if (coord.scope == ExtensionCatalogue::ObservationScope::Account) {
                const auto pubCoord = ExtensionCatalogue::ObservationIdentity::publicCoordinate(coord.ref, coord.recordKind);
                if (pubCoord.valid()) {
                    if (const auto pub = core->observationIdentity(pubCoord); pub && *pub) return *pub;
                }
            }
            return std::nullopt;
        };
        const auto sameCanonical = [&](std::string_view a, std::string_view b) -> bool {
            if (a == b) return true;
            const auto ca = core->canonical(AliasRelation::SameAs, a);
            const auto cb = core->canonical(AliasRelation::SameAs, b);
            return ca && cb && !ca->canonical.empty() && ca->canonical == cb->canonical;
        };
        const auto subObs = resolveTarget(sel->subjectIdentity());
        std::string subCanon;
        if (subObs && !subObs->empty()) {
            const auto canonSub = core->canonical(AliasRelation::SameAs, *subObs);
            subCanon = (canonSub && !canonSub->canonical.empty()) ? canonSub->canonical : *subObs;
        }
        const bool subjectConflictsWithHeld = !subCanon.empty() && subCanon != heldCanon;
        bool allowed = false;
        if (const auto listId = sel->listingIdentity(); listId && !subjectConflictsWithHeld) {
            const auto listObs = resolveTarget(*listId);
            if (listObs && !listObs->empty()
                && (heldListingId.empty() || sameCanonical(*listObs, heldListingId))) {
                const auto listRec = core->recordingForHeldListing(*listObs);
                if (listRec && *listRec && !(*listRec)->empty()
                    && (*listRec == heldRecordingId || *listRec == heldCanon)) {
                    allowed = true;
                }
            }
        }
        if (!allowed && !subCanon.empty() && subCanon == heldCanon) {
            if (const auto listId = sel->listingIdentity()) {
                const auto listObs = resolveTarget(*listId);
                if (listObs && !listObs->empty()
                    && (heldListingId.empty() || sameCanonical(*listObs, heldListingId))) {
                    allowed = true;
                }
            } else {
                allowed = true;
            }
        }
        if (!allowed && sel->effectiveScope() == ExtensionCatalogue::ObservationScope::Public && !subCanon.empty()) {
            allowed = true;
        }
        if (!allowed) return;
    } else if (accountObservation) {
        if (const auto listId = sel->listingIdentity()) {
            if (const auto listObs = core->observationIdentity(*listId);
                listObs && *listObs && !(*listObs)->empty()) {
                if (const auto listRec = core->recordingForHeldListing(**listObs);
                    listRec && *listRec && !(*listRec)->empty() && !accountAuthorizedFor(**listRec)) {
                    return;
                }
            }
        }
        if (const auto subObs = core->observationIdentity(sel->subjectIdentity());
            subObs && *subObs && !(*subObs)->empty() && !accountAuthorizedFor(**subObs)) {
            return;
        }
    }

    std::optional<ExtensionTrackOwnerKey> enrichOwner = heldOwnerKey;
    if (sel && ref) {
        const auto scope = sel->effectiveScope();
        enrichOwner = ExtensionTrackOwnerKey{
            routed.path,
            scope,
            ref->extensionId,
            scope == ExtensionCatalogue::ObservationScope::Public ? QString{} : sel->subjectIdentity().account,
        };
    }
    const QString ownerKeyStr = (enrichOwner && enrichOwner->valid()) ? enrichOwner->cacheKey() : routed.path;
    const QString key = ownerKeyStr + QLatin1Char('|') + display.title
        + QLatin1Char('|') + display.artistName + QLatin1Char('|') + routed.date + QLatin1Char('|')
        + QString::number(display.durationMs) + QLatin1Char('|') + routed.isrc;
    if (m_enrichedExtensionObservationKeys.contains(key)) return;
    if (m_enrichedExtensionObservationKeys.size() >= 2000) {
        m_enrichedExtensionObservationKeys.clear();
    }
    m_enrichedExtensionObservationKeys.insert(key);
    (void)m_catalogueOwner->submit(this, CoreCommand{
        QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
        std::move(*prepared), {}}, {});
}

void AppCore::loadExtensionMetadataCache()
{
    const QString cacheDir = !m_stores.profile().cache.isEmpty()
        ? m_stores.profile().cache
        : QFileInfo(m_stores.artwork()).absolutePath();
    if (cacheDir.isEmpty()) return;
    QFile file(QDir(cacheDir).filePath(QStringLiteral("extension-metadata-v1.json")));
    if (!file.open(QIODevice::ReadOnly)) return;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    if (!doc.isObject()) return;
    const QJsonObject root = doc.object();
    const int version = root.value(QStringLiteral("version")).toInt();
    if (version != 2 && version != 3) return;
    const QJsonObject tracksObj = root.value(QStringLiteral("tracks")).toObject();
    for (auto it = tracksObj.cbegin(); it != tracksObj.cend(); ++it) {
        const QJsonObject o = it.value().toObject();
        CachedExtensionTrackMeta m;
        m.title = o.value(QStringLiteral("title")).toString();
        m.artist = o.value(QStringLiteral("artist")).toString();
        m.album = o.value(QStringLiteral("album")).toString();
        m.date = o.value(QStringLiteral("date")).toString();
        m.durationMs = o.value(QStringLiteral("durationMs")).toInteger();
        m.trackNumber = o.value(QStringLiteral("trackNumber")).toInt();
        m.discNumber = o.value(QStringLiteral("discNumber")).toInt();
        m.albumKey = o.value(QStringLiteral("albumKey")).toString();
        m.artistKey = o.value(QStringLiteral("artistKey")).toString();
        // Version 2 artwork hints lack subject-scoped digest provenance.
        if (version == 3) {
            m.artworkRef = o.value(QStringLiteral("artworkRef")).toString();
            m.artworkSha256 = o.value(QStringLiteral("artworkSha256")).toString();
            m.artworkWidth = o.value(QStringLiteral("artworkWidth")).toInt();
            m.artworkHeight = o.value(QStringLiteral("artworkHeight")).toInt();
            m.artworkProvisional = o.value(QStringLiteral("artworkProvisional")).toBool(false);
        }
        m.listingId = o.value(QStringLiteral("listingId")).toString();
        m.recordingId = o.value(QStringLiteral("recordingId")).toString();
        m.releaseId = o.value(QStringLiteral("releaseId")).toString();
        m.updatedMs = o.value(QStringLiteral("updatedMs")).toInteger();
        m_extensionTrackMetaCache.insert(it.key(), std::move(m));
    }
    const QJsonObject albumsObj = root.value(QStringLiteral("albums")).toObject();
    for (auto it = albumsObj.cbegin(); it != albumsObj.cend(); ++it) {
        const QJsonObject o = it.value().toObject();
        CachedExtensionAlbumMeta m;
        m.title = o.value(QStringLiteral("title")).toString();
        m.date = o.value(QStringLiteral("date")).toString();
        // Version 2 artwork hints lack subject-scoped digest provenance.
        if (version == 3) {
            m.artworkRef = o.value(QStringLiteral("artworkRef")).toString();
            m.artworkSha256 = o.value(QStringLiteral("artworkSha256")).toString();
            m.artworkWidth = o.value(QStringLiteral("artworkWidth")).toInt();
            m.artworkHeight = o.value(QStringLiteral("artworkHeight")).toInt();
            m.artworkProvisional = o.value(QStringLiteral("artworkProvisional")).toBool(false);
        }
        m.listingId = o.value(QStringLiteral("listingId")).toString();
        m.recordingId = o.value(QStringLiteral("recordingId")).toString();
        m.releaseId = o.value(QStringLiteral("releaseId")).toString();
        m.updatedMs = o.value(QStringLiteral("updatedMs")).toInteger();
        m_extensionAlbumMetaCache.insert(it.key(), std::move(m));
    }
    m_extensionMetaLastSavedMs = QDateTime::currentMSecsSinceEpoch();
}

void AppCore::saveExtensionMetadataCache(bool force)
{
    if (!m_extensionMetaCacheDirty) return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!force && (now - m_extensionMetaLastSavedMs) < 3000) return;
    const QString cacheDir = !m_stores.profile().cache.isEmpty()
        ? m_stores.profile().cache
        : QFileInfo(m_stores.artwork()).absolutePath();
    if (cacheDir.isEmpty()) return;
    QDir().mkpath(cacheDir);
    m_extensionMetaCacheDirty = false;
    m_extensionMetaLastSavedMs = now;

    QJsonObject tracksObj;
    for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
        const auto &m = it.value();
        QJsonObject o;
        if (!m.title.isEmpty()) o.insert(QStringLiteral("title"), m.title);
        if (!m.artist.isEmpty()) o.insert(QStringLiteral("artist"), m.artist);
        if (!m.album.isEmpty()) o.insert(QStringLiteral("album"), m.album);
        if (!m.date.isEmpty()) o.insert(QStringLiteral("date"), m.date);
        if (m.durationMs > 0) o.insert(QStringLiteral("durationMs"), m.durationMs);
        if (m.trackNumber > 0) o.insert(QStringLiteral("trackNumber"), m.trackNumber);
        if (m.discNumber > 0) o.insert(QStringLiteral("discNumber"), m.discNumber);
        if (!m.albumKey.isEmpty()) o.insert(QStringLiteral("albumKey"), m.albumKey);
        if (!m.artistKey.isEmpty()) o.insert(QStringLiteral("artistKey"), m.artistKey);
        if (!m.artworkRefDead) {
            if (!m.artworkRef.isEmpty()) o.insert(QStringLiteral("artworkRef"), m.artworkRef);
            if (!m.artworkSha256.isEmpty()) o.insert(QStringLiteral("artworkSha256"), m.artworkSha256);
            if (m.artworkWidth > 0) o.insert(QStringLiteral("artworkWidth"), m.artworkWidth);
            if (m.artworkHeight > 0) o.insert(QStringLiteral("artworkHeight"), m.artworkHeight);
            if (m.artworkProvisional) o.insert(QStringLiteral("artworkProvisional"), true);
        }
        if (!m.listingId.isEmpty()) o.insert(QStringLiteral("listingId"), m.listingId);
        if (!m.recordingId.isEmpty()) o.insert(QStringLiteral("recordingId"), m.recordingId);
        if (!m.releaseId.isEmpty()) o.insert(QStringLiteral("releaseId"), m.releaseId);
        if (m.updatedMs > 0) o.insert(QStringLiteral("updatedMs"), m.updatedMs);
        tracksObj.insert(it.key(), o);
    }
    QJsonObject albumsObj;
    for (auto it = m_extensionAlbumMetaCache.cbegin(); it != m_extensionAlbumMetaCache.cend(); ++it) {
        const auto &m = it.value();
        QJsonObject o;
        if (!m.title.isEmpty()) o.insert(QStringLiteral("title"), m.title);
        if (!m.date.isEmpty()) o.insert(QStringLiteral("date"), m.date);
        if (!m.artworkRefDead) {
            if (!m.artworkRef.isEmpty()) o.insert(QStringLiteral("artworkRef"), m.artworkRef);
            if (!m.artworkSha256.isEmpty()) o.insert(QStringLiteral("artworkSha256"), m.artworkSha256);
            if (m.artworkWidth > 0) o.insert(QStringLiteral("artworkWidth"), m.artworkWidth);
            if (m.artworkHeight > 0) o.insert(QStringLiteral("artworkHeight"), m.artworkHeight);
            if (m.artworkProvisional) o.insert(QStringLiteral("artworkProvisional"), true);
        }
        if (!m.listingId.isEmpty()) o.insert(QStringLiteral("listingId"), m.listingId);
        if (!m.recordingId.isEmpty()) o.insert(QStringLiteral("recordingId"), m.recordingId);
        if (!m.releaseId.isEmpty()) o.insert(QStringLiteral("releaseId"), m.releaseId);
        if (m.updatedMs > 0) o.insert(QStringLiteral("updatedMs"), m.updatedMs);
        albumsObj.insert(it.key(), o);
    }
    QJsonObject root;
    root.insert(QStringLiteral("version"), 3);
    root.insert(QStringLiteral("tracks"), tracksObj);
    root.insert(QStringLiteral("albums"), albumsObj);

    const QString target = QDir(cacheDir).filePath(QStringLiteral("extension-metadata-v1.json"));
    const QString tmp = target + QStringLiteral(".tmp");
    QFile file(tmp);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
        file.close();
        QFile::remove(target);
        QFile::rename(tmp, target);
    }
}

namespace {
using ExtensionCatalogue::ObservationScope;

// The first key is the current route. Retired pins are eligible only with
// routing proof that they belong to that same account.
QVector<ExtensionTrackOwnerKey> artworkOwners(const QString &uri, const QString &extensionId,
                                             const QString &connectionId, const ServiceRoutingTable *routing)
{
    const auto parsed = MediaRef::fromUri(uri);
    if (!parsed || parsed->extensionId != extensionId || connectionId != connectionId.trimmed()) return {};
    if (connectionId.isEmpty()) return {{uri, ObservationScope::Public, extensionId, {}}};
    const auto active = routing ? routing->connectionForAccountPin(extensionId, connectionId) : std::nullopt;
    QVector<ExtensionTrackOwnerKey> keys;
    const auto add = [&](const QString &pin) {
        const ExtensionTrackOwnerKey key{uri, ObservationScope::Account, extensionId, pin};
        if (key.valid() && !keys.contains(key)) keys.append(key);
    };
    if (active && !active->isEmpty()) {
        add(*active);
        if (const auto ext = routing->extension(extensionId)) {
            add(ext->activeAccountId);
            for (const auto &pin : ext->activeAccountConnectionIds) add(pin);
        }
    }
    add(connectionId);
    return keys;
}
} // namespace

std::optional<AppCore::CachedArtworkHint> AppCore::lookupCachedExtensionArtwork(
    const QString &mediaUri, const QString &connectionId, bool *blockedByPinOut) const
{
    if (blockedByPinOut) *blockedByPinOut = false;
    const auto ref = MediaRef::fromUri(mediaUri);
    if (!ref) return std::nullopt;
    const QString extId = ref->extensionId;
    const QString uri = ref->toUri();
    const auto routing = serviceRouting();
    const auto lookup = [&](const QString &pin) -> std::optional<CachedArtworkHint> {
        const auto keys = artworkOwners(uri, extId, pin, routing.get());
        std::optional<CachedArtworkHint> best;
        qint64 newest = -1;
        for (const auto &owner : keys) {
            const auto it = m_extensionTrackMetaCache.constFind(owner.cacheKey());
            if (it == m_extensionTrackMetaCache.cend()) continue;
            const auto consider = [&](const auto &art) {
                if (art.artworkRefDead || art.artworkRef.isEmpty()) return;
                if (best && (best->provisional == art.artworkProvisional
                              ? art.updatedMs <= newest : art.artworkProvisional)) return;
                best = CachedArtworkHint{art.artworkRef, art.artworkSha256, extId, owner.account,
                    it->listingId, it->recordingId, it->releaseId, owner.isPublic(),
                    art.artworkProvisional, art.artworkWidth, art.artworkHeight, it->albumKey};
                newest = art.updatedMs;
            };
            if (!it->artworkRef.isEmpty()) {
                consider(*it);
            } else if (!it->albumKey.isEmpty()) {
                const auto album = m_extensionAlbumMetaCache.constFind(extensionAlbumCacheKey(owner, it->albumKey));
                if (album != m_extensionAlbumMetaCache.cend()) consider(*album);
            }
        }
        return best;
    };
    if (!connectionId.isEmpty()) {
        if (auto hint = lookup(connectionId)) return hint;
    }
    if (auto hint = lookup({})) return hint;

    if (blockedByPinOut != nullptr) {
        const QString acctPrefix = QStringLiteral("ext-owner|1|") + extId + QLatin1Char('|');
        const QString uriSuffix = QLatin1Char('|') + uri;
        for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
            if (!it.key().startsWith(acctPrefix) || !it.key().endsWith(uriSuffix)) continue;
            if (!it.value().artworkRefDead && !it.value().artworkRef.isEmpty()) {
                *blockedByPinOut = true;
                break;
            }
        }
    }
    return std::nullopt;
}

std::optional<AppCore::CachedCoreIds> AppCore::lookupCachedExtensionCoreIds(
    const QString &mediaUri, const QString &connectionId) const
{
    if (mediaUri.isEmpty()) return std::nullopt;
    const auto ref = MediaRef::fromUri(mediaUri);
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) return std::nullopt;

    const QString extId = ref->extensionId;
    const QString uri = ref->toUri();
    const QString trimmedConn = connectionId.trimmed();
    QString normalizedConn = trimmedConn;
    if (!trimmedConn.isEmpty()) {
        if (const auto routing = serviceRouting()) {
            if (const auto active = routing->connectionForAccountPin(extId, trimmedConn);
                active && !active->isEmpty()) {
                normalizedConn = *active;
            }
        }
    }

    CachedCoreIds out;
    const auto mergeFrom = [&](const CachedExtensionTrackMeta &m) {
        if (out.listingId.isEmpty() && !m.listingId.isEmpty()) out.listingId = m.listingId;
        if (out.recordingId.isEmpty() && !m.recordingId.isEmpty()) out.recordingId = m.recordingId;
        if (out.releaseId.isEmpty() && !m.releaseId.isEmpty()) out.releaseId = m.releaseId;
    };

    if (!trimmedConn.isEmpty()) {
        const QStringList candidates = (normalizedConn != trimmedConn)
            ? QStringList{normalizedConn, trimmedConn}
            : QStringList{normalizedConn};
        for (const QString &acct : candidates) {
            const QString acctKey = QStringLiteral("ext-owner|1|") + extId + QLatin1Char('|')
                + acct + QLatin1Char('|') + uri;
            if (const auto it = m_extensionTrackMetaCache.constFind(acctKey);
                it != m_extensionTrackMetaCache.cend()) {
                mergeFrom(it.value());
            }
        }
    }

    const QString pubKey = QStringLiteral("ext-owner|0|") + extId + QStringLiteral("||") + uri;
    if (const auto it = m_extensionTrackMetaCache.constFind(pubKey);
        it != m_extensionTrackMetaCache.cend()) {
        mergeFrom(it.value());
    }

    if (out.empty()) return std::nullopt;
    return out;
}

void AppCore::rememberExtensionTrackMetadata(const Track &rawTrack, bool fresherLive)
{
    if (!rawTrack.hasServiceSource()) return;
    QVector<Track> batch;
    batch.push_back(rawTrack);
    rememberExtensionTrackMetadata(batch, nullptr, /*patchLiveQueue=*/false, fresherLive);
}

void AppCore::rememberExtensionTrackMetadata(const QVector<Track> &tracks,
                                             muzaiten::domain::CoreStore *openedCore,
                                             bool patchLiveQueue,
                                             bool fresherLive)
{
    if (tracks.isEmpty()) return;
    const auto routing = serviceRouting();
    const auto publicLookup = m_extensions ? m_extensions->publicMetadataCacheLookup() : PublicMetadataCacheLookup{};
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    std::optional<muzaiten::domain::CoreStore> localCore;
    muzaiten::domain::CoreStore *corePtr = openedCore;
    bool coreOpenAttempted = (corePtr != nullptr);
    const auto ensureCore = [&]() -> muzaiten::domain::CoreStore * {
        if (!coreOpenAttempted) {
            coreOpenAttempted = true;
            if (m_selectedHistory) {
                if (auto opened = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath())) {
                    localCore.emplace(std::move(*opened));
                    corePtr = &*localCore;
                }
            }
        }
        return corePtr;
    };

    bool anyTrackChanged = false;
    bool anyAlbumChanged = false;
    for (const Track &rawTrack : tracks) {
        if (!rawTrack.hasServiceSource()) continue;
        const auto ownerKey = extensionTrackOwnerKey(rawTrack, routing.get());
        if (!ownerKey || !ownerKey->valid()) continue;
        // The public metadata cache is a Shared destination: title and duration come only
        // from held public catalogue metadata via the Shared helper, never from row fields.
        Track::PersistedDisplayFields display;
        if (ownerKey->isPublic()) {
            display = sharedExtensionDisplayFields(rawTrack, ensureCore(), routing.get(), publicLookup);
        } else {
            display = rawTrack.persistedDisplayFields(Track::Destination::Private);
        }
        const Track &track = rawTrack;
        const QString cacheKey = ownerKey->cacheKey();
        auto &entry = m_extensionTrackMetaCache[cacheKey];
        bool changed = false;
        const auto takeStr = [&](QString &dst, const QString &src) {
            if (!src.isEmpty() && dst != src && (dst.isEmpty() || src.size() > dst.size())) {
                dst = src;
                changed = true;
            }
        };
        if (entry.title.isEmpty() && !display.title.isEmpty()) { entry.title = display.title; changed = true; }
        if (entry.artist.isEmpty() && !display.artistName.isEmpty()) { entry.artist = display.artistName; changed = true; }
        if (entry.album.isEmpty() && !display.albumTitle.isEmpty()) { entry.album = display.albumTitle; changed = true; }
        takeStr(entry.date, track.date.trimmed());
        if (entry.durationMs <= 0 && display.durationMs > 0) { entry.durationMs = display.durationMs; changed = true; }
        if (entry.trackNumber <= 0 && track.trackNumber > 0) { entry.trackNumber = track.trackNumber; changed = true; }
        if (entry.discNumber <= 0 && track.discNumber > 0) { entry.discNumber = track.discNumber; changed = true; }
        if (entry.albumKey.isEmpty() && !track.extensionAlbumKey.isEmpty()) { entry.albumKey = track.extensionAlbumKey; changed = true; }
        if (entry.artistKey.isEmpty() && !track.extensionArtistKey.isEmpty()) { entry.artistKey = track.extensionArtistKey; changed = true; }
        if (entry.listingId.isEmpty() && !track.extensionListingId.isEmpty()) { entry.listingId = track.extensionListingId; changed = true; }
        if (track.localCatalogue) {
            const QString recId = !track.localCatalogue->canonicalRecording.isEmpty()
                ? track.localCatalogue->canonicalRecording
                : track.localCatalogue->recording;
            if (entry.recordingId.isEmpty() && !recId.isEmpty()) { entry.recordingId = recId; changed = true; }
            if (entry.releaseId.isEmpty() && !track.localCatalogue->release.isEmpty()) {
                entry.releaseId = track.localCatalogue->release;
                changed = true;
            }
        }
        const bool artworkOwnerKnown = ownerKey->isPublic() || !track.extensionConnectionId.isEmpty()
            || (track.extensionListing && track.extensionListing->accountScoped)
            || ownerKey->account == ExtensionCatalogue::extensionOwnerAccountToken;
        if (artworkOwnerKnown && track.path == ownerKey->uri && !track.extensionArtworkPublicFallback
            && (entry.albumKey.isEmpty() || track.extensionAlbumKey.isEmpty() || entry.albumKey == track.extensionAlbumKey)
            && applyExtensionArtworkReplacement(
                entry.artworkRef, entry.artworkSha256, entry.artworkWidth, entry.artworkHeight,
                entry.artworkProvisional, entry.artworkRefDead,
                track.extensionArtworkRef, track.extensionArtworkSha256,
                track.extensionArtworkWidth, track.extensionArtworkHeight,
                track.extensionArtworkProvisional, track.extensionArtworkRefDead, fresherLive)) {
            changed = true;
        }
        if (ownerKey->isPublic() && m_extensions && (!entry.title.isEmpty() || entry.durationMs > 0)) {
            m_extensions->notePublicTrackMetadata(cacheKey, entry.title, entry.durationMs);
        }
        if (changed) {
            entry.updatedMs = now;
            if (m_runtimeIpcV2 && (!entry.listingId.isEmpty() || !entry.recordingId.isEmpty() || !entry.releaseId.isEmpty()))
                m_runtimeIpcV2->notifyExtensionArtworkBound(ownerKey->uri, ownerKey->account);
            anyTrackChanged = true;
        }
        if (!track.extensionAlbumKey.isEmpty()) {
            const QString albCacheKey = extensionAlbumCacheKey(*ownerKey, track.extensionAlbumKey);
            auto &alb = m_extensionAlbumMetaCache[albCacheKey];
            bool albChanged = false;
            if (alb.title.isEmpty() && !display.albumTitle.isEmpty()) { alb.title = display.albumTitle; albChanged = true; }
            if (!track.date.trimmed().isEmpty()
                && (alb.date.isEmpty() || track.date.trimmed().size() > alb.date.size())) {
                alb.date = track.date.trimmed();
                albChanged = true;
            }
            // A track's artwork does not establish an album cover.
            if (albChanged) {
                alb.updatedMs = now;
                anyAlbumChanged = true;
            }
        }
    }

    if (anyTrackChanged) {
        m_extensionMetaCacheDirty = true;
        if (m_extensionTrackMetaCache.size() > 12000) {
            QVector<QPair<qint64, QString>> ages;
            ages.reserve(m_extensionTrackMetaCache.size());
            for (auto it = m_extensionTrackMetaCache.cbegin(); it != m_extensionTrackMetaCache.cend(); ++it) {
                ages.append({it.value().updatedMs, it.key()});
            }
            std::sort(ages.begin(), ages.end());
            const int drop = static_cast<int>(m_extensionTrackMetaCache.size()) - 9000;
            for (int i = 0; i < drop && i < ages.size(); ++i) {
                m_extensionTrackMetaCache.remove(ages.at(i).second);
            }
        }
    }
    if (anyAlbumChanged) {
        m_extensionMetaCacheDirty = true;
        if (m_extensionAlbumMetaCache.size() > 4000) {
            QVector<QPair<qint64, QString>> ages;
            ages.reserve(m_extensionAlbumMetaCache.size());
            for (auto it = m_extensionAlbumMetaCache.cbegin(); it != m_extensionAlbumMetaCache.cend(); ++it) {
                ages.append({it.value().updatedMs, it.key()});
            }
            std::sort(ages.begin(), ages.end());
            const int drop = static_cast<int>(m_extensionAlbumMetaCache.size()) - 3000;
            for (int i = 0; i < drop && i < ages.size(); ++i) {
                m_extensionAlbumMetaCache.remove(ages.at(i).second);
            }
        }
    }
    if (anyTrackChanged || anyAlbumChanged) {
        saveExtensionMetadataCache(false);
    }
    if (patchLiveQueue && m_player) {
        if (m_player->mergeExtensionTrackMetadata(tracks, fresherLive) && m_queueSession) {
            m_queueSession->scheduleQueueStateSave();
        }
    }
}

void AppCore::rememberExtensionArtworkSha256(const QString &subjectUri, const QString &extensionId,
                                             const QString &connectionId, const QString &artworkRef,
                                             const QString &sha256Hex)
{
    if (artworkRef.isEmpty() || sha256Hex.size() != 64
        || QString::fromLatin1(QByteArray::fromHex(sha256Hex.toLatin1()).toHex()) != sha256Hex) return;
    updateExtensionArtwork(subjectUri, extensionId, connectionId,
                           {ExtensionArtworkUpdate::Kind::Digest, artworkRef, {}, sha256Hex});
}

void AppCore::markExtensionTrackArtworkRefDead(const QString &subjectUri, const QString &extensionId,
                                               const QString &connectionId, const QString &deadRef)
{
    if (deadRef.isEmpty()) return;
    updateExtensionArtwork(subjectUri, extensionId, connectionId,
                           {ExtensionArtworkUpdate::Kind::Dead, deadRef, {}, {}});
}

void AppCore::healExtensionTrackArtworkRef(const QString &subjectUri, const QString &extensionId,
                                           const QString &connectionId, const QString &newRef,
                                           const QString &newSha256Hex, bool newProvisional,
                                           const QString &requestedRef, bool publicScope)
{
    if (newRef.isEmpty() || (!publicScope && connectionId.isEmpty())) return;
    updateExtensionArtwork(subjectUri, extensionId, publicScope ? QString{} : connectionId,
                           {ExtensionArtworkUpdate::Kind::Heal, requestedRef, newRef, newSha256Hex, newProvisional});
}

void AppCore::updateExtensionArtwork(const QString &subjectUri, const QString &extensionId,
                                     const QString &connectionId, ExtensionArtworkUpdate update)
{
    const auto routing = serviceRouting();
    const auto keys = artworkOwners(subjectUri, extensionId, connectionId, routing.get());
    if (keys.isEmpty()) return;
    const auto &owner = keys.first();
    if (!owner.isPublic() && routing) {
        const auto ext = routing->extension(extensionId);
        if (ext && ext->hasAccountConnections() && !routing->connectionForAccountPin(extensionId, connectionId)) return;
    }

    const auto current = lookupCachedExtensionArtwork(subjectUri, connectionId);
    if (current && current->isPublic == owner.isPublic()) {
        if (current->artworkRef != update.requestedRef
            && (!update.requestedRef.isEmpty() || current->artworkRef != update.resolvedRef)) return;
        if (update.provisional && !current->provisional) return;
        if (update.kind == ExtensionArtworkUpdate::Kind::Digest && !current->artworkSha256.isEmpty()
            && current->artworkSha256 != update.sha256) return;
        update.albumKey = current->albumKey;
    }
    bool changed = false;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const auto &key : keys) {
        auto it = m_extensionTrackMetaCache.find(key.cacheKey());
        if (it == m_extensionTrackMetaCache.end()) {
            if (key != owner || update.kind != ExtensionArtworkUpdate::Kind::Heal) continue;
            CachedExtensionTrackMeta entry;
            entry.albumKey = update.albumKey;
            it = m_extensionTrackMetaCache.insert(key.cacheKey(), std::move(entry));
        }
        if (!update.albumKey.isEmpty() && !it->albumKey.isEmpty() && update.albumKey != it->albumKey) continue;
        if (update.apply(it->artworkRef, it->artworkSha256, it->artworkWidth, it->artworkHeight,
                         it->artworkProvisional, it->artworkRefDead)) {
            it->updatedMs = now;
            changed = true;
        }
    }
    if (changed) {
        m_extensionMetaCacheDirty = true;
        saveExtensionMetadataCache(false);
    }
    if (m_player && m_player->updateExtensionArtwork(owner, update) && m_queueSession)
        m_queueSession->scheduleQueueStateSave();
}

void AppCore::clearExtensionArtworkCacheHints()
{
    bool changed = false;
    for (auto it = m_extensionTrackMetaCache.begin(); it != m_extensionTrackMetaCache.end(); ++it) {
        if (it->artworkRefDead) {
            it->artworkRefDead = false;
            changed = true;
        }
        if (!it->artworkSha256.isEmpty()) {
            it->artworkSha256.clear();
            changed = true;
        }
    }
    for (auto it = m_extensionAlbumMetaCache.begin(); it != m_extensionAlbumMetaCache.end(); ++it) {
        if (it->artworkRefDead) {
            it->artworkRefDead = false;
            changed = true;
        }
        if (!it->artworkSha256.isEmpty()) {
            it->artworkSha256.clear();
            changed = true;
        }
    }
    if (changed) {
        m_extensionMetaCacheDirty = true;
        saveExtensionMetadataCache(false);
    }
}

void AppCore::hydrateExtensionTracks(QVector<Track> &tracks, bool fresherLive)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (tracks.isEmpty()) return;
    const bool hasAnyExtension = std::ranges::any_of(tracks, [](const Track &track) {
        return track.hasServiceSource() || !track.extensionListingId.isEmpty();
    });
    if (!hasAnyExtension) return;

    const auto routing = serviceRouting();
    std::optional<CoreStore> core;
    if (m_selectedHistory) {
        if (auto opened = CoreStore::open(m_selectedHistory->corePath())) core.emplace(std::move(*opened));
    }

    for (Track &track : tracks) {
        if (!track.hasServiceSource() && track.extensionListingId.isEmpty()) continue;
        if (core) QueueSession::hydrateListingIdentity(*core, *routing, track);
    }
    rememberExtensionTrackMetadata(tracks, core ? &*core : nullptr, /*patchLiveQueue=*/false, fresherLive);

    for (Track &track : tracks) {
        if (!track.hasServiceSource() && track.extensionListingId.isEmpty()) continue;
        const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
        const auto ownerKey = extensionTrackOwnerKey(track, routing.get(), &route);
        if (!ownerKey || !ownerKey->valid()) continue;
        if (const auto it = m_extensionTrackMetaCache.constFind(ownerKey->cacheKey()); it != m_extensionTrackMetaCache.cend()) {
            const auto &m = it.value();
            if ((track.title.isEmpty() || (track.extensionAccountDisplayMask & Track::AccountDisplayTitle))
                && !m.title.isEmpty()) {
                track.title = m.title;
                track.clearAccountDisplayField(Track::AccountDisplayTitle);
            }
            if (track.artistName.isEmpty() && !m.artist.isEmpty()) track.artistName = m.artist;
            if (track.albumTitle.isEmpty() && !m.album.isEmpty()) track.albumTitle = m.album;
            if (!m.date.isEmpty() && (track.date.isEmpty() || m.date.size() > track.date.size())) track.date = m.date;
            if ((track.durationMs <= 0 || (track.extensionAccountDisplayMask & Track::AccountDisplayDuration))
                && m.durationMs > 0) {
                track.durationMs = m.durationMs;
                track.clearAccountDisplayField(Track::AccountDisplayDuration);
            }
            if (track.trackNumber <= 0 && m.trackNumber > 0) track.trackNumber = m.trackNumber;
            if (track.discNumber <= 0 && m.discNumber > 0) track.discNumber = m.discNumber;
            if (track.extensionAlbumKey.isEmpty() && !m.albumKey.isEmpty()) track.extensionAlbumKey = m.albumKey;
            if (track.extensionArtistKey.isEmpty() && !m.artistKey.isEmpty()) track.extensionArtistKey = m.artistKey;
            if (track.extensionListingId.isEmpty() && !m.listingId.isEmpty()) track.extensionListingId = m.listingId;
        }
        if (!track.extensionAlbumKey.isEmpty()) {
            const QString albKey = extensionAlbumCacheKey(*ownerKey, track.extensionAlbumKey);
            if (const auto ait = m_extensionAlbumMetaCache.constFind(albKey); ait != m_extensionAlbumMetaCache.cend()) {
                const auto &a = ait.value();
                if (!a.date.isEmpty() && (track.date.isEmpty() || a.date.size() > track.date.size())) track.date = a.date;
            }
        }
        if (track.path != ownerKey->uri) continue;
        const auto hint = lookupCachedExtensionArtwork(track.path,
            !track.extensionListing && track.extensionConnectionId.isEmpty() ? QString{} : ownerKey->account);
        if (hint && (track.extensionAlbumKey.isEmpty() || hint->albumKey.isEmpty()
                     || track.extensionAlbumKey == hint->albumKey)) {
            mergeExtensionArtwork(track, hint->artworkRef, hint->artworkSha256, hint->width, hint->height,
                                  hint->provisional, false, hint->isPublic && !ownerKey->isPublic(), !fresherLive);
        }
    }
    const auto patchLiveQueueOnce = qScopeGuard([this, &tracks, fresherLive]() {
        if (m_player && !tracks.isEmpty()) {
            if (m_player->mergeExtensionTrackMetadata(tracks, fresherLive) && m_queueSession) {
                m_queueSession->scheduleQueueStateSave();
            }
        }
    });
    if (!core) return;
    const auto install = core->installation();
    if (!install || install->listener.empty()) return;
    const auto sourceIndex = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;

    std::vector<std::string> subjects;
    QHash<QString, QVector<qsizetype>> subjectRows;
    for (qsizetype i = 0; i < tracks.size(); ++i) {
        Track &track = tracks[i];
        if (!track.hasServiceSource() && track.extensionListingId.isEmpty()) continue;
        std::optional<MediaRef> ref;
        if (const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
            route.status == ServiceRouteResult::Status::Routed) {
            ref = MediaRef::fromUri(route.uri);
        }
        if (!ref) ref = MediaRef::fromUri(track.path);
        std::string canonical;
        if (track.localCatalogue && !track.localCatalogue->canonicalRecording.isEmpty()) {
            canonical = track.localCatalogue->canonicalRecording.toStdString();
        } else if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
            const std::string raw = track.localCatalogue->recording.toStdString();
            if (const auto grp = core->canonical(AliasRelation::SameAs, raw); grp && !grp->canonical.empty()) {
                canonical = grp->canonical;
            } else {
                canonical = raw;
            }
            track.localCatalogue->canonicalRecording = QString::fromStdString(canonical);
        } else if (ref || !track.extensionListingId.isEmpty()) {
            const auto match = resolveExtensionObservation(*core, *routing, track);
            if (match.found()) {
                auto &id = track.localCatalogue.emplace();
                id.recording = QString::fromStdString(match.recordingId);
                id.observedRecording = id.recording;
                if (const auto grp = core->canonical(AliasRelation::SameAs, match.recordingId); grp && !grp->canonical.empty()) {
                    canonical = grp->canonical;
                } else {
                    canonical = match.recordingId;
                }
                id.canonicalRecording = QString::fromStdString(canonical);
                if (track.extensionListingId.isEmpty() && !match.listingId.empty()) {
                    track.extensionListingId = QString::fromStdString(match.listingId);
                }
            }
        }
        QueueSession::hydrateListingIdentity(*core, *routing, track);
        if (!track.extensionListing && track.extensionConnectionId.isEmpty() && sourceIndex && !canonical.empty() && ref) {
            const QStringList services = routing->declaredServices(ref->extensionId);
            if (const auto group = sourceIndex->find(canonical)) {
                for (const auto &src : group->sources) {
                    const auto *addr = std::get_if<ListingSourceAddress>(&src.address);
                    if (!addr || addr->accountScoped) continue;
                    const QString svc = QString::fromStdString(addr->service);
                    const QString key = QString::fromStdString(addr->key);
                    if (key == ref->item && services.contains(svc)) {
                        track.extensionListing = TrackListingIdentity{
                            .service = svc,
                            .key = key,
                            .ownerExtension = {},
                            .ownerAccount = {},
                            .instance = {},
                            .accountScoped = false,
                        };
                        if (track.extensionListingId.isEmpty())
                            track.extensionListingId = QString::fromStdString(src.accepted.id);
                        track.extensionConnectionId.clear();
                        break;
                    }
                }
            }
        }
        if (canonical.empty()) continue;
        const QString key = QString::fromStdString(canonical);
        auto &rows = subjectRows[key];
        if (rows.isEmpty()) subjects.push_back(canonical);
        rows.push_back(i);
    }
    if (subjects.empty()) return;

    const auto ratings = core->activeRatings(install->listener, subjects);
    if (!ratings || ratings->size() != subjects.size()) return;
    for (std::size_t s = 0; s < subjects.size(); ++s) {
        const auto &rating = ratings->at(s);
        const QVector<qsizetype> rows = subjectRows.value(QString::fromStdString(subjects[s]));
        for (const qsizetype row : rows) {
            if (rating.state == PersonalState::Unobserved) {
                tracks[row].hasUserRating = false;
            } else {
                LocalCatalogue::applyActiveRating(tracks[row], rating);
            }
        }
    }
}

void AppCore::scheduleExtensionQueueBackfill(int delayMs)
{
    if (m_shutdownStarted || !m_extensions || !m_player || m_extensionBackfillScheduled) return;
    m_extensionBackfillScheduled = true;
    QTimer::singleShot(std::max(0, delayMs), this, [this]() {
        m_extensionBackfillScheduled = false;
        pumpExtensionQueueBackfill();
    });
}

void AppCore::pumpExtensionQueueBackfill()
{
    using namespace ExtensionCatalogue;
    if (m_shutdownStarted || !m_extensions || !m_player || m_extensionBackfillInFlight) return;
    const quint64 rev = m_player->queueRevision();
    if (rev != m_extensionBackfillQueueRev) {
        m_extensionBackfillQueueRev = rev;
        m_extensionBackfillRequestsThisRev = 0;
    }
    if (m_extensionBackfillRequestsThisRev >= 30) return;

    const auto statuses = m_extensions->extensions();
    QHash<QString, ExtensionConnectionRef> readyConnections;
    for (const auto &ext : statuses) {
        if (ext.state != ExtensionStatus::State::Ready || !ext.granted.contains(ExtensionCatalogue::capability)) {
            continue;
        }
        for (const auto &conn : ext.connections) {
            if (conn.connected && !conn.retired) {
                readyConnections.insert(ext.id, conn.ref);
                break;
            }
        }
    }
    if (readyConnections.isEmpty()) return;

    const auto routing = m_extensions->serviceRouting();
    const auto &queue = m_player->queue();
    QStringList ytmBatchIds;
    QStringList ytmBatchAttemptKeys;
    qsizetype ytmBatchBytes = 6; // "batch:"
    std::optional<PendingBackfillJob> chosen;
    for (const Track &t : queue) {
        if (!t.hasServiceSource()) continue;
        const bool needsDate = t.date.trimmed().isEmpty();
        const bool needsArt = t.extensionArtworkRef.trimmed().isEmpty() || t.extensionArtworkRefDead;
        const bool needsArtist = t.artistName.trimmed().isEmpty();
        if (!needsDate && !needsArt && !needsArtist) continue;
        const auto route = routing->routeTrack(t, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status != ServiceRouteResult::Status::Routed) continue;
        const auto ref = MediaRef::fromUri(route.uri);
        if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) continue;
        const auto readyIt = readyConnections.constFind(ref->extensionId);
        if (readyIt == readyConnections.cend()) continue;
        const QString &activeConnId = readyIt.value().id;
        const bool publicListing = t.extensionListing && !t.extensionListing->accountScoped;
        if (!publicListing && route.connectionId != activeConnId) continue;
        const auto ownerKey = extensionTrackOwnerKey(t, routing.get(), &route);
        if (!ownerKey || !ownerKey->valid()) continue;

        if (ref->extensionId == QLatin1String("org.muzaiten.ytm")) {
            const QString attemptKey = QStringLiteral("rec|") + ownerKey->cacheKey();
            if (m_extensionBackfillAttempted.contains(attemptKey)
                || m_extensionBackfillInFlightKeys.contains(attemptKey)) {
                continue;
            }
            const qsizetype itemBytes = ref->item.toUtf8().size() + (ytmBatchIds.isEmpty() ? 0 : 1);
            if (!ytmBatchIds.contains(ref->item) && ytmBatchIds.size() < 38
                && ytmBatchBytes + itemBytes <= 480) {
                ytmBatchIds.append(ref->item);
                ytmBatchAttemptKeys.append(attemptKey);
                ytmBatchBytes += itemBytes;
            }
            continue;
        }

        const QString primary = routing ? routing->primaryService(ref->extensionId) : QString{};
        const QString service = primary.isEmpty() ? ref->extensionId : primary;
        if (!t.extensionAlbumKey.isEmpty()) {
            const QString attemptKey = QStringLiteral("alb|") + extensionAlbumCacheKey(*ownerKey, t.extensionAlbumKey);
            if (!m_extensionBackfillAttempted.contains(attemptKey)
                && !m_extensionBackfillInFlightKeys.contains(attemptKey)) {
                chosen = PendingBackfillJob{ref->extensionId, activeConnId, service, t.extensionAlbumKey, {}, route.uri, attemptKey};
                break;
            }
        }
        if (!chosen) {
            const QString attemptKey = QStringLiteral("rec|") + ownerKey->cacheKey();
            if (!m_extensionBackfillAttempted.contains(attemptKey)
                && !m_extensionBackfillInFlightKeys.contains(attemptKey)) {
                chosen = PendingBackfillJob{ref->extensionId, activeConnId, service, {}, ref->item, route.uri, attemptKey};
            }
        }
    }
    QStringList attemptKeys;
    if (!ytmBatchIds.isEmpty()) {
        attemptKeys = ytmBatchAttemptKeys;
        const QString ytmId = QStringLiteral("org.muzaiten.ytm");
        const QString ytmPrimary = routing ? routing->primaryService(ytmId) : QString{};
        chosen = PendingBackfillJob{
            ytmId,
            readyConnections.value(ytmId).id,
            ytmPrimary.isEmpty() ? QStringLiteral("ytm") : ytmPrimary,
            {},
            QStringLiteral("batch:") + ytmBatchIds.join(QLatin1Char(',')),
            {},
            {}
        };
    } else if (!chosen) {
        return;
    } else if (!chosen->attemptKey.isEmpty()) {
        attemptKeys.append(chosen->attemptKey);
    }

    const auto connIt = readyConnections.constFind(chosen->extensionId);
    if (connIt == readyConnections.cend()) return;

    m_extensionBackfillInFlight = true;
    for (const QString &key : attemptKeys) {
        m_extensionBackfillInFlightKeys.insert(key);
    }
    ++m_extensionBackfillRequestsThisRev;

    const bool isRelease = !chosen->albumKey.isEmpty();
    const bool isBatch = !isRelease && chosen->itemKey.startsWith(QLatin1String("batch:"));
    Reference queryRef;
    SubjectKind queryKind = SubjectKind::Recording;
    if (isRelease) {
        const auto relDecl = routing ? routing->serviceItem(chosen->extensionId, QStringLiteral("release")) : std::nullopt;
        queryRef = relDecl
            ? Reference{relDecl->service, relDecl->item, chosen->albumKey}
            : Reference{chosen->service, QStringLiteral("release"), chosen->albumKey};
        queryKind = SubjectKind::Release;
    } else {
        const auto playDecl = routing ? routing->playableServiceItem(chosen->extensionId) : std::nullopt;
        queryRef = playDecl
            ? Reference{playDecl->service, playDecl->item, chosen->itemKey}
            : Reference{chosen->service, QStringLiteral("recording"), chosen->itemKey};
        queryKind = (playDecl && playDecl->subjectKind == QLatin1String("track"))
            ? SubjectKind::Track
            : SubjectKind::Recording;
    }
    const QString extId = chosen->extensionId;
    const QString connId = connIt.value().id;
    const QPointer<AppCore> guard(this);

    m_extensions->requestCatalogue(m_extensionBackfillOwner, extId, connIt.value(),
        Detail{queryRef, queryKind, {}, isRelease ? 200 : (isBatch ? 50 : 1)},
        [guard, extId, connId, attemptKeys, queryRef, isRelease](Async::Result<ExtensionCatalogue::Result> reply) {
            if (!guard || guard->m_shutdownStarted) return;
            guard->m_extensionBackfillInFlight = false;
            for (const QString &key : attemptKeys) {
                guard->m_extensionBackfillInFlightKeys.remove(key);
            }
            const auto replyRouting = guard->serviceRouting();
            const bool succeeded = reply.ok() && reply.value
                && replyRouting->connectionForAccountPin(extId, connId) == connId;
            if (succeeded) {
                for (const QString &key : attemptKeys) {
                    guard->m_extensionBackfillAttempted.insert(key);
                    guard->m_extensionBackfillFailCounts.remove(key);
                }
                if (guard->m_extensionBackfillAttempted.size() > 8000) {
                    guard->m_extensionBackfillAttempted.clear();
                }
                const auto &res = *reply.value;
                const QStringList replyServices = replyRouting->declaredServices(extId);
                bool releasePublic = false;
                QString releaseDate;
                QString releaseTitle;
                QString releaseKey;
                std::optional<ExtensionCatalogue::Artwork> releaseArt;
                if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
                    if (isRelease && root->kind == SubjectKind::Release && root->source.ref == queryRef) {
                        releasePublic = isEffectivePublicCatalogueSource(*replyRouting, extId, root->source)
                            && isPublicCatalogueSubject(replyServices, *root);
                        releaseKey = root->source.ref.key;
                        if (const auto *t = std::get_if<QString>(&root->fields.title)) releaseTitle = *t;
                        if (const auto *r = std::get_if<QString>(&root->fields.released)) releaseDate = *r;
                        releaseArt = root->artwork;
                        if (releaseArt && !releaseKey.isEmpty()) {
                            const ExtensionTrackOwnerKey owner{{}, releasePublic ? ObservationScope::Public : ObservationScope::Account,
                                                               extId, releasePublic ? QString{} : connId};
                            auto &album = guard->m_extensionAlbumMetaCache[extensionAlbumCacheKey(owner, releaseKey)];
                            if (applyExtensionArtworkReplacement(
                                    album.artworkRef, album.artworkSha256, album.artworkWidth, album.artworkHeight,
                                    album.artworkProvisional, album.artworkRefDead, releaseArt->ref,
                                    releaseArt->sha256 ? QString::fromLatin1(releaseArt->sha256->toHex()) : QString{},
                                    releaseArt->width.value_or(0), releaseArt->height.value_or(0),
                                    releaseArt->provisional, false, true)) {
                                album.updatedMs = QDateTime::currentMSecsSinceEpoch();
                                guard->m_extensionMetaCacheDirty = true;
                            }
                        }
                    }
                }
                QHash<ExtensionTrackOwnerKey, Track> updatesByKey;
                const auto collectItem = [&](const ExtensionCatalogue::Item &item) {
                    auto projected = projectTrackFromItem(extId, connId, replyRouting.get(), item, false);
                    if (!projected) return;
                    Track t = std::move(*projected);
                    const bool itemPublic = t.extensionListing && !t.extensionListing->accountScoped;
                    const bool allowReleaseFallback = (!itemPublic || releasePublic) && !releaseKey.isEmpty()
                        && (t.extensionAlbumKey.isEmpty() || t.extensionAlbumKey == releaseKey);
                    if (allowReleaseFallback && t.albumTitle.isEmpty() && !releaseTitle.isEmpty()) t.albumTitle = releaseTitle;
                    if (allowReleaseFallback && t.extensionAlbumKey.isEmpty() && !releaseKey.isEmpty()) t.extensionAlbumKey = releaseKey;
                    if (allowReleaseFallback && t.date.isEmpty() && !releaseDate.isEmpty()) t.date = releaseDate;
                    if (allowReleaseFallback && releaseArt)
                        applyReleaseArtwork(t, releaseKey, releasePublic, *releaseArt);
                    guard->rememberExtensionTrackMetadata(t);
                    if (const auto itemOwner = extensionTrackOwnerKey(t, replyRouting.get()); itemOwner && itemOwner->valid()) {
                        updatesByKey.insert(*itemOwner, std::move(t));
                    }
                };
                if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
                    collectItem(*root);
                }
                for (const auto &child : res.detailItems) {
                    collectItem(child);
                }
                QVector<Track> updates;
                updates.reserve(updatesByKey.size());
                for (auto it = updatesByKey.begin(); it != updatesByKey.end(); ++it) {
                    updates.append(std::move(it.value()));
                }
                if (!updates.isEmpty() && guard->m_player && guard->m_player->mergeExtensionTrackMetadata(updates)) {
                    for (const Track &u : updates) {
                        guard->enrichExtensionTrackObservation(u);
                    }
                    if (guard->m_queueSession) {
                        guard->m_queueSession->scheduleQueueStateSave();
                    }
                }
            } else if (reply.status != Async::Status::Canceled) {
                for (const QString &key : attemptKeys) {
                    const int fails = ++guard->m_extensionBackfillFailCounts[key];
                    if (fails >= 2) {
                        guard->m_extensionBackfillAttempted.insert(key);
                        guard->m_extensionBackfillFailCounts.remove(key);
                    }
                }
                if (guard->m_extensionBackfillFailCounts.size() > 8000) {
                    guard->m_extensionBackfillFailCounts.clear();
                }
            }
            if (reply.status != Async::Status::Canceled) {
                guard->scheduleExtensionQueueBackfill(succeeded ? 250 : 2000);
            }
        });
}

void AppCore::propagatePreferenceToExtension(const Track &track, const QString &recordingSubject,
                                             const QString &preference, bool playbackCheckOnly)
{
    Q_UNUSED(recordingSubject);
    if (m_shutdownStarted || !m_extensions || !track.hasServiceSource()) return;
    const auto route = serviceRouting()->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    const bool routed = route.status == ServiceRouteResult::Status::Routed;
    const auto ref = MediaRef::fromUri(routed ? route.uri : track.path);
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) return;
    if (!m_extensions->canSendTrackFeedback(ref->extensionId)) return;

    const QString extId = ref->extensionId;
    const QString itemKey = ref->item;
    const QString targetConnectionId = routed ? route.connectionId : track.extensionConnectionId;
    const bool usesConnections = m_extensions->extensionUsesConnections(extId);
    if (usesConnections) {
        const QString openConnectionId = m_extensions->activeConnectionId(extId);
        if (!routed || targetConnectionId.isEmpty() || openConnectionId.isEmpty() || openConnectionId != targetConnectionId) {
            qInfo("extension-feedback: skipping feedback for %s (%s)",
                  qPrintable(extId),
                  targetConnectionId.isEmpty() ? "occurrence is unpinned" : "occurrence connection is not open");
            return;
        }
    } else if (!targetConnectionId.isEmpty()) {
        qInfo("extension-feedback: skipping feedback for %s (extension does not use connections for pinned occurrence)",
              qPrintable(extId));
        return;
    }
    if (!routed) return;
    const QString cacheKey = extId + QLatin1Char('|') + targetConnectionId + QLatin1Char('|') + itemKey;

    QString desiredFeedback;
    QString desiredState;
    if (preference == QLatin1String("like")) {
        desiredFeedback = QStringLiteral("like");
        desiredState = QStringLiteral("like");
    } else if (preference == QLatin1String("dislike")) {
        if (m_extensionsWithoutDislike.contains(extId)) {
            desiredFeedback = QStringLiteral("clear");
            desiredState = QStringLiteral("indifferent");
        } else {
            desiredFeedback = QStringLiteral("dislike");
            desiredState = QStringLiteral("dislike");
        }
    } else {
        desiredFeedback = QStringLiteral("clear");
        desiredState = QStringLiteral("indifferent");
    }

    const QString cachedState = m_syncedServiceFeedback.value(cacheKey);
    const QString observedState = track.extensionLikeStatus.trimmed().toLower();
    const QString knownRemote = !cachedState.isEmpty() ? cachedState : observedState;

    if (playbackCheckOnly) {
        if (knownRemote == desiredState) return;
        if (desiredFeedback == QLatin1String("clear") && knownRemote.isEmpty()) return;
    }

    const QPointer<AppCore> guard(this);
    m_extensions->sendTrackFeedback(extId, itemKey, desiredFeedback,
        [guard, extId, itemKey, targetConnectionId, usesConnections, cacheKey, desiredFeedback, desiredState]
        (Async::Result<ExtensionTrackFeedbackResult> res) {
            if (!guard || guard->m_shutdownStarted) return;
            if (res.ok()) {
                if (guard->m_syncedServiceFeedback.size() >= 4000) {
                    guard->m_syncedServiceFeedback.clear();
                }
                guard->m_syncedServiceFeedback.insert(cacheKey, desiredState);
                return;
            }
            if (desiredFeedback == QLatin1String("dislike")) {
                const QString code = res.error.code.trimmed().toLower();
                const QString msg = res.error.message.trimmed().toLower();
                const bool dislikeUnsupported = code == QLatin1String("unsupported")
                    || code == QLatin1String("unsupported_feedback")
                    || code == QLatin1String("invalid_feedback")
                    || code == QLatin1String("not_supported")
                    || msg.contains(QLatin1String("dislike"));
                if (dislikeUnsupported && guard->m_extensions) {
                    guard->m_extensionsWithoutDislike.insert(extId);
                    if (usesConnections && guard->m_extensions->activeConnectionId(extId) != targetConnectionId) {
                        qInfo("extension-feedback: skipping fallback feedback for %s (occurrence connection is no longer open)",
                              qPrintable(extId));
                        return;
                    }
                    guard->m_extensions->sendTrackFeedback(extId, itemKey, QStringLiteral("clear"),
                        [guard, cacheKey](Async::Result<ExtensionTrackFeedbackResult> clearRes) {
                            if (guard && !guard->m_shutdownStarted && clearRes.ok()) {
                                if (guard->m_syncedServiceFeedback.size() >= 4000) {
                                    guard->m_syncedServiceFeedback.clear();
                                }
                                guard->m_syncedServiceFeedback.insert(cacheKey, QStringLiteral("indifferent"));
                            }
                        },
                        targetConnectionId);
                }
            }
        },
        targetConnectionId);
}

void AppCore::syncExtensionPreferenceOnPlayback(const Track &track,
                                                const muzaiten::domain::CoreStore *openedCore,
                                                std::string_view knownRecordingId)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    if (m_shutdownStarted || !m_selectedHistory || !m_extensions || !track.hasServiceSource()) return;
    const auto route = serviceRouting()->routeTrack(track);
    if (route.status != ServiceRouteResult::Status::Routed) return;
    const auto ref = MediaRef::fromUri(route.uri);
    if (!ref || !m_extensions->canSendTrackFeedback(ref->extensionId)) return;

    std::optional<CoreStore> ownedCore;
    const CoreStore *core = openedCore;
    if (core == nullptr) {
        auto opened = CoreStore::open(m_selectedHistory->corePath());
        if (!opened) return;
        ownedCore.emplace(std::move(*opened));
        core = &*ownedCore;
    }
    const auto install = core->installation();
    if (!install || install->listener.empty()) return;

    std::string recording;
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
        recording = track.localCatalogue->recording.toStdString();
    } else if (!knownRecordingId.empty()) {
        recording.assign(knownRecordingId);
    } else if (openedCore == nullptr) {
        const auto match = resolveExtensionObservation(*core, *serviceRouting(), track);
        if (match.found()) recording = match.recordingId;
    }
    if (recording.empty()) return;

    const auto prefView = core->preferenceView(install->listener, recording);
    if (!prefView) return;
    if (prefView->state == PersonalState::Set && prefView->value) {
        const QString prefStr = *prefView->value == Preference::Like
            ? QStringLiteral("like")
            : QStringLiteral("dislike");
        propagatePreferenceToExtension(track, QString::fromStdString(recording), prefStr, /*playbackCheckOnly=*/true);
    } else if (prefView->state == PersonalState::Cleared) {
        const QString cacheKey = ref->extensionId + QLatin1Char('|') + route.connectionId + QLatin1Char('|') + ref->item;
        const QString cached = m_syncedServiceFeedback.value(cacheKey);
        const QString knownRemote = !cached.isEmpty() ? cached : track.extensionLikeStatus.trimmed().toLower();
        if (knownRemote == QLatin1String("like") || knownRemote == QLatin1String("dislike")) {
            propagatePreferenceToExtension(track, QString::fromStdString(recording),
                                           QStringLiteral("clear"), /*playbackCheckOnly=*/true);
        }
    }
}

void AppCore::installDynamicQueueContinuation(DynamicQueueContinuation continuation)
{
    if (!m_player || m_player->queue().isEmpty()) {
        clearDynamicQueueContinuation();
        return;
    }
    clearDynamicQueueContinuation();
    continuation.continuationId = ++m_dynamicQueueContinuationSerial;
    const auto &queue = m_player->queue();
    continuation.tail = queue.last().queueOccurrenceId;
    if (continuation.kind != QLatin1String("generated")) {
        continuation.finiteOccurrences.reserve(queue.size());
        for (const Track &track : queue) {
            if (!track.queueOccurrenceId.isEmpty()) {
                continuation.finiteOccurrences.insert(track.queueOccurrenceId);
            }
        }
    }
    m_dynamicQueueContinuation = std::move(continuation);
    emit dynamicQueueStateChanged();
    QTimer::singleShot(0, this, [this] { maybeTopUpDynamicQueue(m_player->queueIndex()); });
}

int AppCore::lastFiniteOccurrenceIndex(const DynamicQueueContinuation &continuation) const
{
    if (!m_player) return -1;
    const auto &queue = m_player->queue();
    if (!continuation.finiteOccurrences.isEmpty()) {
        for (int i = static_cast<int>(queue.size()) - 1; i >= 0; --i) {
            if (continuation.finiteOccurrences.contains(queue.at(i).queueOccurrenceId)) {
                return i;
            }
        }
        return -1;
    }
    return continuation.tail.isEmpty() ? -1 : m_player->indexOfOccurrence(continuation.tail);
}

int AppCore::finiteContinuationInsertIndex(const DynamicQueueContinuation &continuation) const
{
    if (!m_player) return 0;
    const auto &queue = m_player->queue();
    const int lastFinite = lastFiniteOccurrenceIndex(continuation);
    if (lastFinite < 0) return static_cast<int>(queue.size());
    int pos = lastFinite + 1;
    const int cur = m_player->queueIndex();
    const int pnEnd = m_player->playNextInsertIndex();
    while (pos < queue.size()) {
        if (cur >= 0 && pnEnd > cur + 1 && pos >= cur + 1 && pos < pnEnd) {
            ++pos;
        } else if (cur >= 0 && pos <= cur
                   && continuation.playNextDetours.contains(queue.at(pos).queueOccurrenceId)) {
            ++pos;
        } else {
            break;
        }
    }
    return pos;
}

void AppCore::clearDynamicQueueContinuation()
{
    const bool changed = m_dynamicQueueContinuation || m_queueRequest || m_serviceRadio || !m_exhaustedTail.isEmpty();
    m_queueRequest.reset();
    m_serviceRadio.reset();
    m_exhaustedTail.clear();
    m_exhaustedSeed.clear();
    m_exhaustedOrigin.clear();
    if (m_dynamicQueueContinuation) {
        m_dynamicQueueContinuation.reset();
        if (m_extensions && !m_settingDynamicQueue) m_extensions->closeCatalogue(m_dynamicQueueOwner);
    }
    if (changed) emit dynamicQueueStateChanged();
}

bool AppCore::automaticAdvanceAllowed() const
{
    return queueAutoplay() && m_player && m_player->repeatMode() == RepeatMode::Off
        && m_player->stopAfterStatus().mode == PlayerCore::StopAfterMode::None;
}

void AppCore::maybeTopUpDynamicQueue(int currentIndex)
{
    if (m_shutdownStarted || m_settingDynamicQueue || m_appendingContinuation || !m_player
        || m_player->radioActive() || dynamicQueueLoading() || currentIndex < 0
        || !m_playback || m_playback->state() != PlaybackBackend::State::Playing
        || m_player->repeatMode() == RepeatMode::One
        || m_player->stopAfterStatus().mode != PlayerCore::StopAfterMode::None) return;
    if (m_dynamicQueueContinuation && (m_dynamicQueueContinuation->retryManually
        || m_dynamicQueueContinuation->kind == QLatin1String("unknown"))) return;
    if (m_serviceRadio && m_serviceRadio->retryManually) return;
    const bool finite = queueContinuationKind() == QLatin1String("finite");
    if (finite) {
        if (!m_dynamicQueueContinuation) return;
        const int lastFinite = lastFiniteOccurrenceIndex(*m_dynamicQueueContinuation);
        if (lastFinite < 0) return;
        const int insertAt = finiteContinuationInsertIndex(*m_dynamicQueueContinuation);
        const int triggerRow = std::max(lastFinite, insertAt - 1);
        const bool nearBoundary = (currentIndex <= triggerRow && triggerRow - currentIndex <= 2)
            || (m_player->shuffleMode() != ShuffleMode::Off && !m_player->shuffleHasPendingRows());
        if (nearBoundary) requestQueueContinuation(true);
        return;
    }
    if (m_player->repeatMode() != RepeatMode::Off || !queueAutoplay()
        || m_player->shuffleHasPendingRows()) return;
    const int index = m_player->continuationSeedIndex();
    if (index >= 0 && index - currentIndex <= 2) requestQueueContinuation(true);
}

void AppCore::requestMoreDynamicQueueTracks()
{
    requestQueueContinuation(false);
}

void AppCore::requestQueueContinuation(bool automatic)
{
    if (m_shutdownStarted || !m_player || dynamicQueueLoading()) return;
    if (m_player->radioActive()) {
        if (!automatic) appendRadioBatch(m_radioBatchSize);
        return;
    }
    // Finite membership is anchored to the collection. Recommendation
    // requests also pin the selected seed, which can precede the tail.
    const bool collection = m_dynamicQueueContinuation
        && m_dynamicQueueContinuation->kind != QLatin1String("generated");
    const bool finite = collection && m_dynamicQueueContinuation->kind == QLatin1String("finite");
    const int tailIndex = finite ? lastFiniteOccurrenceIndex(*m_dynamicQueueContinuation)
                                 : m_player->continuationSeedIndex();
    if (tailIndex < 0) {
        if (finite) clearDynamicQueueContinuation();
        return;
    }
    const Track &tailTrack = m_player->queue().at(tailIndex);
    const auto resolved = collection ? AutoplayResolution{} : resolveQueueAutoplay();
    if (!collection && !resolved.canGenerate) return;
    if (collection || resolved.continueGeneratedCatalogue) {
        if (!m_dynamicQueueContinuation || m_dynamicQueueContinuation->nextCursor.isNull()) return;
        const auto request = ++m_queueRequestSerial;
        m_queueRequest = QueueRequest{request, m_player->queueRevision(), tailTrack.queueOccurrenceId,
                                      tailTrack.queueOccurrenceId, tailTrack.path, automatic,
                                      m_playbackIntent, m_queueAutoplaySourcePref, resolved.origin, true,
                                      m_dynamicQueueContinuation->continuationId, m_transportIntent};
        emit dynamicQueueStateChanged();
        if (!acceptQueueRequest(request)) return finishQueueRequest(request);
        requestCataloguePage(request);
        return;
    }
    if (resolved.seedIndex < 0 || resolved.seedIndex >= m_player->queue().size()) return;
    const Track seed = m_player->queue().at(resolved.seedIndex);
    const auto request = ++m_queueRequestSerial;
    m_queueRequest = QueueRequest{request, m_player->queueRevision(), tailTrack.queueOccurrenceId,
                                  seed.queueOccurrenceId, seed.path, automatic,
                                  m_playbackIntent, m_queueAutoplaySourcePref, resolved.origin, false, 0, m_transportIntent};
    emit dynamicQueueStateChanged();
    if (!acceptQueueRequest(request)) return finishQueueRequest(request);
    if (resolved.continueServiceRadio || !resolved.extensionId.isEmpty()) {
        requestServiceRecommendations(seed, request);
    } else {
        requestLocalRecommendations(seed, request);
    }
}

bool AppCore::acceptQueueRequest(quint64 request) const
{
    if (m_shutdownStarted || !m_player || !m_queueRequest || m_queueRequest->id != request
        || m_player->radioActive()) return false;
    const bool finite = queueContinuationKind() == QLatin1String("finite");
    if (finite) {
        if (!m_dynamicQueueContinuation
            || m_dynamicQueueContinuation->continuationId != m_queueRequest->continuationId
            || lastFiniteOccurrenceIndex(*m_dynamicQueueContinuation) < 0) {
            return false;
        }
        const bool blockedByRepeat = m_player->repeatMode() == RepeatMode::One;
        const bool blockedByStopAfter = m_player->stopAfterStatus().mode != PlayerCore::StopAfterMode::None;
        if (m_queueRequest->transportIntent != m_transportIntent && (blockedByRepeat || blockedByStopAfter)) {
            return false;
        }
        if (m_queueRequest->automatic && (!m_playback || m_playback->state() != PlaybackBackend::State::Playing
            || blockedByRepeat || blockedByStopAfter)) {
            return false;
        }
        return true;
    }
    if (m_queueRequest->revision != m_player->queueRevision()) return false;
    const bool blockedByRepeat = m_player->repeatMode() != RepeatMode::Off;
    if (m_queueRequest->intent != m_playbackIntent && (blockedByRepeat
        || m_player->stopAfterStatus().mode != PlayerCore::StopAfterMode::None)) return false;
    if (m_queueRequest->automatic && (m_queueRequest->intent != m_playbackIntent
        || !m_playback || m_playback->state() != PlaybackBackend::State::Playing
        || blockedByRepeat
        || m_player->stopAfterStatus().mode != PlayerCore::StopAfterMode::None
        || !queueAutoplay())) return false;
    const int tailIndex = m_player->continuationSeedIndex();
    if (tailIndex < 0 || m_player->queue().at(tailIndex).queueOccurrenceId != m_queueRequest->tail) return false;
    if (m_queueRequest->catalogueContinuation) {
        return m_dynamicQueueContinuation
            && m_dynamicQueueContinuation->continuationId == m_queueRequest->continuationId
            && m_queueRequest->preference == m_queueAutoplaySourcePref
            && m_player->queue().at(tailIndex).path == m_queueRequest->path;
    }
    if (m_queueRequest->preference != m_queueAutoplaySourcePref) return false;
    const auto resolved = resolveQueueAutoplay();
    if (!resolved.canGenerate || resolved.origin != m_queueRequest->origin
        || resolved.seedIndex < 0 || resolved.seedIndex >= m_player->queue().size()) {
        return false;
    }
    const Track &liveSeed = m_player->queue().at(resolved.seedIndex);
    return liveSeed.queueOccurrenceId == m_queueRequest->seedOccurrenceId
        && liveSeed.path == m_queueRequest->path;
}

void AppCore::finishQueueRequest(quint64 request)
{
    if (!m_queueRequest || m_queueRequest->id != request) return;
    const bool superseded = m_queueRequest->automatic
        && (m_queueRequest->intent != m_playbackIntent || m_queueRequest->transportIntent != m_transportIntent);
    m_queueRequest.reset();
    emit dynamicQueueStateChanged();
    if (superseded && !m_shutdownStarted)
        QTimer::singleShot(0, this, [this] { maybeTopUpDynamicQueue(m_player->queueIndex()); });
}

QStringList AppCore::appendContinuation(QVector<Track> tracks, bool generated, int insertAt)
{
    if (tracks.isEmpty()) return {};
    QScopedValueRollback appending(m_appendingContinuation, true);
    if (tracks.first().hasServiceSource()) hydrateExtensionTracks(tracks);
    m_queueSession->setPlaylistMirrorSuppressed(true);
    QStringList ids;
    if (generated) {
        m_player->injectTracks(tracks);
    } else {
        const int target = insertAt >= 0 ? insertAt : static_cast<int>(m_player->queue().size());
        ids = m_player->insertContinuationTracksAt(target, tracks);
    }
    m_queueSession->setPlaylistMirrorSuppressed(false);
    if (tracks.first().hasServiceSource()) scheduleExtensionQueueBackfill();
    return ids;
}

void AppCore::requestLocalRecommendations(const Track &seed, quint64 request)
{
    QSet<QString> excluded;
    for (const auto &track : m_player->queue()) {
        if (!track.hasServiceSource()) excluded.insert(track.path);
    }
    prepareRadioOnWorker<QVector<Track>>(
        [seed, excluded, count = m_radioBatchSize, exploration = radioExploration(),
         weights = radioScoringWeights(), decay = radioSessionDecay()](const RadioSources &sources) {
            auto inputs = prepareSeededRadio(sources, {seed.path});
            if (inputs.seedsMissing || inputs.anchors.isEmpty()) return QVector<Track>{};
            RadioSession session(std::move(inputs.pool), std::move(inputs.affinities), std::move(inputs.genreIdf),
                                 inputs.anchors.first(), exploration, QDateTime::currentSecsSinceEpoch(),
                                 nullptr, weights, std::move(inputs.embeddings), decay);
            session.notePlayed(sources.trackForPath(seed.path));
            auto blocked = excluded;
            return session.nextTracks(count, excluded, [&](const QString &path) {
                auto pick = sources.resolvePick(path, blocked);
                if (!pick.path.isEmpty()) blocked.insert(pick.path);
                return pick;
            });
        },
        [this, request, seed](RadioPrepared<QVector<Track>> prepared) {
            if (!acceptQueueRequest(request) || !prepared.storesOpen
                || prepared.libraryRevision != liveLibraryRevision()) return finishQueueRequest(request);
            const auto sources = radioSources();
            const auto live = sources.trackForPath(seed.path);
            if (live.path.isEmpty() || live.missing || live.hasServiceSource()
                || (seed.localFile && (!live.localFile || live.localFile->id != seed.localFile->id
                    || live.localFile->placementVersion != seed.localFile->placementVersion)))
                return finishQueueRequest(request);
            prepared.result.removeIf([&](const Track &track) {
                return track.hasServiceSource() || track.path == seed.path || track.missing
                    || sources.trackFlag(track, Database::TrackFlag::NeverRadio);
            });
            if (prepared.result.isEmpty()) {
                const int tailIdx = m_player->continuationSeedIndex();
                m_exhaustedTail = (tailIdx >= 0 && tailIdx < m_player->queue().size())
                    ? m_player->queue().at(tailIdx).queueOccurrenceId
                    : seed.queueOccurrenceId;
                m_exhaustedSeed = seed.queueOccurrenceId;
                m_exhaustedOrigin = QStringLiteral("local");
            }
            if (m_queueSession) m_queueSession->beginGeneratedBatch(QStringLiteral("autoplay"), false);
            appendContinuation(std::move(prepared.result), true);
            finishQueueRequest(request);
        });
}

QJsonObject AppCore::installServiceRadio(QVector<Track> tracks, QString seedPath,
                                         const ExtensionCatalogue::Session &session,
                                         std::optional<DynamicQueueContinuation> cursor,
                                         const QString &actor)
{
    if (tracks.isEmpty() || m_shutdownStarted) return {{QStringLiteral("error"), QStringLiteral("Empty radio")}};
    QScopedValueRollback setting(m_settingDynamicQueue, true);
    clearDynamicQueueContinuation();
    const Track current = m_player->currentTrack();
    const bool keep = m_playback->hasSource() && m_playback->state() != PlaybackBackend::State::Stopped
        && (current.path == seedPath || current.path == tracks.first().path)
        && (m_extensions->readyTrackSession(current, QStringLiteral("radio")) == session
            || m_extensions->readyTrackSession(current, QStringLiteral("catalogue")) == session);
    QJsonObject receipt;
    if (keep) {
        if (!m_queueSession->detachObservedQueue())
            return {{QStringLiteral("error"), QStringLiteral("Could not save the playlist draft.")}};
        stopRadio();
        m_queueSession->pushQueueSnapshotToBacklog(
            m_queueSession->captureCurrentQueueSnapshot(QStringLiteral("radio")));
        m_player->clearKeepingCurrent(actor);
        tracks.removeIf([&](const Track &track) { return track.path == current.path; });
        m_queueSession->beginGeneratedBatch(QStringLiteral("radio"), true);
        appendContinuation(std::move(tracks), true);
    } else {
        receipt = submitQueueTracks(tracks, QueuePlacement::Replace, true, 0, actor);
        QStringList ids;
        for (const auto &row : m_player->queue())
            if (row.path != seedPath) ids.append(row.queueOccurrenceId);
        m_queueSession->beginGeneratedBatch(QStringLiteral("radio"), true);
        m_queueSession->markGenerated(ids);
    }
    if (cursor && !m_player->queue().isEmpty()) {
        cursor->continuationId = ++m_dynamicQueueContinuationSerial;
        cursor->tail = m_player->queue().last().queueOccurrenceId;
        m_dynamicQueueContinuation = std::move(cursor);
    }
    startRadioAutoplay();
    emit dynamicQueueStateChanged();
    receipt.insert(QStringLiteral("status"), ipcStatus());
    receipt.insert(QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision()));
    QTimer::singleShot(0, this, [this] { maybeTopUpDynamicQueue(m_player->queueIndex()); });
    return receipt;
}

QJsonObject AppCore::startServiceRadioQueue(const ExtensionCatalogue::Session &session, const Track &seed,
                                            const ExtensionRadioPage &page, const QString &actor)
{
    if (page.accountPin != session.connection.id)
        return {{QStringLiteral("error"), QStringLiteral("Radio account changed")}};
    auto receipt = installServiceRadio(page.tracks, seed.path, session, {}, actor);
    if (!receipt.contains(QStringLiteral("error")) && !m_player->queue().isEmpty()) {
        const auto tail = m_player->queue().last().queueOccurrenceId;
        if (!page.nextCursor.isEmpty())
            m_serviceRadio = ServiceRadioContinuation{session, page.sessionId, page.nextCursor, tail};
        else {
            m_exhaustedTail = tail;
            m_exhaustedSeed = tail;
            m_exhaustedOrigin = QStringLiteral("extension:") + session.extension;
        }
        emit dynamicQueueStateChanged();
        receipt.insert(QStringLiteral("status"), ipcStatus());
    }
    return receipt;
}

void AppCore::requestServiceRecommendations(const Track &seed, quint64 request)
{
    const auto media = MediaRef::fromUri(seed.path);
    if (!m_extensions || !media) return finishQueueRequest(request);
    const auto initialSession = m_extensions->readyTrackSession(seed, QStringLiteral("radio"));
    QString targetExtension;
    QString targetConnectionId;
    if (initialSession) {
        if (m_serviceRadio && m_serviceRadio->session != *initialSession) {
            return finishQueueRequest(request);
        }
        targetExtension = initialSession->extension;
        targetConnectionId = initialSession->connection.id;
    } else {
        if (m_serviceRadio || !m_extensions->canStartTrackRadio(seed)) {
            return finishQueueRequest(request);
        }
        const auto routing = serviceRouting();
        const auto route = routing->routeTrack(seed, ServiceRoutingTable::TrackUse::ExtensionAction);
        if (route.status != ServiceRouteResult::Status::Routed || route.extensionId != media->extensionId) {
            return finishQueueRequest(request);
        }
        targetExtension = route.extensionId;
        targetConnectionId = m_extensions->extensionUsesConnections(targetExtension)
            ? routing->artworkConnection(route)
            : QString{};
    }
    const QPointer<AppCore> guard(this);
    auto done = [guard, request, initialSession, targetExtension, targetConnectionId](Async::Result<ExtensionRadioPage> result) {
        if (!guard) return;
        const auto finish = qScopeGuard([&] { guard->finishQueueRequest(request); });
        if (!guard->acceptQueueRequest(request) || !result.ok() || !result.value) return;
        const auto &queue = guard->m_player->queue();
        const QString seedOcc = guard->m_queueRequest->seedOccurrenceId;
        const auto seedIt = std::ranges::find(queue, seedOcc, &Track::queueOccurrenceId);
        if (seedIt == queue.end()) return;
        const auto &live = *seedIt;
        const auto liveSession = guard->m_extensions->readyTrackSession(live, QStringLiteral("radio"));
        if (!liveSession) return;
        if (initialSession) {
            if (*liveSession != *initialSession) return;
        } else if (liveSession->extension != targetExtension || liveSession->connection.id != targetConnectionId) {
            return;
        }
        const auto &session = *liveSession;
        auto &page = *result.value;
        if (page.accountPin != session.connection.id || (guard->m_serviceRadio
            && (guard->m_serviceRadio->id != page.sessionId || guard->m_serviceRadio->cursor == page.nextCursor))) return;
        QSet<QString> existing;
        for (const auto &row : queue) existing.insert(row.path);
        page.tracks.removeIf([&](const Track &track) {
            if (existing.contains(track.path)) return true;
            existing.insert(track.path);
            return false;
        });
        const auto before = queue.size();
        if (guard->m_queueSession) {
            guard->m_queueSession->beginGeneratedBatch(
                guard->m_serviceRadio ? QStringLiteral("radio") : QStringLiteral("autoplay"), false);
        }
        guard->appendContinuation(std::move(page.tracks), true);
        guard->m_serviceRadio.reset();
        if (queue.isEmpty()) return;
        if (page.nextCursor.isEmpty()) {
            guard->m_exhaustedTail = queue.last().queueOccurrenceId;
            guard->m_exhaustedOrigin = QStringLiteral("extension:") + session.extension;
            if (guard->m_queueAutoplaySourcePref.isEmpty()
                || guard->m_queueAutoplaySourcePref == QLatin1String("auto")) {
                guard->m_exhaustedSeed = queue.last().queueOccurrenceId;
            } else {
                QString explicitSeedOcc = seedOcc;
                for (qsizetype i = queue.size(); i-- > 0;) {
                    const Track &row = queue.at(i);
                    if (!guard->isGeneratedQueueRow(row) && row.hasServiceSource()
                        && guard->extensionIdForTrack(row) == session.extension) {
                        explicitSeedOcc = row.queueOccurrenceId;
                        break;
                    }
                }
                guard->m_exhaustedSeed = explicitSeedOcc;
            }
        } else {
            guard->m_serviceRadio = ServiceRadioContinuation{session, page.sessionId, page.nextCursor,
                                                            queue.last().queueOccurrenceId};
            if (queue.size() == before) guard->m_serviceRadio->retryManually = true;
        }
    };
    if (m_serviceRadio) {
        m_extensions->nextExtensionRadio(targetExtension, m_serviceRadio->id, m_serviceRadio->cursor,
                                         std::move(done), targetConnectionId);
    } else {
        ExtensionRadioSeed radioSeed;
        radioSeed.kind = QStringLiteral("item");
        radioSeed.id = media->item;
        m_extensions->startExtensionRadio(targetExtension, radioSeed, {}, std::move(done), targetConnectionId);
    }
}

void AppCore::requestCataloguePage(quint64 request)
{
    using namespace ExtensionCatalogue;
    const auto cont = *m_dynamicQueueContinuation;
    Query query;
    if (cont.detailRef) query = Detail{*cont.detailRef, cont.detailKind, cont.nextCursor, cont.limit};
    else if (!cont.search.isNull()) query = ExtensionCatalogue::Search{cont.search, cont.nextCursor};
    else if (!cont.destination.isEmpty()) query = Browse{cont.destination, cont.nextCursor};
    else return finishQueueRequest(request);
    const QPointer<AppCore> guard(this);
    auto deliver = [guard, request, cont](Async::Result<Result> reply) {
        if (!guard) return;
        const auto finish = qScopeGuard([&] { guard->finishQueueRequest(request); });
        if (!guard->m_queueRequest || guard->m_queueRequest->id != request || guard->m_shutdownStarted
            || !guard->m_dynamicQueueContinuation
            || guard->m_dynamicQueueContinuation->continuationId != cont.continuationId
            || guard->m_dynamicQueueContinuation->nextCursor != cont.nextCursor)
            return;
        auto &live = *guard->m_dynamicQueueContinuation;
        live.retryManually = true;
        if (!reply.ok() || !reply.value) return;
        const auto &res = *reply.value;
        if (res.session.extension != cont.extensionId || res.session.connection != cont.connection) return;
        if (!cont.observedId.isEmpty()) {
            const auto *root = std::get_if<Item>(&res.content);
            if (res.session != cont.observedSession || !root || root->kind != SubjectKind::Playlist
                || root->source.ref != cont.detailRef) return;
        }
        const auto *page = std::get_if<Page>(&res.content);
        const auto &items = page ? page->items : res.detailItems;
        const auto next = page ? page->next : res.detailNext;
        if (next == cont.nextCursor) return;
        if (res.detailDynamic || res.collectionKind == QLatin1String("generated"))
            live.kind = QStringLiteral("generated");
        else if (live.kind == QLatin1String("unknown") && res.collectionKind == QLatin1String("finite"))
            live.kind = QStringLiteral("finite");
        const bool generated = live.kind == QLatin1String("generated");
        // A successful host read consumes its cursor. Keep finite membership
        // buffered through a transport change. Discard superseded picks.
        if (!guard->acceptQueueRequest(request)) {
            if (!generated) {
                live.bufferedPage = res;
                live.retryManually = false;
            } else if (!next.isNull()) {
                live.nextCursor = next;
                live.retryManually = false;
            } else {
                guard->m_exhaustedTail = live.tail;
                guard->m_exhaustedSeed = live.tail;
                guard->m_exhaustedOrigin = QStringLiteral("extension:") + cont.extensionId;
                guard->m_dynamicQueueContinuation.reset();
                guard->m_extensions->closeCatalogue(guard->m_dynamicQueueOwner);
            }
            return;
        }
        live.bufferedPage.reset();
        const auto routing = guard->serviceRouting();
        QSet<QString> existing;
        if (generated) {
            for (const auto &track : guard->m_player->queue())
                existing.insert(trackFlagCacheKey(track, routing.get()));
        }
        QVector<Track> tracks;
        QVector<qsizetype> sourceRows;
        for (qsizetype row = 0; row < items.size(); ++row) {
            const auto &item = items.at(row);
            auto track = projectTrackFromItem(cont.extensionId, cont.connection.id, routing.get(), item, true);
            if (!track) continue;
            if (generated) {
                const auto key = trackFlagCacheKey(*track, routing.get());
                if (existing.contains(key)) continue;
                existing.insert(key);
            }
            tracks.append(std::move(*track));
            sourceRows.append(row);
        }
        live.nextCursor = next;
        live.retryManually = false;
        live.consecutiveEmptyPages = tracks.isEmpty() ? live.consecutiveEmptyPages + 1 : 0;
        const bool finite = live.kind == QLatin1String("finite");
        const bool empty = tracks.isEmpty();
        if (finite && empty && !next.isNull() && live.consecutiveEmptyPages >= 8) {
            qWarning().nospace() << "Stopping finite queue continuation for " << cont.extensionId
                                 << " after " << live.consecutiveEmptyPages << " consecutive empty pages";
            live.retryManually = true;
            live.consecutiveEmptyPages = 0;
        }
        if (generated && empty) live.retryManually = true;
        const bool automatic = guard->m_queueRequest->automatic;
        const bool follow = finite && empty && !next.isNull() && !live.retryManually;
        if (generated && guard->m_queueSession) {
            guard->m_queueSession->beginGeneratedBatch(QStringLiteral("autoplay"), false);
        }
        const int insertAt = finite ? guard->finiteContinuationInsertIndex(live) : -1;
        const auto ids = guard->appendContinuation(std::move(tracks), generated, insertAt);
        if (!guard->m_dynamicQueueContinuation || guard->m_player->queue().isEmpty()
            || !guard->m_queueRequest || guard->m_queueRequest->id != request) return;
        if (!generated) {
            if (live.finiteOccurrences.isEmpty() && !live.tail.isEmpty()) {
                live.finiteOccurrences.insert(live.tail);
            }
            for (const QString &occId : ids) {
                if (!occId.isEmpty()) live.finiteOccurrences.insert(occId);
            }
        }
        if (finite && !cont.observedRevision.isEmpty()) {
            const auto accepted = guard->m_queueSession->appendObservedPage(
                ObservedPlaylists(guard->m_stores.profile()), cont.observedId, cont.observedRevision,
                catalogueObservation(res), ids, sourceRows);
            if (!guard->m_dynamicQueueContinuation || !guard->m_queueRequest || guard->m_queueRequest->id != request) return;
            live.observedRevision = accepted;
        } else if (!generated) {
            // Never splice a later page across a gap in the source evidence.
            live.observedRevision.clear();
            if (guard->m_queueSession->hasObservedLink()) guard->m_queueSession->markDetours(ids);
        }
        if (finite) {
            const int lastFinite = guard->lastFiniteOccurrenceIndex(live);
            live.tail = lastFinite >= 0
                ? guard->m_player->queue().at(lastFinite).queueOccurrenceId
                : guard->m_player->queue().last().queueOccurrenceId;
        } else {
            live.tail = guard->m_player->queue().last().queueOccurrenceId;
        }
        if (next.isNull()) {
            if (generated) {
                guard->m_exhaustedTail = live.tail;
                guard->m_exhaustedSeed = live.tail;
                guard->m_exhaustedOrigin = QStringLiteral("extension:") + cont.extensionId;
            }
            guard->m_dynamicQueueContinuation.reset();
            guard->m_extensions->closeCatalogue(guard->m_dynamicQueueOwner);
        }
        if (follow || (automatic && finite && next.isNull())) {
            QTimer::singleShot(0, guard, [guard, follow, contId = cont.continuationId, next, automatic,
                                          revision = guard->m_player->queueRevision()] {
                if (!guard || guard->m_shutdownStarted) return;
                if (follow) {
                    if (guard->m_dynamicQueueContinuation
                        && guard->m_dynamicQueueContinuation->continuationId == contId
                        && guard->m_dynamicQueueContinuation->nextCursor == next) {
                        guard->requestQueueContinuation(automatic);
                    }
                } else if (guard->m_player->queueRevision() == revision) {
                    guard->maybeTopUpDynamicQueue(guard->m_player->queueIndex());
                }
            });
        }
    };
    if (cont.bufferedPage) {
        // An intervening local append can put a different source at the tail.
        if (!std::ranges::any_of(m_player->queue(), [&](const Track &track) {
            if (!cont.finiteOccurrences.isEmpty()
                && !cont.finiteOccurrences.contains(track.queueOccurrenceId)) {
                return false;
            }
            return track.hasServiceSource() && track.extensionConnectionId == cont.connection.id
                && m_extensions->readyTrackSession(track, QStringLiteral("catalogue")) == cont.bufferedPage->session;
        })) return finishQueueRequest(request);
        deliver({0, 0, Async::Status::Ok, cont.bufferedPage, {}});
    } else {
        m_extensions->requestCatalogue(m_dynamicQueueOwner, cont.extensionId, cont.connection,
                                       std::move(query), std::move(deliver));
    }
}

void AppCore::editPortableAnnotation(const Track &track, QString recording, const QString &preference,
    int rating, AnnotationReply reply, std::optional<muzaiten::QueueRevision::Fence> queueRevision)
{
    using namespace muzaiten::domain;
    const auto reject = [reply](const QString &why) { reply({{QStringLiteral("error"), why}}); };
    if (!m_catalogueOwner || !m_selectedHistory) return reject(QStringLiteral("Core annotations are unavailable"));
    const auto stillCurrent = [queueRevision] { return !queueRevision || queueRevision->stillCurrent(); };
    if (!stillCurrent()) return reject(QStringLiteral("Queue revision is stale or invalid"));
    if (preference.isEmpty() && recording.isEmpty() && track.localFile && !track.localFile->adHoc) {
        m_ratingSyncService->applyIsolatedRating(track, rating, [this, reply, reject, track](RatingEditAck result) {
            if (!result.error.isEmpty()) return reject(result.error);
            QJsonObject receipt{
                {QStringLiteral("id"), result.edit}, {QStringLiteral("file"), result.file},
                {QStringLiteral("recording"), result.recording},
                {QStringLiteral("value"), result.rating < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(result.rating)}};
            if (!track.path.isEmpty()) receipt.insert(QStringLiteral("path"), TrackJson::publicPath(track.path));
            if (!track.extensionConnectionId.isEmpty())
                receipt.insert(QStringLiteral("extension_connection_id"), track.extensionConnectionId);
            reply({{QStringLiteral("status"), ipcStatus()}, {QStringLiteral("ratingEdit"), receipt}});
        }, QStringLiteral("ipc"), stillCurrent);
        return;
    }

    const bool isRating = preference.isEmpty();
    const auto finish = [this, reply, reject, isRating, rating, preference]
        (const Track &target, const QString &subject, const std::optional<ExtensionTrackOwnerKey> &owner,
         QString id, QString error) {
        if (!error.isEmpty()) return reject(error);
        if (!isRating) {
            propagatePreferenceToExtension(target, subject, preference, /*playbackCheckOnly=*/false);
        } else {
            if (m_player != nullptr && !target.path.isEmpty()) {
                m_player->updateTrackRating(target.path, rating, rating >= 0, /*useFileFallback=*/false, subject, owner);
            }
            if (m_runtimeIpcV2 != nullptr) {
                m_runtimeIpcV2->notifyRatingChanged(target.path, rating, subject, target.extensionConnectionId);
            }
        }
        const auto value = isRating ? (rating < 0 ? QJsonValue(QJsonValue::Null) : QJsonValue(rating))
            : (preference == QLatin1String("clear") ? QJsonValue(QJsonValue::Null) : QJsonValue(preference));
        QJsonObject receipt{{QStringLiteral("id"), id},
            {isRating ? QStringLiteral("recording") : QStringLiteral("subject"), subject},
            {QStringLiteral("value"), value}};
        if (!target.path.isEmpty()) receipt.insert(QStringLiteral("path"), TrackJson::publicPath(target.path));
        if (!target.extensionConnectionId.isEmpty())
            receipt.insert(QStringLiteral("extension_connection_id"), target.extensionConnectionId);
        reply({{QStringLiteral("status"), ipcStatus()},
            {isRating ? QStringLiteral("ratingEdit") : QStringLiteral("preferenceEdit"), receipt}});
    };

    Track target = track;
    if (recording.isEmpty() && target.localCatalogue) recording = target.localCatalogue->recording;
    if (!recording.startsWith(QLatin1String("recording_"))
        && (target.hasServiceSource() || MediaRef::fromUri(target.path).has_value())) {
        auto prepared = prepareExtensionAdmission(std::move(target));
        if (!stillCurrent()) return reject(QStringLiteral("Queue revision is stale or invalid"));
        if (!prepared) return reject(prepared.error());
        if (prepared->command) {
            auto command = std::move(*prepared->command);
            prepared->command.reset();
            const auto owner = prepared->owner;
            m_ratingSyncService->admitAndEditPersonalAnnotation(std::move(command), preference, rating,
                owner, std::move(queueRevision), [this, finish, reject, prepared = std::move(*prepared)]
                (QString id, CoreResult<CoreCommandOutcome> result) mutable {
                    if (!result) return reject(QString::fromStdString(result.error().detail));
                    Q_ASSERT(result->observation);
                    const auto &obs = *result->observation;
                    const auto core = CoreStore::open(m_selectedHistory->corePath());
                    assignExtensionIdentity(prepared.track, core ? &*core : nullptr, obs.subject, obs.listing);
                    patchAdmittedExtensionTrack(prepared);
                    finish(prepared.track, prepared.track.localCatalogue->recording, prepared.owner, std::move(id), {});
                });
            return;
        }
        patchAdmittedExtensionTrack(*prepared);
        target = std::move(prepared->track);
        recording = target.localCatalogue->recording;
    }
    if (!recording.startsWith(QLatin1String("recording_")))
        return reject(QStringLiteral("Select an accepted Core recording"));
    const auto ownerKey = target.hasServiceSource()
        ? extensionTrackOwnerKey(target, serviceRouting().get())
        : std::nullopt;
    m_ratingSyncService->editPersonalAnnotation(recording, preference, rating, {},
        [finish, target, recording, ownerKey](QString id, QString error) {
            finish(target, recording, ownerKey, std::move(id), std::move(error));
        }, ownerKey, std::move(queueRevision));
}

QJsonObject AppCore::handleIpcCommand(const QString &command, const QJsonObject &args)
{
    const auto codedError = [](const QString &code, const QString &message) {
        QJsonObject out{{QStringLiteral("error"), message}};
        if (!code.isEmpty()) out.insert(QStringLiteral("code"), code);
        return out;
    };

    const auto *req = m_ipc ? m_ipc->currentRequest() : nullptr;
    const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();
    const QString effectiveActor = (req && !req->actorId.isEmpty())
        ? req->actorId
        : (!args.value(QStringLiteral("actor_id")).toString().trimmed().isEmpty()
            ? args.value(QStringLiteral("actor_id")).toString().trimmed()
            : PlayerCore::defaultActorId());
    const quint64 effectiveCommandId = req ? req->commandId : 0;

    // Session negotiation (`hello`) enforces non-escalation via IpcServer::configureCurrentClient.
    if (command == QLatin1String("hello")) {
        std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps;
        const bool hasTier = args.contains(QStringLiteral("access_tier")) || args.contains(QStringLiteral("tier"));
        if (hasTier) {
            const QString tierText = args.contains(QStringLiteral("access_tier"))
                ? args.value(QStringLiteral("access_tier")).toString()
                : args.value(QStringLiteral("tier")).toString();
            const auto parsed = muzaiten::parseAccessTier(tierText);
            if (!parsed.has_value()) {
                return codedError(QStringLiteral("invalid-tier"), QStringLiteral("Unknown access tier"));
            }
            std::optional<bool> interactiveOpt;
            if (args.contains(QStringLiteral("interactive"))) {
                interactiveOpt = args.value(QStringLiteral("interactive")).toBool();
            }
            requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsed, interactiveOpt);
        }
        std::optional<bool> requireGen;
        if (args.contains(QStringLiteral("require_generation"))) {
            requireGen = args.value(QStringLiteral("require_generation")).toBool();
        }
        if (m_ipc != nullptr) {
            QString errCode, errMsg;
            if (!m_ipc->configureCurrentClient(args.value(QStringLiteral("client_id")).toString().trimmed(),
                                               args.value(QStringLiteral("actor_id")).toString().trimmed(),
                                               requestedCaps, requireGen, &errCode, &errMsg)) {
                return codedError(errCode, errMsg);
            }
        }
        const auto *updated = m_ipc ? m_ipc->currentRequest() : nullptr;
        const auto effectiveCaps = updated ? updated->capabilities : caps;
        QJsonObject out{
            {QStringLiteral("protocol_version"), RuntimeIpcV2::kProtocolVersion},
            {QStringLiteral("multiplexed_requests"), true},
            {QStringLiteral("v2_capabilities"), RuntimeIpcV2::v2Capabilities()},
            {QStringLiteral("client_id"), updated ? updated->clientId : QString{}},
            {QStringLiteral("actor_id"), updated && !updated->actorId.isEmpty() ? updated->actorId : effectiveActor},
            {QStringLiteral("tier"), muzaiten::accessTierName(effectiveCaps.tier)},
            {QStringLiteral("capabilities"), effectiveCaps.toJson()},
            {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
            {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
            {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("telemetry_session_id"), m_runtimeIpcV2 ? m_runtimeIpcV2->telemetrySessionId() : QString{}},
            {QStringLiteral("debug_telemetry"), m_runtimeIpcV2 ? m_runtimeIpcV2->debugTelemetryEnabled() : false},
        };
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out.insert(QStringLiteral("generation"), gen);
        }
        if (m_state) {
            out.insert(QStringLiteral("scan_config"), QJsonObject{
                {QStringLiteral("power"), m_state->setting(QStringLiteral("scan.profile"), QStringLiteral("balanced"))},
                {QStringLiteral("show_placeholders"),
                 m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("0")) == QLatin1String("1")},
                {QStringLiteral("excluded_directories"), ScanService::excludedDirectoriesJson(*m_state)},
            });
        }
        out.insert(QStringLiteral("queue_play_config"), queuePlayConfigJson());
        return out;
    }

    // I14 / I13: Access-tier gate before any generation/dedup/state mutation.
    QString denial;
    if (!muzaiten::ipc::isRuntimeCommandAllowed(caps, command, args, &denial)) {
        return codedError(QStringLiteral("unauthorized-tier"), denial);
    }

    // I1: Store generation fencing (both envelope and typed occurrence/play_instance refs).
    const QString hostGen = ipcStoreGeneration();
    const bool hasGen = req ? req->hasStoreGeneration : args.contains(QStringLiteral("store_generation"));
    const QString cmdGen = req ? req->storeGeneration : args.value(QStringLiteral("store_generation")).toString();
    const bool requireGen = req && req->requireGeneration;
    const bool genMismatch = (hasGen || (requireGen && !hostGen.isEmpty())) && (cmdGen != hostGen);
    bool typedRefGenMismatch = false;
    for (const QString &refGenKey : {QStringLiteral("occurrence_generation"),
                                     QStringLiteral("after_occurrence_generation"),
                                     QStringLiteral("play_instance_generation")}) {
        if (args.contains(refGenKey)) {
            const QString refGen = args.value(refGenKey).toString();
            if (!refGen.isEmpty() && refGen != hostGen) {
                typedRefGenMismatch = true;
                break;
            }
        }
    }
    if (genMismatch || typedRefGenMismatch) {
        return codedError(command.startsWith(QLatin1String("portable-"))
                              ? QStringLiteral("wrong-owner")
                              : QStringLiteral("wrong-generation"),
                          QStringLiteral("The running instance has a different store generation"));
    }

    if (m_shutdownStarted && command != QLatin1String("status")
        && command != QLatin1String("diagnostic-status")
        && command != QLatin1String("ipc-diagnostics")
        && command != QLatin1String("runtime-info")
        && !(command == QLatin1String("runtime-shutdown") && args.value(QStringLiteral("wait")).toBool(false))) {
        return codedError(QStringLiteral("shutting-down"), QStringLiteral("Runtime is shutting down"));
    }

    // I8: Runtime incarnation check.
    const quint64 reqIncarnation = req ? req->incarnation : 0;
    if (reqIncarnation != 0 && reqIncarnation != m_ipcIncarnation) {
        QJsonObject out = codedError(QStringLiteral("resync-required"),
                                     QStringLiteral("Runtime incarnation changed; client must resync"));
        out.insert(QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation));
        return out;
    }

    // I8: Globally bounded per-(actor, generation) command idempotency and expiry window.
    // Read-only, session-handshake, and sensitive extension sign-in/vault commands
    // bypass the mutating reply dedup cache so one-time launch URLs and credential
    // operations are never cached or replayed.
    const auto category = muzaiten::ipc::classifyRuntimeCommand(command, args);
    const bool isSensitiveAuthOrVault = command.startsWith(QLatin1String("extension-signin-"))
        || command.startsWith(QLatin1String("extension-vault-"))
        || command == QLatin1String("scrobbler-add")
        || command == QLatin1String("scrobbler-credentials-set")
        || command == QLatin1String("scrobbler-lastfm-auth-begin")
        || command == QLatin1String("scrobbler-test");
    const bool isAdminRead = command == QLatin1String("extension-signin-view")
        || command == QLatin1String("extension-vault-status");
    const bool isReadOnly = category == muzaiten::ipc::CommandCategory::SessionHandshake
        || category == muzaiten::ipc::CommandCategory::SemanticRead
        || category == muzaiten::ipc::CommandCategory::DiagnosticRead
        || isAdminRead;
    const qint64 nowMs = ipcNowMs();
    const bool hasCommandId = effectiveCommandId != 0;
    const bool useDedup = hasCommandId && !isReadOnly && !isSensitiveAuthOrVault;
    QString dedupKey;
    QByteArray payloadHash;
    if (useDedup) {
        sweepExpiredIpcDedupEntries(nowMs);
        dedupKey = effectiveActor + QLatin1Char('\x1f') + hostGen;
        payloadHash = req ? req->canonicalPayloadHash : QByteArray{};
        if (auto windowIt = m_ipcDedupWindows.find(dedupKey); windowIt != m_ipcDedupWindows.end()) {
            m_ipcDedupActorLru.splice(m_ipcDedupActorLru.begin(), m_ipcDedupActorLru, windowIt->lruIt);
            windowIt->lastAccessMs = nowMs;
            if (const auto it = windowIt->entries.constFind(effectiveCommandId); it != windowIt->entries.cend()) {
                if (it->payloadHash != payloadHash) {
                    return codedError(QStringLiteral("idempotency-conflict"),
                                      QStringLiteral("Command ID was reused with a different payload"));
                }
                QJsonObject replay = it->reply;
                replay.insert(QStringLiteral("deduplicated"), true);
                return replay;
            }
            if (effectiveCommandId <= windowIt->evictedFloorId) {
                return codedError(QStringLiteral("expired"),
                                  QStringLiteral("Command ID fell outside the deduplication window"));
            }
        }
    }

    // I8: Optional remote freshness fence (`not_after_ms`).
    if (req && req->notAfterMs.has_value() && nowMs > *req->notAfterMs) {
        return codedError(QStringLiteral("command-expired"),
                          QStringLiteral("Command arrived after its freshness deadline"));
    }

    const quint64 atEpoch = m_ipcEffectWatermark;
    const quint64 queueRevBefore = m_player ? m_player->queueRevision() : 0;

    m_inIpcCommand = true;
    m_ipcActiveCommandId = effectiveCommandId;
    m_ipcActiveActorId = effectiveActor;
    m_ipcMintedPlayInstanceId.clear();
    m_ipcDeferredMilestones.clear();
    const auto finishIpcScope = qScopeGuard([this] {
        m_inIpcCommand = false;
        m_ipcActiveCommandId = 0;
        m_ipcActiveActorId.clear();
    });

    QJsonObject reply = dispatchIpcCommand(command, args, effectiveActor, effectiveCommandId);
    if (m_ipc && m_ipc->isCurrentCallDeferralRefused()) {
        // IpcServer::onReadyRead answers client-backpressure; leave dedup and watermarks untouched.
        return {};
    }
    if (reply.isEmpty()) {
        // Deferred reply owned by m_ipc->deferReply().
        return {};
    }

    const QString mintedPlayInstance = std::exchange(m_ipcMintedPlayInstanceId, {});
    const auto deferredMilestones = std::exchange(m_ipcDeferredMilestones, {});
    const bool succeeded = !reply.contains(QStringLiteral("error"));
    const quint64 queueRevAfter = m_player ? m_player->queueRevision() : 0;
    const bool isMutating = !isAdminRead && (category == muzaiten::ipc::CommandCategory::SemanticWrite
        || category == muzaiten::ipc::CommandCategory::PrivilegedPrompt
        || category == muzaiten::ipc::CommandCategory::Administrative);

    if (succeeded && (isMutating || queueRevAfter != queueRevBefore || !mintedPlayInstance.isEmpty())) {
        ++m_ipcEffectWatermark;
        const bool queueChanged = queueRevAfter != queueRevBefore
            || command.startsWith(QLatin1String("queue-"))
            || command == QLatin1String("enqueue")
            || command == QLatin1String("play-file");
        const bool extensionDomain = command.startsWith(QLatin1String("extensions-"))
            || command.startsWith(QLatin1String("extension-"));
        const bool scrobbleDomain = command.startsWith(QLatin1String("scrobbler-"))
            || command.startsWith(QLatin1String("scrobblers-"));
        const bool radioDomain = command.startsWith(QLatin1String("radio-"))
            || command.startsWith(QLatin1String("taste-profile-"));
        const bool libraryDomain = command.startsWith(QLatin1String("library-"))
            || command.startsWith(QLatin1String("genre-curation-"))
            || command.startsWith(QLatin1String("analysis-"))
            || command == QLatin1String("recovery-folder-set");
        const bool playlistDomain = command.startsWith(QLatin1String("playlist-"));
        const QString deltaDomain = queueChanged
            ? QStringLiteral("queue")
            : (extensionDomain ? QStringLiteral("extensions")
                : (scrobbleDomain ? QStringLiteral("scrobble")
                    : (radioDomain ? QStringLiteral("radio")
                        : (playlistDomain ? QStringLiteral("playlists")
                            : (libraryDomain ? QStringLiteral("library")
                                : QStringLiteral("playback"))))));
        QStringList changedKeys{command};
        if (queueChanged) changedKeys.append(QStringLiteral("queue"));
        if (!mintedPlayInstance.isEmpty()) changedKeys.append(QStringLiteral("play_instance"));
        // I10: Covering state delta MUST hit subscribed channels ahead of Executed/later milestones.
        publishIpcCoveringDelta(deltaDomain, changedKeys, effectiveActor, effectiveCommandId);
        publishIpcMilestone(QStringLiteral("executed"), effectiveCommandId, effectiveActor,
                            m_ipcEffectWatermark, mintedPlayInstance);
        for (const auto &ms : deferredMilestones) {
            publishIpcMilestone(ms.stage, ms.commandId, ms.actorId, m_ipcEffectWatermark,
                                ms.playInstanceId, ms.supersededBy, ms.supersededByCommandId,
                                ms.reportingSessionId, ms.errorCode, ms.errorMessage);
        }
        if (reply.contains(QStringLiteral("status")) && reply.value(QStringLiteral("status")).isObject()) {
            QJsonObject st = reply.value(QStringLiteral("status")).toObject();
            st.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark));
            reply.insert(QStringLiteral("status"), st);
        }
    }

    if (isMutating || hasCommandId) {
        if (!reply.contains(QStringLiteral("at_epoch"))) {
            reply.insert(QStringLiteral("at_epoch"), static_cast<qint64>(atEpoch));
        }
        if (!reply.contains(QStringLiteral("effect_watermark"))) {
            reply.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark));
        }
        if (!reply.contains(QStringLiteral("incarnation"))) {
            reply.insert(QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation));
        }
        if (!reply.contains(QStringLiteral("actor_id"))) {
            reply.insert(QStringLiteral("actor_id"), effectiveActor);
        }
        if (hasCommandId) {
            reply.insert(QStringLiteral("command_id"), static_cast<qint64>(effectiveCommandId));
            reply.insert(QStringLiteral("deduplicated"), false);
        }
        if (!mintedPlayInstance.isEmpty() && !reply.contains(QStringLiteral("play_instance_id"))) {
            reply.insert(QStringLiteral("play_instance_id"), mintedPlayInstance);
        }
    }

    if (useDedup) {
        const qsizetype entryBytes = QJsonDocument(reply).toJson(QJsonDocument::Compact).size()
            + payloadHash.size() + static_cast<qsizetype>(sizeof(IpcDedupEntry));
        auto windowIt = m_ipcDedupWindows.find(dedupKey);
        if (windowIt == m_ipcDedupWindows.end()) {
            while (static_cast<int>(m_ipcDedupWindows.size()) >= m_ipcDedupMaxActors && !m_ipcDedupActorLru.empty()) {
                evictOldestIpcDedupActor();
            }
            m_ipcDedupActorLru.push_front(dedupKey);
            IpcActorDedupWindow newWindow;
            newWindow.lastAccessMs = nowMs;
            newWindow.lruIt = m_ipcDedupActorLru.begin();
            windowIt = m_ipcDedupWindows.insert(dedupKey, std::move(newWindow));
        } else {
            m_ipcDedupActorLru.splice(m_ipcDedupActorLru.begin(), m_ipcDedupActorLru, windowIt->lruIt);
            windowIt->lastAccessMs = nowMs;
        }
        if (entryBytes <= m_ipcDedupMaxTotalBytes) {
            if (windowIt->entries.contains(effectiveCommandId)) {
                evictIpcDedupEntry(dedupKey, effectiveCommandId, /*updateFloor=*/false);
            }
            enforceIpcDedupBounds(entryBytes);
            windowIt = m_ipcDedupWindows.find(dedupKey);
            if (windowIt != m_ipcDedupWindows.end()) {
                m_ipcDedupGlobalEntries.push_back({dedupKey, effectiveCommandId, nowMs});
                const auto globalIt = std::prev(m_ipcDedupGlobalEntries.end());
                windowIt->entries.insert(effectiveCommandId,
                                         {effectiveCommandId, payloadHash, nowMs, entryBytes, reply, globalIt});
                windowIt->order.push_back(effectiveCommandId);
                windowIt->totalBytes += entryBytes;
                m_ipcDedupTotalBytes += entryBytes;
                const int cap = std::max(1, m_ipcDedupMaxEntries);
                while (windowIt->entries.size() > cap && !windowIt->order.empty()) {
                    const quint64 oldestId = windowIt->order.front();
                    windowIt->order.pop_front();
                    evictIpcDedupEntry(dedupKey, oldestId, /*updateFloor=*/true);
                }
            }
        }
    }
    return reply;
}

QJsonObject AppCore::dispatchIpcCommand(const QString &command, const QJsonObject &args,
                                        const QString &effectiveActor, quint64 effectiveCommandId)
{
    Q_UNUSED(effectiveCommandId);
    const auto error = [](const QString &message, const QString &code = {}) {
        QJsonObject out{{QStringLiteral("error"), message}};
        if (!code.isEmpty()) out.insert(QStringLiteral("code"), code);
        return out;
    };
    const auto status = [this] {
        return QJsonObject{{QStringLiteral("status"), ipcStatus()}};
    };

    if (command == QLatin1String("subscribe")) {
        QStringList domains;
        if (args.contains(QStringLiteral("domains")) && args.value(QStringLiteral("domains")).isArray()) {
            for (const auto &item : args.value(QStringLiteral("domains")).toArray()) {
                if (item.isString() && !item.toString().trimmed().isEmpty()) {
                    domains.append(item.toString().trimmed().toLower());
                }
            }
        }
        if (domains.isEmpty()) {
            domains = {QStringLiteral("queue"), QStringLiteral("playback"),
                       QStringLiteral("milestones"), QStringLiteral("prompts"),
                       QStringLiteral("telemetry")};
        }
        const quint64 sinceRev = args.contains(QStringLiteral("since_revision"))
            ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("since_revision")).toInteger(0)))
            : m_ipcEffectWatermark;
        if (m_ipc != nullptr) {
            m_ipc->setCurrentClientSubscribed(true, domains, sinceRev);
        }
        QJsonObject out{
            {QStringLiteral("subscribed"), true},
            {QStringLiteral("domains"), QJsonArray::fromStringList(domains)},
            {QStringLiteral("acknowledged_revision"), static_cast<qint64>(sinceRev)},
            {QStringLiteral("current_revision"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
            {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
        };
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out.insert(QStringLiteral("generation"), gen);
        }
        return out;
    }
    if (command == QLatin1String("unsubscribe")) {
        if (m_ipc != nullptr) {
            m_ipc->setCurrentClientSubscribed(false);
        }
        return {{QStringLiteral("subscribed"), false}};
    }
    if (command == QLatin1String("ack")) {
        const quint64 ackRev = static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("revision")).toInteger(0)));
        bool rebaseRequired = false;
        quint64 droppedDeltas = 0;
        if (m_ipc != nullptr) {
            m_ipc->acknowledgeCurrentClientRevision(ackRev, &rebaseRequired, &droppedDeltas);
        }
        return {
            {QStringLiteral("acknowledged_revision"), static_cast<qint64>(ackRev)},
            {QStringLiteral("current_revision"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("rebase_required"), rebaseRequired},
            {QStringLiteral("dropped_deltas"), static_cast<qint64>(droppedDeltas)},
        };
    }
    if (command == QLatin1String("sync")) {
        const quint64 dropped = m_ipc ? m_ipc->clearCurrentClientRebase(m_ipcEffectWatermark) : 0;
        QueueSliceSpec slice;
        const QJsonArray tracks = ipcQueueSlice(args, false, slice);
        const qint64 queueRev = static_cast<qint64>(m_player ? m_player->queueRevision() : 0);
        QJsonObject out{
            {QStringLiteral("rebased"), true},
            {QStringLiteral("rebase_required"), false},
            {QStringLiteral("dropped_deltas"), static_cast<qint64>(dropped)},
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("index"), m_player ? m_player->queueIndex() : -1},
            {QStringLiteral("revision"), queueRev},
            {QStringLiteral("queue_revision"), queueRev},
            {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
            {QStringLiteral("total_count"), slice.totalCount},
            {QStringLiteral("offset"), slice.offset},
            {QStringLiteral("sliced"), slice.sliced},
            {QStringLiteral("play_next_insert_index"), m_player ? m_player->playNextInsertIndex() : -1},
            {QStringLiteral("has_more"), slice.hasMore},
            {QStringLiteral("queue_is_playlist_sourced"), queueIsPlaylistSourced()},
            {QStringLiteral("tracks"), tracks},
        };
        if (slice.sliced) {
            out.insert(QStringLiteral("limit"), slice.limit);
        }
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out.insert(QStringLiteral("generation"), gen);
        }
        if (const QJsonObject prompt = ipcPromptJson(); !prompt.isEmpty()) {
            out.insert(QStringLiteral("active_prompt"), prompt);
        }
        return out;
    }
    if (command == QLatin1String("runtime-info")) {
        return ipcRuntimeInfo();
    }
    if (command == QLatin1String("runtime-shutdown")) {
        const bool wait = args.value(QStringLiteral("wait")).toBool(false);
        if (wait) {
            if (!m_ipc) {
                return error(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            const auto reply = m_ipc->deferReply();
            if (!reply) {
                if (m_ipc->isCurrentCallDeferralRefused()) {
                    return {};
                }
                return error(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            m_pendingShutdownReplies.push_back(reply);
            if (!m_shutdownStarted) {
                QMetaObject::invokeMethod(this, [this] { quit(); }, Qt::QueuedConnection);
            }
            return {};
        }
        if (!m_shutdownStarted) {
            QMetaObject::invokeMethod(this, [this] { quit(); }, Qt::QueuedConnection);
        }
        return {
            {QStringLiteral("requested"), true},
            {QStringLiteral("pid"), QCoreApplication::applicationPid()},
        };
    }
    if (command == QLatin1String("playback-timing")) {
        if (args.contains(QStringLiteral("profile"))
            && args.value(QStringLiteral("profile")).toString() != IpcSocket::profileId(m_ipcStateDir))
            return error(QStringLiteral("The runtime owns a different profile"), QStringLiteral("wrong-profile"));
        return TimingControl::handle(*m_ipc, command, args);
    }
    if (command == QLatin1String("diagnostic-status") || command == QLatin1String("ipc-diagnostics")) {
        return ipcDiagnosticStatus();
    }
    if (command == QLatin1String("prompt-status")) {
        const QJsonObject prompt = ipcPromptJson();
        QJsonObject out{{QStringLiteral("active"), !prompt.isEmpty()}};
        if (!prompt.isEmpty()) out.insert(QStringLiteral("prompt"), prompt);
        return out;
    }
    if (command == QLatin1String("prompt-resolve") || command == QLatin1String("resolve-dsd-takeover")) {
        const qint64 reqIdRaw = args.value(QStringLiteral("request_id")).toInteger(0);
        if (reqIdRaw <= 0) {
            return error(QStringLiteral("prompt-resolve needs a positive \"request_id\""), QStringLiteral("invalid-request"));
        }
        const bool accepted = args.contains(QStringLiteral("accepted"))
            ? args.value(QStringLiteral("accepted")).toBool(false)
            : args.value(QStringLiteral("accept")).toBool(false);
        const auto *req = m_ipc ? m_ipc->currentRequest() : nullptr;
        const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();
        const auto reply = m_output->resolveDsdTakeover(static_cast<quint64>(reqIdRaw), accepted, caps.promptAccessTier());
        if (reply.status != muzaiten::PromptReplyStatus::Accepted) {
            QJsonObject out = error(reply.errorMessage, reply.errorCode);
            out.insert(QStringLiteral("request_id"), reqIdRaw);
            return out;
        }
        return {
            {QStringLiteral("resolved"), true},
            {QStringLiteral("request_id"), reqIdRaw},
            {QStringLiteral("accepted"), accepted},
            {QStringLiteral("status"), ipcStatus()},
        };
    }

    const auto parseTracksArg = [this](const QJsonObject &obj, QVector<Track> &out, bool completePaths = false) -> QString {
        if (completePaths && obj.contains(QStringLiteral("tracks")) && obj.contains(QStringLiteral("paths")))
            return QStringLiteral("Supply either tracks or paths");
        if (obj.contains(QStringLiteral("tracks")) && obj.value(QStringLiteral("tracks")).isArray()) {
            for (const auto &item : obj.value(QStringLiteral("tracks")).toArray()) {
                if (!item.isObject()) return QStringLiteral("Each track entry must be an object");
                const QJsonObject tObj = item.toObject();
                Track t;
                t.path = tObj.value(QStringLiteral("path")).toString();
                if (t.path.isEmpty()) return QStringLiteral("Track entry requires a non-empty \"path\"");
                t.title = tObj.value(QStringLiteral("title")).toString();
                if (t.title.isEmpty()) t.title = QFileInfo(t.path).completeBaseName();
                t.artistName = tObj.value(QStringLiteral("artist")).toString();
                t.albumTitle = tObj.value(QStringLiteral("album")).toString();
                t.durationMs = static_cast<qint64>(tObj.value(QStringLiteral("duration_ms")).toDouble(180000));
                t.queueOccurrenceId = tObj.value(QStringLiteral("occurrence_id")).toString();
                t.extensionConnectionId = tObj.value(QStringLiteral("extension_connection_id")).toString();
                out.push_back(std::move(t));
            }
            return {};
        }
        if (obj.contains(QStringLiteral("paths")) && obj.value(QStringLiteral("paths")).isArray()) {
            const auto sources = radioSources();
            for (const auto &item : obj.value(QStringLiteral("paths")).toArray()) {
                const QString p = item.toString();
                if (!completePaths && p.isEmpty()) continue;
                if (completePaths && (p.contains(QChar::Null) || !QFileInfo(p).isReadable()))
                    return QStringLiteral("A requested queue file is unavailable");
                Track t = ipcPathTrack(sources, p);
                if (completePaths && t.path.isEmpty()) return QStringLiteral("A requested queue file is unavailable");
                if (t.path.isEmpty() && QFileInfo::exists(p)) {
                    t.path = QFileInfo(p).absoluteFilePath();
                    t.title = QFileInfo(t.path).completeBaseName();
                }
                if (!t.path.isEmpty()) out.push_back(std::move(t));
            }
            return {};
        }
        return QStringLiteral("Expected \"tracks\" or \"paths\" array");
    };

    // A numeric position and an occurrence anchor must describe the same gap.
    const auto queueDestination = [&](int &dest, const QVector<int> &moving) -> QJsonObject {
        const auto revision = args.value(QStringLiteral("expected_queue_revision"));
        if (!queuePrecondition(args).isEmpty() || (!revision.isUndefined()
            && revision.toInteger(-1) != static_cast<qint64>(m_player->queueRevision()))) {
            return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
        }
        const auto position = args.value(QStringLiteral("destination"));
        const auto start = args.value(QStringLiteral("before_start"));
        const auto after = args.value(QStringLiteral("after_occurrence"));
        if ((!start.isUndefined() && !start.isBool()) || (start.toBool() && !after.isUndefined()))
            return error(QStringLiteral("Invalid queue anchor"), QStringLiteral("invalid-request"));
        if (start.toBool()) {
            dest = 0;
        } else if (!after.isUndefined()) {
            const int index = m_player->indexOfOccurrence(after.toString());
            if (index < 0)
                return error(QStringLiteral("Queue anchor occurrence was not found"), QStringLiteral("anchor-missing"));
            if (moving.contains(index))
                return error(QStringLiteral("Move anchor occurrence cannot be part of the moved set"), QStringLiteral("anchor-in-moved-set"));
            dest = index + 1;
        } else {
            dest = position.toInt(position.isUndefined() ? dest : -1);
        }
        if (dest < 0 || dest > m_player->queue().size() || (!position.isUndefined() && position.toInt(-1) != dest))
            return error(QStringLiteral("Queue destination is invalid or changed"), QStringLiteral("invalid_destination"));
        return {};
    };

    if (command == QLatin1String("queue-append") || command == QLatin1String("queue-insert")) {
        const auto ephemeralArg = args.value(QStringLiteral("ephemeral"));
        if (!ephemeralArg.isUndefined() && !ephemeralArg.isBool()) {
            return error(QStringLiteral("ephemeral must be a boolean"), QStringLiteral("invalid-request"));
        }
        const bool ephemeral = command == QLatin1String("queue-append") && ephemeralArg.toBool();
        QVector<Track> tracks;
        if (const QString err = parseTracksArg(args, tracks, true); !err.isEmpty()) return error(err);
        if (tracks.isEmpty()) return error(QStringLiteral("No tracks supplied"));
        hydrateExtensionTracks(tracks);
        const int beforeSize = static_cast<int>(m_player->queue().size());
        int dest = beforeSize;
        QStringList ephemeralIds;
        if (ephemeral && m_queueSession) {
            ephemeralIds = m_queueSession->enqueueEphemeral(tracks, false, effectiveActor);
        } else if (command == QLatin1String("queue-insert")) {
            if (const auto refusal = queueDestination(dest, {}); !refusal.isEmpty()) return refusal;
            m_player->insertTracksAt(dest, tracks, effectiveActor);
        } else {
            dest = appendIntendedTracks(tracks, effectiveActor);
        }
        scheduleExtensionQueueBackfill();
        QJsonArray addedIds = QJsonArray::fromStringList(ephemeralIds);
        const auto &q = m_player->queue();
        if (!ephemeral) {
            for (int i = dest; i < std::min<int>(dest + static_cast<int>(tracks.size()), static_cast<int>(q.size())); ++i) {
                addedIds.append(q.at(i).queueOccurrenceId);
            }
        }
        return {
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("added"), static_cast<int>(ephemeral ? addedIds.size() : tracks.size())},
            {QStringLiteral("occurrence_ids"), addedIds},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == QLatin1String("queue-move") || command == QLatin1String("queue-remove")) {
        QVector<int> rows;
        if (args.contains(QStringLiteral("occurrences")) && args.value(QStringLiteral("occurrences")).isArray()) {
            for (const auto &item : args.value(QStringLiteral("occurrences")).toArray()) {
                const int idx = m_player->indexOfOccurrence(item.toString());
                if (idx < 0) return error(QStringLiteral("One or more target queue occurrences were not found"), QStringLiteral("not-found"));
                rows.append(idx);
            }
        } else if (args.contains(QStringLiteral("rows")) && args.value(QStringLiteral("rows")).isArray()) {
            for (const auto &item : args.value(QStringLiteral("rows")).toArray()) {
                const int idx = item.toInt(-1);
                if (idx < 0 || idx >= m_player->queue().size()) {
                    return error(QStringLiteral("Target queue row is out of bounds"), QStringLiteral("not-found"));
                }
                rows.append(idx);
            }
        } else {
            return error(QStringLiteral("Expected \"occurrences\" or \"rows\" array"));
        }
        if (rows.isEmpty()) return error(QStringLiteral("Target row list is empty"));
        if (command == QLatin1String("queue-remove")) {
            const auto revision = args.value(QStringLiteral("expected_queue_revision"));
            if (!queuePrecondition(args).isEmpty() || (!revision.isUndefined()
                && revision.toInteger(-1) != static_cast<qint64>(m_player->queueRevision()))) {
                return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
            }
            recordUserQueueRemovals(rows);
            m_player->removeRows(rows, effectiveActor);
        } else {
            if ((args.contains(QStringLiteral("occurrences")) && args.contains(QStringLiteral("rows")))
                || QSet<int>(rows.cbegin(), rows.cend()).size() != rows.size())
                return error(QStringLiteral("Queue move requires unique source occurrences"), QStringLiteral("invalid-request"));
            int dest = -1;
            if (const auto refusal = queueDestination(dest, rows); !refusal.isEmpty()) return refusal;
            m_player->moveRows(rows, dest, effectiveActor);
        }
        return {
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == QLatin1String("queue-clear")) {
        if (!m_queueSession->detachObservedQueue())
            return error(QStringLiteral("Could not save the playlist draft."), QStringLiteral("playlist-error"));
        clearDynamicQueueContinuation();
        if (args.value(QStringLiteral("keep_current")).toBool(false)) {
            m_player->clearKeepingCurrent(effectiveActor);
        } else {
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->clearAll(effectiveActor);
        }
        return {
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == QLatin1String("queue-replace")) {
        const bool derived = args.value(QStringLiteral("derived")).toBool(false);
        QVector<Track> tracks;
        if (derived) {
            const auto expected = args.value(QStringLiteral("expected_queue_revision"));
            if (expected.isUndefined()) {
                return error(QStringLiteral("Derived queue replacement requires a queue revision precondition"),
                             QStringLiteral("missing-precondition"));
            }
            if (!queuePrecondition(args).isEmpty()
                || expected.toInteger(-1) != static_cast<qint64>(m_player->queueRevision())) {
                return error(QStringLiteral("The queue changed before the derived replacement was applied"),
                             QStringLiteral("stale-precondition"));
            }
            if (args.contains(QStringLiteral("tracks"))) {
                const auto rows = args.value(QStringLiteral("tracks"));
                if (!rows.isArray() || args.contains(QStringLiteral("paths"))
                    || !resolveQueueOccurrences(rows.toArray(), m_player->queue(), tracks)) {
                    return error(QStringLiteral("Expected unique current queue occurrences with matching sources"),
                                 QStringLiteral("invalid-request"));
                }
            } else if (const QString err = parseTracksArg(args, tracks, true); !err.isEmpty()) {
                return error(err, QStringLiteral("invalid-request"));
            }
            if (m_coreScanStore && !std::ranges::all_of(tracks, admittedCoreTrack)) {
                return error(QStringLiteral("A requested track cannot be queued"), QStringLiteral("invalid-request"));
            }
        } else {
            if (args.contains(QStringLiteral("tracks")) || args.contains(QStringLiteral("paths"))) {
                if (const QString err = parseTracksArg(args, tracks); !err.isEmpty()) return error(err);
            }
            hydrateExtensionTracks(tracks);
        }
        const int idx = args.value(QStringLiteral("index")).toInt(-1);
        const int boundary = args.value(QStringLiteral("boundary")).toInt(-1);
        const bool recordUndo = args.value(QStringLiteral("record_undo")).toBool(true);
        if (!derived) {
            if (!m_queueSession->detachObservedQueue())
                return error(QStringLiteral("Could not save the playlist draft."), QStringLiteral("playlist-error"));
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
        }
        m_player->resetQueue(tracks, idx, boundary,
                             derived ? PlayerCore::QueueResetIntent::DerivedEdit
                                     : PlayerCore::QueueResetIntent::IntentionalReplace,
                             effectiveActor, recordUndo);
        scheduleExtensionQueueBackfill();
        return {
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == QLatin1String("queue-undo") || command == QLatin1String("queue-redo")) {
        const QString policyText = args.value(QStringLiteral("policy")).toString().trimmed().toLower();
        const auto policy = (policyText == QLatin1String("refuse-if-would-remove-active"))
            ? PlayerCore::UndoPolicy::RefuseIfWouldRemoveActive
            : PlayerCore::UndoPolicy::PreserveActiveAround;
        const auto outcome = command == QLatin1String("queue-undo")
            ? m_player->undoQueueEditForActor(effectiveActor, policy)
            : m_player->redoQueueEditForActor(effectiveActor, policy);
        if (outcome.status == PlayerCore::UndoStatus::Conflict) {
            QJsonObject out = error(outcome.errorMessage, outcome.errorCode);
            out.insert(QStringLiteral("undo_status"), QStringLiteral("conflict"));
            out.insert(QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor));
            out.insert(QStringLiteral("redo_depth"), m_player->redoDepthForActor(effectiveActor));
            return out;
        }
        return {
            {QStringLiteral("applied"), outcome.status == PlayerCore::UndoStatus::Applied},
            {QStringLiteral("undo_status"), outcome.status == PlayerCore::UndoStatus::Applied
                ? QStringLiteral("applied") : QStringLiteral("empty")},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
            {QStringLiteral("redo_depth"), m_player->redoDepthForActor(effectiveActor)},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("status"), ipcStatus()},
        };
    }
    if (command == QLatin1String("queue-history")) {
        QJsonArray entries;
        for (const auto &entry : m_player->queueOperationHistory()) {
            entries.append(QJsonObject{
                {QStringLiteral("seq"), static_cast<qint64>(entry.seq)},
                {QStringLiteral("timestamp_ms"), static_cast<qint64>(entry.timestampMs)},
                {QStringLiteral("actor_id"), entry.actorId},
                {QStringLiteral("operation"), entry.operation},
                {QStringLiteral("occurrence_ids"), QJsonArray::fromStringList(entry.occurrenceIds)},
            });
        }
        return {{QStringLiteral("entries"), entries}};
    }

    if (command == QLatin1String("portable-prepare") || command == QLatin1String("portable-import")
        || command == QLatin1String("portable-export") || command == QLatin1String("portable-match")
        || command == QLatin1String("portable-matches"))
        return handlePortableIpc(command, args);
    if (command == QLatin1String("genre-settings-edit")) {
        using namespace muzaiten::domain;
        if (!args.contains(QStringLiteral("store_generation")))
            return error(QStringLiteral("Select the running Core generation"));
        GenreSettingsEdit edit;
        const auto term = args.value(QStringLiteral("term")).toString();
        const auto action = args.value(QStringLiteral("action")).toString();
        if (action == QLatin1String("set")) {
            edit = EditGenreAlias{term, args.value(QStringLiteral("canonical")).toString()};
        } else if (action == QLatin1String("remove")) {
            edit = EditGenreAlias{term, std::nullopt};
        } else if (action == QLatin1String("ignore") || action == QLatin1String("unignore")) {
            edit = EditIgnoredRadioGenre{term, action == QLatin1String("ignore"), true};
        } else {
            return error(QStringLiteral("Invalid genre settings action"));
        }
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Genre settings require a running IPC owner"));
        editGenreSettings(std::move(edit), this, [reply, error](CoreResult<QString> result) {
            reply(result ? QJsonObject{{QStringLiteral("term"), *result}}
                         : error(QString::fromStdString(result.error().detail)));
        });
        return {};
    }
    if (command == QStringLiteral("extensions-reports")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Managing reports requires a running instance"));
        m_extensions->manageReports(args, reply);
        return {};
    }
    if (command == QStringLiteral("extensions-install") || command == QStringLiteral("extensions-check-updates")
        || command == QStringLiteral("extensions-install-update")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Extension releases require a running instance"));
        const auto operation = command.endsWith(QLatin1String("check-updates")) ? QStringLiteral("check")
            : command.endsWith(QLatin1String("install-update")) ? QStringLiteral("download") : QStringLiteral("install");
        if ((args.contains(QStringLiteral("adopt_local")) && !args.value(QStringLiteral("adopt_local")).isBool())
            || (args.contains(QStringLiteral("allow_offline_activation"))
                && !args.value(QStringLiteral("allow_offline_activation")).isBool())) {
            reply(error(QStringLiteral("Invalid extension release option")));
            return {};
        }
        if (operation != QLatin1String("install") && args.value(QStringLiteral("adopt_local")).toBool()) {
            reply(error(QStringLiteral("--adopt-local is only supported for local installs")));
            return {};
        }
        m_extensions->releaseCommand(operation, args, reply);
        return {};
    }
    if (command == QStringLiteral("extensions-auto-update")) {
        if (!args.value("enabled").isBool()) return error(QStringLiteral("Choose on or off"));
        return m_extensions->setAutoUpdate(args.value("id").toString(), args.value("enabled").toBool());
    }
    if (command == QStringLiteral("extensions-online-checks")) {
        if (!args.value("enabled").isBool()) return error(QStringLiteral("Choose on or off"));
        if (!m_extensions->setOnlineReleaseChecks(args.value("enabled").toBool()))
            return error(QStringLiteral("Could not save online check setting"));
        return {{"ok", true}, {"online_checks", m_extensions->onlineReleaseChecks()}};
    }
    if (command == QStringLiteral("extensions-update")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Extension updates require a running IPC owner"));
        QStringList grants;
        const auto list = args.value(QStringLiteral("grants"));
        if (!list.isUndefined()) {
            if (!list.isArray() || list.toArray().size() > 64) {
                reply(error(QStringLiteral("Invalid optional extension capabilities")));
                return {};
            }
            for (const auto &grant : list.toArray()) {
                if (!grant.isString() || grant.toString().isEmpty()) {
                    reply(error(QStringLiteral("Invalid optional extension capability")));
                    return {};
                }
                grants.append(grant.toString());
            }
        }
        m_extensions->approveUpdate(args.value(QStringLiteral("id")).toString(), grants, [reply, error](bool ok, QString reason) {
            reply(ok ? QJsonObject{{QStringLiteral("accepted"), true}} : error(reason));
        });
        return {};
    }
    if (command.startsWith(QStringLiteral("extensions-"))) {
        return m_extensions->handleIpc(command, args);
    }
    if (command == QLatin1String("status")) {
        return ipcStatus();
    }
    if (command == QLatin1String("raise")) {
        if (isHeadlessRuntime()) {
            return error(QStringLiteral("Headless runtime has no desktop window to raise"),
                         QStringLiteral("headless-runtime"));
        }
        QMetaObject::invokeMethod(this, [this]() { showWindow(); }, Qt::QueuedConnection);
        return status();
    }
    if (command == QLatin1String("play")) {
        m_player->play();
        return status();
    }
    if (command == QLatin1String("pause")) {
        m_player->pause();
        return status();
    }
    if (command == QLatin1String("play-pause")) {
        m_player->togglePlayPause();
        return status();
    }
    if (command == QLatin1String("stop")) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->stop();
        return status();
    }
    if (command == QLatin1String("next")) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->next();
        return status();
    }
    if (command == QLatin1String("prev")) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->previous();
        return status();
    }
    if (command == QLatin1String("seek")) {
        if (args.contains(QStringLiteral("offset_ms")) || args.contains(QStringLiteral("offsetMs"))) {
            const QJsonValue offset = args.contains(QStringLiteral("offset_ms"))
                ? args.value(QStringLiteral("offset_ms"))
                : args.value(QStringLiteral("offsetMs"));
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->seekRelative(static_cast<qint64>(offset.toDouble()));
        } else if (args.contains(QStringLiteral("ms"))) {
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->seekTo(std::max<qint64>(0, static_cast<qint64>(args.value(QStringLiteral("ms")).toDouble())));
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
    if (command == QLatin1String("repeat")) {
        const QString modeText = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
        RepeatMode mode = RepeatMode::Off;
        if (modeText == QLatin1String("off")) {
            mode = RepeatMode::Off;
        } else if (modeText == QLatin1String("one")) {
            mode = RepeatMode::One;
        } else if (modeText == QLatin1String("all")) {
            mode = RepeatMode::All;
        } else {
            return error(QStringLiteral("repeat needs \"mode\" of off, one, or all"),
                         QStringLiteral("invalid-mode"));
        }
        m_player->setRepeatMode(mode);
        return status();
    }
    if (command == QLatin1String("shuffle")) {
        const QString modeText = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
        ShuffleMode mode = ShuffleMode::Off;
        if (modeText == QLatin1String("off")) {
            mode = ShuffleMode::Off;
        } else if (modeText == QLatin1String("queue")) {
            mode = ShuffleMode::Queue;
        } else if (modeText == QLatin1String("library")) {
            mode = ShuffleMode::Library;
        } else if (modeText == QLatin1String("radio")) {
            mode = ShuffleMode::Radio;
        } else {
            return error(QStringLiteral("shuffle needs \"mode\" of off, queue, library, or radio"),
                         QStringLiteral("invalid-mode"));
        }
        m_player->setShuffleMode(mode);
        return status();
    }
    if (command == QLatin1String("queue") || command == QLatin1String("queue-slice")) {
        QueueSliceSpec slice;
        const QJsonArray tracks = ipcQueueSlice(args, command == QLatin1String("queue-slice"), slice);
        const qint64 queueRev = static_cast<qint64>(m_player ? m_player->queueRevision() : 0);
        QJsonObject out{
            {QStringLiteral("queue_can_generate"), queueCanGenerate()},
            {QStringLiteral("queue_continuation_kind"), queueContinuationKind()},
            {QStringLiteral("queue_autoplay_source"), queueAutoplaySource()},
            {QStringLiteral("queue_autoplay_source_id"), queueAutoplaySourceId()},
            {QStringLiteral("queue_autoplay_preference"), queueAutoplayPreference()},
            {QStringLiteral("queue_autoplay_label"), queueAutoplayLabel()},
            {QStringLiteral("queue_autoplay_reason"), queueAutoplayReason()},
            {QStringLiteral("queue_autoplay_sources"), queueAutoplaySourcesJson()},
            {QStringLiteral("queue_autoplay_run"), queueAutoplayRun()},
            {QStringLiteral("queue_generated_start_index"), queueGeneratedStartIndex()},
            {QStringLiteral("dynamic_queue_has_more"), dynamicQueueHasMore()},
            {QStringLiteral("dynamic_queue_loading"), dynamicQueueLoading()},
            {QStringLiteral("dynamic_queue_generated"), dynamicQueueIsGenerated()},
            {QStringLiteral("autoplay"), queueAutoplay()},
            {QStringLiteral("index"), m_player ? m_player->queueIndex() : -1},
            {QStringLiteral("revision"), queueRev},
            {QStringLiteral("queue_revision"), queueRev},
            {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
            {QStringLiteral("total_count"), slice.totalCount},
            {QStringLiteral("offset"), slice.offset},
            {QStringLiteral("sliced"), slice.sliced},
            {QStringLiteral("play_next_insert_index"), m_player ? m_player->playNextInsertIndex() : -1},
            {QStringLiteral("has_more"), slice.hasMore},
            {QStringLiteral("queue_is_playlist_sourced"), queueIsPlaylistSourced()},
            {QStringLiteral("tracks"), tracks},
        };
        if (slice.sliced) {
            out.insert(QStringLiteral("limit"), slice.limit);
        }
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out.insert(QStringLiteral("generation"), gen);
        }
        return out;
    }
    if (command == QLatin1String("queue-jump")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const auto &queue = m_player->queue();
        int index = args.value(QStringLiteral("index")).toInt(-1);
        if (args.contains(QStringLiteral("occurrence"))) {
            const auto occurrence = args.value(QStringLiteral("occurrence")).toString();
            const auto row = std::ranges::find(queue, occurrence, &Track::queueOccurrenceId);
            if (args.contains(QStringLiteral("index")) || occurrence.isEmpty() || row == queue.end())
                return error(QStringLiteral("Unknown or ambiguous queue occurrence"));
            index = static_cast<int>(row - queue.begin());
        }
        if (index < 0 || index >= m_player->queue().size()) {
            return error(QStringLiteral("queue-jump needs \"index\" in 0..%1").arg(m_player->queue().size() - 1));
        }
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->playAt(index, true, false, /*explicitJump=*/true);
        return status();
    }
    if (command == QLatin1String("search")) {
        if (m_runtimeIpcV2 != nullptr) {
            if (auto handled = m_runtimeIpcV2->dispatch(command, args, effectiveActor, effectiveCommandId)) {
                return *handled;
            }
        }
        const QString text = args.value(QStringLiteral("query")).toString().trimmed();
        if (text.isEmpty()) {
            return error(QStringLiteral("search needs a non-empty \"query\""));
        }
        const int limit = std::clamp(args.value(QStringLiteral("limit")).toInt(50), 1, 500);
        QJsonArray results;
        if (m_selectedHistory) {
            if (!m_database->beginTransaction()) return error(QStringLiteral("Search snapshot is unavailable"));
            const auto rollback = qScopeGuard([this] { m_database->rollbackTransaction(); });
            try {
                const Search::SelectedSearchSource source(*m_database, m_selectedHistory->corePath());
                Search::SearchIndex index;
                index.append(source.read([] { return false; }));
                for (const auto &match : index.match(Search::SearchQuery::parse(text), false)) {
                    if (results.size() == limit) break;
                    results.append(trackJson(Search::trackFromRecord(match.rec)));
                }
            } catch (const std::exception &) {
                return error(QStringLiteral("Core search is unavailable"));
            }
        } else {
            for (const Track &track : m_database->searchTracksLike(text, limit)) results.append(trackJson(track));
        }
        return QJsonObject{{QStringLiteral("results"), results}};
    }
    const auto portableTarget = [&]() -> std::pair<QString, QString> {
        std::pair<QString, QString> result;
        for (const auto &key : {QStringLiteral("recording"), QStringLiteral("file"),
                                QStringLiteral("occurrence"), QStringLiteral("playlist")}) {
            if (!args.contains(key)) continue;
            if (!result.first.isEmpty()) return {QStringLiteral("ambiguous"), {}};
            result = {key, args.value(key).toString()};
        }
        return result;
    };
    if (command == QLatin1String("play-extension")) {
        const MediaRef ref{args.value(QStringLiteral("extension")).toString(), args.value(QStringLiteral("item")).toString()};
        Track track;
        track.path = ref.toUri();
        if (track.path.isEmpty()) return error(QStringLiteral("Invalid extension or item ID"));
        const auto route = serviceRouting()->routeTrack(track);
        if (route.status != ServiceRouteResult::Status::Routed && route.status != ServiceRouteResult::Status::ConnectionsLoading)
            return error(route.message.isEmpty() ? QStringLiteral("Extension playback is unavailable") : route.message);
        return submitQueueTracks({track}, QueuePlacement::Append, true, 0, effectiveActor);
    }
    if (command == QLatin1String("play-file") || command == QLatin1String("enqueue")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const bool enqueue = command == QLatin1String("enqueue");
        PlayIntent playIntent = PlayIntent::Default;
        if (args.contains(QStringLiteral("placement"))) {
            if (!args.value(QStringLiteral("placement")).isString()) {
                return error(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
            }
            const auto parsed = parsePlayIntent(args.value(QStringLiteral("placement")).toString());
            if (!parsed) {
                return error(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
            }
            playIntent = *parsed;
        }
        const auto [kind, id] = portableTarget();
        QVector<Track> tracks;
        if (!kind.isEmpty()) {
            if (args.contains(QStringLiteral("path")) || args.contains(QStringLiteral("paths")))
                return error(QStringLiteral("Use one portable target or local paths"));
            if (!enqueue && m_selectedHistory && kind == QLatin1String("occurrence"))
                return dispatchIpcCommand(QStringLiteral("queue-jump"), args, effectiveActor, effectiveCommandId);
            tracks = portableTracks(kind, id);
            if (tracks.isEmpty()) return error(QStringLiteral("Portable playback target is unavailable"));
        } else {
            QStringList requestedPaths;
            if (enqueue) {
                const auto paths = args.value(QStringLiteral("paths")).toArray();
                if (paths.isEmpty()) return error(QStringLiteral("enqueue needs a non-empty paths array"));
                requestedPaths.reserve(paths.size());
                for (const auto &path : paths) requestedPaths.push_back(path.toString());
            } else {
                requestedPaths.push_back(args.value(QStringLiteral("path")).toString());
            }
            const auto sources = radioSources();
            if (m_selectedHistory) {
                QVector<std::optional<Track>> resolved(requestedPaths.size());
                QVector<qsizetype> unmanagedIndices;
                QStringList unmanagedPaths;
                for (qsizetype i = 0; i < requestedPaths.size(); ++i) {
                    const QString &input = requestedPaths.at(i);
                    auto track = ipcPathTrack(sources, input);
                    if (!track.path.isEmpty()) {
                        resolved[i] = std::move(track);
                    } else if (!input.isEmpty() && TrackJson::publicPath(input) == input && !isExtensionMedia(input)) {
                        unmanagedIndices.push_back(i);
                        unmanagedPaths.push_back(input);
                    }
                }
                if (!unmanagedPaths.isEmpty()) {
                    auto ipcCancel = std::make_shared<std::atomic_bool>(false);
                    auto deferred = m_ipc->deferReply([ipcCancel] {
                        ipcCancel->store(true, std::memory_order_release);
                    });
                    if (!deferred) return error(QStringLiteral("Deferred IPC reply is unavailable"));
                    const bool next = enqueue && args.value(QStringLiteral("next")).toBool();
                    const bool play = args.value(QStringLiteral("play")).toBool() && enqueue;
                    const bool hasExpectedRevision = args.contains(QStringLiteral("revision"));
                    const qint64 expectedRevision = args.value(QStringLiteral("revision")).toInteger(-1);
                    const qsizetype requestedCount = requestedPaths.size();
                    admitLocalFiles(this, std::move(unmanagedPaths),
                        [this, ipcCancel, deferred = std::move(deferred), error, enqueue, next, play, playIntent,
                         effectiveActor, hasExpectedRevision, expectedRevision, requestedCount,
                         resolved = std::move(resolved),
                         unmanagedIndices = std::move(unmanagedIndices)](LocalFileAdmissionResult admitted) mutable {
                            if (ipcCancel->load(std::memory_order_acquire)) return;
                            if (m_shutdownStarted) {
                                deferred(error(QStringLiteral("Runtime is shutting down")));
                                return;
                            }
                            if (hasExpectedRevision && (expectedRevision < 0
                                || static_cast<quint64>(expectedRevision) != m_player->queueRevision())) {
                                deferred(error(QStringLiteral("Queue revision is stale or invalid")));
                                return;
                            }
                            QString firstError = admitted.error;
                            for (qsizetype k = 0; k < unmanagedIndices.size() && k < admitted.items.size(); ++k) {
                                if (admitted.items[k].track) {
                                    resolved[unmanagedIndices[k]] = std::move(*admitted.items[k].track);
                                } else if (firstError.isEmpty() && !admitted.items[k].error.isEmpty()) {
                                    firstError = admitted.items[k].error;
                                }
                            }
                            QVector<Track> merged;
                            merged.reserve(resolved.size());
                            for (auto &slot : resolved) {
                                if (slot && !slot->path.isEmpty()) merged.push_back(std::move(*slot));
                            }
                            if (merged.isEmpty()) {
                                deferred(error(LocalFileError::formatPlaybackError(requestedCount, firstError)));
                                return;
                            }
                            QueuePlacement placement = QueuePlacement::Append;
                            if (!enqueue) {
                                placement = resolvePlayPlacement(PlayItemClass::Item, playIntent, merged.size() == 1);
                            } else if (next) {
                                placement = QueuePlacement::Next;
                            } else if (play) {
                                placement = resolvePlayPlacement(PlayItemClass::Item, playIntent, merged.size() == 1);
                            }
                            auto reply = submitQueueTracks(merged, placement, play || !enqueue, 0, effectiveActor);
                            if (enqueue) reply.insert(QStringLiteral("enqueued"), static_cast<int>(merged.size()));
                            deferred(reply);
                        }, [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
                    return {};
                }
                for (auto &slot : resolved) {
                    if (slot && !slot->path.isEmpty()) tracks.push_back(std::move(*slot));
                }
            } else {
                for (const QString &input : requestedPaths) {
                    auto track = ipcPathTrack(sources, input);
                    if (!track.path.isEmpty()) tracks.push_back(std::move(track));
                }
            }
            if (tracks.isEmpty()) {
                QString reason;
                if (!m_selectedHistory) {
                    const auto enabledRoots = m_database
                        ? LocalCatalogue::configuredLocalRoots(*m_database, {})
                        : std::optional<std::vector<std::string>>{};
                    for (const QString &input : requestedPaths) {
                        reason = LocalFileError::probePathReason(input, enabledRoots);
                        if (!reason.isEmpty()) break;
                    }
                }
                return error(LocalFileError::formatPlaybackError(requestedPaths.size(), reason));
            }
        }
        if (tracks.isEmpty()) {
            return error(LocalFileError::formatPlaybackError(1, {}));
        }
        const bool next = enqueue && args.value(QStringLiteral("next")).toBool();
        const bool play = args.value(QStringLiteral("play")).toBool() && enqueue;
        const bool isPortablePlaylist = kind == QLatin1String("playlist");
        QueuePlacement placement = QueuePlacement::Append;
        if (!enqueue) {
            const auto itemClass = isPortablePlaylist ? PlayItemClass::Collection : PlayItemClass::Item;
            placement = resolvePlayPlacement(itemClass, playIntent,
                                             tracks.size() == 1 && itemClass == PlayItemClass::Item);
        } else if (next) {
            placement = QueuePlacement::Next;
        } else if (play) {
            const auto itemClass = isPortablePlaylist ? PlayItemClass::Collection : PlayItemClass::Item;
            placement = resolvePlayPlacement(itemClass, playIntent,
                                             tracks.size() == 1 && itemClass == PlayItemClass::Item);
        }
        auto reply = submitQueueTracks(tracks, placement, play || !enqueue, 0, effectiveActor);
        if (enqueue) reply.insert(QStringLiteral("enqueued"), static_cast<int>(tracks.size()));
        return reply;
    }
    if (command == QLatin1String("rate") || command == QLatin1String("prefer")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const bool prefer = command == QLatin1String("prefer");
        const auto preference = args.value(QStringLiteral("preference")).toString();
        if (prefer && preference != QLatin1String("like") && preference != QLatin1String("dislike")
            && preference != QLatin1String("clear")) return error(QStringLiteral("prefer needs like, dislike, or clear"));
        const auto [kind, id] = portableTarget();
        if (!m_selectedHistory && (prefer || !kind.isEmpty()))
            return error(QStringLiteral("Portable annotations require a Core generation"));
        int rating = -1;
        if (!prefer && !args.value(QStringLiteral("clear")).toBool()) {
            rating = args.contains(QStringLiteral("rating"))
                ? args.value(QStringLiteral("rating")).toInt(-1)
                : args.value(QStringLiteral("rating0To100")).toInt(-1);
            if (rating < 0 || rating > 100) return error(QStringLiteral("rate needs a rating in 0..100 or clear"));
        }
        Track rated;
        QString recording;
        if (kind.isEmpty()) {
            const QString pathArg = args.value(QStringLiteral("path")).toString();
            const QString connArg = args.value(QStringLiteral("extension_connection_id")).toString().trimmed();
            if (!pathArg.isEmpty()) {
                if (isExtensionMedia(pathArg)) {
                    const auto sameExtensionUri = [](const QString &a, const QString &b) -> bool {
                        if (a == b) return true;
                        const auto ra = MediaRef::fromUri(a);
                        const auto rb = MediaRef::fromUri(b);
                        return ra && rb && ra->extensionId == rb->extensionId && ra->item == rb->item;
                    };
                    QVector<Track> candidates;
                    QVector<Track> publicRouteCandidates;
                    const auto consider = [&](const Track &cand, bool allowPublicOnRoute) {
                        if (cand.path.isEmpty() || !sameExtensionUri(cand.path, pathArg)) return;
                        if (!connArg.isEmpty()) {
                            if (cand.extensionConnectionId == connArg) {
                                candidates.push_back(cand);
                            } else if (allowPublicOnRoute && cand.extensionConnectionId.isEmpty()) {
                                publicRouteCandidates.push_back(cand);
                            }
                            return;
                        }
                        candidates.push_back(cand);
                    };
                    if (m_player != nullptr) {
                        consider(m_player->currentTrack(), false);
                        for (const Track &queued : m_player->queue()) {
                            consider(queued, false);
                        }
                    }
                    if (m_runtimeIpcV2 != nullptr) {
                        for (const Track &cached : m_runtimeIpcV2->findCachedExtensionTracks(pathArg, connArg)) {
                            consider(cached, true);
                        }
                    }
                    if (candidates.isEmpty() && !publicRouteCandidates.isEmpty()) {
                        candidates = std::move(publicRouteCandidates);
                    }
                    if (candidates.isEmpty()) {
                        return error(QStringLiteral("Unknown track path to annotate"), QStringLiteral("not-found"));
                    }
                    if (connArg.isEmpty() && candidates.size() > 1) {
                        const auto routing = serviceRouting();
                        QSet<QString> owners;
                        for (const Track &cand : candidates) {
                            QString owner;
                            if (const auto key = extensionTrackOwnerKey(cand, routing.get()); key && key->valid()) {
                                owner = key->isPublic()
                                    ? QStringLiteral("public")
                                    : QStringLiteral("acct:%1").arg(key->account);
                            } else if (!cand.extensionConnectionId.isEmpty()) {
                                owner = QStringLiteral("conn:%1").arg(cand.extensionConnectionId);
                            } else if (cand.extensionListing && cand.extensionListing->accountScoped
                                       && !cand.extensionListing->ownerAccount.isEmpty()) {
                                owner = QStringLiteral("owner:%1").arg(cand.extensionListing->ownerAccount);
                            } else {
                                owner = QStringLiteral("default");
                            }
                            owners.insert(owner);
                        }
                        if (owners.size() > 1) {
                            return error(QStringLiteral("Ambiguous extension track across multiple accounts; specify extension_connection_id"),
                                         QStringLiteral("ambiguous"));
                        }
                    }
                    rated = std::move(candidates.front());
                } else {
                    const auto sources = radioSources();
                    rated = ipcPathTrack(sources, pathArg);
                    if (rated.path.isEmpty() && m_player != nullptr) {
                        const Track cur = m_player->currentTrack();
                        if (cur.path == pathArg) {
                            rated = cur;
                        } else {
                            for (const Track &queued : m_player->queue()) {
                                if (queued.path == pathArg) {
                                    rated = queued;
                                    break;
                                }
                            }
                        }
                    }
                    if (rated.path.isEmpty() && !m_selectedHistory && m_database != nullptr) {
                        rated = m_database->trackForPath(QDir::cleanPath(pathArg));
                    }
                    if (rated.path.isEmpty()) {
                        return error(QStringLiteral("Unknown track path to annotate"), QStringLiteral("not-found"));
                    }
                }
                if (rated.hasServiceSource() && !rated.localCatalogue) {
                    QVector<Track> batch{std::move(rated)};
                    hydrateExtensionTracks(batch);
                    rated = std::move(batch.front());
                }
            } else {
                rated = m_player->currentTrack();
                if (rated.path.isEmpty()) return error(QStringLiteral("No current track to annotate"));
                if (!connArg.isEmpty() && rated.extensionConnectionId != connArg) {
                    return error(QStringLiteral("Unknown track path to annotate"), QStringLiteral("not-found"));
                }
            }
        } else if (kind == QLatin1String("recording") && !id.isEmpty() && id.size() <= 128) {
            recording = id;
        } else if (kind == QLatin1String("file") || kind == QLatin1String("occurrence")) {
            const auto tracks = portableTracks(kind, id);
            if (tracks.isEmpty()) return error(QStringLiteral("Unknown portable annotation target"));
            rated = tracks.front();
        } else {
            return error(QStringLiteral("Invalid portable annotation target"));
        }
        if (m_selectedHistory) {
            auto reply = m_ipc->deferReply();
            if (!reply) return error(QStringLiteral("Deferred IPC reply is unavailable"));
            const auto revision = args.value(QStringLiteral("revision")).toInteger(-1);
            const auto queueRevision = revision >= 0
                ? std::optional(m_player->queueRevisionFence(static_cast<quint64>(revision)))
                : std::nullopt;
            editPortableAnnotation(rated, recording, prefer ? preference : QString(), rating,
                [reply = std::move(reply)](QJsonObject outcome) { if (reply) reply(outcome); }, queueRevision);
            return {};
        }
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
        if (m_runtimeIpcV2 != nullptr) {
            m_runtimeIpcV2->notifyRatingChanged(rated.path, rating >= 0 ? rating : rated.rating0To100);
        }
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
    const auto cancelDeferredRadio = [this](quint64 preparationId) {
        cancelRadioStartPreparation(preparationId);
    };
    if (command == QLatin1String("start-taste-radio")) {
        const QString name = args.value(QStringLiteral("name")).toString();
        if (!TasteProfiles::validName(name)) {
            return error(QStringLiteral("start-taste-radio needs a local seed name."));
        }
        int timeoutMs = 0;
        QString timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        const QString unavailable = QStringLiteral("unavailable-taste-seed");
        DeferredRadioReply reply(this, m_ipc, QStringLiteral("radio"), unavailable,
                                 cancelDeferredRadio, timeoutMs);
        if (reply.refusedDeferral()) {
            return error(QStringLiteral("Too many pending deferred replies on this connection"),
                         QStringLiteral("client-backpressure"));
        }
        switch (startTasteRadio(name, reply.hooks())) {
        case TasteRadioStart::Started:
            return reply.accepted(m_radioStartPreparationId);
        case TasteRadioStart::TooLarge:
            return reply.refused(QStringLiteral("taste-seed-too-large"));
        case TasteRadioStart::Unavailable:
            break;
        }
        return reply.refused(unavailable);
    }
    if (command == QLatin1String("start-radio")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const auto [kind, id] = portableTarget();
        QString path;
        if (kind.isEmpty()) {
            const auto input = args.value(QStringLiteral("path")).toString();
            if (!input.isEmpty() && TrackJson::publicPath(input) == input && !isExtensionMedia(input))
                path = QFileInfo(input).absoluteFilePath();
        } else if (!args.contains(QStringLiteral("path")) && (kind == QLatin1String("file") || kind == QLatin1String("recording"))) {
            const auto tracks = portableTracks(kind, id);
            if (!tracks.isEmpty()) path = tracks.front().path;
        }
        if (path.isEmpty()) return error(QStringLiteral("start-radio needs a library path or playable portable key"));
        const bool started = startRadio(path);
        return QJsonObject{{QStringLiteral("radio"),
                            started ? QStringLiteral("started") : QStringLiteral("unknown-track")}};
    }
    if (command == QLatin1String("start-artist-radio")) {
        const QString artist = args.value(QStringLiteral("artist")).toString().trimmed();
        if (artist.isEmpty()) {
            return error(QStringLiteral("start-artist-radio needs an \"artist\""));
        }
        int timeoutMs = 0;
        QString timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        DeferredRadioReply reply(this, m_ipc, QStringLiteral("radio"), QStringLiteral("unknown-artist"),
                                 cancelDeferredRadio, timeoutMs);
        if (reply.refusedDeferral()) {
            return error(QStringLiteral("Too many pending deferred replies on this connection"),
                         QStringLiteral("client-backpressure"));
        }
        return startArtistRadio(artist, reply.hooks())
            ? reply.accepted(m_radioStartPreparationId)
            : reply.refused(QStringLiteral("unknown-artist"));
    }
    if (command == QLatin1String("start-mix")) {
        const QString mode = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
        if (!RadioMix::modeFromString(mode)) {
            return QJsonObject{{QStringLiteral("mix"), QStringLiteral("unknown-mode")}};
        }
        int timeoutMs = 0;
        QString timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        DeferredRadioReply reply(this, m_ipc, QStringLiteral("mix"), QStringLiteral("empty-pool"),
                                 cancelDeferredRadio, timeoutMs);
        if (reply.refusedDeferral()) {
            return error(QStringLiteral("Too many pending deferred replies on this connection"),
                         QStringLiteral("client-backpressure"));
        }
        return startMix(mode, reply.hooks())
            ? reply.accepted(m_radioStartPreparationId)
            : reply.refused(QStringLiteral("empty-pool"));
    }
    if (command == QLatin1String("radio-reasons")) {
        QJsonArray picks;
        if (m_radioSession) {
            QHash<QString, const Track *> queuedTracks;
            QSet<QString> repeatedPaths;
            for (const Track &track : m_player->queue()) {
                if (track.path.isEmpty()) continue;
                if (queuedTracks.contains(track.path)) repeatedPaths.insert(track.path);
                else queuedTracks.insert(track.path, &track);
            }
            for (const RadioSession::PickReason &reason : m_radioSession->pickReasons()) {
                QJsonObject pick{
                    {QStringLiteral("path"), TrackJson::publicPath(reason.path)},
                    {QStringLiteral("components"), reasonComponentsJson(reason.components)},
                    {QStringLiteral("sentence"), ReasonText::sentence(reason.components)},
                    {QStringLiteral("breakdown"), ReasonText::breakdown(reason.components)},
                };
                if (const auto *queued = queuedTracks.value(reason.path)) {
                    const auto display = trackJson(*queued);
                    auto keys = display.value(QStringLiteral("portable")).toObject();
                    if (repeatedPaths.contains(reason.path)) keys.remove(QStringLiteral("occurrence_id"));
                    if (!keys.isEmpty()) pick.insert(QStringLiteral("portable"), keys);
                    pick.insert(QStringLiteral("artist"), display.value(QStringLiteral("artist")));
                    pick.insert(QStringLiteral("title"), display.value(QStringLiteral("title")));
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
    if (m_runtimeIpcV2 != nullptr) {
        if (auto handled = m_runtimeIpcV2->dispatch(command, args, effectiveActor, effectiveCommandId)) {
            return *handled;
        }
    }
    return error(QStringLiteral("unknown command \"%1\"").arg(command));
}

muzaiten::runtime::SourceDecisions AppCore::playbackSources(const muzaiten::runtime::SourceWindow &window,
    const muzaiten::runtime::SourceAvailability &availability,
    const muzaiten::runtime::SourcePreferences &preferences) const
{
    Q_ASSERT(thread() == QThread::currentThread());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    return muzaiten::runtime::decideSources(index, window, availability, preferences);
}

muzaiten::runtime::SourceAvailability AppCore::serviceAvailability(const muzaiten::runtime::SourceWindow &window,
    muzaiten::runtime::SourceAvailability base) const
{
    Q_ASSERT(thread() == QThread::currentThread());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    const auto routing = serviceRouting();
    return muzaiten::runtime::populateServiceAvailability(index, window, *routing, std::move(base));
}

muzaiten::runtime::SourceDecisions AppCore::playbackSources(const muzaiten::runtime::SourceWindow &window,
    const muzaiten::runtime::SourcePreferences &preferences) const
{
    Q_ASSERT(thread() == QThread::currentThread());
    const auto index = m_catalogueOwner ? m_catalogueOwner->sourceIndex() : nullptr;
    const auto availability = muzaiten::runtime::populateServiceAvailability(index, window, *serviceRouting());
    return muzaiten::runtime::decideSources(index, window, availability, preferences);
}

std::shared_ptr<const ServiceRoutingTable> AppCore::serviceRouting() const
{
    return m_extensions ? m_extensions->serviceRouting() : ServiceRoutingTable::empty();
}
