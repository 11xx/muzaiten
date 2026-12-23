// Kana and CJK ideographs.

#include "search/fold/FoldEngine.h"

#include <algorithm>
#include <unordered_set>

namespace Search::Fold::Engine {

namespace {

using Reading = std::u16string;

void append(Reading &r, std::u16string_view s)
{
    r.append(s);
}

bool isVowel(char16_t c)
{
    return c == u'a' || c == u'i' || c == u'u' || c == u'e' || c == u'o';
}

bool isKanaUnit(const Unit &u)
{
    return kindOf(u.entry) == Kind::Script && scriptOf(u.entry) == Script::Kana;
}

const KanaInfo &kanaOf(const Unit &u)
{
    return kKana[payloadOf(u.entry)];
}

void combine(const KanaInfo &syllable, const KanaInfo &small, Reading &r)
{
    const std::u16string_view sm = view(small.wapuro);
    const std::u16string_view c = view(syllable.consonant);
    const char16_t v = syllable.vowel;
    if (sm.size() == 1 && sm[0] == v) {
        append(r, view(syllable.wapuro));
        append(r, sm);
        return;
    }
    const bool palatal = c == u"sh" || c == u"ch" || c == u"j";
    if (!sm.empty() && sm[0] == u'y') {
        append(r, c);
        append(r, palatal ? sm.substr(1) : sm);
        return;
    }
    if (sm == u"wa") {
        append(r, c);
        append(r, sm);
        return;
    }
    if (v == u'i') {
        append(r, c);
        if (!palatal) r.push_back(u'y');
        append(r, sm);
        return;
    }
    if (v == u'u') {
        append(r, view(syllable.combine));
        append(r, sm);
        return;
    }
    append(r, c);
    append(r, sm);
}

void geminate(Reading &r)
{
    if (r.empty() || isVowel(r[0]) || r[0] == u'n') return;
    r.insert(r.begin(), r[0] == u'c' ? u't' : r[0]);
}

} // namespace

void foldKana(const Unit *u, Size n, int style, Out &out)
{
    const bool hepburn = style == 2;
    const bool combines = style != 0;
    bool pendingGemination = false;
    const KanaInfo *last = nullptr;
    char16_t lastVowel = 0;
    for (Size k = 0; k < n; ++k) {
        if (!isKanaUnit(u[k])) {
            emitPrimary(u[k], out);
            lastVowel = 0;
            continue;
        }
        const KanaInfo *info = &kanaOf(u[k]);
        const int src = u[k].src;
        switch (info->kind) {
        case KanaKind::None:
        case KanaKind::Dakuten:
        case KanaKind::Handakuten:
        case KanaKind::Long:
            continue;
        case KanaKind::Sokuon:
            pendingGemination = true;
            continue;
        case KanaKind::Iteration:
        case KanaKind::VoicedIteration:
            if (style == 0) {
                out.put(info->hira, u[k].src);
                lastVowel = 0;
                continue;
            }
            if (!last) continue;
            info = info->kind == KanaKind::Iteration || !last->voiced ? last : &kKana[last->voiced];
            break;
        default:
            break;
        }
        if (k + 1 < n && isKanaUnit(u[k + 1])) {
            const KanaKind mark = kanaOf(u[k + 1]).kind;
            if (mark == KanaKind::Dakuten || mark == KanaKind::Handakuten) {
                const std::uint16_t id = mark == KanaKind::Dakuten ? info->voiced : info->semivoiced;
                if (id) info = &kKana[id];
                ++k;
            }
        }
        Reading reading;
        bool combined = false;
        if (combines && info->kind == KanaKind::Syllable && info->vowel && k + 1 < n && isKanaUnit(u[k + 1])
            && kanaOf(u[k + 1]).kind == KanaKind::Small) {
            combine(*info, kanaOf(u[k + 1]), reading);
            combined = true;
            ++k;
        } else {
            append(reading, view(hepburn ? info->hepburn : info->wapuro));
        }
        if (pendingGemination) {
            geminate(reading);
            pendingGemination = false;
        }
        last = info;
        if (hepburn && !combined && info->kind == KanaKind::Syllable && info->consonant.len == 0
            && reading.size() == 1 && lastVowel != 0) {
            const char16_t v = reading[0];
            if ((v == lastVowel && v != u'i') || (lastVowel == u'o' && v == u'u')) continue;
        }
        out.put(std::u16string_view(reading), src);
        lastVowel = !reading.empty() && isVowel(reading.back()) ? reading.back() : char16_t(0);
    }
}

namespace {

bool isIterationMark(char32_t cp)
{
    return cp == 0x3005 || cp == 0x303B;
}

bool isHanEntry(std::uint32_t e)
{
    return scriptOf(e) == Script::Han && !(kindOf(e) == Kind::Script);
}

std::uint16_t pinyinOf(char32_t cp)
{
    if (cp >= 0x3400 && cp < 0xA000) return kHanPinyinBmp[cp - 0x3400];
    if (cp < 0x10000) return 0;
    const HanAstralPinyin *end = kHanPinyinAstral + kHanPinyinAstralCount;
    const HanAstralPinyin *it = std::lower_bound(kHanPinyinAstral, end, cp,
                                                 [](const HanAstralPinyin &h, char32_t c) { return h.cp < c; });
    return it != end && it->cp == cp ? it->pinyin : std::uint16_t(0);
}

const HanReadingList *readingsOf(char32_t cp)
{
    const HanReadingList *end = kHanReadingLists + kHanReadingListCount;
    const HanReadingList *it = std::lower_bound(kHanReadingLists, end, cp,
                                                [](const HanReadingList &h, char32_t c) { return h.cp < c; });
    return it != end && it->cp == cp ? it : nullptr;
}

void emitSurface(char32_t cp, int src, Out &out)
{
    emitPrimary({cp, entryFor(cp), src}, out);
}

const Word *longestWord(const Word *words, std::size_t count, int longest, std::u16string_view keys, Size j,
                        Size &length)
{
    for (Size len = std::min<Size>(longest, static_cast<Size>(keys.size()) - j); len >= 1; --len) {
        if (const Word *w = findWord(words, count,
                                     keys.substr(static_cast<std::size_t>(j), static_cast<std::size_t>(len)))) {
            length = len;
            return w;
        }
    }
    return nullptr;
}

char32_t simplifiedHan(char32_t cp)
{
    const std::uint32_t entry = entryFor(cp);
    if (kindOf(entry) == Kind::Char) return payloadOf(entry);
    if (kindOf(entry) == Kind::Pool) {
        const std::u16string_view form(kPool + payloadOf(entry), lengthOf(entry));
        if (form.size() == 1) return form[0];
        if (form.size() == 2 && isHighSurrogate(form[0]) && isLowSurrogate(form[1])) {
            return surrogateToUcs4(form[0], form[1]);
        }
    }
    return cp;
}

struct WordSegment { const Word *word; Size first; Size length; };
using WordSegments = std::vector<WordSegment>;

const Word *longestChineseWord(const Word *words, std::size_t count, int longest, std::u16string_view keys,
                               const std::vector<Size> &offsets, Size first,
                               Size &length)
{
    const Size available = static_cast<Size>(offsets.size()) - 1 - first;
    for (Size chars = std::min<Size>(longest, available); chars >= 1; --chars) {
        const Size start = offsets[static_cast<std::size_t>(first)];
        const Size end = offsets[static_cast<std::size_t>(first + chars)];
        if (const Word *word = findWord(words, count,
                                        keys.substr(static_cast<std::size_t>(start),
                                                    static_cast<std::size_t>(end - start)))) {
            length = chars;
            return word;
        }
    }
    return nullptr;
}

WordSegments segmentChineseForward(const Word *words, std::size_t count, int longest, std::u16string_view keys,
                                   const std::vector<Size> &offsets)
{
    WordSegments segments;
    for (Size first = 0; first < static_cast<Size>(offsets.size()) - 1;) {
        Size length = 0;
        if (const Word *word = longestChineseWord(words, count, longest, keys, offsets, first, length)) {
            segments.push_back({word, first, length});
            first += length;
        } else {
            segments.push_back({nullptr, first, 1});
            ++first;
        }
    }
    return segments;
}

WordSegments segmentChineseBackward(const Word *words, std::size_t count, int longest, std::u16string_view keys,
                                    const std::vector<Size> &offsets)
{
    WordSegments segments;
    for (Size end = static_cast<Size>(offsets.size()) - 1; end > 0;) {
        const Size available = std::min<Size>(longest, end);
        const Word *match = nullptr;
        Size length = 0;
        for (Size chars = available; chars >= 1; --chars) {
            const Size start = offsets[static_cast<std::size_t>(end - chars)];
            const Size finish = offsets[static_cast<std::size_t>(end)];
            if ((match = findWord(words, count,
                                  keys.substr(static_cast<std::size_t>(start),
                                              static_cast<std::size_t>(finish - start))))) {
                length = chars;
                break;
            }
        }
        if (match) {
            segments.push_back({match, end - length, length});
            end -= length;
        } else {
            segments.push_back({nullptr, end - 1, 1});
            --end;
        }
    }
    std::reverse(segments.begin(), segments.end());
    return segments;
}

Size singleCharacterCount(const WordSegments &segments)
{
    return std::count_if(segments.cbegin(), segments.cend(), [](const WordSegment &segment) {
        return segment.length == 1;
    });
}

constexpr std::u16string_view kChineseFunctionWords = u"的了着著地得都也和就在是不很还又才把被给让从向对与跟为以而并或吗呢吧啊么过";

Size functionWordCount(const WordSegments &segments, std::u16string_view keys,
                       const std::vector<Size> &offsets)
{
    Size count = 0;
    for (const WordSegment &segment : segments) {
        if (segment.length != 1) continue;
        const Size first = offsets[static_cast<std::size_t>(segment.first)];
        if (offsets[static_cast<std::size_t>(segment.first + 1)] - first == 1
            && kChineseFunctionWords.find(keys[static_cast<std::size_t>(first)]) != std::u16string_view::npos) {
            ++count;
        }
    }
    return count;
}

struct SpanOption {
    bool useForward = false;
    std::vector<std::uint8_t> choices;
};

Size segmentEnd(const WordSegment &segment)
{
    return segment.first + segment.length;
}

bool sameSegment(const WordSegment &a, const WordSegment &b)
{
    return a.first == b.first && a.length == b.length;
}

struct SpanRadixMeta {
    std::vector<int> radices;
    std::vector<bool> isWord;
};

SpanRadixMeta spanRadices(const WordSegment *segments, Size count, const char32_t *cps)
{
    SpanRadixMeta meta;
    for (Size i = 0; i < count; ++i) {
        const WordSegment &segment = segments[i];
        if (segment.word) {
            if (segment.word->alternate.len) {
                meta.radices.push_back(2);
                meta.isWord.push_back(true);
            }
        } else if (const HanReadingList *readings = readingsOf(cps[segment.first])) {
            meta.radices.push_back(int(readings->count));
            meta.isWord.push_back(false);
        }
    }
    return meta;
}

template<typename Sink>
void emitUniformSpanChoices(const SpanRadixMeta &meta, Sink &&sink)
{
    const auto &radices = meta.radices;
    std::vector<std::uint8_t> choice(radices.size(), 0);
    if (!sink(choice)) return;
    if (radices.empty()) return;

    int maxRadix = 1;
    for (std::size_t at = 0; at < radices.size(); ++at) {
        maxRadix = std::max(maxRadix, radices[at]);
    }
    for (int k = 1; k < maxRadix; ++k) {
        for (std::size_t at = 0; at < radices.size(); ++at) {
            choice[at] = std::uint8_t(k < radices[at] ? k : 0);
        }
        if (!sink(choice)) return;
    }
}

template<typename Sink>
void emitWeightedSpanChoices(const std::vector<int> &radices, int maxAttempts, Sink &&sink)
{
    if (radices.empty() || maxAttempts <= 0) return;
    int attempts = 0;
    bool keepGoing = true;
    std::vector<std::uint8_t> choice(radices.size(), 0);
    const auto visit = [&](const auto &self, std::size_t at, int remaining) -> void {
        if (!keepGoing || attempts >= maxAttempts) return;
        if (at == radices.size()) {
            if (remaining == 0) {
                ++attempts;
                keepGoing = sink(choice);
            }
            return;
        }
        if (remaining > 0) {
            for (int reading = 1; reading < radices[at] && keepGoing && attempts < maxAttempts; ++reading) {
                choice[at] = std::uint8_t(reading);
                self(self, at + 1, remaining - 1);
            }
        }
        choice[at] = 0;
        self(self, at + 1, remaining);
    };
    for (int weight = 1; weight <= static_cast<int>(radices.size()) && keepGoing && attempts < maxAttempts; ++weight) {
        std::fill(choice.begin(), choice.end(), std::uint8_t(0));
        visit(visit, 0, weight);
    }
}

void emitChineseSegment(const WordSegment &segment, const Unit *u, const char32_t *cps, int choice, Out &out)
{
    if (segment.word) {
        Size m = 0;
        const std::u16string_view reading = view(choice ? segment.word->alternate : segment.word->value);
        std::size_t pos = 0;
        for (;;) {
            const std::size_t next = reading.find(u' ', pos);
            const std::u16string_view syllable = next == std::u16string_view::npos
                ? reading.substr(pos)
                : reading.substr(pos, next - pos);
            out.put(syllable, u[segment.first + std::min(m, segment.length - 1)].src);
            ++m;
            if (next == std::u16string_view::npos) break;
            pos = next + 1;
        }
        return;
    }
    const Size j = segment.first;
    const HanReadingList *readings = readingsOf(cps[j]);
    const std::uint16_t fallback = readings ? kHanReadingIds[readings->offset + static_cast<std::uint32_t>(choice)] : pinyinOf(cps[j]);
    if (fallback) out.put(kPinyin[fallback], u[j].src);
    else emitSurface(cps[j], u[j].src, out);
}

void emitChineseSpan(const WordSegment *segments, Size count, const Unit *u, const char32_t *cps,
                     const std::vector<std::uint8_t> &choices, Out &out)
{
    std::size_t pos = 0;
    for (Size i = 0; i < count; ++i) {
        const WordSegment &segment = segments[i];
        int choice = 0;
        if ((segment.word && segment.word->alternate.len)
            || (!segment.word && readingsOf(cps[segment.first]))) {
            choice = choices[pos++];
        }
        emitChineseSegment(segment, u, cps, choice, out);
    }
}

std::u16string renderChineseSpan(const WordSegment *segments, Size count, const Unit *u, const char32_t *cps,
                                 const std::vector<std::uint8_t> &choices)
{
    Out probe(false, count * 8);
    emitChineseSpan(segments, count, u, cps, choices, probe);
    return probe.take().first;
}

} // namespace

void foldHan(const Unit *u, Size n, int style, int variant, const Context &ctx, Out &out)
{
    std::vector<char32_t> cps(static_cast<std::size_t>(n));
    std::u16string keys(static_cast<std::size_t>(n), u'\0');
    const bool chineseReading = style >= 3;
    std::u16string chineseKeys;
    std::vector<Size> chineseOffsets;
    if (chineseReading) chineseOffsets.resize(static_cast<std::size_t>(n + 1));
    for (Size k = 0; k < n; ++k) {
        char32_t cp = u[k].cp;
        if (style != 0 && isIterationMark(cp)) {
            if (k > 0) cp = cps[static_cast<std::size_t>(k - 1)];
            else if (ctx.before != 0 && isHanEntry(entryFor(ctx.before))) cp = ctx.before;
        }
        cps[static_cast<std::size_t>(k)] = cp;
        keys[static_cast<std::size_t>(k)] = cp < 0x10000 ? char16_t(cp) : char16_t(0xFFFF);
        if (chineseReading) {
            chineseOffsets[static_cast<std::size_t>(k)] = static_cast<Size>(chineseKeys.size());
            const char32_t simplified = simplifiedHan(cp);
            if (simplified < 0x10000) {
                chineseKeys.push_back(char16_t(simplified));
            } else {
                chineseKeys.push_back(highSurrogate(simplified));
                chineseKeys.push_back(lowSurrogate(simplified));
            }
        }
    }
    if (chineseReading) chineseOffsets[static_cast<std::size_t>(n)] = static_cast<Size>(chineseKeys.size());
    const std::u16string_view keyView(keys);
    const std::u16string_view chineseKeyView(chineseKeys);

    if (style == 0) {
        for (Size k = 0; k < n; ++k) {
            if (isIterationMark(cps[static_cast<std::size_t>(k)])) out.put(u'々', u[k].src);
            else emitSurface(cps[static_cast<std::size_t>(k)], u[k].src, out);
        }
        return;
    }
    if (chineseReading) {
        const WordSegments forward = segmentChineseForward(kChineseWords, kChineseWordCount,
                                                           kChineseLongest, chineseKeyView, chineseOffsets);
        const WordSegments backward = segmentChineseBackward(kChineseWords, kChineseWordCount,
                                                             kChineseLongest, chineseKeyView, chineseOffsets);
        const Size forwardSingles = singleCharacterCount(forward);
        const Size backwardSingles = singleCharacterCount(backward);
        const Size forwardFunctions = functionWordCount(forward, chineseKeyView, chineseOffsets);
        const Size backwardFunctions = functionWordCount(backward, chineseKeyView, chineseOffsets);
        const bool tied = forward.size() == backward.size()
            && forwardSingles == backwardSingles
            && forwardFunctions == backwardFunctions;
        const bool chooseForward = forward.size() < backward.size()
            || (forward.size() == backward.size()
                && (forwardSingles < backwardSingles
                    || (forwardSingles == backwardSingles && forwardFunctions > backwardFunctions)));

        const auto emitSegmentWithPlan = [&](const WordSegment &segment) {
            int choice = 0;
            if (segment.word) {
                if (segment.word->alternate.len && ctx.pinyin) {
                    ctx.pinyin->position(2, u[segment.first].src);
                    if (!ctx.pinyin->counting) choice = ctx.pinyin->choice(variant);
                }
            } else if (const HanReadingList *readings = readingsOf(cps[static_cast<std::size_t>(segment.first)]);
                       readings && ctx.pinyin) {
                ctx.pinyin->position(readings->count, u[segment.first].src);
                if (!ctx.pinyin->counting) choice = ctx.pinyin->choice(variant);
            }
            if (!ctx.pinyin || !ctx.pinyin->counting) {
                emitChineseSegment(segment, u, cps.data(), choice, out);
            }
        };

        if (!tied) {
            const WordSegments &segments = chooseForward ? forward : backward;
            for (const WordSegment &segment : segments) emitSegmentWithPlan(segment);
            return;
        }

        if (!ctx.pinyin || !ctx.pinyin->expandTied) {
            if (ctx.pinyin && ctx.pinyin->counting && !ctx.pinyin->hasTiedSpan) {
                for (std::size_t i = 0; i < backward.size(); ++i) {
                    if (!sameSegment(forward[i], backward[i])) {
                        ctx.pinyin->hasTiedSpan = true;
                        break;
                    }
                }
            }
            for (const WordSegment &segment : backward) emitSegmentWithPlan(segment);
            return;
        }

        constexpr std::size_t kMaxDistinctSpanOptions = 64;
        constexpr int kMaxWeightedAttemptsPerSide = 256;
        for (std::size_t fi = 0, bi = 0; fi < forward.size() && bi < backward.size();) {
            if (sameSegment(forward[fi], backward[bi])) {
                emitSegmentWithPlan(backward[bi]);
                ++fi;
                ++bi;
                continue;
            }
            std::size_t fEnd = fi + 1;
            std::size_t bEnd = bi + 1;
            while (segmentEnd(forward[fEnd - 1]) != segmentEnd(backward[bEnd - 1])) {
                if (segmentEnd(forward[fEnd - 1]) < segmentEnd(backward[bEnd - 1])) ++fEnd;
                else ++bEnd;
            }
            const SpanRadixMeta bMeta = spanRadices(backward.data() + bi, static_cast<Size>(bEnd - bi), cps.data());
            const SpanRadixMeta fMeta = spanRadices(forward.data() + fi, static_cast<Size>(fEnd - fi), cps.data());
            std::vector<SpanOption> options;
            std::unordered_set<std::u16string> seen;
            bool forwardAdded = false;
            const auto addOption = [&](bool useForward, const std::vector<std::uint8_t> &choice) -> bool {
                if (options.size() >= kMaxDistinctSpanOptions) return false;
                const WordSegment *segs = useForward ? forward.data() + fi : backward.data() + bi;
                const Size segCount = static_cast<Size>(useForward ? (fEnd - fi) : (bEnd - bi));
                std::u16string rendered = renderChineseSpan(segs, segCount, u, cps.data(), choice);
                if (seen.insert(std::move(rendered)).second) {
                    options.push_back({useForward, choice});
                    if (useForward) forwardAdded = true;
                }
                return options.size() < kMaxDistinctSpanOptions;
            };
            emitUniformSpanChoices(bMeta, [&](const auto &c) { return addOption(false, c); });
            emitWeightedSpanChoices(bMeta.radices, kMaxWeightedAttemptsPerSide,
                                    [&](const auto &c) { return addOption(false, c); });
            const int primaryCount = int(options.size());
            if (options.size() < kMaxDistinctSpanOptions) {
                emitUniformSpanChoices(fMeta, [&](const auto &c) { return addOption(true, c); });
            }
            if (options.size() < kMaxDistinctSpanOptions) {
                emitWeightedSpanChoices(fMeta.radices, kMaxWeightedAttemptsPerSide,
                                        [&](const auto &c) { return addOption(true, c); });
            }
            if (!forwardAdded) {
                for (std::size_t k = bi; k < bEnd; ++k) emitSegmentWithPlan(backward[k]);
            } else {
                int pick = 0;
                ctx.pinyin->position(int(options.size()), u[backward[bi].first].src, primaryCount);
                if (!ctx.pinyin->counting) pick = ctx.pinyin->choice(variant);
                if (!ctx.pinyin->counting) {
                    const SpanOption &selected = options[static_cast<std::size_t>(pick)];
                    const WordSegment *segs = selected.useForward ? forward.data() + fi : backward.data() + bi;
                    const Size segCount = static_cast<Size>(selected.useForward ? (fEnd - fi) : (bEnd - bi));
                    emitChineseSpan(segs, segCount, u, cps.data(), selected.choices, out);
                }
            }
            fi = fEnd;
            bi = bEnd;
        }
        return;
    }
    const int kanaStyle = style;
    for (Size j = 0; j < n;) {
        Size len = 0;
        if (const Word *w = longestWord(kJapaneseWords, kJapaneseWordCount, kJapaneseLongest, keyView, j, len)) {
            const std::u16string_view reading = view(w->value);
            const Size count = static_cast<Size>(reading.size());
            Units kana;
            kana.reserve(static_cast<std::size_t>(count));
            for (Size r = 0; r < count; ++r) {
                const char32_t cp = reading[static_cast<std::size_t>(r)];
                kana.push_back({cp, entryFor(cp), u[j + ((2 * r + 1) * len) / (2 * count)].src});
            }
            foldKana(kana.data(), static_cast<Size>(kana.size()), kanaStyle, out);
            j += len;
            continue;
        }
        emitSurface(cps[static_cast<std::size_t>(j)], u[j].src, out);
        ++j;
    }
}

} // namespace Search::Fold::Engine
