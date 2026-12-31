#pragma once
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionActivationCheck.h"
#include "extensions/ExtensionReleaseStore.h"
#include "core/StartupTiming.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"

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
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/ScopeGuard.h"
#include "native/ThreadPool.h"
#include "native/Utf8.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace muzaiten::extension_host_detail {

constexpr std::size_t maxConcurrentSignIns = 8;
inline const std::string secretBackendSetting = "extensions/secret-backend";

ExtensionSecretBackend readSecretBackend(SettingsStore &settings);
std::int64_t now();
std::string approvalKey(const std::string &id);

struct Approval {
    std::string fingerprint;
    std::vector<std::string> capabilities;
    bool enabled = false;
    bool legacy = false;
    std::string version;
    muzaiten::native::Json requested = muzaiten::native::Json::object();
};

Approval readApproval(const std::string &setting);
// Capabilities the user has neither granted nor been asked about.
std::vector<std::string> unreviewedCapabilities(const ExtensionStatus &status, const Approval &approval);
std::vector<std::string> grantFor(const ExtensionManifest &manifest, const Approval &approval);
muzaiten::native::Json failure(const std::string &error);
std::string plainText(const std::string &text);
bool parseExtensionTrackObject(const std::string &extensionId, const muzaiten::native::Json &object, Track &out);

inline bool containsStr(const std::vector<std::string> &vec, std::string_view value)
{
    return std::ranges::find(vec, value) != vec.end();
}

using LibraryReadResult = std::expected<ExtensionLibrary::ReadResponse, std::string>;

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
                : LibraryReadResult(std::unexpected(std::string("canceled")));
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
        deliver(LibraryReadResult(std::unexpected(std::string("canceled"))));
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
        std::vector<ExtensionStoredConnection> connections;
        std::optional<ExtensionConnectionRef> binding;
        std::optional<ExtensionConnectionRef> reopenOnly;
        bool reopenRejected = false;
        std::shared_ptr<ExtensionProcess::Incoming> opening;
        std::shared_ptr<std::atomic_bool> secretBinding;
        bool removing = false, allowAfterRemoval = false, waking = false, wakeFailed = false, updating = false;
        std::string accountLabel, accountHandle;
        std::optional<ExtensionArtworkDescriptor> accountAvatar;
        std::unordered_map<std::string, ExtensionArtworkDescriptor> listedAccountAvatars;
        std::map<std::string, std::string> accountErrors;
        std::string cleanupError;
        std::string errorConnection;
        int activeWork = 0;
        bool activeHoldStarted = false;
        muzaiten::native::Deadline activeUntil;
        bool enabled = false, fetching = false, ackWriting = false, blocked = false;
        bool backlogNotice = false, managingReports = false, reportWakeAttempted = false;
        std::vector<ExtensionReportGroup> reports;
        std::string reportScope = muzaiten::native::randomUuidV4();
        std::int64_t retryAt = 0, idleSince = 0, lastSent = 0, lastAck = 0, ackWanted = 0;
        int pendingWrites = 0, workWrites = 0;
        struct PendingReportAppend {
            muzaiten::native::Json data = muzaiten::native::Json::object();
        };
        std::vector<PendingReportAppend> pendingReportAppends;
        bool reportAppendInFlight = false;
        bool reportAppendRetrying = false;
        bool shutdownReportAppendFailed = false;
        int reportAppendFailures = 0;
        std::int64_t nextReportAppendRetryMs = 0;
        int totalPendingWrites() const
        {
            return pendingWrites + static_cast<int>(pendingReportAppends.size());
        }
        bool hasDrainableReportAppends() const
        {
            return !pendingReportAppends.empty() && !shutdownReportAppendFailed;
        }
        std::uint64_t generation = 0, deliveryEpoch = 0;
        std::vector<std::int64_t> crashes;
        std::size_t helloRetries = 0;
        std::unordered_map<std::int64_t, std::string> delivered;
        std::unordered_set<std::int64_t> acknowledgedDelivered;
        std::unordered_set<std::int64_t> retiredDelivery;
        struct PendingScopedRequest {
            Async::RequestId id = 0;
            std::uint64_t generation = 0;
            std::string method;
            ExtensionConnectionRef connection;
            muzaiten::native::Json params = muzaiten::native::Json::object();
            std::function<void(Async::Result<muzaiten::native::Json>)> done;
            std::int64_t deadlineMs = 0;
            std::uint64_t timingAttempt = 0;
        };
        struct IdleMediaRequest {
            Async::RequestId id;
            muzaiten::native::Json params = muzaiten::native::Json::object();
            std::function<void(Async::Result<muzaiten::native::Json>)> done;
            std::uint64_t timingAttempt;
        };
        std::vector<IdleMediaRequest> idleMediaRequests;
        bool idleStopping = false;
        std::unordered_map<std::string, MediaLease> leases;
        std::unordered_set<Async::RequestId> speculativeResolves;
        std::unordered_set<Async::RequestId> mediaResolves;
        std::unordered_set<Async::RequestId> foregroundMediaResolves;
        struct ForegroundResolveIdleWake {
            const void *tag = nullptr;
            muzaiten::native::AliveToken alive;
            std::function<void()> callback;
        };
        std::vector<ForegroundResolveIdleWake> foregroundResolveIdleWakes;
        bool checkingLaunch = false;
        std::unordered_map<Async::RequestId, std::string> pendingLeaseResolves;
        struct ReadReservation {
            std::string account;
            std::string occurrence;
            std::string leaseId;
            std::uint64_t generation;
            bool speculative;
        };
        std::unordered_map<std::uint64_t, ReadReservation> readReservations;
        std::size_t readCount(const std::string &account, bool speculativeOnly = false) const
        {
            return static_cast<std::size_t>(std::ranges::count_if(readReservations, [&](const auto &pair) {
                return pair.second.account == account && (!speculativeOnly || pair.second.speculative);
            }));
        }
        std::string speculativeAccount;
        std::int64_t lastSpeculativeResolveAt = 0;
        std::int64_t speculativeBlockedUntil = 0;
        std::vector<PendingScopedRequest> pendingScoped;
        std::unordered_map<std::string, ExtensionLibrary::CursorState> libraryCursors;
        std::deque<std::string> libraryCursorOrder;
        std::shared_ptr<LibraryReadJob> libraryRead;
        struct CheckedPublicProvenance {
            ExtensionCatalogue::Reference subjectRef;
            ExtensionCatalogue::Reference listingRef;
            ExtensionCatalogue::Fields fields;
            ExtensionCatalogue::Fact<std::string> supplier;
            ExtensionCatalogue::Fact<std::string> listingForm;
            ExtensionCatalogue::Fact<std::vector<ExtensionCatalogue::Rendition>> listingQuality;
            std::vector<std::string> listingIdentifiers;
        };
        std::unordered_map<ExtensionTrackOwnerKey, CheckedPublicProvenance> publicProvenance;
        std::deque<ExtensionTrackOwnerKey> publicProvenanceOrder;
        std::shared_ptr<const ExtensionArtwork::Root> artworkRoot;
        std::uint64_t artworkRootGeneration = 0;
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
        std::uint64_t generation = 0;
        CatalogueOwner *owner = nullptr;
        muzaiten::native::AliveToken ownerAlive;
        std::string method;
        muzaiten::native::Json params = muzaiten::native::Json::object();
        ExtensionCatalogue::Cursor cursor;
        std::string wireCursor;
        std::optional<CataloguePending> pending;
        std::vector<ExtensionCatalogue::Artwork> artwork;
        ExtensionCatalogue::Wire::Pagination pagination;
        std::optional<ExtensionCatalogue::SubjectKind> detailKind;
        std::unordered_map<std::string, std::string> artworkMediaItems;
    };
    struct CatalogueRoute {
        std::optional<ExtensionCatalogue::Detail> initialDetail;
        struct Checked : ExtensionCatalogue::Result {
            Async::RequestId request;
            int actionCount = 0;
        };
        CatalogueOwner pageOwner, detailOwner;
        muzaiten::native::NativeTimer deadline;
        std::string extension, destination, account;
        std::string fingerprint;
        std::optional<ExtensionCatalogue::Session> session;
        std::optional<std::uint64_t> processGeneration;
        std::uint64_t openingSerial = 0;
        std::uint64_t pageSerial = 0, detailSerial = 0;
        Async::RequestId pendingPage = 0, pendingDetail = 0;
        std::optional<Checked> page, detail;
    };
    struct PlaybackArtwork {
        ExtensionCatalogue::Session session;
        ExtensionCatalogue::Artwork descriptor;
        std::string occurrence;
        bool operator==(const PlaybackArtwork &) const = default;
    };
    PlayerCore *player = nullptr;
    muzaiten::native::AliveToken playerAlive;
    std::vector<muzaiten::native::ScopedConnection> playerConns;
    std::optional<PlaybackArtwork> playbackCover;
    ExtensionArtwork::PlaybackOffer playbackOffer;
    Async::RequestId playbackCoverRequest = 0;
    std::string waitingPlaybackCover;
    bool playbackCoverOfferFresh = false;
    std::vector<std::uint8_t> playbackCoverRgba;
    std::optional<std::vector<std::uint8_t>> playbackCoverSha256;
    std::string playbackCoverFailureCode;

    using TrackThumbCallback =
        std::function<void(std::vector<std::uint8_t>, int, std::optional<ExtensionArtwork::CacheKey>, std::string)>;
    using RawArtworkCallback =
        std::function<void(ExtensionArtwork::VerifiedBytes, std::string)>;
    struct RawArtworkWaiter {
        Async::RequestId id = 0;
        RawArtworkCallback callback;
    };
    struct PlaybackThumbWaiter {
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Row;
        std::string sha256Hex;
        std::vector<TrackThumbCallback> callbacks;
    };
    std::vector<PlaybackThumbWaiter> playbackCoverThumbWaiters;
    struct PendingTrackThumb {
        std::string key;
        std::string extensionId;
        std::string connectionId;
        std::string artworkRef;
        std::string mediaItem;
        std::string sha256Hex;
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Header;
        std::int64_t deadlineMs = 0;
        std::vector<TrackThumbCallback> callbacks;
        bool rawBytesMode = false;
        bool accountAvatarMode = false;
        int targetTier = 0;
        bool highPriority = false;
        std::vector<RawArtworkWaiter> rawCallbacks;
    };
    std::vector<PendingTrackThumb> pendingTrackThumbs;
    std::unordered_map<std::string, std::vector<TrackThumbCallback>> activeTrackThumbCallbacks;
    std::unordered_map<std::string, std::shared_ptr<std::vector<RawArtworkWaiter>>> activeRawArtworkCallbacks;

    enum class ArtworkKind { Catalogue, Playback, TrackThumbnail, AccountAvatar };
    struct ArtworkPending {
        const void *key = nullptr;
        muzaiten::native::AliveToken owner;
        ArtworkKind kind = ArtworkKind::Catalogue;
        // Playback jobs carry their authority in the descriptor's live offer handle.
        std::optional<std::uint64_t> navigation;
        ExtensionCatalogue::Session session;
        ExtensionCatalogue::Artwork descriptor;
        std::string ticket;
        ExtensionArtwork::Reply done;
        std::shared_ptr<ExtensionArtwork::Permit> permit;
        std::shared_ptr<const ExtensionArtwork::Root> root;
        std::shared_ptr<muzaiten::native::NativeTimer> timer;
        bool worker = false;
        std::optional<ExtensionArtwork::Size> rendition;
        std::string cancellation;
        int targetSide = 0;
        int requestedTargetSide = 0;
        std::string mediaItem;
        std::string replyResolvedRef;
        bool replyProvisional = false;
        bool awaitingFetch = true;
        bool highPriority = false;
    };
    ExtensionHost *q;
    muzaiten::native::EventLoop *loop = nullptr;
    std::thread::id ownerThread;
    Paths paths;
    ExtensionReleaseStore releases;
    std::unique_ptr<ExtensionActivationCheckRunner> activationCheck;
    bool activationCheckIsRemote = false;
    std::unordered_map<std::string, std::function<void(bool, std::string)>> pendingLaunchCompletions;
    muzaiten::native::NativeTimer releaseTimer;
    bool releaseBusy = false;
    std::unordered_set<std::string> pendingChecks, pendingUpdates, incompatibleChecked;
    muzaiten::native::NativeTimer autoDispatch;
    Timing timing;
    SettingsStore &settings;
    ExtensionOutbox outbox;
    ExtensionSecrets secrets;
    std::uint64_t backendRevision = 0;
    ExtensionMediaResolver mediaResolver;
    std::map<std::string, Entry> entries;
    std::shared_ptr<const ServiceRoutingTable> routingTable = ServiceRoutingTable::empty();
    ServiceRoutingTable::ConnectionStorage connectionStorage = ServiceRoutingTable::ConnectionStorage::Loading;
    std::unordered_map<Async::RequestId, std::string> requests;
    std::unordered_map<const CatalogueOwner *, CatalogueNavigation> catalogue;
    struct ReadinessInvalidatedRoute {
        ExtensionCatalogue::Session session;
        std::uint64_t pageSerial = 0;
        std::uint64_t detailSerial = 0;
    };
    std::unordered_map<std::string, std::shared_ptr<CatalogueRoute>> catalogueRoutes;
    std::unordered_map<std::string, ReadinessInvalidatedRoute> readinessInvalidatedRoutes;
    std::unordered_map<Async::RequestId, ArtworkPending> artwork;
    muzaiten::domain::DomainCoordinator *catalogueOwner = nullptr;
    muzaiten::native::AliveToken catalogueOwnerAlive;
    ExtensionQueueBridge queueBridge;
    struct PublicCacheState {
        mutable std::mutex mutex;
        std::unordered_map<std::string, PublicExtensionMetadata> checkedByOwnerKey;
        std::unordered_map<std::string, PublicExtensionMetadata> cachedByOwnerKey;
        std::deque<std::string> cachedOrder;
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
    std::uint64_t nextNavigation = 0;
    Async::RequestId nextRequest = 0;
    std::string error;
    std::string settingsRoot;
    bool initialized = false, storageHealthy = false, backlogsLoaded = false, shuttingDown = false;
    bool shutdownStarting = false, shutdownDraining = false, refreshPending = false, outboxClosed = false, outboxClosing = false;
    bool correlationsDrained = true, shutdownStorageClean = true;
    std::map<std::string, std::string> approvedPaths;
    std::string startupStorageError, storageError, storageNotice;
    bool storageCheckRunning = false;
    int storageCheckFailures = 0;
    std::int64_t nextStorageCheckMs = 0;
    std::optional<std::int64_t> storageRecoveredMs;
    bool reportStorageStarted = false;
    bool checkingFingerprints = false;
    muzaiten::native::NativeTimer maintenance, shutdownTimer, wakeTimer;
    muzaiten::native::NativeTimer credentialRetry;
    struct CleanupItem {
        std::string extension;
        ExtensionConnectionRef connection;
        std::optional<ExtensionCredentialSlot> slot;
    };
    std::deque<CleanupItem> cleanupQueue;
    bool cleanupRunning = false, cleanupRequested = false;
    std::unordered_set<std::string> cleanupFailures;
    std::vector<std::function<void(bool)>> shutdownDone;
    std::int64_t shutdownDeadline = 0;
    std::int64_t shutdownDrainUntil = 0;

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
            if (hostAlive.alive()) abandonCatalogue(key, "canceled");
        };
    }
    static void clearCatalogueOwnerHook(CatalogueOwner *owner)
    {
        if (owner) owner->m_onDestroyed = {};
    }

    bool autoEnabled(const std::string &id) const;
    bool mediaBusy(const Entry &entry) const;
    bool hasForegroundMediaResolve(const std::string &extensionId) const;
    void beginForegroundMediaResolve(Entry &entry, Async::RequestId requestId);
    void endForegroundMediaResolve(Entry &entry, Async::RequestId requestId);
    void clearForegroundMediaResolves(Entry &entry);
    void registerForegroundResolveIdleWake(const std::string &extensionId, const void *tag,
                                           muzaiten::native::AliveToken alive, std::function<void()> callback);
    void resumePausedArtworkForExtension(const std::string &extensionId);
    void scheduleAutoUpdate();
    void dispatchAutoUpdate();
    bool hasLocalManifestOnDisk(const std::string &id) const;
    void resolveLaunchCompletion(const std::string &id, bool ok, const std::string &code);
    void finishLaunch(const std::string &id);
    void checkLaunch(const std::string &id, const muzaiten::native::Deadline &deadline);
    void keepUpdateRetryable();
    void rollbackRelease(const std::string &id, const std::string &code);
    bool pinReleaseApproval(const Entry &entry, const std::string &fingerprint);
    void resumeReleaseApprovals();
    void startReportStorage();
    void loadConnections();
    void scheduleCredentialCleanup();
    void nextCredentialCleanup();
    void failStartupStorage(const std::string &problem);
    void verifyApprovals();
    Entry *find(const std::string &id);
    std::shared_ptr<const ServiceRoutingTable> buildRoutingTable() const;
    void refreshServiceRouting(bool notify);
    Entry &getOrRecordMissing(const std::string &id);
    static const ExtensionStoredConnection *currentConnection(const Entry &entry);
    static bool live(const Entry &entry, std::uint64_t generation);
    bool signInSlotAvailable() const;
    bool signInAvailable(const Entry &entry) const;
    static void invalidateSignIn(Entry &entry, bool deliver = true);
    ExtensionAuth *ownedSignIn(const std::string &id, const std::string &owner);
    static void invalidateSecretBinding(Entry &entry);
    std::int64_t monotonicNow() const;
    static void clearLibraryCursors(Entry &entry);
    void failPendingScoped(Entry &entry, const std::string &code, const std::string &message);
    void failIdleMediaRequests(Entry &entry, const std::string &code, const std::string &message);
    void replaceProcess(Entry &entry, const std::string &failMessage);
    muzaiten::native::Json effectiveSettingsFor(const Entry &entry) const;
    bool restartRequiredFor(const Entry &entry, const muzaiten::native::Json &effective) const;
    void flushPendingScoped(Entry &entry);
    static bool reportable(const Entry *entry);
    bool canAdmitReportablePlayback(const std::string &extensionId, std::string *errorOut = nullptr) const;
    void appendReport(const PlaybackSessionEvent &event, MediaResolver::AdmissionDone done);
    void dispatchNextReportAppend(const std::string &id);
    void recoverStorageHealth();
    void checkStorage();
    std::int64_t storageRetryDelayMs(int failures) const;
    bool registerLease(const MediaLease &lease);
    std::optional<std::uint64_t> beginRead(const PlayableSource &source, bool speculative);
    void endRead(const std::string &extensionId, std::uint64_t reservation);
    void sendLeaseRelease(Entry &entry, const MediaLease &lease);
    void releaseLease(const MediaLease &lease);
    Async::RequestId checkLease(const MediaLease &lease, MediaResolver::CheckDone done);
    void invalidateLeases(Entry &entry, const std::string &leaseId, const std::string &reason,
                          const std::string &connectionId = {});
    static void resetDelivery(Entry &entry);
    static void retireReportGroup(Entry &entry, const ExtensionReportGroup &group, bool retry);
    void clearBinding(Entry &entry, const std::string &leaseReason = "connection_replaced");
    void invalidateBinding(Entry &entry, const std::string &leaseReason = "connection_replaced");
    bool currentSecretBinding(const Entry &entry, std::uint64_t generation, const ExtensionConnectionRef &ref) const;
    void recordCredentials(const ExtensionStoredConnection &row, const std::vector<std::string> &names,
                           ExtensionSecretBackend backend, std::function<void(bool)> done);
    void requestSecret(Entry &entry, std::uint64_t generation, ExtensionSecrets::Operation operation,
                       const muzaiten::native::Json &params, const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                       ExtensionProcess::IncomingReply reply);
    bool libraryRequestBinding(const Entry &entry, std::uint64_t generation, const muzaiten::native::Json &params,
                               const std::string &capability, std::optional<ExtensionConnectionRef> &scopedOut,
                               std::string &errorOut) const;
    void clearCheckedProvenance(Entry &entry);
    PublicMetadataCacheLookup makePublicCacheLookup(std::shared_ptr<const ServiceRoutingTable> routing) const;
    void requestLibraryRead(Entry &entry, std::uint64_t generation, const muzaiten::native::Json &params,
                            const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                            ExtensionProcess::IncomingReply reply);
    void requestLibraryCommand(Entry &entry, std::uint64_t generation, const muzaiten::native::Json &params,
                               const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                               ExtensionProcess::IncomingReply reply);
    void requested(const std::string &id, std::uint64_t generation, const std::string &method, const muzaiten::native::Json &params,
                   const std::shared_ptr<ExtensionProcess::Incoming> &incoming, ExtensionProcess::IncomingReply reply);
    void notified(const std::string &id, std::uint64_t generation, const std::string &name, const muzaiten::native::Json &data);
    void updateActive(Entry &entry, int active);
    bool removeConnection(Entry &entry, const ExtensionConnectionRef &ref);
    std::int64_t wakeNow() const { return timing.wakeClock ? timing.wakeClock() : muzaiten::extension_host_detail::now(); }
    std::int64_t wakeAt(const Entry &entry) const;
    void scheduleWakes();
    void serviceWakes();
    void consumeWake(Entry &entry);
    void storageFailure(const std::string &problem);
    void refresh();
    bool recordIncompatibility(Entry &entry, const ExtensionManifest &current);
    bool eligible(const Entry &entry);
    static std::string artworkClearKey(const std::string &id) { return "extensions/artwork-clear/" + id; }
    bool dispatchArtworkClear(Entry &entry);
    bool start(Entry &entry, std::optional<ExtensionConnectionRef> reopenOnly = {});
    Async::RequestId requestTrackAction(const std::string &id, const std::string &method, muzaiten::native::Json params,
                                        const std::string &accountPin, std::function<void(Async::Result<muzaiten::native::Json>)> done,
                                        bool requireAccountPin = false);
    Async::RequestId request(const std::string &id, const std::string &method, const muzaiten::native::Json &params,
                             std::function<void(Async::Result<muzaiten::native::Json>)> done, std::uint64_t timingAttempt = 0,
                             Async::RequestId deferredId = 0);
    void cancel(Async::RequestId requestId);
    static std::optional<ExtensionReadiness> explicitCapabilityReadiness(const Entry &entry, const std::string &capability);
    static std::string serviceReadiness(const Entry &entry, const std::string &capability);
    std::string serviceAdmission(const Entry *entry, const ExtensionConnectionRef &connection, const std::string &capability);
    static Async::Result<ExtensionCatalogue::Result> catalogueFailure(Async::RequestId id, std::string code);
    void postCatalogueFailure(muzaiten::native::AliveToken owner, Async::RequestId id, std::string code, ExtensionCatalogue::Reply done);
    void abandonCatalogue(const CatalogueOwner *owner, const std::string &code, bool cancelWire = true);
    void clearReadinessInvalidatedRoutes(const std::string &extensionId);
    bool sameCatalogueActionContext(const std::string &routeId, const ExtensionCatalogue::Session &session,
                                    std::uint64_t serial, bool detail) const;
    void invalidateCatalogue(const Entry &entry, const std::string &code, bool cancelWire = true,
                             bool preserveReadinessContext = false);
    void serviceReadinessChanged(Entry &entry, const std::string &capability);
    void sendCatalogue(Entry &entry, CatalogueNavigation &navigation, muzaiten::native::Json params);
    void deliverCatalogue(const CatalogueOwner *owner, std::uint64_t generation, Async::RequestId request);
    Async::RequestId requestCatalogue(CatalogueOwner &owner, const std::string &id, const ExtensionConnectionRef &connection,
                                      ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done);
    void closeCatalogueRoute(const std::string &key);
    void failCatalogueRoute(const std::string &key, std::uint64_t serial, const std::string &code);
    static std::optional<std::string> catalogueReadiness(const Entry &entry);
    void advanceCatalogueRoute(const std::string &key);
    void openCatalogueRoute(const std::string &key, std::uint64_t serial, std::string extension, std::string destination,
                            std::optional<ExtensionCatalogue::Session> session = {},
                            std::optional<ExtensionCatalogue::Detail> detail = {});
    void queryCatalogueRoute(const std::string &key, std::uint64_t serial, ExtensionCatalogue::Query query,
                             const std::string &accountPin);
    void sendCatalogueRoute(const std::string &key, CatalogueRoute &route, std::uint64_t serial, ExtensionCatalogue::Query query);
    void closeCatalogueDetail(CatalogueRoute &route);
    std::expected<const ExtensionCatalogue::Item *, ExtensionCatalogue::ObservationError>
    selectedCatalogueItem(const CatalogueRoute &route, const ExtensionCatalogue::ObservationSelection &selection);
    const ExtensionCatalogue::Artwork *routeArtwork(CatalogueRoute &route, const ExtensionArtwork::RouteRequest &request);
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request);
    std::string artworkSessionAdmission(const ExtensionCatalogue::Session &session);
    std::optional<PlaybackArtwork> checkedPlaybackArtwork();
    static std::vector<std::uint8_t> scaleRgbaSquare(const std::vector<std::uint8_t> &src, int srcSide, int dstSide);
    bool matchesPlaybackCover(const std::string &extId, const std::string &connId, const std::string &artRef) const;
    void deliverSinglePlaybackThumb(const PlaybackArtwork &cover, ExtensionArtwork::Size size,
                                    const std::string &sha256Hex, std::vector<TrackThumbCallback> callbacks);
    void deliverPlaybackThumbWaiters(const PlaybackArtwork &cover);
    void failPlaybackThumbWaiters(const std::string &code);
    void refreshPlaybackArtwork();
    bool ownsPlaybackArtwork(const std::string &handle);
    void requestPlaybackArtwork(const std::string &handle, std::optional<ExtensionArtwork::CachedRendition> cached);
    void postArtworkFailure(muzaiten::native::AliveToken owner, Async::RequestId request,
                            std::string code, ExtensionArtwork::Reply done);
    void abandonArtwork(Async::RequestId request, const std::string &code, bool cancelWire = true);
    void failTrackThumbJob(PendingTrackThumb &job, const std::string &code);
    void failPendingTrackThumbs(const std::string &extensionId);
    std::optional<ExtensionArtworkDescriptor> authorizedAccountAvatar(const Entry &entry, const std::string &artworkRef) const;
    void retireUnauthorizedAccountAvatars(const Entry &entry, const std::string &code = "stale_connection");
    void pumpPendingTrackThumbnails();
    void releaseArtworkSlot(std::unordered_map<Async::RequestId, ArtworkPending>::iterator it);
    void finishArtworkFailure(std::unordered_map<Async::RequestId, ArtworkPending>::iterator it, std::string code);
    void abandonNavigationArtwork(const void *owner, const std::string &code, bool cancelWire = true);
    std::string artworkAdmission(const ArtworkPending &pending);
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
                it->second.worker = false;
                if (!it->second.done || !it->second.cancellation.empty()) {
                    if (it->second.done) finishArtworkFailure(it, it->second.cancellation);
                    else releaseArtworkSlot(it);
                    if (shuttingDown) checkShutdown();
                    return;
                }
                auto code = artworkAdmission(it->second);
                if (!code.empty()) abandonArtwork(request, code);
                else done(request, it->second, std::move(result));
            });
    }
    void artworkWireRequest(Async::RequestId request, const ArtworkPending &pending, const std::string &method,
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
                      ArtworkKind kind, std::optional<std::uint64_t> navigation,
                      const ExtensionCatalogue::Session &session, const ExtensionCatalogue::Artwork &descriptor,
                      ExtensionArtwork::Reply done, std::optional<ExtensionArtwork::Size> rendition,
                      int targetSide = 0, std::string mediaItem = {}, bool highPriority = false);
    static std::string reportReason(const Entry &entry, const ExtensionReportGroup &group);
    static bool reportWork(const Entry &entry);
    static bool canRetryReport(const Entry &entry, const ExtensionReportGroup &group);
    static std::string reportTarget(const Entry &entry, const ExtensionReportGroup &group);
    static muzaiten::native::Json reportGroups(const Entry &entry);
    void deliver(const std::string &id);
    void acknowledge(const std::string &id, std::uint64_t generation, std::int64_t seq);
    void writeAck(const std::string &id, std::uint64_t generation);
    bool needsMaintenance() const;
    void syncMaintenanceTimer();
    void tick();
    void finishShutdown(bool clean);
    void beginShutdownStop();
    void checkShutdown();
    muzaiten::native::AliveGuard alive;
};
