#include "scrobble/ScrobbleBackfill.h"

#include "scrobble/BackfillParse.h"

#include "core/FoldKey.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace {

constexpr int kListensPerPage = 100;
// The most listens ListenBrainz returns for one request (MAX_ITEMS_PER_GET).
constexpr int kMaxListensPerPage = 1000;
constexpr int kTopTracksPerPage = 1000;
// Floor between any two requests, regardless of what the service reports.
constexpr int kMinRequestGapMs = 1100;
constexpr int kMaxPageRetries = 3;
const std::string listenBrainzAccountKey = "backfill.listenbrainz.account";

std::int64_t currentWallSecs() noexcept
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string encodeQueryParam(std::string_view value)
{
    return muzaiten::native::urlEncodeComponent(value);
}

std::string toLowerHex(std::string_view bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char b : bytes) {
        out.push_back(kHex[(b >> 4u) & 0x0Fu]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

template <typename Int>
bool parseIntStrict(std::string_view sv, Int &out) noexcept
{
    const std::string_view trimmed = muzaiten::native::trim(sv);
    if (trimmed.empty()) return false;
    Int value = 0;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    if (ec != std::errc{} || ptr != trimmed.data() + trimmed.size()) return false;
    out = value;
    return true;
}

// Last.fm errors that go away on their own: operation failed, service offline,
// temporary error and rate limit exceeded.
bool isTemporaryLastFmError(int code) noexcept
{
    return code == 8 || code == 11 || code == 16 || code == 29;
}

void replaceAll(std::string &text, std::string_view from, std::string_view to)
{
    if (from.empty()) return;
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
}

} // namespace

const std::string ScrobbleBackfill::OldestTsMetaKey = "backfill.listenbrainz.oldest_ts";
const std::string ScrobbleBackfill::CanceledMetaKey = "backfill.listenbrainz.canceled";
const std::string ScrobbleBackfill::CompletedMetaKey = "backfill.listenbrainz.completed_at";
const std::string ScrobbleBackfill::LastFmSyncedMetaKey = "backfill.lastfm.synced_at";

bool ScrobbleBackfill::clearCompletedMarker(ListenHistoryStore &history, std::string_view service)
{
    const std::string normalized = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(service));
    if (normalized == "listenbrainz") {
        // Only the completed marker gates the early-stop optimization; leave the
        // oldest-ts cursor alone so an interrupted (not completed) run still resumes.
        history.setMetaValue(CompletedMetaKey, {});
        return true;
    }
    if (normalized == "lastfm") {
        history.setMetaValue(LastFmSyncedMetaKey, {});
        return true;
    }
    return false;
}

ScrobbleBackfill::ScrobbleBackfill(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_timer(*m_loop)
{
    m_timer.setSingleShot(true);
    m_timer.onTimeout([this]() {
        if (m_aborting) {
            return;
        }
        if (m_job == Job::ListenBrainz) {
            requestListenBrainzPage();
        } else if (m_job == Job::LastFm) {
            requestLastFmPage();
        }
    });
}

ScrobbleBackfill::~ScrobbleBackfill()
{
    m_alive.invalidate();
    m_timer.stop();
    m_http.shutdown();
}

void ScrobbleBackfill::post(muzaiten::native::EventLoop::Task fn)
{
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), std::move(fn));
}

std::string ScrobbleBackfill::foldedArtistTitleKey(std::string_view artist, std::string_view title)
{
    return FoldKey::fold(artist) + '\n' + FoldKey::fold(title);
}

std::string ScrobbleBackfill::matchTrackPath(const LibraryIndex &index, const std::string &mbRecordingId,
                                             std::string_view artist, std::string_view title)
{
    if (!mbRecordingId.empty()) {
        if (const auto it = index.byRecordingMbid.find(mbRecordingId); it != index.byRecordingMbid.end()) {
            return it->second;
        }
    }
    if (const auto it = index.byArtistTitle.find(foldedArtistTitleKey(artist, title)); it != index.byArtistTitle.end()) {
        return it->second;
    }
    return {};
}

void ScrobbleBackfill::setEndpoints(std::string listenBrainz, std::string lastFm)
{
    m_listenBrainzEndpoint = std::move(listenBrainz);
    m_lastFmEndpoint = std::move(lastFm);
}

void ScrobbleBackfill::selectHistory(ScrobbleDeliveryPath delivery, PublishPage publish)
{
    m_deliveryPath = std::move(delivery);
    m_publish = std::move(publish);
}

std::string ScrobbleBackfill::metaValue(const std::string &key) const
{
    return m_delivery ? m_delivery->metaValue(key) : m_history->metaValue(key);
}

bool ScrobbleBackfill::setMetaValue(const std::string &key, const std::string &value)
{
    return m_delivery ? m_delivery->setMetaValue(key, value) : m_history->setMetaValue(key, value);
}

void ScrobbleBackfill::publishPage(Observations rows, std::function<void(int)> completed)
{
    m_publish(m_username, std::move(rows), [this, id = m_jobId, completed = std::move(completed)](int count, std::string error) {
        if (id != m_jobId || m_job == Job::None) return;
        if (m_aborting || !scrobbleCurrent(m_permit)) {
            finishFailed("aborted");
        } else if (!error.empty()) {
            finishFailed(error);
        } else {
            completed(count);
        }
    });
}

bool ScrobbleBackfill::beginJob(Job job, const StoreFile &history)
{
    if (m_job != Job::None) {
        return false;
    }
    m_job = job;
    ++m_jobId;
    m_aborting = false;
    m_processed = 0;
    m_inserted = 0;
    m_pageRetries = 0;
    m_rateLimitRetries = 0;
    m_lbTotalListens = 0;
    m_lbPageSize = kListensPerPage;
    m_lbInsertedBeforeRepeat = 0;
    if (!m_deliveryPath.isEmpty()) m_delivery = std::make_unique<ScrobbleDeliveryStore>(m_deliveryPath);
    else m_history = history.isEmpty() ? nullptr : std::make_unique<ListenHistoryStore>(history.path());
    return true;
}

void ScrobbleBackfill::endJob()
{
    m_timer.stop();
    m_job = Job::None;
    m_aborting = false;
    m_inFlightRequest = 0;
    m_history.reset();
    m_delivery.reset();
    m_index = LibraryIndex();
    m_token.clear();
    m_permit.reset();
    m_apiKey.clear();
    m_username.clear();
}

std::string ScrobbleBackfill::sourceName() const
{
    switch (m_job) {
    case Job::ListenBrainz:
        return ListenHistoryStore::ListenBrainz;
    case Job::LastFm:
        return ListenHistoryStore::LastFm;
    case Job::None:
        break;
    }
    return {};
}

void ScrobbleBackfill::finishFailed(const std::string &message)
{
    const std::string source = sourceName();
    endJob();
    failed(source, message);
}

int ScrobbleBackfill::retryDelayMs(int attempt)
{
    switch (attempt) {
    case 0:
        return 10 * 1000;
    case 1:
        return 60 * 1000;
    default:
        break;
    }
    return 5 * 60 * 1000;
}

int ScrobbleBackfill::rateLimitDelayMs(const muzaiten::native::HttpResponse &response) const
{
    int delay = kMinRequestGapMs;
    bool haveRemaining = false;
    int remaining = 0;
    if (const auto remHeader = response.header("X-RateLimit-Remaining")) {
        haveRemaining = parseIntStrict(*remHeader, remaining);
    }
    bool haveReset = false;
    std::int64_t resetIn = 0;
    if (const auto resetHeader = response.header("X-RateLimit-Reset-In")) {
        haveReset = parseIntStrict(*resetHeader, resetIn);
    }
    // Out of budget for this window: wait the clamped reset interval.
    if (haveRemaining && remaining <= 0 && haveReset && resetIn > 0) {
        constexpr std::int64_t kMaxResetSecs = 86400;
        const std::int64_t clampedSecs = std::min(resetIn, kMaxResetSecs);
        delay = std::max(delay, static_cast<int>((clampedSecs + 1) * 1000));
    }
    return delay;
}

void ScrobbleBackfill::sendGet(muzaiten::native::HttpRequest request,
                               std::function<void(const muzaiten::native::HttpResponse &)> handler)
{
    const std::uint64_t jobId = m_jobId;
    m_inFlightRequest = m_http.send(
        std::move(request),
        [this, loop = m_loop, alive = m_alive.token(), jobId, handler = std::move(handler)](
            muzaiten::native::HttpResponse resp) mutable {
            muzaiten::native::postGuarded(
                *loop, alive,
                [this, jobId, resp = std::move(resp), handler = std::move(handler)]() {
                    if (jobId != m_jobId || m_inFlightRequest == 0) return;
                    m_inFlightRequest = 0;
                    handler(resp);
                });
        });
    if (m_inFlightRequest == 0) {
        finishFailed("aborted");
    }
}

void ScrobbleBackfill::abort()
{
    if (m_job == Job::None) {
        return;
    }
    m_aborting = true;
    m_timer.stop();
    if (m_inFlightRequest != 0) {
        m_http.cancel(m_inFlightRequest);
        return;
    }
    finishFailed("aborted");
}

// --- ListenBrainz --------------------------------------------------------

void ScrobbleBackfill::startListenBrainzImport(const std::string &token, const StoreFile &history,
                                               const LibraryIndex &index, ScrobblePermit permit)
{
    if (!scrobbleCurrent(permit)) {
        failed(ListenHistoryStore::ListenBrainz, "aborted");
        return;
    }
    if (m_job != Job::None) {
        failed(ListenHistoryStore::ListenBrainz, "backfill already running");
        return;
    }
    const std::string trimmedToken = muzaiten::native::trimUnicode(token);
    if (trimmedToken.empty()) {
        failed(ListenHistoryStore::ListenBrainz, "missing ListenBrainz token");
        return;
    }
    beginJob(Job::ListenBrainz, history);
    if (m_delivery ? !m_delivery->isOpen() : !m_history || !m_history->isOpen()) {
        finishFailed("history store unavailable");
        return;
    }
    m_permit = std::move(permit);
    m_token = trimmedToken;
    m_index = index;
    // Resume from a prior interrupted run if a cursor persists; otherwise start
    // from now. A previously completed import may stop early once it pages into
    // already-imported history.
    m_lbCursor = 0;
    (void)parseIntStrict(metaValue(OldestTsMetaKey), m_lbCursor);
    m_lbEarlyStopAllowed = !metaValue(CompletedMetaKey).empty();
    validateListenBrainzToken();
}

void ScrobbleBackfill::validateListenBrainzToken()
{
    muzaiten::native::HttpRequest request;
    request.method = "GET";
    request.url = m_listenBrainzEndpoint + "/validate-token";
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + m_token});
    const ScrobblePermit permit = m_permit;
    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };

    sendGet(std::move(request), [this](const muzaiten::native::HttpResponse &resp) {
        const bool networkOk = resp.ok();
        const std::string_view body = (networkOk && !resp.body.empty())
            ? std::string_view(reinterpret_cast<const char *>(resp.body.data()), resp.body.size())
            : std::string_view{};
        if (m_aborting || !scrobbleCurrent(m_permit)) {
            finishFailed("aborted");
            return;
        }
        if (!networkOk) {
            finishFailed("token validation failed: network error");
            return;
        }
        const BackfillParse::TokenValidation validation = BackfillParse::parseTokenValidation(body);
        if (!validation.valid || validation.username.empty()
            || validation.username.find(m_token) != std::string::npos) {
            finishFailed("ListenBrainz token was rejected");
            return;
        }
        m_username = validation.username;
        if (metaValue(listenBrainzAccountKey) != m_username) {
            const bool reset = (!m_delivery || m_delivery->beginBatch())
                && setMetaValue(OldestTsMetaKey, {})
                && setMetaValue(CompletedMetaKey, {})
                && setMetaValue(listenBrainzAccountKey, m_username)
                && (!m_delivery || m_delivery->commitBatch());
            if (!reset) {
                if (m_delivery) m_delivery->rollbackBatch();
                finishFailed(m_delivery ? m_delivery->lastError() : m_history->lastError());
                return;
            }
            m_lbCursor = 0;
            m_lbEarlyStopAllowed = false;
        }
        requestListenBrainzListenCount();
    });
}

void ScrobbleBackfill::requestListenBrainzListenCount()
{
    muzaiten::native::HttpRequest request;
    request.method = "GET";
    request.url = m_listenBrainzEndpoint + "/user/" + encodeQueryParam(m_username) + "/listen-count";
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + m_token});
    const ScrobblePermit permit = m_permit;
    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };

    sendGet(std::move(request), [this](const muzaiten::native::HttpResponse &resp) {
        const bool networkOk = resp.ok();
        const std::string_view body = (networkOk && !resp.body.empty())
            ? std::string_view(reinterpret_cast<const char *>(resp.body.data()), resp.body.size())
            : std::string_view{};
        if (m_aborting || !scrobbleCurrent(m_permit)) {
            finishFailed("aborted");
            return;
        }
        // Non-fatal: a failed/malformed count just leaves the total unknown
        // (0) and the import proceeds; it is a display nicety, not a
        // correctness requirement.
        if (networkOk) {
            const BackfillParse::ListenCount count = BackfillParse::parseListenCount(body);
            if (count.ok) {
                m_lbTotalListens = count.count;
            }
        }
        requestListenBrainzPage();
    });
}

void ScrobbleBackfill::requestListenBrainzPage()
{
    if (!scrobbleCurrent(m_permit)) {
        finishFailed("aborted");
        return;
    }
    std::string url = m_listenBrainzEndpoint
        + "/user/" + encodeQueryParam(m_username)
        + "/listens?count=" + std::to_string(m_lbPageSize);
    if (m_lbCursor > 0) {
        url += "&max_ts=" + std::to_string(m_lbCursor);
    }

    muzaiten::native::HttpRequest request;
    request.method = "GET";
    request.url = std::move(url);
    // Deep max_ts pagination is slow on ListenBrainz's side for old history;
    // a 30 s ceiling produced spurious timeouts partway through large imports.
    request.timeout = std::chrono::milliseconds(60000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + m_token});
    const ScrobblePermit permit = m_permit;
    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };

    sendGet(std::move(request), [this](const muzaiten::native::HttpResponse &resp) {
        handleListenBrainzPage(resp);
    });
}

void ScrobbleBackfill::handleListenBrainzPage(const muzaiten::native::HttpResponse &resp)
{
    const bool networkOk = resp.ok();
    const std::string_view body = (networkOk && !resp.body.empty())
        ? std::string_view(reinterpret_cast<const char *>(resp.body.data()), resp.body.size())
        : std::string_view{};
    const int httpStatus = resp.statusCode;
    const std::string errorText = resp.timedOut
        ? std::string("timeout")
        : std::to_string(resp.curlErrorCode);
    const int nextDelay = rateLimitDelayMs(resp);

    if (m_aborting || !scrobbleCurrent(m_permit)) {
        finishFailed("aborted");
        return;
    }

    const BackfillParse::ListenBrainzPage page = networkOk ? BackfillParse::parseListenBrainzPage(body)
                                                           : BackfillParse::ListenBrainzPage();
    if (!networkOk || !page.ok) {
        // Being rate-limited is the service pacing us, not an outage: wait out
        // the advertised reset window up to a bounded retry cap.
        if (httpStatus == 429) {
            constexpr int kMaxRateLimitRetries = 10;
            if (m_rateLimitRetries < kMaxRateLimitRetries) {
                ++m_rateLimitRetries;
                const int delay = std::max(nextDelay, 15 * 1000);
                muzaiten::native::logWarn("muzaiten.backfill",
                    muzaiten::native::formatLogString(
                        "ListenBrainz rate-limited the import (HTTP 429); waiting %d s", delay / 1000));
                m_timer.start(delay);
                return;
            }
            setMetaValue(OldestTsMetaKey, std::to_string(m_lbCursor));
            finishFailed("ListenBrainz import rate-limited after "
                         + std::to_string(kMaxRateLimitRetries) + " retries (HTTP 429)");
            return;
        }
        // Persist the cursor so the next run resumes; retry with backoff first.
        if (m_pageRetries < kMaxPageRetries) {
            const int delay = retryDelayMs(m_pageRetries++);
            muzaiten::native::logWarn("muzaiten.backfill",
                muzaiten::native::formatLogString(
                    "ListenBrainz page failed (HTTP %d, %s); retry in %d ms",
                    httpStatus, errorText.c_str(), delay));
            m_timer.start(delay);
            return;
        }
        setMetaValue(OldestTsMetaKey, std::to_string(m_lbCursor));
        finishFailed("ListenBrainz import failed after " + std::to_string(kMaxPageRetries)
                     + " retries (last: HTTP " + std::to_string(httpStatus) + ", " + errorText + ")");
        return;
    }
    m_pageRetries = 0;
    m_rateLimitRetries = 0;

    if (page.received == 0) {
        finishListenBrainzImport(false);
        return;
    }
    if (page.oldestListenedAt == 0) {
        finishFailed("The ListenBrainz page contains no usable timestamp");
        return;
    }

    // A server may cap a larger request at the usual page size.
    const bool full = page.received >= static_cast<std::size_t>(m_lbPageSize)
        || page.received == static_cast<std::size_t>(kListensPerPage);

    std::vector<ListenHistoryStore::ImportedListen> rows;
    rows.reserve(page.listens.size());
    std::unordered_map<std::string, int> duplicates;
    std::unordered_set<std::string> eventIds;
    for (const BackfillParse::ListenBrainzListen &listen : page.listens) {
        if (!listen.providerId.empty()) {
            if (eventIds.contains(listen.providerId)) continue;
            eventIds.insert(listen.providerId);
        }
        ListenHistoryStore::ImportedListen row;
        row.source = ListenHistoryStore::ListenBrainz;
        row.listenedAtSecs = listen.listenedAtSecs;
        row.title = listen.title;
        row.artist = listen.artist;
        row.album = listen.album;
        row.mbRecordingId = listen.mbRecordingId;
        row.matchedTrackPath = matchTrackPath(m_index, listen.mbRecordingId, listen.artist, listen.title);
        row.providerRow = !listen.providerId.empty()
            ? ("id:" + listen.providerId)
            : ("row:" + toLowerHex(listen.fingerprint) + ":" + std::to_string(++duplicates[listen.fingerprint]));
        row.providerAccount = m_username;
        row.providerEvidence = listen.evidence;
        rows.push_back(std::move(row));
    }
    const int processed = static_cast<int>(page.listens.size());
    if (m_delivery && !rows.empty()) {
        publishPage(std::move(rows), [this, processed, cursor = page.oldestListenedAt, full, nextDelay](int inserted) {
            finishListenBrainzPage(processed, inserted, cursor, full, nextDelay);
        });
    } else {
        const int inserted = m_history ? m_history->recordImportedListens(rows) : 0;
        if (inserted < 0) {
            finishFailed(m_history->lastError());
            return;
        }
        finishListenBrainzPage(processed, inserted, page.oldestListenedAt, full, nextDelay);
    }
}

void ScrobbleBackfill::finishListenBrainzPage(int processed, int insertedThisPage, std::int64_t cursor,
                                              bool full, int nextDelay)
{
    m_processed += processed;
    m_inserted += insertedThisPage;

    // max_ts is exclusive. Include the oldest second of a full page in the
    // next request and advance only when the timestamp cursor can move back.
    const auto next = full ? cursor + 1 : cursor;
    if (m_lbCursor > 0 && next >= m_lbCursor) {
        // A full page of listens from the second right before the cursor cannot
        // move it, so all listens of that second have to fit on one page. The
        // larger page holds the stored listens again, which adds them only once.
        if (full && m_lbPageSize < kMaxListensPerPage) {
            m_lbPageSize = kMaxListensPerPage;
            m_processed -= processed;
            m_lbInsertedBeforeRepeat = insertedThisPage;
            m_timer.start(nextDelay);
            return;
        }
        finishFailed("The ListenBrainz page cannot advance past this timestamp");
        return;
    }
    if (!setMetaValue(OldestTsMetaKey, std::to_string(next))) {
        finishFailed(m_delivery ? m_delivery->lastError() : m_history->lastError());
        return;
    }
    m_lbCursor = next;
    m_lbPageSize = kListensPerPage;
    insertedThisPage += std::exchange(m_lbInsertedBeforeRepeat, 0);
    progress(ListenHistoryStore::ListenBrainz, m_processed, m_inserted, m_lbCursor, m_lbTotalListens);

    // Incremental refresh may stop once it reaches a full page of known history.
    if (m_lbEarlyStopAllowed && insertedThisPage == 0 && processed >= kListensPerPage) {
        finishListenBrainzImport(true);
        return;
    }

    m_timer.start(nextDelay);
}

void ScrobbleBackfill::finishListenBrainzImport(bool reachedKnownHistory)
{
    if (!setMetaValue(CompletedMetaKey, std::to_string(currentWallSecs()))
        || !setMetaValue(OldestTsMetaKey, {})) {
        finishFailed(m_delivery ? m_delivery->lastError() : m_history->lastError());
        return;
    }
    const int processed = m_processed;
    const int inserted = m_inserted;
    const std::int64_t total = m_lbTotalListens;
    endJob();
    const std::string message = reachedKnownHistory
        ? ("imported " + std::to_string(inserted) + " observations (reached known history)")
        : ("imported " + std::to_string(inserted) + " observations");
    finished(ListenHistoryStore::ListenBrainz, processed, inserted, total, message);
}

// --- Last.fm -------------------------------------------------------------

void ScrobbleBackfill::startLastFmCountSync(const std::string &apiKey, const std::string &username,
                                            const StoreFile &history, const LibraryIndex &index)
{
    if (m_job != Job::None) {
        failed(ListenHistoryStore::LastFm, "backfill already running");
        return;
    }
    const std::string trimmedKey = muzaiten::native::trimUnicode(apiKey);
    const std::string trimmedUser = muzaiten::native::trimUnicode(username);
    if (trimmedKey.empty() || trimmedUser.empty()) {
        failed(ListenHistoryStore::LastFm, "missing Last.fm credentials");
        return;
    }
    beginJob(Job::LastFm, history);
    if (m_delivery ? !m_delivery->isOpen() : !m_history || !m_history->isOpen()) {
        finishFailed("history store unavailable");
        return;
    }
    m_apiKey = trimmedKey;
    m_username = trimmedUser;
    m_index = index;
    m_lfPage = 1;
    m_lfTotalPages = 0;
    requestLastFmPage();
}

void ScrobbleBackfill::requestLastFmPage()
{
    std::string url = m_lastFmEndpoint;
    url += (url.find('?') == std::string::npos) ? '?' : '&';
    url += "method=user.gettoptracks"
           "&user=" + encodeQueryParam(m_username)
         + "&api_key=" + encodeQueryParam(m_apiKey)
         + "&period=overall"
         + "&limit=" + std::to_string(kTopTracksPerPage)
         + "&page=" + std::to_string(m_lfPage)
         + "&format=json";

    muzaiten::native::HttpRequest request;
    request.method = "GET";
    request.url = std::move(url);
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Accept", "application/json"});

    sendGet(std::move(request), [this](const muzaiten::native::HttpResponse &resp) {
        handleLastFmPage(resp);
    });
}

void ScrobbleBackfill::handleLastFmPage(const muzaiten::native::HttpResponse &resp)
{
    const bool networkOk = resp.ok();
    const int httpStatus = resp.statusCode;
    // Read body on healthy replies and HTTP error responses (Last.fm sends JSON
    // error envelopes on HTTP 4xx); skip body on transport aborts.
    const std::string_view body = (resp.transportOk() && (networkOk || httpStatus >= 400) && !resp.body.empty())
        ? std::string_view(reinterpret_cast<const char *>(resp.body.data()), resp.body.size())
        : std::string_view{};
    // Never log or surface raw transport error strings or URLs containing api_key.
    const std::string errorText = resp.timedOut
        ? std::string("network error timeout")
        : ("network error " + std::to_string(resp.curlErrorCode));

    if (m_aborting) {
        finishFailed("aborted");
        return;
    }

    const BackfillParse::LastFmTopTracksPage page = !body.empty()
        ? BackfillParse::parseLastFmTopTracks(body)
        : BackfillParse::LastFmTopTracksPage();
    if (!networkOk || !page.ok) {
        std::string problem = "HTTP " + std::to_string(httpStatus) + ", " + errorText;
        if (page.errorCode != 0) {
            std::string safeMessage = page.errorMessage;
            if (!m_apiKey.empty()) {
                replaceAll(safeMessage, m_apiKey, "[redacted]");
            }
            problem = "Last.fm error " + std::to_string(page.errorCode) + ": " + safeMessage;
            // Any other service error (bad key, no such user) is terminal.
            if (!isTemporaryLastFmError(page.errorCode)) {
                finishFailed(problem);
                return;
            }
        }
        if (m_pageRetries < kMaxPageRetries) {
            const int delay = retryDelayMs(m_pageRetries++);
            muzaiten::native::logWarn("muzaiten.backfill",
                muzaiten::native::formatLogString(
                    "Last.fm page failed (%s); retry in %d ms", problem.c_str(), delay));
            m_timer.start(delay);
            return;
        }
        finishFailed("Last.fm sync failed after " + std::to_string(kMaxPageRetries)
                     + " retries (last: " + problem + ")");
        return;
    }
    m_pageRetries = 0;
    m_lfTotalPages = std::max(m_lfTotalPages, page.totalPages);

    const std::int64_t now = currentWallSecs();
    std::vector<ListenHistoryStore::PlaycountBaseline> rows;
    rows.reserve(page.tracks.size());
    for (const BackfillParse::LastFmTrack &track : page.tracks) {
        ListenHistoryStore::PlaycountBaseline baseline;
        baseline.source = ListenHistoryStore::LastFm;
        baseline.artist = track.artist;
        baseline.title = track.title;
        baseline.mbRecordingId = track.mbRecordingId;
        baseline.matchedTrackPath = matchTrackPath(m_index, track.mbRecordingId, track.artist, track.title);
        baseline.count = track.count;
        baseline.syncedAtSecs = now;
        rows.push_back(std::move(baseline));
    }
    const int processed = static_cast<int>(rows.size());
    if (m_delivery && processed) {
        publishPage(std::move(rows), [this, processed, now](int inserted) { finishLastFmPage(processed, inserted, now); });
    } else {
        int inserted = 0;
        if (!rows.empty() && m_history) {
            const bool batched = m_history->beginBatch();
            for (const auto &baseline : rows) {
                if (m_history->upsertPlaycountBaseline(baseline)) ++inserted;
            }
            if (batched && !m_history->commitBatch()) {
                m_history->rollbackBatch();
                finishFailed(m_history->lastError());
                return;
            }
        }
        finishLastFmPage(processed, inserted, now);
    }
}

void ScrobbleBackfill::finishLastFmPage(int processed, int inserted, std::int64_t now)
{
    m_processed += processed;
    m_inserted += inserted;
    progress(ListenHistoryStore::LastFm, m_processed, m_inserted, 0, 0);

    // Done when the last page was reached (or the page carried no tracks).
    if (processed == 0 || (m_lfTotalPages > 0 && m_lfPage >= m_lfTotalPages)) {
        setMetaValue(LastFmSyncedMetaKey, std::to_string(now));
        const std::string source = sourceName();
        const int totalProcessed = m_processed;
        const int totalInserted = m_inserted;
        endJob();
        finished(source, totalProcessed, totalInserted, 0,
                 "synced " + std::to_string(totalInserted) + " playcount baselines");
        return;
    }

    ++m_lfPage;
    m_timer.start(kMinRequestGapMs);
}
