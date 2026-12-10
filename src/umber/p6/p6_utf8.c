#include "p6_utf8.h"

#include <umber-shell/controls.h>

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

void p6_secure_zero(void *ptr, size_t len) {
    ush_secure_zero(ptr, len);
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
    const char *cursor = s + offset;
    size_t remaining = len - offset;
    uint32_t cp = SDL_StepUTF8(&cursor, &remaining);
    size_t consumed = len - offset - remaining;
    if (cp == SDL_INVALID_UNICODE_CODEPOINT && consumed == 1U) {
        return false;
    }
    /* SDL leaves the cursor on NUL, which is a scalar in a bounded slice. */
    *out_cp = cp;
    *out_next = offset + (cp == 0U ? 1U : consumed);
    return true;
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

size_t p6_utf8_next_grapheme(const char *s, size_t len, size_t byte_offset) {
    if (s == NULL || byte_offset >= len) {
        return len;
    }
    return umber_grapheme_next(s, len, byte_offset);
}

size_t p6_utf8_prev_grapheme(const char *s, size_t len, size_t byte_offset) {
    if (s == NULL || byte_offset == 0U || len == 0U) {
        return 0U;
    }
    size_t target = byte_offset > len ? len : byte_offset;
    return umber_grapheme_prev(s, len, target);
}

uint32_t p6_utf8_count_graphemes(const char *s, size_t len) {
    return p6_utf8_grapheme_index_at(s, len, len);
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
