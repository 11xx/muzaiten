#include "fold_internal.h"

typedef struct u32_vec {
    const fold_allocator *alloc;
    uint32_t *data;
    size_t len;
    size_t cap;
} u32_vec;

static void u32_vec_free(u32_vec *v) {
    if (v->alloc != NULL) {
        fold_internal_free(v->alloc, v->data, v->cap * sizeof(uint32_t), alignof(uint32_t));
    }
    *v = (u32_vec){0};
}

static bool u32_vec_reserve(u32_vec *v, size_t extra) {
    if (extra > SIZE_MAX - v->len) {
        return false;
    }
    size_t needed = v->len + extra;
    if (needed <= v->cap) {
        return true;
    }
    if (needed > SIZE_MAX / sizeof(uint32_t)) {
        return false;
    }
    size_t next_cap = v->cap > 0 ? v->cap : 32;
    while (next_cap < needed) {
        if (next_cap > (SIZE_MAX / sizeof(uint32_t)) / 2) {
            next_cap = needed;
            break;
        }
        next_cap *= 2;
    }
    uint32_t *next = fold_internal_realloc(v->alloc, v->data, v->cap * sizeof(uint32_t), next_cap * sizeof(uint32_t),
                                           alignof(uint32_t));
    if (next == NULL) {
        return false;
    }
    v->data = next;
    v->cap = next_cap;
    return true;
}

static bool u32_vec_push(u32_vec *v, uint32_t val) {
    if (!u32_vec_reserve(v, 1)) {
        return false;
    }
    v->data[v->len++] = val;
    return true;
}

static bool u32_vec_shrink(u32_vec *v) {
    if (v->len == v->cap) {
        return true;
    }
    if (v->len == 0) {
        fold_internal_free(v->alloc, v->data, v->cap * sizeof(uint32_t), alignof(uint32_t));
        v->data = NULL;
        v->cap = 0;
        return true;
    }
    uint32_t *next = fold_internal_realloc(v->alloc, v->data, v->cap * sizeof(uint32_t), v->len * sizeof(uint32_t),
                                           alignof(uint32_t));
    if (next == NULL) {
        return false;
    }
    v->data = next;
    v->cap = v->len;
    return true;
}

uint32_t fold_internal_combining_class(const fold_tables *t, uint32_t cp) {
    return fold_internal_nfc_check(t, cp) & 0xFFu;
}

static bool normalizes(const fold_tables *t, uint32_t cp) {
    return (fold_internal_nfc_check(t, cp) & FOLD_NFC_CHECK) != 0u;
}

static uint32_t compose_pair(const fold_tables *t, uint32_t first, uint32_t second) {
    if (first >= 0x1100u && first <= 0x1112u && second >= 0x1161u && second <= 0x1175u) {
        return 0xAC00u + ((first - 0x1100u) * 21u + (second - 0x1161u)) * 28u;
    }
    if (first >= 0xAC00u && first <= 0xD7A3u && (first - 0xAC00u) % 28u == 0u && second >= 0x11A8u &&
        second <= 0x11C2u) {
        return first + (second - 0x11A7u);
    }
    const fold_section *sec = &t->ccmp;
    uint32_t lo = 0;
    uint32_t hi = sec->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const unsigned char *p = sec->data + (size_t)mid * 12u;
        uint32_t a = fold_read_u32(p, 0);
        uint32_t b = fold_read_u32(p, 4);
        if (a < first || (a == first && b < second)) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < sec->count) {
        const unsigned char *p = sec->data + (size_t)lo * 12u;
        if (fold_read_u32(p, 0) == first && fold_read_u32(p, 4) == second) {
            return fold_read_u32(p, 8);
        }
    }
    return 0;
}

typedef struct canonical_decomp {
    uint32_t first;
    uint32_t count;
} canonical_decomp;

/* Slice of t->cdcp holding the full decomposition of cp; count 0 when cp has none in the tables. */
static canonical_decomp find_canonical_decomp(const fold_tables *t, uint32_t cp) {
    const fold_section *sec = &t->cdec;
    uint32_t lo = 0;
    uint32_t hi = sec->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (fold_read_u32(sec->data, (size_t)mid * 12u) < cp) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < sec->count) {
        const unsigned char *p = sec->data + (size_t)lo * 12u;
        if (fold_read_u32(p, 0) == cp) {
            return (canonical_decomp){.first = fold_read_u32(p, 4), .count = fold_read_u32(p, 8)};
        }
    }
    return (canonical_decomp){0};
}

static bool append_canonical_decomp(const fold_tables *t, uint32_t cp, u32_vec *dst) {
    if (cp >= 0xAC00u && cp <= 0xD7A3u) {
        uint32_t idx = cp - 0xAC00u;
        uint32_t l = 0x1100u + idx / (21u * 28u);
        uint32_t v = 0x1161u + (idx % (21u * 28u)) / 28u;
        uint32_t tr = idx % 28u;
        if (!u32_vec_push(dst, l) || !u32_vec_push(dst, v)) {
            return false;
        }
        if (tr != 0u && !u32_vec_push(dst, 0x11A7u + tr)) {
            return false;
        }
        return true;
    }
    canonical_decomp d = find_canonical_decomp(t, cp);
    if (d.count == 0u) {
        return u32_vec_push(dst, cp);
    }
    if (!u32_vec_reserve(dst, d.count)) {
        return false;
    }
    for (uint32_t k = 0; k < d.count; k++) {
        dst->data[dst->len++] = fold_read_u32(t->cdcp.data, (size_t)(d.first + k) * 4u);
    }
    return true;
}

enum {
    CCC_COUNT = 256,
    REORDER_INSERTION_MAX = 32,
};

static void insertion_sort_marks(const fold_tables *t, uint32_t *marks, size_t n) {
    for (size_t k = 1; k < n; k++) {
        uint32_t key = marks[k];
        uint32_t key_ccc = fold_internal_combining_class(t, key);
        size_t m = k;
        while (m > 0 && fold_internal_combining_class(t, marks[m - 1]) > key_ccc) {
            marks[m] = marks[m - 1];
            m--;
        }
        marks[m] = key;
    }
}

/* Stable counting sort by combining class; tmp holds n scalars. */
static void counting_sort_marks(const fold_tables *t, uint32_t *marks, uint32_t *tmp, size_t n) {
    size_t starts[CCC_COUNT + 1] = {0};
    for (size_t k = 0; k < n; k++) {
        starts[(fold_internal_combining_class(t, marks[k]) & 0xFFu) + 1u]++;
    }
    for (size_t c = 1; c <= CCC_COUNT; c++) {
        starts[c] += starts[c - 1];
    }
    for (size_t k = 0; k < n; k++) {
        tmp[starts[fold_internal_combining_class(t, marks[k]) & 0xFFu]++] = marks[k];
    }
    memcpy(marks, tmp, n * sizeof *marks);
}

static bool canonical_reorder(const fold_tables *t, u32_vec *v) {
    size_t i = 0;
    while (i < v->len) {
        if (fold_internal_combining_class(t, v->data[i]) == 0u) {
            i++;
            continue;
        }
        size_t j = i + 1;
        while (j < v->len && fold_internal_combining_class(t, v->data[j]) != 0u) {
            j++;
        }
        size_t run = j - i;
        if (run <= REORDER_INSERTION_MAX) {
            insertion_sort_marks(t, v->data + i, run);
        } else {
            if (!u32_vec_reserve(v, run)) {
                return false;
            }
            counting_sort_marks(t, v->data + i, v->data + v->len, run);
        }
        i = j;
    }
    return true;
}

/* Drops the origins of scalars that compose into a starter, so origins stays parallel to buf. */
static size_t canonical_compose_inplace(const fold_tables *t, uint32_t *buf, uint32_t *origins, size_t n) {
    if (n == 0) {
        return 0;
    }
    size_t write = 0;
    size_t starter_idx = 0;
    uint32_t last_ccc = fold_internal_combining_class(t, buf[0]) != 0u ? 256u : 0u;
    buf[write++] = buf[0];
    for (size_t i = 1; i < n; i++) {
        uint32_t c = buf[i];
        uint32_t cls = fold_internal_combining_class(t, c);
        uint32_t composite = (last_ccc == 0u || last_ccc < cls) ? compose_pair(t, buf[starter_idx], c) : 0u;
        if (composite != 0u) {
            buf[starter_idx] = composite;
        } else if (cls == 0u) {
            starter_idx = write;
            last_ccc = 0u;
            origins[write] = origins[i];
            buf[write++] = c;
        } else {
            last_ccc = cls;
            origins[write] = origins[i];
            buf[write++] = c;
        }
    }
    return write;
}

/* origins receives, for each output scalar, the src position of its starter, or 0 before the first one. */
static bool nfc_slice(const fold_tables *t, const uint32_t *src, size_t n, u32_vec *scratch, u32_vec *origins) {
    scratch->len = 0;
    origins->len = 0;
    for (size_t i = 0; i < n; i++) {
        if (!append_canonical_decomp(t, src[i], scratch) || !u32_vec_reserve(origins, scratch->len - origins->len)) {
            return false;
        }
        while (origins->len < scratch->len) {
            origins->data[origins->len++] = (uint32_t)i;
        }
    }
    if (!canonical_reorder(t, scratch)) {
        return false;
    }
    /* Reordering moves only marks, and marks take the origin of their starter below. */
    scratch->len = canonical_compose_inplace(t, scratch->data, origins->data, scratch->len);
    origins->len = scratch->len;
    uint32_t starter = 0;
    for (size_t k = 0; k < scratch->len; k++) {
        if (fold_internal_combining_class(t, scratch->data[k]) == 0u) {
            starter = origins->data[k];
        }
        origins->data[k] = starter;
    }
    return true;
}

/* Whether cp, or the first scalar it decomposes to, can reorder around or compose with what precedes it. */
static bool joins_previous(const fold_tables *t, uint32_t cp) {
    if (fold_internal_combining_class(t, cp) != 0u) {
        return true;
    }
    if (!normalizes(t, cp)) {
        return false;
    }
    canonical_decomp d = find_canonical_decomp(t, cp);
    uint32_t lead = d.count > 0u ? fold_read_u32(t->cdcp.data, (size_t)d.first * 4u) : cp;
    return normalizes(t, lead) || fold_internal_combining_class(t, lead) != 0u;
}

typedef struct nfc_span {
    size_t end;
    bool has_change; /* a scalar normalizes to something else, or marks may move or compose */
    bool may_compose; /* holds a starter that composes only after the right partner */
} nfc_span;

static nfc_span find_nfc_span(const fold_tables *t, const uint32_t *cps, size_t len, size_t i) {
    /* Plain starters can be copied together. Leave the last starter with any marks or partners that follow. */
    size_t plain = i;
    while (plain < len && (fold_internal_nfc_check(t, cps[plain]) & (FOLD_NFC_CHECK | 0xFFu)) == 0u) {
        plain++;
    }
    if (plain == len || plain > i + 1) {
        return (nfc_span){.end = plain == len ? len : plain - 1};
    }

    nfc_span span = {.end = i};
    uint32_t prev_cls = 0;
    do {
        uint32_t cp = cps[span.end];
        uint32_t cls = fold_internal_combining_class(t, cp);
        if (normalizes(t, cp)) {
            bool is_partner = cls == 0u && find_canonical_decomp(t, cp).count == 0u;
            span.may_compose = span.may_compose || is_partner;
            span.has_change = span.has_change || !is_partner;
        }
        span.has_change = span.has_change || (cls != 0u && prev_cls > cls);
        prev_cls = cls;
        span.end++;
    } while (span.end < len && joins_previous(t, cps[span.end]));
    return span;
}

fold_status fold_internal_compose_cps(const fold_tables *t, const fold_allocator *alloc, const uint32_t *cps,
                                      size_t len, uint32_t **out_cps, uint32_t **out_map, size_t *out_len) {
    if (len == 0) {
        *out_cps = NULL;
        if (out_map != NULL) {
            *out_map = NULL;
        }
        *out_len = 0;
        return FOLD_OK;
    }
    if (out_map != NULL && len > UINT32_MAX) {
        return FOLD_CAPACITY;
    }

    u32_vec res = {.alloc = alloc};
    u32_vec map = {.alloc = alloc};
    u32_vec scratch = {.alloc = alloc};
    u32_vec origins = {.alloc = alloc};
    fold_status status = FOLD_NO_MEMORY;

    if (!u32_vec_reserve(&res, len) || (out_map != NULL && !u32_vec_reserve(&map, len))) {
        goto cleanup;
    }
    size_t i = 0;
    while (i < len) {
        nfc_span found = find_nfc_span(t, cps, len, i);
        size_t j = found.end;
        size_t span = j - i;
        bool changed = found.has_change;
        if (changed || found.may_compose) {
            if (!nfc_slice(t, cps + i, span, &scratch, &origins)) {
                goto cleanup;
            }
            changed = changed || scratch.len != span || memcmp(scratch.data, cps + i, span * sizeof *cps) != 0;
        }
        if (changed) {
            if (!u32_vec_reserve(&res, scratch.len) || (out_map != NULL && !u32_vec_reserve(&map, scratch.len))) {
                goto cleanup;
            }
            if (scratch.len > 0) {
                memcpy(res.data + res.len, scratch.data, scratch.len * sizeof(uint32_t));
                res.len += scratch.len;
            }
            if (out_map != NULL) {
                for (size_t k = 0; k < origins.len; k++) {
                    map.data[map.len++] = (uint32_t)i + origins.data[k];
                }
            }
        } else {
            if (!u32_vec_reserve(&res, span) || (out_map != NULL && !u32_vec_reserve(&map, span))) {
                goto cleanup;
            }
            memcpy(res.data + res.len, cps + i, span * sizeof(uint32_t));
            res.len += span;
            if (out_map != NULL) {
                for (size_t k = i; k < j; k++) {
                    map.data[map.len++] = (uint32_t)k;
                }
            }
        }
        i = j;
    }
    if (!u32_vec_shrink(&res) || (out_map != NULL && !u32_vec_shrink(&map))) {
        goto cleanup;
    }
    u32_vec_free(&scratch);
    u32_vec_free(&origins);
    *out_cps = res.data;
    if (out_map != NULL) {
        *out_map = map.data;
    }
    *out_len = res.len;
    return FOLD_OK;

cleanup:
    u32_vec_free(&scratch);
    u32_vec_free(&origins);
    u32_vec_free(&map);
    u32_vec_free(&res);
    return status;
}

fold_status fold_normalize_nfc(const fold_tables *tables, const fold_allocator *alloc, const char *src, size_t src_len,
                               fold_result *out) {
    if (out == NULL || (src == NULL && src_len > 0)) {
        return FOLD_INVALID_ARGUMENT;
    }
    fold_allocator resolved_alloc = {0};
    fold_status status = fold_internal_resolve_alloc(alloc, &resolved_alloc);
    if (status != FOLD_OK) {
        return status;
    }
    const fold_tables *t = NULL;
    status = fold_internal_resolve_tables(tables, &t);
    if (status != FOLD_OK) {
        return status;
    }
    if (src_len > SIZE_MAX / sizeof(uint32_t)) {
        return FOLD_NO_MEMORY;
    }
    fold_decoded decoded;
    status = fold_internal_decode(t, &resolved_alloc, src, src_len, false, &decoded);
    if (status != FOLD_OK) {
        return status;
    }
    fold_out buf;
    fold_internal_out_init(&buf, &resolved_alloc, false, src_len);
    for (size_t i = 0; i < decoded.len; i++) {
        if (!fold_internal_out_put_cp(&buf, decoded.cps[i], 0)) {
            break;
        }
    }
    status = fold_internal_out_take(&buf, out);
    fold_internal_decoded_free(&resolved_alloc, &decoded);
    return status;
}
