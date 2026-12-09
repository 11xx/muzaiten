#ifndef MUZAITEN_JSON_H
#define MUZAITEN_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum mzt_json_type {
    MZT_JSON_NULL = 0,
    MZT_JSON_BOOL,
    MZT_JSON_NUMBER,
    MZT_JSON_STRING,
    MZT_JSON_ARRAY,
    MZT_JSON_OBJECT,
} mzt_json_type;

typedef struct mzt_json mzt_json;

typedef struct mzt_json_kv {
    char *key;
    mzt_json *val;
} mzt_json_kv;

struct mzt_json {
    mzt_json_type type;
    union {
        bool b;
        double num;
        struct {
            char *ptr;
            size_t len;
        } str;
        struct {
            mzt_json **items;
            size_t len;
            size_t cap;
        } arr;
        struct {
            mzt_json_kv *entries;
            size_t len;
            size_t cap;
        } obj;
    } u;
};

mzt_json *mzt_json_parse(const char *src, size_t len);
void mzt_json_free(mzt_json *v);

const mzt_json *mzt_json_get(const mzt_json *obj, const char *key);
const char *mzt_json_str(const mzt_json *v, const char *fallback);
bool mzt_json_bool(const mzt_json *v, bool fallback);
double mzt_json_num(const mzt_json *v, double fallback);
int64_t mzt_json_i64(const mzt_json *v, int64_t fallback);
uint64_t mzt_json_u64(const mzt_json *v, uint64_t fallback);
size_t mzt_json_len(const mzt_json *v);
const mzt_json *mzt_json_at(const mzt_json *arr, size_t idx);

/* Escapes a UTF-8 string as a JSON string literal (including enclosing quotes) into dst.
 * Returns number of bytes written (excluding NUL), or 0 on truncation. */
size_t mzt_json_quote(const char *src, char *dst, size_t dst_cap);

#endif
