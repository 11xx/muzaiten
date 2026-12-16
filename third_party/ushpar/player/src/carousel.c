#include "carousel.h"

#include <float.h>
#include <math.h>
#include <string.h>

static int locate(const gw_frame *f, int visible, const char *id) {
    size_t size = sizeof f->tracks[0].id;
    if (!*id || !memchr(id, '\0', size)) {
        return -1;
    }
    int slot = -1;
    for (int i = 0; i < f->count; ++i) {
        if (!strncmp(id, f->tracks[i].id, size)) {
            if (slot >= 0 || i == 0 || i > visible) {
                return -1;
            }
            slot = i - 1;
        }
    }
    return slot;
}

static void aim(gw_carousel *c, const gw_frame *f, int index, bool snap) {
    memcpy(c->anchor, f->tracks[index + 1].id, sizeof c->anchor);
    usp_spring_set_target(&c->cursor, index, snap);
}

static int reindex(gw_carousel *c, const gw_frame *f, int n) {
    int target = locate(f, n, c->anchor);
    if (target < 0) {
        target = (int)fmin(n - 1, c->cursor.target);
        c->remainder = 0;
    } else {
        /* A queue insertion changes the coordinate of the same occurrence. */
        c->cursor.value += target - c->cursor.target;
    }
    c->cursor.value = fmax(0, fmin(n - 1, c->cursor.value));
    if ((c->cursor.value == 0 && c->cursor.velocity < 0) || (c->cursor.value == n - 1 && c->cursor.velocity > 0)) {
        c->cursor.velocity = 0;
    }
    return target;
}

bool gw_carousel_wheel(gw_carousel *c, const gw_layout *l, const gw_frame *f, const SDL_Event *e, float sx, float sy) {
    if (e->type != SDL_EVENT_MOUSE_WHEEL || !l->carousel || !(sx > 0 && sy > 0)) {
        return false;
    }
    float x = e->wheel.mouse_x * sx;
    float y = e->wheel.mouse_y * sy;
    gw_box b = l->footer;
    if (!(x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h)) {
        return false;
    }
    if (c->visible < 2 || f->queue_pending || f->epoch != c->epoch || f->count <= c->visible || f->count > GW_TRACKS ||
        !isfinite(e->wheel.x) || !isfinite(e->wheel.y)) {
        return true;
    }

    double step = fabsf(e->wheel.x) > fabsf(e->wheel.y) ? e->wheel.x : -e->wheel.y;
    if (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
        step = -step;
    }
    if (step * c->remainder < 0) {
        c->remainder = 0;
    }
    int index = reindex(c, f, c->visible);
    double end = c->visible - 1;
    double next = fmax(0, fmin(end, index + c->remainder + step));
    /* One detent can arrive as many rounded single-precision deltas. */
    if (fabs(next - round(next)) <= (double)GW_NEXT * FLT_EPSILON) {
        next = round(next);
    }
    int destination = (int)(next >= index ? floor(next) : ceil(next));
    c->remainder = next - destination;
    aim(c, f, destination, false);
    return true;
}

static void advance(gw_carousel *c, const gw_frame *f, const gw_input *input, int n, double dt, bool reduced) {
    int focus = input->keyboard && input->focus_action == GW_PLAY && input->focus_epoch == f->epoch
                    ? locate(f, n, input->focus_id)
                    : -1;
    if (!c->visible || c->epoch != f->epoch) {
        c->epoch = f->epoch;
        c->remainder = 0;
        aim(c, f, focus >= 0 ? focus : (n - 1) / 2, true);
        return;
    }

    int target = reindex(c, f, n);
    if (focus >= 0) {
        target = focus;
        c->remainder = 0;
    }
    aim(c, f, target, reduced);

    static const usp_spring_config response = {
        .angular_freq = 15,
        .damping_ratio = 1,
        .rest_epsilon = .0001,
        .velocity_epsilon = .001,
    };
    /* Elapsed time may include a long interval without redraws before the first wheel event. */
    usp_spring_step(&c->cursor, &response, fmin(1. / 30, fmax(0, dt)), reduced);
}

static float boundary(float distance, float pitch, float spread) {
    return pitch * distance + spread * tanhf(distance);
}

static void arrange(gw_carousel *c, gw_layout *l) {
    float center = l->footer.x + .5f * l->footer.w;
    float cursor = (float)c->cursor.value;
    float side = l->cards[0].h - 38 * l->scale;
    float spread = .52f * side;
    float half = .5f * (float)c->visible;
    /* The furthest card edge limits pitch. Round the maximum near the midpoint
     * so the whole row can cross it without reversing direction abruptly. */
    float reach = half + hypotf(cursor + .5f - half, .45f);
    float available = (.5f * l->footer.w - spread) / reach;
    float limit = 182 * l->scale * fminf(1.35f, fmaxf(.7f, l->card_spacing));
    float pitch = .5f * (available + limit - hypotf(available - limit, 38 * l->scale));
    for (int i = 0; i < c->visible; ++i) {
        float d = (float)i - cursor;
        float depth = 1 / (1 + .78f * d * d);
        float yaw = .84f * tanhf(.9f * d);
        c->poses[i] = (gw_carousel_pose){
            .yaw = yaw,
            .defocus = fminf(1, fmaxf(0, l->card_defocus * (1 - depth))),
            .distance = d,
            .highlight = depth * depth,
        };
        float left = center + boundary(d - .5f, pitch, spread);
        float right = center + boundary(d + .5f, pitch, spread);
        gw_box *card = &l->cards[i];
        card->x = left;
        card->w = right - left;
        float projection = cosf(yaw);
        float height = fminf(side * (.62f + .38f * depth), (card->w - 10 * l->scale) / projection);
        float width = height * projection;
        l->covers[i] = (gw_box){
            .x = left + .5f * (card->w - width),
            .y = card->y + 4 * l->scale + .72f * (side - height),
            .w = width,
            .h = height,
        };
    }
    for (int i = 0; i < l->n; ++i) {
        gw_control *control = &l->control[i];
        if (control->action == GW_PLAY && control->slot > 0 && control->slot <= c->visible) {
            control->rect = l->cards[control->slot - 1];
        }
    }
}

void gw_carousel_apply(gw_carousel *c, gw_layout *l, const gw_frame *f, const gw_input *input, double dt,
                       bool reduced) {
    if (!l->carousel || l->visible < 1 || l->visible > GW_NEXT || f->count <= l->visible || f->count > GW_TRACKS) {
        *c = (gw_carousel){0};
        return;
    }
    c->paused = input->held >= 0 || input->drag || f->queue_pending;
    if (!c->paused || !c->visible) {
        advance(c, f, input, l->visible, dt, reduced);
    }
    c->visible = l->visible;
    arrange(c, l);
}

bool gw_carousel_moving(const gw_carousel *c) {
    return c->visible && !c->paused && !c->cursor.settled;
}

void gw_carousel_uniforms(const gw_carousel *c, gw_uniforms *u) {
    for (int i = 0; i < c->visible; ++i) {
        float *p = u->params[157 + i];
        p[0] = c->poses[i].yaw;
        p[1] = c->poses[i].defocus;
        p[2] = c->poses[i].distance;
        p[3] = c->poses[i].highlight;
    }
    u->params[162][0] = 1;
}
