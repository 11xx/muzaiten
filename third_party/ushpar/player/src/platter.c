#include "platter.h"

#include <math.h>
#include <string.h>

static const double turn = 2 * SDL_PI_D;

void gw_platter_tune(gw_platter *p, double rpm, double gearing, double friction) {
    rpm = fmax(8, fmin(78, rpm));
    gearing = fmax(1, fmin(30, gearing));
    friction = fmax(3, fmin(18, friction));
    if (p->rpm == rpm && p->gearing == gearing && p->friction == friction) {
        return;
    }
    usp_gesture_config cfg = usp_gesture_default_config();
    cfg.seconds_per_turn = gearing;
    cfg.coast_friction = friction;
    cfg.tap_max_duration_sec = .5;
    cfg.external_seek_tolerance = .75;
    if (usp_gesture_sample_at(&p->gesture, p->stamp, false).active) {
        p->velocity = 0;
    }
    usp_gesture_init(&p->gesture, &cfg);
    p->rpm = rpm;
    p->gearing = gearing;
    p->friction = friction;
    p->held = false;
    p->raw = 0;
}

bool gw_platter_captured(const gw_platter *p) {
    return p->held && !p->touch;
}

bool gw_platter_needs_frame(const gw_platter *p) {
    return p->held || usp_gesture_needs_frame(&p->gesture) ||
           (p->started && (p->velocity != 0 || p->drive != 0 || !p->needle.settled));
}

static bool current(const gw_frame *f) {
    const char *id = f->tracks[0].id;
    size_t n = sizeof f->tracks[0].id;
    if (!f->connected || f->count < 1 || f->count > GW_TRACKS || !*id || !memchr(id, 0, n)) {
        return false;
    }
    for (int i = 1; i < f->count; ++i) {
        if (!strncmp(id, f->tracks[i].id, n)) {
            return false;
        }
    }
    return true;
}

static usp_gesture_target target(const gw_platter *p, const gw_layout *l, const gw_frame *f, bool active) {
    gw_box box = l->artwork;
    double side = fmin(box.w, box.h);
    double a = l->cover_turn * (SDL_PI_D / 180);
    /* Rotate the offset spindle about the artwork center, matching grooveSurface. */
    double x = -.015 * side;
    double y = .012 * side;
    bool same = !active || !strncmp(p->occurrence, f->tracks[0].id, sizeof p->occurrence);
    return (usp_gesture_target){
        .id = 1,
        .epoch = f->epoch,
        .seek_epoch = f->revision,
        .area =
            {
                .center_x = box.x + .5 * box.w + x * cos(a) - y * sin(a),
                .center_y = box.y + .5 * box.h + x * sin(a) + y * cos(a),
                .outer_radius = .42 * side,
            },
        .viewport_width = l->width,
        .viewport_height = l->height,
        .max_value = f->duration,
        .host_value = f->elapsed,
        .host_rate = f->playing ? 1 : 0,
        .enabled = same && current(f) && f->can_seek && f->duration > 0 && side > 1,
        .has_ownership = true,
        .can_scrub = f->can_seek,
    };
}

/* Integrate motor speed analytically. A hand drives the physical label through
 * its full arc even when gearing reduces the change in playback time. */
static void spin(gw_platter *p, usp_gesture_sample s, double now, bool reduced) {
    double dt = fmax(0, now - p->stamp);
    usp_spring_config cfg = usp_spring_default_config();
    cfg.angular_freq = 17;
    usp_spring_step(&p->needle, &cfg, dt, reduced);
    if (reduced) {
        p->angle = 0;
        p->velocity = 0;
    } else if (s.active) {
        if (s.phase != USP_GESTURE_ARMED) {
            p->angle += s.raw_angle_rad - p->raw;
        }
        if (s.raw_angle_rad != p->raw) {
            p->moved = now;
        }
        bool moving = s.coasting || (s.phase == USP_GESTURE_DRAGGING && now - p->moved < .06);
        p->velocity = moving ? s.angular_velocity_rad_s : 0;
    } else {
        double tau = p->drive > 0 ? .105 : .19;
        double decay = -expm1(-dt / tau);
        double diff = p->velocity - p->drive;
        p->angle += p->drive * dt + diff * tau * decay;
        p->velocity -= diff * decay;
        if (fabs(p->velocity - p->drive) < .0001) {
            p->velocity = p->drive;
        }
    }
    p->raw = s.phase == USP_GESTURE_ARMED ? 0 : s.raw_angle_rad;
    p->angle = remainder(p->angle, turn);
    p->stamp = fmax(p->stamp, now);
}

static usp_gesture_sample begin(gw_platter *p, const gw_frame *f, double now, bool reduced) {
    if (p->rpm == 0) {
        gw_platter_tune(p, 33.333, 5, 7);
    }
    bool running = f->connected && f->count > 0 && f->playing;
    double speed = p->rpm * turn / 60;
    if (!p->started) {
        p->started = true;
        p->stamp = now;
        p->angle = isfinite(f->elapsed) ? remainder(f->elapsed, 60 / p->rpm) * speed : 0;
        p->drive = running && !reduced ? speed : 0;
        p->velocity = p->drive;
        usp_spring_reset(&p->needle, running ? 0 : 1);
    }
    usp_gesture_sample s = usp_gesture_sample_at(&p->gesture, now, reduced);
    spin(p, s, now, reduced);
    p->drive = running && !reduced ? speed : 0;
    return s;
}

static gw_platter_sample finish(gw_platter *p, const gw_frame *f, double now, bool reduced, usp_gesture_intent intent,
                                gw_intent *out) {
    usp_gesture_sample s = usp_gesture_sample_at(&p->gesture, now, reduced);
    p->held = s.active && !s.coasting;
    if (s.active) {
        spin(p, s, now, reduced);
    } else if (intent.kind != USP_GESTURE_INTENT_NONE) {
        p->velocity = 0;
    }
    bool running = f->connected && f->count > 0 && f->playing;
    usp_spring_set_target(&p->needle, s.previewing ? .32 : running ? 0 : 1, reduced);
    if (out) {
        *out = (gw_intent){0};
        if (intent.kind == USP_GESTURE_INTENT_COMMIT) {
            *out = (gw_intent){.action = GW_SEEK, .value = intent.normalized};
        } else if (intent.kind == USP_GESTURE_INTENT_ACTIVATE) {
            out->action = GW_TOGGLE;
        }
    }
    return (gw_platter_sample){
        .angle = p->angle,
        .velocity = p->velocity,
        .lift = p->needle.value,
        .elapsed = s.previewing ? s.preview_value : f->elapsed,
        .active = s.active,
        .preview = s.previewing,
    };
}

gw_platter_sample gw_platter_step(gw_platter *p, const gw_layout *l, const gw_frame *f, double now, bool reduced,
                                  gw_intent *out) {
    usp_gesture_sample before = begin(p, f, now, reduced);
    usp_gesture_target t = target(p, l, f, before.active);
    usp_gesture_intent intent;
    if (!out && before.coasting) {
        /* A draw can invalidate a coast, but only a polling host can commit it. */
        usp_gesture next = p->gesture;
        usp_gesture_advance(&next, &t, now, reduced, &intent);
        if (intent.kind != USP_GESTURE_INTENT_COMMIT) {
            p->gesture = next;
        } else {
            intent = (usp_gesture_intent){0};
        }
    } else {
        usp_gesture_advance(&p->gesture, &t, now, reduced, &intent);
    }
    return finish(p, f, now, reduced, intent, out);
}

static bool pointer(const SDL_Event *e, const gw_layout *l, float sx, float sy, usp_gesture_event *ev) {
    switch (e->type) {
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
        if (e->tfinger.touchID == SDL_MOUSE_TOUCHID) {
            return false;
        }
        ev->pointer_kind = USP_GESTURE_POINTER_TOUCH;
        ev->pointer_id = e->tfinger.fingerID;
        ev->x = (double)e->tfinger.x * l->width;
        ev->y = (double)e->tfinger.y * l->height;
        ev->kind = e->type == SDL_EVENT_FINGER_DOWN       ? USP_GESTURE_EVENT_POINTER_DOWN
                   : e->type == SDL_EVENT_FINGER_UP       ? USP_GESTURE_EVENT_POINTER_UP
                   : e->type == SDL_EVENT_FINGER_CANCELED ? USP_GESTURE_EVENT_POINTER_CANCEL
                                                          : USP_GESTURE_EVENT_POINTER_MOVE;
        return true;
    case SDL_EVENT_MOUSE_MOTION:
        ev->kind = USP_GESTURE_EVENT_POINTER_MOVE;
        ev->pointer_id = e->motion.which;
        ev->x = (double)e->motion.x * sx;
        ev->y = (double)e->motion.y * sy;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e->button.button != SDL_BUTTON_LEFT) {
            return false;
        }
        ev->kind =
            e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ? USP_GESTURE_EVENT_POINTER_DOWN : USP_GESTURE_EVENT_POINTER_UP;
        ev->pointer_id = e->button.which;
        ev->x = (double)e->button.x * sx;
        ev->y = (double)e->button.y * sy;
        break;
    default:
        return false;
    }
    ev->pointer_kind = USP_GESTURE_POINTER_MOUSE;
    ev->modifiers = (SDL_GetModState() & SDL_KMOD_SHIFT) ? USP_GESTURE_MOD_SHIFT : 0;
    if (!(sx > 0 && sy > 0)) {
        ev->x = NAN;
    }
    return ev->pointer_id != SDL_TOUCH_MOUSEID;
}

static bool blocked(const gw_layout *l, double x, double y) {
    if (!(x >= 0 && y >= 0 && x < l->width && y < l->height) || l->n < 0 || l->n > GW_MAX_CONTROLS) {
        return true;
    }
    for (int i = 0; i < l->n; ++i) {
        gw_box b = l->control[i].rect;
        if (x >= b.x && y >= b.y && x < b.x + b.w && y < b.y + b.h) {
            return true;
        }
    }
    return false;
}

static bool interrupt(const gw_platter *p, const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_HIDDEN:
    case SDL_EVENT_WINDOW_MINIMIZED:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
        return true;
    case SDL_EVENT_MOUSE_REMOVED:
        return !p->touch && p->pointer == e->mdevice.which;
    case SDL_EVENT_KEY_DOWN:
        return e->key.key != SDLK_LSHIFT && e->key.key != SDLK_RSHIFT;
    default:
        return false;
    }
}

bool gw_platter_event(gw_platter *p, const gw_layout *l, const gw_frame *f, const SDL_Event *e, float sx, float sy,
                      double now, bool reduced, gw_intent *out) {
    *out = (gw_intent){0};
    usp_gesture_event ev = {.time_sec = now};
    bool contact = pointer(e, l, sx, sy, &ev);
    bool down = contact && ev.kind == USP_GESTURE_EVENT_POINTER_DOWN;
    bool touch = ev.pointer_kind == USP_GESTURE_POINTER_TOUCH;
    if (p->held && contact &&
        (down || touch != p->touch || ev.pointer_id != p->pointer || (touch && p->device != e->tfinger.touchID))) {
        return true;
    }
    if (down && blocked(l, ev.x, ev.y)) {
        contact = false;
    }
    usp_gesture_sample before = begin(p, f, now, reduced);
    usp_gesture_target t = target(p, l, f, before.active);
    usp_gesture_intent intent = {0};
    bool consumed = false;
    if (before.active && (interrupt(p, e) || (down && !contact))) {
        consumed = e->type == SDL_EVENT_KEY_DOWN && e->key.key == SDLK_ESCAPE;
        usp_gesture_cancel(&p->gesture, now, reduced, &intent);
    } else if (contact && (p->held || down)) {
        consumed = p->held;
        /* The final coordinates can arrive only on release. A stationary up
         * must preserve the reducer's dwell time for braking a flick. */
        if (ev.kind == USP_GESTURE_EVENT_POINTER_UP && (ev.x != p->last_x || ev.y != p->last_y)) {
            usp_gesture_event move = ev;
            move.kind = USP_GESTURE_EVENT_POINTER_MOVE;
            usp_gesture_reduce(&p->gesture, &t, &move, reduced, &intent);
            spin(p, usp_gesture_sample_at(&p->gesture, now, reduced), now, reduced);
        }
        if (intent.kind == USP_GESTURE_INTENT_NONE) {
            usp_gesture_reduce(&p->gesture, &t, &ev, reduced, &intent);
        }
        p->last_x = ev.x;
        p->last_y = ev.y;
        if (down) {
            usp_gesture_sample s = usp_gesture_sample_at(&p->gesture, now, reduced);
            if (s.phase == USP_GESTURE_ARMED) {
                consumed = true;
                p->pointer = ev.pointer_id;
                p->touch = touch;
                p->device = touch ? e->tfinger.touchID : 0;
                memcpy(p->occurrence, f->tracks[0].id, sizeof p->occurrence);
            } else if (s.coasting) {
                usp_gesture_cancel(&p->gesture, now, reduced, &intent);
            }
        }
    } else if (p->held) {
        consumed = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP ||
                   e->type == SDL_EVENT_MOUSE_MOTION || e->type == SDL_EVENT_MOUSE_WHEEL;
    }
    finish(p, f, now, reduced, intent, out);
    return consumed;
}
