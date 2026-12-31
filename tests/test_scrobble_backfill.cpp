#include "NativeRuntimeFixture.h"
#include "NativeSockets.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/StoreFile.h"
#include "db/Database.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/ReaderRules.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "runtime/AnalysisService.h"
#include "scrobble/BackfillParse.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/ScrobbleBackfill.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/stat.h>

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};

using ImportedListen = ListenHistoryStore::ImportedListen;
using PlaycountBaseline = ListenHistoryStore::PlaycountBaseline;
using LibraryIndex = ScrobbleBackfill::LibraryIndex;
namespace domain = muzaiten::domain;
namespace musicdata = muzaiten::musicdata;
namespace native = muzaiten::native;
using native::Json;

namespace {

ImportedListen makeImported(std::int64_t ts, const std::string &artist, const std::string &title)
{
    ImportedListen row;
    row.source = ListenHistoryStore::ListenBrainz;
    row.listenedAtSecs = ts;
    row.artist = artist;
    row.title = title;
    return row;
}

constexpr std::int64_t collisionTime = 1700000000;

Json providerRow(std::string_view id, std::int64_t time, std::string_view msid = "same-recording",
                 int inserted = 1)
{
    Json row = Json::object({
        {"listened_at", time},
        {"recording_msid", std::string(msid)},
        {"inserted_at", inserted},
        {"track_metadata", Json::object({
            {"artist_name", "Fixture artist"},
            {"track_name", "Fixture track"},
            {"release_name", "Fixture release"},
            {"additional_info", Json::object({{"token", "discard-this"}})},
        })},
    });
    if (!id.empty()) row["listen_id"] = std::string(id);
    return row;
}

std::int64_t extractMaxTs(std::string_view requestLine)
{
    const auto parts = native::split(requestLine, ' ', true);
    if (parts.size() < 2) return 0;
    const std::string_view target = parts[1];
    const auto qPos = target.find('?');
    if (qPos == std::string_view::npos) return 0;
    const std::string_view query = target.substr(qPos + 1);
    for (std::string_view param : native::split(query, '&', false)) {
        if (native::startsWith(param, "max_ts=")) {
            const std::string_view val = param.substr(7);
            std::int64_t parsed = 0;
            const auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), parsed);
            if (ec == std::errc{} && ptr == val.data() + val.size()) return parsed;
        }
    }
    return 0;
}

struct ListenPages {
    std::string account = "first-account";
    bool reverse = false;
    std::vector<std::int64_t> cursors;
    int outbound = 0;

    std::string answer(std::string_view request)
    {
        if (native::startsWith(request, "POST ")) {
            ++outbound;
            return "{}";
        }
        if (request.find("/validate-token") != std::string_view::npos) {
            return native::dumpJson(Json::object({{"valid", true}, {"user_name", account}}));
        }
        if (request.find("/listen-count") != std::string_view::npos) {
            return R"({"payload":{"count":102}})";
        }
        if (request.find("/lastfm") != std::string_view::npos) {
            return R"({"toptracks":{"@attr":{"page":"1","totalPages":"1"},"track":[
                {"name":"Fixture track","artist":{"name":"Fixture artist"},"playcount":"7"}]}})";
        }
        const std::int64_t cursor = extractMaxTs(request);
        cursors.push_back(cursor);

        const Json alpha = providerRow("alpha", collisionTime);
        Json beta = providerRow("beta", collisionTime);
        beta["track_metadata"]["mbid_mapping"] = Json::object({{"recording_mbid", nullptr}});
        const Json anonymous = providerRow({}, collisionTime);
        const Json otherRecording = providerRow({}, collisionTime, "other-recording");
        Json ambiguous = providerRow({}, collisionTime);
        ambiguous.erase("recording_msid");
        ambiguous.erase("inserted_at");
        std::vector<Json> rows;
        if (cursor == 0 && account == "first-account") {
            for (int n = 0; n < 94; ++n)
                rows.push_back(providerRow("f" + std::to_string(n), collisionTime + 10));
            rows.push_back(alpha);
            rows.push_back(beta);
            rows.push_back(anonymous);
            rows.push_back(anonymous);
            rows.push_back(otherRecording);
            rows.push_back(ambiguous);
            if (reverse) std::ranges::reverse(rows);
        } else if (cursor == collisionTime + 1) {
            // The provider may repeat an explicit ID with changed metadata.
            Json changedBeta = beta;
            changedBeta["track_metadata"] = Json::object({
                {"artist_name", "Fixture artist"},
                {"track_name", "Updated title"},
            });
            Json otherInsertion = anonymous;
            otherInsertion["inserted_at"] = 2.5;
            rows = {otherRecording, beta, anonymous, changedBeta, alpha, ambiguous,
                    otherInsertion, providerRow("older", collisionTime - 1)};
        } else if (cursor == 0) {
            rows = {alpha};
        }
        Json array = Json::array();
        for (const auto &row : rows) array.push_back(row);
        return native::dumpJson(Json::object({{"payload", Json::object({{"listens", std::move(array)}})}}));
    }
};

bool seedHistoricalImport(const std::filesystem::path &file)
{
    const char *contractEnv = std::getenv("MUZAITEN_BACKFILL_CONTRACT");
    const std::string contract = contractEnv != nullptr ? std::string(contractEnv) : std::string{};
    const auto tar = nt::runProcess("tar", {"-xOf", contract, "profiles/org.muzaiten/muzaiten-schema8.sql"}, 5000);
    if (!tar.ok()) {
        std::fprintf(stderr, "Cannot read pinned History 8 fixture: %s\n", tar.stderrData.c_str());
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec) return false;
    auto db = native::SqliteDb::open(file);
    if (!db) return false;
    for (std::string_view statement : native::split(tar.stdoutData, ';', false)) {
        const std::string_view trimmed = native::trim(statement);
        if (!trimmed.empty() && !db->exec(trimmed)) return false;
    }
    return db->exec("INSERT INTO meta VALUES ('schemaVersion','8')").has_value()
        && db->exec("INSERT INTO imported_listens VALUES (41,'listenbrainz',1700000000,'Fixture track',"
            "'Fixture artist','Old release',NULL,'/synthetic-media/01.flac')").has_value();
}

} // namespace

class TestScrobbleBackfill final {
public:
    NT_SUITE(TestScrobbleBackfill)
        // BackfillParse
        NT_CASE(lbPageWithMbidMapping)
        NT_CASE(lbPageMbidAbsentOrNull)
        NT_CASE(lbPageEmpty)
        NT_CASE(lbPageMalformed)
        NT_CASE(lbPageDropsIncompleteRows)
        NT_CASE(tokenValidationBothShapes)
        NT_CASE(listenCountValid)
        NT_CASE(listenCountMissingPayload)
        NT_CASE(listenCountMalformed)
        NT_CASE(lastFmTrackArray)
        NT_CASE(lastFmSingleObjectTrack)
        NT_CASE(lastFmStringNumbers)
        NT_CASE(lastFmErrorShape)

        // Store
        NT_CASE(importedRoundTripAndDedupe)
        NT_CASE(localTupleDoesNotEraseAnImport)
        NT_CASE(importedCoordinatesAreScopedAndAtomic)
        NT_DATA_CASE(nativeBackfill)
        NT_CASE(failedDisconnectResumesInterruptedListenBrainzBackfill)
        NT_CASE(lastFmCancelDoesNotPoisonListenBrainzAndResetClearsAllMarkers)
        NT_CASE(analysisServiceWaitingAndModelCancel)
        NT_CASE(lastFmErrorRedactsApiKeyAndParses4xxJson)
        NT_CASE(lastFmTemporaryErrorIsRetriedOnTheSamePage)
        NT_CASE(playcountBaselineUpsert)
        NT_CASE(metaCursorRoundTrip)
        NT_CASE(metaCanceledFlagRoundTrip)
        NT_CASE(clearCompletedMarkerListenBrainz)
        NT_CASE(clearCompletedMarkerLastFm)
        NT_CASE(clearCompletedMarkerUnknownServiceNoop)

        // Matching
        NT_CASE(matchMbidBeatsArtistTitle)
        NT_CASE(matchFoldedIsCaseAndWhitespaceInsensitive)
        NT_CASE(matchUnmatchedStaysEmpty)
        NT_CASE(listenBrainzImportPassesManyListensInOneSecond)
    NT_END_SUITE()

    // BackfillParse: ListenBrainz

    void lbPageWithMbidMapping()
    {
        const std::string_view json = R"({"payload":{"count":2,"listens":[
            {"listened_at":2000,"track_metadata":{"artist_name":"A","track_name":"T1",
                "release_name":"Rel","mbid_mapping":{"recording_mbid":"mbid-1"}}},
            {"listened_at":1000,"track_metadata":{"artist_name":"B","track_name":"T2",
                "release_name":"Rel2","mbid_mapping":{"recording_mbid":"mbid-2"}}}
        ]}})";
        const BackfillParse::ListenBrainzPage page = BackfillParse::parseListenBrainzPage(json);
        NT_VERIFY(page.ok);
        NT_COMPARE(page.listens.size(), std::size_t{2});
        NT_COMPARE(page.listens.at(0).artist, std::string("A"));
        NT_COMPARE(page.listens.at(0).title, std::string("T1"));
        NT_COMPARE(page.listens.at(0).album, std::string("Rel"));
        NT_COMPARE(page.listens.at(0).mbRecordingId, std::string("mbid-1"));
        // Oldest listened_at across the page is the next max_ts cursor.
        NT_COMPARE(page.oldestListenedAt, std::int64_t{1000});
    }

    void lbPageMbidAbsentOrNull()
    {
        const std::string_view json = R"({"payload":{"listens":[
            {"listened_at":500,"track_metadata":{"artist_name":"A","track_name":"T"}},
            {"listened_at":400,"track_metadata":{"artist_name":"B","track_name":"U",
                "release_name":null,"mbid_mapping":null}}
        ]}})";
        const BackfillParse::ListenBrainzPage page = BackfillParse::parseListenBrainzPage(json);
        NT_VERIFY(page.ok);
        NT_COMPARE(page.listens.size(), std::size_t{2});
        NT_VERIFY(page.listens.at(0).mbRecordingId.empty());
        NT_VERIFY(page.listens.at(0).album.empty());
        NT_VERIFY(page.listens.at(1).mbRecordingId.empty());
        NT_VERIFY(page.listens.at(1).album.empty());
    }

    void lbPageEmpty()
    {
        const BackfillParse::ListenBrainzPage page =
            BackfillParse::parseListenBrainzPage(R"({"payload":{"count":0,"listens":[]}})");
        NT_VERIFY(page.ok); // well-formed empty page: end-of-history signal
        NT_VERIFY(page.listens.empty());
        NT_COMPARE(page.oldestListenedAt, std::int64_t{0});
    }

    void lbPageMalformed()
    {
        NT_VERIFY(!BackfillParse::parseListenBrainzPage("not json").ok);
        NT_VERIFY(!BackfillParse::parseListenBrainzPage("{}").ok);
        NT_VERIFY(!BackfillParse::parseListenBrainzPage("[]").ok);
        NT_VERIFY(!BackfillParse::parseListenBrainzPage(R"({"payload":{}})").ok);
    }

    void lbPageDropsIncompleteRows()
    {
        const std::string_view json = R"({"payload":{"listens":[
            {"listened_at":900,"track_metadata":{"artist_name":"","track_name":"T"}},
            {"listened_at":800,"track_metadata":{"artist_name":"A","track_name":""}},
            {"listened_at":0,"track_metadata":{"artist_name":"A","track_name":"T"}},
            {"listened_at":700,"track_metadata":{"artist_name":"Good","track_name":"Row"}}
        ]}})";
        const BackfillParse::ListenBrainzPage page = BackfillParse::parseListenBrainzPage(json);
        NT_VERIFY(page.ok);
        NT_COMPARE(page.listens.size(), std::size_t{1});
        NT_COMPARE(page.listens.at(0).artist, std::string("Good"));
        NT_COMPARE(page.oldestListenedAt, std::int64_t{700});
    }

    void tokenValidationBothShapes()
    {
        const BackfillParse::TokenValidation valid =
            BackfillParse::parseTokenValidation(R"({"valid":true,"user_name":"alice"})");
        NT_VERIFY(valid.valid);
        NT_COMPARE(valid.username, std::string("alice"));

        const BackfillParse::TokenValidation invalid =
            BackfillParse::parseTokenValidation(R"({"valid":false,"message":"Token invalid."})");
        NT_VERIFY(!invalid.valid);
        NT_VERIFY(invalid.username.empty());
    }

    void listenCountValid()
    {
        const BackfillParse::ListenCount count =
            BackfillParse::parseListenCount(R"({"payload":{"count":120345,"user_id":"alice"}})");
        NT_VERIFY(count.ok);
        NT_COMPARE(count.count, std::int64_t{120345});
    }

    void listenCountMissingPayload()
    {
        NT_VERIFY(!BackfillParse::parseListenCount(R"({"user_id":"alice"})").ok);
        NT_VERIFY(!BackfillParse::parseListenCount(R"({"payload":{"user_id":"alice"}})").ok);
    }

    void listenCountMalformed()
    {
        NT_VERIFY(!BackfillParse::parseListenCount("not json").ok);
        NT_VERIFY(!BackfillParse::parseListenCount("[]").ok);
        NT_VERIFY(!BackfillParse::parseListenCount("{}").ok);
        NT_COMPARE(BackfillParse::parseListenCount("").count, std::int64_t{0});
    }

    // BackfillParse: Last.fm

    void lastFmTrackArray()
    {
        const std::string_view json = R"({"toptracks":{"track":[
            {"name":"T1","playcount":"10","mbid":"m1","artist":{"name":"A"}},
            {"name":"T2","playcount":"5","mbid":"","artist":{"name":"B"}}
        ],"@attr":{"page":"1","totalPages":"3"}}})";
        const BackfillParse::LastFmTopTracksPage page = BackfillParse::parseLastFmTopTracks(json);
        NT_VERIFY(page.ok);
        NT_COMPARE(page.errorCode, 0);
        NT_COMPARE(page.page, 1);
        NT_COMPARE(page.totalPages, 3);
        NT_COMPARE(page.tracks.size(), std::size_t{2});
        NT_COMPARE(page.tracks.at(0).title, std::string("T1"));
        NT_COMPARE(page.tracks.at(0).count, std::int64_t{10});
        NT_COMPARE(page.tracks.at(0).artist, std::string("A"));
        NT_COMPARE(page.tracks.at(0).mbRecordingId, std::string("m1"));
    }

    void lastFmSingleObjectTrack()
    {
        const std::string_view json = R"({"toptracks":{"track":
            {"name":"Solo","playcount":"42","mbid":"m","artist":{"name":"X"}},
            "@attr":{"page":"1","totalPages":"1"}}})";
        const BackfillParse::LastFmTopTracksPage page = BackfillParse::parseLastFmTopTracks(json);
        NT_VERIFY(page.ok);
        NT_COMPARE(page.tracks.size(), std::size_t{1});
        NT_COMPARE(page.tracks.at(0).title, std::string("Solo"));
        NT_COMPARE(page.tracks.at(0).count, std::int64_t{42});
    }

    void lastFmStringNumbers()
    {
        // Numbers arrive as JSON strings; page/totalPages/playcount must parse.
        const std::string_view json = R"({"toptracks":{"track":[
            {"name":"T","playcount":"999","artist":{"name":"A"}}
        ],"@attr":{"page":"2","totalPages":"7"}}})";
        const BackfillParse::LastFmTopTracksPage page = BackfillParse::parseLastFmTopTracks(json);
        NT_VERIFY(page.ok);
        NT_COMPARE(page.page, 2);
        NT_COMPARE(page.totalPages, 7);
        NT_COMPARE(page.tracks.at(0).count, std::int64_t{999});
    }

    void lastFmErrorShape()
    {
        const BackfillParse::LastFmTopTracksPage page =
            BackfillParse::parseLastFmTopTracks(R"({"error":6,"message":"User not found"})");
        NT_VERIFY(!page.ok);
        NT_COMPARE(page.errorCode, 6);
        NT_COMPARE(page.errorMessage, std::string("User not found"));
    }

    // Store

    void importedRoundTripAndDedupe()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        std::vector<ImportedListen> rows{
            makeImported(1000, "A", "T1"),
            makeImported(2000, "B", "T2"),
        };
        NT_COMPARE(store.recordImportedListens(rows), 2);
        NT_COMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 2);

        // Re-inserting the same rows plus a new one: UNIQUE ignores duplicates.
        rows.push_back(makeImported(3000, "C", "T3"));
        NT_COMPARE(store.recordImportedListens(rows), 1);
        NT_COMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 3);
    }

    void localTupleDoesNotEraseAnImport()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        // A local listen and a service observation can share a tuple.
        Track track;
        track.path = "/music/mine.flac";
        track.title = "Mine";
        track.artistName = "Me";
        NT_VERIFY(store.recordListen(track, 5000, {ListenHistoryStore::LastFm, ListenHistoryStore::ListenBrainz}) > 0);

        std::vector<ImportedListen> rows{
            makeImported(5000, "Me", "Mine"),
            makeImported(6000, "Other", "Song"), // genuinely new
        };
        NT_COMPARE(store.recordImportedListens(rows), 2);
        NT_COMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 2);
        NT_COMPARE(store.playcountBaselines(ListenHistoryStore::ListenBrainz).size(), std::size_t{0});
    }

    void importedCoordinatesAreScopedAndAtomic()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        const std::string file = dir.filePathString("history.sqlite");
        auto old = makeImported(1000, "Artist", "Title");
        auto first = old;
        first.providerAccount = "first";
        first.providerRow = "id:event";
        auto neighbor = first;
        neighbor.providerAccount = "neighbor";
        auto otherProvider = first;
        otherProvider.source = "other-source";
        const std::vector<ImportedListen> rows{old, first, neighbor, otherProvider};
        {
            ListenHistoryStore store(file);
            NT_COMPARE(store.recordImportedListens(rows), 4);
            NT_COMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 3);

            auto valid = first;
            valid.providerRow = "id:next";
            auto invalid = first;
            invalid.providerRow.clear();
            NT_COMPARE(store.recordImportedListens({valid, invalid}), -1);
            NT_COMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 3);
        }
        ListenHistoryStore reopened(file);
        NT_COMPARE(reopened.recordImportedListens(rows), 0);
        NT_COMPARE(reopened.importedListenCount("other-source"), 1);
    }

    void playcountBaselineUpsert()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        PlaycountBaseline row;
        row.source = ListenHistoryStore::LastFm;
        row.artist = "A";
        row.title = "T";
        row.count = 10;
        row.syncedAtSecs = 100;
        NT_VERIFY(store.upsertPlaycountBaseline(row));

        std::vector<PlaycountBaseline> first = store.playcountBaselines(ListenHistoryStore::LastFm);
        NT_COMPARE(first.size(), std::size_t{1});
        NT_COMPARE(first.at(0).count, std::int64_t{10});

        // Same (source, artist, title): count and synced_at are overwritten.
        row.count = 25;
        row.syncedAtSecs = 200;
        row.matchedTrackPath = "/music/a.flac";
        NT_VERIFY(store.upsertPlaycountBaseline(row));

        std::vector<PlaycountBaseline> second = store.playcountBaselines(ListenHistoryStore::LastFm);
        NT_COMPARE(second.size(), std::size_t{1});
        NT_COMPARE(second.at(0).count, std::int64_t{25});
        NT_COMPARE(second.at(0).syncedAtSecs, std::int64_t{200});
        NT_COMPARE(second.at(0).matchedTrackPath, std::string("/music/a.flac"));
    }

    void metaCursorRoundTrip()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        NT_VERIFY(store.metaValue("backfill.listenbrainz.oldest_ts").empty());
        store.setMetaValue("backfill.listenbrainz.oldest_ts", "12345");
        NT_COMPARE(store.metaValue("backfill.listenbrainz.oldest_ts"), std::string("12345"));
        store.setMetaValue("backfill.listenbrainz.oldest_ts", "999");
        NT_COMPARE(store.metaValue("backfill.listenbrainz.oldest_ts"), std::string("999"));
    }

    void metaCanceledFlagRoundTrip()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        // AppCore reads/writes this exact key (ScrobbleBackfill::CanceledMetaKey)
        // to implement cancel-vs-interrupt: empty means "eligible for auto-resume".
        NT_COMPARE(ScrobbleBackfill::CanceledMetaKey, std::string("backfill.listenbrainz.canceled"));
        NT_VERIFY(store.metaValue(ScrobbleBackfill::CanceledMetaKey).empty());

        store.setMetaValue(ScrobbleBackfill::CanceledMetaKey, "1");
        NT_COMPARE(store.metaValue(ScrobbleBackfill::CanceledMetaKey), std::string("1"));

        // A fresh manual start clears the flag (AppCore::startBackfill's job):
        // verify the store round-trips back to empty too.
        store.setMetaValue(ScrobbleBackfill::CanceledMetaKey, {});
        NT_VERIFY(store.metaValue(ScrobbleBackfill::CanceledMetaKey).empty());
    }

    void clearCompletedMarkerListenBrainz()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        // The completed marker is what gates the early-stop optimization on re-run;
        // `reset listenbrainz` clears it so the next import re-walks full history.
        NT_COMPARE(ScrobbleBackfill::CompletedMetaKey, std::string("backfill.listenbrainz.completed_at"));
        store.setMetaValue(ScrobbleBackfill::CompletedMetaKey, "1700000000");
        // A stray cursor from an unrelated interrupted run must survive the reset:
        // reset only clears the completed marker, never the resume cursor.
        store.setMetaValue(ScrobbleBackfill::OldestTsMetaKey, "42");

        NT_VERIFY(ScrobbleBackfill::clearCompletedMarker(store, "listenbrainz"));
        NT_VERIFY(store.metaValue(ScrobbleBackfill::CompletedMetaKey).empty());
        NT_COMPARE(store.metaValue(ScrobbleBackfill::OldestTsMetaKey), std::string("42"));

        // Case-insensitive and idempotent.
        NT_VERIFY(ScrobbleBackfill::clearCompletedMarker(store, "ListenBrainz"));
        NT_VERIFY(store.metaValue(ScrobbleBackfill::CompletedMetaKey).empty());
    }

    void clearCompletedMarkerLastFm()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        NT_COMPARE(ScrobbleBackfill::LastFmSyncedMetaKey, std::string("backfill.lastfm.synced_at"));
        store.setMetaValue(ScrobbleBackfill::LastFmSyncedMetaKey, "1700000000");

        NT_VERIFY(ScrobbleBackfill::clearCompletedMarker(store, "lastfm"));
        NT_VERIFY(store.metaValue(ScrobbleBackfill::LastFmSyncedMetaKey).empty());
    }

    void clearCompletedMarkerUnknownServiceNoop()
    {
        nt::TempDir dir("scrobble-backfill-");
        NT_VERIFY(dir.isValid());
        ListenHistoryStore store(dir.filePathString("history.sqlite"));
        NT_VERIFY(store.isOpen());

        store.setMetaValue(ScrobbleBackfill::CompletedMetaKey, "keep-me");
        store.setMetaValue(ScrobbleBackfill::LastFmSyncedMetaKey, "keep-me-too");

        // Unknown service touches nothing and reports the miss.
        NT_VERIFY(!ScrobbleBackfill::clearCompletedMarker(store, "spotify"));
        NT_COMPARE(store.metaValue(ScrobbleBackfill::CompletedMetaKey), std::string("keep-me"));
        NT_COMPARE(store.metaValue(ScrobbleBackfill::LastFmSyncedMetaKey), std::string("keep-me-too"));
    }

    // Matching

    void matchMbidBeatsArtistTitle()
    {
        LibraryIndex index;
        index.byRecordingMbid.emplace("rec-1", "/by/mbid.flac");
        index.byArtistTitle.emplace(ScrobbleBackfill::foldedArtistTitleKey("A", "T"),
                                    "/by/name.flac");
        // MBID hit wins even though the artist+title would also match a different row.
        NT_COMPARE(ScrobbleBackfill::matchTrackPath(index, "rec-1", "A", "T"),
                   std::string("/by/mbid.flac"));
        // No MBID hit falls back to artist+title.
        NT_COMPARE(ScrobbleBackfill::matchTrackPath(index, "nope", "A", "T"),
                   std::string("/by/name.flac"));
    }

    void matchFoldedIsCaseAndWhitespaceInsensitive()
    {
        LibraryIndex index;
        index.byArtistTitle.emplace(ScrobbleBackfill::foldedArtistTitleKey("The Beatles", "Let It Be"),
                                    "/beatles.flac");
        NT_COMPARE(ScrobbleBackfill::matchTrackPath(index, {},
                                                    "  the   BEATLES ", "let it be"),
                   std::string("/beatles.flac"));
    }

    void matchUnmatchedStaysEmpty()
    {
        LibraryIndex index;
        index.byArtistTitle.emplace(ScrobbleBackfill::foldedArtistTitleKey("A", "T"),
                                    "/a.flac");
        NT_VERIFY(ScrobbleBackfill::matchTrackPath(index, "x",
                                                   "Unknown", "Nope").empty());
    }

    void nativeBackfill_data()
    {
        nt::addRow("legacy", false);
        nt::addRow("selected", true);
    }

    void nativeBackfill()
    {
        const bool selected = nt::fetch<bool>();
        const char *evidenceEnv = std::getenv("MUZAITEN_BACKFILL_EVIDENCE");
        const std::string evidence = evidenceEnv != nullptr ? std::string(evidenceEnv) : std::string{};
        nt::TempDir profile = evidence.empty()
            ? nt::TempDir("muzaiten-backfill-")
            : nt::TempDir::createIn(evidence, "backfill-");
        NT_VERIFY(profile.isValid());
        nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", profile.pathString());
        const auto stores = StoreGeneration::select();
        const auto legacy = stores.history(false).path();
        const auto generation = domain::GenerationId::mint();
        std::optional<domain::HistoryPath> historyPath;
        if (selected) {
            const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
            NT_VERIFY(pair.has_value());
            historyPath = *pair;
            std::optional<domain::CoreResult<void>> ready;
            domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
                [&](auto result) { ready = std::move(result); });
            NT_TRY_VERIFY(ready && *ready);
            bool closed = false;
            owner.close([&] { closed = true; });
            NT_TRY_VERIFY(closed);
        } else {
            NT_VERIFY(seedHistoricalImport(legacy));
            if (!evidence.empty()) NT_VERIFY(nt::copyFile(legacy, profile.filePath("prior-history8.sqlite")));
            ListenHistoryStore before(legacy, ListenHistoryStore::Access::ReadOnly);
            NT_VERIFY(before.isOpen());
            NT_COMPARE(before.importedListenCount(ListenHistoryStore::ListenBrainz), 1);
        }

        ListenPages pages;
        nt::TestTcpServer server;
        std::vector<std::shared_ptr<nt::TestSocket>> serverSockets;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto uniqueSock = server.nextPendingConnection();
            if (!uniqueSock) return;
            auto socket = std::shared_ptr<nt::TestSocket>(std::move(uniqueSock));
            serverSockets.push_back(socket);
            auto input = std::make_shared<std::string>();
            socket->onReadyRead([&, socket, input] {
                input->append(socket->readAll());
                if (input->find("\r\n\r\n") == std::string::npos) return;
                const auto lineEnd = input->find("\r\n");
                const std::string body = pages.answer(std::string_view(*input).substr(0, lineEnd));
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                    + std::to_string(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });
        const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort());
        const auto setup = [&](AppCore &core) {
            auto *worker = core.m_scrobbleBackfill;
            worker->post([worker, endpoint] { worker->setEndpoints(endpoint, endpoint + "/lastfm"); });
            core.database()->setSetting(ScrobbleSessions::legacyKey(ScrobbleDestinationConfig::listenBrainzId()),
                "fixture-backfill-token");
            core.database()->setSetting("lastfm.apiKey", "fixture-key");
            ScrobbleDestinationSet disabled = ScrobbleDestinationConfig::defaults();
            for (auto &destination : disabled.items) destination.enabled = false;
            core.setScrobbleDestinations(disabled);
        };
        const auto start = [&](nt::RuntimeFixture &runtime) {
            if (!runtime.start({}, 10000, selected ? &generation : nullptr)) return false;
            setup(runtime.core());
            return runtime.drain();
        };
        const auto status = [](nt::RuntimeFixture &runtime) { return runtime.core().backfillStatus(); };
        const auto carrierCount = [&] {
            if (!selected) {
                ListenHistoryStore history(legacy, ListenHistoryStore::Access::ReadOnly);
                return history.importedListenCount(ListenHistoryStore::ListenBrainz);
            }
            const auto history = domain::HistoryStore::open(*historyPath);
            return history ? static_cast<int>(history->importedListenCount().value_or(0)) : 0;
        };
        const auto oldRows = selected ? 0 : 1;
        {
            nt::RuntimeFixture runtime;
            NT_VERIFY2(start(runtime), runtime.startupError());
            Track track;
            track.path = "/synthetic-media/01.flac";
            track.parentDir = "/synthetic-media";
            track.filename = "01.flac";
            track.albumTitle = "Fixture release";
            track.title = "Fixture track";
            track.artistName = "Fixture artist";
            track.durationMs = 120000;
            if (!selected) {
                auto *library = runtime.core().database();
                NT_VERIFY2(library->upsertTrack(track), library->lastError());
            }
            runtime.core().listenTracker()->listenReached(track, collisionTime);
            if (!selected) NT_VERIFY(runtime.flushHistory());
            NT_COMPARE(runtime.core().startBackfill("listenbrainz"), std::string("started"));
            NT_TRY_COMPARE(status(runtime).reachedTs, collisionTime + 1);
            NT_COMPARE(carrierCount(), 100 + oldRows);
            NT_VERIFY(runtime.shutdown());
        }
        NT_COMPARE(pages.cursors, (std::vector<std::int64_t>{0}));

        {
            nt::RuntimeFixture runtime;
            NT_VERIFY2(start(runtime), runtime.startupError());
            NT_COMPARE(runtime.core().startBackfill("listenbrainz"), std::string("started"));
            NT_TRY_VERIFY(!status(runtime).running);
            NT_COMPARE(pages.cursors, (std::vector<std::int64_t>{0, collisionTime + 1, collisionTime - 1}));
            NT_COMPARE(status(runtime).inserted, 2);
            NT_COMPARE(carrierCount(), 102 + oldRows);

            pages.cursors.clear();
            pages.reverse = true;
            NT_COMPARE(runtime.core().resetBackfill("listenbrainz"), std::string("reset"));
            NT_COMPARE(runtime.core().startBackfill("listenbrainz"), std::string("started"));
            NT_TRY_VERIFY(!status(runtime).running);
            NT_COMPARE(status(runtime).inserted, 0);
            NT_COMPARE(pages.cursors, (std::vector<std::int64_t>{0, collisionTime + 1, collisionTime - 1}));

            pages.cursors.clear();
            pages.account = "neighbor-account";
            NT_COMPARE(runtime.core().startBackfill("listenbrainz"), std::string("started"));
            NT_TRY_VERIFY(!status(runtime).running);
            NT_COMPARE(pages.cursors, (std::vector<std::int64_t>{0, collisionTime}));
            NT_COMPARE(status(runtime).inserted, 1);
            NT_COMPARE(carrierCount(), 103 + oldRows);

            bool ready = false;
            runtime.core().m_scrobbleSessions->store(ScrobbleDestinationConfig::lastFmId(),
                ExtensionSecretBackend::SessionMemory, ScrobbleSessions::secret("fixture-session"),
                [&](auto result) { ready = result == ScrobbleSessions::Result::Ok; }, {}, "lastfm-account");
            NT_TRY_VERIFY(ready);
            NT_COMPARE(runtime.core().startBackfill("lastfm"), std::string("started"));
            NT_TRY_VERIFY(!status(runtime).running);
            NT_COMPARE(carrierCount(), 103 + oldRows);
            NT_VERIFY(runtime.shutdown());
        }

        NT_COMPARE(pages.outbound, 0);
        if (selected) {
            const auto history = domain::HistoryStore::open(*historyPath);
            NT_VERIFY(history.has_value());
            const auto nativeCount = history->nativeListenCount();
            NT_VERIFY(nativeCount.has_value());
            NT_COMPARE(*nativeCount, 1u);
            const auto importedCount = history->importedListenCount();
            NT_VERIFY(importedCount.has_value());
            NT_COMPARE(*importedCount, 103u);
            NT_COMPARE(history->lineages("imported", 10).value().size(), 3u);
            const auto deliveryPath = ScrobbleDeliveryPath{stores.scrobbleDelivery(), generation.text()};
            ScrobbleDeliveryStore delivery(deliveryPath);
            NT_VERIFY(delivery.isOpen());
            std::size_t rowsAtCollision = 0, aggregates = 0, ambiguousRows = 0, decimalRows = 0, nullRows = 0;
            for (const auto &lineage : history->lineages("imported", 10).value()) {
                aggregates += history->evidenceFor(*lineage.id, "aggregate-count/1", 10).value().size();
                for (const auto &record : history->listens(*lineage.id, 128).value().records) {
                    const auto evidenceRows = history->evidenceFor(*record.id, "provider-row/1", 10).value();
                    NT_COMPARE(evidenceRows.size(), 1u);
                    NT_VERIFY(delivery.deliveries(*record.id).empty());
                    const auto decoded = musicdata::decodeRecord(evidenceRows.front().body);
                    const auto *bytes = musicdata::get<musicdata::Bytes>(musicdata::member(decoded, "value"));
                    NT_VERIFY(bytes != nullptr);
                    const auto factsRes = native::parseJsonObject(
                        std::string_view(reinterpret_cast<const char *>(bytes->data()), bytes->size()));
                    NT_VERIFY2(factsRes.has_value(), factsRes ? "" : factsRes.error());
                    const auto *source = native::getObject(*factsRes, "source_row");
                    NT_VERIFY(source != nullptr && !source->empty());
                    NT_VERIFY(!native::hasField(*source, "additional_info"));
                    if (native::getDouble(*source, "inserted_at") == 2.5) ++decimalRows;
                    if (const auto *mbidField = native::findField(*source, "recording_mbid");
                        mbidField != nullptr && mbidField->is_null()) {
                        ++nullRows;
                    }
                    if (!native::hasField(*source, "recording_msid")) {
                        ++ambiguousRows;
                        NT_VERIFY(!native::hasField(*source, "listen_id") && !native::hasField(*source, "inserted_at"));
                    }
                    if (native::getInt64(*source, "listened_at") == collisionTime) {
                        ++rowsAtCollision;
                        NT_COMPARE(native::getString(*source, "track_name"), std::string("Fixture track"));
                    }
                }
            }
            NT_COMPARE(rowsAtCollision, 8u);
            NT_COMPARE(ambiguousRows, 1u);
            NT_COMPARE(decimalRows, 1u);
            NT_COMPARE(nullRows, 1u);
            NT_COMPARE(aggregates, 1u);
        } else {
            ListenHistoryStore history(legacy, ListenHistoryStore::Access::ReadOnly);
            NT_VERIFY(history.isOpen());
            NT_COMPARE(history.metaValue("schemaVersion"), std::string("9"));
            const auto hRows = history.historyRows(10);
            NT_COMPARE(hRows.size(), std::size_t{1});
            NT_VERIFY(hRows.front().deliveries.empty());
            const auto baseline = history.playcountBaselines(ListenHistoryStore::LastFm);
            NT_COMPARE(baseline.size(), std::size_t{1});
            NT_COMPARE(baseline.front().count, std::int64_t{7});
        }
        if (!evidence.empty()) {
            profile.setAutoRemove(false);
            std::fprintf(stderr, "%s\n", profile.path().c_str());
        }
    }

    void failedDisconnectResumesInterruptedListenBrainzBackfill()
    {
        nt::TempDir profile("scrobble-backfill-resume-");
        NT_VERIFY(profile.isValid());
        nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", profile.pathString());

        ListenPages pages;
        bool holdSecondPage = false;
        std::vector<std::shared_ptr<nt::TestSocket>> serverSockets;
        std::vector<std::weak_ptr<nt::TestSocket>> held;
        std::vector<std::string> heldBodies;
        auto releaseHeld = [&] {
            holdSecondPage = false;
            const auto sockets = std::exchange(held, {});
            const auto bodies = std::exchange(heldBodies, {});
            for (std::size_t i = 0; i < sockets.size(); ++i) {
                auto sock = sockets[i].lock();
                if (!sock) continue;
                sock->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                    + std::to_string(bodies[i].size()) + "\r\n\r\n" + bodies[i]);
                sock->flush();
                sock->disconnectFromHost();
            }
        };

        nt::TestTcpServer server;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto uniqueSock = server.nextPendingConnection();
            if (!uniqueSock) return;
            auto socket = std::shared_ptr<nt::TestSocket>(std::move(uniqueSock));
            serverSockets.push_back(socket);
            auto input = std::make_shared<std::string>();
            socket->onReadyRead([&, socket, input] {
                input->append(socket->readAll());
                if (input->find("\r\n\r\n") == std::string::npos) return;
                const std::string firstLine = input->substr(0, input->find("\r\n"));
                const std::string body = pages.answer(firstLine);
                if (holdSecondPage && firstLine.find("max_ts=") != std::string::npos) {
                    held.push_back(socket);
                    heldBodies.push_back(body);
                    return;
                }
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: "
                    + std::to_string(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });

        const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort());
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        auto &core = runtime.core();
        auto *worker = core.m_scrobbleBackfill;
        {
            std::promise<void> endpointsSet;
            worker->post([worker, endpoint, &endpointsSet] {
                worker->setEndpoints(endpoint, endpoint + "/lastfm");
                endpointsSet.set_value();
            });
            endpointsSet.get_future().wait();
        }
        const auto lbId = ScrobbleDestinationConfig::listenBrainzId();
        core.database()->setSetting(ScrobbleSessions::legacyKey(lbId), "fixture-backfill-token");
        ScrobbleDestinationSet disabled = ScrobbleDestinationConfig::defaults();
        for (auto &destination : disabled.items) destination.enabled = false;
        core.setScrobbleDestinations(disabled);
        NT_VERIFY(runtime.drain());

        const std::filesystem::path dbPath(core.databasePath());
        auto execTriggerSql = [&](std::string_view sql) {
            auto db = native::SqliteDb::open(dbPath);
            return db.has_value() && db->exec(sql).has_value();
        };

        // 1. Start multi-page import, hold page 2 so the worker is actively running
        // when a failed disconnect aborts it, and verify automatic recovery completes
        // the remaining pages without any manual resume.
        holdSecondPage = true;
        NT_COMPARE(core.startBackfill("listenbrainz"), std::string("started"));
        NT_TRY_VERIFY_WITH_TIMEOUT(core.backfillStatus().reachedTs == collisionTime + 1 && !held.empty(), 10000);
        NT_VERIFY(core.backfillStatus().running);
        NT_VERIFY(core.canResumeListenBrainzBackfill());
        NT_COMPARE(core.listenHistory()->importedListenCount(ListenHistoryStore::ListenBrainz), 100);

        NT_VERIFY(execTriggerSql("CREATE TRIGGER reject_lb_route_insert BEFORE INSERT ON scrobbler_session_routes "
                                 "BEGIN SELECT RAISE(ABORT, 'route rejected'); END"));
        const auto disconnectResult = std::make_shared<std::optional<ScrobbleSessions::Result>>();
        core.disconnectScrobbleCredential(lbId, [disconnectResult](ScrobbleSessions::Result r) { *disconnectResult = r; });
        NT_TRY_VERIFY(disconnectResult->has_value());
        NT_COMPARE(**disconnectResult, ScrobbleSessions::Result::Unavailable);
        NT_VERIFY(execTriggerSql("DROP TRIGGER reject_lb_route_insert"));

        releaseHeld();
        NT_TRY_VERIFY_WITH_TIMEOUT(!core.backfillStatus().running
                                   && core.listenHistory()->importedListenCount(ListenHistoryStore::ListenBrainz) == 102,
                                   15000);
        NT_VERIFY(!core.canResumeListenBrainzBackfill());

        // 2. Explicit user cancellation during failed-disconnect recovery must NOT
        // auto-resume the import.
        pages.cursors.clear();
        NT_COMPARE(core.resetBackfill("listenbrainz"), std::string("reset"));
        core.listenHistory()->setMetaValue(ScrobbleBackfill::OldestTsMetaKey, {});
        holdSecondPage = true;
        NT_COMPARE(core.startBackfill("listenbrainz"), std::string("started"));
        NT_TRY_VERIFY_WITH_TIMEOUT(core.backfillStatus().reachedTs == collisionTime + 1 && !held.empty(), 10000);

        NT_VERIFY(execTriggerSql("CREATE TRIGGER reject_lb_route_insert BEFORE INSERT ON scrobbler_session_routes "
                                 "BEGIN SELECT RAISE(ABORT, 'route rejected'); END"));
        const auto secondDisconnect = std::make_shared<std::optional<ScrobbleSessions::Result>>();
        core.disconnectScrobbleCredential(lbId, [secondDisconnect](ScrobbleSessions::Result r) { *secondDisconnect = r; });
        core.cancelBackfill();
        NT_TRY_VERIFY(secondDisconnect->has_value());
        NT_COMPARE(**secondDisconnect, ScrobbleSessions::Result::Unavailable);
        NT_VERIFY(execTriggerSql("DROP TRIGGER reject_lb_route_insert"));

        const std::size_t cursorsAtCancel = pages.cursors.size();
        releaseHeld();
        NT_TRY_VERIFY_WITH_TIMEOUT(!core.backfillStatus().running, 10000);
        NT_VERIFY(!core.canResumeListenBrainzBackfill());
        NT_WAIT(1500);
        NT_COMPARE(pages.cursors.size(), cursorsAtCancel);
        NT_VERIFY(!core.backfillStatus().running);

        NT_VERIFY(runtime.shutdown());
    }

    void lastFmCancelDoesNotPoisonListenBrainzAndResetClearsAllMarkers()
    {
        nt::TempDir stateRoot("scrobble-backfill-cancel-");
        NT_VERIFY(stateRoot.isValid());
        nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", stateRoot.pathString());

        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        AppCore &core = runtime.core();
        NT_VERIFY(core.listenHistory() != nullptr);

        // Seed an interrupted ListenBrainz cursor and ensure CanceledMetaKey is empty.
        NT_VERIFY(core.listenHistory()->setMetaValue(ScrobbleBackfill::OldestTsMetaKey, "1700001234"));
        NT_VERIFY(core.listenHistory()->setMetaValue(ScrobbleBackfill::CanceledMetaKey, {}));

        // Canceling an active Last.fm backfill must NOT write ListenBrainz's CanceledMetaKey.
        core.m_backfillRunning = true;
        core.m_backfillStatus = AppCore::BackfillStatus{};
        core.m_backfillStatus.running = true;
        core.m_backfillStatus.service = ListenHistoryStore::LastFm;
        core.cancelBackfill();
        NT_COMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::CanceledMetaKey), std::string{});

        // Clear simulated running state and test credential-pending visibility & reset guard.
        core.m_backfillRunning = false;
        core.m_backfillStatus.running = false;
        core.m_backfillCredentialPending = true;
        const native::Json pendingJobs = core.ipcActiveJobsJson();
        NT_COMPARE(native::getBool(pendingJobs, "backfill_running"), true);
        NT_COMPARE(native::getString(pendingJobs, "backfill_text"),
                   std::string("Loading scrobble credentials..."));
        NT_COMPARE(core.resetBackfill("listenbrainz"), std::string("already-running"));

        // Canceling while ListenBrainz credential lookup is pending clears pending and marks canceled.
        core.cancelBackfill();
        NT_VERIFY(!core.m_backfillCredentialPending);
        NT_COMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::CanceledMetaKey), std::string("1"));

        // resetBackfill("listenbrainz") must clear CompletedMetaKey, CanceledMetaKey, AND OldestTsMetaKey.
        NT_VERIFY(core.listenHistory()->setMetaValue(ScrobbleBackfill::CompletedMetaKey, "1"));
        NT_COMPARE(core.resetBackfill("listenbrainz"), std::string("reset"));
        NT_COMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::CompletedMetaKey), std::string{});
        NT_COMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::CanceledMetaKey), std::string{});
        NT_COMPARE(core.listenHistory()->metaValue(ScrobbleBackfill::OldestTsMetaKey), std::string{});

        NT_VERIFY(runtime.shutdown());
    }

    void analysisServiceWaitingAndModelCancel()
    {
        nt::TempDir stateRoot("scrobble-backfill-analysis-");
        NT_VERIFY(stateRoot.isValid());
        nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", stateRoot.pathString());

        const auto helperPath = stateRoot.filePath("fake-model.sh");
        NT_VERIFY(nt::writeFile(helperPath,
            "#!/bin/sh\necho '{\"phase\":\"model-download\",\"completed\":50,\"total\":100}'\nsleep 30\n"));
        NT_COMPARE(::chmod(helperPath.c_str(), 0700), 0);

        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(), runtime.startupError());
        AppCore &core = runtime.core();
        AnalysisService *service = core.analysisService();
        NT_VERIFY(service != nullptr);
        std::vector<AnalysisStatus> statusEvents;
        auto statusConn = service->statusChanged.connectScoped([&](const AnalysisStatus &st) { statusEvents.push_back(st); });
        std::vector<std::string> modelFinishedMessages;
        auto modelFinishedConn = service->semanticModelFinished.connectScoped([&](const std::string &msg) {
            modelFinishedMessages.push_back(msg);
        });

        // 0. A forced start reaches the command line, also after a wait or with another
        // power, and an ordinary one does not carry it over.
        {
            const auto calls = stateRoot.filePath("calls");
            const auto refresh = stateRoot.filePath("refresh.sh");
            NT_VERIFY(nt::writeFile(refresh, "#!/bin/sh\necho \"$@\" >> " + calls.string()
                + "\necho '{\"scanned\":0}'\n"));
            NT_COMPARE(::chmod(refresh.c_str(), 0700), 0);
            const auto forced = [&] {
                NT_VERIFY(nt::waitFor([&] { return service->idle(); }, 5000));
                const std::string text = nt::readFile(calls).value_or("");
                const auto lines = muzaiten::native::split(muzaiten::native::trim(text), '\n', true);
                return lines.back().ends_with(" --force");
            };
            service->start(refresh.string(), 1, true);
            NT_VERIFY(forced());
            service->start(refresh.string(), 1);
            NT_VERIFY(!forced());
            service->setIndexMaintenanceRunning(true);
            service->start(refresh.string(), 1, true);
            service->setIndexMaintenanceRunning(false);
            NT_VERIFY(forced());
            statusEvents.clear();
        }

        // 1. Waiting behind index maintenance emits statusChanged on start() and cancel().
        service->setIndexMaintenanceRunning(true);
        service->start(helperPath.string(), 1);
        NT_VERIFY(service->running());
        NT_COMPARE(statusEvents.size(), std::size_t{1});
        NT_VERIFY(statusEvents.back().running);
        service->cancel();
        NT_VERIFY(!service->running());
        NT_COMPARE(statusEvents.size(), std::size_t{2});
        NT_VERIFY(!statusEvents.back().running);
        service->setIndexMaintenanceRunning(false);

        // 2. Semantic model download is reflected in running(), status(), and ipcActiveJobsJson(),
        //    and cancel() terminates it cleanly with "Canceling analysis..." feedback.
        statusEvents.clear();
        service->downloadSemanticModel(helperPath.string(), "audio");
        NT_VERIFY(service->running());
        NT_VERIFY(service->modelRunning());
        NT_COMPARE(service->status().phase, std::string("model-download"));
        NT_TRY_VERIFY_WITH_TIMEOUT(native::getInt(service->status().progress, "completed") == 50, 5000);
        const native::Json jobsDuringDownload = core.ipcActiveJobsJson();
        NT_COMPARE(native::getBool(jobsDuringDownload, "analysis_running"), true);
        NT_VERIFY(native::getString(jobsDuringDownload, "analysis_text").find("Downloading semantic model") != std::string::npos);

        service->cancel();
        NT_VERIFY(service->status().cancelRequested);
        NT_COMPARE(native::getString(core.ipcActiveJobsJson(), "analysis_text"),
                   std::string("Canceling analysis..."));
        NT_TRY_VERIFY_WITH_TIMEOUT(!service->running() && !service->modelRunning() && modelFinishedMessages.size() == 1, 5000);
        NT_COMPARE(modelFinishedMessages.front(), std::string("Semantic model download canceled"));
        NT_TRY_VERIFY_WITH_TIMEOUT(service->idle(), 5000);
        NT_VERIFY(runtime.shutdown());
    }

    void lastFmTemporaryErrorIsRetriedOnTheSamePage()
    {
        nt::TempDir temp("scrobble-backfill-temporary-");
        NT_VERIFY(temp.isValid());
        const std::string historyPath = temp.filePathString("history.sqlite");

        const auto pageBody = [](int page) {
            return R"({"toptracks":{"@attr":{"page":")" + std::to_string(page) + R"(","totalPages":"2"},"track":[
                {"name":"Track )" + std::to_string(page) + R"(","artist":{"name":"Artist"},"playcount":"7"}]}})";
        };
        std::vector<std::string> pages;
        nt::TestTcpServer server;
        std::vector<std::shared_ptr<nt::TestSocket>> sockets;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto uniqueSock = server.nextPendingConnection();
            if (!uniqueSock) return;
            auto socket = std::shared_ptr<nt::TestSocket>(std::move(uniqueSock));
            sockets.push_back(socket);
            auto input = std::make_shared<std::string>();
            socket->onReadyRead([&, socket, input] {
                input->append(socket->readAll());
                if (input->find("\r\n\r\n") == std::string::npos) return;
                const int page = input->find("&page=2") != std::string::npos ? 2 : 1;
                pages.push_back(std::to_string(page));
                // The first request for page 2 meets a passing fault.
                const std::string body = pages.size() == 2
                    ? std::string(R"({"error":8,"message":"Operation failed"})") : pageBody(page);
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                              "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });

        ScrobbleBackfill backfill;
        const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/";
        backfill.setEndpoints(endpoint, endpoint);
        nt::SignalSpy failedSpy(backfill.failed);
        nt::SignalSpy finishedSpy(backfill.finished);
        backfill.startLastFmCountSync("key", "testuser", StoreFixtureFile::at(historyPath), LibraryIndex{});
        // The first retry comes after ten seconds.
        NT_TRY_VERIFY_WITH_TIMEOUT(finishedSpy.count() + failedSpy.count() == 1, 20000);
        NT_COMPARE(failedSpy.count(), std::size_t{0});
        NT_COMPARE(pages, (std::vector<std::string>{"1", "2", "2"}));
        ListenHistoryStore store(historyPath);
        NT_COMPARE(store.playcountBaselines(ListenHistoryStore::LastFm).size(), std::size_t{2});
    }

    void lastFmErrorRedactsApiKeyAndParses4xxJson()
    {
        nt::TempDir temp("scrobble-backfill-redact-");
        NT_VERIFY(temp.isValid());
        const std::string historyPath = temp.filePathString("history.sqlite");
        {
            ListenHistoryStore init(historyPath);
            NT_VERIFY(init.isOpen());
        }

        const std::string secretApiKey = "SUPER_SECRET_LASTFM_KEY_98765";
        std::vector<std::string> capturedLogs;
        auto prevSink = native::setLogSink(
            [&capturedLogs](native::LogLevel, std::string_view, std::string_view msg) {
                capturedLogs.emplace_back(msg);
            });
        const auto restoreLogs = nt::makeScopeGuard([&] {
            native::setLogSink(std::move(prevSink));
        });

        // 1. HTTP 403 with Last.fm JSON error envelope must fail terminally on the
        //    first request with parsed error code/message and never leak api_key.
        {
            int requestCount = 0;
            nt::TestTcpServer server;
            std::vector<std::shared_ptr<nt::TestSocket>> sockets;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto uniqueSock = server.nextPendingConnection();
                if (!uniqueSock) return;
                auto socket = std::shared_ptr<nt::TestSocket>(std::move(uniqueSock));
                sockets.push_back(socket);
                auto input = std::make_shared<std::string>();
                socket->onReadyRead([&, socket, input] {
                    input->append(socket->readAll());
                    if (input->find("\r\n\r\n") == std::string::npos) return;
                    ++requestCount;
                    const std::string body = R"({"error":10,"message":"Invalid API key"})";
                    socket->write("HTTP/1.1 403 Forbidden\r\nContent-Type: application/json\r\nConnection: close\r\n"
                                  "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
            });

            ScrobbleBackfill backfill;
            const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/";
            backfill.setEndpoints(endpoint, endpoint);
            nt::SignalSpy failedSpy(backfill.failed);
            backfill.startLastFmCountSync(secretApiKey, "testuser",
                                          StoreFixtureFile::at(historyPath), LibraryIndex{});
            NT_TRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), std::size_t{1}, 5000);
            NT_COMPARE(requestCount, 1);
            const std::string &errMsg = failedSpy.arg<1>(0);
            NT_VERIFY2(errMsg.find("Last.fm error 10") != std::string::npos, errMsg);
            NT_VERIFY2(errMsg.find(secretApiKey) == std::string::npos, errMsg);
            for (const std::string &line : capturedLogs) {
                NT_VERIFY2(line.find(secretApiKey) == std::string::npos, line);
            }
        }

        // 2. HTTP 500 without JSON envelope triggers retry logging that must never
        //    leak api_key into logs or UI errors.
        {
            capturedLogs.clear();
            nt::TestTcpServer server;
            std::vector<std::shared_ptr<nt::TestSocket>> sockets;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto uniqueSock = server.nextPendingConnection();
                if (!uniqueSock) return;
                auto socket = std::shared_ptr<nt::TestSocket>(std::move(uniqueSock));
                sockets.push_back(socket);
                auto input = std::make_shared<std::string>();
                socket->onReadyRead([socket, input] {
                    input->append(socket->readAll());
                    if (input->find("\r\n\r\n") == std::string::npos) return;
                    socket->write("HTTP/1.1 500 Internal Server Error\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
                    socket->disconnectFromHost();
                });
            });

            ScrobbleBackfill backfill;
            const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/";
            backfill.setEndpoints(endpoint, endpoint);
            nt::SignalSpy failedSpy(backfill.failed);
            backfill.startLastFmCountSync(secretApiKey, "testuser",
                                          StoreFixtureFile::at(historyPath), LibraryIndex{});
            NT_TRY_VERIFY_WITH_TIMEOUT(!capturedLogs.empty(), 5000);
            backfill.abort();
            NT_TRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), std::size_t{1}, 5000);
            for (const std::string &line : capturedLogs) {
                NT_VERIFY2(line.find(secretApiKey) == std::string::npos, line);
                NT_VERIFY2(line.find("api_key=") == std::string::npos, line);
            }
        }

        // 3. Healthy Last.fm page persists baselines in legacy mode inside one batch.
        {
            nt::TestTcpServer server;
            std::vector<std::shared_ptr<nt::TestSocket>> sockets;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto uniqueSock = server.nextPendingConnection();
                if (!uniqueSock) return;
                auto socket = std::shared_ptr<nt::TestSocket>(std::move(uniqueSock));
                sockets.push_back(socket);
                auto input = std::make_shared<std::string>();
                socket->onReadyRead([socket, input] {
                    input->append(socket->readAll());
                    if (input->find("\r\n\r\n") == std::string::npos) return;
                    const std::string body = R"({
                        "toptracks": {
                            "@attr": {"page": "1", "totalPages": "1"},
                            "track": [
                                {"name": "Track A", "playcount": "12", "artist": {"name": "Artist A"}},
                                {"name": "Track B", "playcount": "5", "artist": {"name": "Artist B"}}
                            ]
                        }
                    })";
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                                  "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
            });

            ScrobbleBackfill backfill;
            const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/";
            backfill.setEndpoints(endpoint, endpoint);
            nt::SignalSpy finishedSpy(backfill.finished);
            backfill.startLastFmCountSync(secretApiKey, "testuser",
                                          StoreFixtureFile::at(historyPath), LibraryIndex{});
            NT_TRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), std::size_t{1}, 5000);
            ListenHistoryStore verify(historyPath, ListenHistoryStore::Access::ReadOnly);
            NT_VERIFY(verify.isOpen());
            NT_COMPARE(verify.playcountBaselines(ListenHistoryStore::LastFm).size(), std::size_t{2});
        }
    }

    void listenBrainzImportPassesManyListensInOneSecond()
    {
        nt::TempDir temp("scrobble-backfill-second-");
        NT_VERIFY(temp.isValid());
        const std::string historyPath = temp.filePathString("history.sqlite");

        // Newest first, as the service returns them.
        std::vector<Json> history{providerRow("newer", collisionTime + 5)};
        for (int n = 0; n < 150; ++n) {
            history.push_back(providerRow("same-" + std::to_string(n), collisionTime));
        }
        history.push_back(providerRow("older", collisionTime - 5));

        int listenRequests = 0;
        int storedAtLargePage = 0;
        nt::TestTcpServer server;
        std::vector<std::shared_ptr<nt::TestSocket>> sockets;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto uniqueSock = server.nextPendingConnection();
            if (!uniqueSock) return;
            auto socket = std::shared_ptr<nt::TestSocket>(std::move(uniqueSock));
            sockets.push_back(socket);
            auto input = std::make_shared<std::string>();
            socket->onReadyRead([&, socket, input] {
                input->append(socket->readAll());
                if (input->find("\r\n\r\n") == std::string::npos) return;
                std::string body = R"({"payload":{"count":151}})";
                if (input->find("/validate-token") != std::string::npos) {
                    body = R"({"valid":true,"user_name":"account"})";
                } else if (const auto at = input->find("/listens?count="); at != std::string::npos) {
                    ++listenRequests;
                    const std::size_t limit = static_cast<std::size_t>(std::atoi(input->c_str() + at + 15));
                    if (limit > 100) {
                        ListenHistoryStore stored(historyPath, ListenHistoryStore::Access::ReadOnly);
                        storedAtLargePage = stored.importedListenCount(ListenHistoryStore::ListenBrainz);
                    }
                    const std::int64_t cursor = extractMaxTs(input->substr(0, input->find('\r')));
                    Json rows = Json::array();
                    for (const Json &row : history) {
                        if (rows.size() < limit && (cursor == 0 || native::getInt64(row, "listened_at", 0) < cursor)) {
                            rows.push_back(row);
                        }
                    }
                    body = native::dumpJson(Json::object({{"payload", Json::object({{"listens", std::move(rows)}})}}));
                }
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                              "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });

        ScrobbleBackfill backfill;
        const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/1";
        backfill.setEndpoints(endpoint, endpoint);
        nt::SignalSpy failedSpy(backfill.failed);
        nt::SignalSpy finishedSpy(backfill.finished);
        backfill.startListenBrainzImport("token", StoreFixtureFile::at(historyPath), LibraryIndex{});
        NT_TRY_VERIFY_WITH_TIMEOUT(finishedSpy.count() + failedSpy.count() == 1, 15000);
        NT_VERIFY2(failedSpy.count() == 0, failedSpy.count() == 0 ? std::string() : failedSpy.arg<1>(0));
        ListenHistoryStore store(historyPath);
        NT_COMPARE(store.importedListenCount(ListenHistoryStore::ListenBrainz), 152);
        // One stuck page, the same page at full size, and the empty last page.
        NT_COMPARE(listenRequests, 4);
        // The stuck page is stored before the larger request is sent.
        NT_COMPARE(storedAtLargePage, 101);
    }
};

NT_MAIN(TestScrobbleBackfill)
