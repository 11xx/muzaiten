#include "now_pins.h"

#if MUZAITEN_UMBER_DEV_TOOLS
#include <umber/autopsy.h>
#include <umber/studio_sdl.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct mzt_now_pins {
    SDL_Window *window;
    gw_view *view;
    umber_studio_ctx *studio;
    umber_studio_pins *pins;
    char stem[PATH_MAX], json[PATH_MAX];
    gw_style style;
    SDL_MouseID pointer;
    bool active, loaded, dirty, pressed;
};

static const char pin_help[] = "F9 exit - Click to pin - Enter saves - Shift+Enter newline - Esc closes";

static const char *style_name(gw_style style) {
    return style == GW_SLEEVE ? "sleeve" : "glasswave";
}

mzt_now_pins *mzt_now_pins_create(mzt_studio_bridge *bridge, SDL_Window *win, gw_view *v, const mzt_paths *paths) {
    umber_studio_ctx *studio = mzt_studio_bridge_ctx(bridge);
    if (!studio || !v) {
        return NULL;
    }
    mzt_now_pins *p = calloc(1, sizeof *p);
    if (!p) {
        return NULL;
    }
    p->studio = studio;
    p->window = win;
    p->view = v;
    p->pins = umber_studio_pins_open();
    if (!p->pins) {
        free(p);
        return NULL;
    }
    const char *classic = mzt_studio_bridge_pins_path(bridge);
    if (classic && *classic) {
        SDL_strlcpy(p->stem, classic, sizeof p->stem);
    } else {
        mzt_paths_pins_file(paths, p->stem, sizeof p->stem);
    }
    size_t len = strlen(p->stem);
    if (len > 5 && SDL_strcasecmp(p->stem + len - 5, ".json") == 0) {
        p->stem[len - 5] = '\0';
    }
    return p;
}

static bool save(mzt_now_pins *p) {
    /* During a drag Umber holds provisional node coordinates until release. */
    if (!p->dirty || umber_studio_pins_dragging(p->pins)) {
        return true;
    }
    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof tmp, "%s.XXXXXX", p->json);
    int fd = n > 0 && (size_t)n < sizeof tmp ? mkstemp(tmp) : -1;
    if (fd >= 0) {
        close(fd);
        if (umber_studio_pins_save_json(p->pins, tmp, UMBER_STUDIO_PINS_FMT_UMBER, NULL, 0) &&
            rename(tmp, p->json) == 0) {
            p->dirty = false;
            return true;
        }
        unlink(tmp);
    }
    fprintf(stderr, "Could not save Now Playing pins to %s\n", p->json);
    umber_studio_pins_set_banner(p->pins, "Could not save pins. Check the state directory and retry.");
    return false;
}

static bool load(mzt_now_pins *p) {
    char dir[PATH_MAX];
    SDL_strlcpy(dir, p->stem, sizeof dir);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        if (!mzt_paths_mkdir_p(dir, 0700)) {
            return false;
        }
    }
    int n = snprintf(p->json, sizeof p->json, "%s-%s.json", p->stem, style_name(p->style));
    if (n <= 0 || (size_t)n >= sizeof p->json) {
        return false;
    }
    struct stat st;
    if (lstat(p->json, &st) != 0) {
        return errno == ENOENT;
    }
    if (!S_ISREG(st.st_mode) || !umber_studio_pins_load_json(p->pins, p->json, NULL, 0)) {
        return false;
    }
    for (int i = 0; i < umber_studio_pins_count(p->pins); i++) {
        const umber_studio_pin *pin = umber_studio_pins_get(p->pins, i);
        if (strcmp(pin->view, "now-playing") || strcmp(pin->theme, style_name(p->style))) {
            return false;
        }
    }
    return true;
}

static void activate(mzt_now_pins *p) {
    gw_cancel_input(p->view);
    p->active = true;
    if (!save(p)) {
        return;
    }
    p->style = gw_current_style(p->view);
    umber_studio_pins_reset(p->pins);
    p->loaded = load(p);
    if (!p->loaded) {
        umber_studio_pins_reset(p->pins);
        umber_studio_pins_set_banner(p->pins, "Cannot open Now Playing pins. F9 exits.");
        return;
    }
    umber_studio_pins_set_armed(p->pins, 1);
    umber_studio_pins_set_banner(p->pins, pin_help);
}

bool mzt_now_pins_active(const mzt_now_pins *p) {
    return p && p->active;
}

static void close_card(mzt_now_pins *p) {
    umber_studio_pins_set_open(p->pins, -1);
    save(p);
    if (p->window) {
        SDL_StopTextInput(p->window);
    }
}

void mzt_now_pins_cancel(mzt_now_pins *p) {
    if (!mzt_now_pins_active(p)) {
        return;
    }
    p->pressed = false;
    umber_studio_pins_focus_lost(p->pins);
    umber_studio_pins_set_armed(p->pins, 0);
    close_card(p);
    p->active = false;
}

void mzt_now_pins_destroy(mzt_now_pins *p) {
    if (p) {
        mzt_now_pins_cancel(p);
        save(p);
        umber_studio_pins_close(p->pins);
        free(p);
    }
}

/* The fullscreen shader image is the replayable primitive in this frame. */
static bool save_frame(const char *path, const uint8_t *rgba, int w, int h) {
    umber_capture_image image = {.ref = 1, .width = w, .height = h, .rgba = rgba};
    umber_command cmd = {
        .kind = UMBER_IMAGE,
        .w = (float)w,
        .h = (float)h,
        .ref = image.ref,
        .colour = UINT32_MAX,
        .reflect = UMBER_UNREFLECTED,
    };
    umber_frame frame = {.commands = &cmd, .count = 1};
    umber_capture cap = {
        .width = w,
        .height = h,
        .images = &image,
        .image_count = 1,
        .frames = &frame,
        .frame_count = 1,
    };
    return umber_capture_write(path, &cap, NULL, 0) != 0;
}

static bool reserve(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return false;
    }
    close(fd);
    return true;
}

/* Keep the previous pair intact until both encoders succeed. Never write to
 * capture paths read from JSON, even on an explicit retake. */
static bool capture(mzt_now_pins *p, int index) {
    const umber_studio_pin *pin = umber_studio_pins_get(p->pins, index);
    const gw_layout *layout = gw_controls(p->view);
    int w = (int)layout->width;
    int h = (int)layout->height;
    if (!pin || w < 1 || h < 1 || (size_t)w > SIZE_MAX / 4U / (size_t)h) {
        return false;
    }
    char jxl[UMBER_STUDIO_PIN_PATH_MAX], umbf[UMBER_STUDIO_PIN_PATH_MAX];
    char base[UMBER_STUDIO_PIN_PATH_MAX - sizeof ".umbf" + 1];
    int n = snprintf(base, sizeof base, "%s-%s-%02d-%llu", p->stem, style_name(p->style), pin->number,
                     (unsigned long long)SDL_GetTicksNS());
    if (n <= 0 || (size_t)n >= sizeof base) {
        return false;
    }
    snprintf(umbf, sizeof umbf, "%s.umbf", base);
    snprintf(jxl, sizeof jxl, "%s.jxl", base);
    if (!reserve(umbf)) {
        return false;
    }
    if (!reserve(jxl)) {
        unlink(umbf);
        return false;
    }
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4U);
    bool ok = rgba && gw_capture(p->view, rgba, w, h) && mzt_renderer_save_rgba_jxl(rgba, w, h, jxl, NULL, 0) &&
              save_frame(umbf, rgba, w, h);
    free(rgba);
    if (!ok) {
        unlink(umbf);
        unlink(jxl);
        return false;
    }
    umber_studio_pins_complete_shot(p->pins, index, jxl, umbf, w, h);
    return true;
}

static bool anchor(mzt_now_pins *p, umber_studio_pin *pin, float x, float y) {
    gw_target t;
    if (!gw_pick(p->view, x, y, &t) || t.box.w <= 0 || t.box.h <= 0) {
        return false;
    }
    SDL_strlcpy(pin->view, "now-playing", sizeof pin->view);
    SDL_strlcpy(pin->theme, style_name(p->style), sizeof pin->theme);
    pin->node_id = t.id;
    SDL_utf8strlcpy(pin->node_label, t.label, sizeof pin->node_label);
    pin->u = SDL_clamp((x - t.box.x) / t.box.w, 0.0f, 1.0f);
    pin->v = SDL_clamp((y - t.box.y) / t.box.h, 0.0f, 1.0f);
    return true;
}

static void move_pin(mzt_now_pins *p, int index, float d) {
    umber_studio_pin pin = *umber_studio_pins_get(p->pins, index);
    const gw_layout *l = gw_controls(p->view);
    float x = SDL_clamp(pin.resolved_x * d, 0.0f, l->width - 1);
    float y = SDL_clamp(pin.resolved_y * d, 0.0f, l->height - 1);
    if (!anchor(p, &pin, x, y)) {
        return;
    }
    int open_index = umber_studio_pins_open_index(p->pins);
    umber_studio_pins_remove(p->pins, index);
    int moved = umber_studio_pins_add(p->pins, &pin);
    umber_studio_pins_complete_shot(p->pins, moved, NULL, NULL, 0, 0);
    if (open_index != index) {
        umber_studio_pins_set_open(p->pins, open_index > index ? open_index - 1 : open_index);
    }
}

static float density(const mzt_now_pins *p) {
    float d = p->window ? SDL_GetWindowDisplayScale(p->window) : 1.0f;
    return d > 0 ? d : 1.0f;
}

void mzt_now_pins_draw(mzt_now_pins *p, const umber_studio_canvas_ops *ops) {
    if (!mzt_now_pins_active(p) || !ops) {
        return;
    }
    if (gw_current_style(p->view) != p->style) {
        mzt_now_pins_cancel(p);
        if (p->dirty) {
            return;
        }
        activate(p);
    }
    const gw_layout *l = gw_controls(p->view);
    float d = density(p);
    umber_rect canvas = {.w = l->width / d, .h = l->height / d};
    if (!umber_studio_pins_dragging(p->pins)) {
        for (int i = 0; i < umber_studio_pins_count(p->pins); i++) {
            const umber_studio_pin *pin = umber_studio_pins_get(p->pins, i);
            gw_target t = {0};
            bool found = gw_resolve(p->view, pin->node_id, &t);
            if (!found && i == umber_studio_pins_open_index(p->pins)) {
                /* A queue occurrence can leave the viewport while its note has focus. */
                close_card(p);
            }
            umber_rect r = {t.box.x / d, t.box.y / d, t.box.w / d, t.box.h / d};
            umber_studio_pins_set_resolved(p->pins, i, found, r.x + pin->u * r.w, r.y + pin->v * r.h, r, canvas);
        }
    }
    umber_studio_pins_draw_marks(p->pins, p->studio, ops, canvas, (int)l->width, (int)l->height, d);
    umber_studio_pins_draw_card(p->pins, p->studio, ops, canvas, (int)l->width, (int)l->height, d);
}

static void sync_text_input(mzt_now_pins *p) {
    if (p->window) {
        if (umber_studio_pins_open_index(p->pins) >= 0) {
            SDL_StartTextInput(p->window);
        } else {
            SDL_StopTextInput(p->window);
        }
    }
}

static void pointer(mzt_now_pins *p, const SDL_Event *e) {
    bool move = e->type == SDL_EVENT_MOUSE_MOTION;
    SDL_MouseID which = move ? e->motion.which : e->button.which;
    if ((!move && e->button.button != SDL_BUTTON_LEFT) || (p->pressed && p->pointer != which)) {
        return;
    }
    const gw_layout *layout = gw_controls(p->view);
    float x = move ? e->motion.x : e->button.x;
    float y = move ? e->motion.y : e->button.y;
    if (p->window) {
        int w, h;
        if (!SDL_GetWindowSize(p->window, &w, &h) || w < 1 || h < 1) {
            return;
        }
        x *= layout->width / (float)w;
        y *= layout->height / (float)h;
    }
    int kind = UMBER_STUDIO_PTR_MOVE;
    if (!move) {
        bool down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        if (down == p->pressed) {
            return;
        }
        p->pressed = down;
        p->pointer = which;
        kind = down ? UMBER_STUDIO_PTR_DOWN : UMBER_STUDIO_PTR_UP;
    }
    int index = -1;
    float d = density(p);
    int event = umber_studio_pins_pointer(p->pins, p->studio, kind, x / d, y / d, &index);
    if (event == UMBER_STUDIO_PIN_EV_DROP_REQUEST) {
        umber_studio_pin pin = {0};
        if (!anchor(p, &pin, x, y)) {
            return;
        }
        index = umber_studio_pins_add(p->pins, &pin);
        if (index < 0) {
            umber_studio_pins_set_banner(p->pins, "Pin limit reached. Remove a pin to add another.");
            return;
        }
    }
    switch (event) {
    case UMBER_STUDIO_PIN_EV_DROP_REQUEST:
    case UMBER_STUDIO_PIN_EV_RETAKE_REQUEST:
        if (capture(p, index)) {
            umber_studio_pins_set_banner(p->pins, pin_help);
        } else {
            umber_studio_pins_complete_shot(p->pins, index, NULL, NULL, 0, 0);
            umber_studio_pins_set_banner(p->pins, "Screenshot failed. Use Retake on the note card to retry.");
        }
        p->dirty = true;
        break;
    case UMBER_STUDIO_PIN_EV_REMOVED:
        umber_studio_pins_set_banner(p->pins, pin_help);
        p->dirty = true;
        break;
    case UMBER_STUDIO_PIN_EV_MOVED:
        move_pin(p, index, d);
        p->dirty = true;
        break;
    case UMBER_STUDIO_PIN_EV_OPENED:
    case UMBER_STUDIO_PIN_EV_CLOSED:
        break;
    default:
        return;
    }
    save(p);
    sync_text_input(p);
}

static void key_down(mzt_now_pins *p, const SDL_KeyboardEvent *e) {
    if (umber_studio_pins_open_index(p->pins) < 0) {
        if (e->key == SDLK_ESCAPE && !e->repeat) {
            mzt_now_pins_cancel(p);
        }
        return;
    }
    bool ctrl = (e->mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    if (ctrl && e->key == SDLK_V) {
        char *text = SDL_GetClipboardText();
        umber_studio_pin_field clean = {0};
        if (umber_studio_field_paste(&clean, text, 0) && umber_studio_pins_text_input(p->pins, clean.text)) {
            p->dirty = true;
        }
        SDL_free(text);
        return;
    }
    int mods = (ctrl ? UMBER_STUDIO_MOD_CTRL : 0) | ((e->mod & SDL_KMOD_SHIFT) ? UMBER_STUDIO_MOD_SHIFT : 0);
    int key = umber_studio_sdl_map_key(e->key, e->mod);
    int event = umber_studio_pins_key(p->pins, key, mods);
    if (event == UMBER_STUDIO_PIN_EV_CONSUMED) {
        p->dirty = true;
    } else if (event == UMBER_STUDIO_PIN_EV_SAVED || event == UMBER_STUDIO_PIN_EV_CLOSED) {
        close_card(p);
    }
}

bool mzt_now_pins_event(mzt_now_pins *p, const SDL_Event *e) {
    if (!p || !e) {
        return false;
    }
    if ((e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP) && e->key.key == SDLK_F9 &&
        !(e->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI | SDL_KMOD_SHIFT))) {
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {
            if (p->active) {
                mzt_now_pins_cancel(p);
            } else {
                activate(p);
            }
        }
        return true;
    }
    if (!p->active) {
        return false;
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (e->key.key != SDLK_F9) {
            key_down(p, &e->key);
        }
        break;
    case SDL_EVENT_TEXT_INPUT:
        if (umber_studio_pins_text_input(p->pins, e->text.text)) {
            p->dirty = true;
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (p->loaded && p->style == gw_current_style(p->view)) {
            pointer(p, e);
        }
        break;
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
    case SDL_EVENT_MOUSE_REMOVED:
        if (e->type == SDL_EVENT_MOUSE_REMOVED && e->mdevice.which != p->pointer) {
            return false;
        }
        p->pressed = false;
        umber_studio_pins_focus_lost(p->pins);
        save(p);
        return false;
    default:
        return false;
    }
    return true;
}
#endif
