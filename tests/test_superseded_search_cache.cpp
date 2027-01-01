#include "search_core_fixture.h"
#include "search/IndexCache.h"

#include <filesystem>
#include <string>

using namespace search_fixture;

namespace {

// Writes the older cache of the store as a player without the mapped index does.
void writeOlderCache(const Fixture &fixture, const std::string &path)
{
    Database config("superseded-cache");
    NT_VERIFY2(config.openReadOnly(fixture.libraryDb), config.lastError());
    NT_VERIFY(config.beginTransaction());
    const Search::SelectedSearchSource source(config, *fixture.core);
    NT_VERIFY(Search::IndexCache::write(path, source.signature(), source.read([] { return false; })));
    config.rollbackTransaction();
}

} // namespace

class SupersededSearchCacheTest final {
public:
    NT_SUITE(SupersededSearchCacheTest)
        NT_CASE(mappedIndexLeavesNoOlderCache)
        NT_CASE(preparationAnswersNobody)
    NT_END_SUITE()

    void mappedIndexLeavesNoOlderCache();
    void preparationAnswersNobody();
};

void SupersededSearchCacheTest::mappedIndexLeavesNoOlderCache()
{
    Fixture fixture;
    fixture.open();
    const std::string older = Search::scopedCachePath(fixture.core.get());
    {
        SearchSession first(fixture);
        NT_VERIFY(first.waitForWrites(1));
        NT_COMPARE(first.find("aurora"), Titles{"Aurora"});
    }
    NT_VERIFY(nt::fileExists(fixture.indexPath()));
    NT_VERIFY(!nt::fileExists(older));

    // A player without the mapped index left its cache. One of another store
    // generation is not ours to judge.
    writeOlderCache(fixture, older);
    const std::string otherGeneration = older + ".other-generation";
    std::filesystem::copy_file(older, otherGeneration);
    CatalogueRegistry::invalidate(fixture.indexPath());
    {
        SearchSession second(fixture);
        NT_COMPARE(second.decision(), std::string("hit"));
        NT_COMPARE(second.find("borealis"), Titles{"Borealis"});
    }
    NT_VERIFY(!nt::fileExists(older));
    NT_VERIFY(nt::fileExists(otherGeneration));
}

// A warmed index reports nothing and removes nothing. The next check decides
// whether it is used, and drops it when its folder was disabled.
void SupersededSearchCacheTest::preparationAnswersNobody()
{
    Fixture fixture;
    fixture.open();
    const auto root = [&](bool enabled) {
        Database config("superseded-cache-root");
        NT_VERIFY2(config.open(fixture.libraryDb), config.lastError());
        ScanRoot scan;
        for (const auto &held : config.scanRoots()) scan = held;
        scan.path = fixture.music.string();
        scan.name = "music";
        scan.scanEnabled = true;
        scan.libraryEnabled = enabled;
        NT_VERIFY2(config.saveScanRoot(scan), config.lastError());
    };
    root(true);
    {
        SearchSession first(fixture);
        NT_VERIFY(first.waitForWrites(1));
    }
    const std::string older = Search::scopedCachePath(fixture.core.get());
    writeOlderCache(fixture, older);
    for (const bool disabled : {false, true}) {
        int reports = 0, loaded = 0, found = -1;
        std::string decision;
        Search::SearchWorker worker(StoreGeneration::select().inputFile(fixture.libraryDb), {}, fixture.core);
        worker.indexLoaded.connect([&](int) { ++reports; ++loaded; });
        worker.indexRefreshed.connect([&](int) { ++reports; });
        worker.indexRefreshing.connect([&] { ++reports; });
        worker.cacheDecision.connect([&](const std::string &reason, std::int64_t) { ++reports; decision = reason; });
        worker.resultsReady.connect(
            [&](std::uint64_t, const std::vector<Search::ScoredResult> &results, int, int) { found = static_cast<int>(results.size()); });
        worker.prepareIndex();
        NT_COMPARE(reports, 0);
        NT_COMPARE(nt::fileExists(older), !disabled);

        if (disabled) root(false);
        worker.buildIndex();
        // Whoever asks before the answer does not see the disabled folder.
        worker.submitQuery(1, "aurora", false);
        NT_VERIFY(nt::waitFor([&] { return found >= 0; }, 10000));
        NT_COMPARE(found, disabled ? 0 : 1);
        NT_VERIFY(nt::waitFor([&] { return loaded > 0; }, 10000));
        if (!disabled) NT_COMPARE(decision, std::string("hit"));
        NT_VERIFY(!nt::fileExists(older));
    }
}

NT_MAIN(SupersededSearchCacheTest)
