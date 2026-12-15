#include "glasswave.h"

#include <math.h>
#include <string.h>

typedef struct interaction {
    gw_input *input;
    const gw_layout *layout;
    const gw_frame *frame;
} interaction;

void gw_input_reset(gw_input *input) {
    *input = (gw_input){
        .hover = -1,
        .focus = -1,
        .held = -1,
        .target = -1,
        .x = -1,
        .y = -1,
    };
}

static void cancel(gw_input *in) {
    in->held = -1;
    in->target = -1;
    in->held_action = GW_NONE;
    in->drag = false;
    in->preview = 0;
}

static bool same_box(gw_box a, gw_box b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static bool slider(gw_action action) {
    return action == GW_SEEK || action == GW_VOLUME;
}

static gw_box rail(const gw_layout *layout, gw_action action) {
    return action == GW_SEEK ? layout->track : layout->volume;
}

static double fraction(double value) {
    return fmax(0, fmin(1, value));
}

static bool occurrence(const gw_frame *f, int slot) {
    if (slot < 0 || slot >= f->count || f->count > GW_TRACKS) {
        return false;
    }
    const char *id = f->tracks[slot].id;
    size_t size = sizeof f->tracks[slot].id;
    if (!*id || !memchr(id, '\0', size)) {
        return false;
    }
    for (int i = 0; i < f->count; ++i) {
        if (i != slot && !strncmp(f->tracks[i].id, id, size)) {
            return false;
        }
    }
    return true;
}

static bool available(interaction ui, gw_action action, int slot) {
    const gw_frame *f = ui.frame;
    switch (action) {
    case GW_NONE:
    case GW_MOVE:
        return false;
    case GW_EXIT:
    case GW_QUEUE:
    case GW_SWITCH:
    case GW_MOTION:
        return true;
    case GW_PLAY:
        return f->connected && slot > 0 && slot <= ui.layout->visible && occurrence(f, slot);
    case GW_TOGGLE:
        return f->connected && (occurrence(f, 0) || (!f->count && f->can_start));
    case GW_PREVIOUS:
    case GW_FORWARD:
        return f->connected && occurrence(f, 0);
    case GW_SHUFFLE:
    case GW_REPEAT:
        return f->connected;
    case GW_LIKE:
        return f->connected && f->can_like && occurrence(f, 0);
    case GW_VOLUME:
        return f->connected && f->can_volume;
    case GW_SEEK:
        return f->connected && f->can_seek && occurrence(f, 0) && isfinite(f->duration) && f->duration > 0;
    }
    return false;
}

static bool enabled(interaction ui, int index) {
    if (index < 0 || index >= ui.layout->n) {
        return false;
    }
    const gw_control *c = &ui.layout->control[index];
    return c->enabled && available(ui, c->action, c->slot) && (!slider(c->action) || rail(ui.layout, c->action).w > 0);
}

static int hit(interaction ui, float x, float y) {
    for (int i = 0; i < ui.layout->n; ++i) {
        gw_box r = ui.layout->control[i].rect;
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) {
            return enabled(ui, i) ? i : -1;
        }
    }
    return -1;
}

static int card(interaction ui, int slot) {
    for (int i = 0; i < ui.layout->n; ++i) {
        const gw_control *c = &ui.layout->control[i];
        if (c->action == GW_PLAY && c->slot == slot && enabled(ui, i)) {
            return i;
        }
    }
    return -1;
}

static void focus(interaction ui, int index) {
    gw_input *in = ui.input;
    in->focus = index;
    in->focus_action = index < 0 ? GW_NONE : ui.layout->control[index].action;
    in->focus_epoch = ui.frame->epoch;
    if (in->focus_action == GW_PLAY) {
        int slot = ui.layout->control[index].slot;
        memcpy(in->focus_id, ui.frame->tracks[slot].id, sizeof in->focus_id);
    }
}

static int focused(interaction ui) {
    const gw_input *in = ui.input;
    if (in->focus_action == GW_NONE || (in->focus_action == GW_PLAY && in->focus_epoch != ui.frame->epoch)) {
        return -1;
    }
    for (int i = 0; i < ui.layout->n; ++i) {
        const gw_control *c = &ui.layout->control[i];
        if (c->action != in->focus_action || !enabled(ui, i)) {
            continue;
        }
        if (c->action != GW_PLAY || !strcmp(in->focus_id, ui.frame->tracks[c->slot].id)) {
            return i;
        }
    }
    return -1;
}

/* A drop needs both endpoints to belong to the queue that was on screen at press. */
static bool same_queue(interaction ui) {
    const gw_input *in = ui.input;
    if (in->held_visible != ui.layout->visible || in->held_can_move != ui.frame->can_move ||
        (in->target >= 0 && hit(ui, in->x, in->y) != in->target)) {
        return false;
    }
    for (int i = 0; i < in->held_visible; ++i) {
        int index = card(ui, i + 1);
        if (index < 0) {
            if (in->queue_ids[i][0]) {
                return false;
            }
        } else if (!same_box(in->held_cards[i], ui.layout->control[index].rect) ||
                   strcmp(in->queue_ids[i], ui.frame->tracks[i + 1].id)) {
            return false;
        }
    }
    return true;
}

static bool current_press(interaction ui) {
    const gw_input *in = ui.input;
    const gw_layout *l = ui.layout;
    const gw_frame *f = ui.frame;
    if (in->focus != in->held || !enabled(ui, in->held) || in->epoch != f->epoch || in->revision != f->revision ||
        in->held_width != l->width || in->held_height != l->height ||
        strncmp(in->id, f->count > 0 ? f->tracks[0].id : "", sizeof in->id)) {
        return false;
    }
    const gw_control *c = &l->control[in->held];
    if (in->held_action != c->action || in->held_slot != c->slot || !same_box(in->held_rect, c->rect)) {
        return false;
    }
    if (slider(c->action)) {
        return same_box(in->held_track, rail(l, c->action));
    }
    return c->action != GW_PLAY || same_queue(ui);
}

static bool valid_layout(const gw_layout *layout) {
    return layout->n >= 0 && layout->n <= GW_MAX_CONTROLS && layout->visible >= 0 && layout->visible <= GW_NEXT;
}

bool gw_input_validate(gw_input *input, const gw_layout *layout, const gw_frame *frame) {
    interaction ui = {.input = input, .layout = layout, .frame = frame};
    int held = input->held;
    int hover = input->hover;
    int index = input->focus;
    if (!valid_layout(layout)) {
        gw_input_reset(input);
    } else {
        if (held >= 0 && !current_press(ui)) {
            cancel(input);
        }
        if (index >= 0) {
            int current = focused(ui);
            if (current != index) {
                focus(ui, current);
            }
        }
        if (hover >= 0) {
            input->hover = hit(ui, input->x, input->y);
        }
    }
    return held != input->held || hover != input->hover || index != input->focus;
}

static void press(interaction ui, SDL_MouseID pointer) {
    gw_input *in = ui.input;
    const gw_layout *l = ui.layout;
    const gw_frame *f = ui.frame;
    focus(ui, in->hover);
    if (in->hover < 0) {
        return;
    }
    const gw_control *c = &l->control[in->hover];
    in->held = in->hover;
    in->held_action = c->action;
    in->held_slot = c->slot;
    in->held_rect = c->rect;
    in->held_width = l->width;
    in->held_height = l->height;
    in->pointer = pointer;
    in->start_x = in->x;
    in->start_y = in->y;
    in->revision = f->revision;
    in->epoch = f->epoch;
    in->id[0] = '\0';
    if (f->count > 0) {
        memcpy(in->id, f->tracks[0].id, sizeof in->id);
    }
    if (slider(c->action)) {
        in->held_track = rail(l, c->action);
    } else if (c->action == GW_PLAY) {
        in->held_visible = l->visible;
        in->held_can_move = f->can_move;
        for (int i = 0; i < l->visible; ++i) {
            int index = card(ui, i + 1);
            in->queue_ids[i][0] = '\0';
            if (index >= 0) {
                in->held_cards[i] = l->control[index].rect;
                memcpy(in->queue_ids[i], f->tracks[i + 1].id, sizeof in->queue_ids[i]);
            }
        }
    }
}

static void drag(interaction ui) {
    gw_input *in = ui.input;
    if (slider(in->held_action)) {
        in->drag = true;
        in->preview = fraction((in->x - in->held_track.x) / in->held_track.w);
        return;
    }
    if (in->held_action != GW_PLAY) {
        return;
    }
    float threshold = fmaxf(4.0f, 6.0f * ui.layout->scale);
    if (!in->drag && hypotf(in->x - in->start_x, in->y - in->start_y) < threshold) {
        return;
    }
    if (!in->held_can_move) {
        cancel(in);
        return;
    }
    in->drag = true;
    in->target = in->hover >= 0 && ui.layout->control[in->hover].action == GW_PLAY ? in->hover : -1;
}

static gw_intent activate(gw_action action, int slot) {
    return (gw_intent){.action = action, .slot = slot, .value = action == GW_SWITCH ? GW_STYLES : 0};
}

static void release(interaction ui, gw_intent *out) {
    gw_input *in = ui.input;
    if (slider(in->held_action)) {
        *out = (gw_intent){.action = in->held_action, .value = in->preview};
    } else if (in->drag) {
        if (in->target >= 0 && in->target != in->held) {
            *out = (gw_intent){
                .action = GW_MOVE,
                .slot = in->held_slot,
                .target = ui.layout->control[in->target].slot,
            };
        }
    } else if (in->hover == in->held) {
        *out = activate(in->held_action, in->held_slot);
        if (in->held_action == GW_SWITCH) {
            out->value = in->x < in->held_rect.x + .56f * in->held_rect.w ? GW_GLASS : GW_SLEEVE;
        }
    }
    cancel(in);
}

static bool pointer_event(interaction ui, const SDL_Event *e, float sx, float sy, gw_intent *out) {
    gw_input *in = ui.input;
    bool motion = e->type == SDL_EVENT_MOUSE_MOTION;
    bool down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
    SDL_MouseID which = motion ? e->motion.which : e->button.which;
    if ((!motion && e->button.button != SDL_BUTTON_LEFT) || (e->type == SDL_EVENT_MOUSE_BUTTON_UP && in->held < 0) ||
        (in->held >= 0 && (in->pointer != which || down))) {
        return false;
    }
    float x = (motion ? e->motion.x : e->button.x) * sx;
    float y = (motion ? e->motion.y : e->button.y) * sy;
    if (!isfinite(x) || !isfinite(y) || sx <= 0 || sy <= 0) {
        bool active = in->held >= 0;
        cancel(in);
        return active;
    }
    int hover = hit(ui, x, y);
    bool moved = x != in->x || y != in->y;
    bool changed = in->keyboard || in->hover != hover || (moved && (in->held >= 0 || hover >= 0));
    in->x = x;
    in->y = y;
    in->hover = hover;
    in->keyboard = false;
    if (down) {
        changed = changed || in->focus != hover || hover >= 0;
        press(ui, which);
    }
    if (in->held >= 0) {
        drag(ui);
        if (e->type == SDL_EVENT_MOUSE_BUTTON_UP && in->held >= 0) {
            release(ui, out);
            return true;
        }
    }
    return changed;
}

static bool shortcut(interaction ui, gw_action action) {
    for (int i = 0; i < ui.layout->n; ++i) {
        if (ui.layout->control[i].action == action) {
            return enabled(ui, i);
        }
    }
    return available(ui, action, 0);
}

static gw_intent step(interaction ui, gw_action action, double direction) {
    const gw_frame *f = ui.frame;
    if (!shortcut(ui, action) || !isfinite(direction) || direction == 0) {
        return (gw_intent){0};
    }
    double value = action == GW_SEEK ? (f->elapsed + direction * 5) / f->duration : f->volume + direction * .05;
    if (!isfinite(value)) {
        return (gw_intent){0};
    }
    return (gw_intent){.action = action, .value = fraction(value)};
}

static void advance_focus(interaction ui, int direction) {
    int n = ui.layout->n;
    int index = ui.input->focus;
    if (index < 0 && direction < 0) {
        index = 0;
    }
    for (int i = 0; i < n; ++i) {
        index = (index + direction + n) % n;
        if (enabled(ui, index)) {
            focus(ui, index);
            return;
        }
    }
}

static gw_intent move_focused(interaction ui, int delta) {
    if (ui.input->focus_action == GW_PLAY && ui.frame->can_move) {
        int slot = ui.layout->control[ui.input->focus].slot;
        if (card(ui, slot + delta) >= 0) {
            return (gw_intent){.action = GW_MOVE, .slot = slot, .target = slot + delta};
        }
    }
    return (gw_intent){0};
}

static gw_intent key_action(interaction ui, SDL_Keycode key, bool shift) {
    switch (key) {
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
        if (ui.input->focus >= 0) {
            const gw_control *c = &ui.layout->control[ui.input->focus];
            return slider(c->action) ? step(ui, c->action, shift ? -1 : 1) : activate(c->action, c->slot);
        }
        break;
    case SDLK_LEFT:
    case SDLK_RIGHT:
        if (shift) {
            return move_focused(ui, key == SDLK_RIGHT ? 1 : -1);
        }
        return step(ui, GW_SEEK, key == SDLK_RIGHT ? 1 : -1);
    case SDLK_UP:
    case SDLK_DOWN:
        return step(ui, GW_VOLUME, key == SDLK_UP ? 1 : -1);
    case SDLK_ESCAPE:
    case SDLK_F11:
        return activate(GW_EXIT, 0);
    case SDLK_1:
    case SDLK_2:
    case SDLK_V:
        if (shortcut(ui, GW_SWITCH)) {
            return (gw_intent){
                .action = GW_SWITCH,
                .value = key == SDLK_1   ? GW_GLASS
                         : key == SDLK_2 ? GW_SLEEVE
                                         : GW_STYLES,
            };
        }
        break;
    default:
        break;
    }
    static const struct {
        SDL_Keycode key;
        gw_action action;
    } bindings[] = {
        {SDLK_SPACE, GW_TOGGLE}, {SDLK_P, GW_PREVIOUS}, {SDLK_N, GW_FORWARD}, {SDLK_Q, GW_QUEUE}, {SDLK_M, GW_MOTION},
    };
    for (size_t i = 0; i < sizeof bindings / sizeof *bindings; ++i) {
        if (bindings[i].key == key && shortcut(ui, bindings[i].action)) {
            return activate(bindings[i].action, 0);
        }
    }
    return (gw_intent){0};
}

static bool key_event(interaction ui, const SDL_KeyboardEvent *e, gw_intent *out) {
    gw_input *in = ui.input;
    bool shift = (e->mod & SDL_KMOD_SHIFT) != 0;
    bool arrow = e->key == SDLK_LEFT || e->key == SDLK_RIGHT || e->key == SDLK_DOWN || e->key == SDLK_UP;
    if ((e->mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) || (e->repeat && (!arrow || shift))) {
        return false;
    }
    if (in->held >= 0) {
        if (e->key != SDLK_ESCAPE && e->key != SDLK_TAB && e->key != SDLK_F11) {
            return false;
        }
        cancel(in);
        if (e->key == SDLK_ESCAPE) {
            return true;
        }
    }
    if (e->key == SDLK_TAB) {
        advance_focus(ui, shift ? -1 : 1);
    } else {
        *out = key_action(ui, e->key, shift);
        if (out->action == GW_NONE) {
            return false;
        }
    }
    in->keyboard = true;
    in->hover = -1;
    return true;
}

bool gw_input_event(gw_input *input, const gw_layout *layout, const gw_frame *frame, const SDL_Event *e, float sx,
                    float sy, gw_intent *out) {
    *out = (gw_intent){0};
    interaction ui = {.input = input, .layout = layout, .frame = frame};
    bool held = input->held >= 0;
    bool changed = gw_input_validate(input, layout, frame);
    if (!valid_layout(layout)) {
        return changed;
    }
    switch (e->type) {
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        return pointer_event(ui, e, sx, sy, out) || changed;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!held) {
            double direction = e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1;
            *out = step(ui, GW_VOLUME, direction * e->wheel.y);
        }
        return out->action != GW_NONE || changed;
    case SDL_EVENT_KEY_DOWN:
        if (held && input->held < 0 && e->key.key != SDLK_F11 && e->key.key != SDLK_TAB) {
            return true;
        }
        return key_event(ui, &e->key, out) || changed;
    case SDL_EVENT_MOUSE_REMOVED:
        if (input->held >= 0 && input->pointer == e->mdevice.which) {
            cancel(input);
            input->hover = -1;
            return true;
        }
        return changed;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        changed = changed || input->hover >= 0 || input->target >= 0;
        input->hover = -1;
        input->target = -1;
        return changed;
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        changed = changed || held || input->hover >= 0;
        cancel(input);
        input->hover = -1;
        return changed;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        out->action = GW_EXIT;
        gw_input_reset(input);
        return true;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
        changed = changed || held || input->hover >= 0 || input->focus >= 0;
        gw_input_reset(input);
        return changed;
    default:
        return changed;
    }
}
