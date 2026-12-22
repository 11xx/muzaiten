#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <memory>

#include "playlist/PlaylistImport.h"
#include "playlist/PlaylistMatcher.h"
#include "playlist/import/YouTubeImport.h"
#include "search/SearchIndex.h"
#include "search/SearchRecord.h"

using namespace PlaylistImport;

static Search::SearchRecord makeRecord(const QString &title,
                                       const QString &artist,
                                       const QString &album,
                                       const QString &path,
                                       qint64 durationMs = 0)
{
    Search::SearchRecord r;
    r.title           = title;
    r.artistName      = artist;
    r.albumArtistName = artist;
    r.albumTitle      = album;
    r.filename        = path.section(QLatin1Char('/'), -1);
    r.path            = path;
    r.durationMs      = durationMs;
    r.normTitle       = title.toLower();
    r.normArtist      = artist.toLower();
    r.normAlbumArtist = artist.toLower();
    r.normAlbum       = album.toLower();
    r.normFilename    = r.filename.toLower();
    r.normPath        = path.toLower();
    return r;
}

class TestPlaylistImport : public QObject {
    Q_OBJECT

private:
    Search::SearchIndex m_index;

private slots:
    void initTestCase()
    {
        QVector<Search::SearchRecord> records;
        records.append(makeRecord(QStringLiteral("So What"), QStringLiteral("Miles Davis"),
                                  QStringLiteral("Kind of Blue"),
                                  QStringLiteral("/music/miles/kind-of-blue/01 So What.flac"),
                                  9 * 60000));
        records.append(makeRecord(QStringLiteral("Blue in Green"), QStringLiteral("Miles Davis"),
                                  QStringLiteral("Kind of Blue"),
                                  QStringLiteral("/music/miles/kind-of-blue/03 Blue in Green.flac"),
                                  5 * 60000 + 37000));
        // Same song twice (different albums) → MultiMatch unless a tiebreaker decides.
        records.append(makeRecord(QStringLiteral("Hey Jude"), QStringLiteral("The Beatles"),
                                  QStringLiteral("Past Masters"),
                                  QStringLiteral("/music/beatles/past-masters/hey jude.flac"),
                                  7 * 60000 + 11000));
        records.append(makeRecord(QStringLiteral("Hey Jude"), QStringLiteral("The Beatles"),
                                  QStringLiteral("1967-1970"),
                                  QStringLiteral("/music/beatles/1967-1970/hey jude.mp3"),
                                  7 * 60000 + 5000));
        records.append(makeRecord(QStringLiteral("Karma Police"), QStringLiteral("Radiohead"),
                                  QStringLiteral("OK Computer"),
                                  QStringLiteral("/music/radiohead/ok-computer/06 Karma Police.flac"),
                                  4 * 60000 + 21000));
        // Short, specific track for the radio-edit-noise + coverage cases.
        records.append(makeRecord(QStringLiteral("Skinnyman"), QStringLiteral("Static-X"),
                                  QStringLiteral("Start A War"),
                                  QStringLiteral("/music/static-x/start-a-war/06 Skinnyman.flac"),
                                  3 * 60000 + 12000));
        // A long-title "magnet": its length makes it a fuzzy subsequence for almost
        // any short query, so the coverage guard must keep it from being claimed.
        records.append(makeRecord(
            QStringLiteral("Eugene Onegin Op 24 Act 3 Scene and Arioso Itak poidyom tebya predstavlyu ya Uzhel ta samaya Tatyana"),
            QStringLiteral("Dmitri Hvorostovsky Nuccia Focile Orchestre de Paris Semyon Bychkov"),
            QStringLiteral("Tchaikovsky Eugene Onegin"),
            QStringLiteral("/music/classical/eugene-onegin/13 act 3.flac"),
            6 * 60000));
        // Three versions of one track: a version tag in the source must pick the
        // right copy instead of collapsing to MultiMatch.
        records.append(makeRecord(QStringLiteral("My Hood (Full Mix)"), QStringLiteral("Suni Clay"),
                                  QStringLiteral("Suni Clay"),
                                  QStringLiteral("/music/suni/01 my hood full.flac"), 4 * 60000));
        records.append(makeRecord(QStringLiteral("My Hood (Instrumental)"), QStringLiteral("Suni Clay"),
                                  QStringLiteral("Suni Clay"),
                                  QStringLiteral("/music/suni/02 my hood inst.flac"), 4 * 60000));
        records.append(makeRecord(QStringLiteral("My Hood (Acapella Mix)"), QStringLiteral("Suni Clay"),
                                  QStringLiteral("Suni Clay"),
                                  QStringLiteral("/music/suni/03 my hood aca.flac"), 4 * 60000));
        // Library tags the duo with "&"; sources often write "and" / "+".
        records.append(makeRecord(QStringLiteral("The Sound of Silence"),
                                  QStringLiteral("Simon & Garfunkel"), QStringLiteral("Sounds of Silence"),
                                  QStringLiteral("/music/simon/01 sound of silence.flac"), 3 * 60000));
        // Credits written differently on each side: a terse library tag against a
        // feature-laden source credit, and the same title under an unrelated artist.
        records.append(makeRecord(QStringLiteral("Yeah!"), QStringLiteral("Usher"),
                                  QStringLiteral("Confessions"),
                                  QStringLiteral("/music/usher/confessions/02 yeah.flac"), 4 * 60000 + 10000));
        records.append(makeRecord(QStringLiteral("Get Low"),
                                  QStringLiteral("Lil Jon & The East Side Boyz"),
                                  QStringLiteral("Kings of Crunk"),
                                  QStringLiteral("/music/liljon/kings-of-crunk/12 get low.flac"),
                                  5 * 60000 + 34000));
        records.append(makeRecord(QStringLiteral("Get Low"), QStringLiteral("Flo Rida"),
                                  QStringLiteral("Wild Ones"),
                                  QStringLiteral("/music/florida/wild-ones/05 get low.flac"),
                                  3 * 60000 + 33000));
        // Two copies whose credits both agree with a reordered source credit.
        records.append(makeRecord(QStringLiteral("Turn Down for What"),
                                  QStringLiteral("DJ Snake & Lil Jon"), QStringLiteral("Encore"),
                                  QStringLiteral("/music/djsnake/encore/03 turn down for what.flac"),
                                  3 * 60000 + 33000));
        records.append(makeRecord(QStringLiteral("Turn Down for What"),
                                  QStringLiteral("Lil Jon feat. DJ Snake"), QStringLiteral("Singles"),
                                  QStringLiteral("/music/liljon/singles/turn down for what.mp3"),
                                  3 * 60000 + 33000));
        m_index.build(records);
    }

    // ---- parser ------------------------------------------------------------

    void parseLine_artistTitle()
    {
        const ImportEntry e = parseLine(QStringLiteral("Miles Davis - So What"));
        QCOMPARE(e.artist, QStringLiteral("Miles Davis"));
        QCOMPARE(e.title, QStringLiteral("So What"));
    }

    void parseLine_numberedWithDuration()
    {
        const ImportEntry e = parseLine(QStringLiteral("07. Radiohead - Karma Police (4:21)"));
        QCOMPARE(e.artist, QStringLiteral("Radiohead"));
        QCOMPARE(e.title, QStringLiteral("Karma Police"));
    }

    void parseLine_enDash()
    {
        const ImportEntry e = parseLine(QStringLiteral("The Beatles – Hey Jude"));
        QCOMPARE(e.artist, QStringLiteral("The Beatles"));
        QCOMPARE(e.title, QStringLiteral("Hey Jude"));
    }

    void parseLine_noSeparator()
    {
        const ImportEntry e = parseLine(QStringLiteral("Karma Police"));
        QVERIFY(e.artist.isEmpty());
        QCOMPARE(e.title, QStringLiteral("Karma Police"));
    }

    void parse_plainTextSkipsBlanksAndComments()
    {
        const auto entries = parse(QStringLiteral(
            "Miles Davis - So What\n\n# a comment\nRadiohead - Karma Police\n"));
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries.at(1).title, QStringLiteral("Karma Police"));
    }

    void parse_m3uExtinf()
    {
        const auto entries = parse(QStringLiteral(
            "#EXTM3U\n"
            "#EXTINF:540,Miles Davis - So What\n"
            "/music/miles/kind-of-blue/01 So What.flac\n"
            "#EXTINF:261,Radiohead - Karma Police\n"
            "/elsewhere/karma.flac\n"));
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries.first().artist, QStringLiteral("Miles Davis"));
        QCOMPARE(entries.first().directPath,
                 QStringLiteral("/music/miles/kind-of-blue/01 So What.flac"));
        QCOMPARE(entries.first().durationMs, qint64(540000));
        QCOMPARE(entries.at(1).title, QStringLiteral("Karma Police"));
    }

    void parse_csvOurExport()
    {
        const auto entries = parse(QStringLiteral(
            "ordinal,title,artist,album,duration_ms,path,status,query,comment\n"
            "1,\"So What\",\"Miles Davis\",\"Kind of Blue\",540000,\"/music/x.flac\",\"matched\",\"\",\"\"\n"));
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first().title, QStringLiteral("So What"));
        QCOMPARE(entries.first().album, QStringLiteral("Kind of Blue"));
        QCOMPARE(entries.first().durationMs, qint64(540000));
        QCOMPARE(entries.first().directPath, QStringLiteral("/music/x.flac"));
    }

    void parse_csvForeignHeader()
    {
        const auto entries = parse(QStringLiteral(
            "Track name,Artist name,Album,Duration\n"
            "Karma Police,Radiohead,OK Computer,261\n"));
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first().artist, QStringLiteral("Radiohead"));
        QCOMPARE(entries.first().durationMs, qint64(261000));  // seconds heuristic
    }

    void parse_jsonlItems()
    {
        ImportHeader header;
        const auto entries = parse(QStringLiteral(
            "{\"title\":\"So What\",\"artist\":\"Miles Davis\",\"album\":\"Kind of Blue\","
            "\"durationMs\":540000,\"externalId\":\"youtube:abc\",\"comment\":\"jazz\"}\n"
            "{\"directPath\":\"/music/x.flac\"}\n"), Format::Auto, &header);
        QVERIFY(!header.present);
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries.first().title, QStringLiteral("So What"));
        QCOMPARE(entries.first().artist, QStringLiteral("Miles Davis"));
        QCOMPARE(entries.first().album, QStringLiteral("Kind of Blue"));
        QCOMPARE(entries.first().durationMs, qint64(540000));
        QCOMPARE(entries.first().externalId, QStringLiteral("youtube:abc"));
        QCOMPARE(entries.first().comment, QStringLiteral("jazz"));
        QCOMPARE(entries.at(1).directPath, QStringLiteral("/music/x.flac"));
    }

    void parse_jsonlHeaderAndTolerance()
    {
        ImportHeader header;
        const auto entries = parse(QStringLiteral(
            "{\"playlist\":{\"name\":\"Mix 2019\",\"comment\":\"from takeout\"}}\n"
            "\n"
            "# a comment line\n"
            "{\"title\":\"Karma Police\",\"artist\":\"Radiohead\",\"durationMs\":\"261000\",\"addedAt\":1604954896}\n"
            "{ this is not valid json }\n"
            "{\"comment\":\"no title or path\"}\n"
            "{\"title\":\"Hey Jude\",\"durationMs\":-5}\n"), Format::Auto, &header);
        QVERIFY(header.present);
        QCOMPARE(header.name, QStringLiteral("Mix 2019"));
        QCOMPARE(header.comment, QStringLiteral("from takeout"));
        // Blank, comment, malformed and the title/path-less line are all skipped.
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries.first().title, QStringLiteral("Karma Police"));
        QCOMPARE(entries.first().durationMs, qint64(261000));  // numeric string coerced
        QCOMPARE(entries.first().addedAt, qint64(1604954896));
        QCOMPARE(entries.at(1).title, QStringLiteral("Hey Jude"));
        QCOMPARE(entries.at(1).durationMs, qint64(0));          // negative clamped
    }

    void parse_jsonlAddedAtNumericStringAndInvalidValues()
    {
        const auto entries = parse(QStringLiteral(
            "{\"title\":\"String timestamp\",\"addedAt\":\"1604954896\"}\n"
            "{\"title\":\"Zero\",\"addedAt\":0}\n"
            "{\"title\":\"Negative\",\"addedAt\":-1}\n"
            "{\"title\":\"Fraction\",\"addedAt\":1604954896.5}\n"
            "{\"title\":\"Malformed\",\"addedAt\":\"1604.954896\"}\n"
            "{\"title\":\"Out of range\",\"addedAt\":253402300800}\n"
            "{\"title\":\"Missing\"}\n"), Format::Jsonl);
        QCOMPARE(entries.size(), 7);
        QCOMPARE(entries.at(0).addedAt, qint64(1604954896));
        for (qsizetype i = 1; i < entries.size(); ++i) {
            QCOMPARE(entries.at(i).addedAt, qint64(0));
        }
    }

    void parse_jsonlHeaderOnlyWhenFirst()
    {
        // A "playlist" object that is not the first content line is treated as a
        // (skipped) item, not a header.
        ImportHeader header;
        const auto entries = parse(QStringLiteral(
            "{\"title\":\"So What\",\"artist\":\"Miles Davis\"}\n"
            "{\"playlist\":{\"name\":\"Late\"}}\n"), Format::Auto, &header);
        QVERIFY(!header.present);
        QCOMPARE(entries.size(), 1);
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
        std::atomic_bool cancelled{true};
        ImportHeader header{true, QStringLiteral("Old"), {}};
        QVERIFY(parse(text, Format::Auto, &header, &cancelled).isEmpty());
        QVERIFY(!header.present);
        cancelled.store(false);
        QVERIFY(!parse(text, Format::Auto, &header, &cancelled).isEmpty());
    }

    void parse_csvFallbackAndBlankFirstLine()
    {
        const QString text = QStringLiteral("unusable,header\nArtist - Song\n");
        const auto entries = parse(text, Format::Csv);
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries.last().title, QStringLiteral("Song"));
        const auto blankFirst = parse(QStringLiteral("\ntitle,artist\nSong,Artist\n"));
        QCOMPARE(blankFirst.size(), 2);
        QCOMPARE(blankFirst.first().title, QStringLiteral("title,artist"));
        QVERIFY(parse(QString(), Format::Csv).isEmpty());
    }

    void stripTitleNoise_packaging()
    {
        QCOMPARE(stripTitleNoise(QStringLiteral("Karma Police (Official Video) [Remastered 2017]")),
                 QStringLiteral("Karma Police"));
        QCOMPARE(stripTitleNoise(QStringLiteral("Hey Jude feat. Nobody")),
                 QStringLiteral("Hey Jude"));
        // Meaningful parentheses survive.
        QCOMPARE(stripTitleNoise(QStringLiteral("Time (Pink Floyd)")),
                 QStringLiteral("Time (Pink Floyd)"));
    }

    void normalizeForMatch_strips()
    {
        QCOMPARE(normalizeForMatch(QStringLiteral("  Beyoncé — HALO!! ")),
                 QStringLiteral("beyonce halo"));
    }

    // ---- matcher -----------------------------------------------------------

    void match_uniqueTitleArtist()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Miles Davis - So What")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path,
                 QStringLiteral("/music/miles/kind-of-blue/01 So What.flac"));
        QVERIFY(!outcome.queryUsed.isEmpty());
    }

    void match_noisyTitleStillMatches()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Radiohead - Karma Police (Official Video)")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.title, QStringLiteral("Karma Police"));
    }

    void match_duplicateTrackIsMultiMatch()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("The Beatles - Hey Jude")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        QCOMPARE(outcome.candidatePaths.size(), 2);
    }

    void match_albumTiebreakerResolvesDuplicate()
    {
        ImportEntry entry = parseLine(QStringLiteral("The Beatles - Hey Jude"));
        entry.album = QStringLiteral("Past Masters");
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path,
                 QStringLiteral("/music/beatles/past-masters/hey jude.flac"));
    }

    void match_unknownIsPending()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Aphex Twin - Windowlicker")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
        QVERIFY(!outcome.queryUsed.isEmpty());  // edit modal can still re-run it
    }

    void match_confidentHitIsMatched()
    {
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Miles Davis - So What")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QVERIFY(outcome.confidence0To100 >= PlaylistMatcher::kMatchedConfidence);
    }

    void match_relaxedFallbackIsApproximate()
    {
        // No "Artist - Title" separator, and the artist words live in the artist
        // field, not the title — so the scoped query misses and only the relaxed
        // free-text fallback resolves it: a single auto-pick, flagged Approximate.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Miles Davis So What")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Approximate);
        QCOMPARE(outcome.best.title, QStringLiteral("So What"));
        QVERIFY(outcome.confidence0To100 > 0
                && outcome.confidence0To100 < PlaylistMatcher::kMatchedConfidence);
    }

    void match_radioEditNoiseStripped()
    {
        // "(Clean Album Version) (Clean)" tags must not become title tokens — if
        // they do, the real track is excluded (no such subsequence) and a long
        // magnet that does contain them wins. After stripping, Skinnyman matches.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Static-X - Skinnyman (Clean Album Version) (Clean)")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path,
                 QStringLiteral("/music/static-x/start-a-war/06 Skinnyman.flac"));
    }

    void match_longFieldMagnetNotClaimed()
    {
        // A short query that only a long title could fuzzily subsequence must never
        // be auto-matched to that magnet — better Pending than a confident-wrong
        // green. (This is the Eugene-Onegin false positive the coverage guard kills.)
        ImportEntry entry;
        entry.artist = QStringLiteral("Aria");
        entry.title = QStringLiteral("Stan");
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        // The title word "stan" appears in no real title, so the title-overlap gate
        // also drops the long magnet → genuinely unmatched, not a multi of noise.
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void match_noTitleOverlapIsNotMatched()
    {
        // Artist matches a real artist, but the title shares no real word with any
        // track — must not latch onto an unrelated song via artist/fuzzy noise.
        ImportEntry entry;
        entry.artist = QStringLiteral("Miles Davis");
        entry.title = QStringLiteral("Galactic Penguins");
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void match_versionDiscriminatorPicksRightCopy()
    {
        // The library holds three "My Hood" versions; the source carries "(Full
        // Mix)". Trying the full title before the noise-stripped one must pick the
        // Full Mix copy rather than collapse to MultiMatch.
        ImportEntry entry;
        entry.artist = QStringLiteral("Suni Clay");
        entry.title = QStringLiteral("My Hood (Full Mix)");
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path, QStringLiteral("/music/suni/01 my hood full.flac"));
    }

    void match_ambiguousVersionsStayMulti()
    {
        // Without a discriminator, the three versions are genuinely ambiguous.
        ImportEntry entry;
        entry.artist = QStringLiteral("Suni Clay");
        entry.title = QStringLiteral("My Hood");
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        QVERIFY(outcome.candidatePaths.size() >= 2);
    }

    void match_separatorVariantStillResolves()
    {
        // Source writes "and"; library has "&". The strict phrase tiers miss, but
        // the relaxed token fallback (separators drop out) still resolves it.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Simon and Garfunkel - The Sound of Silence")));
        QVERIFY(outcome.decision != PlaylistMatcher::Decision::Pending);
        QCOMPARE(outcome.best.path, QStringLiteral("/music/simon/01 sound of silence.flac"));
    }

    void match_titleAnchoredArtistSubsetIsMatched()
    {
        // The source credits every feature; the library tags the lead alone. The
        // artist phrase misses, but the title anchors the hit and the credits agree
        // by token subset, so it resolves as a single pick at the tier's confidence.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Usher feat. Lil Jon & Ludacris - Yeah!")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path, QStringLiteral("/music/usher/confessions/02 yeah.flac"));
        QCOMPARE(outcome.confidence0To100,
                 PlaylistMatcher::kConfidenceTitleAnchoredExact + PlaylistMatcher::kConfidenceUncontested);
    }

    void match_shorterCreditResolvesAtScopedTier()
    {
        // A terse source credit against a longer library credit is a phrase
        // substring, so the scoped tier resolves it before title anchoring runs.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Lil Jon - Get Low")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path, QStringLiteral("/music/liljon/kings-of-crunk/12 get low.flac"));
        QVERIFY(outcome.confidence0To100 > PlaylistMatcher::kConfidenceScopedExact);
    }

    void match_titleAnchoredDisjointArtistNotAdmitted()
    {
        // Same title under two unrelated artists, and the source names a third:
        // the title anchors both copies but neither credit agrees, so the tier
        // admits nothing and no copy is auto-picked.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Ying Yang Twins - Get Low")));
        QVERIFY(outcome.decision != PlaylistMatcher::Decision::Matched);
        QVERIFY(outcome.decision != PlaylistMatcher::Decision::Approximate);
        QVERIFY(!outcome.candidatePaths.contains(
            QStringLiteral("/music/liljon/kings-of-crunk/12 get low.flac")));
    }

    void match_titleAnchoredCloseCopiesStayMulti()
    {
        // Both copies agree with the reordered source credit; neither is a phrase
        // match. The tier must present both, not pick the first title hit blindly.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Lil Jon and DJ Snake - Turn Down for What")));
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::MultiMatch);
        QCOMPARE(outcome.candidatePaths.size(), 2);
        QVERIFY(outcome.candidatePaths.contains(
            QStringLiteral("/music/djsnake/encore/03 turn down for what.flac")));
        QVERIFY(outcome.candidatePaths.contains(
            QStringLiteral("/music/liljon/singles/turn down for what.mp3")));
    }

    void match_titleAnchoredSkippedInExactOnly()
    {
        // Exact only means both artist and title match exactly: the token-subset
        // tolerance is a guess and stays off.
        const auto outcome = PlaylistMatcher::match(m_index,
            parseLine(QStringLiteral("Usher feat. Lil Jon & Ludacris - Yeah!")), /*exactOnly=*/true);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Pending);
    }

    void artistCreditsAgree_tokenSubset()
    {
        using PlaylistMatcher::artistCreditsAgree;
        // Subset in either direction, order-free, join words ignored.
        QVERIFY(artistCreditsAgree(QStringLiteral("Lil Jon"),
                                   QStringLiteral("Lil Jon & The East Side Boyz")));
        QVERIFY(artistCreditsAgree(QStringLiteral("Lil Jon & The East Side Boyz"),
                                   QStringLiteral("Lil Jon")));
        QVERIFY(artistCreditsAgree(QStringLiteral("Simon and Garfunkel"),
                                   QStringLiteral("Simon & Garfunkel")));
        QVERIFY(artistCreditsAgree(QStringLiteral("Lil Jon feat. Ying Yang Twins"),
                                   QStringLiteral("Lil Jon")));
        QVERIFY(artistCreditsAgree(QStringLiteral("The Beatles"), QStringLiteral("Beatles")));
        QVERIFY(artistCreditsAgree(QStringLiteral("Beyoncé"), QStringLiteral("Beyonce")));
        // Each side names someone the other does not: a feature credit is not a
        // subset of a different collaboration, whatever the lead they share.
        QVERIFY(!artistCreditsAgree(QStringLiteral("Lil Jon feat. Ying Yang Twins"),
                                    QStringLiteral("Lil Jon & The East Side Boyz")));
        QVERIFY(!artistCreditsAgree(QStringLiteral("Ying Yang Twins"),
                                    QStringLiteral("Lil Jon & The East Side Boyz")));
        // A name made only of join words is still a name, and never a wildcard.
        QVERIFY(artistCreditsAgree(QStringLiteral("The The"), QStringLiteral("The The")));
        QVERIFY(!artistCreditsAgree(QStringLiteral("The The"), QStringLiteral("The Beatles")));
        QVERIFY(!artistCreditsAgree(QStringLiteral("X"), QStringLiteral("Static-X")));
        QVERIFY(!artistCreditsAgree(QString(), QStringLiteral("Lil Jon")));
    }

    void match_directPathWins()
    {
        ImportEntry entry;
        entry.directPath = QStringLiteral("/music/radiohead/ok-computer/06 Karma Police.flac");
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.title, QStringLiteral("Karma Police"));
    }

    // ---- youtube adapter (offline json parsing) ----------------------------

    void youtube_entriesFromJson()
    {
        const QByteArray json = R"({
            "title": "Jazz Mix",
            "entries": [
                {"id": "abc123", "title": "So What", "channel": "Miles Davis - Topic", "duration": 540.0},
                {"id": "def456", "title": "Radiohead - Karma Police", "channel": "someuser", "duration": 261},
                {"id": "gone", "title": "[Deleted video]", "channel": "", "duration": null}
            ]
        })";
        QString title;
        const auto entries = YouTubePlaylistFetcher::entriesFromJson(json, &title);
        QCOMPARE(title, QStringLiteral("Jazz Mix"));
        QCOMPARE(entries.size(), 2);  // deleted video dropped
        // YT Music style: bare title, artist from the "- Topic" channel.
        QCOMPARE(entries.at(0).title, QStringLiteral("So What"));
        QCOMPARE(entries.at(0).artist, QStringLiteral("Miles Davis"));
        QCOMPARE(entries.at(0).durationMs, qint64(540000));
        QCOMPARE(entries.at(0).externalId, QStringLiteral("abc123"));
        // Plain YouTube style: "Artist - Title" in the video title wins.
        QCOMPARE(entries.at(1).artist, QStringLiteral("Radiohead"));
        QCOMPARE(entries.at(1).title, QStringLiteral("Karma Police"));
    }

    void youtube_urlDetection()
    {
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(QStringLiteral("https://notyoutube.com/playlist?list=abc")));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(QStringLiteral("file://youtube.com/playlist?list=abc")));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(QStringLiteral("http://music.youtube.com/playlist?list=PLabc")));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(QStringLiteral("--exec=touch /tmp/should-not-run")));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(QStringLiteral("-f best https://youtube.com/playlist?list=PLabc")));
        QVERIFY(YouTubePlaylistFetcher::looksLikePlaylistUrl(
            QStringLiteral("https://music.youtube.com/playlist?list=PLabc")));
        QVERIFY(YouTubePlaylistFetcher::looksLikePlaylistUrl(
            QStringLiteral("https://www.youtube.com/watch?v=x&list=PLabc")));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(
            QStringLiteral("https://www.youtube.com/watch?v=x")));
        QVERIFY(!YouTubePlaylistFetcher::looksLikePlaylistUrl(
            QStringLiteral("https://example.com/playlist?list=PLabc")));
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
            auto ec = fetcher.error.connectScoped([&](const QString &) { ++errorCount; });
            fetcher.fetch(QStringLiteral("--exec=touch ") + temp.filePath(QStringLiteral("pwned")));
            QCOMPARE(errorCount, 1);
            QVERIFY(!fetcher.isFetching());
            QVERIFY(!QFileInfo::exists(argsLog));
            QVERIFY(!QFileInfo::exists(temp.filePath(QStringLiteral("pwned"))));
        }

        // Plain HTTP URLs must also be rejected before launching yt-dlp.
        {
            YouTubePlaylistFetcher fetcher;
            int errorCount = 0;
            auto ec = fetcher.error.connectScoped([&](const QString &) { ++errorCount; });
            fetcher.fetch(QStringLiteral("http://music.youtube.com/playlist?list=PLabc"));
            QCOMPARE(errorCount, 1);
            QVERIFY(!fetcher.isFetching());
            QVERIFY(!QFileInfo::exists(argsLog));
        }

        // Valid HTTPS playlist URL launches yt-dlp with "--" immediately preceding the URL.
        {
            YouTubePlaylistFetcher fetcher;
            int finishedCount = 0;
            int errorCount = 0;
            auto fc = fetcher.finished.connectScoped([&](const QVector<PlaylistImport::ImportEntry> &, const QString &) {
                ++finishedCount;
            });
            auto ec = fetcher.error.connectScoped([&](const QString &) { ++errorCount; });
            const QString url = QStringLiteral("https://music.youtube.com/playlist?list=PLabc");
            fetcher.fetch(url);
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
            fetcher->fetch(QStringLiteral("https://music.youtube.com/playlist?list=PLsleep"));
            QVERIFY(fetcher->isFetching());
            fetcher.reset();
        }
    }

    void match_foreignPathFallsBackToBasename()
    {
        ImportEntry entry = parseLine(QStringLiteral("Radiohead - Karma Police"));
        entry.directPath = QStringLiteral("C:/Users/other/Music/06 Karma Police.flac");
        const auto outcome = PlaylistMatcher::match(m_index, entry);
        QCOMPARE(outcome.decision, PlaylistMatcher::Decision::Matched);
        QCOMPARE(outcome.best.path,
                 QStringLiteral("/music/radiohead/ok-computer/06 Karma Police.flac"));
    }
};

QTEST_MAIN(TestPlaylistImport)

#include "test_playlist_import.moc"
