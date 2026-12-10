/* Private RFC 3629 UTF-8 decoding and validation for libumber.a (derived from suhush). */
#include "umber_base.h"

static bool is_utf8_cont(unsigned char byte) {
    return (byte & 0xC0u) == 0x80u;
}

/* Strict RFC 3629 single-scalar decoder; returns 1..4 on valid UTF-8, 0 on any error. */
static size_t utf8_decode_strict(const unsigned char *bytes, size_t rem, uint32_t *out_cp) {
    unsigned char b0 = bytes[0];
    if (b0 <= 0x7Fu) {
        *out_cp = (uint32_t)b0;
        return 1u;
    }
    if (b0 < 0xC2u) {
        return 0u;
    }
    if (b0 <= 0xDFu) {
        if (rem < 2u || !is_utf8_cont(bytes[1])) {
            return 0u;
        }
        *out_cp = ((uint32_t)(b0 & 0x1Fu) << 6u) | (uint32_t)(bytes[1] & 0x3Fu);
        return 2u;
    }
    if (b0 <= 0xEFu) {
        if (rem < 3u) {
            return 0u;
        }
        unsigned char b1 = bytes[1];
        unsigned char b2 = bytes[2];
        if (!is_utf8_cont(b1) || !is_utf8_cont(b2) || (b0 == 0xE0u && b1 < 0xA0u) || (b0 == 0xEDu && b1 >= 0xA0u)) {
            return 0u;
        }
        *out_cp = ((uint32_t)(b0 & 0x0Fu) << 12u) | ((uint32_t)(b1 & 0x3Fu) << 6u) | (uint32_t)(b2 & 0x3Fu);
        return 3u;
    }
    if (b0 <= 0xF4u) {
        if (rem < 4u) {
            return 0u;
        }
        unsigned char b1 = bytes[1];
        unsigned char b2 = bytes[2];
        unsigned char b3 = bytes[3];
        if (!is_utf8_cont(b1) || !is_utf8_cont(b2) || !is_utf8_cont(b3) || (b0 == 0xF0u && b1 < 0x90u) ||
            (b0 == 0xF4u && b1 >= 0x90u)) {
            return 0u;
        }
        *out_cp = ((uint32_t)(b0 & 0x07u) << 18u) | ((uint32_t)(b1 & 0x3Fu) << 12u) | ((uint32_t)(b2 & 0x3Fu) << 6u) |
                  (uint32_t)(b3 & 0x3Fu);
        return 4u;
    }
    return 0u;
}

size_t umber_base_utf8_decode(const char *data, size_t len, uint32_t *out_cp) {
    if (len == 0u || data == NULL) {
        return 0u;
    }
    uint32_t cp = 0xFFFDu;
    size_t n = utf8_decode_strict((const unsigned char *)data, len, &cp);
    if (n == 0u) {
        cp = 0xFFFDu;
        n = 1u;
    }
    if (out_cp != NULL) {
        *out_cp = cp;
    }
    return n;
}

bool umber_base_utf8_valid(const char *data, size_t len) {
    if (len > 0u && data == NULL) {
        return false;
    }
    const unsigned char *bytes = (const unsigned char *)data;
    size_t offset = 0u;
    while (offset < len) {
        uint32_t cp = 0u;
        size_t n = utf8_decode_strict(bytes + offset, len - offset, &cp);
        if (n == 0u) {
            return false;
        }
        offset += n;
    }
    return true;
}
