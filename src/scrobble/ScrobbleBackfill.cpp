#include "scrobble/ScrobbleBackfill.h"

#include "scrobble/BackfillParse.h"

#include "core/FoldKey.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Log.h"

#include <QSet>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>

namespace {

constexpr int kListensPerPage = 100;
constexpr int kTopTracksPerPage = 1000;
// Floor between any two requests, regardless of what the service reports.
constexpr int kMinRequestGapMs = 1100;
constexpr int kMaxPageRetries = 3;
const QString listenBrainzAccountKey = QStringLiteral("backfill.listenbrainz.account");

qint64 currentWallSecs() noexcept
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string encodeQueryParam(const QString &value)
{
    const QByteArray utf8 = value.toUtf8();
    return muzaiten::native::urlEncodeComponent(
        std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
}

} // namespace

const QString ScrobbleBackfill::OldestTsMetaKey = QStringLiteral("backfill.listenbrainz.oldest_ts");
const QString ScrobbleBackfill::CanceledMetaKey = QStringLiteral("backfill.listenbrainz.canceled");
const QString ScrobbleBackfill::CompletedMetaKey = QStringLiteral("backfill.listenbrainz.completed_at");
const QString ScrobbleBackfill::LastFmSyncedMetaKey = QStringLiteral("backfill.lastfm.synced_at");

bool ScrobbleBackfill::clearCompletedMarker(ListenHistoryStore &history, const QString &service)
{
    const QString normalized = service.trimmed().toLower();
    if (normalized == QLatin1String("listenbrainz")) {
        // Only the completed marker gates the early-stop optimization; leave the
        // oldest-ts cursor alone so an interrupted (not completed) run still resumes.
        history.setMetaValue(CompletedMetaKey, QString());
        return true;
    }
    if (normalized == QLatin1String("lastfm")) {
        history.setMetaValue(LastFmSyncedMetaKey, QString());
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

QString ScrobbleBackfill::foldedArtistTitleKey(const QString &artist, const QString &title)
{
    return FoldKey::fold(artist) + QLatin1Char('\n') + FoldKey::fold(title);
}

QString ScrobbleBackfill::matchTrackPath(const LibraryIndex &index, const QString &mbRecordingId,
                                         const QString &artist, const QString &title)
{
    if (!mbRecordingId.isEmpty()) {
        const auto it = index.byRecordingMbid.constFind(mbRecordingId);
        if (it != index.byRecordingMbid.constEnd()) {
            return it.value();
        }
    }
    const auto it = index.byArtistTitle.constFind(foldedArtistTitleKey(artist, title));
    return it != index.byArtistTitle.constEnd() ? it.value() : QString();
}

void ScrobbleBackfill::setEndpoints(QString listenBrainz, QString lastFm)
{
    m_listenBrainzEndpoint = std::move(listenBrainz);
    m_lastFmEndpoint = std::move(lastFm);
}

void ScrobbleBackfill::selectHistory(ScrobbleDeliveryPath delivery, PublishPage publish)
{
    m_deliveryPath = std::move(delivery);
    m_publish = std::move(publish);
}

QString ScrobbleBackfill::metaValue(const QString &key) const
{
    return m_delivery ? m_delivery->metaValue(key) : m_history->metaValue(key);
}

bool ScrobbleBackfill::setMetaValue(const QString &key, const QString &value)
{
    return m_delivery ? m_delivery->setMetaValue(key, value) : m_history->setMetaValue(key, value);
}

void ScrobbleBackfill::publishPage(Observations rows, std::function<void(int)> completed)
{
    m_publish(m_username, std::move(rows), [this, id = m_jobId, completed = std::move(completed)](int count, QString error) {
        if (id != m_jobId || m_job == Job::None) return;
        if (m_aborting || !scrobbleCurrent(m_permit)) {
            finishFailed(QStringLiteral("aborted"));
        } else if (!error.isEmpty()) {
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
    if (!m_deliveryPath.isEmpty()) m_delivery = std::make_unique<ScrobbleDeliveryStore>(m_deliveryPath);
    else m_history = history.isEmpty() ? nullptr : std::make_unique<ListenHistoryStore>(QString::fromStdString(history.path()));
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

QString ScrobbleBackfill::sourceName() const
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

void ScrobbleBackfill::finishFailed(const QString &message)
{
    const QString source = sourceName();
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
        remaining = QString::fromLatin1(
            remHeader->data(), static_cast<qsizetype>(remHeader->size())).trimmed().toInt(&haveRemaining);
    }
    bool haveReset = false;
    qint64 resetIn = 0;
    if (const auto resetHeader = response.header("X-RateLimit-Reset-In")) {
        resetIn = QString::fromLatin1(
            resetHeader->data(), static_cast<qsizetype>(resetHeader->size())).trimmed().toLongLong(&haveReset);
    }
    // Out of budget for this window: wait the clamped reset interval.
    if (haveRemaining && remaining <= 0 && haveReset && resetIn > 0) {
        constexpr qint64 kMaxResetSecs = 86400;
        const qint64 clampedSecs = std::min(resetIn, kMaxResetSecs);
        delay = std::max(delay, static_cast<int>((clampedSecs + 1) * 1000));
    }
    return delay;
}

void ScrobbleBackfill::sendGet(muzaiten::native::HttpRequest request,
                               std::function<void(const muzaiten::native::HttpResponse &)> handler)
{
    const quint64 jobId = m_jobId;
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
        finishFailed(QStringLiteral("aborted"));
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
    finishFailed(QStringLiteral("aborted"));
}

// --- ListenBrainz --------------------------------------------------------

void ScrobbleBackfill::startListenBrainzImport(const QString &token, const StoreFile &history,
                                               const LibraryIndex &index, ScrobblePermit permit)
{
    if (!scrobbleCurrent(permit)) {
        failed(ListenHistoryStore::ListenBrainz, QStringLiteral("aborted"));
        return;
    }
    if (m_job != Job::None) {
        failed(ListenHistoryStore::ListenBrainz, QStringLiteral("backfill already running"));
        return;
    }
    if (token.trimmed().isEmpty()) {
        failed(ListenHistoryStore::ListenBrainz, QStringLiteral("missing ListenBrainz token"));
        return;
    }
    beginJob(Job::ListenBrainz, history);
    if (m_delivery ? !m_delivery->isOpen() : !m_history || !m_history->isOpen()) {
        finishFailed(QStringLiteral("history store unavailable"));
        return;
    }
    m_permit = std::move(permit);
    m_token = token.trimmed();
    m_index = index;
    // Resume from a prior interrupted run if a cursor persists; otherwise start
    // from now. A previously completed import may stop early once it pages into
    // already-imported history.
    m_lbCursor = metaValue(OldestTsMetaKey).toLongLong();
    m_lbEarlyStopAllowed = !metaValue(CompletedMetaKey).isEmpty();
    validateListenBrainzToken();
}

void ScrobbleBackfill::validateListenBrainzToken()
{
    muzaiten::native::HttpRequest request;
    request.method = "GET";
    request.url = (m_listenBrainzEndpoint + QStringLiteral("/validate-token")).toStdString();
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + m_token.toStdString()});
    const ScrobblePermit permit = m_permit;
    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };

    sendGet(std::move(request), [this](const muzaiten::native::HttpResponse &resp) {
        const bool networkOk = resp.ok();
        const QByteArray body = (networkOk && !resp.body.empty())
            ? QByteArray(reinterpret_cast<const char *>(resp.body.data()),
                         static_cast<qsizetype>(resp.body.size()))
            : QByteArray();
        if (m_aborting || !scrobbleCurrent(m_permit)) {
            finishFailed(QStringLiteral("aborted"));
            return;
        }
        if (!networkOk) {
            finishFailed(QStringLiteral("token validation failed: network error"));
            return;
        }
        const BackfillParse::TokenValidation validation = BackfillParse::parseTokenValidation(body);
        if (!validation.valid || validation.username.isEmpty() || validation.username.contains(m_token)) {
            finishFailed(QStringLiteral("ListenBrainz token was rejected"));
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
    request.url = m_listenBrainzEndpoint.toStdString() + "/user/" + encodeQueryParam(m_username) + "/listen-count";
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + m_token.toStdString()});
    const ScrobblePermit permit = m_permit;
    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };

    sendGet(std::move(request), [this](const muzaiten::native::HttpResponse &resp) {
        const bool networkOk = resp.ok();
        const QByteArray body = (networkOk && !resp.body.empty())
            ? QByteArray(reinterpret_cast<const char *>(resp.body.data()),
                         static_cast<qsizetype>(resp.body.size()))
            : QByteArray();
        if (m_aborting || !scrobbleCurrent(m_permit)) {
            finishFailed(QStringLiteral("aborted"));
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
        finishFailed(QStringLiteral("aborted"));
        return;
    }
    std::string url = m_listenBrainzEndpoint.toStdString()
        + "/user/" + encodeQueryParam(m_username)
        + "/listens?count=" + std::to_string(kListensPerPage);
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
    request.headers.push_back({"Authorization", "Token " + m_token.toStdString()});
    const ScrobblePermit permit = m_permit;
    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };

    sendGet(std::move(request), [this](const muzaiten::native::HttpResponse &resp) {
        handleListenBrainzPage(resp);
    });
}

void ScrobbleBackfill::handleListenBrainzPage(const muzaiten::native::HttpResponse &resp)
{
    const bool networkOk = resp.ok();
    const QByteArray body = (networkOk && !resp.body.empty())
        ? QByteArray(reinterpret_cast<const char *>(resp.body.data()),
                     static_cast<qsizetype>(resp.body.size()))
        : QByteArray();
    const int httpStatus = resp.statusCode;
    const QString errorText = resp.timedOut
        ? QStringLiteral("timeout")
        : QString::number(resp.curlErrorCode);
    const int nextDelay = rateLimitDelayMs(resp);

    if (m_aborting || !scrobbleCurrent(m_permit)) {
        finishFailed(QStringLiteral("aborted"));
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
            setMetaValue(OldestTsMetaKey, QString::number(m_lbCursor));
            finishFailed(QStringLiteral("ListenBrainz import rate-limited after %1 retries (HTTP 429)")
                             .arg(kMaxRateLimitRetries));
            return;
        }
        // Persist the cursor so the next run resumes; retry with backoff first.
        if (m_pageRetries < kMaxPageRetries) {
            const int delay = retryDelayMs(m_pageRetries++);
            muzaiten::native::logWarn("muzaiten.backfill",
                muzaiten::native::formatLogString(
                    "ListenBrainz page failed (HTTP %d, %s); retry in %d ms",
                    httpStatus, qPrintable(errorText), delay));
            m_timer.start(delay);
            return;
        }
        setMetaValue(OldestTsMetaKey, QString::number(m_lbCursor));
        finishFailed(QStringLiteral("ListenBrainz import failed after %1 retries (last: HTTP %2, %3)")
                         .arg(kMaxPageRetries).arg(httpStatus).arg(errorText));
        return;
    }
    m_pageRetries = 0;
    m_rateLimitRetries = 0;

    if (page.received == 0) {
        finishListenBrainzImport(false);
        return;
    }
    if (page.oldestListenedAt == 0) {
        finishFailed(QStringLiteral("The ListenBrainz page contains no usable timestamp"));
        return;
    }

    QList<ListenHistoryStore::ImportedListen> rows;
    rows.reserve(page.listens.size());
    QHash<QByteArray, int> duplicates;
    QSet<QString> eventIds;
    const bool full = page.received >= kListensPerPage;
    for (const BackfillParse::ListenBrainzListen &listen : page.listens) {
        if (!listen.providerId.isEmpty()) {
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
        row.providerRow = !listen.providerId.isEmpty()
            ? QStringLiteral("id:") + listen.providerId
            : QStringLiteral("row:%1:%2").arg(QString::fromLatin1(listen.fingerprint.toHex()))
                .arg(++duplicates[listen.fingerprint]);
        row.providerAccount = m_username;
        row.providerEvidence = listen.evidence;
        rows.push_back(std::move(row));
    }
    const int processed = static_cast<int>(page.listens.size());
    if (m_delivery && !rows.isEmpty()) {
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

void ScrobbleBackfill::finishListenBrainzPage(int processed, int insertedThisPage, qint64 cursor,
                                               bool full, int nextDelay)
{
    m_processed += processed;
    m_inserted += insertedThisPage;

    // max_ts is exclusive. Include the oldest second of a full page in the
    // next request and advance only when the timestamp cursor can move back.
    const auto next = full ? cursor + 1 : cursor;
    if (m_lbCursor > 0 && next >= m_lbCursor) {
        finishFailed(QStringLiteral("The ListenBrainz page cannot advance past this timestamp"));
        return;
    }
    if (!setMetaValue(OldestTsMetaKey, QString::number(next))) {
        finishFailed(m_delivery ? m_delivery->lastError() : m_history->lastError());
        return;
    }
    m_lbCursor = next;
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
    if (!setMetaValue(CompletedMetaKey, QString::number(currentWallSecs()))
        || !setMetaValue(OldestTsMetaKey, {})) {
        finishFailed(m_delivery ? m_delivery->lastError() : m_history->lastError());
        return;
    }
    const int processed = m_processed;
    const int inserted = m_inserted;
    const qint64 total = m_lbTotalListens;
    endJob();
    const QString message = reachedKnownHistory ? QStringLiteral("imported %1 observations (reached known history)")
                                               : QStringLiteral("imported %1 observations");
    finished(ListenHistoryStore::ListenBrainz, processed, inserted, total, message.arg(inserted));
}

// --- Last.fm -------------------------------------------------------------

void ScrobbleBackfill::startLastFmCountSync(const QString &apiKey, const QString &username,
                                            const StoreFile &history, const LibraryIndex &index)
{
    if (m_job != Job::None) {
        failed(ListenHistoryStore::LastFm, QStringLiteral("backfill already running"));
        return;
    }
    if (apiKey.trimmed().isEmpty() || username.trimmed().isEmpty()) {
        failed(ListenHistoryStore::LastFm, QStringLiteral("missing Last.fm credentials"));
        return;
    }
    beginJob(Job::LastFm, history);
    if (m_delivery ? !m_delivery->isOpen() : !m_history || !m_history->isOpen()) {
        finishFailed(QStringLiteral("history store unavailable"));
        return;
    }
    m_apiKey = apiKey.trimmed();
    m_username = username.trimmed();
    m_index = index;
    m_lfPage = 1;
    m_lfTotalPages = 0;
    requestLastFmPage();
}

void ScrobbleBackfill::requestLastFmPage()
{
    std::string url = m_lastFmEndpoint.toStdString();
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
    const QByteArray body = (resp.transportOk() && (networkOk || httpStatus >= 400) && !resp.body.empty())
        ? QByteArray(reinterpret_cast<const char *>(resp.body.data()),
                     static_cast<qsizetype>(resp.body.size()))
        : QByteArray();
    // Never log or surface raw transport error strings or URLs containing api_key.
    const QString errorText = resp.timedOut
        ? QStringLiteral("network error timeout")
        : QStringLiteral("network error %1").arg(resp.curlErrorCode);

    if (m_aborting) {
        finishFailed(QStringLiteral("aborted"));
        return;
    }

    const BackfillParse::LastFmTopTracksPage page = !body.isEmpty()
        ? BackfillParse::parseLastFmTopTracks(body)
        : BackfillParse::LastFmTopTracksPage();
    if (!networkOk || !page.ok) {
        if (page.errorCode != 0) {
            // A service-level error (bad key, no such user) is terminal.
            QString safeMessage = page.errorMessage;
            if (!m_apiKey.isEmpty()) {
                safeMessage.replace(m_apiKey, QStringLiteral("[redacted]"));
            }
            finishFailed(QStringLiteral("Last.fm error %1: %2").arg(page.errorCode).arg(safeMessage));
            return;
        }
        if (m_pageRetries < kMaxPageRetries) {
            const int delay = retryDelayMs(m_pageRetries++);
            muzaiten::native::logWarn("muzaiten.backfill",
                muzaiten::native::formatLogString(
                    "Last.fm page failed (HTTP %d, %s); retry in %d ms",
                    httpStatus, qPrintable(errorText), delay));
            m_timer.start(delay);
            return;
        }
        finishFailed(QStringLiteral("Last.fm sync failed after %1 retries (last: HTTP %2, %3)")
                         .arg(kMaxPageRetries).arg(httpStatus).arg(errorText));
        return;
    }
    m_pageRetries = 0;
    m_lfTotalPages = std::max(m_lfTotalPages, page.totalPages);

    const qint64 now = currentWallSecs();
    QList<ListenHistoryStore::PlaycountBaseline> rows;
    for (const BackfillParse::LastFmTrack &track : page.tracks) {
        ListenHistoryStore::PlaycountBaseline baseline;
        baseline.source = ListenHistoryStore::LastFm;
        baseline.artist = track.artist;
        baseline.title = track.title;
        baseline.mbRecordingId = track.mbRecordingId;
        baseline.matchedTrackPath = matchTrackPath(m_index, track.mbRecordingId, track.artist, track.title);
        baseline.count = track.count;
        baseline.syncedAtSecs = now;
        rows.append(std::move(baseline));
    }
    const int processed = static_cast<int>(rows.size());
    if (m_delivery && processed) {
        publishPage(std::move(rows), [this, processed, now](int inserted) { finishLastFmPage(processed, inserted, now); });
    } else {
        int inserted = 0;
        if (!rows.isEmpty() && m_history) {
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

void ScrobbleBackfill::finishLastFmPage(int processed, int inserted, qint64 now)
{
    m_processed += processed;
    m_inserted += inserted;
    progress(ListenHistoryStore::LastFm, m_processed, m_inserted, 0, 0);

    // Done when the last page was reached (or the page carried no tracks).
    if (processed == 0 || (m_lfTotalPages > 0 && m_lfPage >= m_lfTotalPages)) {
        setMetaValue(LastFmSyncedMetaKey, QString::number(now));
        const QString source = sourceName();
        const int totalProcessed = m_processed;
        const int totalInserted = m_inserted;
        endJob();
        finished(source, totalProcessed, totalInserted, 0,
                      QStringLiteral("synced %1 playcount baselines").arg(totalInserted));
        return;
    }

    ++m_lfPage;
    m_timer.start(kMinRequestGapMs);
}
