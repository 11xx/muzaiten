#include "fold_internal.h"

enum {
    THAI_STACK_CAP = 64,
    THAI_SYL_CAP = 256,
    THAI_CACHE_LIMIT = 2048,
};

enum {
    THAI_CHO_CHANG = 0x0E0A,
    THAI_TO = 0x0E15,
    THAI_THO = 0x0E17,
    THAI_YO = 0x0E22,
    THAI_RO = 0x0E23,
    THAI_RU = 0x0E24,
    THAI_WO = 0x0E27,
    THAI_HO = 0x0E2B,
    THAI_O = 0x0E2D,
    THAI_SARA_A = 0x0E30,
    THAI_SARA_AA = 0x0E32,
    THAI_SARA_AM = 0x0E33,
    THAI_SARA_E = 0x0E40,
    THAI_SARA_AE = 0x0E41,
    THAI_SARA_O = 0x0E42,
    THAI_SARA_AI_M = 0x0E43,
    THAI_SARA_AI_L = 0x0E44,
};

typedef struct thai_letter {
    fold_thai_char ch;
    uint32_t cp;
    uint32_t src;
    uint32_t count; /* Run length after combining marks, on the first letter only. */
    bool repeats;
    bool searched;
    bool pair_known;
    bool cluster;
    uint8_t length;
    fold_word word;
} thai_letter;

typedef struct thai_space_mark {
    bool added;
    size_t text_pos;
    size_t idx_pos;
} thai_space_mark;

typedef struct thai_parser {
    const fold_ctx *ctx;
    thai_letter *letters;
    size_t count;
    uint32_t style;
    bool lao;
    bool geographic;
    bool names;
    bool phrases;
    bool repeats;
    fold_out *out;
    size_t run_start;
    size_t bare_run_begin;
    size_t bare_run_end;
    bool bare_run_closed;
    char syllable[THAI_SYL_CAP];
    size_t syllable_len;
    char last[THAI_SYL_CAP];
    size_t last_len;
    bool joins_next;
} thai_parser;

static fold_thai_role role_at(const thai_parser *p, size_t j) {
    return j < p->count ? (fold_thai_role)p->letters[j].ch.role : FOLD_THAI_NONE;
}

static uint32_t thai_at(const thai_parser *p, size_t j) {
    return j < p->count ? p->letters[j].ch.thai : 0u;
}

static bool is_cluster_pair(const thai_parser *p, size_t first) {
    thai_letter *letter = &p->letters[first];
    if (!letter->pair_known) {
        letter->cluster =
            fold_internal_rule_pair(p->ctx->tables, FOLD_PAIRS_THAI_CLUSTERS, thai_at(p, first), thai_at(p, first + 1));
        letter->pair_known = true;
    }
    return letter->cluster;
}

static fold_str_view vowel_view(const thai_parser *p, uint32_t v) {
    if (p->lao) {
        const fold_tables *t = p->ctx->tables;
        uint32_t choice = 4u * v + (p->phrases ? 3u : p->geographic ? 2u : p->style);
        fold_rule_sequence vowels = FOLD_SEQUENCE_THAI_LAO_VOWELS;
        if (choice < fold_internal_rule_count(t, vowels)) {
            return fold_internal_rule_sequence(t, vowels, choice);
        }
    }
    return fold_internal_thai_vowel(p->ctx->tables, v, p->style);
}

static fold_str_view initial_view(const thai_parser *p, size_t j) {
    fold_str spelling = 0;
    if (!p->lao && (p->names || p->phrases)) {
        fold_rule_spelling rule = p->names ? FOLD_SPELLING_THAI_NAME_INITIALS : FOLD_SPELLING_THAI_PHRASE_INITIALS;
        if (fold_internal_rule_spelling(p->ctx->tables, rule, p->letters[j].cp, &spelling)) {
            return fold_pool_view(p->ctx->tables, spelling);
        }
    }
    if (p->lao && p->phrases &&
        fold_internal_rule_spelling(p->ctx->tables, FOLD_SPELLING_THAI_LAO_PHRASE_INITIALS, p->letters[j].cp,
                                    &spelling)) {
        return fold_pool_view(p->ctx->tables, spelling);
    }
    if (p->geographic &&
        fold_internal_rule_spelling(p->ctx->tables, FOLD_SPELLING_THAI_LAO_MAP_INITIALS, p->letters[j].cp, &spelling)) {
        return fold_pool_view(p->ctx->tables, spelling);
    }
    return fold_pool_view(p->ctx->tables, p->letters[j].ch.initial[p->style]);
}

static fold_str_view final_view(const thai_parser *p, size_t j) {
    fold_str spelling = 0;
    if (p->geographic &&
        fold_internal_rule_spelling(p->ctx->tables, FOLD_SPELLING_THAI_LAO_MAP_FINALS, p->letters[j].cp, &spelling)) {
        return fold_pool_view(p->ctx->tables, spelling);
    }
    return fold_pool_view(p->ctx->tables, p->letters[j].ch.final[p->style]);
}

static bool is_nucleus_mark(const thai_parser *p, size_t j) {
    fold_thai_role r = role_at(p, j);
    return r == FOLD_THAI_ABOVE || r == FOLD_THAI_POST || r == FOLD_THAI_TONE || r == FOLD_THAI_CLUSTER;
}

static bool is_vowel_o(const thai_parser *p, size_t j) {
    if (thai_at(p, j) != THAI_O || role_at(p, j) != FOLD_THAI_CONSONANT || j == 0 ||
        role_at(p, j - 1) != FOLD_THAI_CONSONANT) {
        return false;
    }
    if (is_nucleus_mark(p, j + 1) || thai_at(p, j + 1) == THAI_O) {
        return false;
    }
    return !(thai_at(p, j + 1) == THAI_YO && is_nucleus_mark(p, j + 2));
}

static bool attaches_to_consonant(const thai_parser *p, size_t j) {
    return is_nucleus_mark(p, j) || is_vowel_o(p, j);
}

static size_t silenced_len(const thai_parser *p, size_t j) {
    if (role_at(p, j) != FOLD_THAI_CONSONANT) {
        return 0;
    }
    if (role_at(p, j + 1) == FOLD_THAI_SILENCER) {
        return 2;
    }
    if ((role_at(p, j + 1) == FOLD_THAI_ABOVE || role_at(p, j + 1) == FOLD_THAI_CONSONANT) &&
        role_at(p, j + 2) == FOLD_THAI_SILENCER) {
        return 3;
    }
    return 0;
}

static bool carries_vowel(const thai_parser *p, size_t j, uint32_t pre) {
    if (pre == THAI_SARA_AI_M || pre == THAI_SARA_AI_L) {
        return false;
    }
    size_t k = j + 1;
    bool toned = role_at(p, k) == FOLD_THAI_TONE;
    while (role_at(p, k) == FOLD_THAI_TONE) {
        ++k;
    }
    if (role_at(p, k) == FOLD_THAI_ABOVE) {
        uint32_t sign = p->letters[k].ch.vowel;
        if (pre == THAI_SARA_AE) {
            return sign == FOLD_THAI_VOWEL_O;
        }
        if (pre != THAI_SARA_E) {
            return false;
        }
        return sign == FOLD_THAI_VOWEL_O || sign == FOLD_THAI_VOWEL_I ||
               (sign == FOLD_THAI_VOWEL_II && thai_at(p, k + 1) == THAI_YO) ||
               (sign == FOLD_THAI_VOWEL_UEE && thai_at(p, k + 1) == THAI_O);
    }
    if (role_at(p, k) == FOLD_THAI_POST) {
        return thai_at(p, k) == THAI_SARA_A ||
               (pre == THAI_SARA_E && thai_at(p, k) == THAI_SARA_AA && thai_at(p, k + 1) == THAI_SARA_A);
    }
    if (toned) {
        return true;
    }
    if (role_at(p, k) != FOLD_THAI_CONSONANT || silenced_len(p, k) != 0) {
        return false;
    }
    return k + 1 >= p->count || role_at(p, k + 1) == FOLD_THAI_PRE;
}

static bool is_vowel_wo(const thai_parser *p, size_t j) {
    return thai_at(p, j) == THAI_WO && role_at(p, j) == FOLD_THAI_CONSONANT && !attaches_to_consonant(p, j + 1) &&
           (role_at(p, j + 1) == FOLD_THAI_CONSONANT || j + 1 >= p->count);
}

static bool is_short_vowel(uint32_t v) {
    return v == FOLD_THAI_VOWEL_I || v == FOLD_THAI_VOWEL_UE || v == FOLD_THAI_VOWEL_U;
}

/* Bare consonants from j to the end of their run, or -1 when a vowel sign ends it.
   The run is remembered, so a parse scans each run once. */
static ptrdiff_t bare_tail(thai_parser *p, size_t j) {
    if (j >= p->bare_run_begin && j < p->bare_run_end) {
        return p->bare_run_closed ? (ptrdiff_t)(p->bare_run_end - j) : -1;
    }
    size_t k = j;
    bool closed = true;
    for (; k < p->count; ++k) {
        if (role_at(p, k) == FOLD_THAI_REPEAT || role_at(p, k) == FOLD_THAI_SPACE ||
            role_at(p, k + 1) == FOLD_THAI_SILENCER) {
            break;
        }
        if (role_at(p, k) == FOLD_THAI_CONSONANT && role_at(p, k + 1) == FOLD_THAI_CONSONANT &&
            role_at(p, k + 2) == FOLD_THAI_SILENCER) {
            if (k == j) {
                return 1;
            }
            break;
        }
        if (role_at(p, k) != FOLD_THAI_CONSONANT || attaches_to_consonant(p, k + 1)) {
            closed = false;
            break;
        }
    }
    if (k == j) {
        return closed ? 0 : -1;
    }
    p->bare_run_begin = j;
    p->bare_run_end = k;
    p->bare_run_closed = closed;
    return closed ? (ptrdiff_t)(k - j) : -1;
}

static bool is_final_consonant(thai_parser *p, size_t j) {
    if (role_at(p, j) != FOLD_THAI_CONSONANT || attaches_to_consonant(p, j + 1)) {
        return false;
    }
    /* A doubled r is the nucleus of the next syllable, never the onset after a final. */
    if (thai_at(p, j + 1) == THAI_RO && thai_at(p, j + 2) == THAI_RO) {
        return false;
    }
    if (role_at(p, j + 1) == FOLD_THAI_CONSONANT &&
        fold_internal_rule_pair(p->ctx->tables, FOLD_PAIRS_THAI_NATIVE_CLUSTERS, thai_at(p, j), thai_at(p, j + 1)) &&
        attaches_to_consonant(p, j + 2)) {
        return false;
    }
    ptrdiff_t tail = bare_tail(p, j);
    if (tail == 3 && (thai_at(p, j) == THAI_YO || thai_at(p, j) == THAI_WO)) {
        return true;
    }
    return tail < 0 || tail == 1 || tail >= 4;
}

static bool can_take_final(thai_parser *p, size_t j, uint32_t vowel) {
    if (is_final_consonant(p, j)) {
        return true;
    }
    if (role_at(p, j) != FOLD_THAI_CONSONANT || attaches_to_consonant(p, j + 1)) {
        return false;
    }
    ptrdiff_t tail = bare_tail(p, j);
    uint32_t t = thai_at(p, j);
    if (!p->lao && p->style == 0 && tail == 3 && (vowel == FOLD_THAI_VOWEL_A || vowel == FOLD_THAI_VOWEL_OO) &&
        thai_at(p, j + 1) != THAI_RO && !is_cluster_pair(p, j)) {
        return true;
    }
    if (tail == 2 && vowel != FOLD_THAI_VOWEL_IMPLICIT_A && (t == THAI_TO || t == THAI_CHO_CHANG) &&
        thai_at(p, j + 1) == THAI_RO) {
        return true;
    }
    return tail == 3 && is_short_vowel(vowel) && fold_internal_rule_has(p->ctx->tables, FOLD_SET_THAI_NASAL_FINALS, t);
}

/* A missing optional column inherits the standard spelling. A word confined to another column cannot
 * change syllable boundaries in this reading. */
static fold_str_view word_spelling(const thai_parser *p, fold_str value) {
    fold_str_view v = fold_pool_view(p->ctx->tables, value);
    unsigned column = p->phrases ? 3u : p->names ? 2u : p->geographic ? 1u : p->style;
    fold_str_view first = {0};
    for (unsigned k = 0; k <= column; ++k) {
        const char *space = memchr(v.data, ' ', v.len);
        size_t n = space != NULL ? (size_t)(space - v.data) : v.len;
        if (k == 0) {
            first = (fold_str_view){.data = v.data, .len = n};
        }
        if (k == column && n > 0) {
            return (fold_str_view){.data = v.data, .len = n};
        }
        if (space == NULL) {
            break;
        }
        v.data += n + 1;
        v.len -= n + 1;
    }
    return first;
}

/* Every dictionary word has at least two letters. Search once for the start of their range, then
 * keep the longest matching key. Its spelling and the legality of the boundary depend on the style. */
static size_t longest_word(const thai_parser *p, size_t i, size_t limit, fold_word *word) {
    const fold_tables *t = p->ctx->tables;
    char key[4 * FOLD_MAX_WORD_LENGTH];
    size_t offsets[FOLD_MAX_WORD_LENGTH + 1];
    offsets[0] = 0;
    for (size_t j = 0; j < limit; ++j) {
        offsets[j + 1] = offsets[j] + fold_internal_encode_utf8(p->letters[i + j].cp, key + offsets[j]);
    }
    const fold_section *words = &t->thai_words;
    size_t best = 0;
    uint32_t row = fold_internal_first_prefix(t, words, key, offsets[2]);
    for (; row < words->count; ++row) {
        const unsigned char *data = words->data + (size_t)row * 12u;
        fold_str id = fold_read_u32(data, 0);
        fold_str_view v = fold_pool_view(t, id);
        if (v.len < offsets[2] || memcmp(v.data, key, offsets[2]) != 0) {
            break;
        }
        if (v.len <= offsets[best] || v.len > offsets[limit] || memcmp(v.data, key, v.len) != 0) {
            continue;
        }
        size_t len = best + 1;
        while (offsets[len] < v.len) {
            ++len;
        }
        if (offsets[len] == v.len) {
            best = len;
            *word = (fold_word){.key = id, .value = fold_read_u32(data, 4), .alternate = fold_read_u32(data, 8)};
            if (best == limit) {
                break;
            }
        }
    }
    return best;
}

static bool word_at(thai_parser *p, size_t i, fold_word *out_word, size_t *out_len) {
    const fold_tables *t = p->ctx->tables;
    if (t->thai_longest < 2u || p->count - i < 2u) {
        return false;
    }
    thai_letter *first = &p->letters[i];
    if (!first->searched) {
        fold_rule_pairs starts = p->lao ? FOLD_PAIRS_THAI_LAO_WORD_STARTS : FOLD_PAIRS_THAI_WORD_STARTS;
        if (fold_internal_rule_pair(t, starts, first->cp, p->letters[i + 1].cp)) {
            size_t limit = p->count - i < t->thai_longest ? p->count - i : t->thai_longest;
            first->length = (uint8_t)longest_word(p, i, limit, &first->word);
        }
        first->searched = true;
    }
    *out_word = first->word;
    for (size_t len = first->length; len >= 2; len = len > 2 ? longest_word(p, i, len - 1, out_word) : 0) {
        /* A stem's inherent short a can also be written explicitly. Other marks belong to a longer word. */
        bool short_a = thai_at(p, i + len) == THAI_SARA_A;
        if ((!short_a && is_nucleus_mark(p, i + len)) || role_at(p, i + len) == FOLD_THAI_SILENCER) {
            continue;
        }
        /* A two-letter name can also be the onset of a longer syllable. */
        if (!p->lao && p->names && len == 2 && role_at(p, i + len) == FOLD_THAI_CONSONANT && is_cluster_pair(p, i)) {
            continue;
        }
        /* A name syllable ending in an open vowel cannot strand a bare final. */
        if (p->lao && (p->names || p->phrases) &&
            (role_at(p, i + len - 1) == FOLD_THAI_ABOVE || thai_at(p, i + len - 1) == THAI_SARA_AA) &&
            is_final_consonant(p, i + len)) {
            continue;
        }
        fold_str_view v = word_spelling(p, out_word->value);
        if (v.len == 0 || (short_a && v.data[v.len - 1] != 'a')) {
            continue;
        }
        *out_len = len + (short_a ? 1u : 0u);
        return true;
    }
    return false;
}

static bool starts_word(thai_parser *p, size_t i) {
    fold_word w;
    size_t len = 0;
    return word_at(p, i, &w, &len);
}

static void skip_tones(const thai_parser *p, size_t *i) {
    while (*i < p->count && role_at(p, *i) == FOLD_THAI_TONE) {
        ++(*i);
    }
}

static void thai_put(thai_parser *p, fold_str_view s, uint32_t src) {
    if (!p->repeats) {
        fold_internal_out_put_bytes(p->out, s.data, s.len, src);
        return;
    }
    size_t avail = THAI_SYL_CAP - p->syllable_len;
    size_t copy = s.len < avail ? s.len : avail;
    if (copy > 0) {
        memcpy(p->syllable + p->syllable_len, s.data, copy);
        p->syllable_len += copy;
    }
    fold_internal_out_put_bytes(p->out, s.data, s.len, src);
}

static void thai_commit(thai_parser *p) {
    if (p->syllable_len > 0) {
        memcpy(p->last, p->syllable, p->syllable_len);
        p->last_len = p->syllable_len;
    }
    p->syllable_len = 0;
}

static thai_space_mark begin_token(thai_parser *p, uint32_t src) {
    thai_space_mark mark = {0};
    if (p->ctx->token_spaces && p->out->len > p->run_start && p->out->text[p->out->len - 1] != ' ') {
        mark.added = true;
        mark.text_pos = p->out->len;
        mark.idx_pos = p->out->idx_len;
        fold_internal_out_put_cp(p->out, ' ', src);
    }
    return mark;
}

static void end_token(thai_parser *p, thai_space_mark mark) {
    if (mark.added && p->out->len == mark.text_pos + 1) {
        p->out->len = mark.text_pos;
        if (p->out->with_index) {
            p->out->idx_len = mark.idx_pos;
        }
    }
}

/* Word edges with the same source boundaries combine independently in the graph. */
static bool alternate_word(const fold_ctx *ctx) {
    if (ctx->pinyin != NULL && ctx->pinyin->kind == FOLD_PLAN_WORD_EDGES) {
        ++ctx->pinyin->cursor;
        return ctx->variant != 0;
    }
    return fold_internal_word_alternate(ctx);
}

static size_t emit_word(thai_parser *p, size_t i) {
    fold_word w;
    size_t len = 0;
    if (!word_at(p, i, &w, &len)) {
        return 0;
    }
    thai_space_mark mark = begin_token(p, p->letters[i].src);
    fold_str_view reading = word_spelling(p, w.value);
    if (w.alternate != 0 && !p->names && p->style == 1 && alternate_word(p->ctx)) {
        reading = fold_pool_view(p->ctx->tables, w.alternate);
    }
    if (!p->repeats) {
        /* Each byte of a dictionary spelling represents one letter, mapped to the middle of its interval. */
        uint32_t index[UINT8_MAX];
        if (p->out->with_index) {
            for (size_t r = 0; r < reading.len; ++r) {
                index[r] = p->letters[i + ((2u * r + 1u) * len) / (2u * reading.len)].src;
            }
        }
        fold_internal_out_copy(p->out, reading.data, reading.len, index, p->out->with_index ? reading.len : 0);
    } else {
        for (size_t r = 0; r < reading.len; ++r) {
            fold_str_view letter = {.data = reading.data + r, .len = 1};
            uint32_t src = p->letters[i + ((2u * r + 1u) * len) / (2u * reading.len)].src;
            thai_put(p, letter, src);
        }
    }
    end_token(p, mark);
    return len;
}

static size_t emit_vowel_letter(thai_parser *p, size_t i) {
    thai_space_mark mark = begin_token(p, p->letters[i].src);
    const thai_letter *letter = &p->letters[i++];
    skip_tones(p, &i);
    if (letter->ch.vowel == FOLD_THAI_VOWEL_RUE && is_final_consonant(p, i) && silenced_len(p, i) == 0) {
        thai_put(p, vowel_view(p, FOLD_THAI_VOWEL_RI), letter->src);
        thai_put(p, final_view(p, i), p->letters[i].src);
        end_token(p, mark);
        return i + 1;
    }
    thai_put(p, vowel_view(p, letter->ch.vowel), letter->src);
    end_token(p, mark);
    return i;
}

typedef struct thai_vowel_match {
    uint32_t vowel;
    uint32_t src;
    bool need_final;
    bool open;
    bool finished;
} thai_vowel_match;

static thai_vowel_match parse_pre_vowel(thai_parser *p, size_t *io_i, uint32_t pre, uint32_t above,
                                        uint32_t vowel_src) {
    size_t i = *io_i;
    thai_vowel_match m = {
        .vowel = FOLD_THAI_VOWEL_IMPLICIT_A,
        .src = vowel_src,
    };
    if (pre == THAI_SARA_E) {
        /* Lao e + long i spells oe. A final y gives oei with the long i, and ia without it. */
        if (p->lao && above == FOLD_THAI_VOWEL_II) {
            m.vowel = FOLD_THAI_VOWEL_OE;
            if (thai_at(p, i) == THAI_YO && !attaches_to_consonant(p, i + 1)) {
                m.vowel = FOLD_THAI_VOWEL_OEI;
                ++i;
                m.open = true;
            }
        } else if (above == FOLD_THAI_VOWEL_II && thai_at(p, i) == THAI_YO) {
            m.vowel = FOLD_THAI_VOWEL_IA;
            ++i;
        } else if (above == FOLD_THAI_VOWEL_UEE && thai_at(p, i) == THAI_O) {
            m.vowel = FOLD_THAI_VOWEL_UEA;
            ++i;
        } else if (above == FOLD_THAI_VOWEL_O && thai_at(p, i) == THAI_SARA_AA && role_at(p, i) == FOLD_THAI_POST) {
            m.vowel = FOLD_THAI_VOWEL_AO;
            ++i;
        } else if (above == FOLD_THAI_VOWEL_I) {
            m.vowel = FOLD_THAI_VOWEL_OE;
            m.need_final = true;
        } else if (above == FOLD_THAI_VOWEL_O) {
            m.vowel = FOLD_THAI_VOWEL_E;
            m.need_final = true;
        } else if (above == FOLD_THAI_VOWEL_IA) {
            m.vowel = FOLD_THAI_VOWEL_IA;
        } else if (thai_at(p, i) == THAI_SARA_AA && role_at(p, i) == FOLD_THAI_POST) {
            ++i;
            if (thai_at(p, i) == THAI_SARA_A) {
                m.vowel = FOLD_THAI_VOWEL_O;
                ++i;
            } else {
                m.vowel = FOLD_THAI_VOWEL_AO;
            }
            m.open = true;
        } else if (thai_at(p, i) == THAI_O && role_at(p, i) == FOLD_THAI_CONSONANT) {
            m.vowel = FOLD_THAI_VOWEL_OE;
            ++i;
        } else if (thai_at(p, i) == THAI_SARA_A) {
            m.vowel = FOLD_THAI_VOWEL_E;
            ++i;
            m.open = true;
        } else if (thai_at(p, i) == THAI_YO && role_at(p, i) == FOLD_THAI_CONSONANT &&
                   !attaches_to_consonant(p, i + 1)) {
            m.vowel = p->lao ? FOLD_THAI_VOWEL_IA : FOLD_THAI_VOWEL_OEI;
            ++i;
            m.open = true;
        } else {
            m.vowel = FOLD_THAI_VOWEL_E;
        }
        if (m.vowel == FOLD_THAI_VOWEL_AO) {
            m.open = true;
        }
        if (thai_at(p, i) == THAI_SARA_A) {
            ++i;
            m.open = true;
        }
    } else if (pre == THAI_SARA_AE) {
        m.vowel = FOLD_THAI_VOWEL_AE;
        m.need_final = above == FOLD_THAI_VOWEL_O;
        if (thai_at(p, i) == THAI_SARA_A) {
            ++i;
            m.open = true;
        }
    } else if (pre == THAI_SARA_O) {
        m.vowel = FOLD_THAI_VOWEL_O;
        if (thai_at(p, i) == THAI_SARA_A) {
            ++i;
            m.open = true;
        }
    } else {
        m.vowel = FOLD_THAI_VOWEL_AI;
        m.open = true;
        if (thai_at(p, i) == THAI_YO && role_at(p, i) == FOLD_THAI_CONSONANT && !attaches_to_consonant(p, i + 1)) {
            ++i;
        }
    }
    *io_i = i;
    return m;
}

static thai_vowel_match parse_post_vowel(thai_parser *p, size_t *io_i, uint32_t above, uint32_t vowel_src) {
    size_t i = *io_i;
    thai_vowel_match m = {
        .vowel = FOLD_THAI_VOWEL_IMPLICIT_A,
        .src = vowel_src,
    };
    if (above != FOLD_THAI_VOWEL_COUNT) {
        /* Guard Thai mai taikhu + o ang (e.g. ล็อก -> lok) out for Lao. */
        if (above == FOLD_THAI_VOWEL_O && i < p->count && p->letters[i].cp == THAI_O &&
            role_at(p, i) == FOLD_THAI_CONSONANT && is_final_consonant(p, i + 1)) {
            m.vowel = FOLD_THAI_VOWEL_O;
            m.need_final = true;
            ++i;
        } else if ((above == FOLD_THAI_VOWEL_A || above == FOLD_THAI_VOWEL_O) && thai_at(p, i) == THAI_WO &&
                   role_at(p, i) == FOLD_THAI_CONSONANT) {
            m.vowel = FOLD_THAI_VOWEL_UA;
            ++i;
            if (thai_at(p, i) == THAI_SARA_A) {
                ++i;
            }
        } else {
            m.vowel = above;
            m.need_final = above == FOLD_THAI_VOWEL_A;
            if (!p->lao && above == FOLD_THAI_VOWEL_UEE && thai_at(p, i) == THAI_O &&
                role_at(p, i) == FOLD_THAI_CONSONANT) {
                ++i;
            }
        }
    } else if (role_at(p, i) == FOLD_THAI_POST) {
        uint32_t post = thai_at(p, i);
        m.src = p->letters[i].src;
        ++i;
        m.vowel = post == THAI_SARA_AM ? FOLD_THAI_VOWEL_AM : FOLD_THAI_VOWEL_A;
        m.open = post != THAI_SARA_AA;
    } else if (thai_at(p, i) == THAI_RU) {
        m.vowel = FOLD_THAI_VOWEL_RI;
        m.src = p->letters[i].src;
        ++i;
    } else if (thai_at(p, i) == THAI_O && role_at(p, i) == FOLD_THAI_CONSONANT && !attaches_to_consonant(p, i + 1)) {
        m.vowel = FOLD_THAI_VOWEL_OO;
        m.src = p->letters[i].src;
        ++i;
    } else if (is_vowel_wo(p, i)) {
        m.vowel = FOLD_THAI_VOWEL_UA;
        m.src = p->letters[i].src;
        ++i;
    } else if (thai_at(p, i) == THAI_RO && thai_at(p, i + 1) == THAI_RO) {
        m.vowel = FOLD_THAI_VOWEL_A;
        m.src = p->letters[i].src;
        i += 2;
        if (!is_final_consonant(p, i)) {
            thai_put(p, vowel_view(p, m.vowel), m.src);
            thai_put(p, (fold_str_view){.data = "n", .len = 1}, m.src);
            m.finished = true;
            *io_i = i;
            return m;
        }
        m.need_final = true;
    } else if (is_final_consonant(p, i)) {
        m.vowel = FOLD_THAI_VOWEL_IMPLICIT_O;
        m.need_final = true;
    }
    *io_i = i;
    return m;
}

/* A leading vowel can end the first syllable before a second consonant with a vowel of its own. */
static bool cluster_allowed(const thai_parser *p, size_t first, size_t second, uint32_t pre) {
    if (p->lao) {
        return true;
    }
    fold_thai_role after = role_at(p, second + 1);
    if (after == FOLD_THAI_SILENCER || (pre == THAI_SARA_O && thai_at(p, second + 1) == THAI_SARA_AA)) {
        return false;
    }
    if (after == FOLD_THAI_ABOVE &&
        (p->letters[second + 1].ch.vowel == FOLD_THAI_VOWEL_I ||
         p->letters[second + 1].ch.vowel == FOLD_THAI_VOWEL_UE) &&
        fold_internal_rule_pair(p->ctx->tables, FOLD_PAIRS_THAI_SPLIT_BEFORE_SHORT_I, thai_at(p, first),
                                thai_at(p, second))) {
        return false;
    }
    if (pre == THAI_SARA_AI_M || pre == THAI_SARA_AI_L) {
        /* A silent medial belongs to the onset just as a pronounced native cluster does. */
        return after != FOLD_THAI_ABOVE && after != FOLD_THAI_POST &&
               (fold_internal_rule_pair(p->ctx->tables, FOLD_PAIRS_THAI_NATIVE_CLUSTERS, thai_at(p, first),
                                        thai_at(p, second)) ||
                fold_internal_rule_pair(p->ctx->tables, FOLD_PAIRS_THAI_SILENT_CLUSTERS, thai_at(p, first),
                                        thai_at(p, second)));
    }
    return true;
}

static size_t parse_onset(thai_parser *p, size_t i, uint32_t pre, size_t *out_onset) {
    size_t onset = i++;
    if (thai_at(p, onset) == THAI_HO &&
        (p->lao || pre != 0u || !is_vowel_wo(p, i) || role_at(p, i + 1) != FOLD_THAI_CONSONANT) &&
        (role_at(p, i) == FOLD_THAI_CLUSTER ||
         (role_at(p, i) == FOLD_THAI_CONSONANT &&
          fold_internal_rule_has(p->ctx->tables, FOLD_SET_THAI_LOW_SONORANTS, thai_at(p, i))))) {
        onset = i++;
    }
    if (p->style == 0u && pre != 0u && role_at(p, i) == FOLD_THAI_CONSONANT && !is_cluster_pair(p, onset) &&
        carries_vowel(p, i, pre)) {
        thai_put(p, initial_view(p, onset), p->letters[onset].src);
        thai_put(p, vowel_view(p, FOLD_THAI_VOWEL_IMPLICIT_A), p->letters[onset].src);
        onset = i++;
    }
    size_t after_onset = i;
    skip_tones(p, &i);
    fold_str_view onset_text = initial_view(p, onset);
    fold_str_view cluster_text = {.data = "", .len = 0};
    uint32_t cluster_src = 0;
    if (role_at(p, i) == FOLD_THAI_CLUSTER) {
        cluster_text = initial_view(p, i);
        cluster_src = p->letters[i++].src;
    } else if (after_onset == i && role_at(p, i) == FOLD_THAI_CONSONANT && is_cluster_pair(p, onset) &&
               cluster_allowed(p, onset, i, pre) && !(thai_at(p, i) == THAI_RO && thai_at(p, i + 1) == THAI_RO) &&
               (pre != 0u || attaches_to_consonant(p, i + 1) || is_vowel_wo(p, i + 1) ||
                is_final_consonant(p, i + 1))) {
        bool ua_vowel = thai_at(p, i) == THAI_WO && pre == 0u && !attaches_to_consonant(p, i + 1);
        if (!ua_vowel) {
            if (!fold_internal_rule_pair(p->ctx->tables, FOLD_PAIRS_THAI_SILENT_CLUSTERS, thai_at(p, onset),
                                         thai_at(p, i))) {
                fold_str medial = 0;
                cluster_text =
                    p->geographic && fold_internal_rule_spelling(p->ctx->tables, FOLD_SPELLING_THAI_LAO_MAP_MEDIALS,
                                                                 p->letters[i].cp, &medial)
                        ? fold_pool_view(p->ctx->tables, medial)
                        : initial_view(p, i);
                cluster_src = p->letters[i].src;
            }
            ++i;
        }
    }
    if (p->style == 1u && cluster_text.len > 0 && thai_at(p, onset) == THAI_THO && cluster_text.data[0] == 'r') {
        onset_text = (fold_str_view){.data = "t", .len = 1};
    }
    thai_put(p, onset_text, p->letters[onset].src);
    if (cluster_text.len > 0) {
        thai_put(p, cluster_text, cluster_src);
    }
    skip_tones(p, &i);
    *out_onset = onset;
    return i;
}

static fold_str_view syllable_vowel(const thai_parser *p, thai_vowel_match vm, size_t i) {
    fold_str_view spelled = vowel_view(p, vm.vowel);
    if (p->phrases && i > 0 &&
        (vm.vowel == FOLD_THAI_VOWEL_A || vm.vowel == FOLD_THAI_VOWEL_II || vm.vowel == FOLD_THAI_VOWEL_UU)) {
        fold_rule_spelling rule = p->lao ? FOLD_SPELLING_THAI_LAO_PHRASE_VOWELS : FOLD_SPELLING_THAI_PHRASE_VOWELS;
        fold_str long_vowel = 0;
        size_t sign = i - 1;
        while (sign > 0 && role_at(p, sign) == FOLD_THAI_TONE) {
            --sign;
        }
        if (fold_internal_rule_spelling(p->ctx->tables, rule, p->letters[sign].cp, &long_vowel)) {
            spelled = fold_pool_view(p->ctx->tables, long_vowel);
        }
    }
    if (p->geographic && vm.vowel == FOLD_THAI_VOWEL_II && i == p->count && i > 0) {
        fold_str final = 0;
        if (fold_internal_rule_spelling(p->ctx->tables, FOLD_SPELLING_THAI_LAO_MAP_FINALS, p->letters[i - 1].cp,
                                        &final)) {
            spelled = fold_pool_view(p->ctx->tables, final);
        }
    }
    /* In map spellings the final y of ay and the next onset y share a letter. */
    if (p->geographic && vm.vowel == FOLD_THAI_VOWEL_AI && thai_at(p, i) == THAI_YO &&
        attaches_to_consonant(p, i + 1) && spelled.len > 0) {
        fold_str_view next = initial_view(p, i);
        if (next.len == 1 && spelled.data[spelled.len - 1] == next.data[0]) {
            --spelled.len;
        }
    }
    return spelled;
}

static size_t emit_syllable(thai_parser *p, size_t i) {
    thai_space_mark mark = begin_token(p, p->letters[i].src);
    uint32_t pre = 0;
    uint32_t pre_src = 0;
    if (role_at(p, i) == FOLD_THAI_PRE) {
        pre = thai_at(p, i);
        pre_src = p->letters[i].src;
        ++i;
        if (role_at(p, i) != FOLD_THAI_CONSONANT) {
            uint32_t v = pre == THAI_SARA_AE
                             ? FOLD_THAI_VOWEL_AE
                             : (pre == THAI_SARA_O ? FOLD_THAI_VOWEL_O
                                                   : (pre == THAI_SARA_E ? FOLD_THAI_VOWEL_E : FOLD_THAI_VOWEL_AI));
            thai_put(p, vowel_view(p, v), pre_src);
            end_token(p, mark);
            return i;
        }
    }

    size_t onset = 0;
    i = parse_onset(p, i, pre, &onset);

    uint32_t vowel_src = pre != 0u ? pre_src : p->letters[onset].src;
    uint32_t above = FOLD_THAI_VOWEL_COUNT;
    if (role_at(p, i) == FOLD_THAI_ABOVE) {
        above = p->letters[i].ch.vowel;
        vowel_src = p->letters[i].src;
        ++i;
        skip_tones(p, &i);
    }
    thai_vowel_match vm =
        pre != 0u ? parse_pre_vowel(p, &i, pre, above, vowel_src) : parse_post_vowel(p, &i, above, vowel_src);
    if (vm.finished) {
        end_token(p, mark);
        return i;
    }
    skip_tones(p, &i);
    fold_str_view spelled = syllable_vowel(p, vm, i);
    thai_put(p, spelled, vm.src);

    /* A silent medial can stand between the vowel and the pronounced final of a loanword. */
    if (!vm.open && role_at(p, i) == FOLD_THAI_CONSONANT && p->letters[i].cp < 0x0E80u &&
        role_at(p, i + 1) == FOLD_THAI_SILENCER && role_at(p, i + 2) == FOLD_THAI_CONSONANT &&
        (i + 3 == p->count || role_at(p, i + 3) == FOLD_THAI_PRE || role_at(p, i + 3) == FOLD_THAI_REPEAT ||
         role_at(p, i + 3) == FOLD_THAI_SPACE)) {
        i += 2;
    }

    if (!vm.open && (vm.need_final || (can_take_final(p, i, vm.vowel) && !starts_word(p, i))) &&
        role_at(p, i) == FOLD_THAI_CONSONANT) {
        size_t f = i++;
        skip_tones(p, &i);
        if (role_at(p, i) == FOLD_THAI_SILENCER) {
            ++i;
            end_token(p, mark);
            return i;
        }
        fold_str final = 0;
        fold_str_view value = p->lao && p->style == 0u && !p->geographic && vm.vowel == FOLD_THAI_VOWEL_I &&
                                      fold_internal_rule_spelling(p->ctx->tables, FOLD_SPELLING_THAI_LAO_I_FINALS,
                                                                  p->letters[f].cp, &final)
                                  ? fold_pool_view(p->ctx->tables, final)
                                  : final_view(p, f);
        if (!p->lao && p->phrases && (vm.vowel == FOLD_THAI_VOWEL_I || vm.vowel == FOLD_THAI_VOWEL_AE) &&
            fold_internal_rule_spelling(p->ctx->tables, FOLD_SPELLING_THAI_PHRASE_GLIDES, p->letters[f].cp, &final)) {
            value = fold_pool_view(p->ctx->tables, final);
        }
        bool elided = thai_at(p, f) == THAI_YO && spelled.len > 0 && spelled.data[spelled.len - 1] == 'i';
        if (!elided) {
            thai_put(p, value, p->letters[f].src);
        }
        if (role_at(p, i) == FOLD_THAI_CONSONANT && thai_at(p, i) == THAI_RO && bare_tail(p, i) == 1) {
            ++i;
        }
    }
    i += silenced_len(p, i);
    while (role_at(p, i) == FOLD_THAI_SILENCER || role_at(p, i) == FOLD_THAI_TONE) {
        ++i;
    }
    /* An unwritten short a introduces the following syllable of the same word. */
    p->joins_next = p->repeats && vm.vowel == FOLD_THAI_VOWEL_IMPLICIT_A && p->letters[onset].cp < 0x0E80u &&
                    role_at(p, i) == FOLD_THAI_CONSONANT && !starts_word(p, i) && silenced_len(p, i) == 0;
    end_token(p, mark);
    return i;
}

static void thai_run(thai_parser *p) {
    size_t i = 0;
    while (i < p->count) {
        fold_thai_role r = role_at(p, i);
        if (r == FOLD_THAI_REPEAT) {
            if (p->last_len > 0) {
                thai_space_mark mark = begin_token(p, p->letters[i].src);
                fold_internal_out_put_bytes(p->out, p->last, p->last_len, p->letters[i].src);
                end_token(p, mark);
            }
            ++i;
            continue;
        }
        if (r == FOLD_THAI_SPACE) {
            if (!p->ctx->token_spaces || (p->out->len > p->run_start && p->out->text[p->out->len - 1] != ' ')) {
                fold_internal_out_put_cp(p->out, ' ', p->letters[i].src);
            }
            ++i;
            continue;
        }
        if (r != FOLD_THAI_CONSONANT && r != FOLD_THAI_PRE && r != FOLD_THAI_LETTER) {
            ++i;
            continue;
        }
        size_t muted = silenced_len(p, i);
        if (muted > 0) {
            i += muted;
            continue;
        }
        size_t wlen = emit_word(p, i);
        if (wlen > 0) {
            i += wlen;
            thai_commit(p);
            continue;
        }
        if (r == FOLD_THAI_LETTER) {
            i = emit_vowel_letter(p, i);
            thai_commit(p);
            continue;
        }
        p->joins_next = false;
        i = emit_syllable(p, i);
        if (!p->joins_next || p->syllable_len >= sizeof p->syllable / 2) {
            thai_commit(p);
        }
    }
}

/* The two spellings of am occupy one position for word matching and syllable parsing. */
static void join_sara_am(const fold_tables *t, thai_letter *letters, size_t *count) {
    size_t end = *count - 1;
    size_t j = end - 1;
    uint32_t am = fold_internal_rule_letter(t, FOLD_LETTERS_THAI_SARA_AM, letters[j].cp);
    if (am == 0 && j > 0 && letters[j].ch.role == FOLD_THAI_TONE) {
        --j;
        am = fold_internal_rule_letter(t, FOLD_LETTERS_THAI_SARA_AM, letters[j].cp);
    }
    if (am == 0 || (letters[end].cp >= 0x0E80u) != (am >= 0x0E80u)) {
        return;
    }
    bool lao = am >= 0x0E80u;
    thai_letter combined = {.cp = am, .src = letters[j].src};
    fold_internal_thai_char(t, lao, am - (lao ? 0x0E80u : 0x0E00u), &combined.ch);
    if (j < end - 1) {
        letters[j] = letters[j + 1];
        combined.src = letters[end].src;
    }
    letters[end - 1] = combined;
    --*count;
}

static size_t prepare_letters(const fold_tables *t, const fold_unit *u, size_t n, thai_letter *letters) {
    size_t count = 0;
    bool repeats = false;
    for (size_t k = 0; k < n; ++k) {
        uint32_t cp = u[k].cp;
        if (cp == ' ') {
            letters[count++] = (thai_letter){
                .ch = {.role = FOLD_THAI_SPACE, .vowel = FOLD_THAI_VOWEL_A, .thai = ' '},
                .cp = ' ',
                .src = u[k].src,
            };
        } else if (cp >= 0x0E00u && cp <= 0x0E7Fu) {
            fold_thai_char ch;
            fold_internal_thai_char(t, false, cp - 0x0E00u, &ch);
            repeats = repeats || ch.role == FOLD_THAI_REPEAT;
            letters[count++] = (thai_letter){.ch = ch, .cp = cp, .src = u[k].src};
        } else if (cp >= 0x0E80u && cp <= 0x0EFFu) {
            fold_thai_char ch;
            fold_internal_thai_char(t, true, cp - 0x0E80u, &ch);
            repeats = repeats || ch.role == FOLD_THAI_REPEAT;
            letters[count++] = (thai_letter){.ch = ch, .cp = cp, .src = u[k].src};
        }
        if (count >= 2 && letters[count - 1].ch.thai == THAI_SARA_AA &&
            (letters[count - 2].ch.role == FOLD_THAI_TONE || letters[count - 2].ch.role == FOLD_THAI_ABOVE)) {
            join_sara_am(t, letters, &count);
        }
    }

    letters[0].repeats = repeats;
    return count;
}

void fold_internal_clear_thai(const fold_allocator *alloc, fold_readings *readings) {
    fold_internal_free(alloc, readings->thai, readings->length * sizeof(thai_letter), alignof(thai_letter));
}

/* A run occupies a disjoint source interval on every pass. Expansions can share one source
 * position, so keep them local when there are more units than positions. */
static thai_letter *saved_letters(const fold_ctx *ctx, const fold_unit *u, size_t n, fold_out *out) {
    fold_readings *readings = ctx->selection != NULL ? ctx->selection->readings : NULL;
    if (readings == NULL || readings->length > THAI_CACHE_LIMIT || n < 2 || u[n - 1].src >= readings->length ||
        n - 1 > u[n - 1].src - u[0].src) {
        return NULL;
    }
    if (readings->thai == NULL) {
        size_t bytes = readings->length * sizeof(thai_letter);
        readings->thai = fold_internal_alloc(ctx->alloc, bytes, alignof(thai_letter));
        if (readings->thai == NULL) {
            out->status = FOLD_NO_MEMORY;
            return NULL;
        }
        memset(readings->thai, 0, bytes);
    }
    return readings->thai + u[0].src;
}

void fold_internal_thai(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    if (n == 0) {
        return;
    }
    thai_letter local[THAI_STACK_CAP];
    thai_letter *letters = saved_letters(ctx, u, n, out);
    if (out->status != FOLD_OK) {
        return;
    }
    size_t letters_bytes = 0;
    size_t count = letters != NULL ? letters[0].count : 0;
    if (letters == NULL) {
        letters = local;
        if (n > THAI_STACK_CAP) {
            if (n > SIZE_MAX / sizeof *letters) {
                out->status = FOLD_OVERFLOW;
                return;
            }
            letters_bytes = n * sizeof *letters;
            letters = fold_internal_alloc(ctx->alloc, letters_bytes, alignof(thai_letter));
            if (letters == NULL) {
                out->status = FOLD_NO_MEMORY;
                return;
            }
        }
    }
    if (count == 0) {
        count = prepare_letters(ctx->tables, u, n, letters);
        letters[0].count = (uint32_t)count;
    }
    bool lao = count > 0 && letters[0].cp >= 0x0E80u;
    thai_parser parser = {
        .ctx = ctx,
        .letters = letters,
        .count = count,
        .style = style == 2 || (!lao && style == 3) ? 1u : 0u,
        .lao = lao,
        .geographic = lao && (style == 3 || style == 4),
        .names = style == (lao ? 4 : 3),
        .phrases = style == (lao ? 5 : 4),
        .repeats = letters[0].repeats,
        .out = out,
        .run_start = out->len,
    };
    thai_run(&parser);

    if (letters_bytes > 0) {
        fold_internal_free(ctx->alloc, letters, letters_bytes, alignof(thai_letter));
    }
}
