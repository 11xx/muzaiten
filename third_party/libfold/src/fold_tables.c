#include "fold_internal.h"

#include <stddef.h>

typedef struct letter_index {
    uint32_t first;
    uint32_t count;
    uint32_t start;
} letter_index;

typedef struct word_index {
    uint32_t first;
    uint32_t last;
    uint32_t shift;
    const uint32_t *rows;
} word_index;

#ifdef FOLD_USE_CORE_TABLES
#include "fold_tables_core_view.inc"
#else
#include "fold_tables_full_view.inc"
#endif

static const unsigned char fold_rodata_bytes[] = {
#ifdef FOLD_USE_CORE_TABLES
#include "fold_tables_core.inc"
#else
#include "fold_tables_full.inc"
#endif
};

typedef struct section_spec {
    char tag[5];
    uint32_t rec_size;
    uint32_t exact_count;
    uint32_t min_count;
    size_t field_off;
} section_spec;

/* X(NAME, tag, record size, exact count or 0, minimum count, fold_tables field), in file order. */
/* clang-format off */
#define TABLE_SECTIONS(X)                                                                                             \
    X(BMP, "BMP ", 4, 65536, 0, bmp)                                                                                  \
    X(ASTR, "ASTR", 8, 0, 0, astral)                                                                                  \
    X(AHAN, "AHAN", 8, 0, 0, astral_han)                                                                              \
    X(DCMP, "DCMP", 8, 0, 0, decomp)                                                                                  \
    X(KANA, "KANA", 36, 0, 0, kana)                                                                                   \
    X(HANG, "HANG", 268, 2, 0, hangul)                                                                                \
    X(HSUR, "HSUR", 12, 0, 0, hangul_surnames)                                                                        \
    X(HGIV, "HGIV", 12, 0, 0, hangul_given)                                                                           \
    X(HPYB, "HPYB", 2, 0xA000u - 0x3400u, 0, han_pinyin_bmp)                                                          \
    X(HPYA, "HPYA", 8, 0, 0, han_pinyin_astral)                                                                       \
    X(HRDL, "HRDL", 12, 0, 0, han_reading_lists)                                                                      \
    X(HRDI, "HRDI", 2, 0, 0, han_reading_ids)                                                                         \
    X(PINY, "PINY", 4, 0, 1, pinyin)                                                                                  \
    X(JWRD, "JWRD", 12, 0, 0, ja_words)                                                                               \
    X(JNAM, "JNAM", 12, 0, 0, ja_names)                                                                               \
    X(JOKU, "JOKU", 20, 0, 0, ja_okurigana)                                                                           \
    X(JKAN, "JKAN", 16, 0, 0, ja_kanji)                                                                               \
    X(JVAR, "JVAR", 8, 0, 0, ja_variants)                                                                             \
    X(JCNT, "JCNT", 12, 0, 0, ja_counters)                                                                            \
    X(CWRD, "CWRD", 12, 0, 0, zh_words)                                                                               \
    X(GRKS, "GRKS", 112, 0, 2, greek_styles)                                                                          \
    X(GRKP, "GRKP", 20, 0, 0, greek_pairs)                                                                            \
    X(TIBT, "TIBT", 8, 256, 0, tibetan)                                                                               \
    X(ABJB, "ABJB", 12, 0, 0, abjad_blocks)                                                                           \
    X(ABJC, "ABJC", 24, 0, 0, abjad_chars)                                                                            \
    X(ABJK, "ABJK", 56, 1, 0, abjad_consts)                                                                           \
    X(ABJW, "ABJW", 12, 0, 0, abjad_words)                                                                            \
    X(BRHB, "BRHB", 16, 0, 0, brahmic_blocks)                                                                         \
    X(BRHC, "BRHC", 20, 0, 0, brahmic_chars)                                                                          \
    X(BRHM, "BRHM", 12, 0, 0, brahmic_merges)                                                                         \
    X(BRHK, "BRHK", 12, 0, 0, brahmic_clusters)                                                                       \
    X(THAI, "THAI", 28, 128, 0, thai_chars)                                                                           \
    X(LAOC, "LAOC", 28, 128, 0, lao_chars)                                                                            \
    X(THWD, "THWD", 12, 0, 0, thai_words)                                                                             \
    X(THVW, "THVW", 8, 0, FOLD_THAI_VOWEL_COUNT, thai_vowels)                                                         \
    X(ALPH, "ALPH", 16, 0, 0, alpha_rules)                                                                            \
    X(CYRS, "CYRS", 32, 0, 2, cyrillic_styles)                                                                        \
    X(CYRW, "CYRW", 12, 0, 0, cyrillic_words)                                                                         \
    X(NFCI, "NFCI", 1, 0x110000u / FOLD_NFC_PAGE_SIZE, 0, nfc_index)                                                  \
    X(NFCQ, "NFCQ", 2, 0, FOLD_NFC_PAGE_SIZE, nfc_checks)                                                             \
    X(CDEC, "CDEC", 12, 0, 0, cdec)                                                                                   \
    X(CDCP, "CDCP", 4, 0, 0, cdcp)                                                                                    \
    X(CCMP, "CCMP", 12, 0, 0, ccmp)                                                                                   \
    X(CONV, "CONV", 28, 0, 0, conventions)                                                                            \
    X(RDIR, "RDIR", 8, FOLD_RULE_COUNT, 0, rule_directory)                                                            \
    X(RULE, "RULE", 8, 0, 0, rules)

/* X(word index in META, fold_tables field). */
#define META_WORDS(X)                                                                                                 \
    X(0, chinese_longest)                                                                                             \
    X(1, japanese_word_longest)                                                                                       \
    X(2, japanese_name_longest)                                                                                       \
    X(3, japanese_oku_stem_longest)                                                                                   \
    X(4, thai_longest)                                                                                                \
    X(5, armenian_eastern.begin)                                                                                      \
    X(6, armenian_eastern.count)                                                                                      \
    X(7, armenian_western.begin)                                                                                      \
    X(8, armenian_western.count)                                                                                      \
    X(9, latin_styles[0].begin)                                                                                       \
    X(10, latin_styles[0].count)                                                                                      \
    X(11, latin_styles[1].begin)                                                                                      \
    X(12, latin_styles[1].count)                                                                                      \
    X(13, profile_flags)                                                                                              \
    X(14, japanese_counter_longest)                                                                                   \
    X(15, abjad_word_longest)                                                                                         \
    X(16, rule_names_digest)
/* clang-format on */

#define SECTION_SPEC(name, tag, rec_size, exact, min, field) {tag, rec_size, exact, min, offsetof(fold_tables, field)},
static const section_spec section_specs[] = {TABLE_SECTIONS(SECTION_SPEC)};

/* The compiled-in tables, ready to use: every offset is resolved when the library is built. */
#define VIEW_SECTION(name, tag, rec_size, exact, min, field)                                                           \
    .field = {fold_rodata_bytes + FOLD_VIEW_##name##_OFFSET, FOLD_VIEW_##name##_COUNT, rec_size},
#define VIEW_META(word, field) .field = FOLD_VIEW_META_##word,
static const fold_tables default_tables = {.data_digest = FOLD_VIEW_DIGEST,
                                           .pool = fold_rodata_bytes + FOLD_VIEW_POOL_OFFSET,
                                           .pool_size = FOLD_VIEW_POOL_COUNT,
                                           META_WORDS(VIEW_META) TABLE_SECTIONS(VIEW_SECTION)};

enum {
    SECTION_SPEC_COUNT = (int)(sizeof section_specs / sizeof section_specs[0]),
    BIT_POOL = SECTION_SPEC_COUNT,
    BIT_META = SECTION_SPEC_COUNT + 1,
    REQUIRED_SECTION_COUNT = SECTION_SPEC_COUNT + 2,
    META_SIZE = 17 * 4,
};
static_assert(REQUIRED_SECTION_COUNT <= 63, "section bitmask fits in uint64_t");

static bool tag_eq(const unsigned char *p, const char *tag) {
    return p[0] == (unsigned char)tag[0] && p[1] == (unsigned char)tag[1] && p[2] == (unsigned char)tag[2] &&
           p[3] == (unsigned char)tag[3];
}

static bool valid_str(uint32_t pool_size, fold_str s) {
    uint64_t off = (uint64_t)(s >> 8);
    uint64_t len = (uint64_t)(s & 0xFFu);
    return off + len <= (uint64_t)pool_size;
}

bool fold_internal_valid_str(const fold_tables *t, fold_str s) {
    return valid_str(t->pool_size, s);
}

static bool valid_range(fold_alpha_range r, uint32_t limit) {
    return (uint64_t)r.begin + (uint64_t)r.count <= (uint64_t)limit;
}

static void parse_meta(const unsigned char *p, fold_tables *t) {
#define READ_META(word, field) t->field = fold_read_u32(p, (size_t)(word) * 4u);
    META_WORDS(READ_META)
#undef READ_META
}

static bool parse_directory_entry(const unsigned char *data, size_t size, const unsigned char *dir, fold_tables *t,
                                  int *next_spec, uint64_t *seen) {
    uint32_t off = fold_read_u32(dir, 4);
    uint32_t count = fold_read_u32(dir, 8);
    uint32_t rec_size = fold_read_u32(dir, 12);
    if ((off & 3u) != 0u) {
        return false;
    }
    uint64_t bytes = (uint64_t)count * rec_size;
    if ((uint64_t)off > (uint64_t)size || bytes > (uint64_t)size - (uint64_t)off) {
        return false;
    }
    if (tag_eq(dir, "POOL")) {
        if (rec_size != 1u || (*seen & (UINT64_C(1) << BIT_POOL)) != 0u) {
            return false;
        }
        t->pool = data + off;
        t->pool_size = count;
        *seen |= UINT64_C(1) << BIT_POOL;
        return true;
    }
    if (tag_eq(dir, "META")) {
        if (rec_size != META_SIZE || count != 1u || (*seen & (UINT64_C(1) << BIT_META)) != 0u) {
            return false;
        }
        *seen |= UINT64_C(1) << BIT_META;
        parse_meta(data + off, t);
        return true;
    }
    for (int step = 0; step < SECTION_SPEC_COUNT; step++) {
        int i = (*next_spec + step) % SECTION_SPEC_COUNT;
        const section_spec *spec = &section_specs[i];
        if (!tag_eq(dir, spec->tag)) {
            continue;
        }
        uint64_t bit = UINT64_C(1) << (unsigned)i;
        if ((*seen & bit) != 0u || rec_size != spec->rec_size) {
            return false;
        }
        if (spec->exact_count != 0u && count != spec->exact_count) {
            return false;
        }
        if (spec->min_count != 0u && count < spec->min_count) {
            return false;
        }
        fold_section sec = {
            .data = data + off,
            .count = count,
            .rec_size = rec_size,
        };
        memcpy((unsigned char *)t + spec->field_off, &sec, sizeof sec);
        *seen |= bit;
        *next_spec = i + 1;
        return true;
    }
    return true;
}

static bool parse_tables_directory(const unsigned char *data, size_t size, fold_tables *t) {
    if (data == NULL || size < 16u || !tag_eq(data, "MZFT")) {
        return false;
    }
    if (fold_read_u32(data, 4) != FOLD_MZFT_VERSION) {
        return false;
    }
    uint32_t sec_count = fold_read_u32(data, 12);
    if ((uint64_t)sec_count * 16u > (uint64_t)size - 16u) {
        return false;
    }
    *t = (fold_tables){
        .data_digest = fold_read_u32(data, 8),
    };
    uint64_t seen = 0;
    /* foldgen writes sections in spec order, so each lookup starts where the last one ended. */
    int next_spec = 0;
    for (uint32_t i = 0; i < sec_count; i++) {
        const unsigned char *dir = data + 16u + (size_t)i * 16u;
        if (!parse_directory_entry(data, size, dir, t, &next_spec, &seen)) {
            return false;
        }
    }
    uint64_t required = (UINT64_C(1) << REQUIRED_SECTION_COUNT) - 1u;
    return (seen & required) == required;
}

static bool validate_str_section(const fold_tables *t, const fold_section *sec, uint32_t first_field, uint32_t fields) {
    for (uint32_t i = 0; i < sec->count; i++) {
        const unsigned char *p = sec->data + (size_t)i * sec->rec_size;
        for (uint32_t f = 0; f < fields; f++) {
            fold_str s = fold_read_u32(p, (size_t)(first_field + f) * 4u);
            if (!valid_str(t->pool_size, s)) {
                return false;
            }
        }
    }
    return true;
}

/* Expansions are one level deep: neither an expansion nor a decomposition may hold an Expand scalar. */
static bool holds_no_expansion(const fold_tables *t, fold_str_view v) {
    size_t pos = 0;
    while (pos < v.len) {
        uint32_t cp = 0;
        pos += fold_internal_decode_utf8(v.data, v.len, pos, &cp);
        if (fold_kind_of(fold_internal_entry_for(t, cp)) == FOLD_KIND_EXPAND) {
            return false;
        }
    }
    return true;
}

static bool validate_jamo_payload(uint32_t payload) {
    static const uint32_t kind_counts[] = {FOLD_JAMO_INITIAL_COUNT, FOLD_JAMO_VOWEL_COUNT, FOLD_JAMO_FINAL_COUNT};
    if (payload == 0u || payload == FOLD_JAMO_ARCHAIC) {
        return true;
    }
    uint32_t kind = (payload - 1u) / FOLD_JAMO_KIND_STRIDE;
    uint32_t index = (payload - 1u) % FOLD_JAMO_KIND_STRIDE;
    /* Final index 0 means "no final consonant", which no letter spells. */
    bool is_absent_final = kind == FOLD_JAMO_KIND_FINAL && index == 0u;
    return kind < sizeof kind_counts / sizeof kind_counts[0] && index < kind_counts[kind] && !is_absent_final;
}

/* Whether the primary fold leaves a character to the handler of its script. The others need chosen conventions. */
static bool has_primary_handler(fold_script script) {
    return script == FOLD_SCRIPT_ARMENIAN || script == FOLD_SCRIPT_KANA || script == FOLD_SCRIPT_HAN ||
           script == FOLD_SCRIPT_HANGUL;
}

static bool validate_entry(const fold_tables *t, uint32_t cp, uint32_t e) {
    fold_kind kind = fold_kind_of(e);
    if (kind > FOLD_KIND_EXPAND || (unsigned)fold_script_of(e) >= FOLD_SCRIPT_COUNT) {
        return false;
    }
    if (kind == FOLD_KIND_POOL || kind == FOLD_KIND_EXPAND) {
        uint64_t off = (uint64_t)fold_payload_of(e);
        uint64_t len = (uint64_t)fold_length_of(e);
        if (off + len > (uint64_t)t->pool_size) {
            return false;
        }
        if (kind == FOLD_KIND_EXPAND &&
            !holds_no_expansion(t, fold_pool_slice(t, fold_payload_of(e), fold_length_of(e)))) {
            return false;
        }
    }
    if (kind == FOLD_KIND_SCRIPT && !has_primary_handler(fold_script_of(e))) {
        return false;
    }
    /* A handler gets at least one letter for each character of its script. */
    if (fold_has_decomp(e) && fold_internal_decomp_of(t, cp).len == 0u) {
        return false;
    }
    /* The Hangul and kana handlers read the payload of every entry of their script. */
    if (fold_script_of(e) == FOLD_SCRIPT_HANGUL) {
        return kind == FOLD_KIND_SCRIPT && validate_jamo_payload(fold_payload_of(e));
    }
    if (fold_script_of(e) == FOLD_SCRIPT_KANA) {
        return kind == FOLD_KIND_SCRIPT && fold_payload_of(e) < t->kana.count;
    }
    return true;
}

static bool validate_decompositions(const fold_tables *t) {
    if (!validate_str_section(t, &t->decomp, 1, 1)) {
        return false;
    }
    for (uint32_t i = 0; i < t->decomp.count; i++) {
        fold_str form = fold_read_u32(t->decomp.data, (size_t)i * 8u + 4u);
        if (!holds_no_expansion(t, fold_pool_view(t, form))) {
            return false;
        }
    }
    return true;
}

static bool validate_sorted_ranges(const fold_section *sec) {
    uint32_t prev_last = 0;
    for (uint32_t i = 0; i < sec->count; i++) {
        const unsigned char *p = sec->data + (size_t)i * sec->rec_size;
        uint32_t first = fold_read_u32(p, 0);
        uint32_t last = fold_read_u32(p, 4);
        if (first > last || (i > 0u && first <= prev_last)) {
            return false;
        }
        prev_last = last;
    }
    return true;
}

static bool validate_japanese(const fold_tables *t) {
    if (t->chinese_longest > FOLD_MAX_WORD_LENGTH || t->japanese_word_longest > FOLD_MAX_WORD_LENGTH ||
        t->japanese_name_longest > FOLD_MAX_WORD_LENGTH || t->japanese_counter_longest > FOLD_MAX_WORD_LENGTH ||
        t->japanese_oku_stem_longest > FOLD_MAX_WORD_LENGTH || t->thai_longest > FOLD_MAX_WORD_LENGTH) {
        return false;
    }
    for (uint32_t i = 0; i < t->ja_okurigana.count; i++) {
        const unsigned char *p = t->ja_okurigana.data + (size_t)i * 20u;
        if (fold_read_u32(p, 16) > (uint32_t)FOLD_JA_VERB_V5K_S) {
            return false;
        }
    }
    uint32_t prev_var = 0;
    for (uint32_t i = 0; i < t->ja_variants.count; i++) {
        uint32_t cur = fold_read_u32(t->ja_variants.data, (size_t)i * 8u);
        if (i > 0u && cur <= prev_var) {
            return false;
        }
        prev_var = cur;
    }
    return true;
}

static bool validate_core_and_han(const fold_tables *t) {
    if (!valid_range(t->armenian_eastern, t->alpha_rules.count) ||
        !valid_range(t->armenian_western, t->alpha_rules.count)) {
        return false;
    }
    for (uint32_t i = 0; i < t->bmp.count; i++) {
        if (!validate_entry(t, i, fold_read_u32(t->bmp.data, (size_t)i * 4u))) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->astral.count; i++) {
        const unsigned char *p = t->astral.data + (size_t)i * 8u;
        if (!validate_entry(t, fold_read_u32(p, 0), fold_read_u32(p, 4))) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->han_pinyin_bmp.count; i++) {
        if (fold_read_u16(t->han_pinyin_bmp.data, (size_t)i * 2u) >= t->pinyin.count) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->han_pinyin_astral.count; i++) {
        if (fold_read_u32(t->han_pinyin_astral.data, (size_t)i * 8u + 4u) >= t->pinyin.count) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->han_reading_lists.count; i++) {
        const unsigned char *p = t->han_reading_lists.data + (size_t)i * 12u;
        uint64_t off = (uint64_t)fold_read_u32(p, 4);
        uint64_t cnt = (uint64_t)fold_read_u32(p, 8);
        if (off + cnt > (uint64_t)t->han_reading_ids.count) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->han_reading_ids.count; i++) {
        if (fold_read_u16(t->han_reading_ids.data, (size_t)i * 2u) >= t->pinyin.count) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->cdec.count; i++) {
        const unsigned char *p = t->cdec.data + (size_t)i * 12u;
        uint64_t first = (uint64_t)fold_read_u32(p, 4);
        uint64_t cnt = (uint64_t)fold_read_u32(p, 8);
        if (first + cnt > (uint64_t)t->cdcp.count) {
            return false;
        }
    }
    return validate_japanese(t) && validate_decompositions(t) && validate_str_section(t, &t->pinyin, 0, 1) &&
           validate_str_section(t, &t->hangul_surnames, 0, 3) && validate_str_section(t, &t->hangul_given, 0, 3) &&
           validate_str_section(t, &t->ja_words, 0, 3) && validate_str_section(t, &t->ja_names, 0, 3) &&
           validate_str_section(t, &t->ja_okurigana, 0, 4) && validate_str_section(t, &t->ja_kanji, 1, 3) &&
           validate_str_section(t, &t->ja_counters, 0, 3) && validate_str_section(t, &t->zh_words, 0, 3) &&
           validate_str_section(t, &t->thai_words, 0, 3) && validate_str_section(t, &t->abjad_words, 0, 3) &&
           validate_str_section(t, &t->cyrillic_words, 0, 3);
}

/* The handlers name rule lists by number, so the tables must number them the way this build does. */
static bool validate_rules(const fold_tables *t) {
    if (t->rule_names_digest != FOLD_RULE_NAMES_DIGEST) {
        return false;
    }
    for (uint32_t id = 0; id < (uint32_t)FOLD_RULE_COUNT; id++) {
        const unsigned char *p = t->rule_directory.data + (size_t)id * 8u;
        fold_alpha_range range = {.begin = fold_read_u32(p, 0), .count = fold_read_u32(p, 4)};
        if (!valid_range(range, t->rules.count)) {
            return false;
        }
        if (id < (uint32_t)FOLD_RULE_FIRST_SEQUENCE) {
            continue;
        }
        size_t field = id < (uint32_t)FOLD_RULE_FIRST_SPELLING ? 0u : 4u;
        for (uint32_t i = 0; i < range.count; i++) {
            if (!valid_str(t->pool_size, fold_read_u32(t->rules.data, (size_t)(range.begin + i) * 8u + field))) {
                return false;
            }
        }
    }
    return true;
}

static bool validate_script_blocks(const fold_tables *t) {
    if (!validate_sorted_ranges(&t->abjad_blocks) || !validate_sorted_ranges(&t->brahmic_blocks)) {
        return false;
    }
    for (uint32_t i = 0; i < t->abjad_blocks.count; i++) {
        const unsigned char *p = t->abjad_blocks.data + (size_t)i * 12u;
        uint32_t first = fold_read_u32(p, 0);
        uint32_t last = fold_read_u32(p, 4);
        uint64_t off = (uint64_t)fold_read_u32(p, 8);
        if (off + (uint64_t)(last - first) + 1u > (uint64_t)t->abjad_chars.count) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->brahmic_blocks.count; i++) {
        const unsigned char *p = t->brahmic_blocks.data + (size_t)i * 16u;
        uint32_t first = fold_read_u32(p, 0);
        uint32_t last = fold_read_u32(p, 4);
        uint64_t off = (uint64_t)fold_read_u32(p, 8);
        uint32_t reading = fold_read_u32(p, 12) & 0xFFu;
        if (reading > (uint32_t)FOLD_BRAHMIC_KHMER ||
            off + (uint64_t)(last - first) + 1u > (uint64_t)t->brahmic_chars.count) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->greek_styles.count; i++) {
        const unsigned char *p = t->greek_styles.data + (size_t)i * 112u;
        for (uint32_t f = 0; f < 25u; f++) {
            if (!valid_str(t->pool_size, fold_read_u32(p, (size_t)f * 4u))) {
                return false;
            }
        }
        uint64_t pf = (uint64_t)fold_read_u32(p, 100);
        uint64_t pc = (uint64_t)fold_read_u32(p, 104);
        if (pf + pc > (uint64_t)t->greek_pairs.count || !valid_str(t->pool_size, fold_read_u32(p, 108))) {
            return false;
        }
    }
    for (uint32_t i = 0; i < t->cyrillic_styles.count; i++) {
        const unsigned char *p = t->cyrillic_styles.data + (size_t)i * 32u;
        for (uint32_t r = 0; r < 4u; r++) {
            fold_alpha_range rng = {
                .begin = fold_read_u32(p, (size_t)r * 8u),
                .count = fold_read_u32(p, (size_t)r * 8u + 4u),
            };
            if (!valid_range(rng, t->alpha_rules.count)) {
                return false;
            }
        }
    }
    for (uint32_t i = 0; i < t->kana.count; i++) {
        const unsigned char *p = t->kana.data + (size_t)i * 36u;
        if (fold_read_u32(p, 24) >= t->kana.count || fold_read_u32(p, 28) >= t->kana.count) {
            return false;
        }
    }
    return true;
}

static bool validate_script_strings(const fold_tables *t) {
    return validate_str_section(t, &t->kana, 1, 4) && validate_str_section(t, &t->hangul, 0, 67) &&
           validate_str_section(t, &t->greek_pairs, 2, 2) && validate_str_section(t, &t->tibetan, 1, 1) &&
           validate_str_section(t, &t->abjad_chars, 1, 5) && validate_str_section(t, &t->abjad_consts, 0, 14) &&
           validate_str_section(t, &t->brahmic_chars, 2, 3) && validate_str_section(t, &t->brahmic_merges, 2, 1) &&
           validate_str_section(t, &t->brahmic_clusters, 2, 1) && validate_str_section(t, &t->thai_chars, 3, 4) &&
           validate_str_section(t, &t->lao_chars, 3, 4) && validate_str_section(t, &t->thai_vowels, 0, 2) &&
           validate_str_section(t, &t->alpha_rules, 2, 2);
}

const fold_tables *fold_tables_default(void) {
    return &default_tables;
}

size_t fold_tables_storage_size(void) {
    return sizeof(fold_tables);
}

size_t fold_tables_storage_align(void) {
    return alignof(fold_tables);
}

fold_status fold_tables_from_memory(const unsigned char *data, size_t size, void *storage, size_t storage_size,
                                    const fold_tables **out) {
    if (data == NULL || storage == NULL || out == NULL || storage_size < sizeof(fold_tables)) {
        return FOLD_INVALID_ARGUMENT;
    }
#ifdef UINTPTR_MAX
    if (((uintptr_t)storage % alignof(fold_tables)) != 0u) {
        return FOLD_INVALID_ARGUMENT;
    }
#endif
    fold_tables parsed = {0};
    if (!parse_tables_directory(data, size, &parsed)) {
        return FOLD_INVALID_TABLES;
    }
    if (!validate_core_and_han(&parsed) || !validate_script_blocks(&parsed) || !validate_script_strings(&parsed) ||
        !validate_rules(&parsed) || !fold_internal_valid_conventions(&parsed)) {
        return FOLD_INVALID_TABLES;
    }
    uint32_t pages = parsed.nfc_checks.count / FOLD_NFC_PAGE_SIZE;
    if (pages > 256 || parsed.nfc_checks.count % FOLD_NFC_PAGE_SIZE != 0) {
        return FOLD_INVALID_TABLES;
    }
    for (size_t i = 0; i < parsed.nfc_index.count; i++) {
        if (parsed.nfc_index.data[i] >= pages) {
            return FOLD_INVALID_TABLES;
        }
    }
    for (size_t i = 0; i < parsed.nfc_checks.count; i++) {
        if ((fold_read_u16(parsed.nfc_checks.data, i * 2) >> FOLD_CLUSTER_SHIFT) > FOLD_CEXT_LINKER) {
            return FOLD_INVALID_TABLES;
        }
    }
    /* The tokenizer passes ASCII without checking for unspaced letters. */
    for (uint32_t cp = 0; cp < 0x80u; cp++) {
        if (fold_internal_is_unspaced(&parsed, cp)) {
            return FOLD_INVALID_TABLES;
        }
    }
    memcpy(storage, &parsed, sizeof parsed);
    *out = (const fold_tables *)storage;
    return FOLD_OK;
}

fold_status fold_internal_resolve_tables(const fold_tables *tables, const fold_tables **out) {
    const fold_tables *t = tables != NULL ? tables : &default_tables;
    if (t->pool == NULL || t->bmp.data == NULL) {
        return FOLD_INVALID_TABLES;
    }
    *out = t;
    return FOLD_OK;
}

uint64_t fold_cache_signature(const fold_tables *tables, const fold_options *options) {
    if (!fold_internal_valid_options(options)) {
        return 0;
    }
    const fold_tables *t = NULL;
    if (fold_internal_resolve_tables(tables, &t) != FOLD_OK) {
        return 0;
    }
    uint64_t engine = (uint32_t)FOLD_PIPELINE_VERSION * UINT32_C(0x9E3779B1);
    return (engine << 32 | t->data_digest) ^ fold_internal_selection_hash(t, options);
}

uint32_t fold_tables_profile_flags(const fold_tables *tables) {
    const fold_tables *t = NULL;
    if (fold_internal_resolve_tables(tables, &t) != FOLD_OK) {
        return 0;
    }
    return t->profile_flags;
}

static bool bsearch_u32_key(const fold_section *sec, uint32_t key, uint32_t *out_idx) {
    uint32_t lo = 0;
    uint32_t hi = sec->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint32_t cur = fold_read_u32(sec->data, (size_t)mid * sec->rec_size);
        if (cur < key) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < sec->count && fold_read_u32(sec->data, (size_t)lo * sec->rec_size) == key) {
        *out_idx = lo;
        return true;
    }
    return false;
}

static bool bsearch_pair_key(const fold_section *sec, uint32_t begin, uint32_t count, uint32_t first, uint32_t second,
                             uint32_t *out_idx) {
    uint32_t lo = 0;
    uint32_t hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        size_t off = (size_t)(begin + mid) * sec->rec_size;
        uint32_t a = fold_read_u32(sec->data, off);
        uint32_t b = fold_read_u32(sec->data, off + 4u);
        if (a < first || (a == first && b < second)) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < count) {
        size_t off = (size_t)(begin + lo) * sec->rec_size;
        if (fold_read_u32(sec->data, off) == first && fold_read_u32(sec->data, off + 4u) == second) {
            *out_idx = begin + lo;
            return true;
        }
    }
    return false;
}

static bool bsearch_range(const fold_section *sec, uint32_t cp, uint32_t *out_idx) {
    uint32_t lo = 0;
    uint32_t hi = sec->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const unsigned char *p = sec->data + (size_t)mid * sec->rec_size;
        uint32_t first = fold_read_u32(p, 0);
        uint32_t last = fold_read_u32(p, 4);
        if (cp < first) {
            hi = mid;
        } else if (cp > last) {
            lo = mid + 1u;
        } else {
            *out_idx = mid;
            return true;
        }
    }
    return false;
}

/* Dictionary comparisons usually differ within the first UTF-8 character. */
static int compare_prefix(const char *a, const char *b, size_t len) {
    if (len >= 3) {
        int first = (unsigned char)a[0] - (unsigned char)b[0];
        if (first != 0) {
            return first;
        }
        int second = (unsigned char)a[1] - (unsigned char)b[1];
        if (second != 0) {
            return second;
        }
        int third = (unsigned char)a[2] - (unsigned char)b[2];
        if (third != 0 || len == 3) {
            return third;
        }
        return memcmp(a + 3, b + 3, len - 3);
    }
    return memcmp(a, b, len);
}

static int compare_pool_bytes(const fold_tables *t, fold_str s, const char *key, size_t key_len) {
    fold_str_view v = fold_pool_view(t, s);
    size_t min_len = v.len < key_len ? v.len : key_len;
    if (min_len > 0) {
        int cmp = compare_prefix(v.data, key, min_len);
        if (cmp != 0) {
            return cmp;
        }
    }
    if (v.len < key_len) {
        return -1;
    }
    if (v.len > key_len) {
        return 1;
    }
    return 0;
}

uint32_t fold_internal_astral_entry(const fold_tables *t, uint32_t cp) {
    uint32_t idx = 0;
    if (bsearch_u32_key(&t->astral, cp, &idx)) {
        return fold_read_u32(t->astral.data, (size_t)idx * 8u + 4u);
    }
    for (uint32_t k = 0; k < t->astral_han.count; k++) {
        size_t off = (size_t)k * 8u;
        uint32_t first = fold_read_u32(t->astral_han.data, off);
        uint32_t last = fold_read_u32(t->astral_han.data, off + 4u);
        if (cp >= first && cp <= last) {
            return (uint32_t)FOLD_KIND_KEEP | ((uint32_t)FOLD_SCRIPT_HAN << 3);
        }
    }
    return (uint32_t)FOLD_KIND_KEEP;
}

fold_str_view fold_internal_decomp_of(const fold_tables *t, uint32_t cp) {
    uint32_t idx = 0;
    if (!bsearch_u32_key(&t->decomp, cp, &idx)) {
        return (fold_str_view){.data = "", .len = 0};
    }
    return fold_pool_view(t, fold_read_u32(t->decomp.data, (size_t)idx * 8u + 4u));
}

bool fold_internal_find_rule(const fold_tables *t, fold_alpha_range range, uint32_t first, uint32_t second,
                             fold_alpha_rule *out) {
    uint32_t idx = 0;
    if (!bsearch_pair_key(&t->alpha_rules, range.begin, range.count, first, second, &idx)) {
        return false;
    }
    const unsigned char *p = t->alpha_rules.data + (size_t)idx * 16u;
    *out = (fold_alpha_rule){
        .first = fold_read_u32(p, 0),
        .second = fold_read_u32(p, 4),
        .initial = fold_read_u32(p, 8),
        .medial = fold_read_u32(p, 12),
    };
    return true;
}

/* A page starts at its first dictionary key and ends just before the first key of the next page. */
static fold_alpha_range word_range(const fold_tables *t, const fold_section *sec, const char *key, size_t len) {
    fold_alpha_range all = {.count = sec->count};
    if (t != &default_tables || len == 0) {
        return all;
    }
    const word_index *index = sec == &t->ja_words         ? &JWRD_index
                              : sec == &t->ja_names       ? &JNAM_index
                              : sec == &t->ja_counters    ? &JCNT_index
                              : sec == &t->zh_words       ? &CWRD_index
                              : sec == &t->thai_words     ? &THWD_index
                              : sec == &t->cyrillic_words ? &CYRW_index
                              : sec == &t->abjad_words    ? &ABJW_index
                                                          : NULL;
    if (index == NULL) {
        return all;
    }
    uint32_t cp = 0;
    fold_internal_decode_utf8(key, len, 0, &cp);
    if (cp == 0xFFFDu) {
        return all;
    }
    uint32_t page = (cp < 0x10000u ? cp : 0xFFFFu) >> index->shift;
    if (page < index->first || page > index->last) {
        return (fold_alpha_range){.begin = page < index->first ? 0 : sec->count};
    }
    const uint32_t *rows = index->rows + (page - index->first);
    return (fold_alpha_range){.begin = rows[0], .count = rows[1] - rows[0]};
}

/* Compare the word at index, cut to the length of the prefix, with the prefix. */
static int compare_word_prefix(const fold_tables *t, const fold_section *sec, uint32_t index, const char *prefix,
                               size_t len) {
    fold_str_view word = fold_pool_view(t, fold_read_u32(sec->data, (size_t)index * 12u));
    int order = compare_prefix(word.data, prefix, word.len < len ? word.len : len);
    return order == 0 && word.len < len ? -1 : order;
}

/* The first index from lo to hi whose word is past the prefix, or for after = false not before it. */
static uint32_t search_word_prefix(const fold_tables *t, const fold_section *sec, uint32_t lo, uint32_t hi,
                                   const char *prefix, size_t len, bool after) {
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        int order = compare_word_prefix(t, sec, mid, prefix, len);
        if (order < 0 || (after && order == 0)) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

uint32_t fold_internal_first_prefix(const fold_tables *t, const fold_section *sec, const char *prefix, size_t len) {
    fold_alpha_range range = word_range(t, sec, prefix, len);
    return search_word_prefix(t, sec, range.begin, range.begin + range.count, prefix, len, false);
}

uint64_t fold_internal_word_lengths(const fold_tables *t, const fold_section *sec, uint32_t longest, const char *keys,
                                    const size_t *offsets, size_t n, size_t first) {
    uint64_t lengths = 0;
    if (first >= n || longest == 0) {
        return 0;
    }
    fold_alpha_range range = word_range(t, sec, keys + offsets[first], offsets[first + 1] - offsets[first]);
    uint32_t lo = range.begin;
    uint32_t hi = lo + range.count;
    for (size_t length = 1; length <= longest && length <= n - first; length++) {
        const char *prefix = keys + offsets[first];
        size_t len = offsets[first + length] - offsets[first];
        lo = search_word_prefix(t, sec, lo, hi, prefix, len, false);
        if (lo == hi || compare_word_prefix(t, sec, lo, prefix, len) != 0) {
            break;
        }
        if ((fold_read_u32(sec->data, (size_t)lo * 12u) & 0xFFu) == len) {
            lengths |= UINT64_C(1) << length;
        }
        if (length == longest || length == n - first) {
            break;
        }
        if (lo + 1u == hi || compare_word_prefix(t, sec, lo + 1u, prefix, len) != 0) {
            hi = lo + 1u;
        } else {
            hi = search_word_prefix(t, sec, lo + 2u, hi, prefix, len, true);
        }
    }
    return lengths;
}

/* The index of the first record that does not sort before a word. */
static uint32_t word_position(const fold_tables *t, const fold_section *sec, const char *key, size_t key_len) {
    uint32_t lo = 0;
    uint32_t hi = sec->count;
    if (hi > 256u) {
        fold_alpha_range range = word_range(t, sec, key, key_len);
        lo = range.begin;
        hi = lo + range.count;
    }
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        fold_str cur = fold_read_u32(sec->data, (size_t)mid * 12u);
        if (compare_pool_bytes(t, cur, key, key_len) < 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool word_matches(const fold_tables *t, const fold_section *sec, uint32_t index, const char *key,
                         size_t key_len) {
    return index < sec->count &&
           compare_pool_bytes(t, fold_read_u32(sec->data, (size_t)index * 12u), key, key_len) == 0;
}

static fold_word read_word(const fold_section *sec, uint32_t index) {
    const unsigned char *p = sec->data + (size_t)index * 12u;
    return (fold_word){
        .key = fold_read_u32(p, 0),
        .value = fold_read_u32(p, 4),
        .alternate = fold_read_u32(p, 8),
    };
}

bool fold_internal_find_word(const fold_tables *t, const fold_section *sec, const char *key, size_t key_len,
                             fold_word *out) {
    uint32_t index = word_position(t, sec, key, key_len);
    if (!word_matches(t, sec, index, key, key_len)) {
        return false;
    }
    *out = read_word(sec, index);
    return true;
}

bool fold_internal_find_abjad_word(const fold_tables *t, char *key, size_t key_len, bool regional, fold_word *out) {
    const fold_section *sec = &t->abjad_words;
    uint32_t index = word_position(t, sec, key, key_len);
    bool plain = word_matches(t, sec, index, key, key_len);
    if (regional) {
        /* No other key starts with a word and an ASCII byte, so the marked record follows the plain one or takes its
           place. */
        key[key_len] = '+';
        uint32_t marked = index + (plain ? 1u : 0u);
        if (marked < sec->count && (fold_read_u32(sec->data, (size_t)marked * 12u) & 0xFFu) == key_len + 1u &&
            word_matches(t, sec, marked, key, key_len + 1u)) {
            *out = read_word(sec, marked);
            return true;
        }
    }
    if (plain) {
        *out = read_word(sec, index);
    }
    return plain;
}

uint16_t fold_internal_han_pinyin_id(const fold_tables *t, uint32_t cp) {
    if (cp >= 0x3400u && cp < 0xA000u) {
        return fold_read_u16(t->han_pinyin_bmp.data, (size_t)(cp - 0x3400u) * 2u);
    }
    if (cp < 0x10000u) {
        return 0;
    }
    uint32_t idx = 0;
    if (bsearch_u32_key(&t->han_pinyin_astral, cp, &idx)) {
        return (uint16_t)fold_read_u32(t->han_pinyin_astral.data, (size_t)idx * 8u + 4u);
    }
    return 0;
}

bool fold_internal_han_reading_list(const fold_tables *t, uint32_t cp, fold_han_reading_list *out) {
    uint32_t idx = 0;
    if (!bsearch_u32_key(&t->han_reading_lists, cp, &idx)) {
        return false;
    }
    const unsigned char *p = t->han_reading_lists.data + (size_t)idx * 12u;
    *out = (fold_han_reading_list){
        .cp = fold_read_u32(p, 0),
        .offset = fold_read_u32(p, 4),
        .count = fold_read_u32(p, 8),
    };
    return true;
}

bool fold_internal_ja_kanji(const fold_tables *t, uint32_t cp, fold_ja_kanji *out) {
    uint32_t key = cp & FOLD_JA_KANJI_CP_MASK;
    uint32_t lo = 0;
    uint32_t hi = t->ja_kanji.count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        uint32_t cur = fold_read_u32(t->ja_kanji.data, (size_t)mid * 16u) & FOLD_JA_KANJI_CP_MASK;
        if (cur < key) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < t->ja_kanji.count) {
        const unsigned char *p = t->ja_kanji.data + (size_t)lo * 16u;
        uint32_t raw_cp = fold_read_u32(p, 0);
        if ((raw_cp & FOLD_JA_KANJI_CP_MASK) == key) {
            *out = (fold_ja_kanji){
                .cp = raw_cp,
                .reading = fold_read_u32(p, 4),
                .alternate = fold_read_u32(p, 8),
                .on_reading = fold_read_u32(p, 12),
            };
            return true;
        }
    }
    return false;
}

uint32_t fold_internal_ja_variant(const fold_tables *t, uint32_t cp) {
    uint32_t idx = 0;
    if (!bsearch_u32_key(&t->ja_variants, cp, &idx)) {
        return 0;
    }
    return fold_read_u32(t->ja_variants.data, (size_t)idx * 8u + 4u);
}

bool fold_internal_ja_okurigana_find(const fold_tables *t, const char *stem, size_t stem_len, const char *oku,
                                     size_t oku_len, fold_ja_okurigana *out) {
    uint32_t lo = 0;
    uint32_t hi = t->ja_okurigana.count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const unsigned char *p = t->ja_okurigana.data + (size_t)mid * 20u;
        int cmp = compare_pool_bytes(t, fold_read_u32(p, 0), stem, stem_len);
        if (cmp == 0) {
            cmp = compare_pool_bytes(t, fold_read_u32(p, 4), oku, oku_len);
        }
        if (cmp < 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < t->ja_okurigana.count) {
        const unsigned char *p = t->ja_okurigana.data + (size_t)lo * 20u;
        fold_str rs = fold_read_u32(p, 0);
        fold_str ro = fold_read_u32(p, 4);
        if (compare_pool_bytes(t, rs, stem, stem_len) == 0 && compare_pool_bytes(t, ro, oku, oku_len) == 0) {
            *out = (fold_ja_okurigana){
                .stem = rs,
                .okurigana = ro,
                .reading = fold_read_u32(p, 8),
                .alternate = fold_read_u32(p, 12),
                .verb_class = fold_read_u32(p, 16),
            };
            return true;
        }
    }
    return false;
}

bool fold_internal_ja_okurigana_range(const fold_tables *t, const char *stem, size_t stem_len, uint32_t *out_begin,
                                      uint32_t *out_end) {
    uint32_t lo = 0;
    uint32_t hi = t->ja_okurigana.count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        fold_str cur = fold_read_u32(t->ja_okurigana.data, (size_t)mid * 20u);
        if (compare_pool_bytes(t, cur, stem, stem_len) < 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    uint32_t begin = lo;
    hi = t->ja_okurigana.count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        fold_str cur = fold_read_u32(t->ja_okurigana.data, (size_t)mid * 20u);
        if (compare_pool_bytes(t, cur, stem, stem_len) <= 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (begin >= lo) {
        return false;
    }
    *out_begin = begin;
    *out_end = lo;
    return true;
}

void fold_internal_ja_okurigana_at(const fold_tables *t, uint32_t idx, fold_ja_okurigana *out) {
    if (idx >= t->ja_okurigana.count) {
        *out = (fold_ja_okurigana){0};
        return;
    }
    const unsigned char *p = t->ja_okurigana.data + (size_t)idx * 20u;
    *out = (fold_ja_okurigana){
        .stem = fold_read_u32(p, 0),
        .okurigana = fold_read_u32(p, 4),
        .reading = fold_read_u32(p, 8),
        .alternate = fold_read_u32(p, 12),
        .verb_class = fold_read_u32(p, 16),
    };
}

void fold_internal_kana_info(const fold_tables *t, uint32_t id, fold_kana_info *out) {
    if (id >= t->kana.count) {
        *out = (fold_kana_info){0};
        return;
    }
    const unsigned char *p = t->kana.data + (size_t)id * 36u;
    *out = (fold_kana_info){
        .kind = fold_read_u32(p, 0),
        .wapuro = fold_read_u32(p, 4),
        .hepburn = fold_read_u32(p, 8),
        .consonant = fold_read_u32(p, 12),
        .combine = fold_read_u32(p, 16),
        .vowel = fold_read_u32(p, 20),
        .voiced = fold_read_u32(p, 24),
        .semivoiced = fold_read_u32(p, 28),
        .hira = fold_read_u32(p, 32),
    };
}

bool fold_internal_hangul_surname(const fold_tables *t, const char *key, size_t key_len, fold_hangul_surname *out) {
    fold_word w = {0};
    if (!fold_internal_find_word(t, &t->hangul_surnames, key, key_len, &w)) {
        return false;
    }
    *out = (fold_hangul_surname){
        .key = w.key,
        .syllables = {w.value, w.alternate},
    };
    return true;
}

void fold_internal_greek_style(const fold_tables *t, uint32_t idx, fold_greek_style *out) {
    const unsigned char *p = t->greek_styles.data + (size_t)(idx < t->greek_styles.count ? idx : 0u) * 112u;
    for (size_t i = 0; i < 25; i++) {
        out->letter[i] = fold_read_u32(p, i * 4u);
    }
    out->pair_first = fold_read_u32(p, 100);
    out->pair_count = fold_read_u32(p, 104);
    out->front_gamma = fold_read_u32(p, 108);
}

void fold_internal_greek_pair(const fold_tables *t, uint32_t idx, fold_greek_pair *out) {
    if (idx >= t->greek_pairs.count) {
        *out = (fold_greek_pair){0};
        return;
    }
    const unsigned char *p = t->greek_pairs.data + (size_t)idx * 20u;
    *out = (fold_greek_pair){
        .first = fold_read_u32(p, 0),
        .second = fold_read_u32(p, 4),
        .a = fold_read_u32(p, 8),
        .b = fold_read_u32(p, 12),
        .kind = fold_read_u32(p, 16),
    };
}

/* Row numbers start at one. Missing letters and letters outside the range both give zero. */
static uint32_t letter_row(const letter_index *index, uint32_t cp) {
    uint32_t offset = cp - index->first;
    return offset < index->count ? letter_rows[index->start + offset] : 0;
}

/* Cyrillic rows are sorted single letters. The second key of an alphabet row is always zero here. */
bool fold_internal_cyrillic_letter(const fold_tables *t, fold_alpha_range range, uint32_t cp, bool initial,
                                   fold_str *text) {
    const unsigned char *rows = t->alpha_rules.data + (size_t)range.begin * 16u;
    if (t == &default_tables && range.count != 0 && cyrillic_index[range.begin].count != 0) {
        uint32_t index = letter_row(&cyrillic_index[range.begin], cp);
        if (index == 0) {
            return false;
        }
        *text = fold_read_u32(rows, (index - 1u) * 16u + (initial ? 8u : 12u));
        return true;
    }
    uint32_t lo = 0;
    uint32_t hi = range.count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const unsigned char *row = rows + (size_t)mid * 16u;
        uint32_t key = fold_read_u32(row, 0);
        if (cp == key) {
            *text = fold_read_u32(row, initial ? 8u : 12u);
            return true;
        }
        if (cp < key) {
            hi = mid;
        } else {
            lo = mid + 1u;
        }
    }
    return false;
}

void fold_internal_cyrillic_style(const fold_tables *t, uint32_t idx, fold_cyrillic_style *out) {
    const unsigned char *p = t->cyrillic_styles.data + (size_t)(idx < t->cyrillic_styles.count ? idx : 0u) * 32u;
    *out = (fold_cyrillic_style){
        .map = {.begin = fold_read_u32(p, 0), .count = fold_read_u32(p, 4)},
        .uk = {.begin = fold_read_u32(p, 8), .count = fold_read_u32(p, 12)},
        .be = {.begin = fold_read_u32(p, 16), .count = fold_read_u32(p, 20)},
        .sr = {.begin = fold_read_u32(p, 24), .count = fold_read_u32(p, 28)},
    };
}

void fold_internal_thai_char(const fold_tables *t, bool is_lao, uint32_t offset, fold_thai_char *out) {
    const fold_section *sec = is_lao ? &t->lao_chars : &t->thai_chars;
    if (offset >= sec->count) {
        *out = (fold_thai_char){0};
        return;
    }
    const unsigned char *p = sec->data + (size_t)offset * 28u;
    *out = (fold_thai_char){
        .role = fold_read_u32(p, 0),
        .vowel = fold_read_u32(p, 4),
        .thai = fold_read_u32(p, 8),
        .initial = {fold_read_u32(p, 12), fold_read_u32(p, 16)},
        .final = {fold_read_u32(p, 20), fold_read_u32(p, 24)},
    };
}

fold_str_view fold_internal_thai_vowel(const fold_tables *t, uint32_t vowel, uint32_t style) {
    if (vowel >= t->thai_vowels.count) {
        return (fold_str_view){.data = "", .len = 0};
    }
    const unsigned char *p = t->thai_vowels.data + (size_t)vowel * 8u;
    return fold_pool_view(t, fold_read_u32(p, style != 0u ? 4u : 0u));
}

void fold_internal_tibetan_char(const fold_tables *t, uint32_t offset, fold_tibetan_char *out) {
    if (offset >= t->tibetan.count) {
        *out = (fold_tibetan_char){0};
        return;
    }
    const unsigned char *p = t->tibetan.data + (size_t)offset * 8u;
    *out = (fold_tibetan_char){
        .role = fold_read_u32(p, 0),
        .roman = fold_read_u32(p, 4),
    };
}

bool fold_internal_abjad_char(const fold_tables *t, uint32_t cp, fold_abjad_char *out) {
    uint32_t block_idx = 0;
    if (!bsearch_range(&t->abjad_blocks, cp, &block_idx)) {
        return false;
    }
    const unsigned char *b = t->abjad_blocks.data + (size_t)block_idx * 12u;
    uint32_t first = fold_read_u32(b, 0);
    uint32_t idx = fold_read_u32(b, 8) + (cp - first);
    const unsigned char *p = t->abjad_chars.data + (size_t)idx * 24u;
    *out = (fold_abjad_char){
        .role = fold_read_u32(p, 0),
        .value = {fold_read_u32(p, 4), fold_read_u32(p, 8), fold_read_u32(p, 12)},
        .soft = fold_read_u32(p, 16),
        .geresh = fold_read_u32(p, 20),
    };
    return true;
}

fold_str fold_internal_abjad_const(const fold_tables *t, uint32_t idx) {
    if (idx >= 14u) {
        return 0;
    }
    return fold_read_u32(t->abjad_consts.data, (size_t)idx * 4u);
}

/* Complete 32-scalar pages in the built-in tables name their block directly. */
static bool brahmic_block(const fold_tables *t, uint32_t cp, uint32_t *index) {
    uint32_t page = cp / 32u;
    if (t == &default_tables && page < sizeof brahmic_pages / sizeof *brahmic_pages && brahmic_pages[page] != 0) {
        *index = brahmic_pages[page] - 1u;
        return true;
    }
    return bsearch_range(&t->brahmic_blocks, cp, index);
}

bool fold_internal_brahmic_char_ex(const fold_tables *t, uint32_t cp, fold_brahmic_char *out,
                                   fold_brahmic_reading *out_reading, uint32_t *out_script_id) {
    uint32_t block_idx = 0;
    if (!brahmic_block(t, cp, &block_idx)) {
        return false;
    }
    const unsigned char *b = t->brahmic_blocks.data + (size_t)block_idx * 16u;
    uint32_t first = fold_read_u32(b, 0);
    uint32_t idx = fold_read_u32(b, 8) + (cp - first);
    uint32_t meta = fold_read_u32(b, 12);
    if (out != NULL) {
        const unsigned char *p = t->brahmic_chars.data + (size_t)idx * 20u;
        *out = (fold_brahmic_char){
            .role = fold_read_u32(p, 0),
            .inherent = fold_read_u32(p, 4),
            .roman = fold_read_u32(p, 8),
            .alt = fold_read_u32(p, 12),
            .nukta = fold_read_u32(p, 16),
        };
    }
    if (out_reading != NULL) {
        *out_reading = (fold_brahmic_reading)(meta & 0xFFu);
    }
    if (out_script_id != NULL) {
        *out_script_id = meta >> 8;
    }
    return true;
}

bool fold_internal_brahmic_char(const fold_tables *t, uint32_t cp, fold_brahmic_char *out,
                                fold_brahmic_reading *out_reading) {
    return fold_internal_brahmic_char_ex(t, cp, out, out_reading, NULL);
}

uint32_t fold_internal_brahmic_script_id(const fold_tables *t, uint32_t cp) {
    uint32_t block_idx = 0;
    if (!brahmic_block(t, cp, &block_idx)) {
        return 0;
    }
    const unsigned char *b = t->brahmic_blocks.data + (size_t)block_idx * 16u;
    return fold_read_u32(b, 12) >> 8;
}

bool fold_internal_brahmic_pair(const fold_tables *t, const fold_section *sec, uint32_t first, uint32_t second,
                                fold_str *out_roman) {
    (void)t;
    uint32_t idx = 0;
    if (sec->count == 0 || first < fold_read_u32(sec->data, 0) ||
        first > fold_read_u32(sec->data, (size_t)(sec->count - 1u) * 12u) ||
        !bsearch_pair_key(sec, 0, sec->count, first, second, &idx)) {
        return false;
    }
    *out_roman = fold_read_u32(sec->data, (size_t)idx * 12u + 8u);
    return true;
}

static fold_alpha_range rule_range(const fold_tables *t, uint32_t id) {
    const unsigned char *p = t->rule_directory.data + (size_t)id * 8u;
    return (fold_alpha_range){.begin = fold_read_u32(p, 0), .count = fold_read_u32(p, 4)};
}

static bool rule_bit(const letter_index *index, uint32_t key) {
    uint32_t bit = key - index->first;
    return bit < index->count && (rule_bits[index->start + bit / 64u] & (UINT64_C(1) << (bit % 64u))) != 0;
}

static bool rule_record(const fold_tables *t, uint32_t id, uint32_t first, uint32_t second) {
    fold_alpha_range range = rule_range(t, id);
    uint32_t idx = 0;
    const unsigned char *rows = t->rules.data + (size_t)range.begin * 8u;
    if (range.count == 0 || first < fold_read_u32(rows, 0) ||
        first > fold_read_u32(rows, (size_t)(range.count - 1) * 8u)) {
        return false;
    }
    return bsearch_pair_key(&t->rules, range.begin, range.count, first, second, &idx);
}

const uint32_t *fold_internal_prefixes(const fold_tables *t, fold_rule_sequence list) {
    return t == &default_tables ? sequence_prefixes[(unsigned)list - FOLD_RULE_FIRST_SEQUENCE] : NULL;
}

bool fold_internal_rule_pair(const fold_tables *t, fold_rule_pairs pairs, uint32_t first, uint32_t second) {
    /* In an indexed pair the two letters belong to the same 128-scalar block. */
    if (t == &default_tables && rule_index[pairs].count != 0) {
        return first <= 0x10FFFFu && (first >> 7) == (second >> 7) &&
               rule_bit(&rule_index[pairs], (first << 7) | (second & 127u));
    }
    return rule_record(t, (uint32_t)pairs, first, second);
}

static bool rule_value(const fold_tables *t, uint32_t id, uint32_t cp, uint32_t *out) {
    fold_alpha_range range = rule_range(t, id);
    const unsigned char *rows = t->rules.data + (size_t)range.begin * 8u;
    uint32_t lo = 0;
    uint32_t hi = range.count;
    if (t == &default_tables && rule_index[id].count != 0) {
        uint32_t index = letter_row(&rule_index[id], cp);
        if (index == 0) {
            return false;
        }
        *out = fold_read_u32(rows, (index - 1u) * 8u + 4u);
        return true;
    }
    if (hi == 0 || cp < fold_read_u32(rows, 0) || cp > fold_read_u32(rows, (size_t)(hi - 1) * 8u)) {
        return false;
    }
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (fold_read_u32(rows, (size_t)mid * 8u) < cp) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo >= range.count || fold_read_u32(rows, (size_t)lo * 8u) != cp) {
        return false;
    }
    *out = fold_read_u32(rows, (size_t)lo * 8u + 4u);
    return true;
}

bool fold_internal_rule_has(const fold_tables *t, fold_rule_set set, uint32_t cp) {
    if (t == &default_tables && rule_index[set].count != 0) {
        return rule_bit(&rule_index[set], cp);
    }
    uint32_t value = 0;
    return rule_value(t, (uint32_t)set, cp, &value) && value == 0u;
}

/* The letter read in place of cp, or 0. */
uint32_t fold_internal_rule_letter(const fold_tables *t, fold_rule_letters letters, uint32_t cp) {
    uint32_t letter = 0;
    return rule_value(t, (uint32_t)letters, cp, &letter) ? letter : 0u;
}

bool fold_internal_rule_spelling(const fold_tables *t, fold_rule_spelling spellings, uint32_t cp, fold_str *out) {
    return rule_value(t, (uint32_t)spellings, cp, out);
}
