#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/Schema.h"
#include "db/SqlUtilQt.h"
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
    track.path = temp.filePath(QStringLiteral("Artist/Album/%1").arg(filename));
    track.parentDir = temp.filePath(QStringLiteral("Artist/Album"));
    track.filename = filename;
    track.title = filename;
    track.artistName = QStringLiteral("Artist");
    track.albumArtistName = QStringLiteral("Album Artist");
    track.albumTitle = QStringLiteral("Album");
    track.trackNumber = filename.left(2).toInt();
    track.rating0To100 = rating;
    track.ratingSource = Rating::Source::VorbisRating;
    track.fileSize = 10;
    track.fileMtime = 20;
    return track;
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
    const QString connection = QUuid::createUuid().toString();
    Database db(connection);
    QVERIFY(!db.open(path));
    auto check = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
    QVERIFY(check.has_value());
    auto tables = check->prepare("SELECT name FROM sqlite_master WHERE type='table'");
    QVERIFY(tables.has_value());
    auto row = tables->step();
    QVERIFY(row.has_value() && *row);
    QCOMPARE(SqlUtil::columnString(*tables, 0), QStringLiteral("artists"));
    row = tables->step();
    QVERIFY(row.has_value() && !*row);
    auto marker = check->prepare("SELECT marker FROM artists WHERE id=42");
    QVERIFY(marker.has_value());
    row = marker->step();
    QVERIFY(row.has_value() && *row);
    QCOMPARE(SqlUtil::columnString(*marker, 0), QStringLiteral("preserve"));
}

void SchemaTest::migratesFreshDatabase()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString connectionName = QStringLiteral("schema-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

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

    const QString connectionName = QStringLiteral("schema-cache-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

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

    Database database(QStringLiteral("schema-track-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    track.title = QStringLiteral("Track");

    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
    const QVector<Artist> artists = database.albumArtists();
    QCOMPARE(artists.size(), 1);
    QCOMPARE(artists.first().name, QStringLiteral("Album Artist"));
    QCOMPARE(artists.first().albumCount, 1);

    const QVector<Track> tracks = database.tracksForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().rating0To100, 80);
    QCOMPARE(tracks.first().effectiveRating0To100, 80);
}

void SchemaTest::repeatedScanSessionsReuseArtistsAndAlbums()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    const QString connectionName = QStringLiteral("schema-rescan-idempotence-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const QVector<Track> tracks = {
        makeTrack(temp, QStringLiteral("01.flac"), 80),
        makeTrack(temp, QStringLiteral("02.flac"), 60),
    };
    database.beginScanSession();
    for (const Track &track : tracks) {
        QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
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
        QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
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
    const QString connectionName = QStringLiteral("schema-dedup-migration-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath), qPrintable(database.lastError()));
        QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("01.flac"), 80)), qPrintable(database.lastError()));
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
        QVERIFY2(database.open(dbPath), qPrintable(database.lastError()));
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
        QVERIFY2(database.open(dbPath), qPrintable(database.lastError()));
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
    const QString connectionName = QStringLiteral("schema-date-zero-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath), qPrintable(database.lastError()));

        Track dated = makeTrack(temp, QStringLiteral("01.flac"), 80);
        dated.date = QStringLiteral("2001");
        QVERIFY2(database.upsertTrack(dated), qPrintable(database.lastError()));

        Track legacyZero = makeTrack(temp, QStringLiteral("02.flac"), 80);
        legacyZero.date = QStringLiteral("0");
        QVERIFY2(database.upsertTrack(legacyZero), qPrintable(database.lastError()));
    }

    {
        auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(raw.has_value());
        QVERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 18").has_value());
    }

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath), qPrintable(database.lastError()));
        auto query = database.sqliteDb().prepare("SELECT date FROM tracks WHERE filename = '02.flac'");
        QVERIFY(query.has_value());
        auto row = query->step();
        QVERIFY(row.has_value() && *row);
        QVERIFY(query->columnIsNull(0));

        const QVector<Album> albums = database.albumsForArtist(QStringLiteral("Album Artist"));
        QCOMPARE(albums.size(), 1);
        QCOMPARE(albums.constFirst().date, QStringLiteral("2001"));

        Track unknownDate = makeTrack(temp, QStringLiteral("03.flac"), 80);
        QVERIFY2(database.upsertTrack(unknownDate), qPrintable(database.lastError()));
        QCOMPARE(database.albumsForArtist(QStringLiteral("Album Artist")).constFirst().date, QStringLiteral("2001"));
    }
}

void SchemaTest::sortTagsFoldIntoSearchIndex()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-sort-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    track.title = QString::fromUtf8("花");
    track.artistName = QString::fromUtf8("宇多田ヒカル");
    track.artistSort = QStringLiteral("Utada, Hikaru");
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));

    const QVector<Search::SearchRecord> recs = database.allTracksForSearch();
    QCOMPARE(recs.size(), 1);
    // The artist's romaji sort name is folded into the artist field, so "utada"
    // matches the original-script name; the kanji title romanizes via the dict.
    QVERIFY(recs.first().normArtist.contains(QStringLiteral("utada")));
    QVERIFY(recs.first().normTitle.contains(QStringLiteral("hana")));
}

void SchemaTest::scannedRatingOverridesUserRating()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-user-track-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
    QVERIFY2(database.setUserTrackRating(track.path, 30), qPrintable(database.lastError()));

    QVector<Track> tracks = database.tracksForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().rating0To100, 80);
    QCOMPARE(tracks.first().effectiveRating0To100, 80);
    QVERIFY(tracks.first().hasUserRating);

    QVERIFY2(database.clearUserTrackRating(track.path), qPrintable(database.lastError()));
    tracks = database.tracksForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(tracks.first().effectiveRating0To100, 80);
    QVERIFY(!tracks.first().hasUserRating);
}

void SchemaTest::pendingUserRatingOverridesScannedRating()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-pending-user-track-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
    QVERIFY2(database.setUserTrackRating(track.path, 30), qPrintable(database.lastError()));
    QVERIFY2(database.setPendingTrackRatingWrite(track.path, 30, QStringLiteral("pending")), qPrintable(database.lastError()));

    QVector<Track> tracks = database.tracksForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().rating0To100, 80);
    QCOMPARE(tracks.first().effectiveRating0To100, 30);

    QVERIFY2(database.clearPendingTrackRatingWrite(track.path), qPrintable(database.lastError()));
    tracks = database.tracksForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(tracks.first().effectiveRating0To100, 80);
}

void SchemaTest::trackFlagsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-track-flags-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const QString pathA = temp.filePath(QStringLiteral("Artist/Album/01.flac"));
    const QString pathB = temp.filePath(QStringLiteral("Artist/Album/02.flac"));
    QVERIFY(!database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    QVERIFY(!database.trackFlag(pathA, Database::TrackFlag::NoLearn));

    QVERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NeverRadio, true), qPrintable(database.lastError()));
    QVERIFY(database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    QVERIFY(!database.trackFlag(pathA, Database::TrackFlag::NoLearn));
    QCOMPARE(database.flaggedPaths(Database::TrackFlag::NeverRadio), QSet<QString>({pathA}));
    QVERIFY(database.flaggedPaths(Database::TrackFlag::NoLearn).isEmpty());

    QVERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NoLearn, true), qPrintable(database.lastError()));
    QVERIFY2(database.setTrackFlag(pathB, Database::TrackFlag::NoLearn, true), qPrintable(database.lastError()));
    QVERIFY(database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    QCOMPARE(database.flaggedPaths(Database::TrackFlag::NoLearn), QSet<QString>({pathA, pathB}));

    QVERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NeverRadio, false), qPrintable(database.lastError()));
    QVERIFY(!database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    QVERIFY(database.trackFlag(pathA, Database::TrackFlag::NoLearn));
    QVERIFY(database.flaggedPaths(Database::TrackFlag::NeverRadio).isEmpty());
}

void SchemaTest::searchTracksLikeUsesPendingRatingOverlay()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-search-pending-rating-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    track.title = QStringLiteral("Searchable Song");
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
    QVERIFY2(database.setUserTrackRating(track.path, 30), qPrintable(database.lastError()));
    QVERIFY2(database.setPendingTrackRatingWrite(track.path, 30, QStringLiteral("failed")), qPrintable(database.lastError()));

    QVector<Track> tracks = database.searchTracksLike(QStringLiteral("Searchable"), 10);
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().rating0To100, 80);
    QCOMPARE(tracks.first().effectiveRating0To100, 30);

    QVERIFY2(database.clearPendingTrackRatingWrite(track.path), qPrintable(database.lastError()));
    tracks = database.searchTracksLike(QStringLiteral("Searchable"), 10);
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().effectiveRating0To100, 80);
}

void SchemaTest::pendingRatingWritesRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-pending-rating-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const Track track = makeTrack(temp, QStringLiteral("01.flac"), Rating::unset);
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
    QVERIFY2(database.setPendingTrackRatingWrite(track.path, 70, QStringLiteral("pending")), qPrintable(database.lastError()));

    QVector<Track> tracks = database.tracksWithPendingRatingWrites();
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().path, track.path);
    QCOMPARE(tracks.first().effectiveRating0To100, 70);

    QVERIFY(database.setUserTrackRating(track.path, 90));
    QVERIFY(database.setPendingTrackRatingWrite(track.path, 90, QStringLiteral("pending")));
    QVERIFY(database.clearPendingTrackRatingWrite(track.path, 70));
    QVERIFY(database.recordRatingWriteFailure(track.path, 70, QStringLiteral("failed"), QStringLiteral("old attempt")));
    QCOMPARE(database.tracksWithPendingRatingWrites().first().effectiveRating0To100, 90);
    QVERIFY(database.clearUserTrackRating(track.path));
    QVERIFY(database.clearPendingTrackRatingWrite(track.path));
    QVERIFY(database.recordRatingWriteFailure(track.path, 90, QStringLiteral("failed"), QStringLiteral("canceled attempt")));
    QVERIFY(database.tracksWithPendingRatingWrites().isEmpty());

    QVERIFY2(database.clearPendingTrackRatingWrite(track.path), qPrintable(database.lastError()));
    tracks = database.tracksWithPendingRatingWrites();
    QCOMPARE(tracks.size(), 0);
}

void SchemaTest::searchIndexRatingMatchesTrackRatingMatrix()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-search-rating-matrix-%1")
                          .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const QStringList statuses = {
        QString(),
        QStringLiteral("pending"),
        QStringLiteral("failed"),
        QStringLiteral("blocked_no_writable_path"),
        QStringLiteral("synced"),
    };
    int trackNumber = 0;
    for (const QString &status : statuses) {
        for (int ratingShape = 0; ratingShape < 3; ++ratingShape) {
            const bool hasScanned = ratingShape != 1;
            const bool hasUser = ratingShape != 0;
            Track track = makeTrack(temp,
                                    QStringLiteral("%1.flac").arg(++trackNumber, 2, 10, QLatin1Char('0')),
                                    hasScanned ? 80 : Rating::unset);
            QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
            if (hasUser) {
                QVERIFY2(database.setUserTrackRating(track.path, 30), qPrintable(database.lastError()));
            }
            if (!status.isEmpty()) {
                QVERIFY2(database.setPendingTrackRatingWrite(track.path, 30, status), qPrintable(database.lastError()));
            }
        }
    }

    const QVector<Search::SearchRecord> records = database.allTracksForSearch();
    QCOMPARE(records.size(), statuses.size() * 3);
    for (const Search::SearchRecord &record : records) {
        QCOMPARE(record.rating0To100, database.trackForPath(record.path).effectiveRating0To100);
    }
}

void SchemaTest::tracksWithUserRatingsRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-user-ratings-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    Track track = makeTrack(temp, QStringLiteral("01.flac"), Rating::unset);
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
    QVERIFY2(database.setUserTrackRating(track.path, 60), qPrintable(database.lastError()));

    QVector<Track> tracks = database.tracksWithUserRatings();
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().path, track.path);
    QCOMPARE(tracks.first().effectiveRating0To100, 60);

    QVERIFY2(database.updateScannedTrackRating(track.path, 90, Rating::Source::MusicBeeCompatible, 100, 200), qPrintable(database.lastError()));
    tracks = database.tracksWithUserRatings();
    QCOMPARE(tracks.first().rating0To100, 90);
    QCOMPARE(tracks.first().effectiveRating0To100, 90);
}

void SchemaTest::missingTrackCleanupReturnsPaths()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-missing-cleanup-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const Track missing = makeTrack(temp, QStringLiteral("01.flac"), 80);
    const Track kept = makeTrack(temp, QStringLiteral("02.flac"), 60);
    QVERIFY2(database.upsertTrack(missing), qPrintable(database.lastError()));
    QVERIFY2(database.upsertTrack(kept), qPrintable(database.lastError()));

    QCOMPARE(database.markTracksMissing({missing.path}), 1);
    QCOMPARE(database.missingTrackPaths(), QStringList{missing.path});
    QCOMPARE(database.missingTrackCount(), 1);
    QVERIFY(database.trackForPath(missing.path).missing);

    QCOMPARE(database.removeMissingTracks(), 1);
    QVERIFY(database.missingTrackPaths().isEmpty());
    QVERIFY(database.trackForPath(missing.path).path.isEmpty());
    QCOMPARE(database.trackForPath(kept.path).path, kept.path);
}

void SchemaTest::userAlbumRatingOverridesAverageRating()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-user-album-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("01.flac"), 80)), qPrintable(database.lastError()));
    QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("02.flac"), 40)), qPrintable(database.lastError()));

    QVector<Album> albums = database.albumsForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(albums.size(), 1);
    QCOMPARE(albums.first().effectiveRating0To100, 60);

    QVERIFY2(database.setUserAlbumRating(QStringLiteral("Album Artist"), QStringLiteral("Album"), 90), qPrintable(database.lastError()));
    albums = database.albumsForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(albums.first().effectiveRating0To100, 90);
    QVERIFY(albums.first().hasUserRating);
}

void SchemaTest::pendingTrackRatingAffectsAlbumAverage()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-pending-album-average-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const Track first = makeTrack(temp, QStringLiteral("01.flac"), 80);
    const Track second = makeTrack(temp, QStringLiteral("02.flac"), 40);
    QVERIFY2(database.upsertTrack(first), qPrintable(database.lastError()));
    QVERIFY2(database.upsertTrack(second), qPrintable(database.lastError()));
    QVERIFY2(database.setUserTrackRating(first.path, 20), qPrintable(database.lastError()));
    QVERIFY2(database.setPendingTrackRatingWrite(first.path, 20, QStringLiteral("pending")), qPrintable(database.lastError()));

    QVector<Album> albums = database.albumsForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(albums.size(), 1);
    QCOMPARE(albums.first().effectiveRating0To100, 30);

    QVERIFY2(database.clearPendingTrackRatingWrite(first.path), qPrintable(database.lastError()));
    albums = database.albumsForArtist(QStringLiteral("Album Artist"));
    QCOMPARE(albums.first().effectiveRating0To100, 60);
}

void SchemaTest::appSettingRoundTrips()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-setting-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));
    QCOMPARE(database.setting(QStringLiteral("missing"), QStringLiteral("fallback")), QStringLiteral("fallback"));
    QVERIFY2(database.setSetting(QStringLiteral("trackTable.view"), QStringLiteral("{\"rowHeight\":24}")), qPrintable(database.lastError()));
    QCOMPARE(database.setting(QStringLiteral("trackTable.view")), QStringLiteral("{\"rowHeight\":24}"));
}

void SchemaTest::settingKeysUseLiteralPrefixes()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-setting-keys-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    QVERIFY2(database.setSetting(QStringLiteral("scrobble.destination.a.token"), QStringLiteral("a")),
             qPrintable(database.lastError()));
    QVERIFY2(database.setSetting(QStringLiteral("scrobble.destination.b.token"), QStringLiteral("b")),
             qPrintable(database.lastError()));
    QVERIFY2(database.setSetting(QStringLiteral("scrobble.destinations"), QStringLiteral("document")),
             qPrintable(database.lastError()));
    QVERIFY2(database.setSetting(QStringLiteral("scrobble.destination_x.token"), QStringLiteral("underscore")),
             qPrintable(database.lastError()));

    QCOMPARE(database.settingKeys(QStringLiteral("scrobble.destination.")),
             QStringList({QStringLiteral("scrobble.destination.a.token"),
                          QStringLiteral("scrobble.destination.b.token")}));

    QVERIFY2(database.setSetting(QStringLiteral("percent_%_token"), QStringLiteral("literal")),
             qPrintable(database.lastError()));
    QVERIFY2(database.setSetting(QStringLiteral("percent_X_token"), QStringLiteral("wildcard")),
             qPrintable(database.lastError()));
    QCOMPARE(database.settingKeys(QStringLiteral("percent_%")), QStringList{QStringLiteral("percent_%_token")});

    QVERIFY2(database.setSetting(QStringLiteral("under__token"), QStringLiteral("literal")),
             qPrintable(database.lastError()));
    QVERIFY2(database.setSetting(QStringLiteral("underX_token"), QStringLiteral("wildcard")),
             qPrintable(database.lastError()));
    QCOMPARE(database.settingKeys(QStringLiteral("under_")), QStringList{QStringLiteral("under__token")});
}

void SchemaTest::linkRootRoundTrips()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-link-root-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    LinkRoot root;
    root.name = "Writable mirror";
    root.sourcePrefix = "/gak/music";
    root.targetPrefix = "/gak/turak/music";
    root.priority = 100;
    root.readable = true;
    root.writable = true;
    QVERIFY2(database.saveLinkRoot(root), qPrintable(database.lastError()));

    const QVector<LinkRoot> roots = database.linkRoots();
    QCOMPARE(roots.size(), 1);
    QCOMPARE(QString::fromStdString(roots.first().name), QStringLiteral("Writable mirror"));
    QCOMPARE(QString::fromStdString(roots.first().sourcePrefix), QStringLiteral("/gak/music"));
    QCOMPARE(QString::fromStdString(roots.first().targetPrefix), QStringLiteral("/gak/turak/music"));
    QCOMPARE(roots.first().priority, 100);
    QVERIFY(roots.first().readable);
    QVERIFY(roots.first().writable);
    QVERIFY(roots.first().enabled);
}

void SchemaTest::sourceRootRoundTrips()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(QDir().mkpath(temp.filePath(QStringLiteral("music"))));

    Database database(QStringLiteral("schema-source-root-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    ScanRoot root;
    root.name = QStringLiteral("Local Music");
    root.path = temp.filePath(QStringLiteral("music/"));
    root.scanEnabled = true;
    root.libraryEnabled = false;
    QVERIFY2(database.saveScanRoot(root), qPrintable(database.lastError()));

    QVector<ScanRoot> roots = database.scanRoots();
    QCOMPARE(roots.size(), 1);
    QCOMPARE(roots.first().name, QStringLiteral("Local Music"));
    QCOMPARE(roots.first().path, QDir::cleanPath(temp.filePath(QStringLiteral("music"))));
    QVERIFY(roots.first().scanEnabled);
    QVERIFY(!roots.first().libraryEnabled);

    root = roots.first();
    root.scanEnabled = false;
    root.libraryEnabled = true;
    QVERIFY2(database.saveScanRoot(root), qPrintable(database.lastError()));
    QVERIFY2(database.setScanRootLastScanned(root.id), qPrintable(database.lastError()));

    roots = database.scanRoots();
    QCOMPARE(roots.size(), 1);
    QVERIFY(!roots.first().scanEnabled);
    QVERIFY(roots.first().libraryEnabled);
    QVERIFY(!roots.first().lastScannedAt.isEmpty());

    QVERIFY2(database.removeScanRoot(roots.first().id), qPrintable(database.lastError()));
    QVERIFY(database.scanRoots().isEmpty());
}

void SchemaTest::sourceRootVisibilityFiltersLocalLibrary()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(QDir().mkpath(temp.filePath(QStringLiteral("music/Artist/Album"))));
    QVERIFY(QDir().mkpath(temp.filePath(QStringLiteral("other/Other/Album"))));

    Database database(QStringLiteral("schema-source-filter-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    Track visible = makeTrack(temp, QStringLiteral("01.flac"), 80);
    visible.path = temp.filePath(QStringLiteral("music/Artist/Album/01.flac"));
    visible.parentDir = temp.filePath(QStringLiteral("music/Artist/Album"));
    Track hidden = makeTrack(temp, QStringLiteral("02.flac"), 70);
    hidden.path = temp.filePath(QStringLiteral("other/Other/Album/02.flac"));
    hidden.parentDir = temp.filePath(QStringLiteral("other/Other/Album"));
    hidden.albumArtistName = QStringLiteral("Other Artist");
    hidden.artistName = QStringLiteral("Other Artist");

    QVERIFY2(database.upsertTrack(visible), qPrintable(database.lastError()));
    QVERIFY2(database.upsertTrack(hidden), qPrintable(database.lastError()));
    QCOMPARE(database.albumArtists().size(), 2);

    ScanRoot root;
    root.path = temp.filePath(QStringLiteral("music"));
    root.libraryEnabled = true;
    QVERIFY2(database.saveScanRoot(root), qPrintable(database.lastError()));

    QVector<Artist> artists = database.albumArtists();
    QCOMPARE(artists.size(), 1);
    QCOMPARE(artists.first().name, QStringLiteral("Album Artist"));
    QCOMPARE(database.tracksForArtist(QStringLiteral("Album Artist")).size(), 1);
    QVERIFY(database.tracksForArtist(QStringLiteral("Other Artist")).isEmpty());

    QVector<ScanRoot> roots = database.scanRoots();
    roots.first().libraryEnabled = false;
    QVERIFY2(database.saveScanRoot(roots.first()), qPrintable(database.lastError()));
    QVERIFY(database.albumArtists().isEmpty());

    roots = database.scanRoots();
    roots.first().libraryEnabled = true;
    QVERIFY2(database.saveScanRoot(roots.first()), qPrintable(database.lastError()));
    QCOMPARE(database.localLibraryDirectories().value(0), QDir::cleanPath(temp.filePath(QStringLiteral("music"))));
    QCOMPARE(database.localLibraryDirectories(temp.filePath(QStringLiteral("music"))).value(0),
             QDir::cleanPath(temp.filePath(QStringLiteral("music/Artist"))));
}

void SchemaTest::mpdTracksRoundTrip()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-mpd-track-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const qint64 sourceId = database.upsertMediaSource(QStringLiteral("mpd"),
                                                       QStringLiteral("local"),
                                                       QStringLiteral("/gak/music"),
                                                       QStringLiteral("/home/example/.config/mpd/mpd.conf"));
    QVERIFY2(sourceId > 0, qPrintable(database.lastError()));

    MpdTrack track;
    track.uri = "Artist/Album/01.flac";
    track.title = "Track";
    track.artistName = "Artist";
    track.albumArtistName = "Album Artist";
    track.albumTitle = "Album";
    track.trackNumber = 1;
    track.durationMs = 123000;
    track.musicBrainz.recordingId = "recording-id";
    QVERIFY2(database.upsertMpdTrack(sourceId, track), qPrintable(database.lastError()));
    QCOMPARE(database.mpdTrackCount(sourceId), 1);
    QCOMPARE(database.mpdSourceId(), sourceId);

    const QVector<Artist> artists = database.mpdAlbumArtists();
    QCOMPARE(artists.size(), 1);
    QCOMPARE(artists.first().name, QStringLiteral("Album Artist"));
    QCOMPARE(artists.first().albumCount, 1);

    const QVector<Album> albums = database.mpdAlbumsForArtist(QStringLiteral("Album Artist"), QStringLiteral("/gak/music"));
    QCOMPARE(albums.size(), 1);
    QCOMPARE(albums.first().title, QStringLiteral("Album"));
    QCOMPARE(albums.first().representativeDir, QStringLiteral("/gak/music/Artist/Album"));

    const QVector<Track> tracks = database.mpdTracksForArtist(QStringLiteral("Album Artist"), QStringLiteral("/gak/music"));
    QCOMPARE(tracks.size(), 1);
    QCOMPARE(tracks.first().path, QStringLiteral("/gak/music/Artist/Album/01.flac"));
    QCOMPARE(tracks.first().title, QStringLiteral("Track"));
    QCOMPARE(tracks.first().durationMs, 123000);

    track.title = "Updated Track";
    QVERIFY2(database.upsertMpdTrack(sourceId, track), qPrintable(database.lastError()));
    QCOMPARE(database.mpdTrackCount(sourceId), 1);
    QVERIFY2(database.clearMpdTracksForSource(sourceId), qPrintable(database.lastError()));
    QCOMPARE(database.mpdTrackCount(sourceId), 0);
}

void SchemaTest::enumeratedPlaceholdersStayIsolatedUntilScanned()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString connectionName = QStringLiteral("schema-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    const Track full = makeTrack(temp, QStringLiteral("01 Song.flac"), 80);
    Track placeholder;
    placeholder.path = full.path;
    placeholder.parentDir = full.parentDir;
    placeholder.filename = full.filename;
    placeholder.title = full.filename;
    placeholder.fileSize = 111;
    placeholder.fileMtime = 222;

    QVERIFY2(database.insertEnumeratedPlaceholders({placeholder}), qPrintable(database.lastError()));

    // Visible in the directory/file view...
    const QVector<Track> dirTracks = database.tracksForDirectory(full.parentDir);
    QCOMPARE(dirTracks.size(), 1);
    QCOMPARE(dirTracks.first().path, full.path);
    // ...but isolated from the artist/album browse and the search index.
    QVERIFY(database.albumArtists().isEmpty());
    QVERIFY(database.tracksForArtist(QStringLiteral("Album Artist")).isEmpty());
    QVERIFY(database.allTracksForSearch().isEmpty());

    // A successful read of a root without tracks is a valid empty map.
    const auto emptyRoot = database.trackFingerprints(temp.filePath(QStringLiteral("elsewhere")));
    QVERIFY(emptyRoot.has_value());
    QVERIFY(emptyRoot->isEmpty());

    // The rescan diff must re-queue an enumerated-only placeholder.
    auto fingerprints = database.trackFingerprints();
    QVERIFY(fingerprints.has_value());
    QVERIFY(fingerprints->contains(full.path));
    QVERIFY(!fingerprints->value(full.path).metadataScanned);

    // The metadata pass upserts full tags and flips the row to scanned.
    QVERIFY2(database.upsertTrack(full), qPrintable(database.lastError()));
    QCOMPARE(database.albumArtists().size(), 1);
    QCOMPARE(database.tracksForArtist(QStringLiteral("Album Artist")).size(), 1);
    fingerprints = database.trackFingerprints();
    QVERIFY(fingerprints->value(full.path).metadataScanned);

    // A late placeholder for an already-scanned path must not reset it (DO NOTHING).
    QVERIFY2(database.insertEnumeratedPlaceholders({placeholder}), qPrintable(database.lastError()));
    QCOMPARE(database.albumArtists().size(), 1);
    fingerprints = database.trackFingerprints();
    QVERIFY(fingerprints->value(full.path).metadataScanned);

    // A failed read is reported, not mistaken for an empty root.
    QVERIFY(database.sqliteDb().exec("ALTER TABLE tracks RENAME COLUMN metadata_scanned TO metadata_scanned_fault").has_value());
    fingerprints = database.trackFingerprints();
    QVERIFY(!fingerprints.has_value());
    QVERIFY2(fingerprints.error().contains(QStringLiteral("metadata_scanned")), qPrintable(fingerprints.error()));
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
    const QString connectionName = QStringLiteral("fingerprint-cursor-%1")
                                       .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));
    const QString root = temp.filePath(QStringLiteral("music_%"));
    const QString prefix = scoped ? root : QString();
    const auto empty = database.trackFingerprints(prefix);
    QVERIFY(empty.has_value());
    QVERIFY(empty->isEmpty());

    Track first = makeTrack(temp, QStringLiteral("first.wav"), 0);
    first.path = QDir(root).filePath(first.filename);
    first.parentDir = root;
    Track late = first;
    late.filename = QStringLiteral("late.wav");
    late.path = QDir(root).filePath(late.filename);
    late.fileMtime = 30;
    late.fileSize = 40;
    QVERIFY2(database.upsertTrack(first), qPrintable(database.lastError()));
    QVERIFY2(database.upsertTrack(late), qPrintable(database.lastError()));
    const auto complete = database.trackFingerprints(prefix);
    QVERIFY(complete.has_value());
    QCOMPARE(complete->size(), 2);
    for (const Track &track : {first, late}) {
        QVERIFY(complete->contains(track.path));
        QCOMPARE(complete->value(track.path).mtime, track.fileMtime);
        QCOMPARE(complete->value(track.path).size, track.fileSize);
        QVERIFY(complete->value(track.path).metadataScanned);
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

    QString terminalErrorText;
    {
        auto query = connection.prepare(scoped
            ? "SELECT path, file_mtime, file_size, metadata_scanned FROM tracks WHERE path = ? OR path LIKE ? ESCAPE '\\'"
            : "SELECT path, file_mtime, file_size, metadata_scanned FROM tracks");
        QVERIFY(query.has_value());
        if (scoped) {
            SqlUtil::bindText(*query, 1, root);
            SqlUtil::bindText(*query, 2, SqlUtil::likeEscaped(root) + QStringLiteral("/%"));
        }
        auto row1 = query->step();
        QVERIFY(row1.has_value() && *row1);
        QCOMPARE(SqlUtil::columnString(*query, 0), first.path);
        QCOMPARE(query->columnInt64(1), first.fileMtime);
        auto row2 = query->step();
        QVERIFY(!row2.has_value());
        QCOMPARE(query->lastErrorCode(), 1);
        terminalErrorText = SqlUtil::fromUtf8(row2.error());
        QVERIFY2(terminalErrorText.contains(QStringLiteral("integer overflow")), qPrintable(terminalErrorText));
    }

    // Scope filters exclude the faulty row before its expression is evaluated.
    const auto emptyRoot = database.trackFingerprints(temp.filePath(QStringLiteral("elsewhere")));
    QVERIFY(emptyRoot.has_value());
    QVERIFY(emptyRoot->isEmpty());
    const auto firstOnly = database.trackFingerprints(first.path);
    QVERIFY(firstOnly.has_value());
    QCOMPARE(firstOnly->size(), 1);
    QCOMPARE(firstOnly->value(first.path).mtime, first.fileMtime);

    const auto failed = database.trackFingerprints(prefix);
    QVERIFY2(!failed.has_value(), "A terminal fetch error must not return a partial fingerprint map");
    QCOMPARE(failed.error(), terminalErrorText);

    QVERIFY(connection.exec("DROP VIEW temp.tracks").has_value());
    const auto recovered = database.trackFingerprints(prefix);
    QVERIFY(recovered.has_value());
    QCOMPARE(recovered->size(), complete->size());
    QCOMPARE(recovered->value(late.path).mtime, late.fileMtime);
}

void SchemaTest::guessedPlaceholdersFollowVisibilitySetting()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString connectionName = QStringLiteral("schema-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    // A path-guessed placeholder: enumerated-only (metadata_scanned=0) but carrying
    // a guessed album_artist_name.
    Track guessed;
    guessed.path = temp.filePath(QStringLiteral("Guessed Artist/Guessed Album/01 Song.flac"));
    guessed.parentDir = temp.filePath(QStringLiteral("Guessed Artist/Guessed Album"));
    guessed.filename = QStringLiteral("01 Song.flac");
    guessed.title = QStringLiteral("Song");
    guessed.artistName = QStringLiteral("Guessed Artist");
    guessed.albumArtistName = QStringLiteral("Guessed Artist");
    guessed.albumTitle = QStringLiteral("Guessed Album");
    guessed.trackNumber = 1;
    guessed.fileSize = 1;
    guessed.fileMtime = 1;
    QVERIFY2(database.insertEnumeratedPlaceholders({guessed}), qPrintable(database.lastError()));

    // A blank placeholder (no guessed artist) must never appear in the browse.
    Track blank;
    blank.path = temp.filePath(QStringLiteral("loose/track.flac"));
    blank.parentDir = temp.filePath(QStringLiteral("loose"));
    blank.filename = QStringLiteral("track.flac");
    blank.title = QStringLiteral("track");
    blank.fileSize = 1;
    blank.fileMtime = 1;
    QVERIFY2(database.insertEnumeratedPlaceholders({blank}), qPrintable(database.lastError()));

    // Setting off (default): guessed rows are hidden from the artist/album browse.
    QVERIFY(database.albumArtists().isEmpty());

    // Setting on: the guessed row shows (the blank one still does not).
    database.setGuessedPlaceholdersVisible(true);
    const QVector<Artist> artists = database.albumArtists();
    QCOMPARE(artists.size(), 1);
    QCOMPARE(artists.first().name, QStringLiteral("Guessed Artist"));
    QCOMPARE(database.tracksForArtist(QStringLiteral("Guessed Artist")).size(), 1);

    // Back off: hidden again.
    database.setGuessedPlaceholdersVisible(false);
    QVERIFY(database.albumArtists().isEmpty());
}

void SchemaTest::searchRevisionTracksRelevantFields()
{
    QTemporaryDir temp;
    Database db(QUuid::createUuid().toString());
    QVERIFY(db.open(temp.filePath(QStringLiteral("library.sqlite"))));
    auto track = makeTrack(temp, QStringLiteral("one.flac"), 80);
    QVERIFY(db.upsertTrack(track));
    auto previous = db.searchContentState().revision;
    QVERIFY(previous > 0);
    QVERIFY(db.setSetting(QStringLiteral("playback.volume"), QStringLiteral("0.5")));
    QVERIFY(db.upsertTrack(track));
    QCOMPARE(db.searchContentState().revision, previous);
    track.title = QStringLiteral("Changed without changing mtime");
    QVERIFY(db.upsertTrack(track));
    QVERIFY(db.searchContentState().revision > previous);
    previous = db.searchContentState().revision;
    QVERIFY(db.setUserTrackRating(track.path, 30));
    QVERIFY(db.setPendingTrackRatingWrite(track.path, 30, QStringLiteral("pending")));
    QVERIFY(db.searchContentState().revision > previous);
    previous = db.searchContentState().revision;
    QVERIFY(db.setPendingTrackRatingWrite(track.path, 30, QStringLiteral("pending"), QStringLiteral("bookkeeping")));
    QCOMPARE(db.searchContentState().revision, previous);
    ScanRoot root;
    root.path = temp.path();
    QVERIFY(db.saveScanRoot(root));
    root = db.scanRoots().first();
    previous = db.searchContentState().revision;
    root.name = QStringLiteral("Renamed");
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
    const QString path = temp.filePath(QStringLiteral("library.sqlite"));
    Database writer(QUuid::createUuid().toString()), reader(QUuid::createUuid().toString());
    QVERIFY(writer.open(path));
    auto track = makeTrack(temp, QStringLiteral("one.flac"), 80);
    track.title = QStringLiteral("Original");
    QVERIFY(writer.upsertTrack(track));
    const auto source = writer.upsertMediaSource(QStringLiteral("mpd"), QStringLiteral("fixture"), {}, {});
    MpdTrack mpd;
    mpd.uri = "remote.flac";
    mpd.title = "Remote original";
    QVERIFY(writer.upsertMpdTrack(source, mpd));
    QVERIFY(reader.open(path));
    QVERIFY(reader.beginTransaction());
    const auto original = Search::IndexCache::currentSignature(reader);
    QVERIFY(writer.beginTransaction());
    track.title = QStringLiteral("Changed");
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
    QVector<Search::SearchRecord> batch;
    QStringList titles;
    while (cursor->nextBatch(1, batch)) for (const auto &record : batch) titles.append(record.title);
    QVERIFY(cursor->lastError().isEmpty());
    QCOMPARE(titles, QStringList({QStringLiteral("Original"), QStringLiteral("Remote original")}));
    cursor.reset();
    QVERIFY(reader.rollbackTransaction());
    QVERIFY(Search::IndexCache::currentSignature(reader) != original);
    QCOMPARE(reader.mpdTrackCount(source), 1);
}

void SchemaTest::missingSearchTriggerInvalidatesIdentity()
{
    QTemporaryDir temp;
    const QString path = temp.filePath(QStringLiteral("library.sqlite"));
    const QString connection = QUuid::createUuid().toString();
    Database db(connection);
    QVERIFY(db.open(path));
    const auto identity = db.searchContentState().databaseId;
    QVERIFY(db.sqliteDb().exec("DROP TRIGGER search_revision_tracks_update").has_value());
    Database reopened(QUuid::createUuid().toString());
    QVERIFY(reopened.open(path));
    QVERIFY(reopened.searchContentState().databaseId != identity);
}

void SchemaTest::searchCacheRoundTrips()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(QStringLiteral("schema-cache-rt-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    track.title = QString::fromUtf8("三線の花");
    track.titleSort = QStringLiteral("Sanshin no Hana");
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));

    const QVector<Search::SearchRecord> records = database.allTracksForSearch();
    QCOMPARE(records.size(), 1);
    const Search::CacheSignature sig = Search::IndexCache::currentSignature(database);

    const QString path = temp.filePath(QStringLiteral("idx.cache"));
    QVERIFY(Search::IndexCache::write(path, sig, records));

    const Search::IndexCache::Loaded loaded = Search::IndexCache::read(path);
    QVERIFY(loaded.ok);
    QVERIFY(loaded.signature == sig);
    QCOMPARE(loaded.records.size(), 1);
    // Folded norms survive the round-trip (so the romaji match still works).
    QCOMPARE(loaded.records.first().path, records.first().path);
    QCOMPARE(loaded.records.first().title, records.first().title);
    QCOMPARE(loaded.records.first().normTitle, records.first().normTitle);
    QVERIFY(loaded.records.first().normTitle.contains(QStringLiteral("sanshin")));
}

void SchemaTest::searchCacheSignatureDetectsChange()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Database database(QStringLiteral("schema-cache-sig-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("01.flac"), 80)), qPrintable(database.lastError()));
    const Search::CacheSignature before = Search::IndexCache::currentSignature(database);

    // Adding a track must change the signature (count moves), so a stale cache
    // is detected and rebuilt.
    QVERIFY2(database.upsertTrack(makeTrack(temp, QStringLiteral("02.flac"), 60)), qPrintable(database.lastError()));
    const Search::CacheSignature after = Search::IndexCache::currentSignature(database);
    QVERIFY(!(before == after));

    // A read whose stored signature no longer matches the current one is stale.
    const QString path = temp.filePath(QStringLiteral("idx.cache"));
    QVERIFY(Search::IndexCache::write(path, before, database.allTracksForSearch()));
    const Search::IndexCache::Loaded loaded = Search::IndexCache::read(path);
    QVERIFY(loaded.ok);
    QVERIFY(!(loaded.signature == after)); // detected as stale vs current
}

void SchemaTest::trackGenresPopulatedOnUpsert()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());

    Database database(QStringLiteral("schema-genre-upsert-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{
            "Dream Pop; Shoegaze",
            "dream pop",
            "Rock/Post-Rock",
        });
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = QByteArray(
            reinterpret_cast<const char *>(encoded.data.data()), static_cast<qsizetype>(encoded.data.size()));
        track.fullMetadataRawSize = encoded.rawSize;
    }
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));

    QStringList genres = database.genresForTrack(track.path);
    QCOMPARE(genres.size(), 4);
    // "Dream Pop" (first-seen casing) wins over the later lowercase duplicate.
    QVERIFY(genres.contains(QStringLiteral("Dream Pop")));
    QVERIFY(!genres.contains(QStringLiteral("dream pop")));
    QVERIFY(genres.contains(QStringLiteral("Shoegaze")));
    QVERIFY(genres.contains(QStringLiteral("Rock")));
    QVERIFY(genres.contains(QStringLiteral("Post-Rock")));

    // Re-upserting the same path with a different GENRE tag must replace, not
    // merge with, the previous genre set (delete-then-insert).
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = QByteArray(
            reinterpret_cast<const char *>(encoded.data.data()), static_cast<qsizetype>(encoded.data.size()));
        track.fullMetadataRawSize = encoded.rawSize;
    }
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
    genres = database.genresForTrack(track.path);
    QCOMPARE(genres, QStringList{QStringLiteral("Ambient")});
}

void SchemaTest::trackGenresBackfillOnceFromBlobs()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString dbPath = temp.filePath(QStringLiteral("library.sqlite"));
    const QString connectionName = QStringLiteral("schema-genre-backfill-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = QByteArray(
            reinterpret_cast<const char *>(encoded.data.data()), static_cast<qsizetype>(encoded.data.size()));
        track.fullMetadataRawSize = encoded.rawSize;
    }

    {
        Database database(connectionName);
        QVERIFY2(database.open(dbPath), qPrintable(database.lastError()));
        QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
        QCOMPARE(database.genresForTrack(track.path), QStringList{QStringLiteral("Ambient")});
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
        QVERIFY2(database.open(dbPath), qPrintable(database.lastError()));
        QCOMPARE(database.genresForTrack(track.path), QStringList{QStringLiteral("Ambient")});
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
        QVERIFY2(database.open(dbPath), qPrintable(database.lastError()));
        QVERIFY(database.genresForTrack(track.path).isEmpty());
    }
}

void SchemaTest::trackGenresCascadeOnTrackDelete()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString connectionName = QStringLiteral("schema-genre-cascade-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    Track track = makeTrack(temp, QStringLiteral("01.flac"), 80);
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = QByteArray(
            reinterpret_cast<const char *>(encoded.data.data()), static_cast<qsizetype>(encoded.data.size()));
        track.fullMetadataRawSize = encoded.rawSize;
    }
    QVERIFY2(database.upsertTrack(track), qPrintable(database.lastError()));
    QCOMPARE(database.genresForTrack(track.path), QStringList{QStringLiteral("Ambient")});

    {
        auto deleteTrack = database.sqliteDb().prepare("DELETE FROM tracks WHERE path = ?");
        QVERIFY(deleteTrack.has_value());
        SqlUtil::bindText(*deleteTrack, 1, track.path);
        QVERIFY(deleteTrack->exec().has_value());
    }

    QVERIFY(database.genresForTrack(track.path).isEmpty());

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
    const QString connectionName = QStringLiteral("schema-genre-alias-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database database(connectionName);
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    QHash<QString, QString> aliases = database.genreAliases();
    QCOMPARE(aliases.value(QStringLiteral("clássica")), QStringLiteral("classical"));
    QCOMPARE(aliases.value(QStringLiteral("classique")), QStringLiteral("classical"));

    QVERIFY2(database.setGenreAlias(QStringLiteral("  Électro  "), QStringLiteral(" Electronic ")),
             qPrintable(database.lastError()));
    aliases = database.genreAliases();
    QCOMPARE(aliases.value(QStringLiteral("électro")), QStringLiteral("electronic"));

    QVERIFY2(database.removeGenreAlias(QStringLiteral("Électro")), qPrintable(database.lastError()));
    aliases = database.genreAliases();
    QVERIFY(!aliases.contains(QStringLiteral("électro")));

    QVERIFY2(database.migrate(), qPrintable(database.lastError()));
    aliases = database.genreAliases();
    QCOMPARE(aliases.value(QStringLiteral("clássica")), QStringLiteral("classical"));
    QCOMPARE(aliases.value(QStringLiteral("classique")), QStringLiteral("classical"));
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

    Database database(QStringLiteral("schema-content-group-pins-test-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    QVERIFY2(database.open(temp.filePath(QStringLiteral("library.sqlite"))), qPrintable(database.lastError()));

    QCOMPARE(database.contentGroupPin(42), QString());
    QVERIFY(database.contentGroupPins().isEmpty());
    QVERIFY2(database.setContentGroupPin(42, QStringLiteral("/music/best.flac")), qPrintable(database.lastError()));
    QCOMPARE(database.contentGroupPin(42), QStringLiteral("/music/best.flac"));
    QCOMPARE(database.contentGroupPins().value(42), QStringLiteral("/music/best.flac"));
    QVERIFY2(database.setContentGroupPin(42, QStringLiteral("/music/pinned.dsf")), qPrintable(database.lastError()));
    QCOMPARE(database.contentGroupPin(42), QStringLiteral("/music/pinned.dsf"));
    QVERIFY2(database.removeContentGroupPin(42), qPrintable(database.lastError()));
    QCOMPARE(database.contentGroupPin(42), QString());
}

QTEST_MAIN(SchemaTest)
#include "test_schema.moc"
