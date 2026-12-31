#include "mzt_text.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Below this a sweep frees too little to be worth its walk over every row. */
enum { FIRST_SWEEP_BYTES = 4 * 1024 * 1024 };

typedef struct text_entry {
    uint32_t hash;
    uint32_t size;
    uint32_t marked;
    char bytes[]; /* four-byte aligned */
} text_entry;

struct mzt_text_pool {
    text_entry **slots; /* open addressing, a power of two, at most half full */
    size_t capacity;
    size_t count;
    size_t held;
    size_t sweep_at;
};

mzt_text_pool *mzt_text_pool_create(void) {
    mzt_text_pool *pool = calloc(1U, sizeof(*pool));
    if (pool != NULL) pool->sweep_at = FIRST_SWEEP_BYTES;
    return pool;
}

void mzt_text_pool_free(mzt_text_pool *pool) {
    if (pool == NULL) return;
    for (size_t i = 0U; i < pool->capacity; ++i) free(pool->slots[i]);
    free(pool->slots);
    free(pool);
}

static uint32_t hash_bytes(const void *bytes, size_t size) {
    const unsigned char *p = bytes;
    uint64_t h = UINT64_C(14695981039346656037) ^ size;
    while (size >= 8U) {
        uint64_t word;
        memcpy(&word, p, sizeof word);
        h = (h ^ word) * UINT64_C(0x9E3779B97F4A7C15);
        h ^= h >> 32U;
        p += 8U;
        size -= 8U;
    }
    while (size-- > 0U) h = (h ^ *p++) * UINT64_C(1099511628211);
    h ^= h >> 32U;
    return (uint32_t)(h ^ (h >> 15U));
}

/* The slot that holds these bytes, or the empty one where they belong. */
static text_entry **find_slot(text_entry **slots, size_t capacity, uint32_t hash,
                              const void *bytes, size_t size) {
    size_t i = hash & (capacity - 1U);
    while (slots[i] != NULL &&
           (slots[i]->hash != hash || slots[i]->size != size || memcmp(slots[i]->bytes, bytes, size) != 0))
        i = (i + 1U) & (capacity - 1U);
    return &slots[i];
}

static bool resize_slots(mzt_text_pool *pool, size_t capacity) {
    text_entry **slots = calloc(capacity, sizeof(*slots));
    if (slots == NULL) return false;
    for (size_t i = 0U; i < pool->capacity; ++i) {
        text_entry *e = pool->slots[i];
        if (e != NULL) *find_slot(slots, capacity, e->hash, e->bytes, e->size) = e;
    }
    free(pool->slots);
    pool->slots = slots;
    pool->capacity = capacity;
    return true;
}

const char *mzt_text_bytes(mzt_text_pool *pool, const void *bytes, size_t size) {
    if (pool == NULL || bytes == NULL || size == 0U || size >= UINT32_MAX) return NULL;
    if (pool->count * 2U >= pool->capacity &&
        !resize_slots(pool, pool->capacity == 0U ? 1024U : pool->capacity * 2U)) return NULL;
    const uint32_t hash = hash_bytes(bytes, size);
    text_entry **slot = find_slot(pool->slots, pool->capacity, hash, bytes, size);
    if (*slot != NULL) return (*slot)->bytes;
    text_entry *e = malloc(sizeof(*e) + size + 1U);
    if (e == NULL) return NULL;
    e->hash = hash;
    e->size = (uint32_t)size;
    e->marked = 0U;
    memcpy(e->bytes, bytes, size);
    e->bytes[size] = '\0';
    *slot = e;
    pool->count++;
    pool->held += sizeof(*e) + size + 1U;
    return e->bytes;
}

const char *mzt_text(mzt_text_pool *pool, const char *text) {
    const char *kept = text != NULL ? mzt_text_bytes(pool, text, strlen(text)) : NULL;
    return kept != NULL ? kept : "";
}

const char *mzt_textf(mzt_text_pool *pool, const char *format, ...) {
    char local[512];
    va_list args;
    va_start(args, format);
    const int size = vsnprintf(local, sizeof local, format, args);
    va_end(args);
    if (size <= 0) return "";
    if ((size_t)size < sizeof local) return mzt_text(pool, local);
    char *longer = malloc((size_t)size + 1U);
    if (longer == NULL) return "";
    va_start(args, format);
    (void)vsnprintf(longer, (size_t)size + 1U, format, args);
    va_end(args);
    const char *text = mzt_text(pool, longer);
    free(longer);
    return text;
}

size_t mzt_text_pool_size(const mzt_text_pool *pool) {
    return pool != NULL ? sizeof(*pool) + pool->capacity * sizeof(*pool->slots) + pool->held : 0U;
}

bool mzt_text_pool_due(const mzt_text_pool *pool) {
    return pool != NULL && pool->held >= pool->sweep_at;
}

void mzt_text_mark_bytes(mzt_text_pool *pool, const void *bytes, size_t size) {
    if (pool == NULL || pool->capacity == 0U || bytes == NULL || size == 0U) return;
    text_entry **slot = find_slot(pool->slots, pool->capacity, hash_bytes(bytes, size), bytes, size);
    if (*slot != NULL) (*slot)->marked = 1U;
}

void mzt_text_mark(mzt_text_pool *pool, const char *text) {
    if (text != NULL) mzt_text_mark_bytes(pool, text, strlen(text));
}

void mzt_text_sweep(mzt_text_pool *pool) {
    if (pool == NULL || pool->capacity == 0U) return;
    size_t kept = 0U;
    for (size_t i = 0U; i < pool->capacity; ++i) kept += pool->slots[i] != NULL && pool->slots[i]->marked != 0U;
    size_t capacity = 1024U;
    while (capacity < kept * 4U) capacity *= 2U;
    text_entry **slots = calloc(capacity, sizeof(*slots));
    for (size_t i = 0U; i < pool->capacity; ++i) {
        text_entry *e = pool->slots[i];
        if (e == NULL) continue;
        const bool keep = e->marked != 0U;
        e->marked = 0U;
        if (slots == NULL) continue;
        if (keep) {
            *find_slot(slots, capacity, e->hash, e->bytes, e->size) = e;
        } else {
            pool->held -= sizeof(*e) + e->size + 1U;
            free(e);
        }
    }
    if (slots != NULL) {
        free(pool->slots);
        pool->slots = slots;
        pool->capacity = capacity;
        pool->count = kept;
    }
    /* Without memory for a new table everything stays until the next sweep. */
    pool->sweep_at = pool->held * 2U > FIRST_SWEEP_BYTES ? pool->held * 2U : FIRST_SWEEP_BYTES;
}
