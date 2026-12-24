#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "features/QueryVectorCache.h"

#include <string>
#include <vector>

namespace {

QueryVectorCache::Identity identity()
{
    return {"clap", "laion-clap-music-audioset",
            "fae3e9c0", "clap-htsat-base-audio-window-v1", 4};
}

std::vector<float> sampleVector()
{
    return {0.5F, -0.25F, 0.125F, 0.8125F};
}

} // namespace

class TestQueryVectorCache final {
public:
    NT_SUITE(TestQueryVectorCache)
        NT_CASE(missThenStoreThenHit)
        NT_CASE(normalizesWhitespace)
        NT_CASE(rejectsIdentityMismatch)
        NT_CASE(rejectsWrongDimension)
        NT_CASE(survivesReopen)
    NT_END_SUITE()

    void missThenStoreThenHit();
    void normalizesWhitespace();
    void rejectsIdentityMismatch();
    void rejectsWrongDimension();
    void survivesReopen();
};

void TestQueryVectorCache::missThenStoreThenHit()
{
    nt::TempDir dir;
    QueryVectorCache cache(dir.filePathString("q.sqlite"));
    NT_VERIFY(cache.isOpen());

    NT_VERIFY(cache.lookup(identity(), "melancholic shoegaze").empty());
    NT_VERIFY(cache.store(identity(), "melancholic shoegaze", sampleVector()));
    NT_COMPARE(cache.lookup(identity(), "melancholic shoegaze"), sampleVector());
}

void TestQueryVectorCache::normalizesWhitespace()
{
    nt::TempDir dir;
    QueryVectorCache cache(dir.filePathString("q.sqlite"));
    NT_VERIFY(cache.store(identity(), "  piano   jazz  ", sampleVector()));
    NT_COMPARE(cache.lookup(identity(), "piano jazz"), sampleVector());
}

void TestQueryVectorCache::rejectsIdentityMismatch()
{
    nt::TempDir dir;
    QueryVectorCache cache(dir.filePathString("q.sqlite"));
    NT_VERIFY(cache.store(identity(), "dark ambient", sampleVector()));

    QueryVectorCache::Identity revised = identity();
    revised.featureRevision = "clap-htsat-base-audio-window-v2";
    NT_VERIFY(cache.lookup(revised, "dark ambient").empty());

    QueryVectorCache::Identity otherModel = identity();
    otherModel.model = "other-model";
    NT_VERIFY(cache.lookup(otherModel, "dark ambient").empty());
}

void TestQueryVectorCache::rejectsWrongDimension()
{
    nt::TempDir dir;
    QueryVectorCache cache(dir.filePathString("q.sqlite"));
    NT_VERIFY(!cache.store(identity(), "dark ambient", {0.5F, 0.5F}));

    NT_VERIFY(cache.store(identity(), "dark ambient", sampleVector()));
    QueryVectorCache::Identity wider = identity();
    wider.vectorDimension = 8;
    NT_VERIFY(cache.lookup(wider, "dark ambient").empty());
}

void TestQueryVectorCache::survivesReopen()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("q.sqlite");
    {
        QueryVectorCache cache(path);
        NT_VERIFY(cache.store(identity(), "rainy morning", sampleVector()));
    }
    QueryVectorCache cache(path);
    NT_COMPARE(cache.lookup(identity(), "rainy morning"), sampleVector());
}

NT_MAIN(TestQueryVectorCache)
