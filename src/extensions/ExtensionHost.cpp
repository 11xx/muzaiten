#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionActivationCheck.h"
#include "extensions/ExtensionReleaseStore.h"
#include <QRandomGenerator>
#include "core/StartupTiming.h"

#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionArtworkWorker.h"
#include "extensions/ExtensionAuth.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionLibrary.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionMediaResolver.h"
#include "extensions/ExtensionOutbox.h"
#include "extensions/ExtensionProcess.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionSettings.h"
#include "app/AppPaths.h"
#include "core/MediaRef.h"
#include "core/SecretRedactor.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "musicdata/ReaderRules.h"
#include "player/PlaybackSessionEvent.h"
#include "player/PlayerCore.h"
#include "playback/PlaybackBackend.h"
#include <QScopeGuard>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDate>
#include <QDeadlineTimer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QPromise>
#include <QRegularExpression>
#include <QSet>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QStringDecoder>
#include <QtConcurrentRun>
#include <algorithm>
#include <chrono>
#include <set>
#include <limits>
#include <map>
#include <vector>

namespace {
using namespace Qt::StringLiterals;
constexpr qsizetype maxConcurrentSignIns = 8;
const QString secretBackendSetting = QStringLiteral("extensions/secret-backend");

ExtensionSecretBackend readSecretBackend(SettingsStore &settings)
{
    const auto saved = settings.setting(secretBackendSetting);
    if (saved == extensionSecretBackendName(ExtensionSecretBackend::SessionMemory))
        return ExtensionSecretBackend::SessionMemory;
    if (saved == extensionSecretBackendName(ExtensionSecretBackend::Passphrase))
        return ExtensionSecretBackend::Passphrase;
    return ExtensionSecretBackend::Keyring;
}

std::optional<ExtensionSecrets::Operation> secretMethod(const QString &method)
{
    using Operation = ExtensionSecrets::Operation;
    if (method == QStringLiteral("secrets.get")) return Operation::Get;
    if (method == QStringLiteral("secrets.put")) return Operation::Put;
    if (method == QStringLiteral("secrets.delete")) return Operation::Delete;
    return {};
}
std::optional<QString> secretText(QByteArrayView bytes)
{
    QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless
        | QStringConverter::Flag::ConvertInitialBom);
    QString text = decoder.decode(bytes);
    if (decoder.hasError()) return {};
    return text;
}

qint64 now() { return QDateTime::currentMSecsSinceEpoch(); }
QString approvalKey(const QString &id) { return QStringLiteral("extensions/approval/") + id; }
struct Approval {
    QByteArray fingerprint;
    QStringList capabilities;
    bool enabled = false;
    bool legacy = false;
    QString version;
    QJsonObject requested = {};
};
QJsonObject requestedCapabilities(const ExtensionStatus &status)
{
    auto required = status.capabilities;
    auto optional = status.optionalCapabilities;
    required.sort();
    optional.sort();
    return {{u"required"_s, QJsonArray::fromStringList(required)}, {u"optional"_s, QJsonArray::fromStringList(optional)}};
}
Approval readApproval(const QString &setting)
{
    if (setting.isEmpty()) return {};
    const auto object = QJsonDocument::fromJson(setting.toUtf8()).object();
    if (object.isEmpty()) return {setting.toLatin1(), {}, true, true, {}};
    Approval approval{object.value(QStringLiteral("fingerprint")).toString().toLatin1(), {},
                      object.value(QStringLiteral("enabled")).toBool(), false,
                      object.value(QStringLiteral("version")).toString()};
    for (const auto &capability : object.value(QStringLiteral("approved")).toArray())
        approval.capabilities.append(capability.toString());
    approval.requested = object.value(u"requested"_s).toObject();
    return approval;
}
bool saveApproval(SettingsStore &settings, const QString &id, const Approval &approval)
{
    QJsonObject value{{QStringLiteral("fingerprint"), QString::fromLatin1(approval.fingerprint)},
        {QStringLiteral("approved"), QJsonArray::fromStringList(approval.capabilities)},
        {QStringLiteral("enabled"), approval.enabled}};
    if (!approval.requested.isEmpty()) value.insert(u"requested"_s, approval.requested);
    if (!approval.version.isEmpty()) value.insert(QStringLiteral("version"), approval.version);
    return settings.setSetting(approvalKey(id), QString::fromUtf8(QJsonDocument(value).toJson(QJsonDocument::Compact)));
}
QStringList grantFor(const ExtensionManifest &manifest, const Approval &approval)
{
    if (!manifest.valid || !approval.enabled || manifest.fingerprint.isEmpty()
        || manifest.fingerprint != approval.fingerprint) return {};
    QStringList grant = manifest.status.capabilities;
    for (const auto &capability : manifest.status.availableOptional)
        if (!approval.legacy && approval.capabilities.contains(capability)) grant.append(capability);
    return grant;
}
bool workCount(const QJsonValue &value, int &count)
{
    const qint64 number = value.toInteger(-1);
    if (number < 0 || number > std::numeric_limits<int>::max()) return false;
    count = static_cast<int>(number);
    return true;
}
QJsonObject failure(const QString &error) { return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}}; }
QString plainText(const QString &text)
{
    static const QRegularExpression url(QStringLiteral("(?:https?|file)://[^\\s]+"), QRegularExpression::CaseInsensitiveOption);
    QString safe = text.left(4096);
    safe.replace(url, QStringLiteral("[redacted URL]"));
    return muzaiten::SecretRedactor::global().redactString(std::move(safe));
}
bool validReportContextValue(const QJsonValue &value, int depth = 0)
{
    if (depth > 8) return false;
    if (value.isString()) return !value.toString().contains(QStringLiteral("://"), Qt::CaseInsensitive);
    if (value.isArray()) {
        for (const auto &item : value.toArray()) if (!validReportContextValue(item, depth + 1)) return false;
        return true;
    }
    if (value.isObject()) {
        const auto obj = value.toObject();
        for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
            const auto lower = it.key().toLower();
            if (lower == QStringLiteral("url") || lower == QStringLiteral("uri")
                || lower == QStringLiteral("token") || lower == QStringLiteral("access_token")
                || lower == QStringLiteral("refresh_token") || lower == QStringLiteral("authorization")
                || lower == QStringLiteral("credentials") || lower == QStringLiteral("password")
                || lower == QStringLiteral("secret"))
                return false;
            if (!validReportContextValue(it.value(), depth + 1)) return false;
        }
        return true;
    }
    return true;
}
QString sanitizeReportErrorCode(const QString &raw)
{
    static const QSet<QString> allowed{
        QStringLiteral("playback_failed"), QStringLiteral("resolve_failed"),
        QStringLiteral("stream_stalled"), QStringLiteral("stream_start_timeout"),
        QStringLiteral("rendition_unavailable"), QStringLiteral("lease_unavailable"),
        QStringLiteral("source_unavailable"), QStringLiteral("storage_unavailable"),
        QStringLiteral("extension_disabled"), QStringLiteral("extension_unavailable"),
        QStringLiteral("stale_connection"),
    };
    return allowed.contains(raw) ? raw : QStringLiteral("playback_failed");
}
QString normalizeLeaseInvalidationReason(const QString &raw)
{
    static const QSet<QString> allowed{
        QStringLiteral("signed_out"), QStringLiteral("connection_removed"),
        QStringLiteral("connection_replaced"), QStringLiteral("quality_changed"),
        QStringLiteral("extension_disabled"), QStringLiteral("revoked"),
        QStringLiteral("expired"), QStringLiteral("lease_invalidated"),
    };
    return allowed.contains(raw) ? raw : QStringLiteral("lease_invalidated");
}
QString deferredSelfCheckReasonText(const QString &reason)
{
    if (reason == u"http_timeout"_s)
        return u"Deferred: network timeout during activation self-check"_s;
    if (reason == u"upstream_unavailable"_s || reason == u"player_js_missing"_s)
        return u"Deferred: upstream unavailable during activation self-check"_s;
    return u"Deferred: offline during activation self-check"_s;
}
}
using namespace Qt::StringLiterals;

namespace {

using LibraryReadResult = std::expected<ExtensionLibrary::ReadResponse, QString>;

// The queued owner belongs to whichever side takes the runnable out of the
// pool. A running read keeps its slot until its bounded work has exited.
class LibraryReadJob final : public QRunnable, public std::enable_shared_from_this<LibraryReadJob> {
public:
    using Work = std::function<LibraryReadResult(const std::atomic_bool &)>;

    explicit LibraryReadJob(Work work) : m_work(std::move(work)) { setAutoDelete(false); }

    QFuture<LibraryReadResult> start()
    {
        m_queuedOwner = shared_from_this();
        m_result.start();
        QThreadPool::globalInstance()->start(this);
        return m_result.future();
    }

    void run() override
    {
        const auto running = std::move(m_queuedOwner);
        m_result.addResult(m_work(m_permit));
        m_result.finish();
    }

    void cancel()
    {
        m_permit = false;
        if (!QThreadPool::globalInstance()->tryTake(this)) return;
        m_removed = true;
        m_queuedOwner.reset();
        m_work = {};
        m_result.addResult(LibraryReadResult(std::unexpected(u"canceled"_s)));
        m_result.finish();
    }

    bool permitted() const { return m_permit; }
    bool removed() const { return m_removed; }

private:
    Work m_work;
    QPromise<LibraryReadResult> m_result;
    std::shared_ptr<LibraryReadJob> m_queuedOwner;
    std::atomic_bool m_permit = true;
    bool m_removed = false;
};

}

class ExtensionHost::Impl {
public:
    struct Entry {
        ExtensionManifest manifest;
        ExtensionProcess *process = nullptr;
        std::optional<QJsonObject> deliveredSettings;
        std::shared_ptr<ExtensionDiagnostics> diagnostics = std::make_shared<ExtensionDiagnostics>();
        ExtensionAuth *signIn = nullptr;
        Approval approval;
        QVector<ExtensionStoredConnection> connections;
        std::optional<ExtensionConnectionRef> binding;
        std::optional<ExtensionConnectionRef> reopenOnly;
        bool reopenRejected = false;
        std::shared_ptr<ExtensionProcess::Incoming> opening;
        std::shared_ptr<std::atomic_bool> secretBinding;
        bool removing = false, allowAfterRemoval = false, waking = false, wakeFailed = false, updating = false;
        QString accountLabel, accountHandle;
        QMap<QString, QString> accountErrors;
        QString cleanupError;
        QString errorConnection;
        int activeWork = 0;
        bool activeHoldStarted = false;
        QDeadlineTimer activeUntil;
        bool enabled = false, fetching = false, ackWriting = false, blocked = false;
        bool backlogNotice = false, managingReports = false, reportWakeAttempted = false;
        QVector<ExtensionReportGroup> reports;
        QUuid reportScope = QUuid::createUuid();
        qint64 retryAt = 0, idleSince = 0, lastSent = 0, lastAck = 0, ackWanted = 0;
        int pendingWrites = 0, workWrites = 0;
        struct PendingReportAppend {
            QJsonObject data;
        };
        QVector<PendingReportAppend> pendingReportAppends;
        bool reportAppendInFlight = false;
        bool reportAppendRetrying = false;
        bool shutdownReportAppendFailed = false;
        int reportAppendFailures = 0;
        qint64 nextReportAppendRetryMs = 0;
        int totalPendingWrites() const
        {
            return pendingWrites + static_cast<int>(pendingReportAppends.size());
        }
        bool hasDrainableReportAppends() const
        {
            return !pendingReportAppends.isEmpty() && !shutdownReportAppendFailed;
        }
        quint64 generation = 0, deliveryEpoch = 0;
        QVector<qint64> crashes;
        QHash<qint64, QString> delivered;
        QSet<qint64> acknowledgedDelivered;
        QSet<qint64> retiredDelivery;
        struct PendingScopedRequest {
            Async::RequestId id = 0;
            quint64 generation = 0;
            QString method;
            ExtensionConnectionRef connection;
            QJsonObject params;
            std::function<void(Async::Result<QJsonObject>)> done;
            qint64 deadlineMs = 0;
            quint64 timingAttempt = 0;
        };
        struct IdleMediaRequest {
            Async::RequestId id;
            QJsonObject params;
            std::function<void(Async::Result<QJsonObject>)> done;
            quint64 timingAttempt;
        };
        QVector<IdleMediaRequest> idleMediaRequests;
        bool idleStopping = false;
        QHash<QString, MediaLease> leases;
        QSet<Async::RequestId> speculativeResolves;
        QSet<Async::RequestId> mediaResolves;
        bool checkingLaunch = false;
        QHash<Async::RequestId, QString> pendingLeaseResolves;
        struct ReadReservation {
            QString account;
            QString occurrence;
            QString leaseId;
            quint64 generation;
            bool speculative;
        };
        QHash<quint64, ReadReservation> readReservations;
        qsizetype readCount(const QString &account, bool speculativeOnly = false) const
        {
            return std::ranges::count_if(readReservations, [&](const ReadReservation &read) {
                return read.account == account && (!speculativeOnly || read.speculative);
            });
        }
        QString speculativeAccount;
        qint64 lastSpeculativeResolveAt = 0;
        qint64 speculativeBlockedUntil = 0;
        QVector<PendingScopedRequest> pendingScoped;
        QHash<QString, ExtensionLibrary::CursorState> libraryCursors;
        QVector<QString> libraryCursorOrder;
        std::shared_ptr<LibraryReadJob> libraryRead;
        struct CheckedPublicProvenance {
            ExtensionCatalogue::Reference subjectRef;
            ExtensionCatalogue::Reference listingRef;
            ExtensionCatalogue::Fields fields;
            ExtensionCatalogue::Fact<QString> supplier;
            ExtensionCatalogue::Fact<QString> listingForm;
            ExtensionCatalogue::Fact<QVector<ExtensionCatalogue::Rendition>> listingQuality;
            QVector<QString> listingIdentifiers;
        };
        QHash<ExtensionTrackOwnerKey, CheckedPublicProvenance> publicProvenance;
        QVector<ExtensionTrackOwnerKey> publicProvenanceOrder;
        std::shared_ptr<const ExtensionArtwork::Root> artworkRoot;
        quint64 artworkRootGeneration = 0;
        QTimer *disableStopTimer = nullptr;
    };
    struct CataloguePending {
        Async::RequestId id;
        ExtensionCatalogue::Query query;
        ExtensionCatalogue::Reply done;
        std::optional<Async::Result<QJsonObject>> wireReply;
        std::optional<ExtensionCatalogue::Wire::QueueReplay> replay = {};
        QDeadlineTimer replayDeadline = {};
    };
    struct CatalogueNavigation {
        ExtensionCatalogue::Session session;
        quint64 generation = 0;
        QPointer<QObject> owner;
        QMetaObject::Connection destroyed;
        QString method;
        QJsonObject params;
        ExtensionCatalogue::Cursor cursor;
        QString wireCursor;
        std::optional<CataloguePending> pending;
        QVector<ExtensionCatalogue::Artwork> artwork;
        ExtensionCatalogue::Wire::Pagination pagination;
        std::optional<ExtensionCatalogue::SubjectKind> detailKind;
        QHash<QUuid, QString> artworkMediaItems;
    };
    struct CatalogueRoute {
        std::optional<ExtensionCatalogue::Detail> initialDetail;
        struct Checked : ExtensionCatalogue::Result {
            Async::RequestId request;
            int actionCount = 0;
        };
        QObject pageOwner, detailOwner;
        QTimer deadline;
        QString extension, destination, account;
        QByteArray fingerprint;
        std::optional<ExtensionCatalogue::Session> session;
        std::optional<quint64> processGeneration;
        quint64 openingSerial = 0;
        quint64 pageSerial = 0, detailSerial = 0;
        Async::RequestId pendingPage = 0, pendingDetail = 0;
        std::optional<Checked> page, detail;
    };
    struct PlaybackArtwork {
        ExtensionCatalogue::Session session;
        ExtensionCatalogue::Artwork descriptor;
        QString occurrence;
        bool operator==(const PlaybackArtwork &) const = default;
    };
    QPointer<PlayerCore> player;
    std::optional<PlaybackArtwork> playbackCover;
    ExtensionArtwork::PlaybackOffer playbackOffer;
    Async::RequestId playbackCoverRequest = 0;
    QUuid waitingPlaybackCover;
    bool playbackCoverOfferFresh = false;
    QByteArray playbackCoverRgba;
    std::optional<QByteArray> playbackCoverSha256;
    QString playbackCoverFailureCode;

    using TrackThumbCallback =
        std::function<void(QByteArray, int, std::optional<ExtensionArtwork::CacheKey>, QString)>;
    using RawArtworkCallback =
        std::function<void(ExtensionArtwork::VerifiedBytes, QString)>;
    struct RawArtworkWaiter {
        Async::RequestId id = 0;
        RawArtworkCallback callback;
    };
    struct PlaybackThumbWaiter {
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Row;
        QString sha256Hex;
        QVector<TrackThumbCallback> callbacks;
    };
    QVector<PlaybackThumbWaiter> playbackCoverThumbWaiters;
    struct PendingTrackThumb {
        QString key;
        QString extensionId;
        QString connectionId;
        QString artworkRef;
        QString mediaItem;
        QString sha256Hex;
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Header;
        qint64 deadlineMs = 0;
        QVector<TrackThumbCallback> callbacks;
        bool rawBytesMode = false;
        int targetTier = 0;
        bool highPriority = false;
        QVector<RawArtworkWaiter> rawCallbacks;
    };
    QVector<PendingTrackThumb> pendingTrackThumbs;
    QHash<QString, QVector<TrackThumbCallback>> activeTrackThumbCallbacks;
    QHash<QString, std::shared_ptr<QVector<RawArtworkWaiter>>> activeRawArtworkCallbacks;

    enum class ArtworkKind { Catalogue, Playback, TrackThumbnail };
    struct ArtworkPending {
        QObject *key;
        QPointer<QObject> owner;
        ArtworkKind kind = ArtworkKind::Catalogue;
        // Playback jobs carry their authority in the descriptor's live offer handle.
        std::optional<quint64> navigation;
        ExtensionCatalogue::Session session;
        ExtensionCatalogue::Artwork descriptor;
        QString ticket;
        ExtensionArtwork::Reply done;
        std::shared_ptr<ExtensionArtwork::Permit> permit;
        std::shared_ptr<const ExtensionArtwork::Root> root;
        QTimer *timer;
        bool worker = false;
        std::optional<ExtensionArtwork::Size> rendition;
        QString cancellation;
        int targetSide = 0;
        int requestedTargetSide = 0;
        QString mediaItem;
        QString replyResolvedRef;
        bool replyProvisional = false;
        bool awaitingFetch = true;
    };
    ExtensionHost *q;
    Paths paths;
    ExtensionReleaseStore releases;
    std::unique_ptr<ExtensionActivationCheckRunner> activationCheck;
    bool activationCheckIsRemote = false;
    QHash<QString, std::function<void(bool, QString)>> pendingLaunchCompletions;
    QTimer releaseTimer;
    bool releaseBusy = false;
    QSet<QString> pendingChecks, pendingUpdates, incompatibleChecked;
    QTimer autoDispatch;
    Timing timing;
    SettingsStore &settings;
    ExtensionOutbox outbox;
    ExtensionSecrets secrets;
    quint64 backendRevision = 0;
    ExtensionMediaResolver mediaResolver;
    std::map<QString, Entry> entries;
    std::shared_ptr<const ServiceRoutingTable> routingTable = ServiceRoutingTable::empty();
    ServiceRoutingTable::ConnectionStorage connectionStorage = ServiceRoutingTable::ConnectionStorage::Loading;
    QHash<Async::RequestId, QString> requests;
    QHash<QObject *, CatalogueNavigation> catalogue;
    struct ReadinessInvalidatedRoute {
        ExtensionCatalogue::Session session;
        quint64 pageSerial = 0;
        quint64 detailSerial = 0;
    };
    QHash<QUuid, std::shared_ptr<CatalogueRoute>> catalogueRoutes;
    QHash<QUuid, ReadinessInvalidatedRoute> readinessInvalidatedRoutes;
    QHash<Async::RequestId, ArtworkPending> artwork;
    QPointer<muzaiten::domain::DomainCoordinator> catalogueOwner;
    ExtensionQueueBridge queueBridge;
    struct PublicCacheState {
        mutable QMutex mutex;
        QHash<QString, PublicExtensionMetadata> checkedByOwnerKey;
        QHash<QString, PublicExtensionMetadata> cachedByOwnerKey;
    };
    std::shared_ptr<PublicCacheState> publicCache = std::make_shared<PublicCacheState>();
    QThreadPool artworkWorker;
    int approvalRunning = 0;
    bool shutdownExpired = false;
    std::shared_ptr<LibraryReadJob> libraryRead;
    quint64 nextNavigation = 0;
    Async::RequestId nextRequest = 0;
    QString error;
    QString settingsRoot;
    bool initialized = false, storageHealthy = false, backlogsLoaded = false, shuttingDown = false;
    bool shutdownStarting = false, shutdownDraining = false, refreshPending = false, outboxClosed = false, outboxClosing = false;
    bool correlationsDrained = true, shutdownStorageClean = true;
    QMap<QString, QString> approvedPaths;
    QString startupStorageError, storageError;
    bool reportStorageStarted = false;
    bool checkingFingerprints = false;
    QTimer maintenance, shutdownTimer, wakeTimer;
    QTimer credentialRetry;
    struct CleanupItem {
        QString extension;
        ExtensionConnectionRef connection;
        std::optional<ExtensionCredentialSlot> slot;
    };
    QList<CleanupItem> cleanupQueue;
    bool cleanupRunning = false, cleanupRequested = false;
    QSet<QString> cleanupFailures;
    std::vector<std::function<void(bool)>> shutdownDone;
    qint64 shutdownDeadline = 0;
    qint64 shutdownDrainUntil = 0;

    Impl(ExtensionHost *owner, Paths p, SettingsStore &store, Timing limits)
        : q(owner), paths(std::move(p)), releases(paths.managedRoot), timing(limits), settings(store), outbox(paths.outboxPath),
          secrets({paths.profileRoot, paths.configRoot, QFileInfo(paths.outboxPath).absolutePath(),
                   paths.dataRoot}, QFileInfo(paths.outboxPath).absolutePath(), readSecretBackend(settings)),
          mediaResolver(ExtensionMediaHooks{
              .request = [this](QString id, QString method, QJsonObject params, auto done, quint64 attempt) {
                  return request(id, method, params, std::move(done), attempt);
              },
              .serviceRouting = [this]() {
                  return q->serviceRouting();
              },
              .routeTrack = [this](const Track &track, ServiceRoutingTable::TrackUse use) {
                  return q->serviceRouting()->routeTrack(track, use);
              },
              .playbackWaitReason = [this](const Track &track, const ServiceRouteResult &route) {
                  return q->serviceRouting()->playbackWaitReason(track, route);
              },
              .routedConnection = [this](const ServiceRouteResult &route) {
                  return q->serviceRouting()->artworkConnection(route);
              },
              .sharedExtensionDisplay = [this](const Track &track) {
                  return q->sharedExtensionDisplay(track);
              },
              .cancel = [this](auto id) { cancel(id); },
              .hasLeaseGrant = [this](const QString &id) {
                  const auto *entry = find(id);
                  return entry && entry->enabled && entry->manifest.status.granted.contains(QStringLiteral("lease"));
              },
              .requiresConnection = [this](const QString &id) {
                  return q->extensionUsesConnections(id);
              },
              .hasConnection = [this](const QString &id) {
                  const auto *entry = find(id);
                  if (!entry) return false;
                  if (entry->binding) return true;
                  const auto *row = currentConnection(*entry);
                  return row && row->fingerprint == entry->manifest.fingerprint;
              },
              .activeConnection = [this](const QString &id) -> std::optional<ExtensionConnectionRef> {
                  const auto *entry = find(id);
                  return entry && entry->binding ? entry->binding : std::nullopt;
              },
              .processGeneration = [this](const QString &id) -> quint64 {
                  const auto *entry = find(id);
                  return entry ? entry->generation : 0;
              },
              .prefetchLimits = [this](const QString &id) -> MediaResolver::PrefetchLimits {
                  const auto *entry = find(id);
                  if (!entry || !entry->manifest.negotiatedFeatures.contains(ExtensionProtocol::prefetch)) return {0, 0};
                  const auto &cap = entry->manifest.status.streamingCapacity;
                  return {cap.maxPrefetchDepth, cap.minSpeculativeResolveIntervalMs};
              },
              .canAdmitPlayback = [this](const QString &id, QString *errorOut) {
                  return canAdmitReportablePlayback(id, errorOut);
              },
              .requiresPlaybackAdmission = [this](const Track &track) {
                  const auto route = q->serviceRouting()->routeTrack(track);
                  return reportable(find(route.extensionId));
              },
              .admitPlayback = [this](const PlaybackSessionEvent &event, MediaResolver::AdmissionDone done) {
                  appendReport(event, std::move(done));
              },
              .sourceIsCurrent = [this](const PlayableSource &source) {
                  const auto *entry = find(source.extensionId);
                  if (!entry || !live(*entry, source.processGeneration) || entry->opening || entry->removing) return false;
                  const auto scope = source.connectionId.isEmpty() ? std::nullopt
                      : std::optional{ExtensionConnectionRef{source.connectionId, source.connectionGeneration}};
                  if (entry->binding != scope) return false;
                  if (!source.lease.valid()) return true;
                  const auto held = entry->leases.constFind(source.lease.leaseId);
                  return held != entry->leases.cend() && held->occurrenceId == source.lease.occurrenceId;
              },
              .registerLease = [this](const MediaLease &lease) { return registerLease(lease); },
              .promoteSource = [this](const PlayableSource &source) {
                  auto *entry = find(source.extensionId);
                  if (!entry || !live(*entry, source.processGeneration)) return false;
                  const auto &lease = source.lease;
                  if (lease.valid()) {
                      auto held = entry->leases.find(lease.leaseId);
                      if (held == entry->leases.end() || held->occurrenceId != lease.occurrenceId
                          || held->connectionId != lease.connectionId || held->connectionGeneration != lease.connectionGeneration)
                          return false;
                      held->speculative = false;
                  }
                  for (auto &read : entry->readReservations) {
                      if (read.account == source.connectionId && read.occurrence == source.queueOccurrenceId
                          && read.leaseId == lease.leaseId && read.generation == source.processGeneration)
                          read.speculative = false;
                  }
                  return true;
              },
              .releaseLease = [this](const MediaLease &lease) { releaseLease(lease); },
              .checkLease = [this](const MediaLease &lease, MediaResolver::CheckDone done) {
                  return checkLease(lease, std::move(done));
              },
              .beginRead = [this](const PlayableSource &source, bool speculative) {
                  return beginRead(source, speculative);
              },
              .endRead = [this](const QString &id, quint64 reservation) { endRead(id, reservation); },
          })
    {
        qRegisterMetaType<std::shared_ptr<const ServiceRoutingTable>>("std::shared_ptr<const ServiceRoutingTable>");
        const QString hostStateDir = !paths.outboxPath.isEmpty()
            ? QFileInfo(paths.outboxPath).absolutePath()
            : QFileInfo(paths.stateRoot).absolutePath();
        settingsRoot = QDir(hostStateDir).filePath(QStringLiteral("extension-settings"));
        const int idealThreads = QThread::idealThreadCount();
        artworkWorker.setMaxThreadCount(std::clamp(idealThreads > 0 ? idealThreads / 2 : 2, 2, 3));
        for (auto manifest : ExtensionManifestReader::discover(paths.manifestDirs + releases.directories())) {
            Entry entry;
            entry.manifest = std::move(manifest);
            auto &status = entry.manifest.status;
            entry.approval = readApproval(settings.setting(approvalKey(status.id)));
            if (entry.manifest.valid && !entry.approval.fingerprint.isEmpty())
                approvedPaths.insert(status.id, entry.manifest.path);
            entries.emplace(status.id, std::move(entry));
        }
        releaseTimer.setSingleShot(true);
        QObject::connect(&releaseTimer, &QTimer::timeout, q, [this] {
            if (shuttingDown || !q->onlineReleaseChecks()) return;
            releaseTimer.start((23 * 60 + QRandomGenerator::global()->bounded(121)) * 60000);
            q->releaseCommand(u"check"_s, {}, [](const auto &) {});
        });
        autoDispatch.setSingleShot(true);
        QObject::connect(&autoDispatch, &QTimer::timeout, q, [this] { dispatchAutoUpdate(); });
        checkingFingerprints = !approvedPaths.isEmpty();
        refreshServiceRouting(false);
        secrets.changed = [this] { emit q->extensionsChanged(); };
        credentialRetry.setSingleShot(true);
        credentialRetry.setInterval(timing.credentialRetryMs);
        QObject::connect(&credentialRetry, &QTimer::timeout, q, [this] { scheduleCredentialCleanup(); });
        secrets.vaultChanged = [this] {
            if (secrets.vaultState().unlocked) scheduleCredentialCleanup();
            emit q->secretVaultChanged();
        };
        wakeTimer.setSingleShot(true);
        wakeTimer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&wakeTimer, &QTimer::timeout, q, [this] { serviceWakes(); });
        maintenance.setInterval(timing.maintenanceMs);
        QObject::connect(&maintenance, &QTimer::timeout, q, [this] { tick(); });
        QObject::connect(&shutdownTimer, &QTimer::timeout, q, [this] { checkShutdown(); });
        QObject::connect(q, &ExtensionHost::extensionsChanged, q, [this] {
            refreshServiceRouting(true);
        }, Qt::DirectConnection);
        if (const auto mirror = settings.mirror()) {
            QObject::connect(mirror.get(), &SettingsMirror::changed, q, [this](const QString &key) {
                if (key.startsWith(ServiceRoutingTable::settingPrefix))
                    refreshServiceRouting(true);
            });
        }
        QObject::connect(q, &ExtensionHost::extensionsChanged, q, [this] {
            for (const auto &route : catalogueRoutes.keys()) advanceCatalogueRoute(route);
            if (!releases.records().isEmpty() && q->onlineReleaseChecks()) {
                for (const auto &[id, entry] : entries) {
                    if (!q->needsCompatibilityReleaseCheck(id, true) || !autoEnabled(id)) incompatibleChecked.remove(id);
                    else if (!incompatibleChecked.contains(id)) {
                        incompatibleChecked.insert(id);
                        pendingChecks.insert(id);
                    }
                }
                scheduleAutoUpdate();
            }
        }, Qt::QueuedConnection);
    }
    bool autoEnabled(const QString &id) const
    {
        return settings.setting(u"extensions/auto-update/"_s + id) == u"1";
    }
    bool mediaBusy(const Entry &entry) const
    {
        return !entry.mediaResolves.isEmpty() || !entry.leases.isEmpty() || !entry.readReservations.isEmpty()
            || (player && player->usesExtensionForPlayback(entry.manifest.status.id));
    }
    void scheduleAutoUpdate()
    {
        if (!releaseBusy && (!pendingChecks.isEmpty() || !pendingUpdates.isEmpty()) && !autoDispatch.isActive())
            autoDispatch.start(0);
    }
    void dispatchAutoUpdate()
    {
        if (releaseBusy || shuttingDown || !q->onlineReleaseChecks() || !initialized || !backlogsLoaded) return;
        QString id, operation;
        if (!pendingChecks.isEmpty()) {
            id = *pendingChecks.begin();
            pendingChecks.remove(id);
            operation = u"check"_s;
        } else {
            for (const auto &candidate : std::as_const(pendingUpdates)) {
                auto *entry = find(candidate);
                if (entry && !mediaBusy(*entry) && !entry->opening && !entry->updating && !entry->removing) {
                    id = candidate;
                    break;
                }
            }
            if (id.isEmpty()) return;
            pendingUpdates.remove(id);
            operation = u"automatic"_s;
        }
        if (!autoEnabled(id)) return scheduleAutoUpdate();
        q->releaseCommand(operation, {{"id", id}}, [this](const auto &) { scheduleAutoUpdate(); });
    }
    bool hasLocalManifestOnDisk(const QString &id) const
    {
        if (const auto it = entries.find(id); it != entries.end()) {
            const auto record = releases.records().value(id).toObject();
            const bool managed = !record.isEmpty() && it->second.manifest.path == releases.manifest(id, record);
            if (!managed && !it->second.manifest.path.isEmpty() && QFileInfo::exists(it->second.manifest.path))
                return true;
        }
        for (const auto &directory : paths.manifestDirs) {
            const QDir dir(directory);
            if (!dir.exists()) continue;
            if (QFileInfo::exists(dir.filePath(id + u".extension.json"_s))) return true;
            for (const auto &entry : dir.entryInfoList({u"*.extension.json"_s}, QDir::Files, QDir::Name)) {
                QFile file(entry.absoluteFilePath());
                if (!file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024) continue;
                const auto obj = QJsonDocument::fromJson(file.readAll()).object();
                if (obj.value(u"id"_s).toString() == id) return true;
            }
        }
        return false;
    }
    void resolveLaunchCompletion(const QString &id, bool ok, const QString &code)
    {
        if (auto cb = pendingLaunchCompletions.take(id)) cb(ok, code);
    }
    void finishLaunch(const QString &id)
    {
        auto record = releases.records().value(id).toObject();
        if (!record.contains("probation")) {
            if (auto *e = find(id)) e->checkingLaunch = false;
            resolveLaunchCompletion(id, true, {});
            return;
        }
        record.remove("probation");
        record.remove("migrate_from");
        record.remove("auto_reason");
        record.remove("review_digest");
        if (!releases.save(id, record)) {
            emit q->notice(u"Could not confirm the updated extension"_s, 12000);
            if (releases.records().value(id).toObject() != record) {
                if (auto *e = find(id)) e->checkingLaunch = false;
                resolveLaunchCompletion(id, false, u"confirmation_failed"_s);
                return;
            }
        }
        if (auto *e = find(id)) e->checkingLaunch = false;
        emit q->extensionsChanged();
        resolveLaunchCompletion(id, true, {});
    }
    void checkLaunch(const QString &id, const QDeadlineTimer &deadline)
    {
        auto *entry = find(id);
        if (!entry) {
            resolveLaunchCompletion(id, false, u"launch_failed"_s);
            return;
        }
        if (deadline.hasExpired()) return rollbackRelease(id, u"handshake_timeout"_s);
        entry->checkingLaunch = true;
        const auto directory = releases.records().value(id).toObject().value("directory");
        const auto remaining = std::max<qint64>(0, deadline.remainingTime());
        QTimer::singleShot(std::chrono::milliseconds(remaining), q, [this, id, directory] {
            auto *current = find(id);
            if (!shuttingDown && current && current->checkingLaunch
                && releases.records().value(id).toObject().value("directory") == directory)
                rollbackRelease(id, u"handshake_timeout"_s);
        });
        const auto *row = currentConnection(*entry);
        if (!start(*entry, row ? std::optional(row->status.ref) : std::nullopt)) {
            rollbackRelease(id, entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate
                ? u"compatibility_failed"_s : u"launch_failed"_s);
        } else if (entry->process && entry->process->ready()) {
            finishLaunch(id);
        } else {
            tick();
            scheduleWakes();
        }
    }
    void rollbackRelease(const QString &id, const QString &code)
    {
        auto *entry = find(id);
        auto record = releases.records().value(id).toObject();
        const auto probation = record.value("probation").toObject();
        if (!entry || (probation.isEmpty() && !record.contains("restore_approval"))) {
            resolveLaunchCompletion(id, false, code);
            return;
        }
        entry->checkingLaunch = false;
        entry->updating = true;
        entry->enabled = false;
        invalidateSecretBinding(*entry);
        invalidateCatalogue(*entry, u"extension_unavailable"_s);
        clearCheckedProvenance(*entry);
        invalidateSignIn(*entry);
        replaceProcess(*entry, u"Restoring the previous extension release"_s);
        clearBinding(*entry);
        const bool adoptRollback = probation.value("adopt_local").toBool()
            || record.value("restore_adopt_local").toBool();
        if (!probation.isEmpty()) {
            if (adoptRollback) {
                record.insert("failed_version", record.value("version"));
                record.insert("rollback_reason", code);
                record.insert("restore_approval", probation.value("approval"));
                record.insert("restore_from", record.value("approved_files"));
                record.insert("restore_adopt_local", true);
                record.remove("probation");
                record.remove("auto_reason");
                record.remove("review_digest");
                record.remove("migrate_from");
                if (!releases.save(id, record)) {
                    emit q->notice(u"Could not record failed extension adoption"_s, 12000);
                    if (releases.records().value(id).toObject() != record) {
                        entry->updating = false;
                        resolveLaunchCompletion(id, false, code);
                        return;
                    }
                }
            } else {
                auto previous = probation.value("record").toObject();
                previous.insert("previous", record.value("directory"));
                previous.insert("previous_digest", record.value("installed_digest"));
                previous.insert("highest", record.value("highest"));
                previous.insert("highest_digest", record.value("highest_digest"));
                previous.insert("failed_version", record.value("version"));
                previous.insert("rollback_reason", code);
                previous.insert("restore_approval", probation.value("approval"));
                previous.insert("restore_from", record.value("approved_files"));
                previous.remove("auto_reason");
                previous.remove("review_digest");
                previous.remove("migrate_from");
                if (!releases.save(id, previous)) {
                    emit q->notice(u"Could not reactivate the previous extension release"_s, 12000);
                    if (releases.records().value(id).toObject() != previous) {
                        entry->updating = false;
                        resolveLaunchCompletion(id, false, code);
                        return;
                    }
                }
                record = std::move(previous);
            }
        }
        const auto saved = record.value("restore_approval").toString();
        const auto approval = readApproval(saved);
        if (!adoptRollback) {
            auto previous = ExtensionManifestReader::read(releases.manifest(id, record));
            const bool incompatible = previous.status.state == ExtensionStatus::State::NeedsUpdate;
            const bool previousFilesOk = incompatible || releases.verifyManagedFiles(id, record);
            if ((!incompatible && (!previous.valid || previous.fingerprint != approval.fingerprint || !previousFilesOk))
                || approval.fingerprint != record.value("approved_files").toString().toLatin1()) {
                entry->updating = false;
                emit q->notice(u"Previous extension files do not match their approval"_s, 12000);
                resolveLaunchCompletion(id, false, code);
                return;
            }
            previous.status.outboxBacklog = entry->manifest.status.outboxBacklog;
            previous.status.oldestUnackedMs = entry->manifest.status.oldestUnackedMs;
            entry->manifest = std::move(previous);
        }
        auto restored = [this, id, saved, approval, record, adoptRollback, code](QString problem) mutable {
            auto *e = find(id);
            if (!e || !problem.isEmpty() || !settings.setSetting(approvalKey(id), saved)) {
                if (e) e->updating = false;
                emit q->notice(u"Could not restore the extension connection approval"_s, 12000);
                resolveLaunchCompletion(id, false, code);
                return;
            }
            e->approval = approval;
            if (adoptRollback) {
                e->enabled = false;
                e->manifest.status.granted.clear();
                e->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                e->manifest.status.message = u"Managed adoption rolled back ("_s + code + u")"_s;
            } else {
                e->enabled = approval.enabled && e->manifest.valid;
                e->manifest.status.granted = grantFor(e->manifest, approval);
                if (e->enabled) e->manifest.status.state = ExtensionStatus::State::Stopped;
            }
            e->updating = false;
            e->blocked = false;
            e->retryAt = 0;
            e->wakeFailed = false;
            e->crashes.clear();
            e->opening.reset();
            e->reopenRejected = false;
            e->allowAfterRemoval = false;
            record.remove("restore_approval");
            record.remove("restore_from");
            record.remove("restore_adopt_local");
            if (!releases.save(id, record)) {
                emit q->notice(u"Could not confirm extension rollback"_s, 12000);
                resolveLaunchCompletion(id, false, code);
                return;
            }
            if (!adoptRollback) {
                const auto *row = currentConnection(*e);
                if (e->enabled && row) start(*e, row->status.ref);
            }
            emit q->extensionsChanged();
            scheduleWakes();
            resolveLaunchCompletion(id, false, code);
        };
        const auto *row = currentConnection(*entry);
        if (!row || row->fingerprint == approval.fingerprint) {
            restored({});
            return;
        }
        if (row->fingerprint != record.value("restore_from").toString().toLatin1()) {
            entry->updating = false;
            emit q->notice(u"Saved connection does not match the failed release"_s, 12000);
            resolveLaunchCompletion(id, false, code);
            return;
        }
        ExtensionConnectionOperation op;
        op.kind = ExtensionConnectionOperation::Kind::MigrateFingerprint;
        op.extension = id;
        op.fingerprint = row->fingerprint;
        op.newFingerprint = approval.fingerprint;
        op.ref = row->status.ref;
        outbox.connections(std::move(op), [this, id, restored](auto rows, QString problem) mutable {
            if (problem.isEmpty()) {
                if (auto *e = find(id)) e->connections = std::move(rows);
            }
            restored(problem);
        });
    }
    void resumeReleaseApprovals()
    {
        // Activation records the exact old approval before account migration. A crash can
        // leave either side committed; the migrating update accepts either connection fingerprint.
        for (const auto &[id, entry] : entries) {
            const auto record = releases.records().value(id).toObject();
            if (record.contains("probation") || record.contains("restore_approval")) {
                rollbackRelease(id, u"launch_interrupted"_s);
                continue;
            }
            const auto previous = record.value("migrate_from").toString().toLatin1();
            if (previous.isEmpty() || !entry.approval.enabled || previous != entry.approval.fingerprint
                || !entry.manifest.valid || entry.manifest.fingerprint != record.value("approved_files").toString().toLatin1()
                || entry.manifest.path != releases.manifest(id, record)) continue;
            q->approveUpdate(id, {}, [this](bool ok, const QString &reason) {
                if (!ok) emit q->notice(reason, 12000);
            });
        }
    }
    void startReportStorage()
    {
        if (std::exchange(reportStorageStarted, true)) return;
        outbox.initialize([this](bool ok, QString problem) {
            initialized = ok;
            if (!ok) {
                failStartupStorage(problem);
            } else loadConnections();
        });
    }
    void loadConnections()
    {
        if (!initialized || checkingFingerprints || shuttingDown) return;
        outbox.connections({}, [this](QVector<ExtensionStoredConnection> rows, QString code) {
            if (!code.isEmpty()) {
                initialized = false;
                failStartupStorage(QStringLiteral("Extension connection storage could not be opened"));
                return;
            }
            storageHealthy = true;
            for (auto &row : rows) getOrRecordMissing(row.extension).connections.append(std::move(row));
            QMap<QString, QString> connectedPaths;
            for (const auto &[id, entry] : entries) {
                const auto *conn = currentConnection(entry);
                if (entry.manifest.valid && entry.manifest.fingerprint.isEmpty()
                    && conn && !conn->fingerprint.isEmpty() && !entry.manifest.path.isEmpty()) {
                    connectedPaths.insert(id, entry.manifest.path);
                }
            }
            if (!connectedPaths.isEmpty()) {
                ++approvalRunning;
                using Results = QMap<QString, ExtensionManifest>;
                auto *watch = new QFutureWatcher<Results>(q);
                QObject::connect(watch, &QFutureWatcher<Results>::finished, q, [this, watch] {
                    watch->deleteLater();
                    --approvalRunning;
                    if (shuttingDown) {
                        checkShutdown();
                        return;
                    }
                    auto results = watch->result();
                    for (auto [id, manifest] : results.asKeyValueRange()) {
                        auto *entry = find(id);
                        if (!entry || manifest.status.id != id) continue;
                        const auto backlog = entry->manifest.status.outboxBacklog;
                        const auto oldest = entry->manifest.status.oldestUnackedMs;
                        entry->manifest = std::move(manifest);
                        entry->manifest.status.outboxBacklog = backlog;
                        entry->manifest.status.oldestUnackedMs = oldest;
                        entry->manifest.status.granted = grantFor(entry->manifest, entry->approval);
                        const auto *conn = currentConnection(*entry);
                        if (entry->manifest.valid && !entry->manifest.fingerprint.isEmpty()
                            && conn && !conn->fingerprint.isEmpty() && conn->fingerprint != entry->manifest.fingerprint) {
                            entry->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                            entry->manifest.status.message =
                                u"Local extension files changed since approval. Approve changes to keep your saved account."_s;
                        }
                    }
                    emit q->extensionsChanged();
                });
                watch->setFuture(QtConcurrent::run([pathsById = std::move(connectedPaths)] {
                    Results results;
                    for (const auto &[id, path] : pathsById.asKeyValueRange())
                        results.insert(id, ExtensionManifestReader::read(path));
                    return results;
                }));
            }
            refresh();
            scheduleCredentialCleanup();
        });
    }

    void scheduleCredentialCleanup()
    {
        if (shuttingDown || !storageHealthy) return;
        if (cleanupRunning) { cleanupRequested = true; return; }
        credentialRetry.stop();
        for (const auto &[id, entry] : entries) {
            for (const auto &row : entry.connections) {
                if (row.legacyCredentials && entry.manifest.valid
                    && (entry.manifest.fingerprint == row.credentialFingerprint
                        || std::ranges::any_of(entry.manifest.secretSlots, [&](const QString &name) {
                            return !row.legacySlotNames.contains(name);
                        })))
                    cleanupQueue.append({id, row.status.ref, std::nullopt});
                if (row.status.retired)
                    for (const auto &slot : row.credentials) cleanupQueue.append({id, row.status.ref, slot});
            }
        }
        if (cleanupQueue.isEmpty()) return;
        cleanupFailures.clear();
        cleanupRunning = true;
        QTimer::singleShot(0, q, [this] { nextCredentialCleanup(); });
    }
    void nextCredentialCleanup()
    {
        if (shuttingDown) return;
        if (cleanupQueue.isEmpty()) {
            cleanupRunning = false;
            for (auto &[id, entry] : entries) {
                if (!entry.cleanupError.isEmpty() && !cleanupFailures.contains(id)) {
                    entry.cleanupError.clear();
                    emit q->extensionsChanged();
                }
            }
            if (std::exchange(cleanupRequested, false)) scheduleCredentialCleanup();
            return;
        }
        const auto item = cleanupQueue.takeFirst();
        const auto *entry = find(item.extension);
        const auto it = std::ranges::find_if(entry->connections, [&](const auto &row) {
            return row.status.ref == item.connection;
        });
        const auto next = [this] { QTimer::singleShot(0, q, [this] { nextCredentialCleanup(); }); };
        if (it == entry->connections.end() || (item.slot && (!it->status.retired || !it->credentials.contains(*item.slot)))) {
            next();
            return;
        }
        ExtensionConnectionOperation op;
        op.extension = item.extension;
        op.fingerprint = it->fingerprint;
        op.ref = it->status.ref;
        const auto failed = [this, id = item.extension](QString reason) {
            cleanupFailures.insert(id);
            find(id)->cleanupError = std::move(reason);
            credentialRetry.start();
            emit q->extensionsChanged();
        };
        const auto saved = [this, item, next, failed](auto rows, QString code) {
            if (code.isEmpty()) {
                find(item.extension)->connections = std::move(rows);
                if (!item.slot) cleanupRequested = true;
                emit q->extensionsChanged();
            } else failed(QStringLiteral("Credential cleanup could not be recorded"));
            next();
        };
        if (!item.slot) {
            op.kind = ExtensionConnectionOperation::Kind::IndexLegacyCredentials;
            op.completeLegacyIndex = entry->manifest.fingerprint == it->credentialFingerprint;
            for (const auto &name : entry->manifest.secretSlots) {
                if (it->legacySlotNames.contains(name)) continue;
                for (const auto backend : {ExtensionSecretBackend::SessionMemory, ExtensionSecretBackend::Passphrase,
                                           ExtensionSecretBackend::Keyring})
                    op.credentials.append({it->credentialFingerprint, name, backend});
            }
            outbox.connections(std::move(op), saved);
            return;
        }
        const auto &slot = *item.slot;
        op.kind = ExtensionConnectionOperation::Kind::ForgetCredential;
        op.credentials.append(slot);
        secrets.discard(item.extension, slot.fingerprint, item.connection.id, slot.name, slot.backend,
            [this, op = std::move(op), saved, next, failed, backend = slot.backend](ExtensionSecrets::Result result, QByteArrayView) mutable {
                if (result == ExtensionSecrets::Result::Ok || result == ExtensionSecrets::Result::Missing)
                    outbox.connections(std::move(op), saved);
                else {
                    failed(QStringLiteral("Credential deletion pending in %1%2").arg(extensionSecretBackendName(backend),
                        result == ExtensionSecrets::Result::Locked ? QStringLiteral(" (locked)") : QString{}));
                    next();
                }
            });
    }
    void failStartupStorage(const QString &problem)
    {
        if (checkingFingerprints) {
            startupStorageError = problem;
            return;
        }
        connectionStorage = ServiceRoutingTable::ConnectionStorage::Unavailable;
        storageFailure(problem);
    }
    void verifyApprovals()
    {
        if (approvedPaths.isEmpty()) return;
        StartupTiming::mark("approval_checks_scheduled");
        ++approvalRunning;
        using Results = QMap<QString, ExtensionManifest>;
        auto *watch = new QFutureWatcher<Results>(q);
        QObject::connect(watch, &QFutureWatcher<Results>::finished, q, [this, watch] {
            watch->deleteLater();
            --approvalRunning;
            if (shuttingDown) {
                checkShutdown();
                return;
            }
            auto results = watch->result();
            for (auto [id, manifest] : results.asKeyValueRange()) {
                auto &entry = entries.at(id);
                if (manifest.status.id != id) {
                    entry.manifest.valid = false;
                    entry.manifest.status.state = ExtensionStatus::State::Refused;
                    entry.manifest.status.lastError = entry.manifest.status.message =
                        QStringLiteral("Extension identifier changed during discovery");
                    continue;
                }
                entry.manifest = std::move(manifest);
                if (entry.manifest.valid && entry.approval.fingerprint == entry.manifest.fingerprint
                    && entry.approval.requested.isEmpty()) {
                    auto enriched = entry.approval;
                    enriched.requested = requestedCapabilities(entry.manifest.status);
                    enriched.version = entry.manifest.status.version;
                    if (enriched.legacy) enriched.capabilities = entry.manifest.status.capabilities;
                    enriched.legacy = false;
                    if (saveApproval(settings, id, enriched)) entry.approval = std::move(enriched);
                }
                entry.enabled = entry.approval.enabled && entry.manifest.valid;
                auto &status = entry.manifest.status;
                status.granted = grantFor(entry.manifest, entry.approval);
                const auto release = releases.records().value(id).toObject();
                const bool managedTampered = !release.isEmpty() && entry.manifest.valid
                    && entry.manifest.path == releases.manifest(id, release)
                    && !release.contains("probation") && !release.contains("restore_approval")
                    && !releases.verifyManagedFiles(id, release);
                if (managedTampered) {
                    status.granted.clear();
                    status.state = ExtensionStatus::State::NeedsApproval;
                    status.message = u"Managed files changed. Install a verified release again."_s;
                } else if (entry.enabled) {
                    status.state = entry.approval.fingerprint == entry.manifest.fingerprint
                        ? ExtensionStatus::State::Stopped : ExtensionStatus::State::NeedsApproval;
                }
            }
            checkingFingerprints = false;
            if (!startupStorageError.isEmpty())
                return failStartupStorage(std::exchange(startupStorageError, {}));
            emit q->extensionsChanged();
            loadConnections();
        });
        watch->setFuture(QtConcurrent::run([pathsById = std::exchange(approvedPaths, {})] {
            Results results;
            for (const auto &[id, path] : pathsById.asKeyValueRange())
                results.insert(id, ExtensionManifestReader::read(path));
            return results;
        }));
    }
    Entry *find(const QString &id)
    {
        const auto it = entries.find(id);
        return it == entries.end() ? nullptr : &it->second;
    }
    std::shared_ptr<const ServiceRoutingTable> buildRoutingTable() const
    {
        QVector<ExtensionRouteEntry> rows;
        rows.reserve(static_cast<qsizetype>(entries.size()));
        QSet<QString> allServices;
        for (const auto &[id, entry] : entries) {
            const auto &status = entry.manifest.status;
            ExtensionRouteEntry row;
            row.id = status.id;
            row.name = status.name;
            row.valid = entry.manifest.valid;
            row.enabled = entry.enabled && entry.manifest.valid && !entry.manifest.fingerprint.isEmpty()
                && entry.approval.fingerprint == entry.manifest.fingerprint;
            row.declaresMediaResolve = status.capabilities.contains(QStringLiteral("media.resolve"))
                || status.availableOptional.contains(QStringLiteral("media.resolve"));
            row.grantedMediaResolve = row.enabled && status.granted.contains(QStringLiteral("media.resolve"));
            row.declaresConnections = status.capabilities.contains(u"connections"_s)
                || status.optionalCapabilities.contains(u"connections"_s)
                || entry.approval.capabilities.contains(u"connections"_s);
            row.usesConnections = row.enabled && status.granted.contains(QStringLiteral("connections"));
            row.reportsPlayback = row.enabled && reportable(&entry);
            const auto mediaReadiness = explicitCapabilityReadiness(entry, QStringLiteral("media.resolve"));
            row.accountAuthExpired = !entry.accountErrors.isEmpty()
                || (mediaReadiness && mediaReadiness->state == ExtensionReadiness::State::NeedsSignIn);
            row.services = status.services;
            row.serviceItems = status.serviceItems;
            const ExtensionStoredConnection *activeConn = nullptr;
            if (row.enabled && connectionStorage == ServiceRoutingTable::ConnectionStorage::Loaded && !entry.removing) {
                if (entry.binding && !entry.binding->id.isEmpty()) {
                    row.activeConnectionId = entry.binding->id;
                    for (const auto &conn : entry.connections) {
                        if (conn.status.ref.id == entry.binding->id) {
                            activeConn = &conn;
                            break;
                        }
                    }
                } else if (!entry.reopenRejected) {
                    if (const auto *conn = currentConnection(entry);
                        conn && conn->fingerprint == entry.manifest.fingerprint && !conn->status.ref.id.isEmpty()) {
                        row.activeConnectionId = conn->status.ref.id;
                        activeConn = conn;
                    }
                }
            }
            for (const auto &conn : entry.connections) {
                if (!conn.status.ref.id.isEmpty() && !conn.accountHash.isEmpty()) {
                    const QString accountHex = QString::fromLatin1(conn.accountHash.toHex());
                    row.accountPinsByConnection.insert(conn.status.ref.id, accountHex);
                    if (!conn.removed) row.connectedAccountIds.append(accountHex);
                }
            }
            std::ranges::sort(row.connectedAccountIds);
            row.connectedAccountIds.erase(std::ranges::unique(row.connectedAccountIds).begin(),
                                          row.connectedAccountIds.end());
            if (activeConn && !activeConn->accountHash.isEmpty()) {
                row.activeAccountId = QString::fromLatin1(activeConn->accountHash.toHex());
                QStringList accountConnIds;
                for (const auto &conn : entry.connections) {
                    if (!conn.status.ref.id.isEmpty() && conn.accountHash == activeConn->accountHash)
                        accountConnIds.append(conn.status.ref.id);
                }
                std::ranges::sort(accountConnIds);
                accountConnIds.erase(std::ranges::unique(accountConnIds).begin(), accountConnIds.end());
                row.activeAccountConnectionIds = std::move(accountConnIds);
            }
            for (const QString &svc : row.services) allServices.insert(svc);
            rows.append(std::move(row));
        }
        QHash<QString, QString> preferred;
        if (const auto mirror = settings.mirror()) {
            for (const QString &key : mirror->settingKeys(ServiceRoutingTable::settingPrefix)) {
                const QString svc = key.mid(ServiceRoutingTable::settingPrefix.size());
                const QString val = settings.setting(key).trimmed();
                if (!svc.isEmpty() && !val.isEmpty()) preferred.insert(svc, val);
            }
        } else {
            for (const QString &svc : allServices) {
                const QString val = settings.setting(ServiceRoutingTable::settingPrefix + svc).trimmed();
                if (!val.isEmpty()) preferred.insert(svc, val);
            }
        }
        return ServiceRoutingTable::build(std::move(rows), std::move(preferred), connectionStorage, checkingFingerprints);
    }
    void refreshServiceRouting(bool notify)
    {
        auto next = buildRoutingTable();
        if (!routingTable || *next != *routingTable) {
            routingTable = std::move(next);
            if (notify) emit q->serviceRoutingChanged(routingTable);
        }
    }
    Entry &getOrRecordMissing(const QString &id)
    {
        if (auto *entry = find(id)) return *entry;
        Entry missing;
        missing.manifest.status.id = missing.manifest.status.name = id;
        missing.manifest.status.state = ExtensionStatus::State::Refused;
        missing.manifest.status.message = QStringLiteral("Extension is uninstalled; its local records are retained");
        return entries.emplace(id, std::move(missing)).first->second;
    }
    static const ExtensionStoredConnection *currentConnection(const Entry &entry)
    {
        for (const auto &row : entry.connections) if (!row.status.retired) return &row;
        return nullptr;
    }
    static bool live(const Entry &entry, quint64 generation)
    {
        return entry.enabled && entry.generation == generation && entry.process && entry.process->ready();
    }
    bool signInSlotAvailable() const
    {
        return std::ranges::count_if(entries, [](const auto &pair) {
            return pair.second.signIn && pair.second.signIn->active();
        }) < maxConcurrentSignIns;
    }
    bool signInAvailable(const Entry &entry) const
    {
        const auto &status = entry.manifest.status;
        if (!backlogsLoaded || shuttingDown || !live(entry, entry.generation) || entry.blocked || !entry.binding
            || entry.opening || entry.removing || !status.granted.contains(ExtensionSignIn::capability)) return false;
        const ExtensionReadiness *global = nullptr;
        for (const auto &readiness : status.readiness) {
            if (readiness.capability != ExtensionSignIn::capability) continue;
            if (readiness.connection == entry.binding) return readiness.state != ExtensionReadiness::State::Unavailable;
            if (!readiness.connection) global = &readiness;
        }
        return !global || global->state != ExtensionReadiness::State::Unavailable;
    }
    static void invalidateSignIn(Entry &entry, bool deliver = true)
    {
        if (entry.signIn) entry.signIn->end(ExtensionSignIn::State::Invalidated, deliver);
    }
    ExtensionAuth *ownedSignIn(const QString &id, const QString &owner)
    {
        auto *entry = find(id);
        return entry && entry->signIn && entry->signIn->ownedBy(owner) ? entry->signIn : nullptr;
    }
    static void invalidateSecretBinding(Entry &entry)
    {
        if (entry.secretBinding) *entry.secretBinding = false;
        entry.secretBinding.reset();
    }
    qint64 monotonicNow() const
    {
        if (timing.monotonicClock) return timing.monotonicClock();
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    static void clearLibraryCursors(Entry &entry)
    {
        if (entry.libraryRead) entry.libraryRead->cancel();
        entry.libraryCursors.clear();
        entry.libraryCursorOrder.clear();
    }
    void failPendingScoped(Entry &entry, const QString &code, const QString &message)
    {
        if (entry.pendingScoped.isEmpty()) return;
        auto queued = std::exchange(entry.pendingScoped, {});
        for (auto &req : queued) {
            requests.remove(req.id);
            QTimer::singleShot(0, q, [id = req.id, code, message, done = std::move(req.done)]() mutable {
                if (done) done({id, 0, Async::Status::Failed, {}, {code, message}});
            });
        }
        syncMaintenanceTimer();
    }
    void replaceProcess(Entry &entry, const QString &failMessage)
    {
        failPendingScoped(entry, QStringLiteral("extension_unavailable"), failMessage);
        failPendingTrackThumbs(entry.manifest.status.id);
        entry.artworkRoot.reset();
        entry.speculativeResolves.clear();
        entry.deliveredSettings.reset();
        if (entry.process) {
            ++entry.generation;
            entry.process->stop();
            entry.process->deleteLater();
            entry.process = nullptr;
        }
    }
    QJsonObject effectiveSettingsFor(const Entry &entry) const
    {
        if (entry.manifest.status.settings.isEmpty()) return {};
        const QJsonObject stored = ExtensionSettings::loadStoredValues(settingsRoot, entry.manifest.status.id);
        return ExtensionSettings::effectiveValues(entry.manifest.status.settings, stored);
    }
    bool restartRequiredFor(const Entry &entry, const QJsonObject &effective) const
    {
        return entry.process && entry.process->running() && !entry.process->stopping()
            && entry.deliveredSettings.has_value() && *entry.deliveredSettings != effective;
    }
    void flushPendingScoped(Entry &entry)
    {
        if (entry.pendingScoped.isEmpty() || !entry.binding || !entry.process || !entry.process->ready()) return;
        auto queued = std::exchange(entry.pendingScoped, {});
        const auto context = entry.binding->toJson();
        const qint64 scopedNowMs = monotonicNow();
        const qint64 wallNowMs = now();
        for (auto &req : queued) {
            if (req.generation != entry.generation || req.connection.id != entry.binding->id) {
                requests.remove(req.id);
                QTimer::singleShot(0, q, [id = req.id, done = std::move(req.done)]() mutable {
                    if (done) done({id, 0, Async::Status::Failed, {},
                                    {QStringLiteral("stale_connection"), QStringLiteral("Extension connection changed")}});
                });
                continue;
            }
            const qint64 remaining = req.deadlineMs - scopedNowMs;
            if (remaining <= 0) {
                requests.remove(req.id);
                QTimer::singleShot(0, q, [id = req.id, done = std::move(req.done)]() mutable {
                    if (done) done({id, 0, Async::Status::Failed, {},
                                    {QStringLiteral("timeout"), QStringLiteral("Extension connection did not open in time")}});
                });
                continue;
            }
            for (auto it = context.begin(); it != context.end(); ++it) req.params.insert(it.key(), it.value());
            entry.idleSince = wallNowMs;
            const auto reqId = req.id;
            const int timeoutMs = static_cast<int>(std::min<qint64>(remaining, std::numeric_limits<int>::max()));
            entry.process->request(reqId, req.method, req.params, timeoutMs,
                [this, reqId, done = std::move(req.done)](auto result) mutable {
                    requests.remove(reqId);
                    if (done) done(std::move(result));
                }, req.timingAttempt);
        }
        syncMaintenanceTimer();
    }
    static bool reportable(const Entry *entry)
    {
        return entry && (entry->manifest.status.capabilities.contains(u"playback.report"_s)
            || (!entry->manifest.fingerprint.isEmpty() && entry->approval.fingerprint == entry->manifest.fingerprint
                && entry->approval.capabilities.contains(u"playback.report"_s)));
    }
    bool canAdmitReportablePlayback(const QString &extensionId, QString *errorOut = nullptr) const
    {
        const auto it = entries.find(extensionId);
        if (it == entries.end() || !reportable(&it->second)) return true;
        if (!storageHealthy || !initialized || outboxClosed || shuttingDown) {
            if (errorOut) *errorOut = QStringLiteral("Extension report storage is unavailable");
            return false;
        }
        return true;
    }
    void appendReport(const PlaybackSessionEvent &event, MediaResolver::AdmissionDone done)
    {
        const auto ref = MediaRef::fromUri(event.trackPath);
        auto *entry = ref ? find(ref->extensionId) : nullptr;
        if (!reportable(entry)) {
            if (done) done(true, {});
            return;
        }
        QString problem;
        if (!initialized || outboxClosing || (done && !canAdmitReportablePlayback(ref->extensionId, &problem))) {
            if (done) done(false, std::move(problem));
            return;
        }
        auto data = event.toJson();
        data.insert(u"item"_s, ref->item);
        data.remove(u"track_path"_s);
        data.remove(u"media_uri"_s);
        if (data.contains(u"error"_s)) data.insert(u"error"_s, sanitizeReportErrorCode(event.error));
        if (QJsonDocument(event.reportContext).toJson(QJsonDocument::Compact).size() > 4096
            || !validReportContextValue(event.reportContext)) {
            problem = u"Extension report context is invalid or exceeds its limit"_s;
            storageFailure(problem);
            if (done) done(false, std::move(problem));
            return;
        }
        if (!done) {
            entry->pendingReportAppends.append({std::move(data)});
            if (!shuttingDown) entry->shutdownReportAppendFailed = false;
            syncMaintenanceTimer();
            if (!entry->reportAppendInFlight
                && (!entry->reportAppendRetrying || monotonicNow() >= entry->nextReportAppendRetryMs)) {
                dispatchNextReportAppend(ref->extensionId);
            }
            return;
        }
        ++entry->pendingWrites;
        // A failed prospective start has no played event to preserve. The ordinary
        // end-of-stream start still needs its own successful outbox commit.
        outbox.append(ref->extensionId, data,
            [this, id = ref->extensionId, prospective = event.prospectiveStart && bool(done),
             done = std::move(done)](bool ok, QString appendError) mutable {
                auto *current = find(id);
                if (current) --current->pendingWrites;
                if (ok) {
                    if (current) {
                        ++current->manifest.status.outboxBacklog;
                        if (current->manifest.status.oldestUnackedMs == 0)
                            current->manifest.status.oldestUnackedMs = now();
                        syncMaintenanceTimer();
                    }
                    if (!shuttingDown) refresh();
                    // Only the committed, classified backlog may wake a sleeping helper.
                    if (current && (shutdownDraining || !shuttingDown)) deliver(id);
                } else if (!prospective) {
                    storageFailure(appendError);
                }
                if (shuttingDown) checkShutdown();
                if (done) {
                    if (ok && (!storageHealthy || shuttingDown)) {
                        // The start committed but the admission was superseded.
                        // Its terminal report still belongs in the local outbox.
                        done(true, u"Extension report storage is unavailable"_s);
                    } else {
                        done(ok, std::move(appendError));
                    }
                }
            });
    }
    void dispatchNextReportAppend(const QString &id)
    {
        auto *entry = find(id);
        if (!entry || !initialized || outboxClosing || outboxClosed
            || entry->reportAppendInFlight || entry->pendingReportAppends.isEmpty())
            return;
        if (shuttingDown && entry->shutdownReportAppendFailed)
            return;
        entry->reportAppendInFlight = true;
        const QJsonObject data = entry->pendingReportAppends.front().data;
        outbox.append(id, data, [this, id](bool ok, QString appendError) mutable {
            auto *current = find(id);
            if (!current) {
                if (shuttingDown) checkShutdown();
                return;
            }
            current->reportAppendInFlight = false;
            if (ok) {
                if (!current->pendingReportAppends.isEmpty())
                    current->pendingReportAppends.removeFirst();
                const bool wasRetrying = current->reportAppendRetrying;
                current->reportAppendFailures = 0;
                current->nextReportAppendRetryMs = 0;
                ++current->manifest.status.outboxBacklog;
                if (current->manifest.status.oldestUnackedMs == 0)
                    current->manifest.status.oldestUnackedMs = now();
                if (!current->pendingReportAppends.isEmpty()) {
                    dispatchNextReportAppend(id);
                    if (!shuttingDown && storageHealthy) {
                        refresh();
                        deliver(id);
                    }
                } else {
                    current->reportAppendRetrying = false;
                    if (wasRetrying && !storageHealthy) {
                        recoverStorageHealth();
                    } else {
                        if (!shuttingDown) refresh();
                        if (shutdownDraining || !shuttingDown) deliver(id);
                    }
                }
                syncMaintenanceTimer();
            } else {
                const bool firstFailure = !current->reportAppendRetrying;
                current->reportAppendRetrying = true;
                ++current->reportAppendFailures;
                const qint64 baseMs = std::max<qint64>(1, timing.maintenanceMs);
                const int shift = std::min(current->reportAppendFailures - 1, 4);
                const qint64 delayMs = std::min<qint64>(baseMs << shift, std::max<qint64>(baseMs, 15000));
                current->nextReportAppendRetryMs = monotonicNow() + delayMs;
                if (shuttingDown) {
                    current->shutdownReportAppendFailed = true;
                    shutdownStorageClean = false;
                }
                if (storageHealthy || firstFailure || storageError != appendError)
                    storageFailure(appendError);
                syncMaintenanceTimer();
            }
            if (shuttingDown) checkShutdown();
        });
    }
    void recoverStorageHealth()
    {
        if (!initialized || outboxClosing || outboxClosed || storageHealthy) return;
        if (shuttingDown && !shutdownDraining) return;
        if (std::ranges::any_of(entries, [](const auto &kv) { return kv.second.reportAppendRetrying; })) return;
        const QString previousError = std::exchange(storageError, {});
        if (error == previousError) error.clear();
        for (auto &[id, entry] : entries) {
            if (entry.manifest.status.lastError == previousError)
                entry.manifest.status.lastError.clear();
        }
        storageHealthy = true;
        if (!shuttingDown) {
            emit q->extensionsChanged();
            refresh();
            scheduleCredentialCleanup();
        }
        for (auto &[id, entry] : entries) {
            if (entry.ackWanted > entry.lastAck && !entry.ackWriting
                && entry.process && entry.process->ready()) {
                writeAck(id, entry.generation);
            } else if (shutdownDraining || !shuttingDown) {
                deliver(id);
            }
        }
    }
    bool registerLease(const MediaLease &lease)
    {
        if (shuttingDown || lease.extensionId.isEmpty() || lease.leaseId.isEmpty()) return false;
        auto *entry = find(lease.extensionId);
        if (!entry || !live(*entry, lease.processGeneration) || entry->removing || entry->opening) return false;
        if (entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
            if (!entry->binding || entry->binding->id != lease.connectionId
                || entry->binding->generation != lease.connectionGeneration)
                return false;
        }
        const auto existing = entry->leases.constFind(lease.leaseId);
        if (existing != entry->leases.cend()) {
            if (existing->processGeneration == lease.processGeneration
                && (existing->occurrenceId != lease.occurrenceId
                    || existing->connectionId != lease.connectionId
                    || existing->connectionGeneration != lease.connectionGeneration))
                return false;
        } else if (lease.speculative
                   && entry->leases.size() + std::ranges::count(entry->pendingLeaseResolves, lease.connectionId)
                       >= entry->manifest.status.streamingCapacity.peakLiveLeases) {
            return false;
        }
        entry->leases.insert(lease.leaseId, lease);
        entry->idleSince = now();
        syncMaintenanceTimer();
        return true;
    }
    std::optional<quint64> beginRead(const PlayableSource &source, bool speculative)
    {
        auto *entry = find(source.extensionId);
        if (!entry || !live(*entry, source.processGeneration) || entry->removing) return std::nullopt;
        if (speculative) {
            const auto &cap = entry->manifest.status.streamingCapacity;
            if (entry->readCount(source.connectionId) >= cap.concurrentReads) return std::nullopt;
            if (source.lease.valid() && !entry->leases.contains(source.lease.leaseId)) return std::nullopt;
            if (entry->readCount(source.connectionId, true) >= cap.concurrentReads - 1)
                return std::nullopt;
        }
        const auto token = ++nextRequest;
        entry->readReservations.insert(token, {source.connectionId, source.queueOccurrenceId,
            source.lease.leaseId, source.processGeneration, speculative});
        return token;
    }
    void endRead(const QString &extensionId, quint64 reservation)
    {
        if (auto *entry = find(extensionId)) entry->readReservations.remove(reservation);
        scheduleAutoUpdate();
    }
    void sendLeaseRelease(Entry &entry, const MediaLease &lease)
    {
        if (!entry.process || !entry.process->ready() || !entry.manifest.status.granted.contains(QStringLiteral("lease")))
            return;
        if (entry.generation != lease.processGeneration) return;
        QJsonObject params{
            {QStringLiteral("lease"), lease.leaseId},
            {QStringLiteral("occurrence"), lease.occurrenceId},
        };
        if (!lease.connectionId.isEmpty() && lease.connectionGeneration > 0) {
            params.insert(QStringLiteral("connection"), lease.connectionId);
            params.insert(QStringLiteral("generation"), lease.connectionGeneration);
        } else if (entry.binding) {
            const auto ctx = entry.binding->toJson();
            for (auto it = ctx.begin(); it != ctx.end(); ++it) params.insert(it.key(), it.value());
        }
        const auto reqId = ++nextRequest;
        entry.process->request(reqId, QStringLiteral("lease.release"), params, 2000, [](Async::Result<QJsonObject>) {}, 0, lease.speculative);
    }
    void releaseLease(const MediaLease &lease)
    {
        if (lease.extensionId.isEmpty() || lease.leaseId.isEmpty()) return;
        auto *entry = find(lease.extensionId);
        if (!entry) return;
        const bool scopedConnections = entry->manifest.status.granted.contains(QStringLiteral("connections"));
        const auto it = entry->leases.find(lease.leaseId);
        if (it != entry->leases.end() && it->processGeneration == lease.processGeneration) {
            if (it->occurrenceId != lease.occurrenceId) return;
            if (scopedConnections
                && (it->connectionId != lease.connectionId || it->connectionGeneration != lease.connectionGeneration))
                return;
            entry->leases.erase(it);
            scheduleAutoUpdate();
        }
        if (!entry->enabled && !shuttingDown) return;
        if (scopedConnections) {
            if (!entry->binding || entry->binding->id != lease.connectionId
                || entry->binding->generation != lease.connectionGeneration)
                return;
        }
        if (entry->generation == lease.processGeneration && entry->process && entry->process->ready()) {
            sendLeaseRelease(*entry, lease);
            entry->idleSince = now();
        }
        syncMaintenanceTimer();
    }
    Async::RequestId checkLease(const MediaLease &lease, MediaResolver::CheckDone done)
    {
        const auto reqId = ++nextRequest;
        const auto failCheck = [this, reqId, &done](QString code) {
            QTimer::singleShot(0, q, [reqId, code = std::move(code), cb = std::move(done)]() mutable {
                if (cb) cb({reqId, 0, Async::Status::Failed, {},
                            {std::move(code), QStringLiteral("Extension playback lease is unavailable")}});
            });
            return reqId;
        };
        auto *entry = find(lease.extensionId);
        if (shuttingDown || !entry || !live(*entry, lease.processGeneration) || entry->removing || entry->opening
            || !entry->manifest.status.granted.contains(QStringLiteral("lease"))) {
            return failCheck(QStringLiteral("lease_unavailable"));
        }
        const auto held = entry->leases.constFind(lease.leaseId);
        if (held == entry->leases.cend() || held->processGeneration != lease.processGeneration
            || held->occurrenceId != lease.occurrenceId) {
            return failCheck(QStringLiteral("lease_unavailable"));
        }
        if (entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
            if (!entry->binding || entry->binding->id != lease.connectionId
                || entry->binding->generation != lease.connectionGeneration)
                return failCheck(QStringLiteral("stale_connection"));
        }
        QJsonObject params{
            {QStringLiteral("lease"), lease.leaseId},
            {QStringLiteral("occurrence"), lease.occurrenceId},
        };
        if (entry->binding) {
            const auto ctx = entry->binding->toJson();
            for (auto it = ctx.begin(); it != ctx.end(); ++it) params.insert(it.key(), it.value());
        }
        requests.insert(reqId, lease.extensionId);
        entry->idleSince = now();
        const QString extId = lease.extensionId;
        const QString leaseId = lease.leaseId;
        const quint64 generation = lease.processGeneration;
        entry->process->request(reqId, QStringLiteral("lease.check"), params, 4000,
            [this, reqId, extId, leaseId, generation, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
                requests.remove(reqId);
                auto *current = find(extId);
                if (!reply.ok()) {
                    if (current && current->generation == generation) current->leases.remove(leaseId);
                    if (done) done({reqId, 0, Async::Status::Failed, {},
                                    {reply.error.code.isEmpty() ? QStringLiteral("lease_unavailable") : reply.error.code,
                                     QStringLiteral("Extension playback lease is unavailable")}});
                    return;
                }
                qint64 expiresAtMs = 0;
                const bool validExpiry = extensionPositiveInteger(reply.value->value(QStringLiteral("expires_at_ms")), expiresAtMs)
                    && expiresAtMs > now() + 30000;
                if (!current || !live(*current, generation) || !current->leases.contains(leaseId) || !validExpiry) {
                    if (current && current->generation == generation) current->leases.remove(leaseId);
                    if (done) done({reqId, 0, Async::Status::Failed, {},
                                    {QStringLiteral("lease_unavailable"),
                                     QStringLiteral("Extension playback lease is unavailable")}});
                    return;
                }
                current->leases[leaseId].expiresAtMs = expiresAtMs;
                current->idleSince = now();
                if (done) done({reqId, 0, Async::Status::Ok, LeaseCheckResult{expiresAtMs}, {}});
            });
        return reqId;
    }
    void invalidateLeases(Entry &entry, const QString &leaseId, const QString &reason,
                          const QString &connectionId = {})
    {
        const QString id = entry.manifest.status.id;
        if (leaseId.isEmpty()) {
            const bool hadLeases = !entry.leases.isEmpty();
            entry.leases.clear();
            if (hadLeases || reason == QStringLiteral("extension_disabled")
                || reason == QStringLiteral("signed_out")
                || reason == QStringLiteral("connection_removed")
                || reason == QStringLiteral("connection_replaced")
                || reason == QStringLiteral("extension_exited")) {
                mediaResolver.notifyLeaseInvalidated(id, connectionId, {}, reason);
            }
            return;
        }
        entry.leases.remove(leaseId);
        mediaResolver.notifyLeaseInvalidated(id, connectionId, leaseId, reason);
    }
    static void resetDelivery(Entry &entry)
    {
        ++entry.deliveryEpoch;
        for (auto seq : entry.delivered.keys()) entry.retiredDelivery.insert(seq);
        entry.retiredDelivery.unite(entry.acknowledgedDelivered);
        while (entry.retiredDelivery.size() > 512)
            entry.retiredDelivery.erase(std::min_element(entry.retiredDelivery.begin(), entry.retiredDelivery.end()));
        entry.delivered.clear();
        entry.acknowledgedDelivered.clear();
        entry.lastSent = entry.lastAck = entry.ackWanted = 0;
        entry.fetching = entry.ackWriting = false;
    }
    static void retireReportGroup(Entry &entry, const ExtensionReportGroup &group, bool retry)
    {
        // Keep the other destination's outstanding receipts in the cumulative
        // acknowledgement window. A retry revisits only the selected sequences.
        for (auto it = entry.delivered.begin(); it != entry.delivered.end();) {
            if (it.value() == group.connection && it.key() <= group.lastSequence) {
                entry.retiredDelivery.insert(it.key());
                if (retry) entry.lastSent = std::min(entry.lastSent, it.key() - 1);
                it = entry.delivered.erase(it);
            } else ++it;
        }
        while (entry.retiredDelivery.size() > 512)
            entry.retiredDelivery.erase(std::min_element(entry.retiredDelivery.begin(), entry.retiredDelivery.end()));
    }
    void clearBinding(Entry &entry, const QString &leaseReason = QStringLiteral("connection_replaced"))
    {
        const bool hadBinding = entry.binding.has_value();
        const QString previousConnectionId = entry.binding ? entry.binding->id : QString{};
        invalidateCatalogue(entry, u"stale_connection"_s);
        invalidateSignIn(entry, false);
        invalidateSecretBinding(entry);
        clearLibraryCursors(entry);
        resetDelivery(entry);
        entry.binding.reset();
        entry.accountLabel.clear();
        entry.accountHandle.clear();
        entry.activeWork = 0;
        entry.manifest.status.readiness.erase(
            std::remove_if(entry.manifest.status.readiness.begin(), entry.manifest.status.readiness.end(),
                [](const auto &status) { return status.connection.has_value(); }),
            entry.manifest.status.readiness.end());
        if (hadBinding || !entry.leases.isEmpty()) {
            const bool extensionWide = leaseReason == QStringLiteral("extension_disabled")
                || leaseReason == QStringLiteral("extension_exited");
            invalidateLeases(entry, {}, leaseReason, extensionWide ? QString{} : previousConnectionId);
        }
    }
    void invalidateBinding(Entry &entry, const QString &leaseReason = QStringLiteral("connection_replaced"))
    {
        const auto previous = entry.binding;
        clearBinding(entry, leaseReason);
        if (previous && entry.process) entry.process->retireConnection(*previous);
    }
    bool currentSecretBinding(const Entry &entry, quint64 generation, const ExtensionConnectionRef &ref) const
    {
        const auto *row = currentConnection(entry);
        return !shuttingDown && live(entry, generation) && !entry.opening && !entry.removing && !entry.updating && !entry.blocked
            && entry.binding == ref && row && row->status.ref == ref && row->fingerprint == entry.approval.fingerprint
            && entry.approval.enabled && entry.approval.fingerprint == entry.manifest.fingerprint
            && entry.manifest.status.granted.contains(ExtensionSecrets::capability);
    }
    void recordCredentials(const ExtensionStoredConnection &row, const QStringList &names,
                           ExtensionSecretBackend backend, std::function<void(bool)> done)
    {
        ExtensionConnectionOperation op;
        op.kind = ExtensionConnectionOperation::Kind::RegisterCredentials;
        op.extension = row.extension;
        op.fingerprint = row.fingerprint;
        op.ref = row.status.ref;
        for (const auto &name : names) {
            ExtensionCredentialSlot slot{row.credentialFingerprint, name, backend};
            if (!row.credentials.contains(slot)) op.credentials.append(slot);
        }
        if (op.credentials.isEmpty()) { done(true); return; }
        outbox.connections(std::move(op), [this, id = row.extension, done = std::move(done)](auto rows, QString code) {
            if (code.isEmpty()) find(id)->connections = std::move(rows);
            done(code.isEmpty());
        });
    }

    void requestSecret(Entry &entry, quint64 generation, ExtensionSecrets::Operation operation,
                       const QJsonObject &params, const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                       ExtensionProcess::IncomingReply reply)
    {
        if (!entry.manifest.status.granted.contains(ExtensionSecrets::capability)) {
            reply({}, QStringLiteral("capability_denied"));
            return;
        }
        const auto ref = ExtensionConnectionRef::read(params);
        if (!ref || !currentSecretBinding(entry, generation, *ref)) {
            reply({}, QStringLiteral("stale_connection"));
            return;
        }
        const auto slot = params.value(QStringLiteral("slot")).toString();
        const bool put = operation == ExtensionSecrets::Operation::Put;
        if (params.size() != (put ? 4 : 3) || !entry.manifest.secretSlots.contains(slot)) {
            reply({}, QStringLiteral("invalid_secret_request"));
            return;
        }
        if (!entry.secretBinding) entry.secretBinding = std::make_shared<std::atomic_bool>(true);
        const auto permit = entry.secretBinding;
        const auto *row = currentConnection(entry);
        const auto backend = secrets.status().backend;
        if (!row->credentials.contains({row->credentialFingerprint, slot, backend})) {
            recordCredentials(*row, {slot}, backend,
                [this, id = row->extension, permit, selection = backendRevision, generation, operation, params, incoming, reply = std::move(reply)](bool ok) mutable {
                    if (!incoming->active()) return;
                    if (!*permit) { reply({}, QStringLiteral("stale_connection")); return; }
                    if (selection != backendRevision) { reply({}, QStringLiteral("canceled")); return; }
                    if (!ok) { reply({}, QStringLiteral("storage_unavailable")); return; }
                    requestSecret(*find(id), generation, operation, params, incoming, std::move(reply));
                });
            return;
        }
        QByteArray value;
        if (put) {
            const auto text = params.value(QStringLiteral("value")).toString();
            value = text.toUtf8();
            if (value.isEmpty() || value.size() > ExtensionSecrets::maxValueBytes || secretText(value) != text) {
                ExtensionSecrets::wipe(value);
                reply({}, QStringLiteral("invalid_secret_request"));
                return;
            }
        }

        const auto id = entry.manifest.status.id;
        const QDeadlineTimer deadline(incoming->remainingMs(), Qt::PreciseTimer);
        secrets.request(id, row->credentialFingerprint, ref->id, slot, operation, std::move(value), deadline,
            [incoming, permit] { return *permit && incoming->active(); },
            [this, id, ref = *ref, generation, operation, incoming, permit, reply = std::move(reply)]
            (ExtensionSecrets::Result result, QByteArrayView bytes) {
                if (!incoming->active()) return;
                const auto *current = find(id);
                if (!current || !*permit || !currentSecretBinding(*current, generation, ref)) {
                    reply({}, QStringLiteral("stale_connection"));
                    return;
                }
                using Result = ExtensionSecrets::Result;
                switch (result) {
                case Result::Missing: reply({}, QStringLiteral("secret_missing")); return;
                case Result::Locked: reply({}, QStringLiteral("secret_locked")); return;
                case Result::Denied: reply({}, QStringLiteral("secret_denied")); return;
                case Result::ReadOnly: reply({}, QStringLiteral("storage_read_only")); return;
                case Result::Damaged: reply({}, QStringLiteral("storage_damaged")); return;
                case Result::Unsupported: reply({}, QStringLiteral("storage_unsupported")); return;
                case Result::AuthenticationFailed: reply({}, QStringLiteral("secret_locked")); return;
                case Result::Unavailable:
                case Result::WrongProfile:
                case Result::InvalidPassphrase:
                case Result::VolatileDestination:
                case Result::Conflict: reply({}, QStringLiteral("storage_unavailable")); return;
                case Result::Busy: reply({}, QStringLiteral("storage_busy")); return;
                case Result::Cancelled: reply({}, QStringLiteral("canceled")); return;
                case Result::Ok: break;
                }
                auto response = ref.toJson();
                if (operation == ExtensionSecrets::Operation::Get) {
                    const auto text = secretText(bytes);
                    if (!text) { reply({}, QStringLiteral("storage_unavailable")); return; }
                    response.insert(QStringLiteral("value"), *text);
                }
                reply(std::move(response), {});
            });
    }
    bool libraryRequestBinding(const Entry &entry, quint64 generation, const QJsonObject &params,
                               const QString &capability, std::optional<ExtensionConnectionRef> &scopedOut,
                               QString &errorOut) const
    {
        if (!entry.manifest.status.granted.contains(capability)) {
            errorOut = QStringLiteral("capability_denied");
            return false;
        }
        const auto approved = readApproval(settings.setting(approvalKey(entry.manifest.status.id)));
        if (!grantFor(entry.manifest, approved).contains(capability)) {
            errorOut = QStringLiteral("capability_denied");
            return false;
        }
        if (shuttingDown || !live(entry, generation) || entry.opening || entry.removing || entry.blocked) {
            errorOut = QStringLiteral("extension_unavailable");
            return false;
        }
        if (entry.manifest.status.granted.contains(QStringLiteral("connections"))) {
            const auto ref = ExtensionConnectionRef::read(params);
            const auto *row = currentConnection(entry);
            if (!ref || entry.binding != ref || !row || row->status.ref != ref
                || row->fingerprint != approved.fingerprint) {
                errorOut = QStringLiteral("stale_connection");
                return false;
            }
            scopedOut = ref;
        } else {
            scopedOut.reset();
        }
        return true;
    }
    void clearCheckedProvenance(Entry &entry)
    {
        if (entry.publicProvenance.isEmpty()) return;
        {
            QMutexLocker lock(&publicCache->mutex);
            for (auto it = entry.publicProvenance.cbegin(); it != entry.publicProvenance.cend(); ++it)
                publicCache->checkedByOwnerKey.remove(it.key().cacheKey());
        }
        entry.publicProvenance.clear();
        entry.publicProvenanceOrder.clear();
    }
    PublicMetadataCacheLookup makePublicCacheLookup(std::shared_ptr<const ServiceRoutingTable> routing) const
    {
        return [state = publicCache, routing = std::move(routing)](const Track &track) -> std::optional<PublicExtensionMetadata> {
            if (track.extensionListing && track.extensionListing->accountScoped) return std::nullopt;
            QStringList ownerKeys;
            if (const auto ref = MediaRef::fromUri(track.path); ref && !ref->extensionId.isEmpty() && !ref->item.isEmpty()) {
                ownerKeys.append(ExtensionTrackOwnerKey{
                    ref->toUri(), ExtensionCatalogue::ObservationScope::Public, ref->extensionId, {}}.cacheKey());
            }
            if (routing && track.extensionListing && !track.extensionListing->accountScoped
                && !track.extensionListing->service.isEmpty() && !track.extensionListing->key.isEmpty()) {
                for (const auto &prov : routing->eligibleProviders(track.extensionListing->service)) {
                    const QString uri = MediaRef{prov.id, track.extensionListing->key}.toUri();
                    const QString key = ExtensionTrackOwnerKey{
                        uri, ExtensionCatalogue::ObservationScope::Public, prov.id, {}}.cacheKey();
                    if (!ownerKeys.contains(key)) ownerKeys.append(key);
                }
            }
            if (ownerKeys.isEmpty()) return std::nullopt;
            PublicExtensionMetadata out;
            QMutexLocker lock(&state->mutex);
            const auto merge = [&](const QHash<QString, PublicExtensionMetadata> &map) {
                for (const QString &key : ownerKeys) {
                    if (const auto it = map.constFind(key); it != map.cend()) {
                        if (out.title.isEmpty() && !it->title.isEmpty()) out.title = it->title;
                        if (out.durationMs <= 0 && it->durationMs > 0) out.durationMs = it->durationMs;
                        out.found |= it->found;
                    }
                }
            };
            merge(state->checkedByOwnerKey);
            if (out.title.isEmpty() || out.durationMs <= 0)
                merge(state->cachedByOwnerKey);
            if (!out.found && out.title.isEmpty() && out.durationMs <= 0)
                return std::nullopt;
            out.found = true;
            return out;
        };
    }
    void requestLibraryRead(Entry &entry, quint64 generation, const QJsonObject &params,
                            const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                            ExtensionProcess::IncomingReply reply)
    {
        std::optional<ExtensionConnectionRef> scoped;
        QString err;
        if (!libraryRequestBinding(entry, generation, params, QStringLiteral("library.read"), scoped, err)) {
            reply({}, err);
            return;
        }
        if (!catalogueOwner) {
            reply({}, QStringLiteral("storage_unavailable"));
            return;
        }
        const auto approved = readApproval(settings.setting(approvalKey(entry.manifest.status.id)));
        const bool allowFileLocators = entry.manifest.status.granted.contains(QStringLiteral("library.files"))
            && grantFor(entry.manifest, approved).contains(QStringLiteral("library.files"));
        auto parsed = ExtensionLibrary::parseReadRequest(params, allowFileLocators);
        if (!parsed) {
            reply({}, parsed.error());
            return;
        }
        if (libraryRead && !libraryRead->removed()) {
            reply({}, u"extension_busy"_s);
            return;
        }
        ExtensionLibrary::ReadPosition position;
        const QString connId = scoped ? scoped->id : QString{};
        const qint64 connGen = scoped ? scoped->generation : 0;
        if (!parsed->cursor.isEmpty()) {
            const auto state = entry.libraryCursors.take(parsed->cursor);
            entry.libraryCursorOrder.removeAll(parsed->cursor);
            if (state.processGeneration != generation || state.connectionId != connId
                || state.connectionGeneration != connGen || state.queryDigest != parsed->queryDigest) {
                reply({}, QStringLiteral("stale_cursor"));
                return;
            }
            position = state.position;
        }
        QVector<Track> liveQueue;
        if (parsed->query == ExtensionLibrary::ReadRequest::Query::QueueOccurrences && queueBridge.currentQueue)
            liveQueue = queueBridge.currentQueue();

        const auto corePath = catalogueOwner->ratingCorePath();
        const auto routing = q->serviceRouting();
        const auto publicLookup = makePublicCacheLookup(routing);
        const QString id = entry.manifest.status.id;
        entry.idleSince = now();
        const QDeadlineTimer deadline(750, Qt::PreciseTimer);
        const auto job = libraryRead = entry.libraryRead = std::make_shared<LibraryReadJob>(
            [corePath, id, connId, request = *parsed, position, allowFileLocators,
             liveQueue = std::move(liveQueue), routing, publicLookup, incoming, deadline](const std::atomic_bool &permit) {
                return ExtensionLibrary::executeRead(corePath, id, connId, request, position, allowFileLocators,
                    liveQueue, [&] { return !permit || !incoming->active() || deadline.hasExpired(); },
                    routing, publicLookup);
            });
        incoming->onRetired = [weak = std::weak_ptr(job)] {
            if (const auto active = weak.lock()) active->cancel();
        };
        auto *watch = new QFutureWatcher<LibraryReadResult>(q);
        QObject::connect(watch, &QFutureWatcher<LibraryReadResult>::finished, q,
            [this, id, generation, scoped, connId, connGen, queryDigest = parsed->queryDigest,
             incoming, job, watch, reply = std::move(reply)]() mutable {
                watch->deleteLater();
                auto result = watch->future().takeResult();
                auto *current = find(id);
                if (libraryRead == job) libraryRead.reset();
                if (current && current->libraryRead == job) current->libraryRead.reset();
                incoming->onRetired = {};
                if (shuttingDown) {
                    checkShutdown();
                    return;
                }
                if (!incoming->active()) return;
                if (!job->permitted() || !current || !live(*current, generation)
                    || (scoped && (current->binding != scoped || current->opening || current->removing))) {
                    reply({}, QStringLiteral("stale_connection"));
                    return;
                }
                if (!result) {
                    reply({}, result.error());
                    return;
                }
                QJsonObject response = scoped ? scoped->toJson() : QJsonObject{};
                response.insert(QStringLiteral("revision"), static_cast<qint64>(result->revision));
                response.insert(QStringLiteral("items"), result->items);
                if (result->hasMore) {
                    const QString cursor = QUuid::createUuid().toString(QUuid::WithoutBraces);
                    while (current->libraryCursorOrder.size() >= ExtensionLibrary::maxCursorsPerExtension) {
                        const QString evicted = current->libraryCursorOrder.takeFirst();
                        current->libraryCursors.remove(evicted);
                    }
                    current->libraryCursors.insert(cursor, {generation, connId, connGen, queryDigest, result->next});
                    current->libraryCursorOrder.append(cursor);
                    response.insert(QStringLiteral("next"), cursor);
                } else {
                    response.insert(QStringLiteral("next"), QJsonValue());
                }
                current->idleSince = now();
                reply(std::move(response), {});
            });
        watch->setFuture(job->start());
    }
    void requestLibraryCommand(Entry &entry, quint64 generation, const QJsonObject &params,
                               const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                               ExtensionProcess::IncomingReply reply)
    {
        std::optional<ExtensionConnectionRef> scoped;
        QString err;
        if (!libraryRequestBinding(entry, generation, params, QStringLiteral("library.command"), scoped, err)) {
            reply({}, err);
            return;
        }
        if (!catalogueOwner) {
            reply({}, QStringLiteral("storage_unavailable"));
            return;
        }
        const QString id = entry.manifest.status.id;
        const QString connId = scoped ? scoped->id : QString{};
        auto parsed = ExtensionLibrary::parseCommandRequest(id, connId, params, entry.manifest.status.services);
        if (!parsed) {
            reply({}, parsed.error());
            return;
        }
        entry.idleSince = now();
        auto command = std::move(parsed->coreCommand);
        const bool playNext = parsed->playNext;
        muzaiten::domain::DomainCoordinator::QueueProjection project;
        if (parsed->commandName == u"enqueue"_s && queueBridge.beginEnqueue)
            project = queueBridge.beginEnqueue(playNext);
        const auto submitted = catalogueOwner->submit(q, std::move(command),
            [this, id, generation, scoped, parsed = std::move(*parsed), incoming, reply]
            (muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> result) mutable {
                if (!incoming->active()) return;
                auto *current = find(id);
                if (!current || !live(*current, generation)
                    || (scoped && (current->binding != scoped || current->opening || current->removing))) {
                    reply({}, u"stale_connection"_s);
                    return;
                }
                if (!result) {
                    reply({}, ExtensionLibrary::mapCoreError(result.error()));
                    return;
                }
                current->idleSince = now();
                reply(ExtensionLibrary::formatCommandReply(parsed, *result, scoped), {});
            }, project);
        if (!submitted) {
            if (project) project(nullptr);
            reply({}, ExtensionLibrary::mapCoreError(submitted.error()));
        }
    }
    void requested(const QString &id, quint64 generation, const QString &method, const QJsonObject &params,
                   const std::shared_ptr<ExtensionProcess::Incoming> &incoming, ExtensionProcess::IncomingReply reply)
    {
        auto *entry = find(id);
        if (!entry || !live(*entry, generation) || shuttingDown) { reply({}, QStringLiteral("extension_unavailable")); return; }
        if (const auto operation = secretMethod(method)) {
            requestSecret(*entry, generation, *operation, params, incoming, std::move(reply));
            return;
        }
        if (method == ExtensionSignIn::capability) {
            if (!entry->manifest.status.granted.contains(ExtensionSignIn::capability))
                reply({}, QStringLiteral("capability_denied"));
            else if (entry->signIn && (!entry->signIn->active() || ExtensionConnectionRef::read(params) != entry->binding))
                reply({}, QStringLiteral("stale_interaction"));
            else if (!entry->signIn || !signInAvailable(*entry))
                reply({}, QStringLiteral("interaction_unavailable"));
            else
                entry->signIn->request(params, incoming, std::move(reply));
            return;
        }
        if (method == QStringLiteral("library.read")) {
            requestLibraryRead(*entry, generation, params, incoming, std::move(reply));
            return;
        }
        if (method == QStringLiteral("library.command")) {
            requestLibraryCommand(*entry, generation, params, incoming, std::move(reply));
            return;
        }
        if (method != QStringLiteral("connections.open")) { reply({}, QStringLiteral("unknown_method")); return; }
        const auto rejectOpen = [&](const QString &code) {
            if (!entry->binding && !entry->opening) {
                failPendingScoped(*entry, code, QStringLiteral("Extension connection could not be opened"));
                failPendingTrackThumbs(id);
            }
            reply({}, code);
        };
        if (!entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
            rejectOpen(QStringLiteral("capability_denied")); return;
        }
        if (!initialized || !backlogsLoaded) { rejectOpen(QStringLiteral("storage_unavailable")); return; }
        if (entry->opening || entry->removing || entry->updating) { rejectOpen(QStringLiteral("connection_busy")); return; }
        const auto account = params.value(QStringLiteral("account")).toString();
        const auto name = params.value(QStringLiteral("name")).toString();
        if (account.isEmpty() || account == ExtensionCatalogue::extensionOwnerAccountToken
            || account.toUtf8().size() > 512 || account.contains(QChar::Null)
            || name.isEmpty() || name.size() > 80 || name.contains(QChar::Null)) {
            rejectOpen(QStringLiteral("invalid_connection")); return;
        }
        if ((params.contains(QStringLiteral("connection")) || params.contains(QStringLiteral("generation")))
            && (!entry->binding || ExtensionConnectionRef::read(params) != entry->binding)) {
            rejectOpen(QStringLiteral("stale_connection")); return;
        }
        entry->opening = incoming;
        clearLibraryCursors(*entry);
        invalidateCatalogue(*entry, u"stale_connection"_s);
        invalidateSecretBinding(*entry);
        invalidateSignIn(*entry);
        emit q->extensionsChanged();
        ExtensionConnectionOperation operation;
        operation.kind = ExtensionConnectionOperation::Kind::Open;
        operation.extension = id;
        operation.fingerprint = entry->manifest.fingerprint;
        operation.ref = entry->binding.value_or(ExtensionConnectionRef{});
        operation.accountHash = QCryptographicHash::hash(account.toUtf8(), QCryptographicHash::Sha256);
        operation.allowAfterRemoval = entry->allowAfterRemoval;
        if (entry->reopenOnly) operation.reopenOnly = entry->binding ? entry->binding : entry->reopenOnly;
        operation.stillRequested = [incoming] { return incoming->active(); };
        outbox.connections(std::move(operation), [this, id, generation, incoming, reply = std::move(reply)](auto rows, QString code) {
            auto *updated = find(id);
            if (!updated) return;
            if (updated->opening == incoming) updated->opening.reset();
            const bool sameGen = updated->generation == generation;
            if (code.isEmpty()) {
                const auto *previous = currentConnection(*updated);
                const bool replaced = previous && std::ranges::any_of(rows, [&](const auto &row) {
                    return row.status.retired && row.status.ref.id == previous->status.ref.id;
                });
                updated->connections = std::move(rows);
                if (replaced) scheduleCredentialCleanup();
                const auto *row = currentConnection(*updated);
                const bool current = row && row->fingerprint == updated->manifest.fingerprint;
                if (current && live(*updated, generation) && updated->binding && updated->binding != row->status.ref)
                    invalidateBinding(*updated);
                if (current && live(*updated, generation) && incoming->active()) {
                    updated->allowAfterRemoval = false;
                    if (!updated->errorConnection.isEmpty() && updated->errorConnection != row->status.ref.id)
                        updated->accountErrors.clear();
                    updated->binding = row->status.ref;
                    updated->reportWakeAttempted = false;
                    refreshServiceRouting(true);
                    mediaResolver.notifySourceReadinessChanged(id, row->status.ref.id, true, {}, {});
                    reply(row->status.ref.toJson(), {});
                    flushPendingScoped(*updated);
                    deliver(id);
                    if (!pendingTrackThumbs.isEmpty()) {
                        QTimer::singleShot(0, q, [this] { pumpPendingTrackThumbnails(); });
                    }
                } else if (sameGen && !updated->binding) {
                    const QString failCode = !incoming->active()
                        ? (incoming->remainingMs() <= 0 ? QStringLiteral("timeout") : QStringLiteral("canceled"))
                        : QStringLiteral("stale_connection");
                    failPendingScoped(*updated, failCode, QStringLiteral("Extension connection could not be opened"));
                    failPendingTrackThumbs(id);
                }
                emit q->extensionsChanged();
            } else {
                if (live(*updated, generation) && updated->reopenOnly && code == u"stale_connection"_s) {
                    updated->reopenRejected = true;
                    emit q->extensionsChanged();
                }
                if (sameGen) {
                    failPendingScoped(*updated, code, QStringLiteral("Extension connection could not be opened"));
                    failPendingTrackThumbs(id);
                }
                reply({}, code);
                if (code == QStringLiteral("storage_unavailable"))
                    storageFailure(QStringLiteral("Extension connection could not be saved"));
            }
            scheduleWakes();
        });
    }
    void notified(const QString &id, quint64 generation, const QString &name, const QJsonObject &data)
    {
        auto *entry = find(id);
        if (!entry || !live(*entry, generation) || shuttingDown) return;
        auto &status = entry->manifest.status;
        const auto ref = ExtensionConnectionRef::read(data);
        const bool scoped = data.contains(QStringLiteral("connection")) || data.contains(QStringLiteral("generation"));
        if (scoped && (!ref || ref != entry->binding || entry->removing)) return;
        if (name == QStringLiteral("status")) {
            if (data.contains(QStringLiteral("account_label")))
                entry->accountLabel = plainText(data.value(QStringLiteral("account_label")).toString()).left(120);
            if (data.contains(QStringLiteral("account_handle")))
                entry->accountHandle = plainText(data.value(QStringLiteral("account_handle")).toString()).left(120);
            const auto stateName = data.value(QStringLiteral("state")).toString();
            if (!data.contains(QStringLiteral("capability"))) {
                if (scoped) return;
                const bool ready = stateName == QStringLiteral("ready");
                status.state = ready ? ExtensionStatus::State::Ready : ExtensionStatus::State::NeedsAttention;
                status.message = ready ? QString() : QStringLiteral("Extension needs attention");
            } else {
                const auto cap = data.value(QStringLiteral("capability")).toString();
                const auto state = ExtensionReadiness::parseState(stateName);
                if (!state || !status.granted.contains(cap)) return;
                auto reason = data.value(QStringLiteral("reason")).toString();
                if (reason != QStringLiteral("storage_unavailable")
                    && reason != QStringLiteral("upstream_unavailable")
                    && ExtensionProcess::publicReason(reason).isEmpty()) {
                    reason.clear();
                }
                const ExtensionReadiness value{cap, *state, ref, reason};
                for (auto &known : status.readiness) {
                    if (known.capability == cap && known.connection == ref) {
                        known = value;
                        serviceReadinessChanged(*entry, cap);
                        if (cap == ExtensionSignIn::capability && !signInAvailable(*entry) && entry->signIn)
                            entry->signIn->end(ExtensionSignIn::State::Unavailable);
                        emit q->extensionsChanged();
                        return;
                    }
                }
                status.readiness.append(value);
                serviceReadinessChanged(*entry, cap);
                if (cap == ExtensionSignIn::capability && !signInAvailable(*entry) && entry->signIn)
                    entry->signIn->end(ExtensionSignIn::State::Unavailable);
            }
            emit q->extensionsChanged();
            return;
        }
        if (name == QStringLiteral("lease.invalidated")) {
            if (!status.granted.contains(QStringLiteral("lease"))) return;
            if (status.granted.contains(QStringLiteral("connections")) && (!scoped || !ref || ref != entry->binding))
                return;
            const QString leaseId = data.value(QStringLiteral("lease")).toString();
            const QString reason = normalizeLeaseInvalidationReason(data.value(QStringLiteral("reason")).toString());
            invalidateLeases(*entry, leaseId, reason, ref ? ref->id : QString{});
            return;
        }
        if (!ref || !status.granted.contains(QStringLiteral("work.status"))) return;
        ExtensionWorkStatus work;
        int pending = 0, unknown = 0;
        if (!workCount(data.value(QStringLiteral("active")), work.active)
            || !workCount(data.value(QStringLiteral("pending")), pending)) return;
        work.pending = pending;
        if (data.contains(QStringLiteral("unknown"))) {
            if (!workCount(data.value(QStringLiteral("unknown")), unknown) || unknown > pending) return;
            work.unknown = unknown;
        }
        const auto wake = data.value(QStringLiteral("next_wake_ms"));
        if (!wake.isUndefined() && !wake.isNull() && !extensionPositiveInteger(wake, work.nextWakeMs)) return;
        ExtensionConnectionOperation operation;
        operation.kind = ExtensionConnectionOperation::Kind::Work;
        operation.extension = id;
        operation.fingerprint = entry->manifest.fingerprint;
        operation.ref = *ref;
        operation.work = work;
        // Coalesce identical durable state while it is current. Active work is process-local.
        const auto *row = currentConnection(*entry);
        if (row && row->status.work.pending == work.pending && row->status.work.unknown == work.unknown
            && row->status.work.nextWakeMs == work.nextWakeMs && !entry->waking && entry->workWrites == 0) {
            updateActive(*entry, work.active);
            emit q->extensionsChanged();
            return;
        }
        if (entry->workWrites >= 16) {
            entry->process->stop();
            return;
        }
        ++entry->workWrites;
        outbox.connections(std::move(operation), [this, id, generation, ref, work](auto rows, QString code) {
            auto *updated = find(id);
            if (!updated) return;
            --updated->workWrites;
            if (!code.isEmpty()) {
                if (code == QStringLiteral("storage_unavailable"))
                    storageFailure(QStringLiteral("Extension work status could not be saved"));
                return;
            }
            updated->connections = std::move(rows);
            updated->wakeFailed = false;
            if (live(*updated, generation) && updated->binding == ref) updateActive(*updated, work.active);
            emit q->extensionsChanged();
            scheduleWakes();
        });
    }
    void updateActive(Entry &entry, int active)
    {
        // A continuous positive count cannot keep an otherwise idle helper alive indefinitely.
        if (!entry.activeHoldStarted && active > 0) {
            entry.activeHoldStarted = true;
            entry.activeUntil = QDeadlineTimer(timing.activeWorkMs);
        }
        entry.activeWork = active;
    }
    bool removeConnection(Entry &entry, const ExtensionConnectionRef &ref)
    {
        const auto *row = currentConnection(entry);
        if (!row || row->status.ref != ref || entry.opening || entry.updating || entry.checkingLaunch || entry.removing || !initialized || shuttingDown) return false;
        entry.removing = true;
        failPendingScoped(entry, QStringLiteral("stale_connection"), QStringLiteral("Extension connection was removed"));
        failPendingTrackThumbs(entry.manifest.status.id);
        invalidateCatalogue(entry, u"stale_connection"_s);
        invalidateSecretBinding(entry);
        invalidateSignIn(entry);
        ExtensionConnectionOperation operation;
        operation.kind = ExtensionConnectionOperation::Kind::Remove;
        const auto id = operation.extension = row->extension;
        operation.fingerprint = row->fingerprint;
        operation.ref = ref;
        outbox.connections(std::move(operation), [this, id, ref](auto rows, QString code) {
            auto *updated = find(id);
            if (!updated) return;
            updated->removing = false;
            if (!code.isEmpty()) {
                storageFailure(QStringLiteral("Extension connection could not be removed"));
                scheduleWakes();
                return;
            }
            updated->connections = std::move(rows);
            updated->allowAfterRemoval = false;
            scheduleCredentialCleanup();
            if (updated->binding == ref) invalidateBinding(*updated, QStringLiteral("connection_removed"));
            emit q->extensionsChanged();
            scheduleWakes();
        });
        scheduleWakes();
        return true;
    }
    qint64 wakeNow() const { return timing.wakeClock ? timing.wakeClock() : now(); }
    qint64 wakeAt(const Entry &entry) const
    {
        const auto *row = currentConnection(entry);
        using State = ExtensionStatus::State;
        const auto &status = entry.manifest.status;
        if (!backlogsLoaded || shuttingDown || !entry.enabled || entry.blocked || entry.waking || entry.wakeFailed
            || entry.removing || entry.opening || (entry.process && entry.process->running() && !entry.process->ready())
            || status.state == State::Starting || status.state == State::NeedsApproval
            || status.state == State::Refused || !status.granted.contains(QStringLiteral("work.status"))
            || !status.granted.contains(QStringLiteral("connections")) || !row
            || row->fingerprint != entry.manifest.fingerprint || row->status.work.nextWakeMs == 0) return 0;
        if (entry.process && entry.process->ready() && entry.binding != row->status.ref) return 0;
        return std::max(row->status.work.nextWakeMs, entry.retryAt);
    }
    void scheduleWakes()
    {
        qint64 earliest = 0;
        for (const auto &[id, entry] : entries) {
            const qint64 when = wakeAt(entry);
            if (when && (!earliest || when < earliest)) earliest = when;
        }
        if (!earliest) { wakeTimer.stop(); return; }
        wakeTimer.start(static_cast<int>(std::clamp<qint64>(earliest - wakeNow(), 0, std::numeric_limits<int>::max())));
    }
    void serviceWakes()
    {
        for (auto &[id, entry] : entries) {
            const qint64 when = wakeAt(entry);
            if (!when || when > wakeNow() || !start(entry)) continue;
            if (entry.process->ready()) consumeWake(entry);
        }
        scheduleWakes();
    }
    void consumeWake(Entry &entry)
    {
        const qint64 when = wakeAt(entry);
        if (!when || when > wakeNow() || !eligible(entry)) return;
        const auto &row = *currentConnection(entry);
        entry.waking = true;
        ExtensionConnectionOperation operation;
        operation.kind = ExtensionConnectionOperation::Kind::ConsumeWake;
        const auto id = operation.extension = row.extension;
        operation.fingerprint = row.fingerprint;
        operation.ref = row.status.ref;
        operation.work.nextWakeMs = row.status.work.nextWakeMs;
        outbox.connections(std::move(operation), [this, id](auto rows, QString code) {
            auto *updated = find(id);
            if (!updated) return;
            updated->waking = false;
            if (code.isEmpty()) {
                updated->connections = std::move(rows);
                emit q->extensionsChanged();
            } else if (code == QStringLiteral("storage_unavailable")) {
                updated->wakeFailed = true;
                storageFailure(QStringLiteral("Extension wake could not be saved"));
            }
            scheduleWakes();
        });
    }
    void storageFailure(const QString &problem)
    {
        storageHealthy = false;
        storageError = error = problem;
        for (auto &[id, entry] : entries) entry.manifest.status.lastError = problem;
        emit q->notice(problem, 12000);
        emit q->extensionsChanged();
    }
    void refresh()
    {
        if (!initialized || checkingFingerprints || refreshPending || shuttingDown) return;
        refreshPending = true;
        outbox.backlogs([this](QVector<ExtensionBacklog> values, QString problem) {
            refreshPending = false;
            if (!problem.isEmpty()) {
                if (connectionStorage == ServiceRoutingTable::ConnectionStorage::Loading)
                    connectionStorage = ServiceRoutingTable::ConnectionStorage::Unavailable;
                storageFailure(problem);
                return;
            }
            for (auto &[id, entry] : entries) {
                entry.manifest.status.outboxBacklog = 0;
                entry.manifest.status.oldestUnackedMs = 0;
                entry.reports.clear();
            }
            for (const auto &value : values) {
                if (!find(value.extension)) emit q->notice(QStringLiteral("Reports are retained for an uninstalled extension"), 12000);
                auto &entry = getOrRecordMissing(value.extension);
                entry.manifest.status.outboxBacklog = value.count;
                entry.manifest.status.oldestUnackedMs = value.oldestMs;
                entry.reports = value.groups;
            }
            for (auto &[id, entry] : entries) {
                if (std::ranges::none_of(entry.reports, &ExtensionReportGroup::visible))
                    entry.backlogNotice = false;
            }
            const bool firstLoad = !std::exchange(backlogsLoaded, true);
            if (firstLoad) resumeReleaseApprovals();
            connectionStorage = ServiceRoutingTable::ConnectionStorage::Loaded;
            emit q->extensionsChanged();
            if (!shuttingDown) { tick(); scheduleWakes(); }
        });
    }
    bool recordIncompatibility(Entry &entry, const ExtensionManifest &current)
    {
        if (current.status.state != ExtensionStatus::State::NeedsUpdate
            || current.status.id != entry.manifest.status.id
            || entry.manifest.status.message == QStringLiteral("Duplicate extension identifier")) return false;
        const auto &previous = entry.manifest.status;
        if (previous.state == current.status.state && previous.lastError == current.status.lastError
            && previous.missingRequirements == current.status.missingRequirements) return true;
        entry.enabled = false;
        replaceProcess(entry, current.status.compatibilityMessage());
        clearCheckedProvenance(entry);
        clearBinding(entry, QStringLiteral("extension_disabled"));
        auto next = current;
        next.status.outboxBacklog = entry.manifest.status.outboxBacklog;
        next.status.oldestUnackedMs = entry.manifest.status.oldestUnackedMs;
        entry.manifest = std::move(next);
        emit q->extensionsChanged();
        return true;
    }
    bool eligible(const Entry &entry)
    {
        return !entry.updating && entry.enabled && entry.manifest.valid && !entry.blocked && !shuttingDown
            && entry.manifest.status.state != ExtensionStatus::State::NeedsApproval
            && entry.manifest.status.state != ExtensionStatus::State::Refused
            && entry.retryAt <= now();
    }
    static QString artworkClearKey(const QString &id) { return u"extensions/artwork-clear/"_s + id; }

    bool dispatchArtworkClear(Entry &entry)
    {
        if (shuttingDown || !entry.enabled || entry.blocked || entry.removing || entry.idleStopping
            || !entry.process || !entry.process->ready()
            || !entry.manifest.status.granted.contains(ExtensionArtwork::capability))
            return false;
        const auto key = artworkClearKey(entry.manifest.status.id);
        const auto token = settings.setting(key);
        if (token.isEmpty()) return false;
        entry.process->request(++nextRequest, u"resource.clear_cache"_s, {}, ExtensionArtwork::deadlineMs,
            [this, key, token](Async::Result<QJsonObject> reply) {
                // A late receipt may only retire its own request. Unsupported helpers
                // have no blob-clear contract. Transient failures retry on next launch.
                if ((reply.error.code == u"unknown_method"_s
                     || (reply.ok() && reply.value && reply.value->value(u"cleared"_s).toBool()))
                    && settings.setting(key) == token)
                    settings.removeSetting(key);
            });
        return true;
    }

    bool start(Entry &entry, std::optional<ExtensionConnectionRef> reopenOnly = {})
    {
        if (!eligible(entry)) return false;
        if (entry.process && entry.process->running()) return true;
        const auto reread = ExtensionManifestReader::read(entry.manifest.path);
        if (recordIncompatibility(entry, reread)) return false;
        const auto release = releases.records().value(entry.manifest.status.id).toObject();
        const bool managedFilesValid = release.isEmpty()
            || entry.manifest.path != releases.manifest(entry.manifest.status.id, release)
            || releases.verifyManagedFiles(entry.manifest.status.id, release);
        if (!managedFilesValid || !reread.valid || reread.fingerprint != entry.manifest.fingerprint
            || readApproval(settings.setting(approvalKey(entry.manifest.status.id))).fingerprint != reread.fingerprint) {
            failPendingScoped(entry, QStringLiteral("extension_unavailable"),
                              QStringLiteral("Extension requires approval before starting"));
            failPendingTrackThumbs(entry.manifest.status.id);
            entry.manifest.status.granted.clear();
            entry.manifest.status.state = ExtensionStatus::State::NeedsApproval;
            entry.manifest.status.message = !managedFilesValid
                ? u"Managed files changed. Install a verified release again."_s
                : QStringLiteral("Manifest or executable changed; explicit approval is required");
            if (entry.manifest.status.outboxBacklog > 0)
                emit q->notice(QStringLiteral("Extension changed or was removed; pending reports are retained"), 12000);
            emit q->extensionsChanged();
            return false;
        }
        if (entry.process) {
            entry.process->deleteLater();
            entry.process = nullptr;
        }
        entry.reopenOnly = std::move(reopenOnly);
        entry.reopenRejected = false;
        const QString id = entry.manifest.status.id;
        clearBinding(entry);
        entry.activeHoldStarted = false;
        entry.activeUntil = {};
        entry.manifest.status.readiness.clear();
        resetDelivery(entry);
        entry.retiredDelivery.clear();
        const auto generation = ++entry.generation;
        const QJsonObject effectiveSettings = effectiveSettingsFor(entry);
        auto *process = new ExtensionProcess(entry.manifest,
            QDir(paths.dataRoot).filePath(id), QDir(paths.stateRoot).filePath(id), QDir(paths.cacheRoot).filePath(id),
            q, entry.diagnostics, effectiveSettings);
        entry.process = process;
        entry.deliveredSettings = entry.manifest.status.settings.isEmpty()
            ? std::nullopt : std::optional<QJsonObject>(effectiveSettings);
        process->speculativeLeaseCount = [this, id, generation]() -> qsizetype {
            const auto *current = find(id);
            if (!current || current->generation != generation) return 0;
            return std::ranges::count_if(current->leases, &MediaLease::speculative);
        };
        entry.manifest.status.state = ExtensionStatus::State::Starting;
        syncMaintenanceTimer();
        process->releaseAbandonedLease = [this, id, generation](const QString &leaseId, const QString &occurrence,
                                                                const std::optional<ExtensionConnectionRef> &scope, bool speculative) {
            MediaLease lease;
            lease.speculative = speculative;
            lease.extensionId = id;
            lease.leaseId = leaseId;
            lease.occurrenceId = occurrence;
            lease.processGeneration = generation;
            if (scope) {
                lease.connectionId = scope->id;
                lease.connectionGeneration = scope->generation;
            }
            releaseLease(lease);
        };
        process->accountReply = [this, id, generation](const QString &method,
                const std::optional<ExtensionConnectionRef> &scope, const QString &code) {
            auto *current = find(id);
            if (!current || !live(*current, generation) || current->removing || current->opening
                || (scope && scope != current->binding)) return;
            if (code.isEmpty()) {
                if (!current->accountErrors.remove(method)) return;
            } else {
                if (current->accountErrors.value(method) == code) return;
                current->accountErrors.insert(method, code);
                current->errorConnection = scope ? scope->id : QString{};
            }
            refreshServiceRouting(true);
            emit q->extensionsChanged();
        };
        process->becameReady = [this, id, generation] {
            auto *current = find(id);
            if (!current || current->generation != generation) return;
            if (current->checkingLaunch) finishLaunch(id);
            current->manifest.status.state = ExtensionStatus::State::Ready;
            current->manifest.status.message.clear();
            current->idleSince = now();
            dispatchArtworkClear(*current);
            mediaResolver.notifySourceReadinessChanged(id, {}, true, {}, {});
            emit q->extensionsChanged();
            scheduleWakes();
            deliver(id);
        };
        process->stopped = [this, id, generation](QString reason, bool crashed) {
            auto *current = find(id);
            if (!current || current->generation != generation) return;
            if (current->checkingLaunch && !shuttingDown) {
                QString code = u"handshake_failed"_s;
                if (reason == u"extension_failed_to_start") code = u"launch_failed"_s;
                if (reason == u"extension_hello_timeout") code = u"handshake_timeout"_s;
                QTimer::singleShot(0, q, [this, id, generation, code] {
                    auto *failed = find(id);
                    if (failed && failed->checkingLaunch && failed->generation == generation) rollbackRelease(id, code);
                });
            }
            current->fetching = false;
            current->idleStopping = false;
            current->opening.reset();
            current->deliveredSettings.reset();
            invalidateCatalogue(*current, reason == u"extension_protocol_error"_s
                ? u"invalid_catalogue_reply"_s : u"extension_unavailable"_s, false);
            failPendingScoped(*current, QStringLiteral("extension_unavailable"),
                              QStringLiteral("Extension stopped before its connection opened"));
            failPendingTrackThumbs(id);
            current->artworkRoot.reset();
            clearBinding(*current, QStringLiteral("extension_exited"));
            current->allowAfterRemoval = false;
            current->manifest.status.readiness.clear();
            current->delivered.clear();
            if (crashed && !shuttingDown && current->enabled) {
                auto &crashes = current->crashes;
                crashes.erase(std::remove_if(crashes.begin(), crashes.end(), [](qint64 t) { return now() - t > 120000; }), crashes.end());
                crashes.append(now());
                current->blocked = current->blocked || crashes.size() >= 3;
                constexpr qint64 delays[] = {1000, 5000, 30000};
                current->retryAt = now() + delays[std::min<qsizetype>(crashes.size() - 1, 2)];
                current->manifest.status.state = current->blocked ? ExtensionStatus::State::Crashed : ExtensionStatus::State::Stopped;
                current->manifest.status.lastError = reason;
                current->manifest.status.message = current->blocked ? QStringLiteral("Repeated failures; re-enable to retry") : QStringLiteral("Extension stopped; retry is delayed");
                if (current->blocked) emit q->notice(QStringLiteral("An extension stopped after repeated failures"), 12000);
            } else if (!current->blocked) current->manifest.status.state = current->enabled ? ExtensionStatus::State::Stopped : ExtensionStatus::State::Disabled;
            emit q->extensionsChanged();
            auto waiting = std::exchange(current->idleMediaRequests, {});
            for (auto &req : waiting) {
                if (requests.remove(req.id))
                    request(id, QStringLiteral("media.resolve"), req.params,
                            std::move(req.done), req.timingAttempt, req.id);
            }
            scheduleWakes();
            if (shuttingDown) checkShutdown();
        };
        process->acknowledged = [this, id, generation](qint64 seq) { acknowledge(id, generation, seq); };
        process->notified = [this, id, generation](QString name, QJsonObject data) {
            notified(id, generation, name, data);
        };
        process->requested = [this, id, generation](QString method, QJsonObject params, auto incoming, auto reply) {
            requested(id, generation, method, params, incoming, std::move(reply));
        };
        emit q->extensionsChanged();
        if (!process->start()) {
            entry.deliveredSettings.reset();
            return false;
        }
        return true;
    }
    Async::RequestId requestTrackAction(const QString &id, const QString &method, QJsonObject params,
                                        const QString &accountPin, std::function<void(Async::Result<QJsonObject>)> done,
                                        bool requireAccountPin = false)
    {
        const auto connection = q->serviceRouting()->connectionForAccountPin(id, accountPin);
        if (!connection || (requireAccountPin && connection->isEmpty())) {
            const auto requestId = ++nextRequest;
            QTimer::singleShot(0, q, [requestId, done = std::move(done)]() mutable {
                done({requestId, 0, Async::Status::Failed, {},
                      {u"needs_sign_in"_s, u"Sign in to the owning account to use this item."_s}});
            });
            return requestId;
        }
        if (!connection->isEmpty()) params.insert(u"connection"_s, *connection);
        return request(id, method, params, std::move(done));
    }

    Async::RequestId request(const QString &id, const QString &method, const QJsonObject &params,
                             std::function<void(Async::Result<QJsonObject>)> done, quint64 timingAttempt = 0,
                             Async::RequestId deferredId = 0)
    {
        const auto requestId = deferredId ? deferredId : ++nextRequest;
        auto *entry = find(id);
        const bool media = method == QStringLiteral("media.resolve");
        if (media && entry && entry->idleStopping && eligible(*entry)) {
            // The next resolve belongs to the replacement process generation.
            requests.insert(requestId, id);
            entry->idleMediaRequests.push_back({requestId, params, std::move(done), timingAttempt});
            return requestId;
        }
        const QString capability = method == QStringLiteral("actions.invoke")
            ? QStringLiteral("actions")
            : (method == QStringLiteral("lease.check") || method == QStringLiteral("lease.release"))
                ? QStringLiteral("lease")
                : (method == QStringLiteral("playlists.list") || method == QStringLiteral("playlists.read")
                   || method == QStringLiteral("playlists.apply_diff") || method == QStringLiteral("track.feedback"))
                    ? QStringLiteral("playlists.write")
                    : (method == QStringLiteral("radio.start") || method == QStringLiteral("radio.next")
                       || method == QStringLiteral("radio.tune"))
                        ? QStringLiteral("radio")
                        : (method == QStringLiteral("accounts.list") || method == QStringLiteral("accounts.switch"))
                            ? QStringLiteral("connections")
                            : method;
        const bool usesConnections = entry && entry->manifest.status.granted.contains(QStringLiteral("connections"));
        const auto *storedConn = entry ? currentConnection(*entry) : nullptr;
        const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
        const bool connectionRequiredFeature = media
            || capability == QStringLiteral("playlists.write")
            || capability == QStringLiteral("radio")
            || method == QStringLiteral("accounts.list")
            || method == QStringLiteral("accounts.switch");
        const bool connectionScopedMethod = connectionRequiredFeature
            || method == QStringLiteral("actions.invoke");
        const auto expectedId = params.value(QStringLiteral("connection")).toString();
        const auto expectedBinding = entry && entry->binding ? entry->binding
            : hasStoredConn ? std::optional{storedConn->status.ref} : std::nullopt;
        const bool wrongAccount = !expectedId.isEmpty() && (!usesConnections || !expectedBinding
            || expectedBinding->id != expectedId);
        const QString account = expectedBinding ? expectedBinding->id : QString{};
        const bool speculative = media && (params.value(QStringLiteral("purpose")) == QJsonValue(QStringLiteral("prefetch"))
            || params.value(QStringLiteral("purpose")) == QJsonValue(QStringLiteral("prepare-next")));
        if (entry && media && !wrongAccount) {
            if (const auto readiness = explicitCapabilityReadiness(*entry, QStringLiteral("media.resolve"));
                readiness && readiness->state != ExtensionReadiness::State::Ready) {
                QString code;
                QString message;
                switch (readiness->state) {
                case ExtensionReadiness::State::NeedsSignIn:
                    code = QStringLiteral("needs_sign_in");
                    message = QStringLiteral("Sign-in required. Open Accounts and activity to connect or sign in.");
                    break;
                case ExtensionReadiness::State::Degraded:
                    code = readiness->reason.isEmpty() ? QStringLiteral("degraded") : readiness->reason;
                    message = QStringLiteral("Extension playback is unavailable (%1)").arg(code);
                    break;
                case ExtensionReadiness::State::Unavailable:
                    code = readiness->reason == QStringLiteral("storage_unavailable")
                        ? readiness->reason : QStringLiteral("unavailable");
                    message = code == QStringLiteral("storage_unavailable")
                        ? QStringLiteral("Extension report storage is unavailable")
                        : (!readiness->reason.isEmpty()
                            ? QStringLiteral("Extension playback is unavailable (%1)").arg(readiness->reason)
                            : QStringLiteral("Extension playback is unavailable (unavailable)"));
                    break;
                case ExtensionReadiness::State::Ready:
                    break;
                }
                Async::Error err{code, message};
                err.reason = ExtensionProcess::publicReason(readiness->reason);
                QTimer::singleShot(0, q, [requestId, err = std::move(err), done = std::move(done)]() mutable {
                    done({requestId, 0, Async::Status::Failed, {}, std::move(err)});
                });
                return requestId;
            }
            const QString accountKey = expectedBinding
                ? expectedBinding->id + QLatin1Char(':') + QString::number(expectedBinding->generation) : QString{};
            if (entry->speculativeAccount != accountKey) {
                entry->speculativeAccount = accountKey;
                entry->speculativeBlockedUntil = 0;
                entry->lastSpeculativeResolveAt = 0;
            }
            if (params.value(QStringLiteral("purpose")) == QJsonValue(QStringLiteral("play"))) {
                entry->speculativeBlockedUntil = 0;
                const auto pending = entry->speculativeResolves.values();
                for (const auto pendingId : pending) cancel(pendingId);
                const auto held = entry->leases.values();
                for (const auto &lease : held) if (lease.speculative) releaseLease(lease);
            }
            if (speculative) {
                const auto &cap = entry->manifest.status.streamingCapacity;
                const int depth = params.value(QStringLiteral("purpose")) == QJsonValue(QStringLiteral("prepare-next"))
                    ? 1 : params.value(QStringLiteral("prefetch_depth")).toInt(0);
                const qint64 current = monotonicNow();
                const bool prefetchOff = params.value(QStringLiteral("purpose")) == QJsonValue(ExtensionProtocol::prefetch)
                    && !entry->manifest.negotiatedFeatures.contains(ExtensionProtocol::prefetch);
                const bool paused = prefetchOff || entry->speculativeBlockedUntil == -1
                    || entry->speculativeBlockedUntil > current;
                const bool full = depth < 0 || depth > cap.maxPrefetchDepth
                    || !entry->speculativeResolves.isEmpty()
                    || entry->leases.size() + std::ranges::count(entry->pendingLeaseResolves, account) >= cap.peakLiveLeases
                    || entry->readCount(account) >= cap.concurrentReads
                    || (entry->lastSpeculativeResolveAt > 0
                        && current - entry->lastSpeculativeResolveAt < cap.minSpeculativeResolveIntervalMs);
                if (paused || full) {
                    const QString code = paused ? QStringLiteral("prefetch_declined") : QStringLiteral("capacity_exhausted");
                    QTimer::singleShot(0, q, [requestId, code, done = std::move(done)]() mutable {
                        done({requestId, 0, Async::Status::Failed, {}, {code, QStringLiteral("Speculative stream is unavailable")}});
                    });
                    return requestId;
                }
            }
        }
        const bool reopenRejectedLive = entry && entry->reopenRejected && entry->process && entry->process->running();
        const bool deferForConnection = connectionScopedMethod
            && usesConnections && entry && !entry->binding && hasStoredConn && !entry->removing;
        if (wrongAccount || !entry || !entry->manifest.status.granted.contains(capability)
            || (entry->binding && (entry->opening || entry->removing))
            || (usesConnections && entry->removing && (connectionScopedMethod || hasStoredConn))
            || (deferForConnection && reopenRejectedLive)
            || (connectionRequiredFeature && usesConnections && !entry->binding && !hasStoredConn)
            || !start(*entry, deferForConnection ? expectedBinding : std::nullopt)) {
            const QString code = (wrongAccount || (deferForConnection && reopenRejectedLive))
                ? QStringLiteral("stale_connection")
                : (connectionRequiredFeature && usesConnections && entry && !entry->binding && !hasStoredConn)
                ? QStringLiteral("needs_sign_in") : QStringLiteral("extension_unavailable");
            QTimer::singleShot(0, q, [requestId, code, done = std::move(done)]() mutable {
                done({requestId, 0, Async::Status::Failed, {}, {code, QStringLiteral("Extension is unavailable or needs approval")}});
            });
            return requestId;
        }
        requests.insert(requestId, id);
        if (speculative) {
            entry->speculativeResolves.insert(requestId);
            entry->lastSpeculativeResolveAt = monotonicNow();
        }
        if (media) {
            if (entry->manifest.status.granted.contains(QStringLiteral("lease")))
                entry->pendingLeaseResolves.insert(requestId, account);
            entry->mediaResolves.insert(requestId);
            auto original = std::move(done);
            done = [this, id, requestId, speculative, account = entry->speculativeAccount,
                    callback = std::move(original)](Async::Result<QJsonObject> result) mutable {
                if (auto *current = find(id)) {
                    current->mediaResolves.remove(requestId);
                    scheduleAutoUpdate();
                    current->pendingLeaseResolves.remove(requestId);
                    current->speculativeResolves.remove(requestId);
                    if (speculative && current->speculativeAccount == account
                        && (result.error.code == QStringLiteral("capacity_exhausted")
                            || result.error.code == QStringLiteral("prefetch_declined"))) {
                        current->speculativeBlockedUntil = result.error.retryAfterMs
                            ? monotonicNow() + *result.error.retryAfterMs : -1;
                    }
                }
                callback(std::move(result));
            };
        }
        entry->idleSince = now();
        if (entry->activeWork == 0) entry->activeHoldStarted = false;
        const int requestDeadlineMs =
            (method == QStringLiteral("actions.invoke")
             || method == QStringLiteral("playlists.read")
             || method == QStringLiteral("playlists.apply_diff"))
                ? 30000
                : (method == QStringLiteral("accounts.list") || method == QStringLiteral("accounts.switch"))
                    ? 15000 : 8000;
        if (deferForConnection) {
            entry->pendingScoped.append({requestId, entry->generation, method, *expectedBinding, params,
                                         std::move(done), monotonicNow() + requestDeadlineMs, timingAttempt});
            syncMaintenanceTimer();
            return requestId;
        }
        auto scoped = params;
        if (entry->binding) {
            const auto context = entry->binding->toJson();
            for (auto it = context.begin(); it != context.end(); ++it) scoped.insert(it.key(), it.value());
        }
        entry->process->request(requestId, method, scoped, requestDeadlineMs, [this, requestId, done = std::move(done)](auto result) mutable {
            requests.remove(requestId);
            done(std::move(result));
        }, timingAttempt);
        return requestId;
    }
    void cancel(Async::RequestId requestId)
    {
        if (artwork.contains(requestId)) {
            abandonArtwork(requestId, u"canceled"_s);
            return;
        }
        for (auto it = catalogue.cbegin(); it != catalogue.cend(); ++it) {
            if (!it->pending || it->pending->id != requestId) continue;
            abandonCatalogue(it.key(), u"canceled"_s);
            return;
        }
        auto *entry = find(requests.value(requestId));
        if (entry) {
            for (auto it = entry->idleMediaRequests.begin(); it != entry->idleMediaRequests.end(); ++it) {
                if (it->id != requestId) continue;
                auto done = std::move(it->done);
                entry->idleMediaRequests.erase(it);
                requests.remove(requestId);
                QTimer::singleShot(0, q, [requestId, done = std::move(done)]() mutable {
                    done({requestId, 0, Async::Status::Canceled, {},
                          {QStringLiteral("canceled"), QStringLiteral("Extension request canceled")}});
                });
                return;
            }
            for (qsizetype i = 0; i < entry->pendingScoped.size(); ++i) {
                if (entry->pendingScoped[i].id != requestId) continue;
                auto canceled = std::move(entry->pendingScoped[i]);
                entry->pendingScoped.removeAt(i);
                requests.remove(requestId);
                QTimer::singleShot(0, q, [requestId, done = std::move(canceled.done)]() mutable {
                    if (done) done({requestId, 0, Async::Status::Canceled, {},
                                    {QStringLiteral("canceled"), QStringLiteral("Extension request canceled")}});
                });
                return;
            }
            if (entry->process) entry->process->cancel(requestId);
        }
    }
    static std::optional<ExtensionReadiness> explicitCapabilityReadiness(const Entry &entry, const QString &capability)
    {
        const ExtensionReadiness *effective = nullptr;
        for (const auto &ready : entry.manifest.status.readiness) {
            if (ready.capability != capability) continue;
            if (ready.connection == entry.binding) return ready;
            if (!ready.connection) effective = &ready;
        }
        return effective ? std::optional{*effective} : std::nullopt;
    }
    static QString serviceReadiness(const Entry &entry, const QString &capability)
    {
        const ExtensionReadiness *effective = nullptr;
        for (const auto &ready : entry.manifest.status.readiness) {
            if (ready.capability != capability) continue;
            if (ready.connection == entry.binding) { effective = &ready; break; }
            if (!ready.connection) effective = &ready;
        }
        if (!effective) return u"unavailable"_s;
        using enum ExtensionReadiness::State;
        switch (effective->state) {
        case Ready: return {};
        case NeedsSignIn: return u"needs_sign_in"_s;
        case Degraded: return effective->reason.isEmpty() ? u"degraded"_s : effective->reason;
        case Unavailable: return effective->reason == u"storage_unavailable"_s ? effective->reason : u"unavailable"_s;
        }
        Q_UNREACHABLE_RETURN(QString());
    }
    QString serviceAdmission(const Entry *entry, const ExtensionConnectionRef &connection, const QString &capability)
    {
        if (!entry || !entry->enabled || !entry->manifest.status.granted.contains(capability))
            return u"capability_denied"_s;
        const auto approved = readApproval(settings.setting(approvalKey(entry->manifest.status.id)));
        if (!grantFor(entry->manifest, approved).contains(capability))
            return u"capability_denied"_s;
        if (!backlogsLoaded || !eligible(*entry) || !live(*entry, entry->generation))
            return u"extension_unavailable"_s;
        const auto *row = currentConnection(*entry);
        if (!row || !entry->binding) {
            const auto readiness = serviceReadiness(*entry, capability);
            return readiness.isEmpty() ? u"stale_connection"_s : readiness;
        }
        if (entry->opening || entry->removing || entry->binding != connection
            || row->status.ref != connection || row->fingerprint != approved.fingerprint)
            return u"stale_connection"_s;
        return serviceReadiness(*entry, capability);
    }
    static Async::Result<ExtensionCatalogue::Result> catalogueFailure(Async::RequestId id, QString code)
    {
        const bool stale = code == u"stale_navigation"_s || code == u"stale_connection"_s || code == u"stale_cursor"_s;
        const auto status = stale ? Async::Status::Superseded
            : code == u"canceled"_s ? Async::Status::Canceled : Async::Status::Failed;
        const auto message = code == u"catalogue_limit"_s ? u"Catalogue page exceeds the browsing limit."_s
            : code == u"stale_cursor"_s ? u"Catalogue continuation expired. Refresh the collection."_s
            : u"Catalogue request did not complete"_s;
        return {id, 0, status, {}, {std::move(code), message}};
    }
    void postCatalogueFailure(QPointer<QObject> owner, Async::RequestId id, QString code, ExtensionCatalogue::Reply done)
    {
        if (owner && done) QTimer::singleShot(0, q, [owner, failure = catalogueFailure(id, std::move(code)), done = std::move(done)]() mutable {
            if (owner) done(std::move(failure));
        });
    }
    void abandonCatalogue(QObject *owner, const QString &code, bool cancelWire = true)
    {
        auto it = catalogue.find(owner);
        if (it == catalogue.end()) return;
        auto navigation = std::move(it.value());
        catalogue.erase(it);
        QObject::disconnect(navigation.destroyed);
        abandonNavigationArtwork(owner, code == u"invalid_catalogue_reply"_s ? u"invalid_resource_reply"_s : code, cancelWire);
        if (!navigation.pending) return;
        auto &pending = *navigation.pending;
        const auto *entry = find(navigation.session.extension);
        if (cancelWire && entry && entry->generation == navigation.session.processGeneration && entry->process)
            entry->process->cancel(pending.id);
        postCatalogueFailure(navigation.owner, pending.id, code, std::move(pending.done));
    }
    void clearReadinessInvalidatedRoutes(const QString &extensionId)
    {
        for (auto it = readinessInvalidatedRoutes.begin(); it != readinessInvalidatedRoutes.end();) {
            if (it->session.extension == extensionId) it = readinessInvalidatedRoutes.erase(it);
            else ++it;
        }
    }
    bool sameCatalogueActionContext(const QUuid &routeId, const ExtensionCatalogue::Session &session,
                                    quint64 serial, bool detail) const
    {
        if (!serial) return false;
        const auto entryIt = entries.find(session.extension);
        if (entryIt == entries.end()) return false;
        const Entry &entry = entryIt->second;
        if (!entry.enabled || entry.opening || entry.removing
            || entry.generation != session.processGeneration
            || entry.approval.fingerprint != session.fingerprint
            || entry.binding != session.connection) {
            return false;
        }
        if (const auto route = catalogueRoutes.value(routeId)) {
            return route->session && *route->session == session
                && detail == (route->detailSerial != 0)
                && (detail ? route->detailSerial : route->pageSerial) == serial;
        }
        const auto it = readinessInvalidatedRoutes.constFind(routeId);
        if (it == readinessInvalidatedRoutes.cend()) return false;
        return it->session == session
            && detail == (it->detailSerial != 0)
            && (detail ? it->detailSerial : it->pageSerial) == serial;
    }
    void invalidateCatalogue(const Entry &entry, const QString &code, bool cancelWire = true,
                             bool preserveReadinessContext = false)
    {
        if (!preserveReadinessContext) {
            clearReadinessInvalidatedRoutes(entry.manifest.status.id);
        }
        for (const auto &route : std::as_const(catalogueRoutes)) {
            if (route->extension != entry.manifest.status.id) continue;
            route->page.reset();
            route->detail.reset();
        }
        for (auto *owner : catalogue.keys())
            if (catalogue.value(owner).session.extension == entry.manifest.status.id)
                abandonCatalogue(owner, code, cancelWire);
    }
    void serviceReadinessChanged(Entry &entry, const QString &capability)
    {
        if (capability == QStringLiteral("media.resolve")) {
            const auto readiness = explicitCapabilityReadiness(entry, capability);
            const QString connectionId = (readiness && readiness->connection)
                ? readiness->connection->id
                : (entry.binding ? entry.binding->id : QString{});
            if (!readiness || readiness->state == ExtensionReadiness::State::Ready) {
                entry.accountErrors.remove(QStringLiteral("media.resolve"));
                refreshServiceRouting(true);
                mediaResolver.notifySourceReadinessChanged(entry.manifest.status.id, connectionId, true, {}, {});
                return;
            }
            QString code;
            switch (readiness->state) {
            case ExtensionReadiness::State::NeedsSignIn:
                code = QStringLiteral("needs_sign_in");
                break;
            case ExtensionReadiness::State::Degraded:
                code = readiness->reason.isEmpty() ? QStringLiteral("degraded") : readiness->reason;
                break;
            case ExtensionReadiness::State::Unavailable:
                code = readiness->reason == QStringLiteral("storage_unavailable")
                    ? readiness->reason : QStringLiteral("unavailable");
                break;
            case ExtensionReadiness::State::Ready:
                break;
            }
            const auto pendingSpec = entry.speculativeResolves.values();
            for (const auto reqId : pendingSpec) cancel(reqId);
            if (readiness->state == ExtensionReadiness::State::NeedsSignIn)
                refreshServiceRouting(true);
            mediaResolver.notifySourceReadinessChanged(
                entry.manifest.status.id, connectionId, false, code, ExtensionProcess::publicReason(readiness->reason));
            return;
        }
        if (capability != ExtensionCatalogue::capability && capability != ExtensionArtwork::capability) return;
        const auto code = serviceReadiness(entry, capability);
        if (code.isEmpty()) {
            if (capability == ExtensionArtwork::capability && !pendingTrackThumbs.isEmpty()) {
                QTimer::singleShot(0, q, [this] { pumpPendingTrackThumbnails(); });
            }
            return;
        }
        if (capability == ExtensionCatalogue::capability) {
            invalidateCatalogue(entry, code, true, /*preserveReadinessContext=*/true);
        } else {
            failPendingTrackThumbs(entry.manifest.status.id);
            for (auto it = catalogueRoutes.cbegin(); it != catalogueRoutes.cend(); ++it) {
                auto &route = **it;
                if (route.extension != entry.manifest.status.id || !route.session) continue;
                for (auto *owner : {&route.pageOwner, &route.detailOwner}) {
                    const auto nav = catalogue.find(owner);
                    if (nav != catalogue.end()) {
                        nav->artwork.clear();
                        nav->artworkMediaItems.clear();
                    }
                }
                emit q->catalogueArtworkUpdated({it.key(), 0, {}, {}});
            }
            for (auto request : artwork.keys()) {
                const auto it = artwork.constFind(request);
                if (it != artwork.cend() && it->session.extension == entry.manifest.status.id) abandonArtwork(request, code);
            }
        }
    }
    void sendCatalogue(Entry &entry, CatalogueNavigation &navigation, QJsonObject params)
    {
        auto &pending = *navigation.pending;
        pending.wireReply.reset();
        entry.idleSince = now();
        // The process assigns a distinct wire id per page. Cancellation addresses
        // the single outstanding page by the original caller's request id.
        entry.process->request(pending.id, navigation.method, std::move(params), ExtensionCatalogue::Wire::deadlineMs,
            [this, key = navigation.owner.data(), generation = navigation.generation, requestId = pending.id](auto reply) {
                auto it = catalogue.find(key);
                if (it == catalogue.end() || it->generation != generation || !it->pending || it->pending->id != requestId) return;
                it->pending->wireReply.emplace(std::move(reply));
                QTimer::singleShot(0, q, [this, key, generation, requestId] { deliverCatalogue(key, generation, requestId); });
            });
    }
    void deliverCatalogue(QObject *owner, quint64 generation, Async::RequestId request)
    {
        using namespace ExtensionCatalogue;
        auto it = catalogue.find(owner);
        if (it == catalogue.end() || it->generation != generation || !it->pending || it->pending->id != request) return;
        auto pending = std::move(*it->pending);
        it->pending.reset();
        const auto session = it->session;
        auto *entry = find(session.extension);
        auto reason = serviceAdmission(entry, session.connection, capability);
        if (reason.isEmpty() && (entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint))
            reason = u"stale_connection"_s;
        if (!pending.wireReply->ok()) {
            const QString &wireCode = pending.wireReply->error.code;
            const bool sameLiveSession = entry && entry->enabled && !entry->opening && !entry->removing
                && entry->generation == session.processGeneration
                && entry->approval.fingerprint == session.fingerprint
                && entry->binding == session.connection;
            if (sameLiveSession && (wireCode == u"needs_sign_in"_s || wireCode == u"auth_expired"_s)) {
                reason = wireCode;
            } else if (reason.isEmpty()) {
                if (wireCode == u"stale_cursor"_s && !pending.replay && it->pagination.canRestart()) {
                    pending.replay.emplace();
                    pending.replayDeadline = QDeadlineTimer(60000);
                    auto params = it->params;
                    params.insert(u"refresh"_s, true);
                    it->pending.emplace(std::move(pending));
                    return sendCatalogue(*entry, *it, std::move(params));
                }
                reason = wireCode;
                if (reason == u"unknown_item"_s && !std::holds_alternative<Detail>(pending.query))
                    reason = u"invalid_catalogue_reply"_s;
            }
        }
        std::optional<Wire::Decoded> decoded;
        if (reason.isEmpty()) {
            decoded = Wire::decode(*pending.wireReply->value, pending.query);
            if (!decoded) reason = u"invalid_catalogue_reply"_s;
            else if (pending.replay) {
                using Step = Wire::QueueReplay::Step;
                const auto step = pending.replay->advance(it->pagination, *decoded);
                if (step == Step::Reject || pending.replayDeadline.hasExpired() || decoded->next == it->wireCursor) {
                    reason = u"stale_cursor"_s;
                    decoded.reset();
                } else if (step == Step::More) {
                    auto params = it->params;
                    params.insert(u"cursor"_s, decoded->next);
                    it->pending.emplace(std::move(pending));
                    return sendCatalogue(*entry, *it, std::move(params));
                } else {
                    it->pagination = std::move(pending.replay->fresh);
                }
            } else if (!(reason = it->pagination.accept(*decoded)).isEmpty()) decoded.reset();
        }
        if (decoded) {
            const auto routing = q->serviceRouting();
            const QString extId = entry->manifest.status.id;
            const auto recordProvenance = [&](const Item &item) {
                const auto &services = entry->manifest.status.services;
                if (!item.listing) return;
                if (effectiveExtensionScope(*routing, extId, item.source.reportedScope, item.source.ref,
                                            item.listing->source.ref.service)
                    != ObservationScope::Public) {
                    return;
                }
                if (!isPublicCatalogueListing(services, item)) return;
                Entry::CheckedPublicProvenance prov;
                prov.subjectRef = item.source.ref;
                prov.listingRef = item.listing->source.ref;
                prov.fields = item.fields;
                // Track-only medium_format never enters Recording catalogue evidence.
                prov.fields.mediumFormat = Absent{};
                if (auto *credits = std::get_if<QVector<Credit>>(&prov.fields.credits)) {
                    for (auto &credit : *credits) {
                        if (credit.artist
                            && (effectiveExtensionScope(*routing, extId, credit.artist->reportedScope, credit.artist->ref)
                                    != ObservationScope::Public
                                || !isPublicCatalogueArtist(services, *credit.artist))) {
                            credit.artist.reset();
                        }
                    }
                }
                if (auto *contributors = std::get_if<QVector<Contributor>>(&prov.fields.contributors)) {
                    for (auto &contributor : *contributors) {
                        if (contributor.artist
                            && (effectiveExtensionScope(*routing, extId, contributor.artist->reportedScope,
                                                        contributor.artist->ref)
                                    != ObservationScope::Public
                                || !isPublicCatalogueArtist(services, *contributor.artist))) {
                            contributor.artist.reset();
                        }
                    }
                }
                prov.supplier = item.supplier;
                prov.listingForm = item.listing->form;
                prov.listingQuality = item.listing->quality;
                prov.listingIdentifiers = item.listing->identifiers;
                const QString uri = MediaRef{extId, item.listing->source.ref.key}.toUri();
                if (uri.isEmpty()) return;
                const ExtensionTrackOwnerKey key{
                    uri, ObservationScope::Public, extId, {}};
                if (!entry->publicProvenance.contains(key)) {
                    constexpr qsizetype maxProvenanceEntries = 4096;
                    while (entry->publicProvenanceOrder.size() >= maxProvenanceEntries) {
                        const ExtensionTrackOwnerKey evicted = entry->publicProvenanceOrder.takeFirst();
                        entry->publicProvenance.remove(evicted);
                        QMutexLocker lock(&publicCache->mutex);
                        publicCache->checkedByOwnerKey.remove(evicted.cacheKey());
                    }
                    entry->publicProvenanceOrder.append(key);
                }
                QString checkedTitle;
                if (const auto *t = std::get_if<QString>(&prov.fields.title))
                    checkedTitle = plainText(*t);
                if (checkedTitle.isEmpty()) {
                    if (const auto *n = std::get_if<QString>(&prov.fields.name))
                        checkedTitle = plainText(*n);
                }
                qint64 checkedDurationMs = 0;
                if (const auto *dur = std::get_if<quint64>(&prov.fields.durationMs); dur && *dur > 0)
                    checkedDurationMs = static_cast<qint64>(*dur);
                {
                    QMutexLocker lock(&publicCache->mutex);
                    publicCache->checkedByOwnerKey.insert(key.cacheKey(), PublicExtensionMetadata{
                        checkedTitle,
                        checkedDurationMs,
                        true,
                    });
                }
                entry->publicProvenance.insert(key, std::move(prov));
            };
            if (const auto *page = std::get_if<Page>(&decoded->content)) {
                for (const auto &item : page->items) recordProvenance(item);
            } else {
                recordProvenance(std::get<Item>(decoded->content));
                for (const auto &child : decoded->detailItems) recordProvenance(child);
            }
        }
        if (decoded && entry->manifest.status.granted.contains(ExtensionArtwork::capability)) {
            const auto issue = [&](Item &item) {
                if (!item.artwork) return;
                item.artwork->handle = QUuid::createUuid();
                it->artwork.append(*item.artwork);
                if (item.isTrackLike() && !item.isBatchWrapper()) {
                    const QString bareItem = (item.listing && !item.listing->source.ref.key.isEmpty())
                        ? item.listing->source.ref.key
                        : item.source.ref.key;
                    if (!bareItem.isEmpty()) {
                        it->artworkMediaItems.insert(item.artwork->handle, bareItem);
                    }
                }
            };
            if (auto *page = std::get_if<Page>(&decoded->content)) {
                for (auto &item : page->items) issue(item);
            } else {
                issue(std::get<Item>(decoded->content));
                for (auto &child : decoded->detailItems) issue(child);
            }
        }
        Cursor detailNext;
        // Keep the last accepted cursor and artwork live across failed appends.
        if (decoded && decoded->next.isEmpty()) {
            it->cursor = {};
            it->wireCursor.clear();
        }
        if (decoded && !decoded->next.isEmpty()) {
            it->cursor = QUuid::createUuid();
            it->wireCursor = std::move(decoded->next);
            if (auto *page = std::get_if<Page>(&decoded->content)) page->next = it->cursor;
            else detailNext = it->cursor;
        } else if (it->artwork.isEmpty() && it->cursor.isNull()) {
            QObject::disconnect(it->destroyed);
            catalogue.erase(it);
        }
        if (!pending.done) return;
        if (!reason.isEmpty()) pending.done(catalogueFailure(request, std::move(reason)));
        else pending.done({request, 0, Async::Status::Ok, Result{
            session, std::move(decoded->content), decoded->retainedBytes, std::move(decoded->presentation),
            std::move(decoded->detailItems), detailNext, decoded->detailTotalCount, decoded->detailDynamic,
            std::move(decoded->collectionKind), std::move(decoded->ordering)}, {}});
    }
    Async::RequestId requestCatalogue(QObject &owner, const QString &id, const ExtensionConnectionRef &connection,
                                      ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done)
    {
        using namespace ExtensionCatalogue;
        Q_ASSERT(owner.thread() == q->thread());
        const auto requestId = ++nextRequest;
        const auto reject = [&](QString code) {
            postCatalogueFailure(&owner, requestId, std::move(code), std::move(done));
            return requestId;
        };
        const auto cursor = std::visit([](const auto &input) -> Cursor {
            if constexpr (requires { input.cursor; }) return input.cursor;
            return {};
        }, query);
        if (cursor.isNull()) abandonCatalogue(&owner, u"stale_navigation"_s);
        auto wire = Wire::encode(query, connection);
        if (!wire) return reject(u"invalid_catalogue_request"_s);
        auto *entry = find(id);
        if (const auto reason = serviceAdmission(entry, connection, capability); !reason.isEmpty()) return reject(reason);
        const Session session{id, entry->approval.fingerprint, entry->generation, connection};
        auto current = catalogue.find(&owner);
        const auto *detail = std::get_if<Detail>(&query);
        if (!cursor.isNull() && (current == catalogue.end() || current->pending || current->cursor != cursor
                || (detail && current->detailKind != detail->kind)
                || current->session != session || current->method != wire->method || current->params != wire->params))
            return reject(u"stale_cursor"_s);
        if (std::ranges::count_if(catalogue, [](const auto &nav) { return nav.pending.has_value(); }) >= Wire::maxPending
            || (current == catalogue.end() && catalogue.size() >= Wire::maxNavigations))
            return reject(u"extension_busy"_s);
        if (current == catalogue.end()) {
            auto destroyed = QObject::connect(&owner, &QObject::destroyed, q, [this, key = &owner] {
                abandonCatalogue(key, u"canceled"_s);
            });
            auto scope = wire->params;
            scope.remove(u"refresh"_s);
            current = catalogue.insert(&owner, {session, ++nextNavigation, &owner, destroyed, wire->method, std::move(scope),
                                                {}, {}, {}, {}, {}, detail ? std::optional(detail->kind) : std::nullopt, {}});
        } else {
            wire->params.insert(u"cursor"_s, current->wireCursor);
        }
        current->pending.emplace(CataloguePending{requestId, std::move(query), std::move(done), {}});
        sendCatalogue(*entry, *current, std::move(wire->params));
        return requestId;
    }
    void closeCatalogueRoute(const QUuid &key)
    {
        readinessInvalidatedRoutes.remove(key);
        const auto route = catalogueRoutes.take(key);
        if (!route) return;
        abandonCatalogue(&route->pageOwner, u"canceled"_s);
        abandonCatalogue(&route->detailOwner, u"canceled"_s);
        if (auto *entry = find(route->extension)) {
            entry->idleSince = now();
            syncMaintenanceTimer();
        }
    }
    void failCatalogueRoute(const QUuid &key, quint64 serial, const QString &code)
    {
        closeCatalogueRoute(key);
        emit q->catalogueUpdated({key, serial, catalogueFailure(0, code)});
    }
    static std::optional<QString> catalogueReadiness(const Entry &entry)
    {
        // A helper-wide failure can be shown while waiting for scoped readiness.
        const bool reported = std::ranges::any_of(entry.manifest.status.readiness, [&](const auto &ready) {
            return ready.capability == ExtensionCatalogue::capability
                && (ready.connection ? ready.connection == entry.binding
                                     : ready.state != ExtensionReadiness::State::Ready);
        });
        if (!reported) return {};
        return serviceReadiness(entry, ExtensionCatalogue::capability);
    }
    void advanceCatalogueRoute(const QUuid &key)
    {
        using namespace ExtensionCatalogue;
        const auto route = catalogueRoutes.value(key);
        if (!route) return;
        const auto fail = [&](const QString &code) { failCatalogueRoute(key, route->openingSerial, code); };
        auto *entry = find(route->extension);
        if (checkingFingerprints && entry && entry->approval.enabled) return;
        if (!entry || !entry->enabled || entry->approval.fingerprint != route->fingerprint
            || !entry->manifest.status.granted.contains(capability)
            || std::ranges::none_of(entry->manifest.status.destinations, [&](const auto &candidate) {
                return candidate.id == route->destination;
            })
            || !grantFor(entry->manifest, readApproval(settings.setting(approvalKey(route->extension)))).contains(capability))
            return fail(u"capability_denied"_s);
        if (route->session && (!live(*entry, route->session->processGeneration)
                || entry->binding != route->session->connection || entry->opening))
            return fail(u"stale_connection"_s);
        if (!eligible(*entry) || !entry->manifest.status.granted.contains(u"connections"_s))
            return fail(u"extension_unavailable"_s);
        if (!backlogsLoaded) {
            if (!error.isEmpty()) fail(u"extension_unavailable"_s);
            return;
        }
        const auto *row = currentConnection(*entry);
        if (!row || row->fingerprint != route->fingerprint) {
            return fail(route->account.isEmpty() ? u"needs_sign_in"_s : u"stale_connection"_s);
        }
        if (route->account.isEmpty()) route->account = row->status.ref.id;
        if (row->status.ref.id != route->account || entry->removing) return fail(u"stale_connection"_s);
        if (!route->processGeneration) {
            if (entry->process && entry->process->running() && entry->process->stopping()) return;
            if (!start(*entry, row->status.ref)) return fail(u"extension_unavailable"_s);
            route->processGeneration = entry->generation;
        }
        if (entry->generation != *route->processGeneration || !entry->process || !entry->process->running())
            return fail(u"extension_unavailable"_s);
        if (entry->reopenRejected) return fail(u"stale_connection"_s);
        if (!entry->process->ready() || entry->opening) return;
        const auto readiness = catalogueReadiness(*entry);
        if (!readiness) {
            if (!route->openingSerial) fail(u"extension_unavailable"_s);
            return;
        }
        if (!readiness->isEmpty()) {
            const auto savedSession = route->session;
            const auto savedPageSerial = route->pageSerial;
            const auto savedDetailSerial = route->detailSerial;
            fail(*readiness);
            if (savedSession) {
                if (readinessInvalidatedRoutes.size() >= 64) readinessInvalidatedRoutes.clear();
                readinessInvalidatedRoutes.insert(key, {*savedSession, savedPageSerial, savedDetailSerial});
            }
            return;
        }
        if (entry->binding != row->status.ref) return;
        if (route->openingSerial) {
            route->session = Session{route->extension, route->fingerprint, entry->generation, *entry->binding};
            route->deadline.stop();
            const auto serial = std::exchange(route->openingSerial, 0);
            if (route->initialDetail) {
                auto detail = std::exchange(route->initialDetail, std::nullopt);
                sendCatalogueRoute(key, *route, serial, std::move(*detail));
            } else {
                sendCatalogueRoute(key, *route, serial, Browse{route->destination, {}});
            }
        }
    }
    void openCatalogueRoute(const QUuid &key, quint64 serial, QString extension, QString destination,
                            std::optional<ExtensionCatalogue::Session> session = {},
                            std::optional<ExtensionCatalogue::Detail> detail = {})
    {
        using namespace ExtensionCatalogue;
        closeCatalogueRoute(key);
        const auto *entry = find(extension);
        if (!entry || catalogueRoutes.size() >= Wire::maxNavigations)
            return failCatalogueRoute(key, serial, u"capability_denied"_s);
        if (session && (!serviceAdmission(entry, session->connection, capability).isEmpty()
                || entry->generation != session->processGeneration || entry->approval.fingerprint != session->fingerprint))
            return failCatalogueRoute(key, serial, u"stale_connection"_s);
        auto route = std::make_shared<CatalogueRoute>();
        if (session) {
            route->account = session->connection.id;
            route->processGeneration = session->processGeneration;
            route->initialDetail = std::move(detail);
        }
        route->extension = std::move(extension);
        route->destination = std::move(destination);
        // A route opened during verification stays bound to the stored approval.
        route->fingerprint = entry->approval.fingerprint;
        route->openingSerial = serial;
        route->deadline.setSingleShot(true);
        QObject::connect(&route->deadline, &QTimer::timeout, q, [this, key, serial] {
            const auto current = catalogueRoutes.value(key);
            if (current && current->openingSerial == serial) failCatalogueRoute(key, serial, u"extension_unavailable"_s);
        }, Qt::QueuedConnection);
        route->deadline.start(Wire::deadlineMs);
        catalogueRoutes.insert(key, std::move(route));
        advanceCatalogueRoute(key);
    }
    void queryCatalogueRoute(const QUuid &key, quint64 serial, ExtensionCatalogue::Query query,
                             const QString &accountPin)
    {
        const auto route = catalogueRoutes.value(key);
        if (route && !accountPin.isEmpty()) {
            const auto connection = q->serviceRouting()->connectionForAccountPin(route->extension, accountPin);
            if (!connection || !route->session || route->session->connection.id != *connection) {
                emit q->catalogueUpdated({key, serial, catalogueFailure(0, u"needs_sign_in"_s)});
                return;
            }
        }
        if (!route || !route->session) {
            emit q->catalogueUpdated({key, serial, catalogueFailure(0, u"extension_unavailable"_s)});
            return;
        }
        advanceCatalogueRoute(key);
        if (catalogueRoutes.contains(key)) sendCatalogueRoute(key, *route, serial, std::move(query));
    }
    void sendCatalogueRoute(const QUuid &key, CatalogueRoute &route, quint64 serial, ExtensionCatalogue::Query query)
    {
        using namespace ExtensionCatalogue;
        const bool detail = std::holds_alternative<Detail>(query);
        const auto cursor = std::visit([](const auto &input) { return input.cursor; }, query);
        const bool append = !cursor.isNull();
        auto &slot = detail ? route.detail : route.page;
        auto &pending = detail ? route.pendingDetail : route.pendingPage;
        auto &activeSerial = detail ? route.detailSerial : route.pageSerial;
        if (const auto *browse = std::get_if<Browse>(&query); browse && browse->destination != route.destination) {
            emit q->catalogueUpdated({key, serial, catalogueFailure(0, u"invalid_catalogue_request"_s)});
            return;
        }
        if (append && (!slot || pending || cursor != (detail ? slot->detailNext : std::get<Page>(slot->content).next))) {
            emit q->catalogueUpdated({key, serial, catalogueFailure(0, u"stale_cursor"_s)});
            return;
        }
        if (!detail && !append) closeCatalogueDetail(route);
        const auto previousRequest = slot ? slot->request : 0;
        if (!append) {
            activeSerial = serial;
            slot.reset();
        } else if (activeSerial == serial) {
            // Observation requests also fence clients which reuse a serial.
            slot->request = 0;
        }
        pending = requestCatalogue(detail ? route.detailOwner : route.pageOwner, route.extension,
                         route.session->connection, std::move(query), [this, key, serial, detail, append, previousRequest](auto reply) {
            const auto active = catalogueRoutes.value(key);
            if (!active) return;
            auto &expected = detail ? active->pendingDetail : active->pendingPage;
            if (!expected || expected != reply.request) return;
            expected = 0;
            std::optional<Result> accumulated;
            if (reply.ok() && active->session != reply.value->session)
                reply = catalogueFailure(reply.request, u"stale_connection"_s);
            auto &checked = detail ? active->detail : active->page;
            if (append && !checked) reply = catalogueFailure(reply.request, u"stale_navigation"_s);
            if (reply.ok()) {
                (detail ? active->detailSerial : active->pageSerial) = serial;
                auto &delta = *reply.value;
                if (!append) {
                    checked.emplace(CatalogueRoute::Checked{delta, reply.request});
                } else {
                    checked->request = reply.request;
                    checked->retainedBytes += delta.retainedBytes;
                    checked->collectionKind = delta.collectionKind;
                    checked->ordering = delta.ordering;
                    const int offset = int(detail ? checked->detailItems.size() : std::get<Page>(checked->content).items.size());
                    // Delta row numbers are page-local. Action identifiers span the whole route.
                    auto absolute = delta.presentation.components;
                    const auto rebase = [&](auto &self, QVector<Component> &local, QVector<Component> &global) -> void {
                        for (qsizetype i = 0; i < local.size(); ++i) {
                            auto &c = global[i];
                            for (int &row : c.rows) row += offset;
                            if (!detail && c.subject) c.subject->row += offset;
                            if (!detail && c.actionRow >= 0) c.actionRow += offset;
                            if (c.kind == Component::Kind::Action) {
                                c.actionIndex += checked->actionCount;
                                local[i].actionIndex = c.actionIndex;
                            }
                            self(self, local[i].children, c.children);
                        }
                    };
                    rebase(rebase, delta.presentation.components, absolute);
                    checked->presentation.components += absolute;
                    if (detail) {
                        checked->detailItems += delta.detailItems;
                        checked->detailNext = delta.detailNext;
                        checked->detailTotalCount = delta.detailTotalCount;
                        checked->detailDynamic = delta.detailDynamic;
                    } else {
                        auto &previous = std::get<Page>(checked->content);
                        const auto &incoming = std::get<Page>(delta.content);
                        previous.items += incoming.items;
                        previous.next = incoming.next;
                        previous.totalCount = incoming.totalCount;
                    }
                    accumulated = *checked;
                }
                const auto count = [&](auto &self, const QVector<Component> &components) -> void {
                    for (const auto &component : components) {
                        checked->actionCount = std::max(checked->actionCount, component.actionIndex);
                        self(self, component.children);
                    }
                };
                count(count, delta.presentation.components);
            } else if (append && checked) {
                checked->request = previousRequest;
            }
            emit q->catalogueUpdated({key, serial, std::move(reply), std::move(accumulated)});
        });
    }
    void closeCatalogueDetail(CatalogueRoute &route)
    {
        route.detailSerial = 0;
        route.pendingDetail = 0;
        route.detail.reset();
        abandonCatalogue(&route.detailOwner, u"canceled"_s);
    }
    std::expected<const ExtensionCatalogue::Item *, ExtensionCatalogue::ObservationError>
    selectedCatalogueItem(const CatalogueRoute &route, const ExtensionCatalogue::ObservationSelection &selection)
    {
        using namespace ExtensionCatalogue;
        const bool detailChild = selection.row.has_value() && selection.serial != 0
            && route.pageSerial != selection.serial && route.detailSerial == selection.serial;
        const bool detail = !selection.row || detailChild;
        const auto &checked = detail ? route.detail : route.page;
        if (!route.session || !selection.serial || (detail ? route.detailSerial : route.pageSerial) != selection.serial
            || !checked || !selection.request || checked->request != selection.request)
            return std::unexpected(ObservationError{ObservationError::StaleSelection});
        const auto &session = *route.session;
        auto *entry = find(session.extension);
        if (!serviceAdmission(entry, session.connection, capability).isEmpty()
            || entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint)
            return std::unexpected(ObservationError{ObservationError::StaleSelection});

        const Item *item = nullptr;
        if (detailChild) {
            if (*selection.row >= 0 && *selection.row < checked->detailItems.size())
                item = &checked->detailItems.at(*selection.row);
        } else if (const auto *page = std::get_if<Page>(&checked->content); page && selection.row) {
            if (*selection.row >= 0 && *selection.row < page->items.size())
                item = &page->items.at(*selection.row);
        } else if (!selection.row) {
            item = std::get_if<Item>(&checked->content);
        }
        if (!item || item->source.ref != selection.expected.ref || item->kind != selection.expected.kind)
            return std::unexpected(ObservationError{ObservationError::SubjectMismatch});
        return item;
    }
    const ExtensionCatalogue::Artwork *routeArtwork(CatalogueRoute &route, const ExtensionArtwork::RouteRequest &request)
    {
        if (!route.session || !request.serial || (request.detail ? route.detailSerial : route.pageSerial) != request.serial)
            return nullptr;
        auto *entry = find(route.extension);
        const auto &session = *route.session;
        if (!serviceAdmission(entry, session.connection, ExtensionCatalogue::capability).isEmpty()
            || !artworkSessionAdmission(session).isEmpty()) return nullptr;
        const auto nav = catalogue.constFind(request.detail ? &route.detailOwner : &route.pageOwner);
        if (nav == catalogue.cend() || nav->session != session || request.handle.isNull()) return nullptr;
        const auto found = std::ranges::find(nav->artwork, request.handle, &ExtensionCatalogue::Artwork::handle);
        return found == nav->artwork.end() ? nullptr : &*found;
    }
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
    {
        using namespace ExtensionArtwork;
        if (!request.token) return;
        const bool rawMode = request.targetTier > 0;
        const int side = static_cast<int>(request.size);
        if (!rawMode && request.size != Size::Row && request.size != Size::Header && request.size != Size::Detail) {
            emit q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
            return;
        }
        const auto route = catalogueRoutes.value(request.route);
        const auto *descriptor = route ? routeArtwork(*route, request) : nullptr;
        if (!descriptor) {
            emit q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
            return;
        }
        if (rawMode) {
            request.cached.reset();
            auto &owner = request.detail ? route->detailOwner : route->pageOwner;
            const int targetSide = std::clamp(request.targetTier, 256, 1200);
            requestArtwork(owner, *route->session, *descriptor,
                [this, request = std::move(request)](auto reply) mutable {
                    const auto current = catalogueRoutes.value(request.route);
                    if (current) request.serial = request.detail ? current->detailSerial : current->pageSerial;
                    if (!reply.ok() || !reply.value || !current || !routeArtwork(*current, request)) {
                        emit q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
                        return;
                    }
                    emit q->catalogueArtworkUpdated({request.route, request.token, {}, {},
                        std::move(reply.value->image.encoded), std::move(reply.value->image.sha256),
                        std::move(reply.value->image.resolvedRef), reply.value->image.provisional});
                },
                std::nullopt, targetSide);
            return;
        }
        const auto key = cacheKey(*route->session, *descriptor, request.size);
        if (key && request.cached && request.cached->key == *key && request.cached->rgba.size() == side * side * 4) {
            emit q->catalogueArtworkUpdated({request.route, request.token, std::move(request.cached->rgba), {}});
            return;
        }
        request.cached.reset();
        auto &owner = request.detail ? route->detailOwner : route->pageOwner;
        const auto size = request.size;
        requestArtwork(owner, *route->session, *descriptor, [this, request = std::move(request), key](auto reply) mutable {
            const auto current = catalogueRoutes.value(request.route);
            // A successful append keeps handles live under the newest serial.
            if (current) request.serial = request.detail ? current->detailSerial : current->pageSerial;
            if (!reply.ok() || !current || !routeArtwork(*current, request)) {
                emit q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
                return;
            }
            emit q->catalogueArtworkUpdated({request.route, request.token, std::move(reply.value->image.rendition), key});
        }, size);
    }
    QString artworkSessionAdmission(const ExtensionCatalogue::Session &session)
    {
        auto *entry = find(session.extension);
        const auto code = serviceAdmission(entry, session.connection, ExtensionArtwork::capability);
        if (!code.isEmpty()) return code;
        if (entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint)
            return u"stale_connection"_s;
        return {};
    }
    std::optional<PlaybackArtwork> checkedPlaybackArtwork()
    {
        if (shuttingDown) return {};
        const auto *source = player ? player->currentServiceArtworkSource() : nullptr;
        if (!source || source->connectionId.isEmpty()) return {};
        auto *entry = find(source->extensionId);
        if (!entry) return {};
        ExtensionCatalogue::Session session{source->extensionId, entry->approval.fingerprint, source->processGeneration,
            {source->connectionId, source->connectionGeneration}};
        if (!artworkSessionAdmission(session).isEmpty()) return {};
        const auto &art = source->artwork;
        ExtensionCatalogue::Artwork descriptor{art.ref,
            art.sha256.isEmpty() ? std::nullopt : std::optional{QByteArray::fromHex(art.sha256.toLatin1())},
            art.width ? std::optional{art.width} : std::nullopt, art.height ? std::optional{art.height} : std::nullopt,
            {}};
        return PlaybackArtwork{std::move(session), std::move(descriptor), source->queueOccurrenceId};
    }
    static QByteArray scaleRgbaSquare(const QByteArray &src, int srcSide, int dstSide)
    {
        if (srcSide <= 0 || dstSide <= 0 || src.size() != srcSide * srcSide * 4) return {};
        if (dstSide == srcSide) return src;
        QByteArray out(dstSide * dstSide * 4, Qt::Uninitialized);
        const auto *sp = reinterpret_cast<const unsigned char *>(src.constData());
        auto *dp = reinterpret_cast<unsigned char *>(out.data());
        for (int dy = 0; dy < dstSide; ++dy) {
            const int sy0 = (dy * srcSide) / dstSide;
            const int sy1 = std::max(sy0 + 1, ((dy + 1) * srcSide) / dstSide);
            for (int dx = 0; dx < dstSide; ++dx) {
                const int sx0 = (dx * srcSide) / dstSide;
                const int sx1 = std::max(sx0 + 1, ((dx + 1) * srcSide) / dstSide);
                quint64 r = 0, g = 0, b = 0, a = 0, cnt = 0;
                for (int sy = sy0; sy < sy1 && sy < srcSide; ++sy) {
                    const int rowOff = sy * srcSide * 4;
                    for (int sx = sx0; sx < sx1 && sx < srcSide; ++sx) {
                        const int off = rowOff + sx * 4;
                        r += sp[off + 0];
                        g += sp[off + 1];
                        b += sp[off + 2];
                        a += sp[off + 3];
                        ++cnt;
                    }
                }
                const int doff = (dy * dstSide + dx) * 4;
                if (cnt > 0) {
                    dp[doff + 0] = static_cast<unsigned char>((r + cnt / 2) / cnt);
                    dp[doff + 1] = static_cast<unsigned char>((g + cnt / 2) / cnt);
                    dp[doff + 2] = static_cast<unsigned char>((b + cnt / 2) / cnt);
                    dp[doff + 3] = static_cast<unsigned char>((a + cnt / 2) / cnt);
                } else {
                    dp[doff + 0] = dp[doff + 1] = dp[doff + 2] = dp[doff + 3] = 0;
                }
            }
        }
        return out;
    }
    bool matchesPlaybackCover(const QString &extId, const QString &connId, const QString &artRef) const
    {
        return playbackCover
            && playbackCover->session.extension == extId
            && playbackCover->session.connection.id == connId
            && playbackCover->descriptor.ref == artRef;
    }
    void deliverSinglePlaybackThumb(const PlaybackArtwork &cover, ExtensionArtwork::Size size,
                                    const QString &sha256Hex, QVector<TrackThumbCallback> callbacks)
    {
        constexpr int srcSide = static_cast<int>(ExtensionArtwork::playbackSize);
        const int dstSide = static_cast<int>(size);
        QByteArray scaled = scaleRgbaSquare(playbackCoverRgba, srcSide, dstSide);
        std::optional<ExtensionArtwork::CacheKey> admission;
        if (scaled.size() == dstSide * dstSide * 4) {
            ExtensionCatalogue::Artwork verified = cover.descriptor;
            if (!verified.sha256 && playbackCoverSha256 && playbackCoverSha256->size() == 32) {
                verified.sha256 = playbackCoverSha256;
            }
            if (!verified.sha256 && sha256Hex.size() == 64) {
                const QByteArray decoded = QByteArray::fromHex(sha256Hex.toLatin1());
                if (decoded.size() == 32) verified.sha256 = decoded;
            }
            admission = ExtensionArtwork::cacheKey(cover.session, verified, size);
        }
        for (auto &cb : callbacks) {
            if (cb) {
                QTimer::singleShot(0, q, [cb = std::move(cb), scaled, dstSide, admission]() mutable {
                    cb(scaled, scaled.isEmpty() ? 0 : dstSide, admission,
                       scaled.isEmpty() ? QStringLiteral("decode_failed") : QString{});
                });
            }
        }
    }
    void deliverPlaybackThumbWaiters(const PlaybackArtwork &cover)
    {
        if (playbackCoverThumbWaiters.isEmpty()) return;
        auto waiters = std::exchange(playbackCoverThumbWaiters, {});
        for (auto &w : waiters) {
            deliverSinglePlaybackThumb(cover, w.size, w.sha256Hex, std::move(w.callbacks));
        }
    }
    void failPlaybackThumbWaiters(const QString &code)
    {
        if (playbackCoverThumbWaiters.isEmpty()) return;
        auto waiters = std::exchange(playbackCoverThumbWaiters, {});
        for (auto &w : waiters) {
            for (auto &cb : w.callbacks) {
                if (cb) {
                    QTimer::singleShot(0, q, [cb = std::move(cb), code]() mutable {
                        cb({}, 0, {}, code);
                    });
                }
            }
        }
    }
    void refreshPlaybackArtwork()
    {
        auto checked = checkedPlaybackArtwork();
        if (checked == playbackCover) return;
        const bool hadWaitingCover = !waitingPlaybackCover.isNull();
        waitingPlaybackCover = {};
        playbackCoverOfferFresh = false;
        playbackCoverRgba.clear();
        playbackCoverSha256.reset();
        playbackCoverFailureCode.clear();
        failPlaybackThumbWaiters(u"canceled"_s);
        playbackCover = std::move(checked);
        playbackOffer = playbackCover
            ? ExtensionArtwork::PlaybackOffer{QUuid::createUuid(), ExtensionArtwork::cacheKey(
                playbackCover->session, playbackCover->descriptor, ExtensionArtwork::playbackSize)}
            : ExtensionArtwork::PlaybackOffer{};
        if (const auto pending = std::exchange(playbackCoverRequest, 0)) abandonArtwork(pending, u"canceled"_s);
        if (playbackCover) {
            playbackCoverOfferFresh = true;
            const QUuid offerHandle = playbackOffer.handle;
            QTimer::singleShot(50, q, [this, offerHandle] {
                if (shuttingDown || playbackOffer.handle != offerHandle || !playbackCoverOfferFresh) return;
                playbackCoverOfferFresh = false;
                if (playbackCover && playbackCoverRequest == 0 && waitingPlaybackCover.isNull()
                    && playbackCoverRgba.isEmpty() && !playbackCoverThumbWaiters.isEmpty()) {
                    auto waiters = std::exchange(playbackCoverThumbWaiters, {});
                    const qint64 deadlineMs = QDateTime::currentMSecsSinceEpoch() + 15000;
                    for (auto &w : waiters) {
                        const QString k = playbackCover->session.extension + QLatin1Char('|')
                            + playbackCover->session.connection.id + QLatin1Char('|')
                            + playbackCover->descriptor.ref + QLatin1Char('|')
                            + QString::number(static_cast<int>(w.size));
                        PendingTrackThumb job;
                        job.key = k;
                        job.extensionId = playbackCover->session.extension;
                        job.connectionId = playbackCover->session.connection.id;
                        job.artworkRef = playbackCover->descriptor.ref;
                        job.sha256Hex = std::move(w.sha256Hex);
                        job.size = w.size;
                        job.deadlineMs = deadlineMs;
                        job.callbacks = std::move(w.callbacks);
                        pendingTrackThumbs.append(std::move(job));
                    }
                    pumpPendingTrackThumbnails();
                }
            });
        }
        emit q->playbackArtworkChanged();
        if (hadWaitingCover && !pendingTrackThumbs.isEmpty()) {
            QTimer::singleShot(0, q, [this] { pumpPendingTrackThumbnails(); });
        }
    }
    bool ownsPlaybackArtwork(QUuid handle)
    {
        return playbackCover && handle == playbackOffer.handle && checkedPlaybackArtwork() == playbackCover;
    }
    void requestPlaybackArtwork(QUuid handle, std::optional<ExtensionArtwork::CachedRendition> cached)
    {
        using namespace ExtensionArtwork;
        playbackCoverOfferFresh = false;
        if (!ownsPlaybackArtwork(handle) || playbackCoverRequest) {
            if (waitingPlaybackCover.isNull() && !pendingTrackThumbs.isEmpty()) {
                QTimer::singleShot(0, q, [this] { pumpPendingTrackThumbnails(); });
            }
            return;
        }
        waitingPlaybackCover = {};
        const auto key = playbackOffer.key;
        constexpr int side = static_cast<int>(playbackSize);
        if (key && cached && cached->key == *key && cached->rgba.size() == side * side * 4) {
            playbackCoverRgba = cached->rgba;
            playbackCoverSha256 = playbackCover->descriptor.sha256;
            deliverPlaybackThumbWaiters(*playbackCover);
            emit q->playbackArtworkReady({handle, std::move(cached->rgba), {},
                                          playbackCover->session.extension, playbackCover->session.connection.id});
            if (!pendingTrackThumbs.isEmpty()) {
                QTimer::singleShot(0, q, [this] { pumpPendingTrackThumbnails(); });
            }
            return;
        }
        const auto cover = *playbackCover;
        const QString thumbKey = cover.session.extension + QLatin1Char('|')
            + cover.session.connection.id + QLatin1Char('|')
            + cover.descriptor.ref + QLatin1Char('|')
            + QString::number(static_cast<int>(playbackSize));
        if (auto activeIt = activeTrackThumbCallbacks.find(thumbKey); activeIt != activeTrackThumbCallbacks.end()) {
            const auto reqId = ++nextRequest;
            playbackCoverRequest = reqId;
            activeIt.value().append([this, reqId, handle, key, cover](QByteArray rgba, int outSide,
                                                                      std::optional<ExtensionArtwork::CacheKey> admission,
                                                                      QString errCode) {
                if (playbackCoverRequest == reqId) playbackCoverRequest = 0;
                if (!ownsPlaybackArtwork(handle)) return;
                if (outSide == side && rgba.size() == side * side * 4) {
                    playbackCoverRgba = rgba;
                    playbackCoverSha256 = cover.descriptor.sha256;
                    playbackCoverFailureCode.clear();
                    deliverPlaybackThumbWaiters(cover);
                    emit q->playbackArtworkReady({handle, std::move(rgba), admission ? admission : key,
                                                  cover.session.extension, cover.session.connection.id});
                } else {
                    const QString code = errCode.isEmpty() ? QStringLiteral("fetch_failed") : errCode;
                    playbackCoverFailureCode = code;
                    failPlaybackThumbWaiters(code);
                }
            });
            return;
        }
        if (artwork.size() >= ExtensionArtwork::maxPending) {
            waitingPlaybackCover = handle;
            return;
        }
        auto descriptor = cover.descriptor;
        descriptor.handle = handle;
        const auto request = ++nextRequest;
        playbackCoverRequest = request;
        fetchArtwork(request, *q, ArtworkKind::Playback, {}, cover.session, descriptor, [this, handle, key, cover](auto reply) {
            if (reply.request == playbackCoverRequest) playbackCoverRequest = 0;
            if (reply.ok() && reply.value && ownsPlaybackArtwork(handle)) {
                std::optional<ExtensionArtwork::CacheKey> admission = key;
                ExtensionCatalogue::Artwork verified = cover.descriptor;
                if (!verified.sha256 && reply.value->image.sha256.size() == 32) {
                    verified.sha256 = reply.value->image.sha256;
                }
                if (!admission && verified.sha256) {
                    admission = ExtensionArtwork::cacheKey(cover.session, verified, playbackSize);
                }
                if (verified.sha256 && verified.sha256->size() == 32) {
                    emit q->trackThumbnailVerified(cover.session.extension, cover.descriptor.ref,
                                                   QString::fromLatin1(verified.sha256->toHex()));
                }
                playbackCoverRgba = reply.value->image.rendition;
                playbackCoverSha256 = verified.sha256;
                playbackCoverFailureCode.clear();
                deliverPlaybackThumbWaiters(cover);
                emit q->playbackArtworkReady({handle, std::move(reply.value->image.rendition), admission,
                                              cover.session.extension, cover.session.connection.id});
            } else if (ownsPlaybackArtwork(handle)) {
                const QString code = reply.error.code.isEmpty() ? QStringLiteral("fetch_failed") : reply.error.code;
                playbackCoverFailureCode = code;
                failPlaybackThumbWaiters(code);
            }
        }, playbackSize);
    }
    static void postArtworkFailure(ExtensionHost *host, QPointer<QObject> owner, Async::RequestId request,
                                   QString code, ExtensionArtwork::Reply done)
    {
        if (!owner || !done) return;
        const auto status = code == u"canceled"_s ? Async::Status::Canceled
            : (code == u"stale_connection"_s || code == u"stale_navigation"_s)
                ? Async::Status::Superseded : Async::Status::Failed;
        QTimer::singleShot(0, host, [owner, request, status, code = std::move(code), done = std::move(done)]() mutable {
            if (owner) done({request, 0, status, {}, {std::move(code), u"Artwork request did not complete"_s}});
        });
    }
    void abandonArtwork(Async::RequestId request, const QString &code, bool cancelWire = true)
    {
        auto it = artwork.find(request);
        if (it == artwork.end() || !it->done || it->permit->canceled) return;
        it->permit->canceled = true;
        it->timer->stop();
        it->timer->deleteLater();
        const auto *entry = find(it->session.extension);
        const bool sameProcess = entry && entry->generation == it->session.processGeneration;
        if (it->worker && it->rendition) it->cancellation = code;
        else finishArtworkFailure(it, code);
        if (cancelWire && sameProcess && entry->process) entry->process->cancel(request);
    }
    void failTrackThumbJob(PendingTrackThumb &job, const QString &code)
    {
        for (auto &cb : job.callbacks) {
            if (cb) QTimer::singleShot(0, q, [cb = std::move(cb), code]() mutable {
                cb({}, 0, {}, code);
            });
        }
        for (auto &w : job.rawCallbacks) {
            if (w.callback) QTimer::singleShot(0, q, [cb = std::move(w.callback), code]() mutable {
                cb({}, code);
            });
        }
    }
    void failPendingTrackThumbs(const QString &extensionId)
    {
        if (pendingTrackThumbs.isEmpty()) return;
        QVector<PendingTrackThumb> remaining;
        remaining.reserve(pendingTrackThumbs.size());
        for (auto &job : pendingTrackThumbs) {
            if (job.extensionId == extensionId) {
                failTrackThumbJob(job, QStringLiteral("extension_unavailable"));
            } else {
                remaining.append(std::move(job));
            }
        }
        pendingTrackThumbs = std::move(remaining);
    }
    void pumpPendingTrackThumbnails()
    {
        using namespace ExtensionArtwork;
        if (shuttingDown || !waitingPlaybackCover.isNull()) return;
        constexpr int bulkLimit = std::max(1, ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots);
        qsizetype idx = 0;
        while (idx < pendingTrackThumbs.size() && artwork.size() < ExtensionArtwork::maxPending) {
            // Reserve 2 slots for P0/P1 (Playback / Catalogue / highPriority track art).
            if (!pendingTrackThumbs.at(idx).highPriority && artwork.size() >= bulkLimit) {
                ++idx;
                continue;
            }
            const QString extId = pendingTrackThumbs.at(idx).extensionId;
            auto *entry = find(extId);
            const bool startingOrRunning = entry && entry->enabled && !entry->blocked && !entry->removing
                && entry->manifest.status.granted.contains(ExtensionArtwork::capability)
                && entry->process && entry->process->running();
            if (!startingOrRunning) {
                PendingTrackThumb job = pendingTrackThumbs.takeAt(idx);
                failTrackThumbJob(job, QStringLiteral("extension_unavailable"));
                continue;
            }
            if (!entry->binding) {
                ++idx;
                continue;
            }
            const ExtensionConnectionRef conn = *entry->binding;
            if (conn.id != pendingTrackThumbs.at(idx).connectionId) {
                auto job = pendingTrackThumbs.takeAt(idx);
                failTrackThumbJob(job, QStringLiteral("stale_connection"));
                continue;
            }
            ExtensionCatalogue::Session session{extId, entry->approval.fingerprint, entry->generation, conn};
            const QString admissionErr = artworkSessionAdmission(session);
            if (!admissionErr.isEmpty()) {
                const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
                    [&](const ExtensionReadiness &r) {
                        return r.capability == ExtensionArtwork::capability
                            && (!r.connection || *r.connection == conn);
                    });
                // Keep queued while the helper finishes handshake and reports resource.fetch readiness.
                if (admissionErr == u"extension_unavailable"_s
                    || (admissionErr == u"unavailable"_s && !hasArtworkReadiness)) {
                    ++idx;
                    continue;
                }
                PendingTrackThumb job = pendingTrackThumbs.takeAt(idx);
                failTrackThumbJob(job, admissionErr);
                continue;
            }
            PendingTrackThumb job = pendingTrackThumbs.takeAt(idx);
            if (job.rawBytesMode) {
                if (activeRawArtworkCallbacks.contains(job.key)) {
                    auto &waiters = *activeRawArtworkCallbacks[job.key];
                    for (auto &cb : job.rawCallbacks) waiters.append(std::move(cb));
                    continue;
                }
                std::optional<QByteArray> shaOpt;
                if (job.sha256Hex.size() == 64) {
                    const QByteArray decoded = QByteArray::fromHex(job.sha256Hex.toLatin1());
                    if (decoded.size() == 32) shaOpt = decoded;
                }
                ExtensionCatalogue::Artwork descriptor{job.artworkRef, shaOpt, std::nullopt, std::nullopt, QUuid::createUuid()};
                auto waiters = std::make_shared<QVector<RawArtworkWaiter>>(std::move(job.rawCallbacks));
                activeRawArtworkCallbacks.insert(job.key, waiters);
                const auto req = ++nextRequest;
                const int targetSide = std::clamp(job.targetTier > 0 ? job.targetTier : 256, 256, 1200);
                const QString rawKey = job.key;
                fetchArtwork(req, *q, ArtworkKind::TrackThumbnail, {}, session, descriptor,
                    [this, rawKey, waiters](auto reply) mutable {
                        // A withdrawn group may have been replaced under the same locator.
                        if (activeRawArtworkCallbacks.value(rawKey) != waiters) return;
                        activeRawArtworkCallbacks.remove(rawKey);
                        auto callbacks = std::move(*waiters);
                        ExtensionArtwork::VerifiedBytes out;
                        QString errCode;
                        if (reply.ok() && reply.value && !reply.value->image.encoded.isEmpty()) {
                            out.encoded = std::move(reply.value->image.encoded);
                            out.sha256 = std::move(reply.value->image.sha256);
                            out.mime = std::move(reply.value->image.mime);
                            out.width = reply.value->image.width;
                            out.height = reply.value->image.height;
                            out.resolvedRef = std::move(reply.value->image.resolvedRef);
                            out.provisional = reply.value->image.provisional;
                        } else if (!reply.ok()) {
                            errCode = reply.error.code.isEmpty() ? QStringLiteral("fetch_failed") : reply.error.code;
                        } else {
                            errCode = QStringLiteral("decode_failed");
                        }
                        for (auto &w : callbacks) {
                            if (w.callback) w.callback(out, errCode);
                        }
                    },
                    std::nullopt, targetSide, job.mediaItem);
                continue;
            }
            if (static_cast<int>(job.size) <= static_cast<int>(ExtensionArtwork::playbackSize)
                && matchesPlaybackCover(extId, conn.id, job.artworkRef)) {
                if (!playbackCoverRgba.isEmpty()) {
                    deliverSinglePlaybackThumb(*playbackCover, job.size, job.sha256Hex, std::move(job.callbacks));
                    continue;
                }
                if (!playbackCoverFailureCode.isEmpty()) {
                    const QString code = playbackCoverFailureCode;
                    for (auto &cb : job.callbacks) {
                        if (cb) QTimer::singleShot(0, q, [cb = std::move(cb), code]() mutable {
                            cb({}, 0, {}, code);
                        });
                    }
                    continue;
                }
                if (playbackCoverRequest != 0 || !waitingPlaybackCover.isNull() || playbackCoverOfferFresh) {
                    playbackCoverThumbWaiters.append({job.size, std::move(job.sha256Hex), std::move(job.callbacks)});
                    continue;
                }
            }
            if (activeTrackThumbCallbacks.contains(job.key)) {
                auto &waiters = activeTrackThumbCallbacks[job.key];
                for (auto &cb : job.callbacks) waiters.append(std::move(cb));
                continue;
            }
            std::optional<QByteArray> shaOpt;
            if (job.sha256Hex.size() == 64) {
                const QByteArray decoded = QByteArray::fromHex(job.sha256Hex.toLatin1());
                if (decoded.size() == 32) shaOpt = decoded;
            }
            ExtensionCatalogue::Artwork descriptor{job.artworkRef, shaOpt, std::nullopt, std::nullopt, QUuid::createUuid()};
            activeTrackThumbCallbacks.insert(job.key, std::move(job.callbacks));
            const auto req = ++nextRequest;
            const Size size = job.size;
            const int side = static_cast<int>(size);
            const QString thumbKey = job.key;
            fetchArtwork(req, *q, ArtworkKind::TrackThumbnail, {}, session, descriptor, [this, thumbKey, session, descriptor, size, side](auto reply) mutable {
                auto callbacks = activeTrackThumbCallbacks.take(thumbKey);
                QByteArray rgba;
                int outSide = 0;
                std::optional<ExtensionArtwork::CacheKey> admission;
                QString errCode;
                if (reply.ok() && reply.value && reply.value->image.rendition.size() == side * side * 4) {
                    rgba = std::move(reply.value->image.rendition);
                    outSide = side;
                    ExtensionCatalogue::Artwork verified = descriptor;
                    if (!verified.sha256 && reply.value->image.sha256.size() == 32) {
                        verified.sha256 = reply.value->image.sha256;
                    }
                    if (verified.sha256 && verified.sha256->size() == 32) {
                        emit q->trackThumbnailVerified(session.extension, descriptor.ref,
                                                       QString::fromLatin1(verified.sha256->toHex()));
                    }
                    admission = ExtensionArtwork::cacheKey(session, verified, size);
                } else if (!reply.ok()) {
                    errCode = reply.error.code.isEmpty() ? QStringLiteral("fetch_failed") : reply.error.code;
                } else {
                    errCode = QStringLiteral("decode_failed");
                }
                for (auto &cb : callbacks) {
                    if (cb) cb(rgba, outSide, admission, errCode);
                }
            }, size);
        }
    }
    void releaseArtworkSlot(QHash<Async::RequestId, ArtworkPending>::iterator it)
    {
        const bool awaiting = it->awaitingFetch;
        const auto session = it->session;
        artwork.erase(it);
        if (awaiting && !shuttingDown) {
            QTimer::singleShot(0, q, [this, session] { dispatchPinnedArtwork(session); });
        }
        if (!waitingPlaybackCover.isNull()) {
            QTimer::singleShot(0, q, [this] {
                if (!shuttingDown && !waitingPlaybackCover.isNull())
                    requestPlaybackArtwork(std::exchange(waitingPlaybackCover, {}), {});
            });
            return;
        }
        if (!pendingTrackThumbs.isEmpty()) {
            QTimer::singleShot(0, q, [this] { pumpPendingTrackThumbnails(); });
        }
    }
    void finishArtworkFailure(QHash<Async::RequestId, ArtworkPending>::iterator it, QString code)
    {
        const auto request = it.key();
        auto done = std::move(it->done);
        const auto owner = it->rendition ? QPointer<QObject>(q) : it->owner;
        if (!it->worker) releaseArtworkSlot(it);
        postArtworkFailure(q, owner, request, std::move(code), std::move(done));
    }
    void abandonNavigationArtwork(QObject *owner, const QString &code, bool cancelWire = true)
    {
        for (auto request : artwork.keys()) {
            const auto it = artwork.constFind(request);
            if (it != artwork.cend() && it->key == owner) abandonArtwork(request, code, cancelWire);
        }
    }
    QString artworkAdmission(const ArtworkPending &pending)
    {
        if (!pending.owner) return u"stale_navigation"_s;
        switch (pending.kind) {
        case ArtworkKind::Catalogue: {
            if (!pending.navigation) return u"stale_navigation"_s;
            const auto current = catalogue.constFind(pending.key);
            if (current == catalogue.cend() || current->generation != *pending.navigation)
                return u"stale_navigation"_s;
            break;
        }
        case ArtworkKind::Playback:
            if (!ownsPlaybackArtwork(pending.descriptor.handle))
                return u"stale_connection"_s;
            break;
        case ArtworkKind::TrackThumbnail: {
            auto *entry = find(pending.session.extension);
            if (!entry || !entry->binding || *entry->binding != pending.session.connection)
                return u"stale_connection"_s;
            break;
        }
        }
        if (pending.permit->deadline.hasExpired()) return u"timeout"_s;
        return artworkSessionAdmission(pending.session);
    }
    template<class Work, class Done>
    void runArtworkWorker(Async::RequestId request, ArtworkPending &pending, Work work, Done done)
    {
        using Output = std::invoke_result_t<Work>;
        pending.worker = true;
        auto *watch = new QFutureWatcher<Output>(q);
        QObject::connect(watch, &QFutureWatcher<Output>::finished, q, [this, request, watch, done = std::move(done)] {
            watch->deleteLater();
            auto result = watch->future().takeResult();
            auto it = artwork.find(request);
            it->worker = false;
            if (!it->done || !it->cancellation.isEmpty()) {
                if (it->done) finishArtworkFailure(it, it->cancellation);
                else releaseArtworkSlot(it);
                if (shuttingDown) checkShutdown();
                return;
            }
            auto code = artworkAdmission(*it);
            if (!code.isEmpty()) abandonArtwork(request, code);
            else done(request, *it, std::move(result));
        });
        watch->setFuture(QtConcurrent::run(&artworkWorker, std::move(work)));
    }
    void artworkWireRequest(Async::RequestId request, const ArtworkPending &pending, const QString &method,
                            QJsonObject params)
    {
        auto *entry = find(pending.session.extension);
        entry->process->request(request, method, std::move(params), static_cast<int>(pending.permit->deadline.remainingTime()),
            [this, request](auto reply) {
                QTimer::singleShot(0, q, [this, request, reply = std::move(reply)]() mutable {
                    artworkWireReply(request, std::move(reply));
                });
            });
    }
    // Root checks run concurrently. Only initial dispatch is ordered, never
    // provider replies, verification or delivery. Playback bypasses this queue.
    void dispatchPinnedArtwork(ExtensionCatalogue::Session session)
    {
        if (shuttingDown) return;
        auto ids = artwork.keys();
        std::sort(ids.begin(), ids.end());
        for (const auto id : ids) {
            auto it = artwork.find(id);
            if (it == artwork.end() || !it->awaitingFetch || !it->done || it->permit->canceled
                || it->kind == ArtworkKind::Playback || it->session != session) continue;
            if (!it->root) break;
            const auto reason = artworkAdmission(*it);
            if (!reason.isEmpty()) abandonArtwork(id, reason, false);
            else sendArtworkFetch(id, *it);
        }
    }
    void artworkRootReady(Async::RequestId id, ArtworkPending &job, std::shared_ptr<const ExtensionArtwork::Root> root)
    {
        job.root = std::move(root);
        if (job.kind == ArtworkKind::Playback) sendArtworkFetch(id, job);
        else dispatchPinnedArtwork(job.session);
    }
    void sendArtworkFetch(Async::RequestId id, ArtworkPending &job)
    {
        job.awaitingFetch = false;
        auto params = job.session.connection.toJson();
        params.insert(u"ticket"_s, job.ticket);
        if (!job.descriptor.ref.isEmpty()) {
            params.insert(u"ref"_s, job.descriptor.ref);
        }
        if (!job.mediaItem.isEmpty()) {
            params.insert(u"item"_s, job.mediaItem);
        }
        int requestedTargetSide = 0;
        if (job.targetSide > 0) {
            requestedTargetSide = std::clamp(job.targetSide, 256, 1200);
        } else if (job.rendition) {
            requestedTargetSide = std::clamp(static_cast<int>(*job.rendition), 256, 1200);
        }
        job.requestedTargetSide = requestedTargetSide;
        if (requestedTargetSide > 0) {
            params.insert(u"target_side"_s, requestedTargetSide);
        }
        artworkWireRequest(id, job, ExtensionArtwork::capability, std::move(params));
    }
    void artworkWireReply(Async::RequestId request, Async::Result<QJsonObject> reply)
    {
        auto it = artwork.find(request);
        if (it == artwork.end() || !it->done || it->permit->canceled) return;
        auto &pending = *it;
        auto code = artworkAdmission(pending);
        if (code.isEmpty() && !reply.ok()) code = reply.error.code;
        if (!code.isEmpty()) {
            abandonArtwork(request, code);
            return;
        }
        auto file = ExtensionArtwork::stagedFile(*reply.value, pending.ticket, code);
        if (!file) {
            abandonArtwork(request, code);
            return;
        }
        QString replyRef;
        if (const auto refVal = reply.value->value(u"ref"_s); !refVal.isUndefined() && !refVal.isNull()) {
            if (!refVal.isString()) {
                abandonArtwork(request, u"invalid_resource_reply"_s);
                return;
            }
            replyRef = refVal.toString().trimmed();
            if (replyRef.size() > 512 || replyRef.toUtf8().size() > 512
                || replyRef.contains(QChar::Null) || replyRef.contains(u"://"_s)) {
                abandonArtwork(request, u"invalid_resource_reply"_s);
                return;
            }
        }
        const auto provVal = reply.value->value(u"provisional"_s);
        const bool replyProvisional = provVal.isBool() && provVal.toBool();
        const bool refChangedByExtension = !replyRef.isEmpty() && replyRef != pending.descriptor.ref;
        pending.replyResolvedRef = replyRef.isEmpty() ? pending.descriptor.ref : replyRef;
        pending.replyProvisional = replyProvisional;

        auto verifyDescriptor = pending.descriptor;
        if ((pending.requestedTargetSide > 0 && pending.requestedTargetSide < 1200)
            || refChangedByExtension) {
            // Downsized variants or healed refs legitimately differ in digest and pixel
            // dimensions from the original catalogue descriptor; file.sha256 from
            // resource.fetch still enforces staged-file integrity.
            verifyDescriptor.sha256.reset();
            verifyDescriptor.width.reset();
            verifyDescriptor.height.reset();
        }
        runArtworkWorker(request, pending,
            [root = std::move(pending.root), file = std::move(*file), descriptor = std::move(verifyDescriptor),
             permit = pending.permit, rendition = pending.rendition] {
                return ExtensionArtwork::verify(*root, file, descriptor, *permit, rendition);
            }, [this](auto id, auto &job, ExtensionArtwork::CheckedImage checked) {
                if (!checked.error.isEmpty()) {
                    if (checked.error == u"invalid_resource_source"_s) {
                        if (auto *entry = find(job.session.extension)) entry->artworkRoot.reset();
                    }
                    abandonArtwork(id, checked.error);
                    return;
                }
                if (auto *entry = find(job.session.extension);
                    entry && entry->generation == job.session.processGeneration
                    && entry->process && entry->process->running()) {
                    auto params = job.session.connection.toJson();
                    params.insert(u"ticket"_s, job.ticket);
                    entry->process->request(++nextRequest, u"resource.consumed"_s, std::move(params),
                                            ExtensionArtwork::deadlineMs, [](auto) {});
                }
                checked.image.resolvedRef = std::move(job.replyResolvedRef);
                checked.image.provisional = job.replyProvisional;
                job.timer->stop();
                job.timer->deleteLater();
                auto delivered = std::move(job);
                releaseArtworkSlot(artwork.find(id));
                delivered.done({id, 0, Async::Status::Ok,
                    ExtensionArtwork::Result{std::move(delivered.session), delivered.descriptor.handle,
                                             std::move(checked.image)}, {}});
            });
    }
    Async::RequestId requestArtwork(QObject &owner, const ExtensionCatalogue::Session &session,
                                    const ExtensionCatalogue::Artwork &descriptor, ExtensionArtwork::Reply done,
                                    std::optional<ExtensionArtwork::Size> rendition = {},
                                    int targetSide = 0)
    {
        Q_ASSERT(owner.thread() == q->thread());
        const auto request = ++nextRequest;
        const auto reject = [&](QString code) {
            postArtworkFailure(q, (rendition || targetSide > 0) ? q : &owner, request, std::move(code), std::move(done));
            return request;
        };
        if (!done) return request;
        const auto code = serviceAdmission(find(session.extension), session.connection, ExtensionArtwork::capability);
        if (!code.isEmpty()) return reject(code);
        const auto current = catalogue.constFind(&owner);
        if (current == catalogue.cend() || current->session != session || descriptor.handle.isNull()
            || !current->artwork.contains(descriptor))
            return reject(u"stale_navigation"_s);
        const QString mediaItem = current->artworkMediaItems.value(descriptor.handle);
        fetchArtwork(request, owner, ArtworkKind::Catalogue, current->generation, session, descriptor, std::move(done), rendition, targetSide, mediaItem);
        return request;
    }
    void fetchArtwork(Async::RequestId request, QObject &owner, ArtworkKind kind, std::optional<quint64> navigation,
                      const ExtensionCatalogue::Session &session, const ExtensionCatalogue::Artwork &descriptor,
                      ExtensionArtwork::Reply done, std::optional<ExtensionArtwork::Size> rendition,
                      int targetSide = 0, QString mediaItem = {})
    {
        if (artwork.size() >= ExtensionArtwork::maxPending) {
            postArtworkFailure(q, (rendition || targetSide > 0) ? q : &owner, request, u"resource_busy"_s, std::move(done));
            return;
        }
        auto *timer = new QTimer(q);
        timer->setSingleShot(true);
        timer->setTimerType(Qt::PreciseTimer);
        QObject::connect(timer, &QTimer::timeout, q, [this, request] { abandonArtwork(request, u"timeout"_s); });
        auto pending = artwork.insert(request, {&owner, &owner, kind, navigation, session, descriptor,
            QUuid::createUuid().toString(QUuid::WithoutBraces), std::move(done),
            std::make_shared<ExtensionArtwork::Permit>(), {}, timer, false, rendition, {}, targetSide, 0,
            std::move(mediaItem), {}, false});
        timer->start(ExtensionArtwork::deadlineMs);
        auto *entry = find(session.extension);
        entry->idleSince = now();
        const QString cachePath = QDir(paths.cacheRoot).filePath(session.extension);
        if (entry->artworkRoot && entry->artworkRootGeneration == entry->generation
            && ExtensionArtwork::rootMatchesPath(*entry->artworkRoot, cachePath)) {
            artworkRootReady(request, *pending, entry->artworkRoot);
            return;
        }
        entry->artworkRoot.reset();
        runArtworkWorker(request, *pending,
            [path = cachePath, permit = pending->permit] {
                return ExtensionArtwork::pinRoot(path, *permit);
            }, [this](auto id, auto &job, std::shared_ptr<const ExtensionArtwork::Root> root) {
                if (!root) {
                    abandonArtwork(id, u"resource_cache_unavailable"_s);
                    return;
                }
                if (auto *current = find(job.session.extension);
                    current && current->generation == job.session.processGeneration) {
                    current->artworkRoot = root;
                    current->artworkRootGeneration = current->generation;
                }
                artworkRootReady(id, job, std::move(root));
            });
    }
    static QString reportReason(const Entry &entry, const ExtensionReportGroup &group)
    {
        const auto &grants = entry.manifest.status.granted;
        const auto *row = currentConnection(entry);
        if (!group.connection.isEmpty() && (!row || row->status.ref.id != group.connection))
            return u"retired"_s;
        const bool scoped = grants.contains(u"connections"_s);
        if (group.connection.isEmpty() && (entry.connections.size() > 1 || (!row && scoped)
            || (!scoped && !entry.connections.isEmpty()))) return u"unbound"_s;
        if (!entry.enabled || entry.blocked || entry.updating || !grants.contains(u"playback.report"_s)
            || (!scoped && !group.connection.isEmpty())) return u"unavailable"_s;
        if (scoped && (entry.removing || entry.opening || !row || row->fingerprint != entry.manifest.fingerprint
            || entry.binding != row->status.ref)) return u"disconnected"_s;
        return u"pending"_s;
    }
    static bool reportWork(const Entry &entry)
    {
        return std::ranges::any_of(entry.reports, [&entry](const auto &group) {
            if (!group.count) return false;
            const auto reason = reportReason(entry, group);
            if (reason == u"pending") return true;
            // A saved binding gets one scoped wake. A refused or absent handshake
            // leaves it disconnected until a connection is explicitly established.
            const auto *row = currentConnection(entry);
            return reason == u"disconnected" && row && row->fingerprint == entry.manifest.fingerprint
                && !entry.reportWakeAttempted && !entry.binding && !entry.opening && !entry.removing
                && (!entry.process || !entry.process->running());
        });
    }
    static bool canRetryReport(const Entry &entry, const ExtensionReportGroup &group)
    {
        return reportReason(entry, group) == u"pending" && !entry.idleStopping
            && (!group.connection.isEmpty() || !entry.manifest.status.granted.contains(u"connections"_s));
    }
    static QString reportTarget(const Entry &entry, const ExtensionReportGroup &group)
    {
        const auto *row = currentConnection(entry);
        const QJsonArray scope{entry.reportScope.toString(), group.extension, group.connection,
            QString::number(group.lastSequence), group.count, group.visible, group.oldestMs,
            row ? row->status.ref.toJson() : QJsonObject{}, entry.connections.size(),
            QString::number(entry.deliveryEpoch), reportReason(entry, group)};
        return QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(scope).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
    }
    static QJsonArray reportGroups(const Entry &entry)
    {
        QJsonArray groups;
        for (const auto &group : entry.reports) {
            groups.append(QJsonObject{{"target", reportTarget(entry, group)}, {"count", group.count},
                {"visible", group.visible}, {"oldest_ms", group.oldestMs}, {"connection", group.connection},
                {"reason", reportReason(entry, group)}, {"can_retry", canRetryReport(entry, group)}});
        }
        return groups;
    }
    void deliver(const QString &id)
    {
        auto *entry = find(id);
        if (!initialized || !storageHealthy || !entry || (!eligible(*entry) && !shutdownDraining)
            || !entry->enabled || !entry->process || !entry->process->ready()
            || entry->managingReports || entry->fetching || entry->ackWriting || entry->delivered.size() >= 256
            || !entry->manifest.status.granted.contains(QStringLiteral("playback.report"))) return;
        const bool usesConnections = entry->manifest.status.granted.contains(QStringLiteral("connections"));
        if (!usesConnections && !entry->connections.isEmpty()) return;
        const auto *bound = currentConnection(*entry);
        if (usesConnections && (!entry->binding || entry->opening || entry->removing || !bound
            || bound->status.ref != *entry->binding || bound->fingerprint != entry->manifest.fingerprint)) return;
        entry->fetching = true;
        const auto generation = entry->generation;
        const auto epoch = entry->deliveryEpoch;
        const auto onEvents = [this, id, generation, epoch](QVector<ExtensionOutboxEvent> events, QString problem) {
            auto *current = find(id);
            if (!current || current->generation != generation || current->deliveryEpoch != epoch) return;
            current->fetching = false;
            if (!problem.isEmpty()) { storageFailure(problem); return; }
            if ((!eligible(*current) && !shutdownDraining) || !current->enabled
                || !current->process || !current->process->ready() || current->opening || current->removing
                || current->managingReports) return;
            for (const auto &event : events) {
                if (current->delivered.contains(event.sequence)) {
                    current->lastSent = event.sequence;
                    continue;
                }
                if (!current->process->sendEvent(event.sequence, event.data)) break;
                current->delivered.insert(event.sequence, event.connectionId);
                current->lastSent = event.sequence;
                current->idleSince = now();
                if (current->activeWork == 0) current->activeHoldStarted = false;
            }
            if (shutdownDraining) checkShutdown();
        };
        const int limit = 256 - static_cast<int>(entry->delivered.size());
        if (usesConnections) {
            outbox.pendingForConnection(id, entry->binding->id, entry->connections.size() <= 1,
                                        entry->lastSent, limit, onEvents);
        } else {
            outbox.pendingForConnection(id, {}, false, entry->lastSent, limit, onEvents);
        }
    }
    void acknowledge(const QString &id, quint64 generation, qint64 seq)
    {
        auto *entry = find(id);
        if (!entry || entry->generation != generation) return;
        if (seq <= entry->lastAck && entry->acknowledgedDelivered.contains(seq)) return;
        if (!entry->delivered.contains(seq)) {
            if (entry->retiredDelivery.contains(seq)) return;
            entry->manifest.status.lastError = QStringLiteral("extension_invalid_ack");
            entry->blocked = true;
            entry->manifest.status.state = ExtensionStatus::State::Refused;
            entry->process->stop();
            emit q->notice(QStringLiteral("Extension acknowledged a report it was not delivered"), 12000);
            emit q->extensionsChanged();
            return;
        }
        entry->ackWanted = std::max(entry->ackWanted, seq);
        if (entry->ackWriting) return;
        writeAck(id, generation);
    }
    void writeAck(const QString &id, quint64 generation)
    {
        auto *entry = find(id);
        if (!entry || entry->generation != generation || (shuttingDown && !shutdownDraining)) return;
        entry->ackWriting = true;
        const auto seq = entry->ackWanted;
        const auto epoch = entry->deliveryEpoch;
        QVector<qint64> batch;
        for (const auto delivered : entry->delivered.keys())
            if (delivered <= seq) batch.append(delivered);
        if (batch.isEmpty()) {
            // A discard may have retired a queued acknowledgement during the preceding write.
            entry->ackWanted = entry->lastAck;
            entry->ackWriting = false;
            return;
        }
        outbox.acknowledge(id, std::move(batch), [this, id, generation, epoch, seq](bool ok, QString problem) {
            auto *current = find(id);
            if (!ok) { storageFailure(problem); }
            else if (!shuttingDown) refresh();
            if (!current || current->generation != generation || current->deliveryEpoch != epoch) {
                if (shutdownDraining) checkShutdown();
                return;
            }
            current->ackWriting = false;
            if (!ok) {
                if (shutdownDraining) checkShutdown();
                return;
            }
            current->lastAck = seq;
            qint64 ackedCount = 0;
            for (auto it = current->delivered.begin(); it != current->delivered.end();) {
                if (it.key() <= seq) {
                    current->acknowledgedDelivered.insert(it.key());
                    if (shutdownDraining)
                        for (auto &group : current->reports)
                            if (group.connection == it.value() && group.count > 0) --group.count;
                    it = current->delivered.erase(it);
                    ++ackedCount;
                } else ++it;
            }
            if (shutdownDraining && ackedCount > 0) {
                current->manifest.status.outboxBacklog = std::max<qint64>(0, current->manifest.status.outboxBacklog - ackedCount);
            }
            while (current->acknowledgedDelivered.size() > 256)
                current->acknowledgedDelivered.erase(std::min_element(current->acknowledgedDelivered.begin(), current->acknowledgedDelivered.end()));
            if (current->ackWanted > seq) writeAck(id, generation); else deliver(id);
            if (shutdownDraining) checkShutdown();
        });
    }
    bool needsMaintenance() const
    {
        if (shuttingDown) return false;
        for (const auto &[id, entry] : entries) {
            if (!entry.pendingScoped.isEmpty()) return true;
            if (!entry.pendingReportAppends.isEmpty()) return true;
            if (reportWork(entry) || (entry.process && (entry.process->running()
                || entry.manifest.status.state == ExtensionStatus::State::Starting))) return true;
        }
        return false;
    }
    void syncMaintenanceTimer()
    {
        if (needsMaintenance()) {
            if (!maintenance.isActive()) maintenance.start();
        } else if (maintenance.isActive()) {
            maintenance.stop();
        }
    }
    void tick()
    {
        if (shuttingDown) {
            maintenance.stop();
            return;
        }
        for (auto &[id, entry] : entries) {
            const qint64 nowMs = now();
            const qint64 scopedNowMs = monotonicNow();
            for (qsizetype i = entry.pendingScoped.size() - 1; i >= 0; --i) {
                if (scopedNowMs < entry.pendingScoped[i].deadlineMs) continue;
                auto expired = std::move(entry.pendingScoped[i]);
                entry.pendingScoped.removeAt(i);
                requests.remove(expired.id);
                QTimer::singleShot(0, q, [reqId = expired.id, done = std::move(expired.done)]() mutable {
                    if (done) done({reqId, 0, Async::Status::Failed, {},
                                    {QStringLiteral("timeout"), QStringLiteral("Extension connection did not open in time")}});
                });
            }
            if (!pendingTrackThumbs.isEmpty()) {
                for (qsizetype i = pendingTrackThumbs.size() - 1; i >= 0; --i) {
                    if (pendingTrackThumbs.at(i).extensionId != id) continue;
                    if (pendingTrackThumbs.at(i).deadlineMs > 0 && nowMs >= pendingTrackThumbs.at(i).deadlineMs) {
                        PendingTrackThumb expired = pendingTrackThumbs.takeAt(i);
                        failTrackThumbJob(expired, QStringLiteral("timeout"));
                    }
                }
            }
            if (!entry.backlogNotice && std::ranges::any_of(entry.reports, [nowMs](const auto &group) {
                return group.oldestVisibleMs > 0 && nowMs - group.oldestVisibleMs > 24LL * 60 * 60 * 1000;
            })) {
                entry.backlogNotice = true;
                emit q->notice(QStringLiteral("An extension has reports pending for more than 24 hours"), 12000);
            }
            if (initialized && !outboxClosing && !outboxClosed
                && !entry.pendingReportAppends.isEmpty() && !entry.reportAppendInFlight
                && scopedNowMs >= entry.nextReportAppendRetryMs) {
                dispatchNextReportAppend(id);
            }
            const bool work = reportWork(entry);
            if (work && eligible(entry) && !entry.managingReports) {
                const auto *row = currentConnection(entry);
                if (row && !entry.binding) entry.reportWakeAttempted = true;
                if (start(entry, row ? std::optional(row->status.ref) : std::nullopt)) deliver(id);
            }
            if (entry.process && entry.process->ready() && entry.process->idle() && !work
                && !entry.opening && !entry.managingReports
                && entry.totalPendingWrites() == 0 && entry.delivered.isEmpty() && entry.leases.isEmpty()
                && entry.pendingScoped.isEmpty() && !entry.libraryRead
                && (!entry.signIn || !entry.signIn->active())
                && std::ranges::none_of(catalogueRoutes, [&](const auto &route) {
                    return route && route->extension == id;
                })
                && std::ranges::none_of(artwork, [&](const auto &job) { return job.done && job.session.extension == id; })
                && std::ranges::none_of(pendingTrackThumbs, [&](const auto &job) { return job.extensionId == id; })
                && (entry.activeWork == 0 || entry.activeUntil.hasExpired()) && nowMs - entry.idleSince >= timing.idleMs) {
                entry.idleStopping = true;
                entry.process->stop();
            }
        }
        syncMaintenanceTimer();
    }
    void finishShutdown(bool clean)
    {
        shutdownTimer.stop();
        shutdownDraining = false;
        auto callbacks = std::move(shutdownDone);
        for (auto &done : callbacks) if (done) done(clean);
    }
    void beginShutdownStop()
    {
        shutdownDraining = false;
        for (auto &[id, entry] : entries) {
            if (entry.disableStopTimer) {
                entry.disableStopTimer->stop();
                entry.disableStopTimer->deleteLater();
                entry.disableStopTimer = nullptr;
            }
            entry.leases.clear();
            failPendingScoped(entry, QStringLiteral("extension_unavailable"), QStringLiteral("Extension host is shutting down"));
            failPendingTrackThumbs(id);
            entry.artworkRoot.reset();
            clearLibraryCursors(entry);
            if (entry.process) entry.process->stop();
        }
    }
    void checkShutdown()
    {
        if (shutdownStarting || shutdownDone.empty()) return;
        if (shutdownDraining) {
            bool drainBusy = false;
            for (const auto &[id, entry] : entries) {
                if (entry.pendingWrites > 0 || entry.reportAppendInFlight
                    || entry.hasDrainableReportAppends()
                    || entry.ackWriting || entry.fetching) drainBusy = true;
                if (entry.process && entry.process->running()) {
                    if (!entry.delivered.isEmpty() || !entry.process->idle()) drainBusy = true;
                    if (reportWork(entry)
                        && entry.manifest.status.granted.contains(QStringLiteral("playback.report"))
                        && (!entry.manifest.status.granted.contains(QStringLiteral("connections")) || entry.binding)) {
                        drainBusy = true;
                    }
                }
            }
            if (!drainBusy || now() >= shutdownDrainUntil) {
                beginShutdownStop();
            } else {
                return;
            }
        }
        const bool reportWritesDrained = std::ranges::none_of(entries, [](const auto &kv) {
            const auto &entry = kv.second;
            return entry.pendingWrites > 0 || entry.reportAppendInFlight || entry.hasDrainableReportAppends();
        });
        if (!outboxClosing && ((correlationsDrained && reportWritesDrained) || now() >= shutdownDeadline)) {
            outboxClosing = true;
            outbox.shutdown([this] { outboxClosed = true; storageHealthy = false; checkShutdown(); });
        }
        bool running = false;
        for (auto &[id, entry] : entries) {
            if (entry.process && entry.process->running()) running = true;
        }
        if (!shutdownExpired && now() >= shutdownDeadline) {
            shutdownExpired = true;
            emit q->notice(QStringLiteral("Extension shutdown exceeded its budget; retained reports will recover on restart"), 12000);
        }
        if (outboxClosed && !running && secrets.idle() && artwork.isEmpty()
            && !libraryRead && approvalRunning == 0) {
            finishShutdown(!shutdownExpired && correlationsDrained && shutdownStorageClean);
        }
    }
};

ExtensionHost::Paths ExtensionHost::defaultPaths(const AppPaths::Profile &profile)
{
    Paths paths;
    const QString &root = profile.root;
    paths.profileRoot = root;
    paths.configRoot = profile.config;
    paths.dataRoot = QDir(AppPaths::dataDir(profile, true)).filePath(QStringLiteral("extensions-data"));
    paths.stateRoot = QDir(AppPaths::stateDir(profile, true)).filePath(QStringLiteral("extensions"));
    paths.cacheRoot = QDir(AppPaths::cacheDir(profile, true)).filePath(QStringLiteral("extensions"));
    paths.outboxPath = QDir(AppPaths::stateDir(profile, true)).filePath(QStringLiteral("extensions.sqlite"));
    paths.manifestDirs.append(root.isEmpty() ? QDir(AppPaths::dataDir(profile, true)).filePath(QStringLiteral("extensions"))
                                            : QDir(root).filePath(QStringLiteral("data/extensions")));
    if (root.isEmpty()) {
        const QString system = qEnvironmentVariable("XDG_DATA_DIRS", QStringLiteral("/usr/local/share:/usr/share"));
        for (const auto &dir : system.split(QDir::listSeparator(), Qt::SkipEmptyParts))
            paths.manifestDirs.append(QDir(dir).filePath(QStringLiteral("muzaiten/extensions")));
    }
    paths.manifestDirs.append(qEnvironmentVariable("MUZAITEN_EXTENSIONS_PATH").split(QDir::listSeparator(), Qt::SkipEmptyParts));
    return paths;
}
ExtensionHost::ExtensionHost(Paths paths, SettingsStore &settings, QObject *parent)
    : ExtensionHost(std::move(paths), settings, Timing{}, parent) {}
ExtensionHost::ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, QObject *parent)
    : ExtensionHost(std::move(paths), settings, std::move(timing), parent, ApprovalStart::Immediate) {}
ExtensionHost::ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, QObject *parent, ApprovalStart start)
    : QObject(parent), d(std::make_unique<Impl>(this, std::move(paths), settings, std::move(timing)))
{
    if (start == ApprovalStart::Immediate) beginApprovalChecks();
}
void ExtensionHost::startReportStorage() { d->startReportStorage(); }
void ExtensionHost::beginApprovalChecks()
{
    d->startReportStorage();
    d->verifyApprovals();
    if (onlineReleaseChecks() && !d->releaseTimer.isActive()) d->releaseTimer.start(0);
}
ExtensionHost::~ExtensionHost()
{
    d->activationCheck.reset();
    for (const auto &navigation : std::as_const(d->catalogue)) QObject::disconnect(navigation.destroyed);
    for (const auto &job : std::as_const(d->artwork)) job.permit->canceled = true;
    for (auto &[id, entry] : d->entries) d->clearLibraryCursors(entry);
    d->secrets.stop();
    for (auto &[id, entry] : d->entries) {
        delete entry.disableStopTimer;
        delete entry.signIn;
    }
}
bool ExtensionHost::needsCompatibilityReleaseCheck(const QString &id, bool remoteChecksEnabled) const
{
    const auto *entry = d->find(id);
    return remoteChecksEnabled && entry && entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate;
}

QVector<ExtensionStatus> ExtensionHost::extensions() const
{
    return extensionStatuses({}, false);
}
QVector<ExtensionStatus> ExtensionHost::extensionStatuses(const QString &filter, bool inspectFiles) const
{
    QVector<ExtensionStatus> statuses;
    const bool hasSignInSlot = d->signInSlotAvailable();
    for (const auto &[id, entry] : d->entries) {
        if (!filter.isEmpty() && id != filter) continue;
        auto status = entry.manifest.status;
        const auto release = d->releases.records().value(id).toObject();
        if (!release.isEmpty() && entry.manifest.path == d->releases.manifest(id, release)) {
            status.releaseSource = u"managed"_s;
            const auto trust = release.value("trust").toString();
            if (trust == u"first-party" || trust == u"third-party") status.releaseTrust = trust;
            status.publisherFingerprint = release.value("fingerprint").toString();
            status.autoUpdateEligible = !status.publisherFingerprint.isEmpty() && !release.value("repository").toString().isEmpty()
                && (trust == u"first-party" || trust == u"third-party");
            status.autoUpdate = status.autoUpdateEligible && d->autoEnabled(id);
            status.autoUpdateReason = release.value("auto_reason").toString();
            status.reviewDigest = release.value("review_digest").toString();
            status.failedVersion = release.value("failed_version").toString();
            status.rollbackReason = release.value("rollback_reason").toString();
            const auto available = release.value("available").toObject();
            status.remoteVersion = available.value("version").toString();
            status.releaseHold = available.value("hold").toString();
        }
        if ((status.state == ExtensionStatus::State::Ready || status.state == ExtensionStatus::State::NeedsAttention
             || status.state == ExtensionStatus::State::Stopped) && (!entry.accountErrors.isEmpty()
             || std::ranges::any_of(status.readiness, [](const auto &r) { return r.state == ExtensionReadiness::State::NeedsSignIn; }))) {
            status.state = ExtensionStatus::State::NeedsSignIn;
            if (!entry.accountErrors.isEmpty()) status.lastError = entry.accountErrors.first();
        }
        status.cleanupError = entry.cleanupError;
        status.outboxBacklog += entry.totalPendingWrites();
        status.diagnosticCount = static_cast<int>(entry.diagnostics->entries().size());
        status.signInAvailable = hasSignInSlot && d->signInAvailable(entry) && (!entry.signIn || !entry.signIn->active());
        status.currentFingerprint = entry.manifest.fingerprint;
        status.approvedFingerprint = entry.approval.fingerprint;
        status.approvedVersion = entry.approval.version;
        status.accountLabel = entry.accountLabel;
        status.accountHandle = entry.accountHandle;
        const auto *connRow = Impl::currentConnection(entry);
        const bool hasStoredFingerprint = !entry.approval.fingerprint.isEmpty()
            || (connRow && !connRow->fingerprint.isEmpty());
        const auto disk = inspectFiles && hasStoredFingerprint
            && (entry.manifest.valid || status.state == ExtensionStatus::State::NeedsUpdate)
            ? ExtensionManifestReader::read(entry.manifest.path) : entry.manifest;
        if (disk.status.id == id && disk.status.state == ExtensionStatus::State::NeedsUpdate) {
            status.state = disk.status.state;
            status.lastError = disk.status.lastError;
            status.missingRequirements = disk.status.missingRequirements;
            status.signInAvailable = false;
        } else if (inspectFiles && !release.isEmpty() && disk.valid
                   && entry.manifest.path == d->releases.manifest(id, release)
                   && !release.contains("probation") && !release.contains("restore_approval")
                   && !d->releases.verifyManagedFiles(id, release)) {
            status.state = ExtensionStatus::State::NeedsApproval;
            status.granted.clear();
            status.message = u"Managed files changed. Install a verified release again."_s;
        }
        const bool approvalDiffers = !entry.approval.fingerprint.isEmpty()
            && entry.approval.fingerprint != disk.fingerprint;
        const bool connectionDiffers = connRow && !connRow->fingerprint.isEmpty()
            && connRow->fingerprint != disk.fingerprint;
        status.updateAvailable = disk.valid && disk.status.id == id && !disk.fingerprint.isEmpty()
            && (approvalDiffers || connectionDiffers);
        if (status.updateAvailable) {
            if (status.state == ExtensionStatus::State::NeedsUpdate
                || status.state == ExtensionStatus::State::Disabled) {
                status.state = ExtensionStatus::State::NeedsApproval;
                status.lastError.clear();
                status.missingRequirements.clear();
            }
            if (status.message.isEmpty()) {
                status.message = u"Local extension files changed since approval. Approve changes to keep your saved account."_s;
            }
            status.version = disk.status.version;
            status.currentFingerprint = disk.fingerprint;
            status.capabilities = disk.status.capabilities;
            status.availableOptional = disk.status.availableOptional;
            status.optionalCapabilities = disk.status.optionalCapabilities;
            if (!entry.approval.requested.isEmpty())
                status.capabilitiesChanged = requestedCapabilities(status) != entry.approval.requested;
            for (const auto &cap : status.availableOptional) {
                if (entry.approval.capabilities.contains(cap)) status.previousOptionalGrants.append(cap);
            }
            auto previous = entry.approval.capabilities;
            for (const auto &value : entry.approval.requested.value(u"optional"_s).toArray()) previous.append(value.toString());
            for (const auto &cap : status.capabilities) {
                if (!entry.approval.capabilities.contains(cap) && !status.addedCapabilities.contains(cap))
                    status.addedCapabilities.append(cap);
            }
            for (const auto &cap : status.availableOptional) {
                if (!previous.contains(cap) && !status.addedCapabilities.contains(cap))
                    status.addedCapabilities.append(cap);
            }
            status.hasMigratableSession = connRow != nullptr
                && (entry.approval.fingerprint.isEmpty() || connRow->fingerprint == entry.approval.fingerprint)
                && !connRow->status.retired && !connRow->removed;
        }
        if (extensionCanInvokeActions(status.state) && !status.granted.contains(QStringLiteral("actions"))) status.actions.clear();
        for (const auto &row : entry.connections) {
            if (row.status.retired) {
                status.cleanupPending += row.credentials.size();
                if (row.legacyCredentials) ++status.cleanupUnindexed;
            }
            auto connection = row.status;
            connection.connected = entry.binding == connection.ref;
            if (connection.connected) {
                connection.work.active = entry.activeWork;
                connection.accountLabel = entry.accountLabel;
                connection.accountHandle = entry.accountHandle;
            }
            status.connections.append(std::move(connection));
        }
        statuses.append(std::move(status));
    }
    return statuses;
}
std::shared_ptr<const ServiceRoutingTable> ExtensionHost::serviceRouting() const
{
    return d && d->routingTable ? d->routingTable : ServiceRoutingTable::empty();
}
ExtensionHost::ExtensionSettingsResult ExtensionHost::extensionSettings(const QString &id) const
{
    if (d->shuttingDown) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, QStringLiteral("invalid-request"), QStringLiteral("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, QStringLiteral("not-found"), QStringLiteral("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, QStringLiteral("needs-update"),
                    QStringLiteral("Extension requires a host update before settings can be inspected"), {}};
        }
        return {false, QStringLiteral("invalid-manifest"), QStringLiteral("Extension manifest is invalid"), {}};
    }
    const QJsonObject effective = d->effectiveSettingsFor(*entry);
    return {
        true,
        {},
        {},
        ExtensionSettingsSnapshot{
            id,
            entry->manifest.status.settings,
            effective,
            d->restartRequiredFor(*entry, effective),
        },
    };
}
ExtensionHost::ExtensionSettingsResult ExtensionHost::setExtensionSettings(const QString &id, const QJsonObject &values)
{
    if (d->shuttingDown) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, QStringLiteral("invalid-request"), QStringLiteral("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, QStringLiteral("not-found"), QStringLiteral("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, QStringLiteral("needs-update"),
                    QStringLiteral("Extension requires a host update before settings can be changed"), {}};
        }
        return {false, QStringLiteral("invalid-manifest"), QStringLiteral("Extension manifest is invalid"), {}};
    }
    const auto validated = ExtensionSettings::validateUpdate(entry->manifest.status.settings, values);
    if (!validated) {
        return {false, QStringLiteral("invalid-request"), validated.error(), {}};
    }
    const QJsonObject existingStored = ExtensionSettings::loadStoredValues(d->settingsRoot, id);
    const QJsonObject beforeEffective = ExtensionSettings::effectiveValues(entry->manifest.status.settings, existingStored);
    QJsonObject afterEffective = beforeEffective;
    if (!validated->isEmpty()) {
        const QJsonObject merged = ExtensionSettings::mergeStoredValues(entry->manifest.status.settings, existingStored, *validated);
        QString saveError;
        if (!ExtensionSettings::saveStoredValues(d->settingsRoot, id, merged, &saveError)) {
            return {false, QStringLiteral("storage-error"),
                    saveError.isEmpty() ? QStringLiteral("Cannot save extension settings") : saveError, {}};
        }
        afterEffective = ExtensionSettings::effectiveValues(entry->manifest.status.settings, merged);
    }
    if (beforeEffective != afterEffective) {
        emit extensionSettingsChanged(id);
    }
    return {
        true,
        {},
        {},
        ExtensionSettingsSnapshot{
            id,
            entry->manifest.status.settings,
            afterEffective,
            d->restartRequiredFor(*entry, afterEffective),
        },
    };
}
ExtensionHost::ExtensionSettingsResult ExtensionHost::resetExtensionSettings(const QString &id)
{
    if (d->shuttingDown) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, QStringLiteral("invalid-request"), QStringLiteral("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, QStringLiteral("not-found"), QStringLiteral("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, QStringLiteral("needs-update"),
                    QStringLiteral("Extension requires a host update before settings can be reset"), {}};
        }
        return {false, QStringLiteral("invalid-manifest"), QStringLiteral("Extension manifest is invalid"), {}};
    }
    const QJsonObject beforeEffective = d->effectiveSettingsFor(*entry);
    QString resetError;
    if (!ExtensionSettings::resetStoredValues(d->settingsRoot, id, &resetError)) {
        return {false, QStringLiteral("storage-error"),
                resetError.isEmpty() ? QStringLiteral("Cannot reset extension settings") : resetError, {}};
    }
    const QJsonObject afterEffective = ExtensionSettings::effectiveValues(entry->manifest.status.settings, {});
    if (beforeEffective != afterEffective) {
        emit extensionSettingsChanged(id);
    }
    return {
        true,
        {},
        {},
        ExtensionSettingsSnapshot{
            id,
            entry->manifest.status.settings,
            afterEffective,
            d->restartRequiredFor(*entry, afterEffective),
        },
    };
}
bool ExtensionHost::setServiceRoute(const QString &service, const QString &extensionId)
{
    d->error.clear();
    if (d->shuttingDown) {
        d->error = QStringLiteral("Extension host is shutting down");
        return false;
    }
    static const QRegularExpression servicePattern(QStringLiteral("\\A[a-z0-9]+(?:[.-][a-z0-9]+)*\\z"));
    static const QRegularExpression idPattern(QStringLiteral("\\A[a-z0-9][a-z0-9.-]{0,63}\\z"));
    const QString trimmedService = service.trimmed();
    const QString trimmedExt = extensionId.trimmed();
    if (!servicePattern.match(trimmedService).hasMatch()) {
        d->error = QStringLiteral("Invalid service token");
        return false;
    }
    const QString key = ServiceRoutingTable::settingPrefix + trimmedService;
    if (trimmedExt.isEmpty()) {
        if (!d->settings.removeSetting(key)) {
            d->error = QStringLiteral("Cannot clear service route setting");
            return false;
        }
    } else {
        if (!idPattern.match(trimmedExt).hasMatch()) {
            d->error = QStringLiteral("Invalid extension identifier");
            return false;
        }
        if (!d->settings.setSetting(key, trimmedExt)) {
            d->error = QStringLiteral("Cannot save service route setting");
            return false;
        }
    }
    d->refreshServiceRouting(true);
    return true;
}
QString ExtensionHost::lastError() const { return d->error; }
ExtensionSecrets &ExtensionHost::nativeSecrets() { return d->secrets; }
ExtensionSecretStatus ExtensionHost::secretStatus() const { return d->secrets.status(); }
bool ExtensionHost::selectSecretBackend(ExtensionSecretBackend backend)
{
    if (d->shuttingDown) return false;
    if (d->secrets.status().backend == backend) return true;
    if (!d->settings.setSetting(secretBackendSetting, extensionSecretBackendName(backend))) return false;
    ++d->backendRevision;
    d->secrets.selectBackend(backend);
    return true;
}
ExtensionSecrets::VaultState ExtensionHost::secretVaultState() const { return d->secrets.vaultState(); }
bool ExtensionHost::secretVaultExists() const { return d->secrets.vaultExists(); }
void ExtensionHost::openSecretVault(bool create, ExtensionSecrets::Value passphrase)
{
    if (!d->shuttingDown) d->secrets.openVault(create, std::move(passphrase));
}
void ExtensionHost::lockSecretVault()
{
    if (!d->shuttingDown) d->secrets.lockVault();
}
void ExtensionHost::transferSecrets(const QString &id, const ExtensionConnectionRef &connection,
                                    ExtensionSecretBackend source, ExtensionSecretBackend destination,
                                    bool removeVaultSource, std::shared_ptr<std::atomic_bool> cancelPermit,
                                    ExtensionSecrets::TransferReply reply)
{
    auto *entry = d->find(id);
    if (!entry || !d->currentSecretBinding(*entry, entry->generation, connection)) {
        reply({ExtensionSecrets::Result::Cancelled, {}});
        return;
    }
    if (!entry->secretBinding) entry->secretBinding = std::make_shared<std::atomic_bool>(true);
    const auto *row = Impl::currentConnection(*entry);
    const auto names = entry->manifest.secretSlots;
    const auto active = [permit = entry->secretBinding, cancelPermit] { return *permit && *cancelPermit; };
    d->recordCredentials(*row, names, destination,
        [this, id, fp = row->credentialFingerprint, connection, names, source, destination, removeVaultSource, active, selection = d->backendRevision,
         reply = std::move(reply)](bool ok) mutable {
            if (!ok || !active() || selection != d->backendRevision) { reply({ExtensionSecrets::Result::Cancelled, {}}); return; }
            d->secrets.transfer(id, fp, connection.id, names, source, destination, removeVaultSource, active, std::move(reply));
        });
}
bool ExtensionHost::setEnabled(const QString &id, bool enabled, bool acknowledgeBacklog,
                               const QStringList &optionalGrants)
{
    return setEnabledForFingerprint(id, enabled, acknowledgeBacklog, optionalGrants, {});
}
bool ExtensionHost::setEnabledForFingerprint(const QString &id, bool enabled, bool acknowledgeBacklog,
                                              const QStringList &optionalGrants, const QByteArray &updateFingerprint,
                                              bool deferStart)
{
    d->error.clear();
    auto *entry = d->find(id);
    if (!entry || d->shuttingDown) { d->error = QStringLiteral("Extension is unavailable"); return false; }
    if (!d->initialized || !d->backlogsLoaded) { d->error = QStringLiteral("Extension report storage is not ready"); return false; }
    if (entry->updating || entry->checkingLaunch) { d->error = QStringLiteral("An extension update is in progress"); return false; }
    if (!enabled && (entry->manifest.status.outboxBacklog > 0 || entry->totalPendingWrites() > 0 || !entry->delivered.isEmpty()) && !acknowledgeBacklog) {
        d->error = QStringLiteral("Disabling retains pending reports; acknowledge the backlog explicitly"); return false;
    }
    if (enabled) {
        auto current = ExtensionManifestReader::read(entry->manifest.path);
        if (d->recordIncompatibility(*entry, current)) { d->error = current.status.compatibilityMessage(); return false; }
        const auto release = d->releases.records().value(id).toObject();
        if (!release.isEmpty() && entry->manifest.path == d->releases.manifest(id, release)
            && (release.value("approved_files").toString().toLatin1() != current.fingerprint
                || !d->releases.verifyManagedFiles(id, release))) {
            d->error = u"Managed files changed. Install a verified release again."_s;
            return false;
        }
        if (!current.valid || current.status.id != id) { d->error = QStringLiteral("Extension manifest or executable is invalid"); return false; }
        if (entry->manifest.status.message == QStringLiteral("Duplicate extension identifier")) {
            d->error = QStringLiteral("Duplicate extension identifier"); return false;
        }
        if (!updateFingerprint.isEmpty() && current.fingerprint != updateFingerprint) {
            d->error = QStringLiteral("Extension files changed during update approval");
            return false;
        }
        const auto *row = Impl::currentConnection(*entry);
        if ((!entry->approval.fingerprint.isEmpty() && entry->approval.fingerprint != current.fingerprint
             && updateFingerprint != current.fingerprint) || (row && row->fingerprint != current.fingerprint)) {
            d->error = QStringLiteral("Local extension files changed since approval. Use Approve changes in Manage extensions (or run muzaiten extensions update %1) to keep your saved account.").arg(id);
            return false;
        }
        Approval approval{current.fingerprint, current.status.capabilities, true, false, current.status.version, requestedCapabilities(current.status)};
        if (entry->approval.fingerprint == current.fingerprint)
            for (const auto &cap : current.status.availableOptional)
                if (entry->approval.capabilities.contains(cap)) approval.capabilities.append(cap);
        for (const auto &cap : optionalGrants) {
            if (!current.status.availableOptional.contains(cap)) {
                d->error = QStringLiteral("Optional capability is unavailable for this extension"); return false;
            }
            if (!approval.capabilities.contains(cap)) approval.capabilities.append(cap);
        }
        current.status.granted = grantFor(current, approval);
        if (entry->enabled && !entry->blocked && !entry->approval.legacy
            && entry->manifest.status.state != ExtensionStatus::State::NeedsApproval
            && current.fingerprint == entry->approval.fingerprint && current.status.granted == entry->manifest.status.granted) return true;
        if (!saveApproval(d->settings, id, approval)) {
            d->error = QStringLiteral("Cannot save extension approval"); return false;
        }
        d->invalidateCatalogue(*entry, u"capability_denied"_s);
        d->clearCheckedProvenance(*entry);
        entry->approval = std::move(approval);
        const auto backlog = entry->manifest.status.outboxBacklog;
        const auto oldest = entry->manifest.status.oldestUnackedMs;
        entry->manifest = std::move(current);
        entry->manifest.status.outboxBacklog = backlog;
        entry->manifest.status.oldestUnackedMs = oldest;
        if (entry->disableStopTimer) {
            entry->disableStopTimer->stop();
            entry->disableStopTimer->deleteLater();
            entry->disableStopTimer = nullptr;
        }
        d->invalidateSignIn(*entry);
        d->replaceProcess(*entry, QStringLiteral("Extension restarted after approval change"));
        d->clearBinding(*entry, QStringLiteral("connection_replaced"));
        entry->opening.reset();
        entry->reopenOnly.reset();
        entry->reopenRejected = false;
        entry->allowAfterRemoval = false;
        entry->blocked = false; entry->crashes.clear(); entry->retryAt = 0; entry->wakeFailed = false;
        entry->accountErrors.clear();
        entry->errorConnection.clear();
        d->mediaResolver.notifySourceReadinessChanged(id, {}, true, {}, {});
    } else {
        auto approval = entry->approval;
        approval.enabled = false;
        if (!saveApproval(d->settings, id, approval)) {
            d->error = QStringLiteral("Cannot save extension disablement"); return false;
        }
        const auto activeLeases = entry->leases.values();
        const bool hadLeaseGrant = entry->manifest.status.granted.contains(QStringLiteral("lease"));
        const bool processReadyForRelease = hadLeaseGrant && !activeLeases.isEmpty()
            && entry->process && entry->process->ready();
        // Send best-effort lease releases while the helper is still ready before revoking grants.
        if (processReadyForRelease) {
            for (const auto &lease : activeLeases) d->sendLeaseRelease(*entry, lease);
        }
        // Cancel every queued consumer for this extension.
        d->failPendingScoped(*entry, QStringLiteral("extension_unavailable"), QStringLiteral("Extension was disabled"));
        d->failPendingTrackThumbs(id);
        entry->artworkRoot.reset();
        for (const auto reqId : d->requests.keys()) {
            if (d->requests.value(reqId) == id) d->cancel(reqId);
        }
        d->invalidateCatalogue(*entry, u"capability_denied"_s);
        d->clearCheckedProvenance(*entry);
        entry->approval = std::move(approval);
        entry->enabled = false;
        entry->manifest.status.granted.clear();
        entry->manifest.status.readiness.clear();
        d->invalidateSignIn(*entry);
        const bool clearWillNotify = entry->binding.has_value() || !entry->leases.isEmpty();
        d->clearBinding(*entry, QStringLiteral("extension_disabled"));
        if (!clearWillNotify) d->invalidateLeases(*entry, {}, QStringLiteral("extension_disabled"));
        if (entry->manifest.status.state != ExtensionStatus::State::NeedsUpdate)
            entry->manifest.status.state = ExtensionStatus::State::Disabled;
        if (entry->process) {
            if (processReadyForRelease) {
                if (entry->disableStopTimer) {
                    entry->disableStopTimer->stop();
                    entry->disableStopTimer->deleteLater();
                }
                const quint64 gen = entry->generation;
                auto *timer = new QTimer(this);
                timer->setSingleShot(true);
                entry->disableStopTimer = timer;
                connect(timer, &QTimer::timeout, this, [this, id, gen, timer] {
                    auto *current = d->find(id);
                    if (current && current->disableStopTimer == timer) current->disableStopTimer = nullptr;
                    timer->deleteLater();
                    if (current && !current->enabled && current->generation == gen && current->process)
                        current->process->stop();
                });
                timer->start(250);
            } else {
                entry->process->stop();
            }
        }
        if (entry->manifest.status.outboxBacklog > 0 || entry->totalPendingWrites() > 0)
            emit notice(QStringLiteral("Extension disabled; pending reports are retained"), 12000);
        emit extensionsChanged();
        d->tick();
        d->scheduleWakes();
        return true;
    }
    entry->enabled = enabled;
    entry->manifest.status.state = enabled ? ExtensionStatus::State::Stopped : ExtensionStatus::State::Disabled;
    if (!enabled && entry->process) entry->process->stop();
    if (entry->updating) { d->error = QStringLiteral("An extension update is in progress"); return false; }
    if (!enabled && (entry->manifest.status.outboxBacklog > 0 || entry->totalPendingWrites() > 0))
        emit notice(QStringLiteral("Extension disabled; pending reports are retained"), 12000);
    emit extensionsChanged();
    if (!deferStart) {
        d->tick();
        d->scheduleWakes();
    }
    return true;
}

bool ExtensionHost::onlineReleaseChecks() const
{
    return d->settings.setting(u"extensions/online-release-checks"_s) == u"1";
}

QJsonObject ExtensionHost::setAutoUpdate(const QString &id, bool enabled)
{
    const auto statuses = extensionStatuses(id, false);
    if (id.isEmpty() || statuses.size() != 1) return failure(u"Unknown extension"_s);
    const auto &status = statuses.first();
    if (status.releaseSource != u"managed") return failure(u"Extension is locally managed"_s);
    if (!status.autoUpdateEligible) return failure(u"Auto-update requires a signed update channel"_s);
    if (!d->settings.setSetting(u"extensions/auto-update/"_s + id, enabled ? u"1"_s : u"0"_s))
        return failure(u"Could not save the auto-update setting"_s);
    if (enabled && onlineReleaseChecks()) d->pendingChecks.insert(id);
    else {
        d->pendingChecks.remove(id);
        d->pendingUpdates.remove(id);
    }
    emit extensionsChanged();
    return {{"ok", true}, {"id", id}, {"auto_update", enabled}};
}

bool ExtensionHost::setOnlineReleaseChecks(bool enabled)
{
    if (!d->settings.setSetting(u"extensions/online-release-checks"_s, enabled ? u"1"_s : u"0"_s)) return false;
    if (enabled) d->releaseTimer.start(0);
    else {
        d->releaseTimer.stop();
        d->pendingUpdates.clear();
        d->pendingChecks.clear();
        d->incompatibleChecked.clear();
        d->releases.cancelDownload();
        if (d->activationCheck && d->activationCheckIsRemote) d->activationCheck->cancel();
    }
    emit extensionsChanged();
    return true;
}

void ExtensionHost::releaseCommand(const QString &operation, QJsonObject args, std::function<void(QJsonObject)> done)
{
    const bool remote = operation != u"install";
    if ((args.contains(u"adopt_local"_s) && !args.value(u"adopt_local"_s).isBool())
        || (args.contains(u"allow_offline_activation"_s) && !args.value(u"allow_offline_activation"_s).isBool()))
        return done(failure(u"Invalid extension release option"_s));
    const bool adoptLocal = args.value(u"adopt_local"_s).toBool();
    const bool allowOfflineActivation = operation != u"automatic"_s && args.value(u"allow_offline_activation"_s).toBool();
    if (adoptLocal && remote)
        return done(failure(u"--adopt-local is only supported for local installs"_s));
    if (remote && !onlineReleaseChecks()) return done(failure(u"Online extension checks are off"_s));
    if (d->releaseBusy || d->shuttingDown) return done(failure(u"Extension release manager is busy"_s));
    if (operation != u"check" && (!d->initialized || !d->backlogsLoaded))
        return done(failure(u"Extension report storage is not ready"_s));
    if (operation == u"download" && args.value("id").toString().isEmpty())
        return done(failure(u"Select an extension to update"_s));
    QStringList ids, local;
    const auto selected = args.value("id").toString();
    for (const auto &[id, entry] : d->entries) {
        const auto record = d->releases.records().value(id).toObject();
        const bool managed = !record.isEmpty() && (entry.manifest.valid || entry.manifest.status.state == ExtensionStatus::State::NeedsUpdate)
            && entry.manifest.path == d->releases.manifest(id, record);
        if (!managed) {
            if (!adoptLocal || (!entry.manifest.path.isEmpty() && QFileInfo::exists(entry.manifest.path)))
                local.append(id);
        }
        if (!remote || (!selected.isEmpty() && selected != id)) continue;
        if (record.contains("probation") || record.contains("restore_approval")) {
            if (id == selected) return done(failure(u"Extension activation in progress"_s));
            continue;
        }
        if (!managed || record.value("trust").toString() == u"unsigned" || record.value("repository").toString().isEmpty()) {
            if (id == selected) return done(failure(managed ? u"Release needs a signed update channel"_s : u"Extension is locally managed"_s));
            continue;
        }
        ids.append(id);
    }
    if (remote && !selected.isEmpty() && ids.isEmpty()) return done(failure(u"Unknown extension"_s));
    if (operation == u"install") ids.append(QString());
    d->releaseBusy = true;
    // Advance asynchronously so one check covers every eligible publisher even when one is unavailable.
    auto next = std::make_shared<std::function<void()>>();
    const std::weak_ptr<std::function<void()>> weak = next;
    *next = [this, operation, args, adoptLocal, allowOfflineActivation, ids, local, weak, done, errors = QStringList{}]() mutable {
        if (ids.isEmpty() || d->shuttingDown || (operation != u"install" && !onlineReleaseChecks())) {
            d->releaseBusy = false;
            d->scheduleAutoUpdate();
            if (!errors.isEmpty()) return done(failure(errors.join(u"\n"_s)));
            return done(handleIpc(u"extensions-status"_s, args));
        }
        const auto id = ids.takeFirst();
        if (operation == u"check") {
            d->pendingChecks.remove(id);
            if (needsCompatibilityReleaseCheck(id, d->autoEnabled(id))) d->incompatibleChecked.insert(id);
        }
        auto choices = args;
        choices.insert("id", id);
        const auto continuation = weak.lock();
        const bool automatic = operation == u"automatic";
        d->releases.prepare(this, automatic ? u"download"_s : operation, choices, local,
            [this, id, choices, automatic, operation, adoptLocal, allowOfflineActivation, continuation, &errors, done](QJsonObject result) {
                const auto failed = [&](QString message) {
                    errors.append(std::move(message));
                    (*continuation)();
                };
                const auto staged = result.value("record").toObject();
                const auto ext = result.value("id").toString();
                const auto path = d->releases.manifest(ext, staged);
                const auto cleanupStaged = [this, ext, staged, path] {
                    if (path.isEmpty()) return;
                    const auto active = d->releases.records().value(ext).toObject();
                    if (active.value("directory") != staged.value("directory")
                        && active.value("previous") != staged.value("directory"))
                        QDir(QFileInfo(path).absolutePath()).removeRecursively();
                };
                auto discardInactive = qScopeGuard(cleanupStaged);
                if (d->shuttingDown || (operation != u"install" && !onlineReleaseChecks())
                    || (automatic && !d->autoEnabled(id)))
                    return failed(u"Release operation canceled"_s);
                if (result.contains("error")) {
                    const auto reason = result.value("error").toString();
                    if (operation != u"install" && d->autoEnabled(id)) {
                        auto prior = d->releases.records().value(id).toObject();
                        prior.remove("review_digest");
                        prior.insert("auto_reason", reason.left(512));
                        d->releases.save(id, prior);
                        emit extensionsChanged();
                    }
                    return failed(reason);
                }
                auto record = d->releases.records().value(ext).toObject();
                if (result.contains("observed")) {
                    const auto observed = result.value("observed").toObject();
                    for (auto it = observed.begin(); it != observed.end(); ++it) record.insert(it.key(), it.value());
                    record.remove("auto_reason");
                    record.remove("review_digest");
                    const auto available = record.value("available").toObject();
                    const auto version = available.value("version").toString();
                    if (operation == u"check" && d->autoEnabled(ext) && !version.isEmpty()
                        && available.value("hold").toString().isEmpty() && version != record.value("failed_version").toString()) {
                        d->pendingUpdates.insert(ext);
                        if (auto *e = d->find(ext); e && d->mediaBusy(*e))
                            record.insert("auto_reason", u"Deferred until playback is idle"_s);
                    } else d->pendingUpdates.remove(ext);
                    if (!d->releases.save(ext, record)) return failed(u"Could not save the release observation"_s);
                    emit extensionsChanged();
                    if (result.contains("hold")) return failed(result.value("hold").toString());
                    return (*continuation)();
                }
                const auto prior = record;
                if ((automatic && staged.value("installed_digest") != prior.value("highest_digest"))
                    || (choices.contains("expected_digest") && staged.value("installed_digest") != choices.value("expected_digest")))
                    return failed(u"Release changed. Check for updates again."_s);
                auto *entry = d->find(ext);
                if (prior.contains("probation") || prior.contains("restore_approval"))
                    return failed(u"Extension activation in progress"_s);
                if (path.isEmpty() || !d->releases.verifyManagedFiles(ext, staged))
                    return failed(u"Invalid staged extension files"_s);
                record = staged;
                auto manifest = ExtensionManifestReader::read(path);
                if (adoptLocal) {
                    if (!prior.isEmpty())
                        return failed(u"Extension is already managed"_s);
                    if (d->hasLocalManifestOnDisk(ext))
                        return failed(u"Remove the local extension manifest before adopting a managed release"_s);
                    if (d->settings.setting(approvalKey(ext)).isEmpty())
                        return failed(u"No local approval found to adopt"_s);
                } else if (automatic) {
                    QString hold, reviewDigest;
                    if (!entry || !entry->approval.enabled || entry->approval.fingerprint.isEmpty()
                        || entry->approval.fingerprint != prior.value("approved_files").toString().toLatin1())
                        hold = u"Explicit extension approval required"_s;
                    else if (prior.value("fingerprint") != record.value("fingerprint") || prior.value("trust") != record.value("trust"))
                        hold = u"Publisher key changed. Confirm the new fingerprint explicitly."_s;
                    else if (prior.value("failed_version") == record.value("version"))
                        hold = u"Previous automatic activation failed"_s;
                    else if (manifest.status.state == ExtensionStatus::State::NeedsUpdate)
                        hold = manifest.status.compatibilityMessage();
                    else if (!manifest.valid) hold = u"Invalid staged extension manifest"_s;
                    else {
                        auto added = manifest.status.capabilities + manifest.status.optionalCapabilities;
                        for (const auto &granted : entry->approval.capabilities) added.removeAll(granted);
                        if (!added.isEmpty()) {
                            hold = u"Approve new capabilities: "_s + added.join(u", "_s);
                            reviewDigest = record.value("installed_digest").toString();
                        } else if (d->mediaBusy(*entry) || entry->opening || entry->removing || entry->updating) {
                            d->pendingUpdates.insert(ext);
                            hold = u"Deferred until the extension is idle"_s;
                        }
                    }
                    if (!hold.isEmpty()) {
                        auto observation = prior;
                        observation.insert("auto_reason", hold);
                        if (!reviewDigest.isEmpty()) observation.insert("review_digest", reviewDigest);
                        if (!d->releases.save(ext, observation)) return failed(u"Could not save the automatic update hold"_s);
                        emit extensionsChanged();
                        return (*continuation)();
                    }
                }
                if (path.isEmpty() || !manifest.valid || manifest.status.id != ext
                    || manifest.status.version != record.value("version").toString())
                    return failed(u"Invalid staged extension manifest"_s);
                if (!adoptLocal && (!entry || (prior.isEmpty() && entry->manifest.path.isEmpty()))
                    && !d->settings.setting(approvalKey(ext)).isEmpty())
                    return failed(u"Extension ID already has a locally managed approval. Remove the local manifest and pass --adopt-local to migrate."_s);
                if (entry && (entry->updating || entry->opening || entry->removing))
                    return failed(u"Extension approval or connection is changing"_s);
                record.insert("approved_files", QString::fromLatin1(manifest.fingerprint));
                const auto trust = record.value("trust").toString();
                QJsonObject receipt{{"ok", true}, {"accepted", true}, {"id", ext}, {"source", "managed"},
                    {"version", record.value("version")}, {"trust", trust == u"unsigned" ? u"Unverified"_s : trust}};

                bool shouldActivate = false;
                bool adoptingEnabled = false;
                QString priorApprovalRaw;
                Approval adoptedApproval;

                if (adoptLocal) {
                    priorApprovalRaw = d->settings.setting(approvalKey(ext));
                    adoptedApproval = readApproval(priorApprovalRaw);
                    QStringList added;
                    if (adoptedApproval.enabled) {
                        added = manifest.status.capabilities + manifest.status.optionalCapabilities;
                        if (!adoptedApproval.legacy) {
                            for (const auto &granted : adoptedApproval.capabilities) added.removeAll(granted);
                        }
                    }
                    if (!adoptedApproval.enabled || adoptedApproval.fingerprint.isEmpty() || !added.isEmpty()) {
                        if (!added.isEmpty()) {
                            record.insert("auto_reason", u"Approve new capabilities: "_s + added.join(u", "_s));
                            record.insert("review_digest", record.value("installed_digest"));
                        }
                        if (!d->releases.save(ext, record))
                            return failed(u"Could not activate the verified release"_s);
                        if (!entry) entry = &d->entries[ext];
                        if (entry->process) d->replaceProcess(*entry, u"Local extension replaced by managed release"_s);
                        const auto backlog = entry->manifest.status.outboxBacklog;
                        const auto oldest = entry->manifest.status.oldestUnackedMs;
                        entry->approval = adoptedApproval;
                        entry->enabled = false;
                        entry->manifest = std::move(manifest);
                        entry->manifest.status.outboxBacklog = backlog;
                        entry->manifest.status.oldestUnackedMs = oldest;
                        if (!added.isEmpty()) {
                            entry->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                            entry->manifest.status.message = u"Approve new capabilities: "_s + added.join(u", "_s);
                            receipt.insert(u"review_required"_s, true);
                            receipt.insert(u"added_capabilities"_s, QJsonArray::fromStringList(added));
                        } else {
                            entry->manifest.status.state = ExtensionStatus::State::Disabled;
                        }
                        emit extensionsChanged();
                        d->releaseBusy = false;
                        d->scheduleAutoUpdate();
                        done(receipt);
                        return;
                    }
                    shouldActivate = true;
                    adoptingEnabled = true;
                } else if (entry && entry->approval.enabled && !entry->approval.fingerprint.isEmpty()
                           && !prior.isEmpty()
                           && entry->approval.fingerprint == prior.value("approved_files").toString().toLatin1()) {
                    shouldActivate = true;
                    priorApprovalRaw = d->settings.setting(approvalKey(ext));
                }

                if (!shouldActivate) {
                    if (!d->releases.save(ext, record))
                        return failed(u"Could not activate the verified release"_s);
                    if (!entry) entry = &d->entries[ext];
                    const auto backlog = entry->manifest.status.outboxBacklog;
                    const auto oldest = entry->manifest.status.oldestUnackedMs;
                    entry->manifest = std::move(manifest);
                    entry->manifest.status.outboxBacklog = backlog;
                    entry->manifest.status.oldestUnackedMs = oldest;
                    if (entry->approval.enabled && !entry->approval.fingerprint.isEmpty()
                        && entry->approval.fingerprint != entry->manifest.fingerprint) {
                        entry->enabled = false;
                        entry->manifest.status.granted.clear();
                        entry->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                    }
                    emit extensionsChanged();
                    d->releaseBusy = false;
                    d->scheduleAutoUpdate();
                    done(receipt);
                    return;
                }

                auto activateStaged = [this, id, ext, operation, automatic, adoptingEnabled, prior, record,
                                       staged, path, manifest, priorApprovalRaw, adoptedApproval, receipt,
                                       cleanupStaged, continuation, &errors, done]() mutable {
                    if (d->shuttingDown || (operation != u"install" && !onlineReleaseChecks())
                        || (automatic && !d->autoEnabled(id))) {
                        cleanupStaged();
                        errors.append(u"Release operation canceled"_s);
                        (*continuation)();
                        return;
                    }
                    if (d->releases.records().value(ext).toObject() != prior) {
                        cleanupStaged();
                        errors.append(u"Extension release changed during activation check"_s);
                        (*continuation)();
                        return;
                    }
                    auto *currentEntry = d->find(ext);
                    if (automatic && (!currentEntry || d->mediaBusy(*currentEntry) || currentEntry->opening
                                      || currentEntry->removing || currentEntry->updating)) {
                        cleanupStaged();
                        if (currentEntry) {
                            d->pendingUpdates.insert(ext);
                            auto observation = prior;
                            observation.insert("auto_reason", u"Deferred until the extension is idle"_s);
                            d->releases.save(ext, observation);
                            emit extensionsChanged();
                        }
                        (*continuation)();
                        return;
                    }
                    if (currentEntry && (currentEntry->updating || currentEntry->opening || currentEntry->removing)) {
                        cleanupStaged();
                        errors.append(u"Extension approval or connection is changing"_s);
                        (*continuation)();
                        return;
                    }
                    if (adoptingEnabled) {
                        record.insert("probation", QJsonObject{{"adopt_local", true}, {"approval", priorApprovalRaw}});
                        record.insert("migrate_from", QString::fromLatin1(adoptedApproval.fingerprint));
                    } else {
                        record.insert("probation", QJsonObject{{"record", prior}, {"approval", priorApprovalRaw}});
                        if (currentEntry && currentEntry->approval.enabled && !currentEntry->approval.fingerprint.isEmpty())
                            record.insert("migrate_from", QString::fromLatin1(currentEntry->approval.fingerprint));
                    }
                    const QDeadlineTimer launchDeadline(d->timing.launchProbationMs);
                    if (!d->releases.save(ext, record)) {
                        if (d->releases.records().value(ext).toObject() == record)
                            d->rollbackRelease(ext, u"activation_failed"_s);
                        else
                            cleanupStaged();
                        errors.append(u"Could not activate the verified release"_s);
                        (*continuation)();
                        return;
                    }
                    if (!currentEntry) currentEntry = &d->entries[ext];
                    if (currentEntry->manifest.status.id.isEmpty()) currentEntry->manifest.status.id = ext;
                    if (currentEntry->manifest.status.name.isEmpty())
                        currentEntry->manifest.status.name = manifest.status.name;
                    if (adoptingEnabled) {
                        currentEntry->approval = adoptedApproval;
                        currentEntry->manifest.status.message.clear();
                    }
                    // Approval re-reads the verified candidate and rebinds the active account in the outbox transaction.
                    currentEntry->manifest.path = path;
                    approveUpdateInternal(ext, {}, true, [this, ext, automatic, launchDeadline, done, receipt](bool ok, QString reason) {
                        if (d->shuttingDown) {
                            d->releaseBusy = false;
                            done(failure(u"Release operation canceled"_s));
                            return;
                        }
                        if (automatic) {
                            if (ok) d->checkLaunch(ext, launchDeadline);
                            else d->rollbackRelease(ext, u"approval_failed"_s);
                            d->releaseBusy = false;
                            d->scheduleAutoUpdate();
                            done(ok ? receipt : failure(reason));
                            return;
                        }
                        if (!ok) {
                            d->pendingLaunchCompletions.insert(ext, [this, done, reason](bool, QString) {
                                d->releaseBusy = false;
                                d->scheduleAutoUpdate();
                                done(failure(reason));
                            });
                            d->rollbackRelease(ext, u"approval_failed"_s);
                            return;
                        }
                        d->pendingLaunchCompletions.insert(ext, [this, done, receipt](bool launchOk, QString launchCode) {
                            d->releaseBusy = false;
                            d->scheduleAutoUpdate();
                            if (launchOk) {
                                done(receipt);
                            } else if (launchCode == u"canceled"_s) {
                                done(failure(u"Release operation canceled"_s));
                            } else {
                                done(failure(u"Extension update rolled back ("_s + launchCode + u")"_s));
                            }
                        });
                        d->checkLaunch(ext, launchDeadline);
                    });
                };

                discardInactive.dismiss();
                if (!manifest.activationCheck.declared) {
                    activateStaged();
                    return;
                }

                d->activationCheck = std::make_unique<ExtensionActivationCheckRunner>(this);
                d->activationCheckIsRemote = (operation != u"install"_s);
                const QString stagedExecutable = manifest.status.executable;
                const ExtensionActivationCheck checkSpec = manifest.activationCheck;
                d->activationCheck->start(stagedExecutable, checkSpec, d->timing.activationCheckTimeoutOverrideMs,
                    [this, id, ext, operation, automatic, allowOfflineActivation, prior, staged,
                     cleanupStaged, activateStaged = std::move(activateStaged), continuation, &errors]
                    (ExtensionActivationCheckResult checkResult) mutable {
                        d->activationCheckIsRemote = false;
                        if (checkResult.outcome == ExtensionActivationCheckResult::Outcome::Canceled
                            || d->shuttingDown || (operation != u"install" && !onlineReleaseChecks())
                            || (automatic && !d->autoEnabled(id))) {
                            cleanupStaged();
                            errors.append(u"Release operation canceled"_s);
                            (*continuation)();
                            return;
                        }
                        if (checkResult.outcome == ExtensionActivationCheckResult::Outcome::Deferred
                            && !allowOfflineActivation) {
                            cleanupStaged();
                            if (!prior.isEmpty()) {
                                auto deferred = prior;
                                deferred.insert("highest", staged.value("highest"));
                                deferred.insert("highest_digest", staged.value("highest_digest"));
                                deferred.insert("available", QJsonObject{
                                    {"version", staged.value("version")}, {"hold", QString()}});
                                deferred.insert("auto_reason", deferredSelfCheckReasonText(checkResult.reason));
                                deferred.remove("review_digest");
                                d->releases.save(ext, deferred);
                                emit extensionsChanged();
                            }
                            if (!automatic) {
                                errors.append(u"Offline: activation self-check deferred ("_s
                                              + checkResult.reason + u")"_s);
                            }
                            (*continuation)();
                            return;
                        }
                        if (checkResult.outcome == ExtensionActivationCheckResult::Outcome::Failed) {
                            cleanupStaged();
                            const QString rollbackCode = checkResult.rollbackReason.isEmpty()
                                ? u"self_check_failed"_s : checkResult.rollbackReason;
                            if (!prior.isEmpty()) {
                                auto rejected = prior;
                                rejected.insert("highest", staged.value("highest"));
                                rejected.insert("highest_digest", staged.value("highest_digest"));
                                rejected.insert("failed_version", staged.value("version"));
                                rejected.insert("rollback_reason", rollbackCode);
                                rejected.insert("available", QJsonObject{});
                                rejected.remove("auto_reason");
                                rejected.remove("review_digest");
                                rejected.remove("migrate_from");
                                d->releases.save(ext, rejected);
                                emit extensionsChanged();
                            }
                            if (!automatic) {
                                errors.append(u"Activation self-check failed ("_s + rollbackCode + u")"_s);
                            }
                            (*continuation)();
                            return;
                        }
                        activateStaged();
                    });
            });
    };
    (*next)();
}

void ExtensionHost::approveUpdate(const QString &id, const QStringList &optionalGrants,
                                  std::function<void(bool, QString)> done)
{
    approveUpdateInternal(id, optionalGrants, false, std::move(done));
}

void ExtensionHost::approveUpdateInternal(const QString &id, const QStringList &optionalGrants,
                                          bool deferStart, std::function<void(bool, QString)> done)
{
    const auto finish = [done = std::move(done)](bool ok, QString message) {
        if (done) done(ok, std::move(message));
    };
    auto *entry = d->find(id);
    if (!entry || d->shuttingDown) { finish(false, QStringLiteral("Extension is unavailable")); return; }
    if (!d->initialized || !d->backlogsLoaded) { finish(false, QStringLiteral("Extension report storage is not ready")); return; }
    if (entry->updating) { finish(false, QStringLiteral("An update for this extension is already in progress")); return; }

    auto current = ExtensionManifestReader::read(entry->manifest.path);
    if (d->recordIncompatibility(*entry, current)) { finish(false, current.status.compatibilityMessage()); return; }
    const auto release = d->releases.records().value(id).toObject();
    if (!release.isEmpty() && entry->manifest.path == d->releases.manifest(id, release)
        && (release.value("approved_files").toString().toLatin1() != current.fingerprint
            || !d->releases.verifyManagedFiles(id, release))) {
        finish(false, u"Managed files changed. Install a verified release again."_s);
        return;
    }
    if (!current.valid || current.status.id != id) {
        finish(false, QStringLiteral("Extension manifest or executable is invalid"));
        return;
    }
    if (entry->manifest.status.message == QStringLiteral("Duplicate extension identifier")) {
        finish(false, QStringLiteral("Duplicate extension identifier"));
        return;
    }

    Approval approval{current.fingerprint, current.status.capabilities, true, false, current.status.version, requestedCapabilities(current.status)};
    for (const auto &cap : current.status.availableOptional)
        if (entry->approval.capabilities.contains(cap)) approval.capabilities.append(cap);
    for (const auto &cap : optionalGrants) {
        if (!current.status.availableOptional.contains(cap)) {
            finish(false, QStringLiteral("Optional capability is unavailable for this extension"));
            return;
        }
        if (!approval.capabilities.contains(cap)) approval.capabilities.append(cap);
    }
    current.status.granted = grantFor(current, approval);

    const auto *row = Impl::currentConnection(*entry);
    QByteArray oldFingerprint = entry->approval.fingerprint;
    if (oldFingerprint.isEmpty() && row && !row->fingerprint.isEmpty() && row->fingerprint != current.fingerprint) {
        oldFingerprint = row->fingerprint;
    }
    if (oldFingerprint.isEmpty() || oldFingerprint == current.fingerprint) {
        finish(false, QStringLiteral("No pending extension update"));
        return;
    }
    if (entry->opening || entry->removing) {
        finish(false, QStringLiteral("The account connection is changing"));
        return;
    }
    if (!row || row->fingerprint == current.fingerprint) {
        QStringList retained;
        for (const auto &cap : current.status.availableOptional)
            if (approval.capabilities.contains(cap)) retained.append(cap);
        const bool ok = setEnabledForFingerprint(id, true, false, retained, current.fingerprint, deferStart);
        if (ok && !release.isEmpty() && release.value("review_digest") == release.value("installed_digest")
            && !release.contains("probation")) {
            auto cleaned = release;
            cleaned.remove("review_digest");
            cleaned.remove("auto_reason");
            d->releases.save(id, cleaned);
            emit extensionsChanged();
        }
        finish(ok, ok ? QString() : d->error);
        return;
    }
    if (row->fingerprint != oldFingerprint) {
        finish(false, QStringLiteral("Saved connection does not match the approved extension"));
        return;
    }
    const ExtensionConnectionRef oldRef = row->status.ref;
    const QByteArray newFingerprint = current.fingerprint;
    entry->updating = true;
    d->invalidateSecretBinding(*entry);
    ExtensionConnectionOperation op;
    op.kind = ExtensionConnectionOperation::Kind::MigrateFingerprint;
    op.extension = id;
    op.fingerprint = oldFingerprint;
    op.newFingerprint = newFingerprint;
    op.ref = oldRef;
    d->outbox.connections(std::move(op),
        [this, id, approval, current = std::move(current), deferStart, finish]
        (QVector<ExtensionStoredConnection> rows, QString code) mutable {
            auto *e = d->find(id);
            if (!e || d->shuttingDown) { finish(false, QStringLiteral("Extension is unavailable")); return; }
            e->updating = false;
            if (!code.isEmpty()) {
                finish(false, QStringLiteral("Could not carry over saved session (%1)").arg(code));
                return;
            }
            e->connections = std::move(rows);
            if (!saveApproval(d->settings, id, approval)) {
                finish(false, QStringLiteral("Cannot save extension approval"));
                return;
            }
            d->invalidateCatalogue(*e, u"capability_denied"_s);
            d->clearCheckedProvenance(*e);
            e->approval = std::move(approval);
            const auto backlog = e->manifest.status.outboxBacklog;
            const auto oldest = e->manifest.status.oldestUnackedMs;
            e->manifest = std::move(current);
            e->manifest.status.outboxBacklog = backlog;
            e->manifest.status.oldestUnackedMs = oldest;
            if (e->disableStopTimer) {
                e->disableStopTimer->stop();
                e->disableStopTimer->deleteLater();
                e->disableStopTimer = nullptr;
            }
            d->invalidateSignIn(*e);
            d->replaceProcess(*e, QStringLiteral("Extension restarted after update"));
            d->clearBinding(*e, QStringLiteral("connection_replaced"));
            e->opening.reset();
            e->reopenOnly.reset();
            e->reopenRejected = false;
            e->allowAfterRemoval = false;
            e->blocked = false; e->crashes.clear(); e->retryAt = 0; e->wakeFailed = false;
            e->accountErrors.clear();
            e->errorConnection.clear();
            d->mediaResolver.notifySourceReadinessChanged(id, {}, true, {}, {});
            e->enabled = true;
            e->manifest.status.state = ExtensionStatus::State::Stopped;
            auto activeRelease = d->releases.records().value(id).toObject();
            if (!activeRelease.isEmpty() && activeRelease.value("review_digest") == activeRelease.value("installed_digest")
                && !activeRelease.contains("probation")) {
                activeRelease.remove("review_digest");
                activeRelease.remove("auto_reason");
                d->releases.save(id, activeRelease);
            }
            const auto *migrated = Impl::currentConnection(*e);
            if (!deferStart && migrated && e->manifest.status.granted.contains(u"connections"_s) && migrated->fingerprint == e->manifest.fingerprint) {
                d->start(*e, migrated->status.ref);
            }
            emit extensionsChanged();
            if (!deferStart) {
                d->tick();
                d->scheduleWakes();
            }
            finish(true, {});
        });
}

Async::RequestId ExtensionHost::listAccounts(const QString &id,
                                             std::function<void(Async::Result<QVector<ExtensionAccountEntry>>)> done)
{
    return d->request(id, QStringLiteral("accounts.list"), {},
        [this, id, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<QVector<ExtensionAccountEntry>> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                QVector<ExtensionAccountEntry> accounts;
                const auto raw = reply.value->value(QStringLiteral("accounts")).toArray();
                for (const auto &val : raw) {
                    const auto obj = val.toObject();
                    ExtensionAccountEntry entry;
                    entry.id = obj.value(QStringLiteral("id")).toString();
                    entry.label = plainText(obj.value(QStringLiteral("label")).toString()).left(120);
                    entry.handle = plainText(obj.value(QStringLiteral("handle")).toString()).left(120);
                    entry.active = obj.value(QStringLiteral("active")).toBool();
                    entry.isBrand = obj.value(QStringLiteral("is_brand")).toBool();
                    if (!entry.label.isEmpty() || !entry.id.isEmpty()) {
                        if (entry.active) {
                            if (auto *e = d->find(id)) {
                                if (e->accountLabel != entry.label || e->accountHandle != entry.handle) {
                                    e->accountLabel = entry.label;
                                    e->accountHandle = entry.handle;
                                    emit extensionsChanged();
                                }
                            }
                        }
                        accounts.append(std::move(entry));
                    }
                }
                result.value = std::move(accounts);
            }
            if (done) done(std::move(result));
        });
}

Async::RequestId ExtensionHost::switchAccount(const QString &id, const QString &accountId,
                                              const QString &label, const QString &handle,
                                              std::function<void(Async::Result<QJsonObject>)> done)
{
    if (accountId == ExtensionCatalogue::extensionOwnerAccountToken) {
        if (done) {
            QTimer::singleShot(0, this, [done = std::move(done)]() mutable {
                done({0, 0, Async::Status::Failed, {},
                      {QStringLiteral("invalid_connection"), QStringLiteral("Reserved account identifier")}});
            });
        }
        return 0;
    }
    QJsonObject params{{QStringLiteral("account_id"), accountId}};
    if (!label.isEmpty()) params.insert(QStringLiteral("label"), label);
    if (!handle.isEmpty()) params.insert(QStringLiteral("handle"), handle);
    return d->request(id, QStringLiteral("accounts.switch"), params,
        [this, id, label, handle, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            if (reply.ok()) {
                if (auto *e = d->find(id)) {
                    const QString nextLabel = plainText(reply.value->value(QStringLiteral("account_label")).toString()).left(120);
                    const QString nextHandle = plainText(reply.value->value(QStringLiteral("account_handle")).toString()).left(120);
                    e->accountLabel = nextLabel.isEmpty() ? label : nextLabel;
                    e->accountHandle = nextHandle.isEmpty() ? handle : nextHandle;
                    emit extensionsChanged();
                }
            }
            if (done) done(std::move(reply));
        });
}
bool ExtensionHost::beginSignIn(const QString &id, const ExtensionConnectionRef &connection, const QString &owner)
{
    auto *entry = d->find(id);
    if (!entry || !d->signInAvailable(*entry) || entry->binding != connection || owner.isEmpty()
        || (entry->signIn && entry->signIn->active())) return false;
    if (!d->signInSlotAvailable()) return false;
    if (entry->signIn) entry->signIn->deleteLater();
    entry->signIn = new ExtensionAuth(*entry->process, connection, entry->manifest.status.name, owner,
        ++d->nextRequest, [this, id, connection, entry] {
            entry->idleSince = now();
            if (entry->signIn && entry->signIn->view().state == ExtensionSignIn::State::Finished) {
                entry->accountErrors.clear();
                entry->errorConnection.clear();
                d->refreshServiceRouting(true);
                d->mediaResolver.notifySourceReadinessChanged(id, connection.id, true, {}, {});
            }
            emit extensionsChanged();
            emit signInChanged(id);
        }, this);
    entry->signIn->begin();
    emit extensionsChanged();
    emit signInChanged(id);
    return true;
}
ExtensionSignIn::View ExtensionHost::signInView(const QString &id, const QString &owner) const
{
    if (const auto *signIn = d->ownedSignIn(id, owner)) return signIn->view();
    return {};
}
void ExtensionHost::cancelSignIn(const QString &id, const QString &owner)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->end(ExtensionSignIn::State::Cancelled);
}
void ExtensionHost::answerSignIn(const QString &id, const QString &owner, const QString &ticket, const QString &value)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->answer(ticket, value);
}
std::shared_ptr<ExtensionSignIn::Launch> ExtensionHost::prepareSignInLaunch(const QString &id, const QString &owner,
                                                                        const QString &ticket)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) return signIn->prepareLaunch(ticket);
    return {};
}
void ExtensionHost::signInLaunched(const QString &id, const QString &owner, const QString &ticket, bool opened)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->launched(ticket, opened);
}
Async::RequestId ExtensionHost::invokeAction(const QString &id, const QString &action, const QJsonObject &input,
                                            std::function<void(Async::Result<ActionResult>)> done)
{
    const auto *entry = d->find(id);
    const bool exists = entry && std::any_of(entry->manifest.status.actions.cbegin(), entry->manifest.status.actions.cend(),
                                           [&](const auto &a) { return a.id == action; });
    if (!exists || QJsonDocument(input).toJson(QJsonDocument::Compact).size() > 16384) {
        const auto request = ++d->nextRequest;
        QTimer::singleShot(0, this, [done = std::move(done), request]() mutable {
            done({request, 0, Async::Status::Failed, {}, {QStringLiteral("invalid_extension_action"), QStringLiteral("Invalid extension action or input")}});
        });
        return request;
    }
    const auto routing = serviceRouting();
    return d->request(id, QStringLiteral("actions.invoke"), {{QStringLiteral("action"), action}, {QStringLiteral("input"), input}},
        [id, routing, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ActionResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ActionResult actionResult;
                actionResult.kind = reply.value->value(QStringLiteral("kind")).toString();
                bool valid = true;
                if (actionResult.kind == QStringLiteral("message"))
                    actionResult.message = plainText(reply.value->value(QStringLiteral("text")).toString());
                else if (actionResult.kind == QStringLiteral("enqueue") || actionResult.kind == QStringLiteral("play-next") || actionResult.kind == QStringLiteral("play-now")) {
                    const auto items = reply.value->value(QStringLiteral("items")).toArray();
                    valid = reply.value->value(QStringLiteral("items")).isArray() && items.size() <= 5000;
                    const QString connId = reply.value->value(QStringLiteral("connection")).toString();
                    for (const auto &value : items) {
                        const auto object = value.toObject();
                        const QString item = object.value(QStringLiteral("item")).toString();
                        Track track;
                        track.title = plainText(object.value(QStringLiteral("title")).toString());
                        if (item.isEmpty() || item.toUtf8().size() > 512 || item.contains(QChar::Null) || track.title.isEmpty()) { valid = false; break; }
                        track.path = MediaRef{id, item}.toUri();
                        track.artistName = plainText(object.value(QStringLiteral("artist")).toString());
                        track.albumArtistName = plainText(object.value(QStringLiteral("album_artist")).toString());
                        track.albumTitle = plainText(object.value(QStringLiteral("album")).toString());
                        track.date = plainText(object.value(QStringLiteral("date")).toString());
                        track.codec = plainText(object.value(QStringLiteral("codec")).toString());
                        track.durationMs = std::max<qint64>(0, object.value(QStringLiteral("duration_ms")).toInteger());
                        track.trackNumber = std::max(0, object.value(QStringLiteral("track_number")).toInt());
                        track.discNumber = std::max(0, object.value(QStringLiteral("disc_number")).toInt());
                        track.sampleRateHz = std::max(0, object.value(QStringLiteral("sample_rate_hz")).toInt());
                        track.bitDepth = std::max(0, object.value(QStringLiteral("bit_depth")).toInt());
                        track.channels = std::max(0, object.value(QStringLiteral("channels")).toInt());
                        const QString scope = object.value(QStringLiteral("scope")).toString().trimmed();
                        const QString service = object.value(QStringLiteral("service")).toString().trimmed();
                        const QString listing = object.value(QStringLiteral("listing")).toString().trimmed();
                        if (!listing.isEmpty()) track.extensionListingId = listing;
                        applyEffectiveActionItemScope(track, routing.get(), id, connId, scope, service, item, listing);
                        const QString likeStatus = plainText(object.value(QStringLiteral("like_status")).toString()).toLower();
                        if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
                            || likeStatus == QLatin1String("indifferent")) {
                            track.extensionLikeStatus = likeStatus;
                        }
                        const QString albumKey = plainText(object.value(QStringLiteral("album_key")).toString());
                        if (!albumKey.isEmpty() && albumKey.size() <= 512) track.extensionAlbumKey = albumKey;
                        const QString artistKey = plainText(object.value(QStringLiteral("artist_key")).toString());
                        if (!artistKey.isEmpty() && artistKey.size() <= 512) track.extensionArtistKey = artistKey;
                        const QString isrc = plainText(object.value(QStringLiteral("isrc")).toString());
                        if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
                            track.isrc = isrc;
                        if (const auto art = object.value(QStringLiteral("artwork")).toObject(); !art.isEmpty()) {
                            track.extensionArtworkRef = art.value(QStringLiteral("ref")).toString();
                            track.extensionArtworkSha256 = art.value(QStringLiteral("sha256")).toString();
                            track.extensionArtworkWidth = std::max(0, art.value(QStringLiteral("w")).toInt());
                            track.extensionArtworkHeight = std::max(0, art.value(QStringLiteral("h")).toInt());
                            track.extensionArtworkProvisional = art.value(QStringLiteral("provisional")).isBool()
                                && art.value(QStringLiteral("provisional")).toBool();
                        }
                        actionResult.tracks.append(std::move(track));
                    }
                } else valid = false;
                if (valid) result.value = std::move(actionResult);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_action_result"), QStringLiteral("Extension returned an invalid action result")};
                }
            }
            done(std::move(result));
        });
}

namespace {

bool parseExtensionTrackObject(const QString &extensionId, const QJsonObject &object, Track &out)
{
    const QString item = object.value(QStringLiteral("item")).toString();
    out.title = plainText(object.value(QStringLiteral("title")).toString());
    if (item.isEmpty() || item.toUtf8().size() > 512 || item.contains(QChar::Null) || out.title.isEmpty()) {
        return false;
    }
    out.path = MediaRef{extensionId, item}.toUri();
    out.artistName = plainText(object.value(QStringLiteral("artist")).toString());
    out.albumArtistName = plainText(object.value(QStringLiteral("album_artist")).toString());
    out.albumTitle = plainText(object.value(QStringLiteral("album")).toString());
    out.date = plainText(object.value(QStringLiteral("date")).toString());
    out.codec = plainText(object.value(QStringLiteral("codec")).toString());
    out.durationMs = std::max<qint64>(0, object.value(QStringLiteral("duration_ms")).toInteger());
    out.trackNumber = std::max(0, object.value(QStringLiteral("track_number")).toInt());
    out.discNumber = std::max(0, object.value(QStringLiteral("disc_number")).toInt());
    out.sampleRateHz = std::max(0, object.value(QStringLiteral("sample_rate_hz")).toInt());
    out.bitDepth = std::max(0, object.value(QStringLiteral("bit_depth")).toInt());
    out.channels = std::max(0, object.value(QStringLiteral("channels")).toInt());
    if (const auto art = object.value(QStringLiteral("artwork")).toObject(); !art.isEmpty()) {
        out.extensionArtworkRef = art.value(QStringLiteral("ref")).toString();
        out.extensionArtworkSha256 = art.value(QStringLiteral("sha256")).toString();
        out.extensionArtworkWidth = std::max(0, art.value(QStringLiteral("w")).toInt());
        out.extensionArtworkHeight = std::max(0, art.value(QStringLiteral("h")).toInt());
        out.extensionArtworkProvisional = art.value(QStringLiteral("provisional")).isBool()
            && art.value(QStringLiteral("provisional")).toBool();
    }
    const QString likeStatus = plainText(object.value(QStringLiteral("like_status")).toString()).toLower();
    if (likeStatus == QLatin1String("like") || likeStatus == QLatin1String("dislike")
        || likeStatus == QLatin1String("indifferent")) {
        out.extensionLikeStatus = likeStatus;
    }
    const QString albumKey = plainText(object.value(QStringLiteral("album_key")).toString());
    if (!albumKey.isEmpty() && albumKey.size() <= 512) out.extensionAlbumKey = albumKey;
    const QString artistKey = plainText(object.value(QStringLiteral("artist_key")).toString());
    if (!artistKey.isEmpty() && artistKey.size() <= 512) out.extensionArtistKey = artistKey;
    const QString isrc = plainText(object.value(QStringLiteral("isrc")).toString());
    if (!isrc.isEmpty() && isrc.size() <= 32 && !isrc.contains(QLatin1String("://")))
        out.isrc = isrc;
    return true;
}

bool parseRadioPageObject(const QString &extensionId, const QJsonObject &reply, ExtensionRadioPage &out)
{
    out.sessionId = reply.value(QStringLiteral("session_id")).toString();
    if (out.sessionId.isEmpty() || out.sessionId.toUtf8().size() > 512) {
        return false;
    }
    out.title = plainText(reply.value(QStringLiteral("title")).toString());
    out.nextCursor = reply.value(QStringLiteral("next_cursor")).isString()
        ? reply.value(QStringLiteral("next_cursor")).toString()
        : QString{};
    if (!reply.value(QStringLiteral("tracks")).isArray()) {
        return false;
    }
    const auto tracksArr = reply.value(QStringLiteral("tracks")).toArray();
    if (tracksArr.size() > 500) {
        return false;
    }
    const auto binding = ExtensionConnectionRef::read(reply);
    out.accountPin = binding ? binding->id : QString{};
    out.tracks.reserve(tracksArr.size());
    for (const auto &value : tracksArr) {
        const auto obj = value.toObject();
        Track track;
        if (!parseExtensionTrackObject(extensionId, obj, track)) {
            return false;
        }
        const QString scope = obj.value(QStringLiteral("scope")).toString().trimmed().toLower();
        const QString listing = obj.value(QStringLiteral("listing")).toString().trimmed();
        if (!listing.isEmpty()) track.extensionListingId = listing;
        if (scope != QLatin1String("public") && listing.isEmpty()) {
            track.extensionConnectionId = out.accountPin;
        }
        out.tracks.append(std::move(track));
    }
    if (reply.contains(QStringLiteral("chips"))) {
        if (!reply.value(QStringLiteral("chips")).isArray()) {
            return false;
        }
        const auto chipsArr = reply.value(QStringLiteral("chips")).toArray();
        if (chipsArr.size() > 32) {
            return false;
        }
        for (const auto &value : chipsArr) {
            const auto obj = value.toObject();
            const QString chipId = obj.value(QStringLiteral("id")).toString();
            const QString label = plainText(obj.value(QStringLiteral("label")).toString());
            if (chipId.isEmpty() || chipId.toUtf8().size() > 512 || label.isEmpty() || label.size() > 80) {
                return false;
            }
            out.chips.append({chipId, label, obj.value(QStringLiteral("active")).toBool()});
        }
    }
    return true;
}

} // namespace

static bool validPlaylistCursor(const QJsonValue &cursor)
{
    return cursor.isNull() || cursor.isUndefined()
        || (cursor.isString() && !cursor.toString().isEmpty() && !cursor.toString().contains(QChar::Null));
}

Async::RequestId ExtensionHost::listExtensionPlaylists(const QString &id, const QString &cursor,
                                                       std::function<void(Async::Result<ExtensionPlaylistList>)> done,
                                                      const QString &accountPin)
{
    QJsonObject params;
    if (!cursor.isEmpty()) params.insert(QStringLiteral("cursor"), cursor);
    return d->requestTrackAction(id, QStringLiteral("playlists.list"), std::move(params), accountPin,
        [done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionPlaylistList> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                const auto arr = reply.value->value(QStringLiteral("playlists")).toArray();
                bool valid = reply.value->value(QStringLiteral("playlists")).isArray() && arr.size() <= 500
                    && validPlaylistCursor(reply.value->value(u"next"_s));
                QSet<QString> ids;
                ExtensionPlaylistList list;
                list.nextCursor = reply.value->value(QStringLiteral("next")).isString()
                    ? reply.value->value(QStringLiteral("next")).toString() : QString{};
                for (const auto &val : arr) {
                    const auto obj = val.toObject();
                    ExtensionPlaylistSummary summary;
                    summary.id = obj.value(QStringLiteral("id")).toString();
                    summary.title = plainText(obj.value(QStringLiteral("title")).toString());
                    summary.revision = obj.value(QStringLiteral("revision")).toString();
                    summary.itemCount = obj.value(QStringLiteral("item_count")).toInt(-1);
                    summary.editable = obj.value(QStringLiteral("editable")).toBool(false);
                    if (summary.id.trimmed().isEmpty() || summary.id.toUtf8().size() > 512 || summary.title.isEmpty()
                        || summary.id.contains(QChar::Null) || ids.contains(summary.id)) {
                        valid = false;
                        break;
                    }
                    ids.insert(summary.id);
                    list.playlists.append(std::move(summary));
                }
                if (valid) result.value = std::move(list);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_playlist_list"), QStringLiteral("Extension returned an invalid playlist list")};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::readExtensionPlaylist(const QString &id, const QString &playlistId, const QString &cursor,
                                                      std::function<void(Async::Result<ExtensionPlaylistDetail>)> done,
                                                      const QString &accountPin)
{
    QJsonObject params{{QStringLiteral("playlist_id"), playlistId}};
    if (!cursor.isEmpty()) params.insert(QStringLiteral("cursor"), cursor);
    return d->requestTrackAction(id, QStringLiteral("playlists.read"), std::move(params), accountPin,
        [id, playlistId, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionPlaylistDetail> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionPlaylistDetail detail;
                detail.playlistId = reply.value->value(QStringLiteral("playlist_id")).toString();
                detail.title = plainText(reply.value->value(QStringLiteral("title")).toString());
                detail.revision = reply.value->value(QStringLiteral("revision")).toString();
                detail.editable = reply.value->value(QStringLiteral("editable")).toBool(false);
                detail.complete = reply.value->value(u"complete"_s).toBool();
                detail.collectionKind = reply.value->value(u"collection_kind"_s).toString();
                detail.ordering = reply.value->value(u"ordering"_s).toString();
                const auto total = reply.value->value(u"total_count"_s);
                detail.totalCount = total.toInt(-1);
                for (const auto &value : reply.value->value(u"available_orderings"_s).toArray())
                    detail.availableOrderings.append(value.toString());
                detail.nextCursor = reply.value->value(QStringLiteral("next")).isString()
                    ? reply.value->value(QStringLiteral("next")).toString() : QString{};
                const auto itemsVal = reply.value->value(QStringLiteral("items"));
                const auto itemsArr = itemsVal.toArray();
                bool valid = !playlistId.isEmpty() && detail.playlistId == playlistId && !detail.revision.trimmed().isEmpty()
                    && validPlaylistCursor(reply.value->value(u"next"_s))
                    && (total.isUndefined() || total.isNull() || detail.totalCount >= 0)
                    && itemsVal.isArray() && itemsArr.size() <= 5000;
                QSet<QString> keys;
                const QString connId = reply.value->value(QStringLiteral("connection")).toString();
                for (const auto &val : itemsArr) {
                    const auto obj = val.toObject();
                    ExtensionPlaylistItem entry;
                    entry.item = obj.value(QStringLiteral("item")).toString();
                    entry.occurrenceKey = obj.value(QStringLiteral("occurrence_key")).toString();
                    qint64 added = 0;
                    if (extensionPositiveInteger(obj.value(u"added_at_ms"_s), added)) entry.addedAtMs = added;
                    auto display = obj;
                    if (display.value(u"title"_s).toString().isEmpty()) display.insert(u"title"_s, entry.item);
                    if (entry.occurrenceKey.trimmed().isEmpty() || entry.occurrenceKey.contains(QChar::Null)
                        || keys.contains(entry.occurrenceKey) || !parseExtensionTrackObject(id, display, entry.track)) {
                        valid = false;
                        break;
                    }
                    const QString scope = obj.value(QStringLiteral("scope")).toString().trimmed().toLower();
                    const QString listing = obj.value(QStringLiteral("listing")).toString().trimmed();
                    if (!listing.isEmpty()) entry.track.extensionListingId = listing;
                    if (scope != QLatin1String("public") && listing.isEmpty()
                        && entry.track.extensionConnectionId.isEmpty() && !connId.isEmpty()) {
                        entry.track.extensionConnectionId = connId;
                    }
                    entry.track.queueOccurrenceId = entry.occurrenceKey;
                    keys.insert(entry.occurrenceKey);
                    detail.items.append(std::move(entry));
                }
                if (valid) result.value = std::move(detail);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_playlist_detail"), QStringLiteral("Extension returned an invalid playlist detail")};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::applyExtensionPlaylistDiff(const QString &id, const QString &playlistId,
                                                           const QString &expectedRevision,
                                                           const QVector<ExtensionPlaylistDiffOp> &ops,
                                                           std::function<void(Async::Result<ExtensionPlaylistApplyResult>)> done,
                                                           const QString &accountPin, bool confirmedReadd)
{
    QJsonObject params;
    if (confirmedReadd) params.insert(QStringLiteral("confirm_readd"), true);
    if (!playlistId.isEmpty()) params.insert(QStringLiteral("playlist_id"), playlistId);
    if (!expectedRevision.isEmpty()) params.insert(QStringLiteral("expected_revision"), expectedRevision);
    QJsonArray opsArr;
    for (const auto &op : ops) opsArr.append(op.toJson());
    params.insert(QStringLiteral("ops"), opsArr);
    return d->requestTrackAction(id, QStringLiteral("playlists.apply_diff"), std::move(params), accountPin,
        [playlistId, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionPlaylistApplyResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionPlaylistApplyResult applied;
                applied.playlistId = reply.value->value(QStringLiteral("playlist_id")).toString();
                applied.revision = reply.value->value(QStringLiteral("revision")).toString();
                bool valid = !applied.playlistId.isEmpty() && !applied.revision.trimmed().isEmpty()
                    && (playlistId.isEmpty() || playlistId == applied.playlistId);
                QSet<QString> seenKeys;
                if (reply.value->contains(QStringLiteral("occurrence_keys"))) {
                    const auto keysVal = reply.value->value(QStringLiteral("occurrence_keys"));
                    if (!keysVal.isArray()) {
                        valid = false;
                    } else {
                        for (const auto &val : keysVal.toArray()) {
                            const auto obj = val.toObject();
                            const QString item = obj.value(QStringLiteral("item")).toString();
                            const QString occ = obj.value(QStringLiteral("occurrence_key")).toString();
                            if (item.isEmpty() || occ.isEmpty() || seenKeys.contains(occ)) { valid = false; break; }
                            seenKeys.insert(occ);
                            applied.occurrenceKeys.append({item, occ});
                        }
                    }
                }
                if (valid) result.value = std::move(applied);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_playlist_apply"), QStringLiteral("Extension returned an invalid playlist diff reply")};
                }
            }
            done(std::move(result));
        });
}

Async::RequestId ExtensionHost::sendTrackFeedback(const QString &id, const QString &item, const QString &feedback,
                                                  std::function<void(Async::Result<ExtensionTrackFeedbackResult>)> done,
                                                  const QString &connectionId)
{
    QJsonObject params{{QStringLiteral("item"), item}, {QStringLiteral("feedback"), feedback}};
    if (!connectionId.isEmpty()) params.insert(QStringLiteral("connection"), connectionId);
    return d->request(id, QStringLiteral("track.feedback"), params,
        [done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionTrackFeedbackResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionTrackFeedbackResult fb{
                    reply.value->value(QStringLiteral("item")).toString(),
                    reply.value->value(QStringLiteral("feedback")).toString()
                };
                if (!fb.item.isEmpty() && (fb.feedback == QStringLiteral("like")
                    || fb.feedback == QStringLiteral("dislike") || fb.feedback == QStringLiteral("clear"))) {
                    result.value = std::move(fb);
                } else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_feedback_reply"), QStringLiteral("Extension returned an invalid feedback reply")};
                }
            }
            done(std::move(result));
        });
}

bool ExtensionHost::canSendTrackFeedback(const QString &extensionId) const
{
    const auto *entry = d->find(extensionId);
    return entry && entry->enabled
        && entry->manifest.status.granted.contains(QStringLiteral("playlists.write"));
}

bool ExtensionHost::extensionUsesConnections(const QString &extensionId) const
{
    const auto routing = serviceRouting();
    const auto entry = routing->extension(extensionId);
    if (!entry) return false;
    // Verified grants determine whether a transport request needs an account binding.
    return routing->observationOwnersReady() ? entry->usesConnections : entry->hasAccountConnections();
}

QString ExtensionHost::activeConnectionId(const QString &extensionId) const
{
    const auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || !entry->binding || entry->opening || entry->removing
        || !entry->process || !entry->process->ready()) {
        return {};
    }
    return entry->binding->id;
}

Track::PersistedDisplayFields ExtensionHost::sharedExtensionDisplay(const Track &track) const
{
    const auto routing = serviceRouting();
    std::optional<muzaiten::domain::CoreStore> core;
    if (d->catalogueOwner) {
        if (auto opened = muzaiten::domain::CoreStore::open(d->catalogueOwner->ratingCorePath()))
            core.emplace(std::move(*opened));
    }
    return sharedExtensionDisplayFields(track, core ? &*core : nullptr, routing.get(),
                                        d->makePublicCacheLookup(routing));
}

PublicMetadataCacheLookup ExtensionHost::publicMetadataCacheLookup() const
{
    return d->makePublicCacheLookup(serviceRouting());
}

void ExtensionHost::notePublicTrackMetadata(const QString &ownerCacheKey, const QString &title, qint64 durationMs)
{
    if (!ownerCacheKey.startsWith(QStringLiteral("ext-owner|0|"))) return;
    if (title.isEmpty() && durationMs <= 0) return;
    QMutexLocker lock(&d->publicCache->mutex);
    auto &entry = d->publicCache->cachedByOwnerKey[ownerCacheKey];
    if (entry.title.isEmpty() && !title.isEmpty()) entry.title = title;
    if (entry.durationMs <= 0 && durationMs > 0) entry.durationMs = durationMs;
    entry.found = true;
}

ExtensionRadioSeed ExtensionHost::radioSeedFromTrack(const QString &extensionId, const Track &seedTrack,
                                                     const QString &accountPin) const
{
    const auto routing = serviceRouting();
    const auto extEntry = routing ? routing->extension(extensionId) : std::nullopt;
    const QString targetConn = accountPin.isEmpty() && extEntry ? extEntry->activeConnectionId : accountPin;
    QSet<QString> allowedConnections;
    if (!targetConn.isEmpty()) allowedConnections.insert(targetConn);
    if (extEntry && extEntry->activeConnectionId == targetConn) {
        if (!extEntry->activeAccountId.isEmpty()) allowedConnections.insert(extEntry->activeAccountId);
        for (const QString &cid : extEntry->activeAccountConnectionIds) {
            if (!cid.isEmpty()) allowedConnections.insert(cid);
        }
    }
    std::optional<muzaiten::domain::CoreStore> core;
    if (d->catalogueOwner) {
        if (auto opened = muzaiten::domain::CoreStore::open(d->catalogueOwner->ratingCorePath()))
            core.emplace(std::move(*opened));
    }
    const auto display = extensionFacingDisplayFields(
        seedTrack, extensionId, targetConn, allowedConnections,
        core ? &*core : nullptr, routing.get(), d->makePublicCacheLookup(routing));
    const bool isExtensionRow = seedTrack.hasServiceSource() || !seedTrack.extensionListingId.isEmpty();
    ExtensionRadioSeed seed;
    seed.kind = QStringLiteral("track");
    seed.title = (!isExtensionRow && display.title.isEmpty()) ? seedTrack.filename : display.title;
    seed.artist = display.artistName.isEmpty() ? display.albumArtistName : display.artistName;
    seed.album = display.albumTitle;
    seed.durationMs = display.durationMs;
    return seed;
}

Async::RequestId ExtensionHost::startExtensionRadio(const QString &id, const ExtensionRadioSeed &seed, const QString &chip,
                                                    std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                      const QString &accountPin)
{
    QJsonObject params{{QStringLiteral("seed"), seed.toJson()}};
    if (!chip.isEmpty()) params.insert(QStringLiteral("chip"), chip);
    const auto route = serviceRouting()->extension(id);
    const auto pin = accountPin.isEmpty() && route ? route->activeConnectionId : accountPin;
    return d->requestTrackAction(id, QStringLiteral("radio.start"), std::move(params), pin,
        [id, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_radio_reply"), QStringLiteral("Extension returned an invalid radio page")};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}

Async::RequestId ExtensionHost::nextExtensionRadio(const QString &id, const QString &sessionId, const QString &cursor,
                                                   std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                   const QString &accountPin)
{
    QJsonObject params{{QStringLiteral("session_id"), sessionId}, {QStringLiteral("cursor"), cursor}};
    return d->requestTrackAction(id, QStringLiteral("radio.next"), std::move(params), accountPin,
        [id, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_radio_reply"), QStringLiteral("Extension returned an invalid radio continuation")};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}

Async::RequestId ExtensionHost::tuneExtensionRadio(const QString &id, const QString &sessionId, const QString &chip,
                                                   std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                                   const QString &accountPin)
{
    QJsonObject params{{QStringLiteral("session_id"), sessionId}, {QStringLiteral("chip"), chip}};
    return d->requestTrackAction(id, QStringLiteral("radio.tune"), std::move(params), accountPin,
        [id, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ExtensionRadioPage> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ExtensionRadioPage page;
                if (parseRadioPageObject(id, *reply.value, page)) result.value = std::move(page);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_radio_reply"), QStringLiteral("Extension returned an invalid radio tune reply")};
                }
            }
            done(std::move(result));
        }, extensionUsesConnections(id));
}
Async::RequestId ExtensionHost::requestCatalogue(QObject &owner, const QString &id, const ExtensionConnectionRef &connection,
                                                 ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done)
{
    return d->requestCatalogue(owner, id, connection, std::move(query), std::move(done));
}
Async::RequestId ExtensionHost::requestArtwork(QObject &owner, const ExtensionCatalogue::Session &session,
                                               const ExtensionCatalogue::Artwork &artwork, ExtensionArtwork::Reply done)
{
    return d->requestArtwork(owner, session, artwork, std::move(done));
}
std::optional<ExtensionArtwork::CacheKey> ExtensionHost::trackThumbnailCacheKey(
    const QString &extensionId, const QString &connectionId, const QString &artworkRef, const QString &sha256Hex,
    ExtensionArtwork::Size size) const
{
    using namespace ExtensionArtwork;
    if (extensionId.isEmpty() || artworkRef.isEmpty() || sha256Hex.size() != 64 || d->shuttingDown) {
        return std::nullopt;
    }
    const QByteArray digest = QByteArray::fromHex(sha256Hex.toLatin1());
    if (digest.size() != 32) return std::nullopt;
    const auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->removing
        || entry->approval.fingerprint != entry->manifest.fingerprint) return std::nullopt;
    const auto current = serviceRouting()->connectionForAccountPin(extensionId, connectionId);
    if (!current) return std::nullopt;
    const auto *stored = d->currentConnection(*entry);
    const auto conn = entry->binding.value_or(stored ? stored->status.ref : ExtensionConnectionRef{});
    if (!current->isEmpty() && conn.id != *current) return std::nullopt;
    if (conn.id.isEmpty()) return std::nullopt;
    ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
    ExtensionCatalogue::Artwork descriptor{artworkRef, digest, std::nullopt, std::nullopt, {}};
    return ExtensionArtwork::cacheKey(session, descriptor, size);
}

Async::RequestId ExtensionHost::requestTrackThumbnail(
    const QString &extensionId, const QString &connectionId, const QString &artworkRef,
    std::function<void(QByteArray, int, std::optional<ExtensionArtwork::CacheKey>)> done,
    const QString &sha256Hex,
    ExtensionArtwork::Size size)
{
    if (!done) return 0;
    return requestTrackThumbnailDetailed(
        extensionId, connectionId, artworkRef,
        [done = std::move(done)](QByteArray rgba, int side, std::optional<ExtensionArtwork::CacheKey> key, QString) mutable {
            done(std::move(rgba), side, std::move(key));
        },
        sha256Hex, size);
}

Async::RequestId ExtensionHost::requestTrackThumbnailDetailed(
    const QString &extensionId, const QString &connectionId, const QString &artworkRef,
    std::function<void(QByteArray, int, std::optional<ExtensionArtwork::CacheKey>, QString)> done,
    const QString &sha256Hex,
    ExtensionArtwork::Size size)
{
    using namespace ExtensionArtwork;
    const auto fail = [this, &done](QString code) -> Async::RequestId {
        if (done) {
            QTimer::singleShot(0, this, [done = std::move(done), code = std::move(code)]() mutable {
                done({}, 0, {}, std::move(code));
            });
        }
        return 0;
    };
    if (!done) return 0;
    if (extensionId.isEmpty() || artworkRef.isEmpty()) {
        return fail(QStringLiteral("invalid_ref"));
    }
    if (d->shuttingDown) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->blocked || entry->removing
        || !entry->manifest.status.granted.contains(ExtensionArtwork::capability)) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId, connectionId);
    if (!current) {
        return fail(QStringLiteral("stale_connection"));
    }
    ExtensionConnectionRef conn;
    if (entry->binding && entry->process && entry->process->running()) {
        conn = *entry->binding;
        ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
        const QString admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == conn);
            });
        if (!admissionErr.isEmpty() && admissionErr != u"extension_unavailable"_s
            && !(admissionErr == u"unavailable"_s && !hasArtworkReadiness)) {
            return fail(admissionErr);
        }
    } else {
        const auto *storedConn = d->currentConnection(*entry);
        const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
        if (!hasStoredConn || (!current->isEmpty() && storedConn->status.ref.id != *current)) {
            return fail(QStringLiteral("extension_unavailable"));
        }
        if (!d->start(*entry, storedConn->status.ref)) {
            return fail(QStringLiteral("extension_unavailable"));
        }
        conn = storedConn->status.ref;
    }
    if (!current->isEmpty() && conn.id != *current) {
        return fail(QStringLiteral("stale_connection"));
    }
    if (static_cast<int>(size) <= static_cast<int>(ExtensionArtwork::playbackSize)
        && d->matchesPlaybackCover(extensionId, conn.id, artworkRef)) {
        if (!d->playbackCoverRgba.isEmpty()) {
            d->deliverSinglePlaybackThumb(*d->playbackCover, size, sha256Hex, {std::move(done)});
            return ++d->nextRequest;
        }
        if (!d->playbackCoverFailureCode.isEmpty()) {
            return fail(d->playbackCoverFailureCode);
        }
        if (d->playbackCoverRequest != 0 || !d->waitingPlaybackCover.isNull() || d->playbackCoverOfferFresh) {
            d->playbackCoverThumbWaiters.append({size, sha256Hex, {std::move(done)}});
            return ++d->nextRequest;
        }
    }
    const QString key = extensionId + QLatin1Char('|') + conn.id + QLatin1Char('|')
        + artworkRef + QLatin1Char('|') + QString::number(static_cast<int>(size));
    if (const auto activeIt = d->activeTrackThumbCallbacks.find(key); activeIt != d->activeTrackThumbCallbacks.end()) {
        activeIt.value().append(std::move(done));
        return ++d->nextRequest;
    }
    for (auto &queued : d->pendingTrackThumbs) {
        if (queued.key == key) {
            if (queued.sha256Hex.isEmpty() && sha256Hex.size() == 64) queued.sha256Hex = sha256Hex;
            queued.callbacks.append(std::move(done));
            return ++d->nextRequest;
        }
    }
    if (d->pendingTrackThumbs.size() >= 256) {
        return fail(QStringLiteral("resource_busy"));
    }
    Impl::PendingTrackThumb job;
    job.key = key;
    job.extensionId = extensionId;
    job.connectionId = conn.id;
    job.artworkRef = artworkRef;
    job.sha256Hex = sha256Hex;
    job.size = size;
    job.deadlineMs = now() + 20000;
    job.callbacks.append(std::move(done));
    d->pendingTrackThumbs.append(std::move(job));
    d->syncMaintenanceTimer();
    d->pumpPendingTrackThumbnails();
    return ++d->nextRequest;
}
Async::RequestId ExtensionHost::requestTrackArtworkBytes(
    const QString &extensionId, const QString &connectionId, const QString &artworkRef,
    std::function<void(ExtensionArtwork::VerifiedBytes, QString)> done,
    const QString &sha256Hex,
    int targetTier,
    bool highPriority,
    const QString &mediaItem)
{
    using namespace ExtensionArtwork;
    const auto fail = [this, &done](QString code) -> Async::RequestId {
        if (done) {
            QTimer::singleShot(0, this, [done = std::move(done), code = std::move(code)]() mutable {
                done({}, std::move(code));
            });
        }
        return 0;
    };
    if (!done) return 0;
    const QString trimmedItem = mediaItem.trimmed();
    if (extensionId.isEmpty() || (artworkRef.isEmpty() && trimmedItem.isEmpty())) {
        return fail(QStringLiteral("invalid_ref"));
    }
    if (d->shuttingDown) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    auto *entry = d->find(extensionId);
    if (!entry || !entry->enabled || entry->blocked || entry->removing
        || !entry->manifest.status.granted.contains(ExtensionArtwork::capability)) {
        return fail(QStringLiteral("extension_unavailable"));
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId, connectionId);
    if (!current) {
        return fail(QStringLiteral("stale_connection"));
    }
    ExtensionConnectionRef conn;
    if (entry->binding && entry->process && entry->process->running()) {
        conn = *entry->binding;
        ExtensionCatalogue::Session session{extensionId, entry->approval.fingerprint, entry->generation, conn};
        const QString admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry->manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == conn);
            });
        if (!admissionErr.isEmpty() && admissionErr != u"extension_unavailable"_s
            && !(admissionErr == u"unavailable"_s && !hasArtworkReadiness)) {
            return fail(admissionErr);
        }
    } else {
        const auto *storedConn = d->currentConnection(*entry);
        const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
        if (!hasStoredConn || (!current->isEmpty() && storedConn->status.ref.id != *current)) {
            return fail(QStringLiteral("extension_unavailable"));
        }
        if (!d->start(*entry, storedConn->status.ref)) {
            return fail(QStringLiteral("extension_unavailable"));
        }
        conn = storedConn->status.ref;
    }
    if (!current->isEmpty() && conn.id != *current) {
        return fail(QStringLiteral("stale_connection"));
    }
    const int clampedSide = std::clamp(targetTier > 0 ? targetTier : 256, 256, 1200);
    const QString key = QString::fromUtf8(QJsonDocument(QJsonArray{
        extensionId, conn.id, conn.generation, trimmedItem, artworkRef, sha256Hex, clampedSide,
    }).toJson(QJsonDocument::Compact));
    if (const auto activeIt = d->activeRawArtworkCallbacks.find(key); activeIt != d->activeRawArtworkCallbacks.end()) {
        const auto id = ++d->nextRequest;
        activeIt.value()->append({id, std::move(done)});
        return id;
    }
    for (auto &queued : d->pendingTrackThumbs) {
        if (queued.rawBytesMode && queued.key == key) {
            const bool promote = highPriority && !queued.highPriority;
            if (promote) queued.highPriority = true;
            const auto id = ++d->nextRequest;
            queued.rawCallbacks.append({id, std::move(done)});
            if (promote) d->pumpPendingTrackThumbnails();
            return id;
        }
    }
    if (d->pendingTrackThumbs.size() >= 256) {
        return fail(QStringLiteral("resource_busy"));
    }
    const auto id = ++d->nextRequest;
    Impl::PendingTrackThumb job;
    job.key = key;
    job.extensionId = extensionId;
    job.connectionId = conn.id;
    job.artworkRef = artworkRef;
    job.mediaItem = trimmedItem;
    job.sha256Hex = sha256Hex;
    job.deadlineMs = now() + 20000;
    job.rawBytesMode = true;
    job.targetTier = clampedSide;
    job.highPriority = highPriority;
    job.rawCallbacks.append({id, std::move(done)});
    if (highPriority) {
        const auto firstBulk = std::ranges::find_if(d->pendingTrackThumbs, [](const auto &pending) {
            return !pending.highPriority;
        });
        d->pendingTrackThumbs.insert(firstBulk, std::move(job));
    } else {
        d->pendingTrackThumbs.append(std::move(job));
    }
    d->syncMaintenanceTimer();
    d->pumpPendingTrackThumbnails();
    return id;
}

bool ExtensionHost::canFetchTrackArtwork(const QString &extensionId, const QString &connectionId) const
{
    if (d->shuttingDown || extensionId.isEmpty()) return false;
    const auto it = d->entries.find(extensionId);
    if (it == d->entries.end()) return false;
    const auto &entry = it->second;
    if (!entry.enabled || entry.blocked || entry.removing
        || !entry.manifest.status.granted.contains(ExtensionArtwork::capability)) {
        return false;
    }
    const auto current = serviceRouting()->connectionForAccountPin(extensionId, connectionId);
    if (!current) return false;
    if (entry.binding && entry.process && entry.process->running()) {
        if (!current->isEmpty() && entry.binding->id != *current) return false;
        ExtensionCatalogue::Session session{extensionId, entry.approval.fingerprint, entry.generation, *entry.binding};
        const QString admissionErr = d->artworkSessionAdmission(session);
        const bool hasArtworkReadiness = std::ranges::any_of(entry.manifest.status.readiness,
            [&](const ExtensionReadiness &r) {
                return r.capability == ExtensionArtwork::capability
                    && (!r.connection || *r.connection == *entry.binding);
            });
        return admissionErr.isEmpty()
            || admissionErr == u"extension_unavailable"_s
            || (admissionErr == u"unavailable"_s && !hasArtworkReadiness);
    }
    const auto *storedConn = Impl::currentConnection(entry);
    const bool hasStoredConn = storedConn && storedConn->fingerprint == entry.manifest.fingerprint;
    if (!hasStoredConn || (!current->isEmpty() && storedConn->status.ref.id != *current)) {
        return false;
    }
    return true;
}

ExtensionHost::ArtworkClearRequests ExtensionHost::clearArtworkBlobCaches()
{
    ArtworkClearRequests result;
    if (d->shuttingDown) return result;
    for (auto &[id, entry] : d->entries) {
        if (!entry.enabled || entry.removing
            || !entry.manifest.status.granted.contains(ExtensionArtwork::capability)) continue;
        if (!d->settings.setSetting(Impl::artworkClearKey(id), QUuid::createUuid().toString(QUuid::WithoutBraces))) {
            ++result.unavailable;
        } else if (d->dispatchArtworkClear(entry)) {
            ++result.sent;
        } else {
            ++result.deferred;
        }
    }
    return result;
}

bool ExtensionHost::cancelQueuedTrackArtworkBytes(Async::RequestId requestId)
{
    if (requestId == 0) return false;
    for (qsizetype i = 0; i < d->pendingTrackThumbs.size(); ++i) {
        auto &job = d->pendingTrackThumbs[i];
        if (!job.rawBytesMode) continue;
        for (qsizetype wi = 0; wi < job.rawCallbacks.size(); ++wi) {
            if (job.rawCallbacks.at(wi).id != requestId) continue;
            auto cb = std::move(job.rawCallbacks[wi].callback);
            job.rawCallbacks.removeAt(wi);
            if (job.rawCallbacks.isEmpty()) {
                d->pendingTrackThumbs.removeAt(i);
                d->syncMaintenanceTimer();
            }
            if (cb) {
                QTimer::singleShot(0, this, [cb = std::move(cb)]() mutable {
                    cb({}, QStringLiteral("superseded"));
                });
            }
            return true;
        }
    }
    // Detach only this waiter. The provider may still finish the underlying request.
    for (auto it = d->activeRawArtworkCallbacks.begin(); it != d->activeRawArtworkCallbacks.end(); ++it) {
        auto &group = *it.value();
        const auto found = std::ranges::find(group, requestId, &Impl::RawArtworkWaiter::id);
        if (found == group.end()) continue;
        auto cb = std::move(found->callback);
        group.erase(found);
        if (group.isEmpty()) d->activeRawArtworkCallbacks.erase(it);
        if (cb) QTimer::singleShot(0, this, [cb = std::move(cb)]() mutable {
            cb({}, QStringLiteral("superseded"));
        });
        return true;
    }
    return false;
}
void ExtensionHost::closeCatalogue(QObject &owner) { d->abandonCatalogue(&owner, u"canceled"_s); }
std::optional<ExtensionCatalogue::Session> ExtensionHost::readyTrackSession(
    const Track &track, const QString &capability) const
{
    const auto media = MediaRef::fromUri(track.path);
    if (!media || !track.hasServiceSource() || track.missing) return {};
    const auto routing = serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    if (route.status != ServiceRouteResult::Status::Routed || route.extensionId != media->extensionId
        || route.uri != track.path)
        return {};
    const auto *entry = d->find(route.extensionId);
    if (!entry) return {};
    if (capability == u"radio"_s) {
        const auto approval = readApproval(d->settings.setting(approvalKey(route.extensionId)));
        if (!grantFor(entry->manifest, approval).contains(capability)
            || !grantFor(entry->manifest, approval).contains(u"media.resolve"_s)
            || !d->eligible(*entry) || !d->live(*entry, entry->generation))
            return {};
        if (const auto ready = d->explicitCapabilityReadiness(*entry, capability);
            ready && ready->state != ExtensionReadiness::State::Ready)
            return {};
        if (!entry->manifest.status.granted.contains(u"connections"_s)) {
            if (!route.connectionId.isEmpty()) return {};
            return ExtensionCatalogue::Session{route.extensionId, approval.fingerprint, entry->generation, {}};
        }
    }
    if (!entry->binding || routing->artworkConnection(route) != entry->binding->id
        || !d->serviceAdmission(entry, *entry->binding, capability == u"radio"_s ? u"media.resolve"_s : capability).isEmpty())
        return {};
    return ExtensionCatalogue::Session{route.extensionId, entry->approval.fingerprint, entry->generation, *entry->binding};
}

bool ExtensionHost::canStartTrackRadio(const Track &track) const
{
    if (readyTrackSession(track, u"radio"_s).has_value()) return true;
    const auto media = MediaRef::fromUri(track.path);
    if (!media || !track.hasServiceSource() || track.missing) return false;
    const auto routing = serviceRouting();
    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    if (route.status != ServiceRouteResult::Status::Routed || route.extensionId != media->extensionId
        || route.uri != track.path)
        return false;
    const auto *entry = d->find(route.extensionId);
    if (!entry || !d->backlogsLoaded || !d->eligible(*entry) || entry->removing || entry->opening
        || entry->reopenRejected)
        return false;
    // Allow radio availability when an enabled helper is merely idle-stopped;
    // if the helper is live and readyTrackSession missed, admission failed for a real reason.
    if (d->live(*entry, entry->generation)) return false;
    const auto approval = readApproval(d->settings.setting(approvalKey(route.extensionId)));
    const auto granted = grantFor(entry->manifest, approval);
    if (!entry->manifest.status.granted.contains(u"radio"_s)
        || !entry->manifest.status.granted.contains(u"media.resolve"_s)
        || !granted.contains(u"radio"_s)
        || !granted.contains(u"media.resolve"_s))
        return false;
    if (const auto ready = d->explicitCapabilityReadiness(*entry, u"radio"_s);
        ready && ready->state != ExtensionReadiness::State::Ready)
        return false;
    if (const auto ready = d->explicitCapabilityReadiness(*entry, u"media.resolve"_s);
        ready && ready->state != ExtensionReadiness::State::Ready)
        return false;
    if (!entry->manifest.status.granted.contains(u"connections"_s)) {
        return route.connectionId.isEmpty();
    }
    const auto *storedConn = d->currentConnection(*entry);
    if (!storedConn || storedConn->removed || storedConn->status.retired
        || storedConn->fingerprint != approval.fingerprint)
        return false;
    return routing->artworkConnection(route) == storedConn->status.ref.id;
}

QString ExtensionHost::declaredEntityDestination(const ExtensionCatalogue::Session &session,
                                                 const ExtensionCatalogue::Detail &detail) const
{
    const auto *entry = d->find(session.extension);
    if (!entry || entry->manifest.status.destinations.isEmpty()
        || !ExtensionCatalogue::Wire::encode(detail, session.connection))
        return {};
    using ExtensionCatalogue::SubjectKind;
    QStringView subject;
    switch (detail.kind) {
    case SubjectKind::Artist: subject = u"artist"; break;
    case SubjectKind::Release: subject = u"release"; break;
    default: return {};
    }
    const auto item = entry->manifest.status.serviceItemFor(subject);
    if (!item || item->service != detail.ref.service || item->item != detail.ref.item) return {};
    return entry->manifest.status.destinations.first().id;
}

void ExtensionHost::openCatalogueDetailRoute(QUuid route, quint64 serial, const ExtensionCatalogue::Session &session,
                                             QString destination, ExtensionCatalogue::Detail detail)
{
    d->openCatalogueRoute(route, serial, session.extension, std::move(destination), session, std::move(detail));
}

void ExtensionHost::openCatalogueRoute(QUuid route, quint64 serial, QString extension, QString destination)
{
    d->openCatalogueRoute(route, serial, std::move(extension), std::move(destination));
}
bool ExtensionHost::hasCatalogueRoute(QUuid route) const
{
    return d->catalogueRoutes.contains(route);
}
void ExtensionHost::queryCatalogueRoute(QUuid route, quint64 serial, ExtensionCatalogue::Query query,
                                        const QString &accountPin)
{
    d->queryCatalogueRoute(route, serial, std::move(query), accountPin);
}
ExtensionCatalogue::PrepareObservation
ExtensionHost::prepareCatalogueObservation(const ExtensionCatalogue::ObservationSelection &selection)
{
    Q_ASSERT(QThread::currentThread() == thread());
    using namespace ExtensionCatalogue;
    using muzaiten::musicdata::RecordKind;
    const auto route = d->catalogueRoutes.value(selection.route);
    if (!route) return std::unexpected(ObservationError{ObservationError::StaleSelection});
    const auto item = d->selectedCatalogueItem(*route, selection);
    if (!item) return std::unexpected(item.error());
    if ((*item)->isBatchWrapper()) return std::unexpected(ObservationError{ObservationError::BrowseOnly});

    const auto *entry = d->find(route->session->extension);
    if (!entry) return std::unexpected(ObservationError{ObservationError::StaleSelection});

    const auto routing = serviceRouting();
    if (!routing->observationOwnersReady())
        return std::unexpected(ObservationError{ObservationError::MissingTrackOwnership});
    const auto ext = routing->extension(route->session->extension);
    const bool allowLegacyMediaReuse = !ext || !ext->hasAccountConnections() || ext->eligibleAccounts().size() <= 1;

    RecordKind recordKind = RecordKind::Recording;
    switch ((*item)->kind) {
    case SubjectKind::Artist: recordKind = RecordKind::Artist; break;
    case SubjectKind::Work: recordKind = RecordKind::Work; break;
    case SubjectKind::ReleaseGroup: recordKind = RecordKind::ReleaseGroup; break;
    case SubjectKind::Release: recordKind = RecordKind::Release; break;
    case SubjectKind::Recording:
    case SubjectKind::Track: recordKind = RecordKind::Recording; break;
    case SubjectKind::Playlist:
    case SubjectKind::Genre:
    case SubjectKind::Link:
        return std::unexpected(ObservationError{ObservationError::BrowseOnly});
    }

    const QStringList &declaredServices = entry->manifest.status.services;
    const bool publicSubject = routing
        && effectiveExtensionScope(*routing, route->session->extension, (*item)->source.reportedScope,
                                   (*item)->source.ref) == ObservationScope::Public
        && isPublicCatalogueSubject(declaredServices, **item);
    const ObservationScope subjectScope = publicSubject
        ? ObservationScope::Public
        : ObservationScope::Account;
    const bool hasListing = (*item)->listing.has_value();
    std::optional<ObservationScope> listingScope;
    if (hasListing) {
        const bool publicListing = publicSubject
            && effectiveExtensionScope(*routing, route->session->extension, (*item)->source.reportedScope,
                                       (*item)->source.ref, (*item)->listing->source.ref.service)
                == ObservationScope::Public
            && isPublicCatalogueListing(declaredServices, **item);
        listingScope = publicListing
            ? ObservationScope::Public
            : ObservationScope::Account;
    }

    QString ownerAccount = route->session->connection.id;
    if (ownerAccount.isEmpty() && ext && !ext->hasAccountConnections())
        ownerAccount = QString(extensionOwnerAccountToken);
    const bool needsAccountOwner = subjectScope == ObservationScope::Account
        || (listingScope && *listingScope == ObservationScope::Account);
    if (needsAccountOwner && ownerAccount.isEmpty())
        return std::unexpected(ObservationError{ObservationError::StaleSelection});

    PreparedObservation::Spec spec;
    spec.subjectScope = subjectScope;
    spec.listingScope = listingScope;
    spec.declaredServices = declaredServices;
    spec.extension = route->session->extension;
    spec.account = ownerAccount;
    spec.subjectRef = (*item)->source.ref;
    spec.item = **item;
    spec.subjectRecordKind = recordKind;
    spec.allowLegacyMediaReuse = allowLegacyMediaReuse
        && subjectScope == ObservationScope::Account
        && recordKind == RecordKind::Recording;
    if (hasListing) {
        spec.listingRef = (*item)->listing->source.ref;
        if (listingScope == ObservationScope::Public)
            spec.listingIdentifiers = (*item)->listing->identifiers;
        spec.emitListingOf = (recordKind == RecordKind::Recording);
    }
    return PreparedObservation(std::move(spec));
}
std::expected<muzaiten::domain::AdmitObservation, QString>
ExtensionHost::prepareExtensionTrackObservation(const Track &track) const
{
    using namespace ExtensionCatalogue;
    const auto ref = MediaRef::fromUri(track.path);
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty())
        return std::unexpected(QStringLiteral("Track is not a valid extension media item"));
    if (track.extensionConnectionId == extensionOwnerAccountToken)
        return std::unexpected(QStringLiteral("Invalid extension account pin"));

    const auto routing = serviceRouting();
    if (!routing->observationOwnersReady())
        return std::unexpected(QStringLiteral("Extension account storage is not ready"));
    const auto ext = routing->extension(ref->extensionId);
    const auto refs = routing->derivePlaybackRefs(ref->extensionId, ref->item);
    const Impl::Entry *hostEntry = d->find(ref->extensionId);
    const Impl::Entry::CheckedPublicProvenance *checkedProv = nullptr;
    if (hostEntry) {
        const ExtensionTrackOwnerKey pubKey{
            ref->toUri(), ObservationScope::Public, ref->extensionId, {}};
        if (const auto provIt = hostEntry->publicProvenance.constFind(pubKey);
            provIt != hostEntry->publicProvenance.cend()) {
            checkedProv = &provIt.value();
        }
    }

    const bool registeredCoords = effectiveExtensionScope(
        *routing, ref->extensionId, ReportedScope::Public, refs.subjectRef, refs.listingRef.service)
        == ObservationScope::Public;

    // Validate any carried account pin before deciding public vs account scope so stale
    // or unexpected pins are always refused cleanly.
    if (!track.extensionConnectionId.isEmpty()) {
        if (!ext || !ext->hasAccountConnections())
            return std::unexpected(QStringLiteral("Unexpected account pin on connectionless extension"));
        const auto active = routing->connectionForAccountPin(ref->extensionId, track.extensionConnectionId);
        if (!active || active->isEmpty())
            return std::unexpected(QStringLiteral("Track account pin does not match the active account"));
    }

    const auto route = routing->routeTrack(track, ServiceRoutingTable::TrackUse::ExtensionAction);
    const auto owner = extensionTrackOwnerKey(track, routing.get(), &route);
    const bool explicitPublicListing = owner && owner->isPublic()
        && track.extensionListing && !track.extensionListing->accountScoped;
    const auto subjectProfile = muzaiten::musicdata::registeredServiceItem(
        refs.subjectRef.service.toStdString(), refs.subjectRef.item.toStdString());
    const bool playableSubjectRegistered = subjectProfile
        && (subjectProfile->subject == "listing" || subjectProfile->subject == "recording" || subjectProfile->subject == "track");
    const auto matchesCheckedListing = [&]() {
        if (!checkedProv || !explicitPublicListing) return false;
        if (checkedProv->subjectRef != refs.subjectRef || checkedProv->listingRef != refs.listingRef) return false;
        if (track.extensionListing->key != checkedProv->listingRef.key) return false;
        if (track.extensionListing->service == checkedProv->listingRef.service) return true;
        if (track.extensionListing->service == checkedProv->subjectRef.service) {
            const std::string subjectId = checkedProv->subjectRef.service.toStdString() + "/"
                + checkedProv->subjectRef.item.toStdString() + ":" + checkedProv->subjectRef.key.toStdString();
            const auto normSubject = muzaiten::musicdata::normalizeIdentifier(subjectId, false);
            if (normSubject) {
                for (const QString &raw : checkedProv->listingIdentifiers) {
                    if (const auto norm = muzaiten::musicdata::normalizeIdentifier(raw.toStdString(), false);
                        norm && *norm == *normSubject) {
                        return true;
                    }
                }
            }
        }
        return false;
    };
    const bool provedByCatalogue = registeredCoords && playableSubjectRegistered && explicitPublicListing
        && track.extensionConnectionId.isEmpty()
        && matchesCheckedListing();
    const bool provedByDirectRegisteredTuple = registeredCoords && playableSubjectRegistered && explicitPublicListing
        && track.extensionConnectionId.isEmpty()
        && track.extensionListing && !track.extensionListing->accountScoped
        && track.extensionListing->service == refs.subjectRef.service
        && track.extensionListing->service == refs.listingRef.service
        && track.extensionListing->key == ref->item;
    const bool publicProved = provedByCatalogue || provedByDirectRegisteredTuple;

    ObservationScope scope = ObservationScope::Account;
    QString account;
    if (publicProved) {
        scope = ObservationScope::Public;
    } else if (ext && ext->hasAccountConnections()) {
        std::optional<ExtensionTrackOwnerKey> acctOwner = owner;
        if (!acctOwner || acctOwner->isPublic()) {
            Track unproved = track;
            unproved.extensionListing.reset();
            acctOwner = extensionTrackOwnerKey(unproved, routing.get());
        }
        if (!acctOwner || acctOwner->isPublic() || acctOwner->account.isEmpty())
            return std::unexpected(QStringLiteral("Extension account is not connected"));
        if (acctOwner->account == QLatin1String("media") || acctOwner->account == extensionOwnerAccountToken) {
            if (ext->activeConnectionId.isEmpty())
                return std::unexpected(QStringLiteral("Extension account is not connected"));
            if (ext->eligibleAccounts().size() > 1)
                return std::unexpected(QStringLiteral("Choose an account to observe this item"));
            account = ext->activeConnectionId;
        } else {
            const auto active = routing->connectionForAccountPin(ref->extensionId, acctOwner->account);
            if (!active || active->isEmpty())
                return std::unexpected(QStringLiteral("Track account pin does not match the active account"));
            account = *active;
        }
    } else {
        account = (owner && !owner->isPublic() && !owner->account.isEmpty() && owner->account != QLatin1String("media"))
            ? owner->account
            : QString(extensionOwnerAccountToken);
    }

    Item item;
    item.kind = SubjectKind::Recording;
    item.source.ref = refs.subjectRef;
    item.source.reportedScope = scope == ObservationScope::Public ? ReportedScope::Public : ReportedScope::Account;
    Listing listing;
    listing.source = Source{refs.listingRef, item.source.reportedScope};
    listing.playable = Playability::Playable;
    item.listing = std::move(listing);

    if (provedByCatalogue) {
        // Public catalogue evidence takes every field exclusively from the checked public
        // catalogue source so unproved or account-scoped playback fields never leak publicly.
        item.fields = checkedProv->fields;
        item.supplier = checkedProv->supplier;
        item.listing->form = checkedProv->listingForm;
        item.listing->quality = checkedProv->listingQuality;
        item.listing->identifiers = checkedProv->listingIdentifiers;
    } else {
        Track::PersistedDisplayFields display;
        if (scope == ObservationScope::Public) {
            // Public evidence (including direct-registered-tuple admission) takes title and
            // duration strictly from held public metadata via the Shared helper.
            display = sharedExtensionDisplay(track);
        } else if (track.isPublicExtensionListing()) {
            QSet<QString> allowedConnections;
            if (!account.isEmpty() && account != extensionOwnerAccountToken)
                allowedConnections.insert(account);
            if (ext && ext->activeConnectionId == account) {
                if (!ext->activeAccountId.isEmpty()) allowedConnections.insert(ext->activeAccountId);
                for (const QString &cid : ext->activeAccountConnectionIds) {
                    if (!cid.isEmpty()) allowedConnections.insert(cid);
                }
            }
            std::optional<muzaiten::domain::CoreStore> core;
            if (d->catalogueOwner) {
                if (auto opened = muzaiten::domain::CoreStore::open(d->catalogueOwner->ratingCorePath()))
                    core.emplace(std::move(*opened));
            }
            display = extensionFacingDisplayFields(
                track, ref->extensionId, account, allowedConnections,
                core ? &*core : nullptr, routing.get(), d->makePublicCacheLookup(routing));
        } else {
            display = track.persistedDisplayFields(Track::Destination::Private);
        }
        const QString title = plainText(display.title);
        item.fields.title = title.isEmpty() ? ref->item : title;
        if (display.durationMs > 0) item.fields.durationMs = static_cast<quint64>(display.durationMs);

        const QString artist = plainText(display.artistName);
        if (!artist.isEmpty()) {
            Credit credit;
            credit.name = artist;
            const QString artistKey = track.extensionArtistKey.trimmed();
            if (!artistKey.isEmpty() && !artistKey.startsWith(QLatin1String("name-"))) {
                const auto artistServiceItem = ext ? ext->serviceItemFor(u"artist") : std::nullopt;
                if (scope == ObservationScope::Public) {
                    if (artistServiceItem) {
                        const Reference artistRef{artistServiceItem->service, artistServiceItem->item, artistKey};
                        if (effectiveExtensionScope(*routing, ref->extensionId, ReportedScope::Public, artistRef)
                            == ObservationScope::Public) {
                            credit.artist = Source{artistRef, ReportedScope::Public};
                        }
                    }
                } else if (artistServiceItem && !artistServiceItem->service.isEmpty() && !artistServiceItem->item.isEmpty()) {
                    credit.artist = Source{{artistServiceItem->service, artistServiceItem->item, artistKey},
                                           ReportedScope::Account};
                }
            }
            item.fields.credits = QVector<Credit>{std::move(credit)};
        }

        const QString date = track.date.trimmed();
        if (!date.isEmpty()) {
            static const QRegularExpression isoDateRe(QStringLiteral(R"(^\d{4}(?:-\d{2}(?:-\d{2})?)?$)"));
            if (isoDateRe.match(date).hasMatch()) {
                const int year = date.first(4).toInt();
                const int month = date.size() >= 7 ? date.sliced(5, 2).toInt() : 1;
                const int day = date.size() == 10 ? date.last(2).toInt() : 1;
                if (QDate::isValid(year, month, day))
                    item.fields.released = date;
            }
        }

        std::set<std::string> sortedIds;
        const QString rawIsrc = track.isrc.trimmed();
        if (!rawIsrc.isEmpty() && rawIsrc.size() <= 32 && !rawIsrc.contains(QLatin1String("://"))) {
            const std::string candidate = rawIsrc.startsWith(QLatin1String("isrc:"), Qt::CaseInsensitive)
                ? rawIsrc.toStdString()
                : ("isrc:" + rawIsrc.toStdString());
            if (const auto normalized = muzaiten::musicdata::normalizeIdentifier(candidate, false);
                normalized && normalized->starts_with("isrc:")) {
                sortedIds.insert(*normalized);
            }
        }
        if (!sortedIds.empty()) {
            QVector<QString> ids;
            ids.reserve(static_cast<qsizetype>(sortedIds.size()));
            for (const std::string &id : sortedIds) ids.append(QString::fromStdString(id));
            item.fields.identifiers = std::move(ids);
        }
    }

    PreparedObservation::Spec spec;
    spec.subjectScope = scope;
    spec.listingScope = scope;
    spec.declaredServices = ext ? ext->services : QStringList{};
    spec.extension = ref->extensionId;
    spec.account = account;
    spec.subjectRef = refs.subjectRef;
    spec.listingRef = refs.listingRef;
    spec.item = std::move(item);
    spec.subjectRecordKind = muzaiten::musicdata::RecordKind::Recording;
    spec.emitListingOf = true;
    spec.allowLegacyMediaReuse = (scope == ObservationScope::Account)
        && (!ext || !ext->hasAccountConnections() || ext->eligibleAccounts().size() <= 1);
    if (provedByCatalogue) spec.listingIdentifiers = checkedProv->listingIdentifiers;

    return muzaiten::domain::AdmitObservation(std::shared_ptr<PreparedObservation>(
        new PreparedObservation(std::move(spec))));
}
void ExtensionHost::bindCatalogueOwner(muzaiten::domain::DomainCoordinator &owner)
{
    Q_ASSERT(QThread::currentThread() == thread() && owner.thread() == thread());
    Q_ASSERT(!d->catalogueOwner);
    d->catalogueOwner = &owner;
}
void ExtensionHost::admitCatalogue(ExtensionCatalogue::AdmissionRequest request, ExtensionCatalogue::AdmissionReply reply)
{
    Q_ASSERT(QThread::currentThread() == thread());
    using namespace ExtensionCatalogue;
    using namespace muzaiten::domain;
    if (!d->catalogueOwner || d->shuttingDown) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "Catalogue admission is unavailable"}));
        return;
    }
    if (request.id.isNull()) {
        reply(std::unexpected(CoreError{CoreErrorCode::Rejected, "Missing catalogue admission ID"}));
        return;
    }
    auto checked = prepareCatalogueObservation(request.selection);
    if (!checked) {
        const auto code = checked.error().code;
        const bool stale = code == ObservationError::StaleSelection || code == ObservationError::SubjectMismatch;
        reply(std::unexpected(CoreError{stale ? CoreErrorCode::StaleRevision : CoreErrorCode::Rejected,
            stale ? "Catalogue selection is stale" : "Catalogue selection cannot be admitted"}));
        return;
    }
    const auto submitted = d->catalogueOwner->submit(this, CoreCommand{
        request.id.toString(QUuid::WithoutBraces).toStdString(),
        AdmitObservation{std::make_shared<PreparedObservation>(std::move(*checked))}, {}}, reply);
    if (!submitted) reply(std::unexpected(submitted.error()));
}
std::optional<ExtensionCatalogue::CheckedAction>
ExtensionHost::checkedCatalogueAction(const ExtensionCatalogue::ActionSelection &selection)
{
    using namespace ExtensionCatalogue;
    using enum Component::Action;
    const auto route = d->catalogueRoutes.value(selection.route);
    if (!route || !route->session || *route->session != selection.session || !selection.serial
        || selection.detail != (route->detailSerial != 0)
        || (selection.detail ? route->detailSerial : route->pageSerial) != selection.serial) return {};
    const auto &checked = selection.detail ? route->detail : route->page;
    auto *entry = d->find(selection.session.extension);
    if (!checked || !d->serviceAdmission(entry, selection.session.connection, capability).isEmpty()
        || entry->generation != selection.session.processGeneration
        || entry->approval.fingerprint != selection.session.fingerprint) return {};

    const auto find = [&](const auto &self, const QVector<Component> &components) -> const Component * {
        for (const auto &component : components) {
            if (component.kind == Component::Kind::Action && component.actionIndex == selection.index) return &component;
            if (const auto *child = self(self, component.children)) return child;
        }
        return nullptr;
    };
    const auto *component = find(find, checked->presentation.components);
    if (!component || component->action == Unavailable || component->action == Search
        || component->action == OpenDestination) return {};
    Item subject;
    if (component->actionRow >= 0) {
        const Item *item = std::get_if<Item>(&checked->content);
        if (const auto *page = std::get_if<Page>(&checked->content); page && component->actionRow < page->items.size())
            item = &page->items.at(component->actionRow);
        if (!item || item->source.ref != selection.subject) return {};
        subject = *item;
    } else if (selection.subject != Reference{}) {
        return {};
    }

    const auto granted = [&](const QString &name) {
        const auto approval = readApproval(d->settings.setting(approvalKey(selection.session.extension)));
        return entry->manifest.status.granted.contains(name) && grantFor(entry->manifest, approval).contains(name);
    };
    std::optional<CatalogueInvocation> invoke;
    if (component->action == Invoke) {
        const auto &actions = entry->manifest.status.actions;
        const auto declared = std::ranges::find(actions, component->target, &ExtensionAction::id);
        if (declared == actions.end() || !declared->catalogue || !granted(u"actions"_s)) return {};
        invoke = declared->catalogue;
    }
    const bool directQueue = component->action == Enqueue || component->action == PlayNow || component->action == PlayNext;
    const bool invokeQueue = invoke && invoke->outcome != u"message"_s;
    if (directQueue && (!granted(u"media.resolve"_s) || component->actionRow < 0 || !subject.isDeliverable()))
        return {};
    if (invokeQueue && (!granted(u"media.resolve"_s) || component->actionRow < 0))
        return {};
    return CheckedAction{*component, std::move(subject), std::move(invoke)};
}

namespace {
bool validCollectionKind(const QJsonValue &value)
{
    return value.isUndefined() || value == u"finite"_s || value == u"generated"_s || value == u"unknown"_s;
}

void appendCollectionKind(QJsonObject &out, const QJsonObject &response)
{
    if (response.value(u"is_dynamic"_s).toBool()) out.insert(u"collection_kind"_s, u"generated"_s);
    else if (response.contains(u"collection_kind"_s)) out.insert(u"collection_kind"_s, response.value(u"collection_kind"_s));
}
}

void ExtensionHost::invokeCatalogueAction(ExtensionCatalogue::ActionSelection selection, QJsonObject input,
    ExtensionCatalogue::ActionReply reply)
{
    const auto checked = checkedCatalogueAction(selection);
    if (!checked || !checked->invocation || !ExtensionCatalogue::Wire::validActionInput(*checked->invocation, input))
        return reply({{u"error"_s, u"Catalogue action or input is unavailable."_s}});
    const auto &ref = selection.subject;
    QJsonObject binding{{u"action"_s, checked->component.target},
                        {u"route_serial"_s, static_cast<qint64>(selection.serial)}};
    if (!ref.key.isEmpty())
        binding.insert(u"subject"_s, QJsonObject{{u"service"_s, ref.service}, {u"item"_s, ref.item}, {u"key"_s, ref.key}});
    auto params = selection.session.connection.toJson();
    for (auto it = binding.begin(); it != binding.end(); ++it) params.insert(it.key(), it.value());
    params.insert(u"input"_s, std::move(input));
    params.insert(u"outcome"_s, checked->invocation->outcome);
    const bool singlePlayable = checked->item.isDeliverable();
    d->request(selection.session.extension, u"actions.invoke"_s, params,
        [this, selection, binding, expected = checked->invocation->outcome, singlePlayable, reply](Async::Result<QJsonObject> result) {
            if (!result.ok()) {
                const bool authError = result.error.code == u"needs_sign_in"_s || result.error.code == u"auth_expired"_s;
                if (authError && d->sameCatalogueActionContext(selection.route, selection.session, selection.serial, selection.detail))
                    return reply({{u"error"_s, u"Sign-in required. Open Accounts and activity to connect or sign in."_s}});
                if (!checkedCatalogueAction(selection))
                    return reply({{u"error"_s, u"Catalogue action is stale or unavailable."_s}});
                return reply({{u"error"_s, u"Catalogue action did not complete."_s}});
            }
            if (!checkedCatalogueAction(selection))
                return reply({{u"error"_s, u"Catalogue action is stale or unavailable."_s}});
            const auto &response = *result.value;
            if (response.value(u"binding"_s).toObject() != binding || response.value(u"kind"_s) != expected)
                return reply({{u"error"_s, u"Extension returned a mismatched catalogue action outcome."_s}});
            if (expected == u"message"_s) {
                const auto message = response.value(u"text"_s);
                if (!message.isString() || message.toString().toUtf8().size() > 1024 || response.size() != 5)
                    return reply({{u"error"_s, u"Extension returned an invalid catalogue action message."_s}});
                return reply({{u"message"_s, plainText(message.toString())}});
            }
            if (response.contains(u"items"_s)) {
                const auto rawItems = response.value(u"items"_s);
                const auto items = rawItems.toArray();
                const bool hasNext = response.contains(u"next"_s);
                const bool hasDynamic = response.contains(u"is_dynamic"_s);
                const auto kind = response.value(u"collection_kind"_s);
                const qsizetype expectedSize = 5 + hasNext + hasDynamic + !kind.isUndefined();
                const QString nextToken = hasNext ? response.value(u"next"_s).toString() : QString();
                if (!validCollectionKind(kind) || response.size() != expectedSize || !rawItems.isArray() || items.isEmpty() || items.size() > 5000
                    || (hasNext && (!response.value(u"next"_s).isString() || nextToken.isEmpty() || nextToken.toUtf8().size() > 256))
                    || (hasDynamic && !response.value(u"is_dynamic"_s).isBool()))
                    return reply({{u"error"_s, u"Extension returned an invalid catalogue queue outcome."_s}});
                for (const auto &entry : items) {
                    Track parsed;
                    if (!entry.isObject() || !parseExtensionTrackObject(selection.session.extension, entry.toObject(), parsed))
                        return reply({{u"error"_s, u"Extension returned an invalid catalogue queue outcome."_s}});
                }
                QJsonObject out{{u"queue"_s, expected}, {u"items"_s, items}};
                appendCollectionKind(out, response);
                if (hasNext) out.insert(u"next"_s, nextToken);
                if (hasDynamic) out.insert(u"is_dynamic"_s, response.value(u"is_dynamic"_s).toBool());
                return reply(std::move(out));
            }
            if (response.size() != 4 || !singlePlayable)
                return reply({{u"error"_s, u"Extension returned an invalid catalogue queue outcome."_s}});
            reply({{u"queue"_s, expected}});
        });
}

std::optional<QVector<ExtensionCatalogue::Item>>
ExtensionHost::resolveDirectCatalogueItems(const ExtensionCatalogue::DirectActionSelection &selection)
{
    using namespace ExtensionCatalogue;
    const auto route = d->catalogueRoutes.value(selection.route);
    if (!route || !route->session || *route->session != selection.session || !selection.serial
        || selection.detail != (route->detailSerial != 0)
        || (selection.detail ? route->detailSerial : route->pageSerial) != selection.serial
        || selection.items.isEmpty()) return {};
    const auto &checked = selection.detail ? route->detail : route->page;
    auto *entry = d->find(selection.session.extension);
    if (!checked || !d->serviceAdmission(entry, selection.session.connection, capability).isEmpty()
        || entry->generation != selection.session.processGeneration
        || entry->approval.fingerprint != selection.session.fingerprint) return {};

    const auto approval = readApproval(d->settings.setting(approvalKey(selection.session.extension)));
    const auto liveGrants = grantFor(entry->manifest, approval);
    if (!entry->manifest.status.granted.contains(u"media.resolve"_s) || !liveGrants.contains(u"media.resolve"_s))
        return {};

    const auto matchesSelected = [](const Item &it, const DirectActionItem &selectedItem) {
        if (it.source.ref != selectedItem.subject) return false;
        if (!selectedItem.verifyListing) return true;
        if (it.occurrenceKey != selectedItem.occurrenceKey) return false;
        if (!selectedItem.listing) return !it.listing.has_value();
        return it.listing.has_value()
            && it.listing->source == selectedItem.listing->source
            && it.listing->identifiers == selectedItem.listing->identifiers;
    };

    const auto resolveEntry = [&](const DirectActionItem &selectedItem) -> const Item * {
        if (!selection.detail) {
            const auto *page = std::get_if<Page>(&checked->content);
            if (!page || !selectedItem.row || *selectedItem.row < 0 || *selectedItem.row >= page->items.size())
                return nullptr;
            const auto &it = page->items.at(*selectedItem.row);
            return matchesSelected(it, selectedItem) ? &it : nullptr;
        }
        if (!selectedItem.row) {
            const auto *rootItem = std::get_if<Item>(&checked->content);
            return (rootItem && matchesSelected(*rootItem, selectedItem)) ? rootItem : nullptr;
        }
        if (*selectedItem.row < 0 || *selectedItem.row >= checked->detailItems.size())
            return nullptr;
        const auto &child = checked->detailItems.at(*selectedItem.row);
        return matchesSelected(child, selectedItem) ? &child : nullptr;
    };

    QVector<Item> items;
    items.reserve(selection.items.size());
    for (const auto &selected : selection.items) {
        const auto *found = resolveEntry(selected);
        if (!found) return {};
        items.append(*found);
    }
    return items;
}

void ExtensionHost::invokeDirectCatalogueAction(ExtensionCatalogue::DirectActionSelection selection,
                                                ExtensionCatalogue::ActionReply reply)
{
    using namespace ExtensionCatalogue;
    if (selection.items.size() != 1)
        return reply({{u"error"_s, u"Select one item for this catalogue action."_s}});
    const auto items = resolveDirectCatalogueItems(selection);
    auto *entry = d->find(selection.session.extension);
    if (!items || items->isEmpty() || !entry)
        return reply({{u"error"_s, u"Catalogue item is stale or unavailable."_s}});
    const auto approval = readApproval(d->settings.setting(approvalKey(selection.session.extension)));
    const auto liveGrants = grantFor(entry->manifest, approval);
    if (!entry->manifest.status.granted.contains(u"actions"_s) || !liveGrants.contains(u"actions"_s))
        return reply({{u"error"_s, u"Extension action capability is not granted."_s}});
    const auto &actions = entry->manifest.status.actions;
    const auto declared = std::ranges::find(actions, selection.action, &ExtensionAction::id);
    if (declared == actions.end() || !declared->catalogue)
        return reply({{u"error"_s, u"Catalogue action is unavailable."_s}});

    const auto &ref = selection.items.first().subject;
    const auto &subjectItem = items->first();
    QJsonObject binding{{u"action"_s, declared->id},
                        {u"route_serial"_s, static_cast<qint64>(selection.serial)},
                        {u"subject"_s, QJsonObject{{u"service"_s, ref.service}, {u"item"_s, ref.item}, {u"key"_s, ref.key}}}};
    auto params = selection.session.connection.toJson();
    for (auto it = binding.begin(); it != binding.end(); ++it) params.insert(it.key(), it.value());
    params.insert(u"input"_s, QJsonObject{});
    params.insert(u"outcome"_s, declared->catalogue->outcome);
    const bool singlePlayable = subjectItem.isDeliverable();
    d->request(selection.session.extension, u"actions.invoke"_s, params,
        [this, selection, binding, expected = declared->catalogue->outcome, singlePlayable, reply](Async::Result<QJsonObject> result) {
            if (!result.ok()) {
                const bool authError = result.error.code == u"needs_sign_in"_s || result.error.code == u"auth_expired"_s;
                if (authError && d->sameCatalogueActionContext(selection.route, selection.session, selection.serial, selection.detail))
                    return reply({{u"error"_s, u"Sign-in required. Open Accounts and activity to connect or sign in."_s}});
                if (!resolveDirectCatalogueItems(selection))
                    return reply({{u"error"_s, u"Catalogue action is stale or unavailable."_s}});
                return reply({{u"error"_s, u"Catalogue action did not complete."_s}});
            }
            if (!resolveDirectCatalogueItems(selection))
                return reply({{u"error"_s, u"Catalogue action is stale or unavailable."_s}});
            const auto &response = *result.value;
            if (response.value(u"binding"_s).toObject() != binding || response.value(u"kind"_s) != expected)
                return reply({{u"error"_s, u"Extension returned a mismatched catalogue action outcome."_s}});
            if (expected == u"message"_s) {
                const auto message = response.value(u"text"_s);
                if (!message.isString() || message.toString().toUtf8().size() > 1024 || response.size() != 5)
                    return reply({{u"error"_s, u"Extension returned an invalid catalogue action message."_s}});
                return reply({{u"message"_s, plainText(message.toString())}});
            }
            if (response.contains(u"items"_s)) {
                const auto rawItems = response.value(u"items"_s);
                const auto rawArray = rawItems.toArray();
                const bool hasNext = response.contains(u"next"_s);
                const bool hasDynamic = response.contains(u"is_dynamic"_s);
                const auto kind = response.value(u"collection_kind"_s);
                const qsizetype expectedSize = 5 + hasNext + hasDynamic + !kind.isUndefined();
                const QString nextToken = hasNext ? response.value(u"next"_s).toString() : QString();
                if (!validCollectionKind(kind) || response.size() != expectedSize || !rawItems.isArray() || rawArray.isEmpty() || rawArray.size() > 5000
                    || (hasNext && (!response.value(u"next"_s).isString() || nextToken.isEmpty() || nextToken.toUtf8().size() > 256))
                    || (hasDynamic && !response.value(u"is_dynamic"_s).isBool()))
                    return reply({{u"error"_s, u"Extension returned an invalid catalogue queue outcome."_s}});
                for (const auto &entryObj : rawArray) {
                    Track parsed;
                    if (!entryObj.isObject() || !parseExtensionTrackObject(selection.session.extension, entryObj.toObject(), parsed))
                        return reply({{u"error"_s, u"Extension returned an invalid catalogue queue outcome."_s}});
                }
                QJsonObject out{{u"queue"_s, expected}, {u"items"_s, rawArray}};
                appendCollectionKind(out, response);
                if (hasNext) out.insert(u"next"_s, nextToken);
                if (hasDynamic) out.insert(u"is_dynamic"_s, response.value(u"is_dynamic"_s).toBool());
                return reply(std::move(out));
            }
            if (response.size() != 4 || !singlePlayable)
                return reply({{u"error"_s, u"Extension returned an invalid catalogue queue outcome."_s}});
            reply({{u"queue"_s, expected}});
        });
}

void ExtensionHost::closeCatalogueDetail(QUuid route)
{
    if (const auto active = d->catalogueRoutes.value(route)) d->closeCatalogueDetail(*active);
}
void ExtensionHost::requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
{
    d->requestCatalogueArtwork(std::move(request));
}
void ExtensionHost::closeCatalogueRoute(QUuid route) { d->closeCatalogueRoute(route); }
ExtensionCatalogue::Cursor ExtensionHost::forkCatalogueCursor(QObject &newOwner, QUuid fromRoute, bool detail,
                                                              ExtensionCatalogue::Cursor cursor)
{
    using namespace ExtensionCatalogue;
    Q_ASSERT(newOwner.thread() == thread());
    if (cursor.isNull()) return {};
    const auto route = d->catalogueRoutes.value(fromRoute);
    if (!route) return {};
    QObject *srcKey = detail ? &route->detailOwner : &route->pageOwner;
    const auto src = d->catalogue.find(srcKey);
    if (src == d->catalogue.end() || src->cursor != cursor || src->wireCursor.isEmpty()) return {};
    const auto session = src->session;
    const auto method = src->method;
    const auto params = src->params;
    const auto wireCursor = src->wireCursor;
    auto pagination = src->pagination;
    const auto &checked = detail ? route->detail : route->page;
    if (checked && checked->session == session) {
        if (detail && checked->detailNext == cursor) pagination.forkQueue(checked->detailItems);
        else if (!detail) {
            const auto &page = std::get<Page>(checked->content);
            if (page.next == cursor) pagination.forkQueue(page.items);
        }
    }
    const auto detailKind = src->detailKind;
    d->abandonCatalogue(&newOwner, u"stale_navigation"_s);
    if (d->catalogue.size() >= Wire::maxNavigations) return {};
    const auto forked = QUuid::createUuid();
    auto destroyed = QObject::connect(&newOwner, &QObject::destroyed, this, [this, key = &newOwner] {
        d->abandonCatalogue(key, u"canceled"_s);
    });
    d->catalogue.insert(&newOwner, {session, ++d->nextNavigation, &newOwner, destroyed,
                                    method, params, forked, wireCursor, {}, {}, pagination, detailKind, {}});
    return forked;
}
ExtensionCatalogue::Cursor ExtensionHost::seedDetailContinuationCursor(QObject &newOwner,
                                                                       const ExtensionCatalogue::Session &session,
                                                                       const ExtensionCatalogue::Reference &detailRef,
                                                                       ExtensionCatalogue::SubjectKind detailKind,
                                                                       int limit, const QString &wireCursor,
                                                                       const QJsonObject &outcome)
{
    using namespace ExtensionCatalogue;
    Q_ASSERT(newOwner.thread() == thread());
    if (wireCursor.isEmpty() || wireCursor.toUtf8().size() > 256) return {};
    auto wire = Wire::encode(Detail{detailRef, detailKind, {}, std::clamp(limit, 1, 200)}, session.connection);
    if (!wire) return {};
    d->abandonCatalogue(&newOwner, u"stale_navigation"_s);
    if (d->catalogue.size() >= Wire::maxNavigations) return {};
    const auto seeded = QUuid::createUuid();
    auto destroyed = QObject::connect(&newOwner, &QObject::destroyed, this, [this, key = &newOwner] {
        d->abandonCatalogue(key, u"canceled"_s);
    });
    Wire::Pagination pagination;
    pagination.cursors.insert(wireCursor);
    if (outcome.value(u"collection_kind"_s) == u"finite"_s && !outcome.value(u"is_dynamic"_s).toBool()
        && outcome.value(u"next"_s) == wireCursor) {
        if (const auto playable = serviceRouting()->playableServiceItem(session.extension))
            pagination.seedQueue(outcome.value(u"items"_s).toArray(), *playable);
    }
    d->catalogue.insert(&newOwner, {session, ++d->nextNavigation, &newOwner, destroyed,
                                    std::move(wire->method), std::move(wire->params), seeded, wireCursor, {}, {},
                                    std::move(pagination), detailKind, {}});
    return seeded;
}
void ExtensionHost::cancel(Async::RequestId request) { d->cancel(request); }
void ExtensionHost::bindPlaybackArtwork(PlayerCore &player)
{
    d->player = &player;
    connect(&player, &PlayerCore::playbackSessionEvent, this, [this] { d->scheduleAutoUpdate(); });
    connect(player.backend(), &PlaybackBackend::stateChanged, this, [this] { d->scheduleAutoUpdate(); });
    const auto refresh = [this] { d->refreshPlaybackArtwork(); d->scheduleAutoUpdate(); };
    connect(&player, &PlayerCore::currentTrackChanged, this, refresh);
    connect(&player, &PlayerCore::serviceArtworkSourceChanged, this, refresh);
    connect(&player, &PlayerCore::currentIndexChanged, this, refresh);
    connect(&player, &PlayerCore::queueReset, this, refresh);
    connect(&player, &PlayerCore::queueChanged, this, refresh);
    connect(&player, &PlayerCore::queueTracksChanged, this, refresh);
    connect(&player, &PlayerCore::playbackCleared, this, refresh);
    connect(this, &ExtensionHost::extensionsChanged, this, refresh);
}

ExtensionArtwork::PlaybackOffer ExtensionHost::playbackArtwork() const
{
    return d->playbackOffer;
}

void ExtensionHost::requestPlaybackArtwork(QUuid handle, std::optional<ExtensionArtwork::CachedRendition> cached)
{
    d->requestPlaybackArtwork(handle, std::move(cached));
}

MediaResolver &ExtensionHost::resolver() { return d->mediaResolver; }
bool ExtensionHost::isStorageHealthy() const
{
    return d->initialized && d->backlogsLoaded && d->storageHealthy && !d->outboxClosed;
}
bool ExtensionHost::canAdmitReportablePlayback(const QString &extensionId, QString *errorOut) const
{
    return d->canAdmitReportablePlayback(extensionId, errorOut);
}
void ExtensionHost::setQueueBridge(ExtensionQueueBridge bridge)
{
    d->queueBridge = std::move(bridge);
}
void ExtensionHost::correlateSessionListen(const QString &extensionId, const QString &sessionId,
                                           const QString &listenId, const QString &recordingId,
                                           const QString &occurrenceId, const QString &connectionId,
                                           std::function<void(bool, QString)> done)
{
    if (d->outboxClosing || extensionId.isEmpty() || sessionId.isEmpty() || listenId.isEmpty()) {
        if (done) done(false, QStringLiteral("storage_unavailable"));
        return;
    }
    ExtensionSessionListen row{extensionId, sessionId, listenId, recordingId, occurrenceId, connectionId, now()};
    d->outbox.correlateListen(std::move(row), [this, done = std::move(done)](bool ok, QString problem) mutable {
        if (!ok) {
            d->shutdownStorageClean = false;
            if (problem != QStringLiteral("listen_correlation_conflict")) d->storageFailure(problem);
        }
        if (done) done(ok, std::move(problem));
    });
}
void ExtensionHost::recordSessionEvent(const PlaybackSessionEvent &event)
{
    if (!event.alreadyDurable) d->appendReport(event, {});
}
void ExtensionHost::shutdown(std::chrono::milliseconds budget, std::function<void(bool)> done,
                             CorrelationDrain drainCorrelations)
{
    if (d->shuttingDown) {
        if (done) d->shutdownDone.push_back(std::move(done));
        if (!d->shutdownStarting) d->checkShutdown();
        return;
    }
    d->shuttingDown = true;
    // Defer checkShutdown() until teardown state (deadline, drains, helper
    // stops) is initialized so synchronous signals emitted during setup cannot
    // observe a premature shutdown completion.
    d->shutdownStarting = true;
    if (done) d->shutdownDone.push_back(std::move(done));
    const qint64 budgetMs = std::max<qint64>(0, budget.count());
    d->shutdownDeadline = now() + budgetMs;
    d->correlationsDrained = !drainCorrelations;

    d->refreshPlaybackArtwork();
    d->waitingPlaybackCover = {};
    d->playbackCoverOfferFresh = false;
    d->playbackCoverRgba.clear();
    d->playbackCoverSha256.reset();
    d->playbackCoverFailureCode.clear();
    d->failPlaybackThumbWaiters(u"canceled"_s);
    if (const auto pending = std::exchange(d->playbackCoverRequest, 0)) d->abandonArtwork(pending, u"canceled"_s);
    d->abandonNavigationArtwork(this, u"canceled"_s);
    for (auto &[id, entry] : d->entries) d->clearLibraryCursors(entry);
    for (const auto &route : d->catalogueRoutes.keys()) d->failCatalogueRoute(route, 0, u"extension_unavailable"_s);
    d->readinessInvalidatedRoutes.clear();
    d->secrets.stop();
    d->releaseTimer.stop();
    d->autoDispatch.stop();
    d->releases.cancelDownload();
    if (d->activationCheck) d->activationCheck->cancel();
    const auto pendingLaunches = std::exchange(d->pendingLaunchCompletions, {});
    for (const auto &cb : pendingLaunches) {
        if (cb) cb(false, u"canceled"_s);
    }
    d->maintenance.stop();
    d->wakeTimer.stop();

    bool hasPermittedDrain = false;
    for (auto &[id, entry] : d->entries) {
        d->invalidateCatalogue(entry, u"canceled"_s);
        d->invalidateSignIn(entry);
        if (budgetMs > 0 && entry.enabled && entry.process && entry.process->ready()) {
            const auto activeLeases = entry.leases.values();
            if (!activeLeases.isEmpty() && entry.manifest.status.granted.contains(QStringLiteral("lease"))) {
                for (const auto &lease : activeLeases) d->sendLeaseRelease(entry, lease);
                entry.leases.clear();
                hasPermittedDrain = true;
            }
            if (entry.manifest.status.granted.contains(QStringLiteral("playback.report"))
                && (Impl::reportWork(entry) || entry.pendingWrites > 0
                    || entry.hasDrainableReportAppends()
                    || !entry.delivered.isEmpty() || entry.ackWriting)) {
                hasPermittedDrain = true;
            }
        }
    }

    if (budgetMs > 0) {
        for (auto &[id, entry] : d->entries) {
            if (entry.hasDrainableReportAppends() && !entry.reportAppendInFlight) {
                d->dispatchNextReportAppend(id);
            }
        }
    } else if (std::ranges::any_of(d->entries, [](const auto &kv) {
                   return !kv.second.pendingReportAppends.isEmpty();
               })) {
        d->shutdownStorageClean = false;
    }

    if (hasPermittedDrain) {
        d->shutdownDraining = true;
        d->shutdownDrainUntil = now() + std::min<qint64>(budgetMs / 2, 500);
        for (auto &[id, entry] : d->entries) {
            if (entry.enabled && entry.process && entry.process->ready()
                && entry.manifest.status.granted.contains(QStringLiteral("playback.report"))
                && (Impl::reportWork(entry) || !entry.delivered.isEmpty())) {
                d->deliver(id);
            }
        }
    } else {
        d->beginShutdownStop();
    }
    d->shutdownTimer.start(25);
    if (drainCorrelations) {
        drainCorrelations([self = QPointer(this)](bool ok) {
            if (!self) return;
            self->d->correlationsDrained = true;
            self->d->shutdownStorageClean &= ok;
            self->d->checkShutdown();
        });
    }
    d->shutdownStarting = false;
    d->checkShutdown();
}
bool ExtensionHost::maintenanceTimerActiveForTest() const
{
    return d && d->maintenance.isActive();
}

void ExtensionHost::manageReports(const QJsonObject &args, std::function<void(QJsonObject)> done)
{
    const auto id = args.value("id").toString();
    const auto target = args.value("target").toString();
    const auto verb = args.value("action").toString();
    const auto invalid = u"Reports changed or are unavailable. Review the reports again."_s;
    auto *entry = d->find(id);
    if (!entry || target.isEmpty() || !isStorageHealthy() || d->shuttingDown || entry->managingReports
        || entry->opening || entry->removing || entry->updating || entry->totalPendingWrites())
        return done(failure(invalid));
    const auto match = std::ranges::find_if(entry->reports, [&](const auto &group) {
        return target == Impl::reportTarget(*entry, group);
    });
    if (match == entry->reports.end()) return done(failure(invalid));
    ExtensionReportAction action;
    if (verb == u"discard" && args.size() == 4 && args.value("confirmed").toBool()) {
        action = ExtensionReportAction::Discard;
    } else if (verb == u"hide" && args.size() == 3 && match->visible) {
        action = ExtensionReportAction::Hide;
    } else if (verb == u"retry" && args.size() == 3 && Impl::canRetryReport(*entry, *match)
               && d->eligible(*entry)) {
        action = ExtensionReportAction::ValidateRetry;
    } else {
        return done(failure(u"Select an available report action and confirm any discard."_s));
    }
    const auto *row = Impl::currentConnection(*entry);
    const auto ref = row ? row->status.ref : ExtensionConnectionRef{};
    entry->managingReports = true;
    d->outbox.manageReports(*match, ref, entry->connections.size(), action,
        [this, done = std::move(done), id, target, action, group = *match, invalid](bool ok, QString problem) {
            auto *current = d->find(id);
            if (current) current->managingReports = false;
            d->refresh();
            if (!ok) return done(failure(problem));
            if (action == ExtensionReportAction::ValidateRetry) {
                if (!current || d->shuttingDown || current->opening || current->removing
                    || target != Impl::reportTarget(*current, group) || !Impl::canRetryReport(*current, group)
                    || !d->start(*current)) return done(failure(invalid));
                Impl::retireReportGroup(*current, group, true);
                d->deliver(id);
            } else if (action == ExtensionReportAction::Discard && current) {
                Impl::retireReportGroup(*current, group, false);
            }
            done({{"ok", true}, {"accepted", true},
                  {"count", action == ExtensionReportAction::Hide ? group.visible : group.count}});
        });
}

QJsonObject ExtensionHost::handleIpc(const QString &command, const QJsonObject &args)
{
    if (command == QStringLiteral("extensions-log")) {
        const QString id = args.value(QStringLiteral("id")).toString();
        const auto *entry = d->find(id);
        if (!entry) return failure(QStringLiteral("Unknown extension"));
        return muzaiten::SecretRedactor::global().redactJson({
            {QStringLiteral("ok"), true},
            {QStringLiteral("id"), id},
            {QStringLiteral("lines"), QJsonArray::fromStringList(entry->diagnostics->entries())},
        });
    }
    if (command == QStringLiteral("extensions-list") || command == QStringLiteral("extensions-status")) {
        QJsonArray values;
        const QString id = args.value(QStringLiteral("id")).toString();
        for (const auto &status : extensionStatuses(id, command == u"extensions-status"_s)) {
            auto value = extensionStatusJson(status);
            if (const auto *entry = d->find(status.id)) value.insert("report_groups", Impl::reportGroups(*entry));
            values.append(value);
        }
        return muzaiten::SecretRedactor::global().redactJson({
            {QStringLiteral("ok"), true},
            {QStringLiteral("extensions"), values},
            {QStringLiteral("secret_storage"), secretStatus().toJson()},
            {QStringLiteral("online_checks"), onlineReleaseChecks()},
            {QStringLiteral("storage_ready"), d->initialized && d->backlogsLoaded},
            {QStringLiteral("storage_error"), d->storageError},
        });
    }
    const QString id = args.value(QStringLiteral("id")).toString();
    if (command == QStringLiteral("extensions-enable") || command == QStringLiteral("extensions-disable")) {
        const bool enable = command == QStringLiteral("extensions-enable");
        QStringList grants;
        if (args.contains(QStringLiteral("grants"))) {
            const auto value = args.value(QStringLiteral("grants"));
            if (!enable || !value.isArray() || value.toArray().size() > 64)
                return failure(QStringLiteral("Extension grants must be a list of optional capabilities"));
            for (const auto &grant : value.toArray()) {
                if (!grant.isString() || grant.toString().isEmpty())
                    return failure(QStringLiteral("Invalid optional extension capability"));
                grants.append(grant.toString());
            }
        }
        if (!setEnabled(id, enable, args.value(QStringLiteral("acknowledge_backlog")).toBool(), grants))
            return failure(lastError());
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}};
    }
    if (command == QStringLiteral("extensions-connect")) {
        auto *entry = d->find(id);
        if (!entry || !d->backlogsLoaded || entry->removing || !entry->manifest.status.granted.contains(QStringLiteral("connections")))
            return failure(QStringLiteral("Extension connections are unavailable or need approval"));
        if (!d->eligible(*entry)) return failure(QStringLiteral("Extension is unavailable or needs approval"));
        if (entry->process && entry->process->ready()
            && (entry->reopenRejected || (!entry->binding && !Impl::currentConnection(*entry)))) {
            // A helper that was refused after removal gets a new handshake.
            d->replaceProcess(*entry, QStringLiteral("Extension restarted for connection"));
            entry->opening.reset();
        }
        entry->allowAfterRemoval = true;
        entry->reopenOnly.reset();
        entry->reopenRejected = false;
        if (!d->start(*entry)) { entry->allowAfterRemoval = false; return failure(QStringLiteral("Extension could not start")); }
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}};
    }
    if (command == QStringLiteral("extensions-remove-connection")) {
        auto *entry = d->find(id);
        const auto ref = ExtensionConnectionRef::read(args);
        if (!entry || !ref || !d->removeConnection(*entry, *ref))
            return failure(QStringLiteral("Extension connection is stale or unavailable"));
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}};
    }
    if (command == QStringLiteral("extensions-invoke")) {
        const auto *entry = d->find(id);
        const QString action = args.value(QStringLiteral("action")).toString();
        if (!entry || !entry->enabled || entry->blocked || !entry->manifest.status.granted.contains(QStringLiteral("actions"))) return failure(QStringLiteral("Extension is disabled or unavailable"));
        if (std::none_of(entry->manifest.status.actions.cbegin(), entry->manifest.status.actions.cend(), [&](const auto &a) { return a.id == action; }))
            return failure(QStringLiteral("Unknown extension action"));
        if (args.contains(QStringLiteral("input")) && !args.value(QStringLiteral("input")).isObject())
            return failure(QStringLiteral("Extension input must be an object"));
        const auto request = invokeAction(id, action, args.value(QStringLiteral("input")).toObject(), [this](auto result) {
            if (result.ok()) emit actionReady(std::move(*result.value));
            else emit notice(result.error.message, 10000);
        });
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}, {QStringLiteral("request"), static_cast<qint64>(request)}};
    }
    return failure(QStringLiteral("Unknown extension command"));
}
