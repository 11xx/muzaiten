#pragma once

#include "domain/DomainCommands.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionLibrary.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionTypes.h"
#include "extensions/ServiceRouting.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ExtensionSignIn { struct View; class Launch; }

class SettingsStore;
class AppCore;
class RuntimeHost;
class ExtensionProcess;
namespace muzaiten::domain { class DomainCoordinator; }
namespace AppPaths { struct Profile; }
class MediaResolver;
class PlayerCore;
struct PlaybackSessionEvent;

// All methods and callbacks run on the owning runtime thread.
class ExtensionHost final {
    class Impl;
public:
    class CatalogueOwner final {
    public:
        CatalogueOwner() = default;
        ~CatalogueOwner()
        {
            m_alive.invalidate();
            if (m_onDestroyed) {
                auto cb = std::move(m_onDestroyed);
                cb();
            }
        }
        CatalogueOwner(const CatalogueOwner &) = delete;
        CatalogueOwner &operator=(const CatalogueOwner &) = delete;

        [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    private:
        friend class ExtensionHost;
        friend class ExtensionHost::Impl;
        muzaiten::native::AliveGuard m_alive;
        std::function<void()> m_onDestroyed;
    };
    struct Paths {
        std::vector<std::string> manifestDirs;
        std::string dataRoot, stateRoot, cacheRoot, outboxPath;
        std::string profileRoot, configRoot;
        std::string managedRoot = {};
    };
    struct Timing {
        int maintenanceMs = 1000;
        int idleMs = 600000;
        int activeWorkMs = 300000;
        std::function<std::int64_t()> wakeClock;
        std::function<std::int64_t()> monotonicClock;
        int credentialRetryMs = 60000;
        int activationCheckTimeoutOverrideMs = 0;
        int launchProbationMs = 10000;
    };
    struct ExtensionSettingsSnapshot {
        std::string extensionId;
        std::vector<ExtensionSettingDefinition> settings;
        muzaiten::native::Json values = muzaiten::native::Json::object();
        bool restartRequired = false;
    };
    struct ExtensionSettingsResult {
        bool ok = false;
        std::string errorCode;
        std::string errorMessage;
        ExtensionSettingsSnapshot snapshot;
    };
    static Paths defaultPaths(const AppPaths::Profile &profile);
    ExtensionHost(Paths paths, SettingsStore &settings, muzaiten::native::EventLoop *loop = nullptr);
    ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, muzaiten::native::EventLoop *loop = nullptr);
    ~ExtensionHost();

    ExtensionHost(const ExtensionHost &) = delete;
    ExtensionHost &operator=(const ExtensionHost &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept;
    std::vector<ExtensionStatus> extensions() const;
    bool needsCompatibilityReleaseCheck(const std::string &id, bool remoteChecksEnabled) const;
    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const;
    bool setServiceRoute(const std::string &service, const std::string &extensionId);
    ExtensionSettingsResult extensionSettings(const std::string &id) const;
    ExtensionSettingsResult setExtensionSettings(const std::string &id, const muzaiten::native::Json &values);
    ExtensionSettingsResult resetExtensionSettings(const std::string &id);
    bool setEnabled(const std::string &id, bool enabled, bool acknowledgeBacklog = false,
                    const std::vector<std::string> &optionalGrants = {});
    void approveUpdate(const std::string &id, const std::vector<std::string> &optionalGrants,
                       std::function<void(bool, std::string)> done);
    Async::RequestId listAccounts(const std::string &id,
                                  std::function<void(Async::Result<std::vector<ExtensionAccountEntry>>)> done);
    Async::RequestId switchAccount(const std::string &id, const std::string &accountId,
                                   const std::string &label, const std::string &handle,
                                   std::function<void(Async::Result<muzaiten::native::Json>)> done);
    bool onlineReleaseChecks() const;
    bool setOnlineReleaseChecks(bool enabled);
    muzaiten::native::Json setAutoUpdate(const std::string &id, bool enabled);
    void releaseCommand(const std::string &operation, muzaiten::native::Json args,
                        std::function<void(muzaiten::native::Json)> done);
    std::string lastError() const;
    ExtensionSecretStatus secretStatus() const;
    bool selectSecretBackend(ExtensionSecretBackend backend);
    ExtensionSecrets::VaultState secretVaultState() const;
    bool secretVaultExists() const;
    void openSecretVault(bool create, ExtensionSecrets::Value passphrase);
    void lockSecretVault();
    void transferSecrets(const std::string &id, const ExtensionConnectionRef &connection,
                         ExtensionSecretBackend source, ExtensionSecretBackend destination,
                         bool removeVaultSource, std::shared_ptr<std::atomic_bool> cancelPermit,
                         ExtensionSecrets::TransferReply reply);
    bool beginSignIn(const std::string &id, const ExtensionConnectionRef &connection, const std::string &owner);
    ExtensionSignIn::View signInView(const std::string &id, const std::string &owner) const;
    void cancelSignIn(const std::string &id, const std::string &owner);
    void answerSignIn(const std::string &id, const std::string &owner, const std::string &ticket, const std::string &value);
    std::shared_ptr<ExtensionSignIn::Launch> prepareSignInLaunch(const std::string &id, const std::string &owner, const std::string &ticket);
    void signInLaunched(const std::string &id, const std::string &owner, const std::string &ticket, bool opened);
    Async::RequestId invokeAction(const std::string &id, const std::string &action, const muzaiten::native::Json &input,
                                  std::function<void(Async::Result<ActionResult>)> done);
    Async::RequestId listExtensionPlaylists(const std::string &id, const std::string &cursor,
                                            std::function<void(Async::Result<ExtensionPlaylistList>)> done,
                                            const std::string &accountPin = {});
    Async::RequestId readExtensionPlaylist(const std::string &id, const std::string &playlistId, const std::string &cursor,
                                           std::function<void(Async::Result<ExtensionPlaylistDetail>)> done,
                                           const std::string &accountPin = {});
    Async::RequestId applyExtensionPlaylistDiff(const std::string &id, const std::string &playlistId,
                                                const std::string &expectedRevision,
                                                const std::vector<ExtensionPlaylistDiffOp> &ops,
                                                std::function<void(Async::Result<ExtensionPlaylistApplyResult>)> done,
                                                const std::string &accountPin = {}, bool confirmedReadd = false);
    Async::RequestId sendTrackFeedback(const std::string &id, const std::string &item, const std::string &feedback,
                                       std::function<void(Async::Result<ExtensionTrackFeedbackResult>)> done,
                                       const std::string &connectionId = {});
    bool canSendTrackFeedback(const std::string &extensionId) const;
    bool extensionUsesConnections(const std::string &extensionId) const;
    std::string activeConnectionId(const std::string &extensionId) const;
    ExtensionRadioSeed radioSeedFromTrack(const std::string &extensionId, const Track &seedTrack,
                                          const std::string &accountPin = {}) const;
    Track::PersistedDisplayFields sharedExtensionDisplay(const Track &track) const;
    PublicMetadataCacheLookup publicMetadataCacheLookup() const;
    void notePublicTrackMetadata(const std::string &ownerCacheKey, const std::string &title, std::int64_t durationMs);
    Async::RequestId startExtensionRadio(const std::string &id, const ExtensionRadioSeed &seed, const std::string &chip,
                                         std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                         const std::string &accountPin = {});
    Async::RequestId nextExtensionRadio(const std::string &id, const std::string &sessionId, const std::string &cursor,
                                        std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                        const std::string &accountPin = {});
    Async::RequestId tuneExtensionRadio(const std::string &id, const std::string &sessionId, const std::string &chip,
                                        std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                        const std::string &accountPin = {});
    // Each runtime-thread owner has one navigation. A fresh query replaces it.
    Async::RequestId requestCatalogue(CatalogueOwner &owner, const std::string &id, const ExtensionConnectionRef &connection,
                                      ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done);
    // Use a descriptor issued to this owner's current catalogue result.
    Async::RequestId requestArtwork(CatalogueOwner &owner, const ExtensionCatalogue::Session &session,
                                    const ExtensionCatalogue::Artwork &artwork, ExtensionArtwork::Reply done);
    // Deterministic disk cache key for an extension track thumbnail when sha256 is known.
    std::optional<ExtensionArtwork::CacheKey> trackThumbnailCacheKey(
        const std::string &extensionId, const std::string &connectionId,
        const std::string &artworkRef, const std::string &sha256Hex,
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Header) const;
    // Lightweight sandboxed thumbnail fetch for queued/displayed extension tracks (returns RGBA8888 bytes, side px, and optional cache admission key).
    Async::RequestId requestTrackThumbnail(
        const std::string &extensionId, const std::string &connectionId,
        const std::string &artworkRef,
        std::function<void(std::vector<std::uint8_t>, int, std::optional<ExtensionArtwork::CacheKey>)> done,
        const std::string &sha256Hex = {},
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Header);
    // Size-aware thumbnail fetch that also reports the failure error code when empty.
    Async::RequestId requestTrackThumbnailDetailed(
        const std::string &extensionId, const std::string &connectionId,
        const std::string &artworkRef,
        std::function<void(std::vector<std::uint8_t>, int, std::optional<ExtensionArtwork::CacheKey>, std::string)> done,
        const std::string &sha256Hex = {},
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Header);
    // Fetches raw verified original image bytes + sha256 for ingestion into ArtworkStore.
    Async::RequestId requestTrackArtworkBytes(
        const std::string &extensionId, const std::string &connectionId,
        const std::string &artworkRef,
        std::function<void(ExtensionArtwork::VerifiedBytes, std::string)> done,
        const std::string &sha256Hex = {},
        int targetTier = 256,
        bool highPriority = false,
        const std::string &mediaItem = {});
    // Read-only check of whether extension artwork fetching can be dispatched for (extensionId, connectionId).
    bool canFetchTrackArtwork(const std::string &extensionId, const std::string &connectionId) const;
    // Current active account avatar descriptor for an extension's live binding, if any.
    std::optional<ExtensionArtworkDescriptor> activeAccountAvatar(const std::string &extensionId) const;
    // Connection-scoped account avatar authorization and verified byte fetch for ArtworkStore ingestion.
    bool canFetchAccountAvatar(const std::string &extensionId, const std::string &connectionId, const std::string &artworkRef) const;
    Async::RequestId requestAccountAvatarBytes(
        const std::string &extensionId, const std::string &connectionId,
        const std::string &artworkRef,
        std::function<void(ExtensionArtwork::VerifiedBytes, std::string)> done,
        const std::string &sha256Hex = {},
        int targetTier = 128,
        bool highPriority = false);
    // Idle helpers accept the request on their next normal launch.
    struct ArtworkClearRequests {
        int sent = 0;
        int deferred = 0;
        int unavailable = 0;
    };
    ArtworkClearRequests clearArtworkBlobCaches();
    // Cancels a queued not-yet-started raw track artwork request by RequestId,
    // invoking its callback with errorCode = "superseded". Never interrupts an
    // already-started fetch. Returns true if found and canceled before starting.
    bool cancelQueuedTrackArtworkBytes(Async::RequestId requestId);
    void closeCatalogue(CatalogueOwner &owner);
    void openCatalogueRoute(std::string route, std::uint64_t serial, std::string extension, std::string destination);
    void openCatalogueDetailRoute(std::string route, std::uint64_t serial, const ExtensionCatalogue::Session &session,
                                  std::string destination, ExtensionCatalogue::Detail detail);
    std::optional<ExtensionCatalogue::Session> readyTrackSession(const Track &track, const std::string &capability) const;
    bool canStartTrackRadio(const Track &track) const;
    std::string declaredEntityDestination(const ExtensionCatalogue::Session &session,
                                          const ExtensionCatalogue::Detail &detail) const;
    void queryCatalogueRoute(std::string route, std::uint64_t serial, ExtensionCatalogue::Query query,
                             const std::string &accountPin = {});
    [[nodiscard]] ExtensionCatalogue::PrepareObservation
    prepareCatalogueObservation(const ExtensionCatalogue::ObservationSelection &selection);
    [[nodiscard]] std::expected<muzaiten::domain::AdmitObservation, std::string>
    prepareExtensionTrackObservation(const Track &track) const;
    void admitCatalogue(ExtensionCatalogue::AdmissionRequest request, ExtensionCatalogue::AdmissionReply reply);
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request);
    ExtensionArtwork::PlaybackOffer playbackArtwork() const;
    void requestPlaybackArtwork(std::string handle, std::optional<ExtensionArtwork::CachedRendition> cached);
    std::optional<ExtensionCatalogue::CheckedAction> checkedCatalogueAction(const ExtensionCatalogue::ActionSelection &selection);
    void invokeCatalogueAction(ExtensionCatalogue::ActionSelection selection, muzaiten::native::Json input,
                               ExtensionCatalogue::ActionReply reply);
    std::optional<std::vector<ExtensionCatalogue::Item>> resolveDirectCatalogueItems(const ExtensionCatalogue::DirectActionSelection &selection);
    void invokeDirectCatalogueAction(ExtensionCatalogue::DirectActionSelection selection,
                                     ExtensionCatalogue::ActionReply reply);
    void closeCatalogueDetail(std::string route);
    void closeCatalogueRoute(std::string route);
    bool hasCatalogueRoute(std::string route) const;
    ExtensionCatalogue::Cursor forkCatalogueCursor(CatalogueOwner &newOwner, std::string fromRoute, bool detail,
                                                   ExtensionCatalogue::Cursor cursor);
    ExtensionCatalogue::Cursor seedDetailContinuationCursor(CatalogueOwner &newOwner,
                                                            const ExtensionCatalogue::Session &session,
                                                            const ExtensionCatalogue::Reference &detailRef,
                                                            ExtensionCatalogue::SubjectKind detailKind,
                                                            int limit, const std::string &wireCursor,
                                                            const muzaiten::native::Json &outcome = muzaiten::native::Json::object());
    void cancel(Async::RequestId request);
    bool hasForegroundMediaResolve(const std::string &extensionId) const;
    void registerForegroundResolveIdleWake(const std::string &extensionId, const void *tag,
                                           muzaiten::native::AliveToken alive, std::function<void()> callback);
    MediaResolver &resolver();
    bool isStorageHealthy() const;
    bool canAdmitReportablePlayback(const std::string &extensionId, std::string *errorOut = nullptr) const;
    void recordSessionEvent(const PlaybackSessionEvent &event);
    void correlateSessionListen(const std::string &extensionId, const std::string &sessionId,
                                const std::string &listenId, const std::string &recordingId,
                                const std::string &occurrenceId, const std::string &connectionId,
                                std::function<void(bool, std::string)> done = {});
    void setQueueBridge(ExtensionQueueBridge bridge);
    void bindCatalogueOwner(muzaiten::domain::DomainCoordinator &owner);
    using CorrelationDrain = std::function<void(std::function<void(bool)>)>;
    void shutdown(std::chrono::milliseconds budget, std::function<void(bool)> done,
                  CorrelationDrain drainCorrelations = {});
    bool maintenanceTimerActiveForTest() const;
    ExtensionProcess *processForTest(const std::string &id) const;
    void manageReports(const muzaiten::native::Json &args, std::function<void(muzaiten::native::Json)> done);
    muzaiten::native::Json handleIpc(const std::string &command, const muzaiten::native::Json &args);

    muzaiten::native::Signal<> extensionsChanged;
    muzaiten::native::Signal<std::string> extensionSettingsChanged;
    muzaiten::native::Signal<std::shared_ptr<const ServiceRoutingTable>> serviceRoutingChanged;
    muzaiten::native::Signal<ExtensionCatalogue::Update> catalogueUpdated;
    muzaiten::native::Signal<ExtensionArtwork::RouteImage> catalogueArtworkUpdated;
    muzaiten::native::Signal<> playbackArtworkChanged;
    muzaiten::native::Signal<ExtensionArtwork::PlaybackImage> playbackArtworkReady;
    muzaiten::native::Signal<std::string, std::string, std::string> trackThumbnailVerified;
    muzaiten::native::Signal<std::string, bool> foregroundMediaResolveChanged;
    muzaiten::native::Signal<> secretVaultChanged;
    muzaiten::native::Signal<std::string> signInChanged;
    muzaiten::native::Signal<std::string, int> notice;
    // IPC invokes use this signal. The runtime applies queue-only semantics.
    muzaiten::native::Signal<ActionResult> actionReady;

private:
    friend class AppCore;
    friend class RuntimeHost;
    friend class LegacyDeliveryAuthority;
    friend class StartupStallRegressionTest;
    enum class ApprovalStart { Immediate, AfterRecovery };
    ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, muzaiten::native::EventLoop *loop, ApprovalStart start);
    std::vector<ExtensionStatus> extensionStatuses(const std::string &filter, bool inspectFiles) const;
    bool setEnabledForFingerprint(const std::string &id, bool enabled, bool acknowledgeBacklog,
                                  const std::vector<std::string> &grants, const std::string &updateFingerprint,
                                  bool deferStart = false);
    void approveUpdateInternal(const std::string &id, const std::vector<std::string> &optionalGrants,
                               bool deferStart, std::function<void(bool, std::string)> done);
    void startReportStorage();
    void beginApprovalChecks();
    ExtensionSecrets &nativeSecrets();
    void bindPlaybackArtwork(PlayerCore &player);
    std::unique_ptr<Impl> d;
};
