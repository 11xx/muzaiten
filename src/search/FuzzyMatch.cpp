// C++ port of fzf's fuzzy matching algorithm.
// Ported from: github.com/junegunn/fzf src/algo/algo.go (MIT licence)

#include "search/FuzzyMatch.h"

#include "native/Utf8.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <span>
#include <vector>

namespace Search {

namespace {

enum class CharClass : int {
    White     = 0,
    NonWord   = 1,
    Delimiter = 2,
    Lower     = 3,
    Upper     = 4,
    Letter    = 5,
    Number    = 6,
};

constexpr bool isDelimiterAscii(char c) noexcept
{
    return c == '/' || c == ',' || c == ':' || c == ';' || c == '|';
}

CharClass charClassOf(char c) noexcept
{
    if (c >= 'a' && c <= 'z') return CharClass::Lower;
    if (c >= 'A' && c <= 'Z') return CharClass::Upper;
    if (c >= '0' && c <= '9') return CharClass::Number;
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') return CharClass::White;
    if (isDelimiterAscii(c)) return CharClass::Delimiter;
    return CharClass::NonWord;
}

CharClass charClassOf(char32_t c) noexcept
{
    if (c <= 0x7Fu) return charClassOf(static_cast<char>(c));
    if (muzaiten::native::isUnicodeLower(c))  return CharClass::Lower;
    if (muzaiten::native::isUnicodeUpper(c))  return CharClass::Upper;
    if (muzaiten::native::isUnicodeDigit(c))  return CharClass::Number;
    if (muzaiten::native::isUnicodeLetter(c)) return CharClass::Letter;
    if (muzaiten::native::isUnicodeSpace(c))  return CharClass::White;
    return CharClass::NonWord;
}

int16_t bonusFor(CharClass prev, CharClass cur) noexcept
{
    if (cur > CharClass::NonWord) {
        switch (prev) {
        case CharClass::White:     return bonusBoundaryWhite;
        case CharClass::Delimiter: return bonusBoundaryDelimiter;
        case CharClass::NonWord:   return static_cast<int16_t>(bonusBoundary);
        default: break;
        }
    }
    if ((prev == CharClass::Lower && cur == CharClass::Upper) ||
        (prev != CharClass::Number && cur == CharClass::Number)) {
        return static_cast<int16_t>(bonusCamel123);
    }
    switch (cur) {
    case CharClass::NonWord:   return static_cast<int16_t>(bonusNonWord);
    case CharClass::Delimiter: return static_cast<int16_t>(bonusNonWord);
    case CharClass::White:     return bonusBoundaryWhite;
    default: break;
    }
    return 0;
}

template <typename CharT>
int16_t bonusAt(std::span<const CharT> text, int idx) noexcept
{
    if (idx == 0) return bonusBoundaryWhite;
    return bonusFor(charClassOf(text[static_cast<std::size_t>(idx - 1)]),
                    charClassOf(text[static_cast<std::size_t>(idx)]));
}

char normalizeChar(char c, bool caseSensitive) noexcept
{
    if (!caseSensitive && c >= 'A' && c <= 'Z') return static_cast<char>(c + 0x20);
    return c;
}

char32_t normalizeChar(char32_t c, bool caseSensitive) noexcept
{
    if (!caseSensitive) return muzaiten::native::toLowerCodePoint(c);
    return c;
}

bool isPureAscii(std::string_view s) noexcept
{
    for (const unsigned char c : s) {
        if (c >= 0x80u) return false;
    }
    return true;
}

struct FuzzyScratch {
    std::vector<char32_t> decodeText;
    std::vector<char32_t> decodePat;
    std::vector<char32_t> T32;
    std::vector<char>     T8;
    std::vector<int16_t>  B;
    std::vector<int32_t>  F;
    std::vector<int16_t>  H0, C0;
    std::vector<int16_t>  H, C;
};

FuzzyScratch &fuzzyScratch()
{
    thread_local FuzzyScratch s;
    return s;
}

void decodeInto(std::string_view s, std::vector<char32_t> &out)
{
    out.clear();
    out.reserve(s.size());
    std::size_t off = 0;
    char32_t cp = 0;
    while (off < s.size()) {
        off += muzaiten::native::decodeUtf8(s, off, cp);
        out.push_back(cp);
    }
}

template <typename CharT>
MatchResult exactMatchNaiveImpl(std::span<const CharT> text,
                                std::span<const CharT> pattern,
                                bool caseSensitive,
                                bool withPositions)
{
    if (pattern.empty()) return {0, 0, 0, {}};

    const int N = static_cast<int>(text.size());
    const int M = static_cast<int>(pattern.size());
    if (N < M) return {};

    int bestPos = -1;
    int16_t bestBonus = -1;

    int pidx = 0;
    int16_t firstBonus = 0;

    for (int i = 0; i < N; ++i) {
        const CharT c = normalizeChar(text[static_cast<std::size_t>(i)], caseSensitive);
        const CharT p = normalizeChar(pattern[static_cast<std::size_t>(pidx)], caseSensitive);

        if (c == p) {
            if (pidx == 0) {
                firstBonus = bonusAt(text, i);
            }
            ++pidx;
            if (pidx == M) {
                if (firstBonus > bestBonus) {
                    bestBonus = firstBonus;
                    bestPos = i;
                }
                if (firstBonus >= bonusBoundaryWhite) break;
                i -= pidx - 1;
                pidx = 0;
                firstBonus = 0;
            }
        } else {
            i -= pidx;
            pidx = 0;
            firstBonus = 0;
        }
    }

    if (bestPos < 0) return {};

    const int sidx = bestPos - M + 1;
    const int eidx = bestPos + 1;

    int score = 0;
    int consecutive = 0;
    int16_t firstBonusInRun = 0;
    bool inGap = false;
    CharClass prevClass = (sidx > 0) ? charClassOf(text[static_cast<std::size_t>(sidx - 1)]) : CharClass::White;

    std::vector<int> positions;
    if (withPositions) positions.reserve(static_cast<std::size_t>(M));

    for (int idx = sidx; idx < eidx; ++idx) {
        const CharT c = normalizeChar(text[static_cast<std::size_t>(idx)], caseSensitive);
        const CharClass cc = charClassOf(text[static_cast<std::size_t>(idx)]);
        if (c == normalizeChar(pattern[static_cast<std::size_t>(idx - sidx)], caseSensitive)) {
            if (withPositions) positions.push_back(idx);
            score += scoreMatch;
            int16_t bonus = bonusFor(prevClass, cc);
            if (consecutive == 0) {
                firstBonusInRun = bonus;
            } else {
                if (bonus >= bonusBoundary && bonus > firstBonusInRun) {
                    firstBonusInRun = bonus;
                }
                bonus = std::max({static_cast<int16_t>(bonus),
                                  firstBonusInRun,
                                  static_cast<int16_t>(bonusConsecutive)});
            }
            if (idx - sidx == 0) {
                score += static_cast<int>(bonus) * bonusFirstCharMultiplier;
            } else {
                score += static_cast<int>(bonus);
            }
            inGap = false;
            ++consecutive;
        } else {
            score += inGap ? scoreGapExtension : scoreGapStart;
            inGap = true;
            consecutive = 0;
            firstBonusInRun = 0;
        }
        prevClass = cc;
    }

    return {sidx, eidx, score, withPositions ? std::move(positions) : std::vector<int>{}};
}

template <typename CharT>
MatchResult fuzzyMatchV1Impl(std::span<const CharT> text,
                             std::span<const CharT> pattern,
                             bool caseSensitive,
                             bool withPositions)
{
    const int N = static_cast<int>(text.size());
    const int M = static_cast<int>(pattern.size());

    int firstIdx = 0, lastIdx = -1;
    int pidx = 0;
    for (int i = 0; i < N && pidx < M; ++i) {
        if (normalizeChar(text[static_cast<std::size_t>(i)], caseSensitive)
            == normalizeChar(pattern[static_cast<std::size_t>(pidx)], caseSensitive)) {
            if (pidx == 0) firstIdx = i;
            lastIdx = i;
            ++pidx;
        }
    }
    if (pidx != M) return {};

    int sidx = firstIdx, eidx = lastIdx + 1;
    pidx = M - 1;
    for (int i = lastIdx; i >= 0 && pidx >= 0; --i) {
        if (normalizeChar(text[static_cast<std::size_t>(i)], caseSensitive)
            == normalizeChar(pattern[static_cast<std::size_t>(pidx)], caseSensitive)) {
            if (pidx == 0) { sidx = i; break; }
            --pidx;
        }
    }

    int score = 0;
    int consecutive = 0;
    int16_t firstBonusInRun = 0;
    bool inGap = false;
    CharClass prevClass = (sidx > 0) ? charClassOf(text[static_cast<std::size_t>(sidx - 1)]) : CharClass::White;
    int patIdx = 0;

    std::vector<int> positions;
    if (withPositions) positions.reserve(static_cast<std::size_t>(M));

    for (int idx = sidx; idx < eidx; ++idx) {
        const CharT textC = normalizeChar(text[static_cast<std::size_t>(idx)], caseSensitive);
        const CharT patC  = normalizeChar(pattern[static_cast<std::size_t>(patIdx)], caseSensitive);
        const CharClass cc = charClassOf(text[static_cast<std::size_t>(idx)]);
        if (textC == patC) {
            if (withPositions) positions.push_back(idx);
            score += scoreMatch;
            int16_t bonus = bonusFor(prevClass, cc);
            if (consecutive == 0) {
                firstBonusInRun = bonus;
            } else {
                if (bonus >= bonusBoundary && bonus > firstBonusInRun) {
                    firstBonusInRun = bonus;
                }
                bonus = std::max({static_cast<int16_t>(bonus),
                                  firstBonusInRun,
                                  static_cast<int16_t>(bonusConsecutive)});
            }
            score += (patIdx == 0)
                ? static_cast<int>(bonus) * bonusFirstCharMultiplier
                : static_cast<int>(bonus);
            inGap = false;
            ++consecutive;
            ++patIdx;
        } else {
            score += inGap ? scoreGapExtension : scoreGapStart;
            inGap = true;
            consecutive = 0;
            firstBonusInRun = 0;
        }
        prevClass = cc;
    }
    return {sidx, eidx, score, withPositions ? std::move(positions) : std::vector<int>{}};
}

template <typename CharT>
MatchResult fuzzyMatchV2Impl(std::span<const CharT> text,
                             std::span<const CharT> pattern,
                             bool caseSensitive,
                             bool withPositions,
                             std::vector<CharT> &T,
                             FuzzyScratch &sc)
{
    if (pattern.empty()) return {0, 0, 0, {}};

    const int M = static_cast<int>(pattern.size());
    const int N = static_cast<int>(text.size());
    if (M > N) return {};

    constexpr std::int64_t kSlabSize = 100 * 1024;
    if (static_cast<std::int64_t>(N) * M > kSlabSize || M > 1000) {
        return fuzzyMatchV1Impl(text, pattern, caseSensitive, withPositions);
    }

    int minIdx = -1, maxIdx = -1;
    {
        int pidx = 0;
        for (int i = 0; i < N && pidx < M; ++i) {
            if (normalizeChar(text[static_cast<std::size_t>(i)], caseSensitive)
                == normalizeChar(pattern[static_cast<std::size_t>(pidx)], caseSensitive)) {
                if (pidx == 0) minIdx = (i > 0) ? i - 1 : 0;
                maxIdx = i;
                ++pidx;
            }
        }
        if (pidx != M) return {};
        const CharT lastPatC = normalizeChar(pattern[static_cast<std::size_t>(M - 1)], caseSensitive);
        for (int i = N - 1; i > maxIdx; --i) {
            if (normalizeChar(text[static_cast<std::size_t>(i)], caseSensitive) == lastPatC) {
                maxIdx = i;
                break;
            }
        }
        if (minIdx < 0) minIdx = 0;
        ++maxIdx;
    }

    const int rangeN = maxIdx - minIdx;

    T.resize(static_cast<std::size_t>(rangeN));
    sc.B.resize(static_cast<std::size_t>(rangeN));
    sc.F.assign(static_cast<std::size_t>(M), -1);
    auto &B = sc.B;
    auto &F = sc.F;

    CharClass prevClass = (minIdx > 0) ? charClassOf(text[static_cast<std::size_t>(minIdx - 1)]) : CharClass::White;
    int pidx = 0;
    for (int off = 0; off < rangeN; ++off) {
        const int i = minIdx + off;
        T[static_cast<std::size_t>(off)] = normalizeChar(text[static_cast<std::size_t>(i)], caseSensitive);
        const CharClass cc = charClassOf(text[static_cast<std::size_t>(i)]);
        B[static_cast<std::size_t>(off)] = bonusFor(prevClass, cc);
        prevClass = cc;
        if (pidx < M && T[static_cast<std::size_t>(off)] == normalizeChar(pattern[static_cast<std::size_t>(pidx)], caseSensitive)) {
            F[static_cast<std::size_t>(pidx)] = static_cast<int32_t>(off);
            ++pidx;
        }
    }
    if (pidx != M) return {};

    const int f0 = static_cast<int>(F[0]);
    int lastIdx = 0;
    const CharT lastPat = normalizeChar(pattern[static_cast<std::size_t>(M - 1)], caseSensitive);
    for (int off = rangeN - 1; off >= 0; --off) {
        if (T[static_cast<std::size_t>(off)] == lastPat) {
            lastIdx = off;
            break;
        }
    }

    sc.H0.resize(static_cast<std::size_t>(rangeN));
    sc.C0.resize(static_cast<std::size_t>(rangeN));
    auto &H0 = sc.H0;
    auto &C0 = sc.C0;
    int16_t maxScore = 0;
    int maxScorePos = 0;
    bool inGap = false;
    int16_t prevH0 = 0;
    const CharT pchar0 = normalizeChar(pattern[0], caseSensitive);
    for (int off = 0; off < rangeN; ++off) {
        const std::size_t uoff = static_cast<std::size_t>(off);
        if (T[uoff] == pchar0) {
            const int16_t score = static_cast<int16_t>(scoreMatch + static_cast<int>(B[uoff]) * bonusFirstCharMultiplier);
            H0[uoff] = score;
            C0[uoff] = 1;
            if (M == 1 && score > maxScore) {
                maxScore = score;
                maxScorePos = off;
                if (B[uoff] >= bonusBoundaryWhite) break;
            }
            inGap = false;
        } else {
            const int16_t gapScore = inGap ? static_cast<int16_t>(prevH0 + scoreGapExtension)
                                           : static_cast<int16_t>(prevH0 + scoreGapStart);
            H0[uoff] = std::max<int16_t>(gapScore, 0);
            C0[uoff] = 0;
            inGap = true;
        }
        prevH0 = H0[uoff];
    }

    if (M == 1) {
        if (!H0[static_cast<std::size_t>(maxScorePos)]) return {};
        const int sidx = minIdx + maxScorePos;
        MatchResult res{sidx, sidx + 1, static_cast<int>(maxScore), {}};
        if (withPositions) res.positions = {sidx};
        return res;
    }

    const int width = lastIdx - f0 + 1;
    if (width <= 0) return {};
    sc.H.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(M), 0);
    sc.C.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(M), 0);
    auto &H = sc.H;
    auto &C = sc.C;
    for (int off = 0; off < width; ++off) {
        H[static_cast<std::size_t>(off)] = H0[static_cast<std::size_t>(f0 + off)];
        C[static_cast<std::size_t>(off)] = C0[static_cast<std::size_t>(f0 + off)];
    }

    maxScore = 0;
    maxScorePos = 0;

    for (int row = 1; row < M; ++row) {
        const int f = static_cast<int>(F[static_cast<std::size_t>(row)]);
        if (f > lastIdx) break;
        const CharT pchar = normalizeChar(pattern[static_cast<std::size_t>(row)], caseSensitive);
        inGap = false;
        const int rowBase = row * width;
        const int prevRowBase = (row - 1) * width;
        int16_t Hleft_prev = 0;
        for (int off = f - f0; off <= lastIdx - f0; ++off) {
            const int col = f0 + off;
            int16_t s1 = 0, s2 = 0;
            int16_t consecutive = 0;

            s2 = inGap ? static_cast<int16_t>(Hleft_prev + scoreGapExtension)
                       : static_cast<int16_t>(Hleft_prev + scoreGapStart);

            if (T[static_cast<std::size_t>(col)] == pchar) {
                const int16_t hdiag = (off > 0 && row > 0) ? H[static_cast<std::size_t>(prevRowBase + off - 1)] : 0;
                const int16_t cdiag = (off > 0 && row > 0) ? C[static_cast<std::size_t>(prevRowBase + off - 1)] : 0;
                s1 = static_cast<int16_t>(hdiag + scoreMatch);
                int16_t b = B[static_cast<std::size_t>(col)];
                consecutive = static_cast<int16_t>(cdiag + 1);
                if (consecutive > 1) {
                    const int16_t fb = (col - consecutive + 1 >= 0) ? B[static_cast<std::size_t>(col - consecutive + 1)] : 0;
                    if (b >= bonusBoundary && b > fb) {
                        consecutive = 1;
                    } else {
                        b = std::max({b, static_cast<int16_t>(bonusConsecutive), fb});
                    }
                }
                if (s1 + b < s2) {
                    s1 = static_cast<int16_t>(s1 + B[static_cast<std::size_t>(col)]);
                    consecutive = 0;
                } else {
                    s1 = static_cast<int16_t>(s1 + b);
                }
            }

            C[static_cast<std::size_t>(rowBase + off)] = consecutive;
            inGap = s1 < s2;
            const int16_t score = std::max({s1, s2, static_cast<int16_t>(0)});
            if (row == M - 1 && score > maxScore) {
                maxScore = score;
                maxScorePos = col;
            }
            H[static_cast<std::size_t>(rowBase + off)] = score;
            Hleft_prev = score;
        }
    }

    if (maxScore == 0) return {};

    std::vector<int> positions;
    if (withPositions) {
        positions.reserve(static_cast<std::size_t>(M));
        int i = M - 1;
        int j = maxScorePos - f0;
        bool preferMatch = true;
        while (true) {
            const int I = i * width;
            const int16_t s = H[static_cast<std::size_t>(I + j)];
            const int16_t s1 = (i > 0 && j > 0) ? H[static_cast<std::size_t>((i - 1) * width + j - 1)] : 0;
            const int16_t s2 = (j > 0) ? H[static_cast<std::size_t>(I + j - 1)] : 0;
            if (s > s1 && (s > s2 || (s == s2 && preferMatch))) {
                positions.push_back(minIdx + f0 + j);
                if (i == 0) break;
                --i;
            }
            preferMatch = C[static_cast<std::size_t>(I + j)] > 1 ||
                          (I + width + j + 1 < static_cast<int>(C.size())
                           && C[static_cast<std::size_t>(I + width + j + 1)] > 0);
            --j;
            if (j < 0) break;
        }
        std::reverse(positions.begin(), positions.end());
    }

    return {minIdx + f0, minIdx + maxScorePos + 1, static_cast<int>(maxScore),
            withPositions ? std::move(positions) : std::vector<int>{}};
}

} // namespace

MatchResult exactMatchNaive(std::string_view text,
                            std::string_view pattern,
                            bool caseSensitive,
                            bool withPositions)
{
    if (pattern.empty()) return {0, 0, 0, {}};
    if (isPureAscii(text) && isPureAscii(pattern)) {
        return exactMatchNaiveImpl(std::span<const char>(text.data(), text.size()),
                                   std::span<const char>(pattern.data(), pattern.size()),
                                   caseSensitive, withPositions);
    }
    FuzzyScratch &sc = fuzzyScratch();
    decodeInto(text, sc.decodeText);
    decodeInto(pattern, sc.decodePat);
    return exactMatchNaiveImpl(std::span<const char32_t>(sc.decodeText),
                               std::span<const char32_t>(sc.decodePat),
                               caseSensitive, withPositions);
}

MatchResult fuzzyMatchV2(std::string_view text,
                         std::string_view pattern,
                         bool caseSensitive,
                         bool withPositions)
{
    if (pattern.empty()) return {0, 0, 0, {}};
    FuzzyScratch &sc = fuzzyScratch();
    if (isPureAscii(text) && isPureAscii(pattern)) {
        return fuzzyMatchV2Impl(std::span<const char>(text.data(), text.size()),
                                std::span<const char>(pattern.data(), pattern.size()),
                                caseSensitive, withPositions, sc.T8, sc);
    }
    decodeInto(text, sc.decodeText);
    decodeInto(pattern, sc.decodePat);
    return fuzzyMatchV2Impl(std::span<const char32_t>(sc.decodeText),
                            std::span<const char32_t>(sc.decodePat),
                            caseSensitive, withPositions, sc.T32, sc);
}

} // namespace Search
