#include "fold_internal.h"

enum {
    ABJAD_CONST_ARABIC_ARTICLE = 0,
    ABJAD_CONST_ARABIC_WAW = 3,
    ABJAD_CONST_ARABIC_YEH = 6,
    ABJAD_CONST_ARABIC_MARBUTA = 9,
    ABJAD_CONST_HEBREW_FINAL_HE = 12,
    ABJAD_STACK_CAP = 64,
    ABJAD_VOWEL_CAP = 16,
    ABJAD_KEY_CAP = 127,
};

typedef struct abjad_letter {
    fold_abjad_char ch;
    uint32_t cp;
    uint32_t src;
    char vowel[ABJAD_VOWEL_CAP];
    size_t vowel_len;
    bool shadda;
    bool sukun;
    bool dagesh;
    bool shin_dot;
    bool sin_dot;
    bool geresh;
    bool sheva;
    bool carrier;
} abjad_letter;

static bool is_abjad_mark(fold_abjad_role r) {
    return r >= FOLD_ABJAD_VOWEL;
}

static void append_vowel(abjad_letter *l, fold_str_view v) {
    size_t avail = ABJAD_VOWEL_CAP - l->vowel_len;
    size_t copy = v.len < avail ? v.len : avail;
    if (copy > 0) {
        memcpy(l->vowel + l->vowel_len, v.data, copy);
        l->vowel_len += copy;
    }
}

static size_t collect_abjad_letters(const fold_tables *t, const fold_unit *u, size_t n, abjad_letter *word,
                                    bool *out_pointed, unsigned mark_style) {
    size_t count = 0;
    *out_pointed = false;
    for (size_t k = 0; k < n; ++k) {
        fold_abjad_char c;
        if (!fold_internal_abjad_char(t, u[k].cp, &c) || c.role == FOLD_ABJAD_NONE) {
            continue;
        }
        fold_abjad_role role = (fold_abjad_role)c.role;
        if (!is_abjad_mark(role)) {
            word[count] = (abjad_letter){
                .ch = c,
                .cp = u[k].cp,
                .src = u[k].src,
            };
            ++count;
            continue;
        }
        if (count == 0) {
            continue;
        }
        abjad_letter *l = &word[count - 1];
        switch (role) {
        case FOLD_ABJAD_VOWEL:
            if ((l->ch.role == FOLD_ABJAD_WAW || l->ch.role == FOLD_ABJAD_YEH) &&
                fold_internal_rule_pair(t, FOLD_PAIRS_ABJAD_SYRIAC_CARRIERS, l->cp, u[k].cp)) {
                l->carrier = true;
                fold_str dot;
                if (fold_internal_rule_has(t, FOLD_SET_ABJAD_SYRIAC_SHARED_DOT, u[k].cp) &&
                    fold_internal_rule_spelling(t, FOLD_SPELLING_ABJAD_SYRIAC_DOTTED, l->cp, &dot)) {
                    c.value[mark_style] = dot;
                }
            }
            append_vowel(l, fold_pool_view(t, c.value[mark_style]));
            *out_pointed = true;
            break;
        case FOLD_ABJAD_SHADDA:
            l->shadda = true;
            break;
        case FOLD_ABJAD_SUKUN:
            l->sukun = true;
            break;
        case FOLD_ABJAD_DAGESH:
            l->dagesh = true;
            break;
        case FOLD_ABJAD_SHIN_DOT:
            l->shin_dot = true;
            break;
        case FOLD_ABJAD_SIN_DOT:
            l->sin_dot = true;
            break;
        case FOLD_ABJAD_GERESH:
            l->geresh = true;
            break;
        case FOLD_ABJAD_SHEVA:
            l->sheva = true;
            *out_pointed = true;
            break;
        case FOLD_ABJAD_NONE:
        case FOLD_ABJAD_CONSONANT:
        case FOLD_ABJAD_ALEF:
        case FOLD_ABJAD_AIN:
        case FOLD_ABJAD_WAW:
        case FOLD_ABJAD_YEH:
        case FOLD_ABJAD_MAKSURA:
        case FOLD_ABJAD_MARBUTA:
        case FOLD_ABJAD_HAMZA:
        case FOLD_ABJAD_VOWEL_LETTER:
        case FOLD_ABJAD_HE:
        case FOLD_ABJAD_SHIN:
        case FOLD_ABJAD_RAFE:
            break;
        }
    }
    return count;
}

static abjad_letter *alloc_letters(const fold_ctx *ctx, size_t n, abjad_letter *stack_buf, size_t *out_bytes,
                                   fold_out *out) {
    *out_bytes = 0;
    if (n <= ABJAD_STACK_CAP) {
        return stack_buf;
    }
    if (n > SIZE_MAX / sizeof *stack_buf) {
        out->status = FOLD_OVERFLOW;
        return NULL;
    }
    size_t bytes = n * sizeof *stack_buf;
    abjad_letter *buf = fold_internal_alloc(ctx->alloc, bytes, alignof(abjad_letter));
    if (buf == NULL) {
        out->status = FOLD_NO_MEMORY;
        return NULL;
    }
    *out_bytes = bytes;
    return buf;
}

static bool ends_with_vowel(const fold_out *out, size_t start) {
    if (out->len <= start) {
        return false;
    }
    uint32_t c = fold_internal_out_last_ascii(out);
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u';
}

static bool is_consonant_role(fold_abjad_role r) {
    return r == FOLD_ABJAD_CONSONANT || r == FOLD_ABJAD_AIN || r == FOLD_ABJAD_HAMZA || r == FOLD_ABJAD_HE ||
           r == FOLD_ABJAD_SHIN;
}

static void put_doubled(fold_str_view s, bool doubled, uint32_t src, fold_out *out) {
    if (doubled && s.len > 0) {
        fold_internal_out_put_bytes(out, s.data, 1, src);
    }
    fold_internal_out_put_bytes(out, s.data, s.len, src);
}

static void emit_marbuta(const fold_tables *t, const abjad_letter *l, const abjad_letter *prev, uint32_t style,
                         fold_out *out) {
    fold_str ending = fold_internal_abjad_const(t, ABJAD_CONST_ARABIC_MARBUTA + style);
    fold_str_view value = fold_pool_view(t, ending);
    bool has_fatha = prev != NULL && prev->vowel_len == 1 && prev->vowel[0] == 'a';
    size_t skip = has_fatha && value.len > 0 && value.data[0] == 'a' ? 1u : 0u;
    if (value.len > skip) {
        fold_internal_out_put_bytes(out, value.data + skip, value.len - skip, l->src);
    }
}

static void emit_arabic_letters(const fold_tables *t, const abjad_letter *w, size_t count, int style, bool persian,
                                fold_out *out) {
    size_t start = out->len;
    uint32_t s = (uint32_t)(style - 1);
    size_t first = 0;
    if (count > 2 && w[0].cp == 0x0627u && w[1].cp == 0x0644u) {
        fold_internal_out_put_str(out, t, fold_internal_abjad_const(t, ABJAD_CONST_ARABIC_ARTICLE + s), w[0].src);
        first = 2;
    }
    for (size_t k = first; k < count; ++k) {
        const abjad_letter *l = &w[k];
        const abjad_letter *next = k + 1 < count ? &w[k + 1] : NULL;
        bool at_start = k == first;
        bool before_u = k > first && w[k - 1].vowel_len == 1 && w[k - 1].vowel[0] == 'u';
        bool before_i = k > first && w[k - 1].vowel_len == 1 && w[k - 1].vowel[0] == 'i';
        bool lengthens = l->vowel_len == 0 && !l->shadda && !l->sukun &&
                         ((l->ch.role == FOLD_ABJAD_WAW && before_u) || (l->ch.role == FOLD_ABJAD_YEH && before_i));
        if (lengthens) {
            continue;
        }
        switch ((fold_abjad_role)l->ch.role) {
        case FOLD_ABJAD_CONSONANT:
        case FOLD_ABJAD_AIN: {
            fold_str_view val = fold_pool_view(t, l->ch.value[s]);
            fold_str spelling = 0;
            if (persian && style >= 2 &&
                fold_internal_rule_spelling(t, FOLD_SPELLING_ABJAD_PERSIAN, l->cp, &spelling)) {
                val = fold_pool_view(t, spelling);
            }
            put_doubled(val, l->shadda, l->src, out);
            if (l->vowel_len > 0) {
                fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
            } else if (style >= 2 && at_start && !l->sukun && next != NULL &&
                       is_consonant_role((fold_abjad_role)next->ch.role)) {
                fold_internal_out_put_cp(out, 'a', l->src);
            }
            break;
        }
        case FOLD_ABJAD_ALEF:
            if (l->vowel_len > 0) {
                fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
            } else if (at_start || !ends_with_vowel(out, start)) {
                fold_internal_out_put_str(out, t, l->ch.value[s], l->src);
            }
            break;
        case FOLD_ABJAD_WAW:
            if (l->vowel_len > 0 || at_start || ends_with_vowel(out, start) ||
                (next != NULL && next->ch.role == FOLD_ABJAD_ALEF)) {
                bool persian_v = persian && style == 3 && l->cp == 0x0648u;
                fold_str_view wv = {.data = persian_v ? "v" : "w", .len = 1};
                put_doubled(wv, l->shadda, l->src, out);
                fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
            } else {
                fold_internal_out_put_str(out, t, fold_internal_abjad_const(t, ABJAD_CONST_ARABIC_WAW + s), l->src);
            }
            break;
        case FOLD_ABJAD_YEH:
            if (l->vowel_len > 0 || at_start || ends_with_vowel(out, start) ||
                (next != NULL && next->ch.role == FOLD_ABJAD_ALEF)) {
                fold_str_view yv = {.data = "y", .len = 1};
                put_doubled(yv, l->shadda, l->src, out);
                fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
            } else {
                uint32_t idx = next != NULL ? (ABJAD_CONST_ARABIC_YEH + s) : ABJAD_CONST_ARABIC_YEH;
                fold_internal_out_put_str(out, t, fold_internal_abjad_const(t, idx), l->src);
            }
            break;
        case FOLD_ABJAD_MAKSURA:
            fold_internal_out_put_cp(out, 'a', l->src);
            break;
        case FOLD_ABJAD_MARBUTA:
            if (next != NULL) {
                fold_internal_out_put_cp(out, 't', l->src);
            } else {
                emit_marbuta(t, l, k > first ? l - 1 : NULL, s, out);
            }
            break;
        case FOLD_ABJAD_HAMZA:
            fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
            break;
        case FOLD_ABJAD_VOWEL_LETTER:
            fold_internal_out_put_str(out, t, l->ch.value[s], l->src);
            break;
        case FOLD_ABJAD_NONE:
        case FOLD_ABJAD_HE:
        case FOLD_ABJAD_SHIN:
        case FOLD_ABJAD_VOWEL:
        case FOLD_ABJAD_SHADDA:
        case FOLD_ABJAD_SUKUN:
        case FOLD_ABJAD_DAGESH:
        case FOLD_ABJAD_SHIN_DOT:
        case FOLD_ABJAD_SIN_DOT:
        case FOLD_ABJAD_RAFE:
        case FOLD_ABJAD_GERESH:
        case FOLD_ABJAD_SHEVA:
            break;
        }
    }
}

/* The marks a word entry already accounts for: a superscript alef, and fathatan beside a final alef. */
static bool is_entry_mark(const fold_unit *u, size_t n, size_t k, bool *tanwin) {
    if (u[k].cp != 0x064Bu) {
        return u[k].cp == 0x0670u;
    }
    *tanwin = n > 2 && ((k + 1 == n && u[k - 1].cp == 0x0627u) || (k + 2 == n && u[k + 1].cp == 0x0627u));
    return *tanwin;
}

/* Exact letters can distinguish words which share a primary key. Other pointing takes precedence over both lookups.
   Persian or Urdu letters anywhere in the text select the reading those languages give a shared spelling. */
static bool find_abjad_word(const fold_ctx *ctx, const fold_unit *u, size_t n, bool exact, fold_word *word) {
    const fold_tables *t = ctx->tables;
    char key[ABJAD_KEY_CAP];
    size_t len = 0;
    bool changed = false;
    bool tanwin = false;
    for (size_t k = 0; k < n; ++k) {
        fold_abjad_char c;
        if (exact && fold_internal_abjad_char(t, u[k].cp, &c) && is_abjad_mark((fold_abjad_role)c.role)) {
            if (!is_entry_mark(u, n, k, &tanwin)) {
                return false;
            }
            continue;
        }
        fold_kind kind = fold_kind_of(u[k].entry);
        if (kind == FOLD_KIND_DROP) {
            continue;
        }
        uint32_t cp = u[k].cp;
        if (kind == FOLD_KIND_CHAR) {
            changed = true;
            if (!exact && (k + 1 < n || !fold_internal_rule_has(t, FOLD_SET_ABJAD_WORD_LETTERS, cp))) {
                cp = fold_payload_of(u[k].entry);
            }
        }
        if (len > sizeof key - 5) {
            return false;
        }
        len += fold_internal_encode_utf8(cp, key + len);
    }
    if (len == 0) {
        return false;
    }
    bool regional = (ctx->mask & fold_mask_of(FOLD_SCRIPT_ARABIC_FA)) != 0u;
    if (fold_internal_find_abjad_word(t, key, len, regional, word) ||
        (exact && changed && find_abjad_word(ctx, u, n, false, word))) {
        fold_str_view reading = fold_pool_view(t, word->value);
        return !tanwin || (reading.len > 0 && reading.data[reading.len - 1] == 'n');
    }
    return false;
}

static bool put_spelling(const fold_unit *u, size_t n, fold_str_view reading, fold_out *out) {
    if (reading.len == 0u) {
        return false;
    }
    for (size_t r = 0; r < reading.len; ++r) {
        size_t idx = (size_t)(((uint64_t)(2u * r + 1u) * (uint64_t)n) / (uint64_t)(2u * reading.len));
        fold_internal_out_put_bytes(out, reading.data + r, 1, u[idx].src);
    }
    return true;
}

static bool put_word(const fold_tables *t, const fold_unit *u, size_t n, int style, fold_word word, fold_out *out) {
    fold_str chosen = style == 2 ? word.value : ((word.alternate & 0xFFu) != 0u ? word.alternate : word.value);
    fold_str_view reading = fold_pool_view(t, chosen);
    return put_spelling(u, n, reading, out);
}

static bool try_abjad_word(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, bool exact, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_word word;
    if (style < 2 || t->abjad_words.count == 0u || !find_abjad_word(ctx, u, n, exact, &word)) {
        return false;
    }
    if (!exact && word.value != word.alternate && (word.alternate & 0xffu)) {
        out->hebrew_variant = true;
    }
    return put_word(t, u, n, style, word, out);
}

typedef struct abjad_affix {
    size_t letters;
    fold_str_view spelling;
    bool arabic_only;
    bool variant;
} abjad_affix;

static fold_str_view affix_rows(const fold_tables *t, fold_rule_sequence group, uint32_t cp) {
    uint32_t count = fold_internal_rule_count(t, group);
    return count ? fold_internal_rule_sequence(t, group, cp % count) : (fold_str_view){0};
}

static bool next_rule(fold_str_view *list, fold_str_view *row) {
    if (!list->len) {
        return false;
    }
    size_t len = 0;
    while (len < list->len && list->data[len] != ' ') {
        ++len;
    }
    *row = (fold_str_view){.data = list->data, .len = len};
    size_t used = len + (len < list->len ? 1u : 0u);
    list->data += used;
    list->len -= used;
    return true;
}

static bool match_affix(const fold_tables *t, fold_str_view row, const fold_unit *u, size_t n, bool suffix, int style,
                        abjad_affix *part) {
    size_t len = 0;
    size_t pos = 0;
    while (pos < row.len && row.data[pos] != '=') {
        uint32_t cp;
        size_t width = fold_internal_decode_utf8(row.data, row.len, pos, &cp);
        if (!width || len + 2 >= n || u[suffix ? n - 1 - len : len].cp != cp) {
            return false;
        }
        pos += width;
        ++len;
    }
    if (!len || pos >= row.len ||
        (len == 1 && n < 5 &&
         !fold_internal_rule_has(t, suffix ? FOLD_SET_ABJAD_SHORT_SUFFIX : FOLD_SET_ABJAD_SHORT_PREFIX,
                                 u[suffix ? n - 1 : 0].cp))) {
        return false;
    }
    ++pos;
    part->arabic_only = pos < row.len && row.data[pos] == '!';
    pos += part->arabic_only;
    size_t start = pos;
    while (pos < row.len && row.data[pos] != '/') {
        ++pos;
    }
    part->variant = pos < row.len;
    if (style == 3 && part->variant) {
        start = pos + 1;
        pos = row.len;
    }
    part->letters = len;
    part->spelling = (fold_str_view){.data = row.data + start, .len = pos - start};
    return pos > start;
}

static void put_prefix(const fold_tables *t, const fold_unit *u, abjad_affix prefix, fold_out *out) {
    fold_str_view s = prefix.spelling;
    if (!s.len) {
        return;
    }
    if (s.data[s.len - 1] != '~') {
        fold_internal_out_put_bytes(out, s.data, s.len, u->src);
        return;
    }
    fold_abjad_char ch;
    uint32_t cp = u[prefix.letters].cp;
    if (fold_internal_rule_has(t, FOLD_SET_ABJAD_SUN_LETTERS, cp) && fold_internal_abjad_char(t, cp, &ch)) {
        fold_internal_out_put_bytes(out, s.data, s.len - 1, u->src);
        fold_internal_out_put_str(out, t, ch.value[0], u->src);
    } else if (prefix.letters == 2 && u[0].cp == 0x0627u) {
        fold_internal_out_put_str(out, t, fold_internal_abjad_const(t, ABJAD_CONST_ARABIC_ARTICLE + 2), u->src);
    } else {
        fold_internal_out_put_bytes(out, s.data, s.len - 1, u->src);
        fold_internal_out_put_cp(out, 'l', u->src);
    }
}

/* After l or m, a stem shaped CCoC is an infinitive or a noun of that shape, not a participle read with u. */
static bool is_hebrew_shape(const fold_tables *t, const fold_unit *u, size_t n, abjad_affix prefix, fold_word word) {
    if (prefix.letters != 1 || n != 5 || u[3].cp != 0x05D5u || (u[0].cp != 0x05DCu && u[0].cp != 0x05DEu)) {
        return false;
    }
    fold_str_view reading = fold_pool_view(t, word.value);
    return memchr(reading.data, 'u', reading.len) != NULL;
}

/* A short word ending in ين or ون, or a participle ending in ه but not ته, has the shape of a word
   rather than an ending. */
static bool is_arabic_shape(const fold_unit *u, size_t n, abjad_affix prefix, abjad_affix suffix) {
    if (prefix.letters != 0 || suffix.letters == 0) {
        return false;
    }
    uint32_t last = u[n - 1].cp;
    return (n == 4 && last == 0x0646u && (u[2].cp == 0x064Au || u[2].cp == 0x0648u)) ||
           (n == 5 && last == 0x0647u && u[1].cp == 0x0627u && u[3].cp != 0x062Au);
}

static bool known_stem(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, bool hebrew, abjad_affix prefix,
                       abjad_affix suffix, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_word word;
    if ((prefix.arabic_only || suffix.arabic_only) && (ctx->mask & fold_mask_of(FOLD_SCRIPT_ARABIC_FA)) != 0u) {
        return false;
    }
    size_t len = n - prefix.letters - suffix.letters;
    bool article = prefix.spelling.len && prefix.spelling.data[prefix.spelling.len - 1] == '~';
    if (!hebrew && !article && prefix.letters == 2 && len < 3) {
        return false; /* An Arabic-script word of four letters rarely splits in the middle. */
    }
    if (!hebrew && is_arabic_shape(u, n, prefix, suffix)) {
        return false;
    }
    /* A final tilde asks for the first reading of the stem, as the article does. */
    fold_str_view ending = suffix.spelling;
    bool formal = ending.len != 0 && ending.data[ending.len - 1] == '~';
    ending.len -= formal ? 1u : 0u;
    if (!find_abjad_word(ctx, u + prefix.letters, len, !hebrew, &word) ||
        (hebrew && suffix.letters == 0 && is_hebrew_shape(t, u, n, prefix, word))) {
        return false;
    }
    if (hebrew && (prefix.variant || suffix.variant || (word.value != word.alternate && (word.alternate & 0xffu)))) {
        out->hebrew_variant = true;
    }
    put_prefix(t, u, prefix, out);
    put_word(t, u + prefix.letters, len, article || formal ? 2 : style, word, out);
    if (suffix.letters) {
        fold_internal_out_put_bytes(out, ending.data, ending.len, u[n - suffix.letters].src);
    }
    return true;
}

static bool try_suffix(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, bool hebrew, abjad_affix prefix,
                       fold_out *out) {
    const fold_tables *t = ctx->tables;
    if (n - prefix.letters < 4) {
        return false;
    }
    fold_rule_sequence group = hebrew ? FOLD_SEQUENCE_ABJAD_HEBREW_SUFFIXES : FOLD_SEQUENCE_ABJAD_ARABIC_SUFFIXES;
    fold_str_view rows = affix_rows(t, group, u[n - 1].cp);
    fold_str_view row;
    while (next_rule(&rows, &row)) {
        abjad_affix suffix;
        if (match_affix(t, row, u + prefix.letters, n - prefix.letters, true, style, &suffix) &&
            known_stem(ctx, u, n, style, hebrew, prefix, suffix, out)) {
            return true;
        }
    }
    return false;
}

static bool try_affixes(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, bool hebrew, fold_out *out) {
    const fold_tables *t = ctx->tables;
    if (style < 2 || n < 4 || n > ABJAD_KEY_CAP) {
        return false;
    }
    fold_rule_sequence group = hebrew ? FOLD_SEQUENCE_ABJAD_HEBREW_PREFIXES : FOLD_SEQUENCE_ABJAD_ARABIC_PREFIXES;
    abjad_affix none = {0};
    fold_str_view rows = affix_rows(t, group, u[0].cp);
    fold_str_view row;
    while (next_rule(&rows, &row)) {
        abjad_affix prefix;
        if (match_affix(t, row, u, n, false, style, &prefix) &&
            (known_stem(ctx, u, n, style, hebrew, prefix, none, out) ||
             try_suffix(ctx, u, n, style, hebrew, prefix, out))) {
            return true;
        }
    }
    return try_suffix(ctx, u, n, style, hebrew, none, out);
}

static fold_rule_sequence word_patterns(const fold_tables *t, const abjad_letter *w, size_t n, bool hebrew) {
    if (hebrew) {
        return FOLD_SEQUENCE_ABJAD_HEBREW_PATTERNS;
    }
    bool persian = false;
    for (size_t i = 0; i < n; ++i) {
        if (fold_internal_rule_has(t, FOLD_SET_ABJAD_URDU_LETTERS, w[i].cp)) {
            return FOLD_SEQUENCE_ABJAD_URDU_PATTERNS;
        }
        persian = persian || fold_internal_rule_has(t, FOLD_SET_ABJAD_PERSIAN_LETTERS, w[i].cp);
    }
    return persian ? FOLD_SEQUENCE_ABJAD_PERSIAN_PATTERNS : FOLD_SEQUENCE_ABJAD_ARABIC_PATTERNS;
}

static bool match_shape(bool hebrew, fold_str_view row, const abjad_letter *w, size_t n, bool common,
                        fold_str_view *result) {
    size_t pos = 0;
    for (size_t i = 0; i < n; ++i) {
        if (pos >= row.len) {
            return false;
        }
        if (row.data[pos] == 'C') {
            uint32_t role = w[i].ch.role;
            if (role != FOLD_ABJAD_CONSONANT && role != FOLD_ABJAD_SHIN && !(role == FOLD_ABJAD_AIN && !hebrew)) {
                return false;
            }
            ++pos;
        } else {
            uint32_t cp;
            pos += fold_internal_decode_utf8(row.data, row.len, pos, &cp);
            if (cp != w[i].cp) {
                return false;
            }
        }
    }
    if (pos >= row.len || row.data[pos++] != '=') {
        return false;
    }
    size_t start = pos;
    while (pos < row.len && row.data[pos] != '/') {
        ++pos;
    }
    if (common && pos < row.len) {
        start = pos + 1;
        pos = row.len;
    }
    *result = (fold_str_view){.data = row.data + start, .len = pos - start};
    return result->len != 0;
}

static void spell_pattern(const fold_tables *t, const abjad_letter *w, size_t n, fold_rule_sequence group,
                          fold_str_view reading, fold_out *out) {
    size_t k = 0;
    for (size_t i = 0; i < reading.len; ++i) {
        char c = reading.data[i];
        if (c >= '1' && c <= '9' && (size_t)(c - '1') < n) {
            k = (size_t)(c - '1');
            const abjad_letter *l = w + k;
            fold_str spelling = l->ch.value[1];
            if (group == FOLD_SEQUENCE_ABJAD_HEBREW_PATTERNS && k > 0 && (l->ch.soft & 0xffu) != 0) {
                spelling = l->ch.soft;
            } else if (group == FOLD_SEQUENCE_ABJAD_PERSIAN_PATTERNS || group == FOLD_SEQUENCE_ABJAD_URDU_PATTERNS) {
                fold_str regional;
                if (fold_internal_rule_spelling(t, FOLD_SPELLING_ABJAD_PERSIAN, l->cp, &regional)) {
                    spelling = regional;
                }
            }
            fold_internal_out_put_str(out, t, spelling, l->src);
        } else {
            fold_internal_out_put_bytes(out, reading.data + i, 1, w[k].src);
        }
    }
}

/* The generator groups shapes by length, most specific first within each source group. */
static bool pattern_in(const fold_tables *t, const abjad_letter *w, size_t n, int style, fold_rule_sequence group,
                       fold_rule_sequence language, fold_out *out) {
    uint32_t first = (uint32_t)n * 2u;
    if (first + 1u >= fold_internal_rule_count(t, group)) {
        return false;
    }
    for (uint32_t i = first; i <= first + 1u; ++i) {
        fold_str_view rows = fold_internal_rule_sequence(t, group, i);
        fold_str_view row;
        while (next_rule(&rows, &row)) {
            fold_str_view spelling;
            if (match_shape(language == FOLD_SEQUENCE_ABJAD_HEBREW_PATTERNS, row, w, n, style == 3, &spelling)) {
                if (language == FOLD_SEQUENCE_ABJAD_HEBREW_PATTERNS &&
                    spelling.data + spelling.len < row.data + row.len) {
                    out->hebrew_variant = true;
                }
                spell_pattern(t, w, n, language, spelling, out);
                return true;
            }
        }
    }
    return false;
}

static bool try_pattern(const fold_ctx *ctx, const abjad_letter *w, size_t n, int style, bool hebrew, fold_out *out) {
    if (style < 2 || n < 2 || n > 9 || (!hebrew && w[0].cp == 0x0627u && w[1].cp == 0x0644u)) {
        return false;
    }
    const fold_tables *t = ctx->tables;
    fold_rule_sequence group = !hebrew && (ctx->mask & fold_mask_of(FOLD_SCRIPT_ARABIC_FA)) == 0
                                   ? FOLD_SEQUENCE_ABJAD_ARABIC_PATTERNS
                                   : word_patterns(t, w, n, hebrew);
    return pattern_in(t, w, n, style, group, group, out) ||
           (!hebrew && pattern_in(t, w, n, style, FOLD_SEQUENCE_ABJAD_SHARED_PATTERNS, group, out));
}

static bool try_ezafe(const fold_ctx *ctx, const fold_unit *u, size_t n, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_str ending;
    if (n < 2 || !fold_internal_rule_spelling(t, FOLD_SPELLING_ABJAD_EZAFE, u[n - 1].cp, &ending)) {
        return false;
    }
    fold_str_view link = fold_pool_view(t, ending);
    size_t len = n - (fold_kind_of(u[n - 1].entry) == FOLD_KIND_DROP ? 1u : 0u);
    if (fold_internal_rule_has(t, FOLD_SET_ABJAD_EZAFE_YEH, u[n - 1].cp)) {
        if (n < 4 || !fold_internal_rule_has(t, FOLD_SET_ABJAD_WORD_JOINERS, u[n - 2].cp)) {
            return false;
        }
        len = n - 2;
    }
    if (link.len == 1) {
        bool regional = false;
        for (size_t k = 0; k < len; ++k) {
            regional = regional || fold_internal_rule_has(t, FOLD_SET_ABJAD_PERSIAN_LETTERS, u[k].cp);
        }
        if (!regional) {
            return false;
        }
    }
    fold_word word;
    if (!find_abjad_word(ctx, u, len, true, &word)) {
        return false;
    }
    fold_str_view stem = fold_pool_view(t, (word.alternate & 0xffu) ? word.alternate : word.value);
    if (link.len > 1) {
        if (stem.len < 3 || stem.data[stem.len - 2] != 'e' || stem.data[stem.len - 1] != 'h') {
            return false;
        }
        --stem.len;
    }
    if (!put_spelling(u, len, stem, out)) {
        return false;
    }
    fold_internal_out_put_bytes(out, link.data, link.len, u[n - 1].src);
    return true;
}

static bool joined_affixes(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_unit compact[ABJAD_STACK_CAP];
    if (style < 2 || n > ABJAD_STACK_CAP) {
        return false;
    }
    size_t used = 0;
    for (size_t i = 0; i < n; ++i) {
        if (fold_internal_rule_has(t, FOLD_SET_ABJAD_WORD_JOINERS, u[i].cp)) {
            continue;
        }
        fold_abjad_char ch;
        if (!fold_internal_abjad_char(t, u[i].cp, &ch) || is_abjad_mark((fold_abjad_role)ch.role)) {
            return false;
        }
        compact[used++] = u[i];
    }
    return used < n && try_affixes(ctx, compact, used, style, false, out);
}

/* The article before a stem that has no entry of its own but the shape of a word. */
static bool try_article_shape(const fold_ctx *ctx, const fold_unit *u, const abjad_letter *w, size_t n, int style,
                              fold_out *out) {
    if (style < 2 || n < 5 || u[0].cp != 0x0627u || u[1].cp != 0x0644u) {
        return false;
    }
    fold_out_mark start = fold_internal_out_mark(out);
    abjad_affix article = {.letters = 2, .spelling = {.data = style == 3 ? "a~" : "al", .len = 2}};
    put_prefix(ctx->tables, u, article, out);
    if (try_pattern(ctx, w + 2, n - 2, style, false, out)) {
        return true;
    }
    out->len = start.text;
    out->idx_len = start.index;
    return false;
}

/* Divide the article from the word it is written with. The space belongs to the word's first letter. Vowel marks can
 * stand between the letters. A single letter after it belongs to a short word such as alf. */
static void separate_article(const fold_tables *t, const fold_unit *u, size_t n, fold_out_mark start, fold_out *out) {
    if (out->status != FOLD_OK || out->len - start.text <= 2 || memcmp(out->text + start.text, "al", 2) != 0) {
        return;
    }
    const fold_unit *letters[4];
    size_t found = 0;
    for (size_t k = 0; k < n && found < 4; ++k) {
        fold_abjad_char c;
        if (!fold_internal_abjad_char(t, u[k].cp, &c) || !is_abjad_mark((fold_abjad_role)c.role)) {
            letters[found++] = &u[k];
        }
    }
    if (found < 4 || letters[0]->cp != 0x0627u || letters[1]->cp != 0x0644u) {
        return;
    }
    uint32_t stem = letters[2]->src;
    size_t tail = out->len - start.text - 2;
    if (out->with_index && out->idx_len - start.index != tail + 2) {
        return;
    }
    if (!fold_internal_out_put_cp(out, ' ', stem)) {
        return;
    }
    char *at = out->text + start.text + 2;
    memmove(at + 1, at, tail);
    *at = ' ';
    if (out->with_index) {
        uint32_t *source = out->src_index + start.index + 2;
        memmove(source + 1, source, tail * sizeof(*source));
        source[-2] = letters[0]->src;
        source[-1] = letters[1]->src;
        source[0] = stem;
        for (size_t j = 1; j <= tail && source[j] < stem; ++j) {
            source[j] = stem;
        }
    }
}

/* Catalogue romanizations can lose the accents that distinguish a digraph from a single letter.
   Only collapse a spelling when its source letter is present, in source order. */
static void catalogue_reading(const fold_tables *t, const fold_unit *u, size_t n, fold_out_mark start, fold_out *out) {
    if (out->status != FOLD_OK || out->len <= start.text) {
        return;
    }
    char *text = out->text + start.text;
    size_t len = out->len - start.text;
    for (size_t i = 0; i < len; ++i) {
        if ((unsigned char)text[i] >= 128u) {
            return;
        }
    }
    size_t write = 0;
    size_t at = 0;
    for (size_t k = 0; k < n && at < len; ++k) {
        uint32_t replacement = fold_internal_rule_letter(t, FOLD_LETTERS_ABJAD_CATALOGUE, u[k].cp);
        fold_abjad_char c;
        if (replacement == 0 || replacement > 127 || !fold_internal_abjad_char(t, u[k].cp, &c)) {
            continue;
        }
        fold_str_view source = fold_pool_view(t, c.value[1]);
        if (!source.len) {
            continue;
        }
        size_t pos = at;
        while (pos + source.len <= len && memcmp(text + pos, source.data, source.len) != 0) {
            ++pos;
        }
        if (pos + source.len > len) {
            break;
        }
        while (at < pos) {
            text[write] = text[at];
            if (out->with_index) {
                out->src_index[start.index + write] = out->src_index[start.index + at];
            }
            ++at;
            ++write;
        }
        text[write] = (char)replacement;
        if (out->with_index) {
            out->src_index[start.index + write] = out->src_index[start.index + at];
        }
        ++write;
        at += source.len;
    }
    size_t tail = len - at;
    if (write < at && tail) {
        memmove(text + write, text + at, tail);
        if (out->with_index) {
            memmove(out->src_index + start.index + write, out->src_index + start.index + at, tail * sizeof(uint32_t));
        }
    }
    write += tail;
    if (n && write >= 2 && text[write - 2] == 'e' && text[write - 1] == 'h' &&
        fold_internal_rule_has(t, FOLD_SET_ABJAD_CATALOGUE_HE, u[n - 1].cp)) {
        text[write - 2] = 'a';
        --write;
    }
    out->len = start.text + write;
    if (out->with_index) {
        out->idx_len = start.index + write;
    }
}

static void arabic_reading(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    if ((style == 3 && try_ezafe(ctx, u, n, out)) || try_abjad_word(ctx, u, n, style, true, out)) {
        return;
    }
    abjad_letter stack_buf[ABJAD_STACK_CAP];
    size_t alloc_bytes = 0;
    abjad_letter *w = alloc_letters(ctx, n, stack_buf, &alloc_bytes, out);
    if (w == NULL) {
        return;
    }
    bool pointed = false;
    size_t count = collect_abjad_letters(ctx->tables, u, n, w, &pointed, 0);
    bool persian = (ctx->mask & fold_mask_of(FOLD_SCRIPT_ARABIC_FA)) != 0u;
    bool found = count == n
                     ? try_affixes(ctx, u, n, style, false, out) || try_pattern(ctx, w, count, style, false, out) ||
                           try_article_shape(ctx, u, w, count, style, out)
                     : joined_affixes(ctx, u, n, style, out);
    if (!found) {
        emit_arabic_letters(ctx->tables, w, count, style, persian, out);
    }
    if (alloc_bytes > 0) {
        fold_internal_free(ctx->alloc, w, alloc_bytes, alignof(abjad_letter));
    }
}

void fold_internal_arabic(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    if (style == 4) {
        /* A catalogue spells each word by its own letters, whatever language the words beside it are in. */
        uint32_t regional = fold_mask_of(FOLD_SCRIPT_ARABIC_FA);
        fold_ctx word = *ctx;
        word.mask &= ~regional;
        for (size_t i = 0; i < n; ++i) {
            word.mask |= fold_mask_of(fold_script_of(u[i].entry)) & regional;
        }
        fold_out_mark start = fold_internal_out_mark(out);
        arabic_reading(&word, u, n, 2, out);
        catalogue_reading(ctx->tables, u, n, start, out);
        separate_article(ctx->tables, u, n, start, out);
    } else {
        arabic_reading(ctx, u, n, style, out);
    }
}

static void emit_hebrew_waw(const abjad_letter *l, const abjad_letter *next, fold_str_view vowel, bool at_start,
                            size_t start, size_t *io_k, fold_out *out) {
    if (l->dagesh && vowel.len == 0 && !at_start) {
        fold_internal_out_put_cp(out, 'u', l->src);
    } else if (vowel.len == 1 && vowel.data[0] == 'o' && !at_start) {
        fold_internal_out_put_cp(out, 'o', l->src);
    } else if (vowel.len > 0) {
        fold_internal_out_put_cp(out, 'v', l->src);
        fold_internal_out_put_bytes(out, vowel.data, vowel.len, l->src);
    } else if (next != NULL && next->ch.role == FOLD_ABJAD_WAW) {
        fold_internal_out_put_cp(out, 'v', l->src);
        ++(*io_k);
    } else if (at_start || ends_with_vowel(out, start)) {
        fold_internal_out_put_cp(out, 'v', l->src);
    } else {
        fold_internal_out_put_cp(out, 'o', l->src);
    }
}

static void emit_hebrew_yeh(const abjad_letter *l, const abjad_letter *next, fold_str_view vowel, bool at_start,
                            size_t start, int style, size_t *io_k, fold_out *out) {
    if (vowel.len > 0) {
        fold_internal_out_put_cp(out, 'y', l->src);
        fold_internal_out_put_bytes(out, vowel.data, vowel.len, l->src);
    } else if (next != NULL && next->ch.role == FOLD_ABJAD_YEH) {
        if (next->vowel_len == 0) {
            if (at_start || ends_with_vowel(out, start)) {
                fold_internal_out_put_cp(out, 'y', l->src);
            } else {
                fold_internal_out_put_bytes(out, style == 1 ? "ay" : "ai", 2, l->src);
            }
            ++(*io_k);
        } else if (at_start || ends_with_vowel(out, start)) {
            fold_internal_out_put_cp(out, 'y', l->src);
            fold_internal_out_put_bytes(out, next->vowel, next->vowel_len, next->src);
            ++(*io_k);
        } else {
            fold_internal_out_put_cp(out, 'i', l->src);
        }
    } else if (at_start || ends_with_vowel(out, start)) {
        if (!(ends_with_vowel(out, start) && fold_internal_out_last_ascii(out) == 'i')) {
            fold_internal_out_put_cp(out, 'y', l->src);
        }
    } else {
        fold_internal_out_put_cp(out, 'i', l->src);
    }
}

static void emit_hebrew_letters(const fold_tables *t, const abjad_letter *w, size_t count, bool pointed, int style,
                                fold_out *out) {
    size_t start = out->len;
    uint32_t s = (uint32_t)(style - 1);
    for (size_t k = 0; k < count; ++k) {
        const abjad_letter *l = &w[k];
        const abjad_letter *next = k + 1 < count ? &w[k + 1] : NULL;
        bool at_start = k == 0;
        fold_str_view vowel = {
            .data = l->sheva ? (at_start ? "e" : "") : l->vowel,
            .len = l->sheva ? (at_start ? 1u : 0u) : l->vowel_len,
        };
        bool guess_a =
            !pointed && style == 2 && at_start && next != NULL && is_consonant_role((fold_abjad_role)next->ch.role);
        switch ((fold_abjad_role)l->ch.role) {
        case FOLD_ABJAD_CONSONANT:
        case FOLD_ABJAD_SHIN: {
            fold_str_view spelled = fold_pool_view(t, l->ch.value[s]);
            if (l->ch.role == FOLD_ABJAD_SHIN && l->sin_dot) {
                spelled = (fold_str_view){.data = "s", .len = 1};
            }
            if (l->geresh && (l->ch.geresh & 0xFFu) != 0u) {
                spelled = fold_pool_view(t, l->ch.geresh);
            } else if ((l->ch.soft & 0xFFu) != 0u && !at_start && !l->dagesh && (pointed || style == 1)) {
                spelled = fold_pool_view(t, l->ch.soft);
            }
            fold_internal_out_put_bytes(out, spelled.data, spelled.len, l->src);
            if (vowel.len > 0) {
                fold_internal_out_put_bytes(out, vowel.data, vowel.len, l->src);
            } else if (guess_a) {
                fold_internal_out_put_cp(out, 'a', l->src);
            }
            break;
        }
        case FOLD_ABJAD_ALEF:
        case FOLD_ABJAD_AIN:
            if (vowel.len > 0) {
                fold_internal_out_put_bytes(out, vowel.data, vowel.len, l->src);
            } else if (!pointed && (next == NULL || at_start)) {
                fold_internal_out_put_cp(out, 'a', l->src);
            }
            break;
        case FOLD_ABJAD_WAW:
            emit_hebrew_waw(l, next, vowel, at_start, start, &k, out);
            break;
        case FOLD_ABJAD_YEH:
            emit_hebrew_yeh(l, next, vowel, at_start, start, style, &k, out);
            break;
        case FOLD_ABJAD_HE:
            if (next == NULL && !l->dagesh && vowel.len == 0) {
                if (!ends_with_vowel(out, start)) {
                    fold_internal_out_put_str(out, t, fold_internal_abjad_const(t, ABJAD_CONST_HEBREW_FINAL_HE + s),
                                              l->src);
                } else if (style == 2) {
                    fold_internal_out_put_cp(out, 'h', l->src);
                }
            } else {
                fold_internal_out_put_cp(out, 'h', l->src);
                if (vowel.len > 0) {
                    fold_internal_out_put_bytes(out, vowel.data, vowel.len, l->src);
                } else if (guess_a) {
                    fold_internal_out_put_cp(out, 'a', l->src);
                }
            }
            break;
        case FOLD_ABJAD_NONE:
        case FOLD_ABJAD_MAKSURA:
        case FOLD_ABJAD_MARBUTA:
        case FOLD_ABJAD_HAMZA:
        case FOLD_ABJAD_VOWEL_LETTER:
        case FOLD_ABJAD_VOWEL:
        case FOLD_ABJAD_SHADDA:
        case FOLD_ABJAD_SUKUN:
        case FOLD_ABJAD_DAGESH:
        case FOLD_ABJAD_SHIN_DOT:
        case FOLD_ABJAD_SIN_DOT:
        case FOLD_ABJAD_RAFE:
        case FOLD_ABJAD_GERESH:
        case FOLD_ABJAD_SHEVA:
            break;
        }
    }
}

static void hebrew_reading(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    abjad_letter stack_buf[ABJAD_STACK_CAP];
    size_t alloc_bytes = 0;
    abjad_letter *w = alloc_letters(ctx, n, stack_buf, &alloc_bytes, out);
    if (w == NULL) {
        return;
    }
    bool pointed = false;
    size_t count = collect_abjad_letters(ctx->tables, u, n, w, &pointed, 0);
    if (count != n || (!try_abjad_word(ctx, u, n, style, false, out) && !try_affixes(ctx, u, n, style, true, out) &&
                       !try_pattern(ctx, w, count, style, true, out))) {
        emit_hebrew_letters(ctx->tables, w, count, pointed, style == 1 ? 1 : 2, out);
    }
    if (alloc_bytes > 0) {
        fold_internal_free(ctx->alloc, w, alloc_bytes, alignof(abjad_letter));
    }
}

void fold_internal_hebrew(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    if (style == 3) {
        fold_out_mark start = fold_internal_out_mark(out);
        hebrew_reading(ctx, u, n, 2, out);
        catalogue_reading(ctx->tables, u, n, start, out);
    } else {
        hebrew_reading(ctx, u, n, style == 4 ? 3 : style, out);
    }
}

void fold_internal_syriac(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    if (style == 2 && try_abjad_word(ctx, u, n, style, true, out)) {
        return;
    }
    abjad_letter stack_buf[ABJAD_STACK_CAP];
    size_t alloc_bytes = 0;
    abjad_letter *w = alloc_letters(ctx, n, stack_buf, &alloc_bytes, out);
    if (w == NULL) {
        return;
    }
    bool pointed = false;
    size_t count = collect_abjad_letters(ctx->tables, u, n, w, &pointed, 0);
    if (style == 2 && n == count && n >= 3 && n <= 5 &&
        pattern_in(ctx->tables, w, n, style, FOLD_SEQUENCE_ABJAD_SYRIAC_PATTERNS, FOLD_SEQUENCE_ABJAD_SYRIAC_PATTERNS,
                   out)) {
        count = 0;
    }
    size_t start = out->len;
    for (size_t k = 0; k < count; ++k) {
        const abjad_letter *l = &w[k];
        bool at_start = k == 0;
        switch ((fold_abjad_role)l->ch.role) {
        case FOLD_ABJAD_CONSONANT:
            fold_internal_out_put_str(out, ctx->tables, l->ch.value[0], l->src);
            fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
            break;
        case FOLD_ABJAD_ALEF:
        case FOLD_ABJAD_AIN:
            if (l->vowel_len > 0) {
                fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
            } else if ((at_start && (count < 2 || !w[1].carrier)) ||
                       (k + 1 == count && !(pointed && ends_with_vowel(out, start)))) {
                fold_internal_out_put_cp(out, 'a', l->src);
            }
            break;
        case FOLD_ABJAD_WAW:
        case FOLD_ABJAD_YEH: {
            if (l->carrier && !at_start) {
                fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
                break;
            }
            bool consonant = l->vowel_len > 0 || at_start || ends_with_vowel(out, start);
            uint32_t cp =
                consonant ? (l->ch.role == FOLD_ABJAD_WAW ? 'w' : 'y') : (l->ch.role == FOLD_ABJAD_WAW ? 'u' : 'i');
            fold_internal_out_put_cp(out, cp, l->src);
            fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
            break;
        }
        case FOLD_ABJAD_NONE:
        case FOLD_ABJAD_MAKSURA:
        case FOLD_ABJAD_MARBUTA:
        case FOLD_ABJAD_HAMZA:
        case FOLD_ABJAD_VOWEL_LETTER:
        case FOLD_ABJAD_HE:
        case FOLD_ABJAD_SHIN:
        case FOLD_ABJAD_VOWEL:
        case FOLD_ABJAD_SHADDA:
        case FOLD_ABJAD_SUKUN:
        case FOLD_ABJAD_DAGESH:
        case FOLD_ABJAD_SHIN_DOT:
        case FOLD_ABJAD_SIN_DOT:
        case FOLD_ABJAD_RAFE:
        case FOLD_ABJAD_GERESH:
        case FOLD_ABJAD_SHEVA:
            break;
        }
    }
    if (alloc_bytes > 0) {
        fold_internal_free(ctx->alloc, w, alloc_bytes, alignof(abjad_letter));
    }
}

static bool emit_thaana_sukun(const fold_tables *t, const abjad_letter *l, const abjad_letter *next, unsigned form,
                              fold_out *out) {
    fold_str spelling;
    fold_rule_spelling rule = form == 0 ? FOLD_SPELLING_ABJAD_THAANA_SUKUN : FOLD_SPELLING_ABJAD_THAANA_SHORT_SUKUN;
    if (fold_internal_rule_spelling(t, rule, l->cp, &spelling)) {
        fold_internal_out_put_str(out, t, spelling, l->src);
        return true;
    }
    if (!fold_internal_rule_has(t, FOLD_SET_ABJAD_THAANA_GEMINATION, l->cp)) {
        return false;
    }
    fold_str_view following = next != NULL ? fold_pool_view(t, next->ch.value[form]) : (fold_str_view){0};
    if (following.len == 1) {
        fold_internal_out_put_bytes(out, following.data, 1, l->src);
    } else {
        fold_internal_out_put_cp(out, 'h', l->src);
    }
    return true;
}

void fold_internal_thaana(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    abjad_letter stack_buf[ABJAD_STACK_CAP];
    size_t alloc_bytes = 0;
    abjad_letter *w = alloc_letters(ctx, n, stack_buf, &alloc_bytes, out);
    if (w == NULL) {
        return;
    }
    bool pointed = false;
    unsigned form = style == 2 ? 1u : 0u;
    size_t count = collect_abjad_letters(ctx->tables, u, n, w, &pointed, form);
    for (size_t k = 0; k < count; ++k) {
        const abjad_letter *l = &w[k];
        if (l->sukun && l->vowel_len == 0 &&
            emit_thaana_sukun(ctx->tables, l, k + 1 < count ? l + 1 : NULL, form, out)) {
            continue;
        }
        if (l->ch.role == FOLD_ABJAD_CONSONANT) {
            fold_internal_out_put_str(out, ctx->tables, l->ch.value[form], l->src);
        }
        fold_internal_out_put_bytes(out, l->vowel, l->vowel_len, l->src);
    }
    if (alloc_bytes > 0) {
        fold_internal_free(ctx->alloc, w, alloc_bytes, alignof(abjad_letter));
    }
}
