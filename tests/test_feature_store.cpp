#include "features/AnalysisSource.h"
#include "features/FeatureStore.h"

#include "indexer/DspVersion.h"

#include <QFile>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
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

bool execSql(QSqlQuery &query, const QString &sql, QString *error)
{
    if (query.exec(sql)) {
        return true;
    }
    if (error != nullptr) {
        *error = query.lastError().text() + QStringLiteral(": ") + sql;
    }
    return false;
}

bool createFixtureDatabase(const QString &path, int schemaVersion, QString *error)
{
    const QString connectionName =
        QStringLiteral("feature-store-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    bool ok = true;

    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        db.setDatabaseName(path);
        if (!db.open()) {
            if (error != nullptr) {
                *error = db.lastError().text();
            }
            ok = false;
        }

        if (ok) {
            QSqlQuery query(db);
            ok = ok && execSql(query, QStringLiteral("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)"), error);
            ok = ok && execSql(query, QStringLiteral(
                                      "CREATE TABLE files("
                                      " path TEXT PRIMARY KEY,"
                                      " mtime INTEGER NOT NULL,"
                                      " size INTEGER NOT NULL,"
                                      " duration_ms INTEGER,"
                                      " decode_hash TEXT,"
                                      " chromaprint_fp BLOB,"
                                      " content_group_id INTEGER,"
                                      " analyzed_at INTEGER NOT NULL,"
                                      " status TEXT NOT NULL DEFAULT 'ok')"),
                                  error);
            ok = ok && execSql(query, QStringLiteral(
                                      "CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT)"),
                                  error);
            if (schemaVersion >= 3) {
                ok = ok && execSql(query, QStringLiteral(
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
                                          " version TEXT NOT NULL)"),
                                      error);
            } else {
                ok = ok && execSql(query, QStringLiteral(
                                          "CREATE TABLE features("
                                          " content_group_id INTEGER PRIMARY KEY,"
                                          " bliss_vector BLOB NOT NULL,"
                                          " tempo_bpm REAL,"
                                          " loudness REAL,"
                                          " energy REAL,"
                                          " brightness REAL,"
                                          " extractor TEXT NOT NULL,"
                                          " version TEXT NOT NULL)"),
                                      error);
            }
            if (schemaVersion >= 5) {
                ok = ok && execSql(query, QStringLiteral(
                                          "CREATE TABLE semantic_generations("
                                          " id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
                                          " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER,"
                                          " active INTEGER)"), error);
                ok = ok && execSql(query, QStringLiteral(
                                          "CREATE TABLE embeddings("
                                          " content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
                                          " vector BLOB, PRIMARY KEY(content_group_id, generation_id))"), error);
                ok = ok && execSql(query, QStringLiteral(
                                          "CREATE TABLE track_neighbors("
                                          " content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER,"
                                          " cosine REAL, generation_id INTEGER, algorithm_revision TEXT, top_k INTEGER,"
                                          " PRIMARY KEY(content_group_id, generation_id, rank))"), error);
                ok = ok && execSql(query, QStringLiteral(
                                          "INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture-model',"
                                          " 'fixture-sha', 'fixture-revision', 2, 1)"), error);
            } else if (schemaVersion >= 2) {
                ok = ok && execSql(query, QStringLiteral(
                                          "CREATE TABLE embeddings("
                                          " content_group_id INTEGER PRIMARY KEY,"
                                          " model TEXT NOT NULL,"
                                          " version TEXT NOT NULL,"
                                          " dim INTEGER NOT NULL,"
                                          " vector BLOB NOT NULL)"),
                                      error);
                ok = ok && execSql(query, QStringLiteral(
                                          "CREATE TABLE track_neighbors("
                                          " content_group_id INTEGER NOT NULL,"
                                          " neighbor_group_id INTEGER NOT NULL,"
                                          " rank INTEGER NOT NULL,"
                                          " cosine REAL NOT NULL,"
                                          " PRIMARY KEY(content_group_id, rank))"),
                                      error);
            }
        }

        if (ok) {
            QSqlQuery meta(db);
            meta.prepare(QStringLiteral("INSERT INTO meta(key, value) VALUES('schema_version', ?)"));
            meta.addBindValue(QString::number(schemaVersion));
            if (!meta.exec()) {
                if (error != nullptr) {
                    *error = meta.lastError().text();
                }
                ok = false;
            }
        }

        if (ok) {
            QSqlQuery groups(db);
            ok = ok && execSql(groups, QStringLiteral("INSERT INTO content_groups(id) VALUES(10)"), error);
            ok = ok && execSql(groups, QStringLiteral("INSERT INTO content_groups(id) VALUES(11)"), error);
        }

        auto insertFile = [&](const QString &filePath, qint64 mtime, qint64 size, qint64 durationMs,
                              const QString &hash, const QByteArray &fingerprint,
                              std::optional<qint64> groupId, const QString &status) {
            if (!ok) {
                return;
            }
            QSqlQuery insert(db);
            insert.prepare(QStringLiteral(
                "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, chromaprint_fp, "
                "content_group_id, analyzed_at, status) VALUES(?, ?, ?, ?, ?, ?, ?, 1000, ?)"));
            insert.addBindValue(filePath);
            insert.addBindValue(mtime);
            insert.addBindValue(size);
            insert.addBindValue(durationMs);
            insert.addBindValue(hash);
            insert.addBindValue(fingerprint);
            insert.addBindValue(groupId.has_value() ? QVariant(*groupId) : QVariant());
            insert.addBindValue(status);
            if (!insert.exec()) {
                if (error != nullptr) {
                    *error = insert.lastError().text();
                }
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
            QSqlQuery featureA(db);
            featureA.prepare(QStringLiteral(
                "INSERT INTO features(content_group_id, tempo_bpm, loudness_lufs, loudness_std_db, "
                "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
                "zero_crossing_rate, onset_rate_hz, energy, extractor, version) "
                "VALUES(10, 120.5, -12.0, 1.5, 2300.0, 120.0, 0.2, 0.04, 2.0, 0.75, 'fixture', ?)"));
            featureA.addBindValue(QLatin1String(Dsp::kDspVersion));
            if (!featureA.exec()) {
                if (error != nullptr) {
                    *error = featureA.lastError().text();
                }
                ok = false;
            }
        }
        if (ok && schemaVersion >= 3) {
            QSqlQuery featureB(db);
            featureB.prepare(QStringLiteral(
                "INSERT INTO features(content_group_id, tempo_bpm, loudness_lufs, loudness_std_db, "
                "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
                "zero_crossing_rate, onset_rate_hz, energy, extractor, version) "
                "VALUES(11, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 'fixture', ?)"));
            featureB.addBindValue(QLatin1String(Dsp::kDspVersion));
            if (!featureB.exec()) {
                if (error != nullptr) {
                    *error = featureB.lastError().text();
                }
                ok = false;
            }
        }

        if (ok && schemaVersion < 3) {
            QSqlQuery featureA(db);
            featureA.prepare(QStringLiteral(
                "INSERT INTO features(content_group_id, bliss_vector, tempo_bpm, loudness, energy, "
                "brightness, extractor, version) VALUES(10, ?, 120.5, -12.0, 0.75, 0.6, 'fixture', ?)"));
            featureA.addBindValue(QByteArray::fromHex("0000803f"));
            featureA.addBindValue(QLatin1String(Dsp::kDspVersion));
            if (!featureA.exec()) {
                if (error != nullptr) {
                    *error = featureA.lastError().text();
                }
                ok = false;
            }
        }
        if (ok && schemaVersion < 3) {
            QSqlQuery featureB(db);
            featureB.prepare(QStringLiteral(
                "INSERT INTO features(content_group_id, bliss_vector, tempo_bpm, loudness, energy, "
                "brightness, extractor, version) VALUES(11, ?, NULL, NULL, NULL, NULL, 'fixture', ?)"));
            featureB.addBindValue(QByteArray::fromHex("00000040"));
            featureB.addBindValue(QLatin1String(Dsp::kDspVersion));
            if (!featureB.exec()) {
                if (error != nullptr) {
                    *error = featureB.lastError().text();
                }
                ok = false;
            }
        }

        if (ok && schemaVersion >= 5) {
            QSqlQuery embeddingA(db);
            embeddingA.prepare(QStringLiteral(
                "INSERT INTO embeddings(content_group_id, generation_id, dim, vector) VALUES(10, 1, 2, ?)"));
            embeddingA.addBindValue(QByteArray::fromHex("0000803f00000000"));
            ok = embeddingA.exec();
        } else if (ok && schemaVersion >= 2) {
            QSqlQuery embeddingA(db);
            embeddingA.prepare(QStringLiteral(
                "INSERT INTO embeddings(content_group_id, model, version, dim, vector) "
                "VALUES(10, 'fixture-model', 'fixture-version', 2, ?)"));
            embeddingA.addBindValue(QByteArray::fromHex("0000803f00000000"));
            if (!embeddingA.exec()) {
                if (error != nullptr) {
                    *error = embeddingA.lastError().text();
                }
                ok = false;
            }
        }
        if (ok && schemaVersion >= 5) {
            QSqlQuery embeddingB(db);
            embeddingB.prepare(QStringLiteral(
                "INSERT INTO embeddings(content_group_id, generation_id, dim, vector) VALUES(11, 1, 2, ?)"));
            embeddingB.addBindValue(QByteArray::fromHex("000000000000803f"));
            ok = embeddingB.exec();
        } else if (ok && schemaVersion >= 2) {
            QSqlQuery embeddingB(db);
            embeddingB.prepare(QStringLiteral(
                "INSERT INTO embeddings(content_group_id, model, version, dim, vector) "
                "VALUES(11, 'fixture-model', 'fixture-version', 2, ?)"));
            embeddingB.addBindValue(QByteArray::fromHex("000000000000803f"));
            if (!embeddingB.exec()) {
                if (error != nullptr) {
                    *error = embeddingB.lastError().text();
                }
                ok = false;
            }
        }
        if (ok && schemaVersion >= 5) {
            QSqlQuery neighbors(db);
            ok = ok && execSql(neighbors, QStringLiteral(
                                      "INSERT INTO track_neighbors VALUES(10, 11, 1, 0.5, 1, 'cosine-blockwise-v1', 100)"), error);
            ok = ok && execSql(neighbors, QStringLiteral(
                                      "INSERT INTO track_neighbors VALUES(11, 10, 1, 0.5, 1, 'cosine-blockwise-v1', 100)"), error);
        } else if (ok && schemaVersion >= 2) {
            QSqlQuery neighbors(db);
            ok = ok && execSql(neighbors, QStringLiteral(
                                      "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine) "
                                      "VALUES(10, 11, 1, 0.5)"),
                                  error);
            ok = ok && execSql(neighbors, QStringLiteral(
                                      "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine) "
                                      "VALUES(11, 10, 1, 0.5)"),
                                  error);
        }

        db.close();
    }

    QSqlDatabase::removeDatabase(connectionName);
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
    const QString connectionName =
        QStringLiteral("feature-version-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    bool ok = true;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        db.setDatabaseName(path);
        if (!db.open()) {
            if (error != nullptr) {
                *error = db.lastError().text();
            }
            ok = false;
        }

        for (auto it = rowVersions.cbegin(); ok && it != rowVersions.cend(); ++it) {
            QSqlQuery update(db);
            update.prepare(QStringLiteral("UPDATE features SET version = ? WHERE content_group_id = ?"));
            update.addBindValue(it.value());
            update.addBindValue(it.key());
            if (!update.exec()) {
                if (error != nullptr) {
                    *error = update.lastError().text();
                }
                ok = false;
            }
        }

        if (ok && storeVersion.has_value()) {
            QSqlQuery meta(db);
            meta.prepare(QStringLiteral(
                "INSERT INTO meta(key, value) VALUES('dsp_version', ?) "
                "ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
            meta.addBindValue(*storeVersion);
            if (!meta.exec()) {
                if (error != nullptr) {
                    *error = meta.lastError().text();
                }
                ok = false;
            }
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connectionName);
    return ok;
}

} // namespace

void FeatureStoreTest::absentFileIsClosed()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    FeatureStore store(temp.filePath(QStringLiteral("missing.sqlite")));
    QVERIFY(!store.isOpen());
    QCOMPARE(store.schemaVersion(), -1);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/a.flac")), -1);
    QVERIFY(store.contentGroupsForPaths({QStringLiteral("/music/a.flac")}).isEmpty());
    QVERIFY(store.pathsInGroup(10).isEmpty());
    QVERIFY(!store.scalarsForGroup(10).valid);
    QVERIFY(store.scalarsForGroups({10}).isEmpty());

    const FeatureStore::Status status = store.status();
    QCOMPARE(status.files, 0);
    QCOMPARE(status.ok, 0);
    QCOMPARE(status.failed, 0);
    QCOMPARE(status.groups, 0);
    QCOMPARE(status.featured, 0);
    QCOMPARE(status.featuredFresh, 0);
    QCOMPARE(status.featuredStale, 0);
    QVERIFY(status.dspVersion.isEmpty());
    QVERIFY(status.expectedDspVersion.isEmpty());
}

void FeatureStoreTest::versionMismatchIsClosed()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 6, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path);
    QVERIFY(!store.isOpen());
    QCOMPARE(store.schemaVersion(), -1);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/a.flac")), -1);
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
    FeatureStore store(path);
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
        const QString connectionName = QStringLiteral("feature-generation-%1").arg(QUuid::createUuid().toString());
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery query(db);
            QVERIFY(query.exec(QStringLiteral(
                "INSERT INTO semantic_generations VALUES(2, 'clap', 'new-model', 'new-sha', 'new-revision', 2, 0)")));
            QVERIFY(query.exec(QStringLiteral(
                "INSERT INTO embeddings VALUES(10, 2, 2, x'000000000000803f')")));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    {
        FeatureStore store(path);
        QVERIFY(store.isOpen());
        QCOMPARE(store.schemaVersion(), 5);
        QCOMPARE(store.embeddingForGroup(10).at(0), 1.0F);
        QCOMPARE(store.neighborsOfGroup(10, 1).size(), 1);
        const auto generation = store.activeSemanticGeneration();
        QVERIFY(generation.valid());
        QCOMPARE(generation.model, QStringLiteral("fixture-model"));
    }
    {
        const QString connectionName = QStringLiteral("feature-activate-%1").arg(QUuid::createUuid().toString());
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(path);
            QVERIFY(db.open());
            QSqlQuery query(db);
            QVERIFY(query.exec(QStringLiteral("UPDATE semantic_generations SET active = (id = 2)")));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    FeatureStore partial(path);
    QCOMPARE(partial.embeddingForGroup(10).at(1), 1.0F);
    QVERIFY(partial.embeddingForGroup(11).isEmpty());
    QVERIFY(partial.neighborsOfGroup(10, 1).isEmpty());
    QCOMPARE(partial.activeSemanticGeneration().featureRevision, QStringLiteral("new-revision"));
}

void FeatureStoreTest::versionTwoIsOpen()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 2, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path);
    QVERIFY(store.isOpen());
    QCOMPARE(store.schemaVersion(), 2);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/a.flac")), 10);
    QVERIFY(store.scalarsForGroup(10).valid);
}

void FeatureStoreTest::versionThreeIsOpen()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 3, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path);
    QVERIFY(store.isOpen());
    QCOMPARE(store.schemaVersion(), 3);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/a.flac")), 10);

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
    FeatureStore store(path);
    QVERIFY(store.isOpen());
    QCOMPARE(store.schemaVersion(), 1);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/a.flac")), 10);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/a-copy.wav")), 10);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/b.flac")), 11);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/broken.flac")), -1);
    QCOMPARE(store.contentGroupForPath(QStringLiteral("/music/missing.flac")), -1);

    const QStringList paths = store.pathsInGroup(10);
    QCOMPARE(paths.size(), 2);
    QVERIFY(paths.contains(QStringLiteral("/music/a-copy.wav")));
    QVERIFY(paths.contains(QStringLiteral("/music/a.flac")));
    QVERIFY(store.pathsInGroup(999).isEmpty());
}

void FeatureStoreTest::batchLookupsAndScalarsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path);
    const QHash<QString, qint64> groups = store.contentGroupsForPaths({
        QStringLiteral("/music/a.flac"),
        QStringLiteral("/music/b.flac"),
        QStringLiteral("/music/missing.flac"),
    });
    QCOMPARE(groups.size(), 2);
    QCOMPARE(groups.value(QStringLiteral("/music/a.flac")), 10);
    QCOMPARE(groups.value(QStringLiteral("/music/b.flac")), 11);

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

    const QHash<qint64, FeatureStore::Scalars> many = store.scalarsForGroups({10, 11, 999});
    QCOMPARE(many.size(), 2);
    QVERIFY(many.value(10).valid);
    QCOMPARE(many.value(10).tempoBpm, 120.5);
    QVERIFY(many.value(11).valid);
    QCOMPARE(many.value(11).energy, -1.0);
}

void FeatureStoreTest::statusCountsRows()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path);
    const FeatureStore::Status status = store.status();
    QCOMPARE(status.files, 4);
    QCOMPARE(status.ok, 3);
    QCOMPARE(status.failed, 1);
    QCOMPARE(status.groups, 2);
    QCOMPARE(status.featured, 2);
    QCOMPARE(status.featuredFresh, 2);
    QCOMPARE(status.featuredStale, 0);
    // Missing store metadata is diagnostic only. Per-row version is the
    // authority, so current rows remain safe to serve.
    QVERIFY(status.dspVersion.isEmpty());
    QCOMPARE(status.expectedDspVersion, QLatin1String(Dsp::kDspVersion));
}

void FeatureStoreTest::contentGroupIdsHonorMinimumSize()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path);

    QCOMPARE(store.contentGroupIds(1), QVector<qint64>({10, 11}));
    QCOMPARE(store.contentGroupIds(2), QVector<qint64>({10}));
    QVERIFY(store.contentGroupIds(3).isEmpty());
}

void FeatureStoreTest::versionOneEmbeddingReadsAreEmpty()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 1, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path);
    QVERIFY(store.isOpen());
    QVERIFY(store.embeddingForGroup(10).isEmpty());
    QVERIFY(store.embeddingsForGroups({10, 11}).isEmpty());
    QVERIFY(store.neighborsOfGroup(10, 10).isEmpty());
}

void FeatureStoreTest::embeddingsAndNeighborsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    QString error;
    const QString path = createFixture(temp, 2, &error);
    QVERIFY2(!path.isEmpty(), qPrintable(error));
    FeatureStore store(path);
    QVERIFY(store.isOpen());

    const QVector<float> groupA = store.embeddingForGroup(10);
    QCOMPARE(groupA.size(), 2);
    QCOMPARE(groupA.at(0), 1.0F);
    QCOMPARE(groupA.at(1), 0.0F);
    QVERIFY(store.embeddingForGroup(999).isEmpty());

    const QHash<qint64, QVector<float>> embeddings = store.embeddingsForGroups({10, 11, 999});
    QCOMPARE(embeddings.size(), 2);
    QCOMPARE(embeddings.value(11).size(), 2);
    QCOMPARE(embeddings.value(11).at(0), 0.0F);
    QCOMPARE(embeddings.value(11).at(1), 1.0F);

    const QList<QPair<qint64, double>> neighbors = store.neighborsOfGroup(10, 10);
    QCOMPARE(neighbors.size(), 1);
    QCOMPARE(neighbors.first().first, qint64(11));
    QCOMPARE(neighbors.first().second, 0.5);
    QVERIFY(store.neighborsOfGroup(10, 0).isEmpty());
    QVERIFY(store.neighborsOfGroup(999, 10).isEmpty());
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

    FeatureStore store(path);
    QVERIFY(store.isOpen());
    QVERIFY(!store.scalarsForGroup(10).valid);
    QVERIFY(store.scalarsForGroup(11).valid);

    const QHash<qint64, FeatureStore::Scalars> many = store.scalarsForGroups({10, 11});
    QCOMPARE(many.size(), 1);
    QVERIFY(!many.contains(10));
    QVERIFY(many.value(11).valid);

    const FeatureStore::Status status = store.status();
    QCOMPARE(status.featured, 2);
    QCOMPARE(status.featuredFresh, 1);
    QCOMPARE(status.featuredStale, 1);
    QCOMPARE(status.dspVersion, QLatin1String(Dsp::kDspVersion));
    QCOMPARE(status.expectedDspVersion, QLatin1String(Dsp::kDspVersion));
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
        FeatureStore store(path);
        QVERIFY(store.isOpen());
        QVERIFY(!store.scalarsForGroup(10).valid);
        QVERIFY(store.scalarsForGroups({10, 11}).isEmpty());
        const FeatureStore::Status status = store.status();
        QVERIFY(status.dspVersion.isEmpty());
        QCOMPARE(status.expectedDspVersion, QLatin1String(Dsp::kDspVersion));
        QCOMPARE(status.featured, 2);
        QCOMPARE(status.featuredFresh, 0);
        QCOMPARE(status.featuredStale, 2);
    }

    QVERIFY2(setFixtureVersions(path, {}, QStringLiteral("muzaiten-dsp-old"), &error), qPrintable(error));
    FeatureStore store(path);
    QVERIFY(store.isOpen());
    QVERIFY(!store.scalarsForGroup(10).valid);
    QVERIFY(store.scalarsForGroups({10, 11}).isEmpty());
    const FeatureStore::Status status = store.status();
    QCOMPARE(status.dspVersion, QStringLiteral("muzaiten-dsp-old"));
    QCOMPARE(status.expectedDspVersion, QLatin1String(Dsp::kDspVersion));
    QCOMPARE(status.featured, 2);
    QCOMPARE(status.featuredFresh, 0);
    QCOMPARE(status.featuredStale, 2);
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

    QString inspectError;
    auto opened = FeatureStore::openInspected(validPath, &inspectError);
    QVERIFY2(inspectError.isEmpty(), qPrintable(inspectError));
    QVERIFY(opened != nullptr);
    QVERIFY(opened->isOpen());
    QCOMPARE(opened->schemaVersion(), FeatureStore::maximumSchemaVersion);
    QCOMPARE(opened->contentGroupForPath(QStringLiteral("/music/a.flac")), 10);

    const QString corruptPath = temp.filePath(QStringLiteral("corrupt.sqlite"));
    {
        QFile bad(corruptPath);
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("not a sqlite database");
    }
    inspectError.clear();
    auto badStore = FeatureStore::openInspected(corruptPath, &inspectError);
    QVERIFY(badStore != nullptr);
    QVERIFY(!badStore->isOpen());
    QVERIFY(!inspectError.isEmpty());

    const QString futurePath = temp.filePath(QStringLiteral("future.sqlite"));
    QVERIFY2(createFixtureDatabase(futurePath, FeatureStore::maximumSchemaVersion + 1, &error), qPrintable(error));
    inspectError.clear();
    auto futureStore = FeatureStore::openInspected(futurePath, &inspectError);
    QVERIFY(futureStore != nullptr);
    QVERIFY(!futureStore->isOpen());
    QVERIFY2(inspectError.contains(QStringLiteral("Unsupported schema version")), qPrintable(inspectError));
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

    const auto witnessOrigA = AnalysisSource::observe(origA);
    const auto witnessOrigB = AnalysisSource::observe(origB);
    QVERIFY(witnessOrigA && witnessOrigB);
    qint64 budget = AnalysisSource::maxFileBytes;
    const QString contentKeyA = AnalysisSource::contentKey(origA, *witnessOrigA, budget);
    const QString contentKeyB = AnalysisSource::contentKey(origB, *witnessOrigB, budget);
    QVERIFY(!contentKeyA.isEmpty());
    QCOMPARE(contentKeyA, contentKeyB);

    const QString dbPath = temp.filePath(QStringLiteral("renamed-group.sqlite"));
    {
        const QString connectionName =
            QStringLiteral("feature-store-renamed-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(dbPath);
            QVERIFY(db.open());
            QSqlQuery query(db);
            QString error;
            QVERIFY2(execSql(query, QStringLiteral("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)"), &error),
                     qPrintable(error));
            QVERIFY2(execSql(query, QStringLiteral("INSERT INTO meta VALUES('schema_version', '5')"), &error),
                     qPrintable(error));
            QVERIFY2(execSql(query, QStringLiteral(
                "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')"),
                &error), qPrintable(error));
            QVERIFY2(execSql(query, QStringLiteral("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)"), &error),
                     qPrintable(error));
            QVERIFY2(execSql(query, QStringLiteral("INSERT INTO content_groups VALUES(42)"), &error),
                     qPrintable(error));
            QVERIFY2(execSql(query, QStringLiteral(
                "CREATE TABLE analysis_file_sources("
                " path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT)"),
                &error), qPrintable(error));
            QSqlQuery insertFile(db);
            QVERIFY(insertFile.prepare(QStringLiteral("INSERT INTO files(path, content_group_id) VALUES(?, 42)")));
            QSqlQuery insertSource(db);
            QVERIFY(insertSource.prepare(QStringLiteral(
                "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) "
                "VALUES(?, ?, ?, NULL)")));
            for (const auto &[path, witness, key] : {
                     std::tuple{origA, *witnessOrigA, contentKeyA},
                     std::tuple{origB, *witnessOrigB, contentKeyB}}) {
                insertFile.bindValue(0, path);
                QVERIFY(insertFile.exec());
                insertSource.bindValue(0, path);
                insertSource.bindValue(1, AnalysisSource::version(witness));
                insertSource.bindValue(2, key);
                QVERIFY(insertSource.exec());
            }
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    // Rename both analyzed copies before analysis refreshes.
    const QString renamedA = temp.filePath(QStringLiteral("renamed-a.bin"));
    const QString renamedB = temp.filePath(QStringLiteral("renamed-b.bin"));
    QVERIFY(QFile::rename(origA, renamedA));
    QVERIFY(QFile::rename(origB, renamedB));
    const auto witnessRenamedA = AnalysisSource::observe(renamedA);
    const auto witnessRenamedB = AnalysisSource::observe(renamedB);
    const auto witnessUnrelated = AnalysisSource::observe(unrelated);
    QVERIFY(witnessRenamedA && witnessRenamedB && witnessUnrelated);

    FeatureStore store(dbPath);
    QVERIFY(store.isOpen());

    const auto selectedView = store.forSelectedFiles({
        {renamedA, *witnessRenamedA},
        {renamedB, *witnessRenamedB},
        {unrelated, *witnessUnrelated},
    });
    QVERIFY(selectedView && selectedView->isOpen());
    const auto workerPeers = selectedView->selectedGroupPeers();
    QCOMPARE(workerPeers.value(42), QStringList({renamedA, renamedB}));

    QHash<QString, ScanReadWitness> witnesses{
        {renamedA, *witnessRenamedA},
        {renamedB, *witnessRenamedB},
        {unrelated, *witnessUnrelated},
    };
    QStringList observedKeys;
    const QStringList resolved = store.selectedGroupPathsForFile(
        {renamedA, *witnessRenamedA},
        [&](const QString &path) -> std::optional<ScanReadWitness> {
            const auto it = witnesses.constFind(path);
            return it == witnesses.constEnd() ? std::nullopt : std::optional<ScanReadWitness>(*it);
        },
        [&](qint64 groupId, const QStringList &contentKeys) {
            observedKeys = contentKeys;
            QStringList extra = workerPeers.value(groupId);
            extra.push_back(unrelated);
            return extra;
        });
    QCOMPARE(observedKeys, QStringList({contentKeyA}));
    QCOMPARE(resolved, QStringList({renamedA, renamedB}));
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
            const QString conn = QStringLiteral("feature-dim-mismatch-%1")
                .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
                db.setDatabaseName(path);
                QVERIFY(db.open());
                QSqlQuery q(db);
                // Group 11 gets a 3-float vector while generation 1 declares vector_dim = 2.
                QVERIFY(q.exec(QStringLiteral(
                    "UPDATE embeddings SET dim = 3, vector = x'0000803f0000000000000000'"
                    " WHERE content_group_id = 11 AND generation_id = 1")));
                db.close();
            }
            QSqlDatabase::removeDatabase(conn);
        }

        {
            FeatureStore store(path);
            QVERIFY(store.isOpen());
            const auto embs = store.embeddingsForGroups({10, 11});
            QCOMPARE(embs.size(), 1);
            QVERIFY(embs.contains(10));
            QVERIFY(!embs.contains(11));
            QVERIFY(store.embeddingForGroup(11).isEmpty());
        }

        // Activate a second generation simultaneously -> mixed active generations -> empty fallback.
        {
            const QString conn = QStringLiteral("feature-dual-active-%1")
                .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
                db.setDatabaseName(path);
                QVERIFY(db.open());
                QSqlQuery q(db);
                QVERIFY(q.exec(QStringLiteral(
                    "INSERT INTO semantic_generations VALUES(2, 'clap', 'other-model', 'other-sha', 'rev2', 2, 1)")));
                db.close();
            }
            QSqlDatabase::removeDatabase(conn);
        }

        {
            FeatureStore store(path);
            QVERIFY(store.isOpen());
            QVERIFY(!store.activeSemanticGeneration().valid());
            QVERIFY(store.embeddingsForGroups({10, 11}).isEmpty());
            QVERIFY(store.embeddingForGroup(10).isEmpty());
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
            const QString conn = QStringLiteral("feature-mixed-legacy-%1")
                .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
                db.setDatabaseName(path);
                QVERIFY(db.open());
                QSqlQuery q(db);
                QVERIFY(q.exec(QStringLiteral(
                    "UPDATE embeddings SET model = 'other-model', version = 'v2' WHERE content_group_id = 11")));
                db.close();
            }
            QSqlDatabase::removeDatabase(conn);
        }

        FeatureStore store(path);
        QVERIFY(store.isOpen());
        QVERIFY(store.embeddingsForGroups({10, 11}).isEmpty());
    }
}

void FeatureStoreTest::selectedEmbeddingsRequireProvenanceAndLiveWitness()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString fileA = temp.filePath(QStringLiteral("qualified-a.flac"));
    const QString fileB = temp.filePath(QStringLiteral("unprovenanced-b.flac"));
    const auto writeBytes = [](const QString &path, const QByteArray &data) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
    };
    QVERIFY(writeBytes(fileA, QByteArrayLiteral("qualified-audio-a")));
    QVERIFY(writeBytes(fileB, QByteArrayLiteral("unprovenanced-audio-b")));
    const auto witA = AnalysisSource::observe(fileA);
    const auto witB = AnalysisSource::observe(fileB);
    QVERIFY(witA && witB);

    const QString dbPath = temp.filePath(QStringLiteral("qualified-embs.sqlite"));
    {
        const QString conn = QStringLiteral("feature-qualified-embs-%1")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(dbPath);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QString error;
            QVERIFY2(execSql(q, QStringLiteral("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)"), &error),
                     qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral("INSERT INTO meta VALUES('schema_version', '5')"), &error),
                     qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral(
                "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')"),
                &error), qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)"), &error),
                     qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral("INSERT INTO content_groups VALUES(10)"), &error), qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral("INSERT INTO content_groups VALUES(11)"), &error), qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral(
                "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
                " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER)"),
                &error), qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral(
                "CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
                " vector BLOB, PRIMARY KEY(content_group_id, generation_id))"), &error), qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral(
                "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL,"
                " content_key TEXT, scalar_version TEXT)"), &error), qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral(
                "CREATE TABLE analysis_embedding_sources(content_group_id INTEGER, generation_id INTEGER,"
                " path TEXT NOT NULL, file_version TEXT NOT NULL, content_key TEXT,"
                " PRIMARY KEY(content_group_id, generation_id))"), &error), qPrintable(error));

            const QString sha = QString(64, u'c');
            q.prepare(QStringLiteral(
                "INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture-clap', ?, 'rev1', 2, 1)"));
            q.addBindValue(sha);
            QVERIFY(q.exec());

            QSqlQuery insFile(db);
            QVERIFY(insFile.prepare(QStringLiteral("INSERT INTO files(path, content_group_id) VALUES(?, ?)")));
            QSqlQuery insSrc(db);
            QVERIFY(insSrc.prepare(QStringLiteral(
                "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) "
                "VALUES(?, ?, '', NULL)")));
            for (const auto &[p, g, w] : {
                     std::tuple{fileA, 10, *witA},
                     std::tuple{fileB, 11, *witB}}) {
                insFile.bindValue(0, p);
                insFile.bindValue(1, g);
                QVERIFY(insFile.exec());
                insSrc.bindValue(0, p);
                insSrc.bindValue(1, AnalysisSource::version(w));
                QVERIFY(insSrc.exec());
            }

            // Both groups have embeddings in SQLite, but only group 10 carries valid provenance;
            // empty content_key must not falsely qualify a mismatched entry.
            QVERIFY2(execSql(q, QStringLiteral(
                "INSERT INTO embeddings VALUES(10, 1, 2, x'0000803f00000000')"), &error), qPrintable(error));
            QVERIFY2(execSql(q, QStringLiteral(
                "INSERT INTO embeddings VALUES(11, 1, 2, x'000000000000803f')"), &error), qPrintable(error));

            QSqlQuery insEmbSrc(db);
            QVERIFY(insEmbSrc.prepare(QStringLiteral(
                "INSERT INTO analysis_embedding_sources(content_group_id, generation_id, path, file_version, content_key) "
                "VALUES(?, 1, ?, ?, '')")));
            insEmbSrc.bindValue(0, 10);
            insEmbSrc.bindValue(1, fileA);
            insEmbSrc.bindValue(2, AnalysisSource::version(*witA));
            QVERIFY(insEmbSrc.exec());
            // Group 11 provenance has stale file_version and empty content_key -> must not match empty content_key.
            insEmbSrc.bindValue(0, 11);
            insEmbSrc.bindValue(1, fileB);
            insEmbSrc.bindValue(2, QStringLiteral("stale-version"));
            QVERIFY(insEmbSrc.exec());
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);
    }

    FeatureStore store(dbPath);
    QVERIFY(store.isOpen());
    const auto selected = store.forSelectedFiles({{fileA, *witA}, {fileB, *witB}});
    QVERIFY(selected && selected->isOpen());
    const auto embs = selected->embeddingsForGroups({10, 11});
    QCOMPARE(embs.size(), 1);
    QVERIFY(embs.contains(10));
    QVERIFY(!embs.contains(11));

    // Mutate fileA on disk -> stale live witness rejects group 10 as well.
    QVERIFY(writeBytes(fileA, QByteArrayLiteral("modified-audio-a-changed-size")));
    const auto staleSelected = store.forSelectedFiles({{fileA, *witA}, {fileB, *witB}});
    QVERIFY(staleSelected && staleSelected->isOpen());
    QVERIFY(staleSelected->embeddingsForGroups({10, 11}).isEmpty());
}

QTEST_MAIN(FeatureStoreTest)
#include "test_feature_store.moc"
