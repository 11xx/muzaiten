#include <QTest>

#include "search/SearchMatcher.h"
#include "search/SearchQuery.h"

using namespace Search;

namespace {

MatchField field(MatchFieldRole role, const QString &text, int weight = 0)
{
    return makeField(role, text, weight);
}

MatchDocument doc(int row, QVector<MatchField> fields, QVector<MatchNumeric> numeric = {})
{
    return {row, std::move(fields), std::move(numeric)};
}

bool matches(const MatchDocument &document, const QString &query, bool fuzzy = false)
{
    return matchDocument(document, SearchQuery::parse(query), fuzzy) != INT_MIN;
}

} // namespace

class TestSearchMatcher : public QObject {
    Q_OBJECT

private slots:
    void freeTextMatchesAnyExposedField()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, QStringLiteral("So What")),
            field(MatchFieldRole::Artist, QStringLiteral("Miles Davis")),
        });
        QVERIFY(matches(document, QStringLiteral("miles")));
        QVERIFY(matches(document, QStringLiteral("what")));
    }

    void fieldPrefixesRouteToExpectedFields()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, QStringLiteral("Song Title")),
            field(MatchFieldRole::Artist, QStringLiteral("Track Artist")),
            field(MatchFieldRole::AlbumArtist, QStringLiteral("Album Artist")),
            field(MatchFieldRole::Album, QStringLiteral("Album Name")),
            field(MatchFieldRole::Path, QStringLiteral("/music/artist/album/song.flac")),
            field(MatchFieldRole::Filename, QStringLiteral("song.flac")),
            field(MatchFieldRole::Codec, QStringLiteral("flac")),
            field(MatchFieldRole::Extension, QStringLiteral("flac")),
        });

        QVERIFY(matches(document, QStringLiteral("title:song")));
        QVERIFY(matches(document, QStringLiteral("artist:track")));
        QVERIFY(matches(document, QStringLiteral("artist:album")));
        QVERIFY(matches(document, QStringLiteral("albumartist:album")));
        QVERIFY(matches(document, QStringLiteral("aa:album")));
        QVERIFY(matches(document, QStringLiteral("album:name")));
        QVERIFY(matches(document, QStringLiteral("path:/music")));
        QVERIFY(matches(document, QStringLiteral("file:song")));
        QVERIFY(matches(document, QStringLiteral("codec:fla")));
        QVERIFY(matches(document, QStringLiteral("ext:flac")));
        QVERIFY(!matches(document, QStringLiteral("ext:mp3")));
    }

    // An Ogg file names its container, not its codec. Each term answers the
    // question it is named for, and neither answers the other's.
    void extensionAndCodecAreSeparateQuestions()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Filename, QStringLiteral("song.oga")),
            field(MatchFieldRole::Codec, QStringLiteral("vorbis")),
            field(MatchFieldRole::Extension, QStringLiteral("oga")),
        });

        QVERIFY(matches(document, QStringLiteral("ext:oga")));
        QVERIFY(matches(document, QStringLiteral("codec:vorbis")));
        QVERIFY(!matches(document, QStringLiteral("ext:vorbis")));
        QVERIFY(!matches(document, QStringLiteral("codec:oga")));
    }

    void allTermsMustMatch()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, QStringLiteral("Blue in Green")),
            field(MatchFieldRole::Artist, QStringLiteral("Miles Davis")),
        });
        QVERIFY(matches(document, QStringLiteral("blue miles")));
        QVERIFY(!matches(document, QStringLiteral("blue coltrane")));
    }

    void negatedTermExcludesMatchingDocument()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, QStringLiteral("Blue in Green")),
            field(MatchFieldRole::Artist, QStringLiteral("Miles Davis")),
        });
        QVERIFY(matches(document, QStringLiteral("miles !red")));
        QVERIFY(!matches(document, QStringLiteral("miles !blue")));
    }

    void anchorsWork()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, QStringLiteral("Blue in Green")),
        });
        QVERIFY(matches(document, QStringLiteral("^blue")));
        QVERIFY(matches(document, QStringLiteral("green$")));
        QVERIFY(!matches(document, QStringLiteral("^green")));
    }

    void fuzzyModeMatchesSubsequence()
    {
        const MatchDocument document = doc(0, {
            field(MatchFieldRole::Title, QStringLiteral("So What")),
        });
        QVERIFY(matches(document, QStringLiteral("sw"), true));
        QVERIFY(!matches(document, QStringLiteral("sx"), true));
    }

    // fzf's operators keep fzf's meaning in fuzzy mode: `!` excludes exact
    // substrings, `'` flips a term's exactness, `^` and `$` anchor exactly. A
    // fuzzy negation would drop "abc" for `!ac`; an anchor read as a plain
    // fuzzy term would let `^ac` match it.
    void fuzzyModeOperatorsFollowFzf()
    {
        const MatchDocument document = doc(0, {field(MatchFieldRole::Title, QStringLiteral("abc"))});
        QVERIFY(matches(document, QStringLiteral("ac"), true));
        QVERIFY(matches(document, QStringLiteral("!ac"), true));
        QVERIFY(!matches(document, QStringLiteral("!bc"), true));
        QVERIFY(!matches(document, QStringLiteral("!'ac"), true));
        QVERIFY(matches(document, QStringLiteral("!'ca"), true));
        QVERIFY(!matches(document, QStringLiteral("'ac"), true));
        QVERIFY(matches(document, QStringLiteral("'bc"), true));
        QVERIFY(!matches(document, QStringLiteral("^ac"), true));
        QVERIFY(matches(document, QStringLiteral("^ab"), true));
        QVERIFY(!matches(document, QStringLiteral("ac$"), true));
        QVERIFY(matches(document, QStringLiteral("bc$"), true));
        QVERIFY(!matches(document, QStringLiteral("^ab$"), true));
        QVERIFY(matches(document, QStringLiteral("^abc$"), true));
    }

    // A fuzzy free-text term aligns inside one folder or file name of a path,
    // in the panel filters as in the library index; `path:` spans the path.
    void fuzzyFreeTextMatchesOnePathComponent()
    {
        const MatchDocument document = doc(0, {field(MatchFieldRole::Path, QStringLiteral("/a/c/zzz.bin"))});
        QVERIFY(!matches(document, QStringLiteral("ac"), true));
        QVERIFY(matches(document, QStringLiteral("path:ac"), true));
        QVERIFY(matches(document, QStringLiteral("zb"), true));
    }

    // `'word'` matches the exact text with a word boundary at both ends, as
    // fzf's exact-boundary match does: the field's start or end, or a
    // character that is neither a letter, a digit nor a combining mark,
    // apostrophes and underscores included. Read as a literal quote, the term
    // would match nothing; read as a substring, `'ock'` would match "Rock".
    void boundaryTermMatchesWholeWords()
    {
        const MatchDocument rock = doc(0, {field(MatchFieldRole::Title, QStringLiteral("Rock and Roll"))});
        const MatchDocument punctuated = doc(1, {field(MatchFieldRole::Title, QStringLiteral("Don't Stop (Live_Take)"))});
        const MatchDocument han = doc(2, {field(MatchFieldRole::Title, QString::fromUtf8("东京 夜曲"))});
        const MatchDocument hanRun = doc(3, {field(MatchFieldRole::Title, QString::fromUtf8("东京都"))});
        for (const bool fuzzy : {false, true}) {
            QVERIFY(matches(rock, QStringLiteral("'rock'"), fuzzy));        // field start
            QVERIFY(matches(rock, QStringLiteral("'roll'"), fuzzy));        // field end
            QVERIFY(matches(rock, QStringLiteral("'and'"), fuzzy));         // between spaces
            QVERIFY(!matches(rock, QStringLiteral("'ock'"), fuzzy));
            QVERIFY(!matches(rock, QStringLiteral("'ro'"), fuzzy));
            QVERIFY(!matches(rock, QStringLiteral("'rl'"), fuzzy));         // exact even in fuzzy mode
            QVERIFY(matches(punctuated, QStringLiteral("'don'"), fuzzy));   // before an apostrophe
            QVERIFY(matches(punctuated, QStringLiteral("'t'"), fuzzy));     // after one
            QVERIFY(matches(punctuated, QStringLiteral("'live'"), fuzzy));  // after '(' and before '_'
            QVERIFY(matches(punctuated, QStringLiteral("'take'"), fuzzy));  // between '_' and ')'
            QVERIFY(!matches(punctuated, QStringLiteral("'liv'"), fuzzy));
            QVERIFY(matches(han, QString::fromUtf8("'东京'"), fuzzy));
            QVERIFY(!matches(hanRun, QString::fromUtf8("'东京'"), fuzzy));  // ideographs are letters
        }
    }

    // `!'word'` excludes whole-word matches only, and an anchor outside the
    // quotes pins the word to the field's start or end.
    void boundaryTermNegatesAndAnchors()
    {
        const MatchDocument rock = doc(0, {field(MatchFieldRole::Title, QStringLiteral("Rock and Roll"))});
        const MatchDocument rocky = doc(1, {field(MatchFieldRole::Title, QStringLiteral("Rocky Road"))});
        for (const bool fuzzy : {false, true}) {
            QVERIFY(!matches(rock, QStringLiteral("!'rock'"), fuzzy));
            QVERIFY(matches(rocky, QStringLiteral("!'rock'"), fuzzy));
            QVERIFY(matches(rock, QStringLiteral("^'rock'"), fuzzy));
            QVERIFY(!matches(rocky, QStringLiteral("^'rock'"), fuzzy));
            QVERIFY(matches(rocky, QStringLiteral("^rock"), fuzzy));
            QVERIFY(matches(rock, QStringLiteral("'and'"), fuzzy));
            QVERIFY(!matches(rock, QStringLiteral("'and'$"), fuzzy));
            QVERIFY(matches(rock, QStringLiteral("'roll'$"), fuzzy));
            QVERIFY(matches(rock, QStringLiteral("'title:roll'"), fuzzy));
            QVERIFY(!matches(rock, QStringLiteral("'title:rol'"), fuzzy));
        }
    }

    // A lone `|` between terms ORs them, binding tighter than the AND between
    // terms: `^core go$ | rb$ | py$` needs "core" at the start and one of the
    // three endings. Read as a literal "|", the query would match nothing.
    void barTermOrsAdjacentTerms()
    {
        const QVector<MatchDocument> documents = {
            doc(0, {field(MatchFieldRole::Title, QStringLiteral("core main go"))}),
            doc(1, {field(MatchFieldRole::Title, QStringLiteral("core lib rb"))}),
            doc(2, {field(MatchFieldRole::Title, QStringLiteral("core tool py"))}),
            doc(3, {field(MatchFieldRole::Title, QStringLiteral("core page js"))}),
            doc(4, {field(MatchFieldRole::Title, QStringLiteral("lib go"))}),
        };
        for (const bool fuzzy : {false, true}) {
            QVector<int> rows;
            for (const PanelMatch &m : matchDocumentsInDisplayOrder(
                     documents, SearchQuery::parse(QStringLiteral("^core go$ | rb$ | py$")), fuzzy)) {
                rows.append(m.row);
            }
            QCOMPARE(rows, (QVector<int>{0, 1, 2}));
            QVERIFY(matches(documents[4], QStringLiteral("js | go"), fuzzy));
            QVERIFY(!matches(documents[4], QStringLiteral("js | py"), fuzzy));
            // A trailing bar is ignored; a leading or doubled one is literal text.
            QVERIFY(matches(documents[4], QStringLiteral("go |"), fuzzy));
            QVERIFY(!matches(documents[4], QStringLiteral("| go"), fuzzy));
            QVERIFY(!matches(documents[4], QStringLiteral("js | | go"), fuzzy));
            QVERIFY(matches(doc(5, {field(MatchFieldRole::Title, QStringLiteral("a|b"))}),
                            QStringLiteral("a|b"), fuzzy));
        }
    }

    // A negated alternative is satisfied by its absence, as in fzf:
    // `!live | acoustic` keeps every track without "live" and the live
    // acoustic takes.
    void barTermOrsNegatedAlternatives()
    {
        const MatchDocument live = doc(0, {field(MatchFieldRole::Title, QStringLiteral("Song (Live)"))});
        const MatchDocument liveAcoustic = doc(1, {field(MatchFieldRole::Title, QStringLiteral("Song (Live Acoustic)"))});
        const MatchDocument studio = doc(2, {field(MatchFieldRole::Title, QStringLiteral("Song"))});
        for (const bool fuzzy : {false, true}) {
            QVERIFY(!matches(live, QStringLiteral("!live | acoustic"), fuzzy));
            QVERIFY(matches(liveAcoustic, QStringLiteral("!live | acoustic"), fuzzy));
            QVERIFY(matches(studio, QStringLiteral("!live | acoustic"), fuzzy));
            QVERIFY(matches(live, QStringLiteral("song !live | !acoustic"), fuzzy));
            QVERIFY(!matches(liveAcoustic, QStringLiteral("song !live | !acoustic"), fuzzy));
        }
    }

    // Field prefixes keep their field inside an OR group.
    void barTermKeepsFieldPrefixes()
    {
        const MatchDocument byArtist = doc(0, {field(MatchFieldRole::Artist, QStringLiteral("Miles Davis")),
                                               field(MatchFieldRole::Title, QStringLiteral("So What"))});
        const MatchDocument byAlbum = doc(1, {field(MatchFieldRole::Album, QStringLiteral("Davis Sessions")),
                                              field(MatchFieldRole::Title, QStringLiteral("Blue"))});
        const MatchDocument byTitle = doc(2, {field(MatchFieldRole::Title, QStringLiteral("Davis Song"))});
        const MatchDocument year = doc(3, {field(MatchFieldRole::Title, QStringLiteral("Old"))},
                                       {{TermKind::Year, 1959}});
        for (const bool fuzzy : {false, true}) {
            const QString query = QStringLiteral("artist:davis | album:davis");
            QVERIFY(matches(byArtist, query, fuzzy));
            QVERIFY(matches(byAlbum, query, fuzzy));
            QVERIFY(!matches(byTitle, query, fuzzy));
            QVERIFY(matches(year, QStringLiteral("year:<1960 | year:>2010"), fuzzy));
            QVERIFY(!matches(year, QStringLiteral("year:>1960 | title:new"), fuzzy));
        }
    }

    // A record that matches several alternatives ranks by its best one.
    void barGroupScoresItsBestAlternative()
    {
        const MatchDocument document = doc(0, {field(MatchFieldRole::Title, QStringLiteral("Blue")),
                                               field(MatchFieldRole::Path, QStringLiteral("/x/green.flac"))});
        const SearchQuery title = SearchQuery::parse(QStringLiteral("blue"));
        const SearchQuery either = SearchQuery::parse(QStringLiteral("green | blue"));
        QCOMPARE(matchDocument(document, either, false), matchDocument(document, title, false));
    }

    void numericTermsOnlyMatchExposedValues()
    {
        const MatchDocument document = doc(0,
            {field(MatchFieldRole::Title, QStringLiteral("HiRes Track"))},
            {
                {TermKind::Year, 2024},
                {TermKind::Rating, 90},
                {TermKind::SampleRateHz, 96000},
            });

        QVERIFY(matches(document, QStringLiteral("year:>=2020")));
        QVERIFY(matches(document, QStringLiteral("rating:>=80")));
        QVERIFY(matches(document, QStringLiteral("khz:>=96")));
        QVERIFY(!matches(document, QStringLiteral("dur:>3:00")));
    }

    void displayOrderIsPreserved()
    {
        const QVector<MatchDocument> documents = {
            doc(7, {field(MatchFieldRole::Title, QStringLiteral("Beta Match"))}),
            doc(2, {field(MatchFieldRole::Title, QStringLiteral("Alpha Match"))}),
            doc(5, {field(MatchFieldRole::Title, QStringLiteral("Nope"))}),
        };

        const QVector<PanelMatch> matches = matchDocumentsInDisplayOrder(documents, SearchQuery::parse(QStringLiteral("match")), false);
        QCOMPARE(matches.size(), 2);
        QCOMPARE(matches.at(0).row, 7);
        QCOMPARE(matches.at(1).row, 2);
    }

    void foldedDiacriticMatchingBothDirections()
    {
        const MatchDocument accented = doc(0, {field(MatchFieldRole::Title, QString::fromUtf8("Café del Mar"))});
        QVERIFY(matches(accented, QStringLiteral("cafe")));            // plain query → accented title
        QVERIFY(matches(accented, QString::fromUtf8("café")));         // accented query → accented title

        const MatchDocument plain = doc(1, {field(MatchFieldRole::Title, QStringLiteral("cafe society"))});
        QVERIFY(matches(plain, QString::fromUtf8("café")));            // accented query → plain title (reverse)
    }

    void foldedScriptMatching()
    {
        const MatchDocument greek = doc(0, {field(MatchFieldRole::Artist, QString::fromUtf8("Μάνος"))});
        QVERIFY(matches(greek, QStringLiteral("manos")));

        const MatchDocument cyrillic = doc(1, {field(MatchFieldRole::Artist, QString::fromUtf8("Чайковский"))});
        QVERIFY(matches(cyrillic, QStringLiteral("chaikov")));
    }

    void romajiMatchesKanaTitle()
    {
        // The headline goal: type romaji — whole-word or syllable-by-syllable —
        // and match a kana title via orderless substring AND.
        const MatchDocument kana = doc(0, {field(MatchFieldRole::Title, QString::fromUtf8("さんしんのはな"))});
        QVERIFY(matches(kana, QStringLiteral("sanshin no hana")));
        QVERIFY(matches(kana, QStringLiteral("san shin no ha na")));

        // Kanji passes through, so typing the original characters still matches.
        const MatchDocument kanji = doc(1, {field(MatchFieldRole::Title, QString::fromUtf8("三線の花"))});
        QVERIFY(matches(kanji, QString::fromUtf8("三線")));
    }
};

QTEST_MAIN(TestSearchMatcher)
#include "test_search_matcher.moc"
