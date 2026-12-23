#include "TestSqlUtilQt.h"
#include "features/AnalysisSource.h"
#include "features/FeatureStore.h"

#include "indexer/DspVersion.h"

#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <QVariant>

#include <optional>

class FeatureStoreTest final : public QObject {
    Q_OBJECT

private slots:
    void absentFileIsClosed();
    void versionMismatchIsClosed();
    void versionTwoIsOpen();
    void versionThreeIsOpen();
    void versionFourIsOpen();
    void versionFiveReadsOnlyActiveGeneration();
    void groupLookupsRoundTrip();
    void batchLookupsAndScalarsRoundTrip();
    void statusCountsRows();
    void contentGroupIdsHonorMinimumSize();
    void versionOneEmbeddingReadsAreEmpty();
    void embeddingsAndNeighborsRoundTrip();
    void staleVersionRowsAreHiddenFromScalarReads();
    void untouchedOldStoreServesNoScalars();
    void openInspectedAndClosedHandleValidAndInvalidStores();
    void selectedGroupPathsRecoversBothRenamedCopies();
    void embeddingsRejectMixedLegacyModelsDualActiveGenerationsAndDimMismatch();
    void selectedEmbeddingsRequireProvenanceAndLiveWitness();
};

namespace {

bool execSql(muzaiten::native::SqliteDb &db, std::string_view sql, QString *error)
{
    if (auto res = db.exec(sql); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = SqlUtil::fromUtf8(res.error()) + QStringLiteral(": ") + SqlUtil::fromUtf8(sql);
    }
    return false;
}

bool createFixtureDatabase(const QString &path, int schemaVersion, QString *error)
{
    auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
    if (!opened) {
        if (error != nullptr) *error = SqlUtil::fromUtf8(opened.error());
        return false;
    }
    auto &db = *opened;

    bool ok = true;
    ok = ok && execSql(db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", error);
    ok = ok && execSql(db,
                       "CREATE TABLE files("
                       " path TEXT PRIMARY KEY,"
                       " mtime INTEGER NOT NULL,"
                       " size INTEGER NOT NULL,"
                       " duration_ms INTEGER,"
                       " decode_hash TEXT,"
                       " chromaprint_fp BLOB,"
                       " content_group_id INTEGER,"
                       " analyzed_at INTEGER NOT NULL,"
                       " status TEXT NOT NULL DEFAULT 'ok')",
                       error);
    ok = ok && execSql(db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT)", error);
    if (schemaVersion >= 3) {
        ok = ok && execSql(db,
                           "CREATE TABLE features("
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
                           " version TEXT NOT NULL)",
                           error);
    } else {
        ok = ok && execSql(db,
                           "CREATE TABLE features("
                           " content_group_id INTEGER PRIMARY KEY,"
                           " bliss_vector BLOB NOT NULL,"
                           " tempo_bpm REAL,"
                           " loudness REAL,"
                           " energy REAL,"
                           " brightness REAL,"
                           " extractor TEXT NOT NULL,"
                           " version TEXT NOT NULL)",
                           error);
    }
    if (schemaVersion >= 5) {
        ok = ok && execSql(db,
                           "CREATE TABLE semantic_generations("
                           " id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
                           " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER,"
                           " active INTEGER)", error);
        ok = ok && execSql(db,
                           "CREATE TABLE embeddings("
                           " content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
                           " vector BLOB, PRIMARY KEY(content_group_id, generation_id))", error);
        ok = ok && execSql(db,
                           "CREATE TABLE track_neighbors("
                           " content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER,"
                           " cosine REAL, generation_id INTEGER, algorithm_revision TEXT, top_k INTEGER,"
                           " PRIMARY KEY(content_group_id, generation_id, rank))", error);
        ok = ok && execSql(db,
                           "INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture-model',"
                           " 'fixture-sha', 'fixture-revision', 2, 1)", error);
    } else if (schemaVersion >= 2) {
        ok = ok && execSql(db,
                           "CREATE TABLE embeddings("
                           " content_group_id INTEGER PRIMARY KEY,"
                           " model TEXT NOT NULL,"
                           " version TEXT NOT NULL,"
                           " dim INTEGER NOT NULL,"
                           " vector BLOB NOT NULL)",
                           error);
        ok = ok && execSql(db,
                           "CREATE TABLE track_neighbors("
                           " content_group_id INTEGER NOT NULL,"
                           " neighbor_group_id INTEGER NOT NULL,"
                           " rank INTEGER NOT NULL,"
                           " cosine REAL NOT NULL,"
                           " PRIMARY KEY(content_group_id, rank))",
                           error);
    }

    if (ok) {
        auto meta = db.prepare("INSERT INTO meta(key, value) VALUES('schema_version', ?)");
        if (!meta) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(meta.error());
            ok = false;
        } else {
            SqlUtil::bindText(*meta, 1, QString::number(schemaVersion));
            if (auto res = meta->exec(); !res) {
                if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
                ok = false;
            }
        }
    }

    ok = ok && execSql(db, "INSERT INTO content_groups(id) VALUES(10)", error);
    ok = ok && execSql(db, "INSERT INTO content_groups(id) VALUES(11)", error);

    auto insertFile = [&](const QString &filePath, qint64 mtime, qint64 size, qint64 durationMs,
                          const QString &hash, const QByteArray &fingerprint,
                          std::optional<qint64> groupId, const QString &status) {
        if (!ok) return;
        auto insert = db.prepare(
            "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, chromaprint_fp, "
            "content_group_id, analyzed_at, status) VALUES(?, ?, ?, ?, ?, ?, ?, 1000, ?)");
        if (!insert) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(insert.error());
            ok = false;
            return;
        }
        SqlUtil::bindText(*insert, 1, filePath);
        insert->bind(2, mtime);
        insert->bind(3, size);
        insert->bind(4, durationMs);
        SqlUtil::bindText(*insert, 5, hash);
        SqlUtil::bindBlob(*insert, 6, fingerprint);
        if (groupId.has_value()) insert->bind(7, *groupId);
        else insert->bindNull(7);
        SqlUtil::bindText(*insert, 8, status);
        if (auto res = insert->exec(); !res) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
            ok = false;
        }
    };

    insertFile(QStringLiteral("/music/a.flac"), 11, 100, 5000, QStringLiteral("hash-a"),
               QByteArray::fromHex("01020304"), 10, QStringLiteral("ok"));
    insertFile(QStringLiteral("/music/a-copy.wav"), 12, 120, 5000, QStringLiteral("hash-a"),
               QByteArray::fromHex("01020304"), 10, QStringLiteral("ok"));
    insertFile(QStringLiteral("/music/b.flac"), 13, 130, 7000, QStringLiteral("hash-b"),
               QByteArray::fromHex("05060708"), 11, QStringLiteral("ok"));
    insertFile(QStringLiteral("/music/broken.flac"), 14, 140, 0, QString(),
               QByteArray(), std::nullopt, QStringLiteral("decode_failed"));

    if (ok && schemaVersion >= 3) {
        for (const char *sql : {
            "INSERT INTO features(content_group_id, tempo_bpm, loudness_lufs, loudness_std_db, "
            "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
            "zero_crossing_rate, onset_rate_hz, energy, extractor, version) "
            "VALUES(10, 120.5, -12.0, 1.5, 2300.0, 120.0, 0.2, 0.04, 2.0, 0.75, 'fixture', ?)",
            "INSERT INTO features(content_group_id, tempo_bpm, loudness_lufs, loudness_std_db, "
            "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
            "zero_crossing_rate, onset_rate_hz, energy, extractor, version) "
            "VALUES(11, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 'fixture', ?)"}) {
            auto stmt = db.prepare(sql);
            if (!stmt) {
                if (error != nullptr) *error = SqlUtil::fromUtf8(stmt.error());
                ok = false;
                break;
            }
            stmt->bind(1, std::string_view(Dsp::kDspVersion));
            if (auto res = stmt->exec(); !res) {
                if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
                ok = false;
                break;
            }
        }
    }

    if (ok && schemaVersion < 3) {
        auto featureA = db.prepare(
            "INSERT INTO features(content_group_id, bliss_vector, tempo_bpm, loudness, energy, "
            "brightness, extractor, version) VALUES(10, ?, 120.5, -12.0, 0.75, 0.6, 'fixture', ?)");
        auto featureB = db.prepare(
            "INSERT INTO features(content_group_id, bliss_vector, tempo_bpm, loudness, energy, "
            "brightness, extractor, version) VALUES(11, ?, NULL, NULL, NULL, NULL, 'fixture', ?)");
        if (!featureA || !featureB) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(!featureA ? featureA.error() : featureB.error());
            ok = false;
        } else {
            SqlUtil::bindBlob(*featureA, 1, QByteArray::fromHex("0000803f"));
            featureA->bind(2, std::string_view(Dsp::kDspVersion));
            SqlUtil::bindBlob(*featureB, 1, QByteArray::fromHex("00000040"));
            featureB->bind(2, std::string_view(Dsp::kDspVersion));
            if (auto r1 = featureA->exec(); !r1) {
                if (error != nullptr) *error = SqlUtil::fromUtf8(r1.error());
                ok = false;
            } else if (auto r2 = featureB->exec(); !r2) {
                if (error != nullptr) *error = SqlUtil::fromUtf8(r2.error());
                ok = false;
            }
        }
    }

    if (ok && schemaVersion >= 5) {
        auto embA = db.prepare("INSERT INTO embeddings(content_group_id, generation_id, dim, vector) VALUES(10, 1, 2, ?)");
        auto embB = db.prepare("INSERT INTO embeddings(content_group_id, generation_id, dim, vector) VALUES(11, 1, 2, ?)");
        ok = embA.has_value() && embB.has_value();
        if (ok) {
            SqlUtil::bindBlob(*embA, 1, QByteArray::fromHex("0000803f00000000"));
            SqlUtil::bindBlob(*embB, 1, QByteArray::fromHex("000000000000803f"));
            ok = embA->exec().has_value() && embB->exec().has_value();
        }
    } else if (ok && schemaVersion >= 2) {
        auto embA = db.prepare(
            "INSERT INTO embeddings(content_group_id, model, version, dim, vector) "
            "VALUES(10, 'fixture-model', 'fixture-version', 2, ?)");
        auto embB = db.prepare(
            "INSERT INTO embeddings(content_group_id, model, version, dim, vector) "
            "VALUES(11, 'fixture-model', 'fixture-version', 2, ?)");
        if (!embA || !embB) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(!embA ? embA.error() : embB.error());
            ok = false;
        } else {
            SqlUtil::bindBlob(*embA, 1, QByteArray::fromHex("0000803f00000000"));
            SqlUtil::bindBlob(*embB, 1, QByteArray::fromHex("000000000000803f"));
            if (auto r1 = embA->exec(); !r1) {
                if (error != nullptr) *error = SqlUtil::fromUtf8(r1.error());
                ok = false;
            } else if (auto r2 = embB->exec(); !r2) {
                if (error != nullptr) *error = SqlUtil::fromUtf8(r2.error());
                ok = false;
            }
        }
    }
    if (ok && schemaVersion >= 5) {
        ok = ok && execSql(db, "INSERT INTO track_neighbors VALUES(10, 11, 1, 0.5, 1, 'cosine-blockwise-v1', 100)", error);
        ok = ok && execSql(db, "INSERT INTO track_neighbors VALUES(11, 10, 1, 0.5, 1, 'cosine-blockwise-v1', 100)", error);
    } else if (ok && schemaVersion >= 2) {
        ok = ok && execSql(db,
                           "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine) "
                           "VALUES(10, 11, 1, 0.5)",
                           error);
        ok = ok && execSql(db,
                           "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine) "
                           "VALUES(11, 10, 1, 0.5)",
                           error);
    }

    return ok;
}

QString createFixture(QTemporaryDir &temp, int schemaVersion, QString *error)
{
    const QString path = temp.filePath(QStringLiteral("features.sqlite"));
    if (!createFixtureDatabase(path, schemaVersion, error)) {
        return {};
    }
    return path;
}

bool setFixtureVersions(const QString &path, const QHash<qint64, QString> &rowVersions,
                        const std::optional<QString> &storeVersion, QString *error)
{
    auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
    if (!opened) {
        if (error != nullptr) *error = SqlUtil::fromUtf8(opened.error());
        return false;
    }
    auto &db = *opened;

    auto update = db.prepare("UPDATE features SET version = ? WHERE content_group_id = ?");
    if (!update) {
        if (error != nullptr) *error = SqlUtil::fromUtf8(update.error());
        return false;
    }
    for (auto it = rowVersions.cbegin(); it != rowVersions.cend(); ++it) {
        update->resetAndClear();
        SqlUtil::bindText(*update, 1, it.value());
        update->bind(2, it.key());
        if (auto res = update->exec(); !res) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
            return false;
        }
    }

    if (storeVersion.has_value()) {
        auto meta = db.prepare(
            "INSERT INTO meta(key, value) VALUES('dsp_version', ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
        if (!meta) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(meta.error());
            return false;
        }
        SqlUtil::bindText(*meta, 1, *storeVersion);
        if (auto res = meta->exec(); !res) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
            return false;
        }
    }
    return true;
}

} // namespace

void FeatureStoreTest::absentFileIsClosed()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    FeatureStore store(temp.filePath(QStringLiteral("missing.sqlite")).toStdString());
    QVERIFY(!store.isOpen());
    QCOMPARE(store.schemaVersion(), -1);
    QCOMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t(-1));
    QVERIFY(store.contentGroupsForPaths({"/music/a.flac"}).empty());
    QVERIFY(store.pathsInGroup(10).empty());
    QVERIFY(!store.scalarsForGroup(10).valid);
    QVERIFY(store.scalarsForGroups({10}).empty());

    const FeatureStore::Status status = store.status();
    QCOMPARE(status.files, std::int64_t(0));
    QCOMPARE(status.ok, std::int64_t(0));
    QCOMPARE(status.failed, std::int64_t(0));
    QCOMPARE(status.groups, std::int64_t(0));
    QCOMPARE(status.featured, std::int64_t(0));
    QCOMPARE(status.featuredFresh, std::int64_t(0));
    QCOMPARE(status.featuredStale, std::int64_t(0));
    QVERIFY(status.dspVersion.empty());
    QVERIFY(status.expectedDspVersion.empty());
}

void FeatureStoreTest::versionMismatchIsClosed()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 6, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    QVERIFY(!store.isOpen());
    QCOMPARE(store.schemaVersion(), -1);
    QCOMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t(-1));
}

void FeatureStoreTest::versionFourIsOpen()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    // A v4 store is a v3 store plus the indexer-private file_features table;
    // the fixture does not need that table for the app read path to work.
    QString error;
    const QString path = createFixture(temp, 4, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    QVERIFY(store.isOpen());
    QCOMPARE(store.schemaVersion(), 4);
    QVERIFY(store.scalarsForGroup(10).valid);
}

void FeatureStoreTest::versionFiveReadsOnlyActiveGeneration()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 5, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    {
        auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
        QVERIFY(db.has_value());
        QVERIFY(db->exec(
            "INSERT INTO semantic_generations VALUES(2, 'clap', 'new-model', 'new-sha', 'new-revision', 2, 0)").has_value());
        QVERIFY(db->exec(
            "INSERT INTO embeddings VALUES(10, 2, 2, x'000000000000803f')").has_value());
    }
    {
        FeatureStore store(path.toStdString());
        QVERIFY(store.isOpen());
        QCOMPARE(store.schemaVersion(), 5);
        QCOMPARE(store.embeddingForGroup(10).at(0), 1.0F);
        QCOMPARE(store.neighborsOfGroup(10, 1).size(), std::size_t{1});
        const auto generation = store.activeSemanticGeneration();
        QVERIFY(generation.valid());
        QCOMPARE(generation.model, std::string("fixture-model"));
    }
    {
        auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
        QVERIFY(db.has_value());
        QVERIFY(db->exec("UPDATE semantic_generations SET active = (id = 2)").has_value());
    }
    FeatureStore partial(path.toStdString());
    QCOMPARE(partial.embeddingForGroup(10).at(1), 1.0F);
    QVERIFY(partial.embeddingForGroup(11).empty());
    QVERIFY(partial.neighborsOfGroup(10, 1).empty());
    QCOMPARE(partial.activeSemanticGeneration().featureRevision, std::string("new-revision"));
}

void FeatureStoreTest::versionTwoIsOpen()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 2, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    QVERIFY(store.isOpen());
    QCOMPARE(store.schemaVersion(), 2);
    QCOMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t(10));
    QVERIFY(store.scalarsForGroup(10).valid);
}

void FeatureStoreTest::versionThreeIsOpen()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 3, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    QVERIFY(store.isOpen());
    QCOMPARE(store.schemaVersion(), 3);
    QCOMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t(10));

    const FeatureStore::Scalars groupA = store.scalarsForGroup(10);
    QVERIFY(groupA.valid);
    QCOMPARE(groupA.tempoBpm, 120.5);
    QCOMPARE(groupA.loudness, -12.0);
    QCOMPARE(groupA.energy, 0.75);
    QCOMPARE(groupA.brightness, 2300.0);
}

void FeatureStoreTest::groupLookupsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    QVERIFY(store.isOpen());
    QCOMPARE(store.schemaVersion(), 1);
    QCOMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t(10));
    QCOMPARE(store.contentGroupForPath("/music/a-copy.wav"), std::int64_t(10));
    QCOMPARE(store.contentGroupForPath("/music/b.flac"), std::int64_t(11));
    QCOMPARE(store.contentGroupForPath("/music/broken.flac"), std::int64_t(-1));
    QCOMPARE(store.contentGroupForPath("/music/missing.flac"), std::int64_t(-1));

    const std::vector<std::string> paths = store.pathsInGroup(10);
    QCOMPARE(paths.size(), std::size_t{2});
    QVERIFY(std::find(paths.begin(), paths.end(), std::string("/music/a-copy.wav")) != paths.end());
    QVERIFY(std::find(paths.begin(), paths.end(), std::string("/music/a.flac")) != paths.end());
    QVERIFY(store.pathsInGroup(999).empty());
}

void FeatureStoreTest::batchLookupsAndScalarsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    const std::unordered_map<std::string, std::int64_t> groups = store.contentGroupsForPaths({
        "/music/a.flac",
        "/music/b.flac",
        "/music/missing.flac",
    });
    QCOMPARE(groups.size(), std::size_t{2});
    QCOMPARE(groups.at("/music/a.flac"), std::int64_t(10));
    QCOMPARE(groups.at("/music/b.flac"), std::int64_t(11));

    const FeatureStore::Scalars groupA = store.scalarsForGroup(10);
    QVERIFY(groupA.valid);
    QCOMPARE(groupA.tempoBpm, 120.5);
    QCOMPARE(groupA.loudness, -12.0);
    QCOMPARE(groupA.energy, 0.75);
    QCOMPARE(groupA.brightness, 0.6);

    const FeatureStore::Scalars groupB = store.scalarsForGroup(11);
    QVERIFY(groupB.valid);
    QCOMPARE(groupB.tempoBpm, -1.0);
    QCOMPARE(groupB.loudness, 0.0);
    QCOMPARE(groupB.energy, -1.0);
    QCOMPARE(groupB.brightness, -1.0);
    QVERIFY(!store.scalarsForGroup(999).valid);

    const std::unordered_map<std::int64_t, FeatureStore::Scalars> many = store.scalarsForGroups({10, 11, 999});
    QCOMPARE(many.size(), std::size_t{2});
    QVERIFY(many.at(10).valid);
    QCOMPARE(many.at(10).tempoBpm, 120.5);
    QVERIFY(many.at(11).valid);
    QCOMPARE(many.at(11).energy, -1.0);
}

void FeatureStoreTest::statusCountsRows()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    const FeatureStore::Status status = store.status();
    QCOMPARE(status.files, std::int64_t(4));
    QCOMPARE(status.ok, std::int64_t(3));
    QCOMPARE(status.failed, std::int64_t(1));
    QCOMPARE(status.groups, std::int64_t(2));
    QCOMPARE(status.featured, std::int64_t(2));
    QCOMPARE(status.featuredFresh, std::int64_t(2));
    QCOMPARE(status.featuredStale, std::int64_t(0));
    // Missing store metadata is diagnostic only. Per-row version is the
    // authority, so current rows remain safe to serve.
    QVERIFY(status.dspVersion.empty());
    QCOMPARE(status.expectedDspVersion, std::string(Dsp::kDspVersion));
}

void FeatureStoreTest::contentGroupIdsHonorMinimumSize()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());

    QCOMPARE(store.contentGroupIds(1), std::vector<std::int64_t>({10, 11}));
    QCOMPARE(store.contentGroupIds(2), std::vector<std::int64_t>({10}));
    QVERIFY(store.contentGroupIds(3).empty());
}

void FeatureStoreTest::versionOneEmbeddingReadsAreEmpty()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    QVERIFY(store.isOpen());
    QVERIFY(store.embeddingForGroup(10).empty());
    QVERIFY(store.embeddingsForGroups({10, 11}).empty());
    QVERIFY(store.neighborsOfGroup(10, 10).empty());
}

void FeatureStoreTest::embeddingsAndNeighborsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 2, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path.toStdString());
    QVERIFY(store.isOpen());

    const std::vector<float> groupA = store.embeddingForGroup(10);
    QCOMPARE(groupA.size(), std::size_t{2});
    QCOMPARE(groupA.at(0), 1.0F);
    QCOMPARE(groupA.at(1), 0.0F);
    QVERIFY(store.embeddingForGroup(999).empty());

    const std::unordered_map<std::int64_t, std::vector<float>> embeddings = store.embeddingsForGroups({10, 11, 999});
    QCOMPARE(embeddings.size(), std::size_t{2});
    QCOMPARE(embeddings.at(11).size(), std::size_t{2});
    QCOMPARE(embeddings.at(11).at(0), 0.0F);
    QCOMPARE(embeddings.at(11).at(1), 1.0F);

    const std::vector<std::pair<std::int64_t, double>> neighbors = store.neighborsOfGroup(10, 10);
    QCOMPARE(neighbors.size(), std::size_t{1});
    QCOMPARE(neighbors.front().first, std::int64_t(11));
    QCOMPARE(neighbors.front().second, 0.5);
    QVERIFY(store.neighborsOfGroup(10, 0).empty());
    QVERIFY(store.neighborsOfGroup(999, 10).empty());
}

void FeatureStoreTest::staleVersionRowsAreHiddenFromScalarReads()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 3, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    QVERIFY2(setFixtureVersions(path,
                                {{10, QStringLiteral("muzaiten-dsp-old")}},
                                QString::fromLatin1(Dsp::kDspVersion),
                                &error),
             qPrintable(error));

    FeatureStore store(path.toStdString());
    QVERIFY(store.isOpen());
    QVERIFY(!store.scalarsForGroup(10).valid);
    QVERIFY(store.scalarsForGroup(11).valid);

    const std::unordered_map<std::int64_t, FeatureStore::Scalars> many = store.scalarsForGroups({10, 11});
    QCOMPARE(many.size(), std::size_t{1});
    QVERIFY(!many.contains(10));
    QVERIFY(many.at(11).valid);

    const FeatureStore::Status status = store.status();
    QCOMPARE(status.featured, std::int64_t(2));
    QCOMPARE(status.featuredFresh, std::int64_t(1));
    QCOMPARE(status.featuredStale, std::int64_t(1));
    QCOMPARE(status.dspVersion, std::string(Dsp::kDspVersion));
    QCOMPARE(status.expectedDspVersion, std::string(Dsp::kDspVersion));
}

void FeatureStoreTest::untouchedOldStoreServesNoScalars()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 3, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    const QHash<qint64, QString> oldRows{
        {10, QStringLiteral("muzaiten-dsp-old")},
        {11, QStringLiteral("muzaiten-dsp-old")},
    };

    // An empty or missing meta value is reported as unknown, but never makes
    // old per-row versions current. This covers old/partially initialized
    // stores without relying on an indexer open to stamp metadata first.
    QVERIFY2(setFixtureVersions(path, oldRows, QString(), &error), qPrintable(error));
    {
        FeatureStore store(path.toStdString());
        QVERIFY(store.isOpen());
        QVERIFY(!store.scalarsForGroup(10).valid);
        QVERIFY(store.scalarsForGroups({10, 11}).empty());
        const FeatureStore::Status status = store.status();
        QVERIFY(status.dspVersion.empty());
        QCOMPARE(status.expectedDspVersion, std::string(Dsp::kDspVersion));
        QCOMPARE(status.featured, std::int64_t(2));
        QCOMPARE(status.featuredFresh, std::int64_t(0));
        QCOMPARE(status.featuredStale, std::int64_t(2));
    }

    QVERIFY2(setFixtureVersions(path, {}, QStringLiteral("muzaiten-dsp-old"), &error), qPrintable(error));
    FeatureStore store(path.toStdString());
    QVERIFY(store.isOpen());
    QVERIFY(!store.scalarsForGroup(10).valid);
    QVERIFY(store.scalarsForGroups({10, 11}).empty());
    const FeatureStore::Status status = store.status();
    QCOMPARE(status.dspVersion, std::string("muzaiten-dsp-old"));
    QCOMPARE(status.expectedDspVersion, std::string(Dsp::kDspVersion));
    QCOMPARE(status.featured, std::int64_t(2));
    QCOMPARE(status.featuredFresh, std::int64_t(0));
    QCOMPARE(status.featuredStale, std::int64_t(2));
}

void FeatureStoreTest::openInspectedAndClosedHandleValidAndInvalidStores()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    auto closedStore = FeatureStore::closed();
    QVERIFY(closedStore != nullptr);
    QVERIFY(!closedStore->isOpen());
    QCOMPARE(closedStore->schemaVersion(), -1);

    QString error;
    const QString validPath = createFixture(temp, FeatureStore::maximumSchemaVersion, &error);
    QVERIFY2(!validPath.isEmpty(), qPrintable(error));

    std::string inspectError;
    auto opened = FeatureStore::openInspected(validPath.toStdString(), &inspectError);
    QVERIFY2(inspectError.empty(), inspectError.c_str());
    QVERIFY(opened != nullptr);
    QVERIFY(opened->isOpen());
    QCOMPARE(opened->schemaVersion(), FeatureStore::maximumSchemaVersion);
    QCOMPARE(opened->contentGroupForPath("/music/a.flac"), std::int64_t(10));

    const QString corruptPath = temp.filePath(QStringLiteral("corrupt.sqlite"));
    {
        QFile bad(corruptPath);
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("not a sqlite database");
    }
    inspectError.clear();
    auto badStore = FeatureStore::openInspected(corruptPath.toStdString(), &inspectError);
    QVERIFY(badStore != nullptr);
    QVERIFY(!badStore->isOpen());
    QVERIFY(!inspectError.empty());

    const QString futurePath = temp.filePath(QStringLiteral("future.sqlite"));
    QVERIFY2(createFixtureDatabase(futurePath, FeatureStore::maximumSchemaVersion + 1, &error), qPrintable(error));
    inspectError.clear();
    auto futureStore = FeatureStore::openInspected(futurePath.toStdString(), &inspectError);
    QVERIFY(futureStore != nullptr);
    QVERIFY(!futureStore->isOpen());
    QVERIFY2(inspectError.find("Unsupported schema version") != std::string::npos, inspectError.c_str());
}

void FeatureStoreTest::selectedGroupPathsRecoversBothRenamedCopies()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString origA = temp.filePath(QStringLiteral("orig-a.bin"));
    const QString origB = temp.filePath(QStringLiteral("orig-b.bin"));
    const QString unrelated = temp.filePath(QStringLiteral("unrelated.bin"));
    const QByteArray sharedBytes("identical-audio-copy-payload-0123456789");
    for (const QString &path : {origA, origB}) {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(sharedBytes), sharedBytes.size());
    }
    {
        QFile file(unrelated);
        QVERIFY(file.open(QIODevice::WriteOnly));
        const QByteArray other("different-audio-payload");
        QCOMPARE(file.write(other), other.size());
    }

    const auto witnessOrigA = AnalysisSource::observe(origA.toStdString());
    const auto witnessOrigB = AnalysisSource::observe(origB.toStdString());
    QVERIFY(witnessOrigA && witnessOrigB);
    std::int64_t budget = AnalysisSource::maxFileBytes;
    const std::string contentKeyA = AnalysisSource::contentKey(origA.toStdString(), *witnessOrigA, budget);
    const std::string contentKeyB = AnalysisSource::contentKey(origB.toStdString(), *witnessOrigB, budget);
    QVERIFY(!contentKeyA.empty());
    QCOMPARE(contentKeyA, contentKeyB);

    const QString dbPath = temp.filePath(QStringLiteral("renamed-group.sqlite"));
    {
        auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(db.has_value());
        QString error;
        QVERIFY2(execSql(*db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", &error), qPrintable(error));
        QVERIFY2(execSql(*db, "INSERT INTO meta VALUES('schema_version', '5')", &error), qPrintable(error));
        QVERIFY2(execSql(*db,
            "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')",
            &error), qPrintable(error));
        QVERIFY2(execSql(*db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY)", &error), qPrintable(error));
        QVERIFY2(execSql(*db, "INSERT INTO content_groups VALUES(42)", &error), qPrintable(error));
        QVERIFY2(execSql(*db,
            "CREATE TABLE analysis_file_sources("
            " path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT)",
            &error), qPrintable(error));
        auto insertFile = db->prepare("INSERT INTO files(path, content_group_id) VALUES(?, 42)");
        QVERIFY(insertFile.has_value());
        auto insertSource = db->prepare(
            "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) "
            "VALUES(?, ?, ?, NULL)");
        QVERIFY(insertSource.has_value());
        for (const auto &[path, witness, key] : {
                 std::tuple{origA, *witnessOrigA, contentKeyA},
                 std::tuple{origB, *witnessOrigB, contentKeyB}}) {
            insertFile->resetAndClear();
            SqlUtil::bindText(*insertFile, 1, path);
            QVERIFY(insertFile->exec().has_value());
            insertSource->resetAndClear();
            SqlUtil::bindText(*insertSource, 1, path);
            insertSource->bind(2, AnalysisSource::version(witness));
            insertSource->bind(3, key);
            QVERIFY(insertSource->exec().has_value());
        }
    }

    // Rename both analyzed copies before analysis refreshes.
    const QString renamedA = temp.filePath(QStringLiteral("renamed-a.bin"));
    const QString renamedB = temp.filePath(QStringLiteral("renamed-b.bin"));
    QVERIFY(QFile::rename(origA, renamedA));
    QVERIFY(QFile::rename(origB, renamedB));
    const std::string renamedAStd = renamedA.toStdString();
    const std::string renamedBStd = renamedB.toStdString();
    const std::string unrelatedStd = unrelated.toStdString();
    const auto witnessRenamedA = AnalysisSource::observe(renamedAStd);
    const auto witnessRenamedB = AnalysisSource::observe(renamedBStd);
    const auto witnessUnrelated = AnalysisSource::observe(unrelatedStd);
    QVERIFY(witnessRenamedA && witnessRenamedB && witnessUnrelated);

    FeatureStore store(dbPath.toStdString());
    QVERIFY(store.isOpen());

    const auto selectedView = store.forSelectedFiles({
        {renamedAStd, *witnessRenamedA},
        {renamedBStd, *witnessRenamedB},
        {unrelatedStd, *witnessUnrelated},
    });
    QVERIFY(selectedView && selectedView->isOpen());
    const auto workerPeers = selectedView->selectedGroupPeers();
    QCOMPARE(workerPeers.at(42), std::vector<std::string>({renamedAStd, renamedBStd}));

    std::unordered_map<std::string, ScanReadWitness> witnesses{
        {renamedAStd, *witnessRenamedA},
        {renamedBStd, *witnessRenamedB},
        {unrelatedStd, *witnessUnrelated},
    };
    std::vector<std::string> observedKeys;
    const std::vector<std::string> resolved = store.selectedGroupPathsForFile(
        {renamedAStd, *witnessRenamedA},
        [&](const std::string &path) -> std::optional<ScanReadWitness> {
            const auto it = witnesses.find(path);
            return it == witnesses.end() ? std::nullopt : std::optional<ScanReadWitness>(it->second);
        },
        [&](std::int64_t groupId, const std::vector<std::string> &contentKeys) {
            observedKeys = contentKeys;
            std::vector<std::string> extra;
            if (auto it = workerPeers.find(groupId); it != workerPeers.end()) {
                extra = it->second;
            }
            extra.push_back(unrelatedStd);
            return extra;
        });
    QCOMPARE(observedKeys, std::vector<std::string>({contentKeyA}));
    QCOMPARE(resolved, std::vector<std::string>({renamedAStd, renamedBStd}));
}

void FeatureStoreTest::embeddingsRejectMixedLegacyModelsDualActiveGenerationsAndDimMismatch()
{
    // 1. Schema v5 with mismatched row dim ignores the bad row; dual active
    //    generations are rejected as mixed incompatible.
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QString error;
        const QString path = createFixture(temp, 5, &error);
        QVERIFY2(!path.isEmpty(), qPrintable(error));

        {
            auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
            QVERIFY(db.has_value());
            // Group 11 gets a 3-float vector while generation 1 declares vector_dim = 2.
            QVERIFY(db->exec(
                "UPDATE embeddings SET dim = 3, vector = x'0000803f0000000000000000'"
                " WHERE content_group_id = 11 AND generation_id = 1").has_value());
        }

        {
            FeatureStore store(path.toStdString());
            QVERIFY(store.isOpen());
            const auto embs = store.embeddingsForGroups({10, 11});
            QCOMPARE(embs.size(), std::size_t{1});
            QVERIFY(embs.contains(10));
            QVERIFY(!embs.contains(11));
            QVERIFY(store.embeddingForGroup(11).empty());
        }

        // Activate a second generation simultaneously -> mixed active generations -> empty fallback.
        {
            auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
            QVERIFY(db.has_value());
            QVERIFY(db->exec(
                "INSERT INTO semantic_generations VALUES(2, 'clap', 'other-model', 'other-sha', 'rev2', 2, 1)").has_value());
        }

        {
            FeatureStore store(path.toStdString());
            QVERIFY(store.isOpen());
            QVERIFY(!store.activeSemanticGeneration().valid());
            QVERIFY(store.embeddingsForGroups({10, 11}).empty());
            QVERIFY(store.embeddingForGroup(10).empty());
        }
    }

    // 2. Schema v3 legacy store with mixed (model, version) rows refuses to mix them.
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QString error;
        const QString path = createFixture(temp, 3, &error);
        QVERIFY2(!path.isEmpty(), qPrintable(error));

        {
            auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
            QVERIFY(db.has_value());
            QVERIFY(db->exec(
                "UPDATE embeddings SET model = 'other-model', version = 'v2' WHERE content_group_id = 11").has_value());
        }

        FeatureStore store(path.toStdString());
        QVERIFY(store.isOpen());
        QVERIFY(store.embeddingsForGroups({10, 11}).empty());
    }
}

void FeatureStoreTest::selectedEmbeddingsRequireProvenanceAndLiveWitness()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString fileA = temp.filePath(QStringLiteral("qualified-a.flac"));
    const QString fileB = temp.filePath(QStringLiteral("unprovenanced-b.flac"));
    const std::string fileAStd = fileA.toStdString();
    const std::string fileBStd = fileB.toStdString();
    const auto writeBytes = [](const QString &path, const QByteArray &data) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
    };
    QVERIFY(writeBytes(fileA, QByteArrayLiteral("qualified-audio-a")));
    QVERIFY(writeBytes(fileB, QByteArrayLiteral("unprovenanced-audio-b")));
    const auto witA = AnalysisSource::observe(fileAStd);
    const auto witB = AnalysisSource::observe(fileBStd);
    QVERIFY(witA && witB);

    const QString dbPath = temp.filePath(QStringLiteral("qualified-embs.sqlite"));
    {
        auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(db.has_value());
        QString error;
        QVERIFY2(execSql(*db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", &error), qPrintable(error));
        QVERIFY2(execSql(*db, "INSERT INTO meta VALUES('schema_version', '5')", &error), qPrintable(error));
        QVERIFY2(execSql(*db,
            "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')",
            &error), qPrintable(error));
        QVERIFY2(execSql(*db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY)", &error), qPrintable(error));
        QVERIFY2(execSql(*db, "INSERT INTO content_groups VALUES(10)", &error), qPrintable(error));
        QVERIFY2(execSql(*db, "INSERT INTO content_groups VALUES(11)", &error), qPrintable(error));
        QVERIFY2(execSql(*db,
            "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
            " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER)",
            &error), qPrintable(error));
        QVERIFY2(execSql(*db,
            "CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
            " vector BLOB, PRIMARY KEY(content_group_id, generation_id))", &error), qPrintable(error));
        QVERIFY2(execSql(*db,
            "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL,"
            " content_key TEXT, scalar_version TEXT)", &error), qPrintable(error));
        QVERIFY2(execSql(*db,
            "CREATE TABLE analysis_embedding_sources(content_group_id INTEGER, generation_id INTEGER,"
            " path TEXT NOT NULL, file_version TEXT NOT NULL, content_key TEXT,"
            " PRIMARY KEY(content_group_id, generation_id))", &error), qPrintable(error));

        const QString sha = QString(64, u'c');
        {
            auto q = db->prepare(
                "INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture-clap', ?, 'rev1', 2, 1)");
            QVERIFY(q.has_value());
            SqlUtil::bindText(*q, 1, sha);
            QVERIFY(q->exec().has_value());
        }

        auto insFile = db->prepare("INSERT INTO files(path, content_group_id) VALUES(?, ?)");
        QVERIFY(insFile.has_value());
        auto insSrc = db->prepare(
            "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) "
            "VALUES(?, ?, '', NULL)");
        QVERIFY(insSrc.has_value());
        for (const auto &[p, g, w] : {
                 std::tuple{fileA, 10, *witA},
                 std::tuple{fileB, 11, *witB}}) {
            insFile->resetAndClear();
            SqlUtil::bindText(*insFile, 1, p);
            insFile->bind(2, g);
            QVERIFY(insFile->exec().has_value());
            insSrc->resetAndClear();
            SqlUtil::bindText(*insSrc, 1, p);
            insSrc->bind(2, AnalysisSource::version(w));
            QVERIFY(insSrc->exec().has_value());
        }

        // Both groups have embeddings in SQLite, but only group 10 carries valid provenance;
        // empty content_key must not falsely qualify a mismatched entry.
        QVERIFY2(execSql(*db, "INSERT INTO embeddings VALUES(10, 1, 2, x'0000803f00000000')", &error), qPrintable(error));
        QVERIFY2(execSql(*db, "INSERT INTO embeddings VALUES(11, 1, 2, x'000000000000803f')", &error), qPrintable(error));

        auto insEmbSrc = db->prepare(
            "INSERT INTO analysis_embedding_sources(content_group_id, generation_id, path, file_version, content_key) "
            "VALUES(?, 1, ?, ?, '')");
        QVERIFY(insEmbSrc.has_value());
        insEmbSrc->bind(1, 10);
        SqlUtil::bindText(*insEmbSrc, 2, fileA);
        insEmbSrc->bind(3, AnalysisSource::version(*witA));
        QVERIFY(insEmbSrc->exec().has_value());
        // Group 11 provenance has stale file_version and empty content_key -> must not match empty content_key.
        insEmbSrc->resetAndClear();
        insEmbSrc->bind(1, 11);
        SqlUtil::bindText(*insEmbSrc, 2, fileB);
        SqlUtil::bindText(*insEmbSrc, 3, QStringLiteral("stale-version"));
        QVERIFY(insEmbSrc->exec().has_value());
    }

    FeatureStore store(dbPath.toStdString());
    QVERIFY(store.isOpen());
    const auto selected = store.forSelectedFiles({{fileAStd, *witA}, {fileBStd, *witB}});
    QVERIFY(selected && selected->isOpen());
    const auto embs = selected->embeddingsForGroups({10, 11});
    QCOMPARE(embs.size(), std::size_t{1});
    QVERIFY(embs.contains(10));
    QVERIFY(!embs.contains(11));

    // Mutate fileA on disk -> stale live witness rejects group 10 as well.
    QVERIFY(writeBytes(fileA, QByteArrayLiteral("modified-audio-a-changed-size")));
    const auto staleSelected = store.forSelectedFiles({{fileAStd, *witA}, {fileBStd, *witB}});
    QVERIFY(staleSelected && staleSelected->isOpen());
    QVERIFY(staleSelected->embeddingsForGroups({10, 11}).empty());
}

QTEST_MAIN(FeatureStoreTest)
#include "test_feature_store.moc"
