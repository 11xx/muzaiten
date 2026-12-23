#include "search/SearchIndex.h"
#include "search/SearchMatcher.h"
#include "search/SearchRecord.h"

#include <QTest>
#include <algorithm>
#include <climits>
#include <random>

using namespace Search;

class SearchMatcherBoundsTest : public QObject {
    Q_OBJECT
private slots:
    void masksAndIndex();
    void rankedPruning();
};

void SearchMatcherBoundsTest::masksAndIndex()
{
    std::vector<SearchRecord> records;
    const std::vector<std::string> artists = {"amber river", "Борис Гребенщиков",
                                              "Їжак Єнот", "東京 雨",
                                              "alpha.beta", "résumé echo"};
    const std::vector<std::string> titles = {"ab", "blue moon",
                                             "a/b + c", "Москва night",
                                             "星の歌", "green 42"};
    for (int i = 0; i < 2600; ++i) {
        SearchRecord rec;
        rec.title = titles[static_cast<std::size_t>(i) % titles.size()] + " " + std::to_string(i);
        rec.artistName = artists[static_cast<std::size_t>(i / 3) % artists.size()];
        rec.albumArtistName = artists[static_cast<std::size_t>(i / 5) % artists.size()];
        rec.albumTitle = titles[static_cast<std::size_t>(i / 7) % titles.size()];
        rec.filename = std::to_string(i) + "-ab.flac";
        rec.path = "/music/" + rec.artistName + "/" + rec.filename;
        if (i % 11 == 0) rec.titleSort = "other reading";
        if (i % 13 == 0) rec.artistSort = "ukrainian reading";
        foldRecordNorms(rec);
        records.push_back(std::move(rec));
    }
    // A match across separate readings must not pass fuzzy membership.
    SearchRecord split;
    split.title = "a";
    split.titleSort = "b";
    foldRecordNorms(split);
    records.push_back(split);

    QStringList queries = {QStringLiteral("ab"), QStringLiteral("^ab"), QStringLiteral("'ab"),
                           QStringLiteral("!ab"), QStringLiteral("ab$"), QStringLiteral("a"),
                           QStringLiteral("4"), QStringLiteral("title:ab"), QStringLiteral("artist:ї"),
                           QStringLiteral("album:blue"), QStringLiteral("path:music"),
                           QStringLiteral("file:ab"), QStringLiteral("albumartist:river"),
                           QStringLiteral("ab river"), QStringLiteral("a !river"),
                           QStringLiteral("title:ab$"), QStringLiteral("title:ab artist:river"),
                           QStringLiteral("'ab'"), QStringLiteral("'blue'"), QStringLiteral("!'ab'"),
                           QStringLiteral("^'blue'"), QStringLiteral("'moon'$"), QStringLiteral("'music'"),
                           QStringLiteral("'a'"), QStringLiteral("ab | river"), QStringLiteral("!ab | moon"),
                           QStringLiteral("title:ab | artist:river"), QStringLiteral("'4' | ab$"),
                           QStringLiteral("blue | 'night' !river")};
    std::mt19937 rng(20260927);
    for (int i = 0; i < 140; ++i) {
        const auto &rec = records[static_cast<std::size_t>(rng() % records.size())];
        const QStringList fields = {QString::fromStdString(rec.normTitle), QString::fromStdString(rec.normArtist),
                                    QString::fromStdString(rec.normAlbum), QString::fromStdString(rec.normPath)};
        const QString field = fields[static_cast<int>(rng() % fields.size())].split(QChar(Fold::kSegmentSeparator)).first();
        if (field.isEmpty()) continue;
        const int start = static_cast<int>(rng() % field.size());
        QString part = field.mid(start, 1 + static_cast<int>(rng() % 5)).trimmed();
        if (part.isEmpty()) continue;
        queries.append(part);
        if (part.size() > 2) { part.remove(1, 1); queries.append(part); }
    }
    SearchIndex built, appended, rebuilt;
    built.build(records);
    for (std::size_t i = 0; i < records.size(); i += 73) {
        const std::size_t end = std::min(records.size(), i + 73);
        appended.append(std::vector<SearchRecord>(records.begin() + static_cast<std::ptrdiff_t>(i),
                                                  records.begin() + static_cast<std::ptrdiff_t>(end)));
    }
    rebuilt.build(std::vector<SearchRecord>(records.begin(), records.begin() + 2));
    rebuilt.clear();
    rebuilt.build(records);
    for (const QString &text : queries) {
        const SearchQuery query = SearchQuery::parse(text.toStdString());
        const auto termMasks = termCharacterMasks(query);
        for (bool fuzzy : {false, true}) {
            for (const SearchRecord &rec : records) {
                const auto masks = recordNormMasks(rec);
                bool exact = false;
                const int bound = matchSearchRecordBound(rec, masks, query, termMasks, fuzzy, &exact);
                const int truth = matchSearchRecord(rec, query, fuzzy);
                QCOMPARE(bound == INT_MIN, truth == INT_MIN);
                if (truth != INT_MIN) {
                    QVERIFY2(bound >= truth, qPrintable(text));
                    if (exact) QCOMPARE(bound, truth);
                }
                QCOMPARE(scoreSearchRecord(rec, masks, query, termMasks, fuzzy), truth);
            }
            int builtCount = 0, appendCount = 0, rebuildCount = 0;
            const auto a = built.match(query, fuzzy, {}, &builtCount);
            const auto b = appended.match(query, fuzzy, {}, &appendCount);
            const auto c = rebuilt.match(query, fuzzy, {}, &rebuildCount);
            QCOMPARE(appendCount, builtCount);
            QCOMPARE(rebuildCount, builtCount);
            QCOMPARE(b.size(), a.size());
            QCOMPARE(c.size(), a.size());
            for (std::size_t i = 0; i < a.size(); ++i) {
                QCOMPARE(b[i].index, a[i].index);
                QCOMPARE(c[i].index, a[i].index);
                QCOMPARE(b[i].score, a[i].score);
                QCOMPARE(c[i].score, a[i].score);
            }
        }
    }
    SearchRecord longRecord;
    longRecord.title = std::string(1'048'577, 'a');
    foldRecordNorms(longRecord);
    const SearchQuery longQuery = SearchQuery::parse(longRecord.title);
    const auto longMasks = recordNormMasks(longRecord);
    const auto longTermMasks = termCharacterMasks(longQuery);
    bool longExact = false;
    const int longBound = matchSearchRecordBound(longRecord, longMasks, longQuery,
                                                  longTermMasks, true, &longExact);
    const int longScore = matchSearchRecord(longRecord, longQuery, true);
    QVERIFY(longScore != INT_MIN);
    QVERIFY(longBound >= longScore);
    QCOMPARE(scoreSearchRecord(longRecord, longMasks, longQuery, longTermMasks, true), longScore);
    QVERIFY(normCharacterMask(split.normTitle) & (std::uint64_t{1} << 63));
}

void SearchMatcherBoundsTest::rankedPruning()
{
    std::vector<SearchRecord> records;
    records.reserve(42000);
    for (int i = 0; i < 42000; ++i) {
        SearchRecord rec;
        rec.title = i % 7 == 0 ? "silver comet live" : "silver comet";
        rec.artistName = i % 5 == 0 ? "quiet harbor" : "quiet river";
        rec.albumTitle = "collection";
        rec.filename = std::to_string(i) + ".flac";
        rec.path = i % 11 == 0 ? "/excluded/" + rec.filename
                               : "/music/" + rec.filename;
        foldRecordNorms(rec);
        records.push_back(std::move(rec));
    }
    SearchIndex index;
    index.build(records);
    const ExclusionSet excluded = compileExcludes({{"*/excluded/*", ExcludeScope::Path}});
    const std::vector<std::string> queries = {"silver", "sver", "title:silver", "!absent", "nothingmatches"};
    for (const std::string &text : queries) {
        const SearchQuery query = SearchQuery::parse(text);
        for (bool fuzzy : {false, true}) {
            for (bool useExclusion : {false, true}) {
                const ExclusionSet &excludes = useExclusion ? excluded : ExclusionSet{};
                struct Expected { int index; int score; };
                std::vector<Expected> expected;
                for (std::size_t i = 0; i < records.size(); ++i) {
                    bool skip = false;
                    for (const ExcludeMatcher &ex : excludes) {
                        if (ex.matches(records[i])) { skip = true; break; }
                    }
                    if (skip) continue;
                    const int score = matchSearchRecord(records[i], query, fuzzy);
                    if (score != INT_MIN) expected.push_back({static_cast<int>(i), score});
                }
                std::sort(expected.begin(), expected.end(), [](const Expected &a, const Expected &b) {
                    return a.score != b.score ? a.score > b.score : a.index < b.index;
                });
                int total = -1;
                const auto actual = index.match(query, fuzzy, excludes, &total);
                QCOMPARE(total, static_cast<int>(expected.size()));
                const int retained = std::min(static_cast<int>(expected.size()), kMaxResults);
                QCOMPARE(static_cast<int>(actual.size()), retained);
                for (int i = 0; i < retained; ++i) {
                    QCOMPARE(actual[static_cast<std::size_t>(i)].index, expected[static_cast<std::size_t>(i)].index);
                    QCOMPARE(actual[static_cast<std::size_t>(i)].score, expected[static_cast<std::size_t>(i)].score);
                }
            }
        }
    }
}

QTEST_GUILESS_MAIN(SearchMatcherBoundsTest)
#include "test_search_matcher_bounds.moc"
