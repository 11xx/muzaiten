#pragma once

// Internals of the search fold: the compiled tables and the script handlers.
//
// tools/foldgen.py precomputes every code point's primary fold, so the
// runtime applies no per-character normalization; it only puts text into
// NFC first when NFC would change it (decomposed input, marks out of order).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Search::Fold::Engine {

using Size = std::ptrdiff_t;

inline constexpr bool isHighSurrogate(char16_t c) noexcept { return c >= 0xD800u && c <= 0xDBFFu; }
inline constexpr bool isLowSurrogate(char16_t c) noexcept { return c >= 0xDC00u && c <= 0xDFFFu; }
inline constexpr char16_t highSurrogate(char32_t cp) noexcept
{
    return static_cast<char16_t>(0xD800u + ((cp - 0x10000u) >> 10));
}
inline constexpr char16_t lowSurrogate(char32_t cp) noexcept
{
    return static_cast<char16_t>(0xDC00u + ((cp - 0x10000u) & 0x3FFu));
}
inline constexpr char32_t surrogateToUcs4(char16_t hi, char16_t lo) noexcept
{
    return 0x10000u + ((static_cast<char32_t>(hi - 0xD800u)) << 10) + static_cast<char32_t>(lo - 0xDC00u);
}

enum class Kind : std::uint8_t { Keep, Char, Pool, Drop, Script, Expand };

// Must match SCRIPTS in tools/foldgen.py.
enum class Script : std::uint8_t {
    None, Inherited, Latin, LatinAlt, Greek, Cyrillic, CyrillicUk, CyrillicBe, CyrillicSr,
    Armenian, Georgian, Hebrew, Arabic, Syriac, Thaana, Brahmic, Thai, Lao, Tibetan, Kana, Han,
    Hangul,
};

inline constexpr Kind kindOf(std::uint32_t e) { return Kind(e & 7u); }
inline constexpr Script scriptOf(std::uint32_t e) { return Script((e >> 3) & 31u); }
inline constexpr bool hasDecomp(std::uint32_t e) { return (e >> 8) & 1u; }
inline constexpr std::uint32_t lengthOf(std::uint32_t e) { return (e >> 9) & 63u; }
inline constexpr std::uint32_t payloadOf(std::uint32_t e) { return e >> 15; }

inline constexpr Script familyOf(Script s)
{
    switch (s) {
    case Script::CyrillicUk:
    case Script::CyrillicBe:
    case Script::CyrillicSr:
        return Script::Cyrillic;
    default:
        return s;
    }
}

inline constexpr std::uint32_t maskOf(Script s) { return 1u << unsigned(s); }

// ---- compiled tables (FoldData.cpp) -----------------------------------------

struct Str { std::uint32_t off; std::uint32_t len; };
struct CodeRange { char32_t first; char32_t last; };
struct AstralEntry { char32_t cp; std::uint32_t entry; };
struct Decomp { char32_t cp; Str seq; };
struct Word { Str key; Str value; Str alternate; };
struct StarterComposition { char32_t first; char32_t second; char32_t composite; };
struct MarkLedStarter { char32_t cp; int lastClass; };

enum class KanaKind : std::uint8_t {
    None, Syllable, Moraic, Small, Sokuon, Long, Iteration, VoicedIteration, Dakuten, Handakuten,
};

struct KanaInfo {
    KanaKind kind;
    Str wapuro;
    Str hepburn;
    Str consonant;
    Str combine;
    char16_t vowel;
    std::uint16_t voiced;
    std::uint16_t semivoiced;
    char16_t hira;
};

struct HangulStyle {
    Str initial[19];
    Str voicedInitial[19];
    Str vowel[21];
    Str coda[7];
    Str lateral;
};
struct HangulSurname { Str key; Str syllables[2]; };

struct HanAstralPinyin { char32_t cp; std::uint16_t pinyin; };
struct HanReadingList { char32_t cp; std::uint32_t offset; std::uint16_t count; };

enum class GreekPairKind : std::uint8_t { Plain, Initial, Voicing };
struct GreekPair { char16_t first; char16_t second; Str a; Str b; GreekPairKind kind; };
struct GreekStyle {
    Str letter[25];
    GreekPair pair[24];
    std::uint8_t pairCount;
    Str frontGamma;
};

enum class ThaiRole : std::uint8_t { None, Consonant, Pre, Above, Post, Tone, Silencer, Repeat, Letter, Cluster, Space };
enum class ThaiVowel : std::uint8_t {
    A, I, II, UE, UEE, U, UU, E, AE, O, OO, IA, UEA, UA, OE, OEI, AI, AO, AM, ImplicitA, ImplicitO, RUE, LUE, RI,
    Count,
};
struct ThaiChar { ThaiRole role; ThaiVowel vowel; char16_t thai; Str initial[2]; Str final[2]; };

enum class TibetanRole : std::uint8_t { None, Base, Subjoined, Vowel, Coda, Tsheg };
struct TibetanChar { TibetanRole role; Str roman; };

enum class AbjadRole : std::uint8_t {
    None, Consonant, Alef, Ain, Waw, Yeh, Maksura, Marbuta, Hamza, VowelLetter, He, Shin,
    Vowel, Shadda, Sukun, Dagesh, ShinDot, SinDot, Rafe, Geresh, Sheva,
};
struct AbjadChar { AbjadRole role; Str value[3]; Str soft; Str geresh; };
struct AbjadBlock { char32_t first; char32_t last; std::uint32_t offset; };

enum class BrahmicRole : std::uint8_t {
    None, Consonant, Vowel, Sign, Virama, Anusvara, Candrabindu, Visarga, Nukta, Medial, Final, Geminate,
};
struct BrahmicChar { BrahmicRole role; char16_t inherent; Str roman; Str alt; Str nukta; };
enum class BrahmicReading : std::uint8_t { Plain, North, Bengali, South, Khmer };
struct BrahmicBlock { char32_t first; char32_t last; std::uint32_t offset; BrahmicReading reading; };
struct BrahmicPair { char32_t first; char32_t second; Str roman; };

struct AlphaRule { char32_t first; char32_t second; Str initial; Str medial; };
struct AlphaRange { std::uint32_t begin; std::uint32_t count; };
struct CyrillicStyle { AlphaRange map; AlphaRange uk; AlphaRange be; AlphaRange sr; };

extern const std::uint32_t kDataDigest;
extern const std::uint32_t kBmp[0x10000];
extern const AstralEntry kAstral[];
extern const std::size_t kAstralCount;
extern const CodeRange kAstralHan[];
extern const std::size_t kAstralHanCount;
extern const Decomp kDecomp[];
extern const std::size_t kDecompCount;
extern const KanaInfo kKana[];
extern const HangulStyle kHangulRr;
extern const HangulStyle kHangulMr;
extern const HangulSurname kHangulSurnames[];
extern const std::size_t kHangulSurnameCount;
extern const Word kHangulGivenNames[];
extern const std::size_t kHangulGivenNameCount;
extern const std::uint16_t kHanPinyinBmp[0xA000 - 0x3400];
extern const HanAstralPinyin kHanPinyinAstral[];
extern const std::size_t kHanPinyinAstralCount;
extern const HanReadingList kHanReadingLists[];
extern const std::size_t kHanReadingListCount;
extern const std::uint16_t kHanReadingIds[];
extern const Str kPinyin[];
extern const Word kJapaneseWords[];
extern const std::size_t kJapaneseWordCount;
extern const int kJapaneseLongest;
extern const Word kChineseWords[];
extern const std::size_t kChineseWordCount;
extern const int kChineseLongest;
extern const GreekStyle kGreekStyles[];
extern const TibetanChar kTibetanChars[0x100];
extern const std::uint32_t kComposableBmp[0x10000 / 32];
extern const char32_t kComposableAstral[];
extern const std::size_t kComposableAstralCount;
extern const StarterComposition kStarterCompositions[];
extern const std::size_t kStarterCompositionCount;
extern const MarkLedStarter kMarkLedStarters[];
extern const std::size_t kMarkLedStarterCount;
extern const AbjadBlock kAbjadBlocks[];
extern const std::size_t kAbjadBlockCount;
extern const AbjadChar kAbjadChars[];
extern const Str kArabicArticle[3];
extern const Str kArabicWaw[3];
extern const Str kArabicYeh[3];
extern const Str kArabicMarbuta[3];
extern const Str kHebrewFinalHe[2];
extern const BrahmicBlock kBrahmicBlocks[];
extern const std::size_t kBrahmicBlockCount;
extern const BrahmicChar kBrahmicChars[];
extern const BrahmicPair kBrahmicMerges[];
extern const std::size_t kBrahmicMergeCount;
extern const BrahmicPair kBrahmicClusters[];
extern const std::size_t kBrahmicClusterCount;
extern const ThaiChar kThaiChars[128];
extern const ThaiChar kLaoChars[128];
extern const Str kThaiVowels[][2];
extern const Word kThaiWords[];
extern const std::size_t kThaiWordCount;
extern const int kThaiLongest;
extern const AlphaRule kAlphaRules[];
extern const CyrillicStyle kCyrillicStyles[];
extern const AlphaRange kArmenianEastern;
extern const AlphaRange kArmenianWestern;
extern const AlphaRange kGerman;
extern const AlphaRange kUmlautAsI;
extern const char16_t kPool[];
extern const std::size_t kPoolSize;

inline std::u16string_view view(Str s) noexcept { return std::u16string_view(kPool + s.off, s.len); }

std::uint32_t astralEntry(char32_t cp);
inline std::uint32_t entryFor(char32_t cp) { return cp < 0x10000 ? kBmp[cp] : astralEntry(cp); }

std::u16string_view decompOf(char32_t cp);
bool normalizes(char32_t cp);
char32_t composeStarters(char32_t first, char32_t second);
int markLedClass(char32_t cp);
const AlphaRule *findRule(AlphaRange range, char32_t first, char32_t second);
const Word *findWord(const Word *words, std::size_t count, std::u16string_view key);

// ---- output --------------------------------------------------------------------

class Out {
public:
    explicit Out(bool withIndex, Size hint = 0);

    void put(char16_t c, int src)
    {
        if (m_len == m_cap) grow(1);
        m_data[m_len] = c;
        if (m_withIndex) m_src[m_len] = src;
        ++m_len;
    }
    void put(std::u16string_view s, int src)
    {
        const Size n = static_cast<Size>(s.size());
        if (m_len + n > m_cap) grow(n);
        if (m_withIndex) {
            for (Size k = 0; k < n; ++k) {
                m_data[m_len + k] = s[static_cast<std::size_t>(k)];
                m_src[m_len + k] = src;
            }
        } else {
            for (Size k = 0; k < n; ++k) m_data[m_len + k] = s[static_cast<std::size_t>(k)];
        }
        m_len += n;
    }
    void put(Str s, int src) { put(view(s), src); }
    void putCodePoint(char32_t cp, int src);
    void putAscii(const char16_t *s, Size n, int src, bool sequential);

    Size size() const noexcept { return m_len; }
    std::u16string_view text() const noexcept { return std::u16string_view(m_data, static_cast<std::size_t>(m_len)); }
    char16_t last() const noexcept { return m_len > 0 ? m_data[m_len - 1] : char16_t(0); }

    std::pair<std::u16string, std::vector<int>> take();

private:
    void grow(Size extra);

    std::u16string m_text;
    char16_t *m_data = nullptr;
    Size m_len = 0;
    Size m_cap = 0;
    std::unique_ptr<int[]> m_src;
    bool m_withIndex;
};

// ---- handlers --------------------------------------------------------------------

struct Unit {
    char32_t cp;
    std::uint32_t entry;
    int src;
};
using Units = std::vector<Unit>;

struct Context {
    std::uint32_t mask = 0;
    char32_t before = 0;
    struct PinyinPlan *pinyin = nullptr;
    int variant = 0;
};

struct PinyinPlan {
    std::vector<int> radices;
    std::vector<int> primaryRadices;
    std::vector<int> runs;
    std::vector<int> sourceRuns;
    std::vector<std::vector<std::uint8_t>> choices;
    std::uint64_t product = 1;
    int cursor = 0;
    bool counting = false;
    bool capped = false;
    bool expandTied = false;
    bool hasTiedSpan = false;

    void position(int radix, int source, int primaryRadix = 0)
    {
        if (counting) {
            radices.push_back(radix);
            primaryRadices.push_back(primaryRadix > 0 ? std::min(primaryRadix, radix) : radix);
            runs.push_back(sourceRuns[static_cast<std::size_t>(source)]);
        } else {
            ++cursor;
        }
    }
    int choice(int variant) const
    {
        return choices[static_cast<std::size_t>(variant)][static_cast<std::size_t>(cursor - 1)];
    }
};

void emitPrimary(const Unit &unit, Out &out);
int styleCount(Script family);

void foldKana(const Unit *units, Size n, int style, Out &out);
void foldHan(const Unit *units, Size n, int style, int variant, const Context &ctx, Out &out);
void foldHangul(const Unit *units, Size n, int style, Out &out);
void foldGreek(const Unit *units, Size n, int style, Out &out);
void foldCyrillic(const Unit *units, Size n, int style, const Context &ctx, Out &out);
void foldArmenian(const Unit *units, Size n, int style, Out &out);
void foldLatinAlt(const Unit *units, Size n, int style, Out &out);
void foldThai(const Unit *units, Size n, int style, Out &out);
void foldBrahmic(const Unit *units, Size n, int style, Out &out);
void foldArabic(const Unit *units, Size n, int style, Out &out);
void foldHebrew(const Unit *units, Size n, int style, Out &out);
void foldSyriac(const Unit *units, Size n, Out &out);
void foldThaana(const Unit *units, Size n, Out &out);
void foldTibetan(const Unit *units, Size n, int style, Out &out);

} // namespace Search::Fold::Engine
