#include "search/fold/Fold.h"

#include "search/fold/FoldEngine.h"

#include <QVarLengthArray>

#include <algorithm>
#include <array>

namespace Search::Fold {

namespace Engine {

Out::Out(bool withIndex, qsizetype hint)
    : m_withIndex(withIndex)
{
    if (hint > 0) grow(hint);
}

void Out::grow(qsizetype extra)
{
    const qsizetype cap = std::max(m_len + extra, m_cap * 2 + 16);
    std::unique_ptr<int[]> src;
    if (m_withIndex) {
        src = std::make_unique_for_overwrite<int[]>(cap);
        if (m_len > 0) std::copy_n(m_src.get(), m_len, src.get());
    }
    m_text.resize(cap);
    m_data = reinterpret_cast<char16_t *>(m_text.data());
    if (m_withIndex) m_src = std::move(src);
    m_cap = cap;
}

namespace {

inline bool isDroppedAscii(char16_t c)
{
    return (c < 0x20 && (c < 0x09 || c > 0x0D)) || c == 0x7F;
}

inline char16_t lowerAscii(char16_t c)
{
    return (c >= u'A' && c <= u'Z') ? char16_t(c + 0x20) : c;
}

} // namespace

void Out::putAscii(const char16_t *s, qsizetype n, int src, bool sequential)
{
    if (m_len + n > m_cap) grow(n);
    char16_t *d = m_data + m_len;
    bool dropped = false;
    for (qsizetype k = 0; k < n; ++k) dropped |= isDroppedAscii(s[k]);
    if (!dropped) {
        for (qsizetype k = 0; k < n; ++k) {
            d[k] = lowerAscii(s[k]);
            if (m_withIndex) m_src[m_len + k] = sequential ? src + int(k) : src;
        }
        m_len += n;
        return;
    }
    qsizetype written = 0;
    for (qsizetype k = 0; k < n; ++k) {
        if (isDroppedAscii(s[k])) continue;
        d[written] = lowerAscii(s[k]);
        if (m_withIndex) m_src[m_len + written] = sequential ? src + int(k) : src;
        ++written;
    }
    m_len += written;
}

void Out::putCodePoint(char32_t cp, int src)
{
    if (cp < 0x10000) {
        put(char16_t(cp), src);
        return;
    }
    put(QChar::highSurrogate(cp), src);
    put(QChar::lowSurrogate(cp), src);
}

std::pair<QString, QList<int>> Out::take()
{
    QList<int> index;
    if (m_withIndex) index = QList<int>(m_src.get(), m_src.get() + m_len);
    m_text.truncate(m_len);
    m_data = nullptr;
    m_src.reset();
    m_len = m_cap = 0;
    return {std::move(m_text), std::move(index)};
}

int styleCount(Script family)
{
    switch (family) {
    case Script::Brahmic:
    case Script::Arabic:
        return 4;
    case Script::Hebrew:
        return 3;
    case Script::Hangul:
        return 4;
    case Script::Syriac:
    case Script::Thaana:
        return 2;
    case Script::Greek:
    case Script::Cyrillic:
    case Script::Thai:
    case Script::Lao:
    case Script::LatinAlt:
    case Script::Tibetan:
    case Script::Kana:
    case Script::Armenian:
        return 3;
    default:
        return 1;
    }
}

} // namespace Engine

namespace {

using namespace Engine;

struct Decoded {
    char32_t cp;
    int width;
};

inline Decoded decode(const char16_t *s, qsizetype n, qsizetype i)
{
    const char16_t c = s[i];
    if (QChar::isHighSurrogate(c) && i + 1 < n && QChar::isLowSurrogate(s[i + 1])) {
        return {QChar::surrogateToUcs4(c, s[i + 1]), 2};
    }
    return {c, 1};
}

inline char32_t previousCodePoint(const char16_t *s, qsizetype i)
{
    if (i <= 0) return 0;
    const char16_t c = s[i - 1];
    if (QChar::isLowSurrogate(c) && i >= 2 && QChar::isHighSurrogate(s[i - 2])) {
        return QChar::surrogateToUcs4(s[i - 2], c);
    }
    return c;
}

// Printable ASCII and whitespace fold to a lowercase copy, which is `src`
// itself when it has no capitals. Returns false for anything else.
bool foldAscii(const QString &src, QString &folded)
{
    const qsizetype n = src.size();
    const char16_t *s = reinterpret_cast<const char16_t *>(src.utf16());
    bool other = false;
    bool upper = false;
    for (qsizetype i = 0; i < n; ++i) {
        const char16_t c = s[i];
        other |= c >= 0x7F || (c < 0x20 && (c < 0x09 || c > 0x0D));
        upper |= c >= u'A' && c <= u'Z';
    }
    if (other) return false;
    if (!upper) {
        folded = src;
        return true;
    }
    folded = QString(n, Qt::Uninitialized);
    char16_t *d = reinterpret_cast<char16_t *>(folded.data());
    for (qsizetype i = 0; i < n; ++i) d[i] = lowerAscii(s[i]);
    return true;
}

// Canonically equivalent text folds alike: a base with marks that NFC would
// change (decomposed file names, NFD input, marks out of canonical order,
// excluded compositions) is put into NFC first. Composed carries that text
// and, for each of its units, the source index of the sequence it came from.
struct Composed {
    QString text;
    QVector<int> map;
};

bool needsComposition(const QString &src)
{
    const char16_t *s = reinterpret_cast<const char16_t *>(src.utf16());
    const qsizetype n = src.size();
    int previousClass = 0;
    for (qsizetype i = 0; i < n; ++i) {
        const char16_t c = s[i];
        if (c < 0x0300) {
            previousClass = 0;
            continue;
        }
        char32_t cp = c;
        if (QChar::isHighSurrogate(c) && i + 1 < n && QChar::isLowSurrogate(s[i + 1])) {
            cp = QChar::surrogateToUcs4(c, s[++i]);
        }
        if (normalizes(cp)) return true;
        const int cls = QChar::combiningClass(cp);
        if (cls != 0 && previousClass > cls) return true;  // marks out of canonical order
        previousClass = cls;
    }
    return false;
}

Composed compose(const QString &src)
{
    const char16_t *s = reinterpret_cast<const char16_t *>(src.utf16());
    const qsizetype n = src.size();
    Composed out;
    out.text.reserve(n);
    out.map.reserve(n);
    qsizetype i = 0;
    while (i < n) {
        const auto [first, firstWidth] = decode(s, n, i);
        qsizetype j = i + firstWidth;
        bool composable = normalizes(first);
        const int firstClass = QChar::combiningClass(first);
        int previousClass = firstClass != 0 ? firstClass : markLedClass(first);
        // The starter a following starter would compose with; a mark blocks it.
        char32_t starter = previousClass == 0 ? first : 0;
        while (j < n) {
            const auto [next, width] = decode(s, n, j);
            const int cls = QChar::combiningClass(next);
            if (cls != 0) {
                starter = 0;
                composable = composable || normalizes(next) || previousClass > cls;
                previousClass = cls;
            } else if (const int led = markLedClass(next)) {
                // Decomposed, it is marks on the base before it.
                starter = 0;
                composable = true;
                previousClass = led;
            } else {
                starter = composeStarters(starter, next);
                if (starter == 0) break;
                composable = true;
            }
            j += width;
        }
        const QStringView sequence(s + i, j - i);
        if (composable) {
            const QString nfc = sequence.toString().normalized(QString::NormalizationForm_C);
            out.text += nfc;
            out.map.insert(out.map.size(), nfc.size(), int(i));
        } else {
            out.text += sequence;
            for (qsizetype k = i; k < j; ++k) out.map.append(int(k));
        }
        i = j;
    }
    return out;
}

void remap(QVector<int> &index, const QVector<int> &map)
{
    for (int &k : index) k = map.at(k);
}

QVector<int> identityIndex(qsizetype n)
{
    QVector<int> index(n);
    for (qsizetype i = 0; i < n; ++i) index[i] = int(i);
    return index;
}

qsizetype collectRun(const char16_t *s, qsizetype n, qsizetype i, Script family, int srcOverride,
                     std::uint32_t &mask, Units &units)
{
    while (i < n) {
        const auto [cp, width] = decode(s, n, i);
        const std::uint32_t e = entryFor(cp);
        const Script script = scriptOf(e);
        if (familyOf(script) != family && script != Script::Inherited) {
            // Thai and Lao may write a space before the repetition mark, which
            // repeats the word before it (จริง ๆ).
            const bool beforeRepeat = (family == Script::Thai || family == Script::Lao) && cp == u' ' && i + 1 < n
                && (s[i + 1] == 0x0E46 || s[i + 1] == 0x0EC6);
            if (!beforeRepeat) break;
        }
        mask |= maskOf(script);
        const int src = srcOverride >= 0 ? srcOverride : int(i);
        if (hasDecomp(e)) {
            const QStringView form = decompOf(cp);
            for (qsizetype k = 0; k < form.size(); ++k) {
                const auto [dcp, dwidth] = decode(form.utf16(), form.size(), k);
                units.append({dcp, entryFor(dcp), src});
                k += dwidth - 1;
            }
        } else {
            units.append({cp, e, src});
        }
        i += width;
    }
    return i;
}

// The reading style of each script family in one pass (0 everywhere is the
// primary fold).
using Styles = std::array<std::uint8_t, 32>;
constexpr Styles kPrimary{};

void dispatch(Script family, const Units &units, const Styles &styles, const Context &ctx, Out &out)
{
    const int style = styles[unsigned(family)];
    const Unit *u = units.data();
    const qsizetype n = units.size();
    switch (family) {
    case Script::Kana:
        foldKana(u, n, style, out);
        return;
    case Script::Han:
        foldHan(u, n, style, ctx.variant, ctx, out);
        return;
    case Script::Hangul:
        foldHangul(u, n, style, out);
        return;
    case Script::Armenian:
        foldArmenian(u, n, style, out);
        return;
    case Script::Greek:
        foldGreek(u, n, style, out);
        return;
    case Script::Cyrillic:
        foldCyrillic(u, n, style, ctx, out);
        return;
    case Script::Thai:
    case Script::Lao:
        if (style > 0) {
            foldThai(u, n, style, out);
            return;
        }
        break;
    case Script::Brahmic:
        if (style > 0) {
            foldBrahmic(u, n, style, out);
            return;
        }
        break;
    case Script::Arabic:
        if (style > 0) {
            foldArabic(u, n, style, out);
            return;
        }
        break;
    case Script::Hebrew:
        if (style > 0) {
            foldHebrew(u, n, style, out);
            return;
        }
        break;
    case Script::Syriac:
        if (style > 0) {
            foldSyriac(u, n, out);
            return;
        }
        break;
    case Script::Thaana:
        if (style > 0) {
            foldThaana(u, n, out);
            return;
        }
        break;
    case Script::Tibetan:
        if (style > 0) {
            foldTibetan(u, n, style, out);
            return;
        }
        break;
    case Script::LatinAlt:
        if (style > 0) {
            foldLatinAlt(u, n, style, out);
            return;
        }
        break;
    default:
        break;
    }
    for (qsizetype k = 0; k < n; ++k) emitPrimary(u[k], out);
}

// Folds s[0, n) into `out` with reading style `pass`. `srcOverride` maps every
// unit to one source index (a compatibility expansion folds in place of the
// character it came from). `mask` collects the scripts seen; `fullMask` is the
// whole string's, which language-dependent readings consult.
void runPass(const char16_t *s, qsizetype n, const Styles &styles, int srcOverride, std::uint32_t &mask,
             std::uint32_t fullMask, Out &out, PinyinPlan *pinyin, int variant)
{
    qsizetype i = 0;
    while (i < n) {
        if (s[i] < 0x80) {
            qsizetype j = i + 1;
            while (j < n && s[j] < 0x80) ++j;
            out.putAscii(s + i, j - i, srcOverride >= 0 ? srcOverride : int(i), srcOverride < 0);
            i = j;
            continue;
        }
        const auto [cp, width] = decode(s, n, i);
        const std::uint32_t e = entryFor(cp);
        const Script script = scriptOf(e);
        const Kind kind = kindOf(e);
        const Script family = familyOf(script);
        if (kind == Kind::Script || styles[unsigned(family)] > 0) {
            Units units;
            Context ctx;
            ctx.mask = fullMask | mask;
            ctx.before = srcOverride < 0 ? previousCodePoint(s, i) : 0;
            ctx.pinyin = pinyin;
            ctx.variant = variant;
            const qsizetype end = collectRun(s, n, i, family, srcOverride, mask, units);
            if (units.isEmpty()) {
                i += width;
                continue;
            }
            dispatch(family, units, styles, ctx, out);
            i = end;
            continue;
        }
        mask |= maskOf(script);
        const int src = srcOverride >= 0 ? srcOverride : int(i);
        switch (kind) {
        case Kind::Keep:
            out.put(s[i], src);
            if (width == 2) out.put(s[i + 1], srcOverride >= 0 ? srcOverride : int(i + 1));
            break;
        case Kind::Char:
            out.put(char16_t(payloadOf(e)), src);
            break;
        case Kind::Pool:
            out.put(QStringView(kPool + payloadOf(e), qsizetype(lengthOf(e))), src);
            break;
        case Kind::Expand:
            runPass(kPool + payloadOf(e), qsizetype(lengthOf(e)), styles, src, mask, fullMask, out, pinyin, variant);
            break;
        case Kind::Drop:
        case Kind::Script:
            break;
        }
        i += width;
    }
}

// Kana and ideographs choose their styles together: Japanese readings of
// kanji pair with the kana spelling of the same pass.
Script groupOf(Script family)
{
    return family == Script::Kana ? Script::Han : family;
}

void assign(Styles &styles, Script group, int option, int &variant)
{
    const auto set = [&](Script family) {
        const int style = family == Script::Han ? std::min(option, 3) : option;
        styles[unsigned(family)] = std::uint8_t(family == Script::Han || style < styleCount(family) ? style : 0);
    };
    if (group == Script::Han && option >= 3) variant = option - 3;
    set(group);
    if (group == Script::Han) set(Script::Kana);
}

struct Group {
    Script group;
    int count;
    int establishedCount;
};

// The script groups in `mask` that have alternate readings.
QVarLengthArray<Group, 8> readingGroups(std::uint32_t mask, int hanCount)
{
    QVarLengthArray<Group, 8> groups;
    for (unsigned s = 0; s < 32; ++s) {
        if (!(mask & (1u << s))) continue;
        const Script group = groupOf(familyOf(Script(s)));
        const int count = group == Script::Han ? std::max(hanCount, styleCount(Script::Kana))
                                               : styleCount(group);
        if (count < 2 || std::any_of(groups.cbegin(), groups.cend(), [&](const Group &g) { return g.group == group; })) {
            continue;
        }
        // Pinyin variants and the final Hangul style add readings alongside
        // each family's established styles.
        const int establishedCount = group == Script::Han ? 3 : count - int(group == Script::Hangul);
        groups.append({group, count, establishedCount});
    }
    return groups;
}

struct Folded {
    QString text;
    QVector<int> index;
};

Folded foldPass(const QString &src, const Styles &styles, bool withIndex, std::uint32_t &mask,
                std::uint32_t fullMask, PinyinPlan *pinyin = nullptr, int variant = 0)
{
    Out out(withIndex, src.size() + 8);
    if (pinyin) pinyin->cursor = 0;
    runPass(reinterpret_cast<const char16_t *>(src.utf16()), src.size(), styles, -1, mask, fullMask, out, pinyin, variant);
    auto [text, index] = out.take();
    return {std::move(text), std::move(index)};
}

// Up to `limit` reading choices over `radices`: all-first, then the uniform
// choices, then the rest by number of changed positions. The k-th uniform
// choice gives each position its k-th reading, or its first where it has
// fewer; `everyUniform` lists one for each k below the widest radix, otherwise
// only all-second.
QVector<QVector<std::uint8_t>> orderedChoices(const QVector<int> &radices, int limit, bool everyUniform)
{
    QVector<QVector<std::uint8_t>> result{QVector<std::uint8_t>(radices.size(), 0)};
    if (radices.isEmpty() || limit == 1) return result;
    const int uniformCount = everyUniform ? std::ranges::max(radices) - 1 : 1;
    QVector<QVector<std::uint8_t>> uniform;
    for (int k = 1; k <= uniformCount; ++k) {
        QVector<std::uint8_t> choice(radices.size());
        for (qsizetype at = 0; at < radices.size(); ++at) choice[at] = std::uint8_t(k < radices[at] ? k : 0);
        uniform.append(choice);
    }
    result += uniform.first(std::min(uniform.size(), qsizetype(limit) - 1));
    QVector<std::uint8_t> choice(radices.size(), 0);
    const auto visit = [&](const auto &self, int at, int remaining) -> void {
        if (result.size() >= limit) return;
        if (at == radices.size()) {
            if (remaining == 0 && !uniform.contains(choice)) result.append(choice);
            return;
        }
        if (remaining > 0) {
            for (int reading = 1; reading < radices[at]; ++reading) {
                choice[at] = std::uint8_t(reading);
                self(self, at + 1, remaining - 1);
            }
        }
        choice[at] = 0;
        self(self, at + 1, remaining);
    };
    for (int weight = 1; weight <= radices.size() && result.size() < limit; ++weight) {
        std::fill(choice.begin(), choice.end(), 0);
        visit(visit, 0, weight);
    }
    return result;
}

void prepareChoices(PinyinPlan &plan)
{
    constexpr std::uint64_t limit = 64;
    for (int radix : plan.radices) {
        if (plan.product > UINT64_MAX / std::uint64_t(radix)) plan.product = UINT64_MAX;
        else plan.product *= std::uint64_t(radix);
    }
    plan.capped = plan.product > limit;
    if (!plan.capped) {
        plan.choices = orderedChoices(plan.radices, int(plan.product), false);
        return;
    }
    int runCount = 0;
    for (int run : plan.runs) runCount = std::max(runCount, run + 1);
    QVector<QVector<int>> runRadices(runCount);
    QVector<QVector<int>> runPositions(runCount);
    for (int i = 0; i < plan.radices.size(); ++i) {
        runRadices[plan.runs[i]].append(plan.radices[i]);
        runPositions[plan.runs[i]].append(i);
    }
    QVector<QVector<QVector<std::uint8_t>>> runChoices;
    int variants = 1;
    for (const auto &radices : runRadices) {
        const auto choices = orderedChoices(radices, 64, true);
        variants = std::max(variants, int(choices.size()));
        runChoices.append(choices);
    }
    for (int k = 0; k < variants; ++k) {
        QVector<std::uint8_t> choice(plan.radices.size(), 0);
        for (int run = 0; run < runCount; ++run) {
            const auto &selected = runChoices[run][k % runChoices[run].size()];
            for (int j = 0; j < selected.size(); ++j) choice[runPositions[run][j]] = selected[j];
        }
        plan.choices.append(choice);
    }
}

void prepareTiedAltChoices(PinyinPlan &plan, int budget)
{
    constexpr std::uint64_t limit = 64;
    for (int radix : plan.radices) {
        if (plan.product > UINT64_MAX / std::uint64_t(radix)) plan.product = UINT64_MAX;
        else plan.product *= std::uint64_t(radix);
    }
    plan.capped = plan.product > limit;
    if (budget <= 0 || plan.primaryRadices == plan.radices) return;

    QVector<int> altPositions;
    for (int at = 0; at < plan.radices.size(); ++at) {
        if (plan.primaryRadices[at] < plan.radices[at]) altPositions.append(at);
    }
    if (altPositions.isEmpty()) return;

    const int maxCandidates = std::min(128, budget * 2 + 16);
    const auto usesAlternate = [&](const QVector<std::uint8_t> &candidate) {
        for (const int at : altPositions) {
            if (candidate[at] >= plan.primaryRadices[at]) return true;
        }
        return false;
    };
    int seedCount = 0;
    const auto appendSeed = [&](const QVector<std::uint8_t> &candidate) -> bool {
        if (plan.choices.size() >= maxCandidates) return false;
        if (usesAlternate(candidate) && !plan.choices.contains(candidate)) {
            plan.choices.append(candidate);
            seedCount = int(plan.choices.size());
        }
        return plan.choices.size() < maxCandidates;
    };
    const auto appendUnique = [&](const QVector<std::uint8_t> &candidate) -> bool {
        if (plan.choices.size() >= maxCandidates) return false;
        for (int s = 0; s < seedCount; ++s) {
            if (plan.choices[s] == candidate) return true;
        }
        plan.choices.append(candidate);
        return plan.choices.size() < maxCandidates;
    };

    // Prioritize flipping every tied span to its first forward-path reading,
    // then the uniform all-second choice, then increasing Hamming weights.
    {
        QVector<std::uint8_t> allFirstAlt(plan.radices.size(), 0);
        for (const int at : altPositions) {
            allFirstAlt[at] = std::uint8_t(plan.primaryRadices[at]);
        }
        if (!appendSeed(allFirstAlt)) return;
    }
    {
        QVector<std::uint8_t> allSecond(plan.radices.size(), 0);
        for (qsizetype at = 0; at < plan.radices.size(); ++at) {
            allSecond[at] = std::uint8_t(plan.radices[at] > 1 ? 1 : 0);
        }
        if (!appendSeed(allSecond)) return;
    }
    QVector<std::uint8_t> choice(plan.radices.size(), 0);
    const int n = int(plan.radices.size());
    const int altCount = int(altPositions.size());
    const auto visit = [&](const auto &self, int at, int remaining, bool hasAlt, int altIdx) -> void {
        if (plan.choices.size() >= maxCandidates) return;
        if (remaining == 0) {
            if (hasAlt) appendUnique(choice);
            return;
        }
        if (!hasAlt && altIdx >= altCount) return;
        if (n - at < remaining) return;
        if (!hasAlt && remaining == 1) {
            for (int i = altIdx; i < altCount && plan.choices.size() < maxCandidates; ++i) {
                const int pos = altPositions[i];
                for (int reading = plan.primaryRadices[pos];
                     reading < plan.radices[pos] && plan.choices.size() < maxCandidates; ++reading) {
                    choice[pos] = std::uint8_t(reading);
                    appendUnique(choice);
                }
                choice[pos] = 0;
            }
            return;
        }
        const int nextAltIdx = (altIdx < altCount && altPositions[altIdx] == at) ? altIdx + 1 : altIdx;
        for (int reading = 1; reading < plan.radices[at] && plan.choices.size() < maxCandidates; ++reading) {
            choice[at] = std::uint8_t(reading);
            self(self, at + 1, remaining - 1, hasAlt || reading >= plan.primaryRadices[at], nextAltIdx);
        }
        choice[at] = 0;
        self(self, at + 1, remaining, hasAlt, nextAltIdx);
    };
    for (int weight = 1; weight <= n && plan.choices.size() < maxCandidates; ++weight) {
        std::fill(choice.begin(), choice.end(), std::uint8_t(0));
        visit(visit, 0, weight, false, 0);
    }
}

// Every distinct fold of `src`, primary first.
//
// Each script group reads independently. A group alone contributes each of
// its styles that reads this string differently. Established styles combine
// up to 16 ways before moving together style by style; additional styles are
// then combined with those established readings under the same cap.
QVector<FoldResult> allFolds(const QString &src, bool withIndex, PinyinPlan *census = nullptr)
{
    std::uint32_t mask = 0;
    Folded primary = foldPass(src, kPrimary, withIndex, mask, 0);
    QVector<FoldResult> folds;
    folds.append({std::move(primary.text), std::move(primary.index)});
    PinyinPlan plan;
    if (mask & maskOf(Script::Han)) {
        plan.sourceRuns.resize(src.size() + 1);
        int run = 0;
        for (qsizetype i = 0; i < src.size(); ++i) {
            plan.sourceRuns[i] = run;
            if (src[i].isSpace() || src[i] == u'/') ++run;
        }
        plan.sourceRuns[src.size()] = run;
        Styles chinese{};
        chinese[unsigned(Script::Han)] = 3;
        std::uint32_t seen = 0;
        plan.counting = true;
        foldPass(src, chinese, false, seen, mask, &plan);
        plan.counting = false;
        prepareChoices(plan);
    }
    const int basePinyinCount = std::max(1, int(plan.choices.size()));
    const int hanCount = 3 + basePinyinCount;
    const auto foldWith = [&](PinyinPlan *activePlan, const Styles &styles, int variant = 0) {
        std::uint32_t seen = 0;
        return foldPass(src, styles, withIndex, seen, mask, activePlan, variant);
    };
    const auto fold = [&](const Styles &styles, int variant = 0) {
        return foldWith(&plan, styles, variant);
    };
    const auto add = [&](Folded &&alt) {
        if (folds.size() >= 128) return;
        const bool duplicate = std::any_of(folds.cbegin(), folds.cend(),
                                           [&](const FoldResult &f) { return f.text == alt.text; });
        if (!duplicate) folds.append({std::move(alt.text), std::move(alt.index)});
    };

    // Pass 1: emit all established single- and mixed-script readings using
    // unexpanded primary Han segmentation so tied alternates never alter
    // choice order or drop any established reading under the 64/128 caps.
    const QVarLengthArray<Group, 8> groups = readingGroups(mask, hanCount);
    QVarLengthArray<QVarLengthArray<int, 4>, 8> distinct;
    QStringList hanSoloReadings;
    for (const Group &g : groups) {
        QVarLengthArray<int, 4> styles{0};
        QStringList readings{folds.first().text};
        for (int k = 1; k < g.count; ++k) {
            Styles alone{};
            int variant = 0;
            assign(alone, g.group, k, variant);
            Folded alt = fold(alone, variant);
            if (readings.contains(alt.text)) continue;
            readings.append(alt.text);
            styles.append(k);
            add(std::move(alt));
        }
        if (g.group == Script::Han) hanSoloReadings = std::move(readings);
        distinct.append(styles);
    }

    QVarLengthArray<qsizetype, 8> establishedSizes;
    QVarLengthArray<qsizetype, 8> additionalGroups;
    if (groups.size() >= 2) {
        for (qsizetype g = 0; g < groups.size(); ++g) {
            qsizetype establishedSize = 0;
            for (const int style : distinct[g]) {
                establishedSize += style < groups[g].establishedCount;
            }
            establishedSizes.append(establishedSize);
            if (establishedSize < distinct[g].size()) additionalGroups.append(g);
        }
    }

    constexpr int combinationLimit = 16;
    const auto enumerate = [&](const std::array<int, 32> &fixedStyles, PinyinPlan *hanPlan = nullptr,
                               int fixedHanVariant = -1) {
        int combinations = 1;
        for (qsizetype g = 0; g < groups.size(); ++g) {
            const int fixed = fixedStyles[unsigned(groups[g].group)];
            const int count = fixed >= 0 ? 1 : int(establishedSizes[g]);
            if (combinations > combinationLimit / count) combinations = combinationLimit + 1;
            else if (combinations <= combinationLimit) combinations *= count;
        }

        const auto runCombo = [&](Styles &styles, int variant) {
            if (hanPlan) {
                add(foldWith(hanPlan, styles, fixedHanVariant));
            } else {
                add(fold(styles, variant));
            }
        };

        if (combinations <= combinationLimit) {
            for (int index = 0; index < combinations; ++index) {
                Styles styles{};
                int variant = 0;
                int rest = index;
                int varied = 0;
                for (qsizetype g = 0; g < groups.size(); ++g) {
                    const int fixed = fixedStyles[unsigned(groups[g].group)];
                    const int count = fixed >= 0 ? 1 : int(establishedSizes[g]);
                    const int style = fixed >= 0 ? fixed : distinct[g][rest % count];
                    rest /= count;
                    assign(styles, groups[g].group, style, variant);
                    varied += style != 0;
                }
                if (varied >= 2) runCombo(styles, variant);
            }
            return;
        }

        int widest = 1;
        for (qsizetype g = 0; g < groups.size(); ++g) {
            if (fixedStyles[unsigned(groups[g].group)] < 0) {
                widest = std::max(widest, groups[g].establishedCount);
            }
        }
        for (int k = 1; k < widest; ++k) {
            Styles styles{};
            int variant = 0;
            int varied = 0;
            for (const Group &group : groups) {
                const int fixed = fixedStyles[unsigned(group.group)];
                const int style = fixed >= 0 ? fixed : (k < group.establishedCount ? k : 0);
                assign(styles, group.group, style, variant);
                varied += style != 0;
            }
            if (varied >= 2) runCombo(styles, variant);
        }
    };

    if (groups.size() >= 2) {
        std::array<int, 32> fixedStyles;
        fixedStyles.fill(-1);
        enumerate(fixedStyles);
        if (!additionalGroups.isEmpty()) {
            const auto enumerateAdditional = [&](const auto &self, qsizetype at, bool any,
                                                 std::array<int, 32> &fixed) -> void {
                if (at == additionalGroups.size()) {
                    if (any) enumerate(fixed);
                    return;
                }
                const qsizetype g = additionalGroups[at];
                self(self, at + 1, any, fixed);
                for (qsizetype option = establishedSizes[g]; option < distinct[g].size(); ++option) {
                    const int style = distinct[g][option];
                    fixed[unsigned(groups[g].group)] = style;
                    self(self, at + 1, true, fixed);
                }
                fixed[unsigned(groups[g].group)] = -1;
            };
            enumerateAdditional(enumerateAdditional, 0, false, fixedStyles);
        }
    }

    // Pass 2: if any Han run had a tied bidirectional segmentation, spend
    // remaining pinyin (<= 64) and total (<= 128) budget on newly distinct
    // tied-forward readings and their mixed-script combinations.
    const int remainingPinyin = std::max(0, 64 - basePinyinCount);
    if ((mask & maskOf(Script::Han)) && plan.hasTiedSpan
        && ((remainingPinyin > 0 && folds.size() < 128) || census != nullptr)) {
        PinyinPlan altPlan;
        altPlan.sourceRuns = plan.sourceRuns;
        altPlan.expandTied = true;
        Styles chinese{};
        chinese[unsigned(Script::Han)] = 3;
        std::uint32_t seen = 0;
        altPlan.counting = true;
        foldPass(src, chinese, false, seen, mask, &altPlan);
        altPlan.counting = false;
        const int emitBudget = folds.size() < 128 ? remainingPinyin : 0;
        prepareTiedAltChoices(altPlan, emitBudget);

        const bool hasTiedAlternates = altPlan.radices != altPlan.primaryRadices;
        bool outputCapped = hasTiedAlternates && emitBudget <= 0;
        QVarLengthArray<int, 16> addedVariants;
        if (emitBudget > 0) {
            int v = 0;
            for (; v < altPlan.choices.size() && addedVariants.size() < remainingPinyin && folds.size() < 128; ++v) {
                Styles alone{};
                int unused = 0;
                assign(alone, Script::Han, 3, unused);
                Folded alt = foldWith(&altPlan, alone, v);
                if (hanSoloReadings.contains(alt.text)) continue;
                hanSoloReadings.append(alt.text);
                addedVariants.append(v);
                add(std::move(alt));
            }
            if (v < altPlan.choices.size()) outputCapped = true;
        }
        if (groups.size() >= 2 && !addedVariants.isEmpty() && folds.size() < 128) {
            QVarLengthArray<qsizetype, 8> otherAdditionalGroups;
            for (const qsizetype g : additionalGroups) {
                if (groups[g].group != Script::Han) otherAdditionalGroups.append(g);
            }
            std::array<int, 32> fixedStyles;
            fixedStyles.fill(-1);
            const auto enumerateOtherAdditional = [&](const auto &self, qsizetype at,
                                                      std::array<int, 32> &fixed, int altVariant) -> void {
                if (folds.size() >= 128) return;
                if (at == otherAdditionalGroups.size()) {
                    enumerate(fixed, &altPlan, altVariant);
                    return;
                }
                const qsizetype g = otherAdditionalGroups[at];
                self(self, at + 1, fixed, altVariant);
                for (qsizetype option = establishedSizes[g]; option < distinct[g].size() && folds.size() < 128; ++option) {
                    fixed[unsigned(groups[g].group)] = distinct[g][option];
                    self(self, at + 1, fixed, altVariant);
                }
                fixed[unsigned(groups[g].group)] = -1;
            };
            for (const int altVariant : addedVariants) {
                if (folds.size() >= 128) break;
                fixedStyles[unsigned(Script::Han)] = 3;
                enumerateOtherAdditional(enumerateOtherAdditional, 0, fixedStyles, altVariant);
            }
        }
        if (census) {
            *census = plan;
            census->radices = altPlan.radices;
            census->product = std::max(plan.product, altPlan.product);
            census->capped = plan.capped || altPlan.capped || outputCapped;
            census->choices.resize(basePinyinCount + int(addedVariants.size()));
            return folds;
        }
    }

    if (census) *census = plan;
    return folds;
}

} // namespace

namespace Engine {

void emitPrimary(const Unit &unit, Out &out)
{
    const std::uint32_t e = unit.entry;
    switch (kindOf(e)) {
    case Kind::Keep:
    case Kind::Script:
        out.putCodePoint(unit.cp, unit.src);
        return;
    case Kind::Char:
        out.put(char16_t(payloadOf(e)), unit.src);
        return;
    case Kind::Pool:
        out.put(QStringView(kPool + payloadOf(e), qsizetype(lengthOf(e))), unit.src);
        return;
    case Kind::Expand: {
        std::uint32_t mask = 0;
        runPass(kPool + payloadOf(e), qsizetype(lengthOf(e)), kPrimary, unit.src, mask, 0, out, nullptr, 0);
        return;
    }
    case Kind::Drop:
        return;
    }
}

} // namespace Engine

FoldResult fold(const QString &src)
{
    if (QString ascii; foldAscii(src, ascii)) return {std::move(ascii), identityIndex(src.size())};
    std::uint32_t mask = 0;
    if (needsComposition(src)) {
        const Composed composed = compose(src);
        Folded primary = foldPass(composed.text, kPrimary, true, mask, 0);
        remap(primary.index, composed.map);
        return {std::move(primary.text), std::move(primary.index)};
    }
    Folded primary = foldPass(src, kPrimary, true, mask, 0);
    return {std::move(primary.text), std::move(primary.index)};
}

QString foldText(const QString &src)
{
    if (QString ascii; foldAscii(src, ascii)) return ascii;
    std::uint32_t mask = 0;
    return foldPass(needsComposition(src) ? compose(src).text : src, kPrimary, false, mask, 0).text;
}

QString foldSegments(const QString &src)
{
    if (QString ascii; foldAscii(src, ascii)) return ascii;
    const QVector<FoldResult> folds = allFolds(needsComposition(src) ? compose(src).text : src, false);
    if (folds.size() == 1) return folds.first().text;
    QString joined = folds.first().text;
    for (qsizetype k = 1; k < folds.size(); ++k) {
        joined += kSegmentSeparator;
        joined += folds.at(k).text;
    }
    return joined;
}

QVector<FoldResult> foldAll(const QString &src)
{
    if (QString ascii; foldAscii(src, ascii)) return {{std::move(ascii), identityIndex(src.size())}};
    if (!needsComposition(src)) return allFolds(src, true);
    const Composed composed = compose(src);
    QVector<FoldResult> folds = allFolds(composed.text, true);
    for (FoldResult &f : folds) remap(f.srcIndex, composed.map);
    return folds;
}

Census census(const QString &src)
{
    const QString text = needsComposition(src) ? compose(src).text : src;
    Engine::PinyinPlan plan;
    const QVector<FoldResult> folds = allFolds(text, false, &plan);
    Census result;
    result.positions = int(plan.radices.size());
    result.product = plan.product;
    result.variants = std::max(1, int(plan.choices.size()));
    result.capped = plan.capped;
    for (qsizetype i = 1; i < folds.size(); ++i) result.alternateUnits += folds[i].text.size();
    return result;
}

quint32 cacheSignature()
{
    return (kVersion * 0x9E3779B1u) ^ Engine::kDataDigest;
}

} // namespace Search::Fold
