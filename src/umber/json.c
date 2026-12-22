#include "json.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    JSON_MAX_DEPTH = 64,
};

typedef struct parser {
    const char *src;
    size_t len;
    size_t pos;
    int depth;
} parser;

static void skip_ws(parser *p) {
    while (p->pos < p->len) {
        char c = p->src[p->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            p->pos++;
        } else {
            break;
        }
    }
}

static mzt_json *node_new(mzt_json_type t) {
    mzt_json *n = (mzt_json *)calloc(1U, sizeof(*n));
    if (n != NULL) {
        n->type = t;
    }
    return n;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool parse_hex4(parser *p, uint32_t *out) {
    if (p->pos + 4U > p->len) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        int h = hex_val(p->src[p->pos + (size_t)i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    p->pos += 4U;
    *out = v;
    return true;
}

static bool append_utf8(char **buf, size_t *len, size_t *cap, uint32_t cp) {
    if (*len + 5U > *cap) {
        size_t ncap = (*cap == 0U) ? 32U : (*cap * 2U);
        while (ncap < *len + 5U) ncap *= 2U;
        char *nb = (char *)realloc(*buf, ncap);
        if (nb == NULL) return false;
        *buf = nb;
        *cap = ncap;
    }
    char *o = *buf + *len;
    if (cp <= 0x7FU) {
        o[0] = (char)cp;
        *len += 1U;
    } else if (cp <= 0x7FFU) {
        o[0] = (char)(0xC0U | (cp >> 6));
        o[1] = (char)(0x80U | (cp & 0x3FU));
        *len += 2U;
    } else if (cp <= 0xFFFFU) {
        o[0] = (char)(0xE0U | (cp >> 12));
        o[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        o[2] = (char)(0x80U | (cp & 0x3FU));
        *len += 3U;
    } else if (cp <= 0x10FFFFU) {
        o[0] = (char)(0xF0U | (cp >> 18));
        o[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
        o[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        o[3] = (char)(0x80U | (cp & 0x3FU));
        *len += 4U;
    } else {
        o[0] = (char)0xEF;
        o[1] = (char)0xBF;
        o[2] = (char)0xBD;
        *len += 3U;
    }
    (*buf)[*len] = '\0';
    return true;
}

static bool append_byte(char **buf, size_t *len, size_t *cap, char c) {
    if (*len + 2U > *cap) {
        size_t ncap = (*cap == 0U) ? 32U : (*cap * 2U);
        char *nb = (char *)realloc(*buf, ncap);
        if (nb == NULL) return false;
        *buf = nb;
        *cap = ncap;
    }
    (*buf)[(*len)++] = c;
    (*buf)[*len] = '\0';
    return true;
}

static char *parse_string_raw(parser *p, size_t *out_len) {
    if (p->pos >= p->len || p->src[p->pos] != '"') return NULL;
    p->pos++;
    size_t cap = 32U;
    size_t len = 0U;
    char *buf = (char *)malloc(cap);
    if (buf == NULL) return NULL;
    buf[0] = '\0';

    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->src[p->pos++];
        if (c == '"') {
            if (out_len != NULL) *out_len = len;
            return buf;
        }
        if (c < 0x20U) {
            free(buf);
            return NULL;
        }
        if (c == '\\') {
            if (p->pos >= p->len) {
                free(buf);
                return NULL;
            }
            char e = p->src[p->pos++];
            switch (e) {
            case '"':  if (!append_byte(&buf, &len, &cap, '"'))  goto fail; break;
            case '\\': if (!append_byte(&buf, &len, &cap, '\\')) goto fail; break;
            case '/':  if (!append_byte(&buf, &len, &cap, '/'))  goto fail; break;
            case 'b':  if (!append_byte(&buf, &len, &cap, '\b')) goto fail; break;
            case 'f':  if (!append_byte(&buf, &len, &cap, '\f')) goto fail; break;
            case 'n':  if (!append_byte(&buf, &len, &cap, '\n')) goto fail; break;
            case 'r':  if (!append_byte(&buf, &len, &cap, '\r')) goto fail; break;
            case 't':  if (!append_byte(&buf, &len, &cap, '\t')) goto fail; break;
            case 'u': {
                uint32_t u1 = 0;
                if (!parse_hex4(p, &u1)) goto fail;
                uint32_t cp = u1;
                if (u1 >= 0xD800U && u1 <= 0xDBFFU) {
                    if (p->pos + 2U <= p->len && p->src[p->pos] == '\\' && p->src[p->pos + 1U] == 'u') {
                        size_t saved_pos = p->pos;
                        p->pos += 2U;
                        uint32_t u2 = 0;
                        if (!parse_hex4(p, &u2)) goto fail;
                        if (u2 >= 0xDC00U && u2 <= 0xDFFFU) {
                            cp = 0x10000U + (((u1 - 0xD800U) << 10) | (u2 - 0xDC00U));
                        } else {
                            p->pos = saved_pos;
                            cp = 0xFFFDU;
                        }
                    } else {
                        cp = 0xFFFDU;
                    }
                } else if (u1 >= 0xDC00U && u1 <= 0xDFFFU) {
                    cp = 0xFFFDU;
                }
                if (!append_utf8(&buf, &len, &cap, cp)) goto fail;
                break;
            }
            default:
                goto fail;
            }
        } else {
            if (!append_byte(&buf, &len, &cap, (char)c)) goto fail;
        }
    }

fail:
    free(buf);
    return NULL;
}

static mzt_json *parse_value(parser *p);

static mzt_json *parse_array(parser *p) {
    if (p->depth >= JSON_MAX_DEPTH) return NULL;
    p->depth++;
    p->pos++; /* '[' */
    mzt_json *arr = node_new(MZT_JSON_ARRAY);
    if (arr == NULL) {
        p->depth--;
        return NULL;
    }
    skip_ws(p);
    if (p->pos < p->len && p->src[p->pos] == ']') {
        p->pos++;
        p->depth--;
        return arr;
    }
    while (p->pos < p->len) {
        skip_ws(p);
        mzt_json *item = parse_value(p);
        if (item == NULL) {
            mzt_json_free(arr);
            p->depth--;
            return NULL;
        }
        if (arr->u.arr.len == arr->u.arr.cap) {
            size_t ncap = (arr->u.arr.cap == 0U) ? 8U : (arr->u.arr.cap * 2U);
            mzt_json **ni = (mzt_json **)realloc(arr->u.arr.items, ncap * sizeof(*ni));
            if (ni == NULL) {
                mzt_json_free(item);
                mzt_json_free(arr);
                p->depth--;
                return NULL;
            }
            arr->u.arr.items = ni;
            arr->u.arr.cap = ncap;
        }
        arr->u.arr.items[arr->u.arr.len++] = item;
        skip_ws(p);
        if (p->pos < p->len && p->src[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->pos < p->len && p->src[p->pos] == ']') {
            p->pos++;
            p->depth--;
            return arr;
        }
        break;
    }
    mzt_json_free(arr);
    p->depth--;
    return NULL;
}

static mzt_json *parse_object(parser *p) {
    if (p->depth >= JSON_MAX_DEPTH) return NULL;
    p->depth++;
    p->pos++; /* '{' */
    mzt_json *obj = node_new(MZT_JSON_OBJECT);
    if (obj == NULL) {
        p->depth--;
        return NULL;
    }
    skip_ws(p);
    if (p->pos < p->len && p->src[p->pos] == '}') {
        p->pos++;
        p->depth--;
        return obj;
    }
    while (p->pos < p->len) {
        skip_ws(p);
        char *key = parse_string_raw(p, NULL);
        if (key == NULL) {
            mzt_json_free(obj);
            p->depth--;
            return NULL;
        }
        skip_ws(p);
        if (p->pos >= p->len || p->src[p->pos] != ':') {
            free(key);
            mzt_json_free(obj);
            p->depth--;
            return NULL;
        }
        p->pos++;
        skip_ws(p);
        mzt_json *val = parse_value(p);
        if (val == NULL) {
            free(key);
            mzt_json_free(obj);
            p->depth--;
            return NULL;
        }
        if (obj->u.obj.len == obj->u.obj.cap) {
            size_t ncap = (obj->u.obj.cap == 0U) ? 8U : (obj->u.obj.cap * 2U);
            mzt_json_kv *ne = (mzt_json_kv *)realloc(obj->u.obj.entries, ncap * sizeof(*ne));
            if (ne == NULL) {
                free(key);
                mzt_json_free(val);
                mzt_json_free(obj);
                p->depth--;
                return NULL;
            }
            obj->u.obj.entries = ne;
            obj->u.obj.cap = ncap;
        }
        obj->u.obj.entries[obj->u.obj.len].key = key;
        obj->u.obj.entries[obj->u.obj.len].val = val;
        obj->u.obj.len++;

        skip_ws(p);
        if (p->pos < p->len && p->src[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->pos < p->len && p->src[p->pos] == '}') {
            p->pos++;
            p->depth--;
            return obj;
        }
        break;
    }
    mzt_json_free(obj);
    p->depth--;
    return NULL;
}

static mzt_json *parse_number(parser *p) {
    size_t start = p->pos;
    if (p->pos < p->len && p->src[p->pos] == '-') p->pos++;
    if (p->pos >= p->len || !isdigit((unsigned char)p->src[p->pos])) return NULL;
    if (p->src[p->pos] == '0') {
        p->pos++;
    } else {
        while (p->pos < p->len && isdigit((unsigned char)p->src[p->pos])) p->pos++;
    }
    if (p->pos < p->len && p->src[p->pos] == '.') {
        p->pos++;
        if (p->pos >= p->len || !isdigit((unsigned char)p->src[p->pos])) return NULL;
        while (p->pos < p->len && isdigit((unsigned char)p->src[p->pos])) p->pos++;
    }
    if (p->pos < p->len && (p->src[p->pos] == 'e' || p->src[p->pos] == 'E')) {
        p->pos++;
        if (p->pos < p->len && (p->src[p->pos] == '+' || p->src[p->pos] == '-')) p->pos++;
        if (p->pos >= p->len || !isdigit((unsigned char)p->src[p->pos])) return NULL;
        while (p->pos < p->len && isdigit((unsigned char)p->src[p->pos])) p->pos++;
    }
    size_t nlen = p->pos - start;
    char tmp[128];
    if (nlen >= sizeof(tmp)) return NULL;
    memcpy(tmp, p->src + start, nlen);
    tmp[nlen] = '\0';
    errno = 0;
    char *end = NULL;
    double val = strtod(tmp, &end);
    if (end != tmp + nlen || !isfinite(val)) return NULL;
    mzt_json *n = node_new(MZT_JSON_NUMBER);
    if (n != NULL) n->u.num = val;
    return n;
}

static mzt_json *parse_value(parser *p) {
    skip_ws(p);
    if (p->pos >= p->len) return NULL;
    char c = p->src[p->pos];
    if (c == '{') return parse_object(p);
    if (c == '[') return parse_array(p);
    if (c == '"') {
        size_t slen = 0;
        char *s = parse_string_raw(p, &slen);
        if (s == NULL) return NULL;
        mzt_json *n = node_new(MZT_JSON_STRING);
        if (n == NULL) {
            free(s);
            return NULL;
        }
        n->u.str.ptr = s;
        n->u.str.len = slen;
        return n;
    }
    if (c == 't' && p->pos + 4U <= p->len && memcmp(p->src + p->pos, "true", 4U) == 0) {
        p->pos += 4U;
        mzt_json *n = node_new(MZT_JSON_BOOL);
        if (n != NULL) n->u.b = true;
        return n;
    }
    if (c == 'f' && p->pos + 5U <= p->len && memcmp(p->src + p->pos, "false", 5U) == 0) {
        p->pos += 5U;
        mzt_json *n = node_new(MZT_JSON_BOOL);
        if (n != NULL) n->u.b = false;
        return n;
    }
    if (c == 'n' && p->pos + 4U <= p->len && memcmp(p->src + p->pos, "null", 4U) == 0) {
        p->pos += 4U;
        return node_new(MZT_JSON_NULL);
    }
    if (c == '-' || isdigit((unsigned char)c)) {
        return parse_number(p);
    }
    return NULL;
}

mzt_json *mzt_json_parse(const char *src, size_t len) {
    if (src == NULL) return NULL;
    parser p = {.src = src, .len = len, .pos = 0, .depth = 0};
    mzt_json *root = parse_value(&p);
    if (root == NULL) return NULL;
    skip_ws(&p);
    if (p.pos != p.len) {
        mzt_json_free(root);
        return NULL;
    }
    return root;
}

void mzt_json_free(mzt_json *v) {
    if (v == NULL) return;
    switch (v->type) {
    case MZT_JSON_STRING:
        free(v->u.str.ptr);
        break;
    case MZT_JSON_ARRAY:
        for (size_t i = 0; i < v->u.arr.len; ++i) {
            mzt_json_free(v->u.arr.items[i]);
        }
        free(v->u.arr.items);
        break;
    case MZT_JSON_OBJECT:
        for (size_t i = 0; i < v->u.obj.len; ++i) {
            free(v->u.obj.entries[i].key);
            mzt_json_free(v->u.obj.entries[i].val);
        }
        free(v->u.obj.entries);
        break;
    default:
        break;
    }
    free(v);
}

const mzt_json *mzt_json_get(const mzt_json *obj, const char *key) {
    if (obj == NULL || obj->type != MZT_JSON_OBJECT || key == NULL) return NULL;
    for (size_t i = 0; i < obj->u.obj.len; ++i) {
        if (strcmp(obj->u.obj.entries[i].key, key) == 0) {
            return obj->u.obj.entries[i].val;
        }
    }
    return NULL;
}

const char *mzt_json_str(const mzt_json *v, const char *fallback) {
    if (v == NULL || v->type != MZT_JSON_STRING || v->u.str.ptr == NULL) return fallback;
    return v->u.str.ptr;
}

bool mzt_json_bool(const mzt_json *v, bool fallback) {
    if (v == NULL || v->type != MZT_JSON_BOOL) return fallback;
    return v->u.b;
}

double mzt_json_num(const mzt_json *v, double fallback) {
    if (v == NULL || v->type != MZT_JSON_NUMBER) return fallback;
    return v->u.num;
}

int64_t mzt_json_i64(const mzt_json *v, int64_t fallback) {
    if (v == NULL || v->type != MZT_JSON_NUMBER || !isfinite(v->u.num)) return fallback;
    double r = round(v->u.num);
    if (r < -9223372036854775808.0 || r >= 9223372036854775808.0) return fallback;
    return (int64_t)r;
}

uint64_t mzt_json_u64(const mzt_json *v, uint64_t fallback) {
    if (v == NULL || v->type != MZT_JSON_NUMBER || !isfinite(v->u.num) || v->u.num < 0.0) return fallback;
    double r = round(v->u.num);
    if (r < 0.0 || r >= 18446744073709551616.0) return fallback;
    return (uint64_t)r;
}

size_t mzt_json_len(const mzt_json *v) {
    if (v == NULL) return 0U;
    if (v->type == MZT_JSON_ARRAY) return v->u.arr.len;
    if (v->type == MZT_JSON_OBJECT) return v->u.obj.len;
    if (v->type == MZT_JSON_STRING) return v->u.str.len;
    return 0U;
}

const mzt_json *mzt_json_at(const mzt_json *arr, size_t idx) {
    if (arr == NULL || arr->type != MZT_JSON_ARRAY || idx >= arr->u.arr.len) return NULL;
    return arr->u.arr.items[idx];
}

size_t mzt_json_quote(const char *src, char *dst, size_t dst_cap) {
    if (dst == NULL || dst_cap < 3U) return 0U;
    size_t out = 0U;
    dst[out++] = '"';
    if (src != NULL) {
        for (const unsigned char *p = (const unsigned char *)src; *p != '\0'; ++p) {
            unsigned char c = *p;
            if (c == '"' || c == '\\') {
                if (out + 2U >= dst_cap) return 0U;
                dst[out++] = '\\';
                dst[out++] = (char)c;
            } else if (c == '\n') {
                if (out + 2U >= dst_cap) return 0U;
                dst[out++] = '\\';
                dst[out++] = 'n';
            } else if (c == '\r') {
                if (out + 2U >= dst_cap) return 0U;
                dst[out++] = '\\';
                dst[out++] = 'r';
            } else if (c == '\t') {
                if (out + 2U >= dst_cap) return 0U;
                dst[out++] = '\\';
                dst[out++] = 't';
            } else if (c < 0x20U) {
                if (out + 6U >= dst_cap) return 0U;
                int n = snprintf(dst + out, dst_cap - out, "\\u%04x", (unsigned)c);
                if (n <= 0) return 0U;
                out += (size_t)n;
            } else {
                if (out + 1U >= dst_cap) return 0U;
                dst[out++] = (char)c;
            }
        }
    }
    if (out + 1U >= dst_cap) return 0U;
    dst[out++] = '"';
    dst[out] = '\0';
    return out;
}
