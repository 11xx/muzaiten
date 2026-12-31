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
    NT_END_SUITE()

    void mappedIndexLeavesNoOlderCache();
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

NT_MAIN(SupersededSearchCacheTest)
