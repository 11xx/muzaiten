#include "features/AudioFingerprint.h"

#include "native/Log.h"
#include "native/Process.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <sqlite3.h>

namespace muzaiten::features {
namespace {

constexpr int kDecodeTimeoutMs = 120'000;
// Matches CHROMAPRINT_ALGORITHM_DEFAULT (CHROMAPRINT_ALGORITHM_TEST2) from <chromaprint.h>.
constexpr int kChromaprintAlgorithmDefault = 1;
constexpr const char *kChromaprintEnvVar = "MUZAITEN_CHROMAPRINT_LIB";

struct ChromaprintContext;

struct ChromaprintApi {
    void *handle = nullptr;
    ChromaprintContext *(*create)(int algorithm) = nullptr;
    void (*destroy)(ChromaprintContext *ctx) = nullptr;
    int (*start)(ChromaprintContext *ctx, int sampleRate, int numChannels) = nullptr;
    int (*feed)(ChromaprintContext *ctx, const std::int16_t *data, int size) = nullptr;
    int (*finish)(ChromaprintContext *ctx) = nullptr;
    int (*getRawFingerprint)(ChromaprintContext *ctx, std::uint32_t **fingerprint, int *size) = nullptr;
    int (*encodeFingerprint)(const std::uint32_t *fp, int size, int algorithm,
                             char **encodedFp, int *encodedSize, int base64) = nullptr;
    void (*dealloc)(void *ptr) = nullptr;
};

struct LoaderState {
    std::mutex mutex;
    std::atomic<const ChromaprintApi *> defaultApi{nullptr};
    bool defaultLoadFailed = false;
    std::string defaultError;
    // Loaded handles stay open for process lifetime so libchromaprint and its
    // transitive runtime state remain valid across concurrent callers.
    std::unique_ptr<ChromaprintApi> ownedDefault;
    std::unordered_map<std::string, std::unique_ptr<ChromaprintApi>> loadedByOverride;
};

LoaderState &loaderState()
{
    static LoaderState state;
    return state;
}

template <typename Fn>
bool bindSymbol(void *handle, const char *name, Fn &slot, std::string &errorOut)
{
    (void)::dlerror();
    void *sym = ::dlsym(handle, name);
    const char *err = ::dlerror();
    if (sym == nullptr || err != nullptr) {
        errorOut = std::string("missing symbol '") + name + "'";
        if (err != nullptr && err[0] != '\0') {
            errorOut += ": ";
            errorOut += err;
        }
        return false;
    }
    std::memcpy(&slot, &sym, sizeof(slot));
    return true;
}

std::unique_ptr<ChromaprintApi> loadLibraryFromCandidate(const std::string &candidate, std::string &errorOut)
{
    (void)::dlerror();
    void *handle = ::dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        const char *err = ::dlerror();
        errorOut = err != nullptr && err[0] != '\0' ? std::string(err) : std::string("unknown dlopen error");
        return nullptr;
    }

    auto api = std::make_unique<ChromaprintApi>();
    api->handle = handle;
    std::string symErr;
    const bool ok =
        bindSymbol(handle, "chromaprint_new", api->create, symErr) &&
        bindSymbol(handle, "chromaprint_free", api->destroy, symErr) &&
        bindSymbol(handle, "chromaprint_start", api->start, symErr) &&
        bindSymbol(handle, "chromaprint_feed", api->feed, symErr) &&
        bindSymbol(handle, "chromaprint_finish", api->finish, symErr) &&
        bindSymbol(handle, "chromaprint_get_raw_fingerprint", api->getRawFingerprint, symErr) &&
        bindSymbol(handle, "chromaprint_encode_fingerprint", api->encodeFingerprint, symErr) &&
        bindSymbol(handle, "chromaprint_dealloc", api->dealloc, symErr);
    if (!ok) {
        ::dlclose(handle);
        errorOut = "incompatible Chromaprint library '" + candidate + "' (" + symErr + ")";
        return nullptr;
    }
    return api;
}

std::vector<std::string> defaultLibraryCandidates()
{
    std::vector<std::string> candidates;
    const auto pushUnique = [&](std::string_view name) {
        if (name.empty()) return;
        for (const auto &existing : candidates) {
            if (existing == name) return;
        }
        candidates.emplace_back(name);
    };
#ifdef MUZAITEN_CHROMAPRINT_SONAME
    pushUnique(MUZAITEN_CHROMAPRINT_SONAME);
#endif
    pushUnique("libchromaprint.so.1");
    pushUnique("libchromaprint.so");
    return candidates;
}

const ChromaprintApi *resolveChromaprintApi(std::string &errorOut)
{
    LoaderState &state = loaderState();

    if (const char *envOverride = std::getenv(kChromaprintEnvVar);
        envOverride != nullptr && envOverride[0] != '\0') {
        const std::string overridePath(envOverride);
        std::lock_guard<std::mutex> lock(state.mutex);
        if (const auto it = state.loadedByOverride.find(overridePath);
            it != state.loadedByOverride.end()) {
            return it->second.get();
        }
        std::string loadErr;
        auto loaded = loadLibraryFromCandidate(overridePath, loadErr);
        if (!loaded) {
            errorOut = std::string("Failed to load Chromaprint from ") + kChromaprintEnvVar
                + "='" + overridePath + "': " + loadErr;
            return nullptr;
        }
        const ChromaprintApi *raw = loaded.get();
        state.loadedByOverride.emplace(overridePath, std::move(loaded));
        return raw;
    }

    if (const ChromaprintApi *cached = state.defaultApi.load(std::memory_order_acquire)) {
        return cached;
    }

    std::lock_guard<std::mutex> lock(state.mutex);
    if (const ChromaprintApi *cached = state.defaultApi.load(std::memory_order_relaxed)) {
        return cached;
    }
    if (state.defaultLoadFailed) {
        errorOut = state.defaultError;
        return nullptr;
    }

    const auto candidates = defaultLibraryCandidates();
    std::string tried;
    std::string lastErr;
    for (const auto &candidate : candidates) {
        if (!tried.empty()) tried += ", ";
        tried += candidate;
        auto loaded = loadLibraryFromCandidate(candidate, lastErr);
        if (loaded) {
            const ChromaprintApi *raw = loaded.get();
            state.ownedDefault = std::move(loaded);
            state.defaultApi.store(raw, std::memory_order_release);
            return raw;
        }
    }

    state.defaultError = "Chromaprint library unavailable (tried " + tried + "): " + lastErr;
    state.defaultLoadFailed = true;
    errorOut = state.defaultError;
    native::logWarn("muzaiten.audio.fingerprint", state.defaultError);
    return nullptr;
}

struct ChromaprintDeleter {
    void (*destroy)(ChromaprintContext *) = nullptr;

    void operator()(ChromaprintContext *ctx) const noexcept
    {
        if (ctx != nullptr && destroy != nullptr) {
            destroy(ctx);
        }
    }
};

using ChromaprintPtr = std::unique_ptr<ChromaprintContext, ChromaprintDeleter>;

template <typename T>
T readLittleEndian(const std::uint8_t *src) noexcept
{
    T val{};
    std::memcpy(&val, src, sizeof(T));
    if constexpr (std::endian::native == std::endian::big) {
        val = std::byteswap(val);
    }
    return val;
}

template <typename T>
void writeLittleEndian(T val, std::uint8_t *dst) noexcept
{
    if constexpr (std::endian::native == std::endian::big) {
        val = std::byteswap(val);
    }
    std::memcpy(dst, &val, sizeof(T));
}

std::string compactProcessStderr(std::string_view stderrBytes)
{
    std::string out;
    out.reserve(std::min<std::size_t>(stderrBytes.size(), 240));
    bool prevSpace = true;
    for (const char ch : stderrBytes) {
        const bool isSpace = std::isspace(static_cast<unsigned char>(ch)) != 0;
        if (isSpace) {
            if (!prevSpace) {
                if (out.size() >= 240) break;
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            if (out.size() >= 240) break;
            out.push_back(ch);
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

} // namespace

bool AudioFingerprint::preload(std::string *errorOut)
{
    std::string err;
    if (resolveChromaprintApi(err) != nullptr) {
        if (errorOut != nullptr) {
            errorOut->clear();
        }
        return true;
    }
    if (errorOut != nullptr) {
        *errorOut = std::move(err);
    }
    return false;
}

bool AudioFingerprint::isAvailable(std::string *errorOut)
{
    return preload(errorOut);
}

std::vector<std::uint8_t> packRawFingerprint(std::span<const std::uint32_t> frames)
{
    std::vector<std::uint8_t> out(frames.size() * sizeof(std::uint32_t));
    for (std::size_t i = 0; i < frames.size(); ++i) {
        writeLittleEndian<std::uint32_t>(frames[i], out.data() + i * sizeof(std::uint32_t));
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
        frames[i] = readLittleEndian<std::uint32_t>(raw.data() + i * sizeof(std::uint32_t));
    }
    return frames;
}

std::expected<ChromaprintResult, std::string> fingerprintFromInt16Pcm(
    std::span<const std::int16_t> samples,
    int sampleRate,
    std::uint64_t fullDurationMs,
    int maxSeconds)
{
    if (sampleRate <= 0 || maxSeconds <= 0) {
        return std::unexpected(std::string("Invalid chromaprint sample rate or window"));
    }
    if (samples.empty()) {
        return std::unexpected(std::string("Empty PCM input for chromaprint"));
    }
    const std::size_t capped = std::min<std::size_t>(
        samples.size(),
        static_cast<std::size_t>(sampleRate) * static_cast<std::size_t>(maxSeconds));

    std::string loadError;
    const ChromaprintApi *api = resolveChromaprintApi(loadError);
    if (api == nullptr) {
        return std::unexpected(std::move(loadError));
    }

    ChromaprintPtr ctx(api->create(kChromaprintAlgorithmDefault), ChromaprintDeleter{api->destroy});
    if (!ctx) {
        return std::unexpected(std::string("Failed to create chromaprint context"));
    }
    if (!api->start(ctx.get(), sampleRate, 1)) {
        return std::unexpected(std::string("Failed to start chromaprint context"));
    }
    constexpr std::size_t kFeedChunk = 1 << 16;
    for (std::size_t offset = 0; offset < capped; offset += kFeedChunk) {
        const std::size_t count = std::min(kFeedChunk, capped - offset);
        if (!api->feed(ctx.get(), samples.data() + offset, static_cast<int>(count))) {
            return std::unexpected(std::string("Failed to feed PCM to chromaprint"));
        }
    }
    if (!api->finish(ctx.get())) {
        return std::unexpected(std::string("Failed to finalize chromaprint"));
    }

    std::uint32_t *raw = nullptr;
    int size = 0;
    if (!api->getRawFingerprint(ctx.get(), &raw, &size) || raw == nullptr || size <= 0) {
        if (raw != nullptr) {
            api->dealloc(raw);
        }
        return std::unexpected(std::string("Chromaprint returned an empty fingerprint"));
    }
    const auto packed = packRawFingerprint(std::span<const std::uint32_t>(raw, static_cast<std::size_t>(size)));
    api->dealloc(raw);
    if (packed.size() > kMaxChromaprintBytes) {
        return std::unexpected(std::string("Chromaprint fingerprint exceeds size limit"));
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

std::expected<ChromaprintResult, std::string> fingerprintFromFloatPcm(
    std::span<const float> samples,
    int sampleRate,
    int maxSeconds)
{
    if (sampleRate <= 0 || maxSeconds <= 0) {
        return std::unexpected(std::string("Invalid chromaprint sample rate or window"));
    }
    if (samples.empty()) {
        return std::unexpected(std::string("Empty PCM input for chromaprint"));
    }
    std::string loadError;
    if (!AudioFingerprint::preload(&loadError)) {
        return std::unexpected(std::move(loadError));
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

std::expected<ChromaprintResult, std::string> decodeAndFingerprintFile(
    std::string_view path,
    std::optional<std::uint64_t> knownDurationMs,
    int maxSeconds,
    const std::function<bool()> &cancelled)
{
    std::error_code ec;
    if (path.empty() || !std::filesystem::exists(std::filesystem::path(path), ec)) {
        return std::unexpected("Audio file does not exist: " + std::string(path));
    }
    if (maxSeconds <= 0) {
        return std::unexpected(std::string("Invalid chromaprint window"));
    }
    std::string loadError;
    if (!AudioFingerprint::preload(&loadError)) {
        return std::unexpected(std::move(loadError));
    }

    native::ProcessSpec spec;
    spec.executable = "ffmpeg";
    spec.args = {
        "-hide_banner",
        "-loglevel",
        "error",
        "-i",
        std::string(path),
        "-vn",
        "-t",
        std::to_string(maxSeconds),
        "-f",
        "s16le",
        "-ac",
        "1",
        "-ar",
        std::to_string(kChromaprintDecodeSampleRateHz),
        "-",
    };

    const std::size_t maxBytes = static_cast<std::size_t>(maxSeconds) * kChromaprintDecodeSampleRateHz
        * sizeof(std::int16_t) + (1u << 20);
    const native::ProcessResult proc = native::runSync(
        spec,
        std::chrono::milliseconds(kDecodeTimeoutMs),
        {},
        maxBytes,
        cancelled);

    if (proc.cancelled) {
        return std::unexpected(std::string("Fingerprinting cancelled"));
    }
    if (!proc.error.empty()) {
        return std::unexpected("Failed to spawn ffmpeg for " + std::string(path) + ": " + proc.error);
    }
    if (proc.timedOut) {
        return std::unexpected("ffmpeg timed out decoding " + std::string(path));
    }
    if (proc.termSignal != 0 || proc.exitCode != 0) {
        const std::string detail = compactProcessStderr(proc.stderrData);
        return std::unexpected("ffmpeg decode failed for " + std::string(path)
            + (detail.empty() ? std::string() : ": " + detail));
    }

    const std::size_t sampleCount = proc.stdoutData.size() / sizeof(std::int16_t);
    if (sampleCount == 0) {
        return std::unexpected("ffmpeg produced empty PCM for " + std::string(path));
    }
    std::vector<std::int16_t> samples(sampleCount);
    const auto *src = reinterpret_cast<const std::uint8_t *>(proc.stdoutData.data());
    for (std::size_t i = 0; i < sampleCount; ++i) {
        samples[i] = readLittleEndian<std::int16_t>(src + i * sizeof(std::int16_t));
    }

    const std::uint64_t durationHint = knownDurationMs && *knownDurationMs > 0 ? *knownDurationMs : 0;
    return fingerprintFromInt16Pcm(samples, kChromaprintDecodeSampleRateHz, durationHint, maxSeconds);
}

std::optional<ChromaprintResult> readFromFeaturesStore(
    std::string_view featuresDbPath,
    std::string_view nativePath,
    std::int64_t mtimeSeconds,
    std::int64_t fileSize)
{
    std::error_code ec;
    if (featuresDbPath.empty() || nativePath.empty() || fileSize <= 0
        || !std::filesystem::exists(std::filesystem::path(featuresDbPath), ec)) {
        return std::nullopt;
    }
    sqlite3 *rawDb = nullptr;
    const std::string dbPathStr(featuresDbPath);
    if (sqlite3_open_v2(dbPathStr.c_str(), &rawDb,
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
    sqlite3_bind_text(stmt.get(), 1, nativePath.data(), static_cast<int>(nativePath.size()), SQLITE_TRANSIENT);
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

std::expected<std::string, std::string> encodeForAcoustId(
    std::span<const std::uint8_t> raw,
    std::uint32_t algorithm)
{
    const auto frames = unpackRawFingerprint(raw);
    if (frames.empty()) {
        return std::unexpected(std::string("Invalid raw chromaprint fingerprint bytes"));
    }
    if (algorithm < 1 || algorithm > 5) {
        return std::unexpected("Unsupported chromaprint algorithm: " + std::to_string(algorithm));
    }
    std::string loadError;
    const ChromaprintApi *api = resolveChromaprintApi(loadError);
    if (api == nullptr) {
        return std::unexpected(std::move(loadError));
    }
    const int cAlgorithm = static_cast<int>(algorithm) - 1;
    char *encoded = nullptr;
    int encodedSize = 0;
    if (!api->encodeFingerprint(frames.data(), static_cast<int>(frames.size()),
            cAlgorithm, &encoded, &encodedSize, 1) || encoded == nullptr || encodedSize <= 0) {
        if (encoded != nullptr) {
            api->dealloc(encoded);
        }
        return std::unexpected(std::string("Failed to encode chromaprint fingerprint for AcoustID"));
    }
    std::string result(encoded, static_cast<std::size_t>(encodedSize));
    api->dealloc(encoded);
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
    const ChromaprintApi *api = nullptr;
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
    std::string loadError;
    const ChromaprintApi *api = resolveChromaprintApi(loadError);
    if (api == nullptr) return false;
    ChromaprintPtr ctx(api->create(kChromaprintAlgorithmDefault), ChromaprintDeleter{api->destroy});
    if (!ctx || !api->start(ctx.get(), sampleRate, 1)) return false;
    m_impl->api = api;
    m_impl->ctx = std::move(ctx);
    m_impl->sampleRate = sampleRate;
    m_impl->maxSamples = static_cast<std::size_t>(sampleRate) * static_cast<std::size_t>(maxSeconds);
    m_impl->fedSamples = 0;
    m_impl->failed = false;
    return true;
}

void StreamingChromaprint::feedMonoInt16(std::span<const std::int16_t> samples)
{
    if (!m_impl || !m_impl->api || !m_impl->ctx || m_impl->failed || samples.empty()) return;
    if (m_impl->fedSamples >= m_impl->maxSamples) return;
    const std::size_t remaining = m_impl->maxSamples - m_impl->fedSamples;
    const std::size_t count = std::min(samples.size(), remaining);
    constexpr std::size_t kChunk = 1 << 15;
    for (std::size_t off = 0; off < count; off += kChunk) {
        const std::size_t n = std::min(kChunk, count - off);
        if (!m_impl->api->feed(m_impl->ctx.get(), samples.data() + off, static_cast<int>(n))) {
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
    m_impl->api = nullptr;
    m_impl->sampleRate = 0;
    m_impl->maxSamples = 0;
    m_impl->fedSamples = 0;
    m_impl->failed = false;
}

bool StreamingChromaprint::active() const noexcept
{
    return m_impl && m_impl->api && m_impl->ctx && !m_impl->failed;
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

std::expected<ChromaprintResult, std::string> StreamingChromaprint::finish(std::uint64_t fullDurationMs)
{
    if (!m_impl || !m_impl->api || !m_impl->ctx || m_impl->failed || m_impl->fedSamples == 0 || m_impl->sampleRate <= 0) {
        reset();
        return std::unexpected(std::string("Streaming chromaprint is not active"));
    }
    const ChromaprintApi *api = m_impl->api;
    auto ctx = std::move(m_impl->ctx);
    const int rate = m_impl->sampleRate;
    const std::size_t fed = m_impl->fedSamples;
    reset();

    if (!api->finish(ctx.get())) {
        return std::unexpected(std::string("Failed to finalize streaming chromaprint"));
    }
    std::uint32_t *raw = nullptr;
    int size = 0;
    if (!api->getRawFingerprint(ctx.get(), &raw, &size) || raw == nullptr || size <= 0) {
        if (raw != nullptr) api->dealloc(raw);
        return std::unexpected(std::string("Streaming chromaprint returned an empty fingerprint"));
    }
    const auto packed = packRawFingerprint(std::span<const std::uint32_t>(raw, static_cast<std::size_t>(size)));
    api->dealloc(raw);
    if (packed.size() > kMaxChromaprintBytes) {
        return std::unexpected(std::string("Streaming chromaprint exceeds size limit"));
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
