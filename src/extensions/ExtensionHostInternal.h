#pragma once
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionActivationCheck.h"
#include "extensions/ExtensionReleaseStore.h"
#include "core/StartupTiming.h"
#include "native/Crypto.h"
#include "native/Fs.h"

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
#include "runtime/JsonQt.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/ScopeGuard.h"
#include "native/ThreadPool.h"
#include "native/Utf8.h"

#include <QSet>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace muzaiten::extension_host_detail {

constexpr qsizetype maxConcurrentSignIns = 8;
inline const QString secretBackendSetting = QStringLiteral("extensions/secret-backend");

ExtensionSecretBackend readSecretBackend(SettingsStore &settings);
qint64 now();
QString approvalKey(const QString &id);

struct Approval {
    QByteArray fingerprint;
    QStringList capabilities;
    bool enabled = false;
    bool legacy = false;
    QString version;
    muzaiten::native::Json requested = muzaiten::native::Json::object();
};

Approval readApproval(const QString &setting);
QStringList grantFor(const ExtensionManifest &manifest, const Approval &approval);
muzaiten::native::Json failure(const QString &error);
QString plainText(const QString &text);
bool parseExtensionTrackObject(const QString &extensionId, const muzaiten::native::Json &object, Track &out);

using LibraryReadResult = std::expected<ExtensionLibrary::ReadResponse, QString>;

// A queued read can be removed before a worker claims it; a running read keeps
// its slot until its bounded work has exited.
class LibraryReadJob final : public std::enable_shared_from_this<LibraryReadJob> {
public:
    using Work = std::function<LibraryReadResult(const std::atomic_bool &)>;
    using Done = std::function<void(LibraryReadResult)>;

    explicit LibraryReadJob(Work work) : m_work(std::move(work)) {}

    void start(muzaiten::native::EventLoop &loop, muzaiten::native::AliveToken alive, Done done)
    {
        {
            std::scoped_lock lock(m_mutex);
            m_loop = &loop;
            m_alive = std::move(alive);
            m_done = std::move(done);
        }
        auto self = shared_from_this();
        muzaiten::native::ThreadPool::global().submitDetached([self = std::move(self)]() mutable {
            int expected = StateQueued;
            if (!self->m_state.compare_exchange_strong(expected, StateRunning, std::memory_order_acq_rel)) {
                return;
            }
            Work work;
            {
                std::scoped_lock lock(self->m_mutex);
                work = std::move(self->m_work);
            }
            LibraryReadResult result = work
                ? work(self->m_permit)
                : LibraryReadResult(std::unexpected(QStringLiteral("canceled")));
            self->deliver(std::move(result));
        });
    }

    void cancel()
    {
        m_permit.store(false, std::memory_order_release);
        int expected = StateQueued;
        if (!m_state.compare_exchange_strong(expected, StateRemoved, std::memory_order_acq_rel)) {
            return;
        }
        m_removed.store(true, std::memory_order_release);
        {
            std::scoped_lock lock(m_mutex);
            m_work = {};
        }
        deliver(LibraryReadResult(std::unexpected(QStringLiteral("canceled"))));
    }

    bool permitted() const { return m_permit.load(std::memory_order_acquire); }
    bool removed() const { return m_removed.load(std::memory_order_acquire); }

private:
    static constexpr int StateQueued = 0;
    static constexpr int StateRunning = 1;
    static constexpr int StateRemoved = 2;

    void deliver(LibraryReadResult result)
    {
        muzaiten::native::EventLoop *loop = nullptr;
        muzaiten::native::AliveToken alive;
        Done done;
        {
            std::scoped_lock lock(m_mutex);
            loop = m_loop;
            alive = std::move(m_alive);
            done = std::move(m_done);
        }
        if (!done || !loop || !alive.alive()) {
            return;
        }
        muzaiten::native::postGuarded(*loop, std::move(alive), [done = std::move(done), result = std::move(result)]() mutable {
            done(std::move(result));
        });
    }

    std::mutex m_mutex;
    Work m_work;
    Done m_done;
    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveToken m_alive;
    std::atomic<int> m_state{StateQueued};
    std::atomic_bool m_permit{true};
    std::atomic_bool m_removed{false};
};

} // namespace muzaiten::extension_host_detail

class ExtensionHost::Impl {
public:
    using Approval = muzaiten::extension_host_detail::Approval;
    using LibraryReadJob = muzaiten::extension_host_detail::LibraryReadJob;
    using LibraryReadResult = muzaiten::extension_host_detail::LibraryReadResult;
    struct Entry {
        ExtensionManifest manifest;
        std::shared_ptr<ExtensionProcess> process;
        std::optional<muzaiten::native::Json> deliveredSettings;
        std::shared_ptr<ExtensionDiagnostics> diagnostics = std::make_shared<ExtensionDiagnostics>();
        std::shared_ptr<ExtensionAuth> signIn;
        Approval approval;
        QVector<ExtensionStoredConnection> connections;
        std::optional<ExtensionConnectionRef> binding;
        std::optional<ExtensionConnectionRef> reopenOnly;
        bool reopenRejected = false;
        std::shared_ptr<ExtensionProcess::Incoming> opening;
        std::shared_ptr<std::atomic_bool> secretBinding;
        bool removing = false, allowAfterRemoval = false, waking = false, wakeFailed = false, updating = false;
        QString accountLabel, accountHandle;
        std::optional<ExtensionArtworkDescriptor> accountAvatar;
        QHash<QString, ExtensionArtworkDescriptor> listedAccountAvatars;
        QMap<QString, QString> accountErrors;
        QString cleanupError;
        QString errorConnection;
        int activeWork = 0;
        bool activeHoldStarted = false;
        muzaiten::native::Deadline activeUntil;
        bool enabled = false, fetching = false, ackWriting = false, blocked = false;
        bool backlogNotice = false, managingReports = false, reportWakeAttempted = false;
        QVector<ExtensionReportGroup> reports;
        QString reportScope = QString::fromStdString(muzaiten::native::randomUuidV4());
        qint64 retryAt = 0, idleSince = 0, lastSent = 0, lastAck = 0, ackWanted = 0;
        int pendingWrites = 0, workWrites = 0;
        struct PendingReportAppend {
            muzaiten::native::Json data = muzaiten::native::Json::object();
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
            muzaiten::native::Json params = muzaiten::native::Json::object();
            std::function<void(Async::Result<muzaiten::native::Json>)> done;
            qint64 deadlineMs = 0;
            quint64 timingAttempt = 0;
        };
        struct IdleMediaRequest {
            Async::RequestId id;
            muzaiten::native::Json params = muzaiten::native::Json::object();
            std::function<void(Async::Result<muzaiten::native::Json>)> done;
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
        std::unordered_map<ExtensionTrackOwnerKey, CheckedPublicProvenance> publicProvenance;
        QVector<ExtensionTrackOwnerKey> publicProvenanceOrder;
        std::shared_ptr<const ExtensionArtwork::Root> artworkRoot;
        quint64 artworkRootGeneration = 0;
        std::unique_ptr<muzaiten::native::NativeTimer> disableStopTimer;
    };
    struct CataloguePending {
        Async::RequestId id;
        ExtensionCatalogue::Query query;
        ExtensionCatalogue::Reply done;
        std::optional<Async::Result<muzaiten::native::Json>> wireReply;
        std::optional<ExtensionCatalogue::Wire::QueueReplay> replay = {};
        muzaiten::native::Deadline replayDeadline = {};
    };
    struct CatalogueNavigation {
        ExtensionCatalogue::Session session;
        quint64 generation = 0;
        CatalogueOwner *owner = nullptr;
        muzaiten::native::AliveToken ownerAlive;
        QString method;
        muzaiten::native::Json params = muzaiten::native::Json::object();
        ExtensionCatalogue::Cursor cursor;
        QString wireCursor;
        std::optional<CataloguePending> pending;
        QVector<ExtensionCatalogue::Artwork> artwork;
        ExtensionCatalogue::Wire::Pagination pagination;
        std::optional<ExtensionCatalogue::SubjectKind> detailKind;
        QHash<QString, QString> artworkMediaItems;
    };
    struct CatalogueRoute {
        std::optional<ExtensionCatalogue::Detail> initialDetail;
        struct Checked : ExtensionCatalogue::Result {
            Async::RequestId request;
            int actionCount = 0;
        };
        CatalogueOwner pageOwner, detailOwner;
        muzaiten::native::NativeTimer deadline;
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
    PlayerCore *player = nullptr;
    muzaiten::native::AliveToken playerAlive;
    std::vector<muzaiten::native::ScopedConnection> playerConns;
    std::optional<PlaybackArtwork> playbackCover;
    ExtensionArtwork::PlaybackOffer playbackOffer;
    Async::RequestId playbackCoverRequest = 0;
    QString waitingPlaybackCover;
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
        bool accountAvatarMode = false;
        int targetTier = 0;
        bool highPriority = false;
        QVector<RawArtworkWaiter> rawCallbacks;
    };
    QVector<PendingTrackThumb> pendingTrackThumbs;
    QHash<QString, QVector<TrackThumbCallback>> activeTrackThumbCallbacks;
    QHash<QString, std::shared_ptr<QVector<RawArtworkWaiter>>> activeRawArtworkCallbacks;

    enum class ArtworkKind { Catalogue, Playback, TrackThumbnail, AccountAvatar };
    struct ArtworkPending {
        const void *key = nullptr;
        muzaiten::native::AliveToken owner;
        ArtworkKind kind = ArtworkKind::Catalogue;
        // Playback jobs carry their authority in the descriptor's live offer handle.
        std::optional<quint64> navigation;
        ExtensionCatalogue::Session session;
        ExtensionCatalogue::Artwork descriptor;
        QString ticket;
        ExtensionArtwork::Reply done;
        std::shared_ptr<ExtensionArtwork::Permit> permit;
        std::shared_ptr<const ExtensionArtwork::Root> root;
        std::shared_ptr<muzaiten::native::NativeTimer> timer;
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
    muzaiten::native::EventLoop *loop = nullptr;
    std::thread::id ownerThread;
    Paths paths;
    ExtensionReleaseStore releases;
    std::unique_ptr<ExtensionActivationCheckRunner> activationCheck;
    bool activationCheckIsRemote = false;
    QHash<QString, std::function<void(bool, QString)>> pendingLaunchCompletions;
    muzaiten::native::NativeTimer releaseTimer;
    bool releaseBusy = false;
    QSet<QString> pendingChecks, pendingUpdates, incompatibleChecked;
    muzaiten::native::NativeTimer autoDispatch;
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
    QHash<const CatalogueOwner *, CatalogueNavigation> catalogue;
    struct ReadinessInvalidatedRoute {
        ExtensionCatalogue::Session session;
        quint64 pageSerial = 0;
        quint64 detailSerial = 0;
    };
    QHash<QString, std::shared_ptr<CatalogueRoute>> catalogueRoutes;
    QHash<QString, ReadinessInvalidatedRoute> readinessInvalidatedRoutes;
    QHash<Async::RequestId, ArtworkPending> artwork;
    muzaiten::domain::DomainCoordinator *catalogueOwner = nullptr;
    muzaiten::native::AliveToken catalogueOwnerAlive;
    ExtensionQueueBridge queueBridge;
    struct PublicCacheState {
        mutable std::mutex mutex;
        QHash<QString, PublicExtensionMetadata> checkedByOwnerKey;
        QHash<QString, PublicExtensionMetadata> cachedByOwnerKey;
        QVector<QString> cachedOrder;
    };
    std::shared_ptr<PublicCacheState> publicCache = std::make_shared<PublicCacheState>();
    muzaiten::native::ThreadPool artworkWorker{
        []() -> size_t {
            const auto hc = static_cast<int>(std::thread::hardware_concurrency());
            return static_cast<size_t>(std::clamp(hc > 0 ? hc / 2 : 2, 2, 3));
        }(),
        "mzt-ext-art"};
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
    muzaiten::native::NativeTimer maintenance, shutdownTimer, wakeTimer;
    muzaiten::native::NativeTimer credentialRetry;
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

    Impl(ExtensionHost *owner, Paths p, SettingsStore &store, Timing limits, muzaiten::native::EventLoop *eventLoop);

    bool hasCatalogueOwner() const noexcept { return catalogueOwner != nullptr && catalogueOwnerAlive.alive(); }
    void post(muzaiten::native::EventLoop::Task fn) { muzaiten::native::postGuarded(*loop, alive.token(), std::move(fn)); }
    void postAfter(std::chrono::milliseconds delay, muzaiten::native::EventLoop::Task fn)
    {
        const auto token = alive.token();
        loop->scheduleAfter(delay, [token, fn = std::move(fn)]() mutable {
            if (token.alive() && fn) fn();
        });
    }
    void bindCatalogueOwnerHook(CatalogueOwner &owner)
    {
        owner.m_onDestroyed = [this, hostAlive = alive.token(), key = &owner]() {
            if (hostAlive.alive()) abandonCatalogue(key, QStringLiteral("canceled"));
        };
    }
    static void clearCatalogueOwnerHook(CatalogueOwner *owner)
    {
        if (owner) owner->m_onDestroyed = {};
    }

    bool autoEnabled(const QString &id) const;
    bool mediaBusy(const Entry &entry) const;
    void scheduleAutoUpdate();
    void dispatchAutoUpdate();
    bool hasLocalManifestOnDisk(const QString &id) const;
    void resolveLaunchCompletion(const QString &id, bool ok, const QString &code);
    void finishLaunch(const QString &id);
    void checkLaunch(const QString &id, const muzaiten::native::Deadline &deadline);
    void rollbackRelease(const QString &id, const QString &code);
    void resumeReleaseApprovals();
    void startReportStorage();
    void loadConnections();
    void scheduleCredentialCleanup();
    void nextCredentialCleanup();
    void failStartupStorage(const QString &problem);
    void verifyApprovals();
    Entry *find(const QString &id);
    std::shared_ptr<const ServiceRoutingTable> buildRoutingTable() const;
    void refreshServiceRouting(bool notify);
    Entry &getOrRecordMissing(const QString &id);
    static const ExtensionStoredConnection *currentConnection(const Entry &entry);
    static bool live(const Entry &entry, quint64 generation);
    bool signInSlotAvailable() const;
    bool signInAvailable(const Entry &entry) const;
    static void invalidateSignIn(Entry &entry, bool deliver = true);
    ExtensionAuth *ownedSignIn(const QString &id, const QString &owner);
    static void invalidateSecretBinding(Entry &entry);
    qint64 monotonicNow() const;
    static void clearLibraryCursors(Entry &entry);
    void failPendingScoped(Entry &entry, const QString &code, const QString &message);
    void failIdleMediaRequests(Entry &entry, const QString &code, const QString &message);
    void replaceProcess(Entry &entry, const QString &failMessage);
    muzaiten::native::Json effectiveSettingsFor(const Entry &entry) const;
    bool restartRequiredFor(const Entry &entry, const muzaiten::native::Json &effective) const;
    void flushPendingScoped(Entry &entry);
    static bool reportable(const Entry *entry);
    bool canAdmitReportablePlayback(const QString &extensionId, QString *errorOut = nullptr) const;
    void appendReport(const PlaybackSessionEvent &event, MediaResolver::AdmissionDone done);
    void dispatchNextReportAppend(const QString &id);
    void recoverStorageHealth();
    bool registerLease(const MediaLease &lease);
    std::optional<quint64> beginRead(const PlayableSource &source, bool speculative);
    void endRead(const QString &extensionId, quint64 reservation);
    void sendLeaseRelease(Entry &entry, const MediaLease &lease);
    void releaseLease(const MediaLease &lease);
    Async::RequestId checkLease(const MediaLease &lease, MediaResolver::CheckDone done);
    void invalidateLeases(Entry &entry, const QString &leaseId, const QString &reason,
                          const QString &connectionId = {});
    static void resetDelivery(Entry &entry);
    static void retireReportGroup(Entry &entry, const ExtensionReportGroup &group, bool retry);
    void clearBinding(Entry &entry, const QString &leaseReason = QStringLiteral("connection_replaced"));
    void invalidateBinding(Entry &entry, const QString &leaseReason = QStringLiteral("connection_replaced"));
    bool currentSecretBinding(const Entry &entry, quint64 generation, const ExtensionConnectionRef &ref) const;
    void recordCredentials(const ExtensionStoredConnection &row, const QStringList &names,
                           ExtensionSecretBackend backend, std::function<void(bool)> done);
    void requestSecret(Entry &entry, quint64 generation, ExtensionSecrets::Operation operation,
                       const muzaiten::native::Json &params, const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                       ExtensionProcess::IncomingReply reply);
    bool libraryRequestBinding(const Entry &entry, quint64 generation, const muzaiten::native::Json &params,
                               const QString &capability, std::optional<ExtensionConnectionRef> &scopedOut,
                               QString &errorOut) const;
    void clearCheckedProvenance(Entry &entry);
    PublicMetadataCacheLookup makePublicCacheLookup(std::shared_ptr<const ServiceRoutingTable> routing) const;
    void requestLibraryRead(Entry &entry, quint64 generation, const muzaiten::native::Json &params,
                            const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                            ExtensionProcess::IncomingReply reply);
    void requestLibraryCommand(Entry &entry, quint64 generation, const muzaiten::native::Json &params,
                               const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                               ExtensionProcess::IncomingReply reply);
    void requested(const QString &id, quint64 generation, const QString &method, const muzaiten::native::Json &params,
                   const std::shared_ptr<ExtensionProcess::Incoming> &incoming, ExtensionProcess::IncomingReply reply);
    void notified(const QString &id, quint64 generation, const QString &name, const muzaiten::native::Json &data);
    void updateActive(Entry &entry, int active);
    bool removeConnection(Entry &entry, const ExtensionConnectionRef &ref);
    qint64 wakeNow() const { return timing.wakeClock ? timing.wakeClock() : muzaiten::extension_host_detail::now(); }
    qint64 wakeAt(const Entry &entry) const;
    void scheduleWakes();
    void serviceWakes();
    void consumeWake(Entry &entry);
    void storageFailure(const QString &problem);
    void refresh();
    bool recordIncompatibility(Entry &entry, const ExtensionManifest &current);
    bool eligible(const Entry &entry);
    static QString artworkClearKey(const QString &id) { return QStringLiteral("extensions/artwork-clear/") + id; }
    bool dispatchArtworkClear(Entry &entry);
    bool start(Entry &entry, std::optional<ExtensionConnectionRef> reopenOnly = {});
    Async::RequestId requestTrackAction(const QString &id, const QString &method, muzaiten::native::Json params,
                                        const QString &accountPin, std::function<void(Async::Result<muzaiten::native::Json>)> done,
                                        bool requireAccountPin = false);
    Async::RequestId request(const QString &id, const QString &method, const muzaiten::native::Json &params,
                             std::function<void(Async::Result<muzaiten::native::Json>)> done, quint64 timingAttempt = 0,
                             Async::RequestId deferredId = 0);
    void cancel(Async::RequestId requestId);
    static std::optional<ExtensionReadiness> explicitCapabilityReadiness(const Entry &entry, const QString &capability);
    static QString serviceReadiness(const Entry &entry, const QString &capability);
    QString serviceAdmission(const Entry *entry, const ExtensionConnectionRef &connection, const QString &capability);
    static Async::Result<ExtensionCatalogue::Result> catalogueFailure(Async::RequestId id, QString code);
    void postCatalogueFailure(muzaiten::native::AliveToken owner, Async::RequestId id, QString code, ExtensionCatalogue::Reply done);
    void abandonCatalogue(const CatalogueOwner *owner, const QString &code, bool cancelWire = true);
    void clearReadinessInvalidatedRoutes(const QString &extensionId);
    bool sameCatalogueActionContext(const QString &routeId, const ExtensionCatalogue::Session &session,
                                    quint64 serial, bool detail) const;
    void invalidateCatalogue(const Entry &entry, const QString &code, bool cancelWire = true,
                             bool preserveReadinessContext = false);
    void serviceReadinessChanged(Entry &entry, const QString &capability);
    void sendCatalogue(Entry &entry, CatalogueNavigation &navigation, muzaiten::native::Json params);
    void deliverCatalogue(const CatalogueOwner *owner, quint64 generation, Async::RequestId request);
    Async::RequestId requestCatalogue(CatalogueOwner &owner, const QString &id, const ExtensionConnectionRef &connection,
                                      ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done);
    void closeCatalogueRoute(const QString &key);
    void failCatalogueRoute(const QString &key, quint64 serial, const QString &code);
    static std::optional<QString> catalogueReadiness(const Entry &entry);
    void advanceCatalogueRoute(const QString &key);
    void openCatalogueRoute(const QString &key, quint64 serial, QString extension, QString destination,
                            std::optional<ExtensionCatalogue::Session> session = {},
                            std::optional<ExtensionCatalogue::Detail> detail = {});
    void queryCatalogueRoute(const QString &key, quint64 serial, ExtensionCatalogue::Query query,
                             const QString &accountPin);
    void sendCatalogueRoute(const QString &key, CatalogueRoute &route, quint64 serial, ExtensionCatalogue::Query query);
    void closeCatalogueDetail(CatalogueRoute &route);
    std::expected<const ExtensionCatalogue::Item *, ExtensionCatalogue::ObservationError>
    selectedCatalogueItem(const CatalogueRoute &route, const ExtensionCatalogue::ObservationSelection &selection);
    const ExtensionCatalogue::Artwork *routeArtwork(CatalogueRoute &route, const ExtensionArtwork::RouteRequest &request);
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request);
    QString artworkSessionAdmission(const ExtensionCatalogue::Session &session);
    std::optional<PlaybackArtwork> checkedPlaybackArtwork();
    static QByteArray scaleRgbaSquare(const QByteArray &src, int srcSide, int dstSide);
    bool matchesPlaybackCover(const QString &extId, const QString &connId, const QString &artRef) const;
    void deliverSinglePlaybackThumb(const PlaybackArtwork &cover, ExtensionArtwork::Size size,
                                    const QString &sha256Hex, QVector<TrackThumbCallback> callbacks);
    void deliverPlaybackThumbWaiters(const PlaybackArtwork &cover);
    void failPlaybackThumbWaiters(const QString &code);
    void refreshPlaybackArtwork();
    bool ownsPlaybackArtwork(const QString &handle);
    void requestPlaybackArtwork(const QString &handle, std::optional<ExtensionArtwork::CachedRendition> cached);
    void postArtworkFailure(muzaiten::native::AliveToken owner, Async::RequestId request,
                            QString code, ExtensionArtwork::Reply done);
    void abandonArtwork(Async::RequestId request, const QString &code, bool cancelWire = true);
    void failTrackThumbJob(PendingTrackThumb &job, const QString &code);
    void failPendingTrackThumbs(const QString &extensionId);
    std::optional<ExtensionArtworkDescriptor> authorizedAccountAvatar(const Entry &entry, const QString &artworkRef) const;
    void retireUnauthorizedAccountAvatars(const Entry &entry, const QString &code = QStringLiteral("stale_connection"));
    void pumpPendingTrackThumbnails();
    void releaseArtworkSlot(QHash<Async::RequestId, ArtworkPending>::iterator it);
    void finishArtworkFailure(QHash<Async::RequestId, ArtworkPending>::iterator it, QString code);
    void abandonNavigationArtwork(const void *owner, const QString &code, bool cancelWire = true);
    QString artworkAdmission(const ArtworkPending &pending);
    template<class Work, class Done>
    void runArtworkWorker(Async::RequestId request, ArtworkPending &pending, Work work, Done done)
    {
        using Output = std::invoke_result_t<Work>;
        pending.worker = true;
        artworkWorker.submitTo(
            *loop, alive.token(), std::move(work),
            [this, request, done = std::move(done)](Output result) mutable {
                auto it = artwork.find(request);
                if (it == artwork.end()) return;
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
    }
    void artworkWireRequest(Async::RequestId request, const ArtworkPending &pending, const QString &method,
                            muzaiten::native::Json params);
    void dispatchPinnedArtwork(ExtensionCatalogue::Session session);
    void artworkRootReady(Async::RequestId id, ArtworkPending &job, std::shared_ptr<const ExtensionArtwork::Root> root);
    void sendArtworkFetch(Async::RequestId id, ArtworkPending &job);
    void artworkWireReply(Async::RequestId request, Async::Result<muzaiten::native::Json> reply);
    Async::RequestId requestArtwork(CatalogueOwner &owner, const ExtensionCatalogue::Session &session,
                                    const ExtensionCatalogue::Artwork &descriptor, ExtensionArtwork::Reply done,
                                    std::optional<ExtensionArtwork::Size> rendition = {},
                                    int targetSide = 0);
    void fetchArtwork(Async::RequestId request, const void *key, muzaiten::native::AliveToken owner,
                      ArtworkKind kind, std::optional<quint64> navigation,
                      const ExtensionCatalogue::Session &session, const ExtensionCatalogue::Artwork &descriptor,
                      ExtensionArtwork::Reply done, std::optional<ExtensionArtwork::Size> rendition,
                      int targetSide = 0, QString mediaItem = {});
    static QString reportReason(const Entry &entry, const ExtensionReportGroup &group);
    static bool reportWork(const Entry &entry);
    static bool canRetryReport(const Entry &entry, const ExtensionReportGroup &group);
    static QString reportTarget(const Entry &entry, const ExtensionReportGroup &group);
    static muzaiten::native::Json reportGroups(const Entry &entry);
    void deliver(const QString &id);
    void acknowledge(const QString &id, quint64 generation, qint64 seq);
    void writeAck(const QString &id, quint64 generation);
    bool needsMaintenance() const;
    void syncMaintenanceTimer();
    void tick();
    void finishShutdown(bool clean);
    void beginShutdownStop();
    void checkShutdown();
    muzaiten::native::AliveGuard alive;
};
