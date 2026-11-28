#include "features/FeatureStore.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"

#include "features/AnalysisSource.h"
#include "features/FeatureStoreIndexes.h"
#include "indexer/DspVersion.h"

#include <QDebug>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QSqlError>
#include <QSqlQuery>
#include <QtEndian>
#include <QVariant>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace {

constexpr int kMinSupportedSchemaVersion = 1;
constexpr int kMaxSupportedSchemaVersion = FeatureStore::maximumSchemaVersion;
constexpr qsizetype kMaxSqlBindings = 500;

bool isSupportedSchemaVersion(int version)
{
    return version >= kMinSupportedSchemaVersion && version <= kMaxSupportedSchemaVersion;
}

QString placeholders(qsizetype count)
{
    QStringList marks;
    marks.reserve(count);
    for (qsizetype i = 0; i < count; ++i) {
        marks << QStringLiteral("?");
    }
    return marks.join(QStringLiteral(", "));
}

FeatureStore::Scalars scalarsFromQuery(const QSqlQuery &query, int firstColumn)
{
    FeatureStore::Scalars scalars;
    scalars.valid = true;
    if (!query.value(firstColumn).isNull()) {
        scalars.tempoBpm = query.value(firstColumn).toDouble();
    }
    if (!query.value(firstColumn + 1).isNull()) {
        scalars.loudness = query.value(firstColumn + 1).toDouble();
    }
    if (!query.value(firstColumn + 2).isNull()) {
        scalars.energy = query.value(firstColumn + 2).toDouble();
    }
    if (!query.value(firstColumn + 3).isNull()) {
        scalars.brightness = query.value(firstColumn + 3).toDouble();
    }
    return scalars;
}

QString scalarColumnList(int schemaVersion, bool includeGroupId)
{
    QStringList columns;
    if (includeGroupId) {
        columns << QStringLiteral("content_group_id");
    }
    if (schemaVersion >= 3) {
        columns << QStringLiteral("tempo_bpm")
                << QStringLiteral("loudness_lufs")
                << QStringLiteral("energy")
                << QStringLiteral("spectral_centroid_mean_hz");
    } else {
        columns << QStringLiteral("tempo_bpm")
                << QStringLiteral("loudness")
                << QStringLiteral("energy")
                << QStringLiteral("brightness");
    }
    return columns.join(QStringLiteral(", "));
}

QVector<float> embeddingFromBlob(const QByteArray &blob, int dim)
{
    if (dim <= 0 || blob.size() != static_cast<qsizetype>(dim) * static_cast<qsizetype>(sizeof(float))) {
        return {};
    }

    QVector<float> vector;
    vector.reserve(dim);
    const auto *data = reinterpret_cast<const uchar *>(blob.constData());
    for (int i = 0; i < dim; ++i) {
        const quint32 raw = qFromLittleEndian<quint32>(data + i * static_cast<int>(sizeof(quint32)));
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

qint64 scalarCount(QSqlDatabase database, const QString &sql)
{
    SqlUtil::Query query(database);
    if (!query.exec(sql) || !query.next()) {
        return 0;
    }
    return query.value(0).toLongLong();
}

bool hasTable(const QSqlDatabase &database, const QString &table)
{
    return database.tables().contains(table);
}

QString metaValue(QSqlDatabase database, const QString &key)
{
    SqlUtil::Query query(database);
    query.prepare(QStringLiteral("SELECT value FROM meta WHERE key = ?"));
    query.addBindValue(key);
    if (!query.exec() || !query.next()) {
        return {};
    }
    return query.value(0).toString();
}

// A group may keep its ID while its representative changes. Match the
// representative of the current analysis snapshot before consuming a row.
QString representativeJoin(const QString &group)
{
    return QStringLiteral(
        " JOIN files rep ON rep.path = (SELECT MIN(path) FROM files"
        " WHERE status = 'ok' AND content_group_id = %1)"
        " JOIN analysis_file_sources source ON source.path = rep.path").arg(group);
}

} // namespace

FeatureStore::FeatureStore(const QString &path)
    : m_connectionName(QStringLiteral("muzaiten-features-%1").arg(reinterpret_cast<quintptr>(this)))
{
    if (!QFileInfo::exists(path)) {
        return;
    }

    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_connectionAdded = true;
    m_db.setDatabaseName(path);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_db.open()) {
        qWarning("FeatureStore: failed to open %s read-only: %s",
                 qPrintable(path), qPrintable(m_db.lastError().text()));
        close();
        return;
    }

    SqlUtil::Query queryOnly(m_db);
    queryOnly.exec(QStringLiteral("PRAGMA query_only=ON"));
    queryOnly.exec(QStringLiteral("PRAGMA cache_size=-4096"));
    queryOnly.exec(QStringLiteral("PRAGMA mmap_size=0"));

    SqlUtil::Query versionQuery(m_db);
    if (!versionQuery.exec(QStringLiteral("SELECT value FROM meta WHERE key = 'schema_version'"))
        || !versionQuery.next()) {
        qWarning("FeatureStore: %s has no readable schema_version", qPrintable(path));
        close();
        return;
    }

    bool ok = false;
    const int version = versionQuery.value(0).toString().toInt(&ok);
    if (!ok || !isSupportedSchemaVersion(version)) {
        qWarning("FeatureStore: unsupported features.sqlite schema %s at %s (supported %d..%d)",
                 qPrintable(versionQuery.value(0).toString()), qPrintable(path),
                 kMinSupportedSchemaVersion, kMaxSupportedSchemaVersion);
        close();
        return;
    }
    m_schemaVersion = version;
}

std::unique_ptr<FeatureStore> FeatureStore::closed()
{
    return std::unique_ptr<FeatureStore>(new FeatureStore());
}

void FeatureStore::releaseCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::releaseCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }
    SqlUtil::Query pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA shrink_memory"));
}

std::unique_ptr<FeatureStore> FeatureStore::openInspected(const QString &path, QString *error)
{
    auto store = std::unique_ptr<FeatureStore>(new FeatureStore());
    store->m_connectionName = QStringLiteral("muzaiten-features-%1").arg(reinterpret_cast<quintptr>(store.get()));
    store->m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), store->m_connectionName);
    store->m_connectionAdded = true;
    store->m_db.setDatabaseName(path);
    store->m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
    if (!store->m_db.open()) {
        if (error != nullptr) *error = store->m_db.lastError().text();
        store->close();
        return store;
    }

    QString inspectError;
    {
        SqlUtil::Query queryOnly(store->m_db);
        queryOnly.exec(QStringLiteral("PRAGMA query_only=ON"));

        QSqlQuery query(store->m_db);
        if (!query.exec(QStringLiteral("SELECT name FROM sqlite_master WHERE type = 'table'"))) {
            inspectError = query.lastError().text();
        } else {
            QSet<QString> tables;
            while (query.next()) tables.insert(query.value(0).toString());
            query.finish();
            SqlUtil::validateSchemaVersion(store->m_db, QStringLiteral("meta"),
                QStringLiteral("schema_version"), maximumSchemaVersion, &inspectError);
            if (inspectError.isEmpty() && !tables.isEmpty()) {
                if (!tables.contains(QStringLiteral("files")))
                    inspectError = QStringLiteral("Unrecognized database schema");
                else if (!query.exec(QStringLiteral("SELECT path, status FROM files LIMIT 0")))
                    inspectError = query.lastError().text();
            }
            if (inspectError.isEmpty() && !tables.isEmpty()) {
                SqlUtil::Query versionQuery(store->m_db);
                if (versionQuery.exec(QStringLiteral("SELECT value FROM meta WHERE key = 'schema_version'"))
                    && versionQuery.next()) {
                    bool ok = false;
                    const int version = versionQuery.value(0).toString().toInt(&ok);
                    if (ok && isSupportedSchemaVersion(version))
                        store->m_schemaVersion = version;
                }
            }
        }
    }
    if (error != nullptr) *error = inspectError;
    if (!inspectError.isEmpty() || !isSupportedSchemaVersion(store->m_schemaVersion)) {
        store->close();
    }
    return store;
}

std::unique_ptr<FeatureStore> FeatureStore::forSelectedFiles(const QList<SelectedFile> &files) const
{
    auto view = std::make_unique<FeatureStore>(m_db.databaseName());
    auto &paths = view->m_selected.emplace();
    const auto db = view->m_db;
    if (!view->isOpen() || view->m_schemaVersion != maximumSchemaVersion
        || !hasTable(db, QStringLiteral("analysis_file_sources")) || !view->m_db.transaction()) return view;
    view->m_hasTransaction = true;

    const auto qualifiedGroup = [&](SqlUtil::Query &query, const QString &key, const QString &version) {
        query.bindValue(0, key);
        if (!query.exec()) return qint64{-1};
        qint64 group = -1;
        while (query.next()) {
            const auto candidate = query.value(0).toLongLong();
            const auto contentKey = query.value(2).toString();
            const bool sameVersion = query.value(1).toString() == query.value(3).toString();
            const bool sameContent = !contentKey.isEmpty() && contentKey == query.value(4).toString();
            if ((!version.isEmpty() && query.value(1).toString() != version) || (!sameVersion && !sameContent)) continue;
            if (group >= 0 && candidate != group) return qint64{-1};
            group = candidate;
        }
        return group;
    };
    const auto statement = QStringLiteral(
        "SELECT f.content_group_id, member.file_version, member.content_key, source.file_version, source.content_key"
        " FROM analysis_file_sources member JOIN files f ON f.path = member.path")
        + representativeJoin(QStringLiteral("f.content_group_id"))
        + QStringLiteral(" WHERE f.status = 'ok' AND member.%1 = ?");
    SqlUtil::Query byPath(db), byContent(db);
    if (!byPath.prepare(statement.arg(QStringLiteral("path")))
        || !byContent.prepare(statement.arg(QStringLiteral("content_key")))) return view;
    // Exact path checks need one stat and indexed lookups. A content fallback
    // reads bounded bytes, even when a catalogue has many unanalysed files.
    qint64 budget = 4 * AnalysisSource::maxFileBytes;
    SqlUtil::Query indexedContent(db);
    const bool matchMoves = indexedContent.exec(QStringLiteral(
        "SELECT 1 FROM analysis_file_sources WHERE content_key IS NOT NULL LIMIT 1")) && indexedContent.next();
    for (const auto &file : files) {
        const auto live = AnalysisSource::observe(file.path);
        if (!live || *live != file.captured) continue;
        auto group = qualifiedGroup(byPath, file.path, AnalysisSource::version(*live));
        if (group < 0 && matchMoves) {
            const auto content = AnalysisSource::contentKey(file.path, *live, budget);
            if (!content.isEmpty()) group = qualifiedGroup(byContent, content, {});
        }
        if (group >= 0) {
            paths.byPath.insert(file.path, group);
            paths.witnessed.insert(file.path, *live);
            paths.byGroup[group].push_back(file.path);
        }
    }
    for (auto &group : paths.byGroup) std::sort(group.begin(), group.end());
    return view;
}

QHash<qint64, QStringList> FeatureStore::selectedGroupPeers() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::selectedGroupPeers");
    QHash<qint64, QStringList> groups;
    if (!m_selected) {
        return groups;
    }
    for (auto it = m_selected->byGroup.cbegin(); it != m_selected->byGroup.cend(); ++it) {
        if (it.value().size() >= 2) {
            groups.insert(it.key(), it.value());
        }
    }
    return groups;
}

QStringList FeatureStore::selectedGroupPathsForFile(const SelectedFile &file,
    const std::function<std::optional<ScanReadWitness>(const QString &)> &witnessForPath,
    const std::function<QStringList(qint64 groupId, const QStringList &contentKeys)> &extraPeersForGroup) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::selectedGroupPathsForFile");
    if (!isOpen() || m_schemaVersion != maximumSchemaVersion
        || !hasTable(m_db, QStringLiteral("analysis_file_sources"))) {
        return {};
    }
    const auto live = AnalysisSource::observe(file.path);
    if (!live || *live != file.captured) {
        return {};
    }
    const auto qualifiedGroup = [&](SqlUtil::Query &query, const QString &key, const QString &version) {
        query.bindValue(0, key);
        if (!query.exec()) return qint64{-1};
        qint64 group = -1;
        while (query.next()) {
            const auto candidate = query.value(0).toLongLong();
            const auto contentKey = query.value(2).toString();
            const bool sameVersion = query.value(1).toString() == query.value(3).toString();
            const bool sameContent = !contentKey.isEmpty() && contentKey == query.value(4).toString();
            if ((!version.isEmpty() && query.value(1).toString() != version) || (!sameVersion && !sameContent)) continue;
            if (group >= 0 && candidate != group) return qint64{-1};
            group = candidate;
        }
        return group;
    };
    const auto statement = QStringLiteral(
        "SELECT f.content_group_id, member.file_version, member.content_key, source.file_version, source.content_key"
        " FROM analysis_file_sources member JOIN files f ON f.path = member.path")
        + representativeJoin(QStringLiteral("f.content_group_id"))
        + QStringLiteral(" WHERE f.status = 'ok' AND member.%1 = ?");
    SqlUtil::Query byPath(m_db), byContent(m_db);
    if (!byPath.prepare(statement.arg(QStringLiteral("path")))
        || !byContent.prepare(statement.arg(QStringLiteral("content_key")))) {
        return {};
    }
    qint64 budget = 4 * AnalysisSource::maxFileBytes;
    SqlUtil::Query indexedContent(m_db);
    const bool matchMoves = indexedContent.exec(QStringLiteral(
        "SELECT 1 FROM analysis_file_sources WHERE content_key IS NOT NULL LIMIT 1")) && indexedContent.next();

    const auto qualify = [&](const QString &path, const ScanReadWitness &captured) -> qint64 {
        const auto observed = path == file.path ? live : AnalysisSource::observe(path);
        if (!observed || *observed != captured) return -1;
        auto group = qualifiedGroup(byPath, path, AnalysisSource::version(*observed));
        if (group < 0 && matchMoves) {
            const auto content = AnalysisSource::contentKey(path, *observed, budget);
            if (!content.isEmpty()) group = qualifiedGroup(byContent, content, {});
        }
        return group;
    };

    const qint64 group = qualify(file.path, file.captured);
    if (group < 0) {
        return {};
    }

    QStringList candidates;
    QStringList contentKeys;
    QSet<QString> seenCandidates{file.path};
    QSet<QString> seenKeys;
    SqlUtil::Query groupMembers(m_db);
    groupMembers.prepare(QStringLiteral(
        "SELECT f.path, s.content_key FROM files f "
        "LEFT JOIN analysis_file_sources s ON s.path = f.path "
        "WHERE f.content_group_id = ? AND f.status = 'ok' "
        "ORDER BY f.path"));
    groupMembers.addBindValue(group);
    if (groupMembers.exec()) {
        while (groupMembers.next()) {
            const QString memberPath = groupMembers.value(0).toString();
            if (!memberPath.isEmpty() && !seenCandidates.contains(memberPath)) {
                seenCandidates.insert(memberPath);
                candidates.push_back(memberPath);
            }
            const QString key = groupMembers.value(1).toString();
            if (!key.isEmpty() && !seenKeys.contains(key)) {
                seenKeys.insert(key);
                contentKeys.push_back(key);
            }
        }
    }
    if (extraPeersForGroup) {
        for (const QString &extra : extraPeersForGroup(group, contentKeys)) {
            if (!extra.isEmpty() && !seenCandidates.contains(extra)) {
                seenCandidates.insert(extra);
                candidates.push_back(extra);
            }
        }
    }

    QStringList peers;
    peers.push_back(file.path);
    for (const QString &peer : candidates) {
        const auto witness = witnessForPath ? witnessForPath(peer) : std::nullopt;
        if (!witness) continue;
        if (qualify(peer, *witness) == group) {
            peers.push_back(peer);
        }
    }
    std::sort(peers.begin(), peers.end());
    return peers;
}

bool FeatureStore::selectedPathCurrent(const QString &path) const
{
    const auto witness = m_selected->witnessed.constFind(path);
    return witness != m_selected->witnessed.cend() && AnalysisSource::observe(path) == *witness;
}

FeatureStore::~FeatureStore()
{
    close();
}

void FeatureStore::close()
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::close");
    m_schemaVersion = -1;
    if (m_db.isValid()) {
        if (m_hasTransaction && m_db.isOpen()) {
            m_db.rollback();
        }
        m_hasTransaction = false;
        m_db.close();
    } else {
        m_hasTransaction = false;
    }
    m_db = QSqlDatabase();
    if (m_connectionAdded) {
        QSqlDatabase::removeDatabase(m_connectionName);
        m_connectionAdded = false;
    }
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

qint64 FeatureStore::contentGroupForPath(const QString &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::contentGroupForPath");
    if (m_selected) return selectedPathCurrent(path) ? m_selected->byPath.value(path, -1) : -1;
    if (!isOpen() || path.isEmpty()) {
        return -1;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT content_group_id FROM files "
        "WHERE path = ? AND content_group_id IS NOT NULL"));
    query.addBindValue(path);
    if (!query.exec() || !query.next()) {
        return -1;
    }
    return query.value(0).toLongLong();
}

QHash<QString, qint64> FeatureStore::contentGroupsForPaths(const QStringList &paths) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::contentGroupsForPaths");
    QHash<QString, qint64> groups;
    if (m_selected) {
        for (const auto &path : paths) {
            const auto group = m_selected->byPath.constFind(path);
            if (group != m_selected->byPath.cend() && selectedPathCurrent(path)) groups.insert(path, group.value());
        }
        return groups;
    }
    if (!isOpen() || paths.isEmpty()) {
        return groups;
    }

    for (qsizetype start = 0; start < paths.size(); start += kMaxSqlBindings) {
        const qsizetype count = std::min(kMaxSqlBindings, paths.size() - start);
        SqlUtil::Query query(m_db);
        query.prepare(QStringLiteral(
            "SELECT path, content_group_id FROM files "
            "WHERE content_group_id IS NOT NULL AND path IN (%1)")
                          .arg(placeholders(count)));
        for (qsizetype i = 0; i < count; ++i) {
            query.addBindValue(paths.at(start + i));
        }
        if (!query.exec()) {
            continue;
        }
        while (query.next()) {
            groups.insert(query.value(0).toString(), query.value(1).toLongLong());
        }
    }
    return groups;
}

QVector<qint64> FeatureStore::contentGroupIds(int minSize) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::contentGroupIds");
    QVector<qint64> groups;
    if (m_selected) {
        for (auto it = m_selected->byGroup.cbegin(); it != m_selected->byGroup.cend(); ++it)
            if (it.value().size() >= std::max(1, minSize)) groups.push_back(it.key());
        std::sort(groups.begin(), groups.end());
        return groups;
    }
    if (!isOpen()) {
        return groups;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT content_group_id FROM files "
        "WHERE content_group_id IS NOT NULL "
        "GROUP BY content_group_id HAVING COUNT(*) >= ? "
        "ORDER BY content_group_id"));
    query.addBindValue(std::max(1, minSize));
    if (!query.exec()) {
        return groups;
    }
    while (query.next()) {
        groups.push_back(query.value(0).toLongLong());
    }
    return groups;
}

QStringList FeatureStore::pathsInGroup(qint64 groupId) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::pathsInGroup");
    if (m_selected) {
        auto paths = m_selected->byGroup.value(groupId);
        paths.removeIf([&](const auto &path) { return !selectedPathCurrent(path); });
        return paths;
    }
    QStringList paths;
    if (!isOpen() || groupId < 0) {
        return paths;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT path FROM files WHERE content_group_id = ? ORDER BY path"));
    query.addBindValue(groupId);
    if (!query.exec()) {
        return paths;
    }
    while (query.next()) {
        paths.push_back(query.value(0).toString());
    }
    return paths;
}

FeatureStore::Scalars FeatureStore::scalarsForGroup(qint64 groupId) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::scalarsForGroup");
    if (m_selected) return scalarsForGroups({groupId}).value(groupId);
    if (!isOpen() || groupId < 0) {
        return {};
    }

    // Strict freshness: only rows written by the DSP version this binary
    // expects feed the app/radio. Stale rows (older version, or an entire
    // store last written by an older binary) read as absent until the
    // indexer recomputes them — radio silently consuming old-scale scalars
    // would be worse than briefly having none.
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("SELECT %1 FROM features WHERE content_group_id = ? AND version = ?")
                      .arg(scalarColumnList(m_schemaVersion, false)));
    query.addBindValue(groupId);
    query.addBindValue(QLatin1String(Dsp::kDspVersion));
    if (!query.exec() || !query.next()) {
        return {};
    }
    return scalarsFromQuery(query, 0);
}

QHash<qint64, FeatureStore::Scalars> FeatureStore::scalarsForGroups(const QList<qint64> &groupIds) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::scalarsForGroups");
    QHash<qint64, Scalars> rows;
    if (!isOpen() || groupIds.isEmpty()) {
        return rows;
    }

    if (m_selected && m_selected->byGroup.isEmpty()) return rows;
    const bool hasAdoptions = m_selected && hasTable(m_db, QStringLiteral("analysis_scalar_adoptions"));
    for (qsizetype start = 0; start < groupIds.size(); start += kMaxSqlBindings) {
        const qsizetype count = std::min(kMaxSqlBindings, groupIds.size() - start);
        SqlUtil::Query query(m_db);
        const auto bindings = placeholders(count);
        query.prepare(m_selected
            ? QStringLiteral("SELECT g.id, %1 FROM content_groups g%2"
                             " JOIN file_features s ON s.path = rep.path AND s.version = source.scalar_version"
                             " WHERE g.id IN (%3) AND s.version = ? AND s.extractor = 'muzaiten-dsp'")
                .arg(scalarColumnList(m_schemaVersion, false), representativeJoin(QStringLiteral("g.id")), bindings)
            : QStringLiteral("SELECT %1 FROM features WHERE content_group_id IN (%2) AND version = ?")
                .arg(scalarColumnList(m_schemaVersion, true), bindings));
        for (qsizetype i = 0; i < count; ++i) {
            query.addBindValue(groupIds.at(start + i));
        }
        query.addBindValue(QLatin1String(Dsp::kDspVersion));
        if (!query.exec()) {
            continue;
        }
        while (query.next()) {
            const auto group = query.value(0).toLongLong();
            if (!m_selected || !pathsInGroup(group).isEmpty()) rows.insert(group, scalarsFromQuery(query, 1));
        }
        if (hasAdoptions) {
            query.prepare(QStringLiteral(
                "SELECT f.content_group_id, %1 FROM features f%2"
                " JOIN analysis_scalar_adoptions a ON a.content_group_id = f.content_group_id"
                " AND a.path = rep.path AND a.file_version = source.file_version"
                " WHERE f.content_group_id IN (%3) AND f.version = ? AND f.extractor = 'muzaiten-dsp'")
                .arg(scalarColumnList(m_schemaVersion, false), representativeJoin(QStringLiteral("f.content_group_id")), bindings));
            for (qsizetype i = 0; i < count; ++i) query.addBindValue(groupIds.at(start + i));
            query.addBindValue(QLatin1String(Dsp::kDspVersion));
            if (!query.exec()) continue;
            while (query.next()) {
                const auto group = query.value(0).toLongLong();
                if (!pathsInGroup(group).isEmpty()) rows.insert(group, scalarsFromQuery(query, 1));
            }
        }
    }
    return rows;
}

QVector<float> FeatureStore::embeddingForGroup(qint64 groupId) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::embeddingForGroup");
    if (m_selected) return embeddingsForGroups({groupId}).value(groupId);
    if (!isOpen() || groupId < 0) {
        return {};
    }

    SqlUtil::Query query(m_db);
    query.prepare(m_schemaVersion >= 5
        ? QStringLiteral(
              "SELECT e.dim, e.vector FROM embeddings e JOIN semantic_generations g"
              " ON g.id = e.generation_id AND g.active <> 0 WHERE e.content_group_id = ?")
        : QStringLiteral("SELECT dim, vector FROM embeddings WHERE content_group_id = ?"));
    query.addBindValue(groupId);
    if (!query.exec() || !query.next()) {
        return {};
    }
    return embeddingFromBlob(query.value(1).toByteArray(), query.value(0).toInt());
}

QHash<qint64, QVector<float>> FeatureStore::embeddingsForGroups(const QList<qint64> &groupIds) const
{
    return readEmbeddings(groupIds, false);
}

bool FeatureStore::hasUsableEmbedding() const
{
    return !readEmbeddings(contentGroupIds(), true).isEmpty();
}

QHash<qint64, QVector<float>> FeatureStore::readEmbeddings(const QList<qint64> &groupIds, bool firstOnly) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::readEmbeddings");
    QHash<qint64, QVector<float>> rows;
    if (!isOpen() || groupIds.isEmpty()) {
        return rows;
    }

    const auto generation = m_selected ? activeSemanticGeneration() : SemanticGeneration{};
    if (m_selected && (m_selected->byGroup.isEmpty() || !generation.valid()
        || !hasTable(m_db, QStringLiteral("analysis_embedding_sources")))) return rows;
    for (qsizetype start = 0; start < groupIds.size(); start += kMaxSqlBindings) {
        const qsizetype count = std::min(kMaxSqlBindings, groupIds.size() - start);
        SqlUtil::Query query(m_db);
        query.prepare(m_selected
            ? QStringLiteral(
                "SELECT e.content_group_id, e.dim, e.vector FROM embeddings e%1"
                " JOIN analysis_embedding_sources original ON original.content_group_id = e.content_group_id"
                " AND original.generation_id = e.generation_id"
                " WHERE e.generation_id = ? AND e.dim = ? AND e.content_group_id IN (%2)"
                " AND ((original.path = rep.path AND original.file_version = source.file_version)"
                " OR original.content_key = source.content_key)")
                .arg(representativeJoin(QStringLiteral("e.content_group_id")), placeholders(count))
            : m_schemaVersion >= 5
            ? QStringLiteral(
                  "SELECT e.content_group_id, e.dim, e.vector FROM embeddings e"
                  " JOIN semantic_generations g ON g.id = e.generation_id AND g.active <> 0"
                  " WHERE e.content_group_id IN (%1)")
                  .arg(placeholders(count))
            : QStringLiteral(
                  "SELECT content_group_id, dim, vector FROM embeddings "
                  "WHERE content_group_id IN (%1)")
                  .arg(placeholders(count)));
        if (m_selected) {
            query.addBindValue(generation.id);
            query.addBindValue(generation.vectorDimension);
        }
        for (qsizetype i = 0; i < count; ++i) {
            query.addBindValue(groupIds.at(start + i));
        }
        if (!query.exec()) {
            continue;
        }
        while (query.next()) {
            const auto group = query.value(0).toLongLong();
            if (m_selected && pathsInGroup(group).isEmpty()) continue;
            QVector<float> embedding = embeddingFromBlob(query.value(2).toByteArray(), query.value(1).toInt());
            if (!embedding.isEmpty()) {
                rows.insert(group, std::move(embedding));
                if (firstOnly) return rows;
            }
        }
    }
    return rows;
}

QList<QPair<qint64, double>> FeatureStore::neighborsOfGroup(qint64 groupId, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::neighborsOfGroup");
    QList<QPair<qint64, double>> rows;
    if (!isOpen() || groupId < 0 || limit <= 0) {
        return rows;
    }

    const auto generation = m_selected ? activeSemanticGeneration() : SemanticGeneration{};
    if (m_selected && (!m_selected->byGroup.contains(groupId) || !generation.valid()
        || !hasTable(m_db, QStringLiteral("analysis_neighbor_graph")))) return rows;
    SqlUtil::Query query(m_db);
    query.prepare(m_selected
        ? QStringLiteral(
            "SELECT n.neighbor_group_id, n.cosine FROM track_neighbors n"
            " JOIN analysis_neighbor_graph graph ON graph.generation_id = n.generation_id"
            " WHERE n.generation_id = ? AND n.content_group_id = ?"
            " AND n.algorithm_revision = 'cosine-blockwise-v1' AND n.top_k >= ?"
            " AND n.rank BETWEEN 1 AND n.top_k ORDER BY n.rank LIMIT ?")
        : m_schemaVersion >= 5
        ? QStringLiteral(
              "SELECT n.neighbor_group_id, n.cosine FROM track_neighbors n"
              " JOIN semantic_generations g ON g.id = n.generation_id AND g.active <> 0"
              " WHERE n.content_group_id = ? AND n.algorithm_revision = 'cosine-blockwise-v1'"
              " AND n.top_k >= ? ORDER BY n.rank LIMIT ?")
        : QStringLiteral(
              "SELECT neighbor_group_id, cosine FROM track_neighbors "
              "WHERE content_group_id = ? ORDER BY rank LIMIT ?"));
    if (m_selected) query.addBindValue(generation.id);
    query.addBindValue(groupId);
    if (m_schemaVersion >= 5) {
        query.addBindValue(limit);
    }
    query.addBindValue(m_selected ? std::max(limit, 200) : limit);
    if (!query.exec()) {
        return rows;
    }
    while (query.next()) {
        rows.push_back({query.value(0).toLongLong(), query.value(1).toDouble()});
    }
    if (m_selected) {
        QList<qint64> endpoints{groupId};
        for (const auto &row : rows) endpoints.push_back(row.first);
        const auto qualified = embeddingsForGroups(endpoints);
        if (!qualified.contains(groupId)) return {};
        rows.removeIf([&](const auto &row) { return !std::isfinite(row.second) || !qualified.contains(row.first); });
        if (rows.size() > limit) rows.resize(limit);
    }
    return rows;
}

FeatureStore::SemanticGeneration FeatureStore::activeSemanticGeneration() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::activeSemanticGeneration");
    SemanticGeneration generation;
    if (!isOpen() || m_schemaVersion < 5 || !hasTable(m_db, QStringLiteral("semantic_generations"))) {
        return generation;
    }
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral(
            "SELECT id, capability, model, checkpoint_sha256, feature_revision, vector_dim"
            " FROM semantic_generations WHERE active <> 0 ORDER BY id DESC"))
        || !query.next()) {
        return generation;
    }
    generation.id = query.value(0).toLongLong();
    generation.capability = query.value(1).toString();
    generation.model = query.value(2).toString();
    generation.checkpointSha256 = query.value(3).toString();
    generation.featureRevision = query.value(4).toString();
    generation.vectorDimension = query.value(5).toInt();
    if (m_selected) {
        static const QRegularExpression digest(QStringLiteral("\\A[0-9a-f]{64}\\z"));
        if (query.next() || generation.capability.isEmpty() || generation.model.isEmpty()
            || generation.featureRevision.isEmpty() || generation.featureRevision == QLatin1String("unknown")
            || !digest.match(generation.checkpointSha256).hasMatch()) return {};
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

    SqlUtil::Query filesQuery(m_db);
    if (filesQuery.exec(QStringLiteral(
            "SELECT COUNT(*),"
            " SUM(CASE WHEN status = 'ok' THEN 1 ELSE 0 END),"
            " SUM(CASE WHEN status <> 'ok' THEN 1 ELSE 0 END)"
            " FROM files"))
        && filesQuery.next()) {
        result.files = filesQuery.value(0).toLongLong();
        result.ok = filesQuery.value(1).toLongLong();
        result.failed = filesQuery.value(2).toLongLong();
    }
    result.groups = scalarCount(m_db, QStringLiteral("SELECT COUNT(*) FROM content_groups"));
    result.featured = scalarCount(m_db, QStringLiteral("SELECT COUNT(*) FROM features"));
    SqlUtil::Query freshQuery(m_db);
    freshQuery.prepare(QStringLiteral("SELECT COUNT(*) FROM features WHERE version = ?"));
    freshQuery.addBindValue(QLatin1String(Dsp::kDspVersion));
    if (freshQuery.exec() && freshQuery.next()) {
        result.featuredFresh = freshQuery.value(0).toLongLong();
    }
    result.featuredStale = result.featured - result.featuredFresh;
    result.dspVersion = metaValue(m_db, QStringLiteral("dsp_version"));
    result.expectedDspVersion = QLatin1String(Dsp::kDspVersion);
    if (hasTable(m_db, QStringLiteral("embeddings"))) {
        result.embeddedGroups = scalarCount(
            m_db,
            m_schemaVersion >= 5
                ? QStringLiteral(
                      "SELECT COUNT(DISTINCT e.content_group_id) FROM embeddings e"
                      " JOIN semantic_generations g ON g.id = e.generation_id AND g.active <> 0")
                : QStringLiteral("SELECT COUNT(DISTINCT content_group_id) FROM embeddings"));
        SqlUtil::Query embeddingQuery(m_db);
        const QString embeddingSql = m_schemaVersion >= 5
            ? QStringLiteral(
                  "SELECT g.model, g.feature_revision, COUNT(*) AS n FROM embeddings e"
                  " JOIN semantic_generations g ON g.id = e.generation_id AND g.active <> 0"
                  " GROUP BY g.id LIMIT 1")
            : QStringLiteral(
                  "SELECT model, version, COUNT(*) AS n FROM embeddings "
                  "GROUP BY model, version ORDER BY n DESC, model, version LIMIT 1");
        if (embeddingQuery.exec(embeddingSql)
            && embeddingQuery.next()) {
            result.embeddingModel = embeddingQuery.value(0).toString();
            result.embeddingVersion = embeddingQuery.value(1).toString();
        }
    }
    if (hasTable(m_db, QStringLiteral("track_neighbors"))) {
        result.neighborRows = scalarCount(
            m_db,
            m_schemaVersion >= 5
                ? QStringLiteral(
                      "SELECT COUNT(*) FROM track_neighbors n JOIN semantic_generations g"
                      " ON g.id = n.generation_id AND g.active <> 0"
                      " WHERE n.algorithm_revision = 'cosine-blockwise-v1'")
                : QStringLiteral("SELECT COUNT(*) FROM track_neighbors"));
    }
    return result;
}

QStringList FeatureStore::missingIndexes() const
{
    MUZAITEN_ASSERT_NOT_GUI("FeatureStore::missingIndexes");
    if (!isOpen()) {
        return {};
    }
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("SELECT name FROM sqlite_master WHERE type = 'index'"))) {
        return {};
    }
    QSet<QString> present;
    while (query.next()) {
        present.insert(query.value(0).toString());
    }
    QStringList missing;
    for (const FeatureStoreIndexes::Index &index : FeatureStoreIndexes::all) {
        if (!present.contains(QLatin1String(index.name))) {
            missing.push_back(QString::fromLatin1(index.name));
        }
    }
    return missing;
}
