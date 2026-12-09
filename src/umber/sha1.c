#include "sha1.h"

#include <string.h>

static uint32_t rol32(uint32_t v, unsigned bits) {
    return (v << bits) | (v >> (32U - bits));
}

static void sha1_block(uint32_t h[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4 + 0] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 80; ++i) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1U);
    }

    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999U;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1U;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCU;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6U;
        }
        uint32_t tmp = rol32(a, 5U) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30U);
        b = a;
        a = tmp;
    }

    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

void mzt_sha1_hex(const uint8_t *data, size_t len, char out_hex[41]) {
    uint32_t h[5] = {
        0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U
    };

    size_t pos = 0;
    while (pos + 64U <= len) {
        sha1_block(h, data + pos);
        pos += 64U;
    }

    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    size_t rem = len - pos;
    if (rem > 0) {
        memcpy(tail, data + pos, rem);
    }
    tail[rem] = 0x80U;
    size_t total_blocks = (rem + 1U + 8U <= 64U) ? 1U : 2U;
    uint64_t bit_len = (uint64_t)len * 8ULL;
    size_t len_off = total_blocks * 64U - 8U;
    for (int i = 0; i < 8; ++i) {
        tail[len_off + (size_t)i] = (uint8_t)((bit_len >> (56 - i * 8)) & 0xFFU);
    }
    sha1_block(h, tail);
    if (total_blocks == 2U) {
        sha1_block(h, tail + 64);
    }

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 5; ++i) {
        for (int j = 0; j < 8; ++j) {
            out_hex[i * 8 + j] = hex[(h[i] >> (28 - j * 4)) & 0xFU];
        }
    }
    out_hex[40] = '\0';
}
