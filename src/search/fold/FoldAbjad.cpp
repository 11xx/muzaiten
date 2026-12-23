// Readings of the abjads: Arabic (with Persian, Urdu, Kurdish and Pashto
// letters), Hebrew (with Yiddish), Syriac and Thaana.

#include "search/fold/FoldEngine.h"

namespace Search::Fold::Engine {

namespace {

using Spelling = std::u16string;

const AbjadChar *abjadOf(char32_t cp)
{
    for (std::size_t k = 0; k < kAbjadBlockCount; ++k) {
        const AbjadBlock &b = kAbjadBlocks[k];
        if (cp >= b.first && cp <= b.last) return &kAbjadChars[b.offset + (cp - b.first)];
    }
    return nullptr;
}

bool isMark(AbjadRole r)
{
    return r >= AbjadRole::Vowel;
}

struct Letter {
    const AbjadChar *c = nullptr;
    char32_t cp = 0;
    int src = 0;
    Spelling vowel;
    bool shadda = false;
    bool sukun = false;
    bool dagesh = false;
    bool shinDot = false;
    bool sinDot = false;
    bool geresh = false;
    bool sheva = false;

    AbjadRole role() const { return c->role; }
};

using Letters = std::vector<Letter>;

void append(Spelling &s, std::u16string_view v)
{
    s.append(v);
}

Letters lettersOf(const Unit *u, Size n, bool &pointed)
{
    Letters word;
    word.reserve(static_cast<std::size_t>(n));
    pointed = false;
    for (Size k = 0; k < n; ++k) {
        const AbjadChar *c = abjadOf(u[k].cp);
        if (!c || c->role == AbjadRole::None) continue;
        if (!isMark(c->role)) {
            Letter l;
            l.c = c;
            l.cp = u[k].cp;
            l.src = u[k].src;
            word.push_back(std::move(l));
            continue;
        }
        if (word.empty()) continue;
        Letter &l = word.back();
        switch (c->role) {
        case AbjadRole::Vowel:
            append(l.vowel, view(c->value[0]));
            pointed = true;
            break;
        case AbjadRole::Shadda: l.shadda = true; break;
        case AbjadRole::Sukun: l.sukun = true; break;
        case AbjadRole::Dagesh: l.dagesh = true; break;
        case AbjadRole::ShinDot: l.shinDot = true; break;
        case AbjadRole::SinDot: l.sinDot = true; break;
        case AbjadRole::Geresh: l.geresh = true; break;
        case AbjadRole::Sheva:
            l.sheva = true;
            pointed = true;
            break;
        default:
            break;
        }
    }
    return word;
}

bool endsWithVowel(const Out &out, Size start)
{
    if (out.size() <= start) return false;
    const char16_t c = out.last();
    return c == u'a' || c == u'e' || c == u'i' || c == u'o' || c == u'u';
}

bool isConsonantRole(AbjadRole r)
{
    return r == AbjadRole::Consonant || r == AbjadRole::Ain || r == AbjadRole::Hamza || r == AbjadRole::He
        || r == AbjadRole::Shin;
}

void putDoubled(std::u16string_view s, bool doubled, int src, Out &out)
{
    if (doubled && !s.empty()) out.put(s[0], src);
    out.put(s, src);
}

} // namespace

void foldArabic(const Unit *u, Size n, int style, Out &out)
{
    bool pointed = false;
    const Letters w = lettersOf(u, n, pointed);
    const std::size_t count = w.size();
    const Size start = out.size();
    const int s = style - 1;
    std::size_t first = 0;
    if (count > 2 && w[0].cp == U'ا' && w[1].cp == U'ل') {
        out.put(kArabicArticle[s], w[0].src);
        first = 2;
    }
    for (std::size_t k = first; k < count; ++k) {
        const Letter &l = w[k];
        const Letter *next = k + 1 < count ? &w[k + 1] : nullptr;
        const bool atStart = k == first;
        const std::u16string_view vowel(l.vowel);
        const std::u16string_view before = k > first ? std::u16string_view(w[k - 1].vowel) : std::u16string_view();
        const bool lengthens = vowel.empty() && !l.shadda && !l.sukun
            && ((l.role() == AbjadRole::Waw && before == u"u") || (l.role() == AbjadRole::Yeh && before == u"i"));
        if (lengthens) continue;
        switch (l.role()) {
        case AbjadRole::Consonant:
        case AbjadRole::Ain:
            putDoubled(view(l.c->value[s]), l.shadda, l.src, out);
            if (!vowel.empty()) out.put(vowel, l.src);
            else if (style >= 2 && atStart && !l.sukun && next && isConsonantRole(next->role())) out.put(u'a', l.src);
            break;
        case AbjadRole::Alef:
            if (!vowel.empty()) out.put(vowel, l.src);
            else if (atStart || !endsWithVowel(out, start)) out.put(l.c->value[s], l.src);
            break;
        case AbjadRole::Waw:
            if (!vowel.empty() || atStart || endsWithVowel(out, start)
                || (next && next->role() == AbjadRole::Alef)) {
                putDoubled(u"w", l.shadda, l.src, out);
                out.put(vowel, l.src);
            } else {
                out.put(kArabicWaw[s], l.src);
            }
            break;
        case AbjadRole::Yeh:
            if (!vowel.empty() || atStart || endsWithVowel(out, start)
                || (next && next->role() == AbjadRole::Alef)) {
                putDoubled(u"y", l.shadda, l.src, out);
                out.put(vowel, l.src);
            } else {
                out.put(next ? kArabicYeh[s] : kArabicYeh[0], l.src);
            }
            break;
        case AbjadRole::Maksura:
            out.put(u'a', l.src);
            break;
        case AbjadRole::Marbuta:
            if (next) out.put(u't', l.src);
            else out.put(kArabicMarbuta[s], l.src);
            break;
        case AbjadRole::Hamza:
            out.put(vowel, l.src);
            break;
        case AbjadRole::VowelLetter:
            out.put(l.c->value[s], l.src);
            break;
        default:
            break;
        }
    }
}

void foldHebrew(const Unit *u, Size n, int style, Out &out)
{
    bool pointed = false;
    const Letters w = lettersOf(u, n, pointed);
    const std::size_t count = w.size();
    const Size start = out.size();
    const int s = style - 1;
    for (std::size_t k = 0; k < count; ++k) {
        const Letter &l = w[k];
        const Letter *next = k + 1 < count ? &w[k + 1] : nullptr;
        const bool atStart = k == 0;
        const std::u16string_view vowel = l.sheva ? (atStart ? std::u16string_view(u"e") : std::u16string_view())
                                                  : std::u16string_view(l.vowel);
        const bool guessA = !pointed && style == 2 && atStart && next && isConsonantRole(next->role());
        switch (l.role()) {
        case AbjadRole::Consonant:
        case AbjadRole::Shin: {
            std::u16string_view spelled = view(l.c->value[s]);
            if (l.role() == AbjadRole::Shin && l.sinDot) spelled = u"s";
            if (l.geresh && l.c->geresh.len) spelled = view(l.c->geresh);
            else if (l.c->soft.len && !atStart && !l.dagesh && (pointed || style == 1)) spelled = view(l.c->soft);
            out.put(spelled, l.src);
            if (!vowel.empty()) out.put(vowel, l.src);
            else if (guessA) out.put(u'a', l.src);
            break;
        }
        case AbjadRole::Alef:
        case AbjadRole::Ain:
            if (!vowel.empty()) out.put(vowel, l.src);
            else if (!pointed && (!next || (atStart && style == 2))) out.put(u'a', l.src);
            break;
        case AbjadRole::Waw:
            if (l.dagesh && vowel.empty() && !atStart) out.put(u'u', l.src);
            else if (vowel == u"o" && !atStart) out.put(u'o', l.src);
            else if (!vowel.empty()) {
                out.put(u'v', l.src);
                out.put(vowel, l.src);
            } else if (next && next->role() == AbjadRole::Waw) {
                out.put(u'v', l.src);
                ++k;
            } else if (atStart || endsWithVowel(out, start)) {
                out.put(u'v', l.src);
            } else {
                out.put(u'o', l.src);
            }
            break;
        case AbjadRole::Yeh:
            if (!vowel.empty()) {
                out.put(u'y', l.src);
                out.put(vowel, l.src);
            } else if (next && next->role() == AbjadRole::Yeh) {
                out.put(atStart || endsWithVowel(out, start) ? std::u16string_view(u"y")
                                                             : std::u16string_view(style == 1 ? u"ay" : u"ai"),
                        l.src);
                ++k;
            } else if (atStart || endsWithVowel(out, start)) {
                if (!(endsWithVowel(out, start) && out.last() == u'i')) out.put(u'y', l.src);
            } else {
                out.put(u'i', l.src);
            }
            break;
        case AbjadRole::He:
            if (!next && !l.dagesh && vowel.empty()) {
                if (!endsWithVowel(out, start)) out.put(kHebrewFinalHe[s], l.src);
                else if (style == 2) out.put(u'h', l.src);
            } else {
                out.put(u'h', l.src);
                if (!vowel.empty()) out.put(vowel, l.src);
                else if (guessA) out.put(u'a', l.src);
            }
            break;
        default:
            break;
        }
    }
}

void foldSyriac(const Unit *u, Size n, Out &out)
{
    bool pointed = false;
    const Letters w = lettersOf(u, n, pointed);
    const Size start = out.size();
    for (std::size_t k = 0; k < w.size(); ++k) {
        const Letter &l = w[k];
        const std::u16string_view vowel(l.vowel);
        const bool atStart = k == 0;
        switch (l.role()) {
        case AbjadRole::Consonant:
            out.put(l.c->value[0], l.src);
            out.put(vowel, l.src);
            break;
        case AbjadRole::Alef:
        case AbjadRole::Ain:
            if (!vowel.empty()) out.put(vowel, l.src);
            else if (atStart || k + 1 == w.size()) out.put(u'a', l.src);
            break;
        case AbjadRole::Waw:
        case AbjadRole::Yeh: {
            const bool consonant = !vowel.empty() || atStart || endsWithVowel(out, start);
            if (consonant) out.put(l.role() == AbjadRole::Waw ? u'w' : u'y', l.src);
            else out.put(l.role() == AbjadRole::Waw ? u'u' : u'i', l.src);
            out.put(vowel, l.src);
            break;
        }
        default:
            break;
        }
    }
}

void foldThaana(const Unit *u, Size n, Out &out)
{
    bool pointed = false;
    const Letters w = lettersOf(u, n, pointed);
    for (const Letter &l : w) {
        if (l.role() == AbjadRole::Consonant) out.put(l.c->value[0], l.src);
        out.put(std::u16string_view(l.vowel), l.src);
    }
}

} // namespace Search::Fold::Engine
