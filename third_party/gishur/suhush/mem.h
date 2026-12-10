#ifndef SUHUSH_MEM_H
#define SUHUSH_MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "suhush/prefix.h"

typedef enum SUHUSH_SYM(storage_kind) {
    SUHUSH_STORAGE_RAW_BYTES = 0,
    SUHUSH_STORAGE_ALLOCATED,
    SUHUSH_STORAGE_TYPED_POOL,
} SUHUSH_SYM(storage_kind);

typedef struct SUHUSH_SYM(byte_span) {
    const unsigned char *data;
    size_t len;
} SUHUSH_SYM(byte_span);

typedef struct SUHUSH_SYM(mut_byte_span) {
    unsigned char *data;
    size_t len;
} SUHUSH_SYM(mut_byte_span);

typedef struct SUHUSH_SYM(text_span) {
    const char *data;
    size_t len;
} SUHUSH_SYM(text_span);

/* Explicit storage backing descriptor; typed sub-allocations rely on caller alignment rules. */
typedef struct SUHUSH_SYM(storage) {
    unsigned char *base;
    size_t size;
    size_t alignment;
    SUHUSH_SYM(storage_kind) kind;
} SUHUSH_SYM(storage);

SUHUSH_API bool SUHUSH_SYM(storage_init)(void *ptr, size_t size, size_t alignment, SUHUSH_SYM(storage_kind) kind,
                                         SUHUSH_SYM(storage) * out);

SUHUSH_API bool SUHUSH_SYM(storage_slice)(SUHUSH_SYM(storage) storage, size_t offset, size_t count, size_t elem_size,
                                          size_t elem_align, void **out_ptr);

SUHUSH_API void SUHUSH_SYM(zero)(void *dst, size_t len);
SUHUSH_API void SUHUSH_SYM(fill)(void *dst, unsigned char byte, size_t len);
SUHUSH_API void SUHUSH_SYM(copy)(void *dst, const void *src, size_t len);
SUHUSH_API void SUHUSH_SYM(move)(void *dst, const void *src, size_t len);
SUHUSH_API bool SUHUSH_SYM(equal)(const void *a, const void *b, size_t len);
SUHUSH_API size_t SUHUSH_SYM(cstr_len)(const char *str, size_t max_len);
SUHUSH_API uint64_t SUHUSH_SYM(hash64_bytes)(uint64_t seed, const unsigned char *data, size_t len);
SUHUSH_API uint32_t SUHUSH_SYM(float_to_bits)(float value);
SUHUSH_API float SUHUSH_SYM(bits_to_float)(uint32_t bits);

#endif
