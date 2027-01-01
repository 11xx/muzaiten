#include "search_core_fixture.h"

#include "cli/SearchCli.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace search_fixture;

class StoredRatingsTest final {
public:
    NT_SUITE(StoredRatingsTest)
        NT_CASE(ratingMadeWhileSearchIsClosedIsFound)
        NT_CASE(ratingMadeWithoutNoticeIsFoundOnRefresh)
        NT_CASE(listOfAnotherReaderGetsTheStoredRatings)
        NT_CASE(ratingMadeDuringABuildStaysShared)
        NT_CASE(commandLineSearchReadsStoredRatings)
        NT_CASE(ownRecordingOutranksTheObservedOne)
        NT_CASE(laterRatingOfAnotherFileWins)
    NT_END_SUITE()

    void ratingMadeWhileSearchIsClosedIsFound();
    void ratingMadeWithoutNoticeIsFoundOnRefresh();
    void listOfAnotherReaderGetsTheStoredRatings();
    void ratingMadeDuringABuildStaysShared();
    void commandLineSearchReadsStoredRatings();
    void ownRecordingOutranksTheObservedOne();
    void laterRatingOfAnotherFileWins();
};

void StoredRatingsTest::ratingMadeWhileSearchIsClosedIsFound()
{
    Fixture fixture;
    fixture.open();
    fixture.rate(fixture.borealis, 40);
    {
        SearchSession first(fixture);
        NT_VERIFY(first.waitForWrites(1));
        NT_COMPARE(first.find("rating:>=80"), Titles{});
        NT_COMPARE(first.find("rating:=40"), Titles{"Borealis"});
    }
    const std::string before = fixture.stamp();
    fixture.rate(fixture.aurora, 90);
    fixture.rate(fixture.borealis, std::nullopt);
    NT_COMPARE(fixture.stamp(), before);

    // Nothing of the first run survives in memory.
    CatalogueRegistry::invalidate(fixture.indexPath());
    {
        SearchSession second(fixture);
        NT_COMPARE(second.decision(), std::string("hit"));
        NT_COMPARE(second.find("rating:>=80"), Titles{"Aurora"});
        NT_COMPARE(second.find("rating:=40"), Titles{});
        const auto delta = CatalogueRegistry::deltaFor(fixture.indexPath());
        const auto edit = delta->ratingFor(fixture.aurora, {}, {}, {});
        NT_VERIFY(edit.has_value());
        NT_COMPARE(edit->effectiveRating, 90);
        NT_VERIFY(second.waitForWrites(1));
    }
    NT_COMPARE(fixture.savedRating(fixture.aurora), std::optional<int>(90));
    NT_COMPARE(fixture.savedRating(fixture.borealis), std::optional<int>(Rating::unset));
}

void StoredRatingsTest::ratingMadeWithoutNoticeIsFoundOnRefresh()
{
    Fixture fixture;
    fixture.open();
    SearchSession session(fixture);
    NT_VERIFY(session.waitForWrites(1));
    fixture.rate(fixture.aurora, 70);
    session.load();
    NT_COMPARE(session.find("rating:=70"), Titles{"Aurora"});
}

// Search asks for a build and gets a list that was stored before the rating.
void StoredRatingsTest::listOfAnotherReaderGetsTheStoredRatings()
{
    Fixture fixture;
    fixture.open();
    {
        SearchSession first(fixture);
        NT_VERIFY(first.waitForWrites(1));
    }
    fixture.rate(fixture.aurora, 90);
    CatalogueRegistry::invalidate(fixture.indexPath());
    // An unreadable older cache sends Search to a build of its own.
    NT_VERIFY(nt::writeFile(Search::scopedCachePath(fixture.core.get()), std::string("unreadable")));
    SearchSession second(fixture);
    NT_COMPARE(second.decision(), std::string("invalid-cache"));
    NT_COMPARE(second.find("rating:>=80"), Titles{"Aurora"});
}

// The build reads 90 from Core. The rating that follows while it runs is newer,
// also for the queue and Radio, which read the shared one.
void StoredRatingsTest::ratingMadeDuringABuildStaysShared()
{
    Fixture fixture;
    fixture.open();
    SearchSession session(fixture);
    NT_VERIFY(session.waitForWrites(1));
    fixture.rate(fixture.aurora, 90);
    CatalogueRegistry::invalidate(fixture.indexPath());
    NT_VERIFY(nt::writeFile(Search::scopedCachePath(fixture.core.get()), std::string("unreadable")));
    Search::SearchWorker other(StoreGeneration::select().inputFile(fixture.libraryDb), {}, fixture.core);
    std::string decision;
    bool loaded = false;
    other.cacheDecision.connect([&](const std::string &reason, std::int64_t) { decision = reason; });
    other.indexLoaded.connect([&](int) { loaded = true; });
    other.buildIndex();
    NT_COMPARE(decision, std::string("invalid-cache"));
    other.updateTrackRating(fixture.aurora, 70, {});
    NT_VERIFY(!loaded);
    NT_TRY_VERIFY(loaded);
    const auto rating = CatalogueRegistry::deltaFor(fixture.indexPath())->ratingFor(fixture.aurora, {}, {}, {});
    NT_VERIFY(rating.has_value());
    NT_COMPARE(static_cast<int>(rating->effectiveRating), 70);
}

void StoredRatingsTest::commandLineSearchReadsStoredRatings()
{
    Fixture fixture;
    fixture.open();
    const auto ratingOf = [&](const std::string &path, bool refresh) -> std::optional<int> {
        CatalogueRegistry::invalidate(fixture.indexPath());
        Search::SearchIndex index;
        const auto loaded = SearchCli::loadIndex(StoreGeneration::select().inputFile(fixture.libraryDb), index, refresh, fixture.core);
        NT_VERIFY2(loaded.ok, loaded.error);
        for (const auto &record : index.records()) {
            if (record.path == path) return record.rating0To100;
        }
        return std::nullopt;
    };
    {
        SearchSession session(fixture);
        NT_VERIFY(session.waitForWrites(1));
    }
    fixture.rate(fixture.aurora, 90);
    NT_COMPARE(ratingOf(fixture.aurora, false), std::optional<int>(90));
    fixture.rate(fixture.aurora, 30);
    NT_COMPARE(ratingOf(fixture.aurora, true), std::optional<int>(30));
    NT_COMPARE(ratingOf(fixture.aurora, false), std::optional<int>(30));
    fixture.rate(fixture.aurora, 70);
    NT_COMPARE(ratingOf(fixture.aurora, false), std::optional<int>(70));
}

void StoredRatingsTest::ownRecordingOutranksTheObservedOne()
{
    Search::StoredRatings ratings{{"rec_own", 60}, {"rec_observed", 20}};
    NT_COMPARE(Search::storedRating(ratings, "rec_own", "rec_observed"), std::optional<int>(60));
    NT_COMPARE(Search::storedRating(ratings, "rec_other", "rec_observed"), std::optional<int>(20));
    NT_COMPARE(Search::storedRating(ratings, "rec_other", {}), std::optional<int>());

    std::vector<Search::SearchRecord> records(3);
    const auto place = [&](std::size_t row, std::string path, std::string recording, std::string observed) {
        records[row].path = std::move(path);
        LocalCatalogueIdentity identity;
        identity.recording = std::move(recording);
        identity.canonicalRecording = identity.recording;
        identity.observedRecording = std::move(observed);
        records[row].localCatalogue = std::move(identity);
        records[row].rating0To100 = 40;
    };
    place(0, "/music/own.flac", "rec_own", "rec_observed");
    place(1, "/music/bound.flac", "rec_other", "rec_observed");
    place(2, "/music/unrated.flac", "rec_unrated", "rec_unrated");
    Search::SearchIndex index;
    index.build(records);
    NT_VERIFY(index.applyStoredRatings(ratings));
    NT_COMPARE(index.records()[0].rating0To100, 60);
    NT_COMPARE(index.records()[1].rating0To100, 20);
    NT_COMPARE(index.records()[2].rating0To100, 40);
    NT_VERIFY(!index.applyStoredRatings(ratings));
}

// Two files hold one recording. Rating one and then the other leaves both with
// the second rating.
void StoredRatingsTest::laterRatingOfAnotherFileWins()
{
    muzaiten::projections::CatalogueDelta delta;
    delta.setRatingByPath("/music/first.flac", 80);
    delta.setRatingByRecording("rec_shared", 80);
    delta.setRatingByPath("/music/second.flac", 40);
    delta.setRatingByRecording("rec_shared", 40);
    const auto first = delta.ratingFor("/music/first.flac", "rec_shared", "rec_shared", {});
    NT_VERIFY(first.has_value());
    NT_COMPARE(first->effectiveRating, 40);
}

NT_MAIN(StoredRatingsTest)
