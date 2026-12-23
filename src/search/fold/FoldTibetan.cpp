// Tibetan read as Wylie transliteration.

#include "search/fold/FoldEngine.h"

#include <algorithm>
#include <initializer_list>

namespace Search::Fold::Engine {

namespace {

struct Stack {
    char32_t base = 0;
    bool subjoined = false;
    int src = 0;
    std::vector<Str> letters;
    std::vector<Str> vowels;
};

bool isPrefixLetter(char32_t cp)
{
    return cp == 0x0F42 || cp == 0x0F51 || cp == 0x0F56 || cp == 0x0F58 || cp == 0x0F60;
}

bool prefixes(char32_t prefix, char32_t root)
{
    const auto in = [root](std::initializer_list<char32_t> roots) {
        return std::find(roots.begin(), roots.end(), root) != roots.end();
    };
    switch (prefix) {
    case 0x0F42:
        return in({0x0F45, 0x0F49, 0x0F4F, 0x0F51, 0x0F53, 0x0F59, 0x0F5E, 0x0F5F, 0x0F61, 0x0F64, 0x0F66});
    case 0x0F51:
        return in({0x0F40, 0x0F42, 0x0F44, 0x0F54, 0x0F56, 0x0F58});
    case 0x0F56:
        return in({0x0F40, 0x0F42, 0x0F45, 0x0F4F, 0x0F51, 0x0F59, 0x0F5E, 0x0F5F, 0x0F64, 0x0F66});
    case 0x0F58:
        return in({0x0F41, 0x0F42, 0x0F44, 0x0F46, 0x0F47, 0x0F49, 0x0F50, 0x0F51, 0x0F53, 0x0F5A, 0x0F5B});
    case 0x0F60:
        return in({0x0F41, 0x0F42, 0x0F46, 0x0F47, 0x0F50, 0x0F51, 0x0F55, 0x0F56, 0x0F5A, 0x0F5B});
    default:
        return false;
    }
}

bool isSuffixLetter(char32_t cp)
{
    return cp == 0x0F42 || cp == 0x0F44 || cp == 0x0F51 || cp == 0x0F53 || cp == 0x0F56 || cp == 0x0F58
        || cp == 0x0F60 || cp == 0x0F62 || cp == 0x0F63 || cp == 0x0F66;
}

bool readsRootFirst(char32_t first, char32_t second, char32_t third)
{
    return third == 0x0F66 && ((first == 0x0F58 && second == 0x0F44) || (first == 0x0F56 && second == 0x0F42));
}

const TibetanChar &tibetanOf(char32_t cp)
{
    static const TibetanChar none{TibetanRole::None, {0, 0}};
    return cp >= 0x0F00 && cp <= 0x0FFF ? kTibetanChars[cp - 0x0F00] : none;
}

std::size_t rootOf(const std::vector<Stack> &stacks)
{
    for (std::size_t k = 0; k < stacks.size(); ++k) {
        if (!stacks[k].vowels.empty()) return k;
    }
    for (std::size_t k = 0; k < stacks.size(); ++k) {
        if (stacks[k].subjoined) return k;
    }
    const auto plain = [&](std::size_t k) { return !stacks[k].subjoined; };
    if (stacks.size() >= 4) return 1;
    if (stacks.size() == 3) {
        const bool prefixed = plain(0) && prefixes(stacks[0].base, stacks[1].base) && isSuffixLetter(stacks[2].base);
        return prefixed && !readsRootFirst(stacks[0].base, stacks[1].base, stacks[2].base) ? 1 : 0;
    }
    if (stacks.size() == 2 && !isSuffixLetter(stacks[1].base) && prefixes(stacks[0].base, stacks[1].base)) return 1;
    return 0;
}

void foldSyllable(std::vector<Stack> &stacks, std::vector<Str> &coda, int codaSrc, int style, Out &out)
{
    if (stacks.empty()) return;
    const std::size_t root = rootOf(stacks);
    for (std::size_t k = 0; k < stacks.size(); ++k) {
        const Stack &s = stacks[k];
        for (const Str letter : s.letters) {
            if (style == 2 && view(letter) == u"'") continue;
            out.put(letter, s.src);
        }
        if (k < root && (k + 1 < root || !isPrefixLetter(s.base) || s.subjoined)) out.put(u'a', s.src);
        if (k != root) continue;
        if (s.vowels.empty()) out.put(u'a', s.src);
        for (const Str vowel : s.vowels) out.put(vowel, s.src);
    }
    for (const Str c : coda) out.put(c, codaSrc);
    stacks.clear();
    coda.clear();
}

} // namespace

void foldTibetan(const Unit *u, Size n, int style, Out &out)
{
    std::vector<Stack> stacks;
    std::vector<Str> coda;
    int codaSrc = 0;
    for (Size k = 0; k < n; ++k) {
        const TibetanChar &c = tibetanOf(u[k].cp);
        switch (c.role) {
        case TibetanRole::Base: {
            Stack s;
            s.base = u[k].cp;
            s.src = u[k].src;
            s.letters.push_back(c.roman);
            stacks.push_back(std::move(s));
            break;
        }
        case TibetanRole::Subjoined:
            if (stacks.empty()) break;
            stacks.back().letters.push_back(c.roman);
            stacks.back().subjoined = true;
            break;
        case TibetanRole::Vowel:
            if (!stacks.empty()) stacks.back().vowels.push_back(c.roman);
            break;
        case TibetanRole::Coda:
            coda.push_back(c.roman);
            codaSrc = u[k].src;
            break;
        case TibetanRole::Tsheg:
            foldSyllable(stacks, coda, codaSrc, style, out);
            break;
        case TibetanRole::None:
            break;
        }
    }
    foldSyllable(stacks, coda, codaSrc, style, out);
}

} // namespace Search::Fold::Engine
