#include "input.h"

#include <math.h>
#include <string.h>

typedef struct interaction {
    gw_input *input;
    const gw_layout *layout;
    const gw_frame *frame;
    gw_slider_positions sliders;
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
    if (in->held >= 0 && in->pointer == SDL_TOUCH_MOUSEID) {
        in->hover = -1;
    }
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
    case GW_ADJUST: {
        const gw_layout *l = ui.layout;
        if (slot < 0 || (size_t)slot >= sizeof l->adjustments / sizeof *l->adjustments) {
            return false;
        }
        const char *id = l->adjustment_ids[slot];
        return *id && memchr(id, '\0', sizeof l->adjustment_ids[slot]) && l->adjustments[slot] >= 0 &&
               l->adjustments[slot] <= 1;
    }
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
    if (c->action == GW_ADJUST && !(c->rect.w > 0 && c->rect.h > 0 && isfinite(c->rect.w) && isfinite(c->rect.h))) {
        return false;
    }
    return c->enabled && available(ui, c->action, c->slot) && (!slider(c->action) || rail(ui.layout, c->action).w > 0);
}

static bool inside(gw_box b, float x, float y) {
    return x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h;
}

static bool disc(gw_box b, float x, float y) {
    return hypotf(x - (b.x + b.w / 2), y - (b.y + b.h / 2)) <= fminf(b.w, b.h) / 2;
}

static bool card_face(const gw_layout *l, const gw_control *c, float x, float y) {
    if (c->slot < 1 || c->slot > GW_NEXT) {
        return false;
    }
    gw_box cover = l->covers[c->slot - 1];
    if (inside(cover, x, y)) {
        return true;
    }
    if (l->carousel) {
        return y >= c->rect.y + c->rect.h - 30 * l->scale;
    }
    return l->portrait ? y >= cover.y + cover.h : x >= cover.x + cover.w;
}

int gw_input_pick(const gw_layout *l, gw_slider_positions sliders, float x, float y) {
    /* The rail, Play face, queue sleeves and icons paint over authored knobs.
     * Extra touch padding applies only when no physical control occupies the point. */
    int knob = -1, track = -1, play = -1;
    for (int i = 0; i < l->n; ++i) {
        const gw_control *c = &l->control[i];
        if (!inside(c->rect, x, y)) {
            continue;
        }
        switch (c->action) {
        case GW_ADJUST:
            if (disc(c->rect, x, y)) {
                knob = i;
            }
            break;
        case GW_TOGGLE:
            if (disc(c->rect, x, y)) {
                play = i;
            }
            break;
        case GW_PLAY:
            if (card_face(l, c, x, y)) {
                return i;
            }
            break;
        case GW_VOLUME:
        case GW_SEEK: {
            gw_box b = rail(l, c->action);
            bool level = c->action == GW_VOLUME;
            float cx = b.x + (level ? sliders.volume : sliders.progress) * b.w;
            float radius = (level ? 11.f : 8.f) * l->scale;
            if (inside(b, x, y) || hypotf(x - cx, y - (b.y + b.h / 2)) <= radius) {
                track = i;
            }
            break;
        }
        case GW_SWITCH:
        case GW_QUEUE:
            return i;
        case GW_EXIT:
        case GW_MOTION:
        case GW_LIKE:
        case GW_SHUFFLE:
        case GW_PREVIOUS:
        case GW_FORWARD:
        case GW_REPEAT: {
            gw_box b = c->rect;
            float extent = c->action == GW_EXIT || c->action == GW_MOTION || c->action == GW_LIKE ? 13 : 18;
            if (fmaxf(fabsf(x - b.x - b.w / 2), fabsf(y - b.y - b.h / 2)) <= extent * l->scale) {
                return i;
            }
            break;
        }
        case GW_NONE:
        case GW_MOVE:
            break;
        }
    }
    return play >= 0 ? play : track >= 0 ? track : knob;
}

static gw_slider_positions positions(const gw_frame *f) {
    return (gw_slider_positions){
        .progress = f->duration > 0 ? (float)fraction(f->elapsed / f->duration) : 0,
        .volume = (float)fraction(f->volume),
    };
}

static int pick(interaction ui, float x, float y) {
    int index = gw_input_pick(ui.layout, ui.sliders, x, y);
    if (index >= 0) {
        return index;
    }
    for (int i = 0; i < ui.layout->n; ++i) {
        const gw_control *c = &ui.layout->control[i];
        if (c->action != GW_ADJUST && inside(c->rect, x, y)) {
            return i;
        }
    }
    return -1;
}

static int hit(interaction ui, float x, float y) {
    int index = pick(ui, x, y);
    return enabled(ui, index) ? index : -1;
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
    in->focus_slot = index < 0 ? -1 : ui.layout->control[index].slot;
    if (in->focus_action == GW_PLAY) {
        memcpy(in->focus_id, ui.frame->tracks[in->focus_slot].id, sizeof in->focus_id);
    } else if (in->focus_action == GW_ADJUST) {
        const gw_layout *l = ui.layout;
        memcpy(in->focus_id, l->adjustment_ids[in->focus_slot], sizeof *l->adjustment_ids);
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
        if (c->action == GW_PLAY && strcmp(in->focus_id, ui.frame->tracks[c->slot].id)) {
            continue;
        }
        if (c->action == GW_ADJUST &&
            (in->focus_slot != c->slot || strcmp(in->focus_id, ui.layout->adjustment_ids[c->slot]))) {
            continue;
        }
        return i;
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
    if (in->focus != in->held || !enabled(ui, in->held) || in->held_width != l->width || in->held_height != l->height) {
        return false;
    }
    const gw_control *c = &l->control[in->held];
    if (in->held_action != c->action || in->held_slot != c->slot || !same_box(in->held_rect, c->rect)) {
        return false;
    }
    if (c->action == GW_ADJUST) {
        return focused(ui) == in->held;
    }
    if (in->epoch != f->epoch || in->revision != f->revision ||
        strncmp(in->id, f->count > 0 ? f->tracks[0].id : "", sizeof in->id)) {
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

static bool validate(interaction ui) {
    gw_input *input = ui.input;
    int held = input->held;
    int hover = input->hover;
    int index = input->focus;
    if (!valid_layout(ui.layout)) {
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
        if (input->hover >= 0) {
            input->hover = hit(ui, input->x, input->y);
        }
    }
    return held != input->held || hover != input->hover || index != input->focus;
}

bool gw_input_validate(gw_input *input, const gw_layout *layout, const gw_frame *frame) {
    return validate((interaction){.input = input, .layout = layout, .frame = frame, .sliders = positions(frame)});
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
    if (c->action == GW_ADJUST) {
        in->preview = l->adjustments[c->slot];
    } else if (slider(c->action)) {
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

static gw_intent adjust(int slot, double value, double delta) {
    double next = fraction(value + delta);
    if (!isfinite(delta) || next == value) {
        return (gw_intent){0};
    }
    return (gw_intent){.action = GW_ADJUST, .slot = slot, .value = next};
}

static void turn(interaction ui, float x, float y, gw_intent *out) {
    gw_input *in = ui.input;
    double distance = ((double)x - in->x) - ((double)y - in->y);
    double travel = 160 * fmax(.01, ui.layout->scale);
    if (SDL_GetModState() & SDL_KMOD_SHIFT) {
        travel *= 10;
    }
    *out = adjust(in->held_slot, in->preview, distance / travel);
    if (out->action == GW_ADJUST) {
        in->drag = true;
        in->preview = out->value;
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
    return (gw_intent){.action = action, .slot = slot, .value = action == GW_SWITCH ? -1 : 0};
}

static void release(interaction ui, gw_intent *out) {
    gw_input *in = ui.input;
    if (in->held_action == GW_ADJUST) {
        cancel(in);
        return;
    }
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
    }
    cancel(in);
}

static bool pointer_event(interaction ui, const SDL_Event *e, float sx, float sy, gw_intent *out) {
    gw_input *in = ui.input;
    bool touch = e->type == SDL_EVENT_FINGER_DOWN || e->type == SDL_EVENT_FINGER_MOTION ||
                 e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED;
    bool down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_FINGER_DOWN;
    bool up = e->type == SDL_EVENT_MOUSE_BUTTON_UP || e->type == SDL_EVENT_FINGER_UP;
    SDL_MouseID which = SDL_TOUCH_MOUSEID;
    float x, y;
    if (touch) {
        if (e->tfinger.touchID == SDL_MOUSE_TOUCHID ||
            (!down && (in->held < 0 || in->touch_id != e->tfinger.touchID || in->finger_id != e->tfinger.fingerID))) {
            return false;
        }
        x = e->tfinger.x * ui.layout->width;
        y = e->tfinger.y * ui.layout->height;
    } else {
        bool motion = e->type == SDL_EVENT_MOUSE_MOTION;
        which = motion ? e->motion.which : e->button.which;
        if (which == SDL_TOUCH_MOUSEID || (!motion && e->button.button != SDL_BUTTON_LEFT) || (up && in->held < 0)) {
            return false;
        }
        x = (motion ? e->motion.x : e->button.x) * sx;
        y = (motion ? e->motion.y : e->button.y) * sy;
    }
    if (in->held >= 0 && (in->pointer != which || down)) {
        return false;
    }
    if (e->type == SDL_EVENT_FINGER_CANCELED || !isfinite(x) || !isfinite(y) || (!touch && (sx <= 0 || sy <= 0))) {
        bool active = in->held >= 0 || in->hover >= 0;
        cancel(in);
        in->hover = -1;
        return active;
    }
    int hover = hit(ui, x, y);
    bool moved = x != in->x || y != in->y;
    bool changed = in->keyboard || in->hover != hover || (moved && (in->held >= 0 || hover >= 0));
    if (in->held_action == GW_ADJUST && moved) {
        turn(ui, x, y, out);
    }
    in->x = x;
    in->y = y;
    in->hover = hover;
    in->keyboard = false;
    if (down) {
        changed = changed || in->focus != hover || hover >= 0;
        press(ui, which);
        if (touch) {
            in->touch_id = e->tfinger.touchID;
            in->finger_id = e->tfinger.fingerID;
        }
    }
    if (in->held >= 0) {
        drag(ui);
        if (up && in->held >= 0) {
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

static gw_intent wheel(interaction ui, const SDL_Event *e, float sx, float sy) {
    float x = e->wheel.mouse_x * sx, y = e->wheel.mouse_y * sy;
    if (!isfinite(x) || !isfinite(y) || sx <= 0 || sy <= 0) {
        return (gw_intent){0};
    }
    double direction = e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1;
    double steps = direction * e->wheel.y;
    int index = pick(ui, x, y);
    if (index >= 0 && ui.layout->control[index].action == GW_ADJUST) {
        if (!enabled(ui, index)) {
            return (gw_intent){0};
        }
        int slot = ui.layout->control[index].slot;
        return adjust(slot, ui.layout->adjustments[slot], steps * ((SDL_GetModState() & SDL_KMOD_SHIFT) ? .005 : .05));
    }
    return step(ui, GW_VOLUME, steps);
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
    if (ui.input->focus_action == GW_ADJUST) {
        int slot = ui.input->focus_slot;
        double value = ui.layout->adjustments[slot];
        double delta = shift ? .005 : .05;
        switch (key) {
        case SDLK_LEFT:
        case SDLK_DOWN:
            return adjust(slot, value, -delta);
        case SDLK_RIGHT:
        case SDLK_UP:
            return adjust(slot, value, delta);
        case SDLK_HOME:
            return adjust(slot, value, -value);
        case SDLK_END:
            return adjust(slot, value, 1 - value);
        case SDLK_SPACE:
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
            return (gw_intent){0};
        default:
            break;
        }
    }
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
    case SDLK_3:
    case SDLK_4:
    case SDLK_V:
        if (shortcut(ui, GW_SWITCH)) {
            return (gw_intent){
                .action = GW_SWITCH,
                .value = key == SDLK_1   ? GW_GLASS
                         : key == SDLK_2 ? GW_SLEEVE
                         : key == SDLK_3 ? GW_GROOVE
                         : key == SDLK_4 ? GW_AURORA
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
    if (arrow && !e->repeat) {
        in->adjustment_repeat = in->focus_action == GW_ADJUST;
    }
    if ((e->mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) ||
        (e->repeat && (!arrow || ((shift || in->adjustment_repeat) && in->focus_action != GW_ADJUST)))) {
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
    return gw_input_event_at(input, layout, frame, positions(frame), e, sx, sy, out);
}

bool gw_input_event_at(gw_input *input, const gw_layout *layout, const gw_frame *frame, gw_slider_positions sliders,
                       const SDL_Event *e, float sx, float sy, gw_intent *out) {
    *out = (gw_intent){0};
    interaction ui = {.input = input, .layout = layout, .frame = frame, .sliders = sliders};
    bool held = input->held >= 0;
    bool adjusting = input->focus_action == GW_ADJUST;
    bool changed = validate(ui);
    if (!valid_layout(layout)) {
        return changed;
    }
    switch (e->type) {
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        return pointer_event(ui, e, sx, sy, out) || changed;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!held) {
            *out = wheel(ui, e, sx, sy);
        }
        return out->action != GW_NONE || changed;
    case SDL_EVENT_KEY_DOWN:
        if (((held && input->held < 0) || (adjusting && input->focus < 0)) && e->key.key != SDLK_F11 &&
            e->key.key != SDLK_TAB) {
            input->adjustment_repeat = adjusting;
            return true;
        }
        return key_event(ui, &e->key, out) || changed;
    case SDL_EVENT_MOUSE_REMOVED:
        if (input->held >= 0 && input->pointer != SDL_TOUCH_MOUSEID && input->pointer == e->mdevice.which) {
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
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_QUIT:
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
