#pragma once

#include "app/StoreFile.h"
#include "scrobble/ScrobbleDestination.h"

#include "core/Track.h"
#include "native/BackgroundHttpClient.h"
#include "native/Deadline.h"
#include "scrobble/LastFmApi.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "native/Url.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

// Uploads the shared local listen history (ListenHistoryStore) to Last.fm and
// sends rate-limited "now playing" updates, plus the browser-token auth flow.
// Listen detection itself lives in ListenTracker; this class only drains the
// unsent backlog, oldest first, marking rows sent on acceptance so nothing is
// ever double-submitted.
class LastFmScrobbler final {
public:
    explicit LastFmScrobbler(muzaiten::native::EventLoop *loop = nullptr);
    ~LastFmScrobbler();

    LastFmScrobbler(const LastFmScrobbler &) = delete;
    LastFmScrobbler &operator=(const LastFmScrobbler &) = delete;

    void post(muzaiten::native::EventLoop::Task fn);
    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setSessionPermit(ScrobblePermit permit);
    void retireInFlight();
    void configureWithPermit(ScrobblePermit permit, bool enabled, bool uploadAllowed, const std::string &apiKey,
                             const std::string &sharedSecret, const std::string &sessionKey, const StoreFile &history,
                             const ScrobbleDeliveryPath &delivery = {}, bool preserveSameRouteInFlight = false,
                             bool credentialPending = false);

    // uploadAllowed=false is the offline buffer: credentials stay configured
    // and history keeps accumulating, but nothing is sent (no scrobbles, no
    // now-playing) until uploads are re-allowed.
    void setApiEndpoint(std::string endpoint);
    void configure(bool enabled, bool uploadAllowed, const std::string &apiKey, const std::string &sharedSecret,
                   const std::string &sessionKey, const StoreFile &history, const ScrobbleDeliveryPath &delivery = {});
    void trackStarted(const Track &track);
    void resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing);
    // Hand the scrobbler the track that is already playing. Enabled in the
    // middle of a track it has never heard a trackStarted for it, so without
    // this it stays silent until the next track. It announces the track only if
    // it has not already announced that same one, so repeatedly saving settings
    // costs no requests.
    void adoptCurrentTrack(const Track &track, bool playing);
    void playbackStateChanged(bool playing);
    // Re-send a rate-limited "now playing" for the current track if it is still
    // playing. Used when uploads are re-enabled (leaving offline mode) so the
    // service reflects what is playing now without waiting for the next track.
    void resendNowPlaying();
    void startAuthentication(const std::string &apiKey, const std::string &sharedSecret, std::uint64_t attempt);
    void cancelAuthentication();
    // Drain unsent history listens in batches, respecting service limits.
    void uploadBacklog();

    muzaiten::native::Signal<std::string> submissionFailed;
    muzaiten::native::Signal<int, int, int> backlogProcessed;
    muzaiten::native::Signal<std::string> disabledAfterFailures;
    muzaiten::native::Signal<std::uint64_t, std::string> authenticationUrlReady;
    muzaiten::native::Signal<std::uint64_t, std::string, std::string> authenticationSucceeded;
    muzaiten::native::Signal<std::uint64_t, std::string> authenticationFailed;

private:
    void pollAuthSession();
    void submitPendingTrackStartNowPlaying();
    enum class RequestKind {
        AuthToken,
        AuthSession,
        NowPlaying,
        Scrobble,
    };
    struct RouteKey {
        std::string apiEndpoint;
        std::string apiKey;
        std::string sharedSecret;
        std::string sessionKey;
        std::string historyPath;
        ScrobbleDeliveryPath deliveryPath;

        bool operator==(const RouteKey &other) const = default;
        bool isValid() const
        {
            return muzaiten::native::parseUrl(apiEndpoint).has_value()
                && !apiKey.empty() && !sharedSecret.empty() && !sessionKey.empty();
        }
        std::string digest() const;
    };
    struct CompletedScrobbleOutcome {
        std::vector<std::string> submittedIds;
        std::vector<std::string> remainingAcceptedIds;
        std::vector<std::string> remainingSkippedIds;
        int settledAcceptedCount = 0;
        int settledSkippedCount = 0;
        // Some submitted listens met the daily limit and stay queued.
        bool dailyLimitReached = false;
        // The reply did not give a reason for every ignored listen. All stay queued.
        bool unclear = false;
        LastFmApi::Response response;
        bool networkError = false;
        std::string transportMessage;
    };
    struct InFlightScrobble {
        muzaiten::native::HttpClient::RequestId requestId = 0;
        ScrobblePermit permit;
        RouteKey route;
        ScrobbleQueueEpoch queueEpoch;
        std::vector<std::string> submittedIds;
        std::optional<CompletedScrobbleOutcome> completed;
        bool ackPersisted = false;
        int ackRetryDelayMs = 50;
        bool ackFailureReported = false;
    };

    ScrobblePermit m_sessionPermit;
    std::shared_ptr<InFlightScrobble> m_inFlightScrobble;
    std::string m_historyPath;
    ScrobbleDeliveryPath m_deliveryPath;
    std::uint64_t m_authAttempt = 0;
    std::uint64_t m_authGeneration = 0;
    RouteKey currentRoute() const;
    bool matchesPausedRoute(const std::string &trimmedKey, const std::string &trimmedSecret,
                            const std::string &trimmedSession, const StoreFile &history,
                            const ScrobbleDeliveryPath &delivery) const;
    void applyConfiguration(ScrobblePermit permit, bool enabled, bool uploadAllowed, const std::string &apiKey,
                            const std::string &sharedSecret, const std::string &sessionKey, const StoreFile &history,
                            const ScrobbleDeliveryPath &delivery, bool updatePermit, bool preserveSameRouteInFlight,
                            bool credentialPending);
    void settleCompletedScrobble();
    PendingAckWriteResult persistPendingAck(const RouteKey &route, const ScrobbleQueueEpoch &queueEpoch,
                                            const CompletedScrobbleOutcome &outcome);
    void retainUnpersistedAck(const std::shared_ptr<InFlightScrobble> &inFlight);
    // Tries a failed local write again, less often the longer it fails, and
    // reports it once.
    void scheduleAckRetry(InFlightScrobble &inFlight);
    void reportAckFailure(InFlightScrobble &inFlight);
    void retryPendingAckPersistence();
    bool clearDurablePendingAck();
    bool settlePersistedAck();
    bool canUpload() const;
    void submitNowPlaying(const Track &track);
    void submitNowPlayingForTrackStart(const Track &track);
    bool postParams(LastFmApi::Params params, RequestKind kind, const std::vector<std::string> &submittedIds = {},
                    ScrobbleQueueEpoch submittedEpoch = {});
    void handleRequestFinished(const muzaiten::native::HttpResponse &httpResponse, RequestKind kind,
                               const std::vector<std::string> &submittedIds);
    void handleAuthTokenResponse(const LastFmApi::Response &response);
    void handleAuthSessionResponse(const LastFmApi::Response &response);
    void handleNowPlayingResponse(const LastFmApi::Response &response, const std::string &transportMessage);
    void handleScrobbleResponse(const LastFmApi::Response &response, bool networkError,
                                const std::string &transportMessage, const std::vector<std::string> &submittedIds);
    // Leaves the rest of the backlog queued until the next hourly attempt.
    void waitForDailyLimit();
    // Steps over a single listen that Last.fm left out without a reason, so
    // the listens behind it are sent. It is tried again an hour later.
    void deferUnresolved(const std::vector<std::string> &submittedIds);
    void disableScrobbling(const std::string &message);
    bool hasCredentials() const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::BackgroundHttpClient m_http{"mzt-lastfm"};
    muzaiten::native::NativeTimer m_retryTimer;
    muzaiten::native::NativeTimer m_pendingAckRetryTimer;
    muzaiten::native::NativeTimer m_authPollTimer;
    muzaiten::native::NativeTimer m_trackStartNowPlayingTimer;
    std::string m_apiEndpoint{"https://ws.audioscrobbler.com/2.0/"};
    ScrobbleQueue m_history;
    bool m_enabled = false;
    bool m_uploadAllowed = true;
    bool m_hasHadActiveRoute = false;
    std::string m_apiKey;
    std::string m_sharedSecret;
    std::string m_sessionKey;
    Track m_currentTrack;
    bool m_hasCurrentTrack = false;
    bool m_playing = false;
    bool m_scrobbleSubmissionInFlight = false;
    // Last.fm refuses a malformed request as a whole. Smaller batches find the
    // listen it objects to, so the others in the batch are not dropped with it.
    int m_batchLimit = 0;
    int m_droppedInARow = 0;
    std::unordered_set<std::string> m_unresolvedIds;
    muzaiten::native::ElapsedTimer m_sinceUnresolved;
    // Runs since the last announcement, on a clock that corrections do not move.
    muzaiten::native::ElapsedTimer m_lastNowPlaying;
    // Path of the track last announced as now playing, so an announcement is
    // made once per track rather than once per settings save.
    std::string m_announcedNowPlayingPath;
    Track m_pendingTrackStartNowPlaying;
    bool m_hasPendingTrackStartNowPlaying = false;
    std::string m_pendingAuthToken;
    std::string m_pendingAuthApiKey;
    std::string m_pendingAuthSecret;
    int m_authPollAttempts = 0;
    bool m_authRequestInFlight = false;
};
