#include "app/AppPaths.h"
#include <cassert>
#include <charconv>
#include <format>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include "native/Utf8.h"
#include "app/StoreGeneration.h"
#include "core/AllocatorTuning.h"
#include "db/Database.h"
#include "db/SqlUtil.h"
#include "domain/CoreStore.h"
#include "features/AnalysisSource.h"
#include "features/AudioFingerprint.h"
#include "features/FeatureStoreIndexes.h"
#include "features/FeatureStoreLock.h"
#include "features/ProviderClient.h"
#include "features/Sha256Stream.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/SqliteDb.h"
#include "musicdata/ReaderRules.h"
#include "projections/FeaturesProjection.h"
#include "fs/MediaProbe.h"
#include "indexer/DecodeGate.h"
#include "indexer/Dsp.h"
#include "indexer/FeaturesPack.h"
#include "indexer/PcmBuffer.h"
#include "indexer/StagingBuffer.h"
#include "runtime/LocalCatalogue.h"
#include "scanner/LibraryScanner.h"
#include "core/Version.h"

#include "native/BinaryStream.h"
#include "native/ScopeGuard.h"


#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>

#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {

constexpr int kSchemaVersion = 5;
constexpr int kProcessTimeoutMs = 10 * 60 * 1000;

int decodeTimeoutMs()
{
    // Tests shorten the wait for a decoder that never finishes.
    const char *text = std::getenv("MUZAITEN_TEST_DECODE_TIMEOUT_MS");
    const int milliseconds = text != nullptr ? std::atoi(text) : 0;
    return milliseconds > 0 ? milliseconds : kProcessTimeoutMs;
}

// Reader threads that stage compressed bytes ahead of the decode slots. A few
// concurrent sequential reads saturate a network link; the byte budget, not
// this count, bounds how far they run ahead.
constexpr std::size_t kStagingReaders = 4;
// Decoded bytes the admitted tracks of one analysis pool may reserve
// together (canonical PCM plus the analysis buffers that scale with it). A
// four-minute track reserves about 36 MB and an hour-long one about 470 MB,
// so ordinary music is never held back below about 28 workers while hour-long
// tracks run two at a time.
constexpr std::int64_t kDefaultDecodeBudgetBytes = std::int64_t{1} << 30;
// Canonical PCM one track may decode before it is reported oversized: about
// 6.8 hours of audio at 22,050 Hz mono f32, over twice a three-hour track.
constexpr std::int64_t kDefaultDecodeCeilingBytes = std::int64_t{2} << 30;
// Decoded PCM a running decode reserves beyond its estimate at a time.
constexpr std::int64_t kDecodeGrowthBytes = std::int64_t{8} << 20;
// Chromaprint reads at most this much of each track.
constexpr int kFingerprintSeconds = 120;
constexpr int kProviderStatusTimeoutMs = 30'000;
constexpr double kChromaprintBerThreshold = 0.15;
constexpr int kChromaprintOffsetFrames = 3;
constexpr std::int64_t kDurationBucketMs = 2'000;
constexpr const char *kExtractor = "muzaiten-dsp";
constexpr const char *kSemanticModel = "laion-clap-music-audioset";
constexpr const char *kSemanticCheckpoint = "music_audioset_epoch_15_esc_90.14.pt";
constexpr const char *kSemanticCheckpointSha256 = "fae3e9c087f2909c28a09dc31c8dfcdacbc42ba44c70e972b58c1bd1caf6dedd";
constexpr const char *kSemanticFeatureRevision = "clap-htsat-base-audio-window-v1";
// Outcome of a file that could not be read. It is counted and never stored, so
// the results of an earlier analysis stay and the next run tries again.
constexpr const char *kUnavailable = "unavailable";
std::atomic_bool g_stopRequested = false;
bool g_progressJsonl = false;
std::string g_progressRequestId;

enum class Stage {
    Identity,
    Features,
    All,
};

enum class Power {
    Unspecified,
    Background,
    Balanced,
    Turbo,
};

struct RefreshOptions {
    StoreFile libraryPath;
    // Set when the selected generation supplies the songs. The library file
    // then holds only the source folders and the scan settings.
    std::shared_ptr<const muzaiten::domain::CorePath> corePath;
    std::string featuresPath;
    StoreFile statePath;
    std::string providerPath;
    Stage stage = Stage::All;
    Power power = Power::Unspecified;
    int limit = -1;
    int jobs = 0;
    std::optional<int> semanticDecodeWorkers;
    // Byte budget for staging compressed files ahead of decode; 0 disables
    // staging. Unset means the state setting decides.
    std::optional<std::int64_t> stagingBytes;
    // Decoded-memory budget (0 disables it) and per-track PCM ceiling. Unset
    // means the state setting, then the built-in default, decides.
    std::optional<std::int64_t> decodeBudgetBytes;
    std::optional<std::int64_t> decodeCeilingBytes;
    bool json = false;
    bool progress = false;
    bool verbose = false;
    // Measures every listed song again, stored results and failures included.
    bool force = false;
    std::optional<bool> semantic;
};

struct EffectivePower {
    Power power = Power::Turbo;
    int jobs = 1;
};

struct StatusOptions {
    std::string featuresPath;
    StoreFile statePath;
    std::string providerPath;
    bool json = false;
    // Only the provider: no feature-store path is resolved or opened.
    bool semanticOnly = false;
};

struct IndexesOptions {
    std::string featuresPath;
    bool json = false;
};

struct ProviderOptions {
    std::string featuresPath;
    StoreFile statePath;
    std::string providerPath;
    std::string device = "auto";
    std::string components = "full";
    std::string text;
    bool json = false;
    bool progress = false;
    bool force = false;
};

struct Candidate {
    std::string path;
    std::int64_t mtime = 0;
    std::int64_t size = 0;
    // Group membership before this path was selected for re-analysis. The
    // file upsert clears content_group_id; retaining the old id in memory
    // lets the normal scan recompute only the component whose changed member
    // may have split or merged. -1 means a genuinely new/previously
    // ungrouped path.
    std::int64_t previousGroupId = -1;
    // The library's tag duration, 0 when unknown. Only sizes the decode
    // buffer up front; identity and features come from the decode itself.
    std::int64_t durationMs = 0;
};

struct DecodedAudio {
    PcmBuffer pcm;
    // Hex SHA-256 of ffmpeg's raw f32le output; empty when not requested.
    std::string decodeHash;
    std::int64_t durationMs = 0;
    // Time spent hashing, a part of the decode's wall time.
    std::int64_t hashMs = 0;

    std::span<const float> samples() const { return pcm.samples(); }
};

struct StageTimings {
    // Time the decode slot waited for the file's staged bytes; 0 when the
    // file is read from its path.
    std::int64_t stageWaitMs = 0;
    std::int64_t decodeMs = 0;
    std::int64_t hashMs = 0;
    std::int64_t dspMs = 0;
    std::int64_t fpMs = 0;
};

struct TimingAccumulator {
    std::vector<std::int64_t> stageWait;
    std::vector<std::int64_t> decode;
    std::vector<std::int64_t> hash;
    std::vector<std::int64_t> dsp;
    std::vector<std::int64_t> fp;

    void reserve(std::size_t count)
    {
        stageWait.reserve(count);
        decode.reserve(count);
        hash.reserve(count);
        dsp.reserve(count);
        fp.reserve(count);
    }

    void add(const StageTimings &timings)
    {
        stageWait.push_back(timings.stageWaitMs);
        decode.push_back(timings.decodeMs);
        hash.push_back(timings.hashMs);
        dsp.push_back(timings.dspMs);
        fp.push_back(timings.fpMs);
    }
};

struct FileAnalysis {
    std::string sourceVersion, sourceKey;
    Candidate candidate;
    std::int64_t durationMs = -1;
    std::string decodeHash;
    std::string chromaprint;
    std::optional<Dsp::ScalarFeatures> scalars;
    std::string status = "decode_failed";
    StageTimings timings;
    // Where ffmpeg read the file from: "path", "pipe" (staged bytes), or
    // "fallback" (staged bytes failed, path succeeded).
    std::string decodeInput = "path";
    // A stop interrupted the analysis; nothing of it is written.
    bool canceled = false;
};

struct GroupRow {
    std::string path;
    std::int64_t durationMs = 0;
    std::string decodeHash;
    std::vector<std::int32_t> chromaprint;
    std::int64_t oldGroupId = -1; // pre-regroup content_group_id; -1 = none
};

struct ScalarExtraction {
    bool known = false;
    Dsp::ScalarFeatures features;
};

using muzaiten::native::AsyncProcess;
using muzaiten::native::EventLoop;
using muzaiten::native::Json;
using muzaiten::native::ProcessSpec;
using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteStmt;

std::string toStdString(const std::string &s)
{
    const std::string utf8 = s;
    return std::string(utf8.data(), static_cast<std::size_t>(utf8.size()));
}

std::string toQString(std::string_view sv)
{
    return std::string(sv);
}

bool vecContains(const std::vector<std::string> &v, std::string_view needle)
{
    return std::ranges::any_of(v, [needle](const std::string &s) { return s == needle; });
}

std::string joinStrings(const std::vector<std::string> &v, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i > 0) out.append(sep);
        out.append(v[i]);
    }
    return out;
}

std::string takeFirst(std::vector<std::string> &v)
{
    std::string first = std::move(v.front());
    v.erase(v.begin());
    return first;
}

bool parseIntStrict(std::string_view text, int &out) noexcept
{
    const auto trimmed = muzaiten::native::trim(text);
    if (trimmed.empty()) return false;
    int value = 0;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    if (ec != std::errc{} || ptr != trimmed.data() + trimmed.size()) return false;
    out = value;
    return true;
}

std::int64_t parseInt64Or(std::string_view text, std::int64_t fallback = 0) noexcept
{
    const auto trimmed = muzaiten::native::trim(text);
    if (trimmed.empty()) return fallback;
    std::int64_t value = fallback;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    return (ec == std::errc{} && ptr == trimmed.data() + trimmed.size()) ? value : fallback;
}

double parseDoubleOr(std::string_view text, double fallback = 0.0) noexcept
{
    const auto trimmed = muzaiten::native::trim(text);
    if (trimmed.empty()) return fallback;
    double value = fallback;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    return (ec == std::errc{} && ptr == trimmed.data() + trimmed.size()) ? value : fallback;
}

template <typename Map, typename Key>
auto mapValue(const Map &m, const Key &key) -> typename Map::mapped_type
{
    const auto it = m.find(key);
    return it != m.end() ? it->second : typename Map::mapped_type{};
}

std::filesystem::path qtFsPath(const std::string &path)
{
    return std::filesystem::path(toStdString(path));
}

std::string colQString(const SqliteStmt &stmt, int col)
{
    if (stmt.columnIsNull(col)) return {};
    return toQString(stmt.columnTextView(col));
}

bool bindQText(SqliteStmt &stmt, int index, const std::string &value)
{
    if (value.empty()) return stmt.bindNull(index);
    return stmt.bind(index, toStdString(value));
}

bool bindQBlob(SqliteStmt &stmt, int index, const std::string &value)
{
    if (value.empty()) return stmt.bindNull(index);
    return stmt.bindBlob(index, std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(value.data()), static_cast<std::size_t>(value.size())));
}

std::int64_t currentEpochSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

Json stringListToJsonArray(const std::vector<std::string> &list)
{
    Json arr = Json::array();
    for (const std::string &item : list) {
        arr.push_back(toStdString(item));
    }
    return arr;
}

void writeLine(FILE *stream, std::string_view line)
{
    if (!line.empty()) {
        std::fwrite(line.data(), 1, line.size(), stream);
    }
    std::fputc('\n', stream);
    std::fflush(stream);
}

std::string canonicalPathOrAbsolute(const std::string &path)
{
    const std::filesystem::path fsPath = qtFsPath(path);
    if (fsPath.empty()) return {};
    std::error_code ec;
    const std::filesystem::path canon = std::filesystem::canonical(fsPath, ec);
    if (!ec && !canon.empty()) return canon.string();
    ec.clear();
    const std::filesystem::path abs = std::filesystem::absolute(fsPath, ec);
    return (!ec && !abs.empty()) ? abs.string() : fsPath.string();
}

std::string sqliteImmutableFileUri(std::string_view canonicalPath)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string uri = "file://";
    uri.reserve(canonicalPath.size() + 32);
    for (unsigned char c : canonicalPath) {
        const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
            || c == '/' || c == '-' || c == '_' || c == '.' || c == '~';
        if (safe) {
            uri.push_back(static_cast<char>(c));
        } else {
            uri.push_back('%');
            uri.push_back(kHex[(c >> 4u) & 0x0Fu]);
            uri.push_back(kHex[c & 0x0Fu]);
        }
    }
    uri += "?immutable=1";
    return uri;
}

std::string readStateSetting(const StoreFile &state, const std::string &key, const std::string &fallback = {})
{
    const std::string statePath = state.path();
    std::error_code ec;
    if (!std::filesystem::exists(qtFsPath(statePath), ec)) {
        return fallback;
    }
    SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(qtFsPath(statePath), opts);
    if (!opened) {
        return fallback;
    }
    auto stmt = opened->prepare("SELECT value FROM settings WHERE key = ?;");
    if (!stmt) {
        return fallback;
    }
    bindQText(*stmt, 1, key);
    auto row = stmt->step();
    return row && *row ? colQString(*stmt, 0) : fallback;
}

bool settingEnabled(const std::string &value)
{
    const std::string normalized = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(value));
    return normalized == "1" || normalized == "true"
        || normalized == "yes" || normalized == "on";
}

[[noreturn]] void fail(const std::string &message)
{
    throw std::runtime_error(message);
}

class CommandError final : public std::runtime_error {
public:
    CommandError(int code, const std::string &message)
        : std::runtime_error(message)
        , m_code(code)
    {
    }

    int code() const { return m_code; }

private:
    int m_code;
};

[[noreturn]] void failWithCode(int code, const std::string &message)
{
    throw CommandError(code, message);
}

void requestStop(int)
{
    g_stopRequested.store(true, std::memory_order_relaxed);
}

bool stopRequested()
{
    return g_stopRequested.load(std::memory_order_relaxed);
}

std::size_t hardwareThreads()
{
    return std::max<std::size_t>(1, std::thread::hardware_concurrency());
}

std::string powerName(Power power)
{
    switch (power) {
    case Power::Background:
        return "background";
    case Power::Balanced:
        return "balanced";
    case Power::Turbo:
    case Power::Unspecified:
        return "turbo";
    }
    return "turbo";
}

EffectivePower resolvePower(const RefreshOptions &options)
{
    const std::size_t cores = hardwareThreads();
    const Power effectivePower = options.power == Power::Unspecified ? Power::Turbo : options.power;
    int mappedJobs = static_cast<int>(cores);
    if (effectivePower == Power::Background) {
        mappedJobs = static_cast<int>(std::max<std::size_t>(1, cores / 4));
    } else if (effectivePower == Power::Balanced) {
        mappedJobs = static_cast<int>(std::max<std::size_t>(2, cores / 2));
    }
    if (options.jobs > 0) {
        mappedJobs = options.jobs;
    }
    return {effectivePower, std::max(1, mappedJobs)};
}

void applyPowerPriority(Power power)
{
#ifdef __linux__
    if (power == Power::Background) {
        setpriority(PRIO_PROCESS, 0, 19);
        constexpr int ioprioWhoProcess = 1;
        constexpr int ioprioClassIdle = 3;
        constexpr int ioprioClassShift = 13;
        syscall(SYS_ioprio_set, ioprioWhoProcess, 0, ioprioClassIdle << ioprioClassShift);
    } else if (power == Power::Balanced) {
        setpriority(PRIO_PROCESS, 0, 10);
    }
#else
    (void)(power);
#endif
}

std::int64_t elapsedMs(std::chrono::steady_clock::time_point started)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - started)
        .count();
}

void execSql(SqliteDb &database, const std::string &sql)
{
    if (auto res = database.exec(toStdString(sql)); !res) {
        fail(toQString(res.error()) + ": " + sql);
    }
}

void execSql(SqliteDb &database, std::string_view sql)
{
    if (auto res = database.exec(sql); !res) {
        fail(toQString(res.error()) + ": " + toQString(sql));
    }
}

void execSql(SqliteDb &database, const char *sql)
{
    execSql(database, std::string_view(sql ? sql : ""));
}

SqliteStmt prepareOrFail(const SqliteDb &database, std::string_view sql)
{
    auto stmt = database.prepare(sql);
    if (!stmt) {
        fail(toQString(stmt.error()) + ": " + toQString(sql));
    }
    return std::move(*stmt);
}

SqliteStmt prepareOrFail(const SqliteDb &database, const char *sql)
{
    return prepareOrFail(database, std::string_view(sql ? sql : ""));
}

SqliteStmt prepareOrFail(const SqliteDb &database, const std::string &sql)
{
    return prepareOrFail(database, std::string_view(sql));
}

void execPrepared(SqliteStmt &stmt)
{
    if (auto res = stmt.exec(); !res) {
        fail(toQString(res.error()));
    }
}

bool stepOrFail(SqliteStmt &stmt)
{
    auto res = stmt.step();
    if (!res) {
        fail(toQString(res.error()));
    }
    return *res;
}

class SqlTransaction final {
public:
    explicit SqlTransaction(SqliteDb &database, const std::string &context)
        : m_database(database)
        , m_context(context)
    {
        if (auto res = m_database.exec("BEGIN;"); !res) {
            fail(std::format("starting {}: {}", m_context, toQString(res.error())));
        }
    }

    ~SqlTransaction()
    {
        if (!m_committed && m_database.isOpen()) {
            (void)m_database.exec("ROLLBACK;");
        }
    }

    void commit()
    {
        if (auto res = m_database.exec("COMMIT;"); !res) {
            fail(std::format("committing {}: {}", m_context, toQString(res.error())));
        }
        m_committed = true;
    }

private:
    SqliteDb &m_database;
    std::string m_context;
    bool m_committed = false;
};

void bindOptionalDouble(SqliteStmt &stmt, int index, const std::optional<double> &value)
{
    if (value) {
        stmt.bind(index, *value);
    } else {
        stmt.bindNull(index);
    }
}

void bindScalarField(SqliteStmt &stmt, int index,
                     const std::optional<Dsp::ScalarFeatures> &features,
                     double Dsp::ScalarFeatures::*member)
{
    if (features) {
        stmt.bind(index, (*features).*member);
    } else {
        stmt.bindNull(index);
    }
}

// Shared by the group-features and file_features upserts: both tables carry
// the same ten scalar columns after their key.
void bindScalarFieldsAfterKey(SqliteStmt &stmt, const std::optional<Dsp::ScalarFeatures> &features)
{
    int bindIndex = 2;
    bindOptionalDouble(stmt, bindIndex++, features ? features->tempoBpm : std::nullopt);
    bindOptionalDouble(stmt, bindIndex++, features ? features->loudnessLufs : std::nullopt);
    bindOptionalDouble(stmt, bindIndex++, features ? features->loudnessStdDb : std::nullopt);
    bindScalarField(stmt, bindIndex++, features, &Dsp::ScalarFeatures::spectralCentroidMeanHz);
    bindScalarField(stmt, bindIndex++, features, &Dsp::ScalarFeatures::spectralCentroidStdHz);
    bindScalarField(stmt, bindIndex++, features, &Dsp::ScalarFeatures::spectralFlatnessMean);
    bindScalarField(stmt, bindIndex++, features, &Dsp::ScalarFeatures::zeroCrossingRate);
    bindScalarField(stmt, bindIndex++, features, &Dsp::ScalarFeatures::onsetRateHz);
    bindOptionalDouble(stmt, bindIndex++, features ? features->energy : std::nullopt);
    stmt.bind(bindIndex++, std::string_view(kExtractor));
    stmt.bind(bindIndex, std::string_view(Dsp::kDspVersion));
}

void bindScalarRow(SqliteStmt &stmt, std::int64_t groupId, const std::optional<Dsp::ScalarFeatures> &features)
{
    stmt.resetAndClear();
    stmt.bind(1, groupId);
    bindScalarFieldsAfterKey(stmt, features);
}

void bindScalarRow(SqliteStmt &stmt, const std::string &path, const std::optional<Dsp::ScalarFeatures> &features)
{
    stmt.resetAndClear();
    bindQText(stmt, 1, path);
    bindScalarFieldsAfterKey(stmt, features);
}

void refuseNewerSchema(const SqliteDb &database, const std::string &path);

SqliteDb openFeaturesDatabase(const std::string &path)
{
    const std::filesystem::path fsPath = qtFsPath(path);
    const std::filesystem::path parentDir = fsPath.parent_path();
    if (!parentDir.empty() && !muzaiten::native::ensureDir(parentDir)) {
        fail(std::format("could not create {}", toQString(parentDir.string())));
    }

    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = true;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(qtFsPath(path), opts);
    if (!opened) {
        fail(std::format("opening {}: {}", path, toQString(opened.error())));
    }
    // The journal mode stays in the file, so a refused store keeps its own.
    refuseNewerSchema(*opened, path);
    execSql(*opened, "PRAGMA journal_mode = WAL;");
    return std::move(*opened);
}

std::vector<std::string> tableColumns(const SqliteDb &database, const std::string &table)
{
    auto query = prepareOrFail(database, std::format("PRAGMA table_info({})", table));
    std::vector<std::string> columns;
    while (stepOrFail(query)) {
        columns.push_back(colQString(query, 1));
    }
    return columns;
}

bool featuresTableHasCurrentShape(const SqliteDb &database)
{
    const std::vector<std::string> columns = tableColumns(database, "features");
    const std::vector<std::string> expected{
        "content_group_id",
        "tempo_bpm",
        "loudness_lufs",
        "loudness_std_db",
        "spectral_centroid_mean_hz",
        "spectral_centroid_std_hz",
        "spectral_flatness_mean",
        "zero_crossing_rate",
        "onset_rate_hz",
        "energy",
        "extractor",
        "version",
    };
    return columns == expected;
}

void initSemanticSchema(SqliteDb &database)
{
    SqlTransaction transaction(database, "semantic schema migration");
    execSql(database,
            "CREATE TABLE IF NOT EXISTS semantic_generations("
            " id INTEGER PRIMARY KEY AUTOINCREMENT,"
            " capability TEXT NOT NULL,"
            " model TEXT NOT NULL,"
            " checkpoint_sha256 TEXT NOT NULL,"
            " feature_revision TEXT NOT NULL,"
            " vector_dim INTEGER NOT NULL,"
            " provider_path TEXT,"
            " provider_version TEXT,"
            " created_at INTEGER NOT NULL,"
            " completed_at INTEGER,"
            " active INTEGER NOT NULL DEFAULT 0,"
            " UNIQUE(capability, model, checkpoint_sha256, feature_revision, vector_dim));");

    const bool legacyEmbeddings = database.hasTable("embeddings")
        && !vecContains(tableColumns(database, "embeddings"), "generation_id");
    const bool legacyNeighbors = database.hasTable("track_neighbors")
        && !vecContains(tableColumns(database, "track_neighbors"), "generation_id");
    if (legacyEmbeddings) {
        execSql(database, "ALTER TABLE embeddings RENAME TO embeddings_v4;");
    }
    if (legacyNeighbors) {
        execSql(database, "ALTER TABLE track_neighbors RENAME TO track_neighbors_v4;");
    }
    execSql(database,
            "CREATE TABLE IF NOT EXISTS embeddings("
            " content_group_id INTEGER NOT NULL,"
            " generation_id INTEGER NOT NULL,"
            " dim INTEGER NOT NULL,"
            " vector BLOB NOT NULL,"
            " PRIMARY KEY(content_group_id, generation_id),"
            " FOREIGN KEY(generation_id) REFERENCES semantic_generations(id));");
    execSql(database,
            "CREATE TABLE IF NOT EXISTS track_neighbors("
            " content_group_id INTEGER NOT NULL,"
            " neighbor_group_id INTEGER NOT NULL,"
            " rank INTEGER NOT NULL,"
            " cosine REAL NOT NULL,"
            " generation_id INTEGER NOT NULL,"
            " algorithm_revision TEXT NOT NULL,"
            " top_k INTEGER NOT NULL,"
            " PRIMARY KEY(content_group_id, generation_id, rank),"
            " FOREIGN KEY(generation_id) REFERENCES semantic_generations(id));");

    const bool hasLegacyEmbeddings = database.hasTable("embeddings_v4");
    const bool hasLegacyNeighbors = database.hasTable("track_neighbors_v4");
    if (!hasLegacyEmbeddings) {
        if (hasLegacyNeighbors) {
            execSql(database, "DROP TABLE track_neighbors_v4;");
        }
        transaction.commit();
        return;
    }

    bool known = false;
    int dimension = 0;
    int rowCount = 0;
    {
        auto provenance = prepareOrFail(
            database,
            "SELECT COUNT(DISTINCT model || char(0) || version || char(0) || dim),"
            " MIN(model), MIN(version), MIN(dim), COUNT(*) FROM embeddings_v4;");
        if (!stepOrFail(provenance)) {
            fail("embeddings_v4 summary returned no row");
        }
        dimension = provenance.columnInt(3);
        rowCount = provenance.columnInt(4);
        known = provenance.columnInt(0) == 1
            && colQString(provenance, 1) == kSemanticModel
            && colQString(provenance, 2) == kSemanticCheckpoint
            && dimension == 512;
    }
    if (rowCount > 0) {
        const std::string model = known ? kSemanticModel : "legacy-unknown";
        const std::string checkpoint = known ? kSemanticCheckpointSha256 : "unknown";
        const std::string revision = known ? kSemanticFeatureRevision : "unknown";
        std::int64_t generationId = -1;
        {
            auto existing = prepareOrFail(
                database,
                "SELECT id FROM semantic_generations WHERE capability = 'clap' AND model = ?"
                " AND checkpoint_sha256 = ? AND feature_revision = ? AND vector_dim = ?;");
            bindQText(existing, 1, model);
            bindQText(existing, 2, checkpoint);
            bindQText(existing, 3, revision);
            existing.bind(4, dimension);
            if (stepOrFail(existing)) {
                generationId = existing.columnInt64(0);
            }
        }
        if (generationId < 0) {
            auto generation = prepareOrFail(
                database,
                "INSERT INTO semantic_generations(capability, model, checkpoint_sha256, feature_revision,"
                " vector_dim, provider_path, provider_version, created_at, completed_at, active)"
                " VALUES('clap', ?, ?, ?, ?, 'legacy-v4-migration', NULL, ?, ?, ?);");
            const std::int64_t now = currentEpochSeconds();
            bindQText(generation, 1, model);
            bindQText(generation, 2, checkpoint);
            bindQText(generation, 3, revision);
            generation.bind(4, dimension);
            generation.bind(5, now);
            if (known) {
                generation.bind(6, now);
            } else {
                generation.bindNull(6);
            }
            generation.bind(7, known ? 1 : 0);
            execPrepared(generation);
            generationId = database.lastInsertRowId();
        }

        execSql(database, std::format("UPDATE semantic_generations SET active = CASE WHEN id = {} THEN {} ELSE 0 END", generationId, known ? 1 : 0));
        const auto countRows = [&](const std::string &sql) {
            auto query = prepareOrFail(database, sql);
            if (!stepOrFail(query)) {
                fail("count query returned no row");
            }
            return query.columnInt64(0);
        };
        if (countRows(std::format("SELECT COUNT(*) FROM embeddings WHERE generation_id = {}", generationId))
            != rowCount) {
            execSql(database, std::format("DELETE FROM track_neighbors WHERE generation_id = {}", generationId));
            execSql(database, std::format("DELETE FROM embeddings WHERE generation_id = {}", generationId));
            execSql(database, 
                                  std::format("INSERT INTO embeddings(content_group_id, generation_id, dim, vector) SELECT content_group_id, {}, dim, vector FROM embeddings_v4", generationId));
        }
        if (known && hasLegacyNeighbors) {
            const std::int64_t legacyNeighborCount = countRows("SELECT COUNT(*) FROM track_neighbors_v4");
            if (countRows(std::format("SELECT COUNT(*) FROM track_neighbors WHERE generation_id = {}", generationId)) != legacyNeighborCount) {
                execSql(database, std::format("DELETE FROM track_neighbors WHERE generation_id = {}", generationId));
                execSql(database, 
                                      std::format("INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine, generation_id, algorithm_revision, top_k) SELECT content_group_id, neighbor_group_id, rank, cosine, {}, 'cosine-blockwise-v1', (SELECT COALESCE(MAX(rank), 0) FROM track_neighbors_v4) FROM track_neighbors_v4", generationId));
            }
        }
    }
    execSql(database, "DROP TABLE embeddings_v4;");
    if (hasLegacyNeighbors) {
        execSql(database, "DROP TABLE track_neighbors_v4;");
    }
    transaction.commit();
}

// The FeatureStoreIndexes entries the store lacks, in list order. Reads only.
std::vector<std::string> missingStoreIndexes(const SqliteDb &database)
{
    auto list = prepareOrFail(database, "SELECT name FROM sqlite_master WHERE type = 'index';");
    std::unordered_set<std::string> present;
    while (stepOrFail(list)) {
        present.insert(colQString(list, 0));
    }
    std::vector<std::string> missing;
    for (const FeatureStoreIndexes::Index &index : FeatureStoreIndexes::all) {
        if (!present.contains(index.name)) {
            missing.emplace_back(index.name);
        }
    }
    return missing;
}

// Creates every FeatureStoreIndexes entry the store lacks and returns their
// names; the statements change no rows and leave existing indexes alone.
std::vector<std::string> createStoreIndexes(SqliteDb &database)
{
    const std::vector<std::string> missing = missingStoreIndexes(database);
    for (const FeatureStoreIndexes::Index &index : FeatureStoreIndexes::all) {
        execSql(database, std::string_view(index.definition));
    }
    return missing;
}

// Older schemas are upgraded in place. A newer one belongs to a newer build,
// whose tables this one would reshape and stamp with its own version.
void refuseNewerSchema(const SqliteDb &database, const std::string &path)
{
    if (!database.hasTable("meta")) return;
    auto version = prepareOrFail(database, "SELECT value FROM meta WHERE key = 'schema_version';");
    if (!stepOrFail(version)) return;
    const std::string text = colQString(version, 0);
    int recorded = 0;
    if (!parseIntStrict(text, recorded)) {
        failWithCode(4, std::format("feature store unsupported: {} has the unknown schema version \"{}\"", path, text));
    }
    if (recorded > kSchemaVersion) {
        failWithCode(4, std::format("feature store unsupported: {} has schema version {}, newer than this build's {}",
                                    path, recorded, kSchemaVersion));
    }
}

void initSchema(SqliteDb &database)
{
    execSql(database, "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT);");

    execSql(database,
            "CREATE TABLE IF NOT EXISTS files("
            " path TEXT PRIMARY KEY,"
            " mtime INTEGER NOT NULL,"
            " size INTEGER NOT NULL,"
            " duration_ms INTEGER,"
            " decode_hash TEXT,"
            " chromaprint_fp BLOB,"
            " content_group_id INTEGER,"
            " analyzed_at INTEGER NOT NULL,"
            " status TEXT NOT NULL DEFAULT 'ok');");
    execSql(database, "CREATE TABLE IF NOT EXISTS content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT);");

    // Drop on SHAPE mismatch only, never on the schema_version number: the
    // v3 -> v4 upgrade is purely additive (file_features below), and a
    // version-based drop here would wipe every existing store's feature
    // rows on first open after an upgrade. Only the pre-v3 bliss-era table
    // fails the shape check.
    if (!featuresTableHasCurrentShape(database)) {
        execSql(database, "DROP TABLE IF EXISTS features;");
    }
    execSql(database,
            "CREATE TABLE IF NOT EXISTS features("
            " content_group_id INTEGER PRIMARY KEY,"
            " tempo_bpm REAL,"
            " loudness_lufs REAL,"
            " loudness_std_db REAL,"
            " spectral_centroid_mean_hz REAL,"
            " spectral_centroid_std_hz REAL,"
            " spectral_flatness_mean REAL,"
            " zero_crossing_rate REAL,"
            " onset_rate_hz REAL,"
            " energy REAL,"
            " extractor TEXT NOT NULL,"
            " version TEXT NOT NULL);");

    // Per-file scalar cache (schema v4): the durable form of the in-memory
    // `extracted` map. Written whenever a file is decoded and analyzed, so
    // the group feature phase can copy a representative's scalars instead
    // of decoding the audio a second time. NULL scalars mean "analyzed,
    // no features" (short input), a known result, not missing work.
    execSql(database,
            "CREATE TABLE IF NOT EXISTS file_features("
            " path TEXT PRIMARY KEY,"
            " tempo_bpm REAL,"
            " loudness_lufs REAL,"
            " loudness_std_db REAL,"
            " spectral_centroid_mean_hz REAL,"
            " spectral_centroid_std_hz REAL,"
            " spectral_flatness_mean REAL,"
            " zero_crossing_rate REAL,"
            " onset_rate_hz REAL,"
            " energy REAL,"
            " extractor TEXT NOT NULL,"
            " version TEXT NOT NULL);");

    execSql(database,
            "CREATE TABLE IF NOT EXISTS analysis_file_sources("
            " path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT);");
    execSql(database,
            "CREATE INDEX IF NOT EXISTS idx_analysis_source_key ON analysis_file_sources(content_key);");
    execSql(database,
            "CREATE TRIGGER IF NOT EXISTS analysis_source_file_insert AFTER INSERT ON files"
            " BEGIN DELETE FROM analysis_file_sources WHERE path = NEW.path; END;");
    execSql(database,
            "CREATE TRIGGER IF NOT EXISTS analysis_source_file_update"
            " AFTER UPDATE OF path, mtime, size, decode_hash, analyzed_at, status ON files"
            " BEGIN DELETE FROM analysis_file_sources WHERE path = OLD.path; END;");
    execSql(database,
            "CREATE TRIGGER IF NOT EXISTS analysis_source_file_delete AFTER DELETE ON files"
            " BEGIN DELETE FROM analysis_file_sources WHERE path = OLD.path; END;");
    for (const auto &operation : {"update", "delete"}) {
        execSql(database, 
            std::format("CREATE TRIGGER IF NOT EXISTS analysis_source_scalar_{0} AFTER {0} ON file_features BEGIN UPDATE analysis_file_sources SET scalar_version = NULL WHERE path = OLD.path; END", operation));
    }
    execSql(database,
            "CREATE TABLE IF NOT EXISTS analysis_scalar_adoptions("
            " content_group_id INTEGER PRIMARY KEY, path TEXT NOT NULL, file_version TEXT NOT NULL);");
    for (const auto &operation : {"update", "delete"}) {
        execSql(database, 
            std::format("CREATE TRIGGER IF NOT EXISTS analysis_scalar_adoption_{0} AFTER {0} ON features BEGIN DELETE FROM analysis_scalar_adoptions WHERE content_group_id = OLD.content_group_id; END", operation));
    }
    initSemanticSchema(database);
    createStoreIndexes(database);

    {
        auto created = prepareOrFail(database, "INSERT OR IGNORE INTO meta(key, value) VALUES('created_at', ?);");
        bindQText(created, 1, std::to_string(currentEpochSeconds()));
        execPrepared(created);
    }
    {
        auto schema = prepareOrFail(
            database,
            "INSERT INTO meta(key, value) VALUES('schema_version', ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
        bindQText(schema, 1, std::to_string(kSchemaVersion));
        execPrepared(schema);
    }
    execSql(database,
            "INSERT INTO meta(key, value) VALUES('indexer_version', 'cpp') "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
    {
        auto dsp = prepareOrFail(
            database,
            "INSERT INTO meta(key, value) VALUES('dsp_version', ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
        dsp.bind(1, std::string_view(Dsp::kDspVersion));
        execPrepared(dsp);
    }

    execSql(database, "DELETE FROM meta WHERE key = 'bliss_version';");
}

std::vector<Candidate> loadCandidates(const StoreFile &library, int limit)
{
    const std::string libraryPath = library.path();
    SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(qtFsPath(libraryPath), opts);
    if (!opened) {
        fail(std::format("opening library {}: {}", libraryPath, toQString(opened.error())));
    }
    SqliteDb &database = *opened;

    // The tag duration only sizes each decode buffer ahead of time, so a
    // library without the column still analyzes, one growth step at a time.
    const bool hasDuration = database.tableHasColumn("tracks", "duration_ms");
    std::string sql = std::format(
        "SELECT path, file_mtime, file_size, {} FROM tracks "
        "WHERE COALESCE(missing, 0) = 0 AND path IS NOT NULL AND path <> '' "
        // A file the scanner could not read as audio is not worth a decode
        // attempt. Not a duration test: TagLib reports no length for a valid
        // FLAC stream in an Ogg container.
        "AND COALESCE(scan_error, '') = '' "
        "ORDER BY path",
        hasDuration ? "duration_ms" : "NULL");
    if (limit > 0) {
        sql += std::format(" LIMIT {}", limit);
    }

    auto query = prepareOrFail(database, sql);
    std::vector<Candidate> candidates;
    while (stepOrFail(query)) {
        Candidate candidate{
            colQString(query, 0),
            query.columnInt64(1),
            query.columnInt64(2),
        };
        candidate.durationMs = std::max<std::int64_t>(0, query.columnInt64(3));
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

// Songs of the selected generation: files the scanner placed in enabled source
// folders, then files carried over from the older library that no scan has
// placed yet. Both record the size and modification time that the older
// library records, so results from before the change of storage still match.
std::vector<Candidate> loadCoreCandidates(const muzaiten::domain::CorePath &corePath, const StoreFile &library, int limit)
{
    using namespace muzaiten::domain;
    namespace musicdata = muzaiten::musicdata;
    const auto require = [](const auto &result) {
        if (!result) fail(std::format("reading the selected library: {}", result.error().detail));
    };

    EventLoop loop;
    const muzaiten::native::EventLoopScope loopScope(&loop);
    Database profile("features-songs");
    if (!profile.openReadOnly(library.path()))
        fail(std::format("opening library {}: {}", library.path(), profile.lastError()));
    const auto roots = LocalCatalogue::configuredLocalRoots(profile, {});
    const auto excluded = profile.effectiveExcludedDirectories();

    const auto core = CoreStore::open(corePath);
    require(core);

    std::map<std::string, Candidate> songs;
    require(core->visitLocalFileSummaries(roots, [&](const CoreStore::LocalFileSummaryRow &row) {
        const std::string path = LocalCatalogue::representablePath(row.path);
        if (path.empty() || !LibraryScanner::isSupportedAudioFile(path)) return;
        Candidate song{path, row.signature.mtimeSeconds, row.signature.size};
        song.durationMs = std::max<std::int64_t>(0, row.durationMs);
        songs.insert_or_assign(path, std::move(song));
    }, {}, &excluded));
    const auto inRoots = [&roots](const std::string &path) {
        return !roots || std::ranges::any_of(*roots, [&path](const std::string &root) {
            return path.starts_with(root == "/" ? root : root + '/');
        });
    };
    require(core->visitBridgedLocalFiles([&](std::string_view, std::string_view locator, std::string_view,
                                             const musicdata::Value &columns) {
        const auto path = muzaiten::native::localPathFromFileUrl(locator);
        const auto number = [&columns](std::string_view key) {
            const auto *value = musicdata::get<std::uint64_t>(musicdata::member(columns, key));
            return value && std::in_range<std::int64_t>(*value) ? static_cast<std::int64_t>(*value) : std::int64_t{0};
        };
        if (!path || songs.contains(*path) || *path != musicdata::textMember(columns, "path")
            || !musicdata::textMember(columns, "scan_error").empty() || number("missing") != 0
            || !LibraryScanner::isSupportedAudioFile(*path) || !inRoots(*path)) return;
        Candidate song{*path, number("file_mtime"), number("file_size")};
        song.durationMs = number("duration_ms");
        songs.emplace(*path, std::move(song));
    }));

    std::vector<Candidate> candidates;
    for (auto &[path, song] : songs) {
        if (limit > 0 && candidates.size() == static_cast<std::size_t>(limit)) break;
        candidates.push_back(std::move(song));
    }
    return candidates;
}

std::pair<std::vector<Candidate>, int> splitPending(const SqliteDb &database,
                                                    const std::vector<Candidate> &candidates, bool force)
{
    struct KnownFile {
        std::int64_t mtime = 0;
        std::int64_t size = 0;
        std::int64_t groupId = -1;
        std::string version;
        bool ok = false;
    };
    std::unordered_map<std::string, KnownFile> known;
    auto existing = prepareOrFail(
        database,
        "SELECT f.path, f.mtime, f.size, f.content_group_id, s.file_version, f.status = 'ok'"
        " FROM files f LEFT JOIN analysis_file_sources s ON s.path = f.path;");
    while (stepOrFail(existing)) {
        known.insert_or_assign(colQString(existing, 0), KnownFile{
            existing.columnInt64(1),
            existing.columnInt64(2),
            existing.columnIsNull(3) ? -1 : existing.columnInt64(3),
            colQString(existing, 4),
            existing.columnInt(5) != 0,
        });
    }

    std::vector<Candidate> pending;
    int skipped = 0;
    for (const Candidate &candidate : candidates) {
        const auto it = known.find(candidate.path);
        if (!force && it != known.cend() && it->second.mtime == candidate.mtime && it->second.size == candidate.size) {
            const auto current = AnalysisSource::observe(toStdString(candidate.path));
            if (!it->second.ok || (current && AnalysisSource::versionMatchesPersisted(toStdString(it->second.version), AnalysisSource::version(*current)))) {
                ++skipped;
                continue;
            }
        }
        Candidate pendingCandidate = candidate;
        if (it != known.cend()) pendingCandidate.previousGroupId = it->second.groupId;
        pending.push_back(std::move(pendingCandidate));
    }
    return {pending, skipped};
}

std::string compactProcessErrorText(std::string_view stderrBytes)
{
    std::string value = muzaiten::native::trimUnicode(stderrBytes);
    std::ranges::replace(value, '\n', ' ');
    std::ranges::replace(value, '\r', ' ');
    if (value.size() > 500) {
        value = muzaiten::native::trimUnicode(value.substr(0, 500)) + "...";
    }
    return value;
}

void appendBoundedProcessStderr(std::string &target, std::span<const uint8_t> chunk)
{
    constexpr std::size_t kMaxStderrBytes = 64 * 1024;
    if (chunk.empty() || target.size() >= kMaxStderrBytes) {
        return;
    }
    const std::size_t room = kMaxStderrBytes - target.size();
    target.append(reinterpret_cast<const char *>(chunk.data()), std::min(room, chunk.size()));
}

// Bytes of canonical f32 PCM for `durationMs` of audio.
std::int64_t pcmBytesForDuration(std::int64_t durationMs)
{
    return durationMs * static_cast<std::int64_t>(Dsp::kSampleRateHz) / 1000 * static_cast<std::int64_t>(sizeof(float));
}

struct DecodeLimits {
    // Decoded bytes the pool's admitted tracks may reserve together; 0
    // admits every track at once.
    std::int64_t budgetBytes = kDefaultDecodeBudgetBytes;
    // Canonical PCM one track may decode; a longer stream is oversized.
    std::int64_t ceilingBytes = kDefaultDecodeCeilingBytes;
};

// The decoder ran out of time. Unlike a decoder error, this can end well later.
class DecodeTimedOut final : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A decode stopped by its memory admission or a stop request rather than by
// its input.
class DecodeInterrupted : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The stream passed the per-track ceiling.
class DecodeOversized final : public DecodeInterrupted {
public:
    DecodeOversized()
        : DecodeInterrupted("decoded stream exceeds the per-track ceiling")
    {
    }
};

// A stop was requested.
class DecodeCanceled final : public DecodeInterrupted {
public:
    DecodeCanceled()
        : DecodeInterrupted("analysis canceled")
    {
    }
};

// The gate asked this decode to step aside for an older one. It is admitted
// again with what it had already decoded as the new estimate.
class DecodeYield final : public DecodeInterrupted {
public:
    explicit DecodeYield(std::int64_t pcmBytes)
        : DecodeInterrupted("decode yielded its memory reservation")
        , m_pcmBytes(pcmBytes)
    {
    }

    std::int64_t pcmBytes() const { return m_pcmBytes; }

private:
    std::int64_t m_pcmBytes;
};

// Decoded memory a track reserves for `pcmBytes` of canonical PCM: the
// samples, the analysis buffers that scale with them and, on the identity
// path, Chromaprint's 16-bit copy of its window.
std::int64_t decodeReservation(std::int64_t pcmBytes, bool fingerprint)
{
    const std::int64_t fingerprintBytes = fingerprint
        ? std::int64_t{kFingerprintSeconds} * Dsp::kSampleRateHz * static_cast<std::int64_t>(sizeof(int16_t))
        : 0;
    return pcmBytes + static_cast<std::int64_t>(Dsp::analysisBytes(static_cast<std::size_t>(pcmBytes) / sizeof(float)))
        + fingerprintBytes;
}

// The library's duration as a PCM estimate, a little over the stated length
// because tags round and decoders pad. 0 when unknown: the decode then
// reserves as its output arrives.
std::int64_t expectedPcmBytes(std::int64_t durationMs, const DecodeLimits &limits)
{
    if (durationMs <= 0) {
        return 0;
    }
    const std::int64_t ceilingMs = limits.ceilingBytes / static_cast<std::int64_t>(sizeof(float)) * 1000 / Dsp::kSampleRateHz;
    const std::int64_t boundedMs = std::min(durationMs, ceilingMs);
    return std::min(pcmBytesForDuration(boundedMs + boundedMs / 100 + 1000), limits.ceilingBytes);
}

// One admitted track's claim on decoded memory while ffmpeg's output
// arrives: it grows the permit ahead of the samples and enforces the ceiling.
class DecodeAllowance final {
public:
    DecodeAllowance(DecodeGate::Permit &permit, const DecodeLimits &limits, std::int64_t pcmBytes, bool fingerprint)
        : m_permit(permit)
        , m_limits(limits)
        , m_pcmBytes(pcmBytes)
        , m_fingerprint(fingerprint)
    {
    }

    // PCM the permit covers.
    std::int64_t pcmBytes() const { return m_pcmBytes; }

    // Makes room for `pcmBytes` of PCM, or throws the reason it may not
    // have it.
    void require(std::int64_t pcmBytes)
    {
        if (pcmBytes > m_limits.ceilingBytes) {
            throw DecodeOversized();
        }
        if (pcmBytes <= m_pcmBytes) {
            return;
        }
        const std::int64_t target = std::min(m_limits.ceilingBytes,
                                       std::max(pcmBytes, m_pcmBytes + std::max(m_pcmBytes / 4, kDecodeGrowthBytes)));
        switch (m_permit.resize(decodeReservation(target, m_fingerprint), stopRequested)) {
        case DecodeGate::Growth::Granted:
            m_pcmBytes = target;
            return;
        case DecodeGate::Growth::Yield:
            throw DecodeYield(pcmBytes);
        case DecodeGate::Growth::Stopped:
            throw DecodeCanceled();
        }
    }

    // Returns what the finished decode did not use.
    void settle(std::int64_t pcmBytes)
    {
        m_pcmBytes = pcmBytes;
        m_permit.resize(decodeReservation(pcmBytes, m_fingerprint), stopRequested);
    }

private:
    DecodeGate::Permit &m_permit;
    const DecodeLimits &m_limits;
    std::int64_t m_pcmBytes;
    bool m_fingerprint;
};

// A decoder that cannot run would fail every song, and a recorded failure is
// final for that file. So the run stops before the first song instead.
void requireDecoder()
{
    muzaiten::native::ProcessSpec spec;
    spec.executable = "ffmpeg";
    spec.args = {"-hide_banner", "-version"};
    const auto result = muzaiten::native::runSync(spec, std::chrono::seconds{30}, {}, 64 * 1024, stopRequested);
    if (result.ok() || result.cancelled) {
        return;
    }
    const std::string detail = result.error.empty() ? compactProcessErrorText(result.stderrData) : result.error;
    fail(std::format("ffmpeg is needed to analyze songs and could not be run{}{}", detail.empty() ? "" : ": ", detail));
}

// Decodes `path` to the canonical stream and drains ffmpeg's stdout as it
// arrives, straight into one sample buffer. With hashPcm the same bytes feed
// the decode_hash on the way in, so no second full-length copy of the stream
// ever exists. The allowance is grown ahead of every write into the buffer;
// when it refuses, or a stop is requested, ffmpeg is killed and the
// DecodeInterrupted reason propagates.
//
// staged, when given, holds the file's compressed bytes and ffmpeg reads them
// from its stdin instead of opening the path. Formats that need a seekable
// input (an mp4 whose moov atom trails the samples) fail on the pipe; the
// caller decides whether to retry from the path.
DecodedAudio decodeCanonical(const std::string &path, bool hashPcm, DecodeAllowance &allowance,
                             const std::string *staged = nullptr)
{
    EventLoop loop;
    DecodedAudio decoded;
    decoded.pcm.reserve(static_cast<std::size_t>(allowance.pcmBytes()));
    std::string stderrBuf;
    muzaiten::features::Sha256Stream hash;
    // Summed unrounded: each chunk hashes in well under a millisecond.
    std::chrono::steady_clock::duration hashTime{};
    std::exception_ptr interrupted;
    bool timedOut = false;
    bool exited = false;
    int childExitCode = -1;
    int childTermSignal = 0;

    std::unique_ptr<AsyncProcess> proc;

    ProcessSpec spec;
    spec.executable = "ffmpeg";
    spec.args = {
        "-hide_banner",
        "-loglevel",
        "error",
        "-i",
        staged != nullptr ? std::string("pipe:0") : toStdString(path),
        "-vn",
        "-f",
        "f32le",
        "-ac",
        "1",
        "-ar",
        std::to_string(Dsp::kSampleRateHz),
        "-",
    };

    AsyncProcess::Callbacks callbacks;
    callbacks.onStdout = [&](std::span<const uint8_t> chunk) {
        if (interrupted || timedOut || chunk.empty()) {
            return;
        }
        try {
            allowance.require(static_cast<std::int64_t>(decoded.pcm.sizeBytes() + chunk.size()));
            decoded.pcm.reserve(static_cast<std::size_t>(allowance.pcmBytes()));
            char *tail = decoded.pcm.appendSpace(chunk.size());
            std::memcpy(tail, chunk.data(), chunk.size());
            if (hashPcm) {
                const auto hashStarted = std::chrono::steady_clock::now();
                hash.update(chunk);
                hashTime += std::chrono::steady_clock::now() - hashStarted;
            }
            decoded.pcm.commit(chunk.size());
        } catch (const DecodeInterrupted &) {
            interrupted = std::current_exception();
            if (proc) {
                (void)proc->killGroup(SIGKILL);
            }
            loop.quit();
        }
    };
    callbacks.onStderr = [&](std::span<const uint8_t> chunk) {
        appendBoundedProcessStderr(stderrBuf, chunk);
    };
    callbacks.onExit = [&](int exitCode, int termSignal) {
        childExitCode = exitCode;
        childTermSignal = termSignal;
        exited = true;
        loop.quit();
    };

    auto started = AsyncProcess::start(loop, spec, std::move(callbacks));
    if (!started) {
        fail(std::format("spawning ffmpeg for {}", path));
    }
    proc = std::move(*started);
    if (staged != nullptr) {
        (void)proc->writeStdin(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(staged->data()),
            staged->size()));
        proc->closeStdin();
    } else {
        proc->closeStdin();
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(decodeTimeoutMs());
    const EventLoop::TimerId watchTimer = loop.scheduleEvery(
        std::chrono::milliseconds{100},
        [&]() {
            if (exited || interrupted || timedOut) {
                return;
            }
            if (stopRequested()) {
                interrupted = std::make_exception_ptr(DecodeCanceled());
                (void)proc->killGroup(SIGKILL);
                loop.quit();
                return;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                timedOut = true;
                (void)proc->killGroup(SIGKILL);
                loop.quit();
            }
        });

    loop.run();
    (void)loop.cancelTimer(watchTimer);
    proc.reset();

    if (interrupted) {
        std::rethrow_exception(interrupted);
    }
    if (timedOut) {
        throw DecodeTimedOut(std::format("ffmpeg timed out for {}", path));
    }
    if (childTermSignal != 0 || childExitCode != 0) {
        const std::string detail = compactProcessErrorText(stderrBuf);
        fail(std::format("ffmpeg failed for {}{}", path, detail.empty() ? std::string() : ": " + detail));
    }

    const std::size_t byteCount = decoded.pcm.sizeBytes();
    if (byteCount == 0 || byteCount % sizeof(float) != 0) {
        fail(std::format("ffmpeg produced invalid f32le PCM for {}", path));
    }
    allowance.settle(static_cast<std::int64_t>(byteCount));
    if (hashPcm) {
        decoded.decodeHash = toQString(hash.finalizeHex());
        decoded.hashMs = std::chrono::duration_cast<std::chrono::milliseconds>(hashTime).count();
    }
    const std::size_t sampleCount = byteCount / sizeof(float);
    if constexpr (std::endian::native != std::endian::little) {
        // The hash covers the little-endian stream as ffmpeg wrote it; the
        // samples are converted in place only afterwards.
        char *data = decoded.pcm.bytes();
        for (std::size_t index = 0; index < sampleCount; ++index) {
            char *sample = data + index * sizeof(float);
            const uint32_t value = muzaiten::native::readLe32(sample);
            std::memcpy(sample, &value, sizeof(value));
        }
    }
    decoded.durationMs = static_cast<std::int64_t>(
        std::llround(static_cast<double>(sampleCount) * 1000.0 / static_cast<double>(Dsp::kSampleRateHz)));
    return decoded;
}

std::string chromaprintFingerprint(std::span<const float> samples, int sampleRate)
{
    const auto result = muzaiten::features::fingerprintFromFloatPcm(samples, sampleRate, kFingerprintSeconds);
    if (!result) {
        fail(result.error());
    }
    return std::string(reinterpret_cast<const char *>(result->rawFingerprint.data()),
                      static_cast<std::ptrdiff_t>(result->rawFingerprint.size()));
}

// Extensions whose staged decode failed while a path decode of the same file
// succeeded: formats that need a seekable input. Decode slots record them,
// readers skip them, and the scan JSON reports them.
class StagingFallbacks final
{
public:
    bool contains(const std::string &extension) const
    {
        std::lock_guard lock(m_mutex);
        return m_extensions.contains(extension);
    }

    void add(const std::string &extension)
    {
        std::lock_guard lock(m_mutex);
        m_extensions.insert(extension);
    }

    std::vector<std::string> sorted() const
    {
        std::lock_guard lock(m_mutex);
        std::vector<std::string> list(m_extensions.cbegin(), m_extensions.cend());
        std::ranges::sort(list);
        return list;
    }

private:
    mutable std::mutex m_mutex;
    std::unordered_set<std::string> m_extensions;
};

struct StagedInput {
    std::string bytes; // compressed file bytes; empty when ffmpeg opens the path
    std::optional<ScanReadWitness> source;
    std::int64_t granted = 0; // budget held for these bytes
    bool ready = false; // the reader is done with this candidate
};

// One scan's staging state: the byte budget, one input per pending
// candidate, and the formats that fell back to the path.
struct Staging {
    Staging(std::int64_t budgetBytes, std::size_t count)
        : buffer(budgetBytes)
        , inputs(count)
    {
    }

    StagingBuffer buffer;
    std::vector<StagedInput> inputs;
    StagingFallbacks fallbacks;
    std::mutex mutex;
    std::condition_variable ready;

    void markReady(std::size_t index)
    {
        {
            std::lock_guard lock(mutex);
            inputs[index].ready = true;
        }
        ready.notify_all();
    }

    // Returns the input once its reader is done, or nullptr on a stop
    // request. A reader blocked on the budget has nothing to notify with, so
    // the wait polls the stop flag instead of relying on a wakeup.
    StagedInput *waitFor(std::size_t index)
    {
        std::unique_lock lock(mutex);
        while (!inputs[index].ready) {
            if (stopRequested()) {
                return nullptr;
            }
            ready.wait_for(lock, std::chrono::milliseconds(200));
        }
        return &inputs[index];
    }

    // Frees the staged bytes and their budget. Called as soon as ffmpeg is
    // done with them, before DSP, so readers refill while the slot computes.
    void consume(StagedInput &input)
    {
        input.bytes = std::string();
        if (input.granted > 0) {
            buffer.release(input.granted);
            input.granted = 0;
        }
    }
};

std::string fileExtension(const std::string &path)
{
    const auto slash = path.rfind('/');
    const auto dot = path.rfind('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot <= slash)) {
        return {};
    }
    return muzaiten::native::toLowerAscii(path.substr(dot + 1));
}

// Reader loop for one staging thread. Candidates are claimed in order and
// each one is marked ready whether or not its bytes were staged, so a decode
// slot never waits on a file the readers decided to leave on its path.
void stageCandidates(const std::vector<Candidate> &pending, std::atomic_size_t &nextIndex, Staging &staging)
{
    while (!stopRequested()) {
        const std::size_t index = nextIndex.fetch_add(1, std::memory_order_relaxed);
        if (index >= pending.size()) {
            break;
        }
        const Candidate &candidate = pending[index];
        StagedInput &input = staging.inputs[index];
        int fd = -1;
        std::int64_t size = 0;
        if (!staging.fallbacks.contains(fileExtension(candidate.path))) {
            fd = ::open(toStdString(candidate.path).c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                struct stat st{};
                if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
                    size = static_cast<std::int64_t>(st.st_size);
                } else {
                    ::close(fd);
                    fd = -1;
                }
            }
        }
        const auto closeFd = muzaiten::native::makeScopeGuard([&fd] {
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        });
        if (!staging.buffer.acquire(index, size)) {
            break;
        }
        if (fd >= 0) {
            struct stat before {}, after {};
            const auto source = ::fstat(fd, &before) == 0 ? scanReadWitness(before) : std::nullopt;
            if (size > 0) {
                input.bytes.reserve(static_cast<std::ptrdiff_t>(size));
            }
            char buf[65536];
            bool readOk = true;
            for (;;) {
                const ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n > 0) {
                    input.bytes.append(buf, static_cast<std::ptrdiff_t>(n));
                    continue;
                }
                if (n == 0) break;
                if (errno == EINTR) continue;
                readOk = false;
                break;
            }
            if (!readOk) {
                input.bytes.clear();
            }
            if (readOk && source && ::fstat(fd, &after) == 0 && source == scanReadWitness(after)
                && source == AnalysisSource::observe(toStdString(candidate.path)) && static_cast<std::int64_t>(input.bytes.size()) == source->signature.size) {
                input.source = source;
            }
            input.granted = size;
            if (input.bytes.empty()) {
                staging.consume(input);
            }
        }
        staging.markReady(index);
    }
}

// Whether the file can be opened and read right now. A file on an unmounted
// drive or behind a missing permission says nothing about its audio, unlike a
// readable file that does not decode.
bool isReadable(const std::string &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    char byte = 0;
    ssize_t count = 0;
    do {
        count = ::read(fd, &byte, 1);
    } while (count < 0 && errno == EINTR);
    ::close(fd);
    return count >= 0;
}

// Decodes, hashes, analyzes and fingerprints one admitted candidate. A
// DecodeInterrupted reason propagates to the admission loop; any other
// failure is the file's status.
void analyzeAdmitted(FileAnalysis &analysis, DecodeAllowance &allowance, Staging *staging, StagedInput *staged)
{
    const Candidate &candidate = analysis.candidate;
    if ((staged == nullptr || staged->bytes.empty()) && !isReadable(candidate.path)) {
        analysis.status = kUnavailable;
        return;
    }
    try {
        const auto decodeStarted = std::chrono::steady_clock::now();
        auto source = AnalysisSource::observe(toStdString(candidate.path));
        DecodedAudio decoded;
        if (staged != nullptr && !staged->bytes.empty()) {
            try {
                decoded = decodeCanonical(candidate.path, true, allowance, &staged->bytes);
                source = staged->source;
                analysis.decodeInput = "pipe";
            } catch (const DecodeInterrupted &) {
                throw;
            } catch (const DecodeTimedOut &) {
                staging->consume(*staged);
                throw;
            } catch (const std::exception &) {
                staging->consume(*staged);
                // The extension is recorded only when the path decode
                // succeeds: a corrupt file must not disable staging for
                // every other file of its format.
                decoded = decodeCanonical(candidate.path, true, allowance);
                analysis.decodeInput = "fallback";
                staging->fallbacks.add(fileExtension(candidate.path));
            }
            staging->consume(*staged);
        } else {
            decoded = decodeCanonical(candidate.path, true, allowance);
        }
        analysis.timings.hashMs = decoded.hashMs;
        analysis.timings.decodeMs = elapsedMs(decodeStarted) - decoded.hashMs;
        analysis.durationMs = decoded.durationMs;
        analysis.decodeHash = decoded.decodeHash;
        if (source && source->signature.size == candidate.size
            && source->signature.mtimeSeconds == candidate.mtime) {
            std::int64_t budget = AnalysisSource::maxFileBytes + 4096;
            const auto key = AnalysisSource::contentKey(toStdString(candidate.path), *source, budget);
            if (source == AnalysisSource::observe(toStdString(candidate.path))) {
                analysis.sourceVersion = toQString(AnalysisSource::version(*source));
                analysis.sourceKey = toQString(key);
            }
        }

        const auto dspStarted = std::chrono::steady_clock::now();
        analysis.scalars = Dsp::analyze(decoded.samples(), Dsp::kSampleRateHz);
        analysis.timings.dspMs = elapsedMs(dspStarted);
        try {
            const auto fpStarted = std::chrono::steady_clock::now();
            analysis.chromaprint = chromaprintFingerprint(decoded.samples(), Dsp::kSampleRateHz);
            analysis.timings.fpMs = elapsedMs(fpStarted);
            analysis.status = "ok";
        } catch (const std::exception &) {
            analysis.status = "fp_failed";
        }
    } catch (const DecodeInterrupted &) {
        throw;
    } catch (const DecodeTimedOut &) {
        // A drive that stopped answering says nothing about the audio.
        analysis.status = kUnavailable;
    } catch (const std::exception &) {
        // The drive can also go away while the file is being decoded.
        analysis.status = isReadable(candidate.path) ? "decode_failed" : kUnavailable;
    }
}

// Admits the candidate's decoded memory, then analyzes it under that permit;
// the permit covers DSP and Chromaprint too and ends with this call. An
// oversized stream gets the `oversized` status and no identity or features.
FileAnalysis analyzeCandidate(const Candidate &candidate, DecodeGate &gate, const DecodeLimits &limits,
                              Staging *staging, StagedInput *staged)
{
    FileAnalysis analysis;
    analysis.candidate = candidate;
    std::int64_t pcmBytes = expectedPcmBytes(candidate.durationMs, limits);
    while (true) {
        std::optional<DecodeGate::Permit> permit = gate.admit(decodeReservation(pcmBytes, true), stopRequested);
        if (!permit) {
            analysis.canceled = true;
            break;
        }
        DecodeAllowance allowance(*permit, limits, pcmBytes, true);
        try {
            analyzeAdmitted(analysis, allowance, staging, staged);
            break;
        } catch (const DecodeYield &yield) {
            pcmBytes = yield.pcmBytes();
        } catch (const DecodeOversized &) {
            analysis.status = "oversized";
            break;
        } catch (const DecodeCanceled &) {
            analysis.canceled = true;
            break;
        }
    }
    if (staged != nullptr) {
        staging->consume(*staged);
    }
    return analysis;
}

// Asks workers that still run to stop, so that their threads can be joined
// while an exception unwinds. Does nothing once every worker is done.
void stopRunningWorkers(std::mutex &mutex, const std::size_t &running, std::condition_variable &ready)
{
    {
        std::lock_guard lock(mutex);
        if (running == 0) {
            return;
        }
        g_stopRequested.store(true, std::memory_order_relaxed);
    }
    ready.notify_all();
}

// staging, when given, runs a reader pool ahead of the decode workers; each
// worker then waits for its candidate's bytes and feeds them to ffmpeg.
void analyzePending(const std::vector<Candidate> &pending, int jobs, DecodeGate &gate, const DecodeLimits &limits,
                    Staging *staging, const std::function<void(FileAnalysis &&, int, int)> &completion)
{
    if (pending.empty()) {
        return;
    }
    requireDecoder();
    std::string chromaprintErr;
    if (!muzaiten::features::AudioFingerprint::preload(&chromaprintErr)) {
        fail(chromaprintErr);
    }
    const std::size_t workerCount = jobs > 0 ? static_cast<std::size_t>(jobs) : std::thread::hardware_concurrency();
    const std::size_t boundedWorkers = std::max<std::size_t>(1, workerCount);
    const int total = static_cast<int>(pending.size());

    std::atomic_size_t nextIndex = 0;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<FileAnalysis> completed;
    std::size_t runningWorkers = boundedWorkers;

    const auto workExhausted = [&]() {
        return nextIndex.load(std::memory_order_relaxed) >= pending.size();
    };

    std::atomic_size_t nextStaged = 0;
    std::vector<std::thread> readers;
    if (staging != nullptr) {
        const std::size_t readerCount = std::min(kStagingReaders, boundedWorkers);
        readers.reserve(readerCount);
        for (std::size_t reader = 0; reader < readerCount; ++reader) {
            readers.emplace_back([&]() { stageCandidates(pending, nextStaged, *staging); });
        }
    }

    std::vector<std::thread> workers;
    workers.reserve(boundedWorkers);
    for (std::size_t worker = 0; worker < boundedWorkers; ++worker) {
        workers.emplace_back([&, worker]() {
            while (!stopRequested()) {
                if (worker >= static_cast<std::size_t>(gate.target())) {
                    // Parked: the gate shrank below this ordinal. Wake on
                    // growth, exhaustion, or stop; never claim work while
                    // parked so the medium sees fewer concurrent readers.
                    std::unique_lock lock(mutex);
                    ready.wait(lock, [&]() {
                        return stopRequested() || workExhausted()
                            || worker < static_cast<std::size_t>(gate.target());
                    });
                    if (stopRequested() || workExhausted()) {
                        break;
                    }
                    continue;
                }
                const std::size_t index = nextIndex.fetch_add(1, std::memory_order_relaxed);
                if (index >= pending.size()) {
                    break;
                }
                StagedInput *staged = nullptr;
                std::int64_t stageWaitMs = 0;
                if (staging != nullptr) {
                    const auto waitStarted = std::chrono::steady_clock::now();
                    staged = staging->waitFor(index);
                    stageWaitMs = elapsedMs(waitStarted);
                    if (staged == nullptr) {
                        break;
                    }
                }
                FileAnalysis analysis = analyzeCandidate(pending[index], gate, limits, staging, staged);
                if (analysis.canceled) {
                    // Not written: the next run analyzes the file again.
                    break;
                }
                analysis.timings.stageWaitMs = stageWaitMs;
                {
                    std::lock_guard lock(mutex);
                    completed.push_back(std::move(analysis));
                }
                // notify_all: a parked worker may consume a single notify
                // without waking the completion drain.
                ready.notify_all();
            }
            {
                std::lock_guard lock(mutex);
                --runningWorkers;
            }
            ready.notify_all();
        });
    }

    // Runs on every way out. A completion that throws, for example on a full
    // disk, ends the scan: the workers stop first and the error then propagates.
    const auto finish = muzaiten::native::makeScopeGuard([&] {
        stopRunningWorkers(mutex, runningWorkers, ready);
        for (std::thread &worker : workers) {
            worker.join();
        }
        if (staging != nullptr) {
            // After a stop, a reader blocked on the budget has no decode slot
            // left to release it; closing the buffer is what wakes it.
            staging->buffer.close();
            for (std::thread &reader : readers) {
                reader.join();
            }
        }
    });

    int analyzed = 0;
    while (true) {
        std::unique_lock lock(mutex);
        ready.wait(lock, [&]() { return !completed.empty() || runningWorkers == 0; });
        while (!completed.empty()) {
            FileAnalysis analysis = std::move(completed.front());
            completed.pop_front();
            lock.unlock();
            ++analyzed;
            const double decodeMs = static_cast<double>(analysis.timings.decodeMs);
            completion(std::move(analysis), analyzed, total);
            if (gate.recordDecodeMs(decodeMs)) {
                ready.notify_all();
            }
            lock.lock();
        }
        if (runningWorkers == 0) {
            break;
        }
    }
}

void upsertFile(SqliteDb &database, const FileAnalysis &analysis)
{
    auto query = prepareOrFail(
        database,
        "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, chromaprint_fp, "
        "content_group_id, analyzed_at, status) "
        "VALUES(?, ?, ?, ?, ?, ?, NULL, ?, ?) "
        "ON CONFLICT(path) DO UPDATE SET "
        "mtime = excluded.mtime,"
        "size = excluded.size,"
        "duration_ms = excluded.duration_ms,"
        "decode_hash = excluded.decode_hash,"
        "chromaprint_fp = excluded.chromaprint_fp,"
        // The group stands for the sound. A new tag leaves the sound as it was,
        // and the group id is what embeddings and pinned copies refer to.
        "content_group_id = CASE WHEN excluded.status = 'ok' AND files.status = 'ok' "
        "  AND excluded.decode_hash = files.decode_hash THEN files.content_group_id END,"
        "analyzed_at = excluded.analyzed_at,"
        "status = excluded.status;");
    bindQText(query, 1, analysis.candidate.path);
    query.bind(2, analysis.candidate.mtime);
    query.bind(3, analysis.candidate.size);
    if (analysis.durationMs >= 0) {
        query.bind(4, analysis.durationMs);
    } else {
        query.bindNull(4);
    }
    if (!analysis.decodeHash.empty()) {
        bindQText(query, 5, analysis.decodeHash);
    } else {
        query.bindNull(5);
    }
    if (!analysis.chromaprint.empty()) {
        bindQBlob(query, 6, analysis.chromaprint);
    } else {
        query.bindNull(6);
    }
    query.bind(7, currentEpochSeconds());
    bindQText(query, 8, analysis.status);
    execPrepared(query);
}

void writeAnalysisSource(SqliteDb &database, const FileAnalysis &analysis)
{
    if (analysis.sourceVersion.empty()) return;
    {
        auto query = prepareOrFail(
            database,
            "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) VALUES(?, ?, ?, ?)"
            " ON CONFLICT(path) DO UPDATE SET file_version = excluded.file_version,"
            " content_key = excluded.content_key, scalar_version = excluded.scalar_version;");
        bindQText(query, 1, analysis.candidate.path);
        bindQText(query, 2, analysis.sourceVersion);
        if (!analysis.sourceKey.empty()) {
            bindQText(query, 3, analysis.sourceKey);
        } else {
            query.bindNull(3);
        }
        query.bind(4, std::string_view(Dsp::kDspVersion));
        execPrepared(query);
    }
    execSql(database,
            "INSERT INTO meta(key, value) VALUES('provenance_native', '1')"
            " ON CONFLICT(key) DO UPDATE SET value = '1';");
}

SqliteStmt prepareFileFeaturesUpsert(const SqliteDb &database)
{
    return prepareOrFail(
        database,
        "INSERT INTO file_features("
        " path, tempo_bpm, loudness_lufs, loudness_std_db,"
        " spectral_centroid_mean_hz, spectral_centroid_std_hz,"
        " spectral_flatness_mean, zero_crossing_rate, onset_rate_hz,"
        " energy, extractor, version)"
        " VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"
        " ON CONFLICT(path) DO UPDATE SET"
        " tempo_bpm = excluded.tempo_bpm,"
        " loudness_lufs = excluded.loudness_lufs,"
        " loudness_std_db = excluded.loudness_std_db,"
        " spectral_centroid_mean_hz = excluded.spectral_centroid_mean_hz,"
        " spectral_centroid_std_hz = excluded.spectral_centroid_std_hz,"
        " spectral_flatness_mean = excluded.spectral_flatness_mean,"
        " zero_crossing_rate = excluded.zero_crossing_rate,"
        " onset_rate_hz = excluded.onset_rate_hz,"
        " energy = excluded.energy,"
        " extractor = excluded.extractor,"
        " version = excluded.version;");
}

// Durable twin of recordScalarExtraction: persist the per-file scalars so a
// later feature phase (this run or any future one) can copy them instead of
// decoding the file again. The caller owns one prepared statement for the whole
// phase; preparing this upsert once per file would add avoidable SQLite work
// to the hot completion path.
void upsertFileFeatures(SqliteStmt &query, const std::string &path,
                        const std::optional<Dsp::ScalarFeatures> &features)
{
    bindScalarRow(query, path, features);
    execPrepared(query);
}

std::vector<std::int32_t> decodeFingerprint(std::span<const std::uint8_t> blob)
{
    std::vector<std::int32_t> values;
    if (blob.size() % sizeof(std::int32_t) != 0) {
        return values;
    }
    const std::size_t count = blob.size() / sizeof(std::int32_t);
    values.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        values.push_back(static_cast<std::int32_t>(muzaiten::native::readLe32(
            blob.data() + index * sizeof(std::int32_t))));
    }
    return values;
}

std::vector<GroupRow> loadGroupRows(const SqliteDb &database)
{
    auto query = prepareOrFail(
        database,
        "SELECT path, duration_ms, decode_hash, chromaprint_fp, content_group_id "
        "FROM files "
        "WHERE status = 'ok' "
        "  AND duration_ms IS NOT NULL "
        "  AND decode_hash IS NOT NULL "
        "  AND chromaprint_fp IS NOT NULL "
        "ORDER BY path;");

    std::vector<GroupRow> rows;
    while (stepOrFail(query)) {
        rows.push_back({
            colQString(query, 0),
            static_cast<std::int64_t>(query.columnInt64(1)),
            colQString(query, 2),
            decodeFingerprint(SqlUtil::columnBytes(query, 3)),
            query.columnIsNull(4) ? std::int64_t(-1) : static_cast<std::int64_t>(query.columnInt64(4)),
        });
    }
    return rows;
}

bool groupRowAffected(const GroupRow &row, const std::unordered_set<std::int64_t> &affectedGroupIds)
{
    return row.oldGroupId < 0 || affectedGroupIds.contains(row.oldGroupId);
}

// Incremental grouping needs metadata for every row so stable components and
// exact hashes remain globally visible, but Chromaprint payloads only for an
// affected row and its duration-neighborhood candidates. On the field store
// the blobs alone occupy roughly 339 MiB; materializing all of them after five
// changes would throw away most of the incremental path's memory advantage.
std::vector<GroupRow> loadIncrementalGroupRows(
    const SqliteDb &database, const std::unordered_set<std::int64_t> &affectedGroupIds)
{
    std::vector<GroupRow> rows;
    {
        auto metadata = prepareOrFail(
            database,
            "SELECT path, duration_ms, decode_hash, content_group_id "
            "FROM files "
            "WHERE status = 'ok' "
            "  AND duration_ms IS NOT NULL "
            "  AND decode_hash IS NOT NULL "
            "  AND chromaprint_fp IS NOT NULL "
            "ORDER BY path;");
        while (stepOrFail(metadata)) {
            rows.push_back({
                colQString(metadata, 0),
                static_cast<std::int64_t>(metadata.columnInt64(1)),
                colQString(metadata, 2),
                {},
                metadata.columnIsNull(3) ? std::int64_t(-1) : static_cast<std::int64_t>(metadata.columnInt64(3)),
            });
        }
    }

    std::vector<std::size_t> byDuration(rows.size());
    std::iota(byDuration.begin(), byDuration.end(), 0);
    std::sort(byDuration.begin(), byDuration.end(), [&rows](std::size_t left, std::size_t right) {
        if (rows[left].durationMs != rows[right].durationMs) {
            return rows[left].durationMs < rows[right].durationMs;
        }
        return rows[left].path < rows[right].path;
    });

    std::vector<bool> fingerprintNeeded(rows.size(), false);
    for (std::size_t affected = 0; affected < rows.size(); ++affected) {
        if (!groupRowAffected(rows[affected], affectedGroupIds)) {
            continue;
        }
        const std::int64_t minimum = rows[affected].durationMs - kDurationBucketMs;
        const std::int64_t maximum = rows[affected].durationMs + kDurationBucketMs;
        auto candidate = std::lower_bound(
            byDuration.begin(), byDuration.end(), minimum,
            [&rows](std::size_t index, std::int64_t duration) {
                return rows[index].durationMs < duration;
            });
        for (; candidate != byDuration.end()
               && rows[*candidate].durationMs <= maximum; ++candidate) {
            fingerprintNeeded[*candidate] = true;
        }
    }

    const std::size_t needed = static_cast<std::size_t>(
        std::count(fingerprintNeeded.begin(), fingerprintNeeded.end(), true));
    if (needed == 0) {
        return rows;
    }

    // Point lookups minimize blob I/O for the normal small-delta case. Once a
    // quarter of the corpus is needed, one ordered scan is cheaper than many
    // B-tree probes and the memory is inherent in that large affected set.
    if (needed * 4 >= rows.size()) {
        auto fingerprints = prepareOrFail(
            database,
            "SELECT chromaprint_fp FROM files "
            "WHERE status = 'ok' "
            "  AND duration_ms IS NOT NULL "
            "  AND decode_hash IS NOT NULL "
            "  AND chromaprint_fp IS NOT NULL "
            "ORDER BY path;");
        std::size_t index = 0;
        while (stepOrFail(fingerprints) && index < rows.size()) {
            if (fingerprintNeeded[index]) {
                rows[index].chromaprint = decodeFingerprint(SqlUtil::columnBytes(fingerprints, 0));
            }
            ++index;
        }
        if (index != rows.size()) {
            fail("incremental fingerprint row count changed during grouping");
        }
        return rows;
    }

    auto fingerprint = prepareOrFail(database, "SELECT chromaprint_fp FROM files WHERE path = ?;");
    for (std::size_t index = 0; index < rows.size(); ++index) {
        if (!fingerprintNeeded[index]) {
            continue;
        }
        fingerprint.resetAndClear();
        bindQText(fingerprint, 1, rows[index].path);
        if (!stepOrFail(fingerprint)) {
            fail("incremental fingerprint row disappeared during grouping");
        }
        rows[index].chromaprint = decodeFingerprint(SqlUtil::columnBytes(fingerprint, 0));
    }
    return rows;
}

double bitErrorRate(const std::vector<std::int32_t> &left, const std::vector<std::int32_t> &right, int offset)
{
    const std::size_t leftStart = offset >= 0 ? static_cast<std::size_t>(offset) : 0;
    const std::size_t rightStart = offset < 0 ? static_cast<std::size_t>(-offset) : 0;
    if (leftStart >= left.size() || rightStart >= right.size()) {
        return std::numeric_limits<double>::infinity();
    }
    const std::size_t overlap = std::min(left.size() - leftStart, right.size() - rightStart);
    if (overlap == 0) {
        return std::numeric_limits<double>::infinity();
    }

    std::uint64_t errors = 0;
    for (std::size_t index = 0; index < overlap; ++index) {
        const std::uint32_t diff = static_cast<std::uint32_t>(
            left[leftStart + index] ^ right[rightStart + index]);
        errors += std::popcount(diff);
    }
    return static_cast<double>(errors) / (static_cast<double>(overlap) * 32.0);
}

double bestBitErrorRate(const std::vector<std::int32_t> &left, const std::vector<std::int32_t> &right)
{
    double best = std::numeric_limits<double>::infinity();
    for (int offset = -kChromaprintOffsetFrames; offset <= kChromaprintOffsetFrames; ++offset) {
        best = std::min(best, bitErrorRate(left, right, offset));
    }
    return best;
}

class UnionFind final {
public:
    explicit UnionFind(std::size_t size)
        : m_parent(size)
    {
        for (std::size_t index = 0; index < size; ++index) {
            m_parent[index] = index;
        }
    }

    std::size_t find(std::size_t index)
    {
        const std::size_t parent = m_parent[index];
        if (parent == index) {
            return index;
        }
        const std::size_t root = find(parent);
        m_parent[index] = root;
        return root;
    }

    void unite(std::size_t left, std::size_t right)
    {
        const std::size_t leftRoot = find(left);
        const std::size_t rightRoot = find(right);
        if (leftRoot != rightRoot) {
            m_parent[rightRoot] = leftRoot;
        }
    }

private:
    std::vector<std::size_t> m_parent;
};

std::vector<std::vector<std::size_t>> collectGroups(const std::vector<GroupRow> &rows,
                                                    UnionFind &unionFind)
{
    std::map<std::size_t, std::vector<std::size_t>> byRoot;
    for (std::size_t index = 0; index < rows.size(); ++index) {
        byRoot[unionFind.find(index)].push_back(index);
    }

    std::vector<std::vector<std::size_t>> groups;
    groups.reserve(byRoot.size());
    for (auto &entry : byRoot) {
        std::vector<std::size_t> members = std::move(entry.second);
        std::sort(members.begin(), members.end(), [&rows](std::size_t left, std::size_t right) {
            return rows[left].path < rows[right].path;
        });
        groups.push_back(std::move(members));
    }
    std::sort(groups.begin(), groups.end(), [&rows](const auto &left, const auto &right) {
        return rows[left.front()].path < rows[right.front()].path;
    });
    return groups;
}

std::vector<std::vector<std::size_t>> groupedRows(const std::vector<GroupRow> &rows)
{
    UnionFind unionFind(rows.size());
    std::map<std::string, std::size_t> byHash;
    for (std::size_t index = 0; index < rows.size(); ++index) {
        const auto [it, inserted] = byHash.emplace(rows[index].decodeHash, index);
        if (!inserted) {
            unionFind.unite(it->second, index);
        }
    }

    std::vector<std::size_t> byDuration(rows.size());
    std::iota(byDuration.begin(), byDuration.end(), 0);
    std::sort(byDuration.begin(), byDuration.end(), [&rows](std::size_t left, std::size_t right) {
        if (rows[left].durationMs != rows[right].durationMs) {
            return rows[left].durationMs < rows[right].durationMs;
        }
        return rows[left].path < rows[right].path;
    });
    for (std::size_t leftPos = 0; leftPos < byDuration.size(); ++leftPos) {
        const std::size_t left = byDuration[leftPos];
        for (std::size_t rightPos = leftPos + 1; rightPos < byDuration.size(); ++rightPos) {
            const std::size_t right = byDuration[rightPos];
            if (rows[right].durationMs - rows[left].durationMs > kDurationBucketMs) {
                break;
            }
            if (bestBitErrorRate(rows[left].chromaprint, rows[right].chromaprint) < kChromaprintBerThreshold) {
                unionFind.unite(left, right);
            }
        }
    }

    return collectGroups(rows, unionFind);
}

// Existing groups are already connected components. A normal incremental
// scan only needs to reconsider new/changed rows and every old component that
// lost a changed member; stable components can be unioned by id without
// repeating all of their pairwise Chromaprint comparisons. Comparisons with at
// least one affected row still use the exact full-regroup predicates, so a
// changed bridge can split its former group and a new bridge can merge groups.
std::vector<std::vector<std::size_t>> incrementallyGroupedRows(
    const std::vector<GroupRow> &rows, const std::unordered_set<std::int64_t> &affectedGroupIds)
{
    UnionFind unionFind(rows.size());
    std::vector<bool> affected(rows.size(), false);
    std::unordered_map<std::int64_t, std::size_t> stableGroupRepresentative;
    for (std::size_t index = 0; index < rows.size(); ++index) {
        const std::int64_t oldGroupId = rows[index].oldGroupId;
        affected[index] = groupRowAffected(rows[index], affectedGroupIds);
        if (affected[index]) {
            continue;
        }
        const auto it = stableGroupRepresentative.find(oldGroupId);
        if (it == stableGroupRepresentative.cend()) {
            stableGroupRepresentative.insert_or_assign(oldGroupId, index);
        } else {
            unionFind.unite(it->second, index);
        }
    }

    // Exact decoded identity is cheap to index and authoritative. Unioning it
    // globally also heals any historical duplicate groups without adding a
    // quadratic pass.
    std::map<std::string, std::size_t> byHash;
    for (std::size_t index = 0; index < rows.size(); ++index) {
        const auto [it, inserted] = byHash.emplace(rows[index].decodeHash, index);
        if (!inserted) {
            unionFind.unite(it->second, index);
        }
    }

    std::vector<std::size_t> byDuration(rows.size());
    std::iota(byDuration.begin(), byDuration.end(), 0);
    std::sort(byDuration.begin(), byDuration.end(), [&rows](std::size_t left, std::size_t right) {
        if (rows[left].durationMs != rows[right].durationMs) {
            return rows[left].durationMs < rows[right].durationMs;
        }
        return rows[left].path < rows[right].path;
    });
    for (std::size_t leftPos = 0; leftPos < byDuration.size(); ++leftPos) {
        const std::size_t left = byDuration[leftPos];
        for (std::size_t rightPos = leftPos + 1; rightPos < byDuration.size(); ++rightPos) {
            const std::size_t right = byDuration[rightPos];
            if (rows[right].durationMs - rows[left].durationMs > kDurationBucketMs) {
                break;
            }
            if ((!affected[left] && !affected[right])
                || unionFind.find(left) == unionFind.find(right)) {
                continue;
            }
            if (bestBitErrorRate(rows[left].chromaprint, rows[right].chromaprint)
                < kChromaprintBerThreshold) {
                unionFind.unite(left, right);
            }
        }
    }

    return collectGroups(rows, unionFind);
}

// Group ids must be STABLE across rescans: features, embeddings, and
// track_neighbors rows all key on content_group_id, and embeddings are
// expensive to recompute. A group that keeps (part of) its membership keeps
// its id; only genuinely new content gets a new id, and rows keyed to ids
// that no longer exist are removed.
std::vector<std::int64_t> assignStableGroupIds(const std::vector<GroupRow> &rows,
                                         const std::vector<std::vector<std::size_t>> &groups,
                                         std::int64_t reservedMaxId)
{
    // The old representative (first path in load order, which is sorted) is
    // the tie-breaker when an old group's members end up split across new
    // groups: the half holding the old representative keeps the id.
    std::unordered_map<std::int64_t, std::string> oldRepresentative;
    std::int64_t maxOldId = 0;
    for (const GroupRow &row : rows) {
        if (row.oldGroupId < 0) {
            continue;
        }
        maxOldId = std::max(maxOldId, row.oldGroupId);
        if (!oldRepresentative.contains(row.oldGroupId)) {
            oldRepresentative.insert_or_assign(row.oldGroupId, row.path);
        }
    }

    std::vector<std::int64_t> assigned(groups.size(), -1);
    std::unordered_set<std::int64_t> claimed;

    // Pass 1: a group that contains an old group's representative keeps that
    // old id (smallest such id on merges, for determinism).
    for (std::size_t g = 0; g < groups.size(); ++g) {
        std::int64_t best = -1;
        for (std::size_t member : groups[g]) {
            const std::int64_t oldId = rows[member].oldGroupId;
            if (oldId < 0 || claimed.contains(oldId)) {
                continue;
            }
            if (mapValue(oldRepresentative, oldId) == rows[member].path && (best < 0 || oldId < best)) {
                best = oldId;
            }
        }
        if (best >= 0) {
            assigned[g] = best;
            claimed.insert(best);
        }
    }

    // Pass 2: otherwise reuse the smallest still-unclaimed old id among the
    // group's members (covers representative files that vanished).
    for (std::size_t g = 0; g < groups.size(); ++g) {
        if (assigned[g] >= 0) {
            continue;
        }
        std::int64_t best = -1;
        for (std::size_t member : groups[g]) {
            const std::int64_t oldId = rows[member].oldGroupId;
            if (oldId >= 0 && !claimed.contains(oldId) && (best < 0 || oldId < best)) {
                best = oldId;
            }
        }
        if (best >= 0) {
            assigned[g] = best;
            claimed.insert(best);
        }
    }

    // Pass 3: genuinely new content gets fresh ids past every id ever seen.
    // reservedMaxId covers ids held by rows outside the regroup input
    // (surviving features/embeddings/neighbors rows), so a fresh id can never
    // collide with — and silently inherit — a stale row's data.
    std::int64_t nextId = std::max(maxOldId, reservedMaxId) + 1;
    for (std::int64_t &id : assigned) {
        if (id < 0) {
            id = nextId++;
        }
    }
    return assigned;
}

void deleteOrphanedGroupRows(SqliteDb &database)
{
    execSql(database,
            "DELETE FROM features WHERE content_group_id NOT IN "
            "(SELECT id FROM content_groups);");
    // The embedder owns these tables, so they exist only once it has run.
    if (database.hasTable("embeddings")) {
        execSql(database,
                "DELETE FROM embeddings WHERE content_group_id NOT IN "
                "(SELECT id FROM content_groups);");
    }
    if (database.hasTable("track_neighbors")) {
        execSql(database,
                "DELETE FROM track_neighbors WHERE content_group_id NOT IN "
                "(SELECT id FROM content_groups) OR neighbor_group_id NOT IN "
                "(SELECT id FROM content_groups);");
    }
    // Per-file scalar rows follow their ok files row's lifecycle exactly.
    execSql(database,
            "DELETE FROM file_features WHERE path NOT IN "
            "(SELECT path FROM files WHERE status = 'ok');");
}

std::int64_t countScalar(const SqliteDb &database, std::string_view sql);

// Highest group id referenced anywhere in the store, including rows the
// regroup input does not see (features/embeddings/neighbors whose files
// changed or vanished). Fresh ids must start past ALL of them.
std::int64_t maxReservedGroupId(const SqliteDb &database)
{
    std::int64_t maxId = 0;
    const auto consider = [&](std::string_view sql) {
        maxId = std::max(maxId, countScalar(database, sql));
    };
    consider("SELECT COALESCE(MAX(content_group_id), 0) FROM files;");
    consider("SELECT COALESCE(MAX(id), 0) FROM content_groups;");
    consider("SELECT COALESCE(MAX(content_group_id), 0) FROM features;");
    if (database.hasTable("embeddings")) {
        consider("SELECT COALESCE(MAX(content_group_id), 0) FROM embeddings;");
    }
    if (database.hasTable("track_neighbors")) {
        consider("SELECT COALESCE(MAX(MAX(content_group_id), MAX(neighbor_group_id)), 0) FROM track_neighbors;");
    }
    return maxId;
}

// Feature rows are NOT cleared here: they stay keyed to their stable group
// ids, featureRowFresh() skips the still-valid ones, and
// deleteOrphanedGroupRows() removes the rest. Wiping them would force
// ensureFeatureRows to re-decode every unchanged representative serially
// on any incremental scan or cancel+resume.
int regroupContent(SqliteDb &database)
{
    const std::vector<GroupRow> rows = loadGroupRows(database);
    const std::vector<std::vector<std::size_t>> groups = groupedRows(rows);
    const std::vector<std::int64_t> groupIds = assignStableGroupIds(rows, groups, maxReservedGroupId(database));

    SqlTransaction tx(database, "regroup");
    execSql(database, "UPDATE files SET content_group_id = NULL;");
    execSql(database, "DELETE FROM content_groups;");

    {
        auto insertGroup = prepareOrFail(database, "INSERT INTO content_groups(id) VALUES(?);");
        auto updateFile = prepareOrFail(database, "UPDATE files SET content_group_id = ? WHERE path = ?;");
        for (std::size_t g = 0; g < groups.size(); ++g) {
            insertGroup.resetAndClear();
            insertGroup.bind(1, groupIds[g]);
            execPrepared(insertGroup);

            for (std::size_t member : groups[g]) {
                updateFile.resetAndClear();
                updateFile.bind(1, groupIds[g]);
                bindQText(updateFile, 2, rows[member].path);
                execPrepared(updateFile);
            }
        }
    }
    deleteOrphanedGroupRows(database);
    tx.commit();
    return static_cast<int>(groups.size());
}

int regroupContentIncrementally(SqliteDb &database,
                                const std::unordered_set<std::int64_t> &affectedGroupIds)
{
    const std::vector<GroupRow> rows = loadIncrementalGroupRows(database, affectedGroupIds);
    const std::vector<std::vector<std::size_t>> groups =
        incrementallyGroupedRows(rows, affectedGroupIds);
    const std::vector<std::int64_t> groupIds =
        assignStableGroupIds(rows, groups, maxReservedGroupId(database));

    SqlTransaction tx(database, "incremental regroup");
    {
        auto insertGroup = prepareOrFail(database, "INSERT OR IGNORE INTO content_groups(id) VALUES(?);");
        auto updateFile = prepareOrFail(database, "UPDATE files SET content_group_id = ? WHERE path = ?;");

        for (std::size_t g = 0; g < groups.size(); ++g) {
            insertGroup.resetAndClear();
            insertGroup.bind(1, groupIds[g]);
            execPrepared(insertGroup);
            for (std::size_t member : groups[g]) {
                if (rows[member].oldGroupId == groupIds[g]) {
                    continue;
                }
                updateFile.resetAndClear();
                updateFile.bind(1, groupIds[g]);
                bindQText(updateFile, 2, rows[member].path);
                execPrepared(updateFile);
            }
        }
    }

    // Match the full rebuild's treatment of rows that cannot participate in
    // grouping, then remove only group ids no longer referenced after a
    // split/merge. Stable components and their rows are never rewritten.
    execSql(database,
            "UPDATE files SET content_group_id = NULL "
            "WHERE status != 'ok' OR duration_ms IS NULL OR decode_hash IS NULL "
            "OR chromaprint_fp IS NULL;");
    execSql(database,
            "DELETE FROM content_groups WHERE id NOT IN ("
            " SELECT DISTINCT content_group_id FROM files"
            " WHERE content_group_id IS NOT NULL);");
    deleteOrphanedGroupRows(database);
    tx.commit();
    return static_cast<int>(groups.size());
}

void recordScalarExtraction(std::unordered_map<std::string, ScalarExtraction> &extracted, const FileAnalysis &analysis)
{
    if (analysis.status != "ok") {
        return;
    }
    ScalarExtraction row;
    row.known = analysis.scalars.has_value();
    if (analysis.scalars) {
        row.features = *analysis.scalars;
    }
    extracted.insert_or_assign(analysis.candidate.path, row);
}

struct StaleRep {
    std::int64_t groupId = 0;
    std::string path;
    // The representative's decoded duration from its files row.
    std::int64_t durationMs = 0;
};

// Throws DecodeOversized or DecodeCanceled when admission stops the decode.
std::optional<Dsp::ScalarFeatures> scalarsForRepresentative(const StaleRep &representative,
                                                            const std::unordered_map<std::string, ScalarExtraction> &extracted,
                                                            StageTimings &timings, DecodeGate &gate,
                                                            const DecodeLimits &limits)
{
    const auto it = extracted.find(representative.path);
    if (it != extracted.cend()) {
        return it->second.known ? std::optional<Dsp::ScalarFeatures>(it->second.features) : std::nullopt;
    }
    std::int64_t pcmBytes = expectedPcmBytes(representative.durationMs, limits);
    while (true) {
        std::optional<DecodeGate::Permit> permit = gate.admit(decodeReservation(pcmBytes, false), stopRequested);
        if (!permit) {
            throw DecodeCanceled();
        }
        DecodeAllowance allowance(*permit, limits, pcmBytes, false);
        try {
            // Feature refresh never hashes.
            const auto decodeStarted = std::chrono::steady_clock::now();
            const DecodedAudio decoded = decodeCanonical(representative.path, false, allowance);
            timings.decodeMs = elapsedMs(decodeStarted);
            const auto dspStarted = std::chrono::steady_clock::now();
            const auto scalars = Dsp::analyze(decoded.samples(), Dsp::kSampleRateHz);
            timings.dspMs = elapsedMs(dspStarted);
            return scalars;
        } catch (const DecodeYield &yield) {
            pcmBytes = yield.pcmBytes();
        }
    }
}

struct FeatureFillResult {
    int processed = 0;
    int written = 0;
    int failed = 0;
    int oversized = 0;
    int total = 0;
    bool canceled = false;
    TimingAccumulator timings;
    DecodeGate::AdmissionStats admission;
};

struct FeatureAnalysis {
    StaleRep representative;
    std::string sourceVersion;
    std::optional<Dsp::ScalarFeatures> scalars;
    bool failed = false;
    // A failure because the decoded stream passed the per-track ceiling.
    bool oversized = false;
    // A stop interrupted the analysis; nothing of it is written.
    bool canceled = false;
    StageTimings timings;
};

void emitVerboseFeatureRepresentative(const FeatureAnalysis &analysis);

FeatureAnalysis analyzeFeatureRepresentative(const StaleRep &representative,
                                             const std::unordered_map<std::string, ScalarExtraction> &extracted,
                                             DecodeGate &gate, const DecodeLimits &limits)
{
    FeatureAnalysis analysis;
    analysis.representative = representative;
    try {
        const auto source = AnalysisSource::observe(toStdString(representative.path));
        analysis.scalars = scalarsForRepresentative(representative, extracted, analysis.timings, gate, limits);
        if (source && source == AnalysisSource::observe(toStdString(representative.path)))
            analysis.sourceVersion = toQString(AnalysisSource::version(*source));
    } catch (const DecodeCanceled &) {
        analysis.canceled = true;
    } catch (const DecodeOversized &) {
        analysis.failed = true;
        analysis.oversized = true;
    } catch (const std::exception &) {
        analysis.failed = true;
    }
    return analysis;
}

void analyzeFeatureRepresentatives(const std::vector<StaleRep> &representatives,
                                   const std::unordered_map<std::string, ScalarExtraction> &extracted, int jobs,
                                   DecodeGate &gate, const DecodeLimits &limits,
                                   const std::function<void(FeatureAnalysis &&, int, int)> &completion)
{
    if (representatives.empty()) {
        return;
    }
    requireDecoder();

    const std::size_t workerCount = static_cast<std::size_t>(std::max(1, jobs));
    const std::size_t maxCompleted = workerCount;
    const int total = static_cast<int>(representatives.size());
    std::atomic_size_t nextIndex = 0;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<FeatureAnalysis> completed;
    std::size_t runningWorkers = workerCount;

    const auto workExhausted = [&]() {
        return nextIndex.load(std::memory_order_relaxed) >= representatives.size();
    };

    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (std::size_t worker = 0; worker < workerCount; ++worker) {
        workers.emplace_back([&, worker]() {
            while (!stopRequested()) {
                if (worker >= static_cast<std::size_t>(gate.target())) {
                    // Parked: see analyzePending. Fewer concurrent decoders
                    // is the whole point on seek-sensitive media.
                    std::unique_lock lock(mutex);
                    ready.wait(lock, [&]() {
                        return stopRequested() || workExhausted()
                            || worker < static_cast<std::size_t>(gate.target());
                    });
                    if (stopRequested() || workExhausted()) {
                        break;
                    }
                    continue;
                }
                const std::size_t index = nextIndex.fetch_add(1, std::memory_order_relaxed);
                if (index >= representatives.size()) {
                    break;
                }
                FeatureAnalysis analysis =
                    analyzeFeatureRepresentative(representatives[index], extracted, gate, limits);
                if (analysis.canceled) {
                    break;
                }
                {
                    std::unique_lock lock(mutex);
                    ready.wait(lock, [&]() { return completed.size() < maxCompleted || stopRequested(); });
                    // Push even on stop: this analysis is already paid for, and
                    // the caller drains the queue before finishing, so the row
                    // stays durable. The bound may overshoot by one per worker
                    // during shutdown, which is harmless.
                    completed.push_back(std::move(analysis));
                }
                ready.notify_all();
            }
            {
                std::lock_guard lock(mutex);
                --runningWorkers;
            }
            ready.notify_all();
        });
    }

    const auto finish = muzaiten::native::makeScopeGuard([&] {
        stopRunningWorkers(mutex, runningWorkers, ready);
        for (std::thread &worker : workers) {
            worker.join();
        }
    });

    int processed = 0;
    while (true) {
        std::unique_lock lock(mutex);
        ready.wait(lock, [&]() { return !completed.empty() || runningWorkers == 0; });
        while (!completed.empty()) {
            FeatureAnalysis analysis = std::move(completed.front());
            completed.pop_front();
            ready.notify_all();
            lock.unlock();
            ++processed;
            const double decodeMs = static_cast<double>(analysis.timings.decodeMs);
            completion(std::move(analysis), processed, total);
            if (gate.recordDecodeMs(decodeMs)) {
                ready.notify_all();
            }
            lock.lock();
        }
        if (runningWorkers == 0) {
            break;
        }
    }
}

// Phase-local rate for feature fill: emit rate=- eta=- until the phase window
// is warm (≥2 s span with movement). Never falls back to lifetime n/elapsed
// after the feature phase starts (that would re-show file-phase thruput).
class FeatureProgressRate final {
public:
    struct Snapshot {
        std::string rateText = "-";
        std::string etaText = "-";
    };

    Snapshot update(double phaseElapsedSecs, int processed, int total)
    {
        m_samples.push_back({phaseElapsedSecs, processed});
        while (m_samples.size() > 2 && phaseElapsedSecs - m_samples.front().elapsedSecs > kWindowSecs) {
            m_samples.pop_front();
        }
        const Sample &oldest = m_samples.front();
        const double span = phaseElapsedSecs - oldest.elapsedSecs;
        if (span < kMinSpanSecs || processed <= oldest.processed) {
            return {};
        }
        const double rate = static_cast<double>(processed - oldest.processed) / span;
        Snapshot snapshot;
        snapshot.rateText = std::format("{:.1f}", rate);
        if (rate > 0.0 && total > processed) {
            snapshot.etaText =
                std::to_string(static_cast<std::int64_t>(std::ceil(static_cast<double>(total - processed) / rate)));
        } else if (total <= processed) {
            snapshot.etaText = "0";
        }
        return snapshot;
    }

private:
    struct Sample {
        double elapsedSecs = 0.0;
        int processed = 0;
    };
    static constexpr double kWindowSecs = 60.0;
    static constexpr double kMinSpanSecs = 2.0;
    std::deque<Sample> m_samples;
};

void emitFeatureProgress(int processed, int total,
                         std::chrono::steady_clock::time_point scanStarted,
                         std::chrono::steady_clock::time_point phaseStarted,
                         FeatureProgressRate &phaseRate)
{
    const auto now = std::chrono::steady_clock::now();
    const double elapsedSecs = std::chrono::duration<double>(now - scanStarted).count();
    const double phaseElapsedSecs = std::chrono::duration<double>(now - phaseStarted).count();
    const auto snapshot = phaseRate.update(phaseElapsedSecs, processed, total);
    if (g_progressJsonl) {
        Json payload{
            {"protocol_version", 1},
            {"request_id", toStdString(g_progressRequestId)},
            {"event", "progress"},
            {"phase", "scalar-features"},
            {"completed", processed},
            {"total", total},
            {"unit", "groups"},
        };
        if (snapshot.rateText != "-") {
            payload["rate"] = parseDoubleOr(snapshot.rateText, 0.0);
        }
        if (snapshot.etaText != "-") {
            payload["eta_seconds"] = static_cast<int64_t>(parseInt64Or(snapshot.etaText, 0));
        }
        writeLine(stdout, muzaiten::native::dumpJson(payload));
        return;
    }
    const std::string line = std::format("progress {}/{} elapsed={:.1f} rate={} eta={}", processed, total, elapsedSecs, snapshot.rateText, snapshot.etaText);
    writeLine(stderr, toStdString(line));
}

// A stale group whose representative already has fresh per-file scalars:
// the group row is written by copying these values, with no decode. The nine
// optional doubles and extractor string are preserved as stored in file_features.
struct StaleRepCopy {
    std::int64_t groupId = 0;
    std::array<std::optional<double>, 9> scalars;
    std::string extractor;
};

struct MaterializedStaleReps {
    std::vector<StaleRepCopy> copies;
    std::vector<StaleRep> decodes;
};

// Songs that this run measured on request, although their results were current.
constexpr std::string_view kMeasuredAgainTable =
    "CREATE TEMP TABLE IF NOT EXISTS measured_again(path TEXT PRIMARY KEY);";

MaterializedStaleReps materializeStaleReps(const SqliteDb &database)
{
    // Matches featureRowFresh: missing row, older version, and NULL version
    // are stale; exact current version is fresh. Representative is MIN(path)
    // over ok file rows, matching the previous serial loop. The outer join
    // against file_features splits the stale set into copyable groups
    // (representative has fresh per-file scalars) and groups that still
    // need a decode.
    auto reps = prepareOrFail(
        database,
        "SELECT s.content_group_id, s.path, ff.version IS NOT NULL,"
        " ff.tempo_bpm, ff.loudness_lufs, ff.loudness_std_db,"
        " ff.spectral_centroid_mean_hz, ff.spectral_centroid_std_hz,"
        " ff.spectral_flatness_mean, ff.zero_crossing_rate,"
        " ff.onset_rate_hz, ff.energy, ff.extractor "
        "FROM (SELECT f.content_group_id AS content_group_id,"
        "             MIN(f.path) AS path "
        "      FROM files f "
        "      LEFT JOIN features feat"
        "        ON feat.content_group_id = f.content_group_id "
        "      WHERE f.content_group_id IS NOT NULL AND f.status = 'ok' "
        "        AND (feat.version IS NULL OR feat.version != ?1 OR f.content_group_id IN "
        "             (SELECT content_group_id FROM files WHERE path IN (SELECT path FROM temp.measured_again))) "
        "      GROUP BY f.content_group_id) s "
        "LEFT JOIN file_features ff ON ff.path = s.path AND ff.version = ?1 "
        "ORDER BY ff.version IS NOT NULL DESC, "
        "CASE WHEN ff.version IS NULL THEN s.path END, s.content_group_id;");
    reps.bind(1, std::string_view(Dsp::kDspVersion));

    MaterializedStaleReps stale;
    while (stepOrFail(reps)) {
        if (reps.columnInt(2) != 0) {
            StaleRepCopy copy;
            copy.groupId = reps.columnInt64(0);
            for (std::size_t i = 0; i < copy.scalars.size(); ++i) {
                const int col = static_cast<int>(i) + 3;
                if (!reps.columnIsNull(col)) {
                    copy.scalars[i] = reps.columnDouble(col);
                }
            }
            copy.extractor = colQString(reps, 12);
            stale.copies.push_back(std::move(copy));
        } else {
            stale.decodes.push_back(StaleRep{reps.columnInt64(0), colQString(reps, 1)});
        }
    }
    return stale;
}

// The representative is the first path of its group, and rows of songs that
// moved or left the library stay in the store. A group whose representative
// cannot be read is measured from its next readable copy instead.
void replaceUnreadableRepresentatives(const SqliteDb &database, std::vector<StaleRep> &representatives)
{
    auto members = prepareOrFail(
        database, "SELECT path FROM files WHERE content_group_id = ? AND status = 'ok' ORDER BY path;");
    for (StaleRep &representative : representatives) {
        if (::access(representative.path.c_str(), R_OK) == 0) continue;
        members.resetAndClear();
        members.bind(1, representative.groupId);
        while (stepOrFail(members)) {
            const std::string path = colQString(members, 0);
            if (::access(path.c_str(), R_OK) == 0) {
                representative.path = path;
                break;
            }
        }
    }
}

// Fills each decode representative's duration from its files row, so its
// decode reserves its memory up front instead of growing into it.
void loadRepresentativeDurations(const SqliteDb &database, std::vector<StaleRep> &representatives)
{
    auto query = prepareOrFail(database, "SELECT duration_ms FROM files WHERE path = ?;");
    for (StaleRep &representative : representatives) {
        query.resetAndClear();
        bindQText(query, 1, representative.path);
        representative.durationMs = stepOrFail(query) ? std::max<std::int64_t>(0, query.columnInt64(0)) : 0;
    }
}

FeatureFillResult ensureFeatureRows(SqliteDb &database,
                                    const std::unordered_map<std::string, ScalarExtraction> &extracted,
                                    int jobs, const DecodeLimits &limits, bool progress, bool verbose,
                                    std::chrono::steady_clock::time_point scanStarted)
{
    FeatureFillResult result;
    execSql(database, kMeasuredAgainTable);
    MaterializedStaleReps stale = materializeStaleReps(database);
    replaceUnreadableRepresentatives(database, stale.decodes);
    loadRepresentativeDurations(database, stale.decodes);
    result.total = static_cast<int>(stale.copies.size() + stale.decodes.size());

    const auto phaseStarted = std::chrono::steady_clock::now();
    FeatureProgressRate phaseRate;
    int lastProgress = -1;
    auto lastProgressEmit = phaseStarted;
    const auto maybeEmit = [&](bool force) {
        if (!progress) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!force && result.processed != result.total && result.processed - lastProgress < 25
            && std::chrono::duration_cast<std::chrono::seconds>(now - lastProgressEmit).count() < 2) {
            return;
        }
        emitFeatureProgress(result.processed, result.total, scanStarted, phaseStarted, phaseRate);
        lastProgress = result.processed;
        lastProgressEmit = now;
    };

    if (progress) {
        emitFeatureProgress(0, result.total, scanStarted, phaseStarted, phaseRate);
        lastProgress = 0;
        lastProgressEmit = std::chrono::steady_clock::now();
    }

    auto upsert = prepareOrFail(
        database,
        "INSERT INTO features("
        " content_group_id, tempo_bpm, loudness_lufs, loudness_std_db,"
        " spectral_centroid_mean_hz, spectral_centroid_std_hz,"
        " spectral_flatness_mean, zero_crossing_rate, onset_rate_hz,"
        " energy, extractor, version)"
        " VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"
        " ON CONFLICT(content_group_id) DO UPDATE SET"
        " tempo_bpm = excluded.tempo_bpm,"
        " loudness_lufs = excluded.loudness_lufs,"
        " loudness_std_db = excluded.loudness_std_db,"
        " spectral_centroid_mean_hz = excluded.spectral_centroid_mean_hz,"
        " spectral_centroid_std_hz = excluded.spectral_centroid_std_hz,"
        " spectral_flatness_mean = excluded.spectral_flatness_mean,"
        " zero_crossing_rate = excluded.zero_crossing_rate,"
        " onset_rate_hz = excluded.onset_rate_hz,"
        " energy = excluded.energy,"
        " extractor = excluded.extractor,"
        " version = excluded.version;");
    // Copy path first: stale groups whose representative already has fresh
    // per-file scalars become pure SQL upserts (no decode, no workers). Batch
    // writes into transactions to avoid one WAL sync per row.
    {
        std::optional<SqlTransaction> tx;
        int uncommitted = 0;
        auto lastCommit = std::chrono::steady_clock::now();
        const auto flushCopyTx = [&](bool force) {
            if (!tx.has_value() || uncommitted == 0) return;
            const auto now = std::chrono::steady_clock::now();
            if (!force && uncommitted < 25
                && std::chrono::duration_cast<std::chrono::seconds>(now - lastCommit).count() < 5) {
                return;
            }
            tx->commit();
            tx.reset();
            uncommitted = 0;
            lastCommit = now;
        };
        for (const StaleRepCopy &copy : stale.copies) {
            if (stopRequested()) {
                break;
            }
            if (!tx.has_value()) {
                tx.emplace(database, "feature copy batch");
            }
            upsert.resetAndClear();
            upsert.bind(1, copy.groupId);
            for (std::size_t i = 0; i < copy.scalars.size(); ++i) {
                bindOptionalDouble(upsert, static_cast<int>(i) + 2, copy.scalars[i]);
            }
            bindQText(upsert, 11, copy.extractor);
            upsert.bind(12, std::string_view(Dsp::kDspVersion));
            execPrepared(upsert);
            ++result.processed;
            ++result.written;
            ++uncommitted;
            flushCopyTx(false);
            maybeEmit(result.processed == result.total);
#ifdef MUZAITEN_FEATURES_TEST_CHECKPOINTS
            featuresTestCheckpoint("feature-copy", result.written);
#endif
        }
        flushCopyTx(true);
    }
    const int copiesDone = result.processed;

    // Decode fallback for representatives without a fresh per-file row, and
    // backfill of file_features so future version bumps copy instead.
    auto fileUpsert = prepareFileFeaturesUpsert(database);
    auto sourceUpsert = prepareOrFail(
        database,
        "UPDATE analysis_file_sources SET scalar_version = ? WHERE path = ? AND file_version = ?;");
    std::optional<SqlTransaction> decodeTx;
    int decodeUncommitted = 0;
    auto lastDecodeCommit = std::chrono::steady_clock::now();
    const auto flushDecodeTx = [&](bool force) {
        if (!decodeTx.has_value() || decodeUncommitted == 0) return;
        const auto now = std::chrono::steady_clock::now();
        if (!force && decodeUncommitted < 25
            && std::chrono::duration_cast<std::chrono::seconds>(now - lastDecodeCommit).count() < 5) {
            return;
        }
        decodeTx->commit();
        decodeTx.reset();
        decodeUncommitted = 0;
        lastDecodeCommit = now;
    };
    const auto completion = [&](FeatureAnalysis &&analysis, int processed, int) {
        result.processed = copiesDone + processed;
        result.timings.add(analysis.timings);
        if (verbose) {
            emitVerboseFeatureRepresentative(analysis);
        }
        if (analysis.failed) {
            ++result.failed;
            if (analysis.oversized) {
                ++result.oversized;
            }
        } else {
            if (!decodeTx.has_value()) {
                decodeTx.emplace(database, "feature decode batch");
            }
            bindScalarRow(upsert, analysis.representative.groupId, analysis.scalars);
            execPrepared(upsert);
            upsertFileFeatures(fileUpsert, analysis.representative.path, analysis.scalars);
            if (!analysis.sourceVersion.empty()) {
                sourceUpsert.resetAndClear();
                sourceUpsert.bind(1, std::string_view(Dsp::kDspVersion));
                bindQText(sourceUpsert, 2, analysis.representative.path);
                bindQText(sourceUpsert, 3, analysis.sourceVersion);
                execPrepared(sourceUpsert);
            }
            ++result.written;
            ++decodeUncommitted;
            flushDecodeTx(false);
        }
        maybeEmit(result.processed == result.total);
    };
    // Workers only decode and analyze. The main thread owns these SqliteStmt
    // objects so the feature database remains a single-writer connection.
    if (!stopRequested()) {
        DecodeGate gate(std::max(1, jobs), 1, std::max(1, jobs), limits.budgetBytes);
        analyzeFeatureRepresentatives(stale.decodes, extracted, jobs, gate, limits, completion);
        result.admission = gate.admissionStats();
    }
    flushDecodeTx(true);
    result.canceled = stopRequested();

    if (progress && (result.canceled || lastProgress != result.processed)) {
        emitFeatureProgress(result.processed, result.total, scanStarted, phaseStarted, phaseRate);
    }
    return result;
}

std::int64_t countScalar(const SqliteDb &database, std::string_view sql)
{
    auto query = database.prepare(sql);
    if (!query) {
        return 0;
    }
    auto row = query->step();
    if (!row || !*row) {
        return 0;
    }
    return query->columnInt64(0);
}

// Feature rows written by a different analyzer version than this binary's;
// they are recomputed on the next scan and, until then, hidden from the
// app-side read path (FeatureStore filters by expected version).
std::int64_t staleFeatureCount(const SqliteDb &database)
{
    auto query = prepareOrFail(database, "SELECT COUNT(*) FROM features WHERE version != ?;");
    query.bind(1, std::string_view(Dsp::kDspVersion));
    return stepOrFail(query) ? query.columnInt64(0) : 0;
}

Json statusJson(const SqliteDb &database)
{
    Json statuses = Json::object();
    std::int64_t files = 0;
    {
        auto statusQuery = prepareOrFail(database, "SELECT status, COUNT(*) FROM files GROUP BY status ORDER BY status;");
        while (stepOrFail(statusQuery)) {
            const std::int64_t count = statusQuery.columnInt64(1);
            files += count;
            statuses[statusQuery.columnText(0)] = count;
        }
    }

    // Unlike countScalar(), a failed count is an error here, not zero rows.
    const auto strictCount = [&database](std::string_view sql) {
        auto query = prepareOrFail(database, sql);
        if (!stepOrFail(query)) {
            fail("count query returned no row");
        }
        return query.columnInt64(0);
    };
    const std::int64_t groups = strictCount("SELECT COUNT(*) FROM content_groups;");
    const std::int64_t featured = strictCount("SELECT COUNT(*) FROM features;");
    const std::int64_t featuredStale = staleFeatureCount(database);
    return Json{
        {"schema_version", kSchemaVersion},
        {"dsp_version", Dsp::kDspVersion},
        {"files", files},
        {"statuses", std::move(statuses)},
        {"groups", groups},
        {"features", featured},
        {"featured_groups", featured},
        {"featured_fresh", featured - featuredStale},
        {"featured_stale", featuredStale},
        {"pending", 0},
        {"missing_indexes", stringListToJsonArray(missingStoreIndexes(database))},
    };
}

Json timingStatsJson(std::vector<std::int64_t> values)
{
    if (values.empty()) {
        return Json{
            {"total_ms", 0},
            {"mean_ms", 0.0},
            {"p50_ms", 0},
            {"p95_ms", 0},
        };
    }
    std::sort(values.begin(), values.end());
    std::int64_t total = 0;
    for (const std::int64_t value : values) {
        total += value;
    }
    const auto percentile = [&](double fraction) {
        const auto index = static_cast<std::size_t>(
            std::clamp<std::size_t>(
                static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(values.size()))) - 1,
                0,
                values.size() - 1));
        return values.at(index);
    };
    return Json{
        {"total_ms", total},
        {"mean_ms", static_cast<double>(total) / static_cast<double>(values.size())},
        {"p50_ms", percentile(0.50)},
        {"p95_ms", percentile(0.95)},
    };
}

Json timingsJson(const TimingAccumulator &timings)
{
    return Json{
        {"stage_wait", timingStatsJson(timings.stageWait)},
        {"decode", timingStatsJson(timings.decode)},
        {"hash", timingStatsJson(timings.hash)},
        {"dsp", timingStatsJson(timings.dsp)},
        {"fp", timingStatsJson(timings.fp)},
    };
}

Json featureFillTimingsJson(const TimingAccumulator &timings)
{
    return Json{
        {"decode", timingStatsJson(timings.decode)},
        {"dsp", timingStatsJson(timings.dsp)},
    };
}

Json scanJson(int scanned, int skipped, int failed, int groups, int featured,
              int featuredStale, double elapsedSecs = 0.0, const Json &timings = Json::object(),
              bool canceled = false, const std::string &power = "turbo",
              int jobs = 1, const FeatureFillResult *featureFill = nullptr)
{
    Json object{
        {"schema_version", kSchemaVersion},
        {"scanned", scanned},
        {"skipped", skipped},
        {"failed", failed},
        {"canceled", canceled},
        {"power", toStdString(power)},
        {"jobs", jobs},
        {"groups", groups},
        {"dsp_version", Dsp::kDspVersion},
        {"featured_groups", featured},
        {"featured_fresh", featured - featuredStale},
        {"featured_stale", featuredStale},
        {"elapsed_secs", elapsedSecs},
        {"timings", (!timings.is_object() || timings.empty()) ? timingsJson({}) : timings},
    };
    if (featureFill != nullptr) {
        object["feature_groups_processed"] = featureFill->processed;
        object["features_written"] = featureFill->written;
        object["feature_groups_failed"] = featureFill->failed;
        object["feature_fill_timings"] = featureFillTimingsJson(featureFill->timings);
    }
    return object;
}

int currentGroupCount(const SqliteDb &database)
{
    return static_cast<int>(countScalar(database, "SELECT COUNT(*) FROM content_groups;"));
}

int currentFeatureCount(const SqliteDb &database)
{
    return static_cast<int>(countScalar(database, "SELECT COUNT(*) FROM features;"));
}

bool hasUngroupedOkRows(const SqliteDb &database)
{
    return countScalar(database, "SELECT COUNT(*) FROM files WHERE status = 'ok' AND content_group_id IS NULL;") > 0;
}

void beginTransaction(SqliteDb &database)
{
    execSql(database, "BEGIN;");
}

void commitTransaction(SqliteDb &database)
{
    execSql(database, "COMMIT;");
}

void upsertMeta(SqliteDb &database, const std::string &key, const std::string &value)
{
    auto query = prepareOrFail(
        database,
        "INSERT INTO meta(key, value) VALUES(?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
    bindQText(query, 1, key);
    bindQText(query, 2, value);
    execPrepared(query);
}

void writeLastScanSummary(SqliteDb &database, int scanned, int skipped, int failed,
                          double elapsedSecs, const std::string &power)
{
    const double meanMsPerTrack = scanned > 0
        ? elapsedSecs * 1000.0 / static_cast<double>(scanned)
        : 0.0;
    upsertMeta(database, "last_scan_finished_at",
               std::to_string(currentEpochSeconds()));
    upsertMeta(database, "last_scan_elapsed_secs", std::format("{:.3f}", elapsedSecs));
    upsertMeta(database, "last_scan_scanned", std::to_string(scanned));
    upsertMeta(database, "last_scan_skipped", std::to_string(skipped));
    upsertMeta(database, "last_scan_failed", std::to_string(failed));
    upsertMeta(database, "last_scan_mean_ms_per_track", std::format("{:.3f}", meanMsPerTrack));
    upsertMeta(database, "last_scan_power", power);
}

void emitJson(const Json &object)
{
    writeLine(stdout, muzaiten::native::dumpJson(object));
}

void emitPlain(const Json &object)
{
    if (!object.is_object()) return;
    for (auto it = object.begin(); it != object.end(); ++it) {
        std::string valueText;
        if (it.value().is_object() || it.value().is_array()) {
            valueText = muzaiten::native::dumpJson(it.value());
        } else if (it.value().is_string()) {
            valueText = it.value().get<std::string>();
        } else if (it.value().is_boolean()) {
            valueText = it.value().get<bool>() ? "true" : "false";
        } else if (it.value().is_number_integer()) {
            valueText = std::to_string(it.value().get<int64_t>());
        } else if (it.value().is_number_unsigned()) {
            valueText = std::to_string(it.value().get<uint64_t>());
        } else if (it.value().is_number_float()) {
            valueText = toStdString(std::to_string(it.value().get<double>()));
        }
        writeLine(stdout, it.key() + ": " + valueText);
    }
}

void emitVerboseFile(const FileAnalysis &analysis)
{
    const std::string line = std::format("file {} stage_wait={} decode={} hash={} dsp={} fp={} input={} {}", analysis.status, analysis.timings.stageWaitMs, analysis.timings.decodeMs, analysis.timings.hashMs, analysis.timings.dspMs, analysis.timings.fpMs, analysis.decodeInput, analysis.candidate.path);
    writeLine(stderr, toStdString(line));
}

void emitVerboseFeatureRepresentative(const FeatureAnalysis &analysis)
{
    const std::string line = std::format("representative {} decode={} dsp={} {}", analysis.oversized ? "oversized"
                                : (analysis.failed ? "decode_failed" : "ok"), analysis.timings.decodeMs, analysis.timings.dspMs, analysis.representative.path);
    writeLine(stderr, toStdString(line));
}

// Recent throughput over a sliding window, not the lifetime average: after
// hours of scanning the lifetime mean barely moves, which hides the effect
// of a power change (or any slowdown) from the rate/ETA display.
class ProgressRate final {
public:
    double update(double elapsedSecs, int analyzed)
    {
        m_samples.push_back({elapsedSecs, analyzed});
        while (m_samples.size() > 2 && elapsedSecs - m_samples.front().elapsedSecs > kWindowSecs) {
            m_samples.pop_front();
        }
        const Sample &oldest = m_samples.front();
        const double span = elapsedSecs - oldest.elapsedSecs;
        if (span >= kMinSpanSecs && analyzed > oldest.analyzed) {
            return static_cast<double>(analyzed - oldest.analyzed) / span;
        }
        return elapsedSecs > 0.0 ? static_cast<double>(analyzed) / elapsedSecs : 0.0;
    }

private:
    struct Sample {
        double elapsedSecs = 0.0;
        int analyzed = 0;
    };
    static constexpr double kWindowSecs = 60.0;
    static constexpr double kMinSpanSecs = 2.0;
    std::deque<Sample> m_samples;
};

void emitProgress(int analyzed, int total, std::chrono::steady_clock::time_point started,
                  ProgressRate &recentRate)
{
    const double elapsedSecs = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    const double rate = recentRate.update(elapsedSecs, analyzed);
    const std::string eta = rate > 0.0
        ? std::to_string(static_cast<std::int64_t>(std::ceil(static_cast<double>(total - analyzed) / rate)))
        : "-";
    if (g_progressJsonl) {
        Json payload{
            {"protocol_version", 1},
            {"request_id", toStdString(g_progressRequestId)},
            {"event", "progress"},
            {"phase", "native-files"},
            {"completed", analyzed},
            {"total", total},
            {"unit", "files"},
            {"rate", rate},
        };
        if (eta != "-") {
            payload["eta_seconds"] = static_cast<int64_t>(parseInt64Or(eta, 0));
        }
        writeLine(stdout, muzaiten::native::dumpJson(payload));
        return;
    }
    const std::string line = std::format("progress {}/{} elapsed={:.1f} rate={:.1f} eta={}", analyzed, total, elapsedSecs, rate, eta);
    writeLine(stderr, toStdString(line));
}

void emitPhase(const std::string &phase)
{
    if (g_progressJsonl) {
        const Json payload{
            {"protocol_version", 1},
            {"request_id", toStdString(g_progressRequestId)},
            {"event", "phase"},
            {"phase", toStdString(phase)},
        };
        writeLine(stdout, muzaiten::native::dumpJson(payload));
        return;
    }
    writeLine(stderr, "phase " + toStdString(phase));
}

// Decoded-memory admission across both analysis pools of one run.
Json decodeBudgetJson(const DecodeLimits &limits, const DecodeGate::AdmissionStats &files,
                      int filesOversized, const FeatureFillResult *fill)
{
    DecodeGate::AdmissionStats total = files;
    int oversized = filesOversized;
    if (fill != nullptr) {
        total.peakReservedBytes = std::max(total.peakReservedBytes, fill->admission.peakReservedBytes);
        total.exclusiveAdmissions += fill->admission.exclusiveAdmissions;
        total.yields += fill->admission.yields;
        oversized += fill->oversized;
    }
    return Json{
        {"budget_bytes", limits.budgetBytes},
        {"ceiling_bytes", limits.ceilingBytes},
        {"peak_reserved_bytes", total.peakReservedBytes},
        {"exclusive_admissions", total.exclusiveAdmissions},
        {"yields", total.yields},
        {"oversized", oversized},
    };
}

// A refresh's value for a byte-size option: the flag, then the state
// setting, then the built-in default.
std::int64_t resolveByteOption(const std::optional<std::int64_t> &flag, const StoreFile &statePath, const std::string &key,
                         std::int64_t fallback)
{
    if (flag) {
        return *flag;
    }
    return parseByteSize(readStateSetting(statePath, key)).value_or(fallback);
}

void checkpointFeaturesWal(SqliteDb &database, bool nonBlocking = false)
{
    // Never stall behind a pinned reader during exit or cancellation: try a
    // nonblocking TRUNCATE first so an idle store shrinks its WAL to zero, and
    // immediately fall back to PASSIVE when another connection holds a snapshot.
    // A canceled run copies first, which leaves the truncation nothing to do but
    // empty the log.
    (void)database.exec("PRAGMA busy_timeout = 0;");
    const auto restoreTimeout = muzaiten::native::makeScopeGuard([&database] {
        (void)database.exec("PRAGMA busy_timeout = 5000;");
    });
    if (!nonBlocking) {
        if (auto checkpoint = database.prepare("PRAGMA wal_checkpoint(TRUNCATE);")) {
            if (auto row = checkpoint->step(); row && *row && checkpoint->columnInt(0) == 0) {
                return;
            }
        }
    }
    if (auto checkpoint = database.prepare("PRAGMA wal_checkpoint(PASSIVE);")) {
        const auto row = checkpoint->step();
        const bool complete = row && *row && checkpoint->columnInt(0) == 0
            && checkpoint->columnInt(1) == checkpoint->columnInt(2);
        checkpoint->reset();
        if (nonBlocking && complete) (void)database.exec("PRAGMA wal_checkpoint(TRUNCATE);");
    }
}

void checkpointFeaturesWalFile(const std::string &featuresPath, bool nonBlocking = false)
{
    std::error_code ec;
    const std::filesystem::path fsPath = qtFsPath(featuresPath);
    if (!std::filesystem::is_regular_file(fsPath, ec)) return;
    const std::string canonicalPath = canonicalPathOrAbsolute(featuresPath);
    const std::filesystem::path walPath(canonicalPath + "-wal");
    ec.clear();
    if (!std::filesystem::exists(walPath, ec) || std::filesystem::file_size(walPath, ec) == 0 || ec) return;
    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 0;
    if (auto database = SqliteDb::open(std::filesystem::path(canonicalPath), opts)) {
        checkpointFeaturesWal(*database, nonBlocking);
    }
}

// A recorded decode failure is final for that size and modification time.
// Stores without this mark can also hold failures of files that were only
// unavailable, so their failures are tried once more.
void retryUnverifiedFailures(SqliteDb &database)
{
    {
        auto mark = prepareOrFail(database, "SELECT 1 FROM meta WHERE key = 'decode_failures_verified';");
        if (stepOrFail(mark)) return;
    }
    SqlTransaction transaction(database, "failure retry");
    execSql(database, "DELETE FROM files WHERE status = 'decode_failed';");
    execSql(database, "INSERT INTO meta(key, value) VALUES('decode_failures_verified', '1');");
    transaction.commit();
}

Json runNativeRefresh(const RefreshOptions &options)
{
    g_stopRequested.store(false, std::memory_order_relaxed);
    std::signal(SIGTERM, requestStop);
    std::signal(SIGINT, requestStop);

    const EffectivePower effective = resolvePower(options);
    if (options.power != Power::Unspecified) {
        applyPowerPriority(effective.power);
    }
    const std::string effectivePowerName = powerName(effective.power);
    const std::int64_t stagingBytes = options.stagingBytes.value_or(
        parseByteSize(readStateSetting(options.statePath, "analysis.stagingBytes",
                                       "0"))
            .value_or(0));
    DecodeLimits limits;
    limits.budgetBytes = resolveByteOption(options.decodeBudgetBytes, options.statePath,
                                           "analysis.decodeBudgetBytes", kDefaultDecodeBudgetBytes);
    limits.ceilingBytes = resolveByteOption(options.decodeCeilingBytes, options.statePath,
                                            "analysis.decodeCeilingBytes", kDefaultDecodeCeilingBytes);
    if (limits.ceilingBytes <= 0) {
        limits.ceilingBytes = kDefaultDecodeCeilingBytes;
    }

    const auto scanStarted = std::chrono::steady_clock::now();
    SqliteDb database = openFeaturesDatabase(options.featuresPath);
    initSchema(database);
    retryUnverifiedFailures(database);

    if (options.stage == Stage::Features) {
        if (options.progress) {
            emitPhase("grouping");
        }
        // Identity scans leave every successful file grouped before they
        // return. A feature-only refresh must not rebuild 99k-file
        // Chromaprint groups merely to copy stale scalar rows; regroup only
        // when an interrupted/external workflow actually left ok rows
        // ungrouped. Keep emitting the existing phase marker so the progress
        // wire protocol and GUI state machine do not change.
        const int groups = hasUngroupedOkRows(database)
            ? regroupContent(database)
            : currentGroupCount(database);
        if (options.progress) {
            emitPhase("features");
        }
        const FeatureFillResult fill = ensureFeatureRows(database, {}, effective.jobs, limits, options.progress,
                                                         options.verbose, scanStarted);
        const int featured = currentFeatureCount(database);
        Json payload = scanJson(0, 0, 0, groups, featured,
                                static_cast<int>(staleFeatureCount(database)),
                                std::chrono::duration<double>(
                                    std::chrono::steady_clock::now() - scanStarted)
                                    .count(),
                                Json::object(),
                                fill.canceled,
                                effectivePowerName,
                                effective.jobs,
                                &fill);
        payload["decode_budget"] = decodeBudgetJson(limits, {}, 0, &fill);
        checkpointFeaturesWal(database, fill.canceled || stopRequested());
        return payload;
    }

    const std::vector<Candidate> candidates = options.corePath
        ? loadCoreCandidates(*options.corePath, options.libraryPath, options.limit)
        : loadCandidates(options.libraryPath, options.limit);
    const auto [pending, skipped] = splitPending(database, candidates, options.force);
    // Ungrouped successful rows that predate this process (for example after
    // canceling between file analysis and grouping) have lost their previous
    // group-id context. Preserve exact split semantics by taking the full
    // fallback in that rare recovery case; rows made pending below retain
    // their previous ids in Candidate and use the incremental path.
    const bool hadUngroupedOkRows = hasUngroupedOkRows(database);
    if (pending.empty()) {
        FeatureFillResult fill;
        const FeatureFillResult *fillPtr = nullptr;
        if (options.stage == Stage::All) {
            if (hasUngroupedOkRows(database)) {
                if (options.progress) {
                    emitPhase("grouping");
                }
                regroupContent(database);
            }
            if (options.progress) {
                emitPhase("features");
            }
            fill = ensureFeatureRows(database, {}, effective.jobs, limits, options.progress, options.verbose,
                                     scanStarted);
            fillPtr = &fill;
        }
        // No last-scan summary here: a run that analyzed nothing must not
        // clobber the meta rows describing the last real scan.
        const double elapsedSecs =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - scanStarted).count();
        Json payload =
            scanJson(0, skipped, 0, currentGroupCount(database), currentFeatureCount(database),
                     static_cast<int>(staleFeatureCount(database)),
                     elapsedSecs,
                     Json::object(),
                     fill.canceled,
                     effectivePowerName,
                     effective.jobs,
                     fillPtr);
        payload["decode_budget"] = decodeBudgetJson(limits, {}, 0, fillPtr);
        checkpointFeaturesWal(database, fill.canceled || stopRequested());
        return payload;
    }

    int lastProgress = 0;
    auto lastProgressEmit = scanStarted;
    TimingAccumulator timings;
    timings.reserve(pending.size());
    std::unordered_map<std::string, ScalarExtraction> extracted;
    std::unordered_set<std::int64_t> affectedGroupIds;
    for (const Candidate &candidate : pending) {
        if (candidate.previousGroupId >= 0) {
            affectedGroupIds.insert(candidate.previousGroupId);
        }
    }
    int scanned = 0;
    int failed = 0;
    int oversized = 0;

    auto fileFeaturesUpsert = prepareFileFeaturesUpsert(database);
    auto fileFeaturesDelete = prepareOrFail(database, "DELETE FROM file_features WHERE path = ?;");
    // A current group row counts as known, so the feature phase needs to hear
    // which songs were measured on request. It replaces their rows then.
    execSql(database, kMeasuredAgainTable);
    auto measuredAgain = prepareOrFail(database, "INSERT OR IGNORE INTO temp.measured_again VALUES(?);");
    beginTransaction(database);
    int uncommitted = 0;
    auto lastCommit = std::chrono::steady_clock::now();
    const auto commitIfNeeded = [&](bool force) {
        const auto now = std::chrono::steady_clock::now();
        if (!force && uncommitted < 25
            && std::chrono::duration_cast<std::chrono::seconds>(now - lastCommit).count() < 5) {
            return;
        }
        if (uncommitted == 0) {
            return;
        }
        commitTransaction(database);
        beginTransaction(database);
        uncommitted = 0;
        lastCommit = now;
    };

    ProgressRate recentRate;
    const auto completion = [&](FileAnalysis &&analysis, int analyzed, int total) {
        if (options.verbose) {
            emitVerboseFile(analysis);
        }
        if (options.progress) {
            const auto now = std::chrono::steady_clock::now();
            if (analyzed == total || analyzed - lastProgress >= 25
                || std::chrono::duration_cast<std::chrono::seconds>(now - lastProgressEmit).count() >= 2) {
                emitProgress(analyzed, total, scanStarted, recentRate);
                lastProgress = analyzed;
                lastProgressEmit = now;
            }
        }
        if (analysis.status != "ok") {
            ++failed;
        }
        if (analysis.status == "oversized") {
            ++oversized;
        }
        timings.add(analysis.timings);
        if (analysis.status == kUnavailable) {
            ++scanned;
            return;
        }
        recordScalarExtraction(extracted, analysis);
        upsertFile(database, analysis);
        if (analysis.status == "ok") {
            upsertFileFeatures(fileFeaturesUpsert, analysis.candidate.path, analysis.scalars);
            writeAnalysisSource(database, analysis);
            if (options.force) {
                measuredAgain.resetAndClear();
                bindQText(measuredAgain, 1, analysis.candidate.path);
                execPrepared(measuredAgain);
            }
        } else {
            fileFeaturesDelete.resetAndClear();
            bindQText(fileFeaturesDelete, 1, analysis.candidate.path);
            execPrepared(fileFeaturesDelete);
        }
        ++scanned;
        ++uncommitted;
        commitIfNeeded(false);
    };
    // Every medium starts at the full worker pool: measured on the
    // reference NFS library, width 16 outruns width 2 by 2.2x in aggregate
    // even though each individual decode is 3.8x slower, so the gate acts
    // only as a brake against pathological collapse (see DecodeGate.h).
    // media_class stays in the terminal JSON for observability.
    const MediaProbe::Class mediaClass = pending.empty()
        ? MediaProbe::Class::Fast
        : MediaProbe::classify(toStdString(pending.front().path));
    DecodeGate gate(effective.jobs, 1, effective.jobs, limits.budgetBytes);
    std::unique_ptr<Staging> staging;
    if (stagingBytes > 0) {
        staging = std::make_unique<Staging>(stagingBytes, pending.size());
    }
    analyzePending(pending, effective.jobs, gate, limits, staging.get(), completion);
    const auto decodeAdaptationJson = [&]() {
        return Json{
            {"media_class", MediaProbe::name(mediaClass)},
            {"initial", gate.initialTarget()},
            {"final", gate.target()},
        };
    };
    const auto stagingJson = [&]() {
        return Json{
            {"budget_bytes", stagingBytes},
            {"fallback_extensions",
             stringListToJsonArray(staging ? staging->fallbacks.sorted() : std::vector<std::string>())},
        };
    };
    commitIfNeeded(true);
    commitTransaction(database);

    if (stopRequested()) {
        Json payload =
            scanJson(scanned, skipped, failed, currentGroupCount(database), currentFeatureCount(database),
                     static_cast<int>(staleFeatureCount(database)),
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - scanStarted).count(),
                     timingsJson(timings),
                     true,
                     effectivePowerName,
                     effective.jobs);
        payload["decode_adaptation"] = decodeAdaptationJson();
        payload["staging"] = stagingJson();
        payload["decode_budget"] = decodeBudgetJson(limits, gate.admissionStats(), oversized, nullptr);
        checkpointFeaturesWal(database, /*nonBlocking=*/true);
        return payload;
    }

    if (options.progress) {
        emitPhase("grouping");
    }
    const int groups = hadUngroupedOkRows
        ? regroupContent(database)
        : regroupContentIncrementally(database, affectedGroupIds);
    FeatureFillResult fill;
    const FeatureFillResult *fillPtr = nullptr;
    if (options.stage == Stage::All) {
        if (options.progress) {
            emitPhase("features");
        }
        fill = ensureFeatureRows(database, extracted, effective.jobs, limits, options.progress, options.verbose,
                                 scanStarted);
        fillPtr = &fill;
    }
    const double elapsedSecs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - scanStarted).count();
    if (options.stage == Stage::All && !fill.canceled) {
        writeLastScanSummary(database, scanned, skipped, failed, elapsedSecs, effectivePowerName);
    }
    Json payload =
        scanJson(scanned, skipped, failed, groups, currentFeatureCount(database),
                 static_cast<int>(staleFeatureCount(database)),
                 elapsedSecs,
                 timingsJson(timings),
                 fill.canceled,
                 effectivePowerName,
                 effective.jobs,
                 fillPtr);
    payload["decode_adaptation"] = decodeAdaptationJson();
    payload["staging"] = stagingJson();
    payload["decode_budget"] = decodeBudgetJson(limits, gate.admissionStats(), oversized, fillPtr);
    checkpointFeaturesWal(database, fill.canceled || stopRequested());
    return payload;
}

void emitTerminalResult(const Json &payload, bool json, bool progressJsonl)
{
    if (progressJsonl) {
        const Json event{
            {"protocol_version", 1},
            {"request_id", toStdString(g_progressRequestId)},
            {"event", "result"},
            {"result", payload},
        };
        writeLine(stdout, muzaiten::native::dumpJson(event));
    } else if (json) {
        emitJson(payload);
    } else {
        emitPlain(payload);
    }
}

int providerFailureCode(const FeatureProvider::Invocation &invocation)
{
    if (invocation.exitCode == 2 || invocation.exitCode == 3 || invocation.exitCode == 5
        || invocation.exitCode == 130) {
        return invocation.exitCode;
    }
    return 4;
}

// Embeddings of the active generation with no completed neighbor graph: a
// rebuild was interrupted, or a regroup removed part of the graph. One
// embedding has no neighbors, and a store without the table predates the mark.
bool neighborGraphMissing(const std::string &featuresPath)
{
    const SqliteDb database = openFeaturesDatabase(featuresPath);
    if (!database.hasTable("analysis_neighbor_graph")) return false;
    return countScalar(database,
        "SELECT COUNT(*) FROM semantic_generations g"
        " WHERE g.id = (SELECT id FROM semantic_generations WHERE active <> 0 ORDER BY id DESC LIMIT 1)"
        " AND (SELECT COUNT(*) FROM embeddings e WHERE e.generation_id = g.id) > 1"
        " AND NOT EXISTS (SELECT 1 FROM analysis_neighbor_graph n WHERE n.generation_id = g.id);") > 0;
}

int runRefresh(const RefreshOptions &options)
{
    g_progressJsonl = options.progress;
    g_progressRequestId = muzaiten::native::randomUuidV4();

    // The lock file lives beside the store, so its directory must exist before
    // the lock is taken; the store itself is created later, under the lock.
    const std::string featuresPathStd = toStdString(options.featuresPath);
    const std::string lockFile = FeatureStoreLock::lockPath(featuresPathStd);
    if (lockFile.empty() || !FeatureStoreLock::prepareDirectory(featuresPathStd)) {
        failWithCode(4, std::format("could not prepare the feature store at {}", options.featuresPath));
    }
    FeatureStoreLock::FileLock lock(lockFile);
    if (!lock.tryLock(0)) {
        failWithCode(5, std::format("feature store is busy: {}", toQString(lock.errorString())));
    }

    Json result = runNativeRefresh(options);
#ifdef MUZAITEN_FEATURES_TEST_CHECKPOINTS
    featuresTestCheckpoint("native-complete", 0);
#endif
    if (muzaiten::native::getBool(result, "canceled", false) || stopRequested()) {
        result["canceled"] = true;
        emitTerminalResult(result, options.json, options.progress);
        return 130;
    }

    const bool semanticEnabled = options.semantic.value_or(settingEnabled(readStateSetting(
        options.statePath, "analysis.semantic.enabled", "false")));
    const auto refreshProjection = [&] {
        if (stopRequested()) return;
        const std::string cacheDir = AppPaths::resolveProfile().cache;
        const std::string idxPath = muzaiten::projections::FeaturesProjection::defaultIndexPath(featuresPathStd, cacheDir);
        if (!idxPath.empty() && muzaiten::projections::isPathMmapSafe(idxPath)) {
            (void)muzaiten::projections::FeaturesProjection::build(featuresPathStd, idxPath, /*qualifiedMode=*/true);
        }
    };
    if (!semanticEnabled) {
        refreshProjection();
        result["semantic"] = Json{{"state", "disabled"}};
        emitTerminalResult(result, options.json, options.progress);
        return 0;
    }

    const std::string savedProvider = readStateSetting(
        options.statePath, "analysis.semantic.providerPath");
    const auto provider = FeatureProvider::discover(toStdString(options.providerPath), toStdString(savedProvider));
    if (stopRequested()) {
        result["canceled"] = true;
        emitTerminalResult(result, options.json, options.progress);
        return 130;
    }
    if (!provider) {
        failWithCode(3, "semantic analysis is enabled but muzaiten-features-clap was not found or failed its capability handshake");
    }
    const std::string device = readStateSetting(
        options.statePath, "analysis.semantic.device", "auto");
    Json scanParameters{
        {"features", featuresPathStd},
        {"device", toStdString(device)},
    };
    if (options.limit > 0) {
        scanParameters["limit"] = options.limit;
    }
    if (options.semanticDecodeWorkers.has_value()) {
        scanParameters["decode_workers"] = *options.semanticDecodeWorkers;
    }
    // Neither step has a total limit: how long one takes depends on the library
    // and the processor. A provider that stops reporting progress is ended.
    constexpr int kNoTotalLimit = 0;
    constexpr int kSemanticIdleTimeoutMs = 15 * 60 * 1000;
    const FeatureProvider::Invocation scan = FeatureProvider::invoke(
        provider->path,
        "scan",
        scanParameters,
        options.progress,
        stopRequested,
        kNoTotalLimit,
        kSemanticIdleTimeoutMs);
    const Json &scanResultJson = scan.result;
    if (providerFailureCode(scan) == 130 || stopRequested()) {
        result["canceled"] = true;
        Json semantic{
            {"state", "canceled"},
            {"provider_path", provider->path},
            {"provider_source", provider->source},
            {"capabilities", provider->capabilities},
        };
        if (scan.result.is_object() && !scan.result.empty()) {
            semantic["scan"] = scanResultJson;
        }
        result["semantic"] = std::move(semantic);
        checkpointFeaturesWalFile(options.featuresPath, /*nonBlocking=*/true);
        emitTerminalResult(result, options.json, options.progress);
        return 130;
    }
    if (scan.exitCode != 0) {
        failWithCode(providerFailureCode(scan),
                     std::format("CLAP provider scan failed ({}): {}", toQString(scan.errorCode), toQString(scan.errorMessage)));
    }

    Json semantic{
        {"state", "ready"},
        {"provider_path", provider->path},
        {"provider_source", provider->source},
        {"capabilities", provider->capabilities},
        {"scan", scanResultJson},
    };
    if (muzaiten::native::getInt64(scanResultJson, "embedded", 0) > 0 || neighborGraphMissing(options.featuresPath)) {
        const FeatureProvider::Invocation neighbor = FeatureProvider::invoke(
            provider->path,
            "neighbors",
            Json{{"features", featuresPathStd}},
            options.progress,
            stopRequested,
            kNoTotalLimit,
            kSemanticIdleTimeoutMs);
        if (providerFailureCode(neighbor) == 130 || stopRequested()) {
            result["canceled"] = true;
            semantic["state"] = "canceled";
            if (neighbor.result.is_object() && !neighbor.result.empty()) {
                semantic["neighbors"] = neighbor.result;
            }
            result["semantic"] = std::move(semantic);
            checkpointFeaturesWalFile(options.featuresPath, /*nonBlocking=*/true);
            emitTerminalResult(result, options.json, options.progress);
            return 130;
        }
        if (neighbor.exitCode != 0) {
            failWithCode(providerFailureCode(neighbor),
                         std::format("CLAP provider neighbor rebuild failed ({}): {}", toQString(neighbor.errorCode), toQString(neighbor.errorMessage)));
        }
        semantic["neighbors"] = neighbor.result;
    } else {
        semantic["neighbors"] = Json{{"state", "unchanged"}};
    }
    result["semantic"] = std::move(semantic);
    checkpointFeaturesWalFile(options.featuresPath);
    refreshProjection();
    if (stopRequested()) {
        result["canceled"] = true;
        emitTerminalResult(result, options.json, options.progress);
        return 130;
    }
    emitTerminalResult(result, options.json, options.progress);
    return 0;
}

// Why a store SQLite can read differs from what initSchema() produces for this
// build, judged through read-only queries; empty when it matches. A failing
// query throws instead: a read failure is never a schema verdict.
std::string unsupportedSchemaCause(const SqliteDb &database)
{
    auto list = prepareOrFail(database, "SELECT name FROM sqlite_master WHERE type = 'table';");
    std::unordered_set<std::string> tables;
    while (stepOrFail(list)) {
        tables.insert(colQString(list, 0));
    }
    if (!tables.contains("meta")) {
        return "lacks the meta table";
    }
    auto version = prepareOrFail(database, "SELECT value FROM meta WHERE key = 'schema_version';");
    if (!stepOrFail(version)) {
        return "records no schema version";
    }
    const std::string recorded = colQString(version, 0);
    int schemaVersion = 0;
    const bool numeric = parseIntStrict(recorded, schemaVersion);
    if (!numeric) {
        return std::format("records schema version \"{}\"", recorded);
    }
    if (schemaVersion != kSchemaVersion) {
        return std::format("has schema version {}, {} than this build's {}", std::to_string(schemaVersion), schemaVersion < kSchemaVersion ? "older" : "newer", std::to_string(kSchemaVersion));
    }
    for (const char *table : {"files", "content_groups",
                              "features", "file_features",
                              "semantic_generations", "embeddings",
                              "track_neighbors"}) {
        if (!tables.contains(table)) {
            return std::format("lacks the {} table", table);
        }
    }
    for (const char *legacy : {"embeddings_v4", "track_neighbors_v4"}) {
        if (tables.contains(legacy)) {
            return std::format("has an unfinished {} migration", legacy);
        }
    }
    if (!featuresTableHasCurrentShape(database)) {
        return "has an incompatible features table";
    }
    for (const char *table : {"embeddings", "track_neighbors"}) {
        if (!vecContains(tableColumns(database, table), "generation_id")) {
            return std::format("lacks {}.generation_id", table);
        }
    }
    return {};
}

[[noreturn]] void failUnreadableStore(const std::string &path, const std::string &cause)
{
    failWithCode(4, std::format("feature store unreadable: {}: {}", path, cause));
}

// Diagnostics read only a store with this build's schema, through a read-only
// connection: they write no schema or metadata, a WAL reader does not wait for
// an active writer, and read-only media work. Any other store is a data error
// (exit 4) naming its state; diagnostics never create, initialize or migrate
// one, so nothing here falls back to the writer's openFeaturesDatabase().
SqliteDb openCurrentStoreReadOnly(const std::string &path)
{
    const std::filesystem::path fsPath = qtFsPath(path);
    std::error_code ec;
    const auto st = std::filesystem::status(fsPath, ec);
    if (ec || !std::filesystem::exists(st)) {
        failWithCode(4, std::format("feature store absent: {} does not exist", path));
    }
    if (!std::filesystem::is_regular_file(st)) {
        failUnreadableStore(path, "not a file");
    }
    const std::string canonicalPath = canonicalPathOrAbsolute(path);
    const std::filesystem::path canonicalFs(canonicalPath);
    const std::filesystem::path canonicalParent = canonicalFs.parent_path();
    const std::string parentDir = canonicalParent.empty() ? std::string(".") : canonicalParent.string();
    // SQLite resolves symlinks to their canonical target and places WAL/SHM
    // sidecars beside that target, so writability and sidecar checks must use
    // the canonical path. When neither sidecar exists and the target directory
    // cannot be written, no writer can be active either, so the store is read
    // as immutable instead.
    std::error_code sidecarEc;
    const bool walExists = std::filesystem::exists(std::filesystem::path(canonicalPath + "-wal"), sidecarEc);
    sidecarEc.clear();
    const bool shmExists = std::filesystem::exists(std::filesystem::path(canonicalPath + "-shm"), sidecarEc);
    const bool immutable = (::access(parentDir.c_str(), W_OK) != 0) && !walExists && !shmExists;
    SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    std::filesystem::path targetPath(canonicalPath);
    if (immutable) {
        targetPath = std::filesystem::path(sqliteImmutableFileUri(canonicalPath));
        opts.openUri = true;
        opts.busyTimeoutMs = -1;
    } else {
        opts.busyTimeoutMs = 5000;
    }
    auto opened = SqliteDb::open(targetPath, opts);
    if (!opened) {
        failUnreadableStore(path, toQString(opened.error()));
    }
    SqliteDb database = std::move(*opened);
    if (auto res = database.exec("PRAGMA query_only=ON;"); !res) {
        failUnreadableStore(path, toQString(res.error()));
    }
    std::string unsupported;
    try {
        unsupported = unsupportedSchemaCause(database);
    } catch (const std::runtime_error &error) {
        failUnreadableStore(path, std::string(error.what()));
    }
    if (!unsupported.empty()) {
        failWithCode(4, std::format("feature store unsupported: {} {}", path, unsupported));
    }
    return database;
}

// The semantic provider's state. Without a feature-store path the provider
// reports only its capabilities, model, runtime and device.
Json semanticStatusJson(const StatusOptions &options)
{
    const bool enabled = settingEnabled(readStateSetting(
        options.statePath, "analysis.semantic.enabled", "false"));
    Json semantic{{"enabled", enabled}};
    const std::string savedProvider = readStateSetting(
        options.statePath, "analysis.semantic.providerPath");
    if (const auto provider = FeatureProvider::discover(toStdString(options.providerPath), toStdString(savedProvider))) {
        semantic["state"] = "provider-ready";
        semantic["provider_path"] = provider->path;
        semantic["provider_source"] = provider->source;
        Json parameters = Json::object();
        if (!options.semanticOnly) {
            parameters["features"] = toStdString(options.featuresPath);
        }
        const auto providerStatus = FeatureProvider::invoke(
            provider->path,
            "status",
            parameters,
            false,
            [] { return false; },
            kProviderStatusTimeoutMs);
        if (providerStatus.exitCode == 0) {
            const Json &statusObj = providerStatus.result;
            semantic["provider"] = statusObj;
            const Json *model = muzaiten::native::getObject(statusObj, "model");
            if (model == nullptr
                || !muzaiten::native::getBool(*model, "present", false)
                || !muzaiten::native::getBool(*model, "valid", false)) {
                semantic["state"] = "model-missing";
            } else if (!muzaiten::native::getBool(statusObj, "model_extra_installed", false)) {
                semantic["state"] = "provider-missing-component";
            }
        } else {
            semantic["state"] = "provider-error";
            semantic["error"] = providerStatus.errorMessage;
        }
    } else {
        semantic["state"] = "provider-missing";
    }
    return semantic;
}

int runStatus(const StatusOptions &options)
{
    Json payload = Json::object();
    if (!options.semanticOnly) {
        SqliteDb database = openCurrentStoreReadOnly(options.featuresPath);
        try {
            payload = statusJson(database);
        } catch (const std::runtime_error &error) {
            failUnreadableStore(options.featuresPath, std::string(error.what()));
        }
    }
    payload["semantic"] = semanticStatusJson(options);
    options.json ? emitJson(payload) : emitPlain(payload);
    return 0;
}

// Adds the indexes an existing store with this build's schema lacks, under the
// writer lock, and nothing else: no rows, metadata or other schema change, so a
// store last written before an index shipped gains it without an analysis run.
// It never creates, initializes or migrates a store; any other store is the
// same data error (exit 4) the diagnostics report.
int runIndexes(const IndexesOptions &options)
{
    const std::filesystem::path fsPath = qtFsPath(options.featuresPath);
    std::error_code ec;
    const auto st = std::filesystem::status(fsPath, ec);
    if (ec || !std::filesystem::exists(st)) {
        failWithCode(4, std::format("feature store absent: {} does not exist", options.featuresPath));
    }
    if (!std::filesystem::is_regular_file(st)) {
        failUnreadableStore(options.featuresPath, "not a file");
    }
    const std::string lockFile = FeatureStoreLock::lockPath(toStdString(options.featuresPath));
    if (lockFile.empty()) {
        failWithCode(4, std::format("could not resolve the feature store at {}", options.featuresPath));
    }
    FeatureStoreLock::FileLock lock(lockFile);
    if (!lock.tryLock(0)) {
        if (lock.error() == FeatureStoreLock::FileLock::Error::LockFailed) {
            failWithCode(5, "feature store is busy");
        }
        failWithCode(4, std::format("could not take the writer lock {}", toQString(lockFile)));
    }

    // createIfMissing = false opens the file only if it still exists: never a new, empty store.
    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    std::error_code absEc;
    const std::filesystem::path absPath = std::filesystem::absolute(fsPath, absEc);
    auto opened = SqliteDb::open((absEc || absPath.empty()) ? fsPath : absPath, opts);
    if (!opened) {
        failUnreadableStore(options.featuresPath, toQString(opened.error()));
    }
    SqliteDb &database = *opened;
    std::string unsupported;
    try {
        unsupported = unsupportedSchemaCause(database);
    } catch (const std::runtime_error &error) {
        failUnreadableStore(options.featuresPath, std::string(error.what()));
    }
    if (!unsupported.empty()) {
        failWithCode(4, std::format("feature store unsupported: {} {}", options.featuresPath, unsupported));
    }
    std::vector<std::string> created;
    if (!missingStoreIndexes(database).empty()) {
        SqlTransaction transaction(database, "index maintenance");
        created = createStoreIndexes(database);
        transaction.commit();
        checkpointFeaturesWal(database);
    } else {
        const std::string canonicalPath = canonicalPathOrAbsolute(options.featuresPath);
        const std::filesystem::path walPath(canonicalPath + "-wal");
        std::error_code walEc;
        if (std::filesystem::exists(walPath, walEc) && std::filesystem::file_size(walPath, walEc) > 0 && !walEc) {
            checkpointFeaturesWal(database);
        }
    }

    if (options.json) {
        emitJson(Json{{"created", stringListToJsonArray(created)}});
    } else {
        const std::string line = created.empty()
            ? "indexes up to date"
            : std::format("created: {}", joinStrings(created, ", "));
        writeLine(stdout, toStdString(line));
    }
    return 0;
}

IndexesOptions parseIndexes(std::vector<std::string> arguments)
{
    IndexesOptions options;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string word = arguments.at(index);
        if (word == "--features") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "indexes --features needs a path");
            }
            options.featuresPath = arguments.at(++index);
        } else if (word == "--json") {
            options.json = true;
        } else {
            failWithCode(2, std::format("unknown indexes option \"{}\"", word));
        }
    }
    // The store must already exist, so resolving the default creates no directory.
    const auto generation = StoreGeneration::process({toStdString(options.featuresPath)});
    if (options.featuresPath.empty()) {
        options.featuresPath = generation.features(false);
    }
    generation.checkFeaturesFile(toStdString(options.featuresPath));
    return options;
}

ProviderOptions parseProviderOptions(std::vector<std::string> arguments, bool queryCommand)
{
    ProviderOptions options;
    std::string statePath;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string word = arguments.at(index);
        if (queryCommand && word.starts_with("--text=") && options.text.empty()) {
            // The search text as typed, which can itself look like an option.
            options.text = word.substr(std::string_view("--text=").size());
        } else if (word == "--features" || word == "--state"
            || word == "--provider" || word == "--device"
            || word == "--components") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, std::format("{} needs a value", word));
            }
            const std::string value = arguments.at(++index);
            if (word == "--features") {
                options.featuresPath = value;
            } else if (word == "--state") {
                statePath = value;
            } else if (word == "--provider") {
                options.providerPath = value;
            } else if (word == "--components") {
                if (value != "full" && value != "audio") {
                    failWithCode(2, "--components must be full or audio");
                }
                options.components = value;
            } else {
                if (value != "auto" && value != "cuda"
                    && value != "cpu") {
                    failWithCode(2, "--device must be auto, cuda, or cpu");
                }
                options.device = value;
            }
        } else if (word == "--json") {
            options.json = true;
        } else if (word == "--progress=jsonl") {
            options.progress = true;
        } else if (word == "--force") {
            options.force = true;
        } else if (queryCommand && !word.starts_with("--") && options.text.empty()) {
            options.text = word;
        } else {
            failWithCode(2, std::format("unknown option \"{}\"", word));
        }
    }
    if (options.json && options.progress) {
        failWithCode(2, "accepts only one of --json and --progress=jsonl");
    }
    if (queryCommand && muzaiten::native::trimUnicode(options.text).empty()) {
        failWithCode(2, "query needs non-empty text");
    }
    const auto generation = StoreGeneration::process({toStdString(options.featuresPath), toStdString(statePath)});
    if (options.featuresPath.empty()) options.featuresPath = generation.features(false);
    options.statePath = statePath.empty() ? generation.settings() : generation.inputFile(toStdString(statePath));
    generation.checkFeaturesFile(toStdString(options.featuresPath), {options.statePath.path()});
    return options;
}

FeatureProvider::Resolved requireProvider(const ProviderOptions &options)
{
    const std::string saved = readStateSetting(
        options.statePath, "analysis.semantic.providerPath");
    const auto provider = FeatureProvider::discover(toStdString(options.providerPath), toStdString(saved));
    if (!provider) {
        failWithCode(3, "muzaiten-features-clap was not found or failed its capability handshake");
    }
    return *provider;
}

int runProviderOperation(const ProviderOptions &options,
                         const std::string &operation,
                         const Json &parameters,
                         bool lockStore)
{
    g_stopRequested.store(false, std::memory_order_relaxed);
    std::signal(SIGTERM, requestStop);
    std::signal(SIGINT, requestStop);
    g_progressJsonl = options.progress;
    g_progressRequestId = muzaiten::native::randomUuidV4();
    std::optional<FeatureStoreLock::FileLock> lock;
    if (lockStore) {
        const std::string featuresPathStd = toStdString(options.featuresPath);
        const std::string lockFile = FeatureStoreLock::lockPath(featuresPathStd);
        if (lockFile.empty() || !FeatureStoreLock::prepareDirectory(featuresPathStd)) {
            failWithCode(4, std::format("could not prepare the feature store at {}", options.featuresPath));
        }
        lock.emplace(lockFile);
        if (!lock->tryLock(0)) {
            failWithCode(5, "feature store is busy");
        }
    }
    // Interactive queries skip the capabilities handshake: it doubles the
    // provider process count for an operation whose result is provenance-
    // checked downstream anyway. When the trusted candidate fails, fall back
    // to full discovery once in case a later candidate is the working one.
    const bool fastResolve = operation == "query";
    const std::string opStd = toStdString(operation);
    const int timeoutMs = fastResolve ? kProcessTimeoutMs : 0;
    FeatureProvider::Resolved provider;
    FeatureProvider::Invocation invocation;
    if (fastResolve) {
        const auto trusted = FeatureProvider::resolveTrusted(
            toStdString(options.providerPath),
            toStdString(readStateSetting(options.statePath, "analysis.semantic.providerPath")));
        if (trusted) {
            provider = *trusted;
            invocation = FeatureProvider::invoke(
                provider.path, opStd, parameters, options.progress, stopRequested, timeoutMs);
        }
        if (!trusted || invocation.exitCode != 0) {
            const std::string trustedPath = trusted ? trusted->path : std::string();
            const FeatureProvider::Resolved discovered = requireProvider(options);
            const std::string discoveredCanon = canonicalPathOrAbsolute(toQString(discovered.path));
            const std::string trustedCanon = trustedPath.empty() ? std::string{} : canonicalPathOrAbsolute(toQString(trustedPath));
            if (discoveredCanon != trustedCanon) {
                provider = discovered;
                invocation = FeatureProvider::invoke(
                    provider.path, opStd, parameters, options.progress, stopRequested, timeoutMs);
            }
        }
    } else {
        provider = requireProvider(options);
        invocation = FeatureProvider::invoke(
            provider.path, opStd, parameters, options.progress, stopRequested, timeoutMs);
    }
    if (invocation.exitCode != 0) {
        failWithCode(providerFailureCode(invocation),
                     std::format("provider {} failed ({}): {}", operation, toQString(invocation.errorCode), toQString(invocation.errorMessage)));
    }
    Json result = invocation.result.is_object() ? invocation.result : Json::object();
    result["provider_path"] = provider.path;
    result["provider_source"] = provider.source;
    emitTerminalResult(result, options.json, options.progress);
    return 0;
}

int runModelDownload(const ProviderOptions &options)
{
    // "audio" skips the ~500 MB text tower: radio and the analysis scan only
    // need the audio graph; free-text semantic queries need the full bundle.
    return runProviderOperation(options, "model-download",
                                Json{{"components", toStdString(options.components)}}, false);
}

int runQuery(const ProviderOptions &options)
{
    return runProviderOperation(
        options,
        "query",
        Json{{"text", toStdString(options.text)}, {"device", toStdString(options.device)}},
        false);
}

int runNeighbors(const ProviderOptions &options)
{
    if (!options.force) {
        failWithCode(2, "neighbors requires --force");
    }
    return runProviderOperation(
        options,
        "neighbors",
        Json{{"features", toStdString(options.featuresPath)}},
        true);
}

void printUsage()
{
    std::fputs(
        "Usage: muzaiten features <refresh|status|doctor|indexes|pack|model download|query|neighbors> [options]\n"
        "       muzaiten features --version\n"
        "\n"
        "refresh [--library PATH] [--features PATH] [--state PATH] [--semantic|--no-semantic] [--provider PATH]\n"
        "        [--stage identity|features|all] [--force]\n"
        "        [--limit N] [--jobs N] [--staging-bytes N] [--semantic-decode-workers N] [--power background|balanced|turbo]\n"
        "        [--decode-budget N] [--decode-ceiling N]\n"
        "        [--json|--progress=jsonl] [--verbose]\n"
        "status [--features PATH] [--state PATH] [--provider PATH] [--json]\n"
        "status --semantic-only [--state PATH] [--provider PATH] [--json]\n"
        "doctor [--features PATH] [--state PATH] [--provider PATH] [--json]\n"
        "indexes [--features PATH] [--json]\n"
        "pack export|import FILE [--features PATH] [--dry-run] [--replace] [--json]\n"
        "  Local scalar features only. Taste/history absent; content hashes identify recordings.\n"
        "model download [--components full|audio] [--state PATH] [--provider PATH] [--json|--progress=jsonl]\n"
        "query TEXT [--state PATH] [--provider PATH] [--device auto|cuda|cpu] [--json]\n"
        "query --text=TEXT [options] (for a text that starts with --)\n"
        "neighbors --force [--features PATH] [--state PATH] [--provider PATH] [--json|--progress=jsonl]\n",
        stderr);
}

Stage parseStage(const std::string &value)
{
    if (value == "identity") {
        return Stage::Identity;
    }
    if (value == "features") {
        return Stage::Features;
    }
    if (value == "all") {
        return Stage::All;
    }
    failWithCode(2, "--stage must be identity, features, or all");
}

Power parsePower(const std::string &value)
{
    if (value == "background") {
        return Power::Background;
    }
    if (value == "balanced") {
        return Power::Balanced;
    }
    if (value == "turbo") {
        return Power::Turbo;
    }
    failWithCode(2, "--power must be background, balanced, or turbo");
}

RefreshOptions parseRefresh(std::vector<std::string> arguments)
{
    RefreshOptions options;
    std::string libraryPath, statePath;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string word = arguments.at(index);
        if (word == "--library") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --library needs a path");
            }
            libraryPath = arguments.at(++index);
        } else if (word == "--features") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --features needs a path");
            }
            options.featuresPath = arguments.at(++index);
        } else if (word == "--state") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --state needs a path");
            }
            statePath = arguments.at(++index);
        } else if (word == "--provider") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --provider needs a path");
            }
            options.providerPath = arguments.at(++index);
        } else if (word == "--limit") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --limit needs a positive integer");
            }
            const bool ok = parseIntStrict(arguments.at(++index), options.limit);
            if (!ok || options.limit <= 0) {
                failWithCode(2, "refresh --limit needs a positive integer");
            }
        } else if (word == "--jobs") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --jobs needs a positive integer");
            }
            const bool ok = parseIntStrict(arguments.at(++index), options.jobs);
            if (!ok || options.jobs <= 0) {
                failWithCode(2, "refresh --jobs needs a positive integer");
            }
        } else if (word == "--staging-bytes") {
            const std::string message = 
                "refresh --staging-bytes needs a byte count such as 256M (0 disables staging)";
            if (index + 1 >= arguments.size()) {
                failWithCode(2, message);
            }
            const std::optional<std::int64_t> bytes = parseByteSize(arguments.at(++index));
            if (!bytes) {
                failWithCode(2, message);
            }
            options.stagingBytes = *bytes;
        } else if (word == "--decode-budget") {
            const std::string message = 
                "refresh --decode-budget needs a byte count such as 2G (0 disables the budget)";
            if (index + 1 >= arguments.size()) {
                failWithCode(2, message);
            }
            const std::optional<std::int64_t> bytes = parseByteSize(arguments.at(++index));
            if (!bytes) {
                failWithCode(2, message);
            }
            options.decodeBudgetBytes = *bytes;
        } else if (word == "--decode-ceiling") {
            const std::string message = "refresh --decode-ceiling needs a positive byte count such as 2G";
            if (index + 1 >= arguments.size()) {
                failWithCode(2, message);
            }
            const std::optional<std::int64_t> bytes = parseByteSize(arguments.at(++index));
            if (!bytes || *bytes <= 0) {
                failWithCode(2, message);
            }
            options.decodeCeilingBytes = *bytes;
        } else if (word == "--semantic-decode-workers") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --semantic-decode-workers needs a positive integer");
            }
            int workers = 0;
            const bool ok = parseIntStrict(arguments.at(++index), workers);
            if (!ok || workers <= 0) {
                failWithCode(2, "refresh --semantic-decode-workers needs a positive integer");
            }
            options.semanticDecodeWorkers = workers;
        } else if (word == "--stage") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --stage needs a value");
            }
            options.stage = parseStage(arguments.at(++index));
        } else if (word == "--power") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "refresh --power needs a value");
            }
            options.power = parsePower(arguments.at(++index));
        } else if (word == "--json") {
            options.json = true;
        } else if (word == "--progress=jsonl") {
            options.progress = true;
        } else if (word == "--semantic") {
            options.semantic = true;
        } else if (word == "--no-semantic") {
            options.semantic = false;
        } else if (word == "--verbose") {
            options.verbose = true;
        } else if (word == "--force") {
            options.force = true;
        } else {
            failWithCode(2, std::format("unknown refresh option \"{}\"", word));
        }
    }
    if (options.json && options.progress) {
        failWithCode(2, "refresh accepts only one of --json and --progress=jsonl");
    }
    if (options.force && options.stage == Stage::Features) {
        failWithCode(2, "refresh --force measures songs again, which --stage features never does");
    }
    const auto generation = StoreGeneration::process(
        {toStdString(options.featuresPath), toStdString(libraryPath), toStdString(statePath)});
    if (options.featuresPath.empty()) options.featuresPath = generation.features();
    options.libraryPath = libraryPath.empty() ? generation.library() : generation.inputFile(toStdString(libraryPath));
    // An isolated profile can still name another library file to analyze.
    if (options.libraryPath.path() == generation.library(false).path()) options.corePath = generation.selectedCore();
    options.statePath = statePath.empty() ? generation.settings() : generation.inputFile(toStdString(statePath));
    generation.checkFeaturesFile(toStdString(options.featuresPath), {options.libraryPath.path(), options.statePath.path()});
    return options;
}

StatusOptions parseStatus(std::vector<std::string> arguments, bool semanticOnlyAllowed)
{
    StatusOptions options;
    std::string statePath;
    bool featuresGiven = false;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string word = arguments.at(index);
        if (word == "--features") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "status --features needs a path");
            }
            options.featuresPath = arguments.at(++index);
            featuresGiven = true;
        } else if (word == "--json") {
            options.json = true;
        } else if (word == "--semantic-only" && semanticOnlyAllowed) {
            options.semanticOnly = true;
        } else if (word == "--state") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "status --state needs a path");
            }
            statePath = arguments.at(++index);
        } else if (word == "--provider") {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, "status --provider needs a path");
            }
            options.providerPath = arguments.at(++index);
        } else {
            failWithCode(2, std::format("unknown status option \"{}\"", word));
        }
    }
    if (options.semanticOnly && featuresGiven) {
        failWithCode(2, "status --semantic-only does not read a feature store; omit --features");
    }
    // Diagnostics only read, so resolving their defaults creates no directory.
    const auto generation = StoreGeneration::process(
        {toStdString(options.featuresPath), toStdString(statePath)});
    if (options.featuresPath.empty() && !options.semanticOnly) {
        options.featuresPath = generation.features(false);
    }
    options.statePath = statePath.empty() ? generation.settings(false) : generation.inputFile(toStdString(statePath));
    return options;
}

} // namespace

int runFeatures(int argc, char **argv)
{
    muzaiten::AllocatorTuning::configureProcess();
    std::vector<std::string> arguments;
    arguments.reserve(std::max(0, argc - 1));
    for (int i = 1; i < argc; ++i) {
        arguments.emplace_back(argv[i]);
    }
    // Answered from the compiled-in build identity before any store, state or
    // provider path is resolved.
    if (arguments.size() == 1 && arguments.front() == "--version") {
        std::printf("muzaiten features %s\n", muzaiten::buildVersion);
        return 0;
    }
    if (arguments.empty()) {
        printUsage();
        return 2;
    }

    const auto end = std::ranges::find(arguments, std::string("--"));
    if (std::any_of(arguments.begin(), end, [](const auto &word) { return word == "--help" || word == "-h"; })) {
        printUsage();
        return 0;
    }

    const std::string command = takeFirst(arguments);
    try {
        if (command == "refresh") {
            return runRefresh(parseRefresh(arguments));
        }
        if (command == "pack") {
            FeaturesPack::run(arguments);
            return 0;
        }
        if (command == "status") {
            return runStatus(parseStatus(arguments, true));
        }
        if (command == "doctor") {
            return runStatus(parseStatus(arguments, false));
        }
        if (command == "indexes") {
            return runIndexes(parseIndexes(arguments));
        }
        if (command == "model") {
            if (arguments.empty() || takeFirst(arguments) != "download") {
                failWithCode(2, "model requires the download subcommand");
            }
            return runModelDownload(parseProviderOptions(arguments, false));
        }
        if (command == "query") {
            return runQuery(parseProviderOptions(arguments, true));
        }
        if (command == "neighbors") {
            return runNeighbors(parseProviderOptions(arguments, false));
        }
        failWithCode(2, std::format("unknown command \"{}\"", command));
    } catch (const FeaturesPack::Error &error) {
        std::fprintf(stderr, "muzaiten features: %s\n", error.what());
        return error.code();
    } catch (const CommandError &error) {
        std::fprintf(stderr, "muzaiten features: %s\n", error.what());
        return error.code();
    } catch (const StoreGeneration::Refusal &error) {
        const std::string suffix = error.path.empty() ? std::string() : std::format(" ({})", error.path);
        std::fprintf(stderr, "muzaiten features: %s%s\n", error.what(), (suffix).c_str());
        return 2;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "muzaiten features: %s\n", error.what());
        return 4;
    }
}
