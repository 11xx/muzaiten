// Brahmic readings: the Indic scripts, Sinhala, Myanmar and Khmer.

#include "search/fold/FoldEngine.h"

namespace Search::Fold::Engine {

namespace {

using Spelling = std::u16string;

enum class VowelKind : std::uint8_t { Inherent, Written, None };

struct Syllable {
    Spelling consonant;
    Spelling vowel;
    Spelling coda;
    VowelKind kind = VowelKind::None;
    bool hasConsonant = false;
    bool deleted = false;
    int src = 0;
    int vowelSrc = 0;
    int codaSrc = 0;
    bool nasalCoda = false;

    bool hasCoda() const { return nasalCoda || !coda.empty(); }
};

const BrahmicChar *charOf(char32_t cp, BrahmicReading *reading = nullptr)
{
    for (std::size_t k = 0; k < kBrahmicBlockCount; ++k) {
        const BrahmicBlock &b = kBrahmicBlocks[k];
        if (cp >= b.first && cp <= b.last) {
            if (reading) *reading = b.reading;
            return &kBrahmicChars[b.offset + (cp - b.first)];
        }
    }
    return nullptr;
}

const BrahmicPair *findPair(const BrahmicPair *pairs, std::size_t count, char32_t first, char32_t second)
{
    for (std::size_t k = 0; k < count; ++k) {
        if (pairs[k].first == first && pairs[k].second == second) return &pairs[k];
    }
    return nullptr;
}

void append(Spelling &s, std::u16string_view v)
{
    s.append(v);
}

bool isVowelLetter(char16_t c)
{
    return c == u'a' || c == u'e' || c == u'i' || c == u'o' || c == u'u';
}

void spellVowel(std::u16string_view v, int style, Spelling &out)
{
    for (std::size_t k = 0; k < v.size(); ++k) {
        const char16_t c = v[k];
        if (k + 1 < v.size() && v[k + 1] == c && isVowelLetter(c)) {
            if (style == 3 && (c == u'i' || c == u'u')) {
                const char16_t long_ = c == u'i' ? u'e' : u'o';
                out.push_back(long_);
                out.push_back(long_);
            } else {
                out.push_back(c);
            }
            ++k;
            continue;
        }
        out.push_back(c);
    }
}

bool isSemivowel(const Spelling &consonant)
{
    return consonant.size() == 1
        && (consonant[0] == u'y' || consonant[0] == u'r' || consonant[0] == u'l' || consonant[0] == u'v'
            || consonant[0] == u'w');
}

void deleteSchwas(std::vector<Syllable> &syl, bool keepSemivowelClusters)
{
    const Size n = static_cast<Size>(syl.size());
    if (n < 2) return;
    const auto voiced = [&](Size k) {
        return k >= 0 && k < n && syl[static_cast<std::size_t>(k)].kind != VowelKind::None
            && !syl[static_cast<std::size_t>(k)].deleted;
    };
    Syllable &last = syl[static_cast<std::size_t>(n - 1)];
    const bool afterCluster = syl[static_cast<std::size_t>(n - 2)].kind == VowelKind::None;
    if (last.kind == VowelKind::Inherent && last.hasConsonant && !last.hasCoda()
        && !(keepSemivowelClusters && afterCluster && isSemivowel(last.consonant))) {
        last.deleted = true;
    }
    for (Size k = n - 2; k >= 1; --k) {
        Syllable &s = syl[static_cast<std::size_t>(k)];
        if (s.kind != VowelKind::Inherent || !s.hasConsonant || s.hasCoda()) continue;
        if (voiced(k - 1) && !syl[static_cast<std::size_t>(k - 1)].hasCoda()
            && syl[static_cast<std::size_t>(k + 1)].hasConsonant && voiced(k + 1)) {
            s.deleted = true;
        }
    }
}

char16_t firstLetter(const std::vector<Syllable> &syl, std::size_t k)
{
    return k < syl.size() && !syl[k].consonant.empty() ? syl[k].consonant[0] : char16_t(0);
}

std::u16string_view anusvara(BrahmicReading reading, char16_t next)
{
    if (next == u'p' || next == u'b' || next == u'm' || reading == BrahmicReading::Khmer) return u"m";
    if (reading == BrahmicReading::Bengali) return next == u'k' || next == u'g' ? u"n" : u"ng";
    if (reading == BrahmicReading::South && next == 0) return u"m";
    return u"n";
}

void emitWord(std::vector<Syllable> &syl, int style, BrahmicReading reading, Out &out)
{
    if (style != 2) {
        if (reading == BrahmicReading::North || reading == BrahmicReading::Bengali) {
            deleteSchwas(syl, style == 3);
        } else if (reading == BrahmicReading::Khmer && syl.size() > 1) {
            Syllable &last = syl.back();
            if (last.kind == VowelKind::Inherent && !last.hasCoda()) last.deleted = true;
        }
    }
    for (std::size_t k = 0; k < syl.size(); ++k) {
        Syllable &s = syl[k];
        out.put(std::u16string_view(s.consonant), s.src);
        if (s.kind != VowelKind::None && !s.deleted) {
            Spelling spelled;
            spellVowel(std::u16string_view(s.vowel), style, spelled);
            out.put(std::u16string_view(spelled), s.vowelSrc);
        }
        if (s.nasalCoda) {
            out.put(anusvara(reading, firstLetter(syl, k + 1)), s.codaSrc);
        } else if (!s.coda.empty()) {
            out.put(std::u16string_view(s.coda), s.codaSrc);
        }
    }
    syl.clear();
}

} // namespace

void foldBrahmic(const Unit *u, Size n, int style, Out &out)
{
    std::vector<Syllable> word;
    BrahmicReading reading = BrahmicReading::Plain;
    bool geminateNext = false;
    for (Size k = 0; k < n; ++k) {
        const BrahmicChar *c = k == 0 ? charOf(u[k].cp, &reading) : charOf(u[k].cp);
        if (!c) continue;
        switch (c->role) {
        case BrahmicRole::Consonant:
        case BrahmicRole::Final: {
            Syllable s;
            s.src = u[k].src;
            s.hasConsonant = true;
            std::u16string_view sound = view(style == 3 ? c->alt : c->roman);
            const BrahmicChar *next = k + 1 < n ? charOf(u[k + 1].cp) : nullptr;
            if (next && next->role == BrahmicRole::Nukta) {
                sound = view(c->nukta);
                ++k;
                next = k + 1 < n ? charOf(u[k + 1].cp) : nullptr;
            }
            if (!word.empty() && word.back().kind == VowelKind::None && word.back().hasConsonant && k > 0) {
                for (Size back = k - 1; back >= 0; --back) {
                    const BrahmicChar *prev = charOf(u[back].cp);
                    if (prev && prev->role == BrahmicRole::Consonant) {
                        if (const BrahmicPair *cluster = findPair(kBrahmicClusters, kBrahmicClusterCount,
                                                                  u[back].cp, u[k].cp)) {
                            word.back().consonant.clear();
                            append(word.back().consonant, view(cluster->roman));
                            sound = std::u16string_view();
                        }
                        break;
                    }
                    if (prev && prev->role != BrahmicRole::Virama) break;
                }
            }
            if (geminateNext && !sound.empty()) s.consonant.push_back(sound[0]);
            geminateNext = false;
            append(s.consonant, sound);
            if (c->role == BrahmicRole::Final) {
                s.kind = VowelKind::None;
                word.push_back(std::move(s));
                break;
            }
            while (next && next->role == BrahmicRole::Medial) {
                append(s.consonant, view(style == 2 ? next->alt : next->roman));
                ++k;
                next = k + 1 < n ? charOf(u[k + 1].cp) : nullptr;
            }
            if (next && next->role == BrahmicRole::Sign) {
                ++k;
                std::u16string_view vowel = view(next->roman);
                if (k + 1 < n) {
                    if (const BrahmicPair *merged = findPair(kBrahmicMerges, kBrahmicMergeCount, u[k].cp, u[k + 1].cp)) {
                        vowel = view(merged->roman);
                        ++k;
                    }
                }
                append(s.vowel, vowel);
                s.kind = VowelKind::Written;
                s.vowelSrc = u[k].src;
            } else if (next && next->role == BrahmicRole::Virama) {
                ++k;
                s.kind = VowelKind::None;
            } else {
                s.vowel.push_back(c->inherent);
                s.kind = VowelKind::Inherent;
                s.vowelSrc = s.src;
            }
            word.push_back(std::move(s));
            break;
        }
        case BrahmicRole::Vowel: {
            Syllable s;
            s.src = s.vowelSrc = u[k].src;
            append(s.vowel, view(c->roman));
            s.kind = VowelKind::Written;
            word.push_back(std::move(s));
            break;
        }
        case BrahmicRole::Sign: {
            Syllable s;
            s.src = s.vowelSrc = u[k].src;
            append(s.vowel, view(c->roman));
            s.kind = VowelKind::Written;
            word.push_back(std::move(s));
            break;
        }
        case BrahmicRole::Anusvara:
        case BrahmicRole::Candrabindu:
        case BrahmicRole::Visarga:
            if (word.empty()) break;
            word.back().codaSrc = u[k].src;
            if (c->role == BrahmicRole::Visarga) word.back().coda.push_back(u'h');
            else if (c->role == BrahmicRole::Anusvara) word.back().nasalCoda = true;
            else word.back().coda.push_back(u'n');
            break;
        case BrahmicRole::Geminate:
            geminateNext = true;
            break;
        default:
            break;
        }
    }
    emitWord(word, style, reading, out);
}

} // namespace Search::Fold::Engine
