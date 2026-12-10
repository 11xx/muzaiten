#ifndef SUHUSH_TEXT_H
#define SUHUSH_TEXT_H

#include <stddef.h>

#include "suhush/prefix.h"

SUHUSH_API size_t SUHUSH_SYM(grapheme_next)(const char *utf8, size_t len, size_t byte_offset);
SUHUSH_API size_t SUHUSH_SYM(grapheme_prev)(const char *utf8, size_t len, size_t byte_offset);
SUHUSH_API size_t SUHUSH_SYM(grapheme_snap)(const char *utf8, size_t len, size_t byte_offset);
SUHUSH_API size_t SUHUSH_SYM(word_next)(const char *utf8, size_t len, size_t byte_offset);
SUHUSH_API size_t SUHUSH_SYM(word_prev)(const char *utf8, size_t len, size_t byte_offset);
SUHUSH_API void SUHUSH_SYM(word_bounds)(const char *utf8, size_t len, size_t byte_offset, size_t *out_start,
                                        size_t *out_end);

#endif
