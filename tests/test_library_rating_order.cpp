#include "runtime/LibraryReader.h"
#include "search_core_fixture.h"

#include <optional>
#include <string>
#include <vector>

using namespace search_fixture;

class LibraryRatingOrderTest final {
public:
    NT_SUITE(LibraryRatingOrderTest)
        NT_CASE(ratingMadeSinceTheIndexWasSavedMovesTheSong)
    NT_END_SUITE()

    void ratingMadeSinceTheIndexWasSavedMovesTheSong();
};

namespace {

using Query = LibraryReader::CatalogueQuery;

// The library as the desktop lists it, best rating first.
LibraryReader::CatalogueRows byRating(const Fixture &fixture, Query::Page page)
{
    CatalogueRegistry::invalidate(fixture.indexPath());
    LibraryReader::Paths paths;
    paths.library = StoreGeneration::select().inputFile(fixture.libraryDb);
    LibraryReader reader(paths, fixture.core);
    Query query{.page = page};
    query.showPlaceholders = false;
    query.allArtists = true;
    query.sortField = MusicSort::SortField::Rating;
    query.sortDescending = true;
    query.applySlice = true;
    query.sliceOffset = 0;
    query.sliceLimit = 50;
    std::optional<Async::Result<LibraryReader::CatalogueRows>> answer;
    reader.localCatalogue(reader.aliveToken(), 1, query, [&](auto result) { answer = std::move(result); });
    NT_VERIFY(nt::waitFor([&] { return answer.has_value(); }, 10000));
    NT_VERIFY2(answer->ok() && answer->value.has_value(), answer->error.message);
    // The first listing also writes the index that later ones open.
    NT_VERIFY(nt::waitFor([&] {
        const auto saved = CatalogueSnapshot::open(fixture.indexPath(), {});
        return saved && saved->hasBrowseSection();
    }, 10000));
    return std::move(*answer->value);
}

Titles titles(const LibraryReader::CatalogueRows &rows)
{
    Titles out;
    for (const auto &track : rows.tracks) out.push_back(track.title);
    for (const auto &album : rows.albums) out.push_back(album.title);
    return out;
}

} // namespace

void LibraryRatingOrderTest::ratingMadeSinceTheIndexWasSavedMovesTheSong()
{
    Fixture fixture;
    fixture.open();
    const std::string cirrus = (fixture.music / "cirrus.wav").string();
    NT_VERIFY(writeToneWav(cirrus, 3600));
    const auto begun = fixture.submit(domain::BeginFileScan{fixture.music.string()});
    NT_VERIFY(begun.has_value() && begun->fileScan.has_value());
    fixture.scan(*begun->fileScan, cirrus, "Cirrus", "High Clouds");

    fixture.rate(fixture.borealis, 60);
    fixture.rate(cirrus, 40);
    NT_COMPARE(titles(byRating(fixture, Query::Page::Tracks)), (Titles{"Borealis", "Cirrus", "Aurora"}));
    NT_COMPARE(titles(byRating(fixture, Query::Page::Albums)), (Titles{"Night Sky", "High Clouds"}));

    // Rating a song keeps the saved index current.
    const std::string before = fixture.stamp();
    fixture.rate(cirrus, 90);
    fixture.rate(fixture.borealis, 20);
    NT_COMPARE(fixture.stamp(), before);

    const auto tracks = byRating(fixture, Query::Page::Tracks);
    NT_COMPARE(titles(tracks), (Titles{"Cirrus", "Borealis", "Aurora"}));
    NT_COMPARE(tracks.tracks.front().effectiveRating0To100, 90);
    NT_COMPARE(titles(byRating(fixture, Query::Page::Albums)), (Titles{"High Clouds", "Night Sky"}));
}

NT_MAIN(LibraryRatingOrderTest)
