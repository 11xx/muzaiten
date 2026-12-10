/* Private internal checked arithmetic, bit and RFC 3629 UTF-8 helpers (derived from suhush).
 * Internal to libumber.a; never installed or included from public headers or extensions. */
#ifndef UMBER_BASE_H
#define UMBER_BASE_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Checked unsigned arithmetic: on overflow returns false and leaves *out unchanged. */
static inline bool umber_base_add_size(size_t a, size_t b, size_t *out) {
    if (b > SIZE_MAX - a) {
        return false;
    }
    *out = a + b;
    return true;
}

static inline bool umber_base_mul_size(size_t a, size_t b, size_t *out) {
    if (a != 0u && b > SIZE_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

static inline bool umber_base_add_u32(uint32_t a, uint32_t b, uint32_t *out) {
    if (b > UINT32_MAX - a) {
        return false;
    }
    *out = a + b;
    return true;
}

static inline bool umber_base_mul_u32(uint32_t a, uint32_t b, uint32_t *out) {
    if (a != 0u && b > UINT32_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

static inline bool umber_base_add_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (b > UINT64_MAX - a) {
        return false;
    }
    *out = a + b;
    return true;
}

static inline bool umber_base_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0u && b > UINT64_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

/* Checked power-of-two alignment: rejects non-power-of-two align or overflow. */
static inline bool umber_base_align_up_u64(uint64_t value, uint64_t align, uint64_t *out) {
    if (align == 0u || (align & (align - 1u)) != 0u) {
        return false;
    }
    uint64_t mask = align - 1u;
    if (value > UINT64_MAX - mask) {
        return false;
    }
    *out = (value + mask) & ~mask;
    return true;
}

/* Checked geometric growth for uint32_t capacities (eliminates wrap and infinite loops). */
static inline bool umber_base_grow_cap_u32(uint32_t current, uint32_t needed, uint32_t initial, uint32_t max_cap,
                                           uint32_t *out) {
    if (needed > max_cap || initial == 0u || initial > max_cap) {
        return false;
    }
    if (needed <= current) {
        *out = current;
        return true;
    }
    uint32_t cap = current != 0u ? current : initial;
    while (cap < needed) {
        if (cap > max_cap / 2u) {
            cap = max_cap;
            break;
        }
        cap *= 2u;
    }
    *out = cap;
    return true;
}

/* Zero-safe trailing zero count: returns 64 when x == 0. */
static inline uint32_t umber_base_ctz64(uint64_t x) {
    if (x == 0u) {
        return 64u;
    }
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctzll((unsigned long long)x);
#else
    uint32_t n = 0u;
    while ((x & 1u) == 0u) {
        x >>= 1u;
        n++;
    }
    return n;
#endif
}

/* Decodes one UTF-8 scalar from DATA[0..LEN); returns 0 iff LEN == 0 (or DATA == NULL).
 * On malformed/overlong/surrogate/truncated bytes, writes U+FFFD and returns 1. */
size_t umber_base_utf8_decode(const char *data, size_t len, uint32_t *out_cp);

/* Returns true iff DATA[0..LEN) is strictly valid RFC 3629 UTF-8 (NUL permitted). */
bool umber_base_utf8_valid(const char *data, size_t len);

#endif
