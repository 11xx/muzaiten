#include "now_canvas.h"
#include <umber/cpu.h>
#include <umber/studio.h>

#if !defined(MUZAITEN_UMBER_DEV_TOOLS) || MUZAITEN_UMBER_DEV_TOOLS
#include "studio_bridge.h"
#else
enum { MZT_STUDIO_UI_FAMILY = 0, MZT_STUDIO_MONO_FAMILY = 1 };
#endif

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct drawing {
    int w, h;
    umber_command *commands;
    int32_t *clips;
    char *text;
    uint64_t images;
    uint32_t count, base_count;
    uint16_t clip_count;
    size_t used, command_cap, clip_cap, text_cap;
} drawing;

struct mzt_now_canvas {
    umber_cpu *cpu;
    umber_studio_canvas_ops ops;
    drawing pending, rendered;
    uint8_t *pixels, *base;
    uint64_t revision, images;
    uint16_t clip;
    bool recording, has_ui, has_mono;
};

static void *reserve(void *data, size_t *capacity, size_t need, size_t stride) {
    if (need <= *capacity) {
        return data;
    }
    size_t cap = *capacity ? *capacity : 32;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            return NULL;
        }
        cap *= 2;
    }
    void *next = cap <= SIZE_MAX / stride ? realloc(data, cap * stride) : NULL;
    if (next) {
        *capacity = cap;
    }
    return next;
}

static void clip(void *user, const int32_t *rect) {
    mzt_now_canvas *c = user;
    drawing *d = &c->pending;
    if (!c->recording || !rect) {
        c->clip = 0;
        return;
    }
    if (d->clip_count == UINT16_MAX) {
        c->recording = false;
        return;
    }
    int32_t *p = reserve(d->clips, &d->clip_cap, d->clip_count + 1u, 4 * sizeof *p);
    if (!p) {
        c->recording = false;
        return;
    }
    d->clips = p;
    memcpy(p + 4u * d->clip_count, rect, 4 * sizeof *p);
    c->clip = ++d->clip_count;
}

static umber_command *command(mzt_now_canvas *c, uint16_t kind, float x, float y, float w, float h,
                              float radius, uint32_t rgba) {
    if (!c->recording || w <= 0 || h <= 0) {
        return NULL;
    }
    drawing *d = &c->pending;
    if (d->count == UINT32_MAX) {
        c->recording = false;
        return NULL;
    }
    umber_command *p = reserve(d->commands, &d->command_cap, d->count + 1u, sizeof *p);
    if (!p) {
        c->recording = false;
        return NULL;
    }
    d->commands = p;
    umber_command *cmd = &p[d->count++];
    memset(cmd, 0, sizeof *cmd);
    cmd->kind = kind;
    cmd->clip = c->clip;
    cmd->x = floorf(x + .5f);
    cmd->y = floorf(y + .5f);
    cmd->w = floorf(x + w + .5f) - cmd->x;
    cmd->h = floorf(y + h + .5f) - cmd->y;
    for (int i = 0; i < 4; i++) {
        cmd->radii[i] = radius;
    }
    cmd->colour = rgba;
    return cmd;
}

static void fill(void *user, float x, float y, float w, float h, float radius, uint32_t rgba) {
    command(user, UMBER_FILL, x, y, w, h, radius, rgba);
}

static void border(void *user, float x, float y, float w, float h, float band, float radius, uint32_t rgba) {
    umber_command *cmd = command(user, UMBER_BORDER, x, y, w, h, radius, rgba);
    if (cmd) {
        cmd->p[0] = band;
    }
}

static void shadow(void *user, float x, float y, float w, float h, float radius, float blur, uint32_t rgba) {
    umber_command *cmd = command(user, UMBER_SHADOW, x, y, w, h, radius, rgba);
    if (cmd) {
        cmd->p[0] = blur;
    }
}

static void gradient(void *user, float x, float y, float w, float h, float radius,
                     uint32_t from, uint32_t to, float angle) {
    umber_command *cmd = command(user, UMBER_GRADIENT, x, y, w, h, radius, from);
    if (cmd) {
        cmd->colour2 = to;
        cmd->p[0] = angle;
    }
}

static void text(mzt_now_canvas *c, float x, float y, float h, float size, int weight, uint32_t rgba,
                 const char *utf8, uint32_t len, uint32_t family) {
    if (!len || size <= 0) {
        return;
    }
    drawing *d = &c->pending;
    /* Quarter-pixel text uses the explicit clip and the vertical line box. */
    umber_command *cmd = command(c, UMBER_TEXT, x, y, (float)d->w, h, 0, rgba);
    if (!cmd) {
        return;
    }
    bool mono = family == MZT_STUDIO_MONO_FAMILY;
    if (!utf8 || len > INT_MAX || len > SIZE_MAX - d->used || !(mono ? c->has_mono : c->has_ui)) {
        c->recording = false;
        return;
    }
    char *p = reserve(d->text, &d->text_cap, d->used + len, 1);
    if (!p) {
        c->recording = false;
        return;
    }
    d->text = p;
    memcpy(p + d->used, utf8, len);
    d->used += len;
    cmd->length = len;
    cmd->ref = family;
    cmd->p[0] = size;
    cmd->p[1] = (float)weight;
    cmd->p[2] = mono ? 1.f : 0.f;
}

static void text_ui(void *user, float x, float y, float h, float size, int weight, uint32_t rgba,
                    const char *utf8, uint32_t len) {
    text(user, x, y, h, size, weight, rgba, utf8, len, MZT_STUDIO_UI_FAMILY);
}

static void text_mono(void *user, float x, float y, float h, float size, int weight, uint32_t rgba,
                      const char *utf8, uint32_t len) {
    text(user, x, y, h, size, weight, rgba, utf8, len, MZT_STUDIO_MONO_FAMILY);
}

static void image(void *user, float x, float y, float w, float h, uint32_t ref, uint32_t tint) {
    umber_command *cmd = command(user, UMBER_IMAGE, x, y, w, h, fminf(w, h) * .05f, tint);
    if (cmd) {
        cmd->ref = ref;
    }
}

bool mzt_now_canvas_upload(const umber_studio_canvas_ops *ops, uint32_t slot, int w, int h, const uint8_t *rgba) {
    if (!ops || ops->image != image || !slot || slot > MZT_NOW_CANVAS_THUMBNAILS) {
        return false;
    }
    mzt_now_canvas *c = ops->user;
    if (!c->recording || !umber_cpu_set_image(c->cpu, slot, w, h, rgba)) {
        return false;
    }
    ++c->images;
    return true;
}

float mzt_now_canvas_measure(const umber_studio_canvas_ops *ops, const char *utf8, float size, int weight) {
    size_t len = strlen(utf8);
    if (ops->text_ui != text_ui || len > INT_MAX) {
        return (float)len * size * .56f;
    }
    mzt_now_canvas *c = ops->user;
    umber_text_caret_rect caret;
    return umber_cpu_text_caret(c->cpu, utf8, (uint32_t)len, size, weight, MZT_STUDIO_UI_FAMILY, (uint32_t)len, &caret)
               ? caret.x
               : 0;
}

mzt_now_canvas *mzt_now_canvas_create(const struct umber_face *faces, size_t count) {
    if (count > UMBER_MAX_FACES) {
        return NULL;
    }
    mzt_now_canvas *c = calloc(1, sizeof *c);
    if (!c) {
        return NULL;
    }
    c->cpu = umber_cpu_open(faces, (int)count, NULL, 0);
    if (!c->cpu) {
        free(c);
        return NULL;
    }
    umber_cpu_set_text_quarter(c->cpu, true);
    /* Umber can open even if every supplied face fails to load. */
    umber_text_caret_rect caret;
    c->has_ui = umber_cpu_text_caret(c->cpu, NULL, 0, 14, 400, MZT_STUDIO_UI_FAMILY, 0, &caret);
    c->has_mono = umber_cpu_text_caret(c->cpu, NULL, 0, 14, 400, MZT_STUDIO_MONO_FAMILY, 0, &caret);
    c->ops = (umber_studio_canvas_ops){
        .user = c,
        .clip = clip,
        .fill = fill,
        .border = border,
        .shadow = shadow,
        .gradient = gradient,
        .text_ui = text_ui,
        .text_mono = text_mono,
        .image = image,
    };
    return c;
}

static void release(drawing *d) {
    free(d->commands);
    free(d->clips);
    free(d->text);
}

void mzt_now_canvas_destroy(mzt_now_canvas *c) {
    if (c) {
        umber_cpu_close(c->cpu);
        release(&c->pending);
        release(&c->rendered);
        free(c->pixels);
        free(c->base);
        free(c);
    }
}

const umber_studio_canvas_ops *mzt_now_canvas_begin(mzt_now_canvas *c, int w, int h) {
    if (!c) {
        return NULL;
    }
    /* Match Glasswave's maximum texture dimensions. */
    c->recording = w > 0 && h > 0 && w <= 16384 && h <= 16384;
    if (!c->recording) {
        return NULL;
    }
    c->clip = 0;
    c->pending.w = w;
    c->pending.h = h;
    c->pending.count = 0;
    c->pending.base_count = 0;
    c->pending.clip_count = 0;
    c->pending.used = 0;
    return &c->ops;
}

void mzt_now_canvas_highlights(const umber_studio_canvas_ops *ops) {
    if (ops && ops->image == image) {
        mzt_now_canvas *c = ops->user;
        drawing *d = &c->pending;
        if (c->recording && d->w * d->h <= 4096 * 2160) {
            d->base_count = d->count;
        }
    }
}

static bool same_base(const drawing *a, const drawing *b) {
    return a->images == b->images && a->w == b->w && a->h == b->h && a->base_count == b->base_count &&
           a->clip_count == b->clip_count && a->used == b->used && (!a->used || !memcmp(a->text, b->text, a->used)) &&
           (!a->clip_count || !memcmp(a->clips, b->clips, 4u * a->clip_count * sizeof *a->clips)) &&
           (!a->base_count || !memcmp(a->commands, b->commands, a->base_count * sizeof *a->commands));
}

static void composite(uint8_t *pixels, const uint8_t *base, size_t bytes) {
    for (size_t i = 0; i < bytes; i += 4) {
        unsigned inv = 255u - pixels[i + 3];
        if (inv == 255) {
            memcpy(pixels + i, base + i, 4);
        } else if (inv) {
            for (size_t j = i; j < i + 4; ++j) {
                unsigned c = pixels[j] + (base[j] * inv + 127u) / 255u;
                pixels[j] = (uint8_t)(c > 255 ? 255 : c);
            }
        }
    }
}

static bool raster(mzt_now_canvas *c, umber_frame frame, bool reuse) {
    const drawing *d = &c->pending;
    size_t bytes = (size_t)d->w * (size_t)d->h * 4;
    if (!d->base_count) {
        free(c->base);
        c->base = NULL;
        return umber_cpu_draw(c->cpu, &frame, c->pixels, d->w, d->h);
    }
    if (!reuse || !c->base) {
        uint8_t *base = realloc(c->base, bytes);
        if (!base) {
            free(c->base);
            c->base = NULL;
            return umber_cpu_draw(c->cpu, &frame, c->pixels, d->w, d->h);
        }
        c->base = base;
        umber_frame background = frame;
        background.count = d->base_count;
        if (!umber_cpu_draw(c->cpu, &background, base, d->w, d->h)) {
            return false;
        }
    }
    frame.commands += d->base_count;
    frame.count -= d->base_count;
    if (!umber_cpu_draw(c->cpu, &frame, c->pixels, d->w, d->h)) {
        return false;
    }
    composite(c->pixels, c->base, bytes);
    return true;
}

const uint8_t *mzt_now_canvas_finish(mzt_now_canvas *c) {
    if (!c || !c->recording) {
        return NULL;
    }
    c->recording = false;
    drawing *d = &c->pending;
    d->images = c->images;
    bool reuse = same_base(d, &c->rendered);
    size_t tail = d->count - d->base_count;
    if (reuse && d->count == c->rendered.count &&
        (!tail ||
         !memcmp(d->commands + d->base_count, c->rendered.commands + d->base_count, tail * sizeof *d->commands))) {
        return c->pixels;
    }
    if (d->w != c->rendered.w || d->h != c->rendered.h) {
        uint8_t *p = realloc(c->pixels, (size_t)d->w * (size_t)d->h * 4);
        if (!p) {
            return NULL;
        }
        c->pixels = p;
    }
    /* Bind packed text only during rasterization, keeping pointers out of cache comparisons. */
    size_t offset = 0;
    for (uint32_t i = 0; i < d->count; i++) {
        if (d->commands[i].length) {
            d->commands[i].text = d->text + offset;
            offset += d->commands[i].length;
        }
    }
    /* Source-over onto transparent black accumulates premultiplied channels. */
    umber_frame frame = {
        .commands = d->commands,
        .count = d->count,
        .clips = d->clips,
        .clip_count = d->clip_count,
        .clear = 0,
    };
    if (!raster(c, frame, reuse)) {
        c->rendered.w = 0;
        return NULL;
    }
    for (uint32_t i = 0; i < d->count; i++) {
        d->commands[i].text = NULL;
    }
    drawing old = c->rendered;
    c->rendered = *d;
    *d = old;
    c->revision++;
    return c->pixels;
}

uint64_t mzt_now_canvas_revision(const mzt_now_canvas *c) {
    return c ? c->revision : 0;
}
