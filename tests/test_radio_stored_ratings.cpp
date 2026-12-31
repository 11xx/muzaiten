#include "reco/SelectedRadioLibrary.h"
#include "search_core_fixture.h"

#include <optional>
#include <string>

using namespace search_fixture;

class RadioStoredRatingsTest final {
public:
    NT_SUITE(RadioStoredRatingsTest)
        NT_CASE(ratingMadeSinceTheIndexWasSavedCounts)
    NT_END_SUITE()

    void ratingMadeSinceTheIndexWasSavedCounts();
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

NT_MAIN(RadioStoredRatingsTest)
