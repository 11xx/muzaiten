#ifndef SUHUSH_UTF8_H
#define SUHUSH_UTF8_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "suhush/prefix.h"

typedef enum SUHUSH_SYM(utf8_status) {
    SUHUSH_UTF8_OK = 0,
    SUHUSH_UTF8_EOF,
    SUHUSH_UTF8_INVALID_LEAD,
    SUHUSH_UTF8_TRUNCATED,
    SUHUSH_UTF8_INVALID_CONT,
    SUHUSH_UTF8_OVERLONG,
    SUHUSH_UTF8_SURROGATE,
    SUHUSH_UTF8_OUT_OF_RANGE,
} SUHUSH_SYM(utf8_status);

typedef struct SUHUSH_SYM(utf8_decoded) {
    uint32_t codepoint;
    uint32_t byte_len;
    SUHUSH_SYM(utf8_status) status;
} SUHUSH_SYM(utf8_decoded);

SUHUSH_API SUHUSH_SYM(utf8_decoded) SUHUSH_SYM(utf8_decode)(const char *data, size_t len, size_t offset);
SUHUSH_API bool SUHUSH_SYM(utf8_validate)(const char *data, size_t len);
SUHUSH_API SUHUSH_SYM(utf8_status) SUHUSH_SYM(utf8_validate_ex)(const char *data, size_t len, size_t *out_offset);
SUHUSH_API bool SUHUSH_SYM(utf8_count)(const char *data, size_t len, size_t *out_count);

#endif
