#include "profile.h"
#include <math.h>
#include <string.h>
#include "profile.inc"

static void rect(float *p, gw_box b) {
    p[0] = b.x;
    p[1] = b.y;
    p[2] = b.w;
    p[3] = b.h;
}
static void vec(float *p, float x, float y, float z, float w) {
    p[0] = x;
    p[1] = y;
    p[2] = z;
    p[3] = w;
}
static float fraction(double v) {
    return (float)fmax(0, fmin(1, v));
}
static float sq(float x) {
    return x * x;
}
static float radians(double value) {
    return (float)remainder(value, 2.0 * SDL_PI_D);
}
static void spectrum(gw_uniforms *out, const gw_layout *l, double time, const gw_viscous *wave, float gain) {
    // Each physical oscillator keeps its own phase. Reducing time before
    // applying a fractional frequency introduces a discontinuity at the wrap.
    const float t = radians(time), gust = radians(time * .7), swing = radians(time * .8);
    const float turn = radians(time * .99), rock = radians(time * .42);
    const float breathe = radians(time * (.99 * 1.38 - .8 * .63));
    float sy = l->wave.h / 285.f;
    float pitch = l->width / (float)GW_FINS;
    for (int i = 0; i < GW_FINS; i++) {
        struct gw_base b = base[i];
        float u = b.u, a = b.a + .63f * sinf(13 * u + gust);
        float angle = b.b - swing;
        float energy = tanhf(gain * gw_viscous_sample(wave, u));
        float amp = b.phase + .08f * cosf(20 * u + t);
        for (int k = 0; k < GW_LAYERS; k++) {
            float layer = (float)k;
            float origin = a * .99f + layer * 1.86f;
            float phase = origin + turn;
            float offset = sinf(u * 9.5f + rock + layer);
            float centre =
                amp * ((58 + 10 * offset) * sinf(phase) + 23 * cosf(angle + .8f * layer) + 9 * sinf(42 * u + t));
            float arc = .5f + .5f * cosf(origin * 1.38f + .63f * b.b + breathe + .82f * layer + .4f * offset + .62f);
            float extent = (11.f + (91.f - .84f * fabsf(centre)) * (.32f * arc + .68f * sq(arc))) * amp;
            float slope = .085f * sinf(b.lean + 2.1f * layer + t);
            // The response moves and rocks the mount. Rigidity is independent of force.
            centre += energy * (76.f - 16.f * layer);
            slope += energy * .26f;
            float y = l->line + sy * centre;
            float halfheight = sy * extent;
            y = fmaxf(l->wave.y + halfheight, fminf(l->track.y - 36 * sy - halfheight, y));
            float halfwidth = pitch * (.64f + .25f * cosf(phase + layer * 1.23f));
            vec(out->fins[k][i], y, halfheight, halfwidth, slope);
        }
    }
}
void gw_uniforms_build(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *input, gw_style style,
                       bool reduced, double clock, const gw_viscous *spring) {
    gw_uniforms_tuned(u, l, f, input, style, reduced, clock, spring, &GW_DEFAULT_MATERIAL);
}
void gw_uniforms_tuned(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *input, gw_style style,
                       bool reduced, double clock, const gw_viscous *spring, const gw_material *m) {
    memset(u, 0, sizeof *u);
    double time = reduced ? 0. : clock * .08;
    // Backdrop frequencies are integer multiples of one hundredth.
    float t = (float)remainder(time, 2.0 * SDL_PI_D * 100);
    float progress = f->duration > 0 ? fraction(f->elapsed / f->duration) : 0;
    float volume = fraction(f->volume);
    bool seek = false;
    float (*p)[4] = u->params;
    if (input->held >= 0 && input->held < l->n) {
        const gw_control *h = l->control + input->held;
        rect(p[GW_PRESS], h->rect);
        if (h->action == GW_SEEK) {
            progress = fraction(input->preview);
            seek = true;
        }
        if (h->action == GW_VOLUME) {
            volume = fraction(input->preview);
        }
        if (h->action == GW_PLAY && input->drag) {
            int slot = input->target >= 0 && input->target < l->n ? l->control[input->target].slot : 0;
            gw_box b = l->covers[h->slot - 1];
            float px = input->start_x - b.x, py = input->start_y - b.y;
            if (px < 0 || px > b.w || py < 0 || py > b.h) {
                px = .5f * b.w;
                py = .5f * b.h;
            }
            vec(p[GW_DRAG], input->x - px - b.x, input->y - py - b.y, (float)h->slot, (float)slot);
            if (slot > 0 && slot <= l->visible && slot != h->slot) {
                rect(p[GW_DROP], l->cards[slot - 1]);
            }
        }
    }
    vec(p[GW_SIZE], l->width, l->height, l->scale, t);
    vec(p[GW_STATE], progress, volume, f->playing, (float)style);
    rect(p[GW_WAVE_BOX], l->wave);
    rect(p[GW_TRACK_BOX], l->track);
    rect(p[GW_MAIN_ART], l->artwork);
    rect(p[GW_PLAY_BOX], l->dial);
    rect(p[GW_VOLUME_BOX], l->volume);
    rect(p[GW_FOOTER_BOX], l->footer);
    vec(p[GW_INFO], l->line, l->radius, (float)l->visible, l->portrait);
    for (int i = 0; i < l->visible; i++) {
        rect(p[GW_COVERS + i], l->covers[i]);
    }
    if (input->hover >= 0 && input->hover < l->n && l->control[input->hover].enabled) {
        rect(p[GW_HOVER], l->control[input->hover].rect);
    }
    if (input->keyboard && input->focus >= 0 && input->focus < l->n) {
        rect(p[GW_FOCUS], l->control[input->focus].rect);
    }
    vec(p[GW_FLAGS], (float)f->count, f->connected, reduced, f->can_seek);
    vec(p[GW_LENS], l->track.x + l->track.w * progress, l->line, l->radius, seek);
    vec(p[GW_ACCENT], 1, .45f, .14f, 1);
    p[GW_AVAILABLE][0] = f->connected && (f->count || f->can_start);
    _Static_assert(sizeof optics == (GW_SURFACE - GW_FOLD) * sizeof u->params[0], "optical response table shape");
    memcpy(u->params + GW_FOLD, optics, sizeof optics);
    vec(p[GW_SURFACE], m->water, m->reflection, m->caustics, m->motion);
    vec(p[GW_MATERIAL], m->amber, m->edge, m->tint, m->lens);
    p[GW_CONTACT][3] = 100;
    p[GW_SLOTS][2] = f->can_volume;
    _Static_assert(sizeof modes / sizeof modes[0] == GW_PARAMS - GW_MODES, "water spectrum");
    if (style == GW_GLASS) {
        for (int j = 0; j < GW_PARAMS - GW_MODES; ++j) {
            const struct gw_mode *mode = modes + j;
            vec(p[GW_MODES + j], (float)mode->x, (float)mode->y,
                radians(mode->phase + mode->rate * (reduced ? 0. : clock)), (float)mode->amplitude);
        }
        spectrum(u, l, time, reduced ? NULL : spring, m->response);
    }
}
