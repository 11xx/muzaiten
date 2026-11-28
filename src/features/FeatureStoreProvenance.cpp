#include "features/FeatureStoreProvenance.h"

#include "features/AnalysisSource.h"
#include "features/FeatureStoreLock.h"
#include "indexer/DspVersion.h"

#include <QFileInfo>
#include <QHash>
#include <QLockFile>
#include <QSet>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <QVariant>

namespace FeatureStoreProvenance {
namespace {

class ScopedDb final {
public:
    ScopedDb(const QString &path, bool readOnly)
        : m_name(QStringLiteral("muzaiten-prov-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)))
        , m_db(QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_name))
    {
        m_db.setDatabaseName(path);
        m_db.setConnectOptions(readOnly
            ? QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=1500")
            : QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
        m_open = m_db.open();
    }

    ~ScopedDb()
    {
        if (m_db.isValid()) m_db.close();
        m_db = QSqlDatabase();
        QSqlDatabase::removeDatabase(m_name);
    }

    bool isOpen() const { return m_open; }
    QSqlDatabase &db() { return m_db; }

private:
    QString m_name;
    QSqlDatabase m_db;
    bool m_open = false;
};

QString metaValue(QSqlDatabase &db, const QString &key)
{
    QSqlQuery q(db);
    q.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"));
    q.addBindValue(key);
    if (!q.exec() || !q.next()) return {};
    return q.value(0).toString();
}

qint64 scalarCount(QSqlDatabase &db, const QString &sql)
{
    QSqlQuery q(db);
    if (!q.exec(sql) || !q.next()) return 0;
    return q.value(0).toLongLong();
}

bool hasTable(const QSqlDatabase &db, const QString &name)
{
    return db.tables().contains(name);
}

enum class Eligibility {
    NotNeeded,
    NativeStore,
    AlreadyBackfilled,
    Eligible,
};

Eligibility inspectEligibility(QSqlDatabase &db)
{
    if (!hasTable(db, QStringLiteral("meta")) || !hasTable(db, QStringLiteral("files"))) {
        return Eligibility::NotNeeded;
    }
    const int schema = metaValue(db, QStringLiteral("schema_version")).toInt();
    if (schema < 5) {
        return Eligibility::NotNeeded;
    }
    if (metaValue(db, QStringLiteral("provenance_native")) == QLatin1String("1")) {
        return Eligibility::NativeStore;
    }
    if (metaValue(db, QStringLiteral("provenance_backfill_v1")) == QLatin1String("1")) {
        return Eligibility::AlreadyBackfilled;
    }
    if (hasTable(db, QStringLiteral("analysis_file_sources"))
        && scalarCount(db, QStringLiteral("SELECT COUNT(*) FROM analysis_file_sources")) > 0) {
        return Eligibility::AlreadyBackfilled;
    }
    if (scalarCount(db, QStringLiteral("SELECT COUNT(*) FROM files WHERE status = 'ok'")) <= 0) {
        return Eligibility::NotNeeded;
    }
    return Eligibility::Eligible;
}

bool execSql(QSqlDatabase &db, const QString &sql, QString *errorOut)
{
    QSqlQuery q(db);
    if (!q.exec(sql)) {
        if (errorOut) *errorOut = q.lastError().text();
        return false;
    }
    return true;
}

} // namespace

bool needsBackfill(const QString &featuresPath)
{
    if (featuresPath.isEmpty() || !QFileInfo::exists(featuresPath)) return false;
    ScopedDb conn(featuresPath, /*readOnly=*/true);
    if (!conn.isOpen()) return false;
    {
        QSqlQuery pragma(conn.db());
        (void)pragma.exec(QStringLiteral("PRAGMA query_only=ON"));
        (void)pragma.exec(QStringLiteral("PRAGMA mmap_size=0"));
    }
    return inspectEligibility(conn.db()) == Eligibility::Eligible;
}

BackfillResult backfill(const QString &featuresPath, const QList<WitnessEntry> &witnesses)
{
    BackfillResult result;
    if (featuresPath.isEmpty() || !QFileInfo::exists(featuresPath)) return result;

    const QString lockFile = FeatureStoreLock::lockPath(featuresPath);
    if (lockFile.isEmpty()) {
        result.error = QStringLiteral("Could not resolve feature store lock path");
        return result;
    }
    QLockFile lock(lockFile);
    if (!lock.tryLock(0)) {
        result.lockBusy = true;
        return result;
    }

    ScopedDb conn(featuresPath, /*readOnly=*/false);
    if (!conn.isOpen()) {
        result.error = conn.db().lastError().text();
        return result;
    }
    QSqlDatabase &db = conn.db();
    (void)execSql(db, QStringLiteral("PRAGMA busy_timeout=5000"), nullptr);
    (void)execSql(db, QStringLiteral("PRAGMA synchronous=NORMAL"), nullptr);
    (void)execSql(db, QStringLiteral("PRAGMA mmap_size=0"), nullptr);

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

    QHash<QString, ScanReadWitness> byPath;
    byPath.reserve(witnesses.size());
    for (const WitnessEntry &entry : witnesses) {
        if (!entry.path.isEmpty()) {
            byPath.insert(entry.path, entry.witness);
        }
    }

    if (!db.transaction()) {
        result.error = db.lastError().text();
        return result;
    }

    const auto rollback = [&] {
        db.rollback();
        return result;
    };

    // Ensure provenance tables exist with identical schemas to FeaturesMain / features-clap.
    if (!execSql(db, QStringLiteral(
            "CREATE TABLE IF NOT EXISTS analysis_file_sources("
            " path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT)"),
            &result.error)
        || !execSql(db, QStringLiteral(
            "CREATE INDEX IF NOT EXISTS idx_analysis_source_key ON analysis_file_sources(content_key)"),
            &result.error)
        || !execSql(db, QStringLiteral(
            "CREATE TABLE IF NOT EXISTS analysis_scalar_adoptions("
            " content_group_id INTEGER PRIMARY KEY, path TEXT NOT NULL, file_version TEXT NOT NULL)"),
            &result.error)
        || !execSql(db, QStringLiteral(
            "CREATE TABLE IF NOT EXISTS analysis_embedding_sources("
            " content_group_id INTEGER NOT NULL, generation_id INTEGER NOT NULL,"
            " path TEXT NOT NULL, file_version TEXT NOT NULL, content_key TEXT,"
            " PRIMARY KEY(content_group_id, generation_id))"),
            &result.error)
        || !execSql(db, QStringLiteral(
            "CREATE TABLE IF NOT EXISTS analysis_neighbor_graph(generation_id INTEGER PRIMARY KEY)"),
            &result.error)) {
        return rollback();
    }

    // Load fresh per-file scalars set if file_features exists.
    QSet<QString> freshFileFeatures;
    if (hasTable(db, QStringLiteral("file_features"))) {
        QSqlQuery ff(db);
        ff.prepare(QStringLiteral("SELECT path FROM file_features WHERE version = ? AND extractor = 'muzaiten-dsp'"));
        ff.addBindValue(QLatin1String(Dsp::kDspVersion));
        if (ff.exec()) {
            while (ff.next()) freshFileFeatures.insert(ff.value(0).toString());
        }
    }

    // Load fresh group features set.
    QSet<qint64> freshGroupFeatures;
    if (hasTable(db, QStringLiteral("features"))) {
        QSqlQuery gf(db);
        gf.prepare(QStringLiteral("SELECT content_group_id FROM features WHERE version = ? AND extractor = 'muzaiten-dsp'"));
        gf.addBindValue(QLatin1String(Dsp::kDspVersion));
        if (gf.exec()) {
            while (gf.next()) freshGroupFeatures.insert(gf.value(0).toLongLong());
        }
    }

    // Track each group's MIN(path) representative and matched version.
    QHash<qint64, QString> groupRepPath;
    QHash<QString, QString> matchedVersionByPath;
    QSqlQuery insertSource(db);
    if (!insertSource.prepare(QStringLiteral(
            "INSERT OR REPLACE INTO analysis_file_sources(path, file_version, content_key, scalar_version)"
            " VALUES(?, ?, NULL, ?)"))) {
        result.error = insertSource.lastError().text();
        return rollback();
    }

    QSqlQuery scanFiles(db);
    if (!scanFiles.exec(QStringLiteral(
            "SELECT path, mtime, size, content_group_id FROM files WHERE status = 'ok' ORDER BY path"))) {
        result.error = scanFiles.lastError().text();
        return rollback();
    }
    const QString expectedDsp = QLatin1String(Dsp::kDspVersion);
    while (scanFiles.next()) {
        const QString path = scanFiles.value(0).toString();
        const qint64 mtime = scanFiles.value(1).toLongLong();
        const qint64 size = scanFiles.value(2).toLongLong();
        const bool hasGroup = !scanFiles.value(3).isNull();
        const qint64 groupId = hasGroup ? scanFiles.value(3).toLongLong() : -1;
        if (hasGroup && !groupRepPath.contains(groupId)) {
            // Query is ORDER BY path, so the first ok row per group is MIN(path).
            groupRepPath.insert(groupId, path);
        }
        const auto it = byPath.constFind(path);
        if (it == byPath.cend()) continue;
        const ScanReadWitness &witness = it.value();
        if (witness.signature.size != size || witness.signature.mtimeSeconds != mtime) continue;

        const QString version = AnalysisSource::version(witness);
        const bool hasFileScalar = freshFileFeatures.contains(path);
        insertSource.bindValue(0, path);
        insertSource.bindValue(1, version);
        insertSource.bindValue(2, hasFileScalar ? QVariant(expectedDsp) : QVariant());
        if (!insertSource.exec()) {
            result.error = insertSource.lastError().text();
            return rollback();
        }
        matchedVersionByPath.insert(path, version);
        ++result.matchedFiles;
        if (hasFileScalar) ++result.matchedScalars;
    }

    // Backfill analysis_scalar_adoptions for groups whose representative matched
    // and whose group features row is fresh but lacks a matching file_features row.
    if (!freshGroupFeatures.isEmpty()) {
        QSqlQuery insertAdoption(db);
        if (!insertAdoption.prepare(QStringLiteral(
                "INSERT OR REPLACE INTO analysis_scalar_adoptions(content_group_id, path, file_version)"
                " VALUES(?, ?, ?)"))) {
            result.error = insertAdoption.lastError().text();
            return rollback();
        }
        for (auto it = groupRepPath.cbegin(); it != groupRepPath.cend(); ++it) {
            const qint64 groupId = it.key();
            const QString &repPath = it.value();
            if (!freshGroupFeatures.contains(groupId) || freshFileFeatures.contains(repPath)) continue;
            const auto verIt = matchedVersionByPath.constFind(repPath);
            if (verIt == matchedVersionByPath.cend()) continue;
            insertAdoption.bindValue(0, groupId);
            insertAdoption.bindValue(1, repPath);
            insertAdoption.bindValue(2, verIt.value());
            if (!insertAdoption.exec()) {
                result.error = insertAdoption.lastError().text();
                return rollback();
            }
            ++result.matchedScalars;
        }
    }

    // Backfill analysis_embedding_sources & analysis_neighbor_graph for the
    // active valid semantic generation.
    qint64 activeGenId = -1;
    if (hasTable(db, QStringLiteral("semantic_generations")) && hasTable(db, QStringLiteral("embeddings"))) {
        QSqlQuery genQ(db);
        if (genQ.exec(QStringLiteral(
                "SELECT id FROM semantic_generations WHERE active <> 0"
                " AND length(checkpoint_sha256) = 64 AND feature_revision <> 'unknown'"
                " ORDER BY id DESC LIMIT 1"))
            && genQ.next()) {
            activeGenId = genQ.value(0).toLongLong();
        }
    }
    if (activeGenId >= 0) {
        QSqlQuery insertEmb(db);
        if (!insertEmb.prepare(QStringLiteral(
                "INSERT OR REPLACE INTO analysis_embedding_sources"
                "(content_group_id, generation_id, path, file_version, content_key)"
                " VALUES(?, ?, ?, ?, NULL)"))) {
            result.error = insertEmb.lastError().text();
            return rollback();
        }
        QSqlQuery embQ(db);
        embQ.prepare(QStringLiteral("SELECT content_group_id FROM embeddings WHERE generation_id = ?"));
        embQ.addBindValue(activeGenId);
        if (!embQ.exec()) {
            result.error = embQ.lastError().text();
            return rollback();
        }
        while (embQ.next()) {
            const qint64 groupId = embQ.value(0).toLongLong();
            const auto repIt = groupRepPath.constFind(groupId);
            if (repIt == groupRepPath.cend()) continue;
            const auto verIt = matchedVersionByPath.constFind(repIt.value());
            if (verIt == matchedVersionByPath.cend()) continue;
            insertEmb.bindValue(0, groupId);
            insertEmb.bindValue(1, activeGenId);
            insertEmb.bindValue(2, repIt.value());
            insertEmb.bindValue(3, verIt.value());
            if (!insertEmb.exec()) {
                result.error = insertEmb.lastError().text();
                return rollback();
            }
            ++result.matchedEmbeddings;
        }
        if (result.matchedEmbeddings > 0 && hasTable(db, QStringLiteral("track_neighbors"))) {
            QSqlQuery hasNeighbors(db);
            hasNeighbors.prepare(QStringLiteral(
                "SELECT 1 FROM track_neighbors WHERE generation_id = ?"
                " AND algorithm_revision = 'cosine-blockwise-v1' LIMIT 1"));
            hasNeighbors.addBindValue(activeGenId);
            if (hasNeighbors.exec() && hasNeighbors.next()) {
                QSqlQuery insertGraph(db);
                insertGraph.prepare(QStringLiteral(
                    "INSERT OR REPLACE INTO analysis_neighbor_graph(generation_id) VALUES(?)"));
                insertGraph.addBindValue(activeGenId);
                if (!insertGraph.exec()) {
                    result.error = insertGraph.lastError().text();
                    return rollback();
                }
                result.matchedNeighborGraph = true;
            }
        }
    }

    QSqlQuery markDone(db);
    markDone.prepare(QStringLiteral(
        "INSERT INTO meta(key, value) VALUES('provenance_backfill_v1', '1')"
        " ON CONFLICT(key) DO UPDATE SET value = '1'"));
    if (!markDone.exec()) {
        result.error = markDone.lastError().text();
        return rollback();
    }

    if (!db.commit()) {
        result.error = db.lastError().text();
        return rollback();
    }

    (void)execSql(db, QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)"), nullptr);
    return result;
}

} // namespace FeatureStoreProvenance
