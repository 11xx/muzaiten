/* umber's core: command intake, lens planning, overlay hooks and frame records. */
#define _POSIX_C_SOURCE 199309L
#include "backend.h"
#include "lens_plan.h"
#include "text.h"
#include "umber_base.h"

#include <assert.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    LARGEST_FACTOR = 16,
    LENS_BUDGET = 128 << 20, /* blur textures a frame's lenses may hold together */
    PREPARED_MOST = 4096, /* max side for umber_prepare's offscreen target */
    KEPT_RECORDS = 4, /* ring of recent frame records kept for overlays */
    OVER_TEXT_BLOCK = 64 << 10,
    BATCH_NODES = 256,
    BATCH_WORDS = BATCH_NODES / 64,
    ELEM_HASH_CAP = 1024,
    CLEAR_SURV_LIMIT = 256,
    OCCLUDER_LIMIT = 32,
    MAX_GPU_MATERIALS = 1u << 24,
    UMBER_INST_FOLD_EMPTY = 32u,
    UMBER_OPT_ALL_DISABLE = UMBER_OPT_NO_BATCH | UMBER_OPT_NO_OCCLUSION | UMBER_OPT_NO_COALESCE |
        UMBER_OPT_NO_MATERIAL_COMPACT,
};

_Static_assert((int)UMBER_MAX_LENSES == (int)UMBER_LENS_MAX_COUNT,
               "backend lens cap matches public UMBER_LENS_MAX_COUNT");
_Static_assert((int)LARGEST_FACTOR == (int)UMBER_LENS_LARGEST_FACTOR, "core downsample cap matches public constant");
_Static_assert((uint64_t)LENS_BUDGET == UMBER_LENS_BUDGET_BYTES, "core lens budget matches public constant");
_Static_assert(BATCH_NODES % 64 == 0 && BATCH_WORDS == 4, "BATCH_NODES must be 256 (4x64-bit bitset words)");
_Static_assert(ELEM_HASH_CAP >= UMBER_MAX_ELEMENTS * 2 && (ELEM_HASH_CAP & (ELEM_HASH_CAP - 1)) == 0,
               "ELEM_HASH_CAP must be a power of two >= 2 * UMBER_MAX_ELEMENTS");

_Static_assert((UMBER_INST_FOLD_EMPTY &
                (UMBER_COLOUR_GLYPH | UMBER_INST_RIM_SOFT | UMBER_TURNED | UMBER_INST_FORCE_FALLBACK |
                 UMBER_INST_GLASS | UMBER_INST_GLOW | UMBER_INST_SHADOW)) == 0 &&
                   UMBER_INST_FOLD_EMPTY < (1u << 8),
               "UMBER_INST_FOLD_EMPTY must occupy an unused low flag bit in meta[3]");

typedef enum intake_status {
    INTAKE_FAILED = -1,
    INTAKE_DONE = 1,
} intake_status;

_Static_assert(offsetof(umber_record, passes) < offsetof(umber_record, lens_rows) &&
                   offsetof(umber_record, lens_rows) < offsetof(umber_record, elements) &&
                   offsetof(umber_record, elements) + sizeof(((umber_record *)0)->elements) == sizeof(umber_record),
               "passes, lens_rows and elements must be the trailing fields of umber_record");

static const char *const SPAN_NAMES[] = {"intake", "batch", "upload", "record", "submit", "present", "wait"};
static const char *const KIND_NAMES[] = {
    "fill", "gradient", "border", "arc", "shadow", "image", "glyph", "lens", "punch", "material",
};
static const char *const LENS_OUTCOMES[] = {
    "glass", "no-backdrops", "too-many", "past-budget", "backdrop-after", "unnamed", "unseen", "disabled",
};

_Static_assert(sizeof SPAN_NAMES / sizeof *SPAN_NAMES == UMBER_SPANS, "SPAN_NAMES must match UMBER_SPANS");
_Static_assert(sizeof KIND_NAMES / sizeof *KIND_NAMES == UMBER_STAT_KINDS, "KIND_NAMES must match UMBER_STAT_KINDS");
_Static_assert(sizeof LENS_OUTCOMES / sizeof *LENS_OUTCOMES == UMBER_LENS_DISABLED + 1,
               "LENS_OUTCOMES must cover umber_lens_outcome");

typedef struct over_text {
    struct over_text *next;
    size_t used;
    size_t capacity;
    char bytes[];
} over_text;

struct umber_overlay_sink {
    umber *g;
};

typedef struct overlay {
    umber_overlay_draw draw;
    void *data;
    umber_overlay_sink sink;
    umber_command *commands;
    uint32_t count;
    uint32_t capacity;
    int32_t *clips;
    uint32_t clip_count;
    uint32_t clip_capacity;
    over_text *texts;
    bool starved;
    umber_record *kept[KEPT_RECORDS];
    enum { KEPT_NONE, KEPT_WAITING, KEPT_FINISHED } state[KEPT_RECORDS];
    uint32_t next;
} overlay;

typedef struct frame_overlay {
    umber_overlay_view view;
    uint64_t intake_ns;
    uint64_t polled_ns;
    uint64_t waited_ns;
} frame_overlay;

typedef struct overflow_set {
    uint32_t *ids;
    uint32_t *table;
    uint32_t count;
    uint32_t capacity;
    uint32_t table_cap;
    uint64_t frame;
    bool valid;
    bool incomplete;
} overflow_set;

typedef struct occ_box {
    float x0;
    float y0;
    float x1;
    float y1;
    float r[4];
    bool flat_corners;
} occ_box;

typedef struct mat_map_entry {
    uint32_t src;
    uint32_t dst;
} mat_map_entry;

enum {
    CMD_SKIPPED = 1u << 0,
    CMD_LEGACY_GLASS = 1u << 1,
    CMD_PAINT = 1u << 2,
};

typedef struct cmd_meta {
    uint32_t inst_first;
    uint32_t inst_count;
    uint16_t plane;
    uint8_t reflect;
    uint8_t flags;
    int8_t lens_idx;
} cmd_meta;

_Static_assert(offsetof(umber_command, text) == 72, "umber_command prefix must be 72 padding-free bytes");
_Static_assert(sizeof(umber_lens) == 68, "umber_lens must have no padding");
_Static_assert(sizeof(umber_material_light) == 44, "umber_material_light must have no padding");
_Static_assert(sizeof(umber_studio) == 232, "umber_studio must have no padding");
_Static_assert(sizeof(umber_material) == 200 && offsetof(umber_material, flags) == 196,
               "umber_material must have no padding");
_Static_assert(sizeof(umber_material_placement) == 88, "umber_material_placement must have no padding");

typedef struct clear_fold {
    uint32_t orig_clear_rgba;
    uint32_t clear_rgba;
    uint32_t folded_cmd;
    bool folded_eager;
    bool defer;
    uint32_t deferred_rgba;
    float cover[2];
    umber_element_cost *ec;
    uint64_t other_fill_pixels;
    uint64_t other_fill_vp_pixels;
    uint64_t other_ec_pixels;
} clear_fold;

typedef struct plan_cache {
    bool valid;
    uint64_t h0;
    uint64_t h1;
    uint32_t cmd_count;
    uint32_t clip_count;
    uint32_t lens_count;
    uint32_t mat_count;
    uint32_t pl_count;
    uint32_t clear_rgba;
    bool has_studio;
    uint64_t atlas_gen;
    uint64_t run_epoch;
    uint64_t images_gen;
    uint64_t image_loss_gen;
    umber_glass glass;
    umber_text_optics text_optics;
    bool text_continuous;
    bool text_quarter;
    uint32_t faults;
    uint32_t opt_disable;
    uint32_t max_w;
    uint32_t max_h;
    int tw;
    int th;
    bool split;
    bool no_lenses;
    bool no_blur;
    bool compact_batch;
    bool dynamic_extent;
    bool background;
    clear_fold cf;
    uint32_t own_instances;
    uint32_t instances;
    uint32_t backdrop_passes;
    uint32_t backdrop_instances;
    uint32_t lenses;
    uint32_t lens_fallbacks;
    uint32_t texts_past_box;
    uint32_t glyphs_drawn;
    uint32_t instances_before_opt;
    uint32_t instances_after_opt;
    uint16_t tile_mask;
    uint32_t atlas_hits;
    uint32_t run_hits;
    uint64_t plan_generation;
} plan_cache;

struct umber {
    uint64_t id;
    umber_backend *backend;
    umber_text *text;
    umber_instance *instances;
    uint8_t *inst_kinds;
    uint32_t instance_capacity;
    uint32_t instance_count;
    umber_instance *opt_instances;
    uint8_t *opt_kinds;
    uint32_t opt_instance_capacity;
    umber_op *ops;
    uint32_t op_capacity;
    uint32_t op_count;
    uint32_t main_op;
    uint32_t main_instances;
    uint32_t orig_clear_rgba;
    umber_op *opt_ops;
    uint32_t opt_op_capacity;
    cmd_meta *cmd_meta;
    uint32_t cmd_meta_capacity;
    occ_box *opt_occs;
    uint8_t *opt_skip;
    uint32_t opt_skip_capacity;
    umber_instance *batch_tmp;
    uint8_t *batch_kinds;
    uint32_t batch_tmp_capacity;
    umber_placed *placed;
    int placed_capacity;
    umber_gpu_material *materials;
    uint32_t material_capacity;
    uint32_t material_count;
    mat_map_entry *mat_map;
    uint32_t mat_map_cap;
    uint32_t mat_map_count;
    uint32_t *mat_compact;
    uint32_t mat_compact_capacity;
    umber_gpu_studio studio;
    bool has_materials;
    bool images[UMBER_IMAGES + 1];
    bool image_opaque[UMBER_IMAGES + 1];
    int image_w[UMBER_IMAGES + 1];
    int image_h[UMBER_IMAGES + 1];
    uint64_t image_bytes; /* uploaded since the last visible frame */
    uint64_t images_generation;
    uint64_t atlas_generation;
    uint64_t plan_gen_seq;
    plan_cache plan_cache;
    umber_glass glass;
    umber_text_optics text_optics;
    bool text_continuous;
    bool text_quarter;
    uint32_t recording;
    uint32_t faults;
    uint32_t opt_disable;
    uint16_t elem_hash[ELEM_HASH_CAP];
    bool elem_hash_used;
    bool elem_hash_frame_valid;
    uint64_t elem_hash_frame;
    uint32_t elem_hash_count;
    uint64_t measure_ns;
    uint64_t frame_placement_ns;
    umber_diagnostics diag[2];
    bool diag_valid[2];
    umber_record *last; /* last unfinished visible draw's record, for umber_finish(g, NULL) */
    uint64_t last_visible_frame;
    bool last_visible_valid;
    struct {
        bool valid;
        uint64_t frame;
    } poll_live[2][32];
    umber_record scratch[2]; /* fallback records when caller passes NULL (front, background) */
    overflow_set overflow[2]; /* latest submitted overflow set per lane (0: visible, 1: background) */
    overflow_set overflow_staging; /* in-progress draw scratch; swapped on submission success */
    overlay over;
    char error[256];
};

static _Atomic uint64_t next_core_id;

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void overlay_free(overlay *o);

umber *umber_open(umber_backend *backend, const umber_face *faces, int face_count, char *why, size_t why_size) {
    if (backend != NULL && backend->core != NULL) {
        snprintf(why, why_size, "the backend already has an attached core");
        return NULL;
    }
    umber *g = calloc(1, sizeof *g);
    if (g == NULL) {
        snprintf(why, why_size, "no memory for umber");
        return NULL;
    }
    g->id = atomic_fetch_add_explicit(&next_core_id, 1, memory_order_relaxed) + 1;
    g->text_optics = umber_text_optics_default();
    g->text = umber_text_open(faces, face_count, why, why_size);
    if (g->text == NULL) {
        umber_close(g);
        return NULL;
    }
    g->backend = backend;
    if (backend != NULL) {
        backend->core = g;
    }
    return g;
}

int umber_faces(umber *g, const umber_face *faces, int face_count) {
    char why[256] = "";
    umber_text *t = umber_text_open(faces, face_count, why, sizeof why);
    if (t == NULL) {
        snprintf(g->error, sizeof g->error, "%s", why);
        return 0;
    }
    umber_text_close(g->text);
    g->text = t;
    umber_text_set_continuous(g->text, g->text_continuous);
    umber_text_set_quarter(g->text, g->text_quarter);
    g->plan_cache.valid = false;
    g->atlas_generation = umber_text_atlas_generation(t);
    if (g->backend != NULL) {
        g->backend->atlas_generation++;
    }
    return 1;
}

uint64_t umber_atlas_generation(umber_backend *b) {
    if (b->core != NULL) {
        uint64_t generation = umber_text_atlas_generation(b->core->text);
        if (generation != b->core->atlas_generation) {
            b->core->atlas_generation = generation;
            b->atlas_generation++;
        }
    }
    return b->atlas_generation;
}

const uint8_t *umber_atlas_pixels(umber_backend *b, int32_t dirty[4], int32_t rects[UMBER_ATLAS_DIRTY_MAX][4],
                                  uint32_t *rect_count) {
    if (b->core == NULL) {
        if (dirty != NULL) {
            memset(dirty, 0, 4 * sizeof *dirty);
        }
        if (rect_count != NULL) {
            *rect_count = 0;
        }
        return NULL;
    }
    return umber_text_atlas(b->core->text, dirty, rects, rect_count);
}

umber_material umber_default_material(void) {
    return (umber_material){
        .base_colour = {1.0f, 1.0f, 1.0f, 1.0f},
        .roughness = 0.15f,
        .frost_space = UMBER_FROST_LINEAR,
        .ior = 1.5f,
        .light_anchor = UMBER_ANCHOR_SCREEN,
        .rim_light_angle = 60.0f,
        .studio_gain = 1.0f,
        .fallback_colour = {0.9f, 0.9f, 0.92f, 1.0f},
    };
}

umber_studio umber_default_studio(void) {
    return (umber_studio){
        .light_count = 2,
        .lights =
            {
                {
                    .dir = {-0.35f, -0.45f, 0.82f},
                    .half_angle_x = 0.42f,
                    .half_angle_y = 0.28f,
                    .radiance = {1.35f, 1.35f, 1.40f},
                },
                {
                    .dir = {0.48f, 0.32f, 0.82f},
                    .half_angle_x = 0.36f,
                    .half_angle_y = 0.24f,
                    .radiance = {0.55f, 0.58f, 0.65f},
                },
            },
        .ambient_zenith = {0.22f, 0.24f, 0.28f},
        .ambient_horizon = {0.14f, 0.15f, 0.17f},
        .ambient_nadir = {0.06f, 0.06f, 0.07f},
        .shadow_dir = {0.0f, 0.5f},
        .shadow_blur_scale = 2.0f,
        .shadow_alpha = 0.25f,
    };
}

umber_material_placement umber_default_placement(uint32_t material) {
    return (umber_material_placement){
        .material = material,
        .opacity = 1.0f,
    };
}

static float scale_axis(float logical, float scale) {
    if (!isfinite(logical) || !isfinite(scale) || scale <= 0.0f) {
        return 0.0f;
    }
    float px = logical * scale;
    if (!isfinite(px)) {
        return 0.0f;
    }
    return px == 0.0f ? 0.0f : px;
}

static int32_t clamp_double_to_i32(double d) {
    if (!isfinite(d)) {
        return 0;
    }
    if (d <= (double)INT32_MIN) {
        return INT32_MIN;
    }
    if (d >= (double)INT32_MAX) {
        return INT32_MAX;
    }
    return (int32_t)d;
}

static int32_t clamp_span_i64_to_i32(int64_t span) {
    if (span <= 0) {
        return 0;
    }
    if (span >= (int64_t)INT32_MAX) {
        return INT32_MAX;
    }
    return (int32_t)span;
}

float umber_snap_edge(float logical, float scale) {
    if (!isfinite(logical) || !isfinite(scale) || scale <= 0.0f) {
        return 0.0f;
    }
    float scaled = logical * scale;
    if (!isfinite(scaled)) {
        return 0.0f;
    }
    float shifted = scaled - 0.5f;
    if (!isfinite(shifted)) {
        return 0.0f;
    }
    float res = ceilf(shifted);
    return res == 0.0f ? 0.0f : res;
}

float umber_snap_text_scale(float raw_density, float max_logical_extent, float previous_scale) {
    bool prev_valid = isfinite(previous_scale) && previous_scale > 0.0f;
    if (!isfinite(raw_density) || raw_density <= 0.0f) {
        return prev_valid ? previous_scale : 1.0f;
    }
    if (!isfinite(max_logical_extent) || max_logical_extent <= 120.0f) {
        return prev_valid ? previous_scale : raw_density;
    }
    double scaled = (double)raw_density * 120.0;
    if (!isfinite(scaled)) {
        return raw_density;
    }
    double step = round(scaled);
    if (step < 1.0) {
        step = 1.0;
    }
    double snapped = step / 120.0;
    double tol = 0.5 / (double)max_logical_extent + 1e-5;
    if (fabs((double)raw_density - snapped) <= tol) {
        return (float)snapped;
    }
    return raw_density;
}

umber_rect umber_snap_rect(float x, float y, float w, float h, float scale_x, float scale_y) {
    umber_rect empty = {0.0f, 0.0f, 0.0f, 0.0f};
    if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) || !isfinite(scale_x) || !isfinite(scale_y) ||
        scale_x <= 0.0f || scale_y <= 0.0f || w <= 0.0f || h <= 0.0f) {
        return empty;
    }
    float rx = x + w;
    float by = y + h;
    if (!isfinite(rx) || !isfinite(by) || !isfinite(x * scale_x) || !isfinite(y * scale_y) || !isfinite(rx * scale_x) ||
        !isfinite(by * scale_y)) {
        return empty;
    }
    float x0 = umber_snap_edge(x, scale_x);
    float y0 = umber_snap_edge(y, scale_y);
    float x1 = umber_snap_edge(rx, scale_x);
    float y1 = umber_snap_edge(by, scale_y);
    float sw = x1 - x0;
    float sh = y1 - y0;
    if (!isfinite(sw) || !isfinite(sh) || sw <= 0.0f || sh <= 0.0f) {
        return empty;
    }
    return (umber_rect){x0, y0, sw, sh};
}

void umber_snap_clip(float x, float y, float w, float h, float scale_x, float scale_y, int32_t out_clip[4]) {
    if (out_clip == NULL) {
        return;
    }
    umber_rect r = umber_snap_rect(x, y, w, h, scale_x, scale_y);
    if (r.w <= 0.0f || r.h <= 0.0f) {
        out_clip[0] = 0;
        out_clip[1] = 0;
        out_clip[2] = 0;
        out_clip[3] = 0;
        return;
    }
    int32_t x0 = clamp_double_to_i32((double)r.x);
    int32_t y0 = clamp_double_to_i32((double)r.y);
    int32_t x1 = clamp_double_to_i32((double)r.x + (double)r.w);
    int32_t y1 = clamp_double_to_i32((double)r.y + (double)r.h);
    out_clip[0] = x0;
    out_clip[1] = y0;
    out_clip[2] = clamp_span_i64_to_i32((int64_t)x1 - (int64_t)x0);
    out_clip[3] = clamp_span_i64_to_i32((int64_t)y1 - (int64_t)y0);
}

void umber_logical_to_pixel(float logical_x, float logical_y, float scale_x, float scale_y, float *out_x,
                            float *out_y) {
    if (out_x != NULL) {
        *out_x = scale_axis(logical_x, scale_x);
    }
    if (out_y != NULL) {
        *out_y = scale_axis(logical_y, scale_y);
    }
}

int umber_rect_contains_pixel(umber_rect rect, float px, float py) {
    if (!isfinite(rect.x) || !isfinite(rect.y) || !isfinite(rect.w) || !isfinite(rect.h) || !isfinite(px) ||
        !isfinite(py) || rect.w <= 0.0f || rect.h <= 0.0f) {
        return 0;
    }
    double x0 = (double)rect.x;
    double y0 = (double)rect.y;
    double x1 = x0 + (double)rect.w;
    double y1 = y0 + (double)rect.h;
    return (double)px >= x0 && (double)px < x1 && (double)py >= y0 && (double)py < y1 ? 1 : 0;
}

void umber_glass_mode(umber *g, umber_glass mode) {
    if (mode == UMBER_GLASS_FULL || mode == UMBER_GLASS_REDUCED || mode == UMBER_GLASS_FALLBACK) {
        g->glass = mode;
        g->plan_cache.valid = false;
    }
}

umber_text_optics umber_text_optics_default(void) {
    return (umber_text_optics){
        .gamma = 1.6f,
        .contrast = 0.35f,
    };
}

void umber_set_text_optics(umber *g, umber_text_optics optics) {
    if (g == NULL) {
        return;
    }
    umber_text_optics def = umber_text_optics_default();
    float gamma = isfinite(optics.gamma) ? fminf(fmaxf(optics.gamma, 1.0f), 3.0f) : def.gamma;
    float contrast = isfinite(optics.contrast) ? fminf(fmaxf(optics.contrast, 0.0f), 1.0f) : def.contrast;
    g->text_optics = (umber_text_optics){
        .gamma = gamma,
        .contrast = contrast == 0.0f ? 0.0f : contrast,
    };
    g->plan_cache.valid = false;
}

umber_text_optics umber_text_optics_get(const umber *g) {
    return g != NULL ? g->text_optics : umber_text_optics_default();
}

void umber_set_text_continuous(umber *g, bool continuous) {
    if (g == NULL) {
        return;
    }
    g->text_continuous = continuous;
    if (g->text != NULL) {
        umber_text_set_continuous(g->text, continuous);
    }
}

void umber_set_text_quarter(umber *g, bool enabled) {
    if (g != NULL) {
        g->text_quarter = enabled;
        umber_text_set_quarter(g->text, enabled);
    }
}

bool umber_text_continuous(const umber *g) {
    return g != NULL && g->text_continuous;
}

void umber_recording(umber *g, uint32_t what) {
    g->recording = what & (UMBER_RECORD_ELEMENTS | UMBER_RECORD_PASSES | UMBER_RECORD_LENSES | UMBER_RECORD_KINDS |
                           UMBER_RECORD_VIEWPORT_AREA | UMBER_RECORD_DIAGNOSTICS);
}

void umber_faults(umber *g, uint32_t faults) {
    g->faults = faults & (UMBER_FAULT_UNDITHERED | UMBER_FAULT_COARSE | UMBER_FAULT_ALIASED | UMBER_FAULT_UNBLURRED);
    g->plan_cache.valid = false;
}

void umber_optimizer(umber *g, uint32_t disable_mask) {
    if (g != NULL) {
        g->opt_disable = disable_mask & UMBER_OPT_ALL_DISABLE;
        g->plan_cache.valid = false;
    }
}

uint32_t umber_optimizer_disabled(const umber *g) {
    return g != NULL ? g->opt_disable : 0u;
}

static void overflow_free(overflow_set *s) {
    free(s->ids);
    free(s->table);
    memset(s, 0, sizeof *s);
}

void umber_close(umber *g) {
    if (g == NULL) {
        return;
    }
    if (g->backend != NULL) {
        g->backend->core = NULL;
        g->backend->atlas_generation++;
    }
    overlay_free(&g->over);
    umber_text_close(g->text);
    free(g->instances);
    free(g->inst_kinds);
    free(g->opt_instances);
    free(g->opt_kinds);
    free(g->ops);
    free(g->opt_ops);
    free(g->cmd_meta);
    free(g->opt_occs);
    free(g->opt_skip);
    free(g->batch_tmp);
    free(g->batch_kinds);
    free(g->placed);
    free(g->materials);
    free(g->mat_map);
    free(g->mat_compact);
    overflow_free(&g->overflow[0]);
    overflow_free(&g->overflow[1]);
    overflow_free(&g->overflow_staging);
    free(g);
}

const char *umber_error(const umber *g) {
    return g->error;
}

void umber_backend_close(umber_backend *backend) {
    if (backend != NULL) {
        backend->ops->destroy(backend);
    }
}

static umber_target *offscreen(umber_backend *backend, int w, int h, int background, char *why, size_t why_size) {
    if (w < 1 || h < 1) {
        snprintf(why, why_size, "a target of %dx%d pixels", w, h);
        return NULL;
    }
    return backend->ops->offscreen(backend, w, h, background, why, why_size);
}

umber_target *umber_offscreen_target(umber_backend *backend, int w, int h, char *why, size_t why_size) {
    return offscreen(backend, w, h, 0, why, why_size);
}

umber_target *umber_background_target(umber_backend *backend, int w, int h, char *why, size_t why_size) {
    return offscreen(backend, w, h, 1, why, why_size);
}

int umber_target_resize(umber_target *t, int w, int h) {
    return w >= 1 && h >= 1 && t->backend->ops->resize(t, w, h);
}

void umber_target_size(const umber_target *t, int *w, int *h) {
    t->backend->ops->size(t, w, h);
}
void umber_target_capture(umber_target *t) {
    t->backend->ops->capture(t);
}
int umber_target_captured(const umber_target *t, int *w, int *h) {
    return t->backend->ops->captured(t, w, h);
}
int umber_target_read(umber_target *t, uint8_t *rgba, size_t capacity) {
    return t->backend->ops->read(t, rgba, capacity);
}
int umber_target_done(umber_target *t) {
    if (t == NULL || t->backend == NULL || t->backend->ops == NULL || t->backend->ops->done == NULL) {
        return 0;
    }
    return t->backend->ops->done(t);
}
int umber_target_ready(umber_target *t) {
    return t->backend->ops->ready(t);
}
int umber_target_wait_presents(umber_target *t, uint32_t max_in_flight, uint64_t timeout_ns) {
    if (t == NULL || t->backend == NULL || t->backend->ops == NULL || t->backend->ops->wait_presents == NULL) {
        return 1;
    }
    return t->backend->ops->wait_presents(t, max_in_flight, timeout_ns);
}
void umber_target_set_stale_check(umber_target *t, umber_stale_check check, void *ctx) {
    if (t != NULL) {
        t->stale_check = check;
        t->stale_ctx = ctx;
    }
}
int umber_background_apart(umber_backend *backend) {
    return backend->ops->apart(backend);
}
int umber_backend_lost(umber_backend *backend) {
    return backend->ops->lost(backend);
}
int umber_backend_query_info(const umber_backend *backend, umber_backend_info *out) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
    if (backend == NULL || out == NULL || backend->ops == NULL) {
        return 0;
    }
    out->max_render_width = backend->max_render_width;
    out->max_render_height = backend->max_render_height;
    out->no_lenses = backend->no_lenses;
    out->no_blur = backend->no_blur;
    out->device_generation = 1u;
    if (backend->ops->info != NULL) {
        backend->ops->info(backend, out);
    } else {
        umber_backend *mut = (umber_backend *)backend;
        out->background_apart = backend->ops->apart != NULL && backend->ops->apart(mut) != 0;
        out->lost = backend->ops->lost != NULL && backend->ops->lost(mut) != 0;
    }
    return 1;
}
int umber_query_backend_info(const umber *g, umber_backend_info *out) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
    if (g == NULL || g->backend == NULL) {
        return 0;
    }
    return umber_backend_query_info(g->backend, out);
}
int umber_device_info(const umber *g, umber_device_identity *out) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
    if (g == NULL || out == NULL || g->backend == NULL || g->backend->ops == NULL ||
        g->backend->ops->device_identity == NULL) {
        return 0;
    }
    if (!g->backend->ops->device_identity(g->backend, out) || out->generation == 0) {
        memset(out, 0, sizeof *out);
        return 0;
    }
    return 1;
}

void umber_target_close(umber_target *t) {
    if (t != NULL) {
        t->backend->ops->close_target(t);
    }
}

static const uint32_t IMAGE_FLAG_MASK = UMBER_IMAGE_OPAQUE | UMBER_IMAGE_TRANSPARENT | UMBER_IMAGE_VOLATILE;

static void release_core_rgba(uint8_t *rgba, void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx) {
    if (rgba == NULL) {
        return;
    }
    if (free_fn != NULL) {
        free_fn(free_ctx, rgba);
    } else {
        free(rgba);
    }
}

static bool scan_rgba_opaque(const uint8_t *rgba, size_t pixels) {
    for (size_t p = 0; p < pixels; p++) {
        if (rgba[4 * p + 3] != 255u) {
            return false;
        }
    }
    return true;
}

static bool image_flags_opaque(const uint8_t *rgba, size_t pixels, uint32_t flags) {
    if ((flags & UMBER_IMAGE_TRANSPARENT) != 0u) {
        return false;
    }
    if ((flags & UMBER_IMAGE_OPAQUE) != 0u) {
        return true;
    }
    return scan_rgba_opaque(rgba, pixels);
}

static void clear_image_slot_meta(umber *g, uint32_t ref) {
    g->images[ref] = false;
    g->image_opaque[ref] = false;
    g->image_w[ref] = 0;
    g->image_h[ref] = 0;
    g->images_generation++;
    g->plan_cache.valid = false;
}

static bool validate_image_upload(umber *g, uint32_t ref, int w, int h, const uint8_t *rgba, uint32_t flags,
                                  size_t *pixels_out, size_t *bytes_out) {
    if (ref < 1 || ref > UMBER_IMAGES || g->backend == NULL) {
        snprintf(g->error, sizeof g->error, "image %u: a backend and a valid image slot are required", ref);
        return false;
    }
    if ((flags & ~IMAGE_FLAG_MASK) != 0u) {
        snprintf(g->error, sizeof g->error, "image %u: unknown flags 0x%x", ref, flags);
        umber_image_drop(g, ref);
        return false;
    }
    size_t pixels = 0;
    size_t rgba_bytes = 0;
    if (rgba == NULL || w < 1 || h < 1 || !umber_base_mul_size((size_t)w, (size_t)h, &pixels) ||
        !umber_base_mul_size(pixels, 4u, &rgba_bytes)) {
        snprintf(g->error, sizeof g->error, "image %u: invalid RGBA dimensions %dx%d", ref, w, h);
        umber_image_drop(g, ref);
        return false;
    }
    *pixels_out = pixels;
    *bytes_out = rgba_bytes;
    return true;
}

int umber_image_ex(umber *g, uint32_t ref, int w, int h, const uint8_t *rgba, uint32_t flags) {
    if (g == NULL) {
        return 0;
    }
    size_t pixels = 0;
    size_t rgba_bytes = 0;
    if (!validate_image_upload(g, ref, w, h, rgba, flags, &pixels, &rgba_bytes)) {
        return 0;
    }
    bool opaque = image_flags_opaque(rgba, pixels, flags);
    int ok = g->backend->ops->image_ex != NULL ? g->backend->ops->image_ex(g->backend, ref, w, h, rgba, flags)
                                               : g->backend->ops->image(g->backend, ref, w, h, rgba);
    if (!ok) {
        snprintf(g->error, sizeof g->error, "image %u: %s", ref, g->backend->ops->error(g->backend));
        clear_image_slot_meta(g, ref); /* a failed replacement leaves the slot empty */
        return 0;
    }
    g->images[ref] = true;
    g->image_opaque[ref] = opaque;
    g->image_w[ref] = w;
    g->image_h[ref] = h;
    g->image_bytes += (uint64_t)rgba_bytes;
    g->images_generation++;
    g->plan_cache.valid = false;
    return 1;
}

int umber_image(umber *g, uint32_t ref, int w, int h, const uint8_t *rgba) {
    return umber_image_ex(g, ref, w, h, rgba, 0u);
}

int umber_image_take(umber *g, uint32_t ref, int w, int h, uint8_t *rgba, void (*free_fn)(void *ctx, uint8_t *rgba),
                     void *free_ctx, uint32_t flags) {
    if (g == NULL) {
        release_core_rgba(rgba, free_fn, free_ctx);
        return 0;
    }
    size_t pixels = 0;
    size_t rgba_bytes = 0;
    if (!validate_image_upload(g, ref, w, h, rgba, flags, &pixels, &rgba_bytes)) {
        release_core_rgba(rgba, free_fn, free_ctx);
        return 0;
    }
    bool opaque = image_flags_opaque(rgba, pixels, flags);
    int ok = 0;
    if (g->backend->ops->image_take != NULL) {
        ok = g->backend->ops->image_take(g->backend, ref, w, h, rgba, free_fn, free_ctx, flags);
    } else {
        ok = g->backend->ops->image_ex != NULL ? g->backend->ops->image_ex(g->backend, ref, w, h, rgba, flags)
                                               : g->backend->ops->image(g->backend, ref, w, h, rgba);
        release_core_rgba(rgba, free_fn, free_ctx);
    }
    if (!ok) {
        snprintf(g->error, sizeof g->error, "image %u: %s", ref, g->backend->ops->error(g->backend));
        clear_image_slot_meta(g, ref);
        return 0;
    }
    g->images[ref] = true;
    g->image_opaque[ref] = opaque;
    g->image_w[ref] = w;
    g->image_h[ref] = h;
    g->image_bytes += (uint64_t)rgba_bytes;
    g->images_generation++;
    g->plan_cache.valid = false;
    return 1;
}

int umber_image_subrect(umber *g, uint32_t ref, int x, int y, int w, int h, const uint8_t *rgba, uint32_t flags) {
    if (g == NULL) {
        return 0;
    }
    if (ref < 1 || ref > UMBER_IMAGES || g->backend == NULL || !umber_has_image(g, ref)) {
        snprintf(g->error, sizeof g->error, "image %u: subrect requires a resident image slot", ref);
        return 0;
    }
    if ((flags & ~IMAGE_FLAG_MASK) != 0u) {
        snprintf(g->error, sizeof g->error, "image %u: unknown flags 0x%x", ref, flags);
        return 0;
    }
    size_t pixels = 0;
    size_t rgba_bytes = 0;
    if (rgba == NULL || x < 0 || y < 0 || w < 1 || h < 1 || (int64_t)x + (int64_t)w > (int64_t)g->image_w[ref] ||
        (int64_t)y + (int64_t)h > (int64_t)g->image_h[ref] || !umber_base_mul_size((size_t)w, (size_t)h, &pixels) ||
        !umber_base_mul_size(pixels, 4u, &rgba_bytes)) {
        snprintf(g->error, sizeof g->error, "image %u: subrect (%d,%d %dx%d) out of bounds for %dx%d", ref, x, y, w, h,
                 g->image_w[ref], g->image_h[ref]);
        return 0;
    }
    if (g->backend->ops->image_subrect == NULL) {
        snprintf(g->error, sizeof g->error, "image %u: backend does not support subrect updates", ref);
        return 0;
    }
    if (!g->backend->ops->image_subrect(g->backend, ref, x, y, w, h, rgba, flags)) {
        snprintf(g->error, sizeof g->error, "image %u: %s", ref, g->backend->ops->error(g->backend));
        return 0;
    }
    bool whole = x == 0 && y == 0 && w == g->image_w[ref] && h == g->image_h[ref];
    if ((flags & UMBER_IMAGE_TRANSPARENT) != 0u) {
        g->image_opaque[ref] = false;
    } else if ((flags & UMBER_IMAGE_OPAQUE) != 0u) {
        if (whole) {
            g->image_opaque[ref] = true;
        }
    } else if (whole || g->image_opaque[ref]) {
        g->image_opaque[ref] = scan_rgba_opaque(rgba, pixels);
    }
    g->image_bytes += (uint64_t)rgba_bytes;
    g->images_generation++;
    g->plan_cache.valid = false;
    return 1;
}

int umber_image_was_lost(const umber *g, uint32_t ref) {
    if (g == NULL || ref < 1 || ref > UMBER_IMAGES || g->backend == NULL || g->backend->ops->image_lost == NULL) {
        return 0;
    }
    return g->backend->ops->image_lost(g->backend, ref) != 0;
}

int umber_has_image(const umber *g, uint32_t ref) {
    if (g == NULL || ref < 1 || ref > UMBER_IMAGES || !g->images[ref]) {
        return 0;
    }
    if (g->backend != NULL && g->backend->ops->image_lost != NULL && g->backend->ops->image_lost(g->backend, ref)) {
        return 0;
    }
    return 1;
}

void umber_image_drop(umber *g, uint32_t ref) {
    if (g == NULL || ref < 1 || ref > UMBER_IMAGES || g->backend == NULL) {
        return;
    }
    bool was_lost = g->backend->ops->image_lost != NULL && g->backend->ops->image_lost(g->backend, ref) != 0;
    if (!g->images[ref] && !was_lost) {
        return;
    }
    g->backend->ops->drop_image(g->backend, ref);
    clear_image_slot_meta(g, ref);
}

static bool text_size(float size) {
    return size > 0 && (double)size <= INT_MAX;
}

bool umber_measure_checked(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family,
                           float wrap, uint32_t *breaks, uint32_t capacity, umber_extent *out) {
    if (g == NULL || !text_size(size) || !isfinite(wrap) || length > INT_MAX || (text == NULL && length != 0) ||
        (breaks == NULL && capacity != 0)) {
        return false;
    }
    bool timed = (g->recording & UMBER_RECORD_DIAGNOSTICS) != 0;
    uint64_t t0 = timed ? now_ns() : 0;
    bool ok = umber_text_measure(g->text, text != NULL ? text : "", length, size, weight, family, wrap, breaks,
                                 capacity, out);
    if (timed) {
        g->measure_ns += now_ns() - t0;
    }
    if (!ok) {
        snprintf(g->error, sizeof g->error, "%s", umber_text_error(g->text));
        return false;
    }
    return true;
}

umber_extent umber_measure(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family,
                           float wrap, uint32_t *breaks, uint32_t capacity) {
    umber_extent out = {0};
    umber_measure_checked(g, text, length, size, weight, family, wrap, breaks, capacity, &out);
    return out;
}

bool umber_text_hit(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family, float x,
                    umber_text_hit_result *out) {
    if (g == NULL || out == NULL || !text_size(size) || !isfinite(x) || length > INT_MAX ||
        (text == NULL && length != 0)) {
        return false;
    }
    if (!umber_text_query_hit(g->text, text != NULL ? text : "", length, size, weight, family, x, out)) {
        const char *err = umber_text_error(g->text);
        if (err != NULL) {
            snprintf(g->error, sizeof g->error, "%s", err);
        }
        return false;
    }
    return true;
}

bool umber_text_caret(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family,
                      uint32_t byte_offset, umber_text_caret_rect *out) {
    if (g == NULL || out == NULL || !text_size(size) || length > INT_MAX || (text == NULL && length != 0)) {
        return false;
    }
    if (!umber_text_query_caret(g->text, text != NULL ? text : "", length, size, weight, family, byte_offset, out)) {
        const char *err = umber_text_error(g->text);
        if (err != NULL) {
            snprintf(g->error, sizeof g->error, "%s", err);
        }
        return false;
    }
    return true;
}

uint32_t umber_text_selection_rects(umber *g, const char *text, uint32_t length, float size, int weight,
                                    uint32_t family, uint32_t start_byte, uint32_t end_byte,
                                    umber_text_sel_rect *out_rects, uint32_t capacity) {
    if (g == NULL || !text_size(size) || length > INT_MAX || (text == NULL && length != 0)) {
        return 0;
    }
    uint32_t count = umber_text_query_selection(g->text, text != NULL ? text : "", length, size, weight, family,
                                                start_byte, end_byte, out_rects, capacity);
    const char *err = umber_text_error(g->text);
    if (err != NULL) {
        snprintf(g->error, sizeof g->error, "%s", err);
    }
    return count;
}

static inline float fast_minf(float a, float b) {
    return a < b ? a : b;
}

static inline float fast_maxf(float a, float b) {
    return a > b ? a : b;
}

static inline float fast_floorf(float v) {
    if (v >= -2147483520.0f && v <= 2147483520.0f) {
        int iv = (int)v;
        return (float)(iv - (v < (float)iv));
    }
    return floorf(v);
}

static inline float fast_ceilf(float v) {
    if (v >= -2147483520.0f && v <= 2147483520.0f) {
        int iv = (int)v;
        return (float)(iv + (v > (float)iv));
    }
    return ceilf(v);
}

static bool ensure_instances(umber *g, uint32_t need) {
    if (need <= g->instance_capacity) {
        return true;
    }
    uint32_t capacity = 0;
    size_t inst_bytes = 0;
    size_t kind_bytes = 0;
    if (!umber_base_grow_cap_u32(g->instance_capacity, need, 4096u, UINT32_MAX, &capacity) ||
        !umber_base_mul_size((size_t)capacity, sizeof *g->instances, &inst_bytes) ||
        !umber_base_mul_size((size_t)capacity, sizeof *g->inst_kinds, &kind_bytes)) {
        return false;
    }
    umber_instance *grown = realloc(g->instances, inst_bytes);
    if (grown == NULL) {
        return false;
    }
    g->instances = grown;
    uint8_t *kinds = realloc(g->inst_kinds, kind_bytes);
    if (kinds == NULL) {
        return false;
    }
    g->inst_kinds = kinds;
    g->instance_capacity = capacity;
    return true;
}

static umber_instance *instance(umber *g) {
    if (g->instance_count == g->instance_capacity) {
        uint32_t needed = 0;
        if (!umber_base_add_u32(g->instance_count, 1u, &needed) || !ensure_instances(g, needed)) {
            return NULL;
        }
    }
    uint32_t idx = g->instance_count++;
    g->inst_kinds[idx] = UMBER_STAT_FILL;
    umber_instance *i = &g->instances[idx];
    memset(i, 0, sizeof *i);
    return i;
}

static umber_op *op(umber *g) {
    if (g->op_count == g->op_capacity) {
        uint32_t needed = 0;
        uint32_t capacity = 0;
        size_t bytes = 0;
        if (!umber_base_add_u32(g->op_count, 1u, &needed) ||
            !umber_base_grow_cap_u32(g->op_capacity, needed, 64u, UINT32_MAX, &capacity) ||
            !umber_base_mul_size((size_t)capacity, sizeof *g->ops, &bytes)) {
            return NULL;
        }
        umber_op *grown = realloc(g->ops, bytes);
        if (grown == NULL) {
            return NULL;
        }
        g->ops = grown;
        g->op_capacity = capacity;
    }
    return &g->ops[g->op_count++];
}

static void straight(uint32_t c, float out[4]) {
    out[0] = (float)(c & 0xff) / 255.0f;
    out[1] = (float)((c >> 8) & 0xff) / 255.0f;
    out[2] = (float)((c >> 16) & 0xff) / 255.0f;
    out[3] = (float)((c >> 24) & 0xff) / 255.0f;
}

static uint32_t overflow_hash(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static void overflow_reset(overflow_set *s) {
    if (s->count > 0) {
        memset(s->table, 0, s->table_cap * sizeof *s->table);
        s->count = 0;
    }
    s->incomplete = false;
}

static void overflow_add(overflow_set *s, uint32_t element) {
    if (s == NULL || element == 0) {
        return;
    }
    uint32_t next_count = 0;
    uint32_t min_table = 0;
    if (!umber_base_add_u32(s->count, 1u, &next_count) || !umber_base_mul_u32(next_count, 2u, &min_table)) {
        s->incomplete = true;
        return;
    }
    if (min_table > s->table_cap) {
        uint32_t nc = 64u;
        size_t table_bytes = 0;
        if ((s->table_cap != 0u && !umber_base_mul_u32(s->table_cap, 2u, &nc)) ||
            !umber_base_mul_size((size_t)nc, sizeof *s->table, &table_bytes)) {
            s->incomplete = true;
            return;
        }
        (void)table_bytes;
        uint32_t *nt = calloc(nc, sizeof *nt);
        if (nt == NULL) {
            s->incomplete = true;
            return;
        }
        uint32_t mask = nc - 1u;
        for (uint32_t i = 0; i < s->count; i++) {
            uint32_t id = s->ids[i];
            uint32_t idx = overflow_hash(id) & mask;
            while (nt[idx] != 0) {
                idx = (idx + 1u) & mask;
            }
            nt[idx] = id;
        }
        free(s->table);
        s->table = nt;
        s->table_cap = nc;
    }
    uint32_t mask = s->table_cap - 1u;
    uint32_t idx = overflow_hash(element) & mask;
    while (s->table[idx] != 0) {
        if (s->table[idx] == element) {
            return;
        }
        idx = (idx + 1u) & mask;
    }
    if (s->count == s->capacity) {
        uint32_t nc = 32u;
        size_t id_bytes = 0;
        if ((s->capacity != 0u && !umber_base_mul_u32(s->capacity, 2u, &nc)) ||
            !umber_base_mul_size((size_t)nc, sizeof *s->ids, &id_bytes)) {
            s->incomplete = true;
            return;
        }
        uint32_t *ne = realloc(s->ids, id_bytes);
        if (ne == NULL) {
            s->incomplete = true;
            return;
        }
        s->ids = ne;
        s->capacity = nc;
    }
    s->table[idx] = element;
    s->ids[s->count++] = element;
}

static overflow_set *overflow_for_frame(umber *g, uint64_t frame) {
    for (int lane = 0; lane < 2; lane++) {
        if (g->overflow[lane].valid && g->overflow[lane].frame == frame) {
            return &g->overflow[lane];
        }
    }
    return NULL;
}

static umber_element_cost *cost_of_hashed(umber_record *r, overflow_set *ov, uint16_t hash[ELEM_HASH_CAP],
                                          bool *hash_used, uint32_t element) {
    if (!(r->recorded & UMBER_RECORD_ELEMENTS)) {
        return NULL;
    }
    uint32_t idx = overflow_hash(element) & (ELEM_HASH_CAP - 1u);
    while (hash[idx] != 0u) {
        umber_element_cost *c = &r->elements[hash[idx] - 1u];
        if (c->element == element) {
            return c;
        }
        idx = (idx + 1u) & (ELEM_HASH_CAP - 1u);
    }
    if (r->element_count == UMBER_MAX_ELEMENTS) {
        r->flags |= UMBER_RECORD_ELEMENTS_OVERFLOW;
        overflow_add(ov, element);
        return NULL;
    }
    uint32_t row = r->element_count++;
    hash[idx] = (uint16_t)(row + 1u);
    *hash_used = true;
    umber_element_cost *c = &r->elements[row];
    memset(c, 0, sizeof *c);
    c->element = element;
    return c;
}

/* Sets I's quad to [x0, x1] x [y0, y1] intersected with I->clip; false if empty. */
static bool place(umber_instance *i, float x0, float y0, float x1, float y1) {
    if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1)) {
        return false;
    }
    x0 = fast_maxf(x0, i->clip[0]);
    y0 = fast_maxf(y0, i->clip[1]);
    x1 = fast_minf(x1, i->clip[2]);
    y1 = fast_minf(y1, i->clip[3]);
    if (!(x1 > x0 && y1 > y0)) {
        return false;
    }
    i->quad[0] = fast_floorf(x0);
    i->quad[1] = fast_floorf(y0);
    i->quad[2] = fast_ceilf(x1);
    i->quad[3] = fast_ceilf(y1);
    return true;
}

static void grow_box(umber_element_cost *c, float x0, float y0, float x1, float y1) {
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    if (c->box[2] > 0) {
        x0 = fminf(x0, c->box[0]);
        y0 = fminf(y0, c->box[1]);
        x1 = fmaxf(x1, c->box[0] + c->box[2]);
        y1 = fmaxf(y1, c->box[1] + c->box[3]);
    }
    c->box[0] = x0;
    c->box[1] = y0;
    c->box[2] = x1 - x0;
    c->box[3] = y1 - y0;
}

typedef struct turn {
    uint32_t until;
    float cosine;
    float sine;
    float cx;
    float cy;
} turn;

static uint32_t span_end(uint32_t k, uint32_t count, uint32_t span) {
    if (k >= count) {
        return count;
    }
    uint32_t rem = count - k - 1;
    return span >= rem ? count : k + 1 + span;
}

static turn turn_of(const umber_command *c, uint32_t k, uint32_t count) {
    umber_lens_turn lt = umber_lens_turn_from_angle(c->p[0], c->x + 0.5f * c->w, c->y + 0.5f * c->h);
    return (turn){
        .until = span_end(k, count, c->ref),
        .cosine = lt.cosine,
        .sine = lt.sine,
        .cx = lt.cx,
        .cy = lt.cy,
    };
}

static bool turns(const umber_command *c) {
    return c->kind != UMBER_TURN && c->kind != UMBER_TEXT;
}

static void turned_bounds(const turn *t, float x0, float y0, float x1, float y1, float out[4]) {
    out[0] = 1e30f;
    out[1] = 1e30f;
    out[2] = -1e30f;
    out[3] = -1e30f;
    for (int corner = 0; corner < 4; corner++) {
        float dx = ((corner & 1) ? x1 : x0) - t->cx;
        float dy = ((corner & 2) ? y1 : y0) - t->cy;
        float x = t->cx + t->cosine * dx - t->sine * dy;
        float y = t->cy + t->sine * dx + t->cosine * dy;
        out[0] = fminf(out[0], x);
        out[1] = fminf(out[1], y);
        out[2] = fmaxf(out[2], x);
        out[3] = fmaxf(out[3], y);
    }
}

static void turned_bounds_f64(const turn *t, double x0, double y0, double x1, double y1, double out[4]) {
    umber_lens_turn lt = {.active = true, .cosine = t->cosine, .sine = t->sine, .cx = t->cx, .cy = t->cy};
    umber_lens_turned_bounds_f64(&lt, x0, y0, x1, y1, out);
}

static bool clip_bounds_f64_shifted(const umber_command *c, const float clip[4], const turn *turned, double ox,
                                    double oy, double grow, float out[4]) {
    if (!isfinite(c->x) || !isfinite(c->y) || !isfinite(c->w) || !isfinite(c->h) || !(c->w > 0.0f && c->h > 0.0f)) {
        return false;
    }
    double cx0 = clip[0], cy0 = clip[1], cx1 = clip[2], cy1 = clip[3];
    if (isfinite(grow)) {
        double bounds[4] = {(double)c->x - grow, (double)c->y - grow, (double)c->x + c->w + grow,
                            (double)c->y + c->h + grow};
        if (turned != NULL) {
            turned_bounds_f64(turned, bounds[0], bounds[1], bounds[2], bounds[3], bounds);
        }
        cx0 = fmax(bounds[0] + ox, cx0);
        cy0 = fmax(bounds[1] + oy, cy0);
        cx1 = fmin(bounds[2] + ox, cx1);
        cy1 = fmin(bounds[3] + oy, cy1);
    }
    if (!(cx1 > cx0 && cy1 > cy0)) {
        return false;
    }
    if (out != NULL) {
        out[0] = (float)floor(cx0);
        out[1] = (float)floor(cy0);
        out[2] = (float)ceil(cx1);
        out[3] = (float)ceil(cy1);
    }
    return true;
}

static bool clip_bounds_f64(const umber_command *c, const float clip[4], const turn *turned, double grow,
                            float out[4]) {
    return isfinite(grow) && clip_bounds_f64_shifted(c, clip, turned, 0.0, 0.0, grow, out);
}

static bool shape_visible_in_clip_grown(const umber_command *c, const float clip[4], const turn *turned, double grow) {
    return clip_bounds_f64(c, clip, turned, grow, NULL);
}

static bool shape_visible_in_clip(const umber_command *c, const float clip[4], const turn *turned) {
    return shape_visible_in_clip_grown(c, clip, turned, 1.0);
}

static umber_stat_kind stat_kind_of(uint16_t kind) {
    switch (kind) {
    case UMBER_GRADIENT:
        return UMBER_STAT_GRADIENT;
    case UMBER_BORDER:
        return UMBER_STAT_BORDER;
    case UMBER_ARC:
        return UMBER_STAT_ARC;
    case UMBER_SHADOW:
        return UMBER_STAT_SHADOW;
    case UMBER_TEXT:
        return UMBER_STAT_GLYPH;
    case UMBER_IMAGE:
        return UMBER_STAT_IMAGE;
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

static uint64_t sat_add_u64(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

static uint64_t span_u64(float a, float b) {
    double lo = floor((double)a);
    double hi = ceil((double)b);
    if (!isfinite(lo) || !isfinite(hi) || hi <= lo) {
        return 0;
    }
    if (lo >= -(double)(INT64_MAX / 2) && hi <= (double)(INT64_MAX / 2)) {
        return (uint64_t)((int64_t)hi - (int64_t)lo);
    }
    double d = hi - lo;
    return (!isfinite(d) || d >= 18446744073709551616.0) ? UINT64_MAX : (uint64_t)d;
}

static uint64_t span_clamped_u64(float a, float b, int limit) {
    double lo = floor((double)a);
    double hi = ceil((double)b);
    if (!isfinite(lo) || !isfinite(hi) || limit <= 0) {
        return 0;
    }
    if (lo < 0.0) {
        lo = 0.0;
    }
    if (hi > (double)limit) {
        hi = (double)limit;
    }
    if (hi <= lo) {
        return 0;
    }
    return (uint64_t)((int64_t)hi - (int64_t)lo);
}

static uint64_t instance_pixels(const umber_instance *i) {
    uint64_t w = span_u64(i->quad[0], i->quad[2]);
    uint64_t h = span_u64(i->quad[1], i->quad[3]);
    return w > 0 && h > UINT64_MAX / w ? UINT64_MAX : w * h;
}

static uint64_t instance_viewport_pixels(const umber_instance *i, int vp_w, int vp_h) {
    uint64_t w = span_clamped_u64(i->quad[0], i->quad[2], vp_w);
    uint64_t h = span_clamped_u64(i->quad[1], i->quad[3], vp_h);
    return w > 0 && h > UINT64_MAX / w ? UINT64_MAX : w * h;
}

static uint64_t plan_lens(const umber_command *c, const umber_lens *lens, const turn *turned, float bulge,
                          float rim_softness, bool legacy_sizing, bool linear_light, bool mitred, uint32_t faults,
                          umber_glass glass, uint32_t max_w, uint32_t max_h, umber_take *t) {
    umber_lens_turn lt = {0};
    if (turned != NULL) {
        lt = (umber_lens_turn){
            .active = true,
            .cosine = turned->cosine,
            .sine = turned->sine,
            .cx = turned->cx,
            .cy = turned->cy,
        };
    }
    umber_lens_estimate est = {0};
    uint64_t cost = umber_lens_plan_geometry(c->x, c->y, c->w, c->h, c->radii, lens, turned != NULL ? &lt : NULL, bulge,
                                             rim_softness, legacy_sizing, mitred, faults, glass, max_w, max_h, &est);
    t->copy_only = est.copy_only;
    t->linear_light = linear_light;
    t->aliased = (faults & UMBER_FAULT_ALIASED) != 0;
    t->factor = est.factor;
    t->sigma = est.sigma;
    t->radius = est.radius;
    memcpy(t->region, est.region, sizeof t->region);
    t->has_rim = est.has_rim;
    t->rim_factor = est.rim_factor;
    t->rim_sigma = est.rim_sigma;
    t->rim_radius = est.rim_radius;
    memcpy(t->rim_region, est.rim_region, sizeof t->rim_region);
    return cost;
}

static const umber_lens *lens_of(const umber_frame *frame, const umber_command *c) {
    return frame->lenses != NULL && c->ref < frame->lens_count ? &frame->lenses[c->ref] : NULL;
}

static const umber_material_placement *placement_of(const umber_frame *frame, const umber_command *c) {
    return frame->placements != NULL && c->ref < frame->placement_count ? &frame->placements[c->ref] : NULL;
}

static const umber_material *material_of(const umber_frame *frame, const umber_material_placement *p) {
    return p != NULL && frame->materials != NULL && p->material < frame->material_count ? &frame->materials[p->material]
                                                                                        : NULL;
}

static float san_finite(float x, float def) {
    return isfinite(x) ? x : def;
}

static float san_clamp(float x, float lo, float hi, float def) {
    return isfinite(x) ? fminf(fmaxf(x, lo), hi) : def;
}

static float san_nonneg(float x) {
    return isfinite(x) && x > 0.0f ? x : 0.0f;
}

static void san_rgba(const float src[4], float dst[4]) {
    for (int i = 0; i < 4; i++) {
        dst[i] = san_clamp(src[i], 0.0f, 1.0f, 0.0f);
    }
}

static float srgb_to_linear_f(float c) {
    float x = san_clamp(c, 0.0f, 1.0f, 0.0f);
    if (x >= 1.0f) {
        return 1.0f;
    }
    return x <= 0.04045f ? x / 12.92f : powf((x + 0.055f) / 1.055f, 2.4f);
}

static float encode_half_angle_trig(float raw_angle) {
    float h = fminf(fmaxf(raw_angle, 0.01f), 0.49f * 3.14159265f);
    return h <= 0.7853981633974483f ? sinf(h) : -cosf(h);
}

static bool placement_folded(const umber_material_placement *p) {
    return isfinite(p->fold) && isfinite(p->waist) && isfinite(p->span) && p->waist > 0.0f && p->span > 0.0f;
}

static bool material_transmissive(const umber_material *m) {
    return m != NULL && san_clamp(m->transmission, 0.0f, 1.0f, 0.0f) > 0.0f;
}

static umber_lens material_lens_view(const umber_material *m, const umber_material_placement *p, float opacity) {
    bool folded = placement_folded(p);
    return (umber_lens){
        .deviation = san_nonneg(m->frost),
        .reach = -san_finite(m->refraction, 0.0f),
        .band = san_nonneg(m->rim_band),
        .scatter = san_nonneg(m->rim_scatter),
        .vivid = san_finite(m->vivid, 0.0f),
        .opacity = opacity,
        .fold = folded ? p->fold : 0.0f,
        .waist = folded ? p->waist : 0.0f,
        .span = folded ? p->span : 1.0f,
        .backdrop = p->backdrop,
        .fallbacks = p->fallbacks,
        .rim_curve = san_clamp(m->rim_curve, 0.0f, 1.0f, 0.0f),
        .reflect_sources = p->reflect_sources,
    };
}

static void pack_studio(const umber_studio *src, umber_gpu_studio *dst) {
    umber_studio def;
    if (src == NULL) {
        def = umber_default_studio();
        src = &def;
    }
    memset(dst, 0, sizeof *dst);
    uint32_t count = src->light_count <= UMBER_MAX_STUDIO_LIGHTS ? src->light_count : UMBER_MAX_STUDIO_LIGHTS;
    for (int i = 0; i < 3; i++) {
        dst->ambient_zenith[i] = san_nonneg(src->ambient_zenith[i]);
        dst->ambient_horizon[i] = san_nonneg(src->ambient_horizon[i]);
        dst->ambient_nadir[i] = san_nonneg(src->ambient_nadir[i]);
    }
    float diff_env[3];
    for (int c = 0; c < 3; c++) {
        diff_env[c] = 0.5f * (dst->ambient_zenith[c] + dst->ambient_horizon[c]);
    }
    for (uint32_t i = 0; i < count; i++) {
        const umber_material_light *l = &src->lights[i];
        float dx = san_finite(l->dir[0], 0.0f);
        float dy = san_finite(l->dir[1], 0.0f);
        float dz = san_finite(l->dir[2], 0.0f);
        float raw_hx = san_nonneg(l->half_angle_x);
        float raw_hy = san_nonneg(l->half_angle_y);
        dst->lights[i].dir_hx[0] = dx;
        dst->lights[i].dir_hx[1] = dy;
        dst->lights[i].dir_hx[2] = dz;
        dst->lights[i].dir_hx[3] = encode_half_angle_trig(raw_hx);
        double rx = (double)san_finite(l->right[0], 0.0f);
        double ry = (double)san_finite(l->right[1], 0.0f);
        double rz = (double)san_finite(l->right[2], 0.0f);
        double rmax = fmax(fabs(rx), fmax(fabs(ry), fabs(rz)));
        if (rmax > 0.0 && isfinite(rmax)) {
            int e = 0;
            frexp(rmax, &e);
            dst->lights[i].right_hy[0] = (float)ldexp(rx, -e);
            dst->lights[i].right_hy[1] = (float)ldexp(ry, -e);
            dst->lights[i].right_hy[2] = (float)ldexp(rz, -e);
        }
        dst->lights[i].right_hy[3] = encode_half_angle_trig(raw_hy);
        dst->lights[i].radiance[0] = san_nonneg(l->radiance[0]);
        dst->lights[i].radiance[1] = san_nonneg(l->radiance[1]);
        dst->lights[i].radiance[2] = san_nonneg(l->radiance[2]);
        float nx = dx, ny = dy, nz = dz;
        float gmax = fmaxf(fabsf(nx), fmaxf(fabsf(ny), fabsf(nz)));
        if (gmax > 1e15f) {
            nx /= gmax;
            ny /= gmax;
            nz /= gmax;
        }
        float len = sqrtf(nx * nx + ny * ny + nz * nz);
        float ndl = fmaxf(len > 1e-7f ? nz / len : 1.0f, 0.0f);
        double solid_d = (4.0 * (double)raw_hx * (double)raw_hy) / 3.14159265;
        float solid =
            isfinite(solid_d) ? (float)fmin(fmax(solid_d, 0.0), 1.0) : (raw_hx > 0.0f && raw_hy > 0.0f ? 1.0f : 0.0f);
        float w = ndl * solid;
        for (int c = 0; c < 3; c++) {
            diff_env[c] += dst->lights[i].radiance[c] * w;
        }
    }
    dst->lights[0].radiance[3] = san_clamp(src->shadow_alpha, 0.0f, 1.0f, 0.0f);
    dst->ambient_zenith[3] = san_finite(src->shadow_dir[0], 0.0f);
    dst->ambient_horizon[3] = san_finite(src->shadow_dir[1], 0.0f);
    dst->ambient_nadir[3] = san_nonneg(src->shadow_blur_scale);
    dst->meta[0] = count;
    memcpy(&dst->meta[1], diff_env, sizeof diff_env);
}

static void pack_material(const umber_material *m, const umber_material_placement *p, umber_gpu_material *dst) {
    memset(dst, 0, sizeof *dst);
    float base_srgb[4], tint_srgb[4], fb_srgb[3];
    san_rgba(m->base_colour, base_srgb);
    float em_str = san_nonneg(m->emission[3]);
    for (int i = 0; i < 3; i++) {
        float em_ch = san_clamp(m->emission[i], 0.0f, 1.0f, 0.0f);
        dst->emission[i] = em_str > 0.0f ? (float)((double)srgb_to_linear_f(em_ch) * (double)em_str) : 0.0f;
    }
    dst->emission[3] = em_str;
    dst->absorption_glow[0] = san_nonneg(m->absorption[0]);
    dst->absorption_glow[1] = san_nonneg(m->absorption[1]);
    dst->absorption_glow[2] = san_nonneg(m->absorption[2]);
    dst->absorption_glow[3] = san_nonneg(m->emission_glow);
    bool tint_ov = p != NULL && (p->flags & UMBER_MATERIAL_FLAG_TINT_OVERRIDE) != 0;
    bool rim_ov = p != NULL && (p->flags & UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE) != 0;
    san_rgba(tint_ov ? p->tint : m->tint, tint_srgb);
    san_rgba(rim_ov ? p->rim_light_colour : m->rim_light_colour, dst->rim_light_colour);
    san_rgba(rim_ov ? p->rim_light_colour2 : m->rim_light_colour2, dst->rim_light_colour2);
    for (int i = 0; i < 3; i++) {
        fb_srgb[i] = san_clamp(m->fallback_colour[i], 0.0f, 1.0f, 0.0f);
    }
    dst->fallback_tail[3] = san_clamp(m->rim_light_tail, 0.0f, 1.0f, 0.0f);
    float metal = san_clamp(m->metallic, 0.0f, 1.0f, 0.0f);
    float rough = san_clamp(m->roughness, 0.0f, 1.0f, 0.15f);
    float rough2 = rough * rough;
    float trans = san_clamp(m->transmission, 0.0f, 1.0f, 0.0f);
    float ior = isfinite(m->ior) && m->ior > 0.0f ? m->ior : 1.5f;
    double ior_d = (double)(ior > 1.0f ? ior : 1.0f);
    double f0_r = (ior_d - 1.0) / (ior_d + 1.0);
    dst->surface[0] = metal;
    dst->surface[1] = 0.5f / (0.02f + 0.55f * rough2);
    dst->surface[2] = trans;
    dst->surface[3] = ior;
    dst->optics[0] = (float)(f0_r * f0_r);
    dst->optics[1] = san_finite(m->refraction, 0.0f);
    dst->optics[2] = san_nonneg(m->rim_band);
    dst->optics[3] = san_clamp(m->rim_curve, 0.0f, 1.0f, 0.0f);
    dst->grade[0] = san_clamp(m->edge_gain, 0.0f, 1.0f, 0.0f);
    dst->grade[1] = san_nonneg(m->rim_scatter);
    dst->grade[2] = san_finite(m->vivid, 0.0f);
    dst->grade[3] = san_nonneg(m->studio_gain);
    dst->depth_rim[0] = san_nonneg(m->elevation);
    dst->depth_rim[1] = san_finite(m->bulge, 0.0f);
    dst->depth_rim[2] = san_nonneg(m->rim_light_width);
    dst->depth_rim[3] = san_finite(rim_ov ? p->rim_light_angle : m->rim_light_angle, 0.0f);
    uint32_t flags = m->flags & (UMBER_MATERIAL_FLAG_EXACT | UMBER_MATERIAL_FLAG_ANCHOR_ELEMENT |
                                 UMBER_MATERIAL_FLAG_MITRED_CORNERS);
    if (m->frost_space == UMBER_FROST_EXACT) {
        flags |= UMBER_MATERIAL_FLAG_EXACT;
    }
    if (m->light_anchor == UMBER_ANCHOR_ELEMENT) {
        flags |= UMBER_MATERIAL_FLAG_ANCHOR_ELEMENT;
    }
    bool has_abs = dst->absorption_glow[0] > 0.0f || dst->absorption_glow[1] > 0.0f || dst->absorption_glow[2] > 0.0f;
    bool shaded = dst->grade[3] > 0.0f || metal > 0.0f || em_str > 0.0f;
    bool base_lin = shaded || trans > 0.0f;
    bool fb_lin = shaded || has_abs;
    bool exact = (flags & UMBER_MATERIAL_FLAG_EXACT) != 0;
    for (int i = 0; i < 3; i++) {
        dst->base_colour[i] = base_lin ? srgb_to_linear_f(base_srgb[i]) : base_srgb[i];
        dst->fallback_tail[i] = fb_lin ? srgb_to_linear_f(fb_srgb[i]) : fb_srgb[i];
        dst->tint[i] = (exact ? tint_srgb[i] : srgb_to_linear_f(tint_srgb[i])) * tint_srgb[3];
    }
    dst->base_colour[3] = base_srgb[3];
    dst->tint[3] = tint_srgb[3];
    dst->meta[0] = flags;
    float rim_soft = san_nonneg(m->rim_softness);
    memcpy(&dst->meta[1], &rim_soft, sizeof rim_soft);
    double dome_rb = (double)dst->optics[1] * (double)dst->depth_rim[1];
    float rb_f = (isfinite(dome_rb) && fabs(dome_rb) <= (double)FLT_MAX && dome_rb != 0.0) ? (float)dome_rb : 0.0f;
    float inv_rough_norm = 1.0f / (1.0f + 2.5f * rough2);
    memcpy(&dst->meta[2], &rb_f, sizeof rb_f);
    memcpy(&dst->meta[3], &inv_rough_norm, sizeof inv_rough_norm);
}

static bool append_gpu_material(umber *g, const umber_gpu_material *row, const umber_studio *studio,
                                uint32_t *out_idx) {
    if (g->material_count >= MAX_GPU_MATERIALS) {
        snprintf(g->error, sizeof g->error, "the frame's materials: too many entries");
        return false;
    }
    if (g->material_count == g->material_capacity) {
        uint32_t cap = 0;
        size_t bytes = 0;
        if (!umber_base_grow_cap_u32(g->material_capacity, g->material_count + 1u, 64u, MAX_GPU_MATERIALS, &cap) ||
            !umber_base_mul_size((size_t)cap, sizeof *g->materials, &bytes)) {
            snprintf(g->error, sizeof g->error, "the frame's materials: no memory");
            return false;
        }
        umber_gpu_material *grown = realloc(g->materials, bytes);
        if (grown == NULL) {
            snprintf(g->error, sizeof g->error, "the frame's materials: no memory");
            return false;
        }
        g->materials = grown;
        g->material_capacity = cap;
    }
    if (!g->has_materials) {
        pack_studio(studio, &g->studio);
        g->has_materials = true;
    }
    uint32_t idx = g->material_count++;
    g->materials[idx] = *row;
    *out_idx = idx;
    return true;
}

static void mat_map_reset(umber *g) {
    if (g->mat_map_count > 0) {
        memset(g->mat_map, 0, (size_t)g->mat_map_cap * sizeof *g->mat_map);
        g->mat_map_count = 0;
    }
}

static bool mat_map_grow(umber *g) {
    uint32_t nc = 64u;
    size_t bytes = 0;
    if ((g->mat_map_cap != 0u && !umber_base_mul_u32(g->mat_map_cap, 2u, &nc)) ||
        !umber_base_mul_size((size_t)nc, sizeof *g->mat_map, &bytes)) {
        snprintf(g->error, sizeof g->error, "the frame's materials: no memory");
        return false;
    }
    (void)bytes;
    mat_map_entry *nm = calloc(nc, sizeof *nm);
    if (nm == NULL) {
        snprintf(g->error, sizeof g->error, "the frame's materials: no memory");
        return false;
    }
    uint32_t mask = nc - 1u;
    for (uint32_t i = 0; i < g->mat_map_cap; i++) {
        if (g->mat_map[i].src == 0) {
            continue;
        }
        uint32_t slot = overflow_hash(g->mat_map[i].src - 1u) & mask;
        while (nm[slot].src != 0) {
            slot = (slot + 1u) & mask;
        }
        nm[slot] = g->mat_map[i];
    }
    free(g->mat_map);
    g->mat_map = nm;
    g->mat_map_cap = nc;
    return true;
}

static bool resolve_base_material(umber *g, const umber_frame *frame, uint32_t src_idx, uint32_t *out_idx) {
    uint32_t key = src_idx + 1u;
    if (g->mat_map_cap > 0) {
        uint32_t mask = g->mat_map_cap - 1u;
        uint32_t slot = overflow_hash(src_idx) & mask;
        while (g->mat_map[slot].src != 0) {
            if (g->mat_map[slot].src == key) {
                *out_idx = g->mat_map[slot].dst;
                return true;
            }
            slot = (slot + 1u) & mask;
        }
    }
    if ((g->mat_map_count + 1u) * 2u > g->mat_map_cap && !mat_map_grow(g)) {
        return false;
    }
    umber_gpu_material row;
    pack_material(&frame->materials[src_idx], NULL, &row);
    uint32_t dst_idx = 0;
    if (!append_gpu_material(g, &row, frame->studio, &dst_idx)) {
        return false;
    }
    uint32_t mask = g->mat_map_cap - 1u;
    uint32_t slot = overflow_hash(src_idx) & mask;
    while (g->mat_map[slot].src != 0) {
        slot = (slot + 1u) & mask;
    }
    g->mat_map[slot] = (mat_map_entry){.src = key, .dst = dst_idx};
    g->mat_map_count++;
    *out_idx = dst_idx;
    return true;
}

static bool validate_frame_materials(umber *g, const umber_frame *frame) {
    if (frame->material_count == 0) {
        return true;
    }
    if (frame->materials == NULL) {
        snprintf(g->error, sizeof g->error, "the frame's materials: NULL table with non-zero count");
        return false;
    }
    if (frame->material_count > MAX_GPU_MATERIALS) {
        snprintf(g->error, sizeof g->error, "the frame's materials: too many entries");
        return false;
    }
    return true;
}

static bool compact_used_materials(umber *g) {
    if (!g->has_materials) {
        return true;
    }
    if (g->material_count == 0) {
        g->has_materials = false;
        return true;
    }
    if (g->material_count > g->mat_compact_capacity) {
        size_t bytes = 0;
        if (!umber_base_mul_size((size_t)g->material_count, sizeof *g->mat_compact, &bytes)) {
            return false;
        }
        uint32_t *grown = realloc(g->mat_compact, bytes);
        if (grown == NULL) {
            return false;
        }
        g->mat_compact = grown;
        g->mat_compact_capacity = g->material_count;
    }
    memset(g->mat_compact, 0, (size_t)g->material_count * sizeof *g->mat_compact);
    const uint8_t *kinds = g->inst_kinds;
    for (uint32_t i = 0; i < g->instance_count; i++) {
        if (kinds[i] != UMBER_STAT_MATERIAL && kinds[i] != UMBER_STAT_LENS) {
            continue;
        }
        const umber_instance *in = &g->instances[i];
        if (in->meta[0] == UMBER_I_MATERIAL) {
            uint32_t idx = in->meta[3] >> 8;
            if (idx < g->material_count) {
                g->mat_compact[idx] = 1u;
            }
        }
    }
    uint32_t kept = 0;
    bool remapped = false;
    for (uint32_t old_idx = 0; old_idx < g->material_count; old_idx++) {
        if (g->mat_compact[old_idx] == 0) {
            continue;
        }
        g->mat_compact[old_idx] = kept;
        if (kept != old_idx) {
            g->materials[kept] = g->materials[old_idx];
            remapped = true;
        }
        kept++;
    }
    if (kept == 0) {
        g->material_count = 0;
        g->has_materials = false;
        return true;
    }
    if (remapped) {
        for (uint32_t i = 0; i < g->instance_count; i++) {
            if (kinds[i] != UMBER_STAT_MATERIAL && kinds[i] != UMBER_STAT_LENS) {
                continue;
            }
            umber_instance *in = &g->instances[i];
            if (in->meta[0] == UMBER_I_MATERIAL) {
                uint32_t old_idx = in->meta[3] >> 8;
                if (old_idx < g->material_count) {
                    in->meta[3] = (in->meta[3] & 0xFFu) | (g->mat_compact[old_idx] << 8);
                }
            }
        }
    }
    g->material_count = kept;
    g->has_materials = true;
    return true;
}

static intake_status starved(umber *g, const char *what) {
    snprintf(g->error, sizeof g->error, "the frame's %s: no memory", what);
    return INTAKE_FAILED;
}

typedef struct screen_group {
    uint16_t plane;
    uint32_t sources;
    uint32_t backdrop;
    bool side;
} screen_group;

typedef struct planned {
    uint32_t count;
    uint32_t at[UMBER_MAX_LENSES];
    uint32_t backdrop[UMBER_MAX_LENSES];
    uint16_t plane[UMBER_MAX_LENSES];
    uint32_t sources[UMBER_MAX_LENSES];
    uint32_t row_idx[UMBER_MAX_LENSES];
    bool screen[UMBER_MAX_LENSES];
    int8_t group[UMBER_MAX_LENSES];
    uint8_t bd_order[UMBER_MAX_LENSES]; /* lens indices sorted stably by (backdrop[l], l) */
    umber_take takes[UMBER_MAX_LENSES];
    bool has_screen;
    uint32_t group_count;
    uint32_t side_count;
    uint8_t side_order[UMBER_MAX_LENSES]; /* side group indices sorted in ascending plane order */
    screen_group groups[UMBER_MAX_LENSES];
} planned;

static void take_region_union(const umber_take *t, int32_t out[4]) {
    if (!t->has_rim) {
        memcpy(out, t->region, 4 * sizeof *out);
        return;
    }
    int64_t x0 = t->region[0] < t->rim_region[0] ? t->region[0] : t->rim_region[0];
    int64_t y0 = t->region[1] < t->rim_region[1] ? t->region[1] : t->rim_region[1];
    int64_t bx1 = (int64_t)t->region[0] + t->region[2];
    int64_t rx1 = (int64_t)t->rim_region[0] + t->rim_region[2];
    int64_t by1 = (int64_t)t->region[1] + t->region[3];
    int64_t ry1 = (int64_t)t->rim_region[1] + t->rim_region[3];
    int64_t x1 = bx1 > rx1 ? bx1 : rx1;
    int64_t y1 = by1 > ry1 ? by1 : ry1;
    out[0] = (int32_t)x0;
    out[1] = (int32_t)y0;
    out[2] = (int32_t)(x1 - x0);
    out[3] = (int32_t)(y1 - y0);
}

static uint32_t lens_row(umber_record *r, uint32_t k, const umber_command *c, uint32_t outcome, const umber_take *t,
                         uint32_t backdrop) {
    if (!(r->recorded & (UMBER_RECORD_ELEMENTS | UMBER_RECORD_LENSES)) || r->lens_row_count == UMBER_MAX_LENS_ROWS) {
        return UINT32_MAX;
    }
    uint32_t idx = r->lens_row_count++;
    umber_lens_row *row = &r->lens_rows[idx];
    *row = (umber_lens_row){
        .element = c->element,
        .command = k,
        .outcome = outcome,
        .box = {c->x, c->y, c->w, c->h},
        .backdrop = backdrop,
    };
    if (t != NULL) {
        take_region_union(t, row->region);
    }
    return idx;
}

static void clip_of(const int32_t *clips, uint32_t count, uint16_t n, float out[4]) {
    out[0] = -1e9f;
    out[1] = -1e9f;
    out[2] = 1e9f;
    out[3] = 1e9f;
    if (n == 0 || n > count) {
        return;
    }
    const int32_t *cr = &clips[4 * (n - 1)];
    out[0] = (float)cr[0];
    out[1] = (float)cr[1];
    out[2] = (float)((int64_t)cr[0] + (int64_t)cr[2]);
    out[3] = (float)((int64_t)cr[1] + (int64_t)cr[3]);
}

static float erf_approx(float x) {
    float ax = fabsf(x);
    float t = 1.0f / (1.0f + 0.3275911f * ax);
    float y =
        1.0f - (((((1.061405429f * t - 1.453152027f) * t) + 1.421413741f) * t - 0.284496736f) * t + 0.254829592f) * t *
                   expf(-ax * ax);
    return x < 0.0f ? -y : y;
}

/* Tightest pixel grow where shadow alpha stays below 0.35/255 on an 8-bit target. */
static float shadow_grow(float blur, float alpha) {
    float limit = ceilf(blur * 1.5f) + 1.0f;
    if (alpha <= 0.0f || !isfinite(blur) || blur <= 0.0f) {
        return 0.0f;
    }
    float cut = (0.35f / 255.0f) / alpha;
    if (cut >= 0.5f) {
        return 1.0f;
    }
    float denom = blur * 0.5f * 1.41421356f;
    float lo = 0.0f;
    float hi = (blur * 1.5f) / denom;
    if (0.5f - 0.5f * erf_approx(hi) > cut) {
        return limit;
    }
    for (int step = 0; step < 16; step++) {
        float mid = 0.5f * (lo + hi);
        if (0.5f - 0.5f * erf_approx(mid) > cut) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    float tight = ceilf(hi * denom) + 1.0f;
    return tight < limit ? tight : limit;
}

static double erfc_approx_f64(double x) {
    double t = 1.0 / (1.0 + 0.3275911 * x);
    double p = ((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t + 0.254829592;
    return p * t * exp(-x * x);
}

/* Tightest pixel grow where emission glow RGB and alpha stay below 0.35/255 on an 8-bit target. */
static double glow_grow(float blur, double peak_eff) {
    if (!(peak_eff > 0.0) || !isfinite(peak_eff) || !isfinite(blur) || !(blur > 0.0f)) {
        return 0.0;
    }
    double cut = (0.35 / 255.0) / peak_eff;
    if (cut >= 0.5) {
        return 1.0;
    }
    /* Account for float32 rounding of 1 - erfc below 2^-25 where erf_of jumps to 1. */
    double cut_safe = cut >= 3.2e-8 ? cut : fmin(cut, 1.4e-8);
    double u_hi = sqrt(fmax(0.0, -log(2.0 * cut_safe)));
    double lo = 0.0;
    double hi = u_hi;
    for (int step = 0; step < 24; step++) {
        double mid = 0.5 * (lo + hi);
        if (0.5 * erfc_approx_f64(mid) > cut_safe) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return ceil(hi * ((double)blur * 0.5 * 1.4142135623730950488)) + 1.0;
}

static intake_status take_in_text(umber *g, const umber_command *c, const float clip[4], umber_record *r, bool own) {
    double weight = c->p[1];
    if (!text_size(c->p[0]) || !isfinite(weight) || weight < INT_MIN || weight > INT_MAX || c->length > INT_MAX) {
        snprintf(g->error, sizeof g->error, "text size, weight or length is out of range");
        return INTAKE_FAILED;
    }
    float box[4] = {c->x, c->y, c->w, c->h};
    float right = 0;
    bool diag_place = (r->recorded & UMBER_RECORD_DIAGNOSTICS) != 0;
    uint64_t tp0 = diag_place ? now_ns() : 0;
    int n = umber_text_place(g->text, c->text, c->length, c->p[0], (int)weight, c->ref, box, clip, c->p[2] != 0,
                             &g->placed, &g->placed_capacity, &right);
    if (diag_place) {
        g->frame_placement_ns += now_ns() - tp0;
    }
    if (n < 0) {
        const char *error = umber_text_error(g->text);
        if (error != NULL) {
            snprintf(g->error, sizeof g->error, "%s", error);
        }
        return INTAKE_FAILED;
    }
    if (own) {
        r->texts_past_box += right > c->x + c->w + 0.5f;
    }
    if (n == 0) {
        return INTAKE_DONE;
    }
    uint32_t need = 0;
    if (!umber_base_add_u32(g->instance_count, (uint32_t)n, &need) || !ensure_instances(g, need)) {
        return starved(g, "glyphs");
    }
    float colour[4];
    straight(c->colour, colour);
    float cl0 = clip[0], cl1 = clip[1], cl2 = clip[2], cl3 = clip[3];
    uint32_t elem = c->element;
    uint32_t count = g->instance_count;
    uint32_t added = 0;
    umber_instance *dst = g->instances;
    uint8_t *dst_k = g->inst_kinds;
    const umber_placed *placed = g->placed;
    for (int q = 0; q < n; q++) {
        const float *gq = placed[q].quad;
        float x0 = fast_maxf(gq[0], cl0);
        float y0 = fast_maxf(gq[1], cl1);
        float x1 = fast_minf(gq[2], cl2);
        float y1 = fast_minf(gq[3], cl3);
        if (x1 <= x0 || y1 <= y0) {
            continue;
        }
        umber_instance *i = &dst[count];
        dst_k[count] = UMBER_STAT_GLYPH;
        count++;
        added++;
        i->quad[0] = x0;
        i->quad[1] = y0;
        i->quad[2] = x1;
        i->quad[3] = y1;
        i->box[0] = gq[0];
        i->box[1] = gq[1];
        i->box[2] = gq[2] - gq[0];
        i->box[3] = gq[3] - gq[1];
        memset(i->radii, 0, sizeof i->radii);
        memcpy(i->clip, clip, sizeof i->clip);
        memcpy(i->c0, colour, sizeof i->c0);
        memset(i->c1, 0, sizeof i->c1);
        i->p0[0] = placed[q].minified ? 1.0f : 0.0f;
        i->p0[1] = 0.0f;
        i->p0[2] = 0.0f;
        i->p0[3] = 0.0f;
        memcpy(i->p1, placed[q].uv, sizeof i->p1);
        memset(i->p2, 0, sizeof i->p2);
        i->meta[0] = UMBER_I_GLYPH;
        i->meta[1] = UMBER_ATLAS;
        i->meta[2] = elem;
        i->meta[3] = placed[q].colour ? UMBER_COLOUR_GLYPH : 0u;
    }
    g->instance_count = count;
    r->glyphs_drawn += added;
    if (!own) {
        r->instances += added;
    }
    return INTAKE_DONE;
}

static uint32_t find_planned_take(const planned *lenses, uint32_t k) {
    if (lenses == NULL) {
        return 0;
    }
    uint32_t lo = 0, hi = lenses->count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (lenses->at[mid] < k) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < lenses->count && lenses->at[lo] == k ? lo : lenses->count;
}

static bool glass_unavailable(const umber *g, bool copy_only) {
    return g->glass == UMBER_GLASS_FALLBACK ||
           (g->backend != NULL && (g->backend->no_lenses || (!copy_only && g->backend->no_blur)));
}

static bool fill_lens_instance(umber *g, umber_instance *i, uint32_t k, const umber_command *c, const float clip[4],
                               const umber_frame *frame, const planned *lenses, uint32_t *skip, const turn *turned,
                               bool *failed) {
    const umber_lens *lens = lens_of(frame, c);
    if (lens == NULL || !isfinite(lens->opacity) || lens->opacity <= 0.0f) {
        return false;
    }
    if (!glass_unavailable(g, false) && !shape_visible_in_clip(c, clip, turned)) {
        uint32_t end = span_end(k, frame->count, lens->fallbacks);
        if (end > *skip) {
            *skip = end;
        }
        return false;
    }
    uint32_t l = find_planned_take(lenses, k);
    if (lenses == NULL || l == lenses->count) {
        return false;
    }
    const umber_take *t = &lenses->takes[l];
    uint32_t end = span_end(k, frame->count, lens->fallbacks);
    if (end > *skip) {
        *skip = end;
    }
    bool rim = lens->band > 0;
    bool folded = lens->waist > 0 && lens->span > 0;
    float curve = rim ? fminf(fmaxf(lens->rim_curve, 0.0f), 1.0f) : 0.0f;
    umber_gpu_material row = {0};
    memcpy(row.tint, lens->tint, sizeof row.tint);
    row.surface[1] = 0.5f / (0.02f + 0.55f * 0.15f * 0.15f);
    row.surface[2] = 1.0f;
    row.surface[3] = 1.5f;
    row.optics[0] = 0.04f;
    row.optics[1] = rim ? -lens->reach : 0.0f;
    row.optics[2] = rim ? lens->band : 0.0f;
    row.optics[3] = curve;
    row.grade[0] = curve;
    row.grade[1] = rim ? lens->scatter : 0.0f;
    row.grade[2] = lens->vivid;
    row.meta[0] = UMBER_MATERIAL_FLAG_EXACT | UMBER_GPU_MAT_FLAG_LEGACY;
    row.meta[1] = 0u;
    float inv_rn = 1.0f / (1.0f + 2.5f * 0.15f * 0.15f);
    memcpy(&row.meta[3], &inv_rn, sizeof inv_rn);
    uint32_t mat_idx = 0;
    if (!append_gpu_material(g, &row, frame->studio, &mat_idx)) {
        *failed = true;
        return false;
    }
    i->meta[0] = UMBER_I_MATERIAL;
    i->meta[1] = l;
    i->meta[3] = UMBER_INST_GLASS | (mat_idx << 8);
    i->c0[0] = folded ? lens->fold : 0.0f;
    i->c0[1] = folded ? lens->waist : 0.0f;
    i->c0[2] = folded ? lens->span : 1.0f;
    i->c0[3] = lens->opacity;
    i->p0[0] = (g->faults & UMBER_FAULT_UNDITHERED) ? 0.0f : 1.0f;
    i->p1[0] = (float)t->region[0];
    i->p1[1] = (float)t->region[1];
    i->p1[2] = (float)t->region[2];
    i->p1[3] = (float)t->region[3];
    return true;
}

static bool folded_row_feasible_f64(double y, double cy, double hx, double hy, const float radii[4], double fold,
                                    double waist, double span) {
    double w = 0.0;
    double s = y - fold;
    double bb = s - y;
    double e = (y - (s - bb)) - (fold + bb);
    bool neg = s < 0.0 || (s == 0.0 && e < 0.0);
    double adf_hi = neg ? -s : s;
    double adf_lo = neg ? -e : e;
    double rem = (span - adf_hi) - adf_lo;
    if (rem > 0.0) {
        double om_t = rem / span;
        double omt2 = om_t * (2.0 - om_t);
        w = (waist * omt2) * omt2;
    }
    double ly = y - cy;
    double ay = fabs(ly);
    if (ay > hy - w) {
        return false;
    }
    double min_h = fmin(hx, hy);
    double r_l = fmin(fmax((double)(ly < 0.0 ? radii[0] : radii[3]), 0.0), min_h);
    double r_r = fmin(fmax((double)(ly < 0.0 ? radii[1] : radii[2]), 0.0), min_h);
    bool ok_l = ay <= hy - r_l ? (hx >= w) : (r_l - w >= ay - (hy - r_l));
    bool ok_r = ay <= hy - r_r ? (hx >= w) : (r_r - w >= ay - (hy - r_r));
    return ok_l || ok_r;
}

static double folded_peak_s_f64(double span, double waist) {
    const double s_max = 0.42264973081037424;
    const double g_max = 0.3849001794597505;
    double target = (0.25 * span) / waist;
    if (!(target > 0.0 && target < g_max)) {
        return 0.0;
    }
    double lo = 0.5 * target;
    double hi = fmin(1.125 * target, s_max);
    for (int i = 0; i < 52; i++) {
        double mid = 0.5 * (lo + hi);
        double g = mid * (1.0 - mid) * (2.0 - mid);
        if (g < target) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return 0.5 * (lo + hi);
}

/* True if no row in [cy - hy, cy + hy] has non-empty folded horizontal extent in IEEE double. */
static bool folded_shape_empty_f64(const umber_command *c, float fold_f, float waist_f, float span_f) {
    double cy = (double)(c->y + 0.5f * c->h);
    double hx = (double)(0.5f * c->w);
    double hy = (double)(0.5f * c->h);
    double fold = (double)fold_f;
    double waist = (double)waist_f;
    double span = (double)span_f;
    if (!isfinite(cy) || !isfinite(hx) || !isfinite(hy) || !(hx > 0.0) || !(hy > 0.0)) {
        return false;
    }
    double y_lo = cy - hy;
    double y_hi = cy + hy;
    double min_h = fmin(hx, hy);
    double s_peak = folded_peak_s_f64(span, waist);
    double s_width = 0.0;
    if (waist > hx && hx >= 0.0) {
        double u = sqrt(hx / waist);
        s_width = u / (1.0 + sqrt(fmax(1.0 - u, 0.0)));
    }
    double sh_y = hy > hx ? hy - hx : 0.0;
    double edge_lo = fold - span;
    double edge_hi = fold + span;
    double crit[18] = {
        cy,
        y_lo,
        y_hi,
        cy - sh_y,
        cy + sh_y,
        fold,
        edge_lo,
        edge_hi,
        edge_lo + span * s_peak,
        edge_hi - span * s_peak,
        edge_lo + span * s_width,
        edge_hi - span * s_width,
        fold - span * 0.5773502691896258,
        fold + span * 0.5773502691896258,
        cy - (hy - fmin(fmax((double)c->radii[0], 0.0), min_h)),
        cy - (hy - fmin(fmax((double)c->radii[1], 0.0), min_h)),
        cy + (hy - fmin(fmax((double)c->radii[2], 0.0), min_h)),
        cy + (hy - fmin(fmax((double)c->radii[3], 0.0), min_h)),
    };
    for (int k = 0; k < 18; k++) {
        double y = crit[k];
        if (isfinite(y) && y >= y_lo && y <= y_hi &&
            folded_row_feasible_f64(y, cy, hx, hy, c->radii, fold, waist, span)) {
            return false;
        }
    }
    for (int k = 0; k <= 24; k++) {
        double y = y_lo + (y_hi - y_lo) * ((double)k / 24.0);
        if (folded_row_feasible_f64(y, cy, hx, hy, c->radii, fold, waist, span)) {
            return false;
        }
    }
    return true;
}

static intake_status emit_material_instance(umber *g, const umber_command *c, const float clip[4], umber_record *r,
                                            bool own, const turn *turned, const float q[4], uint32_t mat_idx,
                                            uint32_t meta1, uint32_t flags, bool folded,
                                            const umber_material_placement *p, float opacity, const umber_take *take) {
    umber_instance *i = instance(g);
    if (i == NULL) {
        return starved(g, "instances");
    }
    g->inst_kinds[g->instance_count - 1] = UMBER_STAT_MATERIAL;
    memcpy(i->clip, clip, 4 * sizeof *clip);
    i->box[0] = c->x;
    i->box[1] = c->y;
    i->box[2] = c->w;
    i->box[3] = c->h;
    memcpy(i->radii, c->radii, sizeof i->radii);
    i->meta[0] = UMBER_I_MATERIAL;
    i->meta[1] = meta1;
    i->meta[2] = c->element;
    i->meta[3] = (mat_idx << 8) | flags;
    i->c0[0] = folded ? p->fold : 0.0f;
    i->c0[1] = folded ? p->waist : 0.0f;
    i->c0[2] = folded ? fmaxf(p->span, 1e-35f) : 1.0f;
    i->c0[3] = opacity;
    i->p0[0] = (g->faults & UMBER_FAULT_UNDITHERED) ? 0.0f : 1.0f;
    if (take != NULL) {
        i->p1[0] = (float)take->region[0];
        i->p1[1] = (float)take->region[1];
        i->p1[2] = (float)take->region[2];
        i->p1[3] = (float)take->region[3];
        if (take->has_rim) {
            i->c1[0] = (float)take->rim_region[0];
            i->c1[1] = (float)take->rim_region[1];
            i->c1[2] = (float)take->rim_region[2];
            i->c1[3] = (float)take->rim_region[3];
            i->meta[3] |= UMBER_INST_RIM_SOFT;
        }
    }
    if (turned != NULL) {
        i->p2[0] = turned->cosine;
        i->p2[1] = turned->sine;
        i->p2[2] = turned->cx;
        i->p2[3] = turned->cy;
        i->meta[3] |= UMBER_TURNED;
    }
    if (!place(i, q[0], q[1], q[2], q[3])) {
        g->instance_count--;
        return INTAKE_DONE;
    }
    if (!own) {
        r->instances++;
    }
    return INTAKE_DONE;
}

static double material_glow_radius(const umber_material *m, float opacity) {
    float glow_r = san_nonneg(m->emission_glow);
    float em_str = san_nonneg(m->emission[3]);
    float er = san_clamp(m->emission[0], 0.0f, 1.0f, 0.0f);
    float eg = san_clamp(m->emission[1], 0.0f, 1.0f, 0.0f);
    float eb = san_clamp(m->emission[2], 0.0f, 1.0f, 0.0f);
    if (!(glow_r > 0.0f) || !(em_str > 0.0f) || !((er + eg + eb) > 0.0f)) {
        return 0.0;
    }
    double peak_lin =
        fmax((double)srgb_to_linear_f(er), fmax((double)srgb_to_linear_f(eg), (double)srgb_to_linear_f(eb))) *
        (double)em_str * (double)opacity;
    double peak_eff = fmax(peak_lin * 12.92, (double)em_str * (double)opacity);
    return glow_grow(glow_r, peak_eff);
}

typedef struct material_shadow {
    double ox, oy, blur, alpha;
    float quad[4];
} material_shadow;

static umber_studio shadow_studio(const umber_frame *frame) {
    umber_studio st = frame->studio != NULL ? *frame->studio : umber_default_studio();
    st.shadow_dir[0] = san_finite(st.shadow_dir[0], 0.0f);
    st.shadow_dir[1] = san_finite(st.shadow_dir[1], 0.0f);
    st.shadow_blur_scale = san_nonneg(st.shadow_blur_scale);
    st.shadow_alpha = san_clamp(st.shadow_alpha, 0.0f, 1.0f, 0.0f);
    return st;
}

static bool material_shadow_bounds(const umber_frame *frame, const umber_material *m, const umber_command *c,
                                   const float clip[4], const turn *turned, float opacity, material_shadow *s) {
    double elev = san_nonneg(m->elevation);
    if (!(elev > 0.0)) {
        return false;
    }
    umber_studio st = shadow_studio(frame);
    s->ox = st.shadow_dir[0] * elev;
    s->oy = st.shadow_dir[1] * elev;
    s->blur = fmax(st.shadow_blur_scale * elev, 1.0);
    s->alpha = san_clamp(st.shadow_alpha * opacity, 0.0f, 1.0f, 0.0f);
    if (!(s->alpha > 0.0) || !isfinite((float)s->ox) || !isfinite((float)s->oy)) {
        return false;
    }
    double grow = isfinite((float)s->blur) ? glow_grow((float)s->blur, s->alpha) : INFINITY;
    return clip_bounds_f64_shifted(c, clip, turned, s->ox, s->oy, grow, s->quad);
}

static bool shadow_shift_precise(float origin, double offset) {
    double sum = origin + offset;
    return fabsf(origin) <= 16384.0f && fabs(offset) <= 16384.0 && fabs((float)sum - sum) <= 1e-4 &&
           fabs((origin + (float)offset) - sum) <= 1e-4;
}

static bool use_legacy_shadow(const umber_command *c, const material_shadow *s, float *radius) {
    float rho0 = 0.5f * fminf(c->w, c->h);
    *radius = fminf(fmaxf(c->radii[0], 0.0f), rho0);
    for (int k = 1; k < 4; k++) {
        if (fminf(fmaxf(c->radii[k], 0.0f), rho0) != *radius) {
            return false;
        }
    }
    return s->blur <= 16384.0 && shadow_shift_precise(c->x, s->ox) && shadow_shift_precise(c->y, s->oy);
}

static intake_status emit_legacy_shadow(umber *g, const umber_command *c, const float clip[4], umber_record *r,
                                        bool own, const material_shadow *s, float radius) {
    umber_instance *i = instance(g);
    if (i == NULL) {
        return starved(g, "instances");
    }
    g->inst_kinds[g->instance_count - 1] = UMBER_STAT_SHADOW;
    memcpy(i->clip, clip, sizeof i->clip);
    i->box[0] = c->x + (float)s->ox;
    i->box[1] = c->y + (float)s->oy;
    i->box[2] = c->w;
    i->box[3] = c->h;
    i->c0[3] = (float)s->alpha;
    i->p0[0] = (float)s->blur;
    i->p0[1] = radius;
    i->meta[0] = UMBER_I_SHADOW;
    i->meta[2] = c->element;
    const float *q = s->quad;
    if (!place(i, q[0], q[1], q[2], q[3])) {
        g->instance_count--;
    } else if (!own) {
        r->instances++;
    }
    return INTAKE_DONE;
}

static bool resolve_placement_material(umber *g, const umber_frame *frame, const umber_material_placement *p,
                                       const umber_material *m, uint32_t *mat_idx) {
    if ((p->flags & (UMBER_MATERIAL_FLAG_TINT_OVERRIDE | UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE)) != 0) {
        umber_gpu_material derived;
        pack_material(m, p, &derived);
        return append_gpu_material(g, &derived, frame->studio, mat_idx);
    }
    return resolve_base_material(g, frame, p->material, mat_idx);
}

static intake_status take_in_material(umber *g, uint32_t k, const umber_command *c, const float clip[4],
                                      umber_record *r, const umber_frame *frame, const planned *lenses, uint32_t *skip,
                                      bool own, const turn *turned) {
    const umber_material_placement *p = placement_of(frame, c);
    const umber_material *m = material_of(frame, p);
    if (p == NULL || m == NULL) {
        return INTAKE_DONE;
    }
    float opacity = san_clamp(p->opacity, 0.0f, 1.0f, 0.0f);
    if (opacity <= 0.0f) {
        return INTAKE_DONE;
    }
    bool transmissive = material_transmissive(m);
    bool has_area = c->w > 0.0f && c->h > 0.0f;
    double g_grow = has_area ? material_glow_radius(m, opacity) : 0.0;
    float surface_q[4], glow_q[4];
    bool visible = has_area && clip_bounds_f64(c, clip, turned, 1.0, surface_q);
    bool glow_visible = has_area && g_grow > 0.0 && clip_bounds_f64(c, clip, turned, g_grow, glow_q);
    bool copy_only =
        transmissive &&
        ((g->faults & UMBER_FAULT_UNBLURRED) != 0 ||
         (!(san_nonneg(m->frost) > 0.0f) && !(san_nonneg(m->rim_band) > 0.0f && san_nonneg(m->rim_softness) > 0.0f)));
    bool has_take = false;
    bool force_fallback = false;
    uint32_t l = 0;
    if (!transmissive) {
        uint32_t end = span_end(k, frame->count, p->fallbacks);
        if (end > *skip) {
            *skip = end;
        }
    } else if (!glass_unavailable(g, copy_only) && !visible) {
        uint32_t end = span_end(k, frame->count, p->fallbacks);
        if (end > *skip) {
            *skip = end;
        }
    } else {
        l = find_planned_take(lenses, k);
        has_take = lenses != NULL && l < lenses->count;
        if (has_take) {
            uint32_t end = span_end(k, frame->count, p->fallbacks);
            if (end > *skip) {
                *skip = end;
            }
        } else if (p->fallbacks > 0) {
            return INTAKE_DONE;
        } else {
            force_fallback = true;
        }
    }
    material_shadow shadow;
    bool shadow_visible = has_area && material_shadow_bounds(frame, m, c, clip, turned, opacity, &shadow);
    if (!has_area || (!visible && !glow_visible && !shadow_visible)) {
        return INTAKE_DONE;
    }
    bool folded = placement_folded(p);
    float radius;
    if (shadow_visible && !folded && turned == NULL && use_legacy_shadow(c, &shadow, &radius)) {
        intake_status status = emit_legacy_shadow(g, c, clip, r, own, &shadow, radius);
        if (status != INTAKE_DONE || (!visible && !glow_visible)) {
            return status;
        }
        shadow_visible = false;
    }
    uint32_t mat_idx = 0;
    if (!resolve_placement_material(g, frame, p, m, &mat_idx)) {
        return INTAKE_FAILED;
    }
    bool fold_empty = folded && folded_shape_empty_f64(c, p->fold, p->waist, p->span);
    uint32_t empty_flag = fold_empty ? UMBER_INST_FOLD_EMPTY : 0u;
    if (shadow_visible) {
        intake_status status = emit_material_instance(g, c, clip, r, own, turned, shadow.quad, mat_idx, 0u,
                                                      UMBER_INST_SHADOW | empty_flag, folded, p, opacity, NULL);
        if (status != INTAKE_DONE) {
            return status;
        }
    }
    if (glow_visible) {
        intake_status gs = emit_material_instance(g, c, clip, r, own, turned, glow_q, mat_idx, 0u,
                                                  UMBER_INST_GLOW | empty_flag, folded, p, opacity, NULL);
        if (gs != INTAKE_DONE) {
            return gs;
        }
    }
    if (!visible) {
        return INTAKE_DONE;
    }
    uint32_t sflags =
        (has_take ? UMBER_INST_GLASS : 0u) | (force_fallback ? UMBER_INST_FORCE_FALLBACK : 0u) | empty_flag;
    const umber_take *take = has_take ? &lenses->takes[l] : NULL;
    return emit_material_instance(g, c, clip, r, own, turned, surface_q, mat_idx, has_take ? l : 0u, sflags, folded, p,
                                  opacity, take);
}

static bool fill_shape_instance(umber *g, umber_instance *i, uint32_t k, const umber_command *c, const float clip[4],
                                const umber_frame *frame, const planned *lenses, uint32_t *skip, const turn *turned,
                                float *grow, bool *failed) {
    bool keep = c->w > 0 && c->h > 0;
    switch (c->kind) {
    case UMBER_FILL:
        i->meta[0] = UMBER_I_FILL;
        return keep;
    case UMBER_PUNCH:
        i->meta[0] = UMBER_I_FILL;
        i->c0[0] = 0;
        i->c0[1] = 0;
        i->c0[2] = 0;
        i->c0[3] = 1.0f;
        return keep;
    case UMBER_GRADIENT: {
        i->meta[0] = UMBER_I_GRADIENT;
        straight(c->colour2, i->c1);
        float ux = cosf(c->p[0] * 3.14159265f / 180.0f);
        float uy = sinf(c->p[0] * 3.14159265f / 180.0f);
        float length = fabsf(c->w * ux) + fabsf(c->h * uy);
        i->p0[0] = length > 0 ? ux / length : 0;
        i->p0[1] = length > 0 ? uy / length : 0;
        return keep;
    }
    case UMBER_BORDER:
        i->meta[0] = UMBER_I_BORDER;
        i->p0[0] = c->p[0];
        if (c->p[2] > 0.0f) {
            straight(c->colour2, i->c1);
            float ux = cosf(c->p[1] * 3.14159265f / 180.0f);
            float uy = sinf(c->p[1] * 3.14159265f / 180.0f);
            float length = fabsf(c->w * ux) + fabsf(c->h * uy);
            i->p0[1] = length > 0 ? ux / length : 0;
            i->p0[2] = length > 0 ? uy / length : 0;
            i->p0[3] = c->p[2];
            i->p1[0] = fminf(fmaxf(c->p[3], 0.0f), 1.0f);
        }
        return keep && c->p[0] > 0;
    case UMBER_ARC:
        i->meta[0] = UMBER_I_ARC;
        i->p0[0] = c->p[0];
        i->p0[1] = c->p[1];
        i->p0[2] = c->p[2];
        return keep && c->p[0] > 0 && c->p[2] > 0;
    case UMBER_SHADOW: {
        float blur = c->p[0];
        if (i->c0[3] <= 0.0f) {
            return false;
        }
        if (blur < 0.5f) {
            i->meta[0] = UMBER_I_FILL;
            return keep;
        }
        i->meta[0] = UMBER_I_SHADOW;
        float radius = fmaxf(fmaxf(c->radii[0], c->radii[1]), fmaxf(c->radii[2], c->radii[3]));
        i->p0[0] = blur;
        i->p0[1] = roundf(fminf(radius, fminf(c->w, c->h) / 2));
        *grow = shadow_grow(blur, i->c0[3]);
        return keep;
    }
    case UMBER_IMAGE: {
        i->meta[0] = UMBER_I_IMAGE;
        i->meta[1] = c->ref;
        bool has_uv = isfinite(c->p[0]) && isfinite(c->p[1]) && isfinite(c->p[2]) && isfinite(c->p[3]) &&
                      c->p[2] > c->p[0] && c->p[3] > c->p[1];
        i->p1[0] = has_uv ? c->p[0] : 0.0f;
        i->p1[1] = has_uv ? c->p[1] : 0.0f;
        i->p1[2] = has_uv ? c->p[2] : 1.0f;
        i->p1[3] = has_uv ? c->p[3] : 1.0f;
        return keep && umber_has_image(g, c->ref);
    }
    case UMBER_LENS:
        return fill_lens_instance(g, i, k, c, clip, frame, lenses, skip, turned, failed) && keep;
    default:
        return false;
    }
}

static bool build_shape_instance(umber *g, umber_instance *i, uint32_t k, const umber_command *c, const float clip[4],
                                 const umber_frame *frame, const planned *lenses, uint32_t *skip, const turn *turned,
                                 bool *failed) {
    memcpy(i->clip, clip, 4 * sizeof *clip);
    i->box[0] = c->x;
    i->box[1] = c->y;
    i->box[2] = c->w;
    i->box[3] = c->h;
    memcpy(i->radii, c->radii, sizeof i->radii);
    straight(c->colour, i->c0);
    i->meta[2] = c->element;
    float grow = 1.0f;
    bool keep = fill_shape_instance(g, i, k, c, clip, frame, lenses, skip, turned, &grow, failed);
    float x0 = c->x - grow;
    float y0 = c->y - grow;
    float x1 = c->x + c->w + grow;
    float y1 = c->y + c->h + grow;
    if (keep && turned != NULL) {
        float b[4];
        turned_bounds(turned, x0, y0, x1, y1, b);
        x0 = b[0];
        y0 = b[1];
        x1 = b[2];
        y1 = b[3];
        i->p2[0] = turned->cosine;
        i->p2[1] = turned->sine;
        i->p2[2] = turned->cx;
        i->p2[3] = turned->cy;
        i->meta[3] |= UMBER_TURNED;
    }
    return keep && place(i, x0, y0, x1, y1);
}

static intake_status take_in(umber *g, uint32_t k, const umber_command *c, const float clip[4], umber_record *r,
                             const umber_frame *frame, const planned *lenses, uint32_t *skip, bool own,
                             const turn *turned) {
    if (c->kind == UMBER_TURN) {
        return INTAKE_DONE;
    }
    if (c->kind == UMBER_TEXT) {
        return take_in_text(g, c, clip, r, own);
    }
    if (c->kind == UMBER_MATERIAL) {
        return take_in_material(g, k, c, clip, r, frame, lenses, skip, own, turned);
    }
    umber_instance *i = instance(g);
    if (i == NULL) {
        return starved(g, "instances");
    }
    g->inst_kinds[g->instance_count - 1] = (uint8_t)stat_kind_of(c->kind);
    bool failed = false;
    if (!build_shape_instance(g, i, k, c, clip, frame, lenses, skip, turned, &failed)) {
        g->instance_count--;
        return failed ? INTAKE_FAILED : INTAKE_DONE;
    }
    if (!own) {
        r->instances++;
    }
    return INTAKE_DONE;
}

static inline umber_pipeline pipe_of_stat(bool split, uint8_t stat_kind, const umber_instance *in) {
    if (stat_kind == UMBER_STAT_PUNCH) {
        return UMBER_PIPE_PUNCH;
    }
    if (in->meta[0] == UMBER_I_MATERIAL) {
        if ((in->meta[3] & UMBER_INST_GLOW) != 0) {
            return UMBER_PIPE_MATERIAL_GLOW;
        }
        return (in->meta[3] & UMBER_INST_GLASS) != 0 ? UMBER_PIPE_MATERIAL_GLASS : UMBER_PIPE_MATERIAL_OPAQUE;
    }
    if (!split) {
        return in->meta[0] == UMBER_I_BORDER && in->p0[3] > 0.0f ? UMBER_PIPE_LIT_BORDER : UMBER_PIPE_FLAT;
    }
    switch (in->meta[0]) {
    case UMBER_I_ARC:
    case UMBER_I_SHADOW:
        return UMBER_PIPE_SOLID;
    case UMBER_I_IMAGE:
    case UMBER_I_GLYPH:
        return UMBER_PIPE_TEXTURED;
    case UMBER_I_LENS:
        return UMBER_PIPE_LENS;
    default:
        return UMBER_PIPE_FLAT;
    }
}

static bool end_draw_to(umber *g, uint32_t *first, uint32_t limit, umber_pipeline pipe) {
    if (limit == *first) {
        return true;
    }
    umber_op *o = op(g);
    if (o == NULL) {
        return false;
    }
    *o = (umber_op){.kind = UMBER_OP_DRAW, .first = *first, .count = limit - *first, .pipe = pipe};
    *first = limit;
    return true;
}

static bool switch_pipe(umber *g, bool split, uint32_t *first, uint32_t before, umber_pipeline *pipe,
                        uint16_t cmd_kind) {
    if (before >= g->instance_count) {
        return true;
    }
    uint8_t sk = (uint8_t)stat_kind_of(cmd_kind);
    if (cmd_kind != UMBER_MATERIAL) {
        umber_pipeline wanted = pipe_of_stat(split, sk, &g->instances[before]);
        if (wanted != *pipe && !end_draw_to(g, first, before, *pipe)) {
            return false;
        }
        *pipe = wanted;
        return true;
    }
    for (uint32_t idx = before; idx < g->instance_count; idx++) {
        umber_pipeline wanted = pipe_of_stat(split, sk, &g->instances[idx]);
        if (wanted != *pipe && !end_draw_to(g, first, idx, *pipe)) {
            return false;
        }
        *pipe = wanted;
    }
    return true;
}

/* Sharp opaque fills within float32 exact half-pixel coverage bounds may fold into clear. */
static bool is_foldable_fill(const umber_command *c, const float clip[4], const turn *turned, float cover[2]) {
    if (turned != NULL || c->kind != UMBER_FILL || (c->colour >> 24) != 255u) {
        return false;
    }
    if (!isfinite(c->x) || !isfinite(c->y) || !isfinite(c->w) || !isfinite(c->h) || !isfinite(c->radii[0]) ||
        !isfinite(c->radii[1]) || !isfinite(c->radii[2]) || !isfinite(c->radii[3]) || !isfinite(clip[0]) ||
        !isfinite(clip[1]) || !isfinite(clip[2]) || !isfinite(clip[3])) {
        return false;
    }
    if (!(c->radii[0] == 0.0f && c->radii[1] == 0.0f && c->radii[2] == 0.0f && c->radii[3] == 0.0f && c->x <= 0.0f &&
          c->y <= 0.0f && c->x >= -16384.0f && c->y >= -16384.0f && c->w > 0.0f && c->h > 0.0f && c->w <= 16384.0f &&
          c->h <= 16384.0f && clip[0] <= 0.0f && clip[1] <= 0.0f)) {
        return false;
    }
    float x1 = c->x + c->w;
    float y1 = c->y + c->h;
    if (!isfinite(x1) || !isfinite(y1)) {
        return false;
    }
    cover[0] = fminf(x1, clip[2]);
    cover[1] = fminf(y1, clip[3]);
    return isfinite(cover[0]) && isfinite(cover[1]) && cover[0] > 0.0f && cover[1] > 0.0f;
}

static intake_status overlay_made(umber *g, const umber_overlay_view *view);

typedef enum {
    TAKE_NONE = 0,
    TAKE_PLANNED,
    TAKE_UNSEEN_SKIP,
} take_plan_result;

static take_plan_result plan_one_take(umber *g, uint32_t k, const umber_command *c, const float clip[4],
                                      const umber_lens *lens, const turn *turned, float bulge, float rim_softness,
                                      bool legacy_sizing, bool linear_light, bool mitred, umber_record *r,
                                      planned *lenses, uint64_t *bytes) {
    bool needs_blur = umber_lens_take_needs_blur(lens, rim_softness, legacy_sizing, g->faults);
    bool no_glass = g->backend != NULL && (g->backend->no_lenses || (needs_blur && g->backend->no_blur));
    uint32_t max_w = g->backend != NULL ? g->backend->max_render_width : 0;
    uint32_t max_h = g->backend != NULL ? g->backend->max_render_height : 0;
    if (!isfinite(lens->opacity) || lens->opacity <= 0.0f) {
        lens_row(r, k, c, UMBER_LENS_UNSEEN, NULL, lens->backdrop);
        return TAKE_NONE;
    }
    if (g->glass == UMBER_GLASS_FALLBACK || no_glass) {
        uint32_t outcome = g->glass == UMBER_GLASS_FALLBACK ? UMBER_LENS_DISABLED : UMBER_LENS_NO_BACKDROPS;
        lens_row(r, k, c, outcome, NULL, lens->backdrop);
        r->lens_fallbacks++;
        return TAKE_NONE;
    }
    if (!shape_visible_in_clip(c, clip, turned)) {
        lens_row(r, k, c, UMBER_LENS_UNSEEN, NULL, lens->backdrop);
        return TAKE_UNSEEN_SKIP;
    }
    umber_take t = {.lens = lenses->count, .element = c->element};
    uint64_t cost = plan_lens(c, lens, turned, bulge, rim_softness, legacy_sizing, linear_light, mitred, g->faults,
                              g->glass, max_w, max_h, &t);
    bool is_screen = lens->backdrop == UMBER_BACKDROP_SCREEN;
    uint32_t outcome = lenses->count == UMBER_MAX_LENSES                   ? UMBER_LENS_TOO_MANY
                       : cost > LENS_BUDGET || *bytes > LENS_BUDGET - cost ? UMBER_LENS_PAST_BUDGET
                       : (!is_screen && lens->backdrop > k)                ? UMBER_LENS_BACKDROP_AFTER
                                                                           : UMBER_LENS_GLASS;
    uint32_t row_i = lens_row(r, k, c, outcome, &t, lens->backdrop);
    if (outcome != UMBER_LENS_GLASS) {
        r->lens_fallbacks++;
        return TAKE_NONE;
    }
    *bytes += cost;
    uint32_t idx = lenses->count++;
    lenses->at[idx] = k;
    lenses->backdrop[idx] = lens->backdrop;
    lenses->plane[idx] = c->plane;
    lenses->sources[idx] = lens->reflect_sources;
    lenses->row_idx[idx] = row_i;
    lenses->screen[idx] = is_screen;
    lenses->group[idx] = -1;
    lenses->takes[idx] = t;
    if (is_screen) {
        lenses->has_screen = true;
    }
    return TAKE_PLANNED;
}

static uint32_t unturned_end(const umber_frame *frame, const umber_command *c, uint32_t k) {
    if (c->kind == UMBER_LENS) {
        const umber_lens *lens = lens_of(frame, c);
        return span_end(k, frame->count, lens != NULL ? lens->fallbacks : 0u);
    }
    if (c->kind == UMBER_MATERIAL) {
        const umber_material_placement *p = placement_of(frame, c);
        const umber_material *m = material_of(frame, p);
        if (p == NULL || m == NULL) {
            return span_end(k, frame->count, 0u);
        }
        if (material_transmissive(m)) {
            return span_end(k, frame->count, p->fallbacks);
        }
    }
    return 0;
}

typedef struct {
    turn turning;
    uint32_t unturned;
} frame_turns;

static const turn *frame_turn_at(frame_turns *state, const umber_frame *frame, const umber_command *c, uint32_t k) {
    if (c->kind == UMBER_TURN) {
        state->turning = turn_of(c, k, frame->count);
    }
    const turn *t = &state->turning;
    bool active = k < t->until && k >= state->unturned && turns(c);
    uint32_t fallback_end = unturned_end(frame, c, k);
    if (fallback_end > state->unturned) {
        state->unturned = fallback_end;
    }
    /* Optical owners use the unturned capture path for an identity turn. */
    bool optical_identity = fallback_end != 0 && t->sine == 0.0f && t->cosine == 1.0f;
    return active && !optical_identity ? t : NULL;
}

static bool ensure_cmd_meta(umber *g, uint32_t count) {
    if (count <= g->cmd_meta_capacity) {
        return true;
    }
    uint32_t cap = 0;
    size_t bytes = 0;
    if (!umber_base_grow_cap_u32(g->cmd_meta_capacity, count, 256u, UINT32_MAX, &cap) ||
        !umber_base_mul_size((size_t)cap, sizeof *g->cmd_meta, &bytes)) {
        return false;
    }
    cmd_meta *grown = realloc(g->cmd_meta, bytes);
    if (grown == NULL) {
        return false;
    }
    g->cmd_meta = grown;
    g->cmd_meta_capacity = cap;
    return true;
}

static bool cmd_is_member(const cmd_meta *m, uint16_t plane, uint32_t sources) {
    return (m->flags & (CMD_SKIPPED | CMD_LEGACY_GLASS)) == 0 && (m->flags & CMD_PAINT) != 0 && m->plane < plane &&
           m->reflect < 32u && (sources == 0u || (sources & (UINT32_C(1) << m->reflect)) != 0u);
}

typedef struct cmd_meta_state {
    uint32_t skip;
    uint32_t fb_end;
    uint16_t fb_plane;
    uint8_t fb_reflect;
    bool fb_legacy;
} cmd_meta_state;

static void record_fallback_span(cmd_meta_state *st, uint32_t k, uint32_t count, uint32_t fallbacks, const cmd_meta *cm,
                                 bool leg) {
    if (fallbacks == 0) {
        return;
    }
    uint32_t end = span_end(k, count, fallbacks);
    if (end > st->fb_end) {
        st->fb_end = end;
        st->fb_plane = cm->plane;
        st->fb_reflect = cm->reflect;
        st->fb_legacy = leg;
    }
}

static void classify_unplanned_cmd(const umber *g, const umber_frame *frame, uint32_t k, const umber_command *c,
                                   const turn *turned, cmd_meta *cm, bool leg, cmd_meta_state *st) {
    if (c->kind == UMBER_TURN) {
        cm->flags = leg ? CMD_LEGACY_GLASS : 0u;
        return;
    }
    if (c->kind == UMBER_LENS) {
        const umber_lens *lens = lens_of(frame, c);
        if (lens == NULL) {
            return;
        }
        float clip[4];
        clip_of(frame->clips, frame->clip_count, c->clip, clip);
        bool op_pos = isfinite(lens->opacity) && lens->opacity > 0.0f;
        if (op_pos && !glass_unavailable(g, false) && !shape_visible_in_clip(c, clip, turned)) {
            uint32_t end = span_end(k, frame->count, lens->fallbacks);
            st->skip = end > st->skip ? end : st->skip;
            cm->flags = CMD_SKIPPED;
            return;
        }
        leg |= lens->backdrop != UMBER_BACKDROP_SCREEN;
        record_fallback_span(st, k, frame->count, lens->fallbacks, cm, leg);
        cm->flags = (uint8_t)(CMD_PAINT | (leg ? CMD_LEGACY_GLASS : 0u));
        return;
    }
    if (c->kind == UMBER_MATERIAL) {
        const umber_material_placement *p = placement_of(frame, c);
        const umber_material *m = material_of(frame, p);
        if (p == NULL || m == NULL) {
            return;
        }
        float opacity = san_clamp(p->opacity, 0.0f, 1.0f, 0.0f);
        if (!material_transmissive(m)) {
            if (opacity > 0.0f) {
                uint32_t end = span_end(k, frame->count, p->fallbacks);
                st->skip = end > st->skip ? end : st->skip;
            }
            cm->flags = (uint8_t)(CMD_PAINT | (leg ? CMD_LEGACY_GLASS : 0u));
            return;
        }
        float clip[4];
        clip_of(frame->clips, frame->clip_count, c->clip, clip);
        umber_lens view = material_lens_view(m, p, opacity);
        bool copy_only = !umber_lens_take_needs_blur(&view, san_nonneg(m->rim_softness), false, g->faults);
        leg |= p->backdrop != UMBER_BACKDROP_SCREEN;
        if (opacity > 0.0f && !glass_unavailable(g, copy_only) && !shape_visible_in_clip(c, clip, turned)) {
            uint32_t end = span_end(k, frame->count, p->fallbacks);
            st->skip = end > st->skip ? end : st->skip;
        } else {
            record_fallback_span(st, k, frame->count, p->fallbacks, cm, leg);
        }
        cm->flags = (uint8_t)(CMD_PAINT | (leg ? CMD_LEGACY_GLASS : 0u));
        return;
    }
    cm->flags = (uint8_t)(CMD_PAINT | (leg ? CMD_LEGACY_GLASS : 0u));
}

static void build_cmd_meta(const umber *g, const umber_frame *frame, const planned *lenses) {
    cmd_meta_state st = {0};
    uint32_t next_lens = 0;
    frame_turns turns_state = {0};
    for (uint32_t k = 0; k < frame->count; k++) {
        cmd_meta *cm = &g->cmd_meta[k];
        *cm = (cmd_meta){.lens_idx = -1};
        if (k < st.skip) {
            cm->flags = CMD_SKIPPED;
            continue;
        }
        const umber_command *c = &frame->commands[k];
        const turn *turned = frame_turn_at(&turns_state, frame, c, k);
        bool in_fb = k < st.fb_end;
        cm->plane = in_fb ? st.fb_plane : c->plane;
        cm->reflect = in_fb ? st.fb_reflect : c->reflect;
        bool leg = in_fb && st.fb_legacy;
        if (next_lens < lenses->count && lenses->at[next_lens] == k) {
            int8_t li = (int8_t)next_lens++;
            cm->lens_idx = li;
            leg |= !lenses->screen[li];
            uint32_t fb_cnt = 0;
            if (c->kind == UMBER_LENS) {
                const umber_lens *lens = lens_of(frame, c);
                fb_cnt = lens != NULL ? lens->fallbacks : 0u;
            } else if (c->kind == UMBER_MATERIAL) {
                const umber_material_placement *p = placement_of(frame, c);
                fb_cnt = p != NULL ? p->fallbacks : 0u;
            }
            uint32_t end = span_end(k, frame->count, fb_cnt);
            st.skip = end > st.skip ? end : st.skip;
            cm->flags = (uint8_t)(CMD_PAINT | (leg ? CMD_LEGACY_GLASS : 0u));
            continue;
        }
        classify_unplanned_cmd(g, frame, k, c, turned, cm, leg, &st);
    }
}

static void group_and_prefix_screen_lenses(const umber *g, uint32_t cmd_count, planned *lenses) {
    bool no_coalesce = (g->opt_disable & UMBER_OPT_NO_COALESCE) != 0;
    for (uint32_t l = 0; l < lenses->count; l++) {
        if (!lenses->screen[l]) {
            continue;
        }
        uint16_t plane = g->cmd_meta[lenses->at[l]].plane;
        uint32_t sources = lenses->sources[l];
        lenses->plane[l] = plane;
        int8_t found = -1;
        if (!no_coalesce) {
            for (uint32_t gi = 0; gi < lenses->group_count; gi++) {
                if (lenses->groups[gi].plane == plane && lenses->groups[gi].sources == sources) {
                    found = (int8_t)gi;
                    break;
                }
            }
        }
        if (found < 0) {
            found = (int8_t)lenses->group_count++;
            lenses->groups[found] = (screen_group){
                .plane = plane,
                .sources = sources,
                .backdrop = UMBER_BACKDROP_SCREEN,
            };
        }
        lenses->group[l] = found;
    }
    for (uint32_t gi = 0; gi < lenses->group_count; gi++) {
        screen_group *sg = &lenses->groups[gi];
        bool saw_non_member = false;
        uint32_t prefix_end = 0;
        for (uint32_t k = 0; k < cmd_count; k++) {
            const cmd_meta *m = &g->cmd_meta[k];
            if ((m->flags & CMD_SKIPPED) != 0 || (m->flags & CMD_PAINT) == 0) {
                continue;
            }
            if (cmd_is_member(m, sg->plane, sg->sources)) {
                if (saw_non_member) {
                    sg->side = true;
                    break;
                }
                prefix_end = k + 1u;
            } else {
                saw_non_member = true;
            }
        }
        if (!sg->side) {
            sg->backdrop = prefix_end;
        }
    }
}

static bool resolve_screen_backdrops(umber *g, const umber_frame *frame, umber_record *r, planned *lenses) {
    if (!ensure_cmd_meta(g, frame->count)) {
        return false;
    }
    build_cmd_meta(g, frame, lenses);
    group_and_prefix_screen_lenses(g, frame->count, lenses);
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t gi = 0; gi < lenses->group_count; gi++) {
            if (!lenses->groups[gi].side) {
                continue;
            }
            uint16_t plane = lenses->groups[gi].plane;
            uint32_t sources = lenses->groups[gi].sources;
            for (uint32_t l = 0; l < lenses->count; l++) {
                if (!lenses->screen[l]) {
                    continue;
                }
                int8_t lg = lenses->group[l];
                if (lg < 0 || lenses->groups[lg].side) {
                    continue;
                }
                if (cmd_is_member(&g->cmd_meta[lenses->at[l]], plane, sources)) {
                    lenses->groups[lg].side = true;
                    lenses->groups[lg].backdrop = UMBER_BACKDROP_SCREEN;
                    changed = true;
                }
            }
        }
    }
    for (uint32_t l = 0; l < lenses->count; l++) {
        if (!lenses->screen[l]) {
            continue;
        }
        const screen_group *sg = &lenses->groups[lenses->group[l]];
        lenses->backdrop[l] = sg->side ? UMBER_BACKDROP_SCREEN : sg->backdrop;
        lenses->takes[l].scratch = sg->side;
        if (lenses->row_idx[l] != UINT32_MAX) {
            r->lens_rows[lenses->row_idx[l]].backdrop = lenses->backdrop[l];
        }
    }
    for (uint32_t gi = 0; gi < lenses->group_count; gi++) {
        if (!lenses->groups[gi].side) {
            continue;
        }
        uint16_t plane = lenses->groups[gi].plane;
        uint32_t pos = lenses->side_count++;
        while (pos > 0 && lenses->groups[lenses->side_order[pos - 1]].plane > plane) {
            lenses->side_order[pos] = lenses->side_order[pos - 1];
            pos--;
        }
        lenses->side_order[pos] = (uint8_t)gi;
    }
    return true;
}

static bool plan_frame_lenses(umber *g, const umber_frame *frame, umber_record *r, planned *lenses) {
    uint64_t bytes = 0;
    uint32_t skip = 0;
    frame_turns turns_state = {0};
    for (uint32_t k = 0; k < frame->count; k++) {
        if (k < skip) {
            continue;
        }
        const umber_command *c = &frame->commands[k];
        const turn *turned = frame_turn_at(&turns_state, frame, c, k);
        if (c->kind == UMBER_LENS) {
            const umber_lens *lens = lens_of(frame, c);
            if (lens == NULL) {
                lens_row(r, k, c, UMBER_LENS_UNNAMED, NULL, 0u);
                continue;
            }
            float clip[4];
            clip_of(frame->clips, frame->clip_count, c->clip, clip);
            if (plan_one_take(g, k, c, clip, lens, turned, 0.0f, 0.0f, true, false, false, r, lenses, &bytes) !=
                TAKE_NONE) {
                uint32_t end = span_end(k, frame->count, lens->fallbacks);
                if (end > skip) {
                    skip = end;
                }
            }
        } else if (c->kind == UMBER_MATERIAL) {
            const umber_material_placement *p = placement_of(frame, c);
            const umber_material *m = material_of(frame, p);
            if (p == NULL || m == NULL) {
                lens_row(r, k, c, UMBER_LENS_UNNAMED, NULL, 0u);
                continue;
            }
            float opacity = san_clamp(p->opacity, 0.0f, 1.0f, 0.0f);
            if (!material_transmissive(m)) {
                if (opacity > 0.0f) {
                    uint32_t end = span_end(k, frame->count, p->fallbacks);
                    if (end > skip) {
                        skip = end;
                    }
                }
                continue;
            }
            float clip[4];
            clip_of(frame->clips, frame->clip_count, c->clip, clip);
            umber_lens view = material_lens_view(m, p, opacity);
            float bulge = san_finite(m->bulge, 0.0f);
            float rim_soft = san_nonneg(m->rim_softness);
            bool linear_light = m->frost_space != UMBER_FROST_EXACT && (m->flags & UMBER_MATERIAL_FLAG_EXACT) == 0;
            bool mitred = (m->flags & UMBER_MATERIAL_FLAG_MITRED_CORNERS) != 0;
            if (plan_one_take(g, k, c, clip, &view, turned, bulge, rim_soft, false, linear_light, mitred, r, lenses,
                              &bytes) != TAKE_NONE) {
                uint32_t end = span_end(k, frame->count, p->fallbacks);
                if (end > skip) {
                    skip = end;
                }
            }
        }
    }
    if (lenses->has_screen && !resolve_screen_backdrops(g, frame, r, lenses)) {
        return false;
    }
    for (uint32_t i = 0; i < lenses->count; i++) {
        uint32_t bd = lenses->backdrop[i];
        uint32_t pos = i;
        while (pos > 0 && lenses->backdrop[lenses->bd_order[pos - 1]] > bd) {
            lenses->bd_order[pos] = lenses->bd_order[pos - 1];
            pos--;
        }
        lenses->bd_order[pos] = (uint8_t)i;
    }
    r->lenses = lenses->count;
    return true;
}

static intake_status intake_frame_commands(umber *g, const umber_frame *frame, umber_record *r, overflow_set *ov,
                                           const planned *lenses, bool split, uint32_t *first, umber_pipeline *pipe,
                                           int tw, int th, bool allow_fold, bool defer_fold, clear_fold *cf) {
    uint32_t bd_cur = 0;
    uint32_t skip = 0;
    frame_turns turns_state = {0};
    bool folded = false;
    bool timed = (r->recorded & UMBER_RECORD_ELEMENTS) != 0;
    umber_element_cost *timing = NULL;
    uint64_t since = timed ? now_ns() : 0;
    for (uint32_t k = 0; k <= frame->count; k++) {
        while (bd_cur < lenses->count && lenses->backdrop[lenses->bd_order[bd_cur]] == k &&
               lenses->backdrop[lenses->bd_order[bd_cur]] != UMBER_BACKDROP_SCREEN) {
            uint32_t l = lenses->bd_order[bd_cur++];
            if (!end_draw_to(g, first, g->instance_count, *pipe)) {
                return starved(g, "passes");
            }
            umber_op *o = op(g);
            if (o == NULL) {
                return starved(g, "passes");
            }
            *o = (umber_op){.kind = UMBER_OP_TAKE, .take = lenses->takes[l]};
        }
        if (k == frame->count) {
            break;
        }
        const umber_command *c = &frame->commands[k];
        if (k < skip) {
            continue;
        }
        umber_element_cost *ec = cost_of_hashed(r, ov, g->elem_hash, &g->elem_hash_used, c->element);
        if (timed && ec != timing) {
            uint64_t t = now_ns();
            if (timing != NULL) {
                timing->cpu_ns += t - since;
            }
            since = t;
            timing = ec;
        }
        float clip[4];
        clip_of(frame->clips, frame->clip_count, c->clip, clip);
        const turn *turned = frame_turn_at(&turns_state, frame, c, k);
        if (ec != NULL) {
            float b[4] = {c->x, c->y, c->x + c->w, c->y + c->h};
            if (turned != NULL) {
                turned_bounds(turned, c->x, c->y, c->x + c->w, c->y + c->h, b);
            }
            ec->commands++;
            if (c->kind != UMBER_TURN) {
                grow_box(ec, fmaxf(b[0], clip[0]), fmaxf(b[1], clip[1]), fminf(b[2], clip[2]), fminf(b[3], clip[3]));
            }
        }
        float cover[2];
        bool fold_ok = allow_fold && tw > 0 && th > 0 && !folded && g->instance_count == 0 && g->op_count == 0 &&
                       is_foldable_fill(c, clip, turned, cover);
        if (fold_ok && !defer_fold && cover[0] >= (float)tw && cover[1] >= (float)th) {
            cf->clear_rgba = c->colour;
            cf->folded_cmd = k;
            cf->folded_eager = true;
            folded = true;
            continue;
        }
        uint32_t before = g->instance_count;
        bool defer_this = fold_ok && defer_fold;
        intake_status took = take_in(g, k, c, clip, r, frame, lenses, &skip, true, turned);
        if (took != INTAKE_DONE) {
            return took;
        }
        if (lenses->side_count > 0) {
            g->cmd_meta[k].inst_first = before;
            g->cmd_meta[k].inst_count = g->instance_count - before;
        }
        if (defer_this && g->instance_count == 1) {
            cf->defer = true;
            cf->deferred_rgba = c->colour;
            cf->cover[0] = cover[0];
            cf->cover[1] = cover[1];
            cf->ec = ec;
            folded = true;
        }
        if (!switch_pipe(g, split, first, before, pipe, c->kind)) {
            return starved(g, "passes");
        }
    }
    if (timing != NULL) {
        timing->cpu_ns += now_ns() - since;
    }
    return INTAKE_DONE;
}

typedef struct compose_rects {
    int64_t rects[2 * UMBER_MAX_LENSES][4];
    int64_t bbox[4];
    float frects[2 * UMBER_MAX_LENSES][4];
    float fbbox[4];
    bool float_exact;
    uint32_t count;
    int32_t area[4];
} compose_rects;

static void add_take_rect(compose_rects *cr, const int32_t reg[4], int factor, int64_t u[4], int *max_f) {
    int64_t rx0 = reg[0];
    int64_t ry0 = reg[1];
    int64_t rx1 = (int64_t)reg[0] + (int64_t)reg[2];
    int64_t ry1 = (int64_t)reg[1] + (int64_t)reg[3];
    if (cr->count == 0) {
        u[0] = rx0;
        u[1] = ry0;
        u[2] = rx1;
        u[3] = ry1;
    } else {
        u[0] = rx0 < u[0] ? rx0 : u[0];
        u[1] = ry0 < u[1] ? ry0 : u[1];
        u[2] = rx1 > u[2] ? rx1 : u[2];
        u[3] = ry1 > u[3] ? ry1 : u[3];
    }
    if (factor > *max_f) {
        *max_f = factor;
    }
    int64_t wx0 = rx0 - factor;
    int64_t wy0 = ry0 - factor;
    int64_t wx1 = rx1 + factor;
    int64_t wy1 = ry1 + factor;
    int64_t *dst = cr->rects[cr->count];
    dst[0] = wx0;
    dst[1] = wy0;
    dst[2] = wx1;
    dst[3] = wy1;
    if (cr->count == 0) {
        memcpy(cr->bbox, dst, sizeof cr->bbox);
    } else {
        cr->bbox[0] = wx0 < cr->bbox[0] ? wx0 : cr->bbox[0];
        cr->bbox[1] = wy0 < cr->bbox[1] ? wy0 : cr->bbox[1];
        cr->bbox[2] = wx1 > cr->bbox[2] ? wx1 : cr->bbox[2];
        cr->bbox[3] = wy1 > cr->bbox[3] ? wy1 : cr->bbox[3];
    }
    cr->count++;
}

static void build_compose_rects(const planned *lenses, int8_t gi, int tw, int th, compose_rects *cr) {
    memset(cr, 0, sizeof *cr);
    int64_t u[4] = {0};
    int max_f = 1;
    for (uint32_t l = 0; l < lenses->count; l++) {
        if (lenses->group[l] != gi) {
            continue;
        }
        const umber_take *t = &lenses->takes[l];
        add_take_rect(cr, t->region, t->factor, u, &max_f);
        if (t->has_rim) {
            add_take_rect(cr, t->rim_region, t->rim_factor, u, &max_f);
        }
    }
    int64_t ax0 = u[0] - max_f;
    int64_t ay0 = u[1] - max_f;
    int64_t ax1 = u[2] + max_f;
    int64_t ay1 = u[3] + max_f;
    if (tw > 0 && th > 0) {
        if (ax0 < 0) {
            ax0 = 0;
        }
        if (ay0 < 0) {
            ay0 = 0;
        }
        if (ax1 > tw) {
            ax1 = tw;
        }
        if (ay1 > th) {
            ay1 = th;
        }
    }
    if (ax1 <= ax0 || ay1 <= ay0) {
        cr->area[0] = 0;
        cr->area[1] = 0;
        cr->area[2] = tw > 0 ? 1 : 0;
        cr->area[3] = th > 0 ? 1 : 0;
        return;
    }
    cr->area[0] = (int32_t)ax0;
    cr->area[1] = (int32_t)ay0;
    cr->area[2] = (int32_t)(ax1 - ax0);
    cr->area[3] = (int32_t)(ay1 - ay0);
    bool exact = true;
    for (int k = 0; k < 4; k++) {
        cr->fbbox[k] = (float)cr->bbox[k];
        if ((int64_t)cr->fbbox[k] != cr->bbox[k]) {
            exact = false;
        }
    }
    for (uint32_t i = 0; i < cr->count; i++) {
        for (int k = 0; k < 4; k++) {
            cr->frects[i][k] = (float)cr->rects[i][k];
            if ((int64_t)cr->frects[i][k] != cr->rects[i][k]) {
                exact = false;
            }
        }
    }
    cr->float_exact = exact;
}

static inline bool quad_hits_compose_rects(const float q[4], const compose_rects *cr) {
    float q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3];
    if (cr->float_exact) {
        if (q0 >= cr->fbbox[2] || cr->fbbox[0] >= q2 || q1 >= cr->fbbox[3] || cr->fbbox[1] >= q3) {
            return !isfinite(q0) || !isfinite(q1) || !isfinite(q2) || !isfinite(q3);
        }
        if (!(q0 < cr->fbbox[2] && cr->fbbox[0] < q2 && q1 < cr->fbbox[3] && cr->fbbox[1] < q3)) {
            return true; /* NaN */
        }
        for (uint32_t i = 0; i < cr->count; i++) {
            const float *r = cr->frects[i];
            if (q0 < r[2] && r[0] < q2 && q1 < r[3] && r[1] < q3) {
                return true;
            }
        }
        return false;
    }
    if (!isfinite(q0) || !isfinite(q1) || !isfinite(q2) || !isfinite(q3)) {
        return true;
    }
    double dq0 = q0, dq1 = q1, dq2 = q2, dq3 = q3;
    if (!(dq0 < (double)cr->bbox[2] && (double)cr->bbox[0] < dq2 && dq1 < (double)cr->bbox[3] &&
          (double)cr->bbox[1] < dq3)) {
        return false;
    }
    for (uint32_t i = 0; i < cr->count; i++) {
        const int64_t *r = cr->rects[i];
        if (dq0 < (double)r[2] && (double)r[0] < dq2 && dq1 < (double)r[3] && (double)r[1] < dq3) {
            return true;
        }
    }
    return false;
}

static intake_status compose_append_inst(umber *g, bool split, uint32_t *first, umber_pipeline *pipe, uint32_t src_idx,
                                         const umber_instance *synth, uint8_t kind) {
    uint32_t before = g->instance_count;
    if (before == g->instance_capacity) {
        uint32_t needed = 0;
        if (!umber_base_add_u32(before, 1u, &needed) || !ensure_instances(g, needed)) {
            return starved(g, "instances");
        }
    }
    umber_instance *dst = &g->instances[before];
    *dst = synth != NULL ? *synth : g->instances[src_idx];
    g->inst_kinds[before] = kind;
    g->instance_count = before + 1u;
    umber_pipeline wanted = pipe_of_stat(split, kind, dst);
    if (wanted != *pipe && !end_draw_to(g, first, before, *pipe)) {
        return starved(g, "passes");
    }
    *pipe = wanted;
    return INTAKE_DONE;
}

static bool clip_disjoint_compose(const umber_frame *frame, uint16_t clip_id, const compose_rects *cr) {
    if (clip_id == 0 || clip_id > frame->clip_count || !cr->float_exact) {
        return false;
    }
    const int32_t *cl = &frame->clips[4u * (uint32_t)(clip_id - 1u)];
    int64_t cx0 = cl[0], cy0 = cl[1];
    int64_t cx1 = cx0 + (int64_t)cl[2], cy1 = cy0 + (int64_t)cl[3];
    if (cx0 < -16777216 || cy0 < -16777216 || cx1 > 16777216 || cy1 > 16777216) {
        return false;
    }
    return cx0 >= cr->bbox[2] || cr->bbox[0] >= cx1 || cy0 >= cr->bbox[3] || cr->bbox[1] >= cy1;
}

static intake_status compose_one_block(umber *g, const umber_frame *frame, const planned *lenses, int8_t gi,
                                       const clear_fold *cf, bool split, int tw, int th, uint64_t *taken_lenses) {
    const screen_group *sg = &lenses->groups[gi];
    compose_rects cr;
    build_compose_rects(lenses, gi, tw, th, &cr);
    umber_op *co = op(g);
    if (co == NULL) {
        return starved(g, "passes");
    }
    *co = (umber_op){.kind = UMBER_OP_COMPOSE};
    memcpy(co->area, cr.area, sizeof co->area);
    uint32_t first = g->instance_count;
    umber_pipeline pipe = UMBER_PIPE_FLAT;
    for (uint32_t k = 0; k < frame->count; k++) {
        const cmd_meta *m = &g->cmd_meta[k];
        if (!cmd_is_member(m, sg->plane, sg->sources)) {
            continue;
        }
        if (cf->folded_eager && k == cf->folded_cmd) {
            const umber_command *c = &frame->commands[k];
            umber_instance synth = {0};
            clip_of(frame->clips, frame->clip_count, c->clip, synth.clip);
            synth.box[0] = c->x;
            synth.box[1] = c->y;
            synth.box[2] = c->w;
            synth.box[3] = c->h;
            straight(c->colour, synth.c0);
            synth.meta[0] = UMBER_I_FILL;
            synth.meta[2] = c->element;
            if (place(&synth, c->x - 1.0f, c->y - 1.0f, c->x + c->w + 1.0f, c->y + c->h + 1.0f) &&
                quad_hits_compose_rects(synth.quad, &cr)) {
                intake_status st = compose_append_inst(g, split, &first, &pipe, 0u, &synth, UMBER_STAT_FILL);
                if (st != INTAKE_DONE) {
                    return st;
                }
            }
            continue;
        }
        if (m->inst_count == 0 || (m->inst_count > 1 && clip_disjoint_compose(frame, frame->commands[k].clip, &cr))) {
            continue;
        }
        uint32_t end = m->inst_first + m->inst_count;
        for (uint32_t idx = m->inst_first; idx < end; idx++) {
            const umber_instance *src = &g->instances[idx];
            if (!quad_hits_compose_rects(src->quad, &cr)) {
                continue;
            }
            uint8_t kind = g->inst_kinds[idx];
            bool is_glass = src->meta[0] == UMBER_I_LENS ||
                            (src->meta[0] == UMBER_I_MATERIAL && (src->meta[3] & UMBER_INST_GLASS) != 0);
            if (is_glass) {
                assert(src->meta[1] < UMBER_MAX_LENSES && (*taken_lenses & (UINT64_C(1) << src->meta[1])) != 0);
            }
            intake_status st = compose_append_inst(g, split, &first, &pipe, idx, NULL, kind);
            if (st != INTAKE_DONE) {
                return st;
            }
        }
    }
    if (!end_draw_to(g, &first, g->instance_count, pipe)) {
        return starved(g, "passes");
    }
    for (uint32_t l = 0; l < lenses->count; l++) {
        if (lenses->group[l] != gi) {
            continue;
        }
        umber_op *to = op(g);
        if (to == NULL) {
            return starved(g, "passes");
        }
        *to = (umber_op){.kind = UMBER_OP_TAKE, .take = lenses->takes[l]};
        *taken_lenses |= UINT64_C(1) << l;
    }
    return INTAKE_DONE;
}

static intake_status compose_backdrops(umber *g, const umber_frame *frame, const planned *lenses, const clear_fold *cf,
                                       bool split, int tw, int th) {
    uint64_t taken_lenses = 0;
    for (uint32_t bi = 0; bi < lenses->side_count; bi++) {
        intake_status st =
            compose_one_block(g, frame, lenses, (int8_t)lenses->side_order[bi], cf, split, tw, th, &taken_lenses);
        if (st != INTAKE_DONE) {
            return st;
        }
    }
    return INTAKE_DONE;
}

static intake_status intake_overlay_commands(umber *g, const umber_frame *frame, umber_record *r, frame_overlay *over,
                                             bool split, uint32_t *first, umber_pipeline *pipe) {
    uint64_t t0 = now_ns();
    intake_status made = overlay_made(g, &over->view);
    if (made != INTAKE_DONE) {
        return made;
    }
    const overlay *o = &g->over;
    uint32_t own = r->instances;
    uint32_t skip = 0;
    turn turning = {0};
    for (uint32_t k = 0; k < o->count; k++) {
        const umber_command *c = &o->commands[k];
        if (c->kind == UMBER_TURN) {
            turning = turn_of(c, k, o->count);
        }
        if (c->kind == UMBER_LENS || c->kind == UMBER_PUNCH || c->kind == UMBER_MATERIAL) {
            continue;
        }
        float clip[4];
        clip_of(o->clips, o->clip_count, c->clip, clip);
        const turn *turned = k < turning.until && turns(c) ? &turning : NULL;
        uint32_t before = g->instance_count;
        intake_status took = take_in(g, k, c, clip, r, frame, NULL, &skip, false, turned);
        if (took != INTAKE_DONE) {
            return took;
        }
        if (!switch_pipe(g, split, first, before, pipe, c->kind)) {
            return starved(g, "passes");
        }
    }
    r->overlay_commands = o->count;
    r->overlay_instances = r->instances - own;
    r->instances = own;
    over->intake_ns = now_ns() - t0;
    return INTAKE_DONE;
}

static bool quads_overlap(const float a[4], const float b[4]) {
    return a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3];
}

static bool quad_overlaps_checked(const float q[4], const float region[4]) {
    if (!isfinite(q[0]) || !isfinite(q[1]) || !isfinite(q[2]) || !isfinite(q[3])) {
        return true;
    }
    return quads_overlap(q, region);
}

static bool quad_overlaps_i32_region(const float q[4], const int32_t tr[4]) {
    if (!isfinite(q[0]) || !isfinite(q[1]) || !isfinite(q[2]) || !isfinite(q[3])) {
        return true;
    }
    double rx0 = (double)tr[0];
    double ry0 = (double)tr[1];
    double rx1 = (double)((int64_t)tr[0] + (int64_t)tr[2]);
    double ry1 = (double)((int64_t)tr[1] + (int64_t)tr[3]);
    return (double)q[0] < rx1 && rx0 < (double)q[2] && (double)q[1] < ry1 && ry0 < (double)q[3];
}

static bool finite_safe_box(const umber_instance *in) {
    for (int j = 0; j < 4; j++) {
        if (!isfinite(in->box[j]) || !isfinite(in->radii[j]) || !isfinite(in->clip[j]) || in->radii[j] < 0.0f) {
            return false;
        }
    }
    return in->box[0] >= -16384.0f && in->box[0] <= 16384.0f && in->box[1] >= -16384.0f && in->box[1] <= 16384.0f &&
           in->box[2] >= 1.0f && in->box[2] <= 16384.0f && in->box[3] >= 1.0f && in->box[3] <= 16384.0f;
}

static bool extract_occluder(const umber *g, const umber_instance *in, uint8_t kind, occ_box *out) {
    uint32_t ik = in->meta[0];
    if (ik != UMBER_I_FILL && ik != UMBER_I_GRADIENT && ik != UMBER_I_IMAGE && ik != UMBER_I_LENS &&
        ik != UMBER_I_MATERIAL) {
        return false;
    }
    if (kind == UMBER_STAT_PUNCH || (in->meta[3] & UMBER_TURNED) != 0) {
        return false;
    }
    switch (ik) {
    case UMBER_I_FILL:
        if (in->c0[3] < 1.0f) {
            return false;
        }
        break;
    case UMBER_I_GRADIENT:
        if (in->c0[3] < 1.0f || in->c1[3] < 1.0f) {
            return false;
        }
        break;
    case UMBER_I_IMAGE:
        if (in->c0[3] < 1.0f || in->meta[1] > UMBER_IMAGES || !g->image_opaque[in->meta[1]]) {
            return false;
        }
        break;
    case UMBER_I_LENS:
        if (in->p0[2] < 1.0f || in->c0[1] > 0.0f) {
            return false;
        }
        break;
    case UMBER_I_MATERIAL: {
        if ((in->meta[3] & (UMBER_INST_GLOW | UMBER_INST_SHADOW)) != 0 || in->c0[3] < 1.0f || in->c0[1] > 0.0f) {
            return false;
        }
        bool is_glass = (in->meta[3] & UMBER_INST_GLASS) != 0;
        bool is_fb = (in->meta[3] & UMBER_INST_FORCE_FALLBACK) != 0;
        uint32_t midx = in->meta[3] >> 8;
        if (!is_glass && !is_fb && (midx >= g->material_count || g->materials[midx].base_colour[3] < 1.0f)) {
            return false;
        }
        break;
    }
    default:
        return false;
    }
    if (!finite_safe_box(in)) {
        return false;
    }
    bool exact_x = fast_floorf(in->box[0]) == in->box[0] && fast_floorf(in->box[2]) == in->box[2];
    bool exact_y = fast_floorf(in->box[1]) == in->box[1] && fast_floorf(in->box[3]) == in->box[3];
    float eps_x = exact_x ? 0.0f : 1e-3f;
    float eps_y = exact_y ? 0.0f : 1e-3f;
    float x0 = fast_ceilf(in->box[0] + eps_x);
    float y0 = fast_ceilf(in->box[1] + eps_y);
    float x1 = fast_floorf(in->box[0] + in->box[2] - eps_x);
    float y1 = fast_floorf(in->box[1] + in->box[3] - eps_y);
    float cx0 = fast_ceilf(fast_maxf(in->clip[0], -16384.0f));
    float cy0 = fast_ceilf(fast_maxf(in->clip[1], -16384.0f));
    float cx1 = fast_floorf(fast_minf(in->clip[2], 16384.0f));
    float cy1 = fast_floorf(fast_minf(in->clip[3], 16384.0f));
    out->x0 = fast_maxf(x0, cx0);
    out->y0 = fast_maxf(y0, cy0);
    out->x1 = fast_minf(x1, cx1);
    out->y1 = fast_minf(y1, cy1);
    if (out->x1 <= out->x0 || out->y1 <= out->y0) {
        return false;
    }
    if (in->radii[0] == 0.0f && in->radii[1] == 0.0f && in->radii[2] == 0.0f && in->radii[3] == 0.0f) {
        out->r[0] = out->r[1] = out->r[2] = out->r[3] = 0.0f;
        out->flat_corners = true;
    } else {
        float max_r = 0.5f * fast_minf(in->box[2], in->box[3]);
        for (int j = 0; j < 4; j++) {
            out->r[j] = fast_minf(in->radii[j], max_r);
        }
        out->flat_corners = out->r[0] == 0.0f && out->r[1] == 0.0f && out->r[2] == 0.0f && out->r[3] == 0.0f;
    }
    return true;
}

static inline bool occ_subsumes(const occ_box *a, const occ_box *b) {
    if (a->x0 > b->x0 || a->y0 > b->y0 || a->x1 < b->x1 || a->y1 < b->y1) {
        return false;
    }
    if (a->flat_corners) {
        return true;
    }
    return a->x0 == b->x0 && a->y0 == b->y0 && a->x1 == b->x1 && a->y1 == b->y1 && a->r[0] <= b->r[0] &&
           a->r[1] <= b->r[1] && a->r[2] <= b->r[2] && a->r[3] <= b->r[3];
}

static bool try_merge_occ(occ_box *a, const occ_box *b) {
    if (a->y0 == b->y0 && a->y1 == b->y1) {
        if (a->x0 <= b->x0 && a->x1 >= b->x0 && a->x1 <= b->x1 && a->r[1] == 0.0f && a->r[2] == 0.0f &&
            b->r[0] == 0.0f && b->r[3] == 0.0f) {
            a->x1 = b->x1;
            a->r[1] = b->r[1];
            a->r[2] = b->r[2];
            a->flat_corners = a->r[0] == 0.0f && a->r[1] == 0.0f && a->r[2] == 0.0f && a->r[3] == 0.0f;
            return true;
        }
        if (b->x0 <= a->x0 && b->x1 >= a->x0 && b->x1 <= a->x1 && b->r[1] == 0.0f && b->r[2] == 0.0f &&
            a->r[0] == 0.0f && a->r[3] == 0.0f) {
            a->x0 = b->x0;
            a->r[0] = b->r[0];
            a->r[3] = b->r[3];
            a->flat_corners = a->r[0] == 0.0f && a->r[1] == 0.0f && a->r[2] == 0.0f && a->r[3] == 0.0f;
            return true;
        }
    }
    if (a->x0 == b->x0 && a->x1 == b->x1) {
        if (a->y0 <= b->y0 && a->y1 >= b->y0 && a->y1 <= b->y1 && a->r[2] == 0.0f && a->r[3] == 0.0f &&
            b->r[0] == 0.0f && b->r[1] == 0.0f) {
            a->y1 = b->y1;
            a->r[2] = b->r[2];
            a->r[3] = b->r[3];
            a->flat_corners = a->r[0] == 0.0f && a->r[1] == 0.0f && a->r[2] == 0.0f && a->r[3] == 0.0f;
            return true;
        }
        if (b->y0 <= a->y0 && b->y1 >= a->y0 && b->y1 <= a->y1 && b->r[2] == 0.0f && b->r[3] == 0.0f &&
            a->r[0] == 0.0f && a->r[1] == 0.0f) {
            a->y0 = b->y0;
            a->r[0] = b->r[0];
            a->r[1] = b->r[1];
            a->flat_corners = a->r[0] == 0.0f && a->r[1] == 0.0f && a->r[2] == 0.0f && a->r[3] == 0.0f;
            return true;
        }
    }
    return false;
}

static bool push_occ(umber *g, uint32_t *occ_count, float occ_bbox[4], occ_box b) {
    uint32_t n = *occ_count;
    bool disjoint = n > 0 && (b.x1 < occ_bbox[0] || b.x0 > occ_bbox[2] || b.y1 < occ_bbox[1] || b.y0 > occ_bbox[3]);
    if (!disjoint && n > 0) {
        occ_box *occs = g->opt_occs;
        for (uint32_t i = 0; i < n; i++) {
            if (occ_subsumes(&occs[i], &b)) {
                return true;
            }
        }
        for (;;) {
            bool merged = false;
            for (uint32_t i = 0; i < n; i++) {
                if ((occs[i].y0 == b.y0 || occs[i].x0 == b.x0) && try_merge_occ(&occs[i], &b)) {
                    b = occs[i];
                    occs[i] = occs[--n];
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                break;
            }
        }
        for (uint32_t i = 0; i < n;) {
            if (occ_subsumes(&b, &occs[i])) {
                occs[i] = occs[--n];
            } else {
                i++;
            }
        }
        *occ_count = n;
    }
    /* At capacity a distinct box can still be drawn without tracking its coverage. */
    if (*occ_count == OCCLUDER_LIMIT) {
        return true;
    }
    if (!g->opt_occs) {
        g->opt_occs = malloc(OCCLUDER_LIMIT * sizeof *g->opt_occs);
        if (!g->opt_occs) {
            return false;
        }
    }
    if (*occ_count == 0) {
        occ_bbox[0] = b.x0;
        occ_bbox[1] = b.y0;
        occ_bbox[2] = b.x1;
        occ_bbox[3] = b.y1;
    } else {
        occ_bbox[0] = fast_minf(occ_bbox[0], b.x0);
        occ_bbox[1] = fast_minf(occ_bbox[1], b.y0);
        occ_bbox[2] = fast_maxf(occ_bbox[2], b.x1);
        occ_bbox[3] = fast_maxf(occ_bbox[3], b.y1);
    }
    g->opt_occs[(*occ_count)++] = b;
    return true;
}

static float diag_inset(float r) {
    return r > 0.0f ? fast_ceilf(0.29289322f * r + 1.0f) : 0.0f;
}

static uint32_t split_strips(const float p[4], const float h[4], float strips[4][4]) {
    uint32_t ns = 0;
    if (h[1] > p[1]) {
        strips[ns][0] = p[0];
        strips[ns][1] = p[1];
        strips[ns][2] = p[2];
        strips[ns][3] = h[1];
        ns++;
    }
    if (p[3] > h[3]) {
        strips[ns][0] = p[0];
        strips[ns][1] = h[3];
        strips[ns][2] = p[2];
        strips[ns][3] = p[3];
        ns++;
    }
    if (h[0] > p[0]) {
        strips[ns][0] = p[0];
        strips[ns][1] = h[1];
        strips[ns][2] = h[0];
        strips[ns][3] = h[3];
        ns++;
    }
    if (p[2] > h[2]) {
        strips[ns][0] = h[2];
        strips[ns][1] = h[1];
        strips[ns][2] = p[2];
        strips[ns][3] = h[3];
        ns++;
    }
    return ns;
}

static float best_inscribed_hole(const occ_box *o, const float q[4], float split_cost, float out[4], uint32_t *out_ns) {
    if (o->flat_corners) {
        float h0 = fast_maxf(q[0], o->x0);
        float h1 = fast_maxf(q[1], o->y0);
        float h2 = fast_minf(q[2], o->x1);
        float h3 = fast_minf(q[3], o->y1);
        if (h2 <= h0 || h3 <= h1) {
            *out_ns = 0;
            return 0.0f;
        }
        out[0] = h0;
        out[1] = h1;
        out[2] = h2;
        out[3] = h3;
        *out_ns = (uint32_t)(h1 > q[1]) + (uint32_t)(q[3] > h3) + (uint32_t)(h0 > q[0]) + (uint32_t)(q[2] > h2);
        return (h2 - h0) * (h3 - h1);
    }
    float top_r = fast_maxf(o->r[0], o->r[1]);
    float bot_r = fast_maxf(o->r[2], o->r[3]);
    float left_r = fast_maxf(o->r[0], o->r[3]);
    float right_r = fast_maxf(o->r[1], o->r[2]);
    float cands[3][4] = {
        {o->x0, fast_ceilf(o->y0 + top_r), o->x1, fast_floorf(o->y1 - bot_r)},
        {fast_ceilf(o->x0 + left_r), o->y0, fast_floorf(o->x1 - right_r), o->y1},
        {o->x0 + diag_inset(left_r), o->y0 + diag_inset(top_r), o->x1 - diag_inset(right_r), o->y1 - diag_inset(bot_r)},
    };
    float best_score = -1e30f;
    float best_area = 0.0f;
    uint32_t best_ns = 0;
    for (int k = 0; k < 3; k++) {
        float h[4] = {fast_maxf(q[0], cands[k][0]), fast_maxf(q[1], cands[k][1]), fast_minf(q[2], cands[k][2]),
                      fast_minf(q[3], cands[k][3])};
        if (h[2] <= h[0] || h[3] <= h[1]) {
            continue;
        }
        uint32_t ns =
            (uint32_t)(h[1] > q[1]) + (uint32_t)(q[3] > h[3]) + (uint32_t)(h[0] > q[0]) + (uint32_t)(q[2] > h[2]);
        float area = (h[2] - h[0]) * (h[3] - h[1]);
        float score = area - (ns > 1 ? (float)(ns - 1) * split_cost : 0.0f);
        if (score > best_score) {
            best_score = score;
            best_area = area;
            best_ns = ns;
            memcpy(out, h, sizeof h);
        }
    }
    *out_ns = best_ns;
    return best_area;
}

static void punch_quad_by_occs(const umber_instance *in, const occ_box *occs, uint32_t occ_count, float pieces[4][4],
                               uint32_t *piece_count) {
    bool has_halo = in->meta[0] == UMBER_I_SHADOW ||
                    (in->meta[0] == UMBER_I_MATERIAL && (in->meta[3] & (UMBER_INST_GLOW | UMBER_INST_SHADOW)) != 0);
    float split_cost = has_halo ? 1024.0f : 4096.0f;
    float eff[4];
    memcpy(eff, in->quad, sizeof eff);
    if (!has_halo && !(in->meta[0] == UMBER_I_MATERIAL && in->c0[1] > 0.0f) && (in->meta[3] & UMBER_TURNED) == 0 &&
        finite_safe_box(in)) {
        eff[0] = fast_maxf(eff[0], fast_floorf(in->box[0]));
        eff[1] = fast_maxf(eff[1], fast_floorf(in->box[1]));
        eff[2] = fast_minf(eff[2], fast_ceilf(in->box[0] + in->box[2]));
        eff[3] = fast_minf(eff[3], fast_ceilf(in->box[1] + in->box[3]));
        if (eff[2] <= eff[0] || eff[3] <= eff[1]) {
            *piece_count = 0;
            return;
        }
    }
    memcpy(pieces[0], eff, sizeof eff);
    uint32_t n = 1;
    bool changed = false;
    for (uint32_t j = 0; j < occ_count && n > 0; j++) {
        const occ_box *o = &occs[j];
        if (o->x0 >= eff[2] || o->x1 <= eff[0] || o->y0 >= eff[3] || o->y1 <= eff[1]) {
            continue;
        }
        uint32_t idx = 0;
        while (idx < n) {
            float p[4];
            memcpy(p, pieces[idx], sizeof p);
            float h[4];
            uint32_t ns = 0;
            float hole_area = best_inscribed_hole(o, p, split_cost, h, &ns);
            if (hole_area <= 0.0f) {
                idx++;
                continue;
            }
            bool worth = ns <= 1 || (n - 1 + ns <= 4 && hole_area >= (float)(ns - 1) * split_cost);
            if (!worth) {
                idx++;
                continue;
            }
            changed = true;
            if (ns == 0) {
                memcpy(pieces[idx], pieces[--n], sizeof p);
                continue;
            }
            float strips[4][4];
            uint32_t built = split_strips(p, h, strips);
            memcpy(pieces[idx], strips[0], sizeof p);
            for (uint32_t s = 1; s < built; s++) {
                memcpy(pieces[n++], strips[s], sizeof p);
            }
            idx++;
        }
    }
    if (!changed) {
        memcpy(pieces[0], in->quad, sizeof in->quad);
        n = 1;
    }
    *piece_count = n;
}

static bool ensure_opt_instances(umber *g, uint32_t need) {
    if (need <= g->opt_instance_capacity) {
        return true;
    }
    uint32_t cap = 0;
    size_t inst_bytes = 0;
    size_t kind_bytes = 0;
    if (!umber_base_grow_cap_u32(g->opt_instance_capacity, need, 4096u, UINT32_MAX, &cap) ||
        !umber_base_mul_size((size_t)cap, sizeof *g->opt_instances, &inst_bytes) ||
        !umber_base_mul_size((size_t)cap, sizeof *g->opt_kinds, &kind_bytes)) {
        return false;
    }
    umber_instance *gi = realloc(g->opt_instances, inst_bytes);
    if (gi == NULL) {
        return false;
    }
    g->opt_instances = gi;
    uint8_t *gk = realloc(g->opt_kinds, kind_bytes);
    if (gk == NULL) {
        return false;
    }
    g->opt_kinds = gk;
    g->opt_instance_capacity = cap;
    return true;
}

static bool push_opt_instance(umber *g, uint32_t *out_count, const umber_instance *in, uint8_t kind) {
    uint32_t needed = 0;
    if (!umber_base_add_u32(*out_count, 1u, &needed) || !ensure_opt_instances(g, needed)) {
        return false;
    }
    g->opt_instances[*out_count] = *in;
    g->opt_kinds[*out_count] = kind;
    (*out_count)++;
    return true;
}

static bool ensure_opt_skip(umber *g, uint32_t s_end) {
    if (s_end <= g->opt_skip_capacity) {
        return true;
    }
    uint32_t cap = 0;
    size_t bytes = 0;
    if (!umber_base_grow_cap_u32(g->opt_skip_capacity, s_end, 4096u, UINT32_MAX, &cap) ||
        !umber_base_mul_size((size_t)cap, sizeof *g->opt_skip, &bytes)) {
        return false;
    }
    uint8_t *grown = realloc(g->opt_skip, bytes);
    if (grown == NULL) {
        return false;
    }
    g->opt_skip = grown;
    g->opt_skip_capacity = cap;
    return true;
}

static bool push_opt_op(umber *g, uint32_t *op_count, umber_op o) {
    if (*op_count == g->opt_op_capacity) {
        uint32_t needed = 0;
        uint32_t cap = 0;
        size_t bytes = 0;
        if (!umber_base_add_u32(*op_count, 1u, &needed) ||
            !umber_base_grow_cap_u32(g->opt_op_capacity, needed, 64u, UINT32_MAX, &cap) ||
            !umber_base_mul_size((size_t)cap, sizeof *g->opt_ops, &bytes)) {
            return false;
        }
        umber_op *grown = realloc(g->opt_ops, bytes);
        if (grown == NULL) {
            return false;
        }
        g->opt_ops = grown;
        g->opt_op_capacity = cap;
    }
    g->opt_ops[(*op_count)++] = o;
    return true;
}

static bool emit_opt_range_ops(umber *g, uint32_t *out_op_count, bool split, uint32_t first, uint32_t end) {
    if (first == end) {
        return true;
    }
    uint32_t run_first = first;
    umber_pipeline cur = pipe_of_stat(split, g->opt_kinds[first], &g->opt_instances[first]);
    for (uint32_t i = first + 1; i < end; i++) {
        umber_pipeline next = pipe_of_stat(split, g->opt_kinds[i], &g->opt_instances[i]);
        if (next != cur) {
            if (!push_opt_op(
                    g, out_op_count,
                    (umber_op){.kind = UMBER_OP_DRAW, .first = run_first, .count = i - run_first, .pipe = cur})) {
                return false;
            }
            run_first = i;
            cur = next;
        }
    }
    return push_opt_op(g, out_op_count,
                       (umber_op){.kind = UMBER_OP_DRAW, .first = run_first, .count = end - run_first, .pipe = cur});
}

static bool mark_clear_fills(umber *g, uint32_t s_begin, uint32_t s_end, const clear_fold *cf, bool *any_skip_out) {
    *any_skip_out = false;
    uint32_t eff_rgba = cf->defer ? cf->deferred_rgba : cf->clear_rgba;
    if ((eff_rgba >> 24) != 255u) {
        return true;
    }
    float clear_c[4];
    straight(eff_rgba, clear_c);
    uint32_t prev_start = cf->defer && s_begin == 0 ? 1u : s_begin;
    uint32_t scan_end = prev_start;
    for (uint32_t i = s_end; i > prev_start; i--) {
        uint8_t sk = g->inst_kinds[i - 1u];
        if (sk != UMBER_STAT_FILL && sk != UMBER_STAT_SHADOW) {
            continue;
        }
        const umber_instance *in = &g->instances[i - 1u];
        if (in->meta[0] == UMBER_I_FILL && in->c0[0] == clear_c[0] && in->c0[1] == clear_c[1] &&
            in->c0[2] == clear_c[2] && in->c0[3] == clear_c[3]) {
            scan_end = i;
            break;
        }
    }
    if (scan_end == prev_start) {
        return true;
    }
    if (!ensure_opt_skip(g, s_end)) {
        return false;
    }
    memset(g->opt_skip + s_begin, 0, (s_end - s_begin) * sizeof *g->opt_skip);
    bool any_skip = false;
    uint32_t surv[CLEAR_SURV_LIMIT];
    uint32_t surv_count = 0;
    float surv_bbox[4] = {0};
    bool surv_unbounded = false;
    for (uint32_t i = prev_start; i < scan_end; i++) {
        const umber_instance *in = &g->instances[i];
        bool candidate =
            g->inst_kinds[i] != UMBER_STAT_PUNCH && in->meta[0] == UMBER_I_FILL && (in->meta[3] & UMBER_TURNED) == 0 &&
            in->c0[0] == clear_c[0] && in->c0[1] == clear_c[1] && in->c0[2] == clear_c[2] && in->c0[3] == clear_c[3] &&
            finite_safe_box(in) &&
            (!cf->defer || (in->quad[0] >= 0.0f && in->quad[1] >= 0.0f && in->quad[2] <= fast_floorf(cf->cover[0]) &&
                            in->quad[3] <= fast_floorf(cf->cover[1])));
        if (candidate) {
            bool covered_before = false;
            if (surv_count > 0 && (surv_unbounded || quads_overlap(surv_bbox, in->quad))) {
                if (surv_count > CLEAR_SURV_LIMIT) {
                    covered_before = true;
                } else {
                    for (uint32_t s = 0; s < surv_count; s++) {
                        if (quad_overlaps_checked(g->instances[surv[s]].quad, in->quad)) {
                            covered_before = true;
                            break;
                        }
                    }
                }
            }
            if (!covered_before) {
                g->opt_skip[i] = 1;
                any_skip = true;
                continue;
            }
        }
        if (!isfinite(in->quad[0]) || !isfinite(in->quad[1]) || !isfinite(in->quad[2]) || !isfinite(in->quad[3])) {
            surv_unbounded = true;
        } else if (surv_count == 0) {
            memcpy(surv_bbox, in->quad, sizeof surv_bbox);
        } else if (!surv_unbounded) {
            surv_bbox[0] = fast_minf(surv_bbox[0], in->quad[0]);
            surv_bbox[1] = fast_minf(surv_bbox[1], in->quad[1]);
            surv_bbox[2] = fast_maxf(surv_bbox[2], in->quad[2]);
            surv_bbox[3] = fast_maxf(surv_bbox[3], in->quad[3]);
        }
        if (surv_count < CLEAR_SURV_LIMIT) {
            surv[surv_count] = i;
        }
        surv_count++;
    }
    *any_skip_out = any_skip;
    return true;
}

typedef struct batch_node {
    uint32_t first;
    uint32_t count;
    umber_pipeline pipe;
    float bbox[4];
} batch_node;

static bool same_shadow_group(const umber_instance *a, const umber_instance *b) {
    return a->meta[0] == UMBER_I_SHADOW && b->meta[0] == UMBER_I_SHADOW && a->box[0] == b->box[0] &&
           a->box[1] == b->box[1] && a->box[2] == b->box[2] && a->box[3] == b->box[3];
}

static inline umber_pipeline batch_bucket_of(bool split, bool compact_batch, uint8_t stat_kind,
                                             const umber_instance *in) {
    umber_pipeline p = pipe_of_stat(split, stat_kind, in);
    if (!compact_batch || split || p != UMBER_PIPE_FLAT) {
        return p;
    }
    uint32_t ik = in->meta[0];
    if (ik == UMBER_I_GLYPH) {
        if (in->meta[1] == UMBER_ATLAS && (in->meta[3] & (UMBER_COLOUR_GLYPH | UMBER_TURNED)) == 0) {
            return UMBER_PIPE_TEXTURED;
        }
    } else if (ik == UMBER_I_FILL) {
        if ((in->meta[3] & UMBER_TURNED) == 0 && in->radii[0] == 0.0f && in->radii[1] == 0.0f && in->radii[2] == 0.0f &&
            in->radii[3] == 0.0f) {
            return UMBER_PIPE_TEXTURED;
        }
    }
    return p;
}

static uint32_t build_batch_nodes(const umber *g, bool split, bool compact_batch, uint32_t start, uint32_t end,
                                  batch_node *nodes, uint32_t *switches_out) {
    const umber_instance *insts = g->opt_instances;
    const uint8_t *kinds = g->opt_kinds;
    uint32_t count = 0;
    uint32_t switches = 0;
    uint32_t i = start;
    umber_pipeline cur_p = i < end ? batch_bucket_of(split, compact_batch, kinds[i], &insts[i]) : UMBER_PIPE_FLAT;
    while (i < end && count < BATCH_NODES) {
        const umber_instance *in = &insts[i];
        umber_pipeline p = cur_p;
        uint32_t ik = in->meta[0];
        float bx0 = in->quad[0], by0 = in->quad[1], bx1 = in->quad[2], by1 = in->quad[3];
        uint32_t j = i + 1;
        if (ik == UMBER_I_GLYPH) {
            while (j < end) {
                const umber_instance *nxt = &insts[j];
                if (kinds[j] != UMBER_STAT_GLYPH) {
                    cur_p = batch_bucket_of(split, compact_batch, kinds[j], nxt);
                    break;
                }
                umber_pipeline nxt_p = batch_bucket_of(split, compact_batch, UMBER_STAT_GLYPH, nxt);
                if (nxt_p != p) {
                    cur_p = nxt_p;
                    break;
                }
                bx0 = fast_minf(bx0, nxt->quad[0]);
                by0 = fast_minf(by0, nxt->quad[1]);
                bx1 = fast_maxf(bx1, nxt->quad[2]);
                by1 = fast_maxf(by1, nxt->quad[3]);
                j++;
            }
        } else if (ik == UMBER_I_SHADOW) {
            while (j < end) {
                const umber_instance *nxt = &insts[j];
                umber_pipeline nxt_p = batch_bucket_of(split, compact_batch, kinds[j], nxt);
                if (nxt_p != p || !same_shadow_group(in, nxt)) {
                    cur_p = nxt_p;
                    break;
                }
                bx0 = fast_minf(bx0, nxt->quad[0]);
                by0 = fast_minf(by0, nxt->quad[1]);
                bx1 = fast_maxf(bx1, nxt->quad[2]);
                by1 = fast_maxf(by1, nxt->quad[3]);
                j++;
            }
        } else {
            while (j < end) {
                const umber_instance *nxt = &insts[j];
                umber_pipeline nxt_p = batch_bucket_of(split, compact_batch, kinds[j], nxt);
                if (nxt_p != p ||
                    !(nxt->quad[0] >= bx0 && nxt->quad[1] >= by0 && nxt->quad[2] <= bx1 && nxt->quad[3] <= by1)) {
                    cur_p = nxt_p;
                    break;
                }
                j++;
            }
        }
        if (count > 0 && nodes[count - 1].pipe != p) {
            switches++;
        }
        nodes[count++] = (batch_node){.first = i, .count = j - i, .pipe = p, .bbox = {bx0, by0, bx1, by1}};
        i = j;
    }
    *switches_out = switches;
    return count;
}

static bool ensure_batch_tmp(umber *g, uint32_t need) {
    if (need <= g->batch_tmp_capacity) {
        return true;
    }
    uint32_t cap = 0;
    size_t inst_bytes = 0;
    size_t kind_bytes = 0;
    if (!umber_base_grow_cap_u32(g->batch_tmp_capacity, need, 1024u, UINT32_MAX, &cap) ||
        !umber_base_mul_size((size_t)cap, sizeof *g->batch_tmp, &inst_bytes) ||
        !umber_base_mul_size((size_t)cap, sizeof *g->batch_kinds, &kind_bytes)) {
        return false;
    }
    umber_instance *ti = realloc(g->batch_tmp, inst_bytes);
    if (ti == NULL) {
        return false;
    }
    g->batch_tmp = ti;
    uint8_t *tk = realloc(g->batch_kinds, kind_bytes);
    if (tk == NULL) {
        return false;
    }
    g->batch_kinds = tk;
    g->batch_tmp_capacity = cap;
    return true;
}

enum { BATCH_SUB_COUNT = (BATCH_NODES + 15) / 16 };

static bool build_batch_edges(const batch_node *nodes, uint32_t n, uint32_t words,
                              uint64_t edges[BATCH_NODES][BATCH_WORDS], uint16_t blockers[BATCH_NODES]) {
    float x0[BATCH_NODES], y0[BATCH_NODES], x1[BATCH_NODES], y1[BATCH_NODES];
    float sx0[BATCH_SUB_COUNT], sy0[BATCH_SUB_COUNT], sx1[BATCH_SUB_COUNT], sy1[BATCH_SUB_COUNT];
    uint32_t subs = (n + 15u) >> 4;
    for (uint32_t s = 0; s < subs; s++) {
        sx0[s] = INFINITY;
        sy0[s] = INFINITY;
        sx1[s] = -INFINITY;
        sy1[s] = -INFINITY;
    }
    for (uint32_t i = 0; i < n; i++) {
        const float *b = nodes[i].bbox;
        x0[i] = b[0];
        y0[i] = b[1];
        x1[i] = b[2];
        y1[i] = b[3];
        uint32_t s = i >> 4;
        sx0[s] = fast_minf(sx0[s], b[0]);
        sy0[s] = fast_minf(sy0[s], b[1]);
        sx1[s] = fast_maxf(sx1[s], b[2]);
        sy1[s] = fast_maxf(sy1[s], b[3]);
    }
    bool any_edge = false;
    for (uint32_t i = 0; i + 1u < n; i++) {
        float ax0 = x0[i], ay0 = y0[i], ax1 = x1[i], ay1 = y1[i];
        uint32_t w0 = (i + 1u) >> 6;
        for (uint32_t w = w0; w < words; w++) {
            uint32_t s_lo = w == w0 ? ((i + 1u) >> 4) : (w << 2);
            uint32_t s_hi = (w + 1u) << 2;
            if (s_hi > subs) {
                s_hi = subs;
            }
            uint64_t mask = 0u;
            for (uint32_t s = s_lo; s < s_hi; s++) {
                if (!(ax0 < sx1[s] && sx0[s] < ax1 && ay0 < sy1[s] && sy0[s] < ay1)) {
                    continue;
                }
                uint32_t j_lo = s << 4;
                if (j_lo <= i) {
                    j_lo = i + 1u;
                }
                uint32_t j_hi = (s + 1u) << 4;
                if (j_hi > n) {
                    j_hi = n;
                }
                uint32_t sub_mask = 0u;
                for (uint32_t j = j_lo; j < j_hi; j++) {
                    uint32_t ov = (uint32_t)((ax0 < x1[j]) & (x0[j] < ax1) & (ay0 < y1[j]) & (y0[j] < ay1));
                    sub_mask |= ov << (j & 15u);
                }
                if (sub_mask != 0u) {
                    mask |= (uint64_t)sub_mask << ((s & 3u) << 4);
                }
            }
            edges[i][w] = mask;
            if (mask != 0u) {
                any_edge = true;
                uint64_t tmp = mask;
                uint32_t base = w << 6;
                while (tmp != 0u) {
                    uint32_t bit = umber_base_ctz64(tmp);
                    tmp &= tmp - 1u;
                    blockers[base | bit]++;
                }
            }
        }
    }
    return any_edge;
}

static umber_pipeline pick_ready_pipe(uint16_t ready[UMBER_PIPE_COUNT][BATCH_NODES],
                                      const uint16_t ready_head[UMBER_PIPE_COUNT],
                                      const uint16_t ready_tail[UMBER_PIPE_COUNT], uint32_t n, umber_pipeline cur) {
    uint32_t best_cnt = 0u;
    uint32_t best_idx = n;
    for (int p = 0; p < UMBER_PIPE_COUNT; p++) {
        uint32_t cnt = (uint32_t)(ready_tail[p] - ready_head[p]);
        if (cnt > best_cnt || (cnt == best_cnt && cnt > 0u && ready[p][ready_head[p]] < best_idx)) {
            best_cnt = cnt;
            best_idx = ready[p][ready_head[p]];
            cur = (umber_pipeline)p;
        }
    }
    return cur;
}

static uint32_t schedule_batch_nodes(const batch_node *nodes, uint32_t n, uint32_t words,
                                     const uint64_t edges[BATCH_NODES][BATCH_WORDS], uint16_t blockers[BATCH_NODES],
                                     bool any_edge, uint16_t order[BATCH_NODES]) {
    uint16_t ready[UMBER_PIPE_COUNT][BATCH_NODES];
    uint16_t ready_head[UMBER_PIPE_COUNT] = {0};
    uint16_t ready_tail[UMBER_PIPE_COUNT] = {0};
    for (uint32_t i = 0; i < n; i++) {
        if (blockers[i] == 0u) {
            umber_pipeline p = nodes[i].pipe;
            ready[p][ready_tail[p]++] = (uint16_t)i;
        }
    }
    umber_pipeline cur = nodes[0].pipe;
    uint32_t moved = 0u;
    if (!any_edge) {
        uint32_t step = 0u;
        while (step < n) {
            if (ready_head[cur] == ready_tail[cur]) {
                cur = pick_ready_pipe(ready, ready_head, ready_tail, n, cur);
            }
            while (ready_head[cur] < ready_tail[cur]) {
                uint32_t pick = ready[cur][ready_head[cur]++];
                order[step] = (uint16_t)pick;
                moved |= pick ^ step;
                step++;
            }
        }
        return moved;
    }
    for (uint32_t step = 0u; step < n; step++) {
        if (ready_head[cur] == ready_tail[cur]) {
            cur = pick_ready_pipe(ready, ready_head, ready_tail, n, cur);
        }
        uint32_t pick = ready[cur][ready_head[cur]++];
        order[step] = (uint16_t)pick;
        moved |= pick ^ step;
        if (pick + 1u < n) {
            for (uint32_t w = (pick + 1u) >> 6; w < words; w++) {
                uint64_t mask = edges[pick][w];
                while (mask != 0u) {
                    uint32_t bit = umber_base_ctz64(mask);
                    mask &= mask - 1u;
                    uint32_t j = (w << 6) | bit;
                    if (--blockers[j] == 0u) {
                        umber_pipeline p = nodes[j].pipe;
                        ready[p][ready_tail[p]++] = (uint16_t)j;
                    }
                }
            }
        }
    }
    return moved;
}

static bool batch_chunk(umber *g, const batch_node *nodes, uint32_t n, uint32_t stretch_start, uint32_t total_out) {
    uint16_t blockers[BATCH_NODES] = {0};
    uint64_t edges[BATCH_NODES][BATCH_WORDS];
    uint16_t order[BATCH_NODES];
    uint32_t words = (n + 63u) >> 6;
    bool any_edge = build_batch_edges(nodes, n, words, edges, blockers);
    if (schedule_batch_nodes(nodes, n, words, edges, blockers, any_edge, order) == 0u) {
        return true;
    }
    uint32_t first_diff = 0u;
    while (first_diff < n && order[first_diff] == first_diff) {
        first_diff++;
    }
    uint32_t last_diff = n;
    while (last_diff > first_diff && order[last_diff - 1u] == last_diff - 1u) {
        last_diff--;
    }
    uint32_t copy_first = nodes[first_diff].first;
    uint32_t copy_end = nodes[last_diff - 1u].first + nodes[last_diff - 1u].count;
    uint32_t total = copy_end - copy_first;
    bool swap_whole = stretch_start == 0 && copy_end == total_out && copy_first < total;
    if (!ensure_batch_tmp(g, swap_whole ? total_out : total)) {
        return false;
    }
    uint32_t out = 0;
    if (swap_whole && copy_first > 0) {
        memcpy(g->batch_tmp, g->opt_instances, (size_t)copy_first * sizeof *g->batch_tmp);
        memcpy(g->batch_kinds, g->opt_kinds, (size_t)copy_first * sizeof *g->batch_kinds);
        out = copy_first;
    }
    for (uint32_t step = first_diff; step < last_diff; step++) {
        const batch_node *nd = &nodes[order[step]];
        memcpy(g->batch_tmp + out, g->opt_instances + nd->first, nd->count * sizeof *g->batch_tmp);
        memcpy(g->batch_kinds + out, g->opt_kinds + nd->first, nd->count * sizeof *g->batch_kinds);
        out += nd->count;
    }
    if (swap_whole) {
        umber_instance *ti = g->opt_instances;
        g->opt_instances = g->batch_tmp;
        g->batch_tmp = ti;
        uint8_t *tk = g->opt_kinds;
        g->opt_kinds = g->batch_kinds;
        g->batch_kinds = tk;
        uint32_t tc = g->opt_instance_capacity;
        g->opt_instance_capacity = g->batch_tmp_capacity;
        g->batch_tmp_capacity = tc;
        return true;
    }
    memcpy(g->opt_instances + copy_first, g->batch_tmp, total * sizeof *g->batch_tmp);
    memcpy(g->opt_kinds + copy_first, g->batch_kinds, total * sizeof *g->batch_kinds);
    return true;
}

static bool batch_stretch_instances(umber *g, bool split, uint32_t stretch_start, uint32_t start, uint32_t end) {
    if (end <= start + 2) {
        return true;
    }
    bool compact_batch = g->backend != NULL && g->backend->compact_batch && !split;
    batch_node nodes[BATCH_NODES];
    uint32_t pos = start;
    while (pos < end) {
        uint32_t chunk_switches = 0;
        uint32_t n = build_batch_nodes(g, split, compact_batch, pos, end, nodes, &chunk_switches);
        uint32_t chunk_end = nodes[n - 1].first + nodes[n - 1].count;
        if (n >= 3 && chunk_switches >= 2 && !batch_chunk(g, nodes, n, stretch_start, end)) {
            return false;
        }
        pos = chunk_end;
    }
    return true;
}

typedef struct intake_diag {
    uint64_t placement_ns;
    uint64_t lens_plan_ns;
    uint64_t coalesce_ns;
    uint64_t occlusion_ns;
    uint64_t batch_ns;
    uint64_t material_compact_ns;
    uint64_t opt_total_ns;
    uint32_t instances_before_optimization;
    uint32_t instances_after_optimization;
} intake_diag;

enum { OCC_PATCH_CAP = 64 };

typedef struct occ_patch {
    uint32_t idx;
    uint32_t count;
    float pieces[4][4];
} occ_patch;

static bool instance_can_punch(const umber_instance *in, uint8_t kind, const clear_fold *cf, uint32_t idx) {
    uint32_t ik = in->meta[0];
    return (ik == UMBER_I_SHADOW || ik == UMBER_I_FILL || ik == UMBER_I_GRADIENT ||
            (ik == UMBER_I_MATERIAL && (in->meta[3] & UMBER_INST_GLASS) == 0)) &&
           kind != UMBER_STAT_PUNCH && in->c0[3] > 0.0f && !(cf->defer && idx == 0);
}

static bool occlude_stretch_reverse(umber *g, const clear_fold *cf, uint32_t s_begin, uint32_t s_end,
                                    bool first_stretch, uint32_t *out_count) {
    uint32_t occ_count = 0;
    float occ_bbox[4] = {0};
    uint32_t stretch_start = *out_count;
    for (uint32_t rev = s_end; rev > s_begin; rev--) {
        uint32_t idx = rev - 1;
        if (first_stretch && g->opt_skip[idx]) {
            continue;
        }
        const umber_instance *in = &g->instances[idx];
        uint8_t kind = g->inst_kinds[idx];
        if (instance_can_punch(in, kind, cf, idx) && occ_count > 0 && quads_overlap(in->quad, occ_bbox)) {
            float pieces[4][4];
            uint32_t np = 0;
            punch_quad_by_occs(in, g->opt_occs, occ_count, pieces, &np);
            for (uint32_t p = 0; p < np; p++) {
                umber_instance copy = *in;
                memcpy(copy.quad, pieces[p], sizeof copy.quad);
                if (!push_opt_instance(g, out_count, &copy, kind)) {
                    return false;
                }
            }
        } else if (!push_opt_instance(g, out_count, in, kind)) {
            return false;
        }
        occ_box ob;
        if (extract_occluder(g, in, kind, &ob) && !push_occ(g, &occ_count, occ_bbox, ob)) {
            return false;
        }
    }
    uint32_t lo = stretch_start, hi = *out_count;
    while (lo + 1 < hi) {
        hi--;
        umber_instance ti = g->opt_instances[lo];
        g->opt_instances[lo] = g->opt_instances[hi];
        g->opt_instances[hi] = ti;
        uint8_t tk = g->opt_kinds[lo];
        g->opt_kinds[lo] = g->opt_kinds[hi];
        g->opt_kinds[hi] = tk;
        lo++;
    }
    return true;
}

static bool ensure_skip_zeroed(umber *g, uint32_t s_begin, uint32_t s_end, bool *skip_ready) {
    if (*skip_ready) {
        return true;
    }
    if (!ensure_opt_skip(g, s_end)) {
        return false;
    }
    memset(g->opt_skip + s_begin, 0, (s_end - s_begin) * sizeof *g->opt_skip);
    *skip_ready = true;
    return true;
}

static bool copy_occluded_stretch(umber *g, uint32_t s_begin, uint32_t s_end, bool any_skip, const occ_patch *patches,
                                  uint32_t patch_count, uint32_t extra_pieces, uint32_t *out_count) {
    uint32_t len = s_end - s_begin;
    uint32_t worst = 0;
    if (!umber_base_add_u32(*out_count, len, &worst) || !umber_base_add_u32(worst, extra_pieces, &worst) ||
        !ensure_opt_instances(g, worst)) {
        return false;
    }
    uint32_t out = *out_count;
    umber_instance *dst = g->opt_instances;
    uint8_t *dst_k = g->opt_kinds;
    const umber_instance *src = g->instances;
    const uint8_t *src_k = g->inst_kinds;
    if (!any_skip && patch_count == 0) {
        memcpy(dst + out, src + s_begin, (size_t)len * sizeof *dst);
        memcpy(dst_k + out, src_k + s_begin, (size_t)len * sizeof *dst_k);
        *out_count = out + len;
        return true;
    }
    uint32_t pi = patch_count;
    const uint8_t *skip = g->opt_skip;
    uint32_t idx = s_begin;
    while (idx < s_end) {
        uint8_t flag = skip[idx];
        if (flag == 0) {
            uint32_t run_start = idx++;
            while (idx < s_end && skip[idx] == 0) {
                idx++;
            }
            uint32_t run_len = idx - run_start;
            memcpy(dst + out, src + run_start, (size_t)run_len * sizeof *dst);
            memcpy(dst_k + out, src_k + run_start, (size_t)run_len * sizeof *dst_k);
            out += run_len;
        } else if (flag == 2) {
            const occ_patch *pt = &patches[--pi];
            assert(pt->idx == idx);
            for (uint32_t p = pt->count; p > 0; p--) {
                dst[out] = src[idx];
                memcpy(dst[out].quad, pt->pieces[p - 1], sizeof dst[out].quad);
                dst_k[out] = src_k[idx];
                out++;
            }
            idx++;
        } else {
            idx++;
        }
    }
    *out_count = out;
    return true;
}

static bool occlude_stretch(umber *g, const clear_fold *cf, uint32_t s_begin, uint32_t s_end, bool first_stretch,
                            uint32_t *out_count) {
    bool skip_ready = false;
    bool any_skip = false;
    if (first_stretch) {
        if (!mark_clear_fills(g, s_begin, s_end, cf, &any_skip)) {
            return false;
        }
        skip_ready = any_skip;
    }
    uint32_t occ_count = 0;
    float occ_bbox[4] = {0};
    occ_patch patches[OCC_PATCH_CAP];
    uint32_t patch_count = 0;
    uint32_t extra_pieces = 0;
    const uint8_t *kinds = g->inst_kinds;
    for (uint32_t rev = s_end; rev > s_begin; rev--) {
        uint32_t idx = rev - 1;
        uint8_t kind = kinds[idx];
        if (kind == UMBER_STAT_GLYPH || kind == UMBER_STAT_BORDER || kind == UMBER_STAT_ARC ||
            kind == UMBER_STAT_PUNCH) {
            continue;
        }
        if (skip_ready && g->opt_skip[idx]) {
            continue;
        }
        const umber_instance *in = &g->instances[idx];
        if (occ_count > 0 && instance_can_punch(in, kind, cf, idx) && quads_overlap(in->quad, occ_bbox)) {
            float pieces[4][4];
            uint32_t np = 0;
            punch_quad_by_occs(in, g->opt_occs, occ_count, pieces, &np);
            if (np == 0) {
                if (!ensure_skip_zeroed(g, s_begin, s_end, &skip_ready)) {
                    return false;
                }
                g->opt_skip[idx] = 1;
                any_skip = true;
            } else if (np != 1 || memcmp(pieces[0], in->quad, sizeof pieces[0]) != 0) {
                if (patch_count == OCC_PATCH_CAP) {
                    if (!ensure_opt_skip(g, s_end)) {
                        return false;
                    }
                    memset(g->opt_skip + s_begin, 0, (s_end - s_begin) * sizeof *g->opt_skip);
                    bool dummy_skip = false;
                    if (first_stretch && !mark_clear_fills(g, s_begin, s_end, cf, &dummy_skip)) {
                        return false;
                    }
                    return occlude_stretch_reverse(g, cf, s_begin, s_end, first_stretch, out_count);
                }
                if (!ensure_skip_zeroed(g, s_begin, s_end, &skip_ready)) {
                    return false;
                }
                patches[patch_count].idx = idx;
                patches[patch_count].count = np;
                memcpy(patches[patch_count].pieces, pieces, (size_t)np * sizeof pieces[0]);
                patch_count++;
                extra_pieces += np;
                g->opt_skip[idx] = 2;
            }
        }
        occ_box ob;
        if (extract_occluder(g, in, kind, &ob) && !push_occ(g, &occ_count, occ_bbox, ob)) {
            return false;
        }
    }
    return copy_occluded_stretch(g, s_begin, s_end, any_skip, patches, patch_count, extra_pieces, out_count);
}

static bool optimize_stretch(umber *g, bool split, const clear_fold *cf, uint32_t s_begin, uint32_t s_end,
                             bool first_stretch, uint32_t *out_count, uint32_t *out_op_count, intake_diag *diag) {
    if (s_begin == s_end) {
        return true;
    }
    uint32_t stretch_start = *out_count;
    bool do_occ = (g->opt_disable & UMBER_OPT_NO_OCCLUSION) == 0;
    bool do_batch = (g->opt_disable & UMBER_OPT_NO_BATCH) == 0;
    uint64_t t0 = do_occ ? now_ns() : 0;
    if (do_occ) {
        if (!occlude_stretch(g, cf, s_begin, s_end, first_stretch, out_count)) {
            return false;
        }
        if (diag != NULL) {
            diag->occlusion_ns += now_ns() - t0;
        }
    } else {
        for (uint32_t idx = s_begin; idx < s_end; idx++) {
            if (!push_opt_instance(g, out_count, &g->instances[idx], g->inst_kinds[idx])) {
                return false;
            }
        }
    }
    if (do_batch) {
        uint64_t tb0 = now_ns();
        uint32_t batch_start = (first_stretch && cf->defer && stretch_start == 0) ? 1u : stretch_start;
        if (!batch_stretch_instances(g, split, stretch_start, batch_start, *out_count)) {
            return false;
        }
        if (diag != NULL) {
            diag->batch_ns += now_ns() - tb0;
        }
    }
    return emit_opt_range_ops(g, out_op_count, split, stretch_start, *out_count);
}

/* Moves each lens take to the earliest preceding take across disjoint placed instance quads. */
static void coalesce_lens_takes(umber *g, uint32_t op_limit) {
    uint32_t takes = 0;
    for (uint32_t i = 0; i < op_limit; i++) {
        if (g->ops[i].kind == UMBER_OP_TAKE) {
            takes++;
        }
    }
    if (takes < 2) {
        return;
    }
    for (uint32_t q = 0; q < op_limit; q++) {
        if (g->ops[q].kind != UMBER_OP_TAKE) {
            continue;
        }
        int32_t tr[4];
        take_region_union(&g->ops[q].take, tr);
        uint32_t dest = q;
        bool blocked = false;
        for (uint32_t i = q; i > 0 && !blocked; i--) {
            const umber_op *o = &g->ops[i - 1];
            if (o->kind == UMBER_OP_TAKE) {
                if (i == q || g->ops[i].kind != UMBER_OP_TAKE) {
                    dest = i;
                }
                continue;
            }
            for (uint32_t idx = o->first; idx < o->first + o->count; idx++) {
                if (quad_overlaps_i32_region(g->instances[idx].quad, tr)) {
                    blocked = true;
                    break;
                }
            }
        }
        if (dest < q) {
            umber_op moved = g->ops[q];
            memmove(&g->ops[dest + 1], &g->ops[dest], (size_t)(q - dest) * sizeof *g->ops);
            g->ops[dest] = moved;
        }
    }
}

static void reverse_ops(umber_op *ops, uint32_t lo, uint32_t hi) {
    while (lo + 1 < hi) {
        hi--;
        umber_op tmp = ops[lo];
        ops[lo] = ops[hi];
        ops[hi] = tmp;
        lo++;
    }
}

static void rotate_side_ops_front(umber *g, uint32_t main_op_count) {
    if (main_op_count >= g->op_count) {
        g->main_op = 0;
        return;
    }
    reverse_ops(g->ops, 0, main_op_count);
    reverse_ops(g->ops, main_op_count, g->op_count);
    reverse_ops(g->ops, 0, g->op_count);
    g->main_op = g->op_count - main_op_count;
}

static bool optimize_op_range(umber *g, bool split, const clear_fold *cf, uint32_t op_begin, uint32_t op_end,
                              bool first_stretch, uint32_t *out_count, uint32_t *out_op_count, intake_diag *diag) {
    uint32_t i = op_begin;
    while (i < op_end) {
        const umber_op *o = &g->ops[i];
        if (o->kind == UMBER_OP_TAKE || o->kind == UMBER_OP_COMPOSE) {
            if (!push_opt_op(g, out_op_count, *o)) {
                return false;
            }
            first_stretch = false;
            i++;
            continue;
        }
        if (o->pipe == UMBER_PIPE_PUNCH) {
            uint32_t start = *out_count;
            for (uint32_t k = o->first; k < o->first + o->count; k++) {
                if (!push_opt_instance(g, out_count, &g->instances[k], g->inst_kinds[k])) {
                    return false;
                }
            }
            if (!push_opt_op(g, out_op_count,
                             (umber_op){.kind = UMBER_OP_DRAW, .first = start, .count = o->count, .pipe = o->pipe})) {
                return false;
            }
            first_stretch = false;
            i++;
            continue;
        }
        uint32_t s_begin = o->first;
        uint32_t s_end = o->first + o->count;
        i++;
        while (i < op_end && g->ops[i].kind == UMBER_OP_DRAW && g->ops[i].pipe != UMBER_PIPE_PUNCH) {
            s_end = g->ops[i].first + g->ops[i].count;
            i++;
        }
        if (!optimize_stretch(g, split, cf, s_begin, s_end, first_stretch, out_count, out_op_count, diag)) {
            return false;
        }
        first_stretch = false;
    }
    return true;
}

static bool optimize_own_instances(umber *g, bool split, const clear_fold *cf, uint32_t main_op_count,
                                   uint32_t main_inst_count, intake_diag *diag) {
    if (g->instance_count == 0 || (g->opt_disable & (UMBER_OPT_NO_OCCLUSION | UMBER_OPT_NO_BATCH)) ==
                                      (UMBER_OPT_NO_OCCLUSION | UMBER_OPT_NO_BATCH)) {
        g->main_instances = main_inst_count;
        rotate_side_ops_front(g, main_op_count);
        return true;
    }
    uint32_t out_count = 0;
    uint32_t out_op_count = 0;
    if (!optimize_op_range(g, split, cf, 0, main_op_count, true, &out_count, &out_op_count, diag)) {
        return false;
    }
    uint32_t opt_main_inst = out_count;
    uint32_t opt_main_ops = out_op_count;
    if (!optimize_op_range(g, split, cf, main_op_count, g->op_count, false, &out_count, &out_op_count, diag)) {
        return false;
    }
    umber_instance *ti = g->instances;
    g->instances = g->opt_instances;
    g->opt_instances = ti;
    uint8_t *tk = g->inst_kinds;
    g->inst_kinds = g->opt_kinds;
    g->opt_kinds = tk;
    uint32_t tc = g->instance_capacity;
    g->instance_capacity = g->opt_instance_capacity;
    g->opt_instance_capacity = tc;
    g->instance_count = out_count;
    umber_op *to = g->ops;
    g->ops = g->opt_ops;
    g->opt_ops = to;
    uint32_t toc = g->op_capacity;
    g->op_capacity = g->opt_op_capacity;
    g->opt_op_capacity = toc;
    g->op_count = out_op_count;
    g->main_instances = opt_main_inst;
    rotate_side_ops_front(g, opt_main_ops);
    return true;
}

static umber_element_cost *find_element_cost(umber_record *r, const uint16_t hash[ELEM_HASH_CAP], uint32_t element,
                                             umber_element_cost *hint) {
    if (hint != NULL && hint->element == element) {
        return hint;
    }
    uint32_t idx = overflow_hash(element) & (ELEM_HASH_CAP - 1u);
    while (hash[idx] != 0u) {
        umber_element_cost *c = &r->elements[hash[idx] - 1u];
        if (c->element == element) {
            return c;
        }
        idx = (idx + 1u) & (ELEM_HASH_CAP - 1u);
    }
    return NULL;
}

static void tally_own_record(const umber *g, umber_record *r, clear_fold *cf, int vp_w, int vp_h) {
    uint32_t main_n = g->main_instances;
    r->instances = main_n;
    r->backdrop_passes = 0;
    r->backdrop_instances = 0;
    for (uint32_t i = 0; i < g->main_op; i++) {
        if (g->ops[i].kind == UMBER_OP_COMPOSE) {
            r->backdrop_passes++;
        } else if (g->ops[i].kind == UMBER_OP_DRAW) {
            r->backdrop_instances += g->ops[i].count;
        }
    }
    bool kinds = (r->recorded & UMBER_RECORD_KINDS) != 0;
    bool vp = (r->recorded & UMBER_RECORD_VIEWPORT_AREA) != 0 && vp_w > 0 && vp_h > 0;
    bool elems = (r->recorded & UMBER_RECORD_ELEMENTS) != 0;
    if (!kinds && !vp && !elems) {
        return;
    }
    umber_element_cost *hint = NULL;
    for (uint32_t idx = 0; idx < main_n; idx++) {
        const umber_instance *in = &g->instances[idx];
        uint64_t pixels = (kinds || elems) ? instance_pixels(in) : 0;
        uint8_t sk = g->inst_kinds[idx];
        bool other = cf->defer && idx > 0;
        if (kinds) {
            r->kind_instances[sk]++;
            r->kind_pixels[sk] = sat_add_u64(r->kind_pixels[sk], pixels);
            if (other && sk == UMBER_STAT_FILL) {
                cf->other_fill_pixels = sat_add_u64(cf->other_fill_pixels, pixels);
            }
        }
        if (vp) {
            uint64_t vp_pixels = instance_viewport_pixels(in, vp_w, vp_h);
            r->viewport_kind_pixels[sk] = sat_add_u64(r->viewport_kind_pixels[sk], vp_pixels);
            if (other && sk == UMBER_STAT_FILL) {
                cf->other_fill_vp_pixels = sat_add_u64(cf->other_fill_vp_pixels, vp_pixels);
            }
        }
        if (elems) {
            umber_element_cost *ec = find_element_cost(r, g->elem_hash, in->meta[2], hint);
            if (ec != NULL) {
                hint = ec;
                ec->instances++;
                ec->pixels = sat_add_u64(ec->pixels, pixels);
                if (other && ec == cf->ec) {
                    cf->other_ec_pixels = sat_add_u64(cf->other_ec_pixels, pixels);
                }
                if (in->meta[0] == UMBER_I_GLYPH) {
                    ec->glyphs++;
                }
            }
        }
    }
}

static intake_status run_frame_optimizers(umber *g, bool split, const clear_fold *cf, uint32_t main_op_count,
                                          uint32_t main_inst_count, intake_diag *diag) {
    uint64_t t_opt0 = now_ns();
    if ((g->opt_disable & UMBER_OPT_NO_COALESCE) == 0) {
        coalesce_lens_takes(g, main_op_count);
    }
    uint64_t t_opt1 = now_ns();
    if (diag != NULL) {
        if ((g->opt_disable & UMBER_OPT_NO_COALESCE) == 0) {
            diag->coalesce_ns += t_opt1 - t_opt0;
        }
        diag->instances_before_optimization = main_inst_count;
    }
    if (!optimize_own_instances(g, split, cf, main_op_count, main_inst_count, diag)) {
        return starved(g, "instances");
    }
    uint64_t t_opt2 = now_ns();
    if ((g->opt_disable & UMBER_OPT_NO_MATERIAL_COMPACT) == 0 && !compact_used_materials(g)) {
        return starved(g, "materials");
    }
    uint64_t t_opt3 = now_ns();
    if (diag != NULL) {
        if ((g->opt_disable & UMBER_OPT_NO_MATERIAL_COMPACT) == 0) {
            diag->material_compact_ns += t_opt3 - t_opt2;
        }
        diag->opt_total_ns += t_opt3 - t_opt0;
        diag->instances_after_optimization = g->main_instances;
    }
    return INTAKE_DONE;
}

static void reset_intake_state(umber *g, umber_record *r, overflow_set *ov, frame_overlay *over) {
    g->instance_count = 0;
    g->op_count = 0;
    g->main_op = 0;
    g->main_instances = 0;
    g->material_count = 0;
    g->has_materials = false;
    mat_map_reset(g);
    if (g->elem_hash_used) {
        memset(g->elem_hash, 0, sizeof g->elem_hash);
        g->elem_hash_used = false;
    }
    g->elem_hash_frame_valid = false;
    g->elem_hash_count = 0;
    r->instances = 0;
    r->backdrop_passes = 0;
    r->backdrop_instances = 0;
    r->viewport_width = 0;
    r->viewport_height = 0;
    r->flags &= ~(UMBER_RECORD_ELEMENTS_OVERFLOW | UMBER_RECORD_VIEWPORT_EXTENT | UMBER_RECORD_VIEWPORT_PIXELS);
    if (r->recorded & UMBER_RECORD_KINDS) {
        memset(r->kind_instances, 0, sizeof r->kind_instances);
        memset(r->kind_pixels, 0, sizeof r->kind_pixels);
    }
    if (r->recorded & UMBER_RECORD_VIEWPORT_AREA) {
        memset(r->viewport_kind_pixels, 0, sizeof r->viewport_kind_pixels);
    }
    r->element_count = 0;
    if (ov != NULL) {
        overflow_reset(ov);
    }
    r->lenses = 0;
    r->lens_fallbacks = 0;
    r->lens_row_count = 0;
    r->texts_past_box = 0;
    r->glyphs_drawn = 0;
    r->overlay_commands = 0;
    r->overlay_instances = 0;
    r->overlay_ns = 0;
    if (over != NULL) {
        over->intake_ns = 0;
    }
}

static intake_status intake(umber *g, const umber_frame *frame, umber_record *r, overflow_set *ov, frame_overlay *over,
                            bool split, int tw, int th, bool preparing, bool defer_fold, clear_fold *cf,
                            uint32_t *own_instances_out, intake_diag *diag) {
    reset_intake_state(g, r, ov, over);
    *cf = (clear_fold){.orig_clear_rgba = frame->clear, .clear_rgba = frame->clear, .folded_cmd = UINT32_MAX};
    g->orig_clear_rgba = frame->clear;
    if (!validate_frame_materials(g, frame)) {
        return INTAKE_FAILED;
    }
    uint64_t t_lp0 = now_ns();
    planned lenses = {0};
    if (!plan_frame_lenses(g, frame, r, &lenses)) {
        return starved(g, "passes");
    }
    uint64_t t_lp1 = now_ns();
    if (diag != NULL) {
        diag->lens_plan_ns += t_lp1 - t_lp0;
    }
    uint32_t first = 0;
    umber_pipeline pipe = UMBER_PIPE_FLAT;
    intake_status status =
        intake_frame_commands(g, frame, r, ov, &lenses, split, &first, &pipe, tw, th, !preparing, defer_fold, cf);
    if (status != INTAKE_DONE) {
        return status;
    }
    if (!end_draw_to(g, &first, g->instance_count, pipe)) {
        return starved(g, "passes");
    }
    uint32_t main_op_count = g->op_count;
    uint32_t main_inst_count = g->instance_count;
    if (lenses.side_count > 0) {
        status = compose_backdrops(g, frame, &lenses, cf, split, tw, th);
        if (status != INTAKE_DONE) {
            return status;
        }
    }
    status = run_frame_optimizers(g, split, cf, main_op_count, main_inst_count, diag);
    if (status != INTAKE_DONE) {
        return status;
    }
    tally_own_record(g, r, cf, preparing ? 0 : tw, preparing ? 0 : th);
    if (own_instances_out != NULL) {
        *own_instances_out = g->main_instances;
    }
    first = g->instance_count;
    pipe = UMBER_PIPE_FLAT;
    if (over != NULL) {
        if (g->op_count > g->main_op && g->ops[g->op_count - 1].kind == UMBER_OP_DRAW &&
            g->ops[g->op_count - 1].first + g->ops[g->op_count - 1].count == g->instance_count) {
            first = g->ops[--g->op_count].first;
            pipe = g->ops[g->op_count].pipe;
        }
        status = intake_overlay_commands(g, frame, r, over, split, &first, &pipe);
        if (status != INTAKE_DONE) {
            return status;
        }
        if (!end_draw_to(g, &first, g->instance_count, pipe)) {
            return starved(g, "passes");
        }
    }
    if ((r->recorded & UMBER_RECORD_ELEMENTS) != 0) {
        g->elem_hash_frame = r->frame;
        g->elem_hash_count = r->element_count;
        g->elem_hash_frame_valid = true;
    }
    return INTAKE_DONE;
}

static int intake_whole(umber *g, const umber_frame *frame, umber_record *r, overflow_set *ov, frame_overlay *over,
                        bool reset_text_counters, bool split, int tw, int th, bool preparing, bool defer_fold,
                        clear_fold *cf, uint32_t *own_instances_out, intake_diag *diag, bool *retried_out) {
    g->frame_placement_ns = 0;
    umber_text_begin(g->text, reset_text_counters);
    intake_status taken;
    bool retried = false;
    for (;;) {
        taken = intake(g, frame, r, ov, over, split, tw, th, preparing, defer_fold, cf, own_instances_out, diag);
        if (taken != INTAKE_FAILED || !umber_text_retry(g->text)) {
            break;
        }
        retried = true;
    }
    umber_text_end(g->text);
    if (retried_out != NULL) {
        *retried_out = retried;
    }
    if (diag != NULL) {
        diag->placement_ns += g->frame_placement_ns;
    }
    return taken == INTAKE_DONE;
}

static void overlay_keep(umber *g, const umber_record *r);
static const umber_record *overlay_finished(umber *g);
static uint64_t overlay_before_frame(umber *g, umber_target *target, uint64_t *polled);

static void premul_rgba(uint32_t rgba, float out[4]) {
    float c[4];
    straight(rgba, c);
    for (int k = 0; k < 3; k++) {
        out[k] = c[k] * c[3];
    }
    out[3] = c[3];
}

static umber_plan frame_plan(umber *g, const clear_fold *cf, const umber_record *r, bool background, bool no_lenses,
                             bool no_blur, bool split, uint32_t max_w, uint32_t max_h) {
    umber_plan plan = {
        .frame = r->frame,
        .image_loss_generation = g->backend->image_loss_generation,
        .recording = r->recorded,
        .no_lenses = no_lenses,
        .no_blur = no_blur,
        .split_pipelines = split,
        .max_render_width = max_w,
        .max_render_height = max_h,
        .fold_first_fill = cf->defer,
        .fold_cover = {cf->cover[0], cf->cover[1]},
        .instances = g->instances,
        .inst_kinds = g->inst_kinds,
        .instance_count = g->instance_count,
        .ops = g->ops,
        .op_count = g->op_count,
        .main_op = g->main_op,
        .materials = g->materials,
        .material_count = g->material_count,
        .studio = g->studio,
        .has_materials = g->material_count > 0,
        .text_inv_gamma = 1.0f / g->text_optics.gamma,
        .text_contrast = g->text_optics.contrast,
    };
    premul_rgba(cf->clear_rgba, plan.clear);
    premul_rgba(cf->orig_clear_rgba, plan.scratch_clear);
    if (cf->defer) {
        premul_rgba(cf->deferred_rgba, plan.folded_clear);
    }
    if (!background) {
        plan.atlas = umber_text_atlas(g->text, plan.atlas_dirty, plan.atlas_dirty_rects, &plan.atlas_dirty_count);
    }
    return plan;
}

static void omit_folded_fill(umber_record *r, const clear_fold *cf) {
    if (r->instances > 0) {
        r->instances--;
    }
    if ((r->recorded & UMBER_RECORD_KINDS) != 0 && r->kind_instances[UMBER_STAT_FILL] > 0) {
        r->kind_instances[UMBER_STAT_FILL]--;
        r->kind_pixels[UMBER_STAT_FILL] = cf->other_fill_pixels;
    }
    if ((r->recorded & UMBER_RECORD_VIEWPORT_AREA) != 0) {
        r->viewport_kind_pixels[UMBER_STAT_FILL] = cf->other_fill_vp_pixels;
    }
    if ((r->recorded & UMBER_RECORD_ELEMENTS) != 0 && cf->ec != NULL && cf->ec->instances > 0) {
        cf->ec->instances--;
        cf->ec->pixels = cf->other_ec_pixels;
    }
}

typedef struct fp_acc {
    uint64_t a;
    uint64_t b;
    uint64_t c;
    uint64_t d;
} fp_acc;

static inline uint64_t fp_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static inline void fp_init(fp_acc *s) {
    s->a = UINT64_C(0x243f6a8885a308d3);
    s->b = UINT64_C(0x13198a2e03707344);
    s->c = UINT64_C(0xa4093822299f31d0);
    s->d = UINT64_C(0x082efa98ec4e6c89);
}

static inline void fp_u64x4(fp_acc *s, uint64_t w0, uint64_t w1, uint64_t w2, uint64_t w3) {
    uint64_t a = (s->a ^ w0) * UINT64_C(0x9e3779b97f4a7c15);
    uint64_t b = (s->b ^ w1) * UINT64_C(0xbf58476d1ce4e5b9);
    uint64_t c = (s->c ^ w2) * UINT64_C(0x94d049bb133111eb);
    uint64_t d = (s->d ^ w3) * UINT64_C(0xa0761d6478bd642f);
    s->a = (a << 27) | (a >> 37);
    s->b = (b << 31) | (b >> 33);
    s->c = (c << 29) | (c >> 35);
    s->d = (d << 33) | (d >> 31);
}

static void fp_bytes(fp_acc *s, const void *data, size_t bytes) {
    const uint8_t *p = data;
    s->a ^= (uint64_t)bytes;
    size_t i = 0;
    for (; i + 32 <= bytes; i += 32) {
        uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        memcpy(&w0, p + i, 8);
        memcpy(&w1, p + i + 8, 8);
        memcpy(&w2, p + i + 16, 8);
        memcpy(&w3, p + i + 24, 8);
        fp_u64x4(s, w0, w1, w2, w3);
    }
    if (i < bytes) {
        uint8_t tail[32] = {0};
        memcpy(tail, p + i, bytes - i);
        uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        memcpy(&w0, tail, 8);
        memcpy(&w1, tail + 8, 8);
        memcpy(&w2, tail + 16, 8);
        memcpy(&w3, tail + 24, 8);
        fp_u64x4(s, w0, w1, w2, w3);
    }
}

static bool fingerprint_frame_inputs(const umber_frame *frame, uint64_t *h0_out, uint64_t *h1_out) {
    if (frame->count > 0 && frame->commands == NULL) {
        return false;
    }
    uint32_t clip_n = frame->clips != NULL ? frame->clip_count : 0u;
    uint32_t lens_n = frame->lenses != NULL ? frame->lens_count : 0u;
    uint32_t mat_n = frame->materials != NULL ? frame->material_count : 0u;
    uint32_t pl_n = frame->placements != NULL ? frame->placement_count : 0u;
    fp_acc s;
    fp_init(&s);
    fp_u64x4(&s, ((uint64_t)frame->count << 32) | clip_n, ((uint64_t)lens_n << 32) | mat_n,
             ((uint64_t)pl_n << 32) | frame->clear, frame->studio != NULL ? 1u : 0u);
    if (clip_n > 0) {
        fp_bytes(&s, frame->clips, (size_t)clip_n * 4u * sizeof *frame->clips);
    }
    if (lens_n > 0) {
        fp_bytes(&s, frame->lenses, (size_t)lens_n * sizeof *frame->lenses);
    }
    if (mat_n > 0) {
        fp_bytes(&s, frame->materials, (size_t)mat_n * sizeof *frame->materials);
    }
    if (pl_n > 0) {
        fp_bytes(&s, frame->placements, (size_t)pl_n * sizeof *frame->placements);
    }
    if (frame->studio != NULL) {
        fp_bytes(&s, frame->studio, sizeof *frame->studio);
    }
    for (uint32_t i = 0; i < frame->count; i++) {
        const umber_command *c = &frame->commands[i];
        const uint8_t *b = (const uint8_t *)c;
        uint64_t w[9];
        memcpy(w, b, 72);
        uint64_t tail = (uint64_t)c->plane | ((uint64_t)c->reflect << 16) |
                        ((c->kind == UMBER_TEXT && c->text != NULL) ? (UINT64_C(1) << 24) : 0u);
        fp_u64x4(&s, w[0], w[1], w[2], w[3]);
        fp_u64x4(&s, w[4], w[5], w[6], w[7]);
        fp_u64x4(&s, w[8], tail, (uint64_t)i, 0u);
        if (c->kind == UMBER_TEXT && c->text != NULL && c->length > 0) {
            fp_bytes(&s, c->text, c->length);
        }
    }
    *h0_out = fp_mix64(s.a ^ (s.b >> 17) ^ (s.c << 13));
    *h1_out = fp_mix64(s.b ^ (s.a >> 23) ^ (s.d << 11) ^ UINT64_C(0xa0761d6478bd642f));
    return true;
}

static uint64_t next_plan_generation(umber *g) {
    g->plan_gen_seq++;
    uint64_t gen = ((g->id & UINT64_C(0xFFFFF)) << 44) | (g->plan_gen_seq & ((UINT64_C(1) << 44) - 1u));
    return gen != 0 ? gen : 1u;
}

typedef struct live_plan_state {
    umber *g;
    umber_target *target;
    const umber_frame *frame;
    umber_record *r;
    frame_overlay *over;
    bool preparing;
    int tw;
    int th;
    uint32_t own_instances;
    int tallied_vp_w;
    int tallied_vp_h;
    clear_fold cf;
    intake_diag diag;
    uint64_t atlas_dirty_texels;
    bool replan_failed;
    bool cache_candidate;
    plan_cache cand;
} live_plan_state;

static bool replan_live_plan(void *data, umber_plan *out);

static bool plan_cache_matches(const plan_cache *pc, const umber *g, const umber_frame *frame, uint64_t h0, uint64_t h1,
                               uint64_t atlas_gen, uint64_t run_epoch, int tw, int th, bool no_lenses, bool no_blur,
                               bool split, bool compact_batch, uint32_t max_w, uint32_t max_h, bool dynamic_extent,
                               bool background) {
    uint32_t clip_n = frame->clips != NULL ? frame->clip_count : 0u;
    uint32_t lens_n = frame->lenses != NULL ? frame->lens_count : 0u;
    uint32_t mat_n = frame->materials != NULL ? frame->material_count : 0u;
    uint32_t pl_n = frame->placements != NULL ? frame->placement_count : 0u;
    return pc->valid && pc->h0 == h0 && pc->h1 == h1 && pc->cmd_count == frame->count && pc->clip_count == clip_n &&
           pc->lens_count == lens_n && pc->mat_count == mat_n && pc->pl_count == pl_n &&
           pc->clear_rgba == frame->clear && pc->has_studio == (frame->studio != NULL) && pc->atlas_gen == atlas_gen &&
           pc->run_epoch == run_epoch && pc->images_gen == g->images_generation &&
           pc->image_loss_gen == g->backend->image_loss_generation && pc->glass == g->glass &&
           pc->text_optics.gamma == g->text_optics.gamma && pc->text_optics.contrast == g->text_optics.contrast &&
           pc->text_continuous == g->text_continuous && pc->text_quarter == g->text_quarter &&
           pc->faults == g->faults && pc->opt_disable == g->opt_disable && pc->max_w == max_w && pc->max_h == max_h &&
           pc->tw == tw && pc->th == th && pc->split == split && pc->no_lenses == no_lenses && pc->no_blur == no_blur &&
           pc->compact_batch == compact_batch && pc->dynamic_extent == dynamic_extent && pc->background == background;
}

static void apply_plan_cache_hit(live_plan_state *st, bool no_lenses, bool no_blur, bool split, uint32_t max_w,
                                 uint32_t max_h, uint64_t t0, umber_plan *out) {
    umber *g = st->g;
    const plan_cache *pc = &g->plan_cache;
    overflow_reset(&g->overflow_staging);
    st->cf = pc->cf;
    st->cf.ec = NULL;
    st->own_instances = pc->own_instances;
    st->r->instances = pc->instances;
    st->r->backdrop_passes = pc->backdrop_passes;
    st->r->backdrop_instances = pc->backdrop_instances;
    st->r->lenses = pc->lenses;
    st->r->lens_fallbacks = pc->lens_fallbacks;
    st->r->texts_past_box = pc->texts_past_box;
    st->r->glyphs_drawn = pc->glyphs_drawn;
    st->diag.instances_before_optimization = pc->instances_before_opt;
    st->diag.instances_after_optimization = pc->instances_after_opt;
    if (!pc->background) {
        umber_text_reuse_frame(g->text, pc->tile_mask, pc->atlas_hits, pc->run_hits);
    }
    *out = frame_plan(g, &st->cf, st->r, pc->background, no_lenses, no_blur, split, max_w, max_h);
    out->plan_generation = pc->plan_generation;
    out->replan = replan_live_plan;
    out->replan_data = st;
    st->atlas_dirty_texels = 0;
    st->r->cpu_ns[UMBER_SPAN_INTAKE] += now_ns() - t0;
}

static void capture_plan_cache_candidate(live_plan_state *st, uint64_t h0, uint64_t h1, uint64_t atlas_gen,
                                         uint64_t run_epoch, uint64_t plan_gen, bool no_lenses, bool no_blur,
                                         bool split, uint32_t max_w, uint32_t max_h, bool background) {
    const umber *g = st->g;
    const umber_frame *f = st->frame;
    clear_fold cf = st->cf;
    cf.ec = NULL;
    st->cand = (plan_cache){
        .h0 = h0,
        .h1 = h1,
        .cmd_count = f->count,
        .clip_count = f->clips != NULL ? f->clip_count : 0u,
        .lens_count = f->lenses != NULL ? f->lens_count : 0u,
        .mat_count = f->materials != NULL ? f->material_count : 0u,
        .pl_count = f->placements != NULL ? f->placement_count : 0u,
        .clear_rgba = f->clear,
        .has_studio = f->studio != NULL,
        .atlas_gen = atlas_gen,
        .run_epoch = run_epoch,
        .images_gen = g->images_generation,
        .image_loss_gen = g->backend->image_loss_generation,
        .glass = g->glass,
        .text_optics = g->text_optics,
        .text_continuous = g->text_continuous,
        .text_quarter = g->text_quarter,
        .faults = g->faults,
        .opt_disable = g->opt_disable,
        .max_w = max_w,
        .max_h = max_h,
        .tw = st->tw,
        .th = st->th,
        .split = split,
        .no_lenses = no_lenses,
        .no_blur = no_blur,
        .compact_batch = g->backend->compact_batch,
        .dynamic_extent = st->target->dynamic_extent,
        .background = background,
        .cf = cf,
        .own_instances = st->own_instances,
        .instances = st->r->instances,
        .backdrop_passes = st->r->backdrop_passes,
        .backdrop_instances = st->r->backdrop_instances,
        .lenses = st->r->lenses,
        .lens_fallbacks = st->r->lens_fallbacks,
        .texts_past_box = st->r->texts_past_box,
        .glyphs_drawn = st->r->glyphs_drawn,
        .instances_before_opt = st->diag.instances_before_optimization,
        .instances_after_opt = st->diag.instances_after_optimization,
        .plan_generation = plan_gen,
    };
    st->cache_candidate = true;
}

static void commit_plan_cache(umber *g, const live_plan_state *st) {
    plan_cache pc = st->cand;
    if (!pc.background) {
        if (!umber_text_frame_cache_info(g->text, &pc.tile_mask, &pc.atlas_hits, &pc.run_hits)) {
            return;
        }
        if (umber_text_atlas_generation(g->text) != pc.atlas_gen || umber_text_run_epoch(g->text) != pc.run_epoch) {
            return;
        }
    }
    pc.valid = true;
    g->plan_cache = pc;
}

static bool build_live_plan(live_plan_state *st, bool first_attempt, umber_plan *out) {
    umber *g = st->g;
    bool no_lenses = g->backend->no_lenses, no_blur = g->backend->no_blur, split = g->backend->split_pipelines;
    bool background = st->target->background != 0;
    uint32_t max_w = g->backend->max_render_width, max_h = g->backend->max_render_height;
    uint64_t t0 = now_ns();
    st->cf = (clear_fold){0};
    st->own_instances = 0;
    st->tallied_vp_w = st->tallied_vp_h = 0;
    st->cache_candidate = false;
    bool can_reuse = first_attempt && !st->preparing && st->over == NULL &&
                     (st->r->recorded & (UMBER_RECORD_ELEMENTS | UMBER_RECORD_LENSES | UMBER_RECORD_KINDS |
                                         UMBER_RECORD_VIEWPORT_AREA | UMBER_RECORD_DIAGNOSTICS)) == 0;
    uint64_t h0 = 0, h1 = 0;
    uint64_t atlas_gen = umber_text_atlas_generation(g->text);
    uint64_t run_epoch = umber_text_run_epoch(g->text);
    bool fp_ok = can_reuse && fingerprint_frame_inputs(st->frame, &h0, &h1);
    if (fp_ok && plan_cache_matches(&g->plan_cache, g, st->frame, h0, h1, atlas_gen, run_epoch, st->tw, st->th,
                                    no_lenses, no_blur, split, g->backend->compact_batch, max_w, max_h,
                                    st->target->dynamic_extent, background)) {
        apply_plan_cache_hit(st, no_lenses, no_blur, split, max_w, max_h, t0, out);
        return true;
    }
    g->plan_cache.valid = false;
    overflow_set *ov = st->preparing ? NULL : &g->overflow_staging;
    intake_diag pass_diag = {0};
    bool retried = false;
    if (!intake_whole(g, st->frame, st->r, ov, st->over, first_attempt, split, st->tw, st->th, st->preparing,
                      st->target->dynamic_extent, &st->cf, &st->own_instances, &pass_diag, &retried)) {
        return false;
    }
    if (!st->preparing && (st->r->recorded & UMBER_RECORD_VIEWPORT_AREA) != 0 && st->tw > 0 && st->th > 0) {
        st->tallied_vp_w = st->tw;
        st->tallied_vp_h = st->th;
    }
    uint64_t t1 = now_ns();
    *out = frame_plan(g, &st->cf, st->r, background, no_lenses, no_blur, split, max_w, max_h);
    out->plan_generation = next_plan_generation(g);
    out->replan = replan_live_plan;
    out->replan_data = st;
    uint64_t t2 = now_ns();
    uint64_t intake_ns = t1 - t0;
    uint64_t overlay_ns = st->over != NULL ? st->over->intake_ns : 0;
    uint64_t own_total = intake_ns > overlay_ns ? intake_ns - overlay_ns : 0;
    uint64_t batch_in_intake = pass_diag.lens_plan_ns + pass_diag.opt_total_ns;
    if (batch_in_intake > own_total) {
        batch_in_intake = own_total;
    }
    st->r->cpu_ns[UMBER_SPAN_INTAKE] += own_total - batch_in_intake;
    st->r->cpu_ns[UMBER_SPAN_BATCH] += batch_in_intake + (t2 - t1);
    st->diag.placement_ns += pass_diag.placement_ns;
    st->diag.lens_plan_ns += pass_diag.lens_plan_ns;
    st->diag.coalesce_ns += pass_diag.coalesce_ns;
    st->diag.occlusion_ns += pass_diag.occlusion_ns;
    st->diag.batch_ns += pass_diag.batch_ns;
    st->diag.material_compact_ns += pass_diag.material_compact_ns;
    st->diag.opt_total_ns += pass_diag.opt_total_ns;
    st->diag.instances_before_optimization = pass_diag.instances_before_optimization;
    st->diag.instances_after_optimization = pass_diag.instances_after_optimization;
    uint64_t dirty_texels = 0;
    for (uint32_t di = 0; di < out->atlas_dirty_count; di++) {
        if (out->atlas_dirty_rects[di][2] > 0 && out->atlas_dirty_rects[di][3] > 0) {
            dirty_texels += (uint64_t)out->atlas_dirty_rects[di][2] * (uint64_t)out->atlas_dirty_rects[di][3];
        }
    }
    st->atlas_dirty_texels = dirty_texels;
    if (fp_ok && !retried && umber_text_run_epoch(g->text) == run_epoch) {
        capture_plan_cache_candidate(st, h0, h1, umber_text_atlas_generation(g->text), run_epoch, out->plan_generation,
                                     no_lenses, no_blur, split, max_w, max_h, background);
    }
    if (st->over != NULL && first_attempt) {
        st->over->waited_ns = overlay_before_frame(g, st->target, &st->over->polled_ns);
    }
    st->r->overlay_ns = st->over != NULL ? overlay_ns + st->over->polled_ns : 0;
    return true;
}

static bool replan_live_plan(void *data, umber_plan *out) {
    live_plan_state *st = data;
    if (st->replan_failed) {
        st->g->error[0] = '\0';
        st->replan_failed = false;
    }
    if (st->target->backend->ops->size != NULL) {
        st->target->backend->ops->size(st->target, &st->tw, &st->th);
    }
    if (!build_live_plan(st, false, out)) {
        st->replan_failed = true;
        return false;
    }
    return true;
}

static void finalize_viewport_record(const umber *g, umber_record *r, const umber_target *target,
                                     const live_plan_state *st, int drawn, bool folded) {
    bool want_area = !st->preparing && (r->recorded & UMBER_RECORD_VIEWPORT_AREA) != 0;
    if (!umber_frame_submitted(drawn) || target->submitted_width <= 0 || target->submitted_height <= 0) {
        r->flags &= ~(UMBER_RECORD_VIEWPORT_EXTENT | UMBER_RECORD_VIEWPORT_PIXELS);
        r->viewport_width = 0;
        r->viewport_height = 0;
        if (want_area) {
            memset(r->viewport_kind_pixels, 0, sizeof r->viewport_kind_pixels);
        }
        return;
    }
    int sw = target->submitted_width;
    int sh = target->submitted_height;
    r->viewport_width = sw;
    r->viewport_height = sh;
    r->flags |= UMBER_RECORD_VIEWPORT_EXTENT;
    if (!want_area) {
        r->flags &= ~UMBER_RECORD_VIEWPORT_PIXELS;
        return;
    }
    if (sw != st->tallied_vp_w || sh != st->tallied_vp_h) {
        uint64_t t0 = now_ns();
        memset(r->viewport_kind_pixels, 0, sizeof r->viewport_kind_pixels);
        uint32_t start = folded ? 1u : 0u;
        for (uint32_t idx = start; idx < st->own_instances; idx++) {
            uint64_t vp = instance_viewport_pixels(&g->instances[idx], sw, sh);
            uint8_t sk = g->inst_kinds[idx];
            r->viewport_kind_pixels[sk] = sat_add_u64(r->viewport_kind_pixels[sk], vp);
        }
        r->cpu_ns[UMBER_SPAN_BATCH] += now_ns() - t0;
    }
    r->flags |= UMBER_RECORD_VIEWPORT_PIXELS;
}

static int submit_frame_plan(umber *g, umber_target *target, const umber_frame *frame, umber_record *r,
                             frame_overlay *over, bool preparing, int tw, int th, umber_diagnostics *diag_out) {
    live_plan_state st = {
        .g = g,
        .target = target,
        .frame = frame,
        .r = r,
        .over = over,
        .preparing = preparing,
        .tw = tw,
        .th = th,
    };
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt > 0 && target->backend->ops->size != NULL) {
            target->backend->ops->size(target, &st.tw, &st.th);
        }
        umber_plan plan;
        if (!build_live_plan(&st, attempt == 0, &plan)) {
            return 0;
        }
        target->folded_clear = false;
        target->submitted_width = 0;
        target->submitted_height = 0;
        g->backend->last_slot_wait_ns = 0;
        int drawn = g->backend->ops->frame(g->backend, target, &plan, r);
        if (st.replan_failed) {
            const char *backend_err = g->backend->ops->error(g->backend);
            if (drawn == 0 && backend_err != NULL && backend_err[0] != '\0') {
                snprintf(g->error, sizeof g->error, "%s", backend_err);
            }
            return 0;
        }
        if (drawn != UMBER_FRAME_REPLAN) {
            if (umber_frame_submitted(drawn) && st.cache_candidate) {
                commit_plan_cache(g, &st);
            }
            bool folded = st.cf.defer && umber_frame_submitted(drawn) && target->folded_clear;
            if (folded) {
                omit_folded_fill(r, &st.cf);
                if (st.diag.instances_after_optimization > 0) {
                    st.diag.instances_after_optimization--;
                }
            }
            finalize_viewport_record(g, r, target, &st, drawn, folded);
            if (!target->background) {
                umber_text_take(g->text, r);
                if (!preparing) {
                    umber_text_take_measuring(g->text, r);
                }
                r->image_bytes = g->image_bytes;
                g->image_bytes = 0;
            }
            if (diag_out != NULL) {
                *diag_out = (umber_diagnostics){
                    .frame = r->frame,
                    .placement_ns = st.diag.placement_ns,
                    .lens_plan_ns = st.diag.lens_plan_ns,
                    .coalesce_ns = st.diag.coalesce_ns,
                    .occlusion_ns = st.diag.occlusion_ns,
                    .batch_ns = st.diag.batch_ns,
                    .material_compact_ns = st.diag.material_compact_ns,
                    .slot_wait_ns = g->backend->last_slot_wait_ns,
                    .atlas_dirty_texels = st.atlas_dirty_texels,
                    .instances_before_optimization = st.diag.instances_before_optimization,
                    .instances_after_optimization = st.diag.instances_after_optimization,
                };
            }
            if (drawn == 0) {
                snprintf(g->error, sizeof g->error, "%s", g->backend->ops->error(g->backend));
            }
            return drawn;
        }
    }
    snprintf(g->error, sizeof g->error, "backend capability changed again while drawing the frame");
    return 0;
}

static void poll_live_add(umber *g, int lane, uint64_t frame) {
    size_t cap = sizeof g->poll_live[lane] / sizeof *g->poll_live[lane];
    size_t oldest = 0;
    for (size_t i = 0; i < cap; i++) {
        if (!g->poll_live[lane][i].valid) {
            g->poll_live[lane][i].valid = true;
            g->poll_live[lane][i].frame = frame;
            return;
        }
        if (g->poll_live[lane][i].frame < g->poll_live[lane][oldest].frame) {
            oldest = i;
        }
    }
    g->poll_live[lane][oldest].valid = true;
    g->poll_live[lane][oldest].frame = frame;
}

static bool poll_live_contains(const umber *g, uint64_t frame) {
    size_t cap = sizeof g->poll_live[0] / sizeof *g->poll_live[0];
    for (int lane = 0; lane < 2; lane++) {
        for (size_t i = 0; i < cap; i++) {
            if (g->poll_live[lane][i].valid && g->poll_live[lane][i].frame == frame) {
                return true;
            }
        }
    }
    return false;
}

static void poll_live_remove(umber *g, uint64_t frame) {
    size_t cap = sizeof g->poll_live[0] / sizeof *g->poll_live[0];
    for (int lane = 0; lane < 2; lane++) {
        for (size_t i = 0; i < cap; i++) {
            if (g->poll_live[lane][i].valid && g->poll_live[lane][i].frame == frame) {
                g->poll_live[lane][i].valid = false;
            }
        }
    }
}

static int draw(umber *g, umber_target *target, const umber_frame *frame, umber_record *r, bool preparing) {
    if (g->backend != target->backend) {
        snprintf(g->error, sizeof g->error, "the core and target must share a backend");
        return 0;
    }
    bool background = target->background != 0;
    memset(r, 0, offsetof(umber_record, passes));
    r->frame = g->backend->next_frame++;
    r->core_id = g->id;
    r->recorded = r != &g->scratch[background] ? g->recording : 0;
    r->commands = frame->count;
    const char *text_failed = umber_text_error(g->text);
    if (text_failed != NULL) {
        snprintf(g->error, sizeof g->error, "%s", text_failed);
        return 0;
    }
    for (uint32_t i = 0; background && i < frame->count; i++) {
        if (frame->commands[i].kind == UMBER_TEXT) {
            snprintf(g->error, sizeof g->error, "a background target draws no text: command %u is one", i);
            return 0;
        }
    }
    if (!preparing && target->stale_check != NULL && target->stale_check(target->stale_ctx)) {
        r->flags |= UMBER_RECORD_SKIPPED | UMBER_RECORD_STALE;
        if (!background) {
            g->last = r;
            g->last_visible_frame = r->frame;
            g->last_visible_valid = true;
        }
        r->memory_allocated = g->backend->ops->memory(g->backend);
        return UMBER_FRAME_STALE;
    }
    int tw = 0, th = 0;
    if (target->backend->ops->size != NULL) {
        target->backend->ops->size(target, &tw, &th);
    }
    frame_overlay overlay_state = {0};
    frame_overlay *over = NULL;
    if (g->over.draw != NULL && !background && !preparing) {
        uint64_t p0 = now_ns();
        overlay_state.view = (umber_overlay_view){
            .frame = frame, .record = r, .finished = overlay_finished(g), .width = tw, .height = th, .target = target};
        over = &overlay_state;
        over->polled_ns = now_ns() - p0;
    }
    umber_diagnostics frame_diag = {0};
    int drawn = submit_frame_plan(g, target, frame, r, over, preparing, tw, th, &frame_diag);
    if (!drawn) {
        return 0;
    }
    if (drawn == UMBER_FRAME_SKIPPED || drawn == UMBER_FRAME_BUSY || drawn == UMBER_FRAME_STALE) {
        r->flags |= UMBER_RECORD_SKIPPED;
        if (drawn == UMBER_FRAME_BUSY) {
            r->flags |= UMBER_RECORD_BUSY;
        } else if (drawn == UMBER_FRAME_STALE) {
            r->flags |= UMBER_RECORD_STALE;
        }
    } else if (drawn == UMBER_FRAME_PRESENT_OUT_OF_DATE) {
        r->flags |= UMBER_RECORD_OUT_OF_DATE;
    }
    r->cpu_ns[UMBER_SPAN_WAIT] += overlay_state.waited_ns;
    if (!preparing) {
        int lane = background ? 1 : 0;
        frame_diag.slot_wait_ns += overlay_state.waited_ns;
        if (!background) {
            frame_diag.measure_ns = g->measure_ns;
            g->measure_ns = 0;
        }
        g->diag[lane] = frame_diag;
        g->diag_valid[lane] = true;
    }
    if (!preparing && umber_frame_submitted(drawn)) {
        int lane = background ? 1 : 0;
        overflow_set prev = g->overflow[lane];
        g->overflow[lane] = g->overflow_staging;
        g->overflow[lane].frame = r->frame;
        g->overflow[lane].valid = true;
        g->overflow_staging = prev;
        poll_live_add(g, lane, r->frame);
    }
    if (!background) {
        if (umber_frame_submitted(drawn)) {
            umber_text_uploaded(g->text);
        } else {
            g->image_bytes = r->image_bytes;
        }
        if (!preparing) {
            g->last = r;
            g->last_visible_frame = r->frame;
            g->last_visible_valid = true;
        }
    }
    r->memory_allocated = g->backend->ops->memory(g->backend);
    if (over != NULL && drawn == UMBER_FRAME_DRAWN) {
        overlay_keep(g, r);
    }
    return drawn;
}

int umber_draw(umber *g, umber_target *target, const umber_frame *frame, umber_record *record) {
    int drawn = draw(g, target, frame, record != NULL ? record : &g->scratch[target->background != 0], false);
    target->last_drawn = drawn == UMBER_FRAME_DRAWN;
    target->last_busy = drawn == UMBER_FRAME_BUSY;
    return drawn != 0;
}

int umber_prepare(umber *g, const umber_frame *frame) {
    g->plan_cache.valid = false;
    umber_record *scratch = calloc(1, sizeof *scratch);
    if (scratch == NULL) {
        snprintf(g->error, sizeof g->error, "preparing: no memory");
        return 0;
    }
    if (g->backend == NULL || g->backend->ops->prepare == NULL) {
        clear_fold cf = {0};
        int made = intake_whole(g, frame, scratch, NULL, NULL, true, false, 0, 0, true, false, &cf, NULL, NULL, NULL);
        umber_text_take(g->text, scratch);
        g->instance_count = 0;
        g->op_count = 0;
        free(scratch);
        return made;
    }
    float right = 1.0f;
    float bottom = 1.0f;
    for (uint32_t i = 0; i < frame->count; i++) {
        const umber_command *c = &frame->commands[i];
        if (c->x + c->w > right) {
            right = c->x + c->w;
        }
        if (c->y + c->h > bottom) {
            bottom = c->y + c->h;
        }
    }
    int most_w = PREPARED_MOST;
    int most_h = PREPARED_MOST;
    if (g->backend->max_render_width > 0 && g->backend->max_render_width < (uint32_t)most_w) {
        most_w = (int)g->backend->max_render_width;
    }
    if (g->backend->max_render_height > 0 && g->backend->max_render_height < (uint32_t)most_h) {
        most_h = (int)g->backend->max_render_height;
    }
    int w = right < (float)most_w ? (int)ceilf(right) : most_w;
    int h = bottom < (float)most_h ? (int)ceilf(bottom) : most_h;
    char why[256] = "";
    umber_target *t = g->backend->ops->offscreen(g->backend, w, h, 0, why, sizeof why);
    if (t == NULL) {
        snprintf(g->error, sizeof g->error, "preparing: %.240s", why);
        free(scratch);
        return 0;
    }
    int made = draw(g, t, frame, scratch, true) && umber_finish(g, scratch);
    free(scratch);
    g->backend->ops->close_target(t);
    umber_plan plan = {
        .ops = g->ops,
        .op_count = g->op_count,
        .main_op = g->main_op,
        .materials = g->materials,
        .material_count = g->material_count,
        .studio = g->studio,
        .has_materials = g->material_count > 0,
        .text_inv_gamma = 1.0f / g->text_optics.gamma,
        .text_contrast = g->text_optics.contrast,
    };
    premul_rgba(g->orig_clear_rgba, plan.scratch_clear);
    if (made && !g->backend->ops->prepare(g->backend, &plan)) {
        snprintf(g->error, sizeof g->error, "preparing: %s", g->backend->ops->error(g->backend));
        made = 0;
    }
    return made;
}

static void build_elem_hash(const umber_record *record, uint32_t elem_count, uint16_t hash[ELEM_HASH_CAP]) {
    memset(hash, 0, ELEM_HASH_CAP * sizeof *hash);
    for (uint32_t e = 0; e < elem_count; e++) {
        uint32_t idx = overflow_hash(record->elements[e].element) & (ELEM_HASH_CAP - 1u);
        while (hash[idx] != 0u) {
            idx = (idx + 1u) & (ELEM_HASH_CAP - 1u);
        }
        hash[idx] = (uint16_t)(e + 1u);
    }
}

static void credit_passes(umber *g, umber_record *record) {
    if (!(record->recorded & UMBER_RECORD_ELEMENTS)) {
        return;
    }
    uint32_t elem_count = record->element_count <= UMBER_MAX_ELEMENTS ? record->element_count : UMBER_MAX_ELEMENTS;
    for (uint32_t e = 0; e < elem_count; e++) {
        record->elements[e].gpu_ns = 0;
    }
    bool has_pass_elem = false;
    for (uint32_t p = 0; p < record->pass_count; p++) {
        if (record->passes[p].element != 0) {
            has_pass_elem = true;
            break;
        }
    }
    if (!has_pass_elem) {
        return;
    }
    overflow_set *ov = record->core_id == g->id ? overflow_for_frame(g, record->frame) : NULL;
    uint16_t local_hash[ELEM_HASH_CAP];
    bool local_used = false;
    bool reuse_core = g->elem_hash_frame_valid && record->core_id == g->id && record->frame == g->elem_hash_frame &&
                      elem_count == g->elem_hash_count;
    uint16_t *hash = g->elem_hash;
    bool *hash_used = &g->elem_hash_used;
    if (!reuse_core) {
        build_elem_hash(record, elem_count, local_hash);
        hash = local_hash;
        hash_used = &local_used;
    }
    for (uint32_t p = 0; p < record->pass_count; p++) {
        if (record->passes[p].element == 0) {
            continue;
        }
        umber_element_cost *c = cost_of_hashed(record, ov, hash, hash_used, record->passes[p].element);
        if (c != NULL) {
            c->gpu_ns += record->passes[p].gpu_ns;
        }
    }
    if (reuse_core) {
        g->elem_hash_count = record->element_count;
    }
}

static void overlay_finish_record(umber *g, const umber_record *record) {
    overlay *o = &g->over;
    for (uint32_t k = 0; o->draw != NULL && k < KEPT_RECORDS; k++) {
        if (o->state[k] != KEPT_WAITING || o->kept[k]->frame != record->frame) {
            continue;
        }
        memcpy(o->kept[k], record, sizeof *record);
        o->state[k] = KEPT_FINISHED;
    }
}

int umber_finish(umber *g, umber_record *record) {
    if (record == NULL) {
        record = g->last;
        if (record == NULL) {
            return 1;
        }
        if (!g->last_visible_valid || record->core_id != g->id || record->frame != g->last_visible_frame) {
            snprintf(g->error, sizeof g->error, "the last visible record buffer was overwritten");
            return 0;
        }
    } else if (record->core_id != g->id) {
        snprintf(g->error, sizeof g->error, "record does not belong to this umber core");
        return 0;
    }
    if (!g->backend->ops->finish(g->backend, record)) {
        snprintf(g->error, sizeof g->error, "%s", g->backend->ops->error(g->backend));
        return 0;
    }
    bool still_pending = false;
    if (g->backend->ops->finished != NULL) {
        umber_record probe = *record;
        still_pending = g->backend->ops->finished(g->backend, &probe) == 0;
    }
    if (!still_pending) {
        credit_passes(g, record);
        overlay_finish_record(g, record);
        poll_live_remove(g, record->frame);
    }
    return 1;
}

umber_poll_status umber_poll_record(umber *g, umber_record *record) {
    if (g == NULL || record == NULL) {
        return UMBER_POLL_ERROR;
    }
    if (g->backend == NULL || g->backend->ops == NULL) {
        snprintf(g->error, sizeof g->error, "polling a record requires an attached backend");
        return UMBER_POLL_ERROR;
    }
    if (record->core_id == 0 || record->core_id != g->id) {
        return UMBER_POLL_EXPIRED;
    }
    if ((record->flags & UMBER_RECORD_SKIPPED) != 0 || !poll_live_contains(g, record->frame)) {
        return UMBER_POLL_EXPIRED;
    }
    if (g->backend->ops->finished == NULL) {
        if (g->backend->ops->finish != NULL) {
            snprintf(g->error, sizeof g->error, "the attached backend does not support non-blocking record polling");
            return UMBER_POLL_ERROR;
        }
        credit_passes(g, record);
        overlay_finish_record(g, record);
        poll_live_remove(g, record->frame);
        return UMBER_POLL_COMPLETE;
    }
    int got = g->backend->ops->finished(g->backend, record);
    if (got == 0) {
        return UMBER_POLL_PENDING;
    }
    if (got > 0) {
        credit_passes(g, record);
        overlay_finish_record(g, record);
        poll_live_remove(g, record->frame);
        return UMBER_POLL_COMPLETE;
    }
    if (got == -1) {
        poll_live_remove(g, record->frame);
        return UMBER_POLL_EXPIRED;
    }
    const char *why = g->backend->ops->error != NULL ? g->backend->ops->error(g->backend) : NULL;
    snprintf(g->error, sizeof g->error, "%s", why != NULL && why[0] != '\0' ? why : "polling record failed");
    return UMBER_POLL_ERROR;
}

void umber_forget_record(umber *g, const umber_record *record) {
    if (g == NULL || record == NULL) {
        return;
    }
    if (g->last == record) {
        g->last = NULL;
    }
    if (record->core_id == g->id) {
        poll_live_remove(g, record->frame);
    }
}

int umber_overflow_elements(const umber *g, const umber_record *record, const uint32_t **ids, uint32_t *count) {
    if (ids != NULL) {
        *ids = NULL;
    }
    if (count != NULL) {
        *count = 0;
    }
    if (g == NULL) {
        return 0;
    }
    const overflow_set *s = NULL;
    if (record == NULL) {
        if (g->last_visible_valid && g->overflow[0].valid && g->overflow[0].frame == g->last_visible_frame) {
            s = &g->overflow[0];
        }
    } else if (record->core_id == g->id) {
        for (int lane = 0; lane < 2; lane++) {
            if (g->overflow[lane].valid && g->overflow[lane].frame == record->frame) {
                s = &g->overflow[lane];
                break;
            }
        }
    }
    if (s == NULL) {
        return 0;
    }
    if (ids != NULL) {
        *ids = s->count > 0 ? s->ids : NULL;
    }
    if (count != NULL) {
        *count = s->count;
    }
    return s->incomplete ? 0 : 1;
}

int umber_frame_diagnostics(const umber *g, const umber_record *record, umber_diagnostics *out) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
    if (g == NULL || out == NULL) {
        return 0;
    }
    if (record == NULL) {
        if (g->last_visible_valid && g->diag_valid[0] && g->diag[0].frame == g->last_visible_frame) {
            *out = g->diag[0];
            return 1;
        }
        return 0;
    }
    if (record->core_id != g->id) {
        return 0;
    }
    for (int lane = 0; lane < 2; lane++) {
        if (g->diag_valid[lane] && g->diag[lane].frame == record->frame) {
            *out = g->diag[lane];
            return 1;
        }
    }
    return 0;
}

static void overlay_free(overlay *o) {
    free(o->commands);
    free(o->clips);
    while (o->texts != NULL) {
        over_text *next = o->texts->next;
        free(o->texts);
        o->texts = next;
    }
    for (int k = 0; k < KEPT_RECORDS; k++) {
        free(o->kept[k]);
    }
    memset(o, 0, sizeof *o);
}

int umber_overlay(umber *g, umber_overlay_draw overlay_fn, void *data) {
    overlay *o = &g->over;
    if (overlay_fn == NULL) {
        overlay_free(o);
        return 1;
    }
    for (int k = 0; k < KEPT_RECORDS; k++) {
        if (o->kept[k] == NULL) {
            o->kept[k] = malloc(sizeof *o->kept[k]);
        }
        if (o->kept[k] == NULL) {
            overlay_free(o);
            snprintf(g->error, sizeof g->error, "the overlay's records: no memory");
            return 0;
        }
    }
    o->draw = overlay_fn;
    o->data = data;
    o->sink.g = g;
    return 1;
}

static void overlay_keep(umber *g, const umber_record *r) {
    overlay *o = &g->over;
    memcpy(o->kept[o->next], r, sizeof *r);
    o->state[o->next] = KEPT_WAITING;
    o->next = (o->next + 1) % KEPT_RECORDS;
}

static void overlay_poll(umber *g) {
    overlay *o = &g->over;
    for (int k = 0; k < KEPT_RECORDS && g->backend->ops->finished != NULL; k++) {
        if (o->state[k] != KEPT_WAITING) {
            continue;
        }
        int got = g->backend->ops->finished(g->backend, o->kept[k]);
        if (got > 0) {
            credit_passes(g, o->kept[k]);
        }
        o->state[k] = got > 0 ? KEPT_FINISHED : got < 0 ? KEPT_NONE : KEPT_WAITING;
    }
}

static const umber_record *overlay_finished(umber *g) {
    overlay_poll(g);
    const overlay *o = &g->over;
    const umber_record *newest = NULL;
    for (int k = 0; k < KEPT_RECORDS; k++) {
        if (o->state[k] == KEPT_FINISHED && (newest == NULL || o->kept[k]->frame > newest->frame)) {
            newest = o->kept[k];
        }
    }
    return newest;
}

/* Reads GPU times for kept frames before the next draw reuses the oldest ring slot. */
static uint64_t overlay_before_frame(umber *g, umber_target *target, uint64_t *polled) {
    uint64_t p0 = now_ns();
    overlay_poll(g);
    *polled += now_ns() - p0;
    overlay *o = &g->over;
    if (g->backend->ops->ready == NULL || g->backend->ops->ready(target)) {
        return 0;
    }
    int oldest = -1;
    for (int k = 0; k < KEPT_RECORDS; k++) {
        if (o->state[k] == KEPT_WAITING && (oldest < 0 || o->kept[k]->frame < o->kept[oldest]->frame)) {
            oldest = k;
        }
    }
    if (oldest < 0) {
        return 0;
    }
    uint64_t own = o->kept[oldest]->cpu_ns[UMBER_SPAN_WAIT];
    uint64_t t0 = now_ns();
    if (g->backend->ops->finish(g->backend, o->kept[oldest])) {
        o->kept[oldest]->cpu_ns[UMBER_SPAN_WAIT] = own;
        credit_passes(g, o->kept[oldest]);
        o->state[oldest] = KEPT_FINISHED;
    }
    return now_ns() - t0;
}

static intake_status overlay_made(umber *g, const umber_overlay_view *view) {
    overlay *o = &g->over;
    o->count = 0;
    o->clip_count = 0;
    o->starved = false;
    for (over_text *t = o->texts; t != NULL; t = t->next) {
        t->used = 0;
    }
    o->draw(o->data, view, &o->sink);
    return o->starved ? starved(g, "overlay's commands") : INTAKE_DONE;
}

umber_command *umber_overlay_command(umber_overlay_sink *sink) {
    overlay *o = &sink->g->over;
    if (o->count == o->capacity) {
        uint32_t needed = 0;
        uint32_t capacity = 0;
        size_t bytes = 0;
        if (!umber_base_add_u32(o->count, 1u, &needed) ||
            !umber_base_grow_cap_u32(o->capacity, needed, 256u, UINT32_MAX, &capacity) ||
            !umber_base_mul_size((size_t)capacity, sizeof *o->commands, &bytes)) {
            o->starved = true;
            return NULL;
        }
        umber_command *grown = realloc(o->commands, bytes);
        if (grown == NULL) {
            o->starved = true;
            return NULL;
        }
        o->commands = grown;
        o->capacity = capacity;
    }
    umber_command *c = &o->commands[o->count++];
    memset(c, 0, sizeof *c);
    return c;
}

uint16_t umber_overlay_clip(umber_overlay_sink *sink, int32_t x, int32_t y, int32_t w, int32_t h) {
    overlay *o = &sink->g->over;
    if (o->clip_count == UINT16_MAX) {
        o->starved = true;
        return 0;
    }
    if (o->clip_count == o->clip_capacity) {
        uint32_t capacity = 0;
        size_t bytes = 0;
        if (!umber_base_grow_cap_u32(o->clip_capacity, o->clip_count + 1u, 64u, UINT16_MAX, &capacity) ||
            !umber_base_mul_size((size_t)capacity, 4u * sizeof *o->clips, &bytes)) {
            o->starved = true;
            return 0;
        }
        int32_t *grown = realloc(o->clips, bytes);
        if (grown == NULL) {
            o->starved = true;
            return 0;
        }
        o->clips = grown;
        o->clip_capacity = capacity;
    }
    int32_t *c = &o->clips[4 * o->clip_count++];
    c[0] = x;
    c[1] = y;
    c[2] = w;
    c[3] = h;
    return (uint16_t)o->clip_count;
}

const char *umber_overlay_text(umber_overlay_sink *sink, const char *text, uint32_t length) {
    overlay *o = &sink->g->over;
    over_text *t = o->texts;
    while (t != NULL && t->capacity - t->used < length) {
        t = t->next;
    }
    if (t == NULL) {
        size_t capacity = length > OVER_TEXT_BLOCK ? length : OVER_TEXT_BLOCK;
        size_t total = 0;
        if (!umber_base_add_size(sizeof *t, capacity, &total)) {
            o->starved = true;
            return NULL;
        }
        t = malloc(total);
        if (t == NULL) {
            o->starved = true;
            return NULL;
        }
        t->used = 0;
        t->capacity = capacity;
        t->next = o->texts;
        o->texts = t;
    }
    char *at = t->bytes + t->used;
    memcpy(at, text, length);
    t->used += length;
    return at;
}

#if defined(__GNUC__) || defined(__clang__)
static size_t json_appendf(char *out, size_t capacity, size_t n, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
#endif

static size_t json_appendf(char *out, size_t capacity, size_t n, const char *fmt, ...) {
    char *dst = n < capacity ? out + n : NULL;
    size_t left = n < capacity ? capacity - n : 0;
    va_list args;
    va_start(args, fmt);
    int wrote = vsnprintf(dst, left, fmt, args);
    va_end(args);
    return wrote > 0 ? n + (size_t)wrote : n;
}

static size_t json_write_rows(const umber_record *r, char *out, size_t capacity, size_t n) {
    for (uint32_t e = 0; e < r->element_count; e++) {
        const umber_element_cost *c = &r->elements[e];
        n = json_appendf(out, capacity, n, "%s[%u,%u,%u,%u,%llu,%llu,%llu,%g,%g,%g,%g]", e ? "," : "", c->element,
                         c->commands, c->instances, c->glyphs, (unsigned long long)c->pixels,
                         (unsigned long long)c->gpu_ns, (unsigned long long)c->cpu_ns, c->box[0], c->box[1], c->box[2],
                         c->box[3]);
    }
    n = json_appendf(out, capacity, n, "],\"lens_rows\":[");
    for (uint32_t l = 0; l < r->lens_row_count; l++) {
        const umber_lens_row *w = &r->lens_rows[l];
        const char *name =
            w->outcome < sizeof LENS_OUTCOMES / sizeof *LENS_OUTCOMES ? LENS_OUTCOMES[w->outcome] : "unknown";
        n = json_appendf(out, capacity, n, "%s[%u,%u,\"%s\",%g,%g,%g,%g,%d,%d,%d,%d]", l ? "," : "", w->element,
                         w->command, name, w->box[0], w->box[1], w->box[2], w->box[3], w->region[0], w->region[1],
                         w->region[2], w->region[3]);
    }
    n = json_appendf(out, capacity, n, "],\"lens_backdrops\":[");
    for (uint32_t l = 0; l < r->lens_row_count; l++) {
        n = json_appendf(out, capacity, n, "%s%u", l ? "," : "", r->lens_rows[l].backdrop);
    }
    return json_appendf(out, capacity, n, "],\"overlay\":{\"commands\":%u,\"instances\":%u,\"cpu_ns\":%llu}}",
                        r->overlay_commands, r->overlay_instances, (unsigned long long)r->overlay_ns);
}

static size_t json_write_kinds(const umber_record *r, char *out, size_t capacity, size_t n) {
    bool vp_px = (r->flags & UMBER_RECORD_VIEWPORT_PIXELS) != 0;
    bool vp_ext = (r->flags & UMBER_RECORD_VIEWPORT_EXTENT) != 0 || vp_px;
    n = json_appendf(out, capacity, n, ",\"kinds\":{");
    for (int k = 0; k < UMBER_STAT_KINDS; k++) {
        if (vp_px) {
            n = json_appendf(out, capacity, n, "%s\"%s\":{\"instances\":%u,\"pixels\":%llu,\"viewport_pixels\":%llu}",
                             k ? "," : "", KIND_NAMES[k], r->kind_instances[k], (unsigned long long)r->kind_pixels[k],
                             (unsigned long long)r->viewport_kind_pixels[k]);
        } else {
            n = json_appendf(out, capacity, n, "%s\"%s\":{\"instances\":%u,\"pixels\":%llu}", k ? "," : "",
                             KIND_NAMES[k], r->kind_instances[k], (unsigned long long)r->kind_pixels[k]);
        }
    }
    if (vp_ext) {
        return json_appendf(out, capacity, n, "},\"viewport\":{\"available\":true,\"width\":%d,\"height\":%d}",
                            r->viewport_width, r->viewport_height);
    }
    return json_appendf(out, capacity, n, "},\"viewport\":{\"available\":false}");
}

size_t umber_record_json(const umber_record *r, char *out, size_t capacity) {
    size_t n = json_appendf(out, capacity, 0, "{\"frame\":%llu,\"recorded\":%u,\"cpu_ns\":{",
                            (unsigned long long)r->frame, r->recorded);
    for (int s = 0; s < UMBER_SPANS; s++) {
        n = json_appendf(out, capacity, n, "%s\"%s\":%llu", s ? "," : "", SPAN_NAMES[s],
                         (unsigned long long)r->cpu_ns[s]);
    }
    n = json_appendf(out, capacity, n, "},\"gpu_ns\":%llu,\"passes\":[", (unsigned long long)r->gpu_ns);
    for (uint32_t p = 0; p < r->pass_count; p++) {
        n = json_appendf(out, capacity, n, "%s{\"name\":\"%s\",\"element\":%u,\"gpu_ns\":%llu}", p ? "," : "",
                         r->passes[p].name, r->passes[p].element, (unsigned long long)r->passes[p].gpu_ns);
    }
    n = json_appendf(
        out, capacity, n,
        "],\"counts\":{\"commands\":%u,\"instances\":%u,\"draws\":%u,\"pipeline_binds\":%u,\"descriptor_binds\":%u,"
        "\"pass_breaks\":%u,\"backdrop_passes\":%u,\"backdrop_instances\":%u,\"lenses\":%u,\"lens_fallbacks\":%u,"
        "\"bytes_uploaded\":%llu,\"instance_bytes\":%llu,"
        "\"glyph_bytes\":%llu,\"image_bytes\":%llu,\"material_bytes\":%llu,\"atlas_hits\":%u,\"atlas_misses\":%u,"
        "\"atlas_evictions\":%u,\"runs_shaped\":%u,\"run_hits\":%u,\"glyphs_shaped\":%u,\"glyphs_drawn\":%u,"
        "\"texts_past_box\":%u,\"texts_measured\":%u,\"measure_runs_shaped\":%u,\"measure_run_hits\":%u,"
        "\"memory_allocated\":%llu}",
        r->commands, r->instances, r->draws, r->pipeline_binds, r->descriptor_binds, r->pass_breaks, r->backdrop_passes,
        r->backdrop_instances, r->lenses, r->lens_fallbacks, (unsigned long long)r->bytes_uploaded,
        (unsigned long long)r->instance_bytes, (unsigned long long)r->glyph_bytes, (unsigned long long)r->image_bytes,
        (unsigned long long)r->material_bytes, r->atlas_hits, r->atlas_misses, r->atlas_evictions, r->runs_shaped,
        r->run_hits, r->glyphs_shaped, r->glyphs_drawn, r->texts_past_box, r->texts_measured, r->measure_runs_shaped,
        r->measure_run_hits, (unsigned long long)r->memory_allocated);
    n = json_write_kinds(r, out, capacity, n);
    n = json_appendf(out, capacity, n,
                     ",\"recovered\":{\"devices\":%u,\"memory\":%u,\"surfaces\":%u,\"cpu\":%u},\"elements\":[",
                     r->recovered_devices, r->recovered_memory, r->recovered_surfaces, r->recovered_cpu);
    return json_write_rows(r, out, capacity, n);
}
