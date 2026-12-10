/* Isolation workbench controls, 8 procedural pre-lens backdrops, atomic-refcounted
 * immutable command buffers, resident texture helper, swatches, and pass telemetry HUD. */
#include "studio_isolate.h"
#include "studio_internal.h"

#include <stdatomic.h>

struct umber_studio_isolate {
    int active;
    int zoom;
    float pan_x;
    float pan_y;
    int state;
    int appearance;
    int high_contrast;
    int backdrop;
    int playing;
    int show_boxes;
    int show_passes;
};

struct umber_studio_backdrop {
    atomic_int refs;
    uint32_t revision;
    int count;
    int stripes;
    float width;
    float height;
    umber_command *commands;
    char *text_pool;
};

struct umber_studio_backdrop_cache {
    uint32_t static_ref;
    uint32_t stripes_ref;
    uint32_t tiles_ref;
    uint32_t revision;
    float scale;
    int w, h;
    int stripes_w;
    int tiles_w, tiles_h;
    int is_scrolling;
    int valid;
};

static const char *const BG_NAMES[UMBER_STUDIO_BACKDROP_COUNT] = {
    "soft-checker", "checker", "grid", "bars", "typography", "scrolling", "dark", "light",
};

static const char *const BG_LABELS[UMBER_STUDIO_BACKDROP_COUNT] = {
    "Soft checker", "Checker", "Grid", "Colour bars", "Typography", "Scrolling", "Dark", "Light",
};

static float wrap_period(float period, float v) {
    if (period <= 0.0f) {
        return 0.0f;
    }
    float r = fmodf(v, period);
    return r < 0.0f ? r + period : r;
}

umber_studio_isolate *umber_studio_isolate_open(void) {
    umber_studio_isolate *iso = calloc(1, sizeof *iso);
    if (iso == NULL) {
        return NULL;
    }
    iso->playing = 1;
    iso->show_passes = 1;
    return iso;
}

void umber_studio_isolate_close(umber_studio_isolate *iso) {
    free(iso);
}

void umber_studio_isolate_reset(umber_studio_isolate *iso) {
    if (iso == NULL) {
        return;
    }
    memset(iso, 0, sizeof *iso);
    iso->playing = 1;
    iso->show_passes = 1;
}

void umber_studio_isolate_set_active(umber_studio_isolate *iso, int active) {
    if (iso != NULL) {
        iso->active = active != 0;
    }
}

int umber_studio_isolate_active(const umber_studio_isolate *iso) {
    return iso != NULL && iso->active ? 1 : 0;
}

void umber_studio_isolate_set_zoom(umber_studio_isolate *iso, int zoom) {
    if (iso != NULL) {
        iso->zoom = zoom < UMBER_STUDIO_ZOOM_1X ? UMBER_STUDIO_ZOOM_1X
                                                : (zoom > UMBER_STUDIO_ZOOM_3X ? UMBER_STUDIO_ZOOM_3X : zoom);
    }
}

int umber_studio_isolate_zoom(const umber_studio_isolate *iso) {
    return iso != NULL ? iso->zoom : UMBER_STUDIO_ZOOM_1X;
}

float umber_studio_isolate_zoom_scale(const umber_studio_isolate *iso) {
    int z = umber_studio_isolate_zoom(iso);
    return z == UMBER_STUDIO_ZOOM_3X ? 3.0f : (z == UMBER_STUDIO_ZOOM_2X ? 2.0f : 1.0f);
}

void umber_studio_isolate_pan_by(umber_studio_isolate *iso, float dx, float dy) {
    if (iso != NULL) {
        iso->pan_x += dx;
        iso->pan_y += dy;
    }
}

void umber_studio_isolate_pan_reset(umber_studio_isolate *iso) {
    if (iso != NULL) {
        iso->pan_x = 0.0f;
        iso->pan_y = 0.0f;
    }
}

void umber_studio_isolate_pan_get(const umber_studio_isolate *iso, float *out_x, float *out_y) {
    if (out_x != NULL) {
        *out_x = iso != NULL ? iso->pan_x : 0.0f;
    }
    if (out_y != NULL) {
        *out_y = iso != NULL ? iso->pan_y : 0.0f;
    }
}

void umber_studio_isolate_set_state(umber_studio_isolate *iso, int state) {
    if (iso != NULL && state >= UMBER_STUDIO_STATE_LIVE && state <= UMBER_STUDIO_STATE_DISABLED) {
        iso->state = state;
    }
}

int umber_studio_isolate_state(const umber_studio_isolate *iso) {
    return iso != NULL ? iso->state : UMBER_STUDIO_STATE_LIVE;
}

void umber_studio_isolate_set_appearance(umber_studio_isolate *iso, int appearance) {
    if (iso != NULL && appearance >= UMBER_STUDIO_APPEAR_LIVE && appearance <= UMBER_STUDIO_APPEAR_DARK) {
        iso->appearance = appearance;
    }
}

int umber_studio_isolate_appearance(const umber_studio_isolate *iso) {
    return iso != NULL ? iso->appearance : UMBER_STUDIO_APPEAR_LIVE;
}

void umber_studio_isolate_set_high_contrast(umber_studio_isolate *iso, int hc) {
    if (iso != NULL) {
        iso->high_contrast = hc != 0;
    }
}

int umber_studio_isolate_high_contrast(const umber_studio_isolate *iso) {
    return iso != NULL && iso->high_contrast ? 1 : 0;
}

void umber_studio_isolate_set_backdrop(umber_studio_isolate *iso, int backdrop) {
    if (iso != NULL && backdrop >= 0 && backdrop < UMBER_STUDIO_BACKDROP_COUNT) {
        iso->backdrop = backdrop;
    }
}

int umber_studio_isolate_backdrop(const umber_studio_isolate *iso) {
    return iso != NULL ? iso->backdrop : UMBER_STUDIO_BG_SOFT_CHECKER;
}

void umber_studio_isolate_set_playing(umber_studio_isolate *iso, int playing) {
    if (iso != NULL) {
        iso->playing = playing != 0;
    }
}

int umber_studio_isolate_playing(const umber_studio_isolate *iso) {
    return iso != NULL && iso->playing ? 1 : 0;
}

void umber_studio_isolate_set_overlays(umber_studio_isolate *iso, int show_boxes, int show_passes) {
    if (iso != NULL) {
        iso->show_boxes = show_boxes != 0;
        iso->show_passes = show_passes != 0;
    }
}

void umber_studio_isolate_overlays(const umber_studio_isolate *iso, int *show_boxes, int *show_passes) {
    if (show_boxes != NULL) {
        *show_boxes = iso != NULL && iso->show_boxes ? 1 : 0;
    }
    if (show_passes != NULL) {
        *show_passes = iso != NULL && iso->show_passes ? 1 : 0;
    }
}

void umber_studio_isolate_tick(umber_studio_isolate *iso, float dt_seconds) {
    if (iso == NULL || !iso->playing || !isfinite(dt_seconds) || dt_seconds <= 0.0f) {
        return;
    }
    iso->pan_x += dt_seconds * 42.0f;
    iso->pan_y += dt_seconds * 18.0f;
}

const char *umber_studio_backdrop_name(int kind) {
    return (kind >= 0 && kind < UMBER_STUDIO_BACKDROP_COUNT) ? BG_NAMES[kind] : BG_NAMES[0];
}

const char *umber_studio_backdrop_label(int kind) {
    return (kind >= 0 && kind < UMBER_STUDIO_BACKDROP_COUNT) ? BG_LABELS[kind] : BG_LABELS[0];
}

int umber_studio_backdrop_from_name(const char *name) {
    if (name == NULL) {
        return -1;
    }
    for (int i = 0; i < UMBER_STUDIO_BACKDROP_COUNT; i++) {
        if (strcmp(name, BG_NAMES[i]) == 0) {
            return i;
        }
    }
    if (strcmp(name, "soft") == 0) {
        return UMBER_STUDIO_BG_SOFT_CHECKER;
    }
    if (strcmp(name, "colour-bars") == 0 || strcmp(name, "color-bars") == 0) {
        return UMBER_STUDIO_BG_BARS;
    }
    if (strcmp(name, "type") == 0) {
        return UMBER_STUDIO_BG_TYPOGRAPHY;
    }
    if (strcmp(name, "scroll") == 0) {
        return UMBER_STUDIO_BG_SCROLLING;
    }
    return -1;
}

/* Swatch strip layout (1x8 or 2x4 auto-layout + reserved caption bar) and renderer. */
int umber_studio_isolate_swatch_layout(float x, float y, float avail_w, float density,
                                       umber_rect out_swatches[UMBER_STUDIO_BACKDROP_COUNT],
                                       umber_rect *out_caption_rect, int *out_cols, int *out_rows) {
    float d = (isfinite(density) && density > 0.0f) ? density : 1.0f;
    float gap = roundf(4.0f * d);
    float min_single = 8.0f * roundf(28.0f * d) + 7.0f * gap;
    int cols = avail_w >= min_single ? 8 : 4;
    int rows = cols == 8 ? 1 : 2;
    float sw = floorf((avail_w - gap * (float)(cols - 1)) / (float)cols);
    if (sw < roundf(18.0f * d)) {
        sw = roundf(18.0f * d);
    }
    float sh = roundf(22.0f * d);
    for (int i = 0; i < UMBER_STUDIO_BACKDROP_COUNT; i++) {
        int r = i / cols;
        int c = i % cols;
        if (out_swatches != NULL) {
            out_swatches[i] = (umber_rect){x + (sw + gap) * (float)c, y + (sh + gap) * (float)r, sw, sh};
        }
    }
    float cap_y = y + (float)rows * sh + (float)rows * gap;
    if (out_caption_rect != NULL) {
        *out_caption_rect = (umber_rect){x, cap_y, avail_w, roundf(16.0f * d)};
    }
    if (out_cols != NULL) {
        *out_cols = cols;
    }
    if (out_rows != NULL) {
        *out_rows = rows;
    }
    return 1;
}

static void draw_one_swatch(const umber_studio_canvas_ops *ops, float d, umber_rect box, int idx, int selected,
                            int focused, int hc) {
    float rad = roundf(4.0f * d);
    float hair = fmaxf(1.0f, roundf(d));
    umber_rect in = {box.x + hair, box.y + hair, fmaxf(1.0f, box.w - 2.0f * hair), fmaxf(1.0f, box.h - 2.0f * hair)};
    if (idx == 0 || idx == 1) {
        unsigned lo = idx == 0 ? 198u : 24u;
        unsigned hi = idx == 0 ? 226u : 232u;
        ops->fill(ops->user, in.x, in.y, in.w, in.h, 0.0f, st_rgba(lo, lo, lo, 255));
        float cw = in.w * 0.25f;
        float ch = in.h * 0.5f;
        for (int r = 0; r < 2; r++) {
            for (int c = 0; c < 4; c++) {
                if ((r + c) % 2 == 0) {
                    ops->fill(ops->user, in.x + (float)c * cw, in.y + (float)r * ch, cw + 0.5f, ch + 0.5f, 0.0f,
                              st_rgba(hi, hi, hi, 255));
                }
            }
        }
    } else if (idx == 2) {
        ops->fill(ops->user, in.x, in.y, in.w, in.h, 0.0f, st_rgba(38, 43, 54, 255));
        ops->fill(ops->user, roundf(in.x + in.w * 0.5f), in.y, hair, in.h, 0.0f, st_rgba(134, 162, 200, 255));
        ops->fill(ops->user, in.x, roundf(in.y + in.h * 0.5f), in.w, hair, 0.0f, st_rgba(134, 162, 200, 255));
    } else if (idx == 3) {
        static const unsigned COLS[6][3] = {
            {224, 62, 76}, {238, 148, 42}, {242, 212, 54}, {64, 194, 108}, {56, 152, 234}, {176, 86, 228},
        };
        float sw = in.w / 6.0f;
        for (int c = 0; c < 6; c++) {
            ops->fill(ops->user, in.x + (float)c * sw, in.y, sw + 0.5f, in.h, 0.0f,
                      st_rgba(COLS[c][0], COLS[c][1], COLS[c][2], 255));
        }
    } else if (idx == 4) {
        ops->fill(ops->user, in.x, in.y, in.w, in.h, 0.0f, st_rgba(236, 238, 244, 255));
        ops->text_ui(ops->user, in.x + 3.0f * d, in.y, in.h, 9.5f * d, 700, st_rgba(24, 28, 36, 255), "Aa", 2);
        float tw = fmaxf(4.0f * d, in.w * 0.24f);
        ops->fill(ops->user, in.x + in.w - tw, in.y, tw, in.h * 0.5f, 0.0f, st_rgba(66, 138, 220, 255));
        ops->fill(ops->user, in.x + in.w - tw, in.y + in.h * 0.5f, tw, in.h * 0.5f, 0.0f, st_rgba(220, 94, 78, 255));
    } else if (idx == 5) {
        static const unsigned SCOLS[4][3] = {{226, 108, 66}, {72, 186, 218}, {238, 198, 72}, {146, 98, 224}};
        ops->fill(ops->user, in.x, in.y, in.w, in.h, 0.0f, st_rgba(28, 34, 46, 255));
        float bw = in.w * 0.25f;
        for (int c = 0; c < 4; c++) {
            float top = (c % 2 == 0) ? 0.0f : in.h * 0.28f;
            ops->fill(ops->user, in.x + (float)c * bw, in.y + top, bw - hair, in.h - top, 0.0f,
                      st_rgba(SCOLS[c][0], SCOLS[c][1], SCOLS[c][2], 255));
        }
    } else if (idx == 6) {
        ops->fill(ops->user, in.x, in.y, in.w, in.h, 0.0f, st_rgba(20, 22, 27, 255));
    } else {
        ops->fill(ops->user, in.x, in.y, in.w, in.h, 0.0f, st_rgba(244, 245, 247, 255));
    }
    if (selected) {
        ops->border(ops->user, box.x, box.y, box.w, box.h, fmaxf(2.0f, roundf(2.0f * d)), rad,
                    hc ? st_rgba(255, 255, 255, 255) : st_rgba(124, 196, 255, 255));
    } else {
        ops->border(ops->user, box.x, box.y, box.w, box.h, hair, rad, st_rgba(84, 94, 114, 255));
    }
    if (focused) {
        float off = roundf(2.0f * d);
        ops->border(ops->user, box.x - off, box.y - off, box.w + 2.0f * off, box.h + 2.0f * off,
                    fmaxf(2.0f, roundf(2.0f * d)), rad + off, st_rgba(255, 214, 74, 255));
    }
}

float umber_studio_isolate_draw_swatches(const umber_studio_isolate *iso, umber_studio_ctx *st,
                                         const umber_studio_canvas_ops *ops, float x, float y, float avail_w,
                                         float density, int focused_index) {
    if (iso == NULL || ops == NULL) {
        return 0.0f;
    }
    umber_rect sw[UMBER_STUDIO_BACKDROP_COUNT];
    umber_rect cap = {0};
    umber_studio_isolate_swatch_layout(x, y, avail_w, density, sw, &cap, NULL, NULL);
    for (int i = 0; i < UMBER_STUDIO_BACKDROP_COUNT; i++) {
        draw_one_swatch(ops, density, sw[i], i, iso->backdrop == i, focused_index == i, iso->high_contrast);
    }
    const char *caption = umber_studio_backdrop_label(focused_index >= 0 ? focused_index : iso->backdrop);
    ops->text_ui(ops->user, cap.x, cap.y, cap.h, 11.0f * density, 500, st_rgba(182, 194, 214, 255), caption,
                 (uint32_t)strlen(caption));
    (void)st;
    return (cap.y + cap.h) - y;
}

/* Immutable atomic-refcounted backdrop command builder for all 8 backdrops. */
typedef struct bg_builder {
    umber_command *cmds;
    int count;
    int cap;
    char *pool;
    size_t pool_used;
    size_t pool_cap;
} bg_builder;

static void bg_push_fill(bg_builder *b, float x, float y, float w, float h, uint32_t col) {
    if (b->count >= b->cap) {
        return;
    }
    b->cmds[b->count++] = (umber_command){.kind = UMBER_FILL, .x = x, .y = y, .w = w, .h = h, .colour = col};
}

static void bg_push_grad(bg_builder *b, float x, float y, float w, float h, uint32_t c0, uint32_t c1, float ang) {
    if (b->count >= b->cap) {
        return;
    }
    b->cmds[b->count++] = (umber_command){
        .kind = UMBER_GRADIENT,
        .x = x,
        .y = y,
        .w = w,
        .h = h,
        .colour = c0,
        .colour2 = c1,
        .p = {ang},
    };
}

static void bg_push_text(bg_builder *b, float x, float y, float w, float h, float sz, int wt, uint32_t col,
                         uint32_t fam, const char *s) {
    if (b->count >= b->cap || s == NULL) {
        return;
    }
    size_t n = strlen(s);
    if (b->pool_used + n + 1 > b->pool_cap) {
        return;
    }
    char *dst = b->pool + b->pool_used;
    memcpy(dst, s, n + 1);
    b->pool_used += n + 1;
    b->cmds[b->count++] = (umber_command){
        .kind = UMBER_TEXT,
        .x = x,
        .y = y,
        .w = w,
        .h = h,
        .colour = col,
        .p = {sz, (float)wt, 0.0f, 0.0f},
        .ref = fam,
        .length = (uint32_t)n,
        .text = dst,
    };
}

static void build_checker(bg_builder *b, float sw, float sh, float pan_x, float pan_y, float nom, uint32_t c0,
                          uint32_t c1) {
    bg_push_fill(b, 0.0f, 0.0f, sw, sh, c0);
    if (b->cap < 3) {
        return;
    }
    float cell = nom;
    while (cell < 512.0f) {
        int tx = (int)ceilf(sw / cell) + 1;
        int ty = (int)ceilf(sh / cell) + 1;
        if ((tx * ty + 1) / 2 < b->cap) {
            break;
        }
        cell += 1.0f;
    }
    float ox = wrap_period(2.0f * cell, pan_x);
    float oy = wrap_period(2.0f * cell, pan_y);
    int r0 = (int)floorf(oy / cell);
    int r1 = (int)ceilf((sh + oy) / cell) - 1;
    int c0i = (int)floorf(ox / cell);
    int c1i = (int)ceilf((sw + ox) / cell) - 1;
    for (int r = r0; r <= r1; r++) {
        for (int c = c0i; c <= c1i; c++) {
            if (((r + c) & 1) == 0) {
                bg_push_fill(b, (float)c * cell - ox, (float)r * cell - oy, cell, cell, c1);
            }
        }
    }
}

static void build_grid(bg_builder *b, float sw, float sh, float pan_x, float pan_y) {
    bg_push_fill(b, 0.0f, 0.0f, sw, sh, st_rgba(30, 34, 42, 255));
    float ox = wrap_period(48.0f, pan_x);
    float oy = wrap_period(48.0f, pan_y);
    int nx = (int)fminf(120.0f, ceilf((sw + 48.0f) / 12.0f));
    int ny = (int)fminf(120.0f, ceilf((sh + 48.0f) / 12.0f));
    for (int i = 0; i <= nx; i++) {
        float x = (float)i * 12.0f - ox;
        if (x >= -1.0f && x <= sw) {
            int maj = (i % 4) == 0;
            bg_push_fill(b, x, 0.0f, maj ? 1.5f : 1.0f, sh,
                         maj ? st_rgba(118, 138, 168, 255) : st_rgba(54, 62, 76, 255));
        }
    }
    for (int j = 0; j <= ny; j++) {
        float y = (float)j * 12.0f - oy;
        if (y >= -1.0f && y <= sh) {
            int maj = (j % 4) == 0;
            bg_push_fill(b, 0.0f, y, sw, maj ? 1.5f : 1.0f,
                         maj ? st_rgba(118, 138, 168, 255) : st_rgba(54, 62, 76, 255));
        }
    }
    bg_push_fill(b, sw * 0.5f, 0.0f, 2.0f, sh, st_rgba(84, 164, 248, 255));
    bg_push_fill(b, 0.0f, sh * 0.5f, sw, 2.0f, st_rgba(84, 164, 248, 255));
}

static void build_bars_or_type(bg_builder *b, int kind, float sw, float sh, float pan_x, float pan_y, uint32_t fam) {
    if (kind == UMBER_STUDIO_BG_BARS) {
        static const uint32_t TOP[8] = {0xff4c38ebu, 0xff2482f5u, 0xff2accf6u, 0xff7ad434u,
                                        0xffe0ca24u, 0xfff87c3au, 0xfff65498u, 0xffb04aecu};
        static const uint32_t BOT[8] = {0xff2c1684u, 0xff0e3a94u, 0xff106c8eu, 0xff3e6812u,
                                        0xff7c600eu, 0xff8e341au, 0xff88224au, 0xff5a1c7eu};
        bg_push_fill(b, 0.0f, 0.0f, sw, sh, st_rgba(24, 26, 32, 255));
        float bw = fmaxf(24.0f, sw / 8.0f);
        float ox = wrap_period(bw * 8.0f, pan_x);
        for (int rep = 0; rep < 2; rep++) {
            for (int i = 0; i < 8; i++) {
                float x = (float)rep * bw * 8.0f + (float)i * bw - ox;
                if (x + bw > 0.0f && x < sw) {
                    bg_push_grad(b, x, 0.0f, bw + 1.0f, sh, TOP[i], BOT[i], 90.0f);
                }
            }
        }
        float bh = fmaxf(28.0f, sh * 0.14f);
        bg_push_grad(b, 0.0f, sh * 0.5f - bh * 0.5f, sw, bh, st_rgba(248, 248, 250, 230), st_rgba(20, 22, 28, 230),
                     0.0f);
        return;
    }
    static const uint32_t ART[6] = {0xff424ee2u, 0xff8f9d2au, 0xff6ac4e9u, 0xffe0763au, 0xffc6529cu, 0xff3e8af4u};
    static const char *const LINES[4] = {
        "Refraction readability check 0123456789",
        "Gaussian blur deviation, rim specular, and saturation legibility",
        "High-contrast typographic test row across multiple font weights",
        "Fine metadata rhythm and micro-contrast optical sampling target",
    };
    bg_push_fill(b, 0.0f, 0.0f, sw, sh, st_rgba(240, 242, 246, 255));
    float ox = wrap_period(320.0f, pan_x);
    float oy = wrap_period(240.0f, pan_y);
    int rows = (int)fminf(16.0f, ceilf(sh / 64.0f));
    for (int r = 0; r <= rows; r++) {
        for (int c = 0; c < 3; c++) {
            float x = 16.0f + (float)c * 56.0f - ox * 0.25f;
            float y = (float)r * 64.0f - oy + 12.0f;
            if (x + 48.0f > 0.0f && x < sw && y + 48.0f > 0.0f && y < sh) {
                bg_push_fill(b, x, y, 48.0f, 48.0f, ART[(r * 3 + c) % 6]);
                bg_push_fill(b, x + 10.0f, y + 10.0f, 28.0f, 28.0f, st_rgba(255, 255, 255, 180));
            }
        }
    }
    float tx = fminf(sw * 0.42f, 196.0f);
    float tw = fmaxf(120.0f, sw - tx - 12.0f);
    int nrows = (int)fminf(28.0f, ceilf((sh + 240.0f) / 26.0f));
    for (int i = 0; i <= nrows; i++) {
        float y = (float)i * 26.0f - oy;
        if (y + 24.0f > 0.0f && y < sh) {
            int m = i % 4;
            bg_push_text(b, tx, y, tw, 22.0f, m == 0 ? 18.0f : (m == 2 ? 15.0f : 12.5f),
                         m == 0 ? 700 : (m == 2 ? 600 : 400),
                         (m & 1) == 0 ? st_rgba(24, 28, 36, 255) : st_rgba(76, 84, 98, 255), fam, LINES[m]);
        }
    }
}

static int build_scrolling(bg_builder *b, float sw, float sh) {
    bg_push_fill(b, 0.0f, 0.0f, sw, sh, st_rgba(22, 24, 30, 255));
    int ns = (int)fminf(64.0f, ceilf((sw + (float)UMBER_STUDIO_STRIPE_PERIOD) / (float)UMBER_STUDIO_STRIPE_PERIOD));
    for (int i = 0; i <= ns; i++) {
        bg_push_fill(b, (float)(i * UMBER_STUDIO_STRIPE_PERIOD), 0.0f, 36.0f, sh, st_rgba(236, 238, 244, 255));
    }
    int stripes_end = b->count;
    static const uint32_t PAL[5] = {0xff5844eeu, 0xffe8b82au, 0xff2ebcf8u, 0xff84d64au, 0xfff65ca4u};
    int nr = (int)fminf(18.0f, ceilf((sh + (float)UMBER_STUDIO_TILE_Y_PERIOD) / (float)UMBER_STUDIO_TILE_Y_PERIOD));
    int nc = (int)fminf(20.0f, ceilf((sw + (float)UMBER_STUDIO_TILE_X_PERIOD) / (float)UMBER_STUDIO_TILE_X_PERIOD));
    for (int r = 0; r <= nr; r++) {
        for (int c = 0; c <= nc; c++) {
            float x = (float)(c * UMBER_STUDIO_TILE_X_PERIOD + ((r & 1) ? 48 : 0));
            float y = (float)(r * UMBER_STUDIO_TILE_Y_PERIOD + 20);
            bg_push_fill(b, x, y, 60.0f, 42.0f, PAL[(r + c) % 5]);
        }
    }
    return stripes_end;
}

umber_studio_backdrop *umber_studio_backdrop_build(int kind, float stage_w, float stage_h, float pan_x, float pan_y,
                                                   uint32_t font_family, uint32_t revision, int max_commands) {
    int cap = max_commands > 0 ? max_commands : 2048;
    float sw = fmaxf(1.0f, stage_w);
    float sh = fmaxf(1.0f, stage_h);
    size_t text_cap = kind == UMBER_STUDIO_BG_TYPOGRAPHY ? 4096u : 64u;
    umber_studio_backdrop *bg = calloc(1, sizeof *bg);
    if (bg == NULL) {
        return NULL;
    }
    bg->commands = calloc((size_t)cap, sizeof *bg->commands);
    bg->text_pool = malloc(text_cap);
    if (bg->commands == NULL || bg->text_pool == NULL) {
        free(bg->commands);
        free(bg->text_pool);
        free(bg);
        return NULL;
    }
    bg_builder b = {.cmds = bg->commands, .cap = cap, .pool = bg->text_pool, .pool_cap = text_cap};
    int stripes = 0;
    switch (kind) {
    case UMBER_STUDIO_BG_SOFT_CHECKER:
        build_checker(&b, sw, sh, pan_x, pan_y, 16.0f, st_rgba(198, 198, 198, 255), st_rgba(226, 226, 226, 255));
        break;
    case UMBER_STUDIO_BG_CHECKER:
        build_checker(&b, sw, sh, pan_x, pan_y, 24.0f, st_rgba(24, 24, 24, 255), st_rgba(232, 232, 232, 255));
        break;
    case UMBER_STUDIO_BG_GRID:
        build_grid(&b, sw, sh, pan_x, pan_y);
        break;
    case UMBER_STUDIO_BG_BARS:
    case UMBER_STUDIO_BG_TYPOGRAPHY:
        build_bars_or_type(&b, kind, sw, sh, pan_x, pan_y, font_family);
        break;
    case UMBER_STUDIO_BG_SCROLLING:
        stripes = build_scrolling(&b, sw, sh);
        break;
    case UMBER_STUDIO_BG_LIGHT:
        bg_push_fill(&b, 0.0f, 0.0f, sw, sh, st_rgba(244, 245, 247, 255));
        break;
    case UMBER_STUDIO_BG_DARK:
    default:
        bg_push_fill(&b, 0.0f, 0.0f, sw, sh, st_rgba(20, 22, 27, 255));
        break;
    }
    atomic_init(&bg->refs, 1);
    bg->revision = revision;
    bg->count = b.count;
    bg->stripes = stripes;
    bg->width = sw;
    bg->height = sh;
    return bg;
}

umber_studio_backdrop *umber_studio_backdrop_retain(umber_studio_backdrop *bg) {
    if (bg != NULL) {
        atomic_fetch_add_explicit(&bg->refs, 1, memory_order_relaxed);
    }
    return bg;
}

void umber_studio_backdrop_release(umber_studio_backdrop *bg) {
    if (bg != NULL && atomic_fetch_sub_explicit(&bg->refs, 1, memory_order_acq_rel) == 1) {
        free(bg->commands);
        free(bg->text_pool);
        free(bg);
    }
}

uint32_t umber_studio_backdrop_revision(const umber_studio_backdrop *bg) {
    return bg != NULL ? bg->revision : 0u;
}

int umber_studio_backdrop_count(const umber_studio_backdrop *bg) {
    return bg != NULL ? bg->count : 0;
}

int umber_studio_backdrop_stripes(const umber_studio_backdrop *bg) {
    return bg != NULL ? bg->stripes : 0;
}

void umber_studio_backdrop_size(const umber_studio_backdrop *bg, float *out_w, float *out_h) {
    if (out_w != NULL) {
        *out_w = bg != NULL ? bg->width : 0.0f;
    }
    if (out_h != NULL) {
        *out_h = bg != NULL ? bg->height : 0.0f;
    }
}

int umber_studio_backdrop_command(const umber_studio_backdrop *bg, int index, umber_command *out_cmd) {
    if (bg == NULL || index < 0 || index >= bg->count || out_cmd == NULL) {
        return 0;
    }
    *out_cmd = bg->commands[index];
    return 1;
}

umber_command umber_studio_backdrop_scale_cmd(umber_command cmd, float scale, float ox, float oy, uint16_t clip) {
    cmd.x = cmd.x * scale + ox;
    cmd.y = cmd.y * scale + oy;
    cmd.w *= scale;
    cmd.h *= scale;
    cmd.clip = clip;
    if (cmd.kind == UMBER_TEXT) {
        cmd.p[0] = (float)lroundf(cmd.p[0] * scale);
    }
    return cmd;
}

int umber_studio_backdrop_visible(const umber_studio_backdrop *bg, umber_studio_backdrop_pan pan, int index,
                                  umber_command *out_cmd) {
    if (bg == NULL || index < 0 || index >= bg->count || out_cmd == NULL) {
        return 0;
    }
    umber_command c = bg->commands[index];
    if (bg->stripes == 0 || index == 0) {
        *out_cmd = c;
        return 1;
    }
    if (index < bg->stripes) {
        c.x -= pan.stripe_x;
    } else {
        c.x -= pan.tile_x;
        c.y -= pan.tile_y;
    }
    *out_cmd = c;
    return (c.x + c.w > 0.0f && c.x < bg->width && c.y + c.h > 0.0f && c.y < bg->height) ? 1 : 0;
}

umber_studio_backdrop_pan umber_studio_backdrop_scroll_phase(float pan_x, float pan_y) {
    return (umber_studio_backdrop_pan){
        .stripe_x = wrap_period((float)UMBER_STUDIO_STRIPE_PERIOD, pan_x),
        .tile_x = wrap_period((float)UMBER_STUDIO_TILE_X_PERIOD, pan_x * 1.35f),
        .tile_y = wrap_period((float)UMBER_STUDIO_TILE_Y_PERIOD, pan_y),
    };
}

void umber_studio_backdrop_bleed_fringe(uint8_t *rgba, int w, int h) {
    if (rgba == NULL || w <= 0 || h <= 0) {
        return;
    }
    size_t stride = (size_t)w * 4u;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t *px = rgba + (size_t)y * stride + (size_t)x * 4u;
            unsigned a = px[3];
            if (a == 0u) {
                continue;
            }
            if (a < 255u) {
                for (int c = 0; c < 3; c++) {
                    unsigned v = ((unsigned)px[c] * 255u + a / 2u) / a;
                    px[c] = (uint8_t)(v > 255u ? 255u : v);
                }
            }
            for (int ny = y > 0 ? y - 1 : 0; ny <= (y + 1 < h ? y + 1 : h - 1); ny++) {
                for (int nx = x > 0 ? x - 1 : 0; nx <= (x + 1 < w ? x + 1 : w - 1); nx++) {
                    uint8_t *nb = rgba + (size_t)ny * stride + (size_t)nx * 4u;
                    if (nb[3] == 0u) {
                        memcpy(nb, px, 3);
                    }
                }
            }
        }
    }
}

/* Resident texture helper emitting 1 static or 2 scrolling UMBER_IMAGE commands per frame. */
umber_studio_backdrop_cache *umber_studio_backdrop_cache_open(uint32_t static_ref, uint32_t stripes_ref,
                                                              uint32_t tiles_ref) {
    umber_studio_backdrop_cache *c = calloc(1, sizeof *c);
    if (c == NULL) {
        return NULL;
    }
    c->static_ref = static_ref;
    c->stripes_ref = stripes_ref;
    c->tiles_ref = tiles_ref;
    return c;
}

void umber_studio_backdrop_cache_close(umber_studio_backdrop_cache *cache, umber *g) {
    if (cache == NULL) {
        return;
    }
    if (g != NULL) {
        if (cache->static_ref != 0) {
            umber_image_drop(g, cache->static_ref);
        }
        if (cache->stripes_ref != 0) {
            umber_image_drop(g, cache->stripes_ref);
        }
        if (cache->tiles_ref != 0) {
            umber_image_drop(g, cache->tiles_ref);
        }
    }
    free(cache);
}

static int raster_upload_layer(umber *g, umber_backend *backend, const umber_studio_backdrop *bg, float scale, int w,
                               int h, int start, int end, uint32_t clear, uint32_t ref, int is_stripes, int is_tiles) {
    if (g == NULL || backend == NULL || ref == 0 || w < 1 || h < 1 || end < start) {
        return 0;
    }
    size_t bytes = (size_t)w * (size_t)h * 4u;
    uint8_t *pixels = malloc(bytes);
    umber_command *cmds = calloc((size_t)(end - start > 0 ? end - start : 1), sizeof *cmds);
    if (pixels == NULL || cmds == NULL) {
        free(pixels);
        free(cmds);
        return 0;
    }
    for (int i = start; i < end; i++) {
        cmds[i - start] = umber_studio_backdrop_scale_cmd(bg->commands[i], scale, 0.0f, 0.0f, 0);
        if (is_stripes) {
            cmds[i - start].h = 1.0f;
        }
    }
    char why[128] = "";
    umber_target *target = umber_offscreen_target(backend, w, h, why, sizeof why);
    int ok = 0;
    if (target != NULL) {
        umber_frame frame = {.commands = cmds, .count = (uint32_t)(end - start), .clear = clear};
        umber_record rec = {0};
        umber_target_capture(target);
        if (umber_draw(g, target, &frame, &rec) && umber_target_read(target, pixels, bytes)) {
            if (is_tiles) {
                umber_studio_backdrop_bleed_fringe(pixels, w, h);
            }
            ok = umber_image(g, ref, w, h, pixels);
        }
        umber_target_close(target);
    }
    free(cmds);
    free(pixels);
    return ok;
}

int umber_studio_backdrop_cache_emit(umber_studio_backdrop_cache *cache, umber *g, umber_backend *backend,
                                     umber_studio_backdrop *bg, umber_studio_backdrop_pan pan, float scale, float x,
                                     float y, uint16_t clip, umber_command *out_cmds, int out_cap) {
    if (bg == NULL || out_cmds == NULL || out_cap <= 0) {
        return 0;
    }
    float s = scale > 0.0f ? scale : 1.0f;
    int w = (int)ceilf(bg->width * s);
    int h = (int)ceilf(bg->height * s);
    if (cache != NULL && g != NULL && backend != NULL && w > 0 && h > 0) {
        if (!cache->valid || cache->revision != bg->revision || fabsf(cache->scale - s) > 1e-4f || cache->w != w ||
            cache->h != h) {
            cache->valid = 0;
            if (bg->stripes > 0 && cache->stripes_ref != 0 && cache->tiles_ref != 0) {
                int sw = w + (int)ceilf((float)UMBER_STUDIO_STRIPE_PERIOD * s);
                int tw = w + (int)ceilf((float)UMBER_STUDIO_TILE_X_PERIOD * s);
                int th = h + (int)ceilf((float)UMBER_STUDIO_TILE_Y_PERIOD * s);
                uint32_t clear0 = bg->count > 0 ? bg->commands[0].colour : st_rgba(22, 24, 30, 255);
                if (raster_upload_layer(g, backend, bg, s, sw, 1, 1, bg->stripes, clear0, cache->stripes_ref, 1, 0) &&
                    raster_upload_layer(g, backend, bg, s, tw, th, bg->stripes, bg->count, 0u, cache->tiles_ref, 0,
                                        1)) {
                    cache->valid = 1;
                    cache->is_scrolling = 1;
                    cache->stripes_w = sw;
                    cache->tiles_w = tw;
                    cache->tiles_h = th;
                }
            } else if (bg->stripes == 0 && cache->static_ref != 0) {
                if (raster_upload_layer(g, backend, bg, s, w, h, 0, bg->count, st_rgba(20, 22, 27, 255),
                                        cache->static_ref, 0, 0)) {
                    cache->valid = 1;
                    cache->is_scrolling = 0;
                }
            }
            if (cache->valid) {
                cache->revision = bg->revision;
                cache->scale = s;
                cache->w = w;
                cache->h = h;
            }
        }
        if (cache->valid && cache->is_scrolling && out_cap >= 2) {
            out_cmds[0] = (umber_command){
                .kind = UMBER_IMAGE,
                .clip = clip,
                .ref = cache->stripes_ref,
                .x = x - pan.stripe_x * s,
                .y = y,
                .w = (float)cache->stripes_w,
                .h = (float)h,
                .colour = 0xffffffffu,
            };
            out_cmds[1] = (umber_command){
                .kind = UMBER_IMAGE,
                .clip = clip,
                .ref = cache->tiles_ref,
                .x = x - pan.tile_x * s,
                .y = y - pan.tile_y * s,
                .w = (float)cache->tiles_w,
                .h = (float)cache->tiles_h,
                .colour = 0xffffffffu,
            };
            return 2;
        }
        if (cache->valid && !cache->is_scrolling) {
            out_cmds[0] = (umber_command){
                .kind = UMBER_IMAGE,
                .clip = clip,
                .ref = cache->static_ref,
                .x = x,
                .y = y,
                .w = (float)w,
                .h = (float)h,
                .colour = 0xffffffffu,
            };
            return 1;
        }
    }
    int emitted = 0;
    for (int i = 0; i < bg->count && emitted < out_cap; i++) {
        umber_command src;
        if (umber_studio_backdrop_visible(bg, pan, i, &src)) {
            out_cmds[emitted++] = umber_studio_backdrop_scale_cmd(src, s, x, y, clip);
        }
    }
    return emitted;
}

int umber_studio_isolate_format_telemetry(const umber_record *rec, const umber_diagnostics *diag,
                                          const char *glass_tier, int backdrop_cmds, int elem_cmds, char lines[][128],
                                          int max_lines) {
    if (lines == NULL || max_lines <= 0) {
        return 0;
    }
    int n = 0;
    const char *tier = glass_tier != NULL && glass_tier[0] != '\0' ? glass_tier : "full";
    snprintf(lines[n++], 128, "umber (%s glass) | %d cmds (%d bg + %d elem)", tier, backdrop_cmds + elem_cmds,
             backdrop_cmds, elem_cmds);
    if (rec != NULL && n < max_lines) {
        snprintf(lines[n++], 128, "Lenses: %u drawn, %u fallback | %u draws, %u pass breaks", rec->lenses,
                 rec->lens_fallbacks, rec->draws, rec->pass_breaks);
    }
    if (rec != NULL && n < max_lines) {
        uint64_t cpu_ns = 0;
        for (int s = 0; s < UMBER_SPAN_WAIT; s++) {
            cpu_ns += rec->cpu_ns[s];
        }
        uint64_t lens_ns = 0;
        for (uint32_t k = 0; k < rec->pass_count; k++) {
            if (strncmp(rec->passes[k].name, "lens", 4) == 0) {
                lens_ns += rec->passes[k].gpu_ns;
            }
        }
        snprintf(lines[n++], 128, "CPU %.2f ms | GPU %.2f ms (lens %.2f ms) | %u inst", (double)cpu_ns / 1e6,
                 (double)rec->gpu_ns / 1e6, (double)lens_ns / 1e6, rec->instances);
    }
    if (diag != NULL && n < max_lines) {
        snprintf(lines[n++], 128, "Opt %u->%u inst | batch %.2f ms | atlas %llu texels",
                 diag->instances_before_optimization, diag->instances_after_optimization, (double)diag->batch_ns / 1e6,
                 (unsigned long long)diag->atlas_dirty_texels);
    }
    return n;
}
