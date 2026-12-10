#ifndef SUHUSH_ARENA_H
#define SUHUSH_ARENA_H

#include <stdbool.h>
#include <stddef.h>

#include "suhush/mem.h"
#include "suhush/prefix.h"

typedef struct SUHUSH_SYM(arena) {
    unsigned char *base;
    size_t capacity;
    size_t offset;
    size_t high_water;
    size_t base_align;
    SUHUSH_SYM(storage_kind) storage_kind;
} SUHUSH_SYM(arena);

typedef struct SUHUSH_SYM(arena_mark) {
    size_t offset;
} SUHUSH_SYM(arena_mark);

SUHUSH_API bool SUHUSH_SYM(arena_init)(SUHUSH_SYM(storage) storage, SUHUSH_SYM(arena) * out);
SUHUSH_API void SUHUSH_SYM(arena_reset)(SUHUSH_SYM(arena) * arena);
SUHUSH_API SUHUSH_SYM(arena_mark) SUHUSH_SYM(arena_save)(const SUHUSH_SYM(arena) * arena);
SUHUSH_API bool SUHUSH_SYM(arena_rewind)(SUHUSH_SYM(arena) * arena, SUHUSH_SYM(arena_mark) mark);
SUHUSH_API void *SUHUSH_SYM(arena_alloc)(SUHUSH_SYM(arena) * arena, size_t size, size_t alignment);
SUHUSH_API void *SUHUSH_SYM(arena_alloc_zero)(SUHUSH_SYM(arena) * arena, size_t size, size_t alignment);
SUHUSH_API void *SUHUSH_SYM(arena_alloc_array)(SUHUSH_SYM(arena) * arena, size_t count, size_t elem_size,
                                               size_t elem_align);
SUHUSH_API size_t SUHUSH_SYM(arena_used)(const SUHUSH_SYM(arena) * arena);
SUHUSH_API size_t SUHUSH_SYM(arena_remaining)(const SUHUSH_SYM(arena) * arena);
SUHUSH_API size_t SUHUSH_SYM(arena_high_water)(const SUHUSH_SYM(arena) * arena);

#endif
