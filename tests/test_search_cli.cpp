#include "StoreFixtureFile.h"
#include "app/StoreGeneration.h"
#include "cli/SearchCli.h"
#include "core/Rating.h"
#include "core/Track.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "reco/WeightLearnerData.h"
#include "reco/RadioProfile.h"
#include "reco/RadioProfileExchange.h"
#include "scrobble/ListenHistoryStore.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include "TestSqlUtilQt.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QSet>
#include <QString>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <QVariant>
#include <QVector>

#include <algorithm>

namespace {

Track makeTrack(const QString &dir, const QString &filename, const QString &title, int rating)
{
    Track track;
    track.path = (dir + QStringLiteral("/Artist/Album/") + filename).toStdString();
    track.parentDir = (dir + QStringLiteral("/Artist/Album")).toStdString();
    track.filename = filename.toStdString();
    track.title = title.toStdString();
    track.artistName = "BEGIN";
    track.albumArtistName = "BEGIN";
    track.albumTitle = "Best";
    track.trackNumber = filename.left(2).toInt();
    track.rating0To100 = rating;
    track.ratingSource = Rating::Source::VorbisRating;
    track.fileSize = 10;
    track.fileMtime = 20;
    return track;
}

struct SemanticFeatureRow {
    QString path;
    qint64 groupId = -1;
    QByteArray vectorBlob;
};

bool execFeatureSql(muzaiten::native::SqliteDb &db, std::string_view sql, QString *error)
{
    if (auto res = db.exec(sql); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = SqlUtil::fromUtf8(res.error()) + QStringLiteral(": ") + SqlUtil::fromUtf8(sql);
    }
    return false;
}

bool createSemanticFeatureFixture(const QString &path, const QVector<SemanticFeatureRow> &rows, QString *error)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile::remove(path);

    auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
    if (!opened) {
        if (error != nullptr) {
            *error = SqlUtil::fromUtf8(opened.error());
        }
        return false;
    }
    auto &db = *opened;

    bool ok = true;
    ok = ok && execFeatureSql(db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", error);
    ok = ok && execFeatureSql(db,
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
    ok = ok && execFeatureSql(db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT)", error);
    ok = ok && execFeatureSql(db,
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
    ok = ok && execFeatureSql(db,
                              "CREATE TABLE embeddings("
                              " content_group_id INTEGER PRIMARY KEY,"
                              " model TEXT NOT NULL,"
                              " version TEXT NOT NULL,"
                              " dim INTEGER NOT NULL,"
                              " vector BLOB NOT NULL)",
                              error);
    ok = ok && execFeatureSql(db,
                              "CREATE TABLE track_neighbors("
                              " content_group_id INTEGER NOT NULL,"
                              " neighbor_group_id INTEGER NOT NULL,"
                              " rank INTEGER NOT NULL,"
                              " cosine REAL NOT NULL,"
                              " PRIMARY KEY(content_group_id, rank))",
                              error);
    ok = ok && execFeatureSql(db, "INSERT INTO meta(key, value) VALUES('schema_version', '2')", error);

    QSet<qint64> groups;
    if (ok) {
        auto group = db.prepare("INSERT INTO content_groups(id) VALUES(?)");
        if (!group) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(group.error());
            ok = false;
        } else {
            for (const SemanticFeatureRow &row : rows) {
                if (groups.contains(row.groupId)) continue;
                group->resetAndClear();
                group->bind(1, row.groupId);
                if (auto res = group->exec(); !res) {
                    if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
                    ok = false;
                    break;
                }
                groups.insert(row.groupId);
            }
        }
    }

    if (ok) {
        auto file = db.prepare(
            "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, chromaprint_fp, "
            "content_group_id, analyzed_at, status) VALUES(?, 1, 1, 1000, ?, ?, ?, 1000, 'ok')");
        auto embedding = db.prepare(
            "INSERT INTO embeddings(content_group_id, model, version, dim, vector) "
            "VALUES(?, 'fixture-model', 'fixture-version', ?, ?)");
        if (!file || !embedding) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(!file ? file.error() : embedding.error());
            ok = false;
        } else {
            const QByteArray fp = QByteArray::fromHex("01020304");
            for (const SemanticFeatureRow &row : rows) {
                file->resetAndClear();
                SqlUtil::bindText(*file, 1, row.path);
                SqlUtil::bindText(*file, 2, QStringLiteral("hash-%1").arg(row.groupId));
                SqlUtil::bindBlob(*file, 3, fp);
                file->bind(4, row.groupId);
                if (auto res = file->exec(); !res) {
                    if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
                    ok = false;
                    break;
                }

                embedding->resetAndClear();
                embedding->bind(1, row.groupId);
                embedding->bind(2, static_cast<int>(row.vectorBlob.size() / static_cast<qsizetype>(sizeof(float))));
                SqlUtil::bindBlob(*embedding, 3, row.vectorBlob);
                if (auto res = embedding->exec(); !res) {
                    if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
                    ok = false;
                    break;
                }
            }
        }
    }

    return ok;
}

QString muzaitenCommandPath()
{
    QDir buildDir(QCoreApplication::applicationDirPath());
    buildDir.cdUp();
    return buildDir.filePath(QStringLiteral("muzaiten"));
}

QJsonDocument runJsonCommand(const QString &program, const QStringList &arguments, QString *error)
{
    QProcess process;
    process.setProgram(program);
    process.setArguments(arguments);
    process.start();
    if (!process.waitForFinished(10000)) {
        *error = process.errorString();
        return {};
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        *error = QString::fromUtf8(process.readAllStandardError());
        return {};
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(process.readAllStandardOutput(), &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        *error = parseError.errorString();
    }
    return document;
}

Track radioLearnTrack(const QString &path)
{
    Track track;
    track.path = path.toStdString();
    track.title = QFileInfo(path).completeBaseName().toStdString();
    track.artistName = "Radio Fixture";
    track.albumArtistName = track.artistName;
    track.albumTitle = "Learn";
    track.durationMs = 240000;
    return track;
}

std::vector<ListenHistoryStore::RadioPickComponent> pickComponents(const QString &name, double value)
{
    return {{name.toStdString(), value}};
}

void recordRadioPick(ListenHistoryStore &store,
                     const Track &track,
                     qint64 occurredAtSecs,
                     const std::vector<ListenHistoryStore::RadioPickComponent> &components)
{
    ListenHistoryStore::RadioPickEvent pick;
    pick.occurredAtSecs = occurredAtSecs;
    pick.track = track;
    pick.sessionKind = "fixture";
    pick.exploration0To100 = 30;
    pick.weightsJson = "{}";
    pick.components = components;
    for (const ListenHistoryStore::RadioPickComponent &component : components) {
        pick.score += component.value;
    }
    QVERIFY(store.recordRadioPick(pick));
}

void recordQueueRemoval(ListenHistoryStore &store,
                        const Track &track,
                        qint64 occurredAtSecs,
                        bool wasRadioPick,
                        bool wasUnheard)
{
    ListenHistoryStore::QueueRemovalEvent removal;
    removal.occurredAtSecs = occurredAtSecs;
    removal.track = track;
    removal.wasRadioPick = wasRadioPick;
    removal.wasUnheard = wasUnheard;
    removal.radioActive = true;
    QVERIFY(store.recordQueueRemoval(removal));
}

void recordPlayEvent(ListenHistoryStore &store,
                     const Track &track,
                     qint64 startedAtSecs,
                     const QString &source,
                     const QString &outcome,
                     qint64 playedMs,
                     qint64 durationMs)
{
    ListenHistoryStore::PlayEvent event;
    event.startedAtSecs = startedAtSecs;
    event.endedAtSecs = startedAtSecs + 60;
    event.playedMs = playedMs;
    event.durationMs = durationMs;
    event.outcome = outcome.toStdString();
    event.source = source.toStdString();
    event.shuffleMode = "radio";
    event.sessionId = "radio-learn-fixture";
    event.track = track;
    QVERIFY(store.recordPlayEvent(event) > 0);
}

void createRadioLearnFixture(const QString &dataDir)
{
    QDir().mkpath(dataDir);
    const QString libraryPath = QDir(dataDir).filePath(QStringLiteral("library.sqlite"));
    const QString historyPath = QDir(dataDir).filePath(QStringLiteral("history.sqlite"));
    QFile::remove(historyPath);
    QFile::remove(historyPath + QStringLiteral("-wal"));
    QFile::remove(historyPath + QStringLiteral("-shm"));

    Database db("radio-learn-library-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
    QVERIFY2(db.open(libraryPath.toStdString()), db.lastError().c_str());

    ListenHistoryStore store(historyPath.toStdString());
    QVERIFY(store.isOpen());

    const Track early = radioLearnTrack(dataDir + QStringLiteral("/early.flac"));
    const Track finished = radioLearnTrack(dataDir + QStringLiteral("/finished.flac"));
    const Track late = radioLearnTrack(dataDir + QStringLiteral("/late.flac"));
    const Track unmatched = radioLearnTrack(dataDir + QStringLiteral("/unmatched.flac"));

    recordRadioPick(store, early, 1000, pickComponents(QStringLiteral("genre"), 3.0));
    recordPlayEvent(store, early, 900, QStringLiteral("radio"), QStringLiteral("finished"), 240000, 240000);
    recordPlayEvent(store, early, 1005, QStringLiteral("queue_auto"), QStringLiteral("skipped"), 1000, 240000);
    recordPlayEvent(store, early, 1010, QStringLiteral("radio"), QStringLiteral("skipped"), 30000, 240000);

    recordRadioPick(store, finished, 2000, pickComponents(QStringLiteral("rating"), 1.5));
    recordPlayEvent(store, finished, 2010, QStringLiteral("radio"), QStringLiteral("finished"), 240000, 240000);

    recordRadioPick(store, late, 3000, pickComponents(QStringLiteral("rating"), 1.5));
    recordPlayEvent(store, late, 3010, QStringLiteral("radio"), QStringLiteral("skipped"), 200000, 240000);

    recordRadioPick(store, unmatched, 4000, pickComponents(QStringLiteral("genre"), 3.0));
    recordPlayEvent(store, unmatched, 4000 + 12 * 60 * 60 + 1,
                    QStringLiteral("radio"), QStringLiteral("skipped"), 1000, 240000);

    const Track removed = radioLearnTrack(dataDir + QStringLiteral("/removed.flac"));
    recordRadioPick(store, removed, 5000, pickComponents(QStringLiteral("genre"), 3.0));
    recordQueueRemoval(store, removed, 5100, true, true);
}

} // namespace

// End-to-end exercise of the standalone CLI search index path: build-from-DB on
// a cache miss, reuse on a hit, detect staleness after a change, and rebuild on
// --refresh.
class SearchCliTest : public QObject {
    Q_OBJECT

    QTemporaryDir m_temp;

private slots:
    void initTestCase()
    {
        QVERIFY(m_temp.isValid());
        // Isolate AppPaths to the temp dir so we never touch real data/cache.
        qputenv("MUZAITEN_DATA_DIR", (m_temp.path() + QStringLiteral("/data")).toUtf8());
        qputenv("MUZAITEN_CACHE_DIR", (m_temp.path() + QStringLiteral("/cache")).toUtf8());
        qputenv("MUZAITEN_CONFIG_DIR", (m_temp.path() + QStringLiteral("/config")).toUtf8());
    }

    void buildsReusesAndRefreshes()
    {
        const std::string dbPath = StoreGeneration::select().library().path();
        {
            Database db("cli-setup-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY2(db.open(dbPath), db.lastError().c_str());
            Track t = makeTrack(m_temp.path(), QStringLiteral("01.flac"), QString::fromUtf8("三線の花"), 80);
            t.titleSort = "Sanshin no Hana";
            QVERIFY2(db.upsertTrack(t), db.lastError().c_str());
            QVERIFY2(db.upsertTrack(makeTrack(m_temp.path(), QStringLiteral("02.flac"), QStringLiteral("Hello"), 60)),
                     db.lastError().c_str());
        }

        QVERIFY(!QFile::exists(QString::fromStdString(SearchCli::cachePath()))); // nothing cached yet

        // Cold: builds from the DB, writes the cache, romaji query matches kanji.
        Search::SearchIndex idx;
        const SearchCli::LoadResult cold = SearchCli::loadIndex(StoreGeneration::select().library(), idx, /*forceRefresh=*/false);
        QVERIFY2(cold.ok, cold.error.c_str());
        QVERIFY(cold.rebuilt);
        QVERIFY(!cold.usedCache);
        QCOMPARE(idx.size(), 2);
        QVERIFY(QFile::exists(QString::fromStdString(SearchCli::cachePath())));
        int total = 0;
        QCOMPARE(idx.match(Search::SearchQuery::parse("sanshin"), false, {}, &total).size(), std::size_t{1});

        // Warm: loads from the cache, not stale.
        Search::SearchIndex idx2;
        const SearchCli::LoadResult warm = SearchCli::loadIndex(StoreGeneration::select().library(), idx2, false);
        QVERIFY(warm.ok);
        QVERIFY(warm.usedCache);
        QVERIFY(!warm.wasStale);
        QVERIFY(!warm.rebuilt);
        QCOMPARE(idx2.size(), 2);

        {
            Database db("cli-retag-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY(db.open(dbPath));
            QVERIFY(db.upsertTrack(makeTrack(m_temp.path(), QStringLiteral("02.flac"), QStringLiteral("Changed"), 60)));
        }
        Search::SearchIndex retagged;
        const auto automatic = SearchCli::loadIndex(StoreGeneration::select().library(), retagged, false);
        QVERIFY(automatic.rebuilt);
        QCOMPARE(retagged.match(Search::SearchQuery::parse("Changed"), false, {}).size(), std::size_t{1});

        // Adding a track refreshes the cache automatically.
        {
            Database db("cli-add-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY2(db.open(dbPath), db.lastError().c_str());
            QVERIFY2(db.upsertTrack(makeTrack(m_temp.path(), QStringLiteral("03.flac"), QStringLiteral("Third"), 40)),
                     db.lastError().c_str());
        }
        Search::SearchIndex idx3;
        const SearchCli::LoadResult stale = SearchCli::loadIndex(StoreGeneration::select().library(), idx3, false);
        QVERIFY(stale.rebuilt);
        QVERIFY(stale.wasStale);
        QCOMPARE(idx3.size(), 3);

        // --refresh rebuilds from the DB and clears staleness.
        Search::SearchIndex idx4;
        const SearchCli::LoadResult refreshed = SearchCli::loadIndex(StoreGeneration::select().library(), idx4, /*forceRefresh=*/true);
        QVERIFY(refreshed.rebuilt);
        QVERIFY(!refreshed.wasStale);
        QCOMPARE(idx4.size(), 3);

        // After the refresh write, a plain load is fresh again.
        Search::SearchIndex idx5;
        const SearchCli::LoadResult afterRefresh = SearchCli::loadIndex(StoreGeneration::select().library(), idx5, false);
        QVERIFY(afterRefresh.usedCache);
        QVERIFY(!afterRefresh.wasStale);
        QCOMPARE(idx5.size(), 3);
    }

    void streamRecordsYieldsEverything()
    {
        // The prior test left 3 tracks + a fresh cache. Streaming must yield them
        // all (from the cache), and again when forced to rebuild from the DB.
        int fromCache = 0;
        bool sawSanshin = false;
        QVector<Search::SearchRecord> cachedRecords;
        const SearchCli::LoadResult cached = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&](const Search::SearchRecord &r) {
                ++fromCache;
                cachedRecords.push_back(r);
                if (r.normTitle.find("sanshin") != std::string::npos) {
                    sawSanshin = true;
                }
            },
            /*forceRefresh=*/false);
        QVERIFY(cached.ok);
        QVERIFY(cached.usedCache);
        QCOMPARE(fromCache, 3);
        QVERIFY(sawSanshin); // folded norm survived the streaming deserialize

        int fromDb = 0;
        QVector<Search::SearchRecord> rebuiltRecords;
        const SearchCli::LoadResult rebuilt = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&](const Search::SearchRecord &r) {
                ++fromDb;
                rebuiltRecords.push_back(r);
            }, /*forceRefresh=*/true);
        QVERIFY(rebuilt.ok);
        QVERIFY(rebuilt.rebuilt);
        QCOMPARE(fromDb, 3);
        QCOMPARE(cachedRecords.size(), rebuiltRecords.size());
        for (qsizetype i = 0; i < cachedRecords.size(); ++i) {
            const Search::SearchRecord &a = cachedRecords[i];
            const Search::SearchRecord &b = rebuiltRecords[i];
#define COMPARE_STREAMED_FIELD(field) QCOMPARE(a.field, b.field)
            COMPARE_STREAMED_FIELD(title);
            COMPARE_STREAMED_FIELD(artistName);
            COMPARE_STREAMED_FIELD(albumArtistName);
            COMPARE_STREAMED_FIELD(albumTitle);
            COMPARE_STREAMED_FIELD(date);
            COMPARE_STREAMED_FIELD(filename);
            COMPARE_STREAMED_FIELD(path);
            COMPARE_STREAMED_FIELD(normTitle);
            COMPARE_STREAMED_FIELD(normArtist);
            COMPARE_STREAMED_FIELD(normAlbumArtist);
            COMPARE_STREAMED_FIELD(normAlbum);
            COMPARE_STREAMED_FIELD(normFilename);
            COMPARE_STREAMED_FIELD(normPath);
            COMPARE_STREAMED_FIELD(durationMs);
            COMPARE_STREAMED_FIELD(rating0To100);
            COMPARE_STREAMED_FIELD(sampleRateHz);
            COMPARE_STREAMED_FIELD(bitrateKbps);
            COMPARE_STREAMED_FIELD(channels);
            COMPARE_STREAMED_FIELD(bitDepth);
            COMPARE_STREAMED_FIELD(codec);
            COMPARE_STREAMED_FIELD(trackNumber);
            COMPARE_STREAMED_FIELD(discNumber);
            COMPARE_STREAMED_FIELD(fileMtime);
            COMPARE_STREAMED_FIELD(fileSize);
            COMPARE_STREAMED_FIELD(source);
#undef COMPARE_STREAMED_FIELD
        }
    }

    void cliOutputMatchesWarmCacheAndRefresh()
    {
        const auto runSearch = [](const QStringList &arguments, QByteArray &output, QString &failure) {
            QProcess process;
            process.setProgram(muzaitenCommandPath());
            process.setArguments(arguments);
            process.start();
            if (!process.waitForFinished(10000)) {
                process.kill();
                process.waitForFinished();
                failure = process.errorString();
                return false;
            }
            output = process.readAllStandardOutput();
            if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
                failure = QString::fromUtf8(process.readAllStandardError());
                return false;
            }
            return true;
        };

        QByteArray warmTsv;
        QByteArray refreshedTsv;
        QString failure;
        QVERIFY2(runSearch({QStringLiteral("search")}, warmTsv, failure), qPrintable(failure));
        QVERIFY2(runSearch({QStringLiteral("search"), QStringLiteral("--refresh")}, refreshedTsv, failure),
                 qPrintable(failure));
        QCOMPARE(warmTsv, refreshedTsv);

        QByteArray warmJson;
        QByteArray refreshedJson;
        QVERIFY2(runSearch({QStringLiteral("--json"), QStringLiteral("search")}, warmJson, failure),
                 qPrintable(failure));
        QVERIFY2(runSearch({QStringLiteral("--json"), QStringLiteral("search"), QStringLiteral("--refresh")},
                           refreshedJson, failure), qPrintable(failure));
        QCOMPARE(warmJson, refreshedJson);
    }

    void fzfRecordsMatchWarmCacheAndRefresh()
    {
        const QString ctlPath = muzaitenCommandPath();
        const QString scriptPath = QStandardPaths::findExecutable(QStringLiteral("script"));
        QVERIFY2(QFileInfo::exists(ctlPath), qPrintable(ctlPath));
        if (scriptPath.isEmpty()) QSKIP("util-linux script is needed for the fzf PTY fixture");

        const QString fakeBin = m_temp.path() + QStringLiteral("/fake-bin");
        QVERIFY(QDir().mkpath(fakeBin));
        QFile fakeFzf(QDir(fakeBin).filePath(QStringLiteral("fzf")));
        QVERIFY(fakeFzf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray fakeFzfSource =
            QByteArrayLiteral("#!/bin/sh\nexec /usr/bin/cat > \"$MUZAITEN_FZF_CAPTURE\"\n");
        QCOMPARE(fakeFzf.write(fakeFzfSource), static_cast<qint64>(fakeFzfSource.size()));
        fakeFzf.close();
        QVERIFY(fakeFzf.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
                                       | QFile::ReadGroup | QFile::ExeGroup
                                       | QFile::ReadOther | QFile::ExeOther));

        const auto capturePicker = [&](const QString &capturePath, bool refresh, QString &failure) {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert(QStringLiteral("PATH"), fakeBin + QLatin1Char(':') + env.value(QStringLiteral("PATH")));
            env.insert(QStringLiteral("MUZAITEN_FZF_CAPTURE"), capturePath);

            QProcess process;
            process.setProgram(scriptPath);
            process.setArguments({QStringLiteral("--quiet"), QStringLiteral("--return"),
                QStringLiteral("--command"),
                QStringLiteral("\"%1\" search%2").arg(ctlPath,
                    refresh ? QStringLiteral(" --refresh") : QString()),
                QStringLiteral("/dev/null")});
            process.setProcessEnvironment(env);
            process.start();
            if (!process.waitForFinished(10000)) {
                process.kill();
                process.waitForFinished();
                failure = process.errorString();
                return false;
            }
            if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
                failure = QString::fromUtf8(process.readAllStandardError());
                return false;
            }
            return QFileInfo::exists(capturePath);
        };

        QByteArray warm;
        QByteArray refreshed;
        QString failure;
        const QString warmPath = m_temp.path() + QStringLiteral("/fzf-warm.bin");
        const QString refreshedPath = m_temp.path() + QStringLiteral("/fzf-refreshed.bin");
        QVERIFY2(capturePicker(warmPath, false, failure), qPrintable(failure));
        QFile warmFile(warmPath);
        QVERIFY(warmFile.open(QIODevice::ReadOnly));
        warm = warmFile.readAll();
        QVERIFY2(capturePicker(refreshedPath, true, failure), qPrintable(failure));
        QFile refreshedFile(refreshedPath);
        QVERIFY(refreshedFile.open(QIODevice::ReadOnly));
        refreshed = refreshedFile.readAll();
        QVERIFY(!warm.isEmpty());
        QCOMPARE(warm, refreshed);
    }

    void streamRecordsStopsAfterCorruptCacheOutput()
    {
        QFile cache(QString::fromStdString(SearchCli::cachePath()));
        QVERIFY(cache.open(QIODevice::ReadOnly));
        QByteArray bytes = cache.readAll();
        QVERIFY(!bytes.isEmpty());
        cache.close();

        bytes.append('x');
        QVERIFY(cache.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(cache.write(bytes), static_cast<qint64>(bytes.size()));
        cache.close();

        int rows = 0;
        const SearchCli::LoadResult corrupt = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&rows](const Search::SearchRecord &) { ++rows; }, /*forceRefresh=*/false);
        QVERIFY(!corrupt.ok);
        QVERIFY(!corrupt.usedCache);
        QVERIFY(!corrupt.rebuilt);
        QCOMPARE(corrupt.trackCount, 3);
        QCOMPARE(rows, 3);
        QCOMPARE(corrupt.error, std::string("Search cache is corrupt; retry with --refresh"));

        int refreshedRows = 0;
        const SearchCli::LoadResult refreshed = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&refreshedRows](const Search::SearchRecord &) { ++refreshedRows; }, /*forceRefresh=*/true);
        QVERIFY(refreshed.ok);
        QVERIFY(refreshed.rebuilt);
        QCOMPARE(refreshedRows, 3);
    }

    void streamRecordsRebuildsStaleCacheWithoutDuplicateRows()
    {
        const std::string dbPath = StoreGeneration::select().library().path();
        {
            Database db("cli-stream-stale-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY2(db.open(dbPath), db.lastError().c_str());
            QVERIFY2(db.upsertTrack(makeTrack(m_temp.path(), QStringLiteral("04.flac"),
                                              QStringLiteral("Fourth"), 20)),
                     db.lastError().c_str());
        }

        QVector<Search::SearchRecord> records;
        const SearchCli::LoadResult stale = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&records](const Search::SearchRecord &record) { records.push_back(record); },
            /*forceRefresh=*/false);
        QVERIFY2(stale.ok, stale.error.c_str());
        QVERIFY(stale.wasStale);
        QVERIFY(stale.rebuilt);
        QVERIFY(!stale.usedCache);
        QCOMPARE(stale.trackCount, 4);
        QCOMPARE(records.size(), 4);
        const auto fourthCount = std::count_if(records.cbegin(), records.cend(),
                                               [](const Search::SearchRecord &record) {
            return record.title == "Fourth";
        });
        QCOMPARE(static_cast<int>(fourthCount), 1);
    }

    void clearCacheRemovesFile()
    {
        // The previous test left a cache in place.
        QVERIFY(QFile::exists(QString::fromStdString(SearchCli::cachePath())));
        std::string path;
        QVERIFY(SearchCli::clearCache(&path));
        QCOMPARE(path, SearchCli::cachePath());
        QVERIFY(!QFile::exists(QString::fromStdString(SearchCli::cachePath())));
        QVERIFY(!SearchCli::clearCache(nullptr)); // already gone
    }

    void semanticSearchRanksInjectedQueryVector()
    {
        const std::string dbPath = StoreGeneration::select().library().path();
        Track warm = makeTrack(m_temp.path(), QStringLiteral("10.flac"), QStringLiteral("Warm Piano"), 70);
        warm.artistName = "Alpha";
        warm.albumArtistName = "Alpha";
        warm.albumTitle = "Late Room";
        warm.codec = "flac";
        warm.bitDepth = 24;
        warm.sampleRateHz = 96000;

        Track bright = makeTrack(m_temp.path(), QStringLiteral("11.flac"), QStringLiteral("Bright Synth"), 70);
        bright.artistName = "Beta";
        bright.albumArtistName = "Beta";
        bright.albumTitle = "Morning";
        bright.codec = "mp3";
        bright.bitrateKbps = 320;

        {
            Database db("semantic-cli-setup-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY2(db.open(dbPath), db.lastError().c_str());
            QVERIFY2(db.upsertTrack(warm), db.lastError().c_str());
            QVERIFY2(db.upsertTrack(bright), db.lastError().c_str());
        }

        QString error;
        const QString featurePath = QDir(qEnvironmentVariable("MUZAITEN_DATA_DIR")).filePath(QStringLiteral("features.sqlite"));
        QVERIFY2(createSemanticFeatureFixture(featurePath,
                                              {
                                                  {QString::fromStdString(warm.path), 101, QByteArray::fromHex("0000803f00000000")},
                                                  {QString::fromStdString(bright.path), 102, QByteArray::fromHex("000000000000803f")},
                                              },
                                              &error),
                 qPrintable(error));

        const QString ctlPath = muzaitenCommandPath();
        QVERIFY2(QFileInfo::exists(ctlPath), qPrintable(ctlPath));

        QProcess ctl;
        ctl.setProgram(ctlPath);
        ctl.setArguments({
            QStringLiteral("--json"),
            QStringLiteral("semantic-search"),
            QStringLiteral("warm piano"),
            QStringLiteral("--limit"),
            QStringLiteral("1"),
            QStringLiteral("--query-vector-json"),
            QStringLiteral("[1,0]"),
        });
        ctl.start();
        QVERIFY2(ctl.waitForFinished(10000), qPrintable(ctl.errorString()));
        QCOMPARE(ctl.exitStatus(), QProcess::NormalExit);
        QCOMPARE(ctl.exitCode(), 0);

        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(ctl.readAllStandardOutput(), &parseError);
        QVERIFY2(parseError.error == QJsonParseError::NoError, qPrintable(parseError.errorString()));
        QVERIFY(document.isArray());
        const QJsonArray results = document.array();
        QCOMPARE(results.size(), 1);
        const QJsonObject result = results.at(0).toObject();
        QCOMPARE(result.value(QStringLiteral("content_group_id")).toInt(), 101);
        QCOMPARE(result.value(QStringLiteral("path")).toString(), QString::fromStdString(warm.path));
        QCOMPARE(result.value(QStringLiteral("title")).toString(), QString::fromStdString(warm.title));
        QVERIFY(result.value(QStringLiteral("score")).toDouble() > 0.99);
    }

    void semanticSearchWithoutEmbedderReportsCleanError()
    {
        const QString ctlPath = muzaitenCommandPath();
        QVERIFY2(QFileInfo::exists(ctlPath), qPrintable(ctlPath));

        const QString isolatedDataDir = m_temp.path() + QStringLiteral("/no-embedder-data");
        QDir().mkpath(isolatedDataDir);
        {
            Database db("semantic-no-embedder-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY2(db.open(QDir(isolatedDataDir).filePath(QStringLiteral("library.sqlite")).toStdString()),
                     db.lastError().c_str());
        }
        QString fixtureError;
        QVERIFY2(createSemanticFeatureFixture(
                     QDir(isolatedDataDir).filePath(QStringLiteral("features.sqlite")), {}, &fixtureError),
                 qPrintable(fixtureError));

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("PATH"), m_temp.path() + QStringLiteral("/empty-bin"));
        env.insert(QStringLiteral("MUZAITEN_STATE_DIR"), m_temp.path() + QStringLiteral("/state"));
        env.insert(QStringLiteral("MUZAITEN_DATA_DIR"), isolatedDataDir);
        env.insert(QStringLiteral("MUZAITEN_CACHE_DIR"), m_temp.path() + QStringLiteral("/empty-cache"));
        env.insert(QStringLiteral("XDG_DATA_HOME"), m_temp.path() + QStringLiteral("/empty-xdg"));
        env.insert(QStringLiteral("UV_TOOL_BIN_DIR"), m_temp.path() + QStringLiteral("/empty-bin"));
        env.remove(QStringLiteral("MUZAITEN_FEATURES_CLAP"));

        QProcess ctl;
        ctl.setProgram(ctlPath);
        ctl.setProcessEnvironment(env);
        ctl.setArguments({
            QStringLiteral("semantic-search"),
            QStringLiteral("warm piano"),
            QStringLiteral("--limit"),
            QStringLiteral("1"),
        });
        ctl.start();
        QVERIFY2(ctl.waitForFinished(10000), qPrintable(ctl.errorString()));
        QCOMPARE(ctl.exitStatus(), QProcess::NormalExit);
        QCOMPARE(ctl.exitCode(), 1);
        QVERIFY(QString::fromUtf8(ctl.readAllStandardError())
                    .contains(QStringLiteral("semantic search requires a ready CLAP provider")));
    }

    void radioLearnLoaderJoinsUnheardQueueRemovals()
    {
        const QString historyPath = m_temp.path() + QStringLiteral("/removals-history.sqlite");
        {
            ListenHistoryStore store(historyPath.toStdString());
            QVERIFY(store.isOpen());
            const QString root = m_temp.path() + QStringLiteral("/removals");

            // A pick that played and was skipped early: the play label.
            const Track skipped = radioLearnTrack(root + QStringLiteral("/skipped.flac"));
            recordRadioPick(store, skipped, 1000, pickComponents(QStringLiteral("genre"), 3.0));
            recordPlayEvent(store, skipped, 1010, QStringLiteral("radio"), QStringLiteral("skipped"), 30000, 240000);

            // A pick removed from the queue unheard: the removal label.
            const Track removed = radioLearnTrack(root + QStringLiteral("/removed.flac"));
            recordRadioPick(store, removed, 2000, pickComponents(QStringLiteral("rating"), 1.5));
            recordQueueRemoval(store, removed, 2100, true, true);

            // Removed and then played in the window: the play wins outright.
            const Track replayed = radioLearnTrack(root + QStringLiteral("/replayed.flac"));
            recordRadioPick(store, replayed, 3000, pickComponents(QStringLiteral("genre"), 3.0));
            recordQueueRemoval(store, replayed, 3050, true, true);
            recordPlayEvent(store, replayed, 3100, QStringLiteral("radio"), QStringLiteral("finished"), 240000, 240000);

            // Removals that say nothing about the pick: not radio's own row,
            // already heard, outside the window, or before the pick.
            const Track manual = radioLearnTrack(root + QStringLiteral("/manual.flac"));
            recordRadioPick(store, manual, 4000, pickComponents(QStringLiteral("genre"), 3.0));
            recordQueueRemoval(store, manual, 4100, false, true);
            const Track heard = radioLearnTrack(root + QStringLiteral("/heard.flac"));
            recordRadioPick(store, heard, 5000, pickComponents(QStringLiteral("genre"), 3.0));
            recordQueueRemoval(store, heard, 5100, true, false);
            const Track late = radioLearnTrack(root + QStringLiteral("/late.flac"));
            recordRadioPick(store, late, 6000, pickComponents(QStringLiteral("genre"), 3.0));
            recordQueueRemoval(store, late, 6000 + WeightLearnerData::kJoinWindowSecs + 1, true, true);
            const Track before = radioLearnTrack(root + QStringLiteral("/before.flac"));
            recordRadioPick(store, before, 7000, pickComponents(QStringLiteral("genre"), 3.0));
            recordQueueRemoval(store, before, 6990, true, true);
        }

        const WeightLearnerData::LoadResult load = WeightLearnerData::loadSamplesFromFile(StoreFixtureFile::at(historyPath));
        QVERIFY2(load.error.empty(), load.error.c_str());
        QCOMPARE(load.playSamples, 2);
        QCOMPARE(load.removalSamples, 1);
        QCOMPARE(load.samples.size(), std::size_t(3));
        QCOMPARE(load.skippedInvalidWeights, 0);
        QCOMPARE(load.skippedNoSignals, 0);

        // Play samples come first, in pick order; removal samples follow.
        QVERIFY(load.samples.at(0).earlySkip);
        QCOMPARE(load.samples.at(0).weight, 1.0);
        QVERIFY(load.samples.at(0).features.contains("genre"));
        QVERIFY(!load.samples.at(1).earlySkip);
        QCOMPARE(load.samples.at(1).weight, 1.0);
        QVERIFY(load.samples.at(2).earlySkip);
        QCOMPARE(load.samples.at(2).weight, WeightLearnerData::kRemovalWeight);
        QCOMPARE(WeightLearnerData::kRemovalWeight, 0.5);
        QVERIFY(load.samples.at(2).features.contains("rating"));
    }

    void radioLearnDryRunAndSaveUseJoinedTelemetry()
    {
        const QString dataDir = qEnvironmentVariable("MUZAITEN_DATA_DIR");
        QFile::remove(QString::fromStdString(RadioProfileStore::storagePath()));
        createRadioLearnFixture(dataDir);
        const WeightLearnerData::LoadResult load =
            WeightLearnerData::loadSamplesFromFile(StoreFixtureFile::at(QDir(dataDir).filePath(QStringLiteral("history.sqlite"))));
        QVERIFY2(load.error.empty(), load.error.c_str());
        QCOMPARE(load.samples.size(), std::size_t(4));
        QCOMPARE(load.playSamples, 3);
        QCOMPARE(load.removalSamples, 1);
        QCOMPARE(WeightLearnerData::kJoinWindowSecs, 12 * 60 * 60);
        int earlySkips = 0;
        for (const WeightLearner::Sample &sample : load.samples) {
            if (sample.earlySkip) {
                ++earlySkips;
            }
        }
        QCOMPARE(earlySkips, 2);

        const QString ctlPath = muzaitenCommandPath();
        QVERIFY2(QFileInfo::exists(ctlPath), qPrintable(ctlPath));

        QProcess dryRun;
        dryRun.setProgram(ctlPath);
        dryRun.setArguments({
            QStringLiteral("--json"),
            QStringLiteral("radio-learn"),
            QStringLiteral("--dry-run"),
            QStringLiteral("--min-samples"),
            QStringLiteral("3"),
        });
        dryRun.start();
        QVERIFY2(dryRun.waitForFinished(10000), qPrintable(dryRun.errorString()));
        QCOMPARE(dryRun.exitStatus(), QProcess::NormalExit);
        QCOMPARE(dryRun.exitCode(), 0);

        QJsonParseError parseError;
        const QJsonDocument dryDocument = QJsonDocument::fromJson(dryRun.readAllStandardOutput(), &parseError);
        QVERIFY2(parseError.error == QJsonParseError::NoError, qPrintable(parseError.errorString()));
        const QJsonObject dry = dryDocument.object();
        QVERIFY(dry.value(QStringLiteral("dry_run")).toBool());
        QCOMPARE(dry.value(QStringLiteral("sample_count")).toInt(), 4);
        QCOMPARE(dry.value(QStringLiteral("positive_labels")).toInt(), 2);
        QCOMPARE(dry.value(QStringLiteral("play_samples")).toInt(), 3);
        QCOMPARE(dry.value(QStringLiteral("removal_samples")).toInt(), 1);
        QCOMPARE(dry.value(QStringLiteral("removal_weight")).toDouble(), WeightLearnerData::kRemovalWeight);
        QCOMPARE(dry.value(QStringLiteral("join_window_seconds")).toInt(), 12 * 60 * 60);
        QVERIFY(dry.value(QStringLiteral("components")).toArray().size() > 0);

        QVERIFY(!QFile::exists(QString::fromStdString(RadioProfileStore::storagePath())));

        QProcess save;
        save.setProgram(ctlPath);
        save.setArguments({
            QStringLiteral("--json"),
            QStringLiteral("radio-learn"),
            QStringLiteral("--min-samples"),
            QStringLiteral("3"),
        });
        save.start();
        QVERIFY2(save.waitForFinished(10000), qPrintable(save.errorString()));
        QCOMPARE(save.exitStatus(), QProcess::NormalExit);
        QCOMPARE(save.exitCode(), 0);

        const QJsonDocument saveDocument = QJsonDocument::fromJson(save.readAllStandardOutput(), &parseError);
        QVERIFY2(parseError.error == QJsonParseError::NoError, qPrintable(parseError.errorString()));
        const QJsonObject saved = saveDocument.object();
        QVERIFY(!saved.value(QStringLiteral("dry_run")).toBool());
        QVERIFY(saved.value(QStringLiteral("profile")).toString().startsWith(QStringLiteral("learned-")));
        QCOMPARE(saved.value(QStringLiteral("sample_count")).toInt(), 4);
        QCOMPARE(saved.value(QStringLiteral("positive_labels")).toInt(), 2);
        QCOMPARE(saved.value(QStringLiteral("removal_samples")).toInt(), 1);

        RadioProfileStore profiles;
        QVERIFY(profiles.load());
        QCOMPARE(profiles.profiles().size(), std::size_t{2});
        QCOMPARE(profiles.activeProfileName(), std::string("Default"));
        const std::string savedProfileName = saved.value(QStringLiteral("profile")).toString().toStdString();
        const auto learned = std::find_if(profiles.profiles().cbegin(), profiles.profiles().cend(),
                                          [&savedProfileName](const RadioProfile &profile) {
            return profile.name == savedProfileName;
        });
        QVERIFY(learned != profiles.profiles().cend());
        QCOMPARE(learned->origin, RadioProfile::Origin::Learned);
        QCOMPARE(learned->weights.genreWeight,
                 saved.value(QStringLiteral("suggested")).toObject()
                     .value(QStringLiteral("genreWeight")).toDouble());
    }

    void radioProfileExchangeUsesLocalFiles()
    {
        const QString ctl = muzaitenCommandPath();
        QVERIFY(QFileInfo::exists(ctl));
        QTemporaryDir isolated;
        QVERIFY(isolated.isValid());
        const QString sender = isolated.filePath(QStringLiteral("sender"));
        const QString recipient = isolated.filePath(QStringLiteral("recipient"));
        const QString input = isolated.filePath(QStringLiteral("profile.json"));
        RadioProfile profile = RadioProfileStore::defaultProfile();
        profile.name = "Evening";
        profile.weights.audioWeight = 4.25;
        profile.sessionDecay = {14, 1.0, 0.3, 0.6};
        std::string error;
        QVERIFY(RadioProfileExchange::write(input.toStdString(), profile, false, false, &error));
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        for (const QString &key : {QStringLiteral("MUZAITEN_CONFIG_DIR"), QStringLiteral("MUZAITEN_DATA_DIR"),
                                  QStringLiteral("MUZAITEN_STATE_DIR"), QStringLiteral("MUZAITEN_CACHE_DIR"),
                                  QStringLiteral("MUZAITEN_DEV_STATE")}) {
            environment.remove(key);
        }
        QByteArray output;
        QByteArray stderrOutput;
        const auto run = [&](const QString &root, const QStringList &arguments) {
            QProcess process;
            QProcessEnvironment env = environment;
            env.insert(QStringLiteral("MUZAITEN_STATE_ROOT"), root);
            process.setProcessEnvironment(env);
            process.start(ctl, QStringList{QStringLiteral("--json"), QStringLiteral("radio-weights")} + arguments);
            if (!process.waitForFinished(10000) || process.exitStatus() != QProcess::NormalExit) {
                return -1;
            }
            output = process.readAllStandardOutput();
            stderrOutput = process.readAllStandardError();
            return process.exitCode();
        };
        const auto bytes = [](const QString &path) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) {
                return QByteArray{};
            }
            return file.readAll();
        };
        const QString storage = recipient + QStringLiteral("/config/radio-profiles.json");
        QCOMPARE(run(recipient, {QStringLiteral("import"), input, QStringLiteral("--dry-run")}), 0);
        QVERIFY(!QFile::exists(storage));
        QCOMPARE(QJsonDocument::fromJson(output).object().value(QStringLiteral("profile")).toObject(),
                 QJsonDocument::fromJson(bytes(input)).object());
        QCOMPARE(run(sender, {QStringLiteral("import"), input}), 0);
        const QString exported = isolated.filePath(QStringLiteral("export.json"));
        QCOMPARE(run(sender, {QStringLiteral("export"), exported, QStringLiteral("--profile"), QString::fromStdString(profile.name)}), 0);
        QCOMPARE(run(recipient, {QStringLiteral("import"), exported}), 0);
        const QByteArray before = bytes(storage);
        const QString liveLockPath = recipient + QStringLiteral("/state/muzaiten.lock");
        QVERIFY(QDir().mkpath(QFileInfo(liveLockPath).absolutePath()));
        QLockFile runningApp(liveLockPath);
        QVERIFY(runningApp.tryLock(0));
        QCOMPARE(run(recipient, {QStringLiteral("import"), exported, QStringLiteral("--replace")}), 1);
        QVERIFY(stderrOutput.contains("Close the running muzaiten app"));
        QCOMPARE(bytes(storage), before);
        QCOMPARE(run(recipient, {QStringLiteral("import"), exported, QStringLiteral("--dry-run")}), 0);
        QCOMPARE(bytes(storage), before);
        runningApp.unlock();
        QCOMPARE(run(recipient, {QStringLiteral("import"), exported}), 1);
        QCOMPARE(bytes(storage), before);
        QCOMPARE(run(recipient, {QStringLiteral("import"), exported, QStringLiteral("--dry-run")}), 0);
        QVERIFY(QJsonDocument::fromJson(output).object().value(QStringLiteral("requires_replace")).toBool());
        QCOMPARE(bytes(storage), before);
        QCOMPARE(run(recipient, {QStringLiteral("import"), exported, QStringLiteral("--replace")}), 0);
        const QString roundTrip = isolated.filePath(QStringLiteral("roundtrip.json"));
        QCOMPARE(run(recipient, {QStringLiteral("export"), roundTrip, QStringLiteral("--profile"), QString::fromStdString(profile.name)}), 0);
        QCOMPARE(bytes(exported), bytes(roundTrip));
        QCOMPARE(run(recipient, {QStringLiteral("export"), roundTrip, QStringLiteral("--profile"), QString::fromStdString(profile.name)}), 1);
        QCOMPARE(run(recipient, {QStringLiteral("export"), roundTrip, QStringLiteral("--profile"), QString::fromStdString(profile.name),
                                 QStringLiteral("--replace")}), 0);
        const QByteArray after = bytes(storage);
        const QJsonObject validObject = QJsonDocument::fromJson(bytes(exported)).object();
        QJsonObject wrongVersion = validObject;
        wrongVersion.insert(QStringLiteral("version"), 2);
        QJsonObject unknownKey = validObject;
        unknownKey.insert(QStringLiteral("history"), QJsonArray{});
        QJsonObject negativeWeight = validObject;
        QJsonObject weights = negativeWeight.value(QStringLiteral("weights")).toObject();
        weights.insert(QStringLiteral("genreWeight"), -1.0);
        negativeWeight.insert(QStringLiteral("weights"), weights);
        QJsonObject invisibleName = validObject;
        invisibleName.insert(QStringLiteral("name"), QStringLiteral("Evening") + QChar(0x200B));
        const QVector<QByteArray> invalidFiles{
            QByteArray("{"), QByteArray(RadioProfileExchange::MaximumBytes + 1, ' '),
            bytes(exported).left(bytes(exported).size() / 2),
            QJsonDocument(wrongVersion).toJson(), QJsonDocument(unknownKey).toJson(),
            QJsonDocument(negativeWeight).toJson(), QJsonDocument(invisibleName).toJson(),
            QByteArray("{\"format\":\"muzaiten-radio-profile\",\"version\":NaN}")};
        for (const QByteArray &invalid : invalidFiles) {
            const QString badPath = isolated.filePath(QStringLiteral("rejected.json"));
            QFile file(badPath);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(file.write(invalid), invalid.size());
            file.close();
            QCOMPARE(run(recipient, {QStringLiteral("import"), badPath}), 1);
            QCOMPARE(bytes(storage), after);
        }
        profile.origin = RadioProfile::Origin::Learned;
        profile.name = "Learned";
        QVERIFY(RadioProfileExchange::write(input.toStdString(), profile, true, true, &error));
        QCOMPARE(run(sender, {QStringLiteral("import"), input}), 0);
        const QString learned = isolated.filePath(QStringLiteral("learned.json"));
        QCOMPARE(run(sender, {QStringLiteral("export"), learned, QStringLiteral("--profile"), QString::fromStdString(profile.name)}), 1);
        QVERIFY(stderrOutput.contains("--allow-learned"));
        QVERIFY(!QFile::exists(learned));
        QCOMPARE(run(sender, {QStringLiteral("export"), learned, QStringLiteral("--profile"), QString::fromStdString(profile.name),
                             QStringLiteral("--allow-learned")}), 0);
        QCOMPARE(run(recipient, {QStringLiteral("import"), learned}), 0);
        const QString learnedRoundTrip = isolated.filePath(QStringLiteral("learned-roundtrip.json"));
        QCOMPARE(run(recipient, {QStringLiteral("export"), learnedRoundTrip, QStringLiteral("--profile"), QString::fromStdString(profile.name),
                                QStringLiteral("--allow-learned")}), 0);
        QCOMPARE(bytes(learned), bytes(learnedRoundTrip));
    }

    void radioWeightCommandsUseProfilesAndMigrateLegacyWeights()
    {
        const QString dataDir = qEnvironmentVariable("MUZAITEN_DATA_DIR");
        QFile::remove(QString::fromStdString(RadioProfileStore::storagePath()));

        TrackScorer::Weights legacyWeights = TrackScorer::defaultWeights();
        legacyWeights.audioWeight = 3.5;
        Database db("radio-weights-legacy-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(QDir(dataDir).filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());
        QVERIFY(db.setSetting("radio.scoringWeights", TrackScorer::weightsToJson(legacyWeights)));
        QObject flushed;
        bool finished = false;
        bool persisted = false;
        db.settingsMirror()->flush({}, [&](bool ok) { persisted = ok; finished = true; });
        QTRY_VERIFY(finished);
        QVERIFY(persisted);

        const QString ctlPath = muzaitenCommandPath();
        QVERIFY2(QFileInfo::exists(ctlPath), qPrintable(ctlPath));
        const auto run = [&ctlPath](const QStringList &arguments, QJsonDocument *document) {
            QString error;
            *document = runJsonCommand(ctlPath, arguments, &error);
            QVERIFY2(error.isEmpty(), qPrintable(error));
        };

        QJsonDocument document;
        run({QStringLiteral("--json"), QStringLiteral("radio-weights"), QStringLiteral("get")}, &document);
        const QJsonObject migrated = document.object();
        QCOMPARE(migrated.value(QStringLiteral("profile")).toString(), QStringLiteral("Default"));
        QCOMPARE(migrated.value(QStringLiteral("active")).toObject()
                     .value(QStringLiteral("audioWeight")).toDouble(), legacyWeights.audioWeight);

        TrackScorer::Weights editedWeights = legacyWeights;
        editedWeights.energyWeight = 6.25;
        run({QStringLiteral("--json"), QStringLiteral("radio-weights"), QStringLiteral("set"),
             QString::fromStdString(TrackScorer::weightsToJson(editedWeights))}, &document);
        run({QStringLiteral("--json"), QStringLiteral("radio-weights"), QStringLiteral("save"),
             QStringLiteral("Night")}, &document);
        run({QStringLiteral("--json"), QStringLiteral("radio-weights"), QStringLiteral("apply"),
             QStringLiteral("Night")}, &document);
        const QJsonObject applied = document.object();
        QCOMPARE(applied.value(QStringLiteral("name")).toString(), QStringLiteral("Night"));

        run({QStringLiteral("--json"), QStringLiteral("radio-weights"), QStringLiteral("list")}, &document);
        const QJsonArray listed = document.array();
        QCOMPARE(listed.size(), 2);
        QVERIFY(std::any_of(listed.cbegin(), listed.cend(), [](const QJsonValue &value) {
            const QJsonObject profile = value.toObject();
            return profile.value(QStringLiteral("name")).toString() == QLatin1String("Night")
                && profile.value(QStringLiteral("active")).toBool();
        }));
        run({QStringLiteral("--json"), QStringLiteral("radio-weights"), QStringLiteral("remove"),
             QStringLiteral("Night")}, &document);

        RadioProfileStore profiles;
        QVERIFY(profiles.load());
        QCOMPARE(profiles.profiles().size(), std::size_t{1});
        QCOMPARE(profiles.activeProfileName(), std::string("Default"));
        QCOMPARE(profiles.activeProfile().weights.energyWeight, editedWeights.energyWeight);
        QCOMPARE(db.setting("radio.scoringWeights"), TrackScorer::weightsToJson(legacyWeights));
    }
};

QTEST_MAIN(SearchCliTest)
#include "test_search_cli.moc"
