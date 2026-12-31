#include "features/FeatureStoreProvenance.h"

#include "db/SqlUtil.h"
#include "features/AnalysisSource.h"
#include "features/FeatureStoreLock.h"
#include "indexer/DspVersion.h"
#include "native/SqliteDb.h"

#include <charconv>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

namespace FeatureStoreProvenance {
namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteTransaction;

std::expected<SqliteDb, std::string> openDb(const std::string &path, bool readOnly)
{
    SqliteOpenOptions opts;
    opts.readOnly = readOnly;
    opts.createIfMissing = !readOnly;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = readOnly ? 1500 : 5000;
    return SqliteDb::open(std::filesystem::path(path), opts);
}

std::string metaValue(const SqliteDb &db, const char *key)
{
    auto stmt = db.prepare("SELECT value FROM meta WHERE key = ?;");
    if (!stmt) return {};
    stmt->bind(1, key);
    auto row = stmt->step();
    if (!row || !*row) return {};
    return SqlUtil::columnString(*stmt, 0);
}

std::int64_t scalarCount(const SqliteDb &db, std::string_view sql)
{
    auto stmt = db.prepare(sql);
    if (!stmt) return 0;
    auto row = stmt->step();
    if (!row || !*row) return 0;
    return stmt->columnInt64(0);
}

int parseIntOrZero(std::string_view sv)
{
    int value = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return (ec == std::errc{} && ptr == sv.data() + sv.size()) ? value : 0;
}

enum class Eligibility {
    NotNeeded,
    NativeStore,
    AlreadyBackfilled,
    Eligible,
};

Eligibility inspectEligibility(const SqliteDb &db)
{
    if (!db.hasTable("meta") || !db.hasTable("files")) {
        return Eligibility::NotNeeded;
    }
    const int schema = parseIntOrZero(metaValue(db, "schema_version"));
    if (schema < 5) {
        return Eligibility::NotNeeded;
    }
    if (metaValue(db, "provenance_native") == "1") {
        return Eligibility::NativeStore;
    }
    if (metaValue(db, "provenance_backfill_v1") == "1") {
        return Eligibility::AlreadyBackfilled;
    }
    if (db.hasTable("analysis_file_sources")
        && scalarCount(db, "SELECT COUNT(*) FROM analysis_file_sources;") > 0) {
        return Eligibility::AlreadyBackfilled;
    }
    if (scalarCount(db, "SELECT COUNT(*) FROM files WHERE status = 'ok';") <= 0) {
        return Eligibility::NotNeeded;
    }
    return Eligibility::Eligible;
}

bool execSql(SqliteDb &db, std::string_view sql, std::string *errorOut)
{
    auto res = db.exec(sql);
    if (!res) {
        if (errorOut) *errorOut = res.error();
        return false;
    }
    return true;
}

} // namespace

bool needsBackfill(const std::string &featuresPath)
{
    std::error_code ec;
    if (featuresPath.empty() || !std::filesystem::exists(std::filesystem::path(featuresPath), ec)) return false;
    auto opened = openDb(featuresPath, /*readOnly=*/true);
    if (!opened) return false;
    (void)opened->exec("PRAGMA query_only=ON;");
    (void)opened->exec("PRAGMA mmap_size=0;");
    return inspectEligibility(*opened) == Eligibility::Eligible;
}

BackfillResult backfill(const std::string &featuresPath, const std::vector<WitnessEntry> &witnesses)
{
    BackfillResult result;
    std::error_code ec;
    if (featuresPath.empty() || !std::filesystem::exists(std::filesystem::path(featuresPath), ec)) return result;

    const std::string lockFile = FeatureStoreLock::lockPath(featuresPath);
    if (lockFile.empty()) {
        result.error = "Could not resolve feature store lock path";
        return result;
    }
    FeatureStoreLock::FileLock lock(lockFile);
    if (!lock.tryLock(0)) {
        result.lockBusy = true;
        return result;
    }

    auto opened = openDb(featuresPath, /*readOnly=*/false);
    if (!opened) {
        result.error = opened.error();
        return result;
    }
    SqliteDb &db = *opened;
    (void)execSql(db, "PRAGMA busy_timeout=5000;", nullptr);
    (void)execSql(db, "PRAGMA synchronous=NORMAL;", nullptr);
    (void)execSql(db, "PRAGMA mmap_size=0;", nullptr);

    const Eligibility eligibility = inspectEligibility(db);
    if (eligibility == Eligibility::NativeStore) {
        result.skippedNative = true;
        return result;
    }
    if (eligibility == Eligibility::AlreadyBackfilled) {
        result.skippedAlreadyDone = true;
        return result;
    }
    if (eligibility != Eligibility::Eligible) {
        return result;
    }

    result.attempted = true;

    std::unordered_map<std::string, ScanReadWitness> byPath;
    byPath.reserve(witnesses.size());
    for (const WitnessEntry &entry : witnesses) {
        if (!entry.path.empty()) {
            byPath[entry.path] = entry.witness;
        }
    }

    auto tx = SqliteTransaction::begin(db, SqliteTransaction::Mode::Deferred);
    if (!tx) {
        result.error = tx.error();
        return result;
    }

    const auto rollback = [&] {
        (void)tx->rollback();
        return result;
    };

    // Ensure provenance tables exist with identical schemas to FeaturesMain / features-clap.
    if (!execSql(db,
            "CREATE TABLE IF NOT EXISTS analysis_file_sources("
            " path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT);",
            &result.error)
        || !execSql(db,
            "CREATE INDEX IF NOT EXISTS idx_analysis_source_key ON analysis_file_sources(content_key);",
            &result.error)
        || !execSql(db,
            "CREATE TABLE IF NOT EXISTS analysis_scalar_adoptions("
            " content_group_id INTEGER PRIMARY KEY, path TEXT NOT NULL, file_version TEXT NOT NULL);",
            &result.error)
        || !execSql(db,
            "CREATE TABLE IF NOT EXISTS analysis_embedding_sources("
            " content_group_id INTEGER NOT NULL, generation_id INTEGER NOT NULL,"
            " path TEXT NOT NULL, file_version TEXT NOT NULL, content_key TEXT,"
            " PRIMARY KEY(content_group_id, generation_id));",
            &result.error)
        || !execSql(db,
            "CREATE TABLE IF NOT EXISTS analysis_neighbor_graph(generation_id INTEGER PRIMARY KEY);",
            &result.error)) {
        return rollback();
    }

    // Load fresh per-file scalars set if file_features exists.
    std::unordered_set<std::string> freshFileFeatures;
    if (db.hasTable("file_features")) {
        if (auto ff = db.prepare("SELECT path FROM file_features WHERE version = ? AND extractor = 'muzaiten-dsp';")) {
            ff->bind(1, std::string_view(Dsp::kDspVersion));
            while (auto row = ff->step()) {
                if (!*row) break;
                freshFileFeatures.insert(SqlUtil::columnString(*ff, 0));
            }
        }
    }

    // Load fresh group features set.
    std::unordered_set<std::int64_t> freshGroupFeatures;
    if (db.hasTable("features")) {
        if (auto gf = db.prepare("SELECT content_group_id FROM features WHERE version = ? AND extractor = 'muzaiten-dsp';")) {
            gf->bind(1, std::string_view(Dsp::kDspVersion));
            while (auto row = gf->step()) {
                if (!*row) break;
                freshGroupFeatures.insert(gf->columnInt64(0));
            }
        }
    }

    // Track each group's MIN(path) representative and matched version.
    std::unordered_map<std::int64_t, std::string> groupRepPath;
    std::unordered_map<std::string, std::string> matchedVersionByPath;
    auto insertSource = db.prepare(
        "INSERT OR REPLACE INTO analysis_file_sources(path, file_version, content_key, scalar_version)"
        " VALUES(?, ?, NULL, ?);");
    if (!insertSource) {
        result.error = insertSource.error();
        return rollback();
    }

    auto scanFiles = db.prepare(
        "SELECT path, mtime, size, content_group_id FROM files WHERE status = 'ok' ORDER BY path;");
    if (!scanFiles) {
        result.error = scanFiles.error();
        return rollback();
    }
    const std::string_view expectedDsp(Dsp::kDspVersion);
    while (true) {
        auto row = scanFiles->step();
        if (!row) {
            result.error = row.error();
            return rollback();
        }
        if (!*row) break;
        const std::string path = SqlUtil::columnString(*scanFiles, 0);
        const std::int64_t mtime = scanFiles->columnInt64(1);
        const std::int64_t size = scanFiles->columnInt64(2);
        const bool hasGroup = !scanFiles->columnIsNull(3);
        const std::int64_t groupId = hasGroup ? scanFiles->columnInt64(3) : -1;
        if (hasGroup && !groupRepPath.contains(groupId)) {
            // Query is ORDER BY path, so the first ok row per group is MIN(path).
            groupRepPath[groupId] = path;
        }
        const auto it = byPath.find(path);
        if (it == byPath.end()) continue;
        const ScanReadWitness &witness = it->second;
        if (witness.signature.size != size || witness.signature.mtimeSeconds != mtime) continue;

        const std::string version = AnalysisSource::version(witness);
        const bool hasFileScalar = freshFileFeatures.contains(path);
        insertSource->resetAndClear();
        SqlUtil::bindText(*insertSource, 1, path);
        SqlUtil::bindText(*insertSource, 2, version);
        if (hasFileScalar) {
            insertSource->bind(3, expectedDsp);
        } else {
            insertSource->bindNull(3);
        }
        if (auto res = insertSource->exec(); !res) {
            result.error = res.error();
            return rollback();
        }
        matchedVersionByPath[path] = version;
        ++result.matchedFiles;
        if (hasFileScalar) ++result.matchedScalars;
    }
    scanFiles->reset();
    insertSource->reset();

    // Backfill analysis_scalar_adoptions for groups whose representative matched
    // and whose group features row is fresh but lacks a matching file_features row.
    if (!freshGroupFeatures.empty()) {
        auto insertAdoption = db.prepare(
            "INSERT OR REPLACE INTO analysis_scalar_adoptions(content_group_id, path, file_version)"
            " VALUES(?, ?, ?);");
        if (!insertAdoption) {
            result.error = insertAdoption.error();
            return rollback();
        }
        for (const auto &[groupId, repPath] : groupRepPath) {
            if (!freshGroupFeatures.contains(groupId) || freshFileFeatures.contains(repPath)) continue;
            const auto verIt = matchedVersionByPath.find(repPath);
            if (verIt == matchedVersionByPath.end()) continue;
            insertAdoption->resetAndClear();
            insertAdoption->bind(1, groupId);
            SqlUtil::bindText(*insertAdoption, 2, repPath);
            SqlUtil::bindText(*insertAdoption, 3, verIt->second);
            if (auto res = insertAdoption->exec(); !res) {
                result.error = res.error();
                return rollback();
            }
            ++result.matchedScalars;
        }
    }

    // Backfill analysis_embedding_sources & analysis_neighbor_graph for the
    // active valid semantic generation.
    std::int64_t activeGenId = -1;
    if (db.hasTable("semantic_generations") && db.hasTable("embeddings")) {
        if (auto genQ = db.prepare(
                "SELECT id FROM semantic_generations WHERE active <> 0"
                " AND length(checkpoint_sha256) = 64 AND feature_revision <> 'unknown'"
                " ORDER BY id DESC LIMIT 1;")) {
            if (auto row = genQ->step(); row && *row) {
                activeGenId = genQ->columnInt64(0);
            }
        }
    }
    if (activeGenId >= 0) {
        auto insertEmb = db.prepare(
            "INSERT OR REPLACE INTO analysis_embedding_sources"
            "(content_group_id, generation_id, path, file_version, content_key)"
            " VALUES(?, ?, ?, ?, NULL);");
        if (!insertEmb) {
            result.error = insertEmb.error();
            return rollback();
        }
        auto embQ = db.prepare("SELECT content_group_id FROM embeddings WHERE generation_id = ?;");
        if (!embQ) {
            result.error = embQ.error();
            return rollback();
        }
        embQ->bind(1, activeGenId);
        while (true) {
            auto row = embQ->step();
            if (!row) {
                result.error = row.error();
                return rollback();
            }
            if (!*row) break;
            const std::int64_t groupId = embQ->columnInt64(0);
            const auto repIt = groupRepPath.find(groupId);
            if (repIt == groupRepPath.end()) continue;
            const auto verIt = matchedVersionByPath.find(repIt->second);
            if (verIt == matchedVersionByPath.end()) continue;
            insertEmb->resetAndClear();
            insertEmb->bind(1, groupId);
            insertEmb->bind(2, activeGenId);
            SqlUtil::bindText(*insertEmb, 3, repIt->second);
            SqlUtil::bindText(*insertEmb, 4, verIt->second);
            if (auto res = insertEmb->exec(); !res) {
                result.error = res.error();
                return rollback();
            }
            ++result.matchedEmbeddings;
        }
        embQ->reset();
        insertEmb->reset();
        if (result.matchedEmbeddings > 0 && db.hasTable("track_neighbors")) {
            auto hasNeighbors = db.prepare(
                "SELECT 1 FROM track_neighbors WHERE generation_id = ?"
                " AND algorithm_revision = 'cosine-blockwise-v1' LIMIT 1;");
            if (hasNeighbors) {
                hasNeighbors->bind(1, activeGenId);
                if (auto row = hasNeighbors->step(); row && *row) {
                    hasNeighbors->reset();
                    auto insertGraph = db.prepare(
                        "INSERT OR REPLACE INTO analysis_neighbor_graph(generation_id) VALUES(?);");
                    if (!insertGraph) {
                        result.error = insertGraph.error();
                        return rollback();
                    }
                    insertGraph->bind(1, activeGenId);
                    if (auto res = insertGraph->exec(); !res) {
                        result.error = res.error();
                        return rollback();
                    }
                    result.matchedNeighborGraph = true;
                }
            }
        }
    }

    if (!execSql(db,
            "INSERT INTO meta(key, value) VALUES('provenance_backfill_v1', '1')"
            " ON CONFLICT(key) DO UPDATE SET value = '1';",
            &result.error)) {
        return rollback();
    }

    if (auto committed = tx->commit(); !committed) {
        result.error = committed.error();
        return rollback();
    }

    // The upgrade writes a row for every file, and a passive checkpoint keeps
    // the log at that size. Truncating it succeeds only while no reader holds a
    // snapshot, so it is tried without waiting and may fail.
    (void)execSql(db, "PRAGMA busy_timeout=0;", nullptr);
    bool truncated = false;
    if (auto checkpoint = db.prepare("PRAGMA wal_checkpoint(TRUNCATE);")) {
        const auto row = checkpoint->step();
        truncated = row && *row && checkpoint->columnInt(0) == 0;
    }
    if (!truncated) (void)execSql(db, "PRAGMA wal_checkpoint(PASSIVE);", nullptr);
    return result;
}

} // namespace FeatureStoreProvenance
