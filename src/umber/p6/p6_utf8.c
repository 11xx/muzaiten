#include "p6_utf8.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static void secure_zero_impl(void *ptr, size_t len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    for (size_t i = 0U; i < len; i++) {
        p[i] = 0U;
    }
}

void p6_secure_zero(void *ptr, size_t len) {
    if (ptr == NULL || len == 0U) {
        return;
    }
    void (*volatile wipe)(void *, size_t) = secure_zero_impl;
    wipe(ptr, len);
}

const char *p6_status_name(p6_status status) {
    static const char *const names[] = {
        [P6_OK] = "ok",
        [P6_ERR_INVALID_ARG] = "invalid_arg",
        [P6_ERR_INVALID_UTF8] = "invalid_utf8",
        [P6_ERR_NO_CAPACITY] = "no_capacity",
        [P6_ERR_PROTECTED] = "protected",
        [P6_ERR_OUT_OF_RANGE] = "out_of_range",
        [P6_ERR_PARSE] = "parse",
        [P6_ERR_LAYOUT] = "layout",
        [P6_ERR_RENDER] = "render",
        [P6_ERR_IO] = "io",
    };
    static_assert(sizeof names / sizeof *names == P6_STATUS_COUNT, "status names length");

    switch (status) {
    case P6_OK:
    case P6_ERR_INVALID_ARG:
    case P6_ERR_INVALID_UTF8:
    case P6_ERR_NO_CAPACITY:
    case P6_ERR_PROTECTED:
    case P6_ERR_OUT_OF_RANGE:
    case P6_ERR_PARSE:
    case P6_ERR_LAYOUT:
    case P6_ERR_RENDER:
    case P6_ERR_IO:
        return names[status];
    }
    return "unknown";
}

bool p6_utf8_decode_next(const char *s, size_t len, size_t offset, uint32_t *out_cp, size_t *out_next) {
    if (s == NULL || offset >= len) {
        return false;
    }
    const unsigned char *u = (const unsigned char *)s;
    unsigned char b0 = u[offset];

    if (b0 < 0x80U) {
        *out_cp = (uint32_t)b0;
        *out_next = offset + 1U;
        return true;
    }
    if ((b0 & 0xE0U) == 0xC0U) {
        if (offset + 2U > len || (u[offset + 1U] & 0xC0U) != 0x80U) {
            return false;
        }
        uint32_t cp = ((uint32_t)(b0 & 0x1FU) << 6U) | (uint32_t)(u[offset + 1U] & 0x3FU);
        if (cp < 0x80U) {
            return false;
        }
        *out_cp = cp;
        *out_next = offset + 2U;
        return true;
    }
    if ((b0 & 0xF0U) == 0xE0U) {
        if (offset + 3U > len || (u[offset + 1U] & 0xC0U) != 0x80U || (u[offset + 2U] & 0xC0U) != 0x80U) {
            return false;
        }
        uint32_t cp = ((uint32_t)(b0 & 0x0FU) << 12U) | ((uint32_t)(u[offset + 1U] & 0x3FU) << 6U) |
                      (uint32_t)(u[offset + 2U] & 0x3FU);
        if (cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) {
            return false;
        }
        *out_cp = cp;
        *out_next = offset + 3U;
        return true;
    }
    if ((b0 & 0xF8U) == 0xF0U) {
        if (offset + 4U > len || (u[offset + 1U] & 0xC0U) != 0x80U || (u[offset + 2U] & 0xC0U) != 0x80U ||
            (u[offset + 3U] & 0xC0U) != 0x80U) {
            return false;
        }
        uint32_t cp = ((uint32_t)(b0 & 0x07U) << 18U) | ((uint32_t)(u[offset + 1U] & 0x3FU) << 12U) |
                      ((uint32_t)(u[offset + 2U] & 0x3FU) << 6U) | (uint32_t)(u[offset + 3U] & 0x3FU);
        if (cp < 0x10000U || cp > 0x10FFFFU) {
            return false;
        }
        *out_cp = cp;
        *out_next = offset + 4U;
        return true;
    }
    return false;
}

p6_status p6_utf8_validate_single_line(const char *s, size_t len) {
    if (len == 0U) {
        return P6_OK;
    }
    if (s == NULL) {
        return P6_ERR_INVALID_ARG;
    }
    size_t pos = 0U;
    while (pos < len) {
        uint32_t cp = 0U;
        size_t next = 0U;
        if (!p6_utf8_decode_next(s, len, pos, &cp, &next)) {
            return P6_ERR_INVALID_UTF8;
        }
        if (cp < 0x20U || cp == 0x7FU) {
            return P6_ERR_INVALID_ARG;
        }
        pos = next;
    }
    return P6_OK;
}

static bool is_extend_cp(uint32_t cp) {
    if ((cp >= 0x0300U && cp <= 0x036FU) || (cp >= 0x1AB0U && cp <= 0x1AFFU) || (cp >= 0x1DC0U && cp <= 0x1DFFU) ||
        (cp >= 0x20D0U && cp <= 0x20FFU) || (cp >= 0xFE20U && cp <= 0xFE2FU)) {
        return true;
    }
    if (cp == 0x200CU || (cp >= 0x3099U && cp <= 0x309AU) || (cp >= 0xFE00U && cp <= 0xFE0FU) ||
        (cp >= 0xE0100U && cp <= 0xE01EFU)) {
        return true;
    }
    if ((cp >= 0x1F3FBU && cp <= 0x1F3FFU) || (cp >= 0xE0020U && cp <= 0xE007FU)) {
        return true;
    }
    return false;
}

static bool is_regional_indicator(uint32_t cp) {
    return cp >= 0x1F1E6U && cp <= 0x1F1FFU;
}

static bool hangul_joins(uint32_t prev, uint32_t next) {
    bool prev_l = prev >= 0x1100U && prev <= 0x115FU;
    bool prev_v = prev >= 0x1160U && prev <= 0x11A7U;
    bool prev_t = prev >= 0x11A8U && prev <= 0x11FFU;
    bool prev_s = prev >= 0xAC00U && prev <= 0xD7A3U;
    bool prev_lv = prev_s && ((prev - 0xAC00U) % 28U == 0U);
    bool prev_lvt = prev_s && !prev_lv;

    bool next_l = next >= 0x1100U && next <= 0x115FU;
    bool next_v = next >= 0x1160U && next <= 0x11A7U;
    bool next_t = next >= 0x11A8U && next <= 0x11FFU;
    bool next_s = next >= 0xAC00U && next <= 0xD7A3U;

    if (prev_l && (next_l || next_v || next_s)) {
        return true;
    }
    if ((prev_lv || prev_v) && (next_v || next_t)) {
        return true;
    }
    return (prev_lvt || prev_t) && next_t;
}

size_t p6_utf8_next_grapheme(const char *s, size_t len, size_t byte_offset) {
    if (s == NULL || byte_offset >= len) {
        return len;
    }
    uint32_t cp = 0U;
    size_t pos = 0U;
    if (!p6_utf8_decode_next(s, len, byte_offset, &cp, &pos)) {
        return byte_offset + 1U;
    }

    if (is_regional_indicator(cp)) {
        uint32_t next_cp = 0U;
        size_t next_pos = 0U;
        if (pos < len && p6_utf8_decode_next(s, len, pos, &next_cp, &next_pos) && is_regional_indicator(next_cp)) {
            pos = next_pos;
            cp = next_cp;
        }
    }

    bool after_zwj = false;
    while (pos < len) {
        uint32_t next_cp = 0U;
        size_t next_pos = 0U;
        if (!p6_utf8_decode_next(s, len, pos, &next_cp, &next_pos)) {
            break;
        }
        if (after_zwj) {
            after_zwj = false;
            pos = next_pos;
            cp = next_cp;
            continue;
        }
        if (next_cp == 0x200DU) {
            after_zwj = true;
            pos = next_pos;
            cp = next_cp;
            continue;
        }
        if (is_extend_cp(next_cp) || hangul_joins(cp, next_cp)) {
            pos = next_pos;
            cp = next_cp;
            continue;
        }
        break;
    }
    return pos;
}

size_t p6_utf8_prev_grapheme(const char *s, size_t len, size_t byte_offset) {
    if (s == NULL || byte_offset == 0U || len == 0U) {
        return 0U;
    }
    size_t target = byte_offset > len ? len : byte_offset;
    size_t cur = 0U;
    size_t prev = 0U;
    while (cur < target) {
        prev = cur;
        size_t next = p6_utf8_next_grapheme(s, len, cur);
        if (next <= cur) {
            break;
        }
        cur = next;
    }
    return prev;
}

uint32_t p6_utf8_count_graphemes(const char *s, size_t len) {
    if (s == NULL || len == 0U) {
        return 0U;
    }
    uint32_t count = 0U;
    size_t pos = 0U;
    while (pos < len) {
        size_t next = p6_utf8_next_grapheme(s, len, pos);
        if (next <= pos) {
            break;
        }
        pos = next;
        count++;
    }
    return count;
}

uint32_t p6_utf8_grapheme_index_at(const char *s, size_t len, size_t byte_offset) {
    if (s == NULL || len == 0U || byte_offset == 0U) {
        return 0U;
    }
    size_t target = byte_offset > len ? len : byte_offset;
    uint32_t idx = 0U;
    size_t pos = 0U;
    while (pos < target) {
        size_t next = p6_utf8_next_grapheme(s, len, pos);
        if (next <= pos) {
            break;
        }
        pos = next;
        idx++;
    }
    return idx;
}

void p6_json_init(p6_json_writer *w, char *buf, size_t cap) {
    w->buf = buf;
    w->cap = cap;
    w->len = 0U;
    w->overflow = (buf == NULL || cap == 0U);
    if (!w->overflow) {
        w->buf[0] = '\0';
    }
}

static void json_put_char(p6_json_writer *w, char c) {
    if (w->overflow || w->len + 1U >= w->cap) {
        w->overflow = true;
        return;
    }
    w->buf[w->len] = c;
    w->len++;
    w->buf[w->len] = '\0';
}

void p6_json_raw(p6_json_writer *w, const char *lit) {
    for (size_t i = 0U; lit[i] != '\0'; i++) {
        json_put_char(w, lit[i]);
    }
}

void p6_json_quoted(p6_json_writer *w, const char *utf8, size_t len) {
    json_put_char(w, '"');
    for (size_t i = 0U; i < len; i++) {
        unsigned char c = (unsigned char)utf8[i];
        if (c == '"' || c == '\\') {
            json_put_char(w, '\\');
            json_put_char(w, (char)c);
        } else if (c < 0x20U) {
            char esc[8];
            int n = snprintf(esc, sizeof esc, "\\u%04x", (unsigned int)c);
            if (n > 0) {
                p6_json_raw(w, esc);
            }
        } else {
            json_put_char(w, (char)c);
        }
    }
    json_put_char(w, '"');
}

void p6_json_u64(p6_json_writer *w, uint64_t val) {
    char tmp[32];
    int n = snprintf(tmp, sizeof tmp, "%" PRIu64, val);
    if (n <= 0 || (size_t)n >= sizeof tmp) {
        w->overflow = true;
        return;
    }
    p6_json_raw(w, tmp);
}

void p6_json_u32(p6_json_writer *w, uint32_t val) {
    p6_json_u64(w, (uint64_t)val);
}

void p6_json_bool(p6_json_writer *w, bool val) {
    p6_json_raw(w, val ? "true" : "false");
}

void p6_json_double(p6_json_writer *w, double val, uint32_t precision) {
    char tmp[64];
    int prec = precision > 6U ? 6 : (int)precision;
    int n = snprintf(tmp, sizeof tmp, "%.*f", prec, val);
    if (n <= 0 || (size_t)n >= sizeof tmp) {
        w->overflow = true;
        return;
    }
    p6_json_raw(w, tmp);
}

p6_status p6_json_finish(p6_json_writer *w, size_t *out_len) {
    if (w->overflow) {
        return P6_ERR_NO_CAPACITY;
    }
    if (out_len != NULL) {
        *out_len = w->len;
    }
    return P6_OK;
}
