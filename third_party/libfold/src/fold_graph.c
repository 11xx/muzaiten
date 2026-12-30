#include "fold_internal.h"

/* The words of one text as a graph. A node is a place between words, and an edge is one spelling of the words between
 * two nodes. Readings share the node at a source position, also where one style of a script has several spellings of a
 * word. Choices that depend on each other keep nodes of their own until they meet again. */

enum {
    FIRST_CAPACITY = 32,
};

/* Room for more items beside count. Returns the array, moved if it had to grow, or NULL. first is the storage inside
 * the graph's space, or NULL. */
static void *grow(fold_graph *g, void *items, const void *first, size_t *capacity, size_t count, size_t more,
                  size_t size, size_t align) {
    /* Offsets and links are 32 bits wide. */
    if (count > UINT32_MAX || more > UINT32_MAX - count) {
        g->status = FOLD_CAPACITY;
        return NULL;
    }
    size_t needed = count + more;
    if (needed <= *capacity && items != NULL) {
        return items;
    }
    size_t next = *capacity > 0 ? *capacity : FIRST_CAPACITY;
    while (next < needed && next <= SIZE_MAX / 2) {
        next *= 2;
    }
    if (next < needed || next > SIZE_MAX / size) {
        g->status = FOLD_CAPACITY;
        return NULL;
    }
    bool is_first = items == first && first != NULL;
    void *moved = is_first ? fold_internal_alloc(g->alloc, next * size, align)
                           : fold_internal_realloc(g->alloc, items, *capacity * size, next * size, align);
    if (moved == NULL) {
        g->status = FOLD_NO_MEMORY;
        return NULL;
    }
    if (is_first) {
        memcpy(moved, first, *capacity * size);
    }
    *capacity = next;
    return moved;
}

static bool grow_nodes(fold_graph *g, size_t more) {
    fold_graph_node *nodes = grow(g, g->nodes, g->space->nodes, &g->node_capacity, g->node_count, more,
                                  sizeof *g->nodes, alignof(fold_graph_node));
    g->nodes = nodes != NULL ? nodes : g->nodes;
    return nodes != NULL;
}

static bool grow_edges(fold_graph *g, size_t more) {
    fold_graph_edge *edges = grow(g, g->edges, g->space->edges, &g->edge_capacity, g->edge_count, more,
                                  sizeof *g->edges, alignof(fold_graph_edge));
    g->edges = edges != NULL ? edges : g->edges;
    return edges != NULL;
}

void fold_internal_graph_init(fold_graph *g, fold_graph_space *space, const fold_tables *t, const fold_allocator *alloc,
                              const uint32_t *cps, size_t len) {
    space->han.n = 0;
    *g = (fold_graph){
        .space = space,
        .tables = t,
        .alloc = alloc,
        .cps = cps,
        .len = len,
        .cuts = space->cuts,
        .nodes = space->nodes,
        .node_capacity = sizeof space->nodes / sizeof space->nodes[0],
        .edges = space->edges,
        .edge_capacity = sizeof space->edges / sizeof space->edges[0],
        .text = space->text,
        .text_capacity = sizeof space->text,
        .is_literal = true,
        .complete = true,
        .status = FOLD_OK,
    };
    if (len >= sizeof space->cuts / sizeof space->cuts[0]) {
        g->cuts = len < SIZE_MAX / sizeof *g->cuts
                      ? fold_internal_alloc(alloc, (len + 1) * sizeof *g->cuts, alignof(uint32_t))
                      : NULL;
    }
    if (g->cuts == NULL) {
        g->status = FOLD_NO_MEMORY;
        return;
    }
    memset(g->cuts, 0, (len + 1) * sizeof *g->cuts);
}

void fold_internal_graph_deinit(fold_graph *g) {
    if (g->cuts != g->space->cuts && g->cuts != NULL) {
        fold_internal_free(g->alloc, g->cuts, (g->len + 1) * sizeof *g->cuts, alignof(uint32_t));
    }
    if (g->nodes != g->space->nodes) {
        fold_internal_free(g->alloc, g->nodes, g->node_capacity * sizeof *g->nodes, alignof(fold_graph_node));
    }
    if (g->edges != g->space->edges) {
        fold_internal_free(g->alloc, g->edges, g->edge_capacity * sizeof *g->edges, alignof(fold_graph_edge));
    }
    if (g->text != g->space->text) {
        fold_internal_free(g->alloc, g->text, g->text_capacity, 1);
    }
    fold_internal_free(g->alloc, g->conventions.sets, g->conventions.capacity * sizeof(fold_convention_set),
                       alignof(uint64_t));
    fold_internal_free_slots(g->alloc, &g->conventions);
    *g = (fold_graph){0};
}

/* Nodes sort by the source position cut and then by rank, which orders places within one source character. */
uint32_t fold_internal_graph_node(fold_graph *g, uint32_t cut, uint32_t rank) {
    if (g->status != FOLD_OK || !grow_nodes(g, 2)) {
        return 0;
    }
    if (g->node_count == 0) {
        g->nodes[g->node_count++] = (fold_graph_node){0}; /* Node 0 stands for none. */
    }
    g->nodes[g->node_count] = (fold_graph_node){.cut = cut, .rank = rank};
    return (uint32_t)g->node_count++;
}

/* The node at a source position that every reading can use. */
uint32_t fold_internal_graph_cut(fold_graph *g, uint32_t cut) {
    if (g->status == FOLD_OK && g->cuts[cut] == 0) {
        g->cuts[cut] = fold_internal_graph_node(g, cut, 0);
    }
    return g->status == FOLD_OK ? g->cuts[cut] : 0;
}

/* The place of a convention set in the list, counted from one. The empty set is 0. */
static uint32_t convention_index(fold_graph *g, const fold_convention_set *set) {
    uint32_t number = 0;
    if (g->status == FOLD_OK && !fold_conventions_is_empty(set)) {
        g->status = fold_internal_put_set(g->alloc, &g->conventions, set, sizeof *set, &number);
    }
    return number;
}

static const fold_convention_set *conventions_of(const fold_graph *g, const fold_token *token) {
    return (const fold_convention_set *)g->conventions.sets + (token->conventions - 1);
}

static bool reserve_text(fold_graph *g, size_t len) {
    if (g->status != FOLD_OK) {
        return false;
    }
    if (len <= g->text_capacity - g->text_len && len <= UINT32_MAX - g->text_len) {
        return true;
    }
    char *text = grow(g, g->text, g->space->text, &g->text_capacity, g->text_len, len, 1, 1);
    g->text = text != NULL ? text : g->text;
    return text != NULL;
}

static bool append(fold_graph *g, const char *text, size_t len) {
    if (!reserve_text(g, len)) {
        return false;
    }
    memcpy(g->text + g->text_len, text, len);
    g->text_len += len;
    return true;
}

static bool append_token(fold_graph *g, const fold_token *token) {
    return reserve_text(g, token->text_len) && append(g, g->text + token->text, token->text_len);
}

/* Whether one token can stand for both: their styles may differ in one script only, or the sum would also allow
 * pairs that neither has. */
static bool styles_combine(const fold_edge_styles *a, const fold_edge_styles *b) {
    uint64_t different = 0;
    for (size_t i = 0; i < FOLD_STYLE_WORDS; i++) {
        uint64_t bits = a->bits[i] ^ b->bits[i];
        if (bits != 0) {
            if (different != 0) {
                return false;
            }
            different = bits;
        }
    }
    different |= different >> 1;
    different |= different >> 2;
    different |= different >> 4;
    different &= UINT64_C(0x0101010101010101);
    return (different & (different - 1u)) == 0u;
}

static bool allows_all(const fold_edge_styles *styles, const fold_edge_styles *of) {
    uint64_t extra = 0;
    for (size_t i = 0; i < FOLD_STYLE_WORDS; i++) {
        extra |= of->bits[i] & ~styles->bits[i];
    }
    return extra == 0;
}

/* Whether an edge can stand for a token with the same letters. A step of a reading can stand for a joined word, but it
 * must not gain a style that only the joined word has: with it, the step would fit readings it is no part of. */
static bool stands_for(uint32_t known_kind, const fold_edge_styles *known, uint32_t kind,
                       const fold_edge_styles *styles) {
    bool known_joined = (known_kind & FOLD_TOKEN_JOINED) != 0u;
    bool token_joined = (kind & FOLD_TOKEN_JOINED) != 0u;
    if (known_joined == token_joined) {
        return styles_combine(known, styles);
    }
    return known_joined ? allows_all(styles, known) : allows_all(known, styles);
}

/* Let one key stand for another too, if no reading gains by it. */
bool fold_internal_merge_key_styles(uint32_t key_kind, fold_style_set *key, uint32_t kind,
                                    const fold_style_set *styles) {
    fold_edge_styles known;
    fold_edge_styles other;
    memcpy(known.bits, key->bits, sizeof known.bits);
    memcpy(other.bits, styles->bits, sizeof other.bits);
    if (!stands_for(key_kind, &known, kind, &other)) {
        return false;
    }
    for (size_t i = 0; i < FOLD_STYLE_WORDS; i++) {
        key->bits[i] |= styles->bits[i];
    }
    return true;
}

/* The conventions of both. A fold that is primary needs none. */
static void merge_conventions(fold_graph *g, fold_token *known, const fold_token *token) {
    if ((known->kind & FOLD_TOKEN_FOLD) != 0u || known->conventions == token->conventions) {
        return;
    }
    if ((token->kind & FOLD_TOKEN_FOLD) != 0u || known->conventions == 0 || token->conventions == 0) {
        known->conventions = (token->kind & FOLD_TOKEN_FOLD) != 0u ? token->conventions : 0;
        return;
    }
    fold_convention_set both = *conventions_of(g, known);
    fold_internal_conventions_join(&both, conventions_of(g, token));
    known->conventions = convention_index(g, &both);
}

/* Find an edge that says the same, and let it stand for this one too. Returns the node after it, or 0. A token that
 * is a step of a reading is not marked as joined, whichever came first. */
static uint32_t merge_edge(fold_graph *g, uint32_t from, uint32_t to, const fold_token *token) {
    for (uint32_t i = g->nodes[from].first_edge; i != 0; i = g->edges[i - 1].next) {
        fold_graph_edge *edge = &g->edges[i - 1];
        fold_token *known = &edge->token;
        bool same_end = to != 0 ? known->to == to : g->nodes[known->to].inner;
        if (!same_end || known->kind == 0 || known->text_len != token->text_len || known->begin != token->begin ||
            known->end != token->end ||
            (token->text_len > 0 && memcmp(g->text + known->text, g->text + token->text, token->text_len) != 0) ||
            !stands_for(known->kind, &edge->styles, token->kind, &g->styles)) {
            continue;
        }
        merge_conventions(g, known, token);
        uint32_t joined = known->kind & token->kind & FOLD_TOKEN_JOINED;
        known->kind = ((known->kind | token->kind) & ~FOLD_TOKEN_JOINED) | joined;
        for (size_t j = 0; j < FOLD_STYLE_WORDS; j++) {
            edge->styles.bits[j] |= g->styles.bits[j];
        }
        return known->to;
    }
    return 0;
}

/* Whether a token kept the characters of a script written without spaces. Those are searched one by one. */
bool fold_internal_is_as_written(const fold_graph *g, const fold_token *token) {
    uint32_t cp = 0;
    (void)fold_internal_decode_utf8(g->text, (size_t)token->text + token->text_len, token->text, &cp);
    return cp >= 0x80u && fold_internal_is_unspaced(g->tables, cp);
}

/* Add the text from text_begin to the end of g->text as an edge, and return the node after it. With no node to end
 * at, it ends at one of its own, which another spelling that begins alike may share. */
static uint32_t add_edge(fold_graph *g, uint32_t from, uint32_t to, size_t text_begin, uint32_t begin, uint32_t end,
                         uint32_t next_cut, uint32_t kind, const fold_convention_set *used) {
    if (g->status != FOLD_OK) {
        return from;
    }
    fold_token token = {
        .text = (uint32_t)text_begin,
        .text_len = (uint32_t)(g->text_len - text_begin),
        .begin = begin,
        .end = end,
        .from = from,
        .kind = kind,
    };
    /* Syllables and their join usually carry the same conventions. Pool numbers survive growth. */
    if (g->last_set != 0 &&
        memcmp((const fold_convention_set *)g->conventions.sets + g->last_set - 1, used, sizeof *used) == 0) {
        token.conventions = g->last_set;
    } else {
        token.conventions = convention_index(g, used);
        g->last_set = token.conventions;
    }
    if ((kind & FOLD_TOKEN_SURFACE) != 0u && fold_internal_is_as_written(g, &token)) {
        token.kind |= FOLD_TOKEN_CHARACTER;
    }
    /* A Thai repetition mark must inherit the spelling of the word on its own incoming path. */
    if (to == 0 && !g->own_nodes && next_cut > g->nodes[from].cut &&
        (next_cut >= g->len || g->cps[next_cut] != 0x0E46u)) {
        to = fold_internal_graph_cut(g, next_cut);
    }
    uint32_t known = merge_edge(g, from, to, &token);
    if (known != 0) {
        g->text_len = text_begin;
        return known;
    }
    token.to = to;
    if (to == 0) {
        token.to = fold_internal_graph_node(g, next_cut, g->nodes[from].rank);
        g->nodes[token.to].inner = true;
    }
    if (g->status != FOLD_OK ||
        ((g->edge_count == g->edge_capacity || g->edge_count == UINT32_MAX) && !grow_edges(g, 1))) {
        return from;
    }
    g->edges[g->edge_count++] = (fold_graph_edge){.token = token, .styles = g->styles};
    fold_graph_node *node = &g->nodes[from];
    if (node->first_edge == 0) {
        node->first_edge = (uint32_t)g->edge_count;
    } else {
        g->edges[node->last_edge - 1].next = (uint32_t)g->edge_count;
    }
    node->last_edge = (uint32_t)g->edge_count;
    if (g->nodes[token.to].first_into == 0) {
        g->nodes[token.to].first_into = (uint32_t)g->edge_count;
    }
    return token.to;
}

/* Where a word of the output begins in the source: at its first letter, or before it at letters that are not heard,
 * which the space in front of the word knows of. */
static uint32_t word_begin(const fold_graph *g, const fold_out *out, fold_out_mark mark, const fold_text_word *word) {
    const uint32_t *source = out->src_index + mark.index;
    uint32_t begin = UINT32_MAX;
    for (size_t i = word->index_begin; i < word->index_end; i++) {
        begin = source[i] < begin ? source[i] : begin;
    }
    const char *text = out->text + mark.text + word->begin;
    size_t before = 1;
    while (before <= word->index_begin && *(text - before) == '\'') {
        before++;
    }
    if (before <= word->index_begin && *(text - before) == ' ') {
        uint32_t silent = source[word->index_begin - before];
        while (silent < begin && fold_internal_is_separator(g->cps[silent])) {
            silent++;
        }
        begin = silent < begin ? silent : begin;
    }
    return begin;
}

/* Whether a break was written between two words of the output. The space that divides a script without spaces from its
 * neighbor was not, and neither was one that a letter after it stands for, as in the article of al kitab. */
static bool has_break(const fold_graph *g, const fold_out *out, fold_out_mark mark, const fold_text_word *before,
                      const fold_text_word *word) {
    const char *text = out->text + mark.text;
    const uint32_t *source = out->src_index + mark.index;
    uint32_t last = source[before->index_end - 1u];
    bool spaces = false;
    size_t index = before->index_end;
    for (size_t pos = before->end; pos < word->begin && g->is_literal;) {
        uint32_t cp = 0;
        pos += fold_internal_decode_utf8(text, word->begin, pos, &cp);
        if (cp != ' ' && fold_internal_is_break(g->tables, cp)) {
            return true;
        }
        uint32_t from = source[index++];
        spaces = spaces || (cp == ' ' && (from == last || fold_internal_is_break(g->tables, g->cps[from])));
    }
    return spaces && !fold_internal_is_unspaced_letter(g->tables, g->cps[last]) &&
           !fold_internal_is_unspaced_letter(g->tables, g->cps[source[word->index_begin]]);
}

/* Whether the mark after the letter at last is a typed geresh that this spelling reads, as ג' does for j. */
static bool ends_in_geresh(const fold_graph *g, const char *text, size_t len, uint32_t last) {
    fold_abjad_char letter;
    if (!fold_internal_takes_geresh(g->tables, g->cps[last], g->cps[last + 1u])) {
        return false;
    }
    (void)fold_internal_abjad_char(g->tables, g->cps[last], &letter);
    fold_str_view sound = fold_pool_view(g->tables, letter.geresh);
    return sound.len <= len && memcmp(text + len - sound.len, sound.data, sound.len) == 0 &&
           !fold_internal_after_quote(g->tables, g->cps, last);
}

/* A word ends where the next begins, without the separators between them. */
static uint32_t word_end(const fold_graph *g, const fold_out *out, fold_out_mark mark, const fold_text_word *word,
                         uint32_t begin, uint32_t limit) {
    const uint32_t *source = out->src_index + mark.index;
    uint32_t last = begin;
    for (size_t i = word->index_begin; i < word->index_end; i++) {
        last = source[i] > last ? source[i] : last;
    }
    const char *text = out->text + mark.text + word->begin;
    if (last + 1u < limit && ends_in_geresh(g, text, word->end - word->begin, last)) {
        ++last;
    }
    uint32_t end = limit;
    while (end > last + 1u && fold_internal_is_separator(g->cps[end - 1u])) {
        end--;
    }
    return end > last ? end : last + 1u;
}

/* The words found so far whose spelling without a break is a token too. */
typedef struct joined_words {
    size_t first; /* Offset of the first word in the output, or SIZE_MAX. */
    uint32_t from;
    uint32_t begin;
    uint32_t kind;
    size_t count;
} joined_words;

static void add_joined(fold_graph *g, const fold_out *out, const joined_words *words, size_t text_end, uint32_t to,
                       uint32_t end) {
    if (!g->joins || words->count < 2 || g->status != FOLD_OK) {
        return;
    }
    size_t text_begin = g->text_len;
    fold_text_scan scan = {.text = out->text + words->first, .len = text_end - words->first};
    fold_text_word word;
    while (fold_internal_next_word(g->tables, &scan, &word) &&
           append(g, scan.text + word.begin, word.end - word.begin)) {
    }
    (void)add_edge(g, words->from, to, text_begin, words->begin, end, end, words->kind | FOLD_TOKEN_JOINED,
                   &out->conventions);
}

/* Whether an apostrophe was written between two words, also one that begins a syllable. */
static bool has_apostrophe(const char *text, const fold_text_word *before, const fold_text_word *word) {
    return word->begin > before->end && memchr(text + before->end, '\'', word->begin - before->end) != NULL;
}

/* Whether a word kept the characters of a script written without spaces. No join takes it. */
static bool is_kept(const fold_graph *g, const char *text, const fold_text_word *word) {
    uint32_t cp = 0;
    (void)fold_internal_decode_utf8(text, word->end, word->begin, &cp);
    return cp >= 0x80u && fold_internal_is_unspaced(g->tables, cp);
}

/* Add the words written to out since mark, read from source begin up to end, as one way from a node to another. Returns
 * whether there was a word. joined also adds all of them up to a written space or a character without a reading as one
 * token, and those on each side of an apostrophe. */
bool fold_internal_graph_words(fold_graph *g, const fold_out *out, fold_out_mark mark, uint32_t from, uint32_t to,
                               uint32_t begin, uint32_t end, uint32_t kind, bool joined) {
    if (g->status != FOLD_OK || out->status != FOLD_OK) {
        return false;
    }
    if (out->len == mark.text) {
        return false;
    }
    fold_text_scan scan = {.text = out->text + mark.text, .len = out->len - mark.text};
    fold_text_word word;
    bool more = fold_internal_next_word(g->tables, &scan, &word);
    if (!more) {
        return false;
    }
    uint32_t first = word_begin(g, out, mark, &word);
    while (begin < first && fold_internal_is_separator(g->cps[begin])) {
        begin++;
    }
    uint32_t at = from;
    uint32_t word_from = begin;
    joined_words all = {.first = mark.text + word.begin, .from = from, .begin = begin, .kind = kind};
    joined_words side = all; /* The words since the last apostrophe. */
    joined_words elided = {0};
    while (more) {
        fold_text_word next;
        more = fold_internal_next_word(g->tables, &scan, &next);
        uint32_t next_from = more ? word_begin(g, out, mark, &next) : end;
        next_from = next_from > word_from ? next_from : word_from;
        uint32_t word_to = word_end(g, out, mark, &word, word_from, next_from);
        size_t text_begin = g->text_len;
        if (!append(g, scan.text + word.begin, word.end - word.begin)) {
            return true;
        }
        uint32_t after =
            add_edge(g, at, more ? 0u : to, text_begin, word_from, word_to, next_from, kind, &out->conventions);
        if (elided.count == 0) {
            elided = (joined_words){.first = mark.text + word.begin, .from = at, .begin = word_from, .kind = kind};
        }
        elided.count++;
        all.count++;
        side.count++;
        if (!word.elided) {
            add_joined(g, out, &elided, mark.text + word.end, after, word_to);
            elided.count = 0;
        }
        /* The space before a repetition sign is written, and no join crosses it. */
        bool ends = !more || (next_from > word_to && g->cps[next_from - 1u] == ' ') ||
                    (joined && (is_kept(g, scan.text, &word) || is_kept(g, scan.text, &next)));
        if (joined && (ends || has_apostrophe(scan.text, &word, &next))) {
            if (ends && word_to - all.begin <= FOLD_MAX_JOINED_RUN) {
                add_joined(g, out, &all, mark.text + word.end, after, word_to);
            }
            if ((!ends || side.count < all.count) && word_to - side.begin <= FOLD_MAX_JOINED_RUN) {
                add_joined(g, out, &side, mark.text + word.end, after, word_to);
            }
            side = (joined_words){.first = mark.text + next.begin, .from = after, .begin = next_from, .kind = kind};
            all = ends ? side : all;
        }
        if (more && has_break(g, out, mark, &word, &next)) {
            g->nodes[after].after_break = true;
        }
        at = after;
        word_from = next_from;
        word = next;
    }
    return true;
}

/* Record that this text can also be read as nothing at all. */
void fold_internal_graph_silence(fold_graph *g, uint32_t from, uint32_t to, uint32_t begin, uint32_t end) {
    fold_convention_set none = {0};
    (void)add_edge(g, from, to, g->text_len, begin, end, end, g->kind | FOLD_TOKEN_SILENT, &none);
}

/* Let every edge since first_edge that ends at node go on to the node to, with a suffix that has no break before it. */
void fold_internal_graph_glue(fold_graph *g, size_t first_edge, uint32_t node, uint32_t to, char suffix, uint32_t end) {
    size_t count = g->edge_count;
    size_t into = g->nodes[node].first_into;
    for (size_t i = into > first_edge ? into - 1u : first_edge; i < count && g->status == FOLD_OK; i++) {
        fold_token token = g->edges[i].token;
        if (token.to != node || token.kind == 0) {
            continue;
        }
        size_t text_begin = g->text_len;
        if (!append_token(g, &token) || !append(g, &suffix, 1)) {
            return;
        }
        fold_convention_set used = {0};
        if (token.conventions != 0) {
            used = *conventions_of(g, &token);
        }
        (void)add_edge(g, token.from, to, text_begin, token.begin, end, end, token.kind, &used);
        g->edges[i].token.kind = 0; /* The edge without the suffix leads nowhere. */
    }
}

enum {
    MAX_JOIN_STEPS = FOLD_MAX_JOINED_RUN,
    MAX_JOIN_TRIES = FOLD_MAX_COMBINATIONS * MAX_JOIN_STEPS,
};

typedef struct join_start {
    uint32_t node;
    size_t spelled;
} join_start;

typedef struct join_walk {
    fold_graph *g;
    uint32_t to;
    uint32_t path[MAX_JOIN_STEPS]; /* Edges, counted from one. */
    join_start starts[MAX_JOIN_STEPS]; /* Where joined words begin. */
    size_t start_count;
    size_t edge_limit;
    size_t added;
    size_t tried;
    const fold_convention_set *allowed; /* What the reading that the ways belong to can use. */
    fold_str_view spelling; /* Of the one way to follow, or empty for every way. */
    const fold_unit *units; /* The letters of the run that has this spelling. */
    size_t unit_count;
    bool is_short; /* The stretch just followed is short enough for every way. */
} join_walk;

/* Whether the letters between two source positions are few enough to join in every reading. */
static bool is_short_stretch(const join_walk *w, uint32_t begin, uint32_t end) {
    size_t letters = 0;
    for (size_t i = 0; i < w->unit_count; i++) {
        letters += w->units[i].src >= begin && w->units[i].src < end ? 1u : 0u;
    }
    return letters <= FOLD_MAX_JOINED_CHOICES;
}

/* Join the words of a way that all of them stand on, without the conventions that only other readings of them use. */
static void add_joined_path(join_walk *w, size_t steps, const fold_edge_styles *styles) {
    fold_graph *g = w->g;
    if (steps > 0 && w->spelling.len > 0 &&
        is_short_stretch(w, g->edges[w->path[0] - 1].token.begin, g->edges[w->path[steps - 1] - 1].token.end)) {
        w->is_short = true;
        return;
    }
    if (steps < 2) {
        return;
    }
    size_t text_begin = g->text_len;
    fold_convention_set used = {0};
    for (size_t i = 0; i < steps; i++) {
        const fold_token token = g->edges[w->path[i] - 1].token;
        if (token.conventions != 0) {
            fold_internal_conventions_join(&used, conventions_of(g, &token));
        }
        if (!append_token(g, &token)) {
            return;
        }
    }
    if (g->text_len == text_begin) {
        return; /* Silent letters alone, as in a long vowel mark on its own. */
    }
    for (size_t i = 0; i < sizeof used.bits / sizeof used.bits[0]; i++) {
        used.bits[i] &= w->allowed->bits[i];
    }
    const fold_token begin = g->edges[w->path[0] - 1].token;
    const fold_token end = g->edges[w->path[steps - 1] - 1].token;
    fold_edge_styles kept = g->styles;
    g->styles = *styles;
    (void)add_edge(g, begin.from, end.to, text_begin, begin.begin, end.end, end.end, g->kind | FOLD_TOKEN_JOINED,
                   &used);
    g->styles = kept;
    w->added++;
}

/* A zero byte leaves its script without a possible spelling. */
static bool has_empty_field(uint64_t word) {
    return ((word - UINT64_C(0x0101010101010101)) & ~word & UINT64_C(0x8080808080808080)) != 0;
}

bool fold_styles_agree(fold_style_set styles) {
    for (size_t i = 0; i < FOLD_STYLE_WORDS; i++) {
        if (has_empty_field(styles.bits[i])) {
            return false;
        }
    }
    return true;
}

static bool intersect_edge(const fold_edge_styles *a, const fold_edge_styles *b, fold_edge_styles *out) {
    for (size_t i = 0; i < FOLD_STYLE_WORDS; i++) {
        out->bits[i] = a->bits[i] & b->bits[i];
        if (has_empty_field(out->bits[i])) {
            return false;
        }
    }
    return true;
}

/* Whether some reading has both. */
bool fold_internal_edges_agree(const fold_edge_styles *a, const fold_edge_styles *b) {
    fold_edge_styles both;
    return intersect_edge(a, b, &both);
}

/* No join crosses a written space or a character kept as it is. The words after it are joined on their own. */
static void begin_after(join_walk *w, uint32_t node, size_t spelled) {
    size_t i = 0;
    while (i < w->start_count && w->starts[i].node != node) {
        i++;
    }
    if (node == w->to || i < w->start_count) {
        return;
    }
    if (i == MAX_JOIN_STEPS) {
        w->g->complete = false;
        return;
    }
    w->starts[w->start_count++] = (join_start){.node = node, .spelled = spelled};
}

/* Whether the way to follow goes on with a token. Moves spelled past it. */
static bool spells_token(const join_walk *w, const fold_token *token, size_t *spelled) {
    fold_str_view spelling = w->spelling;
    size_t at = *spelled;
    while (at < spelling.len && (spelling.data[at] == ' ' || spelling.data[at] == '\'')) {
        at++;
    }
    *spelled = at + token->text_len;
    return spelling.len == 0 || token->text_len == 0 ||
           (token->text_len <= spelling.len - at &&
            memcmp(spelling.data + at, w->g->text + token->text, token->text_len) == 0);
}

/* Follow the ways on from a node after the words of the path so far. Returns whether one of them ends. */
static bool walk_paths(join_walk *w, uint32_t node, size_t steps, size_t spelled, const fold_edge_styles *styles) {
    const fold_graph *g = w->g;
    uint32_t cut = g->nodes[node].cut;
    bool past_first = steps > 0 && cut > g->edges[w->path[0] - 1].token.begin;
    if (node == w->to || (past_first && g->cps[cut - 1u] == ' ')) {
        add_joined_path(w, steps, styles);
        begin_after(w, node, spelled);
        return true;
    }
    bool ends = false;
    for (uint32_t i = g->nodes[node].first_edge; i != 0 && i <= w->edge_limit; i = g->edges[i - 1].next) {
        const fold_token token = g->edges[i - 1].token;
        fold_edge_styles both;
        size_t next = spelled;
        if (g->status != FOLD_OK || (token.kind & (FOLD_TOKEN_FOLD | FOLD_TOKEN_READING)) == 0u ||
            (token.kind & FOLD_TOKEN_JOINED) != 0u || !intersect_edge(styles, &g->edges[i - 1].styles, &both) ||
            !spells_token(w, &token, &next)) {
            continue;
        }
        if (fold_internal_is_as_written(g, &token)) {
            add_joined_path(w, steps, &both);
            begin_after(w, token.to, next);
            ends = true;
        } else if (w->added >= FOLD_MAX_COMBINATIONS || steps >= MAX_JOIN_STEPS || w->tried >= MAX_JOIN_TRIES) {
            w->g->complete = false;
            return true;
        } else if (token.end - (steps > 0 ? g->edges[w->path[0] - 1].token.begin : token.begin) <=
                   FOLD_MAX_JOINED_RUN) {
            w->path[steps] = i;
            w->tried++;
            ends = walk_paths(w, token.to, steps + 1, next, &both) || ends;
        }
        if (ends && w->spelling.len > 0) {
            break;
        }
    }
    return ends;
}

static void join_ways(join_walk *w, uint32_t from, uint32_t to, const fold_convention_set *allowed) {
    fold_graph *g = w->g;
    w->to = to;
    w->starts[0] = (join_start){.node = from};
    w->start_count = 1;
    w->edge_limit = g->edge_count;
    w->added = 0;
    w->tried = 0;
    w->allowed = allowed;
    fold_str_view spelling = w->spelling;
    for (size_t i = 0; i < w->start_count && g->status == FOLD_OK; i++) {
        w->is_short = false;
        (void)walk_paths(w, w->starts[i].node, 0, w->starts[i].spelled, &g->styles);
        if (w->is_short) {
            w->spelling = (fold_str_view){0};
            (void)walk_paths(w, w->starts[i].node, 0, 0, &g->styles);
            w->spelling = spelling;
        }
    }
}

/* Join the words on the ways from one node to another in the reading of g->styles, which can use the conventions in
 * allowed. Takes every way, for short stretches as the ways multiply. */
void fold_internal_graph_join(fold_graph *g, uint32_t from, uint32_t to, const fold_convention_set *allowed) {
    if (g->joins) {
        join_walk walk; /* Only the used part of its lists is ever written. */
        walk.g = g;
        walk.spelling = (fold_str_view){0};
        join_ways(&walk, from, to, allowed);
    }
}

/* Join the words of the run being read, which has these letters. A stretch of it is joined in every way if it is
 * short, and otherwise in the way with this spelling of the run. */
void fold_internal_graph_join_run(fold_graph *g, const fold_convention_set *allowed, fold_str_view spelling,
                                  const fold_unit *units, size_t unit_count) {
    if (g->joins) {
        join_walk walk; /* Only the used part of its lists is ever written. */
        walk.g = g;
        walk.spelling = spelling;
        walk.units = units;
        walk.unit_count = unit_count;
        join_ways(&walk, g->run_from, g->run_to, allowed);
    }
}
