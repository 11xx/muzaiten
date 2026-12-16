#include "presentation.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static float clampf(float v, float lo, float hi) {
    return fminf(hi, fmaxf(lo, v));
}
static double finite_or_zero(double x) {
    return isfinite(x) ? x : 0;
}
static double band(const gw_frame *f, int begin, int end) {
    double e = 0;
    for (int i = begin; i < end; i++) {
        double x = clampf(f->bands[i], 0, 1);
        e += x * x;
    }
    return sqrt(e / (end - begin));
}

static usp_expr_value rgb(const float v[3]) {
    return (usp_expr_value){.type = USP_EXPR_RGB, .rgb = {v[0], v[1], v[2]}};
}
static usp_expr_value number(double x) {
    return (usp_expr_value){.type = USP_EXPR_SCALAR, .scalar = finite_or_zero(x)};
}
static usp_expr_value flag(bool b) {
    return (usp_expr_value){.type = USP_EXPR_BOOL, .boolean = b};
}

static bool prepare_values(const gw_program *p, const gw_layout *l, const gw_frame *f, const gw_input *in, double clock,
                           bool reduced, const usp_palette *palette, usp_values *out, usp_error *error,
                           usp_evaluation *cached, const double *params) {
    usp_palette fallback;
    if (!palette) {
        fallback = usp_palette_default();
        palette = &fallback;
    }
    double power = f->playing && f->connected && !reduced ? band(f, 0, 32) : 0;
    usp_expr_value values[] = {number(l->width),
                               number(l->height),
                               number(l->scale),
                               flag(l->portrait),
                               flag(reduced),
                               flag(f->playing),
                               flag(power > 0),
                               number(f->duration > 0 ? fmin(1, fmax(0, f->elapsed / f->duration)) : 0),
                               number(f->volume),
                               number(power ? band(f, 0, 9) : 0),
                               number(power ? band(f, 9, 23) : 0),
                               number(power ? band(f, 23, 32) : 0),
                               number(power),
                               number(reduced ? 0 : clock),
                               number(in && in->hover >= 0),
                               number(in && in->held >= 0),
                               rgb(palette->dusk),
                               rgb(palette->warm),
                               rgb(palette->cool),
                               rgb(palette->glint),
                               number(f->elapsed),
                               number(f->duration)};
    if (!p || p->signal_count != sizeof values / sizeof *values) {
        return false;
    }
    return cached ? usp_evaluation_update(cached, p, params, values, error)
                  : usp_evaluate(p, params, values, out, error);
}
bool gw_values(const gw_program *p, const gw_layout *l, const gw_frame *f, const gw_input *in, double clock,
               bool reduced, const usp_palette *palette, usp_values *out, usp_error *error) {
    return prepare_values(p, l, f, in, clock, reduced, palette, out, error, NULL, NULL);
}
bool gw_update_values(const gw_program *p, const gw_layout *l, const gw_frame *f, const gw_input *in, double clock,
                      bool reduced, const usp_palette *palette, usp_evaluation *evaluation, const double *parameters,
                      usp_error *error) {
    return prepare_values(p, l, f, in, clock, reduced, palette, NULL, error, evaluation, parameters);
}

float gw_scalar(gw_evaluation e, const char *site, const char *key, float fallback) {
    int index = usp_find_site(e.p, site);
    int param = usp_find_param(e.p, index, key);
    int binding = param < 0 ? usp_find_binding(e.p, index, key) : -1;
    if (param < 0 && binding < 0) {
        return fallback;
    }
    double x = param >= 0 ? (e.v ? e.v->inputs[e.p->signal_count + param].scalar : e.p->params[param].value)
                          : (e.v ? e.v->outputs[binding].scalar : fallback);
    return (float)fmax(-65536, fmin(65536, x));
}
static float gain(gw_evaluation e, const char *site, const char *key) {
    return clampf(gw_scalar(e, site, key, 1), 0, 2);
}
static gw_box bounded(gw_box b, float w, float h) {
    b.w = clampf(b.w, 1, w);
    b.h = clampf(b.h, 1, h);
    b.x = clampf(b.x, 0, w - b.w);
    b.y = clampf(b.y, 0, h - b.h);
    return b;
}
static gw_box transform(gw_evaluation e, const char *site, const gw_layout *l, gw_box b, bool square) {
    float cx = gw_scalar(e, site, "cx", b.x + b.w * .5f) + l->scale * gw_scalar(e, site, "x", 0);
    float cy = gw_scalar(e, site, "cy", b.y + b.h * .5f) + l->scale * gw_scalar(e, site, "y", 0);
    float s = clampf(gw_scalar(e, site, "scale", 1), .5f, 2.f);
    float width = gw_scalar(e, site, "size", b.w) * s;
    float height = b.h * s;
    if (square) {
        width = height = clampf(width, 1, fminf(l->width, l->height));
    }
    return bounded((gw_box){cx - width * .5f, cy - height * .5f, width, height}, l->width, l->height);
}
static gw_box hit_rail(const gw_layout *l, gw_box b, gw_box old) {
    return bounded((gw_box){b.x - 11 * l->scale, b.y + (b.h - old.h) * .5f, b.w + 22 * l->scale, old.h}, l->width,
                   l->height);
}
static void controls(gw_layout *l, gw_evaluation e, float old_y) {
    float spread = clampf(gw_scalar(e, "transport", "spread", 1), .86f, 1.1f);
    for (int i = 0; i < l->n; i++) {
        gw_control *c = l->control + i;
        switch (c->action) {
        case GW_TOGGLE:
            c->rect = l->dial;
            break;
        case GW_SWITCH:
            snprintf(c->name, sizeof c->name, "Choose design, %s", l->design);
            break;
        case GW_VOLUME:
            c->rect = hit_rail(l, l->volume, c->rect);
            break;
        case GW_SEEK:
            if (gw_program_style(e.p) == GW_GLASS) {
                float dy = l->track.y - old_y;
                c->rect.h = fmaxf(32 * l->scale, c->rect.h + dy);
                c->rect = bounded(c->rect, l->width, l->height);
            } else {
                c->rect = hit_rail(l, l->track, c->rect);
                l->wave = c->rect;
            }
            break;
        case GW_PREVIOUS:
        case GW_FORWARD:
        case GW_SHUFFLE:
        case GW_REPEAT: {
            float middle = l->track.x + .5f * l->track.w;
            c->rect.x += (c->rect.x + .5f * c->rect.w - middle) * (spread - 1);
            c->rect = bounded(c->rect, l->width, l->height);
            break;
        }
        default:
            break;
        }
    }
}
/* Mounted objects use fractions of the cover before its in-plane rotation.
 * The center and diameter feed painting, picking and accessible bounds. */
static gw_box object_box(gw_evaluation e, int site, bool knob, gw_box cover) {
    const char *key = e.p->sites[site].name;
    float w = (float)e.v->inputs[0].scalar, h = (float)e.v->inputs[1].scalar, dp = (float)e.v->inputs[2].scalar;
    float s = clampf(gw_scalar(e, key, "scale", 1), .5f, 2);
    bool mounted = gw_scalar(e, key, "mount", 0) >= .5f;
    float side = mounted ? cover.w : dp;
    float size = gw_scalar(e, key, "size", mounted ? (knob ? .12f : .25f) : dp * (knob ? 92 : 140));
    float d = clampf(s * size * (mounted ? side : 1), dp * (knob ? 54 : 12), fminf(w, h) * .48f);
    float cx = gw_scalar(e, key, "cx", mounted ? .5f : w * .5f);
    float cy = gw_scalar(e, key, "cy", mounted ? .5f : h * .5f);
    if (mounted) {
        float a = gw_scalar(e, "cover", "turn", 0) * (float)(SDL_PI_D / 180.);
        float x = (cx - .5f) * cover.w, y = (cy - .5f) * cover.h;
        cx = cover.x + .5f * cover.w + cosf(a) * x - sinf(a) * y;
        cy = cover.y + .5f * cover.h + sinf(a) * x + cosf(a) * y;
    }
    cx += dp * gw_scalar(e, key, "x", 0);
    cy += dp * gw_scalar(e, key, "y", 0);
    return bounded((gw_box){cx - d * .5f, cy - d * .5f, d, d}, w, h);
}
static void adjustments(gw_layout *l, gw_evaluation e) {
    _Static_assert(USP_SITES == sizeof l->adjustments / sizeof *l->adjustments, "Site index range");
    for (int i = 0; i < e.p->site_count && l->n < GW_MAX_CONTROLS; i++) {
        const usp_site *s = e.p->sites + i;
        if (strcmp(s->kind, "knob")) {
            continue;
        }
        gw_box b = object_box(e, i, true, l->artwork);
        gw_control *c = l->control + l->n++;
        *c = (gw_control){.rect = b, .action = GW_ADJUST, .slot = i, .enabled = true};
        l->adjustments[i] = gw_scalar(e, s->name, "angle", .5f);
        snprintf(l->adjustment_ids[i], sizeof l->adjustment_ids[i], "%s", s->name);
        snprintf(c->name, sizeof c->name, "%s", s->name);
        for (char *q = c->name; *q; q++) {
            if (*q == '_') {
                *q = ' ';
            }
        }
        if (*c->name >= 'a' && *c->name <= 'z') {
            *c->name += 'A' - 'a';
        }
    }
}
void gw_arrange(gw_layout *l, gw_evaluation e) {
    snprintf(l->design, sizeof l->design, "%s", e.p->manifest.title);
    l->artwork = transform(e, "cover", l, l->artwork, true);
    l->cover_turn = gw_scalar(e, "cover", "turn", 0);
    l->hero = transform(e, "title", l, l->hero, false);
    l->byline = transform(e, "byline", l, l->byline, false);
    l->title_size = clampf(gw_scalar(e, "title", "scale", 1), .5f, 2);
    l->byline_size = clampf(gw_scalar(e, "byline", "scale", 1), .5f, 2);
    l->dial = transform(e, "play", l, l->dial, true);
    l->volume = transform(e, "volume", l, l->volume, false);
    float y = l->track.y;
    l->track = transform(e, "timeline", l, l->track, false);
    if (gw_program_style(e.p) != GW_GLASS) {
        l->line = l->track.y + .5f * l->track.h;
    }
    l->play_finish = (int)roundf(clampf(gw_scalar(e, "play", "material", 0), 0, 3));
    l->carousel = gw_scalar(e, "queue", "mode", 0) >= .5f;
    l->card_spacing = clampf(gw_scalar(e, "queue", "spacing", 1), .7f, 1.35f);
    l->card_defocus = gain(e, "queue", "focus");
    controls(l, e, y);
    adjustments(l, e);
}

void gw_layout_program(gw_layout *l, const gw_frame *f, int w, int h, gw_style style, bool reduced,
                       const gw_program *p) {
    gw_layout_build(l, f, w, h, style, reduced);
    usp_values v;
    if (gw_values(p, l, f, NULL, 0, reduced, NULL, &v, NULL)) {
        gw_arrange(l, (gw_evaluation){p, &v});
    }
}
static void put(float *row, float x, float y, float z, float w) {
    row[0] = x;
    row[1] = y;
    row[2] = z;
    row[3] = w;
}
static void tint(float *row, usp_expr_rgb rgb, float weight) {
    put(row, (float)rgb.r, (float)rgb.g, (float)rgb.b, weight);
}
static usp_expr_rgb light(gw_evaluation e, const char *name, const char *fallback) {
    int k = usp_find_binding(e.p, usp_find_site(e.p, "scene"), name);
    if (k >= 0 && e.v->outputs[k].type == USP_EXPR_RGB) {
        return e.v->outputs[k].rgb;
    }
    return e.v->inputs[gw_signal_index(fallback)].rgb;
}
static gw_material material(gw_evaluation e) {
    return (gw_material){gain(e, "water", "water"),  gain(e, "water", "reflection"), gain(e, "water", "caustics"),
                         gain(e, "scene", "motion"), gain(e, "play", "amber"),       gain(e, "cover", "edge"),
                         gain(e, "cover", "tint"),   gain(e, "lens", "lens"),        gain(e, "scene", "response")};
}
static void objects(gw_uniforms *u, gw_evaluation e) {
    float (*v)[4] = u->params;
    int lenses = 0, knobs = 0;
    bool glass = gw_program_style(e.p) == GW_GLASS;
    for (int i = 0; i < e.p->site_count; i++) {
        const usp_site *s = e.p->sites + i;
        bool knob = !strcmp(s->kind, "knob");
        if (!knob && (strcmp(s->kind, "crystal") || (glass && !strcmp(s->name, "lens")))) {
            continue;
        }
        if (knob ? knobs >= 4 : lenses >= 4) {
            continue;
        }
        int base = knob ? 149 + 2 * knobs++ : 141 + 2 * lenses++;
        gw_box cover = {v[GW_MAIN_ART][0], v[GW_MAIN_ART][1], v[GW_MAIN_ART][2], v[GW_MAIN_ART][3]};
        gw_box b = object_box(e, i, knob, cover);
        put(v[base], b.x + .5f * b.w, b.y + .5f * b.h, b.w,
            knob ? gw_scalar(e, s->name, "angle", .5f) : gain(e, s->name, "lens"));
        if (knob) {
            put(v[base + 1], gain(e, s->name, "brush"), 0, 0, (float)i);
        } else {
            put(v[base + 1], gain(e, s->name, "rim"), gain(e, s->name, "dispersion"), gain(e, s->name, "tint"),
                (float)i);
        }
    }
    put(v[140], (float)lenses, (float)knobs, 0, 0);
}
static void optics(gw_uniforms *u, gw_evaluation e) {
    objects(u, e);
    float (*v)[4] = u->params;
    put(v[GW_VOLUME_MATERIAL], gain(e, "volume", "edge"), gain(e, "volume", "tint"), 1, 0);
    float degree = (float)(SDL_PI_D / 180.);
    put(v[121], gain(e, "cover", "brush"), gain(e, "cover", "grooves"), gain(e, "cover", "lamp"),
        gain(e, "cover", "wear"));
    tint(v[122], light(e, "key", "warm"), gain(e, "scene", "intensity"));
    tint(v[123], light(e, "fill", "cool"), gain(e, "scene", "saturation"));
    put(v[124], gw_scalar(e, "scene", "yaw", 0) * degree, gw_scalar(e, "scene", "elevation", 38) * degree,
        gain(e, "scene", "roughness"), gain(e, "scene", "depth"));
    put(v[128], gain(e, "backdrop", "relief"), gain(e, "backdrop", "twist"), gain(e, "backdrop", "light"),
        gain(e, "backdrop", "dust"));
    int first = gw_signal_index("dusk");
    for (int i = 0; i < 4; i++) {
        tint(v[129 + i], e.v->inputs[first + i].rgb, 1);
    }
    v[133][3] = gain(e, "scene", "depth");
    v[134][1] = gain(e, "orbit", "intensity");
    v[134][2] = gain(e, "orbit", "radius");
    v[134][3] = gain(e, "orbit", "density");
    memcpy(v[135], v[GW_MAIN_ART], sizeof v[135]);
    put(v[136], gw_scalar(e, "cover", "turn", 0) * degree, gain(e, "queue", "edge"), gain(e, "queue", "tint"),
        roundf(clampf(gw_scalar(e, "play", "material", 0), 0, 3)));
    put(v[137], gain(e, "wave", "bend"), gain(e, "wave", "glow"), 1, 0);
}
bool gw_apply_optics(gw_uniforms *u, const gw_program *p, const usp_expr_value *signals, usp_error *err) {
    return gw_apply_captured_optics(u, p, signals, NULL, err);
}
bool gw_apply_captured_optics(gw_uniforms *u, const gw_program *p, const usp_expr_value *signals, const double *params,
                              usp_error *err) {
    usp_values values;
    if (!u || !gw_validate(p, NULL, err) || !usp_evaluate(p, params, signals, &values, err)) {
        return false;
    }
    gw_evaluation e = {p, &values};
    gw_material m = material(e);
    put(u->params[GW_SURFACE], m.water, m.reflection, m.caustics, m.motion);
    put(u->params[GW_MATERIAL], m.amber, m.edge, m.tint, m.lens);
    optics(u, e);
    return true;
}
void gw_uniform_frame(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *in, gw_style style,
                      bool reduced, double clock, const gw_viscous *wave, gw_evaluation e, const gw_material *legacy) {
    gw_material m = legacy ? *legacy : material(e);
    gw_uniforms_tuned(u, l, f, in, style, reduced, clock, wave, &m);
    float (*v)[4] = u->params;
    optics(u, e);
    memcpy(v[138], &l->hero, sizeof v[138]);
    memcpy(v[139], &l->byline, sizeof v[139]);
    double speed = clampf(gw_scalar(e, "cover", "rpm", 33.333f), 1, 100) * SDL_PI_D / 30.;
    double t = reduced ? 0 : clock;
    float drive = reduced ? 0 : gw_viscous_sample(wave, .36f) * m.response;
    float energy = clampf(fabsf(drive), 0, 1);
    put(v[120], reduced ? 0 : (float)remainder(f->elapsed * speed, 2 * SDL_PI_D),
        f->playing && !reduced ? (float)speed : 0, f->playing ? 0 : 1, energy);
    for (int j = 0; j < 8; j++) {
        float amp = reduced ? 0 : gw_viscous_sample(wave, (j + .5f) / 8.f) * m.response;
        v[125 + j / 4][j % 4] = clampf(fabsf(amp) * 2.f, 0, 1);
    }
    v[127][0] = v[125][1];
    v[127][1] = v[126][1];
    put(v[133], drive, energy, (float)(t * .08), gain(e, "scene", "depth"));
    v[134][0] = (float)remainder(t * .098, 2. * SDL_PI_D);
}
bool gw_profile_adjusted(gw_uniforms *out, const gw_layout *l, const gw_frame *f, const gw_input *in, gw_style style,
                         bool reduced, double clock, const gw_viscous *wave, const gw_program *p,
                         const usp_palette *palette) {
    if (!out || !l || !f || !in || !p || !wave || p->param_count > USP_PARAMS || p->site_count > USP_SITES) {
        return false;
    }
    double params[USP_PARAMS];
    for (int i = 0; i < p->param_count; i++) {
        const usp_param *a = p->params + i;
        unsigned k = a->site;
        if (k >= p->site_count) {
            return false;
        }
        params[i] = a->value;
        if (!strcmp(a->name, "angle") && !strcmp(p->sites[k].kind, "knob") &&
            !strncmp(l->adjustment_ids[k], p->sites[k].name, USP_NAME)) {
            params[i] = l->adjustments[k];
        }
    }
    usp_values values;
    if (!prepare_values(p, l, f, in, clock, reduced, palette, &values, NULL, NULL, params)) {
        return false;
    }
    gw_uniform_frame(out, l, f, in, style, reduced, clock, wave, (gw_evaluation){p, &values}, NULL);
    return true;
}

void gw_profile_palette(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *in, gw_style style,
                        bool reduced, double clock, const gw_viscous *wave, const gw_program *p,
                        const usp_palette *palette) {
    usp_values v;
    if (gw_values(p, l, f, in, clock, reduced, palette, &v, NULL)) {
        gw_uniform_frame(u, l, f, in, style, reduced, clock, wave, (gw_evaluation){p, &v}, NULL);
    } else {
        gw_uniforms_build(u, l, f, in, style, reduced, clock, wave);
    }
}
void gw_profile_program(gw_uniforms *u, const gw_layout *l, const gw_frame *f, const gw_input *in, gw_style style,
                        bool reduced, double clock, const gw_viscous *wave, const gw_program *p) {
    gw_profile_palette(u, l, f, in, style, reduced, clock, wave, p, NULL);
}
