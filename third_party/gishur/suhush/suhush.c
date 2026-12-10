#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

#ifdef __FAST_MATH__
#error "base requires IEEE-754 floating-point arithmetic; disable -ffast-math"
#endif

#include "suhush/suhush.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__wasm__) && defined(__wasm_bulk_memory__)
#define SUHUSH_NO_LIBCALL
#elif defined(__clang__) && defined(__has_attribute)
#if __has_attribute(no_builtin)
#define SUHUSH_NO_LIBCALL __attribute__((no_builtin("memcpy", "memset", "memmove")))
#endif
#elif defined(__GNUC__)
#define SUHUSH_NO_LIBCALL __attribute__((optimize("no-tree-loop-distribute-patterns")))
#endif
#ifndef SUHUSH_NO_LIBCALL
#define SUHUSH_NO_LIBCALL
#endif

SUHUSH_NO_LIBCALL static void fill_bytes(unsigned char *restrict out, unsigned char byte, size_t len) {
#if defined(__wasm__) && !defined(__wasm_bulk_memory__) && defined(__clang__)
#pragma clang loop unroll(disable)
#endif
    for (size_t i = 0U; i < len; i++) {
        out[i] = byte;
    }
}

SUHUSH_NO_LIBCALL static void copy_bytes_fwd(unsigned char *restrict out, const unsigned char *restrict in,
                                             size_t len) {
#if defined(__wasm__) && !defined(__wasm_bulk_memory__) && defined(__clang__)
#pragma clang loop unroll(disable)
#endif
    for (size_t i = 0U; i < len; i++) {
        out[i] = in[i];
    }
}

bool SUHUSH_SYM(storage_init)(void *ptr, size_t size, size_t alignment, SUHUSH_SYM(storage_kind) kind,
                              SUHUSH_SYM(storage) * out) {
    if (out == NULL || !SUHUSH_SYM(is_pow2)(alignment)) {
        return false;
    }
    if (size > 0U && ptr == NULL) {
        return false;
    }
    if (ptr != NULL && ((uintptr_t)ptr & (uintptr_t)(alignment - 1U)) != 0U) {
        return false;
    }

    SUHUSH_SYM(storage)
    result = {
        .base = (unsigned char *)ptr,
        .size = size,
        .alignment = alignment,
        .kind = kind,
    };
    *out = result;
    return true;
}

bool SUHUSH_SYM(storage_slice)(SUHUSH_SYM(storage) storage, size_t offset, size_t count, size_t elem_size,
                               size_t elem_align, void **out_ptr) {
    if (out_ptr == NULL || !SUHUSH_SYM(is_pow2)(elem_align)) {
        return false;
    }
    size_t total_bytes = 0U;
    size_t end_offset = 0U;
    if (!SUHUSH_SYM(size_mul)(count, elem_size, &total_bytes)) {
        return false;
    }
    if (!SUHUSH_SYM(size_add)(offset, total_bytes, &end_offset)) {
        return false;
    }
    if (end_offset > storage.size) {
        return false;
    }
    if (total_bytes > 0U && storage.base == NULL) {
        return false;
    }
    unsigned char *ptr = (storage.base != NULL) ? (storage.base + offset) : NULL;
    if (ptr != NULL && ((uintptr_t)ptr & (uintptr_t)(elem_align - 1U)) != 0U) {
        return false;
    }
    *out_ptr = ptr;
    return true;
}

SUHUSH_NO_LIBCALL void SUHUSH_SYM(zero)(void *dst, size_t len) {
    if (len == 0U || dst == NULL) {
        return;
    }
    fill_bytes((unsigned char *)dst, 0U, len);
}

SUHUSH_NO_LIBCALL void SUHUSH_SYM(fill)(void *dst, unsigned char byte, size_t len) {
    if (len == 0U || dst == NULL) {
        return;
    }
    fill_bytes((unsigned char *)dst, byte, len);
}

SUHUSH_NO_LIBCALL void SUHUSH_SYM(copy)(void *dst, const void *src, size_t len) {
    if (len == 0U || dst == NULL || src == NULL || dst == src) {
        return;
    }
    copy_bytes_fwd((unsigned char *)dst, (const unsigned char *)src, len);
}

SUHUSH_NO_LIBCALL void SUHUSH_SYM(move)(void *dst, const void *src, size_t len) {
    if (len == 0U || dst == NULL || src == NULL || dst == src) {
        return;
    }
    unsigned char *out = (unsigned char *)dst;
    const unsigned char *in = (const unsigned char *)src;
    uintptr_t dst_addr = (uintptr_t)dst;
    uintptr_t src_addr = (uintptr_t)src;
    if (dst_addr < src_addr || dst_addr - src_addr >= (uintptr_t)len) {
#if defined(__wasm__) && !defined(__wasm_bulk_memory__) && defined(__clang__)
#pragma clang loop unroll(disable)
#endif
        for (size_t i = 0U; i < len; i++) {
            out[i] = in[i];
        }
    } else {
#if defined(__wasm__) && !defined(__wasm_bulk_memory__) && defined(__clang__)
#pragma clang loop unroll(disable)
#endif
        for (size_t i = len; i-- > 0U;) {
            out[i] = in[i];
        }
    }
}

bool SUHUSH_SYM(equal)(const void *a, const void *b, size_t len) {
    if (len == 0U) {
        return true;
    }
    if (a == NULL || b == NULL) {
        return false;
    }
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    for (size_t i = 0U; i < len; i++) {
        if (pa[i] != pb[i]) {
            return false;
        }
    }
    return true;
}

size_t SUHUSH_SYM(cstr_len)(const char *str, size_t max_len) {
    if (str == NULL) {
        return 0U;
    }
    size_t len = 0U;
    while (len < max_len && str[len] != '\0') {
        len++;
    }
    return len;
}

uint64_t SUHUSH_SYM(hash64_bytes)(uint64_t seed, const unsigned char *data, size_t len) {
    uint64_t h = seed;
    if (data == NULL || len == 0U) {
        return h;
    }
    for (size_t i = 0U; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

uint32_t SUHUSH_SYM(float_to_bits)(float value) {
    SUHUSH_STATIC_ASSERT(sizeof(float) == sizeof(uint32_t), "float must be 32 bits");
    uint32_t bits = 0U;
    const unsigned char *src = (const unsigned char *)&value;
    unsigned char *dst = (unsigned char *)&bits;
    for (size_t i = 0U; i < sizeof bits; i++) {
        dst[i] = src[i];
    }
    return bits;
}

float SUHUSH_SYM(bits_to_float)(uint32_t bits) {
    SUHUSH_STATIC_ASSERT(sizeof(float) == sizeof(uint32_t), "float must be 32 bits");
    float value = 0.0f;
    const unsigned char *src = (const unsigned char *)&bits;
    unsigned char *dst = (unsigned char *)&value;
    for (size_t i = 0U; i < sizeof value; i++) {
        dst[i] = src[i];
    }
    return value;
}

bool SUHUSH_SYM(arena_init)(SUHUSH_SYM(storage) storage, SUHUSH_SYM(arena) * out) {
    if (out == NULL || !SUHUSH_SYM(is_pow2)(storage.alignment)) {
        return false;
    }
    if (storage.size > 0U && storage.base == NULL) {
        return false;
    }
    if (storage.base != NULL && ((uintptr_t)storage.base & (uintptr_t)(storage.alignment - 1U)) != 0U) {
        return false;
    }
    SUHUSH_SYM(arena)
    result = {
        .base = storage.base,
        .capacity = storage.size,
        .offset = 0U,
        .high_water = 0U,
        .base_align = storage.alignment,
        .storage_kind = storage.kind,
    };
    *out = result;
    return true;
}

void SUHUSH_SYM(arena_reset)(SUHUSH_SYM(arena) * arena) {
    if (arena == NULL) {
        return;
    }
    arena->offset = 0U;
}

SUHUSH_SYM(arena_mark) SUHUSH_SYM(arena_save)(const SUHUSH_SYM(arena) * arena) {
    SUHUSH_SYM(arena_mark)
    mark = {
        .offset = (arena != NULL) ? arena->offset : 0U,
    };
    return mark;
}

bool SUHUSH_SYM(arena_rewind)(SUHUSH_SYM(arena) * arena, SUHUSH_SYM(arena_mark) mark) {
    if (arena == NULL || mark.offset > arena->offset) {
        return false;
    }
    arena->offset = mark.offset;
    return true;
}

void *SUHUSH_SYM(arena_alloc)(SUHUSH_SYM(arena) * arena, size_t size, size_t alignment) {
    if (arena == NULL || !SUHUSH_SYM(is_pow2)(alignment)) {
        return NULL;
    }
    if (arena->base == NULL) {
        return NULL;
    }
    uintptr_t base_addr = (uintptr_t)arena->base;
    uintptr_t cur_addr = base_addr + (uintptr_t)arena->offset;
    uintptr_t mask = (uintptr_t)(alignment - 1U);
    if (cur_addr > UINTPTR_MAX - mask) {
        return NULL;
    }
    uintptr_t aligned_addr = (cur_addr + mask) & ~mask;
    size_t padding = (size_t)(aligned_addr - cur_addr);
    size_t start = 0U;
    size_t next = 0U;
    if (!SUHUSH_SYM(size_add)(arena->offset, padding, &start)) {
        return NULL;
    }
    if (!SUHUSH_SYM(size_add)(start, size, &next)) {
        return NULL;
    }
    if (next > arena->capacity) {
        return NULL;
    }
    arena->offset = next;
    if (next > arena->high_water) {
        arena->high_water = next;
    }
    return arena->base + start;
}

void *SUHUSH_SYM(arena_alloc_zero)(SUHUSH_SYM(arena) * arena, size_t size, size_t alignment) {
    void *ptr = SUHUSH_SYM(arena_alloc)(arena, size, alignment);
    if (ptr != NULL && size > 0U) {
        SUHUSH_SYM(zero)(ptr, size);
    }
    return ptr;
}

void *SUHUSH_SYM(arena_alloc_array)(SUHUSH_SYM(arena) * arena, size_t count, size_t elem_size, size_t elem_align) {
    size_t total = 0U;
    if (!SUHUSH_SYM(size_mul)(count, elem_size, &total)) {
        return NULL;
    }
    return SUHUSH_SYM(arena_alloc_zero)(arena, total, elem_align);
}

size_t SUHUSH_SYM(arena_used)(const SUHUSH_SYM(arena) * arena) {
    return (arena != NULL) ? arena->offset : 0U;
}

size_t SUHUSH_SYM(arena_remaining)(const SUHUSH_SYM(arena) * arena) {
    if (arena == NULL || arena->offset > arena->capacity) {
        return 0U;
    }
    return arena->capacity - arena->offset;
}

size_t SUHUSH_SYM(arena_high_water)(const SUHUSH_SYM(arena) * arena) {
    return (arena != NULL) ? arena->high_water : 0U;
}

static bool is_utf8_cont(unsigned char byte) {
    return (byte & 0xC0U) == 0x80U;
}

static SUHUSH_SYM(utf8_decoded) decode_utf8_3byte(const unsigned char *bytes, size_t rem) {
    if (rem < 3U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_TRUNCATED};
    }
    unsigned char b0 = bytes[0];
    unsigned char b1 = bytes[1];
    unsigned char b2 = bytes[2];
    if (!is_utf8_cont(b1) || !is_utf8_cont(b2)) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_INVALID_CONT};
    }
    if (b0 == 0xE0U && b1 < 0xA0U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_OVERLONG};
    }
    if (b0 == 0xEDU && b1 >= 0xA0U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_SURROGATE};
    }
    uint32_t cp = ((uint32_t)(b0 & 0x0FU) << 12U) | ((uint32_t)(b1 & 0x3FU) << 6U) | (uint32_t)(b2 & 0x3FU);
    return (SUHUSH_SYM(utf8_decoded)){
        .codepoint = cp,
        .byte_len = 3U,
        .status = SUHUSH_UTF8_OK,
    };
}

static SUHUSH_SYM(utf8_decoded) decode_utf8_4byte(const unsigned char *bytes, size_t rem) {
    if (rem < 4U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_TRUNCATED};
    }
    unsigned char b0 = bytes[0];
    unsigned char b1 = bytes[1];
    unsigned char b2 = bytes[2];
    unsigned char b3 = bytes[3];
    if (!is_utf8_cont(b1) || !is_utf8_cont(b2) || !is_utf8_cont(b3)) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_INVALID_CONT};
    }
    if (b0 == 0xF0U && b1 < 0x90U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_OVERLONG};
    }
    if (b0 == 0xF4U && b1 >= 0x90U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_OUT_OF_RANGE};
    }
    uint32_t cp = ((uint32_t)(b0 & 0x07U) << 18U) | ((uint32_t)(b1 & 0x3FU) << 12U) | ((uint32_t)(b2 & 0x3FU) << 6U) |
                  (uint32_t)(b3 & 0x3FU);
    return (SUHUSH_SYM(utf8_decoded)){
        .codepoint = cp,
        .byte_len = 4U,
        .status = SUHUSH_UTF8_OK,
    };
}

SUHUSH_SYM(utf8_decoded) SUHUSH_SYM(utf8_decode)(const char *data, size_t len, size_t offset) {
    if (offset >= len) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_EOF};
    }
    if (data == NULL) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_INVALID_LEAD};
    }

    const unsigned char *bytes = (const unsigned char *)data + offset;
    size_t rem = len - offset;
    unsigned char b0 = bytes[0];

    if (b0 <= 0x7FU) {
        return (SUHUSH_SYM(utf8_decoded)){
            .codepoint = (uint32_t)b0,
            .byte_len = 1U,
            .status = SUHUSH_UTF8_OK,
        };
    }
    if (b0 == 0xC0U || b0 == 0xC1U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_OVERLONG};
    }
    if (b0 < 0xC2U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_INVALID_LEAD};
    }
    if (b0 <= 0xDFU) {
        if (rem < 2U) {
            return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_TRUNCATED};
        }
        unsigned char b1 = bytes[1];
        if (!is_utf8_cont(b1)) {
            return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_INVALID_CONT};
        }
        uint32_t cp = ((uint32_t)(b0 & 0x1FU) << 6U) | (uint32_t)(b1 & 0x3FU);
        return (SUHUSH_SYM(utf8_decoded)){
            .codepoint = cp,
            .byte_len = 2U,
            .status = SUHUSH_UTF8_OK,
        };
    }
    if (b0 <= 0xEFU) {
        return decode_utf8_3byte(bytes, rem);
    }
    if (b0 <= 0xF4U) {
        return decode_utf8_4byte(bytes, rem);
    }
    if (b0 <= 0xF7U) {
        return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_OUT_OF_RANGE};
    }
    return (SUHUSH_SYM(utf8_decoded)){.status = SUHUSH_UTF8_INVALID_LEAD};
}

SUHUSH_SYM(utf8_status) SUHUSH_SYM(utf8_validate_ex)(const char *data, size_t len, size_t *out_offset) {
    if (len > 0U && data == NULL) {
        if (out_offset != NULL) {
            *out_offset = 0U;
        }
        return SUHUSH_UTF8_INVALID_LEAD;
    }
    size_t offset = 0U;
    while (offset < len) {
        SUHUSH_SYM(utf8_decoded) dec = SUHUSH_SYM(utf8_decode)(data, len, offset);
        if (dec.status != SUHUSH_UTF8_OK) {
            if (out_offset != NULL) {
                *out_offset = offset;
            }
            return dec.status;
        }
        offset += (size_t)dec.byte_len;
    }
    if (out_offset != NULL) {
        *out_offset = offset;
    }
    return SUHUSH_UTF8_OK;
}

bool SUHUSH_SYM(utf8_validate)(const char *data, size_t len) {
    return SUHUSH_SYM(utf8_validate_ex)(data, len, NULL) == SUHUSH_UTF8_OK;
}

bool SUHUSH_SYM(utf8_count)(const char *data, size_t len, size_t *out_count) {
    if (out_count == NULL) {
        return false;
    }
    if (len > 0U && data == NULL) {
        return false;
    }
    size_t offset = 0U;
    size_t count = 0U;
    while (offset < len) {
        SUHUSH_SYM(utf8_decoded) dec = SUHUSH_SYM(utf8_decode)(data, len, offset);
        if (dec.status != SUHUSH_UTF8_OK) {
            return false;
        }
        offset += (size_t)dec.byte_len;
        count++;
    }
    *out_count = count;
    return true;
}
