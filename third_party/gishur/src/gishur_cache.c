#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

#ifdef __FAST_MATH__
#error "gishur requires IEEE-754 floating-point arithmetic; disable -ffast-math"
#endif

#include "src/gishur_private.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static uint64_t mix_u64(uint64_t h, uint64_t v) {
    h ^= v;
    h ^= h >> 33U;
    h *= UINT64_C(0xff51afd7ed558ccd);
    return h;
}

static uint64_t cache_key_hash(const gishur_cache_key *key) {
    uint64_t h = SUHUSH_SYM(hash64_init)();
    h = mix_u64(h, key->id.value);
    h = mix_u64(h, key->decl_rev.value);
    h = mix_u64(h, key->env_rev.value);
    h = mix_u64(h, (uint64_t)key->max_w_bits | ((uint64_t)key->max_h_bits << 32U));
    h = mix_u64(h, (uint64_t)key->style_id | ((uint64_t)key->flags << 32U));
    h ^= h >> 33U;
    return h;
}

static bool cache_key_equal(const gishur_cache_key *a, const gishur_cache_key *b) {
    return a->id.value == b->id.value && a->decl_rev.value == b->decl_rev.value &&
           a->env_rev.value == b->env_rev.value && a->max_w_bits == b->max_w_bits && a->max_h_bits == b->max_h_bits &&
           a->style_id == b->style_id && a->flags == b->flags;
}

void gishur_internal_cache_init(struct gishur_cache *cache, gishur_cache_entry *entries, uint32_t capacity) {
    cache->entries = entries;
    cache->capacity = capacity;
    cache->count = 0U;
    cache->hits = 0U;
    cache->misses = 0U;
    cache->evictions = 0U;
    if (entries != NULL && capacity > 0U) {
        SUHUSH_SYM(zero)(entries, (size_t)capacity * sizeof *entries);
    }
}

void gishur_internal_cache_clear(struct gishur_cache *cache) {
    if (cache->entries != NULL && cache->capacity > 0U) {
        SUHUSH_SYM(zero)(cache->entries, (size_t)cache->capacity * sizeof *cache->entries);
    }
    cache->count = 0U;
}

bool gishur_internal_cache_lookup(struct gishur_cache *cache, const gishur_cache_key *key,
                                  gishur_paragraph_result *out_result) {
    if (cache->entries == NULL || cache->capacity == 0U) {
        cache->misses++;
        return false;
    }
    uint32_t slot = (uint32_t)(cache_key_hash(key) % (uint64_t)cache->capacity);
    const gishur_cache_entry *entry = &cache->entries[slot];
    if (entry->occupied && cache_key_equal(&entry->key, key)) {
        cache->hits++;
        SUHUSH_SYM(copy)(out_result, &entry->result, sizeof *out_result);
        return true;
    }
    cache->misses++;
    return false;
}

void gishur_internal_cache_store(struct gishur_cache *cache, const gishur_cache_key *key,
                                 const gishur_paragraph_result *result) {
    if (cache->entries == NULL || cache->capacity == 0U) {
        return;
    }
    uint32_t slot = (uint32_t)(cache_key_hash(key) % (uint64_t)cache->capacity);
    gishur_cache_entry *entry = &cache->entries[slot];
    if (entry->occupied) {
        if (!cache_key_equal(&entry->key, key)) {
            cache->evictions++;
        }
    } else {
        cache->count++;
    }
    SUHUSH_SYM(copy)(&entry->key, key, sizeof entry->key);
    SUHUSH_SYM(copy)(&entry->result, result, sizeof entry->result);
    entry->occupied = true;
}
