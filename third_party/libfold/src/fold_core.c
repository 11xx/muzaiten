#include "fold_internal.h"

static const uint8_t k_primary_styles[FOLD_STYLE_ARRAY_LEN] = {0};

static const uint8_t k_style_counts[FOLD_SCRIPT_COUNT] = {
    [FOLD_SCRIPT_NONE] = 1,         [FOLD_SCRIPT_INHERITED] = 1,   [FOLD_SCRIPT_LATIN] = 1,
    [FOLD_SCRIPT_LATIN_ALT] = 7,    [FOLD_SCRIPT_GREEK] = 6,       [FOLD_SCRIPT_CYRILLIC] = 8,
    [FOLD_SCRIPT_CYRILLIC_UK] = 1,  [FOLD_SCRIPT_CYRILLIC_BE] = 1, [FOLD_SCRIPT_CYRILLIC_SR] = 1,
    [FOLD_SCRIPT_ARMENIAN] = 5,     [FOLD_SCRIPT_GEORGIAN] = 2,    [FOLD_SCRIPT_HEBREW] = 5,
    [FOLD_SCRIPT_ARABIC] = 5,       [FOLD_SCRIPT_SYRIAC] = 3,      [FOLD_SCRIPT_THAANA] = 3,
    [FOLD_SCRIPT_BRAHMIC] = 6,      [FOLD_SCRIPT_THAI] = 5,        [FOLD_SCRIPT_LAO] = 6,
    [FOLD_SCRIPT_TIBETAN] = 6,      [FOLD_SCRIPT_KANA] = 3,        [FOLD_SCRIPT_HAN] = 1,
    [FOLD_SCRIPT_HANGUL] = 4,       [FOLD_SCRIPT_ARABIC_FA] = 5,   [FOLD_SCRIPT_LATIN_VI] = 1,
    [FOLD_SCRIPT_LATIN_VI_ALT] = 1,
};
static_assert(sizeof k_style_counts / sizeof k_style_counts[0] == FOLD_SCRIPT_COUNT, "style count table length");

uint32_t fold_version(void) {
    return FOLD_PIPELINE_VERSION;
}

int fold_internal_style_count(fold_script family) {
    if ((unsigned)family < FOLD_SCRIPT_COUNT) {
        return (int)k_style_counts[family];
    }
    return 1;
}

bool fold_internal_fold_ascii(const fold_allocator *alloc, const char *src, size_t src_len, bool with_index,
                              fold_result *out, fold_status *out_status) {
    bool upper = false;
    for (size_t i = 0; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c >= 0x7Fu || (c < 0x20u && (c < 0x09u || c > 0x0Du))) {
            return false;
        }
        if (c >= 'A' && c <= 'Z') {
            upper = true;
        }
    }
    if (with_index && src_len > UINT32_MAX) {
        *out_status = FOLD_CAPACITY;
        return true;
    }
    if (src_len > SIZE_MAX - 1 || (with_index && src_len > SIZE_MAX / sizeof(uint32_t))) {
        *out_status = FOLD_OVERFLOW;
        return true;
    }
    char *text = fold_internal_alloc(alloc, src_len + 1, 1);
    if (text == NULL) {
        *out_status = FOLD_NO_MEMORY;
        return true;
    }
    if (upper) {
        static const char lower[] = "\0\0\0\0\0\0\0\0\0\t\n\v\f\r\0\0"
                                    "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"
                                    " !\"#$%&'()*+,-./0123456789:;<=>?@"
                                    "abcdefghijklmnopqrstuvwxyz[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~";
        static_assert(sizeof lower == 128, "ASCII letter table");
        for (size_t i = 0; i < src_len; ++i) {
            text[i] = lower[(unsigned char)src[i]];
        }
    } else if (src_len > 0) {
        memcpy(text, src, src_len);
    }
    text[src_len] = '\0';

    uint32_t *idx = NULL;
    size_t idx_cap = 0;
    if (with_index && src_len > 0) {
        idx = fold_internal_alloc(alloc, src_len * sizeof(uint32_t), alignof(uint32_t));
        if (idx == NULL) {
            fold_internal_free(alloc, text, src_len + 1, 1);
            *out_status = FOLD_NO_MEMORY;
            return true;
        }
        idx_cap = src_len;
        for (size_t i = 0; i < src_len; i++) {
            idx[i] = (uint32_t)i;
        }
    }
    *out = (fold_result){
        .text = text,
        .text_len = src_len,
        .text_cap = src_len + 1,
        .src_index = idx,
        .src_index_len = with_index ? src_len : 0,
        .src_index_cap = idx_cap,
    };
    *out_status = FOLD_OK;
    return true;
}

enum {
    UNIT_STACK_CAP = 64,
    FIRST_FOLDS = 8,
};

typedef struct unit_vec {
    const fold_allocator *alloc;
    fold_unit *data;
    size_t len;
    size_t cap;
    fold_unit stack_buf[UNIT_STACK_CAP];
    fold_status status;
} unit_vec;

static void unit_vec_init(unit_vec *v, const fold_allocator *alloc) {
    v->alloc = alloc;
    v->data = v->stack_buf;
    v->len = 0;
    v->cap = UNIT_STACK_CAP;
    v->status = FOLD_OK;
}

static void unit_vec_deinit(unit_vec *v) {
    if (v->data != v->stack_buf && v->alloc != NULL) {
        fold_internal_free(v->alloc, v->data, v->cap * sizeof(fold_unit), alignof(fold_unit));
    }
    v->data = v->stack_buf;
    v->len = 0;
    v->cap = UNIT_STACK_CAP;
}

static bool unit_vec_push(unit_vec *v, fold_unit u) {
    if (v->status != FOLD_OK) {
        return false;
    }
    if (v->len == v->cap) {
        if (v->cap > (SIZE_MAX / sizeof(fold_unit)) / 2) {
            v->status = FOLD_OVERFLOW;
            return false;
        }
        size_t next_cap = v->cap * 2;
        fold_unit *next = NULL;
        if (v->data == v->stack_buf) {
            next = fold_internal_alloc(v->alloc, next_cap * sizeof(fold_unit), alignof(fold_unit));
            if (next != NULL) {
                memcpy(next, v->stack_buf, v->len * sizeof(fold_unit));
            }
        } else {
            next = fold_internal_realloc(v->alloc, v->data, v->cap * sizeof(fold_unit), next_cap * sizeof(fold_unit),
                                         alignof(fold_unit));
        }
        if (next == NULL) {
            v->status = FOLD_NO_MEMORY;
            return false;
        }
        v->data = next;
        v->cap = next_cap;
    }
    v->data[v->len++] = u;
    return true;
}

static bool is_japanese_pass(const uint8_t styles[FOLD_STYLE_ARRAY_LEN]) {
    uint8_t han = styles[FOLD_SCRIPT_HAN];
    uint8_t kana = styles[FOLD_SCRIPT_KANA];
    return han == 1u || han == 2u || kana == 1u || kana == 2u;
}

static bool is_token_spaced_family(fold_script family) {
    return family == FOLD_SCRIPT_HAN || family == FOLD_SCRIPT_KANA || family == FOLD_SCRIPT_HANGUL ||
           family == FOLD_SCRIPT_THAI || family == FOLD_SCRIPT_LAO || family == FOLD_SCRIPT_TIBETAN;
}

typedef struct pass_space_mark {
    bool added;
    size_t text_len;
    size_t idx_len;
} pass_space_mark;

static pass_space_mark pass_begin_space(fold_out *out, bool want_space, uint32_t src) {
    pass_space_mark mark = {0};
    if (want_space && out->len > 0 && out->text[out->len - 1] != ' ') {
        mark.added = true;
        mark.text_len = out->len;
        mark.idx_len = out->idx_len;
        (void)fold_internal_out_put_cp(out, ' ', src);
    }
    return mark;
}

static void pass_end_space(fold_out *out, pass_space_mark mark) {
    if (mark.added && out->len == mark.text_len + 1) {
        out->len = mark.text_len;
        if (out->with_index) {
            out->idx_len = mark.idx_len;
        }
    }
}

bool fold_internal_is_typed_geresh(const fold_tables *t, uint32_t cp) {
    return fold_internal_rule_letter(t, FOLD_LETTERS_ABJAD_TYPED_GERESH, cp) != 0u;
}

bool fold_internal_takes_geresh(const fold_tables *t, uint32_t letter, uint32_t mark) {
    fold_abjad_char c;
    return fold_internal_is_typed_geresh(t, mark) && fold_internal_abjad_char(t, letter, &c) &&
           (c.geresh & 0xFFu) != 0u;
}

bool fold_internal_after_quote(const fold_tables *t, const uint32_t *cps, size_t at) {
    size_t begin = at;
    while (at > 0) {
        fold_script script = fold_script_of(fold_internal_entry_for(t, cps[at - 1u]));
        if (fold_family_of(script) == FOLD_SCRIPT_HEBREW) {
            begin = at - 1u;
        } else if (script != FOLD_SCRIPT_INHERITED &&
                   (at < 2 || !fold_internal_takes_geresh(t, cps[at - 2u], cps[at - 1u]))) {
            break;
        }
        --at;
    }
    /* Marks before the first Hebrew letter belong to the run of another script. */
    return begin > 0 && fold_internal_is_typed_geresh(t, cps[begin - 1u]);
}

/* Whether the character at i belongs to the run of a script before it. */
static bool continues_run(uint32_t entry, const uint32_t *cps, size_t n, size_t i, fold_script family,
                          bool coalesce_ja) {
    fold_script script = fold_script_of(entry);
    fold_script own = fold_family_of(script);
    if (script == FOLD_SCRIPT_INHERITED ||
        (coalesce_ja ? own == FOLD_SCRIPT_HAN || own == FOLD_SCRIPT_KANA : own == family)) {
        return true;
    }
    return (family == FOLD_SCRIPT_THAI || family == FOLD_SCRIPT_LAO) && cps[i] == ' ' && i + 1 < n &&
           (cps[i + 1] == 0x0E46u || cps[i + 1] == 0x0EC6u);
}

static size_t collect_run(const fold_tables *t, const uint32_t *cps, size_t n, size_t i, fold_script family,
                          bool coalesce_ja, int style, int64_t src_override, uint32_t *mask, unit_vec *units) {
    size_t begin = i;
    while (i < n) {
        uint32_t cp = cps[i];
        uint32_t e = fold_internal_entry_for(t, cp);
        bool inside = continues_run(e, cps, n, i, family, coalesce_ja) ||
                      (family == FOLD_SCRIPT_LATIN_ALT && (style == 3 || style == 4) &&
                       ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z'))) ||
                      (family == FOLD_SCRIPT_CYRILLIC && (style == 3 || style == 5 || style == 6) &&
                       fold_internal_cyrillic_join(t, cps, n, i));
        if (!inside) {
            if (style <= 0 || family != FOLD_SCRIPT_HEBREW || units->len == 0) {
                break;
            }
            bool medial =
                i + 1 < n && continues_run(fold_internal_entry_for(t, cps[i + 1]), cps, n, i + 1, family, false);
            if (!fold_internal_takes_geresh(t, units->data[units->len - 1].cp, cp) ||
                (!medial && begin > 0 && fold_internal_is_typed_geresh(t, cps[begin - 1]))) {
                break;
            }
            cp = fold_internal_rule_letter(t, FOLD_LETTERS_ABJAD_TYPED_GERESH, cp);
            e = fold_internal_entry_for(t, cp);
        }
        *mask |= fold_mask_of(fold_script_of(e));
        uint32_t src = src_override >= 0 ? (uint32_t)src_override : (uint32_t)i;
        if (fold_has_decomp(e)) {
            fold_str_view form = fold_internal_decomp_of(t, cp);
            size_t pos = 0;
            while (pos < form.len) {
                uint32_t dcp = 0;
                pos += fold_internal_decode_utf8(form.data, form.len, pos, &dcp);
                if (!unit_vec_push(units, (fold_unit){dcp, fold_internal_entry_for(t, dcp), src})) {
                    return i;
                }
            }
        } else {
            if (!unit_vec_push(units, (fold_unit){cp, e, src})) {
                return i;
            }
        }
        i++;
    }
    return i;
}

/* What stays the same for a whole pass over the text. */
typedef struct pass_spec {
    const fold_tables *t;
    const fold_allocator *alloc;
    const uint8_t *styles;
    const fold_selection *selection;
    uint32_t full_mask;
    fold_pinyin_plan *pinyin;
    size_t variant;
    fold_pinyin_plan *words;
    uint32_t word_mask;
    size_t word_variant;
    bool token_spaces;
    bool shared_wylie;
    bool *hebrew_variant;
    fold_runs *runs; /* NULL when no other reading will share this one's runs. */
    fold_graph *graph;
} pass_spec;

static bool run_pass(const pass_spec *p, const uint32_t *cps, size_t begin, size_t n, int64_t src_override,
                     uint32_t *mask, fold_out *out);

void fold_internal_emit_primary(const fold_tables *t, const fold_unit *unit, fold_out *out) {
    uint32_t e = unit->entry;
    switch (fold_kind_of(e)) {
    case FOLD_KIND_KEEP:
    case FOLD_KIND_SCRIPT:
        (void)fold_internal_out_put_cp(out, unit->cp, unit->src);
        return;
    case FOLD_KIND_CHAR:
        (void)fold_internal_out_put_cp(out, fold_payload_of(e), unit->src);
        return;
    case FOLD_KIND_POOL: {
        fold_str_view v = fold_pool_slice(t, fold_payload_of(e), fold_length_of(e));
        (void)fold_internal_out_put_bytes(out, v.data, v.len, unit->src);
        return;
    }
    case FOLD_KIND_EXPAND: {
        fold_str_view v = fold_pool_slice(t, fold_payload_of(e), fold_length_of(e));
        uint32_t exp_cps[64];
        size_t exp_len = 0;
        size_t pos = 0;
        while (pos < v.len && exp_len < 64) {
            uint32_t cp = 0;
            pos += fold_internal_decode_utf8(v.data, v.len, pos, &cp);
            exp_cps[exp_len++] = cp;
        }
        uint32_t dummy_mask = 0;
        pass_spec primary = {.t = t, .alloc = out->alloc, .styles = k_primary_styles};
        (void)run_pass(&primary, exp_cps, 0, exp_len, (int64_t)unit->src, &dummy_mask, out);
        return;
    }
    case FOLD_KIND_DROP:
        return;
    }
}

static int japanese_style(const uint8_t styles[FOLD_STYLE_ARRAY_LEN]) {
    return styles[FOLD_SCRIPT_HAN] > 0u ? (int)styles[FOLD_SCRIPT_HAN] : (int)styles[FOLD_SCRIPT_KANA];
}

static void credit_style(const fold_ctx *ctx, fold_script script, int style, fold_out *out) {
    if (style > 0 && ctx->selection != NULL) {
        if (script == FOLD_SCRIPT_HAN && style > FOLD_HAN_PINYIN_STYLE) {
            if (style == FOLD_HAN_LOCAL_STYLE) {
                return; /* Credited where a listed name is found. */
            }
            fold_conventions_add(&out->conventions, ctx->selection->han_extra[style - FOLD_HAN_WADE_GILES_STYLE] - 1u);
            return;
        }
        const fold_convention_set *used = &ctx->selection->styles[script][style];
        fold_internal_conventions_join(&out->conventions, used);
    }
}

fold_convention_set fold_internal_style_conventions(const fold_selection *selection, fold_script group, int style) {
    fold_script script = group == FOLD_SCRIPT_HAN && style < FOLD_HAN_PINYIN_STYLE ? FOLD_SCRIPT_KANA : group;
    if (group != FOLD_SCRIPT_HAN || style <= FOLD_HAN_PINYIN_STYLE) {
        return selection->styles[script][style];
    }
    /* A run that is no listed name keeps its preferred reading. */
    fold_convention_set used = {0};
    if (style == FOLD_HAN_LOCAL_STYLE) {
        used = selection->styles[script][FOLD_HAN_PINYIN_STYLE];
    }
    uint32_t id = selection->han_extra[style - FOLD_HAN_WADE_GILES_STYLE];
    if (id != 0) {
        fold_conventions_add(&used, id - 1u);
    }
    return used;
}

static void dispatch_run(const fold_tables *t, fold_script family, bool coalesce_ja, const unit_vec *units,
                         const uint8_t styles[FOLD_STYLE_ARRAY_LEN], const fold_ctx *ctx, fold_out *out) {
    if (coalesce_ja) {
        int ja_style = japanese_style(styles);
        credit_style(ctx, FOLD_SCRIPT_KANA, ja_style, out);
        fold_internal_japanese_run(ctx, units->data, units->len, ja_style, out);
        return;
    }
    int style = (int)styles[family];
    if (family != FOLD_SCRIPT_LATIN_ALT && !(family == FOLD_SCRIPT_CYRILLIC && (style == 3 || style == 7))) {
        credit_style(ctx, family, style, out);
    }
    const fold_unit *u = units->data;
    size_t n = units->len;
    switch (family) {
    case FOLD_SCRIPT_KANA:
        fold_internal_kana(ctx, u, n, style, out);
        return;
    case FOLD_SCRIPT_HAN:
        fold_internal_han(ctx, u, n, style, out);
        return;
    case FOLD_SCRIPT_HANGUL:
        fold_internal_hangul(ctx, u, n, style, out);
        return;
    case FOLD_SCRIPT_GEORGIAN:
        fold_internal_georgian(t, u, n, out);
        return;
    case FOLD_SCRIPT_ARMENIAN:
        fold_internal_armenian(ctx, u, n, style, out);
        return;
    case FOLD_SCRIPT_GREEK:
        fold_internal_greek(ctx, u, n, style, out);
        return;
    case FOLD_SCRIPT_CYRILLIC:
        fold_internal_cyrillic(ctx, u, n, style, out);
        return;
    case FOLD_SCRIPT_THAI:
    case FOLD_SCRIPT_LAO:
        if (style > 0) {
            fold_internal_thai(ctx, u, n, style, out);
            return;
        }
        break;
    case FOLD_SCRIPT_BRAHMIC:
        if (style > 0) {
            fold_internal_brahmic(ctx, u, n, style, out);
            return;
        }
        break;
    case FOLD_SCRIPT_ARABIC:
        if (style > 0) {
            fold_internal_arabic(ctx, u, n, style, out);
            return;
        }
        break;
    case FOLD_SCRIPT_HEBREW:
        if (style > 0) {
            fold_internal_hebrew(ctx, u, n, style, out);
            return;
        }
        break;
    case FOLD_SCRIPT_SYRIAC:
        if (style > 0) {
            fold_internal_syriac(ctx, u, n, style, out);
            return;
        }
        break;
    case FOLD_SCRIPT_THAANA:
        if (style > 0) {
            fold_internal_thaana(ctx, u, n, style, out);
            return;
        }
        break;
    case FOLD_SCRIPT_TIBETAN:
        if (style > 0) {
            fold_internal_tibetan(ctx, u, n, style, out);
            return;
        }
        break;
    case FOLD_SCRIPT_LATIN_ALT:
        if (style > 0) {
            fold_internal_latin_alt(ctx, u, n, style, out);
            return;
        }
        break;
    case FOLD_SCRIPT_NONE:
    case FOLD_SCRIPT_INHERITED:
    case FOLD_SCRIPT_LATIN:
    case FOLD_SCRIPT_LATIN_VI:
    case FOLD_SCRIPT_LATIN_VI_ALT:
    case FOLD_SCRIPT_CYRILLIC_UK:
    case FOLD_SCRIPT_CYRILLIC_BE:
    case FOLD_SCRIPT_CYRILLIC_SR:
    case FOLD_SCRIPT_ARABIC_FA:
        break;
    }
    for (size_t k = 0; k < n; k++) {
        fold_internal_emit_primary(t, &u[k], out);
    }
}

/* Returns whether the last word written is one of a script written without spaces. */
static bool emit_non_script_unit(const pass_spec *p, uint32_t cp, uint32_t e, uint32_t src, uint32_t *mask,
                                 fold_out *out) {
    const fold_tables *t = p->t;
    switch (fold_kind_of(e)) {
    case FOLD_KIND_KEEP:
        (void)fold_internal_out_put_cp(out, cp, src);
        return false;
    case FOLD_KIND_CHAR:
        (void)fold_internal_out_put_cp(out, fold_payload_of(e), src);
        return false;
    case FOLD_KIND_POOL: {
        fold_str_view v = fold_pool_slice(t, fold_payload_of(e), fold_length_of(e));
        (void)fold_internal_out_put_bytes(out, v.data, v.len, src);
        return false;
    }
    case FOLD_KIND_EXPAND: {
        fold_str_view v = fold_pool_slice(t, fold_payload_of(e), fold_length_of(e));
        uint32_t exp_cps[64];
        size_t exp_len = 0;
        size_t pos = 0;
        while (pos < v.len && exp_len < 64) {
            uint32_t ecp = 0;
            pos += fold_internal_decode_utf8(v.data, v.len, pos, &ecp);
            exp_cps[exp_len++] = ecp;
        }
        return run_pass(p, exp_cps, 0, exp_len, (int64_t)src, mask, out);
    }
    case FOLD_KIND_DROP:
    case FOLD_KIND_SCRIPT:
        break;
    }
    return false;
}

/* Add what was written since the last run to the graph, so that the next run starts at a node. */
static void flush_words(fold_graph *g, const fold_out *out, uint32_t src) {
    if (out->len > g->pending.text && g->status == FOLD_OK) {
        uint32_t next = src > g->nodes[g->at].cut ? fold_internal_graph_cut(g, src)
                                                  : fold_internal_graph_node(g, src, g->nodes[g->at].rank + 1u);
        if (fold_internal_graph_words(g, out, g->pending, g->at, next, g->at_source, src, g->kind, false)) {
            g->at = next;
        }
    }
    g->at_source = src;
}

static bool has_word_choices(fold_script family, int style) {
    return (family == FOLD_SCRIPT_HANGUL && style >= 2) || (family == FOLD_SCRIPT_THAI && style == 2) ||
           (family == FOLD_SCRIPT_BRAHMIC && (style == 3 || style == 4));
}

/* The first pass counts the variable positions. Repeated words must agree with the choice they repeat. */
static void read_variable_words(const pass_spec *p, const unit_vec *units, const fold_ctx *ctx, fold_script family,
                                uint32_t src, uint32_t end, bool joined, fold_out *out) {
    fold_graph *g = ctx->graph;
    /* Thai alternatives change a word's spelling without moving its boundaries. Two passes cover every edge. */
    bool edges = family == FOLD_SCRIPT_THAI;
    fold_pinyin_plan choices = {.kind = edges ? FOLD_PLAN_WORD_EDGES : FOLD_PLAN_NONE};
    fold_ctx words = *ctx;
    words.pinyin = &choices;
    bool own_nodes = g->own_nodes;
    fold_out_mark mark = fold_internal_out_mark(out);
    bool any = false;
    for (size_t variant = 0, limit = 1; variant < limit && out->status == FOLD_OK; ++variant) {
        choices.cursor = 0;
        words.variant = variant;
        out->len = mark.text;
        out->idx_len = mark.index;
        dispatch_run(p->t, family, false, units, p->styles, &words, out);
        limit = edges ? (choices.cursor > 0 ? 2u : 1u) : 1u << choices.cursor;
        g->own_nodes = own_nodes || (!edges && choices.cursor != 0);
        if (fold_internal_graph_words(g, out, mark, g->run_from, g->run_to, src, end, g->kind, joined)) {
            any = true;
        }
    }
    g->own_nodes = own_nodes;
    if (edges && joined && choices.cursor >= 2 && out->status == FOLD_OK) {
        fold_convention_set allowed = fold_internal_style_conventions(p->selection, family, p->styles[family]);
        fold_internal_graph_join(g, g->run_from, g->run_to, &allowed);
    }
    g->complete = g->complete && !choices.capped;
    if (!any) {
        fold_internal_graph_silence(g, g->run_from, g->run_to, src, end);
    }
}

/* Join the words of each stretch of a Japanese run in every reading, or in its preferred reading if it is long. */
static void join_japanese_run(const pass_spec *p, const unit_vec *units, const fold_ctx *ctx, fold_out *out) {
    fold_graph *g = p->graph;
    fold_out_mark mark = fold_internal_out_mark(out);
    if (units->len > FOLD_MAX_JOINED_CHOICES) {
        fold_ctx whole = *ctx;
        whole.token_spaces = false;
        whole.graph = NULL;
        dispatch_run(p->t, FOLD_SCRIPT_KANA, true, units, p->styles, &whole, out);
    }
    fold_str_view preferred = {.data = out->text + mark.text, .len = out->len - mark.text};
    if (out->status == FOLD_OK) {
        fold_internal_graph_join_run(g, &out->conventions, preferred, units->data, units->len);
    }
}

/* Whether a Han run is one word too in a style other than pinyin. A run that is no listed name has the limit of pinyin
 * where it is read as that, and otherwise keeps its characters, which are searched one by one. */
static bool joins_han(const pass_spec *p, size_t len, const fold_out *out) {
    if (p->styles[FOLD_SCRIPT_HAN] == FOLD_HAN_LOCAL_STYLE && len > FOLD_MAX_JOINED_CHOICES) {
        uint32_t id = p->selection->han_extra[FOLD_HAN_LOCAL_STYLE - FOLD_HAN_WADE_GILES_STYLE];
        return id != 0 && fold_conventions_has(&out->conventions, id - 1u);
    }
    return !fold_conventions_is_empty(&out->conventions);
}

/* Read a run of a script written without spaces into the graph: its words, and all of it as one token. The handlers
 * for Japanese and Chinese add their words themselves, with every choice. */
static void read_run_words(const pass_spec *p, fold_script family, bool japanese, const unit_vec *units, uint32_t src,
                           uint32_t src_end, bool last, const fold_ctx *ctx, fold_out *out) {
    fold_graph *g = p->graph;
    g->run_from = g->at;
    g->run_to = last                            ? g->part_end
                : src_end > g->nodes[g->at].cut ? fold_internal_graph_cut(g, src_end)
                                                : fold_internal_graph_node(g, src_end, g->nodes[g->at].rank + 1u);
    g->run_source_end = src_end;
    g->is_literal = false;
    fold_out_mark mark = fold_internal_out_mark(out);
    bool joins = g->joins && units->len >= 2;
    bool extra_han = family == FOLD_SCRIPT_HAN && p->styles[family] > FOLD_HAN_PINYIN_STYLE;
    /* The syllables already in the graph also spell the joined reading. */
    bool syllables = joins && (extra_han || family == FOLD_SCRIPT_TIBETAN || family == FOLD_SCRIPT_LAO ||
                               family == FOLD_SCRIPT_THAI);
    bool variable = has_word_choices(family, p->styles[family]);
    if (variable) {
        read_variable_words(p, units, ctx, family, src, src_end, syllables, out);
    } else {
        dispatch_run(p->t, family, japanese, units, p->styles, ctx, out);
    }
    if (p->shared_wylie) {
        credit_style(ctx, FOLD_SCRIPT_TIBETAN, 2, out);
    }
    syllables = syllables && (!extra_han || joins_han(p, units->len, out));
    if (!variable && !japanese && (family != FOLD_SCRIPT_HAN || extra_han) &&
        !fold_internal_graph_words(g, out, mark, g->run_from, g->run_to, src, src_end, g->kind, syllables)) {
        fold_internal_graph_silence(g, g->run_from, g->run_to, src, src_end);
    }
    if (joins && japanese && units->len <= FOLD_MAX_JOINED_RUN) {
        join_japanese_run(p, units, ctx, out);
    }
    g->is_literal = true;
    g->at = g->run_to;
    g->at_source = src_end;
}

typedef struct latin_word {
    size_t end;
    uint32_t mask;
} latin_word;

static bool latin_member(fold_script s) {
    return s == FOLD_SCRIPT_LATIN || s == FOLD_SCRIPT_LATIN_ALT || s == FOLD_SCRIPT_INHERITED;
}

/* ASCII and accented letters can occupy separate runs of the same word. Scan each such word at most once. */
static uint32_t latin_word_mask(const fold_tables *t, const uint32_t *cps, size_t n, size_t i, latin_word *word) {
    if (i >= word->end) {
        while (i > 0 && latin_member(fold_family_of(fold_script_of(fold_internal_entry_for(t, cps[i - 1]))))) {
            i--;
        }
        word->mask = 0;
        for (; i < n; i++) {
            fold_script s = fold_script_of(fold_internal_entry_for(t, cps[i]));
            if (!latin_member(fold_family_of(s))) {
                break;
            }
            word->mask |= fold_mask_of(s);
        }
        word->end = i;
    }
    return word->mask;
}

/* Read the run of one script that starts at i, or copy it from an earlier reading. Returns the position after it. */
static size_t read_run(const pass_spec *p, const uint32_t *cps, size_t n, size_t i, int64_t src_override,
                       uint32_t *mask, bool *prev_spaced, latin_word *word, fold_out *out) {
    fold_script family = fold_family_of(fold_script_of(fold_internal_entry_for(p->t, cps[i])));
    bool japanese = is_japanese_pass(p->styles) && (family == FOLD_SCRIPT_HAN || family == FOLD_SCRIPT_KANA);
    bool spaced = japanese || is_token_spaced_family(family);
    uint32_t src = src_override >= 0 ? (uint32_t)src_override : (uint32_t)i;
    pass_space_mark space = pass_begin_space(out, p->token_spaces && (*prev_spaced || spaced), src);
    size_t text = out->len;
    size_t index = out->idx_len;
    size_t end = i;

    bool variable = (p->word_mask & fold_mask_of(family)) != 0;
    fold_run_key key = {
        .begin = i,
        .style = japanese ? japanese_style(p->styles) : (int)p->styles[family],
        .japanese = japanese,
        .preceding = out->len > 0 ? out->text[out->len - 1] : '\0',
        .plan = variable ? p->words : p->pinyin,
        .word_start = variable ? (uint8_t)(p->words->cursor + 1) : 0,
        .variant = variable ? p->word_variant : p->variant,
    };
    /* The primary fold of these scripts keeps their characters, which the graph takes like any other text. */
    bool to_graph = p->graph != NULL && spaced && (japanese || p->styles[family] > 0u);
    if (to_graph) {
        flush_words(p->graph, out, src);
    }
    bool shares = p->runs != NULL && src_override < 0 && (key.plan == NULL || !key.plan->counting);
    if (!shares || !fold_internal_runs_copy(p->runs, &key, out, &end)) {
        size_t cursor = key.plan != NULL ? key.plan->cursor : 0;
        fold_convention_set earlier = out->conventions;
        out->conventions = (fold_convention_set){0};
        unit_vec units;
        unit_vec_init(&units, p->alloc);
        fold_ctx ctx = {
            .tables = p->t,
            .alloc = p->alloc,
            .mask = p->full_mask | *mask,
            .before = (src_override < 0 && i > 0) ? cps[i - 1] : 0u,
            .pinyin = key.plan,
            .variant = key.variant,
            .token_spaces = p->token_spaces,
            .selection = p->selection,
            .han = to_graph && (japanese || family == FOLD_SCRIPT_HAN) ? &p->graph->space->han : NULL,
            .graph = to_graph ? p->graph : NULL,
        };
        if (family == FOLD_SCRIPT_LATIN_ALT &&
            (ctx.mask & (fold_mask_of(FOLD_SCRIPT_LATIN_VI) | fold_mask_of(FOLD_SCRIPT_LATIN_VI_ALT))) != 0u) {
            ctx.mask = latin_word_mask(p->t, cps, n, i, word);
        }
        end = collect_run(p->t, cps, n, i, family, japanese, key.style, src_override, mask, &units);
        end = end > i ? end : i + 1;
        if (units.status != FOLD_OK) {
            out->status = units.status;
        } else if (to_graph) {
            uint32_t src_end = src_override >= 0 ? src + 1u : (uint32_t)end;
            read_run_words(p, family, japanese, &units, src, src_end, src_override < 0 && end == n, &ctx, out);
        } else if (units.len > 0) {
            dispatch_run(p->t, family, japanese, &units, p->styles, &ctx, out);
        }
        unit_vec_deinit(&units);
        if (shares && out->status == FOLD_OK) {
            size_t taken = key.plan != NULL ? key.plan->cursor - cursor : 0;
            if (!fold_internal_runs_add(p->runs, &key, taken, out, text, index, end)) {
                out->status = FOLD_NO_MEMORY;
            }
        }
        fold_internal_conventions_join(&out->conventions, &earlier);
    }
    if (to_graph) {
        /* Words that are not in the graph yet have no part in what the run used. */
        p->graph->pending = fold_internal_out_mark(out);
        out->conventions = (fold_convention_set){0};
    }
    if (out->len > text || spaced) {
        *prev_spaced = spaced; /* A character without a sound still divides the words around it. */
    }
    pass_end_space(out, space);
    return end;
}

static bool run_pass(const pass_spec *p, const uint32_t *cps, size_t begin, size_t n, int64_t src_override,
                     uint32_t *mask, fold_out *out) {
    const fold_tables *t = p->t;
    const uint8_t *styles = p->styles;
    fold_pinyin_plan *pinyin = p->pinyin;
    bool token_spaces = p->token_spaces;
    bool ja_pass = is_japanese_pass(styles);
    bool prev_spaced = false;
    latin_word word = {0};
    size_t i = begin;
    while (i < n && out->status == FOLD_OK && (pinyin == NULL || pinyin->status == FOLD_OK)) {
        if (cps[i] < 0x80u) {
            size_t j = i + 1;
            while (j < n && cps[j] < 0x80u) {
                j++;
            }
            uint32_t src = src_override >= 0 ? (uint32_t)src_override : (uint32_t)i;
            pass_space_mark mark = pass_begin_space(out, token_spaces && prev_spaced && cps[i] != ' ', src);
            size_t before_len = out->len;
            (void)fold_internal_out_put_ascii(out, cps + i, j - i, src, src_override < 0);
            prev_spaced = prev_spaced && out->len == before_len;
            pass_end_space(out, mark);
            i = j;
            continue;
        }
        uint32_t cp = cps[i];
        uint32_t e = fold_internal_entry_for(t, cp);
        fold_script script = fold_script_of(e);
        fold_script family = fold_family_of(script);
        bool coalesce_ja = ja_pass && (family == FOLD_SCRIPT_HAN || family == FOLD_SCRIPT_KANA);
        bool spaced_run = coalesce_ja || is_token_spaced_family(family);
        if (fold_kind_of(e) == FOLD_KIND_SCRIPT || styles[family] > 0u || coalesce_ja || (token_spaces && spaced_run)) {
            i = read_run(p, cps, n, i, src_override, mask, &prev_spaced, &word, out);
            if (out->status != FOLD_OK) {
                return prev_spaced;
            }
            continue;
        }
        *mask |= fold_mask_of(script);
        uint32_t src = src_override >= 0 ? (uint32_t)src_override : (uint32_t)i;
        pass_space_mark mark = pass_begin_space(out, token_spaces && (prev_spaced || spaced_run), src);
        size_t before_len = out->len;
        bool ends_spaced = emit_non_script_unit(p, cp, e, src, mask, out) || spaced_run;
        bool wrote = out->len > before_len;
        pass_end_space(out, mark);
        if (wrote) {
            prev_spaced = ends_spaced;
        }
        i++;
    }
    return prev_spaced;
}

static void primary_pass(const pass_spec *p, const uint32_t *cps, size_t len, uint32_t *mask, fold_out *out) {
    bool spaced = false;
    latin_word word = {0};
    for (size_t i = 0; i < len && out->status == FOLD_OK;) {
        i = fold_internal_out_simple(out, p->t, cps, i, len, mask);
        if (i == len || out->status != FOLD_OK) {
            break;
        }
        uint32_t e = fold_internal_entry_for(p->t, cps[i]);
        if (fold_kind_of(e) == FOLD_KIND_SCRIPT) {
            i = read_run(p, cps, len, i, -1, mask, &spaced, &word, out);
        } else {
            *mask |= fold_mask_of(fold_script_of(e));
            (void)emit_non_script_unit(p, cps[i], e, (uint32_t)i, mask, out);
            i++;
        }
    }
}

void fold_internal_begin_readings(fold_selection *selection, fold_readings *readings, size_t length) {
    readings->length = length;
    readings->name.count = 0;
    readings->plain.length = 0;
    readings->thai = NULL;
    readings->units = readings->local;
    readings->end = 0;
    selection->readings = readings;
}

void fold_internal_end_readings(fold_selection *selection, const fold_allocator *alloc) {
    fold_readings *readings = selection->readings;
    if (readings->thai != NULL) {
        fold_internal_clear_thai(alloc, readings);
    }
    if (readings->units != readings->local) {
        fold_internal_free(alloc, readings->units, 2 * readings->length * sizeof(fold_unit), alignof(fold_unit));
    }
    selection->readings = NULL;
}

/* The units of one script separated only by plain spaces have the same boundaries in every
 * spelling. Script changes and spaces before repetition signs need the general pass. */
static fold_script prepare_runs(const pass_spec *p, const uint32_t *cps, size_t begin, size_t n, fold_readings *r,
                                fold_out *out) {
    fold_script family = fold_family_of(fold_script_of(fold_internal_entry_for(p->t, cps[begin])));
    if (family < FOLD_SCRIPT_GREEK || family == FOLD_SCRIPT_HAN || family == FOLD_SCRIPT_KANA) {
        return FOLD_SCRIPT_NONE;
    }
    size_t capacity = sizeof r->local / sizeof r->local[0];
    if (n - begin > capacity) {
        if (p->graph != NULL || n > 1024) {
            return FOLD_SCRIPT_NONE;
        }
        capacity = 2 * r->length;
        fold_unit *data = fold_internal_alloc(p->alloc, capacity * sizeof *data, alignof(fold_unit));
        if (data == NULL) {
            out->status = FOLD_NO_MEMORY;
            return FOLD_SCRIPT_NONE;
        }
        r->units = data;
    }
    r->count = 0;
    for (size_t i = begin; i < n; i++) {
        uint32_t cp = cps[i];
        uint32_t entry = fold_internal_entry_for(p->t, cp);
        if (cp == ' ') {
            if (p->token_spaces || (family == FOLD_SCRIPT_HEBREW && fold_internal_is_typed_geresh(p->t, cp)) ||
                (family == FOLD_SCRIPT_CYRILLIC && fold_internal_cyrillic_join(p->t, cps, n, i)) ||
                (i + 1 < n && (cps[i + 1] == 0x0E46u || cps[i + 1] == 0x0EC6u))) {
                return FOLD_SCRIPT_NONE;
            }
        } else {
            fold_script script = fold_script_of(entry);
            bool mark = script == FOLD_SCRIPT_INHERITED && i > begin && cps[i - 1] != ' ';
            if (cp < 0x80u || (!mark && fold_family_of(script) != family)) {
                return FOLD_SCRIPT_NONE;
            }
            if (fold_has_decomp(entry)) {
                fold_str_view form = fold_internal_decomp_of(p->t, cp);
                if (form.len == 0) {
                    return FOLD_SCRIPT_NONE;
                }
                for (size_t pos = 0; pos < form.len;) {
                    pos += fold_internal_decode_utf8(form.data, form.len, pos, &cp);
                    if (r->count == capacity || cp == ' ') {
                        return FOLD_SCRIPT_NONE;
                    }
                    r->units[r->count++] = (fold_unit){cp, fold_internal_entry_for(p->t, cp), (uint32_t)i};
                }
                continue;
            }
        }
        if (r->count == capacity) {
            return FOLD_SCRIPT_NONE;
        }
        r->units[r->count++] = (fold_unit){cp, entry, (uint32_t)i};
    }
    return family;
}

static bool read_prepared(const pass_spec *p, const uint32_t *cps, size_t begin, size_t n, fold_out *out) {
    if (begin == n || p->selection == NULL || p->selection->readings == NULL || p->runs != NULL ||
        out->status != FOLD_OK) {
        return false;
    }
    fold_readings *r = p->selection->readings;
    if (r->end != n || r->begin != begin) {
        r->end = n;
        r->begin = begin;
        r->family = prepare_runs(p, cps, begin, n, r, out);
    }
    fold_script family = r->family;
    if (family == FOLD_SCRIPT_NONE || p->styles[family] == 0) {
        return false;
    }
    bool variable = (p->word_mask & fold_mask_of(family)) != 0;
    fold_ctx ctx = {
        .tables = p->t,
        .alloc = p->alloc,
        .mask = p->full_mask,
        .selection = p->selection,
        .pinyin = variable ? p->words : p->pinyin,
        .variant = variable ? p->word_variant : p->variant,
        .token_spaces = p->token_spaces,
        .graph = is_token_spaced_family(family) ? p->graph : NULL,
    };
    unit_vec units;
    for (size_t i = 0; i < r->count && out->status == FOLD_OK;) {
        size_t j = i + 1;
        uint32_t src = r->units[i].src;
        if (r->units[i].cp == ' ') {
            while (j < r->count && r->units[j].cp == ' ') {
                ++j;
            }
            (void)fold_internal_out_put_ascii(out, cps + src, j - i, src, true);
        } else {
            if (p->token_spaces) {
                j = r->count;
            } else {
                while (j < r->count && r->units[j].cp != ' ') {
                    ++j;
                }
            }
            units.data = r->units + i;
            units.len = j - i;
            ctx.before = src > 0 ? cps[src - 1] : 0;
            if (ctx.graph != NULL) {
                read_run_words(p, family, false, &units, src, (uint32_t)n, true, &ctx, out);
                ctx.graph->pending = fold_internal_out_mark(out);
            } else {
                dispatch_run(p->t, family, false, &units, p->styles, &ctx, out);
            }
        }
        i = j;
    }
    return true;
}

static fold_status fold_pass(const pass_spec *p, const uint32_t *cps, size_t len, const uint32_t *src_map,
                             bool with_index, uint32_t *mask, fold_result *out) {
    fold_pinyin_plan *pinyin = p->pinyin;
    fold_out buf = {0};
    fold_internal_out_init(&buf, p->alloc, with_index, len + 8);
    if (pinyin != NULL) {
        pinyin->cursor = 0;
    }
    if (p->styles == k_primary_styles && !p->token_spaces) {
        primary_pass(p, cps, len, mask, &buf);
    } else if (!read_prepared(p, cps, 0, len, &buf)) {
        (void)run_pass(p, cps, 0, len, -1, mask, &buf);
    }
    if (pinyin != NULL && pinyin->status != FOLD_OK) {
        fold_internal_out_deinit(&buf);
        return pinyin->status;
    }
    if (p->hebrew_variant != NULL) {
        *p->hebrew_variant = buf.hebrew_variant;
    }
    fold_status st = fold_internal_out_take(&buf, out);
    if (st == FOLD_OK && with_index && src_map != NULL) {
        for (size_t k = 0; k < out->src_index_len; k++) {
            out->src_index[k] = src_map[out->src_index[k]];
        }
    }
    return st;
}

static bool grow_u32_array(const fold_allocator *alloc, uint32_t **ptr, size_t *cap, size_t needed) {
    if (needed <= *cap) {
        return true;
    }
    if (needed > SIZE_MAX / sizeof(uint32_t)) {
        return false;
    }
    size_t next_cap = *cap > 0 ? *cap : 16;
    while (next_cap < needed) {
        if (next_cap > (SIZE_MAX / sizeof(uint32_t)) / 2) {
            next_cap = needed;
            break;
        }
        next_cap *= 2;
    }
    uint32_t *next =
        fold_internal_realloc(alloc, *ptr, (*cap) * sizeof(uint32_t), next_cap * sizeof(uint32_t), alignof(uint32_t));
    if (next == NULL) {
        return false;
    }
    *ptr = next;
    *cap = next_cap;
    return true;
}

void fold_internal_plan_position(fold_pinyin_plan *plan, uint32_t radix, uint32_t src, uint32_t primary_radix) {
    if (plan == NULL || plan->status != FOLD_OK) {
        return;
    }
    if (!plan->counting) {
        plan->cursor++;
        return;
    }
    size_t needed = plan->radices_len + 1;
    if (!grow_u32_array(plan->alloc, &plan->radices, &plan->radices_cap, needed) ||
        !grow_u32_array(plan->alloc, &plan->primary_radices, &plan->primary_cap, needed) ||
        !grow_u32_array(plan->alloc, &plan->runs, &plan->runs_cap, needed)) {
        plan->status = FOLD_NO_MEMORY;
        return;
    }
    plan->radices[plan->radices_len] = radix;
    plan->primary_radices[plan->radices_len] = (primary_radix > 0u && primary_radix < radix) ? primary_radix : radix;
    plan->runs[plan->radices_len] = src < plan->source_runs_len ? plan->source_runs[src] : 0u;
    plan->radices_len++;
}

uint8_t fold_internal_plan_choice_at(const fold_pinyin_plan *plan, size_t variant, size_t column) {
    return column < plan->choice_stride && variant < plan->choice_count
               ? plan->choices[variant * plan->choice_stride + column]
               : 0u;
}

uint8_t fold_internal_plan_choice(const fold_pinyin_plan *plan, size_t variant) {
    return plan != NULL && plan->cursor > 0 ? fold_internal_plan_choice_at(plan, variant, plan->cursor - 1) : 0u;
}

static void plan_init(fold_pinyin_plan *plan, fold_plan_kind kind, const fold_allocator *alloc) {
    *plan = (fold_pinyin_plan){
        .alloc = alloc,
        .kind = kind,
        .product = 1,
        .status = FOLD_OK,
    };
}

static void plan_deinit(fold_pinyin_plan *plan, bool owns_source_runs) {
    if (plan->alloc != NULL) {
        fold_internal_free(plan->alloc, plan->radices, plan->radices_cap * sizeof(uint32_t), alignof(uint32_t));
        fold_internal_free(plan->alloc, plan->primary_radices, plan->primary_cap * sizeof(uint32_t), alignof(uint32_t));
        fold_internal_free(plan->alloc, plan->runs, plan->runs_cap * sizeof(uint32_t), alignof(uint32_t));
        fold_internal_free(plan->alloc, plan->choices, plan->choice_cap * plan->choice_stride, 1);
        if (owns_source_runs) {
            fold_internal_free(plan->alloc, plan->source_runs, plan->source_runs_len * sizeof(uint32_t),
                               alignof(uint32_t));
        }
    }
    *plan = (fold_pinyin_plan){0};
}

static bool choice_table_push(const fold_allocator *alloc, uint8_t **rows, size_t *count, size_t *cap, size_t stride,
                              const uint8_t *row) {
    if (stride == 0) {
        (*count)++;
        return true;
    }
    if (*count == *cap) {
        size_t next_cap = *cap > 0 ? *cap * 2 : 16;
        if (next_cap > SIZE_MAX / stride) {
            return false;
        }
        uint8_t *next = fold_internal_realloc(alloc, *rows, (*cap) * stride, next_cap * stride, 1);
        if (next == NULL) {
            return false;
        }
        *rows = next;
        *cap = next_cap;
    }
    memcpy(*rows + (*count) * stride, row, stride);
    (*count)++;
    return true;
}

static bool row_in_table(const uint8_t *table, size_t count, size_t stride, const uint8_t *row) {
    for (size_t i = 0; i < count; i++) {
        if (stride == 0 || memcmp(table + i * stride, row, stride) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct ordered_dfs {
    const fold_allocator *alloc;
    const uint32_t *radices;
    size_t n;
    size_t limit;
    const uint8_t *uniform;
    size_t uniform_count;
    uint8_t *choice;
    uint8_t **rows;
    size_t *count;
    size_t *cap;
    fold_status status;
} ordered_dfs;

static void visit_ordered(ordered_dfs *ctx, size_t at, size_t remaining) {
    if (ctx->status != FOLD_OK || *ctx->count >= ctx->limit) {
        return;
    }
    if (remaining == 0) {
        if (!row_in_table(ctx->uniform, ctx->uniform_count, ctx->n, ctx->choice)) {
            if (!choice_table_push(ctx->alloc, ctx->rows, ctx->count, ctx->cap, ctx->n, ctx->choice)) {
                ctx->status = FOLD_NO_MEMORY;
            }
        }
        return;
    }
    for (size_t pos = at; pos + remaining <= ctx->n && *ctx->count < ctx->limit && ctx->status == FOLD_OK; pos++) {
        for (uint32_t r = 1; r < ctx->radices[pos] && *ctx->count < ctx->limit && ctx->status == FOLD_OK; r++) {
            ctx->choice[pos] = (uint8_t)r;
            visit_ordered(ctx, pos + 1, remaining - 1);
        }
        ctx->choice[pos] = 0;
    }
}

static fold_status build_ordered_choices(const fold_allocator *alloc, const uint32_t *radices, size_t n, size_t limit,
                                         bool every_uniform, uint8_t **out_rows, size_t *out_count, size_t *out_cap) {
    *out_rows = NULL;
    *out_count = 0;
    *out_cap = 0;
    if (n == 0 || limit <= 1) {
        if (n > 0) {
            uint8_t *z = fold_internal_alloc(alloc, n, 1);
            if (z == NULL) {
                return FOLD_NO_MEMORY;
            }
            memset(z, 0, n);
            *out_rows = z;
            *out_cap = 1;
        }
        *out_count = 1;
        return FOLD_OK;
    }

    uint8_t *choice = fold_internal_alloc(alloc, n, 1);
    if (choice == NULL) {
        return FOLD_NO_MEMORY;
    }
    memset(choice, 0, n);

    uint8_t *rows = NULL;
    size_t count = 0;
    size_t cap = 0;
    uint8_t *uniform = NULL;
    size_t uniform_count = 0;
    size_t uniform_cap = 0;
    fold_status status = FOLD_NO_MEMORY;

    if (!choice_table_push(alloc, &rows, &count, &cap, n, choice)) {
        goto cleanup;
    }
    uint32_t max_radix = 1;
    size_t branching = 0;
    for (size_t i = 0; i < n; i++) {
        branching += radices[i] > 1u;
        if (radices[i] > max_radix) {
            max_radix = radices[i];
        }
    }
    uint32_t u_target = every_uniform ? (max_radix > 0u ? max_radix - 1u : 0u) : 1u;
    for (uint32_t k = 1; k <= u_target; k++) {
        for (size_t at = 0; at < n; at++) {
            choice[at] = (uint8_t)(k < radices[at] ? k : 0u);
        }
        if (!choice_table_push(alloc, &uniform, &uniform_count, &uniform_cap, n, choice)) {
            goto cleanup;
        }
    }
    size_t take_u = uniform_count < limit - 1 ? uniform_count : limit - 1;
    for (size_t i = 0; i < take_u; i++) {
        if (!choice_table_push(alloc, &rows, &count, &cap, n, uniform + i * n)) {
            goto cleanup;
        }
    }
    ordered_dfs dfs = {
        .alloc = alloc,
        .radices = radices,
        .n = n,
        .limit = limit,
        .uniform = uniform,
        .uniform_count = uniform_count,
        .choice = choice,
        .rows = &rows,
        .count = &count,
        .cap = &cap,
        .status = FOLD_OK,
    };
    for (size_t weight = 1; weight <= branching && count < limit && dfs.status == FOLD_OK; weight++) {
        memset(choice, 0, n);
        visit_ordered(&dfs, 0, weight);
    }
    status = dfs.status;
    if (status == FOLD_OK) {
        fold_internal_free(alloc, uniform, uniform_cap * n, 1);
        fold_internal_free(alloc, choice, n, 1);
        *out_rows = rows;
        *out_count = count;
        *out_cap = cap;
        return FOLD_OK;
    }

cleanup:
    fold_internal_free(alloc, uniform, uniform_cap * n, 1);
    fold_internal_free(alloc, rows, cap * n, 1);
    fold_internal_free(alloc, choice, n, 1);
    return status;
}

typedef struct run_group {
    uint32_t *radices;
    size_t *positions;
    size_t len;
    size_t radices_cap;
    size_t positions_cap;
    uint8_t *choices;
    size_t choice_count;
    size_t choice_cap;
} run_group;

static void free_run_groups(const fold_allocator *alloc, run_group *groups, size_t count) {
    if (groups == NULL) {
        return;
    }
    for (size_t r = 0; r < count; r++) {
        fold_internal_free(alloc, groups[r].radices, groups[r].radices_cap * sizeof(uint32_t), alignof(uint32_t));
        fold_internal_free(alloc, groups[r].positions, groups[r].positions_cap * sizeof(size_t), alignof(size_t));
        fold_internal_free(alloc, groups[r].choices, groups[r].choice_cap * groups[r].len, 1);
    }
    fold_internal_free(alloc, groups, count * sizeof(run_group), alignof(run_group));
}

static bool run_group_push(const fold_allocator *alloc, run_group *g, uint32_t radix, size_t pos) {
    if (g->len == g->radices_cap) {
        size_t next_cap = g->radices_cap > 0 ? g->radices_cap * 2 : 8;
        uint32_t *nr = fold_internal_realloc(alloc, g->radices, g->radices_cap * sizeof(uint32_t),
                                             next_cap * sizeof(uint32_t), alignof(uint32_t));
        if (nr == NULL) {
            return false;
        }
        g->radices = nr;
        g->radices_cap = next_cap;
    }
    if (g->len == g->positions_cap) {
        size_t next_cap = g->positions_cap > 0 ? g->positions_cap * 2 : 8;
        size_t *np = fold_internal_realloc(alloc, g->positions, g->positions_cap * sizeof(size_t),
                                           next_cap * sizeof(size_t), alignof(size_t));
        if (np == NULL) {
            return false;
        }
        g->positions = np;
        g->positions_cap = next_cap;
    }
    g->radices[g->len] = radix;
    g->positions[g->len] = pos;
    g->len++;
    return true;
}

static fold_status prepare_capped_choices(fold_pinyin_plan *plan) {
    size_t n = plan->radices_len;
    size_t run_count = 0;
    for (size_t i = 0; i < n; i++) {
        if ((size_t)plan->runs[i] + 1 > run_count) {
            run_count = (size_t)plan->runs[i] + 1;
        }
    }
    if (run_count > SIZE_MAX / sizeof(run_group)) {
        return FOLD_OVERFLOW;
    }
    run_group *groups = fold_internal_alloc(plan->alloc, run_count * sizeof(run_group), alignof(run_group));
    if (groups == NULL) {
        return FOLD_NO_MEMORY;
    }
    memset(groups, 0, run_count * sizeof(run_group));

    fold_status status = FOLD_OK;
    for (size_t i = 0; i < n; i++) {
        if (!run_group_push(plan->alloc, &groups[plan->runs[i]], plan->radices[i], i)) {
            status = FOLD_NO_MEMORY;
            goto cleanup;
        }
    }

    size_t variants = 1;
    for (size_t r = 0; r < run_count; r++) {
        status = build_ordered_choices(plan->alloc, groups[r].radices, groups[r].len, FOLD_MAX_PINYIN_VARIANTS, true,
                                       &groups[r].choices, &groups[r].choice_count, &groups[r].choice_cap);
        if (status != FOLD_OK) {
            goto cleanup;
        }
        if (groups[r].choice_count > variants) {
            variants = groups[r].choice_count;
        }
    }

    uint8_t *row = fold_internal_alloc(plan->alloc, n, 1);
    if (row == NULL) {
        status = FOLD_NO_MEMORY;
        goto cleanup;
    }
    plan->choice_stride = n;
    for (size_t k = 0; k < variants; k++) {
        memset(row, 0, n);
        for (size_t r = 0; r < run_count; r++) {
            const run_group *g = &groups[r];
            if (g->len == 0 || g->choice_count == 0) {
                continue;
            }
            const uint8_t *sel = g->choices + (k % g->choice_count) * g->len;
            for (size_t j = 0; j < g->len; j++) {
                row[g->positions[j]] = sel[j];
            }
        }
        if (!choice_table_push(plan->alloc, &plan->choices, &plan->choice_count, &plan->choice_cap, n, row)) {
            fold_internal_free(plan->alloc, row, n, 1);
            status = FOLD_NO_MEMORY;
            goto cleanup;
        }
    }
    fold_internal_free(plan->alloc, row, n, 1);

cleanup:
    free_run_groups(plan->alloc, groups, run_count);
    return status;
}

static uint64_t sat_mul_u64_u32(uint64_t a, uint32_t b) {
    uint64_t lo = (a & UINT64_C(0xFFFFFFFF)) * (uint64_t)b;
    uint64_t hi = (a >> 32) * (uint64_t)b + (lo >> 32);
    if (hi > UINT64_C(0xFFFFFFFF)) {
        return UINT64_MAX;
    }
    return (hi << 32) | (lo & UINT64_C(0xFFFFFFFF));
}

/* A column of radix one participates only in the shared regional reading. Keep each column in the plan so that
 * cached runs see the choices that affect them, including across spaces and punctuation. */
static fold_status append_regional_choice(fold_pinyin_plan *plan) {
    if (plan->product < UINT64_MAX) {
        ++plan->product;
    }
    if (plan->choice_count >= FOLD_MAX_PINYIN_VARIANTS) {
        plan->capped = true;
        return FOLD_OK;
    }
    size_t n = plan->radices_len;
    uint8_t *row = fold_internal_alloc(plan->alloc, n, 1);
    if (row == NULL) {
        return FOLD_NO_MEMORY;
    }
    for (size_t i = 0; i < n; ++i) {
        row[i] = plan->radices[i] == 1u ? 1u : 0u;
    }
    bool added = choice_table_push(plan->alloc, &plan->choices, &plan->choice_count, &plan->choice_cap, n, row);
    fold_internal_free(plan->alloc, row, n, 1);
    return added ? FOLD_OK : FOLD_NO_MEMORY;
}

static fold_status prepare_choices(fold_pinyin_plan *plan) {
    plan->product = 1;
    bool regional = false;
    for (size_t i = 0; i < plan->radices_len; i++) {
        plan->product = sat_mul_u64_u32(plan->product, plan->radices[i]);
        regional = regional || plan->radices[i] == 1u;
    }
    plan->capped = plan->product > FOLD_MAX_PINYIN_VARIANTS;
    fold_status status;
    if (plan->capped) {
        status = prepare_capped_choices(plan);
    } else {
        plan->choice_stride = plan->radices_len;
        status = build_ordered_choices(plan->alloc, plan->radices, plan->radices_len, (size_t)plan->product, false,
                                       &plan->choices, &plan->choice_count, &plan->choice_cap);
    }
    return status == FOLD_OK && regional ? append_regional_choice(plan) : status;
}

typedef struct tied_dfs {
    fold_pinyin_plan *plan;
    const size_t *alt_positions;
    size_t alt_count;
    size_t max_candidates;
    size_t seed_count;
    uint8_t *choice;
    fold_status status;
} tied_dfs;

static bool tied_append_unique(tied_dfs *ctx) {
    if (ctx->plan->choice_count >= ctx->max_candidates) {
        return false;
    }
    if (row_in_table(ctx->plan->choices, ctx->seed_count, ctx->plan->radices_len, ctx->choice)) {
        return true;
    }
    if (!choice_table_push(ctx->plan->alloc, &ctx->plan->choices, &ctx->plan->choice_count, &ctx->plan->choice_cap,
                           ctx->plan->radices_len, ctx->choice)) {
        ctx->status = FOLD_NO_MEMORY;
        return false;
    }
    return ctx->plan->choice_count < ctx->max_candidates;
}

static void visit_tied(tied_dfs *ctx, size_t at, size_t remaining, bool has_alt, size_t alt_idx) {
    fold_pinyin_plan *plan = ctx->plan;
    size_t n = plan->radices_len;
    if (ctx->status != FOLD_OK || plan->choice_count >= ctx->max_candidates) {
        return;
    }
    if (remaining == 0) {
        if (has_alt) {
            (void)tied_append_unique(ctx);
        }
        return;
    }
    if (!has_alt && remaining == 1) {
        for (size_t i = alt_idx;
             i < ctx->alt_count && plan->choice_count < ctx->max_candidates && ctx->status == FOLD_OK; i++) {
            size_t pos = ctx->alt_positions[i];
            for (uint32_t r = plan->primary_radices[pos];
                 r < plan->radices[pos] && plan->choice_count < ctx->max_candidates && ctx->status == FOLD_OK; r++) {
                ctx->choice[pos] = (uint8_t)r;
                (void)tied_append_unique(ctx);
            }
            ctx->choice[pos] = 0;
        }
        return;
    }
    for (size_t pos = at; pos + remaining <= n && plan->choice_count < ctx->max_candidates && ctx->status == FOLD_OK;
         pos++) {
        while (alt_idx < ctx->alt_count && ctx->alt_positions[alt_idx] < pos) {
            alt_idx++;
        }
        if (!has_alt && alt_idx >= ctx->alt_count) {
            break;
        }
        size_t next_alt = (alt_idx < ctx->alt_count && ctx->alt_positions[alt_idx] == pos) ? alt_idx + 1 : alt_idx;
        for (uint32_t r = 1;
             r < plan->radices[pos] && plan->choice_count < ctx->max_candidates && ctx->status == FOLD_OK; r++) {
            ctx->choice[pos] = (uint8_t)r;
            visit_tied(ctx, pos + 1, remaining - 1, has_alt || r >= plan->primary_radices[pos], next_alt);
        }
        ctx->choice[pos] = 0;
    }
}

static bool tied_uses_alt(const fold_pinyin_plan *plan, const size_t *alt_pos, size_t alt_count, const uint8_t *cand) {
    for (size_t i = 0; i < alt_count; i++) {
        size_t at = alt_pos[i];
        if (cand[at] >= plan->primary_radices[at]) {
            return true;
        }
    }
    return false;
}

static fold_status prepare_tied_alt_choices(fold_pinyin_plan *plan, size_t budget) {
    plan->product = 1;
    size_t n = plan->radices_len;
    for (size_t i = 0; i < n; i++) {
        plan->product = sat_mul_u64_u32(plan->product, plan->radices[i]);
    }
    plan->capped = plan->product > FOLD_MAX_PINYIN_VARIANTS;
    if (budget == 0 || n == 0) {
        return FOLD_OK;
    }
    size_t *alt_pos = fold_internal_alloc(plan->alloc, n * sizeof(size_t), alignof(size_t));
    if (alt_pos == NULL) {
        return FOLD_NO_MEMORY;
    }
    size_t alt_count = 0;
    for (size_t at = 0; at < n; at++) {
        if (plan->primary_radices[at] < plan->radices[at]) {
            alt_pos[alt_count++] = at;
        }
    }
    if (alt_count == 0) {
        fold_internal_free(plan->alloc, alt_pos, n * sizeof(size_t), alignof(size_t));
        return FOLD_OK;
    }
    uint8_t *choice = fold_internal_alloc(plan->alloc, n, 1);
    if (choice == NULL) {
        fold_internal_free(plan->alloc, alt_pos, n * sizeof(size_t), alignof(size_t));
        return FOLD_NO_MEMORY;
    }

    size_t max_candidates = budget * 2 + 16 < 128 ? budget * 2 + 16 : 128;
    plan->choice_stride = n;
    fold_status status = FOLD_OK;

    memset(choice, 0, n);
    for (size_t i = 0; i < alt_count; i++) {
        choice[alt_pos[i]] = (uint8_t)plan->primary_radices[alt_pos[i]];
    }
    if (tied_uses_alt(plan, alt_pos, alt_count, choice)) {
        if (!choice_table_push(plan->alloc, &plan->choices, &plan->choice_count, &plan->choice_cap, n, choice)) {
            status = FOLD_NO_MEMORY;
            goto cleanup;
        }
    }
    if (plan->choice_count < max_candidates) {
        for (size_t at = 0; at < n; at++) {
            choice[at] = (uint8_t)(plan->radices[at] > 1u ? 1u : 0u);
        }
        if (tied_uses_alt(plan, alt_pos, alt_count, choice) &&
            !row_in_table(plan->choices, plan->choice_count, n, choice)) {
            if (!choice_table_push(plan->alloc, &plan->choices, &plan->choice_count, &plan->choice_cap, n, choice)) {
                status = FOLD_NO_MEMORY;
                goto cleanup;
            }
        }
    }

    tied_dfs dfs = {
        .plan = plan,
        .alt_positions = alt_pos,
        .alt_count = alt_count,
        .max_candidates = max_candidates,
        .seed_count = plan->choice_count,
        .choice = choice,
        .status = FOLD_OK,
    };
    for (size_t weight = 1; weight <= n && plan->choice_count < max_candidates && dfs.status == FOLD_OK; weight++) {
        memset(choice, 0, n);
        visit_tied(&dfs, 0, weight, false, 0);
    }
    status = dfs.status;

cleanup:
    fold_internal_free(plan->alloc, choice, n, 1);
    fold_internal_free(plan->alloc, alt_pos, n * sizeof(size_t), alignof(size_t));
    return status;
}

fold_script fold_internal_style_group(fold_script family) {
    return family == FOLD_SCRIPT_KANA ? FOLD_SCRIPT_HAN : family;
}

void fold_internal_assign_style(uint8_t styles[FOLD_STYLE_ARRAY_LEN], fold_script group, int option, size_t *variant) {
    if (group == FOLD_SCRIPT_HAN && option >= FOLD_HAN_EXTRA_OPTION) {
        styles[group] = (uint8_t)(FOLD_HAN_WADE_GILES_STYLE + option - FOLD_HAN_EXTRA_OPTION);
        styles[FOLD_SCRIPT_KANA] = 0;
        return;
    }
    if (group == FOLD_SCRIPT_HAN && option >= 3) {
        *variant = (size_t)(option - 3);
    }
    int style = group == FOLD_SCRIPT_HAN ? (option < 3 ? option : 3) : option;
    styles[group] =
        (uint8_t)(group == FOLD_SCRIPT_HAN || group == FOLD_SCRIPT_LATIN_ALT || style < fold_internal_style_count(group)
                      ? style
                      : 0);
    if (group == FOLD_SCRIPT_HAN) {
        styles[FOLD_SCRIPT_KANA] = (uint8_t)(option < fold_internal_style_count(FOLD_SCRIPT_KANA) ? option : 0);
    }
}

typedef struct script_group {
    fold_script group;
    int count;
    int established_count;
    int distinct[FOLD_LATIN_OPTIONS > FOLD_HAN_OPTIONS ? FOLD_LATIN_OPTIONS : FOLD_HAN_OPTIONS];
    size_t distinct_len;
    size_t established_size;
} script_group;

typedef struct all_folds_ctx {
    const fold_tables *t;
    const fold_allocator *alloc;
    const uint32_t *cps;
    size_t len;
    const uint32_t *src_map;
    bool with_index;
    bool token_spaces;
    const fold_selection *selection;
    uint32_t mask;
    fold_pinyin_plan plan;
    size_t japanese_positions;
    size_t hangul_positions[FOLD_PRESENT_STYLES];
    size_t thai_positions;
    size_t brahmic_positions[FOLD_PRESENT_STYLES];
    uint32_t word_mask;
    size_t word_variant;
    script_group groups[FOLD_STYLE_ARRAY_LEN];
    size_t group_count;
    size_t additional_groups[FOLD_STYLE_ARRAY_LEN];
    size_t additional_count;
    bool hebrew_variant;
    bool han_solo[FOLD_MAX_SEGMENTS];
    fold_runs *runs; /* Points at shared_runs once several readings will share runs. */
    fold_runs shared_runs;
    fold_all_result folds;
    bool capped; /* A limit left out a reading, or may have. */
    fold_status status;
} all_folds_ctx;

static fold_status fold_reading(all_folds_ctx *ac, const uint8_t styles[FOLD_STYLE_ARRAY_LEN], fold_pinyin_plan *plan,
                                size_t variant, fold_result *out) {
    fold_pinyin_plan words = {0};
    pass_spec spec = {
        .words = &words,
        .word_mask = ac->word_mask,
        .word_variant = ac->word_variant,
        .t = ac->t,
        .alloc = ac->alloc,
        .styles = styles,
        .selection = ac->selection,
        .full_mask = ac->mask,
        .pinyin = plan,
        .variant = variant,
        .token_spaces = ac->token_spaces,
        .runs = ac->runs,
        .hebrew_variant = styles[FOLD_SCRIPT_HEBREW] == 2 ? &ac->hebrew_variant : NULL,
    };
    uint32_t seen = 0;
    return fold_pass(&spec, ac->cps, ac->len, ac->src_map, ac->with_index, &seen, out);
}

/* Read the text once to count the positions where a reading branches. */
static fold_status count_choices(all_folds_ctx *ac, const uint8_t styles[FOLD_STYLE_ARRAY_LEN],
                                 fold_pinyin_plan *plan) {
    fold_result probe = {0};
    plan->counting = true;
    fold_status st = fold_reading(ac, styles, plan, 0, &probe);
    plan->counting = false;
    fold_result_free(ac->alloc, &probe);
    return st;
}

bool fold_internal_group_selected(const fold_selection *selection, fold_script group, int option) {
    if (group == FOLD_SCRIPT_HAN) {
        if (option >= FOLD_HAN_EXTRA_OPTION) {
            return selection->han_extra[option - FOLD_HAN_EXTRA_OPTION] != 0;
        }
        return option < FOLD_HAN_PINYIN_STYLE
                   ? fold_internal_selected(selection, FOLD_SCRIPT_KANA, option)
                   : fold_internal_selected(selection, FOLD_SCRIPT_HAN, FOLD_HAN_PINYIN_STYLE);
    }
    if (group == FOLD_SCRIPT_LATIN_ALT && option >= FOLD_LATIN_SUBSETS) {
        return option < FOLD_LATIN_SUBSETS + selection->latin_extra;
    }
    return fold_internal_selected(selection, group, option);
}

/* The ordinal is stable across reallocations and identifies a spelling even when another group produced it first.
 * FOLD_MAX_SEGMENTS means the result could not hold it. */
static size_t add_unique_fold(all_folds_ctx *ac, fold_result *alt) {
    if (ac->folds.count >= FOLD_MAX_SEGMENTS) {
        fold_result_free(ac->alloc, alt);
        return FOLD_MAX_SEGMENTS;
    }
    for (size_t i = 0; i < ac->folds.count; i++) {
        const fold_result *existing = &ac->folds.items[i];
        if (existing->text_len == alt->text_len &&
            (alt->text_len == 0 || memcmp(existing->text, alt->text, alt->text_len) == 0)) {
            fold_result_free(ac->alloc, alt);
            return i;
        }
    }
    if (ac->folds.count == ac->folds.capacity) {
        size_t next_cap = ac->folds.capacity > 0 ? ac->folds.capacity * 2 : FIRST_FOLDS;
        if (next_cap > FOLD_MAX_SEGMENTS) {
            next_cap = FOLD_MAX_SEGMENTS;
        }
        fold_result *next = fold_internal_realloc(ac->alloc, ac->folds.items, ac->folds.capacity * sizeof(fold_result),
                                                  next_cap * sizeof(fold_result), alignof(fold_result));
        if (next == NULL) {
            fold_result_free(ac->alloc, alt);
            ac->status = FOLD_NO_MEMORY;
            return FOLD_MAX_SEGMENTS;
        }
        ac->folds.items = next;
        ac->folds.capacity = next_cap;
    }
    ac->folds.items[ac->folds.count++] = *alt;
    *alt = (fold_result){0};
    return ac->folds.count - 1;
}

static void collect_reading_groups(all_folds_ctx *ac, int han_count) {
    for (unsigned s = 0; s < FOLD_STYLE_ARRAY_LEN; s++) {
        if ((ac->mask & (UINT32_C(1) << s)) == 0u) {
            continue;
        }
        fold_script grp = fold_internal_style_group(fold_family_of((fold_script)s));
        int kana_cnt = fold_internal_style_count(FOLD_SCRIPT_KANA);
        int count =
            grp == FOLD_SCRIPT_HAN ? (han_count > kana_cnt ? han_count : kana_cnt) : fold_internal_style_count(grp);
        if (grp == FOLD_SCRIPT_LATIN_ALT) {
            count += ac->selection->latin_extra;
        }
        if (count < 2) {
            continue;
        }
        bool exists = false;
        for (size_t i = 0; i < ac->group_count; i++) {
            if (ac->groups[i].group == grp) {
                exists = true;
                break;
            }
        }
        if (exists) {
            continue;
        }
        int est =
            grp == FOLD_SCRIPT_HAN || grp == FOLD_SCRIPT_LATIN_ALT ? 3 : count - (grp == FOLD_SCRIPT_HANGUL ? 1 : 0);
        ac->groups[ac->group_count++] = (script_group){
            .group = grp,
            .count = count,
            .established_count = est,
        };
    }
}

static bool has_several_runs(const all_folds_ctx *ac) {
    fold_script first = FOLD_SCRIPT_NONE;
    bool between = false;
    for (size_t i = 0; i < ac->len; i++) {
        fold_script script = fold_family_of(fold_script_of(fold_internal_entry_for(ac->t, ac->cps[i])));
        if (ac->cps[i] < 0x80u || script == FOLD_SCRIPT_NONE) {
            between = first != FOLD_SCRIPT_NONE;
        } else if (script != FOLD_SCRIPT_INHERITED) {
            if (between || (first != FOLD_SCRIPT_NONE && script != first)) {
                return true;
            }
            first = script;
        }
    }
    return false;
}

/* Let the coming readings share runs. Worth its bookkeeping only when one run can change while another stays. */
static void share_runs(all_folds_ctx *ac) {
    if (ac->runs == NULL && has_several_runs(ac)) {
        ac->runs = &ac->shared_runs;
    }
}

static bool is_han_only(const all_folds_ctx *ac) {
    if (ac->mask != fold_mask_of(FOLD_SCRIPT_HAN)) {
        return false;
    }
    for (size_t i = 0; i < ac->len; ++i) {
        uint32_t cp = ac->cps[i];
        if (fold_script_of(fold_internal_entry_for(ac->t, cp)) != FOLD_SCRIPT_HAN ||
            fold_internal_rule_has(ac->t, FOLD_SET_JA_EVIDENCE_MARKS, cp)) {
            return false;
        }
    }
    return true;
}

static void run_solo_readings(all_folds_ctx *ac, bool han_only) {
    /* Both Japanese styles divide the text alike. An empty plan picks the first reading of each word and
     * counts binary choices as it goes, even when the resulting reading is a duplicate. */
    fold_pinyin_plan japanese = {.kind = FOLD_PLAN_JAPANESE};
    fold_pinyin_plan words = {.counting = true};
    for (size_t gi = 0; gi < ac->group_count && ac->status == FOLD_OK; gi++) {
        script_group *g = &ac->groups[gi];
        bool seen[FOLD_MAX_SEGMENTS] = {true};
        ac->hebrew_variant = true; /* A variant selected alone always runs. */
        g->distinct[g->distinct_len++] = 0;
        /* Additional Han spellings follow the pinyin variants, whose number depends on the text. */
        int extra =
            g->group == FOLD_SCRIPT_HAN && (ac->mask & fold_mask_of(FOLD_SCRIPT_HAN)) != 0u ? FOLD_HAN_EXTRA_COUNT : 0;
        for (int at = 1; at < g->count + extra && ac->status == FOLD_OK; at++) {
            int k = at < g->count ? at : FOLD_HAN_EXTRA_OPTION + at - g->count;
            if (g->group == FOLD_SCRIPT_HEBREW && k == 4 && !ac->hebrew_variant) {
                continue;
            }
            /* The two Japanese styles follow the tied Chinese readings on Han-only input. */
            if ((han_only && k < FOLD_HAN_PINYIN_STYLE) || !fold_internal_group_selected(ac->selection, g->group, k)) {
                continue;
            }
            uint8_t alone[FOLD_STYLE_ARRAY_LEN] = {0};
            size_t variant = 0;
            fold_internal_assign_style(alone, g->group, k, &variant);
            fold_result alt = {0};
            fold_pinyin_plan *pass_plan = is_japanese_pass(alone) ? &japanese : &ac->plan;
            if (has_word_choices(g->group, k)) {
                pass_plan = &words;
            }
            fold_status st = fold_reading(ac, alone, pass_plan, variant, &alt);
            if (st != FOLD_OK) {
                ac->status = st;
                break;
            }
            if (pass_plan == &japanese) {
                ac->japanese_positions = japanese.cursor;
            } else if (pass_plan == &words) {
                if (g->group == FOLD_SCRIPT_HANGUL) {
                    ac->hangul_positions[k] = words.cursor;
                } else if (g->group == FOLD_SCRIPT_BRAHMIC) {
                    ac->brahmic_positions[k] = words.cursor;
                } else {
                    ac->thai_positions = words.cursor;
                }
            }
            size_t id = add_unique_fold(ac, &alt);
            if (id == FOLD_MAX_SEGMENTS || seen[id]) {
                continue;
            }
            seen[id] = true;
            if (g->distinct_len < sizeof g->distinct / sizeof g->distinct[0]) {
                g->distinct[g->distinct_len++] = k;
            }
        }
        ac->capped = ac->capped || words.capped;
        if (g->group == FOLD_SCRIPT_HAN) {
            memcpy(ac->han_solo, seen, sizeof seen);
        }
    }
    if (ac->group_count >= 2) {
        for (size_t g = 0; g < ac->group_count; g++) {
            size_t est_sz = 0;
            for (size_t i = 0; i < ac->groups[g].distinct_len; i++) {
                if (ac->groups[g].distinct[i] < ac->groups[g].established_count) {
                    est_sz++;
                }
            }
            ac->groups[g].established_size = est_sz;
            if (est_sz < ac->groups[g].distinct_len) {
                ac->additional_groups[ac->additional_count++] = g;
            }
        }
    }
}

static void run_combo(all_folds_ctx *ac, const uint8_t styles[FOLD_STYLE_ARRAY_LEN], size_t variant,
                      fold_pinyin_plan *han_plan, size_t fixed_han_variant) {
    if (ac->status != FOLD_OK || ac->folds.count >= FOLD_MAX_SEGMENTS) {
        return;
    }
    fold_result alt = {0};
    fold_pinyin_plan *pass_plan = han_plan != NULL ? han_plan : (is_japanese_pass(styles) ? NULL : &ac->plan);
    fold_status st = fold_reading(ac, styles, pass_plan, han_plan != NULL ? fixed_han_variant : variant, &alt);
    if (st != FOLD_OK) {
        ac->status = st;
        return;
    }
    (void)add_unique_fold(ac, &alt);
}

/* Every combination of the readings of two or more scripts, counting up with the first script fastest. The order does
 * not depend on the chosen conventions, so a narrower choice never pushes out a reading that it includes. */
static void enumerate_combos(all_folds_ctx *ac, const int fixed_styles[FOLD_STYLE_ARRAY_LEN],
                             fold_pinyin_plan *han_plan, size_t fixed_han_variant) {
    size_t at[FOLD_STYLE_ARRAY_LEN] = {0};
    while (ac->status == FOLD_OK && ac->folds.count < FOLD_MAX_SEGMENTS) {
        uint8_t styles[FOLD_STYLE_ARRAY_LEN] = {0};
        size_t variant = 0;
        int varied = 0;
        for (size_t g = 0; g < ac->group_count; g++) {
            const script_group *group = &ac->groups[g];
            int fixed = fixed_styles[group->group];
            int style = fixed >= 0 ? fixed : group->distinct[at[g]];
            fold_internal_assign_style(styles, group->group, style, &variant);
            varied += style != 0 ? 1 : 0;
        }
        if (varied >= 2) {
            run_combo(ac, styles, variant, han_plan, fixed_han_variant);
        }
        size_t g = 0;
        while (g < ac->group_count &&
               (fixed_styles[ac->groups[g].group] >= 0 || ++at[g] >= ac->groups[g].established_size)) {
            at[g++] = 0;
        }
        if (g == ac->group_count) {
            return;
        }
    }
}

static void enumerate_additional(all_folds_ctx *ac, size_t at, bool any, int fixed[FOLD_STYLE_ARRAY_LEN]) {
    if (ac->status != FOLD_OK || ac->folds.count >= FOLD_MAX_SEGMENTS) {
        return;
    }
    if (at == ac->additional_count) {
        if (any) {
            enumerate_combos(ac, fixed, NULL, 0);
        }
        return;
    }
    size_t g = ac->additional_groups[at];
    enumerate_additional(ac, at + 1, any, fixed);
    if (fixed[ac->groups[g].group] >= 0) {
        return;
    }
    for (size_t opt = ac->groups[g].established_size; opt < ac->groups[g].distinct_len && ac->status == FOLD_OK;
         opt++) {
        fixed[ac->groups[g].group] = ac->groups[g].distinct[opt];
        enumerate_additional(ac, at + 1, true, fixed);
    }
    fixed[ac->groups[g].group] = -1;
}

static void enumerate_other_additional(all_folds_ctx *ac, const size_t *others, size_t other_count, size_t at,
                                       int fixed[FOLD_STYLE_ARRAY_LEN], fold_pinyin_plan *alt_plan,
                                       size_t alt_variant) {
    if (ac->status != FOLD_OK || ac->folds.count >= FOLD_MAX_SEGMENTS) {
        return;
    }
    if (at == other_count) {
        enumerate_combos(ac, fixed, alt_plan, alt_variant);
        return;
    }
    size_t g = others[at];
    enumerate_other_additional(ac, others, other_count, at + 1, fixed, alt_plan, alt_variant);
    for (size_t opt = ac->groups[g].established_size;
         opt < ac->groups[g].distinct_len && ac->folds.count < FOLD_MAX_SEGMENTS && ac->status == FOLD_OK; opt++) {
        fixed[ac->groups[g].group] = ac->groups[g].distinct[opt];
        enumerate_other_additional(ac, others, other_count, at + 1, fixed, alt_plan, alt_variant);
    }
    fixed[ac->groups[g].group] = -1;
}

static bool radices_differ(const fold_pinyin_plan *p) {
    for (size_t i = 0; i < p->radices_len; i++) {
        if (p->radices[i] != p->primary_radices[i]) {
            return true;
        }
    }
    return false;
}

static size_t collect_tied_variants(all_folds_ctx *ac, fold_pinyin_plan *alt_plan, size_t remaining,
                                    size_t added_variants[FOLD_MAX_PINYIN_VARIANTS], bool *output_capped) {
    size_t added_count = 0;
    size_t v = 0;
    for (; v < alt_plan->choice_count && added_count < remaining && ac->folds.count < FOLD_MAX_SEGMENTS &&
           ac->status == FOLD_OK;
         v++) {
        uint8_t alone[FOLD_STYLE_ARRAY_LEN] = {0};
        size_t unused = 0;
        fold_internal_assign_style(alone, FOLD_SCRIPT_HAN, 3, &unused);
        fold_result alt = {0};
        fold_status st = fold_reading(ac, alone, alt_plan, v, &alt);
        if (st != FOLD_OK) {
            ac->status = st;
            break;
        }
        size_t id = add_unique_fold(ac, &alt);
        if (id != FOLD_MAX_SEGMENTS && !ac->han_solo[id]) {
            ac->han_solo[id] = true;
            added_variants[added_count++] = v;
        }
    }
    if (v < alt_plan->choice_count) {
        *output_capped = true;
    }
    return added_count;
}

static void run_tied_span_pass(all_folds_ctx *ac, size_t base_pinyin_count, fold_census_info *out_census) {
    size_t remaining = base_pinyin_count < FOLD_MAX_PINYIN_VARIANTS ? FOLD_MAX_PINYIN_VARIANTS - base_pinyin_count : 0;
    bool need_pass =
        ac->plan.has_tied_span && ((remaining > 0 && ac->folds.count < FOLD_MAX_SEGMENTS) || out_census != NULL);
    if (!need_pass) {
        ac->capped = ac->capped || ac->plan.has_tied_span;
        return;
    }
    fold_pinyin_plan alt_plan;
    plan_init(&alt_plan, FOLD_PLAN_CHINESE_TIED, ac->alloc);
    alt_plan.source_runs = ac->plan.source_runs;
    alt_plan.source_runs_len = ac->plan.source_runs_len;
    alt_plan.expand_tied = true;

    uint8_t chinese[FOLD_STYLE_ARRAY_LEN] = {0};
    chinese[FOLD_SCRIPT_HAN] = 3;
    fold_status st = count_choices(ac, chinese, &alt_plan);
    if (st == FOLD_OK && alt_plan.radices_len > UINT32_MAX) {
        st = FOLD_CAPACITY;
    }
    if (st != FOLD_OK) {
        ac->status = st;
        plan_deinit(&alt_plan, false);
        return;
    }

    size_t emit_budget = ac->folds.count < FOLD_MAX_SEGMENTS ? remaining : 0;
    st = prepare_tied_alt_choices(&alt_plan, emit_budget);
    if (st != FOLD_OK) {
        ac->status = st;
        plan_deinit(&alt_plan, false);
        return;
    }

    if (alt_plan.choice_count > 1) {
        share_runs(ac);
    }
    bool output_capped = radices_differ(&alt_plan) && emit_budget == 0;
    size_t added_variants[FOLD_MAX_PINYIN_VARIANTS];
    size_t added_count =
        emit_budget > 0 ? collect_tied_variants(ac, &alt_plan, remaining, added_variants, &output_capped) : 0;

    if (ac->status == FOLD_OK && ac->group_count >= 2 && added_count > 0 && ac->folds.count < FOLD_MAX_SEGMENTS) {
        size_t others[FOLD_STYLE_ARRAY_LEN];
        size_t other_count = 0;
        for (size_t i = 0; i < ac->additional_count; i++) {
            size_t g = ac->additional_groups[i];
            if (ac->groups[g].group != FOLD_SCRIPT_HAN) {
                others[other_count++] = g;
            }
        }
        int fixed[FOLD_STYLE_ARRAY_LEN];
        for (size_t i = 0; i < FOLD_STYLE_ARRAY_LEN; i++) {
            fixed[i] = -1;
        }
        for (size_t i = 0; i < added_count && ac->folds.count < FOLD_MAX_SEGMENTS && ac->status == FOLD_OK; i++) {
            fixed[FOLD_SCRIPT_HAN] = 3;
            enumerate_other_additional(ac, others, other_count, 0, fixed, &alt_plan, added_variants[i]);
        }
    }

    ac->capped = ac->capped || alt_plan.capped || output_capped;
    if (out_census != NULL && ac->status == FOLD_OK) {
        out_census->positions = (uint32_t)alt_plan.radices_len;
        out_census->product = ac->plan.product > alt_plan.product ? ac->plan.product : alt_plan.product;
        out_census->variants = (uint32_t)(base_pinyin_count + added_count);
        out_census->capped = ac->plan.capped || alt_plan.capped || output_capped;
    }
    plan_deinit(&alt_plan, false);
}

/* Each bit selects an alternate at one position. Other scripts retain their own independent choices. */
static void run_word_alternates(all_folds_ctx *ac, uint8_t hangul, bool thai, uint8_t brahmic) {
    size_t positions = ac->hangul_positions[hangul] + (thai ? ac->thai_positions : 0);
    uint8_t styles[FOLD_STYLE_ARRAY_LEN] = {0};
    int fixed[FOLD_STYLE_ARRAY_LEN];
    for (size_t i = 0; i < FOLD_STYLE_ARRAY_LEN; ++i) {
        fixed[i] = -1;
    }
    if (hangul != 0) {
        fixed[FOLD_SCRIPT_HANGUL] = hangul;
        styles[FOLD_SCRIPT_HANGUL] = hangul;
        ac->word_mask |= fold_mask_of(FOLD_SCRIPT_HANGUL);
    }
    if (thai) {
        fixed[FOLD_SCRIPT_THAI] = 2;
        styles[FOLD_SCRIPT_THAI] = 2;
        ac->word_mask |= fold_mask_of(FOLD_SCRIPT_THAI);
    }
    if (brahmic) {
        fixed[FOLD_SCRIPT_BRAHMIC] = brahmic;
        styles[FOLD_SCRIPT_BRAHMIC] = brahmic;
        ac->word_mask |= fold_mask_of(FOLD_SCRIPT_BRAHMIC);
        positions += ac->brahmic_positions[brahmic];
    }
    if (positions > 1) {
        share_runs(ac);
    }
    size_t limit = 1u << positions;
    /* The second way to divide Chinese text is not combined with these. */
    ac->capped = ac->capped || limit > FOLD_MAX_SEGMENTS || ac->plan.has_tied_span;
    for (size_t v = 1;
         v < limit && v < FOLD_MAX_SEGMENTS && ac->folds.count < FOLD_MAX_SEGMENTS && ac->status == FOLD_OK; ++v) {
        ac->word_variant = v;
        if ((hangul != 0) + thai + (brahmic != 0) == 1) {
            fold_result alt = {0};
            ac->status = fold_reading(ac, styles, NULL, 0, &alt);
            if (ac->status != FOLD_OK) {
                break;
            }
            (void)add_unique_fold(ac, &alt);
        }
        if (ac->group_count > 1) {
            enumerate_additional(ac, 0, true, fixed);
        }
    }
    ac->word_variant = 0;
    ac->word_mask = 0;
}

/* In Han alone, finish every Chinese reading, including tied segmentations, before trying Japanese. */
static void run_han_japanese(all_folds_ctx *ac) {
    fold_pinyin_plan plan = {.kind = FOLD_PLAN_JAPANESE};
    for (int k = 1; k < FOLD_HAN_PINYIN_STYLE && ac->status == FOLD_OK; ++k) {
        if (fold_internal_group_selected(ac->selection, FOLD_SCRIPT_HAN, k)) {
            uint8_t styles[FOLD_STYLE_ARRAY_LEN] = {0};
            size_t variant = 0;
            fold_internal_assign_style(styles, FOLD_SCRIPT_HAN, k, &variant);
            fold_result alt = {0};
            ac->status = fold_reading(ac, styles, &plan, variant, &alt);
            if (ac->status == FOLD_OK) {
                ac->japanese_positions = plan.cursor;
                (void)add_unique_fold(ac, &alt);
            }
        }
    }
}

static void run_word_styles(all_folds_ctx *ac, uint8_t brahmic) {
    for (uint8_t style = 0; style <= 3 && ac->status == FOLD_OK; ++style) {
        if (style != 0 && ac->hangul_positions[style] == 0) {
            continue;
        }
        if (style != 0 || brahmic) {
            run_word_alternates(ac, style, false, brahmic);
        }
        if (ac->thai_positions > 0 && ac->status == FOLD_OK) {
            run_word_alternates(ac, style, true, brahmic);
        }
    }
}

static void run_japanese_alternates(all_folds_ctx *ac, bool han_only) {
    if (han_only) {
        run_han_japanese(ac);
    }
    size_t positions = ac->japanese_positions;
    if (positions == 0 || ac->status != FOLD_OK || ac->folds.count >= FOLD_MAX_SEGMENTS) {
        return;
    }
    fold_pinyin_plan ja_plan;
    plan_init(&ja_plan, FOLD_PLAN_JAPANESE, ac->alloc);
    if (!grow_u32_array(ac->alloc, &ja_plan.radices, &ja_plan.radices_cap, positions)) {
        ac->status = FOLD_NO_MEMORY;
        return;
    }
    uint64_t prod = 1;
    for (size_t i = 0; i < positions; i++) {
        ja_plan.radices[i] = 2u;
        prod = sat_mul_u64_u32(prod, ja_plan.radices[i]);
    }
    size_t limit = prod < FOLD_MAX_JA_VARIANTS ? (size_t)prod : (size_t)FOLD_MAX_JA_VARIANTS;
    /* The alternates are not combined with the readings of the other scripts. */
    ac->capped = ac->capped || prod > limit || ac->group_count > 1;
    ja_plan.choice_stride = positions;
    fold_status st = build_ordered_choices(ac->alloc, ja_plan.radices, positions, limit, false, &ja_plan.choices,
                                           &ja_plan.choice_count, &ja_plan.choice_cap);
    if (st != FOLD_OK) {
        ac->status = st;
        plan_deinit(&ja_plan, false);
        return;
    }

    if (ja_plan.choice_count > 2) {
        share_runs(ac);
    }
    for (size_t v = 1; v < ja_plan.choice_count && ac->folds.count < FOLD_MAX_SEGMENTS && ac->status == FOLD_OK; v++) {
        for (uint8_t jst = 1; jst <= 2 && ac->folds.count < FOLD_MAX_SEGMENTS && ac->status == FOLD_OK; jst++) {
            if (!fold_internal_group_selected(ac->selection, FOLD_SCRIPT_HAN, jst)) {
                continue;
            }
            uint8_t styles[FOLD_STYLE_ARRAY_LEN] = {0};
            styles[FOLD_SCRIPT_HAN] = jst;
            styles[FOLD_SCRIPT_KANA] = jst;
            fold_result alt = {0};
            st = fold_reading(ac, styles, &ja_plan, v, &alt);
            if (st != FOLD_OK) {
                ac->status = st;
                break;
            }
            (void)add_unique_fold(ac, &alt);
        }
    }
    plan_deinit(&ja_plan, false);
}

static size_t count_utf8_scalars(const char *s, size_t len) {
    size_t count = 0;
    size_t pos = 0;
    while (pos < len) {
        uint32_t cp = 0;
        pos += fold_internal_decode_utf8(s, len, pos, &cp);
        count++;
    }
    return count;
}

static fold_status build_han_plan(all_folds_ctx *ac) {
    if ((ac->mask & fold_mask_of(FOLD_SCRIPT_HAN)) == 0u ||
        !fold_internal_group_selected(ac->selection, FOLD_SCRIPT_HAN, FOLD_HAN_PINYIN_STYLE)) {
        return FOLD_OK;
    }
    if (ac->len > SIZE_MAX / sizeof(uint32_t) - 1) {
        return FOLD_OVERFLOW;
    }
    uint32_t *runs = fold_internal_alloc(ac->alloc, (ac->len + 1) * sizeof(uint32_t), alignof(uint32_t));
    if (runs == NULL) {
        return FOLD_NO_MEMORY;
    }
    uint32_t run = 0;
    for (size_t i = 0; i < ac->len; i++) {
        runs[i] = run;
        if (ac->cps[i] == '/' || fold_internal_is_unicode_space(ac->cps[i])) {
            run++;
        }
    }
    runs[ac->len] = run;
    ac->plan.source_runs = runs;
    ac->plan.source_runs_len = ac->len + 1;

    uint8_t chinese[FOLD_STYLE_ARRAY_LEN] = {0};
    chinese[FOLD_SCRIPT_HAN] = 3;
    fold_status st = count_choices(ac, chinese, &ac->plan);
    if (st != FOLD_OK) {
        return st;
    }
    return prepare_choices(&ac->plan);
}

bool fold_internal_is_han_or_kana(const fold_tables *t, uint32_t cp) {
    fold_script family = fold_family_of(fold_script_of(fold_internal_entry_for(t, cp)));
    return family == FOLD_SCRIPT_HAN || family == FOLD_SCRIPT_KANA;
}

size_t fold_internal_part_end(const fold_tables *t, const uint32_t *cps, size_t len, size_t begin) {
    fold_script family = fold_family_of(fold_script_of(fold_internal_entry_for(t, cps[begin])));
    bool japanese = family == FOLD_SCRIPT_HAN || family == FOLD_SCRIPT_KANA;
    size_t end = begin + 1;
    if (cps[begin] >= 0x80u && is_token_spaced_family(family)) {
        /* The space before a Thai repetition sign is part of the run. */
        while (end < len && continues_run(fold_internal_entry_for(t, cps[end]), cps, len, end, family, japanese) &&
               (cps[end] == ' ' || !fold_internal_is_break(t, cps[end]))) {
            end++;
        }
        return end;
    }
    for (; end < len; end++) {
        uint32_t cp = cps[end];
        uint32_t entry = cp >= 0x80u ? fold_internal_entry_for(t, cp) : 0;
        if (cp < 0x80u ? fold_internal_is_break(t, cp)
                       : is_token_spaced_family(fold_family_of(fold_script_of(entry))) ||
                             fold_internal_is_break_entry(t, cp, entry)) {
            break;
        }
    }
    return end;
}

/* Wylie and plain Tibetan differ only at apostrophes. Check the loaded spelling of every stack. */
static bool shares_wylie(const fold_part *part, const fold_graph *g, unsigned style) {
    if ((style != 1 && style != 2) || part->mask != fold_mask_of(FOLD_SCRIPT_TIBETAN) ||
        !fold_internal_selected(part->selection, FOLD_SCRIPT_TIBETAN, style == 1 ? 2 : 1)) {
        return false;
    }
    for (size_t i = part->begin; i < part->end; ++i) {
        uint32_t cp = g->cps[i];
        if (cp < 0x0F00u || cp > 0x0FFFu || fold_has_decomp(fold_internal_entry_for(g->tables, cp))) {
            return false;
        }
        fold_tibetan_char c;
        fold_internal_tibetan_char(g->tables, cp - 0x0F00u, &c);
        fold_str_view letter = fold_pool_view(g->tables, c.roman);
        if (letter.len == 1 && letter.data[0] == '\'') {
            return false;
        }
    }
    return true;
}

/* A single Hebrew part has one pending edge. A common reading without a second spelling credits the variant too. */
static void credit_hebrew_variant(const fold_part *part, const uint8_t styles[FOLD_STYLE_ARRAY_LEN], fold_graph *g,
                                  fold_out *out) {
    if (styles[FOLD_SCRIPT_HEBREW] == 2 &&
        (part->mask & ~fold_mask_of(FOLD_SCRIPT_INHERITED)) == fold_mask_of(FOLD_SCRIPT_HEBREW) &&
        fold_internal_selected(part->selection, FOLD_SCRIPT_HEBREW, 4)) {
        unsigned shift = FOLD_SCRIPT_HEBREW % 8u * FOLD_MAX_STYLES;
        g->styles.bits[FOLD_SCRIPT_HEBREW / 8u] |= UINT64_C(1) << (shift + 4u);
        fold_internal_conventions_join(&out->conventions, &part->selection->styles[FOLD_SCRIPT_HEBREW][4]);
    }
}

void fold_internal_read_part(const fold_part *part, const uint8_t styles[FOLD_STYLE_ARRAY_LEN], uint32_t *mask,
                             fold_graph *g, fold_out *out) {
    bool shared = shares_wylie(part, g, styles[FOLD_SCRIPT_TIBETAN]);
    out->hebrew_variant = false;
    if (shared) {
        if (styles[FOLD_SCRIPT_TIBETAN] == 2) {
            return;
        }
        unsigned shift = FOLD_SCRIPT_TIBETAN % 8u * FOLD_MAX_STYLES;
        g->styles.bits[FOLD_SCRIPT_TIBETAN / 8u] |= UINT64_C(1) << (shift + 2u);
    }
    pass_spec spec = {
        .shared_wylie = shared,
        .t = g->tables,
        .alloc = g->alloc,
        .styles = styles,
        .selection = part->selection,
        .full_mask = part->full_mask,
        .token_spaces = true,
        .graph = g,
    };
    fold_pinyin_plan choices = {0};
    if (has_word_choices(FOLD_SCRIPT_BRAHMIC, styles[FOLD_SCRIPT_BRAHMIC])) {
        spec.word_mask = fold_mask_of(FOLD_SCRIPT_BRAHMIC);
        spec.words = &choices;
    }
    for (size_t v = 0; v < (1u << choices.cursor); ++v) {
        choices.cursor = 0;
        spec.word_variant = v;
        out->len = 0;
        out->idx_len = 0;
        out->conventions = (fold_convention_set){0};
        g->at = part->from;
        g->at_source = part->begin;
        g->part_end = part->to;
        g->pending = (fold_out_mark){0};
        if (part->selection == NULL || !read_prepared(&spec, g->cps, part->begin, part->end, out)) {
            (void)run_pass(&spec, g->cps, part->begin, part->end, -1, mask, out);
        }
        if (g->status != FOLD_OK || out->status != FOLD_OK) {
            return;
        }
        if (g->at != part->to && !out->hebrew_variant) {
            credit_hebrew_variant(part, styles, g, out);
        }
        if (g->at != part->to &&
            !fold_internal_graph_words(g, out, g->pending, g->at, part->to, g->at_source, part->end, g->kind, false)) {
            fold_internal_graph_silence(g, g->at, part->to, g->at_source, part->end);
        }
    }
    g->complete = g->complete && !choices.capped;
}

fold_status fold_internal_all_folds_utf32(const fold_tables *t, const fold_allocator *alloc, const uint32_t *cps,
                                          size_t len, const uint32_t *src_map, bool with_index, bool token_spaces,
                                          fold_selection *selection, fold_all_result *out,
                                          fold_census_info *out_census) {
    fold_readings readings;
    fold_internal_begin_readings(selection, &readings, len);
    all_folds_ctx ac = {
        .t = t,
        .alloc = alloc,
        .cps = cps,
        .len = len,
        .src_map = src_map,
        .with_index = with_index,
        .token_spaces = token_spaces,
        .selection = selection,
        .status = FOLD_OK,
    };
    plan_init(&ac.plan, FOLD_PLAN_CHINESE, alloc);
    fold_internal_runs_init(&ac.shared_runs, alloc, len);
    fold_result primary = {0};
    pass_spec spec = {.t = t, .alloc = alloc, .styles = k_primary_styles, .token_spaces = token_spaces};
    ac.status = fold_pass(&spec, cps, len, src_map, with_index, &ac.mask, &primary);
    if (ac.status != FOLD_OK) {
        goto cleanup;
    }
    fold_internal_prepare_alphabets(t, cps, len, ac.mask, selection);
    if ((ac.mask & fold_mask_of(FOLD_SCRIPT_HAN)) != 0u) {
        fold_internal_prepare_han(t, cps, len, selection);
    }
    (void)add_unique_fold(&ac, &primary);
    if (ac.status != FOLD_OK) {
        goto cleanup;
    }
    ac.status = build_han_plan(&ac);
    if (ac.status == FOLD_OK && ac.plan.radices_len > UINT32_MAX) {
        ac.status = FOLD_CAPACITY;
    }
    if (ac.status != FOLD_OK) {
        goto cleanup;
    }
    size_t base_pinyin = ac.plan.choice_count > 0 ? ac.plan.choice_count : 1;
    collect_reading_groups(&ac, (int)(3 + base_pinyin));
    if (ac.group_count >= 2 || base_pinyin > 1) {
        share_runs(&ac);
    }
    bool han_only = is_han_only(&ac);
    run_solo_readings(&ac, han_only);
    if (ac.status == FOLD_OK && ac.group_count >= 2) {
        int fixed[FOLD_STYLE_ARRAY_LEN];
        for (size_t i = 0; i < FOLD_STYLE_ARRAY_LEN; i++) {
            fixed[i] = -1;
        }
        enumerate_combos(&ac, fixed, NULL, 0);
        if (ac.additional_count > 0) {
            enumerate_additional(&ac, 0, false, fixed);
        }
    }
    fold_census_info census = {
        .positions = (uint32_t)ac.plan.radices_len,
        .product = ac.plan.product,
        .variants = (uint32_t)base_pinyin,
        .capped = ac.plan.capped,
        .alternate_scalars = 0,
    };
    if (ac.status == FOLD_OK) {
        run_tied_span_pass(&ac, base_pinyin, out_census != NULL ? &census : NULL);
    }
    if (ac.status == FOLD_OK) {
        run_japanese_alternates(&ac, han_only);
    }
    run_word_styles(&ac, 0);
    for (uint8_t style = 3; style <= 4; ++style) {
        if (ac.brahmic_positions[style] > 0) {
            run_word_styles(&ac, style);
        }
    }
    if (ac.status != FOLD_OK) {
        goto cleanup;
    }
    if (out_census != NULL) {
        for (size_t i = 1; i < ac.folds.count; i++) {
            census.alternate_scalars += count_utf8_scalars(ac.folds.items[i].text, ac.folds.items[i].text_len);
        }
        *out_census = census;
    }
    if (out != NULL) {
        *out = ac.folds;
        out->complete = !ac.capped && !ac.plan.capped && ac.folds.count < FOLD_MAX_SEGMENTS;
        ac.folds = (fold_all_result){0};
    }
cleanup:
    fold_internal_end_readings(selection, alloc);
    fold_internal_runs_deinit(&ac.shared_runs);
    plan_deinit(&ac.plan, true);
    fold_all_free(alloc, &ac.folds);
    return ac.status;
}

static fold_status decoded_primary(const fold_tables *t, const fold_allocator *alloc, const char *src, size_t src_len,
                                   bool with_index, fold_result *out) {
    fold_decoded in;
    fold_status st = fold_internal_decode(t, alloc, src, src_len, with_index, &in);
    if (st != FOLD_OK) {
        return st;
    }
    pass_spec spec = {.t = t, .alloc = alloc, .styles = k_primary_styles};
    uint32_t mask = 0;
    st = fold_pass(&spec, in.cps, in.len, in.map, with_index, &mask, out);
    fold_internal_decoded_free(alloc, &in);
    return st;
}

static fold_status fold_single(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                               bool with_index, fold_result *out) {
    if (out == NULL || (src == NULL && src_len > 0)) {
        return FOLD_INVALID_ARGUMENT;
    }
    fold_allocator resolved_alloc = {0};
    fold_status st = fold_internal_resolve_alloc(alloc, &resolved_alloc);
    if (st != FOLD_OK) {
        return st;
    }
    const fold_tables *t = NULL;
    st = fold_internal_resolve_tables(tables, &t);
    if (st != FOLD_OK) {
        return st;
    }
    if (fold_internal_fold_ascii(&resolved_alloc, src, src_len, with_index, out, &st)) {
        return st;
    }
    return decoded_primary(t, &resolved_alloc, src, src_len, with_index, out);
}

fold_status fold_primary(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                         fold_result *out) {
    return fold_single(tables, alloc, src, src_len, true, out);
}

fold_status fold_text(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                      fold_result *out) {
    return fold_single(tables, alloc, src, src_len, false, out);
}

static bool primary_only(const fold_options *options) {
    return options != NULL && options->conventions != NULL && fold_conventions_is_empty(options->conventions);
}

fold_status fold_segments(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                          const fold_options *options, bool *complete, fold_result *out) {
    if (out == NULL || (src == NULL && src_len > 0) || !fold_internal_valid_options(options)) {
        return FOLD_INVALID_ARGUMENT;
    }
    fold_allocator resolved_alloc = {0};
    fold_status st = fold_internal_resolve_alloc(alloc, &resolved_alloc);
    if (st != FOLD_OK) {
        return st;
    }
    const fold_tables *t = NULL;
    st = fold_internal_resolve_tables(tables, &t);
    if (st != FOLD_OK) {
        return st;
    }
    bool ascii = fold_internal_fold_ascii(&resolved_alloc, src, src_len, false, out, &st);
    if (ascii || primary_only(options)) {
        st = ascii ? st : decoded_primary(t, &resolved_alloc, src, src_len, false, out);
        if (st == FOLD_OK && complete != NULL) {
            *complete = true;
        }
        return st;
    }
    fold_decoded in;
    st = fold_internal_decode(t, &resolved_alloc, src, src_len, false, &in);
    if (st != FOLD_OK) {
        return st;
    }
    fold_selection selection;
    fold_internal_select(t, options, &selection);
    fold_all_result all = {0};
    st = fold_internal_all_folds_utf32(t, &resolved_alloc, in.cps, in.len, NULL, false, false, &selection, &all, NULL);
    fold_internal_decoded_free(&resolved_alloc, &in);
    if (st != FOLD_OK) {
        return st;
    }
    bool whole = all.complete;
    if (all.count == 1) {
        *out = all.items[0];
        all.items[0] = (fold_result){0};
        fold_all_free(&resolved_alloc, &all);
        if (complete != NULL) {
            *complete = whole;
        }
        return FOLD_OK;
    }
    size_t total = all.count > 0 ? all.count - 1 : 0;
    for (size_t i = 0; i < all.count; i++) {
        if (all.items[i].text_len > SIZE_MAX - 1 - total) {
            fold_all_free(&resolved_alloc, &all);
            return FOLD_OVERFLOW;
        }
        total += all.items[i].text_len;
    }
    char *joined = fold_internal_alloc(&resolved_alloc, total + 1, 1);
    if (joined == NULL) {
        fold_all_free(&resolved_alloc, &all);
        return FOLD_NO_MEMORY;
    }
    size_t pos = 0;
    for (size_t i = 0; i < all.count; i++) {
        if (i > 0) {
            joined[pos++] = FOLD_SEGMENT_SEPARATOR;
        }
        if (all.items[i].text_len > 0) {
            memcpy(joined + pos, all.items[i].text, all.items[i].text_len);
            pos += all.items[i].text_len;
        }
    }
    joined[pos] = '\0';
    fold_all_free(&resolved_alloc, &all);
    if (complete != NULL) {
        *complete = whole;
    }
    *out = (fold_result){
        .text = joined,
        .text_len = pos,
        .text_cap = total + 1,
    };
    return FOLD_OK;
}

fold_status fold_all(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                     const fold_options *options, fold_all_result *out) {
    if (out == NULL || (src == NULL && src_len > 0) || !fold_internal_valid_options(options)) {
        return FOLD_INVALID_ARGUMENT;
    }
    fold_allocator resolved_alloc = {0};
    fold_status st = fold_internal_resolve_alloc(alloc, &resolved_alloc);
    if (st != FOLD_OK) {
        return st;
    }
    const fold_tables *t = NULL;
    st = fold_internal_resolve_tables(tables, &t);
    if (st != FOLD_OK) {
        return st;
    }
    fold_result single = {0};
    bool ascii = fold_internal_fold_ascii(&resolved_alloc, src, src_len, true, &single, &st);
    if (ascii || primary_only(options)) {
        if (!ascii) {
            st = decoded_primary(t, &resolved_alloc, src, src_len, true, &single);
        }
        if (st != FOLD_OK) {
            return st;
        }
        size_t capacity = ascii ? 1u : FIRST_FOLDS;
        fold_result *items = fold_internal_alloc(&resolved_alloc, capacity * sizeof *items, alignof(fold_result));
        if (items == NULL) {
            fold_result_free(&resolved_alloc, &single);
            return FOLD_NO_MEMORY;
        }
        items[0] = single;
        *out = (fold_all_result){
            .items = items,
            .count = 1,
            .capacity = capacity,
            .complete = true,
        };
        return FOLD_OK;
    }
    fold_decoded in;
    st = fold_internal_decode(t, &resolved_alloc, src, src_len, true, &in);
    if (st != FOLD_OK) {
        return st;
    }
    fold_selection selection;
    fold_internal_select(t, options, &selection);
    st = fold_internal_all_folds_utf32(t, &resolved_alloc, in.cps, in.len, in.map, true, false, &selection, out, NULL);
    fold_internal_decoded_free(&resolved_alloc, &in);
    return st;
}

fold_status fold_census(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                        fold_census_info *out) {
    if (out == NULL || (src == NULL && src_len > 0)) {
        return FOLD_INVALID_ARGUMENT;
    }
    fold_allocator resolved_alloc = {0};
    fold_status st = fold_internal_resolve_alloc(alloc, &resolved_alloc);
    if (st != FOLD_OK) {
        return st;
    }
    const fold_tables *t = NULL;
    st = fold_internal_resolve_tables(tables, &t);
    if (st != FOLD_OK) {
        return st;
    }
    fold_decoded in;
    st = fold_internal_decode(t, &resolved_alloc, src, src_len, false, &in);
    if (st != FOLD_OK) {
        return st;
    }
    fold_selection selection;
    fold_internal_select(t, NULL, &selection);
    st = fold_internal_all_folds_utf32(t, &resolved_alloc, in.cps, in.len, NULL, false, false, &selection, NULL, out);
    fold_internal_decoded_free(&resolved_alloc, &in);
    return st;
}
