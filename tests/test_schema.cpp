#include "NativeFingerprintCursorFixture.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/Schema.h"
#include "db/SettingsStore.h"
#include "db/SqlUtil.h"
#include "native/EventLoop.h"
#include "native/SqliteDb.h"
#include "search/IndexCache.h"
#include "search/SearchRecord.h"

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class SchemaTest final {
public:
    NT_SUITE(SchemaTest)
        NT_CASE(failedMigrationRollsBackCreatedTables)
        NT_CASE(searchRevisionTracksRelevantFields)
        NT_CASE(searchRevisionSnapshotsAndRollback)
        NT_CASE(missingSearchTriggerInvalidatesIdentity)
        NT_CASE(migratesFreshDatabase)
        NT_CASE(concurrentOpenersShareOneMigration)
        NT_CASE(enumeratedPlaceholdersStayIsolatedUntilScanned)
        NT_DATA_CASE(trackFingerprintsRejectsLateFetchError)
        NT_CASE(guessedPlaceholdersFollowVisibilitySetting)
        NT_CASE(upsertsTrackAndQueriesArtist)
        NT_CASE(repeatedScanSessionsReuseArtistsAndAlbums)
        NT_CASE(artistMusicBrainzIdsSeparateSameNames)
        NT_CASE(dedupMigrationRepointsAndRemovesOnlyTwins)
        NT_CASE(laterTagsSetTheAlbumReleaseGroup)
        NT_CASE(dateZeroMigrationClearsLegacyDates)
        NT_CASE(sortTagsFoldIntoSearchIndex)
        NT_CASE(scannedRatingOverridesUserRating)
        NT_CASE(pendingUserRatingOverridesScannedRating)
        NT_CASE(trackFlagsRoundTrip)
        NT_CASE(searchTracksLikeUsesPendingRatingOverlay)
        NT_CASE(searchIndexRatingMatchesTrackRatingMatrix)
        NT_CASE(pendingRatingWritesRoundTrip)
        NT_CASE(tracksWithUserRatingsRoundTrip)
        NT_CASE(missingTrackCleanupReturnsPaths)
        NT_CASE(userAlbumRatingOverridesAverageRating)
        NT_CASE(pendingTrackRatingAffectsAlbumAverage)
        NT_CASE(appSettingRoundTrips)
        NT_CASE(settingKeysUseLiteralPrefixes)
        NT_CASE(sourceRootsMatchWholeDiskAndLetterCase)
        NT_CASE(linkRootRoundTrips)
        NT_CASE(sourceRootRoundTrips)
        NT_CASE(sourceRootVisibilityFiltersLocalLibrary)
        NT_CASE(excludedFoldersStayOutOfPicksAndCounts)
        NT_CASE(mpdTracksRoundTrip)
        NT_CASE(searchCacheRoundTrips)
        NT_CASE(searchCacheSignatureDetectsChange)
        NT_CASE(narrowQueriesReadOnlyTheirRows)
        NT_CASE(databaseCacheMemoryCanBeReleasedAndRestored)
        NT_CASE(trackGenresPopulatedOnUpsert)
        NT_CASE(radioCandidatesSampleLargeGenres)
        NT_CASE(trackGenresBackfillOnceFromBlobs)
        NT_CASE(trackGenresCascadeOnTrackDelete)
        NT_CASE(genreAliasesRoundTripAndMigrationIsIdempotent)
        NT_CASE(genreTagsSplitsAndFolds)
        NT_CASE(contentGroupPinsRoundTrip)
        NT_CASE(radioYearFallsBackToTheReleaseDate)
    NT_END_SUITE()

    void failedMigrationRollsBackCreatedTables();
    void searchRevisionTracksRelevantFields();
    void searchRevisionSnapshotsAndRollback();
    void missingSearchTriggerInvalidatesIdentity();
    void migratesFreshDatabase();
    void concurrentOpenersShareOneMigration();
    void enumeratedPlaceholdersStayIsolatedUntilScanned();
    void trackFingerprintsRejectsLateFetchError_data();
    void trackFingerprintsRejectsLateFetchError();
    void guessedPlaceholdersFollowVisibilitySetting();
    void upsertsTrackAndQueriesArtist();
    void repeatedScanSessionsReuseArtistsAndAlbums();
    void artistMusicBrainzIdsSeparateSameNames();
    void dedupMigrationRepointsAndRemovesOnlyTwins();
    void laterTagsSetTheAlbumReleaseGroup();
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
    void sourceRootsMatchWholeDiskAndLetterCase();
    void linkRootRoundTrips();
    void sourceRootRoundTrips();
    void sourceRootVisibilityFiltersLocalLibrary();
    void excludedFoldersStayOutOfPicksAndCounts();
    void mpdTracksRoundTrip();
    void searchCacheRoundTrips();
    void searchCacheSignatureDetectsChange();
    void narrowQueriesReadOnlyTheirRows();
    void databaseCacheMemoryCanBeReleasedAndRestored();
    void trackGenresPopulatedOnUpsert();
    void radioCandidatesSampleLargeGenres();
    void trackGenresBackfillOnceFromBlobs();
    void trackGenresCascadeOnTrackDelete();
    void genreAliasesRoundTripAndMigrationIsIdempotent();
    void genreTagsSplitsAndFolds();
    void contentGroupPinsRoundTrip();
    void radioYearFallsBackToTheReleaseDate();
};

namespace {

bool mkpath(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

std::string cleanPath(const std::filesystem::path &path)
{
    std::string out = path.lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

Track makeTrack(const nt::TempDir &temp, const std::string &filename, int rating)
{
    Track track;
    track.path = temp.filePathString("Artist/Album/" + filename);
    track.parentDir = temp.filePathString("Artist/Album");
    track.filename = filename;
    track.title = filename;
    track.artistName = "Artist";
    track.albumArtistName = "Album Artist";
    track.albumTitle = "Album";
    int trackNum = 0;
    if (filename.size() >= 2 && filename[0] >= '0' && filename[0] <= '9'
        && filename[1] >= '0' && filename[1] <= '9') {
        trackNum = (filename[0] - '0') * 10 + (filename[1] - '0');
    }
    track.trackNumber = trackNum;
    track.rating0To100 = rating;
    track.ratingSource = Rating::Source::VorbisRating;
    track.fileSize = 10;
    track.fileMtime = 20;
    return track;
}

std::string uniqueConn(const char *prefix)
{
    return std::string(prefix) + nt::randomUuid();
}

} // namespace

void SchemaTest::failedMigrationRollsBackCreatedTables()
{
    nt::TempDir temporary;
    const std::filesystem::path path = temporary.filePath("library.sqlite");
    {
        auto seed = muzaiten::native::SqliteDb::open(path);
        NT_VERIFY(seed.has_value());
        NT_VERIFY(seed->exec("CREATE TABLE artists(id INTEGER, marker TEXT)").has_value());
        NT_VERIFY(seed->exec("INSERT INTO artists VALUES(42, 'preserve')").has_value());
    }
    Database db(nt::randomUuid());
    NT_VERIFY(!db.open(path.string()));
    auto check = muzaiten::native::SqliteDb::open(path);
    NT_VERIFY(check.has_value());
    auto tables = check->prepare("SELECT name FROM sqlite_master WHERE type='table'");
    NT_VERIFY(tables.has_value());
    auto row = tables->step();
    NT_VERIFY(row.has_value() && *row);
    NT_COMPARE(tables->columnText(0), std::string("artists"));
    row = tables->step();
    NT_VERIFY(row.has_value() && !*row);
    auto marker = check->prepare("SELECT marker FROM artists WHERE id=42");
    NT_VERIFY(marker.has_value());
    row = marker->step();
    NT_VERIFY(row.has_value() && *row);
    NT_COMPARE(marker->columnText(0), std::string("preserve"));
}

void SchemaTest::migratesFreshDatabase()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    auto query = database.sqliteDb().prepare("SELECT MAX(version) FROM schema_migrations");
    NT_VERIFY(query.has_value());
    auto row = query->step();
    NT_VERIFY(row.has_value() && *row);
    NT_COMPARE(query->columnInt(0), Schema::currentVersion);
    NT_VERIFY(database.sqliteDb().prepare("SELECT 1 FROM radio_ignored_genres LIMIT 1").has_value());
    NT_VERIFY(database.sqliteDb().prepare("SELECT 1 FROM radio_weight_profiles LIMIT 1").has_value());
    NT_VERIFY(database.sqliteDb().prepare("SELECT 1 FROM content_group_pins LIMIT 1").has_value());
}

// Claim: opening one artist, folder or song costs the rows it shows, whatever
// the size of the library. Rejects a plan that walks every present or scanned
// track through the index on that flag.
void SchemaTest::narrowQueriesReadOnlyTheirRows()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    NT_VERIFY(mkpath(temp.filePath("music")));

    Database database(uniqueConn("schema-narrow-queries-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    ScanRoot root;
    root.path = temp.filePathString("music");
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());

    MetadataBlob::FullMetadata meta;
    meta.tags["GENRE"] = {"Ambient"};
    const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
    Track wanted;
    NT_VERIFY2(database.beginTransaction(), database.lastError());
    for (int i = 0; i < 1000; ++i) {
        const std::string number = std::to_string(i);
        Track track = makeTrack(temp, number + ".flac", -1);
        track.parentDir = temp.filePathString("music/" + number);
        track.path = track.parentDir + "/" + track.filename;
        track.artistName = track.albumArtistName = "Artist " + number;
        track.musicBrainz.recordingId = i % 2 == 0 ? "recording-" + number : std::string();
        if (i == 500) {
            track.fullMetadataBlob = encoded.data;
            track.fullMetadataRawSize = encoded.rawSize;
            wanted = track;
        }
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
    }
    NT_VERIFY2(database.commitTransaction(), database.lastError());

    // Each finished statement adds the virtual machine steps it took. One pass
    // over 1,000 rows takes several thousand.
    std::int64_t steps = 0;
    const auto count = [](unsigned, void *context, void *statement, void *) {
        *static_cast<std::int64_t *>(context)
            += sqlite3_stmt_status(static_cast<sqlite3_stmt *>(statement), SQLITE_STMTSTATUS_VM_STEP, 1);
        return 0;
    };
    NT_COMPARE(sqlite3_trace_v2(database.sqliteDb().raw(), SQLITE_TRACE_PROFILE, count, &steps), SQLITE_OK);
    const auto expectNarrow = [&](const char *name, std::size_t rows) {
        NT_VERIFY2(rows == 1, std::string(name) + " returned " + std::to_string(rows) + " rows");
        NT_VERIFY2(steps > 0 && steps < 1000, std::string(name) + " took " + std::to_string(steps) + " steps");
        steps = 0;
    };
    expectNarrow("tracksForArtist", database.tracksForArtist(wanted.albumArtistName).size());
    expectNarrow("albumsForArtist", database.albumsForArtist(wanted.albumArtistName).size());
    expectNarrow("genreCountsForArtist", database.genreCountsForArtist(wanted.albumArtistName).size());
    expectNarrow("tracksForDirectory", database.tracksForDirectory(wanted.parentDir).size());
    std::size_t visited = 0;
    NT_VERIFY(database.visitDirectoryTree(wanted.parentDir, 10, [&](const std::string &) { ++visited; }));
    expectNarrow("visitDirectoryTree", visited);
    expectNarrow("trackMatchRowsForIdentityKeys by recording",
                 database.trackMatchRowsForIdentityKeys({}, {wanted.musicBrainz.recordingId}, {}).size());
    expectNarrow("trackMatchRowsForIdentityKeys by name",
                 database.trackMatchRowsForIdentityKeys({}, {}, {"at:artist 501\n501.flac"}).size());
    expectNarrow("radioCandidatesForPaths", database.radioCandidatesForPaths({wanted.path}).size());
    expectNarrow("radioCandidates", database.radioCandidates({GenreTags::folded("Ambient")}).size());
    sqlite3_trace_v2(database.sqliteDb().raw(), 0, nullptr, nullptr);
}

void SchemaTest::databaseCacheMemoryCanBeReleasedAndRestored()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-cache-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    auto readCacheSize = [&]() -> int {
        auto q = database.sqliteDb().prepare("PRAGMA cache_size");
        if (!q) return 0;
        auto r = q->step();
        return (r && *r) ? q->columnInt(0) : 0;
    };
    NT_COMPARE(readCacheSize(), -16384);

    database.releaseCacheMemory();
    NT_COMPARE(readCacheSize(), -2000);

    database.restoreCacheMemory();
    NT_COMPARE(readCacheSize(), -16384);
}

void SchemaTest::upsertsTrackAndQueriesArtist()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-track-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    Track track = makeTrack(temp, "01.flac", 80);
    track.title = "Track";

    NT_VERIFY2(database.upsertTrack(track), database.lastError());
    const std::vector<Artist> artists = database.albumArtists();
    NT_COMPARE(artists.size(), std::size_t{1});
    NT_COMPARE(artists.front().name, std::string("Album Artist"));
    NT_COMPARE(artists.front().albumCount, 1);

    const std::vector<Track> tracks = database.tracksForArtist("Album Artist");
    NT_COMPARE(tracks.size(), std::size_t{1});
    NT_COMPARE(tracks.front().rating0To100, 80);
    NT_COMPARE(tracks.front().effectiveRating0To100, 80);
}

void SchemaTest::repeatedScanSessionsReuseArtistsAndAlbums()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-rescan-idempotence-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const std::vector<Track> tracks = {
        makeTrack(temp, "01.flac", 80),
        makeTrack(temp, "02.flac", 60),
    };
    database.beginScanSession();
    for (const Track &track : tracks) {
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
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
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
    }
    database.endScanSession();

    NT_COMPARE(queryInt("SELECT COUNT(*) FROM artists"), artistCount);
    NT_COMPARE(queryInt("SELECT COUNT(*) FROM albums"), albumCount);
    NT_COMPARE(artistCount, 1);
    NT_COMPARE(albumCount, 1);
}

void SchemaTest::artistMusicBrainzIdsSeparateSameNames()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-artist-mbid-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    const auto queryText = [&](std::string_view sql) -> std::string {
        auto q = database.sqliteDb().prepare(sql);
        if (!q) return "error";
        auto r = q->step();
        return (r && *r) ? SqlUtil::columnString(*q, 0) : "none";
    };
    const std::string firstId = "11111111-1111-4111-8111-111111111111";
    const std::string secondId = "22222222-2222-4222-8222-222222222222";

    // A library whose artists have no ID yet.
    Track first = makeTrack(temp, "01.flac", -1);
    Track second = makeTrack(temp, "02.flac", -1);
    Track untagged = makeTrack(temp, "03.flac", -1);
    for (const Track &track : {first, second, untagged}) {
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
    }
    NT_COMPARE(queryText("SELECT COUNT(*) FROM artists"), std::string("1"));
    const std::string artistRow = queryText("SELECT id FROM artists");
    const std::string albumRow = queryText("SELECT id FROM albums");

    first.musicBrainz.albumArtistId = firstId;
    second.musicBrainz.albumArtistId = secondId;
    // The second pass reads every file from the shared row's point of view,
    // the third one reuses what the second one stored.
    for (int pass = 0; pass < 2; ++pass) {
        database.beginScanSession();
        for (const Track &track : {first, second, untagged}) {
            NT_VERIFY2(database.upsertTrack(track), database.lastError());
        }
        database.endScanSession();
        NT_COMPARE(queryText("SELECT COUNT(*) FROM artists"), std::string("2"));
        NT_COMPARE(queryText("SELECT COUNT(*) FROM albums"), std::string("2"));
        // The existing row takes the first ID and keeps its album.
        NT_COMPARE(queryText("SELECT musicbrainz_artist_id FROM artists WHERE id = " + artistRow), firstId);
        NT_COMPARE(queryText("SELECT album_id FROM tracks WHERE filename = '01.flac'"), albumRow);
        NT_COMPARE(queryText("SELECT a.musicbrainz_artist_id FROM tracks t JOIN albums b ON b.id = t.album_id "
                             "JOIN artists a ON a.id = b.album_artist_id WHERE t.filename = '02.flac'"), secondId);
        NT_COMPARE(queryText("SELECT COUNT(*) FROM tracks WHERE album_id IS NULL"), std::string("0"));
    }

    // The track artist's ID stands for the album artist only under the same name.
    Track solo = makeTrack(temp, "04.flac", -1);
    solo.artistName = solo.albumArtistName = "Solo";
    solo.musicBrainz.artistId = firstId;
    NT_VERIFY2(database.upsertTrack(solo), database.lastError());
    NT_COMPARE(queryText("SELECT musicbrainz_artist_id FROM artists WHERE name = 'Solo'"), firstId);
    Track guest = makeTrack(temp, "05.flac", -1);
    guest.albumArtistName = "Various Artists";
    guest.musicBrainz.artistId = secondId;
    NT_VERIFY2(database.upsertTrack(guest), database.lastError());
    NT_COMPARE(queryText("SELECT COUNT(*) FROM artists WHERE name = 'Various Artists' AND musicbrainz_artist_id IS NULL"),
               std::string("1"));
    // A file that names no artist gives its ID to nobody.
    Track nameless = makeTrack(temp, "06.flac", -1);
    nameless.musicBrainz.artistId = firstId;
    for (const char *name : {"", "[unknown artist]"}) {
        nameless.artistName = nameless.albumArtistName = name;
        NT_VERIFY2(database.upsertTrack(nameless), database.lastError());
    }
    NT_COMPARE(queryText("SELECT COUNT(*) FROM artists WHERE name LIKE '[unknown%' AND musicbrainz_artist_id IS NULL"),
               std::string("2"));
}

void SchemaTest::dedupMigrationRepointsAndRemovesOnlyTwins()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    const std::filesystem::path dbPath = temp.filePath("library.sqlite");
    const std::string connectionName = uniqueConn("schema-dedup-migration-");

    {
        Database database(connectionName);
        NT_VERIFY2(database.open(dbPath.string()), database.lastError());
        NT_VERIFY2(database.upsertTrack(makeTrack(temp, "01.flac", 80)), database.lastError());
    }

    std::int64_t keptArtistId = 0;
    std::int64_t keptAlbumId = 0;
    {
        auto raw = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(raw.has_value());
        NT_VERIFY(raw->exec("PRAGMA foreign_keys=ON").has_value());
        {
            auto q = raw->prepare("SELECT id FROM artists WHERE name = 'Album Artist' ORDER BY id LIMIT 1");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            keptArtistId = q->columnInt64(0);
        }
        {
            auto q = raw->prepare("SELECT id FROM albums WHERE title = 'Album' ORDER BY id LIMIT 1");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            keptAlbumId = q->columnInt64(0);
        }

        NT_VERIFY(raw->exec("INSERT INTO artists(name, sort_name, musicbrainz_artist_id) VALUES('Album Artist', NULL, NULL)").has_value());
        const std::int64_t duplicateArtistId = raw->lastInsertRowId();
        {
            auto q = raw->prepare("INSERT INTO albums(title, album_artist_id) VALUES('Album', ?)");
            NT_VERIFY(q.has_value());
            q->bind(1, duplicateArtistId);
            NT_VERIFY(q->exec().has_value());
        }
        const std::int64_t duplicateAlbumId = raw->lastInsertRowId();

        {
            auto q = raw->prepare("UPDATE tracks SET album_id = ?");
            NT_VERIFY(q.has_value());
            q->bind(1, duplicateAlbumId);
            NT_VERIFY(q->exec().has_value());
        }
        {
            auto q = raw->prepare(
                "INSERT INTO artwork(album_id, source_type, updated_at) VALUES(?, 'embedded', datetime('now'))");
            NT_VERIFY(q.has_value());
            q->bind(1, duplicateAlbumId);
            NT_VERIFY(q->exec().has_value());
        }
        {
            auto q = raw->prepare("INSERT INTO albums(title, album_artist_id) VALUES('Legitimately Trackless', ?)");
            NT_VERIFY(q.has_value());
            q->bind(1, keptArtistId);
            NT_VERIFY(q->exec().has_value());
        }
        NT_VERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 17").has_value());
    }

    {
        Database database(connectionName);
        NT_VERIFY2(database.open(dbPath.string()), database.lastError());
        auto &db = database.sqliteDb();
        {
            auto q = db.prepare("SELECT COUNT(*), MIN(id) FROM artists WHERE name = 'Album Artist'");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(q->columnInt(0), 1);
            NT_COMPARE(q->columnInt64(1), keptArtistId);
        }
        {
            auto q = db.prepare("SELECT COUNT(*), MIN(id) FROM albums WHERE title = 'Album'");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(q->columnInt(0), 1);
            NT_COMPARE(q->columnInt64(1), keptAlbumId);
        }
        {
            auto q = db.prepare("SELECT album_id FROM tracks LIMIT 1");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(q->columnInt64(0), keptAlbumId);
        }
        {
            auto q = db.prepare("SELECT album_id FROM artwork LIMIT 1");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(q->columnInt64(0), keptAlbumId);
        }
        {
            auto q = db.prepare("SELECT COUNT(*) FROM albums WHERE title = 'Legitimately Trackless'");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(q->columnInt(0), 1);
        }
        {
            auto q = db.prepare("SELECT COUNT(*) FROM schema_migrations WHERE version = 17");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(q->columnInt(0), 1);
        }
    }

    // Reopening with the marker present must leave the already-clean rows alone.
    {
        Database database(connectionName);
        NT_VERIFY2(database.open(dbPath.string()), database.lastError());
        auto &db = database.sqliteDb();
        {
            auto q = db.prepare("SELECT COUNT(*) FROM artists");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(q->columnInt(0), 1);
        }
        {
            auto q = db.prepare("SELECT COUNT(*) FROM albums");
            NT_VERIFY(q.has_value());
            auto r = q->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(q->columnInt(0), 2);
        }
    }
}

void SchemaTest::laterTagsSetTheAlbumReleaseGroup()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-release-group-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    Track tagged = makeTrack(temp, "01.flac", -1);
    Track untagged = makeTrack(temp, "02.flac", -1);
    const auto scan = [&](const std::vector<Track> &tracks) {
        database.beginScanSession();
        for (const Track &track : tracks) {
            NT_VERIFY2(database.upsertTrack(track), database.lastError());
        }
        database.endScanSession();
    };
    const auto releaseGroups = [&] {
        std::vector<std::string> groups;
        for (const RadioCandidateRow &row : database.radioCandidatesForPaths({tagged.path, untagged.path})) {
            groups.push_back(row.releaseGroupId);
        }
        return groups;
    };
    scan({tagged, untagged});
    NT_COMPARE(releaseGroups(), (std::vector<std::string>{"", ""}));

    // The untagged file comes first, so the session has already met the album.
    const std::string first = "33333333-3333-4333-8333-333333333333";
    tagged.musicBrainz.releaseGroupId = first;
    scan({untagged, tagged});
    NT_COMPARE(releaseGroups(), (std::vector<std::string>{first, first}));

    const std::string corrected = "44444444-4444-4444-8444-444444444444";
    tagged.musicBrainz.releaseGroupId = corrected;
    scan({tagged, untagged});
    NT_COMPARE(releaseGroups(), (std::vector<std::string>{corrected, corrected}));
}

void SchemaTest::dateZeroMigrationClearsLegacyDates()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    const std::filesystem::path dbPath = temp.filePath("library.sqlite");
    const std::string connectionName = uniqueConn("schema-date-zero-");
    {
        Database database(connectionName);
        NT_VERIFY2(database.open(dbPath.string()), database.lastError());

        Track dated = makeTrack(temp, "01.flac", 80);
        dated.date = "2001";
        NT_VERIFY2(database.upsertTrack(dated), database.lastError());

        Track legacyZero = makeTrack(temp, "02.flac", 80);
        legacyZero.date = "0";
        NT_VERIFY2(database.upsertTrack(legacyZero), database.lastError());
    }

    {
        auto raw = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(raw.has_value());
        NT_VERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 18").has_value());
    }

    {
        Database database(connectionName);
        NT_VERIFY2(database.open(dbPath.string()), database.lastError());
        auto query = database.sqliteDb().prepare("SELECT date FROM tracks WHERE filename = '02.flac'");
        NT_VERIFY(query.has_value());
        auto row = query->step();
        NT_VERIFY(row.has_value() && *row);
        NT_VERIFY(query->columnIsNull(0));

        const std::vector<Album> albums = database.albumsForArtist("Album Artist");
        NT_COMPARE(albums.size(), std::size_t{1});
        NT_COMPARE(albums.front().date, std::string("2001"));

        Track unknownDate = makeTrack(temp, "03.flac", 80);
        NT_VERIFY2(database.upsertTrack(unknownDate), database.lastError());
        const auto afterAlbums = database.albumsForArtist("Album Artist");
        NT_COMPARE(afterAlbums.front().date, std::string("2001"));
    }
}

void SchemaTest::sortTagsFoldIntoSearchIndex()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-sort-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    Track track = makeTrack(temp, "01.flac", 80);
    track.title = "花";
    track.artistName = "宇多田ヒカル";
    track.artistSort = "Utada, Hikaru";
    NT_VERIFY2(database.upsertTrack(track), database.lastError());

    const std::vector<Search::SearchRecord> recs = database.allTracksForSearch();
    NT_COMPARE(recs.size(), std::size_t{1});
    // The artist's romaji sort name is folded into the artist field, so "utada"
    // matches the original-script name; the kanji title romanizes via the dict.
    NT_VERIFY(recs.front().normArtist.find("utada") != std::string::npos);
    NT_VERIFY(recs.front().normTitle.find("hana") != std::string::npos);
}

void SchemaTest::scannedRatingOverridesUserRating()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-user-track-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const Track track = makeTrack(temp, "01.flac", 80);
    NT_VERIFY2(database.upsertTrack(track), database.lastError());
    NT_VERIFY2(database.setUserTrackRating(track.path, 30), database.lastError());

    std::vector<Track> tracks = database.tracksForArtist("Album Artist");
    NT_COMPARE(tracks.size(), std::size_t{1});
    NT_COMPARE(tracks.front().rating0To100, 80);
    NT_COMPARE(tracks.front().effectiveRating0To100, 80);
    NT_VERIFY(tracks.front().hasUserRating);

    NT_VERIFY2(database.clearUserTrackRating(track.path), database.lastError());
    tracks = database.tracksForArtist("Album Artist");
    NT_COMPARE(tracks.front().effectiveRating0To100, 80);
    NT_VERIFY(!tracks.front().hasUserRating);
}

void SchemaTest::pendingUserRatingOverridesScannedRating()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-pending-user-track-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const Track track = makeTrack(temp, "01.flac", 80);
    NT_VERIFY2(database.upsertTrack(track), database.lastError());
    NT_VERIFY2(database.setUserTrackRating(track.path, 30), database.lastError());
    NT_VERIFY2(database.setPendingTrackRatingWrite(track.path, 30, "pending"), database.lastError());

    std::vector<Track> tracks = database.tracksForArtist("Album Artist");
    NT_COMPARE(tracks.size(), std::size_t{1});
    NT_COMPARE(tracks.front().rating0To100, 80);
    NT_COMPARE(tracks.front().effectiveRating0To100, 30);

    NT_VERIFY2(database.clearPendingTrackRatingWrite(track.path), database.lastError());
    tracks = database.tracksForArtist("Album Artist");
    NT_COMPARE(tracks.front().effectiveRating0To100, 80);
}

void SchemaTest::trackFlagsRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-track-flags-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const std::string pathA = temp.filePathString("Artist/Album/01.flac");
    const std::string pathB = temp.filePathString("Artist/Album/02.flac");
    NT_VERIFY(!database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    NT_VERIFY(!database.trackFlag(pathA, Database::TrackFlag::NoLearn));

    NT_VERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NeverRadio, true), database.lastError());
    NT_VERIFY(database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    NT_VERIFY(!database.trackFlag(pathA, Database::TrackFlag::NoLearn));
    NT_COMPARE(database.flaggedPaths(Database::TrackFlag::NeverRadio), (std::unordered_set<std::string>{pathA}));
    NT_VERIFY(database.flaggedPaths(Database::TrackFlag::NoLearn).empty());

    NT_VERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NoLearn, true), database.lastError());
    NT_VERIFY2(database.setTrackFlag(pathB, Database::TrackFlag::NoLearn, true), database.lastError());
    NT_VERIFY(database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    NT_COMPARE(database.flaggedPaths(Database::TrackFlag::NoLearn), (std::unordered_set<std::string>{pathA, pathB}));

    NT_VERIFY2(database.setTrackFlag(pathA, Database::TrackFlag::NeverRadio, false), database.lastError());
    NT_VERIFY(!database.trackFlag(pathA, Database::TrackFlag::NeverRadio));
    NT_VERIFY(database.trackFlag(pathA, Database::TrackFlag::NoLearn));
    NT_VERIFY(database.flaggedPaths(Database::TrackFlag::NeverRadio).empty());
}

void SchemaTest::searchTracksLikeUsesPendingRatingOverlay()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-search-pending-rating-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    Track track = makeTrack(temp, "01.flac", 80);
    track.title = "Searchable Song";
    NT_VERIFY2(database.upsertTrack(track), database.lastError());
    NT_VERIFY2(database.setUserTrackRating(track.path, 30), database.lastError());
    NT_VERIFY2(database.setPendingTrackRatingWrite(track.path, 30, "failed"), database.lastError());

    std::vector<Track> tracks = database.searchTracksLike("Searchable", 10);
    NT_COMPARE(tracks.size(), std::size_t{1});
    NT_COMPARE(tracks.front().rating0To100, 80);
    NT_COMPARE(tracks.front().effectiveRating0To100, 30);

    NT_VERIFY2(database.clearPendingTrackRatingWrite(track.path), database.lastError());
    tracks = database.searchTracksLike("Searchable", 10);
    NT_COMPARE(tracks.size(), std::size_t{1});
    NT_COMPARE(tracks.front().effectiveRating0To100, 80);
}

void SchemaTest::pendingRatingWritesRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-pending-rating-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const Track track = makeTrack(temp, "01.flac", Rating::unset);
    NT_VERIFY2(database.upsertTrack(track), database.lastError());
    NT_VERIFY2(database.setPendingTrackRatingWrite(track.path, 70, "pending"), database.lastError());

    std::vector<Track> tracks = database.tracksWithPendingRatingWrites();
    NT_COMPARE(tracks.size(), std::size_t{1});
    NT_COMPARE(tracks.front().path, track.path);
    NT_COMPARE(tracks.front().effectiveRating0To100, 70);

    NT_VERIFY(database.setUserTrackRating(track.path, 90));
    NT_VERIFY(database.setPendingTrackRatingWrite(track.path, 90, "pending"));
    NT_VERIFY(database.clearPendingTrackRatingWrite(track.path, 70));
    NT_VERIFY(database.recordRatingWriteFailure(track.path, 70, "failed", "old attempt"));
    const auto pendingAfterOld = database.tracksWithPendingRatingWrites();
    NT_COMPARE(pendingAfterOld.front().effectiveRating0To100, 90);
    NT_VERIFY(database.clearUserTrackRating(track.path));
    NT_VERIFY(database.clearPendingTrackRatingWrite(track.path));
    NT_VERIFY(database.recordRatingWriteFailure(track.path, 90, "failed", "canceled attempt"));
    NT_VERIFY(database.tracksWithPendingRatingWrites().empty());

    NT_VERIFY2(database.clearPendingTrackRatingWrite(track.path), database.lastError());
    tracks = database.tracksWithPendingRatingWrites();
    NT_COMPARE(tracks.size(), std::size_t{0});
}

void SchemaTest::searchIndexRatingMatchesTrackRatingMatrix()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-search-rating-matrix-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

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
            char name[16];
            std::snprintf(name, sizeof(name), "%02d.flac", ++trackNumber);
            Track track = makeTrack(temp, name, hasScanned ? 80 : Rating::unset);
            NT_VERIFY2(database.upsertTrack(track), database.lastError());
            if (hasUser) {
                NT_VERIFY2(database.setUserTrackRating(track.path, 30), database.lastError());
            }
            if (!status.empty()) {
                NT_VERIFY2(database.setPendingTrackRatingWrite(track.path, 30, status), database.lastError());
            }
        }
    }

    const std::vector<Search::SearchRecord> records = database.allTracksForSearch();
    NT_COMPARE(records.size(), statuses.size() * 3);
    for (const Search::SearchRecord &record : records) {
        NT_COMPARE(record.rating0To100, database.trackForPath(record.path).effectiveRating0To100);
    }
}

void SchemaTest::tracksWithUserRatingsRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-user-ratings-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    Track track = makeTrack(temp, "01.flac", Rating::unset);
    NT_VERIFY2(database.upsertTrack(track), database.lastError());
    NT_VERIFY2(database.setUserTrackRating(track.path, 60), database.lastError());

    std::vector<Track> tracks = database.tracksWithUserRatings();
    NT_COMPARE(tracks.size(), std::size_t{1});
    NT_COMPARE(tracks.front().path, track.path);
    NT_COMPARE(tracks.front().effectiveRating0To100, 60);

    NT_VERIFY2(database.updateScannedTrackRating(track.path, 90, Rating::Source::MusicBeeCompatible, 100, 200),
        database.lastError());
    tracks = database.tracksWithUserRatings();
    NT_COMPARE(tracks.front().rating0To100, 90);
    NT_COMPARE(tracks.front().effectiveRating0To100, 90);
}

void SchemaTest::missingTrackCleanupReturnsPaths()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-missing-cleanup-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const Track missing = makeTrack(temp, "01.flac", 80);
    const Track kept = makeTrack(temp, "02.flac", 60);
    NT_VERIFY2(database.upsertTrack(missing), database.lastError());
    NT_VERIFY2(database.upsertTrack(kept), database.lastError());

    NT_COMPARE(database.markTracksMissing({missing.path}), 1);
    NT_COMPARE(database.missingTrackPaths(), (std::vector<std::string>{missing.path}));
    NT_COMPARE(database.missingTrackCount(), 1);
    NT_VERIFY(database.trackForPath(missing.path).missing);

    NT_COMPARE(database.removeMissingTracks(), 1);
    NT_VERIFY(database.missingTrackPaths().empty());
    NT_VERIFY(database.trackForPath(missing.path).path.empty());
    NT_COMPARE(database.trackForPath(kept.path).path, kept.path);
}

void SchemaTest::userAlbumRatingOverridesAverageRating()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-user-album-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    NT_VERIFY2(database.upsertTrack(makeTrack(temp, "01.flac", 80)), database.lastError());
    NT_VERIFY2(database.upsertTrack(makeTrack(temp, "02.flac", 40)), database.lastError());

    std::vector<Album> albums = database.albumsForArtist("Album Artist");
    NT_COMPARE(albums.size(), std::size_t{1});
    NT_COMPARE(albums.front().effectiveRating0To100, 60);

    NT_VERIFY2(database.setUserAlbumRating("Album Artist", "Album", 90), database.lastError());
    albums = database.albumsForArtist("Album Artist");
    NT_COMPARE(albums.front().effectiveRating0To100, 90);
    NT_VERIFY(albums.front().hasUserRating);
}

void SchemaTest::pendingTrackRatingAffectsAlbumAverage()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-pending-album-average-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const Track first = makeTrack(temp, "01.flac", 80);
    const Track second = makeTrack(temp, "02.flac", 40);
    NT_VERIFY2(database.upsertTrack(first), database.lastError());
    NT_VERIFY2(database.upsertTrack(second), database.lastError());
    NT_VERIFY2(database.setUserTrackRating(first.path, 20), database.lastError());
    NT_VERIFY2(database.setPendingTrackRatingWrite(first.path, 20, "pending"), database.lastError());

    std::vector<Album> albums = database.albumsForArtist("Album Artist");
    NT_COMPARE(albums.size(), std::size_t{1});
    NT_COMPARE(albums.front().effectiveRating0To100, 30);

    NT_VERIFY2(database.clearPendingTrackRatingWrite(first.path), database.lastError());
    albums = database.albumsForArtist("Album Artist");
    NT_COMPARE(albums.front().effectiveRating0To100, 60);
}

void SchemaTest::appSettingRoundTrips()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-setting-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    NT_COMPARE(database.setting("missing", "fallback"), std::string("fallback"));
    NT_VERIFY2(database.setSetting("trackTable.view", "{\"rowHeight\":24}"), database.lastError());
    NT_COMPARE(database.setting("trackTable.view"), std::string("{\"rowHeight\":24}"));
}

void SchemaTest::settingKeysUseLiteralPrefixes()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-setting-keys-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    NT_VERIFY2(database.setSetting("scrobble.destination.a.token", "a"), database.lastError());
    NT_VERIFY2(database.setSetting("scrobble.destination.b.token", "b"), database.lastError());
    NT_VERIFY2(database.setSetting("scrobble.destinations", "document"), database.lastError());
    NT_VERIFY2(database.setSetting("scrobble.destination_x.token", "underscore"), database.lastError());

    NT_COMPARE(database.settingKeys("scrobble.destination."),
        (std::vector<std::string>{"scrobble.destination.a.token",
                                  "scrobble.destination.b.token"}));

    NT_VERIFY2(database.setSetting("percent_%_token", "literal"), database.lastError());
    NT_VERIFY2(database.setSetting("percent_X_token", "wildcard"), database.lastError());
    NT_COMPARE(database.settingKeys("percent_%"), (std::vector<std::string>{"percent_%_token"}));

    NT_VERIFY2(database.setSetting("under__token", "literal"), database.lastError());
    NT_VERIFY2(database.setSetting("underX_token", "wildcard"), database.lastError());
    NT_COMPARE(database.settingKeys("under_"), (std::vector<std::string>{"under__token"}));
}

void SchemaTest::sourceRootsMatchWholeDiskAndLetterCase()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    for (const char *folder : {"Music/Album", "music/Album", "music_100%/Album", "musicX100Y/Album"}) {
        NT_VERIFY(mkpath(temp.filePath(folder)));
    }

    Database database(uniqueConn("schema-root-match-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    const auto insert = [&](const std::string &folder) {
        Track track = makeTrack(temp, "01.flac", -1);
        track.parentDir = temp.filePathString(folder);
        track.path = track.parentDir + "/01.flac";
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
        return track.path;
    };
    const std::string upper = insert("Music/Album");
    const std::string lower = insert("music/Album");
    const std::string wildcard = insert("music_100%/Album");
    insert("musicX100Y/Album");

    ScanRoot root;
    root.path = temp.filePathString("music");
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());
    const auto visible = [&] {
        std::vector<std::string> paths;
        for (const Track &track : database.allTracks()) paths.push_back(track.path);
        std::sort(paths.begin(), paths.end());
        return paths;
    };
    NT_COMPARE(visible(), std::vector<std::string>{lower});

    root = database.scanRoots().front();
    root.path = temp.filePathString("Music");
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());
    NT_COMPARE(visible(), std::vector<std::string>{upper});

    root.path = temp.filePathString("music_100%");
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());
    NT_COMPARE(visible(), std::vector<std::string>{wildcard});

    root.path = "/";
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());
    NT_COMPARE(database.scanRoots().front().path, std::string("/"));
    NT_COMPARE(visible().size(), std::size_t{4});
    NT_COMPARE(database.localLibraryDirectories(), std::vector<std::string>{"/"});
    const std::string top = "/" + temp.path().lexically_relative("/").begin()->string();
    NT_COMPARE(database.localLibraryDirectories("/"), std::vector<std::string>{top});
}

void SchemaTest::linkRootRoundTrips()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-link-root-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    LinkRoot root;
    root.name = "Writable mirror";
    root.sourcePrefix = "/gak/music";
    root.targetPrefix = "/gak/turak/music";
    root.priority = 100;
    root.readable = true;
    root.writable = true;
    NT_VERIFY2(database.saveLinkRoot(root), database.lastError());

    const std::vector<LinkRoot> roots = database.linkRoots();
    NT_COMPARE(roots.size(), std::size_t{1});
    NT_COMPARE(roots.front().name, std::string("Writable mirror"));
    NT_COMPARE(roots.front().sourcePrefix, std::string("/gak/music"));
    NT_COMPARE(roots.front().targetPrefix, std::string("/gak/turak/music"));
    NT_COMPARE(roots.front().priority, 100);
    NT_VERIFY(roots.front().readable);
    NT_VERIFY(roots.front().writable);
    NT_VERIFY(roots.front().enabled);
}

void SchemaTest::sourceRootRoundTrips()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    NT_VERIFY(mkpath(temp.filePath("music")));

    Database database(uniqueConn("schema-source-root-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    ScanRoot root;
    root.name = "Local Music";
    root.path = temp.filePathString("music/");
    root.scanEnabled = true;
    root.libraryEnabled = false;
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());

    std::vector<ScanRoot> roots = database.scanRoots();
    NT_COMPARE(roots.size(), std::size_t{1});
    NT_COMPARE(roots.front().name, std::string("Local Music"));
    NT_COMPARE(roots.front().path, cleanPath(temp.filePath("music")));
    NT_VERIFY(roots.front().scanEnabled);
    NT_VERIFY(!roots.front().libraryEnabled);

    root = roots.front();
    root.scanEnabled = false;
    root.libraryEnabled = true;
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());
    NT_VERIFY2(database.setScanRootLastScanned(root.id), database.lastError());

    roots = database.scanRoots();
    NT_COMPARE(roots.size(), std::size_t{1});
    NT_VERIFY(!roots.front().scanEnabled);
    NT_VERIFY(roots.front().libraryEnabled);
    NT_VERIFY(!roots.front().lastScannedAt.empty());

    NT_VERIFY2(database.removeScanRoot(roots.front().id), database.lastError());
    NT_VERIFY(database.scanRoots().empty());
}

void SchemaTest::sourceRootVisibilityFiltersLocalLibrary()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    NT_VERIFY(mkpath(temp.filePath("music/Artist/Album")));
    NT_VERIFY(mkpath(temp.filePath("other/Other/Album")));

    Database database(uniqueConn("schema-source-filter-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    Track visible = makeTrack(temp, "01.flac", 80);
    visible.path = temp.filePathString("music/Artist/Album/01.flac");
    visible.parentDir = temp.filePathString("music/Artist/Album");
    Track hidden = makeTrack(temp, "02.flac", 70);
    hidden.path = temp.filePathString("other/Other/Album/02.flac");
    hidden.parentDir = temp.filePathString("other/Other/Album");
    hidden.albumArtistName = "Other Artist";
    hidden.artistName = "Other Artist";

    NT_VERIFY2(database.upsertTrack(visible), database.lastError());
    NT_VERIFY2(database.upsertTrack(hidden), database.lastError());
    NT_COMPARE(database.albumArtists().size(), std::size_t{2});

    ScanRoot root;
    root.path = temp.filePathString("music");
    root.libraryEnabled = true;
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());

    std::vector<Artist> artists = database.albumArtists();
    NT_COMPARE(artists.size(), std::size_t{1});
    NT_COMPARE(artists.front().name, std::string("Album Artist"));
    NT_COMPARE(database.tracksForArtist("Album Artist").size(), std::size_t{1});
    NT_VERIFY(database.tracksForArtist("Other Artist").empty());
    NT_COMPARE(database.searchTracksLike("flac").size(), std::size_t{1});
    NT_VERIFY(database.searchTracksLike("Other Artist").empty());

    std::vector<ScanRoot> roots = database.scanRoots();
    roots.front().libraryEnabled = false;
    NT_VERIFY2(database.saveScanRoot(roots.front()), database.lastError());
    NT_VERIFY(database.albumArtists().empty());

    roots = database.scanRoots();
    roots.front().libraryEnabled = true;
    NT_VERIFY2(database.saveScanRoot(roots.front()), database.lastError());
    const auto topDirs = database.localLibraryDirectories();
    NT_COMPARE(topDirs.at(0), cleanPath(temp.filePath("music")));
    const auto subDirs = database.localLibraryDirectories(temp.filePathString("music"));
    NT_COMPARE(subDirs.at(0), cleanPath(temp.filePath("music/Artist")));
}

void SchemaTest::excludedFoldersStayOutOfPicksAndCounts()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    NT_VERIFY(mkpath(temp.filePath("music/keep")));
    NT_VERIFY(mkpath(temp.filePath("music/skip")));

    Database database(uniqueConn("schema-excluded-picks-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    ScanRoot root;
    root.path = temp.filePathString("music");
    NT_VERIFY2(database.saveScanRoot(root), database.lastError());

    MetadataBlob::FullMetadata meta;
    meta.tags["GENRE"] = {"Ambient"};
    const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
    const auto insert = [&](const std::string &folder, const std::string &filename, const std::string &artist) {
        Track track = makeTrack(temp, filename, -1);
        track.parentDir = temp.filePathString("music/" + folder);
        track.path = track.parentDir + "/" + filename;
        track.artistName = artist;
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
        return track.path;
    };
    const std::string kept = insert("keep", "01.flac", "Kept Artist");
    const std::string skipped = insert("skip", "02.flac", "Skipped Artist");

    const std::string genre = GenreTags::folded("Ambient");
    const auto expectCount = [&](std::size_t expected) {
        int tagged = 0;
        std::vector<RadioCandidateRow> rows;
        NT_COMPARE(database.randomTracks(10).size(), expected);
        NT_COMPARE(database.radioCandidates({genre}).size(), expected);
        NT_COMPARE(database.radioFallbackCandidates().size(), expected);
        NT_COMPARE(database.radioCandidatesForPaths({kept, skipped}).size(), expected);
        NT_VERIFY(database.libraryRadioRows(&rows, nullptr));
        NT_COMPARE(rows.size(), expected);
        NT_COMPARE(database.genreTrackCounts(&tagged)[genre], static_cast<int>(expected));
        NT_COMPARE(tagged, static_cast<int>(expected));
        NT_COMPARE(database.genreCountsForArtist("Album Artist").at(0).second, static_cast<int>(expected));
        NT_COMPARE(database.sampleArtistsForGenre(genre).size(), expected);
        NT_COMPARE(database.searchTracksLike("Artist").size(), expected);
    };
    expectCount(2);
    NT_VERIFY(database.setSetting("scan.excludedDirectories", "[\"skip\"]"));
    expectCount(1);
    NT_COMPARE(database.randomTracks(10).front().path, kept);
    // The listener can still queue the song itself.
    NT_COMPARE(database.trackForPath(skipped).path, skipped);
    NT_COMPARE(database.tracksForPaths({skipped}).front().path, skipped);
    NT_COMPARE(database.trackMatchRows().size(), std::size_t{2});

    NT_VERIFY(database.setSetting("scan.excludedDirectories", "[]"));
    expectCount(2);
    NT_COMPARE(database.markTracksMissing({skipped}), 1);
    NT_COMPARE(database.genreTrackCounts()[genre], 1);
    NT_COMPARE(database.sampleArtistsForGenre(genre).size(), std::size_t{1});
}

void SchemaTest::mpdTracksRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-mpd-track-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const std::int64_t sourceId = database.upsertMediaSource("mpd",
        "local",
        "/gak/music",
        "/home/example/.config/mpd/mpd.conf");
    NT_VERIFY2(sourceId > 0, database.lastError());

    MpdTrack track;
    track.uri = "Artist/Album/01.flac";
    track.title = "Track";
    track.artistName = "Artist";
    track.albumArtistName = "Album Artist";
    track.albumTitle = "Album";
    track.trackNumber = 1;
    track.durationMs = 123000;
    track.musicBrainz.recordingId = "recording-id";
    NT_VERIFY2(database.upsertMpdTrack(sourceId, track), database.lastError());
    NT_COMPARE(database.mpdTrackCount(sourceId), 1);
    NT_COMPARE(database.mpdSourceId(), sourceId);

    const std::vector<Artist> artists = database.mpdAlbumArtists();
    NT_COMPARE(artists.size(), std::size_t{1});
    NT_COMPARE(artists.front().name, std::string("Album Artist"));
    NT_COMPARE(artists.front().albumCount, 1);

    const std::vector<Album> albums = database.mpdAlbumsForArtist("Album Artist", "/gak/music");
    NT_COMPARE(albums.size(), std::size_t{1});
    NT_COMPARE(albums.front().title, std::string("Album"));
    NT_COMPARE(albums.front().representativeDir, std::string("/gak/music/Artist/Album"));

    const std::vector<Track> tracks = database.mpdTracksForArtist("Album Artist", "/gak/music");
    NT_COMPARE(tracks.size(), std::size_t{1});
    NT_COMPARE(tracks.front().path, std::string("/gak/music/Artist/Album/01.flac"));
    NT_COMPARE(tracks.front().title, std::string("Track"));
    NT_COMPARE(tracks.front().durationMs, std::int64_t{123000});

    track.title = "Updated Track";
    NT_VERIFY2(database.upsertMpdTrack(sourceId, track), database.lastError());
    NT_COMPARE(database.mpdTrackCount(sourceId), 1);
    NT_VERIFY2(database.clearMpdTracksForSource(sourceId), database.lastError());
    NT_COMPARE(database.mpdTrackCount(sourceId), 0);
}

// Claim: connections that open the same new or older library together all
// succeed, because one migrates it while the others wait. Rejects an opener
// that finds the write lock taken and gives up at once.
void SchemaTest::concurrentOpenersShareOneMigration()
{
    const auto openTogether = [](const auto &open) {
        std::vector<std::string> errors(6);
        std::vector<std::thread> threads;
        for (std::string &error : errors) {
            threads.emplace_back([&open, &error] {
                muzaiten::native::EventLoop loop;
                muzaiten::native::EventLoopScope scope(&loop);
                error = open();
            });
        }
        for (std::thread &thread : threads) thread.join();
        std::erase(errors, std::string());
        return errors;
    };
    for (int round = 0; round < 10; ++round) {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        const std::string path = temp.filePathString("library.sqlite");
        const auto openLibrary = [&] {
            Database database(uniqueConn("schema-together-"));
            return database.open(path) ? std::string() : database.lastError();
        };
        NT_COMPARE(openTogether(openLibrary), std::vector<std::string>{});

        auto raw = muzaiten::native::SqliteDb::open(std::filesystem::path(path));
        NT_VERIFY(raw.has_value());
        NT_VERIFY(raw->exec("DELETE FROM schema_migrations WHERE version BETWEEN 11 AND 19").has_value());
        raw->close();
        NT_COMPARE(openTogether(openLibrary), std::vector<std::string>{});

        const std::string settingsPath = temp.filePathString("state.sqlite");
        NT_COMPARE(openTogether([&] {
            const SettingsStore::PreparedOpen opened = SettingsStore::openStorage(settingsPath);
            return opened.ready ? std::string() : "not ready: " + opened.lastError;
        }), std::vector<std::string>{});
    }
}

void SchemaTest::enumeratedPlaceholdersStayIsolatedUntilScanned()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Database database(uniqueConn("schema-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    const Track full = makeTrack(temp, "01 Song.flac", 80);
    Track placeholder;
    placeholder.path = full.path;
    placeholder.parentDir = full.parentDir;
    placeholder.filename = full.filename;
    placeholder.title = full.filename;
    placeholder.fileSize = 111;
    placeholder.fileMtime = 222;

    NT_VERIFY2(database.insertEnumeratedPlaceholders({placeholder}), database.lastError());

    // Visible in the directory/file view...
    const std::vector<Track> dirTracks = database.tracksForDirectory(full.parentDir);
    NT_COMPARE(dirTracks.size(), std::size_t{1});
    NT_COMPARE(dirTracks.front().path, full.path);
    // ...but isolated from the artist/album browse and the search index.
    NT_VERIFY(database.albumArtists().empty());
    NT_VERIFY(database.tracksForArtist("Album Artist").empty());
    NT_VERIFY(database.allTracksForSearch().empty());

    // A successful read of a root without tracks is a valid empty map.
    const auto emptyRoot = database.trackFingerprints(temp.filePathString("elsewhere"));
    NT_VERIFY(emptyRoot.has_value());
    NT_VERIFY(emptyRoot->empty());

    // The rescan diff must re-queue an enumerated-only placeholder.
    auto fingerprints = database.trackFingerprints();
    NT_VERIFY(fingerprints.has_value());
    NT_VERIFY(fingerprints->contains(full.path));
    NT_VERIFY(!fingerprints->at(full.path).metadataScanned);

    // The metadata pass upserts full tags and flips the row to scanned.
    NT_VERIFY2(database.upsertTrack(full), database.lastError());
    NT_COMPARE(database.albumArtists().size(), std::size_t{1});
    NT_COMPARE(database.tracksForArtist("Album Artist").size(), std::size_t{1});
    fingerprints = database.trackFingerprints();
    NT_VERIFY(fingerprints->at(full.path).metadataScanned);

    // A late placeholder for an already-scanned path must not reset it (DO NOTHING).
    NT_VERIFY2(database.insertEnumeratedPlaceholders({placeholder}), database.lastError());
    NT_COMPARE(database.albumArtists().size(), std::size_t{1});
    fingerprints = database.trackFingerprints();
    NT_VERIFY(fingerprints->at(full.path).metadataScanned);

    // A failed read is reported, not mistaken for an empty root.
    NT_VERIFY(database.sqliteDb().exec("ALTER TABLE tracks RENAME COLUMN metadata_scanned TO metadata_scanned_fault").has_value());
    fingerprints = database.trackFingerprints();
    NT_VERIFY(!fingerprints.has_value());
    NT_VERIFY2(fingerprints.error().find("metadata_scanned") != std::string::npos, fingerprints.error());
}

void SchemaTest::trackFingerprintsRejectsLateFetchError_data()
{
    nt::addRow("all-tracks", false);
    nt::addRow("root-prefix", true);
}

void SchemaTest::trackFingerprintsRejectsLateFetchError()
{
    const bool scoped = nt::fetch<bool>();
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Database database(uniqueConn("fingerprint-cursor-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    const std::filesystem::path root = temp.filePath("music_%");
    const std::string rootStr = root.string();
    const std::string prefix = scoped ? rootStr : std::string();
    const auto empty = database.trackFingerprints(prefix);
    NT_VERIFY(empty.has_value());
    NT_VERIFY(empty->empty());

    Track first = makeTrack(temp, "first.wav", 0);
    first.path = (root / first.filename).string();
    first.parentDir = rootStr;
    Track late = first;
    late.filename = "late.wav";
    late.path = (root / "late.wav").string();
    late.fileMtime = 30;
    late.fileSize = 40;
    NT_VERIFY2(database.upsertTrack(first), database.lastError());
    NT_VERIFY2(database.upsertTrack(late), database.lastError());
    const auto complete = database.trackFingerprints(prefix);
    NT_VERIFY(complete.has_value());
    NT_COMPARE(complete->size(), std::size_t{2});
    for (const Track &track : {first, late}) {
        NT_VERIFY(complete->contains(track.path));
        NT_COMPARE(complete->at(track.path).mtime, track.fileMtime);
        NT_COMPARE(complete->at(track.path).size, track.fileSize);
        NT_VERIFY(complete->at(track.path).metadataScanned);
    }

    auto &connection = database.sqliteDb();
    const std::string fixtureError = nt::FingerprintCursorFixture::install(connection);
    NT_VERIFY2(fixtureError.empty(), fixtureError);
    {
        auto count = connection.prepare("SELECT COUNT(*) FROM tracks");
        NT_VERIFY(count.has_value());
        auto row = count->step();
        NT_VERIFY(row.has_value() && *row);
        NT_COMPARE(count->columnInt(0), 2);
    }

    std::string terminalErrorText;
    {
        auto query = connection.prepare(scoped
            ? "SELECT path, file_mtime, file_size, metadata_scanned FROM tracks WHERE path = ? OR path LIKE ? ESCAPE '\\'"
            : "SELECT path, file_mtime, file_size, metadata_scanned FROM tracks");
        NT_VERIFY(query.has_value());
        if (scoped) {
            query->bind(1, std::string_view(rootStr));
            const std::string escaped = SqlUtil::likeEscaped(rootStr) + "/%";
            query->bind(2, std::string_view(escaped));
        }
        auto row1 = query->step();
        NT_VERIFY(row1.has_value() && *row1);
        NT_COMPARE(query->columnText(0), first.path);
        NT_COMPARE(query->columnInt64(1), first.fileMtime);
        auto row2 = query->step();
        NT_VERIFY(!row2.has_value());
        NT_COMPARE(query->lastErrorCode(), 1);
        terminalErrorText = row2.error();
        NT_VERIFY2(terminalErrorText.find("integer overflow") != std::string::npos, terminalErrorText);
    }

    // Scope filters exclude the faulty row before its expression is evaluated.
    const auto emptyRoot = database.trackFingerprints(temp.filePathString("elsewhere"));
    NT_VERIFY(emptyRoot.has_value());
    NT_VERIFY(emptyRoot->empty());
    const auto firstOnly = database.trackFingerprints(first.path);
    NT_VERIFY(firstOnly.has_value());
    NT_COMPARE(firstOnly->size(), std::size_t{1});
    NT_COMPARE(firstOnly->at(first.path).mtime, first.fileMtime);

    const auto failed = database.trackFingerprints(prefix);
    NT_VERIFY2(!failed.has_value(), "A terminal fetch error must not return a partial fingerprint map");
    NT_COMPARE(failed.error(), terminalErrorText);

    NT_VERIFY(connection.exec("DROP VIEW temp.tracks").has_value());
    const auto recovered = database.trackFingerprints(prefix);
    NT_VERIFY(recovered.has_value());
    NT_COMPARE(recovered->size(), complete->size());
    NT_COMPARE(recovered->at(late.path).mtime, late.fileMtime);
}

void SchemaTest::guessedPlaceholdersFollowVisibilitySetting()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Database database(uniqueConn("schema-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    // A path-guessed placeholder: enumerated-only (metadata_scanned=0) but carrying
    // a guessed album_artist_name.
    Track guessed;
    guessed.path = temp.filePathString("Guessed Artist/Guessed Album/01 Song.flac");
    guessed.parentDir = temp.filePathString("Guessed Artist/Guessed Album");
    guessed.filename = "01 Song.flac";
    guessed.title = "Song";
    guessed.artistName = "Guessed Artist";
    guessed.albumArtistName = "Guessed Artist";
    guessed.albumTitle = "Guessed Album";
    guessed.trackNumber = 1;
    guessed.fileSize = 1;
    guessed.fileMtime = 1;
    NT_VERIFY2(database.insertEnumeratedPlaceholders({guessed}), database.lastError());

    // A blank placeholder (no guessed artist) must never appear in the browse.
    Track blank;
    blank.path = temp.filePathString("loose/track.flac");
    blank.parentDir = temp.filePathString("loose");
    blank.filename = "track.flac";
    blank.title = "track";
    blank.fileSize = 1;
    blank.fileMtime = 1;
    NT_VERIFY2(database.insertEnumeratedPlaceholders({blank}), database.lastError());

    // Setting off (default): guessed rows are hidden from the artist/album browse.
    NT_VERIFY(database.albumArtists().empty());

    // Setting on: the guessed row shows (the blank one still does not).
    database.setGuessedPlaceholdersVisible(true);
    const std::vector<Artist> artists = database.albumArtists();
    NT_COMPARE(artists.size(), std::size_t{1});
    NT_COMPARE(artists.front().name, std::string("Guessed Artist"));
    NT_COMPARE(database.tracksForArtist("Guessed Artist").size(), std::size_t{1});

    // Back off: hidden again.
    database.setGuessedPlaceholdersVisible(false);
    NT_VERIFY(database.albumArtists().empty());
}

void SchemaTest::searchRevisionTracksRelevantFields()
{
    nt::TempDir temp;
    Database db(nt::randomUuid());
    NT_VERIFY(db.open(temp.filePathString("library.sqlite")));
    auto track = makeTrack(temp, "one.flac", 80);
    NT_VERIFY(db.upsertTrack(track));
    auto previous = db.searchContentState().revision;
    NT_VERIFY(previous > 0);
    NT_VERIFY(db.setSetting("playback.volume", "0.5"));
    NT_VERIFY(db.upsertTrack(track));
    NT_COMPARE(db.searchContentState().revision, previous);
    track.title = "Changed without changing mtime";
    NT_VERIFY(db.upsertTrack(track));
    NT_VERIFY(db.searchContentState().revision > previous);
    previous = db.searchContentState().revision;
    NT_VERIFY(db.setUserTrackRating(track.path, 30));
    NT_VERIFY(db.setPendingTrackRatingWrite(track.path, 30, "pending"));
    NT_VERIFY(db.searchContentState().revision > previous);
    previous = db.searchContentState().revision;
    NT_VERIFY(db.setPendingTrackRatingWrite(track.path, 30, "pending", "bookkeeping"));
    NT_COMPARE(db.searchContentState().revision, previous);
    ScanRoot root;
    root.path = temp.pathString();
    NT_VERIFY(db.saveScanRoot(root));
    root = db.scanRoots().front();
    previous = db.searchContentState().revision;
    root.name = "Renamed";
    root.scanEnabled = !root.scanEnabled;
    NT_VERIFY(db.saveScanRoot(root));
    NT_COMPARE(db.searchContentState().revision, previous);
    root.libraryEnabled = !root.libraryEnabled;
    NT_VERIFY(db.saveScanRoot(root));
    NT_VERIFY(db.searchContentState().revision > previous);
}

void SchemaTest::searchRevisionSnapshotsAndRollback()
{
    nt::TempDir temp;
    const std::string path = temp.filePathString("library.sqlite");
    Database writer(nt::randomUuid()), reader(nt::randomUuid());
    NT_VERIFY(writer.open(path));
    auto track = makeTrack(temp, "one.flac", 80);
    track.title = "Original";
    NT_VERIFY(writer.upsertTrack(track));
    const auto source = writer.upsertMediaSource("mpd", "fixture", {}, {});
    MpdTrack mpd;
    mpd.uri = "remote.flac";
    mpd.title = "Remote original";
    NT_VERIFY(writer.upsertMpdTrack(source, mpd));
    NT_VERIFY(reader.open(path));
    NT_VERIFY(reader.beginTransaction());
    const auto original = Search::IndexCache::currentSignature(reader);
    NT_VERIFY(writer.beginTransaction());
    track.title = "Changed";
    NT_VERIFY(writer.upsertTrack(track));
    NT_VERIFY(writer.rollbackTransaction());
    NT_VERIFY(Search::IndexCache::currentSignature(writer) == original);
    NT_VERIFY(writer.beginTransaction());
    NT_VERIFY(writer.upsertTrack(track));
    mpd.title = "Remote changed";
    NT_VERIFY(writer.upsertMpdTrack(source, mpd));
    NT_VERIFY(writer.commitTransaction());
    NT_VERIFY(Search::IndexCache::currentSignature(reader) == original);
    auto cursor = reader.beginTrackSearchStream();
    std::vector<Search::SearchRecord> batch;
    std::vector<std::string> titles;
    while (cursor->nextBatch(1, batch)) {
        for (const auto &record : batch) titles.push_back(record.title);
    }
    NT_VERIFY(cursor->lastError().empty());
    NT_COMPARE(titles, (std::vector<std::string>{"Original", "Remote original"}));
    cursor.reset();
    NT_VERIFY(reader.rollbackTransaction());
    NT_VERIFY(Search::IndexCache::currentSignature(reader) != original);
    NT_COMPARE(reader.mpdTrackCount(source), 1);
}

void SchemaTest::missingSearchTriggerInvalidatesIdentity()
{
    nt::TempDir temp;
    const std::string path = temp.filePathString("library.sqlite");
    Database db(nt::randomUuid());
    NT_VERIFY(db.open(path));
    const auto identity = db.searchContentState().databaseId;
    NT_VERIFY(db.sqliteDb().exec("DROP TRIGGER search_revision_tracks_update").has_value());
    Database reopened(nt::randomUuid());
    NT_VERIFY(reopened.open(path));
    NT_VERIFY(reopened.searchContentState().databaseId != identity);
}

void SchemaTest::searchCacheRoundTrips()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Database database(uniqueConn("schema-cache-rt-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    Track track = makeTrack(temp, "01.flac", 80);
    track.title = "三線の花";
    track.titleSort = "Sanshin no Hana";
    NT_VERIFY2(database.upsertTrack(track), database.lastError());

    const std::vector<Search::SearchRecord> records = database.allTracksForSearch();
    NT_COMPARE(records.size(), std::size_t{1});
    const Search::CacheSignature sig = Search::IndexCache::currentSignature(database);

    const std::string path = temp.filePathString("idx.cache");
    NT_VERIFY(Search::IndexCache::write(path, sig, records));

    const Search::IndexCache::Loaded loaded = Search::IndexCache::read(path);
    NT_VERIFY(loaded.ok);
    NT_VERIFY(loaded.signature == sig);
    NT_COMPARE(loaded.records.size(), std::size_t{1});
    // Folded norms survive the round-trip (so the romaji match still works).
    NT_COMPARE(loaded.records.front().path, records.front().path);
    NT_COMPARE(loaded.records.front().title, records.front().title);
    NT_COMPARE(loaded.records.front().normTitle, records.front().normTitle);
    NT_VERIFY(loaded.records.front().normTitle.find("sanshin") != std::string::npos);
}

void SchemaTest::searchCacheSignatureDetectsChange()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Database database(uniqueConn("schema-cache-sig-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    NT_VERIFY2(database.upsertTrack(makeTrack(temp, "01.flac", 80)), database.lastError());
    const Search::CacheSignature before = Search::IndexCache::currentSignature(database);

    // Adding a track must change the signature (count moves), so a stale cache
    // is detected and rebuilt.
    NT_VERIFY2(database.upsertTrack(makeTrack(temp, "02.flac", 60)), database.lastError());
    const Search::CacheSignature after = Search::IndexCache::currentSignature(database);
    NT_VERIFY(!(before == after));

    // A read whose stored signature no longer matches the current one is stale.
    const std::string path = temp.filePathString("idx.cache");
    NT_VERIFY(Search::IndexCache::write(path, before, database.allTracksForSearch()));
    const Search::IndexCache::Loaded loaded = Search::IndexCache::read(path);
    NT_VERIFY(loaded.ok);
    NT_VERIFY(!(loaded.signature == after)); // detected as stale vs current
}

void SchemaTest::trackGenresPopulatedOnUpsert()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-genre-upsert-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    Track track = makeTrack(temp, "01.flac", 80);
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
    NT_VERIFY2(database.upsertTrack(track), database.lastError());

    std::vector<std::string> genres = database.genresForTrack(track.path);
    NT_COMPARE(genres.size(), std::size_t{4});
    auto hasGenre = [&](const char *g) {
        return std::find(genres.begin(), genres.end(), g) != genres.end();
    };
    // "Dream Pop" (first-seen casing) wins over the later lowercase duplicate.
    NT_VERIFY(hasGenre("Dream Pop"));
    NT_VERIFY(!hasGenre("dream pop"));
    NT_VERIFY(hasGenre("Shoegaze"));
    NT_VERIFY(hasGenre("Rock"));
    NT_VERIFY(hasGenre("Post-Rock"));

    // Re-upserting the same path with a different GENRE tag must replace, not
    // merge with, the previous genre set (delete-then-insert).
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    NT_VERIFY2(database.upsertTrack(track), database.lastError());
    genres = database.genresForTrack(track.path);
    NT_COMPARE(genres, (std::vector<std::string>{"Ambient"}));
}

void SchemaTest::radioCandidatesSampleLargeGenres()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-genre-sample-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    MetadataBlob::FullMetadata meta;
    meta.tags["GENRE"] = {"Ambient", "Drone"};
    const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
    std::vector<std::string> paths;
    for (int i = 0; i < 20; ++i) {
        char name[16];
        std::snprintf(name, sizeof(name), "%02d.flac", i);
        Track track = makeTrack(temp, name, -1);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
        paths.push_back(track.path);
    }

    // Below the limit every match comes back, in library order.
    const std::string genre = GenreTags::folded("Ambient");
    std::vector<std::string> all;
    for (const RadioCandidateRow &row : database.radioCandidates({genre}, 20)) all.push_back(row.path);
    NT_COMPARE(all, paths);

    // Above it, repeated reads reach songs beyond the first ones scanned.
    // A read misses the later half with probability below 0.02.
    std::unordered_set<std::string> seen;
    for (int read = 0; read < 40; ++read) {
        const auto rows = database.radioCandidates({genre}, 5);
        NT_COMPARE(rows.size(), std::size_t{5});
        for (const RadioCandidateRow &row : rows) {
            NT_COMPARE(row.genresFolded.size(), std::size_t{2});
            NT_VERIFY(seen.contains(row.path) || std::ranges::contains(paths, row.path));
            seen.insert(row.path);
        }
    }
    NT_VERIFY2(std::any_of(paths.begin() + 10, paths.end(), [&](const std::string &path) { return seen.contains(path); }),
               "only the first songs scanned were offered");
}

void SchemaTest::trackGenresBackfillOnceFromBlobs()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    const std::filesystem::path dbPath = temp.filePath("library.sqlite");
    const std::string connectionName = uniqueConn("schema-genre-backfill-");

    Track track = makeTrack(temp, "01.flac", 80);
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }

    {
        Database database(connectionName);
        NT_VERIFY2(database.open(dbPath.string()), database.lastError());
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
        NT_COMPARE(database.genresForTrack(track.path), (std::vector<std::string>{"Ambient"}));
    }

    // Simulate a pre-migration-10 database: wipe the genre rows and the
    // version-10 marker, then reopen. The backfill guard should fire once
    // and repopulate track_genres from the blob already stored in the DB.
    {
        auto raw = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(raw.has_value());
        NT_VERIFY(raw->exec("DELETE FROM track_genres").has_value());
        NT_VERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 10").has_value());
    }

    {
        Database database(connectionName);
        NT_VERIFY2(database.open(dbPath.string()), database.lastError());
        NT_COMPARE(database.genresForTrack(track.path), (std::vector<std::string>{"Ambient"}));
    }

    // Now delete only the track_genres rows but leave the version-10 marker in
    // place: the guard must hold, so reopening must not repopulate.
    {
        auto raw = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(raw.has_value());
        NT_VERIFY(raw->exec("DELETE FROM track_genres").has_value());
    }

    {
        Database database(connectionName);
        NT_VERIFY2(database.open(dbPath.string()), database.lastError());
        NT_VERIFY(database.genresForTrack(track.path).empty());
    }
}

void SchemaTest::trackGenresCascadeOnTrackDelete()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Database database(uniqueConn("schema-genre-cascade-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    Track track = makeTrack(temp, "01.flac", 80);
    {
        MetadataBlob::FullMetadata meta;
        meta.tags.emplace("GENRE", std::vector<std::string>{"Ambient"});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    NT_VERIFY2(database.upsertTrack(track), database.lastError());
    NT_COMPARE(database.genresForTrack(track.path), (std::vector<std::string>{"Ambient"}));

    {
        auto deleteTrack = database.sqliteDb().prepare("DELETE FROM tracks WHERE path = ?");
        NT_VERIFY(deleteTrack.has_value());
        deleteTrack->bind(1, std::string_view(track.path));
        NT_VERIFY(deleteTrack->exec().has_value());
    }

    NT_VERIFY(database.genresForTrack(track.path).empty());

    {
        auto countQuery = database.sqliteDb().prepare("SELECT COUNT(*) FROM track_genres");
        NT_VERIFY(countQuery.has_value());
        auto row = countQuery->step();
        NT_VERIFY(row.has_value() && *row);
        NT_COMPARE(countQuery->columnInt(0), 0);
    }
}

void SchemaTest::genreAliasesRoundTripAndMigrationIsIdempotent()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Database database(uniqueConn("schema-genre-alias-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    std::unordered_map<std::string, std::string> aliases = database.genreAliases();
    NT_COMPARE(aliases.at("clássica"), std::string("classical"));
    NT_COMPARE(aliases.at("classique"), std::string("classical"));

    NT_VERIFY2(database.setGenreAlias("  Électro  ", " Electronic "), database.lastError());
    aliases = database.genreAliases();
    NT_COMPARE(aliases.at("électro"), std::string("electronic"));

    NT_VERIFY2(database.removeGenreAlias("Électro"), database.lastError());
    aliases = database.genreAliases();
    NT_VERIFY(!aliases.contains("électro"));

    NT_VERIFY2(database.migrate(), database.lastError());
    aliases = database.genreAliases();
    NT_COMPARE(aliases.at("clássica"), std::string("classical"));
    NT_COMPARE(aliases.at("classique"), std::string("classical"));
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
    NT_COMPARE(genres.size(), std::size_t{7});
    auto has = [&](const char *name) {
        return std::find(genres.begin(), genres.end(), name) != genres.end();
    };
    NT_VERIFY(has("Dream Pop"));
    NT_VERIFY(has("Shoegaze"));
    NT_VERIFY(has("Rock"));
    NT_VERIFY(has("Post-Rock"));
    NT_VERIFY(has("Ambient"));
    NT_VERIFY(has("Noise"));
    NT_VERIFY(has("Drone"));

    NT_COMPARE(GenreTags::folded("  Dream   Pop "), std::string("dream pop"));
    NT_VERIFY(GenreTags::folded("   ").empty());

    NT_VERIFY(GenreTags::fromMetadata(MetadataBlob::FullMetadata{}).empty());
}

void SchemaTest::contentGroupPinsRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-content-group-pins-test-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());

    NT_COMPARE(database.contentGroupPin(42), std::string());
    NT_VERIFY(database.contentGroupPins().empty());
    NT_VERIFY2(database.setContentGroupPin(42, "/music/best.flac"), database.lastError());
    NT_COMPARE(database.contentGroupPin(42), std::string("/music/best.flac"));
    const auto pins = database.contentGroupPins();
    NT_COMPARE(pins.at(42), std::string("/music/best.flac"));
    NT_VERIFY2(database.setContentGroupPin(42, "/music/pinned.dsf"), database.lastError());
    NT_COMPARE(database.contentGroupPin(42), std::string("/music/pinned.dsf"));
    NT_VERIFY2(database.removeContentGroupPin(42), database.lastError());
    NT_COMPARE(database.contentGroupPin(42), std::string());
}

void SchemaTest::radioYearFallsBackToTheReleaseDate()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    Database database(uniqueConn("schema-radio-year-"));
    NT_VERIFY2(database.open(temp.filePathString("library.sqlite")), database.lastError());
    const auto yearFor = [&](const std::string &originalDate, const std::string &date) {
        Track track = makeTrack(temp, "01.flac", -1);
        track.originalDate = originalDate;
        track.date = date;
        NT_VERIFY2(database.upsertTrack(track), database.lastError());
        const auto rows = database.radioCandidatesForPaths({track.path});
        return rows.size() == 1 ? rows.front().year : -1;
    };
    NT_COMPARE(yearFor("1972-05-01", "2004"), 1972);
    NT_COMPARE(yearFor("", "2004"), 2004);
    NT_COMPARE(yearFor("0000", "2004"), 2004);
    NT_COMPARE(yearFor("ca. 1972", "2004-03"), 2004);
    NT_COMPARE(yearFor("unknown", ""), 0);
}

NT_MAIN(SchemaTest)
