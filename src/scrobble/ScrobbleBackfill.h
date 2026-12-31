#pragma once

#include "app/StoreFile.h"

#include "native/BackgroundHttpClient.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

// Scrobbler backfill worker. Pulls the user's historical listening data from
// ListenBrainz (full timestamped listen import) and Last.fm (per-track
// playcount sync via user.getTopTracks) and stores it via ListenHistoryStore
// for the recommendation engine.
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
        std::unordered_map<std::string, std::string> byRecordingMbid;   // recording mbid -> track path
        std::unordered_map<std::string, std::string> byArtistTitle;     // folded key -> track path
    };

    using Observations = std::variant<std::vector<ListenHistoryStore::ImportedListen>,
                                      std::vector<ListenHistoryStore::PlaycountBaseline>>;
    using PageReply = std::function<void(int, std::string)>;
    using PublishPage = std::function<void(std::string, Observations, PageReply)>;

    explicit ScrobbleBackfill(muzaiten::native::EventLoop *loop = nullptr);
    void setEndpoints(std::string listenBrainz, std::string lastFm);
    void selectHistory(ScrobbleDeliveryPath delivery, PublishPage publish);
    ~ScrobbleBackfill();

    ScrobbleBackfill(const ScrobbleBackfill &) = delete;
    ScrobbleBackfill &operator=(const ScrobbleBackfill &) = delete;

    void post(muzaiten::native::EventLoop::Task fn);
    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // Folded "artist\ntitle" match key. Public + static so LibraryIndex builders
    // and tests construct keys identically to the matcher. Each part is
    // simplified and case-folded.
    static std::string foldedArtistTitleKey(std::string_view artist, std::string_view title);

    // Resolve a service listen to a library track path: recording MBID first,
    // then folded artist+title, else empty (unmatched). Static + testable.
    static std::string matchTrackPath(const LibraryIndex &index, const std::string &mbRecordingId,
                                      std::string_view artist, std::string_view title);

    // Meta keys shared with AppCore, which reads/writes them from the main
    // thread's ListenHistoryStore instance to drive eager auto-resume and the
    // cancel-vs-interrupt distinction (see AppCore::startBackfill/cancelBackfill).
    static const std::string OldestTsMetaKey;      // "backfill.listenbrainz.oldest_ts"
    static const std::string CanceledMetaKey;      // "backfill.listenbrainz.canceled": "1" when explicitly canceled
    static const std::string CompletedMetaKey;     // "backfill.listenbrainz.completed_at": set once history is fully walked
    static const std::string LastFmSyncedMetaKey;  // "backfill.lastfm.synced_at": set once a playcount sync completes

    // Clear the completed/synced marker for `service` ("listenbrainz" | "lastfm")
    // so the next import re-walks full history instead of early-stopping into the
    // already-imported range. Returns false for an unknown service (nothing
    // cleared). Idempotent; imported-listen dedup keeps the re-walk safe.
    static bool clearCompletedMarker(ListenHistoryStore &history, std::string_view service);

    // Import full ListenBrainz history: validate token -> username, then page
    // /1/user/{name}/listens downward by max_ts from the persisted cursor (or
    // now). Replaying a page preserves the first observation for each coordinate.
    void startListenBrainzImport(const std::string &token, const StoreFile &history,
                                 const ScrobbleBackfill::LibraryIndex &index, ScrobblePermit permit = {});
    // Sync Last.fm play counts: page user.getTopTracks(period=overall) and upsert
    // playcount baselines.
    void startLastFmCountSync(const std::string &apiKey, const std::string &username,
                              const StoreFile &history, const ScrobbleBackfill::LibraryIndex &index);
    // Cancel the running import between requests; aborts any in-flight reply and
    // emits a failed finish. No-op when idle.
    void abort();

    // reachedTs is the ListenBrainz cursor after the page just processed (0 for
    // Last.fm, which has no timeline position); total is the listen-count total
    // (0 when unknown, or for Last.fm).
    muzaiten::native::Signal<std::string, int, int, std::int64_t, std::int64_t> progress;
    muzaiten::native::Signal<std::string, int, int, std::int64_t, std::string> finished;
    muzaiten::native::Signal<std::string, std::string> failed;

private:
    enum class Job { None, ListenBrainz, LastFm };

    bool beginJob(Job job, const StoreFile &history);
    void endJob();
    void finishFailed(const std::string &message);

    // ListenBrainz flow.
    void validateListenBrainzToken();
    // Best-effort total listen count, fetched once after token validation and
    // before the first listens page. A failure here is non-fatal: the import
    // proceeds with total 0 (unknown), it's a display nicety only.
    void requestListenBrainzListenCount();
    void requestListenBrainzPage();
    void handleListenBrainzPage(const muzaiten::native::HttpResponse &response);
    void finishListenBrainzPage(int processed, int inserted, std::int64_t cursor, bool full, int nextDelay);

    // Last.fm flow.
    void requestLastFmPage();
    void handleLastFmPage(const muzaiten::native::HttpResponse &response);
    void finishLastFmPage(int processed, int inserted, std::int64_t now);
    std::string metaValue(const std::string &key) const;
    bool setMetaValue(const std::string &key, const std::string &value);
    void finishListenBrainzImport(bool reachedKnownHistory);
    void publishPage(Observations rows, std::function<void(int)> completed);
    void sendGet(muzaiten::native::HttpRequest request,
                 std::function<void(const muzaiten::native::HttpResponse &)> handler);

    // Rate-limit gap (ms) before the next request, honoring LB response headers
    // with a floor.
    int rateLimitDelayMs(const muzaiten::native::HttpResponse &response) const;
    // Backoff for the Nth consecutive page failure (0-based): 10s, 60s, 5min.
    static int retryDelayMs(int attempt);
    std::string sourceName() const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::BackgroundHttpClient m_http{"mzt-backfill"};
    muzaiten::native::NativeTimer m_timer;    // single-shot; chains the next page
    muzaiten::native::HttpClient::RequestId m_inFlightRequest = 0;
    std::unique_ptr<ListenHistoryStore> m_history;
    std::unique_ptr<ScrobbleDeliveryStore> m_delivery;
    ScrobbleDeliveryPath m_deliveryPath;
    PublishPage m_publish;
    std::string m_listenBrainzEndpoint = "https://api.listenbrainz.org/1";
    std::string m_lastFmEndpoint = "https://ws.audioscrobbler.com/2.0/";
    std::uint64_t m_jobId = 0;

    Job m_job = Job::None;
    bool m_aborting = false;

    ScrobblePermit m_permit;
    std::string m_token;                          // ListenBrainz
    std::string m_apiKey;                         // Last.fm
    std::string m_username;
    LibraryIndex m_index;

    int m_processed = 0;
    int m_inserted = 0;
    int m_pageRetries = 0;
    int m_rateLimitRetries = 0;

    std::int64_t m_lbCursor = 0;                  // current max_ts (0 = from now)
    int m_lbPageSize = 0;                         // listens to ask for in the next page
    int m_lbInsertedBeforeRepeat = 0;             // new listens of a page that is asked for again
    bool m_lbEarlyStopAllowed = false;            // re-run after completion may stop early
    std::int64_t m_lbTotalListens = 0;            // from /listen-count; 0 = unknown

    int m_lfPage = 0;
    int m_lfTotalPages = 0;
};
