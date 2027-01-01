#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/Utf8.h"
#include "search/fold/Fold.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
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
        NT_CASE(asciiPassthroughAndLowercase)
        NT_DATA_CASE(conventionalKoreanNames)
        NT_CASE(kanaRomaji)
        NT_CASE(kanjiReadingsAreAlternates)
        NT_CASE(traditionalAndSimplifiedFoldTogetherBeyondTheBmp)
        NT_CASE(controlAndFormatCharactersAreDropped)
        NT_CASE(idempotentOnFoldedText)
        NT_CASE(scriptsChooseTheirReadingsIndependently)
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
        NT_CASE(hanFoldsAreTerminal)
        NT_CASE(repeatMarksAreAlsoWrittenOut)
        NT_CASE(namesAreAlsoWrittenWithoutSigns)
        NT_CASE(emptyAndInvalidInput)
        NT_CASE(longAmbiguousTextStaysBounded)
    NT_END_SUITE()

    void namesAreAlsoWrittenWithoutSigns()
    {
        const auto plain = [](std::string_view name) { return Fold::foldWithoutSigns(name).text; };
        NT_COMPARE(plain("Don't Stop"), std::string("dont stop"));
        NT_COMPARE(plain("Don\u2019t Stop"), std::string("dont stop"));
        NT_COMPARE(plain("Rock 'n' Roll"), std::string("rock n roll"));
        NT_COMPARE(plain("AC/DC"), std::string("acdc"));
        NT_COMPARE(plain("R.E.M."), std::string("rem"));
        NT_COMPARE(plain("Jay-Z"), std::string("jayz"));
        NT_COMPARE(plain("Velmor & Kadra"), std::string("velmor and kadra"));
        // Signs between words stay, and so does a name of nothing else.
        for (const char *same : {"River - Live", "Side A / Side B", "R&B", "...", "'", "&", "River", ""}) {
            NT_VERIFY2(plain(same).empty(), same);
        }
        NT_COMPARE(Fold::foldName("Don't"), std::string("don't\x1F" "dont"));
        NT_COMPARE(Fold::foldName("River"), Fold::foldSegments("River"));
        // Every character still knows where it came from.
        NT_COMPARE(Fold::foldWithoutSigns("O'B & C").srcIndex, (std::vector<int>{0, 2, 3, 4, 4, 4, 5, 6}));
    }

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

    // The first expected field is the primary fold; each further one is a
    // reading the text must also be found under.
    void goldenCorpus()
    {
        const auto &[input, expected] = nt::fetch<std::string, std::vector<std::string>>();
        NT_COMPARE(Fold::foldText(input), expected.front());
        const auto folds = segments(input);
        for (const std::string &reading : expected) NT_VERIFY2(containsStr(folds, reading), reading);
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
        for (const std::string_view reading : {"toukyou", "tokyo", "dongjing"}) {
            NT_VERIFY2(containsStr(segments("東京"), reading), std::string(reading));
        }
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
                // A loose ㅇ reads ng on its own and is silent before a loose vowel.
                if (native::startsWith(slice, "ㅇ") || native::startsWith(slice, "\uFFB7")) continue;
                const bool found = std::any_of(folds.cbegin(), folds.cend(),
                                               [&](const std::string &f) { return f.find(query) != std::string::npos; });
                NT_VERIFY2(found, std::string(slice) + " in " + nfc);
            }
        }
    }

    void hanFoldsAreTerminal()
    {
        for (const auto &[spellings, terminal] :
             {std::pair(std::vector<std::string>{"鉅", "钜", "巨"}, std::string("巨")),
              std::pair(std::vector<std::string>{"鯰", "鲶", "鲇"}, std::string("鲇")),
              std::pair(std::vector<std::string>{"欓", "𣗋", "檔", "档"}, std::string("档"))}) {
            for (const std::string &spelling : spellings) NT_COMPARE(Fold::foldText(spelling), terminal);
        }
        // A variant folds with the character it is a variant of (辧 of 辨, not 辦).
        NT_COMPARE(Fold::foldText("辧別"), Fold::foldText("辨別"));

        // Folding a fold changes nothing, for every ideograph.
        for (const auto &[first, last] : {std::pair(U'\u3400', U'\u9FFF'), std::pair(U'\uF900', U'\uFAFF'),
                                          std::pair(U'\U00020000', U'\U000323AF')}) {
            for (char32_t cp = first; cp <= last; ++cp) {
                const std::string primary = Fold::foldText(fromCodePoint(cp));
                NT_COMPARE(Fold::foldText(primary), primary);
            }
        }
    }

    void repeatMarksAreAlsoWrittenOut()
    {
        for (const auto &[text, written] :
             {std::pair("佐々木", "佐佐木"), std::pair("佐〻木", "佐佐木"), std::pair("部分々々", "部分分分"),
              std::pair("人々 木々", "人人 木木"), std::pair("東々京", "东东京")}) {
            const std::vector<Fold::FoldResult> all = Fold::foldAll(text);
            NT_COMPARE(all.back().text, std::string(written));
            NT_COMPARE(all.back().srcIndex, all.front().srcIndex);
            NT_VERIFY(native::endsWith(Fold::foldSegments(text), std::string(1, Fold::kSegmentSeparator) + written));
        }
        // With no ideograph before it, the mark repeats nothing.
        NT_COMPARE(segments("々"), std::vector<std::string>{"々"});
        NT_COMPARE(segments("a々"), std::vector<std::string>{"a々"});
    }

    void emptyAndInvalidInput()
    {
        NT_COMPARE(Fold::foldText({}), std::string());
        NT_COMPARE(Fold::foldSegments({}), std::string());
        NT_COMPARE(segments({}), std::vector<std::string>{""});
        NT_VERIFY(Fold::fold({}).srcIndex.empty());

        // Each byte that decodes to nothing is one replacement character, the
        // way highlighting counts the source text.
        const std::string broken = "a\xFF\xE3\x81z";
        const Fold::FoldResult folded = Fold::fold(broken);
        NT_COMPARE(folded.text, std::string("a\uFFFD\uFFFD\uFFFDz"));
        NT_COMPARE(folded.srcIndex, (std::vector<int>{0, 1, 2, 3, 4}));
        NT_COMPARE(native::countUtf8CodePoints(broken), std::size_t{5});
        const std::string embedded("a\0b", 3);
        NT_COMPARE(Fold::fold(embedded).srcIndex, (std::vector<int>{0, 2}));
    }

    void longAmbiguousTextStaysBounded()
    {
        const std::string text = repeatStr("都 ", 5120) + "音樂觀";
        const std::vector<std::string> folds = segments(text);
        NT_VERIFY(folds.size() > 1 && folds.size() <= 128);
        NT_COMPARE(folds.front(), repeatStr("都 ", 5120) + "音乐观");
        NT_COMPARE(splitStr(Fold::foldSegments(text), Fold::kSegmentSeparator), folds);
    }
};

NT_MAIN(TestFold)
