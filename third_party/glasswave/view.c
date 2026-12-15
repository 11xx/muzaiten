#include "tuning.h"
#include <string.h>
#include "art.h"
#include "labels.h"
#include "profile.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

struct gw_view {
    SDL_Window *window;
    gw_gpu *gpu;
    gw_art *art;
    gw_labels *labels;
    gw_input input;
    gw_style style;
    bool reduced, initialized, captured;
    gw_layout layout;
    gw_viscous spring;
    uint64_t epoch;
    double elapsed, stamp;
    SDL_Renderer *renderer;
    SDL_Texture *stream;
    uint8_t *soft;
    int w, h;
    gw_uniforms last;
    gw_material material;
    bool valid, frozen, overlay_visible, hit, arranging;
    void (*decorate)(void *user, int width, int height);
    void *user;
    double clock;
    float hover, press, push, impulse;
    uint64_t cards[GW_NEXT];
    const uint8_t *overlay;
    int ow, oh;
    uint8_t *combined;
    size_t capacity;
    uint64_t upload, last_label, last_overlay, next_overlay;
};
static void capture(gw_view *v) {
    bool active = v->input.held >= 0;
    if (!v->window || v->captured == active) {
        return;
    }
    if (SDL_CaptureMouse(active) || !active) {
        v->captured = active;
    }
}

void gw_close(gw_view *v) {
    if (!v) {
        return;
    }
    if (v->captured) {
        SDL_CaptureMouse(false);
    }
    gw_art_close(v->art);
    gw_labels_close(v->labels);
    gw_gpu_close(v->gpu);
    if (v->stream) {
        SDL_DestroyTexture(v->stream);
    }
    if (v->renderer) {
        SDL_DestroyRenderer(v->renderer);
    }
    free(v->combined);
    free(v->soft);
    free(v);
}

static bool fallback(gw_view *v) {
    if (!v->window) {
        return true;
    }
    v->renderer = SDL_CreateRenderer(v->window, NULL);
    if (v->renderer) {
        SDL_SetRenderVSync(v->renderer, 1);
    }
    return v->renderer != NULL;
}

static gw_view *create(SDL_Window *win, gw_style style, bool reduced, bool software, const gw_host *host) {
    gw_view *v = calloc(1, sizeof *v);
    if (!v) {
        return NULL;
    }
    v->window = win;
    if (host) {
        v->decorate = host->decorate;
        v->user = host->user;
    }
    v->material = GW_DEFAULT_MATERIAL;
    v->impulse = 100;
    gw_input_reset(&v->input);
    gw_select(v, style, reduced);
    v->labels = host ? gw_labels_with_fonts(host->faces, host->face_count) : gw_labels_open();
    v->art = gw_art_open(!win);
    if (!v->labels || !v->art) {
        gw_close(v);
        return NULL;
    }
    if (!software) {
        v->gpu = gw_gpu_open_on(win, host ? host->device : NULL);
        if (!v->gpu) {
            fprintf(stderr, "Glasswave Vulkan unavailable: %s\n", SDL_GetError());
        }
    }
    if (!v->gpu && !fallback(v)) {
        gw_close(v);
        return NULL;
    }
    return v;
}
gw_view *gw_open(SDL_Window *win, gw_style style, bool reduced, bool software) {
    return create(win, style, reduced, software, NULL);
}
gw_view *gw_open_on(SDL_Window *win, gw_style style, bool reduced, const gw_host *host) {
    return create(win, style, reduced, !host || !host->device, host);
}
const char *gw_driver(const gw_view *v) {
    return v->gpu ? "vulkan" : "cpu";
}
gw_style gw_current_style(const gw_view *v) {
    return v->style;
}
bool gw_reduced(const gw_view *v) {
    return v->reduced;
}
bool gw_art_waiting(const gw_view *v) {
    return v && gw_art_pending(v->art);
}
const gw_layout *gw_controls(const gw_view *v) {
    return &v->layout;
}
const gw_input *gw_selection(const gw_view *v) {
    return &v->input;
}

void gw_select(gw_view *v, gw_style style, bool reduced) {
    if (style != GW_GLASS && style != GW_SLEEVE) {
        return;
    }
    if (v->style != style || v->reduced != reduced) {
        v->style = style;
        v->reduced = reduced;
        gw_viscous_reset(&v->spring);
        if (v->input.held >= 0) {
            gw_input_reset(&v->input);
            capture(v);
        }
    }
}
bool gw_event(gw_view *v, const gw_frame *f, const SDL_Event *e, gw_intent *out) {
    float sx = 1, sy = 1;
    if (v->window) {
        int w = 0, h = 0;
        if (SDL_GetWindowSize(v->window, &w, &h) && w > 0 && h > 0) {
            sx = v->layout.width / w;
            sy = v->layout.height / h;
        }
    }
    bool changed = gw_input_event(&v->input, &v->layout, f, e, sx, sy, out);
    if ((v->input.held >= 0 && v->input.held_action == GW_TOGGLE && e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) ||
        (out && out->action == GW_TOGGLE && e->type == SDL_EVENT_KEY_DOWN)) {
        v->hit = true;
    }
    capture(v);
    return changed;
}
void gw_cancel_input(gw_view *v) {
    gw_input_reset(&v->input);
    capture(v);
    v->hover = v->press = v->push = 0;
    v->hit = false;
    v->impulse = 100;
}
void gw_tune(gw_view *v, const gw_material *m, bool frozen) {
    v->material = m ? *m : GW_DEFAULT_MATERIAL;
    v->frozen = frozen;
}
void gw_overlay(gw_view *v, const uint8_t *rgba, int w, int h, uint64_t revision) {
    v->overlay = rgba;
    v->ow = w;
    v->oh = h;
    v->next_overlay = revision;
}
static const uint8_t *compose(gw_view *v, int w, int h, const SDL_Rect **dirty) {
    const uint8_t *base = gw_labels_pixels(v->labels);
    const uint8_t *ui = v->overlay;
    v->overlay = NULL;
    uint64_t label = gw_labels_revision(v->labels);
    bool active = ui && v->ow == w && v->oh == h;
    bool changed = v->overlay_visible != active || (active && v->last_overlay != v->next_overlay);
    *dirty = changed || active ? NULL : gw_labels_dirty(v->labels);
    if (changed || v->last_label != label) {
        if (active) {
            size_t count = (size_t)w * h * 4;
            if (v->capacity < count) {
                uint8_t *image = realloc(v->combined, count);
                if (!image) {
                    return NULL;
                }
                v->combined = image;
                v->capacity = count;
            }
            memcpy(v->combined, base, count);
            for (size_t i = 0; i < count; i += 4) {
                unsigned inv = 255 - ui[i + 3];
                if (inv == 255) {
                    continue;
                }
                for (int j = 0; j < 4; ++j) {
                    unsigned c = ui[i + j] + (base[i + j] * inv + 127) / 255;
                    v->combined[i + j] = (uint8_t)(c > 255 ? 255 : c);
                }
            }
        }
        v->overlay_visible = active;
        v->last_overlay = v->next_overlay;
        v->last_label = label;
        ++v->upload;
    }
    return active ? v->combined : base;
}

bool gw_capture(gw_view *v, uint8_t *rgba, int w, int h) {
    if (!v || !rgba || !v->valid || v->layout.width != w || v->layout.height != h) {
        return false;
    }
    const uint8_t *base = gw_labels_pixels(v->labels), *art = gw_art_pixels(v->art);
    return v->gpu ? gw_gpu_capture(v->gpu, w, h, &v->last, base, art, rgba)
                  : gw_software(w, h, &v->last, base, art, rgba);
}

static float ease(float value, float target, double step, float rate) {
    return target + (value - target) * (float)exp(-rate * step);
}
static void gestures(gw_view *v, gw_uniforms *u, double dt) {
    const gw_layout *l = &v->layout;
    const gw_input *i = &v->input;
    const gw_control *hot =
        i->hover >= 0 && i->hover < l->n && l->control[i->hover].enabled ? &l->control[i->hover] : NULL;
    const gw_control *held = i->held >= 0 && i->held < l->n ? &l->control[i->held] : NULL;
    if (v->hit) {
        v->impulse = 0;
        v->push = .68f;
        v->hit = false;
    }
    if (!v->frozen) {
        v->impulse = fminf(100.f, v->impulse + (float)dt);
    }
    float target = held && held->action == GW_TOGGLE;
    v->hover = v->reduced ? !!hot : ease(v->hover, !!hot, dt, 24);
    v->press = v->reduced ? !!held : ease(v->press, !!held, dt, 35);
    v->push = v->reduced ? target : ease(v->push, target, dt, target ? 46 : 15);
    u->params[GW_POINTER][0] = i->x;
    u->params[GW_POINTER][1] = i->y;
    u->params[GW_POINTER][2] = hot ? hot->action : GW_NONE;
    u->params[GW_POINTER][3] = held ? held->action : GW_NONE;
    u->params[GW_CONTACT][0] = v->hover;
    u->params[GW_CONTACT][1] = v->press;
    u->params[GW_CONTACT][2] = v->push;
    u->params[GW_CONTACT][3] = v->reduced ? 100 : v->impulse;
    u->params[GW_SLOTS][0] = hot ? hot->slot : -1;
    u->params[GW_SLOTS][1] = held ? held->slot : -1;
}
// Authored sites remain stable across resizes. A repeated card follows its
// occurrence through reordering and disappears when that occurrence leaves.
static uint64_t card_id(const char *key) {
    uint64_t id = 14695981039346656037ULL;
    while (*key) {
        id = (id ^ (uint8_t)*key++) * 1099511628211ULL;
    }
    return id | (1ULL << 63);
}
static bool locate(const gw_view *v, uint64_t id, float x, float y, gw_target *out) {
    if (!v || !out || (!v->valid && !v->arranging)) {
        return false;
    }
    const gw_layout *l = &v->layout;
    gw_target list[GW_MAX_CONTROLS + 8];
    int n = 0;
    if (v->style == GW_GLASS) {
        float r = l->radius;
        float lx = v->last.params[GW_LENS][0];
        if (id || hypotf(x - lx, y - l->line) <= r) {
            list[n++] = (gw_target){100, GW_CRYSTAL, {lx - r, l->line - r, r * 2, r * 2}, "Seek crystal"};
        }
    }
    for (int j = 0; j < l->n; j++) {
        const gw_control *c = l->control + j;
        if (c->action == GW_SEEK && v->style == GW_GLASS) {
            continue;
        }
        gw_target t = {(uint64_t)c->action, GW_BUTTON, c->rect, ""};
        const char *label = c->name;
        if (c->action == GW_PLAY) {
            t.id = v->cards[c->slot - 1];
            if (!t.id) {
                continue;
            }
            t.kind = GW_COVER;
            label = "Queue sleeve";
        } else if (c->action == GW_TOGGLE) {
            t.kind = GW_ORB;
            label = "Play orb";
        } else if (c->action == GW_VOLUME) {
            t.kind = GW_BEAD;
            label = "Volume bead";
        }
        SDL_strlcpy(t.label, label, sizeof t.label);
        list[n++] = t;
    }
    list[n++] = (gw_target){101, GW_COVER, l->artwork, "Current sleeve"};
    list[n++] = (gw_target){102, GW_LABEL, l->hero, "Title"};
    list[n++] = (gw_target){103, GW_LABEL, l->byline, "Byline"};
    if (v->style == GW_GLASS) {
        float ground = l->track.y - .185f * l->wave.h;
        list[n++] = (gw_target){104, GW_WATER, {0, ground, l->width, l->footer.y - ground}, "Water"};
        list[n++] = (gw_target){105, GW_WAVE, l->wave, "Glass fins"};
    }
    list[n++] = (gw_target){106, GW_BACKGROUND, {0, 0, l->width, l->height}, "Backdrop"};
    for (int j = 0; j < n; j++) {
        gw_box b = list[j].box;
        if (id ? list[j].id == id : (x >= b.x && y >= b.y && x < b.x + b.w && y < b.y + b.h)) {
            *out = list[j];
            return true;
        }
    }
    return false;
}
bool gw_pick(const gw_view *v, float x, float y, gw_target *out) {
    return locate(v, 0, x, y, out);
}
bool gw_resolve(const gw_view *v, uint64_t id, gw_target *out) {
    return id && locate(v, id, 0, 0, out);
}

static bool software_draw(const uint8_t *pixels, gw_view *v, int w, int h, const gw_uniforms *scene, uint8_t *out) {
    if (!out && (v->w != w || v->h != h)) {
        uint8_t *soft = realloc(v->soft, (size_t)w * h * 4);
        if (!soft) {
            return false;
        }
        v->soft = soft;
        if (v->stream) {
            SDL_DestroyTexture(v->stream);
        }
        v->stream = NULL;
        v->w = w;
        v->h = h;
    }
    if (!out) {
        out = v->soft;
    }
    if (!gw_software(w, h, scene, pixels, gw_art_pixels(v->art), out)) {
        return false;
    }
    if (!v->window) {
        return true;
    }
    if (!v->stream) {
        v->stream = SDL_CreateTexture(v->renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!v->stream) {
            return false;
        }
    }
    return SDL_UpdateTexture(v->stream, NULL, out, w * 4) && SDL_RenderTexture(v->renderer, v->stream, NULL, NULL) &&
           SDL_RenderPresent(v->renderer);
}
bool gw_draw(gw_view *v, const gw_frame *f, int w, int h, double now, uint8_t *out) {
    if (!v || !f || f->count < 0 || f->count > GW_TRACKS || w < 1 || h < 1 || w > 16384 || h > 16384 ||
        !isfinite(now) || (v->window && out)) {
        return SDL_SetError("Invalid Glasswave frame");
    }
    gw_layout_build(&v->layout, f, w, h, v->style, v->reduced);
    gw_input_validate(&v->input, &v->layout, f);
    capture(v);
    v->valid = false;
    double step = now - v->stamp;
    double dt = v->initialized ? fmax(0., step) : 0.;
    if (!v->initialized) {
        v->clock = now * v->material.motion;
    } else if (!v->frozen) {
        v->clock += dt * v->material.motion;
    }
    if (!v->initialized || v->epoch != f->epoch || step < 0 || step > .5 || fabs(f->elapsed - v->elapsed) > step + .5) {
        step = 0;
        gw_viscous_reset(&v->spring);
    }
    v->initialized = true;
    v->stamp = now;
    v->epoch = f->epoch;
    v->elapsed = f->elapsed;
    if (!v->frozen && !v->reduced && v->style == GW_GLASS) {
        gw_viscous_step(&v->spring, step, (f->playing && f->connected) ? f->bands : NULL);
    }
    gw_uniforms u;
    gw_uniforms_tuned(&u, &v->layout, f, &v->input, v->style, v->reduced, v->clock, &v->spring, &v->material);
    gestures(v, &u, dt);
    if (!gw_labels_draw(v->labels, &v->layout, f, &v->input, v->style, v->reduced) || !gw_art_update(v->art, f)) {
        return SDL_SetError("Could not prepare Glasswave labels or artwork");
    }
    v->last = u;
    for (int j = 0; j < v->layout.visible; j++) {
        const char *id = f->tracks[j + 1].id;
        v->cards[j] = *id ? card_id(id) : 0;
    }
    if (v->decorate) {
        v->arranging = true;
        v->decorate(v->user, w, h);
        v->arranging = false;
    }
    const SDL_Rect *dirty;
    const uint8_t *pixels = compose(v, w, h, &dirty);
    if (!pixels) {
        return false;
    }
    if (v->gpu) {
        if (gw_gpu_draw_region(v->gpu, w, h, &u, pixels, v->upload, gw_art_pixels(v->art), gw_art_revision(v->art), out,
                               dirty)) {
            v->valid = true;
            return true;
        }
        if (!v->window) {
            return false;
        }
        fprintf(stderr, "Glasswave presentation failed, switching to CPU: %s\n", SDL_GetError());
        gw_gpu_close(v->gpu);
        v->gpu = NULL;
        if (!fallback(v)) {
            return false;
        }
    }
    v->valid = software_draw(pixels, v, w, h, &u, out);
    return v->valid;
}
