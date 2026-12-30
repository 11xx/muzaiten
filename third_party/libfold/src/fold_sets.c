#include "fold_internal.h"

enum {
    FEW_SETS = 16, /* A list this short is looked through without a hash. */
    FIRST_SETS = 4,
    FIRST_SLOTS = 64,
};

/* The first slot to try for a set. Sizes are whole numbers of 64-bit words. */
static size_t hash_set(const unsigned char *set, size_t size) {
    uint64_t hash = 0;
    for (size_t at = 0; at < size; at += sizeof hash) {
        uint64_t word;
        memcpy(&word, set + at, sizeof word);
        hash = (hash ^ word) * UINT64_C(0x9E3779B97F4A7C15);
        hash ^= hash >> 32;
    }
    return (size_t)hash;
}

void fold_internal_free_slots(const fold_allocator *alloc, fold_set_pool *pool) {
    fold_internal_free(alloc, pool->slots, pool->slot_capacity * sizeof *pool->slots, alignof(uint32_t));
    pool->slots = NULL;
    pool->slot_capacity = 0;
}

/* Keep at least half of the slots free with one more set. */
static fold_status grow_slots(const fold_allocator *alloc, fold_set_pool *pool, size_t size) {
    if (pool->count < pool->slot_capacity / 2) {
        return FOLD_OK;
    }
    size_t capacity = pool->slot_capacity == 0 ? FIRST_SLOTS : pool->slot_capacity;
    while (capacity / 2 <= pool->count) {
        if (capacity > SIZE_MAX / 2 / sizeof *pool->slots) {
            return FOLD_CAPACITY;
        }
        capacity *= 2;
    }
    uint32_t *slots = fold_internal_alloc(alloc, capacity * sizeof *slots, alignof(uint32_t));
    if (slots == NULL) {
        return FOLD_NO_MEMORY;
    }
    memset(slots, 0, capacity * sizeof *slots);
    for (size_t i = 0; i < pool->count; i++) {
        size_t slot = hash_set((const unsigned char *)pool->sets + i * size, size) & (capacity - 1);
        while (slots[slot] != 0) {
            slot = (slot + 1) & (capacity - 1);
        }
        slots[slot] = (uint32_t)i + 1u;
    }
    fold_internal_free_slots(alloc, pool);
    pool->slots = slots;
    pool->slot_capacity = capacity;
    return FOLD_OK;
}

static fold_status append_set(const fold_allocator *alloc, fold_set_pool *pool, const void *set, size_t size) {
    if (pool->count == pool->capacity) {
        size_t capacity = pool->capacity == 0 ? FIRST_SETS : 2 * pool->capacity;
        if (capacity <= pool->capacity || capacity > SIZE_MAX / size || capacity > UINT32_MAX) {
            return FOLD_CAPACITY;
        }
        void *sets =
            fold_internal_realloc(alloc, pool->sets, pool->capacity * size, capacity * size, alignof(uint64_t));
        if (sets == NULL) {
            return FOLD_NO_MEMORY;
        }
        pool->sets = sets;
        pool->capacity = capacity;
    }
    memcpy((unsigned char *)pool->sets + pool->count * size, set, size);
    pool->count++;
    return FOLD_OK;
}

/* The number of a set, which is added if it is new. */
fold_status fold_internal_put_set(const fold_allocator *alloc, fold_set_pool *pool, const void *set, size_t size,
                                  uint32_t *number) {
    const unsigned char *sets = pool->sets;
    size_t slot = 0;
    if (pool->count < FEW_SETS) {
        for (size_t i = pool->count; i > 0; i--) {
            if (memcmp(sets + (i - 1) * size, set, size) == 0) {
                *number = (uint32_t)i;
                return FOLD_OK;
            }
        }
    } else {
        fold_status st = grow_slots(alloc, pool, size);
        if (st != FOLD_OK) {
            return st;
        }
        slot = hash_set(set, size) & (pool->slot_capacity - 1);
        while (pool->slots[slot] != 0) {
            uint32_t known = pool->slots[slot];
            if (memcmp(sets + (known - 1u) * size, set, size) == 0) {
                *number = known;
                return FOLD_OK;
            }
            slot = (slot + 1) & (pool->slot_capacity - 1);
        }
    }
    fold_status st = append_set(alloc, pool, set, size);
    if (st == FOLD_OK) {
        *number = (uint32_t)pool->count;
        if (pool->slots != NULL) {
            pool->slots[slot] = *number;
        }
    }
    return st;
}

/* The number of a style set, or 0 for the one that allows every style, which needs no storage. */
fold_status fold_internal_put_styles(const fold_allocator *alloc, fold_set_pool *pool, const fold_style_set *set,
                                     uint32_t *number) {
    uint64_t common = UINT64_MAX;
    for (size_t i = 0; i < FOLD_STYLE_WORDS; i++) {
        common &= set->bits[i];
    }
    *number = 0;
    return common == UINT64_MAX ? FOLD_OK : fold_internal_put_set(alloc, pool, set, sizeof *set, number);
}
