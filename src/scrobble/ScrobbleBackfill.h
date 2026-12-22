#pragma once

#include "app/StoreFile.h"

#include "native/BackgroundHttpClient.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"

#include <QHash>
#include <QString>

#include <memory>
#include <functional>
#include <variant>

// Stage 0b scrobbler backfill worker. Pulls the user's historical listening
// data from ListenBrainz (full timestamped listen import) and Last.fm (per-track
// playcount sync via user.getTopTracks) and stores it via ListenHistoryStore for
// the future recommendation engine.
//
// Designed to live on its own worker thread (see AppCore), mirroring the
// scrobblers: it owns its BackgroundHttpClient and creates its own
// ListenHistoryStore from the history path handed to each start call (the store
// documents one-instance-per-thread). All work is driven by async HTTP
// responses and single-shot timers; nothing blocks.
class ScrobbleBackfill final {
public:
    // Immutable library snapshot for matching service listens to library tracks.
    // Built on the main thread and passed by value so the worker never touches
    // the library DB across threads.
    struct LibraryIndex {
        QHash<QString, QString> byRecordingMbid;   // recording mbid -> track path
        QHash<QString, QString> byArtistTitle;     // folded key -> track path
    };

    using Observations = std::variant<QList<ListenHistoryStore::ImportedListen>, QList<ListenHistoryStore::PlaycountBaseline>>;
    using PageReply = std::function<void(int, QString)>;
    using PublishPage = std::function<void(QString, Observations, PageReply)>;

    explicit ScrobbleBackfill(muzaiten::native::EventLoop *loop = nullptr);
    void setEndpoints(QString listenBrainz, QString lastFm);
    void selectHistory(ScrobbleDeliveryPath delivery, PublishPage publish);
    ~ScrobbleBackfill();

    ScrobbleBackfill(const ScrobbleBackfill &) = delete;
    ScrobbleBackfill &operator=(const ScrobbleBackfill &) = delete;

    void post(muzaiten::native::EventLoop::Task fn);
    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // Folded "artist\ntitle" match key. Public + static so LibraryIndex builders
    // and tests construct keys identically to the matcher. Each part is
    // simplified() and case-folded.
    static QString foldedArtistTitleKey(const QString &artist, const QString &title);

    // Resolve a service listen to a library track path: recording MBID first,
    // then folded artist+title, else empty (unmatched). Static + testable.
    static QString matchTrackPath(const LibraryIndex &index, const QString &mbRecordingId,
                                  const QString &artist, const QString &title);

    // Meta keys shared with AppCore, which reads/writes them from the main
    // thread's ListenHistoryStore instance to drive eager auto-resume and the
    // cancel-vs-interrupt distinction (see AppCore::startBackfill/cancelBackfill).
    static const QString OldestTsMetaKey;   // "backfill.listenbrainz.oldest_ts"
    static const QString CanceledMetaKey;   // "backfill.listenbrainz.canceled": "1" when explicitly canceled
    static const QString CompletedMetaKey;     // "backfill.listenbrainz.completed_at": set once history is fully walked
    static const QString LastFmSyncedMetaKey;  // "backfill.lastfm.synced_at": set once a playcount sync completes

    // Clear the completed/synced marker for `service` ("listenbrainz" | "lastfm")
    // so the next import re-walks full history instead of early-stopping into the
    // already-imported range. Returns false for an unknown service (nothing
    // cleared). Idempotent; imported-listen dedup keeps the re-walk safe.
    static bool clearCompletedMarker(ListenHistoryStore &history, const QString &service);

    // Import full ListenBrainz history: validate token -> username, then page
    // /1/user/{name}/listens downward by max_ts from the persisted cursor (or
    // now). Replaying a page preserves the first observation for each coordinate.
    void startListenBrainzImport(const QString &token, const StoreFile &history,
                                 const ScrobbleBackfill::LibraryIndex &index, ScrobblePermit permit = {});
    // Sync Last.fm play counts: page user.getTopTracks(period=overall) and upsert
    // playcount baselines.
    void startLastFmCountSync(const QString &apiKey, const QString &username,
                              const StoreFile &history, const ScrobbleBackfill::LibraryIndex &index);
    // Cancel the running import between requests; aborts any in-flight reply and
    // emits a failed finish. No-op when idle.
    void abort();

    // reachedTs is the ListenBrainz cursor after the page just processed (0 for
    // Last.fm, which has no timeline position); total is the listen-count total
    // (0 when unknown, or for Last.fm).
    muzaiten::native::Signal<QString, int, int, qint64, qint64> progress;
    muzaiten::native::Signal<QString, int, int, qint64, QString> finished;
    muzaiten::native::Signal<QString, QString> failed;

private:
    enum class Job { None, ListenBrainz, LastFm };

    bool beginJob(Job job, const StoreFile &history);
    void endJob();
    void finishFailed(const QString &message);

    // ListenBrainz flow.
    void validateListenBrainzToken();
    // Best-effort total listen count, fetched once after token validation and
    // before the first listens page. A failure here is non-fatal: the import
    // proceeds with total 0 (unknown), it's a display nicety only.
    void requestListenBrainzListenCount();
    void requestListenBrainzPage();
    void handleListenBrainzPage(const muzaiten::native::HttpResponse &response);
    void finishListenBrainzPage(int processed, int inserted, qint64 cursor, bool full, int nextDelay);

    // Last.fm flow.
    void requestLastFmPage();
    void handleLastFmPage(const muzaiten::native::HttpResponse &response);
    void finishLastFmPage(int processed, int inserted, qint64 now);
    QString metaValue(const QString &key) const;
    bool setMetaValue(const QString &key, const QString &value);
    void finishListenBrainzImport(bool reachedKnownHistory);
    void publishPage(Observations rows, std::function<void(int)> completed);
    void sendGet(muzaiten::native::HttpRequest request,
                 std::function<void(const muzaiten::native::HttpResponse &)> handler);

    // Rate-limit gap (ms) before the next request, honoring LB response headers
    // with a floor.
    int rateLimitDelayMs(const muzaiten::native::HttpResponse &response) const;
    // Backoff for the Nth consecutive page failure (0-based): 10s, 60s, 5min.
    static int retryDelayMs(int attempt);
    QString sourceName() const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::BackgroundHttpClient m_http{"mzt-backfill"};
    muzaiten::native::NativeTimer m_timer;    // single-shot; chains the next page
    muzaiten::native::HttpClient::RequestId m_inFlightRequest = 0;
    std::unique_ptr<ListenHistoryStore> m_history;
    std::unique_ptr<ScrobbleDeliveryStore> m_delivery;
    ScrobbleDeliveryPath m_deliveryPath;
    PublishPage m_publish;
    QString m_listenBrainzEndpoint = QStringLiteral("https://api.listenbrainz.org/1");
    QString m_lastFmEndpoint = QStringLiteral("https://ws.audioscrobbler.com/2.0/");
    quint64 m_jobId = 0;

    Job m_job = Job::None;
    bool m_aborting = false;

    ScrobblePermit m_permit;
    QString m_token;                          // ListenBrainz
    QString m_apiKey;                         // Last.fm
    QString m_username;
    LibraryIndex m_index;

    int m_processed = 0;
    int m_inserted = 0;
    int m_pageRetries = 0;
    int m_rateLimitRetries = 0;

    qint64 m_lbCursor = 0;                    // current max_ts (0 = from now)
    bool m_lbEarlyStopAllowed = false;        // re-run after completion may stop early
    qint64 m_lbTotalListens = 0;              // from /listen-count; 0 = unknown

    int m_lfPage = 0;
    int m_lfTotalPages = 0;
};
