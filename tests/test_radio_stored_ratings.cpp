#include "reco/SelectedRadioLibrary.h"
#include "search_core_fixture.h"

#include <optional>
#include <string>

using namespace search_fixture;

class RadioStoredRatingsTest final {
public:
    NT_SUITE(RadioStoredRatingsTest)
        NT_CASE(ratingMadeSinceTheIndexWasSavedCounts)
        NT_CASE(olderReaderLeavesANewerRating)
    NT_END_SUITE()

    void ratingMadeSinceTheIndexWasSavedCounts();
    void olderReaderLeavesANewerRating();
};

namespace {

// The ratings Radio weighs songs by, read the way a new process reads them.
SelectedRadioLibrary::Files songs(const Fixture &fixture)
{
    CatalogueRegistry::invalidate(fixture.indexPath());
    Database config("radio-stored-ratings");
    NT_VERIFY2(config.openReadOnly(fixture.libraryDb), config.lastError());
    const auto store = domain::CoreStore::open(*fixture.core);
    NT_VERIFY(store.has_value());
    auto files = SelectedRadioLibrary::read(*store, config, fixture.core.get());
    NT_VERIFY2(files.has_value(), files ? "" : files.error().detail);
    return std::move(*files);
}

} // namespace

void RadioStoredRatingsTest::ratingMadeSinceTheIndexWasSavedCounts()
{
    Fixture fixture;
    fixture.open();
    fixture.rate(fixture.borealis, 40);
    auto files = songs(fixture);
    NT_COMPARE(files.at(fixture.aurora).track.effectiveRating0To100, Rating::unset);
    NT_COMPARE(files.at(fixture.borealis).track.effectiveRating0To100, 40);
    NT_COMPARE(fixture.savedRating(fixture.borealis), std::optional<int>(40));

    // Rating a song keeps the saved index current.
    const std::string before = fixture.stamp();
    fixture.rate(fixture.aurora, 90);
    fixture.rate(fixture.borealis, std::nullopt);
    NT_COMPARE(fixture.stamp(), before);

    files = songs(fixture);
    NT_COMPARE(files.at(fixture.aurora).track.effectiveRating0To100, 90);
    NT_COMPARE(files.at(fixture.borealis).track.effectiveRating0To100, Rating::unset);
}

void RadioStoredRatingsTest::olderReaderLeavesANewerRating()
{
    Fixture fixture;
    fixture.open();
    fixture.rate(fixture.borealis, 20);
    (void)songs(fixture);
    const auto shared = CatalogueRegistry::deltaFor(fixture.indexPath());
    const auto shown = [&] {
        const auto edit = shared->ratingFor(fixture.borealis, {}, {}, {});
        return edit ? edit->effectiveRating : Rating::unset;
    };
    Database config("radio-older-reader");
    NT_VERIFY2(config.openReadOnly(fixture.libraryDb), config.lastError());

    // The reader opens the store, then a listener changes the rating.
    const auto readAt = shared->version();
    auto older = domain::CoreStore::open(*fixture.core);
    NT_VERIFY(older.has_value());
    NT_VERIFY(older->installation().has_value());
    fixture.rate(fixture.borealis, 90);
    shared->setRatingByPath(fixture.borealis, 90);

    const auto files = SelectedRadioLibrary::read(*older, config, fixture.core.get());
    NT_VERIFY2(files.has_value(), files ? "" : files.error().detail);
    NT_COMPARE(shown(), 90);
    const auto opened = SelectedRadioLibrary::openSnapshot(*older, config, *fixture.core, true, readAt);
    NT_VERIFY2(opened.has_value(), opened ? "" : opened.error().detail);
    NT_COMPARE(shown(), 90);

    // Nor does an index that such a reader has to build drop it.
    NT_VERIFY(std::filesystem::remove(fixture.indexPath()));
    CatalogueRegistry::publishCached(fixture.indexPath(), {}, std::nullopt, false);
    const auto rebuilt = SelectedRadioLibrary::openSnapshot(*older, config, *fixture.core, true, readAt);
    NT_VERIFY2(rebuilt.has_value() && rebuilt->snapshot, rebuilt ? "" : rebuilt.error().detail);
    NT_COMPARE(shown(), 90);
}

NT_MAIN(RadioStoredRatingsTest)
