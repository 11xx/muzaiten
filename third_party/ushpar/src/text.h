#ifndef USP_TEXT_H
#define USP_TEXT_H

#include <stdbool.h>
#include <stddef.h>

/* Scalar UTF-8 without C0 or C1 controls. Multiline text also admits CR, LF and TAB. */
static inline size_t usp_text_valid_prefix(const char *text, size_t size, bool multiline) {
    const unsigned char *bytes = (const unsigned char *)text;
    for (size_t i = 0; i < size;) {
        size_t start = i;
        unsigned char first = bytes[i++];
        if (first < 0x80) {
            if (multiline && (first == '\n' || first == '\r' || first == '\t')) {
                continue;
            }
            if (first < 0x20 || first == 0x7f) {
                return start;
            }
            continue;
        }
        if (first < 0xc2 || first > 0xf4) {
            return start;
        }
        size_t tail = first < 0xe0 ? 1 : (first < 0xf0 ? 2 : 3);
        if (tail > size - i || (first == 0xe0 && bytes[i] < 0xa0) || (first == 0xed && bytes[i] >= 0xa0) ||
            (first == 0xf0 && bytes[i] < 0x90) || (first == 0xf4 && bytes[i] >= 0x90) ||
            (first == 0xc2 && bytes[i] < 0xa0)) {
            return start;
        }
        while (tail-- > 0) {
            if ((bytes[i++] & 0xc0) != 0x80) {
                return start;
            }
        }
    }
    return size;
}

#endif
