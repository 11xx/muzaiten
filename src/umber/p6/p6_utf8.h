#ifndef P6_UTF8_H
#define P6_UTF8_H

#include "p6_controls.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct p6_json_writer {
    char *buf;
    size_t cap;
    size_t len;
    bool overflow;
} p6_json_writer;

bool p6_utf8_decode_next(const char *s, size_t len, size_t offset, uint32_t *out_cp, size_t *out_next);
p6_status p6_utf8_validate_single_line(const char *s, size_t len);
size_t p6_utf8_next_grapheme(const char *s, size_t len, size_t byte_offset);
size_t p6_utf8_prev_grapheme(const char *s, size_t len, size_t byte_offset);
uint32_t p6_utf8_count_graphemes(const char *s, size_t len);
uint32_t p6_utf8_grapheme_index_at(const char *s, size_t len, size_t byte_offset);

void p6_json_init(p6_json_writer *w, char *buf, size_t cap);
void p6_json_raw(p6_json_writer *w, const char *lit);
void p6_json_quoted(p6_json_writer *w, const char *utf8, size_t len);
void p6_json_u64(p6_json_writer *w, uint64_t val);
void p6_json_u32(p6_json_writer *w, uint32_t val);
void p6_json_bool(p6_json_writer *w, bool val);
void p6_json_double(p6_json_writer *w, double val, uint32_t precision);
p6_status p6_json_finish(p6_json_writer *w, size_t *out_len);

#endif
