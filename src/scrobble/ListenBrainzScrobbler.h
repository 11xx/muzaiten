#pragma once

#include "app/StoreFile.h"

#include "core/Track.h"
#include "native/BackgroundHttpClient.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/JsonFwd.h"
#include "native/Signal.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// Uploads the shared local listen history (ListenHistoryStore) to one
// ListenBrainz-compatible destination and sends it rate-limited "playing now"
// updates. Listen detection itself lives in ListenTracker; this class only
// drains that destination's unsent backlog, oldest first, marking rows sent on
// acceptance so nothing is ever double-submitted.
//
// One instance per destination. Everything that can stall or fail is per
// instance (in-flight state, retry timer, backoff, failure count), so a
// destination that is rate limited, unreachable, or rejecting its token holds
// up only itself. Instances share a worker thread; they never share state.
class ListenBrainzScrobbler final {
public:
    // Internal ListenBrainz submission payload schema version reported in
    // additional_info.submission_client_version. Bump only when the submitted
    // payload structure changes rather than on application releases.
    static constexpr int kPayloadSchemaVersion = 1;

    explicit ListenBrainzScrobbler(muzaiten::native::EventLoop *loop = nullptr);
    ~ListenBrainzScrobbler();

    ListenBrainzScrobbler(const ListenBrainzScrobbler &) = delete;
    ListenBrainzScrobbler &operator=(const ListenBrainzScrobbler &) = delete;

    void post(muzaiten::native::EventLoop::Task fn);
    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    std::string destinationId() const { return m_destinationId; }

    void setSessionPermit(ScrobblePermit permit);
    void retireInFlight();
    void configureWithPermit(ScrobblePermit permit, const std::string &destinationId, const std::string &displayName,
                             const std::string &apiRoot, bool enabled, bool uploadAllowed, const std::string &token,
                             const StoreFile &history, const ScrobbleDeliveryPath &delivery = {},
                             bool preserveSameRouteInFlight = false, bool credentialPending = false);

    // Binds this scrobbler to one destination and its credentials.
    // uploadAllowed=false is the offline buffer: credentials stay configured
    // and history keeps accumulating, but nothing is sent (no listens, no
    // playing-now) until uploads are re-allowed.
    void configure(const std::string &destinationId, const std::string &displayName, const std::string &apiRoot,
                   bool enabled, bool uploadAllowed, const std::string &token, const StoreFile &history,
                   const ScrobbleDeliveryPath &delivery = {});
    void trackStarted(const Track &track);
    void resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing);
    // Hand a destination the track that is already playing. A destination that
    // was just enabled, added, or brought back online has never heard a
    // trackStarted for it, so without this it stays silent until the next
    // track. It announces the track only if it has not already announced that
    // same one, so repeatedly saving settings costs no requests.
    void adoptCurrentTrack(const Track &track, bool playing);
    void playbackStateChanged(bool playing);
    // Re-send a rate-limited "playing now" for the current track if it is still
    // playing. Used when uploads are re-enabled (leaving offline mode) so the
    // service reflects what is playing now without waiting for the next track.
    void resendNowPlaying();
    // Drain unsent history listens in batches, respecting service limits. Listens
    // the server refused take turns at growing intervals. Here all of them are
    // tried again when nothing else is waiting.
    void uploadBacklog();
    // Check a token against a server's validate-token endpoint and report the
    // username. Destination, URL, and token are all explicit so a single
    // instance can test a destination that is not configured yet, or a URL the
    // user has typed but not saved.
    void validateToken(const std::string &destinationId, std::uint64_t requestId, const std::string &apiRoot,
                       const std::string &token, ScrobblePermit permit = {});

    // Every signal names its destination: with several configured, an
    // unattributed failure tells the user nothing about which one to fix.
    muzaiten::native::Signal<std::string, std::string> submissionFailed;
    muzaiten::native::Signal<std::string, int, int, int> backlogProcessed;
    muzaiten::native::Signal<std::string, std::string> disabledAfterFailures;
    muzaiten::native::Signal<std::string, std::uint64_t, ScrobbleTestResult> tokenValidated;

private:
    void submitPendingTrackStartPlayingNow();
    void drainBacklog(bool retryRefused);
    void handleRefusedListens(const std::vector<std::string> &submittedIds, int status,
                              const ScrobbleQueueEpoch &epoch);
    enum class SubmissionKind {
        PlayingNow,
        Listen,
    };
    struct RouteKey {
        std::string destinationId;
        std::string apiRoot;
        std::string token;
        std::string historyPath;
        ScrobbleDeliveryPath deliveryPath;

        bool operator==(const RouteKey &other) const = default;
        bool isValid() const
        {
            return !destinationId.empty() && !apiRoot.empty() && !token.empty();
        }
        std::string digest() const;
    };
    struct CompletedListenOutcome {
        std::vector<std::string> submittedIds;
        int settledCount = 0;
        int status = 0;
        bool transportOk = true;
        int transportErrorCode = 0;
        bool hasRateLimitResetIn = false;
        std::int64_t rateLimitResetInSecs = 0;
    };
    struct InFlightListen {
        muzaiten::native::HttpClient::RequestId requestId = 0;
        ScrobblePermit permit;
        RouteKey route;
        ScrobbleQueueEpoch queueEpoch;
        std::vector<std::string> submittedIds;
        std::optional<CompletedListenOutcome> completed;
        bool ackPersisted = false;
        int ackRetryDelayMs = 50;
        bool ackFailureReported = false;
    };

    ScrobblePermit m_sessionPermit;
    std::shared_ptr<InFlightListen> m_inFlightListen;
    std::string m_historyPath;
    ScrobbleDeliveryPath m_deliveryPath;
    RouteKey currentRoute() const;
    bool matchesPausedRoute(const std::string &destinationId, const std::string &apiRoot,
                            const std::string &trimmedToken, const StoreFile &history,
                            const ScrobbleDeliveryPath &delivery) const;
    void applyConfiguration(ScrobblePermit permit, const std::string &destinationId, const std::string &displayName,
                            const std::string &apiRoot, bool enabled, bool uploadAllowed, const std::string &token,
                            const StoreFile &history, const ScrobbleDeliveryPath &delivery,
                            bool updatePermit, bool preserveSameRouteInFlight, bool credentialPending);
    void settleCompletedListen();
    PendingAckWriteResult persistPendingAck(const RouteKey &route, const ScrobbleQueueEpoch &queueEpoch,
                                            const CompletedListenOutcome &outcome);
    void retainUnpersistedAck(const std::shared_ptr<InFlightListen> &inFlight);
    // Tries a failed local write again, less often the longer it fails, and
    // reports it once.
    void scheduleAckRetry(InFlightListen &inFlight);
    void reportAckFailure(InFlightListen &inFlight);
    void retryPendingAckPersistence();
    bool clearDurablePendingAck();
    bool settlePersistedAck();
    bool canUpload() const;
    void submitPlayingNow(const Track &track);
    void submitPlayingNowForTrackStart(const Track &track);
    bool submitPayload(const muzaiten::native::Json &payload, SubmissionKind kind,
                       const std::vector<std::string> &submittedIds = {},
                       ScrobbleQueueEpoch submittedEpoch = {});
    muzaiten::native::Json listenObject(const Track &track, std::int64_t listenedAt) const;
    muzaiten::native::Json metadataObject(const Track &track) const;
    muzaiten::native::Json additionalInfoObject(const Track &track) const;
    bool hasMinimumMetadata(const Track &track, bool warn = true) const;
    void handleSubmissionFinished(const muzaiten::native::HttpResponse &response, SubmissionKind kind,
                                  std::vector<std::string> submittedIds);
    // Reads a validate-token reply. A status of 0 means no answer arrived, which
    // is an outcome of its own rather than a verdict on the token.
    static ScrobbleTestResult testResult(int status, const std::string &errorString,
                                         const muzaiten::native::Json &body);
    // Sends nothing more until the time the server asked for is over.
    void waitForRateLimit(std::optional<std::int64_t> resetInSecs);
    void disableScrobbling(const std::string &message);

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::BackgroundHttpClient m_http{"mzt-lb"};
    muzaiten::native::NativeTimer m_retryTimer;
    muzaiten::native::NativeTimer m_pendingAckRetryTimer;
    muzaiten::native::NativeTimer m_trackStartPlayingNowTimer;
    ScrobbleQueue m_history;
    std::string m_destinationId;
    std::string m_displayName;
    std::string m_apiRoot;
    bool m_enabled = false;
    bool m_uploadAllowed = true;
    bool m_hasHadActiveRoute = false;
    std::string m_token;
    Track m_currentTrack;
    bool m_hasCurrentTrack = false;
    bool m_playing = false;
    bool m_listenSubmissionInFlight = false;
    // Runs since the last announcement, on a clock that corrections do not move.
    muzaiten::native::ElapsedTimer m_lastPlayingNow;
    // Path of the track this destination last announced as playing now, so an
    // announcement is made once per track rather than once per settings save.
    std::string m_announcedPlayingNowPath;
    Track m_pendingTrackStartPlayingNow;
    bool m_hasPendingTrackStartPlayingNow = false;
    int m_consecutiveFailures = 0;
    muzaiten::native::Deadline m_rateLimit{0};
    // A server refuses a whole submission because of one listen in it. Smaller
    // batches find that listen, which then stays pending without holding up the
    // others.
    int m_batchLimit = 0;
    int m_refusedInARow = 0;
    std::vector<std::string> m_refusedIds; // the one whose turn is next comes first
    ScrobbleQueueEpoch m_refusedEpoch;
    muzaiten::native::Deadline m_refusedRetryAt{0};
    int m_refusedRetryMs = 0;
};
