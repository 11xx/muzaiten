#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::features {

// Chromaprint TEST2 (AcoustID default algorithm 2). Raw fingerprints are stored
// as packed little-endian uint32 sub-fingerprint sequences.
inline constexpr std::uint32_t kChromaprintAlgorithm = 2;
inline constexpr int kDefaultMaxFingerprintSeconds = 120;
inline constexpr int kChromaprintDecodeSampleRateHz = 22'050;
inline constexpr double kChromaprintItemDurationMs = (4096.0 / 3.0) * 1000.0 / 11'025.0;
inline constexpr std::size_t kMaxChromaprintBytes = 64 * 1024;

struct ChromaprintResult {
    std::uint32_t algorithm = kChromaprintAlgorithm;
    std::uint64_t durationMs = 0;
    std::vector<std::uint8_t> rawFingerprint;
    bool fromFeaturesStore = false;
};

struct AudioAlignment {
    double bitErrorRate = 1.0;
    std::uint32_t score = 0;
    std::uint64_t overlapMs = 0;
    std::int64_t offsetMs = 0;
    std::size_t overlapFrames = 0;
    int offsetFrames = 0;
};

struct AudioFingerprint {
    // Load and validate the Chromaprint shared library ahead of audio-thread use.
    static bool preload(std::string *errorOut = nullptr);
    static bool isAvailable(std::string *errorOut = nullptr);
};

std::vector<std::uint8_t> packRawFingerprint(std::span<const std::uint32_t> frames);
std::vector<std::uint32_t> unpackRawFingerprint(std::span<const std::uint8_t> raw);

std::expected<ChromaprintResult, std::string> fingerprintFromInt16Pcm(
    std::span<const std::int16_t> samples,
    int sampleRate,
    std::uint64_t fullDurationMs = 0,
    int maxSeconds = kDefaultMaxFingerprintSeconds);

std::expected<ChromaprintResult, std::string> fingerprintFromFloatPcm(
    std::span<const float> samples,
    int sampleRate,
    int maxSeconds = kDefaultMaxFingerprintSeconds);

std::expected<ChromaprintResult, std::string> decodeAndFingerprintFile(
    std::string_view path,
    std::optional<std::uint64_t> knownDurationMs = std::nullopt,
    int maxSeconds = kDefaultMaxFingerprintSeconds,
    const std::function<bool()> &cancelled = {});

std::optional<ChromaprintResult> readFromFeaturesStore(
    std::string_view featuresDbPath,
    std::string_view nativePath,
    std::int64_t mtimeSeconds,
    std::int64_t fileSize);

std::expected<std::string, std::string> encodeForAcoustId(
    std::span<const std::uint8_t> raw,
    std::uint32_t algorithm = kChromaprintAlgorithm);

AudioAlignment alignFingerprints(
    std::span<const std::uint32_t> subject,
    std::span<const std::uint32_t> other,
    int maxOffsetFrames = 16);

// Incremental in-RAM Chromaprint accumulator fed directly from decoded audio
// buffers without touching disk.
class StreamingChromaprint final {
public:
    StreamingChromaprint();
    ~StreamingChromaprint();
    StreamingChromaprint(const StreamingChromaprint &) = delete;
    StreamingChromaprint &operator=(const StreamingChromaprint &) = delete;

    bool start(int sampleRate, int maxSeconds = kDefaultMaxFingerprintSeconds);
    void feedMonoInt16(std::span<const std::int16_t> samples);
    void reset();

    bool active() const noexcept;
    bool exhausted() const noexcept;
    double capturedSeconds() const noexcept;
    std::expected<ChromaprintResult, std::string> finish(std::uint64_t fullDurationMs = 0);

private:
    struct Impl;
    Impl *m_impl = nullptr;
};

} // namespace muzaiten::features
