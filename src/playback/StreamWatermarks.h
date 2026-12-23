#pragma once

#include <cstdint>
#include <string_view>

// Computes time-based low/high watermarks (in seconds of playable audio) from
// container/handle bitrate and observed decoder progress, adapting to observed
// delivery jitter and drip pressure while staying bounded by buffer capacity.
class StreamWatermarks {
public:
    struct Config {
        double baseLowSec = 3.5;
        double baseHighSec = 10.0;
        double minLowSec = 1.5;
        double maxLowSec = 10.0;
        double minHighSec = 6.0;
        double maxHighSec = 30.0;
        std::int64_t capacityBytes = 16 * 1024 * 1024;
    };

    StreamWatermarks();
    explicit StreamWatermarks(Config config);

    const Config &config() const { return m_config; }
    void setCapacityBytes(std::int64_t capacityBytes);

    void setHandleHint(int bitrateKbps, int sampleRateHz, int bitDepth, int channels,
                       std::string_view codec, std::int64_t contentLength, std::int64_t durationMs);
    void observeWavHeader(std::string_view opening);
    void observeContainerBitrate(double bytesPerSec);
    void observeDurationAndLength(std::int64_t contentLength, std::int64_t durationMs);
    void observeDecoderProgress(std::int64_t consumedBytes, std::int64_t positionMs);

    void noteReadResumed(std::int64_t nowMs);
    void noteNetworkChunk(std::int64_t bytes, std::int64_t nowMs);
    void noteUnderrun(std::int64_t nowMs);

    double bytesPerSecond() const;
    double bufferedSeconds(std::int64_t bufferedAheadBytes) const;
    double capacitySeconds() const;
    double lowWatermarkSec() const;
    double highWatermarkSec() const;
    double jitterSec() const { return m_jitterSec; }
    double meanGapSec() const { return m_meanGapSec; }
    double deliveryBytesPerSecond() const { return m_deliveryBytesPerSec; }

    bool shouldPauseReading(std::int64_t bufferedAheadBytes) const;
    bool shouldResumeReading(std::int64_t bufferedAheadBytes) const;
    bool crossedLowWatermark(std::int64_t bufferedAheadBytes, bool eof) const;

private:
    void recomputeTargets();

    Config m_config;
    double m_hintBytesPerSec = 0.0;
    double m_containerBytesPerSec = 0.0;
    double m_observedBytesPerSec = 0.0;

    std::int64_t m_lastDecoderBytes = -1;
    std::int64_t m_lastDecoderPosMs = -1;

    std::int64_t m_lastChunkMs = -1;
    bool m_hasGapSample = false;
    double m_meanGapSec = 0.0;
    double m_jitterSec = 0.0;
    double m_deliveryBytesPerSec = 0.0;
    double m_dripBoostSec = 0.0;
    double m_stallBoostSec = 0.0;

    double m_targetLowSec = 3.5;
    double m_targetHighSec = 10.0;
};
