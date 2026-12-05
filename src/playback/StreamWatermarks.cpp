#include "playback/StreamWatermarks.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr double kFallbackBytesPerSec = 32000.0; // 256 kbps initial estimate until container/decoder refines
constexpr double kMinValidBytesPerSec = 2000.0;  // 16 kbps
constexpr double kMaxValidBytesPerSec = 12000000.0; // 96 Mbps

double clampBytesPerSec(double value)
{
    return std::clamp(value, kMinValidBytesPerSec, kMaxValidBytesPerSec);
}

quint32 readLe32(const char *p)
{
    return static_cast<quint32>(static_cast<unsigned char>(p[0]))
        | (static_cast<quint32>(static_cast<unsigned char>(p[1])) << 8)
        | (static_cast<quint32>(static_cast<unsigned char>(p[2])) << 16)
        | (static_cast<quint32>(static_cast<unsigned char>(p[3])) << 24);
}

} // namespace

StreamWatermarks::StreamWatermarks()
    : StreamWatermarks(Config{})
{
}

StreamWatermarks::StreamWatermarks(Config config)
    : m_config(config)
    , m_targetLowSec(config.baseLowSec)
    , m_targetHighSec(config.baseHighSec)
{
    m_config.capacityBytes = std::max<qint64>(16 * 1024, m_config.capacityBytes);
    recomputeTargets();
}

void StreamWatermarks::setCapacityBytes(qint64 capacityBytes)
{
    m_config.capacityBytes = std::max<qint64>(16 * 1024, capacityBytes);
}

void StreamWatermarks::setHandleHint(int bitrateKbps, int sampleRateHz, int bitDepth, int channels,
                                     const QString &codec, qint64 contentLength, qint64 durationMs)
{
    if (bitrateKbps > 0) {
        m_hintBytesPerSec = clampBytesPerSec(static_cast<double>(bitrateKbps) * 1000.0 / 8.0);
        return;
    }
    if (contentLength > 0 && durationMs > 0) {
        m_hintBytesPerSec = clampBytesPerSec(static_cast<double>(contentLength) * 1000.0
                                             / static_cast<double>(durationMs));
        return;
    }
    if (sampleRateHz > 0 && channels > 0 && bitDepth > 0) {
        const double pcmBps = static_cast<double>(sampleRateHz) * static_cast<double>(channels)
            * (static_cast<double>(bitDepth) / 8.0);
        const QString lower = codec.toLower();
        if (lower == QLatin1String("pcm") || lower == QLatin1String("wav") || lower == QLatin1String("aiff")) {
            m_hintBytesPerSec = clampBytesPerSec(pcmBps);
        } else if (lower == QLatin1String("flac") || lower == QLatin1String("alac")
                   || lower == QLatin1String("ape") || lower == QLatin1String("wv")
                   || lower == QLatin1String("wavpack")) {
            m_hintBytesPerSec = clampBytesPerSec(pcmBps * 0.60);
        }
    }
}

void StreamWatermarks::observeWavHeader(const QByteArray &opening)
{
    if (opening.size() < 44) return;
    const QByteArrayView view(opening);
    if (!view.startsWith("RIFF") || view.sliced(8, 4) != QByteArrayView("WAVE")) {
        return;
    }
    qsizetype pos = 12;
    while (pos + 8 <= view.size()) {
        const quint32 chunkSize = readLe32(view.data() + pos + 4);
        if (view.sliced(pos, 4) == QByteArrayView("fmt ") && chunkSize >= 16
            && pos + 8 + 16 <= view.size()) {
            const quint32 byteRate = readLe32(view.data() + pos + 8 + 8);
            if (byteRate >= static_cast<quint32>(kMinValidBytesPerSec)
                && byteRate <= static_cast<quint32>(kMaxValidBytesPerSec)) {
                observeContainerBitrate(static_cast<double>(byteRate));
            }
            return;
        }
        const qsizetype advance = 8 + static_cast<qsizetype>(chunkSize) + (chunkSize & 1u);
        if (advance <= 8 || pos + advance > view.size()) return;
        pos += advance;
    }
}

void StreamWatermarks::observeContainerBitrate(double bytesPerSec)
{
    if (!std::isfinite(bytesPerSec) || bytesPerSec <= 0.0) return;
    m_containerBytesPerSec = clampBytesPerSec(bytesPerSec);
}

void StreamWatermarks::observeDurationAndLength(qint64 contentLength, qint64 durationMs)
{
    if (contentLength <= 0 || durationMs <= 0) return;
    observeContainerBitrate(static_cast<double>(contentLength) * 1000.0 / static_cast<double>(durationMs));
}

void StreamWatermarks::observeDecoderProgress(qint64 consumedBytes, qint64 positionMs)
{
    if (consumedBytes < 0 || positionMs < 0) return;
    if (m_lastDecoderPosMs < 0 || positionMs < m_lastDecoderPosMs || consumedBytes < m_lastDecoderBytes) {
        m_lastDecoderBytes = consumedBytes;
        m_lastDecoderPosMs = positionMs;
        return;
    }
    const qint64 deltaPosMs = positionMs - m_lastDecoderPosMs;
    const qint64 deltaBytes = consumedBytes - m_lastDecoderBytes;
    if (deltaPosMs < 400 || deltaBytes <= 0) return;

    const double sample = clampBytesPerSec(static_cast<double>(deltaBytes) * 1000.0
                                           / static_cast<double>(deltaPosMs));
    if (m_observedBytesPerSec <= 0.0) {
        m_observedBytesPerSec = sample;
    } else {
        m_observedBytesPerSec += (sample - m_observedBytesPerSec) * 0.25;
    }
    m_lastDecoderBytes = consumedBytes;
    m_lastDecoderPosMs = positionMs;
}

void StreamWatermarks::noteReadResumed(qint64 nowMs)
{
    m_lastChunkMs = nowMs;
}

void StreamWatermarks::noteNetworkChunk(qint64 bytes, qint64 nowMs)
{
    if (bytes <= 0) return;
    if (m_lastChunkMs >= 0 && nowMs >= m_lastChunkMs) {
        const double gapSec = static_cast<double>(nowMs - m_lastChunkMs) / 1000.0;
        if (!m_hasGapSample) {
            m_meanGapSec = gapSec;
            m_hasGapSample = true;
        } else {
            const double diff = std::abs(gapSec - m_meanGapSec);
            m_jitterSec += (diff - m_jitterSec) * 0.25;
            m_meanGapSec += (gapSec - m_meanGapSec) * 0.125;
        }
        const double instRate = static_cast<double>(bytes) / std::max(gapSec, 0.005);
        if (m_deliveryBytesPerSec <= 0.0) {
            m_deliveryBytesPerSec = instRate;
        } else {
            m_deliveryBytesPerSec += (instRate - m_deliveryBytesPerSec) * 0.20;
        }

        const double playRate = bytesPerSecond();
        if (m_deliveryBytesPerSec < playRate * 2.5) {
            const double ratio = std::clamp(m_deliveryBytesPerSec / playRate, 0.2, 2.5);
            const double desiredDrip = (2.5 - ratio) * 1.5;
            m_dripBoostSec += (desiredDrip - m_dripBoostSec) * 0.25;
        } else {
            m_dripBoostSec *= 0.94;
            if (m_dripBoostSec < 0.05) m_dripBoostSec = 0.0;
            m_stallBoostSec *= 0.98;
            if (m_stallBoostSec < 0.05) m_stallBoostSec = 0.0;
        }
        recomputeTargets();
    }
    m_lastChunkMs = nowMs;
}

void StreamWatermarks::noteUnderrun(qint64 nowMs)
{
    m_stallBoostSec = std::min(6.0, m_stallBoostSec + 2.0);
    m_lastChunkMs = nowMs;
    recomputeTargets();
}

double StreamWatermarks::bytesPerSecond() const
{
    if (m_containerBytesPerSec > 0.0) return m_containerBytesPerSec;
    if (m_observedBytesPerSec > 0.0) return m_observedBytesPerSec;
    if (m_hintBytesPerSec > 0.0) return m_hintBytesPerSec;
    return kFallbackBytesPerSec;
}

double StreamWatermarks::bufferedSeconds(qint64 bufferedAheadBytes) const
{
    if (bufferedAheadBytes <= 0) return 0.0;
    return static_cast<double>(bufferedAheadBytes) / bytesPerSecond();
}

double StreamWatermarks::capacitySeconds() const
{
    return static_cast<double>(m_config.capacityBytes) / bytesPerSecond();
}

double StreamWatermarks::highWatermarkSec() const
{
    const double cap = capacitySeconds() * 0.90;
    if (cap <= 0.0) return m_targetHighSec;
    return std::min(m_targetHighSec, cap);
}

double StreamWatermarks::lowWatermarkSec() const
{
    const double high = highWatermarkSec();
    return std::min(m_targetLowSec, high * 0.60);
}

bool StreamWatermarks::shouldPauseReading(qint64 bufferedAheadBytes) const
{
    if (bufferedAheadBytes >= m_config.capacityBytes) return true;
    return bufferedSeconds(bufferedAheadBytes) >= highWatermarkSec();
}

bool StreamWatermarks::shouldResumeReading(qint64 bufferedAheadBytes) const
{
    if (bufferedAheadBytes >= m_config.capacityBytes) return false;
    return bufferedSeconds(bufferedAheadBytes) <= lowWatermarkSec();
}

bool StreamWatermarks::crossedLowWatermark(qint64 bufferedAheadBytes, bool eof) const
{
    return eof || bufferedSeconds(bufferedAheadBytes) >= lowWatermarkSec();
}

void StreamWatermarks::recomputeTargets()
{
    const double jitterMargin = std::clamp(2.5 * m_jitterSec + 1.5 * std::max(0.0, m_meanGapSec - 0.05), 0.0, 8.0);
    m_targetLowSec = std::clamp(
        m_config.baseLowSec + jitterMargin + 0.5 * m_dripBoostSec + m_stallBoostSec,
        m_config.minLowSec, m_config.maxLowSec);
    m_targetHighSec = std::clamp(
        m_config.baseHighSec + 2.0 * jitterMargin + m_dripBoostSec + 2.0 * m_stallBoostSec,
        std::max(m_config.minHighSec, m_targetLowSec + 3.0), m_config.maxHighSec);
}
