#ifndef SUHUSH_CHECKED_H
#define SUHUSH_CHECKED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "suhush/prefix.h"

static inline bool SUHUSH_SYM(is_pow2)(size_t value) {
    return value != 0U && (value & (value - 1U)) == 0U;
}

static inline bool SUHUSH_SYM(size_add)(size_t a, size_t b, size_t *out) {
    if (b > SIZE_MAX - a) {
        return false;
    }
    *out = a + b;
    return true;
}

static inline bool SUHUSH_SYM(size_sub)(size_t a, size_t b, size_t *out) {
    if (b > a) {
        return false;
    }
    *out = a - b;
    return true;
}

static inline bool SUHUSH_SYM(size_mul)(size_t a, size_t b, size_t *out) {
    if (a != 0U && b > SIZE_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

static inline bool SUHUSH_SYM(align_up)(size_t value, size_t alignment, size_t *out) {
    if (!SUHUSH_SYM(is_pow2)(alignment)) {
        return false;
    }
    size_t mask = alignment - 1U;
    if (value > SIZE_MAX - mask) {
        return false;
    }
    *out = (value + mask) & ~mask;
    return true;
}

static inline bool SUHUSH_SYM(u32_add)(uint32_t a, uint32_t b, uint32_t *out) {
    if (b > UINT32_MAX - a) {
        return false;
    }
    *out = a + b;
    return true;
}

static inline bool SUHUSH_SYM(u32_mul)(uint32_t a, uint32_t b, uint32_t *out) {
    if (a != 0U && b > UINT32_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

static inline bool SUHUSH_SYM(size_to_u32)(size_t value, uint32_t *out) {
    if (value > UINT32_MAX) {
        return false;
    }
    *out = (uint32_t)value;
    return true;
}

static inline uint32_t SUHUSH_SYM(clz32)(uint32_t value) {
    if (value == 0U) {
        return 32U;
    }
    uint32_t count = 0U;
    if ((value & UINT32_C(0xFFFF0000)) == 0U) {
        count += 16U;
        value <<= 16U;
    }
    if ((value & UINT32_C(0xFF000000)) == 0U) {
        count += 8U;
        value <<= 8U;
    }
    if ((value & UINT32_C(0xF0000000)) == 0U) {
        count += 4U;
        value <<= 4U;
    }
    if ((value & UINT32_C(0xC0000000)) == 0U) {
        count += 2U;
        value <<= 2U;
    }
    if ((value & UINT32_C(0x80000000)) == 0U) {
        count += 1U;
    }
    return count;
}

static inline uint32_t SUHUSH_SYM(ctz32)(uint32_t value) {
    if (value == 0U) {
        return 32U;
    }
    uint32_t count = 0U;
    if ((value & UINT32_C(0x0000FFFF)) == 0U) {
        count += 16U;
        value >>= 16U;
    }
    if ((value & UINT32_C(0x000000FF)) == 0U) {
        count += 8U;
        value >>= 8U;
    }
    if ((value & UINT32_C(0x0000000F)) == 0U) {
        count += 4U;
        value >>= 4U;
    }
    if ((value & UINT32_C(0x00000003)) == 0U) {
        count += 2U;
        value >>= 2U;
    }
    if ((value & UINT32_C(0x00000001)) == 0U) {
        count += 1U;
    }
    return count;
}

static inline uint64_t SUHUSH_SYM(hash64_init)(void) {
    return UINT64_C(0xcbf29ce484222325);
}

static inline uint64_t SUHUSH_SYM(hash64_u32)(uint64_t seed, uint32_t value) {
    uint64_t h = seed;
    for (uint32_t shift = 0U; shift < 32U; shift += 8U) {
        h ^= (uint64_t)((value >> shift) & UINT32_C(0xFF));
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

static inline uint64_t SUHUSH_SYM(hash64_u64)(uint64_t seed, uint64_t value) {
    uint64_t h = seed;
    for (uint32_t shift = 0U; shift < 64U; shift += 8U) {
        h ^= (value >> shift) & UINT64_C(0xFF);
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

#endif
