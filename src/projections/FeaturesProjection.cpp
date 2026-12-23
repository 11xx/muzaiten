#include "projections/FeaturesProjection.h"

#include "db/SqlUtilQt.h"
#include "features/AnalysisSource.h"
#include "indexer/DspVersion.h"
#include "native/SqliteDb.h"

#include <QByteArray>
#include <QHash>
#include "native/BinaryStream.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <system_error>
#include <vector>

namespace muzaiten::projections {
namespace {

enum SectionId : std::uint32_t {
    kSecMeta = 1,
    kSecGroupIds = 2,
    kSecScalars = 3,
    kSecGroupToEmbRow = 4,
    kSecEmbRowToGroupIdx = 5,
    kSecEmbeddingsF16 = 6,
    kSecNeighborOffsets = 7,
    kSecNeighborEdges = 8,
    kSecPathEntries = 9,
    kSecGroupPathOffsets = 10,
    kSecGroupPathIndices = 11,
    kSecContentKeys = 12,
    kSecStrings = 13,
};

struct FeaturesMeta {
    std::int32_t schemaVersion = 0;
    std::uint32_t flags = 0;
    std::int64_t generationId = -1;
    std::int32_t vectorDim = 0;
    std::uint32_t capabilityOff = 0;
    std::uint32_t capabilityLen = 0;
    std::uint32_t modelOff = 0;
    std::uint32_t modelLen = 0;
    std::uint32_t checkpointOff = 0;
    std::uint32_t checkpointLen = 0;
    std::uint32_t revisionOff = 0;
    std::uint32_t revisionLen = 0;
    std::int32_t neighborTopK = 0;
};
static_assert(sizeof(FeaturesMeta) == 56);

constexpr std::uint32_t kMetaFlagQualified = 1u << 0;

struct StringPoolBuilder {
    std::vector<char> bytes;

    std::pair<std::uint32_t, std::uint32_t> add(std::string_view text)
    {
        if (text.empty()) return {0u, 0u};
        const auto off = static_cast<std::uint32_t>(bytes.size());
        const auto len = static_cast<std::uint32_t>(text.size());
        bytes.insert(bytes.end(), text.data(), text.data() + text.size());
        return {off, len};
    }
};

class ScopedRoDb final {
public:
    explicit ScopedRoDb(const QString &path)
    {
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        if (auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts)) {
            m_db = std::move(*opened);
        }
    }

    ~ScopedRoDb()
    {
        if (m_inTx && m_db.isOpen()) {
            (void)m_db.exec("ROLLBACK;");
        }
        m_db.close();
    }

    bool isOpen() const { return m_db.isOpen(); }
    bool beginSnapshot()
    {
        if (!m_db.isOpen()) return false;
        m_inTx = m_db.exec("BEGIN;").has_value();
        return m_inTx;
    }
    muzaiten::native::SqliteDb &db() { return m_db; }

private:
    muzaiten::native::SqliteDb m_db;
    bool m_inTx = false;
};

bool hasTable(const muzaiten::native::SqliteDb &db, std::string_view table)
{
    return db.hasTable(table);
}

std::string scalarColumnList(int schemaVersion, bool includeGroupId)
{
    std::string cols;
    if (includeGroupId) cols = "content_group_id, ";
    if (schemaVersion >= 3) {
        cols += "tempo_bpm, loudness_lufs, energy, spectral_centroid_mean_hz";
    } else {
        cols += "tempo_bpm, loudness, energy, brightness";
    }
    return cols;
}

bool decodeNormalizedFloat16(const QByteArray &blob, int dim, std::vector<std::uint16_t> &out)
{
    if (dim <= 0 || blob.size() != static_cast<qsizetype>(dim) * static_cast<qsizetype>(sizeof(float))) {
        return false;
    }
    const auto *data = reinterpret_cast<const uchar *>(blob.constData());
    std::vector<float> tmp(static_cast<std::size_t>(dim));
    double normSq = 0.0;
    for (int i = 0; i < dim; ++i) {
        const quint32 raw = muzaiten::native::readLe32(data + i * 4);
        float v = 0.0F;
        std::memcpy(&v, &raw, sizeof(v));
        if (!std::isfinite(v)) return false;
        tmp[static_cast<std::size_t>(i)] = v;
        normSq += static_cast<double>(v) * static_cast<double>(v);
    }
    if (!(normSq > 0.0) || !std::isfinite(normSq)) return false;
    const float invNorm = static_cast<float>(1.0 / std::sqrt(normSq));
    // Grow the packed matrix geometrically. Reserving exactly one more row
    // copies the entire prefix for every accepted embedding.
    const auto base = out.size();
    out.resize(base + tmp.size());
    for (std::size_t i = 0; i < tmp.size(); ++i) {
        out[base + i] = floatToHalf(tmp[i] * invNorm);
    }
    return true;
}

template <typename T>
std::span<const std::byte> asBytes(const std::vector<T> &vec) noexcept
{
    if (vec.empty()) return {};
    return {reinterpret_cast<const std::byte *>(vec.data()), vec.size() * sizeof(T)};
}

} // namespace

std::uint16_t floatToHalf(float value) noexcept
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    std::int32_t exp = static_cast<std::int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t mant = bits & 0x007FFFFFu;

    if (exp <= 0) {
        if (exp < -10) return static_cast<std::uint16_t>(sign);
        mant |= 0x00800000u;
        const std::uint32_t shift = static_cast<std::uint32_t>(14 - exp);
        const std::uint32_t halfMant = mant >> shift;
        const std::uint32_t roundBit = (mant >> (shift - 1)) & 1u;
        return static_cast<std::uint16_t>(sign | (halfMant + roundBit));
    }
    if (exp >= 31) {
        if (exp == 143 && mant != 0) {
            return static_cast<std::uint16_t>(sign | 0x7E00u); // NaN
        }
        return static_cast<std::uint16_t>(sign | 0x7C00u); // Inf
    }
    // Round to nearest even
    const std::uint32_t lsb = (mant >> 13) & 1u;
    const std::uint32_t rounded = mant + 0x00000FFFu + lsb;
    if ((rounded & 0x00800000u) != 0) {
        ++exp;
        if (exp >= 31) return static_cast<std::uint16_t>(sign | 0x7C00u);
        return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10));
    }
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | (rounded >> 13));
}

float halfToFloat(std::uint16_t bits) noexcept
{
    const std::uint32_t sign = static_cast<std::uint32_t>(bits & 0x8000u) << 16;
    const std::uint32_t exp = (bits >> 10) & 0x1Fu;
    std::uint32_t mant = bits & 0x03FFu;
    std::uint32_t fBits = 0;

    if (exp == 0) {
        if (mant == 0) {
            fBits = sign;
        } else {
            std::uint32_t e = 127 - 14;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --e;
            }
            mant &= 0x03FFu;
            fBits = sign | (e << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        fBits = sign | 0x7F800000u | (mant << 13);
    } else {
        fBits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0F;
    std::memcpy(&out, &fBits, sizeof(out));
    return out;
}

float dotHalfWithFloat(const std::uint16_t *halfVec, const float *floatVec, std::size_t dim) noexcept
{
    float acc0 = 0.0F;
    float acc1 = 0.0F;
    float acc2 = 0.0F;
    float acc3 = 0.0F;
    std::size_t i = 0;
    for (; i + 4 <= dim; i += 4) {
        acc0 += halfToFloat(halfVec[i + 0]) * floatVec[i + 0];
        acc1 += halfToFloat(halfVec[i + 1]) * floatVec[i + 1];
        acc2 += halfToFloat(halfVec[i + 2]) * floatVec[i + 2];
        acc3 += halfToFloat(halfVec[i + 3]) * floatVec[i + 3];
    }
    float sum = (acc0 + acc1) + (acc2 + acc3);
    for (; i < dim; ++i) {
        sum += halfToFloat(halfVec[i]) * floatVec[i];
    }
    return sum;
}

QString FeaturesProjection::defaultIndexPath(const QString &featuresDbPath, const QString &cacheDir)
{
    if (featuresDbPath.isEmpty()) return {};
    if (!cacheDir.isEmpty()) {
        return QString::fromStdString(projectionCachePath(cacheDir.toStdString(), "features", featuresDbPath.toStdString()));
    }
    return featuresDbPath + QStringLiteral(".idx");
}

std::string FeaturesProjection::computeStamp(const QString &featuresDbPath, bool qualifiedMode)
{
    const std::string dbStamp = sqliteFileStamp(featuresDbPath.toStdString());
    if (dbStamp.empty()) return {};
    return dbStamp + "|dsp:" + std::string(Dsp::kDspVersion) + (qualifiedMode ? "|q1" : "|q0");
}

bool FeaturesProjection::build(const QString &featuresDbPath,
                               const QString &indexPath,
                               bool qualifiedMode,
                               QString *errorOut)
{
    const auto fail = [errorOut](const QString &msg) {
        if (errorOut) *errorOut = msg;
        return false;
    };
    std::error_code ec;
    if (featuresDbPath.isEmpty() || indexPath.isEmpty() || !std::filesystem::exists(SqlUtil::fsPath(featuresDbPath), ec)) {
        return fail(QStringLiteral("Feature store missing"));
    }

    const std::string stampBefore = computeStamp(featuresDbPath, qualifiedMode);
    if (stampBefore.empty()) {
        return fail(QStringLiteral("Could not stamp feature store"));
    }

    ScopedRoDb conn(featuresDbPath);
    if (!conn.isOpen()) {
        return fail(QStringLiteral("Could not open feature store read-only"));
    }
    auto &db = conn.db();
    (void)db.exec("PRAGMA query_only=ON;");
    (void)db.exec("PRAGMA cache_size=-4096;");
    (void)db.exec("PRAGMA mmap_size=0;");
    if (!conn.beginSnapshot()) {
        return fail(QStringLiteral("Could not start read snapshot on feature store"));
    }

    int schemaVersion = -1;
    {
        auto vq = db.prepare("SELECT value FROM meta WHERE key = 'schema_version';");
        if (!vq) {
            return fail(QStringLiteral("Feature store missing schema_version"));
        }
        auto row = vq->step();
        if (!row || !*row) {
            return fail(QStringLiteral("Feature store missing schema_version"));
        }
        bool ok = false;
        schemaVersion = SqlUtil::columnString(*vq, 0).toInt(&ok);
        if (!ok || schemaVersion < 1 || schemaVersion > FeatureStore::maximumSchemaVersion) {
            return fail(QStringLiteral("Unsupported feature store schema_version"));
        }
    }

    const bool hasFileSources = hasTable(db, "analysis_file_sources");
    const bool hasScalarAdoptions = hasTable(db, "analysis_scalar_adoptions");
    const bool hasEmbSources = hasTable(db, "analysis_embedding_sources");
    const bool hasNeighborGraph = hasTable(db, "analysis_neighbor_graph");

    // 1. Active semantic generation
    FeatureStore::SemanticGeneration activeGen;
    if (schemaVersion >= 5 && hasTable(db, "semantic_generations")) {
        if (auto gq = db.prepare(
                "SELECT id, capability, model, checkpoint_sha256, feature_revision, vector_dim"
                " FROM semantic_generations WHERE active <> 0 ORDER BY id DESC;")) {
            if (auto row = gq->step(); row && *row) {
                activeGen.id = gq->columnInt64(0);
                activeGen.capability = SqlUtil::columnString(*gq, 1);
                activeGen.model = SqlUtil::columnString(*gq, 2);
                activeGen.checkpointSha256 = SqlUtil::columnString(*gq, 3);
                activeGen.featureRevision = SqlUtil::columnString(*gq, 4);
                activeGen.vectorDimension = gq->columnInt(5);
                if (auto second = gq->step(); second && *second) {
                    activeGen = {};
                } else if (qualifiedMode) {
                    const auto isLowerHex64 = [](const QString &s) {
                        if (s.size() != 64) return false;
                        for (const QChar c : s) {
                            const char16_t u = c.unicode();
                            if (!((u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f'))) return false;
                        }
                        return true;
                    };
                    if (activeGen.capability.isEmpty() || activeGen.model.isEmpty()
                        || activeGen.featureRevision.isEmpty() || activeGen.featureRevision == QLatin1String("unknown")
                        || !isLowerHex64(activeGen.checkpointSha256)) {
                        activeGen = {};
                    }
                }
            }
        }
    } else if (schemaVersion < 5 && !qualifiedMode && hasTable(db, "embeddings")) {
        if (auto gq = db.prepare("SELECT dim, model, version FROM embeddings LIMIT 1;")) {
            if (auto row = gq->step(); row && *row) {
                activeGen.id = 0;
                activeGen.vectorDimension = gq->columnInt(0);
                activeGen.model = SqlUtil::columnString(*gq, 1);
                activeGen.featureRevision = SqlUtil::columnString(*gq, 2);
            }
        }
    }

    // 2. Scan files (+ analysis_file_sources) ordered by UTF-8 path.
    struct RawFile {
        std::string path;
        qint64 groupId = -1;
        std::string fileVersion;
        std::string contentKey;
        std::string scalarVersion;
    };
    struct RepInfo {
        std::string path;
        std::string fileVersion;
        std::string contentKey;
        std::string scalarVersion;
    };
    std::vector<RawFile> rawFiles;
    QHash<qint64, RepInfo> repByGroup;
    std::vector<qint64> groupIds;

    if (!qualifiedMode || (schemaVersion == FeatureStore::maximumSchemaVersion && hasFileSources)) {
        const std::string_view sql = hasFileSources
            ? "SELECT f.path, f.content_group_id, s.file_version, s.content_key, s.scalar_version"
              " FROM files f LEFT JOIN analysis_file_sources s ON s.path = f.path"
              " WHERE f.status = 'ok' AND f.content_group_id IS NOT NULL"
              " ORDER BY f.path;"
            : "SELECT f.path, f.content_group_id, NULL, NULL, NULL"
              " FROM files f"
              " WHERE f.status = 'ok' AND f.content_group_id IS NOT NULL"
              " ORDER BY f.path;";
        auto fq = db.prepare(sql);
        if (!fq) {
            return fail(QStringLiteral("Failed reading files table: %1").arg(SqlUtil::fromUtf8(fq.error())));
        }
        while (true) {
            auto row = fq->step();
            if (!row) {
                return fail(QStringLiteral("Failed reading files table: %1").arg(SqlUtil::fromUtf8(row.error())));
            }
            if (!*row) break;
            const qint64 gid = fq->columnInt64(1);
            const std::string p = fq->columnText(0);
            const std::string ver = fq->columnIsNull(2) ? std::string{} : fq->columnText(2);
            const std::string ckey = fq->columnIsNull(3) ? std::string{} : fq->columnText(3);
            const std::string sver = fq->columnIsNull(4) ? std::string{} : fq->columnText(4);
            if (!repByGroup.contains(gid)) {
                repByGroup.insert(gid, RepInfo{p, ver, ckey, sver});
                groupIds.push_back(gid);
            }
            rawFiles.push_back(RawFile{p, gid, ver, ckey, sver});
        }
    }

    std::sort(groupIds.begin(), groupIds.end());
    QHash<qint64, std::uint32_t> groupIdToIdx;
    groupIdToIdx.reserve(static_cast<qsizetype>(groupIds.size()));
    for (std::uint32_t i = 0; i < groupIds.size(); ++i) {
        groupIdToIdx.insert(groupIds[i], i);
    }

    // Filter files in qualified mode to those whose source matches their group's representative.
    StringPoolBuilder strings;
    std::vector<PackedPathEntry> pathEntries;
    pathEntries.reserve(rawFiles.size());
    std::vector<std::vector<std::uint32_t>> groupPathLists(groupIds.size());
    std::vector<ContentKeySlot> contentKeys;

    // Sort rawFiles by strict UTF-8 byte order (SQLite BINARY collation matches memcmp,
    // but sort explicitly to guarantee C++ std::string_view binary search invariant).
    std::sort(rawFiles.begin(), rawFiles.end(), [](const RawFile &a, const RawFile &b) {
        return a.path < b.path;
    });

    for (const RawFile &rf : rawFiles) {
        const auto gIt = groupIdToIdx.constFind(rf.groupId);
        if (gIt == groupIdToIdx.cend()) continue;
        if (qualifiedMode) {
            if (rf.fileVersion.empty()) continue;
            const auto repIt = repByGroup.constFind(rf.groupId);
            if (repIt == repByGroup.cend() || repIt->fileVersion.empty()) continue;
            const bool sameVer = AnalysisSource::versionMatchesPersisted(rf.fileVersion, repIt->fileVersion);
            const bool sameKey = (!rf.contentKey.empty() && rf.contentKey == repIt->contentKey);
            if (!sameVer && !sameKey) continue;
        }
        const auto [pOff, pLen] = strings.add(rf.path);
        const auto [vOff, vLen] = strings.add(rf.fileVersion);
        const auto [kOff, kLen] = strings.add(rf.contentKey);
        const auto entryIdx = static_cast<std::uint32_t>(pathEntries.size());
        pathEntries.push_back(PackedPathEntry{pOff, pLen, vOff, vLen, kOff, kLen, gIt.value(), 0u});
        groupPathLists[gIt.value()].push_back(entryIdx);
        if (!rf.contentKey.empty()) {
            contentKeys.push_back(ContentKeySlot{xxh64(rf.contentKey), entryIdx, 0u});
        }
    }

    std::sort(contentKeys.begin(), contentKeys.end(), [](const ContentKeySlot &a, const ContentKeySlot &b) {
        if (a.hash != b.hash) return a.hash < b.hash;
        return a.pathEntryIdx < b.pathEntryIdx;
    });

    std::vector<std::uint32_t> groupPathOffsets(groupIds.size() + 1, 0u);
    std::vector<std::uint32_t> groupPathIndices;
    groupPathIndices.reserve(pathEntries.size());
    for (std::size_t g = 0; g < groupIds.size(); ++g) {
        groupPathOffsets[g] = static_cast<std::uint32_t>(groupPathIndices.size());
        groupPathIndices.insert(groupPathIndices.end(), groupPathLists[g].begin(), groupPathLists[g].end());
    }
    groupPathOffsets[groupIds.size()] = static_cast<std::uint32_t>(groupPathIndices.size());
    groupPathLists.clear();
    groupPathLists.shrink_to_fit();

    // 3. DSP scalars
    std::vector<PackedScalars> scalars(groupIds.size(), PackedScalars{-1.0F, 0.0F, -1.0F, -1.0F, 0u, {0, 0, 0}});
    const auto storeScalarRow = [&](qint64 gid, const muzaiten::native::SqliteStmt &q, int firstCol) {
        const auto gIt = groupIdToIdx.constFind(gid);
        if (gIt == groupIdToIdx.cend()) return;
        PackedScalars &s = scalars[gIt.value()];
        s.tempoBpm = q.columnIsNull(firstCol) ? -1.0F : static_cast<float>(q.columnDouble(firstCol));
        s.loudnessLufs = q.columnIsNull(firstCol + 1) ? 0.0F : static_cast<float>(q.columnDouble(firstCol + 1));
        s.energy = q.columnIsNull(firstCol + 2) ? -1.0F : static_cast<float>(q.columnDouble(firstCol + 2));
        s.brightness = q.columnIsNull(firstCol + 3) ? -1.0F : static_cast<float>(q.columnDouble(firstCol + 3));
        s.valid = 1u;
    };

    if (!groupIds.empty() && hasTable(db, "features")) {
        if (!qualifiedMode) {
            if (auto sq = db.prepare("SELECT " + scalarColumnList(schemaVersion, true) + " FROM features WHERE version = ?;")) {
                sq->bind(1, std::string_view(Dsp::kDspVersion));
                while (auto row = sq->step()) {
                    if (!*row) break;
                    storeScalarRow(sq->columnInt64(0), *sq, 1);
                }
            }
        } else if (hasFileSources && hasTable(db, "file_features")) {
            // Map representative path -> groupId for O(1) join against file_features.
            QHash<QString, qint64> repPathToGroup;
            repPathToGroup.reserve(repByGroup.size());
            const std::string expectedDspStr(Dsp::kDspVersion);
            for (auto it = repByGroup.cbegin(); it != repByGroup.cend(); ++it) {
                if (!it->fileVersion.empty() && it->scalarVersion == expectedDspStr) {
                    repPathToGroup.insert(QString::fromStdString(it->path), it.key());
                }
            }
            if (!repPathToGroup.isEmpty()) {
                if (auto sq = db.prepare(
                        "SELECT path, " + scalarColumnList(schemaVersion, false)
                        + " FROM file_features WHERE version = ? AND extractor = 'muzaiten-dsp';")) {
                    sq->bind(1, std::string_view(Dsp::kDspVersion));
                    while (auto row = sq->step()) {
                        if (!*row) break;
                        const auto gIt = repPathToGroup.constFind(SqlUtil::columnString(*sq, 0));
                        if (gIt != repPathToGroup.cend()) storeScalarRow(gIt.value(), *sq, 1);
                    }
                }
            }
            if (hasScalarAdoptions) {
                if (auto aq = db.prepare(
                        "SELECT f.content_group_id, a.path, a.file_version, "
                        + scalarColumnList(schemaVersion, false)
                        + " FROM features f JOIN analysis_scalar_adoptions a ON a.content_group_id = f.content_group_id"
                        + " WHERE f.version = ? AND f.extractor = 'muzaiten-dsp';")) {
                    aq->bind(1, std::string_view(Dsp::kDspVersion));
                    while (auto row = aq->step()) {
                        if (!*row) break;
                        const qint64 gid = aq->columnInt64(0);
                        const auto repIt = repByGroup.constFind(gid);
                        if (repIt == repByGroup.cend()) continue;
                        if (repIt->path == aq->columnText(1)
                            && AnalysisSource::versionMatchesPersisted(repIt->fileVersion, aq->columnText(2))) {
                            storeScalarRow(gid, *aq, 3);
                        }
                    }
                }
            }
        }
    }

    // 4. CLAP embeddings (normalized float16)
    std::vector<std::int32_t> groupToEmbRow(groupIds.size(), -1);
    std::vector<std::uint32_t> embRowToGroupIdx;
    std::vector<std::uint16_t> embeddingsF16;

    const bool canLoadEmbeddings = activeGen.valid()
        && hasTable(db, "embeddings")
        && (!qualifiedMode || (hasFileSources && hasEmbSources));
    if (canLoadEmbeddings && !groupIds.empty()) {
        std::expected<muzaiten::native::SqliteStmt, std::string> eq = std::unexpected(std::string());
        if (qualifiedMode) {
            eq = db.prepare(
                "SELECT e.content_group_id, e.dim, e.vector, o.path, o.file_version, o.content_key"
                " FROM embeddings e"
                " JOIN analysis_embedding_sources o"
                "   ON o.content_group_id = e.content_group_id AND o.generation_id = e.generation_id"
                " WHERE e.generation_id = ? AND e.dim = ?"
                " ORDER BY e.content_group_id;");
            if (eq) {
                eq->bind(1, activeGen.id);
                eq->bind(2, activeGen.vectorDimension);
            }
        } else if (schemaVersion >= 5) {
            eq = db.prepare(
                "SELECT content_group_id, dim, vector FROM embeddings"
                " WHERE generation_id = ? AND dim = ? ORDER BY content_group_id;");
            if (eq) {
                eq->bind(1, activeGen.id);
                eq->bind(2, activeGen.vectorDimension);
            }
        } else {
            eq = db.prepare(
                "SELECT content_group_id, dim, vector, model, version FROM embeddings"
                " WHERE dim = ? ORDER BY content_group_id;");
            if (eq) {
                eq->bind(1, activeGen.vectorDimension);
            }
        }
        if (eq) {
            bool legacyMismatch = false;
            while (auto row = eq->step()) {
                if (!*row) break;
                const qint64 gid = eq->columnInt64(0);
                const auto gIt = groupIdToIdx.constFind(gid);
                if (gIt == groupIdToIdx.cend()) continue;
                const std::uint32_t gIdx = gIt.value();
                if (!qualifiedMode && schemaVersion < 5) {
                    if (SqlUtil::columnString(*eq, 3) != activeGen.model
                        || SqlUtil::columnString(*eq, 4) != activeGen.featureRevision) {
                        legacyMismatch = true;
                        break;
                    }
                }
                if (qualifiedMode) {
                    const auto repIt = repByGroup.constFind(gid);
                    if (repIt == repByGroup.cend() || repIt->fileVersion.empty()) continue;
                    const std::string oPath = eq->columnText(3);
                    const std::string oVer = eq->columnText(4);
                    const std::string oKey = eq->columnIsNull(5) ? std::string{} : eq->columnText(5);
                    const bool matchRep = (oPath == repIt->path
                        && AnalysisSource::versionMatchesPersisted(oVer, repIt->fileVersion));
                    const bool matchKey = (!oKey.empty() && !repIt->contentKey.empty() && oKey == repIt->contentKey);
                    if (!matchRep && !matchKey) continue;
                }
                const int dim = eq->columnInt(1);
                if (dim != activeGen.vectorDimension) continue;
                if (!decodeNormalizedFloat16(SqlUtil::columnBytes(*eq, 2), dim, embeddingsF16)) continue;
                const auto embRow = static_cast<std::int32_t>(embRowToGroupIdx.size());
                groupToEmbRow[gIdx] = embRow;
                embRowToGroupIdx.push_back(gIdx);
            }
            if (legacyMismatch) {
                std::fill(groupToEmbRow.begin(), groupToEmbRow.end(), -1);
                embRowToGroupIdx.clear();
                embeddingsF16.clear();
            }
        }
    }

    // 5. CSR neighbor graph
    std::vector<std::uint64_t> neighborOffsets(groupIds.size() + 1, 0u);
    std::vector<PackedNeighbor> neighborEdges;
    std::int32_t neighborTopK = 0;

    bool graphQualified = !qualifiedMode;
    if (qualifiedMode && activeGen.valid() && hasNeighborGraph) {
        if (auto gq = db.prepare("SELECT 1 FROM analysis_neighbor_graph WHERE generation_id = ?;")) {
            gq->bind(1, activeGen.id);
            auto row = gq->step();
            graphQualified = row.has_value() && *row;
        } else {
            graphQualified = false;
        }
    }

    if (graphQualified && !embRowToGroupIdx.empty() && hasTable(db, "track_neighbors")) {
        // Streaming single pass ordered by (content_group_id, rank). Since groupIds
        // is sorted ascending, content_group_id advances monotonically.
        std::expected<muzaiten::native::SqliteStmt, std::string> nq = std::unexpected(std::string());
        if (schemaVersion >= 5) {
            nq = db.prepare(
                "SELECT content_group_id, neighbor_group_id, cosine, top_k"
                " FROM track_neighbors"
                " WHERE generation_id = ? AND algorithm_revision = 'cosine-blockwise-v1'"
                "   AND rank BETWEEN 1 AND top_k"
                " ORDER BY content_group_id, rank;");
            if (nq) nq->bind(1, activeGen.id);
        } else {
            nq = db.prepare(
                "SELECT content_group_id, neighbor_group_id, cosine, 0"
                " FROM track_neighbors ORDER BY content_group_id, rank;");
        }
        if (nq) {
            std::size_t currentGroupCursor = 0;
            qint64 lastSrcGid = std::numeric_limits<qint64>::min();
            std::uint32_t lastSrcIdx = 0;
            bool lastSrcValid = false;

            while (auto row = nq->step()) {
                if (!*row) break;
                const qint64 srcGid = nq->columnInt64(0);
                if (srcGid != lastSrcGid) {
                    lastSrcGid = srcGid;
                    const auto srcIt = groupIdToIdx.constFind(srcGid);
                    if (srcIt != groupIdToIdx.cend() && groupToEmbRow[srcIt.value()] >= 0) {
                        lastSrcIdx = srcIt.value();
                        lastSrcValid = true;
                        while (currentGroupCursor <= lastSrcIdx) {
                            neighborOffsets[currentGroupCursor] = neighborEdges.size();
                            ++currentGroupCursor;
                        }
                    } else {
                        lastSrcValid = false;
                    }
                }
                if (!lastSrcValid) continue;

                const qint64 dstGid = nq->columnInt64(1);
                const auto dstIt = groupIdToIdx.constFind(dstGid);
                if (dstIt == groupIdToIdx.cend() || groupToEmbRow[dstIt.value()] < 0) continue;
                const double cosVal = nq->columnDouble(2);
                if (!std::isfinite(cosVal)) continue;
                if (schemaVersion >= 5) {
                    const std::int32_t rowTopK = nq->columnInt(3);
                    if (rowTopK > 0) {
                        neighborTopK = (neighborTopK == 0) ? rowTopK : std::min(neighborTopK, rowTopK);
                    }
                }
                neighborEdges.push_back(PackedNeighbor{dstIt.value(), static_cast<float>(cosVal)});
            }
            while (currentGroupCursor <= groupIds.size()) {
                neighborOffsets[currentGroupCursor] = neighborEdges.size();
                ++currentGroupCursor;
            }
        }
    }

    // Guard against concurrent modification during compilation.
    const std::string stampAfter = computeStamp(featuresDbPath, qualifiedMode);
    if (stampAfter != stampBefore) {
        return fail(QStringLiteral("Feature store changed during projection compilation"));
    }

    FeaturesMeta meta{};
    meta.schemaVersion = schemaVersion;
    meta.flags = qualifiedMode ? kMetaFlagQualified : 0u;
    meta.generationId = activeGen.valid() ? activeGen.id : -1;
    meta.vectorDim = activeGen.valid() ? activeGen.vectorDimension : 0;
    meta.neighborTopK = neighborTopK;
    const auto [capOff, capLen] = strings.add(activeGen.capability.toStdString());
    const auto [modOff, modLen] = strings.add(activeGen.model.toStdString());
    const auto [chkOff, chkLen] = strings.add(activeGen.checkpointSha256.toStdString());
    const auto [revOff, revLen] = strings.add(activeGen.featureRevision.toStdString());
    meta.capabilityOff = capOff;
    meta.capabilityLen = capLen;
    meta.modelOff = modOff;
    meta.modelLen = modLen;
    meta.checkpointOff = chkOff;
    meta.checkpointLen = chkLen;
    meta.revisionOff = revOff;
    meta.revisionLen = revLen;

    const std::array<SectionSpec, 13> sections{{
        {kSecMeta, 8, std::as_bytes(std::span(&meta, 1))},
        {kSecGroupIds, 8, asBytes(groupIds)},
        {kSecScalars, 4, asBytes(scalars)},
        {kSecGroupToEmbRow, 4, asBytes(groupToEmbRow)},
        {kSecEmbRowToGroupIdx, 4, asBytes(embRowToGroupIdx)},
        {kSecEmbeddingsF16, 64, asBytes(embeddingsF16)},
        {kSecNeighborOffsets, 8, asBytes(neighborOffsets)},
        {kSecNeighborEdges, 8, asBytes(neighborEdges)},
        {kSecPathEntries, 4, asBytes(pathEntries)},
        {kSecGroupPathOffsets, 4, asBytes(groupPathOffsets)},
        {kSecGroupPathIndices, 4, asBytes(groupPathIndices)},
        {kSecContentKeys, 8, asBytes(contentKeys)},
        {kSecStrings, 1, asBytes(strings.bytes)},
    }};

    std::string writeErr;
    const bool ok = writeMappedProjection(indexPath.toStdString(), kMagic, kFormatVersion, stampBefore, sections, &writeErr);
    if (!ok && errorOut) *errorOut = QString::fromStdString(writeErr);
    return ok;
}

std::shared_ptr<const FeaturesProjection> FeaturesProjection::open(const QString &featuresDbPath,
                                                                   const QString &indexPath,
                                                                   bool qualifiedMode,
                                                                   const OpenOptions &options,
                                                                   OpenFailure *failureOut)
{
    OpenOptions effective = options;
    std::string computedStamp;
    if (effective.expectedStamp.empty() && !featuresDbPath.isEmpty()) {
        computedStamp = computeStamp(featuresDbPath, qualifiedMode);
        if (computedStamp.empty()) {
            if (failureOut) *failureOut = OpenFailure::NotFound;
            return nullptr;
        }
        effective.expectedStamp = computedStamp;
    }

    auto opened = openMappedProjection(indexPath.toStdString(), kMagic, kFormatVersion, effective);
    if (!opened) {
        if (failureOut) *failureOut = opened.failure;
        return nullptr;
    }

    const auto &snap = opened.snapshot;
    const auto metaSec = snap->sectionAs<FeaturesMeta>(kSecMeta);
    const auto groupIds = snap->sectionAs<qint64>(kSecGroupIds);
    const auto scalars = snap->sectionAs<PackedScalars>(kSecScalars);
    const auto groupToEmb = snap->sectionAs<std::int32_t>(kSecGroupToEmbRow);
    const auto embToGroup = snap->sectionAs<std::uint32_t>(kSecEmbRowToGroupIdx);
    const auto embF16 = snap->sectionAs<std::uint16_t>(kSecEmbeddingsF16);
    const auto neighOff = snap->sectionAs<std::uint64_t>(kSecNeighborOffsets);
    const auto neighEdges = snap->sectionAs<PackedNeighbor>(kSecNeighborEdges);
    const auto paths = snap->sectionAs<PackedPathEntry>(kSecPathEntries);
    const auto groupPathOff = snap->sectionAs<std::uint32_t>(kSecGroupPathOffsets);
    const auto groupPathIdx = snap->sectionAs<std::uint32_t>(kSecGroupPathIndices);
    const auto contentKeys = snap->sectionAs<ContentKeySlot>(kSecContentKeys);
    const auto strPool = snap->sectionAs<char>(kSecStrings);

    const auto bad = [&]() -> std::shared_ptr<const FeaturesProjection> {
        if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
        return nullptr;
    };

    if (!metaSec || metaSec->size() != 1 || !groupIds || !scalars || !groupToEmb || !embToGroup
        || !embF16 || !neighOff || !neighEdges || !paths || !groupPathOff || !groupPathIdx
        || !contentKeys || !strPool) {
        return bad();
    }

    const FeaturesMeta &m = (*metaSec)[0];
    const std::size_t G = groupIds->size();
    const std::size_t E = embToGroup->size();
    if (scalars->size() != G || groupToEmb->size() != G
        || neighOff->size() != G + 1 || groupPathOff->size() != G + 1) {
        return bad();
    }
    if (m.vectorDim < 0 || (E > 0 && m.vectorDim == 0)) return bad();
    if (E > 0 && embF16->size() != E * static_cast<std::size_t>(m.vectorDim)) return bad();
    if ((*neighOff)[G] != neighEdges->size()) return bad();
    if ((*groupPathOff)[G] != groupPathIdx->size()) return bad();

    const auto checkStr = [&](std::uint32_t off, std::uint32_t len) -> bool {
        return static_cast<std::size_t>(off) <= strPool->size()
            && static_cast<std::size_t>(len) <= strPool->size() - off;
    };
    if (!checkStr(m.capabilityOff, m.capabilityLen) || !checkStr(m.modelOff, m.modelLen)
        || !checkStr(m.checkpointOff, m.checkpointLen) || !checkStr(m.revisionOff, m.revisionLen)) {
        return bad();
    }

    auto proj = std::shared_ptr<FeaturesProjection>(new FeaturesProjection());
    proj->m_snapshot = snap;
    proj->m_schemaVersion = m.schemaVersion;
    proj->m_qualified = (m.flags & kMetaFlagQualified) != 0;
    proj->m_generationId = m.generationId;
    proj->m_vectorDim = m.vectorDim;
    proj->m_neighborTopK = m.neighborTopK;
    proj->m_groupIds = *groupIds;
    proj->m_scalars = *scalars;
    proj->m_groupToEmbRow = *groupToEmb;
    proj->m_embRowToGroupIdx = *embToGroup;
    proj->m_embeddingsF16 = *embF16;
    proj->m_neighborOffsets = *neighOff;
    proj->m_neighborEdges = *neighEdges;
    proj->m_pathEntries = *paths;
    proj->m_groupPathOffsets = *groupPathOff;
    proj->m_groupPathIndices = *groupPathIdx;
    proj->m_contentKeys = *contentKeys;
    proj->m_strings = *strPool;
    proj->m_capability = proj->stringSlice(m.capabilityOff, m.capabilityLen);
    proj->m_model = proj->stringSlice(m.modelOff, m.modelLen);
    proj->m_checkpointSha256 = proj->stringSlice(m.checkpointOff, m.checkpointLen);
    proj->m_featureRevision = proj->stringSlice(m.revisionOff, m.revisionLen);

    if (failureOut) *failureOut = OpenFailure::None;
    return proj;
}

std::shared_ptr<const FeaturesProjection> FeaturesProjection::openOrBuild(const QString &featuresDbPath,
                                                                          const QString &indexPath,
                                                                          bool qualifiedMode,
                                                                          QString *errorOut)
{
    OpenFailure failure = OpenFailure::None;
    if (auto existing = open(featuresDbPath, indexPath, qualifiedMode, {}, &failure)) {
        return existing;
    }
    if (failure == OpenFailure::DisabledByEnv || failure == OpenFailure::NonLocalFilesystem) {
        return nullptr;
    }
    if (!isPathMmapSafe(indexPath.toStdString())) {
        return nullptr;
    }
    if (!build(featuresDbPath, indexPath, qualifiedMode, errorOut)) {
        return nullptr;
    }
    return open(featuresDbPath, indexPath, qualifiedMode, {}, &failure);
}

std::string_view FeaturesProjection::stringSlice(std::uint32_t offset, std::uint32_t len) const noexcept
{
    if (len == 0 || static_cast<std::size_t>(offset) + len > m_strings.size()) return {};
    return {m_strings.data() + offset, len};
}

FeatureStore::SemanticGeneration FeaturesProjection::activeGeneration() const
{
    FeatureStore::SemanticGeneration gen;
    gen.id = m_generationId;
    gen.vectorDimension = m_vectorDim;
    gen.capability = QString::fromUtf8(m_capability.data(), static_cast<qsizetype>(m_capability.size()));
    gen.model = QString::fromUtf8(m_model.data(), static_cast<qsizetype>(m_model.size()));
    gen.checkpointSha256 = QString::fromUtf8(m_checkpointSha256.data(), static_cast<qsizetype>(m_checkpointSha256.size()));
    gen.featureRevision = QString::fromUtf8(m_featureRevision.data(), static_cast<qsizetype>(m_featureRevision.size()));
    return gen;
}

std::optional<std::uint32_t> FeaturesProjection::groupIndex(qint64 groupId) const noexcept
{
    const auto it = std::lower_bound(m_groupIds.begin(), m_groupIds.end(), groupId);
    if (it == m_groupIds.end() || *it != groupId) return std::nullopt;
    return static_cast<std::uint32_t>(it - m_groupIds.begin());
}

FeatureStore::Scalars FeaturesProjection::scalarsForGroupIdx(std::uint32_t groupIdx) const noexcept
{
    FeatureStore::Scalars out;
    if (groupIdx >= m_scalars.size()) return out;
    const PackedScalars &s = m_scalars[groupIdx];
    if (s.valid == 0) return out;
    out.tempoBpm = s.tempoBpm;
    out.loudness = s.loudnessLufs;
    out.energy = s.energy;
    out.brightness = s.brightness;
    out.valid = true;
    return out;
}

FeatureStore::Scalars FeaturesProjection::scalarsForGroup(qint64 groupId) const noexcept
{
    const auto idx = groupIndex(groupId);
    return idx ? scalarsForGroupIdx(*idx) : FeatureStore::Scalars{};
}

bool FeaturesProjection::hasEmbeddingForGroupIdx(std::uint32_t groupIdx) const noexcept
{
    return groupIdx < m_groupToEmbRow.size() && m_groupToEmbRow[groupIdx] >= 0;
}

QVector<float> FeaturesProjection::embeddingForGroupIdx(std::uint32_t groupIdx) const
{
    QVector<float> out;
    if (groupIdx >= m_groupToEmbRow.size() || m_vectorDim <= 0) return out;
    const std::int32_t row = m_groupToEmbRow[groupIdx];
    if (row < 0) return out;
    const std::size_t base = static_cast<std::size_t>(row) * static_cast<std::size_t>(m_vectorDim);
    if (base + static_cast<std::size_t>(m_vectorDim) > m_embeddingsF16.size()) return out;
    out.resize(m_vectorDim);
    for (int i = 0; i < m_vectorDim; ++i) {
        out[i] = halfToFloat(m_embeddingsF16[base + static_cast<std::size_t>(i)]);
    }
    return out;
}

QVector<float> FeaturesProjection::embeddingForGroup(qint64 groupId) const
{
    const auto idx = groupIndex(groupId);
    return idx ? embeddingForGroupIdx(*idx) : QVector<float>{};
}

std::span<const PackedNeighbor> FeaturesProjection::rawNeighborsForGroupIdx(std::uint32_t groupIdx) const noexcept
{
    if (groupIdx >= m_groupIds.size() || m_neighborOffsets.size() <= groupIdx + 1) return {};
    const std::uint64_t begin = m_neighborOffsets[groupIdx];
    const std::uint64_t end = m_neighborOffsets[groupIdx + 1];
    if (begin > end || end > m_neighborEdges.size()) return {};
    return m_neighborEdges.subspan(static_cast<std::size_t>(begin), static_cast<std::size_t>(end - begin));
}

QList<QPair<qint64, double>> FeaturesProjection::neighborsOfGroup(qint64 groupId, int limit) const
{
    QList<QPair<qint64, double>> out;
    if (limit <= 0) return out;
    if (m_schemaVersion >= 5 && m_neighborTopK > 0 && limit > m_neighborTopK) return out;
    const auto idx = groupIndex(groupId);
    if (!idx) return out;
    const auto edges = rawNeighborsForGroupIdx(*idx);
    const std::size_t count = std::min<std::size_t>(edges.size(), static_cast<std::size_t>(limit));
    out.reserve(static_cast<qsizetype>(count));
    for (std::size_t i = 0; i < count; ++i) {
        const PackedNeighbor &e = edges[i];
        if (e.neighborGroupIdx < m_groupIds.size()) {
            out.push_back({m_groupIds[e.neighborGroupIdx], e.cosine()});
        }
    }
    return out;
}

std::optional<FeaturesProjection::PathMatch> FeaturesProjection::findPath(std::string_view utf8Path) const noexcept
{
    if (utf8Path.empty() || m_pathEntries.empty()) return std::nullopt;
    std::size_t lo = 0;
    std::size_t hi = m_pathEntries.size();
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        const PackedPathEntry &entry = m_pathEntries[mid];
        const std::string_view candidate = stringSlice(entry.pathOffset, entry.pathLen);
        if (candidate < utf8Path) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo >= m_pathEntries.size()) return std::nullopt;
    const PackedPathEntry &entry = m_pathEntries[lo];
    if (stringSlice(entry.pathOffset, entry.pathLen) != utf8Path) return std::nullopt;
    if (entry.groupIdx >= m_groupIds.size()) return std::nullopt;
    return PathMatch{
        entry.groupIdx,
        m_groupIds[entry.groupIdx],
        stringSlice(entry.versionOffset, entry.versionLen),
        stringSlice(entry.contentKeyOffset, entry.contentKeyLen),
    };
}

QVector<qint64> FeaturesProjection::groupsForContentKey(std::string_view contentKey) const
{
    QVector<qint64> groups;
    if (contentKey.empty() || m_contentKeys.empty()) return groups;
    const std::uint64_t h = xxh64(contentKey);
    const auto it = std::lower_bound(m_contentKeys.begin(), m_contentKeys.end(), h,
        [](const ContentKeySlot &slot, std::uint64_t target) { return slot.hash < target; });
    for (auto cur = it; cur != m_contentKeys.end() && cur->hash == h; ++cur) {
        if (cur->pathEntryIdx >= m_pathEntries.size()) continue;
        const PackedPathEntry &entry = m_pathEntries[cur->pathEntryIdx];
        if (stringSlice(entry.contentKeyOffset, entry.contentKeyLen) != contentKey) continue;
        if (entry.groupIdx >= m_groupIds.size()) continue;
        const qint64 gid = m_groupIds[entry.groupIdx];
        if (!groups.contains(gid)) groups.push_back(gid);
    }
    return groups;
}

std::span<const std::uint32_t> FeaturesProjection::pathIndicesInGroupIdx(std::uint32_t groupIdx) const noexcept
{
    if (groupIdx >= m_groupIds.size() || m_groupPathOffsets.size() <= groupIdx + 1) return {};
    const std::uint32_t begin = m_groupPathOffsets[groupIdx];
    const std::uint32_t end = m_groupPathOffsets[groupIdx + 1];
    if (begin > end || end > m_groupPathIndices.size()) return {};
    return m_groupPathIndices.subspan(begin, end - begin);
}

std::string_view FeaturesProjection::pathAt(std::uint32_t pathEntryIdx) const noexcept
{
    if (pathEntryIdx >= m_pathEntries.size()) return {};
    const PackedPathEntry &e = m_pathEntries[pathEntryIdx];
    return stringSlice(e.pathOffset, e.pathLen);
}

QStringList FeaturesProjection::pathsInGroup(qint64 groupId) const
{
    QStringList out;
    const auto idx = groupIndex(groupId);
    if (!idx) return out;
    const auto indices = pathIndicesInGroupIdx(*idx);
    out.reserve(static_cast<qsizetype>(indices.size()));
    for (std::uint32_t pIdx : indices) {
        const std::string_view sv = pathAt(pIdx);
        if (!sv.empty()) out.push_back(QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size())));
    }
    return out;
}

QVector<FeaturesProjection::RankedGroup> FeaturesProjection::rankQuery(
    std::span<const float> queryVector,
    int limit,
    const std::function<bool(qint64)> &acceptGroup) const
{
    QVector<RankedGroup> result;
    if (limit <= 0 || m_vectorDim <= 0 || static_cast<int>(queryVector.size()) != m_vectorDim
        || m_embRowToGroupIdx.empty()) {
        return result;
    }

    std::vector<float> normQuery(static_cast<std::size_t>(m_vectorDim));
    double normSq = 0.0;
    for (int i = 0; i < m_vectorDim; ++i) {
        const float v = queryVector[static_cast<std::size_t>(i)];
        if (!std::isfinite(v)) return result;
        normQuery[static_cast<std::size_t>(i)] = v;
        normSq += static_cast<double>(v) * static_cast<double>(v);
    }
    if (!(normSq > 0.0) || !std::isfinite(normSq)) return result;
    const float invNorm = static_cast<float>(1.0 / std::sqrt(normSq));
    for (float &v : normQuery) v *= invNorm;

    const std::size_t dim = static_cast<std::size_t>(m_vectorDim);
    const std::size_t cap = static_cast<std::size_t>(limit);
    const auto worse = [](const RankedGroup &a, const RankedGroup &b) noexcept {
        if (a.score != b.score) return a.score > b.score; // min-heap root has lowest score
        return a.groupId < b.groupId;                     // tie-break: keep smaller groupId
    };

    std::vector<RankedGroup> heap;
    heap.reserve(std::min<std::size_t>(cap + 1, m_embRowToGroupIdx.size()));

    for (std::size_t row = 0; row < m_embRowToGroupIdx.size(); ++row) {
        const std::uint32_t gIdx = m_embRowToGroupIdx[row];
        if (gIdx >= m_groupIds.size()) continue;
        const qint64 gid = m_groupIds[gIdx];
        if (acceptGroup && !acceptGroup(gid)) continue;
        const float score = dotHalfWithFloat(m_embeddingsF16.data() + row * dim, normQuery.data(), dim);
        if (!std::isfinite(score)) continue;
        const RankedGroup candidate{gid, gIdx, score};
        if (heap.size() < cap) {
            heap.push_back(candidate);
            if (heap.size() == cap) std::make_heap(heap.begin(), heap.end(), worse);
        } else if (worse(candidate, heap.front())) {
            std::pop_heap(heap.begin(), heap.end(), worse);
            heap.back() = candidate;
            std::push_heap(heap.begin(), heap.end(), worse);
        }
    }

    std::sort(heap.begin(), heap.end(), [](const RankedGroup &a, const RankedGroup &b) noexcept {
        if (a.score != b.score) return a.score > b.score;
        return a.groupId < b.groupId;
    });
    result.reserve(static_cast<qsizetype>(heap.size()));
    for (const RankedGroup &r : heap) result.push_back(r);
    return result;
}

} // namespace muzaiten::projections
