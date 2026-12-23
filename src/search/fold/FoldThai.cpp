// Thai and Lao readings.

#include "search/fold/FoldEngine.h"

#include <algorithm>

namespace Search::Fold::Engine {

namespace {

struct Letter {
    const ThaiChar *c;
    char16_t cp;
    int src;
};

using Syllable = std::u16string;

bool isLowSonorant(char16_t t)
{
    return t == u'ง' || t == u'ญ' || t == u'น' || t == u'ม' || t == u'ย' || t == u'ร' || t == u'ล' || t == u'ว';
}

bool isClusterPair(char16_t first, char16_t second)
{
    switch (second) {
    case u'ร':
        return first == u'ก' || first == u'ข' || first == u'ค' || first == u'ต' || first == u'ป' || first == u'พ'
            || first == u'ท' || first == u'บ' || first == u'ด' || first == u'ฟ' || first == u'ส' || first == u'ศ'
            || first == u'ซ';
    case u'ล':
        return first == u'ก' || first == u'ข' || first == u'ค' || first == u'ป' || first == u'พ' || first == u'บ'
            || first == u'ฟ';
    case u'ว':
        return first == u'ก' || first == u'ข' || first == u'ค';
    default:
        return false;
    }
}

bool isNativeCluster(char16_t first, char16_t second)
{
    const bool velar = first == u'ก' || first == u'ข' || first == u'ค';
    switch (second) {
    case u'ร':
        return velar || first == u'ต' || first == u'ป' || first == u'พ';
    case u'ล':
        return velar || first == u'ป' || first == u'พ';
    case u'ว':
        return velar;
    default:
        return false;
    }
}

class Parser {
public:
    Parser(const Letter *l, Size n, int style, Out &out)
        : m_l(l), m_n(n), m_style(style), m_out(out)
    {
    }

    void run()
    {
        Size i = 0;
        while (i < m_n) {
            const ThaiRole r = role(i);
            if (r == ThaiRole::Repeat) {
                m_out.put(std::u16string_view(m_last), m_l[i].src);
                ++i;
                continue;
            }
            if (r == ThaiRole::Space) {
                m_out.put(u' ', m_l[i].src);
                ++i;
                continue;
            }
            if (r == ThaiRole::Letter) {
                i = vowelLetter(i);
                commit();
                continue;
            }
            if (r != ThaiRole::Consonant && r != ThaiRole::Pre) {
                ++i;
                continue;
            }
            if (const Size muted = silenced(i)) {
                i += muted;
                continue;
            }
            if (const Size length = word(i)) {
                i += length;
                commit();
                continue;
            }
            i = syllable(i);
            commit();
        }
    }

private:
    ThaiRole role(Size j) const { return j < m_n ? m_l[j].c->role : ThaiRole::None; }
    char16_t thai(Size j) const { return j < m_n ? m_l[j].c->thai : char16_t(0); }

    std::u16string_view vowel(ThaiVowel v) const { return view(kThaiVowels[int(v)][m_style]); }
    std::u16string_view initial(Size j) const { return view(m_l[j].c->initial[m_style]); }
    std::u16string_view final(Size j) const { return view(m_l[j].c->final[m_style]); }

    bool isNucleusMark(Size j) const
    {
        const ThaiRole r = role(j);
        return r == ThaiRole::Above || r == ThaiRole::Post || r == ThaiRole::Tone || r == ThaiRole::Cluster;
    }

    bool isVowelO(Size j) const
    {
        if (thai(j) != u'อ' || role(j) != ThaiRole::Consonant || j == 0 || role(j - 1) != ThaiRole::Consonant) {
            return false;
        }
        if (isNucleusMark(j + 1)) return false;
        return !(thai(j + 1) == u'ย' && isNucleusMark(j + 2));
    }

    bool attachesToConsonant(Size j) const
    {
        return isNucleusMark(j) || isVowelO(j);
    }

    bool carriesVowel(Size j, char16_t pre) const
    {
        if (pre == u'ใ' || pre == u'ไ') return false;
        Size k = j + 1;
        const bool toned = role(k) == ThaiRole::Tone;
        while (role(k) == ThaiRole::Tone) ++k;
        if (role(k) == ThaiRole::Above) {
            const ThaiVowel sign = m_l[k].c->vowel;
            if (pre == u'แ') return sign == ThaiVowel::O;
            if (pre != u'เ') return false;
            return sign == ThaiVowel::O || sign == ThaiVowel::I || (sign == ThaiVowel::II && thai(k + 1) == u'ย')
                || (sign == ThaiVowel::UEE && thai(k + 1) == u'อ');
        }
        if (role(k) == ThaiRole::Post) return thai(k) == u'ะ' || (pre == u'เ' && thai(k) == u'า' && thai(k + 1) == u'ะ');
        if (toned) return true;
        if (role(k) != ThaiRole::Consonant || silenced(k)) return false;
        return k + 1 >= m_n || role(k + 1) == ThaiRole::Pre;
    }

    Size bareTail(Size j) const
    {
        Size count = 0;
        for (Size k = j; k < m_n; ++k) {
            if (role(k) == ThaiRole::Repeat || role(k + 1) == ThaiRole::Silencer) return count;
            if (role(k) == ThaiRole::Consonant && role(k + 1) == ThaiRole::Consonant
                && role(k + 2) == ThaiRole::Silencer) {
                return count == 0 ? 1 : count;
            }
            if (role(k) != ThaiRole::Consonant || attachesToConsonant(k + 1)) return -1;
            ++count;
        }
        return count;
    }

    bool isFinal(Size j) const
    {
        if (role(j) != ThaiRole::Consonant || attachesToConsonant(j + 1)) return false;
        if (role(j + 1) == ThaiRole::Consonant && isNativeCluster(thai(j), thai(j + 1))
            && attachesToConsonant(j + 2)) {
            return false;
        }
        const Size tail = bareTail(j);
        if (tail == 3 && (thai(j) == u'ย' || thai(j) == u'ว')) return true;
        return tail < 0 || tail == 1 || tail >= 4;
    }

    const Word *wordAt(Size i, Size &length)
    {
        if (m_keys.empty()) {
            m_keys.reserve(static_cast<std::size_t>(m_n));
            for (Size k = 0; k < m_n; ++k) m_keys.push_back(m_l[k].cp);
        }
        const std::u16string_view keys(m_keys);
        for (Size len = std::min<Size>(kThaiLongest, m_n - i); len >= 2; --len) {
            if (const Word *w = findWord(kThaiWords, kThaiWordCount,
                                         keys.substr(static_cast<std::size_t>(i), static_cast<std::size_t>(len)))) {
                length = len;
                return w;
            }
        }
        return nullptr;
    }

    Size word(Size i)
    {
        Size len = 0;
        if (const Word *w = wordAt(i, len)) {
            std::u16string_view reading = view(w->value);
            const std::size_t space = reading.find(u' ');
            if (space != std::u16string_view::npos) {
                reading = m_style == 0 ? reading.substr(0, space) : reading.substr(space + 1);
            }
            const Size rSize = static_cast<Size>(reading.size());
            for (Size r = 0; r < rSize; ++r) {
                const std::u16string_view letter = reading.substr(static_cast<std::size_t>(r), 1);
                m_syllable.append(letter);
                m_out.put(letter, m_l[i + ((2 * r + 1) * len) / (2 * rSize)].src);
            }
            return len;
        }
        return 0;
    }

    bool startsWord(Size i)
    {
        Size len = 0;
        return wordAt(i, len) != nullptr;
    }

    Size silenced(Size j) const
    {
        if (role(j) != ThaiRole::Consonant) return 0;
        if (role(j + 1) == ThaiRole::Silencer) return 2;
        if ((role(j + 1) == ThaiRole::Above || role(j + 1) == ThaiRole::Consonant)
            && role(j + 2) == ThaiRole::Silencer) {
            return 3;
        }
        return 0;
    }

    Size vowelLetter(Size i)
    {
        const Letter &letter = m_l[i++];
        while (role(i) == ThaiRole::Tone) ++i;
        if (letter.c->vowel == ThaiVowel::RUE && isFinal(i) && !silenced(i)) {
            put(vowel(ThaiVowel::RI), letter.src);
            put(final(i), m_l[i].src);
            return i + 1;
        }
        put(vowel(letter.c->vowel), letter.src);
        return i;
    }

    void skipTones(Size &i) const
    {
        while (i < m_n && role(i) == ThaiRole::Tone) ++i;
    }

    void put(std::u16string_view s, int src)
    {
        m_syllable.append(s);
        m_out.put(s, src);
    }

    void commit()
    {
        if (!m_syllable.empty()) m_last = m_syllable;
        m_syllable.clear();
    }

    Size syllable(Size i)
    {
        char16_t pre = 0;
        int preSrc = 0;
        if (role(i) == ThaiRole::Pre) {
            pre = thai(i);
            preSrc = m_l[i].src;
            ++i;
            if (role(i) != ThaiRole::Consonant) {
                put(vowel(pre == u'แ' ? ThaiVowel::AE : pre == u'โ' ? ThaiVowel::O
                          : pre == u'เ' ? ThaiVowel::E : ThaiVowel::AI), preSrc);
                return i;
            }
        }

        Size onset = i++;
        if (thai(onset) == u'ห' && (role(i) == ThaiRole::Cluster
                                    || (role(i) == ThaiRole::Consonant && isLowSonorant(thai(i))))) {
            onset = i++;
        } else if (thai(onset) == u'อ' && thai(i) == u'ย' && role(i) == ThaiRole::Consonant) {
            onset = i++;
        }
        if (m_style == 0 && pre != 0 && role(i) == ThaiRole::Consonant && !isClusterPair(thai(onset), thai(i))
            && carriesVowel(i, pre)) {
            put(initial(onset), m_l[onset].src);
            put(vowel(ThaiVowel::ImplicitA), m_l[onset].src);
            onset = i++;
        }
        skipTones(i);
        std::u16string_view onsetText = initial(onset);
        std::u16string_view clusterText;
        int clusterSrc = 0;
        if (role(i) == ThaiRole::Cluster) {
            clusterText = initial(i);
            clusterSrc = m_l[i++].src;
        } else if (role(i) == ThaiRole::Consonant && isClusterPair(thai(onset), thai(i))
                   && !(thai(i) == u'ร' && thai(i + 1) == u'ร')
                   && (pre != 0 || attachesToConsonant(i + 1) || role(i + 1) == ThaiRole::Consonant)) {
            const bool uaVowel = thai(i) == u'ว' && pre == 0 && !attachesToConsonant(i + 1);
            if (!uaVowel) {
                const char16_t first = thai(onset);
                if (thai(i) == u'ร' && first == u'ท') {
                    onsetText = u"s";
                } else if (!(thai(i) == u'ร' && (first == u'ส' || first == u'ศ' || first == u'ซ'))) {
                    clusterText = initial(i);
                    clusterSrc = m_l[i].src;
                }
                ++i;
            }
        }
        put(onsetText, m_l[onset].src);
        if (!clusterText.empty()) put(clusterText, clusterSrc);
        skipTones(i);

        ThaiVowel v = ThaiVowel::ImplicitA;
        int vowelSrc = pre ? preSrc : m_l[onset].src;
        ThaiVowel above = ThaiVowel::Count;
        if (role(i) == ThaiRole::Above) {
            above = m_l[i].c->vowel;
            vowelSrc = m_l[i].src;
            ++i;
            skipTones(i);
        }
        bool needFinal = false;
        bool open = false;
        if (pre == u'เ') {
            if (above == ThaiVowel::II && thai(i) == u'ย') { v = ThaiVowel::IA; ++i; }
            else if (above == ThaiVowel::UEE && thai(i) == u'อ') { v = ThaiVowel::UEA; ++i; }
            else if (above == ThaiVowel::O && thai(i) == u'า' && role(i) == ThaiRole::Post) { v = ThaiVowel::AO; ++i; }
            else if (above == ThaiVowel::I) { v = ThaiVowel::OE; needFinal = true; }
            else if (above == ThaiVowel::O) { v = ThaiVowel::E; needFinal = true; }
            else if (above == ThaiVowel::IA) v = ThaiVowel::IA;
            else if (thai(i) == u'า' && role(i) == ThaiRole::Post) {
                ++i;
                if (thai(i) == u'ะ') { v = ThaiVowel::O; ++i; }
                else v = ThaiVowel::AO;
                open = true;
            } else if (thai(i) == u'อ' && role(i) == ThaiRole::Consonant) { v = ThaiVowel::OE; ++i; }
            else if (thai(i) == u'ะ') { v = ThaiVowel::E; ++i; open = true; }
            else if (thai(i) == u'ย' && role(i) == ThaiRole::Consonant && !attachesToConsonant(i + 1)) {
                v = ThaiVowel::OEI;
                ++i;
                open = true;
            } else v = ThaiVowel::E;
            if (v == ThaiVowel::AO) open = true;
            if (thai(i) == u'ะ') { ++i; open = true; }
        } else if (pre == u'แ') {
            v = ThaiVowel::AE;
            needFinal = above == ThaiVowel::O;
            if (thai(i) == u'ะ') { ++i; open = true; }
        } else if (pre == u'โ') {
            v = ThaiVowel::O;
            if (thai(i) == u'ะ') { ++i; open = true; }
        } else if (pre == u'ใ' || pre == u'ไ') {
            v = ThaiVowel::AI;
            open = true;
            if (thai(i) == u'ย' && role(i) == ThaiRole::Consonant && !attachesToConsonant(i + 1)) ++i;
        } else if (above != ThaiVowel::Count) {
            if (above == ThaiVowel::O && i < m_n && m_l[i].cp == u'อ' && role(i) == ThaiRole::Consonant
                && isFinal(i + 1)) {
                v = ThaiVowel::O;
                needFinal = true;
                ++i;
            } else if ((above == ThaiVowel::A || above == ThaiVowel::O) && thai(i) == u'ว' && role(i) == ThaiRole::Consonant) {
                v = ThaiVowel::UA;
                ++i;
                if (thai(i) == u'ะ') ++i;
            } else {
                v = above;
                needFinal = above == ThaiVowel::A;
                if (above == ThaiVowel::UEE && thai(i) == u'อ' && role(i) == ThaiRole::Consonant) ++i;
            }
        } else if (role(i) == ThaiRole::Post) {
            const char16_t p = thai(i++);
            v = p == u'ำ' ? ThaiVowel::AM : ThaiVowel::A;
            open = p != u'า';
            vowelSrc = m_l[i - 1].src;
        } else if (thai(i) == u'ฤ') {
            v = ThaiVowel::RI;
            vowelSrc = m_l[i].src;
            ++i;
        } else if (thai(i) == u'อ' && role(i) == ThaiRole::Consonant && !attachesToConsonant(i + 1)) {
            v = ThaiVowel::OO;
            vowelSrc = m_l[i].src;
            ++i;
        } else if (thai(i) == u'ว' && role(i) == ThaiRole::Consonant && !attachesToConsonant(i + 1)
                   && (role(i + 1) == ThaiRole::Consonant || i + 1 >= m_n)) {
            v = ThaiVowel::UA;
            vowelSrc = m_l[i].src;
            ++i;
        } else if (thai(i) == u'ร' && thai(i + 1) == u'ร') {
            v = ThaiVowel::A;
            vowelSrc = m_l[i].src;
            i += 2;
            if (!isFinal(i)) {
                put(vowel(v), vowelSrc);
                m_out.put(u'n', vowelSrc);
                m_syllable.push_back(u'n');
                return i;
            }
            needFinal = true;
        } else if (isFinal(i)) {
            v = ThaiVowel::ImplicitO;
            needFinal = true;
        }
        skipTones(i);
        const std::u16string_view spelled = vowel(v);
        put(spelled, vowelSrc);

        if (!open && (needFinal || (isFinal(i) && !startsWord(i))) && role(i) == ThaiRole::Consonant) {
            const Size f = i++;
            skipTones(i);
            if (role(i) == ThaiRole::Silencer) {
                ++i;
                return i;
            }
            const std::u16string_view value = final(f);
            const bool elided = thai(f) == u'ย' && !spelled.empty() && spelled.back() == u'i';
            if (!elided) put(value, m_l[f].src);
        }
        i += silenced(i);
        while (role(i) == ThaiRole::Silencer || role(i) == ThaiRole::Tone) ++i;
        return i;
    }

    const Letter *m_l;
    Size m_n;
    int m_style;
    Out &m_out;
    Syllable m_syllable;
    Syllable m_last;
    std::u16string m_keys;
};

} // namespace

void foldThai(const Unit *u, Size n, int style, Out &out)
{
    static const ThaiChar space{ThaiRole::Space, ThaiVowel::A, u' ', {{0, 0}, {0, 0}}, {{0, 0}, {0, 0}}};
    std::vector<Letter> letters;
    letters.reserve(static_cast<std::size_t>(n));
    for (Size k = 0; k < n; ++k) {
        const char32_t cp = u[k].cp;
        if (cp == u' ') letters.push_back({&space, u' ', u[k].src});
        else if (cp >= 0x0E00 && cp <= 0x0E7F) letters.push_back({&kThaiChars[cp - 0x0E00], char16_t(cp), u[k].src});
        else if (cp >= 0x0E80 && cp <= 0x0EFF) letters.push_back({&kLaoChars[cp - 0x0E80], char16_t(cp), u[k].src});
    }
    Parser(letters.data(), static_cast<Size>(letters.size()), style - 1, out).run();
}

} // namespace Search::Fold::Engine
