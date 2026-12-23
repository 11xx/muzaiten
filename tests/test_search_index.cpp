#include <QScopeGuard>
#include <QSet>
#include <QString>
#include <QTest>
#include <QThread>
#include <QVector>
#include <algorithm>
#include <atomic>
#include <cerrno>

#ifdef __linux__
#include <dlfcn.h>
#include <pthread.h>
#endif

#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

using namespace Search;

#ifdef __linux__
namespace {

std::atomic<bool> g_injectPthreadCreate{false};
pthread_t g_injectThread{};
std::atomic<int> g_pthreadAttempts{0};
std::atomic<int> g_pthreadFailFrom{0};

using PthreadCreateFn = int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);

} // namespace

extern "C" int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                              void *(*startRoutine)(void *), void *arg)
{
    static const auto realCreate = reinterpret_cast<PthreadCreateFn>(dlsym(RTLD_NEXT, "pthread_create"));
    if (g_injectPthreadCreate.load(std::memory_order_acquire)
        && pthread_equal(pthread_self(), g_injectThread)) {
        const int attempt = g_pthreadAttempts.fetch_add(1, std::memory_order_relaxed) + 1;
        const int failFrom = g_pthreadFailFrom.load(std::memory_order_relaxed);
        if (failFrom > 0 && attempt >= failFrom) return EAGAIN;
    }
    return realCreate(thread, attr, startRoutine, arg);
}
#endif

static SearchRecord makeRecord(const QString &title,
                                const QString &artist,
                                const QString &album,
                                const QString &path = {},
                                const QString &date = {},
                                const QString &codec = {},
                                int sampleRateHz = 0,
                                int bitrateKbps = 0,
                                int channels = 0,
                                int rating = -1)
{
    SearchRecord r;
    r.title           = title.toStdString();
    r.artistName      = artist.toStdString();
    r.albumArtistName = artist.toStdString();
    r.albumTitle      = album.toStdString();
    r.date            = date.toStdString();
    const QString fn  = path.section(QLatin1Char('/'), -1);
    r.filename        = fn.toStdString();
    r.path            = path.toStdString();
    r.codec           = codec.toStdString();
    r.sampleRateHz    = sampleRateHz;
    r.bitrateKbps     = bitrateKbps;
    r.channels        = channels;
    r.rating0To100    = rating;
    r.normTitle        = title.toLower().toStdString();
    r.normArtist       = artist.toLower().toStdString();
    r.normAlbumArtist  = artist.toLower().toStdString();
    r.normAlbum        = album.toLower().toStdString();
    r.normFilename     = fn.toLower().toStdString();
    r.normPath         = path.toLower().toStdString();
    return r;
}

static SearchRecord foldedPath(const QString &path)
{
    SearchRecord record = makeRecord({}, {}, {}, path);
    foldRecordNorms(record);
    return record;
}

class TestSearchIndex : public QObject {
    Q_OBJECT

private slots:
    void persistenceSnapshotSurvivesClearAndRebuild()
    {
        SearchIndex index;
        index.build({makeRecord(QStringLiteral("Original"), {}, {})});
        const std::vector<SearchRecord> snapshot = index.records();
        const auto generation = index.generation();
        index.clear();
        QVERIFY(index.isEmpty());
        QVERIFY(index.generation() != generation);
        QCOMPARE(index.records().capacity(), std::size_t(0));
        index.append({makeRecord(QStringLiteral("Latest"), {}, {})});
        QCOMPARE(snapshot.front().title, std::string("Original"));
        QCOMPARE(index.records().front().title, std::string("Latest"));
    }

    void folderTreePreservesPlainResults()
    {
        const std::vector<SearchRecord> records = {
            foldedPath(QStringLiteral("/Music/Shared/Alpha/song.flac")),
            foldedPath(QStringLiteral("/Music/Shared/Beta/other.mp3")),
            foldedPath(QStringLiteral("/Other/Shared/Alpha/third.flac")),
            foldedPath(QString::fromUtf8("/Рыбин/Борисенкоі/song.flac")),
            foldedPath(QString::fromUtf8("/Рыбин/Борисенкоі/друга.flac")),
            foldedPath(QString::fromUtf8("/Музика/Яблуко/пісня.flac")),
            foldedPath(QStringLiteral("mpd:station")),
            foldedPath(QStringLiteral("baretrack.flac")),
            foldedPath(QString::fromUtf8("Music／Shared／Fullwidth.flac")),
        };
        SearchIndex built;
        built.build(records);
        SearchIndex appended;
        appended.append(std::vector<SearchRecord>(records.begin(), records.begin() + 3));
        appended.append(std::vector<SearchRecord>(records.begin() + 3, records.begin() + 7));
        appended.append(std::vector<SearchRecord>(records.begin() + 7, records.end()));
        SearchIndex cleared;
        cleared.build({foldedPath(QStringLiteral("obsolete/name.flac"))});
        cleared.clear();
        cleared.build(records);

        const QStringList queries = {
            QStringLiteral("music"), QStringLiteral("shared"), QStringLiteral("alpha"),
            QStringLiteral("song"), QStringLiteral("path:shared"), QStringLiteral("path:music"),
            QStringLiteral("path:mpd"), QStringLiteral("station"), QStringLiteral("baretrack"),
            QStringLiteral("fullwidth"), QStringLiteral("ry"), QStringLiteral("borys"),
            QStringLiteral("path:ry"), QStringLiteral("path:borys"),
            QStringLiteral("^path:music"), QStringLiteral("path:shared/alpha"),
            QStringLiteral("'music"), QStringLiteral("!shared"),
            QStringLiteral("shared song"), QStringLiteral("shared !beta"),
        };
        for (const QString &text : queries) {
            const SearchQuery query = SearchQuery::parse(text.toStdString());
            struct Hit { int score; int index; };
            std::vector<Hit> expected;
            for (std::size_t i = 0; i < records.size(); ++i) {
                const int score = matchSearchRecord(records[i], query, false);
                if (score != INT_MIN) expected.push_back({score, static_cast<int>(i)});
            }
            std::sort(expected.begin(), expected.end(), [](const Hit &a, const Hit &b) {
                return a.score != b.score ? a.score > b.score : a.index < b.index;
            });
            for (const SearchIndex *index : {&built, &appended, &cleared}) {
                int total = -1;
                const auto actual = index->match(query, false, {}, &total);
                QCOMPARE(total, static_cast<int>(expected.size()));
                QCOMPARE(actual.size(), expected.size());
                for (std::size_t i = 0; i < actual.size(); ++i) {
                    QCOMPARE(actual[i].index, expected[i].index);
                    QCOMPARE(actual[i].score, expected[i].score);
                }
            }
        }
        for (const QString &text : {QStringLiteral("shared"), QStringLiteral("song"),
                                    QStringLiteral("borys"), QStringLiteral("path:ry")}) {
            const SearchQuery query = SearchQuery::parse(text.toStdString());
            const auto expected = built.match(query, true);
            for (const SearchIndex *index : {&appended, &cleared}) {
                const auto actual = index->match(query, true);
                QCOMPARE(actual.size(), expected.size());
                for (std::size_t i = 0; i < actual.size(); ++i) {
                    QCOMPARE(actual[i].index, expected[i].index);
                    QCOMPARE(actual[i].score, expected[i].score);
                }
            }
        }
    }

    void fuzzyPathStaysInsideAComponent()
    {
        SearchIndex index;
        index.build({foldedPath(QStringLiteral("/a/c/zzz.bin")),
                     foldedPath(QStringLiteral("/ac/zzz.bin")),
                     foldedPath(QStringLiteral("/root/zzz.bin"))});
        const auto free = index.match(SearchQuery::parse("ac"), true);
        QCOMPARE(free.size(), std::size_t{1});
        QCOMPARE(free[0].index, 1);
        const auto scoped = index.match(SearchQuery::parse("path:ac"), true);
        QCOMPARE(scoped.size(), std::size_t{2});
    }

    // Each case is one class of record the index used to decide differently
    // from the per-record matcher. The index and the matcher must agree on
    // every record's membership and score, and the matcher must hold the
    // documented rule.
    void fuzzyIndexAgreesWithPerRecordMatcher_data()
    {
        QTest::addColumn<QString>("path");
        QTest::addColumn<QString>("query");
        QTest::addColumn<bool>("referenceMatches");
        // The matcher let a fuzzy free-text term span folders, so the index,
        // which aligns inside one folder or file name, dropped the record.
        QTest::newRow("term spanning folders") << QStringLiteral("/a/c/zzz.bin") << QStringLiteral("ac") << false;
        // A negated term was a fuzzy exclusion: the matcher excluded letters
        // spanning folders that the index let through. `!` is exact.
        QTest::newRow("negation spanning folders") << QStringLiteral("/a/c/zzz.bin") << QStringLiteral("!ac") << true;
        QTest::newRow("negation inside a folder") << QStringLiteral("/abc/zzz.bin") << QStringLiteral("!ac") << true;
        // Both matched, but the matcher scored the alignment inside the whole
        // path while the index scored it inside the file name, so rank differed.
        QTest::newRow("score of a file name") << QStringLiteral("/xy/ab.flac") << QStringLiteral("ab") << true;
    }

    void fuzzyIndexAgreesWithPerRecordMatcher()
    {
        QFETCH(QString, path);
        QFETCH(QString, query);
        QFETCH(bool, referenceMatches);
        const SearchRecord record = foldedPath(path);
        const SearchQuery parsed = SearchQuery::parse(query.toStdString());
        const int reference = matchSearchRecord(record, parsed, true);
        SearchIndex index;
        index.build({record});
        int total = -1;
        const auto results = index.match(parsed, true, {}, &total);
        QCOMPARE(total, reference != INT_MIN ? 1 : 0);
        QCOMPARE(static_cast<int>(results.size()), total);
        if (total) QCOMPARE(results.front().score, reference);
        QCOMPARE(reference != INT_MIN, referenceMatches);
    }

    // The index answers `'word'` and `|` exactly as the per-record matcher
    // does, through its folder table, masks and bounds, and both hold the
    // documented rules: a word inside a folder or file name is bounded by '/'
    // and '.', a letter outside the BMP continues a word, and so does a
    // combining mark.
    void boundaryAndOrAgreeWithPerRecordMatcher_data()
    {
        QTest::addColumn<QString>("query");
        QTest::addColumn<QVector<int>>("expected");
        QTest::newRow("word in a folder") << QStringLiteral("'rock'") << QVector<int>{0, 1};
        QTest::newRow("part of a folder") << QStringLiteral("'roc'") << QVector<int>{};
        QTest::newRow("word in a file name") << QStringLiteral("'roll'") << QVector<int>{0};
        QTest::newRow("path field") << QStringLiteral("'path:rock'") << QVector<int>{0, 1};
        QTest::newRow("single letter") << QStringLiteral("'a'") << QVector<int>{2};
        QTest::newRow("negated word") << QStringLiteral("!'rock'") << QVector<int>{2, 3, 4, 5};
        QTest::newRow("astral letter continues a word")
            << QString::fromUtf8("'\xf0\xa0\x80\x80'") << QVector<int>{3};
        QTest::newRow("mark continues a word")
            << QString::fromUtf8("'\xe0\xa4\xa8\xe0\xa4\xae\xe0\xa4\xb8\xe0\xa5\x8d\xe0\xa4\xa4'")
            << QVector<int>{};
        QTest::newRow("whole word with marks")
            << QString::fromUtf8("'\xe0\xa4\xa8\xe0\xa4\xae\xe0\xa4\xb8\xe0\xa5\x8d\xe0\xa4\xa4\xe0\xa5\x87'")
            << QVector<int>{4};
        QTest::newRow("alternatives") << QStringLiteral("jazz | 'rock'") << QVector<int>{0, 1, 2};
        QTest::newRow("alternatives and a term") << QStringLiteral("jazz | rock 'roll'") << QVector<int>{0};
        QTest::newRow("negated alternative") << QStringLiteral("!rock | jazz") << QVector<int>{2, 3, 4, 5};
        QTest::newRow("field alternatives") << QStringLiteral("artist:quiet | title:a") << QVector<int>{1, 2};
        QTest::newRow("anchored alternatives") << QStringLiteral("^/m | ^a") << QVector<int>{0, 1, 2, 3, 4, 5};
    }

    void boundaryAndOrAgreeWithPerRecordMatcher()
    {
        QFETCH(QString, query);
        QFETCH(QVector<int>, expected);
        const std::vector<SearchRecord> records = {
            makeRecord(QStringLiteral("Night"), QStringLiteral("Loud"), QStringLiteral("One"),
                       QStringLiteral("/music/rock/roll.flac")),
            makeRecord(QStringLiteral("Day"), QStringLiteral("Quiet"), QStringLiteral("Two"),
                       QStringLiteral("/music/rock/rolls.flac")),
            makeRecord(QStringLiteral("A jazz tune"), QStringLiteral("Quiet"), QStringLiteral("Three"),
                       QStringLiteral("/music/rocks/x.flac")),
            makeRecord(QString::fromUtf8("\xf0\xa0\x80\x80 \xf0\xa0\x80\x80\xf0\xa0\x80\x81"),
                       QStringLiteral("Other"), QStringLiteral("Four"), QStringLiteral("/music/y.flac")),
            makeRecord(QString::fromUtf8("\xe0\xa4\xa8\xe0\xa4\xae\xe0\xa4\xb8\xe0\xa5\x8d\xe0\xa4\xa4\xe0\xa5\x87"),
                       QStringLiteral("Other"), QStringLiteral("Five"), QStringLiteral("/music/z.flac")),
            makeRecord(QString::fromUtf8("\xf0\xa0\x80\x81\xf0\xa0\x80\x80 \xf0\xa0\x80\x80\xf0\xa0\x80\x81"),
                       QStringLiteral("Other"), QStringLiteral("Six"), QStringLiteral("/music/w.flac")),
        };
        SearchIndex index;
        index.build(records);
        const SearchQuery parsed = SearchQuery::parse(query.toStdString());
        for (const bool fuzzy : {false, true}) {
            QVector<int> reference;
            for (std::size_t i = 0; i < records.size(); ++i) {
                if (matchSearchRecord(records[i], parsed, fuzzy) != INT_MIN) reference.append(static_cast<int>(i));
            }
            QCOMPARE(reference, expected);
            int total = -1;
            const auto results = index.match(parsed, fuzzy, {}, &total);
            QCOMPARE(total, static_cast<int>(expected.size()));
            for (const ScoredResult &result : results) {
                QVERIFY(expected.contains(result.index));
                QCOMPARE(result.score, matchSearchRecord(records[static_cast<std::size_t>(result.index)], parsed, fuzzy));
            }
        }
    }

    // Highlighting marks only the whole-word occurrences of `'word'`, and the
    // alternatives of an OR group that occur in the field.
    void boundaryAndOrHighlight()
    {
        for (const bool fuzzy : {false, true}) {
            QCOMPARE(highlightPositions("Rocky Rock", SearchQuery::parse("'rock'"),
                                        HighlightField::Title, fuzzy),
                     (std::vector<int>{6, 7, 8, 9}));
            QCOMPARE(highlightPositions("Rock Rocky", SearchQuery::parse("^'rock'"),
                                        HighlightField::Title, fuzzy),
                     (std::vector<int>{0, 1, 2, 3}));
            QCOMPARE(highlightPositions("Blue Jazz", SearchQuery::parse("'jazz' | blue"),
                                        HighlightField::Title, fuzzy),
                     (std::vector<int>{0, 1, 2, 3, 5, 6, 7, 8}));
        }
    }

    void fuzzyPathHighlightUsesOneComponent()
    {
        const auto free = highlightPositions("/archive/acme/file.flac",
                                             SearchQuery::parse("ame"),
                                             HighlightField::Path, true);
        QCOMPARE(free, (std::vector<int>{9, 11, 12}));
        const auto scoped = highlightPositions("/a/c/file.flac",
                                               SearchQuery::parse("path:ac"),
                                               HighlightField::Path, true);
        QVERIFY(std::find(scoped.begin(), scoped.end(), 1) != scoped.end());
        QVERIFY(std::find(scoped.begin(), scoped.end(), 3) != scoped.end());
    }

    void emptyQuery_returnsNothing()
    {
        SearchIndex idx;
        idx.build({makeRecord(QStringLiteral("So What"), QStringLiteral("Miles Davis"),
                               QStringLiteral("Kind of Blue"))});
        const SearchQuery q = SearchQuery::parse("");
        const auto results = idx.match(q, false);
        QVERIFY(results.empty());
    }

    void singleTermMatchesTitle()
    {
        SearchIndex idx;
        idx.build({makeRecord(QStringLiteral("So What"), QStringLiteral("Miles Davis"),
                               QStringLiteral("Kind of Blue"))});
        const auto results = idx.match(SearchQuery::parse("what"), false);
        QCOMPARE(results.size(), std::size_t{1});
        QCOMPARE(results[0].rec.title, std::string("So What"));
    }

    void orderlessAnd_bothTermsMustMatch()
    {
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("So What"), QStringLiteral("Miles Davis"),
                       QStringLiteral("Kind of Blue")),
            makeRecord(QStringLiteral("Autumn Leaves"), QStringLiteral("Miles Davis"),
                       QStringLiteral("Workin'")),
        });
        // "blue miles" — both must match somewhere
        const auto results = idx.match(SearchQuery::parse("blue miles"), false);
        QCOMPARE(results.size(), std::size_t{1});
        QCOMPARE(results[0].rec.title, std::string("So What"));
    }

    void noMatchIfOnlyPartialAndMatch()
    {
        SearchIndex idx;
        idx.build({makeRecord(QStringLiteral("So What"), QStringLiteral("Miles Davis"),
                               QStringLiteral("Kind of Blue"))});
        const auto results = idx.match(SearchQuery::parse("blue bowie"), false);
        QVERIFY(results.empty());
    }

    void smartCase_lowercaseIsCI()
    {
        SearchIndex idx;
        idx.build({makeRecord(QStringLiteral("Kind of Blue"), QStringLiteral("Miles Davis"),
                               QStringLiteral("Kind of Blue"))});
        // lowercase query → case-insensitive
        const auto results = idx.match(SearchQuery::parse("kind of blue"), false);
        QCOMPARE(results.size(), std::size_t{1});
    }

    void negatedTerm()
    {
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("So What"), QStringLiteral("Miles Davis"),
                       QStringLiteral("Kind of Blue")),
            makeRecord(QStringLiteral("Autumn Leaves"), QStringLiteral("Miles Davis"),
                       QStringLiteral("Workin'")),
        });
        // All miles tracks except those matching "blue"
        const auto results = idx.match(SearchQuery::parse("miles !blue"), false);
        QCOMPARE(results.size(), std::size_t{1});
        QCOMPARE(results[0].rec.title, std::string("Autumn Leaves"));
    }

    void fieldToken_artist()
    {
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("So What"), QStringLiteral("Miles Davis"),
                       QStringLiteral("Kind of Blue")),
            makeRecord(QStringLiteral("Hello"),   QStringLiteral("Adele"),
                       QStringLiteral("21")),
        });
        const auto results = idx.match(SearchQuery::parse("artist:davis"), false);
        QCOMPARE(results.size(), std::size_t{1});
        QCOMPARE(results[0].rec.artistName, std::string("Miles Davis"));
    }

    void fieldToken_ext()
    {
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("Track 1"), QStringLiteral("Artist"), QStringLiteral("Album"),
                       QStringLiteral("/music/a.flac"), {}, QStringLiteral("flac")),
            makeRecord(QStringLiteral("Track 2"), QStringLiteral("Artist"), QStringLiteral("Album"),
                       QStringLiteral("/music/b.mp3"), {}, QStringLiteral("mp3")),
        });
        const auto results = idx.match(SearchQuery::parse("ext:flac"), false);
        QCOMPARE(results.size(), std::size_t{1});
        QCOMPARE(results[0].rec.codec, std::string("flac"));
    }

    void fieldToken_khz_ge()
    {
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("HiRes"), QStringLiteral("A"), QStringLiteral("B"),
                       {}, {}, {}, 96000, 0),
            makeRecord(QStringLiteral("RedBook"), QStringLiteral("A"), QStringLiteral("B"),
                       {}, {}, {}, 44100, 0),
        });
        const auto results = idx.match(SearchQuery::parse("khz:>=96"), false);
        QCOMPARE(results.size(), std::size_t{1});
        QCOMPARE(results[0].rec.title, std::string("HiRes"));
    }

    void fieldToken_rating_ge()
    {
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("Loved"), QStringLiteral("A"), QStringLiteral("B"),
                       {}, {}, {}, 0, 0, 0, 90),
            makeRecord(QStringLiteral("Meh"),   QStringLiteral("A"), QStringLiteral("B"),
                       {}, {}, {}, 0, 0, 0, 50),
        });
        const auto results = idx.match(SearchQuery::parse("rating:>=80"), false);
        QCOMPARE(results.size(), std::size_t{1});
        QCOMPARE(results[0].rec.title, std::string("Loved"));
    }

    void rankingByScore()
    {
        // A title match should rank higher than a path-only match.
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("Some Random Song"), QStringLiteral("Artist"),
                       QStringLiteral("Album"), QStringLiteral("/music/miles/some_random_song.flac")),
            makeRecord(QStringLiteral("Miles Davis Special"), QStringLiteral("Artist"),
                       QStringLiteral("Album"), QStringLiteral("/other/other.flac")),
        });
        const auto results = idx.match(SearchQuery::parse("miles"), false);
        // Both should match, title match should come first
        QCOMPARE(results.size(), std::size_t{2});
        QCOMPARE(results[0].rec.title, std::string("Miles Davis Special"));
    }

    void refactorStillScoreSortsInsteadOfDisplayOrder()
    {
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("Path Only"), QStringLiteral("Artist"),
                       QStringLiteral("Album"), QStringLiteral("/music/blue/path_only.flac")),
            makeRecord(QStringLiteral("Blue Title"), QStringLiteral("Artist"),
                       QStringLiteral("Album"), QStringLiteral("/music/zzz/blue_title.flac")),
        });
        const auto results = idx.match(SearchQuery::parse("blue"), false);
        QCOMPARE(results.size(), std::size_t{2});
        QCOMPARE(results[0].rec.title, std::string("Blue Title"));
    }

    void fuzzyMode_matchesSubsequence()
    {
        SearchIndex idx;
        idx.build({makeRecord(QStringLiteral("So What"), QStringLiteral("Miles Davis"),
                               QStringLiteral("Kind of Blue"))});
        // "sw" should match "So What" in fuzzy mode (s from "So", w from "What")
        const auto results = idx.match(SearchQuery::parse("sw"), true);
        QCOMPARE(results.size(), std::size_t{1});
    }

    void highlightPositionsPopulated()
    {
        // "what" matches title "So What" at positions 3-6
        const std::vector<int> pos = Search::highlightPositions(
            "So What",
            SearchQuery::parse("what"),
            Search::HighlightField::Title, false);
        QVERIFY(!pos.empty());
        QVERIFY(std::find(pos.begin(), pos.end(), 3) != pos.end());
        QVERIFY(std::find(pos.begin(), pos.end(), 6) != pos.end());
    }

    void multipleTermsHighlightAllMatchesPerField()
    {
        // Regression: every matching term must contribute its highlight ranges
        // to a field, not just the last one.
        const std::vector<int> pos = Search::highlightPositions(
            "The Nation Of One",
            SearchQuery::parse("the nation of one"),
            Search::HighlightField::Title, false);
        // "The Nation Of One" has 14 non-space characters; all should be highlighted.
        QSet<int> unique(pos.begin(), pos.end());
        QVERIFY(unique.size() >= 14);
    }

    void extendedFoldEnablesRomajiMatching()
    {
        // A kana/kanji title with a kana sort reading: the unified fold romanizes
        // both the title and the sort reading, so a romaji query matches — and
        // the raw sort name is folded in then freed.
        SearchRecord r = makeRecord(QString::fromUtf8("三線の花"), QStringLiteral("BEGIN"), QStringLiteral("Best"));
        r.titleSort = "サンシンノハナ";
        foldRecordNorms(r);
        QVERIFY(r.titleSort.empty()); // folded in and reclaimed

        SearchIndex idx;
        idx.build({r});
        QCOMPARE(idx.match(SearchQuery::parse("sanshin"), false).size(), std::size_t{1});
    }

    void romanizedQueriesFindNonLatinArtists()
    {
        SearchRecord korean = makeRecord(QStringLiteral("Song"), QString::fromUtf8("악단광칠"), QStringLiteral("Album"));
        SearchRecord pronounced = makeRecord(QString::fromUtf8("한국어"), QStringLiteral("Artist"), QStringLiteral("Album"));
        SearchRecord japanese = makeRecord(QString::fromUtf8("東京の夜"), QStringLiteral("Artist"), QStringLiteral("Album"));
        for (SearchRecord *r : {&korean, &pronounced, &japanese}) foldRecordNorms(*r);

        SearchIndex idx;
        idx.build({korean, pronounced, japanese});
        const auto titleOf = [&](const std::string &query) {
            const auto results = idx.match(SearchQuery::parse(query), false);
            return results.size() == 1 ? results.front().rec.title : std::string();
        };
        QCOMPARE(titleOf("ak dan chil"), std::string("Song"));
        QCOMPARE(titleOf("악단"), std::string("Song"));
        QCOMPARE(titleOf("hangugeo"), std::string("한국어"));
        QCOMPARE(titleOf("hangukeo"), std::string("한국어"));
        QCOMPARE(titleOf("tokyo"), std::string("東京の夜"));
        QCOMPARE(titleOf("dongjing"), std::string("東京の夜"));
        QCOMPARE(titleOf("東"), std::string("東京の夜"));
        QCOMPARE(titleOf("^title:tokyo"), std::string("東京の夜"));

        SearchRecord mixed = makeRecord(QString::fromUtf8("한국어Müller"), QStringLiteral("Artist"), QStringLiteral("Album"));
        foldRecordNorms(mixed);
        SearchIndex mixedIndex;
        mixedIndex.build({mixed});
        for (const std::string &query : {"hangugeoMüller", "hangugeomueller", "한국어mueller"}) {
            QVERIFY2(mixedIndex.match(SearchQuery::parse(query), false).size() == 1, query.c_str());
        }
    }

    void conventionalKoreanNameQueriesFindHangul()
    {
        SearchRecord artist = makeRecord(QStringLiteral("Song"), QString::fromUtf8("이지은"),
                                         QStringLiteral("Album"));
        foldRecordNorms(artist);

        SearchIndex idx;
        idx.build({artist});
        const auto results = idx.match(SearchQuery::parse("lee jieun"), false);
        QCOMPARE(results.size(), std::size_t{1});
        QCOMPARE(results.front().rec.artistName, std::string("이지은"));
    }

    void chinesePolyphoneQueriesMatchBothReadings()
    {
        SearchRecord record = makeRecord(QString::fromUtf8("长发"), QStringLiteral("Artist"),
                                         QStringLiteral("Album"));
        foldRecordNorms(record);

        SearchIndex idx;
        idx.build({record});
        for (const std::string &query : {"zhangfa", "changfa"}) {
            const auto results = idx.match(SearchQuery::parse(query), false);
            QCOMPARE(results.size(), std::size_t{1});
            QCOMPARE(results.front().rec.title, std::string("长发"));
        }
    }

    void crossScriptSearchFixtureMatrix()
    {
        struct Fixture {
            const char *name;
            const char *title;
            const char *titleSort;
            const char *query;
            bool matches;
        };
        const Fixture fixtures[] = {
            {"thai-native", "ป๊อด ModernDog", "", "ป๊อด", true},
            {"thai-native-partial", "ป๊อด ModernDog", "", "ป๊อ", true},
            {"thai-pod", "ป๊อด ModernDog", "", "pod", true},
            {"thai-pot", "ป๊อด ModernDog", "", "pot", true},
            {"thai-artist-name", "ป๊อด ModernDog", "", "moderndog", true},
            {"thai-mark-known-gap", "ป๊อด ModernDog", "", "ป็อด", false},
            {"thai-different-mark-native", "ป็อด", "", "ป็อด", true},
            {"thai-short-o-pop", "ป็อป", "", "pop", true},
            {"thai-short-o-rock", "ร็อก", "", "rok", true},
            {"lao-native-partial", "ວຽງຈັນ", "", "ວຽງ", true},
            {"lao-standard", "ວຽງຈັນ", "", "viangchan", true},
            {"lao-french", "ວຽງຈັນ", "", "wiangjan", true},
            {"chinese-simplified-native", "音乐", "", "音乐", true},
            {"chinese-traditional-query", "音乐", "", "音樂", true},
            {"chinese-pinyin", "音樂", "", "yinyue", true},
            {"chinese-native-partial", "重庆", "", "重", true},
            {"chinese-polyphone-first", "长发", "", "changfa", true},
            {"chinese-polyphone-second", "长发", "", "zhangfa", true},
            {"japanese-kana", "さんしん", "", "sanshin", true},
            {"japanese-katakana", "サンシン", "", "sanshin", true},
            {"japanese-kanji-word", "三線", "", "sanshin", true},
            {"japanese-kanji-native-partial", "三線", "", "線", true},
            {"japanese-single-kanji-native", "線", "", "線", true},
            {"japanese-single-kanji-known-gap", "線", "", "sen", false},
            {"japanese-sort-tag", "三線の花", "Sanshin No Hana", "sanshin", true},
            {"metadata-sort-alias-only", "Sort metadata", "三線の花", "sanshin", true},
            {"korean-native-partial", "악단광칠", "", "악단", true},
            {"korean-standard", "악단광칠", "", "akdan", true},
            {"korean-conventional-name", "이지은", "", "lee jieun", true},
            {"indic-native-partial", "कमला", "", "कम", true},
            {"indic-common-reading", "कमला", "", "kamla", true},
            {"indic-full-vowel-reading", "कमला", "", "kamala", true},
            {"arabic-consonants", "سلام", "", "slam", true},
            {"arabic-common-reading", "سلام", "", "salam", true},
            {"hebrew-consonants", "שלום", "", "shlom", true},
            {"hebrew-common-reading", "שלום", "", "shalom", true},
            {"ukrainian-native", "Їхав Івась на коні", "", "Івась", true},
            {"ukrainian-primary-reading", "Їхав Івась на коні", "", "yikhav", true},
            {"ukrainian-alternate-reading", "Їхав Івась на коні", "", "jihav", true},
            {"mixed-script-native", "한국어Müller", "", "한국어", true},
            {"mixed-script-reading", "한국어Müller", "", "hangugeomueller", true},
            {"canonical-latin", "Café", "", "café", true},
            {"compatibility-kana", "ｶﾞ", "", "が", true},
            {"compatibility-kana-reading", "ｶﾞ", "", "ga", true},
            {"fullwidth-latin", "ＡＢＣ", "", "abc", true},
            {"mro-native", "𖩀𖩁𖩂", "", "𖩁", true},
            {"mro-unread", "𖩀𖩁𖩂", "", "ta", false},
        };

        // FoldThai.cpp preserves Thai vowel and tone marks in the native fold.
        // The U+0E47/U+0E4A spelling difference therefore remains searchable as written.
        // FoldJapanese.cpp reads the seeded 三線 word; its seed table has no single 線 reading.
        // foldgen.py has no Mro transliteration rule, so unhandled letters keep their surface.
        for (const Fixture &fixture : fixtures) {
            SearchRecord record = makeRecord(QString::fromUtf8(fixture.title), QStringLiteral("Artist"),
                                             QStringLiteral("Album"));
            record.titleSort = fixture.titleSort;
            foldRecordNorms(record);

            SearchIndex index;
            index.build({record});
            const auto results = index.match(SearchQuery::parse(fixture.query), false);
            QVERIFY2(results.size() == (fixture.matches ? 1u : 0u), fixture.name);
            if (fixture.matches) QCOMPARE(results.front().rec.title, std::string(fixture.title));
        }
    }

    void crossScriptReadingCollisionsKeepFieldRank()
    {
        SearchRecord simplifiedTitle = makeRecord(QString::fromUtf8("音乐"), QStringLiteral("Artist"),
                                                  QStringLiteral("Album"));
        SearchRecord traditionalArtist = makeRecord(QStringLiteral("Track"), QString::fromUtf8("音樂"),
                                                    QStringLiteral("Album"));
        foldRecordNorms(simplifiedTitle);
        foldRecordNorms(traditionalArtist);

        SearchIndex index;
        index.build({simplifiedTitle, traditionalArtist});
        const auto results = index.match(SearchQuery::parse("yinyue"), false);
        QCOMPARE(results.size(), std::size_t{2});
        QCOMPARE(results[0].rec.title, std::string("音乐"));
        QCOMPARE(results[1].rec.title, std::string("Track"));
        QVERIFY(results[0].score > results[1].score);
    }

    void queriesInTheirOwnScriptFindTextContainingThem()
    {
        // A query typed in a script folds to its primary form, which must
        // occur in some fold of any text containing the query.
        const QList<QPair<QString, QString>> cases = {
            {QString::fromUtf8("パーティー"), QString::fromUtf8("テ")},
            {QString::fromUtf8("パーティー"), QString::fromUtf8("ティ")},
            {QString::fromUtf8("きゃく"), QString::fromUtf8("き")},
            {QString::fromUtf8("きゃく"), QString::fromUtf8("ゃく")},
            {QString::fromUtf8("հետ"), QString::fromUtf8("ետ")},
            {QString::fromUtf8("Ուրախ"), QString::fromUtf8("րախ")},
            {QString::fromUtf8("한국어"), QString::fromUtf8("국어")},
            {QString::fromUtf8("東京の夜"), QString::fromUtf8("京の")},
            {QString::fromUtf8("สวัสดี"), QString::fromUtf8("วัส")},
            {QString::fromUtf8("Їхав Київ"), QString::fromUtf8("иїв")},
            {QString::fromUtf8("こゝろ"), QString::fromUtf8("コヽロ")},
            {QString::fromUtf8("つゞく"), QString::fromUtf8("ツヾク")},
            {QString::fromUtf8("木々"), QString::fromUtf8("木〻")},
        };
        for (const auto &[text, query] : cases) {
            SearchRecord r = makeRecord(text, QStringLiteral("Artist"), QStringLiteral("Album"));
            foldRecordNorms(r);
            SearchIndex idx;
            idx.build({r});
            QVERIFY2(idx.match(SearchQuery::parse(query.toStdString()), false).size() == 1,
                     qPrintable(query + QStringLiteral(" in ") + text));
        }
    }

    void highlightFollowsAlternateReadings()
    {
        // "hangugeo" matches only the pronounced reading; its letters still
        // map back onto the three syllables.
        const std::vector<int> pos = Search::highlightPositions(
            "한국어 노래", SearchQuery::parse("hangugeo"),
            Search::HighlightField::Title, false);
        QCOMPARE(pos, (std::vector<int>{0, 1, 2}));
    }

    void anchorsApplyToEachFoldedForm()
    {
        // The norm carries the display fold and the sort-name fold; an anchor
        // answers against either one, never against their concatenation.
        SearchRecord r = makeRecord(QStringLiteral("The Wall"), QStringLiteral("Pink Floyd"), QStringLiteral("The Wall"));
        r.titleSort = "Wall, The";
        foldRecordNorms(r);

        SearchIndex idx;
        idx.build({r});
        for (const std::string &query : {"title:wall$", "^title:wall", "^title:the", "title:the$"}) {
            QVERIFY2(idx.match(SearchQuery::parse(query), false).size() == 1, query.c_str());
            QVERIFY2(idx.match(SearchQuery::parse(query), true).size() == 1, query.c_str());
        }
        QVERIFY(idx.match(SearchQuery::parse("^title:floyd"), false).empty());
    }

    void appendGrowsIndexIncrementally()
    {
        // Streaming build: append() must extend the index without disturbing the
        // records already in it, and queries must see the appended ones.
        SearchIndex idx;
        idx.append({makeRecord(QStringLiteral("Alpha"), QStringLiteral("A"), QStringLiteral("X"))});
        QCOMPARE(idx.size(), 1);
        QCOMPARE(idx.match(SearchQuery::parse("alpha"), false).size(), std::size_t{1});

        idx.append({makeRecord(QStringLiteral("Beta"), QStringLiteral("B"), QStringLiteral("Y")),
                    makeRecord(QStringLiteral("Gamma"), QStringLiteral("G"), QStringLiteral("Z"))});
        QCOMPARE(idx.size(), 3);
        QCOMPARE(idx.match(SearchQuery::parse("alpha"), false).size(), std::size_t{1}); // still there
        QCOMPARE(idx.match(SearchQuery::parse("gamma"), false).size(), std::size_t{1}); // newly visible
    }

    void highlightMapsFoldedPositionsToDisplayChars()
    {
        // Accented title, plain query — highlight the original (accented) chars.
        const std::vector<int> cafe = Search::highlightPositions(
            "Café", SearchQuery::parse("cafe"),
            Search::HighlightField::Title, false);
        QCOMPARE(cafe, (std::vector<int>{0, 1, 2, 3}));

        // Expansion (ß→ss): both folded chars map back to the single source char.
        const std::vector<int> strasse = Search::highlightPositions(
            "Straße", SearchQuery::parse("strasse"),
            Search::HighlightField::Title, false);
        QCOMPARE(strasse, (std::vector<int>{0, 1, 2, 3, 4, 5}));

        // A character normalization replaces highlights itself (Kelvin sign).
        const std::vector<int> kelvin = Search::highlightPositions(
            QString::fromUcs4(U"A\u212A").toStdString(), SearchQuery::parse("k"),
            Search::HighlightField::Title, false);
        QCOMPARE(kelvin, (std::vector<int>{1}));
        const std::vector<int> vowel = Search::highlightPositions(
            QString::fromUcs4(U"A\u1169").toStdString(), SearchQuery::parse("o"),
            Search::HighlightField::Title, false);
        QCOMPARE(vowel, (std::vector<int>{1}));

        // Romaji query highlights the underlying kana it romanizes.
        const std::vector<int> kana = Search::highlightPositions(
            "さんしん", SearchQuery::parse("shin"),
            Search::HighlightField::Title, false);
        QVERIFY(std::find(kana.begin(), kana.end(), 2) != kana.end()); // し
        QVERIFY(std::find(kana.begin(), kana.end(), 3) != kana.end()); // ん

        // Dictionary word: a romaji query bolds the underlying kanji, spread
        // across the surface (三 and 線 both lit for "sanshin").
        const std::vector<int> kanji = Search::highlightPositions(
            "三線", SearchQuery::parse("sanshin"),
            Search::HighlightField::Title, false);
        QCOMPARE(kanji, (std::vector<int>{0, 1}));
    }

    void largeIndex_parallelScanCoversEveryRowOnce()
    {
        // Large indexes are scanned by several threads over contiguous slices.
        // Plant known matches straddling chunk boundaries (multiples of the
        // per-thread chunk) and at the first/last rows, then confirm each is
        // found exactly once — no record skipped or double-scored at a seam.
        const int N = 20000;
        std::vector<SearchRecord> recs;
        recs.reserve(static_cast<std::size_t>(N));
        for (int i = 0; i < N; ++i) {
            // Filler that never matches "zylophone"; carries its row in `date`.
            recs.push_back(makeRecord(QStringLiteral("Filler Song"), QStringLiteral("Nobody"),
                                      QStringLiteral("Misc"), {}, QString::number(i)));
        }
        QList<int> hitRows = {0, 1, N - 2, N - 1};
        for (int b = 2500; b < N; b += 2500) {
            hitRows << (b - 1) << b << (b + 1); // straddle each likely seam
        }
        for (int row : hitRows) {
            recs[static_cast<std::size_t>(row)] = makeRecord(QStringLiteral("Zylophone Dreams"), QStringLiteral("Nobody"),
                                                             QStringLiteral("Misc"), {}, QString::number(row));
        }

        SearchIndex idx;
        idx.build(recs);

        for (bool fuzzy : {false, true}) {
            int total = -1;
            const auto res = idx.match(SearchQuery::parse("zylophone"), fuzzy, {}, &total);
            QCOMPARE(total, static_cast<int>(hitRows.size()));
            QCOMPARE(res.size(), static_cast<std::size_t>(hitRows.size()));

            // Exactly the planted rows, each once (set equality catches any
            // boundary skip or duplicate).
            QSet<int> found;
            for (const auto &r : res) {
                found.insert(std::stoi(r.rec.date));
            }
            QCOMPARE(found, QSet<int>(hitRows.begin(), hitRows.end()));

            // Equal-score ties resolve by ascending original row, and the merge
            // must preserve that across slices.
            for (std::size_t k = 1; k < res.size(); ++k) {
                QVERIFY(std::stoi(res[k].rec.date) > std::stoi(res[k - 1].rec.date));
            }
        }
    }

    void batchFoldMatchesSerialFoldInOrder()
    {
        // A batch folds across threads, yet every record must carry exactly the
        // norms a serial fold gives it, at its own row: a skipped, repeated or
        // misplaced claim would leave a row unfolded, folded twice (its sort
        // reading lost), or holding another row's norms.
        const std::vector<std::string> titles = {"长发重来", "東京の夜", "악단광칠", "Sigur Rós", "Plain Title"};
        const std::vector<std::string> readings = {{}, "トウキョウノヨル", {}, "Sigur Ros", {}};
        const std::size_t count = 5000;
        std::vector<SearchRecord> raw;
        raw.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            SearchRecord r;
            r.title = titles[i % titles.size()] + ' ' + std::to_string(i);
            r.titleSort = readings[i % readings.size()];
            r.artistName = r.albumArtistName = titles[(i / 7) % titles.size()];
            r.artistSort = readings[(i / 7) % readings.size()];
            r.albumTitle = titles[(i / 3) % titles.size()];
            r.filename = r.title + ".flac";
            r.path = "/music/" + r.artistName + '/' + r.filename;
            raw.push_back(r);
        }

        std::vector<SearchRecord> serial = raw;
        StringInternPool serialPool;
        for (SearchRecord &r : serial) foldRecordNorms(r, &serialPool);
        std::vector<SearchRecord> batch = raw;
        StringInternPool batchPool;
        foldRecordBatch(batch, &batchPool);

        QCOMPARE(batch.size(), serial.size());
        for (std::size_t i = 0; i < count; ++i) {
            const SearchRecord &b = batch[i];
            const SearchRecord &s = serial[i];
            const auto row = QByteArray::number(static_cast<qulonglong>(i));
            QVERIFY2(b.normTitle == s.normTitle && b.normArtist == s.normArtist
                         && b.normAlbumArtist == s.normAlbumArtist && b.normAlbum == s.normAlbum
                         && b.normFilename == s.normFilename && b.normPath == s.normPath,
                     row.constData());
            QVERIFY2(b.titleSort.empty() && b.artistSort.empty(), row.constData());
        }
        QCOMPARE(batch[0].normArtist, batch[5 * 7].normArtist);
        QCOMPARE(batch[0].normArtist, batch[0].normAlbumArtist);
        QCOMPARE(batchPool.size(), serialPool.size());
    }

    void batchFoldDegradesWhenThreadCreationFails()
    {
#ifndef __linux__
        QSKIP("pthread_create fault injection requires Linux ELF interposition");
#else
        const std::vector<std::string> titles = {"音樂觀", "뚫는", "東京の夜", "Rock Roll"};
        constexpr std::size_t count = 1600;
        std::vector<SearchRecord> raw;
        raw.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            SearchRecord r;
            r.title = titles[i % titles.size()] + ' ' + std::to_string(i);
            r.artistName = r.albumArtistName = titles[(i / 5) % titles.size()];
            r.albumTitle = titles[(i / 3) % titles.size()];
            r.filename = std::to_string(i) + ".flac";
            r.path = "/music/" + r.artistName + '/' + r.filename;
            raw.push_back(r);
        }

        std::vector<SearchRecord> serial = raw;
        StringInternPool serialPool;
        for (SearchRecord &r : serial) foldRecordNorms(r, &serialPool);

        for (const int failFrom : {1, 2}) {
            std::vector<SearchRecord> batch = raw;
            StringInternPool batchPool;
            g_pthreadAttempts.store(0, std::memory_order_relaxed);
            g_pthreadFailFrom.store(failFrom, std::memory_order_relaxed);
            g_injectThread = pthread_self();
            g_injectPthreadCreate.store(true, std::memory_order_release);
            const auto restore = qScopeGuard([] {
                g_injectPthreadCreate.store(false, std::memory_order_release);
                g_pthreadFailFrom.store(0, std::memory_order_relaxed);
            });

            foldRecordBatch(batch, &batchPool);

            const int attempts = g_pthreadAttempts.load(std::memory_order_relaxed);
            if (QThread::idealThreadCount() >= 4) QVERIFY2(attempts >= failFrom, qPrintable(QString::number(attempts)));
            QCOMPARE(batch.size(), serial.size());
            for (std::size_t i = 0; i < count; ++i) {
                QCOMPARE(batch[i].normTitle, serial[i].normTitle);
                QCOMPARE(batch[i].normArtist, serial[i].normArtist);
                QCOMPARE(batch[i].normAlbum, serial[i].normAlbum);
                QCOMPARE(batch[i].normPath, serial[i].normPath);
            }
            QCOMPARE(batchPool.size(), serialPool.size());
        }

        // Parallel SearchIndex::match also degrades cleanly under thread creation failure.
        std::vector<SearchRecord> many;
        many.reserve(10000);
        for (int i = 0; i < 10000; ++i) {
            many.push_back(makeRecord(i % 100 == 0 ? QStringLiteral("Needle Track") : QStringLiteral("Filler"),
                                      QStringLiteral("Artist"), QStringLiteral("Album"),
                                      QStringLiteral("/music/%1.flac").arg(i)));
        }
        SearchIndex index;
        index.build(many);
        g_pthreadAttempts.store(0, std::memory_order_relaxed);
        g_pthreadFailFrom.store(2, std::memory_order_relaxed);
        g_injectThread = pthread_self();
        g_injectPthreadCreate.store(true, std::memory_order_release);
        const auto restoreMatch = qScopeGuard([] {
            g_injectPthreadCreate.store(false, std::memory_order_release);
            g_pthreadFailFrom.store(0, std::memory_order_relaxed);
        });
        int total = -1;
        const auto matched = index.match(SearchQuery::parse("needle"), false, {}, &total);
        QCOMPARE(total, 100);
        QCOMPARE(matched.size(), std::size_t{100});
#endif
    }

    void koreanRieulHieutLateralizationRecall()
    {
        SearchRecord ttulleun = makeRecord(QString::fromUtf8("뚫는"), QStringLiteral("Artist"), QStringLiteral("Album"));
        SearchRecord ttulle = makeRecord(QString::fromUtf8("뚫네"), QStringLiteral("Artist"), QStringLiteral("Album"));
        foldRecordNorms(ttulleun);
        foldRecordNorms(ttulle);

        SearchIndex idx;
        idx.build({ttulleun, ttulle});
        for (const bool fuzzy : {false, true}) {
            for (const std::string &query : {"ttulleun", "ttulneun", "뚫는"}) {
                const auto results = idx.match(SearchQuery::parse(query), fuzzy);
                QCOMPARE(results.size(), std::size_t{1});
                QCOMPARE(results.front().rec.title, std::string("뚫는"));
            }
            for (const std::string &query : {"ttulle", "ttulne", "뚫네"}) {
                const auto results = idx.match(SearchQuery::parse(query), fuzzy);
                QVERIFY2(std::any_of(results.cbegin(), results.cend(), [](const ScoredResult &r) {
                    return r.rec.title == "뚫네";
                }), query.c_str());
            }
        }
    }

    void tiedChineseSegmentationRecall()
    {
        for (const QString &title : {QString::fromUtf8("音樂觀"), QString::fromUtf8("音乐观")}) {
            SearchRecord record = makeRecord(title, QStringLiteral("Artist"), QStringLiteral("Album"));
            foldRecordNorms(record);
            SearchIndex idx;
            idx.build({record});
            for (const bool fuzzy : {false, true}) {
                for (const std::string &query : {"yinyueguan", "yinleguan", "音樂觀", "音乐观"}) {
                    const auto results = idx.match(SearchQuery::parse(query), fuzzy);
                    QCOMPARE(results.size(), std::size_t{1});
                    QCOMPARE(results.front().rec.title, title.toStdString());
                }
            }
            QCOMPARE(highlightPositions(title.toStdString(), SearchQuery::parse("yinyueguan"),
                                        HighlightField::Title, false),
                     (std::vector<int>{0, 1, 2}));
        }
    }

    void escapedSpaceWholeWordPhraseMatching()
    {
        const std::vector<SearchRecord> records = {
            makeRecord(QStringLiteral("Rock Roll"), QStringLiteral("A"), QStringLiteral("X")),
            makeRecord(QStringLiteral("Hard Rock Roll"), QStringLiteral("B"), QStringLiteral("Y")),
            makeRecord(QStringLiteral("Rock Roller"), QStringLiteral("C"), QStringLiteral("Z")),
            makeRecord(QStringLiteral("rock\\ roll"), QStringLiteral("D"), QStringLiteral("W")),
        };
        SearchIndex idx;
        idx.build(records);
        const SearchQuery query = SearchQuery::parse("'rock\\ roll'");
        for (const bool fuzzy : {false, true}) {
            int total = -1;
            const auto results = idx.match(query, fuzzy, {}, &total);
            QCOMPARE(total, 2);
            QCOMPARE(results.size(), std::size_t{2});
            QSet<int> indices;
            for (const ScoredResult &r : results) {
                indices.insert(r.index);
                QCOMPARE(r.score, matchSearchRecord(records[static_cast<std::size_t>(r.index)], query, fuzzy));
            }
            QCOMPARE(indices, (QSet<int>{0, 1}));
            QCOMPARE(matchSearchRecord(records[2], query, fuzzy), INT_MIN);
            QCOMPARE(matchSearchRecord(records[3], query, fuzzy), INT_MIN);
        }
        QCOMPARE(highlightPositions("Hard Rock Roll", query, HighlightField::Title, false),
                 (std::vector<int>{5, 6, 7, 8, 9, 10, 11, 12, 13}));
    }

    void totalMatchesReported()
    {
        SearchIndex idx;
        idx.build({
            makeRecord(QStringLiteral("Blue One"),   QStringLiteral("A"), QStringLiteral("X")),
            makeRecord(QStringLiteral("Blue Two"),   QStringLiteral("A"), QStringLiteral("X")),
            makeRecord(QStringLiteral("Green Three"),QStringLiteral("A"), QStringLiteral("X")),
        });
        int total = -1;
        const auto results = idx.match(SearchQuery::parse("blue"), false, {}, &total);
        QCOMPARE(results.size(), std::size_t{2});
        QCOMPARE(total, 2);
    }
};

QTEST_MAIN(TestSearchIndex)
#include "test_search_index.moc"
