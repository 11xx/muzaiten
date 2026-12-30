#include "NativeTest.h"
#include "search/RankConfig.h"
#include "search/ResultRanker.h"
#include "search/SearchIndex.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

using namespace Search;

namespace {

std::string asciiLower(std::string_view s)
{
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

SearchRecord makeRec(std::string_view title, std::string_view codec, int sampleRate,
                     int bitrate, std::string_view path = {}, std::string_view artist = {})
{
    SearchRecord r;
    r.title = std::string(title);
    r.codec = std::string(codec);
    r.sampleRateHz = sampleRate;
    r.bitrateKbps = bitrate;
    r.channels = 2;
    r.artistName = std::string(artist);
    r.albumArtistName = std::string(artist);
    r.path = std::string(path);
    r.normTitle = asciiLower(title);
    r.normArtist = asciiLower(artist);
    r.normAlbumArtist = asciiLower(artist);
    r.normPath = asciiLower(path);
    return r;
}

ScoredResult sr(const SearchRecord &rec, int score)
{
    ScoredResult s;
    s.rec = rec;
    s.score = score;
    return s;
}

RankRule rule(RankKind kind, MusicSort::SortDirection dir = MusicSort::SortDirection::Descending,
              MusicSort::SortField field = MusicSort::SortField::AlbumArtist,
              std::string_view param = {})
{
    return RankRule{kind, field, std::string(param), dir, true};
}

} // namespace

class TestResultRanker final {
public:
    NT_SUITE(TestResultRanker)
        NT_CASE(qualityScoreOrdering)
        NT_CASE(relevancePrimaryQualityTiebreak)
        NT_CASE(relevanceStillWinsWhenAbove)
        NT_CASE(qualityAboveRelevanceReorders)
        NT_CASE(preferredDirectoryBoost)
        NT_CASE(preferredDirectoryWithAlternateReadings)
        NT_CASE(musicFieldArtistSort)
        NT_CASE(emptyRulesKeepsRelevanceOrder)
    NT_END_SUITE()

    void qualityScoreOrdering()
    {
        const int flac96 = audioQualityScore(makeRec("a", "flac", 96000, 0));
        const int flac44 = audioQualityScore(makeRec("a", "flac", 44100, 0));
        const int mp3_320 = audioQualityScore(makeRec("a", "mp3", 44100, 320));
        const int mp3_128 = audioQualityScore(makeRec("a", "mp3", 44100, 128));
        NT_VERIFY(flac96 > flac44);
        NT_VERIFY(flac44 > mp3_320);
        NT_VERIFY(mp3_320 > mp3_128);
    }

    void relevancePrimaryQualityTiebreak()
    {
        // Same relevance; quality should decide. Default order: Relevance, Quality.
        std::vector<ScoredResult> results = {
            sr(makeRec("Song A", "mp3", 44100, 320), 100),
            sr(makeRec("Song B", "flac", 96000, 0), 100),
        };
        RankConfig cfg;
        cfg.rules = {rule(RankKind::Relevance), rule(RankKind::AudioQuality)};
        ResultRanker(cfg).sort(results);
        NT_COMPARE(results[0].rec.title, std::string("Song B")); // hi-res first on the tie
    }

    void relevanceStillWinsWhenAbove()
    {
        // Different relevance with Relevance on top: relevance order preserved.
        std::vector<ScoredResult> results = {
            sr(makeRec("Low rel hi-res", "flac", 96000, 0), 50),
            sr(makeRec("High rel lossy", "mp3", 44100, 128), 500),
        };
        RankConfig cfg;
        cfg.rules = {rule(RankKind::Relevance), rule(RankKind::AudioQuality)};
        ResultRanker(cfg).sort(results);
        NT_COMPARE(results[0].rec.title, std::string("High rel lossy"));
    }

    void qualityAboveRelevanceReorders()
    {
        std::vector<ScoredResult> results = {
            sr(makeRec("Low rel hi-res", "flac", 96000, 0), 50),
            sr(makeRec("High rel lossy", "mp3", 44100, 128), 500),
        };
        RankConfig cfg;
        cfg.rules = {rule(RankKind::AudioQuality), rule(RankKind::Relevance)};
        ResultRanker(cfg).sort(results);
        NT_COMPARE(results[0].rec.title, std::string("Low rel hi-res"));
    }

    void preferredDirectoryBoost()
    {
        std::vector<ScoredResult> results = {
            sr(makeRec("Outside", "flac", 96000, 0, "/gak/other/a.flac"), 100),
            sr(makeRec("SiblingPrefix", "flac", 96000, 0, "/gak/fav-extra/c.flac"), 100),
            sr(makeRec("Inside", "mp3", 44100, 128, "/gak/fav/b.mp3"), 100),
        };
        RankConfig cfg;
        cfg.rules = {rule(RankKind::PreferredDirectory, MusicSort::SortDirection::Descending,
                          MusicSort::SortField::AlbumArtist, "/gak/fav")};
        ResultRanker(cfg).sort(results);
        NT_COMPARE(results[0].rec.title, std::string("Inside"));
        NT_COMPARE(results[1].rec.title, std::string("Outside"));
        NT_COMPARE(results[2].rec.title, std::string("SiblingPrefix"));
    }

    void preferredDirectoryWithAlternateReadings()
    {
        // The rule and the path both have several folded forms here.
        SearchRecord outside = makeRec("Outside", "flac", 96000, 0, "/music/other/a.flac");
        SearchRecord inside = makeRec("Inside", "mp3", 44100, 128, "/music/坂本龍一/b.mp3");
        foldRecordNorms(outside);
        foldRecordNorms(inside);
        std::vector<ScoredResult> results = {sr(outside, 100), sr(inside, 100)};
        RankConfig cfg;
        cfg.rules = {rule(RankKind::PreferredDirectory, MusicSort::SortDirection::Descending,
                          MusicSort::SortField::AlbumArtist, "/music/坂本龍一/")};
        ResultRanker(cfg).sort(results);
        NT_COMPARE(results[0].rec.title, std::string("Inside"));
    }

    void musicFieldArtistSort()
    {
        std::vector<ScoredResult> results = {
            sr(makeRec("t1", "flac", 44100, 0, {}, "Zappa"), 100),
            sr(makeRec("t2", "flac", 44100, 0, {}, "Adele"), 100),
        };
        RankConfig cfg;
        cfg.rules = {rule(RankKind::MusicField, MusicSort::SortDirection::Ascending,
                          MusicSort::SortField::Artist)};
        ResultRanker(cfg).sort(results);
        NT_COMPARE(results[0].rec.artistName, std::string("Adele")); // A before Z ascending
    }

    void emptyRulesKeepsRelevanceOrder()
    {
        std::vector<ScoredResult> results = {
            sr(makeRec("First", "mp3", 44100, 128), 500),
            sr(makeRec("Second", "flac", 96000, 0), 50),
        };
        RankConfig cfg; // no rules
        ResultRanker(cfg).sort(results);
        NT_COMPARE(results[0].rec.title, std::string("First"));
    }
};

NT_MAIN(TestResultRanker)
