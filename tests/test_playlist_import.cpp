#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/Utf8.h"
#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistMatcher.h"
#include "playlist/import/YouTubeImport.h"
#include "search/SearchIndex.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <sys/stat.h>

using namespace PlaylistImport;
namespace native = muzaiten::native;

namespace {

Search::SearchRecord makeRecord(const std::string &title,
                                const std::string &artist,
                                const std::string &album,
                                const std::string &path,
                                std::int64_t durationMs = 0)
{
    Search::SearchRecord r;
    r.title           = title;
    r.artistName      = artist;
    r.albumArtistName = artist;
    r.albumTitle      = album;
    const auto slash  = path.rfind('/');
    r.filename        = slash != std::string::npos ? path.substr(slash + 1) : path;
    r.path            = path;
    r.durationMs      = durationMs;
    r.normTitle       = native::toLowerUnicode(title);
    r.normArtist      = native::toLowerUnicode(artist);
    r.normAlbumArtist = r.normArtist;
    r.normAlbum       = native::toLowerUnicode(album);
    r.normFilename    = native::toLowerUnicode(r.filename);
    r.normPath        = native::toLowerUnicode(path);
    return r;
}

} // namespace

class TestPlaylistImport final {
public:
    NT_SUITE(TestPlaylistImport)
        NT_CASE(parseLine_artistTitle)
        NT_CASE(parseLine_numberedWithDuration)
        NT_CASE(parseLine_enDash)
        NT_CASE(parseLine_noSeparator)
        NT_CASE(parse_plainTextSkipsBlanksAndComments)
        NT_CASE(parse_m3uExtinf)
        NT_CASE(parse_csvOurExport)
        NT_CASE(parse_csvForeignHeader)
        NT_CASE(parse_jsonlItems)
        NT_CASE(parse_jsonlHeaderAndTolerance)
        NT_CASE(parse_jsonlAddedAtNumericStringAndInvalidValues)
        NT_CASE(parse_jsonlHeaderOnlyWhenFirst)
        NT_DATA_CASE(parse_cancelled)
        NT_CASE(parse_csvFallbackAndBlankFirstLine)
        NT_CASE(stripTitleNoise_packaging)
        NT_CASE(normalizeForMatch_strips)
        NT_CASE(match_uniqueTitleArtist)
        NT_CASE(match_noisyTitleStillMatches)
        NT_CASE(match_duplicateTrackIsMultiMatch)
        NT_CASE(match_albumTiebreakerResolvesDuplicate)
        NT_CASE(match_unknownIsPending)
        NT_CASE(match_confidentHitIsMatched)
        NT_CASE(match_relaxedFallbackIsApproximate)
        NT_CASE(match_radioEditNoiseStripped)
        NT_CASE(match_longFieldMagnetNotClaimed)
        NT_CASE(match_noTitleOverlapIsNotMatched)
        NT_CASE(match_versionDiscriminatorPicksRightCopy)
        NT_CASE(match_ambiguousVersionsStayMulti)
        NT_CASE(match_separatorVariantStillResolves)
        NT_CASE(match_titleAnchoredArtistSubsetIsMatched)
        NT_CASE(match_shorterCreditResolvesAtScopedTier)
        NT_CASE(match_titleAnchoredDisjointArtistNotAdmitted)
        NT_CASE(match_titleAnchoredCloseCopiesStayMulti)
        NT_CASE(match_titleAnchoredSkippedInExactOnly)
        NT_CASE(artistCreditsAgree_tokenSubset)
        NT_CASE(match_directPathWins)
        NT_CASE(youtube_entriesFromJson)
        NT_CASE(youtube_urlDetection)
        NT_CASE(youtube_rejectsFlagInjectionAndPassesDoubleDash)
        NT_CASE(match_foreignPathFallsBackToBasename)
    NT_END_SUITE()

    void initTestCase()
    {
        std::vector<Search::SearchRecord> records;
        records.push_back(makeRecord("So What", "Miles Davis",
                                     "Kind of Blue",
                                     "/music/miles/kind-of-blue/01 So What.flac",
                                     9 * 60000));
        records.push_back(makeRecord("Blue in Green", "Miles Davis",
                                     "Kind of Blue",
                                     "/music/miles/kind-of-blue/03 Blue in Green.flac",
                                     5 * 60000 + 37000));
        // Same song twice (different albums) -> MultiMatch unless a tiebreaker decides.
        records.push_back(makeRecord("Hey Jude", "The Beatles",
                                     "Past Masters",
                                     "/music/beatles/past-masters/hey jude.flac",
                                     7 * 60000 + 11000));
        records.push_back(makeRecord("Hey Jude", "The Beatles",
                                     "1967-1970",
                                     "/music/beatles/1967-1970/hey jude.mp3",
                                     7 * 60000 + 5000));
        records.push_back(makeRecord("Karma Police", "Radiohead",
                                     "OK Computer",
                                     "/music/radiohead/ok-computer/06 Karma Police.flac",
                                     4 * 60000 + 21000));
        // Short, specific track for the radio-edit-noise + coverage cases.
        records.push_back(makeRecord("Skinnyman", "Static-X",
                                     "Start A War",
                                     "/music/static-x/start-a-war/06 Skinnyman.flac",
                                     3 * 60000 + 12000));
        // A long-title "magnet": its length makes it a fuzzy subsequence for almost
        // any short query, so the coverage guard must keep it from being claimed.
        records.push_back(makeRecord(
            "Eugene Onegin Op 24 Act 3 Scene and Arioso Itak poidyom tebya predstavlyu ya Uzhel ta samaya Tatyana",
            "Dmitri Hvorostovsky Nuccia Focile Orchestre de Paris Semyon Bychkov",
            "Tchaikovsky Eugene Onegin",
            "/music/classical/eugene-onegin/13 act 3.flac",
            6 * 60000));
        // Three versions of one track: a version tag in the source must pick the
        // right copy instead of collapsing to MultiMatch.
        records.push_back(makeRecord("My Hood (Full Mix)", "Suni Clay",
                                     "Suni Clay",
                                     "/music/suni/01 my hood full.flac", 4 * 60000));
        records.push_back(makeRecord("My Hood (Instrumental)", "Suni Clay",
                                     "Suni Clay",
                                     "/music/suni/02 my hood inst.flac", 4 * 60000));
        records.push_back(makeRecord("My Hood (Acapella Mix)", "Suni Clay",
                                     "Suni Clay",
                                     "/music/suni/03 my hood aca.flac", 4 * 60000));
        // Library tags the duo with "&"; sources often write "and" / "+".
        records.push_back(makeRecord("The Sound of Silence",
                                     "Simon & Garfunkel", "Sounds of Silence",
                                     "/music/simon/01 sound of silence.flac", 3 * 60000));
        // Credits written differently on each side: a terse library tag against a
        // feature-laden source credit, and the same title under an unrelated artist.
        records.push_back(makeRecord("Yeah!", "Usher",
                                     "Confessions",
                                     "/music/usher/confessions/02 yeah.flac", 4 * 60000 + 10000));
        records.push_back(makeRecord("Get Low",
                                     "Lil Jon & The East Side Boyz",
                                     "Kings of Crunk",
                                     "/music/liljon/kings-of-crunk/12 get low.flac",
                                     5 * 60000 + 34000));
        records.push_back(makeRecord("Get Low", "Flo Rida",
                                     "Wild Ones",
                                     "/music/florida/wild-ones/05 get low.flac",
                                     3 * 60000 + 33000));
        // Two copies whose credits both agree with a reordered source credit.
        records.push_back(makeRecord("Turn Down for What",
                                     "DJ Snake & Lil Jon", "Encore",
                                     "/music/djsnake/encore/03 turn down for what.flac",
                                     3 * 60000 + 33000));
        records.push_back(makeRecord("Turn Down for What",
                                     "Lil Jon feat. DJ Snake", "Singles",
                                     "/music/liljon/singles/turn down for what.mp3",
                                     3 * 60000 + 33000));
        m_index.build(records);
    }

    // parser

    void parseLine_artistTitle()
    {
        const ImportEntry e = parseLine("Miles Davis - So What");
        NT_COMPARE(e.artist, std::string("Miles Davis"));
        NT_COMPARE(e.title, std::string("So What"));
    }

    void parseLine_numberedWithDuration()
    {
        const ImportEntry e = parseLine("07. Radiohead - Karma Police (4:21)");
        NT_COMPARE(e.artist, std::string("Radiohead"));
        NT_COMPARE(e.title, std::string("Karma Police"));
    }

    void parseLine_enDash()
    {
        const ImportEntry e = parseLine("The Beatles – Hey Jude");
        NT_COMPARE(e.artist, std::string("The Beatles"));
        NT_COMPARE(e.title, std::string("Hey Jude"));
    }

    void parseLine_noSeparator()
    {
        const ImportEntry e = parseLine("Karma Police");
        NT_VERIFY(e.artist.empty());
        NT_COMPARE(e.title, std::string("Karma Police"));
    }

    void parse_plainTextSkipsBlanksAndComments()
    {
        const auto entries = parse(
            "Miles Davis - So What\n\n# a comment\nRadiohead - Karma Police\n");
        NT_COMPARE(entries.size(), std::size_t{2});
        NT_COMPARE(entries.at(1).title, std::string("Karma Police"));
    }

    void parse_m3uExtinf()
    {
        const auto entries = parse(
            "#EXTM3U\n"
            "#EXTINF:540,Miles Davis - So What\n"
            "/music/miles/kind-of-blue/01 So What.flac\n"
            "#EXTINF:261,Radiohead - Karma Police\n"
            "/elsewhere/karma.flac\n");
        NT_COMPARE(entries.size(), std::size_t{2});
        NT_COMPARE(entries.front().artist, std::string("Miles Davis"));
        NT_COMPARE(entries.front().directPath,
                   std::string("/music/miles/kind-of-blue/01 So What.flac"));
        NT_COMPARE(entries.front().durationMs, std::int64_t{540000});
        NT_COMPARE(entries.at(1).title, std::string("Karma Police"));
    }

    void parse_csvOurExport()
    {
        const auto entries = parse(
            "ordinal,title,artist,album,duration_ms,path,status,query,comment\n"
            "1,\"So What\",\"Miles Davis\",\"Kind of Blue\",540000,\"/music/x.flac\",\"matched\",\"\",\"\"\n");
        NT_COMPARE(entries.size(), std::size_t{1});
        NT_COMPARE(entries.front().title, std::string("So What"));
        NT_COMPARE(entries.front().album, std::string("Kind of Blue"));
        NT_COMPARE(entries.front().durationMs, std::int64_t{540000});
        NT_COMPARE(entries.front().directPath, std::string("/music/x.flac"));
    }

    void parse_csvForeignHeader()
    {
        const auto entries = parse(
            "Track name,Artist name,Album,Duration\n"
            "Karma Police,Radiohead,OK Computer,261\n");
        NT_COMPARE(entries.size(), std::size_t{1});
        NT_COMPARE(entries.front().artist, std::string("Radiohead"));
        NT_COMPARE(entries.front().durationMs, std::int64_t{261000}); // seconds heuristic
    }

    void parse_jsonlItems()
    {
        ImportHeader header;
        const auto entries = parse(
            "{\"title\":\"So What\",\"artist\":\"Miles Davis\",\"album\":\"Kind of Blue\","
            "\"durationMs\":540000,\"externalId\":\"youtube:abc\",\"comment\":\"jazz\"}\n"
            "{\"directPath\":\"/music/x.flac\"}\n", Format::Auto, &header);
        NT_VERIFY(!header.present);
        NT_COMPARE(entries.size(), std::size_t{2});
        NT_COMPARE(entries.front().title, std::string("So What"));
        NT_COMPARE(entries.front().artist, std::string("Miles Davis"));
        NT_COMPARE(entries.front().album, std::string("Kind of Blue"));
        NT_COMPARE(entries.front().durationMs, std::int64_t{540000});
        NT_COMPARE(entries.front().externalId, std::string("youtube:abc"));
        NT_COMPARE(entries.front().comment, std::string("jazz"));
        NT_COMPARE(entries.at(1).directPath, std::string("/music/x.flac"));
    }

    void parse_jsonlHeaderAndTolerance()
    {
        ImportHeader header;
        const auto entries = parse(
            "{\"playlist\":{\"name\":\"Mix 2019\",\"comment\":\"from takeout\"}}\n"
            "\n"
            "# a comment line\n"
            "{\"title\":\"Karma Police\",\"artist\":\"Radiohead\",\"durationMs\":\"261000\",\"addedAt\":1604954896}\n"
            "{ this is not valid json }\n"
            "{\"comment\":\"no title or path\"}\n"
            "{\"title\":\"Hey Jude\",\"durationMs\":-5}\n", Format::Auto, &header);
        NT_VERIFY(header.present);
        NT_COMPARE(header.name, std::string("Mix 2019"));
        NT_COMPARE(header.comment, std::string("from takeout"));
        // Blank, comment, malformed and the title/path-less line are all skipped.
        NT_COMPARE(entries.size(), std::size_t{2});
        NT_COMPARE(entries.front().title, std::string("Karma Police"));
        NT_COMPARE(entries.front().durationMs, std::int64_t{261000}); // numeric string coerced
        NT_COMPARE(entries.front().addedAt, std::int64_t{1604954896});
        NT_COMPARE(entries.at(1).title, std::string("Hey Jude"));
        NT_COMPARE(entries.at(1).durationMs, std::int64_t{0});        // negative clamped
    }

    void parse_jsonlAddedAtNumericStringAndInvalidValues()
    {
        const auto entries = parse(
            "{\"title\":\"String timestamp\",\"addedAt\":\"1604954896\"}\n"
            "{\"title\":\"Zero\",\"addedAt\":0}\n"
            "{\"title\":\"Negative\",\"addedAt\":-1}\n"
            "{\"title\":\"Fraction\",\"addedAt\":1604954896.5}\n"
            "{\"title\":\"Malformed\",\"addedAt\":\"1604.954896\"}\n"
            "{\"title\":\"Out of range\",\"addedAt\":253402300800}\n"
            "{\"title\":\"Missing\"}\n", Format::Jsonl);
        NT_COMPARE(entries.size(), std::size_t{7});
        NT_COMPARE(entries.at(0).addedAt, std::int64_t{1604954896});
        for (std::size_t i = 1; i < entries.size(); ++i) {
            NT_COMPARE(entries.at(i).addedAt, std::int64_t{0});
        }
    }

    void parse_jsonlHeaderOnlyWhenFirst()
    {
        // A "playlist" object that is not the first content line is treated as a
        // (skipped) item, not a header.
        ImportHeader header;
        const auto entries = parse(
            "{\"title\":\"So What\",\"artist\":\"Miles Davis\"}\n"
            "{\"playlist\":{\"name\":\"Late\"}}\n", Format::Auto, &header);
        NT_VERIFY(!header.present);
        NT_COMPARE(entries.size(), std::size_t{1});
    }

    void parse_cancelled_data()
    {
        nt::addRow("text", std::string("Artist - Song\nAnother Song\n"));
        nt::addRow("m3u", std::string("#EXTM3U\n#EXTINF:123,Artist - Song\nsong.flac\n"));
        nt::addRow("csv", std::string("title,artist\nSong,Artist\n"));
        nt::addRow("jsonl", std::string("{\"playlist\":{\"name\":\"Mix\"}}\n{\"title\":\"Song\"}\n"));
    }

    void parse_cancelled()
    {
        const auto &text = nt::fetch<std::string>();
        std::atomic_bool cancelled{true};
        ImportHeader header{true, "Old", {}};
        NT_VERIFY(parse(text, Format::Auto, &header, &cancelled).empty());
        NT_VERIFY(!header.present);
        cancelled.store(false);
        NT_VERIFY(!parse(text, Format::Auto, &header, &cancelled).empty());
    }

    void parse_csvFallbackAndBlankFirstLine()
    {
        const std::string text = "unusable,header\nArtist - Song\n";
        const auto entries = parse(text, Format::Csv);
        NT_COMPARE(entries.size(), std::size_t{2});
        NT_COMPARE(entries.back().title, std::string("Song"));
        const auto blankFirst = parse("\ntitle,artist\nSong,Artist\n");
        NT_COMPARE(blankFirst.size(), std::size_t{2});
        NT_COMPARE(blankFirst.front().title, std::string("title,artist"));
        NT_VERIFY(parse("", Format::Csv).empty());
    }

    void stripTitleNoise_packaging()
    {
        NT_COMPARE(stripTitleNoise("Karma Police (Official Video) [Remastered 2017]"),
                   std::string("Karma Police"));
        NT_COMPARE(stripTitleNoise("Hey Jude feat. Nobody"),
                   std::string("Hey Jude"));
        // Meaningful parentheses survive.
        NT_COMPARE(stripTitleNoise("Time (Pink Floyd)"),
                   std::string("Time (Pink Floyd)"));
    }

    void normalizeForMatch_strips()
    {
        NT_COMPARE(normalizeForMatch("  Beyoncé \xe2\x80\x94 HALO!! "),
                   std::string("beyonce halo"));
    }

    // matcher

    void match_uniqueTitleArtist()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Miles Davis - So What"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.path,
                   std::string("/music/miles/kind-of-blue/01 So What.flac"));
        NT_VERIFY(!outcome.queryUsed.empty());
    }

    void match_noisyTitleStillMatches()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Radiohead - Karma Police (Official Video)"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.title, std::string("Karma Police"));
    }

    void match_duplicateTrackIsMultiMatch()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("The Beatles - Hey Jude"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        NT_COMPARE(outcome.candidatePaths.size(), std::size_t{2});
    }

    void match_albumTiebreakerResolvesDuplicate()
    {
        ImportEntry entry = parseLine("The Beatles - Hey Jude");
        entry.album = "Past Masters";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.path,
                   std::string("/music/beatles/past-masters/hey jude.flac"));
    }

    void match_unknownIsPending()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Aphex Twin - Windowlicker"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
        NT_VERIFY(!outcome.queryUsed.empty()); // edit modal can still re-run it
    }

    void match_confidentHitIsMatched()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Miles Davis - So What"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_VERIFY(outcome.confidence0To100 >= PlaylistMatcher::kMatchedConfidence);
    }

    void match_relaxedFallbackIsApproximate()
    {
        // No "Artist - Title" separator, and the artist words live in the artist
        // field, not the title: the scoped query misses and only the relaxed
        // free-text fallback resolves it: a single auto-pick, flagged Approximate.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Miles Davis So What"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Approximate);
        NT_COMPARE(outcome.best.title, std::string("So What"));
        NT_VERIFY(outcome.confidence0To100 > 0
                  && outcome.confidence0To100 < PlaylistMatcher::kMatchedConfidence);
    }

    void match_radioEditNoiseStripped()
    {
        // "(Clean Album Version) (Clean)" tags must not become title tokens: if
        // they do, the real track is excluded (no such subsequence) and a long
        // magnet that does contain them wins. After stripping, Skinnyman matches.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Static-X - Skinnyman (Clean Album Version) (Clean)"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.path,
                   std::string("/music/static-x/start-a-war/06 Skinnyman.flac"));
    }

    void match_longFieldMagnetNotClaimed()
    {
        // A short query that only a long title could fuzzily subsequence must never
        // be auto-matched to that magnet: better Pending than a confident-wrong
        // green. (This is the Eugene-Onegin false positive the coverage guard kills.)
        ImportEntry entry;
        entry.artist = "Aria";
        entry.title = "Stan";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        // The title word "stan" appears in no real title, so the title-overlap gate
        // also drops the long magnet -> genuinely unmatched, not a multi of noise.
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void match_noTitleOverlapIsNotMatched()
    {
        // Artist matches a real artist, but the title shares no real word with any
        // track: must not latch onto an unrelated song via artist/fuzzy noise.
        ImportEntry entry;
        entry.artist = "Miles Davis";
        entry.title = "Galactic Penguins";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void match_versionDiscriminatorPicksRightCopy()
    {
        // The library holds three "My Hood" versions; the source carries "(Full
        // Mix)". Trying the full title before the noise-stripped one must pick the
        // Full Mix copy rather than collapse to MultiMatch.
        ImportEntry entry;
        entry.artist = "Suni Clay";
        entry.title = "My Hood (Full Mix)";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.path, std::string("/music/suni/01 my hood full.flac"));
    }

    void match_ambiguousVersionsStayMulti()
    {
        // Without a discriminator, the three versions are genuinely ambiguous.
        ImportEntry entry;
        entry.artist = "Suni Clay";
        entry.title = "My Hood";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        NT_VERIFY(outcome.candidatePaths.size() >= 2);
    }

    void match_separatorVariantStillResolves()
    {
        // Source writes "and"; library has "&". The strict phrase tiers miss, but
        // the relaxed token fallback (separators drop out) still resolves it.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Simon and Garfunkel - The Sound of Silence"));
        NT_VERIFY(outcome.decision != PlaylistMatcher::Decision::Pending);
        NT_COMPARE(outcome.best.path, std::string("/music/simon/01 sound of silence.flac"));
    }

    void match_titleAnchoredArtistSubsetIsMatched()
    {
        // The source credits every feature; the library tags the lead alone. The
        // artist phrase misses, but the title anchors the hit and the credits agree
        // by token subset, so it resolves as a single pick at the tier's confidence.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Usher feat. Lil Jon & Ludacris - Yeah!"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.path, std::string("/music/usher/confessions/02 yeah.flac"));
        NT_COMPARE(outcome.confidence0To100,
                   PlaylistMatcher::kConfidenceTitleAnchoredExact + PlaylistMatcher::kConfidenceUncontested);
    }

    void match_shorterCreditResolvesAtScopedTier()
    {
        // A terse source credit against a longer library credit is a phrase
        // substring, so the scoped tier resolves it before title anchoring runs.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Lil Jon - Get Low"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.path, std::string("/music/liljon/kings-of-crunk/12 get low.flac"));
        NT_VERIFY(outcome.confidence0To100 > PlaylistMatcher::kConfidenceScopedExact);
    }

    void match_titleAnchoredDisjointArtistNotAdmitted()
    {
        // Same title under two unrelated artists, and the source names a third:
        // the title anchors both copies but neither credit agrees, so the tier
        // admits nothing and no copy is auto-picked.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Ying Yang Twins - Get Low"));
        NT_VERIFY(outcome.decision != PlaylistMatcher::Decision::Matched);
        NT_VERIFY(outcome.decision != PlaylistMatcher::Decision::Approximate);
        NT_VERIFY(!std::ranges::contains(outcome.candidatePaths,
            std::string("/music/liljon/kings-of-crunk/12 get low.flac")));
    }

    void match_titleAnchoredCloseCopiesStayMulti()
    {
        // Both copies agree with the reordered source credit; neither is a phrase
        // match. The tier must present both, not pick the first title hit blindly.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Lil Jon and DJ Snake - Turn Down for What"));
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        NT_COMPARE(outcome.candidatePaths.size(), std::size_t{2});
        NT_VERIFY(std::ranges::contains(outcome.candidatePaths,
            std::string("/music/djsnake/encore/03 turn down for what.flac")));
        NT_VERIFY(std::ranges::contains(outcome.candidatePaths,
            std::string("/music/liljon/singles/turn down for what.mp3")));
    }

    void match_titleAnchoredSkippedInExactOnly()
    {
        // Exact only means both artist and title match exactly: the token-subset
        // tolerance is a guess and stays off.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Usher feat. Lil Jon & Ludacris - Yeah!"), /*exactOnly=*/true);
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void artistCreditsAgree_tokenSubset()
    {
        using PlaylistMatcher::artistCreditsAgree;
        // Subset in either direction, order-free, join words ignored.
        NT_VERIFY(artistCreditsAgree("Lil Jon",
                                     "Lil Jon & The East Side Boyz"));
        NT_VERIFY(artistCreditsAgree("Lil Jon & The East Side Boyz",
                                     "Lil Jon"));
        NT_VERIFY(artistCreditsAgree("Simon and Garfunkel",
                                     "Simon & Garfunkel"));
        NT_VERIFY(artistCreditsAgree("Lil Jon feat. Ying Yang Twins",
                                     "Lil Jon"));
        NT_VERIFY(artistCreditsAgree("The Beatles", "Beatles"));
        NT_VERIFY(artistCreditsAgree("Beyoncé", "Beyonce"));
        // Each side names someone the other does not: a feature credit is not a
        // subset of a different collaboration, whatever the lead they share.
        NT_VERIFY(!artistCreditsAgree("Lil Jon feat. Ying Yang Twins",
                                      "Lil Jon & The East Side Boyz"));
        NT_VERIFY(!artistCreditsAgree("Ying Yang Twins",
                                      "Lil Jon & The East Side Boyz"));
        // A name made only of join words is still a name, and never a wildcard.
        NT_VERIFY(artistCreditsAgree("The The", "The The"));
        NT_VERIFY(!artistCreditsAgree("The The", "The Beatles"));
        NT_VERIFY(!artistCreditsAgree("X", "Static-X"));
        NT_VERIFY(!artistCreditsAgree({}, "Lil Jon"));
    }

    void match_directPathWins()
    {
        ImportEntry entry;
        entry.directPath = "/music/radiohead/ok-computer/06 Karma Police.flac";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.title, std::string("Karma Police"));
    }

    // youtube adapter (offline json parsing)

    void youtube_entriesFromJson()
    {
        const std::string_view json = R"({
            "title": "Jazz Mix",
            "entries": [
                {"id": "abc123", "title": "So What", "channel": "Miles Davis - Topic", "duration": 540.0},
                {"id": "def456", "title": "Radiohead - Karma Police", "channel": "someuser", "duration": 261},
                {"id": "gone", "title": "[Deleted video]", "channel": "", "duration": null}
            ]
        })";
        std::string title;
        const auto entries = YouTubePlaylistFetcher::entriesFromJson(json, &title);
        NT_COMPARE(title, std::string("Jazz Mix"));
        NT_COMPARE(entries.size(), std::size_t{2}); // deleted video dropped
        // YT Music style: bare title, artist from the "- Topic" channel.
        NT_COMPARE(entries.at(0).title, std::string("So What"));
        NT_COMPARE(entries.at(0).artist, std::string("Miles Davis"));
        NT_COMPARE(entries.at(0).durationMs, std::int64_t{540000});
        NT_COMPARE(entries.at(0).externalId, std::string("abc123"));
        // Plain YouTube style: "Artist - Title" in the video title wins.
        NT_COMPARE(entries.at(1).artist, std::string("Radiohead"));
        NT_COMPARE(entries.at(1).title, std::string("Karma Police"));
    }

    void youtube_urlDetection()
    {
        NT_VERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("https://notyoutube.com/playlist?list=abc"));
        NT_VERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("file://youtube.com/playlist?list=abc"));
        NT_VERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("http://music.youtube.com/playlist?list=PLabc"));
        NT_VERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("--exec=touch /tmp/should-not-run"));
        NT_VERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("-f best https://youtube.com/playlist?list=PLabc"));
        NT_VERIFY(YouTubePlaylistFetcher::looksLikePlaylistUrl(
            "https://music.youtube.com/playlist?list=PLabc"));
        NT_VERIFY(YouTubePlaylistFetcher::looksLikePlaylistUrl(
            "https://www.youtube.com/watch?v=x&list=PLabc"));
        NT_VERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(
            "https://www.youtube.com/watch?v=x"));
        NT_VERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(
            "https://example.com/playlist?list=PLabc"));
    }

    void youtube_rejectsFlagInjectionAndPassesDoubleDash()
    {
        nt::TempDir temp("playlist-import-yt-");
        NT_VERIFY(temp.isValid());
        const auto argsLog = temp.filePath("ytdlp-args.txt");
        const auto fakeBin = temp.filePath("yt-dlp");
        {
            const std::string body =
                "#!/bin/sh\n"
                "printf '%s\\n' \"$@\" > \"" + argsLog.string() + "\"\n"
                "printf '{\"playlist_title\":\"Fake\",\"id\":\"v1\",\"title\":\"Radiohead - Karma Police\",\"duration\":261}\\n'\n";
            NT_VERIFY(nt::writeFile(fakeBin, body));
            NT_COMPARE(::chmod(fakeBin.c_str(), 0700), 0);
        }

        const char *oldPathEnv = std::getenv("PATH");
        const std::string newPath = temp.pathString() + ":" + (oldPathEnv ? oldPathEnv : "");
        nt::ScopedEnv pathGuard("PATH", newPath);

        // Leading-hyphen option injection must be rejected before yt-dlp is ever launched.
        {
            YouTubePlaylistFetcher fetcher;
            int errorCount = 0;
            auto ec = fetcher.error.connectScoped([&](const std::string &) { ++errorCount; });
            fetcher.fetch("--exec=touch " + temp.filePathString("pwned"));
            NT_COMPARE(errorCount, 1);
            NT_VERIFY(!fetcher.isFetching());
            NT_VERIFY(!nt::fileExists(argsLog));
            NT_VERIFY(!nt::fileExists(temp.filePath("pwned")));
        }

        // Plain HTTP URLs must also be rejected before launching yt-dlp.
        {
            YouTubePlaylistFetcher fetcher;
            int errorCount = 0;
            auto ec = fetcher.error.connectScoped([&](const std::string &) { ++errorCount; });
            fetcher.fetch("http://music.youtube.com/playlist?list=PLabc");
            NT_COMPARE(errorCount, 1);
            NT_VERIFY(!fetcher.isFetching());
            NT_VERIFY(!nt::fileExists(argsLog));
        }

        // Valid HTTPS playlist URL launches yt-dlp with "--" immediately preceding the URL.
        {
            YouTubePlaylistFetcher fetcher;
            int finishedCount = 0;
            int errorCount = 0;
            auto fc = fetcher.finished.connectScoped([&](const std::vector<PlaylistImport::ImportEntry> &, const std::string &) {
                ++finishedCount;
            });
            auto ec = fetcher.error.connectScoped([&](const std::string &) { ++errorCount; });
            const std::string url = "https://music.youtube.com/playlist?list=PLabc";
            fetcher.fetch(url);
            NT_VERIFY(nt::waitFor([&] { return finishedCount > 0; }, 5000));
            NT_COMPARE(errorCount, 0);
            NT_COMPARE(finishedCount, 1);

            const auto logContent = nt::readFile(argsLog);
            NT_VERIFY(logContent.has_value());
            const auto args = native::split(*logContent, '\n', false);
            NT_VERIFY(args.size() >= 2);
            NT_COMPARE(args.at(args.size() - 2), std::string_view("--"));
            NT_COMPARE(args.back(), std::string_view(url));
        }

        // Destroying fetcher mid-fetch kills and reaps the running process cleanly.
        {
            const std::string body = "#!/bin/sh\nsleep 30\n";
            NT_VERIFY(nt::writeFile(fakeBin, body));
            NT_COMPARE(::chmod(fakeBin.c_str(), 0700), 0);

            auto fetcher = std::make_unique<YouTubePlaylistFetcher>();
            fetcher->fetch("https://music.youtube.com/playlist?list=PLsleep");
            NT_VERIFY(fetcher->isFetching());
            fetcher.reset();
        }
    }

    void match_foreignPathFallsBackToBasename()
    {
        ImportEntry entry = parseLine("Radiohead - Karma Police");
        entry.directPath = "C:/Users/other/Music/06 Karma Police.flac";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        NT_COMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        NT_COMPARE(outcome.best.path,
                   std::string("/music/radiohead/ok-computer/06 Karma Police.flac"));
    }

private:
    Search::SearchIndex m_index;
};

NT_MAIN(TestPlaylistImport)
