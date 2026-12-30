#include "fold_internal.h"

enum {
    BRAHMIC_STACK_CAP = 64,
    BRAHMIC_SCHOLARLY = 4,
    BRAHMIC_CONS_CAP = 32,
    BRAHMIC_LONG = 5,
    BRAHMIC_LOCAL = 6,
    BURMESE_LOCAL = 7,
    INDIC_NAME = 8,
    TAMIL_NAME = 9,
    TAMIL_LONG = 10,
    KHMER_MAP = 11,
    BRAHMIC_VOWEL_CAP = 16,
};

/* All readings of a token share its letters, including the lookahead for vowel signs and stacked consonants. */
typedef struct brahmic_unit {
    uint32_t cp;
    uint32_t src;
    fold_brahmic_char letter;
    fold_brahmic_reading reading;
    bool known;
    bool merges;
    fold_str merged;
} brahmic_unit;

static void prepare_unit(const fold_tables *t, brahmic_unit *u, uint32_t cp, uint32_t src) {
    u->cp = cp;
    u->src = src;
    u->known = fold_internal_brahmic_char(t, cp, &u->letter, &u->reading);
}

static void prepare_vowels(const fold_tables *t, brahmic_unit *u, size_t n) {
    for (size_t k = 0; k < n; k++) {
        u[k].merges = u[k].known && u[k].letter.role == FOLD_BRAHMIC_SIGN && k + 1 < n &&
                      fold_internal_brahmic_pair(t, &t->brahmic_merges, u[k].cp, u[k + 1].cp, &u[k].merged);
    }
}

static bool letter_at(const brahmic_unit *u, fold_brahmic_char *c) {
    if (!u->known) {
        return false;
    }
    *c = u->letter;
    return true;
}

typedef enum brahmic_vowel_kind {
    BRAHMIC_VOWEL_INHERENT = 0,
    BRAHMIC_VOWEL_WRITTEN = 1,
    BRAHMIC_VOWEL_NONE = 2,
} brahmic_vowel_kind;

typedef struct brahmic_syllable {
    char consonant[BRAHMIC_CONS_CAP];
    size_t consonant_len;
    char vowel[BRAHMIC_VOWEL_CAP];
    size_t vowel_len;
    char coda;
    brahmic_vowel_kind kind;
    bool has_consonant;
    bool deleted;
    bool nasal_coda;
    bool khmer_final;
    bool khmer_cluster;
    bool khmer_closed;
    bool nukta;
    bool local_vowel;
    uint32_t base;
    uint32_t sign;
    uint32_t src;
    uint32_t vowel_src;
    uint32_t coda_src;
} brahmic_syllable;

typedef struct brahmic_pre_sign {
    uint32_t cp;
    uint32_t src;
    fold_str roman;
    bool active;
} brahmic_pre_sign;

static bool brahmic_has_coda(const brahmic_syllable *s) {
    return s->nasal_coda || s->coda != '\0';
}

static bool is_tamil_name(int style) {
    return style == TAMIL_NAME || style == TAMIL_LONG;
}

static void append_chars(char *dst, size_t *len, size_t cap, const char *src, size_t src_len) {
    size_t avail = cap - *len;
    size_t copy = src_len < avail ? src_len : avail;
    if (copy > 0) {
        memcpy(dst + *len, src, copy);
        *len += copy;
    }
}

static void append_view(char *dst, size_t *len, size_t cap, fold_str_view v) {
    append_chars(dst, len, cap, v.data, v.len);
}

static bool is_vowel_letter(char c) {
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u';
}

static void spell_vowel(const char *v, size_t v_len, int style, uint32_t src, fold_out *out) {
    if (style == BRAHMIC_SCHOLARLY) {
        fold_internal_out_put_bytes(out, v, v_len, src);
        return;
    }
    char buf[BRAHMIC_VOWEL_CAP * 2];
    size_t out_len = 0;
    for (size_t k = 0; k < v_len; ++k) {
        char c = v[k];
        if (k + 1 < v_len && v[k + 1] == c && is_vowel_letter(c)) {
            if ((style == 3 || style == BRAHMIC_LONG) && (c == 'i' || c == 'u')) {
                char long_ch = c == 'i' ? 'e' : 'o';
                if (out_len + 2 <= sizeof buf) {
                    buf[out_len++] = long_ch;
                    buf[out_len++] = long_ch;
                }
            } else {
                for (int copies = style == BRAHMIC_LONG ? 2 : 1; copies > 0 && out_len < sizeof buf; --copies) {
                    buf[out_len++] = c;
                }
            }
            ++k;
            continue;
        }
        if (out_len + 1 <= sizeof buf) {
            buf[out_len++] = c;
        }
    }
    fold_internal_out_put_bytes(out, buf, out_len, src);
}

static bool is_semivowel(const brahmic_syllable *s) {
    if (s->consonant_len != 1) {
        return false;
    }
    char c = s->consonant[0];
    return c == 'y' || c == 'r' || c == 'l' || c == 'v' || c == 'w';
}

static bool is_voiced_syllable(const brahmic_syllable *syl, size_t n, size_t k) {
    return k < n && syl[k].kind != BRAHMIC_VOWEL_NONE && !syl[k].deleted;
}

static void delete_schwas(brahmic_syllable *syl, size_t n, bool keep_semivowel_clusters) {
    if (n < 2) {
        return;
    }
    brahmic_syllable *last = &syl[n - 1];
    bool after_cluster = syl[n - 2].kind == BRAHMIC_VOWEL_NONE;
    if (last->kind == BRAHMIC_VOWEL_INHERENT && last->has_consonant && !brahmic_has_coda(last) &&
        !(keep_semivowel_clusters && after_cluster && is_semivowel(last))) {
        last->deleted = true;
    }
    if (n < 3) {
        return;
    }
    for (size_t k = n - 1; k-- > 1;) {
        brahmic_syllable *s = &syl[k];
        if (s->kind != BRAHMIC_VOWEL_INHERENT || !s->has_consonant || brahmic_has_coda(s)) {
            continue;
        }
        if (is_voiced_syllable(syl, n, k - 1) && !brahmic_has_coda(&syl[k - 1]) && syl[k + 1].has_consonant &&
            is_voiced_syllable(syl, n, k + 1)) {
            s->deleted = true;
        }
    }
}

static char first_letter(const brahmic_syllable *syl, size_t n, size_t k) {
    return k < n && syl[k].consonant_len > 0 ? syl[k].consonant[0] : '\0';
}

static fold_str_view anusvara_str(fold_brahmic_reading reading, char next) {
    if (next == 'p' || next == 'b' || next == 'm' || reading == FOLD_BRAHMIC_KHMER) {
        return (fold_str_view){.data = "m", .len = 1};
    }
    if (reading == FOLD_BRAHMIC_BENGALI) {
        return next == 'k' || next == 'g' ? (fold_str_view){.data = "n", .len = 1}
                                          : (fold_str_view){.data = "ng", .len = 2};
    }
    if (reading == FOLD_BRAHMIC_SOUTH && next == '\0') {
        return (fold_str_view){.data = "m", .len = 1};
    }
    return (fold_str_view){.data = "n", .len = 1};
}

static void bengali_consonant(const fold_tables *t, brahmic_syllable *word, size_t k, size_t n, bool assamese,
                              bool local) {
    brahmic_syllable *s = &word[k];
    brahmic_syllable *prev = k > 0 ? &word[k - 1] : NULL;
    bool joined = prev != NULL && prev->kind == BRAHMIC_VOWEL_NONE;
    bool joining = s->kind == BRAHMIC_VOWEL_NONE && k + 1 < n;
    fold_str spelling;
    if (s->nukta) {
        uint32_t before = prev == NULL ? 0 : prev->has_consonant ? prev->sign : prev->base;
        if (s->kind == BRAHMIC_VOWEL_WRITTEN && s->vowel[0] == 'a' &&
            fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BENGALI_I, before)) {
            s->consonant_len = 0;
            return;
        }
        if (prev != NULL && prev->has_consonant && s->kind == BRAHMIC_VOWEL_WRITTEN &&
            fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BENGALI_O, before) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BENGALI_GLIDE, s->base, &spelling)) {
            s->consonant_len = 0;
            append_view(s->consonant, &s->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, spelling));
            return;
        }
        if (prev == NULL || !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BENGALI_WA_VOWEL, prev->base) ||
            !fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BENGALI_GLIDE, s->base, &spelling)) {
            return;
        }
        if (k == 1 || word[k - 2].kind == BRAHMIC_VOWEL_INHERENT) {
            prev->vowel_len = 0;
            if (k > 1) {
                word[k - 2].deleted = true;
            }
        }
    } else if (joining && k == 0 &&
               fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_BENGALI_INITIAL, s->base, word[k + 1].base) &&
               fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BENGALI_INITIAL, s->base, &spelling)) {
        word[k + 1].consonant_len = 0;
    } else if (joined && k == 1 &&
               fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_BENGALI_INITIAL_GLIDE, prev->base, s->base)) {
        s->local_vowel = true;
        if (!fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BENGALI_INITIAL_GLIDE, s->base, &spelling)) {
            return;
        }
    } else if (joined && k > 1 && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_BENGALI_DOUBLE, prev->base, s->base)) {
        s->consonant_len = prev->consonant_len;
        memcpy(s->consonant, prev->consonant, s->consonant_len);
        return;
    } else if (joined || s->consonant_len == 0) {
        return;
    } else if (!(assamese && !joining &&
                 fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_ASSAMESE_ONSET, s->base, &spelling)) &&
               !fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BENGALI_ONSET, s->base, &spelling)) {
        return;
    } else if (!local && !joining && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BENGALI_SIBILANT, s->base)) {
        return;
    }
    s->consonant_len = 0;
    append_view(s->consonant, &s->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, spelling));
}

/* A local o reading uses short i and u. Otherwise retain the long-vowel name spelling. */
static int bengali_common(const fold_tables *t, brahmic_syllable *word, size_t n, bool assamese) {
    bool internal_stack = false;
    for (size_t k = 0; k < n; ++k) {
        if (k > 0 && k + 2 < n && word[k - 1].kind == BRAHMIC_VOWEL_NONE && word[k].kind == BRAHMIC_VOWEL_NONE) {
            internal_stack = true;
        }
        if (word[k].has_consonant && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_ASSAMESE_LETTERS, word[k].base)) {
            assamese = true;
            break;
        }
    }
    /* Multi-letter medial conjuncts favor the traditional name spelling. */
    if (!assamese && internal_stack) {
        return 3;
    }
    fold_str_view inherent = fold_internal_rule_sequence(t, FOLD_SEQUENCE_BRAHMIC_BENGALI_INHERENT, 0);
    bool local = assamese;
    for (size_t k = 0; k < n; ++k) {
        brahmic_syllable *s = &word[k];
        local = local || s->local_vowel;
        if (s->coda == 'n') {
            s->coda = 0;
        }
        fold_str_view vowel = inherent;
        if (s->kind == BRAHMIC_VOWEL_INHERENT) {
            if (s->deleted && !(k > 0 && word[k - 1].kind == BRAHMIC_VOWEL_NONE) && !(assamese && k + 1 < n)) {
                continue;
            }
            s->deleted = false;
        } else if (s->has_consonant || !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BENGALI_A, s->base)) {
            fold_str alt;
            if (s->has_consonant ||
                !fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BENGALI_VOWELS, s->base, &alt)) {
                continue;
            }
            vowel = fold_pool_view(t, alt);
        }
        local = true;
        s->vowel_len = 0;
        append_view(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, vowel);
    }
    for (size_t k = 0; k < n; ++k) {
        if (word[k].has_consonant) {
            bengali_consonant(t, word, k, n, assamese, local);
            local = local || word[k].local_vowel;
        }
    }
    return local ? 1 : 3;
}

/* Name spellings shorten aspirates and preserve a doubled letter before a final silent vowel. */
static void name_spelling(const fold_tables *t, brahmic_syllable *word, size_t n) {
    for (size_t k = 0; k < n; ++k) {
        brahmic_syllable *s = &word[k];
        fold_str roman;
        bool unjoined = k > 0 && word[k - 1].kind != BRAHMIC_VOWEL_NONE;
        if (s->has_consonant && !s->nukta && s->consonant_len &&
            ((unjoined && (s->kind != BRAHMIC_VOWEL_NONE || k + 1 == n) &&
              fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_VOICED_MEDIAL, s->base, &roman)) ||
             ((s->kind != BRAHMIC_VOWEL_NONE || k + 1 == n) &&
              fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_NAME_ONSET, s->base, &roman)))) {
            s->consonant_len = 0;
            append_view(s->consonant, &s->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, roman));
        }
        if (s->kind == BRAHMIC_VOWEL_WRITTEN && s->sign != 0 &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_NAME_VOWEL, s->sign, &roman)) {
            s->vowel_len = 0;
            append_view(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, roman));
        }
        /* The glide in iya is silent in place and family names. */
        if (unjoined && s->kind == BRAHMIC_VOWEL_WRITTEN && s->vowel_len > 0 && s->vowel[0] == 'a' &&
            word[k - 1].vowel_len > 0 && word[k - 1].vowel[word[k - 1].vowel_len - 1] == 'i' &&
            fold_internal_rule_has(t, FOLD_SET_BRAHMIC_NAME_GLIDE, s->base)) {
            s->consonant_len = 0;
        }
        if (k + 1 == n && s->kind == BRAHMIC_VOWEL_NONE &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_MALAYALAM_FINAL, s->base, &roman)) {
            s->kind = BRAHMIC_VOWEL_WRITTEN;
            s->vowel_src = s->src;
            append_view(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, roman));
        }
    }
}

/* A closing y joins its vowel. The i written to break an initial cluster is silent, unless i follows again. */
static void tamil_name(const fold_tables *t, brahmic_syllable *word, size_t n) {
    for (size_t k = 1; k < n; ++k) {
        fold_str roman;
        if (word[k].kind == BRAHMIC_VOWEL_NONE &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_TAMIL_CODA, word[k].base, &roman)) {
            word[k].consonant_len = 0;
            append_view(word[k].consonant, &word[k].consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, roman));
        }
    }
    if (n > 2 && word[0].vowel_len == 1 && word[0].vowel[0] == 'i' && word[1].kind != BRAHMIC_VOWEL_NONE &&
        !(word[1].vowel_len == 1 && word[1].vowel[0] == 'i') &&
        fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_TAMIL_ELIDED, word[0].base, word[1].base)) {
        word[0].deleted = true;
    }
}

static void emit_word(const fold_tables *t, brahmic_syllable *syl, size_t n, int style, fold_brahmic_reading reading,
                      fold_out *out) {
    if (style == INDIC_NAME) {
        name_spelling(t, syl, n);
    } else if (is_tamil_name(style)) {
        tamil_name(t, syl, n);
    }
    if (style != 2) {
        if (reading == FOLD_BRAHMIC_NORTH || reading == FOLD_BRAHMIC_BENGALI) {
            delete_schwas(syl, n, style == 3 || style == INDIC_NAME || style == BRAHMIC_LONG);
            if (reading == FOLD_BRAHMIC_BENGALI && (style == 3 || style == INDIC_NAME) && n > 0 &&
                fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BENGALI_BASE, syl[0].base)) {
                style = bengali_common(t, syl, n, style == INDIC_NAME);
            }
        } else if (reading == FOLD_BRAHMIC_KHMER && n > 1) {
            brahmic_syllable *last = &syl[n - 1];
            if (last->kind == BRAHMIC_VOWEL_INHERENT && !brahmic_has_coda(last)) {
                last->deleted = true;
            }
        }
    }
    for (size_t k = 0; k < n; ++k) {
        const brahmic_syllable *s = &syl[k];
        fold_str roman;
        if (style == BRAHMIC_SCHOLARLY &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_LETTER, s->base, &roman)) {
            fold_str_view spelling = fold_pool_view(t, roman);
            fold_internal_out_put_bytes(out, spelling.data, spelling.len, s->src);
        } else {
            fold_internal_out_put_bytes(out, s->consonant, s->consonant_len, s->src);
        }
        if (s->kind != BRAHMIC_VOWEL_NONE && !s->deleted) {
            int spelling = style;
            if (style == INDIC_NAME) {
                bool closed = k + 2 == n && (syl[k + 1].deleted || syl[k + 1].kind == BRAHMIC_VOWEL_NONE);
                spelling =
                    closed && s->vowel_len == 2 && s->vowel[0] == 'a' && s->vowel[1] == 'a' ? BRAHMIC_SCHOLARLY : 3;
            } else if (style == TAMIL_NAME || ((style == TAMIL_LONG || style == BRAHMIC_LONG) && k + 1 == n)) {
                spelling = 3;
            } else if (style == TAMIL_LONG) {
                spelling = BRAHMIC_LONG;
            }
            spell_vowel(s->vowel, s->vowel_len, spelling, s->vowel_src, out);
        }
        if (s->nasal_coda) {
            fold_str_view av = anusvara_str(reading, first_letter(syl, n, k + 1));
            fold_internal_out_put_bytes(out, av.data, av.len, s->coda_src);
        } else if (s->coda != '\0') {
            fold_internal_out_put_bytes(out, &s->coda, 1, s->coda_src);
        }
    }
}

static void flush_pre_sign(const fold_tables *t, brahmic_pre_sign *pre, brahmic_syllable *word, size_t *word_len) {
    if (!pre->active) {
        return;
    }
    brahmic_syllable s = {
        .kind = BRAHMIC_VOWEL_WRITTEN,
        .src = pre->src,
        .vowel_src = pre->src,
    };
    append_view(s.vowel, &s.vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, pre->roman));
    word[(*word_len)++] = s;
    pre->active = false;
}

static size_t apply_consonant_vowel(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k, bool has_next,
                                    const fold_brahmic_char *next, uint32_t inherent, brahmic_pre_sign *pre,
                                    brahmic_syllable *s) {
    if (has_next && next->role == FOLD_BRAHMIC_SIGN) {
        ++k;
        s->sign = u[k].cp;
        fold_str vowel_str = next->roman;
        fold_str merged;
        if (pre->active && fold_internal_brahmic_pair(t, &t->brahmic_merges, pre->cp, u[k].cp, &merged)) {
            append_view(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, merged));
            pre->active = false;
        } else {
            if (pre->active) {
                append_view(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, pre->roman));
                pre->active = false;
            }
            if (k + 1 < n && u[k].merges) {
                vowel_str = u[k].merged;
                ++k;
            }
            append_view(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, vowel_str));
        }
        s->kind = BRAHMIC_VOWEL_WRITTEN;
        s->vowel_src = u[k].src;
    } else if (has_next && next->role == FOLD_BRAHMIC_VIRAMA) {
        ++k;
        s->kind = BRAHMIC_VOWEL_NONE;
    } else if (pre->active) {
        append_view(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, pre->roman));
        s->kind = BRAHMIC_VOWEL_WRITTEN;
        s->vowel_src = pre->src;
        pre->active = false;
    } else {
        if (inherent != 0u) {
            char utf8[4];
            size_t len = fold_internal_encode_utf8(inherent, utf8);
            append_chars(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, utf8, len);
        }
        s->kind = BRAHMIC_VOWEL_INHERENT;
        s->vowel_src = s->src;
    }
    return k;
}

static bool cluster_spelling(const fold_tables *t, uint32_t first, uint32_t second, int style, fold_str *spelling) {
    if (style == INDIC_NAME && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_NAME_CLUSTER, first, second)) {
        return fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_NAME_CLUSTER, first, spelling);
    }
    if (!fold_internal_brahmic_pair(t, &t->brahmic_clusters, first, second, spelling)) {
        return false;
    }
    if (is_tamil_name(style) && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_TAMIL_NAME_CLUSTER, first, second)) {
        return fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_TAMIL_NAME_CLUSTER, first, spelling);
    }
    if (style == 3 && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_TAMIL_COMMON_CLUSTER, first, second)) {
        return fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_TAMIL_COMMON_CLUSTER, first, spelling);
    }
    return true;
}

static bool ends_in_nasal(const brahmic_syllable *s) {
    if (s->nasal_coda) {
        return true;
    }
    const char *part = s->kind == BRAHMIC_VOWEL_NONE ? s->consonant : s->vowel;
    size_t len = s->kind == BRAHMIC_VOWEL_NONE ? s->consonant_len : s->vowel_len;
    return (len > 0 && (part[len - 1] == 'n' || part[len - 1] == 'm')) ||
           (len > 1 && part[len - 2] == 'n' && part[len - 1] == 'g');
}

/* Canonical mark order puts the low tone between a coda consonant and its killer. */
static size_t burmese_skip_tone(const fold_tables *t, const brahmic_unit *u, size_t n, size_t at) {
    if (at + 1 < n && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_BURMESE_TONE_ASAT, u[at].cp, u[at + 1].cp)) {
        return at + 1;
    }
    return at;
}

/* Pairs with the same first two letters are adjacent, longest spelling first. The compiled-in
 * lists also store those letters as a pair of BMP scalars, in the same order as their UTF-8. */
static uint32_t first_prefix(const fold_tables *t, fold_rule_sequence list, uint32_t first, uint32_t second,
                             char prefix[8], size_t *width) {
    uint32_t lo = 0;
    uint32_t hi = fold_internal_rule_count(t, list);
    const uint32_t *pairs = fold_internal_prefixes(t, list);
    if (pairs != NULL) {
        uint32_t count = hi;
        uint32_t key = (first << 16) | second;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (pairs[mid] < key) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo == count || pairs[lo] != key || first > 0xffffu || second > 0xffffu) {
            return count;
        }
    }
    *width = fold_internal_encode_utf8(first, prefix);
    *width += fold_internal_encode_utf8(second, prefix + *width);
    if (pairs != NULL) {
        return lo;
    }
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        fold_str_view row = fold_internal_rule_sequence(t, list, mid);
        if (row.len < *width || memcmp(row.data, prefix, *width) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static size_t match_word(const fold_tables *t, fold_rule_sequence list, const brahmic_unit *u, size_t n,
                         fold_str_view *reading) {
    if (n < 2) {
        return 0;
    }
    char prefix[8];
    size_t width = 0;
    uint32_t count = fold_internal_rule_count(t, list);
    for (uint32_t i = first_prefix(t, list, u[0].cp, u[1].cp, prefix, &width); i < count; ++i) {
        fold_str_view row = fold_internal_rule_sequence(t, list, i);
        if (row.len <= width || memcmp(row.data, prefix, width) != 0) {
            break;
        }
        size_t end = 2;
        size_t pos = width;
        while (end < n && pos < row.len && row.data[pos] != '=') {
            uint32_t cp = 0;
            size_t step = fold_internal_decode_utf8(row.data, row.len, pos, &cp);
            if (u[end].cp != cp) {
                break;
            }
            ++end;
            pos += step;
        }
        if (pos < row.len && row.data[pos] == '=') {
            *reading = (fold_str_view){.data = row.data + pos + 1, .len = row.len - pos - 1};
            return end;
        }
    }
    return 0;
}

/* A closed rhyme includes its final consonant and killer. Match before merging vowel signs. */
static size_t burmese_rhyme(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k, brahmic_syllable *s) {
    if (n - k < 3) {
        return k;
    }
    char prefix[8];
    size_t width = 0;
    size_t second = burmese_skip_tone(t, u, n, k + 2);
    uint32_t count = fold_internal_rule_count(t, FOLD_SEQUENCE_BRAHMIC_BURMESE_RHYMES);
    uint32_t lo = first_prefix(t, FOLD_SEQUENCE_BRAHMIC_BURMESE_RHYMES, u[k + 1].cp, u[second].cp, prefix, &width);
    for (uint32_t i = lo; i < count; ++i) {
        fold_str_view pair = fold_internal_rule_sequence(t, FOLD_SEQUENCE_BRAHMIC_BURMESE_RHYMES, i);
        if (pair.len <= width || memcmp(pair.data, prefix, width) != 0) {
            break;
        }
        size_t pos = width;
        size_t end = second;
        while (end + 1 < n && pos < pair.len && pair.data[pos] != '=') {
            uint32_t cp = 0;
            size_t len = fold_internal_decode_utf8(pair.data, pair.len, pos, &cp);
            size_t at = burmese_skip_tone(t, u, n, end + 1);
            if (u[at].cp != cp) {
                break;
            }
            end = at;
            pos += len;
        }
        if (end > k && pos < pair.len && pair.data[pos] == '=') {
            append_chars(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, pair.data + pos + 1, pair.len - pos - 1);
            s->vowel_src = u[k + 1].src;
            s->kind = BRAHMIC_VOWEL_WRITTEN;
            return end;
        }
    }
    return k;
}

static void burmese_onset(const fold_tables *t, uint32_t base, uint32_t first, uint32_t medial,
                          const brahmic_syllable *prev, brahmic_syllable *s, fold_str_view sound) {
    fold_str spelling = 0;
    bool has_ha = medial != 0 && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_HA, medial);
    bool palatal = first != 0 && !has_ha &&
                   fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_BURMESE_PALATAL, base, first) &&
                   fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_PALATAL, base, &spelling);
    bool sh = has_ha && fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_WITH_HA, base, &spelling);
    bool voiced = !has_ha && prev != NULL && ends_in_nasal(prev);
    if (!palatal && !sh &&
        !(voiced && fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_VOICED, base, &spelling)) &&
        !fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_ONSET, base, &spelling) && !has_ha) {
        return;
    }
    /* Both contractions consume one medial. A second one, as in shw, survives. */
    char onset[BRAHMIC_CONS_CAP];
    size_t len = 0;
    if (has_ha && s->consonant_len > sound.len) {
        if (!sh) {
            append_chars(onset, &len, sizeof onset, "h", 1);
        }
        --s->consonant_len;
    }
    append_view(onset, &len, sizeof onset, spelling != 0 ? fold_pool_view(t, spelling) : sound);
    size_t skip = sound.len + (palatal ? 1u : 0u);
    if (s->consonant_len > skip) {
        append_chars(onset, &len, sizeof onset, s->consonant + skip, s->consonant_len - skip);
    }
    memcpy(s->consonant, onset, len);
    s->consonant_len = len;
}

/* A stacked stop closes the preceding syllable. A medial w rounds a following closed a to u. */
static size_t burmese_syllable(const fold_tables *t, const brahmic_unit *u, size_t n, size_t start, size_t k,
                               fold_brahmic_char *next, const brahmic_syllable *prev, brahmic_syllable *s,
                               fold_str_view sound, int style) {
    bool local = style == BURMESE_LOCAL;
    fold_str spelling;
    if (next != NULL && next->role == FOLD_BRAHMIC_VIRAMA) {
        if (local && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_STACK, u[k + 1].cp) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_STACK, s->base, &spelling)) {
            s->consonant_len = 0;
            append_view(s->consonant, &s->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, spelling));
        }
        return k;
    }
    burmese_onset(t, s->base, k > start ? u[start + 1].cp : 0, k > start ? u[k].cp : 0, local ? NULL : prev, s, sound);
    if (next != NULL && next->role == FOLD_BRAHMIC_SIGN &&
        ((local && fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_LOCAL_SIGN, u[k + 1].cp, &spelling)) ||
         fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_SIGN, u[k + 1].cp, &spelling))) {
        next->roman = spelling;
    }
    size_t end = burmese_rhyme(t, u, n, k, s);
    if (local && end != k && s->vowel_len == 2 && s->vowel[0] == 'a' && s->consonant_len > 0 &&
        s->consonant[s->consonant_len - 1] == 'w' &&
        fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_ROUNDED, u[k + 1].cp)) {
        if (k > start) {
            --s->consonant_len;
        }
        s->vowel[0] = 'u';
    }
    return end;
}

/* A weak subscript borrows the series from its base. A shifter on the cluster has the final say. */
static uint32_t khmer_series(const fold_tables *t, const brahmic_unit *u, size_t k, uint32_t inherent) {
    fold_brahmic_char base;
    if (k >= 2 && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_WEAK_SUBSCRIPT, u[k].cp) &&
        fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_COENG, u[k - 1].cp) && letter_at(&u[k - 2], &base) &&
        base.role == FOLD_BRAHMIC_CONSONANT) {
        return base.inherent;
    }
    return inherent;
}

static void khmer_onset(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k, brahmic_syllable *s) {
    fold_str spelling;
    if (k + 1 < n && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_COENG, u[k + 1].cp)) {
        s->khmer_cluster = fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_CLUSTER_ONSETS, u[k].cp);
        if (!fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_CLUSTER_BASE, u[k].cp, &spelling)) {
            return;
        }
    } else if (k < 2 || !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_COENG, u[k - 1].cp) ||
               !fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_KHMER_SUBSCRIPT_D, u[k - 2].cp, u[k].cp) ||
               !fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_SUBSCRIPT, u[k].cp, &spelling)) {
        return;
    }
    s->consonant_len = 0;
    append_view(s->consonant, &s->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, spelling));
}

/* Official map spellings take precedence over the everyday vowel of the same series. */
static bool khmer_map_vowel(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k, uint32_t inherent,
                            fold_str *spelling) {
    uint32_t sign = u[k + 1].cp;
    if (inherent == 'o') {
        return fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_MAP_SECOND, sign, spelling);
    }
    return (k + 2 < n && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_INTERNAL_FINALS, u[k + 2].cp) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_MAP_CLOSED, sign, spelling)) ||
           fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_MAP, sign, spelling);
}

static void khmer_vowel(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k, uint32_t inherent, bool map,
                        fold_brahmic_char *next, brahmic_syllable *s) {
    if (next->role != FOLD_BRAHMIC_SIGN && next->role != FOLD_BRAHMIC_VISARGA && next->role != FOLD_BRAHMIC_ANUSVARA) {
        return;
    }
    fold_rule_spelling series =
        inherent == 'o' ? FOLD_SPELLING_BRAHMIC_KHMER_SECOND : FOLD_SPELLING_BRAHMIC_KHMER_FIRST;
    uint32_t sign = u[k + 1].cp;
    fold_str spelling;
    if (map && next->role == FOLD_BRAHMIC_SIGN && khmer_map_vowel(t, u, n, k, inherent, &spelling)) {
        next->roman = spelling;
        return;
    }
    if (k + 2 < n) {
        uint32_t last = u[k + 2].cp;
        bool second = inherent == 'o';
        fold_rule_spelling closed =
            second ? FOLD_SPELLING_BRAHMIC_KHMER_CLOSED_SECOND : FOLD_SPELLING_BRAHMIC_KHMER_CLOSED_FIRST;
        if (next->role == FOLD_BRAHMIC_SIGN && fold_internal_rule_spelling(t, closed, sign, &spelling) &&
            fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_INTERNAL_FINALS, last)) {
            next->roman = spelling;
            return;
        }
        if (second && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_KHMER_SHORT_GLIDE, sign, last)) {
            series = FOLD_SPELLING_BRAHMIC_KHMER_GLIDE;
        } else if (second && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_SHORT_SIGN, sign)) {
            series = fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_SHORT_EA, last)
                         ? FOLD_SPELLING_BRAHMIC_KHMER_EA
                         : FOLD_SPELLING_BRAHMIC_KHMER_SHORT;
        } else if (second && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_KHMER_WIDE, sign, last)) {
            series = FOLD_SPELLING_BRAHMIC_KHMER_WIDE;
        } else if (second && k + 3 < n && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_BANTOC, u[k + 3].cp) &&
                   !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_SHORT_EA, last) &&
                   fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_SHORT, sign, &spelling)) {
            next->roman = spelling;
            return;
        }
    }
    if (!fold_internal_rule_spelling(t, series, sign, &spelling)) {
        return;
    }
    if (next->role == FOLD_BRAHMIC_SIGN) {
        next->roman = spelling;
    } else {
        append_view(s->vowel, &s->vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, spelling));
    }
}

/* A final subscript attached to an onset can carry its own inherent vowel. A bare coda closes the vowel before it. */
static void local_khmer(const fold_tables *t, brahmic_syllable *word, size_t n, bool map) {
    for (size_t k = 1; k < n; ++k) {
        brahmic_syllable *s = &word[k];
        brahmic_syllable *prev = &word[k - 1];
        fold_str roman;
        if (map && s->khmer_closed && prev->vowel_src == prev->src && prev->vowel_len == 1 && prev->vowel[0] == 'o' &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_MAP_BANTOC, s->base, &roman)) {
            prev->vowel_len = 0;
            append_view(prev->vowel, &prev->vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, roman));
        }
        if (!s->khmer_closed && (s->kind != BRAHMIC_VOWEL_INHERENT || brahmic_has_coda(s))) {
            continue;
        }
        if (prev->kind == BRAHMIC_VOWEL_NONE && prev->khmer_cluster) {
            s->kind = BRAHMIC_VOWEL_WRITTEN;
            continue;
        }
        if (k + 1 != n && !s->deleted && !s->khmer_closed) {
            continue;
        }
        if ((map && fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_MAP_CODA, s->base, &roman)) ||
            fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_CODA, s->base, &roman)) {
            s->consonant_len = 0;
            append_view(s->consonant, &s->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, roman));
        }
    }
}

static void close_khmer_syllables(const fold_tables *t, const brahmic_unit *u, size_t n, brahmic_syllable *word,
                                  size_t len, bool local, bool map) {
    if (n == 0 ||
        (len > 0 && word[0].has_consonant && !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_SERIES_BASE, u[0].cp))) {
        return;
    }
    for (size_t i = 1; i + 1 < len; ++i) {
        brahmic_syllable *s = &word[i];
        bool nasal = s->kind == BRAHMIC_VOWEL_INHERENT && word[i - 1].kind == BRAHMIC_VOWEL_INHERENT &&
                     fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_NASAL_FINAL, s->base);
        if ((s->khmer_final || nasal) && !brahmic_has_coda(s) && !brahmic_has_coda(&word[i - 1]) &&
            word[i + 1].has_consonant &&
            (word[i + 1].kind == BRAHMIC_VOWEL_WRITTEN || (i + 2 < len && word[i + 2].khmer_closed) ||
             (word[i + 1].khmer_cluster && i + 2 < len && word[i + 2].has_consonant))) {
            s->deleted = true;
        }
    }
    fold_str spelling;
    if (len >= 2 && word[len - 1].kind == BRAHMIC_VOWEL_INHERENT &&
        fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_FINAL, word[len - 1].base, &spelling)) {
        brahmic_syllable *last = &word[len - 1];
        last->consonant_len = 0;
        append_view(last->consonant, &last->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, spelling));
    }
    if (local) {
        local_khmer(t, word, len, map);
    }
}

static void shift_series(uint32_t shifter_cp, uint32_t base_cp, uint32_t *inherent, brahmic_syllable *s) {
    if (shifter_cp == 0x17C9u) {
        *inherent = 'a';
        if (base_cp == 0x1794u && s->consonant_len == 1 && s->consonant[0] == 'b') {
            s->consonant[0] = 'p';
        }
    } else if (shifter_cp == 0x17CAu) {
        *inherent = 'o';
    }
}

static fold_str_view joined_sound(const fold_tables *t, const brahmic_unit *u, size_t k, int style,
                                  brahmic_syllable *prev, fold_str_view sound) {
    for (size_t back = k; back-- > 0;) {
        fold_brahmic_char c;
        if (!letter_at(&u[back], &c)) {
            break;
        }
        if (c.role == FOLD_BRAHMIC_CONSONANT) {
            fold_str cluster;
            if (cluster_spelling(t, u[back].cp, u[k].cp, style, &cluster)) {
                prev->consonant_len = 0;
                append_view(prev->consonant, &prev->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, cluster));
                return (fold_str_view){.data = "", .len = 0};
            }
            if (fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_INDIC_NASAL, u[back].cp, u[k].cp)) {
                prev->consonant[0] = 'n';
                prev->consonant_len = 1;
            }
            break;
        }
        if (c.role != FOLD_BRAHMIC_VIRAMA) {
            break;
        }
    }
    return sound;
}

/* A stop between vowels softens, and so does one after a sound in tamil_voiced_after. */
static fold_str_view single_stop(const fold_tables *t, uint32_t base, int style, const brahmic_syllable *word,
                                 size_t len, fold_str_view sound) {
    bool spoken = style == 1 || is_tamil_name(style);
    bool common = style == 3 || style == BRAHMIC_LONG;
    bool joined = len > 0 && word[len - 1].kind == BRAHMIC_VOWEL_NONE;
    fold_rule_spelling list = FOLD_SPELLING_BRAHMIC_WRITTEN_MEDIAL;
    if (common) {
        list = len == 0 ? FOLD_SPELLING_BRAHMIC_COMMON_INITIAL
                        : (joined ? FOLD_SPELLING_BRAHMIC_COMMON_DENTAL : FOLD_SPELLING_BRAHMIC_COMMON_MEDIAL);
    } else if (spoken && len == 0) {
        list = FOLD_SPELLING_BRAHMIC_SPOKEN_INITIAL;
    } else if (spoken && (!joined || fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_TAMIL_VOICED_AFTER,
                                                             word[len - 1].base, base))) {
        list = FOLD_SPELLING_BRAHMIC_SPOKEN_MEDIAL;
    } else if (is_tamil_name(style)) {
        list = FOLD_SPELLING_BRAHMIC_COMMON_DENTAL;
    } else if (style != 2 || len == 0 || joined) {
        return sound;
    }
    fold_str spelling;
    return fold_internal_rule_spelling(t, list, base, &spelling) ? fold_pool_view(t, spelling) : sound;
}

/* The aytham before a stop spells a borrowed sound: ஃப is f. */
static bool loan_sound(const fold_tables *t, const brahmic_unit *u, size_t k, fold_str *spelling) {
    return k > 0 && u[k - 1].known && u[k - 1].letter.role == FOLD_BRAHMIC_VISARGA &&
           fold_internal_rule_has(t, FOLD_SET_BRAHMIC_TAMIL_AYTHAM, u[k - 1].cp) &&
           fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_TAMIL_LOAN, u[k].cp, spelling);
}

static size_t parse_consonant(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k,
                              const fold_brahmic_char *c, int style, fold_brahmic_reading reading, bool *geminate_next,
                              brahmic_pre_sign *pre, brahmic_syllable *word, size_t *word_len) {
    uint32_t base_cp = u[k].cp;
    uint32_t inherent = c->inherent;
    brahmic_syllable s = {
        .kind = BRAHMIC_VOWEL_NONE,
        .has_consonant = true,
        .base = base_cp,
        .src = u[k].src,
    };
    fold_str_view sound = fold_pool_view(t, style == 3 || style == BRAHMIC_LONG ? c->alt : c->roman);
    fold_brahmic_char next;
    bool has_next = k + 1 < n && letter_at(&u[k + 1], &next);
    if (has_next && next.role == FOLD_BRAHMIC_NONE && reading == FOLD_BRAHMIC_PLAIN &&
        burmese_skip_tone(t, u, n, k + 1) != k + 1) {
        ++k;
        has_next = letter_at(&u[k + 1], &next);
    }
    if (has_next && next.role == FOLD_BRAHMIC_NUKTA) {
        s.nukta = true;
        sound = fold_pool_view(t, c->nukta);
        ++k;
        has_next = k + 1 < n && letter_at(&u[k + 1], &next);
    }
    if (*word_len > 0 && word[*word_len - 1].kind == BRAHMIC_VOWEL_NONE && word[*word_len - 1].has_consonant && k > 0) {
        sound = joined_sound(t, u, k, style, &word[*word_len - 1], sound);
    }
    if (reading == FOLD_BRAHMIC_SOUTH && sound.len > 0 && !(has_next && next.role == FOLD_BRAHMIC_VIRAMA)) {
        sound = single_stop(t, base_cp, style, word, *word_len, sound);
    }
    fold_str loan;
    if (reading == FOLD_BRAHMIC_SOUTH && loan_sound(t, u, k, &loan)) {
        sound = fold_pool_view(t, loan);
    }
    if (*geminate_next && sound.len > 0 &&
        !(style == INDIC_NAME && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_SINGLE_ASPIRATE, base_cp))) {
        append_chars(s.consonant, &s.consonant_len, BRAHMIC_CONS_CAP, sound.data, 1);
    }
    *geminate_next = false;
    append_view(s.consonant, &s.consonant_len, BRAHMIC_CONS_CAP, sound);
    if (c->role == FOLD_BRAHMIC_FINAL) {
        word[(*word_len)++] = s;
        return k;
    }
    size_t start = k;
    while (has_next && next.role == FOLD_BRAHMIC_MEDIAL) {
        append_view(s.consonant, &s.consonant_len, BRAHMIC_CONS_CAP,
                    fold_pool_view(t, style == 2 ? next.alt : next.roman));
        ++k;
        has_next = k + 1 < n && letter_at(&u[k + 1], &next);
    }
    if ((style == 1 || style == BURMESE_LOCAL) && reading == FOLD_BRAHMIC_PLAIN &&
        fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_BASE, base_cp)) {
        const brahmic_syllable *prev = *word_len > 0 ? &word[*word_len - 1] : NULL;
        size_t end = burmese_syllable(t, u, n, start, k, has_next ? &next : NULL, prev, &s, sound, style);
        if (end != k) {
            word[(*word_len)++] = s;
            return end;
        }
    }
    bool khmer = reading == FOLD_BRAHMIC_KHMER && (style == 3 || style == KHMER_MAP);
    if (khmer && ((has_next && next.role == FOLD_BRAHMIC_VIRAMA) ||
                  (*word_len > 0 && word[*word_len - 1].kind == BRAHMIC_VOWEL_NONE))) {
        khmer_onset(t, u, n, start, &s);
        inherent = khmer_series(t, u, start, inherent);
    }
    if (has_next && next.role == FOLD_BRAHMIC_SHIFTER) {
        shift_series(u[++k].cp, base_cp, &inherent, &s);
        has_next = k + 1 < n && letter_at(&u[k + 1], &next);
    }
    if (khmer && has_next) {
        khmer_vowel(t, u, n, k, inherent, style == KHMER_MAP, &next, &s);
        if (s.vowel_len > 0) {
            inherent = 0;
        }
    }
    size_t before = k;
    k = apply_consonant_vowel(t, u, n, k, has_next, &next, inherent, pre, &s);
    if (reading == FOLD_BRAHMIC_BENGALI && (style == 3 || style == INDIC_NAME) && k > before &&
        s.kind == BRAHMIC_VOWEL_WRITTEN && s.vowel_len == 2 && s.vowel[0] != s.vowel[1]) {
        fold_str vowel;
        if (fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BENGALI_VOWELS, u[k].cp, &vowel)) {
            s.local_vowel = true;
            s.vowel_len = 0;
            append_view(s.vowel, &s.vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, vowel));
        }
    }
    s.khmer_closed = khmer && k > before && s.kind == BRAHMIC_VOWEL_NONE &&
                     fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_BANTOC, u[k].cp);
    s.khmer_final = khmer && s.kind == BRAHMIC_VOWEL_INHERENT && *word_len > 0 &&
                    word[*word_len - 1].kind == BRAHMIC_VOWEL_WRITTEN && has_next &&
                    next.role == FOLD_BRAHMIC_CONSONANT &&
                    fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_INTERNAL_FINALS, base_cp);
    word[(*word_len)++] = s;
    return k;
}

static size_t find_ending(const fold_tables *t, const brahmic_unit *u, size_t n, fold_rule_sequence list) {
    fold_rule_set finals =
        list == FOLD_SEQUENCE_BRAHMIC_PLACE_ENDINGS ? FOLD_SET_BRAHMIC_PLACE_FINAL : FOLD_SET_BRAHMIC_NAME_FINAL;
    if (n < 4 || !fold_internal_rule_has(t, finals, u[n - 1].cp)) {
        return n;
    }
    /* Most endings differ even in the last byte of the final letter. */
    char last[4];
    size_t width = fold_internal_encode_utf8(u[n - 1].cp, last);
    uint32_t count = fold_internal_rule_count(t, list);
    for (uint32_t i = 0; i < count; ++i) {
        fold_str_view ending = fold_internal_rule_sequence(t, list, i);
        if (ending.len < width || ending.data[ending.len - 1] != last[width - 1]) {
            continue;
        }
        size_t k = n;
        size_t end = ending.len;
        while (end > 0 && k > 1) {
            size_t pos = end - 1;
            while (pos > 0 && ((unsigned char)ending.data[pos] & 0xC0u) == 0x80u) {
                --pos;
            }
            uint32_t cp = 0;
            fold_internal_decode_utf8(ending.data, end, pos, &cp);
            if (u[k - 1].cp != cp) {
                break;
            }
            --k;
            end = pos;
        }
        if (end == 0 && k < n &&
            fold_internal_brahmic_script_id(t, u[0].cp) == fold_internal_brahmic_script_id(t, u[k].cp)) {
            fold_brahmic_char prev;
            if (letter_at(&u[k - 1], &prev) && prev.role != FOLD_BRAHMIC_VIRAMA &&
                !(prev.role == FOLD_BRAHMIC_SIGN &&
                  fold_internal_rule_has(t, FOLD_SET_BRAHMIC_GLIDE_ENDING, u[k].cp))) {
                return k;
            }
        }
    }
    return n;
}

static void close_place_stem(const fold_tables *t, const brahmic_unit *u, size_t n, uint32_t ending,
                             brahmic_syllable *word, size_t len) {
    if (len < 2 || word[len - 1].kind != BRAHMIC_VOWEL_INHERENT) {
        return;
    }
    brahmic_syllable *last = &word[len - 1];
    const brahmic_syllable *prev = &word[len - 2];
    if (prev->kind == BRAHMIC_VOWEL_NONE) {
        last->kind = BRAHMIC_VOWEL_WRITTEN;
        return;
    }
    fold_str glide;
    if (prev->vowel_len > 0 && prev->vowel[0] == 'a' && !brahmic_has_coda(prev) &&
        fold_internal_rule_has(t, FOLD_SET_BRAHMIC_GLIDE_ENDING, ending) &&
        fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_PLACE_GLIDE, u[n - 1].cp, &glide)) {
        last->consonant_len = 0;
        append_view(last->consonant, &last->consonant_len, BRAHMIC_CONS_CAP, fold_pool_view(t, glide));
    }
}

static bool retain_nasal(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k, int style,
                         fold_brahmic_reading reading) {
    if (style == INDIC_NAME) {
        if (k + 1 == n) {
            return !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_NAME_NASAL, u[k].cp);
        }
        fold_brahmic_char next;
        return !(k + 2 < n && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_SHARED_NASAL, u[k].cp, u[k + 1].cp) &&
                 letter_at(&u[k + 2], &next) && next.role == FOLD_BRAHMIC_VIRAMA);
    }
    return !((style == 3 || style == KHMER_MAP) && reading == FOLD_BRAHMIC_KHMER && k > 0 && k + 1 < n &&
             fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_NASAL_SIGN, u[k - 1].cp) &&
             fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_NASAL_FINAL, u[k + 1].cp));
}

static void read_part(const fold_tables *t, const brahmic_unit *u, size_t n, int style, uint32_t ending,
                      brahmic_syllable *word, fold_out *out) {
    bool local = style == BRAHMIC_LOCAL;
    bool map = style == KHMER_MAP;
    if (local) {
        style = 3;
    }
    size_t word_len = 0;
    fold_brahmic_reading reading = FOLD_BRAHMIC_PLAIN;
    bool geminate_next = false;
    brahmic_pre_sign pre_sign = {0};
    for (size_t k = 0; k < n; ++k) {
        fold_brahmic_char c;
        if (!letter_at(&u[k], &c)) {
            continue;
        }
        if (k == 0) {
            reading = u[k].reading;
        }
        switch ((fold_brahmic_role)c.role) {
        case FOLD_BRAHMIC_PRE_SIGN:
            flush_pre_sign(t, &pre_sign, word, &word_len);
            pre_sign = (brahmic_pre_sign){
                .cp = u[k].cp,
                .src = u[k].src,
                .roman = c.roman,
                .active = true,
            };
            break;
        case FOLD_BRAHMIC_CONSONANT:
            k = parse_consonant(t, u, n, k, &c, style, reading, &geminate_next, &pre_sign, word, &word_len);
            break;
        case FOLD_BRAHMIC_FINAL:
            flush_pre_sign(t, &pre_sign, word, &word_len);
            k = parse_consonant(t, u, n, k, &c, style, reading, &geminate_next, &pre_sign, word, &word_len);
            break;
        case FOLD_BRAHMIC_VOWEL:
        case FOLD_BRAHMIC_SIGN: {
            flush_pre_sign(t, &pre_sign, word, &word_len);
            brahmic_syllable s = {
                .kind = BRAHMIC_VOWEL_WRITTEN,
                .base = u[k].cp,
                .src = u[k].src,
                .vowel_src = u[k].src,
            };
            fold_str vowel = c.roman;
            if ((style == 3 || map) && reading == FOLD_BRAHMIC_KHMER && c.role == FOLD_BRAHMIC_VOWEL) {
                fold_str independent;
                if (fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_INDEPENDENT, u[k].cp, &independent)) {
                    vowel = independent;
                }
            }
            append_view(s.vowel, &s.vowel_len, BRAHMIC_VOWEL_CAP, fold_pool_view(t, vowel));
            word[word_len++] = s;
            break;
        }
        case FOLD_BRAHMIC_ANUSVARA:
        case FOLD_BRAHMIC_CANDRABINDU:
        case FOLD_BRAHMIC_VISARGA:
            flush_pre_sign(t, &pre_sign, word, &word_len);
            if (word_len == 0) {
                break;
            }
            word[word_len - 1].coda_src = u[k].src;
            if (c.role == FOLD_BRAHMIC_VISARGA) {
                word[word_len - 1].coda = 'h';
            } else if (c.role == FOLD_BRAHMIC_ANUSVARA) {
                word[word_len - 1].nasal_coda = retain_nasal(t, u, n, k, style, reading);
            } else {
                word[word_len - 1].coda = 'n';
            }
            break;
        case FOLD_BRAHMIC_GEMINATE:
            flush_pre_sign(t, &pre_sign, word, &word_len);
            geminate_next = true;
            break;
        case FOLD_BRAHMIC_SILENCER:
            flush_pre_sign(t, &pre_sign, word, &word_len);
            /* Khmer written forms retain the letters under a silencer. */
            if (word_len > 0 && !(reading == FOLD_BRAHMIC_KHMER && style == 2)) {
                --word_len;
            }
            break;
        case FOLD_BRAHMIC_NONE:
        case FOLD_BRAHMIC_VIRAMA:
        case FOLD_BRAHMIC_NUKTA:
        case FOLD_BRAHMIC_MEDIAL:
        case FOLD_BRAHMIC_SHIFTER:
            break;
        }
    }
    flush_pre_sign(t, &pre_sign, word, &word_len);
    if (ending != 0) {
        close_place_stem(t, u, n, ending, word, word_len);
    }
    if (reading == FOLD_BRAHMIC_KHMER && (style == 3 || map)) {
        close_khmer_syllables(t, u, n, word, word_len, local || map, map);
    }
    emit_word(t, word, word_len, style, reading, out);
}

/* In a letter transcription, medial h precedes the consonant and the killer suppresses the written a. */
static void burmese_letters(const fold_tables *t, const brahmic_unit *u, size_t n, fold_out *out) {
    for (size_t k = 0; k < n; ++k) {
        fold_brahmic_char c;
        if (!letter_at(&u[k], &c)) {
            continue;
        }
        size_t end = k + 1;
        fold_brahmic_char next;
        bool follows = end < n && letter_at(&u[end], &next);
        if (c.role == FOLD_BRAHMIC_CONSONANT) {
            while (follows && next.role == FOLD_BRAHMIC_MEDIAL) {
                if (fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_HA, u[end].cp)) {
                    fold_internal_out_put_bytes(out, "h", 1, u[k].src);
                }
                ++end;
                follows = end < n && letter_at(&u[end], &next);
            }
        }
        fold_str roman;
        bool pair =
            end == k + 1 && follows && fold_internal_rule_pair(t, FOLD_PAIRS_BRAHMIC_BURMESE_VOWEL, u[k].cp, u[end].cp);
        if (pair && fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_VOWEL, u[k].cp, &roman)) {
            ++end;
        } else if (!fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_BURMESE_LETTER, u[k].cp, &roman)) {
            roman = c.roman;
        }
        fold_str_view v = fold_pool_view(t, roman);
        if (c.role == FOLD_BRAHMIC_SIGN || c.role == FOLD_BRAHMIC_VOWEL) {
            spell_vowel(v.data, v.len, 2, u[k].src, out);
        } else {
            fold_internal_out_put_bytes(out, v.data, v.len, u[k].src);
        }
        if (c.role == FOLD_BRAHMIC_CONSONANT) {
            for (size_t j = k + 1; j < end; ++j) {
                fold_brahmic_char medial;
                if (letter_at(&u[j], &medial) && !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_HA, u[j].cp)) {
                    v = fold_pool_view(t, medial.alt);
                    fold_internal_out_put_bytes(out, v.data, v.len, u[j].src);
                }
            }
            if (!follows || (next.role != FOLD_BRAHMIC_SIGN && next.role != FOLD_BRAHMIC_VIRAMA &&
                             burmese_skip_tone(t, u, n, end) == end)) {
                fold_internal_out_put_cp(out, c.inherent, u[k].src);
            }
        }
        k = end - 1;
    }
}

/* Catalogue forms preserve conjunct letters. Each explicit vowel replaces the inherent vowel of its consonant. */
static void scholarly(const fold_ctx *ctx, const brahmic_unit *u, size_t n, fold_out *out, fold_out_mark *shorter) {
    const fold_tables *t = ctx->tables;
    bool distinct = false;
    bool double_next = false;
    for (size_t k = 0; k < n; ++k) {
        uint32_t cp = u[k].cp;
        uint32_t src = u[k].src;
        fold_brahmic_char c;
        if (!fold_internal_rule_has(t, FOLD_SET_BRAHMIC_SCHOLARLY_SCRIPTS, cp & ~UINT32_C(127)) ||
            !letter_at(&u[k], &c)) {
            fold_unit unit = {.cp = cp, .entry = fold_internal_entry_for(t, cp), .src = src};
            fold_internal_emit_primary(t, &unit, out);
            continue;
        }
        if (c.role == FOLD_BRAHMIC_GEMINATE) {
            double_next = true;
            continue;
        }
        fold_str spelling = c.roman;
        fold_brahmic_char next;
        bool follows = k + 1 < n && letter_at(&u[k + 1], &next);
        bool nukta = follows && next.role == FOLD_BRAHMIC_NUKTA;
        distinct = distinct || fold_internal_rule_has(t, FOLD_SET_BRAHMIC_CATALOGUE_SHORT, cp);
        if (nukta) {
            if (!fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_SCHOLARLY_NUKTA, cp, &spelling)) {
                spelling = c.nukta;
            }
            ++k;
            follows = k + 1 < n && letter_at(&u[k + 1], &next);
        } else {
            fold_str alt;
            if (fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_SCHOLARLY, cp, &alt)) {
                spelling = alt;
            }
        }
        fold_str_view sound = fold_pool_view(t, spelling);
        if (c.role == FOLD_BRAHMIC_ANUSVARA && follows && next.role == FOLD_BRAHMIC_CONSONANT) {
            fold_str_view onset = fold_pool_view(t, next.roman);
            if (onset.len > 0) {
                sound = anusvara_str(FOLD_BRAHMIC_SOUTH, onset.data[0]);
            }
        }
        if (c.role == FOLD_BRAHMIC_VOWEL || c.role == FOLD_BRAHMIC_SIGN) {
            spell_vowel(sound.data, sound.len, 2, src, out);
            continue;
        }
        if (double_next && sound.len > 0) {
            fold_internal_out_put_bytes(out, sound.data, 1, src);
        }
        double_next = false;
        fold_internal_out_put_bytes(out, sound.data, sound.len, src);
        if (c.role == FOLD_BRAHMIC_CONSONANT &&
            (!follows || (next.role != FOLD_BRAHMIC_VIRAMA && next.role != FOLD_BRAHMIC_SIGN)) &&
            !(nukta && k + 1 == n && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_CATALOGUE_FINAL, cp))) {
            bool optional = k + 1 == n && distinct && n > 1;
            if (optional && shorter != NULL) {
                *shorter = fold_internal_out_mark(out);
            }
            if (!optional || shorter != NULL || !fold_internal_word_alternate(ctx)) {
                fold_internal_out_put_cp(out, c.inherent, src);
            }
        }
    }
}

static bool burmese_start(const fold_tables *t, uint32_t cp) {
    return fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_BASE, cp) ||
           fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_INDEPENDENT, cp);
}

static bool khmer_start(const fold_tables *t, uint32_t cp) {
    fold_str roman;
    return fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_SERIES_BASE, cp) ||
           fold_internal_rule_spelling(t, FOLD_SPELLING_BRAHMIC_KHMER_INDEPENDENT, cp, &roman);
}

static bool tamil_start(const fold_tables *t, uint32_t cp) {
    return fold_internal_rule_has(t, FOLD_SET_BRAHMIC_TAMIL_LETTERS, cp);
}

static bool word_start(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k) {
    if (k + 1 < n && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_BASE, u[k].cp)) {
        fold_brahmic_char next;
        size_t after = burmese_skip_tone(t, u, n, k + 1);
        if (letter_at(&u[after], &next) && next.role == FOLD_BRAHMIC_VIRAMA) {
            return false;
        }
    }
    fold_brahmic_char c;
    return (k == 0 || (!fold_internal_rule_has(t, FOLD_SET_BRAHMIC_KHMER_COENG, u[k - 1].cp) &&
                       !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BURMESE_STACK, u[k - 1].cp))) &&
           letter_at(&u[k], &c) && (c.role == FOLD_BRAHMIC_CONSONANT || c.role == FOLD_BRAHMIC_VOWEL);
}

/* A dictionary boundary also closes an unknown neighbor. A match cannot detach a mark from its base. */
static void local_run(const fold_tables *t, fold_rule_sequence list, int style, const brahmic_unit *u, size_t n,
                      brahmic_syllable *word, fold_out *out) {
    size_t start = 0;
    for (size_t k = 0; k + 1 < n;) {
        fold_str_view reading;
        size_t len = 0;
        bool map_word = false;
        if (k != start + 1 && word_start(t, u, n, k)) {
            if (style == KHMER_MAP) {
                len = match_word(t, FOLD_SEQUENCE_BRAHMIC_KHMER_MAP_WORDS, u + k, n - k, &reading);
                map_word = len > 0;
            }
            len = len == 0 ? match_word(t, list, u + k, n - k, &reading) : len;
        }
        if (len == 0 || k + len + 1 == n || (k + len < n && !word_start(t, u, n, k + len))) {
            ++k;
            continue;
        }
        if (k > start) {
            read_part(t, u + start, k - start, style, 0, word, out);
        }
        if (style == KHMER_MAP && !map_word) {
            read_part(t, u + k, len, style, 0, word, out);
        } else {
            fold_internal_out_put_bytes(out, reading.data, reading.len, u[k].src);
        }
        k += len;
        start = k;
    }
    if (start < n) {
        read_part(t, u + start, n - start, style, 0, word, out);
    }
}

/* Letters that open a consonant cluster, or continue one, belong to the same part. */
static bool part_boundary(const fold_tables *t, const brahmic_unit *u, size_t n, size_t k) {
    fold_brahmic_char next;
    return k == n ||
           (word_start(t, u, n, k) && (k + 2 >= n || !letter_at(&u[k + 1], &next) || next.role != FOLD_BRAHMIC_VIRAMA));
}

/* Parts are read from the start of a word, and once more at its end. A stop doubled at that last join is linking. */
static void tamil_run(const fold_tables *t, const brahmic_unit *u, size_t n, int style, brahmic_syllable *word,
                      fold_out *out) {
    size_t start = 0;
    fold_str_view reading;
    while (n - start >= 2) {
        size_t len = match_word(t, FOLD_SEQUENCE_BRAHMIC_TAMIL_PARTS, u + start, n - start, &reading);
        if (len == 0 || !part_boundary(t, u, n, start + len)) {
            break;
        }
        fold_internal_out_put_bytes(out, reading.data, reading.len, u[start].src);
        start += len;
    }
    for (size_t k = start + 1; k + 1 < n; ++k) {
        if (!word_start(t, u, n, k) ||
            match_word(t, FOLD_SEQUENCE_BRAHMIC_TAMIL_PARTS, u + k, n - k, &reading) != n - k) {
            continue;
        }
        fold_brahmic_char before;
        bool joined = letter_at(&u[k - 1], &before) && before.role == FOLD_BRAHMIC_VIRAMA;
        bool linked = joined && k > start + 2 && u[k - 2].cp == u[k].cp;
        fold_str cluster;
        if (joined && !linked && k > 1 && cluster_spelling(t, u[k - 2].cp, u[k].cp, style, &cluster)) {
            continue;
        }
        read_part(t, u + start, k - start - (linked ? 2 : 0), style, 0, word, out);
        fold_internal_out_put_bytes(out, reading.data, reading.len, u[k].src);
        return;
    }
    if (start < n) {
        read_part(t, u + start, n - start, style, 0, word, out);
    }
}

/* Count a second path only when its text differs. The text and source positions move together. */
static void choose_local(const fold_ctx *ctx, fold_out_mark begin, fold_out_mark regular, fold_out *out,
                         fold_out_mark *second) {
    if (out->status != FOLD_OK) {
        return;
    }
    size_t len = out->len - regular.text;
    size_t indices = out->idx_len - regular.index;
    bool differs = len > 0 && (len != regular.text - begin.text ||
                               memcmp(out->text + begin.text, out->text + regular.text, len) != 0);
    if (differs && second != NULL) {
        *second = regular;
        return;
    }
    if (differs && fold_internal_word_alternate(ctx)) {
        memmove(out->text + begin.text, out->text + regular.text, len);
        if (indices > 0) {
            memmove(out->src_index + begin.index, out->src_index + regular.index, indices * sizeof *out->src_index);
        }
        out->len = begin.text + len;
        out->idx_len = begin.index + indices;
    } else {
        out->len = regular.text;
        out->idx_len = regular.index;
    }
}

/* An ending listed as a word keeps the customary spelling of that word. */
static void read_ending(const fold_tables *t, const brahmic_unit *u, size_t n, int style, brahmic_syllable *word,
                        fold_out *out) {
    fold_str_view reading;
    if (match_word(t, FOLD_SEQUENCE_BRAHMIC_INDIC_WORDS, u, n, &reading) == n) {
        fold_internal_out_put_bytes(out, reading.data, reading.len, u[0].src);
    } else {
        read_part(t, u, n, style, 0, word, out);
    }
}

static void name_variant(const fold_ctx *ctx, const brahmic_unit *u, size_t n, size_t place, brahmic_syllable *word,
                         fold_out_mark begin, fold_out *out, fold_out_mark *second) {
    const fold_tables *t = ctx->tables;
    if (fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BENGALI_BASE, u[0].cp)) {
        for (size_t i = 0; i < n; ++i) {
            if (fold_internal_rule_has(t, FOLD_SET_BRAHMIC_REGIONAL_EXCLUSIONS, u[i].cp)) {
                return;
            }
        }
    }
    size_t split = find_ending(t, u, n, FOLD_SEQUENCE_BRAHMIC_NAME_ENDINGS);
    if (split == n) {
        size_t k = 0;
        while (k < n && !fold_internal_rule_has(t, FOLD_SET_BRAHMIC_NAME_CLUES, u[k].cp)) {
            ++k;
        }
        if (k == n) {
            return;
        }
    }
    fold_out_mark regular = fold_internal_out_mark(out);
    if (split < n) {
        read_part(t, u, split, 1, u[split].cp, word, out);
        read_ending(t, u + split, n - split, 3, word, out);
    } else if (place < n) {
        read_part(t, u, place, 3, u[place].cp, word, out);
        read_ending(t, u + place, n - place, 1, word, out);
    } else {
        read_part(t, u, n, INDIC_NAME, 0, word, out);
    }
    choose_local(ctx, begin, regular, out, second);
}

static void read_run(const fold_ctx *ctx, const brahmic_unit *u, size_t n, int style, brahmic_syllable *word,
                     fold_out *out, fold_out_mark *second) {
    const fold_tables *t = ctx->tables;
    /* The long spelling can fall back to the common letters below, but not to the customary words beside them. */
    bool choices =
        style == 3 && n >= 2 && (second != NULL || (ctx->pinyin != NULL && ctx->pinyin->kind == FOLD_PLAN_NONE));
    if (style == BRAHMIC_SCHOLARLY && n > 0 && !khmer_start(t, u[0].cp)) {
        if (burmese_start(t, u[0].cp)) {
            burmese_letters(t, u, n, out);
        } else {
            scholarly(ctx, u, n, out, second);
        }
        return;
    }
    if (style == 2 && khmer_start(t, u[0].cp)) {
        local_run(t, FOLD_SEQUENCE_BRAHMIC_KHMER_WORDS, KHMER_MAP, u, n, word, out);
        return;
    }
    if (style == BRAHMIC_LONG) {
        if (tamil_start(t, u[0].cp)) {
            tamil_run(t, u, n, TAMIL_LONG, word, out);
            return;
        }
        if (burmese_start(t, u[0].cp) || khmer_start(t, u[0].cp) ||
            fold_internal_rule_has(t, FOLD_SET_BRAHMIC_BENGALI_BASE, u[0].cp)) {
            style = 3;
        }
    }
    fold_str_view reading;
    bool burmese = choices && burmese_start(t, u[0].cp);
    if (choices && (burmese || khmer_start(t, u[0].cp))) {
        fold_out_mark begin = fold_internal_out_mark(out);
        read_part(t, u, n, style, 0, word, out);
        fold_out_mark regular = fold_internal_out_mark(out);
        local_run(t, burmese ? FOLD_SEQUENCE_BRAHMIC_BURMESE_WORDS : FOLD_SEQUENCE_BRAHMIC_KHMER_WORDS,
                  burmese ? BURMESE_LOCAL : BRAHMIC_LOCAL, u, n, word, out);
        choose_local(ctx, begin, regular, out, second);
    } else {
        choices = choices && fold_internal_rule_has(t, FOLD_SET_BRAHMIC_SCHOLARLY_SCRIPTS, u[0].cp & ~UINT32_C(127));
        fold_out_mark begin = fold_internal_out_mark(out);
        size_t split = style == 3 ? find_ending(t, u, n, FOLD_SEQUENCE_BRAHMIC_PLACE_ENDINGS) : n;
        if (split < n) {
            read_part(t, u, split, 1, u[split].cp, word, out);
            read_part(t, u + split, n - split, 1, 0, word, out);
        } else {
            read_part(t, u, n, style, 0, word, out);
        }
        if (choices && match_word(t, FOLD_SEQUENCE_BRAHMIC_INDIC_WORDS, u, n, &reading) == n) {
            fold_out_mark regular = fold_internal_out_mark(out);
            fold_internal_out_put_bytes(out, reading.data, reading.len, u[0].src);
            choose_local(ctx, begin, regular, out, second);
        } else if (choices && tamil_start(t, u[0].cp)) {
            fold_out_mark regular = fold_internal_out_mark(out);
            tamil_run(t, u, n, TAMIL_NAME, word, out);
            choose_local(ctx, begin, regular, out, second);
        } else if (choices) {
            name_variant(ctx, u, n, split, word, begin, out, second);
        }
    }
}

void fold_internal_brahmic(const fold_ctx *ctx, const fold_unit *input, size_t n, int style, fold_out *out) {
    if (n == 0) {
        return;
    }
    brahmic_unit letters[BRAHMIC_STACK_CAP];
    brahmic_unit *u = letters;
    brahmic_syllable stack_buf[BRAHMIC_STACK_CAP];
    brahmic_syllable *word = stack_buf;
    size_t alloc_bytes = 0;
    if (n > BRAHMIC_STACK_CAP) {
        if (n > SIZE_MAX / (sizeof *word + sizeof *u)) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        alloc_bytes = n * (sizeof *word + sizeof *u);
        word = fold_internal_alloc(ctx->alloc, alloc_bytes, alignof(brahmic_syllable));
        if (word == NULL) {
            out->status = FOLD_NO_MEMORY;
            return;
        }
        static_assert(alignof(brahmic_unit) <= alignof(brahmic_syllable), "letter alignment");
        u = (void *)(word + n);
    }
    for (size_t k = 0; k < n; ++k) {
        prepare_unit(ctx->tables, &u[k], input[k].cp, input[k].src);
    }
    prepare_vowels(ctx->tables, u, n);
    read_run(ctx, u, n, style, word, out, NULL);
    if (alloc_bytes > 0) {
        fold_internal_free(ctx->alloc, word, alloc_bytes, alignof(brahmic_syllable));
    }
}

static void graph_reading(const fold_part *part, fold_graph *g, const fold_out *out, fold_out_mark begin) {
    if (!fold_internal_graph_words(g, out, begin, part->from, part->to, part->begin, part->end, g->kind, false)) {
        if (g->status == FOLD_OK && out->status == FOLD_OK) {
            fold_internal_graph_silence(g, part->from, part->to, part->begin, part->end);
        }
    }
}

/* A single run has at most one independent choice per style. Emit both ranges from the same parse.
 * Expansions, mixed parts and long runs go through the general pass. */
bool fold_internal_brahmic_graph(const fold_part *part, fold_graph *g, fold_out *out) {
    size_t n = part->end - part->begin;
    if (n == 0 || n > BRAHMIC_STACK_CAP) {
        return false;
    }
    brahmic_unit u[BRAHMIC_STACK_CAP];
    for (uint32_t i = part->begin; i < part->end; ++i) {
        uint32_t cp = g->cps[i];
        uint32_t e = fold_internal_entry_for(g->tables, cp);
        if (fold_script_of(e) != FOLD_SCRIPT_BRAHMIC || fold_has_decomp(e)) {
            return false;
        }
        prepare_unit(g->tables, &u[i - part->begin], cp, i);
    }
    prepare_vowels(g->tables, u, n);
    brahmic_syllable word[BRAHMIC_STACK_CAP];
    const fold_ctx ctx = {.tables = g->tables, .alloc = g->alloc, .selection = part->selection};
    for (int style = 1; style < fold_internal_style_count(FOLD_SCRIPT_BRAHMIC); ++style) {
        if (!fold_internal_selected(part->selection, FOLD_SCRIPT_BRAHMIC, style)) {
            continue;
        }
        memset(&g->styles, 0xff, sizeof g->styles);
        fold_internal_limit_style(&g->styles, FOLD_SCRIPT_BRAHMIC, (unsigned)style);
        out->conventions = part->selection->styles[FOLD_SCRIPT_BRAHMIC][style];
        out->len = 0;
        out->idx_len = 0;
        fold_out_mark other = {.text = SIZE_MAX};
        read_run(&ctx, u, n, style, word, out, &other);
        if (out->status != FOLD_OK) {
            break;
        }
        fold_out_mark end = fold_internal_out_mark(out);
        if (other.text != SIZE_MAX && style != BRAHMIC_SCHOLARLY) {
            out->len = other.text;
            out->idx_len = other.index;
        }
        graph_reading(part, g, out, (fold_out_mark){0});
        if (other.text != SIZE_MAX && g->status == FOLD_OK) {
            if (style == BRAHMIC_SCHOLARLY) {
                out->len = other.text;
                out->idx_len = other.index;
                other = (fold_out_mark){0};
            } else {
                out->len = end.text;
                out->idx_len = end.index;
            }
            graph_reading(part, g, out, other);
        }
        if (g->status != FOLD_OK) {
            break;
        }
    }
    return true;
}
