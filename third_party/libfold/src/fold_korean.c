#include "fold_internal.h"

typedef enum hangul_initial {
    INIT_G = 0,
    INIT_KK = 1,
    INIT_N = 2,
    INIT_D = 3,
    INIT_TT = 4,
    INIT_R = 5,
    INIT_M = 6,
    INIT_B = 7,
    INIT_PP = 8,
    INIT_S = 9,
    INIT_SS = 10,
    INIT_NULL = 11,
    INIT_J = 12,
    INIT_JJ = 13,
    INIT_CH = 14,
    INIT_K = 15,
    INIT_T = 16,
    INIT_P = 17,
    INIT_H = 18,
    INIT_LATERAL = 19,
} hangul_initial;

typedef enum hangul_coda {
    CODA_K = 0,
    CODA_N = 1,
    CODA_T = 2,
    CODA_L = 3,
    CODA_M = 4,
    CODA_P = 5,
    CODA_NG = 6,
    CODA_NONE = 7,
} hangul_coda;

enum {
    VOWEL_YEO = 6,
    VOWEL_I = 20,
    FINAL_NH = 6,
    FINAL_LH = 15,
    FINAL_NG = 21,
    FINAL_H = 27,
    HANGUL_STACK_CAP = 64,
    JAMO_VOWEL_FIRST = 0x1161,
    JAMO_VOWEL_LAST = 0x1175,
};

typedef struct hangul_liaison {
    int kept;
    int carried;
} hangul_liaison;

typedef struct hangul_syllable {
    int initial;
    int vowel;
    int final_jamo;
    uint32_t src;
    bool archaic;
} hangul_syllable;

typedef struct hangul_boundary {
    hangul_coda coda;
    int onset;
} hangul_boundary;

static const hangul_coda FINAL_CODA[28] = {
    CODA_NONE, CODA_K, CODA_K, CODA_K, CODA_N, CODA_N, CODA_N, CODA_T,  CODA_L, CODA_K, CODA_M, CODA_L, CODA_L, CODA_L,
    CODA_P,    CODA_L, CODA_M, CODA_P, CODA_P, CODA_T, CODA_T, CODA_NG, CODA_T, CODA_T, CODA_K, CODA_T, CODA_P, CODA_T,
};

static const hangul_liaison LIAISON[28] = {
    {0, -1},     {0, INIT_G}, {0, INIT_KK}, {1, INIT_S}, {0, INIT_N},  {4, INIT_J}, {0, INIT_N},
    {0, INIT_D}, {0, INIT_R}, {8, INIT_G},  {8, INIT_M}, {8, INIT_B},  {8, INIT_S}, {8, INIT_T},
    {8, INIT_P}, {0, INIT_R}, {0, INIT_M},  {0, INIT_B}, {17, INIT_S}, {0, INIT_S}, {0, INIT_SS},
    {21, -1},    {0, INIT_J}, {0, INIT_CH}, {0, INIT_K}, {0, INIT_T},  {0, INIT_P}, {0, -1},
};

static bool speaks_archaic_vowels(int style) {
    return style == 1 || style == 2;
}

static bool archaic_vowel(const fold_tables *t, uint32_t cp, int style, fold_str *out) {
    return (speaks_archaic_vowels(style) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_ARCHAIC_VOWELS_SPOKEN, cp, out)) ||
           fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_ARCHAIC_VOWELS, cp, out);
}

static int aspirated(int initial) {
    switch (initial) {
    case INIT_G:
    case INIT_KK:
        return INIT_K;
    case INIT_D:
    case INIT_S:
    case INIT_SS:
        return INIT_T;
    case INIT_B:
        return INIT_P;
    case INIT_J:
        return INIT_CH;
    default:
        return initial;
    }
}

static hangul_coda nasalized(hangul_coda c) {
    switch (c) {
    case CODA_K:
        return CODA_NG;
    case CODA_T:
        return CODA_N;
    case CODA_P:
        return CODA_M;
    case CODA_N:
    case CODA_L:
    case CODA_M:
    case CODA_NG:
    case CODA_NONE:
        return c;
    }
    return c;
}

static bool is_obstruent(hangul_coda c) {
    return c == CODA_K || c == CODA_T || c == CODA_P;
}

static bool is_voiced_coda(hangul_coda c) {
    return c == CODA_NONE || c == CODA_N || c == CODA_L || c == CODA_M || c == CODA_NG;
}

static hangul_boundary written_boundary(int final_jamo, int initial) {
    return (hangul_boundary){
        .coda = FINAL_CODA[final_jamo],
        .onset = initial,
    };
}

static hangul_boundary spoken_boundary(int final_jamo, int initial, int vowel) {
    if (final_jamo == 0) {
        return (hangul_boundary){.coda = CODA_NONE, .onset = initial};
    }
    if (initial == INIT_NULL) {
        if (final_jamo == FINAL_NG) {
            return (hangul_boundary){.coda = CODA_NG, .onset = INIT_NULL};
        }
        hangul_liaison l = LIAISON[final_jamo];
        int onset = l.carried < 0 ? INIT_NULL : l.carried;
        bool palatal = vowel == VOWEL_I || vowel == VOWEL_YEO;
        if (palatal && onset == INIT_D) {
            onset = INIT_J;
        }
        if (palatal && onset == INIT_T) {
            onset = INIT_CH;
        }
        return (hangul_boundary){.coda = l.kept ? FINAL_CODA[l.kept] : CODA_NONE, .onset = onset};
    }
    hangul_coda c = FINAL_CODA[final_jamo];
    if (final_jamo == FINAL_NH || final_jamo == FINAL_LH || final_jamo == FINAL_H) {
        hangul_coda remaining = final_jamo == FINAL_NH ? CODA_N : (final_jamo == FINAL_LH ? CODA_L : CODA_NONE);
        if (initial == INIT_G || initial == INIT_D || initial == INIT_J) {
            return (hangul_boundary){.coda = remaining, .onset = aspirated(initial)};
        }
        if (final_jamo == FINAL_H) {
            if (initial == INIT_N) {
                return (hangul_boundary){.coda = CODA_N, .onset = INIT_N};
            }
            return (hangul_boundary){.coda = CODA_NONE, .onset = initial};
        }
        /* Remaining coda after ㅎ drops from ㄶ/ㅀ still assimilates normally. */
        c = remaining;
    }
    /* A cluster with a sonorant first still supplies its second consonant to the following h. */
    if (initial == INIT_H && (is_obstruent(c) || LIAISON[final_jamo].carried == INIT_J ||
                              LIAISON[final_jamo].carried == INIT_B || LIAISON[final_jamo].carried == INIT_T)) {
        hangul_liaison l = LIAISON[final_jamo];
        int onset = aspirated(l.carried < 0 ? INIT_H : l.carried);
        if ((vowel == VOWEL_I || vowel == VOWEL_YEO) && onset == INIT_T) {
            onset = INIT_CH;
        }
        return (hangul_boundary){.coda = l.kept ? FINAL_CODA[l.kept] : CODA_NONE, .onset = onset};
    }
    if (c == CODA_L && initial == INIT_N) {
        return (hangul_boundary){.coda = CODA_L, .onset = INIT_LATERAL};
    }
    if (initial == INIT_N || initial == INIT_M) {
        return (hangul_boundary){.coda = is_obstruent(c) ? nasalized(c) : c, .onset = initial};
    }
    if (initial == INIT_R) {
        if (c == CODA_L || c == CODA_N) {
            return (hangul_boundary){.coda = CODA_L, .onset = INIT_LATERAL};
        }
        return (hangul_boundary){.coda = nasalized(c), .onset = INIT_N};
    }
    return (hangul_boundary){.coda = c, .onset = initial};
}

/* A style stores 19 plain and 19 voiced onsets, 21 vowels, seven codas and the lateral. */
static const unsigned char *hangul_style(const fold_tables *t, int style) {
    return t->hangul.data + (style == 2 && t->hangul.count > 1 ? 268u : 0u);
}

static fold_str initial(const unsigned char *style, int onset, bool voiced) {
    size_t at = onset == INIT_LATERAL ? 66u : (voiced ? 19u : 0u) + (size_t)onset;
    return fold_read_u32(style, at * 4u);
}

static fold_str vowel(const unsigned char *style, int index) {
    return fold_read_u32(style, (38u + (size_t)index) * 4u);
}

static fold_str coda(const unsigned char *style, hangul_coda index) {
    return fold_read_u32(style, (59u + (size_t)index) * 4u);
}

static uint32_t syllable_cp(const hangul_syllable *s) {
    return 0xAC00u + (uint32_t)((s->initial * 21 + s->vowel) * 28 + s->final_jamo);
}

static bool match_syllables(const hangul_syllable *word, const char *key, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        char encoded[4];
        if (word[i].archaic || fold_internal_encode_utf8(syllable_cp(&word[i]), encoded) != 3 ||
            memcmp(encoded, key + 3 * i, 3) != 0) {
            return false;
        }
    }
    return true;
}

/* Each compound starts with the two three-byte syllables at its join, followed by the full left/right spelling. */
static bool marked_compound(const fold_tables *t, fold_rule_sequence list, const hangul_syllable *word, size_t k,
                            size_t n) {
    if (n < 3 || word[k].archaic || word[k + 1].archaic) {
        return false;
    }
    char key[8];
    size_t len = fold_internal_encode_utf8(syllable_cp(word + k), key);
    len += fold_internal_encode_utf8(syllable_cp(word + k + 1), key + len);
    uint32_t lo = 0;
    uint32_t count = fold_internal_rule_count(t, list);
    uint32_t hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        fold_str_view row = fold_internal_rule_sequence(t, list, mid);
        if (row.len < len || memcmp(row.data, key, len) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    for (; lo < count; ++lo) {
        fold_str_view row = fold_internal_rule_sequence(t, list, lo);
        if (row.len <= len || memcmp(row.data, key, len) != 0) {
            break;
        }
        const char *start = row.data + len;
        const char *slash = memchr(start, '/', row.len - len);
        if (slash == NULL) {
            continue;
        }
        size_t left = (size_t)(slash - start) / 3;
        size_t right = (size_t)(row.data + row.len - (slash + 1)) / 3;
        if (left <= k + 1 && right <= n - k - 1 && match_syllables(word + k + 1 - left, start, left) &&
            match_syllables(word + k + 1, slash + 1, right)) {
            return true;
        }
    }
    return false;
}

static hangul_boundary word_boundary(const fold_ctx *ctx, const hangul_syllable *word, size_t k, size_t n, bool mr) {
    const fold_tables *t = ctx->tables;
    const hangul_syllable *left = word + k;
    const hangul_syllable *right = left + 1;
    int initial = right->initial;
    int final = left->final_jamo;
    if (final == 0 || left->archaic || right->archaic) {
        return spoken_boundary(final, initial, right->vowel);
    }
    if (initial == INIT_NULL) {
        uint32_t first = syllable_cp(left);
        uint32_t second = syllable_cp(right);
        if (fold_internal_rule_has(t, FOLD_SET_HANGUL_INSERT_N_BEFORE, second) ||
            fold_internal_rule_pair(t, FOLD_PAIRS_HANGUL_INSERT_N, first, second) ||
            marked_compound(t, FOLD_SEQUENCE_HANGUL_N_COMPOUNDS, word, k, n)) {
            initial = INIT_N;
        } else if (fold_internal_rule_pair(t, FOLD_PAIRS_HANGUL_NEUTRALIZE, first, second) ||
                   marked_compound(t, FOLD_SEQUENCE_HANGUL_NEUTRAL_COMPOUNDS, word, k, n)) {
            hangul_coda c = FINAL_CODA[final];
            if (is_obstruent(c)) {
                return (hangul_boundary){.coda = CODA_NONE,
                                         .onset = c == CODA_K   ? INIT_G
                                                  : c == CODA_T ? INIT_D
                                                                : INIT_B};
            }
        }
    } else if (initial == INIT_R && FINAL_CODA[final] == CODA_N && k > 0 &&
               marked_compound(t, FOLD_SEQUENCE_HANGUL_NASAL_LIQUID, word, k, n)) {
        initial = INIT_N;
    } else if (mr && initial == INIT_H &&
               fold_internal_rule_pair(t, FOLD_PAIRS_HANGUL_MR_KEEP_H, syllable_cp(left), syllable_cp(right)) &&
               !fold_internal_word_alternate(ctx)) {
        return written_boundary(final, initial);
    }
    return spoken_boundary(final, initial, right->vowel);
}

static bool mr_tense(const fold_tables *t, const hangul_syllable *word, size_t k, size_t n) {
    int onset = word[k + 1].initial;
    if (onset != INIT_G && onset != INIT_D && onset != INIT_B && onset != INIT_J) {
        return false;
    }
    return fold_internal_rule_pair(t, FOLD_PAIRS_HANGUL_MR_VOICELESS, syllable_cp(word + k),
                                   syllable_cp(word + k + 1)) ||
           marked_compound(t, FOLD_SEQUENCE_HANGUL_MR_TENSE, word, k, n);
}

static void fold_hangul_word(const fold_ctx *ctx, const hangul_syllable *syl, size_t n, int style, fold_out *out);

static bool given_pair(const fold_tables *t, const hangul_syllable *pair) {
    return !pair[0].archaic && !pair[1].archaic &&
           fold_internal_rule_pair(t, FOLD_PAIRS_HANGUL_GIVEN_NAMES, syllable_cp(pair), syllable_cp(pair + 1));
}

static fold_name_part given_part(const fold_tables *t, const hangul_syllable *s, bool mix, fold_str first) {
    uint32_t cp = syllable_cp(s);
    fold_name_part part = {.cp = cp, .mix = mix, .customary = first};
    if (first == 0 && mix && !s->archaic) {
        part.varies = fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_NAME_VARIANTS, cp, &part.customary);
    }
    if (part.customary == 0 && !s->archaic) {
        char key[4];
        size_t len = fold_internal_encode_utf8(cp, key);
        fold_word given;
        if (fold_internal_find_word(t, &t->hangul_given, key, len, &given)) {
            part.customary = given.value;
        }
    }
    if (mix && part.customary != 0) {
        part.has_other = fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_OTHER_GIVEN, cp, &part.other);
    }
    part.mix = mix || part.customary == 0;
    return part;
}

/* Consume the same choices on every pass, including one that takes a third spelling. */
static void emit_part(const fold_ctx *ctx, const hangul_syllable *s, const fold_name_part *part, fold_out *out) {
    fold_str customary = part->customary;
    if (part->mix) {
        fold_out_mark mark = fold_internal_out_mark(out);
        fold_hangul_word(ctx, s, 1, 0, out);
        if (customary == 0 || out->status != FOLD_OK) {
            return;
        }
        fold_str_view text = fold_pool_view(ctx->tables, customary);
        bool same = out->len - mark.text == text.len &&
                    (text.len == 0 || memcmp(out->text + mark.text, text.data, text.len) == 0);
        bool written = same || fold_internal_word_alternate(ctx) != part->varies;
        if (part->has_other && fold_internal_word_alternate(ctx)) {
            customary = part->other;
        } else if (written) {
            return;
        }
        out->len = mark.text;
        out->idx_len = mark.index;
    } else if (part->has_other && fold_internal_word_alternate(ctx)) {
        customary = part->other;
    }
    fold_internal_out_put_str(out, ctx->tables, customary, s->src);
}

static bool same_name(const fold_name *name, const hangul_syllable *syl, size_t n) {
    if (name->count != n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (syl[i].archaic || name->parts[i].cp != syllable_cp(syl + i)) {
            return false;
        }
    }
    return true;
}

static void fold_hangul_name(const fold_ctx *ctx, const hangul_syllable *syl, size_t n, fold_out *out) {
    const fold_tables *t = ctx->tables;
    bool choices = ctx->pinyin != NULL && ctx->pinyin->kind == FOLD_PLAN_NONE;
    fold_name *name =
        choices && ctx->selection != NULL && ctx->selection->readings != NULL ? &ctx->selection->readings->name : NULL;
    if (name != NULL && n <= sizeof name->parts / sizeof name->parts[0]) {
        if (same_name(name, syl, n)) {
            for (size_t i = 0; i < n; ++i) {
                emit_part(ctx, syl + i, &name->parts[i], out);
            }
            return;
        }
        for (size_t i = 0; i < n; i++) {
            if (syl[i].archaic) {
                name = NULL;
                break;
            }
        }
    } else {
        name = NULL;
    }
    char key[8];
    size_t len1 = fold_internal_encode_utf8(syllable_cp(&syl[0]), key);
    size_t len2 = n > 1 ? len1 + fold_internal_encode_utf8(syllable_cp(&syl[1]), key + len1) : len1;
    bool alone = choices && n == 2 && given_pair(t, syl);
    fold_hangul_surname surname;
    size_t family = 0;
    if (n > 1 && !syl[0].archaic && !syl[1].archaic && fold_internal_hangul_surname(t, key, len2, &surname)) {
        family = 2;
    } else if (!syl[0].archaic && fold_internal_hangul_surname(t, key, len1, &surname)) {
        family = 1;
    }
    bool mix = alone || (choices && family > 0 && n - family == 2);
    for (size_t i = 0; i < n; ++i) {
        fold_name_part part;
        if (i >= family) {
            part = given_part(t, syl + i, mix, 0);
        } else if (alone && family == 1) {
            part = given_part(t, syl, true, surname.syllables[0]);
        } else {
            part = (fold_name_part){.cp = syllable_cp(syl + i), .customary = surname.syllables[i]};
            if (choices && n == 3 && family == 1 && given_pair(t, syl + 1)) {
                part.has_other =
                    fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_FAMILY_VARIANTS, part.cp, &part.other);
            }
        }
        if (name != NULL) {
            name->parts[i] = part;
        }
        emit_part(ctx, syl + i, &part, out);
    }
    if (name != NULL) {
        name->count = n;
    }
}

static void fold_hangul_word(const fold_ctx *ctx, const hangul_syllable *syl, size_t n, int style, fold_out *out) {
    if (style == 3) {
        fold_hangul_name(ctx, syl, n, out);
        return;
    }
    const fold_tables *t = ctx->tables;
    const unsigned char *st = hangul_style(t, style);

    int onset = syl[0].initial;
    bool voiced = false;
    for (size_t k = 0; k < n; ++k) {
        const hangul_syllable *s = &syl[k];
        fold_str fricative = 0;
        if (style == 2 && onset == INIT_S &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_MR_S_BEFORE_VOWEL,
                                        JAMO_VOWEL_FIRST + (uint32_t)s->vowel, &fricative) &&
            !fold_internal_word_alternate(ctx)) {
            fold_internal_out_put_str(out, t, fricative, s->src);
        } else {
            fold_internal_out_put_str(out, t, initial(st, onset, voiced), s->src);
        }
        fold_internal_out_put_str(out, t, vowel(st, s->vowel), s->src);
        hangul_boundary b = {
            .coda = FINAL_CODA[s->final_jamo],
            .onset = 0,
        };
        if (k + 1 < n) {
            b = style == 0 ? written_boundary(s->final_jamo, syl[k + 1].initial)
                           : word_boundary(ctx, syl, k, n, style == 2);
            onset = b.onset;
            voiced =
                is_voiced_coda(b.coda) && !(style == 2 && mr_tense(t, syl, k, n) && !fold_internal_word_alternate(ctx));
        }
        if (style == 2 && b.coda == CODA_L && b.onset == INIT_H && !fold_internal_word_alternate(ctx)) {
            fold_internal_out_put_str(out, t, initial(st, INIT_R, false), s->src);
        } else if (style == 2 && b.coda == CODA_T && b.onset == INIT_S && !fold_internal_word_alternate(ctx)) {
            fold_internal_out_put_str(out, t, initial(st, INIT_S, false), s->src);
        } else if (b.coda != CODA_NONE) {
            fold_internal_out_put_str(out, t, coda(st, b.coda), s->src);
        }
    }
}

/* Runs also hold marks and decomposed scalars of other scripts, whose payloads are not jamo. */
static int jamo_kind(const fold_unit *u) {
    uint32_t p = fold_payload_of(u->entry);
    bool is_jamo = fold_kind_of(u->entry) == FOLD_KIND_SCRIPT && fold_script_of(u->entry) == FOLD_SCRIPT_HANGUL;
    if (!is_jamo || p == 0u || p == FOLD_JAMO_ARCHAIC) {
        return -1;
    }
    return (int)((p - 1u) / FOLD_JAMO_KIND_STRIDE);
}

static int jamo_index(const fold_unit *u) {
    return (int)((fold_payload_of(u->entry) - 1u) % FOLD_JAMO_KIND_STRIDE);
}

/* The vowel of a syllable that changes with its neighbours, or -1 when the syllable is spelled letter by letter. */
static int modern_vowel_for(const fold_tables *t, const fold_unit *u, int style) {
    if (jamo_kind(u) == 1) {
        return jamo_index(u);
    }
    uint32_t modern = 0;
    if (speaks_archaic_vowels(style)) {
        modern = fold_internal_rule_letter(t, FOLD_LETTERS_HANGUL_MODERN_VOWELS_SPOKEN, u->cp);
    }
    if (modern == 0u) {
        modern = fold_internal_rule_letter(t, FOLD_LETTERS_HANGUL_MODERN_VOWELS, u->cp);
    }
    return modern >= JAMO_VOWEL_FIRST && modern <= JAMO_VOWEL_LAST ? (int)(modern - JAMO_VOWEL_FIRST) : -1;
}

static size_t emit_archaic_syllable(const fold_tables *t, const fold_unit *u, size_t n, size_t k, int style,
                                    fold_out *out) {
    const unsigned char *st = hangul_style(t, style);
    fold_str archaic = 0;
    if (fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_ARCHAIC_INITIALS, u[k].cp, &archaic)) {
        fold_internal_out_put_str(out, t, archaic, u[k].src);
    } else {
        fold_internal_out_put_str(out, t, initial(st, jamo_index(&u[k]), false), u[k].src);
    }
    bool spelled = k + 1 < n && archaic_vowel(t, u[k + 1].cp, style, &archaic);
    if (k + 1 < n && (spelled || jamo_kind(&u[k + 1]) == 1)) {
        ++k;
        if (spelled) {
            fold_internal_out_put_str(out, t, archaic, u[k].src);
        } else {
            fold_internal_out_put_str(out, t, vowel(st, jamo_index(&u[k])), u[k].src);
        }
        spelled =
            k + 1 < n && fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_ARCHAIC_FINALS, u[k + 1].cp, &archaic);
        if (k + 1 < n && (spelled || jamo_kind(&u[k + 1]) == 2)) {
            ++k;
            if (spelled) {
                fold_internal_out_put_str(out, t, archaic, u[k].src);
            } else {
                fold_internal_out_put_str(out, t, coda(st, FINAL_CODA[jamo_index(&u[k])]), u[k].src);
            }
        }
    }
    return k;
}

static void fold_lone_jamo(const fold_tables *t, const fold_unit *u, int style, fold_out *out) {
    fold_str archaic = 0;
    if (archaic_vowel(t, u->cp, style, &archaic) ||
        fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_ARCHAIC_FINALS, u->cp, &archaic) ||
        fold_internal_rule_spelling(t, FOLD_SPELLING_HANGUL_ARCHAIC_INITIALS, u->cp, &archaic)) {
        fold_internal_out_put_str(out, t, archaic, u->src);
        return;
    }
    const unsigned char *st = hangul_style(t, 0);
    switch (jamo_kind(u)) {
    case 0: {
        int idx = jamo_index(u);
        if (idx == INIT_NULL) {
            fold_internal_out_put_bytes(out, "ng", 2, u->src);
        } else {
            fold_internal_out_put_str(out, t, initial(st, idx, false), u->src);
        }
        return;
    }
    case 1:
        fold_internal_out_put_str(out, t, vowel(st, jamo_index(u)), u->src);
        return;
    case 2:
        fold_internal_out_put_str(out, t, coda(st, FINAL_CODA[jamo_index(u)]), u->src);
        return;
    default:
        fold_internal_emit_primary(t, u, out);
        return;
    }
}

void fold_internal_hangul(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    hangul_syllable stack_buf[HANGUL_STACK_CAP];
    hangul_syllable *word = stack_buf;
    size_t alloc_bytes = 0;
    if (n > HANGUL_STACK_CAP) {
        if (n > SIZE_MAX / sizeof *word) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        alloc_bytes = n * sizeof *word;
        word = fold_internal_alloc(ctx->alloc, alloc_bytes, alignof(hangul_syllable));
        if (word == NULL) {
            out->status = FOLD_NO_MEMORY;
            return;
        }
    }

    fold_str spelling = 0;
    size_t word_len = 0;
    for (size_t k = 0; k < n; ++k) {
        uint32_t cp = u[k].cp;
        /* Parenthesized compatibility syllables retain their brackets in the primary and when read alone. */
        if (style != 0 && (cp == '(' || cp == ')') && u[0].src != u[n - 1].src) {
            continue;
        }
        if (cp >= 0xAC00u && cp <= 0xD7A3u) {
            int s = (int)(cp - 0xAC00u);
            word[word_len++] = (hangul_syllable){
                .initial = s / (21 * 28),
                .vowel = (s % (21 * 28)) / 28,
                .final_jamo = s % 28,
                .src = u[k].src,
            };
            continue;
        }
        if (jamo_kind(&u[k]) == 0 && k + 1 < n) {
            int mv = modern_vowel_for(ctx->tables, &u[k + 1], style);
            if (mv >= 0) {
                int final_jamo = 0;
                if (k + 2 < n && jamo_kind(&u[k + 2]) == 2) {
                    final_jamo = jamo_index(&u[k + 2]);
                }
                word[word_len++] = (hangul_syllable){
                    .initial = jamo_index(&u[k]),
                    .vowel = mv,
                    .final_jamo = final_jamo,
                    .src = u[k].src,
                    .archaic = jamo_kind(&u[k + 1]) != 1,
                };
                k += final_jamo != 0 ? 2u : 1u;
                continue;
            }
            if (archaic_vowel(ctx->tables, u[k + 1].cp, style, &spelling)) {
                if (word_len > 0) {
                    fold_hangul_word(ctx, word, word_len, style, out);
                    word_len = 0;
                }
                k = emit_archaic_syllable(ctx->tables, u, n, k, style, out);
                continue;
            }
        }
        if (word_len > 0) {
            fold_hangul_word(ctx, word, word_len, style, out);
            word_len = 0;
        }
        if (fold_internal_rule_spelling(ctx->tables, FOLD_SPELLING_HANGUL_ARCHAIC_INITIALS, cp, &spelling)) {
            k = emit_archaic_syllable(ctx->tables, u, n, k, style, out);
            continue;
        }
        fold_lone_jamo(ctx->tables, &u[k], style, out);
    }
    if (word_len > 0) {
        fold_hangul_word(ctx, word, word_len, style, out);
    }

    if (alloc_bytes > 0) {
        fold_internal_free(ctx->alloc, word, alloc_bytes, alignof(hangul_syllable));
    }
}
