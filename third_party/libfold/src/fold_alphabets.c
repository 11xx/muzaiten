#include "fold_internal.h"

enum {
    GREEK_FIRST = 0x03B1,
    GREEK_LAST = 0x03C9,
    GREEK_GAMMA = 0x03B3,
    GREEK_IOTA = 0x03B9,
    LATIN_CAPITAL_D_STROKE = 0x0110,
    LATIN_SMALL_D_STROKE = 0x0111,
    COMBINING_ROUGH = 0x0314,
    COMBINING_GRAVE = 0x0300,
    COMBINING_ACUTE = 0x0301,
    COMBINING_DIAERESIS = 0x0308,
    COMBINING_PERISPOMENI = 0x0342,
    GREEK_STACK_CAP = 64,
};

typedef struct greek_letter {
    fold_unit unit;
    bool diaeresis;
    bool accent;
} greek_letter;

static bool is_basic_greek(uint32_t cp) {
    return cp >= GREEK_FIRST && cp <= GREEK_LAST;
}

static uint32_t greek_cp_at(const greek_letter *letters, size_t count, size_t i) {
    return i < count ? letters[i].unit.cp : 0u;
}

static bool greek_front_vowel_at(const fold_tables *t, const greek_letter *letters, size_t count, size_t i) {
    uint32_t c = greek_cp_at(letters, count, i);
    if (fold_internal_rule_has(t, FOLD_SET_GREEK_FRONT_VOWELS, c)) {
        return true;
    }
    return fold_internal_rule_has(t, FOLD_SET_GREEK_FRONT_BEFORE_IOTA, c) && i + 1 < count &&
           letters[i + 1].unit.cp == GREEK_IOTA && !letters[i + 1].diaeresis;
}

static bool greek_find_pair(const fold_tables *t, const fold_greek_style *st, uint32_t first, uint32_t second,
                            fold_greek_pair *out_pair) {
    for (uint32_t k = 0; k < st->pair_count; ++k) {
        uint32_t index = st->pair_first + k;
        const unsigned char *pair = t->greek_pairs.data + (size_t)index * 20u;
        if (fold_read_u32(pair, 0) == first && fold_read_u32(pair, 4) == second) {
            fold_internal_greek_pair(t, index, out_pair);
            return true;
        }
    }
    return false;
}

static bool greek_needs_customary(const fold_tables *t, const uint32_t *cps, size_t len) {
    fold_greek_style st;
    fold_internal_greek_style(t, 0, &st);
    for (uint32_t k = 0; k < st.pair_count; k++) {
        fold_greek_pair pair;
        fold_internal_greek_pair(t, st.pair_first + k, &pair);
        if (pair.kind != FOLD_GREEK_PAIR_EDGE && pair.kind != FOLD_GREEK_PAIR_CUSTOMARY) {
            continue;
        }
        for (size_t i = 1; i < len; i++) {
            if ((cps[i - 1] == pair.first || cps[i - 1] + 32u == pair.first) &&
                (cps[i] == pair.second || cps[i] + 32u == pair.second)) {
                return true;
            }
        }
    }
    return false;
}

static bool greek_has_breathing(const fold_tables *t, const uint32_t *cps, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (cps[i] == COMBINING_ROUGH) {
            return true;
        }
        if (cps[i] >= 0x1F00u && cps[i] <= 0x1FFFu) {
            fold_str_view form = fold_internal_decomp_of(t, cps[i]);
            for (size_t pos = 0; pos < form.len;) {
                uint32_t cp = 0;
                pos += fold_internal_decode_utf8(form.data, form.len, pos, &cp);
                if (cp == COMBINING_ROUGH) {
                    return true;
                }
            }
        }
    }
    return false;
}

static bool surname(const fold_tables *t, uint32_t first, uint32_t second, uint32_t third) {
    return fold_internal_rule_has(t, FOLD_SET_ARMENIAN_SURNAME_FINAL, third) &&
           fold_internal_rule_pair(t, FOLD_PAIRS_ARMENIAN_SURNAME, first, second);
}

static uint32_t lower_letter(const fold_tables *t, uint32_t cp) {
    if (fold_has_decomp(fold_internal_entry_for(t, cp))) {
        fold_str_view form = fold_internal_decomp_of(t, cp);
        if (form.len) {
            (void)fold_internal_decode_utf8(form.data, form.len, 0, &cp);
        }
    }
    return cp;
}

static bool needs_surname(const fold_tables *t, const uint32_t *cps, size_t len) {
    for (size_t i = 2; i < len; i++) {
        uint32_t cp = lower_letter(t, cps[i]);
        if (fold_internal_rule_has(t, FOLD_SET_ARMENIAN_SURNAME_FINAL, cp) &&
            fold_internal_rule_pair(t, FOLD_PAIRS_ARMENIAN_SURNAME, lower_letter(t, cps[i - 2]),
                                    lower_letter(t, cps[i - 1]))) {
            return true;
        }
    }
    return false;
}

static bool needs_georgian(const fold_tables *t, const uint32_t *cps, size_t len) {
    bool builtin = t == fold_tables_default();
    for (size_t i = 0; i < len; i++) {
        uint32_t cp = cps[i];
        if (builtin && cp >= 0x10D0u && cp < 0x1110u && !(FOLD_GEORGIAN_STARTS & (UINT64_C(1) << (cp - 0x10D0u)))) {
            continue;
        }
        cp = lower_letter(t, cp);
        fold_str text;
        if (fold_internal_rule_spelling(t, FOLD_SPELLING_GEORGIAN_RUSSIAN, cp, &text) ||
            (i + 1 < len && fold_internal_rule_pair(t, FOLD_PAIRS_GEORGIAN_RUSSIAN, cp, lower_letter(t, cps[i + 1])))) {
            return true;
        }
    }
    return false;
}

static bool armenian_needs_formal(const fold_tables *t, const uint32_t *cps, size_t len) {
    for (size_t i = 0; i < len; i++) {
        uint32_t cp = cps[i];
        if (cp >= 0x0531u && cp <= 0x0556u) {
            cp += 0x30u;
        }
        fold_str spelling;
        if (fold_internal_rule_spelling(t, FOLD_SPELLING_ARMENIAN_FORMAL, cp, &spelling)) {
            return true;
        }
        if (i > 0 && fold_internal_rule_spelling(t, FOLD_SPELLING_ARMENIAN_AFTER_VOWEL, cp, &spelling)) {
            uint32_t previous = cps[i - 1];
            if (previous >= 0x0531u && previous <= 0x0556u) {
                previous += 0x30u;
            }
            if (fold_internal_rule_has(t, FOLD_SET_ARMENIAN_VOWELS, previous) ||
                fold_internal_rule_has(t, FOLD_SET_ARMENIAN_PAIR_ENDS, previous) ||
                fold_script_of(fold_internal_entry_for(t, previous)) == FOLD_SCRIPT_INHERITED) {
                return true;
            }
        }
    }
    return false;
}

/* Only distinct letters governed by different conventions can make a subset differ from the combined reading. */
static void latin_subsets(const fold_tables *t, const uint32_t *cps, size_t len, fold_selection *selection) {
    fold_alpha_range range = t->latin_styles[0];
    size_t first_non_ascii = 0;
    while (first_non_ascii < len && cps[first_non_ascii] < 0x80u) {
        first_non_ascii++;
    }
    bool second = false;
    uint32_t first = 0;
    unsigned count = 0;
    bool mixed = false;
    for (size_t k = first_non_ascii; k < len; k++) {
        uint32_t cp = cps[k];
        if (cp < 0x80u || cp == first) {
            continue;
        }
        uint32_t entry = fold_internal_entry_for(t, cp);
        if (fold_family_of(fold_script_of(entry)) != FOLD_SCRIPT_LATIN_ALT) {
            continue;
        }
        if (fold_has_decomp(entry)) {
            fold_str_view form = fold_internal_decomp_of(t, cp);
            if (form.len == 0) {
                continue;
            }
            (void)fold_internal_decode_utf8(form.data, form.len, 0, &cp);
        }
        fold_alpha_range expansion = t->latin_styles[1];
        for (uint32_t i = 0; !second && i < expansion.count; i++) {
            const unsigned char *row = t->alpha_rules.data + (size_t)(expansion.begin + i) * 16u;
            second = fold_read_u32(row, 0) == cp;
        }
        for (uint32_t i = 0; i < range.count; i++) {
            const unsigned char *row = t->alpha_rules.data + (size_t)(range.begin + i) * 16u;
            if (fold_read_u32(row, 0) != cp) {
                continue;
            }
            uint32_t id = fold_read_u32(row, 4);
            if (!fold_conventions_has(&selection->conventions, id)) {
                continue;
            }
            if (first == 0) {
                first = cp;
            }
            mixed |= first != cp;
            unsigned j = 0;
            while (j < count && selection->latin_ids[j] != id) {
                j++;
            }
            if (j == count && count < FOLD_LATIN_CHOICES) {
                selection->latin_ids[count++] = (uint8_t)id;
            }
        }
    }
    if (!count) {
        selection->styles[FOLD_SCRIPT_LATIN_ALT][1] = (fold_convention_set){0};
    }
    if (!second) {
        selection->styles[FOLD_SCRIPT_LATIN_ALT][2] = (fold_convention_set){0};
    }
    if (mixed && count > 1) {
        selection->latin_extra = (uint8_t)((1u << count) - 2u);
    }
}

/* A pass that repeats another selected reading on every word can be skipped for the whole text. */
void fold_internal_prepare_alphabets(const fold_tables *t, const uint32_t *cps, size_t len, uint32_t mask,
                                     fold_selection *selection) {
    uint32_t cyrillic = fold_mask_of(FOLD_SCRIPT_CYRILLIC) | fold_mask_of(FOLD_SCRIPT_CYRILLIC_UK) |
                        fold_mask_of(FOLD_SCRIPT_CYRILLIC_SR) | fold_mask_of(FOLD_SCRIPT_CYRILLIC_BE);
    if ((mask & cyrillic) != 0u) {
        fold_internal_prepare_cyrillic(t, cps, len, selection);
    }
    if ((mask & (fold_mask_of(FOLD_SCRIPT_LATIN_ALT) | fold_mask_of(FOLD_SCRIPT_LATIN_VI_ALT))) != 0u &&
        fold_internal_selected(selection, FOLD_SCRIPT_LATIN_ALT, 1)) {
        latin_subsets(t, cps, len, selection);
    }
    if ((mask & fold_mask_of(FOLD_SCRIPT_ARMENIAN)) != 0u &&
        fold_internal_selected(selection, FOLD_SCRIPT_ARMENIAN, 1) && !armenian_needs_formal(t, cps, len)) {
        fold_conventions_remove(&selection->styles[FOLD_SCRIPT_ARMENIAN][3], FOLD_ID_ARMENIAN_FORMAL);
    }
    if ((mask & fold_mask_of(FOLD_SCRIPT_ARMENIAN)) != 0u &&
        fold_internal_selected(selection, FOLD_SCRIPT_ARMENIAN, 1) && !needs_surname(t, cps, len)) {
        selection->styles[FOLD_SCRIPT_ARMENIAN][4] = (fold_convention_set){0};
    }
    if ((mask & fold_mask_of(FOLD_SCRIPT_GEORGIAN)) != 0u && !needs_georgian(t, cps, len)) {
        selection->styles[FOLD_SCRIPT_GEORGIAN][1] = (fold_convention_set){0};
    }
    if ((mask & fold_mask_of(FOLD_SCRIPT_GREEK)) != 0u) {
        if (!greek_has_breathing(t, cps, len)) {
            selection->styles[FOLD_SCRIPT_GREEK][5] = (fold_convention_set){0};
        }
        if (fold_internal_selected(selection, FOLD_SCRIPT_GREEK, 1) && !greek_needs_customary(t, cps, len)) {
            selection->styles[FOLD_SCRIPT_GREEK][3] = (fold_convention_set){0};
        }
    }
}

static void greek_ancient(const fold_tables *t, const fold_unit *u, size_t n, fold_out *out) {
    size_t base = 0;
    size_t post = n;
    fold_str h = 0;
    for (size_t i = 0; i < n; i++) {
        if (fold_script_of(u[i].entry) != FOLD_SCRIPT_INHERITED) {
            base = i;
        } else if (fold_internal_rule_spelling(t, FOLD_SPELLING_GREEK_BREATHING, u[i].cp, &h)) {
            if (fold_internal_rule_has(t, FOLD_SET_GREEK_ROUGH_AFTER, u[base].cp)) {
                post = base;
            } else if (base <= 1 && fold_internal_rule_has(t, FOLD_SET_GREEK_VOWELS, u[0].cp)) {
                fold_internal_out_put_str(out, t, h, u[0].src);
            }
            break;
        }
    }
    for (size_t i = 0; i < n; i++) {
        fold_internal_emit_primary(t, &u[i], out);
        if (i == post) {
            fold_internal_out_put_str(out, t, h, u[i].src);
        }
    }
}

static void greek_emit_letters(const fold_tables *t, const fold_greek_style *st, const greek_letter *letters,
                               size_t count, bool customary, fold_out *out) {
    for (size_t i = 0; i < count; ++i) {
        const greek_letter *a = &letters[i];
        uint32_t cp = a->unit.cp;
        if (!is_basic_greek(cp)) {
            fold_internal_emit_primary(t, &a->unit, out);
            continue;
        }
        if (i + 1 < count && is_basic_greek(letters[i + 1].unit.cp)) {
            const greek_letter *b = &letters[i + 1];
            fold_greek_pair pair;
            bool separate = (b->diaeresis || a->accent) && fold_internal_rule_has(t, FOLD_SET_GREEK_VOWELS, cp) &&
                            fold_internal_rule_has(t, FOLD_SET_GREEK_VOWELS, b->unit.cp);
            if (greek_find_pair(t, st, cp, b->unit.cp, &pair) && !separate &&
                (pair.kind != FOLD_GREEK_PAIR_CUSTOMARY || (customary && i == 0))) {
                fold_str text = pair.a;
                if (i > 0 && (pair.kind == FOLD_GREEK_PAIR_INITIAL ||
                              (pair.kind == FOLD_GREEK_PAIR_EDGE && (customary || i + 2 != count)))) {
                    text = pair.b;
                }
                if (pair.kind == FOLD_GREEK_PAIR_VOICING &&
                    (i + 2 >= count ||
                     fold_internal_rule_has(t, FOLD_SET_GREEK_VOICELESS, greek_cp_at(letters, count, i + 2)))) {
                    text = pair.b;
                }
                fold_internal_out_put_str(out, t, text, a->unit.src);
                ++i;
                continue;
            }
        }
        if (cp == GREEK_GAMMA && (st->front_gamma & 0xFFu) != 0u && greek_front_vowel_at(t, letters, count, i + 1)) {
            fold_internal_out_put_str(out, t, st->front_gamma, a->unit.src);
            continue;
        }
        fold_internal_out_put_str(out, t, st->letter[cp - GREEK_FIRST], a->unit.src);
    }
}

void fold_internal_greek(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_greek_style st;
    if (style == 5) {
        greek_ancient(t, u, n, out);
        return;
    }
    fold_internal_greek_style(t, style == 2 ? 1u : 0u, &st);

    if (style == 4) {
        for (uint32_t cp = GREEK_FIRST; cp <= GREEK_LAST; cp++) {
            fold_str letter;
            if (fold_internal_rule_spelling(t, FOLD_SPELLING_GREEK_GREEKLISH, cp, &letter)) {
                st.letter[cp - GREEK_FIRST] = letter;
            }
        }
    }
    greek_letter stack_buf[GREEK_STACK_CAP];
    greek_letter *letters = stack_buf;
    size_t alloc_bytes = 0;
    if (n > GREEK_STACK_CAP) {
        if (n > SIZE_MAX / sizeof *letters) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        alloc_bytes = n * sizeof *letters;
        letters = fold_internal_alloc(ctx->alloc, alloc_bytes, alignof(greek_letter));
        if (letters == NULL) {
            out->status = FOLD_NO_MEMORY;
            return;
        }
    }

    size_t count = 0;
    for (size_t k = 0; k < n; ++k) {
        uint32_t cp = u[k].cp;
        if (fold_script_of(u[k].entry) == FOLD_SCRIPT_INHERITED) {
            if (count > 0) {
                if (cp == COMBINING_DIAERESIS) {
                    letters[count - 1].diaeresis = true;
                } else if (cp == COMBINING_ACUTE || cp == COMBINING_GRAVE || cp == COMBINING_PERISPOMENI) {
                    letters[count - 1].accent = true;
                }
            }
            continue;
        }
        letters[count] = (greek_letter){
            .unit = u[k],
            .diaeresis = false,
            .accent = false,
        };
        ++count;
    }

    greek_emit_letters(t, &st, letters, count, style == 3, out);

    if (alloc_bytes > 0) {
        fold_internal_free(ctx->alloc, letters, alloc_bytes, alignof(greek_letter));
    }
}

void fold_internal_armenian(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    bool after_vowel = false;
    bool traditional = style == 4 && n > 3 && surname(t, u[n - 3].cp, u[n - 2].cp, u[n - 1].cp) &&
                       fold_internal_rule_has(t, FOLD_SET_ARMENIAN_TRADITIONAL, u[n - 3].cp);
    bool at_start =
        style != 0 && !(n == 2 && fold_internal_rule_pair(t, FOLD_PAIRS_ARMENIAN_PLAIN_INITIAL, u[0].cp, u[1].cp));
    for (size_t k = 0; k < n; ++k) {
        if (fold_script_of(u[k].entry) == FOLD_SCRIPT_INHERITED) {
            continue;
        }
        uint32_t cp = u[k].cp;
        fold_alpha_rule rule;
        bool found = style != 0 && k + 1 < n && fold_internal_rule_has(t, FOLD_SET_ARMENIAN_PAIR_STARTS, cp) &&
                     fold_internal_find_rule(t, t->armenian_eastern, cp, u[k + 1].cp, &rule);
        if (found) {
            fold_internal_out_put_str(out, t, at_start ? rule.initial : rule.medial, u[k].src);
            ++k;
            at_start = false;
            after_vowel = true;
            continue;
        }
        fold_str formal;
        if (style == 4 && k > 0 && k + 3 == n && surname(t, cp, u[k + 1].cp, u[k + 2].cp) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_ARMENIAN_SURNAME, cp, &formal)) {
            fold_internal_out_put_str(out, t, formal, u[k].src);
            continue;
        }
        if (style == 3 &&
            (fold_internal_rule_spelling(t, FOLD_SPELLING_ARMENIAN_FORMAL, cp, &formal) ||
             (after_vowel && fold_internal_rule_spelling(t, FOLD_SPELLING_ARMENIAN_AFTER_VOWEL, cp, &formal)))) {
            fold_internal_out_put_str(out, t, formal, u[k].src);
            after_vowel = fold_internal_rule_has(t, FOLD_SET_ARMENIAN_VOWELS, cp);
            at_start = false;
            continue;
        }
        if (style == 2 || traditional) {
            found = fold_internal_find_rule(t, t->armenian_western, cp, 0, &rule);
        }
        if (!found) {
            found = fold_internal_find_rule(t, t->armenian_eastern, cp, 0, &rule);
        }
        if (found) {
            fold_internal_out_put_str(out, t, at_start ? rule.initial : rule.medial, u[k].src);
        } else {
            fold_internal_emit_primary(t, &u[k], out);
        }
        at_start = false;
        after_vowel = style == 3 && fold_internal_rule_has(t, FOLD_SET_ARMENIAN_VOWELS, cp);
    }
}

void fold_internal_georgian(const fold_tables *t, const fold_unit *u, size_t n, fold_out *out) {
    for (size_t i = 0; i < n; i++) {
        uint32_t cp = u[i].cp;
        fold_str text;
        if (i + 1 < n && fold_internal_rule_pair(t, FOLD_PAIRS_GEORGIAN_RUSSIAN, cp, u[i + 1].cp) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_GEORGIAN_RUSSIAN_PAIR, cp, &text)) {
            fold_internal_out_put_str(out, t, text, u[i].src);
            i++;
        } else if (fold_internal_rule_spelling(t, FOLD_SPELLING_GEORGIAN_RUSSIAN, cp, &text)) {
            fold_internal_out_put_str(out, t, text, u[i].src);
        } else {
            fold_internal_emit_primary(t, &u[i], out);
        }
    }
}

/* Conventions that share a style agree on a letter, so every selected one that spells it is credited. */
static bool find_latin_spelling(const fold_ctx *ctx, fold_alpha_range table, uint32_t cp, int style, fold_str *out,
                                fold_convention_set *used) {
    bool found = false;
    for (uint32_t i = 0; i < table.count; ++i) {
        const unsigned char *rule = ctx->tables->alpha_rules.data + (size_t)(table.begin + i) * 16u;
        uint32_t convention = fold_read_u32(rule, 4);
        if (fold_read_u32(rule, 0) == cp && fold_conventions_has(&ctx->selection->conventions, convention)) {
            if (style >= FOLD_LATIN_SUBSETS) {
                unsigned subset = (unsigned)style - (FOLD_LATIN_SUBSETS - 1u);
                unsigned j = 0;
                while (subset != 0 && ((subset & 1u) == 0u || ctx->selection->latin_ids[j] != convention)) {
                    subset >>= 1;
                    j++;
                }
                if (subset == 0) {
                    continue;
                }
            }
            *out = fold_read_u32(rule, 12);
            fold_conventions_add(used, convention);
            found = true;
        }
    }
    return found;
}

static uint32_t latin_lower(uint32_t cp) {
    return cp >= 'A' && cp <= 'Z' ? cp + 32u : cp;
}

/* The tone follows the whole final, including a following offglide, n, ng or r. An onset before a vowel stays
 * with the next syllable. Pinyin has no unmarked syllable boundary before an independent a, e or o. */
static size_t pinyin_end(const fold_tables *t, const fold_unit *u, size_t n, size_t i) {
    if (i + 1 == n) {
        return i;
    }
    uint32_t next = latin_lower(u[i + 1].cp);
    if (fold_internal_rule_has(t, FOLD_SET_LATIN_PINYIN_TAIL, next)) {
        return i + 1;
    }
    if (!fold_internal_rule_has(t, FOLD_SET_LATIN_PINYIN_N, next)) {
        return i;
    }
    if (i + 2 == n) {
        return i + 1;
    }
    uint32_t after = latin_lower(u[i + 2].cp);
    if (fold_internal_rule_has(t, FOLD_SET_LATIN_PINYIN_VOWELS, after)) {
        return i;
    }
    return i + 1 +
           (fold_internal_rule_has(t, FOLD_SET_LATIN_PINYIN_G, after) &&
            (i + 3 == n || !fold_internal_rule_has(t, FOLD_SET_LATIN_PINYIN_VOWELS, latin_lower(u[i + 3].cp))));
}

static void keyboard(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    static const fold_rule_spelling shapes[] = {FOLD_SPELLING_LATIN_TELEX, FOLD_SPELLING_LATIN_PINYIN,
                                                FOLD_SPELLING_LATIN_ESPERANTO_X, FOLD_SPELLING_LATIN_ESPERANTO_H};
    const fold_tables *t = ctx->tables;
    fold_internal_conventions_join(&out->conventions, &ctx->selection->styles[FOLD_SCRIPT_LATIN_ALT][style]);
    uint32_t tone = 0;
    uint32_t marked = 0; /* The key of a tone comes from the vowel that has its mark. */
    size_t end = n;
    for (size_t i = 0; i < n; i++) {
        uint32_t cp = u[i].cp;
        fold_str text;
        bool double_horn =
            style == 3 && i + 1 < n && fold_internal_rule_pair(t, FOLD_PAIRS_LATIN_TELEX_HORNS, cp, u[i + 1].cp);
        if (!double_horn && fold_internal_rule_spelling(t, shapes[style - 3], cp, &text)) {
            fold_internal_out_put_str(out, t, text, u[i].src);
        } else {
            fold_internal_emit_primary(t, &u[i], out);
        }
        uint32_t mark = 0;
        if (style == 3 || style == 4) {
            mark = fold_internal_rule_letter(
                t, style == 3 ? FOLD_LETTERS_LATIN_TELEX_TONE : FOLD_LETTERS_LATIN_PINYIN_TONE, cp);
        }
        if (mark) {
            tone = mark;
            marked = u[i].src;
            end = style == 3 ? n - 1 : pinyin_end(t, u, n, i);
        }
        if (i == end) {
            fold_internal_out_put_cp(out, tone, marked);
        }
    }
}

void fold_internal_latin_alt(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    if (style >= 3 && style < FOLD_LATIN_SUBSETS) {
        keyboard(ctx, u, n, style, out);
        return;
    }
    fold_alpha_range table = t->latin_styles[style == 2 ? 1 : 0];
    uint32_t vietnamese_letters = fold_mask_of(FOLD_SCRIPT_LATIN_VI) | fold_mask_of(FOLD_SCRIPT_LATIN_VI_ALT);
    bool vietnamese = (ctx->mask & vietnamese_letters) != 0u;
    for (size_t k = 0; k < n; ++k) {
        bool suppress_dj = vietnamese && (u[k].cp == LATIN_SMALL_D_STROKE || u[k].cp == LATIN_CAPITAL_D_STROKE);
        fold_str spelling = 0;
        if (!suppress_dj && find_latin_spelling(ctx, table, u[k].cp, style, &spelling, &out->conventions)) {
            fold_internal_out_put_str(out, t, spelling, u[k].src);
        } else {
            fold_internal_emit_primary(t, &u[k], out);
        }
    }
}
