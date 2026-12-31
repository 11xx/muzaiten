#include "features/FeatureStore.h"

#include "app/AppPaths.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"
#include "features/AnalysisSource.h"
#include "features/DspVersion.h"
#include "features/FeatureStoreIndexes.h"
#include "native/BinaryStream.h"
#include "native/Log.h"
#include "projections/FeaturesProjection.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteStmt;

std::string_view formatWitnessVersionUtf8(const ScanReadWitness &witness, char *buf, std::size_t cap) noexcept
{
    if (!witness.signature.mtimeNanoseconds) return {};
    char *p = buf;
    char *const end = buf + cap;
    const auto appendNum = [&](auto val) -> bool {
        const auto res = std::to_chars(p, end, val);
        if (res.ec != std::errc{}) return false;
        p = res.ptr;
        return true;
    };
    const auto appendColon = [&]() -> bool {
        if (p >= end) return false;
        *p++ = ':';
        return true;
    };
    if (!appendNum(witness.signature.size) || !appendColon()
        || !appendNum(witness.signature.mtimeSeconds) || !appendColon()
        || !appendNum(*witness.signature.mtimeNanoseconds) || !appendColon()
        || !appendNum(witness.device) || !appendColon()
        || !appendNum(witness.inode) || !appendColon()
        || !appendNum(witness.ctimeSeconds) || !appendColon()
        || !appendNum(witness.ctimeNanoseconds)) {
        return {};
    }
    return std::string_view(buf, static_cast<std::size_t>(p - buf));
}

constexpr int kMinSupportedSchemaVersion = 1;
constexpr int kMaxSupportedSchemaVersion = FeatureStore::maximumSchemaVersion;
constexpr std::size_t kMaxSqlBindings = 500;

bool isSupportedSchemaVersion(int version)
{
    return version >= kMinSupportedSchemaVersion && version <= kMaxSupportedSchemaVersion;
}

bool parseIntStrict(std::string_view sv, int &out)
{
    if (sv.empty()) return false;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}

std::string placeholders(std::size_t count)
{
    return SqlUtil::sqlPlaceholders(count);
}

FeatureStore::Scalars scalarsFromStmt(const SqliteStmt &stmt, int firstColumn)
{
    FeatureStore::Scalars scalars;
    scalars.valid = true;
    if (!stmt.columnIsNull(firstColumn)) {
        scalars.tempoBpm = stmt.columnDouble(firstColumn);
    }
    if (!stmt.columnIsNull(firstColumn + 1)) {
        scalars.loudness = stmt.columnDouble(firstColumn + 1);
    }
    if (!stmt.columnIsNull(firstColumn + 2)) {
        scalars.energy = stmt.columnDouble(firstColumn + 2);
    }
    if (!stmt.columnIsNull(firstColumn + 3)) {
        scalars.brightness = stmt.columnDouble(firstColumn + 3);
    }
    return scalars;
}

std::string scalarColumnList(int schemaVersion, bool includeGroupId)
{
    std::string out;
    if (includeGroupId) {
        out = "content_group_id, ";
    }
    if (schemaVersion >= 3) {
        out += "tempo_bpm, loudness_lufs, energy, spectral_centroid_mean_hz";
    } else {
        out += "tempo_bpm, loudness, energy, brightness";
    }
    return out;
}

std::vector<float> embeddingFromBlob(std::span<const std::uint8_t> blob, int dim)
{
    if (dim <= 0 || blob.size() != static_cast<std::size_t>(dim) * sizeof(float)) {
        return {};
    }

    std::vector<float> vector;
    vector.reserve(static_cast<std::size_t>(dim));
    const auto *data = blob.data();
    for (int i = 0; i < dim; ++i) {
        const std::uint32_t raw = muzaiten::native::readLe32(data + static_cast<std::size_t>(i) * sizeof(std::uint32_t));
        float value = 0.0F;
        static_assert(sizeof(value) == sizeof(raw));
        std::memcpy(&value, &raw, sizeof(value));
        if (!std::isfinite(value)) {
            return {};
        }
        vector.push_back(value);
    }
    return vector;
}

std::int64_t scalarCount(const SqliteDb &database, std::string_view sql)
{
    auto stmt = SqlUtil::prepare(database, sql);
    if (!stmt || !SqlUtil::step(*stmt)) {
        return 0;
    }
    return stmt->columnInt64(0);
}

bool hasTable(const SqliteDb &database, std::string_view table)
{
    return database.hasTable(table);
}

std::string metaValue(const SqliteDb &database, std::string_view key)
{
    auto stmt = SqlUtil::prepare(database, "SELECT value FROM meta WHERE key = ?;");
    if (!stmt) {
        return {};
    }
    stmt->bind(1, key);
    if (!SqlUtil::step(*stmt)) {
        return {};
    }
    return SqlUtil::columnString(*stmt, 0);
}

// A group may keep its ID while its representative changes. Match the
// representative of the current analysis snapshot before consuming a row.
std::string representativeJoin(std::string_view group)
{
    return " JOIN files rep ON rep.path = (SELECT MIN(path) FROM files"
           " WHERE status = 'ok' AND content_group_id = " + std::string(group) + ")"
           " JOIN analysis_file_sources source ON source.path = rep.path";
}

SqliteOpenOptions readOnlyOptions()
{
    SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    return opts;
}

} // namespace

FeatureStore::FeatureStore(const std::string &path)
{
    std::error_code ec;
    const std::filesystem::path fsPath(path);
    if (!std::filesystem::exists(fsPath, ec)) {
        return;
    }

    auto opened = SqliteDb::open(fsPath, readOnlyOptions());
    if (!opened) {
        muzaiten::native::logWarnf("FeatureStore: failed to open %s read-only: %s",
                                   path.c_str(), opened.error().c_str());
        close();
        return;
    }
    m_db = std::move(*opened);

    (void)SqlUtil::exec(m_db,
        "PRAGMA query_only=ON;"
        "PRAGMA cache_size=-4096;"
        "PRAGMA mmap_size=0;");

    auto versionQuery = SqlUtil::prepare(m_db, "SELECT value FROM meta WHERE key = 'schema_version';");
    if (!versionQuery || !SqlUtil::step(*versionQuery)) {
        muzaiten::native::logWarnf("FeatureStore: %s has no readable schema_version", path.c_str());
        close();
        return;
    }

    const std::string versionText = SqlUtil::columnString(*versionQuery, 0);
    int version = -1;
    const bool ok = parseIntStrict(versionText, version);
    versionQuery.reset();
    if (!ok || !isSupportedSchemaVersion(version)) {
        muzaiten::native::logWarnf("FeatureStore: unsupported features.sqlite schema %s at %s (supported %d..%d)",
                                   versionText.c_str(), path.c_str(),
                                   kMinSupportedSchemaVersion, kMaxSupportedSchemaVersion);
        close();
        return;
    }
    m_schemaVersion = version;
    attachMappedProjection(/*qualifiedMode=*/false);
}

std::unique_ptr<FeatureStore> FeatureStore::closed()
{
    return std::unique_ptr<FeatureStore>(new FeatureStore());
}

std::string FeatureStore::databasePath() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::databasePath");
    return m_db.isOpen() ? m_db.path().string() : std::string{};
}

std::shared_ptr<const muzaiten::projections::FeaturesProjection> FeatureStore::mappedProjection() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::mappedProjection");
    return m_projection;
}

void FeatureStore::attachMappedProjection(bool qualifiedMode)
{
    m_projection.reset();
    if (!isOpen()) return;
    const std::string dbPath = m_db.path().string();
    const std::string cacheDir = AppPaths::resolveProfile().cache;
    const std::string idxPath = muzaiten::projections::FeaturesProjection::defaultIndexPath(dbPath, cacheDir);
    if (idxPath.empty()) return;
    m_projection = muzaiten::projections::FeaturesProjection::open(dbPath, idxPath, qualifiedMode);
}

void FeatureStore::releaseCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::releaseCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }
    (void)m_db.exec("PRAGMA shrink_memory;");
}

std::unique_ptr<FeatureStore> FeatureStore::openInspected(const std::string &path, std::string *error)
{
    auto store = std::unique_ptr<FeatureStore>(new FeatureStore());
    auto opened = SqliteDb::open(std::filesystem::path(path), readOnlyOptions());
    if (!opened) {
        if (error != nullptr) *error = opened.error();
        store->close();
        return store;
    }
    store->m_db = std::move(*opened);

    std::string inspectError;
    {
        (void)SqlUtil::exec(store->m_db, "PRAGMA query_only=ON;");

        std::unordered_set<std::string> tables;
        if (auto stmt = SqlUtil::prepare(store->m_db, "SELECT name FROM sqlite_master WHERE type = 'table';", &inspectError)) {
            bool hadError = false;
            while (SqlUtil::stepChecked(*stmt, &hadError, &inspectError)) {
                tables.insert(SqlUtil::columnString(*stmt, 0));
            }
        }
        if (inspectError.empty() && !tables.empty()) {
            if (tables.contains("meta")) {
                if (auto versionQuery = SqlUtil::prepare(store->m_db, "SELECT value FROM meta WHERE key = 'schema_version';", &inspectError)) {
                    bool hadError = false;
                    if (SqlUtil::stepChecked(*versionQuery, &hadError, &inspectError) && !versionQuery->columnIsNull(0)) {
                        std::string_view sv = versionQuery->columnTextView(0);
                        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
                            sv.remove_prefix(1);
                        }
                        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
                            sv.remove_suffix(1);
                        }
                        int version = -1;
                        if (!parseIntStrict(sv, version) || version < 0) {
                            inspectError = "Invalid schema version metadata";
                        } else if (version > maximumSchemaVersion) {
                            inspectError = "Unsupported schema version " + std::to_string(version)
                                + " (maximum supported: " + std::to_string(maximumSchemaVersion) + ")";
                        } else if (isSupportedSchemaVersion(version)) {
                            store->m_schemaVersion = version;
                        }
                    }
                }
            }
            if (inspectError.empty()) {
                if (!tables.contains("files")) {
                    inspectError = "Unrecognized database schema";
                } else {
                    (void)SqlUtil::exec(store->m_db, "SELECT path, status FROM files LIMIT 0;", &inspectError);
                }
            }
        }
    }
    if (error != nullptr) *error = inspectError;
    if (!inspectError.empty() || !isSupportedSchemaVersion(store->m_schemaVersion)) {
        store->close();
    }
    return store;
}

std::unique_ptr<FeatureStore> FeatureStore::forSelectedFiles(const std::vector<SelectedFile> &files) const
{
    auto view = std::make_unique<FeatureStore>(databasePath());
    auto &paths = view->m_selected.emplace();
    if (!view->isOpen() || view->m_schemaVersion != maximumSchemaVersion
        || !hasTable(view->m_db, "analysis_file_sources") || !view->m_db.exec("BEGIN;")) return view;
    view->m_hasTransaction = true;
    view->attachMappedProjection(/*qualifiedMode=*/true);

    std::int64_t budget = 4 * AnalysisSource::maxFileBytes;

    // Fast path 1: zero-copy mapped features.idx (qualified). Matches captured
    // Core witnesses in memory with zero upfront lstat() calls and zero SQL
    // queries; live lstat() is verified lazily per consumed path via
    // selectedPathCurrent().
    if (view->m_projection && view->m_projection->qualified()) {
        const auto &proj = *view->m_projection;
        const bool matchMoves = proj.hasContentKeys();
        paths.byPath.reserve(files.size());
        paths.witnessed.reserve(files.size());
        paths.byGroup.reserve(files.size());
        char versionBuf[192];
        for (const auto &file : files) {
            const std::string_view capturedVersion = formatWitnessVersionUtf8(file.captured, versionBuf, sizeof(versionBuf));
            std::int64_t group = -1;
            bool checkedLive = false;
            if (!capturedVersion.empty()) {
                if (const auto match = proj.findPath(file.path)) {
                    if (AnalysisSource::versionMatchesPersisted(match->fileVersion, capturedVersion)) {
                        group = match->groupId;
                    }
                }
            }
            if (group < 0 && matchMoves) {
                const auto live = AnalysisSource::observe(file.path);
                if (!live || !scanWitnessMatchesPersisted(file.captured, *live)) continue;
                checkedLive = true;
                const std::string content = AnalysisSource::contentKey(file.path, *live, budget);
                if (!content.empty()) {
                    const auto candidates = proj.groupsForContentKey(content);
                    if (candidates.size() == 1) {
                        group = candidates.front();
                    }
                }
            }
            if (group >= 0) {
                paths.byPath[file.path] = group;
                paths.witnessed[file.path] = file.captured;
                paths.byGroup[group].push_back(file.path);
                if (checkedLive) paths.liveVerified[file.path] = true;
            }
        }
        for (auto &[gid, group] : paths.byGroup) {
            (void)gid;
            std::sort(group.begin(), group.end());
        }
        return view;
    }

    // Fast path 2 (fallback when features.idx is absent/stale): one streaming
    // scan over files + analysis_file_sources in SQLite instead of N prepared
    // per-file queries and N upfront lstat() calls.
    struct RepSource {
        std::string fileVersion;
        std::string contentKey;
    };
    struct MemberEntry {
        std::int64_t groupId = -1;
        std::string fileVersion;
        std::string contentKey;
    };
    std::unordered_map<std::int64_t, RepSource> repByGroup;
    std::unordered_map<std::string, MemberEntry> byPathMap;
    std::unordered_map<std::string, std::int64_t> byContentGroup; // -2 marks ambiguous multi-group content_key
    {
        auto scan = SqlUtil::prepare(
            view->m_db,
            "SELECT f.path, f.content_group_id, s.file_version, s.content_key"
            " FROM files f LEFT JOIN analysis_file_sources s ON s.path = f.path"
            " WHERE f.status = 'ok' AND f.content_group_id IS NOT NULL"
            " ORDER BY f.path;");
        if (!scan) {
            return view;
        }
        struct PendingMember {
            std::string path;
            std::int64_t groupId;
            std::string fileVersion;
            std::string contentKey;
        };
        std::vector<PendingMember> members;
        bool hadError = false;
        while (SqlUtil::stepChecked(*scan, &hadError)) {
            const std::string p = SqlUtil::columnString(*scan, 0);
            const std::int64_t gid = scan->columnInt64(1);
            const std::string ver = scan->columnIsNull(2) ? std::string() : SqlUtil::columnString(*scan, 2);
            const std::string ckey = scan->columnIsNull(3) ? std::string() : SqlUtil::columnString(*scan, 3);
            if (!repByGroup.contains(gid)) {
                repByGroup[gid] = RepSource{ver, ckey};
            }
            if (!ver.empty()) {
                members.push_back(PendingMember{p, gid, ver, ckey});
            }
        }
        if (hadError) return view;
        byPathMap.reserve(members.size());
        for (const PendingMember &m : members) {
            const auto repIt = repByGroup.find(m.groupId);
            if (repIt == repByGroup.end() || repIt->second.fileVersion.empty()) continue;
            const bool sameVersion = AnalysisSource::versionMatchesPersisted(m.fileVersion, repIt->second.fileVersion);
            const bool sameContent = (!m.contentKey.empty() && m.contentKey == repIt->second.contentKey);
            if (!sameVersion && !sameContent) continue;
            byPathMap[m.path] = MemberEntry{m.groupId, m.fileVersion, m.contentKey};
            if (!m.contentKey.empty()) {
                const auto existing = byContentGroup.find(m.contentKey);
                if (existing == byContentGroup.end()) {
                    byContentGroup[m.contentKey] = m.groupId;
                } else if (existing->second != m.groupId) {
                    byContentGroup[m.contentKey] = -2;
                }
            }
        }
    }

    const bool matchMoves = !byContentGroup.empty();
    for (const auto &file : files) {
        const std::string capturedVersion = AnalysisSource::version(file.captured);
        std::int64_t group = -1;
        bool checkedLive = false;
        if (const auto it = byPathMap.find(file.path);
            it != byPathMap.end() && AnalysisSource::versionMatchesPersisted(it->second.fileVersion, capturedVersion)) {
            group = it->second.groupId;
        }
        if (group < 0 && matchMoves) {
            const auto live = AnalysisSource::observe(file.path);
            if (!live || !scanWitnessMatchesPersisted(file.captured, *live)) continue;
            checkedLive = true;
            const std::string content = AnalysisSource::contentKey(file.path, *live, budget);
            if (!content.empty()) {
                const auto candIt = byContentGroup.find(content);
                if (candIt != byContentGroup.end() && candIt->second >= 0) group = candIt->second;
            }
        }
        if (group >= 0) {
            paths.byPath[file.path] = group;
            paths.witnessed[file.path] = file.captured;
            paths.byGroup[group].push_back(file.path);
            if (checkedLive) paths.liveVerified[file.path] = true;
        }
    }
    for (auto &[gid, group] : paths.byGroup) {
        (void)gid;
        std::sort(group.begin(), group.end());
    }
    return view;
}

std::unordered_map<std::int64_t, std::vector<std::string>> FeatureStore::selectedGroupPeers() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::selectedGroupPeers");
    std::unordered_map<std::int64_t, std::vector<std::string>> groups;
    if (!m_selected) {
        return groups;
    }
    for (const auto &[gid, members] : m_selected->byGroup) {
        if (members.size() < 2) continue;
        std::vector<std::string> livePaths;
        livePaths.reserve(members.size());
        for (const std::string &path : members) {
            if (selectedPathCurrent(path)) livePaths.push_back(path);
        }
        if (livePaths.size() >= 2) {
            groups[gid] = std::move(livePaths);
        }
    }
    return groups;
}

std::vector<std::string> FeatureStore::selectedGroupPathsForFile(const SelectedFile &file,
    const std::function<std::optional<ScanReadWitness>(const std::string &)> &witnessForPath,
    const std::function<std::vector<std::string>(std::int64_t groupId, const std::vector<std::string> &contentKeys)> &extraPeersForGroup) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::selectedGroupPathsForFile");
    if (!isOpen() || m_schemaVersion != maximumSchemaVersion
        || !hasTable(m_db, "analysis_file_sources")) {
        return {};
    }
    const auto live = AnalysisSource::observe(file.path);
    if (!live || !scanWitnessMatchesPersisted(file.captured, *live)) {
        return {};
    }
    const auto qualifiedGroup = [&](SqliteStmt &stmt, const std::string &key, const std::string &version) {
        stmt.resetAndClear();
        SqlUtil::bindText(stmt, 1, key);
        std::int64_t group = -1;
        bool hadError = false;
        while (SqlUtil::stepChecked(stmt, &hadError)) {
            const auto candidate = stmt.columnInt64(0);
            const auto contentKey = SqlUtil::columnString(stmt, 2);
            const std::string memberVersion = SqlUtil::columnString(stmt, 1);
            const std::string sourceVersion = SqlUtil::columnString(stmt, 3);
            const bool sameVersion = AnalysisSource::versionMatchesPersisted(memberVersion, sourceVersion);
            const bool sameContent = !contentKey.empty() && contentKey == SqlUtil::columnString(stmt, 4);
            if ((!version.empty() && !AnalysisSource::versionMatchesPersisted(memberVersion, version))
                || (!sameVersion && !sameContent)) continue;
            if (group >= 0 && candidate != group) return std::int64_t{-1};
            group = candidate;
        }
        return hadError ? std::int64_t{-1} : group;
    };
    const std::string prefix =
        "SELECT f.content_group_id, member.file_version, member.content_key, source.file_version, source.content_key"
        " FROM analysis_file_sources member JOIN files f ON f.path = member.path"
        + representativeJoin("f.content_group_id")
        + " WHERE f.status = 'ok' AND member.";
    auto byPath = SqlUtil::prepare(m_db, prefix + "path = ?");
    auto byContent = SqlUtil::prepare(m_db, prefix + "content_key = ?");
    if (!byPath || !byContent) {
        return {};
    }
    std::int64_t budget = 4 * AnalysisSource::maxFileBytes;
    bool matchMoves = false;
    if (auto indexedContent = SqlUtil::prepare(m_db, "SELECT 1 FROM analysis_file_sources WHERE content_key IS NOT NULL LIMIT 1;")) {
        matchMoves = SqlUtil::step(*indexedContent);
    }

    const auto qualify = [&](const std::string &path, const ScanReadWitness &captured) -> std::int64_t {
        const auto observed = path == file.path ? live : AnalysisSource::observe(path);
        if (!observed || !scanWitnessMatchesPersisted(captured, *observed)) return -1;
        auto group = qualifiedGroup(*byPath, path, AnalysisSource::version(*observed));
        if (group < 0 && matchMoves) {
            const auto content = AnalysisSource::contentKey(path, *observed, budget);
            if (!content.empty()) group = qualifiedGroup(*byContent, content, {});
        }
        return group;
    };

    const std::int64_t group = qualify(file.path, file.captured);
    if (group < 0) {
        return {};
    }

    std::vector<std::string> candidates;
    std::vector<std::string> contentKeys;
    std::unordered_set<std::string> seenCandidates{file.path};
    std::unordered_set<std::string> seenKeys;
    if (auto groupMembers = SqlUtil::prepare(
            m_db,
            "SELECT f.path, s.content_key FROM files f "
            "LEFT JOIN analysis_file_sources s ON s.path = f.path "
            "WHERE f.content_group_id = ? AND f.status = 'ok' "
            "ORDER BY f.path;")) {
        groupMembers->bind(1, group);
        while (SqlUtil::step(*groupMembers)) {
            const std::string memberPath = SqlUtil::columnString(*groupMembers, 0);
            if (!memberPath.empty() && seenCandidates.insert(memberPath).second) {
                candidates.push_back(memberPath);
            }
            const std::string key = SqlUtil::columnString(*groupMembers, 1);
            if (!key.empty() && seenKeys.insert(key).second) {
                contentKeys.push_back(key);
            }
        }
    }
    if (extraPeersForGroup) {
        for (const std::string &extra : extraPeersForGroup(group, contentKeys)) {
            if (!extra.empty() && seenCandidates.insert(extra).second) {
                candidates.push_back(extra);
            }
        }
    }

    std::vector<std::string> peers;
    peers.push_back(file.path);
    for (const std::string &peer : candidates) {
        const auto witness = witnessForPath ? witnessForPath(peer) : std::nullopt;
        if (!witness) continue;
        if (qualify(peer, *witness) == group) {
            peers.push_back(peer);
        }
    }
    std::sort(peers.begin(), peers.end());
    return peers;
}

bool FeatureStore::selectedPathCurrent(const std::string &path) const
{
    if (const auto cached = m_selected->liveVerified.find(path); cached != m_selected->liveVerified.end()) {
        return cached->second;
    }
    const auto witness = m_selected->witnessed.find(path);
    const bool ok = (witness != m_selected->witnessed.end()
        && scanWitnessMatchesPersisted(witness->second, AnalysisSource::observe(path)));
    m_selected->liveVerified[path] = ok;
    return ok;
}

FeatureStore::~FeatureStore()
{
    close();
}

void FeatureStore::close()
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::close");
    m_projection.reset();
    m_schemaVersion = -1;
    if (m_hasTransaction && m_db.isOpen()) {
        (void)m_db.exec("ROLLBACK;");
    }
    m_hasTransaction = false;
    m_db.close();
}

bool FeatureStore::isOpen() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::isOpen");
    return m_db.isOpen() && isSupportedSchemaVersion(m_schemaVersion);
}

int FeatureStore::schemaVersion() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::schemaVersion");
    return m_schemaVersion;
}

std::int64_t FeatureStore::contentGroupForPath(const std::string &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::contentGroupForPath");
    if (m_selected) {
        if (!selectedPathCurrent(path)) return -1;
        const auto it = m_selected->byPath.find(path);
        return it != m_selected->byPath.end() ? it->second : -1;
    }
    if (!isOpen() || path.empty()) {
        return -1;
    }

    auto stmt = SqlUtil::prepare(
        m_db,
        "SELECT content_group_id FROM files "
        "WHERE path = ? AND content_group_id IS NOT NULL;");
    if (!stmt) return -1;
    SqlUtil::bindText(*stmt, 1, path);
    if (!SqlUtil::step(*stmt)) {
        return -1;
    }
    return stmt->columnInt64(0);
}

std::unordered_map<std::string, std::int64_t> FeatureStore::contentGroupsForPaths(const std::vector<std::string> &paths) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::contentGroupsForPaths");
    std::unordered_map<std::string, std::int64_t> groups;
    if (m_selected) {
        for (const auto &path : paths) {
            const auto group = m_selected->byPath.find(path);
            if (group != m_selected->byPath.end() && selectedPathCurrent(path)) groups[path] = group->second;
        }
        return groups;
    }
    if (!isOpen() || paths.empty()) {
        return groups;
    }

    for (std::size_t start = 0; start < paths.size(); start += kMaxSqlBindings) {
        const std::size_t count = std::min(kMaxSqlBindings, paths.size() - start);
        auto stmt = SqlUtil::prepare(
            m_db,
            "SELECT path, content_group_id FROM files WHERE content_group_id IS NOT NULL AND path IN ("
                + placeholders(count) + ")");
        if (!stmt) continue;
        for (std::size_t i = 0; i < count; ++i) {
            SqlUtil::bindText(*stmt, static_cast<int>(i) + 1, paths[start + i]);
        }
        while (SqlUtil::step(*stmt)) {
            groups[SqlUtil::columnString(*stmt, 0)] = stmt->columnInt64(1);
        }
    }
    return groups;
}

std::unordered_map<std::string, std::int64_t> FeatureStore::contentGroupsForSongIdentity() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::contentGroupsForSongIdentity");
    std::unordered_map<std::string, std::int64_t> groups;
    if (m_selected) {
        groups.reserve(m_selected->byPath.size());
        for (const auto &[gid, members] : m_selected->byGroup) {
            if (members.size() == 1) {
                groups[members.front()] = gid;
            } else {
                for (const std::string &path : members) {
                    if (selectedPathCurrent(path)) {
                        groups[path] = gid;
                    }
                }
            }
        }
        return groups;
    }
    if (!isOpen()) return groups;
    if (m_projection && !m_projection->qualified()) {
        groups.reserve(m_projection->pathCount());
        const std::size_t n = m_projection->groupCount();
        for (std::size_t gIdx = 0; gIdx < n; ++gIdx) {
            const std::int64_t gid = m_projection->groupIdAt(static_cast<std::uint32_t>(gIdx));
            for (const std::uint32_t pIdx : m_projection->pathIndicesInGroupIdx(static_cast<std::uint32_t>(gIdx))) {
                groups[std::string(m_projection->pathAt(pIdx))] = gid;
            }
        }
        return groups;
    }
    if (auto stmt = SqlUtil::prepare(m_db, "SELECT path, content_group_id FROM files WHERE content_group_id IS NOT NULL;")) {
        while (SqlUtil::step(*stmt)) {
            groups[SqlUtil::columnString(*stmt, 0)] = stmt->columnInt64(1);
        }
    }
    return groups;
}

std::vector<std::int64_t> FeatureStore::contentGroupIds(int minSize) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::contentGroupIds");
    std::vector<std::int64_t> groups;
    if (m_selected) {
        const std::size_t floor = static_cast<std::size_t>(std::max(1, minSize));
        for (const auto &[gid, members] : m_selected->byGroup) {
            if (members.size() >= floor) groups.push_back(gid);
        }
        std::sort(groups.begin(), groups.end());
        return groups;
    }
    if (!isOpen()) {
        return groups;
    }

    auto stmt = SqlUtil::prepare(
        m_db,
        "SELECT content_group_id FROM files "
        "WHERE content_group_id IS NOT NULL "
        "GROUP BY content_group_id HAVING COUNT(*) >= ? "
        "ORDER BY content_group_id;");
    if (!stmt) return groups;
    stmt->bind(1, std::max(1, minSize));
    while (SqlUtil::step(*stmt)) {
        groups.push_back(stmt->columnInt64(0));
    }
    return groups;
}

std::vector<std::string> FeatureStore::pathsInGroup(std::int64_t groupId) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::pathsInGroup");
    if (m_selected) {
        const auto it = m_selected->byGroup.find(groupId);
        if (it == m_selected->byGroup.end()) return {};
        auto paths = it->second;
        std::erase_if(paths, [&](const auto &path) { return !selectedPathCurrent(path); });
        return paths;
    }
    std::vector<std::string> paths;
    if (!isOpen() || groupId < 0) {
        return paths;
    }

    auto stmt = SqlUtil::prepare(m_db, "SELECT path FROM files WHERE content_group_id = ? ORDER BY path;");
    if (!stmt) return paths;
    stmt->bind(1, groupId);
    while (SqlUtil::step(*stmt)) {
        paths.push_back(SqlUtil::columnString(*stmt, 0));
    }
    return paths;
}

FeatureStore::Scalars FeatureStore::scalarsForGroup(std::int64_t groupId) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::scalarsForGroup");
    if (m_selected) {
        auto map = scalarsForGroups({groupId});
        const auto it = map.find(groupId);
        return it != map.end() ? it->second : Scalars{};
    }
    if (!isOpen() || groupId < 0) {
        return {};
    }

    // Strict freshness: only rows written by the DSP version this binary
    // expects feed the app/radio. Stale rows read as absent until the indexer
    // recomputes them.
    auto stmt = SqlUtil::prepare(
        m_db,
        "SELECT " + scalarColumnList(m_schemaVersion, false) + " FROM features WHERE content_group_id = ? AND version = ?");
    if (!stmt) return {};
    stmt->bind(1, groupId);
    stmt->bind(2, std::string_view(Dsp::kDspVersion));
    if (!SqlUtil::step(*stmt)) {
        return {};
    }
    return scalarsFromStmt(*stmt, 0);
}

std::unordered_map<std::int64_t, FeatureStore::Scalars> FeatureStore::scalarsForGroups(const std::vector<std::int64_t> &groupIds) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::scalarsForGroups");
    std::unordered_map<std::int64_t, Scalars> rows;
    if (!isOpen() || groupIds.empty()) {
        return rows;
    }

    if (m_selected && m_selected->byGroup.empty()) return rows;
    if (m_projection && m_projection->qualified() == m_selected.has_value()) {
        rows.reserve(groupIds.size());
        for (std::int64_t gid : groupIds) {
            if (m_selected && !m_selected->byGroup.contains(gid)) continue;
            const Scalars s = m_projection->scalarsForGroup(gid);
            if (!s.valid) continue;
            if (!m_selected || !pathsInGroup(gid).empty()) rows[gid] = s;
        }
        return rows;
    }
    const bool hasAdoptions = m_selected && hasTable(m_db, "analysis_scalar_adoptions");
    for (std::size_t start = 0; start < groupIds.size(); start += kMaxSqlBindings) {
        const std::size_t count = std::min(kMaxSqlBindings, groupIds.size() - start);
        const std::string bindings = placeholders(count);
        const std::string sql = m_selected
            ? ("SELECT g.id, " + scalarColumnList(m_schemaVersion, false) + " FROM content_groups g"
               + representativeJoin("g.id")
               + " JOIN file_features s ON s.path = rep.path AND s.version = source.scalar_version"
               + " WHERE g.id IN (" + bindings + ") AND s.version = ? AND s.extractor = 'muzaiten-dsp'")
            : ("SELECT " + scalarColumnList(m_schemaVersion, true) + " FROM features WHERE content_group_id IN ("
               + bindings + ") AND version = ?");
        if (auto stmt = SqlUtil::prepare(m_db, sql)) {
            for (std::size_t i = 0; i < count; ++i) {
                stmt->bind(static_cast<int>(i) + 1, groupIds[start + i]);
            }
            stmt->bind(static_cast<int>(count) + 1, std::string_view(Dsp::kDspVersion));
            while (SqlUtil::step(*stmt)) {
                const auto group = stmt->columnInt64(0);
                if (!m_selected || !pathsInGroup(group).empty()) rows[group] = scalarsFromStmt(*stmt, 1);
            }
        }
        if (hasAdoptions) {
            auto adoptStmt = SqlUtil::prepare(
                m_db,
                "SELECT f.content_group_id, " + scalarColumnList(m_schemaVersion, false)
                    + ", a.file_version, source.file_version FROM features f"
                    + representativeJoin("f.content_group_id")
                    + " JOIN analysis_scalar_adoptions a ON a.content_group_id = f.content_group_id"
                      " AND a.path = rep.path"
                      " WHERE f.content_group_id IN (" + bindings + ") AND f.version = ? AND f.extractor = 'muzaiten-dsp'");
            if (!adoptStmt) continue;
            for (std::size_t i = 0; i < count; ++i) {
                adoptStmt->bind(static_cast<int>(i) + 1, groupIds[start + i]);
            }
            adoptStmt->bind(static_cast<int>(count) + 1, std::string_view(Dsp::kDspVersion));
            while (SqlUtil::step(*adoptStmt)) {
                if (!AnalysisSource::versionMatchesPersisted(
                        SqlUtil::columnString(*adoptStmt, 5), SqlUtil::columnString(*adoptStmt, 6))) {
                    continue;
                }
                const auto group = adoptStmt->columnInt64(0);
                if (!pathsInGroup(group).empty()) rows[group] = scalarsFromStmt(*adoptStmt, 1);
            }
        }
    }
    return rows;
}

std::vector<float> FeatureStore::embeddingForGroup(std::int64_t groupId) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::embeddingForGroup");
    if (m_selected) {
        auto map = embeddingsForGroups({groupId});
        const auto it = map.find(groupId);
        return it != map.end() ? std::move(it->second) : std::vector<float>{};
    }
    if (!isOpen() || groupId < 0) {
        return {};
    }

    if (m_schemaVersion >= 5) {
        const auto generation = activeSemanticGeneration();
        if (!generation.valid()) {
            return {};
        }
        auto stmt = SqlUtil::prepare(
            m_db,
            "SELECT dim, vector FROM embeddings WHERE content_group_id = ? AND generation_id = ? AND dim = ?;");
        if (!stmt) return {};
        stmt->bind(1, groupId);
        stmt->bind(2, generation.id);
        stmt->bind(3, generation.vectorDimension);
        if (!SqlUtil::step(*stmt)) {
            return {};
        }
        return embeddingFromBlob(SqlUtil::columnBytes(*stmt, 1), stmt->columnInt(0));
    }

    auto stmt = SqlUtil::prepare(m_db, "SELECT dim, vector FROM embeddings WHERE content_group_id = ?;");
    if (!stmt) return {};
    stmt->bind(1, groupId);
    if (!SqlUtil::step(*stmt)) {
        return {};
    }
    return embeddingFromBlob(SqlUtil::columnBytes(*stmt, 1), stmt->columnInt(0));
}

std::unordered_map<std::int64_t, std::vector<float>> FeatureStore::embeddingsForGroups(const std::vector<std::int64_t> &groupIds) const
{
    return readEmbeddings(groupIds, false);
}

bool FeatureStore::hasUsableEmbedding() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::hasUsableEmbedding");
    if (m_projection && m_projection->qualified() == m_selected.has_value()) {
        if (m_projection->embeddingCount() == 0) return false;
        if (!m_selected) return true;
        for (const auto &[gid, members] : m_selected->byGroup) {
            (void)members;
            const auto gIdx = m_projection->groupIndex(gid);
            if (gIdx && m_projection->hasEmbeddingForGroupIdx(*gIdx) && !pathsInGroup(gid).empty()) {
                return true;
            }
        }
        return false;
    }
    return !readEmbeddings(contentGroupIds(), true).empty();
}

std::unordered_map<std::int64_t, std::vector<float>> FeatureStore::readEmbeddings(
    const std::vector<std::int64_t> &groupIds, bool firstOnly) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::readEmbeddings");
    std::unordered_map<std::int64_t, std::vector<float>> rows;
    if (!isOpen() || groupIds.empty()) {
        return rows;
    }

    const auto generation = m_schemaVersion >= 5 ? activeSemanticGeneration() : SemanticGeneration{};
    if (m_schemaVersion >= 5 && !generation.valid()) {
        return rows;
    }
    if (m_selected && (m_selected->byGroup.empty()
        || !hasTable(m_db, "analysis_embedding_sources"))) {
        return rows;
    }

    std::string seenLegacyModel;
    std::string seenLegacyVersion;
    bool hasSeenLegacyMetadata = false;
    for (std::size_t start = 0; start < groupIds.size(); start += kMaxSqlBindings) {
        const std::size_t count = std::min(kMaxSqlBindings, groupIds.size() - start);
        const std::string sql = m_selected
            ? ("SELECT e.content_group_id, e.dim, e.vector,"
               " original.path, rep.path, original.file_version, source.file_version,"
               " original.content_key, source.content_key"
               " FROM embeddings e" + representativeJoin("e.content_group_id")
               + " JOIN analysis_embedding_sources original ON original.content_group_id = e.content_group_id"
                 " AND original.generation_id = e.generation_id"
                 " WHERE e.generation_id = ? AND e.dim = ? AND e.content_group_id IN (" + placeholders(count) + ")")
            : m_schemaVersion >= 5
            ? ("SELECT e.content_group_id, e.dim, e.vector FROM embeddings e"
               " WHERE e.generation_id = ? AND e.dim = ? AND e.content_group_id IN (" + placeholders(count) + ")")
            : ("SELECT content_group_id, dim, vector, model, version FROM embeddings "
               "WHERE content_group_id IN (" + placeholders(count) + ")");
        auto stmt = SqlUtil::prepare(m_db, sql);
        if (!stmt) continue;
        int bindIdx = 1;
        if (m_schemaVersion >= 5) {
            stmt->bind(bindIdx++, generation.id);
            stmt->bind(bindIdx++, generation.vectorDimension);
        }
        for (std::size_t i = 0; i < count; ++i) {
            stmt->bind(bindIdx++, groupIds[start + i]);
        }
        while (SqlUtil::step(*stmt)) {
            const auto group = stmt->columnInt64(0);
            if (m_selected) {
                const bool matchRep = SqlUtil::columnString(*stmt, 3) == SqlUtil::columnString(*stmt, 4)
                    && AnalysisSource::versionMatchesPersisted(
                        SqlUtil::columnString(*stmt, 5), SqlUtil::columnString(*stmt, 6));
                const std::string origKey = stmt->columnIsNull(7) ? std::string() : SqlUtil::columnString(*stmt, 7);
                const std::string srcKey = stmt->columnIsNull(8) ? std::string() : SqlUtil::columnString(*stmt, 8);
                const bool matchKey = !origKey.empty() && origKey == srcKey;
                if ((!matchRep && !matchKey) || pathsInGroup(group).empty()) continue;
            }
            if (!m_selected && m_schemaVersion < 5) {
                const std::string model = SqlUtil::columnString(*stmt, 3);
                const std::string version = SqlUtil::columnString(*stmt, 4);
                if (!hasSeenLegacyMetadata) {
                    seenLegacyModel = model;
                    seenLegacyVersion = version;
                    hasSeenLegacyMetadata = true;
                } else if (model != seenLegacyModel || version != seenLegacyVersion) {
                    return {};
                }
            }
            std::vector<float> embedding = embeddingFromBlob(SqlUtil::columnBytes(*stmt, 2), stmt->columnInt(1));
            if (!embedding.empty()) {
                rows[group] = std::move(embedding);
                if (firstOnly) return rows;
            }
        }
    }
    return rows;
}

std::vector<FeatureStore::SemanticRankMatch> FeatureStore::rankSemantic(
    const std::vector<float> &queryVector, int limit, std::size_t *embeddingCountOut) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::rankSemantic");
    std::vector<SemanticRankMatch> matches;
    if (embeddingCountOut != nullptr) *embeddingCountOut = 0;
    if (!isOpen() || queryVector.empty() || limit <= 0) {
        return matches;
    }

    if (m_projection && m_projection->qualified() == m_selected.has_value()) {
        const auto &proj = *m_projection;
        if (proj.embeddingCount() == 0) return matches;
        if (m_selected) {
            std::size_t matchedCount = 0;
            const auto accept = [&](std::int64_t gid) -> bool {
                if (!m_selected->byGroup.contains(gid) || pathsInGroup(gid).empty()) return false;
                ++matchedCount;
                return true;
            };
            if (static_cast<int>(queryVector.size()) == proj.vectorDimension()) {
                const auto ranked = proj.rankQuery(queryVector, limit, accept);
                matches.reserve(ranked.size());
                for (const auto &r : ranked) {
                    matches.push_back({r.groupId, static_cast<double>(r.score)});
                }
            } else {
                for (const auto &[gid, members] : m_selected->byGroup) {
                    (void)members;
                    const auto gIdx = proj.groupIndex(gid);
                    if (gIdx && proj.hasEmbeddingForGroupIdx(*gIdx) && !pathsInGroup(gid).empty()) {
                        ++matchedCount;
                    }
                }
            }
            if (embeddingCountOut != nullptr) *embeddingCountOut = matchedCount;
            return matches;
        }
        if (embeddingCountOut != nullptr) {
            *embeddingCountOut = proj.embeddingCount();
        }
        if (static_cast<int>(queryVector.size()) != proj.vectorDimension()) return matches;
        const auto ranked = proj.rankQuery(queryVector, limit);
        matches.reserve(ranked.size());
        for (const auto &r : ranked) {
            matches.push_back({r.groupId, static_cast<double>(r.score)});
        }
        return matches;
    }

    const std::vector<std::int64_t> groupIds = contentGroupIds(1);
    const auto embeddings = embeddingsForGroups(groupIds);
    if (embeddingCountOut != nullptr) *embeddingCountOut = embeddings.size();
    if (embeddings.empty()) return matches;

    double queryNormSq = 0.0;
    for (float v : queryVector) {
        if (!std::isfinite(v)) return matches;
        queryNormSq += static_cast<double>(v) * static_cast<double>(v);
    }
    if (!(queryNormSq > 0.0) || !std::isfinite(queryNormSq)) return matches;
    const double queryNorm = std::sqrt(queryNormSq);

    matches.reserve(embeddings.size());
    for (const auto &[gid, emb] : embeddings) {
        if (emb.size() != queryVector.size()) continue;
        double dot = 0.0;
        double embNormSq = 0.0;
        bool ok = true;
        for (std::size_t i = 0; i < emb.size(); ++i) {
            const float e = emb[i];
            if (!std::isfinite(e)) { ok = false; break; }
            dot += static_cast<double>(queryVector[i]) * static_cast<double>(e);
            embNormSq += static_cast<double>(e) * static_cast<double>(e);
        }
        if (!ok || !(embNormSq > 0.0) || !std::isfinite(embNormSq)) continue;
        const double cosine = dot / (queryNorm * std::sqrt(embNormSq));
        if (std::isfinite(cosine)) {
            matches.push_back({gid, cosine});
        }
    }
    const auto better = [](const SemanticRankMatch &a, const SemanticRankMatch &b) {
        return a.score != b.score ? a.score > b.score : a.groupId < b.groupId;
    };
    const auto cap = static_cast<std::size_t>(limit);
    if (matches.size() > cap) {
        std::nth_element(matches.begin(), matches.begin() + static_cast<std::ptrdiff_t>(cap), matches.end(), better);
        matches.resize(cap);
    }
    std::sort(matches.begin(), matches.end(), better);
    return matches;
}

std::vector<std::pair<std::int64_t, double>> FeatureStore::neighborsOfGroup(std::int64_t groupId, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::neighborsOfGroup");
    std::vector<std::pair<std::int64_t, double>> rows;
    if (!isOpen() || groupId < 0 || limit <= 0) {
        return rows;
    }

    if (m_projection && m_projection->qualified() == m_selected.has_value()) {
        if (m_selected) {
            if (!m_selected->byGroup.contains(groupId) || pathsInGroup(groupId).empty()) return {};
            if (m_projection->schemaVersion() >= 5 && m_projection->neighborTopK() > 0
                && limit > m_projection->neighborTopK()) {
                return {};
            }
            const auto gIdx = m_projection->groupIndex(groupId);
            if (!gIdx || !m_projection->hasEmbeddingForGroupIdx(*gIdx)) return {};
            const auto edges = m_projection->rawNeighborsForGroupIdx(*gIdx);
            const std::size_t scanLimit = std::min<std::size_t>(edges.size(), static_cast<std::size_t>(std::max(limit, 200)));
            for (std::size_t i = 0; i < scanLimit; ++i) {
                const auto &e = edges[i];
                if (e.neighborGroupIdx >= m_projection->groupCount()) continue;
                const std::int64_t peerGid = m_projection->groupIdAt(e.neighborGroupIdx);
                if (m_selected->byGroup.contains(peerGid) && !pathsInGroup(peerGid).empty()) {
                    rows.emplace_back(peerGid, e.cosine());
                    if (static_cast<int>(rows.size()) >= limit) break;
                }
            }
            return rows;
        }
        return m_projection->neighborsOfGroup(groupId, limit);
    }

    const auto generation = m_selected ? activeSemanticGeneration() : SemanticGeneration{};
    if (m_selected && (!m_selected->byGroup.contains(groupId) || !generation.valid()
        || !hasTable(m_db, "analysis_neighbor_graph"))) return rows;
    const std::string_view sql = m_selected
        ? "SELECT n.neighbor_group_id, n.cosine FROM track_neighbors n"
          " JOIN analysis_neighbor_graph graph ON graph.generation_id = n.generation_id"
          " WHERE n.generation_id = ? AND n.content_group_id = ?"
          " AND n.algorithm_revision = 'cosine-blockwise-v1' AND n.top_k >= ?"
          " AND n.rank BETWEEN 1 AND n.top_k ORDER BY n.rank LIMIT ?;"
        : m_schemaVersion >= 5
        ? "SELECT n.neighbor_group_id, n.cosine FROM track_neighbors n"
          " JOIN semantic_generations g ON g.id = n.generation_id AND g.active <> 0"
          " WHERE n.content_group_id = ? AND n.algorithm_revision = 'cosine-blockwise-v1'"
          " AND n.top_k >= ? ORDER BY n.rank LIMIT ?;"
        : "SELECT neighbor_group_id, cosine FROM track_neighbors "
          "WHERE content_group_id = ? ORDER BY rank LIMIT ?;";
    auto stmt = SqlUtil::prepare(m_db, sql);
    if (!stmt) return rows;
    int bindIdx = 1;
    if (m_selected) stmt->bind(bindIdx++, generation.id);
    stmt->bind(bindIdx++, groupId);
    if (m_schemaVersion >= 5) {
        stmt->bind(bindIdx++, limit);
    }
    stmt->bind(bindIdx++, m_selected ? std::max(limit, 200) : limit);
    while (SqlUtil::step(*stmt)) {
        rows.emplace_back(stmt->columnInt64(0), stmt->columnDouble(1));
    }
    if (m_selected) {
        std::vector<std::int64_t> endpoints{groupId};
        endpoints.reserve(rows.size() + 1);
        for (const auto &row : rows) endpoints.push_back(row.first);
        const auto qualified = embeddingsForGroups(endpoints);
        if (!qualified.contains(groupId)) return {};
        std::erase_if(rows, [&](const auto &row) { return !std::isfinite(row.second) || !qualified.contains(row.first); });
        if (static_cast<int>(rows.size()) > limit) rows.resize(static_cast<std::size_t>(limit));
    }
    return rows;
}

FeatureStore::SemanticGeneration FeatureStore::activeSemanticGeneration() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::activeSemanticGeneration");
    SemanticGeneration generation;
    if (!isOpen() || m_schemaVersion < 5 || !hasTable(m_db, "semantic_generations")) {
        return generation;
    }
    auto stmt = SqlUtil::prepare(
        m_db,
        "SELECT id, capability, model, checkpoint_sha256, feature_revision, vector_dim"
        " FROM semantic_generations WHERE active <> 0 ORDER BY id DESC;");
    if (!stmt || !SqlUtil::step(*stmt)) {
        return generation;
    }
    generation.id = stmt->columnInt64(0);
    generation.capability = SqlUtil::columnString(*stmt, 1);
    generation.model = SqlUtil::columnString(*stmt, 2);
    generation.checkpointSha256 = SqlUtil::columnString(*stmt, 3);
    generation.featureRevision = SqlUtil::columnString(*stmt, 4);
    generation.vectorDimension = stmt->columnInt(5);
    if (SqlUtil::step(*stmt)) {
        return {};
    }
    if (m_selected) {
        const auto isLowerHex64 = [](std::string_view s) {
            if (s.size() != 64) return false;
            for (const char c : s) {
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
            }
            return true;
        };
        if (generation.capability.empty() || generation.model.empty()
            || generation.featureRevision.empty() || generation.featureRevision == "unknown"
            || !isLowerHex64(generation.checkpointSha256)) return {};
    }
    return generation;
}

FeatureStore::Status FeatureStore::status() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::status");
    Status result;
    if (!isOpen()) {
        return result;
    }

    if (auto filesQuery = SqlUtil::prepare(
            m_db,
            "SELECT COUNT(*),"
            " SUM(CASE WHEN status = 'ok' THEN 1 ELSE 0 END),"
            " SUM(CASE WHEN status <> 'ok' THEN 1 ELSE 0 END)"
            " FROM files;");
        filesQuery && SqlUtil::step(*filesQuery)) {
        result.files = filesQuery->columnInt64(0);
        result.ok = filesQuery->columnInt64(1);
        result.failed = filesQuery->columnInt64(2);
    }
    result.groups = scalarCount(m_db, "SELECT COUNT(*) FROM content_groups;");
    result.featured = scalarCount(m_db, "SELECT COUNT(*) FROM features;");
    if (auto freshQuery = SqlUtil::prepare(m_db, "SELECT COUNT(*) FROM features WHERE version = ?;")) {
        freshQuery->bind(1, std::string_view(Dsp::kDspVersion));
        if (SqlUtil::step(*freshQuery)) {
            result.featuredFresh = freshQuery->columnInt64(0);
        }
    }
    result.featuredStale = result.featured - result.featuredFresh;
    result.dspVersion = metaValue(m_db, "dsp_version");
    result.expectedDspVersion = Dsp::kDspVersion;
    if (hasTable(m_db, "embeddings")) {
        result.embeddedGroups = scalarCount(
            m_db,
            m_schemaVersion >= 5
                ? "SELECT COUNT(DISTINCT e.content_group_id) FROM embeddings e"
                  " JOIN semantic_generations g ON g.id = e.generation_id AND g.active <> 0;"
                : "SELECT COUNT(DISTINCT content_group_id) FROM embeddings;");
        const std::string_view embeddingSql = m_schemaVersion >= 5
            ? "SELECT g.model, g.feature_revision, COUNT(*) AS n FROM embeddings e"
              " JOIN semantic_generations g ON g.id = e.generation_id AND g.active <> 0"
              " GROUP BY g.id LIMIT 1;"
            : "SELECT model, version, COUNT(*) AS n FROM embeddings "
              "GROUP BY model, version ORDER BY n DESC, model, version LIMIT 1;";
        if (auto embeddingQuery = SqlUtil::prepare(m_db, embeddingSql);
            embeddingQuery && SqlUtil::step(*embeddingQuery)) {
            result.embeddingModel = SqlUtil::columnString(*embeddingQuery, 0);
            result.embeddingVersion = SqlUtil::columnString(*embeddingQuery, 1);
        }
    }
    if (hasTable(m_db, "track_neighbors")) {
        result.neighborRows = scalarCount(
            m_db,
            m_schemaVersion >= 5
                ? "SELECT COUNT(*) FROM track_neighbors n JOIN semantic_generations g"
                  " ON g.id = n.generation_id AND g.active <> 0"
                  " WHERE n.algorithm_revision = 'cosine-blockwise-v1';"
                : "SELECT COUNT(*) FROM track_neighbors;");
    }
    return result;
}

std::vector<std::string> FeatureStore::missingIndexes() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::missingIndexes");
    if (!isOpen()) {
        return {};
    }
    auto stmt = SqlUtil::prepare(m_db, "SELECT name FROM sqlite_master WHERE type = 'index';");
    if (!stmt) {
        return {};
    }
    std::unordered_set<std::string> present;
    while (SqlUtil::step(*stmt)) {
        present.insert(SqlUtil::columnString(*stmt, 0));
    }
    std::vector<std::string> missing;
    for (const FeatureStoreIndexes::Index &index : FeatureStoreIndexes::all) {
        if (!present.contains(index.name)) {
            missing.emplace_back(index.name);
        }
    }
    return missing;
}
