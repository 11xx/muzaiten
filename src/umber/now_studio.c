#include "now_studio.h"
#include "ui_theme.h"

#include <umber-shell/plat.h>

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum property {
    WATER,
    REFLECTION,
    CAUSTICS,
    AMBER,
    EDGE,
    TINT,
    LENS,
    RESPONSE,
    MOTION,
} property;

enum { PROPERTY_COUNT = MOTION + 1, HISTORY = 64 };

static const struct {
    const char *key;
    const char *label;
} properties[] = {
    [WATER] = {"water", "Ripples"},          [REFLECTION] = {"reflection", "Water reflection"},
    [CAUSTICS] = {"caustics", "Caustics"},   [AMBER] = {"amber", "Play orb glow"},
    [EDGE] = {"edge", "Frame light"},        [TINT] = {"tint", "Artwork bleed"},
    [LENS] = {"lens", "Seek magnification"}, [RESPONSE] = {"response", "Audio response"},
    [MOTION] = {"motion", "Ambient speed"},
};

_Static_assert(SDL_arraysize(properties) == PROPERTY_COUNT, "property table length");

/* Percentages are exact across pointer, keyboard, history and file round trips. */
typedef struct settings {
    uint8_t percent[PROPERTY_COUNT];
} settings;

typedef struct profile {
    char path[PATH_MAX];
    settings history[HISTORY];
    int index, last;
    bool unreadable, unsaved;
} profile;

struct mzt_now_studio {
    SDL_Window *window;
    gw_view *view;
    gw_style style;
    profile profiles[GW_STYLES];
    settings original, preview;
    gw_target target;
    property rows[PROPERTY_COUNT];
    int count, focus;
    uint64_t signal_until;
    SDL_MouseID pointer;
    SDL_Keycode hovered, pressed;
    bool active, selected, left, before, frozen, dragging, repeating, pending_save;
};

static settings defaults(void) {
    settings m;
    memset(m.percent, 100, sizeof m.percent);
    return m;
}

static bool supported(gw_style style, int i) {
    return style == GW_GLASS || i == EDGE || i == TINT || i == MOTION;
}

static bool parse_settings(char *text, gw_style style, settings *out) {
    settings result = defaults();
    bool seen[PROPERTY_COUNT] = {0};
    char *save = NULL;
    for (char *line = strtok_r(text, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (line[0] == '#') {
            continue;
        }
        char *value = strchr(line, '=');
        if (!value) {
            return false;
        }
        *value++ = '\0';
        int i = 0;
        while (i < PROPERTY_COUNT && strcmp(properties[i].key, line)) {
            ++i;
        }
        char *end = NULL;
        long n = strtol(value, &end, 10);
        if (i == PROPERTY_COUNT || !supported(style, i) || seen[i] || end == value || *end || n < 0 || n > 200) {
            return false;
        }
        seen[i] = true;
        result.percent[i] = (uint8_t)n;
    }
    *out = result;
    return true;
}

static void load_profile(profile *p, const mzt_paths *paths, gw_style style) {
    p->history[0] = defaults();
    int n = snprintf(p->path, sizeof p->path, "%s/now-playing/%s.material", paths->config_dir,
                     style == GW_GLASS ? "glasswave" : "sleeve");
    if (!paths->config_dir[0] || n < 0 || (size_t)n >= sizeof p->path) {
        p->path[0] = '\0';
        p->unsaved = true;
        return;
    }
    unsigned char *data = NULL;
    size_t len = 0;
    errno = 0;
    if (ush_file_read_all(p->path, 4096, &data, &len) == USH_OK) {
        p->unreadable = memchr(data, 0, len) || !parse_settings((char *)data, style, &p->history[0]);
        free(data);
    } else {
        p->unreadable = errno != ENOENT;
    }
}

static bool save_profile(const profile *p, gw_style style) {
    char text[512] = "# Percent, 0 to 200. 100 is the original material.\n";
    size_t used = strlen(text);
    for (int i = 0; i < PROPERTY_COUNT; ++i) {
        if (!supported(style, i)) {
            continue;
        }
        int n =
            snprintf(text + used, sizeof text - used, "%s=%d\n", properties[i].key, p->history[p->index].percent[i]);
        if (n < 0 || (size_t)n >= sizeof text - used) {
            return false;
        }
        used += (size_t)n;
    }
    return ush_file_write_atomic(p->path, text, used) == USH_OK;
}

static const settings *visible(const mzt_now_studio *s) {
    const profile *p = &s->profiles[s->style];
    return s->before ? &s->original : s->dragging ? &s->preview : &p->history[p->index];
}

static void apply(const mzt_now_studio *s) {
    const uint8_t *v = visible(s)->percent;
    gw_material m = {
        .water = v[WATER] / 100.f,
        .reflection = v[REFLECTION] / 100.f,
        .caustics = v[CAUSTICS] / 100.f,
        .response = v[RESPONSE] / 100.f,
        .motion = v[MOTION] / 100.f,
        .amber = v[AMBER] / 100.f,
        .edge = v[EDGE] / 100.f,
        .tint = v[TINT] / 100.f,
        .lens = v[LENS] / 100.f,
    };
    gw_tune(s->view, &m, s->frozen);
}

static void flush_save(mzt_now_studio *s) {
    if (!s->pending_save) {
        return;
    }
    s->pending_save = false;
    profile *p = &s->profiles[s->style];
    if (!p->unreadable) {
        p->unsaved = !save_profile(p, s->style);
    }
}

static void publish(mzt_now_studio *s) {
    s->before = false;
    apply(s);
    /* Keyboard repeat previews every value. One durable write on key-up
     * keeps filesystem latency out of consecutive animation frames. */
    s->pending_save = true;
    if (!s->repeating) {
        flush_save(s);
    }
}

static void edit(mzt_now_studio *s, settings next) {
    profile *p = &s->profiles[s->style];
    s->dragging = false;
    s->before = false;
    if (!memcmp(next.percent, p->history[p->index].percent, sizeof next.percent)) {
        apply(s);
        return;
    }
    if (p->index == HISTORY - 1) {
        memmove(p->history, p->history + 1, (HISTORY - 1) * sizeof next);
        --p->index;
    }
    p->history[++p->index] = next;
    p->last = p->index;
    publish(s);
}

static void step_history(mzt_now_studio *s, int step) {
    profile *p = &s->profiles[s->style];
    if (p->index + step >= 0 && p->index + step <= p->last) {
        p->index += step;
        publish(s);
    }
}

static bool affects(gw_style style, gw_kind kind, int i) {
    switch (kind) {
    case GW_BACKGROUND:
        return i == (style == GW_GLASS ? MOTION : TINT);
    case GW_WATER:
        return i == WATER || i == REFLECTION || i == CAUSTICS || i == MOTION;
    case GW_WAVE:
        return i == RESPONSE || i == MOTION;
    case GW_CRYSTAL:
        return i == LENS;
    case GW_ORB:
        return i == AMBER;
    case GW_BEAD:
    case GW_COVER:
        return i == EDGE || i == TINT;
    case GW_BUTTON:
    case GW_LABEL:
        return false;
    }
    return false;
}

static void select_target(mzt_now_studio *s, const gw_target *target) {
    s->hovered = SDLK_UNKNOWN;
    s->pressed = SDLK_UNKNOWN;
    s->selected = target != NULL;
    s->target = target ? *target : (gw_target){0};
    s->count = 0;
    s->focus = 0;
    for (int i = 0; i < PROPERTY_COUNT; ++i) {
        if (supported(s->style, i) && (!target || affects(s->style, target->kind, i))) {
            s->rows[s->count++] = (property)i;
        }
    }
}

void mzt_now_studio_signal(mzt_now_studio *s, bool available) {
    /* Bridge short gaps between audio packets without blinking the indicator. */
    if (s && available) {
        s->signal_until = SDL_GetTicks() + 500;
    }
}

void mzt_now_studio_sync(mzt_now_studio *s) {
    if (s && s->style != gw_current_style(s->view)) {
        flush_save(s);
        s->style = gw_current_style(s->view);
        const profile *p = &s->profiles[s->style];
        s->dragging = false;
        s->before = false;
        s->original = p->history[p->index];
        select_target(s, NULL);
        apply(s);
    }
}

mzt_now_studio *mzt_now_studio_create(SDL_Window *win, gw_view *v, const mzt_paths *paths) {
    if (!win || !v || !paths) {
        return NULL;
    }
    mzt_now_studio *s = calloc(1, sizeof *s);
    if (s) {
        s->window = win;
        s->view = v;
        s->style = GW_STYLES;
        load_profile(&s->profiles[GW_GLASS], paths, GW_GLASS);
        load_profile(&s->profiles[GW_SLEEVE], paths, GW_SLEEVE);
        mzt_now_studio_sync(s);
    }
    return s;
}

bool mzt_now_studio_active(const mzt_now_studio *s) {
    return s && s->active;
}

void mzt_now_studio_cancel(mzt_now_studio *s) {
    if (mzt_now_studio_active(s)) {
        flush_save(s);
        s->active = false;
        s->frozen = false;
        s->dragging = false;
        s->before = false;
        apply(s);
    }
}

void mzt_now_studio_destroy(mzt_now_studio *s) {
    mzt_now_studio_cancel(s);
    free(s);
}

enum { WIDTH = 320, TOP = 96, ROW = 40, TRACK_Y = 29, PAD = 20, LENGTH = WIDTH - 2 * PAD };

typedef struct panel {
    float x, y, scale, height;
} panel;

static panel placement(const mzt_now_studio *s) {
    const gw_layout *l = gw_controls(s->view);
    float height = TOP + ROW * (float)s->count + 114;
    float fit = fminf(l->width / (WIDTH + 2 * PAD), l->height / (height + 2 * PAD));
    float scale = fminf(fit, fmaxf(1, SDL_GetWindowDisplayScale(s->window)));
    float x = s->left ? PAD * scale : l->width - (WIDTH + PAD) * scale;
    return (panel){x, PAD * scale, scale, height};
}

typedef struct button {
    SDL_Keycode key;
    float x, y, width;
    const char *name;
} button;

/* Negative offsets anchor the bottom rows as the property list changes. */
static const button buttons[] = {
    {SDLK_D, 183, 12, 55, "Dock"},    {SDLK_ESCAPE, 244, 12, 58, "Done"}, {SDLK_A, 244, 46, 58, "All"},
    {SDLK_F, 18, -105, 91, "Freeze"}, {SDLK_B, 115, -105, 90, "Before"},  {SDLK_R, 211, -105, 91, "Reset"},
    {SDLK_Z, 18, -69, 68, "Undo"},    {SDLK_Y, 92, -69, 68, "Redo"},
};

static void activate(mzt_now_studio *s, SDL_Keycode key) {
    switch (key) {
    case SDLK_ESCAPE:
        mzt_now_studio_cancel(s);
        break;
    case SDLK_D:
        s->left = !s->left;
        s->hovered = SDLK_UNKNOWN;
        break;
    case SDLK_A:
        select_target(s, NULL);
        break;
    case SDLK_F:
        s->frozen = !s->frozen;
        apply(s);
        break;
    case SDLK_B:
        s->before = !s->before;
        apply(s);
        break;
    case SDLK_R:
        edit(s, defaults());
        break;
    case SDLK_Z:
    case SDLK_Y:
        step_history(s, key == SDLK_Z ? -1 : 1);
        break;
    }
}

static void keyboard(mzt_now_studio *s, const SDL_KeyboardEvent *e) {
    SDL_Keycode key = e->key;
    bool shift = (e->mod & SDL_KMOD_SHIFT) != 0;
    if (s->dragging || s->pressed) {
        if (key == SDLK_ESCAPE) {
            s->pressed = SDLK_UNKNOWN;
            s->dragging = false;
            apply(s);
        }
        return;
    }
    if (e->mod & SDL_KMOD_CTRL) {
        if (key == SDLK_Z || key == SDLK_Y) {
            activate(s, key == SDLK_Z && shift ? SDLK_Y : key);
        }
    } else if (s->count && (key == SDLK_TAB || key == SDLK_UP || key == SDLK_DOWN)) {
        int step = key == SDLK_UP || (key == SDLK_TAB && shift) ? -1 : 1;
        s->focus = (s->focus + step + s->count) % s->count;
    } else if (s->count && (key == SDLK_LEFT || key == SDLK_RIGHT)) {
        s->before = false;
        settings next = *visible(s);
        property i = s->rows[s->focus];
        int step = (key == SDLK_RIGHT ? 1 : -1) * (shift ? 1 : 5);
        next.percent[i] = (uint8_t)SDL_clamp(next.percent[i] + step, 0, 200);
        edit(s, next);
    } else if (!e->repeat && key != SDLK_Z && key != SDLK_Y) {
        activate(s, key);
    }
}

static void drag(mzt_now_studio *s, float x) {
    float t = SDL_clamp((x - PAD) / LENGTH, 0.f, 1.f);
    s->preview.percent[s->rows[s->focus]] = (uint8_t)lroundf(200 * t);
    apply(s);
}

static SDL_Keycode button_at(panel p, float x, float y) {
    for (size_t i = 0; i < SDL_arraysize(buttons); ++i) {
        const button *b = &buttons[i];
        float top = b->y < 0 ? p.height + b->y : b->y;
        if (x >= b->x && x < b->x + b->width && y >= top && y < top + 28) {
            return b->key;
        }
    }
    return SDLK_UNKNOWN;
}

static void pointer(mzt_now_studio *s, const SDL_Event *e) {
    panel p = placement(s);
    const gw_layout *l = gw_controls(s->view);
    int w, h;
    bool move = e->type == SDL_EVENT_MOUSE_MOTION;
    SDL_MouseID id = move ? e->motion.which : e->button.which;
    if (((s->dragging || s->pressed) && id != s->pointer) || (!move && e->button.button != SDL_BUTTON_LEFT) ||
        !SDL_GetWindowSize(s->window, &w, &h) || w <= 0 || h <= 0 || p.scale <= 0) {
        return;
    }
    float px = (move ? e->motion.x : e->button.x) * l->width / (float)w;
    float py = (move ? e->motion.y : e->button.y) * l->height / (float)h;
    float x = (px - p.x) / p.scale;
    float y = (py - p.y) / p.scale;
    if (s->dragging) {
        drag(s, x);
        if (e->type == SDL_EVENT_MOUSE_BUTTON_UP) {
            edit(s, s->preview);
        }
        return;
    }
    s->hovered = button_at(p, x, y);
    if (e->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        bool activate_button = s->pressed && s->hovered == s->pressed;
        s->pressed = SDLK_UNKNOWN;
        if (activate_button) {
            activate(s, s->hovered);
        }
        return;
    }
    if (move || s->pressed) {
        return;
    }
    if (x < 0 || x >= WIDTH || y < 0 || y >= p.height) {
        gw_target hit;
        select_target(s, gw_pick(s->view, px, py, &hit) ? &hit : NULL);
        return;
    }
    if (s->hovered) {
        s->pressed = s->hovered;
        s->pointer = id;
        return;
    }
    if (y >= TOP && y < TOP + (float)s->count * ROW) {
        s->focus = (int)((y - TOP) / ROW);
        if (fabsf(y - (TOP + (float)s->focus * ROW + TRACK_Y)) <= 11 && x >= PAD - 8 && x <= WIDTH - PAD + 8) {
            s->before = false;
            s->preview = *visible(s);
            s->dragging = true;
            s->pointer = id;
            drag(s, x);
        }
    }
}

bool mzt_now_studio_event(mzt_now_studio *s, const SDL_Event *e) {
    if (!s || !e) {
        return false;
    }
    mzt_now_studio_sync(s);
    if ((e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP) && e->key.key == SDLK_F12 &&
        !(e->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT | SDL_KMOD_SHIFT))) {
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {
            if (s->active) {
                mzt_now_studio_cancel(s);
            } else {
                gw_cancel_input(s->view);
                s->active = true;
                s->original = *visible(s);
                select_target(s, NULL);
                apply(s);
            }
        }
        return true;
    }
    if (!s->active) {
        return false;
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        s->repeating = e->key.repeat;
        keyboard(s, &e->key);
        s->repeating = false;
        return true;
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        pointer(s, e);
        return true;
    case SDL_EVENT_KEY_UP:
        flush_save(s);
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_TEXT_INPUT:
    case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
        return true;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        s->hovered = SDLK_UNKNOWN;
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    case SDL_EVENT_MOUSE_REMOVED:
        if (e->type != SDL_EVENT_MOUSE_REMOVED || e->mdevice.which == s->pointer) {
            flush_save(s);
            s->hovered = SDLK_UNKNOWN;
            s->pressed = SDLK_UNKNOWN;
            if (s->dragging) {
                s->dragging = false;
                apply(s);
            }
        }
        break;
    }
    return false;
}

typedef struct canvas {
    panel panel;
    const umber_studio_canvas_ops *ops;
} canvas;

static const uint32_t ink = MZT_RGBA(249, 245, 237, 255);
static const uint32_t muted = MZT_RGBA(186, 181, 173, 255);
static const uint32_t accent = MZT_RGBA(255, 185, 107, 255);
static const uint32_t base = MZT_RGBA(27, 25, 25, 252);

static void fill(canvas c, float x, float y, float w, float h, float radius, uint32_t color) {
    float d = c.panel.scale;
    c.ops->fill(c.ops->user, c.panel.x + x * d, c.panel.y + y * d, w * d, h * d, radius * d, color);
}

static void label(canvas c, float x, float y, float h, float size, int weight, uint32_t color, const char *text) {
    float d = c.panel.scale;
    c.ops->text_ui(c.ops->user, c.panel.x + x * d, c.panel.y + y * d, h * d, size * d, weight, color, text,
                   (uint32_t)strlen(text));
}

static void draw_slider(canvas c, const mzt_now_studio *s, int row) {
    property i = s->rows[row];
    int value = visible(s)->percent[i];
    float top = TOP + (float)row * ROW;
    float y = top + TRACK_Y;
    bool focus = row == s->focus;
    uint32_t color = focus ? accent : MZT_RGBA(212, 175, 140, 255);
    if (focus) {
        fill(c, 9, top, WIDTH - 18, ROW, 8, MZT_RGBA(255, 184, 108, 21));
    }
    label(c, PAD, top, 21, 13, 550, focus ? accent : ink, properties[i].label);
    if (i == RESPONSE) {
        bool reduced = gw_reduced(s->view);
        bool live = !reduced && SDL_GetTicks() < s->signal_until;
        uint32_t status = live ? MZT_RGBA(136, 224, 185, 255) : muted;
        fill(c, 157, top + 8, 6, 6, 3, status);
        label(c, 169, top, 21, 11.5f, 500, status, reduced ? "Reduced" : live ? "Live audio" : "No signal");
    }
    char percent[8];
    snprintf(percent, sizeof percent, "%3d%%", value);
    if (c.ops->text_mono) {
        float d = c.panel.scale;
        c.ops->text_mono(c.ops->user, c.panel.x + 269 * d, c.panel.y + top * d, 21 * d, 12 * d, 500,
                         focus ? accent : muted, percent, (uint32_t)strlen(percent));
    } else {
        label(c, 266, top, 21, 12, 550, focus ? accent : muted, percent);
    }

    float width = (float)value * LENGTH / 200;
    fill(c, PAD, y - 2, LENGTH, 4, 2, MZT_RGBA(80, 75, 72, 255));
    if (value) {
        fill(c, PAD, y - 2, width, 4, 2, color);
    }
    fill(c, WIDTH / 2 - 1, y - 4, 2, 8, 1, MZT_RGBA(255, 244, 224, 136));
    float x = PAD + width;
    fill(c, x - 7, y - 7, 14, 14, 7, base);
    fill(c, x - 5, y - 5, 10, 10, 5, focus ? accent : ink);
}

static void draw_buttons(canvas c, const mzt_now_studio *s) {
    const profile *p = &s->profiles[s->style];
    for (size_t i = 0; i < SDL_arraysize(buttons); ++i) {
        const button *b = &buttons[i];
        float y = b->y < 0 ? c.panel.height + b->y : b->y;
        bool lit = (b->key == SDLK_F && s->frozen) || (b->key == SDLK_B && s->before);
        bool dim = (b->key == SDLK_Z && !p->index) || (b->key == SDLK_Y && p->index == p->last) ||
                   (b->key == SDLK_A && !s->selected);
        const char *name = b->key == SDLK_F && lit ? "Unfreeze" : b->key == SDLK_B && lit ? "After" : b->name;
        bool hover = !dim && s->hovered == b->key;
        uint32_t bg = hover ? MZT_RGBA(80, 71, 63, 255) : MZT_RGBA(55, 51, 49, 255);
        if (hover && s->pressed == b->key) {
            bg = MZT_RGBA(116, 88, 64, 255);
        }
        fill(c, b->x, y, b->width, 28, 7, lit ? accent : bg);
        float x = b->x + (b->width - 7.f * (float)strlen(name)) / 2;
        label(c, x, y, 28, 12, 600, lit ? base : dim ? MZT_RGBA(137, 130, 125, 255) : ink, name);
    }
    const char *status = p->unreadable ? "File unreadable"
                         : p->unsaved  ? "Save failed"
                         : s->before   ? "Original"
                         : s->pending_save || s->dragging ? "Preview"
                         : p->last     ? "Saved"
                                       : "Auto-save";
    label(c, 178, c.panel.height - 69, 28, 12, 500, p->unreadable || p->unsaved ? accent : muted, status);
    label(c, 18, c.panel.height - 37, 26, 11.5f, 500, muted,
          s->count ? "Tab  Select      Arrows  Adjust      Esc  Close"
                   : "A  All materials       D  Dock       Esc  Close");
}

void mzt_now_studio_draw(mzt_now_studio *s, const umber_studio_canvas_ops *ops) {
    if (!mzt_now_studio_active(s) || !ops) {
        return;
    }
    if (s->selected && !gw_resolve(s->view, s->target.id, &s->target)) {
        s->dragging = false;
        select_target(s, NULL);
        apply(s);
    }
    panel p = placement(s);
    float d = p.scale;
    if (d <= 0) {
        return;
    }
    if (s->selected) {
        gw_box box = s->target.box;
        ops->border(ops->user, box.x, box.y, box.w, box.h, 2 * d, 8 * d, accent);
    }
    canvas c = {p, ops};
    if (ops->shadow) {
        ops->shadow(ops->user, p.x, p.y + 5 * d, WIDTH * d, p.height * d, 16 * d, 22 * d, MZT_RGBA(0, 0, 0, 156));
    }
    fill(c, 0, 0, WIDTH, p.height, 16, base);
    ops->border(ops->user, p.x, p.y, WIDTH * d, p.height * d, d, 16 * d, MZT_RGBA(255, 222, 185, 66));
    label(c, 18, 12, 28, 11, 700, accent, s->style == GW_GLASS ? "STUDIO   /   GLASSWAVE" : "STUDIO   /   SLEEVE");
    if (ops->clip) {
        const int32_t clip[] = {(int32_t)p.x, (int32_t)p.y, (int32_t)(236 * d), (int32_t)(75 * d)};
        ops->clip(ops->user, clip);
    }
    const char *title = s->selected ? s->target.label : "All materials";
    label(c, 18, 44, 28, strlen(title) > 18 ? 15 : 19, 650, ink, title);
    if (ops->clip) {
        ops->clip(ops->user, NULL);
    }
    label(c, 18, 70, 19, 12, 450, muted,
          !s->count     ? "No material here. Pick a surface or All."
          : s->selected ? "Changes apply across this style"
                        : "Pick a surface to focus its controls");
    for (int row = 0; row < s->count; ++row) {
        draw_slider(c, s, row);
    }
    draw_buttons(c, s);
}
