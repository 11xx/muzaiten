#pragma once

#include "domain/DomainCommands.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionLibrary.h"
#include "extensions/ExtensionSecrets.h"
#include <atomic>

#include "extensions/ExtensionTypes.h"
#include "extensions/ServiceRouting.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include <chrono>
#include <functional>
#include <memory>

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
        QStringList manifestDirs;
        QString dataRoot, stateRoot, cacheRoot, outboxPath;
        QString profileRoot, configRoot;
        QString managedRoot = {};
    };
    struct Timing {
        int maintenanceMs = 1000;
        int idleMs = 600000;
        int activeWorkMs = 300000;
        std::function<qint64()> wakeClock;
        std::function<qint64()> monotonicClock;
        int credentialRetryMs = 60000;
        int activationCheckTimeoutOverrideMs = 0;
        int launchProbationMs = 10000;
    };
    struct ExtensionSettingsSnapshot {
        QString extensionId;
        QVector<ExtensionSettingDefinition> settings;
        muzaiten::native::Json values = muzaiten::native::Json::object();
        bool restartRequired = false;
    };
    struct ExtensionSettingsResult {
        bool ok = false;
        QString errorCode;
        QString errorMessage;
        ExtensionSettingsSnapshot snapshot;
    };
    static Paths defaultPaths(const AppPaths::Profile &profile);
    ExtensionHost(Paths paths, SettingsStore &settings, muzaiten::native::EventLoop *loop = nullptr);
    ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, muzaiten::native::EventLoop *loop = nullptr);
    ~ExtensionHost();

    ExtensionHost(const ExtensionHost &) = delete;
    ExtensionHost &operator=(const ExtensionHost &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept;
    QVector<ExtensionStatus> extensions() const;
    bool needsCompatibilityReleaseCheck(const QString &id, bool remoteChecksEnabled) const;
    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const;
    bool setServiceRoute(const QString &service, const QString &extensionId);
    ExtensionSettingsResult extensionSettings(const QString &id) const;
    ExtensionSettingsResult setExtensionSettings(const QString &id, const muzaiten::native::Json &values);
    ExtensionSettingsResult resetExtensionSettings(const QString &id);
    bool setEnabled(const QString &id, bool enabled, bool acknowledgeBacklog = false,
                    const QStringList &optionalGrants = {});
    void approveUpdate(const QString &id, const QStringList &optionalGrants,
                       std::function<void(bool, QString)> done);
    Async::RequestId listAccounts(const QString &id,
                                  std::function<void(Async::Result<QVector<ExtensionAccountEntry>>)> done);
    Async::RequestId switchAccount(const QString &id, const QString &accountId,
                                   const QString &label, const QString &handle,
                                   std::function<void(Async::Result<muzaiten::native::Json>)> done);
    bool onlineReleaseChecks() const;
    bool setOnlineReleaseChecks(bool enabled);
    muzaiten::native::Json setAutoUpdate(const QString &id, bool enabled);
    void releaseCommand(const QString &operation, muzaiten::native::Json args, std::function<void(muzaiten::native::Json)> done);
    QString lastError() const;
    ExtensionSecretStatus secretStatus() const;
    bool selectSecretBackend(ExtensionSecretBackend backend);
    ExtensionSecrets::VaultState secretVaultState() const;
    bool secretVaultExists() const;
    void openSecretVault(bool create, ExtensionSecrets::Value passphrase);
    void lockSecretVault();
    void transferSecrets(const QString &id, const ExtensionConnectionRef &connection,
                         ExtensionSecretBackend source, ExtensionSecretBackend destination,
                         bool removeVaultSource, std::shared_ptr<std::atomic_bool> cancelPermit,
                         ExtensionSecrets::TransferReply reply);
    bool beginSignIn(const QString &id, const ExtensionConnectionRef &connection, const QString &owner);
    ExtensionSignIn::View signInView(const QString &id, const QString &owner) const;
    void cancelSignIn(const QString &id, const QString &owner);
    void answerSignIn(const QString &id, const QString &owner, const QString &ticket, const QString &value);
    std::shared_ptr<ExtensionSignIn::Launch> prepareSignInLaunch(const QString &id, const QString &owner, const QString &ticket);
    void signInLaunched(const QString &id, const QString &owner, const QString &ticket, bool opened);
    Async::RequestId invokeAction(const QString &id, const QString &action, const muzaiten::native::Json &input,
                                  std::function<void(Async::Result<ActionResult>)> done);
    Async::RequestId listExtensionPlaylists(const QString &id, const QString &cursor,
                                            std::function<void(Async::Result<ExtensionPlaylistList>)> done,
                                            const QString &accountPin = {});
    Async::RequestId readExtensionPlaylist(const QString &id, const QString &playlistId, const QString &cursor,
                                           std::function<void(Async::Result<ExtensionPlaylistDetail>)> done,
                                           const QString &accountPin = {});
    Async::RequestId applyExtensionPlaylistDiff(const QString &id, const QString &playlistId,
                                                const QString &expectedRevision,
                                                const QVector<ExtensionPlaylistDiffOp> &ops,
                                                std::function<void(Async::Result<ExtensionPlaylistApplyResult>)> done,
                                                const QString &accountPin = {}, bool confirmedReadd = false);
    Async::RequestId sendTrackFeedback(const QString &id, const QString &item, const QString &feedback,
                                       std::function<void(Async::Result<ExtensionTrackFeedbackResult>)> done,
                                       const QString &connectionId = {});
    bool canSendTrackFeedback(const QString &extensionId) const;
    bool extensionUsesConnections(const QString &extensionId) const;
    QString activeConnectionId(const QString &extensionId) const;
    ExtensionRadioSeed radioSeedFromTrack(const QString &extensionId, const Track &seedTrack,
                                          const QString &accountPin = {}) const;
    Track::PersistedDisplayFields sharedExtensionDisplay(const Track &track) const;
    PublicMetadataCacheLookup publicMetadataCacheLookup() const;
    void notePublicTrackMetadata(const QString &ownerCacheKey, const QString &title, qint64 durationMs);
    Async::RequestId startExtensionRadio(const QString &id, const ExtensionRadioSeed &seed, const QString &chip,
                                         std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                         const QString &accountPin = {});
    Async::RequestId nextExtensionRadio(const QString &id, const QString &sessionId, const QString &cursor,
                                        std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                        const QString &accountPin = {});
    Async::RequestId tuneExtensionRadio(const QString &id, const QString &sessionId, const QString &chip,
                                        std::function<void(Async::Result<ExtensionRadioPage>)> done,
                                        const QString &accountPin = {});
    // Each runtime-thread owner has one navigation. A fresh query replaces it.
    Async::RequestId requestCatalogue(CatalogueOwner &owner, const QString &id, const ExtensionConnectionRef &connection,
                                      ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done);
    // Use a descriptor issued to this owner's current catalogue result.
    Async::RequestId requestArtwork(CatalogueOwner &owner, const ExtensionCatalogue::Session &session,
                                    const ExtensionCatalogue::Artwork &artwork, ExtensionArtwork::Reply done);
    // Deterministic disk cache key for an extension track thumbnail when sha256 is known.
    std::optional<ExtensionArtwork::CacheKey> trackThumbnailCacheKey(
        const QString &extensionId, const QString &connectionId,
        const QString &artworkRef, const QString &sha256Hex,
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Header) const;
    // Lightweight sandboxed thumbnail fetch for queued/displayed extension tracks (returns RGBA8888 bytes, side px, and optional cache admission key).
    Async::RequestId requestTrackThumbnail(
        const QString &extensionId, const QString &connectionId,
        const QString &artworkRef,
        std::function<void(QByteArray, int, std::optional<ExtensionArtwork::CacheKey>)> done,
        const QString &sha256Hex = {},
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Header);
    // Size-aware thumbnail fetch that also reports the failure error code when empty.
    Async::RequestId requestTrackThumbnailDetailed(
        const QString &extensionId, const QString &connectionId,
        const QString &artworkRef,
        std::function<void(QByteArray, int, std::optional<ExtensionArtwork::CacheKey>, QString)> done,
        const QString &sha256Hex = {},
        ExtensionArtwork::Size size = ExtensionArtwork::Size::Header);
    // Fetches raw verified original image bytes + sha256 for ingestion into ArtworkStore.
    Async::RequestId requestTrackArtworkBytes(
        const QString &extensionId, const QString &connectionId,
        const QString &artworkRef,
        std::function<void(ExtensionArtwork::VerifiedBytes, QString)> done,
        const QString &sha256Hex = {},
        int targetTier = 256,
        bool highPriority = false,
        const QString &mediaItem = {});
    // Read-only check of whether extension artwork fetching can be dispatched for (extensionId, connectionId).
    bool canFetchTrackArtwork(const QString &extensionId, const QString &connectionId) const;
    // Current active account avatar descriptor for an extension's live binding, if any.
    std::optional<ExtensionArtworkDescriptor> activeAccountAvatar(const QString &extensionId) const;
    // Connection-scoped account avatar authorization and verified byte fetch for ArtworkStore ingestion.
    bool canFetchAccountAvatar(const QString &extensionId, const QString &connectionId, const QString &artworkRef) const;
    Async::RequestId requestAccountAvatarBytes(
        const QString &extensionId, const QString &connectionId,
        const QString &artworkRef,
        std::function<void(ExtensionArtwork::VerifiedBytes, QString)> done,
        const QString &sha256Hex = {},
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
    void openCatalogueRoute(QString route, quint64 serial, QString extension, QString destination);
    void openCatalogueDetailRoute(QString route, quint64 serial, const ExtensionCatalogue::Session &session,
                                  QString destination, ExtensionCatalogue::Detail detail);
    std::optional<ExtensionCatalogue::Session> readyTrackSession(const Track &track, const QString &capability) const;
    bool canStartTrackRadio(const Track &track) const;
    QString declaredEntityDestination(const ExtensionCatalogue::Session &session,
                                      const ExtensionCatalogue::Detail &detail) const;
    void queryCatalogueRoute(QString route, quint64 serial, ExtensionCatalogue::Query query,
                             const QString &accountPin = {});
    [[nodiscard]] ExtensionCatalogue::PrepareObservation
    prepareCatalogueObservation(const ExtensionCatalogue::ObservationSelection &selection);
    [[nodiscard]] std::expected<muzaiten::domain::AdmitObservation, QString>
    prepareExtensionTrackObservation(const Track &track) const;
    void admitCatalogue(ExtensionCatalogue::AdmissionRequest request, ExtensionCatalogue::AdmissionReply reply);
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request);
    ExtensionArtwork::PlaybackOffer playbackArtwork() const;
    void requestPlaybackArtwork(QString handle, std::optional<ExtensionArtwork::CachedRendition> cached);
    std::optional<ExtensionCatalogue::CheckedAction> checkedCatalogueAction(const ExtensionCatalogue::ActionSelection &selection);
    void invokeCatalogueAction(ExtensionCatalogue::ActionSelection selection, muzaiten::native::Json input,
                               ExtensionCatalogue::ActionReply reply);
    std::optional<QVector<ExtensionCatalogue::Item>> resolveDirectCatalogueItems(const ExtensionCatalogue::DirectActionSelection &selection);
    void invokeDirectCatalogueAction(ExtensionCatalogue::DirectActionSelection selection,
                                     ExtensionCatalogue::ActionReply reply);
    void closeCatalogueDetail(QString route);
    void closeCatalogueRoute(QString route);
    bool hasCatalogueRoute(QString route) const;
    ExtensionCatalogue::Cursor forkCatalogueCursor(CatalogueOwner &newOwner, QString fromRoute, bool detail,
                                                   ExtensionCatalogue::Cursor cursor);
    ExtensionCatalogue::Cursor seedDetailContinuationCursor(CatalogueOwner &newOwner,
                                                            const ExtensionCatalogue::Session &session,
                                                            const ExtensionCatalogue::Reference &detailRef,
                                                            ExtensionCatalogue::SubjectKind detailKind,
                                                            int limit, const QString &wireCursor,
                                                            const muzaiten::native::Json &outcome = muzaiten::native::Json::object());
    void cancel(Async::RequestId request);
    MediaResolver &resolver();
    bool isStorageHealthy() const;
    bool canAdmitReportablePlayback(const QString &extensionId, QString *errorOut = nullptr) const;
    void recordSessionEvent(const PlaybackSessionEvent &event);
    void correlateSessionListen(const QString &extensionId, const QString &sessionId,
                                const QString &listenId, const QString &recordingId,
                                const QString &occurrenceId, const QString &connectionId,
                                std::function<void(bool, QString)> done = {});
    void setQueueBridge(ExtensionQueueBridge bridge);
    void bindCatalogueOwner(muzaiten::domain::DomainCoordinator &owner);
    using CorrelationDrain = std::function<void(std::function<void(bool)>)>;
    void shutdown(std::chrono::milliseconds budget, std::function<void(bool)> done,
                  CorrelationDrain drainCorrelations = {});
    bool maintenanceTimerActiveForTest() const;
    ExtensionProcess *processForTest(const QString &id) const;
    void manageReports(const muzaiten::native::Json &args, std::function<void(muzaiten::native::Json)> done);
    muzaiten::native::Json handleIpc(const QString &command, const muzaiten::native::Json &args);

    muzaiten::native::Signal<> extensionsChanged;
    muzaiten::native::Signal<QString> extensionSettingsChanged;
    muzaiten::native::Signal<std::shared_ptr<const ServiceRoutingTable>> serviceRoutingChanged;
    muzaiten::native::Signal<ExtensionCatalogue::Update> catalogueUpdated;
    muzaiten::native::Signal<ExtensionArtwork::RouteImage> catalogueArtworkUpdated;
    muzaiten::native::Signal<> playbackArtworkChanged;
    muzaiten::native::Signal<ExtensionArtwork::PlaybackImage> playbackArtworkReady;
    muzaiten::native::Signal<QString, QString, QString> trackThumbnailVerified;
    muzaiten::native::Signal<> secretVaultChanged;
    muzaiten::native::Signal<QString> signInChanged;
    muzaiten::native::Signal<QString, int> notice;
    // IPC invokes use this signal. The runtime applies queue-only semantics.
    muzaiten::native::Signal<ActionResult> actionReady;

private:
    friend class AppCore;
    friend class RuntimeHost;
    friend class LegacyDeliveryAuthority;
    friend class StartupStallRegressionTest;
    enum class ApprovalStart { Immediate, AfterRecovery };
    ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, muzaiten::native::EventLoop *loop, ApprovalStart start);
    QVector<ExtensionStatus> extensionStatuses(const QString &filter, bool inspectFiles) const;
    bool setEnabledForFingerprint(const QString &id, bool enabled, bool acknowledgeBacklog,
                                  const QStringList &grants, const QByteArray &updateFingerprint,
                                  bool deferStart = false);
    void approveUpdateInternal(const QString &id, const QStringList &optionalGrants,
                               bool deferStart, std::function<void(bool, QString)> done);
    void startReportStorage();
    void beginApprovalChecks();
    ExtensionSecrets &nativeSecrets();
    void bindPlaybackArtwork(PlayerCore &player);
    std::unique_ptr<Impl> d;
};
