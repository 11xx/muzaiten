/* Text shaping, measurement and FreeType glyph atlas for umber's core. */
#define _POSIX_C_SOURCE 200809L
#include "text.h"
#include "umber_base.h"

#include <ft2build.h>
#include FT_ADVANCES_H
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H
#include <hb-ft.h>
#include <hb-ot.h>
#include <hb.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAX_FACES = UMBER_MAX_FACES,
    MAX_SIZED = 256,
    GLYPH_SLOT_BITS = 15,
    GLYPH_SLOTS = 1 << GLYPH_SLOT_BITS,
    GLYPH_SLOT_EMPTY = 0xFFFFu,
    RUN_NURSERY_SLOTS = 1 << 12,
    RUN_HOT_SLOTS = 1 << 12,
    RUN_NURSERY_GLYPHS = 1 << 18,
    RUN_HOT_GLYPHS = 1 << 18,
    RUN_NURSERY_KEY_BYTES = 1 << 20,
    RUN_HOT_KEY_BYTES = 1 << 20,
    MEASURE_NURSERY_SLOTS = 1 << 10,
    MEASURE_HOT_SLOTS = 1 << 10,
    MEASURE_NURSERY_KEY_BYTES = 256 << 10,
    MEASURE_HOT_KEY_BYTES = 384 << 10,
    MEASURE_NURSERY_BREAKS = 1 << 14,
    MEASURE_HOT_BREAKS = 1 << 14,
    MEASURE_MAX_KEY_BYTES = 64 << 10,
    MEASURE_MAX_ENTRY_BREAKS = 1024,
    EMPTY_GLYPHS = 8,
    TILE_SIDE = UMBER_ATLAS_SIDE / 4,
    SMALL_TILES = 8,
    LARGE_TILE = SMALL_TILES,
    COLOUR_TILE,
    TILE_COUNT,
    BOLD = 600,
    PAD = 1, /* clear pixels around each glyph in the atlas */
    DIRTY_MERGE_OVERHEAD = 512,
    INK_CACHE_SETS = 2048,
    INK_CACHE_WAYS = 2,
};

static const uint64_t GOLDEN_64 = 0x9E3779B97F4A7C15ULL;

#ifdef UMBER_TEST_RUN_HASH
extern uint64_t umber_test_run_hash(uint64_t hash);
#endif

typedef struct face {
    FT_Face base; /* unsized, for character coverage */
    char *path;
    void *data;
    size_t size;
    long index;
    int weight;
    int family;
    int group;
    bool scalable;
    bool colour;
} face;

typedef struct sized {
    int face;
    int px;
    FT_Face ft;
    hb_font_t *hb;
    float raster_scale; /* atlas reduction for oversized fallback strikes */
    float strike_px; /* nominal ppem for fixed strikes */
    bool embolden;
    int bold; /* synthetic bold horizontal smear passes in px */
    float bold_advance; /* synthetic bold horizontal advance and ink widening in px */
    float hb_to_px; /* multiplier from HarfBuzz glyph coordinates to sized px */
    bool unscaled_metrics; /* true when smooth scalable metrics come from exact font units */
    float ascent;
    float height;
    uint64_t serial;
    uint64_t used;
    uint64_t frame;
    int line_face;
    FT_Int32 flags;
    bool smooth;
    bool quarter;
    bool phased; /* outline translation is available for this strike */
    uint64_t empty[EMPTY_GLYPHS];
} sized;

typedef struct glyph {
    float uv[4]; /* unpadded atlas coordinates [x0, y0, x1, y1] / UMBER_ATLAS_SIDE */
    int16_t w, h;
    int16_t left, top;
    int16_t ink_w, ink_h;
    uint8_t tile;
} glyph;

_Static_assert(sizeof(glyph) == 32, "glyph should stay cache-line aligned (32 bytes)");

typedef struct glyph_cold {
    uint64_t key; /* sized serial in the high bits, glyph index in the low bits */
    int16_t x, y;
    uint8_t phase;
} glyph_cold;

typedef struct shaped {
    uint64_t hash; /* 0 for empty */
    uint64_t serial;
    uint32_t key_offset, key_length;
    uint32_t first;
    uint32_t count;
    float advance;
    double extent_left;
    double extent_right;
    float extent_ratio;
    float min_x;
    float max_x;
    float min_y;
    float max_y;
    uint32_t whole_family;
    int whole_weight;
    bool whole_valid;
    bool extent_valid;
    bool x_bounds_valid;
} shaped;

typedef struct run_glyph {
    uint32_t id;
    float x, y;
    float left, width;
    float top, height;
    uint32_t glyph_epoch;
    uint16_t glyph_slot;
    uint8_t ink_phase; /* 26.6 remainder for run-local ink bounds */
    uint8_t slot_phase; /* 26.6 remainder of the cached atlas slot */
    bool bitmap_only;
} run_glyph;

typedef struct run_gen {
    shaped *runs;
    uint32_t slot_count;
    uint32_t run_count;
    char *keys;
    uint32_t key_used;
    uint32_t key_capacity;
    uint32_t key_budget;
    run_glyph *pool;
    uint32_t pool_used;
    uint32_t pool_capacity;
    uint32_t pool_budget;
} run_gen;

typedef struct shaped_ref {
    run_gen *gen;
    shaped *entry;
} shaped_ref;

typedef struct placed_run {
    sized *s;
    shaped_ref ref;
} placed_run;

typedef struct measure_key {
    uint64_t generation;
    uint32_t size_bits;
    uint32_t wrap_bits;
    uint32_t family;
    int weight;
    uint32_t length;
    bool smooth;
    bool quarter;
} measure_key;

typedef struct measure_entry {
    uint64_t hash; /* 0 for empty */
    uint64_t generation;
    uint32_t size_bits;
    uint32_t wrap_bits;
    uint32_t family;
    int weight;
    uint32_t key_offset;
    uint32_t key_length;
    uint32_t break_offset;
    uint32_t break_stored;
    bool smooth;
    bool quarter;
    umber_extent extent;
} measure_entry;

typedef struct measure_gen {
    measure_entry *entries;
    uint32_t slot_count;
    uint32_t count;
    char *keys;
    uint32_t key_used;
    uint32_t key_capacity;
    uint32_t key_budget;
    uint32_t *breaks;
    uint32_t break_used;
    uint32_t break_capacity;
    uint32_t break_budget;
} measure_gen;

typedef struct tile {
    int x, y, side;
    int shelf_x, shelf_y, shelf_h;
    uint64_t used;
    uint64_t frame;
    uint64_t packed_since;
} tile;

typedef struct glyph_ink {
    uint64_t serial;
    uint32_t glyph_id;
    uint8_t phase;
    bool bitmap_only;
    float left, width, top, height;
} glyph_ink;

struct umber_text {
    FT_Library ft;
    hb_font_funcs_t *unscaled_ft_funcs;
    face faces[MAX_FACES];
    int face_count;
    int family_count;
    int named[MAX_FACES];
    int first_of[MAX_FACES + 1];
    int by_family[MAX_FACES];
    int named_count;
    uint64_t face_generation;
    sized sized[MAX_SIZED];
    int sized_count;
    int last_sized;
    uint16_t *glyph_index;
    glyph *glyphs;
    glyph_cold *glyph_cold;
    uint32_t glyph_count;
    uint32_t glyph_capacity;
    uint32_t glyph_epoch;
    uint8_t *atlas;
    tile tiles[TILE_COUNT];
    uint64_t clock, serial, frame;
    uint64_t atlas_generation;
    bool placing_frame, frame_full;
    int retry_tile; /* one-based, zero for none */
    int32_t dirty_rects[UMBER_ATLAS_DIRTY_MAX][4]; /* x0, y0, x1, y1 */
    uint32_t dirty_count;
    run_gen run_nursery;
    run_gen run_hot[2];
    int hot_active;
    measure_gen measure_nursery;
    measure_gen measure_hot[2];
    int measure_hot_active;
    uint32_t measure_scratch[MEASURE_MAX_ENTRY_BREAKS];
    glyph_ink ink_cache[INK_CACHE_SETS][INK_CACHE_WAYS];
    uint8_t ink_victim[INK_CACHE_SETS];
    struct run *split;
    int split_capacity;
    placed_run *place_runs;
    int place_runs_capacity;
    struct text_cluster *clusters;
    uint32_t clusters_capacity;
    uint32_t *cluster_cuts;
    uint32_t cluster_cuts_capacity;
    hb_buffer_t *buffer;
    char error[256];
    bool measuring;
    bool continuous;
    bool quarter;
    uint32_t hits, misses, evictions, shaped, run_hits, shaped_glyphs;
    uint32_t measured, measure_shaped, measure_hits;
    umber_text_stats stats;
};

static int64_t css_weight_distance(int weight, int64_t has) {
    int64_t d = has - weight;
    if (weight > 500) {
        return d >= 0 ? d : 1000 - d;
    }
    if (weight < 400) {
        return d <= 0 ? -d : 1000 + d;
    }
    if (has >= 400 && has <= 500) {
        return d < 0 ? -d : d;
    }
    return has < 400 ? 100 + (400 - has) : 1000 + has;
}

static bool load_face(umber_text *t, const umber_face *spec, int i, char *why, size_t why_size) {
    if (spec->family < 0 || spec->family == INT_MAX) {
        snprintf(why, why_size, "face %d: family %d is out of range", i, spec->family);
        return false;
    }
    face *f = &t->faces[t->face_count];
    f->index = spec->index;
    bool missing = spec->data == NULL && spec->path == NULL;
    if (spec->data != NULL) {
        f->data = malloc(spec->size ? spec->size : 1);
    } else if (spec->path != NULL) {
        f->path = strdup(spec->path);
    }
    if ((spec->data != NULL && f->data == NULL) || (spec->data == NULL && f->path == NULL)) {
        snprintf(why, why_size, "face %d (%s): %s", i, spec->path != NULL ? spec->path : "bytes",
                 missing ? "neither bytes nor a path" : "no memory");
        return false;
    }
    FT_Error e;
    if (spec->data != NULL) {
        memcpy(f->data, spec->data, spec->size);
        f->size = spec->size;
        e = FT_New_Memory_Face(t->ft, f->data, (FT_Long)f->size, f->index, &f->base);
    } else {
        e = FT_New_Face(t->ft, f->path, f->index, &f->base);
    }
    if (e != 0) {
        snprintf(why, why_size, "face %d (%s) did not open: FreeType error %d", i,
                 spec->path != NULL ? spec->path : "bytes", e);
        free(f->data);
        free(f->path);
        f->data = NULL;
        f->path = NULL;
        return false;
    }
    f->family = spec->family;
    f->group = spec->group;
    f->weight = spec->weight;
    if (f->weight == 0) {
        TT_OS2 *os2 = FT_Get_Sfnt_Table(f->base, FT_SFNT_OS2);
        f->weight = os2 != NULL && os2->usWeightClass > 0 ? os2->usWeightClass : 400;
    }
    f->scalable = FT_IS_SCALABLE(f->base);
    f->colour = FT_HAS_COLOR(f->base);
    if (f->family + 1 > t->family_count) {
        t->family_count = f->family + 1;
    }
    t->face_count++;
    return true;
}

static void index_families(umber_text *t) {
    for (int i = 0; i < t->face_count; i++) {
        int at = i;
        while (at > 0 && t->faces[t->by_family[at - 1]].family > t->faces[i].family) {
            t->by_family[at] = t->by_family[at - 1];
            at--;
        }
        t->by_family[at] = i;
    }
    for (int i = 0; i < t->face_count; i++) {
        int family = t->faces[t->by_family[i]].family;
        if (t->named_count == 0 || t->named[t->named_count - 1] != family) {
            t->first_of[t->named_count] = i;
            t->named[t->named_count++] = family;
        }
    }
    t->first_of[t->named_count] = t->face_count;
}

static bool run_gen_init(run_gen *g, uint32_t slots, uint32_t pool_budget, uint32_t key_budget) {
    g->runs = calloc(slots, sizeof *g->runs);
    g->slot_count = slots;
    g->pool_budget = pool_budget;
    g->key_budget = key_budget;
    return g->runs != NULL;
}

static void run_gen_free(run_gen *g) {
    free(g->runs);
    free(g->keys);
    free(g->pool);
}

static bool measure_gen_init(measure_gen *g, uint32_t slots, uint32_t key_budget, uint32_t break_budget) {
    g->entries = calloc(slots, sizeof *g->entries);
    g->slot_count = slots;
    g->key_budget = key_budget;
    g->break_budget = break_budget;
    return g->entries != NULL;
}

static void measure_gen_free(measure_gen *g) {
    free(g->entries);
    free(g->keys);
    free(g->breaks);
}

umber_text *umber_text_open(const umber_face *faces, int count, char *why, size_t why_size) {
    umber_text *t = calloc(1, sizeof *t);
    FT_Error started = t != NULL ? FT_Init_FreeType(&t->ft) : 0;
    if (t == NULL || started != 0) {
        snprintf(why, why_size, t == NULL ? "no memory for text" : "FreeType did not start: FreeType error %d",
                 started);
        free(t);
        return NULL;
    }
    t->face_generation = 1;
    t->glyph_epoch = 1;
    t->last_sized = -1;
    if (count > MAX_FACES) {
        snprintf(why, why_size, "%d faces given, and a core holds at most %d", count, MAX_FACES);
        umber_text_close(t);
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        if (!load_face(t, &faces[i], i, why, why_size)) {
            umber_text_close(t);
            return NULL;
        }
    }
    index_families(t);
    t->glyph_index = malloc(GLYPH_SLOTS * sizeof *t->glyph_index);
    if (t->glyph_index != NULL) {
        memset(t->glyph_index, 0xFF, GLYPH_SLOTS * sizeof *t->glyph_index);
    }
    t->glyph_capacity = 512u;
    t->glyphs = malloc((size_t)t->glyph_capacity * sizeof *t->glyphs);
    t->glyph_cold = malloc((size_t)t->glyph_capacity * sizeof *t->glyph_cold);
    t->atlas = calloc((size_t)UMBER_ATLAS_SIDE, UMBER_ATLAS_SIDE);
    for (int i = 0; i < SMALL_TILES; i++) {
        t->tiles[i] = (tile){.x = i % 4 * TILE_SIDE, .y = i / 4 * TILE_SIDE, .side = TILE_SIDE};
    }
    t->tiles[LARGE_TILE] = (tile){.y = 2 * TILE_SIDE, .side = 2 * TILE_SIDE};
    t->tiles[COLOUR_TILE] = (tile){.x = 2 * TILE_SIDE, .y = 2 * TILE_SIDE, .side = TILE_SIDE};
    bool caches_ok =
        run_gen_init(&t->run_nursery, RUN_NURSERY_SLOTS, RUN_NURSERY_GLYPHS, RUN_NURSERY_KEY_BYTES) &&
        run_gen_init(&t->run_hot[0], RUN_HOT_SLOTS, RUN_HOT_GLYPHS, RUN_HOT_KEY_BYTES) &&
        run_gen_init(&t->run_hot[1], RUN_HOT_SLOTS, RUN_HOT_GLYPHS, RUN_HOT_KEY_BYTES) &&
        measure_gen_init(&t->measure_nursery, MEASURE_NURSERY_SLOTS, MEASURE_NURSERY_KEY_BYTES,
                         MEASURE_NURSERY_BREAKS) &&
        measure_gen_init(&t->measure_hot[0], MEASURE_HOT_SLOTS, MEASURE_HOT_KEY_BYTES, MEASURE_HOT_BREAKS) &&
        measure_gen_init(&t->measure_hot[1], MEASURE_HOT_SLOTS, MEASURE_HOT_KEY_BYTES, MEASURE_HOT_BREAKS);
    t->buffer = hb_buffer_create();
    if (t->glyph_index == NULL || t->glyphs == NULL || t->glyph_cold == NULL || t->atlas == NULL || !caches_ok ||
        !hb_buffer_allocation_successful(t->buffer)) {
        snprintf(why, why_size, "no memory for text");
        umber_text_close(t);
        return NULL;
    }
    return t;
}

void umber_text_close(umber_text *t) {
    if (t == NULL) {
        return;
    }
    for (int i = 0; i < t->sized_count; i++) {
        hb_font_destroy(t->sized[i].hb);
        FT_Done_Face(t->sized[i].ft);
    }
    for (int i = 0; i < t->face_count; i++) {
        FT_Done_Face(t->faces[i].base);
        free(t->faces[i].data);
        free(t->faces[i].path);
    }
    if (t->buffer != NULL) {
        hb_buffer_destroy(t->buffer);
    }
    if (t->unscaled_ft_funcs != NULL) {
        hb_font_funcs_destroy(t->unscaled_ft_funcs);
    }
    FT_Done_FreeType(t->ft);
    free(t->glyph_index);
    free(t->glyphs);
    free(t->glyph_cold);
    free(t->atlas);
    run_gen_free(&t->run_nursery);
    run_gen_free(&t->run_hot[0]);
    run_gen_free(&t->run_hot[1]);
    measure_gen_free(&t->measure_nursery);
    measure_gen_free(&t->measure_hot[0]);
    measure_gen_free(&t->measure_hot[1]);
    free(t->split);
    free(t->place_runs);
    free(t->clusters);
    free(t->cluster_cuts);
    free(t);
}

static bool freetype_failed(umber_text *t, FT_Error e, const char *what) {
    if (e == 0) {
        return false;
    }
    const char *said = FT_Error_String(e);
    if (t->error[0] == '\0') {
        snprintf(t->error, sizeof t->error, "%s: FreeType error %d%s%s%s", what, e, said ? " (" : "", said ? said : "",
                 said ? ")" : "");
    }
    return true;
}

static int named_at(const umber_text *t, int family) {
    int lo = 0;
    int hi = t->named_count;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (t->named[mid] < family) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static int face_of_named(const umber_text *t, int k, int weight) {
    int best = t->by_family[t->first_of[k]];
    for (int j = t->first_of[k] + 1; j < t->first_of[k + 1]; j++) {
        int i = t->by_family[j];
        if (css_weight_distance(weight, t->faces[i].weight) < css_weight_distance(weight, t->faces[best].weight)) {
            best = i;
        }
    }
    return best;
}

static int face_for(const umber_text *t, int family, int weight) {
    int k = named_at(t, family);
    return k < t->named_count && t->named[k] == family ? face_of_named(t, k, weight) : -1;
}

static int line_face(const umber_text *t, uint32_t family, int weight) {
    int fi = family < (uint32_t)t->family_count ? face_for(t, (int)family, weight) : -1;
    return fi >= 0 ? fi : face_for(t, 0, weight);
}

static void run_gen_reset(run_gen *g, uint64_t *evictions) {
    *evictions += g->run_count;
    memset(g->runs, 0, (size_t)g->slot_count * sizeof *g->runs);
    g->run_count = 0;
    g->pool_used = 0;
    g->key_used = 0;
}

static bool run_gen_fits(const run_gen *g, uint32_t glyphs, uint32_t key_len) {
    return g->run_count < g->slot_count / 2u && glyphs <= g->pool_budget && g->pool_used <= g->pool_budget - glyphs &&
           key_len <= g->key_budget && g->key_used <= g->key_budget - key_len;
}

static bool run_gen_ensure_storage(run_gen *g, uint32_t glyphs, uint32_t key_len) {
    uint32_t pool_needed = 0;
    uint32_t keys_needed = 0;
    if (!umber_base_add_u32(g->pool_used, glyphs, &pool_needed) ||
        !umber_base_add_u32(g->key_used, key_len, &keys_needed)) {
        return false;
    }
    if (pool_needed > g->pool_capacity) {
        uint32_t cap_max = pool_needed > g->pool_budget ? pool_needed : g->pool_budget;
        uint32_t init = cap_max < 4096u ? cap_max : 4096u;
        uint32_t next = 0;
        size_t bytes = 0;
        if (!umber_base_grow_cap_u32(g->pool_capacity, pool_needed, init, cap_max, &next) ||
            !umber_base_mul_size((size_t)next, sizeof *g->pool, &bytes)) {
            return false;
        }
        run_glyph *grown = realloc(g->pool, bytes);
        if (grown == NULL) {
            return false;
        }
        g->pool = grown;
        g->pool_capacity = next;
    }
    if (keys_needed > g->key_capacity) {
        uint32_t cap_max = keys_needed > g->key_budget ? keys_needed : g->key_budget;
        uint32_t init = cap_max < 4096u ? cap_max : 4096u;
        uint32_t next = 0;
        if (!umber_base_grow_cap_u32(g->key_capacity, keys_needed, init, cap_max, &next)) {
            return false;
        }
        char *grown = realloc(g->keys, (size_t)next);
        if (grown == NULL) {
            return false;
        }
        g->keys = grown;
        g->key_capacity = next;
    }
    return true;
}

void umber_text_begin(umber_text *t, bool reset_counters) {
    t->frame++;
    t->placing_frame = true;
    if (reset_counters) {
        t->hits = 0;
        t->misses = 0;
        t->evictions = 0;
        t->shaped = 0;
        t->run_hits = 0;
        t->shaped_glyphs = 0;
    }
}

void umber_text_end(umber_text *t) {
    t->placing_frame = false;
    if (t->frame_full) {
        t->error[0] = '\0';
        t->frame_full = false;
    }
}

static void frame_full(umber_text *t, const char *message) {
    snprintf(t->error, sizeof t->error, "%s", message);
    t->frame_full = t->placing_frame;
}

void umber_text_set_continuous(umber_text *t, bool continuous) {
    if (t != NULL) {
        t->continuous = continuous;
    }
}

void umber_text_set_quarter(umber_text *t, bool enabled) {
    if (t != NULL) {
        t->quarter = enabled;
    }
}

bool umber_text_get_continuous(const umber_text *t) {
    return t != NULL && t->continuous;
}

typedef struct text_scale {
    int px;
    float size;
    bool smooth;
} text_scale;

static text_scale scale_for(const umber_text *t, float size) {
    if (!t->continuous && size == floorf(size)) {
        return (text_scale){(int)size, size, false};
    }
    int reference = 32;
    if (size > 128) {
        reference = 256;
    } else if (size > 48) {
        reference = 64;
    } else if (size < 8) {
        reference = 8;
    }
    return (text_scale){reference, size, true};
}

static float display_scale(text_scale scale, const sized *s) {
    if (!scale.smooth) {
        return 1;
    }
    float reference = s->strike_px > 0 ? s->strike_px : (float)scale.px;
    return scale.size / reference;
}

static bool configure_sized_face(umber_text *t, sized *s, const face *f, int px, const char *what) {
    if (f->scalable) {
        if (freetype_failed(t, FT_Set_Pixel_Sizes(s->ft, 0, (FT_UInt)px), what)) {
            return false;
        }
        if (s->smooth && s->ft->units_per_EM > 0) {
            s->unscaled_metrics = true;
            double fu = (double)px / (double)s->ft->units_per_EM;
            s->ascent = (float)((double)s->ft->ascender * fu);
            s->height = (float)((double)(s->ft->ascender - s->ft->descender) * fu);
            return true;
        }
        FT_Size_Metrics *m = &s->ft->size->metrics;
        FT_Pos ascent = FT_MulFix(s->ft->ascender, m->y_scale);
        FT_Pos height = FT_MulFix(s->ft->ascender - s->ft->descender, m->y_scale);
        s->ascent = s->smooth ? ascent / 64.0f : (float)((ascent + 63) >> 6);
        s->height = s->smooth ? height / 64.0f : (float)((height + 63) >> 6);
        return true;
    }
    int best = 0;
    for (int i = 1; i < s->ft->num_fixed_sizes; i++) {
        if (abs(s->ft->available_sizes[i].height - px) < abs(s->ft->available_sizes[best].height - px)) {
            best = i;
        }
    }
    if (s->ft->num_fixed_sizes < 1 || freetype_failed(t, FT_Select_Size(s->ft, best), what)) {
        if (t->error[0] == '\0') {
            snprintf(t->error, sizeof t->error, "%s: the face has neither outlines nor sizes", what);
        }
        return false;
    }
    s->strike_px = s->ft->available_sizes[best].y_ppem / 64.0f;
    if (s->strike_px <= 0) {
        s->strike_px = (float)s->ft->available_sizes[best].height;
    }
    s->ascent = (int)((s->ft->size->metrics.ascender + 63) >> 6);
    s->height = (int)((s->ft->size->metrics.ascender - s->ft->size->metrics.descender + 63) >> 6);
    return true;
}

static hb_position_t unscaled_ft_h_advance(hb_font_t *font, void *font_data, hb_codepoint_t gid, void *user_data) {
    (void)font;
    (void)user_data;
    FT_Face ft = (FT_Face)font_data;
    FT_Fixed adv = 0;
    if (FT_Get_Advance(ft, gid, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP, &adv) != 0) {
        return 0;
    }
    int64_t scaled = (int64_t)adv * 64;
    if (scaled > INT32_MAX) {
        return INT32_MAX;
    }
    if (scaled < INT32_MIN) {
        return INT32_MIN;
    }
    return (hb_position_t)scaled;
}

static void unscaled_ft_h_advances(hb_font_t *font, void *font_data, unsigned int count,
                                   const hb_codepoint_t *first_glyph, unsigned int glyph_stride,
                                   hb_position_t *first_advance, unsigned int advance_stride, void *user_data) {
    for (unsigned int i = 0; i < count; i++) {
        const hb_codepoint_t *g = (const hb_codepoint_t *)((const char *)first_glyph + (size_t)i * glyph_stride);
        hb_position_t *a = (hb_position_t *)((char *)first_advance + (size_t)i * advance_stride);
        *a = unscaled_ft_h_advance(font, font_data, *g, user_data);
    }
}

static hb_position_t unscaled_ft_h_kerning(hb_font_t *font, void *font_data, hb_codepoint_t first,
                                           hb_codepoint_t second, void *user_data) {
    (void)font;
    (void)user_data;
    FT_Face ft = (FT_Face)font_data;
    FT_Vector kern = {0, 0};
    if (FT_Get_Kerning(ft, first, second, FT_KERNING_UNSCALED, &kern) != 0) {
        return 0;
    }
    int64_t scaled = (int64_t)kern.x * 64;
    if (scaled > INT32_MAX) {
        return INT32_MAX;
    }
    if (scaled < INT32_MIN) {
        return INT32_MIN;
    }
    return (hb_position_t)scaled;
}

static hb_font_funcs_t *unscaled_ft_funcs_of(umber_text *t) {
    if (t->unscaled_ft_funcs != NULL) {
        return t->unscaled_ft_funcs;
    }
    hb_font_funcs_t *funcs = hb_font_funcs_create();
    if (funcs == hb_font_funcs_get_empty()) {
        return NULL;
    }
    hb_font_funcs_set_glyph_h_advance_func(funcs, unscaled_ft_h_advance, NULL, NULL);
    hb_font_funcs_set_glyph_h_advances_func(funcs, unscaled_ft_h_advances, NULL, NULL);
    hb_font_funcs_set_glyph_h_kerning_func(funcs, unscaled_ft_h_kerning, NULL, NULL);
    hb_font_funcs_make_immutable(funcs);
    t->unscaled_ft_funcs = funcs;
    return funcs;
}

static bool init_sized_harfbuzz(umber_text *t, sized *s, const face *f, int px, bool smooth, bool embolden,
                                const char *what) {
    if (s->unscaled_metrics) {
        s->bold_advance = embolden ? 0.1f * (float)px : 0.0f;
        s->bold = embolden ? (int)lroundf(s->bold_advance) : 0;
    } else {
        s->bold = embolden ? s->ft->size->metrics.y_ppem / 10 : 0;
        s->bold_advance = (float)s->bold;
    }
    s->hb = hb_ft_font_create_referenced(s->ft);
    if (s->hb == hb_font_get_empty()) {
        if (t->error[0] == '\0') {
            snprintf(t->error, sizeof t->error, "%s: no memory for its HarfBuzz font", what);
        }
        return false;
    }
    s->flags = smooth && f->scalable ? FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP : FT_LOAD_TARGET_LIGHT;
    if (f->colour) {
        s->flags = (s->flags & ~FT_LOAD_NO_BITMAP) | FT_LOAD_COLOR;
    }
    if (s->unscaled_metrics && FT_IS_SFNT(s->ft)) {
        hb_ot_font_set_funcs(s->hb);
        int scale_u = (int)s->ft->units_per_EM * 64;
        hb_font_set_scale(s->hb, scale_u, scale_u);
        s->hb_to_px = (float)((double)px / (double)scale_u);
    } else if (s->unscaled_metrics) {
        hb_font_funcs_t *funcs = unscaled_ft_funcs_of(t);
        if (funcs == NULL) {
            if (t->error[0] == '\0') {
                snprintf(t->error, sizeof t->error, "%s: no memory for unscaled HarfBuzz font funcs", what);
            }
            return false;
        }
        hb_font_t *sub = hb_font_create_sub_font(s->hb);
        hb_font_destroy(s->hb);
        s->hb = sub;
        if (s->hb == hb_font_get_empty()) {
            if (t->error[0] == '\0') {
                snprintf(t->error, sizeof t->error, "%s: no memory for unscaled HarfBuzz sub-font", what);
            }
            return false;
        }
        hb_font_set_funcs(s->hb, funcs, s->ft, NULL);
        int scale_u = (int)s->ft->units_per_EM * 64;
        hb_font_set_scale(s->hb, scale_u, scale_u);
        s->hb_to_px = (float)((double)px / (double)scale_u);
    } else {
        s->hb_to_px = 1.0f / 64.0f;
        hb_ft_font_set_load_flags(s->hb, s->flags);
    }
    return true;
}

static sized *sized_for(umber_text *t, int fi, int px, int weight, bool smooth) {
    face *f = &t->faces[fi];
    bool embolden = weight >= BOLD && f->weight < BOLD;
    bool quarter = t->quarter && !smooth;
    int main_face = f->family > 0 && !f->scalable ? face_for(t, 0, weight) : -1;
    int at = -1;
    if (t->last_sized >= 0 && t->last_sized < t->sized_count) {
        sized *s = &t->sized[t->last_sized];
        if (s->face == fi && s->px == px && s->embolden == embolden && s->smooth == smooth &&
            s->line_face == main_face && s->quarter == quarter) {
            s->used = ++t->clock;
            if (t->placing_frame && !t->measuring) {
                s->frame = t->frame;
            }
            return s;
        }
    }
    for (int i = 0; i < t->sized_count; i++) {
        sized *s = &t->sized[i];
        if (s->face == fi && s->px == px && s->embolden == embolden && s->smooth == smooth &&
            s->line_face == main_face && s->quarter == quarter) {
            s->used = ++t->clock;
            if (t->placing_frame && !t->measuring) {
                s->frame = t->frame;
            }
            t->last_sized = i;
            return s;
        }
    }
    float line_height = 0;
    if (main_face >= 0) {
        sized *line = sized_for(t, main_face, px, weight, smooth);
        if (line == NULL) {
            return NULL;
        }
        line_height = line->height;
    }
    if (t->sized_count < MAX_SIZED) {
        at = t->sized_count;
    } else {
        for (int i = 0; i < MAX_SIZED; i++) {
            if ((!t->placing_frame || t->sized[i].frame != t->frame) &&
                (at < 0 || t->sized[i].used < t->sized[at].used)) {
                at = i;
            }
        }
        if (at < 0) {
            frame_full(t, "the frame needs more than 256 sized text faces");
            return NULL;
        }
    }
    sized opened = {
        .face = fi,
        .px = px,
        .raster_scale = 1,
        .embolden = embolden,
        .smooth = smooth,
        .line_face = main_face,
        .quarter = quarter,
    };
    sized *s = &opened;
    char what[160];
    snprintf(what, sizeof what, "face %d (%.100s) at %d pixels", fi, f->path != NULL ? f->path : "bytes", px);
    FT_Error e = f->data != NULL ? FT_New_Memory_Face(t->ft, f->data, (FT_Long)f->size, f->index, &s->ft)
                                 : FT_New_Face(t->ft, f->path, f->index, &s->ft);
    if (freetype_failed(t, e, what)) {
        return NULL;
    }
    if (!configure_sized_face(t, s, f, px, what) || !init_sized_harfbuzz(t, s, f, px, smooth, embolden, what)) {
        FT_Done_Face(s->ft);
        return NULL;
    }
    if (line_height > 0 && s->height > 2 * line_height) {
        s->raster_scale = line_height / s->height;
    }
    s->phased = quarter && f->scalable && !f->colour && s->raster_scale == 1;
    s->serial = ++t->serial;
    s->used = ++t->clock;
    s->frame = t->placing_frame && !t->measuring ? t->frame : 0;
    if (at == t->sized_count) {
        t->sized_count++;
    } else {
        hb_font_destroy(t->sized[at].hb);
        FT_Done_Face(t->sized[at].ft);
    }
    t->sized[at] = opened;
    return &t->sized[at];
}

static uint32_t step_utf8(const char **p, const char *end) {
    uint32_t cp = 0xFFFDu;
    size_t n = umber_base_utf8_decode(*p, (size_t)(end - *p), &cp);
    *p += n;
    return cp;
}

static bool holds(const umber_text *t, int family, uint32_t cp, int weight) {
    int i = face_for(t, family, weight);
    return i >= 0 && FT_Get_Char_Index(t->faces[i].base, cp) != 0;
}

/* Resolves CP's family: selector-matched face first, then FIRST, BEFORE, and later faces in group. */
static int family_for(const umber_text *t, uint32_t cp, uint32_t first, int before, int weight, uint32_t selector) {
    if (first > (uint32_t)INT_MAX) {
        return -1;
    }
    int k = named_at(t, (int)first);
    if (k == t->named_count || t->named[k] != (int)first) {
        return (int)first;
    }
    int group = t->faces[face_of_named(t, k, weight)].group;
    if (selector == 0xFE0Fu || selector == 0xFE0Eu) {
        bool want_colour = selector == 0xFE0Fu;
        for (int j = k; j < t->named_count; j++) {
            int i = face_of_named(t, j, weight);
            if (t->faces[i].group == group && t->faces[i].colour == want_colour &&
                FT_Get_Char_Index(t->faces[i].base, cp) != 0) {
                return t->named[j];
            }
        }
    }
    if (holds(t, (int)first, cp, weight)) {
        return (int)first;
    }
    if (before >= 0 && holds(t, before, cp, weight)) {
        return before;
    }
    for (int j = k + 1; j < t->named_count; j++) {
        int i = face_of_named(t, j, weight);
        if (t->faces[i].group == group && FT_Get_Char_Index(t->faces[i].base, cp) != 0) {
            return t->named[j];
        }
    }
    return (int)first;
}

typedef struct run {
    int family;
    hb_script_t script;
    const char *chars;
    uint32_t length;
} run;

static bool shared_script(hb_script_t script) {
    return script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED || script == HB_SCRIPT_UNKNOWN;
}

static bool is_combining_mark(hb_unicode_funcs_t *unicode, uint32_t cp) {
    hb_unicode_general_category_t cat = hb_unicode_general_category(unicode, cp);
    return cat == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK || cat == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
           cat == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK;
}

/* Marks, modifiers, and ZWJ continuations stay on the preceding cluster's face to preserve GPOS/GSUB. */
static bool attaches_to_previous(hb_unicode_funcs_t *unicode, uint32_t cp, hb_script_t script, uint32_t prev_cp) {
    if (script == HB_SCRIPT_INHERITED || prev_cp == 0x200Du) {
        return true;
    }
    if ((cp >= 0x1F3FBu && cp <= 0x1F3FFu) || (cp >= 0xE0020u && cp <= 0xE007Fu)) {
        return true;
    }
    return is_combining_mark(unicode, cp);
}

/* Latin, Greek and Cyrillic share HarfBuzz's default LTR shaper so they stay in one run. */
static bool same_shaping(hb_script_t script, hb_script_t script2) {
    bool alphabet = script == HB_SCRIPT_LATIN || script == HB_SCRIPT_GREEK || script == HB_SCRIPT_CYRILLIC;
    bool alphabet2 = script2 == HB_SCRIPT_LATIN || script2 == HB_SCRIPT_GREEK || script2 == HB_SCRIPT_CYRILLIC;
    return script == script2 || (alphabet && alphabet2);
}

static int runs_of(umber_text *t, const char *text, uint32_t length, uint32_t first, int weight) {
    hb_unicode_funcs_t *unicode = hb_unicode_funcs_get_default();
    run *out = t->split;
    int n = 0;
    const char *p = text;
    const char *end = text + length;
    uint32_t prev_cp = 0;
    while (p < end) {
        const char *start = p;
        uint32_t cp = step_utf8(&p, end);
        const char *next = p;
        uint32_t selector = p < end ? step_utf8(&next, end) : 0;
        hb_script_t script = hb_unicode_script(unicode, cp);
        int before = n > 0 ? out[n - 1].family : -1;
        int family;
        if (before >= 0 && (cp == 0x200Cu || cp == 0x200Du)) {
            family = before;
        } else if (before >= 0 && selector != 0xFE0Fu && attaches_to_previous(unicode, cp, script, prev_cp) &&
                   holds(t, before, cp, weight)) {
            family = before;
        } else {
            family = family_for(t, cp, first, before, weight, selector);
        }
        if (selector == 0xFE0Fu || selector == 0xFE0Eu) {
            p = next;
            prev_cp = selector;
        } else {
            prev_cp = cp;
        }
        run *last = n > 0 ? &out[n - 1] : NULL;
        bool joins = last != NULL && last->family == family &&
                     (shared_script(script) || last->script == HB_SCRIPT_INVALID || same_shaping(last->script, script));
        if (joins) {
            last->length += (uint32_t)(p - start);
            if (last->script == HB_SCRIPT_INVALID && !shared_script(script)) {
                last->script = script;
            }
            continue;
        }
        if (n == t->split_capacity) {
            uint32_t more_u32 = 0;
            size_t bytes = 0;
            bool ok = n < INT_MAX &&
                      umber_base_grow_cap_u32((uint32_t)t->split_capacity, (uint32_t)n + 1u, 64u, (uint32_t)INT_MAX,
                                              &more_u32) &&
                      umber_base_mul_size((size_t)more_u32, sizeof *t->split, &bytes);
            int more = ok ? (int)more_u32 : INT_MAX;
            run *grown = ok ? realloc(t->split, bytes) : NULL;
            if (grown == NULL) {
                snprintf(t->error, sizeof t->error, "no memory for a text's %d runs", more);
                return -1;
            }
            t->split = grown;
            out = grown;
            t->split_capacity = more;
        }
        out[n++] = (run){family, shared_script(script) ? HB_SCRIPT_INVALID : script, start, (uint32_t)(p - start)};
    }
    return n;
}

static float layout_scale(const sized *s) {
    return s->smooth ? 1 : s->raster_scale;
}

static inline float fast_floor_f32(float v) {
    if (v >= -2147483520.0f && v <= 2147483520.0f) {
        int iv = (int)v;
        return (float)(iv - (v < (float)iv));
    }
    return floorf(v);
}

typedef struct glyph_position {
    float x;
    uint8_t phase;
} glyph_position;

/* The prefix and HarfBuzz offsets participate before rounding, including for negative bearings. */
static inline glyph_position position_of(const sized *s, const run_glyph *rg, float x) {
    if (s->smooth) {
        return (glyph_position){x, 0};
    }
    float base = fast_floor_f32(x);
    if (!s->quarter || !isfinite(base)) {
        return (glyph_position){base, 0};
    }
    int n = s->phased && !rg->bitmap_only ? 4 : 1;
    int index = (int)((x - base) * n + 0.5f);
    if (index == n) {
        return (glyph_position){base + 1.0f, 0};
    }
    return (glyph_position){base, (uint8_t)(index * (64 / n))};
}

static bool render_slot(umber_text *t, FT_GlyphSlot slot, uint8_t phase) {
    if (phase && slot->format == FT_GLYPH_FORMAT_OUTLINE) {
        FT_Outline_Translate(&slot->outline, phase, 0);
    }
    return !freetype_failed(t, FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL), "rendering a glyph");
}

static bool ink_of(umber_text *t, const sized *s, uint32_t id, uint8_t phase, run_glyph *g) {
    g->ink_phase = phase;
    uint64_t h = (s->serial * GOLDEN_64) ^ ((uint64_t)id * 1099511628211ULL);
    h ^= (uint64_t)phase * GOLDEN_64;
    h ^= h >> 33;
    uint32_t set = (uint32_t)h & (INK_CACHE_SETS - 1u);
    glyph_ink *ways = t->ink_cache[set];
    for (int w = 0; w < INK_CACHE_WAYS; w++) {
        if (ways[w].serial == s->serial && ways[w].glyph_id == id && ways[w].phase == phase) {
            g->bitmap_only = ways[w].bitmap_only;
            g->left = ways[w].left;
            g->width = ways[w].width;
            g->top = ways[w].top;
            g->height = ways[w].height;
            return true;
        }
    }
    float left = 0.0f;
    float width = 0.0f;
    float top_s = 0.0f;
    float height_s = 0.0f;
    if (s->unscaled_metrics) {
        if (freetype_failed(t, FT_Load_Glyph(s->ft, id, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP),
                            "loading a glyph to measure it")) {
            return false;
        }
        const FT_Glyph_Metrics *gm = &s->ft->glyph->metrics;
        double fu = (double)s->px / (double)s->ft->units_per_EM;
        left = (float)((double)gm->horiBearingX * fu);
        width = gm->width > 0 ? (float)((double)gm->width * fu) + s->bold_advance : 0.0f;
        top_s = (float)((double)gm->horiBearingY * fu);
        height_s = (float)((double)gm->height * fu);
    } else {
        if (freetype_failed(t, FT_Load_Glyph(s->ft, id, s->flags), "loading a glyph to measure it")) {
            return false;
        }
        FT_GlyphSlot slot = s->ft->glyph;
        if (s->quarter) {
            g->bitmap_only = s->phased && slot->format != FT_GLYPH_FORMAT_OUTLINE;
            if (!render_slot(t, slot, phase)) {
                return false;
            }
        }
        FT_Pos l = slot->bitmap_left;
        FT_Pos w = slot->bitmap.width;
        FT_Pos top = slot->bitmap_top;
        FT_Pos h_px = slot->bitmap.rows;
        if (!s->quarter && l == 0 && w == 0 && top == 0 && h_px == 0) {
            l = (FT_Pos)floor((double)slot->metrics.horiBearingX / 64.0);
            FT_Pos right = (FT_Pos)ceil((double)(slot->metrics.horiBearingX + slot->metrics.width) / 64.0);
            w = right > l ? right - l : 0;
            top = (FT_Pos)ceil((double)slot->metrics.horiBearingY / 64.0);
            h_px = slot->metrics.height > 0 ? (FT_Pos)ceil((double)slot->metrics.height / 64.0) + 1 : 0;
        }
        float ratio = layout_scale(s);
        left = roundf((float)l * ratio);
        bool smear = !s->quarter || (w > 0 && slot->bitmap.pixel_mode != FT_PIXEL_MODE_BGRA);
        width = roundf((float)w * ratio) + (smear ? (float)s->bold : 0.0f);
        top_s = roundf((float)top * ratio);
        height_s = roundf((float)h_px * ratio);
    }
    if (!(left >= INT16_MIN && left <= INT16_MAX && width >= INT16_MIN && width <= INT16_MAX && top_s >= INT16_MIN &&
          top_s <= INT16_MAX && height_s >= 0.0f && height_s <= INT16_MAX)) {
        snprintf(t->error, sizeof t->error, "glyph ink exceeds the supported range");
        return false;
    }
    g->left = left;
    g->width = width;
    g->top = top_s;
    g->height = height_s;
    int slot_way = -1;
    for (int i = 0; i < INK_CACHE_WAYS; i++) {
        if (ways[i].serial == 0) {
            slot_way = i;
            break;
        }
    }
    if (slot_way < 0) {
        slot_way = t->ink_victim[set] & (INK_CACHE_WAYS - 1u);
        t->ink_victim[set] = (uint8_t)(slot_way + 1);
    }
    ways[slot_way] = (glyph_ink){
        .serial = s->serial,
        .glyph_id = id,
        .phase = phase,
        .bitmap_only = g->bitmap_only,
        .left = g->left,
        .width = g->width,
        .top = g->top,
        .height = g->height,
    };
    return true;
}

typedef struct extent {
    double left;
    double right;
} extent;

static bool reach_values(extent *e, double pen, double left, double width) {
    double from = pen + left;
    double to = from + width;
    double low = from < e->left ? from : e->left;
    double high = to > e->right ? to : e->right;
    if (!(from >= -INT_MAX && to <= INT_MAX && to >= INT_MIN && from <= INT_MAX) || high - low > INT_MAX) {
        return false;
    }
    e->left = low;
    e->right = high;
    return true;
}

static bool reach(umber_text *t, extent *e, double pen, double left, double width) {
    if (!reach_values(e, pen, left, width)) {
        snprintf(t->error, sizeof t->error, "text extent exceeds the supported pixel range");
        return false;
    }
    return true;
}

static uint64_t hash_run(const char *chars, uint32_t length, uint64_t serial) {
    uint64_t h = 1469598103934665603ULL ^ serial * GOLDEN_64;
    for (uint32_t i = 0; i < length; i++) {
        h = (h ^ (uint8_t)chars[i]) * 1099511628211ULL;
    }
#ifdef UMBER_TEST_RUN_HASH
    h = umber_test_run_hash(h);
#endif
    return h == 0 ? 1 : h;
}

static shaped *find_run_in_gen(run_gen *g, uint64_t h, uint64_t serial, const char *chars, uint32_t length,
                               uint32_t *slot_out) {
    uint32_t mask = g->slot_count - 1u;
    uint32_t i = (uint32_t)h & mask;
    for (;; i = (i + 1u) & mask) {
        if (g->runs[i].hash == 0) {
            break;
        }
        shaped *cached = &g->runs[i];
        if (cached->hash == h && cached->serial == serial && cached->key_length == length &&
            (length == 0 || memcmp(g->keys + cached->key_offset, chars, length) == 0)) {
            return cached;
        }
    }
    if (slot_out != NULL) {
        *slot_out = i;
    }
    return NULL;
}

static shaped_ref rotate_hot_preserving(umber_text *t, run_gen *prev, const shaped *src) {
    shaped saved = *src;
    if (saved.key_length > 0 && saved.key_offset > 0) {
        memmove(prev->keys, prev->keys + saved.key_offset, saved.key_length);
    }
    if (saved.count > 0 && saved.first > 0) {
        memmove(prev->pool, prev->pool + saved.first, (size_t)saved.count * sizeof *prev->pool);
    }
    t->stats.run_evictions += prev->run_count > 0 ? prev->run_count - 1u : 0u;
    t->stats.run_hot_rotations++;
    memset(prev->runs, 0, (size_t)prev->slot_count * sizeof *prev->runs);
    saved.key_offset = 0;
    saved.first = 0;
    uint32_t slot = (uint32_t)saved.hash & (prev->slot_count - 1u);
    prev->runs[slot] = saved;
    prev->run_count = 1u;
    prev->key_used = saved.key_length;
    prev->pool_used = saved.count;
    t->hot_active = 1 - t->hot_active;
    t->stats.run_promotions++;
    return (shaped_ref){prev, &prev->runs[slot]};
}

static shaped_ref promote_run(umber_text *t, run_gen *src_gen, shaped *src) {
    if (src->count > RUN_HOT_GLYPHS || src->key_length > RUN_HOT_KEY_BYTES) {
        return (shaped_ref){src_gen, src};
    }
    run_gen *dst = &t->run_hot[t->hot_active];
    run_gen *prev = &t->run_hot[1 - t->hot_active];
    if (!run_gen_fits(dst, src->count, src->key_length)) {
        if (src_gen == prev) {
            return rotate_hot_preserving(t, prev, src);
        }
        run_gen_reset(prev, &t->stats.run_evictions);
        t->stats.run_hot_rotations++;
        t->hot_active = 1 - t->hot_active;
        dst = prev;
    }
    if (!run_gen_ensure_storage(dst, src->count, src->key_length)) {
        return (shaped_ref){src_gen, src};
    }
    uint32_t mask = dst->slot_count - 1u;
    uint32_t slot = (uint32_t)src->hash & mask;
    while (dst->runs[slot].hash != 0) {
        slot = (slot + 1u) & mask;
    }
    if (src->key_length > 0) {
        memcpy(dst->keys + dst->key_used, src_gen->keys + src->key_offset, src->key_length);
    }
    if (src->count > 0) {
        memcpy(dst->pool + dst->pool_used, src_gen->pool + src->first, (size_t)src->count * sizeof *dst->pool);
    }
    shaped copy = *src;
    copy.key_offset = dst->key_used;
    copy.first = dst->pool_used;
    dst->runs[slot] = copy;
    dst->key_used += copy.key_length;
    dst->pool_used += copy.count;
    dst->run_count++;
    t->stats.run_promotions++;
    return (shaped_ref){dst, &dst->runs[slot]};
}

static shaped_ref find_shaped(umber_text *t, uint64_t serial, const char *chars, uint32_t length, bool promote,
                              uint64_t *hash_out, uint32_t *slot_out) {
    uint64_t h = hash_run(chars, length, serial);
    run_gen *hot = &t->run_hot[t->hot_active];
    shaped *hit = find_run_in_gen(hot, h, serial, chars, length, NULL);
    if (hit != NULL) {
        return (shaped_ref){hot, hit};
    }
    run_gen *prev = &t->run_hot[1 - t->hot_active];
    hit = find_run_in_gen(prev, h, serial, chars, length, NULL);
    if (hit != NULL) {
        return promote ? promote_run(t, prev, hit) : (shaped_ref){prev, hit};
    }
    run_gen *nursery = &t->run_nursery;
    hit = find_run_in_gen(nursery, h, serial, chars, length, slot_out);
    if (hit != NULL) {
        return promote ? promote_run(t, nursery, hit) : (shaped_ref){nursery, hit};
    }
    if (hash_out != NULL) {
        *hash_out = h;
    }
    return (shaped_ref){NULL, NULL};
}

static shaped_ref find_whole_shaped(umber_text *t, uint64_t serial, const char *chars, uint32_t length, uint32_t family,
                                    int weight) {
    shaped_ref cached = find_shaped(t, serial, chars, length, false, NULL, NULL);
    if (cached.entry == NULL || !cached.entry->whole_valid || cached.entry->whole_family != family ||
        cached.entry->whole_weight != weight) {
        return (shaped_ref){NULL, NULL};
    }
    if (cached.gen != &t->run_hot[t->hot_active]) {
        cached = promote_run(t, cached.gen, cached.entry);
    }
    if (t->measuring) {
        t->measure_hits++;
    } else {
        t->run_hits++;
    }
    return cached;
}

static void update_run_bounds(const run_glyph *rg, unsigned g, float *min_x, float *max_x, float *min_y, float *max_y,
                              bool *xb_ok) {
    float y_top = rg->y - (float)rg->top;
    float y_bot = y_top + (float)rg->height;
    if (g == 0 || y_top < *min_y) {
        *min_y = y_top;
    }
    if (g == 0 || y_bot > *max_y) {
        *max_y = y_bot;
    }
    if (*xb_ok) {
        float x_left = rg->x + (float)rg->left;
        float x_right = x_left + (float)rg->width;
        if (!isfinite(x_left) || !isfinite(x_right)) {
            *xb_ok = false;
        } else {
            if (g == 0 || x_left < *min_x) {
                *min_x = x_left;
            }
            if (g == 0 || x_right > *max_x) {
                *max_x = x_right;
            }
        }
    }
}

static inline float glyph_x_advance(const sized *s, hb_position_t x_advance) {
    return (float)x_advance * s->hb_to_px + (x_advance != 0 ? s->bold_advance : 0.0f);
}

static bool shape_hb_run(umber_text *t, sized *s, const run *r, hb_direction_t *dir_out, unsigned *count_out,
                         const hb_glyph_info_t **info_out, const hb_glyph_position_t **pos_out) {
    hb_buffer_clear_contents(t->buffer);
    hb_buffer_add_utf8(t->buffer, r->chars, (int)r->length, 0, (int)r->length);
    /* explicit script and direction with no language keeps shaping locale-independent */
    hb_direction_t direction = hb_script_get_horizontal_direction(r->script);
    if (direction == HB_DIRECTION_INVALID) {
        direction = HB_DIRECTION_LTR;
    }
    hb_buffer_set_script(t->buffer, r->script);
    hb_buffer_set_direction(t->buffer, direction);
    if (!hb_shape_full(s->hb, t->buffer, NULL, 0, NULL)) {
        snprintf(t->error, sizeof t->error, "HarfBuzz could not shape a run");
        return false;
    }
    unsigned n = 0;
    const hb_glyph_info_t *info = hb_buffer_get_glyph_infos(t->buffer, &n);
    const hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(t->buffer, NULL);
    if (!hb_buffer_allocation_successful(t->buffer) || (n > 0 && pos == NULL)) {
        snprintf(t->error, sizeof t->error, "shaping a run: no memory");
        return false;
    }
    if (dir_out != NULL) {
        *dir_out = direction;
    }
    *count_out = n;
    *info_out = info;
    *pos_out = pos;
    return true;
}

static shaped_ref shape(umber_text *t, sized *s, const run *r) {
    uint64_t h = 0;
    uint32_t slot = 0;
    shaped_ref cached = find_shaped(t, s->serial, r->chars, r->length, true, &h, &slot);
    if (cached.entry != NULL) {
        if (t->measuring) {
            t->measure_hits++;
        } else {
            t->run_hits++;
        }
        return cached;
    }
    unsigned n = 0;
    const hb_glyph_info_t *info = NULL;
    const hb_glyph_position_t *pos = NULL;
    if (!shape_hb_run(t, s, r, NULL, &n, &info, &pos)) {
        return (shaped_ref){NULL, NULL};
    }
    run_gen *gen = &t->run_nursery;
    if (!run_gen_fits(gen, n, r->length) && gen->run_count > 0) {
        run_gen_reset(gen, &t->stats.run_evictions);
        t->stats.run_nursery_resets++;
        slot = (uint32_t)h & (gen->slot_count - 1u);
    }
    if (!run_gen_ensure_storage(gen, n, r->length)) {
        snprintf(t->error, sizeof t->error, "no memory for a run of %u glyphs", n);
        return (shaped_ref){NULL, NULL};
    }
    shaped *k = &gen->runs[slot];
    float ratio = layout_scale(s);
    float pen = 0;
    extent re = {0, 0};
    bool re_ok = !s->smooth;
    bool xb_ok = n > 0;
    float min_x = 0, max_x = 0, min_y = 0, max_y = 0;
    for (unsigned g = 0; g < n; g++) {
        run_glyph *rg = &gen->pool[gen->pool_used + g];
        *rg = (run_glyph){
            .id = info[g].codepoint,
            .x = (pen + (float)pos[g].x_offset * s->hb_to_px) * ratio,
            .y = -((float)pos[g].y_offset * s->hb_to_px) * ratio,
        };
        glyph_position pos_x = position_of(s, rg, rg->x);
        if (!ink_of(t, s, rg->id, pos_x.phase, rg)) {
            return (shaped_ref){NULL, NULL};
        }
        update_run_bounds(rg, g, &min_x, &max_x, &min_y, &max_y, &xb_ok);
        if (rg->bitmap_only) {
            pos_x = position_of(s, rg, rg->x);
        }
        if (re_ok && !reach_values(&re, pos_x.x, rg->left, rg->width)) {
            re_ok = false;
        }
        pen += glyph_x_advance(s, pos[g].x_advance);
    }
    if (r->length > 0) {
        memcpy(gen->keys + gen->key_used, r->chars, r->length);
    }
    *k = (shaped){
        .hash = h,
        .serial = s->serial,
        .key_offset = gen->key_used,
        .key_length = r->length,
        .first = gen->pool_used,
        .count = n,
        .advance = pen * ratio,
        .extent_left = re_ok ? re.left : 0,
        .extent_right = re_ok ? re.right : 0,
        .extent_ratio = re_ok ? 1.0f : 0.0f,
        .min_x = min_x,
        .max_x = max_x,
        .min_y = min_y,
        .max_y = max_y,
        .extent_valid = re_ok,
        .x_bounds_valid = xb_ok,
    };
    gen->key_used += r->length;
    gen->pool_used += n;
    gen->run_count++;
    if (t->measuring) {
        t->measure_shaped++;
    } else {
        t->shaped++;
        t->shaped_glyphs += n;
    }
    return (shaped_ref){gen, k};
}

static int64_t dirty_area(const int32_t r[4]) {
    return (int64_t)(r[2] - r[0]) * (int64_t)(r[3] - r[1]);
}

static bool dirty_overlap(const int32_t a[4], const int32_t b[4]) {
    return a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3];
}

static void dirty_union(const int32_t a[4], const int32_t b[4], int32_t out[4]) {
    out[0] = a[0] < b[0] ? a[0] : b[0];
    out[1] = a[1] < b[1] ? a[1] : b[1];
    out[2] = a[2] > b[2] ? a[2] : b[2];
    out[3] = a[3] > b[3] ? a[3] : b[3];
}

static int64_t dirty_waste(const int32_t a[4], const int32_t b[4], int32_t u[4]) {
    dirty_union(a, b, u);
    return dirty_area(u) - dirty_area(a) - dirty_area(b);
}

static void dirty_compact(umber_text *t) {
    bool merged = true;
    while (merged) {
        merged = false;
        for (uint32_t i = 0; i < t->dirty_count && !merged; i++) {
            for (uint32_t j = i + 1; j < t->dirty_count; j++) {
                int32_t u[4];
                int64_t waste = dirty_waste(t->dirty_rects[i], t->dirty_rects[j], u);
                if (dirty_overlap(t->dirty_rects[i], t->dirty_rects[j]) || waste <= DIRTY_MERGE_OVERHEAD) {
                    memcpy(t->dirty_rects[i], u, sizeof u);
                    t->dirty_count--;
                    if (j < t->dirty_count) {
                        memcpy(t->dirty_rects[j], t->dirty_rects[t->dirty_count], sizeof u);
                    }
                    merged = true;
                    break;
                }
            }
        }
    }
}

static void dirty_evict_merge(umber_text *t, const int32_t r[4]) {
    uint32_t best_i = 0;
    uint32_t best_j = UMBER_ATLAS_DIRTY_MAX;
    int32_t best_u[4];
    int64_t best_waste = INT64_MAX;
    for (uint32_t i = 0; i < t->dirty_count; i++) {
        int32_t u[4];
        int64_t w = dirty_waste(t->dirty_rects[i], r, u);
        if (w < best_waste) {
            best_waste = w;
            best_i = i;
            best_j = UMBER_ATLAS_DIRTY_MAX;
            memcpy(best_u, u, sizeof u);
        }
        for (uint32_t j = i + 1; j < t->dirty_count; j++) {
            w = dirty_waste(t->dirty_rects[i], t->dirty_rects[j], u);
            if (w < best_waste) {
                best_waste = w;
                best_i = i;
                best_j = j;
                memcpy(best_u, u, sizeof u);
            }
        }
    }
    memcpy(t->dirty_rects[best_i], best_u, sizeof best_u);
    if (best_j < t->dirty_count) {
        memcpy(t->dirty_rects[best_j], r, 4 * sizeof *r);
    }
    dirty_compact(t);
}

static void mark(umber_text *t, int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) {
        return;
    }
    int32_t r[4] = {x, y, x + w, y + h};
    int best = -1;
    int32_t best_u[4];
    int64_t best_waste = INT64_MAX;
    for (uint32_t i = 0; i < t->dirty_count; i++) {
        int32_t u[4];
        int64_t waste = dirty_waste(t->dirty_rects[i], r, u);
        if ((dirty_overlap(t->dirty_rects[i], r) || waste <= DIRTY_MERGE_OVERHEAD) && waste < best_waste) {
            best_waste = waste;
            best = (int)i;
            memcpy(best_u, u, sizeof u);
        }
    }
    if (best >= 0) {
        memcpy(t->dirty_rects[best], best_u, sizeof best_u);
        dirty_compact(t);
        return;
    }
    if (t->dirty_count < UMBER_ATLAS_DIRTY_MAX) {
        memcpy(t->dirty_rects[t->dirty_count++], r, sizeof r);
        return;
    }
    dirty_evict_merge(t, r);
}

static uint32_t glyph_slot(uint64_t key, uint8_t phase) {
    key ^= (uint64_t)phase * GOLDEN_64;
    return (uint32_t)((key * GOLDEN_64) >> (64 - GLYPH_SLOT_BITS));
}

static uint32_t find_glyph(const umber_text *t, uint64_t key, uint8_t phase) {
    uint32_t i = glyph_slot(key, phase);
    while (t->glyph_index[i] != GLYPH_SLOT_EMPTY) {
        const glyph_cold *entry = &t->glyph_cold[t->glyph_index[i]];
        if (entry->key == key && entry->phase == phase) {
            break;
        }
        i = (i + 1u) & (GLYPH_SLOTS - 1u);
    }
    return i;
}

static bool ensure_glyph_pool(umber_text *t, uint32_t need) {
    if (need <= t->glyph_capacity) {
        return true;
    }
    uint32_t cap = 0;
    size_t gbytes = 0, cbytes = 0;
    if (!umber_base_grow_cap_u32(t->glyph_capacity, need, 512u, GLYPH_SLOTS / 2u, &cap) ||
        !umber_base_mul_size((size_t)cap, sizeof *t->glyphs, &gbytes) ||
        !umber_base_mul_size((size_t)cap, sizeof *t->glyph_cold, &cbytes)) {
        snprintf(t->error, sizeof t->error, "no memory for the glyph cache");
        return false;
    }
    glyph *ng = realloc(t->glyphs, gbytes);
    if (ng == NULL) {
        snprintf(t->error, sizeof t->error, "no memory for the glyph cache");
        return false;
    }
    t->glyphs = ng;
    glyph_cold *nc = realloc(t->glyph_cold, cbytes);
    if (nc == NULL) {
        snprintf(t->error, sizeof t->error, "no memory for the glyph cache");
        return false;
    }
    t->glyph_cold = nc;
    t->glyph_capacity = cap;
    return true;
}

static void evict_tile(umber_text *t, int index) {
    t->atlas_generation++;
    if (++t->glyph_epoch == 0u) {
        t->glyph_epoch = 1u;
    }
    uint32_t keep = 0;
    for (uint32_t i = 0; i < t->glyph_count; i++) {
        if (t->glyphs[i].tile == (uint8_t)index) {
            t->evictions++;
            continue;
        }
        if (keep != i) {
            t->glyphs[keep] = t->glyphs[i];
            t->glyph_cold[keep] = t->glyph_cold[i];
        }
        keep++;
    }
    t->glyph_count = keep;
    memset(t->glyph_index, 0xFF, GLYPH_SLOTS * sizeof *t->glyph_index);
    const uint32_t mask = GLYPH_SLOTS - 1u;
    for (uint32_t i = 0; i < keep; i++) {
        uint32_t slot = glyph_slot(t->glyph_cold[i].key, t->glyph_cold[i].phase);
        while (t->glyph_index[slot] != GLYPH_SLOT_EMPTY) {
            slot = (slot + 1u) & mask;
        }
        t->glyph_index[slot] = (uint16_t)i;
    }
    tile *a = &t->tiles[index];
    a->shelf_x = 0;
    a->shelf_y = 0;
    a->shelf_h = 0;
    a->packed_since = 0;
}

bool umber_text_retry(umber_text *t) {
    if (t->retry_tile == 0) {
        return false;
    }
    evict_tile(t, t->retry_tile - 1);
    t->retry_tile = 0;
    for (int i = 0; i < TILE_COUNT; i++) {
        t->tiles[i].frame = 0;
    }
    return true;
}

static bool room(tile *a, int w, int h, int *x, int *y) {
    if (w > a->side) {
        return false;
    }
    int sx = a->shelf_x, sy = a->shelf_y, sh = a->shelf_h;
    if (sx + w > a->side) {
        sy += sh;
        sx = 0;
        sh = 0;
    }
    if (sy + h > a->side) {
        return false;
    }
    *x = a->x + sx + PAD;
    *y = a->y + sy + PAD;
    a->shelf_x = sx + w;
    a->shelf_y = sy;
    a->shelf_h = h > sh ? h : sh;
    return true;
}

static int reclaim_tile(umber_text *t, int first, int end, int w, int h) {
    int oldest = -1, retry = -1;
    for (int i = first; i < end; i++) {
        const tile *a = &t->tiles[i];
        if (a->packed_since == 0 || w > a->side || h > a->side) {
            continue;
        }
        if (a->frame != t->frame) {
            if (oldest < 0 || a->used < t->tiles[oldest].used) {
                oldest = i;
            }
        } else if (a->packed_since < t->frame && (retry < 0 || a->used < t->tiles[retry].used)) {
            retry = i;
        }
    }
    if (oldest >= 0) {
        evict_tile(t, oldest);
    } else if (retry >= 0) {
        t->retry_tile = retry + 1;
    }
    return oldest;
}

static int allocate_glyph(umber_text *t, int w, int h, bool colour, int *x, int *y) {
    int end = colour ? TILE_COUNT : LARGE_TILE + 1;
    int limit = t->tiles[end - 1].side;
    if (w > limit || h > limit) {
        frame_full(t, "the frame's glyphs do not fit the atlas regions");
        return -1;
    }
    if (t->glyph_count >= GLYPH_SLOTS / 2 && reclaim_tile(t, 0, TILE_COUNT, 0, 0) < 0) {
        if (t->retry_tile == 0) {
            frame_full(t, "the frame's glyphs exceed the atlas index capacity");
        }
        return -1;
    }

    int first = colour ? COLOUR_TILE : 0;
    for (int i = first; i < end; i++) {
        if (room(&t->tiles[i], w, h, x, y)) {
            return i;
        }
    }
    int index = reclaim_tile(t, first, end, w, h);
    if (index >= 0) {
        room(&t->tiles[index], w, h, x, y);
    } else if (t->retry_tile == 0) {
        frame_full(t, "the frame's glyphs do not fit the atlas regions");
    }
    return index;
}

static uint8_t *atlas_pixel(umber_text *t, int x, int y) {
    return t->atlas + (size_t)y * UMBER_ATLAS_SIDE + (size_t)x;
}

static void copy_glyph_bitmap(umber_text *t, const FT_Bitmap *b, const sized *s, int x, int y, int w, int h, int smear,
                              bool colour) {
    int sw = (int)b->width;
    int sh = (int)b->rows;
    int planes = colour ? 4 : 1;
    for (int k = 0; k < planes; k++) {
        int dx = k % 2 * TILE_SIDE, dy = k / 2 * TILE_SIDE;
        for (int r = -PAD; r < h + PAD; r++) {
            memset(atlas_pixel(t, x + dx - PAD, y + dy + r), 0, (size_t)(w + 2 * PAD));
        }
        mark(t, x + dx - PAD, y + dy - PAD, w + 2 * PAD, h + 2 * PAD);
    }
    for (int r = 0; r < h; r++) {
        uint8_t *row = atlas_pixel(t, x, y + r);
        for (int c = 0; c < w - smear; c++) {
            int x0 = (int)(c / s->raster_scale);
            int x1 = (int)((c + 1) / s->raster_scale);
            int y0 = (int)(r / s->raster_scale);
            int y1 = (int)((r + 1) / s->raster_scale);
            if (x1 <= x0) {
                x1 = x0 + 1;
            }
            if (y1 <= y0) {
                y1 = y0 + 1;
            }
            if (x1 > sw) {
                x1 = sw;
            }
            if (y1 > sh) {
                y1 = sh;
            }
            uint32_t sum[4] = {0, 0, 0, 0};
            uint32_t n = 0;
            for (int yy = y0; yy < y1; yy++) {
                const uint8_t *in = b->buffer + (size_t)yy * (size_t)b->pitch;
                for (int xx = x0; xx < x1; xx++) {
                    if (colour) {
                        sum[0] += in[4 * xx + 2];
                        sum[1] += in[4 * xx + 1];
                        sum[2] += in[4 * xx];
                        sum[3] += in[4 * xx + 3];
                    } else {
                        sum[0] += in[xx];
                    }
                    n++;
                }
            }
            for (int k = 0; k < planes; k++) {
                int dx = k % 2 * TILE_SIDE, dy = k / 2 * TILE_SIDE;
                *atlas_pixel(t, x + c + dx, y + r + dy) = (uint8_t)(n > 0 ? (sum[k] + n / 2) / n : 0);
            }
        }
        /* synthetic bold smears coverage rightward one column per pass, saturating at 255 */
        for (int pass = 0; pass < smear; pass++) {
            for (int c = w - 1; c > 0; c--) {
                int a = row[c] + row[c - 1];
                row[c] = (uint8_t)(a > 255 ? 255 : a);
            }
        }
    }
}

static const glyph *glyph_of_slot(umber_text *t, sized *s, uint32_t id, uint8_t phase, uint16_t *slot_out) {
    uint64_t variant = ((uint64_t)id << 8) | phase;
    uint64_t *empty = &s->empty[id % EMPTY_GLYPHS];
    if (*empty == variant + 1) {
        t->hits++;
        *slot_out = GLYPH_SLOT_EMPTY;
        return NULL;
    }
    uint64_t key = s->serial << 32 | id;
    uint32_t i = find_glyph(t, key, phase);
    if (t->glyph_index[i] != GLYPH_SLOT_EMPTY) {
        uint16_t pi = t->glyph_index[i];
        glyph *g = &t->glyphs[pi];
        t->tiles[g->tile].used = ++t->clock;
        t->tiles[g->tile].frame = t->frame;
        t->hits++;
        *slot_out = pi;
        return g;
    }
    t->misses++;
    if (freetype_failed(t, FT_Load_Glyph(s->ft, id, s->flags), "loading a glyph") ||
        !render_slot(t, s->ft->glyph, phase)) {
        return NULL;
    }
    FT_GlyphSlot slot = s->ft->glyph;
    FT_Bitmap *b = &slot->bitmap;
    bool colour = b->pixel_mode == FT_PIXEL_MODE_BGRA;
    int smear = colour || b->width == 0 ? 0 : s->bold;
    int atlas_smear = s->smooth ? (int)lroundf(smear * s->raster_scale) : smear;
    int w = (int)lroundf(b->width * s->raster_scale);
    int h = (int)lroundf(b->rows * s->raster_scale);
    if (s->smooth) {
        w = w == 0 && b->width > 0 ? 1 : w;
        h = h == 0 && b->rows > 0 ? 1 : h;
    }
    w += atlas_smear;
    if (w <= 0 || h <= 0) {
        *empty = variant + 1;
        *slot_out = GLYPH_SLOT_EMPTY;
        return NULL;
    }
    int x = 0, y = 0;
    int index = allocate_glyph(t, w + 2 * PAD, h + 2 * PAD, colour, &x, &y);
    if (index < 0) {
        return NULL;
    }
    if (!ensure_glyph_pool(t, t->glyph_count + 1u)) {
        return NULL;
    }
    i = find_glyph(t, key, phase);
    uint16_t pi = (uint16_t)t->glyph_count++;
    t->glyph_index[i] = pi;
    float ratio = layout_scale(s);
    const float inv_side = 1.0f / (float)UMBER_ATLAS_SIDE;
    int ink_w = s->smooth ? (int)b->width + smear : w;
    int ink_h = s->smooth ? (int)b->rows : h;
    t->glyphs[pi] = (glyph){
        .uv = {(float)x * inv_side, (float)y * inv_side, (float)(x + w) * inv_side, (float)(y + h) * inv_side},
        .w = (int16_t)w,
        .h = (int16_t)h,
        .left = (int16_t)lroundf(slot->bitmap_left * ratio),
        .top = (int16_t)lroundf(slot->bitmap_top * ratio),
        .ink_w = (int16_t)(ink_w > INT16_MAX ? INT16_MAX : ink_w),
        .ink_h = (int16_t)(ink_h > INT16_MAX ? INT16_MAX : ink_h),
        .tile = (uint8_t)index,
    };
    t->glyph_cold[pi] = (glyph_cold){.key = key, .phase = phase, .x = (int16_t)x, .y = (int16_t)y};
    copy_glyph_bitmap(t, b, s, x, y, w, h, atlas_smear, colour);
    t->tiles[index].used = ++t->clock;
    t->tiles[index].frame = t->frame;
    if (t->tiles[index].packed_since == 0) {
        t->tiles[index].packed_since = t->frame;
    }
    *slot_out = pi;
    return &t->glyphs[pi];
}

static bool extent_of_run(umber_text *t, const sized *s, shaped_ref ref, text_scale scale, float *pen, extent *e) {
    shaped *k = ref.entry;
    float ratio = display_scale(scale, s);
    bool from_zero = *pen == 0.0f && e->left == 0.0 && e->right == 0.0;
    if (from_zero && k->extent_valid && k->extent_ratio == ratio) {
        e->left = k->extent_left;
        e->right = k->extent_right;
        *pen += k->advance * ratio;
        return true;
    }
    for (uint32_t gi = 0; gi < k->count; gi++) {
        const run_glyph *rg = &ref.gen->pool[k->first + gi];
        glyph_position pos = position_of(s, rg, *pen + rg->x * ratio);
        run_glyph alternate = {0};
        if (pos.phase != rg->ink_phase && !rg->bitmap_only) {
            if (!ink_of(t, s, rg->id, pos.phase, &alternate)) {
                return false;
            }
            rg = &alternate;
        }
        if (!reach(t, e, pos.x, rg->left * (double)ratio, rg->width * (double)ratio)) {
            return false;
        }
    }
    if (from_zero) {
        k->extent_left = e->left;
        k->extent_right = e->right;
        k->extent_ratio = ratio;
        k->extent_valid = true;
    }
    *pen += k->advance * ratio;
    return true;
}

static bool line_extent(umber_text *t, const char *text, uint32_t length, text_scale scale, int weight, uint32_t family,
                        extent *e) {
    *e = (extent){0};
    if (length == 0) {
        return reach(t, e, 0, 0, 0);
    }
    float pen = 0;
    int primary = family < (uint32_t)t->family_count ? face_for(t, (int)family, weight) : -1;
    sized *first = primary >= 0 ? sized_for(t, primary, scale.px, weight, scale.smooth) : NULL;
    if (t->error[0] != '\0') {
        return false;
    }
    shaped_ref whole =
        first != NULL ? find_whole_shaped(t, first->serial, text, length, family, weight) : (shaped_ref){NULL, NULL};
    if (whole.entry != NULL) {
        return extent_of_run(t, first, whole, scale, &pen, e) && reach(t, e, scale.smooth ? pen : floorf(pen), 0, 0);
    }
    int n = runs_of(t, text, length, family, weight);
    if (n < 0) {
        return false;
    }
    const run *runs = t->split;
    for (int r = 0; r < n; r++) {
        int fi = face_for(t, runs[r].family, weight);
        if (fi < 0) {
            continue;
        }
        sized *s = r == 0 && fi == primary ? first : sized_for(t, fi, scale.px, weight, scale.smooth);
        shaped_ref ref = s != NULL && t->error[0] == '\0' ? shape(t, s, &runs[r]) : (shaped_ref){NULL, NULL};
        if (ref.entry == NULL || !extent_of_run(t, s, ref, scale, &pen, e)) {
            return false;
        }
        if (n == 1 && runs[0].family == (int)family && s == first) {
            ref.entry->whole_family = family;
            ref.entry->whole_weight = weight;
            ref.entry->whole_valid = true;
        }
    }
    return reach(t, e, scale.smooth ? pen : floorf(pen), 0, 0);
}

static uint32_t skip_spaces(const char *text, uint32_t i, uint32_t end) {
    while (i < end && text[i] == ' ') {
        i++;
    }
    return i;
}

static uint32_t word_end(const char *text, uint32_t i, uint32_t end) {
    while (i < end && text[i] != ' ') {
        i++;
    }
    return i;
}

static void measure_gen_reset(measure_gen *g, uint64_t *evictions) {
    *evictions += g->count;
    memset(g->entries, 0, (size_t)g->slot_count * sizeof *g->entries);
    g->count = 0;
    g->key_used = 0;
    g->break_used = 0;
}

static bool measure_gen_fits(const measure_gen *g, uint32_t key_len, uint32_t break_count) {
    return g->count < g->slot_count / 2u && key_len <= g->key_budget && g->key_used <= g->key_budget - key_len &&
           break_count <= g->break_budget && g->break_used <= g->break_budget - break_count;
}

static bool measure_gen_ensure_storage(measure_gen *g, uint32_t key_len, uint32_t break_count) {
    uint32_t keys_needed = 0;
    uint32_t breaks_needed = 0;
    if (!umber_base_add_u32(g->key_used, key_len, &keys_needed) ||
        !umber_base_add_u32(g->break_used, break_count, &breaks_needed)) {
        return false;
    }
    if (keys_needed > g->key_capacity) {
        uint32_t init = g->key_budget < 4096u ? g->key_budget : 4096u;
        uint32_t next = 0;
        if (!umber_base_grow_cap_u32(g->key_capacity, keys_needed, init, g->key_budget, &next)) {
            return false;
        }
        char *grown = realloc(g->keys, (size_t)next);
        if (grown == NULL) {
            return false;
        }
        g->keys = grown;
        g->key_capacity = next;
    }
    if (breaks_needed > g->break_capacity) {
        uint32_t init = g->break_budget < 1024u ? g->break_budget : 1024u;
        uint32_t next = 0;
        size_t bytes = 0;
        if (!umber_base_grow_cap_u32(g->break_capacity, breaks_needed, init, g->break_budget, &next) ||
            !umber_base_mul_size((size_t)next, sizeof *g->breaks, &bytes)) {
            return false;
        }
        uint32_t *grown = realloc(g->breaks, bytes);
        if (grown == NULL) {
            return false;
        }
        g->breaks = grown;
        g->break_capacity = next;
    }
    return true;
}

static measure_key measure_make_key(const umber_text *t, text_scale scale, int weight, uint32_t family, float wrap,
                                    uint32_t length) {
    float norm_size = scale.size == 0.0f ? 0.0f : scale.size;
    float norm_wrap = wrap > 0.0f ? wrap : 0.0f;
    measure_key key = {
        .generation = t->face_generation,
        .family = family,
        .weight = weight,
        .length = length,
        .smooth = scale.smooth,
        .quarter = t->quarter && !scale.smooth,
    };
    memcpy(&key.size_bits, &norm_size, sizeof key.size_bits);
    memcpy(&key.wrap_bits, &norm_wrap, sizeof key.wrap_bits);
    return key;
}

static uint64_t hash_measure(const char *text, const measure_key *key) {
    uint64_t h = 1469598103934665603ULL ^ key->generation * GOLDEN_64;
    h = (h ^ key->size_bits) * 1099511628211ULL;
    h = (h ^ key->wrap_bits) * 1099511628211ULL;
    h = (h ^ key->family) * 1099511628211ULL;
    h = (h ^ (uint32_t)key->weight) * 1099511628211ULL;
    h = (h ^ key->length) * 1099511628211ULL;
    h = (h ^ (key->smooth ? 1u : key->quarter ? 2u : 0u)) * 1099511628211ULL;
    for (uint32_t i = 0; i < key->length; i++) {
        h = (h ^ (uint8_t)text[i]) * 1099511628211ULL;
    }
#ifdef UMBER_TEST_RUN_HASH
    h = umber_test_run_hash(h);
#endif
    return h == 0 ? 1 : h;
}

static measure_entry *find_measure_in_gen(measure_gen *g, uint64_t h, const measure_key *key, const char *text,
                                          uint32_t *slot_out) {
    uint32_t mask = g->slot_count - 1u;
    uint32_t i = (uint32_t)h & mask;
    for (;; i = (i + 1u) & mask) {
        if (g->entries[i].hash == 0) {
            break;
        }
        measure_entry *e = &g->entries[i];
        if (e->hash == h && e->generation == key->generation && e->size_bits == key->size_bits &&
            e->wrap_bits == key->wrap_bits && e->family == key->family && e->weight == key->weight &&
            e->key_length == key->length && e->smooth == key->smooth && e->quarter == key->quarter &&
            (key->length == 0 || memcmp(g->keys + e->key_offset, text, key->length) == 0)) {
            return e;
        }
    }
    if (slot_out != NULL) {
        *slot_out = i;
    }
    return NULL;
}

typedef struct measure_ref {
    measure_gen *gen;
    measure_entry *entry;
} measure_ref;

static measure_ref rotate_measure_hot_preserving(umber_text *t, measure_gen *prev, const measure_entry *src) {
    measure_entry saved = *src;
    if (saved.key_length > 0 && saved.key_offset > 0) {
        memmove(prev->keys, prev->keys + saved.key_offset, saved.key_length);
    }
    if (saved.break_stored > 0 && saved.break_offset > 0) {
        memmove(prev->breaks, prev->breaks + saved.break_offset, (size_t)saved.break_stored * sizeof *prev->breaks);
    }
    t->stats.measure_evictions += prev->count > 0 ? prev->count - 1u : 0u;
    t->stats.measure_hot_rotations++;
    memset(prev->entries, 0, (size_t)prev->slot_count * sizeof *prev->entries);
    saved.key_offset = 0;
    saved.break_offset = 0;
    uint32_t slot = (uint32_t)saved.hash & (prev->slot_count - 1u);
    prev->entries[slot] = saved;
    prev->count = 1u;
    prev->key_used = saved.key_length;
    prev->break_used = saved.break_stored;
    t->measure_hot_active = 1 - t->measure_hot_active;
    t->stats.measure_promotions++;
    return (measure_ref){prev, &prev->entries[slot]};
}

static measure_ref promote_measure(umber_text *t, measure_gen *src_gen, measure_entry *src) {
    measure_gen *dst = &t->measure_hot[t->measure_hot_active];
    measure_gen *prev = &t->measure_hot[1 - t->measure_hot_active];
    if (!measure_gen_fits(dst, src->key_length, src->break_stored)) {
        if (src_gen == prev) {
            return rotate_measure_hot_preserving(t, prev, src);
        }
        measure_gen_reset(prev, &t->stats.measure_evictions);
        t->stats.measure_hot_rotations++;
        t->measure_hot_active = 1 - t->measure_hot_active;
        dst = prev;
    }
    if (!measure_gen_ensure_storage(dst, src->key_length, src->break_stored)) {
        return (measure_ref){src_gen, src};
    }
    uint32_t mask = dst->slot_count - 1u;
    uint32_t slot = (uint32_t)src->hash & mask;
    while (dst->entries[slot].hash != 0) {
        slot = (slot + 1u) & mask;
    }
    if (src->key_length > 0) {
        memcpy(dst->keys + dst->key_used, src_gen->keys + src->key_offset, src->key_length);
    }
    if (src->break_stored > 0) {
        memcpy(dst->breaks + dst->break_used, src_gen->breaks + src->break_offset,
               (size_t)src->break_stored * sizeof *dst->breaks);
    }
    measure_entry copy = *src;
    copy.key_offset = dst->key_used;
    copy.break_offset = dst->break_used;
    dst->entries[slot] = copy;
    dst->key_used += copy.key_length;
    dst->break_used += copy.break_stored;
    dst->count++;
    t->stats.measure_promotions++;
    return (measure_ref){dst, &dst->entries[slot]};
}

static bool measure_lookup(umber_text *t, const measure_key *key, const char *text, uint32_t *breaks, uint32_t capacity,
                           umber_extent *result, bool *already_cached) {
    if (key->length > MEASURE_MAX_KEY_BYTES) {
        return false;
    }
    uint64_t h = hash_measure(text, key);
    measure_gen *gens[3] = {
        &t->measure_hot[t->measure_hot_active],
        &t->measure_hot[1 - t->measure_hot_active],
        &t->measure_nursery,
    };
    for (int gi = 0; gi < 3; gi++) {
        measure_entry *hit = find_measure_in_gen(gens[gi], h, key, text, NULL);
        if (hit == NULL) {
            continue;
        }
        uint32_t need = hit->extent.breaks < capacity ? hit->extent.breaks : capacity;
        if (need > hit->break_stored) {
            *already_cached = true;
            return false;
        }
        measure_ref ref = gi == 0 ? (measure_ref){gens[0], hit} : promote_measure(t, gens[gi], hit);
        if (need > 0) {
            memcpy(breaks, ref.gen->breaks + ref.entry->break_offset, (size_t)need * sizeof *breaks);
        }
        *result = ref.entry->extent;
        t->stats.measure_hits++;
        if (key->length > 0) {
            t->measure_hits++;
        }
        return true;
    }
    return false;
}

static void measure_store(umber_text *t, const measure_key *key, const char *text, umber_extent ext,
                          const uint32_t *saved_breaks, uint32_t stored_breaks) {
    if (key->length > MEASURE_MAX_KEY_BYTES) {
        return;
    }
    uint64_t h = hash_measure(text, key);
    measure_gen *gen = &t->measure_nursery;
    if (!measure_gen_fits(gen, key->length, stored_breaks)) {
        measure_gen_reset(gen, &t->stats.measure_evictions);
        t->stats.measure_nursery_resets++;
    }
    if (!measure_gen_ensure_storage(gen, key->length, stored_breaks)) {
        return;
    }
    uint32_t mask = gen->slot_count - 1u;
    uint32_t slot = (uint32_t)h & mask;
    while (gen->entries[slot].hash != 0) {
        slot = (slot + 1u) & mask;
    }
    if (key->length > 0) {
        memcpy(gen->keys + gen->key_used, text, key->length);
    }
    if (stored_breaks > 0) {
        memcpy(gen->breaks + gen->break_used, saved_breaks, (size_t)stored_breaks * sizeof *gen->breaks);
    }
    gen->entries[slot] = (measure_entry){
        .hash = h,
        .generation = key->generation,
        .size_bits = key->size_bits,
        .wrap_bits = key->wrap_bits,
        .family = key->family,
        .weight = key->weight,
        .key_offset = gen->key_used,
        .key_length = key->length,
        .break_offset = gen->break_used,
        .break_stored = stored_breaks,
        .smooth = key->smooth,
        .quarter = key->quarter,
        .extent = ext,
    };
    gen->key_used += key->length;
    gen->break_used += stored_breaks;
    gen->count++;
}

static bool measure_uncached(umber_text *t, const char *text, uint32_t length, text_scale scale, int weight,
                             uint32_t family, float wrap, uint32_t *breaks, uint32_t capacity, umber_extent *result) {
    umber_extent out = {0};
    int main_face = line_face(t, family, weight);
    sized *line = main_face >= 0 ? sized_for(t, main_face, scale.px, weight, scale.smooth) : NULL;
    if (t->error[0] != '\0') {
        return false;
    }
    out.line = line != NULL ? line->height * display_scale(scale, line) : 0;
    for (uint32_t para = 0;;) {
        uint32_t end = para;
        while (end < length && text[end] != '\n') {
            end++;
        }
        for (uint32_t start = para;;) {
            uint32_t to = wrap > 0 ? word_end(text, skip_spaces(text, start, end), end) : end;
            extent e;
            if (!line_extent(t, text + start, to - start, scale, weight, family, &e)) {
                return false;
            }
            while (to < end) {
                uint32_t further = word_end(text, skip_spaces(text, to, end), end);
                if (further == to) {
                    break;
                }
                extent f;
                if (!line_extent(t, text + start, further - start, scale, weight, family, &f)) {
                    return false;
                }
                if (wrap > 0 && (float)(f.right - f.left) > wrap) {
                    break;
                }
                to = further;
                e = f;
            }
            out.lines++;
            out.width = fmaxf(out.width, (float)(e.right - e.left));
            uint32_t next = skip_spaces(text, to, end);
            if (next >= end) {
                break;
            }
            if (out.breaks < capacity) {
                breaks[out.breaks] = next;
            }
            if (out.breaks < MEASURE_MAX_ENTRY_BREAKS) {
                t->measure_scratch[out.breaks] = next;
            }
            out.breaks++;
            start = next;
        }
        if (end >= length) {
            break;
        }
        para = end + 1;
        if (out.breaks < capacity) {
            breaks[out.breaks] = para;
        }
        if (out.breaks < MEASURE_MAX_ENTRY_BREAKS) {
            t->measure_scratch[out.breaks] = para;
        }
        out.breaks++;
    }
    *result = out;
    return true;
}

static bool measure(umber_text *t, const char *text, uint32_t length, text_scale scale, int weight, uint32_t family,
                    float wrap, uint32_t *breaks, uint32_t capacity, umber_extent *result) {
    measure_key key = measure_make_key(t, scale, weight, family, wrap, length);
    bool already_cached = false;
    if (measure_lookup(t, &key, text, breaks, capacity, result, &already_cached)) {
        return true;
    }
    t->stats.measure_misses++;
    if (!measure_uncached(t, text, length, scale, weight, family, wrap, breaks, capacity, result)) {
        return false;
    }
    if (!already_cached) {
        uint32_t stored = result->breaks <= MEASURE_MAX_ENTRY_BREAKS ? result->breaks : MEASURE_MAX_ENTRY_BREAKS;
        measure_store(t, &key, text, *result, t->measure_scratch, stored);
    }
    return true;
}

bool umber_text_measure(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                        float wrap, uint32_t *breaks, uint32_t capacity, umber_extent *out) {
    if (t->error[0] != '\0') {
        return false;
    }
    t->measuring = true;
    t->measured++;
    bool measured = measure(t, text, length, scale_for(t, size), weight, family, wrap, breaks, capacity, out);
    t->measuring = false;
    return measured;
}

static const char ELLIPSIS[] = "…";
enum { ELLIPSIS_BYTES = sizeof ELLIPSIS - 1, FIT_LOCAL = 256 };

static bool regional_indicator(uint32_t cp) {
    return cp >= 0x1f1e6 && cp <= 0x1f1ff;
}

typedef struct text_cluster {
    uint32_t byte_start;
    uint32_t byte_end;
    float x0;
    float x1;
    bool rtl;
} text_cluster;

static bool ensure_clusters(umber_text *t, uint32_t need) {
    if (need <= t->clusters_capacity) {
        return true;
    }
    uint32_t next = 0;
    size_t bytes = 0;
    if (!umber_base_grow_cap_u32(t->clusters_capacity, need, 64u, UINT32_MAX, &next) ||
        !umber_base_mul_size((size_t)next, sizeof *t->clusters, &bytes)) {
        snprintf(t->error, sizeof t->error, "no memory for text clusters");
        return false;
    }
    text_cluster *grown = realloc(t->clusters, bytes);
    if (grown == NULL) {
        snprintf(t->error, sizeof t->error, "no memory for text clusters");
        return false;
    }
    t->clusters = grown;
    t->clusters_capacity = next;
    return true;
}

static bool ensure_cluster_cuts(umber_text *t, uint32_t need) {
    if (need <= t->cluster_cuts_capacity) {
        return true;
    }
    uint32_t next = 0;
    size_t bytes = 0;
    if (!umber_base_grow_cap_u32(t->cluster_cuts_capacity, need, 64u, UINT32_MAX, &next) ||
        !umber_base_mul_size((size_t)next, sizeof *t->cluster_cuts, &bytes)) {
        snprintf(t->error, sizeof t->error, "no memory for cluster cuts");
        return false;
    }
    uint32_t *grown = realloc(t->cluster_cuts, bytes);
    if (grown == NULL) {
        snprintf(t->error, sizeof t->error, "no memory for cluster cuts");
        return false;
    }
    t->cluster_cuts = grown;
    t->cluster_cuts_capacity = next;
    return true;
}

static bool cluster_continues(hb_unicode_funcs_t *unicode, uint32_t cp, uint32_t before, uint32_t indicators) {
    bool mark = is_combining_mark(unicode, cp) || cp == 0x0E33u || cp == 0x0EB3u;
    bool joined = cp == 0x200Cu || cp == 0x200Du || before == 0x200Du;
    bool emoji = (cp >= 0x1F3FBu && cp <= 0x1F3FFu) || (cp >= 0xE0020u && cp <= 0xE007Fu);
    bool indicator = regional_indicator(cp);
    return mark || joined || emoji || (indicator && (indicators % 2u) != 0u);
}

static bool append_subclusters(umber_text *t, const char *text, uint32_t b0, uint32_t b1, float cx0, float cx1,
                               bool rtl, uint32_t *count_io) {
    if (b0 >= b1) {
        return true;
    }
    uint32_t cut_need = 0;
    if (!umber_base_add_u32(b1 - b0, 1u, &cut_need) || !ensure_cluster_cuts(t, cut_need)) {
        return false;
    }
    hb_unicode_funcs_t *unicode = hb_unicode_funcs_get_default();
    uint32_t *cuts = t->cluster_cuts;
    const char *p = text + b0;
    const char *end = text + b1;
    uint32_t k = 0, before = 0, indicators = 0;
    while (p < end) {
        uint32_t at = (uint32_t)(p - text);
        uint32_t cp = step_utf8(&p, end);
        if (k == 0 || !cluster_continues(unicode, cp, before, indicators)) {
            cuts[k++] = at;
        }
        indicators = regional_indicator(cp) ? indicators + 1u : 0u;
        before = cp;
    }
    cuts[k] = b1;
    uint32_t total = 0;
    if (!umber_base_add_u32(*count_io, k, &total) || !ensure_clusters(t, total)) {
        return false;
    }
    if (k == 1u) {
        t->clusters[(*count_io)++] = (text_cluster){b0, b1, cx0, cx1, rtl};
        return true;
    }
    for (uint32_t v = 0; v < k; v++) {
        uint32_t j = rtl ? (k - 1u - v) : v;
        float sx0 = v == 0 ? cx0 : cx0 + (cx1 - cx0) * ((float)v / (float)k);
        float sx1 = v + 1u == k ? cx1 : cx0 + (cx1 - cx0) * ((float)(v + 1u) / (float)k);
        t->clusters[(*count_io)++] = (text_cluster){cuts[j], cuts[j + 1u], sx0, sx1, rtl};
    }
    return true;
}

static bool collect_run_clusters(umber_text *t, sized *s, const char *text, const run *r, text_scale scale,
                                 float *pen_io, uint32_t *count_io) {
    hb_direction_t dir = HB_DIRECTION_LTR;
    unsigned n = 0;
    const hb_glyph_info_t *info = NULL;
    const hb_glyph_position_t *pos = NULL;
    if (!shape_hb_run(t, s, r, &dir, &n, &info, &pos)) {
        return false;
    }
    uint32_t run_start = (uint32_t)(r->chars - text);
    uint32_t run_end = run_start + r->length;
    bool rtl = dir == HB_DIRECTION_RTL;
    float run_pen = *pen_io;
    if (n == 0) {
        return append_subclusters(t, text, run_start, run_end, run_pen, run_pen, rtl, count_io);
    }
    float ratio = layout_scale(s);
    float dscale = display_scale(scale, s);
    float local_pen = 0.0f;
    uint32_t prev_cluster = 0;
    unsigned g = 0;
    while (g < n) {
        unsigned g0 = g;
        uint32_t cl = info[g0].cluster;
        float pen_before = local_pen;
        while (g < n && info[g].cluster == cl) {
            local_pen += glyph_x_advance(s, pos[g].x_advance);
            g++;
        }
        float cx0 = run_pen + (pen_before * ratio) * dscale;
        float cx1 = run_pen + (local_pen * ratio) * dscale;
        if (cx1 < cx0) {
            cx1 = cx0;
        }
        uint32_t b0 = !rtl ? (g0 == 0 ? run_start : run_start + cl) : (g == n ? run_start : run_start + cl);
        uint32_t b1 =
            !rtl ? (g < n ? run_start + info[g].cluster : run_end) : (g0 == 0 ? run_end : run_start + prev_cluster);
        prev_cluster = cl;
        if (b0 < run_start) {
            b0 = run_start;
        }
        if (b0 > run_end) {
            b0 = run_end;
        }
        if (b1 < b0) {
            b1 = b0;
        }
        if (b1 > run_end) {
            b1 = run_end;
        }
        if (!append_subclusters(t, text, b0, b1, cx0, cx1, rtl, count_io)) {
            return false;
        }
    }
    *pen_io = run_pen + (local_pen * ratio) * dscale;
    return true;
}

static bool layout_clusters(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                            uint32_t *count_out, float *advance_out, float *line_height_out) {
    if (t->error[0] != '\0') {
        return false;
    }
    bool prev_measuring = t->measuring;
    t->measuring = true;
    text_scale scale = scale_for(t, size);
    int main_face = line_face(t, family, weight);
    sized *line = main_face >= 0 ? sized_for(t, main_face, scale.px, weight, scale.smooth) : NULL;
    if (t->error[0] != '\0') {
        t->measuring = prev_measuring;
        return false;
    }
    *line_height_out = line != NULL ? line->height * display_scale(scale, line) : 0.0f;
    *count_out = 0;
    *advance_out = 0.0f;
    if (length == 0) {
        t->measuring = prev_measuring;
        return true;
    }
    int n = runs_of(t, text, length, family, weight);
    if (n < 0) {
        t->measuring = prev_measuring;
        return false;
    }
    float pen = 0.0f;
    uint32_t count = 0;
    for (int r = 0; r < n; r++) {
        int fi = face_for(t, t->split[r].family, weight);
        if (fi < 0) {
            uint32_t rs = (uint32_t)(t->split[r].chars - text);
            if (!append_subclusters(t, text, rs, rs + t->split[r].length, pen, pen, false, &count)) {
                t->measuring = prev_measuring;
                return false;
            }
            continue;
        }
        sized *s = r == 0 && fi == main_face ? line : sized_for(t, fi, scale.px, weight, scale.smooth);
        if (s == NULL || t->error[0] != '\0' || !collect_run_clusters(t, s, text, &t->split[r], scale, &pen, &count)) {
            t->measuring = prev_measuring;
            return false;
        }
    }
    *count_out = count;
    *advance_out = pen;
    t->measuring = prev_measuring;
    return true;
}

bool umber_text_query_hit(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                          float x, umber_text_hit_result *out) {
    uint32_t count = 0;
    float advance = 0.0f;
    float line_height = 0.0f;
    if (!layout_clusters(t, text, length, size, weight, family, &count, &advance, &line_height)) {
        return false;
    }
    if (count == 0) {
        *out = (umber_text_hit_result){.byte_offset = 0, .caret_x = 0.0f, .trailing = false};
        return true;
    }
    const text_cluster *clusters = t->clusters;
    if (x <= clusters[0].x0) {
        const text_cluster *c = &clusters[0];
        *out = (umber_text_hit_result){
            .byte_offset = c->rtl ? c->byte_end : c->byte_start,
            .caret_x = c->x0,
            .trailing = c->rtl,
        };
        return true;
    }
    if (x >= clusters[count - 1u].x1) {
        const text_cluster *c = &clusters[count - 1u];
        *out = (umber_text_hit_result){
            .byte_offset = c->rtl ? c->byte_start : c->byte_end,
            .caret_x = c->x1,
            .trailing = !c->rtl,
        };
        return true;
    }
    uint32_t idx = count - 1u;
    for (uint32_t i = 0; i < count; i++) {
        if (x < clusters[i].x1) {
            idx = i;
            break;
        }
    }
    const text_cluster *c = &clusters[idx];
    float mid = 0.5f * (c->x0 + c->x1);
    bool right_half = x >= mid;
    if (!c->rtl) {
        *out = (umber_text_hit_result){
            .byte_offset = right_half ? c->byte_end : c->byte_start,
            .caret_x = right_half ? c->x1 : c->x0,
            .trailing = right_half,
        };
    } else {
        *out = (umber_text_hit_result){
            .byte_offset = right_half ? c->byte_start : c->byte_end,
            .caret_x = right_half ? c->x1 : c->x0,
            .trailing = !right_half,
        };
    }
    return true;
}

bool umber_text_query_caret(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                            uint32_t byte_offset, umber_text_caret_rect *out) {
    uint32_t count = 0;
    float advance = 0.0f;
    float line_height = 0.0f;
    if (!layout_clusters(t, text, length, size, weight, family, &count, &advance, &line_height)) {
        return false;
    }
    if (byte_offset > length) {
        byte_offset = length;
    }
    float cx = 0.0f;
    if (count > 0) {
        const text_cluster *clusters = t->clusters;
        bool found = false;
        if (byte_offset == length) {
            for (uint32_t i = count; i > 0; i--) {
                const text_cluster *c = &clusters[i - 1u];
                if (c->byte_end == length) {
                    cx = c->rtl ? c->x0 : c->x1;
                    found = true;
                    break;
                }
            }
        } else {
            for (uint32_t i = 0; i < count; i++) {
                const text_cluster *c = &clusters[i];
                if (byte_offset >= c->byte_start && byte_offset < c->byte_end) {
                    cx = c->rtl ? c->x1 : c->x0;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            cx = advance;
        }
    }
    *out = (umber_text_caret_rect){.x = cx, .y = 0.0f, .height = line_height};
    return true;
}

uint32_t umber_text_query_selection(umber_text *t, const char *text, uint32_t length, float size, int weight,
                                    uint32_t family, uint32_t start_byte, uint32_t end_byte,
                                    umber_text_sel_rect *out_rects, uint32_t capacity) {
    if (start_byte > length) {
        start_byte = length;
    }
    if (end_byte > length) {
        end_byte = length;
    }
    if (start_byte > end_byte) {
        uint32_t tmp = start_byte;
        start_byte = end_byte;
        end_byte = tmp;
    }
    if (length == 0 || start_byte == end_byte) {
        return 0;
    }
    uint32_t count = 0;
    float advance = 0.0f;
    float line_height = 0.0f;
    if (!layout_clusters(t, text, length, size, weight, family, &count, &advance, &line_height)) {
        return 0;
    }
    const text_cluster *clusters = t->clusters;
    uint32_t rect_count = 0;
    bool open = false;
    float cur_x0 = 0.0f;
    float cur_x1 = 0.0f;
    for (uint32_t i = 0; i < count; i++) {
        const text_cluster *c = &clusters[i];
        if (!(c->byte_start < end_byte && c->byte_end > start_byte) || c->x1 <= c->x0) {
            continue;
        }
        if (open && c->x0 <= cur_x1 + 1e-4f) {
            if (c->x1 > cur_x1) {
                cur_x1 = c->x1;
            }
        } else {
            if (open) {
                if (out_rects != NULL && rect_count < capacity) {
                    out_rects[rect_count] =
                        (umber_text_sel_rect){.x = cur_x0, .y = 0.0f, .width = cur_x1 - cur_x0, .height = line_height};
                }
                rect_count++;
            }
            cur_x0 = c->x0;
            cur_x1 = c->x1;
            open = true;
        }
    }
    if (open) {
        if (out_rects != NULL && rect_count < capacity) {
            out_rects[rect_count] =
                (umber_text_sel_rect){.x = cur_x0, .y = 0.0f, .width = cur_x1 - cur_x0, .height = line_height};
        }
        rect_count++;
    }
    return rect_count;
}

static uint32_t fit_cuts(const char *text, uint32_t length, uint32_t *cuts) {
    hb_unicode_funcs_t *unicode = hb_unicode_funcs_get_default();
    const char *end = text + length;
    uint32_t count = 0, before = 0, indicators = 0;
    for (const char *p = text; p < end;) {
        uint32_t at = (uint32_t)(p - text);
        uint32_t cp = step_utf8(&p, end);
        hb_unicode_general_category_t category = hb_unicode_general_category(unicode, cp);
        bool mark = category == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK ||
                    category == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
                    category == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK;
        bool joined = cp == 0x200c || cp == 0x200d || before == 0x200d;
        bool emoji = (cp >= 0x1f3fb && cp <= 0x1f3ff) || (cp >= 0xe0020 && cp <= 0xe007f);
        bool indicator = regional_indicator(cp);
        if (at == 0 || !(mark || joined || emoji || (indicator && indicators % 2 != 0))) {
            cuts[count++] = at;
        }
        indicators = indicator ? indicators + 1 : 0;
        before = cp;
    }
    cuts[count] = length;
    return count;
}

static uint32_t fit_candidate(char *out, const char *text, uint32_t length, uint32_t at, umber_ellipsize_mode mode) {
    if (mode == UMBER_ELLIPSIZE_START) {
        memcpy(out, ELLIPSIS, ELLIPSIS_BYTES);
        memcpy(out + ELLIPSIS_BYTES, text + at, length - at);
        return length - at + ELLIPSIS_BYTES;
    }
    memcpy(out, text, at);
    memcpy(out + at, ELLIPSIS, ELLIPSIS_BYTES);
    return at + ELLIPSIS_BYTES;
}

static int fit_copy(char *out, size_t capacity, const char *text, uint32_t length, umber_extent measured,
                    umber_extent *result) {
    if (capacity <= length) {
        return 0;
    }
    memmove(out, text, length);
    out[length] = '\0';
    if (result != NULL) {
        *result = measured;
    }
    return 1;
}

int umber_ellipsize(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family,
                    float max_width, umber_ellipsize_mode mode, char *out, size_t capacity, umber_extent *out_extent) {
    if (g == NULL || out == NULL || capacity == 0 || !isfinite(max_width) || max_width < 0 ||
        length > INT_MAX - ELLIPSIS_BYTES || (mode != UMBER_ELLIPSIZE_START && mode != UMBER_ELLIPSIZE_END) ||
        (text == NULL && length != 0)) {
        return 0;
    }
    if (length == 0) {
        text = "";
    }
    if (memchr(text, '\0', length) || memchr(text, '\n', length) || memchr(text, '\r', length)) {
        return 0;
    }
    umber_extent measured;
    if (!umber_measure_checked(g, text, length, size, weight, family, 0, NULL, 0, &measured)) {
        return 0;
    }
    if (measured.width <= max_width) {
        return fit_copy(out, capacity, text, length, measured, out_extent);
    }
    if (!umber_measure_checked(g, ELLIPSIS, ELLIPSIS_BYTES, size, weight, family, 0, NULL, 0, &measured)) {
        return 0;
    }
    if (measured.width > max_width) {
        measured.width = 0;
        return fit_copy(out, capacity, "", 0, measured, out_extent);
    }

    uint32_t local_cuts[FIT_LOCAL + 1];
    char local_candidate[FIT_LOCAL + ELLIPSIS_BYTES];
    uint32_t *cuts = local_cuts;
    char *candidate = local_candidate;
    if (length > FIT_LOCAL) {
        size_t slots = 0;
        size_t cuts_bytes = 0;
        size_t cand_bytes = 0;
        size_t total = 0;
        if (!umber_base_add_size((size_t)length, 1u, &slots) ||
            !umber_base_mul_size(slots, sizeof *cuts, &cuts_bytes) ||
            !umber_base_add_size((size_t)length, (size_t)ELLIPSIS_BYTES, &cand_bytes) ||
            !umber_base_add_size(cuts_bytes, cand_bytes, &total)) {
            return 0;
        }
        cuts = malloc(total);
        if (cuts == NULL) {
            return 0;
        }
        candidate = (char *)(cuts + slots);
    }
    uint32_t count = fit_cuts(text, length, cuts);
    uint32_t low = 0, high = count;
    int copied = 0;
    while (high - low > 1) {
        uint32_t mid = low + (high - low) / 2;
        uint32_t at = cuts[mode == UMBER_ELLIPSIZE_START ? count - mid : mid];
        uint32_t bytes = fit_candidate(candidate, text, length, at, mode);
        umber_extent trial;
        if (!umber_measure_checked(g, candidate, bytes, size, weight, family, 0, NULL, 0, &trial)) {
            goto done;
        }
        if (trial.width <= max_width) {
            low = mid;
            measured = trial;
        } else {
            high = mid;
        }
    }
    uint32_t at = cuts[mode == UMBER_ELLIPSIZE_START ? count - low : low];
    uint32_t bytes = fit_candidate(candidate, text, length, at, mode);
    copied = fit_copy(out, capacity, candidate, bytes, measured, out_extent);
done:
    if (cuts != local_cuts) {
        free(cuts);
    }
    return copied;
}

static inline umber_placed place_glyph(const glyph *g, const glyph_cold *gc, float gx, float gy, float ratio,
                                       bool smooth) {
    if (!smooth) {
        float w = ratio == 1.0f ? (float)g->ink_w : (float)g->ink_w * ratio;
        float h = ratio == 1.0f ? (float)g->ink_h : (float)g->ink_h * ratio;
        return (umber_placed){
            {gx, gy, gx + w, gy + h},
            {g->uv[0], g->uv[1], g->uv[2], g->uv[3]},
            g->tile == COLOUR_TILE,
            w < (float)g->w || h < (float)g->h,
        };
    }
    const float inv_side = 1.0f / (float)UMBER_ATLAS_SIDE;
    float w = g->ink_w * ratio, h = g->ink_h * ratio;
    float pad = (float)PAD;
    float pad_x = pad * w / g->w, pad_y = pad * h / g->h;
    return (umber_placed){
        {gx - pad_x, gy - pad_y, gx + w + pad_x, gy + h + pad_y},
        {(gc->x - pad) * inv_side, (gc->y - pad) * inv_side, (gc->x + g->w + pad) * inv_side,
         (gc->y + g->h + pad) * inv_side},
        g->tile == COLOUR_TILE,
        w < g->w || h < g->h,
    };
}

static float glyph_margin(text_scale scale, const sized *s, float ratio) {
    float rs = s->raster_scale > 1e-4f ? s->raster_scale : 1e-4f;
    float pad_bound = scale.smooth ? (2.0f / rs + 2.0f) * ratio : 0.0f;
    /* A prefix can change the cached run-local phase and carry into the next column. */
    return 4.0f * ratio + pad_bound + 2.0f + (s->phased ? 2.0f : 0.0f);
}

static bool run_clipped_out(const shaped *k, float ratio, float x, float baseline, double shift, float pen,
                            const float clip[4], float margin) {
    if (clip == NULL) {
        return false;
    }
    if (clip[2] <= clip[0] || clip[3] <= clip[1] || k->count == 0) {
        return true;
    }
    if (baseline + k->max_y * ratio + margin <= clip[1] || baseline + k->min_y * ratio - margin >= clip[3]) {
        return true;
    }
    if (k->x_bounds_valid) {
        float base_x = x + pen + (float)shift;
        float x0 = base_x + k->min_x * ratio - margin - 1.0f;
        float x1 = base_x + k->max_x * ratio + margin + 1.0f;
        if (x1 <= clip[0] || x0 >= clip[2]) {
            return true;
        }
    }
    return false;
}

static bool run_inside_clip(const shaped *k, float ratio, float x, float baseline, double shift, float pen,
                            const float clip[4], float margin) {
    if (clip == NULL || !k->x_bounds_valid) {
        return false;
    }
    float base_x = x + pen + (float)shift;
    float x0 = base_x + k->min_x * ratio - margin - 2.0f;
    float x1 = base_x + k->max_x * ratio + margin + 2.0f;
    float y0 = baseline + k->min_y * ratio - margin - 2.0f;
    float y1 = baseline + k->max_y * ratio + margin + 2.0f;
    return x0 >= clip[0] && x1 <= clip[2] && y0 >= clip[1] && y1 <= clip[3];
}

static bool place_run_fast(umber_text *t, sized *s, run_glyph *pool, uint32_t count, float ratio, float x,
                           float baseline, float base_pen, float fshift, bool has_shift, umber_placed *dst,
                           int *placed) {
    uint32_t epoch = t->glyph_epoch;
    uint8_t last_tile = 0xFFu;
    int dst_n = *placed;
    bool unit = ratio == 1.0f;
    for (uint32_t gi = 0; gi < count; gi++) {
        run_glyph *rg = &pool[gi];
        glyph_position pos = position_of(s, rg, base_pen + rg->x * ratio);
        float at = pos.x;
        const glyph *g;
        if (rg->glyph_epoch == epoch && rg->slot_phase == pos.phase) {
            t->hits++;
            if (rg->glyph_slot == GLYPH_SLOT_EMPTY) {
                continue;
            }
            g = &t->glyphs[rg->glyph_slot];
            if (g->tile != last_tile) {
                last_tile = g->tile;
                t->tiles[last_tile].used = ++t->clock;
                t->tiles[last_tile].frame = t->frame;
            }
        } else {
            uint16_t slot = GLYPH_SLOT_EMPTY;
            g = glyph_of_slot(t, s, rg->id, pos.phase, &slot);
            if (g == NULL && (t->error[0] != '\0' || t->retry_tile != 0)) {
                *placed = dst_n;
                return false;
            }
            epoch = t->glyph_epoch;
            rg->glyph_epoch = epoch;
            rg->slot_phase = pos.phase;
            rg->glyph_slot = slot;
            last_tile = 0xFFu;
            if (g == NULL) {
                continue;
            }
        }
        float ry = rg->y == 0.0f ? 0.0f : roundf(rg->y);
        float gx = x + (at + (unit ? (float)g->left : (float)g->left * ratio));
        float gy = baseline + (unit ? (ry - (float)g->top) : (ry - (float)g->top) * ratio);
        float w = unit ? (float)g->ink_w : (float)g->ink_w * ratio;
        float h = unit ? (float)g->ink_h : (float)g->ink_h * ratio;
        umber_placed *p = &dst[dst_n++];
        float qx0 = has_shift ? gx + fshift : gx;
        p->quad[0] = qx0;
        p->quad[1] = gy;
        p->quad[2] = has_shift ? (gx + w) + fshift : (gx + w);
        p->quad[3] = gy + h;
        memcpy(p->uv, g->uv, sizeof p->uv);
        p->colour = g->tile == COLOUR_TILE;
        p->minified = unit ? (g->ink_w < g->w || g->ink_h < g->h) : (w < (float)g->w || h < (float)g->h);
    }
    *placed = dst_n;
    return true;
}

static bool place_run(umber_text *t, sized *s, shaped_ref ref, text_scale scale, float x, float baseline, double shift,
                      const float clip[4], float *pen, umber_placed **out, int *capacity, int *placed) {
    const shaped *k = ref.entry;
    float ratio = display_scale(scale, s);
    float margin = clip != NULL ? glyph_margin(scale, s, ratio) : 0.0f;
    if (run_clipped_out(k, ratio, x, baseline, shift, *pen, clip, margin)) {
        *pen += k->advance * ratio;
        return true;
    }
    uint32_t need_placed = 0;
    if (!umber_base_add_u32((uint32_t)*placed, k->count, &need_placed) || need_placed > (uint32_t)INT_MAX) {
        snprintf(t->error, sizeof t->error, "no memory for placing a text's glyphs");
        return false;
    }
    if ((int)need_placed > *capacity) {
        uint32_t next_u32 = 0;
        size_t bytes = 0;
        bool ok = umber_base_grow_cap_u32((uint32_t)*capacity, need_placed, 256u, (uint32_t)INT_MAX, &next_u32) &&
                  umber_base_mul_size((size_t)next_u32, sizeof **out, &bytes);
        umber_placed *more = ok ? realloc(*out, bytes) : NULL;
        if (more == NULL) {
            snprintf(t->error, sizeof t->error, "no memory for placing a text's glyphs");
            return false;
        }
        *out = more;
        *capacity = (int)next_u32;
    }
    bool check_clip = clip != NULL && !run_inside_clip(k, ratio, x, baseline, shift, *pen, clip, margin);
    bool smooth = scale.smooth;
    float base_pen = *pen;
    float fshift = (float)shift;
    bool has_shift = shift != 0;
    run_glyph *pool = ref.gen->pool + k->first;
    umber_placed *dst = *out;
    if (!smooth && !check_clip) {
        if (!place_run_fast(t, s, pool, k->count, ratio, x, baseline, base_pen, fshift, has_shift, dst, placed)) {
            return false;
        }
        *pen += k->advance * ratio;
        return true;
    }
    uint32_t epoch = t->glyph_epoch;
    uint8_t last_tile = 0xFFu;
    int dst_n = *placed;
    for (uint32_t gi = 0; gi < k->count; gi++) {
        run_glyph *rg = &pool[gi];
        glyph_position pos = position_of(s, rg, base_pen + rg->x * ratio);
        float at = pos.x;
        float ry = smooth ? rg->y : (rg->y == 0.0f ? 0.0f : roundf(rg->y));
        if (check_clip) {
            float gx_est = x + (at + (float)rg->left * ratio) + fshift;
            float gy_est = baseline + (ry - (float)rg->top) * ratio;
            if (gx_est + (float)rg->width * ratio + margin <= clip[0] || gx_est - margin >= clip[2] ||
                gy_est + (float)rg->height * ratio + margin <= clip[1] || gy_est - margin >= clip[3]) {
                continue;
            }
        }
        const glyph *g;
        if (rg->glyph_epoch == epoch && rg->slot_phase == pos.phase) {
            t->hits++;
            if (rg->glyph_slot == GLYPH_SLOT_EMPTY) {
                continue;
            }
            g = &t->glyphs[rg->glyph_slot];
            if (g->tile != last_tile) {
                last_tile = g->tile;
                t->tiles[last_tile].used = ++t->clock;
                t->tiles[last_tile].frame = t->frame;
            }
        } else {
            uint16_t slot = GLYPH_SLOT_EMPTY;
            g = glyph_of_slot(t, s, rg->id, pos.phase, &slot);
            if (g == NULL && (t->error[0] != '\0' || t->retry_tile != 0)) {
                *placed = dst_n;
                return false;
            }
            epoch = t->glyph_epoch;
            rg->glyph_epoch = epoch;
            rg->slot_phase = pos.phase;
            rg->glyph_slot = slot;
            last_tile = 0xFFu;
            if (g == NULL) {
                continue;
            }
        }
        float gx = x + (at + (float)g->left * ratio);
        float gy = baseline + (ry - (float)g->top) * ratio;
        umber_placed p = place_glyph(g, &t->glyph_cold[rg->glyph_slot], gx, gy, ratio, smooth);
        if (has_shift) {
            p.quad[0] += fshift;
            p.quad[2] += fshift;
        }
        dst[dst_n++] = p;
    }
    *placed = dst_n;
    *pen += k->advance * ratio;
    return true;
}

static bool ensure_place_runs(umber_text *t, int n) {
    if (n <= t->place_runs_capacity) {
        return true;
    }
    uint32_t next = 0;
    size_t bytes = 0;
    if (!umber_base_grow_cap_u32((uint32_t)t->place_runs_capacity, (uint32_t)n, 64u, (uint32_t)INT_MAX, &next) ||
        !umber_base_mul_size((size_t)next, sizeof *t->place_runs, &bytes)) {
        snprintf(t->error, sizeof t->error, "no memory for placing a text's %d runs", n);
        return false;
    }
    placed_run *grown = realloc(t->place_runs, bytes);
    if (grown == NULL) {
        snprintf(t->error, sizeof t->error, "no memory for placing a text's %d runs", n);
        return false;
    }
    t->place_runs = grown;
    t->place_runs_capacity = (int)next;
    return true;
}

static bool place_multi_runs(umber_text *t, int n, int primary, sized *line, uint32_t family, int weight,
                             text_scale scale, float x, float baseline, const float clip[4], bool pen_on_edge,
                             umber_placed **out, int *capacity, int *placed, float *right) {
    if (!ensure_place_runs(t, n)) {
        return false;
    }
    const run *runs = t->split;
    uint64_t epoch = t->stats.run_nursery_resets + t->stats.run_hot_rotations;
    extent e = {0, 0};
    float pen = 0;
    for (int r = 0; r < n; r++) {
        int fi = face_for(t, runs[r].family, weight);
        sized *s = fi >= 0 ? (r == 0 && fi == primary ? line : sized_for(t, fi, scale.px, weight, scale.smooth)) : NULL;
        if (s == NULL && t->error[0] != '\0') {
            return false;
        }
        t->place_runs[r] = (placed_run){.s = s};
        if (s == NULL) {
            continue;
        }
        shaped_ref ref = shape(t, s, &runs[r]);
        if (ref.entry == NULL || !extent_of_run(t, s, ref, scale, &pen, &e)) {
            return false;
        }
        if (n == 1 && runs[0].family == (int)family && s == line) {
            ref.entry->whole_family = family;
            ref.entry->whole_weight = weight;
            ref.entry->whole_valid = true;
        }
        t->place_runs[r].ref = ref;
    }
    if (!reach(t, &e, scale.smooth ? pen : floorf(pen), 0, 0)) {
        return false;
    }
    double shift = pen_on_edge ? 0 : -e.left;
    *right = x + (float)(e.right + shift);
    if (clip != NULL && (clip[2] <= clip[0] || clip[3] <= clip[1])) {
        return true;
    }
    bool refs_valid = (t->stats.run_nursery_resets + t->stats.run_hot_rotations) == epoch;
    pen = 0;
    for (int r = 0; r < n; r++) {
        sized *s = t->place_runs[r].s;
        if (s == NULL) {
            continue;
        }
        shaped_ref ref = refs_valid ? t->place_runs[r].ref : shape(t, s, &runs[r]);
        if (ref.entry == NULL || !place_run(t, s, ref, scale, x, baseline, shift, clip, &pen, out, capacity, placed)) {
            return false;
        }
    }
    return true;
}

int umber_text_place(umber_text *t, const char *text, uint32_t length, float size, int weight, uint32_t family,
                     const float box[4], const float clip[4], bool pen_on_edge, umber_placed **out, int *capacity,
                     float *right) {
    if (t->error[0] != '\0') {
        return -1;
    }
    text_scale scale = scale_for(t, size);
    int primary = family < (uint32_t)t->family_count ? face_for(t, (int)family, weight) : -1;
    int main_face = primary >= 0 ? primary : face_for(t, 0, weight);
    sized *line = main_face >= 0 ? sized_for(t, main_face, scale.px, weight, scale.smooth) : NULL;
    if (t->error[0] != '\0') {
        return -1;
    }
    if (length == 0 || line == NULL) {
        return 0;
    }
    float x = scale.smooth ? box[0] : floorf(box[0] + 0.5f);
    float line_ratio = display_scale(scale, line);
    float baseline = box[1] + (box[3] - line->height * line_ratio) / 2 + line->ascent * line_ratio;
    if (!scale.smooth) {
        baseline = floorf(baseline + 0.5f);
    }
    int placed = 0;
    shaped_ref whole =
        primary >= 0 ? find_whole_shaped(t, line->serial, text, length, family, weight) : (shaped_ref){NULL, NULL};
    if (whole.entry != NULL) {
        extent e = {0, 0};
        float pen = 0;
        if (!extent_of_run(t, line, whole, scale, &pen, &e) || !reach(t, &e, scale.smooth ? pen : floorf(pen), 0, 0)) {
            return -1;
        }
        double shift = pen_on_edge ? 0 : -e.left;
        *right = x + (float)(e.right + shift);
        pen = 0;
        if (!place_run(t, line, whole, scale, x, baseline, shift, clip, &pen, out, capacity, &placed)) {
            return -1;
        }
        return placed;
    }
    int n = runs_of(t, text, length, family, weight);
    if (n < 0 || !place_multi_runs(t, n, primary, line, family, weight, scale, x, baseline, clip, pen_on_edge, out,
                                   capacity, &placed, right)) {
        return -1;
    }
    return placed;
}

const char *umber_text_error(const umber_text *t) {
    return t->error[0] != '\0' ? t->error : NULL;
}

uint64_t umber_text_atlas_generation(const umber_text *t) {
    return t->atlas_generation;
}

const uint8_t *umber_text_atlas(umber_text *t, int32_t dirty[4], int32_t rects[UMBER_ATLAS_DIRTY_MAX][4],
                                uint32_t *rect_count) {
    if (rect_count != NULL) {
        *rect_count = t->dirty_count;
    }
    int32_t bounds[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < t->dirty_count; i++) {
        const int32_t *r = t->dirty_rects[i];
        if (rects != NULL) {
            rects[i][0] = r[0];
            rects[i][1] = r[1];
            rects[i][2] = r[2] - r[0];
            rects[i][3] = r[3] - r[1];
        }
        if (i == 0) {
            memcpy(bounds, r, sizeof bounds);
        } else {
            dirty_union(bounds, r, bounds);
        }
    }
    if (dirty != NULL) {
        if (t->dirty_count > 0) {
            dirty[0] = bounds[0];
            dirty[1] = bounds[1];
            dirty[2] = bounds[2] - bounds[0];
            dirty[3] = bounds[3] - bounds[1];
        } else {
            memset(dirty, 0, 4 * sizeof *dirty);
        }
    }
    return t->atlas;
}

void umber_text_uploaded(umber_text *t) {
    t->dirty_count = 0;
}

void umber_text_take(umber_text *t, umber_record *r) {
    r->atlas_hits = t->hits;
    r->atlas_misses = t->misses;
    r->atlas_evictions = t->evictions;
    r->runs_shaped = t->shaped;
    r->run_hits = t->run_hits;
    r->glyphs_shaped = t->shaped_glyphs;
}

void umber_text_take_measuring(umber_text *t, umber_record *r) {
    r->texts_measured = t->measured;
    r->measure_runs_shaped = t->measure_shaped;
    r->measure_run_hits = t->measure_hits;
    t->measured = 0;
    t->measure_shaped = 0;
    t->measure_hits = 0;
}

void umber_text_stats_get(const umber_text *t, umber_text_stats *out) {
    if (t == NULL || out == NULL) {
        return;
    }
    *out = t->stats;
}

uint64_t umber_text_run_epoch(const umber_text *t) {
    return t->stats.run_nursery_resets + t->stats.run_hot_rotations;
}

bool umber_text_frame_cache_info(const umber_text *t, uint16_t *tile_mask, uint32_t *atlas_hits, uint32_t *run_hits) {
    _Static_assert(TILE_COUNT <= 16, "tile_mask must fit every atlas tile");
    if (t->evictions != 0 || t->error[0] != '\0') {
        return false;
    }
    uint16_t mask = 0;
    for (int i = 0; i < TILE_COUNT; i++) {
        if (t->tiles[i].frame == t->frame) {
            mask |= (uint16_t)(1u << i);
        }
    }
    *tile_mask = mask;
    *atlas_hits = t->hits + t->misses;
    *run_hits = t->run_hits + t->shaped;
    return true;
}

void umber_text_reuse_frame(umber_text *t, uint16_t tile_mask, uint32_t atlas_hits, uint32_t run_hits) {
    t->frame++;
    for (int i = 0; i < TILE_COUNT; i++) {
        if ((tile_mask & (uint16_t)(1u << i)) != 0) {
            t->tiles[i].used = ++t->clock;
            t->tiles[i].frame = t->frame;
        }
    }
    t->hits = atlas_hits;
    t->run_hits = run_hits;
    t->misses = 0;
    t->evictions = 0;
    t->shaped = 0;
    t->shaped_glyphs = 0;
    t->placing_frame = false;
    t->frame_full = false;
    t->retry_tile = 0;
}
