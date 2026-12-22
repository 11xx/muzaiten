#pragma once

#include "app/StoreFile.h"
#include "scrobble/ScrobbleDestination.h"

#include "core/Track.h"
#include "native/BackgroundHttpClient.h"
#include "scrobble/LastFmApi.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "native/Url.h"

#include <QList>

#include <memory>
#include <optional>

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
    void configureWithPermit(ScrobblePermit permit, bool enabled, bool uploadAllowed, const QString &apiKey,
                             const QString &sharedSecret, const QString &sessionKey, const StoreFile &history,
                             const ScrobbleDeliveryPath &delivery = {}, bool preserveSameRouteInFlight = false,
                             bool credentialPending = false);

    // uploadAllowed=false is the offline buffer: credentials stay configured
    // and history keeps accumulating, but nothing is sent (no scrobbles, no
    // now-playing) until uploads are re-allowed.
    void setApiEndpoint(QString endpoint);
    void configure(bool enabled, bool uploadAllowed, const QString &apiKey, const QString &sharedSecret, const QString &sessionKey, const StoreFile &history, const ScrobbleDeliveryPath &delivery = {});
    void trackStarted(const Track &track);
    void resumeTrack(const Track &track, qint64 elapsedMs, bool playing);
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
    void startAuthentication(const QString &apiKey, const QString &sharedSecret, quint64 attempt);
    void cancelAuthentication();
    // Drain unsent history listens in batches, respecting service limits.
    void uploadBacklog();

    muzaiten::native::Signal<QString> submissionFailed;
    muzaiten::native::Signal<int, int, int> backlogProcessed;
    muzaiten::native::Signal<QString> disabledAfterFailures;
    muzaiten::native::Signal<quint64, QString> authenticationUrlReady;
    muzaiten::native::Signal<quint64, QString, QString> authenticationSucceeded;
    muzaiten::native::Signal<quint64, QString> authenticationFailed;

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
        QString apiEndpoint;
        QString apiKey;
        QString sharedSecret;
        QString sessionKey;
        QString historyPath;
        ScrobbleDeliveryPath deliveryPath;

        bool operator==(const RouteKey &other) const = default;
        bool isValid() const
        {
            return muzaiten::native::parseUrl(apiEndpoint.toStdString()).has_value()
                && !apiKey.isEmpty() && !sharedSecret.isEmpty() && !sessionKey.isEmpty();
        }
        QString digest() const;
    };
    struct CompletedScrobbleOutcome {
        QStringList submittedIds;
        QStringList remainingAcceptedIds;
        QStringList remainingSkippedIds;
        int settledAcceptedCount = 0;
        int settledSkippedCount = 0;
        LastFmApi::Response response;
        bool networkError = false;
        QString transportMessage;
    };
    struct InFlightScrobble {
        muzaiten::native::HttpClient::RequestId requestId = 0;
        ScrobblePermit permit;
        RouteKey route;
        ScrobbleQueueEpoch queueEpoch;
        QStringList submittedIds;
        std::optional<CompletedScrobbleOutcome> completed;
        bool ackPersisted = false;
    };

    ScrobblePermit m_sessionPermit;
    std::shared_ptr<InFlightScrobble> m_inFlightScrobble;
    QString m_historyPath;
    ScrobbleDeliveryPath m_deliveryPath;
    quint64 m_authAttempt = 0;
    quint64 m_authGeneration = 0;
    RouteKey currentRoute() const;
    bool matchesPausedRoute(const QString &trimmedKey, const QString &trimmedSecret, const QString &trimmedSession,
                            const StoreFile &history, const ScrobbleDeliveryPath &delivery) const;
    void applyConfiguration(ScrobblePermit permit, bool enabled, bool uploadAllowed, const QString &apiKey,
                            const QString &sharedSecret, const QString &sessionKey, const StoreFile &history,
                            const ScrobbleDeliveryPath &delivery, bool updatePermit, bool preserveSameRouteInFlight,
                            bool credentialPending);
    void settleCompletedScrobble();
    PendingAckWriteResult persistPendingAck(const RouteKey &route, const ScrobbleQueueEpoch &queueEpoch,
                                            const CompletedScrobbleOutcome &outcome);
    void retainUnpersistedAck(const std::shared_ptr<InFlightScrobble> &inFlight);
    void retryPendingAckPersistence();
    bool clearDurablePendingAck();
    bool settlePersistedAck();
    bool canUpload() const;
    void submitNowPlaying(const Track &track);
    void submitNowPlayingForTrackStart(const Track &track);
    bool postParams(LastFmApi::Params params, RequestKind kind, const QStringList &submittedIds = {},
                    ScrobbleQueueEpoch submittedEpoch = {});
    void handleRequestFinished(const muzaiten::native::HttpResponse &httpResponse, RequestKind kind,
                               const QStringList &submittedIds);
    void handleAuthTokenResponse(const LastFmApi::Response &response);
    void handleAuthSessionResponse(const LastFmApi::Response &response);
    void handleNowPlayingResponse(const LastFmApi::Response &response, const QString &transportMessage);
    void handleScrobbleResponse(const LastFmApi::Response &response, bool networkError,
                                const QString &transportMessage, const QStringList &submittedIds);
    void disableScrobbling(const QString &message);
    bool hasCredentials() const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::BackgroundHttpClient m_http{"mzt-lastfm"};
    muzaiten::native::NativeTimer m_retryTimer;
    muzaiten::native::NativeTimer m_pendingAckRetryTimer;
    muzaiten::native::NativeTimer m_authPollTimer;
    muzaiten::native::NativeTimer m_trackStartNowPlayingTimer;
    QString m_apiEndpoint{QStringLiteral("https://ws.audioscrobbler.com/2.0/")};
    ScrobbleQueue m_history;
    bool m_enabled = false;
    bool m_uploadAllowed = true;
    bool m_hasHadActiveRoute = false;
    QString m_apiKey;
    QString m_sharedSecret;
    QString m_sessionKey;
    Track m_currentTrack;
    bool m_hasCurrentTrack = false;
    bool m_playing = false;
    bool m_scrobbleSubmissionInFlight = false;
    qint64 m_lastNowPlayingSecs = 0;
    // Path of the track last announced as now playing, so an announcement is
    // made once per track rather than once per settings save.
    QString m_announcedNowPlayingPath;
    Track m_pendingTrackStartNowPlaying;
    bool m_hasPendingTrackStartNowPlaying = false;
    QString m_pendingAuthToken;
    QString m_pendingAuthApiKey;
    QString m_pendingAuthSecret;
    int m_authPollAttempts = 0;
    bool m_authRequestInFlight = false;
};
