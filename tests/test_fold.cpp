#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/Utf8.h"
#include "search/fold/Fold.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace Search;
namespace native = muzaiten::native;

namespace {

int utf8CodePoints(std::string_view s)
{
    int count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++count;
    }
    return count;
}

std::string fromUcs4(std::u32string_view s)
{
    std::string out;
    for (char32_t cp : s) {
        native::appendUtf8(out, cp);
    }
    return out;
}

std::string fromCodePoint(char32_t cp)
{
    std::string out;
    native::appendUtf8(out, cp);
    return out;
}

std::string repeatStr(std::string_view s, std::size_t count)
{
    std::string out;
    out.reserve(s.size() * count);
    for (std::size_t i = 0; i < count; ++i) {
        out.append(s);
    }
    return out;
}

std::vector<std::string> splitStr(std::string_view s, char delim)
{
    std::vector<std::string> out;
    for (std::string_view part : native::split(s, delim, true)) {
        out.emplace_back(part);
    }
    return out;
}

std::vector<std::string> segments(std::string_view src)
{
    std::vector<std::string> texts;
    for (const Fold::FoldResult &f : Fold::foldAll(src)) {
        texts.push_back(f.text);
    }
    return texts;
}

bool containsStr(const std::vector<std::string> &vec, std::string_view value)
{
    return std::find(vec.begin(), vec.end(), value) != vec.end();
}

} // namespace

class TestFold final {
public:
    NT_SUITE(TestFold)
        NT_DATA_CASE(goldenCorpus)
        NT_CASE(polyphoneProducts)
        NT_CASE(cappedRunsKeepTheirOwnProducts)
        NT_CASE(cappedStringsKeepEveryUniformReading)
        NT_CASE(mixedHanAndJapaneseReadingsKeepEstablishedFolds)
        NT_CASE(chinesePhrasesIncludeOrdinaryReadings)
        NT_CASE(tiedChineseSegmentationsKeepDistinctAlternates)
        NT_CASE(koreanRieulHieutLateralization)
        NT_CASE(asciiPassthroughAndLowercase)
        NT_CASE(latinDiacritics)
        NT_CASE(turkish)
        NT_CASE(greek)
        NT_CASE(cyrillic)
        NT_DATA_CASE(conventionalKoreanNames)
        NT_CASE(addedReadingsPreserveEstablishedMixedScriptFolds)
        NT_CASE(kanaRomaji)
        NT_CASE(kanjiReadingsAreAlternates)
        NT_CASE(traditionalAndSimplifiedFoldTogetherBeyondTheBmp)
        NT_CASE(hanSimplificationChainsAreTerminalAndIdempotent)
        NT_CASE(controlAndFormatCharactersAreDropped)
        NT_CASE(idempotentOnFoldedText)
        NT_CASE(scriptsChooseTheirReadingsIndependently)
        NT_CASE(secondHanReadingPreservesMixedScriptCombinations)
        NT_CASE(segmentsJoinDistinctFolds)
        NT_CASE(sourceIndexMapping)
        NT_CASE(sourceIndexMappingForCompatibilityForms)
        NT_CASE(decomposedInputFoldsLikeComposed)
        NT_CASE(canonicalOrderAndExcludedCompositionsFoldAlike)
        NT_CASE(normalizedCharactersKeepTheirOwnSourceIndex)
        NT_CASE(iterationMarksUseTheirSourcePosition)
        NT_CASE(alternateIndexMapsSpreadReadingsOverTheirWord)
        NT_CASE(foldTextMatchesFoldText)
        NT_CASE(everySegmentIndexMapMatchesItsText)
        NT_CASE(randomNormalizationSequencesFoldLikeTheirNormalForms)
        NT_CASE(randomTextKeepsTheInvariants)
        NT_CASE(cacheSignatureIsStable)
        NT_CASE(tiedHanSegmentationPreservesUniformReadingsUpToGlobalBudget)
    NT_END_SUITE()

    void goldenCorpus_data()
    {
        const auto contents = nt::readFile(FOLD_CASES_PATH);
        NT_VERIFY2(contents.has_value(), "failed to read fold_cases.tsv");
        for (std::string_view line : native::split(*contents, '\n', true)) {
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            const std::string trimmed = native::trimUnicode(line);
            if (trimmed.empty() || trimmed.front() == '#') continue;

            std::vector<std::string> fields = splitStr(line, '\t');
            NT_VERIFY2(fields.size() >= 2, "corpus row has no tab: " + std::string(line));
            std::string input = std::move(fields.front());
            fields.erase(fields.begin());
            nt::addRow(input, input, std::move(fields));
        }
    }

    // One expected field checks the primary fold; more check every fold, in order.
    void goldenCorpus()
    {
        const auto &[input, expected] = nt::fetch<std::string, std::vector<std::string>>();
        NT_COMPARE(Fold::foldText(input), expected.front());
        if (expected.size() > 1) NT_COMPARE(segments(input), expected);
    }

    void polyphoneProducts()
    {
        const std::string three = "都都都";
        NT_COMPARE(Fold::census(three).product, std::uint64_t{8});
        NT_COMPARE(Fold::census(three).variants, 8);
        NT_COMPARE(segments(three).size(), std::size_t{9});

        const std::string eight = "都都都都都都都都";
        const auto many = segments(eight);
        NT_COMPARE(Fold::census(eight).variants, 64);
        NT_VERIFY(Fold::census(eight).capped);
        NT_COMPARE(many.size(), std::size_t{65});
        NT_COMPARE(many[1], std::string("doudoudoudoudoudoudoudou"));
        NT_COMPARE(many[2], std::string("dudududududududu"));
        for (int at = 0; at < 8; ++at) {
            std::string single;
            for (int j = 0; j < 8; ++j) single += (j == at) ? "du" : "dou";
            NT_VERIFY(containsStr(many, single));
        }

        const std::string threeReadings = "軋";
        NT_COMPARE(Fold::census(threeReadings).variants, 3);
        NT_COMPARE(segments(threeReadings),
                   (std::vector<std::string>{"轧", "ya", "zha", "ga"}));
    }

    void cappedRunsKeepTheirOwnProducts()
    {
        const std::string input = "都都都 都都 都都";
        const auto count = Fold::census(input);
        NT_COMPARE(count.product, std::uint64_t{128});
        NT_COMPARE(count.variants, 8);
        NT_VERIFY(count.capped);
        const auto folds = segments(input);
        NT_COMPARE(folds.size(), std::size_t{9});
        const auto first = splitStr(folds[1], ' ');
        NT_COMPARE(first, (std::vector<std::string>{"doudoudou", "doudou", "doudou"}));
        for (std::size_t run = 0; run < 3; ++run) {
            std::unordered_set<std::string> readings;
            for (std::size_t k = 1; k < folds.size(); ++k) {
                readings.insert(splitStr(folds[k], ' ')[run]);
            }
            NT_COMPARE(readings.size(), run == 0 ? std::size_t{8} : std::size_t{4});
        }
    }

    void cappedStringsKeepEveryUniformReading()
    {
        const std::string four = "轧轧轧轧";
        const auto count = Fold::census(four);
        NT_COMPARE(count.product, std::uint64_t{81});
        NT_COMPARE(count.variants, 64);
        NT_VERIFY(count.capped);
        const std::vector<std::string> readings{"ya", "zha", "ga"};
        const auto folds = segments(four);
        NT_COMPARE((std::vector<std::string>(folds.begin() + 1, folds.begin() + 4)),
                   (std::vector<std::string>{"yayayaya", "zhazhazhazha", "gagagaga"}));
        for (int at = 0; at < 4; ++at) {
            for (std::size_t rIdx = 1; rIdx < readings.size(); ++rIdx) {
                const std::string &changed = readings[rIdx];
                std::string single;
                for (int j = 0; j < 4; ++j) single += (j == at) ? changed : readings.front();
                NT_VERIFY2(containsStr(folds, single), single);
            }
        }

        NT_VERIFY(containsStr(segments(repeatStr("轧", 10)), repeatStr("ga", 10)));
        // A position with fewer readings keeps its first in the wider uniform choices.
        NT_VERIFY(containsStr(segments("轧轧轧轧都"), "gagagagadou"));
    }

    void mixedHanAndJapaneseReadingsKeepEstablishedFolds()
    {
        const auto folds = segments("稲垣貴繁/誰その夢");
        const std::vector<std::string> established{
            "稻垣贵繁/谁sono梦",
            "稻垣贵繁/谁sonoyume",
            "daoyuanguifan/sheisonomeng",
            "daoyuanguipo/shuisonomeng",
        };
        for (const std::string &reading : established) NT_VERIFY(containsStr(folds, reading));
        NT_VERIFY(containsStr(folds, "daoyuanguifan/shuisonomeng"));
    }

    void chinesePhrasesIncludeOrdinaryReadings()
    {
        const std::pair<const char *, const char *> cases[] = {
            {"著急", "zhaoji"}, {"大排长龙", "dapaichanglong"},
            {"单亲家庭", "danqinjiating"}, {"我的哥哥", "wodegege"},
            {"没收到", "meishoudao"}, {"勇敢地面对", "yonggandemiandui"},
            {"牛奶和面包", "niunaihemianbao"}, {"心中都是你", "xinzhongdoushini"},
            {"出了事", "chuleshi"}, {"说明了", "shuomingle"},
            {"崭露头角", "zhanlutoujiao"}, {"长相厮守", "changxiangsishou"},
            {"情非得已", "qingfeideyi"}, {"叽叽喳喳", "jijizhazha"},
            {"牵着手", "qianzheshou"}, {"我们都会好的", "womendouhuihaode"},
            {"槟榔", "binglang"}, {"活著", "huozhe"},
            {"穿著打扮", "chuanzhuodaban"}, {"沉著", "chenzhuo"}, {"著實", "zhuoshi"},
            {"提高著", "tigaozhe"}, {"紧紧粘着你", "jinjinzhanzheni"}, {"你还愿意", "nihaiyuanyi"},
            {"节目的", "jiemude"}, {"戴着墨镜", "daizhemojing"}, {"带着力量", "daizheliliang"},
            {"黏着你", "nianzheni"}, {"阴沉着脸", "yinchenzhelian"}, {"依附着", "yifuzhe"},
            {"沉着冷静", "chenzhuolengjing"},
        };
        for (const auto &[input, reading] : cases) {
            NT_VERIFY2(containsStr(segments(input), reading), input);
        }
    }

    void tiedChineseSegmentationsKeepDistinctAlternates()
    {
        for (const std::string &title : {std::string("音樂觀"), std::string("音乐观")}) {
            NT_COMPARE(Fold::foldText(title), std::string("音乐观"));
            NT_COMPARE(segments(title), (std::vector<std::string>{
                "音乐观", "yinleguan", "yinyueguan"}));

            const std::vector<Fold::FoldResult> all = Fold::foldAll(title);
            const auto alt = std::find_if(all.cbegin(), all.cend(), [](const Fold::FoldResult &f) {
                return f.text == "yinyueguan";
            });
            NT_VERIFY(alt != all.cend());
            NT_COMPARE(alt->srcIndex, (std::vector<int>{0, 0, 0, 1, 1, 1, 2, 2, 2, 2}));
        }

        // Tied paths that emit the same reading set do not duplicate entries.
        NT_COMPARE(segments("没入选"),
                   (std::vector<std::string>{"没入选", "meiruxuan", "moruxuan"}));

        // Repeated tied spans stay bounded by the 64-variant pinyin cap.
        const std::string repeated = repeatStr("音樂觀", 8);
        const auto repeatedCensus = Fold::census(repeated);
        NT_COMPARE(repeatedCensus.variants, 64);
        NT_VERIFY(repeatedCensus.capped);
        const auto repeatedFolds = segments(repeated);
        NT_VERIFY(repeatedFolds.size() <= 65);
        NT_VERIFY(containsStr(repeatedFolds, repeatStr("yinleguan", 8)));
        NT_VERIFY(containsStr(repeatedFolds, repeatStr("yinyueguan", 8)));

        // A tied span beside capped multi-run polyphones keeps both the
        // established capped pairings and the tied-forward alternate reading.
        const std::string withPolyphones = "音樂觀都都 都都 都都 都都";
        const auto polyFolds = segments(withPolyphones);
        NT_VERIFY(polyFolds.size() <= 65);
        NT_VERIFY(containsStr(polyFolds, "yinleguandoudou doudou doudou doudou"));
        NT_VERIFY(containsStr(polyFolds, "yinyueguandoudou doudou doudou doudou"));
    }

    void koreanRieulHieutLateralization()
    {
        NT_COMPARE(Fold::foldText("뚫는"), std::string("ttulneun"));
        NT_COMPARE(segments("뚫는"),
                   (std::vector<std::string>{"ttulneun", "ttulleun", "ttullun"}));
        NT_COMPARE(Fold::foldText("뚫네"), std::string("ttulne"));
        NT_COMPARE(segments("뚫네"),
                   (std::vector<std::string>{"ttulne", "ttulle"}));

        const std::vector<Fold::FoldResult> all = Fold::foldAll("뚫는");
        const auto spoken = std::find_if(all.cbegin(), all.cend(), [](const Fold::FoldResult &f) {
            return f.text == "ttulleun";
        });
        NT_VERIFY(spoken != all.cend());
        NT_COMPARE(spoken->srcIndex, (std::vector<int>{0, 0, 0, 0, 1, 1, 1, 1}));

        // Aspiration, liaison, and plain ㅎ + ㄴ nasalization stay intact.
        NT_VERIFY(containsStr(segments("뚫고"), "ttulko"));
        NT_VERIFY(containsStr(segments("뚫어"), "ttureo"));
        NT_VERIFY(containsStr(segments("놓는"), "nonneun"));
    }

    void asciiPassthroughAndLowercase()
    {
        NT_COMPARE(Fold::foldText("Hello World"), std::string("hello world"));
        // Spaces and punctuation are preserved (not slug-collapsed).
        NT_COMPARE(Fold::foldText("a-b_c.d"), std::string("a-b_c.d"));
        // Lowercase ASCII comes back unchanged.
        const std::string plain = "already folded";
        NT_COMPARE(Fold::foldText(plain), plain);
    }

    void latinDiacritics()
    {
        NT_COMPARE(Fold::foldText("Crème brûlée"), std::string("creme brulee"));
        NT_COMPARE(Fold::foldText("zażółć gęślą"), std::string("zazolc gesla"));
        NT_COMPARE(Fold::foldText("Straße"), std::string("strasse"));
        NT_COMPARE(Fold::foldText("naïve"), std::string("naive"));
        NT_COMPARE(Fold::foldText("Æther œuvre"), std::string("aether oeuvre"));
        NT_COMPARE(Fold::foldText("Øresund"), std::string("oresund"));
    }

    void turkish()
    {
        NT_COMPARE(Fold::foldText("İstanbul"), std::string("istanbul"));
        NT_COMPARE(Fold::foldText("ılık"), std::string("ilik"));
        NT_COMPARE(Fold::foldText("Şişli"), std::string("sisli"));
        NT_COMPARE(Fold::foldText("Gümüş Çağ"), std::string("gumus cag"));
    }

    void greek()
    {
        NT_COMPARE(Fold::foldText("γειά σου"), std::string("geia soy"));
        NT_COMPARE(Fold::foldText("Θεός"), std::string("theos"));
    }

    void cyrillic()
    {
        NT_COMPARE(Fold::foldText("Привет мир"), std::string("privet mir"));
        NT_COMPARE(Fold::foldText("Москва"), std::string("moskva"));
        NT_COMPARE(Fold::foldText("ёжик"), std::string("ezhik"));
    }

    void conventionalKoreanNames_data()
    {
        nt::addRow("Lee Ji-eun", std::string("이지은"), std::string("leejieun"));
        nt::addRow("Jeon Jung-kook", std::string("전정국"), std::string("jeonjungkook"));
        nt::addRow("Kim Tae-hyung", std::string("김태형"), std::string("kimtaehyung"));
        nt::addRow("Min Yoon-gi", std::string("민윤기"), std::string("minyoongi"));
        nt::addRow("Jung Ho-seok", std::string("정호석"), std::string("junghoseok"));
        nt::addRow("Park Jae-beom", std::string("박재범"), std::string("parkjaebum"));
        nt::addRow("Namgung Min", std::string("남궁민"), std::string("namgoongmin"));
        nt::addRow("Um Jung-hwa", std::string("엄정화"), std::string("umjunghwa"));
        nt::addRow("Hwangbo Min", std::string("황보민"), std::string("hwangbomin"));
        nt::addRow("Jegal Min", std::string("제갈민"), std::string("jegalmin"));
        nt::addRow("Sunwoo Min", std::string("선우민"), std::string("sunwoomin"));
        nt::addRow("Dokgo Min", std::string("독고민"), std::string("dokgomin"));
        nt::addRow("Kye Young", std::string("계영"), std::string("kyeyoung"));
    }

    void conventionalKoreanNames()
    {
        const auto &[input, expected] = nt::fetch<std::string, std::string>();
        NT_VERIFY2(containsStr(segments(input), expected), expected);
    }

    void addedReadingsPreserveEstablishedMixedScriptFolds()
    {
        const std::vector<std::string> korean{"sinra", "silla"};
        const std::vector<std::string> latin{"muller", "mueller", "miller"};
        const std::vector<std::string> greek{"e", "i"};
        std::vector<std::string> established;
        for (const std::string &ko : korean) {
            for (const std::string &la : latin) {
                for (const std::string &gr : greek) established.push_back(ko + la + gr);
            }
        }

        const std::string mixed = "신라Müllerη";
        const std::string mixedWithHan = mixed + "长";
        const auto withoutHanFolds = segments(mixed);
        const auto withHanFolds = segments(mixedWithHan);
        for (const std::string &expected : established) {
            NT_VERIFY2(containsStr(withoutHanFolds, expected), expected);
            NT_VERIFY2(containsStr(withHanFolds, expected + "zhang"), expected + "zhang");
        }
        NT_VERIFY(containsStr(withoutHanFolds, "shinramuellere"));
    }

    void kanaRomaji()
    {
        NT_COMPARE(Fold::foldText("さんしん"), std::string("sanshin"));
        NT_COMPARE(Fold::foldText("サンシン"), std::string("sanshin")); // katakana
        NT_COMPARE(Fold::foldText("さんしんのはな"), std::string("sanshinnohana"));
        NT_COMPARE(Fold::foldText("がっこう"), std::string("gakkou")); // sokuon
        NT_COMPARE(Fold::foldText("ラーメン"), std::string("ramen"));  // long mark dropped
        // Yōon and small-vowel morae read as one in the wapuro alternate; the
        // primary fold reads each kana on its own.
        NT_COMPARE(Fold::foldText("とうきょう"), std::string("toukiyou"));
        NT_VERIFY(containsStr(segments("とうきょう"), "toukyou"));
        NT_VERIFY(containsStr(segments("まっちゃ"), "matcha")); // sokuon + ち
    }

    void kanjiReadingsAreAlternates()
    {
        // Ideographs keep their surface in the primary fold, so typing them
        // matches, including one character of a dictionary word.
        NT_COMPARE(Fold::foldText("東京"), std::string("东京"));
        NT_VERIFY(Fold::foldText("東京").find(Fold::foldText("東")) != std::string::npos);
        // Word readings beat single-kanji ones (東京 not 東+京), in wapuro,
        // Hepburn and pinyin.
        NT_COMPARE(segments("東京"),
                   (std::vector<std::string>{"东京", "toukyou", "tokyo", "dongjing"}));
        // The headline goal, end to end: 三線(word) + の(kana) + 花(single kanji).
        NT_VERIFY(containsStr(segments("三線の花"), "sanshinnohana"));
        // A kanji with no dictionary entry keeps its surface in the Japanese readings.
        NT_VERIFY(containsStr(segments("阿"), "阿"));
    }

    void traditionalAndSimplifiedFoldTogetherBeyondTheBmp()
    {
        // Traditional forms outside the BMP fold onto their simplified form
        // like BMP ones do (𡑍 onto 𫭼, 𨧀 onto 𬭊), and a BMP traditional form
        // can fold onto an astral simplified one (訏 onto 𬣙).
        for (const auto &[traditional, simplified] :
             {std::pair(U"\U0002144D", U"\U0002BB7C"), std::pair(U"\U000289C0", U"\U0002CB4A"),
              std::pair(U"\u8A0F", U"\U0002C8D9")}) {
            const std::string t = fromUcs4(traditional);
            const std::string s = fromUcs4(simplified);
            NT_COMPARE(Fold::foldText(t), Fold::foldText(s));
            NT_COMPARE(Fold::foldText(t), s);
        }
    }

    void hanSimplificationChainsAreTerminalAndIdempotent()
    {
        for (const auto &[spellings, terminal] :
             {std::pair(std::vector<std::string>{"鉅", "钜", "巨"}, std::string("巨")),
              std::pair(std::vector<std::string>{"鯰", "鲶", "鲇"}, std::string("鲇")),
              std::pair(std::vector<std::string>{"欓", "𣗋", "檔", "档"}, std::string("档"))}) {
            for (const std::string &spelling : spellings) NT_COMPARE(Fold::foldText(spelling), terminal);
        }

        // A variant folds with the character it is a variant of (辧 of 辨, not 辦).
        NT_COMPARE(Fold::foldText("辧別"), Fold::foldText("辨別"));

        const std::filesystem::path root = FOLD_HAN_DATA_PATH;
        std::unordered_set<std::string> mapped;
        const auto appendCodePoints = [&mapped](std::string_view text) {
            std::size_t off = 0;
            while (off < text.size()) {
                char32_t cp = 0;
                const std::size_t n = native::decodeUtf8(text, off, cp);
                if (n == 0) break;
                off += n;
                mapped.insert(fromCodePoint(cp));
            }
        };
        const auto appendSources = [&](const std::filesystem::path &path, bool authored) {
            const auto contents = nt::readFile(path);
            NT_VERIFY2(contents.has_value(), "failed to read " + path.string());
            for (std::string_view line : native::split(*contents, '\n', true)) {
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                if (line.empty() || line.front() == '#') continue;
                const auto columns = native::split(line, '\t', true);
                if (authored) {
                    if (columns.size() == 3
                        && ((columns[1] != "-" && !columns[1].empty()) || !columns[2].empty())) {
                        appendCodePoints(columns[0]);
                    }
                } else if (columns.size() == 2) {
                    appendCodePoints(columns[1]);
                }
            }
        };

        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator(root / "tables" / "han", ec)) {
            if (entry.path().extension() == ".tsv") {
                appendSources(entry.path(), true);
            }
        }
        NT_VERIFY(!ec);
        appendSources(root / "unihan" / "han_pinyin.tsv", false);
        appendSources(root / "unihan" / "han_simplified.tsv", false);
        for (const std::string &character : mapped) {
            const std::string primary = Fold::foldText(character);
            NT_COMPARE(Fold::foldText(primary), primary);
        }
    }

    void controlAndFormatCharactersAreDropped()
    {
        const std::string src = std::string("a") + fromCodePoint(0x200E) + "b" + fromCodePoint(0x2060)
            + "c" + fromCodePoint(0x1F) + "d\te";
        const Fold::FoldResult folded = Fold::fold(src);
        NT_COMPARE(folded.text, std::string("abcd\te"));
        NT_COMPARE(folded.srcIndex, (std::vector<int>{0, 2, 4, 6, 7, 8}));
        NT_VERIFY(folded.text.find(Fold::kSegmentSeparator) == std::string::npos);
    }

    void idempotentOnFoldedText()
    {
        const std::string once = Fold::foldText("Café SHCHükÖ");
        NT_COMPARE(Fold::foldText(once), once);
    }

    void scriptsChooseTheirReadingsIndependently()
    {
        // Each script's readings combine with every reading of the others.
        const auto mixed = segments("한국어Müller");
        for (const std::string_view expected : {"hangukeomuller", "hangugeomuller",
                                                "hangukeomueller", "hangugeomiller",
                                                "hangugomueller"}) {
            NT_VERIFY2(containsStr(mixed, expected), std::string(expected));
        }
        for (const std::string_view expected : {"hankookeomuller", "hankookeomueller",
                                                "hankookeomiller"}) {
            NT_VERIFY2(containsStr(mixed, expected), std::string(expected));
        }
        // A script whose readings all agree takes no combination away.
        NT_VERIFY(containsStr(segments("한국어Müllerα"), "hangugeomillera"));
        // Kana and kanji still read as one Japanese spelling per fold.
        NT_VERIFY(containsStr(segments("東京の夜"), "tokyonoyoru"));
        NT_VERIFY(!containsStr(segments("東京の夜"), "tokyonoye"));
    }

    void secondHanReadingPreservesMixedScriptCombinations()
    {
        const auto withoutSecondReading = segments("ηMüller");
        NT_COMPARE(withoutSecondReading,
                   (std::vector<std::string>{"emuller", "emueller", "emiller",
                                             "imuller", "imueller", "imiller"}));

        const auto mixed = segments("ηMüller长");
        for (const std::string_view established :
             {"emuller长", "emueller长", "emiller长",
              "imuller长", "imueller长", "imiller长",
              "emullerchang", "emuellerchang", "emillerchang",
              "imullerchang", "imuellerchang", "imillerchang"}) {
            NT_VERIFY2(containsStr(mixed, established), std::string(established));
        }
        NT_VERIFY(containsStr(mixed, "imuellerzhang"));
    }

    void segmentsJoinDistinctFolds()
    {
        NT_COMPARE(Fold::foldSegments("Plain Text"), std::string("plain text"));
        const std::string sep(1, Fold::kSegmentSeparator);
        NT_COMPARE(Fold::foldSegments("Müller"),
                   "muller" + sep + "mueller" + sep + "miller");
        const std::vector<Fold::FoldResult> all = Fold::foldAll("Müller");
        NT_COMPARE(all.size(), std::size_t{3});
        NT_COMPARE(all.at(1).srcIndex, (std::vector<int>{0, 1, 1, 2, 3, 4, 5}));
    }

    void sourceIndexMapping()
    {
        // 1:1 - accented letter collapses to one base char at the same index.
        const Fold::FoldResult eAcute = Fold::fold("café");
        NT_COMPARE(eAcute.text, std::string("cafe"));
        NT_COMPARE(eAcute.srcIndex, (std::vector<int>{0, 1, 2, 3}));

        // Decomposed input (e + combining acute) deletes the mark; "e" maps to 0.
        const Fold::FoldResult combining = Fold::fold(std::string("e") + fromCodePoint(0x0301));
        NT_COMPARE(combining.text, std::string("e"));
        NT_COMPARE(combining.srcIndex, (std::vector<int>{0}));

        // Expansion - both output chars of ß map back to its single source index.
        const Fold::FoldResult sharp = Fold::fold("aßb");
        NT_COMPARE(sharp.text, std::string("assb"));
        NT_COMPARE(sharp.srcIndex, (std::vector<int>{0, 1, 1, 2}));

        // Kana expansion - "sa" both map back to the one さ source index.
        const Fold::FoldResult kana = Fold::fold("さん");
        NT_COMPARE(kana.text, std::string("san"));
        NT_COMPARE(kana.srcIndex, (std::vector<int>{0, 0, 1}));

        // Astral kanji passes through as one code point mapped to its own
        // code-point index.
        const std::string astral = fromUcs4(U"\U0002000B"); // 𠀋
        const Fold::FoldResult ext = Fold::fold("a" + astral + "b");
        NT_COMPARE(utf8CodePoints(ext.text), 3);
        NT_COMPARE(ext.srcIndex, (std::vector<int>{0, 1, 2}));

        // A Hangul syllable's letters all map to the syllable.
        const Fold::FoldResult hangul = Fold::fold("a악단");
        NT_COMPARE(hangul.text, std::string("aakdan"));
        NT_COMPARE(hangul.srcIndex, (std::vector<int>{0, 1, 1, 2, 2, 2}));

        bool foundName = false;
        for (const Fold::FoldResult &f : Fold::foldAll("남궁민")) {
            if (f.text != "namgoongmin") continue;
            NT_COMPARE(f.srcIndex, (std::vector<int>{0, 0, 0, 1, 1, 1, 1, 1, 2, 2, 2}));
            foundName = true;
            break;
        }
        NT_VERIFY(foundName);
    }

    void sourceIndexMappingForCompatibilityForms()
    {
        const Fold::FoldResult result = Fold::fold("AｶﾞBﾊﾟC");
        NT_COMPARE(result.text, std::string("agabpac"));
        NT_COMPARE(result.srcIndex, (std::vector<int>{0, 1, 1, 3, 4, 4, 6}));

        // A compatibility character folds through its expansion in place.
        const Fold::FoldResult square = Fold::fold("x㌔");
        NT_COMPARE(square.text, std::string("xkiro"));
        NT_COMPARE(square.srcIndex, (std::vector<int>{0, 1, 1, 1, 1}));
    }

    void decomposedInputFoldsLikeComposed()
    {
        // Every fold, not just the primary one, and the reading styles that
        // depend on which letters a string contains.
        for (const std::string &s : {std::string("Їхав Київ"), std::string("Müller"),
                                     std::string("ヷ"), std::string("Ευχαριστώ"),
                                     std::string("한국어"), std::string("বোন")}) {
            const std::string nfd = native::normalizeNfd(s);
            NT_VERIFY2(nfd != s || s == "ヷ", s);
            NT_COMPARE(segments(nfd), segments(s));
            const int nfdCps = utf8CodePoints(nfd);
            for (const Fold::FoldResult &f : Fold::foldAll(nfd)) {
                NT_COMPARE(static_cast<int>(f.srcIndex.size()), utf8CodePoints(f.text));
                for (const int i : f.srcIndex) NT_VERIFY(i >= 0 && i < nfdCps);
            }
        }
        // File names written by macOS are NFD: kana carry combining voicing
        // marks and Hangul arrives as conjoining jamo.
        const std::string deco = std::string("テ") + fromCodePoint(0x3099) + "スコ";
        NT_COMPARE(Fold::foldText(deco), std::string("desuko"));
        const std::string pa = std::string("ハ") + fromCodePoint(0x309A);
        NT_COMPARE(Fold::foldText(pa), std::string("pa"));
        const std::string han = fromUcs4(U"\u1112\u1161\u11AB\u1100\u116E\u11A8"); // 한 + 국
        NT_COMPARE(Fold::foldText(han), std::string("hanguk"));
        NT_COMPARE(Fold::fold(han).srcIndex, (std::vector<int>{0, 0, 0, 3, 3, 3}));
    }

    void canonicalOrderAndExcludedCompositionsFoldAlike()
    {
        // Tibetan vowel signs in either order, after a letter or opening the
        // text, and Greek dialytika tonos as the excluded U+0344 or as a
        // precomposed letter.
        NT_COMPARE(segments(fromUcs4(U"\u0F66\u0F72\u0F71")), segments(fromUcs4(U"\u0F66\u0F71\u0F72")));
        NT_COMPARE(segments(fromUcs4(U"\u03B1\u03B9\u0344")), segments(fromUcs4(U"\u03B1\u0390")));
        NT_COMPARE(segments(fromUcs4(U"\u0F72\u0F71")), segments(fromUcs4(U"\u0F71\u0F72")));
        // Tibetan vowels that decompose into marks (U+0F73 = U+0F71 U+0F72)
        // reorder among the marks around them, including each other.
        const char32_t markLed[] = {0x0F73, 0x0F75, 0x0F81};
        for (const std::string &before : {std::string{}, fromCodePoint(0x0F66), fromUcs4(U"\u0F66\u0F74")}) {
            for (const char32_t a : markLed) {
                for (const char32_t b : markLed) {
                    const std::string s = before + fromCodePoint(a) + fromCodePoint(b);
                    NT_COMPARE(segments(s), segments(native::normalizeNfc(s)));
                    NT_COMPARE(Fold::foldText(Fold::foldText(s)), Fold::foldText(s));
                }
            }
        }
        // A mark after them still composes with the base (A + U+0308 = Ä).
        const std::string umlaut = fromUcs4(U"A\u0F75\u0308");
        NT_COMPARE(segments(umlaut), segments(native::normalizeNfc(umlaut)));
        // Kannada oo decomposed into three parts composes in two steps.
        NT_COMPARE(segments(fromUcs4(U"\u0C95\u0CC6\u0CC2\u0CD5")), segments(fromUcs4(U"\u0C95\u0CCB")));
        const Fold::FoldResult reordered = Fold::fold(fromUcs4(U"x\u0F66\u0F72\u0F71"));
        NT_COMPARE(static_cast<int>(reordered.srcIndex.size()), utf8CodePoints(reordered.text));
        for (const int i : reordered.srcIndex) NT_VERIFY(i >= 0 && i < 4);
    }

    void normalizedCharactersKeepTheirOwnSourceIndex()
    {
        // A character NFC replaces on its own (Kelvin sign, a compatibility
        // ideograph) maps to itself, not to the letter before it; a composed
        // accent maps to its base.
        NT_COMPARE(Fold::fold(fromUcs4(U"A\u212A")).srcIndex, (std::vector<int>{0, 1}));
        NT_COMPARE(Fold::fold(fromUcs4(U"A\uF902")).srcIndex, (std::vector<int>{0, 1}));
        const Fold::FoldResult cafe = Fold::fold(fromUcs4(U"Cafe\u0301\u212A"));
        NT_COMPARE(cafe.text, std::string("cafek"));
        NT_COMPARE(cafe.srcIndex, (std::vector<int>{0, 1, 2, 3, 5}));
        // A Hangul vowel composes only with a leading consonant, a final only
        // with a syllable that lacks one; composed jamo map to their syllable.
        NT_COMPARE(Fold::fold(fromUcs4(U"A\u1169")).srcIndex, (std::vector<int>{0, 1}));
        NT_COMPARE(Fold::fold(fromUcs4(U"\uAC00\u1169\u11A8")).srcIndex, (std::vector<int>{0, 0, 1, 2}));
        const Fold::FoldResult jamo = Fold::fold(fromUcs4(U"A\u1112\u1161\u11AB"));
        NT_COMPARE(jamo.text, std::string("ahan"));
        NT_COMPARE(jamo.srcIndex, (std::vector<int>{0, 1, 1, 1}));
    }

    void iterationMarksUseTheirSourcePosition()
    {
        // The primary fold keeps iteration marks as written, like a query that
        // types them; the alternates expand them at the mark's position.
        NT_COMPARE(Fold::foldText("阿々"), std::string("阿々"));
        const auto expanded = [](std::string_view src, std::string_view text) {
            for (const Fold::FoldResult &f : Fold::foldAll(src)) {
                if (f.text == text) return f.srcIndex;
            }
            return std::vector<int>{-1};
        };
        NT_COMPARE(expanded("阿々", "阿阿"), (std::vector<int>{0, 1}));
        NT_COMPARE(expanded("こゝ", "koko"), (std::vector<int>{0, 0, 1, 1}));
        NT_COMPARE(expanded("つゞ", "tsuzu"), (std::vector<int>{0, 0, 0, 1, 1}));
    }

    void alternateIndexMapsSpreadReadingsOverTheirWord()
    {
        const std::vector<Fold::FoldResult> all = Fold::foldAll("東京");
        const auto hepburn = std::find_if(all.cbegin(), all.cend(),
                                          [](const Fold::FoldResult &f) { return f.text == "tokyo"; });
        NT_VERIFY(hepburn != all.cend());
        NT_COMPARE(hepburn->srcIndex, (std::vector<int>{0, 0, 1, 1, 1}));
    }

    void foldTextMatchesFoldText()
    {
        // The hot-path (foldText) and the highlight-path (fold) must agree.
        const std::string s = "Café 三線 がっこう Привет 악단광칠";
        const std::string expected = Fold::foldText(s);
        const auto single = Fold::fold(s);
        const auto all = Fold::foldAll(s);
        NT_COMPARE(single.text, expected);
        NT_VERIFY(!all.empty());
        NT_COMPARE(all.front().text, expected);
    }

    void everySegmentIndexMapMatchesItsText()
    {
        for (const std::string &s : {std::string("東京の夜"), std::string("한국어 노래"),
                                     std::string("Ευχαριστώ"), std::string("Їхав Івась")}) {
            const int srcCps = utf8CodePoints(s);
            for (const Fold::FoldResult &f : Fold::foldAll(s)) {
                NT_COMPARE(static_cast<int>(f.srcIndex.size()), utf8CodePoints(f.text));
                for (const int i : f.srcIndex) NT_VERIFY(i >= 0 && i < srcCps);
            }
        }
    }

    void randomNormalizationSequencesFoldLikeTheirNormalForms()
    {
        // Characters NFC composes, reorders or replaces, mixed at random
        // (fixed seed): bases, marks of many classes, two-part vowel halves,
        // Hangul jamo, starters that decompose into marks, singletons and
        // excluded compositions.
        const char32_t pool[] = {
            u'a', u'e', u'o', u'A', 0x03B1, 0x03B9, 0x03C9, 0x304B, 0x30CF, 0x0915, 0x0F66, 0x0F40,
            0x0300, 0x0301, 0x0308, 0x0316, 0x031B, 0x0327, 0x0345, 0x0340, 0x0343, 0x0344, 0x05B4, 0x093C,
            0x094D, 0x3099, 0x309A, 0x0F71, 0x0F72, 0x0F74, 0x0F80, 0x0F84, 0x0F73, 0x0F75, 0x0F81,
            0x09C7, 0x09BE, 0x09D7, 0x0B47, 0x0B3E, 0x0B56, 0x0B57, 0x0B92, 0x0BD7, 0x0BC6, 0x0BBE, 0x0CC6,
            0x0CBF, 0x0CC2, 0x0CD5, 0x0CD6, 0x0CCA, 0x0D46, 0x0D3E, 0x0D57, 0x0DD9, 0x0DCF, 0x0DDF, 0x0DCA,
            0x1025, 0x102E, 0x1100, 0x1112, 0x1161, 0x1175, 0x11A8, 0x11C2, 0xAC00, 0xAC01, 0xD7A3,
            0x212A, 0x212B, 0x2126, 0xF902, 0x0958, 0xFB1D, 0x05D9,
        };
        std::uint32_t state = 0x9E3779B9u;
        const auto next = [&state] {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        };
        for (int round = 0; round < 20000; ++round) {
            std::string s;
            const int length = 1 + static_cast<int>(next() % 8);
            for (int k = 0; k < length; ++k) {
                const char32_t cp = pool[next() % std::size(pool)];
                native::appendUtf8(s, cp);
            }
            const std::string nfc = native::normalizeNfc(s);
            NT_COMPARE(segments(s), segments(nfc));
            NT_COMPARE(segments(native::normalizeNfd(s)), segments(nfc));
            NT_COMPARE(Fold::foldText(Fold::foldText(s)), Fold::foldText(s));
            const int srcCps = utf8CodePoints(s);
            for (const Fold::FoldResult &f : Fold::foldAll(s)) {
                NT_COMPARE(static_cast<int>(f.srcIndex.size()), utf8CodePoints(f.text));
                for (const int i : f.srcIndex) NT_VERIFY2(i >= 0 && i < srcCps, s);
            }
        }
    }

    void randomTextKeepsTheInvariants()
    {
        // Letters, marks and punctuation of every script the fold reads, mixed
        // at random with lone surrogates and controls (fixed seed).
        const std::vector<std::pair<char32_t, char32_t>> ranges = {
            {0x20, 0x7E}, {0xC0, 0x24F}, {0x300, 0x36F}, {0x370, 0x3FF}, {0x400, 0x52F}, {0x530, 0x58F},
            {0x590, 0x5FF}, {0x600, 0x6FF}, {0x700, 0x74F}, {0x780, 0x7BF}, {0x900, 0xDFF}, {0xE00, 0xEFF},
            {0xF00, 0xFFF}, {0x1000, 0x109F}, {0x10A0, 0x10FF}, {0x1100, 0x11FF}, {0x1780, 0x17FF},
            {0x200B, 0x206F}, {0x3000, 0x30FF}, {0x3130, 0x318F}, {0x4E00, 0x4E80}, {0xAC00, 0xAD00},
            {0xD800, 0xDFFF}, {0xF900, 0xF9FF}, {0xFB00, 0xFEFF}, {0xFF00, 0xFFEF}, {0x1D400, 0x1D4FF},
            {0x1F100, 0x1F1FF}, {0x20000, 0x20100},
        };
        std::uint32_t state = 0x2545F491u;
        const auto next = [&state] {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        };
        for (int round = 0; round < 3000; ++round) {
            std::string s;
            const int length = 1 + static_cast<int>(next() % 12);
            for (int k = 0; k < length; ++k) {
                const auto &[lo, hi] = ranges[next() % static_cast<std::uint32_t>(ranges.size())];
                const char32_t cp = lo + static_cast<char32_t>(next() % (hi - lo + 1));
                native::appendUtf8(s, cp);
            }
            const std::vector<Fold::FoldResult> all = Fold::foldAll(s);
            NT_VERIFY(!all.empty());
            // Canonically equivalent spellings fold alike, the random one
            // included (its marks may be out of canonical order).
            const std::string nfc = native::normalizeNfc(s);
            NT_COMPARE(segments(native::normalizeNfd(s)), segments(nfc));
            NT_COMPARE(segments(s), segments(nfc));
            const std::string primary = Fold::foldText(s);
            NT_COMPARE(all.front().text, primary);
            NT_COMPARE(Fold::fold(s).text, primary);
            NT_VERIFY(native::startsWith(Fold::foldSegments(s), primary));
            const int srcCps = utf8CodePoints(s);
            for (const Fold::FoldResult &f : all) {
                NT_COMPARE(static_cast<int>(f.srcIndex.size()), utf8CodePoints(f.text));
                NT_VERIFY(f.text.find(Fold::kSegmentSeparator) == std::string::npos);
                for (const int i : f.srcIndex) NT_VERIFY2(i >= 0 && i < srcCps, s);
            }
            // A substring cut between starters folds to a substring of some
            // fold of the whole: a query typed in the text's script finds it.
            const auto folds = segments(nfc);
            std::vector<std::size_t> cuts;
            std::size_t off = 0;
            while (off < nfc.size()) {
                char32_t cp = 0;
                const std::size_t n = native::decodeUtf8(nfc, off, cp);
                if (n == 0) break;
                if (native::combiningClass(cp) == 0) {
                    cuts.push_back(off);
                }
                off += n;
            }
            cuts.push_back(nfc.size());
            for (std::size_t a = 0; a + 1 < cuts.size(); ++a) {
                const std::string_view slice = std::string_view(nfc).substr(cuts[a], cuts[a + 1] - cuts[a]);
                const std::string query = native::trimUnicode(Fold::foldText(slice));
                if (query.empty()) continue;
                const bool found = std::any_of(folds.cbegin(), folds.cend(),
                                               [&](const std::string &f) { return f.find(query) != std::string::npos; });
                NT_VERIFY2(found, std::string(slice) + " in " + nfc);
            }
        }
    }

    void cacheSignatureIsStable()
    {
        NT_COMPARE(Fold::cacheSignature(), Fold::cacheSignature());
        NT_VERIFY(Fold::cacheSignature() != Fold::kVersion);
    }

    void tiedHanSegmentationPreservesUniformReadingsUpToGlobalBudget()
    {
        // Single tied span that fills all 64 established backward slots preserves
        // every established form including uniform readings (yong x11, yu x11).
        const std::string repeated = repeatStr("喁", 11);
        const std::vector<Fold::FoldResult> all = Fold::foldAll(repeated);
        NT_COMPARE(all.size(), std::size_t{65});
        std::unordered_set<std::string> forms;
        for (const Fold::FoldResult &f : all) forms.insert(f.text);
        NT_COMPARE(forms.size(), std::size_t{65});
        NT_VERIFY(forms.contains(repeatStr("yong", 11)));
        NT_VERIFY(forms.contains(repeatStr("yu", 11)));
        NT_VERIFY(forms.contains("yong" + repeatStr("yu", 10)));

        // Multiple tied spans with an intervening polyphone preserve all 33
        // established full-title readings while spending remaining budget on
        // deduplicated alternate-path readings.
        const std::string mixed = "音樂觀都" + repeatStr("喁", 7);
        const std::vector<Fold::FoldResult> mixedAll = Fold::foldAll(mixed);
        NT_COMPARE(mixedAll.size(), std::size_t{65});
        std::unordered_set<std::string> mixedForms;
        for (const Fold::FoldResult &f : mixedAll) mixedForms.insert(f.text);
        NT_COMPARE(mixedForms.size(), std::size_t{65});
        // Check all 32 established backward readings (2 choices for 都 x 16 for 喁x7).
        for (const std::string_view du : {"dou", "du"}) {
            for (int mask = 0; mask < 16; ++mask) {
                std::string expected = "yinleguan" + std::string(du)
                    + ((mask & 1) ? "yu" : "yong");
                for (int pair = 0; pair < 3; ++pair) {
                    expected += ((mask >> (pair + 1)) & 1) ? "yongyong" : "yuyu";
                }
                NT_VERIFY2(mixedForms.contains(expected), expected);
            }
        }
        // Check tied-forward recall alongside the preserved base forms.
        NT_VERIFY(mixedForms.contains("yinyueguandouyong" + repeatStr("yuyu", 3)));
        NT_VERIFY(mixedForms.contains("yinyueguanduyong" + repeatStr("yuyu", 3)));
        NT_VERIFY(mixedForms.contains("yinleguandou" + repeatStr("yuyu", 3) + "yong"));

        const std::vector<Fold::FoldResult> musicView = Fold::foldAll("音樂觀");
        std::unordered_set<std::string> musicForms;
        for (const Fold::FoldResult &f : musicView) musicForms.insert(f.text);
        NT_VERIFY(musicForms.contains("yinyueguan"));
        NT_VERIFY(musicForms.contains("yinleguan"));

        // Above the 64-form cap across multiple runs, tied alternates in an
        // earlier run must not shift cross-run pairing or evict established forms.
        const std::string cappedCrossRun = "音樂觀都 " + repeatStr("喁", 11);
        const std::vector<Fold::FoldResult> cappedAll = Fold::foldAll(cappedCrossRun);
        NT_COMPARE(cappedAll.size(), std::size_t{65});
        std::unordered_set<std::string> cappedForms;
        for (const Fold::FoldResult &f : cappedAll) cappedForms.insert(f.text);
        NT_COMPARE(cappedForms.size(), std::size_t{65});
        // Check exact base pairings: k=0 (all-primary, even -> dou), k=1 (all-alt, odd -> du),
        // k=2 (yu x11, even -> dou), and k=63 (yong x11, odd -> du).
        NT_VERIFY(cappedForms.contains("yinleguandou yong" + repeatStr("yuyu", 5)));
        NT_VERIFY(cappedForms.contains("yinleguandu yu" + repeatStr("yongyong", 5)));
        NT_VERIFY(cappedForms.contains("yinleguandou " + repeatStr("yu", 11)));
        NT_VERIFY(cappedForms.contains("yinleguandu " + repeatStr("yong", 11)));

        // Unspaced capped single-run combinations with a tied span must preserve
        // all independent backward positions when above the 64-form cap.
        const std::string unspacedEleven = "音樂觀都" + repeatStr("喁", 11);
        const std::vector<Fold::FoldResult> unspacedAll = Fold::foldAll(unspacedEleven);
        NT_COMPARE(unspacedAll.size(), std::size_t{65});
        std::unordered_set<std::string> unspacedForms;
        for (const Fold::FoldResult &f : unspacedAll) unspacedForms.insert(f.text);
        NT_COMPARE(unspacedForms.size(), std::size_t{65});
        // Weight-1 flip of 都 alone and weight-2 flip of (都, 喁) must survive.
        NT_VERIFY(unspacedForms.contains("yinleguandu" + std::string("yong") + repeatStr("yuyu", 5)));
        NT_VERIFY(unspacedForms.contains("yinleguandu" + repeatStr("yu", 11)));
        NT_VERIFY(unspacedForms.contains("yinleguandou" + repeatStr("yu", 11)));
        // Unspaced 3x都 + 7x喁 (primaryProduct=128 > 64, forwardAdded=true on 7x喁):
        // multi-position tied span must uncollapse so weight-2 (都[0], 喁[0]) survives.
        const std::string unspacedSeven = "都都都" + repeatStr("喁", 7);
        const std::vector<Fold::FoldResult> unspacedSevenAll = Fold::foldAll(unspacedSeven);
        NT_COMPARE(unspacedSevenAll.size(), std::size_t{65});
        std::unordered_set<std::string> unspacedSevenForms;
        for (const Fold::FoldResult &f : unspacedSevenAll) unspacedSevenForms.insert(f.text);
        NT_COMPARE(unspacedSevenForms.size(), std::size_t{65});
        NT_VERIFY(unspacedSevenForms.contains("dudoudouyu" + repeatStr("yuyu", 3)));

        // Mixed Han + Hangul titles under the 128-form cap must preserve every
        // established base Han x Hangul combination before spending leftover
        // slots on tied-forward Han readings and their combinations.
        const std::string mixedHanHangul = "音樂觀都都都都都한글";
        const std::vector<Fold::FoldResult> hanHangulAll = Fold::foldAll(mixedHanHangul);
        NT_COMPARE(hanHangulAll.size(), std::size_t{128});
        std::unordered_set<std::string> hanHangulForms;
        for (const Fold::FoldResult &f : hanHangulAll) hanHangulForms.insert(f.text);
        NT_COMPARE(hanHangulForms.size(), std::size_t{128});
        // Every established 32x2 base combination (hangeul & hangul) must survive.
        for (const std::string_view hg : {"hangeul", "hangul"}) {
            for (int mask = 0; mask < 32; ++mask) {
                std::string expected = "yinleguan";
                for (int bit = 0; bit < 5; ++bit) {
                    expected += ((mask >> bit) & 1) ? "du" : "dou";
                }
                expected += hg;
                NT_VERIFY2(hanHangulForms.contains(expected), expected);
            }
        }
        // Tied-forward reading must still appear in the remaining slots.
        NT_VERIFY(hanHangulForms.contains("yinyueguandoudoudoudoudouhangeul"));
        NT_VERIFY(hanHangulForms.contains("yinyueguandoudoudoudoudouhangul"));

        // Mixed Han + Hangul with a multi-position tied Han span below the
        // 64-pinyin cap must keep Pass 1's exact uncollapsed choice order so
        // every established mixed-script reading survives under the 128 cap.
        const std::string tiedMultiScript = "音樂觀都都喁喁喁行신라";
        const std::vector<Fold::FoldResult> tiedMultiAll = Fold::foldAll(tiedMultiScript);
        NT_COMPARE(tiedMultiAll.size(), std::size_t{128});
        std::unordered_set<std::string> tiedMultiForms;
        for (const Fold::FoldResult &f : tiedMultiAll) tiedMultiForms.insert(f.text);
        NT_COMPARE(tiedMultiForms.size(), std::size_t{128});
        // Weight-2 primary choices across 都/喁/行 paired with Hangul styles must survive.
        NT_VERIFY(tiedMultiForms.contains("yinleguanduduyongyuyuxingsinra"));
        NT_VERIFY(tiedMultiForms.contains("yinleguanduduyongyuyuxingsilla"));
        NT_VERIFY(tiedMultiForms.contains("yinleguanduduyongyuyuxingshinra"));

        // Census must preserve raw tied-expanded product and cap state even when
        // output caps (128 total or 64 pinyin) suppress tied alternates.
        const Fold::Census tiedMultiCensus = Fold::census(tiedMultiScript);
        NT_COMPARE(tiedMultiCensus.product, std::uint64_t{144});
        NT_VERIFY(tiedMultiCensus.capped);

        const std::string tiedAtSixtyFour = "音樂觀" + repeatStr("都", 6);
        const Fold::Census sixtyFourCensus = Fold::census(tiedAtSixtyFour);
        NT_COMPARE(sixtyFourCensus.product, std::uint64_t{128});
        NT_COMPARE(sixtyFourCensus.variants, 64);
        NT_VERIFY(sixtyFourCensus.capped);

        const Fold::Census uncappedTiedCensus = Fold::census("音樂觀");
        NT_COMPARE(uncappedTiedCensus.product, std::uint64_t{2});
        NT_COMPARE(uncappedTiedCensus.variants, 2);
        NT_VERIFY(!uncappedTiedCensus.capped);

        // Long multi-run title with a late tied span must fold quickly without
        // exploring non-alternate branches, preserving the established prefix.
        const std::string longMultiRun = repeatStr("都 ", 5120) + "音樂觀";
        const auto start = std::chrono::steady_clock::now();
        const std::string longSegments = Fold::foldSegments(longMultiRun);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        const auto longParts = splitStr(longSegments, 0x1F);
        NT_COMPARE(longParts.size(), std::size_t{65});
        NT_COMPARE(longParts.at(0), repeatStr("都 ", 5120) + "音乐观");
        NT_VERIFY(containsStr(longParts, repeatStr("dou ", 5120) + "yinleguan"));
        NT_VERIFY(containsStr(longParts, repeatStr("du ", 5120) + "yinleguan"));
        NT_VERIFY(containsStr(longParts, repeatStr("dou ", 5120) + "yinyueguan"));
#if defined(__SANITIZE_ADDRESS__)
        constexpr long long kMaxFoldMs = 10000;
#else
        constexpr long long kMaxFoldMs = 1500;
#endif
        NT_VERIFY2(elapsedMs < kMaxFoldMs, "long multi-run fold took " + std::to_string(elapsedMs) + " ms");
    }
};

NT_MAIN(TestFold)
