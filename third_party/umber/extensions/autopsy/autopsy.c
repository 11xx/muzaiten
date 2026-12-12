/* umber autopsy extension: .umbf frame capture I/O, leave-one-out ablation engine,
 * JSON codec and report differ. Built against include/umber.h alone. */
#if defined(__linux__)
#define _XOPEN_SOURCE 700
#endif
#include "autopsy.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

enum {
    HEADER_BYTES = 48,
    MAX_CAPTURE_FILE_BYTES = 512u << 20,
    MAX_SIDE = 65536,
    MAX_IMAGE_SIDE = 16384,
    MAX_NAMES = 65536,
    MAX_FRAMES = 65536,
    MAX_NAME_LEN = 4096,
    MAX_FACE_BYTES = 64u << 20,
    MAX_CMDS_PER_FRAME = 1u << 20,
    MAX_CLIPS_PER_FRAME = 65535,
    MAX_LENSES_PER_FRAME = 65536,
    MAX_MATERIALS_PER_FRAME = 65536,
    MAX_PLACEMENTS_PER_FRAME = 65536,
    MAX_TEXT_POOL = 64u << 20,
    MAX_JSON_ELEMS = 65536,
    V3_META_FIXED_BYTES = 36,
    V3_MATERIAL_RECORD_BYTES_BASE = 196,
    V3_MATERIAL_RECORD_BYTES = 200,
    V3_PLACEMENT_RECORD_BYTES = 84,
    V4_PLACEMENT_RECORD_BYTES = 88,
    V3_STUDIO_RECORD_BYTES = 232,
    VALID_MATERIAL_FLAGS = UMBER_MATERIAL_FLAG_EXACT | UMBER_MATERIAL_FLAG_ANCHOR_ELEMENT |
        UMBER_MATERIAL_FLAG_TINT_OVERRIDE | UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE | UMBER_MATERIAL_FLAG_MITRED_CORNERS,
    VALID_MATERIAL_ABLATION = UMBER_ABLATE_NO_SPECULAR | UMBER_ABLATE_NO_DOME | UMBER_ABLATE_NO_RIM_LIGHT |
        UMBER_ABLATE_FORCE_FALLBACK,
    VALID_OPTIMIZER_DISABLE = UMBER_OPT_NO_BATCH | UMBER_OPT_NO_OCCLUSION | UMBER_OPT_NO_COALESCE |
        UMBER_OPT_NO_MATERIAL_COMPACT,
    VALID_CAPTURE_FLAGS = UMBER_CAPTURE_FLAG_FACE_DEDUP,
    DEFAULT_ROUNDS = 7,
    DEFAULT_WARMUP = 3,
    DEFAULT_TOP_ELEMENTS = 16,
};

static const uint16_t ABLATED_KINDS[UMBER_STAT_KINDS] = {
    UMBER_FILL, UMBER_GRADIENT, UMBER_BORDER, UMBER_ARC,   UMBER_SHADOW,
    UMBER_TEXT, UMBER_IMAGE,    UMBER_LENS,   UMBER_PUNCH, UMBER_MATERIAL,
};

static const uint64_t DEFAULT_SEED = UINT64_C(0x554d42464155544f);
static const char *const SPAN_NAMES[UMBER_SPANS] = {
    "intake", "batch", "upload", "record", "submit", "present", "wait",
};
static const char *const STAT_KIND_NAMES[UMBER_STAT_KINDS] = {
    "fill", "gradient", "border", "arc", "shadow", "image", "glyph", "lens", "punch", "material",
};
static const char *const PASS_NAMES[UMBER_AUTOPSY_PASS_COUNT] = {
    "upload", "main", "lens-down", "lens-blur-x", "lens-blur-y", "present", "readback", "other",
};

#if defined(__GNUC__) || defined(__clang__)
static void set_why(char *why, size_t why_size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#endif

static void set_why(char *why, size_t why_size, const char *fmt, ...) {
    if (why == NULL || why_size == 0) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(why, why_size, fmt, args);
    va_end(args);
}

typedef struct u128_sum {
    uint64_t hi;
    uint64_t lo;
} u128_sum;

static void u128_add(u128_sum *acc, uint64_t v) {
    uint64_t next = acc->lo + v;
    if (next < acc->lo) {
        acc->hi++;
    }
    acc->lo = next;
}

static uint64_t u128_div_u32(u128_sum sum, uint32_t denom, bool round_nearest) {
    if (denom == 0) {
        return 0;
    }
    if (round_nearest) {
        u128_add(&sum, denom / 2u);
    }
    if (sum.hi >= (uint64_t)denom) {
        return UINT64_MAX;
    }
    uint64_t q = 0;
    uint64_t r = sum.hi;
    for (int bit = 63; bit >= 0; bit--) {
        uint64_t in = (sum.lo >> bit) & 1u;
        uint64_t carry = r >> 63;
        r = (r << 1) | in;
        if (carry || r >= (uint64_t)denom) {
            r -= (uint64_t)denom;
            q |= UINT64_C(1) << bit;
        }
    }
    return q;
}

static uint32_t u128_mean_u32(u128_sum sum, uint32_t denom) {
    uint64_t v = u128_div_u32(sum, denom, true);
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

static double u128_to_double(u128_sum s) {
    return ldexp((double)s.hi, 64) + (double)s.lo;
}

static size_t utf8_codepoint_len(const uint8_t *s, size_t len) {
    if (len == 0) {
        return 0;
    }
    uint8_t c0 = s[0];
    if (c0 < 0x80u) {
        return 1;
    }
    if (c0 >= 0xc2u && c0 <= 0xdfu) {
        return (len >= 2 && (s[1] & 0xc0u) == 0x80u) ? 2 : 0;
    }
    if (c0 >= 0xe0u && c0 <= 0xefu) {
        if (len < 3 || (s[1] & 0xc0u) != 0x80u || (s[2] & 0xc0u) != 0x80u || (c0 == 0xe0u && s[1] < 0xa0u) ||
            (c0 == 0xedu && s[1] >= 0xa0u)) {
            return 0;
        }
        return 3;
    }
    if (c0 >= 0xf0u && c0 <= 0xf4u) {
        if (len < 4 || (s[1] & 0xc0u) != 0x80u || (s[2] & 0xc0u) != 0x80u || (s[3] & 0xc0u) != 0x80u ||
            (c0 == 0xf0u && s[1] < 0x90u) || (c0 == 0xf4u && s[1] > 0x8fu)) {
            return 0;
        }
        return 4;
    }
    return 0;
}

static size_t utf8_seq_len(const uint8_t *s, size_t len) {
    if (len == 0 || s[0] == 0) {
        return 0;
    }
    return utf8_codepoint_len(s, len);
}

static bool valid_utf8_no_nul(const uint8_t *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        size_t n = utf8_seq_len(s + i, len - i);
        if (n == 0) {
            return false;
        }
        i += n;
    }
    return true;
}

static bool valid_utf8_slice(const uint8_t *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        size_t n = utf8_codepoint_len(s + i, len - i);
        if (n == 0) {
            return false;
        }
        i += n;
    }
    return true;
}

static uint64_t sat_add_u64(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

static int32_t clamp_i32(int64_t v) {
    return v < INT32_MIN ? INT32_MIN : v > INT32_MAX ? INT32_MAX : (int32_t)v;
}

static void copy_utf8_trunc(char *dst, size_t cap, const char *src) {
    if (cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    size_t n = len < cap - 1 ? len : cap - 1;
    if (len > n) {
        while (n > 0 && ((unsigned char)src[n] & 0xc0u) == 0x80u) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static uint64_t fnv1a64(const uint8_t *data, size_t n) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < n; i++) {
        h = (h ^ data[i]) * UINT64_C(0x100000001b3);
    }
    return h;
}

const char *umber_autopsy_kind_name(uint16_t kind) {
    switch (kind) {
    case UMBER_FILL:
        return "fill";
    case UMBER_GRADIENT:
        return "gradient";
    case UMBER_BORDER:
        return "border";
    case UMBER_ARC:
        return "arc";
    case UMBER_SHADOW:
        return "shadow";
    case UMBER_TEXT:
        return "text";
    case UMBER_IMAGE:
        return "image";
    case UMBER_LENS:
        return "lens";
    case UMBER_PUNCH:
        return "punch";
    case UMBER_TURN:
        return "turn";
    case UMBER_MATERIAL:
        return "material";
    default:
        return "unknown";
    }
}

int umber_autopsy_parse_kind(const char *name, uint16_t *out) {
    if (name == NULL || out == NULL) {
        return 0;
    }
    if (strcmp(name, "glyph") == 0) {
        *out = UMBER_TEXT;
        return 1;
    }
    if (strcmp(name, "material") == 0) {
        *out = UMBER_MATERIAL;
        return 1;
    }
    for (uint16_t k = UMBER_FILL; k <= UMBER_PUNCH; k++) {
        if (strcmp(name, umber_autopsy_kind_name(k)) == 0) {
            *out = k;
            return 1;
        }
    }
    return 0;
}

const char *umber_autopsy_pass_name(umber_autopsy_pass_kind pass) {
    return (unsigned)pass < UMBER_AUTOPSY_PASS_COUNT ? PASS_NAMES[pass] : "other";
}

const char *umber_autopsy_glass_name(umber_glass glass) {
    switch (glass) {
    case UMBER_GLASS_FULL:
        return "full";
    case UMBER_GLASS_REDUCED:
        return "reduced";
    case UMBER_GLASS_FALLBACK:
        return "fallback";
    default:
        return "full";
    }
}

int umber_autopsy_parse_glass(const char *name, umber_glass *out) {
    if (name == NULL || out == NULL) {
        return 0;
    }
    if (strcmp(name, "full") == 0) {
        *out = UMBER_GLASS_FULL;
        return 1;
    }
    if (strcmp(name, "reduced") == 0) {
        *out = UMBER_GLASS_REDUCED;
        return 1;
    }
    if (strcmp(name, "fallback") == 0) {
        *out = UMBER_GLASS_FALLBACK;
        return 1;
    }
    return 0;
}

static bool parse_optimizer_token(const char *tok, size_t len, uint32_t *bit_out) {
    if (len == 3 && memcmp(tok, "all", 3) == 0) {
        *bit_out = 0u;
        return true;
    }
    if (len == 4 && memcmp(tok, "none", 4) == 0) {
        *bit_out = VALID_OPTIMIZER_DISABLE;
        return true;
    }
    if (len == 8 && memcmp(tok, "no-batch", 8) == 0) {
        *bit_out = UMBER_OPT_NO_BATCH;
        return true;
    }
    if (len == 12 && memcmp(tok, "no-occlusion", 12) == 0) {
        *bit_out = UMBER_OPT_NO_OCCLUSION;
        return true;
    }
    if (len == 11 && memcmp(tok, "no-coalesce", 11) == 0) {
        *bit_out = UMBER_OPT_NO_COALESCE;
        return true;
    }
    if (len == 19 && memcmp(tok, "no-material-compact", 19) == 0) {
        *bit_out = UMBER_OPT_NO_MATERIAL_COMPACT;
        return true;
    }
    return false;
}

int umber_autopsy_parse_optimizer(const char *name, uint32_t *out_mask) {
    if (name == NULL || name[0] == '\0' || out_mask == NULL) {
        return 0;
    }
    uint32_t mask = 0u;
    uint32_t parts = 0u;
    const char *p = name;
    while (*p != '\0') {
        const char *plus = strchr(p, '+');
        size_t len = plus != NULL ? (size_t)(plus - p) : strlen(p);
        uint32_t bit = 0u;
        if (len == 0 || !parse_optimizer_token(p, len, &bit)) {
            return 0;
        }
        if (bit == 0u && (parts > 0 || plus != NULL)) {
            return 0;
        }
        mask |= bit;
        parts++;
        if (plus == NULL) {
            break;
        }
        p = plus + 1;
        if (*p == '\0') {
            return 0;
        }
    }
    *out_mask = mask;
    return 1;
}

static umber_autopsy_pass_kind pass_bucket_of(const char *name) {
    for (int i = 0; i < UMBER_AUTOPSY_PASS_OTHER; i++) {
        if (strcmp(name, PASS_NAMES[i]) == 0) {
            return (umber_autopsy_pass_kind)i;
        }
    }
    return UMBER_AUTOPSY_PASS_OTHER;
}

static int pass_exact_index(const char *name) {
    for (int i = 0; i < UMBER_AUTOPSY_PASS_COUNT; i++) {
        if (strcmp(name, PASS_NAMES[i]) == 0) {
            return i;
        }
    }
    return -1;
}

static umber_stat_kind stat_kind_of_cmd(uint16_t kind) {
    switch (kind) {
    case UMBER_GRADIENT:
        return UMBER_STAT_GRADIENT;
    case UMBER_BORDER:
        return UMBER_STAT_BORDER;
    case UMBER_ARC:
        return UMBER_STAT_ARC;
    case UMBER_SHADOW:
        return UMBER_STAT_SHADOW;
    case UMBER_IMAGE:
        return UMBER_STAT_IMAGE;
    case UMBER_TEXT:
        return UMBER_STAT_GLYPH;
    case UMBER_LENS:
        return UMBER_STAT_LENS;
    case UMBER_PUNCH:
        return UMBER_STAT_PUNCH;
    case UMBER_MATERIAL:
        return UMBER_STAT_MATERIAL;
    default:
        return UMBER_STAT_FILL;
    }
}

typedef struct byte_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
    size_t limit;
    bool oom;
    bool over_limit;
} byte_buf;

static bool buf_reserve(byte_buf *b, size_t extra) {
    if (b->oom || b->over_limit) {
        return false;
    }
    if (extra > SIZE_MAX - b->len) {
        b->over_limit = true;
        return false;
    }
    size_t need = b->len + extra;
    if (b->limit > 0 && need > b->limit) {
        b->over_limit = true;
        return false;
    }
    if (need <= b->cap) {
        return true;
    }
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    if (b->limit > 0 && cap > b->limit) {
        cap = b->limit;
    }
    uint8_t *grown = realloc(b->data, cap);
    if (grown == NULL) {
        b->oom = true;
        return false;
    }
    b->data = grown;
    b->cap = cap;
    return true;
}

static void buf_bytes(byte_buf *b, const void *src, size_t n) {
    if (n > 0 && buf_reserve(b, n)) {
        memcpy(b->data + b->len, src, n);
        b->len += n;
    }
}

static void buf_u8(byte_buf *b, uint8_t v) {
    buf_bytes(b, &v, 1);
}

static void buf_u16(byte_buf *b, uint16_t v) {
    uint8_t le[2] = {(uint8_t)(v & 0xffu), (uint8_t)((v >> 8) & 0xffu)};
    buf_bytes(b, le, sizeof le);
}

static void buf_u32(byte_buf *b, uint32_t v) {
    uint8_t le[4] = {(uint8_t)(v & 0xffu), (uint8_t)((v >> 8) & 0xffu), (uint8_t)((v >> 16) & 0xffu),
                     (uint8_t)((v >> 24) & 0xffu)};
    buf_bytes(b, le, sizeof le);
}

static void buf_u64(byte_buf *b, uint64_t v) {
    buf_u32(b, (uint32_t)(v & 0xffffffffu));
    buf_u32(b, (uint32_t)(v >> 32));
}

static void buf_i32(byte_buf *b, int32_t v) {
    uint32_t u;
    memcpy(&u, &v, sizeof u);
    buf_u32(b, u);
}

static void buf_i64(byte_buf *b, int64_t v) {
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    buf_u64(b, u);
}

static void buf_f32(byte_buf *b, float v) {
    uint32_t u;
    memcpy(&u, &v, sizeof u);
    buf_u32(b, u);
}

static void buf_f32_arr(byte_buf *b, const float *v, int count) {
    for (int i = 0; i < count; i++) {
        buf_f32(b, v[i]);
    }
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t ua = *(const uint32_t *)a;
    uint32_t ub = *(const uint32_t *)b;
    return ua < ub ? -1 : ua > ub ? 1 : 0;
}

typedef struct byte_cur {
    const uint8_t *data;
    size_t len;
    size_t pos;
} byte_cur;

static bool cur_take(byte_cur *c, void *dst, size_t n) {
    if (n > c->len - c->pos) {
        return false;
    }
    if (n > 0 && dst != NULL) {
        memcpy(dst, c->data + c->pos, n);
    }
    c->pos += n;
    return true;
}

static bool cur_u8(byte_cur *c, uint8_t *out) {
    return cur_take(c, out, 1);
}

static bool cur_u16(byte_cur *c, uint16_t *out) {
    uint8_t le[2];
    if (!cur_take(c, le, sizeof le)) {
        return false;
    }
    *out = (uint16_t)((uint16_t)le[0] | ((uint16_t)le[1] << 8));
    return true;
}

static bool cur_u32(byte_cur *c, uint32_t *out) {
    uint8_t le[4];
    if (!cur_take(c, le, sizeof le)) {
        return false;
    }
    *out = (uint32_t)le[0] | ((uint32_t)le[1] << 8) | ((uint32_t)le[2] << 16) | ((uint32_t)le[3] << 24);
    return true;
}

static bool cur_u64(byte_cur *c, uint64_t *out) {
    uint32_t lo = 0, hi = 0;
    if (!cur_u32(c, &lo) || !cur_u32(c, &hi)) {
        return false;
    }
    *out = (uint64_t)lo | ((uint64_t)hi << 32);
    return true;
}

static bool cur_i32(byte_cur *c, int32_t *out) {
    uint32_t u = 0;
    if (!cur_u32(c, &u)) {
        return false;
    }
    memcpy(out, &u, sizeof *out);
    return true;
}

static bool cur_i64(byte_cur *c, int64_t *out) {
    uint64_t u = 0;
    if (!cur_u64(c, &u)) {
        return false;
    }
    memcpy(out, &u, sizeof *out);
    return true;
}

static bool cur_f32(byte_cur *c, float *out) {
    uint32_t u = 0;
    if (!cur_u32(c, &u)) {
        return false;
    }
    memcpy(out, &u, sizeof *out);
    return true;
}

static bool cur_f32_arr(byte_cur *c, float *out, int count) {
    for (int i = 0; i < count; i++) {
        if (!cur_f32(c, &out[i])) {
            return false;
        }
    }
    return true;
}

static bool read_file_bytes(const char *path, uint8_t **out, size_t *out_size, size_t limit, char *why,
                            size_t why_size) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        set_why(why, why_size, "open %s: %s", path, strerror(errno));
        return false;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        set_why(why, why_size, "seek %s: %s", path, strerror(errno));
        fclose(f);
        return false;
    }
    long sz = ftell(f);
    if (sz < 0 || (uint64_t)sz > (uint64_t)limit) {
        set_why(why, why_size, "file %s size is invalid or exceeds limit", path);
        fclose(f);
        return false;
    }
    rewind(f);
    size_t n = (size_t)sz;
    uint8_t *buf = malloc(n ? n : 1);
    if (buf == NULL) {
        set_why(why, why_size, "out of memory reading %s", path);
        fclose(f);
        return false;
    }
    if (n > 0 && fread(buf, 1, n, f) != n) {
        set_why(why, why_size, "read %s: short read", path);
        free(buf);
        fclose(f);
        return false;
    }
    fclose(f);
    *out = buf;
    *out_size = n;
    return true;
}

static bool valid_backdrop_ref(uint32_t backdrop, uint32_t cmd_count) {
    return backdrop <= cmd_count || backdrop == UMBER_BACKDROP_SCREEN;
}

static bool validate_frame_clips_and_lenses(const umber_frame *fr, uint32_t idx, bool *uses_v2, bool *uses_v4,
                                            char *why, size_t why_size) {
    if (fr->count > MAX_CMDS_PER_FRAME || fr->clip_count > MAX_CLIPS_PER_FRAME ||
        fr->lens_count > MAX_LENSES_PER_FRAME || (fr->count > 0 && fr->commands == NULL) ||
        (fr->clip_count > 0 && fr->clips == NULL) || (fr->lens_count > 0 && fr->lenses == NULL)) {
        set_why(why, why_size, "frame %u counts or arrays are invalid", idx);
        return false;
    }
    for (uint32_t c = 0; c < fr->clip_count; c++) {
        int32_t x = fr->clips[4 * c + 0], y = fr->clips[4 * c + 1];
        int32_t w = fr->clips[4 * c + 2], h = fr->clips[4 * c + 3];
        int64_t x1 = (int64_t)x + (int64_t)w;
        int64_t y1 = (int64_t)y + (int64_t)h;
        if (w < 0 || h < 0 || x1 < INT32_MIN || x1 > INT32_MAX || y1 < INT32_MIN || y1 > INT32_MAX) {
            set_why(why, why_size, "frame %u clip %u has invalid bounds", idx, c);
            return false;
        }
    }
    for (uint32_t l = 0; l < fr->lens_count; l++) {
        const umber_lens *ln = &fr->lenses[l];
        bool finite = isfinite(ln->deviation) && isfinite(ln->reach) && isfinite(ln->band) && isfinite(ln->scatter) &&
                      isfinite(ln->vivid) && isfinite(ln->opacity) && isfinite(ln->fold) && isfinite(ln->waist) &&
                      isfinite(ln->span) && isfinite(ln->tint[0]) && isfinite(ln->tint[1]) && isfinite(ln->tint[2]) &&
                      isfinite(ln->tint[3]) && isfinite(ln->rim_curve);
        if (!finite || ln->deviation < 0.0f || ln->deviation > 1024.0f || fabsf(ln->reach) > 4096.0f ||
            ln->band < 0.0f || ln->band > 4096.0f || ln->scatter < 0.0f || ln->scatter > 4096.0f ||
            ln->opacity < 0.0f || ln->waist < 0.0f || ln->span < 0.0f || ln->rim_curve < 0.0f || ln->rim_curve > 1.0f ||
            !valid_backdrop_ref(ln->backdrop, fr->count) || ln->fallbacks > fr->count) {
            set_why(why, why_size, "frame %u lens %u has invalid parameters", idx, l);
            return false;
        }
        if (uses_v2 != NULL && ln->rim_curve != 0.0f) {
            *uses_v2 = true;
        }
        if (uses_v4 != NULL && (ln->backdrop == UMBER_BACKDROP_SCREEN || ln->reflect_sources != 0u)) {
            *uses_v4 = true;
        }
    }
    return true;
}

static bool all_finite_arr(const float *v, int count) {
    for (int i = 0; i < count; i++) {
        if (!isfinite(v[i])) {
            return false;
        }
    }
    return true;
}

static bool material_transmissive(const umber_material *m) {
    return m != NULL && isfinite(m->transmission) && m->transmission > 0.0f;
}

static bool validate_one_material(const umber_material *m) {
    bool finite = all_finite_arr(m->base_colour, 4) && isfinite(m->metallic) && isfinite(m->roughness) &&
                  all_finite_arr(m->emission, 4) && isfinite(m->emission_glow) && isfinite(m->transmission) &&
                  isfinite(m->frost) && isfinite(m->refraction) && isfinite(m->ior) &&
                  all_finite_arr(m->absorption, 4) && isfinite(m->rim_band) && isfinite(m->rim_curve) &&
                  isfinite(m->edge_gain) && isfinite(m->rim_scatter) && isfinite(m->rim_softness) &&
                  isfinite(m->vivid) && all_finite_arr(m->tint, 4) && all_finite_arr(m->rim_light_colour, 4) &&
                  all_finite_arr(m->rim_light_colour2, 4) && isfinite(m->rim_light_width) &&
                  isfinite(m->rim_light_angle) && isfinite(m->rim_light_tail) && isfinite(m->studio_gain) &&
                  isfinite(m->elevation) && isfinite(m->bulge) && all_finite_arr(m->fallback_colour, 4);
    bool enums_ok = (m->frost_space == UMBER_FROST_LINEAR || m->frost_space == UMBER_FROST_EXACT) &&
                    (m->light_anchor == UMBER_ANCHOR_SCREEN || m->light_anchor == UMBER_ANCHOR_ELEMENT);
    if (!finite || !enums_ok || (m->flags & ~VALID_MATERIAL_FLAGS) != 0 || m->metallic < 0.0f || m->metallic > 1.0f ||
        m->roughness < 0.0f || m->roughness > 1.0f || m->emission_glow < 0.0f || m->emission_glow > 4096.0f ||
        m->transmission < 0.0f || m->transmission > 1.0f || m->frost < 0.0f || m->frost > 1024.0f ||
        fabsf(m->refraction) > 4096.0f || m->ior < 0.0f || m->ior > 16.0f || m->absorption[0] < 0.0f ||
        m->absorption[1] < 0.0f || m->absorption[2] < 0.0f || m->rim_band < 0.0f || m->rim_band > 4096.0f ||
        m->rim_curve < 0.0f || m->rim_curve > 1.0f || m->edge_gain < 0.0f || m->edge_gain > 1.0f ||
        m->rim_scatter < 0.0f || m->rim_scatter > 4096.0f || m->rim_softness < 0.0f || m->rim_softness > 4096.0f ||
        m->rim_light_width < 0.0f || m->rim_light_width > 4096.0f || m->rim_light_tail < 0.0f ||
        m->rim_light_tail > 1.0f || m->studio_gain < 0.0f || m->elevation < 0.0f || m->elevation > 4096.0f) {
        return false;
    }
    return true;
}

static bool validate_one_placement(const umber_material_placement *p, uint32_t mat_count, uint32_t cmd_count) {
    bool finite = isfinite(p->opacity) && isfinite(p->fold) && isfinite(p->waist) && isfinite(p->span) &&
                  all_finite_arr(p->tint, 4) && all_finite_arr(p->rim_light_colour, 4) &&
                  all_finite_arr(p->rim_light_colour2, 4) && isfinite(p->rim_light_angle);
    if (!finite || p->material >= mat_count || !valid_backdrop_ref(p->backdrop, cmd_count) ||
        p->fallbacks > cmd_count || (p->flags & ~VALID_MATERIAL_FLAGS) != 0 || p->opacity < 0.0f || p->waist < 0.0f ||
        p->span < 0.0f) {
        return false;
    }
    return true;
}

static bool validate_studio(const umber_studio *st) {
    if (st->light_count > UMBER_MAX_STUDIO_LIGHTS) {
        return false;
    }
    for (int i = 0; i < UMBER_MAX_STUDIO_LIGHTS; i++) {
        const umber_material_light *l = &st->lights[i];
        if (!all_finite_arr(l->dir, 3) || !all_finite_arr(l->right, 3) || !isfinite(l->half_angle_x) ||
            !isfinite(l->half_angle_y) || !all_finite_arr(l->radiance, 3) || l->half_angle_x < 0.0f ||
            l->half_angle_y < 0.0f || l->radiance[0] < 0.0f || l->radiance[1] < 0.0f || l->radiance[2] < 0.0f) {
            return false;
        }
    }
    if (!all_finite_arr(st->ambient_zenith, 3) || !all_finite_arr(st->ambient_horizon, 3) ||
        !all_finite_arr(st->ambient_nadir, 3) || !all_finite_arr(st->shadow_dir, 2) ||
        !isfinite(st->shadow_blur_scale) || !isfinite(st->shadow_alpha) || st->ambient_zenith[0] < 0.0f ||
        st->ambient_zenith[1] < 0.0f || st->ambient_zenith[2] < 0.0f || st->ambient_horizon[0] < 0.0f ||
        st->ambient_horizon[1] < 0.0f || st->ambient_horizon[2] < 0.0f || st->ambient_nadir[0] < 0.0f ||
        st->ambient_nadir[1] < 0.0f || st->ambient_nadir[2] < 0.0f || st->shadow_blur_scale < 0.0f ||
        st->shadow_alpha < 0.0f || st->shadow_alpha > 1.0f) {
        return false;
    }
    return true;
}

static bool validate_frame_materials(const umber_frame *fr, uint32_t idx, bool *uses_v3, bool *uses_v4, char *why,
                                     size_t why_size) {
    if (fr->material_count > MAX_MATERIALS_PER_FRAME || fr->placement_count > MAX_PLACEMENTS_PER_FRAME ||
        (fr->material_count > 0 && fr->materials == NULL) || (fr->placement_count > 0 && fr->placements == NULL)) {
        set_why(why, why_size, "frame %u material or placement arrays are invalid", idx);
        return false;
    }
    for (uint32_t m = 0; m < fr->material_count; m++) {
        if (!validate_one_material(&fr->materials[m])) {
            set_why(why, why_size, "frame %u material %u has invalid parameters", idx, m);
            return false;
        }
    }
    for (uint32_t p = 0; p < fr->placement_count; p++) {
        if (!validate_one_placement(&fr->placements[p], fr->material_count, fr->count)) {
            set_why(why, why_size, "frame %u placement %u has invalid parameters", idx, p);
            return false;
        }
        if (uses_v4 != NULL &&
            (fr->placements[p].backdrop == UMBER_BACKDROP_SCREEN || fr->placements[p].reflect_sources != 0u)) {
            *uses_v4 = true;
        }
    }
    if (fr->studio != NULL && !validate_studio(fr->studio)) {
        set_why(why, why_size, "frame %u studio has invalid parameters", idx);
        return false;
    }
    if (uses_v3 != NULL && (fr->material_count > 0 || fr->placement_count > 0 || fr->studio != NULL)) {
        *uses_v3 = true;
    }
    return true;
}

static bool validate_one_command(const umber_frame *fr, uint32_t idx, uint32_t k,
                                 const bool has_image[UMBER_MAX_IMAGES + 1], bool *uses_v2, bool *uses_v3,
                                 bool *uses_v4, char *why, size_t why_size) {
    const umber_command *cmd = &fr->commands[k];
    if (cmd->kind < UMBER_FILL || cmd->kind > UMBER_MATERIAL || cmd->clip > fr->clip_count) {
        set_why(why, why_size, "frame %u command %u has invalid kind or clip", idx, k);
        return false;
    }
    bool finite = isfinite(cmd->x) && isfinite(cmd->y) && isfinite(cmd->w) && isfinite(cmd->h) &&
                  isfinite(cmd->radii[0]) && isfinite(cmd->radii[1]) && isfinite(cmd->radii[2]) &&
                  isfinite(cmd->radii[3]) && isfinite(cmd->p[0]) && isfinite(cmd->p[1]) && isfinite(cmd->p[2]) &&
                  isfinite(cmd->p[3]);
    if (!finite || fabsf(cmd->x) > 1e6f || fabsf(cmd->y) > 1e6f || cmd->w < 0.0f || cmd->w > 1e6f || cmd->h < 0.0f ||
        cmd->h > 1e6f || cmd->radii[0] < 0.0f || cmd->radii[0] > 1e6f || cmd->radii[1] < 0.0f || cmd->radii[1] > 1e6f ||
        cmd->radii[2] < 0.0f || cmd->radii[2] > 1e6f || cmd->radii[3] < 0.0f || cmd->radii[3] > 1e6f) {
        set_why(why, why_size, "frame %u command %u has unsafe geometry", idx, k);
        return false;
    }
    if (cmd->kind == UMBER_TEXT) {
        if (cmd->ref >= (uint32_t)INT_MAX || cmd->p[0] <= 0.0f || cmd->p[0] > 4096.0f || cmd->p[1] < -1e6f ||
            cmd->p[1] > 1e6f || cmd->length > MAX_TEXT_POOL || (cmd->length > 0 && cmd->text == NULL) ||
            (cmd->length > 0 && !valid_utf8_slice((const uint8_t *)cmd->text, cmd->length))) {
            set_why(why, why_size, "frame %u command %u has invalid text or UTF-8", idx, k);
            return false;
        }
    } else if (cmd->length != 0) {
        set_why(why, why_size, "frame %u command %u has non-text length", idx, k);
        return false;
    }
    if (cmd->kind == UMBER_IMAGE && (cmd->ref < 1 || cmd->ref > UMBER_MAX_IMAGES || !has_image[cmd->ref])) {
        set_why(why, why_size, "frame %u command %u references missing image %u", idx, k, cmd->ref);
        return false;
    }
    uint32_t tail = fr->count - (k + 1);
    if (cmd->kind == UMBER_LENS && (cmd->ref >= fr->lens_count || fr->lenses[cmd->ref].fallbacks > tail)) {
        set_why(why, why_size, "frame %u command %u has invalid lens index or fallback span", idx, k);
        return false;
    }
    if (cmd->kind == UMBER_MATERIAL) {
        if (cmd->ref >= fr->placement_count || fr->placements[cmd->ref].material >= fr->material_count ||
            fr->placements[cmd->ref].fallbacks > tail ||
            !valid_backdrop_ref(fr->placements[cmd->ref].backdrop, fr->count)) {
            set_why(why, why_size, "frame %u command %u has invalid material placement or fallback span", idx, k);
            return false;
        }
        if (uses_v3 != NULL) {
            *uses_v3 = true;
        }
    }
    if (cmd->kind == UMBER_TURN && cmd->ref > tail) {
        set_why(why, why_size, "frame %u command %u turn span exceeds frame", idx, k);
        return false;
    }
    if (uses_v2 != NULL && cmd->kind == UMBER_BORDER && cmd->p[2] != 0.0f) {
        *uses_v2 = true;
    }
    if (uses_v4 != NULL && (cmd->plane != 0u || cmd->reflect != 0u)) {
        *uses_v4 = true;
    }
    return true;
}

typedef struct face_est_blob {
    const void *data;
    size_t size;
    uint64_t hash;
    bool hashed;
} face_est_blob;

static bool face_data_matches_seen(face_est_blob *seen, uint32_t seen_count, const void *data, size_t size,
                                   uint64_t *hash_out, bool *hashed_out) {
    for (uint32_t j = 0; j < seen_count; j++) {
        if (seen[j].size == size && seen[j].data == data) {
            return true;
        }
    }
    uint64_t h = 0;
    bool hashed = false;
    for (uint32_t j = 0; j < seen_count; j++) {
        if (seen[j].size != size) {
            continue;
        }
        if (!hashed) {
            h = fnv1a64((const uint8_t *)data, size);
            hashed = true;
        }
        if (!seen[j].hashed) {
            seen[j].hash = fnv1a64((const uint8_t *)seen[j].data, seen[j].size);
            seen[j].hashed = true;
        }
        if (seen[j].hash == h && memcmp(seen[j].data, data, size) == 0) {
            return true;
        }
    }
    *hash_out = h;
    *hashed_out = hashed;
    return false;
}

static bool validate_capture_resources(const umber_capture *cap, bool has_image[UMBER_MAX_IMAGES + 1],
                                       uint64_t *total_out, char *why, size_t why_size) {
    uint64_t total = HEADER_BYTES;
    face_est_blob seen[UMBER_MAX_FACES];
    uint32_t seen_count = 0;
    for (uint32_t i = 0; i < cap->face_count; i++) {
        const umber_face *f = &cap->faces[i];
        if (f->index < 0 || f->weight < 0 || f->family < 0 || f->family == INT_MAX) {
            set_why(why, why_size, "face %u metadata is out of range", i);
            return false;
        }
        if (f->data != NULL) {
            if (f->size == 0 || f->size > MAX_FACE_BYTES) {
                set_why(why, why_size, "face %u size %zu out of range", i, f->size);
                return false;
            }
            uint64_t h = 0;
            bool hashed = false;
            if (face_data_matches_seen(seen, seen_count, f->data, f->size, &h, &hashed)) {
                total = sat_add_u64(total, 28u);
            } else {
                seen[seen_count++] = (face_est_blob){.data = f->data, .size = f->size, .hash = h, .hashed = hashed};
                total = sat_add_u64(total, 24u + f->size);
            }
        } else if (f->path == NULL) {
            set_why(why, why_size, "face %u has neither data nor path", i);
            return false;
        } else {
            bool dup_path = false;
            for (uint32_t j = 0; j < i; j++) {
                if (cap->faces[j].data == NULL && strcmp(cap->faces[j].path, f->path) == 0) {
                    dup_path = true;
                    break;
                }
            }
            total = sat_add_u64(total, dup_path ? 28u : 24u);
        }
    }
    for (uint32_t i = 0; i < cap->image_count; i++) {
        const umber_capture_image *im = &cap->images[i];
        if (im->ref < 1 || im->ref > UMBER_MAX_IMAGES || has_image[im->ref] || im->width < 1 || im->height < 1 ||
            im->width > MAX_IMAGE_SIDE || im->height > MAX_IMAGE_SIDE || im->rgba == NULL) {
            set_why(why, why_size, "image %u has invalid slot, duplicate ref, dimensions or pixels", i);
            return false;
        }
        has_image[im->ref] = true;
        total = sat_add_u64(total, 12u + (uint64_t)im->width * (uint64_t)im->height * 4u);
    }
    for (uint32_t i = 0; i < cap->name_count; i++) {
        const char *name = cap->names[i].name;
        size_t len = name != NULL ? strlen(name) : 0;
        if (len > MAX_NAME_LEN || (len > 0 && !valid_utf8_no_nul((const uint8_t *)name, len))) {
            set_why(why, why_size, "element name %u is invalid UTF-8 or exceeds %d bytes", i, MAX_NAME_LEN);
            return false;
        }
        total = sat_add_u64(total, 8u + len);
    }
    *total_out = total;
    return true;
}

static uint32_t capture_v3_mat_record_bytes(const umber_capture *cap) {
    for (uint32_t f = 0; f < cap->frame_count; f++) {
        const umber_frame *fr = &cap->frames[f];
        for (uint32_t m = 0; m < fr->material_count; m++) {
            if (fr->materials[m].rim_softness > 0.0f) {
                return V3_MATERIAL_RECORD_BYTES;
            }
        }
    }
    return V3_MATERIAL_RECORD_BYTES_BASE;
}

static bool validate_capture(const umber_capture *cap, bool enforce_file_limit, uint32_t *version_out, char *why,
                             size_t why_size) {
    if (cap == NULL || cap->width < 1 || cap->height < 1 || cap->width > MAX_SIDE || cap->height > MAX_SIDE ||
        cap->face_count > UMBER_MAX_FACES || cap->image_count > UMBER_MAX_IMAGES || cap->name_count > MAX_NAMES ||
        cap->frame_count < 1 || cap->frame_count > MAX_FRAMES || (cap->face_count > 0 && cap->faces == NULL) ||
        (cap->image_count > 0 && cap->images == NULL) || (cap->name_count > 0 && cap->names == NULL) ||
        cap->frames == NULL) {
        set_why(why, why_size, "invalid capture parameters");
        return false;
    }
    bool has_image[UMBER_MAX_IMAGES + 1] = {0};
    uint64_t total = 0;
    if (!validate_capture_resources(cap, has_image, &total, why, why_size)) {
        return false;
    }
    bool uses_v2 = false, uses_v3 = false, uses_v4 = false;
    uint32_t mat_rec_bytes = V3_MATERIAL_RECORD_BYTES_BASE;
    uint64_t total_lenses = 0, total_cmds = 0, total_places = 0, v3_mat_bytes = 0, total_mats = 0;
    for (uint32_t f = 0; f < cap->frame_count; f++) {
        const umber_frame *fr = &cap->frames[f];
        if (!validate_frame_clips_and_lenses(fr, f, &uses_v2, &uses_v4, why, why_size) ||
            !validate_frame_materials(fr, f, &uses_v3, &uses_v4, why, why_size)) {
            return false;
        }
        for (uint32_t m = 0; m < fr->material_count; m++) {
            if (fr->materials[m].rim_softness > 0.0f) {
                mat_rec_bytes = V3_MATERIAL_RECORD_BYTES;
            }
        }
        uint64_t pool = 0;
        for (uint32_t k = 0; k < fr->count; k++) {
            if (!validate_one_command(fr, f, k, has_image, &uses_v2, &uses_v3, &uses_v4, why, why_size)) {
                return false;
            }
            pool += fr->commands[k].length;
            if (pool > MAX_TEXT_POOL) {
                set_why(why, why_size, "frame %u text pool exceeds limit", f);
                return false;
            }
        }
        total_lenses = sat_add_u64(total_lenses, fr->lens_count);
        total_cmds = sat_add_u64(total_cmds, fr->count);
        total_places = sat_add_u64(total_places, fr->placement_count);
        total_mats = sat_add_u64(total_mats, fr->material_count);
        uint64_t frame_bytes =
            20u + (uint64_t)fr->clip_count * 16u + (uint64_t)fr->lens_count * 60u + (uint64_t)fr->count * 76u + pool;
        total = sat_add_u64(total, frame_bytes);
        uint64_t mat_sec = 16u + (uint64_t)fr->placement_count * V3_PLACEMENT_RECORD_BYTES +
                           (fr->studio != NULL ? V3_STUDIO_RECORD_BYTES : 0u);
        v3_mat_bytes = sat_add_u64(v3_mat_bytes, mat_sec);
    }
    uint64_t mat_payload = total_mats > UINT64_MAX / mat_rec_bytes ? UINT64_MAX : total_mats * mat_rec_bytes;
    v3_mat_bytes = sat_add_u64(v3_mat_bytes, mat_payload);
    uint32_t ver =
        uses_v4 ? UMBER_CAPTURE_VERSION_V4
                : (uses_v3 ? UMBER_CAPTURE_VERSION_V3 : (uses_v2 ? UMBER_CAPTURE_VERSION_V2 : UMBER_CAPTURE_VERSION));
    if (ver >= UMBER_CAPTURE_VERSION_V2) {
        total = sat_add_u64(total, total_lenses > UINT64_MAX / 4u ? UINT64_MAX : total_lenses * 4u);
    }
    if (ver >= UMBER_CAPTURE_VERSION_V3) {
        total = sat_add_u64(total, 4u + V3_META_FIXED_BYTES);
        total = sat_add_u64(total, v3_mat_bytes);
    }
    if (ver >= UMBER_CAPTURE_VERSION_V4) {
        total = sat_add_u64(total, total_lenses > UINT64_MAX / 4u ? UINT64_MAX : total_lenses * 4u);
        total = sat_add_u64(total, total_cmds > UINT64_MAX / 4u ? UINT64_MAX : total_cmds * 4u);
        total = sat_add_u64(total, total_places > UINT64_MAX / 4u ? UINT64_MAX : total_places * 4u);
    }
    if (enforce_file_limit && total > MAX_CAPTURE_FILE_BYTES) {
        set_why(why, why_size, "capture size exceeds %u-byte limit", (unsigned)MAX_CAPTURE_FILE_BYTES);
        return false;
    }
    if (version_out != NULL) {
        *version_out = ver;
    }
    return true;
}

static bool fail_buf_state(const byte_buf *b, const char *what, char *why, size_t why_size) {
    if (b->over_limit) {
        set_why(why, why_size, "capture exceeds %u-byte limit while serializing %s", (unsigned)MAX_CAPTURE_FILE_BYTES,
                what);
        return false;
    }
    if (b->oom) {
        set_why(why, why_size, "out of memory serializing %s", what);
        return false;
    }
    return true;
}

typedef struct written_face_blob {
    uint32_t face_idx;
    size_t buf_offset;
    size_t size;
    uint64_t hash;
    bool hashed;
    const void *src_data;
} written_face_blob;

static void buf_face_header(byte_buf *b, const umber_face *f, uint32_t data_size) {
    buf_i64(b, (int64_t)f->index);
    buf_i32(b, f->weight);
    buf_i32(b, f->family);
    buf_i32(b, f->group);
    buf_u32(b, data_size);
}

static bool find_written_face_blob(const byte_buf *b, written_face_blob *uniq, uint32_t uniq_count, const void *bytes,
                                   const void *src_data, size_t size, uint32_t *ref_out, uint64_t *hash_out,
                                   bool *hashed_out) {
    if (src_data != NULL) {
        for (uint32_t u = 0; u < uniq_count; u++) {
            if (uniq[u].size == size && uniq[u].src_data == src_data) {
                *ref_out = uniq[u].face_idx;
                return true;
            }
        }
    }
    uint64_t h = 0;
    bool hashed = false;
    for (uint32_t u = 0; u < uniq_count; u++) {
        if (uniq[u].size != size) {
            continue;
        }
        if (!hashed) {
            h = fnv1a64((const uint8_t *)bytes, size);
            hashed = true;
        }
        if (!uniq[u].hashed) {
            uniq[u].hash = fnv1a64(b->data + uniq[u].buf_offset, uniq[u].size);
            uniq[u].hashed = true;
        }
        if (uniq[u].hash == h && memcmp(bytes, b->data + uniq[u].buf_offset, size) == 0) {
            *ref_out = uniq[u].face_idx;
            return true;
        }
    }
    *hash_out = h;
    *hashed_out = hashed;
    return false;
}

static bool write_faces(byte_buf *b, const umber_capture *cap, bool *dedup_used_out, char *why, size_t why_size) {
    *dedup_used_out = false;
    written_face_blob uniq[UMBER_MAX_FACES];
    uint32_t face_ref[UMBER_MAX_FACES];
    uint32_t uniq_count = 0;
    for (uint32_t i = 0; i < cap->face_count; i++) {
        const umber_face *f = &cap->faces[i];
        bool matched = false;
        uint32_t ref = 0;
        if (f->data == NULL) {
            for (uint32_t j = 0; j < i; j++) {
                if (cap->faces[j].data == NULL && strcmp(cap->faces[j].path, f->path) == 0) {
                    matched = true;
                    ref = face_ref[j];
                    break;
                }
            }
        }
        uint8_t *loaded = NULL;
        const void *bytes = f->data;
        size_t size = f->size;
        uint64_t h = 0;
        bool hashed = false;
        if (!matched) {
            if (bytes == NULL) {
                if (!read_file_bytes(f->path, &loaded, &size, MAX_FACE_BYTES, why, why_size)) {
                    return false;
                }
                bytes = loaded;
            }
            if (size == 0 || size > MAX_FACE_BYTES) {
                free(loaded);
                set_why(why, why_size, "face %u size %zu exceeds capture limit", i, size);
                return false;
            }
            matched = find_written_face_blob(b, uniq, uniq_count, bytes, f->data, size, &ref, &h, &hashed);
        }
        if (matched) {
            free(loaded);
            if (!buf_reserve(b, 28u)) {
                return fail_buf_state(b, "faces", why, why_size);
            }
            buf_face_header(b, f, 0u);
            buf_u32(b, ref);
            face_ref[i] = ref;
            *dedup_used_out = true;
        } else {
            if (b->len > b->limit || b->limit - b->len < 24u || size > b->limit - b->len - 24u) {
                free(loaded);
                b->over_limit = true;
                return fail_buf_state(b, "faces", why, why_size);
            }
            if (!buf_reserve(b, 24u + size)) {
                free(loaded);
                return fail_buf_state(b, "faces", why, why_size);
            }
            buf_face_header(b, f, (uint32_t)size);
            size_t blob_off = b->len;
            buf_bytes(b, bytes, size);
            free(loaded);
            uniq[uniq_count++] = (written_face_blob){
                .face_idx = i,
                .buf_offset = blob_off,
                .size = size,
                .hash = h,
                .hashed = hashed,
                .src_data = f->data,
            };
            face_ref[i] = i;
        }
        if (!fail_buf_state(b, "faces", why, why_size)) {
            return false;
        }
    }
    return true;
}

static bool write_images_and_names(byte_buf *b, const umber_capture *cap, char *why, size_t why_size) {
    for (uint32_t i = 0; i < cap->image_count; i++) {
        const umber_capture_image *im = &cap->images[i];
        size_t bytes = (size_t)im->width * (size_t)im->height * 4;
        if (bytes > SIZE_MAX - 12u || !buf_reserve(b, 12u + bytes)) {
            b->over_limit = b->over_limit || bytes > SIZE_MAX - 12u;
            return fail_buf_state(b, "images", why, why_size);
        }
        buf_u32(b, im->ref);
        buf_u32(b, (uint32_t)im->width);
        buf_u32(b, (uint32_t)im->height);
        buf_bytes(b, im->rgba, bytes);
    }
    for (uint32_t i = 0; i < cap->name_count; i++) {
        const char *s = cap->names[i].name != NULL ? cap->names[i].name : "";
        size_t len = strlen(s);
        if (len > SIZE_MAX - 8u || !buf_reserve(b, 8u + len)) {
            b->over_limit = b->over_limit || len > SIZE_MAX - 8u;
            return fail_buf_state(b, "names", why, why_size);
        }
        buf_u32(b, cap->names[i].element);
        buf_u32(b, (uint32_t)len);
        buf_bytes(b, s, len);
    }
    return fail_buf_state(b, "images/names", why, why_size);
}

static bool collect_capture_refs(const umber_capture *cap, uint32_t **fams_out, uint32_t *fam_count_out,
                                 uint32_t **imgs_out, uint32_t *img_count_out) {
    *fams_out = NULL;
    *fam_count_out = 0;
    *imgs_out = NULL;
    *img_count_out = 0;
    bool seen_img[UMBER_MAX_IMAGES + 1] = {0};
    uint32_t *fams = NULL;
    uint32_t fam_n = 0, fam_cap = 0, img_n = 0;
    for (uint32_t f = 0; f < cap->frame_count; f++) {
        const umber_frame *fr = &cap->frames[f];
        for (uint32_t k = 0; k < fr->count; k++) {
            const umber_command *cmd = &fr->commands[k];
            if (cmd->kind == UMBER_TEXT) {
                if (fam_n == fam_cap) {
                    uint32_t nc = fam_cap ? fam_cap * 2u : 16u;
                    uint32_t *grown = realloc(fams, (size_t)nc * sizeof *grown);
                    if (grown == NULL) {
                        free(fams);
                        return false;
                    }
                    fams = grown;
                    fam_cap = nc;
                }
                fams[fam_n++] = cmd->ref;
            } else if (cmd->kind == UMBER_IMAGE && cmd->ref >= 1 && cmd->ref <= UMBER_MAX_IMAGES &&
                       !seen_img[cmd->ref]) {
                seen_img[cmd->ref] = true;
                img_n++;
            }
        }
    }
    if (fam_n > 1) {
        qsort(fams, fam_n, sizeof *fams, cmp_u32);
        uint32_t uniq = 1;
        for (uint32_t i = 1; i < fam_n; i++) {
            if (fams[i] != fams[uniq - 1]) {
                fams[uniq++] = fams[i];
            }
        }
        fam_n = uniq;
    }
    uint32_t *imgs = img_n > 0 ? malloc((size_t)img_n * sizeof *imgs) : NULL;
    if (img_n > 0 && imgs == NULL) {
        free(fams);
        return false;
    }
    uint32_t ii = 0;
    for (uint32_t s = 1; s <= UMBER_MAX_IMAGES; s++) {
        if (seen_img[s]) {
            imgs[ii++] = s;
        }
    }
    *fams_out = fams;
    *fam_count_out = fam_n;
    *imgs_out = imgs;
    *img_count_out = img_n;
    return true;
}

static bool write_v3_meta(byte_buf *b, const umber_capture *cap, uint32_t mat_rec_bytes, uint32_t place_rec_bytes,
                          char *why, size_t why_size) {
    uint32_t *fams = NULL, *imgs = NULL;
    uint32_t fam_n = 0, img_n = 0;
    if (!collect_capture_refs(cap, &fams, &fam_n, &imgs, &img_n)) {
        set_why(why, why_size, "out of memory collecting capture resource refs");
        return false;
    }
    uint64_t ref_bytes = ((uint64_t)fam_n + (uint64_t)img_n) * 4u;
    uint64_t meta_bytes = (uint64_t)V3_META_FIXED_BYTES + ref_bytes;
    if (meta_bytes > UINT32_MAX || meta_bytes + 4u > b->limit || !buf_reserve(b, (size_t)(meta_bytes + 4u))) {
        free(fams);
        free(imgs);
        b->over_limit = b->over_limit || meta_bytes + 4u > b->limit;
        return fail_buf_state(b, "capture metadata", why, why_size);
    }
    buf_u32(b, (uint32_t)meta_bytes);
    buf_u32(b, UMBER_VERSION_MAJOR);
    buf_u32(b, UMBER_VERSION_MINOR);
    buf_u32(b, UMBER_VERSION_PATCH);
    buf_u32(b, UMBER_VERSION_TWEAK);
    buf_u32(b, mat_rec_bytes);
    buf_u32(b, place_rec_bytes);
    buf_u32(b, V3_STUDIO_RECORD_BYTES);
    buf_u32(b, fam_n);
    for (uint32_t i = 0; i < fam_n; i++) {
        buf_u32(b, fams[i]);
    }
    buf_u32(b, img_n);
    for (uint32_t i = 0; i < img_n; i++) {
        buf_u32(b, imgs[i]);
    }
    free(fams);
    free(imgs);
    return fail_buf_state(b, "capture metadata", why, why_size);
}

static void write_material_record(byte_buf *b, const umber_material *m, uint32_t mat_rec_bytes) {
    buf_f32_arr(b, m->base_colour, 4);
    buf_f32(b, m->metallic);
    buf_f32(b, m->roughness);
    buf_f32_arr(b, m->emission, 4);
    buf_f32(b, m->emission_glow);
    buf_f32(b, m->transmission);
    buf_f32(b, m->frost);
    buf_u32(b, (uint32_t)m->frost_space);
    buf_f32(b, m->refraction);
    buf_f32(b, m->ior);
    buf_f32_arr(b, m->absorption, 4);
    buf_f32(b, m->rim_band);
    buf_f32(b, m->rim_curve);
    buf_f32(b, m->edge_gain);
    buf_f32(b, m->rim_scatter);
    buf_f32(b, m->vivid);
    buf_f32_arr(b, m->tint, 4);
    buf_u32(b, (uint32_t)m->light_anchor);
    buf_f32_arr(b, m->rim_light_colour, 4);
    buf_f32_arr(b, m->rim_light_colour2, 4);
    buf_f32(b, m->rim_light_width);
    buf_f32(b, m->rim_light_angle);
    buf_f32(b, m->rim_light_tail);
    buf_f32(b, m->studio_gain);
    buf_f32(b, m->elevation);
    buf_f32(b, m->bulge);
    buf_f32_arr(b, m->fallback_colour, 4);
    buf_u32(b, m->flags);
    if (mat_rec_bytes == V3_MATERIAL_RECORD_BYTES) {
        buf_f32(b, m->rim_softness);
    }
}

static void write_placement_record(byte_buf *b, const umber_material_placement *p, uint32_t place_rec_bytes) {
    buf_u32(b, p->material);
    buf_u32(b, p->backdrop);
    buf_u32(b, p->fallbacks);
    buf_u32(b, p->flags);
    buf_f32(b, p->opacity);
    buf_f32(b, p->fold);
    buf_f32(b, p->waist);
    buf_f32(b, p->span);
    buf_f32_arr(b, p->tint, 4);
    buf_f32_arr(b, p->rim_light_colour, 4);
    buf_f32_arr(b, p->rim_light_colour2, 4);
    buf_f32(b, p->rim_light_angle);
    if (place_rec_bytes == V4_PLACEMENT_RECORD_BYTES) {
        buf_u32(b, p->reflect_sources);
    }
}

static void write_studio_record(byte_buf *b, const umber_studio *st) {
    buf_u32(b, st->light_count);
    for (int i = 0; i < UMBER_MAX_STUDIO_LIGHTS; i++) {
        buf_f32_arr(b, st->lights[i].dir, 3);
        buf_f32_arr(b, st->lights[i].right, 3);
        buf_f32(b, st->lights[i].half_angle_x);
        buf_f32(b, st->lights[i].half_angle_y);
        buf_f32_arr(b, st->lights[i].radiance, 3);
    }
    buf_f32_arr(b, st->ambient_zenith, 3);
    buf_f32_arr(b, st->ambient_horizon, 3);
    buf_f32_arr(b, st->ambient_nadir, 3);
    buf_f32_arr(b, st->shadow_dir, 2);
    buf_f32(b, st->shadow_blur_scale);
    buf_f32(b, st->shadow_alpha);
}

static bool write_frame_materials(byte_buf *b, const umber_frame *fr, uint32_t mat_rec_bytes, uint32_t place_rec_bytes,
                                  char *why, size_t why_size) {
    uint32_t has_studio = fr->studio != NULL ? 1u : 0u;
    uint64_t sec_bytes = 12u + (uint64_t)fr->material_count * mat_rec_bytes +
                         (uint64_t)fr->placement_count * place_rec_bytes + (has_studio ? V3_STUDIO_RECORD_BYTES : 0u);
    if (sec_bytes > UINT32_MAX || sec_bytes + 4u > b->limit || !buf_reserve(b, (size_t)(sec_bytes + 4u))) {
        b->over_limit = b->over_limit || sec_bytes + 4u > b->limit;
        return fail_buf_state(b, "materials", why, why_size);
    }
    buf_u32(b, (uint32_t)sec_bytes);
    buf_u32(b, fr->material_count);
    buf_u32(b, fr->placement_count);
    buf_u32(b, has_studio);
    for (uint32_t m = 0; m < fr->material_count; m++) {
        write_material_record(b, &fr->materials[m], mat_rec_bytes);
    }
    for (uint32_t p = 0; p < fr->placement_count; p++) {
        write_placement_record(b, &fr->placements[p], place_rec_bytes);
    }
    if (has_studio) {
        write_studio_record(b, fr->studio);
    }
    return fail_buf_state(b, "materials", why, why_size);
}

static bool write_one_frame(byte_buf *b, const umber_frame *fr, uint32_t idx, uint32_t ver, uint32_t mat_rec_bytes,
                            uint32_t place_rec_bytes, char *why, size_t why_size) {
    bool has_v2 = ver >= UMBER_CAPTURE_VERSION_V2;
    bool has_v3 = ver >= UMBER_CAPTURE_VERSION_V3;
    bool has_v4 = ver >= UMBER_CAPTURE_VERSION_V4;
    uint32_t pool_total = 0;
    for (uint32_t k = 0; k < fr->count; k++) {
        pool_total += fr->commands[k].length;
    }
    uint64_t lens_bytes = has_v4 ? 68u : (has_v2 ? 64u : 60u);
    uint64_t cmd_bytes = has_v4 ? 80u : 76u;
    uint64_t frame_bytes = 20u + (uint64_t)fr->clip_count * 16u + (uint64_t)fr->lens_count * lens_bytes +
                           (uint64_t)fr->count * cmd_bytes + pool_total;
    if (frame_bytes > b->limit || !buf_reserve(b, (size_t)frame_bytes)) {
        b->over_limit = b->over_limit || frame_bytes > b->limit;
        return fail_buf_state(b, "frames", why, why_size);
    }
    buf_u32(b, fr->clear);
    buf_u32(b, fr->count);
    buf_u32(b, fr->clip_count);
    buf_u32(b, fr->lens_count);
    buf_u32(b, pool_total);
    for (uint32_t c = 0; c < fr->clip_count * 4; c++) {
        buf_i32(b, fr->clips[c]);
    }
    for (uint32_t l = 0; l < fr->lens_count; l++) {
        const umber_lens *ln = &fr->lenses[l];
        buf_f32(b, ln->deviation);
        buf_f32(b, ln->reach);
        buf_f32(b, ln->band);
        buf_f32(b, ln->scatter);
        buf_f32(b, ln->vivid);
        buf_f32(b, ln->opacity);
        buf_f32(b, ln->fold);
        buf_f32(b, ln->waist);
        buf_f32(b, ln->span);
        for (int t = 0; t < 4; t++) {
            buf_f32(b, ln->tint[t]);
        }
        buf_u32(b, ln->backdrop);
        buf_u32(b, ln->fallbacks);
        if (has_v2) {
            buf_f32(b, ln->rim_curve);
        }
        if (has_v4) {
            buf_u32(b, ln->reflect_sources);
        }
    }
    uint32_t offset = 0;
    for (uint32_t k = 0; k < fr->count; k++) {
        const umber_command *cmd = &fr->commands[k];
        buf_u16(b, cmd->kind);
        buf_u16(b, cmd->clip);
        buf_u32(b, cmd->element);
        buf_f32(b, cmd->x);
        buf_f32(b, cmd->y);
        buf_f32(b, cmd->w);
        buf_f32(b, cmd->h);
        buf_f32_arr(b, cmd->radii, 4);
        buf_u32(b, cmd->colour);
        buf_u32(b, cmd->colour2);
        buf_f32_arr(b, cmd->p, 4);
        buf_u32(b, cmd->ref);
        buf_u32(b, cmd->length);
        buf_u32(b, cmd->length > 0 ? offset : 0);
        if (has_v4) {
            buf_u16(b, cmd->plane);
            buf_u8(b, cmd->reflect);
            buf_u8(b, 0u);
        }
        offset += cmd->length;
    }
    for (uint32_t k = 0; k < fr->count; k++) {
        if (fr->commands[k].length > 0) {
            buf_bytes(b, fr->commands[k].text, fr->commands[k].length);
        }
    }
    (void)idx;
    if (!fail_buf_state(b, "frames", why, why_size)) {
        return false;
    }
    if (has_v3) {
        return write_frame_materials(b, fr, mat_rec_bytes, place_rec_bytes, why, why_size);
    }
    return true;
}

int umber_capture_write(const char *path, const umber_capture *cap, char *why, size_t why_size) {
    uint32_t ver = UMBER_CAPTURE_VERSION;
    if (path == NULL || !validate_capture(cap, true, &ver, why, why_size)) {
        if (path == NULL) {
            set_why(why, why_size, "capture path is required");
        }
        return 0;
    }
    byte_buf b = {.limit = MAX_CAPTURE_FILE_BYTES};
    buf_bytes(&b, UMBER_CAPTURE_MAGIC, 4);
    buf_u32(&b, ver);
    buf_u32(&b, 0);
    buf_u32(&b, (uint32_t)cap->width);
    buf_u32(&b, (uint32_t)cap->height);
    buf_u32(&b, cap->face_count);
    buf_u32(&b, cap->image_count);
    buf_u32(&b, cap->name_count);
    buf_u32(&b, cap->frame_count);
    buf_u32(&b, 0);
    buf_u64(&b, 0);
    bool has_v3 = ver >= UMBER_CAPTURE_VERSION_V3;
    uint32_t mat_rec_bytes = has_v3 ? capture_v3_mat_record_bytes(cap) : 0u;
    uint32_t place_rec_bytes =
        ver >= UMBER_CAPTURE_VERSION_V4 ? V4_PLACEMENT_RECORD_BYTES : (has_v3 ? V3_PLACEMENT_RECORD_BYTES : 0u);
    bool face_dedup = false;
    bool ok = fail_buf_state(&b, "header", why, why_size);
    if (ok && has_v3) {
        ok = write_v3_meta(&b, cap, mat_rec_bytes, place_rec_bytes, why, why_size);
    }
    ok = ok && write_faces(&b, cap, &face_dedup, why, why_size) && write_images_and_names(&b, cap, why, why_size);
    for (uint32_t f = 0; ok && f < cap->frame_count; f++) {
        ok = write_one_frame(&b, &cap->frames[f], f, ver, mat_rec_bytes, place_rec_bytes, why, why_size);
    }
    if (!ok) {
        free(b.data);
        return 0;
    }
    if (face_dedup) {
        uint32_t flags = UMBER_CAPTURE_FLAG_FACE_DEDUP;
        for (int i = 0; i < 4; i++) {
            b.data[8 + i] = (uint8_t)((flags >> (8 * i)) & 0xffu);
        }
    }
    uint64_t hash = fnv1a64(b.data + HEADER_BYTES, b.len - HEADER_BYTES);
    for (int i = 0; i < 8; i++) {
        b.data[40 + i] = (uint8_t)((hash >> (8 * i)) & 0xffu);
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        set_why(why, why_size, "open %s for write: %s", path, strerror(errno));
        free(b.data);
        return 0;
    }
    bool wrote = fwrite(b.data, 1, b.len, fp) == b.len;
    bool closed = fclose(fp) == 0;
    free(b.data);
    if (!wrote || !closed) {
        set_why(why, why_size, "write %s failed", path);
        return 0;
    }
    return 1;
}

typedef struct capture_arena {
    umber_face *faces;
    uint8_t **face_data;
    uint32_t face_count;
    umber_capture_image *images;
    uint8_t **image_data;
    uint32_t image_count;
    umber_capture_name *names;
    char **name_strs;
    uint32_t name_count;
    umber_frame *frames;
    umber_command **frame_cmds;
    int32_t **frame_clips;
    umber_lens **frame_lenses;
    char **frame_texts;
    umber_material **frame_materials;
    umber_material_placement **frame_placements;
    umber_studio **frame_studios;
    uint32_t frame_count;
} capture_arena;

static void arena_free(capture_arena *a) {
    if (a == NULL) {
        return;
    }
    for (uint32_t i = 0; i < a->face_count; i++) {
        free(a->face_data[i]);
    }
    free(a->face_data);
    free(a->faces);
    for (uint32_t i = 0; i < a->image_count; i++) {
        free(a->image_data[i]);
    }
    free(a->image_data);
    free(a->images);
    for (uint32_t i = 0; i < a->name_count; i++) {
        free(a->name_strs[i]);
    }
    free(a->name_strs);
    free(a->names);
    for (uint32_t i = 0; i < a->frame_count; i++) {
        free(a->frame_cmds[i]);
        free(a->frame_clips[i]);
        free(a->frame_lenses[i]);
        free(a->frame_texts[i]);
        free(a->frame_materials[i]);
        free(a->frame_placements[i]);
        free(a->frame_studios[i]);
    }
    free(a->frame_cmds);
    free(a->frame_clips);
    free(a->frame_lenses);
    free(a->frame_texts);
    free(a->frame_materials);
    free(a->frame_placements);
    free(a->frame_studios);
    free(a->frames);
    free(a);
}

typedef struct v3_meta {
    uint32_t api_major;
    uint32_t api_minor;
    uint32_t api_patch;
    uint32_t api_tweak;
    uint32_t mat_record_bytes;
    uint32_t place_record_bytes;
    uint32_t *ref_families;
    uint32_t ref_family_count;
    uint32_t *ref_images;
    uint32_t ref_image_count;
} v3_meta;

static void v3_meta_free(v3_meta *m) {
    free(m->ref_families);
    free(m->ref_images);
    memset(m, 0, sizeof *m);
}

static bool read_sorted_u32_table(byte_cur *c, uint32_t count, uint32_t lo, uint32_t hi, uint32_t **out,
                                  const char *label, char *why, size_t why_size) {
    if (count == 0) {
        *out = NULL;
        return true;
    }
    uint32_t *arr = malloc((size_t)count * sizeof *arr);
    if (arr == NULL) {
        set_why(why, why_size, "out of memory reading v3 %s", label);
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = 0;
        if (!cur_u32(c, &v) || v < lo || v > hi || (i > 0 && v <= arr[i - 1])) {
            free(arr);
            set_why(why, why_size, "invalid, unsorted, or duplicate v3 %s entry %u", label, i);
            return false;
        }
        arr[i] = v;
    }
    *out = arr;
    return true;
}

static bool read_v3_meta(byte_cur *c, uint32_t header_images, uint32_t ver, v3_meta *m, char *why, size_t why_size) {
    uint32_t meta_bytes = 0;
    if (!cur_u32(c, &meta_bytes) || meta_bytes < V3_META_FIXED_BYTES || meta_bytes > c->len - c->pos) {
        set_why(why, why_size, "corrupt or truncated v3 metadata header");
        return false;
    }
    size_t start = c->pos;
    uint32_t mat_sz = 0, place_sz = 0, studio_sz = 0, fam_n = 0, img_n = 0;
    if (!cur_u32(c, &m->api_major) || !cur_u32(c, &m->api_minor) || !cur_u32(c, &m->api_patch) ||
        !cur_u32(c, &m->api_tweak) || !cur_u32(c, &mat_sz) || !cur_u32(c, &place_sz) || !cur_u32(c, &studio_sz)) {
        set_why(why, why_size, "truncated v3 metadata fields");
        return false;
    }
    uint32_t expect_place = ver >= UMBER_CAPTURE_VERSION_V4 ? V4_PLACEMENT_RECORD_BYTES : V3_PLACEMENT_RECORD_BYTES;
    if ((mat_sz != V3_MATERIAL_RECORD_BYTES_BASE && mat_sz != V3_MATERIAL_RECORD_BYTES) || place_sz != expect_place ||
        studio_sz != V3_STUDIO_RECORD_BYTES) {
        set_why(why, why_size, "unsupported v%u record sizes (%u/%u/%u)", ver, mat_sz, place_sz, studio_sz);
        return false;
    }
    m->mat_record_bytes = mat_sz;
    m->place_record_bytes = place_sz;
    if (!cur_u32(c, &fam_n) || (uint64_t)fam_n * 4u > (uint64_t)meta_bytes - V3_META_FIXED_BYTES) {
        set_why(why, why_size, "corrupt v3 ref_family_count");
        return false;
    }
    if (!read_sorted_u32_table(c, fam_n, 0, (uint32_t)INT_MAX - 1u, &m->ref_families, "ref_families", why, why_size)) {
        return false;
    }
    m->ref_family_count = fam_n;
    if (!cur_u32(c, &img_n) || img_n > UMBER_MAX_IMAGES || img_n > header_images ||
        (uint64_t)V3_META_FIXED_BYTES + ((uint64_t)fam_n + (uint64_t)img_n) * 4u != (uint64_t)meta_bytes) {
        set_why(why, why_size, "v3 metadata byte size mismatch");
        return false;
    }
    if (!read_sorted_u32_table(c, img_n, 1, UMBER_MAX_IMAGES, &m->ref_images, "ref_images", why, why_size)) {
        return false;
    }
    m->ref_image_count = img_n;
    if (c->pos - start != meta_bytes) {
        set_why(why, why_size, "v3 metadata consumed length mismatch");
        return false;
    }
    return true;
}

static bool verify_v3_meta_refs(const umber_capture *cap, const v3_meta *m, char *why, size_t why_size) {
    uint32_t *fams = NULL, *imgs = NULL;
    uint32_t fam_n = 0, img_n = 0;
    if (!collect_capture_refs(cap, &fams, &fam_n, &imgs, &img_n)) {
        set_why(why, why_size, "out of memory verifying v3 resource refs");
        return false;
    }
    bool fams_ok = fam_n == m->ref_family_count && (fam_n == 0 || memcmp(fams, m->ref_families, fam_n * 4u) == 0);
    bool imgs_ok = img_n == m->ref_image_count && (img_n == 0 || memcmp(imgs, m->ref_images, img_n * 4u) == 0);
    free(fams);
    free(imgs);
    if (!fams_ok || !imgs_ok) {
        set_why(why, why_size, "v3 metadata referenced resource IDs do not match capture frames");
        return false;
    }
    return true;
}

static bool read_faces_section(byte_cur *c, capture_arena *a, uint32_t count, bool allow_dedup, char *why,
                               size_t why_size) {
    if (count == 0) {
        return true;
    }
    if ((uint64_t)count * 24u > c->len - c->pos) {
        set_why(why, why_size, "truncated faces section");
        return false;
    }
    a->faces = calloc(count, sizeof *a->faces);
    a->face_data = calloc(count, sizeof *a->face_data);
    if (a->faces == NULL || a->face_data == NULL) {
        set_why(why, why_size, "out of memory reading faces");
        return false;
    }
    a->face_count = count;
    for (uint32_t i = 0; i < count; i++) {
        int64_t idx = 0;
        int32_t weight = 0, family = 0, group = 0;
        uint32_t sz = 0;
        if (!cur_i64(c, &idx) || !cur_i32(c, &weight) || !cur_i32(c, &family) || !cur_i32(c, &group) ||
            !cur_u32(c, &sz) || idx < 0 || (uint64_t)idx > (uint64_t)LONG_MAX || weight < 0 || family < 0 ||
            family >= INT_MAX) {
            set_why(why, why_size, "corrupt face %u in capture", i);
            return false;
        }
        if (sz == 0) {
            if (!allow_dedup) {
                set_why(why, why_size, "corrupt face %u in capture", i);
                return false;
            }
            uint32_t ref = 0;
            if (!cur_u32(c, &ref) || ref >= i || a->face_data[ref] == NULL) {
                set_why(why, why_size, "corrupt face %u blob reference in capture", i);
                return false;
            }
            a->faces[i] = (umber_face){
                .data = a->faces[ref].data,
                .size = a->faces[ref].size,
                .index = (long)idx,
                .weight = weight,
                .family = family,
                .group = group,
            };
            continue;
        }
        if (sz > MAX_FACE_BYTES || sz > c->len - c->pos) {
            set_why(why, why_size, "corrupt face %u in capture", i);
            return false;
        }
        a->face_data[i] = malloc(sz);
        if (a->face_data[i] == NULL || !cur_take(c, a->face_data[i], sz)) {
            set_why(why, why_size, "failed reading face %u bytes", i);
            return false;
        }
        a->faces[i] = (umber_face){
            .data = a->face_data[i],
            .size = sz,
            .index = (long)idx,
            .weight = weight,
            .family = family,
            .group = group,
        };
    }
    return true;
}

static bool read_images_section(byte_cur *c, capture_arena *a, uint32_t count, char *why, size_t why_size) {
    if (count == 0) {
        return true;
    }
    if ((uint64_t)count * 12u > c->len - c->pos) {
        set_why(why, why_size, "truncated images section");
        return false;
    }
    a->images = calloc(count, sizeof *a->images);
    a->image_data = calloc(count, sizeof *a->image_data);
    if (a->images == NULL || a->image_data == NULL) {
        set_why(why, why_size, "out of memory reading images");
        return false;
    }
    a->image_count = count;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t ref = 0, w = 0, h = 0;
        if (!cur_u32(c, &ref) || !cur_u32(c, &w) || !cur_u32(c, &h) || ref < 1 || ref > UMBER_MAX_IMAGES || w < 1 ||
            h < 1 || w > MAX_IMAGE_SIDE || h > MAX_IMAGE_SIDE) {
            set_why(why, why_size, "corrupt image %u header", i);
            return false;
        }
        size_t bytes = (size_t)w * (size_t)h * 4;
        if (bytes > c->len - c->pos) {
            set_why(why, why_size, "truncated image %u pixels", i);
            return false;
        }
        a->image_data[i] = malloc(bytes);
        if (a->image_data[i] == NULL || !cur_take(c, a->image_data[i], bytes)) {
            set_why(why, why_size, "failed reading image %u pixels", i);
            return false;
        }
        a->images[i] = (umber_capture_image){.ref = ref, .width = (int)w, .height = (int)h, .rgba = a->image_data[i]};
    }
    return true;
}

static bool read_names_section(byte_cur *c, capture_arena *a, uint32_t count, char *why, size_t why_size) {
    if (count == 0) {
        return true;
    }
    if ((uint64_t)count * 8u > c->len - c->pos) {
        set_why(why, why_size, "truncated element names section");
        return false;
    }
    a->names = calloc(count, sizeof *a->names);
    a->name_strs = calloc(count, sizeof *a->name_strs);
    if (a->names == NULL || a->name_strs == NULL) {
        set_why(why, why_size, "out of memory reading element names");
        return false;
    }
    a->name_count = count;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t elem = 0, len = 0;
        if (!cur_u32(c, &elem) || !cur_u32(c, &len) || len > MAX_NAME_LEN || len > c->len - c->pos) {
            set_why(why, why_size, "corrupt element name %u", i);
            return false;
        }
        a->name_strs[i] = malloc((size_t)len + 1);
        if (a->name_strs[i] == NULL || !cur_take(c, a->name_strs[i], len)) {
            set_why(why, why_size, "failed reading element name %u", i);
            return false;
        }
        if (len > 0 && !valid_utf8_no_nul((const uint8_t *)a->name_strs[i], len)) {
            set_why(why, why_size, "element name %u has invalid UTF-8 or embedded NUL", i);
            return false;
        }
        a->name_strs[i][len] = '\0';
        a->names[i] = (umber_capture_name){.element = elem, .name = a->name_strs[i]};
    }
    return true;
}

static bool read_lenses_and_clips(byte_cur *c, capture_arena *a, uint32_t f, uint32_t clip_count, uint32_t lens_count,
                                  uint32_t ver, char *why, size_t why_size) {
    bool v2 = ver >= UMBER_CAPTURE_VERSION_V2;
    bool v4 = ver >= UMBER_CAPTURE_VERSION_V4;
    if (clip_count > 0) {
        a->frame_clips[f] = calloc((size_t)clip_count * 4, sizeof(int32_t));
        if (a->frame_clips[f] == NULL) {
            set_why(why, why_size, "out of memory reading clips");
            return false;
        }
        for (uint32_t i = 0; i < clip_count * 4; i++) {
            if (!cur_i32(c, &a->frame_clips[f][i])) {
                set_why(why, why_size, "truncated clips in frame %u", f);
                return false;
            }
        }
    }
    if (lens_count > 0) {
        a->frame_lenses[f] = calloc(lens_count, sizeof(umber_lens));
        if (a->frame_lenses[f] == NULL) {
            set_why(why, why_size, "out of memory reading lenses");
            return false;
        }
        for (uint32_t l = 0; l < lens_count; l++) {
            umber_lens *ln = &a->frame_lenses[f][l];
            bool ok = cur_f32(c, &ln->deviation) && cur_f32(c, &ln->reach) && cur_f32(c, &ln->band) &&
                      cur_f32(c, &ln->scatter) && cur_f32(c, &ln->vivid) && cur_f32(c, &ln->opacity) &&
                      cur_f32(c, &ln->fold) && cur_f32(c, &ln->waist) && cur_f32(c, &ln->span) &&
                      cur_f32(c, &ln->tint[0]) && cur_f32(c, &ln->tint[1]) && cur_f32(c, &ln->tint[2]) &&
                      cur_f32(c, &ln->tint[3]) && cur_u32(c, &ln->backdrop) && cur_u32(c, &ln->fallbacks) &&
                      (!v2 || cur_f32(c, &ln->rim_curve)) && (!v4 || cur_u32(c, &ln->reflect_sources));
            if (!ok || (!v4 && ln->backdrop == UMBER_BACKDROP_SCREEN)) {
                set_why(why, why_size, "corrupt or truncated lens %u in frame %u", l, f);
                return false;
            }
        }
    }
    return true;
}

static bool read_material_record(byte_cur *c, uint32_t mat_rec_bytes, umber_material *m) {
    uint32_t frost_space = 0, light_anchor = 0;
    bool ok = cur_f32_arr(c, m->base_colour, 4) && cur_f32(c, &m->metallic) && cur_f32(c, &m->roughness) &&
              cur_f32_arr(c, m->emission, 4) && cur_f32(c, &m->emission_glow) && cur_f32(c, &m->transmission) &&
              cur_f32(c, &m->frost) && cur_u32(c, &frost_space) && cur_f32(c, &m->refraction) && cur_f32(c, &m->ior) &&
              cur_f32_arr(c, m->absorption, 4) && cur_f32(c, &m->rim_band) && cur_f32(c, &m->rim_curve) &&
              cur_f32(c, &m->edge_gain) && cur_f32(c, &m->rim_scatter) && cur_f32(c, &m->vivid) &&
              cur_f32_arr(c, m->tint, 4) && cur_u32(c, &light_anchor) && cur_f32_arr(c, m->rim_light_colour, 4) &&
              cur_f32_arr(c, m->rim_light_colour2, 4) && cur_f32(c, &m->rim_light_width) &&
              cur_f32(c, &m->rim_light_angle) && cur_f32(c, &m->rim_light_tail) && cur_f32(c, &m->studio_gain) &&
              cur_f32(c, &m->elevation) && cur_f32(c, &m->bulge) && cur_f32_arr(c, m->fallback_colour, 4) &&
              cur_u32(c, &m->flags);
    if (ok && mat_rec_bytes == V3_MATERIAL_RECORD_BYTES) {
        ok = cur_f32(c, &m->rim_softness);
    } else {
        m->rim_softness = 0.0f;
    }
    if (!ok || (frost_space != UMBER_FROST_LINEAR && frost_space != UMBER_FROST_EXACT) ||
        (light_anchor != UMBER_ANCHOR_SCREEN && light_anchor != UMBER_ANCHOR_ELEMENT)) {
        return false;
    }
    m->frost_space = (umber_frost_space)frost_space;
    m->light_anchor = (umber_light_anchor)light_anchor;
    return true;
}

static bool read_placement_record(byte_cur *c, uint32_t place_rec_bytes, umber_material_placement *p) {
    bool ok = cur_u32(c, &p->material) && cur_u32(c, &p->backdrop) && cur_u32(c, &p->fallbacks) &&
              cur_u32(c, &p->flags) && cur_f32(c, &p->opacity) && cur_f32(c, &p->fold) && cur_f32(c, &p->waist) &&
              cur_f32(c, &p->span) && cur_f32_arr(c, p->tint, 4) && cur_f32_arr(c, p->rim_light_colour, 4) &&
              cur_f32_arr(c, p->rim_light_colour2, 4) && cur_f32(c, &p->rim_light_angle);
    if (!ok) {
        return false;
    }
    if (place_rec_bytes == V4_PLACEMENT_RECORD_BYTES) {
        return cur_u32(c, &p->reflect_sources);
    }
    p->reflect_sources = 0u;
    return p->backdrop != UMBER_BACKDROP_SCREEN;
}

static bool read_studio_record(byte_cur *c, umber_studio *st) {
    if (!cur_u32(c, &st->light_count)) {
        return false;
    }
    for (int i = 0; i < UMBER_MAX_STUDIO_LIGHTS; i++) {
        if (!cur_f32_arr(c, st->lights[i].dir, 3) || !cur_f32_arr(c, st->lights[i].right, 3) ||
            !cur_f32(c, &st->lights[i].half_angle_x) || !cur_f32(c, &st->lights[i].half_angle_y) ||
            !cur_f32_arr(c, st->lights[i].radiance, 3)) {
            return false;
        }
    }
    return cur_f32_arr(c, st->ambient_zenith, 3) && cur_f32_arr(c, st->ambient_horizon, 3) &&
           cur_f32_arr(c, st->ambient_nadir, 3) && cur_f32_arr(c, st->shadow_dir, 2) &&
           cur_f32(c, &st->shadow_blur_scale) && cur_f32(c, &st->shadow_alpha);
}

static bool read_frame_materials(byte_cur *c, capture_arena *a, uint32_t f, uint32_t mat_rec_bytes,
                                 uint32_t place_rec_bytes, uint32_t *mat_count_out, uint32_t *place_count_out,
                                 char *why, size_t why_size) {
    uint32_t sec_bytes = 0, mat_n = 0, place_n = 0, has_studio = 0;
    if (!cur_u32(c, &sec_bytes) || sec_bytes < 12u || sec_bytes > c->len - c->pos) {
        set_why(why, why_size, "corrupt or truncated material section header in frame %u", f);
        return false;
    }
    size_t start = c->pos;
    if (!cur_u32(c, &mat_n) || !cur_u32(c, &place_n) || !cur_u32(c, &has_studio) || mat_n > MAX_MATERIALS_PER_FRAME ||
        place_n > MAX_PLACEMENTS_PER_FRAME || has_studio > 1u) {
        set_why(why, why_size, "invalid material section counts in frame %u", f);
        return false;
    }
    uint64_t expect = 12u + (uint64_t)mat_n * mat_rec_bytes + (uint64_t)place_n * place_rec_bytes +
                      (has_studio ? V3_STUDIO_RECORD_BYTES : 0u);
    if (expect != (uint64_t)sec_bytes) {
        set_why(why, why_size, "material section byte length mismatch in frame %u", f);
        return false;
    }
    if (mat_n > 0) {
        a->frame_materials[f] = calloc(mat_n, sizeof(umber_material));
        if (a->frame_materials[f] == NULL) {
            set_why(why, why_size, "out of memory reading materials in frame %u", f);
            return false;
        }
        for (uint32_t m = 0; m < mat_n; m++) {
            if (!read_material_record(c, mat_rec_bytes, &a->frame_materials[f][m])) {
                set_why(why, why_size, "corrupt material %u in frame %u", m, f);
                return false;
            }
        }
    }
    if (place_n > 0) {
        a->frame_placements[f] = calloc(place_n, sizeof(umber_material_placement));
        if (a->frame_placements[f] == NULL) {
            set_why(why, why_size, "out of memory reading placements in frame %u", f);
            return false;
        }
        for (uint32_t p = 0; p < place_n; p++) {
            if (!read_placement_record(c, place_rec_bytes, &a->frame_placements[f][p])) {
                set_why(why, why_size, "corrupt placement %u in frame %u", p, f);
                return false;
            }
        }
    }
    if (has_studio) {
        a->frame_studios[f] = calloc(1, sizeof(umber_studio));
        if (a->frame_studios[f] == NULL || !read_studio_record(c, a->frame_studios[f])) {
            set_why(why, why_size, "corrupt studio in frame %u", f);
            return false;
        }
    }
    if (c->pos - start != sec_bytes) {
        set_why(why, why_size, "material section consumed length mismatch in frame %u", f);
        return false;
    }
    *mat_count_out = mat_n;
    *place_count_out = place_n;
    return true;
}

static bool read_command_record(byte_cur *c, uint32_t ver, uint32_t clip_count, uint32_t pool_bytes, umber_command *cmd,
                                uint32_t *offset_out) {
    bool has_v2 = ver >= UMBER_CAPTURE_VERSION_V2;
    bool has_v4 = ver >= UMBER_CAPTURE_VERSION_V4;
    uint8_t cmd_res = 0u;
    bool ok = cur_u16(c, &cmd->kind) && cur_u16(c, &cmd->clip) && cur_u32(c, &cmd->element) && cur_f32(c, &cmd->x) &&
              cur_f32(c, &cmd->y) && cur_f32(c, &cmd->w) && cur_f32(c, &cmd->h) && cur_f32_arr(c, cmd->radii, 4) &&
              cur_u32(c, &cmd->colour) && cur_u32(c, &cmd->colour2) && cur_f32_arr(c, cmd->p, 4) &&
              cur_u32(c, &cmd->ref) && cur_u32(c, &cmd->length) && cur_u32(c, offset_out) &&
              (!has_v4 || (cur_u16(c, &cmd->plane) && cur_u8(c, &cmd->reflect) && cur_u8(c, &cmd_res)));
    if (!ok || cmd_res != 0u || cmd->clip > clip_count ||
        (cmd->length > 0 && (uint64_t)*offset_out + cmd->length > pool_bytes) ||
        (ver < UMBER_CAPTURE_VERSION_V3 && cmd->kind == UMBER_MATERIAL)) {
        return false;
    }
    if (!has_v2 && cmd->kind == UMBER_BORDER && isfinite(cmd->p[1]) && isfinite(cmd->p[2]) && isfinite(cmd->p[3])) {
        cmd->p[1] = 0.0f;
        cmd->p[2] = 0.0f;
        cmd->p[3] = 0.0f;
    }
    return true;
}

static bool read_one_frame(byte_cur *c, capture_arena *a, uint32_t f, uint32_t ver, uint32_t mat_rec_bytes,
                           uint32_t place_rec_bytes, char *why, size_t why_size) {
    bool has_v2 = ver >= UMBER_CAPTURE_VERSION_V2;
    bool has_v3 = ver >= UMBER_CAPTURE_VERSION_V3;
    bool has_v4 = ver >= UMBER_CAPTURE_VERSION_V4;
    uint32_t clear = 0, cmd_count = 0, clip_count = 0, lens_count = 0, pool_bytes = 0;
    if (!cur_u32(c, &clear) || !cur_u32(c, &cmd_count) || !cur_u32(c, &clip_count) || !cur_u32(c, &lens_count) ||
        !cur_u32(c, &pool_bytes) || cmd_count > MAX_CMDS_PER_FRAME || clip_count > MAX_CLIPS_PER_FRAME ||
        lens_count > MAX_LENSES_PER_FRAME || pool_bytes > MAX_TEXT_POOL) {
        set_why(why, why_size, "corrupt header in frame %u", f);
        return false;
    }
    uint64_t lens_bytes = has_v4 ? 68u : (has_v2 ? 64u : 60u);
    uint64_t cmd_bytes = has_v4 ? 80u : 76u;
    uint64_t need =
        (uint64_t)clip_count * 16u + (uint64_t)lens_count * lens_bytes + (uint64_t)cmd_count * cmd_bytes + pool_bytes;
    if (need > c->len - c->pos) {
        set_why(why, why_size, "truncated payload in frame %u", f);
        return false;
    }
    if (!read_lenses_and_clips(c, a, f, clip_count, lens_count, ver, why, why_size)) {
        return false;
    }
    if (cmd_count > 0) {
        a->frame_cmds[f] = calloc(cmd_count, sizeof(umber_command));
        if (a->frame_cmds[f] == NULL) {
            set_why(why, why_size, "out of memory reading commands");
            return false;
        }
    }
    uint32_t *offsets = cmd_count > 0 ? calloc(cmd_count, sizeof *offsets) : NULL;
    if (cmd_count > 0 && offsets == NULL) {
        set_why(why, why_size, "out of memory reading command offsets");
        return false;
    }
    for (uint32_t k = 0; k < cmd_count; k++) {
        if (!read_command_record(c, ver, clip_count, pool_bytes, &a->frame_cmds[f][k], &offsets[k])) {
            free(offsets);
            set_why(why, why_size, "corrupt command %u in frame %u", k, f);
            return false;
        }
    }
    if (pool_bytes > 0) {
        a->frame_texts[f] = malloc((size_t)pool_bytes + 1);
        if (a->frame_texts[f] == NULL || !cur_take(c, a->frame_texts[f], pool_bytes)) {
            free(offsets);
            set_why(why, why_size, "truncated text pool in frame %u", f);
            return false;
        }
        a->frame_texts[f][pool_bytes] = '\0';
        if (!valid_utf8_slice((const uint8_t *)a->frame_texts[f], pool_bytes)) {
            free(offsets);
            set_why(why, why_size, "frame %u text pool has invalid UTF-8", f);
            return false;
        }
        for (uint32_t k = 0; k < cmd_count; k++) {
            if (a->frame_cmds[f][k].length > 0) {
                a->frame_cmds[f][k].text = a->frame_texts[f] + offsets[k];
            }
        }
    }
    free(offsets);
    uint32_t mat_count = 0, place_count = 0;
    if (has_v3 &&
        !read_frame_materials(c, a, f, mat_rec_bytes, place_rec_bytes, &mat_count, &place_count, why, why_size)) {
        return false;
    }
    a->frames[f] = (umber_frame){
        .commands = a->frame_cmds[f],
        .count = cmd_count,
        .clips = a->frame_clips[f],
        .clip_count = clip_count,
        .lenses = a->frame_lenses[f],
        .lens_count = lens_count,
        .clear = clear,
        .materials = a->frame_materials[f],
        .material_count = mat_count,
        .placements = a->frame_placements[f],
        .placement_count = place_count,
        .studio = a->frame_studios[f],
    };
    return true;
}

static bool read_frames_section(byte_cur *c, capture_arena *a, uint32_t count, uint32_t ver, uint32_t mat_rec_bytes,
                                uint32_t place_rec_bytes, char *why, size_t why_size) {
    uint64_t min_frame = ver >= UMBER_CAPTURE_VERSION_V3 ? 36u : 20u;
    if ((uint64_t)count * min_frame > c->len - c->pos) {
        set_why(why, why_size, "truncated frames section");
        return false;
    }
    a->frames = calloc(count, sizeof *a->frames);
    a->frame_cmds = calloc(count, sizeof *a->frame_cmds);
    a->frame_clips = calloc(count, sizeof *a->frame_clips);
    a->frame_lenses = calloc(count, sizeof *a->frame_lenses);
    a->frame_texts = calloc(count, sizeof *a->frame_texts);
    a->frame_materials = calloc(count, sizeof *a->frame_materials);
    a->frame_placements = calloc(count, sizeof *a->frame_placements);
    a->frame_studios = calloc(count, sizeof *a->frame_studios);
    if (a->frames == NULL || a->frame_cmds == NULL || a->frame_clips == NULL || a->frame_lenses == NULL ||
        a->frame_texts == NULL || a->frame_materials == NULL || a->frame_placements == NULL ||
        a->frame_studios == NULL) {
        set_why(why, why_size, "out of memory reading frames");
        return false;
    }
    a->frame_count = count;
    for (uint32_t f = 0; f < count; f++) {
        if (!read_one_frame(c, a, f, ver, mat_rec_bytes, place_rec_bytes, why, why_size)) {
            return false;
        }
    }
    return true;
}

int umber_capture_read(const char *path, umber_capture *out, char *why, size_t why_size) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
    if (path == NULL || out == NULL) {
        set_why(why, why_size, "capture path and output are required");
        return 0;
    }
    uint8_t *raw = NULL;
    size_t raw_size = 0;
    if (!read_file_bytes(path, &raw, &raw_size, MAX_CAPTURE_FILE_BYTES, why, why_size)) {
        return 0;
    }
    if (raw_size < HEADER_BYTES) {
        free(raw);
        set_why(why, why_size, "%s: truncated header (%zu bytes)", path, raw_size);
        return 0;
    }
    byte_cur cur = {.data = raw, .len = raw_size, .pos = 0};
    char magic[4] = {0};
    uint32_t ver = 0, flags = 0, w = 0, h = 0, fc = 0, ic = 0, nc = 0, frc = 0, res = 0;
    uint64_t expected_hash = 0;
    bool hdr = cur_take(&cur, magic, 4) && cur_u32(&cur, &ver) && cur_u32(&cur, &flags) && cur_u32(&cur, &w) &&
               cur_u32(&cur, &h) && cur_u32(&cur, &fc) && cur_u32(&cur, &ic) && cur_u32(&cur, &nc) &&
               cur_u32(&cur, &frc) && cur_u32(&cur, &res) && cur_u64(&cur, &expected_hash);
    bool ver_ok = ver == UMBER_CAPTURE_VERSION || ver == UMBER_CAPTURE_VERSION_V2 || ver == UMBER_CAPTURE_VERSION_V3 ||
                  ver == UMBER_CAPTURE_VERSION_V4;
    if (!hdr || memcmp(magic, UMBER_CAPTURE_MAGIC, 4) != 0 || !ver_ok || (flags & ~VALID_CAPTURE_FLAGS) != 0 ||
        res != 0 || w < 1 || h < 1 || w > MAX_SIDE || h > MAX_SIDE || fc > UMBER_MAX_FACES || ic > UMBER_MAX_IMAGES ||
        nc > MAX_NAMES || frc < 1 || frc > MAX_FRAMES) {
        free(raw);
        set_why(why, why_size, "%s: invalid .umbf header", path);
        return 0;
    }
    if (fnv1a64(raw + HEADER_BYTES, raw_size - HEADER_BYTES) != expected_hash) {
        free(raw);
        set_why(why, why_size, "%s: payload checksum mismatch", path);
        return 0;
    }
    capture_arena *a = calloc(1, sizeof *a);
    if (a == NULL) {
        free(raw);
        set_why(why, why_size, "out of memory allocating capture arena");
        return 0;
    }
    bool has_v3 = ver >= UMBER_CAPTURE_VERSION_V3;
    bool allow_dedup = (flags & UMBER_CAPTURE_FLAG_FACE_DEDUP) != 0;
    v3_meta meta = {0};
    bool ok = !has_v3 || read_v3_meta(&cur, ic, ver, &meta, why, why_size);
    ok = ok && read_faces_section(&cur, a, fc, allow_dedup, why, why_size) &&
         read_images_section(&cur, a, ic, why, why_size) && read_names_section(&cur, a, nc, why, why_size) &&
         read_frames_section(&cur, a, frc, ver, meta.mat_record_bytes, meta.place_record_bytes, why, why_size);
    if (ok && cur.pos != cur.len) {
        set_why(why, why_size, "%s: unexpected trailing bytes (%zu left)", path, cur.len - cur.pos);
        ok = false;
    }
    free(raw);
    umber_capture assembled = {
        .width = (int)w,
        .height = (int)h,
        .faces = a->faces,
        .face_count = a->face_count,
        .images = a->images,
        .image_count = a->image_count,
        .names = a->names,
        .name_count = a->name_count,
        .frames = a->frames,
        .frame_count = a->frame_count,
        .owned = a,
    };
    ok = ok && validate_capture(&assembled, true, NULL, why, why_size) &&
         (!has_v3 || verify_v3_meta_refs(&assembled, &meta, why, why_size));
    v3_meta_free(&meta);
    if (!ok) {
        arena_free(a);
        return 0;
    }
    *out = assembled;
    return 1;
}

void umber_capture_free(umber_capture *cap) {
    if (cap == NULL) {
        return;
    }
    arena_free(cap->owned);
    memset(cap, 0, sizeof *cap);
}

static bool filter_is_empty(const umber_autopsy_filter *flt) {
    return flt == NULL || (flt->without_kinds == 0 && flt->only_kinds == 0 && flt->without_element_count == 0 &&
                           flt->only_element_count == 0);
}

static bool in_u32_list(uint32_t v, const uint32_t *list, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (list[i] == v) {
            return true;
        }
    }
    return false;
}

static bool filter_allows(const umber_command *cmd, const umber_autopsy_filter *flt) {
    if (flt == NULL) {
        return true;
    }
    uint32_t bit = cmd->kind < 32 ? (1u << cmd->kind) : 0u;
    if (flt->without_kinds != 0 && (flt->without_kinds & bit) != 0) {
        return false;
    }
    if (flt->only_kinds != 0 && (flt->only_kinds & bit) == 0) {
        return false;
    }
    if (flt->without_element_count > 0 &&
        in_u32_list(cmd->element, flt->without_elements, flt->without_element_count)) {
        return false;
    }
    if (flt->only_element_count > 0 && !in_u32_list(cmd->element, flt->only_elements, flt->only_element_count)) {
        return false;
    }
    return true;
}

typedef struct filtered_frame {
    umber_command *cmds;
    uint8_t *sentinels;
    uint32_t sentinel_count;
    umber_lens *lenses;
    umber_material *materials;
    umber_material_placement *placements;
    umber_frame frame;
} filtered_frame;

static void filtered_frame_free(filtered_frame *ff) {
    free(ff->cmds);
    free(ff->sentinels);
    free(ff->lenses);
    free(ff->materials);
    free(ff->placements);
    memset(ff, 0, sizeof *ff);
}

static bool turns_cmd(const umber_frame *src, uint32_t k) {
    const umber_command *c = &src->commands[k];
    if (c->kind == UMBER_TURN || c->kind == UMBER_TEXT || c->kind == UMBER_LENS) {
        return false;
    }
    if (c->kind == UMBER_MATERIAL) {
        if (c->ref >= src->placement_count) {
            return false;
        }
        uint32_t mi = src->placements[c->ref].material;
        if (mi >= src->material_count) {
            return false;
        }
        return !material_transmissive(&src->materials[mi]);
    }
    return true;
}

static uint32_t turn_raw_end(const umber_frame *src, uint32_t k) {
    uint32_t max_add = src->count - (k + 1);
    uint32_t ref = src->commands[k].ref < max_add ? src->commands[k].ref : max_add;
    return k + 1 + ref;
}

static uint32_t count_direct_removed(const umber_frame *src, const uint8_t *src_sentinels,
                                     const umber_autopsy_filter *flt) {
    uint32_t direct = 0;
    for (uint32_t k = 0; k < src->count; k++) {
        if (src_sentinels != NULL && src_sentinels[k] != 0) {
            continue;
        }
        const umber_command *c = &src->commands[k];
        if (c->kind != UMBER_TURN && !filter_allows(c, flt)) {
            direct++;
        }
    }
    return direct;
}

static void mark_kept_commands(const umber_frame *src, const uint8_t *src_sentinels, const umber_autopsy_filter *flt,
                               uint8_t *keep, uint8_t *dropped_fb, uint32_t *turnable_prefix) {
    uint32_t n = src->count;
    for (uint32_t k = 0; k < n; k++) {
        if (src_sentinels != NULL && src_sentinels[k] != 0) {
            keep[k] = 1;
            continue;
        }
        const umber_command *c = &src->commands[k];
        keep[k] = (c->kind != UMBER_TURN && filter_allows(c, flt)) ? 1 : 0;
    }
    uint32_t drop_until = 0;
    for (uint32_t k = 0; k < n; k++) {
        bool direct_drop = keep[k] == 0;
        if (k < drop_until) {
            keep[k] = 0;
            dropped_fb[k] = 1;
        }
        if (!direct_drop) {
            continue;
        }
        const umber_command *c = &src->commands[k];
        uint32_t fb = 0;
        if (c->kind == UMBER_LENS && c->ref < src->lens_count) {
            fb = src->lenses[c->ref].fallbacks;
        } else if (c->kind == UMBER_MATERIAL && c->ref < src->placement_count) {
            fb = src->placements[c->ref].fallbacks;
        }
        if (fb > 0) {
            uint32_t max_fb = n - (k + 1);
            uint32_t end = k + 1 + (fb < max_fb ? fb : max_fb);
            if (end > drop_until) {
                drop_until = end;
            }
        }
    }
    turnable_prefix[0] = 0;
    for (uint32_t k = 0; k < n; k++) {
        bool is_sent = src_sentinels != NULL && src_sentinels[k] != 0;
        turnable_prefix[k + 1] = turnable_prefix[k] + (keep[k] && !is_sent && turns_cmd(src, k) ? 1u : 0u);
    }
    uint32_t max_outer_end = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (src->commands[k].kind != UMBER_TURN || dropped_fb[k]) {
            continue;
        }
        uint32_t end = turn_raw_end(src, k);
        bool has_child = turnable_prefix[end] > turnable_prefix[k + 1];
        if (has_child || k < max_outer_end) {
            keep[k] = 1;
            if (end > max_outer_end) {
                max_outer_end = end;
            }
        }
    }
}

static bool compute_filtered_layout(const umber_frame *src, const uint8_t *src_sentinels, const uint8_t *keep,
                                    uint8_t *needs_sentinel, uint32_t *prefix, uint32_t *kept_lenses,
                                    uint32_t *kept_places, uint32_t *removed, bool *has_sentinels) {
    uint32_t n = src->count;
    uint32_t orig_total = 0, orig_kept = 0;
    prefix[0] = 0;
    for (uint32_t k = 0; k < n; k++) {
        prefix[k + 1] = prefix[k] + keep[k];
        if (src_sentinels == NULL || src_sentinels[k] == 0) {
            orig_total++;
            orig_kept += keep[k];
        } else if (keep[k]) {
            *has_sentinels = true;
        }
    }
    *removed = orig_total - orig_kept;
    for (uint32_t k = 0; k < n; k++) {
        if (!keep[k]) {
            continue;
        }
        const umber_command *c = &src->commands[k];
        if (c->kind == UMBER_LENS && c->ref < src->lens_count) {
            (*kept_lenses)++;
        } else if (c->kind == UMBER_MATERIAL && c->ref < src->placement_count) {
            (*kept_places)++;
            const umber_material_placement *p = &src->placements[c->ref];
            if (p->fallbacks > 0 && p->material < src->material_count &&
                material_transmissive(&src->materials[p->material])) {
                uint32_t max_fb = n - (k + 1);
                uint32_t fb_end = k + 1 + (p->fallbacks < max_fb ? p->fallbacks : max_fb);
                if (prefix[fb_end] - prefix[k + 1] == 0) {
                    needs_sentinel[k] = 1;
                    *has_sentinels = true;
                }
            }
        }
    }
    prefix[0] = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t add = keep[k] ? (needs_sentinel[k] ? 2u : 1u) : 0u;
        if (prefix[k] > UINT32_MAX - add) {
            return false;
        }
        prefix[k + 1] = prefix[k] + add;
    }
    return true;
}

static void remap_kept_command(const umber_frame *src, uint32_t k, uint32_t out_k, const uint32_t *out_prefix,
                               bool add_sentinel, filtered_frame *dst, uint32_t *out_l, uint32_t *out_p,
                               umber_command *cmd) {
    uint32_t n = src->count;
    if (cmd->kind == UMBER_TURN) {
        cmd->ref = out_prefix[turn_raw_end(src, k)] - out_prefix[k + 1];
    } else if (cmd->kind == UMBER_LENS) {
        if (cmd->ref < src->lens_count) {
            umber_lens nl = src->lenses[cmd->ref];
            if (nl.backdrop != UMBER_BACKDROP_SCREEN) {
                uint32_t bd = nl.backdrop <= n ? nl.backdrop : n;
                nl.backdrop = nl.backdrop > k ? (out_prefix[bd] > out_k ? out_prefix[bd] : out_k + 1) : out_prefix[bd];
            }
            uint32_t max_fb = n - (k + 1);
            uint32_t fb_end = k + 1 + (nl.fallbacks < max_fb ? nl.fallbacks : max_fb);
            nl.fallbacks = out_prefix[fb_end] - out_prefix[k + 1];
            dst->lenses[*out_l] = nl;
            cmd->ref = (*out_l)++;
        } else {
            cmd->ref = UINT32_MAX;
        }
    } else if (cmd->kind == UMBER_MATERIAL) {
        if (cmd->ref < src->placement_count) {
            umber_material_placement np = src->placements[cmd->ref];
            if (np.backdrop != UMBER_BACKDROP_SCREEN) {
                uint32_t bd = np.backdrop <= n ? np.backdrop : n;
                np.backdrop = np.backdrop > k ? (out_prefix[bd] > out_k ? out_prefix[bd] : out_k + 1) : out_prefix[bd];
            }
            uint32_t max_fb = n - (k + 1);
            uint32_t fb_end = k + 1 + (np.fallbacks < max_fb ? np.fallbacks : max_fb);
            np.fallbacks = add_sentinel ? 1u : (out_prefix[fb_end] - out_prefix[k + 1]);
            dst->placements[*out_p] = np;
            cmd->ref = (*out_p)++;
        } else {
            cmd->ref = UINT32_MAX;
        }
    }
}

static bool build_filtered_frame_from(const umber_frame *src, const uint8_t *src_sentinels, uint32_t src_sentinel_count,
                                      const umber_autopsy_filter *flt, filtered_frame *dst, uint32_t *removed_out,
                                      uint32_t *direct_out) {
    memset(dst, 0, sizeof *dst);
    uint32_t n = src->count;
    uint32_t direct = n > 0 ? count_direct_removed(src, src_sentinels, flt) : 0;
    if (direct_out != NULL) {
        *direct_out = direct;
    }
    if (direct == 0) {
        dst->frame = *src;
        dst->sentinel_count = src_sentinel_count;
        if (removed_out != NULL) {
            *removed_out = 0;
        }
        return true;
    }
    dst->frame = (umber_frame){
        .clips = src->clips,
        .clip_count = src->clip_count,
        .clear = src->clear,
        .materials = src->materials,
        .material_count = src->material_count,
        .studio = src->studio,
    };
    uint8_t *flags = calloc(n, 3);
    uint32_t *prefix = calloc((size_t)n + 1, sizeof *prefix);
    if (flags == NULL || prefix == NULL) {
        free(flags);
        free(prefix);
        return false;
    }
    uint8_t *keep = flags;
    uint8_t *dropped_fb = flags + n;
    uint8_t *needs_sentinel = flags + (size_t)n * 2;
    mark_kept_commands(src, src_sentinels, flt, keep, dropped_fb, prefix);
    uint32_t kept_lenses = 0, kept_places = 0, removed = 0;
    bool has_sentinels = false;
    if (!compute_filtered_layout(src, src_sentinels, keep, needs_sentinel, prefix, &kept_lenses, &kept_places, &removed,
                                 &has_sentinels)) {
        free(flags);
        free(prefix);
        return false;
    }
    uint32_t out_total = prefix[n];
    if (removed_out != NULL) {
        *removed_out = removed;
    }
    dst->cmds = out_total > 0 ? malloc((size_t)out_total * sizeof *dst->cmds) : NULL;
    dst->sentinels = has_sentinels && out_total > 0 ? calloc(out_total, 1) : NULL;
    dst->lenses = kept_lenses > 0 ? malloc((size_t)kept_lenses * sizeof *dst->lenses) : NULL;
    dst->placements = kept_places > 0 ? malloc((size_t)kept_places * sizeof *dst->placements) : NULL;
    if ((out_total > 0 && dst->cmds == NULL) || (has_sentinels && out_total > 0 && dst->sentinels == NULL) ||
        (kept_lenses > 0 && dst->lenses == NULL) || (kept_places > 0 && dst->placements == NULL)) {
        free(flags);
        free(prefix);
        filtered_frame_free(dst);
        return false;
    }
    uint32_t out_k = 0, out_l = 0, out_p = 0, out_sentinels = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (!keep[k]) {
            continue;
        }
        umber_command cmd = src->commands[k];
        remap_kept_command(src, k, out_k, prefix, needs_sentinel[k] != 0, dst, &out_l, &out_p, &cmd);
        if (src_sentinels != NULL && src_sentinels[k] != 0) {
            if (dst->sentinels != NULL) {
                dst->sentinels[out_k] = 1;
            }
            out_sentinels++;
        }
        dst->cmds[out_k++] = cmd;
        if (needs_sentinel[k] != 0) {
            if (dst->sentinels != NULL) {
                dst->sentinels[out_k] = 1;
            }
            dst->cmds[out_k++] = (umber_command){
                .kind = UMBER_FILL, .element = cmd.element, .plane = cmd.plane, .reflect = UMBER_UNREFLECTED};
            out_sentinels++;
        }
    }
    free(flags);
    free(prefix);
    dst->sentinel_count = out_sentinels;
    dst->frame.commands = dst->cmds;
    dst->frame.count = out_k;
    dst->frame.lenses = dst->lenses;
    dst->frame.lens_count = out_l;
    dst->frame.placements = dst->placements;
    dst->frame.placement_count = out_p;
    return true;
}

static bool build_filtered_frame(const umber_frame *src, const umber_autopsy_filter *flt, filtered_frame *dst,
                                 uint32_t *removed_out, uint32_t *direct_out) {
    return build_filtered_frame_from(src, NULL, 0, flt, dst, removed_out, direct_out);
}

typedef struct filtered_seq {
    filtered_frame *frames;
    uint32_t count;
    uint64_t removed;
    uint64_t direct_removed;
} filtered_seq;

static void seq_free(filtered_seq *seq) {
    if (seq->frames != NULL) {
        for (uint32_t i = 0; i < seq->count; i++) {
            filtered_frame_free(&seq->frames[i]);
        }
        free(seq->frames);
    }
    memset(seq, 0, sizeof *seq);
}

static bool build_seq(const umber_frame *frames, uint32_t count, const umber_autopsy_filter *flt, filtered_seq *out) {
    memset(out, 0, sizeof *out);
    out->frames = calloc(count, sizeof *out->frames);
    if (out->frames == NULL) {
        return false;
    }
    out->count = count;
    if (filter_is_empty(flt)) {
        for (uint32_t i = 0; i < count; i++) {
            out->frames[i].frame = frames[i];
        }
        return true;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint32_t rem = 0, direct = 0;
        if (!build_filtered_frame(&frames[i], flt, &out->frames[i], &rem, &direct)) {
            seq_free(out);
            return false;
        }
        out->removed = sat_add_u64(out->removed, rem);
        out->direct_removed = sat_add_u64(out->direct_removed, direct);
    }
    return true;
}

static bool build_seq_from(const filtered_seq *base, const umber_autopsy_filter *flt, filtered_seq *out) {
    memset(out, 0, sizeof *out);
    out->frames = calloc(base->count, sizeof *out->frames);
    if (out->frames == NULL) {
        return false;
    }
    out->count = base->count;
    if (filter_is_empty(flt)) {
        for (uint32_t i = 0; i < base->count; i++) {
            out->frames[i].frame = base->frames[i].frame;
            out->frames[i].sentinel_count = base->frames[i].sentinel_count;
        }
        return true;
    }
    for (uint32_t i = 0; i < base->count; i++) {
        uint32_t rem = 0, direct = 0;
        if (!build_filtered_frame_from(&base->frames[i].frame, base->frames[i].sentinels,
                                       base->frames[i].sentinel_count, flt, &out->frames[i], &rem, &direct)) {
            seq_free(out);
            return false;
        }
        out->removed = sat_add_u64(out->removed, rem);
        out->direct_removed = sat_add_u64(out->direct_removed, direct);
    }
    return true;
}

static bool apply_material_ablation(filtered_seq *seq, uint32_t mask) {
    uint32_t term_mask = mask & (UMBER_ABLATE_NO_SPECULAR | UMBER_ABLATE_NO_DOME | UMBER_ABLATE_NO_RIM_LIGHT);
    if (term_mask == 0) {
        return true;
    }
    for (uint32_t f = 0; f < seq->count; f++) {
        filtered_frame *ff = &seq->frames[f];
        umber_frame *fr = &ff->frame;
        if (fr->material_count > 0 && fr->materials != NULL) {
            umber_material *mats = malloc(fr->material_count * sizeof *mats);
            if (mats == NULL) {
                return false;
            }
            memcpy(mats, fr->materials, fr->material_count * sizeof *mats);
            for (uint32_t m = 0; m < fr->material_count; m++) {
                if ((term_mask & UMBER_ABLATE_NO_SPECULAR) != 0) {
                    mats[m].studio_gain = 0.0f;
                    mats[m].ior = 1.0f;
                }
                if ((term_mask & UMBER_ABLATE_NO_DOME) != 0) {
                    mats[m].bulge = 0.0f;
                }
                if ((term_mask & UMBER_ABLATE_NO_RIM_LIGHT) != 0) {
                    mats[m].rim_light_width = 0.0f;
                    mats[m].rim_light_colour[3] = 0.0f;
                    mats[m].rim_light_colour2[3] = 0.0f;
                }
            }
            free(ff->materials);
            ff->materials = mats;
            fr->materials = mats;
        }
        if ((term_mask & UMBER_ABLATE_NO_RIM_LIGHT) != 0 && fr->placement_count > 0 && fr->placements != NULL) {
            if (ff->placements == NULL) {
                umber_material_placement *pls = malloc(fr->placement_count * sizeof *pls);
                if (pls == NULL) {
                    return false;
                }
                memcpy(pls, fr->placements, fr->placement_count * sizeof *pls);
                ff->placements = pls;
                fr->placements = pls;
            }
            for (uint32_t p = 0; p < fr->placement_count; p++) {
                ff->placements[p].rim_light_colour[3] = 0.0f;
                ff->placements[p].rim_light_colour2[3] = 0.0f;
            }
        }
    }
    return true;
}

static uint64_t next_rand(uint64_t *state) {
    uint64_t z = (*state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return da < db ? -1 : da > db ? 1 : 0;
}

static double percentile_sorted(const double *sorted, uint32_t n, double p) {
    if (n == 0) {
        return 0.0;
    }
    if (n == 1) {
        return sorted[0];
    }
    double pos = p * (double)(n - 1);
    uint32_t lo = (uint32_t)floor(pos);
    uint32_t hi = lo + 1 < n ? lo + 1 : n - 1;
    double frac = pos - (double)lo;
    return sorted[lo] + (sorted[hi] - sorted[lo]) * frac;
}

typedef struct stats_scratch {
    double *tmp;
    double *dev;
    double *buf;
    double *aux;
    double *rmad_g;
    double *riqr_g;
    double *rmad_c;
    double *riqr_c;
} stats_scratch;

static void stats_scratch_free(stats_scratch *sc) {
    free(sc->tmp);
    free(sc->dev);
    free(sc->buf);
    free(sc->aux);
    free(sc->rmad_g);
    free(sc->riqr_g);
    free(sc->rmad_c);
    free(sc->riqr_c);
    memset(sc, 0, sizeof *sc);
}

static bool stats_scratch_init(stats_scratch *sc, uint32_t rounds, uint32_t var_count) {
    memset(sc, 0, sizeof *sc);
    uint32_t max_n = rounds > var_count ? rounds : var_count;
    if (max_n == 0) {
        max_n = 1;
    }
    uint32_t r_n = rounds > 0 ? rounds : 1;
    uint32_t v_n = var_count > 0 ? var_count : 1;
    sc->tmp = malloc(max_n * sizeof *sc->tmp);
    sc->dev = malloc(max_n * sizeof *sc->dev);
    sc->buf = malloc(r_n * sizeof *sc->buf);
    sc->aux = malloc(r_n * sizeof *sc->aux);
    sc->rmad_g = malloc(v_n * sizeof *sc->rmad_g);
    sc->riqr_g = malloc(v_n * sizeof *sc->riqr_g);
    sc->rmad_c = malloc(v_n * sizeof *sc->rmad_c);
    sc->riqr_c = malloc(v_n * sizeof *sc->riqr_c);
    if (!sc->tmp || !sc->dev || !sc->buf || !sc->aux || !sc->rmad_g || !sc->riqr_g || !sc->rmad_c || !sc->riqr_c) {
        stats_scratch_free(sc);
        return false;
    }
    return true;
}

static umber_autopsy_stats compute_stats(const double *vals, uint32_t n, stats_scratch *sc) {
    umber_autopsy_stats s = {0};
    if (n == 0) {
        return s;
    }
    memcpy(sc->tmp, vals, n * sizeof *sc->tmp);
    if (n > 1) {
        qsort(sc->tmp, n, sizeof *sc->tmp, cmp_double);
    }
    s.min_ns = sc->tmp[0];
    s.max_ns = sc->tmp[n - 1];
    s.p50_ns = percentile_sorted(sc->tmp, n, 0.50);
    s.p95_ns = percentile_sorted(sc->tmp, n, 0.95);
    s.p99_ns = percentile_sorted(sc->tmp, n, 0.99);
    s.iqr_ns = percentile_sorted(sc->tmp, n, 0.75) - percentile_sorted(sc->tmp, n, 0.25);
    for (uint32_t i = 0; i < n; i++) {
        sc->dev[i] = fabs(sc->tmp[i] - s.p50_ns);
    }
    if (n > 1) {
        qsort(sc->dev, n, sizeof *sc->dev, cmp_double);
    }
    s.mad_ns = percentile_sorted(sc->dev, n, 0.50);
    return s;
}

static double median_of(const double *vals, uint32_t n, stats_scratch *sc) {
    return compute_stats(vals, n, sc).p50_ns;
}

typedef struct round_sample {
    bool gpu_valid;
    bool clock_valid;
    bool elements_overflow;
    bool viewport_extent_valid;
    int viewport_width;
    int viewport_height;
    double gpu_ns;
    double cpu_ns;
    double gpu_clock_mhz;
    double gpu_cycles;
    double cpu_spans[UMBER_SPANS];
    double pass_gpu_ns[UMBER_AUTOPSY_PASS_COUNT];
} round_sample;

static double parse_clock_mhz_text(const char *buf) {
    const char *star = strchr(buf, '*');
    if (star != NULL) {
        const char *line = star;
        while (line > buf && line[-1] != '\n') {
            line--;
        }
        const char *p = strchr(line, ':');
        p = (p != NULL && p < star) ? p + 1 : line;
        while (p < star && !isdigit((unsigned char)*p)) {
            p++;
        }
        char *end = NULL;
        double v = strtod(p, &end);
        if (end > p && isfinite(v) && v > 0.0 && v <= 20000.0) {
            return v;
        }
        return 0.0;
    }
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf || !isfinite(v) || v <= 0.0) {
        return 0.0;
    }
    if (v >= 10000000.0) {
        v /= 1000000.0;
    } else if (v >= 20000.0) {
        v /= 1000.0;
    }
    return (v > 0.0 && v <= 20000.0) ? v : 0.0;
}

static double read_clock_file_mhz(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return 0.0;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return 0.0;
    }
    char buf[512];
    size_t n = fread(buf, 1, sizeof buf - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    return parse_clock_mhz_text(buf);
}

typedef enum clock_format {
    CLOCK_FMT_ANY = 0,
    CLOCK_FMT_SCALAR_MHZ,
    CLOCK_FMT_SCALAR_HZ,
    CLOCK_FMT_DPM,
} clock_format;

static bool is_hspace(char c) {
    return c == ' ' || c == '\t';
}

static const char *skip_hspace(const char *p) {
    while (is_hspace(*p)) {
        p++;
    }
    return p;
}

static bool parse_ascii_decimal(const char *s, const char **end_out, double *val_out) {
    if (!isdigit((unsigned char)*s)) {
        return false;
    }
    const char *p = s;
    double v = 0.0;
    while (isdigit((unsigned char)*p)) {
        v = v * 10.0 + (double)(*p - '0');
        if (!isfinite(v)) {
            return false;
        }
        p++;
    }
    if (*p == '.') {
        p++;
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
        double scale = 0.1;
        while (isdigit((unsigned char)*p)) {
            v += (double)(*p - '0') * scale;
            scale *= 0.1;
            if (!isfinite(v)) {
                return false;
            }
            p++;
        }
    }
    *end_out = p;
    *val_out = v;
    return true;
}

static bool match_ci_unit(const char *s, const char *word, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (tolower((unsigned char)s[i]) != (unsigned char)word[i]) {
            return false;
        }
    }
    char next = s[len];
    return next == '\0' || next == ' ' || next == '\t' || next == '\r' || next == '\n';
}

static bool parse_freq_unit(const char *s, const char **end_out, double *scale_out) {
    if (match_ci_unit(s, "mhz", 3)) {
        *end_out = s + 3;
        *scale_out = 1.0;
        return true;
    }
    if (match_ci_unit(s, "khz", 3)) {
        *end_out = s + 3;
        *scale_out = 1e-3;
        return true;
    }
    if (match_ci_unit(s, "hz", 2)) {
        *end_out = s + 2;
        *scale_out = 1e-6;
        return true;
    }
    return false;
}

static double parse_strict_scalar_mhz(const char *buf, clock_format fmt) {
    const char *p = skip_hspace(buf);
    double v = 0.0;
    if (!parse_ascii_decimal(p, &p, &v) || v <= 0.0) {
        return 0.0;
    }
    p = skip_hspace(p);
    double scale = 0.0;
    bool has_unit = parse_freq_unit(p, &p, &scale);
    while (*p != '\0') {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            return 0.0;
        }
        p++;
    }
    if (has_unit) {
        v *= scale;
    } else if (fmt == CLOCK_FMT_SCALAR_HZ) {
        v /= 1000000.0;
        if (v < 1.0) {
            return 0.0;
        }
    } else if (fmt == CLOCK_FMT_ANY) {
        if (v >= 10000000.0) {
            v /= 1000000.0;
        } else if (v >= 20000.0) {
            v /= 1000.0;
        }
    }
    return (isfinite(v) && v > 0.0 && v <= 20000.0) ? v : 0.0;
}

static bool parse_strict_dpm_line(const char *line, const char *end, double *mhz_out, bool *active_out) {
    if (end > line && end[-1] == '\r') {
        end--;
    }
    const char *p = line;
    while (p < end && is_hspace(*p)) {
        p++;
    }
    if (p >= end || !isdigit((unsigned char)*p)) {
        return false;
    }
    while (p < end && isdigit((unsigned char)*p)) {
        p++;
    }
    while (p < end && is_hspace(*p)) {
        p++;
    }
    if (p >= end || *p != ':') {
        return false;
    }
    p++;
    while (p < end && is_hspace(*p)) {
        p++;
    }
    double v = 0.0;
    if (p >= end || !parse_ascii_decimal(p, &p, &v) || p > end) {
        return false;
    }
    while (p < end && is_hspace(*p)) {
        p++;
    }
    double scale = 0.0;
    if (p >= end || !parse_freq_unit(p, &p, &scale) || p > end) {
        return false;
    }
    while (p < end && is_hspace(*p)) {
        p++;
    }
    bool active = false;
    if (p < end && *p == '*') {
        active = true;
        p++;
    }
    while (p < end && is_hspace(*p)) {
        p++;
    }
    if (p != end) {
        return false;
    }
    double mhz = v * scale;
    if (!isfinite(mhz) || mhz > 20000.0 || (active ? mhz <= 0.0 : mhz < 0.0)) {
        return false;
    }
    *mhz_out = mhz;
    *active_out = active;
    return true;
}

static double parse_strict_dpm_mhz(const char *buf) {
    if (buf[0] == '\0') {
        return 0.0;
    }
    const char *p = buf;
    int active_count = 0;
    double active_mhz = 0.0;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        const char *end = nl != NULL ? nl : p + strlen(p);
        double mhz = 0.0;
        bool active = false;
        if (!parse_strict_dpm_line(p, end, &mhz, &active)) {
            return 0.0;
        }
        if (active) {
            active_count++;
            active_mhz = mhz;
        }
        p = nl != NULL ? nl + 1 : end;
    }
    return active_count == 1 ? active_mhz : 0.0;
}

static double parse_profiled_clock_mhz(const char *buf, size_t len, clock_format fmt) {
    if (len == 0 || memchr(buf, '\0', len) != NULL) {
        return 0.0;
    }
    if (fmt == CLOCK_FMT_DPM) {
        return parse_strict_dpm_mhz(buf);
    }
    if (fmt == CLOCK_FMT_SCALAR_MHZ || fmt == CLOCK_FMT_SCALAR_HZ) {
        return parse_strict_scalar_mhz(buf, fmt);
    }
    if (strchr(buf, ':') != NULL || strchr(buf, '*') != NULL) {
        return parse_strict_dpm_mhz(buf);
    }
    return parse_strict_scalar_mhz(buf, CLOCK_FMT_ANY);
}

static double read_strict_explicit_clock_mhz(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return 0.0;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return 0.0;
    }
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf, fp);
    bool err = ferror(fp) != 0;
    fclose(fp);
    if (err || n == 0 || n == sizeof buf) {
        return 0.0;
    }
    buf[n] = '\0';
    return parse_profiled_clock_mhz(buf, n, CLOCK_FMT_ANY);
}

static char *dup_string(const char *s) {
    size_t len = strlen(s);
    char *copy = malloc(len + 1);
    if (copy != NULL) {
        memcpy(copy, s, len + 1);
    }
    return copy;
}

typedef enum clock_mode {
    CLOCK_MODE_NONE = 0,
    CLOCK_MODE_EXPLICIT,
    CLOCK_MODE_AUTO,
} clock_mode;

typedef enum clock_source_kind {
    CLOCK_SRC_EXPLICIT = 0,
    CLOCK_SRC_DRM,
    CLOCK_SRC_AMD,
    CLOCK_SRC_DEVFREQ,
    CLOCK_SRC_KGSL_DEVFREQ,
    CLOCK_SRC_KGSL_GPUCLK,
} clock_source_kind;

typedef struct slot_clock {
    clock_mode mode;
    clock_source_kind src_kind;
    clock_format fmt;
    bool invalidated;
#if defined(__linux__)
    int endpoint_fd;
    bool pinned;
#endif
    char *path;
    char *gpu_dev;
    char *owner_dir;
    char *kgsl_dir;
    char *leaf;
    umber_device_identity bound;
} slot_clock;

static void slot_clock_free(slot_clock *clk) {
#if defined(__linux__)
    if (clk->pinned) {
        close(clk->endpoint_fd);
    }
#endif
    free(clk->path);
    free(clk->gpu_dev);
    free(clk->owner_dir);
    free(clk->kgsl_dir);
    free(clk->leaf);
    memset(clk, 0, sizeof *clk);
}

static bool device_identity_equal(const umber_device_identity *a, const umber_device_identity *b) {
    return a->generation != 0 && a->generation == b->generation && a->kind == b->kind && a->flags == b->flags &&
           a->drm_primary_major == b->drm_primary_major && a->drm_primary_minor == b->drm_primary_minor &&
           a->drm_render_major == b->drm_render_major && a->drm_render_minor == b->drm_render_minor &&
           a->pci_domain == b->pci_domain && a->pci_bus == b->pci_bus && a->pci_device == b->pci_device &&
           a->pci_function == b->pci_function;
}

static const char *explicit_clock_override(const char *override_path) {
    if (override_path != NULL && override_path[0] != '\0') {
        return override_path;
    }
    const char *env_path = getenv("UMBER_AUTOPSY_GPU_CLOCK_PATH");
    return (env_path != NULL && env_path[0] != '\0') ? env_path : NULL;
}

static double sample_standalone_gpu_clock(const char *override_path) {
    const char *explicit_path = explicit_clock_override(override_path);
    if (explicit_path != NULL) {
        return read_clock_file_mhz(explicit_path);
    }
    static const char *const CANDIDATES[] = {
        "/sys/kernel/gpu/gpu_clock",
        "/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq",
        "/sys/class/kgsl/kgsl-3d0/gpuclk",
        "/sys/class/drm/card0/gt_act_freq_mhz",
        "/sys/class/drm/card1/gt_act_freq_mhz",
        "/sys/class/drm/card0/device/pp_dpm_sclk",
        "/sys/class/drm/card1/device/pp_dpm_sclk",
    };
    for (size_t i = 0; i < sizeof CANDIDATES / sizeof *CANDIDATES; i++) {
        double mhz = read_clock_file_mhz(CANDIDATES[i]);
        if (mhz > 0.0) {
            return mhz;
        }
    }
#if defined(__linux__)
    DIR *dir = opendir("/sys/class/devfreq");
    if (dir != NULL) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] == '.') {
                continue;
            }
            if (strstr(ent->d_name, "gpu") == NULL && strstr(ent->d_name, "mali") == NULL &&
                strstr(ent->d_name, "kgsl") == NULL && strstr(ent->d_name, "18500000") == NULL) {
                continue;
            }
            size_t need = sizeof("/sys/class/devfreq//cur_freq") + strlen(ent->d_name);
            char *path = malloc(need);
            if (path == NULL) {
                closedir(dir);
                return 0.0;
            }
            snprintf(path, need, "/sys/class/devfreq/%s/cur_freq", ent->d_name);
            double mhz = read_clock_file_mhz(path);
            free(path);
            if (mhz > 0.0) {
                closedir(dir);
                return mhz;
            }
        }
        closedir(dir);
    }
#endif
    return 0.0;
}

#if defined(__linux__)
enum {
    SYSFS_PATH_MAX = 4096,
    SYSFS_MAX_HOPS = 16,
};

static char *join_path(const char *a, const char *b, bool *oom) {
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (la > SIZE_MAX - lb - 2u) {
        if (oom != NULL) {
            *oom = true;
        }
        return NULL;
    }
    char *out = malloc(la + lb + 2u);
    if (out == NULL) {
        if (oom != NULL) {
            *oom = true;
        }
        return NULL;
    }
    memcpy(out, a, la);
    out[la] = '/';
    memcpy(out + la + 1u, b, lb + 1u);
    return out;
}

static bool path_within_dir(const char *path, const char *dir) {
    size_t dlen = strlen(dir);
    if (dlen == 0 || dir[dlen - 1] == '/') {
        return false;
    }
    return strncmp(path, dir, dlen) == 0 && (path[dlen] == '\0' || path[dlen] == '/');
}

static bool path_strictly_within_dir(const char *path, const char *dir) {
    size_t dlen = strlen(dir);
    if (dlen == 0 || dir[dlen - 1] == '/') {
        return false;
    }
    return strncmp(path, dir, dlen) == 0 && path[dlen] == '/' && path[dlen + 1] != '\0';
}

static char *canonical_sys_path(const char *path, bool want_dir, bool *oom) {
    errno = 0;
    char *resolved = realpath(path, NULL);
    if (resolved == NULL) {
        if (errno == ENOMEM && oom != NULL) {
            *oom = true;
        }
        return NULL;
    }
    if (strncmp(resolved, "/sys/", 5) != 0) {
        free(resolved);
        return NULL;
    }
    struct stat st;
    if (stat(resolved, &st) != 0 || (want_dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode))) {
        free(resolved);
        return NULL;
    }
    return resolved;
}

static int open_dir_nofollow(const char *canon_dir) {
    if (strcmp(canon_dir, "/sys") != 0 && strncmp(canon_dir, "/sys/", 5) != 0) {
        return -1;
    }
    int fd = open("/sys", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || canon_dir[4] == '\0') {
        return fd;
    }
    const char *p = canon_dir + 5;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t clen = slash != NULL ? (size_t)(slash - p) : strlen(p);
        if (clen == 0 || clen >= 256u || (clen == 1 && p[0] == '.') || (clen == 2 && p[0] == '.' && p[1] == '.')) {
            close(fd);
            return -1;
        }
        char comp[256];
        memcpy(comp, p, clen);
        comp[clen] = '\0';
        int next = openat(fd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        if (next < 0) {
            return -1;
        }
        fd = next;
        p = slash != NULL ? slash + 1 : p + clen;
    }
    return fd;
}

static bool is_known_sysfs_alias_dir(const char *dir) {
    return strcmp(dir, "/sys/class/drm") == 0 || strcmp(dir, "/sys/class/devfreq") == 0 ||
           strcmp(dir, "/sys/class/kgsl") == 0 || strcmp(dir, "/sys/bus/pci/devices") == 0 ||
           strcmp(dir, "/sys/dev/char") == 0;
}

static bool verify_dir_device_link(const char *dir, const char *gpu_dev, bool *oom) {
    char *dev_link = join_path(dir, "device", oom);
    if (dev_link == NULL) {
        return false;
    }
    char *dev = canonical_sys_path(dev_link, true, oom);
    free(dev_link);
    bool ok = dev != NULL && strcmp(dev, gpu_dev) == 0;
    free(dev);
    return ok;
}

static bool verify_optional_device_link(const char *dir, const char *gpu_dev, bool *oom) {
    char *dev_link = join_path(dir, "device", oom);
    if (dev_link == NULL) {
        return false;
    }
    struct stat st;
    if (lstat(dev_link, &st) != 0) {
        int err = errno;
        free(dev_link);
        return err == ENOENT;
    }
    char *dev = canonical_sys_path(dev_link, true, oom);
    free(dev_link);
    bool ok = dev != NULL && strcmp(dev, gpu_dev) == 0;
    free(dev);
    return ok;
}

static bool split_path_component(char *rem, char *comp, size_t comp_cap, bool *has_more, bool *trailing_slash) {
    const char *slash = strchr(rem, '/');
    size_t clen = slash != NULL ? (size_t)(slash - rem) : strlen(rem);
    if (clen == 0 || clen >= comp_cap) {
        return false;
    }
    memcpy(comp, rem, clen);
    comp[clen] = '\0';
    *trailing_slash = slash != NULL;
    if (slash != NULL) {
        const char *rest = slash + 1;
        while (*rest == '/') {
            rest++;
        }
        *has_more = *rest != '\0';
        memmove(rem, rest, strlen(rest) + 1);
    } else {
        *has_more = false;
        rem[0] = '\0';
    }
    return true;
}

static bool prepend_link_target(int dirfd, const char *comp, bool has_more, bool trailing_slash, char *cur_dir,
                                char *rem, int *dirfd_io) {
    char linkbuf[SYSFS_PATH_MAX];
    ssize_t n = readlinkat(dirfd, comp, linkbuf, sizeof linkbuf - 1);
    if (n <= 0 || (size_t)n >= sizeof linkbuf - 1) {
        return false;
    }
    linkbuf[n] = '\0';
    char combined[SYSFS_PATH_MAX];
    int written = has_more ? snprintf(combined, sizeof combined, "%s/%s", linkbuf, rem)
                           : snprintf(combined, sizeof combined, "%s%s", linkbuf, trailing_slash ? "/" : "");
    if (written <= 0 || (size_t)written >= sizeof combined) {
        return false;
    }
    if (combined[0] == '/') {
        if (strncmp(combined, "/sys/", 5) != 0) {
            return false;
        }
        const char *rest = combined + 5;
        while (*rest == '/') {
            rest++;
        }
        int sys_fd = open_dir_nofollow("/sys");
        if (sys_fd < 0) {
            return false;
        }
        close(*dirfd_io);
        *dirfd_io = sys_fd;
        memcpy(cur_dir, "/sys", 5);
        memcpy(rem, rest, strlen(rest) + 1);
        return true;
    }
    memcpy(rem, combined, (size_t)written + 1);
    return true;
}

static bool step_parent_dir(char *cur_dir, int *dirfd_io) {
    char *last = strrchr(cur_dir, '/');
    if (last == NULL || last < cur_dir + 4) {
        return false;
    }
    *last = '\0';
    int parent_fd = open_dir_nofollow(cur_dir);
    if (parent_fd < 0) {
        return false;
    }
    close(*dirfd_io);
    *dirfd_io = parent_fd;
    return true;
}

static bool alias_target_allowed(const char *cur_dir, const char *comp, const char *owner_dir, const char *gpu_dev,
                                 bool allow_dev_linked, bool *oom) {
    char *entry = join_path(cur_dir, comp, oom);
    if (entry == NULL) {
        return false;
    }
    char *target = canonical_sys_path(entry, true, oom);
    free(entry);
    if (target == NULL || strlen(target) >= SYSFS_PATH_MAX) {
        free(target);
        return false;
    }
    bool ok = path_within_dir(target, owner_dir);
    if (!ok && gpu_dev != NULL && strcmp(cur_dir, "/sys/bus/pci/devices") == 0 && strcmp(target, gpu_dev) == 0) {
        ok = true;
    }
    if (!ok && allow_dev_linked && gpu_dev != NULL && strcmp(target, gpu_dev) != 0 &&
        verify_dir_device_link(target, gpu_dev, oom)) {
        ok = true;
    }
    free(target);
    return ok;
}

static int open_owned_sysfs_file(const char *owner_dir, const char *gpu_dev, const char *leaf, char **canon_out,
                                 bool *oom) {
    if (strlen(owner_dir) >= SYSFS_PATH_MAX || strlen(leaf) >= SYSFS_PATH_MAX) {
        return -1;
    }
    char cur_dir[SYSFS_PATH_MAX];
    char rem[SYSFS_PATH_MAX];
    memcpy(cur_dir, owner_dir, strlen(owner_dir) + 1);
    memcpy(rem, leaf, strlen(leaf) + 1);
    int dirfd = open_dir_nofollow(cur_dir);
    if (dirfd < 0) {
        return -1;
    }
    int hops = 0;
    while (rem[0] != '\0') {
        char comp[256];
        bool has_more = false, trailing_slash = false;
        if (!split_path_component(rem, comp, sizeof comp, &has_more, &trailing_slash)) {
            break;
        }
        if (strcmp(comp, ".") == 0) {
            continue;
        }
        if (strcmp(comp, "..") == 0) {
            if (!step_parent_dir(cur_dir, &dirfd)) {
                break;
            }
            continue;
        }
        struct stat st;
        if (fstatat(dirfd, comp, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            break;
        }
        if (S_ISLNK(st.st_mode)) {
            bool allowed = path_within_dir(cur_dir, owner_dir) ||
                           (is_known_sysfs_alias_dir(cur_dir) &&
                            alias_target_allowed(cur_dir, comp, owner_dir, gpu_dev, false, oom));
            if (++hops > SYSFS_MAX_HOPS || !allowed ||
                !prepend_link_target(dirfd, comp, has_more, trailing_slash, cur_dir, rem, &dirfd)) {
                break;
            }
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            size_t need = strlen(cur_dir) + 1 + strlen(comp) + 1;
            if (!has_more || need > sizeof cur_dir) {
                break;
            }
            int next_fd = openat(dirfd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next_fd < 0) {
                break;
            }
            close(dirfd);
            dirfd = next_fd;
            size_t cl = strlen(cur_dir);
            cur_dir[cl] = '/';
            memcpy(cur_dir + cl + 1, comp, strlen(comp) + 1);
            continue;
        }
        if (S_ISREG(st.st_mode) && !has_more && !trailing_slash && path_within_dir(cur_dir, owner_dir)) {
            int file_fd = openat(dirfd, comp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            close(dirfd);
            if (file_fd < 0) {
                return -1;
            }
            struct stat fst;
            if (fstat(file_fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_dev != st.st_dev ||
                fst.st_ino != st.st_ino) {
                close(file_fd);
                return -1;
            }
            if (canon_out != NULL) {
                *canon_out = join_path(cur_dir, comp, oom);
                if (*canon_out == NULL) {
                    close(file_fd);
                    return -1;
                }
            }
            return file_fd;
        }
        break;
    }
    close(dirfd);
    return -1;
}

static char *resolve_kgsl_devfreq_link(const char *kgsl_dir, const char *gpu_dev, bool *oom) {
    if (strlen(kgsl_dir) >= SYSFS_PATH_MAX) {
        return NULL;
    }
    char cur_dir[SYSFS_PATH_MAX];
    char rem[SYSFS_PATH_MAX] = "devfreq";
    memcpy(cur_dir, kgsl_dir, strlen(kgsl_dir) + 1);
    int dirfd = open_dir_nofollow(cur_dir);
    if (dirfd < 0) {
        return NULL;
    }
    int hops = 0;
    bool ok = true;
    while (ok && rem[0] != '\0') {
        char comp[256];
        bool has_more = false, trailing_slash = false;
        if (!split_path_component(rem, comp, sizeof comp, &has_more, &trailing_slash)) {
            ok = false;
            break;
        }
        if (strcmp(comp, ".") == 0) {
            continue;
        }
        if (strcmp(comp, "..") == 0) {
            ok = step_parent_dir(cur_dir, &dirfd);
            continue;
        }
        struct stat st;
        if (fstatat(dirfd, comp, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            ok = false;
            break;
        }
        if (S_ISLNK(st.st_mode)) {
            bool allowed = path_within_dir(cur_dir, kgsl_dir) ||
                           (is_known_sysfs_alias_dir(cur_dir) &&
                            alias_target_allowed(cur_dir, comp, kgsl_dir, gpu_dev, true, oom));
            ok = ++hops <= SYSFS_MAX_HOPS && allowed &&
                 prepend_link_target(dirfd, comp, has_more, trailing_slash, cur_dir, rem, &dirfd);
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            size_t need = strlen(cur_dir) + 1 + strlen(comp) + 1;
            int next_fd =
                need <= sizeof cur_dir ? openat(dirfd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
            if (next_fd < 0) {
                ok = false;
                break;
            }
            close(dirfd);
            dirfd = next_fd;
            size_t cl = strlen(cur_dir);
            cur_dir[cl] = '/';
            memcpy(cur_dir + cl + 1, comp, strlen(comp) + 1);
            continue;
        }
        ok = false;
    }
    close(dirfd);
    if (!ok || strcmp(cur_dir, kgsl_dir) == 0 || strcmp(cur_dir, gpu_dev) == 0) {
        return NULL;
    }
    if (path_strictly_within_dir(cur_dir, kgsl_dir)) {
        if (!verify_optional_device_link(cur_dir, gpu_dev, oom)) {
            return NULL;
        }
    } else if (!verify_dir_device_link(cur_dir, gpu_dev, oom)) {
        return NULL;
    }
    char *copy = dup_string(cur_dir);
    if (copy == NULL && oom != NULL) {
        *oom = true;
    }
    return copy;
}

static bool resolve_kgsl_devfreq_dir(const char *kgsl_dir, const char *gpu_dev, char **df_dir_out, bool *absent_out,
                                     bool *oom) {
    *df_dir_out = NULL;
    *absent_out = false;
    int kgsl_fd = open_dir_nofollow(kgsl_dir);
    if (kgsl_fd < 0) {
        return false;
    }
    struct stat st;
    if (fstatat(kgsl_fd, "devfreq", &st, AT_SYMLINK_NOFOLLOW) != 0) {
        int err = errno;
        close(kgsl_fd);
        if (err == ENOENT) {
            *absent_out = true;
        }
        return false;
    }
    close(kgsl_fd);
    if (!S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        return false;
    }
    char *df_dir = resolve_kgsl_devfreq_link(kgsl_dir, gpu_dev, oom);
    if (df_dir == NULL) {
        return false;
    }
    *df_dir_out = df_dir;
    return true;
}

static double read_strict_clock_fd(int fd, clock_format fmt) {
    char buf[4096];
    size_t total = 0;
    while (total < sizeof buf) {
        ssize_t r = read(fd, buf + total, sizeof buf - total);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 0.0;
        }
        if (r == 0) {
            break;
        }
        total += (size_t)r;
    }
    if (total == 0 || total == sizeof buf) {
        return 0.0;
    }
    buf[total] = '\0';
    return parse_profiled_clock_mhz(buf, total, fmt);
}

static bool has_digits_suffix(const char *name, const char *prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(name, prefix, plen) != 0) {
        return false;
    }
    const char *p = name + plen;
    if (*p == '\0') {
        return false;
    }
    while (*p != '\0') {
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
        p++;
    }
    return true;
}

static bool verify_dev_major_minor(const char *node_dir, int64_t want_major, int64_t want_minor, bool *oom) {
    int fd = open_owned_sysfs_file(node_dir, NULL, "dev", NULL, oom);
    if (fd < 0) {
        return false;
    }
    char buf[64];
    size_t total = 0;
    while (total < sizeof buf) {
        ssize_t r = read(fd, buf + total, sizeof buf - total);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        if (r == 0) {
            break;
        }
        total += (size_t)r;
    }
    close(fd);
    if (total == 0 || total == sizeof buf || memchr(buf, '\0', total) != NULL) {
        return false;
    }
    buf[total] = '\0';
    if (!isdigit((unsigned char)buf[0])) {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long long maj = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf || *end != ':' || !isdigit((unsigned char)end[1])) {
        return false;
    }
    char *end2 = NULL;
    long long min = strtoll(end + 1, &end2, 10);
    if (errno != 0 || end2 == end + 1) {
        return false;
    }
    while (*end2 != '\0') {
        if (!isspace((unsigned char)*end2)) {
            return false;
        }
        end2++;
    }
    return maj == want_major && min == want_minor;
}

static bool subsystem_matches(const char *dir, const char *expected, bool required, bool *oom) {
    char *sub_link = join_path(dir, "subsystem", oom);
    if (sub_link == NULL) {
        return false;
    }
    struct stat st;
    if (lstat(sub_link, &st) != 0) {
        int err = errno;
        free(sub_link);
        return !required && err == ENOENT;
    }
    char *sub = canonical_sys_path(sub_link, true, oom);
    free(sub_link);
    bool ok = sub != NULL && strcmp(sub, expected) == 0;
    free(sub);
    return ok;
}

static bool resolve_drm_char_node(int64_t major, int64_t minor, bool primary, char **node_out, char **dev_out,
                                  bool *oom) {
    if (major < 0 || minor < 0) {
        return false;
    }
    char char_path[96];
    snprintf(char_path, sizeof char_path, "/sys/dev/char/%lld:%lld", (long long)major, (long long)minor);
    char *node = canonical_sys_path(char_path, true, oom);
    if (node == NULL) {
        return false;
    }
    const char *base = strrchr(node, '/');
    base = base != NULL ? base + 1 : node;
    if (!has_digits_suffix(base, primary ? "card" : "renderD") ||
        !subsystem_matches(node, "/sys/class/drm", true, oom) || !verify_dev_major_minor(node, major, minor, oom)) {
        free(node);
        return false;
    }
    char *dev_link = join_path(node, "device", oom);
    char *dev = dev_link != NULL ? canonical_sys_path(dev_link, true, oom) : NULL;
    free(dev_link);
    if (dev == NULL || strcmp(dev, node) == 0) {
        free(dev);
        free(node);
        return false;
    }
    if (node_out != NULL) {
        *node_out = node;
    } else {
        free(node);
    }
    *dev_out = dev;
    return true;
}

static bool resolve_pci_endpoint(const umber_device_identity *id, char **dev_out, bool *oom) {
    if (id->pci_bus > 0xffu || id->pci_device > 0x1fu || id->pci_function > 0x7u) {
        return false;
    }
    char pci_path[96];
    snprintf(pci_path, sizeof pci_path, "/sys/bus/pci/devices/%04x:%02x:%02x.%u", id->pci_domain, id->pci_bus,
             id->pci_device, id->pci_function);
    char *dev = canonical_sys_path(pci_path, true, oom);
    if (dev == NULL) {
        return false;
    }
    if (!subsystem_matches(dev, "/sys/bus/pci", false, oom)) {
        free(dev);
        return false;
    }
    *dev_out = dev;
    return true;
}

static bool merge_endpoint(char **gpu_dev, char *cand_dev) {
    if (*gpu_dev == NULL) {
        *gpu_dev = cand_dev;
        return true;
    }
    bool same = strcmp(*gpu_dev, cand_dev) == 0;
    free(cand_dev);
    return same;
}

static bool resolve_gpu_endpoint(const umber_device_identity *id, char **gpu_dev_out, char **primary_card_out,
                                 bool *oom) {
    *gpu_dev_out = NULL;
    *primary_card_out = NULL;
    uint32_t known = id->flags & (UMBER_DEVICE_ID_DRM_PRIMARY | UMBER_DEVICE_ID_DRM_RENDER | UMBER_DEVICE_ID_PCI_BDF);
    if (known == 0) {
        return false;
    }
    char *gpu_dev = NULL;
    char *primary_card = NULL;
    bool ok = true;
    if (ok && (id->flags & UMBER_DEVICE_ID_DRM_PRIMARY) != 0) {
        char *dev = NULL;
        ok = resolve_drm_char_node(id->drm_primary_major, id->drm_primary_minor, true, &primary_card, &dev, oom) &&
             merge_endpoint(&gpu_dev, dev);
    }
    if (ok && (id->flags & UMBER_DEVICE_ID_DRM_RENDER) != 0) {
        char *dev = NULL;
        ok = resolve_drm_char_node(id->drm_render_major, id->drm_render_minor, false, NULL, &dev, oom) &&
             merge_endpoint(&gpu_dev, dev);
    }
    if (ok && (id->flags & UMBER_DEVICE_ID_PCI_BDF) != 0) {
        char *dev = NULL;
        ok = resolve_pci_endpoint(id, &dev, oom) && merge_endpoint(&gpu_dev, dev);
    }
    if (!ok || gpu_dev == NULL) {
        free(gpu_dev);
        free(primary_card);
        return false;
    }
    *gpu_dev_out = gpu_dev;
    *primary_card_out = primary_card;
    return true;
}

static void find_unique_class_dir(const char *class_root, const char *digit_prefix, const char *gpu_dev, char **dir_out,
                                  bool *ambiguous, bool *oom) {
    *dir_out = NULL;
    DIR *dir = opendir(class_root);
    if (dir == NULL) {
        return;
    }
    char *matched = NULL;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && !*ambiguous && !*oom) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        if (digit_prefix != NULL && !has_digits_suffix(ent->d_name, digit_prefix)) {
            continue;
        }
        char *entry = join_path(class_root, ent->d_name, oom);
        char *canon = entry != NULL ? canonical_sys_path(entry, true, oom) : NULL;
        free(entry);
        if (canon != NULL && strcmp(canon, gpu_dev) != 0 && verify_dir_device_link(canon, gpu_dev, oom)) {
            if (matched == NULL) {
                matched = canon;
                canon = NULL;
            } else if (strcmp(matched, canon) != 0) {
                *ambiguous = true;
            }
        }
        free(canon);
    }
    closedir(dir);
    if (*ambiguous || *oom) {
        free(matched);
        return;
    }
    *dir_out = matched;
}

typedef enum clock_cand_status {
    CLOCK_CAND_ABSENT = 0,
    CLOCK_CAND_OK,
    CLOCK_CAND_INVALID,
} clock_cand_status;

typedef struct bound_clock_choice {
    clock_source_kind src_kind;
    clock_format fmt;
    double mhz;
    char *canon_path;
    int endpoint_fd;
    char *owner_dir;
    char *kgsl_dir;
    char *leaf;
} bound_clock_choice;

static void bound_clock_choice_free(bound_clock_choice *c) {
    if (c->canon_path != NULL) {
        close(c->endpoint_fd);
    }
    free(c->canon_path);
    free(c->owner_dir);
    free(c->kgsl_dir);
    free(c->leaf);
    memset(c, 0, sizeof *c);
}

static clock_cand_status record_owned_clock_candidate(const char *owner_dir, const char *gpu_dev, const char *kgsl_dir,
                                                      const char *leaf, clock_source_kind src_kind, clock_format fmt,
                                                      bound_clock_choice *chosen, bool *ambiguous, bool *oom) {
    int owner_fd = open_dir_nofollow(owner_dir);
    if (owner_fd < 0) {
        return CLOCK_CAND_INVALID;
    }
    struct stat st;
    if (fstatat(owner_fd, leaf, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        int err = errno;
        close(owner_fd);
        return err == ENOENT ? CLOCK_CAND_ABSENT : CLOCK_CAND_INVALID;
    }
    close(owner_fd);
    char *canon = NULL;
    int fd = open_owned_sysfs_file(owner_dir, gpu_dev, leaf, &canon, oom);
    if (fd < 0) {
        free(canon);
        return CLOCK_CAND_INVALID;
    }
    double mhz = read_strict_clock_fd(fd, fmt);
    if (mhz <= 0.0) {
        close(fd);
        free(canon);
        return CLOCK_CAND_INVALID;
    }
    if (chosen->canon_path != NULL) {
        struct stat original, current;
        bool same = fstat(chosen->endpoint_fd, &original) == 0 && fstat(fd, &current) == 0 &&
                    original.st_dev == current.st_dev && original.st_ino == current.st_ino;
        close(fd);
        if (same && strcmp(chosen->canon_path, canon) == 0) {
            free(canon);
            return CLOCK_CAND_OK;
        }
        *ambiguous = true;
        free(canon);
        return CLOCK_CAND_INVALID;
    }
    /* Retain the open object so unlink and reuse of its name cannot
       substitute a new clock between samples, even after inode reuse. */
    chosen->endpoint_fd = fd;
    chosen->canon_path = canon;
    chosen->owner_dir = dup_string(owner_dir);
    chosen->leaf = dup_string(leaf);
    chosen->kgsl_dir = kgsl_dir != NULL ? dup_string(kgsl_dir) : NULL;
    if (chosen->owner_dir == NULL || chosen->leaf == NULL || (kgsl_dir != NULL && chosen->kgsl_dir == NULL)) {
        if (oom != NULL) {
            *oom = true;
        }
        bound_clock_choice_free(chosen);
        return CLOCK_CAND_INVALID;
    }
    chosen->src_kind = src_kind;
    chosen->fmt = fmt;
    chosen->mhz = mhz;
    return CLOCK_CAND_OK;
}

static void scan_kgsl_clocks(const char *gpu_dev, bound_clock_choice *chosen, bool *ambiguous, bool *invalid,
                             bool *oom) {
    if (*ambiguous || *invalid || *oom) {
        return;
    }
    char *kgsl_dir = NULL;
    find_unique_class_dir("/sys/class/kgsl", NULL, gpu_dev, &kgsl_dir, ambiguous, oom);
    if (*ambiguous || *oom || kgsl_dir == NULL) {
        free(kgsl_dir);
        return;
    }
    char *df_dir = NULL;
    bool df_absent = false;
    bool have_df = resolve_kgsl_devfreq_dir(kgsl_dir, gpu_dev, &df_dir, &df_absent, oom);
    if (!have_df && !df_absent) {
        *invalid = true;
        free(kgsl_dir);
        return;
    }
    if (have_df) {
        clock_cand_status st = record_owned_clock_candidate(
            df_dir, gpu_dev, kgsl_dir, "cur_freq", CLOCK_SRC_KGSL_DEVFREQ, CLOCK_FMT_SCALAR_HZ, chosen, ambiguous, oom);
        free(df_dir);
        if (st == CLOCK_CAND_INVALID) {
            *invalid = true;
            free(kgsl_dir);
            return;
        }
        if (st == CLOCK_CAND_ABSENT) {
            df_absent = true;
        }
    }
    if (df_absent && !*ambiguous && !*invalid && !*oom) {
        clock_cand_status st = record_owned_clock_candidate(kgsl_dir, gpu_dev, NULL, "gpuclk", CLOCK_SRC_KGSL_GPUCLK,
                                                            CLOCK_FMT_SCALAR_HZ, chosen, ambiguous, oom);
        if (st == CLOCK_CAND_INVALID) {
            *invalid = true;
        }
    }
    free(kgsl_dir);
}

static void scan_devfreq_clocks(const char *gpu_dev, bound_clock_choice *chosen, bool *ambiguous, bool *invalid,
                                bool *oom) {
    if (*ambiguous || *invalid || *oom) {
        return;
    }
    char *df_dir = NULL;
    find_unique_class_dir("/sys/class/devfreq", NULL, gpu_dev, &df_dir, ambiguous, oom);
    if (!*ambiguous && !*oom && df_dir != NULL) {
        clock_cand_status st = record_owned_clock_candidate(df_dir, gpu_dev, NULL, "cur_freq", CLOCK_SRC_DEVFREQ,
                                                            CLOCK_FMT_SCALAR_HZ, chosen, ambiguous, oom);
        if (st == CLOCK_CAND_INVALID) {
            *invalid = true;
        }
    }
    free(df_dir);
}

static double resolve_bound_sysfs_clock(const umber_device_identity *id, slot_clock *out_clk, bool *oom) {
    char *gpu_dev = NULL;
    char *primary_card = NULL;
    if (!resolve_gpu_endpoint(id, &gpu_dev, &primary_card, oom)) {
        return 0.0;
    }
    bool ambiguous = false;
    bool invalid = false;
    if (primary_card == NULL) {
        find_unique_class_dir("/sys/class/drm", "card", gpu_dev, &primary_card, &ambiguous, oom);
        if (primary_card != NULL && !subsystem_matches(primary_card, "/sys/class/drm", false, oom)) {
            free(primary_card);
            primary_card = NULL;
        }
    }
    bound_clock_choice chosen = {0};
    if (!ambiguous && !invalid && !*oom && primary_card != NULL) {
        if (record_owned_clock_candidate(primary_card, gpu_dev, NULL, "gt_act_freq_mhz", CLOCK_SRC_DRM,
                                         CLOCK_FMT_SCALAR_MHZ, &chosen, &ambiguous, oom) == CLOCK_CAND_INVALID) {
            invalid = true;
        }
    }
    if (!ambiguous && !invalid && !*oom) {
        if (record_owned_clock_candidate(gpu_dev, gpu_dev, NULL, "pp_dpm_sclk", CLOCK_SRC_AMD, CLOCK_FMT_DPM, &chosen,
                                         &ambiguous, oom) == CLOCK_CAND_INVALID) {
            invalid = true;
        }
    }
    scan_kgsl_clocks(gpu_dev, &chosen, &ambiguous, &invalid, oom);
    scan_devfreq_clocks(gpu_dev, &chosen, &ambiguous, &invalid, oom);
    free(primary_card);
    if (*oom || ambiguous || invalid || chosen.canon_path == NULL) {
        bound_clock_choice_free(&chosen);
        free(gpu_dev);
        return 0.0;
    }
    out_clk->mode = CLOCK_MODE_AUTO;
    out_clk->src_kind = chosen.src_kind;
    out_clk->fmt = chosen.fmt;
    out_clk->endpoint_fd = chosen.endpoint_fd;
    out_clk->pinned = true;
    out_clk->path = chosen.canon_path;
    out_clk->gpu_dev = gpu_dev;
    out_clk->owner_dir = chosen.owner_dir;
    out_clk->kgsl_dir = chosen.kgsl_dir;
    out_clk->leaf = chosen.leaf;
    out_clk->bound = *id;
    return chosen.mhz;
}

static bool verify_bound_auto_source(const slot_clock *clk) {
    bool oom = false;
    char *cur_gpu_dev = NULL;
    char *cur_primary = NULL;
    if (!resolve_gpu_endpoint(&clk->bound, &cur_gpu_dev, &cur_primary, &oom)) {
        return false;
    }
    bool ok = strcmp(cur_gpu_dev, clk->gpu_dev) == 0;
    if (ok && clk->src_kind == CLOCK_SRC_DRM && cur_primary != NULL) {
        ok = strcmp(cur_primary, clk->owner_dir) == 0;
    }
    free(cur_primary);
    free(cur_gpu_dev);
    if (!ok) {
        return false;
    }
    if (clk->src_kind == CLOCK_SRC_DRM) {
        return verify_dir_device_link(clk->owner_dir, clk->gpu_dev, &oom) &&
               subsystem_matches(clk->owner_dir, "/sys/class/drm", false, &oom);
    }
    if (clk->src_kind == CLOCK_SRC_DEVFREQ || clk->src_kind == CLOCK_SRC_KGSL_GPUCLK) {
        return verify_dir_device_link(clk->owner_dir, clk->gpu_dev, &oom);
    }
    if (clk->src_kind == CLOCK_SRC_KGSL_DEVFREQ) {
        if (clk->kgsl_dir == NULL || !verify_dir_device_link(clk->kgsl_dir, clk->gpu_dev, &oom)) {
            return false;
        }
        char *cur_df = NULL;
        bool df_absent = false;
        bool have_df = resolve_kgsl_devfreq_dir(clk->kgsl_dir, clk->gpu_dev, &cur_df, &df_absent, &oom);
        bool match = have_df && cur_df != NULL && strcmp(cur_df, clk->owner_dir) == 0;
        free(cur_df);
        return match;
    }
    return clk->src_kind == CLOCK_SRC_AMD;
}

static double read_auto_clock_mhz(const slot_clock *clk) {
    if (clk->gpu_dev == NULL || clk->owner_dir == NULL || clk->leaf == NULL || clk->path == NULL ||
        !verify_bound_auto_source(clk)) {
        return 0.0;
    }
    bool oom = false;
    char *cur_canon = NULL;
    int fd = open_owned_sysfs_file(clk->owner_dir, clk->gpu_dev, clk->leaf, &cur_canon, &oom);
    if (fd < 0) {
        free(cur_canon);
        return 0.0;
    }
    struct stat original, current;
    bool same = cur_canon != NULL && strcmp(cur_canon, clk->path) == 0 && clk->pinned &&
                fstat(clk->endpoint_fd, &original) == 0 && fstat(fd, &current) == 0 &&
                original.st_dev == current.st_dev && original.st_ino == current.st_ino;
    free(cur_canon);
    if (!same) {
        close(fd);
        return 0.0;
    }
    double mhz = read_strict_clock_fd(fd, clk->fmt);
    close(fd);
    return mhz;
}
#else
static double resolve_bound_sysfs_clock(const umber_device_identity *id, slot_clock *out_clk, bool *oom) {
    (void)id;
    (void)out_clk;
    (void)oom;
    return 0.0;
}

static double read_auto_clock_mhz(const slot_clock *clk) {
    (void)clk;
    return 0.0;
}
#endif

static void slot_clock_resolve(slot_clock *clk, const umber *core, const char *override_path, bool *oom) {
    slot_clock_free(clk);
    if (oom != NULL) {
        *oom = false;
    }
    const char *explicit_path = explicit_clock_override(override_path);
    if (explicit_path != NULL) {
        if (read_strict_explicit_clock_mhz(explicit_path) <= 0.0) {
            return;
        }
        clk->path = dup_string(explicit_path);
        if (clk->path == NULL) {
            if (oom != NULL) {
                *oom = true;
            }
            return;
        }
        clk->mode = CLOCK_MODE_EXPLICIT;
        clk->src_kind = CLOCK_SRC_EXPLICIT;
        clk->fmt = CLOCK_FMT_ANY;
        return;
    }
    umber_device_identity id = {0};
    if (!umber_device_info(core, &id) || id.kind == UMBER_DEVICE_CPU || id.kind == UMBER_DEVICE_UNKNOWN) {
        return;
    }
    bool local_oom = false;
    double mhz = resolve_bound_sysfs_clock(&id, clk, &local_oom);
    if (local_oom) {
        slot_clock_free(clk);
        if (oom != NULL) {
            *oom = true;
        }
        return;
    }
    if (mhz <= 0.0 || clk->mode != CLOCK_MODE_AUTO) {
        slot_clock_free(clk);
    }
}

static double read_slot_clock_mhz(const slot_clock *clk) {
    if (clk->mode == CLOCK_MODE_EXPLICIT) {
        return read_strict_explicit_clock_mhz(clk->path);
    }
    if (clk->mode == CLOCK_MODE_AUTO) {
        return read_auto_clock_mhz(clk);
    }
    return 0.0;
}

static double clock_sample_pre(const umber *g, slot_clock *clk) {
    if (clk == NULL || clk->mode == CLOCK_MODE_NONE || clk->path == NULL) {
        return 0.0;
    }
    if (clk->mode == CLOCK_MODE_AUTO) {
        umber_device_identity cur = {0};
        if (!umber_device_info(g, &cur) || !device_identity_equal(&cur, &clk->bound)) {
            clk->mode = CLOCK_MODE_NONE;
            clk->invalidated = true;
            return 0.0;
        }
    }
    double mhz = read_slot_clock_mhz(clk);
    if (mhz <= 0.0 && clk->mode == CLOCK_MODE_AUTO) {
        clk->mode = CLOCK_MODE_NONE;
        clk->invalidated = true;
    }
    return mhz;
}

static double clock_sample_post(const umber *g, slot_clock *clk) {
    if (clk == NULL || clk->mode == CLOCK_MODE_NONE || clk->path == NULL) {
        return 0.0;
    }
    if (clk->mode == CLOCK_MODE_AUTO) {
        umber_device_identity cur = {0};
        if (!umber_device_info(g, &cur) || !device_identity_equal(&cur, &clk->bound)) {
            clk->mode = CLOCK_MODE_NONE;
            clk->invalidated = true;
            return 0.0;
        }
    }
    double mhz = read_slot_clock_mhz(clk);
    if (clk->mode == CLOCK_MODE_AUTO) {
        umber_device_identity after = {0};
        if (mhz <= 0.0 || !umber_device_info(g, &after) || !device_identity_equal(&after, &clk->bound)) {
            clk->mode = CLOCK_MODE_NONE;
            clk->invalidated = true;
            return 0.0;
        }
    }
    return mhz;
}

double umber_autopsy_sample_gpu_mhz(const char *clock_path) {
    return sample_standalone_gpu_clock(clock_path);
}

static bool seq_has_tagged_elements(const filtered_seq *seq) {
    for (uint32_t f = 0; f < seq->count; f++) {
        const umber_frame *fr = &seq->frames[f].frame;
        for (uint32_t k = 0; k < fr->count; k++) {
            if (fr->commands[k].element != 0) {
                return true;
            }
        }
    }
    return false;
}

typedef struct seq_counters {
    u128_sum commands, instances, draws, pipeline_binds, descriptor_binds, pass_breaks;
    u128_sum lenses, lens_fallbacks, glyphs_drawn;
    u128_sum bytes_uploaded, instance_bytes, glyph_bytes, image_bytes, material_bytes, total_pixels;
    uint64_t memory_allocated;
    u128_sum kind_instances[UMBER_STAT_KINDS];
    u128_sum kind_pixels[UMBER_STAT_KINDS];
    bool viewport_pixels_seen;
    bool viewport_pixels_valid;
    int viewport_width;
    int viewport_height;
    u128_sum viewport_total_pixels;
    u128_sum viewport_kind_pixels[UMBER_STAT_KINDS];
} seq_counters;

enum {
    AUTOPSY_BASE_RECORD = UMBER_RECORD_ELEMENTS | UMBER_RECORD_PASSES | UMBER_RECORD_LENSES | UMBER_RECORD_KINDS,
};

static void accumulate_viewport_extent(const umber_record *rec, bool *valid, int *vp_w, int *vp_h) {
    bool has_ext =
        (rec->flags & UMBER_RECORD_VIEWPORT_EXTENT) != 0 && rec->viewport_width > 0 && rec->viewport_height > 0;
    if (!has_ext) {
        *valid = false;
    } else if (*vp_w == 0) {
        *vp_w = rec->viewport_width;
        *vp_h = rec->viewport_height;
    } else if (rec->viewport_width != *vp_w || rec->viewport_height != *vp_h) {
        *valid = false;
    }
}

static bool samples_match_extent(const round_sample *samples, uint32_t rounds, int width, int height) {
    if (rounds == 0 || width <= 0 || height <= 0) {
        return false;
    }
    for (uint32_t r = 0; r < rounds; r++) {
        if (!samples[r].viewport_extent_valid || samples[r].viewport_width != width ||
            samples[r].viewport_height != height) {
            return false;
        }
    }
    return true;
}

static void accumulate_viewport_counters(seq_counters *counters, const umber_record *rec) {
    bool has_vp = (rec->flags & UMBER_RECORD_VIEWPORT_PIXELS) != 0 &&
                  (rec->flags & UMBER_RECORD_VIEWPORT_EXTENT) != 0 && rec->viewport_width > 0 &&
                  rec->viewport_height > 0;
    if (!counters->viewport_pixels_seen) {
        counters->viewport_pixels_seen = true;
        if (has_vp) {
            counters->viewport_pixels_valid = true;
            counters->viewport_width = rec->viewport_width;
            counters->viewport_height = rec->viewport_height;
        }
    } else if (counters->viewport_pixels_valid) {
        if (!has_vp || rec->viewport_width != counters->viewport_width ||
            rec->viewport_height != counters->viewport_height) {
            counters->viewport_pixels_valid = false;
        }
    }
    if (counters->viewport_pixels_valid) {
        for (int k = 0; k < UMBER_STAT_KINDS; k++) {
            u128_add(&counters->viewport_kind_pixels[k], rec->viewport_kind_pixels[k]);
            u128_add(&counters->viewport_total_pixels, rec->viewport_kind_pixels[k]);
        }
    }
}

static void accumulate_seq_counters(seq_counters *counters, const umber_record *rec, uint32_t sentinels) {
    uint32_t cmds = rec->commands > sentinels ? rec->commands - sentinels : 0u;
    u128_add(&counters->commands, cmds);
    u128_add(&counters->instances, rec->instances);
    u128_add(&counters->draws, rec->draws);
    u128_add(&counters->pipeline_binds, rec->pipeline_binds);
    u128_add(&counters->descriptor_binds, rec->descriptor_binds);
    u128_add(&counters->pass_breaks, rec->pass_breaks);
    u128_add(&counters->lenses, rec->lenses);
    u128_add(&counters->lens_fallbacks, rec->lens_fallbacks);
    u128_add(&counters->glyphs_drawn, rec->glyphs_drawn);
    u128_add(&counters->bytes_uploaded, rec->bytes_uploaded);
    u128_add(&counters->instance_bytes, rec->instance_bytes);
    u128_add(&counters->glyph_bytes, rec->glyph_bytes);
    u128_add(&counters->image_bytes, rec->image_bytes);
    u128_add(&counters->material_bytes, rec->material_bytes);
    counters->memory_allocated = rec->memory_allocated;
    for (int k = 0; k < UMBER_STAT_KINDS; k++) {
        u128_add(&counters->kind_instances[k], rec->kind_instances[k]);
        u128_add(&counters->kind_pixels[k], rec->kind_pixels[k]);
        u128_add(&counters->total_pixels, rec->kind_pixels[k]);
    }
    accumulate_viewport_counters(counters, rec);
}

static bool measure_seq(umber *g, umber_target *target, const filtered_seq *seq, bool empty_floor, umber_record *rec,
                        slot_clock *clk, round_sample *sample, seq_counters *counters, char *why, size_t why_size) {
    memset(sample, 0, sizeof *sample);
    if (counters != NULL) {
        memset(counters, 0, sizeof *counters);
    }
    bool all_gpu = true;
    bool all_clk = clk != NULL && clk->mode != CLOCK_MODE_NONE && seq->count > 0;
    bool all_vp_ext = seq->count > 0;
    int vp_w = 0, vp_h = 0;
    double clk_sum = 0.0;
    double cycles_sum = 0.0;
    for (uint32_t f = 0; f < seq->count; f++) {
        double clk_pre = all_clk ? clock_sample_pre(g, clk) : 0.0;
        umber_frame empty = {.clear = seq->frames[f].frame.clear};
        const umber_frame *fr = empty_floor ? &empty : &seq->frames[f].frame;
        if (!umber_draw(g, target, fr, rec) || !umber_finish(g, rec)) {
            set_why(why, why_size, "draw/finish frame %u: %s", f, umber_error(g));
            return false;
        }
        double clk_post = all_clk ? clock_sample_post(g, clk) : 0.0;
        if ((rec->flags & UMBER_RECORD_SKIPPED) != 0 || (!empty_floor && rec->instances > 0 && rec->draws == 0)) {
            set_why(why, why_size, "frame %u draw was skipped by the backend", f);
            return false;
        }
        if ((rec->flags & UMBER_RECORD_ELEMENTS_OVERFLOW) != 0) {
            sample->elements_overflow = true;
        }
        accumulate_viewport_extent(rec, &all_vp_ext, &vp_w, &vp_h);
        double frame_clk = (clk_pre > 0.0 && clk_post > 0.0) ? 0.5 * (clk_pre + clk_post) : 0.0;
        if (frame_clk <= 0.0) {
            all_clk = false;
        } else {
            clk_sum += frame_clk;
        }
        if ((rec->flags & UMBER_RECORD_GPU_TIMED) == 0) {
            all_gpu = false;
        } else {
            sample->gpu_ns += (double)rec->gpu_ns;
            if (frame_clk > 0.0) {
                cycles_sum += (double)rec->gpu_ns * (frame_clk / 1000.0);
            }
            for (uint32_t p = 0; p < rec->pass_count; p++) {
                umber_autopsy_pass_kind bucket = pass_bucket_of(rec->passes[p].name);
                sample->pass_gpu_ns[bucket] += (double)rec->passes[p].gpu_ns;
            }
        }
        for (int s = 0; s < UMBER_SPANS; s++) {
            sample->cpu_spans[s] += (double)rec->cpu_ns[s];
            if (s < UMBER_SPAN_WAIT) {
                sample->cpu_ns += (double)rec->cpu_ns[s];
            }
        }
        if (counters != NULL) {
            uint32_t sentinels = empty_floor ? 0u : seq->frames[f].sentinel_count;
            accumulate_seq_counters(counters, rec, sentinels);
        }
    }
    sample->gpu_valid = all_gpu;
    sample->clock_valid = all_clk;
    sample->viewport_extent_valid = all_vp_ext;
    sample->viewport_width = all_vp_ext ? vp_w : 0;
    sample->viewport_height = all_vp_ext ? vp_h : 0;
    double denom = (double)seq->count;
    sample->gpu_clock_mhz = all_clk ? clk_sum / denom : 0.0;
    sample->gpu_ns = all_gpu ? sample->gpu_ns / denom : 0.0;
    sample->gpu_cycles = (all_gpu && all_clk) ? cycles_sum / denom : 0.0;
    sample->cpu_ns /= denom;
    for (int s = 0; s < UMBER_SPANS; s++) {
        sample->cpu_spans[s] /= denom;
    }
    for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
        sample->pass_gpu_ns[p] = all_gpu ? sample->pass_gpu_ns[p] / denom : 0.0;
    }
    return true;
}

typedef struct elem_probe {
    uint32_t element;
    bool measured;
    bool incomplete;
    u128_sum commands_sum;
    u128_sum instances_sum;
    u128_sum glyphs_sum;
    u128_sum pixels_sum;
    u128_sum owned_gpu_sum;
    double score_sum;
    uint32_t commands;
    uint32_t instances;
    uint32_t glyphs;
    uint64_t pixels;
    uint64_t owned_gpu_ns;
    double score;
} elem_probe;

static int cmp_elem_probe(const void *a, const void *b) {
    const elem_probe *ea = a;
    const elem_probe *eb = b;
    if (ea->measured != eb->measured) {
        return ea->measured ? -1 : 1;
    }
    if (ea->score != eb->score) {
        return ea->score > eb->score ? -1 : 1;
    }
    if (ea->pixels != eb->pixels) {
        return ea->pixels > eb->pixels ? -1 : 1;
    }
    return ea->element < eb->element ? -1 : ea->element > eb->element ? 1 : 0;
}

static elem_probe *probe_find_or_add(elem_probe **arr, uint32_t *count, uint32_t *cap, uint32_t eid) {
    for (uint32_t i = 0; i < *count; i++) {
        if ((*arr)[i].element == eid) {
            return &(*arr)[i];
        }
    }
    if (*count == *cap) {
        uint32_t nc = *cap ? *cap * 2 : 64;
        elem_probe *grown = realloc(*arr, (size_t)nc * sizeof *grown);
        if (grown == NULL) {
            return NULL;
        }
        *arr = grown;
        *cap = nc;
    }
    elem_probe *ep = &(*arr)[(*count)++];
    *ep = (elem_probe){.element = eid};
    return ep;
}

static bool probe_overflow_elements(const umber *g, const umber_record *rec, elem_probe **arr, uint32_t *count,
                                    uint32_t *cap, char *why, size_t why_size) {
    const uint32_t *ids = NULL;
    uint32_t n = 0;
    if (!umber_overflow_elements(g, rec, &ids, &n)) {
        set_why(why, why_size, "incomplete overflow element tracking for frame %llu", (unsigned long long)rec->frame);
        return false;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (ids[i] == 0) {
            continue;
        }
        elem_probe *ep = probe_find_or_add(arr, count, cap, ids[i]);
        if (ep == NULL) {
            set_why(why, why_size, "out of memory collecting overflow elements");
            return false;
        }
        ep->incomplete = true;
    }
    return true;
}

static void probe_frame_main_and_px(const umber_record *rec, double *main_ns_out, double *px_out) {
    double main_ns = 0.0;
    if (rec->flags & UMBER_RECORD_GPU_TIMED) {
        for (uint32_t p = 0; p < rec->pass_count; p++) {
            if (strcmp(rec->passes[p].name, "main") == 0) {
                main_ns += (double)rec->passes[p].gpu_ns;
            }
        }
    }
    u128_sum frame_px = {0};
    for (int k = 0; k < UMBER_STAT_KINDS; k++) {
        u128_add(&frame_px, rec->kind_pixels[k]);
    }
    if (frame_px.hi == 0 && frame_px.lo == 0) {
        for (uint32_t e = 0; e < rec->element_count; e++) {
            u128_add(&frame_px, rec->elements[e].pixels);
        }
    }
    *main_ns_out = main_ns;
    *px_out = u128_to_double(frame_px);
}

static bool build_duplicate_sentinel_frame(const filtered_frame *ff, filtered_frame *dst) {
    memset(dst, 0, sizeof *dst);
    const umber_frame *fr = &ff->frame;
    uint32_t n = fr->count;
    uint32_t *out_prefix = calloc((size_t)n + 1, sizeof *out_prefix);
    if (out_prefix == NULL) {
        return false;
    }
    uint32_t lens_refs = 0, place_refs = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t add = ff->sentinels[k] != 0 ? 2u : 1u;
        if (out_prefix[k] > UINT32_MAX - add) {
            free(out_prefix);
            return false;
        }
        out_prefix[k + 1] = out_prefix[k] + add;
        const umber_command *c = &fr->commands[k];
        if (c->kind == UMBER_LENS && c->ref < fr->lens_count) {
            lens_refs++;
        } else if (c->kind == UMBER_MATERIAL && c->ref < fr->placement_count) {
            place_refs++;
        }
    }
    uint32_t out_total = out_prefix[n];
    dst->cmds = out_total > 0 ? malloc((size_t)out_total * sizeof *dst->cmds) : NULL;
    dst->lenses = lens_refs > 0 ? malloc((size_t)lens_refs * sizeof *dst->lenses) : NULL;
    dst->placements = place_refs > 0 ? malloc((size_t)place_refs * sizeof *dst->placements) : NULL;
    if ((out_total > 0 && dst->cmds == NULL) || (lens_refs > 0 && dst->lenses == NULL) ||
        (place_refs > 0 && dst->placements == NULL)) {
        free(out_prefix);
        filtered_frame_free(dst);
        return false;
    }
    dst->frame = (umber_frame){
        .clips = fr->clips,
        .clip_count = fr->clip_count,
        .clear = fr->clear,
        .materials = fr->materials,
        .material_count = fr->material_count,
        .studio = fr->studio,
    };
    uint32_t out_k = 0, out_l = 0, out_p = 0;
    for (uint32_t k = 0; k < n; k++) {
        umber_command cmd = fr->commands[k];
        remap_kept_command(fr, k, out_k, out_prefix, false, dst, &out_l, &out_p, &cmd);
        dst->cmds[out_k++] = cmd;
        if (ff->sentinels[k] != 0) {
            dst->cmds[out_k++] = cmd;
        }
    }
    free(out_prefix);
    dst->frame.commands = dst->cmds;
    dst->frame.count = out_k;
    dst->frame.lenses = dst->lenses;
    dst->frame.lens_count = out_l;
    dst->frame.placements = dst->placements;
    dst->frame.placement_count = out_p;
    return true;
}

typedef struct probe_elem_snap {
    uint32_t element;
    uint32_t commands;
    uint32_t instances;
    uint32_t glyphs;
    uint64_t pixels;
    uint64_t gpu_ns;
} probe_elem_snap;

typedef struct probe_frame_snap {
    uint32_t lenses;
    uint32_t fallbacks;
    uint32_t instances;
    uint32_t elem_count;
    bool overflow;
    double main_ns;
    double frame_px;
    probe_elem_snap elems[UMBER_MAX_ELEMENTS];
    uint32_t sent_sub[UMBER_MAX_ELEMENTS];
    uint32_t *overflow_ids;
    uint32_t overflow_count;
} probe_frame_snap;

static uint32_t sentinel_count_for_element(const filtered_frame *ff, uint32_t eid) {
    uint32_t n = 0;
    for (uint32_t k = 0; k < ff->frame.count; k++) {
        if (ff->sentinels[k] != 0 && ff->frame.commands[k].element == eid) {
            n++;
        }
    }
    return n;
}

static bool probe_draw_checked(umber *g, umber_target *target, const umber_frame *fr, umber_record *rec,
                               const char *label, uint32_t frame_idx, char *why, size_t why_size) {
    if (!umber_draw(g, target, fr, rec) || !umber_finish(g, rec)) {
        set_why(why, why_size, "%s %u: %s", label, frame_idx, umber_error(g));
        return false;
    }
    if ((rec->flags & UMBER_RECORD_SKIPPED) != 0 || (rec->instances > 0 && rec->draws == 0)) {
        set_why(why, why_size, "%s %u draw was skipped by the backend", label, frame_idx);
        return false;
    }
    return true;
}

static bool probe_capture_snapshot(const umber *g, const umber_record *rec, probe_frame_snap *snap, char *why,
                                   size_t why_size) {
    snap->lenses = rec->lenses;
    snap->fallbacks = rec->lens_fallbacks;
    snap->instances = rec->instances;
    snap->elem_count = rec->element_count;
    snap->overflow = (rec->flags & UMBER_RECORD_ELEMENTS_OVERFLOW) != 0;
    snap->overflow_ids = NULL;
    snap->overflow_count = 0;
    probe_frame_main_and_px(rec, &snap->main_ns, &snap->frame_px);
    for (uint32_t e = 0; e < snap->elem_count; e++) {
        const umber_element_cost *ec = &rec->elements[e];
        snap->elems[e] = (probe_elem_snap){
            .element = ec->element,
            .commands = ec->commands,
            .instances = ec->instances,
            .glyphs = ec->glyphs,
            .pixels = ec->pixels,
            .gpu_ns = ec->gpu_ns,
        };
        snap->sent_sub[e] = 0;
    }
    if (!snap->overflow) {
        return true;
    }
    const uint32_t *ids = NULL;
    uint32_t n = 0;
    if (!umber_overflow_elements(g, rec, &ids, &n)) {
        set_why(why, why_size, "incomplete overflow element tracking for frame %llu", (unsigned long long)rec->frame);
        return false;
    }
    if (n > 0) {
        snap->overflow_ids = malloc((size_t)n * sizeof *snap->overflow_ids);
        if (snap->overflow_ids == NULL) {
            set_why(why, why_size, "out of memory collecting overflow elements");
            return false;
        }
        memcpy(snap->overflow_ids, ids, (size_t)n * sizeof *snap->overflow_ids);
        snap->overflow_count = n;
    }
    return true;
}

static bool probe_match_dup(const filtered_frame *ff, const umber_record *rec, probe_frame_snap *snap) {
    bool dup_overflow = (rec->flags & UMBER_RECORD_ELEMENTS_OVERFLOW) != 0;
    if (rec->lenses != snap->lenses || rec->lens_fallbacks != snap->fallbacks || rec->instances != snap->instances ||
        rec->element_count != snap->elem_count || dup_overflow != snap->overflow) {
        return false;
    }
    for (uint32_t e = 0; e < snap->elem_count; e++) {
        const probe_elem_snap *base = &snap->elems[e];
        const umber_element_cost *dup = &rec->elements[e];
        if (dup->element != base->element || dup->commands < base->commands) {
            return false;
        }
        uint32_t delta = dup->commands - base->commands;
        if (delta > sentinel_count_for_element(ff, base->element)) {
            return false;
        }
        snap->sent_sub[e] = delta;
    }
    return true;
}

static bool probe_commit_snapshot(const probe_frame_snap *snap, elem_probe **arr, uint32_t *count, uint32_t *cap,
                                  bool *truncated_out, char *why, size_t why_size) {
    for (uint32_t e = 0; e < snap->elem_count; e++) {
        const probe_elem_snap *ec = &snap->elems[e];
        if (ec->element == 0) {
            continue;
        }
        elem_probe *ep = probe_find_or_add(arr, count, cap, ec->element);
        if (ep == NULL) {
            set_why(why, why_size, "out of memory collecting elements");
            return false;
        }
        uint32_t cmds = ec->commands > snap->sent_sub[e] ? ec->commands - snap->sent_sub[e] : 0u;
        ep->measured = true;
        u128_add(&ep->commands_sum, cmds);
        u128_add(&ep->instances_sum, ec->instances);
        u128_add(&ep->glyphs_sum, ec->glyphs);
        u128_add(&ep->pixels_sum, ec->pixels);
        u128_add(&ep->owned_gpu_sum, ec->gpu_ns);
        ep->score_sum += (double)ec->gpu_ns;
        if (snap->frame_px > 0.0) {
            ep->score_sum += snap->main_ns * ((double)ec->pixels / snap->frame_px);
        }
    }
    if (snap->overflow) {
        *truncated_out = true;
        for (uint32_t i = 0; i < snap->overflow_count; i++) {
            if (snap->overflow_ids[i] == 0) {
                continue;
            }
            elem_probe *ep = probe_find_or_add(arr, count, cap, snap->overflow_ids[i]);
            if (ep == NULL) {
                set_why(why, why_size, "out of memory collecting overflow elements");
                return false;
            }
            ep->incomplete = true;
        }
    }
    return true;
}

static bool probe_plain_frame(umber *g, umber_target *target, const filtered_frame *ff, uint32_t frame_idx,
                              umber_record *rec, elem_probe **arr, uint32_t *count, uint32_t *cap, bool *truncated_out,
                              char *why, size_t why_size) {
    if (!probe_draw_checked(g, target, &ff->frame, rec, "probe frame", frame_idx, why, why_size)) {
        return false;
    }
    double frame_main_ns = 0.0, frame_px = 0.0;
    probe_frame_main_and_px(rec, &frame_main_ns, &frame_px);
    for (uint32_t e = 0; e < rec->element_count; e++) {
        const umber_element_cost *ec = &rec->elements[e];
        if (ec->element == 0) {
            continue;
        }
        elem_probe *ep = probe_find_or_add(arr, count, cap, ec->element);
        if (ep == NULL) {
            set_why(why, why_size, "out of memory collecting elements");
            return false;
        }
        ep->measured = true;
        u128_add(&ep->commands_sum, ec->commands);
        u128_add(&ep->instances_sum, ec->instances);
        u128_add(&ep->glyphs_sum, ec->glyphs);
        u128_add(&ep->pixels_sum, ec->pixels);
        u128_add(&ep->owned_gpu_sum, ec->gpu_ns);
        ep->score_sum += (double)ec->gpu_ns;
        if (frame_px > 0.0) {
            ep->score_sum += frame_main_ns * ((double)ec->pixels / frame_px);
        }
    }
    if ((rec->flags & UMBER_RECORD_ELEMENTS_OVERFLOW) != 0) {
        *truncated_out = true;
        if (!probe_overflow_elements(g, rec, arr, count, cap, why, why_size)) {
            return false;
        }
    }
    return true;
}

static bool probe_sentinel_frame(umber *g, umber_target *target, const filtered_frame *ff, uint32_t frame_idx,
                                 umber_record *rec, elem_probe **arr, uint32_t *count, uint32_t *cap,
                                 bool *truncated_out, char *why, size_t why_size) {
    filtered_frame dup;
    if (!build_duplicate_sentinel_frame(ff, &dup)) {
        set_why(why, why_size, "out of memory probing sentinels on frame %u", frame_idx);
        return false;
    }
    probe_frame_snap snap;
    memset(&snap, 0, sizeof snap);
    bool consistent = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!probe_draw_checked(g, target, &ff->frame, rec, "probe frame", frame_idx, why, why_size) ||
            !probe_capture_snapshot(g, rec, &snap, why, why_size)) {
            free(snap.overflow_ids);
            filtered_frame_free(&dup);
            return false;
        }
        if (snap.elem_count == 0) {
            consistent = true;
            break;
        }
        if (!probe_draw_checked(g, target, &dup.frame, rec, "probe sentinel frame", frame_idx, why, why_size)) {
            free(snap.overflow_ids);
            filtered_frame_free(&dup);
            return false;
        }
        if (probe_match_dup(ff, rec, &snap)) {
            consistent = true;
            break;
        }
        free(snap.overflow_ids);
        snap.overflow_ids = NULL;
        snap.overflow_count = 0;
    }
    filtered_frame_free(&dup);
    if (!consistent) {
        free(snap.overflow_ids);
        set_why(why, why_size, "probe sentinel frame %u changed plan between draws", frame_idx);
        return false;
    }
    bool ok = probe_commit_snapshot(&snap, arr, count, cap, truncated_out, why, why_size);
    free(snap.overflow_ids);
    return ok;
}

static void finalize_elem_probes(elem_probe *arr, uint32_t count, uint32_t frame_count) {
    for (uint32_t i = 0; i < count; i++) {
        bool complete = arr[i].measured && !arr[i].incomplete;
        arr[i].measured = complete;
        if (complete) {
            arr[i].score = arr[i].score_sum;
            arr[i].commands = u128_mean_u32(arr[i].commands_sum, frame_count);
            arr[i].instances = u128_mean_u32(arr[i].instances_sum, frame_count);
            arr[i].glyphs = u128_mean_u32(arr[i].glyphs_sum, frame_count);
            arr[i].pixels = u128_div_u32(arr[i].pixels_sum, frame_count, false);
            arr[i].owned_gpu_ns = u128_div_u32(arr[i].owned_gpu_sum, frame_count, false);
        } else {
            arr[i].score = 0.0;
            arr[i].commands = 0;
            arr[i].instances = 0;
            arr[i].glyphs = 0;
            arr[i].pixels = 0;
            arr[i].owned_gpu_ns = 0;
        }
    }
    if (count > 1) {
        qsort(arr, count, sizeof *arr, cmp_elem_probe);
    }
}

static bool probe_elements(umber *g, umber_target *target, const filtered_seq *full_seq, umber_record *rec,
                           elem_probe **out_arr, uint32_t *out_count, bool *truncated_out, char *why, size_t why_size) {
    elem_probe *arr = NULL;
    uint32_t count = 0, cap = 0;
    *truncated_out = false;
    for (uint32_t f = 0; f < full_seq->count; f++) {
        const filtered_frame *ff = &full_seq->frames[f];
        bool ok = (ff->sentinel_count > 0 && ff->sentinels != NULL)
                      ? probe_sentinel_frame(g, target, ff, f, rec, &arr, &count, &cap, truncated_out, why, why_size)
                      : probe_plain_frame(g, target, ff, f, rec, &arr, &count, &cap, truncated_out, why, why_size);
        if (!ok) {
            free(arr);
            return false;
        }
    }
    finalize_elem_probes(arr, count, full_seq->count);
    *out_arr = arr;
    *out_count = count;
    return true;
}

typedef enum variant_kind {
    VAR_FULL = 0,
    VAR_FLOOR,
    VAR_PRIM,
    VAR_ELEM,
} variant_kind;

typedef struct variant {
    variant_kind type;
    uint16_t prim_kind;
    elem_probe elem;
    filtered_seq seq;
    seq_counters counters;
    round_sample *samples;
} variant;

static void variants_free(variant *vars, uint32_t count) {
    if (vars == NULL) {
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        seq_free(&vars[i].seq);
        free(vars[i].samples);
    }
    free(vars);
}

static void fill_baseline(umber_autopsy_baseline *dst, const round_sample *samples, uint32_t rounds,
                          const seq_counters *c, uint32_t frame_count, int width, int height, bool gpu_ok,
                          stats_scratch *sc) {
    if (gpu_ok) {
        for (uint32_t r = 0; r < rounds; r++) {
            sc->buf[r] = samples[r].gpu_ns;
        }
        dst->gpu = compute_stats(sc->buf, rounds, sc);
        for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
            for (uint32_t r = 0; r < rounds; r++) {
                sc->buf[r] = samples[r].pass_gpu_ns[p];
            }
            dst->passes[p] = compute_stats(sc->buf, rounds, sc);
        }
    }
    for (uint32_t r = 0; r < rounds; r++) {
        sc->buf[r] = samples[r].cpu_ns;
    }
    dst->cpu = compute_stats(sc->buf, rounds, sc);
    for (int s = 0; s < UMBER_SPANS; s++) {
        for (uint32_t r = 0; r < rounds; r++) {
            sc->buf[r] = samples[r].cpu_spans[s];
        }
        dst->cpu_spans[s] = compute_stats(sc->buf, rounds, sc);
    }
    dst->commands = u128_mean_u32(c->commands, frame_count);
    dst->instances = u128_mean_u32(c->instances, frame_count);
    dst->draws = u128_mean_u32(c->draws, frame_count);
    dst->pipeline_binds = u128_mean_u32(c->pipeline_binds, frame_count);
    dst->descriptor_binds = u128_mean_u32(c->descriptor_binds, frame_count);
    dst->pass_breaks = u128_mean_u32(c->pass_breaks, frame_count);
    dst->lenses = u128_mean_u32(c->lenses, frame_count);
    dst->lens_fallbacks = u128_mean_u32(c->lens_fallbacks, frame_count);
    dst->glyphs_drawn = u128_mean_u32(c->glyphs_drawn, frame_count);
    dst->bytes_uploaded = u128_div_u32(c->bytes_uploaded, frame_count, false);
    dst->instance_bytes = u128_div_u32(c->instance_bytes, frame_count, false);
    dst->glyph_bytes = u128_div_u32(c->glyph_bytes, frame_count, false);
    dst->image_bytes = u128_div_u32(c->image_bytes, frame_count, false);
    dst->material_bytes = u128_div_u32(c->material_bytes, frame_count, false);
    dst->total_pixels = u128_div_u32(c->total_pixels, frame_count, false);
    dst->memory_allocated = c->memory_allocated;
    bool vp_ok = c->viewport_pixels_seen && c->viewport_pixels_valid && c->viewport_width == width &&
                 c->viewport_height == height && samples_match_extent(samples, rounds, width, height);
    dst->viewport_pixels_available = vp_ok;
    dst->viewport_total_pixels = vp_ok ? u128_div_u32(c->viewport_total_pixels, frame_count, false) : 0;
    for (int k = 0; k < UMBER_STAT_KINDS; k++) {
        dst->kind_instances[k] = u128_mean_u32(c->kind_instances[k], frame_count);
        dst->kind_pixels[k] = u128_div_u32(c->kind_pixels[k], frame_count, false);
        dst->viewport_kind_pixels[k] = vp_ok ? u128_div_u32(c->viewport_kind_pixels[k], frame_count, false) : 0;
    }
}

static void paired_ablation_stats(const round_sample *full, const round_sample *var, uint32_t rounds, bool gpu_ok,
                                  stats_scratch *sc, umber_autopsy_stats *w_gpu, umber_autopsy_stats *w_cpu,
                                  double *d_gpu, double *d_gpu_mad, double *d_cpu, double *d_cpu_mad,
                                  double pass_delta[UMBER_AUTOPSY_PASS_COUNT]) {
    if (gpu_ok) {
        for (uint32_t r = 0; r < rounds; r++) {
            sc->buf[r] = var[r].gpu_ns;
        }
        *w_gpu = compute_stats(sc->buf, rounds, sc);
        for (uint32_t r = 0; r < rounds; r++) {
            sc->buf[r] = full[r].gpu_ns - var[r].gpu_ns;
        }
        umber_autopsy_stats dg = compute_stats(sc->buf, rounds, sc);
        *d_gpu = dg.p50_ns;
        *d_gpu_mad = dg.mad_ns;
        for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
            for (uint32_t r = 0; r < rounds; r++) {
                sc->buf[r] = full[r].pass_gpu_ns[p] - var[r].pass_gpu_ns[p];
            }
            pass_delta[p] = median_of(sc->buf, rounds, sc);
        }
    }
    for (uint32_t r = 0; r < rounds; r++) {
        sc->buf[r] = var[r].cpu_ns;
    }
    *w_cpu = compute_stats(sc->buf, rounds, sc);
    for (uint32_t r = 0; r < rounds; r++) {
        sc->buf[r] = full[r].cpu_ns - var[r].cpu_ns;
    }
    umber_autopsy_stats dc = compute_stats(sc->buf, rounds, sc);
    *d_cpu = dc.p50_ns;
    *d_cpu_mad = dc.mad_ns;
}

static int cmp_prim_result_gpu(const void *a, const void *b) {
    const umber_autopsy_primitive *pa = a;
    const umber_autopsy_primitive *pb = b;
    if (pa->delta_gpu_ns != pb->delta_gpu_ns) {
        return pa->delta_gpu_ns > pb->delta_gpu_ns ? -1 : 1;
    }
    if (pa->pixels != pb->pixels) {
        return pa->pixels > pb->pixels ? -1 : 1;
    }
    return pa->kind < pb->kind ? -1 : pa->kind > pb->kind ? 1 : 0;
}

static int cmp_prim_result_cpu(const void *a, const void *b) {
    const umber_autopsy_primitive *pa = a;
    const umber_autopsy_primitive *pb = b;
    if (pa->delta_cpu_ns != pb->delta_cpu_ns) {
        return pa->delta_cpu_ns > pb->delta_cpu_ns ? -1 : 1;
    }
    if (pa->pixels != pb->pixels) {
        return pa->pixels > pb->pixels ? -1 : 1;
    }
    return pa->kind < pb->kind ? -1 : pa->kind > pb->kind ? 1 : 0;
}

static int cmp_elem_result_gpu(const void *a, const void *b) {
    const umber_autopsy_element *ea = a;
    const umber_autopsy_element *eb = b;
    if (ea->delta_gpu_ns != eb->delta_gpu_ns) {
        return ea->delta_gpu_ns > eb->delta_gpu_ns ? -1 : 1;
    }
    if (ea->pixels != eb->pixels) {
        return ea->pixels > eb->pixels ? -1 : 1;
    }
    return ea->element < eb->element ? -1 : ea->element > eb->element ? 1 : 0;
}

static int cmp_elem_result_cpu(const void *a, const void *b) {
    const umber_autopsy_element *ea = a;
    const umber_autopsy_element *eb = b;
    if (ea->delta_cpu_ns != eb->delta_cpu_ns) {
        return ea->delta_cpu_ns > eb->delta_cpu_ns ? -1 : 1;
    }
    if (ea->pixels != eb->pixels) {
        return ea->pixels > eb->pixels ? -1 : 1;
    }
    return ea->element < eb->element ? -1 : ea->element > eb->element ? 1 : 0;
}

static void lookup_name(const umber_capture *cap, uint32_t element, char out[96]) {
    out[0] = '\0';
    for (uint32_t i = 0; i < cap->name_count; i++) {
        if (cap->names[i].element == element && cap->names[i].name != NULL) {
            copy_utf8_trunc(out, 96, cap->names[i].name);
            return;
        }
    }
}

static bool setup_capture_on_core(umber *g, umber_target *target, const umber_capture *cap, umber_glass glass,
                                  char *why, size_t why_size) {
    int tw = 0, th = 0;
    umber_target_size(target, &tw, &th);
    if ((tw != cap->width || th != cap->height) && !umber_target_resize(target, cap->width, cap->height)) {
        set_why(why, why_size, "target resize to %dx%d failed", cap->width, cap->height);
        return false;
    }
    if (!umber_faces(g, cap->faces, (int)cap->face_count)) {
        set_why(why, why_size, "loading faces: %s", umber_error(g));
        return false;
    }
    for (uint32_t i = 0; i < cap->image_count; i++) {
        const umber_capture_image *im = &cap->images[i];
        if (!umber_image(g, im->ref, im->width, im->height, im->rgba)) {
            set_why(why, why_size, "uploading image %u: %s", im->ref, umber_error(g));
            return false;
        }
    }
    umber_glass_mode(g, glass);
    umber_recording(g, AUTOPSY_BASE_RECORD);
    return true;
}

static bool build_ablation_variants(const umber_autopsy_options *opts, const filtered_seq *full_seq,
                                    const elem_probe *elems, uint32_t elem_total, uint32_t rounds, variant **vars_out,
                                    uint32_t *var_count_out, uint32_t *prim_count_out, uint32_t *elem_count_out) {
    uint32_t complete_elems = 0;
    while (complete_elems < elem_total && elems[complete_elems].measured) {
        complete_elems++;
    }
    uint32_t eligible = opts->all_elements ? elem_total : complete_elems;
    uint32_t max_elems = opts->no_elements ? 0 : opts->all_elements ? eligible : opts->top_elements;
    if (max_elems > eligible) {
        max_elems = eligible;
    }
    uint32_t cap = 2 + (opts->no_primitives ? 0 : UMBER_STAT_KINDS) + max_elems;
    variant *vars = calloc(cap, sizeof *vars);
    if (vars == NULL) {
        return false;
    }
    uint32_t vc = 0, pc = 0, ec = 0;
    vars[vc++] = (variant){.type = VAR_FULL};
    vars[vc++] = (variant){.type = VAR_FLOOR};
    if (!opts->no_primitives) {
        for (int ki = 0; ki < UMBER_STAT_KINDS; ki++) {
            uint16_t k = ABLATED_KINDS[ki];
            umber_autopsy_filter flt = {.without_kinds = 1u << k};
            filtered_seq seq = {0};
            if (!build_seq_from(full_seq, &flt, &seq)) {
                variants_free(vars, vc);
                return false;
            }
            if (seq.direct_removed > 0) {
                vars[vc++] = (variant){.type = VAR_PRIM, .prim_kind = k, .seq = seq};
                pc++;
            } else {
                seq_free(&seq);
            }
        }
    }
    for (uint32_t e = 0; e < max_elems; e++) {
        uint32_t eid = elems[e].element;
        umber_autopsy_filter flt = {.without_elements = &eid, .without_element_count = 1};
        filtered_seq seq = {0};
        if (!build_seq_from(full_seq, &flt, &seq)) {
            variants_free(vars, vc);
            return false;
        }
        if (seq.direct_removed > 0) {
            vars[vc++] = (variant){.type = VAR_ELEM, .elem = elems[e], .seq = seq};
            ec++;
        } else {
            seq_free(&seq);
        }
    }
    for (uint32_t i = 0; i < vc; i++) {
        vars[i].samples = calloc(rounds, sizeof *vars[i].samples);
        if (vars[i].samples == NULL) {
            variants_free(vars, vc);
            return false;
        }
    }
    *vars_out = vars;
    *var_count_out = vc;
    *prim_count_out = pc;
    *elem_count_out = ec;
    return true;
}

static bool run_one_round(umber *g, umber_target *target, const filtered_seq *full_seq, variant *vars,
                          uint32_t var_count, uint32_t round_idx, uint64_t *rng, umber_record *rec, slot_clock *clk,
                          uint32_t *order, char *why, size_t why_size) {
    for (uint32_t i = 0; i < var_count; i++) {
        order[i] = i;
    }
    for (uint32_t i = var_count; i > 1; i--) {
        uint32_t j = (uint32_t)(next_rand(rng) % i);
        uint32_t t = order[i - 1];
        order[i - 1] = order[j];
        order[j] = t;
    }
    for (uint32_t step = 0; step < var_count; step++) {
        variant *v = &vars[order[step]];
        const filtered_seq *seq = (v->type == VAR_FULL || v->type == VAR_FLOOR) ? full_seq : &v->seq;
        seq_counters *cnt = round_idx == 0 ? &v->counters : NULL;
        slot_clock *sc = (v->type == VAR_FULL || v->type == VAR_FLOOR) ? clk : NULL;
        bool want_vp_area = round_idx == 0 && (v->type == VAR_FULL || v->type == VAR_FLOOR);
        if (want_vp_area) {
            umber_recording(g, AUTOPSY_BASE_RECORD | UMBER_RECORD_VIEWPORT_AREA);
        }
        bool ok =
            measure_seq(g, target, seq, v->type == VAR_FLOOR, rec, sc, &v->samples[round_idx], cnt, why, why_size);
        if (want_vp_area) {
            umber_recording(g, AUTOPSY_BASE_RECORD);
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

static void compute_audit(const variant *vars, uint32_t var_count, uint32_t rounds, stats_scratch *sc,
                          umber_autopsy_report *out) {
    bool gpu_ok = out->gpu_available;
    for (uint32_t r = 0; r < rounds; r++) {
        sc->buf[r] = gpu_ok ? (vars[0].samples[r].gpu_ns - vars[1].samples[r].gpu_ns) : 0.0;
        sc->aux[r] = vars[0].samples[r].cpu_ns - vars[1].samples[r].cpu_ns;
    }
    out->audit.scene_gpu_ns = gpu_ok ? median_of(sc->buf, rounds, sc) : 0.0;
    out->audit.scene_cpu_ns = median_of(sc->aux, rounds, sc);
    for (uint32_t i = 0; i < out->primitive_count; i++) {
        out->audit.prim_sum_gpu_ns += gpu_ok ? out->primitives[i].delta_gpu_ns : 0.0;
        out->audit.prim_sum_cpu_ns += out->primitives[i].delta_cpu_ns;
    }
    for (uint32_t i = 0; i < out->element_count; i++) {
        out->audit.elem_sum_gpu_ns += gpu_ok ? out->elements[i].delta_gpu_ns : 0.0;
        out->audit.elem_sum_cpu_ns += out->elements[i].delta_cpu_ns;
    }
    if (gpu_ok && out->audit.scene_gpu_ns > 0.0) {
        out->audit.prim_accounted_gpu = out->audit.prim_sum_gpu_ns / out->audit.scene_gpu_ns;
        out->audit.elem_accounted_gpu = out->audit.elem_sum_gpu_ns / out->audit.scene_gpu_ns;
    }
    if (out->audit.scene_cpu_ns > 0.0) {
        out->audit.prim_accounted_cpu = out->audit.prim_sum_cpu_ns / out->audit.scene_cpu_ns;
        out->audit.elem_accounted_cpu = out->audit.elem_sum_cpu_ns / out->audit.scene_cpu_ns;
    }
    uint32_t ng = 0, nc = 0;
    for (uint32_t v = 0; v < var_count; v++) {
        for (uint32_t r = 0; r < rounds; r++) {
            sc->buf[r] = vars[v].samples[r].gpu_ns;
            sc->aux[r] = vars[v].samples[r].cpu_ns;
        }
        if (gpu_ok) {
            umber_autopsy_stats sg = compute_stats(sc->buf, rounds, sc);
            if (sg.p50_ns > 0.0) {
                sc->rmad_g[ng] = sg.mad_ns / sg.p50_ns;
                sc->riqr_g[ng++] = sg.iqr_ns / sg.p50_ns;
            }
        }
        umber_autopsy_stats scpu = compute_stats(sc->aux, rounds, sc);
        if (scpu.p50_ns > 0.0) {
            sc->rmad_c[nc] = scpu.mad_ns / scpu.p50_ns;
            sc->riqr_c[nc++] = scpu.iqr_ns / scpu.p50_ns;
        }
    }
    out->audit.median_rel_mad_gpu = ng > 0 ? median_of(sc->rmad_g, ng, sc) : 0.0;
    out->audit.median_rel_iqr_gpu = ng > 0 ? median_of(sc->riqr_g, ng, sc) : 0.0;
    out->audit.median_rel_mad_cpu = nc > 0 ? median_of(sc->rmad_c, nc, sc) : 0.0;
    out->audit.median_rel_iqr_cpu = nc > 0 ? median_of(sc->riqr_c, nc, sc) : 0.0;
    out->audit.noisy = gpu_ok ? (out->full.gpu.p50_ns <= 0.0 || out->audit.median_rel_mad_gpu > 0.15)
                              : (out->full.cpu.p50_ns <= 0.0 || out->audit.median_rel_mad_cpu > 0.15);
}

static void compute_clock_and_cycles(const variant *vars, uint32_t rounds, bool all_gpu, bool clock_invalidated,
                                     stats_scratch *sc, umber_autopsy_report *out) {
    if (rounds == 0 || clock_invalidated) {
        return;
    }
    bool all_full_clk = true;
    bool all_floor_clk = true;
    for (uint32_t r = 0; r < rounds; r++) {
        if (!vars[0].samples[r].clock_valid || vars[0].samples[r].gpu_clock_mhz <= 0.0) {
            all_full_clk = false;
        } else {
            sc->buf[r] = vars[0].samples[r].gpu_clock_mhz;
        }
        if (!vars[1].samples[r].clock_valid || vars[1].samples[r].gpu_clock_mhz <= 0.0) {
            all_floor_clk = false;
        }
    }
    if (!all_full_clk) {
        return;
    }
    umber_autopsy_stats cs = compute_stats(sc->buf, rounds, sc);
    out->clock_available = true;
    out->gpu_clock_p50_mhz = cs.p50_ns;
    out->gpu_clock_min_mhz = cs.min_ns;
    out->gpu_clock_max_mhz = cs.max_ns;
    double drift_min = cs.min_ns;
    double drift_max = cs.max_ns;
    if (all_floor_clk) {
        for (uint32_t r = 0; r < rounds; r++) {
            double c = vars[1].samples[r].gpu_clock_mhz;
            if (c < drift_min) {
                drift_min = c;
            }
            if (c > drift_max) {
                drift_max = c;
            }
        }
    }
    out->dvfs_drift = cs.p50_ns > 0.0 && ((drift_max - drift_min) / cs.p50_ns) > 0.10;
    if (!all_gpu) {
        return;
    }
    for (uint32_t r = 0; r < rounds; r++) {
        sc->buf[r] = vars[0].samples[r].gpu_cycles;
    }
    out->paired_cycles = true;
    out->full_gpu_cycles = median_of(sc->buf, rounds, sc);
    if (!all_floor_clk) {
        return;
    }
    for (uint32_t r = 0; r < rounds; r++) {
        sc->buf[r] = vars[0].samples[r].gpu_cycles - vars[1].samples[r].gpu_cycles;
    }
    out->scene_cycles_available = true;
    out->scene_gpu_cycles = median_of(sc->buf, rounds, sc);
}

static bool populate_report(const umber_capture *cap, const variant *vars, uint32_t var_count, uint32_t prim_count,
                            uint32_t elem_count, bool clock_invalidated, umber_autopsy_report *out, char *why,
                            size_t why_size) {
    stats_scratch sc = {0};
    if (!stats_scratch_init(&sc, out->rounds, var_count)) {
        set_why(why, why_size, "out of memory allocating statistics scratch buffers");
        umber_autopsy_free(out);
        return false;
    }
    out->primitives = prim_count > 0 ? calloc(prim_count, sizeof *out->primitives) : NULL;
    out->elements = elem_count > 0 ? calloc(elem_count, sizeof *out->elements) : NULL;
    if ((prim_count > 0 && out->primitives == NULL) || (elem_count > 0 && out->elements == NULL)) {
        stats_scratch_free(&sc);
        set_why(why, why_size, "out of memory allocating autopsy report arrays");
        umber_autopsy_free(out);
        return false;
    }
    bool all_gpu = true;
    uint32_t full_gpu_rounds = 0;
    for (uint32_t v = 0; v < var_count; v++) {
        for (uint32_t r = 0; r < out->rounds; r++) {
            if (!vars[v].samples[r].gpu_valid) {
                all_gpu = false;
            } else if (v == 0) {
                full_gpu_rounds++;
            }
        }
    }
    out->gpu_available = all_gpu;
    out->gpu_samples = all_gpu ? out->rounds : full_gpu_rounds;
    fill_baseline(&out->full, vars[0].samples, out->rounds, &vars[0].counters, cap->frame_count, cap->width,
                  cap->height, all_gpu, &sc);
    fill_baseline(&out->floor, vars[1].samples, out->rounds, &vars[1].counters, cap->frame_count, cap->width,
                  cap->height, all_gpu, &sc);
    uint32_t pi = 0, ei = 0;
    uint32_t fc = cap->frame_count;
    for (uint32_t i = 2; i < var_count; i++) {
        const variant *v = &vars[i];
        uint32_t var_draws = u128_mean_u32(v->counters.draws, fc);
        uint32_t var_breaks = u128_mean_u32(v->counters.pass_breaks, fc);
        int32_t d_draws = clamp_i32((int64_t)out->full.draws - (int64_t)var_draws);
        int32_t d_breaks = clamp_i32((int64_t)out->full.pass_breaks - (int64_t)var_breaks);
        if (v->type == VAR_PRIM) {
            umber_autopsy_primitive *p = &out->primitives[pi++];
            umber_stat_kind sk = stat_kind_of_cmd(v->prim_kind);
            p->kind = v->prim_kind;
            p->commands_removed = u128_mean_u32((u128_sum){.lo = v->seq.removed}, fc);
            p->instances = out->full.kind_instances[sk];
            p->pixels = out->full.kind_pixels[sk];
            bool prim_vp_ok = out->full.viewport_pixels_available &&
                              samples_match_extent(v->samples, out->rounds, cap->width, cap->height);
            p->viewport_pixels_available = prim_vp_ok;
            p->viewport_pixels = prim_vp_ok ? out->full.viewport_kind_pixels[sk] : 0;
            p->draws_delta = d_draws;
            p->pass_breaks_delta = d_breaks;
            paired_ablation_stats(vars[0].samples, v->samples, out->rounds, all_gpu, &sc, &p->without_gpu,
                                  &p->without_cpu, &p->delta_gpu_ns, &p->delta_gpu_mad_ns, &p->delta_cpu_ns,
                                  &p->delta_cpu_mad_ns, p->pass_delta_gpu_ns);
        } else if (v->type == VAR_ELEM) {
            umber_autopsy_element *e = &out->elements[ei++];
            e->element = v->elem.element;
            lookup_name(cap, e->element, e->name);
            e->commands = v->elem.commands;
            e->instances = v->elem.instances;
            e->glyphs = v->elem.glyphs;
            e->pixels = v->elem.pixels;
            e->owned_gpu_ns = all_gpu ? v->elem.owned_gpu_ns : 0;
            e->draws_delta = d_draws;
            e->pass_breaks_delta = d_breaks;
            paired_ablation_stats(vars[0].samples, v->samples, out->rounds, all_gpu, &sc, &e->without_gpu,
                                  &e->without_cpu, &e->delta_gpu_ns, &e->delta_gpu_mad_ns, &e->delta_cpu_ns,
                                  &e->delta_cpu_mad_ns, e->pass_delta_gpu_ns);
        }
    }
    out->primitive_count = pi;
    out->element_count = ei;
    if (pi > 1) {
        qsort(out->primitives, pi, sizeof *out->primitives, all_gpu ? cmp_prim_result_gpu : cmp_prim_result_cpu);
    }
    if (ei > 1) {
        qsort(out->elements, ei, sizeof *out->elements, all_gpu ? cmp_elem_result_gpu : cmp_elem_result_cpu);
    }
    compute_audit(vars, var_count, out->rounds, &sc, out);
    compute_clock_and_cycles(vars, out->rounds, all_gpu, clock_invalidated, &sc, out);
    stats_scratch_free(&sc);
    return true;
}

typedef struct slot_state {
    umber *core;
    umber_target *target;
    umber_autopsy_options opts;
    filtered_seq full_seq;
    elem_probe *elems;
    uint32_t elem_total;
    bool elements_truncated;
    bool has_tagged_elements;
    variant *vars;
    uint32_t var_count;
    uint32_t prim_count;
    uint32_t elem_count;
    uint32_t *order;
    uint64_t rng;
    slot_clock clock;
    umber_record *rec;
    uint32_t prev_optimizer;
    bool saved_optimizer;
    bool pixels_verified;
} slot_state;

static bool capture_frame_rgba(umber *g, umber_target *target, const umber_frame *fr, int width, int height,
                               umber_record *rec, uint8_t *out_rgba, size_t bytes, char *why, size_t why_size) {
    umber_target_capture(target);
    if (!umber_draw(g, target, fr, rec) || !umber_finish(g, rec)) {
        set_why(why, why_size, "pixel verify draw/finish failed: %s", umber_error(g));
        return false;
    }
    if ((rec->flags & UMBER_RECORD_SKIPPED) != 0) {
        set_why(why, why_size, "pixel verify draw was skipped by the backend");
        return false;
    }
    int cw = 0, ch = 0;
    if (!umber_target_captured(target, &cw, &ch) || cw != width || ch != height) {
        set_why(why, why_size, "pixel verify readback unavailable or extent mismatch (%dx%d vs %dx%d)", cw, ch, width,
                height);
        return false;
    }
    if (!umber_target_read(target, out_rgba, bytes)) {
        set_why(why, why_size, "pixel verify readback failed");
        return false;
    }
    return true;
}

static bool verify_seq_optimizer_pixels(umber *g, umber_target *target, const filtered_seq *seq, int width, int height,
                                        umber_glass glass, uint32_t disable_mask, umber_record *rec, char *why,
                                        size_t why_size) {
    if (width <= 0 || height <= 0 || (uint64_t)width > SIZE_MAX / 4u / (uint64_t)height) {
        set_why(why, why_size, "invalid capture extent for pixel verification");
        return false;
    }
    size_t bytes = (size_t)width * (size_t)height * 4u;
    uint8_t *ref = malloc(bytes);
    uint8_t *cand = malloc(bytes);
    if (ref == NULL || cand == NULL) {
        free(ref);
        free(cand);
        set_why(why, why_size, "out of memory allocating pixel verification buffers");
        return false;
    }
    uint32_t prev_opt = umber_optimizer_disabled(g);
    umber_glass_mode(g, glass);
    bool ok = true;
    for (uint32_t f = 0; ok && f < seq->count; f++) {
        const umber_frame *fr = &seq->frames[f].frame;
        umber_optimizer(g, 0u);
        ok = capture_frame_rgba(g, target, fr, width, height, rec, ref, bytes, why, why_size);
        if (ok) {
            umber_optimizer(g, disable_mask);
            ok = capture_frame_rgba(g, target, fr, width, height, rec, cand, bytes, why, why_size);
        }
        if (ok && memcmp(ref, cand, bytes) != 0) {
            size_t diff_i = 0;
            while (diff_i < bytes && ref[diff_i] == cand[diff_i]) {
                diff_i++;
            }
            size_t px = diff_i / 4u;
            int x = (int)(px % (size_t)width);
            int y = (int)(px / (size_t)width);
            const uint8_t *a = ref + px * 4u;
            const uint8_t *b = cand + px * 4u;
            set_why(why, why_size,
                    "optimizer pixel mismatch on frame %u at (%d,%d): full=(%u,%u,%u,%u) ablated=(%u,%u,%u,%u)", f, x,
                    y, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
            ok = false;
        }
    }
    umber_optimizer(g, prev_opt);
    free(ref);
    free(cand);
    return ok;
}

static void slot_state_free(slot_state *st) {
    variants_free(st->vars, st->var_count);
    free(st->elems);
    free(st->order);
    slot_clock_free(&st->clock);
    if (st->core != NULL && st->rec != NULL) {
        umber_forget_record(st->core, st->rec);
    }
    free(st->rec);
    seq_free(&st->full_seq);
    memset(st, 0, sizeof *st);
}

static bool slot_prepare(slot_state *st, const umber_autopsy_slot *in, const umber_capture *cap, bool first_on_core,
                         char *why, size_t why_size) {
    st->core = in->core;
    st->target = in->target;
    st->opts = in->options;
    if (st->opts.rounds == 0) {
        st->opts.rounds = DEFAULT_ROUNDS;
    }
    if (st->opts.warmup == 0 && !st->opts.warmup_disabled) {
        st->opts.warmup = DEFAULT_WARMUP;
    }
    if (st->opts.top_elements == 0 && !st->opts.all_elements) {
        st->opts.top_elements = DEFAULT_TOP_ELEMENTS;
    }
    if (st->opts.seed == 0) {
        st->opts.seed = DEFAULT_SEED;
    }
    if ((st->opts.material_ablation & UMBER_ABLATE_FORCE_FALLBACK) != 0) {
        st->opts.glass = UMBER_GLASS_FALLBACK;
    }
    st->rng = st->opts.seed;
    if (first_on_core && !setup_capture_on_core(st->core, st->target, cap, st->opts.glass, why, why_size)) {
        return false;
    }
    if (!build_seq(cap->frames, cap->frame_count, &st->opts.filter, &st->full_seq)) {
        set_why(why, why_size, "out of memory building filtered frame sequence");
        return false;
    }
    if (!apply_material_ablation(&st->full_seq, st->opts.material_ablation)) {
        set_why(why, why_size, "out of memory applying material ablation");
        return false;
    }
    st->has_tagged_elements = seq_has_tagged_elements(&st->full_seq);
    st->rec = calloc(1, sizeof *st->rec);
    if (st->rec == NULL) {
        set_why(why, why_size, "out of memory allocating frame record");
        return false;
    }
    umber_glass_mode(st->core, st->opts.glass);
    umber_optimizer(st->core, st->opts.optimizer_disable);
    for (uint32_t f = 0; f < st->full_seq.count; f++) {
        if (!umber_prepare(st->core, &st->full_seq.frames[f].frame)) {
            set_why(why, why_size, "prepare frame %u: %s", f, umber_error(st->core));
            return false;
        }
    }
    if (st->opts.verify_optimizer_pixels) {
        if (!verify_seq_optimizer_pixels(st->core, st->target, &st->full_seq, cap->width, cap->height, st->opts.glass,
                                         st->opts.optimizer_disable, st->rec, why, why_size)) {
            return false;
        }
        st->pixels_verified = true;
    }
    return true;
}

static bool slots_run_phases(slot_state *st, uint32_t count, char *why, size_t why_size) {
    uint32_t max_warm = 0, max_rounds = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (st[i].opts.warmup > max_warm) {
            max_warm = st[i].opts.warmup;
        }
        if (st[i].opts.rounds > max_rounds) {
            max_rounds = st[i].opts.rounds;
        }
    }
    round_sample discard;
    for (uint32_t w = 0; w < max_warm; w++) {
        for (uint32_t i = 0; i < count; i++) {
            if (w >= st[i].opts.warmup) {
                continue;
            }
            umber_glass_mode(st[i].core, st[i].opts.glass);
            umber_optimizer(st[i].core, st[i].opts.optimizer_disable);
            if (!measure_seq(st[i].core, st[i].target, &st[i].full_seq, false, st[i].rec, NULL, &discard, NULL, why,
                             why_size)) {
                return false;
            }
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        umber_glass_mode(st[i].core, st[i].opts.glass);
        umber_optimizer(st[i].core, st[i].opts.optimizer_disable);
        if (!st[i].opts.no_elements &&
            !probe_elements(st[i].core, st[i].target, &st[i].full_seq, st[i].rec, &st[i].elems, &st[i].elem_total,
                            &st[i].elements_truncated, why, why_size)) {
            return false;
        }
        if (!build_ablation_variants(&st[i].opts, &st[i].full_seq, st[i].elems, st[i].elem_total, st[i].opts.rounds,
                                     &st[i].vars, &st[i].var_count, &st[i].prim_count, &st[i].elem_count)) {
            set_why(why, why_size, "out of memory building ablation variants");
            return false;
        }
        st[i].order = malloc(st[i].var_count * sizeof *st[i].order);
        if (st[i].order == NULL) {
            set_why(why, why_size, "out of memory allocating round order");
            return false;
        }
        bool clock_oom = false;
        slot_clock_resolve(&st[i].clock, st[i].core, st[i].opts.gpu_clock_path, &clock_oom);
        if (clock_oom) {
            set_why(why, why_size, "out of memory storing GPU clock path");
            return false;
        }
    }
    uint32_t *slot_order = malloc(count * sizeof *slot_order);
    if (slot_order == NULL) {
        set_why(why, why_size, "out of memory allocating slot order");
        return false;
    }
    uint64_t slot_rng = st[0].opts.seed ^ UINT64_C(0x9e3779b97f4a7c15);
    for (uint32_t r = 0; r < max_rounds; r++) {
        for (uint32_t i = 0; i < count; i++) {
            slot_order[i] = i;
        }
        for (uint32_t i = count; i > 1; i--) {
            uint32_t j = (uint32_t)(next_rand(&slot_rng) % i);
            uint32_t tmp = slot_order[i - 1];
            slot_order[i - 1] = slot_order[j];
            slot_order[j] = tmp;
        }
        for (uint32_t step = 0; step < count; step++) {
            slot_state *s = &st[slot_order[step]];
            if (r >= s->opts.rounds) {
                continue;
            }
            umber_glass_mode(s->core, s->opts.glass);
            umber_optimizer(s->core, s->opts.optimizer_disable);
            if (!run_one_round(s->core, s->target, &s->full_seq, s->vars, s->var_count, r, &s->rng, s->rec, &s->clock,
                               s->order, why, why_size)) {
                free(slot_order);
                return false;
            }
        }
    }
    free(slot_order);
    return true;
}

static bool validate_interleaved_slots(const umber_autopsy_slot *slots, uint32_t slot_count, char *why,
                                       size_t why_size) {
    for (uint32_t i = 0; i < slot_count; i++) {
        if (slots[i].core == NULL || slots[i].target == NULL) {
            set_why(why, why_size, "valid core, target, capture and output are required");
            return false;
        }
        if ((slots[i].options.material_ablation & ~VALID_MATERIAL_ABLATION) != 0) {
            set_why(why, why_size, "slot %u has invalid material_ablation flags 0x%x", i,
                    slots[i].options.material_ablation);
            return false;
        }
        if ((slots[i].options.optimizer_disable & ~VALID_OPTIMIZER_DISABLE) != 0) {
            set_why(why, why_size, "slot %u has invalid optimizer_disable flags 0x%x", i,
                    slots[i].options.optimizer_disable);
            return false;
        }
    }
    return true;
}

int umber_autopsy_run_interleaved(const umber_autopsy_slot *slots, uint32_t slot_count, const umber_capture *cap,
                                  umber_autopsy_report *out_reports, char *why, size_t why_size) {
    if (out_reports != NULL && slot_count > 0) {
        memset(out_reports, 0, (size_t)slot_count * sizeof *out_reports);
    }
    if (slots == NULL || slot_count == 0 || out_reports == NULL) {
        set_why(why, why_size, "at least one valid slot and output report are required");
        return 0;
    }
    if (!validate_interleaved_slots(slots, slot_count, why, why_size) ||
        !validate_capture(cap, false, NULL, why, why_size)) {
        return 0;
    }
    slot_state *st = calloc(slot_count, sizeof *st);
    if (st == NULL) {
        set_why(why, why_size, "out of memory allocating slot states");
        return 0;
    }
    bool ok = true;
    for (uint32_t i = 0; ok && i < slot_count; i++) {
        bool first = true;
        bool first_core = true;
        for (uint32_t j = 0; j < i; j++) {
            if (slots[j].core == slots[i].core) {
                first_core = false;
                if (slots[j].target == slots[i].target) {
                    first = false;
                }
            }
        }
        if (first_core) {
            st[i].prev_optimizer = umber_optimizer_disabled(slots[i].core);
            st[i].saved_optimizer = true;
        }
        ok = slot_prepare(&st[i], &slots[i], cap, first, why, why_size);
    }
    if (ok) {
        ok = slots_run_phases(st, slot_count, why, why_size);
    }
    for (uint32_t i = 0; ok && i < slot_count; i++) {
        umber_autopsy_report *out = &out_reports[i];
        bool trunc = st[i].elements_truncated;
        for (uint32_t r = 0; r < st[i].opts.rounds; r++) {
            if (st[i].vars[0].samples[r].elements_overflow) {
                trunc = true;
            }
        }
        out->width = cap->width;
        out->height = cap->height;
        out->frame_count = cap->frame_count;
        out->rounds = st[i].opts.rounds;
        out->warmup = st[i].opts.warmup;
        out->seed = st[i].opts.seed;
        out->glass = st[i].opts.glass;
        out->optimizer_disable = st[i].opts.optimizer_disable;
        out->optimizer_pixels_verified = st[i].pixels_verified;
        out->elements_truncated = trunc;
        out->has_tagged_elements = st[i].has_tagged_elements;
        copy_utf8_trunc(out->profile, sizeof out->profile,
                        st[i].opts.profile_name != NULL ? st[i].opts.profile_name : "default");
        copy_utf8_trunc(out->backend, sizeof out->backend,
                        st[i].opts.backend_desc != NULL ? st[i].opts.backend_desc : "");
        ok = populate_report(cap, st[i].vars, st[i].var_count, st[i].prim_count, st[i].elem_count,
                             st[i].clock.invalidated, out, why, why_size);
    }
    for (uint32_t i = slot_count; i > 0; i--) {
        if (st[i - 1].saved_optimizer && st[i - 1].core != NULL) {
            umber_optimizer(st[i - 1].core, st[i - 1].prev_optimizer);
        }
        slot_state_free(&st[i - 1]);
    }
    free(st);
    if (!ok) {
        for (uint32_t i = 0; i < slot_count; i++) {
            umber_autopsy_free(&out_reports[i]);
        }
    }
    return ok ? 1 : 0;
}

int umber_autopsy_verify_optimizer_pixels(umber *g, umber_target *target, const umber_capture *cap,
                                          const umber_autopsy_options *options, char *why, size_t why_size) {
    if (g == NULL || target == NULL) {
        set_why(why, why_size, "valid core, target and capture are required");
        return 0;
    }
    umber_autopsy_options opts = options != NULL ? *options : (umber_autopsy_options){0};
    if ((opts.material_ablation & ~VALID_MATERIAL_ABLATION) != 0) {
        set_why(why, why_size, "invalid material_ablation flags 0x%x", opts.material_ablation);
        return 0;
    }
    if ((opts.optimizer_disable & ~VALID_OPTIMIZER_DISABLE) != 0) {
        set_why(why, why_size, "invalid optimizer_disable flags 0x%x", opts.optimizer_disable);
        return 0;
    }
    if ((opts.material_ablation & UMBER_ABLATE_FORCE_FALLBACK) != 0) {
        opts.glass = UMBER_GLASS_FALLBACK;
    }
    if (!validate_capture(cap, false, NULL, why, why_size) ||
        !setup_capture_on_core(g, target, cap, opts.glass, why, why_size)) {
        return 0;
    }
    filtered_seq seq = {0};
    if (!build_seq(cap->frames, cap->frame_count, &opts.filter, &seq) ||
        !apply_material_ablation(&seq, opts.material_ablation)) {
        seq_free(&seq);
        set_why(why, why_size, "out of memory building frame sequence for pixel verification");
        return 0;
    }
    umber_record *rec = calloc(1, sizeof *rec);
    if (rec == NULL) {
        seq_free(&seq);
        set_why(why, why_size, "out of memory allocating frame record");
        return 0;
    }
    uint32_t prev_opt = umber_optimizer_disabled(g);
    bool ok = true;
    umber_optimizer(g, 0u);
    for (uint32_t f = 0; ok && f < seq.count; f++) {
        if (!umber_prepare(g, &seq.frames[f].frame)) {
            set_why(why, why_size, "prepare frame %u: %s", f, umber_error(g));
            ok = false;
        }
    }
    if (ok) {
        ok = verify_seq_optimizer_pixels(g, target, &seq, cap->width, cap->height, opts.glass, opts.optimizer_disable,
                                         rec, why, why_size);
    }
    umber_optimizer(g, prev_opt);
    umber_forget_record(g, rec);
    free(rec);
    seq_free(&seq);
    return ok ? 1 : 0;
}

int umber_autopsy_run(umber *g, umber_target *target, const umber_capture *cap, const umber_autopsy_options *options,
                      umber_autopsy_report *out, char *why, size_t why_size) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
    if (g == NULL || target == NULL || out == NULL) {
        set_why(why, why_size, "valid core, target, capture and output are required");
        return 0;
    }
    umber_autopsy_slot slot = {
        .core = g,
        .target = target,
        .options = options != NULL ? *options : (umber_autopsy_options){0},
    };
    return umber_autopsy_run_interleaved(&slot, 1, cap, out, why, why_size);
}

void umber_autopsy_free(umber_autopsy_report *report) {
    if (report == NULL) {
        return;
    }
    free(report->primitives);
    free(report->elements);
    memset(report, 0, sizeof *report);
}

static size_t j_putc(char *out, size_t cap, size_t n, char ch) {
    if (n < cap) {
        out[n] = ch;
    }
    return n + 1;
}

#if defined(__GNUC__) || defined(__clang__)
static size_t j_printf(char *out, size_t cap, size_t n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
#endif

static size_t j_printf(char *out, size_t cap, size_t n, const char *fmt, ...) {
    char *dst = n < cap ? out + n : NULL;
    size_t left = n < cap ? cap - n : 0;
    va_list args;
    va_start(args, fmt);
    int wrote = vsnprintf(dst, left, fmt, args);
    va_end(args);
    return wrote > 0 ? n + (size_t)wrote : n;
}

/* Locale-independent fixed-point decimal formatter (always uses '.' decimal point). */
static size_t j_fixed(char *out, size_t cap, size_t n, double v, int decimals) {
    if (!isfinite(v)) {
        v = 0.0;
    }
    bool neg = v < 0.0;
    if (neg) {
        v = -v;
    }
    uint64_t scale = decimals == 6 ? UINT64_C(1000000) : UINT64_C(1000);
    if (v <= (double)(UINT64_MAX / scale / 2u)) {
        uint64_t scaled = (uint64_t)(v * (double)scale + 0.5);
        if (scaled == 0) {
            neg = false;
        }
        uint64_t whole = scaled / scale;
        uint64_t frac = scaled % scale;
        if (decimals == 6) {
            return j_printf(out, cap, n, "%s%llu.%06llu", neg ? "-" : "", (unsigned long long)whole,
                            (unsigned long long)frac);
        }
        return j_printf(out, cap, n, "%s%llu.%03llu", neg ? "-" : "", (unsigned long long)whole,
                        (unsigned long long)frac);
    }
    char tmp[64];
    int len = snprintf(tmp, sizeof tmp, "%.6g", neg ? -v : v);
    for (int i = 0; i < len && i < (int)sizeof tmp; i++) {
        n = j_putc(out, cap, n, tmp[i] == ',' ? '.' : tmp[i]);
    }
    return n;
}

static size_t j_str(char *out, size_t cap, size_t n, const char *s) {
    n = j_putc(out, cap, n, '"');
    const uint8_t *p = (const uint8_t *)(s != NULL ? s : "");
    size_t len = strlen((const char *)p);
    size_t i = 0;
    while (i < len) {
        uint8_t c = p[i];
        if (c == '"' || c == '\\') {
            n = j_putc(out, cap, n, '\\');
            n = j_putc(out, cap, n, (char)c);
            i++;
        } else if (c == '\b') {
            n = j_printf(out, cap, n, "\\b");
            i++;
        } else if (c == '\f') {
            n = j_printf(out, cap, n, "\\f");
            i++;
        } else if (c == '\n') {
            n = j_printf(out, cap, n, "\\n");
            i++;
        } else if (c == '\r') {
            n = j_printf(out, cap, n, "\\r");
            i++;
        } else if (c == '\t') {
            n = j_printf(out, cap, n, "\\t");
            i++;
        } else if (c < 0x20u) {
            n = j_printf(out, cap, n, "\\u%04x", (unsigned)c);
            i++;
        } else if (c < 0x80u) {
            n = j_putc(out, cap, n, (char)c);
            i++;
        } else {
            size_t sl = utf8_seq_len(p + i, len - i);
            if (sl > 0) {
                for (size_t k = 0; k < sl; k++) {
                    n = j_putc(out, cap, n, (char)p[i + k]);
                }
                i += sl;
            } else {
                n = j_putc(out, cap, n, '\xef');
                n = j_putc(out, cap, n, '\xbf');
                n = j_putc(out, cap, n, '\xbd');
                i++;
            }
        }
    }
    return j_putc(out, cap, n, '"');
}

static size_t j_stats(char *out, size_t cap, size_t n, const umber_autopsy_stats *s) {
    n = j_printf(out, cap, n, "{\"p50_ns\":");
    n = j_fixed(out, cap, n, s->p50_ns, 3);
    n = j_printf(out, cap, n, ",\"p95_ns\":");
    n = j_fixed(out, cap, n, s->p95_ns, 3);
    n = j_printf(out, cap, n, ",\"p99_ns\":");
    n = j_fixed(out, cap, n, s->p99_ns, 3);
    n = j_printf(out, cap, n, ",\"min_ns\":");
    n = j_fixed(out, cap, n, s->min_ns, 3);
    n = j_printf(out, cap, n, ",\"max_ns\":");
    n = j_fixed(out, cap, n, s->max_ns, 3);
    n = j_printf(out, cap, n, ",\"iqr_ns\":");
    n = j_fixed(out, cap, n, s->iqr_ns, 3);
    n = j_printf(out, cap, n, ",\"mad_ns\":");
    n = j_fixed(out, cap, n, s->mad_ns, 3);
    return j_putc(out, cap, n, '}');
}

static size_t j_baseline(char *out, size_t cap, size_t n, const umber_autopsy_baseline *b, double vp_px) {
    n = j_printf(out, cap, n, "{\"gpu\":");
    n = j_stats(out, cap, n, &b->gpu);
    n = j_printf(out, cap, n, ",\"cpu\":");
    n = j_stats(out, cap, n, &b->cpu);
    n = j_printf(out, cap, n, ",\"cpu_spans\":{");
    for (int s = 0; s < UMBER_SPANS; s++) {
        n = j_printf(out, cap, n, "%s\"%s\":", s ? "," : "", SPAN_NAMES[s]);
        n = j_stats(out, cap, n, &b->cpu_spans[s]);
    }
    n = j_printf(out, cap, n, "},\"passes\":{");
    for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
        n = j_printf(out, cap, n, "%s\"%s\":", p ? "," : "", PASS_NAMES[p]);
        n = j_stats(out, cap, n, &b->passes[p]);
    }
    n = j_printf(out, cap, n,
                 "},\"counts\":{\"commands\":%u,\"instances\":%u,\"draws\":%u,\"pipeline_binds\":%u,"
                 "\"descriptor_binds\":%u,\"pass_breaks\":%u,\"lenses\":%u,\"lens_fallbacks\":%u,"
                 "\"glyphs_drawn\":%u,\"bytes_uploaded\":%llu,\"instance_bytes\":%llu,\"glyph_bytes\":%llu,"
                 "\"image_bytes\":%llu,\"material_bytes\":%llu,\"total_pixels\":%llu,\"viewport_pixels_available\":%s,"
                 "\"viewport_total_pixels\":",
                 b->commands, b->instances, b->draws, b->pipeline_binds, b->descriptor_binds, b->pass_breaks, b->lenses,
                 b->lens_fallbacks, b->glyphs_drawn, (unsigned long long)b->bytes_uploaded,
                 (unsigned long long)b->instance_bytes, (unsigned long long)b->glyph_bytes,
                 (unsigned long long)b->image_bytes, (unsigned long long)b->material_bytes,
                 (unsigned long long)b->total_pixels, b->viewport_pixels_available ? "true" : "false");
    n = b->viewport_pixels_available ? j_printf(out, cap, n, "%llu", (unsigned long long)b->viewport_total_pixels)
                                     : j_printf(out, cap, n, "null");
    n = j_printf(out, cap, n, ",\"memory_allocated\":%llu,\"overdraw_x\":", (unsigned long long)b->memory_allocated);
    if (b->viewport_pixels_available && vp_px > 0.0) {
        n = j_fixed(out, cap, n, (double)b->viewport_total_pixels / vp_px, 3);
    } else {
        n = j_printf(out, cap, n, "null");
    }
    n = j_printf(out, cap, n, "},\"kinds\":{");
    for (int k = 0; k < UMBER_STAT_KINDS; k++) {
        if (b->viewport_pixels_available) {
            n = j_printf(out, cap, n, "%s\"%s\":{\"instances\":%u,\"pixels\":%llu,\"viewport_pixels\":%llu}",
                         k ? "," : "", STAT_KIND_NAMES[k], b->kind_instances[k], (unsigned long long)b->kind_pixels[k],
                         (unsigned long long)b->viewport_kind_pixels[k]);
        } else {
            n = j_printf(out, cap, n, "%s\"%s\":{\"instances\":%u,\"pixels\":%llu}", k ? "," : "", STAT_KIND_NAMES[k],
                         b->kind_instances[k], (unsigned long long)b->kind_pixels[k]);
        }
    }
    return j_printf(out, cap, n, "}}");
}

static size_t j_pass_deltas(char *out, size_t cap, size_t n, const double pd[UMBER_AUTOPSY_PASS_COUNT]) {
    n = j_putc(out, cap, n, '{');
    for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
        n = j_printf(out, cap, n, "%s\"%s\":", p ? "," : "", PASS_NAMES[p]);
        n = j_fixed(out, cap, n, pd[p], 3);
    }
    return j_putc(out, cap, n, '}');
}

static size_t j_primitives(char *out, size_t cap, size_t n, const umber_autopsy_report *r) {
    double vp_px = (r->width > 0 && r->height > 0) ? (double)r->width * (double)r->height : 0.0;
    n = j_printf(out, cap, n, ",\"primitives\":[");
    for (uint32_t i = 0; i < r->primitive_count; i++) {
        const umber_autopsy_primitive *p = &r->primitives[i];
        n = j_printf(out, cap, n,
                     "%s{\"kind\":\"%s\",\"commands_removed\":%u,\"instances\":%u,\"pixels\":%llu,"
                     "\"viewport_pixels_available\":%s,\"viewport_pixels\":",
                     i ? "," : "", umber_autopsy_kind_name(p->kind), p->commands_removed, p->instances,
                     (unsigned long long)p->pixels, p->viewport_pixels_available ? "true" : "false");
        n = p->viewport_pixels_available ? j_printf(out, cap, n, "%llu", (unsigned long long)p->viewport_pixels)
                                         : j_printf(out, cap, n, "null");
        n = j_printf(out, cap, n, ",\"overdraw_x\":");
        if (p->viewport_pixels_available && vp_px > 0.0) {
            n = j_fixed(out, cap, n, (double)p->viewport_pixels / vp_px, 3);
        } else {
            n = j_printf(out, cap, n, "null");
        }
        n = j_printf(out, cap, n, ",\"kpx_per_inst\":");
        if (p->viewport_pixels_available && p->instances > 0) {
            n = j_fixed(out, cap, n, ((double)p->viewport_pixels / 1000.0) / (double)p->instances, 3);
        } else {
            n = j_printf(out, cap, n, "null");
        }
        n = j_printf(out, cap, n, ",\"us_per_mpx\":");
        if (r->gpu_available && p->viewport_pixels_available && p->viewport_pixels > 0) {
            n = j_fixed(out, cap, n, (p->delta_gpu_ns / 1000.0) / ((double)p->viewport_pixels / 1e6), 3);
        } else {
            n = j_printf(out, cap, n, "null");
        }
        n = j_printf(out, cap, n, ",\"draws_delta\":%d,\"pass_breaks_delta\":%d,\"delta_gpu_ns\":", p->draws_delta,
                     p->pass_breaks_delta);
        n = j_fixed(out, cap, n, p->delta_gpu_ns, 3);
        n = j_printf(out, cap, n, ",\"delta_gpu_mad_ns\":");
        n = j_fixed(out, cap, n, p->delta_gpu_mad_ns, 3);
        n = j_printf(out, cap, n, ",\"delta_cpu_ns\":");
        n = j_fixed(out, cap, n, p->delta_cpu_ns, 3);
        n = j_printf(out, cap, n, ",\"delta_cpu_mad_ns\":");
        n = j_fixed(out, cap, n, p->delta_cpu_mad_ns, 3);
        n = j_printf(out, cap, n, ",\"without_gpu\":");
        n = j_stats(out, cap, n, &p->without_gpu);
        n = j_printf(out, cap, n, ",\"without_cpu\":");
        n = j_stats(out, cap, n, &p->without_cpu);
        n = j_printf(out, cap, n, ",\"pass_delta_gpu_ns\":");
        n = j_pass_deltas(out, cap, n, p->pass_delta_gpu_ns);
        n = j_putc(out, cap, n, '}');
    }
    return j_putc(out, cap, n, ']');
}

static size_t j_elements(char *out, size_t cap, size_t n, const umber_autopsy_report *r) {
    n = j_printf(out, cap, n, ",\"elements\":[");
    for (uint32_t i = 0; i < r->element_count; i++) {
        const umber_autopsy_element *e = &r->elements[i];
        n = j_printf(out, cap, n, "%s{\"element\":%u,\"name\":", i ? "," : "", e->element);
        n = j_str(out, cap, n, e->name);
        n = j_printf(out, cap, n,
                     ",\"commands\":%u,\"instances\":%u,\"glyphs\":%u,\"pixels\":%llu,\"owned_gpu_ns\":%llu,"
                     "\"draws_delta\":%d,\"pass_breaks_delta\":%d,\"delta_gpu_ns\":",
                     e->commands, e->instances, e->glyphs, (unsigned long long)e->pixels,
                     (unsigned long long)e->owned_gpu_ns, e->draws_delta, e->pass_breaks_delta);
        n = j_fixed(out, cap, n, e->delta_gpu_ns, 3);
        n = j_printf(out, cap, n, ",\"delta_gpu_mad_ns\":");
        n = j_fixed(out, cap, n, e->delta_gpu_mad_ns, 3);
        n = j_printf(out, cap, n, ",\"delta_cpu_ns\":");
        n = j_fixed(out, cap, n, e->delta_cpu_ns, 3);
        n = j_printf(out, cap, n, ",\"delta_cpu_mad_ns\":");
        n = j_fixed(out, cap, n, e->delta_cpu_mad_ns, 3);
        n = j_printf(out, cap, n, ",\"without_gpu\":");
        n = j_stats(out, cap, n, &e->without_gpu);
        n = j_printf(out, cap, n, ",\"without_cpu\":");
        n = j_stats(out, cap, n, &e->without_cpu);
        n = j_printf(out, cap, n, ",\"pass_delta_gpu_ns\":");
        n = j_pass_deltas(out, cap, n, e->pass_delta_gpu_ns);
        n = j_putc(out, cap, n, '}');
    }
    return j_putc(out, cap, n, ']');
}

static size_t j_audit(char *out, size_t cap, size_t n, const umber_autopsy_audit *a) {
    n = j_printf(out, cap, n, ",\"audit\":{\"scene_gpu_ns\":");
    n = j_fixed(out, cap, n, a->scene_gpu_ns, 3);
    n = j_printf(out, cap, n, ",\"scene_cpu_ns\":");
    n = j_fixed(out, cap, n, a->scene_cpu_ns, 3);
    n = j_printf(out, cap, n, ",\"prim_sum_gpu_ns\":");
    n = j_fixed(out, cap, n, a->prim_sum_gpu_ns, 3);
    n = j_printf(out, cap, n, ",\"prim_sum_cpu_ns\":");
    n = j_fixed(out, cap, n, a->prim_sum_cpu_ns, 3);
    n = j_printf(out, cap, n, ",\"prim_accounted_gpu\":");
    n = j_fixed(out, cap, n, a->prim_accounted_gpu, 6);
    n = j_printf(out, cap, n, ",\"prim_accounted_cpu\":");
    n = j_fixed(out, cap, n, a->prim_accounted_cpu, 6);
    n = j_printf(out, cap, n, ",\"elem_sum_gpu_ns\":");
    n = j_fixed(out, cap, n, a->elem_sum_gpu_ns, 3);
    n = j_printf(out, cap, n, ",\"elem_sum_cpu_ns\":");
    n = j_fixed(out, cap, n, a->elem_sum_cpu_ns, 3);
    n = j_printf(out, cap, n, ",\"elem_accounted_gpu\":");
    n = j_fixed(out, cap, n, a->elem_accounted_gpu, 6);
    n = j_printf(out, cap, n, ",\"elem_accounted_cpu\":");
    n = j_fixed(out, cap, n, a->elem_accounted_cpu, 6);
    n = j_printf(out, cap, n, ",\"median_rel_mad_gpu\":");
    n = j_fixed(out, cap, n, a->median_rel_mad_gpu, 6);
    n = j_printf(out, cap, n, ",\"median_rel_iqr_gpu\":");
    n = j_fixed(out, cap, n, a->median_rel_iqr_gpu, 6);
    n = j_printf(out, cap, n, ",\"median_rel_mad_cpu\":");
    n = j_fixed(out, cap, n, a->median_rel_mad_cpu, 6);
    n = j_printf(out, cap, n, ",\"median_rel_iqr_cpu\":");
    n = j_fixed(out, cap, n, a->median_rel_iqr_cpu, 6);
    return j_printf(out, cap, n, ",\"noisy\":%s}", a->noisy ? "true" : "false");
}

size_t umber_autopsy_json(const umber_autopsy_report *r, char *out, size_t cap) {
    double vp_px = (r->width > 0 && r->height > 0) ? (double)r->width * (double)r->height : 0.0;
    size_t n = j_printf(out, cap, 0,
                        "{\"format\":\"umber-autopsy/2\",\"width\":%d,\"height\":%d,\"frame_count\":%u,"
                        "\"rounds\":%u,\"warmup\":%u,\"seed\":%llu,\"glass\":\"%s\",\"gpu_available\":%s,"
                        "\"gpu_samples\":%u,\"elements_truncated\":%s,\"has_tagged_elements\":%s,\"profile\":",
                        r->width, r->height, r->frame_count, r->rounds, r->warmup, (unsigned long long)r->seed,
                        umber_autopsy_glass_name(r->glass), r->gpu_available ? "true" : "false", r->gpu_samples,
                        r->elements_truncated ? "true" : "false", r->has_tagged_elements ? "true" : "false");
    n = j_str(out, cap, n, r->profile);
    n = j_printf(out, cap, n, ",\"backend\":");
    n = j_str(out, cap, n, r->backend);
    n = j_printf(out, cap, n, ",\"clock\":{\"available\":%s,\"p50_mhz\":", r->clock_available ? "true" : "false");
    n = j_fixed(out, cap, n, r->gpu_clock_p50_mhz, 2);
    n = j_printf(out, cap, n, ",\"min_mhz\":");
    n = j_fixed(out, cap, n, r->gpu_clock_min_mhz, 2);
    n = j_printf(out, cap, n, ",\"max_mhz\":");
    n = j_fixed(out, cap, n, r->gpu_clock_max_mhz, 2);
    n = j_printf(out, cap, n,
                 ",\"dvfs_drift\":%s,\"cycles_method\":%s,\"full_gpu_cycles\":", r->dvfs_drift ? "true" : "false",
                 (r->clock_available && r->gpu_available) ? (r->paired_cycles ? "\"paired\"" : "\"legacy\"") : "null");
    n = (r->clock_available && r->gpu_available) ? j_fixed(out, cap, n, r->full_gpu_cycles, 3)
                                                 : j_printf(out, cap, n, "null");
    n = j_printf(out, cap, n,
                 ",\"scene_cycles_available\":%s,\"scene_gpu_cycles\":", r->scene_cycles_available ? "true" : "false");
    n = r->scene_cycles_available ? j_fixed(out, cap, n, r->scene_gpu_cycles, 3) : j_printf(out, cap, n, "null");
    n = j_printf(out, cap, n, "},\"full\":");
    n = j_baseline(out, cap, n, &r->full, vp_px);
    n = j_printf(out, cap, n, ",\"floor\":");
    n = j_baseline(out, cap, n, &r->floor, vp_px);
    n = j_primitives(out, cap, n, r);
    n = j_elements(out, cap, n, r);
    n = j_audit(out, cap, n, &r->audit);
    n = j_printf(out, cap, n, ",\"optimizer_disable\":%u,\"optimizer_pixels_verified\":%s", r->optimizer_disable,
                 r->optimizer_pixels_verified ? "true" : "false");
    n = j_putc(out, cap, n, '}');
    if (cap > 0) {
        out[n < cap ? n : cap - 1] = '\0';
    }
    return n;
}

typedef struct jp {
    const char *s;
    size_t len;
    size_t pos;
    bool err;
} jp;

static void jp_ws(jp *p) {
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
        p->pos++;
    }
}

static bool jp_eat(jp *p, char ch) {
    jp_ws(p);
    if (p->pos < p->len && p->s[p->pos] == ch) {
        p->pos++;
        return true;
    }
    return false;
}

static bool jp_expect(jp *p, char ch) {
    if (jp_eat(p, ch)) {
        return true;
    }
    p->err = true;
    return false;
}

static bool jp_claim(jp *p, uint32_t *seen, uint32_t bit) {
    if ((*seen & bit) != 0) {
        p->err = true;
        return false;
    }
    *seen |= bit;
    return true;
}

static bool jp_hex4(jp *p, uint32_t *out) {
    if (p->len - p->pos < 4) {
        return false;
    }
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t)(c - 'A' + 10);
        } else {
            return false;
        }
        v = (v << 4) | d;
    }
    *out = v;
    return true;
}

static size_t encode_utf8(uint32_t cp, char dst[4]) {
    if (cp <= 0x7fu) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7ffu) {
        dst[0] = (char)(0xc0u | (cp >> 6));
        dst[1] = (char)(0x80u | (cp & 0x3fu));
        return 2;
    }
    if (cp <= 0xffffu) {
        dst[0] = (char)(0xe0u | (cp >> 12));
        dst[1] = (char)(0x80u | ((cp >> 6) & 0x3fu));
        dst[2] = (char)(0x80u | (cp & 0x3fu));
        return 3;
    }
    dst[0] = (char)(0xf0u | (cp >> 18));
    dst[1] = (char)(0x80u | ((cp >> 12) & 0x3fu));
    dst[2] = (char)(0x80u | ((cp >> 6) & 0x3fu));
    dst[3] = (char)(0x80u | (cp & 0x3fu));
    return 4;
}

static bool jp_decode_escape(jp *p, char seq[4], size_t *seq_len) {
    if (p->pos >= p->len) {
        return false;
    }
    char e = p->s[p->pos++];
    switch (e) {
    case '"':
    case '\\':
    case '/':
        seq[0] = e;
        *seq_len = 1;
        return true;
    case 'b':
        seq[0] = '\b';
        *seq_len = 1;
        return true;
    case 'f':
        seq[0] = '\f';
        *seq_len = 1;
        return true;
    case 'n':
        seq[0] = '\n';
        *seq_len = 1;
        return true;
    case 'r':
        seq[0] = '\r';
        *seq_len = 1;
        return true;
    case 't':
        seq[0] = '\t';
        *seq_len = 1;
        return true;
    case 'u': {
        uint32_t u1 = 0;
        if (!jp_hex4(p, &u1) || (u1 >= 0xdc00u && u1 <= 0xdfffu)) {
            return false;
        }
        uint32_t cp = u1;
        if (u1 >= 0xd800u && u1 <= 0xdbffu) {
            uint32_t u2 = 0;
            if (p->len - p->pos < 2 || p->s[p->pos] != '\\' || p->s[p->pos + 1] != 'u') {
                return false;
            }
            p->pos += 2;
            if (!jp_hex4(p, &u2) || u2 < 0xdc00u || u2 > 0xdfffu) {
                return false;
            }
            cp = 0x10000u + (((u1 - 0xd800u) << 10) | (u2 - 0xdc00u));
        }
        if (cp == 0) {
            return false;
        }
        *seq_len = encode_utf8(cp, seq);
        return true;
    }
    default:
        return false;
    }
}

static bool jp_read_utf8(jp *p, unsigned char c0, char seq[4], size_t *seq_len) {
    if (c0 < 0x80u) {
        seq[0] = (char)c0;
        *seq_len = 1;
        return true;
    }
    if (c0 >= 0xc2u && c0 <= 0xdfu) {
        if (p->pos >= p->len) {
            return false;
        }
        unsigned char c1 = (unsigned char)p->s[p->pos++];
        if ((c1 & 0xc0u) != 0x80u) {
            return false;
        }
        seq[0] = (char)c0;
        seq[1] = (char)c1;
        *seq_len = 2;
        return true;
    }
    if (c0 >= 0xe0u && c0 <= 0xefu) {
        if (p->len - p->pos < 2) {
            return false;
        }
        unsigned char c1 = (unsigned char)p->s[p->pos++];
        unsigned char c2 = (unsigned char)p->s[p->pos++];
        if ((c1 & 0xc0u) != 0x80u || (c2 & 0xc0u) != 0x80u || (c0 == 0xe0u && c1 < 0xa0u) ||
            (c0 == 0xedu && c1 >= 0xa0u)) {
            return false;
        }
        seq[0] = (char)c0;
        seq[1] = (char)c1;
        seq[2] = (char)c2;
        *seq_len = 3;
        return true;
    }
    if (c0 >= 0xf0u && c0 <= 0xf4u) {
        if (p->len - p->pos < 3) {
            return false;
        }
        unsigned char c1 = (unsigned char)p->s[p->pos++];
        unsigned char c2 = (unsigned char)p->s[p->pos++];
        unsigned char c3 = (unsigned char)p->s[p->pos++];
        if ((c1 & 0xc0u) != 0x80u || (c2 & 0xc0u) != 0x80u || (c3 & 0xc0u) != 0x80u || (c0 == 0xf0u && c1 < 0x90u) ||
            (c0 == 0xf4u && c1 > 0x8fu)) {
            return false;
        }
        seq[0] = (char)c0;
        seq[1] = (char)c1;
        seq[2] = (char)c2;
        seq[3] = (char)c3;
        *seq_len = 4;
        return true;
    }
    return false;
}

static bool jp_str(jp *p, char *out, size_t cap) {
    if (!jp_eat(p, '"')) {
        p->err = true;
        return false;
    }
    size_t written = 0;
    bool overflowed = false;
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') {
            if (cap > 0) {
                out[written] = '\0';
            }
            return true;
        }
        if (c < 0x20u) {
            break;
        }
        char seq[4];
        size_t seq_len = 0;
        bool ok = c == '\\' ? jp_decode_escape(p, seq, &seq_len) : jp_read_utf8(p, c, seq, &seq_len);
        if (!ok) {
            break;
        }
        if (cap > 0 && !overflowed) {
            if (written + seq_len < cap) {
                memcpy(out + written, seq, seq_len);
                written += seq_len;
            } else {
                overflowed = true;
            }
        }
    }
    p->err = true;
    return false;
}

static bool jp_num(jp *p, double *out) {
    jp_ws(p);
    if (p->pos >= p->len) {
        p->err = true;
        return false;
    }
    bool neg = false;
    if (p->s[p->pos] == '-') {
        neg = true;
        p->pos++;
    }
    if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') {
        p->err = true;
        return false;
    }
    uint64_t sig = 0;
    int sig_digits = 0, exp10 = 0;
    if (p->s[p->pos] == '0') {
        p->pos++;
    } else {
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
            unsigned d = (unsigned)(p->s[p->pos++] - '0');
            if (sig_digits < 19) {
                sig = sig * 10u + d;
                sig_digits++;
            } else {
                exp10++;
            }
        }
    }
    if (p->pos < p->len && p->s[p->pos] == '.') {
        p->pos++;
        if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') {
            p->err = true;
            return false;
        }
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
            unsigned d = (unsigned)(p->s[p->pos++] - '0');
            if (sig == 0 && d == 0) {
                exp10--;
            } else if (sig_digits < 19) {
                sig = sig * 10u + d;
                sig_digits++;
                exp10--;
            }
        }
    }
    if (p->pos < p->len && (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
        p->pos++;
        bool eneg = false;
        if (p->pos < p->len && (p->s[p->pos] == '+' || p->s[p->pos] == '-')) {
            eneg = p->s[p->pos++] == '-';
        }
        if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') {
            p->err = true;
            return false;
        }
        int e = 0;
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
            if (e < 10000) {
                e = e * 10 + (p->s[p->pos] - '0');
            }
            p->pos++;
        }
        exp10 += eneg ? -e : e;
    }
    double v = (double)sig;
    if (v != 0.0 && exp10 != 0) {
        if (exp10 > 308) {
            p->err = true;
            return false;
        }
        v = exp10 < -324 ? 0.0 : v * pow(10.0, (double)exp10);
    }
    if (!isfinite(v)) {
        p->err = true;
        return false;
    }
    *out = neg ? -v : v;
    return true;
}

static bool jp_u64_digits(jp *p, uint64_t *out) {
    if (p->pos >= p->len || p->s[p->pos] < '0' || p->s[p->pos] > '9') {
        p->err = true;
        return false;
    }
    uint64_t v = 0;
    if (p->s[p->pos] == '0') {
        p->pos++;
        if (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
            p->err = true;
            return false;
        }
    } else {
        while (p->pos < p->len && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
            uint64_t d = (uint64_t)(p->s[p->pos++] - '0');
            if (v > (UINT64_MAX - d) / 10u) {
                p->err = true;
                return false;
            }
            v = v * 10u + d;
        }
    }
    if (p->pos < p->len && (p->s[p->pos] == '.' || p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
        p->err = true;
        return false;
    }
    *out = v;
    return true;
}

static bool jp_u64(jp *p, uint64_t *out) {
    jp_ws(p);
    return jp_u64_digits(p, out);
}

static bool jp_u32_range(jp *p, uint32_t *out, uint32_t lo, uint32_t hi) {
    uint64_t u = 0;
    if (!jp_u64(p, &u) || u < lo || u > hi) {
        p->err = true;
        return false;
    }
    *out = (uint32_t)u;
    return true;
}

static bool jp_i32(jp *p, int32_t *out) {
    jp_ws(p);
    bool neg = false;
    if (p->pos < p->len && p->s[p->pos] == '-') {
        neg = true;
        p->pos++;
    }
    uint64_t u = 0;
    if (!jp_u64_digits(p, &u)) {
        return false;
    }
    if (neg) {
        if (u > (uint64_t)INT32_MAX + 1u) {
            p->err = true;
            return false;
        }
        *out = u == (uint64_t)INT32_MAX + 1u ? INT32_MIN : -(int32_t)u;
        return true;
    }
    if (u > (uint64_t)INT32_MAX) {
        p->err = true;
        return false;
    }
    *out = (int32_t)u;
    return true;
}

static bool jp_bool(jp *p, bool *out) {
    jp_ws(p);
    if (p->len - p->pos >= 4 && memcmp(p->s + p->pos, "true", 4) == 0) {
        p->pos += 4;
        *out = true;
        return true;
    }
    if (p->len - p->pos >= 5 && memcmp(p->s + p->pos, "false", 5) == 0) {
        p->pos += 5;
        *out = false;
        return true;
    }
    p->err = true;
    return false;
}

typedef struct jp_keys {
    char **slots;
    uint32_t count;
    uint32_t cap;
} jp_keys;

static void jp_keys_free(jp_keys *ks) {
    for (uint32_t i = 0; i < ks->cap; i++) {
        free(ks->slots[i]);
    }
    free(ks->slots);
    memset(ks, 0, sizeof *ks);
}

static bool jp_keys_grow(jp_keys *ks) {
    uint32_t nc = ks->cap ? ks->cap * 2u : 32u;
    if (nc > MAX_JSON_ELEMS * 2u) {
        return false;
    }
    char **ns = calloc(nc, sizeof *ns);
    if (ns == NULL) {
        return false;
    }
    uint32_t mask = nc - 1u;
    for (uint32_t i = 0; i < ks->cap; i++) {
        if (ks->slots[i] == NULL) {
            continue;
        }
        uint32_t idx = (uint32_t)fnv1a64((const uint8_t *)ks->slots[i], strlen(ks->slots[i])) & mask;
        while (ns[idx] != NULL) {
            idx = (idx + 1u) & mask;
        }
        ns[idx] = ks->slots[i];
    }
    free(ks->slots);
    ks->slots = ns;
    ks->cap = nc;
    return true;
}

static char *jp_str_alloc(jp *p) {
    if (!jp_eat(p, '"')) {
        p->err = true;
        return NULL;
    }
    size_t len = 0, cap = 64;
    char *buf = malloc(cap);
    if (buf == NULL) {
        p->err = true;
        return NULL;
    }
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') {
            buf[len] = '\0';
            return buf;
        }
        if (c < 0x20u) {
            break;
        }
        char seq[4];
        size_t seq_len = 0;
        bool ok = c == '\\' ? jp_decode_escape(p, seq, &seq_len) : jp_read_utf8(p, c, seq, &seq_len);
        if (!ok) {
            break;
        }
        if (len + seq_len + 1 > cap) {
            size_t nc = cap * 2;
            if (nc > MAX_NAME_LEN * 16 || nc < len + seq_len + 1) {
                break;
            }
            char *grown = realloc(buf, nc);
            if (grown == NULL) {
                break;
            }
            buf = grown;
            cap = nc;
        }
        memcpy(buf + len, seq, seq_len);
        len += seq_len;
    }
    free(buf);
    p->err = true;
    return NULL;
}

static const char *jp_next_key(jp *p, jp_keys *ks) {
    char *k = jp_str_alloc(p);
    if (k == NULL) {
        return NULL;
    }
    if (!jp_expect(p, ':')) {
        free(k);
        return NULL;
    }
    if (ks->count >= MAX_JSON_ELEMS || ((ks->count + 1u) * 2u > ks->cap && !jp_keys_grow(ks))) {
        free(k);
        p->err = true;
        return NULL;
    }
    uint32_t mask = ks->cap - 1u;
    uint32_t idx = (uint32_t)fnv1a64((const uint8_t *)k, strlen(k)) & mask;
    while (ks->slots[idx] != NULL) {
        if (strcmp(ks->slots[idx], k) == 0) {
            free(k);
            p->err = true;
            return NULL;
        }
        idx = (idx + 1u) & mask;
    }
    ks->slots[idx] = k;
    ks->count++;
    return k;
}

static bool jp_skip_val(jp *p, int depth) {
    if (depth > 32) {
        p->err = true;
        return false;
    }
    jp_ws(p);
    if (p->pos >= p->len) {
        p->err = true;
        return false;
    }
    char c = p->s[p->pos];
    if (c == '"') {
        return jp_str(p, NULL, 0);
    }
    if (c == '{') {
        p->pos++;
        if (jp_eat(p, '}')) {
            return true;
        }
        jp_keys ks = {0};
        bool ok = true;
        do {
            if (jp_next_key(p, &ks) == NULL || !jp_skip_val(p, depth + 1)) {
                ok = false;
                break;
            }
        } while (jp_eat(p, ','));
        jp_keys_free(&ks);
        return ok && jp_expect(p, '}');
    }
    if (c == '[') {
        p->pos++;
        if (jp_eat(p, ']')) {
            return true;
        }
        do {
            if (!jp_skip_val(p, depth + 1)) {
                return false;
            }
        } while (jp_eat(p, ','));
        return jp_expect(p, ']');
    }
    if (c == 't' || c == 'f') {
        bool b = false;
        return jp_bool(p, &b);
    }
    if (c == 'n' && p->len - p->pos >= 4 && memcmp(p->s + p->pos, "null", 4) == 0) {
        p->pos += 4;
        return true;
    }
    double d = 0;
    return jp_num(p, &d);
}

static bool jp_stats_obj(jp *p, umber_autopsy_stats *s) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen = 0;
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL) {
                ok = false;
                break;
            }
            if (strcmp(key, "p50_ns") == 0) {
                ok = jp_claim(p, &seen, 1u << 0) && jp_num(p, &s->p50_ns);
            } else if (strcmp(key, "p95_ns") == 0) {
                ok = jp_claim(p, &seen, 1u << 1) && jp_num(p, &s->p95_ns);
            } else if (strcmp(key, "p99_ns") == 0) {
                ok = jp_claim(p, &seen, 1u << 2) && jp_num(p, &s->p99_ns);
            } else if (strcmp(key, "min_ns") == 0) {
                ok = jp_claim(p, &seen, 1u << 3) && jp_num(p, &s->min_ns);
            } else if (strcmp(key, "max_ns") == 0) {
                ok = jp_claim(p, &seen, 1u << 4) && jp_num(p, &s->max_ns);
            } else if (strcmp(key, "iqr_ns") == 0) {
                ok = jp_claim(p, &seen, 1u << 5) && jp_num(p, &s->iqr_ns);
            } else if (strcmp(key, "mad_ns") == 0) {
                ok = jp_claim(p, &seen, 1u << 6) && jp_num(p, &s->mad_ns);
            } else {
                ok = jp_skip_val(p, 0);
            }
        } while (ok && jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    if (seen != ((1u << 7) - 1u)) {
        p->err = true;
        return false;
    }
    return true;
}

static bool jp_pass_deltas_obj(jp *p, double pd[UMBER_AUTOPSY_PASS_COUNT]) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen = 0;
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL) {
                ok = false;
                break;
            }
            int idx = pass_exact_index(key);
            if (idx >= 0) {
                ok = jp_claim(p, &seen, 1u << (unsigned)idx) && jp_num(p, &pd[idx]);
            } else {
                ok = jp_skip_val(p, 0);
            }
        } while (ok && jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    if (seen != ((1u << UMBER_AUTOPSY_PASS_COUNT) - 1u)) {
        p->err = true;
        return false;
    }
    return true;
}

static bool jp_eat_null(jp *p);

typedef struct jp_vp_meta {
    bool seen_avail;
    bool avail;
    bool seen_total_num;
    uint32_t kind_seen_mask;
    uint32_t kind_num_mask;
} jp_vp_meta;

static bool jp_u64_or_null(jp *p, uint64_t *out, bool *is_num) {
    if (jp_eat_null(p)) {
        *out = 0;
        *is_num = false;
        return true;
    }
    if (!jp_u64(p, out)) {
        return false;
    }
    *is_num = true;
    return true;
}

static bool jp_counts_field(jp *p, const char *key, uint32_t *seen, umber_autopsy_baseline *b, jp_vp_meta *vp) {
    if (strcmp(key, "commands") == 0) {
        return jp_claim(p, seen, 1u << 0) && jp_u32_range(p, &b->commands, 0, UINT32_MAX);
    }
    if (strcmp(key, "instances") == 0) {
        return jp_claim(p, seen, 1u << 1) && jp_u32_range(p, &b->instances, 0, UINT32_MAX);
    }
    if (strcmp(key, "draws") == 0) {
        return jp_claim(p, seen, 1u << 2) && jp_u32_range(p, &b->draws, 0, UINT32_MAX);
    }
    if (strcmp(key, "pipeline_binds") == 0) {
        return jp_claim(p, seen, 1u << 3) && jp_u32_range(p, &b->pipeline_binds, 0, UINT32_MAX);
    }
    if (strcmp(key, "descriptor_binds") == 0) {
        return jp_claim(p, seen, 1u << 4) && jp_u32_range(p, &b->descriptor_binds, 0, UINT32_MAX);
    }
    if (strcmp(key, "pass_breaks") == 0) {
        return jp_claim(p, seen, 1u << 5) && jp_u32_range(p, &b->pass_breaks, 0, UINT32_MAX);
    }
    if (strcmp(key, "lenses") == 0) {
        return jp_claim(p, seen, 1u << 6) && jp_u32_range(p, &b->lenses, 0, UINT32_MAX);
    }
    if (strcmp(key, "lens_fallbacks") == 0) {
        return jp_claim(p, seen, 1u << 7) && jp_u32_range(p, &b->lens_fallbacks, 0, UINT32_MAX);
    }
    if (strcmp(key, "glyphs_drawn") == 0) {
        return jp_claim(p, seen, 1u << 8) && jp_u32_range(p, &b->glyphs_drawn, 0, UINT32_MAX);
    }
    if (strcmp(key, "bytes_uploaded") == 0) {
        return jp_claim(p, seen, 1u << 9) && jp_u64(p, &b->bytes_uploaded);
    }
    if (strcmp(key, "instance_bytes") == 0) {
        return jp_claim(p, seen, 1u << 10) && jp_u64(p, &b->instance_bytes);
    }
    if (strcmp(key, "glyph_bytes") == 0) {
        return jp_claim(p, seen, 1u << 11) && jp_u64(p, &b->glyph_bytes);
    }
    if (strcmp(key, "image_bytes") == 0) {
        return jp_claim(p, seen, 1u << 12) && jp_u64(p, &b->image_bytes);
    }
    if (strcmp(key, "material_bytes") == 0) {
        return jp_claim(p, seen, 1u << 17) && jp_u64(p, &b->material_bytes);
    }
    if (strcmp(key, "total_pixels") == 0) {
        return jp_claim(p, seen, 1u << 13) && jp_u64(p, &b->total_pixels);
    }
    if (strcmp(key, "memory_allocated") == 0) {
        return jp_claim(p, seen, 1u << 14) && jp_u64(p, &b->memory_allocated);
    }
    if (strcmp(key, "viewport_pixels_available") == 0) {
        vp->seen_avail = true;
        return jp_claim(p, seen, 1u << 15) && jp_bool(p, &vp->avail);
    }
    if (strcmp(key, "viewport_total_pixels") == 0) {
        return jp_claim(p, seen, 1u << 16) && jp_u64_or_null(p, &b->viewport_total_pixels, &vp->seen_total_num);
    }
    return jp_skip_val(p, 0);
}

static bool jp_counts_obj(jp *p, umber_autopsy_baseline *b, jp_vp_meta *vp) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen = 0;
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL || !jp_counts_field(p, key, &seen, b, vp)) {
                ok = false;
                break;
            }
        } while (jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    if ((seen & ((1u << 15) - 1u)) != ((1u << 15) - 1u)) {
        p->err = true;
        return false;
    }
    return true;
}

static bool jp_kind_entry(jp *p, umber_autopsy_baseline *b, int idx, jp_vp_meta *vp) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen_f = 0;
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *fkey = jp_next_key(p, &ks);
            if (fkey == NULL) {
                ok = false;
                break;
            }
            if (strcmp(fkey, "instances") == 0) {
                ok = jp_claim(p, &seen_f, 1u << 0) && jp_u32_range(p, &b->kind_instances[idx], 0, UINT32_MAX);
            } else if (strcmp(fkey, "pixels") == 0) {
                ok = jp_claim(p, &seen_f, 1u << 1) && jp_u64(p, &b->kind_pixels[idx]);
            } else if (strcmp(fkey, "viewport_pixels") == 0) {
                bool is_num = false;
                ok = jp_claim(p, &seen_f, 1u << 2) && jp_u64_or_null(p, &b->viewport_kind_pixels[idx], &is_num);
                if (ok && is_num) {
                    vp->kind_num_mask |= 1u << (unsigned)idx;
                }
            } else {
                ok = jp_skip_val(p, 0);
            }
        } while (ok && jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    if ((seen_f & 3u) != 3u) {
        p->err = true;
        return false;
    }
    return true;
}

static bool jp_kinds_obj(jp *p, umber_autopsy_baseline *b, jp_vp_meta *vp) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen_k = 0;
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *kname = jp_next_key(p, &ks);
            if (kname == NULL) {
                ok = false;
                break;
            }
            int idx = -1;
            for (int k = 0; k < UMBER_STAT_KINDS; k++) {
                if (strcmp(kname, STAT_KIND_NAMES[k]) == 0) {
                    idx = k;
                }
            }
            if (idx >= 0) {
                ok = jp_claim(p, &seen_k, 1u << (unsigned)idx) && jp_kind_entry(p, b, idx, vp);
            } else {
                ok = jp_skip_val(p, 0);
            }
        } while (ok && jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    uint32_t req_kinds = ((1u << UMBER_STAT_KINDS) - 1u) & ~(1u << UMBER_STAT_MATERIAL);
    if ((seen_k & req_kinds) != req_kinds) {
        p->err = true;
        return false;
    }
    if ((seen_k & (1u << UMBER_STAT_MATERIAL)) == 0) {
        b->kind_instances[UMBER_STAT_MATERIAL] = 0;
        b->kind_pixels[UMBER_STAT_MATERIAL] = 0;
        b->viewport_kind_pixels[UMBER_STAT_MATERIAL] = 0;
    }
    vp->kind_seen_mask = seen_k;
    return true;
}

static bool jp_stats_map(jp *p, const char *const *names, int count, umber_autopsy_stats *arr) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen = 0;
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL) {
                ok = false;
                break;
            }
            int idx = -1;
            for (int i = 0; i < count; i++) {
                if (strcmp(key, names[i]) == 0) {
                    idx = i;
                }
            }
            if (idx >= 0) {
                ok = jp_claim(p, &seen, 1u << (unsigned)idx) && jp_stats_obj(p, &arr[idx]);
            } else {
                ok = jp_skip_val(p, 0);
            }
        } while (ok && jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    uint32_t expected = count >= 32 ? UINT32_MAX : ((1u << (unsigned)count) - 1u);
    if (seen != expected) {
        p->err = true;
        return false;
    }
    return true;
}

static bool jp_baseline_obj(jp *p, umber_autopsy_baseline *b) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen = 0;
    jp_vp_meta vp = {0};
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL) {
                ok = false;
                break;
            }
            if (strcmp(key, "gpu") == 0) {
                ok = jp_claim(p, &seen, 1u << 0) && jp_stats_obj(p, &b->gpu);
            } else if (strcmp(key, "cpu") == 0) {
                ok = jp_claim(p, &seen, 1u << 1) && jp_stats_obj(p, &b->cpu);
            } else if (strcmp(key, "cpu_spans") == 0) {
                ok = jp_claim(p, &seen, 1u << 2) && jp_stats_map(p, SPAN_NAMES, UMBER_SPANS, b->cpu_spans);
            } else if (strcmp(key, "passes") == 0) {
                ok = jp_claim(p, &seen, 1u << 3) && jp_stats_map(p, PASS_NAMES, UMBER_AUTOPSY_PASS_COUNT, b->passes);
            } else if (strcmp(key, "counts") == 0) {
                ok = jp_claim(p, &seen, 1u << 4) && jp_counts_obj(p, b, &vp);
            } else if (strcmp(key, "kinds") == 0) {
                ok = jp_claim(p, &seen, 1u << 5) && jp_kinds_obj(p, b, &vp);
            } else {
                ok = jp_skip_val(p, 0);
            }
        } while (ok && jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    bool all_vp = vp.seen_total_num && vp.kind_seen_mask != 0 && vp.kind_num_mask == vp.kind_seen_mask;
    bool no_vp = !vp.seen_total_num && vp.kind_num_mask == 0;
    bool vp_ok = vp.seen_avail ? (vp.avail ? all_vp : no_vp) : (all_vp || no_vp);
    if (seen != ((1u << 6) - 1u) || !vp_ok) {
        p->err = true;
        return false;
    }
    b->viewport_pixels_available = all_vp;
    if (!all_vp) {
        b->viewport_total_pixels = 0;
        memset(b->viewport_kind_pixels, 0, sizeof b->viewport_kind_pixels);
    }
    return true;
}

typedef struct jp_prim_vp {
    bool seen_avail;
    bool avail;
    bool seen_num;
} jp_prim_vp;

static bool jp_prim_field(jp *p, const char *key, uint32_t *seen, umber_autopsy_primitive *pr, jp_prim_vp *vp) {
    if (strcmp(key, "kind") == 0) {
        char ks[32];
        if (!jp_claim(p, seen, 1u << 0) || !jp_str(p, ks, sizeof ks) || !umber_autopsy_parse_kind(ks, &pr->kind)) {
            p->err = true;
            return false;
        }
        return true;
    }
    if (strcmp(key, "commands_removed") == 0) {
        return jp_claim(p, seen, 1u << 1) && jp_u32_range(p, &pr->commands_removed, 0, UINT32_MAX);
    }
    if (strcmp(key, "instances") == 0) {
        return jp_claim(p, seen, 1u << 2) && jp_u32_range(p, &pr->instances, 0, UINT32_MAX);
    }
    if (strcmp(key, "pixels") == 0) {
        return jp_claim(p, seen, 1u << 3) && jp_u64(p, &pr->pixels);
    }
    if (strcmp(key, "draws_delta") == 0) {
        return jp_claim(p, seen, 1u << 4) && jp_i32(p, &pr->draws_delta);
    }
    if (strcmp(key, "pass_breaks_delta") == 0) {
        return jp_claim(p, seen, 1u << 5) && jp_i32(p, &pr->pass_breaks_delta);
    }
    if (strcmp(key, "delta_gpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 6) && jp_num(p, &pr->delta_gpu_ns);
    }
    if (strcmp(key, "delta_gpu_mad_ns") == 0) {
        return jp_claim(p, seen, 1u << 7) && jp_num(p, &pr->delta_gpu_mad_ns);
    }
    if (strcmp(key, "delta_cpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 8) && jp_num(p, &pr->delta_cpu_ns);
    }
    if (strcmp(key, "delta_cpu_mad_ns") == 0) {
        return jp_claim(p, seen, 1u << 9) && jp_num(p, &pr->delta_cpu_mad_ns);
    }
    if (strcmp(key, "without_gpu") == 0) {
        return jp_claim(p, seen, 1u << 10) && jp_stats_obj(p, &pr->without_gpu);
    }
    if (strcmp(key, "without_cpu") == 0) {
        return jp_claim(p, seen, 1u << 11) && jp_stats_obj(p, &pr->without_cpu);
    }
    if (strcmp(key, "pass_delta_gpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 12) && jp_pass_deltas_obj(p, pr->pass_delta_gpu_ns);
    }
    if (strcmp(key, "viewport_pixels_available") == 0) {
        vp->seen_avail = true;
        return jp_claim(p, seen, 1u << 13) && jp_bool(p, &vp->avail);
    }
    if (strcmp(key, "viewport_pixels") == 0) {
        return jp_claim(p, seen, 1u << 14) && jp_u64_or_null(p, &pr->viewport_pixels, &vp->seen_num);
    }
    return jp_skip_val(p, 0);
}

static bool jp_prim_item(jp *p, umber_autopsy_primitive *pr) {
    memset(pr, 0, sizeof *pr);
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen = 0;
    jp_prim_vp vp = {0};
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL || !jp_prim_field(p, key, &seen, pr, &vp)) {
                ok = false;
                break;
            }
        } while (jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    bool vp_ok = !vp.seen_avail || (vp.avail == vp.seen_num);
    if ((seen & ((1u << 13) - 1u)) != ((1u << 13) - 1u) || !vp_ok) {
        p->err = true;
        return false;
    }
    pr->viewport_pixels_available = vp.seen_num;
    if (!vp.seen_num) {
        pr->viewport_pixels = 0;
    }
    return true;
}

static bool jp_elem_field(jp *p, const char *key, uint32_t *seen, umber_autopsy_element *el) {
    if (strcmp(key, "element") == 0) {
        return jp_claim(p, seen, 1u << 0) && jp_u32_range(p, &el->element, 0, UINT32_MAX);
    }
    if (strcmp(key, "name") == 0) {
        return jp_claim(p, seen, 1u << 1) && jp_str(p, el->name, sizeof el->name);
    }
    if (strcmp(key, "commands") == 0) {
        return jp_claim(p, seen, 1u << 2) && jp_u32_range(p, &el->commands, 0, UINT32_MAX);
    }
    if (strcmp(key, "instances") == 0) {
        return jp_claim(p, seen, 1u << 3) && jp_u32_range(p, &el->instances, 0, UINT32_MAX);
    }
    if (strcmp(key, "glyphs") == 0) {
        return jp_claim(p, seen, 1u << 4) && jp_u32_range(p, &el->glyphs, 0, UINT32_MAX);
    }
    if (strcmp(key, "pixels") == 0) {
        return jp_claim(p, seen, 1u << 5) && jp_u64(p, &el->pixels);
    }
    if (strcmp(key, "owned_gpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 6) && jp_u64(p, &el->owned_gpu_ns);
    }
    if (strcmp(key, "draws_delta") == 0) {
        return jp_claim(p, seen, 1u << 7) && jp_i32(p, &el->draws_delta);
    }
    if (strcmp(key, "pass_breaks_delta") == 0) {
        return jp_claim(p, seen, 1u << 8) && jp_i32(p, &el->pass_breaks_delta);
    }
    if (strcmp(key, "delta_gpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 9) && jp_num(p, &el->delta_gpu_ns);
    }
    if (strcmp(key, "delta_gpu_mad_ns") == 0) {
        return jp_claim(p, seen, 1u << 10) && jp_num(p, &el->delta_gpu_mad_ns);
    }
    if (strcmp(key, "delta_cpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 11) && jp_num(p, &el->delta_cpu_ns);
    }
    if (strcmp(key, "delta_cpu_mad_ns") == 0) {
        return jp_claim(p, seen, 1u << 12) && jp_num(p, &el->delta_cpu_mad_ns);
    }
    if (strcmp(key, "without_gpu") == 0) {
        return jp_claim(p, seen, 1u << 13) && jp_stats_obj(p, &el->without_gpu);
    }
    if (strcmp(key, "without_cpu") == 0) {
        return jp_claim(p, seen, 1u << 14) && jp_stats_obj(p, &el->without_cpu);
    }
    if (strcmp(key, "pass_delta_gpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 15) && jp_pass_deltas_obj(p, el->pass_delta_gpu_ns);
    }
    return jp_skip_val(p, 0);
}

static bool jp_elem_item(jp *p, umber_autopsy_element *el) {
    memset(el, 0, sizeof *el);
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen = 0;
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL || !jp_elem_field(p, key, &seen, el)) {
                ok = false;
                break;
            }
        } while (jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    if (seen != ((1u << 16) - 1u)) {
        p->err = true;
        return false;
    }
    return true;
}

static bool jp_prim_array(jp *p, umber_autopsy_report *out) {
    if (out->primitives != NULL || out->primitive_count != 0 || !jp_expect(p, '[')) {
        p->err = true;
        return false;
    }
    if (jp_eat(p, ']')) {
        return true;
    }
    uint32_t cap = 0, seen_kinds = 0;
    do {
        if (out->primitive_count >= UMBER_STAT_KINDS) {
            p->err = true;
            return false;
        }
        if (out->primitive_count == cap) {
            uint32_t nc = cap ? cap * 2 : UMBER_STAT_KINDS;
            umber_autopsy_primitive *g = realloc(out->primitives, (size_t)nc * sizeof *g);
            if (g == NULL) {
                p->err = true;
                return false;
            }
            out->primitives = g;
            cap = nc;
        }
        umber_autopsy_primitive *pr = &out->primitives[out->primitive_count];
        if (!jp_prim_item(p, pr) || !jp_claim(p, &seen_kinds, 1u << pr->kind)) {
            return false;
        }
        out->primitive_count++;
    } while (jp_eat(p, ','));
    return jp_expect(p, ']');
}

static bool jp_elem_array(jp *p, umber_autopsy_report *out) {
    if (out->elements != NULL || out->element_count != 0 || !jp_expect(p, '[')) {
        p->err = true;
        return false;
    }
    if (jp_eat(p, ']')) {
        return true;
    }
    uint32_t cap = 0;
    do {
        if (out->element_count >= MAX_JSON_ELEMS) {
            p->err = true;
            return false;
        }
        if (out->element_count == cap) {
            uint32_t nc = cap ? cap * 2 : 16;
            if (nc > MAX_JSON_ELEMS) {
                nc = MAX_JSON_ELEMS;
            }
            umber_autopsy_element *g = realloc(out->elements, (size_t)nc * sizeof *g);
            if (g == NULL) {
                p->err = true;
                return false;
            }
            out->elements = g;
            cap = nc;
        }
        if (!jp_elem_item(p, &out->elements[out->element_count])) {
            return false;
        }
        out->element_count++;
    } while (jp_eat(p, ','));
    if (!jp_expect(p, ']')) {
        return false;
    }
    if (out->element_count > 1) {
        uint32_t *ids = malloc(out->element_count * sizeof *ids);
        if (ids == NULL) {
            p->err = true;
            return false;
        }
        for (uint32_t i = 0; i < out->element_count; i++) {
            ids[i] = out->elements[i].element;
        }
        qsort(ids, out->element_count, sizeof *ids, cmp_u32);
        for (uint32_t i = 1; i < out->element_count; i++) {
            if (ids[i] == ids[i - 1]) {
                free(ids);
                p->err = true;
                return false;
            }
        }
        free(ids);
    }
    return true;
}

static bool jp_audit_field(jp *p, const char *key, uint32_t *seen, umber_autopsy_audit *a) {
    if (strcmp(key, "scene_gpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 0) && jp_num(p, &a->scene_gpu_ns);
    }
    if (strcmp(key, "scene_cpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 1) && jp_num(p, &a->scene_cpu_ns);
    }
    if (strcmp(key, "prim_sum_gpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 2) && jp_num(p, &a->prim_sum_gpu_ns);
    }
    if (strcmp(key, "prim_sum_cpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 3) && jp_num(p, &a->prim_sum_cpu_ns);
    }
    if (strcmp(key, "prim_accounted_gpu") == 0) {
        return jp_claim(p, seen, 1u << 4) && jp_num(p, &a->prim_accounted_gpu);
    }
    if (strcmp(key, "prim_accounted_cpu") == 0) {
        return jp_claim(p, seen, 1u << 5) && jp_num(p, &a->prim_accounted_cpu);
    }
    if (strcmp(key, "elem_sum_gpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 6) && jp_num(p, &a->elem_sum_gpu_ns);
    }
    if (strcmp(key, "elem_sum_cpu_ns") == 0) {
        return jp_claim(p, seen, 1u << 7) && jp_num(p, &a->elem_sum_cpu_ns);
    }
    if (strcmp(key, "elem_accounted_gpu") == 0) {
        return jp_claim(p, seen, 1u << 8) && jp_num(p, &a->elem_accounted_gpu);
    }
    if (strcmp(key, "elem_accounted_cpu") == 0) {
        return jp_claim(p, seen, 1u << 9) && jp_num(p, &a->elem_accounted_cpu);
    }
    if (strcmp(key, "median_rel_mad_gpu") == 0) {
        return jp_claim(p, seen, 1u << 10) && jp_num(p, &a->median_rel_mad_gpu);
    }
    if (strcmp(key, "median_rel_iqr_gpu") == 0) {
        return jp_claim(p, seen, 1u << 11) && jp_num(p, &a->median_rel_iqr_gpu);
    }
    if (strcmp(key, "median_rel_mad_cpu") == 0) {
        return jp_claim(p, seen, 1u << 12) && jp_num(p, &a->median_rel_mad_cpu);
    }
    if (strcmp(key, "median_rel_iqr_cpu") == 0) {
        return jp_claim(p, seen, 1u << 13) && jp_num(p, &a->median_rel_iqr_cpu);
    }
    if (strcmp(key, "noisy") == 0) {
        return jp_claim(p, seen, 1u << 14) && jp_bool(p, &a->noisy);
    }
    return jp_skip_val(p, 0);
}

static bool jp_audit_obj(jp *p, umber_autopsy_audit *a) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    uint32_t seen = 0;
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL || !jp_audit_field(p, key, &seen, a)) {
                ok = false;
                break;
            }
        } while (jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    if (!ok) {
        return false;
    }
    if (seen != ((1u << 15) - 1u)) {
        p->err = true;
        return false;
    }
    return true;
}

typedef struct jp_clock_meta {
    bool seen_p50;
    bool seen_method_null;
    bool seen_full_num;
    bool seen_scene_avail;
    bool seen_scene_num;
} jp_clock_meta;

static bool jp_eat_null(jp *p) {
    jp_ws(p);
    if (p->len - p->pos >= 4 && memcmp(p->s + p->pos, "null", 4) == 0) {
        p->pos += 4;
        return true;
    }
    return false;
}

static bool jp_num_or_null(jp *p, double *out, bool *is_null) {
    if (jp_eat_null(p)) {
        *out = 0.0;
        if (is_null != NULL) {
            *is_null = true;
        }
        return true;
    }
    if (is_null != NULL) {
        *is_null = false;
    }
    return jp_num(p, out);
}

static bool jp_cycles_method(jp *p, umber_autopsy_report *out, jp_clock_meta *meta) {
    if (jp_eat_null(p)) {
        out->paired_cycles = false;
        meta->seen_method_null = true;
        return true;
    }
    char method[32];
    if (!jp_str(p, method, sizeof method)) {
        return false;
    }
    if (strcmp(method, "paired") == 0) {
        out->paired_cycles = true;
        return true;
    }
    if (strcmp(method, "legacy") == 0) {
        out->paired_cycles = false;
        return true;
    }
    p->err = true;
    return false;
}

static bool jp_clock_obj(jp *p, umber_autopsy_report *out, jp_clock_meta *meta) {
    if (!jp_expect(p, '{')) {
        return false;
    }
    jp_keys ks = {0};
    bool ok = true;
    if (!jp_eat(p, '}')) {
        do {
            const char *key = jp_next_key(p, &ks);
            if (key == NULL) {
                ok = false;
                break;
            }
            if (strcmp(key, "available") == 0) {
                ok = jp_bool(p, &out->clock_available);
            } else if (strcmp(key, "p50_mhz") == 0) {
                meta->seen_p50 = true;
                ok = jp_num(p, &out->gpu_clock_p50_mhz);
            } else if (strcmp(key, "min_mhz") == 0) {
                ok = jp_num(p, &out->gpu_clock_min_mhz);
            } else if (strcmp(key, "max_mhz") == 0) {
                ok = jp_num(p, &out->gpu_clock_max_mhz);
            } else if (strcmp(key, "dvfs_drift") == 0) {
                ok = jp_bool(p, &out->dvfs_drift);
            } else if (strcmp(key, "cycles_method") == 0) {
                ok = jp_cycles_method(p, out, meta);
            } else if (strcmp(key, "full_gpu_cycles") == 0) {
                bool is_null = false;
                ok = jp_num_or_null(p, &out->full_gpu_cycles, &is_null);
                meta->seen_full_num = ok && !is_null;
            } else if (strcmp(key, "scene_cycles_available") == 0) {
                meta->seen_scene_avail = true;
                ok = jp_bool(p, &out->scene_cycles_available);
            } else if (strcmp(key, "scene_gpu_cycles") == 0) {
                bool is_null = false;
                ok = jp_num_or_null(p, &out->scene_gpu_cycles, &is_null);
                meta->seen_scene_num = ok && !is_null;
            } else {
                ok = jp_skip_val(p, 0);
            }
            if (!ok) {
                break;
            }
        } while (jp_eat(p, ','));
        if (ok && !jp_expect(p, '}')) {
            ok = false;
        }
    }
    jp_keys_free(&ks);
    return ok;
}

static bool jp_report_extra_field(jp *p, const char *key, uint32_t *seen, jp_clock_meta *clock_meta,
                                  umber_autopsy_report *out) {
    if (strcmp(key, "has_tagged_elements") == 0) {
        return jp_claim(p, seen, 1u << 18) && jp_bool(p, &out->has_tagged_elements);
    }
    if (strcmp(key, "clock") == 0) {
        return jp_claim(p, seen, 1u << 19) && jp_clock_obj(p, out, clock_meta);
    }
    if (strcmp(key, "optimizer_disable") == 0) {
        return jp_claim(p, seen, 1u << 20) && jp_u32_range(p, &out->optimizer_disable, 0, VALID_OPTIMIZER_DISABLE);
    }
    if (strcmp(key, "optimizer_pixels_verified") == 0) {
        return jp_claim(p, seen, 1u << 21) && jp_bool(p, &out->optimizer_pixels_verified);
    }
    return jp_skip_val(p, 0);
}

static bool jp_report_field(jp *p, const char *key, uint32_t *seen, int *fmt_ver, jp_clock_meta *clock_meta,
                            umber_autopsy_report *out) {
    uint32_t u32 = 0;
    if (strcmp(key, "format") == 0) {
        char fmt[64];
        if (!jp_claim(p, seen, 1u << 0) || !jp_str(p, fmt, sizeof fmt)) {
            p->err = true;
            return false;
        }
        if (strcmp(fmt, "umber-autopsy/2") == 0) {
            *fmt_ver = 2;
            return true;
        }
        if (strcmp(fmt, "umber-autopsy/1") == 0) {
            *fmt_ver = 1;
            return true;
        }
        p->err = true;
        return false;
    }
    if (strcmp(key, "width") == 0) {
        if (!jp_claim(p, seen, 1u << 1) || !jp_u32_range(p, &u32, 1, MAX_SIDE)) {
            return false;
        }
        out->width = (int)u32;
        return true;
    }
    if (strcmp(key, "height") == 0) {
        if (!jp_claim(p, seen, 1u << 2) || !jp_u32_range(p, &u32, 1, MAX_SIDE)) {
            return false;
        }
        out->height = (int)u32;
        return true;
    }
    if (strcmp(key, "frame_count") == 0) {
        return jp_claim(p, seen, 1u << 3) && jp_u32_range(p, &out->frame_count, 1, MAX_FRAMES);
    }
    if (strcmp(key, "rounds") == 0) {
        return jp_claim(p, seen, 1u << 4) && jp_u32_range(p, &out->rounds, 1, UINT32_MAX);
    }
    if (strcmp(key, "warmup") == 0) {
        return jp_claim(p, seen, 1u << 5) && jp_u32_range(p, &out->warmup, 0, UINT32_MAX);
    }
    if (strcmp(key, "seed") == 0) {
        return jp_claim(p, seen, 1u << 6) && jp_u64(p, &out->seed);
    }
    if (strcmp(key, "glass") == 0) {
        char gs[32];
        if (!jp_claim(p, seen, 1u << 7) || !jp_str(p, gs, sizeof gs) || !umber_autopsy_parse_glass(gs, &out->glass)) {
            p->err = true;
            return false;
        }
        return true;
    }
    if (strcmp(key, "gpu_available") == 0) {
        return jp_claim(p, seen, 1u << 8) && jp_bool(p, &out->gpu_available);
    }
    if (strcmp(key, "gpu_samples") == 0) {
        return jp_claim(p, seen, 1u << 9) && jp_u32_range(p, &out->gpu_samples, 0, UINT32_MAX);
    }
    if (strcmp(key, "elements_truncated") == 0) {
        return jp_claim(p, seen, 1u << 10) && jp_bool(p, &out->elements_truncated);
    }
    if (strcmp(key, "profile") == 0) {
        return jp_claim(p, seen, 1u << 11) && jp_str(p, out->profile, sizeof out->profile);
    }
    if (strcmp(key, "backend") == 0) {
        return jp_claim(p, seen, 1u << 12) && jp_str(p, out->backend, sizeof out->backend);
    }
    if (strcmp(key, "full") == 0) {
        return jp_claim(p, seen, 1u << 13) && jp_baseline_obj(p, &out->full);
    }
    if (strcmp(key, "floor") == 0) {
        return jp_claim(p, seen, 1u << 14) && jp_baseline_obj(p, &out->floor);
    }
    if (strcmp(key, "primitives") == 0) {
        return jp_claim(p, seen, 1u << 15) && jp_prim_array(p, out);
    }
    if (strcmp(key, "elements") == 0) {
        return jp_claim(p, seen, 1u << 16) && jp_elem_array(p, out);
    }
    if (strcmp(key, "audit") == 0) {
        return jp_claim(p, seen, 1u << 17) && jp_audit_obj(p, &out->audit);
    }
    return jp_report_extra_field(p, key, seen, clock_meta, out);
}

int umber_autopsy_parse_json(const char *json, size_t length, umber_autopsy_report *out, char *why, size_t why_size) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
    if (json == NULL || out == NULL) {
        set_why(why, why_size, "json and output report are required");
        return 0;
    }
    jp p = {.s = json, .len = length, .pos = 0, .err = false};
    if (!jp_expect(&p, '{')) {
        set_why(why, why_size, "expected JSON object");
        return 0;
    }
    uint32_t seen = 0;
    int fmt_ver = 0;
    jp_clock_meta clock_meta = {0};
    jp_keys ks = {0};
    if (!jp_eat(&p, '}')) {
        do {
            const char *key = jp_next_key(&p, &ks);
            if (key == NULL || !jp_report_field(&p, key, &seen, &fmt_ver, &clock_meta, out)) {
                break;
            }
        } while (jp_eat(&p, ','));
        if (!p.err && !jp_expect(&p, '}')) {
            p.err = true;
        }
    }
    jp_keys_free(&ks);
    jp_ws(&p);
    uint32_t v2_only = (1u << 8) | (1u << 9) | (1u << 10);
    uint32_t req_v2 = (1u << 18) - 1u;
    uint32_t req_v1 = req_v2 & ~v2_only;
    uint32_t v2_bits = seen & v2_only;
    bool ok_ver = (fmt_ver == 2 && (seen & req_v2) == req_v2) ||
                  (fmt_ver == 1 && (seen & req_v1) == req_v1 && (v2_bits == 0 || v2_bits == v2_only));
    bool has_gpu_meta = fmt_ver == 2 || v2_bits == v2_only;
    bool ok_gpu =
        !has_gpu_meta || (out->gpu_samples <= out->rounds && (!out->gpu_available || out->gpu_samples == out->rounds));
    if (!clock_meta.seen_scene_avail) {
        out->scene_cycles_available = out->clock_available && out->gpu_available && clock_meta.seen_scene_num;
    }
    bool has_full_cycles = out->clock_available && out->gpu_available;
    bool ok_clock = (!out->clock_available || (clock_meta.seen_p50 && out->gpu_clock_p50_mhz > 0.0)) &&
                    (!has_full_cycles || (clock_meta.seen_full_num && !clock_meta.seen_method_null)) &&
                    (!out->scene_cycles_available || (has_full_cycles && clock_meta.seen_scene_num));
    if (p.err || !ok_ver || !ok_gpu || !ok_clock || p.pos != p.len) {
        umber_autopsy_free(out);
        set_why(why, why_size, "invalid umber-autopsy JSON at offset %zu", p.pos);
        return 0;
    }
    if ((seen & (1u << 18)) == 0) {
        out->has_tagged_elements = out->element_count > 0;
    }
    return 1;
}

static umber_autopsy_delta make_delta(double base_ns, double cand_ns) {
    double d = cand_ns - base_ns;
    bool has_pct = false;
    double pct = 0.0;
    if (base_ns != 0.0 && isfinite(base_ns) && isfinite(cand_ns)) {
        double ratio = (cand_ns / base_ns) - 1.0;
        double scaled = ratio * 100.0;
        if (isfinite(ratio) && isfinite(scaled)) {
            has_pct = true;
            pct = scaled;
        }
    }
    return (umber_autopsy_delta){
        .base_ns = base_ns, .candidate_ns = cand_ns, .delta_ns = d, .delta_pct = pct, .has_pct = has_pct};
}

static umber_autopsy_delta make_opt_delta(double base_ns, bool has_base, double cand_ns, bool has_cand) {
    if (has_base && has_cand) {
        return make_delta(base_ns, cand_ns);
    }
    return (umber_autopsy_delta){.base_ns = has_base ? base_ns : 0.0, .candidate_ns = has_cand ? cand_ns : 0.0};
}

static const umber_autopsy_primitive *find_prim(const umber_autopsy_report *r, uint16_t kind) {
    for (uint32_t i = 0; i < r->primitive_count; i++) {
        if (r->primitives[i].kind == kind) {
            return &r->primitives[i];
        }
    }
    return NULL;
}

static const umber_autopsy_element *find_elem(const umber_autopsy_report *r, uint32_t element) {
    for (uint32_t i = 0; i < r->element_count; i++) {
        if (r->elements[i].element == element) {
            return &r->elements[i];
        }
    }
    return NULL;
}

static int cmp_prim_diff(const void *a, const void *b) {
    const umber_autopsy_prim_diff *pa = a;
    const umber_autopsy_prim_diff *pb = b;
    bool ca = pa->in_base && pa->in_candidate;
    bool cb = pb->in_base && pb->in_candidate;
    if (ca != cb) {
        return ca ? -1 : 1;
    }
    if (ca) {
        double da = fabs(pa->gpu.delta_ns), db = fabs(pb->gpu.delta_ns);
        if (da != db) {
            return da > db ? -1 : 1;
        }
        double dca = fabs(pa->cpu.delta_ns), dcb = fabs(pb->cpu.delta_ns);
        if (dca != dcb) {
            return dca > dcb ? -1 : 1;
        }
    }
    return pa->kind < pb->kind ? -1 : pa->kind > pb->kind ? 1 : 0;
}

static int cmp_elem_diff(const void *a, const void *b) {
    const umber_autopsy_elem_diff *ea = a;
    const umber_autopsy_elem_diff *eb = b;
    bool ca = ea->in_base && ea->in_candidate;
    bool cb = eb->in_base && eb->in_candidate;
    if (ca != cb) {
        return ca ? -1 : 1;
    }
    if (ca) {
        double da = fabs(ea->gpu.delta_ns), db = fabs(eb->gpu.delta_ns);
        if (da != db) {
            return da > db ? -1 : 1;
        }
        double dca = fabs(ea->cpu.delta_ns), dcb = fabs(eb->cpu.delta_ns);
        if (dca != dcb) {
            return dca > dcb ? -1 : 1;
        }
    }
    return ea->element < eb->element ? -1 : ea->element > eb->element ? 1 : 0;
}

static void fill_diff_items(const umber_autopsy_report *base, const umber_autopsy_report *cand,
                            umber_autopsy_diff_report *out) {
    for (int ki = 0; ki < UMBER_STAT_KINDS; ki++) {
        uint16_t k = ABLATED_KINDS[ki];
        const umber_autopsy_primitive *bp = find_prim(base, k);
        const umber_autopsy_primitive *cp = find_prim(cand, k);
        if (bp == NULL && cp == NULL) {
            continue;
        }
        umber_autopsy_prim_diff *pd = &out->primitives[out->primitive_count++];
        pd->kind = k;
        pd->in_base = bp != NULL;
        pd->in_candidate = cp != NULL;
        pd->instances_base = bp != NULL ? bp->instances : 0;
        pd->instances_candidate = cp != NULL ? cp->instances : 0;
        pd->pixels_base = bp != NULL ? bp->pixels : 0;
        pd->pixels_candidate = cp != NULL ? cp->pixels : 0;
        pd->gpu = make_opt_delta(bp != NULL ? bp->delta_gpu_ns : 0.0, bp != NULL && base->gpu_available,
                                 cp != NULL ? cp->delta_gpu_ns : 0.0, cp != NULL && cand->gpu_available);
        pd->cpu = make_opt_delta(bp != NULL ? bp->delta_cpu_ns : 0.0, bp != NULL, cp != NULL ? cp->delta_cpu_ns : 0.0,
                                 cp != NULL);
    }
    for (uint32_t i = 0; i < base->element_count; i++) {
        const umber_autopsy_element *be = &base->elements[i];
        const umber_autopsy_element *ce = find_elem(cand, be->element);
        umber_autopsy_elem_diff *d = &out->elements[out->element_count++];
        d->element = be->element;
        d->in_base = true;
        d->in_candidate = ce != NULL;
        copy_utf8_trunc(d->name, sizeof d->name, be->name[0] != '\0' ? be->name : (ce != NULL ? ce->name : ""));
        d->pixels_base = be->pixels;
        d->pixels_candidate = ce != NULL ? ce->pixels : 0;
        d->gpu = make_opt_delta(be->delta_gpu_ns, base->gpu_available, ce != NULL ? ce->delta_gpu_ns : 0.0,
                                ce != NULL && cand->gpu_available);
        d->cpu = make_opt_delta(be->delta_cpu_ns, true, ce != NULL ? ce->delta_cpu_ns : 0.0, ce != NULL);
    }
    for (uint32_t i = 0; i < cand->element_count; i++) {
        const umber_autopsy_element *ce = &cand->elements[i];
        if (find_elem(base, ce->element) != NULL) {
            continue;
        }
        umber_autopsy_elem_diff *d = &out->elements[out->element_count++];
        d->element = ce->element;
        d->in_base = false;
        d->in_candidate = true;
        copy_utf8_trunc(d->name, sizeof d->name, ce->name);
        d->pixels_candidate = ce->pixels;
        d->gpu = make_opt_delta(0.0, false, ce->delta_gpu_ns, cand->gpu_available);
        d->cpu = make_opt_delta(0.0, false, ce->delta_cpu_ns, true);
    }
}

int umber_autopsy_diff(const umber_autopsy_report *base, const umber_autopsy_report *cand,
                       umber_autopsy_diff_report *out, char *why, size_t why_size) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
    if (base == NULL || cand == NULL || out == NULL) {
        set_why(why, why_size, "base, candidate and output diff are required");
        return 0;
    }
    out->base_gpu_available = base->gpu_available;
    out->candidate_gpu_available = cand->gpu_available;
    out->gpu_available = base->gpu_available && cand->gpu_available;
    out->clock_available = base->clock_available && cand->clock_available && base->gpu_clock_p50_mhz > 0.0 &&
                           cand->gpu_clock_p50_mhz > 0.0;
    if (out->clock_available) {
        out->clock_base_mhz = base->gpu_clock_p50_mhz;
        out->clock_candidate_mhz = cand->gpu_clock_p50_mhz;
        out->clock_drift_pct = 100.0 * ((cand->gpu_clock_p50_mhz / base->gpu_clock_p50_mhz) - 1.0);
        out->dvfs_warning = fabs(out->clock_drift_pct) > 8.0 || base->dvfs_drift || cand->dvfs_drift;
    } else if (base->dvfs_drift || cand->dvfs_drift) {
        out->dvfs_warning = true;
    }
    bool b_full = base->clock_available && base->gpu_available && base->gpu_clock_p50_mhz > 0.0;
    bool c_full = cand->clock_available && cand->gpu_available && cand->gpu_clock_p50_mhz > 0.0;
    bool b_scene = b_full && base->scene_cycles_available;
    bool c_scene = c_full && cand->scene_cycles_available;
    bool method_mismatch = b_full && c_full && base->paired_cycles != cand->paired_cycles;
    if (!method_mismatch) {
        out->base_full_cycles_available = b_full;
        out->candidate_full_cycles_available = c_full;
        out->full_cycles_available = b_full && c_full;
        out->base_scene_cycles_available = b_scene;
        out->candidate_scene_cycles_available = c_scene;
        out->scene_cycles_available = b_scene && c_scene;
        out->full_gpu_cycles = make_opt_delta(base->full_gpu_cycles, b_full, cand->full_gpu_cycles, c_full);
        out->scene_gpu_cycles = make_opt_delta(base->scene_gpu_cycles, b_scene, cand->scene_gpu_cycles, c_scene);
    }
    copy_utf8_trunc(out->base_profile, sizeof out->base_profile, base->profile);
    copy_utf8_trunc(out->candidate_profile, sizeof out->candidate_profile, cand->profile);
    copy_utf8_trunc(out->base_backend, sizeof out->base_backend, base->backend);
    copy_utf8_trunc(out->candidate_backend, sizeof out->candidate_backend, cand->backend);
    out->full_gpu =
        make_opt_delta(base->full.gpu.p50_ns, base->gpu_available, cand->full.gpu.p50_ns, cand->gpu_available);
    out->floor_gpu =
        make_opt_delta(base->floor.gpu.p50_ns, base->gpu_available, cand->floor.gpu.p50_ns, cand->gpu_available);
    out->scene_gpu =
        make_opt_delta(base->audit.scene_gpu_ns, base->gpu_available, cand->audit.scene_gpu_ns, cand->gpu_available);
    for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
        out->passes[p] = make_opt_delta(base->full.passes[p].p50_ns, base->gpu_available, cand->full.passes[p].p50_ns,
                                        cand->gpu_available);
    }
    out->full_cpu = make_delta(base->full.cpu.p50_ns, cand->full.cpu.p50_ns);
    out->floor_cpu = make_delta(base->floor.cpu.p50_ns, cand->floor.cpu.p50_ns);
    out->scene_cpu = make_delta(base->audit.scene_cpu_ns, cand->audit.scene_cpu_ns);
    for (int s = 0; s < UMBER_SPANS; s++) {
        out->cpu_spans[s] = make_delta(base->full.cpu_spans[s].p50_ns, cand->full.cpu_spans[s].p50_ns);
    }
    out->draws_delta = (int64_t)cand->full.draws - (int64_t)base->full.draws;
    out->pipeline_binds_delta = (int64_t)cand->full.pipeline_binds - (int64_t)base->full.pipeline_binds;
    out->descriptor_binds_delta = (int64_t)cand->full.descriptor_binds - (int64_t)base->full.descriptor_binds;
    out->pass_breaks_delta = (int64_t)cand->full.pass_breaks - (int64_t)base->full.pass_breaks;

    out->primitives = calloc(UMBER_STAT_KINDS, sizeof *out->primitives);
    uint64_t elem_cap = (uint64_t)base->element_count + (uint64_t)cand->element_count;
    out->elements = elem_cap > 0 && elem_cap <= (uint64_t)MAX_JSON_ELEMS * 2
                        ? calloc((size_t)elem_cap, sizeof *out->elements)
                        : NULL;
    if (out->primitives == NULL || (elem_cap > 0 && out->elements == NULL)) {
        umber_autopsy_diff_free(out);
        set_why(why, why_size, "out of memory allocating diff arrays");
        return 0;
    }
    fill_diff_items(base, cand, out);
    if (out->primitive_count > 1) {
        qsort(out->primitives, out->primitive_count, sizeof *out->primitives, cmp_prim_diff);
    }
    if (out->element_count > 1) {
        qsort(out->elements, out->element_count, sizeof *out->elements, cmp_elem_diff);
    }
    return 1;
}

void umber_autopsy_diff_free(umber_autopsy_diff_report *diff) {
    if (diff == NULL) {
        return;
    }
    free(diff->primitives);
    free(diff->elements);
    memset(diff, 0, sizeof *diff);
}

static size_t j_delta_opt(char *out, size_t cap, size_t n, const umber_autopsy_delta *d, bool has_base, bool has_cand) {
    bool comp = has_base && has_cand;
    n = j_printf(out, cap, n, "{\"comparable\":%s,\"base_ns\":", comp ? "true" : "false");
    n = has_base ? j_fixed(out, cap, n, d->base_ns, 3) : j_printf(out, cap, n, "null");
    n = j_printf(out, cap, n, ",\"candidate_ns\":");
    n = has_cand ? j_fixed(out, cap, n, d->candidate_ns, 3) : j_printf(out, cap, n, "null");
    n = j_printf(out, cap, n, ",\"delta_ns\":");
    n = comp ? j_fixed(out, cap, n, d->delta_ns, 3) : j_printf(out, cap, n, "null");
    n = j_printf(out, cap, n, ",\"delta_us\":");
    n = comp ? j_fixed(out, cap, n, d->delta_ns / 1000.0, 3) : j_printf(out, cap, n, "null");
    n = j_printf(out, cap, n, ",\"delta_pct\":");
    n = (comp && d->has_pct) ? j_fixed(out, cap, n, d->delta_pct, 3) : j_printf(out, cap, n, "null");
    return j_putc(out, cap, n, '}');
}

size_t umber_autopsy_diff_json(const umber_autopsy_diff_report *d, char *out, size_t cap) {
    bool bg = d->base_gpu_available;
    bool cg = d->candidate_gpu_available;
    size_t n = j_printf(out, cap, 0,
                        "{\"format\":\"umber-autopsy-diff/2\",\"gpu_available\":%s,\"base_gpu_available\":%s,"
                        "\"candidate_gpu_available\":%s,\"base_profile\":",
                        d->gpu_available ? "true" : "false", bg ? "true" : "false", cg ? "true" : "false");
    n = j_str(out, cap, n, d->base_profile);
    n = j_printf(out, cap, n, ",\"candidate_profile\":");
    n = j_str(out, cap, n, d->candidate_profile);
    n = j_printf(out, cap, n, ",\"base_backend\":");
    n = j_str(out, cap, n, d->base_backend);
    n = j_printf(out, cap, n, ",\"candidate_backend\":");
    n = j_str(out, cap, n, d->candidate_backend);
    n = j_printf(out, cap, n, ",\"clock\":{\"available\":%s,\"base_mhz\":", d->clock_available ? "true" : "false");
    n = j_fixed(out, cap, n, d->clock_base_mhz, 2);
    n = j_printf(out, cap, n, ",\"candidate_mhz\":");
    n = j_fixed(out, cap, n, d->clock_candidate_mhz, 2);
    n = j_printf(out, cap, n, ",\"drift_pct\":");
    n = j_fixed(out, cap, n, d->clock_drift_pct, 2);
    n = j_printf(out, cap, n, ",\"dvfs_warning\":%s,\"full_gpu_cycles\":", d->dvfs_warning ? "true" : "false");
    n = j_delta_opt(out, cap, n, &d->full_gpu_cycles, d->base_full_cycles_available,
                    d->candidate_full_cycles_available);
    n = j_printf(out, cap, n, ",\"scene_gpu_cycles\":");
    n = j_delta_opt(out, cap, n, &d->scene_gpu_cycles, d->base_scene_cycles_available,
                    d->candidate_scene_cycles_available);
    n = j_printf(out, cap, n, "},\"full_gpu\":");
    n = j_delta_opt(out, cap, n, &d->full_gpu, bg, cg);
    n = j_printf(out, cap, n, ",\"full_cpu\":");
    n = j_delta_opt(out, cap, n, &d->full_cpu, true, true);
    n = j_printf(out, cap, n, ",\"floor_gpu\":");
    n = j_delta_opt(out, cap, n, &d->floor_gpu, bg, cg);
    n = j_printf(out, cap, n, ",\"floor_cpu\":");
    n = j_delta_opt(out, cap, n, &d->floor_cpu, true, true);
    n = j_printf(out, cap, n, ",\"scene_gpu\":");
    n = j_delta_opt(out, cap, n, &d->scene_gpu, bg, cg);
    n = j_printf(out, cap, n, ",\"scene_cpu\":");
    n = j_delta_opt(out, cap, n, &d->scene_cpu, true, true);
    n = j_printf(out, cap, n,
                 ",\"counts_delta\":{\"draws\":%lld,\"pipeline_binds\":%lld,\"descriptor_binds\":%lld,"
                 "\"pass_breaks\":%lld},\"cpu_spans\":{",
                 (long long)d->draws_delta, (long long)d->pipeline_binds_delta, (long long)d->descriptor_binds_delta,
                 (long long)d->pass_breaks_delta);
    for (int s = 0; s < UMBER_SPANS; s++) {
        n = j_printf(out, cap, n, "%s\"%s\":", s ? "," : "", SPAN_NAMES[s]);
        n = j_delta_opt(out, cap, n, &d->cpu_spans[s], true, true);
    }
    n = j_printf(out, cap, n, "},\"passes\":{");
    for (int p = 0; p < UMBER_AUTOPSY_PASS_COUNT; p++) {
        n = j_printf(out, cap, n, "%s\"%s\":", p ? "," : "", PASS_NAMES[p]);
        n = j_delta_opt(out, cap, n, &d->passes[p], bg, cg);
    }
    n = j_printf(out, cap, n, "},\"primitives\":[");
    for (uint32_t i = 0; i < d->primitive_count; i++) {
        const umber_autopsy_prim_diff *pd = &d->primitives[i];
        bool comp = pd->in_base && pd->in_candidate;
        n = j_printf(out, cap, n,
                     "%s{\"kind\":\"%s\",\"in_base\":%s,\"in_candidate\":%s,\"comparable\":%s,"
                     "\"instances_base\":%u,\"instances_candidate\":%u,\"pixels_base\":%llu,"
                     "\"pixels_candidate\":%llu,\"gpu\":",
                     i ? "," : "", umber_autopsy_kind_name(pd->kind), pd->in_base ? "true" : "false",
                     pd->in_candidate ? "true" : "false", comp ? "true" : "false", pd->instances_base,
                     pd->instances_candidate, (unsigned long long)pd->pixels_base,
                     (unsigned long long)pd->pixels_candidate);
        n = j_delta_opt(out, cap, n, &pd->gpu, pd->in_base && bg, pd->in_candidate && cg);
        n = j_printf(out, cap, n, ",\"cpu\":");
        n = j_delta_opt(out, cap, n, &pd->cpu, pd->in_base, pd->in_candidate);
        n = j_putc(out, cap, n, '}');
    }
    n = j_printf(out, cap, n, "],\"elements\":[");
    for (uint32_t i = 0; i < d->element_count; i++) {
        const umber_autopsy_elem_diff *ed = &d->elements[i];
        bool comp = ed->in_base && ed->in_candidate;
        n = j_printf(out, cap, n, "%s{\"element\":%u,\"name\":", i ? "," : "", ed->element);
        n = j_str(out, cap, n, ed->name);
        n = j_printf(out, cap, n,
                     ",\"in_base\":%s,\"in_candidate\":%s,\"comparable\":%s,\"pixels_base\":%llu,"
                     "\"pixels_candidate\":%llu,\"gpu\":",
                     ed->in_base ? "true" : "false", ed->in_candidate ? "true" : "false", comp ? "true" : "false",
                     (unsigned long long)ed->pixels_base, (unsigned long long)ed->pixels_candidate);
        n = j_delta_opt(out, cap, n, &ed->gpu, ed->in_base && bg, ed->in_candidate && cg);
        n = j_printf(out, cap, n, ",\"cpu\":");
        n = j_delta_opt(out, cap, n, &ed->cpu, ed->in_base, ed->in_candidate);
        n = j_putc(out, cap, n, '}');
    }
    n = j_printf(out, cap, n, "]}");
    if (cap > 0) {
        out[n < cap ? n : cap - 1] = '\0';
    }
    return n;
}
