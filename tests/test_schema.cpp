#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/Schema.h"
#include "TestSqlUtilQt.h"
#include "search/IndexCache.h"
#include "search/SearchRecord.h"
#include "FingerprintCursorFixture.h"

#include <QDir>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

class SchemaTest final : public QObject {
    Q_OBJECT

private slots:
    void failedMigrationRollsBackCreatedTables();
    void searchRevisionTracksRelevantFields();
    void searchRevisionSnapshotsAndRollback();
    void missingSearchTriggerInvalidatesIdentity();
    void migratesFreshDatabase();
    void enumeratedPlaceholdersStayIsolatedUntilScanned();
    void trackFingerprintsRejectsLateFetchError_data();
    void trackFingerprintsRejectsLateFetchError();
    void guessedPlaceholdersFollowVisibilitySetting();
    void upsertsTrackAndQueriesArtist();
    void repeatedScanSessionsReuseArtistsAndAlbums();
    void dedupMigrationRepointsAndRemovesOnlyTwins();
    void dateZeroMigrationClearsLegacyDates();
    void sortTagsFoldIntoSearchIndex();
    void scannedRatingOverridesUserRating();
    void pendingUserRatingOverridesScannedRating();
    void trackFlagsRoundTrip();
    void searchTracksLikeUsesPendingRatingOverlay();
    void searchIndexRatingMatchesTrackRatingMatrix();
    void pendingRatingWritesRoundTrip();
    void tracksWithUserRatingsRoundTrip();
    void missingTrackCleanupReturnsPaths();
    void userAlbumRatingOverridesAverageRating();
    void pendingTrackRatingAffectsAlbumAverage();
    void appSettingRoundTrips();
    void settingKeysUseLiteralPrefixes();
    void linkRootRoundTrips();
    void sourceRootRoundTrips();
    void sourceRootVisibilityFiltersLocalLibrary();
    void mpdTracksRoundTrip();
    void searchCacheRoundTrips();
    void searchCacheSignatureDetectsChange();
    void databaseCacheMemoryCanBeReleasedAndRestored();
    void trackGenresPopulatedOnUpsert();
    void trackGenresBackfillOnceFromBlobs();
    void trackGenresCascadeOnTrackDelete();
    void genreAliasesRoundTripAndMigrationIsIdempotent();
    void genreTagsSplitsAndFolds();
    void contentGroupPinsRoundTrip();
};

namespace {

Track makeTrack(const QTemporaryDir &temp, const QString &filename, int rating)
{
    Track track;
    track.path = temp.filePath(QStringLiteral("Artist/Album/%1").arg(filename)).toStdString();
    track.parentDir = temp.filePath(QStringLiteral("Artist/Album")).toStdString();
    track.filename = filename.toStdString();
    track.title = filename.toStdString();
    track.artistName = "Artist";
    track.albumArtistName = "Album Artist";
    track.albumTitle = "Album";
    track.trackNumber = filename.left(2).toInt();
    track.rating0To100 = rating;
    track.ratingSource = Rating::Source::VorbisRating;
    track.fileSize = 10;
    track.fileMtime = 20;
    return track;
}

std::string uniqueConn(const char *prefix)
{
    return std::string(prefix) + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
}

} // namespace

void SchemaTest::failedMigrationRollsBackCreatedTables()
{
    QTemporaryDir temporary;
    const QString path = temporary.filePath(QStringLiteral("library.sqlite"));
    {
        auto seed = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
        QVERIFY(seed.has_value());
        QVERIFY(seed->exec("CREATE TABLE artists(id INTEGER, marker TEXT)").has_value());
        QVERIFY(seed->exec("INSERT INTO artists VALUES(42, 'preserve')").has_value());
    }
    const std::string connection = QUuid::createUuid().toString().toStdString();
    Database db(connection);
    QVERIFY(!db.open(path.toStdString()));
    auto check = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
    QVERIFY(check.has_value());
    auto tables = check->prepare("SELECT name FROM sqlite_master WHERE type='table'");
    QVERIFY(tables.has_value());
    auto row = tables->step();
    QVERIFY(row.has_value() && *row);
    QCOMPARE(SqlUtil::columnString(*tables, 0), std::string("artists"));
    row = tables->step();
    QVERIFY(row.has_value() && !*row);
    auto marker = check->prepare("SELECT marker FROM artists WHERE id=42");
    QVERIFY(marker.has_value());
    row = marker->step();
    QVERIFY(row.has_value() && *row);
    QCOMPARE(SqlUtil::columnString(*marker, 0), std::string("preserve"));
}

void SchemaTest::migratesFreshDatabase()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    auto query = database.sqliteDb().prepare("SELECT MAX(version) FROM schema_migrations");
    QVERIFY(query.has_value());
    auto row = query->step();
    QVERIFY(row.has_value() && *row);
    QCOMPARE(query->columnInt(0), Schema::currentVersion);
    QVERIFY(database.sqliteDb().prepare("SELECT 1 FROM radio_ignored_genres LIMIT 1").has_value());
    QVERIFY(database.sqliteDb().prepare("SELECT 1 FROM radio_weight_profiles LIMIT 1").has_value());
    QVERIFY(database.sqliteDb().prepare("SELECT 1 FROM content_group_pins LIMIT 1").has_value());
}

void SchemaTest::databaseCacheMemoryCanBeReleasedAndRestored()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-cache-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    auto readCacheSize = [&]() -> int {
        auto q = database.sqliteDb().prepare("PRAGMA cache_size");
        if (!q) return 0;
        auto r = q->step();
        return (r && *r) ? q->columnInt(0) : 0;
    };
    QCOMPARE(readCacheSize(), -16384);

    database.releaseCacheMemory();
    QCOMPARE(readCacheSize(), -2000);

    database.restoreCacheMemory();
    QCOMPARE(readCacheSize(), -16384);
}

void SchemaTest::upsertsTrackAndQueriesArtist()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-track-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    track.title = "Track";

    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    const std::vector<Artist> artists = database.albumArtists();
    QCOMPARE(artists.size(), std::size_t(1));
    QCOMPARE(artists.front().name, std::string("Album Artist"));
    QCOMPARE(artists.front().albumCount, 1);

    const std::vector<Track> tracks = database.tracksForArtist("Album Artist");
    QCOMPARE(tracks.size(), std::size_t(1));
    QCOMPARE(tracks.front().rating0To100, 80);
    QCOMPARE(tracks.front().effectiveRating0To100, 80);
}

void SchemaTest::repeatedScanSessionsReuseArtistsAndAlbums()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-rescan-idempotence-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const std::vector<Track> tracks = {
        makeTrack(temp, QStringLiteral("01.flac"), 80),
        makeTrack(temp, QStringLiteral("02.flac"), 60),
    };
    database.beginScanSession();
    for (const Track &track : tracks) {
        QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    }
    database.endScanSession();

    auto queryInt = [&](std::string_view sql) -> int {
        auto q = database.sqliteDb().prepare(sql);
        if (!q) return -1;
        auto r = q->step();
        return (r && *r) ? q->columnInt(0) : -1;
    };
    const int artistCount = queryInt("SELECT COUNT(*) FROM artists");
    const int albumCount = queryInt("SELECT COUNT(*) FROM albums");

    database.beginScanSession();
    for (const Track &track : tracks) {
        QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    }
    database.endScanSession();

    QCOMPARE(queryInt("SELECT COUNT(*) FROM artists"), artistCount);
    QCOMPARE(queryInt("SELECT COUNT(*) FROM albums"), albumCount);
    QCOMPARE(artistCount, 1);
    QCOMPARE(albumCount, 1);
}

void SchemaTest::dedupMigrationRepointsAndRemovesOnlyTwins()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dbPath = temp.filePath(QStringLiteral("library.sqlite"));
    const std::string connectionName = uniqueConn("schema-dedup-migration-");

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath.toStdString()), database.lastError().c_str());
        QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("01.flac"), 80)), database.lastError().c_str());
    }

    qint64 keptArtistId = 0;
    qint64 keptAlbumId = 0;
    {
        auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(raw.has_value());
        QVERIFY(raw->exec("PRAGMA foreign_keys=ON").has_value());
        {
            auto q = raw->prepare("SELECT id FROM artists WHERE name = 'Album Artist' ORDER BY id LIMIT 1");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            keptArtistId = q->columnInt64(0);
        }
        {
            auto q = raw->prepare("SELECT id FROM albums WHERE title = 'Album' ORDER BY id LIMIT 1");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            keptAlbumId = q->columnInt64(0);
        }

        QVERIFY(raw->exec("INSERT INTO artists(name, sort_name, musicbrainz_artist_id) VALUES('Album Artist', NULL, NULL)").has_value());
        const qint64 duplicateArtistId = raw->lastInsertRowId();
        {
            auto q = raw->prepare("INSERT INTO albums(title, album_artist_id) VALUES('Album', ?)");
            QVERIFY(q.has_value());
            q->bind(1, duplicateArtistId);
            QVERIFY(q->exec().has_value());
        }
        const qint64 duplicateAlbumId = raw->lastInsertRowId();

        {
            auto q = raw->prepare("UPDATE tracks SET album_id = ?");
            QVERIFY(q.has_value());
            q->bind(1, duplicateAlbumId);
            QVERIFY(q->exec().has_value());
        }
        {
            auto q = raw->prepare(
                "INSERT INTO artwork(album_id, source_type, updated_at) VALUES(?, 'embedded', datetime('now'))");
            QVERIFY(q.has_value());
            q->bind(1, duplicateAlbumId);
            QVERIFY(q->exec().has_value());
        }
        {
            auto q = raw->prepare("INSERT INTO albums(title, album_artist_id) VALUES('Legitimately Trackless', ?)");
            QVERIFY(q.has_value());
            q->bind(1, keptArtistId);
            QVERIFY(q->exec().has_value());
        }
        QVERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 17").has_value());
    }

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath.toStdString()), database.lastError().c_str());
        auto &db = database.sqliteDb();
        {
            auto q = db.prepare("SELECT COUNT(*), MIN(id) FROM artists WHERE name = 'Album Artist'");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(q->columnInt(0), 1);
            QCOMPARE(q->columnInt64(1), keptArtistId);
        }
        {
            auto q = db.prepare("SELECT COUNT(*), MIN(id) FROM albums WHERE title = 'Album'");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(q->columnInt(0), 1);
            QCOMPARE(q->columnInt64(1), keptAlbumId);
        }
        {
            auto q = db.prepare("SELECT album_id FROM tracks LIMIT 1");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(q->columnInt64(0), keptAlbumId);
        }
        {
            auto q = db.prepare("SELECT album_id FROM artwork LIMIT 1");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(q->columnInt64(0), keptAlbumId);
        }
        {
            auto q = db.prepare("SELECT COUNT(*) FROM albums WHERE title = 'Legitimately Trackless'");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(q->columnInt(0), 1);
        }
        {
            auto q = db.prepare("SELECT COUNT(*) FROM schema_migrations WHERE version = 17");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(q->columnInt(0), 1);
        }
    }

    // Reopening with the marker present must leave the already-clean rows alone.
    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath.toStdString()), database.lastError().c_str());
        auto &db = database.sqliteDb();
        {
            auto q = db.prepare("SELECT COUNT(*) FROM artists");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(q->columnInt(0), 1);
        }
        {
            auto q = db.prepare("SELECT COUNT(*) FROM albums");
            QVERIFY(q.has_value());
            auto r = q->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(q->columnInt(0), 2);
        }
    }
}

void SchemaTest::dateZeroMigrationClearsLegacyDates()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString dbPath = temp.filePath(QStringLiteral("library.sqlite"));
    const std::string connectionName = uniqueConn("schema-date-zero-");
    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath.toStdString()), database.lastError().c_str());

        Track dated = makeTrack(temp, QStringLiteral("01.flac"), 80);
        dated.date = "2001";
        QVERIFY2(database.upsertTrack(dated), database.lastError().c_str());

        Track legacyZero = makeTrack(temp, QStringLiteral("02.flac"), 80);
        legacyZero.date = "0";
        QVERIFY2(database.upsertTrack(legacyZero), database.lastError().c_str());
    }

    {
        auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(raw.has_value());
        QVERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 18").has_value());
    }

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath.toStdString()), database.lastError().c_str());
        auto query = database.sqliteDb().prepare("SELECT date FROM tracks WHERE filename = '02.flac'");
        QVERIFY(query.has_value());
        auto row = query->step();
        QVERIFY(row.has_value() && *row);
        QVERIFY(query->columnIsNull(0));

        const std::vector<Album> albums = database.albumsForArtist("Album Artist");
        QCOMPARE(albums.size(), std::size_t(1));
        QCOMPARE(albums.front().date, std::string("2001"));

        Track unknownDate = makeTrack(temp, QStringLiteral("03.flac"), 80);
        QVERIFY2(database.upsertTrack(unknownDate), database.lastError().c_str());
        QCOMPARE(database.albumsForArtist("Album Artist").front().date, std::string("2001"));
    }
}

void SchemaTest::sortTagsFoldIntoSearchIndex()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-sort-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    track.title = "花";
    track.artistName = "宇多田ヒカル";
    track.artistSort = "Utada, Hikaru";
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());

    const std::vector<Search::SearchRecord> recs = database.allTracksForSearch();
    QCOMPARE(recs.size(), std::size_t(1));
    // The artist's romaji sort name is folded into the artist field, so "utada"
    // matches the original-script name; the kanji title romanizes via the dict.
    QVERIFY(recs.front().normArtist.find("utada") != std::string::npos);
    QVERIFY(recs.front().normTitle.find("hana") != std::string::npos);
}

void SchemaTest::scannedRatingOverridesUserRating()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-user-track-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    QVERIFY2(database.setUserTrackRating(track.path, 30), database.lastError().c_str());

    std::vector<Track> tracks = database.tracksForArtist("Album Artist");
    QCOMPARE(tracks.size(), std::size_t(1));
    QCOMPARE(tracks.front().rating0To100, 80);
    QCOMPARE(tracks.front().effectiveRating0To100, 80);
    QVERIFY(tracks.front().hasUserRating);

    QVERIFY2(database.clearUserTrackRating(track.path), database.lastError().c_str());
    tracks = database.tracksForArtist("Album Artist");
    QCOMPARE(tracks.front().effectiveRating0To100, 80);
    QVERIFY(!tracks.front().hasUserRating);
}

void SchemaTest::pendingUserRatingOverridesScannedRating()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-pending-user-track-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    QVERIFY2(database.setUserTrackRating(track.path, 30), database.lastError().c_str());
    QVERIFY2(database.setPendingTrackRatingWrite(track.path, 30, "pending"), database.lastError().c_str());

    std::vector<Track> tracks = database.tracksForArtist("Album Artist");
    QCOMPARE(tracks.size(), std::size_t(1));
    QCOMPARE(tracks.front().rating0To100, 80);
    QCOMPARE(tracks.front().effectiveRating0To100, 30);

    QVERIFY2(database.clearPendingTrackRatingWrite(track.path), database.lastError().c_str());
    tracks = database.tracksForArtist("Album Artist");
    QCOMPARE(tracks.front().effectiveRating0To100, 80);
}

void SchemaTest::trackFlagsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-track-flags-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const std::string pathA = temp.filePath(QStringLiteral("Artist/Album/01.flac")).toStdString();
    const std::string pathB = temp.filePath(QStringLiteral("Artist/Album/02.flac")).toStdString();
    QVERIFY(!database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    QVERIFY(!database.trackFlag(pathA, Database::TrackFlag::NoLearn));

    QVERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NeverRadio, true), database.lastError().c_str());
    QVERIFY(database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    QVERIFY(!database.trackFlag(pathA, Database::TrackFlag::NoLearn));
    QCOMPARE(database.flaggedPaths(Database::TrackFlag::NeverRadio), (std::unordered_set<std::string>{pathA}));
    QVERIFY(database.flaggedPaths(Database::TrackFlag::NoLearn).empty());

    QVERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NoLearn, true), database.lastError().c_str());
    QVERIFY2(database.setTrackFlag(pathB, Database::TrackFlag::NoLearn, true), database.lastError().c_str());
    QVERIFY(database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    QCOMPARE(database.flaggedPaths(Database::TrackFlag::NoLearn), (std::unordered_set<std::string>{pathA, pathB}));

    QVERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NeverRadio, false), database.lastError().c_str());
    QVERIFY(!database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    QVERIFY(database.trackFlag(pathA, Database::TrackFlag::NoLearn));
    QVERIFY(database.flaggedPaths(Database::TrackFlag::NeverRadio).empty());
}

void SchemaTest::searchTracksLikeUsesPendingRatingOverlay()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-search-pending-rating-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    track.title = "Searchable Song";
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    QVERIFY2(database.setUserTrackRating(track.path, 30), database.lastError().c_str());
    QVERIFY2(database.setPendingTrackRatingWrite(track.path, 30, "failed"), database.lastError().c_str());

    std::vector<Track> tracks = database.searchTracksLike("Searchable", 10);
    QCOMPARE(tracks.size(), std::size_t(1));
    QCOMPARE(tracks.front().rating0To100, 80);
    QCOMPARE(tracks.front().effectiveRating0To100, 30);

    QVERIFY2(database.clearPendingTrackRatingWrite(track.path), database.lastError().c_str());
    tracks = database.searchTracksLike("Searchable", 10);
    QCOMPARE(tracks.size(), std::size_t(1));
    QCOMPARE(tracks.front().effectiveRating0To100, 80);
}

void SchemaTest::pendingRatingWritesRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-pending-rating-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const Track track = makeTrack(temp, QStringLiteral("01.flac"), Rating::unset);
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    QVERIFY2(database.setPendingTrackRatingWrite(track.path, 70, "pending"), database.lastError().c_str());

    std::vector<Track> tracks = database.tracksWithPendingRatingWrites();
    QCOMPARE(tracks.size(), std::size_t(1));
    QCOMPARE(tracks.front().path, track.path);
    QCOMPARE(tracks.front().effectiveRating0To100, 70);

    QVERIFY(database.setUserTrackRating(track.path, 90));
    QVERIFY(database.setPendingTrackRatingWrite(track.path, 90, "pending"));
    QVERIFY(database.clearPendingTrackRatingWrite(track.path, 70));
    QVERIFY(database.recordRatingWriteFailure(track.path, 70, "failed", "old attempt"));
    QCOMPARE(database.tracksWithPendingRatingWrites().front().effectiveRating0To100, 90);
    QVERIFY(database.clearUserTrackRating(track.path));
    QVERIFY(database.clearPendingTrackRatingWrite(track.path));
    QVERIFY(database.recordRatingWriteFailure(track.path, 90, "failed", "canceled attempt"));
    QVERIFY(database.tracksWithPendingRatingWrites().empty());

    QVERIFY2(database.clearPendingTrackRatingWrite(track.path), database.lastError().c_str());
    tracks = database.tracksWithPendingRatingWrites();
    QCOMPARE(tracks.size(), std::size_t(0));
}

void SchemaTest::searchIndexRatingMatchesTrackRatingMatrix()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-search-rating-matrix-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const std::vector<std::string> statuses = {
        std::string(),
        "pending",
        "failed",
        "blocked_no_writable_path",
        "synced",
    };
    int trackNumber = 0;
    for (const std::string &status : statuses) {
        for (int ratingShape = 0; ratingShape < 3; ++ratingShape) {
            const bool hasScanned = ratingShape != 1;
            const bool hasUser = ratingShape != 0;
            Track track = makeTrack(temp,
                                    QStringLiteral("%1.flac").arg(++trackNumber, 2, 10, QLatin1Char('0')),
                                    hasScanned ? 80 : Rating::unset);
            QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
            if (hasUser) {
                QVERIFY2(database.setUserTrackRating(track.path, 30), database.lastError().c_str());
            }
            if (!status.empty()) {
                QVERIFY2(database.setPendingTrackRatingWrite(track.path, 30, status), database.lastError().c_str());
            }
        }
    }

    const std::vector<Search::SearchRecord> records = database.allTracksForSearch();
    QCOMPARE(records.size(), statuses.size() * 3);
    for (const Search::SearchRecord &record : records) {
        QCOMPARE(record.rating0To100, database.trackForPath(record.path).effectiveRating0To100);
    }
}

void SchemaTest::tracksWithUserRatingsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-user-ratings-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    Track track = makeTrack(temp, QStringLiteral("01.flac"), Rating::unset);
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    QVERIFY2(database.setUserTrackRating(track.path, 60), database.lastError().c_str());

    std::vector<Track> tracks = database.tracksWithUserRatings();
    QCOMPARE(tracks.size(), std::size_t(1));
    QCOMPARE(tracks.front().path, track.path);
    QCOMPARE(tracks.front().effectiveRating0To100, 60);

    QVERIFY2(database.updateScannedTrackRating(track.path, 90, Rating::Source::MusicBeeCompatible, 100, 200), database.lastError().c_str());
    tracks = database.tracksWithUserRatings();
    QCOMPARE(tracks.front().rating0To100, 90);
    QCOMPARE(tracks.front().effectiveRating0To100, 90);
}

void SchemaTest::missingTrackCleanupReturnsPaths()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-missing-cleanup-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const Track missing = makeTrack(temp, QStringLiteral("01.flac"), 80);
    const Track kept = makeTrack(temp, QStringLiteral("02.flac"), 60);
    QVERIFY2(database.upsertTrack(missing), database.lastError().c_str());
    QVERIFY2(database.upsertTrack(kept), database.lastError().c_str());

    QCOMPARE(database.markTracksMissing({missing.path}), 1);
    QCOMPARE(database.missingTrackPaths(), (std::vector<std::string>{missing.path}));
    QCOMPARE(database.missingTrackCount(), 1);
    QVERIFY(database.trackForPath(missing.path).missing);

    QCOMPARE(database.removeMissingTracks(), 1);
    QVERIFY(database.missingTrackPaths().empty());
    QVERIFY(database.trackForPath(missing.path).path.empty());
    QCOMPARE(database.trackForPath(kept.path).path, kept.path);
}

void SchemaTest::userAlbumRatingOverridesAverageRating()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-user-album-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("01.flac"), 80)), database.lastError().c_str());
    QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("02.flac"), 40)), database.lastError().c_str());

    std::vector<Album> albums = database.albumsForArtist("Album Artist");
    QCOMPARE(albums.size(), std::size_t(1));
    QCOMPARE(albums.front().effectiveRating0To100, 60);

    QVERIFY2(database.setUserAlbumRating("Album Artist", "Album", 90), database.lastError().c_str());
    albums = database.albumsForArtist("Album Artist");
    QCOMPARE(albums.front().effectiveRating0To100, 90);
    QVERIFY(albums.front().hasUserRating);
}

void SchemaTest::pendingTrackRatingAffectsAlbumAverage()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-pending-album-average-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const Track first = makeTrack(temp, QStringLiteral("01.flac"), 80);
    const Track second = makeTrack(temp, QStringLiteral("02.flac"), 40);
    QVERIFY2(database.upsertTrack(first), database.lastError().c_str());
    QVERIFY2(database.upsertTrack(second), database.lastError().c_str());
    QVERIFY2(database.setUserTrackRating(first.path, 20), database.lastError().c_str());
    QVERIFY2(database.setPendingTrackRatingWrite(first.path, 20, "pending"), database.lastError().c_str());

    std::vector<Album> albums = database.albumsForArtist("Album Artist");
    QCOMPARE(albums.size(), std::size_t(1));
    QCOMPARE(albums.front().effectiveRating0To100, 30);

    QVERIFY2(database.clearPendingTrackRatingWrite(first.path), database.lastError().c_str());
    albums = database.albumsForArtist("Album Artist");
    QCOMPARE(albums.front().effectiveRating0To100, 60);
}

void SchemaTest::appSettingRoundTrips()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-setting-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());
    QCOMPARE(database.setting("missing", "fallback"), std::string("fallback"));
    QVERIFY2(database.setSetting("trackTable.view", "{\"rowHeight\":24}"), database.lastError().c_str());
    QCOMPARE(database.setting("trackTable.view"), std::string("{\"rowHeight\":24}"));
}

void SchemaTest::settingKeysUseLiteralPrefixes()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-setting-keys-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    QVERIFY2(database.setSetting("scrobble.destination.a.token", "a"), database.lastError().c_str());
    QVERIFY2(database.setSetting("scrobble.destination.b.token", "b"), database.lastError().c_str());
    QVERIFY2(database.setSetting("scrobble.destinations", "document"), database.lastError().c_str());
    QVERIFY2(database.setSetting("scrobble.destination_x.token", "underscore"), database.lastError().c_str());

    QCOMPARE(database.settingKeys("scrobble.destination."),
             (std::vector<std::string>{"scrobble.destination.a.token",
                                       "scrobble.destination.b.token"}));

    QVERIFY2(database.setSetting("percent_%_token", "literal"), database.lastError().c_str());
    QVERIFY2(database.setSetting("percent_X_token", "wildcard"), database.lastError().c_str());
    QCOMPARE(database.settingKeys("percent_%"), (std::vector<std::string>{"percent_%_token"}));

    QVERIFY2(database.setSetting("under__token", "literal"), database.lastError().c_str());
    QVERIFY2(database.setSetting("underX_token", "wildcard"), database.lastError().c_str());
    QCOMPARE(database.settingKeys("under_"), (std::vector<std::string>{"under__token"}));
}

void SchemaTest::linkRootRoundTrips()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-link-root-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    LinkRoot root;
    root.name = "Writable mirror";
    root.sourcePrefix = "/gak/music";
    root.targetPrefix = "/gak/turak/music";
    root.priority = 100;
    root.readable = true;
    root.writable = true;
    QVERIFY2(database.saveLinkRoot(root), database.lastError().c_str());

    const std::vector<LinkRoot> roots = database.linkRoots();
    QCOMPARE(roots.size(), std::size_t(1));
    QCOMPARE(roots.front().name, std::string("Writable mirror"));
    QCOMPARE(roots.front().sourcePrefix, std::string("/gak/music"));
    QCOMPARE(roots.front().targetPrefix, std::string("/gak/turak/music"));
    QCOMPARE(roots.front().priority, 100);
    QVERIFY(roots.front().readable);
    QVERIFY(roots.front().writable);
    QVERIFY(roots.front().enabled);
}

void SchemaTest::sourceRootRoundTrips()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(QDir().mkpath(temp.filePath(QStringLiteral("music"))));

    Database database(uniqueConn("schema-source-root-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    ScanRoot root;
    root.name = "Local Music";
    root.path = temp.filePath(QStringLiteral("music/")).toStdString();
    root.scanEnabled = true;
    root.libraryEnabled = false;
    QVERIFY2(database.saveScanRoot(root), database.lastError().c_str());

    std::vector<ScanRoot> roots = database.scanRoots();
    QCOMPARE(roots.size(), std::size_t(1));
    QCOMPARE(roots.front().name, std::string("Local Music"));
    QCOMPARE(roots.front().path, QDir::cleanPath(temp.filePath(QStringLiteral("music"))).toStdString());
    QVERIFY(roots.front().scanEnabled);
    QVERIFY(!roots.front().libraryEnabled);

    root = roots.front();
    root.scanEnabled = false;
    root.libraryEnabled = true;
    QVERIFY2(database.saveScanRoot(root), database.lastError().c_str());
    QVERIFY2(database.setScanRootLastScanned(root.id), database.lastError().c_str());

    roots = database.scanRoots();
    QCOMPARE(roots.size(), std::size_t(1));
    QVERIFY(!roots.front().scanEnabled);
    QVERIFY(roots.front().libraryEnabled);
    QVERIFY(!roots.front().lastScannedAt.empty());

    QVERIFY2(database.removeScanRoot(roots.front().id), database.lastError().c_str());
    QVERIFY(database.scanRoots().empty());
}

void SchemaTest::sourceRootVisibilityFiltersLocalLibrary()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(QDir().mkpath(temp.filePath(QStringLiteral("music/Artist/Album"))));
    QVERIFY(QDir().mkpath(temp.filePath(QStringLiteral("other/Other/Album"))));

    Database database(uniqueConn("schema-source-filter-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    Track visible = makeTrack(temp, QStringLiteral("01.flac"), 80);
    visible.path = temp.filePath(QStringLiteral("music/Artist/Album/01.flac")).toStdString();
    visible.parentDir = temp.filePath(QStringLiteral("music/Artist/Album")).toStdString();
    Track hidden = makeTrack(temp, QStringLiteral("02.flac"), 70);
    hidden.path = temp.filePath(QStringLiteral("other/Other/Album/02.flac")).toStdString();
    hidden.parentDir = temp.filePath(QStringLiteral("other/Other/Album")).toStdString();
    hidden.albumArtistName = "Other Artist";
    hidden.artistName = "Other Artist";

    QVERIFY2(database.upsertTrack(visible), database.lastError().c_str());
    QVERIFY2(database.upsertTrack(hidden), database.lastError().c_str());
    QCOMPARE(database.albumArtists().size(), std::size_t(2));

    ScanRoot root;
    root.path = temp.filePath(QStringLiteral("music")).toStdString();
    root.libraryEnabled = true;
    QVERIFY2(database.saveScanRoot(root), database.lastError().c_str());

    std::vector<Artist> artists = database.albumArtists();
    QCOMPARE(artists.size(), std::size_t(1));
    QCOMPARE(artists.front().name, std::string("Album Artist"));
    QCOMPARE(database.tracksForArtist("Album Artist").size(), std::size_t(1));
    QVERIFY(database.tracksForArtist("Other Artist").empty());

    std::vector<ScanRoot> roots = database.scanRoots();
    roots.front().libraryEnabled = false;
    QVERIFY2(database.saveScanRoot(roots.front()), database.lastError().c_str());
    QVERIFY(database.albumArtists().empty());

    roots = database.scanRoots();
    roots.front().libraryEnabled = true;
    QVERIFY2(database.saveScanRoot(roots.front()), database.lastError().c_str());
    QCOMPARE(database.localLibraryDirectories().at(0), QDir::cleanPath(temp.filePath(QStringLiteral("music"))).toStdString());
    QCOMPARE(database.localLibraryDirectories(temp.filePath(QStringLiteral("music")).toStdString()).at(0),
             QDir::cleanPath(temp.filePath(QStringLiteral("music/Artist"))).toStdString());
}

void SchemaTest::mpdTracksRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-mpd-track-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const qint64 sourceId = database.upsertMediaSource("mpd",
                                                       "local",
                                                       "/gak/music",
                                                       "/home/example/.config/mpd/mpd.conf");
    QVERIFY2(sourceId > 0, database.lastError().c_str());

    MpdTrack track;
    track.uri = "Artist/Album/01.flac";
    track.title = "Track";
    track.artistName = "Artist";
    track.albumArtistName = "Album Artist";
    track.albumTitle = "Album";
    track.trackNumber = 1;
    track.durationMs = 123000;
    track.musicBrainz.recordingId = "recording-id";
    QVERIFY2(database.upsertMpdTrack(sourceId, track), database.lastError().c_str());
    QCOMPARE(database.mpdTrackCount(sourceId), 1);
    QCOMPARE(database.mpdSourceId(), sourceId);

    const std::vector<Artist> artists = database.mpdAlbumArtists();
    QCOMPARE(artists.size(), std::size_t(1));
    QCOMPARE(artists.front().name, std::string("Album Artist"));
    QCOMPARE(artists.front().albumCount, 1);

    const std::vector<Album> albums = database.mpdAlbumsForArtist("Album Artist", "/gak/music");
    QCOMPARE(albums.size(), std::size_t(1));
    QCOMPARE(albums.front().title, std::string("Album"));
    QCOMPARE(albums.front().representativeDir, std::string("/gak/music/Artist/Album"));

    const std::vector<Track> tracks = database.mpdTracksForArtist("Album Artist", "/gak/music");
    QCOMPARE(tracks.size(), std::size_t(1));
    QCOMPARE(tracks.front().path, std::string("/gak/music/Artist/Album/01.flac"));
    QCOMPARE(tracks.front().title, std::string("Track"));
    QCOMPARE(tracks.front().durationMs, 123000);

    track.title = "Updated Track";
    QVERIFY2(database.upsertMpdTrack(sourceId, track), database.lastError().c_str());
    QCOMPARE(database.mpdTrackCount(sourceId), 1);
    QVERIFY2(database.clearMpdTracksForSource(sourceId), database.lastError().c_str());
    QCOMPARE(database.mpdTrackCount(sourceId), 0);
}

void SchemaTest::enumeratedPlaceholdersStayIsolatedUntilScanned()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(uniqueConn("schema-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    const Track full = makeTrack(temp, QStringLiteral("01 Song.flac"), 80);
    Track placeholder;
    placeholder.path = full.path;
    placeholder.parentDir = full.parentDir;
    placeholder.filename = full.filename;
    placeholder.title = full.filename;
    placeholder.fileSize = 111;
    placeholder.fileMtime = 222;

    QVERIFY2(database.insertEnumeratedPlaceholders({placeholder}), database.lastError().c_str());

    // Visible in the directory/file view...
    const std::vector<Track> dirTracks = database.tracksForDirectory(full.parentDir);
    QCOMPARE(dirTracks.size(), std::size_t(1));
    QCOMPARE(dirTracks.front().path, full.path);
    // ...but isolated from the artist/album browse and the search index.
    QVERIFY(database.albumArtists().empty());
    QVERIFY(database.tracksForArtist("Album Artist").empty());
    QVERIFY(database.allTracksForSearch().empty());

    // A successful read of a root without tracks is a valid empty map.
    const auto emptyRoot = database.trackFingerprints(temp.filePath(QStringLiteral("elsewhere")).toStdString());
    QVERIFY(emptyRoot.has_value());
    QVERIFY(emptyRoot->empty());

    // The rescan diff must re-queue an enumerated-only placeholder.
    auto fingerprints = database.trackFingerprints();
    QVERIFY(fingerprints.has_value());
    QVERIFY(fingerprints->contains(full.path));
    QVERIFY(!fingerprints->at(full.path).metadataScanned);

    // The metadata pass upserts full tags and flips the row to scanned.
    QVERIFY2(database.upsertTrack(full), database.lastError().c_str());
    QCOMPARE(database.albumArtists().size(), std::size_t(1));
    QCOMPARE(database.tracksForArtist("Album Artist").size(), std::size_t(1));
    fingerprints = database.trackFingerprints();
    QVERIFY(fingerprints->at(full.path).metadataScanned);

    // A late placeholder for an already-scanned path must not reset it (DO NOTHING).
    QVERIFY2(database.insertEnumeratedPlaceholders({placeholder}), database.lastError().c_str());
    QCOMPARE(database.albumArtists().size(), std::size_t(1));
    fingerprints = database.trackFingerprints();
    QVERIFY(fingerprints->at(full.path).metadataScanned);

    // A failed read is reported, not mistaken for an empty root.
    QVERIFY(database.sqliteDb().exec("ALTER TABLE tracks RENAME COLUMN metadata_scanned TO metadata_scanned_fault").has_value());
    fingerprints = database.trackFingerprints();
    QVERIFY(!fingerprints.has_value());
    QVERIFY2(fingerprints.error().find("metadata_scanned") != std::string::npos, fingerprints.error().c_str());
}

void SchemaTest::trackFingerprintsRejectsLateFetchError_data()
{
    QTest::addColumn<bool>("scoped");
    QTest::newRow("all-tracks") << false;
    QTest::newRow("root-prefix") << true;
}

void SchemaTest::trackFingerprintsRejectsLateFetchError()
{
    QFETCH(bool, scoped);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(uniqueConn("fingerprint-cursor-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());
    const QString root = temp.filePath(QStringLiteral("music_%"));
    const std::string prefix = scoped ? root.toStdString() : std::string();
    const auto empty = database.trackFingerprints(prefix);
    QVERIFY(empty.has_value());
    QVERIFY(empty->empty());

    Track first = makeTrack(temp, QStringLiteral("first.wav"), 0);
    first.path = QDir(root).filePath(QString::fromStdString(first.filename)).toStdString();
    first.parentDir = root.toStdString();
    Track late = first;
    late.filename = "late.wav";
    late.path = QDir(root).filePath(QStringLiteral("late.wav")).toStdString();
    late.fileMtime = 30;
    late.fileSize = 40;
    QVERIFY2(database.upsertTrack(first), database.lastError().c_str());
    QVERIFY2(database.upsertTrack(late), database.lastError().c_str());
    const auto complete = database.trackFingerprints(prefix);
    QVERIFY(complete.has_value());
    QCOMPARE(complete->size(), std::size_t(2));
    for (const Track &track : {first, late}) {
        QVERIFY(complete->contains(track.path));
        QCOMPARE(complete->at(track.path).mtime, track.fileMtime);
        QCOMPARE(complete->at(track.path).size, track.fileSize);
        QVERIFY(complete->at(track.path).metadataScanned);
    }

    auto &connection = database.sqliteDb();
    const QString fixtureError = FingerprintCursorFixture::install(connection);
    QVERIFY2(fixtureError.isEmpty(), qPrintable(fixtureError));
    {
        auto count = connection.prepare("SELECT COUNT(*) FROM tracks");
        QVERIFY(count.has_value());
        auto row = count->step();
        QVERIFY(row.has_value() && *row);
        QCOMPARE(count->columnInt(0), 2);
    }

    std::string terminalErrorText;
    {
        auto query = connection.prepare(scoped
            ? "SELECT path, file_mtime, file_size, metadata_scanned FROM tracks WHERE path = ? OR path LIKE ? ESCAPE '\\'"
            : "SELECT path, file_mtime, file_size, metadata_scanned FROM tracks");
        QVERIFY(query.has_value());
        if (scoped) {
            SqlUtil::bindText(*query, 1, root);
            SqlUtil::bindText(*query, 2, SqlUtil::likeEscaped(root.toStdString()) + "/%");
        }
        auto row1 = query->step();
        QVERIFY(row1.has_value() && *row1);
        QCOMPARE(SqlUtil::columnString(*query, 0), first.path);
        QCOMPARE(query->columnInt64(1), first.fileMtime);
        auto row2 = query->step();
        QVERIFY(!row2.has_value());
        QCOMPARE(query->lastErrorCode(), 1);
        terminalErrorText = row2.error();
        QVERIFY2(terminalErrorText.find("integer overflow") != std::string::npos, terminalErrorText.c_str());
    }

    // Scope filters exclude the faulty row before its expression is evaluated.
    const auto emptyRoot = database.trackFingerprints(temp.filePath(QStringLiteral("elsewhere")).toStdString());
    QVERIFY(emptyRoot.has_value());
    QVERIFY(emptyRoot->empty());
    const auto firstOnly = database.trackFingerprints(first.path);
    QVERIFY(firstOnly.has_value());
    QCOMPARE(firstOnly->size(), std::size_t(1));
    QCOMPARE(firstOnly->at(first.path).mtime, first.fileMtime);

    const auto failed = database.trackFingerprints(prefix);
    QVERIFY2(!failed.has_value(), "A terminal fetch error must not return a partial fingerprint map");
    QCOMPARE(failed.error(), terminalErrorText);

    QVERIFY(connection.exec("DROP VIEW temp.tracks").has_value());
    const auto recovered = database.trackFingerprints(prefix);
    QVERIFY(recovered.has_value());
    QCOMPARE(recovered->size(), complete->size());
    QCOMPARE(recovered->at(late.path).mtime, late.fileMtime);
}

void SchemaTest::guessedPlaceholdersFollowVisibilitySetting()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(uniqueConn("schema-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    // A path-guessed placeholder: enumerated-only (metadata_scanned=0) but carrying
    // a guessed album_artist_name.
    Track guessed;
    guessed.path = temp.filePath(QStringLiteral("Guessed Artist/Guessed Album/01 Song.flac")).toStdString();
    guessed.parentDir = temp.filePath(QStringLiteral("Guessed Artist/Guessed Album")).toStdString();
    guessed.filename = "01 Song.flac";
    guessed.title = "Song";
    guessed.artistName = "Guessed Artist";
    guessed.albumArtistName = "Guessed Artist";
    guessed.albumTitle = "Guessed Album";
    guessed.trackNumber = 1;
    guessed.fileSize = 1;
    guessed.fileMtime = 1;
    QVERIFY2(database.insertEnumeratedPlaceholders({guessed}), database.lastError().c_str());

    // A blank placeholder (no guessed artist) must never appear in the browse.
    Track blank;
    blank.path = temp.filePath(QStringLiteral("loose/track.flac")).toStdString();
    blank.parentDir = temp.filePath(QStringLiteral("loose")).toStdString();
    blank.filename = "track.flac";
    blank.title = "track";
    blank.fileSize = 1;
    blank.fileMtime = 1;
    QVERIFY2(database.insertEnumeratedPlaceholders({blank}), database.lastError().c_str());

    // Setting off (default): guessed rows are hidden from the artist/album browse.
    QVERIFY(database.albumArtists().empty());

    // Setting on: the guessed row shows (the blank one still does not).
    database.setGuessedPlaceholdersVisible(true);
    const std::vector<Artist> artists = database.albumArtists();
    QCOMPARE(artists.size(), std::size_t(1));
    QCOMPARE(artists.front().name, std::string("Guessed Artist"));
    QCOMPARE(database.tracksForArtist("Guessed Artist").size(), std::size_t(1));

    // Back off: hidden again.
    database.setGuessedPlaceholdersVisible(false);
    QVERIFY(database.albumArtists().empty());
}

void SchemaTest::searchRevisionTracksRelevantFields()
{
    QTemporaryDir temp;
    Database db(QUuid::createUuid().toString().toStdString());
    QVERIFY(db.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()));
    auto track = makeTrack(temp, QStringLiteral("one.flac"), 80);
    QVERIFY(db.upsertTrack(track));
    auto previous = db.searchContentState().revision;
    QVERIFY(previous > 0);
    QVERIFY(db.setSetting("playback.volume", "0.5"));
    QVERIFY(db.upsertTrack(track));
    QCOMPARE(db.searchContentState().revision, previous);
    track.title = "Changed without changing mtime";
    QVERIFY(db.upsertTrack(track));
    QVERIFY(db.searchContentState().revision > previous);
    previous = db.searchContentState().revision;
    QVERIFY(db.setUserTrackRating(track.path, 30));
    QVERIFY(db.setPendingTrackRatingWrite(track.path, 30, "pending"));
    QVERIFY(db.searchContentState().revision > previous);
    previous = db.searchContentState().revision;
    QVERIFY(db.setPendingTrackRatingWrite(track.path, 30, "pending", "bookkeeping"));
    QCOMPARE(db.searchContentState().revision, previous);
    ScanRoot root;
    root.path = temp.path().toStdString();
    QVERIFY(db.saveScanRoot(root));
    root = db.scanRoots().front();
    previous = db.searchContentState().revision;
    root.name = "Renamed";
    root.scanEnabled = !root.scanEnabled;
    QVERIFY(db.saveScanRoot(root));
    QCOMPARE(db.searchContentState().revision, previous);
    root.libraryEnabled = !root.libraryEnabled;
    QVERIFY(db.saveScanRoot(root));
    QVERIFY(db.searchContentState().revision > previous);
}

void SchemaTest::searchRevisionSnapshotsAndRollback()
{
    QTemporaryDir temp;
    const std::string path = temp.filePath(QStringLiteral("library.sqlite")).toStdString();
    Database writer(QUuid::createUuid().toString().toStdString()), reader(QUuid::createUuid().toString().toStdString());
    QVERIFY(writer.open(path));
    auto track = makeTrack(temp, QStringLiteral("one.flac"), 80);
    track.title = "Original";
    QVERIFY(writer.upsertTrack(track));
    const auto source = writer.upsertMediaSource("mpd", "fixture", {}, {});
    MpdTrack mpd;
    mpd.uri = "remote.flac";
    mpd.title = "Remote original";
    QVERIFY(writer.upsertMpdTrack(source, mpd));
    QVERIFY(reader.open(path));
    QVERIFY(reader.beginTransaction());
    const auto original = Search::IndexCache::currentSignature(reader);
    QVERIFY(writer.beginTransaction());
    track.title = "Changed";
    QVERIFY(writer.upsertTrack(track));
    QVERIFY(writer.rollbackTransaction());
    QVERIFY(Search::IndexCache::currentSignature(writer) == original);
    QVERIFY(writer.beginTransaction());
    QVERIFY(writer.upsertTrack(track));
    mpd.title = "Remote changed";
    QVERIFY(writer.upsertMpdTrack(source, mpd));
    QVERIFY(writer.commitTransaction());
    QVERIFY(Search::IndexCache::currentSignature(reader) == original);
    auto cursor = reader.beginTrackSearchStream();
    std::vector<Search::SearchRecord> batch;
    std::vector<std::string> titles;
    while (cursor->nextBatch(1, batch)) for (const auto &record : batch) titles.push_back(record.title);
    QVERIFY(cursor->lastError().empty());
    QCOMPARE(titles, (std::vector<std::string>{"Original", "Remote original"}));
    cursor.reset();
    QVERIFY(reader.rollbackTransaction());
    QVERIFY(Search::IndexCache::currentSignature(reader) != original);
    QCOMPARE(reader.mpdTrackCount(source), 1);
}

void SchemaTest::missingSearchTriggerInvalidatesIdentity()
{
    QTemporaryDir temp;
    const std::string path = temp.filePath(QStringLiteral("library.sqlite")).toStdString();
    const std::string connection = QUuid::createUuid().toString().toStdString();
    Database db(connection);
    QVERIFY(db.open(path));
    const auto identity = db.searchContentState().databaseId;
    QVERIFY(db.sqliteDb().exec("DROP TRIGGER search_revision_tracks_update").has_value());
    Database reopened(QUuid::createUuid().toString().toStdString());
    QVERIFY(reopened.open(path));
    QVERIFY(reopened.searchContentState().databaseId != identity);
}

void SchemaTest::searchCacheRoundTrips()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(uniqueConn("schema-cache-rt-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    track.title = "三線の花";
    track.titleSort = "Sanshin no Hana";
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());

    const std::vector<Search::SearchRecord> records = database.allTracksForSearch();
    QCOMPARE(records.size(), std::size_t(1));
    const Search::CacheSignature sig = Search::IndexCache::currentSignature(database);

    const std::string path = temp.filePath(QStringLiteral("idx.cache")).toStdString();
    QVERIFY(Search::IndexCache::write(path, sig, records));

    const Search::IndexCache::Loaded loaded = Search::IndexCache::read(path);
    QVERIFY(loaded.ok);
    QVERIFY(loaded.signature == sig);
    QCOMPARE(loaded.records.size(), std::size_t(1));
    // Folded norms survive the round-trip (so the romaji match still works).
    QCOMPARE(loaded.records.front().path, records.front().path);
    QCOMPARE(loaded.records.front().title, records.front().title);
    QCOMPARE(loaded.records.front().normTitle, records.front().normTitle);
    QVERIFY(loaded.records.front().normTitle.find("sanshin") != std::string::npos);
}

void SchemaTest::searchCacheSignatureDetectsChange()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(uniqueConn("schema-cache-sig-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("01.flac"), 80)), database.lastError().c_str());
    const Search::CacheSignature before = Search::IndexCache::currentSignature(database);

    // Adding a track must change the signature (count moves), so a stale cache
    // is detected and rebuilt.
    QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("02.flac"), 60)), database.lastError().c_str());
    const Search::CacheSignature after = Search::IndexCache::currentSignature(database);
    QVERIFY(!(before == after));

    // A read whose stored signature no longer matches the current one is stale.
    const std::string path = temp.filePath(QStringLiteral("idx.cache")).toStdString();
    QVERIFY(Search::IndexCache::write(path, before, database.allTracksForSearch()));
    const Search::IndexCache::Loaded loaded = Search::IndexCache::read(path);
    QVERIFY(loaded.ok);
    QVERIFY(!(loaded.signature == after)); // detected as stale vs current
}

void SchemaTest::trackGenresPopulatedOnUpsert()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-genre-upsert-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{
            "Dream Pop; Shoegaze",
            "dream pop",
            "Rock/Post-Rock",
        });
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());

    std::vector<std::string> genres = database.genresForTrack(track.path);
    QCOMPARE(genres.size(), std::size_t(4));
    auto hasGenre = [&](const char *g) {
        return std::find(genres.begin(), genres.end(), g) != genres.end();
    };
    // "Dream Pop" (first-seen casing) wins over the later lowercase duplicate.
    QVERIFY(hasGenre("Dream Pop"));
    QVERIFY(!hasGenre("dream pop"));
    QVERIFY(hasGenre("Shoegaze"));
    QVERIFY(hasGenre("Rock"));
    QVERIFY(hasGenre("Post-Rock"));

    // Re-upserting the same path with a different GENRE tag must replace, not
    // merge with, the previous genre set (delete-then-insert).
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    genres = database.genresForTrack(track.path);
    QCOMPARE(genres, (std::vector<std::string>{"Ambient"}));
}

void SchemaTest::trackGenresBackfillOnceFromBlobs()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dbPath = temp.filePath(QStringLiteral("library.sqlite"));
    const std::string connectionName = uniqueConn("schema-genre-backfill-");

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath.toStdString()), database.lastError().c_str());
        QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
        QCOMPARE(database.genresForTrack(track.path), (std::vector<std::string>{"Ambient"}));
    }

    // Simulate a pre-migration-10 database: wipe the genre rows and the
    // version-10 marker, then reopen. The backfill guard should fire once
    // and repopulate track_genres from the blob already stored in the DB.
    {
        auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(raw.has_value());
        QVERIFY(raw->exec("DELETE FROM track_genres").has_value());
        QVERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 10").has_value());
    }

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath.toStdString()), database.lastError().c_str());
        QCOMPARE(database.genresForTrack(track.path), (std::vector<std::string>{"Ambient"}));
    }

    // Now delete only the track_genres rows but leave the version-10 marker in
    // place: the guard must hold, so reopening must not repopulate.
    {
        auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(raw.has_value());
        QVERIFY(raw->exec("DELETE FROM track_genres").has_value());
    }

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath.toStdString()), database.lastError().c_str());
        QVERIFY(database.genresForTrack(track.path).empty());
    }
}

void SchemaTest::trackGenresCascadeOnTrackDelete()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(uniqueConn("schema-genre-cascade-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    QVERIFY2(database.upsertTrack(track), database.lastError().c_str());
    QCOMPARE(database.genresForTrack(track.path), (std::vector<std::string>{"Ambient"}));

    {
        auto deleteTrack = database.sqliteDb().prepare("DELETE FROM tracks WHERE path = ?");
        QVERIFY(deleteTrack.has_value());
        deleteTrack->bind(1, track.path);
        QVERIFY(deleteTrack->exec().has_value());
    }

    QVERIFY(database.genresForTrack(track.path).empty());

    {
        auto countQuery = database.sqliteDb().prepare("SELECT COUNT(*) FROM track_genres");
        QVERIFY(countQuery.has_value());
        auto row = countQuery->step();
        QVERIFY(row.has_value() && *row);
        QCOMPARE(countQuery->columnInt(0), 0);
    }
}

void SchemaTest::genreAliasesRoundTripAndMigrationIsIdempotent()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(uniqueConn("schema-genre-alias-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    std::unordered_map<std::string, std::string> aliases = database.genreAliases();
    QCOMPARE(aliases.at("clássica"), std::string("classical"));
    QCOMPARE(aliases.at("classique"), std::string("classical"));

    QVERIFY2(database.setGenreAlias("  Électro  ", " Electronic "), database.lastError().c_str());
    aliases = database.genreAliases();
    QCOMPARE(aliases.at("électro"), std::string("electronic"));

    QVERIFY2(database.removeGenreAlias("Électro"), database.lastError().c_str());
    aliases = database.genreAliases();
    QVERIFY(!aliases.contains("électro"));

    QVERIFY2(database.migrate(), database.lastError().c_str());
    aliases = database.genreAliases();
    QCOMPARE(aliases.at("clássica"), std::string("classical"));
    QCOMPARE(aliases.at("classique"), std::string("classical"));
}

void SchemaTest::genreTagsSplitsAndFolds()
{
    MetadataBlob::FullMetadata meta;
    meta.tags.emplace("GENRE", std::vector<std::string>{
        "Dream Pop; Shoegaze",
        "dream pop",
        "Rock/Post-Rock,Ambient",
        std::string("Noise\0Drone", 11),
        "   ",
    });

    const std::vector<std::string> genres = GenreTags::fromMetadata(meta);
    // 7 unique genres: the lowercase "dream pop" duplicate and the
    // all-whitespace value are both dropped.
    QCOMPARE(genres.size(), std::size_t{7});
    auto has = [&](const char *name) {
        return std::find(genres.begin(), genres.end(), name) != genres.end();
    };
    QVERIFY(has("Dream Pop"));
    QVERIFY(has("Shoegaze"));
    QVERIFY(has("Rock"));
    QVERIFY(has("Post-Rock"));
    QVERIFY(has("Ambient"));
    QVERIFY(has("Noise"));
    QVERIFY(has("Drone"));

    QCOMPARE(QString::fromStdString(GenreTags::folded("  Dream   Pop ")), QStringLiteral("dream pop"));
    QVERIFY(GenreTags::folded("   ").empty());

    QVERIFY(GenreTags::fromMetadata(MetadataBlob::FullMetadata{}).empty());
}

void SchemaTest::contentGroupPinsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(uniqueConn("schema-content-group-pins-test-"));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite")).toStdString()), database.lastError().c_str());

    QCOMPARE(database.contentGroupPin(42), std::string());
    QVERIFY(database.contentGroupPins().empty());
    QVERIFY2(database.setContentGroupPin(42, "/music/best.flac"), database.lastError().c_str());
    QCOMPARE(database.contentGroupPin(42), std::string("/music/best.flac"));
    QCOMPARE(database.contentGroupPins().at(42), std::string("/music/best.flac"));
    QVERIFY2(database.setContentGroupPin(42, "/music/pinned.dsf"), database.lastError().c_str());
    QCOMPARE(database.contentGroupPin(42), std::string("/music/pinned.dsf"));
    QVERIFY2(database.removeContentGroupPin(42), database.lastError().c_str());
    QCOMPARE(database.contentGroupPin(42), std::string());
}

QTEST_MAIN(SchemaTest)
#include "test_schema.moc"
