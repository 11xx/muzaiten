#include "search/fold/Fold.h"

#include "native/Utf8.h"
#include "search/fold/FoldEngine.h"

#include <algorithm>
#include <array>

namespace Search::Fold {

namespace Engine {

Out::Out(bool withIndex, Size hint)
    : m_withIndex(withIndex)
{
    if (hint > 0) grow(hint);
}

void Out::grow(Size extra)
{
    const Size cap = std::max(m_len + extra, m_cap * 2 + 16);
    std::unique_ptr<int[]> src;
    if (m_withIndex) {
        src = std::make_unique_for_overwrite<int[]>(static_cast<std::size_t>(cap));
        if (m_len > 0) std::copy_n(m_src.get(), m_len, src.get());
    }
    m_text.resize(static_cast<std::size_t>(cap));
    m_data = m_text.data();
    if (m_withIndex) m_src = std::move(src);
    m_cap = cap;
}

namespace {

inline bool isDroppedAscii(char16_t c) noexcept
{
    return (c < 0x20 && (c < 0x09 || c > 0x0D)) || c == 0x7F;
}

inline char16_t lowerAscii16(char16_t c) noexcept
{
    return (c >= u'A' && c <= u'Z') ? char16_t(c + 0x20) : c;
}

} // namespace

void Out::putAscii(const char16_t *s, Size n, int src, bool sequential)
{
    if (m_len + n > m_cap) grow(n);
    char16_t *d = m_data + m_len;
    bool dropped = false;
    for (Size k = 0; k < n; ++k) dropped |= isDroppedAscii(s[k]);
    if (!dropped) {
        for (Size k = 0; k < n; ++k) {
            d[k] = lowerAscii16(s[k]);
            if (m_withIndex) m_src[m_len + k] = sequential ? src + int(k) : src;
        }
        m_len += n;
        return;
    }
    Size written = 0;
    for (Size k = 0; k < n; ++k) {
        if (isDroppedAscii(s[k])) continue;
        d[written] = lowerAscii16(s[k]);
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
    put(highSurrogate(cp), src);
    put(lowSurrogate(cp), src);
}

std::pair<std::u16string, std::vector<int>> Out::take()
{
    std::vector<int> index;
    if (m_withIndex) index.assign(m_src.get(), m_src.get() + m_len);
    m_text.resize(static_cast<std::size_t>(m_len));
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

inline Decoded decode(const char16_t *s, Size n, Size i) noexcept
{
    const char16_t c = s[i];
    if (isHighSurrogate(c) && i + 1 < n && isLowSurrogate(s[i + 1])) {
        return {surrogateToUcs4(c, s[i + 1]), 2};
    }
    return {c, 1};
}

inline char32_t previousCodePoint(const char16_t *s, Size i) noexcept
{
    if (i <= 0) return 0;
    const char16_t c = s[i - 1];
    if (isLowSurrogate(c) && i >= 2 && isHighSurrogate(s[i - 2])) {
        return surrogateToUcs4(s[i - 2], c);
    }
    return c;
}

// Printable ASCII and whitespace fold to a lowercase copy directly in UTF-8.
bool foldAsciiUtf8(std::string_view src, std::string &folded)
{
    const std::size_t n = src.size();
    bool other = false;
    bool upper = false;
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(src[i]);
        other |= c >= 0x7Fu || (c < 0x20u && (c < 0x09u || c > 0x0Du));
        upper |= c >= 'A' && c <= 'Z';
    }
    if (other) return false;
    folded.assign(src);
    if (upper) {
        for (char &ch : folded) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 0x20);
        }
    }
    return true;
}

struct DecodedSource {
    std::u16string u16;
    std::vector<int> u16ToSrcCp;
};

DecodedSource decodeSource(std::string_view src, bool withIndex)
{
    DecodedSource out;
    out.u16.reserve(src.size());
    if (withIndex) out.u16ToSrcCp.reserve(src.size());
    std::size_t offset = 0;
    int cpIdx = 0;
    char32_t cp = 0;
    while (offset < src.size()) {
        offset += muzaiten::native::decodeUtf8(src, offset, cp);
        if (cp <= 0xFFFFu) {
            out.u16.push_back(static_cast<char16_t>(cp));
            if (withIndex) out.u16ToSrcCp.push_back(cpIdx);
        } else {
            out.u16.push_back(highSurrogate(cp));
            out.u16.push_back(lowSurrogate(cp));
            if (withIndex) {
                out.u16ToSrcCp.push_back(cpIdx);
                out.u16ToSrcCp.push_back(cpIdx);
            }
        }
        ++cpIdx;
    }
    return out;
}

struct Composed {
    std::u16string text;
    std::vector<int> map;
};

bool needsComposition(std::u16string_view src)
{
    const char16_t *s = src.data();
    const Size n = static_cast<Size>(src.size());
    int previousClass = 0;
    for (Size i = 0; i < n; ++i) {
        const char16_t c = s[i];
        if (c < 0x0300) {
            previousClass = 0;
            continue;
        }
        char32_t cp = c;
        if (isHighSurrogate(c) && i + 1 < n && isLowSurrogate(s[i + 1])) {
            cp = surrogateToUcs4(c, s[++i]);
        }
        if (normalizes(cp)) return true;
        const int cls = muzaiten::native::combiningClass(cp);
        if (cls != 0 && previousClass > cls) return true;
        previousClass = cls;
    }
    return false;
}

Composed compose(std::u16string_view src)
{
    const char16_t *s = src.data();
    const Size n = static_cast<Size>(src.size());
    Composed out;
    out.text.reserve(src.size());
    out.map.reserve(src.size());
    Size i = 0;
    while (i < n) {
        const auto [first, firstWidth] = decode(s, n, i);
        Size j = i + firstWidth;
        bool composable = normalizes(first);
        const int firstClass = muzaiten::native::combiningClass(first);
        int previousClass = firstClass != 0 ? firstClass : markLedClass(first);
        char32_t starter = previousClass == 0 ? first : 0;
        while (j < n) {
            const auto [next, width] = decode(s, n, j);
            const int cls = muzaiten::native::combiningClass(next);
            if (cls != 0) {
                starter = 0;
                composable = composable || normalizes(next) || previousClass > cls;
                previousClass = cls;
            } else if (const int led = markLedClass(next)) {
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
        const std::u16string_view sequence(s + i, static_cast<std::size_t>(j - i));
        if (composable) {
            const std::u16string nfc = muzaiten::native::utf8ToUtf16Lossy(
                muzaiten::native::normalizeNfc(muzaiten::native::utf16ToUtf8(sequence)));
            out.text.append(nfc);
            out.map.insert(out.map.end(), nfc.size(), int(i));
        } else {
            out.text.append(sequence);
            for (Size k = i; k < j; ++k) out.map.push_back(int(k));
        }
        i = j;
    }
    return out;
}

std::vector<int> identityIndex(std::size_t n)
{
    std::vector<int> index(n);
    for (std::size_t i = 0; i < n; ++i) index[i] = int(i);
    return index;
}

FoldResult toUtf8Result(const std::u16string &u16, const std::vector<int> &u16Index,
                        const std::vector<int> *composedMap, const std::vector<int> *u16ToSrcCp)
{
    FoldResult out;
    out.text.reserve(u16.size());
    const bool withIndex = !u16Index.empty();
    if (withIndex) out.srcIndex.reserve(u16.size());

    const auto mapIdx = [&](int rawIdx) -> int {
        int idx = rawIdx;
        if (composedMap) idx = (*composedMap)[static_cast<std::size_t>(idx)];
        if (u16ToSrcCp) idx = (*u16ToSrcCp)[static_cast<std::size_t>(idx)];
        return idx;
    };

    for (std::size_t i = 0; i < u16.size(); ++i) {
        const char16_t c = u16[i];
        char32_t cp = c;
        const std::size_t startI = i;
        if (isHighSurrogate(c) && i + 1 < u16.size() && isLowSurrogate(u16[i + 1])) {
            cp = surrogateToUcs4(c, u16[++i]);
        } else if (isHighSurrogate(c) || isLowSurrogate(c)) {
            cp = 0xFFFDu;
        }
        muzaiten::native::appendUtf8(out.text, cp);
        if (withIndex) {
            out.srcIndex.push_back(mapIdx(u16Index[startI]));
        }
    }
    return out;
}

Size collectRun(const char16_t *s, Size n, Size i, Script family, int srcOverride,
                std::uint32_t &mask, Units &units)
{
    while (i < n) {
        const auto [cp, width] = decode(s, n, i);
        const std::uint32_t e = entryFor(cp);
        const Script script = scriptOf(e);
        if (familyOf(script) != family && script != Script::Inherited) {
            const bool beforeRepeat = (family == Script::Thai || family == Script::Lao) && cp == u' ' && i + 1 < n
                && (s[i + 1] == 0x0E46 || s[i + 1] == 0x0EC6);
            if (!beforeRepeat) break;
        }
        mask |= maskOf(script);
        const int src = srcOverride >= 0 ? srcOverride : int(i);
        if (hasDecomp(e)) {
            const std::u16string_view form = decompOf(cp);
            for (Size k = 0; k < static_cast<Size>(form.size()); ++k) {
                const auto [dcp, dwidth] = decode(form.data(), static_cast<Size>(form.size()), k);
                units.push_back({dcp, entryFor(dcp), src});
                k += dwidth - 1;
            }
        } else {
            units.push_back({cp, e, src});
        }
        i += width;
    }
    return i;
}

using Styles = std::array<std::uint8_t, 32>;
constexpr Styles kPrimary{};

void dispatch(Script family, const Units &units, const Styles &styles, const Context &ctx, Out &out)
{
    const int style = styles[unsigned(family)];
    const Unit *u = units.data();
    const Size n = static_cast<Size>(units.size());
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
    for (Size k = 0; k < n; ++k) emitPrimary(u[k], out);
}

void runPass(const char16_t *s, Size n, const Styles &styles, int srcOverride, std::uint32_t &mask,
             std::uint32_t fullMask, Out &out, PinyinPlan *pinyin, int variant)
{
    Size i = 0;
    while (i < n) {
        if (s[i] < 0x80) {
            Size j = i + 1;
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
            const Size end = collectRun(s, n, i, family, srcOverride, mask, units);
            if (units.empty()) {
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
            out.put(std::u16string_view(kPool + payloadOf(e), lengthOf(e)), src);
            break;
        case Kind::Expand:
            runPass(kPool + payloadOf(e), static_cast<Size>(lengthOf(e)), styles, src, mask, fullMask, out, pinyin, variant);
            break;
        case Kind::Drop:
        case Kind::Script:
            break;
        }
        i += width;
    }
}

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

std::vector<Group> readingGroups(std::uint32_t mask, int hanCount)
{
    std::vector<Group> groups;
    for (unsigned s = 0; s < 32; ++s) {
        if (!(mask & (1u << s))) continue;
        const Script group = groupOf(familyOf(Script(s)));
        const int count = group == Script::Han ? std::max(hanCount, styleCount(Script::Kana))
                                               : styleCount(group);
        if (count < 2 || std::any_of(groups.cbegin(), groups.cend(), [&](const Group &g) { return g.group == group; })) {
            continue;
        }
        const int establishedCount = group == Script::Han ? 3 : count - int(group == Script::Hangul);
        groups.push_back({group, count, establishedCount});
    }
    return groups;
}

struct Folded16 {
    std::u16string text;
    std::vector<int> index;
};

Folded16 foldPass(std::u16string_view src, const Styles &styles, bool withIndex, std::uint32_t &mask,
                  std::uint32_t fullMask, PinyinPlan *pinyin = nullptr, int variant = 0)
{
    Out out(withIndex, static_cast<Size>(src.size()) + 8);
    if (pinyin) pinyin->cursor = 0;
    runPass(src.data(), static_cast<Size>(src.size()), styles, -1, mask, fullMask, out, pinyin, variant);
    auto [text, index] = out.take();
    return {std::move(text), std::move(index)};
}

std::vector<std::vector<std::uint8_t>> orderedChoices(const std::vector<int> &radices, int limit, bool everyUniform)
{
    std::vector<std::vector<std::uint8_t>> result{std::vector<std::uint8_t>(radices.size(), 0)};
    if (radices.empty() || limit == 1) return result;
    const int uniformCount = everyUniform ? std::ranges::max(radices) - 1 : 1;
    std::vector<std::vector<std::uint8_t>> uniform;
    for (int k = 1; k <= uniformCount; ++k) {
        std::vector<std::uint8_t> choice(radices.size());
        for (std::size_t at = 0; at < radices.size(); ++at) choice[at] = std::uint8_t(k < radices[at] ? k : 0);
        uniform.push_back(std::move(choice));
    }
    const std::size_t takeUniform = std::min(uniform.size(), static_cast<std::size_t>(limit - 1));
    result.insert(result.end(), uniform.begin(), uniform.begin() + static_cast<std::ptrdiff_t>(takeUniform));
    std::vector<std::uint8_t> choice(radices.size(), 0);
    const auto visit = [&](const auto &self, std::size_t at, int remaining) -> void {
        if (static_cast<int>(result.size()) >= limit) return;
        if (at == radices.size()) {
            if (remaining == 0 && std::find(uniform.begin(), uniform.end(), choice) == uniform.end()) {
                result.push_back(choice);
            }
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
    for (int weight = 1; weight <= static_cast<int>(radices.size()) && static_cast<int>(result.size()) < limit; ++weight) {
        std::fill(choice.begin(), choice.end(), std::uint8_t(0));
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
    std::vector<std::vector<int>> runRadices(static_cast<std::size_t>(runCount));
    std::vector<std::vector<int>> runPositions(static_cast<std::size_t>(runCount));
    for (std::size_t i = 0; i < plan.radices.size(); ++i) {
        runRadices[static_cast<std::size_t>(plan.runs[i])].push_back(plan.radices[i]);
        runPositions[static_cast<std::size_t>(plan.runs[i])].push_back(int(i));
    }
    std::vector<std::vector<std::vector<std::uint8_t>>> runChoices;
    int variants = 1;
    for (const auto &radices : runRadices) {
        const auto choices = orderedChoices(radices, 64, true);
        variants = std::max(variants, int(choices.size()));
        runChoices.push_back(choices);
    }
    for (int k = 0; k < variants; ++k) {
        std::vector<std::uint8_t> choice(plan.radices.size(), 0);
        for (int run = 0; run < runCount; ++run) {
            const auto &rc = runChoices[static_cast<std::size_t>(run)];
            const auto &selected = rc[static_cast<std::size_t>(k) % rc.size()];
            for (std::size_t j = 0; j < selected.size(); ++j) {
                choice[static_cast<std::size_t>(runPositions[static_cast<std::size_t>(run)][j])] = selected[j];
            }
        }
        plan.choices.push_back(std::move(choice));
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

    std::vector<int> altPositions;
    for (std::size_t at = 0; at < plan.radices.size(); ++at) {
        if (plan.primaryRadices[at] < plan.radices[at]) altPositions.push_back(int(at));
    }
    if (altPositions.empty()) return;

    const std::size_t maxCandidates = static_cast<std::size_t>(std::min(128, budget * 2 + 16));
    const auto usesAlternate = [&](const std::vector<std::uint8_t> &candidate) {
        for (const int at : altPositions) {
            if (candidate[static_cast<std::size_t>(at)] >= plan.primaryRadices[static_cast<std::size_t>(at)]) return true;
        }
        return false;
    };
    std::size_t seedCount = 0;
    const auto appendSeed = [&](const std::vector<std::uint8_t> &candidate) -> bool {
        if (plan.choices.size() >= maxCandidates) return false;
        if (usesAlternate(candidate)
            && std::find(plan.choices.begin(), plan.choices.end(), candidate) == plan.choices.end()) {
            plan.choices.push_back(candidate);
            seedCount = plan.choices.size();
        }
        return plan.choices.size() < maxCandidates;
    };
    const auto appendUnique = [&](const std::vector<std::uint8_t> &candidate) -> bool {
        if (plan.choices.size() >= maxCandidates) return false;
        for (std::size_t s = 0; s < seedCount; ++s) {
            if (plan.choices[s] == candidate) return true;
        }
        plan.choices.push_back(candidate);
        return plan.choices.size() < maxCandidates;
    };

    {
        std::vector<std::uint8_t> allFirstAlt(plan.radices.size(), 0);
        for (const int at : altPositions) {
            allFirstAlt[static_cast<std::size_t>(at)] = std::uint8_t(plan.primaryRadices[static_cast<std::size_t>(at)]);
        }
        if (!appendSeed(allFirstAlt)) return;
    }
    {
        std::vector<std::uint8_t> allSecond(plan.radices.size(), 0);
        for (std::size_t at = 0; at < plan.radices.size(); ++at) {
            allSecond[at] = std::uint8_t(plan.radices[at] > 1 ? 1 : 0);
        }
        if (!appendSeed(allSecond)) return;
    }
    std::vector<std::uint8_t> choice(plan.radices.size(), 0);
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
                const int pos = altPositions[static_cast<std::size_t>(i)];
                for (int reading = plan.primaryRadices[static_cast<std::size_t>(pos)];
                     reading < plan.radices[static_cast<std::size_t>(pos)] && plan.choices.size() < maxCandidates;
                     ++reading) {
                    choice[static_cast<std::size_t>(pos)] = std::uint8_t(reading);
                    appendUnique(choice);
                }
                choice[static_cast<std::size_t>(pos)] = 0;
            }
            return;
        }
        const int nextAltIdx = (altIdx < altCount && altPositions[static_cast<std::size_t>(altIdx)] == at)
            ? altIdx + 1 : altIdx;
        for (int reading = 1; reading < plan.radices[static_cast<std::size_t>(at)] && plan.choices.size() < maxCandidates;
             ++reading) {
            choice[static_cast<std::size_t>(at)] = std::uint8_t(reading);
            self(self, at + 1, remaining - 1,
                 hasAlt || reading >= plan.primaryRadices[static_cast<std::size_t>(at)], nextAltIdx);
        }
        choice[static_cast<std::size_t>(at)] = 0;
        self(self, at + 1, remaining, hasAlt, nextAltIdx);
    };
    for (int weight = 1; weight <= n && plan.choices.size() < maxCandidates; ++weight) {
        std::fill(choice.begin(), choice.end(), std::uint8_t(0));
        visit(visit, 0, weight, false, 0);
    }
}

std::vector<Folded16> allFolds16(std::u16string_view src, bool withIndex, PinyinPlan *census = nullptr)
{
    std::uint32_t mask = 0;
    Folded16 primary = foldPass(src, kPrimary, withIndex, mask, 0);
    std::vector<Folded16> folds;
    folds.push_back(std::move(primary));
    PinyinPlan plan;
    if (mask & maskOf(Script::Han)) {
        plan.sourceRuns.resize(src.size() + 1);
        int run = 0;
        for (std::size_t i = 0; i < src.size(); ++i) {
            plan.sourceRuns[i] = run;
            const char16_t c = src[i];
            if (c == u'/' || muzaiten::native::isUnicodeSpace(static_cast<char32_t>(c))) ++run;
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
    const auto add = [&](Folded16 &&alt) {
        if (folds.size() >= 128) return;
        const bool duplicate = std::any_of(folds.cbegin(), folds.cend(),
                                           [&](const Folded16 &f) { return f.text == alt.text; });
        if (!duplicate) folds.push_back(std::move(alt));
    };

    const std::vector<Group> groups = readingGroups(mask, hanCount);
    std::vector<std::vector<int>> distinct;
    std::vector<std::u16string> hanSoloReadings;
    for (const Group &g : groups) {
        std::vector<int> styles{0};
        std::vector<std::u16string> readings{folds.front().text};
        for (int k = 1; k < g.count; ++k) {
            Styles alone{};
            int variant = 0;
            assign(alone, g.group, k, variant);
            Folded16 alt = fold(alone, variant);
            if (std::find(readings.begin(), readings.end(), alt.text) != readings.end()) continue;
            readings.push_back(alt.text);
            styles.push_back(k);
            add(std::move(alt));
        }
        if (g.group == Script::Han) hanSoloReadings = std::move(readings);
        distinct.push_back(std::move(styles));
    }

    std::vector<std::size_t> establishedSizes;
    std::vector<std::size_t> additionalGroups;
    if (groups.size() >= 2) {
        for (std::size_t g = 0; g < groups.size(); ++g) {
            std::size_t establishedSize = 0;
            for (const int style : distinct[g]) {
                establishedSize += style < groups[g].establishedCount ? 1u : 0u;
            }
            establishedSizes.push_back(establishedSize);
            if (establishedSize < distinct[g].size()) additionalGroups.push_back(g);
        }
    }

    constexpr int combinationLimit = 16;
    const auto enumerate = [&](const std::array<int, 32> &fixedStyles, PinyinPlan *hanPlan = nullptr,
                               int fixedHanVariant = -1) {
        int combinations = 1;
        for (std::size_t g = 0; g < groups.size(); ++g) {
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
                for (std::size_t g = 0; g < groups.size(); ++g) {
                    const int fixed = fixedStyles[unsigned(groups[g].group)];
                    const int count = fixed >= 0 ? 1 : int(establishedSizes[g]);
                    const int style = fixed >= 0 ? fixed : distinct[g][static_cast<std::size_t>(rest % count)];
                    rest /= count;
                    assign(styles, groups[g].group, style, variant);
                    varied += style != 0;
                }
                if (varied >= 2) runCombo(styles, variant);
            }
            return;
        }

        int widest = 1;
        for (std::size_t g = 0; g < groups.size(); ++g) {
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
        if (!additionalGroups.empty()) {
            const auto enumerateAdditional = [&](const auto &self, std::size_t at, bool any,
                                                 std::array<int, 32> &fixed) -> void {
                if (at == additionalGroups.size()) {
                    if (any) enumerate(fixed);
                    return;
                }
                const std::size_t g = additionalGroups[at];
                self(self, at + 1, any, fixed);
                for (std::size_t option = establishedSizes[g]; option < distinct[g].size(); ++option) {
                    const int style = distinct[g][option];
                    fixed[unsigned(groups[g].group)] = style;
                    self(self, at + 1, true, fixed);
                }
                fixed[unsigned(groups[g].group)] = -1;
            };
            enumerateAdditional(enumerateAdditional, 0, false, fixedStyles);
        }
    }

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
        std::vector<int> addedVariants;
        if (emitBudget > 0) {
            std::size_t v = 0;
            for (; v < altPlan.choices.size()
                   && static_cast<int>(addedVariants.size()) < remainingPinyin
                   && folds.size() < 128; ++v) {
                Styles alone{};
                int unused = 0;
                assign(alone, Script::Han, 3, unused);
                Folded16 alt = foldWith(&altPlan, alone, int(v));
                if (std::find(hanSoloReadings.begin(), hanSoloReadings.end(), alt.text) != hanSoloReadings.end()) {
                    continue;
                }
                hanSoloReadings.push_back(alt.text);
                addedVariants.push_back(int(v));
                add(std::move(alt));
            }
            if (v < altPlan.choices.size()) outputCapped = true;
        }
        if (groups.size() >= 2 && !addedVariants.empty() && folds.size() < 128) {
            std::vector<std::size_t> otherAdditionalGroups;
            for (const std::size_t g : additionalGroups) {
                if (groups[g].group != Script::Han) otherAdditionalGroups.push_back(g);
            }
            std::array<int, 32> fixedStyles;
            fixedStyles.fill(-1);
            const auto enumerateOtherAdditional = [&](const auto &self, std::size_t at,
                                                      std::array<int, 32> &fixed, int altVariant) -> void {
                if (folds.size() >= 128) return;
                if (at == otherAdditionalGroups.size()) {
                    enumerate(fixed, &altPlan, altVariant);
                    return;
                }
                const std::size_t g = otherAdditionalGroups[at];
                self(self, at + 1, fixed, altVariant);
                for (std::size_t option = establishedSizes[g]; option < distinct[g].size() && folds.size() < 128; ++option) {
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
            census->choices.resize(static_cast<std::size_t>(basePinyinCount) + addedVariants.size());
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
        out.put(std::u16string_view(kPool + payloadOf(e), lengthOf(e)), unit.src);
        return;
    case Kind::Expand: {
        std::uint32_t mask = 0;
        runPass(kPool + payloadOf(e), static_cast<Size>(lengthOf(e)), kPrimary, unit.src, mask, 0, out, nullptr, 0);
        return;
    }
    case Kind::Drop:
        return;
    }
}

} // namespace Engine

FoldResult fold(std::string_view src)
{
    if (std::string ascii; foldAsciiUtf8(src, ascii)) {
        return {std::move(ascii), identityIndex(src.size())};
    }
    const DecodedSource decoded = decodeSource(src, true);
    std::uint32_t mask = 0;
    if (needsComposition(decoded.u16)) {
        const Composed composed = compose(decoded.u16);
        const Folded16 primary = foldPass(composed.text, kPrimary, true, mask, 0);
        return toUtf8Result(primary.text, primary.index, &composed.map, &decoded.u16ToSrcCp);
    }
    const Folded16 primary = foldPass(decoded.u16, kPrimary, true, mask, 0);
    return toUtf8Result(primary.text, primary.index, nullptr, &decoded.u16ToSrcCp);
}

std::string foldText(std::string_view src)
{
    if (std::string ascii; foldAsciiUtf8(src, ascii)) return ascii;
    const DecodedSource decoded = decodeSource(src, false);
    std::uint32_t mask = 0;
    const std::u16string &input = needsComposition(decoded.u16) ? compose(decoded.u16).text : decoded.u16;
    return muzaiten::native::utf16ToUtf8(foldPass(input, kPrimary, false, mask, 0).text);
}

std::string foldSegments(std::string_view src)
{
    if (std::string ascii; foldAsciiUtf8(src, ascii)) return ascii;
    const DecodedSource decoded = decodeSource(src, false);
    const std::u16string composedText = needsComposition(decoded.u16) ? compose(decoded.u16).text : std::u16string{};
    const std::u16string_view input = composedText.empty() ? std::u16string_view(decoded.u16) : std::u16string_view(composedText);
    const std::vector<Folded16> folds = allFolds16(input, false);
    if (folds.size() == 1) return muzaiten::native::utf16ToUtf8(folds.front().text);
    std::string joined = muzaiten::native::utf16ToUtf8(folds.front().text);
    for (std::size_t k = 1; k < folds.size(); ++k) {
        joined.push_back(kSegmentSeparator);
        joined += muzaiten::native::utf16ToUtf8(folds[k].text);
    }
    return joined;
}

std::vector<FoldResult> foldAll(std::string_view src)
{
    if (std::string ascii; foldAsciiUtf8(src, ascii)) {
        return {{std::move(ascii), identityIndex(src.size())}};
    }
    const DecodedSource decoded = decodeSource(src, true);
    if (!needsComposition(decoded.u16)) {
        const std::vector<Folded16> folds16 = allFolds16(decoded.u16, true);
        std::vector<FoldResult> out;
        out.reserve(folds16.size());
        for (const Folded16 &f : folds16) {
            out.push_back(toUtf8Result(f.text, f.index, nullptr, &decoded.u16ToSrcCp));
        }
        return out;
    }
    const Composed composed = compose(decoded.u16);
    const std::vector<Folded16> folds16 = allFolds16(composed.text, true);
    std::vector<FoldResult> out;
    out.reserve(folds16.size());
    for (const Folded16 &f : folds16) {
        out.push_back(toUtf8Result(f.text, f.index, &composed.map, &decoded.u16ToSrcCp));
    }
    return out;
}

Census census(std::string_view src)
{
    const DecodedSource decoded = decodeSource(src, false);
    const std::u16string composedText = needsComposition(decoded.u16) ? compose(decoded.u16).text : std::u16string{};
    const std::u16string_view text = composedText.empty() ? std::u16string_view(decoded.u16) : std::u16string_view(composedText);
    Engine::PinyinPlan plan;
    const std::vector<Folded16> folds = allFolds16(text, false, &plan);
    Census result;
    result.positions = int(plan.radices.size());
    result.product = plan.product;
    result.variants = std::max(1, int(plan.choices.size()));
    result.capped = plan.capped;
    for (std::size_t i = 1; i < folds.size(); ++i) result.alternateUnits += folds[i].text.size();
    return result;
}

std::uint32_t cacheSignature()
{
    return (kVersion * 0x9E3779B1u) ^ Engine::kDataDigest;
}

} // namespace Search::Fold
