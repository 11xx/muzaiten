#include "fold_internal.h"

enum {
    TIBETAN_STACK_CAP = 64,
    TIBETAN_FIRST = 0x0F00,
    TIBETAN_LAST = 0x0FFF,
    TIBETAN_BA = 0x0F56,
    TIBETAN_ACHUNG = 0x0F60,
};

typedef struct tibetan_stack {
    uint32_t base;
    bool subjoined;
    bool non_medial_subjoined;
    uint32_t src;
    size_t letter_off;
    size_t letter_len;
    size_t vowel_off;
    size_t vowel_len;
} tibetan_stack;

typedef struct tibetan_syllable {
    tibetan_stack *stacks;
    size_t stack_len;
    fold_str *letters;
    size_t letter_len;
    fold_str *vowels;
    size_t vowel_len;
    fold_str *coda;
    size_t coda_len;
    uint32_t coda_src;
    fold_plain_run *save;
} tibetan_syllable;

static bool prefixes_root(const fold_tables *t, uint32_t prefix, uint32_t root) {
    return fold_internal_rule_pair(t, FOLD_PAIRS_TIBETAN_PREFIX_ROOTS, prefix, root);
}

static bool is_suffix_letter(const fold_tables *t, uint32_t cp) {
    return fold_internal_rule_has(t, FOLD_SET_TIBETAN_SUFFIXES, cp);
}

static bool reads_root_first(const fold_tables *t, const tibetan_stack stacks[3]) {
    char text[12];
    size_t len = 0;
    for (size_t i = 0; i < 3; ++i) {
        len += fold_internal_encode_utf8(stacks[i].base, text + len);
    }
    uint32_t count = fold_internal_rule_count(t, FOLD_SEQUENCE_TIBETAN_ROOT_FIRST);
    for (uint32_t i = 0; i < count; ++i) {
        fold_str_view word = fold_internal_rule_sequence(t, FOLD_SEQUENCE_TIBETAN_ROOT_FIRST, i);
        if (word.len == len && memcmp(word.data, text, len) == 0) {
            return true;
        }
    }
    return false;
}

static size_t root_of(const fold_tables *t, const tibetan_stack *stacks, size_t count, bool attached) {
    for (size_t k = 0; k < count; ++k) {
        if (stacks[k].vowel_len > 0) {
            return k;
        }
    }
    for (size_t k = 0; k < count; ++k) {
        if (stacks[k].subjoined) {
            return k;
        }
    }
    if (count >= 4) {
        return 1;
    }
    if (count == 3) {
        bool prefixed = !stacks[0].subjoined && prefixes_root(t, stacks[0].base, stacks[1].base) &&
                        is_suffix_letter(t, stacks[2].base);
        return prefixed && !reads_root_first(t, stacks) ? 1u : 0u;
    }
    if (count == 2 && (attached || !is_suffix_letter(t, stacks[1].base)) &&
        prefixes_root(t, stacks[0].base, stacks[1].base)) {
        return 1;
    }
    return 0;
}

static bool is_valid_silent_prefix(const fold_tables *t, const tibetan_stack *s, const tibetan_stack *root_stack) {
    if (s->subjoined) {
        return false;
    }
    if (root_stack->subjoined && s->base == TIBETAN_BA &&
        fold_internal_rule_has(t, FOLD_SET_TIBETAN_SUPERSCRIPTS, root_stack->base)) {
        return true;
    }
    if (root_stack->non_medial_subjoined) {
        return false;
    }
    return prefixes_root(t, s->base, root_stack->base);
}

/* A vowel on an attached particle belongs to that particle, independently of the stem vowel. */
static size_t particle_at(const fold_tables *t, const tibetan_stack *stacks, size_t n) {
    if (n >= 2 && stacks[n - 1].base == TIBETAN_ACHUNG && stacks[n - 1].vowel_len > 0) {
        return n - 1;
    }
    if (n >= 3 && stacks[n - 2].base == TIBETAN_ACHUNG &&
        fold_internal_rule_has(t, FOLD_SET_TIBETAN_PARTICLE_FINALS, stacks[n - 1].base)) {
        return n - 2;
    }
    return n;
}

/* Entries are sorted by their Wylie key, with '=' separating the key from its reading. */
static fold_str_view spoken_part(const fold_tables *t, fold_rule_sequence rule, const char *key, size_t len) {
    uint32_t lo = 0;
    uint32_t hi = fold_internal_rule_count(t, rule);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        fold_str_view entry = fold_internal_rule_sequence(t, rule, mid);
        /* The separator sorts before every lower-case letter, including in a key with a longer prefix. */
        size_t common = len < entry.len ? len : entry.len;
        int cmp = 0;
        for (size_t i = 0; i < common && cmp == 0; i++) {
            cmp = (unsigned char)key[i] - (unsigned char)entry.data[i];
        }
        if (cmp == 0 && len < entry.len && entry.data[len] == '=') {
            return (fold_str_view){.data = entry.data + len + 1, .len = entry.len - len - 1};
        }
        if (cmp < 0 || (cmp == 0 && len < entry.len)) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return (fold_str_view){0};
}

enum {
    TIBETAN_SPOKEN = 3,
    TIBETAN_MAP = 4,
    TIBETAN_CENTRAL = 5,
};

static fold_str_view spoken_whole(const fold_tables *t, const fold_plain_syllable *syl, int style,
                                  unsigned char previous, const char *word, size_t n) {
    if (style == TIBETAN_SPOKEN) {
        fold_str weak = 0;
        if (previous != 0 && memchr("aeiou", previous, 5) != NULL && syl->single != 0 &&
            fold_internal_rule_spelling(t, FOLD_SPELLING_TIBETAN_AFTER_VOWEL, syl->single, &weak)) {
            return fold_pool_view(t, weak);
        }
        return spoken_part(t, FOLD_SEQUENCE_TIBETAN_SPOKEN_SYLLABLES, word, n);
    }
    if (previous != 0 && fold_internal_rule_has(t, FOLD_SET_TIBETAN_WEAK_AFTER, previous)) {
        fold_str_view weak = spoken_part(t, FOLD_SEQUENCE_TIBETAN_SPOKEN_WEAK_SYLLABLES, word, n);
        if (weak.len > 0) {
            return weak;
        }
    }
    return spoken_part(t,
                       style == TIBETAN_MAP ? FOLD_SEQUENCE_TIBETAN_SPOKEN_MAP_SYLLABLES
                                            : FOLD_SEQUENCE_TIBETAN_SPOKEN_CENTRAL_SYLLABLES,
                       word, n);
}

static fold_str_view spoken_onset(const fold_tables *t, int style, bool medial, const char *word, size_t n) {
    if (style == TIBETAN_MAP && medial) {
        fold_str_view inner = spoken_part(t, FOLD_SEQUENCE_TIBETAN_SPOKEN_MAP_MEDIALS, word, n);
        if (inner.len > 0) {
            return inner;
        }
    }
    if (style != TIBETAN_SPOKEN) {
        fold_rule_sequence list = style == TIBETAN_MAP ? FOLD_SEQUENCE_TIBETAN_SPOKEN_MAP_ONSETS
                                                       : FOLD_SEQUENCE_TIBETAN_SPOKEN_CENTRAL_ONSETS;
        fold_str_view onset = spoken_part(t, list, word, n);
        if (onset.len > 0) {
            return onset;
        }
    }
    return spoken_part(t, FOLD_SEQUENCE_TIBETAN_SPOKEN_ONSETS, word, n);
}

static fold_str_view spoken_rhyme(const fold_tables *t, int style, const char *key, size_t n) {
    if (style != TIBETAN_SPOKEN) {
        fold_rule_sequence list = style == TIBETAN_MAP ? FOLD_SEQUENCE_TIBETAN_SPOKEN_MAP_RHYMES
                                                       : FOLD_SEQUENCE_TIBETAN_SPOKEN_CENTRAL_RHYMES;
        fold_str_view rhyme = spoken_part(t, list, key, n);
        if (rhyme.len > 0) {
            return rhyme;
        }
    }
    return spoken_part(t, FOLD_SEQUENCE_TIBETAN_SPOKEN_RHYMES, key, n);
}

static void speak_syllable(const fold_tables *t, const fold_plain_syllable *syl, fold_out_mark mark, int style,
                           unsigned char previous, fold_out *out) {
    if (out->status != FOLD_OK || out->len <= mark.text) {
        return;
    }
    const char *word = out->text + mark.text;
    size_t n = out->len - mark.text;
    fold_str_view whole = spoken_whole(t, syl, style, previous, word, n);
    if (whole.len > 0) {
        out->len = mark.text;
        out->idx_len = mark.index;
        fold_internal_out_put_bytes(out, whole.data, whole.len, syl->src);
        return;
    }
    size_t split = 0;
    while (split < n && memchr("aeiou", word[split], 5) == NULL) {
        ++split;
    }
    if (split == n) {
        return;
    }
    fold_str_view onset = spoken_onset(t, style, previous != 0, word, split);
    fold_str_view rhyme = spoken_rhyme(t, style, word + split, n - split);
    if (onset.len == 0 && rhyme.len == 0) {
        return;
    }
    /* Wylie is ASCII. Leave the rhyme and its source mapping together as the onset changes length. */
    if (out->with_index && out->idx_len - mark.index != n) {
        return;
    }
    if (onset.len > 0) {
        uint32_t src = syl->src;
        /* Each byte needs an entry of the index, whatever letters the tables hold. */
        for (size_t k = split; k < onset.len; ++k) {
            fold_internal_out_put_bytes(out, onset.data + k, 1, src);
        }
        if (out->status != FOLD_OK) {
            return;
        }
        char *text = out->text + mark.text;
        memmove(text + onset.len, text + split, n - split);
        memcpy(text, onset.data, onset.len);
        out->len = mark.text + onset.len + n - split;
        if (out->with_index) {
            uint32_t *index = out->src_index + mark.index;
            memmove(index + onset.len, index + split, (n - split) * sizeof *index);
            for (size_t k = 0; k < onset.len; ++k) {
                index[k] = src;
            }
            out->idx_len = mark.index + onset.len + n - split;
        }
    }
    if (rhyme.len > 0) {
        out->len -= n - split;
        if (out->with_index) {
            out->idx_len -= n - split;
        }
        uint32_t src = out->with_index ? out->src_index[out->idx_len] : syl->src;
        fold_internal_out_put_bytes(out, rhyme.data, rhyme.len, src);
    }
}

static void finish_syllable(const fold_tables *t, const fold_plain_syllable *syl, int style, size_t run_start,
                            fold_out_mark before, fold_out_mark start, fold_out *out) {
    bool added_space = start.text != before.text;
    size_t space_text_pos = before.text;
    size_t space_idx_pos = before.index;
    if (style >= TIBETAN_SPOKEN && !syl->coda) {
        unsigned char previous = space_text_pos > run_start ? (unsigned char)out->text[space_text_pos - 1] : 0;
        speak_syllable(t, syl, start, style, previous, out);
        if (style == TIBETAN_SPOKEN && out->status == FOLD_OK && previous != 0 && previous < 0x80u &&
            out->len > start.text && (unsigned char)out->text[start.text] < 0x80u &&
            fold_internal_rule_pair(t, FOLD_PAIRS_TIBETAN_SPOKEN_DOUBLES, (unsigned char)out->text[space_text_pos - 1],
                                    (unsigned char)out->text[start.text])) {
            out->text[space_text_pos - 1] = out->text[start.text];
        }
    }
    if (added_space && out->len == space_text_pos + 1) {
        out->len = space_text_pos;
        if (out->with_index) {
            out->idx_len = space_idx_pos;
        }
    }
}

/* With an index, each saved byte needs its own source entry. */
static void save_plain(fold_plain_run *run, fold_plain_syllable part, fold_out_mark mark, const fold_out *out) {
    if (run->length == 0) {
        return;
    }
    size_t len = out->len - mark.text;
    size_t begin = run->count == 0 ? 0 : run->syllables[run->count - 1].end;
    if (run->count == sizeof run->syllables / sizeof *run->syllables || len > sizeof run->text - begin ||
        (out->with_index && out->idx_len - mark.index != len)) {
        run->length = 0;
        return;
    }
    part.begin = (uint8_t)begin;
    part.end = (uint8_t)(begin + len);
    run->syllables[run->count++] = part;
    if (len != 0) {
        memcpy(run->text + begin, out->text + mark.text, len);
        if (out->with_index) {
            memcpy(run->index + begin, out->src_index + mark.index, len * sizeof(uint32_t));
        }
    }
}

static void fold_syllable(const fold_tables *t, tibetan_syllable *syl, int style, bool token_spaces, size_t run_start,
                          fold_out *out) {
    if (syl->stack_len == 0) {
        return;
    }
    fold_out_mark before = fold_internal_out_mark(out);
    if (token_spaces && out->len > run_start && out->text[out->len - 1] != ' ') {
        fold_internal_out_put_cp(out, ' ', syl->stacks[0].src);
    }
    fold_out_mark start = fold_internal_out_mark(out);
    size_t particle = particle_at(t, syl->stacks, syl->stack_len);
    size_t root = root_of(t, syl->stacks, particle, particle < syl->stack_len);
    for (size_t k = 0; k < syl->stack_len; ++k) {
        const tibetan_stack *s = &syl->stacks[k];
        for (size_t i = 0; i < s->letter_len; ++i) {
            fold_str letter = syl->letters[s->letter_off + i];
            fold_str_view lv = fold_pool_view(t, letter);
            if (lv.len == 1 && lv.data[0] == '\'') {
                if (style >= 2) {
                    continue;
                }
                if (syl->save != NULL) {
                    syl->save->length = 0;
                }
            }
            fold_internal_out_put_str(out, t, letter, s->src);
        }
        if (k < root && (k + 1 < root || !is_valid_silent_prefix(t, s, &syl->stacks[root]))) {
            fold_internal_out_put_cp(out, 'a', s->src);
        }
        /* A later stack with a subjoined consonant begins another syllable in a Sanskrit loan.
         * An unmarked simple suffix stays silent here. */
        if (k != root && k != particle && s->vowel_len == 0 && !s->subjoined) {
            continue;
        }
        if (s->vowel_len == 0 || (s->vowel_len == 1 && syl->vowels[s->vowel_off] == 0)) {
            fold_internal_out_put_cp(out, 'a', s->src);
        }
        for (size_t i = 0; i < s->vowel_len; ++i) {
            fold_internal_out_put_str(out, t, syl->vowels[s->vowel_off + i], s->src);
        }
    }
    for (size_t i = 0; i < syl->coda_len; ++i) {
        fold_internal_out_put_str(out, t, syl->coda[i], syl->coda_src);
    }
    fold_plain_syllable part = {
        .src = syl->stacks[0].src,
        .single = syl->stack_len == 1 && syl->letter_len == 1 && syl->vowel_len == 0 ? syl->stacks[0].base : 0,
        .coda = syl->coda_len > 0,
    };
    if (syl->save != NULL && out->status == FOLD_OK) {
        save_plain(syl->save, part, start, out);
    }
    if (out->status == FOLD_OK) {
        finish_syllable(t, &part, style, run_start, before, start, out);
    }
    syl->stack_len = 0;
    syl->letter_len = 0;
    syl->vowel_len = 0;
    syl->coda_len = 0;
}

static void tibetan_process(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, tibetan_syllable *syl,
                            fold_out *out) {
    const fold_tables *t = ctx->tables;
    size_t run_start = out->len;
    for (size_t k = 0; k < n; ++k) {
        fold_tibetan_char c = {
            .role = FOLD_TIBETAN_NONE,
            .roman = 0,
        };
        if (u[k].cp >= TIBETAN_FIRST && u[k].cp <= TIBETAN_LAST) {
            fold_internal_tibetan_char(t, u[k].cp - TIBETAN_FIRST, &c);
        }
        switch ((fold_tibetan_role)c.role) {
        case FOLD_TIBETAN_BASE:
            syl->stacks[syl->stack_len++] = (tibetan_stack){
                .base = u[k].cp,
                .subjoined = false,
                .non_medial_subjoined = false,
                .src = u[k].src,
                .letter_off = syl->letter_len,
                .letter_len = 1,
                .vowel_off = syl->vowel_len,
                .vowel_len = 0,
            };
            syl->letters[syl->letter_len++] = c.roman;
            break;
        case FOLD_TIBETAN_SUBJOINED:
            if (syl->stack_len == 0) {
                break;
            }
            syl->letters[syl->letter_len++] = c.roman;
            syl->stacks[syl->stack_len - 1].letter_len += 1;
            syl->stacks[syl->stack_len - 1].subjoined = true;
            if (!fold_internal_rule_has(t, FOLD_SET_TIBETAN_NATIVE_MEDIALS, u[k].cp)) {
                syl->stacks[syl->stack_len - 1].non_medial_subjoined = true;
            }
            break;
        case FOLD_TIBETAN_VOWEL:
            if (syl->stack_len > 0) {
                syl->vowels[syl->vowel_len++] = c.roman;
                syl->stacks[syl->stack_len - 1].vowel_len += 1;
            }
            break;
        case FOLD_TIBETAN_CODA:
            syl->coda[syl->coda_len++] = c.roman;
            syl->coda_src = u[k].src;
            break;
        case FOLD_TIBETAN_TSHEG:
            fold_syllable(t, syl, style, ctx->token_spaces, run_start, out);
            break;
        case FOLD_TIBETAN_NONE:
            break;
        }
    }
    fold_syllable(t, syl, style, ctx->token_spaces, run_start, out);
}

static void read_plain(const fold_ctx *ctx, const fold_plain_run *run, int style, fold_out *out) {
    size_t run_start = out->len;
    for (size_t k = 0; k < run->count && out->status == FOLD_OK; k++) {
        const fold_plain_syllable *part = &run->syllables[k];
        fold_out_mark before = fold_internal_out_mark(out);
        if (ctx->token_spaces && out->len > run_start && out->text[out->len - 1] != ' ') {
            fold_internal_out_put_cp(out, ' ', part->src);
        }
        fold_out_mark start = fold_internal_out_mark(out);
        size_t len = part->end - part->begin;
        if (len > 0 && !fold_internal_out_copy(out, run->text + part->begin, len, run->index + part->begin,
                                               out->with_index ? len : 0)) {
            return;
        }
        finish_syllable(ctx->tables, part, style, run_start, before, start, out);
    }
}

void fold_internal_tibetan(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    tibetan_stack stack_stacks[TIBETAN_STACK_CAP];
    fold_str stack_letters[TIBETAN_STACK_CAP];
    fold_str stack_vowels[TIBETAN_STACK_CAP];
    fold_str stack_coda[TIBETAN_STACK_CAP];

    tibetan_syllable syl = {
        .stacks = stack_stacks,
        .letters = stack_letters,
        .vowels = stack_vowels,
        .coda = stack_coda,
    };

    /* Runs produced by an expansion share a source position and cannot identify each other. */
    if (n > 1 && u[0].src != u[n - 1].src && ctx->selection != NULL && ctx->selection->readings != NULL) {
        fold_plain_run *run = &ctx->selection->readings->plain;
        if (style >= 2 && run->length == n && run->src == u[0].src) {
            read_plain(ctx, run, style, out);
            return;
        }
        run->length = n;
        run->src = u[0].src;
        run->count = 0;
        syl.save = run;
    }
    size_t stacks_bytes = 0;
    size_t strs_bytes = 0;
    if (n > TIBETAN_STACK_CAP) {
        if (n > SIZE_MAX / sizeof *syl.stacks || n > SIZE_MAX / (3u * sizeof(fold_str))) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        stacks_bytes = n * sizeof *syl.stacks;
        strs_bytes = n * 3u * sizeof(fold_str);
        syl.stacks = fold_internal_alloc(ctx->alloc, stacks_bytes, alignof(tibetan_stack));
        fold_str *strs = fold_internal_alloc(ctx->alloc, strs_bytes, alignof(fold_str));
        if (syl.stacks == NULL || strs == NULL) {
            if (syl.stacks != NULL) {
                fold_internal_free(ctx->alloc, syl.stacks, stacks_bytes, alignof(tibetan_stack));
            }
            if (strs != NULL) {
                fold_internal_free(ctx->alloc, strs, strs_bytes, alignof(fold_str));
            }
            out->status = FOLD_NO_MEMORY;
            return;
        }
        syl.letters = strs;
        syl.vowels = strs + n;
        syl.coda = strs + 2u * n;
    }

    tibetan_process(ctx, u, n, style, &syl, out);

    if (stacks_bytes > 0) {
        fold_internal_free(ctx->alloc, syl.stacks, stacks_bytes, alignof(tibetan_stack));
        fold_internal_free(ctx->alloc, syl.letters, strs_bytes, alignof(fold_str));
    }
}
