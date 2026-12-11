/* Optional header-only SDL3 adapter for libumber_studio: VSync-off pop-out OS window,
 * SDL_Renderer canvas fallback, bounded motion coalescer, and semantic cursor helpers. */
#ifndef UMBER_STUDIO_SDL_H
#define UMBER_STUDIO_SDL_H

#include "studio.h"
#include "studio_thumb.h"

#include <SDL3/SDL.h>
#include <math.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*umber_studio_sdl_text_fn)(void *user, SDL_Renderer *renderer, float x, float y, float h, float size,
                                         int weight, uint32_t rgba, const char *utf8, uint32_t len, int is_mono);

typedef struct umber_studio_sdl_canvas {
    SDL_Renderer *renderer;
    SDL_PropertiesID renderer_id;
    SDL_Texture *thumb_texture;
    uint32_t thumb_ref;
    uint64_t thumb_rev;
    umber_studio_sdl_text_fn text_fn;
    void *text_user;
} umber_studio_sdl_canvas;

typedef struct umber_studio_sdl_popout {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_WindowID window_id;
    int width;
    int height;
    int hidden;
    umber_studio_sdl_canvas canvas;
} umber_studio_sdl_popout;

typedef struct umber_studio_sdl_cursors {
    SDL_Cursor *handles[6];
    int active;
} umber_studio_sdl_cursors;

static inline void umber_studio_sdl_clip_cb(void *user, const int32_t *rect) {
    umber_studio_sdl_canvas *c = (umber_studio_sdl_canvas *)user;
    if (c == NULL || c->renderer == NULL) {
        return;
    }
    if (rect == NULL) {
        SDL_SetRenderClipRect(c->renderer, NULL);
        return;
    }
    SDL_Rect r = {rect[0], rect[1], rect[2] > 0 ? rect[2] : 0, rect[3] > 0 ? rect[3] : 0};
    SDL_SetRenderClipRect(c->renderer, &r);
}

static inline void umber_studio_sdl_fill_cb(void *user, float x, float y, float w, float h, float radius,
                                            uint32_t rgba) {
    umber_studio_sdl_canvas *c = (umber_studio_sdl_canvas *)user;
    (void)radius;
    if (c == NULL || c->renderer == NULL || w <= 0.0f || h <= 0.0f) {
        return;
    }
    SDL_SetRenderDrawColor(c->renderer, (Uint8)(rgba & 0xffu), (Uint8)((rgba >> 8) & 0xffu),
                           (Uint8)((rgba >> 16) & 0xffu), (Uint8)((rgba >> 24) & 0xffu));
    SDL_FRect f = {x, y, w, h};
    SDL_RenderFillRect(c->renderer, &f);
}

static inline void umber_studio_sdl_border_cb(void *user, float x, float y, float w, float h, float band, float radius,
                                              uint32_t rgba) {
    umber_studio_sdl_canvas *c = (umber_studio_sdl_canvas *)user;
    (void)radius;
    if (c == NULL || c->renderer == NULL || w <= 0.0f || h <= 0.0f) {
        return;
    }
    SDL_SetRenderDrawColor(c->renderer, (Uint8)(rgba & 0xffu), (Uint8)((rgba >> 8) & 0xffu),
                           (Uint8)((rgba >> 16) & 0xffu), (Uint8)((rgba >> 24) & 0xffu));
    int n = band >= 1.0f ? (int)lroundf(band) : 1;
    for (int i = 0; i < n; i++) {
        SDL_FRect f = {x + (float)i, y + (float)i, w - 2.0f * (float)i, h - 2.0f * (float)i};
        if (f.w <= 0.0f || f.h <= 0.0f) {
            break;
        }
        SDL_RenderRect(c->renderer, &f);
    }
}

static inline void umber_studio_sdl_shadow_cb(void *user, float x, float y, float w, float h, float radius, float blur,
                                              uint32_t rgba) {
    (void)user;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    (void)radius;
    (void)blur;
    (void)rgba;
}

static inline void umber_studio_sdl_gradient_cb(void *user, float x, float y, float w, float h, float radius,
                                                uint32_t from, uint32_t to, float angle) {
    umber_studio_sdl_canvas *c = (umber_studio_sdl_canvas *)user;
    (void)radius;
    if (c == NULL || c->renderer == NULL || w <= 0.0f || h <= 0.0f) {
        return;
    }
    SDL_FColor c0 = {(float)(from & 0xffu) / 255.0f, (float)((from >> 8) & 0xffu) / 255.0f,
                     (float)((from >> 16) & 0xffu) / 255.0f, (float)((from >> 24) & 0xffu) / 255.0f};
    SDL_FColor c1 = {(float)(to & 0xffu) / 255.0f, (float)((to >> 8) & 0xffu) / 255.0f,
                     (float)((to >> 16) & 0xffu) / 255.0f, (float)((to >> 24) & 0xffu) / 255.0f};
    int vertical = angle >= 45.0f && angle < 135.0f;
    SDL_Vertex v[4] = {
        {.position = {x, y}, .color = c0},
        {.position = {x + w, y}, .color = vertical ? c0 : c1},
        {.position = {x + w, y + h}, .color = c1},
        {.position = {x, y + h}, .color = vertical ? c1 : c0},
    };
    int idx[6] = {0, 1, 2, 0, 2, 3};
    SDL_RenderGeometry(c->renderer, NULL, v, 4, idx, 6);
}

static inline void umber_studio_sdl_text_impl(void *user, float x, float y, float h, float size, int weight,
                                              uint32_t rgba, const char *utf8, uint32_t len, int is_mono) {
    umber_studio_sdl_canvas *c = (umber_studio_sdl_canvas *)user;
    if (c == NULL || c->renderer == NULL || utf8 == NULL || len == 0) {
        return;
    }
    if (c->text_fn != NULL) {
        c->text_fn(c->text_user, c->renderer, x, y, h, size, weight, rgba, utf8, len, is_mono);
        return;
    }
    char tmp[256];
    size_t copy = len < sizeof tmp - 1 ? len : sizeof tmp - 1;
    memcpy(tmp, utf8, copy);
    tmp[copy] = '\0';
    SDL_SetRenderDrawColor(c->renderer, (Uint8)(rgba & 0xffu), (Uint8)((rgba >> 8) & 0xffu),
                           (Uint8)((rgba >> 16) & 0xffu), (Uint8)((rgba >> 24) & 0xffu));
    SDL_RenderDebugText(c->renderer, x, y + (h - 8.0f) * 0.5f, tmp);
}

static inline void umber_studio_sdl_text_ui_cb(void *user, float x, float y, float h, float size, int weight,
                                               uint32_t rgba, const char *utf8, uint32_t len) {
    umber_studio_sdl_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 0);
}

static inline void umber_studio_sdl_text_mono_cb(void *user, float x, float y, float h, float size, int weight,
                                                 uint32_t rgba, const char *utf8, uint32_t len) {
    umber_studio_sdl_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 1);
}

static inline void umber_studio_sdl_image_cb(void *user, float x, float y, float w, float h, uint32_t ref,
                                             uint32_t tint) {
    umber_studio_sdl_canvas *c = (umber_studio_sdl_canvas *)user;
    if (c == NULL || c->renderer == NULL || c->thumb_texture == NULL || ref != c->thumb_ref) {
        return;
    }
    SDL_SetTextureColorMod(c->thumb_texture, (Uint8)(tint & 0xffu), (Uint8)((tint >> 8) & 0xffu),
                           (Uint8)((tint >> 16) & 0xffu));
    SDL_SetTextureAlphaMod(c->thumb_texture, (Uint8)((tint >> 24) & 0xffu));
    SDL_FRect dst = {x, y, w, h};
    SDL_RenderTexture(c->renderer, c->thumb_texture, NULL, &dst);
}

static inline umber_studio_canvas_ops umber_studio_sdl_canvas_ops(umber_studio_sdl_canvas *canvas) {
    return (umber_studio_canvas_ops){
        .clip = umber_studio_sdl_clip_cb,
        .fill = umber_studio_sdl_fill_cb,
        .border = umber_studio_sdl_border_cb,
        .shadow = umber_studio_sdl_shadow_cb,
        .gradient = umber_studio_sdl_gradient_cb,
        .text_ui = umber_studio_sdl_text_ui_cb,
        .text_mono = umber_studio_sdl_text_mono_cb,
        .image = umber_studio_sdl_image_cb,
        .user = canvas,
    };
}

static inline void umber_studio_sdl_canvas_release(umber_studio_sdl_canvas *canvas) {
    if (canvas != NULL && canvas->thumb_texture != NULL) {
        SDL_DestroyTexture(canvas->thumb_texture);
        canvas->thumb_texture = NULL;
        canvas->thumb_rev = 0;
    }
}

static inline int umber_studio_sdl_canvas_sync_thumb(umber_studio_sdl_canvas *canvas, const umber_studio_thumb *th) {
    if (canvas == NULL || canvas->renderer == NULL || th == NULL) {
        return 0;
    }
    SDL_PropertiesID rid = SDL_GetRendererProperties(canvas->renderer);
    if (rid != canvas->renderer_id) {
        canvas->thumb_texture = NULL;
        canvas->thumb_rev = 0;
        canvas->renderer_id = rid;
    }
    umber_studio_thumb_pixels px;
    uint64_t rev = 0;
    if (!umber_studio_thumb_pixels_get(th, &px, &rev)) {
        return 0;
    }
    if (canvas->thumb_texture == NULL) {
        canvas->thumb_texture = SDL_CreateTexture(canvas->renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
                                                  UMBER_STUDIO_THUMB_WIDTH, UMBER_STUDIO_THUMB_HEIGHT);
        if (canvas->thumb_texture == NULL) {
            return 0;
        }
        SDL_SetTextureBlendMode(canvas->thumb_texture, SDL_BLENDMODE_BLEND);
        canvas->thumb_rev = 0;
    }
    if (canvas->thumb_rev != rev) {
        SDL_UpdateTexture(canvas->thumb_texture, NULL, px.rgba, UMBER_STUDIO_THUMB_WIDTH * 4);
        canvas->thumb_rev = rev;
    }
    return 1;
}

static inline int umber_studio_sdl_popout_hidden(const umber_studio_sdl_popout *pop) {
    if (pop == NULL || pop->window == NULL) {
        return 1;
    }
    SDL_WindowFlags f = SDL_GetWindowFlags(pop->window);
    return (f & (SDL_WINDOW_OCCLUDED | SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) != 0 ? 1 : 0;
}

static inline int umber_studio_sdl_popout_open(umber_studio_sdl_popout *pop, const char *title, int width, int height) {
    if (pop == NULL) {
        return 0;
    }
    if (pop->window != NULL) {
        return 1;
    }
    const char *driver = SDL_GetCurrentVideoDriver();
    if (driver == NULL || strcmp(driver, "offscreen") == 0 || strcmp(driver, "dummy") == 0) {
        return 0;
    }
    int w = width >= 320 ? width : 440;
    int h = height >= 420 ? height : 860;
    SDL_Window *win = SDL_CreateWindow(title != NULL ? title : "Umber Studio", w, h,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (win == NULL) {
        return 0;
    }
    SDL_Renderer *ren = SDL_CreateRenderer(win, NULL);
    if (ren == NULL) {
        SDL_DestroyWindow(win);
        return 0;
    }
    /* Present without vsync so pop-out redraws never stall the main event loop. */
    SDL_SetRenderVSync(ren, SDL_RENDERER_VSYNC_DISABLED);
    pop->window = win;
    pop->renderer = ren;
    pop->window_id = SDL_GetWindowID(win);
    pop->width = w;
    pop->height = h;
    pop->hidden = umber_studio_sdl_popout_hidden(pop);
    pop->canvas.renderer = ren;
    pop->canvas.renderer_id = SDL_GetRendererProperties(ren);
    return 1;
}

static inline void umber_studio_sdl_popout_close(umber_studio_sdl_popout *pop) {
    if (pop == NULL) {
        return;
    }
    umber_studio_sdl_canvas_release(&pop->canvas);
    if (pop->renderer != NULL) {
        SDL_DestroyRenderer(pop->renderer);
        pop->renderer = NULL;
    }
    if (pop->window != NULL) {
        SDL_DestroyWindow(pop->window);
        pop->window = NULL;
    }
    pop->window_id = 0;
    pop->width = 0;
    pop->height = 0;
    pop->hidden = 0;
}

static inline int umber_studio_sdl_popout_draw(umber_studio_sdl_popout *pop, umber_studio_ctx *st,
                                               const umber_studio_canvas_ops *override_ops) {
    int hidden = umber_studio_sdl_popout_hidden(pop);
    if (pop != NULL) {
        pop->hidden = hidden;
    }
    if (pop == NULL || st == NULL || pop->renderer == NULL || hidden) {
        return 0;
    }
    int pw = 0;
    int ph = 0;
    int ww = 0;
    int wh = 0;
    SDL_GetRenderOutputSize(pop->renderer, &pw, &ph);
    if (pw <= 0 || ph <= 0) {
        return 0;
    }
    SDL_GetWindowSize(pop->window, &ww, &wh);
    float d = SDL_GetWindowPixelDensity(pop->window);
    if (d <= 0.0f) {
        d = 1.0f;
    }
    float sx = ww > 0 ? (float)pw / (float)ww : d;
    float sy = wh > 0 ? (float)ph / (float)wh : d;
    umber_studio_set_surface_scale(st, 1, sx, sy);
    SDL_SetRenderDrawBlendMode(pop->renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(pop->renderer, 20, 23, 29, 255);
    SDL_RenderClear(pop->renderer);
    umber_studio_canvas_ops ops = override_ops != NULL ? *override_ops : umber_studio_sdl_canvas_ops(&pop->canvas);
    umber_studio_draw_panel(st, &ops, (umber_rect){0.0f, 0.0f, (float)pw, (float)ph}, d, 1);
    SDL_RenderPresent(pop->renderer);
    return 1;
}

static inline int umber_studio_sdl_map_key(SDL_Keycode key, SDL_Keymod mod) {
    int ctrl = (mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    int shift = (mod & SDL_KMOD_SHIFT) != 0;
    if (ctrl && key == SDLK_S) {
        return UMBER_STUDIO_KEY_SAVE;
    }
    if (ctrl && key == SDLK_Z) {
        return UMBER_STUDIO_KEY_UNDO;
    }
    if (ctrl && key == SDLK_H) {
        return UMBER_STUDIO_KEY_HELP;
    }
    if (ctrl && key == SDLK_B) {
        return UMBER_STUDIO_KEY_BOXES;
    }
    if (ctrl && shift && key == SDLK_P) {
        return UMBER_STUDIO_KEY_POPOUT;
    }
    if (ctrl && shift && key == SDLK_I) {
        return UMBER_STUDIO_KEY_ISOLATE;
    }
    if (!ctrl && (mod & SDL_KMOD_ALT) == 0 && key == SDLK_F9) {
        return UMBER_STUDIO_KEY_PINS;
    }
    switch (key) {
    case SDLK_ESCAPE:
        return UMBER_STUDIO_KEY_ESCAPE;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
        return UMBER_STUDIO_KEY_ENTER;
    case SDLK_BACKSPACE:
        return UMBER_STUDIO_KEY_BACKSPACE;
    case SDLK_DELETE:
        return UMBER_STUDIO_KEY_DELETE;
    case SDLK_TAB:
        return UMBER_STUDIO_KEY_TAB;
    case SDLK_LEFT:
        return UMBER_STUDIO_KEY_LEFT;
    case SDLK_RIGHT:
        return UMBER_STUDIO_KEY_RIGHT;
    case SDLK_UP:
        return UMBER_STUDIO_KEY_UP;
    case SDLK_DOWN:
        return UMBER_STUDIO_KEY_DOWN;
    case SDLK_HOME:
        return UMBER_STUDIO_KEY_HOME;
    case SDLK_END:
        return UMBER_STUDIO_KEY_END;
    case SDLK_SPACE:
        return UMBER_STUDIO_KEY_SPACE;
    default:
        return UMBER_STUDIO_KEY_NONE;
    }
}

/* Filters SDL events targeting POP; Alt / Alt+Arrows pass through to the main window. */
static inline int umber_studio_sdl_popout_filter_event(umber_studio_sdl_popout *pop, umber_studio_ctx *st,
                                                       const SDL_Event *ev) {
    if (pop == NULL || st == NULL || pop->window == NULL || ev == NULL) {
        return 0;
    }
    SDL_WindowID wid = 0;
    if (ev->type >= SDL_EVENT_WINDOW_FIRST && ev->type <= SDL_EVENT_WINDOW_LAST) {
        wid = ev->window.windowID;
    } else if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        wid = ev->button.windowID;
    } else if (ev->type == SDL_EVENT_MOUSE_MOTION) {
        wid = ev->motion.windowID;
    } else if (ev->type == SDL_EVENT_MOUSE_WHEEL) {
        wid = ev->wheel.windowID;
    } else if (ev->type == SDL_EVENT_KEY_DOWN || ev->type == SDL_EVENT_KEY_UP) {
        wid = ev->key.windowID;
    } else if (ev->type == SDL_EVENT_TEXT_INPUT) {
        wid = ev->text.windowID;
    }
    if (wid != pop->window_id) {
        return 0;
    }
    if (ev->type == SDL_EVENT_KEY_DOWN || ev->type == SDL_EVENT_KEY_UP) {
        SDL_Keycode k = ev->key.key;
        SDL_Keymod m = ev->key.mod;
        if (k == SDLK_LALT || k == SDLK_RALT) {
            return 0;
        }
        if (k == SDLK_F9 && (m & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT)) == 0) {
            return 0;
        }
        if ((m & SDL_KMOD_ALT) != 0 && (m & (SDL_KMOD_SHIFT | SDL_KMOD_CTRL | SDL_KMOD_GUI)) == 0 &&
            (k == SDLK_UP || k == SDLK_DOWN || k == SDLK_LEFT || k == SDLK_RIGHT)) {
            return 0;
        }
    }
    if (ev->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        umber_studio_sdl_popout_close(pop);
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_POPOUT, 0, "", "", "", "", 0);
        return 1;
    }
    if (ev->type == SDL_EVENT_WINDOW_OCCLUDED || ev->type == SDL_EVENT_WINDOW_HIDDEN ||
        ev->type == SDL_EVENT_WINDOW_MINIMIZED) {
        pop->hidden = 1;
        return 1;
    }
    if (ev->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        umber_studio_focus_lost(st);
        return 0;
    }
    if (ev->type == SDL_EVENT_WINDOW_RESIZED || ev->type == SDL_EVENT_WINDOW_EXPOSED ||
        ev->type == SDL_EVENT_WINDOW_SHOWN || ev->type == SDL_EVENT_WINDOW_RESTORED ||
        ev->type == SDL_EVENT_WINDOW_FOCUS_GAINED || ev->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
        ev->type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
        pop->hidden = umber_studio_sdl_popout_hidden(pop);
        if (ev->type == SDL_EVENT_WINDOW_RESIZED) {
            pop->width = ev->window.data1;
            pop->height = ev->window.data2;
        }
        umber_studio_sdl_popout_draw(pop, st, NULL);
        return 1;
    }
    if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev->button.button == SDL_BUTTON_LEFT) {
        umber_studio_pointer(st, 1, UMBER_STUDIO_PTR_DOWN, ev->button.x, ev->button.y, 0.0f);
        if (umber_studio_text_focused(st)) {
            SDL_StartTextInput(pop->window);
        } else {
            SDL_StopTextInput(pop->window);
        }
        umber_studio_sdl_popout_draw(pop, st, NULL);
        return 1;
    }
    if (ev->type == SDL_EVENT_MOUSE_BUTTON_UP && ev->button.button == SDL_BUTTON_LEFT) {
        umber_studio_pointer(st, 1, UMBER_STUDIO_PTR_UP, ev->button.x, ev->button.y, 0.0f);
        umber_studio_sdl_popout_draw(pop, st, NULL);
        return 1;
    }
    if (ev->type == SDL_EVENT_MOUSE_MOTION) {
        if (umber_studio_pointer(st, 1, UMBER_STUDIO_PTR_MOVE, ev->motion.x, ev->motion.y, 0.0f) &&
            !umber_studio_value_gesture(st)) {
            umber_studio_sdl_popout_draw(pop, st, NULL);
        }
        return 1;
    }
    if (ev->type == SDL_EVENT_WINDOW_MOUSE_LEAVE) {
        if (umber_studio_pointer(st, 1, UMBER_STUDIO_PTR_LEAVE, 0.0f, 0.0f, 0.0f)) {
            umber_studio_sdl_popout_draw(pop, st, NULL);
        }
        return 1;
    }
    if (ev->type == SDL_EVENT_MOUSE_WHEEL) {
        if (umber_studio_pointer(st, 1, UMBER_STUDIO_PTR_WHEEL, ev->wheel.mouse_x, ev->wheel.mouse_y, -ev->wheel.y)) {
            umber_studio_sdl_popout_draw(pop, st, NULL);
        }
        return 1;
    }
    if (ev->type == SDL_EVENT_TEXT_INPUT && ev->text.text != NULL) {
        if (umber_studio_text_input(st, ev->text.text)) {
            umber_studio_sdl_popout_draw(pop, st, NULL);
        }
        return 1;
    }
    if (ev->type == SDL_EVENT_KEY_DOWN) {
        int mods = ((ev->key.mod & SDL_KMOD_SHIFT) != 0 ? UMBER_STUDIO_MOD_SHIFT : 0) |
                   ((ev->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0 ? UMBER_STUDIO_MOD_CTRL : 0) |
                   ((ev->key.mod & SDL_KMOD_ALT) != 0 ? UMBER_STUDIO_MOD_ALT : 0);
        int k = umber_studio_sdl_map_key(ev->key.key, ev->key.mod);
        if (k != UMBER_STUDIO_KEY_NONE && umber_studio_key(st, k, mods)) {
            if (!umber_studio_text_focused(st)) {
                SDL_StopTextInput(pop->window);
            }
            umber_studio_sdl_popout_draw(pop, st, NULL);
        }
        return 1;
    }
    return 1;
}

/* Bounded motion coalescer: collapses consecutive queued motion on the same window without consuming later events. */
static inline int umber_studio_sdl_coalesce_motion(SDL_Event *ev, int max_drain) {
    if (ev == NULL || ev->type != SDL_EVENT_MOUSE_MOTION) {
        return 0;
    }
    int limit = max_drain > 0 ? max_drain : 32;
    SDL_Event next;
    int merged = 0;
    for (int i = 0; i < limit; i++) {
        if (SDL_PeepEvents(&next, 1, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) <= 0) {
            break;
        }
        if (next.type == SDL_EVENT_MOUSE_MOTION && next.motion.windowID == ev->motion.windowID) {
            SDL_PeepEvents(&next, 1, SDL_GETEVENT, SDL_EVENT_MOUSE_MOTION, SDL_EVENT_MOUSE_MOTION);
            *ev = next;
            merged++;
            continue;
        }
        break;
    }
    return merged;
}

static inline void umber_studio_sdl_apply_cursor(umber_studio_sdl_cursors *cur, int studio_cursor) {
    if (cur == NULL || studio_cursor < 0 || studio_cursor >= 6) {
        return;
    }
    if (cur->active == studio_cursor && cur->handles[studio_cursor] != NULL) {
        return;
    }
    static const SDL_SystemCursor MAP[6] = {
        SDL_SYSTEM_CURSOR_DEFAULT,   SDL_SYSTEM_CURSOR_POINTER,   SDL_SYSTEM_CURSOR_TEXT,
        SDL_SYSTEM_CURSOR_EW_RESIZE, SDL_SYSTEM_CURSOR_CROSSHAIR, SDL_SYSTEM_CURSOR_MOVE,
    };
    if (cur->handles[studio_cursor] == NULL) {
        cur->handles[studio_cursor] = SDL_CreateSystemCursor(MAP[studio_cursor]);
    }
    if (cur->handles[studio_cursor] != NULL) {
        SDL_SetCursor(cur->handles[studio_cursor]);
        cur->active = studio_cursor;
    }
}

static inline void umber_studio_sdl_cursors_free(umber_studio_sdl_cursors *cur) {
    if (cur == NULL) {
        return;
    }
    for (int i = 0; i < 6; i++) {
        if (cur->handles[i] != NULL) {
            SDL_DestroyCursor(cur->handles[i]);
            cur->handles[i] = NULL;
        }
    }
    cur->active = 0;
}

#ifdef __cplusplus
}
#endif

#endif
