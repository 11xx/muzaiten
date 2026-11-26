// Kana and CJK ideographs.
//
// The primary fold reads every kana on its own (ティ tei, きゃ kiya), keeps
// iteration marks as written (katakana ヽ ヾ as hiragana ゝ ゞ), doubles the consonant after a sokuon and drops
// ー. It is compositional, so a kana query folds to a substring of the fold
// of any text containing it (テ in ティ, ゃく in きゃく). Two alternates read
// as searchers spell: style 1 is wapuro, where a syllable and a following
// small vowel make one mora the way loanwords spell it (ティ ti, ファ fa, シェ
// she, きゃ kya) and iteration marks repeat the kana before them
// (とうきょう toukyou); style 2 is Hepburn with long vowels collapsed (tokyo).
//
// Ideographs keep their surface form in the primary fold (traditional forms
// folded to simplified, compiled into the entry; 々 and 〻 as 々). Alternate
// readings expand 々 and give the Japanese seed dictionary's readings in
// wapuro (style 1) and Hepburn (style 2), romanized as kana, then toneless
// pinyin (style 3 and its variant axis). Each polyphonic word span or
// unmatched character chooses its own reading; word spans suppress their
// characters' readings.

#include "search/fold/FoldEngine.h"

#include <QSet>

#include <algorithm>

namespace Search::Fold::Engine {

namespace {

using Reading = QVarLengthArray<char16_t, 16>;

void append(Reading &r, QStringView s)
{
    r.append(s.utf16(), s.size());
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

// The mora a syllable and a following small kana read as together.
void combine(const KanaInfo &syllable, const KanaInfo &small, Reading &r)
{
    const QStringView sm = view(small.wapuro);
    const QStringView c = view(syllable.consonant);
    const char16_t v = syllable.vowel;
    if (sm.size() == 1 && sm[0] == v) {  // a small vowel repeating the syllable's lengthens it
        append(r, view(syllable.wapuro));
        append(r, sm);
        return;
    }
    const bool palatal = c == u"sh" || c == u"ch" || c == u"j";
    if (sm.startsWith(u'y')) {           // きゃ kya, しゃ sha, ふゅ fyu, てゅ tyu
        append(r, c);
        append(r, palatal ? sm.mid(1) : sm);
        return;
    }
    if (sm == u"wa") {                   // くゎ kwa
        append(r, c);
        append(r, sm);
        return;
    }
    if (v == u'i') {                     // しぇ she, きぇ kye, いぇ ye
        append(r, c);
        if (!palatal) r.append(u'y');
        append(r, sm);
        return;
    }
    if (v == u'u') {                     // ファ fa, ウィ wi, クァ kwa, ツァ tsa
        append(r, view(syllable.combine));
        append(r, sm);
        return;
    }
    append(r, c);                        // ティ ti, トゥ tu
    append(r, sm);
}

void geminate(Reading &r)
{
    if (r.isEmpty() || isVowel(r[0]) || r[0] == u'n') return;
    r.insert(r.begin(), r[0] == u'c' ? u't' : r[0]);
}

} // namespace

void foldKana(const Unit *u, qsizetype n, int style, Out &out)
{
    const bool hepburn = style == 2;
    const bool combines = style != 0;
    bool pendingGemination = false;
    const KanaInfo *last = nullptr;
    char16_t lastVowel = 0;
    for (qsizetype k = 0; k < n; ++k) {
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
                // As written, like the query that types it, in one form for
                // hiragana and katakana (ヽ as ゝ).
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
        out.put(QStringView(reading.data(), reading.size()), src);
        lastVowel = !reading.isEmpty() && isVowel(reading.back()) ? reading.back() : char16_t(0);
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

// Longest dictionary word starting at `j`, or nullptr. `keys` holds the run's
// code units with astral ideographs replaced by a non-character, so offsets
// in it are unit offsets.
const Word *longestWord(const Word *words, std::size_t count, int longest, QStringView keys, qsizetype j,
                        qsizetype &length)
{
    for (qsizetype len = std::min<qsizetype>(longest, keys.size() - j); len >= 1; --len) {
        if (const Word *w = findWord(words, count, keys.mid(j, len))) {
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
        const QStringView form(kPool + payloadOf(entry), qsizetype(lengthOf(entry)));
        if (form.size() == 1) return form[0].unicode();
        if (form.size() == 2 && QChar::isHighSurrogate(form[0].unicode())
            && QChar::isLowSurrogate(form[1].unicode())) {
            return QChar::surrogateToUcs4(form[0], form[1]);
        }
    }
    return cp;
}

struct WordSegment { const Word *word; qsizetype first; qsizetype length; };
using WordSegments = QVarLengthArray<WordSegment, 32>;

const Word *longestChineseWord(const Word *words, std::size_t count, int longest, QStringView keys,
                               const QVarLengthArray<qsizetype, 32> &offsets, qsizetype first,
                               qsizetype &length)
{
    const qsizetype available = offsets.size() - 1 - first;
    for (qsizetype chars = std::min<qsizetype>(longest, available); chars >= 1; --chars) {
        const qsizetype start = offsets[first];
        const qsizetype end = offsets[first + chars];
        if (const Word *word = findWord(words, count, keys.mid(start, end - start))) {
            length = chars;
            return word;
        }
    }
    return nullptr;
}

WordSegments segmentChineseForward(const Word *words, std::size_t count, int longest, QStringView keys,
                                   const QVarLengthArray<qsizetype, 32> &offsets)
{
    WordSegments segments;
    for (qsizetype first = 0; first < offsets.size() - 1;) {
        qsizetype length = 0;
        if (const Word *word = longestChineseWord(words, count, longest, keys, offsets, first, length)) {
            segments.append({word, first, length});
            first += length;
        } else {
            segments.append({nullptr, first, 1});
            ++first;
        }
    }
    return segments;
}

WordSegments segmentChineseBackward(const Word *words, std::size_t count, int longest, QStringView keys,
                                    const QVarLengthArray<qsizetype, 32> &offsets)
{
    WordSegments segments;
    for (qsizetype end = offsets.size() - 1; end > 0;) {
        const qsizetype available = std::min<qsizetype>(longest, end);
        const Word *match = nullptr;
        qsizetype length = 0;
        for (qsizetype chars = available; chars >= 1; --chars) {
            const qsizetype start = offsets[end - chars];
            const qsizetype finish = offsets[end];
            if ((match = findWord(words, count, keys.mid(start, finish - start)))) {
                length = chars;
                break;
            }
        }
        if (match) {
            segments.append({match, end - length, length});
            end -= length;
        } else {
            segments.append({nullptr, end - 1, 1});
            --end;
        }
    }
    std::reverse(segments.begin(), segments.end());
    return segments;
}

qsizetype singleCharacterCount(const WordSegments &segments)
{
    return std::count_if(segments.cbegin(), segments.cend(), [](const WordSegment &segment) {
        return segment.length == 1;
    });
}

// Function words commonly stand alone beside longer lexical words. Prefer a
// segmentation that leaves those words single when all larger counts tie.
constexpr QStringView kChineseFunctionWords = u"的了着著地得都也和就在是不很还又才把被给让从向对与跟为以而并或吗呢吧啊么过";

qsizetype functionWordCount(const WordSegments &segments, QStringView keys,
                            const QVarLengthArray<qsizetype, 32> &offsets)
{
    qsizetype count = 0;
    for (const WordSegment &segment : segments) {
        if (segment.length != 1) continue;
        const qsizetype first = offsets[segment.first];
        if (offsets[segment.first + 1] - first == 1
            && kChineseFunctionWords.contains(keys[first])) ++count;
    }
    return count;
}

struct SpanOption {
    bool useForward = false;
    QVarLengthArray<std::uint8_t, 8> choices;
};

qsizetype segmentEnd(const WordSegment &segment)
{
    return segment.first + segment.length;
}

bool sameSegment(const WordSegment &a, const WordSegment &b)
{
    return a.first == b.first && a.length == b.length;
}

struct SpanRadixMeta {
    QVarLengthArray<int, 8> radices;
    QVarLengthArray<bool, 8> isWord;
};

SpanRadixMeta spanRadices(const WordSegment *segments, qsizetype count, const char32_t *cps)
{
    SpanRadixMeta meta;
    for (qsizetype i = 0; i < count; ++i) {
        const WordSegment &segment = segments[i];
        if (segment.word) {
            if (segment.word->alternate.len) {
                meta.radices.append(2);
                meta.isWord.append(true);
            }
        } else if (const HanReadingList *readings = readingsOf(cps[segment.first])) {
            meta.radices.append(int(readings->count));
            meta.isWord.append(false);
        }
    }
    return meta;
}

template<typename Sink>
void emitUniformSpanChoices(const SpanRadixMeta &meta, Sink &&sink)
{
    const auto &radices = meta.radices;
    QVarLengthArray<std::uint8_t, 8> choice(radices.size(), 0);
    if (!sink(choice)) return;
    if (radices.isEmpty()) return;

    int maxRadix = 1;
    bool hasWord = false;
    bool hasSingle = false;
    for (qsizetype at = 0; at < radices.size(); ++at) {
        maxRadix = std::max(maxRadix, radices[at]);
        if (meta.isWord[at]) hasWord = true;
        else hasSingle = true;
    }
    for (int k = 1; k < maxRadix; ++k) {
        for (qsizetype at = 0; at < radices.size(); ++at) {
            choice[at] = std::uint8_t(k < radices[at] ? k : 0);
        }
        if (!sink(choice)) return;
    }
    if (hasWord && hasSingle) {
        for (const bool altWords : {true, false}) {
            for (qsizetype at = 0; at < radices.size(); ++at) {
                choice[at] = std::uint8_t(meta.isWord[at] == altWords && radices[at] > 1 ? 1 : 0);
            }
            if (!sink(choice)) return;
        }
    }
}

template<typename Sink>
void emitWeightedSpanChoices(const QVarLengthArray<int, 8> &radices, int maxAttempts, Sink &&sink)
{
    if (radices.isEmpty() || maxAttempts <= 0) return;
    int attempts = 0;
    bool keepGoing = true;
    QVarLengthArray<std::uint8_t, 8> choice(radices.size(), 0);
    const auto visit = [&](const auto &self, qsizetype at, int remaining) -> void {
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
    for (int weight = 1; weight <= radices.size() && keepGoing && attempts < maxAttempts; ++weight) {
        std::fill(choice.begin(), choice.end(), std::uint8_t(0));
        visit(visit, 0, weight);
    }
}

void emitChineseSegment(const WordSegment &segment, const Unit *u, const char32_t *cps, int choice, Out &out)
{
    if (segment.word) {
        qsizetype m = 0;
        const Str reading = choice ? segment.word->alternate : segment.word->value;
        for (const QStringView syllable : view(reading).tokenize(u' ')) {
            out.put(syllable, u[segment.first + std::min(m, segment.length - 1)].src);
            ++m;
        }
        return;
    }
    const qsizetype j = segment.first;
    const HanReadingList *readings = readingsOf(cps[j]);
    const std::uint16_t fallback = readings ? kHanReadingIds[readings->offset + choice] : pinyinOf(cps[j]);
    if (fallback) out.put(kPinyin[fallback], u[j].src);
    else emitSurface(cps[j], u[j].src, out);
}

void emitChineseSpan(const WordSegment *segments, qsizetype count, const Unit *u, const char32_t *cps,
                     const QVarLengthArray<std::uint8_t, 8> &choices, Out &out)
{
    qsizetype pos = 0;
    for (qsizetype i = 0; i < count; ++i) {
        const WordSegment &segment = segments[i];
        int choice = 0;
        if ((segment.word && segment.word->alternate.len)
            || (!segment.word && readingsOf(cps[segment.first]))) {
            choice = choices[pos++];
        }
        emitChineseSegment(segment, u, cps, choice, out);
    }
}

QString renderChineseSpan(const WordSegment *segments, qsizetype count, const Unit *u, const char32_t *cps,
                          const QVarLengthArray<std::uint8_t, 8> &choices)
{
    Out probe(false, count * 8);
    emitChineseSpan(segments, count, u, cps, choices, probe);
    return probe.take().first;
}

} // namespace

void foldHan(const Unit *u, qsizetype n, int style, int variant, const Context &ctx, Out &out)
{
    // Outside the primary fold, iteration marks repeat the ideograph before them.
    QVarLengthArray<char32_t, 32> cps(n);
    QVarLengthArray<char16_t, 32> keys(n);
    const bool chineseReading = style >= 3;
    QVarLengthArray<char16_t, 32> chineseKeys;
    QVarLengthArray<qsizetype, 32> chineseOffsets;
    if (chineseReading) chineseOffsets.resize(n + 1);
    for (qsizetype k = 0; k < n; ++k) {
        char32_t cp = u[k].cp;
        if (style != 0 && isIterationMark(cp)) {
            if (k > 0) cp = cps[k - 1];
            else if (ctx.before != 0 && isHanEntry(entryFor(ctx.before))) cp = ctx.before;
        }
        cps[k] = cp;
        keys[k] = cp < 0x10000 ? char16_t(cp) : char16_t(0xFFFF);
        if (chineseReading) {
            chineseOffsets[k] = chineseKeys.size();
            const char32_t simplified = simplifiedHan(cp);
            if (simplified < 0x10000) {
                chineseKeys.append(char16_t(simplified));
            } else {
                chineseKeys.append(QChar::highSurrogate(simplified));
                chineseKeys.append(QChar::lowSurrogate(simplified));
            }
        }
    }
    if (chineseReading) chineseOffsets[n] = chineseKeys.size();
    const QStringView keyView(keys.data(), n);
    const QStringView chineseKeyView(chineseReading ? chineseKeys.data() : nullptr,
                                     chineseReading ? chineseKeys.size() : 0);

    if (style == 0) {
        for (qsizetype k = 0; k < n; ++k) {
            if (isIterationMark(cps[k])) out.put(u'々', u[k].src);  // 〻 as 々
            else emitSurface(cps[k], u[k].src, out);
        }
        return;
    }
    if (chineseReading) {
        const WordSegments forward = segmentChineseForward(kChineseWords, kChineseWordCount,
                                                           kChineseLongest, chineseKeyView, chineseOffsets);
        const WordSegments backward = segmentChineseBackward(kChineseWords, kChineseWordCount,
                                                             kChineseLongest, chineseKeyView, chineseOffsets);
        const qsizetype forwardSingles = singleCharacterCount(forward);
        const qsizetype backwardSingles = singleCharacterCount(backward);
        const qsizetype forwardFunctions = functionWordCount(forward, chineseKeyView, chineseOffsets);
        const qsizetype backwardFunctions = functionWordCount(backward, chineseKeyView, chineseOffsets);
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
            } else if (const HanReadingList *readings = readingsOf(cps[segment.first]); readings && ctx.pinyin) {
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

        // Tied bidirectional paths keep backward matching primary while spending
        // the full global pinyin cap (64) on distinct readings, preserving uniform
        // forms from both segmentations before filling remaining combinations.
        constexpr qsizetype kMaxDistinctSpanOptions = 64;
        constexpr int kMaxWeightedAttemptsPerSide = 256;
        for (qsizetype fi = 0, bi = 0; fi < forward.size() && bi < backward.size();) {
            if (sameSegment(forward[fi], backward[bi])) {
                emitSegmentWithPlan(backward[bi]);
                ++fi;
                ++bi;
                continue;
            }
            qsizetype fEnd = fi + 1;
            qsizetype bEnd = bi + 1;
            while (segmentEnd(forward[fEnd - 1]) != segmentEnd(backward[bEnd - 1])) {
                if (segmentEnd(forward[fEnd - 1]) < segmentEnd(backward[bEnd - 1])) ++fEnd;
                else ++bEnd;
            }
            const SpanRadixMeta bMeta = spanRadices(backward.data() + bi, bEnd - bi, cps.data());
            const SpanRadixMeta fMeta = spanRadices(forward.data() + fi, fEnd - fi, cps.data());
            QVarLengthArray<SpanOption, 8> options;
            QSet<QString> seen;
            bool forwardAdded = false;
            const auto addOption = [&](bool useForward, const QVarLengthArray<std::uint8_t, 8> &choice) -> bool {
                if (options.size() >= kMaxDistinctSpanOptions) return false;
                const WordSegment *segs = useForward ? forward.data() + fi : backward.data() + bi;
                const qsizetype segCount = useForward ? (fEnd - fi) : (bEnd - bi);
                QString rendered = renderChineseSpan(segs, segCount, u, cps.data(), choice);
                if (!seen.contains(rendered)) {
                    seen.insert(std::move(rendered));
                    options.append({useForward, choice});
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
            if (!forwardAdded && options.size() < kMaxDistinctSpanOptions) {
                for (qsizetype k = bi; k < bEnd; ++k) emitSegmentWithPlan(backward[k]);
            } else {
                int pick = 0;
                if (ctx.pinyin) {
                    ctx.pinyin->position(int(options.size()), u[backward[bi].first].src, primaryCount);
                    if (!ctx.pinyin->counting) pick = ctx.pinyin->choice(variant);
                }
                if (!ctx.pinyin || !ctx.pinyin->counting) {
                    const SpanOption &selected = options[pick];
                    const WordSegment *segs = selected.useForward ? forward.data() + fi : backward.data() + bi;
                    const qsizetype segCount = selected.useForward ? (fEnd - fi) : (bEnd - bi);
                    emitChineseSpan(segs, segCount, u, cps.data(), selected.choices, out);
                }
            }
            fi = fEnd;
            bi = bEnd;
        }
        return;
    }
    // Styles 1 and 2: Japanese readings, romanized in wapuro (1) or Hepburn (2).
    const int kanaStyle = style;
    for (qsizetype j = 0; j < n;) {
        qsizetype len = 0;
        if (const Word *w = longestWord(kJapaneseWords, kJapaneseWordCount, kJapaneseLongest, keyView, j, len)) {
            const QStringView reading = view(w->value);
            const qsizetype count = reading.size();
            Units kana;
            for (qsizetype r = 0; r < count; ++r) {
                const char32_t cp = reading[r].unicode();
                kana.append({cp, entryFor(cp), u[j + ((2 * r + 1) * len) / (2 * count)].src});
            }
            foldKana(kana.data(), kana.size(), kanaStyle, out);
            j += len;
            continue;
        }
        emitSurface(cps[j], u[j].src, out);
        ++j;
    }
}

} // namespace Search::Fold::Engine
