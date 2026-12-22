#include "authority/AuthorityClient.h"

#include "core/Version.h"
#include "features/AudioFingerprint.h"
#include "musicdata/ReaderRules.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <cmath>
#include <set>

namespace muzaiten::authority {
namespace {

using namespace Qt::StringLiterals;

QString defaultUserAgent()
{
    const QByteArray env = qgetenv("MUZAITEN_AUTHORITY_USER_AGENT");
    if (!env.isEmpty()) {
        return QString::fromUtf8(env);
    }
    return QStringLiteral("Muzaiten/%1 (+https://11xx.org/muzaiten)")
        .arg(QString::fromLatin1(muzaiten::buildVersion));
}

bool isValidUuid(const QString &value)
{
    static const QRegularExpression shape(u"\\A[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}\\z"_s);
    return shape.match(value).hasMatch() && value != u"00000000-0000-0000-0000-000000000000"_s;
}

void throttle(std::chrono::steady_clock::time_point &lastRequest, int minIntervalMs)
{
    if (minIntervalMs <= 0) return;
    const auto now = std::chrono::steady_clock::now();
    if (lastRequest != std::chrono::steady_clock::time_point{}) {
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastRequest).count();
        if (elapsedMs >= 0 && elapsedMs < minIntervalMs) {
            QThread::msleep(static_cast<unsigned long>(minIntervalMs - elapsedMs));
        }
    }
    lastRequest = std::chrono::steady_clock::now();
}

struct HttpResponse {
    int statusCode = 0;
    QByteArray body;
    QString etag;
    int retryAfterMs = -1;
    QString networkError;
};

HttpResponse sendSyncRequest(QNetworkAccessManager &nam, const QNetworkRequest &request,
    const QByteArray *postBody, int timeoutMs)
{
    constexpr qsizetype kMaxResponseBytes = 16 * 1024 * 1024;
    HttpResponse out;
    QNetworkReply *reply = postBody != nullptr ? nam.post(request, *postBody) : nam.get(request);
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    bool timedOut = false;
    bool oversized = false;
    QObject::connect(&timer, &QTimer::timeout, &loop, [&] {
        timedOut = true;
        reply->abort();
        loop.quit();
    });
    QObject::connect(reply, &QNetworkReply::readyRead, &loop, [&] {
        if (oversized) return;
        const QByteArray chunk = reply->read(kMaxResponseBytes - out.body.size() + 1);
        if (out.body.size() + chunk.size() > kMaxResponseBytes) {
            oversized = true;
            out.body.clear();
            reply->abort();
            loop.quit();
            return;
        }
        out.body.append(chunk);
    });
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    timer.start(std::max(1000, timeoutMs));
    loop.exec();
    timer.stop();

    out.statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (!oversized && reply->bytesAvailable() > 0) {
        const QByteArray tail = reply->read(kMaxResponseBytes - out.body.size() + 1);
        if (out.body.size() + tail.size() > kMaxResponseBytes) {
            oversized = true;
            out.body.clear();
        } else {
            out.body.append(tail);
        }
    }
    const QByteArray etagHeader = reply->rawHeader("ETag");
    if (!etagHeader.isEmpty()) {
        out.etag = QString::fromUtf8(etagHeader).trimmed();
    }
    const QByteArray retryHeader = reply->rawHeader("Retry-After");
    if (!retryHeader.isEmpty()) {
        bool ok = false;
        const double seconds = QString::fromLatin1(retryHeader).trimmed().toDouble(&ok);
        if (ok && std::isfinite(seconds) && seconds >= 0.0) {
            out.retryAfterMs = static_cast<int>(std::llround(std::min(seconds, 60.0) * 1000.0));
        }
    }
    if (oversized) {
        out.networkError = QStringLiteral("HTTP response exceeded maximum size limit");
    } else if (timedOut) {
        out.networkError = QStringLiteral("HTTP request timed out");
    } else if (reply->error() != QNetworkReply::NoError && out.statusCode == 0) {
        out.networkError = reply->errorString();
    }
    reply->deleteLater();
    return out;
}

bool parseMusicBrainzRecordingPayload(
    const QByteArray &jsonBytes,
    const std::string &requestedKey,
    const QString &requestedUuid,
    MusicBrainzResolution &result)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return false;
    }
    const QJsonObject obj = doc.object();
    const QString returnedUuid = obj.value(u"id"_s).toString().trimmed().toLower();
    if (!isValidUuid(returnedUuid)) {
        return false;
    }
    const std::string resolvedKey = "musicbrainz-recording:" + returnedUuid.toStdString();
    result.outcome = (returnedUuid == requestedUuid) ? "same" : "redirect";
    result.resolved = resolvedKey;

    domain::AuthorityRecordingMetadata meta;
    const QString title = obj.value(u"title"_s).toString().trimmed();
    if (!title.isEmpty()) {
        meta.title = title.toStdString();
    }
    const qint64 lengthMs = obj.value(u"length"_s).toInteger(0);
    if (lengthMs > 0) {
        meta.durationMs = static_cast<std::uint64_t>(lengthMs);
    }
    std::set<std::string> isrcSet;
    const QJsonArray isrcs = obj.value(u"isrcs"_s).toArray();
    for (const auto &entry : isrcs) {
        const QString raw = entry.toString().trimmed();
        if (raw.isEmpty()) continue;
        if (const auto canonical = musicdata::normalizeIdentifier("isrc:" + raw.toStdString(), false)) {
            isrcSet.insert(*canonical);
        }
    }
    meta.isrcs.assign(isrcSet.begin(), isrcSet.end());
    if (meta.title || meta.durationMs || !meta.isrcs.empty()) {
        result.metadata = std::move(meta);
    }
    Q_UNUSED(requestedKey);
    return true;
}

void writeCacheFile(const QString &path, const QByteArray &bytes)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return;
    if (file.write(bytes) == bytes.size()) {
        file.commit();
    }
}

QByteArray readCacheFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return file.readAll();
}

} // namespace

AuthorityClient::AuthorityClient() = default;
AuthorityClient::~AuthorityClient() = default;

std::optional<std::string> AuthorityClient::normalizeMusicBrainzRecordingKey(std::string_view input)
{
    std::string trimmed = QString::fromUtf8(input.data(), static_cast<qsizetype>(input.size()))
        .trimmed().toStdString();
    if (trimmed.empty()) return std::nullopt;
    if (!trimmed.contains(':')) {
        trimmed = "musicbrainz-recording:" + trimmed;
    }
    const auto normalized = musicdata::normalizeIdentifier(trimmed, false);
    if (!normalized || !normalized->starts_with("musicbrainz-recording:")) {
        return std::nullopt;
    }
    return normalized;
}

MusicBrainzResolution AuthorityClient::resolveMusicBrainzRecording(
    std::string_view canonicalOrUuid,
    const MusicBrainzConfig &config)
{
    MusicBrainzResolution result;
    const auto normalized = normalizeMusicBrainzRecordingKey(canonicalOrUuid);
    if (!normalized) {
        result.outcome = "unavailable";
        result.detail = QStringLiteral("Invalid MusicBrainz recording identifier");
        return result;
    }
    result.requested = *normalized;
    const QString uuid = QString::fromStdString(normalized->substr(std::string_view("musicbrainz-recording:").size()));

    QString cacheJsonPath;
    QString cacheEtagPath;
    QString cachedEtag;
    if (!config.cacheDir.isEmpty()) {
        QDir().mkpath(config.cacheDir);
        const QString base = QDir(config.cacheDir).filePath(u"mb-recording-"_s + uuid);
        cacheJsonPath = base + u".json"_s;
        cacheEtagPath = base + u".etag"_s;
        cachedEtag = QString::fromUtf8(readCacheFile(cacheEtagPath)).trimmed();
    }

    QString urlText = config.baseUrl;
    while (urlText.endsWith(u'/')) urlText.chop(1);
    QUrl url(urlText + u"/recording/"_s + uuid);
    QUrlQuery query;
    query.addQueryItem(u"fmt"_s, u"json"_s);
    query.addQueryItem(u"inc"_s, u"isrcs+artist-credits"_s);
    url.setQuery(query);

    QNetworkAccessManager nam;
    const QString ua = config.userAgent.isEmpty() ? defaultUserAgent() : config.userAgent;

    const int attempts = std::max(1, config.maxRetries + 1);
    bool repairedCacheMiss = false;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        throttle(m_lastMbRequest, config.minIntervalMs);

        QNetworkRequest request(url);
        request.setHeader(QNetworkRequest::UserAgentHeader, ua);
        request.setRawHeader("Accept", "application/json");
        if (!cachedEtag.isEmpty() && !cacheJsonPath.isEmpty() && QFile::exists(cacheJsonPath)) {
            request.setRawHeader("If-None-Match", cachedEtag.toUtf8());
        }

        const HttpResponse response = sendSyncRequest(nam, request, nullptr, config.timeoutMs);
        result.httpStatus = response.statusCode;

        if (response.statusCode == 304 && !cacheJsonPath.isEmpty()) {
            const QByteArray cachedBody = readCacheFile(cacheJsonPath);
            if (!cachedBody.isEmpty()
                && parseMusicBrainzRecordingPayload(cachedBody, result.requested, uuid, result)) {
                result.fromCache = true;
                return result;
            }
            // Corrupt or missing cached body: drop ETag and retry once without burning retry budget.
            cachedEtag.clear();
            if (!repairedCacheMiss) {
                repairedCacheMiss = true;
                --attempt;
            }
            continue;
        }

        if (response.statusCode == 200) {
            if (!parseMusicBrainzRecordingPayload(response.body, result.requested, uuid, result)) {
                result.outcome = "unavailable";
                result.detail = QStringLiteral("Malformed MusicBrainz recording JSON payload");
                return result;
            }
            if (!cacheJsonPath.isEmpty()) {
                writeCacheFile(cacheJsonPath, response.body);
                if (!response.etag.isEmpty()) {
                    writeCacheFile(cacheEtagPath, response.etag.toUtf8());
                }
            }
            return result;
        }

        if (response.statusCode == 404) {
            result.outcome = "not-found";
            result.resolved.reset();
            return result;
        }

        const bool retryable = response.statusCode == 429 || response.statusCode == 503 || response.statusCode == 502;
        if (retryable && attempt + 1 < attempts) {
            ++result.retries;
            const int backoffMs = response.retryAfterMs >= 0
                ? std::min(response.retryAfterMs, 5000)
                : std::min(250 * (1 << attempt), 4000);
            if (backoffMs > 0) {
                QThread::msleep(static_cast<unsigned long>(backoffMs));
            }
            continue;
        }

        result.outcome = "unavailable";
        result.resolved.reset();
        result.detail = !response.networkError.isEmpty()
            ? response.networkError
            : QStringLiteral("MusicBrainz HTTP %1").arg(response.statusCode);
        return result;
    }

    result.outcome = "unavailable";
    result.resolved.reset();
    return result;
}

std::expected<AcoustIdLookupResult, QString> AuthorityClient::lookupAcoustId(
    std::span<const std::uint8_t> rawFingerprint,
    std::uint64_t durationMs,
    std::uint32_t algorithm,
    const AcoustIdConfig &config)
{
    if (config.apiKey.trimmed().isEmpty()) {
        return std::unexpected(QStringLiteral(
            "AcoustID lookup is opt-in and requires an API key (--api-key or MUZAITEN_ACOUSTID_API_KEY)"));
    }
    const auto encodedFp = features::encodeForAcoustId(rawFingerprint, algorithm);
    if (!encodedFp) {
        return std::unexpected(encodedFp.error());
    }
    const qint64 durationSec = std::max<qint64>(1, static_cast<qint64>(std::llround(static_cast<double>(durationMs) / 1000.0)));

    throttle(m_lastAcoustIdRequest, config.minIntervalMs);

    QUrlQuery form;
    form.addQueryItem(u"client"_s, config.apiKey.trimmed());
    form.addQueryItem(u"duration"_s, QString::number(durationSec));
    form.addQueryItem(u"fingerprint"_s, *encodedFp);
    form.addQueryItem(u"meta"_s, u"recordings"_s);
    const QByteArray payload = form.toString(QUrl::FullyEncoded).toUtf8();

    QNetworkAccessManager nam;
    QNetworkRequest request(QUrl(config.baseUrl));
    request.setHeader(QNetworkRequest::UserAgentHeader,
        config.userAgent.isEmpty() ? defaultUserAgent() : config.userAgent);
    request.setHeader(QNetworkRequest::ContentTypeHeader, u"application/x-www-form-urlencoded"_s);
    request.setRawHeader("Accept", "application/json");

    const HttpResponse response = sendSyncRequest(nam, request, &payload, config.timeoutMs);
    if (!response.networkError.isEmpty()) {
        return std::unexpected(response.networkError);
    }
    if (response.statusCode != 200) {
        return std::unexpected(QStringLiteral("AcoustID HTTP %1").arg(response.statusCode));
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(response.body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return std::unexpected(QStringLiteral("Malformed AcoustID JSON response"));
    }
    const QJsonObject obj = doc.object();
    if (obj.value(u"status"_s).toString() != u"ok"_s) {
        const QString msg = obj.value(u"error"_s).toObject().value(u"message"_s).toString();
        return std::unexpected(msg.isEmpty() ? QStringLiteral("AcoustID lookup returned error") : msg);
    }

    AcoustIdLookupResult out;
    out.httpStatus = response.statusCode;
    std::set<std::string> acoustTracks;
    std::set<std::string> mbids;

    for (const auto &item : obj.value(u"results"_s).toArray()) {
        const QJsonObject resObj = item.toObject();
        const double score = resObj.value(u"score"_s).toDouble(0.0);
        if (score < config.minScore) continue;
        out.bestScore = std::max(out.bestScore, score);
        const QString trackUuid = resObj.value(u"id"_s).toString().trimmed().toLower();
        if (isValidUuid(trackUuid)) {
            acoustTracks.insert("acoustid/track:" + trackUuid.toStdString());
        }
        for (const auto &recItem : resObj.value(u"recordings"_s).toArray()) {
            const QString recUuid = recItem.toObject().value(u"id"_s).toString().trimmed().toLower();
            if (isValidUuid(recUuid)) {
                mbids.insert("musicbrainz-recording:" + recUuid.toStdString());
            }
        }
    }

    out.acoustIdTracks.assign(acoustTracks.begin(), acoustTracks.end());
    out.recordingMbids.assign(mbids.begin(), mbids.end());
    return out;
}

} // namespace muzaiten::authority
