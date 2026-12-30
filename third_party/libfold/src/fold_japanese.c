#include "fold_internal.h"

enum {
    KANA_BUF_CAP = 32,
    KANA_READING_CAP = 256,
    HAN_STACK_CAP = 64,
    HAN_MAX_CHAR_READINGS = 16, /* The generator refuses more. */
    JA_OKU_MAX_KANA = 16,
    PINYIN_MAX_SPAN_OPTIONS = 64,
    PINYIN_MAX_WEIGHTED_ATTEMPTS = 256,
};

typedef struct kana_buf {
    char data[KANA_BUF_CAP];
    size_t len;
} kana_buf;

static bool is_ascii_vowel(char c) {
    return c == 'a' || c == 'i' || c == 'u' || c == 'e' || c == 'o';
}

static bool is_kana_unit(const fold_unit *u) {
    return fold_kind_of(u->entry) == FOLD_KIND_SCRIPT && fold_script_of(u->entry) == FOLD_SCRIPT_KANA;
}

static void kana_buf_append(kana_buf *b, const char *s, size_t n) {
    size_t avail = KANA_BUF_CAP - b->len;
    size_t copy = n < avail ? n : avail;
    if (copy > 0) {
        memcpy(b->data + b->len, s, copy);
        b->len += copy;
    }
}

static void kana_buf_view(kana_buf *b, fold_str_view v) {
    kana_buf_append(b, v.data, v.len);
}

static void kana_combine(const fold_tables *t, const fold_kana_info *syl, const fold_kana_info *small, kana_buf *r) {
    fold_str_view sm = fold_pool_view(t, small->wapuro);
    fold_str_view c = fold_pool_view(t, syl->consonant);
    char v = (char)syl->vowel;
    if (sm.len == 1 && sm.data[0] == v) {
        kana_buf_view(r, fold_pool_view(t, syl->wapuro));
        kana_buf_view(r, sm);
        return;
    }
    bool palatal = (c.len == 2 && c.data[0] == 's' && c.data[1] == 'h') ||
                   (c.len == 2 && c.data[0] == 'c' && c.data[1] == 'h') || (c.len == 1 && c.data[0] == 'j');
    if (sm.len > 0 && sm.data[0] == 'y') {
        kana_buf_view(r, c);
        if (palatal) {
            kana_buf_append(r, sm.data + 1, sm.len - 1);
        } else {
            kana_buf_view(r, sm);
        }
        return;
    }
    if (sm.len == 2 && sm.data[0] == 'w' && sm.data[1] == 'a') {
        kana_buf_view(r, c);
        kana_buf_view(r, sm);
        return;
    }
    if (v == 'i') {
        kana_buf_view(r, c);
        if (!palatal) {
            kana_buf_append(r, "y", 1);
        }
        kana_buf_view(r, sm);
        return;
    }
    if (v == 'u') {
        kana_buf_view(r, fold_pool_view(t, syl->combine));
        kana_buf_view(r, sm);
        return;
    }
    kana_buf_view(r, c);
    kana_buf_view(r, sm);
}

static void kana_geminate(kana_buf *r) {
    if (r->len == 0 || is_ascii_vowel(r->data[0]) || r->data[0] == 'n' || r->len + 1 > KANA_BUF_CAP) {
        return;
    }
    char prefix = r->data[0] == 'c' ? 't' : r->data[0];
    memmove(r->data + 1, r->data, r->len);
    r->data[0] = prefix;
    r->len += 1;
}

static bool kana_resolve_iteration(const fold_tables *t, const fold_unit *u, size_t k, int style, bool has_last,
                                   const fold_kana_info *last_info, fold_kana_info *info, fold_out *out,
                                   char *last_vowel) {
    if (style == 0) {
        uint32_t out_cp = info->hira != 0u ? info->hira : u[k].cp;
        fold_internal_out_put_cp(out, out_cp, u[k].src);
        *last_vowel = '\0';
        return false;
    }
    /* Skip the lower half of a two-char vertical repeat mark (U+3033/U+3034 + U+3035). */
    if (u[k].cp == U'〵' && k > 0 && (u[k - 1].cp == U'〳' || u[k - 1].cp == U'〴')) {
        return false;
    }
    if (!has_last) {
        return false;
    }
    if (info->kind == FOLD_KANA_VOICED_ITERATION && last_info->voiced != 0u) {
        fold_internal_kana_info(t, last_info->voiced, info);
    } else {
        *info = *last_info;
    }
    return true;
}

void fold_internal_kana(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    bool hepburn = style == 2;
    bool combines = style != 0;
    bool pending_gemination = false;
    bool has_last = false;
    fold_kana_info last_info = {0};
    char last_vowel = '\0';

    for (size_t k = 0; k < n; ++k) {
        if (!is_kana_unit(&u[k])) {
            fold_internal_emit_primary(t, &u[k], out);
            last_vowel = '\0';
            continue;
        }
        fold_kana_info info;
        fold_internal_kana_info(t, fold_payload_of(u[k].entry), &info);
        uint32_t src = u[k].src;
        switch ((fold_kana_kind)info.kind) {
        case FOLD_KANA_NONE:
        case FOLD_KANA_DAKUTEN:
        case FOLD_KANA_HANDAKUTEN:
            continue;
        case FOLD_KANA_LONG:
            if (style == 1 && last_vowel != '\0') {
                fold_internal_out_put_bytes(out, &last_vowel, 1u, src);
            }
            continue;
        case FOLD_KANA_SOKUON:
            pending_gemination = true;
            continue;
        case FOLD_KANA_ITERATION:
        case FOLD_KANA_VOICED_ITERATION:
            if (!kana_resolve_iteration(t, u, k, style, has_last, &last_info, &info, out, &last_vowel)) {
                continue;
            }
            break;
        case FOLD_KANA_SYLLABLE:
        case FOLD_KANA_MORAIC:
        case FOLD_KANA_SMALL:
            break;
        }
        if (k + 1 < n && is_kana_unit(&u[k + 1])) {
            fold_kana_info mark;
            fold_internal_kana_info(t, fold_payload_of(u[k + 1].entry), &mark);
            if (mark.kind == FOLD_KANA_DAKUTEN || mark.kind == FOLD_KANA_HANDAKUTEN) {
                uint32_t id = mark.kind == FOLD_KANA_DAKUTEN ? info.voiced : info.semivoiced;
                if (id != 0u) {
                    fold_internal_kana_info(t, id, &info);
                }
                ++k;
            }
        }
        kana_buf reading = {0};
        bool combined = false;
        if (combines && info.kind == FOLD_KANA_SYLLABLE && info.vowel != 0u && k + 1 < n && is_kana_unit(&u[k + 1])) {
            fold_kana_info small_info;
            fold_internal_kana_info(t, fold_payload_of(u[k + 1].entry), &small_info);
            if (small_info.kind == FOLD_KANA_SMALL) {
                kana_combine(t, &info, &small_info, &reading);
                combined = true;
                ++k;
            }
        }
        if (!combined) {
            kana_buf_view(&reading, fold_pool_view(t, hepburn ? info.hepburn : info.wapuro));
        }
        if (pending_gemination) {
            kana_geminate(&reading);
            pending_gemination = false;
        }
        last_info = info;
        has_last = true;
        if (hepburn && !combined && info.kind == FOLD_KANA_SYLLABLE && (info.consonant & 0xFFu) == 0u &&
            reading.len == 1 && last_vowel != '\0') {
            char v = reading.data[0];
            if ((v == last_vowel && v != 'i') || (last_vowel == 'o' && v == 'u')) {
                continue;
            }
        }
        fold_internal_out_put_bytes(out, reading.data, reading.len, src);
        last_vowel =
            reading.len > 0 && is_ascii_vowel(reading.data[reading.len - 1]) ? reading.data[reading.len - 1] : '\0';
    }
}

static bool is_iteration_mark(const fold_tables *t, uint32_t cp) {
    return fold_internal_rule_has(t, FOLD_SET_ZH_ITERATION_MARKS, cp);
}

static bool is_erhua(const fold_tables *t, uint32_t cp) {
    return fold_internal_rule_has(t, FOLD_SET_ZH_ERHUA_SUFFIXES, cp);
}

static bool is_han_entry(uint32_t entry) {
    return fold_script_of(entry) == FOLD_SCRIPT_HAN && fold_kind_of(entry) != FOLD_KIND_SCRIPT;
}

static void emit_surface(const fold_tables *t, uint32_t cp, uint32_t src, fold_out *out) {
    fold_unit unit = {
        .cp = cp,
        .entry = fold_internal_entry_for(t, cp),
        .src = src,
    };
    fold_internal_emit_primary(t, &unit, out);
}

static uint32_t simplified_han(const fold_tables *t, uint32_t cp) {
    uint32_t entry = fold_internal_entry_for(t, cp);
    fold_kind kind = fold_kind_of(entry);
    if (kind == FOLD_KIND_CHAR) {
        return fold_payload_of(entry);
    }
    if (kind == FOLD_KIND_POOL) {
        fold_str_view form = fold_pool_slice(t, fold_payload_of(entry), fold_length_of(entry));
        uint32_t decoded = 0;
        size_t consumed = fold_internal_decode_utf8(form.data, form.len, 0, &decoded);
        if (consumed > 0 && consumed == form.len) {
            return decoded;
        }
    }
    return cp;
}

typedef struct han_char_readings {
    uint16_t ids[HAN_MAX_CHAR_READINGS];
    uint32_t count;
} han_char_readings;

static void han_append_reading_id(han_char_readings *out, uint16_t id) {
    if (id == 0u || out->count >= HAN_MAX_CHAR_READINGS) {
        return;
    }
    for (uint32_t i = 0; i < out->count; ++i) {
        if (out->ids[i] == id) {
            return;
        }
    }
    out->ids[out->count++] = id;
}

static void han_collect_reading_list(const fold_tables *t, const fold_han_reading_list *rl, han_char_readings *out) {
    for (uint32_t i = 0; i < rl->count; ++i) {
        uint32_t idx = rl->offset + i;
        if (idx < t->han_reading_ids.count) {
            han_append_reading_id(out, fold_read_u16(t->han_reading_ids.data, (size_t)idx * 2u));
        }
    }
}

static void han_resolve_char_readings(const fold_tables *t, uint32_t cp, uint32_t simp_cp, han_char_readings *out) {
    out->count = 0;
    fold_han_reading_list own_rl;
    bool own_has_list = fold_internal_han_reading_list(t, cp, &own_rl);
    uint16_t own_def = 0;
    if (own_has_list) {
        han_collect_reading_list(t, &own_rl, out);
        if (out->count > 0u) {
            own_def = out->ids[0];
        }
    } else {
        own_def = fold_internal_han_pinyin_id(t, cp);
        han_append_reading_id(out, own_def);
    }

    if (simp_cp == cp) {
        simp_cp = fold_internal_rule_letter(t, FOLD_LETTERS_ZH_READING_VARIANTS, cp);
        if (simp_cp == 0u) {
            return;
        }
    }
    fold_han_reading_list simp_rl;
    bool simp_has_list = fold_internal_han_reading_list(t, simp_cp, &simp_rl);
    uint16_t simp_def = 0;
    if (simp_has_list && simp_rl.count > 0u && simp_rl.offset < t->han_reading_ids.count) {
        simp_def = fold_read_u16(t->han_reading_ids.data, (size_t)simp_rl.offset * 2u);
    } else {
        simp_def = fold_internal_han_pinyin_id(t, simp_cp);
    }
    if (own_has_list && own_def == simp_def) {
        return;
    }
    if (simp_has_list) {
        han_collect_reading_list(t, &simp_rl, out);
    }
    han_append_reading_id(out, fold_internal_han_pinyin_id(t, simp_cp));
}

static bool han_char_has_reading(const fold_tables *t, uint32_t cp, uint32_t simp_cp) {
    han_char_readings r;
    han_resolve_char_readings(t, cp, simp_cp, &r);
    return r.count > 0u;
}

typedef struct zh_segment {
    fold_word word;
    bool has_word;
    size_t first;
    size_t length;
} zh_segment;

typedef struct zh_run {
    const fold_unit *u;
    const uint32_t *cps;
    const uint32_t *simp_cps;
    size_t n;
    size_t run_start;
    bool wade;
    bool erhua_mode;
    bool both; /* Two ways to divide the run are both likely enough to keep. */
} zh_run;

typedef struct zh_span_option {
    bool use_forward;
    uint8_t *choices;
    size_t choice_len;
    fold_out rendered;
} zh_span_option;

typedef struct zh_span_state {
    const fold_ctx *ctx;
    const zh_run *run;
    const zh_segment *fwd;
    size_t fwd_len;
    const zh_segment *bwd;
    size_t bwd_len;
    zh_span_option options[PINYIN_MAX_SPAN_OPTIONS];
    size_t option_count;
    bool forward_added;
    bool failed;
} zh_span_state;

typedef struct space_mark {
    bool added;
    size_t text_pos;
    size_t idx_pos;
} space_mark;

static space_mark begin_token_space(const fold_ctx *ctx, fold_out *out, size_t run_start, uint32_t src) {
    space_mark mark = {0};
    if (ctx->token_spaces && out->len > run_start && out->text[out->len - 1] != ' ') {
        mark.added = true;
        mark.text_pos = out->len;
        mark.idx_pos = out->idx_len;
        fold_internal_out_put_cp(out, ' ', src);
    }
    return mark;
}

static void end_token_space(fold_out *out, space_mark mark) {
    if (mark.added && out->len == mark.text_pos + 1) {
        out->len = mark.text_pos;
        if (out->with_index) {
            out->idx_len = mark.idx_pos;
        }
    }
}

static bool zh_is_erhua_seg(const fold_tables *t, const zh_segment *segs, size_t i, const uint32_t *cps,
                            const uint32_t *simp_cps) {
    const zh_segment *seg = &segs[i];
    if (seg->first == 0 || seg->length != 1u || seg->has_word) {
        return false;
    }
    if (!is_erhua(t, cps[seg->first])) {
        return false;
    }
    size_t prev = seg->first - 1u;
    if (is_erhua(t, cps[prev])) {
        return false;
    }
    if (i > 0 && segs[i - 1u].has_word) {
        return true;
    }
    return han_char_has_reading(t, cps[prev], simp_cps[prev]);
}

static bool zh_find_erhua(const fold_tables *t, const zh_segment *segs, size_t count, const uint32_t *cps,
                          const uint32_t *simp_cps, size_t *out_pos) {
    for (size_t i = 0; i < count; ++i) {
        if (zh_is_erhua_seg(t, segs, i, cps, simp_cps)) {
            *out_pos = segs[i].first;
            return true;
        }
    }
    return false;
}

static zh_segment chinese_segment(const fold_tables *t, const char *keys, const size_t *offsets, size_t first,
                                  size_t length) {
    zh_segment seg = {.first = first, .length = length > 0 ? length : 1u, .has_word = length > 0};
    if (length > 0) {
        (void)fold_internal_find_word(t, &t->zh_words, keys + offsets[first], offsets[first + length] - offsets[first],
                                      &seg.word);
    }
    return seg;
}

static bool has_han_prefix(const fold_tables *t, fold_rule_sequence list, const char *key, size_t bytes) {
    uint32_t count = fold_internal_rule_count(t, list);
    for (uint32_t i = 0; i < count; ++i) {
        fold_str_view entry = fold_internal_rule_sequence(t, list, i);
        if (entry.len <= bytes && memcmp(key, entry.data, entry.len) == 0) {
            return true;
        }
    }
    return false;
}

static bool place_reading(fold_str_view reading) {
    return reading.len >= 6 && memcmp(reading.data, "place:", 6) == 0;
}

/* The name starts on the last letter of a possible title. Allow a directional qualifier before the street kind. */
static bool place_shape(const fold_tables *t, const uint32_t *cp, size_t n, const char *keys, const size_t *offsets,
                        size_t first) {
    if (first + 2 >= n) {
        return false;
    }
    uint32_t kind = cp[first + 2];
    if (fold_internal_rule_has(t, FOLD_SET_ZH_PLACE_KINDS, kind) ||
        (first + 3 < n && fold_internal_rule_has(t, FOLD_SET_ZH_PLACE_DIRECTIONS, kind) &&
         fold_internal_rule_has(t, FOLD_SET_ZH_PLACE_KINDS, cp[first + 3]))) {
        return true;
    }
    for (size_t k = first + 2; k < n && k <= first + 5; ++k) {
        if (k > first + 2 && !fold_internal_rule_has(t, FOLD_SET_ZH_PLACE_QUALIFIERS, cp[k - 1])) {
            continue;
        }
        if (has_han_prefix(t, FOLD_SEQUENCE_ZH_PLACE_ENDINGS, keys + offsets[k], offsets[n] - offsets[k])) {
            return true;
        }
    }
    return false;
}

/* With disjoint dictionary matches the two greedy scans give the same division. Changes below only
 * remove matches, so a potential overlap can safely send the run through both scans. */
static bool chinese_word_lengths(const fold_tables *t, const char *keys, const size_t *offsets, const uint32_t *cps,
                                 const uint32_t *simp, size_t n, uint64_t *lengths) {
    const uint64_t pair = UINT64_C(1) << 2;
    uint64_t previous = 0;
    bool overlap = false;
    for (size_t k = 0; k < n; ++k) {
        lengths[k] = fold_internal_word_lengths(t, &t->zh_words, t->chinese_longest, keys, offsets, n, k);
        if (lengths[k] != 0u && (previous > 1u || (lengths[k] & (lengths[k] - 1u)) != 0u)) {
            overlap = true;
        }
        previous = (previous | lengths[k]) >> 1;
        if (k > 0 && k + 1 < n && (lengths[k] & pair) && is_erhua(t, cps[k + 1]) &&
            fold_internal_rule_pair(t, FOLD_PAIRS_ZH_ERHUA_STEMS, simp[k - 1], simp[k])) {
            lengths[k] &= ~pair;
        }
        if (k == 0 || k + 1 >= n || !(lengths[k - 1] & pair) ||
            !fold_internal_rule_has(t, FOLD_SET_ZH_TITLE_FINALS, simp[k])) {
            continue;
        }
        bool title =
            fold_internal_rule_has(t, FOLD_SET_ZH_TITLE_PREDICATES, simp[k + 1]) ||
            has_han_prefix(t, FOLD_SEQUENCE_ZH_TITLE_CONTINUATIONS, keys + offsets[k + 1], offsets[n] - offsets[k + 1]);
        bool place = false;
        for (size_t len = 2; len <= t->chinese_longest && (lengths[k] >> len) != 0; ++len) {
            if (((lengths[k] >> len) & 1u) != 0) {
                zh_segment word = chinese_segment(t, keys, offsets, k, len);
                if (place_reading(fold_pool_view(t, word.word.value))) {
                    place = true;
                    if (title) {
                        lengths[k] &= ~(UINT64_C(1) << len);
                    }
                }
            }
        }
        if (!title && fold_internal_rule_has(t, FOLD_SET_ZH_PLACE_SUFFIXES, simp[k - 1]) &&
            (place || place_shape(t, simp, n, keys, offsets, k))) {
            lengths[k - 1] &= ~pair;
        }
    }
    return overlap;
}

/* Take the longest word at each position from the start. lengths holds the word lengths found at each letter. */
static size_t segment_chinese_forward(const fold_tables *t, const char *keys, const size_t *offsets, size_t n,
                                      const uint64_t *lengths, zh_segment *segs) {
    size_t count = 0;
    for (size_t first = 0; first < n; first += segs[count++].length) {
        size_t length = lengths[first] != 0u ? t->chinese_longest : 0;
        while (length > 0 && ((lengths[first] >> length) & 1u) == 0u) {
            --length;
        }
        segs[count] = chinese_segment(t, keys, offsets, first, length);
    }
    return count;
}

/* The last letter of a listed title of three letters or more can begin the next word instead, as in 白蛇 传说. Returns
 * where the longest such title that ends at k begins, or k. */
static size_t title_start(const fold_tables *t, const uint32_t *simp, size_t n, const uint64_t *lengths, size_t k) {
    if (t->chinese_longest == 0u || k + 1 >= n ||
        !fold_internal_rule_pair(t, FOLD_PAIRS_ZH_TITLE_RELEASES, simp[k], simp[k + 1])) {
        return k;
    }
    size_t reach = t->chinese_longest - 1u < k ? t->chinese_longest - 1u : k;
    for (size_t back = reach; back >= 2; --back) {
        if (((lengths[k - back] >> (back + 1u)) & 1u) != 0u) {
            return k - back;
        }
    }
    return k;
}

/* Take out the words that run into such a title. Returns whether there is any title. */
static bool protect_titles(const fold_tables *t, const uint32_t *simp, size_t n, uint64_t *lengths) {
    bool any = false;
    for (size_t k = 2; k + 1 < n; ++k) {
        size_t start = title_start(t, simp, n, lengths, k);
        any = any || start < k;
        for (size_t back = 1; start < k && back <= start && back < t->chinese_longest; ++back) {
            lengths[start - back] &= (UINT64_C(2) << back) - 1u;
        }
    }
    return any;
}

static void release_titles(const fold_tables *t, const uint32_t *simp, size_t n, uint64_t *lengths) {
    for (size_t k = 2; k + 1 < n; ++k) {
        for (size_t start = title_start(t, simp, n, lengths, k); start < k;
             start = title_start(t, simp, n, lengths, k)) {
            lengths[start] &= ~(UINT64_C(1) << (k - start + 1u));
        }
    }
}

/* Take the longest word that ends at each position, from the end. */
static size_t segment_chinese_backward(const fold_tables *t, const char *keys, const size_t *offsets, size_t n,
                                       const uint64_t *lengths, zh_segment *segs) {
    size_t count = 0;
    for (size_t end = n; end > 0; end -= segs[count++].length) {
        size_t length = t->chinese_longest < end ? (size_t)t->chinese_longest : end;
        while (length > 0 && ((lengths[end - length] >> length) & 1u) == 0u) {
            --length;
        }
        segs[count] = chinese_segment(t, keys, offsets, length > 0 ? end - length : end - 1u, length);
    }
    for (size_t i = 0; i < count / 2u; ++i) {
        zh_segment tmp = segs[i];
        segs[i] = segs[count - 1 - i];
        segs[count - 1 - i] = tmp;
    }
    return count;
}

static size_t single_char_count(const zh_segment *segs, size_t count) {
    size_t singles = 0;
    for (size_t i = 0; i < count; ++i) {
        if (segs[i].length == 1) {
            ++singles;
        }
    }
    return singles;
}

static size_t function_word_count(const fold_tables *t, const zh_segment *segs, size_t count,
                                  const uint32_t *simp_cps) {
    size_t funcs = 0;
    for (size_t i = 0; i < count; ++i) {
        if (segs[i].length == 1 && fold_internal_rule_has(t, FOLD_SET_ZH_FUNCTION_WORDS, simp_cps[segs[i].first])) {
            ++funcs;
        }
    }
    return funcs;
}

static bool same_segment(const zh_segment *a, const zh_segment *b) {
    return a->first == b->first && a->length == b->length;
}

static bool taiwan_reading(fold_str_view reading) {
    return reading.len >= 3 && memcmp(reading.data, "tw:", 3) == 0;
}

static bool prefer_word_alternate(const fold_tables *t, const zh_run *run, const zh_segment *seg) {
    if (seg->length != 2 || (seg->word.alternate & 0xFFu) == 0u) {
        return false;
    }
    size_t i = seg->first;
    return fold_internal_rule_pair(t, FOLD_PAIRS_ZH_ORIGINAL_WORD_ALTERNATE, run->cps[i], run->cps[i + 1]) ||
           (i + 2 < run->n &&
            fold_internal_rule_pair(t, FOLD_PAIRS_ZH_PLACE_WORD_ALTERNATE, run->simp_cps[i], run->simp_cps[i + 1]) &&
            fold_internal_rule_has(t, FOLD_SET_ZH_PLACE_SUFFIXES, run->simp_cps[i + 2]));
}

static bool prefer_second_character(const fold_tables *t, const zh_run *run, size_t i) {
    const uint32_t *cp = run->simp_cps;
    if (i + 1 < run->n) {
        uint32_t next = cp[i + 1];
        if (i >= 2 && fold_internal_rule_has(t, FOLD_SET_ZH_ADVERB_PARTICLES, cp[i]) &&
            fold_internal_rule_pair(t, FOLD_PAIRS_ZH_ADVERB_ENDINGS, cp[i - 2], cp[i - 1])) {
            return true;
        }
        if (fold_internal_rule_pair(t, FOLD_PAIRS_ZH_PREFER_SECOND_BEFORE, cp[i], next) ||
            (i == 0 && fold_internal_rule_pair(t, FOLD_PAIRS_ZH_PREFER_SECOND_AT_START, cp[i], next)) ||
            (i + 2 == run->n && fold_internal_rule_pair(t, FOLD_PAIRS_ZH_PREFER_SECOND_AT_END, cp[i], next))) {
            return true;
        }
    }
    return i > 0 && fold_internal_rule_pair(t, FOLD_PAIRS_ZH_PREFER_SECOND_AFTER, cp[i], cp[i - 1]);
}

/* The table is sorted by key followed by '='. Compare the separator too, so a short key cannot match a prefix. */
static fold_str_view han_spelling(const fold_tables *t, fold_rule_sequence table, const char *key, size_t len) {
    uint32_t lo = 0;
    uint32_t hi = fold_internal_rule_count(t, table);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        fold_str_view row = fold_internal_rule_sequence(t, table, mid);
        int cmp = memcmp(row.data, key, row.len < len ? row.len : len);
        if (cmp == 0) {
            cmp = row.len <= len ? -1 : (int)(unsigned char)row.data[len] - '=';
        }
        if (cmp == 0) {
            return (fold_str_view){.data = row.data + len + 1, .len = row.len - len - 1};
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return (fold_str_view){0};
}

static void chinese_syllable(const fold_ctx *ctx, const zh_run *run, const char *text, size_t len, uint32_t src,
                             fold_out *out) {
    if (run->wade) {
        fold_str_view spelling = han_spelling(ctx->tables, FOLD_SEQUENCE_ZH_WADE_GILES, text, len);
        if (spelling.len > 0) {
            fold_internal_out_put_bytes(out, spelling.data, spelling.len, src);
            return;
        }
    }
    fold_internal_out_put_bytes(out, text, len, src);
}

static void emit_chinese_segment(const fold_ctx *ctx, const zh_run *run, const zh_segment *seg, uint8_t choice,
                                 bool is_erhua, const han_char_readings *readings, fold_out *out) {
    const fold_tables *t = ctx->tables;
    if (seg->has_word) {
        size_t m = 0;
        bool alternate = (choice != 0u) != prefer_word_alternate(t, run, seg);
        fold_str_view reading = fold_pool_view(t, alternate ? seg->word.alternate : seg->word.value);
        size_t pos = alternate && taiwan_reading(reading) ? 3u : 0u;
        if (!alternate && place_reading(reading)) {
            pos = 6u;
        }
        for (;;) {
            const char *space = pos < reading.len ? memchr(reading.data + pos, ' ', reading.len - pos) : NULL;
            size_t next = space != NULL ? (size_t)(space - reading.data) : reading.len;
            size_t syl_len = next - pos;
            size_t idx = seg->first + (m < seg->length - 1 ? m : seg->length - 1);
            uint32_t src = run->u[idx].src;
            space_mark mark = begin_token_space(ctx, out, run->run_start, src);
            chinese_syllable(ctx, run, reading.data + pos, syl_len, src, out);
            end_token_space(out, mark);
            ++m;
            if (space == NULL) {
                break;
            }
            pos = next + 1;
        }
        return;
    }

    size_t j = seg->first;
    if (is_erhua && run->erhua_mode && choice == 0u && out->len > run->run_start && out->text[out->len - 1] != ' ') {
        fold_internal_out_put_bytes(out, "r", 1u, run->u[j].src);
        return;
    }

    uint16_t pinyin_id = 0;
    if (readings->count > 0u) {
        uint32_t pick = (uint32_t)choice < readings->count ? (uint32_t)choice : 0u;
        if (readings->count > 1u && pick < 2u && prefer_second_character(t, run, j)) {
            pick = 1u - pick;
        }
        pinyin_id = readings->ids[pick];
    }
    space_mark mark = begin_token_space(ctx, out, run->run_start, run->u[j].src);
    if (pinyin_id > 0u && pinyin_id < t->pinyin.count) {
        fold_str py = fold_read_u32(t->pinyin.data, (size_t)pinyin_id * 4u);
        fold_str_view syllable = fold_pool_view(t, py);
        chinese_syllable(ctx, run, syllable.data, syllable.len, run->u[j].src, out);
    } else {
        emit_surface(t, run->cps[j], run->u[j].src, out);
    }
    end_token_space(out, mark);
}

static bool regional_word(const fold_tables *t, const zh_run *run, const zh_segment *seg) {
    /* A spelling that already prefers the regional form keeps its ordinary alternative independent. */
    return taiwan_reading(fold_pool_view(t, seg->word.alternate)) && !prefer_word_alternate(t, run, seg);
}

/* Alternate parses enumerate independent choices only. The main parse supplies the regional reading. */
static bool independent_word_choice(const fold_tables *t, const zh_run *run, const zh_segment *seg) {
    return (seg->word.alternate & 0xFFu) != 0u && !regional_word(t, run, seg);
}

static void emit_chinese_span(const fold_ctx *ctx, const zh_run *run, const zh_segment *segs, size_t count,
                              const uint8_t *choices, fold_out *out) {
    const fold_tables *t = ctx->tables;
    size_t pos = 0;
    for (size_t i = 0; i < count; ++i) {
        const zh_segment *seg = &segs[i];
        uint8_t choice = 0;
        bool poly = seg->has_word && independent_word_choice(t, run, seg);
        han_char_readings readings;
        if (!seg->has_word) {
            han_resolve_char_readings(t, run->cps[seg->first], run->simp_cps[seg->first], &readings);
            poly = readings.count > 1u;
        }
        if (poly) {
            choice = choices[pos++];
        }
        bool is_erhua = zh_is_erhua_seg(t, segs, i, run->cps, run->simp_cps);
        emit_chinese_segment(ctx, run, seg, choice, is_erhua, &readings, out);
    }
}

static void emit_segment_with_plan(const fold_ctx *ctx, const zh_run *run, const zh_segment *seg, bool is_erhua,
                                   fold_out *out) {
    const fold_tables *t = ctx->tables;
    uint8_t choice = 0;
    han_char_readings readings;
    if (seg->has_word) {
        if ((seg->word.alternate & 0xFFu) != 0u && ctx->pinyin != NULL) {
            bool regional = regional_word(t, run, seg);
            /* Regional words have one independent choice. A single additional row selects all their alternates. */
            if (!regional || !ctx->pinyin->expand_tied) {
                fold_internal_plan_position(ctx->pinyin, regional ? 1u : 2u, run->u[seg->first].src, 0u);
                if (!ctx->pinyin->counting) {
                    choice = fold_internal_plan_choice(ctx->pinyin, ctx->variant);
                }
            }
        }
    } else {
        han_resolve_char_readings(t, run->cps[seg->first], run->simp_cps[seg->first], &readings);
        if (ctx->pinyin != NULL && readings.count > 1u) {
            fold_internal_plan_position(ctx->pinyin, readings.count, run->u[seg->first].src, 0u);
            if (!ctx->pinyin->counting) {
                choice = fold_internal_plan_choice(ctx->pinyin, ctx->variant);
            }
        }
    }
    if (ctx->pinyin == NULL || !ctx->pinyin->counting) {
        emit_chinese_segment(ctx, run, seg, choice, is_erhua, &readings, out);
    }
}

static size_t collect_span_radices(const fold_tables *t, const zh_run *run, const zh_segment *segs, size_t count,
                                   uint32_t *radices) {
    size_t rlen = 0;
    for (size_t i = 0; i < count; ++i) {
        const zh_segment *seg = &segs[i];
        if (seg->has_word) {
            if (independent_word_choice(t, run, seg)) {
                radices[rlen++] = 2u;
            }
        } else {
            han_char_readings readings;
            han_resolve_char_readings(t, run->cps[seg->first], run->simp_cps[seg->first], &readings);
            if (readings.count > 1u) {
                radices[rlen++] = readings.count;
            }
        }
    }
    return rlen;
}

static bool span_add_option(zh_span_state *st, bool use_forward, const uint8_t *choice, size_t choice_len) {
    if (st->failed || st->option_count >= PINYIN_MAX_SPAN_OPTIONS) {
        return false;
    }
    const zh_segment *segs = use_forward ? st->fwd : st->bwd;
    size_t seg_count = use_forward ? st->fwd_len : st->bwd_len;
    zh_run probe_run = *st->run;
    probe_run.run_start = 0u;
    probe_run.erhua_mode = true; /* Two divisions can differ in the suffix alone. */
    fold_out probe;
    fold_internal_out_init(&probe, st->ctx->alloc, false, seg_count * 8u);
    emit_chinese_span(st->ctx, &probe_run, segs, seg_count, choice, &probe);
    if (probe.status != FOLD_OK) {
        fold_internal_out_deinit(&probe);
        st->failed = true;
        return false;
    }
    for (size_t i = 0; i < st->option_count; ++i) {
        const fold_out *prev = &st->options[i].rendered;
        if (prev->len == probe.len && (probe.len == 0 || memcmp(prev->text, probe.text, probe.len) == 0)) {
            fold_internal_out_deinit(&probe);
            return st->option_count < PINYIN_MAX_SPAN_OPTIONS;
        }
    }
    uint8_t *saved_choices = NULL;
    if (choice_len > 0) {
        saved_choices = fold_internal_alloc(st->ctx->alloc, choice_len, 1);
        if (saved_choices == NULL) {
            fold_internal_out_deinit(&probe);
            st->failed = true;
            return false;
        }
        memcpy(saved_choices, choice, choice_len);
    }
    st->options[st->option_count++] = (zh_span_option){
        .use_forward = use_forward,
        .choices = saved_choices,
        .choice_len = choice_len,
        .rendered = probe,
    };
    if (use_forward) {
        st->forward_added = true;
    }
    return st->option_count < PINYIN_MAX_SPAN_OPTIONS;
}

static void span_emit_uniform(zh_span_state *st, bool use_forward, const uint32_t *radices, size_t rlen,
                              uint8_t *choice) {
    if (rlen > 0) {
        memset(choice, 0, rlen);
    }
    if (!span_add_option(st, use_forward, choice, rlen) || rlen == 0) {
        return;
    }
    uint32_t max_radix = 1u;
    for (size_t i = 0; i < rlen; ++i) {
        if (radices[i] > max_radix) {
            max_radix = radices[i];
        }
    }
    for (uint32_t k = 1u; k < max_radix; ++k) {
        for (size_t i = 0; i < rlen; ++i) {
            choice[i] = k < radices[i] ? (uint8_t)k : 0u;
        }
        if (!span_add_option(st, use_forward, choice, rlen)) {
            return;
        }
    }
}

static void span_emit_weighted(zh_span_state *st, bool use_forward, const uint32_t *radices, size_t rlen,
                               uint8_t *choice, uint32_t *phase) {
    if (rlen == 0) {
        return;
    }
    int attempts = 0;
    bool keep_going = true;
    for (size_t weight = 1; weight <= rlen && keep_going && attempts < PINYIN_MAX_WEIGHTED_ATTEMPTS; ++weight) {
        memset(choice, 0, rlen);
        size_t at = 0;
        size_t rem = weight;
        phase[0] = 1u;
        for (;;) {
            if (!keep_going || attempts >= PINYIN_MAX_WEIGHTED_ATTEMPTS) {
                break;
            }
            if (at == rlen) {
                if (rem == 0) {
                    ++attempts;
                    keep_going = span_add_option(st, use_forward, choice, rlen);
                }
                if (at == 0) {
                    break;
                }
                --at;
                if (choice[at] != 0u) {
                    choice[at] = 0u;
                    ++rem;
                }
                continue;
            }
            if (rlen - at < rem) {
                if (at == 0) {
                    break;
                }
                --at;
                if (choice[at] != 0u) {
                    choice[at] = 0u;
                    ++rem;
                }
                continue;
            }
            uint32_t p = phase[at];
            if (rem > 0 && p < radices[at]) {
                choice[at] = (uint8_t)p;
                phase[at] = p + 1u;
                --rem;
                ++at;
                if (at < rlen) {
                    phase[at] = rem > 0 ? 1u : radices[at];
                }
                continue;
            }
            if (p <= radices[at]) {
                choice[at] = 0u;
                phase[at] = radices[at] + 1u;
                ++at;
                if (at < rlen) {
                    phase[at] = rem > 0 ? 1u : radices[at];
                }
                continue;
            }
            if (at == 0) {
                break;
            }
            --at;
            if (choice[at] != 0u) {
                choice[at] = 0u;
                ++rem;
            }
        }
    }
}

static void resolve_tied_span(const fold_ctx *ctx, const zh_run *run, const zh_segment *fwd, size_t fwd_len,
                              const zh_segment *bwd, size_t bwd_len, fold_out *out) {
    size_t max_segs = fwd_len > bwd_len ? fwd_len : bwd_len;
    uint32_t rad_stack[HAN_STACK_CAP * 2];
    uint32_t phase_stack[HAN_STACK_CAP];
    uint8_t choice_stack[HAN_STACK_CAP];
    uint32_t *b_rad = rad_stack;
    uint32_t *f_rad = rad_stack + HAN_STACK_CAP;
    uint32_t *phase = phase_stack;
    uint8_t *choice = choice_stack;
    size_t scratch_bytes = 0;
    size_t choice_bytes = 0;

    if (max_segs > HAN_STACK_CAP) {
        if (max_segs > SIZE_MAX / (3u * sizeof(uint32_t))) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        scratch_bytes = max_segs * 3u * sizeof(uint32_t);
        choice_bytes = max_segs;
        b_rad = fold_internal_alloc(ctx->alloc, scratch_bytes, alignof(uint32_t));
        choice = fold_internal_alloc(ctx->alloc, choice_bytes, 1);
        if (b_rad == NULL || choice == NULL) {
            if (b_rad != NULL) {
                fold_internal_free(ctx->alloc, b_rad, scratch_bytes, alignof(uint32_t));
            }
            if (choice != NULL) {
                fold_internal_free(ctx->alloc, choice, choice_bytes, 1);
            }
            out->status = FOLD_NO_MEMORY;
            return;
        }
        f_rad = b_rad + max_segs;
        phase = b_rad + 2u * max_segs;
    }

    size_t b_rlen = collect_span_radices(ctx->tables, run, bwd, bwd_len, b_rad);
    size_t f_rlen = collect_span_radices(ctx->tables, run, fwd, fwd_len, f_rad);

    zh_span_state st = {
        .ctx = ctx,
        .run = run,
        .fwd = fwd,
        .fwd_len = fwd_len,
        .bwd = bwd,
        .bwd_len = bwd_len,
    };
    span_emit_uniform(&st, false, b_rad, b_rlen, choice);
    span_emit_weighted(&st, false, b_rad, b_rlen, choice, phase);
    uint32_t primary_count = (uint32_t)st.option_count;
    if (!st.failed && st.option_count < PINYIN_MAX_SPAN_OPTIONS) {
        span_emit_uniform(&st, true, f_rad, f_rlen, choice);
    }
    if (!st.failed && st.option_count < PINYIN_MAX_SPAN_OPTIONS) {
        span_emit_weighted(&st, true, f_rad, f_rlen, choice, phase);
    }

    if (st.failed) {
        out->status = FOLD_NO_MEMORY;
    } else if (!st.forward_added) {
        for (size_t k = 0; k < bwd_len; ++k) {
            bool is_erhua = zh_is_erhua_seg(ctx->tables, bwd, k, run->cps, run->simp_cps);
            emit_segment_with_plan(ctx, run, &bwd[k], is_erhua, out);
        }
    } else {
        fold_internal_plan_position(ctx->pinyin, (uint32_t)st.option_count, run->u[bwd[0].first].src, primary_count);
        if (!ctx->pinyin->counting) {
            uint8_t pick = fold_internal_plan_choice(ctx->pinyin, ctx->variant);
            const zh_span_option *sel = &st.options[pick];
            const zh_segment *segs = sel->use_forward ? fwd : bwd;
            size_t seg_count = sel->use_forward ? fwd_len : bwd_len;
            emit_chinese_span(ctx, run, segs, seg_count, sel->choices, out);
        }
    }

    for (size_t i = 0; i < st.option_count; ++i) {
        if (st.options[i].choices != NULL) {
            fold_internal_free(ctx->alloc, st.options[i].choices, st.options[i].choice_len, 1);
        }
        fold_internal_out_deinit(&st.options[i].rendered);
    }
    if (scratch_bytes > 0) {
        fold_internal_free(ctx->alloc, b_rad, scratch_bytes, alignof(uint32_t));
        fold_internal_free(ctx->alloc, choice, choice_bytes, 1);
    }
}

static void emit_chinese_tied(const fold_ctx *ctx, const zh_run *run, const zh_segment *fwd, size_t fwd_len,
                              const zh_segment *bwd, size_t bwd_len, fold_out *out) {
    if (ctx->pinyin == NULL || !ctx->pinyin->expand_tied) {
        if (ctx->pinyin != NULL && ctx->pinyin->counting && !ctx->pinyin->has_tied_span) {
            for (size_t i = 0; i < bwd_len; ++i) {
                if (!same_segment(&fwd[i], &bwd[i])) {
                    ctx->pinyin->has_tied_span = true;
                    break;
                }
            }
        }
        for (size_t i = 0; i < bwd_len; ++i) {
            bool is_erhua = zh_is_erhua_seg(ctx->tables, bwd, i, run->cps, run->simp_cps);
            emit_segment_with_plan(ctx, run, &bwd[i], is_erhua, out);
        }
        return;
    }

    for (size_t fi = 0, bi = 0; fi < fwd_len && bi < bwd_len;) {
        if (same_segment(&fwd[fi], &bwd[bi])) {
            bool is_erhua = zh_is_erhua_seg(ctx->tables, bwd, bi, run->cps, run->simp_cps);
            emit_segment_with_plan(ctx, run, &bwd[bi], is_erhua, out);
            ++fi;
            ++bi;
            continue;
        }
        size_t f_end = fi + 1;
        size_t b_end = bi + 1;
        while (fwd[f_end - 1].first + fwd[f_end - 1].length != bwd[b_end - 1].first + bwd[b_end - 1].length) {
            if (fwd[f_end - 1].first + fwd[f_end - 1].length < bwd[b_end - 1].first + bwd[b_end - 1].length) {
                ++f_end;
            } else {
                ++b_end;
            }
        }
        resolve_tied_span(ctx, run, fwd + fi, f_end - fi, bwd + bi, b_end - bi, out);
        fi = f_end;
        bi = b_end;
    }
}

/* Where the letter k of a run comes from; for k == n, where the run ends. */
static uint32_t run_source(const fold_ctx *ctx, const fold_unit *u, size_t n, size_t k) {
    return k < n ? u[k].src : ctx->graph->run_source_end;
}

/* The node before letter k of a run, which is that of the source position where the letter is the first there. */
static uint32_t run_node(const fold_ctx *ctx, const fold_unit *u, size_t n, size_t k) {
    fold_graph *g = ctx->graph;
    if (k == 0 || k == n || g->status != FOLD_OK) {
        return k == 0 ? g->run_from : g->run_to;
    }
    return !g->own_nodes && u[k].src > u[k - 1].src
               ? fold_internal_graph_cut(g, u[k].src)
               : fold_internal_graph_node(g, u[k].src, g->nodes[g->run_from].rank + (uint32_t)k);
}

/* The regional choice links separate Han runs and requires the ordinary division and the full er spelling. */
enum {
    ZH_REGION_WORD = FOLD_STYLE_HAN_REGION / 8,
    ZH_REGION_SHIFT = (FOLD_STYLE_HAN_REGION % 8) * FOLD_MAX_STYLES,
};

static uint64_t regional_style(uint64_t styles, bool taiwan) {
    uint64_t allowed = taiwan ? UINT64_C(2) : UINT64_C(1);
    return styles & (~(UINT64_C(255) << ZH_REGION_SHIFT) | (allowed << ZH_REGION_SHIFT));
}

/* Add one way to read the segments between two nodes, with every choice each segment has. The places inside belong to
 * this way alone, since another way to divide the same letters can have different readings on either side of them. */
static void add_chinese_parse(const fold_ctx *ctx, const zh_run *run, const zh_segment *segs, size_t first,
                              size_t count, uint32_t from, uint32_t to, size_t first_edge, fold_out *out) {
    fold_graph *g = ctx->graph;
    bool own_nodes = g->own_nodes;
    g->own_nodes = true;
    for (size_t i = first; i < first + count; ++i) {
        const zh_segment *seg = &segs[i];
        size_t end = seg->first + seg->length;
        uint32_t next = i + 1 < first + count ? run_node(ctx, run->u, run->n, end) : to;
        uint32_t src = run->u[seg->first].src;
        uint32_t src_end = run_source(ctx, run->u, run->n, end);
        if (run->erhua_mode && zh_is_erhua_seg(ctx->tables, segs, i, run->cps, run->simp_cps)) {
            fold_internal_graph_glue(g, first_edge, from, next, 'r', src_end);
            from = next;
            continue;
        }
        uint32_t readings = 1;
        han_char_readings own;
        if (seg->has_word) {
            readings = (seg->word.alternate & 0xFFu) != 0u ? 2u : 1u;
        } else {
            han_resolve_char_readings(ctx->tables, run->cps[seg->first], run->simp_cps[seg->first], &own);
            readings = own.count > 1u ? own.count : 1u;
        }
        bool regional = seg->has_word && readings > 1 && regional_word(ctx->tables, run, seg);
        uint64_t styles = g->styles.bits[ZH_REGION_WORD];
        for (uint32_t choice = 0; choice < readings; ++choice) {
            if (regional || choice != 0) {
                uint64_t selected = regional_style(styles, regional && choice != 0);
                if (((selected >> ZH_REGION_SHIFT) & 255u) == 0) {
                    continue;
                }
                g->styles.bits[ZH_REGION_WORD] = selected;
            }
            fold_out_mark mark = fold_internal_out_mark(out);
            emit_chinese_segment(ctx, run, seg, (uint8_t)choice, false, &own, out);
            if (!fold_internal_graph_words(g, out, mark, from, next, src, src_end, g->kind, seg->has_word)) {
                fold_internal_graph_silence(g, from, next, src, src_end);
            }
            g->styles.bits[ZH_REGION_WORD] = styles;
        }
        from = next;
    }
    g->own_nodes = own_nodes;
}

/* Add a run to the graph: both parses where they tie, and the whole run once more for the suffix r where it has one. */
static void add_chinese_run(const fold_ctx *ctx, zh_run *run, const zh_segment *fwd, size_t fwd_len,
                            const zh_segment *bwd, size_t bwd_len, fold_out *out) {
    fold_graph *g = ctx->graph;
    size_t erhua_pos = 0;
    bool has_erhua = zh_find_erhua(ctx->tables, bwd, bwd_len, run->cps, run->simp_cps, &erhua_pos) ||
                     (fwd != bwd && zh_find_erhua(ctx->tables, fwd, fwd_len, run->cps, run->simp_cps, &erhua_pos));
    uint64_t styles = g->styles.bits[ZH_REGION_WORD];
    for (int mode = 0; mode <= (has_erhua ? 1 : 0); ++mode) {
        run->erhua_mode = mode == 1;
        uint64_t parse_styles = run->erhua_mode ? regional_style(styles, false) : styles;
        g->styles.bits[ZH_REGION_WORD] = parse_styles;
        g->own_nodes = run->erhua_mode;
        size_t first_edge = g->edge_count;
        uint32_t from = g->run_from;
        for (size_t fi = 0, bi = 0; fi < fwd_len && bi < bwd_len;) {
            size_t f_end = fi + 1;
            size_t b_end = bi + 1;
            size_t f_cut = fwd[fi].first + fwd[fi].length;
            size_t b_cut = bwd[bi].first + bwd[bi].length;
            while (f_cut != b_cut) {
                if (f_cut < b_cut) {
                    f_cut += fwd[f_end++].length;
                } else {
                    b_cut += bwd[b_end++].length;
                }
            }
            uint32_t to = run_node(ctx, run->u, run->n, b_cut);
            add_chinese_parse(ctx, run, bwd, bi, b_end - bi, from, to, first_edge, out);
            if (!same_segment(&fwd[fi], &bwd[bi])) {
                g->styles.bits[ZH_REGION_WORD] = regional_style(styles, false);
                add_chinese_parse(ctx, run, fwd, fi, f_end - fi, from, to, first_edge, out);
                g->styles.bits[ZH_REGION_WORD] = parse_styles;
            }
            from = to;
            fi = f_end;
            bi = b_end;
        }
    }
    g->styles.bits[ZH_REGION_WORD] = styles;
    g->own_nodes = false;
    for (size_t begin = 0; begin < run->n; ++begin) {
        size_t end = begin;
        while (end < run->n && han_char_has_reading(ctx->tables, run->cps[end], run->simp_cps[end])) {
            ++end;
        }
        if (end >= begin + 2u && end <= begin + FOLD_MAX_JOINED_CHOICES) {
            fold_internal_graph_join(g, run_node(ctx, run->u, run->n, begin), run_node(ctx, run->u, run->n, end),
                                     &out->conventions);
        }
        begin = end;
    }
}

static bool different_boundary(const fold_tables *t, const zh_segment *left, const zh_segment *right) {
    fold_str_view a = fold_pool_view(t, left->word.value);
    fold_str_view b = fold_pool_view(t, right->word.value);
    size_t begin = a.len;
    while (begin > 0 && a.data[begin - 1] != ' ') {
        begin--;
    }
    size_t first = place_reading(b) ? 6u : 0u;
    const char *end = memchr(b.data + first, ' ', b.len - first);
    return end != NULL && ((size_t)(end - (b.data + first)) != a.len - begin ||
                           memcmp(a.data + begin, b.data + first, a.len - begin) != 0);
}

/* Two words compete for one character at a boundary, as in 音乐 和 or 音 乐和.
 * A shorter word inside a longer one does not count as a crossing. */
static bool crossing_words(const fold_tables *t, const zh_segment *a, size_t na, const zh_segment *b, size_t nb) {
    size_t i = 0;
    size_t j = 0;
    while (i < na && j < nb) {
        size_t stop_a = a[i].first + a[i].length;
        size_t stop_b = b[j].first + b[j].length;
        if (a[i].length > 1 && b[j].length > 1) {
            if ((stop_a == b[j].first + 1 && different_boundary(t, &a[i], &b[j])) ||
                (stop_b == a[i].first + 1 && different_boundary(t, &b[j], &a[i]))) {
                return true;
            }
        }
        i += stop_a <= stop_b;
        j += stop_b <= stop_a;
    }
    return false;
}

static void emit_chinese_plan_run(const fold_ctx *ctx, zh_run *run, const zh_segment *fwd, size_t fwd_len,
                                  const zh_segment *bwd, size_t bwd_len, fold_out *out) {
    const fold_tables *t = ctx->tables;
    bool compare = fwd != bwd && fwd_len == bwd_len;
    size_t fwd_singles = compare ? single_char_count(fwd, fwd_len) : 0;
    size_t bwd_singles = compare ? single_char_count(bwd, bwd_len) : 0;
    compare = compare && fwd_singles == bwd_singles;
    size_t fwd_funcs = compare ? function_word_count(t, fwd, fwd_len, run->simp_cps) : 0;
    size_t bwd_funcs = compare ? function_word_count(t, bwd, bwd_len, run->simp_cps) : 0;

    bool tied = run->both || (fwd_len == bwd_len && fwd_singles == bwd_singles && fwd_funcs == bwd_funcs);
    bool choose_fwd =
        fwd_len < bwd_len ||
        (fwd_len == bwd_len && (fwd_singles < bwd_singles || (fwd_singles == bwd_singles && fwd_funcs > bwd_funcs)));

    if (!tied && crossing_words(t, fwd, fwd_len, bwd, bwd_len)) {
        tied = true;
        if (choose_fwd) {
            const zh_segment *other = bwd;
            size_t other_len = bwd_len;
            bwd = fwd;
            bwd_len = fwd_len;
            fwd = other;
            fwd_len = other_len;
        }
    }

    if (ctx->graph != NULL) {
        const zh_segment *backward = tied || !choose_fwd ? bwd : fwd;
        size_t backward_len = tied || !choose_fwd ? bwd_len : fwd_len;
        add_chinese_run(ctx, run, tied ? fwd : backward, tied ? fwd_len : backward_len, backward, backward_len, out);
        return;
    }

    size_t erhua_pos = 0;
    bool has_erhua = false;
    if (!tied) {
        const zh_segment *segs = choose_fwd ? fwd : bwd;
        size_t seg_count = choose_fwd ? fwd_len : bwd_len;
        has_erhua = zh_find_erhua(t, segs, seg_count, run->cps, run->simp_cps, &erhua_pos);
    } else if (ctx->pinyin != NULL && ctx->pinyin->expand_tied) {
        has_erhua = zh_find_erhua(t, bwd, bwd_len, run->cps, run->simp_cps, &erhua_pos) ||
                    zh_find_erhua(t, fwd, fwd_len, run->cps, run->simp_cps, &erhua_pos);
    } else {
        has_erhua = zh_find_erhua(t, bwd, bwd_len, run->cps, run->simp_cps, &erhua_pos);
    }

    if (has_erhua && ctx->pinyin != NULL) {
        fold_internal_plan_position(ctx->pinyin, 2u, run->u[erhua_pos].src, 0u);
        if (!ctx->pinyin->counting) {
            run->erhua_mode = fold_internal_plan_choice(ctx->pinyin, ctx->variant) != 0u;
        }
    }

    if (!tied) {
        const zh_segment *segs = choose_fwd ? fwd : bwd;
        size_t seg_count = choose_fwd ? fwd_len : bwd_len;
        for (size_t i = 0; i < seg_count; ++i) {
            bool is_erhua = zh_is_erhua_seg(t, segs, i, run->cps, run->simp_cps);
            emit_segment_with_plan(ctx, run, &segs[i], is_erhua, out);
        }
    } else {
        emit_chinese_tied(ctx, run, fwd, fwd_len, bwd, bwd_len, out);
    }
}

static void han_encode_keys(const uint32_t *cps, size_t n, char *buf, size_t *off) {
    size_t len = 0;
    for (size_t k = 0; k < n; ++k) {
        off[k] = len;
        len += fold_internal_encode_utf8(cps[k], buf + len);
    }
    off[n] = len;
}

/* Simplify the run and find its keys. The Japanese keys serve when simplification changes nothing. */
static void chinese_keys(const fold_ctx *ctx, const uint32_t *cps, size_t n, uint32_t *simp, char **keys,
                         size_t **offsets) {
    for (size_t k = 0; k < n; ++k) {
        simp[k] = simplified_han(ctx->tables, cps[k]);
    }
    if (ctx->han != NULL && ctx->han->n == n && n > 0 && memcmp(ctx->han->cps, simp, n * sizeof *cps) == 0) {
        *keys = ctx->han->keys;
        *offsets = ctx->han->offsets;
    } else {
        han_encode_keys(simp, n, *keys, *offsets);
    }
}

static void fold_chinese_han(const fold_ctx *ctx, const fold_unit *u, size_t n, const uint32_t *cps, size_t run_start,
                             bool wade, fold_out *out) {
    const fold_tables *t = ctx->tables;
    uint32_t simp_stack[HAN_STACK_CAP];
    char key_stack[HAN_STACK_CAP * 4];
    size_t off_stack[HAN_STACK_CAP + 1];
    zh_segment seg_stack[HAN_STACK_CAP * 2];
    uint64_t length_stack[HAN_STACK_CAP];

    uint32_t *simp_cps = simp_stack;
    char *keys = key_stack;
    size_t *offsets = off_stack;
    zh_segment *fwd = seg_stack;
    zh_segment *bwd = seg_stack + HAN_STACK_CAP;
    uint64_t *lengths = length_stack;

    size_t simp_bytes = 0;
    size_t key_bytes = 0;
    size_t off_bytes = 0;
    size_t seg_bytes = 0;
    size_t length_bytes = 0;
    if (n > HAN_STACK_CAP) {
        if (n > SIZE_MAX / (2u * sizeof(zh_segment)) || n + 1u > SIZE_MAX / sizeof(size_t) || n > SIZE_MAX / 4u) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        simp_bytes = n * sizeof(uint32_t);
        key_bytes = n * 4u;
        off_bytes = (n + 1u) * sizeof(size_t);
        seg_bytes = n * 2u * sizeof(zh_segment);
        length_bytes = n * sizeof(uint64_t);
        simp_cps = fold_internal_alloc(ctx->alloc, simp_bytes, alignof(uint32_t));
        keys = fold_internal_alloc(ctx->alloc, key_bytes, 1);
        offsets = fold_internal_alloc(ctx->alloc, off_bytes, alignof(size_t));
        fwd = fold_internal_alloc(ctx->alloc, seg_bytes, alignof(zh_segment));
        lengths = fold_internal_alloc(ctx->alloc, length_bytes, alignof(uint64_t));
        if (simp_cps == NULL || keys == NULL || offsets == NULL || fwd == NULL || lengths == NULL) {
            out->status = FOLD_NO_MEMORY;
            goto cleanup;
        }
        bwd = fwd + n;
    }

    chinese_keys(ctx, cps, n, simp_cps, &keys, &offsets);
    size_t key_len = offsets[n];

    bool both = false;
    size_t fwd_len = 1, bwd_len = 1;
    fwd[0] = (zh_segment){.first = 0, .length = n, .has_word = true};
    if (n > t->chinese_longest || !fold_internal_find_word(t, &t->zh_words, keys, key_len, &fwd[0].word)) {
        bool overlap = chinese_word_lengths(t, keys, offsets, cps, simp_cps, n, lengths);
        both = protect_titles(t, simp_cps, n, lengths);
        fwd_len = segment_chinese_forward(t, keys, offsets, n, lengths, fwd);
        if (both) {
            release_titles(t, simp_cps, n, lengths);
        }
        if (overlap || both) {
            bwd_len = segment_chinese_backward(t, keys, offsets, n, lengths, bwd);
        } else {
            bwd = fwd;
            bwd_len = fwd_len;
        }
    } else {
        bwd = fwd;
    }
    zh_run run = {
        .u = u,
        .cps = cps,
        .simp_cps = simp_cps,
        .n = n,
        .run_start = run_start,
        .wade = wade,
        .erhua_mode = false,
        .both = both,
    };
    emit_chinese_plan_run(ctx, &run, fwd, fwd_len, bwd, bwd_len, out);

cleanup:
    if (simp_bytes > 0) {
        if (simp_cps != NULL) {
            fold_internal_free(ctx->alloc, simp_cps, simp_bytes, alignof(uint32_t));
        }
        if (keys != NULL) {
            fold_internal_free(ctx->alloc, keys, key_bytes, 1);
        }
        if (offsets != NULL) {
            fold_internal_free(ctx->alloc, offsets, off_bytes, alignof(size_t));
        }
        if (fwd != NULL) {
            fold_internal_free(ctx->alloc, fwd, seg_bytes, alignof(zh_segment));
        }
        if (lengths != NULL) {
            fold_internal_free(ctx->alloc, lengths, length_bytes, alignof(uint64_t));
        }
    }
}

typedef struct han_romanization {
    fold_rule_pairs starts;
    fold_rule_sequence words;
    fold_rule_spelling chars;
} han_romanization;

static han_romanization han_romanization_for(int style) {
    if (style == FOLD_HAN_LOCAL_STYLE) {
        return (han_romanization){.starts = FOLD_PAIRS_ZH_LOCAL_NAMES_STARTS, .words = FOLD_SEQUENCE_ZH_LOCAL_NAMES};
    }
    if (style == FOLD_HAN_HOKKIEN_STYLE) {
        return (han_romanization){FOLD_PAIRS_ZH_HOKKIEN_PLACES_STARTS, FOLD_SEQUENCE_ZH_HOKKIEN_PLACES,
                                  FOLD_SPELLING_ZH_HOKKIEN_SUFFIXES};
    }
    if (style == FOLD_HAN_JYUTPING_STYLE) {
        return (han_romanization){FOLD_PAIRS_ZH_JYUTPING_WORDS_STARTS, FOLD_SEQUENCE_ZH_JYUTPING_WORDS,
                                  FOLD_SPELLING_ZH_JYUTPING};
    }
    return (han_romanization){FOLD_PAIRS_ZH_HONG_KONG_WORDS_STARTS, FOLD_SEQUENCE_ZH_HONG_KONG_WORDS,
                              FOLD_SPELLING_ZH_HONG_KONG};
}

/* Try the longest compound first. Both the initial pair and the full key use the simplified spelling. */
static fold_str_view han_compound(const fold_tables *t, han_romanization table, const uint32_t *cps, size_t n) {
    if (n < 2 || !fold_internal_rule_pair(t, table.starts, simplified_han(t, cps[0]), simplified_han(t, cps[1]))) {
        return (fold_str_view){0};
    }
    char key[4 * FOLD_MAX_WORD_LENGTH];
    uint8_t ends[FOLD_MAX_WORD_LENGTH];
    size_t bytes = 0;
    size_t count = n < FOLD_MAX_WORD_LENGTH ? n : FOLD_MAX_WORD_LENGTH;
    for (size_t i = 0; i < count; ++i) {
        bytes += fold_internal_encode_utf8(simplified_han(t, cps[i]), key + bytes);
        ends[i] = (uint8_t)bytes;
    }
    size_t shortest = 2;
    if (table.words == FOLD_SEQUENCE_ZH_LOCAL_NAMES) {
        if (count < n) {
            return (fold_str_view){0};
        }
        shortest = n;
        if (n > 2 && fold_internal_rule_has(t, FOLD_SET_ZH_PLACE_KINDS, simplified_han(t, cps[n - 1]))) {
            shortest--;
        }
    }
    for (size_t i = count; i >= shortest; --i) {
        fold_str_view word = han_spelling(t, table.words, key, ends[i - 1]);
        if (word.len > 0) {
            return word;
        }
    }
    return (fold_str_view){0};
}

/* Local spellings are listed names. Avoid a second pass when no Han run can begin with one. */
void fold_internal_prepare_han(const fold_tables *t, const uint32_t *cps, size_t len, fold_selection *selection) {
    uint16_t *id = &selection->han_extra[FOLD_HAN_LOCAL_STYLE - FOLD_HAN_WADE_GILES_STYLE];
    if (*id == 0) {
        return;
    }
    han_romanization table = han_romanization_for(FOLD_HAN_LOCAL_STYLE);
    for (size_t i = 0; i + 1 < len;) {
        if (!is_han_entry(fold_internal_entry_for(t, cps[i]))) {
            ++i;
            continue;
        }
        size_t start = i++;
        while (i < len && is_han_entry(fold_internal_entry_for(t, cps[i]))) {
            ++i;
        }
        if (han_compound(t, table, cps + start, i - start).len > 0) {
            return;
        }
    }
    *id = 0;
}

/* A run that is no listed name keeps its preferred reading, which is pinyin where that is selected too. */
static void emit_unlisted_han(const fold_ctx *ctx, const fold_unit *u, size_t n, const uint32_t *cps, fold_out *out) {
    if (!fold_internal_selected(ctx->selection, FOLD_SCRIPT_HAN, FOLD_HAN_PINYIN_STYLE)) {
        fold_internal_han(ctx, u, n, 0, out);
        return;
    }
    fold_ctx preferred = *ctx;
    preferred.pinyin = NULL;
    preferred.graph = NULL;
    fold_internal_conventions_join(&out->conventions, &ctx->selection->styles[FOLD_SCRIPT_HAN][FOLD_HAN_PINYIN_STYLE]);
    fold_chinese_han(&preferred, u, n, cps, out->len, false, out);
}

static void emit_han_romanization(const fold_ctx *ctx, const fold_unit *u, size_t n, const uint32_t *cps, int style,
                                  fold_out *out) {
    const fold_tables *t = ctx->tables;
    han_romanization table = han_romanization_for(style);
    size_t start = out->len;
    fold_str_view word = {0};
    bool after_name = false;
    if (style == FOLD_HAN_LOCAL_STYLE) {
        if (han_compound(t, table, cps, n).len == 0) {
            emit_unlisted_han(ctx, u, n, cps, out);
            return;
        }
        uint32_t id = ctx->selection->han_extra[FOLD_HAN_LOCAL_STYLE - FOLD_HAN_WADE_GILES_STYLE] - 1u;
        fold_conventions_add(&out->conventions, id);
    }
    for (size_t i = 0; i < n; ++i) {
        if (word.len == 0) {
            if (i == 0 || style != FOLD_HAN_LOCAL_STYLE) {
                word = han_compound(t, table, cps + i, n - i);
            }
            /* Only the designator of a listed place can follow it. */
            if (word.len == 0 && style == FOLD_HAN_LOCAL_STYLE) {
                fold_ctx preferred = *ctx;
                preferred.pinyin = NULL;
                preferred.graph = NULL;
                fold_chinese_han(&preferred, u + i, n - i, cps + i, start, false, out);
                return;
            }
        }
        uint32_t src = u[i].src;
        space_mark mark = begin_token_space(ctx, out, start, src);
        fold_str spelling;
        if (word.len != 0) {
            const char *space = memchr(word.data, ' ', word.len);
            size_t len = space != NULL ? (size_t)(space - word.data) : word.len;
            fold_internal_out_put_bytes(out, word.data, len, src);
            word.len -= len;
            if (space != NULL) {
                word.data = space + 1;
                --word.len;
            }
            after_name = space == NULL;
        } else if ((style != FOLD_HAN_HOKKIEN_STYLE || after_name) &&
                   (fold_internal_rule_spelling(t, table.chars, cps[i], &spelling) ||
                    fold_internal_rule_spelling(t, table.chars, simplified_han(t, cps[i]), &spelling))) {
            after_name = false;
            fold_internal_out_put_str(out, t, spelling, src);
        } else {
            after_name = false;
            emit_surface(t, cps[i], src, out);
        }
        end_token_space(out, mark);
    }
}

void fold_internal_han(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    if (style == 1 || style == 2) {
        fold_internal_japanese_run(ctx, u, n, style, out);
        return;
    }
    const fold_tables *t = ctx->tables;
    if (style == 0) {
        for (size_t k = 0; k < n; ++k) {
            if (is_iteration_mark(t, u[k].cp)) {
                fold_internal_out_put_cp(out, U'々', u[k].src);
            } else {
                emit_surface(t, u[k].cp, u[k].src, out);
            }
        }
        return;
    }

    uint32_t cp_stack[HAN_STACK_CAP] = {0};
    uint32_t *cps = cp_stack;
    size_t cp_bytes = 0;
    if (n > HAN_STACK_CAP) {
        if (n > SIZE_MAX / sizeof *cps) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        cp_bytes = n * sizeof *cps;
        cps = fold_internal_alloc(ctx->alloc, cp_bytes, alignof(uint32_t));
        if (cps == NULL) {
            out->status = FOLD_NO_MEMORY;
            return;
        }
    }
    for (size_t k = 0; k < n; ++k) {
        uint32_t cp = u[k].cp;
        if (is_iteration_mark(t, cp)) {
            if (k > 0) {
                cp = cps[k - 1];
            } else if (ctx->before != 0u && is_han_entry(fold_internal_entry_for(t, ctx->before))) {
                cp = ctx->before;
            }
        }
        cps[k] = cp;
    }
    if (style >= FOLD_HAN_JYUTPING_STYLE) {
        emit_han_romanization(ctx, u, n, cps, style, out);
    } else if (style == FOLD_HAN_WADE_GILES_STYLE) {
        fold_ctx preferred = *ctx;
        preferred.pinyin = NULL;
        preferred.graph = NULL;
        fold_chinese_han(&preferred, u, n, cps, out->len, true, out);
    } else {
        fold_chinese_han(ctx, u, n, cps, out->len, false, out);
    }
    if (cp_bytes > 0) {
        fold_internal_free(ctx->alloc, cps, cp_bytes, alignof(uint32_t));
    }
}

typedef struct ja_keys {
    fold_han_cache *cache;
    const uint32_t *cps;
    const uint32_t *var_cps;
    const char *keys;
    const size_t *offsets;
    const char *raw_keys;
    const size_t *raw_off;
    const char *var_keys;
    const size_t *var_off;
    const char *raw_var_keys;
    const size_t *raw_var_off;
    uint32_t *nodes; /* For each letter, the graph's node before it once a word ends there; NULL without a graph. */
    uint64_t *lengths; /* For each letter, the lengths of the words any dictionary has there; bit 0 when looked up. */
    size_t n;
} ja_keys;

static bool is_digit_cp(uint32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 0xFF10u && cp <= 0xFF19u);
}

static bool is_numeral_before(const fold_ctx *ctx, const uint32_t *cps, size_t j) {
    uint32_t before = j == 0 ? ctx->before : cps[j - 1];
    return is_digit_cp(before) || fold_internal_rule_has(ctx->tables, FOLD_SET_JA_NUMERALS, before);
}

static bool ja_normalize_variants(const fold_tables *t, const uint32_t *cps, size_t n, uint32_t *modern_cps) {
    bool changed = false;
    for (size_t i = 0; i < n; ++i) {
        uint32_t mapped = fold_internal_ja_variant(t, cps[i]);
        if (mapped != 0u && mapped != cps[i]) {
            modern_cps[i] = mapped;
            changed = true;
        } else {
            modern_cps[i] = cps[i];
        }
    }
    return changed;
}

static bool ja_lookup_kanji(const fold_tables *t, uint32_t cp, fold_ja_kanji *out) {
    if (fold_internal_ja_kanji(t, cp, out)) {
        return true;
    }
    uint32_t mapped = fold_internal_ja_variant(t, cp);
    if (mapped != 0u && mapped != cp) {
        return fold_internal_ja_kanji(t, mapped, out);
    }
    return false;
}

static size_t ja_decode_kana_str(const fold_tables *t, fold_str reading_str, uint32_t *cps, size_t cap) {
    fold_str_view view = fold_pool_view(t, reading_str);
    size_t count = 0;
    size_t pos = 0;
    while (pos < view.len && count < cap) {
        uint32_t cp = 0;
        size_t consumed = fold_internal_decode_utf8(view.data, view.len, pos, &cp);
        if (consumed == 0) {
            break;
        }
        cps[count++] = cp;
        pos += consumed;
    }
    return count;
}

/* A small tsu at the end of the preceding stem doubles the next consonant across a kanji boundary. */
static void ja_read_units(const fold_ctx *ctx, const fold_unit *u, size_t j, fold_unit *kana, size_t count, int style,
                          fold_out *out) {
    if (j > 0 && u[j - 1].cp == U'っ' && is_han_entry(u[j].entry) && count > 0) {
        memmove(kana + 1, kana, count * sizeof(*kana));
        kana[0] = u[j - 1];
        kana[0].src = u[j].src;
        if (fold_internal_rule_has(ctx->tables, FOLD_SET_JA_H_ROW, kana[1].cp)) {
            kana[1].cp += 2u;
            kana[1].entry = fold_internal_entry_for(ctx->tables, kana[1].cp);
        }
        ++count;
    }
    fold_internal_kana(ctx, kana, count, style, out);
}

static void emit_kana_cps(const fold_ctx *ctx, const uint32_t *cps, size_t count, const fold_unit *u, size_t start_idx,
                          size_t span_len, int style, fold_out *out) {
    if (count == 0) {
        return;
    }
    const fold_tables *t = ctx->tables;
    fold_unit kana[KANA_READING_CAP + 1];
    size_t capped = count < KANA_READING_CAP ? count : KANA_READING_CAP;
    for (size_t r = 0; r < capped; ++r) {
        size_t src_idx = start_idx + ((2u * r + 1u) * span_len) / (2u * capped);
        kana[r] = (fold_unit){
            .cp = cps[r],
            .entry = fold_internal_entry_for(t, cps[r]),
            .src = u[src_idx].src,
        };
    }
    ja_read_units(ctx, u, start_idx, kana, capped, style, out);
}

static void emit_kana_reading(const fold_ctx *ctx, fold_str reading_str, const fold_unit *u, size_t start_idx,
                              size_t span_len, int style, fold_out *out) {
    uint32_t cps[KANA_READING_CAP];
    size_t count = ja_decode_kana_str(ctx->tables, reading_str, cps, KANA_READING_CAP);
    emit_kana_cps(ctx, cps, count, u, start_idx, span_len, style, out);
}

/* A tag identifies the dictionary and the exact scalar interval. A zero key records a failed lookup. */
static bool ja_cached_find(const fold_tables *t, const fold_section *sec, const ja_keys *jk, size_t j, size_t len,
                           unsigned role, const char *key, size_t bytes, fold_word *out) {
    fold_han_cache *cache = jk->cache;
    if (cache == NULL) {
        return fold_internal_find_word(t, sec, key, bytes, out);
    }
    uint32_t tag = (uint32_t)((role * FOLD_HAN_CACHE_CAP + j) * (FOLD_HAN_CACHE_CAP + 1u) + len);
    size_t slot = (role + 5u * j + 3u * len) % FOLD_HAN_CACHE_CAP;
    if (cache->tags[slot] != tag) {
        cache->tags[slot] = tag;
        if (!fold_internal_find_word(t, sec, key, bytes, &cache->words[slot])) {
            cache->words[slot].key = 0;
        }
    }
    if (cache->words[slot].key == 0) {
        return false;
    }
    *out = cache->words[slot];
    return true;
}

static bool ja_find_word_at_len(const fold_tables *t, const fold_section *sec, const ja_keys *jk, size_t j, size_t len,
                                bool use_raw, fold_word *out_word) {
    if (sec->count == 0u) {
        return false;
    }
    if (use_raw && jk->raw_keys != NULL) {
        size_t s = jk->raw_off[j];
        size_t e = jk->raw_off[j + len];
        if (fold_internal_find_word(t, sec, jk->raw_keys + s, e - s, out_word)) {
            return true;
        }
    }
    size_t s = jk->offsets[j];
    size_t e = jk->offsets[j + len];
    unsigned role = sec == &t->ja_words ? 1u : sec == &t->ja_names ? 2u : 3u;
    if (ja_cached_find(t, sec, jk, j, len, role, jk->keys + s, e - s, out_word)) {
        return true;
    }
    if (use_raw && jk->raw_var_keys != NULL) {
        size_t vs = jk->raw_var_off[j];
        size_t ve = jk->raw_var_off[j + len];
        if (fold_internal_find_word(t, sec, jk->raw_var_keys + vs, ve - vs, out_word)) {
            return true;
        }
    }
    if (jk->var_keys != NULL) {
        size_t vs = jk->var_off[j];
        size_t ve = jk->var_off[j + len];
        if (fold_internal_find_word(t, sec, jk->var_keys + vs, ve - vs, out_word)) {
            return true;
        }
    }
    return false;
}

static uint64_t ja_word_lengths_in(const fold_tables *t, const ja_keys *jk, const char *keys, const size_t *offsets,
                                   size_t j) {
    if (keys == NULL) {
        return 0;
    }
    return fold_internal_word_lengths(t, &t->ja_words, t->japanese_word_longest, keys, offsets, jk->n, j) |
           fold_internal_word_lengths(t, &t->ja_names, t->japanese_name_longest, keys, offsets, jk->n, j) |
           fold_internal_word_lengths(t, &t->ja_counters, t->japanese_counter_longest, keys, offsets, jk->n, j);
}

/* Bit zero marks a cached result even when no dictionary prefix matches. */
static void ja_cache_lengths(const fold_tables *t, const ja_keys *jk, size_t j) {
    if (jk->lengths[j] == 0u) {
        jk->lengths[j] = 1u | ja_word_lengths_in(t, jk, jk->keys, jk->offsets, j) |
                         ja_word_lengths_in(t, jk, jk->raw_keys, jk->raw_off, j) |
                         ja_word_lengths_in(t, jk, jk->var_keys, jk->var_off, j) |
                         ja_word_lengths_in(t, jk, jk->raw_var_keys, jk->raw_var_off, j);
    }
}

/* Whether some dictionary has a word of this length here, under some spelling of it. */
static bool ja_may_match(const fold_tables *t, const ja_keys *jk, size_t j, size_t len) {
    if (jk->lengths[j] == 0u && len == jk->n - j) {
        return true; /* Often a whole name or title, which one search settles. */
    }
    ja_cache_lengths(t, jk, j);
    return len <= FOLD_MAX_WORD_LENGTH && ((jk->lengths[j] >> len) & 1u) != 0u;
}

static bool ja_match_piece_exact(const fold_tables *t, const ja_keys *jk, size_t j, size_t len, bool allow_cnt1,
                                 bool prefer_cnt, bool use_raw, fold_word *out_word) {
    if (!ja_may_match(t, jk, j, len)) {
        return false;
    }
    bool try_cnt = t->ja_counters.count > 0u && len <= (size_t)t->japanese_counter_longest && (len >= 2u || allow_cnt1);
    if (prefer_cnt && try_cnt && ja_find_word_at_len(t, &t->ja_counters, jk, j, len, use_raw, out_word)) {
        return true;
    }
    if (t->ja_words.count > 0u && len <= (size_t)t->japanese_word_longest &&
        ja_find_word_at_len(t, &t->ja_words, jk, j, len, use_raw, out_word)) {
        return true;
    }
    if (t->ja_names.count > 0u && len <= (size_t)t->japanese_name_longest &&
        ja_find_word_at_len(t, &t->ja_names, jk, j, len, use_raw, out_word)) {
        return true;
    }
    if (!prefer_cnt && try_cnt && ja_find_word_at_len(t, &t->ja_counters, jk, j, len, use_raw, out_word)) {
        return true;
    }
    return false;
}

static uint32_t ja_max_dict_len(const fold_tables *t) {
    uint32_t m = t->japanese_word_longest;
    if (t->japanese_name_longest > m) {
        m = t->japanese_name_longest;
    }
    if (t->japanese_counter_longest > m) {
        m = t->japanese_counter_longest;
    }
    return m;
}

static bool ja_find_longest_entry(const fold_ctx *ctx, const ja_keys *jk, size_t j, bool use_raw, fold_word *out_word,
                                  size_t *out_len) {
    const fold_tables *t = ctx->tables;
    uint32_t max_dict = ja_max_dict_len(t);
    if (max_dict == 0u) {
        return false;
    }
    size_t avail = jk->n - j;
    size_t max_len = max_dict < avail ? (size_t)max_dict : avail;
    bool num_before = is_numeral_before(ctx, jk->cps, j);
    size_t minimum = num_before ? 1u : 2u;
    /* In running text a shorter word usually begins here. Share one prefix search across all candidate lengths. */
    if (max_len > minimum) {
        ja_cache_lengths(t, jk, j);
    }
    for (size_t len = max_len; len >= minimum; --len) {
        if (ja_match_piece_exact(t, jk, j, len, num_before, num_before, use_raw, out_word)) {
            *out_len = len;
            return true;
        }
    }
    return false;
}

typedef struct ja_oku_match {
    fold_ja_okurigana entry;
    size_t stem_len;
    size_t fixed_chars;
    size_t absorb_infl;
    size_t score_chars;
    bool is_raw;
} ja_oku_match;

static bool ja_match_adji(const fold_tables *t, const uint32_t *hira, size_t avail, size_t pos, size_t *out_match,
                          size_t *out_absorb) {
    if (pos >= avail) {
        return false;
    }
    uint32_t h = hira[pos];
    if (fold_internal_rule_has(t, FOLD_SET_JA_ADJECTIVE_ENDINGS, h)) {
        *out_match = 1u;
        *out_absorb = 1u;
        return true;
    }
    /* The auxiliary すぎる follows the adjective stem directly. */
    if (h == U'す' && pos + 1u < avail && hira[pos + 1u] == U'ぎ') {
        *out_match = 2u;
        *out_absorb = 2u;
        return true;
    }
    if (h == U'け') {
        *out_match = 1u;
        bool kereba = pos + 2u < avail && hira[pos + 1u] == U'れ' && hira[pos + 2u] == U'ば';
        *out_absorb = kereba ? 0u : 1u;
        return true;
    }
    if (h == U'か' && pos + 1u < avail && (hira[pos + 1u] == U'っ' || hira[pos + 1u] == U'れ')) {
        *out_match = 2u;
        *out_absorb = 2u;
        return true;
    }
    if (h == U'そ' && pos + 1u < avail && hira[pos + 1u] == U'う') {
        *out_match = 2u;
        *out_absorb = 2u;
        return true;
    }
    return false;
}

static bool ja_is_godan_ending(const fold_tables *t, fold_ja_verb_class vc, uint32_t h) {
    static const struct {
        fold_ja_verb_class verb_class;
        fold_rule_set endings;
    } GODAN[] = {
        {FOLD_JA_VERB_V5K, FOLD_SET_JA_GODAN_V5K}, {FOLD_JA_VERB_V5K_S, FOLD_SET_JA_GODAN_V5K_S},
        {FOLD_JA_VERB_V5G, FOLD_SET_JA_GODAN_V5G}, {FOLD_JA_VERB_V5S, FOLD_SET_JA_GODAN_V5S},
        {FOLD_JA_VERB_V5T, FOLD_SET_JA_GODAN_V5T}, {FOLD_JA_VERB_V5N, FOLD_SET_JA_GODAN_V5N},
        {FOLD_JA_VERB_V5B, FOLD_SET_JA_GODAN_V5B}, {FOLD_JA_VERB_V5M, FOLD_SET_JA_GODAN_V5M},
        {FOLD_JA_VERB_V5R, FOLD_SET_JA_GODAN_V5R}, {FOLD_JA_VERB_V5U, FOLD_SET_JA_GODAN_V5U},
    };
    for (size_t i = 0; i < sizeof GODAN / sizeof GODAN[0]; ++i) {
        if (GODAN[i].verb_class == vc) {
            return fold_internal_rule_has(t, GODAN[i].endings, h);
        }
    }
    return false;
}

static bool ja_match_verb_inflection(const fold_tables *t, fold_ja_verb_class vc, bool has_fixed, const uint32_t *hira,
                                     size_t avail, size_t pos, size_t *out_match, size_t *out_absorb) {
    if (vc == FOLD_JA_VERB_V1) {
        if (has_fixed) {
            *out_match =
                (pos < avail && fold_internal_rule_has(t, FOLD_SET_JA_ICHIDAN_CONTINUATIONS, hira[pos])) ? 1u : 0u;
            *out_absorb = 0u;
            return true;
        }
        if (pos < avail && fold_internal_rule_has(t, FOLD_SET_JA_ICHIDAN_CONTINUATIONS, hira[pos])) {
            *out_match = 1u;
            *out_absorb = 0u;
            return true;
        }
        return false;
    }
    if (vc == FOLD_JA_VERB_ADJI) {
        return ja_match_adji(t, hira, avail, pos, out_match, out_absorb);
    }
    if (pos >= avail) {
        return false;
    }
    uint32_t h = hira[pos];
    if (vc == FOLD_JA_VERB_V5G && !has_fixed && h == U'が' &&
        (pos + 1u >= avail || !fold_internal_rule_has(t, FOLD_SET_JA_GODAN_GA_FOLLOWERS, hira[pos + 1u]))) {
        return false;
    }
    if (ja_is_godan_ending(t, vc, h)) {
        *out_match = 1u;
        *out_absorb = 1u;
        return true;
    }
    if (vc == FOLD_JA_VERB_V5K && h == U'い' && pos + 1u < avail) {
        uint32_t nxt = hira[pos + 1u];
        if (fold_internal_rule_has(t, FOLD_SET_JA_AFTER_I_V5K, nxt)) {
            *out_match = 2u;
            *out_absorb = 1u;
            return true;
        }
    }
    if (vc == FOLD_JA_VERB_V5G && h == U'い' && pos + 1u < avail) {
        uint32_t nxt = hira[pos + 1u];
        if (fold_internal_rule_has(t, FOLD_SET_JA_AFTER_I_V5G, nxt)) {
            *out_match = 2u;
            *out_absorb = 1u;
            return true;
        }
    }
    return false;
}

static bool ja_oku_find_char_index(const size_t *oku_off, size_t oku_avail, size_t target_bytes, size_t *out_chars) {
    for (size_t c = 0; c <= oku_avail; ++c) {
        if (oku_off[c] == target_bytes) {
            *out_chars = c;
            return true;
        }
    }
    return false;
}

static bool ja_scan_oku_stem(const fold_tables *t, const char *stem_ptr, size_t stem_bytes, size_t slen,
                             const char *oku_buf, const size_t *oku_off, const uint32_t *oku_hira, size_t oku_avail,
                             ja_oku_match *best, bool *has_best) {
    uint32_t begin = 0;
    uint32_t end = 0;
    if (!fold_internal_ja_okurigana_range(t, stem_ptr, stem_bytes, &begin, &end)) {
        return false;
    }
    size_t oku_bytes = oku_off[oku_avail];
    bool matched_any = false;
    for (uint32_t idx = begin; idx < end; ++idx) {
        fold_ja_okurigana entry;
        fold_internal_ja_okurigana_at(t, idx, &entry);
        fold_str_view ov = fold_pool_view(t, entry.okurigana);
        ja_oku_match cand = {0};
        if (entry.verb_class == FOLD_JA_VERB_RAW) {
            size_t olen = 0;
            if (ov.len == 0 || ov.len > oku_bytes || memcmp(oku_buf, ov.data, ov.len) != 0 ||
                !ja_oku_find_char_index(oku_off, oku_avail, ov.len, &olen)) {
                continue;
            }
            cand = (ja_oku_match){
                .entry = entry,
                .stem_len = slen,
                .fixed_chars = olen,
                .absorb_infl = 0u,
                .score_chars = slen + olen,
                .is_raw = true,
            };
        } else {
            if (ov.len < 3u) {
                continue;
            }
            size_t fixed_len = ov.len - 3u;
            size_t fixed_chars = 0;
            if (fixed_len > oku_bytes || (fixed_len > 0 && memcmp(oku_buf, ov.data, fixed_len) != 0) ||
                !ja_oku_find_char_index(oku_off, oku_avail, fixed_len, &fixed_chars)) {
                continue;
            }
            size_t match_chars = 0;
            size_t absorb_infl = 0;
            if (!ja_match_verb_inflection(t, (fold_ja_verb_class)entry.verb_class, fixed_len > 0, oku_hira, oku_avail,
                                          fixed_chars, &match_chars, &absorb_infl)) {
                continue;
            }
            cand = (ja_oku_match){
                .entry = entry,
                .stem_len = slen,
                .fixed_chars = fixed_chars,
                .absorb_infl = absorb_infl,
                .score_chars = slen + fixed_chars + match_chars,
                .is_raw = false,
            };
        }
        matched_any = true;
        if (!*has_best || cand.score_chars > best->score_chars ||
            (cand.score_chars == best->score_chars && cand.is_raw && !best->is_raw)) {
            *best = cand;
            *has_best = true;
        } else if (!best->is_raw && !cand.is_raw && best->score_chars == cand.score_chars &&
                   best->stem_len == cand.stem_len && best->fixed_chars == cand.fixed_chars &&
                   best->absorb_infl == cand.absorb_infl && best->entry.alternate == 0u &&
                   best->entry.reading != cand.entry.reading) {
            /* 行く and 行う both yield 行った. Equal kana spans share the written inflection. */
            best->entry.alternate = cand.entry.reading;
        }
    }
    return matched_any;
}

static bool ja_find_okurigana(const fold_tables *t, const fold_unit *u, const ja_keys *jk, size_t j,
                              ja_oku_match *out_match) {
    if (t->ja_okurigana.count == 0u || t->japanese_oku_stem_longest == 0u) {
        return false;
    }
    size_t max_stem = t->japanese_oku_stem_longest < jk->n - j ? (size_t)t->japanese_oku_stem_longest : jk->n - j;
    size_t han_avail = 0;
    while (han_avail < max_stem && is_han_entry(fold_internal_entry_for(t, jk->cps[j + han_avail]))) {
        ++han_avail;
    }
    if (han_avail == 0) {
        return false;
    }
    ja_oku_match best = {0};
    bool has_best = false;
    for (size_t slen = han_avail; slen >= 1u; --slen) {
        size_t oku_start = j + slen;
        char oku_buf[JA_OKU_MAX_KANA * 4];
        size_t oku_off[JA_OKU_MAX_KANA + 1];
        uint32_t oku_hira[JA_OKU_MAX_KANA];
        size_t oku_avail = 0;
        size_t oku_bytes = 0;
        while (oku_avail < JA_OKU_MAX_KANA && oku_start + oku_avail < jk->n &&
               is_kana_unit(&u[oku_start + oku_avail]) && u[oku_start + oku_avail].cp != U'ヵ' &&
               u[oku_start + oku_avail].cp != U'ヶ') {
            fold_kana_info kinfo;
            fold_internal_kana_info(t, fold_payload_of(u[oku_start + oku_avail].entry), &kinfo);
            uint32_t hira = kinfo.hira != 0u ? kinfo.hira : jk->cps[oku_start + oku_avail];
            oku_hira[oku_avail] = hira;
            oku_off[oku_avail] = oku_bytes;
            oku_bytes += fold_internal_encode_utf8(hira, oku_buf + oku_bytes);
            ++oku_avail;
        }
        oku_off[oku_avail] = oku_bytes;
        if (oku_avail == 0) {
            continue;
        }
        const char *stem_ptr = jk->keys + jk->offsets[j];
        size_t stem_bytes = jk->offsets[j + slen] - jk->offsets[j];
        bool hit =
            ja_scan_oku_stem(t, stem_ptr, stem_bytes, slen, oku_buf, oku_off, oku_hira, oku_avail, &best, &has_best);
        if (!hit && jk->var_keys != NULL) {
            const char *vptr = jk->var_keys + jk->var_off[j];
            size_t vbytes = jk->var_off[j + slen] - jk->var_off[j];
            (void)ja_scan_oku_stem(t, vptr, vbytes, slen, oku_buf, oku_off, oku_hira, oku_avail, &best, &has_best);
        }
    }
    if (!has_best) {
        return false;
    }
    *out_match = best;
    return true;
}

static uint32_t kana_hira_cp(const fold_tables *t, const fold_unit *u) {
    fold_kana_info info;
    fold_internal_kana_info(t, fold_payload_of(u->entry), &info);
    return info.hira != 0u ? info.hira : u->cp;
}

#define KANA(text) ((fold_str_view){.data = u8##text, .len = sizeof u8##text - 1})

/* Number of kana units that spell text at pos, or 0. */
static size_t ja_match_kana(const fold_tables *t, const fold_unit *u, size_t n, size_t pos, fold_str_view text) {
    size_t units = 0;
    for (size_t at = 0; at < text.len; ++units) {
        uint32_t cp = 0;
        at += fold_internal_decode_utf8(text.data, text.len, at, &cp);
        if (pos + units >= n || !is_kana_unit(&u[pos + units]) || kana_hira_cp(t, &u[pos + units]) != cp) {
            return 0;
        }
    }
    return units;
}

static size_t ja_match_kana_rule(const fold_tables *t, const fold_unit *u, size_t n, size_t pos,
                                 fold_rule_sequence rule) {
    uint32_t count = fold_internal_rule_count(t, rule);
    for (uint32_t i = 0; i < count; ++i) {
        size_t units = ja_match_kana(t, u, n, pos, fold_internal_rule_sequence(t, rule, i));
        if (units > 0) {
            return units;
        }
    }
    return 0;
}

static size_t ja_absorb_units(const fold_unit *u, size_t *pos, size_t count, fold_unit *kbuf, size_t *kana_len) {
    size_t absorbed = 0;
    while (absorbed < count && *kana_len < KANA_READING_CAP) {
        kbuf[(*kana_len)++] = u[(*pos)++];
        ++absorbed;
    }
    return absorbed;
}

static size_t ja_absorb_mora(const fold_tables *t, const fold_unit *u, size_t n, size_t *pos, fold_unit *kbuf,
                             size_t *kana_len) {
    if (*pos >= n || !is_kana_unit(&u[*pos]) || *kana_len >= KANA_READING_CAP) {
        return 0;
    }
    size_t absorbed = ja_absorb_units(u, pos, 1u, kbuf, kana_len);
    if (*pos < n && is_kana_unit(&u[*pos])) {
        fold_kana_info info;
        fold_internal_kana_info(t, fold_payload_of(u[*pos].entry), &info);
        if (info.kind == FOLD_KANA_DAKUTEN || info.kind == FOLD_KANA_HANDAKUTEN) {
            absorbed += ja_absorb_units(u, pos, 1u, kbuf, kana_len);
        }
    }
    if (*pos < n && is_kana_unit(&u[*pos]) &&
        fold_internal_rule_has(t, FOLD_SET_JA_SMALL_KANA, kana_hira_cp(t, &u[*pos]))) {
        absorbed += ja_absorb_units(u, pos, 1u, kbuf, kana_len);
    }
    return absorbed;
}

static bool ja_starts_entry(const fold_ctx *ctx, const ja_keys *jk, size_t pos) {
    fold_word w;
    size_t wlen = 0;
    return ja_find_longest_entry(ctx, jk, pos, true, &w, &wlen);
}

static void ja_try_aspectual(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t *pos, fold_unit *kbuf,
                             size_t *kana_len) {
    if (*pos >= jk->n || !is_kana_unit(&u[*pos]) || ja_starts_entry(ctx, jk, *pos)) {
        return;
    }
    size_t alen = ja_match_kana_rule(ctx->tables, u, jk->n, *pos, FOLD_SEQUENCE_JA_ASPECTUALS);
    if (alen > 0) {
        (void)ja_absorb_units(u, pos, alen, kbuf, kana_len);
    }
}

static bool ja_coalesce_step0(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t *pos, fold_unit *kbuf,
                              size_t *kana_len) {
    const fold_tables *t = ctx->tables;
    if (*kana_len == 0 || kana_hira_cp(t, &kbuf[*kana_len - 1]) != U'っ') {
        return false;
    }
    size_t mora_start = *kana_len;
    if (ja_absorb_mora(t, u, jk->n, pos, kbuf, kana_len) == 0) {
        return true;
    }
    size_t mora_len = *kana_len - mora_start;
    uint32_t first = kana_hira_cp(t, &kbuf[mora_start]);
    if (mora_len == 1 && first == U'て') {
        ja_try_aspectual(ctx, u, jk, pos, kbuf, kana_len);
        return true;
    }
    if (mora_len == 1 && first == U'た') {
        if (*pos < jk->n && is_kana_unit(&u[*pos])) {
            if (fold_internal_rule_has(t, FOLD_SET_JA_AFTER_TA, kana_hira_cp(t, &u[*pos]))) {
                (void)ja_absorb_units(u, pos, 1u, kbuf, kana_len);
            }
        }
        return true;
    }
    if (mora_len == 2 && (first == U'ち' || first == U'じ') && kana_hira_cp(t, &kbuf[mora_start + 1]) == U'ゃ') {
        if (ja_match_kana(t, u, jk->n, *pos, KANA("った")) > 0) {
            (void)ja_absorb_units(u, pos, 2u, kbuf, kana_len);
        } else if (ja_match_kana(t, u, jk->n, *pos, KANA("って")) > 0) {
            (void)ja_absorb_units(u, pos, 2u, kbuf, kana_len);
            ja_try_aspectual(ctx, u, jk, pos, kbuf, kana_len);
        } else if (ja_match_kana(t, u, jk->n, *pos, KANA("う")) > 0) {
            (void)ja_absorb_units(u, pos, 1u, kbuf, kana_len);
        }
        return true;
    }
    return false;
}

static bool ja_coalesce_step1_one(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t *pos,
                                  fold_unit *kbuf, size_t *kana_len, bool *out_stop) {
    const fold_tables *t = ctx->tables;
    size_t clen = ja_match_kana_rule(t, u, jk->n, *pos, FOLD_SEQUENCE_JA_CONTINUATIONS);
    if (clen > 0) {
        (void)ja_absorb_units(u, pos, clen, kbuf, kana_len);
        *out_stop = false;
        return true;
    }
    if (ja_match_kana(t, u, jk->n, *pos, KANA("ければ")) > 0) {
        (void)ja_absorb_units(u, pos, 3u, kbuf, kana_len);
        *out_stop = true;
        return true;
    }
    if (ja_match_kana(t, u, jk->n, *pos, KANA("なく")) > 0) {
        (void)ja_absorb_units(u, pos, 2u, kbuf, kana_len);
        *out_stop = !(*pos < jk->n && is_kana_unit(&u[*pos]) && kana_hira_cp(t, &u[*pos]) == U'て');
        return true;
    }
    if (ja_match_kana(t, u, jk->n, *pos, KANA("ちゃ")) > 0 || ja_match_kana(t, u, jk->n, *pos, KANA("じゃ")) > 0) {
        if (ja_match_kana(t, u, jk->n, *pos + 2, KANA("った")) > 0) {
            (void)ja_absorb_units(u, pos, 4u, kbuf, kana_len);
            *out_stop = true;
            return true;
        }
        if (ja_match_kana(t, u, jk->n, *pos + 2, KANA("って")) > 0) {
            (void)ja_absorb_units(u, pos, 4u, kbuf, kana_len);
            ja_try_aspectual(ctx, u, jk, pos, kbuf, kana_len);
            *out_stop = true;
            return true;
        }
        if (ja_match_kana(t, u, jk->n, *pos + 2, KANA("う")) > 0) {
            (void)ja_absorb_units(u, pos, 3u, kbuf, kana_len);
            *out_stop = true;
            return true;
        }
    }
    uint32_t cur = kana_hira_cp(t, &u[*pos]);
    if (fold_internal_rule_has(t, FOLD_SET_JA_VOICE_AUXILIARIES, cur)) {
        (void)ja_absorb_units(u, pos, 1u, kbuf, kana_len);
        *out_stop = false;
        return true;
    }
    if (cur == U'て' ||
        (cur == U'で' && *kana_len > 0 &&
         fold_internal_rule_has(t, FOLD_SET_JA_VOICING_FINALS, kana_hira_cp(t, &kbuf[*kana_len - 1])))) {
        (void)ja_absorb_units(u, pos, 1u, kbuf, kana_len);
        ja_try_aspectual(ctx, u, jk, pos, kbuf, kana_len);
        *out_stop = true;
        return true;
    }
    return false;
}

static void ja_coalesce_oku_tail(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t *pos,
                                 fold_unit *kbuf, size_t *kana_len) {
    const fold_tables *t = ctx->tables;
    if (ja_coalesce_step0(ctx, u, jk, pos, kbuf, kana_len)) {
        return;
    }
    for (int step = 0; step < 2; ++step) {
        if (*pos >= jk->n || !is_kana_unit(&u[*pos]) || ja_starts_entry(ctx, jk, *pos)) {
            break;
        }
        bool stop = false;
        if (!ja_coalesce_step1_one(ctx, u, jk, pos, kbuf, kana_len, &stop)) {
            break;
        }
        if (stop) {
            return;
        }
    }
    if (*kana_len >= 2 && kana_hira_cp(t, &kbuf[*kana_len - 2]) == U'な' &&
        kana_hira_cp(t, &kbuf[*kana_len - 1]) == U'く' && *pos < jk->n && is_kana_unit(&u[*pos]) &&
        kana_hira_cp(t, &u[*pos]) == U'て' && !ja_starts_entry(ctx, jk, *pos)) {
        (void)ja_absorb_units(u, pos, 1u, kbuf, kana_len);
        ja_try_aspectual(ctx, u, jk, pos, kbuf, kana_len);
        return;
    }
    if (*pos < jk->n && is_kana_unit(&u[*pos]) && !ja_starts_entry(ctx, jk, *pos)) {
        size_t tlen = ja_match_kana_rule(t, u, jk->n, *pos, FOLD_SEQUENCE_JA_TERMINALS);
        if (tlen > 0) {
            (void)ja_absorb_units(u, pos, tlen, kbuf, kana_len);
        } else if (kana_hira_cp(t, &u[*pos]) == U'だ' && *kana_len > 0 &&
                   fold_internal_rule_has(t, FOLD_SET_JA_VOICING_FINALS, kana_hira_cp(t, &kbuf[*kana_len - 1]))) {
            (void)ja_absorb_units(u, pos, 1u, kbuf, kana_len);
        }
    }
    if (*kana_len > 0 && kana_hira_cp(t, &kbuf[*kana_len - 1]) == U'っ') {
        (void)ja_absorb_mora(t, u, jk->n, pos, kbuf, kana_len);
    }
}

/* Add the word read from len letters at j, written to out since mark, to the graph. */
static void ja_add_word(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, size_t len,
                        fold_out_mark mark, const fold_out *out, bool joined) {
    fold_graph *g = ctx->graph;
    if (g == NULL) {
        return;
    }
    if (jk->nodes[j + len] == 0) {
        jk->nodes[j + len] = run_node(ctx, u, jk->n, j + len);
    }
    uint32_t begin = u[j].src;
    uint32_t end = run_source(ctx, u, jk->n, j + len);
    if (!fold_internal_graph_words(g, out, mark, jk->nodes[j], jk->nodes[j + len], begin, end, g->kind, joined)) {
        fold_internal_graph_silence(g, jk->nodes[j], jk->nodes[j + len], begin, end);
    }
}

static fold_str ja_pick_reading(const fold_ctx *ctx, fold_str primary, fold_str alternate) {
    if ((alternate & 0xFFu) == 0u || ctx->pinyin == NULL) {
        return primary;
    }
    ctx->pinyin->cursor++;
    uint8_t choice = fold_internal_plan_choice(ctx->pinyin, ctx->variant);
    return choice == 1u ? alternate : primary;
}

/* The source ranges on the parts also constrain highlighting in the uninterrupted spelling. */
static void ja_emit_word_part(const fold_ctx *ctx, const fold_unit *u, size_t j, size_t len, const uint32_t *reading,
                              size_t count, int style, fold_out *out) {
    size_t begin = 0;
    for (size_t i = 0; i < count; ++i) {
        if (reading[i] == U'.' && len > 1u) {
            emit_kana_cps(ctx, reading + begin, i - begin, u, j, 1u, style, out);
            begin = i + 1u;
            ++j;
            --len;
        }
    }
    emit_kana_cps(ctx, reading + begin, count - begin, u, j, len, style, out);
}

static void ja_emit_lexeme(const fold_ctx *ctx, const fold_unit *u, size_t j, size_t len, fold_str chosen, int style,
                           fold_out *out) {
    fold_str_view v = fold_pool_view(ctx->tables, chosen);
    if (v.len == 0 || v.data[0] < '1' || v.data[0] > '9') {
        emit_kana_reading(ctx, chosen, u, j, len, style, out);
        return;
    }
    size_t family = (size_t)(v.data[0] - '0');
    uint32_t cps[KANA_READING_CAP];
    size_t n = ja_decode_kana_str(ctx->tables, chosen, cps, KANA_READING_CAP);
    size_t split = 1;
    while (split < n && cps[split] != U'|') {
        ++split;
    }
    if (split >= n || family >= len) {
        if (n > 1u) {
            ja_emit_word_part(ctx, u, j, len, cps + 1, n - 1u, style, out);
        }
        return;
    }
    ja_emit_word_part(ctx, u, j, family, cps + 1, split - 1u, style, out);
    if (ctx->token_spaces) {
        fold_internal_out_put_cp(out, ' ', u[j + family].src);
    }
    ja_emit_word_part(ctx, u, j + family, len - family, cps + split + 1, n - split - 1u, style, out);
}

/* Write the reading of a dictionary word: the one the plan picks, or for a graph each of them. */
static void ja_emit_word(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, size_t len,
                         fold_str primary, fold_str alternate, int style, size_t run_start, fold_out *out) {
    fold_str chosen = ja_pick_reading(ctx, primary, alternate);
    /* A word such as 十分 can also denote a duration with two counter readings. */
    fold_word counter;
    fold_str extra = 0;
    if ((alternate & 0xFFu) != 0u && len > 1u &&
        fold_internal_rule_has(ctx->tables, FOLD_SET_JA_NUMERALS, jk->cps[j]) &&
        ja_find_word_at_len(ctx->tables, &ctx->tables->ja_counters, jk, j, len, false, &counter) &&
        alternate == counter.value && counter.alternate != primary) {
        extra = counter.alternate;
        chosen = ja_pick_reading(ctx, chosen, extra);
    }
    for (;;) {
        fold_out_mark at = fold_internal_out_mark(out);
        space_mark mark = begin_token_space(ctx, out, run_start, u[j].src);
        ja_emit_lexeme(ctx, u, j, len, chosen, style, out);
        end_token_space(out, mark);
        ja_add_word(ctx, u, jk, j, len, at, out, true);
        if (ctx->graph == NULL || (alternate & 0xFFu) == 0u) {
            return;
        }
        chosen = alternate;
        alternate = extra;
        extra = 0;
    }
}

static size_t ja_emit_okurigana(const fold_ctx *ctx, const ja_oku_match *m, fold_str chosen, const fold_unit *u,
                                const ja_keys *jk, size_t j, int style, size_t run_start, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_str_view view = fold_pool_view(t, chosen);
    size_t read_bytes = view.len;
    size_t src_span = m->stem_len + m->fixed_chars;
    size_t pos = j + src_span;
    if (!m->is_raw) {
        fold_str_view ov = fold_pool_view(t, m->entry.okurigana);
        if (read_bytes >= ov.len) {
            read_bytes -= ov.len;
        }
        src_span = m->stem_len;
        pos = j + m->stem_len;
    }

    uint32_t r_cps[KANA_READING_CAP];
    size_t count = 0;
    size_t vpos = 0;
    while (vpos < read_bytes && count < KANA_READING_CAP) {
        uint32_t cp = 0;
        size_t step = fold_internal_decode_utf8(view.data, read_bytes, vpos, &cp);
        if (step == 0) {
            break;
        }
        r_cps[count++] = cp;
        vpos += step;
    }
    fold_unit kbuf[KANA_READING_CAP + 1];
    size_t kana_len = count;
    for (size_t r = 0; r < count; ++r) {
        size_t src_idx = j + ((2u * r + 1u) * src_span) / (2u * count);
        kbuf[r] = (fold_unit){
            .cp = r_cps[r],
            .entry = fold_internal_entry_for(t, r_cps[r]),
            .src = u[src_idx].src,
        };
    }
    if (!m->is_raw) {
        (void)ja_absorb_units(u, &pos, m->fixed_chars + m->absorb_infl, kbuf, &kana_len);
    }
    ja_coalesce_oku_tail(ctx, u, jk, &pos, kbuf, &kana_len);
    if (kana_len > 0) {
        space_mark mark = begin_token_space(ctx, out, run_start, u[j].src);
        fold_out_mark at = fold_internal_out_mark(out);
        ja_read_units(ctx, u, j, kbuf, kana_len, style, out);
        ja_add_word(ctx, u, jk, j, pos - j, at, out, false);
        end_token_space(out, mark);
    }
    return pos - j;
}

static bool ja_is_synth_kanji(const fold_tables *t, const fold_unit *u, const ja_keys *jk, size_t pos) {
    if (fold_internal_rule_has(t, FOLD_SET_JA_EVIDENCE_MARKS, u[pos].cp) ||
        !is_han_entry(fold_internal_entry_for(t, jk->cps[pos]))) {
        return false;
    }
    fold_ja_kanji jkan;
    return ja_lookup_kanji(t, jk->cps[pos], &jkan);
}

/* Align sound changes with word boundaries, including when the full compound exceeds the stack buffer. */
static size_t ja_compound_span(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j) {
    const fold_tables *t = ctx->tables;
    if (!ja_is_synth_kanji(t, u, jk, j)) {
        return 0;
    }
    size_t span = 1u;
    while (j + span < jk->n && ja_is_synth_kanji(t, u, jk, j + span)) {
        if (j + span + 1u < jk->n && is_iteration_mark(t, u[j + span + 1u].cp)) {
            break;
        }
        fold_word w;
        size_t wlen = 0;
        ja_oku_match om;
        if (ja_find_longest_entry(ctx, jk, j + span, true, &w, &wlen) || ja_find_okurigana(t, u, jk, j + span, &om)) {
            break;
        }
        ++span;
    }
    return span;
}

static bool ja_grow_compound(const fold_ctx *ctx, fold_unit **buf, size_t *capacity, size_t used, fold_out *out) {
    if (*capacity > (SIZE_MAX / sizeof(fold_unit) - 1u) / 2u) {
        out->status = FOLD_OVERFLOW;
        return false;
    }
    /* Reserve one extra unit for the preceding stem's small tsu. */
    size_t next = *capacity * 2u;
    fold_unit *larger = fold_internal_alloc(ctx->alloc, (next + 1u) * sizeof *larger, alignof(fold_unit));
    if (larger == NULL) {
        out->status = FOLD_NO_MEMORY;
        return false;
    }
    memcpy(larger, *buf, used * sizeof *larger);
    if (*capacity > KANA_READING_CAP) {
        fold_internal_free(ctx->alloc, *buf, (*capacity + 1u) * sizeof *larger, alignof(fold_unit));
    }
    *capacity = next;
    *buf = larger;
    return true;
}

static bool ja_geminates(const fold_tables *t, uint32_t last, uint32_t next) {
    if (last == U'く') {
        return fold_internal_rule_has(t, FOLD_SET_JA_K_ROW, next);
    }
    return (last == U'つ' || last == U'ち') &&
           (fold_internal_rule_has(t, FOLD_SET_JA_K_ROW, next) || fold_internal_rule_has(t, FOLD_SET_JA_S_ROW, next) ||
            fold_internal_rule_has(t, FOLD_SET_JA_T_ROW, next) || fold_internal_rule_has(t, FOLD_SET_JA_P_ROW, next) ||
            fold_internal_rule_has(t, FOLD_SET_JA_H_ROW, next));
}

static size_t ja_emit_compound(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, size_t span,
                               int style, size_t run_start, fold_out *out) {
    const fold_tables *t = ctx->tables;
    if (span < 2u) {
        return 0;
    }

    fold_unit local[KANA_READING_CAP + 1];
    fold_unit *kbuf = local;
    size_t capacity = KANA_READING_CAP;
    size_t kana_len = 0;
    size_t prev_part_len = 0;
    for (size_t m = 0; m < span; ++m) {
        fold_ja_kanji jkan;
        if (!ja_lookup_kanji(t, jk->cps[j + m], &jkan)) {
            break;
        }
        fold_str rstr = (jkan.on_reading & 0xFFu) != 0u ? jkan.on_reading : jkan.reading;
        uint32_t part[KANA_READING_CAP];
        size_t plen = ja_decode_kana_str(t, rstr, part, KANA_READING_CAP);
        if (plen == 0) {
            prev_part_len = 0;
            continue;
        }
        if (plen > capacity - kana_len && !ja_grow_compound(ctx, &kbuf, &capacity, kana_len, out)) {
            break;
        }
        if (m > 0 && prev_part_len >= 2u && kana_len > 0) {
            uint32_t plast = kbuf[kana_len - 1u].cp;
            uint32_t nfirst = part[0];
            if (ja_geminates(t, plast, nfirst)) {
                kbuf[kana_len - 1u].cp = U'っ';
                kbuf[kana_len - 1u].entry = fold_internal_entry_for(t, U'っ');
                if (fold_internal_rule_has(t, FOLD_SET_JA_H_ROW, nfirst)) {
                    part[0] = nfirst + 2u;
                }
            } else if (plast == U'ん' && fold_internal_rule_has(t, FOLD_SET_JA_H_ROW, nfirst)) {
                if (fold_internal_rule_has(t, FOLD_SET_JA_P_AFTER_N, jk->cps[j + m])) {
                    part[0] = nfirst + 2u;
                } else if (fold_internal_rule_has(t, FOLD_SET_JA_B_AFTER_N, jk->cps[j + m])) {
                    part[0] = nfirst + 1u;
                }
            }
        }
        for (size_t r = 0; r < plen; ++r) {
            kbuf[kana_len++] = (fold_unit){
                .cp = part[r],
                .entry = fold_internal_entry_for(t, part[r]),
                .src = u[j + m].src,
            };
        }
        prev_part_len = plen;
    }
    if (kana_len > 0 && out->status == FOLD_OK) {
        space_mark mark = begin_token_space(ctx, out, run_start, u[j].src);
        fold_out_mark at = fold_internal_out_mark(out);
        ja_read_units(ctx, u, j, kbuf, kana_len, style, out);
        ja_add_word(ctx, u, jk, j, span, at, out, false);
        end_token_space(out, mark);
    }
    if (kbuf != local) {
        fold_internal_free(ctx->alloc, kbuf, (capacity + 1u) * sizeof *kbuf, alignof(fold_unit));
    }
    return span;
}

static void ja_emit_repeated(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, size_t reps,
                             fold_str chosen, int style, size_t run_start, fold_out *out) {
    const fold_tables *t = ctx->tables;
    uint32_t part[KANA_READING_CAP];
    size_t plen = ja_decode_kana_str(t, chosen, part, KANA_READING_CAP);
    if (reps > SIZE_MAX / sizeof(fold_unit) / KANA_READING_CAP) {
        out->status = FOLD_OVERFLOW;
        return;
    }
    /* Long vowels run across the repetitions, so all of them are read at once. */
    fold_unit few[KANA_READING_CAP];
    fold_unit *kana = few;
    size_t kana_len = 0;
    size_t size = reps * plen * sizeof *kana;
    if (size > sizeof few) {
        kana = fold_internal_alloc(ctx->alloc, size, alignof(fold_unit));
        if (kana == NULL) {
            out->status = FOLD_NO_MEMORY;
            return;
        }
    }
    for (size_t rep = 0; rep < reps; ++rep) {
        for (size_t r = 0; r < plen; ++r) {
            kana[kana_len++] = (fold_unit){
                .cp = part[r],
                .entry = fold_internal_entry_for(t, part[r]),
                .src = u[j + rep].src,
            };
        }
    }
    fold_out_mark at = fold_internal_out_mark(out);
    space_mark mark = begin_token_space(ctx, out, run_start, u[j].src);
    fold_internal_kana(ctx, kana, kana_len, style, out);
    end_token_space(out, mark);
    if (kana != few) {
        fold_internal_free(ctx->alloc, kana, size, alignof(fold_unit));
    }
    ja_add_word(ctx, u, jk, j, reps, at, out, false);
}

static size_t ja_emit_iterated_kanji(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, int style,
                                     size_t run_start, fold_out *out) {
    const fold_tables *t = ctx->tables;
    if (j + 1u >= jk->n || !is_iteration_mark(t, u[j + 1u].cp) ||
        !is_han_entry(fold_internal_entry_for(t, jk->cps[j]))) {
        return 0;
    }
    fold_ja_kanji jkan;
    if (!ja_lookup_kanji(t, jk->cps[j], &jkan)) {
        return 0;
    }
    size_t reps = 2u;
    while (j + reps < jk->n && is_iteration_mark(t, u[j + reps].cp)) {
        ++reps;
    }
    fold_str chosen = ja_pick_reading(ctx, jkan.reading, jkan.alternate);
    ja_emit_repeated(ctx, u, jk, j, reps, chosen, style, run_start, out);
    if (ctx->graph != NULL && (jkan.alternate & 0xFFu) != 0u) {
        ja_emit_repeated(ctx, u, jk, j, reps, jkan.alternate, style, run_start, out);
    }
    return reps;
}

static bool ja_emit_special_symbol(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, int style,
                                   size_t run_start, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_str reading = 0;
    uint32_t ke = 0;
    if (u[j].cp == U'ヵ' || u[j].cp == U'ヶ') {
        bool counts =
            is_numeral_before(ctx, jk->cps, j) ||
            (j + 1u < jk->n &&
             (fold_internal_rule_has(t, FOLD_SET_JA_KE_COUNTERS, jk->cps[j + 1u]) ||
              (jk->var_cps != NULL && fold_internal_rule_has(t, FOLD_SET_JA_KE_COUNTERS, jk->var_cps[j + 1u]))));
        ke = counts ? U'か' : U'が';
    } else if (!fold_internal_rule_spelling(t, FOLD_SPELLING_JA_SYMBOLS, u[j].cp, &reading)) {
        return false;
    }
    fold_out_mark at = fold_internal_out_mark(out);
    space_mark mark = begin_token_space(ctx, out, run_start, u[j].src);
    if (ke != 0u) {
        emit_kana_cps(ctx, &ke, 1u, u, j, 1u, style, out);
    } else {
        emit_kana_reading(ctx, reading, u, j, 1u, style, out);
    }
    end_token_space(out, mark);
    ja_add_word(ctx, u, jk, j, 1u, at, out, false);
    return true;
}

/* A count must end at a counter or one of its licensed extensions. Exact irregular forms take precedence. */
static size_t ja_count_end(const fold_tables *t, const ja_keys *jk, size_t j) {
    size_t pos = j;
    while (pos < jk->n && fold_internal_rule_has(t, FOLD_SET_JA_NUMERALS, jk->cps[pos])) {
        fold_ja_kanji k;
        if (!ja_lookup_kanji(t, jk->cps[pos], &k)) {
            return 0;
        }
        ++pos;
    }
    if (pos == j || pos == jk->n) {
        return 0;
    }
    size_t left = jk->n - pos;
    size_t max = t->japanese_counter_longest;
    for (size_t n = left < max ? left : max; n > 0; --n) {
        fold_word w;
        if (ja_find_word_at_len(t, &t->ja_counters, jk, pos, n, false, &w)) {
            return pos + n;
        }
    }
    return 0;
}

static size_t ja_emit_count(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, int style,
                            size_t run_start, fold_out *out) {
    const fold_tables *t = ctx->tables;
    size_t end = ja_count_end(t, jk, j);
    if (end == 0) {
        return 0;
    }
    fold_str ending = 0;
    bool extra = end < jk->n && fold_internal_rule_spelling(t, FOLD_SPELLING_JA_COUNT_ENDINGS, jk->cps[end], &ending);
    if (end + (extra ? 1u : 0u) != jk->n) {
        return 0;
    }
    /* An irregular numeral and unit stay together before an ordinal or duration ending. */
    fold_word base;
    if (!extra && end > j + 2u &&
        fold_internal_rule_spelling(t, FOLD_SPELLING_JA_COUNT_ENDINGS, jk->cps[end - 1u], &ending) &&
        ja_match_piece_exact(t, jk, j, end - j - 1u, false, false, false, &base)) {
        ja_emit_word(ctx, u, jk, j, end - j - 1u, base.value, base.alternate, style, run_start, out);
        ja_emit_word(ctx, u, jk, end - 1u, 1u, ending, 0, style, run_start, out);
        return end - j;
    }
    for (size_t pos = j; pos < end;) {
        fold_word w;
        size_t len = end - pos;
        bool standalone = pos > j && len == 2u &&
                          fold_internal_rule_pair(t, FOLD_PAIRS_JA_STANDALONE_COUNTS, jk->cps[pos], jk->cps[pos + 1u]);
        if (!standalone && len <= t->japanese_counter_longest &&
            ja_find_word_at_len(t, &t->ja_counters, jk, pos, len, false, &w)) {
            ja_emit_word(ctx, u, jk, pos, len, w.value, w.alternate, style, run_start, out);
            break;
        }
        fold_ja_kanji k = {0};
        (void)ja_lookup_kanji(t, jk->cps[pos], &k);
        fold_str primary;
        if (fold_internal_rule_spelling(t, FOLD_SPELLING_JA_COUNT_PREFIXES, jk->cps[pos], &primary)) {
            k.alternate = k.reading;
            k.reading = primary;
        }
        ja_emit_word(ctx, u, jk, pos, 1u, k.reading, k.alternate, style, run_start, out);
        ++pos;
    }
    if (extra) {
        ja_emit_word(ctx, u, jk, end, 1u, ending, 0, style, run_start, out);
        ++end;
    }
    return end - j;
}

static bool ja_emit_suffixed(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    size_t base = jk->n - 1u;
    fold_str suffix;
    fold_word w;
    if (base < 2u || base > ja_max_dict_len(t) ||
        !fold_internal_rule_spelling(t, FOLD_SPELLING_JA_WORD_SUFFIXES, jk->cps[base], &suffix) ||
        !ja_match_piece_exact(t, jk, 0, base, false, false, false, &w)) {
        return false;
    }
    size_t start = out->len;
    ja_emit_word(ctx, u, jk, 0, base, w.value, w.alternate, style, start, out);
    ja_emit_word(ctx, u, jk, base, 1u, suffix, 0, style, start, out);
    return true;
}

/* F and G keys come only from rows marked as family and given names. Neither can match an ordinary word. */
static bool ja_name_component(const fold_tables *t, const ja_keys *jk, size_t j, size_t len, char role,
                              fold_word *word) {
    char key[1u + 4u * FOLD_MAX_WORD_LENGTH];
    key[0] = role;
    const char *forms[] = {jk->raw_keys, jk->keys, jk->raw_var_keys, jk->var_keys};
    const size_t *offsets[] = {jk->raw_off, jk->offsets, jk->raw_var_off, jk->var_off};
    for (size_t i = 0; i < sizeof forms / sizeof forms[0]; ++i) {
        if (forms[i] != NULL) {
            size_t start = offsets[i][j];
            size_t bytes = offsets[i][j + len] - start;
            if (bytes < sizeof key) {
                memcpy(key + 1, forms[i] + start, bytes);
                if (ja_cached_find(t, &t->ja_names, jk, j, len, (unsigned)role, key, bytes + 1u, word)) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* Keep a contextual reading after a component's primary and optional alternate reading. */
static void ja_emit_component(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, size_t len,
                              fold_word part, fold_str ordinary, int style, size_t start, fold_out *out) {
    if ((ordinary & 0xFFu) != 0u && ordinary != part.value && ordinary != part.alternate) {
        if (ctx->graph != NULL) {
            ja_emit_word(ctx, u, jk, j, len, ordinary, 0, style, start, out);
        } else {
            fold_str name = ja_pick_reading(ctx, part.value, part.alternate);
            part.value = ja_pick_reading(ctx, name, ordinary);
            part.alternate = 0;
        }
    }
    ja_emit_word(ctx, u, jk, j, len, part.value, part.alternate, style, start, out);
}

/* Require at least three kanji. A one-character family needs a multi-character given name. */
static bool ja_emit_person(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, int style, fold_out *out) {
    const fold_tables *t = ctx->tables;
    size_t n = jk->n;
    size_t limit = t->japanese_name_longest;
    if (n < 3u || n >= 2u * limit) {
        return false;
    }
    for (size_t split = n < limit ? n - 1u : limit - 1u; split > 0 && n - split < limit; --split) {
        fold_word family;
        fold_word given;
        /* Avoid splitting a given name such as 平八郎 at its first letter. */
        if (split == 1u && ja_name_component(t, jk, 0, n, 'G', &given)) {
            return false;
        }
        if ((split == 1u || ja_may_match(t, jk, 0, split)) && ja_name_component(t, jk, 0, split, 'F', &family) &&
            ja_name_component(t, jk, split, n - split, 'G', &given)) {
            size_t start = out->len;
            fold_ja_kanji k;
            fold_word noun = {0};
            fold_str single = 0;
            if (n - split == 1u && ja_lookup_kanji(t, jk->cps[split], &k) &&
                (k.cp & FOLD_JA_KANJI_STANDALONE_BIT) != 0u) {
                single = k.reading;
                (void)ja_find_word_at_len(t, &t->ja_words, jk, 0, split, true, &noun);
            }
            ja_emit_component(ctx, u, jk, 0, split, family, noun.value, style, start, out);
            ja_emit_component(ctx, u, jk, split, n - split, given, single, style, start, out);
            return true;
        }
    }
    return false;
}

typedef struct ja_person {
    fold_word listed;
    fold_word sounds[3];
    size_t split;
    bool family_known;
} ja_person;

/* Only one side may be inferred. Each character must have a reading for that position in the name. */
static bool ja_person_sounds(const fold_tables *t, const ja_keys *jk, ja_person *name) {
    bool given = name->family_known;
    size_t start = given ? name->split : 0;
    size_t len = given ? jk->n - start : name->split;
    for (size_t i = 0; i < len; ++i) {
        uint32_t cp = jk->cps[start + i];
        fold_rule_spelling primary = given ? FOLD_SPELLING_JA_GIVEN_INITIALS : FOLD_SPELLING_JA_FAMILY_INITIALS;
        fold_rule_spelling alt = FOLD_SPELLING_JA_GIVEN_ALTERNATES;
        if (i + 1u == len) {
            primary = given ? FOLD_SPELLING_JA_GIVEN_FINALS : FOLD_SPELLING_JA_FAMILY_FINALS;
            alt = given ? FOLD_SPELLING_JA_GIVEN_FINAL_ALTERNATES : FOLD_SPELLING_JA_FAMILY_FINAL_ALTERNATES;
        } else if (i > 0) {
            primary = FOLD_SPELLING_JA_GIVEN_MEDIALS;
        }
        fold_word *part = &name->sounds[i];
        if (!fold_internal_rule_spelling(t, primary, cp, &part->value)) {
            if (jk->var_cps == NULL || !fold_internal_rule_spelling(t, primary, jk->var_cps[start + i], &part->value)) {
                return false;
            }
            cp = jk->var_cps[start + i];
        }
        part->alternate = 0;
        if ((i == 0 && given) || i + 1u == len) {
            (void)fold_internal_rule_spelling(t, alt, cp, &part->alternate);
        }
    }
    return true;
}

static bool ja_infer_person(const fold_tables *t, const ja_keys *jk, ja_person *name) {
    size_t n = jk->n;
    if (n < 3u || n > 6u) {
        return false;
    }
    name->family_known = true;
    for (size_t split = n - 2u; split > 0 && n - split <= 3u; --split) {
        name->split = split;
        if ((split == 1u || ja_may_match(t, jk, 0, split)) && ja_name_component(t, jk, 0, split, 'F', &name->listed) &&
            ja_person_sounds(t, jk, name)) {
            return true;
        }
    }
    name->family_known = false;
    name->split = 2u;
    return ja_person_sounds(t, jk, name) && ja_name_component(t, jk, 2u, n - 2u, 'G', &name->listed);
}

/* Syllable alternatives share one word span. Never expose the individual name kanji as separate search words. */
static void ja_person_sound_word(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, const ja_person *name,
                                 int style, size_t start, fold_out *out) {
    size_t j = name->family_known ? name->split : 0;
    size_t len = name->family_known ? jk->n - j : name->split;
    unsigned ways = 1;
    for (size_t i = 0; i < len; ++i) {
        if (ctx->graph != NULL && (name->sounds[i].alternate & 0xffu) != 0u) {
            ways *= 2u;
        }
    }
    for (unsigned way = 0; way < ways; ++way) {
        unsigned choices = way;
        fold_out_mark at = fold_internal_out_mark(out);
        space_mark mark = begin_token_space(ctx, out, start, u[j].src);
        for (size_t i = 0; i < len; ++i) {
            fold_str v = name->sounds[i].value;
            if ((name->sounds[i].alternate & 0xffu) != 0u) {
                if ((choices & 1u) != 0u) {
                    v = name->sounds[i].alternate;
                }
                choices >>= 1;
            }
            emit_kana_reading(ctx, v, u, j + i, 1u, style, out);
        }
        end_token_space(out, mark);
        ja_add_word(ctx, u, jk, j, len, at, out, false);
    }
}

/* A private boundary prevents a prefix of one parse from taking the suffix of another. */
static void ja_name_path(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t split, uint32_t *nodes,
                         ja_keys *path) {
    path->nodes = nodes;
    nodes[0] = jk->nodes[0];
    nodes[jk->n] = jk->nodes[jk->n];
    nodes[split] =
        fold_internal_graph_node(ctx->graph, u[split].src, ctx->graph->nodes[nodes[0]].rank + (uint32_t)split);
}

/* The ordinary reading stays available. Its internal cuts cannot mix with the cuts in this name. */
static void ja_emit_inferred(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, int style, fold_out_mark mark,
                             fold_out *out) {
    ja_person name;
    if (!ja_infer_person(ctx->tables, jk, &name)) {
        return;
    }
    ja_keys path = *jk;
    uint32_t nodes[7] = {0};
    if (ctx->graph != NULL) {
        ja_name_path(ctx, u, jk, name.split, nodes, &path);
    } else {
        if (ctx->pinyin != NULL) {
            ctx->pinyin->cursor++;
        }
        bool ordinary = fold_internal_plan_choice(ctx->pinyin, ctx->variant) != 0u;
        name.listed.value = ja_pick_reading(ctx, name.listed.value, name.listed.alternate);
        name.listed.alternate = 0;
        size_t len = name.family_known ? jk->n - name.split : name.split;
        for (size_t i = 0; i < len; ++i) {
            fold_word *part = &name.sounds[i];
            part->value = ja_pick_reading(ctx, part->value, part->alternate);
        }
        if (ordinary) {
            return;
        }
        out->len = mark.text;
        out->idx_len = mark.index;
    }
    size_t start = out->len;
    if (!name.family_known) {
        ja_person_sound_word(ctx, u, &path, &name, style, start, out);
    }
    size_t j = name.family_known ? 0 : name.split;
    size_t len = name.family_known ? name.split : jk->n - j;
    ja_emit_word(ctx, u, &path, j, len, name.listed.value, name.listed.alternate, style, start, out);
    if (name.family_known) {
        ja_person_sound_word(ctx, u, &path, &name, style, start, out);
    }
}

static void emit_japanese_pure_han_single(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, int style,
                                          fold_out *out) {
    const fold_tables *t = ctx->tables;
    size_t run_start = out->len;
    fold_word w;
    fold_ja_kanji jkan;
    if ((is_digit_cp(ctx->before) && ja_find_word_at_len(t, &t->ja_counters, jk, 0, 1u, false, &w)) ||
        ja_match_piece_exact(t, jk, 0, 1u, false, false, false, &w)) {
        ja_emit_word(ctx, u, jk, 0, 1u, w.value, w.alternate, style, run_start, out);
    } else if (is_han_entry(fold_internal_entry_for(t, jk->cps[0])) && ja_lookup_kanji(t, jk->cps[0], &jkan) &&
               (jkan.reading & 0xFFu) != 0u) {
        ja_emit_word(ctx, u, jk, 0, 1u, jkan.reading, jkan.alternate, style, run_start, out);
    } else {
        fold_out_mark at = fold_internal_out_mark(out);
        emit_surface(t, jk->cps[0], u[0].src, out);
        ja_add_word(ctx, u, jk, 0, 1u, at, out, false);
    }
}

static void emit_japanese_run_body(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, int style,
                                   fold_out *out);

/* A character used only inside a listed spelling such as 深圳 can be read there without a standalone row. */
static bool ja_covered_by_words(const fold_ctx *ctx, const ja_keys *jk, size_t unknown) {
    for (size_t j = 0; j < jk->n;) {
        fold_word word;
        size_t len;
        if (ja_find_longest_entry(ctx, jk, j, false, &word, &len)) {
            j += len;
            continue;
        }
        fold_ja_kanji k;
        if (j >= unknown && !ja_lookup_kanji(ctx->tables, jk->cps[j], &k)) {
            return false;
        }
        ++j;
    }
    return true;
}

static bool ja_can_compose(const fold_ctx *ctx, const ja_keys *jk) {
    for (size_t j = 0; j < jk->n; ++j) {
        fold_ja_kanji k;
        if (!ja_lookup_kanji(ctx->tables, jk->cps[j], &k)) {
            return jk->n > 2u && ja_covered_by_words(ctx, jk, j);
        }
    }
    return true;
}

/* A full dictionary segmentation can hide a longer first word followed by an independent kanji. */
static void ja_emit_longer_prefix(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t first, int style,
                                  fold_out_mark mark, fold_out *out) {
    size_t last = jk->n - 1u;
    fold_word word;
    fold_ja_kanji tail;
    if (first >= last || !ja_match_piece_exact(ctx->tables, jk, 0, last, false, false, false, &word) ||
        !ja_lookup_kanji(ctx->tables, jk->cps[last], &tail)) {
        return;
    }
    if (ctx->graph == NULL) {
        if (ctx->pinyin == NULL) {
            return;
        }
        /* Count both branches on every pass so later choices have stable positions. */
        ctx->pinyin->cursor++;
        bool longer = fold_internal_plan_choice(ctx->pinyin, ctx->variant) != 0u;
        word.value = ja_pick_reading(ctx, word.value, word.alternate);
        tail.reading = ja_pick_reading(ctx, tail.reading, tail.alternate);
        word.alternate = tail.alternate = 0;
        if (!longer) {
            return;
        }
        out->len = mark.text;
        out->idx_len = mark.index;
    }
    size_t start = out->len;
    ja_emit_word(ctx, u, jk, 0, last, word.value, word.alternate, style, start, out);
    ja_emit_word(ctx, u, jk, last, 1u, tail.reading, tail.alternate, style, start, out);
}

/* A suffix such as 花園 in 百花園 can conceal the small tsu at the first boundary. */
static bool ja_geminated_prefix(const fold_tables *t, const ja_keys *jk) {
    fold_ja_kanji left, right;
    fold_word suffix;
    if (!ja_may_match(t, jk, 1u, jk->n - 1u) ||
        !ja_match_piece_exact(t, jk, 1u, jk->n - 1u, false, false, false, &suffix) ||
        !ja_lookup_kanji(t, jk->cps[0], &left) || !ja_lookup_kanji(t, jk->cps[1], &right)) {
        return false;
    }
    uint32_t a[KANA_READING_CAP], b, initial;
    size_t n = ja_decode_kana_str(t, left.on_reading, a, KANA_READING_CAP);
    return n >= 2u && ja_decode_kana_str(t, right.on_reading, &b, 1u) > 0 &&
           ja_decode_kana_str(t, suffix.value, &initial, 1u) > 0 && b != initial && ja_geminates(t, a[n - 1u], b);
}

/* Keep the dictionary parse beside a compound or a two-kanji surname with an on reading. */
static void ja_competing_compound(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, int style,
                                  fold_out_mark mark, fold_out *out) {
    const fold_tables *t = ctx->tables;
    size_t n = jk->n;
    if (n < 3u || n > 6u || (ctx->graph == NULL && ctx->pinyin == NULL)) {
        return;
    }
    fold_word noun, given;
    bool person = n >= 4u && ja_may_match(t, jk, 0, 2u) &&
                  ja_find_word_at_len(t, &t->ja_words, jk, 0, 2u, false, &noun) &&
                  ja_name_component(t, jk, 2u, n - 2u, 'G', &given);
    if (!person && !ja_geminated_prefix(t, jk)) {
        return;
    }
    size_t span = person ? 2u : n;
    for (size_t i = 0; i < span; ++i) {
        if (!ja_is_synth_kanji(t, u, jk, i)) {
            return;
        }
    }
    if (ctx->graph == NULL) {
        ctx->pinyin->cursor++;
        bool compound = fold_internal_plan_choice(ctx->pinyin, ctx->variant) != 0u;
        if (person) {
            given.value = ja_pick_reading(ctx, given.value, given.alternate);
            given.alternate = 0;
        }
        if (!compound) {
            return;
        }
        out->len = mark.text;
        out->idx_len = mark.index;
    }
    ja_keys path = *jk;
    uint32_t nodes[7] = {0};
    if (person && ctx->graph != NULL) {
        ja_name_path(ctx, u, jk, span, nodes, &path);
    }
    size_t start = out->len;
    (void)ja_emit_compound(ctx, u, &path, 0, span, style, start, out);
    if (person) {
        ja_emit_word(ctx, u, &path, span, n - span, given.value, given.alternate, style, start, out);
    }
}

static void emit_japanese_pure_han(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, int style,
                                   fold_out *out) {
    const fold_tables *t = ctx->tables;
    size_t n = jk->n;
    size_t run_start = out->len;
    if (n == 1u) {
        emit_japanese_pure_han_single(ctx, u, jk, style, out);
        return;
    }
    bool prefer_cnt = is_digit_cp(ctx->before);
    fold_word whole;
    if (ja_match_piece_exact(t, jk, 0, n, false, prefer_cnt, false, &whole)) {
        ja_emit_word(ctx, u, jk, 0, n, whole.value, whole.alternate, style, run_start, out);
        return;
    }

    if (ja_emit_count(ctx, u, jk, 0, style, run_start, out) || ja_emit_suffixed(ctx, u, jk, style, out) ||
        ja_emit_person(ctx, u, jk, style, out)) {
        return;
    }
    if (!ja_can_compose(ctx, jk)) {
        fold_out_mark at = fold_internal_out_mark(out);
        for (size_t k = 0; k < n; ++k) {
            emit_surface(t, jk->cps[k], u[k].src, out);
        }
        ja_add_word(ctx, u, jk, 0, n, at, out, false);
        return;
    }
    uint32_t max_dict = ja_max_dict_len(t);
    bool reach_stack[HAN_STACK_CAP + 1];
    size_t next_stack[HAN_STACK_CAP + 1];
    bool *reachable = reach_stack;
    size_t *next_pos = next_stack;
    size_t reach_bytes = 0;
    size_t next_bytes = 0;
    if (n > HAN_STACK_CAP) {
        if (n + 1u > SIZE_MAX / sizeof(size_t)) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        reach_bytes = (n + 1u) * sizeof(bool);
        next_bytes = (n + 1u) * sizeof(size_t);
        reachable = fold_internal_alloc(ctx->alloc, reach_bytes, alignof(bool));
        next_pos = fold_internal_alloc(ctx->alloc, next_bytes, alignof(size_t));
        if (reachable == NULL || next_pos == NULL) {
            out->status = FOLD_NO_MEMORY;
            goto cleanup;
        }
    }
    memset(reachable, 0, (n + 1u) * sizeof(bool));
    reachable[n] = true;
    for (size_t i = n - 1u; i-- > 0;) {
        size_t avail = n - i;
        size_t max_len = max_dict < avail ? (size_t)max_dict : avail;
        for (size_t len = max_len; len >= 2u; --len) {
            if (!reachable[i + len]) {
                continue;
            }
            fold_word w;
            bool pcnt = i == 0 && prefer_cnt;
            if (ja_match_piece_exact(t, jk, i, len, false, pcnt, false, &w)) {
                reachable[i] = true;
                next_pos[i] = i + len;
                break;
            }
        }
    }
    if (!reachable[0]) {
        fold_out_mark original = fold_internal_out_mark(out);
        emit_japanese_run_body(ctx, u, jk, style, out);
        if (out->status == FOLD_OK && (ctx->graph == NULL || ctx->graph->status == FOLD_OK)) {
            ja_competing_compound(ctx, u, jk, style, original, out);
            ja_emit_inferred(ctx, u, jk, style, original, out);
        }
        goto cleanup;
    }
    fold_out_mark mark = fold_internal_out_mark(out);
    for (size_t j = 0; j < n; j = next_pos[j]) {
        size_t len = next_pos[j] - j;
        fold_word w = {0};
        bool pcnt = j == 0 && prefer_cnt;
        (void)ja_match_piece_exact(t, jk, j, len, false, pcnt, false, &w);
        ja_emit_word(ctx, u, jk, j, len, w.value, w.alternate, style, run_start, out);
    }
    ja_emit_longer_prefix(ctx, u, jk, next_pos[0], style, mark, out);

cleanup:
    if (reach_bytes > 0) {
        if (reachable != NULL) {
            fold_internal_free(ctx->alloc, reachable, reach_bytes, alignof(bool));
        }
        if (next_pos != NULL) {
            fold_internal_free(ctx->alloc, next_pos, next_bytes, alignof(size_t));
        }
    }
}

/* Particle context is written in hiragana. Literal matches keep katakana out of hiragana word endings. */
static bool ja_particle_affix(const fold_tables *t, const ja_keys *jk, size_t start, size_t end,
                              fold_rule_sequence rule, bool suffix) {
    const char *text = jk->keys + jk->offsets[start];
    size_t bytes = jk->offsets[end] - jk->offsets[start];
    uint32_t count = fold_internal_rule_count(t, rule);
    for (uint32_t i = 0; i < count; ++i) {
        fold_str_view part = fold_internal_rule_sequence(t, rule, i);
        if (part.len <= bytes && memcmp(text + (suffix ? bytes - part.len : 0), part.data, part.len) == 0) {
            return true;
        }
    }
    return false;
}

/* A change of script marks a word boundary. Within hiragana a pronoun, noun ending or particle must precede it. */
static bool ja_particle_context(const fold_tables *t, const fold_unit *u, const ja_keys *jk, size_t start, size_t pos,
                                size_t end) {
    if (pos == 0 || ja_particle_affix(t, jk, pos, end, FOLD_SEQUENCE_JA_PARTICLE_EXCEPTIONS, false)) {
        return false;
    }
    size_t word_end = pos;
    while (word_end > 1u && u[word_end - 1u].cp == U'ー') {
        --word_end;
    }
    uint32_t before = u[word_end - 1u].cp;
    if (is_han_entry(u[pos - 1u].entry) || (before >= U'ァ' && before <= U'ヺ')) {
        return true;
    }
    if (start == 0 && ja_match_kana_rule(t, u, pos + 1u, start, FOLD_SEQUENCE_JA_PARTICLE_PHRASES) == pos + 1u) {
        return true;
    }
    return ja_particle_affix(t, jk, 0, pos, FOLD_SEQUENCE_JA_PARTICLE_TAILS, true);
}

static void ja_emit_kana_run(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, size_t len,
                             int style, fold_out *out) {
    size_t begin = j;
    if (style == 2) {
        for (size_t k = j; k < j + len; ++k) {
            fold_str spoken;
            if (u[k].cp < U'ぁ' || u[k].cp > U'ん' ||
                !fold_internal_rule_spelling(ctx->tables, FOLD_SPELLING_JA_SPOKEN_PARTICLES, u[k].cp, &spoken) ||
                !ja_particle_context(ctx->tables, u, jk, j, k, j + len)) {
                continue;
            }
            fold_internal_kana(ctx, u + begin, k - begin, style, out);
            emit_kana_reading(ctx, spoken, u, k, 1u, style, out);
            begin = k + 1u;
        }
    }
    fold_internal_kana(ctx, u + begin, j + len - begin, style, out);
}

/* A family followed by a particle can instead be a compound noun, as in 山上の歌. */
static bool ja_family_noun(const fold_tables *t, const fold_unit *u, const ja_keys *jk, size_t j, size_t len,
                           fold_word word) {
    if (len != 2u || j + len == jk->n || !fold_internal_rule_has(t, FOLD_SET_JA_NOUN_PARTICLES, u[j + len].cp)) {
        return false;
    }
    fold_word family;
    return fold_internal_rule_has(t, FOLD_SET_JA_SPATIAL_ENDINGS, jk->cps[j + 1u]) &&
           ja_name_component(t, jk, j, len, 'F', &family) && family.value == word.value &&
           ja_is_synth_kanji(t, u, jk, j) && ja_is_synth_kanji(t, u, jk, j + 1u);
}

/* An unlisted noun pair can keep native sounds, including voicing on the second noun. */
static size_t ja_read_compound(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, int style,
                               size_t start, fold_out *out) {
    size_t span = ja_compound_span(ctx, u, jk, j);
    fold_str left, right;
    if (span == 2u && (ctx->graph != NULL || ctx->pinyin != NULL) &&
        fold_internal_rule_spelling(ctx->tables, FOLD_SPELLING_JA_NATIVE_INITIALS, jk->cps[j], &left) &&
        fold_internal_rule_spelling(ctx->tables, FOLD_SPELLING_JA_NATIVE_FINALS, jk->cps[j + 1u], &right)) {
        if (ctx->graph == NULL) {
            ctx->pinyin->cursor++;
        }
        if (ctx->graph != NULL || fold_internal_plan_choice(ctx->pinyin, ctx->variant) != 0u) {
            space_mark mark = begin_token_space(ctx, out, start, u[j].src);
            fold_out_mark at = fold_internal_out_mark(out);
            emit_kana_reading(ctx, left, u, j, 1u, style, out);
            emit_kana_reading(ctx, right, u, j + 1u, 1u, style, out);
            ja_add_word(ctx, u, jk, j, span, at, out, false);
            end_token_space(out, mark);
            if (ctx->graph == NULL) {
                return span;
            }
        }
    }
    return ja_emit_compound(ctx, u, jk, j, span, style, start, out);
}

/* Read the word at j. Returns its length in letters. */
static size_t emit_japanese_word_at(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, size_t j, int style,
                                    size_t run_start, fold_out *out) {
    const fold_tables *t = ctx->tables;
    fold_word w;
    size_t len = 0;
    bool word = ja_find_longest_entry(ctx, jk, j, true, &w, &len);
    ja_oku_match oku;
    /* A dictionary noun can be the beginning of a longer inflected stem, as in 支払 and 支払う. */
    bool can_extend =
        word && len <= t->japanese_oku_stem_longest && j + len < jk->n && is_han_entry(u[j + len - 1u].entry);
    bool inflected = (!word || can_extend) && ja_find_okurigana(t, u, jk, j, &oku);
    if (word && (!inflected || oku.stem_len < len || oku.score_chars <= len)) {
        /* A kana continuation takes its own small tsu, as in 乗った. */
        if (len > 1u && j + len < jk->n && u[j + len - 1u].cp == U'っ' && is_kana_unit(&u[j + len])) {
            --len;
        }
        if ((ctx->graph != NULL || ctx->pinyin != NULL) && ja_family_noun(t, u, jk, j, len, w)) {
            if (ctx->graph != NULL) {
                (void)ja_emit_compound(ctx, u, jk, j, len, style, run_start, out);
            } else {
                w.value = ja_pick_reading(ctx, w.value, w.alternate);
                w.alternate = 0;
                ctx->pinyin->cursor++;
                if (fold_internal_plan_choice(ctx->pinyin, ctx->variant) != 0u) {
                    return ja_emit_compound(ctx, u, jk, j, len, style, run_start, out);
                }
            }
        }
        ja_emit_word(ctx, u, jk, j, len, w.value, w.alternate, style, run_start, out);
        return len;
    }
    fold_str prefix;
    if (fold_internal_rule_spelling(t, FOLD_SPELLING_JA_COUNT_PREFIXES, jk->cps[j], &prefix) &&
        ja_count_end(t, jk, j) != 0) {
        fold_ja_kanji k = {0};
        (void)ja_lookup_kanji(t, jk->cps[j], &k);
        ja_emit_word(ctx, u, jk, j, 1u, prefix, k.reading, style, run_start, out);
        return 1u;
    }
    if (inflected) {
        fold_str chosen = ja_pick_reading(ctx, oku.entry.reading, oku.entry.alternate);
        len = ja_emit_okurigana(ctx, &oku, chosen, u, jk, j, style, run_start, out);
        if (ctx->graph != NULL && (oku.entry.alternate & 0xFFu) != 0u) {
            (void)ja_emit_okurigana(ctx, &oku, oku.entry.alternate, u, jk, j, style, run_start, out);
        }
        return len;
    }
    len = ja_emit_iterated_kanji(ctx, u, jk, j, style, run_start, out);
    if (len > 0) {
        return len;
    }
    if (ja_emit_special_symbol(ctx, u, jk, j, style, run_start, out)) {
        return 1u;
    }
    len = ja_read_compound(ctx, u, jk, j, style, run_start, out);
    if (len > 0) {
        return len;
    }
    fold_ja_kanji jkan;
    if (is_han_entry(fold_internal_entry_for(t, jk->cps[j])) && ja_lookup_kanji(t, jk->cps[j], &jkan)) {
        /* An isolated kanji beside a longer word can be a compound affix, as in 映画人. */
        bool adjacent = (j > 0 && is_han_entry(u[j - 1u].entry)) || (j + 1u < jk->n && is_han_entry(u[j + 1u].entry));
        fold_word part = {.value = jkan.reading, .alternate = jkan.alternate};
        fold_str extra = adjacent ? jkan.on_reading : 0;
        if (j > 0 && is_han_entry(u[j - 1u].entry) && (extra & 0xFFu) != 0u &&
            fold_internal_rule_has(t, FOLD_SET_JA_COMPOUND_ENDINGS, jk->cps[j])) {
            part.value = extra;
            extra = jkan.reading;
            if (part.alternate == part.value) {
                part.alternate = 0;
            }
        }
        ja_emit_component(ctx, u, jk, j, 1u, part, extra, style, run_start, out);
        return 1u;
    }
    bool kana = is_kana_unit(&u[j]);
    len = 1u;
    while (kana && j + len < jk->n && is_kana_unit(&u[j + len]) && u[j + len].cp != U'ヵ' && u[j + len].cp != U'ヶ') {
        ++len;
    }
    fold_out_mark at = fold_internal_out_mark(out);
    space_mark mark = begin_token_space(ctx, out, run_start, u[j].src);
    if (kana) {
        ja_emit_kana_run(ctx, u, jk, j, len, style, out);
    } else {
        emit_surface(t, jk->cps[j], u[j].src, out);
    }
    end_token_space(out, mark);
    ja_add_word(ctx, u, jk, j, len, at, out, false);
    return len;
}

static void emit_japanese_run_body(const fold_ctx *ctx, const fold_unit *u, const ja_keys *jk, int style,
                                   fold_out *out) {
    size_t run_start = out->len;
    fold_word whole;
    if (jk->raw_keys != NULL && !ja_match_piece_exact(ctx->tables, jk, 0, jk->n, false, false, true, &whole) &&
        ja_emit_person(ctx, u, jk, style, out)) {
        return;
    }
    if (jk->nodes == NULL) {
        for (size_t j = 0; j < jk->n;) {
            j += emit_japanese_word_at(ctx, u, jk, j, style, run_start, out);
        }
        return;
    }
    /* The readings of one word can end at different letters, so every place that some word ends at is read. */
    for (size_t j = 0; j < jk->n && ctx->graph->status == FOLD_OK && out->status == FOLD_OK; ++j) {
        if (jk->nodes[j] != 0) {
            (void)emit_japanese_word_at(ctx, u, jk, j, style, run_start, out);
        }
    }
}

/* Join the words of each short stretch of Han beside kana. A run as a whole is joined by its reader. */
static void ja_join_han(const fold_ctx *ctx, const ja_keys *jk, const fold_out *out) {
    for (size_t begin = 0; begin < jk->n; ++begin) {
        size_t end = begin;
        while (end < jk->n && is_han_entry(fold_internal_entry_for(ctx->tables, jk->cps[end]))) {
            ++end;
        }
        if (end >= begin + 2u && end <= begin + FOLD_MAX_JOINED_CHOICES && end - begin < jk->n &&
            jk->nodes[begin] != 0 && jk->nodes[end] != 0) {
            fold_internal_graph_join(ctx->graph, jk->nodes[begin], jk->nodes[end], &out->conventions);
        }
        begin = end;
    }
}

static bool ja_reuse_keys(fold_han_cache *cache, const fold_unit *u, size_t n, uint32_t *nodes, ja_keys *jk) {
    if (cache == NULL || n == 0 || cache->n != n) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        if (cache->cps[i] != u[i].cp) {
            return false;
        }
    }
    *jk = (ja_keys){.cache = cache,
                    .cps = cache->cps,
                    .keys = cache->keys,
                    .offsets = cache->offsets,
                    .lengths = cache->lengths,
                    .nodes = nodes,
                    .n = n};
    return true;
}

static bool ja_build_keys(const fold_ctx *ctx, const fold_unit *u, size_t n, uint32_t *cps, uint32_t *raw_cps,
                          uint32_t *var_cps, char *keys, size_t *offsets, size_t stride_k, size_t stride_o,
                          uint64_t *lengths, uint32_t *nodes, ja_keys *out_jk) {
    fold_han_cache *cache = ctx->han;
    if (ja_reuse_keys(cache, u, n, nodes, out_jk)) {
        return cache->japanese;
    }
    const fold_tables *t = ctx->tables;
    char *raw_keys = keys + stride_k;
    char *var_keys = keys + stride_k * 2u;
    char *raw_var_keys = keys + stride_k * 3u;
    size_t *raw_off = offsets + stride_o;
    size_t *var_off = offsets + stride_o * 2u;
    size_t *raw_var_off = offsets + stride_o * 3u;

    bool has_iter = false;
    bool has_ja_evidence = false;
    for (size_t k = 0; k < n; ++k) {
        if (is_kana_unit(&u[k]) || fold_internal_rule_has(t, FOLD_SET_JA_EVIDENCE_MARKS, u[k].cp)) {
            has_ja_evidence = true;
        }
        uint32_t raw_cp = u[k].cp;
        uint32_t cp = raw_cp;
        if (is_iteration_mark(t, cp)) {
            has_iter = true;
            raw_cp = U'々';
            if (k > 0 && is_han_entry(fold_internal_entry_for(t, cps[k - 1]))) {
                cp = cps[k - 1];
            } else if (k == 0 && ctx->before != 0u && is_han_entry(fold_internal_entry_for(t, ctx->before))) {
                cp = ctx->before;
            }
        }
        cps[k] = cp;
        raw_cps[k] = raw_cp;
    }
    han_encode_keys(cps, n, keys, offsets);
    if (has_iter) {
        han_encode_keys(raw_cps, n, raw_keys, raw_off);
    }

    bool has_var = ja_normalize_variants(t, cps, n, var_cps);
    bool has_raw_var = false;
    if (has_var) {
        han_encode_keys(var_cps, n, var_keys, var_off);
        if (has_iter) {
            for (size_t k = 0; k < n; ++k) {
                uint32_t mapped = fold_internal_ja_variant(t, raw_cps[k]);
                raw_cps[k] = (mapped != 0u) ? mapped : raw_cps[k];
            }
            han_encode_keys(raw_cps, n, raw_var_keys, raw_var_off);
            has_raw_var = true;
        }
    }

    /* Iteration can depend on the preceding run. Variant lookups have more than one key per interval. */
    if (cache != NULL && n <= FOLD_HAN_CACHE_CAP && !has_iter && !has_var) {
        memcpy(cache->cps, cps, n * sizeof *cps);
        memcpy(cache->offsets, offsets, (n + 1u) * sizeof *offsets);
        memcpy(cache->keys, keys, offsets[n]);
        memset(cache->tags, 0, sizeof cache->tags);
        cache->n = n;
        cache->japanese = has_ja_evidence;
        lengths = cache->lengths;
    } else {
        cache = NULL;
    }
    memset(lengths, 0, n * sizeof *lengths);
    *out_jk = (ja_keys){
        .cache = cache,
        .cps = cps,
        .var_cps = has_var ? var_cps : NULL,
        .keys = keys,
        .offsets = offsets,
        .raw_keys = has_iter ? raw_keys : NULL,
        .raw_off = has_iter ? raw_off : NULL,
        .var_keys = has_var ? var_keys : NULL,
        .var_off = has_var ? var_off : NULL,
        .raw_var_keys = has_raw_var ? raw_var_keys : NULL,
        .raw_var_off = has_raw_var ? raw_var_off : NULL,
        .nodes = nodes,
        .lengths = lengths,
        .n = n,
    };
    return has_ja_evidence;
}

void fold_internal_japanese_run(const fold_ctx *ctx, const fold_unit *u, size_t n, int style, fold_out *out) {
    uint32_t cp_stack[HAN_STACK_CAP * 3] = {0};
    char key_stack[HAN_STACK_CAP * 16];
    size_t off_stack[(HAN_STACK_CAP + 1) * 4];
    uint64_t length_stack[HAN_STACK_CAP];
    uint32_t node_stack[HAN_STACK_CAP + 1];

    uint32_t *cps = cp_stack;
    uint32_t *nodes = node_stack;
    uint32_t *raw_cps = cp_stack + HAN_STACK_CAP;
    uint32_t *var_cps = cp_stack + HAN_STACK_CAP * 2;
    char *keys = key_stack;
    size_t *offsets = off_stack;
    uint64_t *lengths = length_stack;
    size_t length_bytes = n * sizeof *lengths;
    size_t cp_bytes = 0;
    size_t key_bytes = 0;
    size_t off_bytes = 0;

    if (n > HAN_STACK_CAP) {
        if (n > SIZE_MAX / (8u * sizeof *cps) || n > SIZE_MAX / 16u || n + 1u > SIZE_MAX / (4u * sizeof *offsets)) {
            out->status = FOLD_OVERFLOW;
            return;
        }
        cp_bytes = (n * 4u + 1u) * sizeof *cps;
        key_bytes = n * 16u;
        off_bytes = (n + 1u) * 4u * sizeof *offsets;
        cps = fold_internal_alloc(ctx->alloc, cp_bytes, alignof(uint32_t));
        keys = fold_internal_alloc(ctx->alloc, key_bytes, 1);
        offsets = fold_internal_alloc(ctx->alloc, off_bytes, alignof(size_t));
        lengths = fold_internal_alloc(ctx->alloc, length_bytes, alignof(uint64_t));
        if (cps == NULL || keys == NULL || offsets == NULL || lengths == NULL) {
            out->status = FOLD_NO_MEMORY;
            goto cleanup;
        }
        raw_cps = cps + n;
        var_cps = cps + n * 2u;
        nodes = cps + n * 3u;
    }
    if (ctx->graph != NULL) {
        memset(nodes, 0, (n + 1u) * sizeof *nodes);
        nodes[0] = ctx->graph->run_from;
        nodes[n] = ctx->graph->run_to;
    }

    size_t stride_k = n > HAN_STACK_CAP ? n * 4u : (size_t)(HAN_STACK_CAP * 4);
    size_t stride_o = n > HAN_STACK_CAP ? n + 1u : (size_t)(HAN_STACK_CAP + 1);
    ja_keys jk;
    bool has_ja_evidence = ja_build_keys(ctx, u, n, cps, raw_cps, var_cps, keys, offsets, stride_k, stride_o, lengths,
                                         ctx->graph != NULL ? nodes : NULL, &jk);
    if (has_ja_evidence) {
        emit_japanese_run_body(ctx, u, &jk, style, out);
    } else {
        emit_japanese_pure_han(ctx, u, &jk, style, out);
    }
    if (ctx->graph != NULL) {
        ja_join_han(ctx, &jk, out);
    }

cleanup:
    if (cp_bytes > 0) {
        if (cps != NULL) {
            fold_internal_free(ctx->alloc, cps, cp_bytes, alignof(uint32_t));
        }
        if (keys != NULL) {
            fold_internal_free(ctx->alloc, keys, key_bytes, 1);
        }
        if (offsets != NULL) {
            fold_internal_free(ctx->alloc, offsets, off_bytes, alignof(size_t));
        }
        if (lengths != NULL) {
            fold_internal_free(ctx->alloc, lengths, length_bytes, alignof(uint64_t));
        }
    }
}
