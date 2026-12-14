/* WebGPU backend planning side (wasm32); GPU work is provided by web/umber-webgpu.mjs. */
#include "backend.h"
#include "umber_base.h"
#include "umber_webgpu.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IMPORT(name) __attribute__((import_module("umber_webgpu"), import_name(#name)))

enum {
    PAGE = 16,
    UNIFORM_STRIDE = 256,
    FRAME_UNIFORM_BYTES = 224,
    LENS_BASE = UMBER_IMAGES + 1,
    RIM_BASE = LENS_BASE + UMBER_MAX_LENSES,
    TAKE_PASSES = 3,
    TIMED_PASSES = 4 * UMBER_MAX_LENSES + 1,
};

static const uint32_t NO_SLOT = 0xffffffffu;
static const uint32_t TAKE_STEP = 0x80000000u;
static const uint32_t COMPOSE_STEP = 0x40000000u;
static const uint32_t TAKE_COPY_ONLY = 1u;
static const uint32_t TAKE_SEPARABLE = 2u;
static const uint32_t TAKE_HAS_RIM = 4u;
static const uint32_t TAKE_RIM_SEPARABLE = 8u;
static const uint32_t TAKE_SCRATCH = 16u;

typedef struct uniform {
    float viewport[2];
    uint32_t first;
    uint32_t lens_base;
    float text_inv_gamma;
    float text_contrast;
    uint32_t pad0[2];
    uint32_t pages[PAGE];
    float page_extents[PAGE * 2];
    uint8_t pad[UNIFORM_STRIDE - FRAME_UNIFORM_BYTES];
} uniform;

typedef struct lens_pass {
    float uv[4];
    float texel[2];
    float factor;
    float radius;
} lens_pass;

typedef struct draw {
    uint32_t first;
    uint32_t count;
    uint32_t pipe;
    uint32_t pages[PAGE];
} draw;

typedef struct take {
    uint32_t lens;
    uint32_t width;
    uint32_t height;
    uint32_t uniform;
    uint32_t element;
    uint32_t flags;
    uint32_t rim_width;
    uint32_t rim_height;
} take;

typedef struct frame_args {
    uint32_t target;
    uint32_t width;
    uint32_t height;
    const umber_instance *instances;
    uint32_t instance_count;
    const draw *draws;
    const uniform *uniforms;
    uint32_t draw_count;
    float clear[4];
    const uint8_t *atlas;
    int32_t dirty[4];
    uint32_t capture;
    double frame;
    double spans_ms[3]; /* output: upload, record, submit in milliseconds */
    const uint32_t *steps;
    uint32_t step_count;
    const take *takes;
    uint32_t take_count;
    uint32_t record_passes;
    const umber_gpu_material *materials;
    uint32_t material_count;
    const umber_gpu_studio *studio;
    uint32_t has_materials;
    const int32_t *dirty_rects;
    uint32_t dirty_count;
    uint32_t compose_steps;
    const int32_t *compose_areas;
    float scratch_clear[4];
} frame_args;

/* Verified mechanically against web/umber-webgpu.mjs LAYOUT by scripts/check-style.py. */
_Static_assert(sizeof(uniform) == UNIFORM_STRIDE, "uniform stride");
_Static_assert(offsetof(uniform, page_extents) == 96, "uniform.page_extents");
_Static_assert(sizeof(draw) == 76, "draw size");
_Static_assert(sizeof(take) == 32, "take size");
_Static_assert(sizeof(lens_pass) == 32, "lens_pass size");
_Static_assert(UMBER_PIPE_MATERIAL_OPAQUE == 6, "material opaque pipe index");
_Static_assert(UMBER_PIPE_MATERIAL_GLASS == 7, "material glass pipe index");
_Static_assert(UMBER_PIPE_MATERIAL_GLOW == 8, "material glow pipe index");
_Static_assert(offsetof(draw, first) == 0, "draw.first");
_Static_assert(offsetof(draw, count) == 4, "draw.count");
_Static_assert(offsetof(draw, pipe) == 8, "draw.pipe");
_Static_assert(offsetof(draw, pages) == 12, "draw.pages");
_Static_assert(offsetof(take, lens) == 0, "take.lens");
_Static_assert(offsetof(take, width) == 4, "take.width");
_Static_assert(offsetof(take, height) == 8, "take.height");
_Static_assert(offsetof(take, uniform) == 12, "take.uniform");
_Static_assert(offsetof(take, element) == 16, "take.element");
_Static_assert(offsetof(take, flags) == 20, "take.flags");
_Static_assert(offsetof(take, rim_width) == 24, "take.rim_width");
_Static_assert(offsetof(take, rim_height) == 28, "take.rim_height");
_Static_assert(offsetof(frame_args, target) == 0, "frame_args.target");
_Static_assert(offsetof(frame_args, width) == 4, "frame_args.width");
_Static_assert(offsetof(frame_args, height) == 8, "frame_args.height");
_Static_assert(offsetof(frame_args, instances) == 12, "frame_args.instances");
_Static_assert(offsetof(frame_args, instance_count) == 16, "frame_args.instance_count");
_Static_assert(offsetof(frame_args, draws) == 20, "frame_args.draws");
_Static_assert(offsetof(frame_args, uniforms) == 24, "frame_args.uniforms");
_Static_assert(offsetof(frame_args, draw_count) == 28, "frame_args.draw_count");
_Static_assert(offsetof(frame_args, clear) == 32, "frame_args.clear");
_Static_assert(offsetof(frame_args, atlas) == 48, "frame_args.atlas");
_Static_assert(offsetof(frame_args, dirty) == 52, "frame_args.dirty");
_Static_assert(offsetof(frame_args, capture) == 68, "frame_args.capture");
_Static_assert(offsetof(frame_args, frame) == 72, "frame_args.frame");
_Static_assert(offsetof(frame_args, spans_ms) == 80, "frame_args.spans_ms");
_Static_assert(offsetof(frame_args, steps) == 104, "frame_args.steps");
_Static_assert(offsetof(frame_args, step_count) == 108, "frame_args.step_count");
_Static_assert(offsetof(frame_args, takes) == 112, "frame_args.takes");
_Static_assert(offsetof(frame_args, take_count) == 116, "frame_args.take_count");
_Static_assert(offsetof(frame_args, record_passes) == 120, "frame_args.record_passes");
_Static_assert(offsetof(frame_args, materials) == 124, "frame_args.materials");
_Static_assert(offsetof(frame_args, material_count) == 128, "frame_args.material_count");
_Static_assert(offsetof(frame_args, studio) == 132, "frame_args.studio");
_Static_assert(offsetof(frame_args, has_materials) == 136, "frame_args.has_materials");
_Static_assert(offsetof(frame_args, dirty_rects) == 140, "frame_args.dirty_rects");
_Static_assert(offsetof(frame_args, dirty_count) == 144, "frame_args.dirty_count");
_Static_assert(offsetof(frame_args, compose_steps) == 148, "frame_args.compose_steps");
_Static_assert(offsetof(frame_args, compose_areas) == 152, "frame_args.compose_areas");
_Static_assert(offsetof(frame_args, scratch_clear) == 156, "frame_args.scratch_clear");
_Static_assert(sizeof(void *) == 4, "wasm32 pointer size");

IMPORT(open) int wg_open(char *why, size_t why_size, char *described, size_t described_size);
IMPORT(lenses) int wg_lenses(char *why, size_t why_size);
IMPORT(max_side) uint32_t wg_max_side(void);
IMPORT(cache_id) void wg_cache_id(char *out, size_t size);
IMPORT(texture) int wg_texture(uint32_t slot, int w, int h, const uint8_t *rgba);
IMPORT(texture_subrect) int wg_texture_subrect(uint32_t slot, int x, int y, int w, int h, const uint8_t *rgba);
IMPORT(drop) void wg_drop(uint32_t slot);
IMPORT(target) int wg_target(uint32_t id, int w, int h);
IMPORT(close_target) void wg_close_target(uint32_t id);
IMPORT(present) int wg_present(uint32_t id, uint32_t canvas);
IMPORT(frame) int wg_frame(frame_args *args);
IMPORT(done) int wg_done(uint32_t id);
IMPORT(read) int wg_read(uint32_t id, uint8_t *rgba, size_t capacity);
IMPORT(times) int wg_times(double frame, double *passes, int capacity);
IMPORT(frame_status) int wg_frame_status(double frame);
IMPORT(failure) int wg_failure(char *why, size_t why_size);
IMPORT(destroy) void wg_destroy(void);
IMPORT(lost) int wg_lost(void);
IMPORT(memory) double wg_memory(void);
IMPORT(error) void wg_error(char *out, size_t size);

typedef struct wg {
    umber_backend base;
    char described[256];
    char cache_id[UMBER_BACKEND_CACHE_ID_SIZE];
    char declined[384];
    char error[512];
    uint32_t next_target;
    uint64_t image_bytes;
    draw *draws;
    uniform *uniforms;
    uint32_t draw_capacity;
    uint32_t uniform_capacity;
    uint32_t *steps;
    uint32_t step_capacity;
    take takes[UMBER_MAX_LENSES];
    int32_t compose_areas[UMBER_MAX_LENSES * 4];
} wg;

typedef struct target {
    umber_target base;
    wg *w;
    uint32_t id;
    int width;
    int height;
    bool capture;
    bool captured;
    int captured_w;
    int captured_h;
} target;

static const umber_backend_ops OPS;

static int failed(wg *w, const char *what) {
    char why[384];
    wg_error(why, sizeof why);
    snprintf(w->error, sizeof w->error, "%s: %s", what, why);
    return 0;
}

umber_backend *umber_webgpu_open(char *why, size_t why_size) {
    wg *w = calloc(1, sizeof *w);
    if (w == NULL) {
        snprintf(why, why_size, "no memory for the WebGPU backend");
        return NULL;
    }
    if (!wg_open(why, why_size, w->described, sizeof w->described)) {
        free(w);
        return NULL;
    }
    w->base.ops = &OPS;
    w->base.split_pipelines = true;
    uint32_t max_side = wg_max_side();
    w->base.max_render_width = max_side;
    w->base.max_render_height = max_side;
    int lens_side = wg_lenses(w->declined, sizeof w->declined);
    w->base.no_lenses = lens_side == 0;
    w->base.no_blur = lens_side <= 0;
    if (lens_side > 0) {
        w->declined[0] = '\0';
    } else if (lens_side < 0) {
        if (w->declined[0] == '\0') {
            snprintf(w->declined, sizeof w->declined, "the lens blur pass was not made");
        }
    } else if (w->declined[0] == '\0') {
        snprintf(w->declined, sizeof w->declined, "the lens passes were not made");
    }
    wg_cache_id(w->cache_id, sizeof w->cache_id);
    return &w->base;
}

const char *umber_webgpu_describe(umber_backend *b) {
    return ((wg *)b)->described;
}

const char *umber_webgpu_declined(umber_backend *b) {
    wg *w = (wg *)b;
    return w->declined[0] != '\0' ? w->declined : NULL;
}

const char *umber_webgpu_error(umber_backend *b) {
    return ((wg *)b)->error;
}

static int op_image(umber_backend *b, uint32_t slot, int width, int height, const uint8_t *rgba) {
    wg *w = (wg *)b;
    if (!wg_texture(slot, width, height, rgba)) {
        return failed(w, "the image's texture");
    }
    w->image_bytes += (uint64_t)width * (uint64_t)height * 4;
    return 1;
}

static int op_image_ex(umber_backend *b, uint32_t slot, int width, int height, const uint8_t *rgba, uint32_t flags) {
    (void)flags;
    return op_image(b, slot, width, height, rgba);
}

static int op_image_take(umber_backend *b, uint32_t slot, int width, int height, uint8_t *rgba,
                         void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx, uint32_t flags) {
    int ok = op_image_ex(b, slot, width, height, rgba, flags);
    if (rgba != NULL) {
        if (free_fn != NULL) {
            free_fn(free_ctx, rgba);
        } else {
            free(rgba);
        }
    }
    return ok;
}

static int op_image_subrect(umber_backend *b, uint32_t slot, int x, int y, int width, int height, const uint8_t *rgba,
                            uint32_t flags) {
    (void)flags;
    wg *w = (wg *)b;
    if (!wg_texture_subrect(slot, x, y, width, height, rgba)) {
        return failed(w, "the image's subrect");
    }
    w->image_bytes += (uint64_t)width * (uint64_t)height * 4;
    return 1;
}

static int op_image_lost(const umber_backend *b, uint32_t slot) {
    (void)b;
    (void)slot;
    return 0;
}

static void op_drop_image(umber_backend *b, uint32_t slot) {
    (void)b;
    wg_drop(slot);
}

static umber_target *make_target(umber_backend *b, int width, int height, int background, uint32_t canvas, char *why,
                                 size_t why_size) {
    wg *w = (wg *)b;
    target *t = calloc(1, sizeof *t);
    if (t == NULL) {
        snprintf(why, why_size, "no memory for the target");
        return NULL;
    }
    t->base.backend = b;
    t->base.background = background;
    t->w = w;
    t->id = ++w->next_target;
    if (!wg_target(t->id, width, height) || (canvas != 0 && !wg_present(t->id, canvas))) {
        failed(w, canvas != 0 ? "the canvas's target" : "the target");
        snprintf(why, why_size, "%s", w->error);
        wg_close_target(t->id);
        free(t);
        return NULL;
    }
    t->width = width;
    t->height = height;
    return &t->base;
}

static umber_target *op_offscreen(umber_backend *b, int width, int height, int background, char *why, size_t why_size) {
    return make_target(b, width, height, background, 0, why, why_size);
}

umber_target *umber_webgpu_canvas_target(umber_backend *b, uint32_t canvas, int w, int h, char *why, size_t why_size) {
    if (b == NULL || b->ops != &OPS) {
        snprintf(why, why_size, "a canvas target is made on umber's WebGPU backend alone");
        return NULL;
    }
    if (w < 1 || h < 1 || canvas == 0) {
        snprintf(why, why_size, canvas == 0 ? "no canvas was given" : "a target of %dx%d pixels", w, h);
        return NULL;
    }
    return make_target(b, w, h, 0, canvas, why, why_size);
}

static int op_resize(umber_target *base, int width, int height) {
    target *t = (target *)base;
    if (width == t->width && height == t->height) {
        return 1;
    }
    if (!wg_target(t->id, width, height)) {
        return failed(t->w, "resizing the target");
    }
    t->width = width;
    t->height = height;
    return 1;
}

static void op_size(const umber_target *base, int *width, int *height) {
    const target *t = (const target *)base;
    *width = t->width;
    *height = t->height;
}

static void op_capture(umber_target *base) {
    ((target *)base)->capture = true;
}

static int op_captured(const umber_target *base, int *width, int *height) {
    const target *t = (const target *)base;
    *width = t->captured ? t->captured_w : 0;
    *height = t->captured ? t->captured_h : 0;
    return t->captured;
}

static int op_done(umber_target *base) {
    target *t = (target *)base;
    return t->captured && wg_done(t->id);
}

static int op_read(umber_target *base, uint8_t *rgba, size_t capacity) {
    target *t = (target *)base;
    if (!t->captured) {
        snprintf(t->w->error, sizeof t->w->error, "no frame drawn into the target was captured");
        return 0;
    }
    size_t pixels = 0;
    size_t bytes = 0;
    if (t->captured_w < 1 || t->captured_h < 1 ||
        !umber_base_mul_size((size_t)t->captured_w, (size_t)t->captured_h, &pixels) ||
        !umber_base_mul_size(pixels, 4u, &bytes)) {
        snprintf(t->w->error, sizeof t->w->error, "the captured frame, %dx%d, exceeds addressable memory",
                 t->captured_w, t->captured_h);
        return 0;
    }
    if (capacity < bytes) {
        snprintf(t->w->error, sizeof t->w->error, "the captured frame, %dx%d, takes %zu bytes; %zu were given",
                 t->captured_w, t->captured_h, bytes, capacity);
        return 0;
    }
    if (!wg_read(t->id, rgba, capacity)) {
        return failed(t->w, "reading the captured frame");
    }
    return 1;
}

static void op_close_target(umber_target *base) {
    target *t = (target *)base;
    wg_close_target(t->id);
    free(t);
}

static bool fit(void **items, uint32_t *capacity, uint32_t count, size_t size) {
    if (count <= *capacity) {
        return true;
    }
    uint32_t grown = 0;
    size_t bytes = 0;
    if (!umber_base_grow_cap_u32(*capacity, count, 64u, UINT32_MAX, &grown) ||
        !umber_base_mul_size((size_t)grown, size, &bytes)) {
        return false;
    }
    void *more = realloc(*items, bytes);
    if (more == NULL) {
        return false;
    }
    *items = more;
    *capacity = grown;
    return true;
}

static uint32_t texture_of(const umber_instance *i) {
    if (i->meta[0] == UMBER_I_LENS || (i->meta[0] == UMBER_I_MATERIAL && (i->meta[3] & UMBER_INST_GLASS) != 0)) {
        return LENS_BASE + i->meta[1];
    }
    return i->meta[0] == UMBER_I_IMAGE || i->meta[0] == UMBER_I_GLYPH ? i->meta[1] : NO_SLOT;
}

static uint32_t rim_texture_of(const umber_instance *i) {
    if (i->meta[0] == UMBER_I_MATERIAL &&
        (i->meta[3] & (UMBER_INST_GLASS | UMBER_INST_RIM_SOFT)) == (UMBER_INST_GLASS | UMBER_INST_RIM_SOFT)) {
        return RIM_BASE + i->meta[1];
    }
    return NO_SLOT;
}

static bool page_has_slot(const uint32_t pages[PAGE], int held, uint32_t slot) {
    for (int k = 0; k < held; k++) {
        if (pages[k] == slot) {
            return true;
        }
    }
    return false;
}

static bool add_instance_slots(const umber_instance *inst, uint32_t pages[PAGE], int *held) {
    uint32_t s0 = texture_of(inst);
    uint32_t s1 = rim_texture_of(inst);
    bool add0 = s0 != NO_SLOT && !page_has_slot(pages, *held, s0);
    bool add1 = s1 != NO_SLOT && s1 != s0 && !page_has_slot(pages, *held, s1);
    int need = (add0 ? 1 : 0) + (add1 ? 1 : 0);
    if (*held + need > PAGE) {
        return false;
    }
    if (add0) {
        pages[(*held)++] = s0;
    }
    if (add1) {
        pages[(*held)++] = s1;
    }
    return true;
}

static bool needs_page(umber_pipeline pipe) {
    return pipe == UMBER_PIPE_TEXTURED || pipe == UMBER_PIPE_LENS || pipe == UMBER_PIPE_MATERIAL_GLASS;
}

static bool factor_uses_separable(bool aliased, bool linear_light, int factor) {
    return !aliased && factor > 1 && (linear_light || factor >= 8);
}

static bool take_uses_separable(const umber_take *t) {
    return factor_uses_separable(t->aliased, t->linear_light, t->factor);
}

static bool rim_uses_separable(const umber_take *t) {
    return t->has_rim && factor_uses_separable(t->aliased, t->linear_light, t->rim_factor);
}

static int paged(wg *w, const umber_plan *plan, uint32_t *count, uint32_t *steps, uint32_t *takes,
                 uint32_t *compose_steps_out) {
    uint32_t n = 0;
    uint32_t s = 0;
    uint32_t t = 0;
    uint32_t c = 0;
    uint32_t compose_steps = 0;
    for (uint32_t op_i = 0; op_i < plan->op_count; op_i++) {
        if (op_i == plan->main_op) {
            compose_steps = s;
        }
        const umber_op *o = &plan->ops[op_i];
        if (o->kind == UMBER_OP_COMPOSE) {
            uint32_t next_s = 0;
            if (c == UMBER_MAX_LENSES || !umber_base_add_u32(s, 1u, &next_s) ||
                !fit((void **)&w->steps, &w->step_capacity, next_s, sizeof *w->steps)) {
                snprintf(w->error, sizeof w->error, "the frame's compose steps: no memory");
                return 0;
            }
            memcpy(&w->compose_areas[4 * c], o->area, 4 * sizeof(int32_t));
            w->steps[s++] = COMPOSE_STEP | c;
            c++;
            continue;
        }
        if (o->kind == UMBER_OP_TAKE) {
            if (w->base.no_lenses || (w->base.no_blur && (!o->take.copy_only || o->take.has_rim)) ||
                t == UMBER_MAX_LENSES) {
                snprintf(w->error, sizeof w->error, "the plan takes a lens's backdrop, which this backend does not");
                return 0;
            }
            uint32_t next_s = 0;
            if (!umber_base_add_u32(s, 1u, &next_s) ||
                !fit((void **)&w->steps, &w->step_capacity, next_s, sizeof *w->steps)) {
                snprintf(w->error, sizeof w->error, "the frame's steps: no memory");
                return 0;
            }
            w->steps[s++] = TAKE_STEP | t;
            w->takes[t].lens = o->take.lens;
            w->takes[t].flags =
                (o->take.copy_only ? TAKE_COPY_ONLY : 0u) | (take_uses_separable(&o->take) ? TAKE_SEPARABLE : 0u) |
                (o->take.has_rim ? TAKE_HAS_RIM : 0u) | (rim_uses_separable(&o->take) ? TAKE_RIM_SEPARABLE : 0u) |
                (o->take.scratch ? TAKE_SCRATCH : 0u);
            t++;
            continue;
        }
        uint32_t start = o->first;
        uint32_t end = o->first + o->count;
        while (start < end) {
            uint32_t next_n = 0;
            uint32_t next_s = 0;
            if (!umber_base_add_u32(n, 1u, &next_n) || !umber_base_add_u32(s, 1u, &next_s) ||
                !fit((void **)&w->draws, &w->draw_capacity, next_n, sizeof *w->draws) ||
                !fit((void **)&w->steps, &w->step_capacity, next_s, sizeof *w->steps)) {
                snprintf(w->error, sizeof w->error, "the frame's draws: no memory");
                return 0;
            }
            w->steps[s++] = n;
            draw *d = &w->draws[n++];
            d->first = start;
            d->pipe = (uint32_t)(o->pipe == UMBER_PIPE_LIT_BORDER ? UMBER_PIPE_FLAT : o->pipe);
            for (int k = 0; k < PAGE; k++) {
                d->pages[k] = NO_SLOT;
            }
            if (!needs_page(o->pipe)) {
                d->count = end - start;
                start = end;
                continue;
            }
            int held = 0;
            uint32_t i = start;
            for (; i < end; i++) {
                if (!add_instance_slots(&plan->instances[i], d->pages, &held)) {
                    break;
                }
            }
            for (int k = 1; o->pipe == UMBER_PIPE_TEXTURED && k < held; k++) {
                if (d->pages[k] == UMBER_ATLAS) {
                    d->pages[k] = d->pages[0];
                    d->pages[0] = UMBER_ATLAS;
                    break;
                }
            }
            d->count = i - start;
            start = i;
        }
    }
    if (plan->main_op >= plan->op_count) {
        compose_steps = s;
    }
    *count = n;
    *steps = s;
    *takes = t;
    *compose_steps_out = compose_steps;
    return 1;
}

static void region_down_mid_span(const int32_t region[4], int factor, int target_h, int *py_lo_out, int *mid_h_out) {
    int64_t half_f = (int64_t)factor / 2;
    int64_t raw_lo = (int64_t)region[1] - half_f;
    int64_t raw_hi = (int64_t)region[1] + (int64_t)region[3] + half_f - 1;
    int64_t max_y = target_h > 0 ? (int64_t)target_h - 1 : 0;
    int64_t py_lo = raw_lo < 0 ? 0 : (raw_lo > max_y ? max_y : raw_lo);
    int64_t py_hi = raw_hi < 0 ? 0 : (raw_hi > max_y ? max_y : raw_hi);
    if (py_hi < py_lo) {
        py_hi = py_lo;
    }
    *py_lo_out = (int)py_lo;
    *mid_h_out = (int)(py_hi - py_lo + 1);
}

static uint32_t build_pass_group(const int32_t r[4], int factor, float sigma, float radius, bool linear_light,
                                 bool aliased, bool separable, int width, int height, int low_w, int low_h,
                                 lens_pass p[4]) {
    float W = (float)width;
    float H = (float)height;
    uint32_t n = 0;
    if (separable) {
        int py_lo = 0, mid_h = 0;
        region_down_mid_span(r, factor, height, &py_lo, &mid_h);
        p[n++] = (lens_pass){
            {(float)r[0] / W, (float)py_lo / H, (float)(r[0] + r[2]) / W, (float)(py_lo + mid_h) / H},
            {1.0f / W, 0.0f},
            (float)factor,
            linear_light ? 1.0f : 0.0f,
        };
        /* JS uploadUniforms scales uv/texel by the bucketed downMid allocation extents. */
        p[n++] = (lens_pass){
            {0.0f, (float)((int64_t)r[1] - (int64_t)py_lo), (float)low_w,
             (float)((int64_t)r[1] + (int64_t)r[3] - (int64_t)py_lo)},
            {0.0f, 1.0f},
            (float)factor,
            (float)mid_h,
        };
    } else {
        p[n++] = (lens_pass){
            {(float)r[0] / W, (float)r[1] / H, (float)(r[0] + r[2]) / W, (float)(r[1] + r[3]) / H},
            {1.0f / W, 1.0f / H},
            aliased ? 1.0f : (float)factor,
            linear_light ? 1.0f : 0.0f,
        };
    }
    p[n++] = (lens_pass){{0, 0, 1, 1}, {1.0f / (float)low_w, 0}, sigma, radius};
    p[n++] = (lens_pass){{0, 0, 1, 1}, {0, 1.0f / (float)low_h}, sigma, radius};
    return n;
}

static void write_pass_uniforms(wg *w, uint32_t at, const lens_pass *p, uint32_t np) {
    for (uint32_t q = 0; q < np; q++) {
        memset(&w->uniforms[at + q], 0, sizeof w->uniforms[0]);
        memcpy(&w->uniforms[at + q], &p[q], sizeof p[q]);
    }
}

static void fill_uniforms(wg *w, const target *t, const umber_plan *plan, uint32_t draw_count) {
    float inv_g = isfinite(plan->text_inv_gamma) && plan->text_inv_gamma > 0.0f ? plan->text_inv_gamma : 1.0f;
    float ctr = isfinite(plan->text_contrast) && plan->text_contrast > 0.0f ? plan->text_contrast : 0.0f;
    for (uint32_t k = 0; k < draw_count; k++) {
        uniform *u = &w->uniforms[k];
        memset(u, 0, sizeof *u);
        u->viewport[0] = (float)t->width;
        u->viewport[1] = (float)t->height;
        u->first = w->draws[k].first;
        u->lens_base = LENS_BASE;
        u->text_inv_gamma = inv_g;
        u->text_contrast = ctr;
        memcpy(u->pages, w->draws[k].pages, sizeof u->pages);
    }
    uint32_t taken = 0;
    uint32_t cursor = draw_count;
    for (const umber_op *o = plan->ops; o < plan->ops + plan->op_count; o++) {
        if (o->kind != UMBER_OP_TAKE) {
            continue;
        }
        take *k = &w->takes[taken];
        bool sep = take_uses_separable(&o->take);
        bool rsep = rim_uses_separable(&o->take);
        k->width = (uint32_t)(o->take.region[2] / o->take.factor);
        k->height = (uint32_t)(o->take.region[3] / o->take.factor);
        k->uniform = cursor;
        k->element = o->take.element;
        k->flags = (o->take.copy_only ? TAKE_COPY_ONLY : 0u) | (sep ? TAKE_SEPARABLE : 0u) |
                   (o->take.has_rim ? TAKE_HAS_RIM : 0u) | (rsep ? TAKE_RIM_SEPARABLE : 0u) |
                   (o->take.scratch ? TAKE_SCRATCH : 0u);
        lens_pass p[4];
        uint32_t np =
            build_pass_group(o->take.region, o->take.factor, o->take.sigma, o->take.radius, o->take.linear_light,
                             o->take.aliased, sep, t->width, t->height, (int)k->width, (int)k->height, p);
        write_pass_uniforms(w, cursor, p, np);
        cursor += np;
        if (o->take.has_rim) {
            k->rim_width = (uint32_t)(o->take.rim_region[2] / o->take.rim_factor);
            k->rim_height = (uint32_t)(o->take.rim_region[3] / o->take.rim_factor);
            uint32_t rnp = build_pass_group(o->take.rim_region, o->take.rim_factor, o->take.rim_sigma,
                                            o->take.rim_radius, o->take.linear_light, o->take.aliased, rsep, t->width,
                                            t->height, (int)k->rim_width, (int)k->rim_height, p);
            write_pass_uniforms(w, cursor, p, rnp);
            cursor += rnp;
        } else {
            k->rim_width = 0;
            k->rim_height = 0;
        }
        taken++;
    }
}

static uint32_t count_take_passes(const wg *w, uint32_t takes) {
    uint32_t total = 0;
    for (uint32_t i = 0; i < takes; i++) {
        uint32_t fl = w->takes[i].flags;
        total += (fl & TAKE_COPY_ONLY) != 0 ? 1u : ((fl & TAKE_SEPARABLE) != 0 ? 4u : 3u);
        if ((fl & TAKE_HAS_RIM) != 0) {
            total += (fl & TAKE_RIM_SEPARABLE) != 0 ? 4u : 3u;
        }
    }
    return total;
}

static uint32_t count_draws(const wg *w, uint32_t count, uint32_t take_passes_total) {
    uint32_t total = take_passes_total;
    for (uint32_t k = 0; k < count; k++) {
        total += w->draws[k].pipe == UMBER_PIPE_MATERIAL_GLASS ? 2u * w->draws[k].count : 1u;
    }
    return total;
}

static uint32_t count_pass_breaks(const wg *w, uint32_t compose_steps, uint32_t steps) {
    uint32_t breaks = 0;
    for (uint32_t s = compose_steps; s < steps; s++) {
        if ((w->steps[s] & TAKE_STEP) && (s == compose_steps || !(w->steps[s - 1] & TAKE_STEP))) {
            breaks++;
        }
    }
    return breaks;
}

static uint32_t count_pipeline_binds(const wg *w, uint32_t steps, uint32_t take_passes_total) {
    uint32_t binds = take_passes_total;
    bool bound = false;
    uint32_t last_pipe = 0;
    for (uint32_t s = 0; s < steps; s++) {
        if (w->steps[s] & (TAKE_STEP | COMPOSE_STEP)) {
            bound = false;
            continue;
        }
        const draw *d = &w->draws[w->steps[s]];
        if (d->pipe == UMBER_PIPE_MATERIAL_GLASS) {
            binds += 2u * d->count;
            bound = d->count > 0;
            last_pipe = d->pipe;
            continue;
        }
        if (!bound || d->pipe != last_pipe) {
            binds++;
        }
        bound = true;
        last_pipe = d->pipe;
    }
    return binds;
}

static uint32_t count_descriptor_binds(const wg *w, uint32_t count, uint32_t take_passes_total) {
    uint32_t binds = take_passes_total;
    for (uint32_t k = 0; k < count; k++) {
        umber_pipeline p = (umber_pipeline)w->draws[k].pipe;
        if (p == UMBER_PIPE_MATERIAL_OPAQUE || p == UMBER_PIPE_MATERIAL_GLASS || p == UMBER_PIPE_MATERIAL_GLOW) {
            binds += 3u;
        } else {
            binds += needs_page(p) ? 2u : 1u;
        }
    }
    return binds;
}

static int op_frame(umber_backend *b, umber_target *base, const umber_plan *plan, umber_record *rec) {
    wg *w = (wg *)b;
    target *t = (target *)base;
    t->base.submitted_width = 0;
    t->base.submitted_height = 0;
    uint32_t count = 0;
    uint32_t steps = 0;
    uint32_t takes = 0;
    uint32_t compose_steps = 0;
    if (!paged(w, plan, &count, &steps, &takes, &compose_steps)) {
        return 0;
    }
    uint32_t take_uniforms = 0;
    for (uint32_t i = 0; i < takes; i++) {
        uint32_t fl = w->takes[i].flags;
        uint32_t add = (fl & TAKE_SEPARABLE) != 0 ? 4u : 3u;
        if ((fl & TAKE_HAS_RIM) != 0) {
            add += (fl & TAKE_RIM_SEPARABLE) != 0 ? 4u : 3u;
        }
        if (!umber_base_add_u32(take_uniforms, add, &take_uniforms)) {
            snprintf(w->error, sizeof w->error, "the frame's uniforms: no memory");
            return 0;
        }
    }
    uint32_t uniform_need = 0;
    if (!umber_base_add_u32(count, take_uniforms, &uniform_need) ||
        !fit((void **)&w->uniforms, &w->uniform_capacity, uniform_need, sizeof *w->uniforms)) {
        snprintf(w->error, sizeof w->error, "the frame's uniforms: no memory");
        return 0;
    }
    fill_uniforms(w, t, plan, count);
    frame_args a = {
        .target = t->id,
        .width = (uint32_t)t->width,
        .height = (uint32_t)t->height,
        .instances = plan->instances,
        .instance_count = plan->instance_count,
        .draws = w->draws,
        .uniforms = w->uniforms,
        .draw_count = count,
        .atlas = plan->atlas,
        .capture = t->capture,
        .frame = (double)plan->frame,
        .steps = w->steps,
        .step_count = steps,
        .takes = w->takes,
        .take_count = takes,
        .record_passes = (plan->recording & UMBER_RECORD_PASSES) != 0 ? 1u : 0u,
        .materials = plan->materials,
        .material_count = plan->material_count,
        .studio = &plan->studio,
        .has_materials = plan->has_materials ? 1u : 0u,
        .dirty_rects = plan->atlas_dirty_count > 0 ? &plan->atlas_dirty_rects[0][0] : NULL,
        .dirty_count = plan->atlas_dirty_count,
        .compose_steps = compose_steps,
        .compose_areas = compose_steps > 0 ? w->compose_areas : NULL,
    };
    memcpy(a.clear, plan->clear, sizeof a.clear);
    memcpy(a.dirty, plan->atlas_dirty, sizeof a.dirty);
    memcpy(a.scratch_clear, plan->scratch_clear, sizeof a.scratch_clear);
    if (!wg_frame(&a)) {
        return failed(w, "drawing the frame");
    }
    t->base.submitted_width = t->width;
    t->base.submitted_height = t->height;
    if (t->capture) {
        t->captured = true;
        t->captured_w = t->width;
        t->captured_h = t->height;
        t->capture = false;
    }
    uint64_t instance_bytes = (uint64_t)plan->instance_count * sizeof(umber_instance);
    uint64_t glyph_bytes = 0;
    if (plan->atlas_dirty_count > 0) {
        for (uint32_t di = 0; di < plan->atlas_dirty_count && di < UMBER_ATLAS_DIRTY_MAX; di++) {
            if (plan->atlas_dirty_rects[di][2] > 0 && plan->atlas_dirty_rects[di][3] > 0) {
                glyph_bytes += (uint64_t)plan->atlas_dirty_rects[di][2] * (uint64_t)plan->atlas_dirty_rects[di][3];
            }
        }
    } else if (plan->atlas_dirty[2] > 0 && plan->atlas_dirty[3] > 0) {
        glyph_bytes = (uint64_t)plan->atlas_dirty[2] * (uint64_t)plan->atlas_dirty[3];
    }
    uint64_t material_bytes =
        plan->has_materials ? (uint64_t)plan->material_count * sizeof(umber_gpu_material) + sizeof(umber_gpu_studio)
                            : 0;
    rec->instance_bytes = instance_bytes;
    rec->glyph_bytes = glyph_bytes;
    rec->material_bytes = material_bytes;
    rec->bytes_uploaded = instance_bytes + glyph_bytes + material_bytes + w->image_bytes;
    w->image_bytes = 0;
    uint32_t take_passes_total = count_take_passes(w, takes);
    rec->draws = count_draws(w, count, take_passes_total);
    rec->pass_breaks = count_pass_breaks(w, compose_steps, steps);
    rec->descriptor_binds = count_descriptor_binds(w, count, take_passes_total);
    rec->pipeline_binds = count_pipeline_binds(w, steps, take_passes_total);
    rec->cpu_ns[UMBER_SPAN_UPLOAD] = (uint64_t)(a.spans_ms[0] * 1e6);
    rec->cpu_ns[UMBER_SPAN_RECORD] = (uint64_t)(a.spans_ms[1] * 1e6);
    rec->cpu_ns[UMBER_SPAN_SUBMIT] = (uint64_t)(a.spans_ms[2] * 1e6);
    return UMBER_FRAME_DRAWN;
}

static int op_finish(umber_backend *b, umber_record *rec) {
    wg *w = (wg *)b;
    char why[384];
    if (wg_failure(why, sizeof why)) {
        snprintf(w->error, sizeof w->error, "finishing frame %llu: %s", (unsigned long long)rec->frame, why);
        return 0;
    }
    double passes[3 * TIMED_PASSES];
    int n = wg_times((double)rec->frame, passes, TIMED_PASSES);
    if (n > 0) {
        static const char *const LENS_PASS_NAMES[TAKE_PASSES] = {"lens-down", "lens-blur-x", "lens-blur-y"};
        rec->flags |= UMBER_RECORD_GPU_TIMED;
        rec->gpu_ns = (uint64_t)(passes[3 * (n - 1) + 1] - passes[0]);
        if (rec->recorded & UMBER_RECORD_PASSES) {
            rec->pass_count = 0;
            for (int p = 0; p < n && p < UMBER_MAX_PASSES; p++) {
                umber_pass_time *into = &rec->passes[rec->pass_count++];
                bool lens = passes[3 * p + 2] >= 0;
                uint64_t tag = lens ? (uint64_t)passes[3 * p + 2] : 0;
                uint32_t sub = (uint32_t)(tag >> 32);
                const char *name = lens ? LENS_PASS_NAMES[sub < TAKE_PASSES ? sub : 0]
                                        : (passes[3 * p + 2] < -1.5 ? "backdrop" : "main");
                snprintf(into->name, sizeof into->name, "%s", name);
                into->element = lens ? (uint32_t)(tag & 0xffffffffu) : 0;
                double end = p + 1 < n ? passes[3 * (p + 1)] : passes[3 * p + 1];
                into->gpu_ns = (uint64_t)(end - passes[3 * p]);
            }
        }
    }
    return 1;
}

static int op_finished(umber_backend *b, umber_record *rec) {
    wg *w = (wg *)b;
    char why[384];
    if (wg_failure(why, sizeof why)) {
        snprintf(w->error, sizeof w->error, "finishing frame %llu: %s", (unsigned long long)rec->frame, why);
        return -2;
    }
    if (wg_lost()) {
        snprintf(w->error, sizeof w->error, "the WebGPU device was lost");
        return -2;
    }
    int st = wg_frame_status((double)rec->frame);
    if (st <= 0) {
        return st;
    }
    return op_finish(b, rec) ? 1 : -2;
}

static void op_info(const umber_backend *b, umber_backend_info *out) {
    const wg *w = (const wg *)b;
    out->max_render_width = w->base.max_render_width;
    out->max_render_height = w->base.max_render_height;
    out->no_lenses = w->base.no_lenses;
    out->no_blur = w->base.no_blur;
    out->background_apart = false;
    out->lost = wg_lost() != 0;
    out->device_generation = 1u;
    snprintf(out->cache_id, sizeof out->cache_id, "%s", w->cache_id);
}

static int op_prepare(umber_backend *b, const umber_plan *plan) {
    (void)plan;
    wg *w = (wg *)b;
    char why[384];
    if (!wg_failure(why, sizeof why)) {
        return 1;
    }
    snprintf(w->error, sizeof w->error, "%s", why);
    return 0;
}

static int op_apart(umber_backend *b) {
    (void)b;
    return 0;
}
static int op_lost(umber_backend *b) {
    (void)b;
    return wg_lost();
}
static int op_ready(umber_target *t) {
    (void)t;
    return 1;
}
static uint64_t op_memory(umber_backend *b) {
    (void)b;
    return (uint64_t)wg_memory();
}
static const char *op_error(umber_backend *b) {
    return ((wg *)b)->error;
}

static int op_wait_presents(umber_target *base, uint32_t max_in_flight, uint64_t timeout_ns) {
    (void)base;
    (void)max_in_flight;
    (void)timeout_ns;
    return 1;
}

static void op_destroy(umber_backend *b) {
    wg *w = (wg *)b;
    wg_destroy();
    free(w->draws);
    free(w->uniforms);
    free(w->steps);
    free(w);
}

static const umber_backend_ops OPS = {
    .image = op_image,
    .image_ex = op_image_ex,
    .image_take = op_image_take,
    .image_subrect = op_image_subrect,
    .image_lost = op_image_lost,
    .drop_image = op_drop_image,
    .offscreen = op_offscreen,
    .resize = op_resize,
    .size = op_size,
    .capture = op_capture,
    .captured = op_captured,
    .read = op_read,
    .done = op_done,
    .close_target = op_close_target,
    .frame = op_frame,
    .apart = op_apart,
    .lost = op_lost,
    .ready = op_ready,
    .wait_presents = op_wait_presents,
    .finish = op_finish,
    .finished = op_finished,
    .info = op_info,
    .prepare = op_prepare,
    .memory = op_memory,
    .error = op_error,
    .destroy = op_destroy,
};
