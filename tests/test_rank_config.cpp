#include "NativeTest.h"
#include "search/RankConfig.h"

#include <cstddef>
#include <string>

using namespace Search;

class TestRankConfig final {
public:
    NT_SUITE(TestRankConfig)
        NT_CASE(defaultHasRelevanceQualityLibrary)
        NT_CASE(jsonRoundTrip)
        NT_CASE(emptyStringFallsBackToDefault)
    NT_END_SUITE()

    void defaultHasRelevanceQualityLibrary()
    {
        const RankConfig c = RankConfig::defaultConfig();
        NT_COMPARE(c.rules.size(), std::size_t{3});
        NT_COMPARE(c.rules[0].kind, RankKind::Relevance);
        NT_COMPARE(c.rules[1].kind, RankKind::AudioQuality);
        NT_COMPARE(c.rules[2].kind, RankKind::LibraryOrder);
        NT_VERIFY(c.excludes.empty());
    }

    void jsonRoundTrip()
    {
        RankConfig c;
        c.rules.push_back({RankKind::AudioQuality, MusicSort::SortField::AlbumArtist, {},
                           MusicSort::SortDirection::Descending, true});
        c.rules.push_back({RankKind::PreferredDirectory, MusicSort::SortField::AlbumArtist,
                           "/gak/hires", MusicSort::SortDirection::Descending, true});
        c.rules.push_back({RankKind::MusicField, MusicSort::SortField::Year, {},
                           MusicSort::SortDirection::Ascending, false});
        c.excludes.push_back({"*/Podcasts/*", ExcludeScope::Path});
        c.excludes.push_back({"*live*", ExcludeScope::AnyField});

        const RankConfig back = RankConfig::fromJsonString(c.toJsonString());
        NT_COMPARE(back.rules.size(), std::size_t{3});
        NT_COMPARE(back.rules[0].kind, RankKind::AudioQuality);
        NT_COMPARE(back.rules[1].kind, RankKind::PreferredDirectory);
        NT_COMPARE(back.rules[1].param, std::string("/gak/hires"));
        NT_COMPARE(back.rules[2].kind, RankKind::MusicField);
        NT_COMPARE(back.rules[2].field, MusicSort::SortField::Year);
        NT_COMPARE(back.rules[2].enabled, false);
        NT_COMPARE(back.excludes.size(), std::size_t{2});
        NT_COMPARE(back.excludes[0].glob, std::string("*/Podcasts/*"));
        NT_COMPARE(back.excludes[1].scope, ExcludeScope::AnyField);
    }

    void emptyStringFallsBackToDefault()
    {
        const RankConfig c = RankConfig::fromJsonString("");
        NT_COMPARE(c.rules.size(), std::size_t{3});
        NT_COMPARE(c.rules[0].kind, RankKind::Relevance);
    }
};

NT_MAIN(TestRankConfig)
