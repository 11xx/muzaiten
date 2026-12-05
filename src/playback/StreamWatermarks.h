#pragma once

#include <QByteArray>
#include <QString>
#include <QtGlobal>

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
        qint64 capacityBytes = 16 * 1024 * 1024;
    };

    StreamWatermarks();
    explicit StreamWatermarks(Config config);

    const Config &config() const { return m_config; }
    void setCapacityBytes(qint64 capacityBytes);

    void setHandleHint(int bitrateKbps, int sampleRateHz, int bitDepth, int channels,
                       const QString &codec, qint64 contentLength, qint64 durationMs);
    void observeWavHeader(const QByteArray &opening);
    void observeContainerBitrate(double bytesPerSec);
    void observeDurationAndLength(qint64 contentLength, qint64 durationMs);
    void observeDecoderProgress(qint64 consumedBytes, qint64 positionMs);

    void noteReadResumed(qint64 nowMs);
    void noteNetworkChunk(qint64 bytes, qint64 nowMs);
    void noteUnderrun(qint64 nowMs);

    double bytesPerSecond() const;
    double bufferedSeconds(qint64 bufferedAheadBytes) const;
    double capacitySeconds() const;
    double lowWatermarkSec() const;
    double highWatermarkSec() const;
    double jitterSec() const { return m_jitterSec; }
    double meanGapSec() const { return m_meanGapSec; }
    double deliveryBytesPerSecond() const { return m_deliveryBytesPerSec; }

    bool shouldPauseReading(qint64 bufferedAheadBytes) const;
    bool shouldResumeReading(qint64 bufferedAheadBytes) const;
    bool crossedLowWatermark(qint64 bufferedAheadBytes, bool eof) const;

private:
    void recomputeTargets();

    Config m_config;
    double m_hintBytesPerSec = 0.0;
    double m_containerBytesPerSec = 0.0;
    double m_observedBytesPerSec = 0.0;

    qint64 m_lastDecoderBytes = -1;
    qint64 m_lastDecoderPosMs = -1;

    qint64 m_lastChunkMs = -1;
    bool m_hasGapSample = false;
    double m_meanGapSec = 0.0;
    double m_jitterSec = 0.0;
    double m_deliveryBytesPerSec = 0.0;
    double m_dripBoostSec = 0.0;
    double m_stallBoostSec = 0.0;

    double m_targetLowSec = 3.5;
    double m_targetHighSec = 10.0;
};
