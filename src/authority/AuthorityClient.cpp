#include "authority/AuthorityClient.h"

#include "core/Version.h"
#include "features/AudioFingerprint.h"
#include "musicdata/ReaderRules.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/HttpClient.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <thread>

namespace muzaiten::authority {
namespace {

std::string defaultUserAgent()
{
    if (const char *env = std::getenv("MUZAITEN_AUTHORITY_USER_AGENT"); env != nullptr && env[0] != '\0') {
        return std::string(env);
    }
    return std::string("Muzaiten/") + muzaiten::buildVersion + " (+https://11xx.org/muzaiten)";
}

bool isValidUuid(std::string_view value) noexcept
{
    if (value.size() != 36 || value == "00000000-0000-0000-0000-000000000000") {
        return false;
    }
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != '-') return false;
        } else {
            const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
            if (!hex) return false;
        }
    }
    return true;
}

void throttle(std::chrono::steady_clock::time_point &lastRequest, int minIntervalMs)
{
    if (minIntervalMs <= 0) return;
    const auto now = std::chrono::steady_clock::now();
    if (lastRequest != std::chrono::steady_clock::time_point{}) {
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastRequest).count();
        if (elapsedMs >= 0 && elapsedMs < minIntervalMs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(minIntervalMs - elapsedMs));
        }
    }
    lastRequest = std::chrono::steady_clock::now();
}

struct HttpResponse {
    int statusCode = 0;
    std::string body;
    std::string etag;
    int retryAfterMs = -1;
    std::string networkError;
    bool connectionLost = false;
};

// The longest pause that a lookup waits for. A service that asks for more is
// not asked again before its time.
constexpr int kMaxRetryDelayMs = 5000;

bool retryable(const HttpResponse &response, bool unreachable)
{
    if (response.connectionLost) return !unreachable;
    if (response.retryAfterMs > kMaxRetryDelayMs) return false;
    return response.statusCode == 429 || response.statusCode == 503 || response.statusCode == 502;
}

void waitBeforeRetry(const HttpResponse &response, int attempt)
{
    const int backoffMs = response.retryAfterMs >= 0
        ? response.retryAfterMs
        : std::min(250 * (1 << std::min(attempt, 10)), 4000);
    if (backoffMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(backoffMs));
    }
}

HttpResponse sendSyncRequest(native::EventLoop &loop, native::HttpClient &client,
    std::string_view url, std::string_view userAgent, const std::vector<native::HttpHeader> &headers,
    const std::string *postBody, int timeoutMs)
{
    constexpr size_t kMaxResponseBytes = 16 * 1024 * 1024;
    native::HttpRequest req;
    req.method = postBody != nullptr ? "POST" : "GET";
    req.url = std::string(url);
    req.userAgent = std::string(userAgent);
    req.headers = headers;
    if (postBody != nullptr && !postBody->empty()) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(postBody->data());
        req.body.assign(bytes, bytes + postBody->size());
    }
    const int effectiveTimeoutMs = std::max(1000, timeoutMs);
    req.timeout = std::chrono::milliseconds(effectiveTimeoutMs);
    req.connectTimeout = std::min(req.timeout, std::chrono::milliseconds(10000));
    req.redirectPolicy = native::RedirectPolicy::Safe;
    req.maxResponseBytes = kMaxResponseBytes;

    native::HttpResponse nativeResp;
    client.send(std::move(req), [&](native::HttpResponse resp) {
        nativeResp = std::move(resp);
        loop.quit();
    });
    loop.run();

    HttpResponse out;
    out.statusCode = nativeResp.statusCode;
    if (!nativeResp.body.empty()) {
        out.body.assign(
            reinterpret_cast<const char *>(nativeResp.body.data()),
            nativeResp.body.size());
    }
    if (const auto etagHeader = nativeResp.header("ETag")) {
        out.etag = std::string(native::trim(*etagHeader));
    }
    if (const auto retryHeader = nativeResp.header("Retry-After")) {
        const std::string_view trimmed = native::trim(*retryHeader);
        double seconds = 0.0;
        const auto parsed = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), seconds);
        if (parsed.ec == std::errc{} && parsed.ptr == trimmed.data() + trimmed.size()
            && std::isfinite(seconds) && seconds >= 0.0) {
            out.retryAfterMs = static_cast<int>(std::llround(std::min(seconds, 60.0) * 1000.0));
        }
    }
    if (nativeResp.timedOut) {
        out.networkError = "HTTP request timed out";
        out.connectionLost = true;
    } else if (!nativeResp.transportOk()) {
        if (nativeResp.error == "response exceeded maxResponseBytes") {
            out.networkError = "HTTP response exceeded maximum size limit";
        } else {
            out.networkError = nativeResp.error;
            out.connectionLost = true;
        }
    }
    return out;
}

bool parseMusicBrainzRecordingPayload(
    std::string_view jsonBytes,
    std::string_view requestedUuid,
    MusicBrainzResolution &result)
{
    const auto parsed = native::parseJson(jsonBytes);
    if (!parsed || !parsed->is_object()) {
        return false;
    }
    const auto &obj = *parsed;
    const std::string returnedUuid = native::toLowerAscii(native::trim(native::getString(obj, "id")));
    if (!isValidUuid(returnedUuid)) {
        return false;
    }
    result.outcome = (returnedUuid == requestedUuid) ? "same" : "redirect";
    result.resolved = "musicbrainz-recording:" + returnedUuid;

    domain::AuthorityRecordingMetadata meta;
    const std::string rawTitle = native::getString(obj, "title");
    const std::string_view trimmedTitle = native::trim(rawTitle);
    if (!trimmedTitle.empty()) {
        meta.title = std::string(trimmedTitle);
    }
    const int64_t lengthMs = native::getInt64(obj, "length", 0);
    if (lengthMs > 0) {
        meta.durationMs = static_cast<std::uint64_t>(lengthMs);
    }
    std::set<std::string> isrcSet;
    if (const auto *isrcs = native::getArray(obj, "isrcs")) {
        for (const auto &entry : *isrcs) {
            if (!entry.is_string()) continue;
            const std::string raw = entry.get<std::string>();
            const std::string_view trimmed = native::trim(raw);
            if (trimmed.empty()) continue;
            if (const auto canonical = musicdata::normalizeIdentifier("isrc:" + std::string(trimmed), false)) {
                isrcSet.insert(*canonical);
            }
        }
    }
    meta.isrcs.assign(isrcSet.begin(), isrcSet.end());
    if (meta.title || meta.durationMs || !meta.isrcs.empty()) {
        result.metadata = std::move(meta);
    }
    return true;
}

} // namespace

AuthorityClient::AuthorityClient() = default;
AuthorityClient::~AuthorityClient() = default;

std::optional<std::string> AuthorityClient::normalizeMusicBrainzRecordingKey(std::string_view input)
{
    std::string trimmed(native::trim(input));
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
        result.detail = "Invalid MusicBrainz recording identifier";
        return result;
    }
    result.requested = *normalized;
    const std::string uuid = normalized->substr(std::string_view("musicbrainz-recording:").size());

    std::filesystem::path cacheJsonPath;
    std::filesystem::path cacheEtagPath;
    std::string cachedEtag;
    if (!config.cacheDir.empty()) {
        const std::filesystem::path cacheDir(config.cacheDir);
        (void)native::ensureDir(cacheDir);
        cacheJsonPath = cacheDir / ("mb-recording-" + uuid + ".json");
        cacheEtagPath = cacheDir / ("mb-recording-" + uuid + ".etag");
        if (const auto etagContent = native::readFileText(cacheEtagPath)) {
            cachedEtag = std::string(native::trim(*etagContent));
        }
    }

    std::string urlText = config.baseUrl;
    while (!urlText.empty() && urlText.back() == '/') {
        urlText.pop_back();
    }
    urlText += "/recording/";
    urlText += uuid;
    urlText += "?fmt=json&inc=isrcs%2Bartist-credits";

    native::EventLoop loop;
    native::HttpClient client(loop);
    const std::string ua = config.userAgent.empty() ? defaultUserAgent() : config.userAgent;

    const int attempts = std::max(1, config.maxRetries + 1);
    bool repairedCacheMiss = false;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        throttle(m_lastMbRequest, config.minIntervalMs);

        std::vector<native::HttpHeader> headers;
        headers.push_back({"Accept", "application/json"});
        std::error_code ec;
        if (!cachedEtag.empty() && !cacheJsonPath.empty() && std::filesystem::exists(cacheJsonPath, ec)) {
            headers.push_back({"If-None-Match", cachedEtag});
        }

        const HttpResponse response = sendSyncRequest(loop, client, urlText, ua, headers, nullptr, config.timeoutMs);
        result.httpStatus = response.statusCode;
        if (!response.connectionLost) m_mbUnreachable = false;

        if (response.statusCode == 304 && !cacheJsonPath.empty()) {
            const auto cachedBody = native::readFileText(cacheJsonPath);
            if (cachedBody && !cachedBody->empty()
                && parseMusicBrainzRecordingPayload(*cachedBody, uuid, result)) {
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

        if (response.statusCode == 200 && response.networkError.empty()) {
            if (!parseMusicBrainzRecordingPayload(response.body, uuid, result)) {
                result.outcome = "unavailable";
                result.detail = "Malformed MusicBrainz recording JSON payload";
                return result;
            }
            if (!cacheJsonPath.empty()) {
                // The tag names the body beside it, so it is saved only after that body.
                const bool bodySaved = native::atomicWriteFile(cacheJsonPath, std::string_view(response.body)).has_value();
                if (bodySaved && !response.etag.empty()) {
                    (void)native::atomicWriteFile(cacheEtagPath, std::string_view(response.etag));
                }
            }
            return result;
        }

        if (response.statusCode == 404) {
            result.outcome = "not-found";
            result.resolved.reset();
            return result;
        }

        if (attempt + 1 < attempts && retryable(response, m_mbUnreachable)) {
            ++result.retries;
            waitBeforeRetry(response, attempt);
            continue;
        }
        m_mbUnreachable = response.connectionLost;

        result.outcome = "unavailable";
        result.resolved.reset();
        result.detail = !response.networkError.empty()
            ? response.networkError
            : "MusicBrainz HTTP " + std::to_string(response.statusCode);
        return result;
    }

    result.outcome = "unavailable";
    result.resolved.reset();
    return result;
}

std::expected<AcoustIdLookupResult, std::string> AuthorityClient::lookupAcoustId(
    std::span<const std::uint8_t> rawFingerprint,
    std::uint64_t durationMs,
    std::uint32_t algorithm,
    const AcoustIdConfig &config)
{
    const std::string_view apiKey = native::trim(config.apiKey);
    if (apiKey.empty()) {
        return std::unexpected(std::string(
            "AcoustID lookup is opt-in and requires an API key (--api-key or MUZAITEN_ACOUSTID_API_KEY)"));
    }
    const auto encodedFp = features::encodeForAcoustId(rawFingerprint, algorithm);
    if (!encodedFp) {
        return std::unexpected(encodedFp.error());
    }
    const std::int64_t durationSec = std::max<std::int64_t>(
        1, static_cast<std::int64_t>(std::llround(static_cast<double>(durationMs) / 1000.0)));

    const std::string payload =
        "client=" + native::urlEncodeComponent(apiKey)
        + "&duration=" + std::to_string(durationSec)
        + "&fingerprint=" + native::urlEncodeComponent(*encodedFp)
        + "&meta=recordings";

    native::EventLoop loop;
    native::HttpClient client(loop);
    const std::string ua = config.userAgent.empty() ? defaultUserAgent() : config.userAgent;
    const std::vector<native::HttpHeader> headers = {
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"Accept", "application/json"},
    };

    const int attempts = std::max(1, config.maxRetries + 1);
    HttpResponse response;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        throttle(m_lastAcoustIdRequest, config.minIntervalMs);
        response = sendSyncRequest(loop, client, config.baseUrl, ua, headers, &payload, config.timeoutMs);
        if (!response.connectionLost) m_acoustIdUnreachable = false;
        if (attempt + 1 >= attempts || !retryable(response, m_acoustIdUnreachable)) break;
        waitBeforeRetry(response, attempt);
    }
    m_acoustIdUnreachable = response.connectionLost;
    if (!response.networkError.empty()) {
        return std::unexpected(response.networkError);
    }
    if (response.statusCode != 200) {
        return std::unexpected("AcoustID HTTP " + std::to_string(response.statusCode));
    }

    const auto parsed = native::parseJson(response.body);
    if (!parsed || !parsed->is_object()) {
        return std::unexpected(std::string("Malformed AcoustID JSON response"));
    }
    const auto &obj = *parsed;
    if (native::getString(obj, "status") != "ok") {
        std::string msg;
        if (const auto *errObj = native::getObject(obj, "error")) {
            msg = native::getString(*errObj, "message");
        }
        return std::unexpected(msg.empty() ? std::string("AcoustID lookup returned error") : msg);
    }

    AcoustIdLookupResult out;
    out.httpStatus = response.statusCode;
    std::set<std::string> acoustTracks;
    std::set<std::string> mbids;

    if (const auto *results = native::getArray(obj, "results")) {
        for (const auto &item : *results) {
            if (!item.is_object()) continue;
            const double score = native::getDouble(item, "score", 0.0);
            if (score < config.minScore) continue;
            out.bestScore = std::max(out.bestScore, score);
            const std::string trackUuid = native::toLowerAscii(native::trim(native::getString(item, "id")));
            if (isValidUuid(trackUuid)) {
                acoustTracks.insert("acoustid/track:" + trackUuid);
            }
            if (const auto *recordings = native::getArray(item, "recordings")) {
                for (const auto &recItem : *recordings) {
                    if (!recItem.is_object()) continue;
                    const std::string recUuid = native::toLowerAscii(native::trim(native::getString(recItem, "id")));
                    if (isValidUuid(recUuid)) {
                        mbids.insert("musicbrainz-recording:" + recUuid);
                    }
                }
            }
        }
    }

    out.acoustIdTracks.assign(acoustTracks.begin(), acoustTracks.end());
    out.recordingMbids.assign(mbids.begin(), mbids.end());
    return out;
}

} // namespace muzaiten::authority
