#include "fold_internal.h"

static bool is_unspaced_script_cp(const fold_tables *t, uint32_t cp) {
    return cp >= 0x80u && fold_internal_is_unspaced(t, cp);
}

static bool is_ascii_alnum(uint32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}

bool fold_internal_is_separator(uint32_t cp) {
    if (cp < 0x80u) {
        return !is_ascii_alnum(cp);
    }
    if (fold_internal_is_unicode_space(cp)) {
        return true;
    }
    if ((cp >= 0x0080u && cp <= 0x009Fu) || (cp >= 0x00A1u && cp <= 0x00BFu) || (cp >= 0x0F0Bu && cp <= 0x0F14u) ||
        (cp >= 0x2010u && cp <= 0x206Fu)) {
        return true;
    }
    if (cp >= 0x3000u && cp <= 0x303Fu && cp != 0x3005u && cp != 0x3006u && cp != 0x3007u &&
        !(cp >= 0x3031u && cp <= 0x3035u) && cp != 0x303Bu && cp != 0x303Cu) {
        return true;
    }
    if ((cp >= 0xFF01u && cp <= 0xFF0Fu) || (cp >= 0xFF1Au && cp <= 0xFF20u) || (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
        (cp >= 0xFF5Bu && cp <= 0xFF65u)) {
        return true;
    }
    return false;
}

/* Whether a character is read as separators alone. inside also allows an apostrophe, which may stand inside a word, and
 * the Tibetan tsheg, which divides syllables. */
static bool is_read_as_separator(const fold_tables *t, uint32_t cp, uint32_t entry, bool inside) {
    if (cp == 0x0F0Bu || cp == 0x0F0Cu) {
        return inside;
    }
    fold_str_view read = {0};
    switch (fold_kind_of(entry)) {
    case FOLD_KIND_KEEP:
        return fold_internal_is_separator(cp) && (inside || cp != '\'');
    case FOLD_KIND_CHAR:
        return fold_internal_is_separator(fold_payload_of(entry)) && (inside || fold_payload_of(entry) != '\'');
    case FOLD_KIND_POOL:
    case FOLD_KIND_EXPAND:
        read = fold_pool_slice(t, fold_payload_of(entry), fold_length_of(entry));
        break;
    case FOLD_KIND_DROP:
    case FOLD_KIND_SCRIPT:
        return false;
    }
    for (size_t pos = 0; pos < read.len;) {
        uint32_t part = 0;
        pos += fold_internal_decode_utf8(read.data, read.len, pos, &part);
        if (!fold_internal_is_separator(part) || (part == '\'' && !inside)) {
            return false;
        }
    }
    return read.len > 0;
}

/* Whether a character divides the words around it in every reading. */
bool fold_internal_is_break_entry(const fold_tables *t, uint32_t cp, uint32_t entry) {
    bool is_letter = fold_kind_of(entry) == FOLD_KIND_SCRIPT || fold_kind_of(entry) == FOLD_KIND_DROP;
    return !is_letter && is_read_as_separator(t, cp, entry, false);
}

bool fold_internal_is_break(const fold_tables *t, uint32_t cp) {
    if (is_ascii_alnum(cp)) {
        return false;
    }
    if (cp < 0x80u) {
        return cp != '\'' && !fold_internal_is_ascii_dropped((unsigned char)cp);
    }
    return fold_internal_is_break_entry(t, cp, fold_internal_entry_for(t, cp));
}

/* Whether a letter belongs to a script written without spaces, or stands for letters of one, as \u337b does. */
bool fold_internal_is_unspaced_letter(const fold_tables *t, uint32_t cp) {
    enum { FIRST_CJK = 0x2E80 }; /* No character before it stands for such letters. */
    if (cp < FIRST_CJK) {
        return is_unspaced_script_cp(t, cp);
    }
    uint32_t entry = fold_internal_entry_for(t, cp);
    fold_script script = fold_script_of(entry);
    if (script == FOLD_SCRIPT_HAN || script == FOLD_SCRIPT_KANA || script == FOLD_SCRIPT_HANGUL ||
        is_unspaced_script_cp(t, cp)) {
        return true;
    }
    bool unspaced = false;
    if (fold_kind_of(entry) != FOLD_KIND_EXPAND && fold_kind_of(entry) != FOLD_KIND_POOL) {
        return false;
    }
    fold_str_view letters = fold_pool_slice(t, fold_payload_of(entry), fold_length_of(entry));
    for (size_t pos = 0; pos < letters.len;) {
        uint32_t letter = 0;
        pos += fold_internal_decode_utf8(letters.data, letters.len, pos, &letter);
        if (is_unspaced_script_cp(t, letter)) {
            unspaced = true;
        } else if (!fold_internal_is_separator(letter)) {
            return false;
        }
    }
    return unspaced;
}

static bool is_unspaced_cluster_ext(const fold_tables *t, uint32_t prev_cp, uint32_t next_cp) {
    if (fold_internal_is_separator(next_cp)) {
        return false;
    }
    if (fold_internal_cluster_ext(t, next_cp) != FOLD_CEXT_NONE) {
        return true;
    }
    if (fold_internal_cluster_ext(t, prev_cp) == FOLD_CEXT_LINKER) {
        uint32_t prev_sid = fold_internal_brahmic_script_id(t, prev_cp);
        fold_brahmic_char next_ch;
        uint32_t next_sid = 0;
        if (prev_sid != 0u && fold_internal_brahmic_char_ex(t, next_cp, &next_ch, NULL, &next_sid) &&
            next_sid == prev_sid) {
            fold_brahmic_role r = (fold_brahmic_role)next_ch.role;
            if (r == FOLD_BRAHMIC_CONSONANT || r == FOLD_BRAHMIC_VOWEL || r == FOLD_BRAHMIC_MEDIAL) {
                return true;
            }
        }
    }
    return false;
}

static bool is_latin_word_letter(const fold_tables *t, uint32_t cp) {
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
        return true;
    }
    if (cp < 0x80u) {
        return false;
    }
    fold_script s = fold_script_of(fold_internal_entry_for(t, cp));
    return s == FOLD_SCRIPT_LATIN || s == FOLD_SCRIPT_LATIN_ALT || s == FOLD_SCRIPT_LATIN_VI ||
           s == FOLD_SCRIPT_LATIN_VI_ALT;
}

static void take_scalar(fold_text_scan *scan, size_t step) {
    scan->pos += step;
    scan->index++;
}

/* Take one character of a script written without spaces, with the marks that belong to it. */
static void scan_cluster(const fold_tables *t, fold_text_scan *scan, uint32_t cp) {
    while (scan->pos < scan->len) {
        uint32_t next = 0;
        size_t step = fold_internal_decode_utf8(scan->text, scan->len, scan->pos, &next);
        if (!is_unspaced_cluster_ext(t, cp, next)) {
            return;
        }
        cp = next;
        take_scalar(scan, step);
    }
}

/* Whether the apostrophe at the scan's place stands between two Latin letters. */
static bool is_elision(const fold_tables *t, const fold_text_scan *scan, uint32_t before) {
    uint32_t after = 0;
    if (scan->pos + 1 >= scan->len || !is_latin_word_letter(t, before)) {
        return false;
    }
    (void)fold_internal_decode_utf8(scan->text, scan->len, scan->pos + 1, &after);
    return is_latin_word_letter(t, after);
}

bool fold_internal_next_word(const fold_tables *t, fold_text_scan *scan, fold_text_word *word) {
    uint32_t cp = 0;
    size_t step = 0;
    for (;; take_scalar(scan, step)) {
        if (scan->pos >= scan->len) {
            return false;
        }
        cp = (unsigned char)scan->text[scan->pos];
        step = 1;
        if (cp >= 0x80u) {
            step = fold_internal_decode_utf8(scan->text, scan->len, scan->pos, &cp);
        }
        if (cp < 0x80u ? is_ascii_alnum(cp) : !fold_internal_is_separator(cp)) {
            break;
        }
    }
    *word = (fold_text_word){.begin = scan->pos, .index_begin = scan->index};
    take_scalar(scan, step);
    if (is_unspaced_script_cp(t, cp)) {
        scan_cluster(t, scan, cp);
    } else {
        while (scan->pos < scan->len) {
            uint32_t next = (unsigned char)scan->text[scan->pos];
            step = 1;
            if (!is_ascii_alnum(next)) {
                if (next < 0x80u) {
                    word->elided = next == '\'' && is_elision(t, scan, cp);
                    break;
                }
                step = fold_internal_decode_utf8(scan->text, scan->len, scan->pos, &next);
                if (fold_internal_is_separator(next) || is_unspaced_script_cp(t, next)) {
                    break;
                }
            }
            cp = next;
            take_scalar(scan, step);
        }
    }
    word->end = scan->pos;
    word->index_end = scan->index;
    return true;
}

typedef struct style_choice {
    fold_script group;
    uint8_t styles[FOLD_LATIN_OPTIONS];
    size_t count;
    size_t at;
} style_choice;

/* Take one script from a nonempty mask, starting at the lowest bit so the order of readings stays stable. */
static fold_script next_group(uint32_t *mask) {
#if defined(__GNUC__) || defined(__clang__)
    unsigned bit = (unsigned)__builtin_ctz(*mask);
#else
    unsigned bit = 0;
    while (((*mask >> bit) & 1u) == 0u) {
        bit++;
    }
#endif
    *mask &= *mask - 1u;
    return fold_internal_style_group(fold_family_of((fold_script)bit));
}

/* The scripts of a part that have more than one selected style. The first style of each is the primary fold. */
static size_t collect_choices(const fold_part *part, style_choice choices[FOLD_STYLE_ARRAY_LEN]) {
    size_t count = 0;
    uint32_t remaining = part->mask;
    while (remaining != 0u) {
        fold_script group = next_group(&remaining);
        size_t known = 0;
        while (known < count && choices[known].group != group) {
            known++;
        }
        if (known < count) {
            continue;
        }
        style_choice choice = {.group = group, .count = 1};
        int styles = group == FOLD_SCRIPT_HAN ? FOLD_HAN_PINYIN_STYLE + 1 : fold_internal_style_count(group);
        if (group == FOLD_SCRIPT_LATIN_ALT) {
            styles += part->selection->latin_extra;
        }
        for (int style = 1; style < styles; style++) {
            if (style == FOLD_HAN_PINYIN_STYLE && group == FOLD_SCRIPT_HAN &&
                (part->mask & fold_mask_of(FOLD_SCRIPT_HAN)) == 0u) {
                continue;
            }
            if (fold_internal_group_selected(part->selection, group, style)) {
                choice.styles[choice.count++] = (uint8_t)style;
            }
        }
        if (group == FOLD_SCRIPT_HAN && (part->mask & fold_mask_of(FOLD_SCRIPT_HAN)) != 0u) {
            for (int i = 0; i < FOLD_HAN_EXTRA_COUNT; i++) {
                if (part->selection->han_extra[i] != 0) {
                    choice.styles[choice.count++] = (uint8_t)(FOLD_HAN_EXTRA_OPTION + i);
                }
            }
        }
        if (choice.count > 1) {
            choices[count++] = choice;
        }
    }
    return count;
}

/* Which styles the words of a part allow when it is read this way: any style of a script that is not in it. */
static void set_styles(fold_graph *g, uint32_t mask, const uint8_t styles[FOLD_STYLE_ARRAY_LEN]) {
    memset(&g->styles, 0xFF, sizeof g->styles);
    uint32_t remaining = mask;
    while (remaining != 0u) {
        fold_script group = next_group(&remaining);
        if (group == FOLD_SCRIPT_HAN || fold_internal_style_count(group) > 1) {
            if (group == FOLD_SCRIPT_HAN && styles[group] > FOLD_HAN_PINYIN_STYLE) {
                fold_internal_limit_style(&g->styles, group, FOLD_HAN_WADE_GILES_STYLE);
                fold_internal_limit_style(&g->styles, FOLD_STYLE_HAN_SPELLING,
                                          styles[group] - FOLD_HAN_WADE_GILES_STYLE);
            } else if (group == FOLD_SCRIPT_LATIN_ALT && styles[group] >= FOLD_LATIN_SUBSETS) {
                /* The Latin letter classes have no readings of their own. Their three fields hold six
                 * convention choices on paths through a proper subset of the combined Latin spelling. */
                unsigned subset = styles[group] - (FOLD_LATIN_SUBSETS - 1u);
                fold_internal_limit_style(&g->styles, group, FOLD_LATIN_SUBSETS);
                fold_internal_limit_style(&g->styles, FOLD_SCRIPT_LATIN, subset & 3u);
                fold_internal_limit_style(&g->styles, FOLD_SCRIPT_LATIN_VI, (subset >> 2) & 3u);
                fold_internal_limit_style(&g->styles, FOLD_SCRIPT_LATIN_VI_ALT, (subset >> 4) & 3u);
            } else {
                fold_internal_limit_style(&g->styles, group, styles[group]);
            }
        }
    }
    /* Chinese leaves kana as the primary fold does, so a part without Han is not read again for it. */
    if (styles[FOLD_SCRIPT_HAN] == 0u && (mask & fold_mask_of(FOLD_SCRIPT_HAN)) == 0u) {
        g->styles.bits[FOLD_SCRIPT_HAN / 8u] |= UINT64_C(3)
                                                << (FOLD_SCRIPT_HAN % 8u * FOLD_MAX_STYLES + FOLD_HAN_PINYIN_STYLE);
    }
}

/* Read a part in every combination of the styles of its scripts other than the primary fold. */
static void read_alternates(const fold_part *part, fold_graph *g, fold_out *out) {
    if (part->mask == fold_mask_of(FOLD_SCRIPT_BRAHMIC) && fold_internal_brahmic_graph(part, g, out)) {
        return;
    }
    style_choice choices[FOLD_STYLE_ARRAY_LEN];
    size_t count = collect_choices(part, choices);
    bool shared_hebrew = false;
    size_t read = 0;
    for (size_t at = 0; at < count;) {
        /* Count up, the first script fastest. */
        if (++choices[at].at == choices[at].count) {
            choices[at++].at = 0;
            continue;
        }
        at = 0;
        if (read++ == FOLD_MAX_COMBINATIONS) {
            g->complete = false;
            return;
        }
        uint8_t styles[FOLD_STYLE_ARRAY_LEN] = {0};
        size_t unused = 0;
        for (size_t c = 0; c < count; c++) {
            fold_internal_assign_style(styles, choices[c].group, choices[c].styles[choices[c].at], &unused);
        }
        if (shared_hebrew && styles[FOLD_SCRIPT_HEBREW] == 4) {
            continue;
        }
        set_styles(g, part->mask, styles);
        uint32_t seen = 0;
        fold_internal_read_part(part, styles, &seen, g, out);
        if (styles[FOLD_SCRIPT_HEBREW] == 2 && !out->hebrew_variant &&
            (part->mask & ~fold_mask_of(FOLD_SCRIPT_INHERITED)) == fold_mask_of(FOLD_SCRIPT_HEBREW)) {
            shared_hebrew = true;
        }
        if (g->status != FOLD_OK || out->status != FOLD_OK) {
            return;
        }
    }
}

static bool has_unspaced(const fold_part *part, const fold_graph *g) {
    uint32_t i = part->begin;
    while (i < part->end && !is_unspaced_script_cp(g->tables, g->cps[i])) {
        i++;
    }
    return i < part->end;
}

static void read_surface(const fold_part *part, fold_graph *g, fold_out *out) {
    out->len = 0;
    out->idx_len = 0;
    out->conventions = (fold_convention_set){0};
    for (uint32_t i = part->begin; i < part->written_end; i++) {
        (void)fold_internal_out_put_cp(out, g->cps[i], i);
    }
    if (!fold_internal_graph_words(g, out, (fold_out_mark){0}, part->from, part->to, part->begin, part->written_end,
                                   g->kind, false)) {
        fold_internal_graph_silence(g, part->from, part->to, part->begin, part->written_end);
    }
}

typedef struct part_list {
    fold_part first[8];
    fold_part *items;
    size_t count;
    size_t capacity;
} part_list;

static bool add_part(part_list *list, fold_graph *g, const fold_part *part) {
    if (list->count == list->capacity) {
        size_t next = list->capacity * 2;
        bool is_first = list->items == list->first;
        fold_part *moved = next > SIZE_MAX / sizeof *moved
                               ? NULL
                               : fold_internal_realloc(g->alloc, is_first ? NULL : list->items,
                                                       is_first ? 0 : list->capacity * sizeof *moved,
                                                       next * sizeof *moved, alignof(fold_part));
        if (moved == NULL) {
            g->status = FOLD_NO_MEMORY;
            return false;
        }
        if (is_first) {
            memcpy(moved, list->first, list->count * sizeof *moved);
        }
        list->items = moved;
        list->capacity = next;
    }
    list->items[list->count++] = *part;
    return true;
}

/* The primary fold allows the first style of each script in the part. Which those are shows only once it is read. */
static void limit_primary(fold_graph *g, size_t first_edge, const fold_part *part) {
    uint8_t primary[FOLD_STYLE_ARRAY_LEN] = {0};
    set_styles(g, part->mask, primary);
    for (size_t i = first_edge; i < g->edge_count; i++) {
        g->edges[i].styles = g->styles;
        if (part->written_primary) {
            fold_token *token = &g->edges[i].token;
            token->kind |= FOLD_TOKEN_SURFACE;
            if (token->text_len > 0) {
                token->kind |= FOLD_TOKEN_CHARACTER;
            }
        }
    }
}

static uint32_t scripts_in(const fold_graph *g, uint32_t begin, uint32_t end) {
    uint32_t mask = 0;
    for (uint32_t i = begin; i < end; i++) {
        mask |= fold_mask_of(fold_script_of(fold_internal_entry_for(g->tables, g->cps[i])));
    }
    return mask;
}

/* Whether a character is a mark that has no sound, such as the one that chooses a form of a Han character. */
static bool is_unread_mark(const fold_tables *t, uint32_t cp) {
    bool may_be = cp >= 0x0300u && !(cp >= 0x3400u && cp <= 0x9FFFu) && !(cp >= 0xAC00u && cp <= 0xD7A3u);
    return may_be && fold_kind_of(fold_internal_entry_for(t, cp)) == FOLD_KIND_DROP &&
           fold_internal_cluster_ext(t, cp) == FOLD_CEXT_EXTEND;
}

/* A literal primary path already has every character and cut of the surface pass. Check both
 * the output and its source positions, including the marks of a cluster and the Tibetan tsheg. */
static bool written_primary(const fold_graph *g, const fold_part *part, const fold_out *out) {
    uint32_t unspaced = fold_mask_of(FOLD_SCRIPT_TIBETAN) | fold_mask_of(FOLD_SCRIPT_THAI) |
                        fold_mask_of(FOLD_SCRIPT_LAO) | fold_mask_of(FOLD_SCRIPT_HAN);
    if ((part->mask & unspaced) == 0 || (part->mask & (part->mask - 1u)) != 0 || part->end != part->written_end ||
        out->idx_len != part->end - part->begin || out->status != FOLD_OK) {
        return false;
    }
    size_t pos = 0;
    for (size_t i = 0; i < out->idx_len; ++i) {
        uint32_t cp = 0;
        pos += fold_internal_decode_utf8(out->text, out->len, pos, &cp);
        if (cp != g->cps[part->begin + i] || out->src_index[i] != part->begin + i ||
            !is_unspaced_script_cp(g->tables, cp)) {
            return false;
        }
    }
    return pos == out->len;
}

/* Divide the text into parts, and read each as the primary fold unless only the text as written is asked for. Returns
 * the scripts of the text and sets last to the node after it. */
static uint32_t read_primary(fold_graph *g, const fold_decoded *in, uint32_t kinds, part_list *parts, uint32_t *last,
                             fold_out *out) {
    const uint8_t primary[FOLD_STYLE_ARRAY_LEN] = {0};
    uint32_t mask = 0;
    uint32_t at = fold_internal_graph_node(g, 0, 0);
    g->kind = FOLD_TOKEN_FOLD;
    for (size_t i = 0; i < in->len && g->status == FOLD_OK && out->status == FOLD_OK;) {
        uint32_t cp = in->cps[i];
        if (fold_internal_is_break(g->tables, cp)) {
            g->nodes[at].after_break = true;
            i++;
            continue;
        }
        /* An apostrophe or a tsheg with no word before it is part of none. */
        if (fold_internal_is_separator(cp) &&
            is_read_as_separator(g->tables, cp, fold_internal_entry_for(g->tables, cp), true)) {
            i++;
            continue;
        }
        size_t end = fold_internal_part_end(g->tables, in->cps, in->len, i);
        size_t written_end = end;
        while (written_end < in->len && !fold_internal_is_separator(in->cps[written_end - 1]) &&
               is_unread_mark(g->tables, in->cps[written_end])) {
            written_end++;
        }
        fold_part part = {
            .begin = (uint32_t)i,
            .end = (uint32_t)end,
            .written_end = (uint32_t)written_end,
            .from = at,
            .to = fold_internal_graph_cut(g, (uint32_t)end),
            .full_mask = mask,
        };
        size_t first_edge = g->edge_count;
        if ((kinds & (FOLD_TOKEN_FOLD | FOLD_TOKEN_READING)) == 0) {
            part.mask = scripts_in(g, part.begin, part.end);
        } else if (g->status == FOLD_OK) {
            fold_internal_read_part(&part, primary, &part.mask, g, out);
            part.written_primary =
                (kinds & (FOLD_TOKEN_SURFACE | FOLD_TOKEN_CHARACTER)) != 0 && written_primary(g, &part, out);
            limit_primary(g, first_edge, &part);
        }
        if (g->status == FOLD_OK) {
            (void)add_part(parts, g, &part);
        }
        mask |= part.mask;
        at = part.to;
        i = written_end;
    }
    *last = at;
    return mask;
}

/* The word at a place that keeps a character of these styles as it is written, or NULL. */
static const fold_token *kept_at(const fold_graph *g, uint32_t node) {
    for (uint32_t i = g->nodes[node].first_edge; i != 0; i = g->edges[i - 1].next) {
        const fold_graph_edge *edge = &g->edges[i - 1];
        if ((edge->token.kind & (FOLD_TOKEN_FOLD | FOLD_TOKEN_READING)) != 0u &&
            (edge->token.kind & FOLD_TOKEN_JOINED) == 0u && fold_internal_is_as_written(g, &edge->token) &&
            fold_internal_edges_agree(&edge->styles, &g->styles)) {
            return &edge->token;
        }
    }
    return NULL;
}

/* Join each short stretch of these parts between the characters that the reading of g->styles keeps. Chinese reads kana
 * as the primary fold does, so with needs_han a stretch of kana alone has no join of its own. */
static void join_between_kept(const fold_part *first, const fold_part *last, const fold_convention_set *allowed,
                              bool needs_han, fold_graph *g) {
    uint32_t from = first->from;
    bool joins = !needs_han;
    size_t letters = 0;
    for (uint32_t at = first->begin; at < last->end && g->status == FOLD_OK; at++) {
        uint32_t node = at == first->begin ? first->from : g->cuts[at];
        const fold_token *kept = node != 0 ? kept_at(g, node) : NULL;
        if (kept != NULL) {
            uint32_t next = kept->to;
            at = kept->end - 1u;
            if (joins && letters <= FOLD_MAX_JOINED_CHOICES) {
                fold_internal_graph_join(g, from, node, allowed);
            }
            from = next;
            letters = 0;
            joins = !needs_han;
        } else if (!is_unread_mark(g->tables, g->cps[at])) {
            letters++;
            joins = joins || fold_script_of(fold_internal_entry_for(g->tables, g->cps[at])) == FOLD_SCRIPT_HAN;
        }
    }
    if (joins && letters <= FOLD_MAX_JOINED_CHOICES) {
        fold_internal_graph_join(g, from, last->to, allowed);
    }
}

/* Join the words of parts that stand without a break. Japanese joins its own runs, and Chinese its Han alone, so a
 * part by itself is joined where one Chinese style reads both Han and kana. Without a selection, only the primary fold
 * is joined. */
static void join_stretch(const fold_part *first, const fold_part *last, const fold_selection *selection,
                         fold_graph *g) {
    uint32_t mask = 0;
    for (const fold_part *part = first; part <= last; part++) {
        mask |= part->mask;
    }
    bool both = (mask & fold_mask_of(FOLD_SCRIPT_HAN)) != 0u && (mask & fold_mask_of(FOLD_SCRIPT_KANA)) != 0u;
    if (!g->joins || (first == last && !both)) {
        return;
    }
    int last_style = selection != NULL ? FOLD_HAN_LOCAL_STYLE : 0;
    for (int style = first == last ? FOLD_HAN_PINYIN_STYLE : 0; style <= last_style; style++) {
        fold_convention_set allowed = {0};
        if (style > 0) {
            allowed = fold_internal_style_conventions(selection, FOLD_SCRIPT_HAN, style);
            if (fold_conventions_is_empty(&allowed)) {
                continue;
            }
        }
        g->kind = style > 0 ? FOLD_TOKEN_READING : FOLD_TOKEN_FOLD;
        uint8_t styles[FOLD_STYLE_ARRAY_LEN] = {[FOLD_SCRIPT_HAN] = (uint8_t)style};
        set_styles(g, mask, styles);
        join_between_kept(first, last, &allowed, style >= FOLD_HAN_PINYIN_STYLE, g);
    }
}

/* A mark that chooses the form of a Han character ends its part without a break. Join each part and all of them. */
static void join_parts(const part_list *parts, const fold_selection *selection, fold_graph *g) {
    const uint32_t scripts = fold_mask_of(FOLD_SCRIPT_HAN) | fold_mask_of(FOLD_SCRIPT_KANA);
    const fold_part *end = parts->items + parts->count;
    for (const fold_part *first = parts->items; first < end; first++) {
        if ((first->mask & scripts) == 0u) {
            continue;
        }
        const fold_part *last = first;
        join_stretch(first, first, selection, g);
        while (last->written_end > last->end && last + 1 < end && last[1].begin == last->written_end &&
               (last[1].mask & scripts) != 0u) {
            last++;
            join_stretch(last, last, selection, g);
        }
        if (last > first) {
            join_stretch(first, last, selection, g);
        }
        first = last;
    }
}

static void read_text(fold_graph *g, const fold_decoded *in, uint32_t kinds, const fold_options *options,
                      uint32_t *last, fold_out *out) {
    part_list parts;
    parts.items = parts.first;
    parts.count = 0;
    parts.capacity = sizeof parts.first / sizeof parts.first[0];
    uint32_t mask = read_primary(g, in, kinds, &parts, last, out);
    if ((kinds & FOLD_TOKEN_READING) != 0u) {
        fold_selection selection;
        fold_internal_select(g->tables, options, &selection);
        fold_readings readings;
        fold_internal_begin_readings(&selection, &readings, in->len);
        fold_internal_prepare_alphabets(g->tables, in->cps, in->len, mask, &selection);
        if ((mask & fold_mask_of(FOLD_SCRIPT_HAN)) != 0u) {
            fold_internal_prepare_han(g->tables, in->cps, in->len, &selection);
        }
        g->kind = FOLD_TOKEN_READING;
        for (size_t i = 0; i < parts.count && g->status == FOLD_OK && out->status == FOLD_OK; i++) {
            parts.items[i].full_mask = mask;
            parts.items[i].selection = &selection;
            read_alternates(&parts.items[i], g, out);
        }
        join_parts(&parts, &selection, g);
        fold_internal_end_readings(&selection, g->alloc);
    } else if ((kinds & FOLD_TOKEN_FOLD) != 0u) {
        join_parts(&parts, NULL, g);
    }
    if ((kinds & (FOLD_TOKEN_SURFACE | FOLD_TOKEN_CHARACTER)) != 0u) {
        const uint8_t primary[FOLD_STYLE_ARRAY_LEN] = {0};
        g->kind = FOLD_TOKEN_SURFACE;
        for (size_t i = 0; i < parts.count && g->status == FOLD_OK && out->status == FOLD_OK; i++) {
            if (!parts.items[i].written_primary &&
                ((kinds & FOLD_TOKEN_SURFACE) != 0u || has_unspaced(&parts.items[i], g))) {
                set_styles(g, parts.items[i].mask, primary);
                read_surface(&parts.items[i], g, out);
            }
        }
    }
    if (parts.items != parts.first) {
        fold_internal_free(g->alloc, parts.items, parts.capacity * sizeof *parts.items, alignof(fold_part));
    }
}

static bool is_wanted(const fold_token *token, uint32_t kinds) {
    uint32_t forms = FOLD_TOKEN_JOINED | FOLD_TOKEN_SILENT;
    return (token->kind & kinds & ~forms) != 0u && (token->kind & forms & ~kinds) == 0u;
}

/* Lists of numbers for putting the finished graph in order. */
typedef struct sorting {
    uint32_t first[256];
    uint32_t *number; /* Of each node in the list, plus one; 0 for a node no token uses. */
    uint32_t *order; /* The nodes in text order. */
    uint32_t *starts; /* Where the entries with each key begin. */
    uint32_t *offsets; /* The byte each source scalar begins at, and the end of the text. */
    size_t scalars;
    size_t capacity;
} sorting;

static fold_status sorting_init(sorting *s, const fold_graph *g, const fold_decoded *in, const char *src,
                                size_t src_len) {
    size_t keys = in->len > g->node_count ? in->len : g->node_count;
    size_t capacity = 0;
    if (g->node_count > UINT32_MAX / 2u || keys > SIZE_MAX / 16u || src_len > SIZE_MAX / 16u ||
        (capacity = g->node_count * 2 + keys + 2 + src_len + 1) > SIZE_MAX / sizeof(uint32_t)) {
        return FOLD_OVERFLOW;
    }
    uint32_t *all = s->first;
    if (capacity > sizeof s->first / sizeof s->first[0]) {
        all = fold_internal_alloc(g->alloc, capacity * sizeof *all, alignof(uint32_t));
        if (all == NULL) {
            return FOLD_NO_MEMORY;
        }
    }
    memset(all, 0, capacity * sizeof *all);
    s->number = all;
    s->order = all + g->node_count;
    s->starts = all + g->node_count * 2;
    s->offsets = s->starts + keys + 2;
    s->scalars = 0;
    s->capacity = capacity;
    for (size_t pos = 0; pos < src_len;) {
        uint32_t cp = 0;
        s->offsets[s->scalars++] = (uint32_t)pos;
        pos += fold_internal_decode_utf8(src, src_len, pos, &cp);
    }
    s->offsets[s->scalars] = (uint32_t)src_len;
    return FOLD_OK;
}

/* Turn counts at starts[key + 1] into the place where each key begins. */
static void add_up(uint32_t *starts, size_t keys) {
    for (size_t i = 1; i <= keys; i++) {
        starts[i] += starts[i - 1];
    }
}

/* Number the nodes that are in use by source position, then rank, then age. Returns how many there are. */
static uint32_t number_nodes(const fold_graph *g, size_t len, sorting *s) {
    for (size_t i = 1; i < g->node_count; i++) {
        s->starts[g->nodes[i].cut + 1u]++;
    }
    add_up(s->starts, len + 1);
    for (uint32_t i = 1; i < g->node_count; i++) {
        s->order[s->starts[g->nodes[i].cut]++] = i;
    }
    uint32_t used = 0;
    for (size_t i = 0; i + 1 < g->node_count; i++) {
        const fold_graph_node *node = &g->nodes[s->order[i]];
        uint32_t moving = s->order[i];
        size_t at = i;
        for (; at > 0; at--) {
            const fold_graph_node *before = &g->nodes[s->order[at - 1]];
            if (before->cut != node->cut || before->rank <= node->rank) {
                break;
            }
            s->order[at] = s->order[at - 1];
        }
        s->order[at] = moving;
    }
    for (size_t i = 0; i + 1 < g->node_count; i++) {
        uint32_t node = s->order[i];
        if (s->number[node] != 0) {
            s->number[node] = ++used;
        }
    }
    return used;
}

/* Allocate size bytes and copy the first used of them. */
static void *copy_out(const fold_graph *g, const void *from, size_t size, size_t used, size_t align) {
    void *to = size > 0 ? fold_internal_alloc(g->alloc, size, align) : NULL;
    if (to != NULL && used > 0) {
        memcpy(to, from, used);
    }
    return to;
}

/* Turn a token's composed scalars into those of the text as given. Marks can be composed out of their order, and one
 * scalar can turn into two, so the token also covers every scalar that it was composed from. */
static void place_in_source(const fold_decoded *in, uint32_t scalars, fold_token *token) {
    uint32_t begin = in->map[token->begin];
    uint32_t end = token->end < in->len ? in->map[token->end] : scalars;
    for (uint32_t i = token->begin; i < token->end; i++) {
        begin = in->map[i] < begin ? in->map[i] : begin;
        end = in->map[i] >= end ? in->map[i] + 1u : end;
    }
    /* A mark has the place of the character it follows, even of a separator that is no part of the word. */
    if (token->begin > 0 && begin == in->map[token->begin - 1u] && begin + 1u < end) {
        begin++;
    }
    token->begin = begin;
    token->end = end;
}

/* Whether all letters of a token are of scripts written without spaces. */
static bool is_unspaced_token(const fold_graph *g, const fold_token *token) {
    bool found = false;
    for (uint32_t i = token->begin; i < token->end; i++) {
        uint32_t cp = g->cps[i];
        if (fold_internal_is_unspaced_letter(g->tables, cp)) {
            found = true;
        } else if (!fold_internal_is_separator(cp) && fold_internal_cluster_ext(g->tables, cp) == FOLD_CEXT_NONE) {
            return false;
        }
    }
    return found;
}

/* A mark without a sound belongs to the word that it is written on. */
static void take_marks(const fold_graph *g, fold_token *token) {
    while (token->end < g->len && is_unread_mark(g->tables, g->cps[token->end])) {
        token->end++;
    }
}

/* A row of marks without a sound, in the composed text and in the source. */
typedef struct mark_row {
    uint32_t begin;
    uint32_t end;
    fold_token place;
} mark_row;

/* Give a token its place in the source. The marks of a row share one place, which is found once for all of them. */
static void place_token(const fold_graph *g, const fold_decoded *in, uint32_t scalars, mark_row *row,
                        fold_token *token) {
    bool is_mark = token->end == token->begin + 1u && is_unread_mark(g->tables, g->cps[token->begin]);
    if (is_mark && token->begin >= row->begin && token->begin < row->end) {
        token->begin = row->place.begin;
        token->end = row->place.end;
        return;
    }
    uint32_t begin = token->begin;
    take_marks(g, token);
    uint32_t end = token->end;
    if (in->map != NULL) {
        place_in_source(in, scalars, token);
    }
    if (is_mark) {
        *row = (mark_row){.begin = begin, .end = end, .place = *token};
    }
}

static fold_status save_styles(const fold_allocator *alloc, fold_set_pool *pool, const fold_edge_styles *styles,
                               uint32_t *index) {
    fold_style_set set;
    memset(&set, 0xFF, sizeof set);
    memcpy(set.bits, styles->bits, sizeof styles->bits);
    return fold_internal_put_styles(alloc, pool, &set, index);
}

/* Copy the tokens asked for, in the order of the nodes they start from, and with places in the text as given. */
static fold_status list_tokens(fold_graph *g, const fold_decoded *in, uint32_t kinds, uint32_t last, sorting *s,
                               fold_token_list *list) {
    fold_token_list result = {0};
    fold_set_pool styles = {0};
    const fold_graph_edge *saved = NULL; /* Words beside each other often allow the same styles. */
    fold_status status = FOLD_OK;
    size_t count = 0;
    s->number[1] = 1;
    s->number[last] = 1;
    for (size_t i = 0; i < g->edge_count; i++) {
        fold_token *token = &g->edges[i].token;
        /* Only the space before a repetition sign stands inside a part. None divides the words of one character. */
        uint32_t into = g->nodes[token->from].first_into;
        if (token->begin > 0 && g->cps[token->begin - 1u] == ' ' && into != 0 &&
            g->edges[into - 1u].token.end < token->begin) {
            g->nodes[token->from].after_break = true;
        }
        if (is_wanted(token, kinds)) {
            const fold_edge_styles *allowed = &g->edges[i].styles;
            if (saved != NULL && memcmp(saved->styles.bits, allowed->bits, sizeof allowed->bits) == 0) {
                token->styles = saved->token.styles;
            } else if (status == FOLD_OK) {
                status = save_styles(g->alloc, &styles, allowed, &token->styles);
            }
            saved = &g->edges[i];
            s->number[token->from] = 1;
            s->number[token->to] = 1;
            count++;
        } else {
            token->kind = 0;
        }
    }
    fold_internal_free_slots(g->alloc, &styles);
    result.styles = styles.sets;
    result.style_count = styles.count;
    result.style_cap = styles.capacity;
    if (status != FOLD_OK) {
        fold_tokens_free(g->alloc, &result);
        return status;
    }
    uint32_t nodes = number_nodes(g, in->len, s);
    result.text_len = g->text_len;
    result.text_cap = g->text_len + 1;
    result.count = result.capacity = count;
    result.convention_count = result.convention_cap = g->conventions.count;
    result.last = s->number[last] - 1u;
    result.complete = g->complete;
    result.ends_in_break = g->nodes[last].after_break;
    size_t convention_bytes = g->conventions.count * sizeof(fold_convention_set);
    result.text = copy_out(g, g->text, g->text_len + 1, g->text_len, 1);
    result.conventions =
        copy_out(g, g->conventions.sets, convention_bytes, convention_bytes, alignof(fold_convention_set));
    result.items = copy_out(g, NULL, count * sizeof *result.items, 0, alignof(fold_token));
    if (result.text == NULL || (result.conventions == NULL && convention_bytes > 0) ||
        (result.items == NULL && count > 0)) {
        fold_tokens_free(g->alloc, &result);
        return FOLD_NO_MEMORY;
    }
    result.text[g->text_len] = '\0';
    memset(s->starts, 0, (nodes + 1u) * sizeof *s->starts);
    for (size_t i = 0; i < g->edge_count; i++) {
        s->starts[s->number[g->edges[i].token.from]] += g->edges[i].token.kind != 0 ? 1u : 0u;
    }
    add_up(s->starts, nodes);
    mark_row row = {0};
    for (size_t i = 0; i < g->edge_count; i++) {
        fold_token token = g->edges[i].token;
        if (token.kind == 0) {
            continue;
        }
        token.kind |= g->nodes[token.from].after_break ? FOLD_TOKEN_BREAK : 0u;
        token.kind |= is_unspaced_token(g, &token) ? FOLD_TOKEN_UNSPACED : 0u;
        place_token(g, in, (uint32_t)s->scalars, &row, &token);
        token.from = s->number[token.from] - 1u;
        token.to = s->number[token.to] - 1u;
        token.byte_begin = s->offsets[token.begin];
        token.byte_end = s->offsets[token.end];
        result.items[s->starts[token.from]++] = token;
    }
    *list = result;
    return FOLD_OK;
}

static fold_status tokens_of(const fold_tables *t, const fold_allocator *alloc, const char *src, size_t src_len,
                             uint32_t kinds, const fold_options *options, fold_token_list *list) {
    fold_decoded in = {0};
    fold_status st = fold_internal_decode(t, alloc, src, src_len, true, &in);
    if (st != FOLD_OK) {
        return st;
    }
    fold_graph g;
    fold_graph_space space;
    fold_internal_graph_init(&g, &space, t, alloc, in.cps, in.len);
    g.joins = (kinds & FOLD_TOKEN_JOINED) != 0u;
    fold_out out;
    fold_internal_out_init(&out, alloc, true, 0);
    uint32_t last = 0;
    read_text(&g, &in, kinds, options, &last, &out);
    st = g.status != FOLD_OK ? g.status : out.status;
    if (st == FOLD_OK) {
        sorting s;
        st = sorting_init(&s, &g, &in, src, src_len);
        if (st == FOLD_OK) {
            st = list_tokens(&g, &in, kinds, last, &s, list);
            if (s.number != s.first) {
                fold_internal_free(alloc, s.number, s.capacity * sizeof(uint32_t), alignof(uint32_t));
            }
        }
    }
    fold_internal_out_deinit(&out);
    fold_internal_graph_deinit(&g);
    fold_internal_decoded_free(alloc, &in);
    return st;
}

static size_t ascii_word_end(const char *text, size_t len, size_t begin) {
    while (begin < len && is_ascii_alnum((unsigned char)text[begin])) {
        begin++;
    }
    return begin;
}

/* ASCII has one spelling per word, so its words need no graph. Takes over the folded or copied text. */
static fold_status ascii_tokens(const fold_tables *t, const fold_allocator *alloc, char *text, size_t len, size_t end,
                                uint32_t kind, bool joins, fold_token_list *list) {
    size_t words = end > 0 ? 1u : 0u;
    size_t joined = 0;
    for (size_t i = end; i < len;) {
        joined += joins && text[i] == '\'' ? 1u : 0u;
        i++;
        size_t after = ascii_word_end(text, len, i);
        words += after > i ? 1u : 0u;
        i = after;
    }
    size_t capacity = words + joined;
    size_t text_cap = len + 1;
    fold_token *items = NULL;
    if (capacity > SIZE_MAX / sizeof *items || len > UINT32_MAX / 2u) {
        fold_internal_free(alloc, text, text_cap, 1);
        return FOLD_CAPACITY;
    }
    if (capacity > 0) {
        items = fold_internal_alloc(alloc, capacity * sizeof *items, alignof(fold_token));
    }
    if (joined > 0 && items != NULL) {
        char *longer = fold_internal_realloc(alloc, text, text_cap, len * 2 + 1, 1);
        if (longer == NULL) {
            fold_internal_free(alloc, items, capacity * sizeof *items, alignof(fold_token));
            items = NULL;
        } else {
            text = longer;
            text_cap = len * 2 + 1;
        }
    }
    if (capacity > 0 && items == NULL) {
        fold_internal_free(alloc, text, text_cap, 1);
        return FOLD_NO_MEMORY;
    }
    size_t count = 0;
    size_t text_len = len;
    bool after_break = false;
    size_t first = SIZE_MAX; /* The token for several words around apostrophes, once it has begun. */
    uint32_t node = 0;
    for (size_t begin = 0; begin < len;) {
        if (end == begin) {
            after_break = after_break || text[begin] != '\'';
            begin++;
            end = ascii_word_end(text, len, begin);
            continue;
        }
        fold_token token = {
            .text = (uint32_t)begin,
            .text_len = (uint32_t)(end - begin),
            .begin = (uint32_t)begin,
            .end = (uint32_t)end,
            .byte_begin = (uint32_t)begin,
            .byte_end = (uint32_t)end,
            .from = node,
            .to = node + 1u,
            .kind = kind | (after_break ? FOLD_TOKEN_BREAK : 0u),
        };
        node++;
        after_break = false;
        bool elided = joined > 0 && end + 1 < len && text[end] == '\'' &&
                      is_latin_word_letter(t, (unsigned char)text[end - 1]) &&
                      is_latin_word_letter(t, (unsigned char)text[end + 1]);
        items[count++] = token;
        if (elided && first == SIZE_MAX) {
            first = count++;
            items[first] = token;
            items[first].kind |= FOLD_TOKEN_JOINED;
            items[first].text = (uint32_t)text_len;
            items[first].text_len = 0;
        }
        if (first != SIZE_MAX) {
            memcpy(text + text_len, text + begin, token.text_len);
            text_len += token.text_len;
            items[first].text_len += token.text_len;
            items[first].end = token.end;
            items[first].byte_end = token.end;
            items[first].to = token.to;
            first = elided ? first : SIZE_MAX;
        }
        begin = end;
    }
    text[text_len] = '\0';
    *list = (fold_token_list){
        .text = text,
        .text_len = text_len,
        .text_cap = text_cap,
        .items = items,
        .count = count,
        .capacity = capacity,
        .last = node,
        .complete = true,
        .ends_in_break = after_break,
    };
    return FOLD_OK;
}

/* Whether a text is all ASCII without the control characters that a fold leaves out. */
static bool is_plain_ascii(const char *src, size_t len) {
    size_t i = 0;
    while (i < len && ((unsigned char)(src[i] - 0x20) < 0x5Fu || (unsigned char)(src[i] - 0x09) < 5u)) {
        i++;
    }
    return i == len;
}

static fold_status single_ascii_word(const fold_allocator *alloc, const char *src, size_t len, uint32_t kind,
                                     fold_token_list *list) {
    char *text = fold_internal_alloc(alloc, len + 1, 1);
    if (text == NULL) {
        return FOLD_NO_MEMORY;
    }
    fold_token *word = fold_internal_alloc(alloc, sizeof *word, alignof(fold_token));
    if (word == NULL) {
        fold_internal_free(alloc, text, len + 1, 1);
        return FOLD_NO_MEMORY;
    }
    for (size_t i = 0; i < len; i++) {
        char c = src[i];
        text[i] = kind == FOLD_TOKEN_FOLD && c >= 'A' && c <= 'Z' ? (char)(c + 0x20) : c;
    }
    text[len] = '\0';
    *word = (fold_token){
        .text_len = (uint32_t)len,
        .end = (uint32_t)len,
        .byte_end = (uint32_t)len,
        .to = 1,
        .kind = kind,
    };
    *list = (fold_token_list){
        .text = text,
        .text_len = len,
        .text_cap = len + 1,
        .items = word,
        .count = 1,
        .capacity = 1,
        .last = 1,
        .complete = true,
    };
    return FOLD_OK;
}

static fold_status ordinary_tokens(const fold_tables *t, const fold_allocator *alloc, const char *src, size_t src_len,
                                   uint32_t kinds, const fold_options *options, fold_token_list *out) {
    uint32_t written = FOLD_TOKEN_SURFACE | FOLD_TOKEN_CHARACTER;
    uint32_t origins = written | FOLD_TOKEN_FOLD | FOLD_TOKEN_READING;
    fold_status st = FOLD_OK;
    bool joins = (kinds & FOLD_TOKEN_JOINED) != 0u;
    bool fold = (kinds & FOLD_TOKEN_FOLD) != 0u && (kinds & FOLD_TOKEN_SURFACE) == 0u;
    bool surface = (kinds & FOLD_TOKEN_SURFACE) != 0u && (kinds & origins & ~written) == 0u;
    /* Lowercasing leaves word boundaries in place. */
    size_t first_end = fold || surface ? ascii_word_end(src, src_len, 0) : 0;
    if (src_len > 0 && src_len <= UINT32_MAX / 2u && first_end == src_len) {
        return single_ascii_word(alloc, src, src_len, fold ? FOLD_TOKEN_FOLD : FOLD_TOKEN_SURFACE, out);
    }
    fold_result ascii = {0};
    if (fold && fold_internal_fold_ascii(alloc, src, src_len, false, &ascii, &st)) {
        return st == FOLD_OK
                   ? ascii_tokens(t, alloc, ascii.text, ascii.text_len, first_end, FOLD_TOKEN_FOLD, joins, out)
                   : st;
    }
    if (surface && is_plain_ascii(src, src_len)) {
        char *copy = fold_internal_alloc(alloc, src_len + 1, 1);
        if (copy == NULL) {
            return FOLD_NO_MEMORY;
        }
        if (src_len > 0) {
            memcpy(copy, src, src_len);
        }
        copy[src_len] = '\0';
        return ascii_tokens(t, alloc, copy, src_len, first_end, FOLD_TOKEN_SURFACE, joins, out);
    }
    return tokens_of(t, alloc, src, src_len, kinds, options, out);
}

fold_status fold_tokens(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                        uint32_t kinds, const fold_options *options, fold_token_list *out) {
    uint32_t written = FOLD_TOKEN_SURFACE | FOLD_TOKEN_CHARACTER;
    uint32_t origins = written | FOLD_TOKEN_FOLD | FOLD_TOKEN_READING;
    if (out == NULL || (src == NULL && src_len > 0) || (kinds & origins) == 0u ||
        (kinds & ~(origins | FOLD_TOKEN_JOINED | FOLD_TOKEN_SILENT | FOLD_TOKEN_SOUND)) != 0u ||
        !fold_internal_valid_options(options)) {
        return FOLD_INVALID_ARGUMENT;
    }
    fold_allocator resolved = {0};
    fold_status st = fold_internal_resolve_alloc(alloc, &resolved);
    if (st != FOLD_OK) {
        return st;
    }
    const fold_tables *t = NULL;
    st = fold_internal_resolve_tables(tables, &t);
    if (st != FOLD_OK) {
        return st;
    }
    if (src_len >= UINT32_MAX) {
        return FOLD_CAPACITY;
    }
    bool sound = (kinds & FOLD_TOKEN_SOUND) != 0u;
    fold_token_list list;
    st = ordinary_tokens(t, &resolved, src, src_len, kinds & ~FOLD_TOKEN_SOUND, options, sound ? &list : out);
    if (!sound || st != FOLD_OK) {
        return st;
    }
    st = fold_internal_add_sounds(t, &resolved, kinds, &list);
    if (st != FOLD_OK) {
        fold_tokens_free(&resolved, &list);
        return st;
    }
    *out = list;
    return FOLD_OK;
}

void fold_tokens_free(const fold_allocator *alloc, fold_token_list *list) {
    fold_allocator resolved = {0};
    if (list == NULL || fold_internal_resolve_alloc(alloc, &resolved) != FOLD_OK) {
        return;
    }
    fold_internal_free(&resolved, list->text, list->text_cap, 1);
    fold_internal_free(&resolved, list->items, list->capacity * sizeof *list->items, alignof(fold_token));
    fold_internal_free(&resolved, list->conventions, list->convention_cap * sizeof *list->conventions,
                       alignof(fold_convention_set));
    fold_internal_free(&resolved, list->styles, list->style_cap * sizeof *list->styles, alignof(fold_style_set));
    *list = (fold_token_list){0};
}
