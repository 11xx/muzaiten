#pragma once

#include "domain/DomainCommands.h"

#include <QString>

#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace muzaiten::authority {

struct MusicBrainzConfig {
    QString baseUrl = QStringLiteral("https://musicbrainz.org/ws/2");
    QString userAgent;
    QString cacheDir;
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
    QString detail;
};

struct AcoustIdConfig {
    QString baseUrl = QStringLiteral("https://api.acoustid.org/v2/lookup");
    QString apiKey;
    QString userAgent;
    int minIntervalMs = 350;
    int timeoutMs = 15000;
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

    std::expected<AcoustIdLookupResult, QString> lookupAcoustId(
        std::span<const std::uint8_t> rawFingerprint,
        std::uint64_t durationMs,
        std::uint32_t algorithm,
        const AcoustIdConfig &config);

    static std::optional<std::string> normalizeMusicBrainzRecordingKey(std::string_view input);

private:
    std::chrono::steady_clock::time_point m_lastMbRequest{};
    std::chrono::steady_clock::time_point m_lastAcoustIdRequest{};
};

} // namespace muzaiten::authority
