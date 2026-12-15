#include "now_access.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha256.h"

typedef struct control_text {
    char id[96];
    char name[sizeof(((gw_control *)0)->name)];
    char description[320];
    char value[64];
} control_text;

struct mzt_now_access {
    const gw_layout *layout;
    const gw_input *input;
    const gw_frame *frame;
    mzt_now_send_key send;
    void *context;

    gw_layout drawn;
    gw_frame state;
    int focus, held;
    ush_access_tree tree;
    ush_access_node nodes[GW_MAX_CONTROLS + 3];
    int controls[GW_MAX_CONTROLS + 3];
    control_text text[GW_MAX_CONTROLS];
    char title[sizeof(((gw_track *)0)->title)], byline[400];
};

mzt_now_access *mzt_now_access_create(void) {
    return calloc(1, sizeof(mzt_now_access));
}

void mzt_now_access_destroy(mzt_now_access *access) {
    free(access);
}

static bool same_box(gw_box a, gw_box b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static int seconds(double t) {
    return isfinite(t) && t >= 0 && t <= INT32_MAX ? (int)t : -1;
}

static int percent(float volume) {
    return isfinite(volume) ? (int)lround(fmax(0, fmin(1, volume)) * 100) : -1;
}

/* Public changes and action preconditions invalidate inspection. Spectrum,
 * image uploads, hover and fractional playback ticks have no semantic effect. */
static bool current(const mzt_now_access *a) {
    const gw_layout *l = a->layout;
    const gw_layout *old = &a->drawn;
    const gw_frame *f = a->frame;
    const gw_frame *prev = &a->state;
    if (!a->tree.count || l->n != old->n || l->visible != old->visible || l->width != old->width ||
        l->height != old->height || !same_box(l->track, old->track) || !same_box(l->volume, old->volume) ||
        !same_box(l->hero, old->hero) || !same_box(l->byline, old->byline) || f->epoch != prev->epoch ||
        f->revision != prev->revision || f->count != prev->count || f->connected != prev->connected ||
        f->playing != prev->playing || f->shuffle != prev->shuffle || f->repeat != prev->repeat ||
        f->liked != prev->liked || f->can_like != prev->can_like || f->can_seek != prev->can_seek ||
        f->can_move != prev->can_move || f->can_volume != prev->can_volume ||
        seconds(f->elapsed) != seconds(prev->elapsed) || seconds(f->duration) != seconds(prev->duration) ||
        percent(f->volume) != percent(prev->volume)) {
        return false;
    }
    for (int i = 0; i < l->n; ++i) {
        const gw_control *c = &l->control[i];
        const gw_control *d = &old->control[i];
        if (c->enabled != d->enabled || c->action != d->action || c->slot != d->slot || !same_box(c->rect, d->rect) ||
            strncmp(c->name, d->name, sizeof c->name)) {
            return false;
        }
    }
    for (int i = 0; i < f->count; ++i) {
        const gw_track *t = &f->tracks[i];
        const gw_track *p = &prev->tracks[i];
        if (strncmp(t->id, p->id, sizeof t->id) || strncmp(t->title, p->title, sizeof t->title) ||
            strncmp(t->artist, p->artist, sizeof t->artist) || strncmp(t->album, p->album, sizeof t->album)) {
            return false;
        }
    }
    return true;
}

/* A fixed-size label can end in a partial UTF-8 sequence. */
static void clean(char *s) {
    const char *cursor = s;
    size_t left = strlen(s);
    while (left) {
        size_t pos = (size_t)(cursor - s);
        if (SDL_StepUTF8(&cursor, &left) == SDL_INVALID_UNICODE_CODEPOINT && cursor == s + pos + 1) {
            s[pos] = '?';
        }
    }
}

static void add(mzt_now_access *a, gw_box rect, int index, ush_access_node node) {
    double x = ceil(fmax(0, rect.x)), y = ceil(fmax(0, rect.y));
    double right = floor(fmin(a->tree.width, (double)rect.x + rect.w));
    double bottom = floor(fmin(a->tree.height, (double)rect.y + rect.h));
    if (!(x < right && y < bottom)) {
        return;
    }
    node.x = (int32_t)x;
    node.y = (int32_t)y;
    node.width = (int32_t)(right - x);
    node.height = (int32_t)(bottom - y);
    node.parent_id = a->tree.count ? "now/window" : "";
    if (!node.value) {
        node.value = "";
    }
    if (!node.description) {
        node.description = "";
    }
    a->controls[a->tree.count] = index;
    a->nodes[a->tree.count++] = node;
}

static void metadata(mzt_now_access *a) {
    const gw_track *t = &a->state.tracks[0];
    const char *title = !a->state.connected  ? "Disconnected"
                        : a->state.count     ? t->title
                        : a->state.can_start ? "Ready to play"
                                             : "Nothing playing";
    SDL_strlcpy(a->title, *title ? title : "Untitled", sizeof a->title);
    clean(a->title);
    add(a, a->drawn.hero, -1,
        (ush_access_node){
            .id = "now/title",
            .role = "heading",
            .name = a->title,
            .flags = USH_ACCESS_ENABLED,
        });
    if (a->state.count && (*t->artist || *t->album)) {
        snprintf(a->byline, sizeof a->byline, "%s%s%s", t->artist, *t->album && *t->artist ? ", " : "", t->album);
        clean(a->byline);
        add(a, a->drawn.byline, -1,
            (ush_access_node){
                .id = "now/byline",
                .role = "label",
                .name = a->byline,
                .flags = USH_ACCESS_ENABLED,
            });
    }
}

static void occurrence(control_text *text, const gw_frame *f, int slot, bool enabled) {
    const gw_track *t = &f->tracks[slot];
    if (enabled) {
        char key[sizeof t->id + 24], digest[65];
        int n = snprintf(key, sizeof key, "%" PRIu64 ":%s", f->epoch, t->id);
        mzt_sha256_hex((const uint8_t *)key, (size_t)n, digest);
        snprintf(text->id, sizeof text->id, "now/play[%s]", digest);
    } else {
        snprintf(text->id, sizeof text->id, "now/unavailable[%d]", slot);
    }
    snprintf(text->description, sizeof text->description, "%s %d%s%s%s", f->shuffle ? "Queue" : "Up next", slot,
             *t->artist ? ", " : "", t->artist,
             enabled && f->can_move ? ". Shift+Left or Shift+Right moves this track." : "");
    clean(text->description);
}

static void slider(control_text *text, gw_action action, const gw_frame *f, bool enabled) {
    const char *hint;
    char value[sizeof text->value];
    if (action == GW_SEEK) {
        int pos = seconds(f->elapsed), duration = seconds(f->duration);
        snprintf(value, sizeof value, "%d:%02d of %d:%02d", pos / 60, pos % 60, duration / 60, duration % 60);
        hint = "Activate to advance five seconds. Left and Right seek.";
    } else {
        snprintf(value, sizeof value, "%d%%", percent(f->volume));
        hint = "Activate to raise by five percent. Down and Up adjust volume.";
    }
    /* The native bridge exposes descriptions but omits the protocol value field. */
    SDL_strlcpy(text->value, value, sizeof text->value);
    snprintf(text->description, sizeof text->description, "%s. %s", value, enabled ? hint : "Unavailable.");
}

static bool add_control(mzt_now_access *a, int index, bool enabled) {
    static const char *const ids[GW_MOVE + 1] = {
        [GW_EXIT] = "now/exit",       [GW_SWITCH] = "now/switch",     [GW_MOTION] = "now/motion",
        [GW_QUEUE] = "now/queue",     [GW_VOLUME] = "now/volume",     [GW_LIKE] = "now/like",
        [GW_SHUFFLE] = "now/shuffle", [GW_PREVIOUS] = "now/previous", [GW_TOGGLE] = "now/toggle",
        [GW_FORWARD] = "now/next",    [GW_REPEAT] = "now/repeat",     [GW_SEEK] = "now/seek",
    };
    const gw_control *c = &a->drawn.control[index];
    const gw_frame *f = &a->state;
    control_text *text = &a->text[index];
    *text = (control_text){0};
    SDL_strlcpy(text->name, c->name, sizeof text->name);
    clean(text->name);
    ush_access_node node = {
        .role = "button",
        .name = text->name,
        .description = text->description,
        .value = text->value,
    };
    bool valid_value = c->action == GW_VOLUME
                           ? percent(f->volume) >= 0
                           : c->action != GW_SEEK || (seconds(f->duration) >= 0 && seconds(f->elapsed) >= 0);
    if (enabled && valid_value) {
        node.actions = USH_ACCESS_ACTIVATE | USH_ACCESS_FOCUS;
        node.flags = USH_ACCESS_ENABLED | USH_ACCESS_FOCUSABLE;
        if (a->focus == index) {
            node.flags |= USH_ACCESS_FOCUSED;
        }
    }
    if (c->action == GW_PLAY) {
        if (c->slot <= 0 || c->slot >= f->count) {
            return false;
        }
        occurrence(text, f, c->slot, enabled);
        node.id = text->id;
        node.role = "row";
    } else if ((unsigned)c->action <= GW_MOVE && ids[c->action]) {
        node.id = ids[c->action];
    } else {
        return false;
    }
    if (c->action == GW_SEEK || c->action == GW_VOLUME) {
        node.role = "slider";
        if (valid_value && f->connected) {
            slider(text, c->action, f, enabled);
        } else {
            node.description = "Unavailable.";
        }
    } else if (c->action == GW_SHUFFLE || c->action == GW_LIKE) {
        node.flags |= USH_ACCESS_CHECKABLE;
        if (c->action == GW_LIKE ? f->liked : f->shuffle) {
            node.flags |= USH_ACCESS_CHECKED;
        }
    } else if (c->action == GW_REPEAT) {
        node.value = f->repeat == 0 ? "Off" : f->repeat == 1 ? "All" : "One";
    }
    for (size_t i = 0; i < a->tree.count; ++i) {
        if (!strcmp(node.id, a->nodes[i].id)) {
            return false;
        }
    }
    add(a, c->rect, index, node);
    return true;
}

static SDL_Event key_down(SDL_Keycode key, bool shift) {
    return (SDL_Event){.key = {
                           .type = SDL_EVENT_KEY_DOWN,
                           .down = true,
                           .key = key,
                           .mod = shift ? SDL_KMOD_SHIFT : SDL_KMOD_NONE,
                       }};
}

/* Ask the real keyboard traversal which controls are reachable. It owns
 * connection checks, queue occurrence uniqueness and slider availability. */
static void reachable(const gw_layout *layout, const gw_frame *frame, bool enabled[GW_MAX_CONTROLS]) {
    gw_input probe;
    gw_input_reset(&probe);
    SDL_Event tab = key_down(SDLK_TAB, false);
    for (int i = 0; i < layout->n; ++i) {
        gw_intent ignored;
        if (!gw_input_event(&probe, layout, frame, &tab, 1, 1, &ignored) || probe.focus < 0 || enabled[probe.focus]) {
            break;
        }
        enabled[probe.focus] = true;
    }
}

const ush_access_tree *mzt_now_access_build(mzt_now_access *a, const gw_layout *layout, const gw_input *input,
                                            const gw_frame *frame, mzt_now_send_key send, void *context) {
    if (!a) {
        return NULL;
    }
    if (!layout || !input || !frame || !send || layout->n <= 0 || layout->n > GW_MAX_CONTROLS || layout->visible < 0 ||
        layout->visible > GW_NEXT || frame->count < 0 || frame->count > GW_TRACKS ||
        !(layout->width >= 1 && layout->height >= 1 && (double)layout->width <= INT32_MAX &&
          (double)layout->height <= INT32_MAX)) {
        a->tree.count = 0;
        return NULL;
    }
    a->layout = layout;
    a->frame = frame;
    a->input = input;
    a->send = send;
    a->context = context;
    if (a->focus == input->focus && a->held == input->held && current(a)) {
        return &a->tree;
    }
    a->drawn = *layout;
    a->state = *frame;
    a->focus = input->focus;
    a->held = input->held;
    for (int i = 0; i < GW_TRACKS; ++i) {
        gw_track *t = &a->state.tracks[i];
        t->rgba = NULL;
        t->title[sizeof t->title - 1] = '\0';
        t->artist[sizeof t->artist - 1] = '\0';
        t->album[sizeof t->album - 1] = '\0';
    }
    a->tree = (ush_access_tree){
        .nodes = a->nodes,
        .revision = a->tree.revision + 1,
        .width = (int32_t)layout->width,
        .height = (int32_t)layout->height,
        .application = "Muzaiten",
        .screen = "now-playing",
        .at_rest = a->held < 0,
    };
    add(a, (gw_box){.w = layout->width, .h = layout->height}, -1,
        (ush_access_node){
            .id = "now/window",
            .role = "window",
            .name = "Now Playing",
            .flags = USH_ACCESS_ENABLED,
        });
    metadata(a);
    bool enabled[GW_MAX_CONTROLS] = {0};
    reachable(layout, frame, enabled);
    for (int i = 0; i < layout->n; ++i) {
        a->drawn.control[i].name[sizeof a->drawn.control[i].name - 1] = '\0';
        if (!add_control(a, i, enabled[i])) {
            a->tree.count = 0;
            return NULL;
        }
    }
    return &a->tree;
}

static const char *send_key(mzt_now_access *a, const char *name, bool *redraw) {
    static const struct {
        const char *name;
        SDL_Keycode key;
    } keys[] = {
        {"Escape", SDLK_ESCAPE}, {"Tab", SDLK_TAB}, {"Enter", SDLK_RETURN}, {"Space", SDLK_SPACE}, {"Left", SDLK_LEFT},
        {"Right", SDLK_RIGHT},   {"Up", SDLK_UP},   {"Down", SDLK_DOWN},    {"F11", SDLK_F11},     {"v", SDLK_V},
    };
    if (!name) {
        return "missing";
    }
    bool shift = !strncmp(name, "Shift+", 6);
    if (shift) {
        name += 6;
    }
    for (size_t i = 0; i < sizeof keys / sizeof *keys; ++i) {
        if (!strcmp(name, keys[i].name)) {
            SDL_Event event = key_down(keys[i].key, shift);
            *redraw = a->send(a->context, &event);
            return *redraw ? NULL : "inactive";
        }
    }
    return "bad-argument";
}

static bool focused(const mzt_now_access *a, int index) {
    const gw_input *input = a->input;
    const gw_control *c = &a->drawn.control[index];
    if (!input->keyboard || input->focus != index || input->focus_action != c->action) {
        return false;
    }
    return c->action != GW_PLAY || (input->focus_epoch == a->state.epoch &&
                                    !strncmp(input->focus_id, a->state.tracks[c->slot].id, sizeof input->focus_id));
}

static const char *target(mzt_now_access *a, int index, bool activate, bool *redraw) {
    if (index < 0 || a->input->held >= 0) {
        return "inactive";
    }
    SDL_Event tab = key_down(SDLK_TAB, false);
    for (int i = 0; !focused(a, index); ++i) {
        if (i == a->drawn.n || !a->send(a->context, &tab)) {
            return "inactive";
        }
        *redraw = true;
        if (a->input->held >= 0 || !current(a)) {
            return "unavailable";
        }
    }
    *redraw = true;
    if (!activate) {
        return NULL;
    }
    SDL_Event enter = key_down(SDLK_RETURN, false);
    return a->send(a->context, &enter) ? NULL : "inactive";
}

const char *mzt_now_access_action(mzt_now_access *a, const ush_access_tree *published, const ush_access_request *r,
                                  bool *redraw) {
    *redraw = false;
    if (!r || !r->op) {
        return "malformed";
    }
    if (!a || !published || published->nodes != a->nodes || r->revision != published->revision || !current(a) ||
        a->focus != a->input->focus || a->held != a->input->held) {
        return "unavailable";
    }
    if (!strcmp(r->op, "act.key")) {
        return send_key(a, r->key, redraw);
    }
    bool activate = !strcmp(r->op, "act.activate");
    if (r->physical || (!activate && strcmp(r->op, "act.focus"))) {
        return "unsupported";
    }
    if (!r->node && !r->has_point) {
        return "missing";
    }
    for (size_t i = 0; i < a->tree.count; ++i) {
        const ush_access_node *n = &a->nodes[i];
        if (r->node ? strcmp(r->node, n->id) != 0
                    : a->controls[i] < 0 ||
                          !(r->x >= n->x && r->y >= n->y && r->x < n->x + n->width && r->y < n->y + n->height)) {
            continue;
        }
        if (!(n->actions & (activate ? USH_ACCESS_ACTIVATE : USH_ACCESS_FOCUS))) {
            return "inactive";
        }
        return target(a, a->controls[i], activate, redraw);
    }
    return r->node ? "unknown-node" : "inactive";
}
