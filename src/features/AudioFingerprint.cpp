#include "features/AudioFingerprint.h"

#include <QByteArray>
#include <QDeadlineTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QtEndian>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

#include <chromaprint.h>
#include <sqlite3.h>

namespace muzaiten::features {
namespace {

constexpr int kDecodeTimeoutMs = 120'000;

struct ChromaprintDeleter {
    void operator()(ChromaprintContext *ctx) const noexcept
    {
        if (ctx != nullptr) {
            chromaprint_free(ctx);
        }
    }
};

using ChromaprintPtr = std::unique_ptr<ChromaprintContext, ChromaprintDeleter>;

QString compactProcessStderr(const QByteArray &stderrBytes)
{
    const QString raw = QString::fromUtf8(stderrBytes).simplified();
    return raw.size() > 240 ? raw.left(240) : raw;
}

void appendBoundedStderr(QByteArray &target, const QByteArray &chunk)
{
    constexpr qsizetype kMaxStderrBytes = 64 * 1024;
    if (chunk.isEmpty() || target.size() >= kMaxStderrBytes) {
        return;
    }
    const qsizetype room = kMaxStderrBytes - target.size();
    target.append(chunk.constData(), std::min(room, chunk.size()));
}

} // namespace

std::vector<std::uint8_t> packRawFingerprint(std::span<const std::uint32_t> frames)
{
    std::vector<std::uint8_t> out(frames.size() * sizeof(std::uint32_t));
    for (std::size_t i = 0; i < frames.size(); ++i) {
        qToLittleEndian<quint32>(frames[i], out.data() + i * sizeof(std::uint32_t));
    }
    return out;
}

std::vector<std::uint32_t> unpackRawFingerprint(std::span<const std::uint8_t> raw)
{
    if (raw.size() < sizeof(std::uint32_t) || raw.size() % sizeof(std::uint32_t) != 0) {
        return {};
    }
    const std::size_t count = raw.size() / sizeof(std::uint32_t);
    std::vector<std::uint32_t> frames(count);
    for (std::size_t i = 0; i < count; ++i) {
        frames[i] = qFromLittleEndian<quint32>(raw.data() + i * sizeof(std::uint32_t));
    }
    return frames;
}

std::expected<ChromaprintResult, QString> fingerprintFromInt16Pcm(
    std::span<const std::int16_t> samples,
    int sampleRate,
    std::uint64_t fullDurationMs,
    int maxSeconds)
{
    if (sampleRate <= 0 || maxSeconds <= 0) {
        return std::unexpected(QStringLiteral("Invalid chromaprint sample rate or window"));
    }
    if (samples.empty()) {
        return std::unexpected(QStringLiteral("Empty PCM input for chromaprint"));
    }
    const std::size_t capped = std::min<std::size_t>(
        samples.size(),
        static_cast<std::size_t>(sampleRate) * static_cast<std::size_t>(maxSeconds));

    ChromaprintPtr ctx(chromaprint_new(CHROMAPRINT_ALGORITHM_DEFAULT));
    if (!ctx) {
        return std::unexpected(QStringLiteral("Failed to create chromaprint context"));
    }
    if (!chromaprint_start(ctx.get(), sampleRate, 1)) {
        return std::unexpected(QStringLiteral("Failed to start chromaprint context"));
    }
    constexpr std::size_t kFeedChunk = 1 << 16;
    for (std::size_t offset = 0; offset < capped; offset += kFeedChunk) {
        const std::size_t count = std::min(kFeedChunk, capped - offset);
        if (!chromaprint_feed(ctx.get(), samples.data() + offset, static_cast<int>(count))) {
            return std::unexpected(QStringLiteral("Failed to feed PCM to chromaprint"));
        }
    }
    if (!chromaprint_finish(ctx.get())) {
        return std::unexpected(QStringLiteral("Failed to finalize chromaprint"));
    }

    uint32_t *raw = nullptr;
    int size = 0;
    if (!chromaprint_get_raw_fingerprint(ctx.get(), &raw, &size) || raw == nullptr || size <= 0) {
        if (raw != nullptr) {
            chromaprint_dealloc(raw);
        }
        return std::unexpected(QStringLiteral("Chromaprint returned an empty fingerprint"));
    }
    const auto packed = packRawFingerprint(std::span<const std::uint32_t>(raw, static_cast<std::size_t>(size)));
    chromaprint_dealloc(raw);
    if (packed.size() > kMaxChromaprintBytes) {
        return std::unexpected(QStringLiteral("Chromaprint fingerprint exceeds size limit"));
    }

    const auto decodedDurationMs = static_cast<std::uint64_t>(
        std::llround(static_cast<double>(samples.size()) * 1000.0 / static_cast<double>(sampleRate)));
    ChromaprintResult result;
    result.algorithm = kChromaprintAlgorithm;
    result.durationMs = fullDurationMs > 0 ? fullDurationMs : std::max<std::uint64_t>(1, decodedDurationMs);
    result.rawFingerprint = packed;
    result.fromFeaturesStore = false;
    return result;
}

std::expected<ChromaprintResult, QString> fingerprintFromFloatPcm(
    std::span<const float> samples,
    int sampleRate,
    int maxSeconds)
{
    if (sampleRate <= 0 || maxSeconds <= 0) {
        return std::unexpected(QStringLiteral("Invalid chromaprint sample rate or window"));
    }
    const std::size_t capped = std::min<std::size_t>(
        samples.size(),
        static_cast<std::size_t>(sampleRate) * static_cast<std::size_t>(maxSeconds));
    std::vector<std::int16_t> pcm;
    pcm.reserve(capped);
    for (std::size_t i = 0; i < capped; ++i) {
        const float clamped = std::clamp(samples[i], -1.0F, 1.0F);
        pcm.push_back(static_cast<std::int16_t>(std::lrint(static_cast<double>(clamped) * 32767.0)));
    }
    const auto fullDurationMs = static_cast<std::uint64_t>(
        std::llround(static_cast<double>(samples.size()) * 1000.0 / static_cast<double>(sampleRate)));
    return fingerprintFromInt16Pcm(pcm, sampleRate, fullDurationMs, maxSeconds);
}

std::expected<ChromaprintResult, QString> decodeAndFingerprintFile(
    const QString &path,
    std::optional<std::uint64_t> knownDurationMs,
    int maxSeconds,
    const std::function<bool()> &cancelled)
{
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        return std::unexpected(QStringLiteral("Audio file does not exist: %1").arg(path));
    }
    if (maxSeconds <= 0) {
        return std::unexpected(QStringLiteral("Invalid chromaprint window"));
    }
    QProcess process;
    process.setReadChannel(QProcess::StandardOutput);
    process.start(QStringLiteral("ffmpeg"), {
        QStringLiteral("-hide_banner"),
        QStringLiteral("-loglevel"),
        QStringLiteral("error"),
        QStringLiteral("-i"),
        path,
        QStringLiteral("-vn"),
        QStringLiteral("-t"),
        QString::number(maxSeconds),
        QStringLiteral("-f"),
        QStringLiteral("s16le"),
        QStringLiteral("-ac"),
        QStringLiteral("1"),
        QStringLiteral("-ar"),
        QString::number(kChromaprintDecodeSampleRateHz),
        QStringLiteral("-"),
    });
    if (!process.waitForStarted(5000)) {
        return std::unexpected(QStringLiteral("Failed to spawn ffmpeg for %1").arg(path));
    }

    const qint64 maxBytes = static_cast<qint64>(maxSeconds) * kChromaprintDecodeSampleRateHz
        * static_cast<qint64>(sizeof(std::int16_t)) + (1 << 20);
    QByteArray rawPcm;
    rawPcm.reserve(static_cast<qsizetype>(std::min<qint64>(maxBytes, 6 * 1024 * 1024)));
    QByteArray stderrBuf;

    const auto drainPipes = [&]() {
        appendBoundedStderr(stderrBuf, process.readAllStandardError());
        if (process.bytesAvailable() > 0) {
            const QByteArray chunk = process.readAllStandardOutput();
            if (rawPcm.size() + chunk.size() <= maxBytes) {
                rawPcm.append(chunk);
            } else {
                const qint64 room = maxBytes - rawPcm.size();
                if (room > 0) {
                    rawPcm.append(chunk.constData(), static_cast<qsizetype>(room));
                }
            }
        }
    };

    const QDeadlineTimer deadline(kDecodeTimeoutMs);
    while (process.state() != QProcess::NotRunning) {
        if (cancelled && cancelled()) {
            process.kill();
            process.waitForFinished(1000);
            return std::unexpected(QStringLiteral("Fingerprinting cancelled"));
        }
        if (deadline.hasExpired()) {
            process.kill();
            process.waitForFinished(1000);
            return std::unexpected(QStringLiteral("ffmpeg timed out decoding %1").arg(path));
        }
        drainPipes();
        if (process.bytesAvailable() <= 0) {
            process.waitForReadyRead(static_cast<int>(std::min<qint64>(deadline.remainingTime(), 100)));
        }
    }
    drainPipes();
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        const QString detail = compactProcessStderr(stderrBuf);
        return std::unexpected(QStringLiteral("ffmpeg decode failed for %1%2")
            .arg(path, detail.isEmpty() ? QString() : QStringLiteral(": ") + detail));
    }

    const std::size_t sampleCount = static_cast<std::size_t>(rawPcm.size()) / sizeof(std::int16_t);
    if (sampleCount == 0) {
        return std::unexpected(QStringLiteral("ffmpeg produced empty PCM for %1").arg(path));
    }
    std::vector<std::int16_t> samples(sampleCount);
    const auto *src = reinterpret_cast<const uchar *>(rawPcm.constData());
    for (std::size_t i = 0; i < sampleCount; ++i) {
        samples[i] = static_cast<std::int16_t>(qFromLittleEndian<qint16>(src + i * sizeof(std::int16_t)));
    }

    const std::uint64_t durationHint = knownDurationMs && *knownDurationMs > 0 ? *knownDurationMs : 0;
    return fingerprintFromInt16Pcm(samples, kChromaprintDecodeSampleRateHz, durationHint, maxSeconds);
}

std::optional<ChromaprintResult> readFromFeaturesStore(
    const QString &featuresDbPath,
    const QString &nativePath,
    qint64 mtimeSeconds,
    qint64 fileSize)
{
    if (featuresDbPath.isEmpty() || nativePath.isEmpty() || fileSize <= 0 || !QFileInfo::exists(featuresDbPath)) {
        return std::nullopt;
    }
    sqlite3 *rawDb = nullptr;
    const QByteArray encodedDb = QFile::encodeName(featuresDbPath);
    if (sqlite3_open_v2(encodedDb.constData(), &rawDb,
            SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, nullptr) != SQLITE_OK) {
        if (rawDb != nullptr) {
            sqlite3_close(rawDb);
        }
        return std::nullopt;
    }
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(rawDb, sqlite3_close);
    sqlite3_busy_timeout(db.get(), 2000);
    sqlite3_db_config(db.get(), SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);

    constexpr const char *kSql =
        "SELECT duration_ms, chromaprint_fp FROM files "
        "WHERE path = ?1 AND status = 'ok' AND mtime = ?2 AND size = ?3 AND chromaprint_fp IS NOT NULL";
    sqlite3_stmt *rawStmt = nullptr;
    if (sqlite3_prepare_v2(db.get(), kSql, -1, &rawStmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(rawStmt, sqlite3_finalize);
    const QByteArray pathUtf8 = nativePath.toUtf8();
    sqlite3_bind_text(stmt.get(), 1, pathUtf8.constData(), static_cast<int>(pathUtf8.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt.get(), 2, mtimeSeconds);
    sqlite3_bind_int64(stmt.get(), 3, fileSize);
    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }
    if (sqlite3_column_type(stmt.get(), 0) == SQLITE_NULL || sqlite3_column_type(stmt.get(), 1) != SQLITE_BLOB) {
        return std::nullopt;
    }
    const sqlite3_int64 durationMs = sqlite3_column_int64(stmt.get(), 0);
    const int blobBytes = sqlite3_column_bytes(stmt.get(), 1);
    const void *blobData = sqlite3_column_blob(stmt.get(), 1);
    if (durationMs <= 0 || blobData == nullptr || blobBytes < 4 || blobBytes % 4 != 0
        || static_cast<std::size_t>(blobBytes) > kMaxChromaprintBytes) {
        return std::nullopt;
    }

    ChromaprintResult result;
    result.algorithm = kChromaprintAlgorithm;
    result.durationMs = static_cast<std::uint64_t>(durationMs);
    result.rawFingerprint.resize(static_cast<std::size_t>(blobBytes));
    std::memcpy(result.rawFingerprint.data(), blobData, static_cast<std::size_t>(blobBytes));
    result.fromFeaturesStore = true;
    return result;
}

std::expected<QString, QString> encodeForAcoustId(
    std::span<const std::uint8_t> raw,
    std::uint32_t algorithm)
{
    const auto frames = unpackRawFingerprint(raw);
    if (frames.empty()) {
        return std::unexpected(QStringLiteral("Invalid raw chromaprint fingerprint bytes"));
    }
    if (algorithm < 1 || algorithm > 5) {
        return std::unexpected(QStringLiteral("Unsupported chromaprint algorithm: %1").arg(algorithm));
    }
    const int cAlgorithm = static_cast<int>(algorithm) - 1;
    char *encoded = nullptr;
    int encodedSize = 0;
    if (!chromaprint_encode_fingerprint(frames.data(), static_cast<int>(frames.size()),
            cAlgorithm, &encoded, &encodedSize, 1) || encoded == nullptr || encodedSize <= 0) {
        if (encoded != nullptr) {
            chromaprint_dealloc(encoded);
        }
        return std::unexpected(QStringLiteral("Failed to encode chromaprint fingerprint for AcoustID"));
    }
    const QString result = QString::fromLatin1(encoded, encodedSize);
    chromaprint_dealloc(encoded);
    return result;
}

AudioAlignment alignFingerprints(
    std::span<const std::uint32_t> subject,
    std::span<const std::uint32_t> other,
    int maxOffsetFrames)
{
    AudioAlignment best;
    if (subject.empty() || other.empty() || maxOffsetFrames < 0) {
        return best;
    }
    double bestBer = std::numeric_limits<double>::infinity();
    std::size_t bestOverlap = 0;
    int bestOffset = 0;

    for (int offset = -maxOffsetFrames; offset <= maxOffsetFrames; ++offset) {
        const std::size_t subjectStart = offset >= 0 ? static_cast<std::size_t>(offset) : 0;
        const std::size_t otherStart = offset < 0 ? static_cast<std::size_t>(-offset) : 0;
        if (subjectStart >= subject.size() || otherStart >= other.size()) {
            continue;
        }
        const std::size_t overlap = std::min(subject.size() - subjectStart, other.size() - otherStart);
        if (overlap == 0) {
            continue;
        }
        std::uint64_t errors = 0;
        for (std::size_t i = 0; i < overlap; ++i) {
            errors += static_cast<std::uint64_t>(std::popcount(subject[subjectStart + i] ^ other[otherStart + i]));
        }
        const double ber = static_cast<double>(errors) / (static_cast<double>(overlap) * 32.0);
        const bool better = (ber + 1e-12 < bestBer)
            || (std::abs(ber - bestBer) <= 1e-12
                && (overlap > bestOverlap || (overlap == bestOverlap && std::abs(offset) < std::abs(bestOffset))));
        if (better) {
            bestBer = ber;
            bestOverlap = overlap;
            bestOffset = offset;
        }
    }

    if (!std::isfinite(bestBer) || bestOverlap == 0) {
        return best;
    }
    best.bitErrorRate = bestBer;
    const double rawScore = std::clamp((1.0 - bestBer) * 10000.0, 0.0, 10000.0);
    best.score = static_cast<std::uint32_t>(std::llround(rawScore));
    best.overlapFrames = bestOverlap;
    best.overlapMs = static_cast<std::uint64_t>(std::llround(static_cast<double>(bestOverlap) * kChromaprintItemDurationMs));
    best.offsetFrames = bestOffset;
    best.offsetMs = static_cast<std::int64_t>(std::llround(static_cast<double>(bestOffset) * kChromaprintItemDurationMs));
    return best;
}

struct StreamingChromaprint::Impl {
    ChromaprintPtr ctx;
    int sampleRate = 0;
    std::size_t maxSamples = 0;
    std::size_t fedSamples = 0;
    bool failed = false;
};

StreamingChromaprint::StreamingChromaprint()
    : m_impl(new Impl)
{
}

StreamingChromaprint::~StreamingChromaprint()
{
    delete m_impl;
}

bool StreamingChromaprint::start(int sampleRate, int maxSeconds)
{
    reset();
    if (sampleRate <= 0 || maxSeconds <= 0) return false;
    ChromaprintPtr ctx(chromaprint_new(CHROMAPRINT_ALGORITHM_DEFAULT));
    if (!ctx || !chromaprint_start(ctx.get(), sampleRate, 1)) return false;
    m_impl->ctx = std::move(ctx);
    m_impl->sampleRate = sampleRate;
    m_impl->maxSamples = static_cast<std::size_t>(sampleRate) * static_cast<std::size_t>(maxSeconds);
    m_impl->fedSamples = 0;
    m_impl->failed = false;
    return true;
}

void StreamingChromaprint::feedMonoInt16(std::span<const std::int16_t> samples)
{
    if (!m_impl || !m_impl->ctx || m_impl->failed || samples.empty()) return;
    if (m_impl->fedSamples >= m_impl->maxSamples) return;
    const std::size_t remaining = m_impl->maxSamples - m_impl->fedSamples;
    const std::size_t count = std::min(samples.size(), remaining);
    constexpr std::size_t kChunk = 1 << 15;
    for (std::size_t off = 0; off < count; off += kChunk) {
        const std::size_t n = std::min(kChunk, count - off);
        if (!chromaprint_feed(m_impl->ctx.get(), samples.data() + off, static_cast<int>(n))) {
            m_impl->failed = true;
            return;
        }
        m_impl->fedSamples += n;
    }
}

void StreamingChromaprint::reset()
{
    if (!m_impl) return;
    m_impl->ctx.reset();
    m_impl->sampleRate = 0;
    m_impl->maxSamples = 0;
    m_impl->fedSamples = 0;
    m_impl->failed = false;
}

bool StreamingChromaprint::active() const noexcept
{
    return m_impl && m_impl->ctx && !m_impl->failed;
}

bool StreamingChromaprint::exhausted() const noexcept
{
    return m_impl && m_impl->ctx && m_impl->maxSamples > 0 && m_impl->fedSamples >= m_impl->maxSamples;
}

double StreamingChromaprint::capturedSeconds() const noexcept
{
    if (!m_impl || m_impl->sampleRate <= 0) return 0.0;
    return static_cast<double>(m_impl->fedSamples) / static_cast<double>(m_impl->sampleRate);
}

std::expected<ChromaprintResult, QString> StreamingChromaprint::finish(std::uint64_t fullDurationMs)
{
    if (!m_impl || !m_impl->ctx || m_impl->failed || m_impl->fedSamples == 0 || m_impl->sampleRate <= 0) {
        reset();
        return std::unexpected(QStringLiteral("Streaming chromaprint is not active"));
    }
    auto ctx = std::move(m_impl->ctx);
    const int rate = m_impl->sampleRate;
    const std::size_t fed = m_impl->fedSamples;
    reset();

    if (!chromaprint_finish(ctx.get())) {
        return std::unexpected(QStringLiteral("Failed to finalize streaming chromaprint"));
    }
    uint32_t *raw = nullptr;
    int size = 0;
    if (!chromaprint_get_raw_fingerprint(ctx.get(), &raw, &size) || raw == nullptr || size <= 0) {
        if (raw != nullptr) chromaprint_dealloc(raw);
        return std::unexpected(QStringLiteral("Streaming chromaprint returned an empty fingerprint"));
    }
    const auto packed = packRawFingerprint(std::span<const std::uint32_t>(raw, static_cast<std::size_t>(size)));
    chromaprint_dealloc(raw);
    if (packed.size() > kMaxChromaprintBytes) {
        return std::unexpected(QStringLiteral("Streaming chromaprint exceeds size limit"));
    }
    const auto decodedDurationMs = static_cast<std::uint64_t>(
        std::llround(static_cast<double>(fed) * 1000.0 / static_cast<double>(rate)));
    ChromaprintResult result;
    result.algorithm = kChromaprintAlgorithm;
    result.durationMs = fullDurationMs > 0 ? fullDurationMs : std::max<std::uint64_t>(1, decodedDurationMs);
    result.rawFingerprint = packed;
    result.fromFeaturesStore = false;
    return result;
}

} // namespace muzaiten::features
