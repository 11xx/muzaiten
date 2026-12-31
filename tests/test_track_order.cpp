#include "NativeTest.h"

#include "core/MusicSort.h"
#include "core/Track.h"
#include "db/Database.h"
#include "runtime/TrackOrderCache.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <vector>

using MusicSort::SortDirection;
using MusicSort::SortField;

namespace {

// Few distinct values, so that every tie-breaker decides something.
std::vector<Track> generatedTracks(int count)
{
    const std::vector<std::string> names{"", "Ada 2", "ada 2", "Ada 10", "Ada 02", "Ådä", "Zoë", "zoe", "三線", "Éa 7b", "ea 7B", "9", "10"};
    const std::vector<std::string> dates{"", "1999", "2001-05-06", "20020101", "unknown"};
    std::mt19937 random(7);
    const auto pick = [&](const std::vector<std::string> &from) { return from[random() % from.size()]; };
    std::vector<Track> tracks;
    for (int i = 0; i < count; ++i) {
        Track track;
        track.title = pick(names);
        track.artistName = pick(names);
        track.albumArtistName = pick(names);
        track.albumTitle = pick(names);
        track.filename = std::to_string(random() % 40) + ".flac";
        track.date = pick(dates);
        track.originalDate = pick(dates);
        track.trackNumber = static_cast<int>(random() % 4);
        track.discNumber = static_cast<int>(random() % 3);
        track.effectiveRating0To100 = static_cast<int>(random() % 4) * 20 - 1;
        track.durationMs = static_cast<int>(random() % 5) * 1000;
        track.fileMtime = random() % 5;
        track.fileSize = random() % 5;
        track.path = "/music/" + std::to_string(i) + "/" + track.filename;
        track.parentDir = "/music/" + std::to_string(i);
        tracks.push_back(std::move(track));
    }
    return tracks;
}

MusicSort::TrackKeys keysOf(const Track &track)
{
    return {.title = track.title, .artistName = track.artistName, .albumArtistName = track.albumArtistName,
            .albumTitle = track.albumTitle, .filename = track.filename, .date = track.date,
            .originalDate = track.originalDate, .trackNumber = track.trackNumber, .discNumber = track.discNumber,
            .effectiveRating0To100 = track.effectiveRating0To100, .durationMs = track.durationMs,
            .fileMtime = track.fileMtime, .fileSize = track.fileSize};
}

std::vector<std::string> pathsOf(const std::vector<Track> &tracks)
{
    std::vector<std::string> paths;
    for (const Track &track : tracks) paths.push_back(track.path);
    return paths;
}

struct Listing {
    std::vector<std::int64_t> ids;
    std::vector<MusicSort::TrackKeys> keys;
};

Listing listing(const Database &database, const std::string &artist, const std::vector<std::string> &albums)
{
    Listing out;
    NT_VERIFY(database.visitTrackKeys(artist, albums, [&](std::int64_t id, MusicSort::TrackKeys keys) {
        out.ids.push_back(id);
        out.keys.push_back(std::move(keys));
        return true;
    }));
    return out;
}

} // namespace

class TrackOrderTest {
public:
    NT_SUITE(TrackOrderTest)
    NT_CASE(ordersLikeTheComparator)
    NT_CASE(keysAndRowsMatchTheFullListing)
    NT_CASE(everySortedColumnChangesTheRevision)
    NT_CASE(everyFieldOfAListingChangesItsKey)
    NT_CASE(rememberedOrdersLeaveOldestFirst)
    NT_END_SUITE()

    void ordersLikeTheComparator()
    {
        const std::vector<Track> tracks = generatedTracks(3000);
        std::vector<MusicSort::TrackKeys> keys;
        for (const Track &track : tracks) keys.push_back(keysOf(track));
        for (int field = 0; field <= static_cast<int>(SortField::FileSize); ++field) {
            for (const SortDirection direction : {SortDirection::Ascending, SortDirection::Descending}) {
                std::vector<Track> expected = tracks;
                std::stable_sort(expected.begin(), expected.end(),
                    MusicSort::makeComparator<Track>(static_cast<SortField>(field), direction, false));
                std::vector<std::string> actual;
                for (const std::uint32_t row : MusicSort::sortedOrder(keys, static_cast<SortField>(field), direction)) {
                    actual.push_back(tracks[row].path);
                }
                NT_COMPARE(actual, pathsOf(expected));
            }
        }
    }

    void keysAndRowsMatchTheFullListing()
    {
        nt::TempDir temp;
        Database database(nt::randomUuid());
        NT_VERIFY(database.open(temp.filePathString("library.sqlite")));
        const std::vector<Track> generated = generatedTracks(400);
        for (const Track &track : generated) NT_VERIFY2(database.upsertTrack(track), database.lastError());
        for (int i = 0; i < 400; i += 7) NT_VERIFY(database.setUserTrackRating(generated[i].path, i % 100));

        const auto compare = [&](const std::string &artist, const std::vector<std::string> &albums) {
            const std::vector<Track> full = artist.empty() ? database.allTracks(albums) : database.tracksForArtist(artist, albums);
            NT_VERIFY(!full.empty());
            const Listing light = listing(database, artist, albums);
            NT_COMPARE(pathsOf(database.tracksForIds(light.ids)), pathsOf(full));
            for (std::size_t i = 0; i < full.size(); ++i) {
                const MusicSort::TrackKeys expected = keysOf(full[i]), &actual = light.keys[i];
                NT_COMPARE(actual.title, expected.title);
                NT_COMPARE(actual.artistName, expected.artistName);
                NT_COMPARE(actual.albumArtistName, expected.albumArtistName);
                NT_COMPARE(actual.albumTitle, expected.albumTitle);
                NT_COMPARE(actual.filename, expected.filename);
                NT_COMPARE(actual.date, expected.date);
                NT_COMPARE(actual.originalDate, expected.originalDate);
                NT_COMPARE(actual.trackNumber, expected.trackNumber);
                NT_COMPARE(actual.discNumber, expected.discNumber);
                NT_COMPARE(actual.effectiveRating0To100, expected.effectiveRating0To100);
                NT_COMPARE(actual.durationMs, expected.durationMs);
                NT_COMPARE(actual.fileMtime, expected.fileMtime);
                NT_COMPARE(actual.fileSize, expected.fileSize);
            }
        };
        compare({}, {});
        compare("Zoë", {});
        compare({}, {"Ada 2", "三線"});
        compare("Zoë", {"Ada 10", "9"});

        std::vector<std::int64_t> ids = listing(database, {}, {}).ids;
        const std::string first = database.tracksForIds({ids[0]}).at(0).path;
        NT_COMPARE(pathsOf(database.tracksForIds({-1, ids[0]})), std::vector<std::string>{first});
    }

    // A remembered order names the store by this revision alone.
    void everySortedColumnChangesTheRevision()
    {
        nt::TempDir temp;
        Database database(nt::randomUuid());
        NT_VERIFY(database.open(temp.filePathString("library.sqlite")));
        const Track track = generatedTracks(1).front();
        NT_VERIFY(database.upsertTrack(track));
        for (const std::string column : {"title", "artist_name", "album_artist_name", "album_title", "filename", "date",
                                         "original_date", "track_number", "disc_number", "duration_ms", "file_mtime",
                                         "file_size", "rating_0_100", "missing"}) {
            const std::string before = database.searchContentState().revisionToken;
            NT_VERIFY(database.sqliteDb().exec("UPDATE tracks SET " + column + " = 77").has_value());
            NT_VERIFY2(database.searchContentState().revisionToken != before, column);
        }
        const std::string before = database.searchContentState().revisionToken;
        NT_VERIFY(database.setUserTrackRating(track.path, 40));
        NT_VERIFY(database.searchContentState().revisionToken != before);
    }

    void everyFieldOfAListingChangesItsKey()
    {
        const TrackListing plain;
        std::vector<TrackListing> listings(9, plain);
        listings[1].artist = "Ada";
        listings[2].albums = {"Ada"};
        listings[3].filter = "Ada";
        listings[4].field = SortField::Title;
        listings[5].direction = SortDirection::Descending;
        listings[6].guessedSongs = true;
        // The same letters, divided in another way.
        listings[7].albums = {"Ada 1", "0"};
        listings[8].albums = {"Ada ", "10"};
        std::vector<std::string> keys;
        for (const TrackListing &listing : listings) keys.push_back(listing.key());
        std::ranges::sort(keys);
        NT_VERIFY(std::ranges::adjacent_find(keys) == keys.end());
        NT_COMPARE(TrackListing{}.key(), plain.key());
    }

    void rememberedOrdersLeaveOldestFirst()
    {
        TrackOrderCache cache;
        const auto ids = std::make_shared<const std::vector<std::int64_t>>(std::vector<std::int64_t>{1});
        for (const std::string key : {"a", "b", "c", "d"}) cache.remember(key, ids);
        NT_VERIFY(cache.find("a") == ids);
        cache.remember("e", ids);
        NT_VERIFY(cache.find("a") == ids && cache.find("e") == ids);
        NT_VERIFY(cache.find("b") == nullptr);
    }
};

NT_MAIN(TrackOrderTest)
