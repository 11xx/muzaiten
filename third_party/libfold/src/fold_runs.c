#include "fold_internal.h"

/* Readings of one text differ in a few runs of letters. A run read once, one way, is copied into every other reading
 * that reads it the same way, so the cost of many readings is close to that of copying them. */

enum {
    RUNS_FIRST_CAPACITY = 8,
    RUNS_FIRST_TEXT = 64,
};

/* Offsets are into the store's bytes, which hold the choices the run took and then its text, and into its index. */
struct fold_run {
    fold_convention_set conventions;
    uint32_t end; /* Source position after the run. */
    uint32_t next; /* The next run that starts at the same position, plus one. */
    uint32_t bytes;
    uint32_t choices_len;
    uint32_t text_len;
    uint32_t index;
    uint32_t index_len;
    uint8_t style;
    uint8_t plan;
    uint8_t word_start;
    bool japanese;
    char preceding;
};

void fold_internal_runs_init(fold_runs *runs, const fold_allocator *alloc, size_t text_len) {
    *runs = (fold_runs){.alloc = alloc, .text_len = text_len};
}

void fold_internal_runs_deinit(fold_runs *runs) {
    if (runs->alloc != NULL) {
        fold_internal_free(runs->alloc, runs->first, runs->text_len * sizeof(uint32_t), alignof(uint32_t));
        fold_internal_free(runs->alloc, runs->items, runs->capacity * sizeof(fold_run), alignof(fold_run));
        fold_internal_free(runs->alloc, runs->bytes, runs->bytes_capacity, 1);
        fold_internal_free(runs->alloc, runs->index, runs->index_capacity * sizeof(uint32_t), alignof(uint32_t));
    }
    *runs = (fold_runs){0};
}

/* Room for more elements, doubling. Returns the array, or NULL when memory runs out. */
static void *grow(const fold_allocator *alloc, void *data, size_t *capacity, size_t needed, size_t first, size_t size,
                  size_t align) {
    size_t next = *capacity > 0 ? *capacity : first;
    while (next < needed) {
        if (next > SIZE_MAX / 2 / size) {
            return NULL;
        }
        next *= 2;
    }
    void *grown = fold_internal_realloc(alloc, data, *capacity * size, next * size, align);
    if (grown != NULL) {
        *capacity = next;
    }
    return grown;
}

static bool reserve(fold_runs *runs, size_t bytes, size_t index) {
    if (runs->first == NULL) {
        runs->first = fold_internal_alloc(runs->alloc, runs->text_len * sizeof(uint32_t), alignof(uint32_t));
        if (runs->first == NULL) {
            return false;
        }
        memset(runs->first, 0, runs->text_len * sizeof(uint32_t));
    }
    if (runs->count == runs->capacity) {
        fold_run *items = grow(runs->alloc, runs->items, &runs->capacity, runs->count + 1u, RUNS_FIRST_CAPACITY,
                               sizeof(fold_run), alignof(fold_run));
        if (items == NULL) {
            return false;
        }
        runs->items = items;
    }
    if (bytes > runs->bytes_capacity - runs->bytes_len) {
        char *grown =
            grow(runs->alloc, runs->bytes, &runs->bytes_capacity, runs->bytes_len + bytes, RUNS_FIRST_TEXT, 1, 1);
        if (grown == NULL) {
            return false;
        }
        runs->bytes = grown;
    }
    if (index > runs->index_capacity - runs->index_len) {
        uint32_t *grown = grow(runs->alloc, runs->index, &runs->index_capacity, runs->index_len + index,
                               RUNS_FIRST_TEXT, sizeof(uint32_t), alignof(uint32_t));
        if (grown == NULL) {
            return false;
        }
        runs->index = grown;
    }
    return true;
}

/* Binary choices use the variant bits directly. Other plans have a table of choices. */
static uint8_t run_choice(const fold_run_key *key, size_t column) {
    return key->word_start != 0 ? (uint8_t)((key->variant >> column) & 1u)
                                : fold_internal_plan_choice_at(key->plan, key->variant, column);
}

static bool same_choices(const fold_runs *runs, const fold_run *run, const fold_run_key *key) {
    for (size_t i = 0; i < run->choices_len; i++) {
        uint8_t chosen = run_choice(key, key->plan->cursor + i);
        if ((uint8_t)runs->bytes[run->bytes + i] != chosen) {
            return false;
        }
    }
    return true;
}

bool fold_internal_runs_copy(const fold_runs *runs, const fold_run_key *key, fold_out *out, size_t *end) {
    fold_plan_kind plan = key->plan != NULL ? key->plan->kind : FOLD_PLAN_NONE;
    for (uint32_t at = runs->first != NULL ? runs->first[key->begin] : 0u; at != 0u;) {
        const fold_run *run = &runs->items[at - 1u];
        at = run->next;
        if ((int)run->style != key->style || run->japanese != key->japanese || run->plan != (uint8_t)plan ||
            run->word_start != key->word_start || run->preceding != key->preceding || !same_choices(runs, run, key)) {
            continue;
        }
        const char *text = run->text_len > 0 ? runs->bytes + run->bytes + run->choices_len : NULL;
        const uint32_t *index = run->index_len > 0 ? runs->index + run->index : NULL;
        fold_internal_out_copy(out, text, run->text_len, index, run->index_len);
        fold_internal_conventions_join(&out->conventions, &run->conventions);
        if (key->plan != NULL) {
            key->plan->cursor += run->choices_len;
        }
        *end = run->end;
        return true;
    }
    return false;
}

/* key holds the state from before the run: its plan has since moved past the choices the run took. False means that
 * memory ran out. That fails the call, so that whether a call succeeds never depends on what else fitted. */
bool fold_internal_runs_add(fold_runs *runs, const fold_run_key *key, size_t choices_len, const fold_out *out,
                            size_t text, size_t index, size_t end) {
    size_t text_len = out->len - text;
    size_t index_len = out->idx_len - index;
    size_t used = runs->bytes_len > runs->index_len ? runs->bytes_len : runs->index_len;
    if (end >= UINT32_MAX || runs->count >= UINT32_MAX - 1u || used > UINT32_MAX / 2u || text_len > UINT32_MAX / 4u ||
        choices_len > UINT32_MAX / 4u) {
        return true; /* Too large to store. The run is read again next time. */
    }
    if (!reserve(runs, text_len + choices_len, index_len)) {
        return false;
    }
    runs->items[runs->count++] = (fold_run){
        .conventions = out->conventions,
        .end = (uint32_t)end,
        .next = runs->first[key->begin],
        .bytes = (uint32_t)runs->bytes_len,
        .choices_len = (uint32_t)choices_len,
        .text_len = (uint32_t)text_len,
        .index = (uint32_t)runs->index_len,
        .index_len = (uint32_t)index_len,
        .style = (uint8_t)key->style,
        .plan = (uint8_t)(key->plan != NULL ? key->plan->kind : FOLD_PLAN_NONE),
        .japanese = key->japanese,
        .preceding = key->preceding,
        .word_start = key->word_start,
    };
    runs->first[key->begin] = (uint32_t)runs->count;
    for (size_t i = 0; i < choices_len; i++) {
        size_t column = key->plan->cursor - choices_len + i;
        runs->bytes[runs->bytes_len++] = (char)run_choice(key, column);
    }
    if (text_len > 0) {
        memcpy(runs->bytes + runs->bytes_len, out->text + text, text_len);
        runs->bytes_len += text_len;
    }
    if (index_len > 0) {
        memcpy(runs->index + runs->index_len, out->src_index + index, index_len * sizeof(uint32_t));
        runs->index_len += index_len;
    }
    return true;
}
