#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <memory>

#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistMatcher.h"
#include "playlist/import/YouTubeImport.h"
#include "search/SearchIndex.h"
#include "search/SearchRecord.h"

using namespace PlaylistImport;

static Search::SearchRecord makeRecord(const std::string &title,
                                       const std::string &artist,
                                       const std::string &album,
                                       const std::string &path,
                                       std::int64_t durationMs = 0)
{
    auto lowerAscii = [](const std::string &s) {
        return QString::fromStdString(s).toLower().toStdString();
    };
    Search::SearchRecord r;
    r.title           = title;
    r.artistName      = artist;
    r.albumArtistName = artist;
    r.albumTitle      = album;
    const auto slash  = path.rfind('/');
    r.filename        = slash != std::string::npos ? path.substr(slash + 1) : path;
    r.path            = path;
    r.durationMs      = durationMs;
    r.normTitle       = lowerAscii(title);
    r.normArtist      = lowerAscii(artist);
    r.normAlbumArtist = r.normArtist;
    r.normAlbum       = lowerAscii(album);
    r.normFilename    = lowerAscii(r.filename);
    r.normPath        = lowerAscii(path);
    return r;
}

class TestPlaylistImport : public QObject {
    Q_OBJECT

private:
    Search::SearchIndex m_index;

private slots:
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

    // ---- parser ------------------------------------------------------------

    void parseLine_artistTitle()
    {
        const ImportEntry e = parseLine("Miles Davis - So What");
        QCOMPARE(e.artist, std::string("Miles Davis"));
        QCOMPARE(e.title, std::string("So What"));
    }

    void parseLine_numberedWithDuration()
    {
        const ImportEntry e = parseLine("07. Radiohead - Karma Police (4:21)");
        QCOMPARE(e.artist, std::string("Radiohead"));
        QCOMPARE(e.title, std::string("Karma Police"));
    }

    void parseLine_enDash()
    {
        const ImportEntry e = parseLine("The Beatles – Hey Jude");
        QCOMPARE(e.artist, std::string("The Beatles"));
        QCOMPARE(e.title, std::string("Hey Jude"));
    }

    void parseLine_noSeparator()
    {
        const ImportEntry e = parseLine("Karma Police");
        QVERIFY(e.artist.empty());
        QCOMPARE(e.title, std::string("Karma Police"));
    }

    void parse_plainTextSkipsBlanksAndComments()
    {
        const auto entries = parse(
            "Miles Davis - So What\n\n# a comment\nRadiohead - Karma Police\n");
        QCOMPARE(entries.size(), std::size_t{2});
        QCOMPARE(entries.at(1).title, std::string("Karma Police"));
    }

    void parse_m3uExtinf()
    {
        const auto entries = parse(
            "#EXTM3U\n"
            "#EXTINF:540,Miles Davis - So What\n"
            "/music/miles/kind-of-blue/01 So What.flac\n"
            "#EXTINF:261,Radiohead - Karma Police\n"
            "/elsewhere/karma.flac\n");
        QCOMPARE(entries.size(), std::size_t{2});
        QCOMPARE(entries.front().artist, std::string("Miles Davis"));
        QCOMPARE(entries.front().directPath,
                 std::string("/music/miles/kind-of-blue/01 So What.flac"));
        QCOMPARE(entries.front().durationMs, std::int64_t(540000));
        QCOMPARE(entries.at(1).title, std::string("Karma Police"));
    }

    void parse_csvOurExport()
    {
        const auto entries = parse(
            "ordinal,title,artist,album,duration_ms,path,status,query,comment\n"
            "1,\"So What\",\"Miles Davis\",\"Kind of Blue\",540000,\"/music/x.flac\",\"matched\",\"\",\"\"\n");
        QCOMPARE(entries.size(), std::size_t{1});
        QCOMPARE(entries.front().title, std::string("So What"));
        QCOMPARE(entries.front().album, std::string("Kind of Blue"));
        QCOMPARE(entries.front().durationMs, std::int64_t(540000));
        QCOMPARE(entries.front().directPath, std::string("/music/x.flac"));
    }

    void parse_csvForeignHeader()
    {
        const auto entries = parse(
            "Track name,Artist name,Album,Duration\n"
            "Karma Police,Radiohead,OK Computer,261\n");
        QCOMPARE(entries.size(), std::size_t{1});
        QCOMPARE(entries.front().artist, std::string("Radiohead"));
        QCOMPARE(entries.front().durationMs, std::int64_t(261000));  // seconds heuristic
    }

    void parse_jsonlItems()
    {
        ImportHeader header;
        const auto entries = parse(
            "{\"title\":\"So What\",\"artist\":\"Miles Davis\",\"album\":\"Kind of Blue\","
            "\"durationMs\":540000,\"externalId\":\"youtube:abc\",\"comment\":\"jazz\"}\n"
            "{\"directPath\":\"/music/x.flac\"}\n", Format::Auto, &header);
        QVERIFY(!header.present);
        QCOMPARE(entries.size(), std::size_t{2});
        QCOMPARE(entries.front().title, std::string("So What"));
        QCOMPARE(entries.front().artist, std::string("Miles Davis"));
        QCOMPARE(entries.front().album, std::string("Kind of Blue"));
        QCOMPARE(entries.front().durationMs, std::int64_t(540000));
        QCOMPARE(entries.front().externalId, std::string("youtube:abc"));
        QCOMPARE(entries.front().comment, std::string("jazz"));
        QCOMPARE(entries.at(1).directPath, std::string("/music/x.flac"));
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
        QVERIFY(header.present);
        QCOMPARE(header.name, std::string("Mix 2019"));
        QCOMPARE(header.comment, std::string("from takeout"));
        // Blank, comment, malformed and the title/path-less line are all skipped.
        QCOMPARE(entries.size(), std::size_t{2});
        QCOMPARE(entries.front().title, std::string("Karma Police"));
        QCOMPARE(entries.front().durationMs, std::int64_t(261000));  // numeric string coerced
        QCOMPARE(entries.front().addedAt, std::int64_t(1604954896));
        QCOMPARE(entries.at(1).title, std::string("Hey Jude"));
        QCOMPARE(entries.at(1).durationMs, std::int64_t(0));          // negative clamped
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
        QCOMPARE(entries.size(), std::size_t{7});
        QCOMPARE(entries.at(0).addedAt, std::int64_t(1604954896));
        for (std::size_t i = 1; i < entries.size(); ++i) {
            QCOMPARE(entries.at(i).addedAt, std::int64_t(0));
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
        QVERIFY(!header.present);
        QCOMPARE(entries.size(), std::size_t{1});
    }

    void parse_cancelled_data()
    {
        QTest::addColumn<QString>("text");
        QTest::newRow("text") << QStringLiteral("Artist - Song\nAnother Song\n");
        QTest::newRow("m3u") << QStringLiteral("#EXTM3U\n#EXTINF:123,Artist - Song\nsong.flac\n");
        QTest::newRow("csv") << QStringLiteral("title,artist\nSong,Artist\n");
        QTest::newRow("jsonl") << QStringLiteral("{\"playlist\":{\"name\":\"Mix\"}}\n{\"title\":\"Song\"}\n");
    }

    void parse_cancelled()
    {
        QFETCH(QString, text);
        const std::string textStd = text.toStdString();
        std::atomic_bool cancelled{true};
        ImportHeader header{true, "Old", {}};
        QVERIFY(parse(textStd, Format::Auto, &header, &cancelled).empty());
        QVERIFY(!header.present);
        cancelled.store(false);
        QVERIFY(!parse(textStd, Format::Auto, &header, &cancelled).empty());
    }

    void parse_csvFallbackAndBlankFirstLine()
    {
        const std::string text = "unusable,header\nArtist - Song\n";
        const auto entries = parse(text, Format::Csv);
        QCOMPARE(entries.size(), std::size_t{2});
        QCOMPARE(entries.back().title, std::string("Song"));
        const auto blankFirst = parse("\ntitle,artist\nSong,Artist\n");
        QCOMPARE(blankFirst.size(), std::size_t{2});
        QCOMPARE(blankFirst.front().title, std::string("title,artist"));
        QVERIFY(parse("", Format::Csv).empty());
    }

    void stripTitleNoise_packaging()
    {
        QCOMPARE(stripTitleNoise("Karma Police (Official Video) [Remastered 2017]"),
                 std::string("Karma Police"));
        QCOMPARE(stripTitleNoise("Hey Jude feat. Nobody"),
                 std::string("Hey Jude"));
        // Meaningful parentheses survive.
        QCOMPARE(stripTitleNoise("Time (Pink Floyd)"),
                 std::string("Time (Pink Floyd)"));
    }

    void normalizeForMatch_strips()
    {
        QCOMPARE(normalizeForMatch("  Beyoncé \xe2\x80\x94 HALO!! "),
                 std::string("beyonce halo"));
    }

    // ---- matcher -----------------------------------------------------------

    void match_uniqueTitleArtist()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Miles Davis - So What"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path,
                 std::string("/music/miles/kind-of-blue/01 So What.flac"));
        QVERIFY(!outcome.queryUsed.empty());
    }

    void match_noisyTitleStillMatches()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Radiohead - Karma Police (Official Video)"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.title, std::string("Karma Police"));
    }

    void match_duplicateTrackIsMultiMatch()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("The Beatles - Hey Jude"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        QCOMPARE(outcome.candidatePaths.size(), std::size_t{2});
    }

    void match_albumTiebreakerResolvesDuplicate()
    {
        ImportEntry entry = parseLine("The Beatles - Hey Jude");
        entry.album = "Past Masters";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path,
                 std::string("/music/beatles/past-masters/hey jude.flac"));
    }

    void match_unknownIsPending()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Aphex Twin - Windowlicker"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
        QVERIFY(!outcome.queryUsed.empty());  // edit modal can still re-run it
    }

    void match_confidentHitIsMatched()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Miles Davis - So What"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QVERIFY(outcome.confidence0To100 >= PlaylistMatcher::kMatchedConfidence);
    }

    void match_relaxedFallbackIsApproximate()
    {
        // No "Artist - Title" separator, and the artist words live in the artist
        // field, not the title: the scoped query misses and only the relaxed
        // free-text fallback resolves it: a single auto-pick, flagged Approximate.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Miles Davis So What"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Approximate);
        QCOMPARE(outcome.best.title, std::string("So What"));
        QVERIFY(outcome.confidence0To100 > 0
                && outcome.confidence0To100 < PlaylistMatcher::kMatchedConfidence);
    }

    void match_radioEditNoiseStripped()
    {
        // "(Clean Album Version) (Clean)" tags must not become title tokens: if
        // they do, the real track is excluded (no such subsequence) and a long
        // magnet that does contain them wins. After stripping, Skinnyman matches.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Static-X - Skinnyman (Clean Album Version) (Clean)"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path,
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
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void match_noTitleOverlapIsNotMatched()
    {
        // Artist matches a real artist, but the title shares no real word with any
        // track: must not latch onto an unrelated song via artist/fuzzy noise.
        ImportEntry entry;
        entry.artist = "Miles Davis";
        entry.title = "Galactic Penguins";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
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
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path, std::string("/music/suni/01 my hood full.flac"));
    }

    void match_ambiguousVersionsStayMulti()
    {
        // Without a discriminator, the three versions are genuinely ambiguous.
        ImportEntry entry;
        entry.artist = "Suni Clay";
        entry.title = "My Hood";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        QVERIFY(outcome.candidatePaths.size() >= 2);
    }

    void match_separatorVariantStillResolves()
    {
        // Source writes "and"; library has "&". The strict phrase tiers miss, but
        // the relaxed token fallback (separators drop out) still resolves it.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Simon and Garfunkel - The Sound of Silence"));
        QVERIFY(outcome.decision != PlaylistMatcher::Decision::Pending);
        QCOMPARE(outcome.best.path, std::string("/music/simon/01 sound of silence.flac"));
    }

    void match_titleAnchoredArtistSubsetIsMatched()
    {
        // The source credits every feature; the library tags the lead alone. The
        // artist phrase misses, but the title anchors the hit and the credits agree
        // by token subset, so it resolves as a single pick at the tier's confidence.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Usher feat. Lil Jon & Ludacris - Yeah!"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path, std::string("/music/usher/confessions/02 yeah.flac"));
        QCOMPARE(outcome.confidence0To100,
                 PlaylistMatcher::kConfidenceTitleAnchoredExact + PlaylistMatcher::kConfidenceUncontested);
    }

    void match_shorterCreditResolvesAtScopedTier()
    {
        // A terse source credit against a longer library credit is a phrase
        // substring, so the scoped tier resolves it before title anchoring runs.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Lil Jon - Get Low"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path, std::string("/music/liljon/kings-of-crunk/12 get low.flac"));
        QVERIFY(outcome.confidence0To100 > PlaylistMatcher::kConfidenceScopedExact);
    }

    void match_titleAnchoredDisjointArtistNotAdmitted()
    {
        // Same title under two unrelated artists, and the source names a third:
        // the title anchors both copies but neither credit agrees, so the tier
        // admits nothing and no copy is auto-picked.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Ying Yang Twins - Get Low"));
        QVERIFY(outcome.decision != PlaylistMatcher::Decision::Matched);
        QVERIFY(outcome.decision != PlaylistMatcher::Decision::Approximate);
        QVERIFY(!std::ranges::contains(outcome.candidatePaths,
            std::string("/music/liljon/kings-of-crunk/12 get low.flac")));
    }

    void match_titleAnchoredCloseCopiesStayMulti()
    {
        // Both copies agree with the reordered source credit; neither is a phrase
        // match. The tier must present both, not pick the first title hit blindly.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Lil Jon and DJ Snake - Turn Down for What"));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        QCOMPARE(outcome.candidatePaths.size(), std::size_t{2});
        QVERIFY(std::ranges::contains(outcome.candidatePaths,
            std::string("/music/djsnake/encore/03 turn down for what.flac")));
        QVERIFY(std::ranges::contains(outcome.candidatePaths,
            std::string("/music/liljon/singles/turn down for what.mp3")));
    }

    void match_titleAnchoredSkippedInExactOnly()
    {
        // Exact only means both artist and title match exactly: the token-subset
        // tolerance is a guess and stays off.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine("Usher feat. Lil Jon & Ludacris - Yeah!"), /*exactOnly=*/true);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void artistCreditsAgree_tokenSubset()
    {
        using PlaylistMatcher::artistCreditsAgree;
        // Subset in either direction, order-free, join words ignored.
        QVERIFY(artistCreditsAgree("Lil Jon",
                                   "Lil Jon & The East Side Boyz"));
        QVERIFY(artistCreditsAgree("Lil Jon & The East Side Boyz",
                                   "Lil Jon"));
        QVERIFY(artistCreditsAgree("Simon and Garfunkel",
                                   "Simon & Garfunkel"));
        QVERIFY(artistCreditsAgree("Lil Jon feat. Ying Yang Twins",
                                   "Lil Jon"));
        QVERIFY(artistCreditsAgree("The Beatles", "Beatles"));
        QVERIFY(artistCreditsAgree("Beyoncé", "Beyonce"));
        // Each side names someone the other does not: a feature credit is not a
        // subset of a different collaboration, whatever the lead they share.
        QVERIFY(!artistCreditsAgree("Lil Jon feat. Ying Yang Twins",
                                    "Lil Jon & The East Side Boyz"));
        QVERIFY(!artistCreditsAgree("Ying Yang Twins",
                                    "Lil Jon & The East Side Boyz"));
        // A name made only of join words is still a name, and never a wildcard.
        QVERIFY(artistCreditsAgree("The The", "The The"));
        QVERIFY(!artistCreditsAgree("The The", "The Beatles"));
        QVERIFY(!artistCreditsAgree("X", "Static-X"));
        QVERIFY(!artistCreditsAgree({}, "Lil Jon"));
    }

    void match_directPathWins()
    {
        ImportEntry entry;
        entry.directPath = "/music/radiohead/ok-computer/06 Karma Police.flac";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.title, std::string("Karma Police"));
    }

    // ---- youtube adapter (offline json parsing) ----------------------------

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
        QCOMPARE(title, std::string("Jazz Mix"));
        QCOMPARE(entries.size(), std::size_t{2});  // deleted video dropped
        // YT Music style: bare title, artist from the "- Topic" channel.
        QCOMPARE(entries.at(0).title, std::string("So What"));
        QCOMPARE(entries.at(0).artist, std::string("Miles Davis"));
        QCOMPARE(entries.at(0).durationMs, std::int64_t(540000));
        QCOMPARE(entries.at(0).externalId, std::string("abc123"));
        // Plain YouTube style: "Artist - Title" in the video title wins.
        QCOMPARE(entries.at(1).artist, std::string("Radiohead"));
        QCOMPARE(entries.at(1).title, std::string("Karma Police"));
    }

    void youtube_urlDetection()
    {
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("https://notyoutube.com/playlist?list=abc"));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("file://youtube.com/playlist?list=abc"));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("http://music.youtube.com/playlist?list=PLabc"));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("--exec=touch /tmp/should-not-run"));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl("-f best https://youtube.com/playlist?list=PLabc"));
        QVERIFY(YouTubePlaylistFetcher::looksLikePlaylistUrl(
            "https://music.youtube.com/playlist?list=PLabc"));
        QVERIFY(YouTubePlaylistFetcher::looksLikePlaylistUrl(
            "https://www.youtube.com/watch?v=x&list=PLabc"));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(
            "https://www.youtube.com/watch?v=x"));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(
            "https://example.com/playlist?list=PLabc"));
    }

    void youtube_rejectsFlagInjectionAndPassesDoubleDash()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString argsLog = temp.filePath(QStringLiteral("ytdlp-args.txt"));
        const QString fakeBin = temp.filePath(QStringLiteral("yt-dlp"));
        {
            QFile script(fakeBin);
            QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray body =
                "#!/bin/sh\n"
                "printf '%s\\n' \"$@\" > \"" + argsLog.toUtf8() + "\"\n"
                "printf '{\"playlist_title\":\"Fake\",\"id\":\"v1\",\"title\":\"Radiohead - Karma Police\",\"duration\":261}\\n'\n";
            QCOMPARE(script.write(body), body.size());
            script.close();
            QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }

        const QByteArray oldPath = qgetenv("PATH");
        const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
        qputenv("PATH", temp.path().toUtf8() + ":" + oldPath);

        // Leading-hyphen option injection must be rejected before yt-dlp is ever launched.
        {
            YouTubePlaylistFetcher fetcher;
            int errorCount = 0;
            auto ec = fetcher.error.connectScoped([&](const std::string &) { ++errorCount; });
            fetcher.fetch("--exec=touch " + temp.filePath(QStringLiteral("pwned")).toStdString());
            QCOMPARE(errorCount, 1);
            QVERIFY(!fetcher.isFetching());
            QVERIFY(!QFileInfo::exists(argsLog));
            QVERIFY(!QFileInfo::exists(temp.filePath(QStringLiteral("pwned"))));
        }

        // Plain HTTP URLs must also be rejected before launching yt-dlp.
        {
            YouTubePlaylistFetcher fetcher;
            int errorCount = 0;
            auto ec = fetcher.error.connectScoped([&](const std::string &) { ++errorCount; });
            fetcher.fetch("http://music.youtube.com/playlist?list=PLabc");
            QCOMPARE(errorCount, 1);
            QVERIFY(!fetcher.isFetching());
            QVERIFY(!QFileInfo::exists(argsLog));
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
            const QString url = QStringLiteral("https://music.youtube.com/playlist?list=PLabc");
            fetcher.fetch(url.toStdString());
            QVERIFY(QTest::qWaitFor([&] { return finishedCount > 0; }, 5000));
            QCOMPARE(errorCount, 0);
            QCOMPARE(finishedCount, 1);

            QFile logFile(argsLog);
            QVERIFY(logFile.open(QIODevice::ReadOnly));
            const QStringList args = QString::fromUtf8(logFile.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
            QVERIFY(args.size() >= 2);
            QCOMPARE(args.at(args.size() - 2), QStringLiteral("--"));
            QCOMPARE(args.last(), url);
        }

        // Destroying fetcher mid-fetch kills and reaps the running process cleanly.
        {
            QFile script(fakeBin);
            QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray body = "#!/bin/sh\nsleep 30\n";
            QCOMPARE(script.write(body), body.size());
            script.close();
            QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

            auto fetcher = std::make_unique<YouTubePlaylistFetcher>();
            fetcher->fetch("https://music.youtube.com/playlist?list=PLsleep");
            QVERIFY(fetcher->isFetching());
            fetcher.reset();
        }
    }

    void match_foreignPathFallsBackToBasename()
    {
        ImportEntry entry = parseLine("Radiohead - Karma Police");
        entry.directPath = "C:/Users/other/Music/06 Karma Police.flac";
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path,
                 std::string("/music/radiohead/ok-computer/06 Karma Police.flac"));
    }
};

QTEST_MAIN(TestPlaylistImport)

#include "test_playlist_import.moc"
