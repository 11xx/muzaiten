#ifndef FOLD_INTERNAL_H
#define FOLD_INTERNAL_H

#include "fold.h"
#include "fold_rule_names.h"

#include <stdalign.h>
#ifndef FOLD_FREESTANDING
#include <assert.h>
#include <string.h>
#else
#ifndef static_assert
#define static_assert _Static_assert
#endif
#ifndef assert
#define assert(cond) ((void)0)
#endif
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);
#endif

enum {
    FOLD_PIPELINE_VERSION = 39,
    FOLD_MZFT_VERSION = 7,
    FOLD_NFC_PAGE_SIZE = 128,
    FOLD_NFC_CHECK = 256,
    FOLD_UNSPACED_BIT = 512,
    FOLD_CLUSTER_SHIFT = 10,
    FOLD_MAX_SEGMENTS = 128,
    FOLD_MAX_PINYIN_VARIANTS = 64,
    FOLD_MAX_JA_VARIANTS = 8,
    FOLD_STYLE_ARRAY_LEN = 32,
};

/* Readings per script handler, and the one that spells Han by pinyin. */
enum {
    FOLD_MAX_STYLES = 8,
    FOLD_LATIN_CHOICES = 6,
    FOLD_LATIN_SUBSETS = 7,
    FOLD_LATIN_OPTIONS = (1 << FOLD_LATIN_CHOICES) - 2 + FOLD_LATIN_SUBSETS,
    FOLD_MAX_WORD_LENGTH = 63, /* Letters in a dictionary word, so that a set of lengths fits 64 bits. */
    FOLD_HAN_PINYIN_STYLE = 3,
    FOLD_HAN_WADE_GILES_STYLE = 4,
    FOLD_HAN_JYUTPING_STYLE = 5,
    FOLD_HAN_HONG_KONG_STYLE = 6,
    FOLD_HAN_HOKKIEN_STYLE = 7,
    FOLD_HAN_LOCAL_STYLE = 8,
    FOLD_HAN_EXTRA_COUNT = FOLD_HAN_LOCAL_STYLE - FOLD_HAN_PINYIN_STYLE,
    FOLD_HAN_EXTRA_OPTION = FOLD_HAN_PINYIN_STYLE + FOLD_MAX_PINYIN_VARIANTS,
    FOLD_HAN_OPTIONS = FOLD_HAN_EXTRA_OPTION + FOLD_HAN_EXTRA_COUNT,
    FOLD_CONVENTION_EXPANSION = 2,
};

#define FOLD_JA_KANJI_STANDALONE_BIT UINT32_C(0x80000000)
#define FOLD_JA_KANJI_CP_MASK UINT32_C(0x7FFFFFFF)

/* Hangul jamo payload: 1 + kind * stride + index (kind 0 initial, 1 vowel, 2 final), or the archaic marker. */
enum {
    FOLD_JAMO_KIND_STRIDE = 32,
    FOLD_JAMO_INITIAL_COUNT = 19,
    FOLD_JAMO_VOWEL_COUNT = 21,
    FOLD_JAMO_FINAL_COUNT = 28,
    FOLD_JAMO_KIND_FINAL = 2,
    FOLD_JAMO_ARCHAIC = 127,
};

typedef enum fold_kind {
    FOLD_KIND_KEEP = 0,
    FOLD_KIND_CHAR = 1,
    FOLD_KIND_POOL = 2,
    FOLD_KIND_DROP = 3,
    FOLD_KIND_SCRIPT = 4,
    FOLD_KIND_EXPAND = 5,
} fold_kind;

typedef enum fold_script {
    FOLD_SCRIPT_NONE = 0,
    FOLD_SCRIPT_INHERITED = 1,
    FOLD_SCRIPT_LATIN = 2,
    FOLD_SCRIPT_LATIN_ALT = 3,
    FOLD_SCRIPT_GREEK = 4,
    FOLD_SCRIPT_CYRILLIC = 5,
    FOLD_SCRIPT_CYRILLIC_UK = 6,
    FOLD_SCRIPT_CYRILLIC_BE = 7,
    FOLD_SCRIPT_CYRILLIC_SR = 8,
    FOLD_SCRIPT_ARMENIAN = 9,
    FOLD_SCRIPT_GEORGIAN = 10,
    FOLD_SCRIPT_HEBREW = 11,
    FOLD_SCRIPT_ARABIC = 12,
    FOLD_SCRIPT_SYRIAC = 13,
    FOLD_SCRIPT_THAANA = 14,
    FOLD_SCRIPT_BRAHMIC = 15,
    FOLD_SCRIPT_THAI = 16,
    FOLD_SCRIPT_LAO = 17,
    FOLD_SCRIPT_TIBETAN = 18,
    FOLD_SCRIPT_KANA = 19,
    FOLD_SCRIPT_HAN = 20,
    FOLD_SCRIPT_HANGUL = 21,
    FOLD_SCRIPT_ARABIC_FA = 22,
    FOLD_SCRIPT_LATIN_VI = 23, /* A letter of Vietnamese */
    FOLD_SCRIPT_LATIN_VI_ALT = 24, /* A letter of Vietnamese that a convention of another language respells */
} fold_script;

enum {
    FOLD_SCRIPT_COUNT = FOLD_SCRIPT_LATIN_VI_ALT + 1,
};

/* Each script owns a byte. Independent choices take the next fields. Only the words in use travel with an edge. */
enum {
    FOLD_STYLE_HAN_REGION = FOLD_SCRIPT_COUNT,
    FOLD_STYLE_HAN_SPELLING,
    FOLD_STYLE_FIELDS,
    FOLD_STYLE_WORDS = (FOLD_STYLE_FIELDS + 7) / 8,
};
static_assert(FOLD_STYLE_WORDS <= sizeof(fold_style_set) / sizeof(uint64_t), "token styles exceed public storage");
static_assert((int)FOLD_PRESENT_STYLES <= (int)FOLD_MAX_STYLES, "script reading exceeds style capacity");
static_assert(FOLD_MAX_STYLES == 8 && FOLD_HAN_EXTRA_COUNT <= FOLD_MAX_STYLES, "style exceeds one field");

typedef struct fold_edge_styles {
    uint64_t bits[FOLD_STYLE_WORDS];
} fold_edge_styles;

static inline void fold_internal_limit_style(fold_edge_styles *styles, unsigned group, unsigned style) {
    unsigned shift = group % 8u * FOLD_MAX_STYLES;
    styles->bits[group / 8u] &= ~(UINT64_C(0xFF) << shift) | (UINT64_C(1) << style) << shift;
}

typedef enum fold_kana_kind {
    FOLD_KANA_NONE = 0,
    FOLD_KANA_SYLLABLE = 1,
    FOLD_KANA_MORAIC = 2,
    FOLD_KANA_SMALL = 3,
    FOLD_KANA_SOKUON = 4,
    FOLD_KANA_LONG = 5,
    FOLD_KANA_ITERATION = 6,
    FOLD_KANA_VOICED_ITERATION = 7,
    FOLD_KANA_DAKUTEN = 8,
    FOLD_KANA_HANDAKUTEN = 9,
} fold_kana_kind;

typedef enum fold_greek_pair_kind {
    FOLD_GREEK_PAIR_PLAIN = 0,
    FOLD_GREEK_PAIR_INITIAL = 1,
    FOLD_GREEK_PAIR_VOICING = 2,
    FOLD_GREEK_PAIR_EDGE = 3,
    FOLD_GREEK_PAIR_CUSTOMARY = 4,
} fold_greek_pair_kind;

typedef enum fold_thai_role {
    FOLD_THAI_NONE = 0,
    FOLD_THAI_CONSONANT = 1,
    FOLD_THAI_PRE = 2,
    FOLD_THAI_ABOVE = 3,
    FOLD_THAI_POST = 4,
    FOLD_THAI_TONE = 5,
    FOLD_THAI_SILENCER = 6,
    FOLD_THAI_REPEAT = 7,
    FOLD_THAI_LETTER = 8,
    FOLD_THAI_CLUSTER = 9,
    FOLD_THAI_SPACE = 10,
} fold_thai_role;

typedef enum fold_thai_vowel {
    FOLD_THAI_VOWEL_A = 0,
    FOLD_THAI_VOWEL_I = 1,
    FOLD_THAI_VOWEL_II = 2,
    FOLD_THAI_VOWEL_UE = 3,
    FOLD_THAI_VOWEL_UEE = 4,
    FOLD_THAI_VOWEL_U = 5,
    FOLD_THAI_VOWEL_UU = 6,
    FOLD_THAI_VOWEL_E = 7,
    FOLD_THAI_VOWEL_AE = 8,
    FOLD_THAI_VOWEL_O = 9,
    FOLD_THAI_VOWEL_OO = 10,
    FOLD_THAI_VOWEL_IA = 11,
    FOLD_THAI_VOWEL_UEA = 12,
    FOLD_THAI_VOWEL_UA = 13,
    FOLD_THAI_VOWEL_OE = 14,
    FOLD_THAI_VOWEL_OEI = 15,
    FOLD_THAI_VOWEL_AI = 16,
    FOLD_THAI_VOWEL_AO = 17,
    FOLD_THAI_VOWEL_AM = 18,
    FOLD_THAI_VOWEL_IMPLICIT_A = 19,
    FOLD_THAI_VOWEL_IMPLICIT_O = 20,
    FOLD_THAI_VOWEL_RUE = 21,
    FOLD_THAI_VOWEL_LUE = 22,
    FOLD_THAI_VOWEL_RI = 23,
} fold_thai_vowel;

enum {
    FOLD_THAI_VOWEL_COUNT = FOLD_THAI_VOWEL_RI + 1,
};

typedef enum fold_tibetan_role {
    FOLD_TIBETAN_NONE = 0,
    FOLD_TIBETAN_BASE = 1,
    FOLD_TIBETAN_SUBJOINED = 2,
    FOLD_TIBETAN_VOWEL = 3,
    FOLD_TIBETAN_CODA = 4,
    FOLD_TIBETAN_TSHEG = 5,
} fold_tibetan_role;

typedef enum fold_abjad_role {
    FOLD_ABJAD_NONE = 0,
    FOLD_ABJAD_CONSONANT = 1,
    FOLD_ABJAD_ALEF = 2,
    FOLD_ABJAD_AIN = 3,
    FOLD_ABJAD_WAW = 4,
    FOLD_ABJAD_YEH = 5,
    FOLD_ABJAD_MAKSURA = 6,
    FOLD_ABJAD_MARBUTA = 7,
    FOLD_ABJAD_HAMZA = 8,
    FOLD_ABJAD_VOWEL_LETTER = 9,
    FOLD_ABJAD_HE = 10,
    FOLD_ABJAD_SHIN = 11,
    FOLD_ABJAD_VOWEL = 12,
    FOLD_ABJAD_SHADDA = 13,
    FOLD_ABJAD_SUKUN = 14,
    FOLD_ABJAD_DAGESH = 15,
    FOLD_ABJAD_SHIN_DOT = 16,
    FOLD_ABJAD_SIN_DOT = 17,
    FOLD_ABJAD_RAFE = 18,
    FOLD_ABJAD_GERESH = 19,
    FOLD_ABJAD_SHEVA = 20,
} fold_abjad_role;

typedef enum fold_brahmic_role {
    FOLD_BRAHMIC_NONE = 0,
    FOLD_BRAHMIC_CONSONANT = 1,
    FOLD_BRAHMIC_VOWEL = 2,
    FOLD_BRAHMIC_SIGN = 3,
    FOLD_BRAHMIC_VIRAMA = 4,
    FOLD_BRAHMIC_ANUSVARA = 5,
    FOLD_BRAHMIC_CANDRABINDU = 6,
    FOLD_BRAHMIC_VISARGA = 7,
    FOLD_BRAHMIC_NUKTA = 8,
    FOLD_BRAHMIC_MEDIAL = 9,
    FOLD_BRAHMIC_FINAL = 10,
    FOLD_BRAHMIC_GEMINATE = 11,
    FOLD_BRAHMIC_SILENCER = 12,
    FOLD_BRAHMIC_SHIFTER = 13,
    FOLD_BRAHMIC_PRE_SIGN = 14,
} fold_brahmic_role;

typedef enum fold_ja_verb_class {
    FOLD_JA_VERB_RAW = 0,
    FOLD_JA_VERB_V5K = 1,
    FOLD_JA_VERB_V5G = 2,
    FOLD_JA_VERB_V5S = 3,
    FOLD_JA_VERB_V5T = 4,
    FOLD_JA_VERB_V5N = 5,
    FOLD_JA_VERB_V5B = 6,
    FOLD_JA_VERB_V5M = 7,
    FOLD_JA_VERB_V5R = 8,
    FOLD_JA_VERB_V5U = 9,
    FOLD_JA_VERB_V1 = 10,
    FOLD_JA_VERB_ADJI = 11,
    FOLD_JA_VERB_V5K_S = 12,
} fold_ja_verb_class;

typedef enum fold_cext_kind {
    FOLD_CEXT_NONE = 0,
    FOLD_CEXT_EXTEND = 1,
    FOLD_CEXT_LINKER = 2,
} fold_cext_kind;

typedef enum fold_brahmic_reading {
    FOLD_BRAHMIC_PLAIN = 0,
    FOLD_BRAHMIC_NORTH = 1,
    FOLD_BRAHMIC_BENGALI = 2,
    FOLD_BRAHMIC_SOUTH = 3,
    FOLD_BRAHMIC_KHMER = 4,
} fold_brahmic_reading;

/* Packed UTF-8 pool reference: (byte_offset << 8) | byte_length. */
typedef uint32_t fold_str;

typedef struct fold_str_view {
    const char *data;
    size_t len;
} fold_str_view;

typedef struct fold_word {
    fold_str key;
    fold_str value;
    fold_str alternate;
} fold_word;
static_assert(sizeof(fold_word) == 12, "fold_word must be 12 bytes");

typedef struct fold_ja_okurigana {
    fold_str stem;
    fold_str okurigana;
    fold_str reading;
    fold_str alternate;
    uint32_t verb_class;
} fold_ja_okurigana;
static_assert(sizeof(fold_ja_okurigana) == 20, "fold_ja_okurigana must be 20 bytes");

typedef struct fold_ja_kanji {
    uint32_t cp;
    fold_str reading;
    fold_str alternate;
    fold_str on_reading;
} fold_ja_kanji;
static_assert(sizeof(fold_ja_kanji) == 16, "fold_ja_kanji must be 16 bytes");

typedef struct fold_alpha_range {
    uint32_t begin;
    uint32_t count;
} fold_alpha_range;

typedef struct fold_alpha_rule {
    uint32_t first;
    uint32_t second;
    fold_str initial;
    fold_str medial;
} fold_alpha_rule;

typedef struct fold_cyrillic_style {
    fold_alpha_range map;
    fold_alpha_range uk;
    fold_alpha_range be;
    fold_alpha_range sr;
} fold_cyrillic_style;

typedef struct fold_kana_info {
    uint32_t kind;
    fold_str wapuro;
    fold_str hepburn;
    fold_str consonant;
    fold_str combine;
    uint32_t vowel;
    uint32_t voiced;
    uint32_t semivoiced;
    uint32_t hira;
} fold_kana_info;

typedef struct fold_hangul_surname {
    fold_str key;
    fold_str syllables[2];
} fold_hangul_surname;

typedef struct fold_han_reading_list {
    uint32_t cp;
    uint32_t offset;
    uint32_t count;
} fold_han_reading_list;

typedef struct fold_greek_pair {
    uint32_t first;
    uint32_t second;
    fold_str a;
    fold_str b;
    uint32_t kind;
} fold_greek_pair;

typedef struct fold_greek_style {
    fold_str letter[25];
    uint32_t pair_first;
    uint32_t pair_count;
    fold_str front_gamma;
} fold_greek_style;

typedef struct fold_thai_char {
    uint32_t role;
    uint32_t vowel;
    uint32_t thai;
    fold_str initial[2];
    fold_str final[2];
} fold_thai_char;

typedef struct fold_tibetan_char {
    uint32_t role;
    fold_str roman;
} fold_tibetan_char;

typedef struct fold_abjad_char {
    uint32_t role;
    fold_str value[3];
    fold_str soft;
    fold_str geresh;
} fold_abjad_char;

typedef struct fold_brahmic_char {
    uint32_t role;
    uint32_t inherent;
    fold_str roman;
    fold_str alt;
    fold_str nukta;
} fold_brahmic_char;

typedef struct fold_section {
    const unsigned char *data;
    uint32_t count;
    uint32_t rec_size;
} fold_section;

struct fold_tables {
    uint32_t data_digest;
    uint32_t profile_flags;
    uint32_t chinese_longest;
    uint32_t japanese_word_longest;
    uint32_t japanese_name_longest;
    uint32_t japanese_oku_stem_longest;
    uint32_t thai_longest;
    uint32_t japanese_counter_longest;
    uint32_t abjad_word_longest;
    uint32_t rule_names_digest;
    fold_alpha_range armenian_eastern;
    fold_alpha_range armenian_western;
    fold_alpha_range latin_styles[2];
    const unsigned char *pool;
    uint32_t pool_size;
    fold_section bmp;
    fold_section astral;
    fold_section astral_han;
    fold_section decomp;
    fold_section kana;
    fold_section hangul;
    fold_section hangul_surnames;
    fold_section hangul_given;
    fold_section han_pinyin_bmp;
    fold_section han_pinyin_astral;
    fold_section han_reading_lists;
    fold_section han_reading_ids;
    fold_section pinyin;
    fold_section ja_words;
    fold_section ja_names;
    fold_section ja_okurigana;
    fold_section ja_kanji;
    fold_section ja_variants;
    fold_section ja_counters;
    fold_section zh_words;
    fold_section greek_styles;
    fold_section greek_pairs;
    fold_section tibetan;
    fold_section abjad_blocks;
    fold_section abjad_chars;
    fold_section abjad_consts;
    fold_section abjad_words;
    fold_section brahmic_blocks;
    fold_section brahmic_chars;
    fold_section brahmic_merges;
    fold_section brahmic_clusters;
    fold_section thai_chars;
    fold_section lao_chars;
    fold_section thai_words;
    fold_section thai_vowels;
    fold_section alpha_rules;
    fold_section cyrillic_styles;
    fold_section cyrillic_words;
    fold_section nfc_index;
    fold_section nfc_checks;
    fold_section cdec;
    fold_section cdcp;
    fold_section ccmp;
    fold_section conventions;
    fold_section rule_directory;
    fold_section rules;
};

static inline fold_kind fold_kind_of(uint32_t entry) {
    return (fold_kind)(entry & 7u);
}

static inline fold_script fold_script_of(uint32_t entry) {
    return (fold_script)((entry >> 3) & 31u);
}

static inline bool fold_has_decomp(uint32_t entry) {
    return ((entry >> 8) & 1u) != 0u;
}

static inline uint32_t fold_length_of(uint32_t entry) {
    return (entry >> 9) & 63u;
}

static inline uint32_t fold_payload_of(uint32_t entry) {
    return entry >> 15;
}

static inline fold_script fold_family_of(fold_script s) {
    if (s == FOLD_SCRIPT_CYRILLIC_UK || s == FOLD_SCRIPT_CYRILLIC_BE || s == FOLD_SCRIPT_CYRILLIC_SR) {
        return FOLD_SCRIPT_CYRILLIC;
    }
    if (s == FOLD_SCRIPT_ARABIC_FA) {
        return FOLD_SCRIPT_ARABIC;
    }
    if (s == FOLD_SCRIPT_LATIN_VI) {
        return FOLD_SCRIPT_LATIN;
    }
    if (s == FOLD_SCRIPT_LATIN_VI_ALT) {
        return FOLD_SCRIPT_LATIN_ALT;
    }
    return s;
}

static inline uint32_t fold_mask_of(fold_script s) {
    return UINT32_C(1) << (unsigned)s;
}

static inline uint16_t fold_read_u16(const unsigned char *p, size_t byte_off) {
    return (uint16_t)((uint16_t)p[byte_off] | ((uint16_t)p[byte_off + 1] << 8));
}

static inline uint32_t fold_read_u32(const unsigned char *p, size_t byte_off) {
    return (uint32_t)p[byte_off] | ((uint32_t)p[byte_off + 1] << 8) | ((uint32_t)p[byte_off + 2] << 16) |
           ((uint32_t)p[byte_off + 3] << 24);
}

static inline fold_str_view fold_pool_view(const fold_tables *t, fold_str s) {
    uint32_t off = s >> 8;
    uint32_t len = s & 0xFFu;
    fold_str_view v = {
        .data = len > 0 ? (const char *)(t->pool + off) : "",
        .len = len,
    };
    return v;
}

static inline fold_str_view fold_pool_slice(const fold_tables *t, uint32_t off, uint32_t len) {
    fold_str_view v = {
        .data = len > 0 ? (const char *)(t->pool + off) : "",
        .len = len,
    };
    return v;
}

typedef struct fold_unit {
    uint32_t cp;
    uint32_t entry;
    uint32_t src;
} fold_unit;

/* A place in the output: bytes of text and entries of the source index. */
typedef struct fold_out_mark {
    size_t text;
    size_t index;
} fold_out_mark;

typedef struct fold_out {
    const fold_allocator *alloc;
    char *text;
    size_t len;
    size_t cap;
    uint32_t *src_index;
    size_t idx_len;
    size_t idx_cap;
    bool with_index;
    bool hebrew_variant; /* A common reading encountered a second spelling. */
    fold_convention_set conventions;
    fold_status status;
} fold_out;

/* Spellings of a short name that stay fixed while the choice bits change. */
typedef struct fold_name_part {
    uint32_t cp;
    fold_str customary;
    fold_str other;
    bool mix;
    bool varies;
    bool has_other;
} fold_name_part;

typedef struct fold_name {
    fold_name_part parts[4];
    size_t count;
} fold_name;

/* The plain spelling of a Tibetan syllable is the input to each spoken style. */
typedef struct fold_plain_syllable {
    uint32_t src;
    uint32_t single; /* Base of an unmarked single letter, or zero. */
    uint8_t begin;
    uint8_t end;
    bool coda;
} fold_plain_syllable;

typedef struct fold_plain_run {
    uint32_t src;
    size_t length;
    size_t count;
    fold_plain_syllable syllables[16];
    char text[96];
    uint32_t index[96];
} fold_plain_run;

/* One call owns the input positions and the tables that give the cached spellings their meaning. */
typedef struct fold_readings {
    fold_name name;
    size_t length;
    struct thai_letter *thai;
    fold_unit *units;
    size_t count;
    size_t begin;
    size_t end;
    fold_script family;
    fold_unit local[32];
    fold_plain_run plain;
} fold_readings;

/* The caller's conventions, and which of them each script style stands for. */
typedef struct fold_selection {
    fold_convention_set conventions;
    fold_convention_set styles[FOLD_SCRIPT_COUNT][FOLD_PRESENT_STYLES];
    uint16_t han_extra[FOLD_HAN_EXTRA_COUNT]; /* One convention ID plus one per additional Han spelling. */
    uint8_t latin_ids[FOLD_LATIN_CHOICES];
    uint8_t latin_extra;
    fold_readings *readings;
    uint32_t cyrillic_hint;
    uint32_t cyrillic_companion;
    bool cyrillic_mixed;
    bool cyrillic_national_only;
} fold_selection;

/* Which choices a plan offers. Runs read under one kind are not shared with another. */
typedef enum fold_plan_kind {
    FOLD_PLAN_NONE = 0,
    FOLD_PLAN_CHINESE = 1,
    FOLD_PLAN_CHINESE_TIED = 2,
    FOLD_PLAN_JAPANESE = 3,
    FOLD_PLAN_WORD_EDGES = 4,
} fold_plan_kind;

typedef struct fold_pinyin_plan {
    const fold_allocator *alloc;
    fold_plan_kind kind;
    uint32_t *radices;
    size_t radices_len;
    size_t radices_cap;
    uint32_t *primary_radices;
    size_t primary_cap;
    uint32_t *runs;
    size_t runs_cap;
    uint32_t *source_runs;
    size_t source_runs_len;
    uint8_t *choices;
    size_t choice_stride;
    size_t choice_count;
    size_t choice_cap;
    uint64_t product;
    size_t cursor;
    bool counting;
    bool capped;
    bool expand_tied;
    bool has_tied_span;
    fold_status status;
} fold_pinyin_plan;

typedef struct fold_graph_node {
    uint32_t cut;
    uint32_t rank;
    uint32_t first_edge; /* Edges count from one here. */
    uint32_t last_edge;
    uint32_t first_into; /* The first edge that ends here. */
    bool inner; /* Lies inside a spelling, so another that begins alike may use it. */
    bool after_break; /* A break was written between the words before and after it. */
} fold_graph_node;

typedef struct fold_graph_edge {
    fold_token token; /* from and to are nodes, begin and end composed scalars; kind 0 is a removed edge. */
    uint32_t next; /* The next edge from the same node. */
    fold_edge_styles styles;
} fold_graph_edge;

/* Per-graph scratch for one short run. Only input-dependent facts can be shared by the spelling passes. */
enum { FOLD_HAN_CACHE_CAP = 16 };
typedef struct fold_han_cache {
    size_t n;
    uint32_t cps[FOLD_HAN_CACHE_CAP];
    char keys[4 * FOLD_HAN_CACHE_CAP];
    size_t offsets[FOLD_HAN_CACHE_CAP + 1];
    uint64_t lengths[FOLD_HAN_CACHE_CAP];
    uint32_t tags[FOLD_HAN_CACHE_CAP];
    fold_word words[FOLD_HAN_CACHE_CAP];
    bool japanese;
} fold_han_cache;

/* First storage for a graph, so that a short text needs no allocation for it. */
typedef struct fold_graph_space {
    uint32_t cuts[48];
    fold_graph_node nodes[32];
    fold_graph_edge edges[32];
    char text[256];
    fold_han_cache han;
} fold_graph_space;

/* Sets of one size, each stored once and numbered from one (fold_sets.c). */
typedef struct fold_set_pool {
    void *sets;
    size_t count;
    size_t capacity;
    uint32_t *slots; /* Numbers of sets by their hash, once there are too many to look through. 0 is free. */
    size_t slot_capacity; /* A power of two, or 0. */
} fold_set_pool;

/* The words of a text and their spellings, being collected (fold_graph.c). */
typedef struct fold_graph {
    fold_graph_space *space;
    const fold_tables *tables;
    const fold_allocator *alloc;
    const uint32_t *cps;
    size_t len;
    uint32_t *cuts; /* For each source position, the node there that every reading can use, or 0. */
    fold_graph_node *nodes;
    size_t node_count;
    size_t node_capacity;
    fold_graph_edge *edges;
    size_t edge_count;
    size_t edge_capacity;
    char *text;
    size_t text_len;
    size_t text_capacity;
    fold_set_pool conventions;
    uint32_t last_set;
    uint32_t kind; /* Of the reading being added, and the styles it allows. */
    fold_edge_styles styles;
    bool joins;
    bool is_literal; /* A break in the output being added is one that was written, if it is not beside a script
                      * without spaces. The handlers of those scripts divide words themselves. */
    bool own_nodes; /* The words being added depend on each other in a way that their styles do not show. */
    bool complete;
    fold_status status;
    uint32_t part_end; /* Node after the part being read. */
    uint32_t at; /* Node before what was not added yet. */
    uint32_t at_source;
    fold_out_mark pending;
    uint32_t run_from; /* The run being read, for the handlers that add its words themselves. */
    uint32_t run_to;
    uint32_t run_source_end;
} fold_graph;

typedef struct fold_ctx {
    const fold_tables *tables;
    const fold_allocator *alloc;
    uint32_t mask;
    uint32_t before;
    fold_pinyin_plan *pinyin;
    size_t variant;
    bool token_spaces;
    const fold_selection *selection;
    fold_han_cache *han; /* Shared by the spaced and joined readings of a run. */
    fold_graph *graph; /* Where to add words with all their choices, or NULL to write one reading. */
} fold_ctx;

/* Whether this reading takes the second spelling at the next place that has two. A run counts only as many places as
 * its readings can combine, and the plan is marked capped at the first place beyond them. */
static inline bool fold_internal_word_alternate(const fold_ctx *ctx) {
    fold_pinyin_plan *plan = ctx->pinyin;
    if (plan == NULL || plan->kind != FOLD_PLAN_NONE) {
        return false;
    }
    if ((1u << plan->cursor) >= FOLD_MAX_SEGMENTS) {
        plan->capped = true;
        return false;
    }
    return ((ctx->variant >> plan->cursor++) & 1u) != 0u;
}

/* Runs of one text that were already read, for the readings that share them (fold_runs.c). */
typedef struct fold_run fold_run;

typedef struct fold_runs {
    const fold_allocator *alloc;
    size_t text_len;
    uint32_t *first; /* For each source position, the newest run that starts there, plus one. */
    fold_run *items;
    size_t count;
    size_t capacity;
    char *bytes;
    size_t bytes_len;
    size_t bytes_capacity;
    uint32_t *index;
    size_t index_len;
    size_t index_capacity;
} fold_runs;

/* Everything a run's output depends on besides the text itself. */
typedef struct fold_run_key {
    size_t begin;
    int style;
    bool japanese;
    char preceding; /* The last byte written before the run, or 0. */
    uint8_t word_start; /* The first binary choice plus one, or zero for an ordinary plan. */
    fold_pinyin_plan *plan;
    size_t variant;
} fold_run_key;

void fold_internal_runs_init(fold_runs *runs, const fold_allocator *alloc, size_t text_len);
void fold_internal_runs_deinit(fold_runs *runs);
bool fold_internal_runs_copy(const fold_runs *runs, const fold_run_key *key, fold_out *out, size_t *end);
bool fold_internal_runs_add(fold_runs *runs, const fold_run_key *key, size_t choices_len, const fold_out *out,
                            size_t text, size_t index, size_t end);

static inline void fold_internal_conventions_join(fold_convention_set *set, const fold_convention_set *more) {
    for (size_t w = 0; w < sizeof set->bits / sizeof set->bits[0]; w++) {
        set->bits[w] |= more->bits[w];
    }
}

/* Allocator and UTF-8 / UTF-32 helpers (fold_utf.c). */
fold_status fold_internal_resolve_alloc(const fold_allocator *alloc, fold_allocator *out);
void *fold_internal_alloc(const fold_allocator *alloc, size_t size, size_t align);
void *fold_internal_realloc(const fold_allocator *alloc, void *ptr, size_t old_size, size_t new_size, size_t align);
void fold_internal_free(const fold_allocator *alloc, void *ptr, size_t old_size, size_t align);
size_t fold_internal_decode_utf8(const char *src, size_t len, size_t pos, uint32_t *out_cp);
size_t fold_internal_encode_utf8(uint32_t cp, char out[4]);
bool fold_internal_is_unicode_space(uint32_t cp);
bool fold_internal_is_ascii_dropped(unsigned char c);

void fold_internal_out_init(fold_out *out, const fold_allocator *alloc, bool with_index, size_t hint);
void fold_internal_out_deinit(fold_out *out);
bool fold_internal_out_put_cp(fold_out *out, uint32_t cp, uint32_t src);
bool fold_internal_out_put_bytes(fold_out *out, const char *data, size_t len, uint32_t src);
bool fold_internal_out_copy(fold_out *out, const char *text, size_t len, const uint32_t *index, size_t index_len);
static inline bool fold_internal_out_put_str(fold_out *out, const fold_tables *t, fold_str s, uint32_t src) {
    fold_str_view v = fold_pool_view(t, s);
    return fold_internal_out_put_bytes(out, v.data, v.len, src);
}
size_t fold_internal_out_simple(fold_out *out, const fold_tables *t, const uint32_t *cps, size_t i, size_t n,
                                uint32_t *mask);
bool fold_internal_out_put_ascii(fold_out *out, const uint32_t *cps, size_t n, uint32_t src, bool sequential);
uint32_t fold_internal_out_last_ascii(const fold_out *out);
fold_status fold_internal_out_take(fold_out *out, fold_result *res);

/* Table lookup helpers (fold_tables.c). */
fold_status fold_internal_resolve_tables(const fold_tables *tables, const fold_tables **out);
uint32_t fold_internal_astral_entry(const fold_tables *t, uint32_t cp);
static inline uint32_t fold_internal_entry_for(const fold_tables *t, uint32_t cp) {
    return cp < 0x10000u ? fold_read_u32(t->bmp.data, (size_t)cp * 4u) : fold_internal_astral_entry(t, cp);
}

fold_str_view fold_internal_decomp_of(const fold_tables *t, uint32_t cp);
static inline uint32_t fold_internal_properties(const fold_tables *t, uint32_t cp) {
    if (cp > 0x10FFFFu) {
        return 0;
    }
    size_t page = t->nfc_index.data[cp / FOLD_NFC_PAGE_SIZE];
    return fold_read_u16(t->nfc_checks.data, (page * FOLD_NFC_PAGE_SIZE + cp % FOLD_NFC_PAGE_SIZE) * 2u);
}

static inline uint32_t fold_internal_nfc_check(const fold_tables *t, uint32_t cp) {
    return cp < 0x300u ? 0u : fold_internal_properties(t, cp);
}
bool fold_internal_find_rule(const fold_tables *t, fold_alpha_range range, uint32_t first, uint32_t second,
                             fold_alpha_rule *out);
uint32_t fold_internal_first_prefix(const fold_tables *t, const fold_section *sec, const char *prefix, size_t len);
/* The lengths, in letters, of the words in sec that start at letter first of a text, as bits: bit 2 for a word of two.
 * The text's letter i is keys[offsets[i]] up to keys[offsets[i + 1]]. */
uint64_t fold_internal_word_lengths(const fold_tables *t, const fold_section *sec, uint32_t longest, const char *keys,
                                    const size_t *offsets, size_t n, size_t first);
bool fold_internal_find_word(const fold_tables *t, const fold_section *sec, const char *key, size_t key_len,
                             fold_word *out);
/* A regional lookup prefers the Persian and Urdu readings of a spelling. The key needs one spare byte at its end. */
bool fold_internal_find_abjad_word(const fold_tables *t, char *key, size_t key_len, bool regional, fold_word *out);
uint16_t fold_internal_han_pinyin_id(const fold_tables *t, uint32_t cp);
bool fold_internal_han_reading_list(const fold_tables *t, uint32_t cp, fold_han_reading_list *out);
bool fold_internal_ja_kanji(const fold_tables *t, uint32_t cp, fold_ja_kanji *out);
uint32_t fold_internal_ja_variant(const fold_tables *t, uint32_t cp);
bool fold_internal_ja_okurigana_find(const fold_tables *t, const char *stem, size_t stem_len, const char *oku,
                                     size_t oku_len, fold_ja_okurigana *out);
bool fold_internal_ja_okurigana_range(const fold_tables *t, const char *stem, size_t stem_len, uint32_t *out_begin,
                                      uint32_t *out_end);
void fold_internal_ja_okurigana_at(const fold_tables *t, uint32_t idx, fold_ja_okurigana *out);
void fold_internal_kana_info(const fold_tables *t, uint32_t id, fold_kana_info *out);
bool fold_internal_hangul_surname(const fold_tables *t, const char *key, size_t key_len, fold_hangul_surname *out);
void fold_internal_greek_style(const fold_tables *t, uint32_t idx, fold_greek_style *out);
void fold_internal_greek_pair(const fold_tables *t, uint32_t idx, fold_greek_pair *out);
bool fold_internal_cyrillic_letter(const fold_tables *t, fold_alpha_range range, uint32_t cp, bool initial,
                                   fold_str *text);
void fold_internal_cyrillic_style(const fold_tables *t, uint32_t idx, fold_cyrillic_style *out);
void fold_internal_thai_char(const fold_tables *t, bool is_lao, uint32_t offset, fold_thai_char *out);
fold_str_view fold_internal_thai_vowel(const fold_tables *t, uint32_t vowel, uint32_t style);
void fold_internal_tibetan_char(const fold_tables *t, uint32_t offset, fold_tibetan_char *out);
bool fold_internal_abjad_char(const fold_tables *t, uint32_t cp, fold_abjad_char *out);
fold_str fold_internal_abjad_const(const fold_tables *t, uint32_t idx);
bool fold_internal_brahmic_char(const fold_tables *t, uint32_t cp, fold_brahmic_char *out,
                                fold_brahmic_reading *out_reading);
bool fold_internal_brahmic_char_ex(const fold_tables *t, uint32_t cp, fold_brahmic_char *out,
                                   fold_brahmic_reading *out_reading, uint32_t *out_script_id);
uint32_t fold_internal_brahmic_script_id(const fold_tables *t, uint32_t cp);
bool fold_internal_brahmic_pair(const fold_tables *t, const fold_section *sec, uint32_t first, uint32_t second,
                                fold_str *out_roman);
static inline bool fold_internal_is_unspaced(const fold_tables *t, uint32_t cp) {
    return (fold_internal_properties(t, cp) & FOLD_UNSPACED_BIT) != 0u;
}

static inline uint32_t fold_internal_cluster_ext(const fold_tables *t, uint32_t cp) {
    return fold_internal_properties(t, cp) >> FOLD_CLUSTER_SHIFT;
}

bool fold_internal_valid_str(const fold_tables *t, fold_str s);

enum {
    FOLD_MAX_COMBINATIONS = 256, /* Of the spellings of one word, or of a short stretch joined into one. */
    FOLD_MAX_JOINED_RUN = 64, /* Letters of a run that is also one token without its breaks. */
    /* Letters of a stretch of Han or kana that is joined in every reading. A longer Japanese run is joined in one. */
    FOLD_MAX_JOINED_CHOICES = 8,
};

typedef struct fold_text_scan {
    const char *text;
    size_t len;
    size_t pos;
    size_t index; /* Scalars before pos. */
} fold_text_scan;

typedef struct fold_text_word {
    size_t begin;
    size_t end;
    size_t index_begin;
    size_t index_end;
    bool elided; /* An apostrophe between letters ties it to the next word. */
} fold_text_word;

bool fold_internal_is_separator(uint32_t cp);
bool fold_internal_is_break(const fold_tables *t, uint32_t cp);
bool fold_internal_is_break_entry(const fold_tables *t, uint32_t cp, uint32_t entry);
bool fold_internal_is_unspaced_letter(const fold_tables *t, uint32_t cp);
bool fold_internal_next_word(const fold_tables *t, fold_text_scan *scan, fold_text_word *word);

bool fold_internal_merge_key_styles(uint32_t key_kind, fold_style_set *key, uint32_t kind,
                                    const fold_style_set *styles);
fold_status fold_internal_put_styles(const fold_allocator *alloc, fold_set_pool *pool, const fold_style_set *set,
                                     uint32_t *number);
fold_status fold_internal_add_sounds(const fold_tables *t, const fold_allocator *alloc, uint32_t kinds,
                                     fold_token_list *list);
fold_status fold_internal_put_set(const fold_allocator *alloc, fold_set_pool *pool, const void *set, size_t size,
                                  uint32_t *number);
void fold_internal_free_slots(const fold_allocator *alloc, fold_set_pool *pool);
void fold_internal_graph_init(fold_graph *g, fold_graph_space *space, const fold_tables *t, const fold_allocator *alloc,
                              const uint32_t *cps, size_t len);
void fold_internal_graph_deinit(fold_graph *g);
uint32_t fold_internal_graph_node(fold_graph *g, uint32_t cut, uint32_t rank);
uint32_t fold_internal_graph_cut(fold_graph *g, uint32_t cut);
bool fold_internal_graph_words(fold_graph *g, const fold_out *out, fold_out_mark mark, uint32_t from, uint32_t to,
                               uint32_t begin, uint32_t end, uint32_t kind, bool joined);
void fold_internal_graph_silence(fold_graph *g, uint32_t from, uint32_t to, uint32_t begin, uint32_t end);
void fold_internal_graph_glue(fold_graph *g, size_t first_edge, uint32_t node, uint32_t to, char suffix, uint32_t end);
bool fold_internal_is_as_written(const fold_graph *g, const fold_token *token);
bool fold_internal_edges_agree(const fold_edge_styles *a, const fold_edge_styles *b);
void fold_internal_graph_join(fold_graph *g, uint32_t from, uint32_t to, const fold_convention_set *allowed);
void fold_internal_graph_join_run(fold_graph *g, const fold_convention_set *allowed, fold_str_view spelling,
                                  const fold_unit *units, size_t unit_count);

static inline fold_out_mark fold_internal_out_mark(const fold_out *out) {
    return (fold_out_mark){.text = out->len, .index = out->idx_len};
}

/* Naming and choosing conventions (fold_conventions.c). */
bool fold_internal_valid_conventions(const fold_tables *t);
bool fold_internal_valid_options(const fold_options *options);
void fold_internal_select(const fold_tables *t, const fold_options *options, fold_selection *out);
bool fold_internal_selected(const fold_selection *selection, fold_script script, int style);
uint64_t fold_internal_selection_hash(const fold_tables *t, const fold_options *options);

/* Named rule lists from the tables' "rules" (fold_tables.c). */
bool fold_internal_rule_has(const fold_tables *t, fold_rule_set set, uint32_t cp);
const uint32_t *fold_internal_prefixes(const fold_tables *t, fold_rule_sequence list);
bool fold_internal_rule_pair(const fold_tables *t, fold_rule_pairs pairs, uint32_t first, uint32_t second);
uint32_t fold_internal_rule_letter(const fold_tables *t, fold_rule_letters letters, uint32_t cp);
bool fold_internal_rule_spelling(const fold_tables *t, fold_rule_spelling spellings, uint32_t cp, fold_str *out);
static inline uint32_t fold_internal_rule_count(const fold_tables *t, fold_rule_sequence sequences) {
    return fold_read_u32(t->rule_directory.data, (size_t)sequences * 8u + 4u);
}

static inline fold_str_view fold_internal_rule_sequence(const fold_tables *t, fold_rule_sequence sequences,
                                                        uint32_t index) {
    if (index >= fold_internal_rule_count(t, sequences)) {
        return (fold_str_view){.data = "", .len = 0};
    }
    uint32_t first = fold_read_u32(t->rule_directory.data, (size_t)sequences * 8u);
    return fold_pool_view(t, fold_read_u32(t->rules.data, (size_t)(first + index) * 8u));
}

/* Standalone UAX #15 NFC helpers (fold_nfc.c). */
uint32_t fold_internal_combining_class(const fold_tables *t, uint32_t cp);
fold_status fold_internal_compose_cps(const fold_tables *t, const fold_allocator *alloc, const uint32_t *cps,
                                      size_t len, uint32_t **out_cps, uint32_t **out_map, size_t *out_len);

/* A text as composed scalars, with the place of each in the text's own scalars when composing changed any. */
typedef struct fold_decoded {
    uint32_t *cps;
    uint32_t *map;
    size_t len;
    size_t cap;
    uint32_t first[64];
} fold_decoded;

/* A stretch of the text whose words do not depend on the readings chosen elsewhere, between two nodes. */
typedef struct fold_part {
    uint32_t begin;
    uint32_t end;
    uint32_t written_end; /* After the marks that belong to its last character but are not read. */
    uint32_t from;
    uint32_t to;
    uint32_t mask; /* The scripts in it. */
    uint32_t full_mask; /* The scripts in the text. */
    bool written_primary;
    const fold_selection *selection;
} fold_part;

/* Core pass and pinyin plan helpers (fold_core.c). */
fold_status fold_internal_decode(const fold_tables *t, const fold_allocator *alloc, const char *src, size_t src_len,
                                 bool with_index, fold_decoded *out);
void fold_internal_decoded_free(const fold_allocator *alloc, fold_decoded *in);
bool fold_internal_is_han_or_kana(const fold_tables *t, uint32_t cp);
size_t fold_internal_part_end(const fold_tables *t, const uint32_t *cps, size_t len, size_t begin);
/* The conventions that a reading in one style of a script group can use. */
fold_convention_set fold_internal_style_conventions(const fold_selection *selection, fold_script group, int style);
/* Add the words of a part to the graph, read in one style per script. Adds the part's scripts to mask. */
void fold_internal_read_part(const fold_part *part, const uint8_t styles[FOLD_STYLE_ARRAY_LEN], uint32_t *mask,
                             fold_graph *g, fold_out *out);
/* Kana follows Han: both are read in one language at a time. */
fold_script fold_internal_style_group(fold_script family);
void fold_internal_assign_style(uint8_t styles[FOLD_STYLE_ARRAY_LEN], fold_script group, int option, size_t *variant);
bool fold_internal_group_selected(const fold_selection *selection, fold_script group, int option);
void fold_internal_prepare_han(const fold_tables *t, const uint32_t *cps, size_t len, fold_selection *selection);
void fold_internal_prepare_alphabets(const fold_tables *t, const uint32_t *cps, size_t len, uint32_t mask,
                                     fold_selection *selection);
/* Ukrainian without a letter of its own is known by its words. */
void fold_internal_prepare_cyrillic(const fold_tables *t, const uint32_t *cps, size_t len, fold_selection *selection);
bool fold_internal_cyrillic_join(const fold_tables *t, const uint32_t *cps, size_t len, size_t i);
/* A geresh typed as an apostrophe. It changes the Hebrew letter before it, unless it closes a quote that opened before
 * the run of Hebrew that at belongs to. */
bool fold_internal_is_typed_geresh(const fold_tables *t, uint32_t cp);
bool fold_internal_takes_geresh(const fold_tables *t, uint32_t letter, uint32_t mark);
bool fold_internal_after_quote(const fold_tables *t, const uint32_t *cps, size_t at);
void fold_internal_emit_primary(const fold_tables *t, const fold_unit *unit, fold_out *out);
int fold_internal_style_count(fold_script family);
void fold_internal_plan_position(fold_pinyin_plan *plan, uint32_t radix, uint32_t src, uint32_t primary_radix);
uint8_t fold_internal_plan_choice_at(const fold_pinyin_plan *plan, size_t variant, size_t column);
uint8_t fold_internal_plan_choice(const fold_pinyin_plan *plan, size_t variant);
/* Folds text that holds only printable ASCII and white space. Returns false, with nothing written, for any other. */
bool fold_internal_fold_ascii(const fold_allocator *alloc, const char *src, size_t src_len, bool with_index,
                              fold_result *out, fold_status *out_status);
/* Every reading of composed scalars. token_spaces separates syllables the way the token graph does. */
fold_status fold_internal_all_folds_utf32(const fold_tables *t, const fold_allocator *alloc, const uint32_t *cps,
                                          size_t len, const uint32_t *src_map, bool with_index, bool token_spaces,
                                          fold_selection *selection, fold_all_result *out,
                                          fold_census_info *out_census);

/* Script handlers. */
void fold_internal_kana(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_han(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_japanese_run(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_hangul(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_greek(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_cyrillic(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_georgian(const fold_tables *t, const fold_unit *u, size_t n, fold_out *out);
void fold_internal_armenian(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_latin_alt(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_begin_readings(fold_selection *selection, fold_readings *readings, size_t length);
void fold_internal_end_readings(fold_selection *selection, const fold_allocator *alloc);
void fold_internal_clear_thai(const fold_allocator *alloc, fold_readings *readings);
void fold_internal_thai(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
bool fold_internal_brahmic_graph(const fold_part *part, fold_graph *g, fold_out *out);
void fold_internal_brahmic(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_arabic(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_hebrew(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_syriac(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_thaana(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);
void fold_internal_tibetan(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out);

#endif
