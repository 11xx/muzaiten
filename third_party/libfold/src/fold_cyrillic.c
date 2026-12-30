#define FOLD_DEFINE_CYRILLIC_LANGUAGES
#include "fold_internal.h"

enum {
    CYRILLIC_HARD_SIGN = 0x044A,
};

bool fold_internal_cyrillic_join(const fold_tables *t, const uint32_t *cps, size_t len, size_t i) {
    return i + 1 < len && fold_internal_rule_has(t, FOLD_SET_CYRILLIC_APOSTROPHES, cps[i]) &&
           fold_family_of(fold_script_of(fold_internal_entry_for(t, cps[i + 1]))) == FOLD_SCRIPT_CYRILLIC;
}

typedef struct cyrillic_word {
    char key[128];
    size_t len;
    uint32_t first;
    uint32_t prev;
    uint32_t last;
    uint32_t mask;
    uint32_t clue;
    bool apostrophe;
    bool uzbek;
    bool bulgarian;
    bool belarusian;
    uint64_t letters;
    bool central;
    bool regional_map;
    bool map_glide;
    bool zgh;
    bool serbian_override;
} cyrillic_word;

static uint32_t cyrillic_code(const fold_tables *t, fold_str code) {
    fold_str_view tag = fold_pool_view(t, code);
    if (tag.len < 2 || tag.len > 3) {
        return 0;
    }
    for (size_t i = 0; i < sizeof languages / sizeof languages[0]; i++) {
        if (languages[i].code[tag.len] == 0 && memcmp(tag.data, languages[i].code, tag.len) == 0) {
            return languages[i].id;
        }
    }
    return 0;
}

/* The basic Cyrillic letters and their extensions fit in a single mask starting at small a. */
static uint64_t letter_bit(uint32_t cp) {
    return cp >= 0x0430u && cp < 0x0470u ? UINT64_C(1) << (cp - 0x0430u) : 0;
}

static uint64_t rule_keys(const fold_tables *t, uint32_t set) {
    if (t == fold_tables_default()) {
        return cyrillic_masks[set];
    }
    size_t key = (size_t)set * 8u;
    uint32_t first = fold_read_u32(t->rule_directory.data, key);
    uint32_t count = fold_read_u32(t->rule_directory.data, key + 4u);
    uint64_t bits = 0;
    for (uint32_t i = 0; i < count; i++) {
        bits |= letter_bit(fold_read_u32(t->rules.data, (size_t)(first + i) * 8u));
    }
    return bits;
}

static void cyrillic_record(const fold_tables *t, cyrillic_word *w, uint32_t cp, fold_script script, uint64_t starts,
                            uint64_t glides) {
    if (script == FOLD_SCRIPT_INHERITED) {
        return;
    }
    if (fold_family_of(script) != FOLD_SCRIPT_CYRILLIC) {
        w->apostrophe = true;
        return;
    }
    if (w->first == 0) {
        w->first = cp;
    }
    w->mask |= fold_mask_of(script);
    fold_str tag;
    if (script == FOLD_SCRIPT_CYRILLIC_SR && fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_SR, cp, &tag)) {
        w->serbian_override = true;
    }
    if (cp > 0x044Fu && fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_CLUES, cp, &tag)) {
        uint32_t id = cyrillic_code(t, tag);
        w->regional_map |= fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_RU_MAP, cp, &tag);
        w->central |= fold_internal_rule_has(t, FOLD_SET_CYRILLIC_CENTRAL_LETTERS, cp);
        if (!w->clue || w->clue == FOLD_ID_CYRILLIC_KAZAKH || id == FOLD_ID_CYRILLIC_TAJIK ||
            id == FOLD_ID_CYRILLIC_VOLGA_LATIN || id == FOLD_ID_CYRILLIC_OSSETIAN || id == FOLD_ID_CYRILLIC_CHECHEN) {
            w->clue = id;
        }
    }
    if (cp > 0x044Fu && fold_internal_rule_has(t, FOLD_SET_CYRILLIC_UZ_CLUES, cp)) {
        w->uzbek = true;
    }
    if (script == FOLD_SCRIPT_CYRILLIC_BE && w->last != 0 &&
        !fold_internal_rule_has(t, FOLD_SET_CYRILLIC_BE_VOWELS, w->last)) {
        w->uzbek = true;
    }
    uint64_t bit = letter_bit(cp);
    w->letters |= bit;
    if ((bit & glides) != 0 && (!w->last || fold_internal_rule_has(t, FOLD_SET_CYRILLIC_RU_YE_AFTER, w->last))) {
        w->map_glide = true;
    }
    if (w->last == CYRILLIC_HARD_SIGN && !fold_internal_rule_has(t, FOLD_SET_CYRILLIC_IOTATED, cp)) {
        w->bulgarian = true;
    }
    if ((starts & letter_bit(w->last)) != 0) {
        w->belarusian |= fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_BE_CLUES, w->last, cp);
        w->bulgarian |= fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_BG_CLUES, w->last, cp);
        w->zgh |= fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_UK_ZGH, w->last, cp);
    }
    w->prev = w->last;
    w->last = cp;
    if (cp < 0x800u && cp >= 0x80u && w->len <= sizeof w->key - 2) {
        w->key[w->len++] = (char)(0xC0u | (cp >> 6));
        w->key[w->len++] = (char)(0x80u | (cp & 0x3Fu));
    } else if (w->len <= sizeof w->key - 4) {
        w->len += fold_internal_encode_utf8(cp, w->key + w->len);
    } else {
        w->len = sizeof w->key;
    }
}

static bool has_ending(const fold_tables *t, const cyrillic_word *w, fold_rule_sequence list) {
    if (w->len >= sizeof w->key) {
        return false;
    }
    if (t == fold_tables_default() && !(cyrillic_masks[list] & (UINT64_C(1) << ((w->prev * 7u + w->last) % 64u)))) {
        return false;
    }
    uint32_t count = fold_internal_rule_count(t, list);
    for (uint32_t j = 0; j < count; j++) {
        fold_str_view end = fold_internal_rule_sequence(t, list, j);
        if (end.len < w->len && memcmp(w->key + w->len - end.len, end.data, end.len) == 0) {
            return true;
        }
    }
    return false;
}

static uint32_t cyrillic_ending(const fold_tables *t, const cyrillic_word *w) {
    static const struct {
        fold_rule_sequence endings;
        uint32_t id;
    } patterns[] = {
        {FOLD_SEQUENCE_CYRILLIC_UK_ENDINGS, FOLD_ID_CYRILLIC_UKRAINIAN},
        {FOLD_SEQUENCE_CYRILLIC_BE_ENDINGS, FOLD_ID_CYRILLIC_BELARUSIAN},
        {FOLD_SEQUENCE_CYRILLIC_BG_ENDINGS, FOLD_ID_CYRILLIC_BULGARIAN},
        {FOLD_SEQUENCE_CYRILLIC_KK_ENDINGS, FOLD_ID_CYRILLIC_KAZAKH},
        {FOLD_SEQUENCE_CYRILLIC_UZ_ENDINGS, FOLD_ID_CYRILLIC_UZBEK},
        {FOLD_SEQUENCE_CYRILLIC_MK_ENDINGS, FOLD_ID_CYRILLIC_MACEDONIAN},
        {FOLD_SEQUENCE_CYRILLIC_RU_ENDINGS, FOLD_ID_CYRILLIC_RUSSIAN},
        {FOLD_SEQUENCE_CYRILLIC_SR_ENDINGS, FOLD_ID_CYRILLIC_SERBIAN},
    };
    for (size_t i = 0; i < sizeof patterns / sizeof patterns[0]; i++) {
        if (has_ending(t, w, patterns[i].endings)) {
            return patterns[i].id;
        }
    }
    return 0;
}

static uint32_t cyrillic_hint(const fold_tables *t, const cyrillic_word *w, bool *national_only) {
    fold_word match;
    if (w->len < sizeof w->key && fold_internal_find_word(t, &t->cyrillic_words, w->key, w->len, &match)) {
        *national_only = match.value == 0;
        return cyrillic_code(t, *national_only ? match.alternate : match.value);
    }
    if ((w->mask & fold_mask_of(FOLD_SCRIPT_CYRILLIC_BE)) != 0u) {
        bool initial = w->len > 2 && fold_script_of(fold_internal_entry_for(t, w->first)) == FOLD_SCRIPT_CYRILLIC_BE;
        return (initial || w->uzbek) ? FOLD_ID_CYRILLIC_UZBEK : FOLD_ID_CYRILLIC_BELARUSIAN;
    }
    if (w->clue != 0 && !(w->clue == FOLD_ID_CYRILLIC_KAZAKH && w->uzbek)) {
        return w->clue;
    }
    bool dotted_i = (w->mask & fold_mask_of(FOLD_SCRIPT_CYRILLIC_UK)) != 0u;
    if (w->clue == FOLD_ID_CYRILLIC_KAZAKH && (w->letters & rule_keys(t, FOLD_SET_CYRILLIC_KK_CONTRAST)) != 0) {
        return w->clue;
    }
    uint32_t ending =
        w->len < sizeof w->key && fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_ENDING_CANDIDATES, w->prev, w->last)
            ? cyrillic_ending(t, w)
            : 0;
    if (w->clue == FOLD_ID_CYRILLIC_KAZAKH && ending != FOLD_ID_CYRILLIC_UZBEK) {
        return (w->letters & rule_keys(t, FOLD_SET_CYRILLIC_UZ_CONTRAST)) != 0 ? FOLD_ID_CYRILLIC_UZBEK : 0;
    }
    if (ending == FOLD_ID_CYRILLIC_KAZAKH) {
        return ending;
    }
    if (w->belarusian || (dotted_i && (w->letters & rule_keys(t, FOLD_SET_CYRILLIC_BE_CONTRAST)) != 0)) {
        return FOLD_ID_CYRILLIC_BELARUSIAN;
    }
    if (ending != 0) {
        *national_only = ending == FOLD_ID_CYRILLIC_UKRAINIAN && !dotted_i;
        return ending;
    }
    if ((dotted_i && (w->letters & rule_keys(t, FOLD_SET_CYRILLIC_UK_CONTRAST)) != 0) || w->apostrophe || w->zgh) {
        return FOLD_ID_CYRILLIC_UKRAINIAN;
    }
    if (w->bulgarian) {
        return FOLD_ID_CYRILLIC_BULGARIAN;
    }
    return 0;
}

static size_t read_word(const fold_tables *t, const uint32_t *cps, size_t len, size_t i, cyrillic_word *word,
                        uint64_t starts, uint64_t glides) {
    do {
        uint32_t cp = cps[i];
        uint32_t entry = fold_internal_entry_for(t, cp);
        fold_script script = fold_script_of(entry);
        if (fold_family_of(script) != FOLD_SCRIPT_CYRILLIC && script != FOLD_SCRIPT_INHERITED &&
            !fold_internal_cyrillic_join(t, cps, len, i)) {
            break;
        }
        if (cp >= 0x0410u && cp <= 0x042Fu) {
            cp += 0x20u;
        } else if (fold_has_decomp(entry)) {
            fold_str_view decomp = fold_internal_decomp_of(t, cp);
            if (decomp.len > 0) {
                (void)fold_internal_decode_utf8(decomp.data, decomp.len, 0, &cp);
            }
        }
        cyrillic_record(t, word, cp, script, starts, glides);
        i++;
    } while (i < len);
    return i;
}

static uint32_t selected_language(const fold_convention_set *national, bool *automatic) {
    uint32_t selected = 0;
    for (size_t i = 0; i < sizeof languages / sizeof languages[0]; i++) {
        uint32_t id = languages[i].id;
        if (fold_conventions_has(national, id)) {
            if (selected != 0 && selected != id) {
                *automatic = true;
                return 0;
            }
            selected = id;
        }
    }
    return selected;
}

typedef struct map_evidence {
    uint64_t letters;
    bool glide;
    bool bulgarian;
    bool ukrainian;
    bool belarusian;
    bool central;
    bool apostrophe;
} map_evidence;

static bool kyrgyz_word(const fold_tables *t, const cyrillic_word *word) {
    if (word->len >= sizeof word->key || !fold_internal_rule_has(t, FOLD_SET_CYRILLIC_KY_INITIALS, word->first)) {
        return false;
    }
    uint32_t count = fold_internal_rule_count(t, FOLD_SEQUENCE_CYRILLIC_KY_WORDS);
    for (uint32_t i = 0; i < count; i++) {
        fold_str_view key = fold_internal_rule_sequence(t, FOLD_SEQUENCE_CYRILLIC_KY_WORDS, i);
        if (key.len == word->len && !memcmp(key.data, word->key, key.len)) {
            return true;
        }
    }
    return false;
}

static void note_maps(const fold_tables *t, const cyrillic_word *word, uint32_t hint, map_evidence *evidence) {
    evidence->central |= word->central || hint == FOLD_ID_CYRILLIC_KAZAKH || (!hint && kyrgyz_word(t, word));
    evidence->bulgarian |=
        hint == FOLD_ID_CYRILLIC_BULGARIAN && word->bulgarian && (word->letters & letter_bit(CYRILLIC_HARD_SIGN));
    evidence->letters |= word->letters;
    evidence->glide |= word->map_glide || word->regional_map;
    evidence->apostrophe |= word->apostrophe;
    if (!hint && word->len >= 6) {
        if ((word->letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_UK_MAP)) &&
            fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_UK_LOCAL, word->prev, word->last)) {
            evidence->ukrainian |= has_ending(t, word, FOLD_SEQUENCE_CYRILLIC_UK_LOCAL);
        }
        if (fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_BE_LOCAL, word->prev, word->last)) {
            evidence->belarusian |= has_ending(t, word, FOLD_SEQUENCE_CYRILLIC_BE_LOCAL);
        }
    }
    evidence->ukrainian |= hint == FOLD_ID_CYRILLIC_UKRAINIAN;
    evidence->belarusian |= hint == FOLD_ID_CYRILLIC_BELARUSIAN;
}

static void select_maps(const fold_tables *t, fold_selection *selection, const map_evidence *evidence, bool conflict) {
    bool neutral = !selection->cyrillic_companion;
    fold_convention_set *maps = selection->styles[FOLD_SCRIPT_CYRILLIC];
    if (!evidence->glide && !(evidence->letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_RU_MAP))) {
        maps[4] = (fold_convention_set){0};
    }
    if (conflict || (!evidence->apostrophe && !(evidence->letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_UK_MAP))) ||
        (!evidence->ukrainian && !(neutral && (evidence->letters & rule_keys(t, FOLD_SET_CYRILLIC_UK_POSSIBLE))))) {
        maps[5] = (fold_convention_set){0};
    }
    if (conflict || (!evidence->apostrophe && !(evidence->letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_BE_COMMON))) ||
        (!evidence->belarusian && !(neutral && (evidence->letters & rule_keys(t, FOLD_SET_CYRILLIC_BE_POSSIBLE))))) {
        maps[6] = (fold_convention_set){0};
    }
    if (!evidence->bulgarian) {
        fold_conventions_remove(&maps[7], FOLD_ID_CYRILLIC_BULGARIAN_LEGACY);
    }
    if (evidence->bulgarian || !evidence->central ||
        !(evidence->letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_CENTRAL))) {
        fold_conventions_remove(&maps[7], FOLD_ID_CYRILLIC_CENTRAL_ASIAN);
    }
}

/* One selected language wins, otherwise words, letters and spelling patterns supply clues in that order.
 * A national_only clue preserves the common spelling. A covered word already has the national form there,
 * unless a serbian_override letter requires a different Latin spelling in the national reading. */
void fold_internal_prepare_cyrillic(const fold_tables *t, const uint32_t *cps, size_t len, fold_selection *selection) {
    fold_convention_set *national = &selection->styles[FOLD_SCRIPT_CYRILLIC][3];
    bool automatic = false;
    uint32_t selected = selected_language(national, &automatic);
    if (selected != 0) {
        selection->cyrillic_hint = selected;
        return;
    }
    uint64_t starts = rule_keys(t, FOLD_SET_CYRILLIC_PAIR_STARTS);
    uint64_t glides = rule_keys(t, FOLD_SET_CYRILLIC_MAP_GLIDES);
    map_evidence evidence = {0};
    bool any = false;
    bool conflict = false;
    bool russian_spelling = false;
    bool dotted_i = false;
    bool companion = false;
    size_t words = 0;
    for (size_t i = 0; i < len;) {
        if (fold_family_of(fold_script_of(fold_internal_entry_for(t, cps[i]))) != FOLD_SCRIPT_CYRILLIC) {
            i++;
            continue;
        }
        cyrillic_word word = {0};
        i = read_word(t, cps, len, i, &word, starts, glides);
        bool national_only = false;
        uint32_t hint = cyrillic_hint(t, &word, &national_only);
        note_maps(t, &word, hint, &evidence);
        if (words++ == 0) {
            selection->cyrillic_hint = hint;
            selection->cyrillic_national_only = national_only;
        } else if (selection->cyrillic_hint != hint || selection->cyrillic_national_only != national_only) {
            selection->cyrillic_mixed = true;
        }
        if (hint == 0) {
            companion = true;
            dotted_i |= (word.mask & fold_mask_of(FOLD_SCRIPT_CYRILLIC_UK)) != 0u;
            russian_spelling |= fold_internal_rule_has(t, FOLD_SET_CYRILLIC_RU_INITIALS, word.first) ||
                                fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_RU_ENDING, word.prev, word.last);
        } else if (selection->cyrillic_companion == 0) {
            selection->cyrillic_companion = hint;
        } else if (selection->cyrillic_companion != hint) {
            conflict = true;
        }
        bool covered = !national_only && fold_internal_selected(selection, FOLD_SCRIPT_CYRILLIC, 1) &&
                       ((hint == FOLD_ID_CYRILLIC_UKRAINIAN && !word.apostrophe && !word.zgh) ||
                        (hint == FOLD_ID_CYRILLIC_SERBIAN && !word.serbian_override));
        if (hint == FOLD_ID_CYRILLIC_BELARUSIAN && !word.apostrophe &&
            (word.letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_BE)) == 0) {
            continue;
        }
        if (hint == FOLD_ID_CYRILLIC_KAZAKH && (word.letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_KK)) == 0) {
            continue;
        }
        any |= !covered && hint != 0 && fold_conventions_has(national, hint);
    }
    if (selection->cyrillic_companion == 0 && words > 1 && dotted_i) {
        selection->cyrillic_companion = FOLD_ID_CYRILLIC_UKRAINIAN;
    } else if (conflict || (selection->cyrillic_companion == 0 && russian_spelling)) {
        selection->cyrillic_companion = FOLD_ID_CYRILLIC_RUSSIAN;
    }
    any |= companion && selection->cyrillic_companion != 0 &&
           fold_conventions_has(national, selection->cyrillic_companion);
    if (automatic) {
        select_maps(t, selection, &evidence, conflict);
    }
    if (!any) {
        *national = (fold_convention_set){0};
    }
}

static uint32_t cyrillic_language(const fold_ctx *ctx, const fold_unit *u, size_t n, int style) {
    if (!ctx->selection->cyrillic_mixed) {
        return style == 1 && ctx->selection->cyrillic_national_only ? 0 : ctx->selection->cyrillic_hint;
    }
    if (style == 3 && ctx->selection->cyrillic_companion != 0 &&
        ctx->selection->cyrillic_companion != FOLD_ID_CYRILLIC_RUSSIAN) {
        return ctx->selection->cyrillic_companion;
    }
    uint64_t starts = rule_keys(ctx->tables, FOLD_SET_CYRILLIC_PAIR_STARTS);
    cyrillic_word word = {0};
    for (size_t i = 0; i < n; i++) {
        cyrillic_record(ctx->tables, &word, u[i].cp, fold_script_of(u[i].entry), starts, 0);
    }
    bool national_only = false;
    uint32_t hint = cyrillic_hint(ctx->tables, &word, &national_only);
    return style == 1 && national_only ? 0 : hint;
}

static bool national_spelling(const fold_tables *t, uint32_t id, uint32_t prev, uint32_t cp, uint32_t next, bool final,
                              fold_str *text) {
    fold_rule_spelling spellings;
    switch (id) {
    case FOLD_ID_CYRILLIC_UKRAINIAN:
        return fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_UK_ZGH, prev, cp) &&
               fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_UK_ZGH, cp, text);
    case FOLD_ID_CYRILLIC_BELARUSIAN:
        if (fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_BE_INITIAL, cp, text) &&
            (prev == 0 || fold_internal_rule_has(t, FOLD_SET_CYRILLIC_BE_GLIDES, prev))) {
            return true;
        }
        spellings = FOLD_SPELLING_CYRILLIC_BE;
        break;
    case FOLD_ID_CYRILLIC_BULGARIAN:
        spellings = next == 0 && fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_BG_IA, prev, cp)
                        ? FOLD_SPELLING_CYRILLIC_BG_FINAL
                        : FOLD_SPELLING_CYRILLIC_BG;
        break;
    case FOLD_ID_CYRILLIC_MACEDONIAN:
        spellings = FOLD_SPELLING_CYRILLIC_MK;
        break;
    case FOLD_ID_CYRILLIC_SERBIAN:
        spellings = FOLD_SPELLING_CYRILLIC_SR;
        break;
    case FOLD_ID_CYRILLIC_MONGOLIAN:
        spellings = FOLD_SPELLING_CYRILLIC_MN;
        break;
    case FOLD_ID_CYRILLIC_VOLGA_LATIN:
        spellings = FOLD_SPELLING_CYRILLIC_VOLGA;
        break;
    case FOLD_ID_CYRILLIC_CHECHEN:
        spellings = FOLD_SPELLING_CYRILLIC_CE;
        break;
    case FOLD_ID_CYRILLIC_OSSETIAN:
    case FOLD_ID_CYRILLIC_TAJIK:
    case FOLD_ID_CYRILLIC_KAZAKH:
        spellings = FOLD_SPELLING_CYRILLIC_KK;
        break;
    case FOLD_ID_CYRILLIC_UZBEK:
        if (fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_UZ_INITIAL, cp, text) &&
            (prev == 0 || fold_internal_rule_has(t, FOLD_SET_CYRILLIC_UZ_YE_AFTER, prev))) {
            return true;
        }
        spellings = FOLD_SPELLING_CYRILLIC_UZ;
        break;
    case FOLD_ID_CYRILLIC_RUSSIAN:
        if (final && fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_RU_ENDING, cp, next)) {
            *text = 0;
            return true;
        }
        if (next == 0 && fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_RU_ENDING, prev, cp)) {
            return fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_RU_FINAL, cp, text);
        }
        if ((prev == 0 || fold_internal_rule_has(t, FOLD_SET_CYRILLIC_RU_YE_AFTER, prev)) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_RU_INITIAL, cp, text)) {
            return true;
        }
        spellings = FOLD_SPELLING_CYRILLIC_RU;
        break;
    default:
        return false;
    }
    return fold_internal_rule_spelling(t, spellings, cp, text);
}

static bool regional_pair(const fold_tables *t, uint32_t id, uint32_t cp, uint32_t next, fold_str *text) {
    if (id == FOLD_ID_CYRILLIC_OSSETIAN) {
        return fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_OS_PAIR, cp, next) &&
               fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_OS_PAIR, cp, text);
    }
    return (fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_CE_PAIR, cp, next) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_CE_PAIR, cp, text)) ||
           (fold_internal_rule_pair(t, FOLD_PAIRS_CYRILLIC_CE_STICK, cp, next) &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_CE_STICK, cp, text));
}

static void cyrillic_national(const fold_ctx *ctx, const fold_unit *u, size_t n, uint32_t id, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_alpha_range table = {0};
    if (id == 0) {
        id = ctx->selection->cyrillic_companion;
    }
    if (!fold_conventions_has(&ctx->selection->styles[FOLD_SCRIPT_CYRILLIC][3], id)) {
        id = 0;
    }
    if (id != 0) {
        fold_conventions_add(&out->conventions, id);
    }
    if (id == FOLD_ID_CYRILLIC_UKRAINIAN || id == FOLD_ID_CYRILLIC_MACEDONIAN || id == FOLD_ID_CYRILLIC_SERBIAN) {
        fold_cyrillic_style common;
        fold_internal_cyrillic_style(t, 0, &common);
        table = id == FOLD_ID_CYRILLIC_UKRAINIAN ? common.uk : common.sr;
    }
    uint32_t prev = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t cp = u[i].cp;
        if (fold_script_of(u[i].entry) == FOLD_SCRIPT_INHERITED) {
            fold_internal_emit_primary(t, &u[i], out);
            continue;
        }
        if ((id == FOLD_ID_CYRILLIC_UKRAINIAN || id == FOLD_ID_CYRILLIC_BELARUSIAN) &&
            fold_family_of(fold_script_of(u[i].entry)) != FOLD_SCRIPT_CYRILLIC &&
            fold_internal_rule_has(t, FOLD_SET_CYRILLIC_APOSTROPHES, cp)) {
            prev = cp;
            continue;
        }
        size_t j = i + 1;
        while (j < n && fold_script_of(u[j].entry) == FOLD_SCRIPT_INHERITED) {
            j++;
        }
        uint32_t next = j < n ? u[j].cp : 0;
        fold_str text;
        if ((id == FOLD_ID_CYRILLIC_CHECHEN || id == FOLD_ID_CYRILLIC_OSSETIAN) &&
            regional_pair(t, id, cp, next, &text)) {
            fold_internal_out_put_str(out, t, text, u[i].src);
            i = j;
            prev = next;
            continue;
        }
        if (national_spelling(t, id, prev, cp, next, j + 1 == n, &text) ||
            (table.count != 0 && fold_internal_cyrillic_letter(t, table, cp, prev == 0, &text))) {
            fold_internal_out_put_str(out, t, text, u[i].src);
        } else {
            fold_internal_emit_primary(t, &u[i], out);
        }
        prev = cp;
    }
}

/* The older Bulgarian and the Central Asian map share a style. When both are selected, the letters that only one of
 * them spells choose the map of a word, and a hard sign that is a vowel comes first. Credits the maps in use. */
static fold_rule_spelling shared_map(const fold_ctx *ctx, const fold_unit *u, size_t n, fold_out *out) {
    const fold_tables *t = ctx->tables;
    const fold_convention_set *selected = &ctx->selection->styles[FOLD_SCRIPT_CYRILLIC][7];
    bool legacy = fold_conventions_has(selected, FOLD_ID_CYRILLIC_BULGARIAN_LEGACY);
    bool central = fold_conventions_has(selected, FOLD_ID_CYRILLIC_CENTRAL_ASIAN);
    if (legacy && central) {
        cyrillic_word word = {0};
        for (size_t i = 0; i < n; i++) {
            cyrillic_record(t, &word, u[i].cp, fold_script_of(u[i].entry), 0, 0);
        }
        uint64_t old = word.letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_BG_LEGACY);
        uint64_t asian = word.letters & rule_keys(t, FOLD_SPELLING_CYRILLIC_CENTRAL);
        bool only_old = (old & ~asian) != 0 && !word.central;
        bool only_asian = (asian & ~old) != 0;
        legacy = only_old ? word.bulgarian || !only_asian : (old & asian) != 0 && !only_asian && !word.central;
        central = asian != 0 && !(only_old && legacy);
    }
    if (legacy) {
        fold_conventions_add(&out->conventions, FOLD_ID_CYRILLIC_BULGARIAN_LEGACY);
    }
    if (central) {
        fold_conventions_add(&out->conventions, FOLD_ID_CYRILLIC_CENTRAL_ASIAN);
    }
    return central ? FOLD_SPELLING_CYRILLIC_CENTRAL : FOLD_SPELLING_CYRILLIC_BG_LEGACY;
}

static void cyrillic_map(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    static const fold_rule_spelling maps[] = {FOLD_SPELLING_CYRILLIC_RU_MAP, FOLD_SPELLING_CYRILLIC_UK_MAP,
                                              FOLD_SPELLING_CYRILLIC_BE_COMMON};
    fold_rule_spelling spelling = style == 7 ? shared_map(ctx, u, n, out) : maps[style - 4];
    uint32_t prev = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t cp = u[i].cp;
        fold_script script = fold_script_of(u[i].entry);
        if (script == FOLD_SCRIPT_INHERITED) {
            fold_internal_emit_primary(t, &u[i], out);
            continue;
        }
        if (fold_family_of(script) != FOLD_SCRIPT_CYRILLIC &&
            fold_internal_rule_has(t, FOLD_SET_CYRILLIC_APOSTROPHES, cp)) {
            continue;
        }
        fold_str text;
        if ((style == 4 && fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_RU_MAP_INITIAL, cp, &text) &&
             (prev == 0 || fold_internal_rule_has(t, FOLD_SET_CYRILLIC_RU_YE_AFTER, prev))) ||
            fold_internal_rule_spelling(t, spelling, cp, &text)) {
            fold_internal_out_put_str(out, t, text, u[i].src);
        } else {
            fold_internal_emit_primary(t, &u[i], out);
        }
        prev = cp;
    }
}

void fold_internal_cyrillic(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    if (style >= 4) {
        cyrillic_map(ctx, u, n, style, out);
        return;
    }
    uint32_t id = style == 2 ? 0 : cyrillic_language(ctx, u, n, style);
    if (style == 3) {
        cyrillic_national(ctx, u, n, id, out);
        return;
    }
    fold_cyrillic_style st;
    fold_internal_cyrillic_style(t, (uint32_t)(style - 1), &st);
    fold_alpha_range language = {0};
    bool be_common = false;
    if (style == 1 && id == 0 &&
        (ctx->mask & (fold_mask_of(FOLD_SCRIPT_CYRILLIC_SR) | fold_mask_of(FOLD_SCRIPT_CYRILLIC_UK))) != 0u) {
        for (size_t i = 0; i < n; i++) {
            if (fold_script_of(u[i].entry) == FOLD_SCRIPT_CYRILLIC_UK) {
                id = FOLD_ID_CYRILLIC_UKRAINIAN;
                break;
            }
            if (fold_script_of(u[i].entry) == FOLD_SCRIPT_CYRILLIC_SR &&
                fold_internal_rule_has(t, FOLD_SET_CYRILLIC_SHARED_SOUTH, u[i].cp)) {
                id = FOLD_ID_CYRILLIC_SERBIAN;
                break;
            }
        }
    }
    if (id == FOLD_ID_CYRILLIC_UKRAINIAN) {
        language = st.uk;
    } else if (id == FOLD_ID_CYRILLIC_BELARUSIAN) {
        be_common = (ctx->mask & fold_mask_of(FOLD_SCRIPT_CYRILLIC_BE)) == 0;
        language = st.be;
    } else if (id == FOLD_ID_CYRILLIC_SERBIAN || id == FOLD_ID_CYRILLIC_MACEDONIAN) {
        language = st.sr;
    }

    bool at_start = true;
    for (size_t k = 0; k < n; ++k) {
        if (fold_script_of(u[k].entry) == FOLD_SCRIPT_INHERITED) {
            fold_internal_emit_primary(t, &u[k], out);
            continue;
        }
        if (style >= 1 && u[k].cp == CYRILLIC_HARD_SIGN &&
            ctx->selection->cyrillic_companion != FOLD_ID_CYRILLIC_OSSETIAN &&
            ctx->selection->cyrillic_companion != FOLD_ID_CYRILLIC_CHECHEN) {
            size_t next = k + 1;
            while (next < n && fold_script_of(u[next].entry) == FOLD_SCRIPT_INHERITED) {
                ++next;
            }
            if (next < n && !fold_internal_rule_has(t, FOLD_SET_CYRILLIC_IOTATED, u[next].cp)) {
                fold_internal_out_put_cp(out, 'a', u[k].src);
                at_start = false;
                continue;
            }
        }
        fold_str text;
        if ((be_common && fold_internal_rule_spelling(t, FOLD_SPELLING_CYRILLIC_BE_COMMON, u[k].cp, &text)) ||
            (language.count != 0 && fold_internal_cyrillic_letter(t, language, u[k].cp, at_start, &text)) ||
            fold_internal_cyrillic_letter(t, st.map, u[k].cp, at_start, &text)) {
            fold_internal_out_put_str(out, t, text, u[k].src);
        } else {
            fold_internal_emit_primary(t, &u[k], out);
        }
        at_start = false;
    }
}
