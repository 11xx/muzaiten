#include "glasswave.h"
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
    capture(v);
    return changed;
}
static bool software_draw(gw_view *v, int w, int h, const gw_uniforms *scene, uint8_t *out) {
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
    if (!gw_software(w, h, scene, gw_labels_pixels(v->labels), gw_art_pixels(v->art), out)) {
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
    double step = now - v->stamp;
    if (!v->initialized || v->epoch != f->epoch || step < 0 || step > .5 || fabs(f->elapsed - v->elapsed) > step + .5) {
        step = 0;
        gw_viscous_reset(&v->spring);
    }
    v->initialized = true;
    v->stamp = now;
    v->epoch = f->epoch;
    v->elapsed = f->elapsed;
    if (!v->reduced && v->style == GW_GLASS) {
        gw_viscous_step(&v->spring, step, (f->playing && f->connected) ? f->bands : NULL);
    }
    gw_uniforms u;
    gw_uniforms_build(&u, &v->layout, f, &v->input, v->style, v->reduced, now, &v->spring);
    if (!gw_labels_draw(v->labels, &v->layout, f, &v->input, v->style, v->reduced) || !gw_art_update(v->art, f)) {
        return SDL_SetError("Could not prepare Glasswave labels or artwork");
    }
    if (v->gpu) {
        if (gw_gpu_draw_region(v->gpu, w, h, &u, gw_labels_pixels(v->labels), gw_labels_revision(v->labels),
                               gw_art_pixels(v->art), gw_art_revision(v->art), out, gw_labels_dirty(v->labels))) {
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
    return software_draw(v, w, h, &u, out);
}
