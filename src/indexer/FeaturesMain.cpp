#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "core/AllocatorTuning.h"
#include "db/SqlUtil.h"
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
#include "projections/FeaturesProjection.h"
#include "fs/MediaProbe.h"
#include "indexer/DecodeGate.h"
#include "indexer/Dsp.h"
#include "indexer/FeaturesPack.h"
#include "indexer/PcmBuffer.h"
#include "indexer/StagingBuffer.h"
#include "core/Version.h"

#include "native/BinaryStream.h"
#include "native/ScopeGuard.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>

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

#include <chromaprint.h>
#include <fcntl.h>
#include <sys/stat.h>

#ifdef Q_OS_LINUX
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {

constexpr int kSchemaVersion = 5;
constexpr int kProcessTimeoutMs = 10 * 60 * 1000;
// Reader threads that stage compressed bytes ahead of the decode slots. A few
// concurrent sequential reads saturate a network link; the byte budget, not
// this count, bounds how far they run ahead.
constexpr std::size_t kStagingReaders = 4;
// Decoded bytes the admitted tracks of one analysis pool may reserve
// together (canonical PCM plus the analysis buffers that scale with it). A
// four-minute track reserves about 36 MB and an hour-long one about 470 MB,
// so ordinary music is never held back below about 28 workers while hour-long
// tracks run two at a time.
constexpr qint64 kDefaultDecodeBudgetBytes = qint64{1} << 30;
// Canonical PCM one track may decode before it is reported oversized: about
// 6.8 hours of audio at 22,050 Hz mono f32, over twice a three-hour track.
constexpr qint64 kDefaultDecodeCeilingBytes = qint64{2} << 30;
// Decoded PCM a running decode reserves beyond its estimate at a time.
constexpr qint64 kDecodeGrowthBytes = qint64{8} << 20;
// Chromaprint reads at most this much of each track.
constexpr int kFingerprintSeconds = 120;
constexpr int kProviderStatusTimeoutMs = 30'000;
constexpr double kChromaprintBerThreshold = 0.15;
constexpr int kChromaprintOffsetFrames = 3;
constexpr qint64 kDurationBucketMs = 2'000;
constexpr const char *kExtractor = "muzaiten-dsp";
constexpr const char *kSemanticModel = "laion-clap-music-audioset";
constexpr const char *kSemanticCheckpoint = "music_audioset_epoch_15_esc_90.14.pt";
constexpr const char *kSemanticCheckpointSha256 = "fae3e9c087f2909c28a09dc31c8dfcdacbc42ba44c70e972b58c1bd1caf6dedd";
constexpr const char *kSemanticFeatureRevision = "clap-htsat-base-audio-window-v1";
std::atomic_bool g_stopRequested = false;
bool g_progressJsonl = false;
QString g_progressRequestId;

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
    QString featuresPath;
    StoreFile statePath;
    QString providerPath;
    Stage stage = Stage::All;
    Power power = Power::Unspecified;
    int limit = -1;
    int jobs = 0;
    std::optional<int> semanticDecodeWorkers;
    // Byte budget for staging compressed files ahead of decode; 0 disables
    // staging. Unset means the state setting decides.
    std::optional<qint64> stagingBytes;
    // Decoded-memory budget (0 disables it) and per-track PCM ceiling. Unset
    // means the state setting, then the built-in default, decides.
    std::optional<qint64> decodeBudgetBytes;
    std::optional<qint64> decodeCeilingBytes;
    bool json = false;
    bool progress = false;
    bool verbose = false;
    std::optional<bool> semantic;
};

struct EffectivePower {
    Power power = Power::Turbo;
    int jobs = 1;
};

struct StatusOptions {
    QString featuresPath;
    StoreFile statePath;
    QString providerPath;
    bool json = false;
    // Only the provider: no feature-store path is resolved or opened.
    bool semanticOnly = false;
};

struct IndexesOptions {
    QString featuresPath;
    bool json = false;
};

struct ProviderOptions {
    QString featuresPath;
    StoreFile statePath;
    QString providerPath;
    QString device = QStringLiteral("auto");
    QString components = QStringLiteral("full");
    QString text;
    bool json = false;
    bool progress = false;
    bool force = false;
};

struct Candidate {
    QString path;
    qint64 mtime = 0;
    qint64 size = 0;
    // Group membership before this path was selected for re-analysis. The
    // file upsert clears content_group_id; retaining the old id in memory
    // lets the normal scan recompute only the component whose changed member
    // may have split or merged. -1 means a genuinely new/previously
    // ungrouped path.
    qint64 previousGroupId = -1;
    // The library's tag duration, 0 when unknown. Only sizes the decode
    // buffer up front; identity and features come from the decode itself.
    qint64 durationMs = 0;
};

struct DecodedAudio {
    PcmBuffer pcm;
    // Hex SHA-256 of ffmpeg's raw f32le output; empty when not requested.
    QString decodeHash;
    qint64 durationMs = 0;
    // Time spent hashing, a part of the decode's wall time.
    qint64 hashMs = 0;

    std::span<const float> samples() const { return pcm.samples(); }
};

struct StageTimings {
    // Time the decode slot waited for the file's staged bytes; 0 when the
    // file is read from its path.
    qint64 stageWaitMs = 0;
    qint64 decodeMs = 0;
    qint64 hashMs = 0;
    qint64 dspMs = 0;
    qint64 fpMs = 0;
};

struct TimingAccumulator {
    std::vector<qint64> stageWait;
    std::vector<qint64> decode;
    std::vector<qint64> hash;
    std::vector<qint64> dsp;
    std::vector<qint64> fp;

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
    QString sourceVersion, sourceKey;
    Candidate candidate;
    qint64 durationMs = -1;
    QString decodeHash;
    QByteArray chromaprint;
    std::optional<Dsp::ScalarFeatures> scalars;
    QString status = QStringLiteral("decode_failed");
    StageTimings timings;
    // Where ffmpeg read the file from: "path", "pipe" (staged bytes), or
    // "fallback" (staged bytes failed, path succeeded).
    QString decodeInput = QStringLiteral("path");
    // A stop interrupted the analysis; nothing of it is written.
    bool canceled = false;
};

struct GroupRow {
    QString path;
    qint64 durationMs = 0;
    QString decodeHash;
    std::vector<qint32> chromaprint;
    qint64 oldGroupId = -1; // pre-regroup content_group_id; -1 = none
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

std::string toStdString(const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

qint64 currentEpochSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

Json qJsonToNative(const QJsonObject &obj)
{
    if (obj.isEmpty()) {
        return Json::object();
    }
    const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    auto parsed = muzaiten::native::parseJson(
        std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
    return (parsed && parsed->is_object()) ? std::move(*parsed) : Json::object();
}

QJsonObject nativeToQJson(const Json &obj)
{
    if (!obj.is_object() || obj.empty()) {
        return {};
    }
    const std::string dumped = muzaiten::native::dumpJson(obj);
    return QJsonDocument::fromJson(QByteArray(dumped.data(), static_cast<qsizetype>(dumped.size()))).object();
}

Json stringListToJsonArray(const QStringList &list)
{
    Json arr = Json::array();
    for (const QString &item : list) {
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

std::string canonicalPathOrAbsolute(const QString &path)
{
    const std::filesystem::path fsPath = SqlUtil::fsPath(path);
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

QString readStateSetting(const StoreFile &state, const QString &key, const QString &fallback = {})
{
    const QString &statePath = state.path();
    std::error_code ec;
    if (!std::filesystem::exists(SqlUtil::fsPath(statePath), ec)) {
        return fallback;
    }
    SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(SqlUtil::fsPath(statePath), opts);
    if (!opened) {
        return fallback;
    }
    auto stmt = opened->prepare("SELECT value FROM settings WHERE key = ?;");
    if (!stmt) {
        return fallback;
    }
    SqlUtil::bindText(*stmt, 1, key);
    auto row = stmt->step();
    return row && *row ? SqlUtil::columnString(*stmt, 0) : fallback;
}

bool settingEnabled(const QString &value)
{
    const QString normalized = value.trimmed().toLower();
    return normalized == QLatin1String("1") || normalized == QLatin1String("true")
        || normalized == QLatin1String("yes") || normalized == QLatin1String("on");
}

[[noreturn]] void fail(const QString &message)
{
    throw std::runtime_error(message.toStdString());
}

class CommandError final : public std::runtime_error {
public:
    CommandError(int code, const QString &message)
        : std::runtime_error(message.toStdString())
        , m_code(code)
    {
    }

    int code() const { return m_code; }

private:
    int m_code;
};

[[noreturn]] void failWithCode(int code, const QString &message)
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

QString powerName(Power power)
{
    switch (power) {
    case Power::Background:
        return QStringLiteral("background");
    case Power::Balanced:
        return QStringLiteral("balanced");
    case Power::Turbo:
    case Power::Unspecified:
        return QStringLiteral("turbo");
    }
    return QStringLiteral("turbo");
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
#ifdef Q_OS_LINUX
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
    Q_UNUSED(power);
#endif
}

qint64 elapsedMs(std::chrono::steady_clock::time_point started)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - started)
        .count();
}

void execSql(SqliteDb &database, const QString &sql)
{
    if (auto res = database.exec(SqlUtil::toUtf8(sql)); !res) {
        fail(SqlUtil::fromUtf8(res.error()) + QStringLiteral(": ") + sql);
    }
}

void execSql(SqliteDb &database, std::string_view sql)
{
    if (auto res = database.exec(sql); !res) {
        fail(SqlUtil::fromUtf8(res.error()) + QStringLiteral(": ") + SqlUtil::fromUtf8(sql));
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
        fail(SqlUtil::fromUtf8(stmt.error()) + QStringLiteral(": ") + SqlUtil::fromUtf8(sql));
    }
    return std::move(*stmt);
}

SqliteStmt prepareOrFail(const SqliteDb &database, const char *sql)
{
    return prepareOrFail(database, std::string_view(sql ? sql : ""));
}

SqliteStmt prepareOrFail(const SqliteDb &database, const QString &sql)
{
    return prepareOrFail(database, SqlUtil::toUtf8(sql));
}

void execPrepared(SqliteStmt &stmt)
{
    if (auto res = stmt.exec(); !res) {
        fail(SqlUtil::fromUtf8(res.error()));
    }
}

bool stepOrFail(SqliteStmt &stmt)
{
    auto res = stmt.step();
    if (!res) {
        fail(SqlUtil::fromUtf8(res.error()));
    }
    return *res;
}

class SqlTransaction final {
public:
    explicit SqlTransaction(SqliteDb &database, const QString &context)
        : m_database(database)
        , m_context(context)
    {
        if (auto res = m_database.exec("BEGIN;"); !res) {
            fail(QStringLiteral("starting %1: %2").arg(m_context, SqlUtil::fromUtf8(res.error())));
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
            fail(QStringLiteral("committing %1: %2").arg(m_context, SqlUtil::fromUtf8(res.error())));
        }
        m_committed = true;
    }

private:
    SqliteDb &m_database;
    QString m_context;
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

void bindScalarRow(SqliteStmt &stmt, qint64 groupId, const std::optional<Dsp::ScalarFeatures> &features)
{
    stmt.resetAndClear();
    stmt.bind(1, groupId);
    bindScalarFieldsAfterKey(stmt, features);
}

void bindScalarRow(SqliteStmt &stmt, const QString &path, const std::optional<Dsp::ScalarFeatures> &features)
{
    stmt.resetAndClear();
    SqlUtil::bindText(stmt, 1, path);
    bindScalarFieldsAfterKey(stmt, features);
}

SqliteDb openFeaturesDatabase(const QString &path)
{
    const std::filesystem::path fsPath = SqlUtil::fsPath(path);
    const std::filesystem::path parentDir = fsPath.parent_path();
    if (!parentDir.empty() && !muzaiten::native::ensureDir(parentDir)) {
        fail(QStringLiteral("could not create %1").arg(toQString(parentDir.string())));
    }

    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = true;
    opts.foreignKeys = false;
    opts.synchronousNormal = true;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(SqlUtil::fsPath(path), opts);
    if (!opened) {
        fail(QStringLiteral("opening %1: %2").arg(path, SqlUtil::fromUtf8(opened.error())));
    }
    return std::move(*opened);
}

QStringList tableColumns(const SqliteDb &database, const QString &table)
{
    auto query = prepareOrFail(database, QStringLiteral("PRAGMA table_info(%1)").arg(table));
    QStringList columns;
    while (stepOrFail(query)) {
        columns.push_back(SqlUtil::columnString(query, 1));
    }
    return columns;
}

bool featuresTableHasCurrentShape(const SqliteDb &database)
{
    const QStringList columns = tableColumns(database, QStringLiteral("features"));
    const QStringList expected{
        QStringLiteral("content_group_id"),
        QStringLiteral("tempo_bpm"),
        QStringLiteral("loudness_lufs"),
        QStringLiteral("loudness_std_db"),
        QStringLiteral("spectral_centroid_mean_hz"),
        QStringLiteral("spectral_centroid_std_hz"),
        QStringLiteral("spectral_flatness_mean"),
        QStringLiteral("zero_crossing_rate"),
        QStringLiteral("onset_rate_hz"),
        QStringLiteral("energy"),
        QStringLiteral("extractor"),
        QStringLiteral("version"),
    };
    return columns == expected;
}

void initSemanticSchema(SqliteDb &database)
{
    SqlTransaction transaction(database, QStringLiteral("semantic schema migration"));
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
        && !tableColumns(database, QStringLiteral("embeddings")).contains(QStringLiteral("generation_id"));
    const bool legacyNeighbors = database.hasTable("track_neighbors")
        && !tableColumns(database, QStringLiteral("track_neighbors")).contains(QStringLiteral("generation_id"));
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
            fail(QStringLiteral("embeddings_v4 summary returned no row"));
        }
        dimension = provenance.columnInt(3);
        rowCount = provenance.columnInt(4);
        known = provenance.columnInt(0) == 1
            && SqlUtil::columnString(provenance, 1) == QLatin1String(kSemanticModel)
            && SqlUtil::columnString(provenance, 2) == QLatin1String(kSemanticCheckpoint)
            && dimension == 512;
    }
    if (rowCount > 0) {
        const QString model = known ? QLatin1String(kSemanticModel) : QStringLiteral("legacy-unknown");
        const QString checkpoint = known ? QLatin1String(kSemanticCheckpointSha256) : QStringLiteral("unknown");
        const QString revision = known ? QLatin1String(kSemanticFeatureRevision) : QStringLiteral("unknown");
        qint64 generationId = -1;
        {
            auto existing = prepareOrFail(
                database,
                "SELECT id FROM semantic_generations WHERE capability = 'clap' AND model = ?"
                " AND checkpoint_sha256 = ? AND feature_revision = ? AND vector_dim = ?;");
            SqlUtil::bindText(existing, 1, model);
            SqlUtil::bindText(existing, 2, checkpoint);
            SqlUtil::bindText(existing, 3, revision);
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
            const qint64 now = currentEpochSeconds();
            SqlUtil::bindText(generation, 1, model);
            SqlUtil::bindText(generation, 2, checkpoint);
            SqlUtil::bindText(generation, 3, revision);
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

        execSql(database, QStringLiteral("UPDATE semantic_generations SET active = CASE WHEN id = %1 THEN %2 ELSE 0 END")
                              .arg(generationId)
                              .arg(known ? 1 : 0));
        const auto countRows = [&](const QString &sql) {
            auto query = prepareOrFail(database, sql);
            if (!stepOrFail(query)) {
                fail(QStringLiteral("count query returned no row"));
            }
            return query.columnInt64(0);
        };
        if (countRows(QStringLiteral("SELECT COUNT(*) FROM embeddings WHERE generation_id = %1").arg(generationId))
            != rowCount) {
            execSql(database, QStringLiteral("DELETE FROM track_neighbors WHERE generation_id = %1").arg(generationId));
            execSql(database, QStringLiteral("DELETE FROM embeddings WHERE generation_id = %1").arg(generationId));
            execSql(database, QStringLiteral(
                                  "INSERT INTO embeddings(content_group_id, generation_id, dim, vector)"
                                  " SELECT content_group_id, %1, dim, vector FROM embeddings_v4")
                                  .arg(generationId));
        }
        if (known && hasLegacyNeighbors) {
            const qint64 legacyNeighborCount = countRows(QStringLiteral("SELECT COUNT(*) FROM track_neighbors_v4"));
            if (countRows(QStringLiteral("SELECT COUNT(*) FROM track_neighbors WHERE generation_id = %1")
                              .arg(generationId)) != legacyNeighborCount) {
                execSql(database, QStringLiteral("DELETE FROM track_neighbors WHERE generation_id = %1")
                                      .arg(generationId));
                execSql(database, QStringLiteral(
                                      "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine,"
                                      " generation_id, algorithm_revision, top_k)"
                                      " SELECT content_group_id, neighbor_group_id, rank, cosine, %1,"
                                      " 'cosine-blockwise-v1',"
                                      " (SELECT COALESCE(MAX(rank), 0) FROM track_neighbors_v4)"
                                      " FROM track_neighbors_v4")
                                      .arg(generationId));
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
QStringList missingStoreIndexes(const SqliteDb &database)
{
    auto list = prepareOrFail(database, "SELECT name FROM sqlite_master WHERE type = 'index';");
    QSet<QString> present;
    while (stepOrFail(list)) {
        present.insert(SqlUtil::columnString(list, 0));
    }
    QStringList missing;
    for (const FeatureStoreIndexes::Index &index : FeatureStoreIndexes::all) {
        if (!present.contains(QLatin1String(index.name))) {
            missing.push_back(QString::fromLatin1(index.name));
        }
    }
    return missing;
}

// Creates every FeatureStoreIndexes entry the store lacks and returns their
// names; the statements change no rows and leave existing indexes alone.
QStringList createStoreIndexes(SqliteDb &database)
{
    const QStringList missing = missingStoreIndexes(database);
    for (const FeatureStoreIndexes::Index &index : FeatureStoreIndexes::all) {
        execSql(database, std::string_view(index.definition));
    }
    return missing;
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
    for (const auto &operation : {QStringLiteral("update"), QStringLiteral("delete")}) {
        execSql(database, QStringLiteral(
            "CREATE TRIGGER IF NOT EXISTS analysis_source_scalar_%1 AFTER %1 ON file_features"
            " BEGIN UPDATE analysis_file_sources SET scalar_version = NULL WHERE path = OLD.path; END")
            .arg(operation));
    }
    execSql(database,
            "CREATE TABLE IF NOT EXISTS analysis_scalar_adoptions("
            " content_group_id INTEGER PRIMARY KEY, path TEXT NOT NULL, file_version TEXT NOT NULL);");
    for (const auto &operation : {QStringLiteral("update"), QStringLiteral("delete")}) {
        execSql(database, QStringLiteral(
            "CREATE TRIGGER IF NOT EXISTS analysis_scalar_adoption_%1 AFTER %1 ON features"
            " BEGIN DELETE FROM analysis_scalar_adoptions WHERE content_group_id = OLD.content_group_id; END")
            .arg(operation));
    }
    initSemanticSchema(database);
    createStoreIndexes(database);

    {
        auto created = prepareOrFail(database, "INSERT OR IGNORE INTO meta(key, value) VALUES('created_at', ?);");
        SqlUtil::bindText(created, 1, QString::number(currentEpochSeconds()));
        execPrepared(created);
    }
    {
        auto schema = prepareOrFail(
            database,
            "INSERT INTO meta(key, value) VALUES('schema_version', ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
        SqlUtil::bindText(schema, 1, QString::number(kSchemaVersion));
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
    const QString &libraryPath = library.path();
    SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(SqlUtil::fsPath(libraryPath), opts);
    if (!opened) {
        fail(QStringLiteral("opening library %1: %2").arg(libraryPath, SqlUtil::fromUtf8(opened.error())));
    }
    SqliteDb &database = *opened;

    // The tag duration only sizes each decode buffer ahead of time, so a
    // library without the column still analyzes, one growth step at a time.
    const bool hasDuration = database.tableHasColumn("tracks", "duration_ms");
    QString sql = QStringLiteral(
        "SELECT path, file_mtime, file_size, %1 FROM tracks "
        "WHERE COALESCE(missing, 0) = 0 AND path IS NOT NULL AND path <> '' "
        // A file the scanner could not read as audio is not worth a decode
        // attempt. Not a duration test: TagLib reports no length for a valid
        // FLAC stream in an Ogg container.
        "AND COALESCE(scan_error, '') = '' "
        "ORDER BY path")
                      .arg(hasDuration ? QStringLiteral("duration_ms") : QStringLiteral("NULL"));
    if (limit > 0) {
        sql += QStringLiteral(" LIMIT %1").arg(limit);
    }

    auto query = prepareOrFail(database, sql);
    std::vector<Candidate> candidates;
    while (stepOrFail(query)) {
        Candidate candidate{
            SqlUtil::columnString(query, 0),
            query.columnInt64(1),
            query.columnInt64(2),
        };
        candidate.durationMs = std::max<qint64>(0, query.columnInt64(3));
        candidates.push_back(std::move(candidate));
    }
    return candidates;
}

std::pair<std::vector<Candidate>, int> splitPending(const SqliteDb &database,
                                                    const std::vector<Candidate> &candidates)
{
    struct KnownFile {
        qint64 mtime = 0;
        qint64 size = 0;
        qint64 groupId = -1;
        QString version;
        bool ok = false;
    };
    QHash<QString, KnownFile> known;
    auto existing = prepareOrFail(
        database,
        "SELECT f.path, f.mtime, f.size, f.content_group_id, s.file_version, f.status = 'ok'"
        " FROM files f LEFT JOIN analysis_file_sources s ON s.path = f.path;");
    while (stepOrFail(existing)) {
        known.insert(SqlUtil::columnString(existing, 0), {
            existing.columnInt64(1),
            existing.columnInt64(2),
            existing.columnIsNull(3) ? -1 : existing.columnInt64(3),
            SqlUtil::columnString(existing, 4),
            existing.columnInt(5) != 0,
        });
    }

    std::vector<Candidate> pending;
    int skipped = 0;
    for (const Candidate &candidate : candidates) {
        const auto it = known.constFind(candidate.path);
        if (it != known.constEnd() && it->mtime == candidate.mtime && it->size == candidate.size) {
            const auto current = AnalysisSource::observe(candidate.path);
            if (!it->ok || (current && AnalysisSource::versionMatchesPersisted(it->version, AnalysisSource::version(*current)))) {
                ++skipped;
                continue;
            }
        }
        Candidate pendingCandidate = candidate;
        if (it != known.constEnd()) pendingCandidate.previousGroupId = it->groupId;
        pending.push_back(std::move(pendingCandidate));
    }
    return {pending, skipped};
}

QString compactProcessErrorText(std::string_view stderrBytes)
{
    QString value = QString::fromUtf8(stderrBytes.data(), static_cast<qsizetype>(stderrBytes.size())).trimmed();
    value.replace(QLatin1Char('\n'), QLatin1Char(' '));
    value.replace(QLatin1Char('\r'), QLatin1Char(' '));
    if (value.size() > 500) {
        value = value.left(500).trimmed() + QStringLiteral("...");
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
qint64 pcmBytesForDuration(qint64 durationMs)
{
    return durationMs * static_cast<qint64>(Dsp::kSampleRateHz) / 1000 * static_cast<qint64>(sizeof(float));
}

struct DecodeLimits {
    // Decoded bytes the pool's admitted tracks may reserve together; 0
    // admits every track at once.
    qint64 budgetBytes = kDefaultDecodeBudgetBytes;
    // Canonical PCM one track may decode; a longer stream is oversized.
    qint64 ceilingBytes = kDefaultDecodeCeilingBytes;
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
    explicit DecodeYield(qint64 pcmBytes)
        : DecodeInterrupted("decode yielded its memory reservation")
        , m_pcmBytes(pcmBytes)
    {
    }

    qint64 pcmBytes() const { return m_pcmBytes; }

private:
    qint64 m_pcmBytes;
};

// Decoded memory a track reserves for `pcmBytes` of canonical PCM: the
// samples, the analysis buffers that scale with them and, on the identity
// path, Chromaprint's 16-bit copy of its window.
qint64 decodeReservation(qint64 pcmBytes, bool fingerprint)
{
    const qint64 fingerprintBytes = fingerprint
        ? qint64{kFingerprintSeconds} * Dsp::kSampleRateHz * static_cast<qint64>(sizeof(int16_t))
        : 0;
    return pcmBytes + static_cast<qint64>(Dsp::analysisBytes(static_cast<std::size_t>(pcmBytes) / sizeof(float)))
        + fingerprintBytes;
}

// The library's duration as a PCM estimate, a little over the stated length
// because tags round and decoders pad. 0 when unknown: the decode then
// reserves as its output arrives.
qint64 expectedPcmBytes(qint64 durationMs, const DecodeLimits &limits)
{
    if (durationMs <= 0) {
        return 0;
    }
    const qint64 ceilingMs = limits.ceilingBytes / static_cast<qint64>(sizeof(float)) * 1000 / Dsp::kSampleRateHz;
    const qint64 boundedMs = std::min(durationMs, ceilingMs);
    return std::min(pcmBytesForDuration(boundedMs + boundedMs / 100 + 1000), limits.ceilingBytes);
}

// One admitted track's claim on decoded memory while ffmpeg's output
// arrives: it grows the permit ahead of the samples and enforces the ceiling.
class DecodeAllowance final {
public:
    DecodeAllowance(DecodeGate::Permit &permit, const DecodeLimits &limits, qint64 pcmBytes, bool fingerprint)
        : m_permit(permit)
        , m_limits(limits)
        , m_pcmBytes(pcmBytes)
        , m_fingerprint(fingerprint)
    {
    }

    // PCM the permit covers.
    qint64 pcmBytes() const { return m_pcmBytes; }

    // Makes room for `pcmBytes` of PCM, or throws the reason it may not
    // have it.
    void require(qint64 pcmBytes)
    {
        if (pcmBytes > m_limits.ceilingBytes) {
            throw DecodeOversized();
        }
        if (pcmBytes <= m_pcmBytes) {
            return;
        }
        const qint64 target = std::min(m_limits.ceilingBytes,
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
    void settle(qint64 pcmBytes)
    {
        m_pcmBytes = pcmBytes;
        m_permit.resize(decodeReservation(pcmBytes, m_fingerprint), stopRequested);
    }

private:
    DecodeGate::Permit &m_permit;
    const DecodeLimits &m_limits;
    qint64 m_pcmBytes;
    bool m_fingerprint;
};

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
DecodedAudio decodeCanonical(const QString &path, bool hashPcm, DecodeAllowance &allowance,
                             const QByteArray *staged = nullptr)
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
            allowance.require(static_cast<qint64>(decoded.pcm.sizeBytes() + chunk.size()));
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
        fail(QStringLiteral("spawning ffmpeg for %1").arg(path));
    }
    proc = std::move(*started);
    if (staged != nullptr) {
        (void)proc->writeStdin(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(staged->constData()),
            static_cast<std::size_t>(staged->size())));
        proc->closeStdin();
    } else {
        proc->closeStdin();
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kProcessTimeoutMs);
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
        fail(QStringLiteral("ffmpeg timed out for %1").arg(path));
    }
    if (childTermSignal != 0 || childExitCode != 0) {
        const QString detail = compactProcessErrorText(stderrBuf);
        fail(QStringLiteral("ffmpeg failed for %1%2").arg(path, detail.isEmpty() ? QString() : QStringLiteral(": ") + detail));
    }

    const std::size_t byteCount = decoded.pcm.sizeBytes();
    if (byteCount == 0 || byteCount % sizeof(float) != 0) {
        fail(QStringLiteral("ffmpeg produced invalid f32le PCM for %1").arg(path));
    }
    allowance.settle(static_cast<qint64>(byteCount));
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
    decoded.durationMs = static_cast<qint64>(
        std::llround(static_cast<double>(sampleCount) * 1000.0 / static_cast<double>(Dsp::kSampleRateHz)));
    return decoded;
}

QByteArray chromaprintFingerprint(std::span<const float> samples, int sampleRate)
{
    const auto result = muzaiten::features::fingerprintFromFloatPcm(samples, sampleRate, kFingerprintSeconds);
    if (!result) {
        fail(QString::fromStdString(result.error()));
    }
    return QByteArray(reinterpret_cast<const char *>(result->rawFingerprint.data()),
                      static_cast<qsizetype>(result->rawFingerprint.size()));
}

// Extensions whose staged decode failed while a path decode of the same file
// succeeded: formats that need a seekable input. Decode slots record them,
// readers skip them, and the scan JSON reports them.
class StagingFallbacks final
{
public:
    bool contains(const QString &extension) const
    {
        std::lock_guard lock(m_mutex);
        return m_extensions.contains(extension);
    }

    void add(const QString &extension)
    {
        std::lock_guard lock(m_mutex);
        m_extensions.insert(extension);
    }

    QStringList sorted() const
    {
        std::lock_guard lock(m_mutex);
        QStringList list(m_extensions.cbegin(), m_extensions.cend());
        list.sort();
        return list;
    }

private:
    mutable std::mutex m_mutex;
    QSet<QString> m_extensions;
};

struct StagedInput {
    QByteArray bytes; // compressed file bytes; empty when ffmpeg opens the path
    std::optional<ScanReadWitness> source;
    qint64 granted = 0; // budget held for these bytes
    bool ready = false; // the reader is done with this candidate
};

// One scan's staging state: the byte budget, one input per pending
// candidate, and the formats that fell back to the path.
struct Staging {
    Staging(qint64 budgetBytes, std::size_t count)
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
        input.bytes = QByteArray();
        if (input.granted > 0) {
            buffer.release(input.granted);
            input.granted = 0;
        }
    }
};

QString fileExtension(const QString &path)
{
    const qsizetype slash = path.lastIndexOf(u'/');
    const qsizetype dot = path.lastIndexOf(u'.');
    if (dot < 0 || dot <= slash) {
        return {};
    }
    return path.mid(dot + 1).toLower();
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
        qint64 size = 0;
        if (!staging.fallbacks.contains(fileExtension(candidate.path))) {
            fd = ::open(toStdString(candidate.path).c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                struct stat st{};
                if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
                    size = static_cast<qint64>(st.st_size);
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
                input.bytes.reserve(static_cast<qsizetype>(size));
            }
            char buf[65536];
            bool readOk = true;
            for (;;) {
                const ssize_t n = ::read(fd, buf, sizeof(buf));
                if (n > 0) {
                    input.bytes.append(buf, static_cast<qsizetype>(n));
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
                && source == AnalysisSource::observe(candidate.path) && input.bytes.size() == source->signature.size) {
                input.source = source;
            }
            input.granted = size;
            if (input.bytes.isEmpty()) {
                staging.consume(input);
            }
        }
        staging.markReady(index);
    }
}

// Decodes, hashes, analyzes and fingerprints one admitted candidate. A
// DecodeInterrupted reason propagates to the admission loop; any other
// failure is the file's status.
void analyzeAdmitted(FileAnalysis &analysis, DecodeAllowance &allowance, Staging *staging, StagedInput *staged)
{
    const Candidate &candidate = analysis.candidate;
    try {
        const auto decodeStarted = std::chrono::steady_clock::now();
        auto source = AnalysisSource::observe(candidate.path);
        DecodedAudio decoded;
        if (staged != nullptr && !staged->bytes.isEmpty()) {
            try {
                decoded = decodeCanonical(candidate.path, true, allowance, &staged->bytes);
                source = staged->source;
                analysis.decodeInput = QStringLiteral("pipe");
            } catch (const DecodeInterrupted &) {
                throw;
            } catch (const std::exception &) {
                staging->consume(*staged);
                // The extension is recorded only when the path decode
                // succeeds: a corrupt file must not disable staging for
                // every other file of its format.
                decoded = decodeCanonical(candidate.path, true, allowance);
                analysis.decodeInput = QStringLiteral("fallback");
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
            qint64 budget = AnalysisSource::maxFileBytes + 4096;
            const auto key = AnalysisSource::contentKey(candidate.path, *source, budget);
            if (source == AnalysisSource::observe(candidate.path)) {
                analysis.sourceVersion = AnalysisSource::version(*source);
                analysis.sourceKey = key;
            }
        }

        const auto dspStarted = std::chrono::steady_clock::now();
        analysis.scalars = Dsp::analyze(decoded.samples(), Dsp::kSampleRateHz);
        analysis.timings.dspMs = elapsedMs(dspStarted);
        try {
            const auto fpStarted = std::chrono::steady_clock::now();
            analysis.chromaprint = chromaprintFingerprint(decoded.samples(), Dsp::kSampleRateHz);
            analysis.timings.fpMs = elapsedMs(fpStarted);
            analysis.status = QStringLiteral("ok");
        } catch (const std::exception &) {
            analysis.status = QStringLiteral("fp_failed");
        }
    } catch (const DecodeInterrupted &) {
        throw;
    } catch (const std::exception &) {
        analysis.status = QStringLiteral("decode_failed");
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
    qint64 pcmBytes = expectedPcmBytes(candidate.durationMs, limits);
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
            analysis.status = QStringLiteral("oversized");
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

// staging, when given, runs a reader pool ahead of the decode workers; each
// worker then waits for its candidate's bytes and feeds them to ffmpeg.
void analyzePending(const std::vector<Candidate> &pending, int jobs, DecodeGate &gate, const DecodeLimits &limits,
                    Staging *staging, const std::function<void(FileAnalysis &&, int, int)> &completion)
{
    if (pending.empty()) {
        return;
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
                qint64 stageWaitMs = 0;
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
        "content_group_id = NULL,"
        "analyzed_at = excluded.analyzed_at,"
        "status = excluded.status;");
    SqlUtil::bindText(query, 1, analysis.candidate.path);
    query.bind(2, analysis.candidate.mtime);
    query.bind(3, analysis.candidate.size);
    if (analysis.durationMs >= 0) {
        query.bind(4, analysis.durationMs);
    } else {
        query.bindNull(4);
    }
    if (!analysis.decodeHash.isEmpty()) {
        SqlUtil::bindText(query, 5, analysis.decodeHash);
    } else {
        query.bindNull(5);
    }
    if (!analysis.chromaprint.isEmpty()) {
        SqlUtil::bindBlob(query, 6, analysis.chromaprint);
    } else {
        query.bindNull(6);
    }
    query.bind(7, currentEpochSeconds());
    SqlUtil::bindText(query, 8, analysis.status);
    execPrepared(query);
}

void writeAnalysisSource(SqliteDb &database, const FileAnalysis &analysis)
{
    if (analysis.sourceVersion.isEmpty()) return;
    {
        auto query = prepareOrFail(
            database,
            "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) VALUES(?, ?, ?, ?)"
            " ON CONFLICT(path) DO UPDATE SET file_version = excluded.file_version,"
            " content_key = excluded.content_key, scalar_version = excluded.scalar_version;");
        SqlUtil::bindText(query, 1, analysis.candidate.path);
        SqlUtil::bindText(query, 2, analysis.sourceVersion);
        if (!analysis.sourceKey.isEmpty()) {
            SqlUtil::bindText(query, 3, analysis.sourceKey);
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
void upsertFileFeatures(SqliteStmt &query, const QString &path,
                        const std::optional<Dsp::ScalarFeatures> &features)
{
    bindScalarRow(query, path, features);
    execPrepared(query);
}

std::vector<qint32> decodeFingerprint(const QByteArray &blob)
{
    std::vector<qint32> values;
    if (blob.size() % static_cast<qsizetype>(sizeof(qint32)) != 0) {
        return values;
    }
    const qsizetype count = blob.size() / static_cast<qsizetype>(sizeof(qint32));
    values.reserve(static_cast<std::size_t>(count));
    const auto *data = reinterpret_cast<const uchar *>(blob.constData());
    for (qsizetype index = 0; index < count; ++index) {
        values.push_back(static_cast<qint32>(muzaiten::native::readLe32(
            data + index * static_cast<qsizetype>(sizeof(qint32)))));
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
            SqlUtil::columnString(query, 0),
            static_cast<qint64>(query.columnInt64(1)),
            SqlUtil::columnString(query, 2),
            decodeFingerprint(SqlUtil::columnBytes(query, 3)),
            query.columnIsNull(4) ? qint64(-1) : static_cast<qint64>(query.columnInt64(4)),
        });
    }
    return rows;
}

bool groupRowAffected(const GroupRow &row, const QSet<qint64> &affectedGroupIds)
{
    return row.oldGroupId < 0 || affectedGroupIds.contains(row.oldGroupId);
}

// Incremental grouping needs metadata for every row so stable components and
// exact hashes remain globally visible, but Chromaprint payloads only for an
// affected row and its duration-neighborhood candidates. On the field store
// the blobs alone occupy roughly 339 MiB; materializing all of them after five
// changes would throw away most of the incremental path's memory advantage.
std::vector<GroupRow> loadIncrementalGroupRows(
    const SqliteDb &database, const QSet<qint64> &affectedGroupIds)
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
                SqlUtil::columnString(metadata, 0),
                static_cast<qint64>(metadata.columnInt64(1)),
                SqlUtil::columnString(metadata, 2),
                {},
                metadata.columnIsNull(3) ? qint64(-1) : static_cast<qint64>(metadata.columnInt64(3)),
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
        const qint64 minimum = rows[affected].durationMs - kDurationBucketMs;
        const qint64 maximum = rows[affected].durationMs + kDurationBucketMs;
        auto candidate = std::lower_bound(
            byDuration.begin(), byDuration.end(), minimum,
            [&rows](std::size_t index, qint64 duration) {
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
            fail(QStringLiteral("incremental fingerprint row count changed during grouping"));
        }
        return rows;
    }

    auto fingerprint = prepareOrFail(database, "SELECT chromaprint_fp FROM files WHERE path = ?;");
    for (std::size_t index = 0; index < rows.size(); ++index) {
        if (!fingerprintNeeded[index]) {
            continue;
        }
        fingerprint.resetAndClear();
        SqlUtil::bindText(fingerprint, 1, rows[index].path);
        if (!stepOrFail(fingerprint)) {
            fail(QStringLiteral("incremental fingerprint row disappeared during grouping"));
        }
        rows[index].chromaprint = decodeFingerprint(SqlUtil::columnBytes(fingerprint, 0));
    }
    return rows;
}

double bitErrorRate(const std::vector<qint32> &left, const std::vector<qint32> &right, int offset)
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

    quint64 errors = 0;
    for (std::size_t index = 0; index < overlap; ++index) {
        const std::uint32_t diff = static_cast<std::uint32_t>(
            left[leftStart + index] ^ right[rightStart + index]);
        errors += std::popcount(diff);
    }
    return static_cast<double>(errors) / (static_cast<double>(overlap) * 32.0);
}

double bestBitErrorRate(const std::vector<qint32> &left, const std::vector<qint32> &right)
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
    std::map<QString, std::size_t> byHash;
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
    const std::vector<GroupRow> &rows, const QSet<qint64> &affectedGroupIds)
{
    UnionFind unionFind(rows.size());
    std::vector<bool> affected(rows.size(), false);
    QHash<qint64, std::size_t> stableGroupRepresentative;
    for (std::size_t index = 0; index < rows.size(); ++index) {
        const qint64 oldGroupId = rows[index].oldGroupId;
        affected[index] = groupRowAffected(rows[index], affectedGroupIds);
        if (affected[index]) {
            continue;
        }
        const auto it = stableGroupRepresentative.constFind(oldGroupId);
        if (it == stableGroupRepresentative.constEnd()) {
            stableGroupRepresentative.insert(oldGroupId, index);
        } else {
            unionFind.unite(it.value(), index);
        }
    }

    // Exact decoded identity is cheap to index and authoritative. Unioning it
    // globally also heals any historical duplicate groups without adding a
    // quadratic pass.
    std::map<QString, std::size_t> byHash;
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
std::vector<qint64> assignStableGroupIds(const std::vector<GroupRow> &rows,
                                         const std::vector<std::vector<std::size_t>> &groups,
                                         qint64 reservedMaxId)
{
    // The old representative (first path in load order, which is sorted) is
    // the tie-breaker when an old group's members end up split across new
    // groups: the half holding the old representative keeps the id.
    QHash<qint64, QString> oldRepresentative;
    qint64 maxOldId = 0;
    for (const GroupRow &row : rows) {
        if (row.oldGroupId < 0) {
            continue;
        }
        maxOldId = std::max(maxOldId, row.oldGroupId);
        if (!oldRepresentative.contains(row.oldGroupId)) {
            oldRepresentative.insert(row.oldGroupId, row.path);
        }
    }

    std::vector<qint64> assigned(groups.size(), -1);
    QSet<qint64> claimed;

    // Pass 1: a group that contains an old group's representative keeps that
    // old id (smallest such id on merges, for determinism).
    for (std::size_t g = 0; g < groups.size(); ++g) {
        qint64 best = -1;
        for (std::size_t member : groups[g]) {
            const qint64 oldId = rows[member].oldGroupId;
            if (oldId < 0 || claimed.contains(oldId)) {
                continue;
            }
            if (oldRepresentative.value(oldId) == rows[member].path && (best < 0 || oldId < best)) {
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
        qint64 best = -1;
        for (std::size_t member : groups[g]) {
            const qint64 oldId = rows[member].oldGroupId;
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
    qint64 nextId = std::max(maxOldId, reservedMaxId) + 1;
    for (qint64 &id : assigned) {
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

qint64 countScalar(const SqliteDb &database, std::string_view sql);

// Highest group id referenced anywhere in the store, including rows the
// regroup input does not see (features/embeddings/neighbors whose files
// changed or vanished). Fresh ids must start past ALL of them.
qint64 maxReservedGroupId(const SqliteDb &database)
{
    qint64 maxId = 0;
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
    const std::vector<qint64> groupIds = assignStableGroupIds(rows, groups, maxReservedGroupId(database));

    SqlTransaction tx(database, QStringLiteral("regroup"));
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
                SqlUtil::bindText(updateFile, 2, rows[member].path);
                execPrepared(updateFile);
            }
        }
    }
    deleteOrphanedGroupRows(database);
    tx.commit();
    return static_cast<int>(groups.size());
}

int regroupContentIncrementally(SqliteDb &database,
                                const QSet<qint64> &affectedGroupIds)
{
    const std::vector<GroupRow> rows = loadIncrementalGroupRows(database, affectedGroupIds);
    const std::vector<std::vector<std::size_t>> groups =
        incrementallyGroupedRows(rows, affectedGroupIds);
    const std::vector<qint64> groupIds =
        assignStableGroupIds(rows, groups, maxReservedGroupId(database));

    SqlTransaction tx(database, QStringLiteral("incremental regroup"));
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
                SqlUtil::bindText(updateFile, 2, rows[member].path);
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

void recordScalarExtraction(QHash<QString, ScalarExtraction> &extracted, const FileAnalysis &analysis)
{
    if (analysis.status != QLatin1String("ok")) {
        return;
    }
    ScalarExtraction row;
    row.known = analysis.scalars.has_value();
    if (analysis.scalars) {
        row.features = *analysis.scalars;
    }
    extracted.insert(analysis.candidate.path, row);
}

struct StaleRep {
    qint64 groupId = 0;
    QString path;
    // The representative's decoded duration from its files row.
    qint64 durationMs = 0;
};

// Throws DecodeOversized or DecodeCanceled when admission stops the decode.
std::optional<Dsp::ScalarFeatures> scalarsForRepresentative(const StaleRep &representative,
                                                            const QHash<QString, ScalarExtraction> &extracted,
                                                            StageTimings &timings, DecodeGate &gate,
                                                            const DecodeLimits &limits)
{
    const auto it = extracted.constFind(representative.path);
    if (it != extracted.constEnd()) {
        return it->known ? std::optional<Dsp::ScalarFeatures>(it->features) : std::nullopt;
    }
    qint64 pcmBytes = expectedPcmBytes(representative.durationMs, limits);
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
    QString sourceVersion;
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
                                             const QHash<QString, ScalarExtraction> &extracted,
                                             DecodeGate &gate, const DecodeLimits &limits)
{
    FeatureAnalysis analysis;
    analysis.representative = representative;
    try {
        const auto source = AnalysisSource::observe(representative.path);
        analysis.scalars = scalarsForRepresentative(representative, extracted, analysis.timings, gate, limits);
        if (source && source == AnalysisSource::observe(representative.path))
            analysis.sourceVersion = AnalysisSource::version(*source);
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
                                   const QHash<QString, ScalarExtraction> &extracted, int jobs,
                                   DecodeGate &gate, const DecodeLimits &limits,
                                   const std::function<void(FeatureAnalysis &&, int, int)> &completion)
{
    if (representatives.empty()) {
        return;
    }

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

    for (std::thread &worker : workers) {
        worker.join();
    }
}

// Phase-local rate for feature fill: emit rate=- eta=- until the phase window
// is warm (≥2 s span with movement). Never falls back to lifetime n/elapsed
// after the feature phase starts (that would re-show file-phase thruput).
class FeatureProgressRate final {
public:
    struct Snapshot {
        QString rateText = QStringLiteral("-");
        QString etaText = QStringLiteral("-");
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
        snapshot.rateText = QString::number(rate, 'f', 1);
        if (rate > 0.0 && total > processed) {
            snapshot.etaText =
                QString::number(static_cast<qint64>(std::ceil(static_cast<double>(total - processed) / rate)));
        } else if (total <= processed) {
            snapshot.etaText = QStringLiteral("0");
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
        if (snapshot.rateText != QLatin1String("-")) {
            payload["rate"] = snapshot.rateText.toDouble();
        }
        if (snapshot.etaText != QLatin1String("-")) {
            payload["eta_seconds"] = static_cast<int64_t>(snapshot.etaText.toLongLong());
        }
        writeLine(stdout, muzaiten::native::dumpJson(payload));
        return;
    }
    const QString line = QStringLiteral("progress %1/%2 elapsed=%3 rate=%4 eta=%5")
        .arg(processed)
        .arg(total)
        .arg(QString::number(elapsedSecs, 'f', 1), snapshot.rateText, snapshot.etaText);
    writeLine(stderr, toStdString(line));
}

// A stale group whose representative already has fresh per-file scalars:
// the group row is written by copying these values, with no decode. The nine
// optional doubles and extractor string are preserved as stored in file_features.
struct StaleRepCopy {
    qint64 groupId = 0;
    std::array<std::optional<double>, 9> scalars;
    QString extractor;
};

struct MaterializedStaleReps {
    std::vector<StaleRepCopy> copies;
    std::vector<StaleRep> decodes;
};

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
        "        AND (feat.version IS NULL OR feat.version != ?) "
        "      GROUP BY f.content_group_id) s "
        "LEFT JOIN file_features ff ON ff.path = s.path AND ff.version = ? "
        "ORDER BY ff.version IS NOT NULL DESC, "
        "CASE WHEN ff.version IS NULL THEN s.path END, s.content_group_id;");
    reps.bind(1, std::string_view(Dsp::kDspVersion));
    reps.bind(2, std::string_view(Dsp::kDspVersion));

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
            copy.extractor = SqlUtil::columnString(reps, 12);
            stale.copies.push_back(std::move(copy));
        } else {
            stale.decodes.push_back(StaleRep{reps.columnInt64(0), SqlUtil::columnString(reps, 1)});
        }
    }
    return stale;
}

// Fills each decode representative's duration from its files row, so its
// decode reserves its memory up front instead of growing into it.
void loadRepresentativeDurations(const SqliteDb &database, std::vector<StaleRep> &representatives)
{
    auto query = prepareOrFail(database, "SELECT duration_ms FROM files WHERE path = ?;");
    for (StaleRep &representative : representatives) {
        query.resetAndClear();
        SqlUtil::bindText(query, 1, representative.path);
        representative.durationMs = stepOrFail(query) ? std::max<qint64>(0, query.columnInt64(0)) : 0;
    }
}

FeatureFillResult ensureFeatureRows(SqliteDb &database,
                                    const QHash<QString, ScalarExtraction> &extracted,
                                    int jobs, const DecodeLimits &limits, bool progress, bool verbose,
                                    std::chrono::steady_clock::time_point scanStarted)
{
    FeatureFillResult result;
    MaterializedStaleReps stale = materializeStaleReps(database);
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
                tx.emplace(database, QStringLiteral("feature copy batch"));
            }
            upsert.resetAndClear();
            upsert.bind(1, copy.groupId);
            for (std::size_t i = 0; i < copy.scalars.size(); ++i) {
                bindOptionalDouble(upsert, static_cast<int>(i) + 2, copy.scalars[i]);
            }
            SqlUtil::bindText(upsert, 11, copy.extractor);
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
                decodeTx.emplace(database, QStringLiteral("feature decode batch"));
            }
            bindScalarRow(upsert, analysis.representative.groupId, analysis.scalars);
            execPrepared(upsert);
            upsertFileFeatures(fileUpsert, analysis.representative.path, analysis.scalars);
            if (!analysis.sourceVersion.isEmpty()) {
                sourceUpsert.resetAndClear();
                sourceUpsert.bind(1, std::string_view(Dsp::kDspVersion));
                SqlUtil::bindText(sourceUpsert, 2, analysis.representative.path);
                SqlUtil::bindText(sourceUpsert, 3, analysis.sourceVersion);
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

qint64 countScalar(const SqliteDb &database, std::string_view sql)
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
qint64 staleFeatureCount(const SqliteDb &database)
{
    auto query = prepareOrFail(database, "SELECT COUNT(*) FROM features WHERE version != ?;");
    query.bind(1, std::string_view(Dsp::kDspVersion));
    return stepOrFail(query) ? query.columnInt64(0) : 0;
}

Json statusJson(const SqliteDb &database)
{
    Json statuses = Json::object();
    qint64 files = 0;
    {
        auto statusQuery = prepareOrFail(database, "SELECT status, COUNT(*) FROM files GROUP BY status ORDER BY status;");
        while (stepOrFail(statusQuery)) {
            const qint64 count = statusQuery.columnInt64(1);
            files += count;
            statuses[statusQuery.columnText(0)] = count;
        }
    }

    // Unlike countScalar(), a failed count is an error here, not zero rows.
    const auto strictCount = [&database](std::string_view sql) {
        auto query = prepareOrFail(database, sql);
        if (!stepOrFail(query)) {
            fail(QStringLiteral("count query returned no row"));
        }
        return query.columnInt64(0);
    };
    const qint64 groups = strictCount("SELECT COUNT(*) FROM content_groups;");
    const qint64 featured = strictCount("SELECT COUNT(*) FROM features;");
    const qint64 featuredStale = staleFeatureCount(database);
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

Json timingStatsJson(std::vector<qint64> values)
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
    qint64 total = 0;
    for (const qint64 value : values) {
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
              bool canceled = false, const QString &power = QStringLiteral("turbo"),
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

void upsertMeta(SqliteDb &database, const QString &key, const QString &value)
{
    auto query = prepareOrFail(
        database,
        "INSERT INTO meta(key, value) VALUES(?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value = excluded.value;");
    SqlUtil::bindText(query, 1, key);
    SqlUtil::bindText(query, 2, value);
    execPrepared(query);
}

void writeLastScanSummary(SqliteDb &database, int scanned, int skipped, int failed,
                          double elapsedSecs, const QString &power)
{
    const double meanMsPerTrack = scanned > 0
        ? elapsedSecs * 1000.0 / static_cast<double>(scanned)
        : 0.0;
    upsertMeta(database, QStringLiteral("last_scan_finished_at"),
               QString::number(currentEpochSeconds()));
    upsertMeta(database, QStringLiteral("last_scan_elapsed_secs"), QString::number(elapsedSecs, 'f', 3));
    upsertMeta(database, QStringLiteral("last_scan_scanned"), QString::number(scanned));
    upsertMeta(database, QStringLiteral("last_scan_skipped"), QString::number(skipped));
    upsertMeta(database, QStringLiteral("last_scan_failed"), QString::number(failed));
    upsertMeta(database, QStringLiteral("last_scan_mean_ms_per_track"), QString::number(meanMsPerTrack, 'f', 3));
    upsertMeta(database, QStringLiteral("last_scan_power"), power);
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
            valueText = toStdString(QString::number(it.value().get<double>()));
        }
        writeLine(stdout, it.key() + ": " + valueText);
    }
}

void emitVerboseFile(const FileAnalysis &analysis)
{
    const QString line = QStringLiteral("file %1 stage_wait=%2 decode=%3 hash=%4 dsp=%5 fp=%6 input=%7 %8")
        .arg(analysis.status)
        .arg(analysis.timings.stageWaitMs)
        .arg(analysis.timings.decodeMs)
        .arg(analysis.timings.hashMs)
        .arg(analysis.timings.dspMs)
        .arg(analysis.timings.fpMs)
        .arg(analysis.decodeInput, analysis.candidate.path);
    writeLine(stderr, toStdString(line));
}

void emitVerboseFeatureRepresentative(const FeatureAnalysis &analysis)
{
    const QString line = QStringLiteral("representative %1 decode=%2 dsp=%3 %4")
        .arg(analysis.oversized ? QStringLiteral("oversized")
                                : (analysis.failed ? QStringLiteral("decode_failed") : QStringLiteral("ok")))
        .arg(analysis.timings.decodeMs)
        .arg(analysis.timings.dspMs)
        .arg(analysis.representative.path);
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
    const QString eta = rate > 0.0
        ? QString::number(static_cast<qint64>(std::ceil(static_cast<double>(total - analyzed) / rate)))
        : QStringLiteral("-");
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
        if (eta != QLatin1String("-")) {
            payload["eta_seconds"] = static_cast<int64_t>(eta.toLongLong());
        }
        writeLine(stdout, muzaiten::native::dumpJson(payload));
        return;
    }
    const QString line = QStringLiteral("progress %1/%2 elapsed=%3 rate=%4 eta=%5")
        .arg(analyzed)
        .arg(total)
        .arg(QString::number(elapsedSecs, 'f', 1), QString::number(rate, 'f', 1), eta);
    writeLine(stderr, toStdString(line));
}

void emitPhase(const QString &phase)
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
qint64 resolveByteOption(const std::optional<qint64> &flag, const StoreFile &statePath, const QString &key,
                         qint64 fallback)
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
    (void)database.exec("PRAGMA wal_checkpoint(PASSIVE);");
}

void checkpointFeaturesWalFile(const QString &featuresPath, bool nonBlocking = false)
{
    std::error_code ec;
    const std::filesystem::path fsPath = SqlUtil::fsPath(featuresPath);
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

Json runNativeRefresh(const RefreshOptions &options)
{
    g_stopRequested.store(false, std::memory_order_relaxed);
    std::signal(SIGTERM, requestStop);
    std::signal(SIGINT, requestStop);

    const EffectivePower effective = resolvePower(options);
    if (options.power != Power::Unspecified) {
        applyPowerPriority(effective.power);
    }
    const QString effectivePowerName = powerName(effective.power);
    const qint64 stagingBytes = options.stagingBytes.value_or(
        parseByteSize(readStateSetting(options.statePath, QStringLiteral("analysis.stagingBytes"),
                                       QStringLiteral("0")))
            .value_or(0));
    DecodeLimits limits;
    limits.budgetBytes = resolveByteOption(options.decodeBudgetBytes, options.statePath,
                                           QStringLiteral("analysis.decodeBudgetBytes"), kDefaultDecodeBudgetBytes);
    limits.ceilingBytes = resolveByteOption(options.decodeCeilingBytes, options.statePath,
                                            QStringLiteral("analysis.decodeCeilingBytes"), kDefaultDecodeCeilingBytes);
    if (limits.ceilingBytes <= 0) {
        limits.ceilingBytes = kDefaultDecodeCeilingBytes;
    }

    const auto scanStarted = std::chrono::steady_clock::now();
    SqliteDb database = openFeaturesDatabase(options.featuresPath);
    initSchema(database);

    if (options.stage == Stage::Features) {
        if (options.progress) {
            emitPhase(QStringLiteral("grouping"));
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
            emitPhase(QStringLiteral("features"));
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

    const std::vector<Candidate> candidates = loadCandidates(options.libraryPath, options.limit);
    const auto [pending, skipped] = splitPending(database, candidates);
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
                    emitPhase(QStringLiteral("grouping"));
                }
                regroupContent(database);
            }
            if (options.progress) {
                emitPhase(QStringLiteral("features"));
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
    QHash<QString, ScalarExtraction> extracted;
    QSet<qint64> affectedGroupIds;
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
        if (analysis.status != QLatin1String("ok")) {
            ++failed;
        }
        if (analysis.status == QLatin1String("oversized")) {
            ++oversized;
        }
        timings.add(analysis.timings);
        recordScalarExtraction(extracted, analysis);
        upsertFile(database, analysis);
        if (analysis.status == QLatin1String("ok")) {
            upsertFileFeatures(fileFeaturesUpsert, analysis.candidate.path, analysis.scalars);
            writeAnalysisSource(database, analysis);
        } else {
            fileFeaturesDelete.resetAndClear();
            SqlUtil::bindText(fileFeaturesDelete, 1, analysis.candidate.path);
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
        : MediaProbe::classify(pending.front().path);
    DecodeGate gate(effective.jobs, 1, effective.jobs, limits.budgetBytes);
    std::unique_ptr<Staging> staging;
    if (stagingBytes > 0) {
        staging = std::make_unique<Staging>(stagingBytes, pending.size());
    }
    analyzePending(pending, effective.jobs, gate, limits, staging.get(), completion);
    const auto decodeAdaptationJson = [&]() {
        return Json{
            {"media_class", toStdString(MediaProbe::name(mediaClass))},
            {"initial", gate.initialTarget()},
            {"final", gate.target()},
        };
    };
    const auto stagingJson = [&]() {
        return Json{
            {"budget_bytes", stagingBytes},
            {"fallback_extensions",
             stringListToJsonArray(staging ? staging->fallbacks.sorted() : QStringList())},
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
        emitPhase(QStringLiteral("grouping"));
    }
    const int groups = hadUngroupedOkRows
        ? regroupContent(database)
        : regroupContentIncrementally(database, affectedGroupIds);
    FeatureFillResult fill;
    const FeatureFillResult *fillPtr = nullptr;
    if (options.stage == Stage::All) {
        if (options.progress) {
            emitPhase(QStringLiteral("features"));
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

int runRefresh(const RefreshOptions &options)
{
    g_progressJsonl = options.progress;
    g_progressRequestId = QString::fromStdString(muzaiten::native::randomUuidV4());

    // The lock file lives beside the store, so its directory must exist before
    // the lock is taken; the store itself is created later, under the lock.
    const QString lockFile = FeatureStoreLock::lockPath(options.featuresPath);
    if (lockFile.isEmpty() || !FeatureStoreLock::prepareDirectory(options.featuresPath)) {
        failWithCode(4, QStringLiteral("could not prepare the feature store at %1").arg(options.featuresPath));
    }
    FeatureStoreLock::FileLock lock(lockFile);
    if (!lock.tryLock(0)) {
        failWithCode(5, QStringLiteral("feature store is busy: %1").arg(lock.errorString()));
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
        options.statePath, QStringLiteral("analysis.semantic.enabled"), QStringLiteral("false"))));
    const auto refreshProjection = [&] {
        if (stopRequested()) return;
        const QString cacheDir = AppPaths::resolveProfile().cache;
        const QString idxPath = muzaiten::projections::FeaturesProjection::defaultIndexPath(options.featuresPath, cacheDir);
        if (!idxPath.isEmpty() && muzaiten::projections::isPathMmapSafe(idxPath)) {
            (void)muzaiten::projections::FeaturesProjection::build(options.featuresPath, idxPath, /*qualifiedMode=*/true);
        }
    };
    if (!semanticEnabled) {
        refreshProjection();
        result["semantic"] = Json{{"state", "disabled"}};
        emitTerminalResult(result, options.json, options.progress);
        return 0;
    }

    const QString savedProvider = readStateSetting(
        options.statePath, QStringLiteral("analysis.semantic.providerPath"));
    const auto provider = FeatureProvider::discover(options.providerPath, savedProvider);
    if (stopRequested()) {
        result["canceled"] = true;
        emitTerminalResult(result, options.json, options.progress);
        return 130;
    }
    if (!provider) {
        failWithCode(3, QStringLiteral("semantic analysis is enabled but muzaiten-features-clap was not found or failed its capability handshake"));
    }
    const QString device = readStateSetting(
        options.statePath, QStringLiteral("analysis.semantic.device"), QStringLiteral("auto"));
    Json scanParameters{
        {"features", toStdString(options.featuresPath)},
        {"device", toStdString(device)},
    };
    if (options.limit > 0) {
        scanParameters["limit"] = options.limit;
    }
    if (options.semanticDecodeWorkers.has_value()) {
        scanParameters["decode_workers"] = *options.semanticDecodeWorkers;
    }
    constexpr int kSemanticScanTimeoutMs = 4 * 60 * 60 * 1000;
    constexpr int kSemanticNeighborTimeoutMs = 30 * 60 * 1000;
    constexpr int kSemanticIdleTimeoutMs = 15 * 60 * 1000;
    const FeatureProvider::Invocation scan = FeatureProvider::invoke(
        provider->path,
        QStringLiteral("scan"),
        nativeToQJson(scanParameters),
        options.progress,
        stopRequested,
        kSemanticScanTimeoutMs,
        kSemanticIdleTimeoutMs);
    const Json scanResultJson = qJsonToNative(scan.result);
    if (providerFailureCode(scan) == 130 || stopRequested()) {
        result["canceled"] = true;
        Json semantic{
            {"state", "canceled"},
            {"provider_path", toStdString(provider->path)},
            {"provider_source", toStdString(provider->source)},
            {"capabilities", qJsonToNative(provider->capabilities)},
        };
        if (!scan.result.isEmpty()) {
            semantic["scan"] = scanResultJson;
        }
        result["semantic"] = std::move(semantic);
        checkpointFeaturesWalFile(options.featuresPath, /*nonBlocking=*/true);
        emitTerminalResult(result, options.json, options.progress);
        return 130;
    }
    if (scan.exitCode != 0) {
        failWithCode(providerFailureCode(scan),
                     QStringLiteral("CLAP provider scan failed (%1): %2")
                         .arg(scan.errorCode, scan.errorMessage));
    }

    Json semantic{
        {"state", "ready"},
        {"provider_path", toStdString(provider->path)},
        {"provider_source", toStdString(provider->source)},
        {"capabilities", qJsonToNative(provider->capabilities)},
        {"scan", scanResultJson},
    };
    if (muzaiten::native::getInt64(scanResultJson, "embedded", 0) > 0) {
        const FeatureProvider::Invocation neighbor = FeatureProvider::invoke(
            provider->path,
            QStringLiteral("neighbors"),
            nativeToQJson(Json{{"features", toStdString(options.featuresPath)}}),
            options.progress,
            stopRequested,
            kSemanticNeighborTimeoutMs,
            kSemanticIdleTimeoutMs);
        if (providerFailureCode(neighbor) == 130 || stopRequested()) {
            result["canceled"] = true;
            semantic["state"] = "canceled";
            if (!neighbor.result.isEmpty()) {
                semantic["neighbors"] = qJsonToNative(neighbor.result);
            }
            result["semantic"] = std::move(semantic);
            checkpointFeaturesWalFile(options.featuresPath, /*nonBlocking=*/true);
            emitTerminalResult(result, options.json, options.progress);
            return 130;
        }
        if (neighbor.exitCode != 0) {
            failWithCode(providerFailureCode(neighbor),
                         QStringLiteral("CLAP provider neighbor rebuild failed (%1): %2")
                             .arg(neighbor.errorCode, neighbor.errorMessage));
        }
        semantic["neighbors"] = qJsonToNative(neighbor.result);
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
QString unsupportedSchemaCause(const SqliteDb &database)
{
    auto list = prepareOrFail(database, "SELECT name FROM sqlite_master WHERE type = 'table';");
    QSet<QString> tables;
    while (stepOrFail(list)) {
        tables.insert(SqlUtil::columnString(list, 0));
    }
    if (!tables.contains(QStringLiteral("meta"))) {
        return QStringLiteral("lacks the meta table");
    }
    auto version = prepareOrFail(database, "SELECT value FROM meta WHERE key = 'schema_version';");
    if (!stepOrFail(version)) {
        return QStringLiteral("records no schema version");
    }
    const QString recorded = SqlUtil::columnString(version, 0);
    bool numeric = false;
    const int schemaVersion = recorded.toInt(&numeric);
    if (!numeric) {
        return QStringLiteral("records schema version \"%1\"").arg(recorded);
    }
    if (schemaVersion != kSchemaVersion) {
        return QStringLiteral("has schema version %1, %2 than this build's %3")
            .arg(QString::number(schemaVersion),
                 schemaVersion < kSchemaVersion ? QStringLiteral("older") : QStringLiteral("newer"),
                 QString::number(kSchemaVersion));
    }
    for (const QString &table : {QStringLiteral("files"), QStringLiteral("content_groups"),
                                 QStringLiteral("features"), QStringLiteral("file_features"),
                                 QStringLiteral("semantic_generations"), QStringLiteral("embeddings"),
                                 QStringLiteral("track_neighbors")}) {
        if (!tables.contains(table)) {
            return QStringLiteral("lacks the %1 table").arg(table);
        }
    }
    for (const QString &legacy : {QStringLiteral("embeddings_v4"), QStringLiteral("track_neighbors_v4")}) {
        if (tables.contains(legacy)) {
            return QStringLiteral("has an unfinished %1 migration").arg(legacy);
        }
    }
    if (!featuresTableHasCurrentShape(database)) {
        return QStringLiteral("has an incompatible features table");
    }
    for (const QString &table : {QStringLiteral("embeddings"), QStringLiteral("track_neighbors")}) {
        if (!tableColumns(database, table).contains(QStringLiteral("generation_id"))) {
            return QStringLiteral("lacks %1.generation_id").arg(table);
        }
    }
    return {};
}

[[noreturn]] void failUnreadableStore(const QString &path, const QString &cause)
{
    failWithCode(4, QStringLiteral("feature store unreadable: %1: %2").arg(path, cause));
}

// Diagnostics read only a store with this build's schema, through a read-only
// connection: they write no schema or metadata, a WAL reader does not wait for
// an active writer, and read-only media work. Any other store is a data error
// (exit 4) naming its state; diagnostics never create, initialize or migrate
// one, so nothing here falls back to the writer's openFeaturesDatabase().
SqliteDb openCurrentStoreReadOnly(const QString &path)
{
    const std::filesystem::path fsPath = SqlUtil::fsPath(path);
    std::error_code ec;
    const auto st = std::filesystem::status(fsPath, ec);
    if (ec || !std::filesystem::exists(st)) {
        failWithCode(4, QStringLiteral("feature store absent: %1 does not exist").arg(path));
    }
    if (!std::filesystem::is_regular_file(st)) {
        failUnreadableStore(path, QStringLiteral("not a file"));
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
        failUnreadableStore(path, SqlUtil::fromUtf8(opened.error()));
    }
    SqliteDb database = std::move(*opened);
    if (auto res = database.exec("PRAGMA query_only=ON;"); !res) {
        failUnreadableStore(path, SqlUtil::fromUtf8(res.error()));
    }
    QString unsupported;
    try {
        unsupported = unsupportedSchemaCause(database);
    } catch (const std::runtime_error &error) {
        failUnreadableStore(path, QString::fromUtf8(error.what()));
    }
    if (!unsupported.isEmpty()) {
        failWithCode(4, QStringLiteral("feature store unsupported: %1 %2").arg(path, unsupported));
    }
    return database;
}

// The semantic provider's state. Without a feature-store path the provider
// reports only its capabilities, model, runtime and device.
Json semanticStatusJson(const StatusOptions &options)
{
    const bool enabled = settingEnabled(readStateSetting(
        options.statePath, QStringLiteral("analysis.semantic.enabled"), QStringLiteral("false")));
    Json semantic{{"enabled", enabled}};
    const QString savedProvider = readStateSetting(
        options.statePath, QStringLiteral("analysis.semantic.providerPath"));
    if (const auto provider = FeatureProvider::discover(options.providerPath, savedProvider)) {
        semantic["state"] = "provider-ready";
        semantic["provider_path"] = toStdString(provider->path);
        semantic["provider_source"] = toStdString(provider->source);
        Json parameters = Json::object();
        if (!options.semanticOnly) {
            parameters["features"] = toStdString(options.featuresPath);
        }
        const auto providerStatus = FeatureProvider::invoke(
            provider->path,
            QStringLiteral("status"),
            nativeToQJson(parameters),
            false,
            [] { return false; },
            kProviderStatusTimeoutMs);
        if (providerStatus.exitCode == 0) {
            const Json statusObj = qJsonToNative(providerStatus.result);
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
            semantic["error"] = toStdString(providerStatus.errorMessage);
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
            failUnreadableStore(options.featuresPath, QString::fromUtf8(error.what()));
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
    const std::filesystem::path fsPath = SqlUtil::fsPath(options.featuresPath);
    std::error_code ec;
    const auto st = std::filesystem::status(fsPath, ec);
    if (ec || !std::filesystem::exists(st)) {
        failWithCode(4, QStringLiteral("feature store absent: %1 does not exist").arg(options.featuresPath));
    }
    if (!std::filesystem::is_regular_file(st)) {
        failUnreadableStore(options.featuresPath, QStringLiteral("not a file"));
    }
    const QString lockFile = FeatureStoreLock::lockPath(options.featuresPath);
    if (lockFile.isEmpty()) {
        failWithCode(4, QStringLiteral("could not resolve the feature store at %1").arg(options.featuresPath));
    }
    FeatureStoreLock::FileLock lock(lockFile);
    if (!lock.tryLock(0)) {
        if (lock.error() == FeatureStoreLock::FileLock::Error::LockFailed) {
            failWithCode(5, QStringLiteral("feature store is busy"));
        }
        failWithCode(4, QStringLiteral("could not take the writer lock %1").arg(lockFile));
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
        failUnreadableStore(options.featuresPath, SqlUtil::fromUtf8(opened.error()));
    }
    SqliteDb &database = *opened;
    QString unsupported;
    try {
        unsupported = unsupportedSchemaCause(database);
    } catch (const std::runtime_error &error) {
        failUnreadableStore(options.featuresPath, QString::fromUtf8(error.what()));
    }
    if (!unsupported.isEmpty()) {
        failWithCode(4, QStringLiteral("feature store unsupported: %1 %2").arg(options.featuresPath, unsupported));
    }
    QStringList created;
    if (!missingStoreIndexes(database).isEmpty()) {
        SqlTransaction transaction(database, QStringLiteral("index maintenance"));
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
        const QString line = created.isEmpty()
            ? QStringLiteral("indexes up to date")
            : QStringLiteral("created: %1").arg(created.join(QStringLiteral(", ")));
        writeLine(stdout, toStdString(line));
    }
    return 0;
}

IndexesOptions parseIndexes(QStringList arguments)
{
    IndexesOptions options;
    for (int index = 0; index < arguments.size(); ++index) {
        const QString word = arguments.at(index);
        if (word == QLatin1String("--features")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("indexes --features needs a path"));
            }
            options.featuresPath = arguments.at(++index);
        } else if (word == QLatin1String("--json")) {
            options.json = true;
        } else {
            failWithCode(2, QStringLiteral("unknown indexes option \"%1\"").arg(word));
        }
    }
    // The store must already exist, so resolving the default creates no directory.
    const auto generation = StoreGeneration::process({options.featuresPath});
    if (options.featuresPath.isEmpty()) {
        options.featuresPath = generation.features(false);
    }
    return options;
}

ProviderOptions parseProviderOptions(QStringList arguments, bool queryCommand)
{
    ProviderOptions options;
    QString statePath;
    for (int index = 0; index < arguments.size(); ++index) {
        const QString word = arguments.at(index);
        if (word == QLatin1String("--features") || word == QLatin1String("--state")
            || word == QLatin1String("--provider") || word == QLatin1String("--device")
            || word == QLatin1String("--components")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("%1 needs a value").arg(word));
            }
            const QString value = arguments.at(++index);
            if (word == QLatin1String("--features")) {
                options.featuresPath = value;
            } else if (word == QLatin1String("--state")) {
                statePath = value;
            } else if (word == QLatin1String("--provider")) {
                options.providerPath = value;
            } else if (word == QLatin1String("--components")) {
                if (value != QLatin1String("full") && value != QLatin1String("audio")) {
                    failWithCode(2, QStringLiteral("--components must be full or audio"));
                }
                options.components = value;
            } else {
                if (value != QLatin1String("auto") && value != QLatin1String("cuda")
                    && value != QLatin1String("cpu")) {
                    failWithCode(2, QStringLiteral("--device must be auto, cuda, or cpu"));
                }
                options.device = value;
            }
        } else if (word == QLatin1String("--json")) {
            options.json = true;
        } else if (word == QLatin1String("--progress=jsonl")) {
            options.progress = true;
        } else if (word == QLatin1String("--force")) {
            options.force = true;
        } else if (queryCommand && !word.startsWith(QLatin1String("--")) && options.text.isEmpty()) {
            options.text = word;
        } else {
            failWithCode(2, QStringLiteral("unknown option \"%1\"").arg(word));
        }
    }
    if (options.json && options.progress) {
        failWithCode(2, QStringLiteral("accepts only one of --json and --progress=jsonl"));
    }
    if (queryCommand && options.text.trimmed().isEmpty()) {
        failWithCode(2, QStringLiteral("query needs non-empty text"));
    }
    const auto domain = queryCommand ? StoreGeneration::DomainSelection::Enabled : StoreGeneration::DomainSelection::Unavailable;
    const auto generation = StoreGeneration::process({options.featuresPath, statePath}, domain);
    if (options.featuresPath.isEmpty()) options.featuresPath = generation.features(false);
    options.statePath = statePath.isEmpty() ? generation.settings() : generation.inputFile(statePath);
    return options;
}

FeatureProvider::Resolved requireProvider(const ProviderOptions &options)
{
    const QString saved = readStateSetting(
        options.statePath, QStringLiteral("analysis.semantic.providerPath"));
    const auto provider = FeatureProvider::discover(options.providerPath, saved);
    if (!provider) {
        failWithCode(3, QStringLiteral("muzaiten-features-clap was not found or failed its capability handshake"));
    }
    return *provider;
}

int runProviderOperation(const ProviderOptions &options,
                         const QString &operation,
                         const Json &parameters,
                         bool lockStore)
{
    g_stopRequested.store(false, std::memory_order_relaxed);
    std::signal(SIGTERM, requestStop);
    std::signal(SIGINT, requestStop);
    g_progressJsonl = options.progress;
    g_progressRequestId = QString::fromStdString(muzaiten::native::randomUuidV4());
    std::optional<FeatureStoreLock::FileLock> lock;
    if (lockStore) {
        const QString lockFile = FeatureStoreLock::lockPath(options.featuresPath);
        if (lockFile.isEmpty() || !FeatureStoreLock::prepareDirectory(options.featuresPath)) {
            failWithCode(4, QStringLiteral("could not prepare the feature store at %1").arg(options.featuresPath));
        }
        lock.emplace(lockFile);
        if (!lock->tryLock(0)) {
            failWithCode(5, QStringLiteral("feature store is busy"));
        }
    }
    // Interactive queries skip the capabilities handshake: it doubles the
    // provider process count for an operation whose result is provenance-
    // checked downstream anyway. When the trusted candidate fails, fall back
    // to full discovery once in case a later candidate is the working one.
    const bool fastResolve = operation == QLatin1String("query");
    const int timeoutMs = fastResolve ? kProcessTimeoutMs : 0;
    const QJsonObject qParams = nativeToQJson(parameters);
    FeatureProvider::Resolved provider;
    FeatureProvider::Invocation invocation;
    if (fastResolve) {
        const auto trusted = FeatureProvider::resolveTrusted(
            options.providerPath,
            readStateSetting(options.statePath, QStringLiteral("analysis.semantic.providerPath")));
        if (trusted) {
            provider = *trusted;
            invocation = FeatureProvider::invoke(
                provider.path, operation, qParams, options.progress, stopRequested, timeoutMs);
        }
        if (!trusted || invocation.exitCode != 0) {
            const QString trustedPath = trusted ? trusted->path : QString();
            const FeatureProvider::Resolved discovered = requireProvider(options);
            const std::string discoveredCanon = canonicalPathOrAbsolute(discovered.path);
            const std::string trustedCanon = trustedPath.isEmpty() ? std::string{} : canonicalPathOrAbsolute(trustedPath);
            if (discoveredCanon != trustedCanon) {
                provider = discovered;
                invocation = FeatureProvider::invoke(
                    provider.path, operation, qParams, options.progress, stopRequested, timeoutMs);
            }
        }
    } else {
        provider = requireProvider(options);
        invocation = FeatureProvider::invoke(
            provider.path, operation, qParams, options.progress, stopRequested, timeoutMs);
    }
    if (invocation.exitCode != 0) {
        failWithCode(providerFailureCode(invocation),
                     QStringLiteral("provider %1 failed (%2): %3")
                         .arg(operation, invocation.errorCode, invocation.errorMessage));
    }
    Json result = qJsonToNative(invocation.result);
    result["provider_path"] = toStdString(provider.path);
    result["provider_source"] = toStdString(provider.source);
    emitTerminalResult(result, options.json, options.progress);
    return 0;
}

int runModelDownload(const ProviderOptions &options)
{
    // "audio" skips the ~500 MB text tower: radio and the analysis scan only
    // need the audio graph; free-text semantic queries need the full bundle.
    return runProviderOperation(options, QStringLiteral("model-download"),
                                Json{{"components", toStdString(options.components)}}, false);
}

int runQuery(const ProviderOptions &options)
{
    return runProviderOperation(
        options,
        QStringLiteral("query"),
        Json{{"text", toStdString(options.text)}, {"device", toStdString(options.device)}},
        false);
}

int runNeighbors(const ProviderOptions &options)
{
    if (!options.force) {
        failWithCode(2, QStringLiteral("neighbors requires --force"));
    }
    return runProviderOperation(
        options,
        QStringLiteral("neighbors"),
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
        "        [--stage identity|features|all]\n"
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
        "neighbors --force [--features PATH] [--state PATH] [--provider PATH] [--json|--progress=jsonl]\n",
        stderr);
}

Stage parseStage(const QString &value)
{
    if (value == QLatin1String("identity")) {
        return Stage::Identity;
    }
    if (value == QLatin1String("features")) {
        return Stage::Features;
    }
    if (value == QLatin1String("all")) {
        return Stage::All;
    }
    failWithCode(2, QStringLiteral("--stage must be identity, features, or all"));
}

Power parsePower(const QString &value)
{
    if (value == QLatin1String("background")) {
        return Power::Background;
    }
    if (value == QLatin1String("balanced")) {
        return Power::Balanced;
    }
    if (value == QLatin1String("turbo")) {
        return Power::Turbo;
    }
    failWithCode(2, QStringLiteral("--power must be background, balanced, or turbo"));
}

RefreshOptions parseRefresh(QStringList arguments)
{
    RefreshOptions options;
    QString libraryPath, statePath;
    for (int index = 0; index < arguments.size(); ++index) {
        const QString word = arguments.at(index);
        if (word == QLatin1String("--library")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --library needs a path"));
            }
            libraryPath = arguments.at(++index);
        } else if (word == QLatin1String("--features")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --features needs a path"));
            }
            options.featuresPath = arguments.at(++index);
        } else if (word == QLatin1String("--state")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --state needs a path"));
            }
            statePath = arguments.at(++index);
        } else if (word == QLatin1String("--provider")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --provider needs a path"));
            }
            options.providerPath = arguments.at(++index);
        } else if (word == QLatin1String("--limit")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --limit needs a positive integer"));
            }
            bool ok = false;
            options.limit = arguments.at(++index).toInt(&ok);
            if (!ok || options.limit <= 0) {
                failWithCode(2, QStringLiteral("refresh --limit needs a positive integer"));
            }
        } else if (word == QLatin1String("--jobs")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --jobs needs a positive integer"));
            }
            bool ok = false;
            options.jobs = arguments.at(++index).toInt(&ok);
            if (!ok || options.jobs <= 0) {
                failWithCode(2, QStringLiteral("refresh --jobs needs a positive integer"));
            }
        } else if (word == QLatin1String("--staging-bytes")) {
            const QString message = QStringLiteral(
                "refresh --staging-bytes needs a byte count such as 256M (0 disables staging)");
            if (index + 1 >= arguments.size()) {
                failWithCode(2, message);
            }
            const std::optional<qint64> bytes = parseByteSize(arguments.at(++index));
            if (!bytes) {
                failWithCode(2, message);
            }
            options.stagingBytes = *bytes;
        } else if (word == QLatin1String("--decode-budget")) {
            const QString message = QStringLiteral(
                "refresh --decode-budget needs a byte count such as 2G (0 disables the budget)");
            if (index + 1 >= arguments.size()) {
                failWithCode(2, message);
            }
            const std::optional<qint64> bytes = parseByteSize(arguments.at(++index));
            if (!bytes) {
                failWithCode(2, message);
            }
            options.decodeBudgetBytes = *bytes;
        } else if (word == QLatin1String("--decode-ceiling")) {
            const QString message = QStringLiteral("refresh --decode-ceiling needs a positive byte count such as 2G");
            if (index + 1 >= arguments.size()) {
                failWithCode(2, message);
            }
            const std::optional<qint64> bytes = parseByteSize(arguments.at(++index));
            if (!bytes || *bytes <= 0) {
                failWithCode(2, message);
            }
            options.decodeCeilingBytes = *bytes;
        } else if (word == QLatin1String("--semantic-decode-workers")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --semantic-decode-workers needs a positive integer"));
            }
            bool ok = false;
            const int workers = arguments.at(++index).toInt(&ok);
            if (!ok || workers <= 0) {
                failWithCode(2, QStringLiteral("refresh --semantic-decode-workers needs a positive integer"));
            }
            options.semanticDecodeWorkers = workers;
        } else if (word == QLatin1String("--stage")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --stage needs a value"));
            }
            options.stage = parseStage(arguments.at(++index));
        } else if (word == QLatin1String("--power")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("refresh --power needs a value"));
            }
            options.power = parsePower(arguments.at(++index));
        } else if (word == QLatin1String("--json")) {
            options.json = true;
        } else if (word == QLatin1String("--progress=jsonl")) {
            options.progress = true;
        } else if (word == QLatin1String("--semantic")) {
            options.semantic = true;
        } else if (word == QLatin1String("--no-semantic")) {
            options.semantic = false;
        } else if (word == QLatin1String("--verbose")) {
            options.verbose = true;
        } else {
            failWithCode(2, QStringLiteral("unknown refresh option \"%1\"").arg(word));
        }
    }
    if (options.json && options.progress) {
        failWithCode(2, QStringLiteral("refresh accepts only one of --json and --progress=jsonl"));
    }
    const auto generation = StoreGeneration::process({options.featuresPath, libraryPath, statePath}, StoreGeneration::DomainSelection::Unavailable);
    if (options.featuresPath.isEmpty()) options.featuresPath = generation.features();
    options.libraryPath = libraryPath.isEmpty() ? generation.library() : generation.inputFile(libraryPath);
    options.statePath = statePath.isEmpty() ? generation.settings() : generation.inputFile(statePath);
    return options;
}

StatusOptions parseStatus(QStringList arguments, bool semanticOnlyAllowed)
{
    StatusOptions options;
    QString statePath;
    bool featuresGiven = false;
    for (int index = 0; index < arguments.size(); ++index) {
        const QString word = arguments.at(index);
        if (word == QLatin1String("--features")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("status --features needs a path"));
            }
            options.featuresPath = arguments.at(++index);
            featuresGiven = true;
        } else if (word == QLatin1String("--json")) {
            options.json = true;
        } else if (word == QLatin1String("--semantic-only") && semanticOnlyAllowed) {
            options.semanticOnly = true;
        } else if (word == QLatin1String("--state")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("status --state needs a path"));
            }
            statePath = arguments.at(++index);
        } else if (word == QLatin1String("--provider")) {
            if (index + 1 >= arguments.size()) {
                failWithCode(2, QStringLiteral("status --provider needs a path"));
            }
            options.providerPath = arguments.at(++index);
        } else {
            failWithCode(2, QStringLiteral("unknown status option \"%1\"").arg(word));
        }
    }
    if (options.semanticOnly && featuresGiven) {
        failWithCode(2, QStringLiteral("status --semantic-only does not read a feature store; omit --features"));
    }
    // Diagnostics only read, so resolving their defaults creates no directory.
    const auto generation = StoreGeneration::process({options.featuresPath, statePath}, StoreGeneration::DomainSelection::Unavailable);
    if (options.featuresPath.isEmpty() && !options.semanticOnly) {
        options.featuresPath = generation.features(false);
    }
    options.statePath = statePath.isEmpty() ? generation.settings(false) : generation.inputFile(statePath);
    return options;
}

} // namespace

int runFeatures(int argc, char **argv)
{
    muzaiten::AllocatorTuning::configureProcess();
    QStringList arguments;
    arguments.reserve(std::max(0, argc - 1));
    for (int i = 1; i < argc; ++i) {
        arguments.push_back(QString::fromLocal8Bit(argv[i]));
    }
    // Answered from the compiled-in build identity before any store, state or
    // provider path is resolved.
    if (arguments.size() == 1 && arguments.first() == QLatin1String("--version")) {
        std::printf("muzaiten features %s\n", muzaiten::buildVersion);
        return 0;
    }
    if (arguments.isEmpty()) {
        printUsage();
        return 2;
    }

    const QString command = arguments.takeFirst();
    try {
        if (command == QLatin1String("refresh")) {
            return runRefresh(parseRefresh(arguments));
        }
        if (command == QLatin1String("pack")) {
            FeaturesPack::run(arguments);
            return 0;
        }
        if (command == QLatin1String("status")) {
            return runStatus(parseStatus(arguments, true));
        }
        if (command == QLatin1String("doctor")) {
            return runStatus(parseStatus(arguments, false));
        }
        if (command == QLatin1String("indexes")) {
            return runIndexes(parseIndexes(arguments));
        }
        if (command == QLatin1String("model")) {
            if (arguments.isEmpty() || arguments.takeFirst() != QLatin1String("download")) {
                failWithCode(2, QStringLiteral("model requires the download subcommand"));
            }
            return runModelDownload(parseProviderOptions(arguments, false));
        }
        if (command == QLatin1String("query")) {
            return runQuery(parseProviderOptions(arguments, true));
        }
        if (command == QLatin1String("neighbors")) {
            return runNeighbors(parseProviderOptions(arguments, false));
        }
        if (command == QLatin1String("--help") || command == QLatin1String("-h")) {
            printUsage();
            return 0;
        }
        failWithCode(2, QStringLiteral("unknown command \"%1\"").arg(command));
    } catch (const FeaturesPack::Error &error) {
        std::fprintf(stderr, "muzaiten features: %s\n", error.what());
        return error.code();
    } catch (const CommandError &error) {
        std::fprintf(stderr, "muzaiten features: %s\n", error.what());
        return error.code();
    } catch (const StoreGeneration::Refusal &error) {
        const QString suffix = error.path.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(error.path);
        std::fprintf(stderr, "muzaiten features: %s%s\n", error.what(), qPrintable(suffix));
        return 2;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "muzaiten features: %s\n", error.what());
        return 4;
    }
}
