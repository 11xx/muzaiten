#pragma once

#include "domain/AuthorityTypes.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::authority {

struct MusicBrainzConfig {
    std::string baseUrl = "https://musicbrainz.org/ws/2";
    std::string userAgent;
    std::string cacheDir;
    int minIntervalMs = 1100;
    int timeoutMs = 15000;
    int maxRetries = 3;
};

struct MusicBrainzResolution {
    std::string requested;
    std::string outcome; // "same" | "redirect" | "not-found" | "unavailable"
    std::optional<std::string> resolved = {};
    std::optional<domain::AuthorityRecordingMetadata> metadata = {};
    bool fromCache = false;
    int httpStatus = 0;
    int retries = 0;
    std::string detail;
};

struct AcoustIdConfig {
    std::string baseUrl = "https://api.acoustid.org/v2/lookup";
    std::string apiKey;
    std::string userAgent;
    int minIntervalMs = 350;
    int timeoutMs = 15000;
    int maxRetries = 3;
    double minScore = 0.85;
};

struct AcoustIdLookupResult {
    std::vector<std::string> acoustIdTracks;
    std::vector<std::string> recordingMbids;
    double bestScore = 0.0;
    int httpStatus = 0;
};

class AuthorityClient final {
public:
    AuthorityClient();
    ~AuthorityClient();

    MusicBrainzResolution resolveMusicBrainzRecording(
        std::string_view canonicalOrUuid,
        const MusicBrainzConfig &config);

    std::expected<AcoustIdLookupResult, std::string> lookupAcoustId(
        std::span<const std::uint8_t> rawFingerprint,
        std::uint64_t durationMs,
        std::uint32_t algorithm,
        const AcoustIdConfig &config);

    static std::optional<std::string> normalizeMusicBrainzRecordingKey(std::string_view input);

private:
    std::chrono::steady_clock::time_point m_lastMbRequest{};
    std::chrono::steady_clock::time_point m_lastAcoustIdRequest{};
    // Set when a lookup ran out of retries without reaching the service. Until a
    // request gets through, later lookups try once so a long batch ends soon.
    bool m_mbUnreachable = false;
    bool m_acoustIdUnreachable = false;
};

} // namespace muzaiten::authority
