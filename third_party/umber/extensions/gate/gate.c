/* Material quality gate, lens backdrop charge estimator, and live GPU frame-budget governor. */
#include "gate.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
    GATE_SURFACE_W = 96,
    GATE_SURFACE_H = 48,
    GATE_SUBSAMPLES = 16,
    GATE_LARGEST_FACTOR = 16,
};

static const double GATE_PI = 3.14159265358979323846;
static const float GATE_PI_F = 3.14159265358979323846f;
static const float GATE_SQRT2_F = 1.41421356237309504880f;
static const double GATE_DOME_SLOPE_K = 1.53960071783900203869;

static float gate_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float gate_lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static float gate_san_finite(float x, float def) {
    return isfinite(x) ? x : def;
}

static float gate_san_clamp(float x, float lo, float hi, float def) {
    return isfinite(x) ? gate_clampf(x, lo, hi) : def;
}

static float gate_san_nonneg(float x) {
    return isfinite(x) && x > 0.0f ? x : 0.0f;
}

static uint64_t gate_sat_add_u64(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

static bool gate_mul_size(size_t a, size_t b, size_t *out) {
    if (a != 0 && b > SIZE_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

static uint8_t gate_level(double v) {
    double clamped = fmin(255.0, fmax(0.0, v));
    return (uint8_t)lround(clamped);
}

static double gate_chirp(double u, double span) {
    double sum = 0.0;
    for (int k = 0; k < GATE_SUBSAMPLES; k++) {
        double t = u + ((double)k + 0.5) / (double)GATE_SUBSAMPLES;
        sum += cos(GATE_PI * t * t / (2.0 * span));
    }
    return 128.0 + 100.0 * sum / (double)GATE_SUBSAMPLES;
}

static float gate_span_over(float s, float lo, float hi) {
    return fmaxf(0.0f, fminf(s + 0.5f, hi) - fmaxf(s - 0.5f, lo));
}

static float gate_band_cover(float s, float thick, float wide) {
    float sc = fminf(s, thick * 0.5f);
    float over = gate_span_over(sc, 0.0f, thick);
    if (2.0f * wide < thick) {
        over -= gate_span_over(sc, wide, thick - wide);
    }
    return gate_clampf(over, 0.0f, 1.0f);
}

static double gate_unscaled_sigma(float frost) {
    return isfinite(frost) && frost > 0.0f ? fmax((double)frost, 0.5) : 0.0;
}

umber_gate_layout umber_gate_layout_for(const umber_ref_material *mat, float radius, float waist, float span) {
    int h = GATE_SURFACE_H;
    if (isfinite(waist) && isfinite(span) && waist > 0.0f && span > 0.0f) {
        double needed = fmax((double)GATE_SURFACE_H, 2.0 * ceil((double)span) + 8.0);
        if (needed > 4096.0) {
            needed = 4096.0;
        }
        h = (int)needed;
    }
    int margin = 16;
    if (mat != NULL) {
        float r = gate_san_nonneg(radius);
        umber_ref_placement p = {
            .box = {0.0f, 0.0f, (float)GATE_SURFACE_W, (float)h},
            .radii = {r, r, r, r},
            .fold = 0.5f * (float)h,
            .waist = gate_san_nonneg(waist),
            .span = gate_san_nonneg(span),
            .opacity = 1.0f,
        };
        float read_m = umber_ref_take_margin(mat, &p);
        double read_d = isfinite(read_m) && read_m > 0.0f ? ceil((double)read_m) : 0.0;
        double sigma = gate_unscaled_sigma(mat->frost);
        double soft = (mat->rim_band > 0.0f && isfinite(mat->rim_softness) && mat->rim_softness > 0.0f)
                          ? (double)mat->rim_softness
                          : 0.0;
        double eff_sigma = soft > 0.0 ? hypot(sigma, soft) : sigma;
        double total_m = read_d + ceil(5.0 * eff_sigma) + 16.0;
        if (!isfinite(total_m) || total_m > 2048.0) {
            total_m = 2048.0;
        }
        margin = (int)total_m;
    }
    return (umber_gate_layout){
        .width = GATE_SURFACE_W + 2 * margin,
        .height = h + 2 * margin,
        .x = margin,
        .y = margin,
        .w = GATE_SURFACE_W,
        .h = h,
    };
}

void umber_gate_backdrop(umber_gate_test test, int frame, const umber_gate_layout *layout, uint8_t *rgba) {
    if (layout == NULL || rgba == NULL || layout->width <= 0 || layout->height <= 0) {
        return;
    }
    double shift = (double)frame * UMBER_GATE_SHIMMER_STEP;
    for (int y = 0; y < layout->height; y++) {
        double fy = ((double)y + 0.5) / (double)layout->height;
        uint8_t chirp_g = gate_level(gate_chirp((double)y - shift, 2.0 * (double)layout->height));
        for (int x = 0; x < layout->width; x++) {
            uint8_t *p = rgba + 4u * ((size_t)y * (size_t)layout->width + (size_t)x);
            double fx = ((double)x + 0.5) / (double)layout->width;
            switch (test) {
            case UMBER_GATE_TEST_BANDING:
                p[0] = gate_level(30.0 + 40.0 * fx);
                p[1] = gate_level(50.0 + 30.0 * fy);
                p[2] = gate_level(90.0 - 20.0 * fx);
                break;
            case UMBER_GATE_TEST_BLOCKINESS: {
                uint8_t v = (((x / 24) + (y / 24)) & 1) != 0 ? 232u : 24u;
                p[0] = v;
                p[1] = v;
                p[2] = v;
                break;
            }
            case UMBER_GATE_TEST_SHIMMER: {
                uint8_t cx = gate_level(gate_chirp((double)x - shift, 2.0 * (double)layout->width));
                p[0] = cx;
                p[1] = chirp_g;
                p[2] = cx;
                break;
            }
            }
            p[3] = 255u;
        }
    }
}

static bool gate_layout_valid(const umber_gate_layout *l) {
    return l != NULL && l->width > 0 && l->height > 0 && l->w > 0 && l->h > 0 && l->x >= 0 && l->y >= 0 &&
           l->x <= l->width - l->w && l->y <= l->height - l->h;
}

static void gate_apply_shadow_ref(const umber_ref_material *mat, const umber_ref_studio *st,
                                  const umber_ref_placement *place, float sx, float sy, double dst[3]) {
    if (mat->elevation <= 0.0f || st->shadow_alpha <= 0.0f) {
        return;
    }
    float ox = st->shadow_dir[0] * mat->elevation;
    float oy = st->shadow_dir[1] * mat->elevation;
    float blur = fmaxf(st->shadow_blur_scale * mat->elevation, 1.0f);
    float denom = blur * 0.5f * GATE_SQRT2_F;
    umber_ref_height_sample hs = umber_ref_eval_height(mat, place, sx - ox, sy - oy);
    float cov = gate_clampf(0.5f - 0.5f * erff(hs.sdf / denom), 0.0f, 1.0f);
    double a = (double)gate_clampf(st->shadow_alpha * place->opacity, 0.0f, 1.0f) * (double)cov;
    if (a > 1e-5) {
        double inv = 1.0 - a;
        dst[0] *= inv;
        dst[1] *= inv;
        dst[2] *= inv;
    }
}

static void gate_apply_rim_light_ref(const umber_ref_material *mat, const umber_ref_placement *place, float sx,
                                     float sy, double dst[3]) {
    if (mat->rim_light_width <= 0.0f || (mat->rim_light_colour[3] <= 0.0f && mat->rim_light_colour2[3] <= 0.0f)) {
        return;
    }
    umber_ref_height_sample hs = umber_ref_eval_height(mat, place, sx, sy);
    float thick = fminf(place->box[2], place->box[3]);
    float cov = gate_band_cover(-hs.sdf, thick, mat->rim_light_width);
    if (cov <= 0.0f) {
        return;
    }
    float ux = cosf(mat->rim_light_angle * GATE_PI_F / 180.0f);
    float uy = sinf(mat->rim_light_angle * GATE_PI_F / 180.0f);
    bool screen_anchor = mat->light_anchor == UMBER_REF_ANCHOR_SCREEN;
    float ref_w = screen_anchor ? fmaxf(place->viewport[0], 1.0f) : place->box[2];
    float ref_h = screen_anchor ? fmaxf(place->viewport[1], 1.0f) : place->box[3];
    float ref_cx = screen_anchor ? 0.5f * ref_w : place->box[0] + 0.5f * place->box[2];
    float ref_cy = screen_anchor ? 0.5f * ref_h : place->box[1] + 0.5f * place->box[3];
    float len = fabsf(ref_w * ux) + fabsf(ref_h * uy);
    float dx = len > 0.0f ? ux / len : 0.0f;
    float dy = len > 0.0f ? uy / len : 0.0f;
    float t = gate_clampf((sx - ref_cx) * dx + (sy - ref_cy) * dy + 0.5f, 0.0f, 1.0f);
    float lo = gate_clampf(t / 0.38f, 0.0f, 1.0f);
    float hi = gate_clampf((t - 0.62f) / 0.38f, 0.0f, 1.0f);
    float tail = gate_clampf(mat->rim_light_tail, 0.0f, 1.0f);
    float col[4];
    for (int k = 0; k < 4; k++) {
        float c0 = mat->rim_light_colour[k];
        float c1 = mat->rim_light_colour2[k];
        col[k] = gate_lerpf(gate_lerpf(c0, c1, lo), gate_lerpf(c1, c0, tail), hi);
    }
    double a = (double)col[3] * (double)cov * (double)place->opacity;
    for (int k = 0; k < 3; k++) {
        dst[k] = (double)col[k] * a * 255.0 + dst[k] * (1.0 - a);
    }
}

bool umber_gate_reference(const uint8_t *backdrop_rgba, const umber_gate_layout *layout, const umber_ref_material *mat,
                          const umber_ref_studio *studio, float radius, double *out_rgb) {
    if (backdrop_rgba == NULL || !gate_layout_valid(layout) || mat == NULL || out_rgb == NULL) {
        return false;
    }
    umber_ref_material m = *mat;
    m.dither = 0.0f;
    umber_ref_studio st = studio != NULL ? *studio : umber_ref_default_studio();
    float r = gate_san_nonneg(radius);
    umber_ref_placement place = {
        .box = {(float)layout->x, (float)layout->y, (float)layout->w, (float)layout->h},
        .radii = {r, r, r, r},
        .opacity = 1.0f,
        .viewport = {(float)layout->width, (float)layout->height},
    };
    umber_ref_take take = {0};
    bool needs_take = m.transmission > 0.0f;
    if (needs_take && !umber_ref_take_filter(backdrop_rgba, layout->width, layout->height, &m, &place, false, &take)) {
        return false;
    }
    bool active_trans = needs_take && (m.compat_flags & UMBER_REF_COMPAT_LEGACY_OVER) == 0;
    double *dst_out = out_rgb;
    for (int y = 0; y < layout->h; y++) {
        float sy = (float)(layout->y + y) + 0.5f;
        for (int x = 0; x < layout->w; x++) {
            float sx = (float)(layout->x + x) + 0.5f;
            const uint8_t *under =
                backdrop_rgba + 4u * ((size_t)(layout->y + y) * (size_t)layout->width + (size_t)(layout->x + x));
            double px[3] = {(double)under[0], (double)under[1], (double)under[2]};
            gate_apply_shadow_ref(&m, &st, &place, sx, sy, px);
            float src[4] = {0};
            float cov = 0.0f;
            umber_ref_eval_pixel(&m, &st, &place, needs_take ? &take : NULL, sx, sy, src, &cov);
            double inv = active_trans ? (1.0 - (double)cov) : (1.0 - (double)src[3] * (double)cov);
            for (int c = 0; c < 3; c++) {
                px[c] = (double)src[c] * 255.0 * (double)cov + px[c] * inv;
            }
            gate_apply_rim_light_ref(&m, &place, sx, sy, px);
            dst_out[0] = px[0];
            dst_out[1] = px[1];
            dst_out[2] = px[2];
            dst_out += 3;
        }
    }
    umber_ref_take_free(&take);
    return true;
}

static double gate_error_at(const uint8_t *drawn, const double *ref, const umber_gate_layout *l, int x, int y, int c) {
    size_t i = (size_t)y * (size_t)l->w + (size_t)x;
    return (double)drawn[4u * i + (size_t)c] - ref[3u * i + (size_t)c];
}

static double gate_mean_error(const uint8_t *drawn, const double *ref, const umber_gate_layout *l, int x, int y,
                              int side, int c) {
    double sum = 0.0;
    for (int j = 0; j < side; j++) {
        for (int i = 0; i < side; i++) {
            sum += gate_error_at(drawn, ref, l, x + i, y + j, c);
        }
    }
    return sum / (double)(side * side);
}

double umber_gate_banding(const uint8_t *drawn_rgba, const double *ref_rgb, const umber_gate_layout *layout) {
    if (drawn_rgba == NULL || ref_rgb == NULL || layout == NULL || layout->w < 3 || layout->h < 3) {
        return 255.0;
    }
    double worst = 0.0;
    for (int x = 1; x < layout->w - 1; x++) {
        for (int c = 0; c < 3; c += 2) {
            double sum = 0.0;
            for (int y = 1; y < layout->h - 1; y++) {
                sum += gate_error_at(drawn_rgba, ref_rgb, layout, x, y, c);
            }
            worst = fmax(worst, fabs(sum / (double)(layout->h - 2)));
        }
    }
    for (int y = 1; y < layout->h - 1; y++) {
        double sum = 0.0;
        for (int x = 1; x < layout->w - 1; x++) {
            sum += gate_error_at(drawn_rgba, ref_rgb, layout, x, y, 1);
        }
        worst = fmax(worst, fabs(sum / (double)(layout->w - 2)));
    }
    return worst;
}

double umber_gate_blockiness(const uint8_t *drawn_rgba, const double *ref_rgb, const umber_gate_layout *layout) {
    if (drawn_rgba == NULL || ref_rgb == NULL || layout == NULL || layout->w < 5 || layout->h < 5) {
        return 255.0;
    }
    double worst = 0.0;
    for (int y = 1; y + 3 <= layout->h - 1; y++) {
        for (int x = 1; x + 3 <= layout->w - 1; x++) {
            for (int c = 0; c < 3; c++) {
                worst = fmax(worst, fabs(gate_mean_error(drawn_rgba, ref_rgb, layout, x, y, 3, c)));
            }
        }
    }
    return worst;
}

double umber_gate_shimmer(const uint8_t *drawn_frames_rgba, const double *ref_frames_rgb,
                          const umber_gate_layout *layout, int frames) {
    if (drawn_frames_rgba == NULL || ref_frames_rgb == NULL || layout == NULL || frames <= 0 || layout->w < 10 ||
        layout->h < 10) {
        return 255.0;
    }
    int across = layout->w - 9;
    int down = layout->h - 9;
    size_t pixels = (size_t)layout->w * (size_t)layout->h;
    double worst = 0.0;
    for (int y = 0; y < down; y++) {
        for (int x = 0; x < across; x++) {
            for (int c = 0; c < 3; c++) {
                double lo = 0.0;
                double hi = 0.0;
                for (int f = 0; f < frames; f++) {
                    const uint8_t *d = drawn_frames_rgba + 4u * pixels * (size_t)f;
                    const double *r = ref_frames_rgb + 3u * pixels * (size_t)f;
                    double e = gate_mean_error(d, r, layout, x + 1, y + 1, 8, c);
                    lo = f == 0 ? e : fmin(lo, e);
                    hi = f == 0 ? e : fmax(hi, e);
                }
                worst = fmax(worst, hi - lo);
            }
        }
    }
    return worst;
}

umber_gate_result umber_gate_judge(double banding, double blockiness, double shimmer) {
    umber_gate_result r = {
        .banding = banding,
        .blockiness = blockiness,
        .shimmer = shimmer,
        .banding_ok = isfinite(banding) && banding <= UMBER_GATE_BANDING_MAX,
        .blockiness_ok = isfinite(blockiness) && blockiness <= UMBER_GATE_BLOCKINESS_MAX,
        .shimmer_ok = isfinite(shimmer) && shimmer <= UMBER_GATE_SHIMMER_MAX,
    };
    r.pass = r.banding_ok && r.blockiness_ok && r.shimmer_ok;
    return r;
}

static umber_ref_studio gate_to_ref_studio(const umber_studio *s) {
    umber_ref_studio out = umber_ref_default_studio();
    if (s == NULL) {
        return out;
    }
    out.count = s->light_count <= UMBER_REF_MAX_SOFTBOXES ? s->light_count : UMBER_REF_MAX_SOFTBOXES;
    for (uint32_t i = 0; i < out.count; i++) {
        memcpy(out.boxes[i].dir, s->lights[i].dir, sizeof out.boxes[i].dir);
        memcpy(out.boxes[i].right, s->lights[i].right, sizeof out.boxes[i].right);
        out.boxes[i].half_angle_x = s->lights[i].half_angle_x;
        out.boxes[i].half_angle_y = s->lights[i].half_angle_y;
        memcpy(out.boxes[i].radiance, s->lights[i].radiance, sizeof out.boxes[i].radiance);
    }
    memcpy(out.ambient_zenith, s->ambient_zenith, sizeof out.ambient_zenith);
    memcpy(out.ambient_horizon, s->ambient_horizon, sizeof out.ambient_horizon);
    memcpy(out.ambient_nadir, s->ambient_nadir, sizeof out.ambient_nadir);
    memcpy(out.shadow_dir, s->shadow_dir, sizeof out.shadow_dir);
    out.shadow_blur_scale = s->shadow_blur_scale;
    out.shadow_alpha = s->shadow_alpha;
    return out;
}

static umber_ref_material gate_to_ref_material(const umber_material *m) {
    umber_ref_material rm = umber_ref_default_material();
    memcpy(rm.base_colour, m->base_colour, sizeof rm.base_colour);
    rm.metallic = m->metallic;
    rm.roughness = m->roughness;
    memcpy(rm.emission, m->emission, sizeof rm.emission);
    rm.emission_glow = m->emission_glow;
    rm.transmission = m->transmission;
    rm.frost = m->frost;
    rm.frost_space = (m->frost_space == UMBER_FROST_EXACT || (m->flags & UMBER_MATERIAL_FLAG_EXACT) != 0)
                         ? UMBER_REF_FROST_EXACT
                         : UMBER_REF_FROST_LINEAR;
    rm.refraction = m->refraction;
    rm.ior = m->ior;
    memcpy(rm.absorption, m->absorption, sizeof rm.absorption);
    rm.rim_band = m->rim_band;
    rm.rim_curve = m->rim_curve;
    rm.edge_gain = m->edge_gain;
    rm.rim_scatter = m->rim_scatter;
    rm.rim_softness = m->rim_softness;
    rm.vivid = m->vivid;
    memcpy(rm.tint, m->tint, sizeof rm.tint);
    rm.light_anchor = (m->light_anchor == UMBER_ANCHOR_ELEMENT || (m->flags & UMBER_MATERIAL_FLAG_ANCHOR_ELEMENT) != 0)
                          ? UMBER_REF_ANCHOR_ELEMENT
                          : UMBER_REF_ANCHOR_SCREEN;
    memcpy(rm.rim_light_colour, m->rim_light_colour, sizeof rm.rim_light_colour);
    memcpy(rm.rim_light_colour2, m->rim_light_colour2, sizeof rm.rim_light_colour2);
    rm.rim_light_width = m->rim_light_width;
    rm.rim_light_angle = m->rim_light_angle;
    rm.rim_light_tail = m->rim_light_tail;
    rm.studio_gain = m->studio_gain;
    rm.elevation = m->elevation;
    rm.bulge = m->bulge;
    memcpy(rm.fallback_colour, m->fallback_colour, sizeof rm.fallback_colour);
    rm.mitred_corners = (m->flags & UMBER_MATERIAL_FLAG_MITRED_CORNERS) != 0;
    rm.dither = 0.0f;
    return rm;
}

static uint32_t gate_find_free_slot(const umber *core) {
    for (uint32_t slot = (uint32_t)UMBER_MAX_IMAGES; slot >= 1u; slot--) {
        if (!umber_has_image(core, slot)) {
            return slot;
        }
    }
    return 0u;
}

static bool gate_run_step(umber *core, umber_target *bg_target, uint32_t slot, const umber_material *mat,
                          const umber_studio *studio, const umber_ref_material *ref_mat,
                          const umber_ref_studio *ref_studio, float radius, const umber_gate_layout *layout,
                          umber_gate_test test, int frame_idx, uint8_t *canvas_rgba, uint8_t *read_rgba,
                          size_t canvas_bytes, uint8_t *surface_rgba, double *ref_rgb) {
    umber_gate_backdrop(test, frame_idx, layout, canvas_rgba);
    if (!umber_image(core, slot, layout->width, layout->height, canvas_rgba)) {
        return false;
    }
    float r = gate_san_nonneg(radius);
    umber_material_placement pl = umber_default_placement(0u);
    pl.backdrop = 1u;
    umber_command cmds[2] = {
        {
            .kind = UMBER_IMAGE,
            .x = 0.0f,
            .y = 0.0f,
            .w = (float)layout->width,
            .h = (float)layout->height,
            .colour = 0xFFFFFFFFu,
            .ref = slot,
        },
        {
            .kind = UMBER_MATERIAL,
            .x = (float)layout->x,
            .y = (float)layout->y,
            .w = (float)layout->w,
            .h = (float)layout->h,
            .radii = {r, r, r, r},
            .ref = 0u,
        },
    };
    umber_frame fr = {
        .commands = cmds,
        .count = 2u,
        .clear = 0xFF000000u,
        .materials = mat,
        .material_count = 1u,
        .placements = &pl,
        .placement_count = 1u,
        .studio = studio,
    };
    umber_target_capture(bg_target);
    if (!umber_draw(core, bg_target, &fr, NULL) || !umber_target_read(bg_target, read_rgba, canvas_bytes)) {
        return false;
    }
    for (int y = 0; y < layout->h; y++) {
        const uint8_t *src = read_rgba + 4u * ((size_t)(layout->y + y) * (size_t)layout->width + (size_t)layout->x);
        memcpy(surface_rgba + 4u * (size_t)y * (size_t)layout->w, src, 4u * (size_t)layout->w);
    }
    return umber_gate_reference(canvas_rgba, layout, ref_mat, ref_studio, radius, ref_rgb);
}

bool umber_gate_verify_material(umber *core, umber_target *bg_target, const umber_material *mat,
                                const umber_studio *studio, float radius, umber_gate_result *out) {
    if (core == NULL || bg_target == NULL || mat == NULL || out == NULL) {
        return false;
    }
    umber_ref_material ref_mat = gate_to_ref_material(mat);
    umber_studio def_studio = umber_default_studio();
    const umber_studio *use_studio = studio != NULL ? studio : &def_studio;
    umber_ref_studio ref_studio = gate_to_ref_studio(use_studio);
    umber_gate_layout layout = umber_gate_layout_for(&ref_mat, radius, 0.0f, 0.0f);
    int cur_w = 0;
    int cur_h = 0;
    umber_target_size(bg_target, &cur_w, &cur_h);
    if ((cur_w != layout.width || cur_h != layout.height) &&
        !umber_target_resize(bg_target, layout.width, layout.height)) {
        return false;
    }
    uint32_t slot = gate_find_free_slot(core);
    if (slot == 0u) {
        return false;
    }
    size_t canvas_px = 0;
    size_t canvas_bytes = 0;
    size_t surf_px = 0;
    size_t shimmer_rgba_bytes = 0;
    size_t shimmer_ref_count = 0;
    size_t shimmer_ref_bytes = 0;
    if (!gate_mul_size((size_t)layout.width, (size_t)layout.height, &canvas_px) ||
        !gate_mul_size(canvas_px, 4u, &canvas_bytes) || !gate_mul_size((size_t)layout.w, (size_t)layout.h, &surf_px) ||
        !gate_mul_size(surf_px, 4u * (size_t)UMBER_GATE_SHIMMER_FRAMES, &shimmer_rgba_bytes) ||
        !gate_mul_size(surf_px, 3u * (size_t)UMBER_GATE_SHIMMER_FRAMES, &shimmer_ref_count) ||
        !gate_mul_size(shimmer_ref_count, sizeof(double), &shimmer_ref_bytes)) {
        return false;
    }
    uint8_t *canvas_rgba = malloc(canvas_bytes);
    uint8_t *read_rgba = malloc(canvas_bytes);
    uint8_t *drawn_buf = malloc(shimmer_rgba_bytes);
    double *ref_buf = malloc(shimmer_ref_bytes);
    bool ok = canvas_rgba != NULL && read_rgba != NULL && drawn_buf != NULL && ref_buf != NULL;
    double banding = 255.0;
    double blockiness = 255.0;
    double shimmer = 255.0;
    if (ok) {
        ok = gate_run_step(core, bg_target, slot, mat, use_studio, &ref_mat, &ref_studio, radius, &layout,
                           UMBER_GATE_TEST_BANDING, 0, canvas_rgba, read_rgba, canvas_bytes, drawn_buf, ref_buf);
    }
    if (ok) {
        banding = umber_gate_banding(drawn_buf, ref_buf, &layout);
        ok = gate_run_step(core, bg_target, slot, mat, use_studio, &ref_mat, &ref_studio, radius, &layout,
                           UMBER_GATE_TEST_BLOCKINESS, 0, canvas_rgba, read_rgba, canvas_bytes, drawn_buf, ref_buf);
    }
    if (ok) {
        blockiness = umber_gate_blockiness(drawn_buf, ref_buf, &layout);
        for (int f = 0; f < UMBER_GATE_SHIMMER_FRAMES && ok; f++) {
            uint8_t *d = drawn_buf + 4u * surf_px * (size_t)f;
            double *r = ref_buf + 3u * surf_px * (size_t)f;
            ok = gate_run_step(core, bg_target, slot, mat, use_studio, &ref_mat, &ref_studio, radius, &layout,
                               UMBER_GATE_TEST_SHIMMER, f, canvas_rgba, read_rgba, canvas_bytes, d, r);
        }
    }
    if (ok) {
        shimmer = umber_gate_shimmer(drawn_buf, ref_buf, &layout, UMBER_GATE_SHIMMER_FRAMES);
        *out = umber_gate_judge(banding, blockiness, shimmer);
    }
    umber_image_drop(core, slot);
    free(ref_buf);
    free(drawn_buf);
    free(read_rgba);
    free(canvas_rgba);
    return ok;
}

typedef struct gate_turn {
    uint32_t until;
    float cosine;
    float sine;
    float cx;
    float cy;
} gate_turn;

typedef struct gate_frame_turns {
    gate_turn turning;
    uint32_t unturned;
} gate_frame_turns;

static uint32_t gate_span_end(uint32_t k, uint32_t count, uint32_t span) {
    if (k >= count) {
        return count;
    }
    uint32_t rem = count - k - 1u;
    return span >= rem ? count : k + 1u + span;
}

static bool gate_material_transmissive(const umber_material *m) {
    return m != NULL && gate_san_clamp(m->transmission, 0.0f, 1.0f, 0.0f) > 0.0f;
}

static const umber_lens *gate_lens_of(const umber_frame *frame, const umber_command *c) {
    return frame->lenses != NULL && c->ref < frame->lens_count ? &frame->lenses[c->ref] : NULL;
}

static const umber_material_placement *gate_placement_of(const umber_frame *frame, const umber_command *c) {
    return frame->placements != NULL && c->ref < frame->placement_count ? &frame->placements[c->ref] : NULL;
}

static const umber_material *gate_material_of(const umber_frame *frame, const umber_material_placement *p) {
    return p != NULL && frame->materials != NULL && p->material < frame->material_count ? &frame->materials[p->material]
                                                                                        : NULL;
}

static uint32_t gate_unturned_end(const umber_frame *frame, const umber_command *c, uint32_t k) {
    if (c->kind == UMBER_LENS) {
        const umber_lens *lens = gate_lens_of(frame, c);
        return gate_span_end(k, frame->count, lens != NULL ? lens->fallbacks : 0u);
    }
    if (c->kind == UMBER_MATERIAL) {
        const umber_material_placement *p = gate_placement_of(frame, c);
        const umber_material *m = gate_material_of(frame, p);
        if (p == NULL || m == NULL) {
            return gate_span_end(k, frame->count, 0u);
        }
        if (gate_material_transmissive(m)) {
            return gate_span_end(k, frame->count, p->fallbacks);
        }
    }
    return 0u;
}

static const gate_turn *gate_frame_turn_at(gate_frame_turns *st, const umber_frame *frame, const umber_command *c,
                                           uint32_t k) {
    if (c->kind == UMBER_TURN) {
        float a = c->p[0] * GATE_PI_F / 180.0f;
        st->turning = (gate_turn){
            .until = gate_span_end(k, frame->count, c->ref),
            .cosine = cosf(a),
            .sine = sinf(a),
            .cx = c->x + 0.5f * c->w,
            .cy = c->y + 0.5f * c->h,
        };
    }
    const gate_turn *t = &st->turning;
    bool turns_cmd = c->kind != UMBER_TURN && c->kind != UMBER_TEXT;
    bool active = k < t->until && k >= st->unturned && turns_cmd;
    uint32_t fb_end = gate_unturned_end(frame, c, k);
    if (fb_end > st->unturned) {
        st->unturned = fb_end;
    }
    bool identity = fb_end != 0u && t->sine == 0.0f && t->cosine == 1.0f;
    return active && !identity ? t : NULL;
}

static void gate_turned_bounds(const gate_turn *t, double x0, double y0, double x1, double y1, double out[4]) {
    double cx = (double)t->cx;
    double cy = (double)t->cy;
    double cs = (double)t->cosine;
    double sn = (double)t->sine;
    for (int corner = 0; corner < 4; corner++) {
        double dx = ((corner & 1) != 0 ? x1 : x0) - cx;
        double dy = ((corner & 2) != 0 ? y1 : y0) - cy;
        double x = cx + cs * dx - sn * dy;
        double y = cy + sn * dx + cs * dy;
        out[0] = corner == 0 ? x : fmin(out[0], x);
        out[1] = corner == 0 ? y : fmin(out[1], y);
        out[2] = corner == 0 ? x : fmax(out[2], x);
        out[3] = corner == 0 ? y : fmax(out[3], y);
    }
}

static void gate_clip_of(const int32_t *clips, uint32_t count, uint16_t n, float out[4]) {
    out[0] = -1e9f;
    out[1] = -1e9f;
    out[2] = 1e9f;
    out[3] = 1e9f;
    if (n == 0u || clips == NULL || (uint32_t)n > count) {
        return;
    }
    const int32_t *cr = &clips[4u * (size_t)(n - 1u)];
    out[0] = (float)cr[0];
    out[1] = (float)cr[1];
    out[2] = (float)((int64_t)cr[0] + (int64_t)cr[2]);
    out[3] = (float)((int64_t)cr[1] + (int64_t)cr[3]);
}

static bool gate_shape_visible(const umber_command *c, const float clip[4], const gate_turn *turned) {
    if (!isfinite(c->x) || !isfinite(c->y) || !isfinite(c->w) || !isfinite(c->h) || !(c->w > 0.0f && c->h > 0.0f)) {
        return false;
    }
    double bounds[4] = {(double)c->x - 1.0, (double)c->y - 1.0, (double)c->x + (double)c->w + 1.0,
                        (double)c->y + (double)c->h + 1.0};
    if (turned != NULL) {
        gate_turned_bounds(turned, bounds[0], bounds[1], bounds[2], bounds[3], bounds);
    }
    double cx0 = fmax(bounds[0], (double)clip[0]);
    double cy0 = fmax(bounds[1], (double)clip[1]);
    double cx1 = fmin(bounds[2], (double)clip[2]);
    double cy1 = fmin(bounds[3], (double)clip[3]);
    return cx1 > cx0 && cy1 > cy0;
}

static float gate_legacy_rim_reads(const umber_lens *lens, float thick) {
    if (lens->band <= 0.0f) {
        return 0.0f;
    }
    if (lens->waist > 0.0f && lens->span > 0.0f) {
        return fabsf(lens->reach) + lens->scatter;
    }
    float most = fmaxf(lens->reach, 0.0f);
    float deepest = fminf(lens->band, thick * 0.5f);
    for (int i = 0; i <= 64; i++) {
        float d = deepest * (float)i / 64.0f;
        float k = 1.0f - d / lens->band;
        most = fmaxf(most, -lens->reach * k * k + lens->scatter * k + d - thick);
    }
    return ceilf(most);
}

static float gate_take_margin(float w, float h, const float radii[4], float refraction, float rim_band,
                              float rim_scatter, float rim_softness, float bulge, float waist, float span,
                              bool mitred) {
    if (!(w > 0.0f && h > 0.0f)) {
        return 0.0f;
    }
    double rho0 = 0.5 * fmin((double)w, (double)h);
    double band_eff = fmin(fmax((double)rim_band, 0.0), rho0);
    bool has_tight = false;
    if (band_eff > 0.0 && !mitred) {
        for (int k = 0; k < 4; k++) {
            double rk = isfinite(radii[k]) ? fmin(fmax((double)radii[k], 0.0), rho0) : 0.0;
            if (rk < band_eff) {
                has_tight = true;
                break;
            }
        }
    }
    double abs_ref = fabs((double)refraction);
    double pos_scat = fmax((double)rim_scatter, 0.0);
    double pos_soft = isfinite(rim_softness) && rim_softness > 0.0f ? (double)rim_softness : 0.0;
    double rim_disp = rim_band > 0.0f
                          ? ((has_tight ? (1.70 * abs_ref + 1.35 * pos_scat) : (abs_ref + pos_scat)) + 3.5 * pos_soft)
                          : 0.0;
    double dome_disp = 0.0;
    if (abs_ref > 0.0 && bulge != 0.0f && rho0 > 0.0) {
        double prod = (double)refraction * (double)bulge;
        if (!isfinite((float)prod)) {
            return INFINITY;
        }
        double rb = abs_ref * fabs((double)bulge);
        dome_disp = GATE_DOME_SLOPE_K * rb;
        if (waist > 0.0f && span > 0.0f) {
            double wr = fmin(fmax((double)waist / rho0, 0.0), 1.0);
            double alpha = wr * (2.0 - wr);
            dome_disp += 2.0 * rho0 * alpha * (2.0 * GATE_DOME_SLOPE_K) * rb / (double)span;
        }
    }
    double total = ceil(rim_disp + dome_disp);
    return isfinite(total) && total <= 1e9 ? (float)total : INFINITY;
}

static void gate_blur_kernel(double deviation, int glass_mode, int *out_f, float *out_sigma, float *out_radius) {
    int f = 1;
    while (f * 2 <= GATE_LARGEST_FACTOR && (double)(f * 2) <= deviation / 2.5) {
        f *= 2;
    }
    double left = deviation * deviation / ((double)f * (double)f) - (f > 1 ? 1.0 / 3.0 : 0.0);
    *out_f = f;
    *out_sigma = (float)sqrt(fmax(left, 0.25));
    *out_radius = ceilf((glass_mode == UMBER_GLASS_REDUCED ? 2.0f : 3.5f) * (*out_sigma));
}

static uint64_t gate_snap_region(const double bounds[4], float margin, int f, uint64_t per_texel, uint32_t max_w,
                                 uint32_t max_h) {
    if (!isfinite(margin)) {
        return UINT64_MAX;
    }
    double fx0 = floor((bounds[0] - (double)margin) / (double)f);
    double fy0 = floor((bounds[1] - (double)margin) / (double)f);
    double fx1 = ceil((bounds[2] + (double)margin) / (double)f);
    double fy1 = ceil((bounds[3] + (double)margin) / (double)f);
    if (!isfinite(fx0) || !isfinite(fy0) || !isfinite(fx1) || !isfinite(fy1)) {
        return UINT64_MAX;
    }
    double lim = (double)(INT32_MAX / (4 * f));
    if (fx0 < -lim || fy0 < -lim || fx1 > lim || fy1 > lim || fx1 <= fx0 || fy1 <= fy0) {
        return UINT64_MAX;
    }
    int64_t x0 = (int64_t)fx0 * (int64_t)f;
    int64_t y0 = (int64_t)fy0 * (int64_t)f;
    int64_t rw = (int64_t)fx1 * (int64_t)f - x0;
    int64_t rh = (int64_t)fy1 * (int64_t)f - y0;
    if (x0 < INT32_MIN || y0 < INT32_MIN || x0 > INT32_MAX || y0 > INT32_MAX || rw > INT32_MAX || rh > INT32_MAX) {
        return UINT64_MAX;
    }
    uint64_t lw = (uint64_t)(rw / (int64_t)f);
    uint64_t lh = (uint64_t)(rh / (int64_t)f);
    if ((max_w != 0u && lw > max_w) || (max_h != 0u && lh > max_h) || (lw > 0u && lh > UINT64_MAX / per_texel / lw)) {
        return UINT64_MAX;
    }
    return lw * lh * per_texel;
}

static uint64_t gate_plan_lens_cost(const umber_command *c, const umber_lens *lens, const gate_turn *turned,
                                    float bulge, float rim_softness, bool legacy_sizing, bool mitred, int glass_mode,
                                    uint32_t max_w, uint32_t max_h) {
    double deviation = isfinite(lens->deviation) && lens->deviation > 0.0f ? (double)lens->deviation : 0.0;
    bool copy_only = !legacy_sizing && !(deviation > 0.0);
    int f = 1;
    float sigma = 0.0f;
    float radius = 0.0f;
    if (!copy_only) {
        gate_blur_kernel(deviation, glass_mode, &f, &sigma, &radius);
    }
    float disp_m = legacy_sizing ? gate_legacy_rim_reads(lens, fminf(c->w, c->h))
                                 : gate_take_margin(c->w, c->h, c->radii, -lens->reach, lens->band, lens->scatter, 0.0f,
                                                    bulge, lens->waist, lens->span, mitred);
    if (legacy_sizing && turned != NULL && lens->band > 0.0f) {
        disp_m = fabsf(lens->reach) + fabsf(lens->scatter);
    }
    if (!isfinite(disp_m) || !isfinite(c->x) || !isfinite(c->y) || !isfinite(c->w) || !isfinite(c->h) || c->w < 0.0f ||
        c->h < 0.0f) {
        return UINT64_MAX;
    }
    double bounds[4] = {(double)c->x, (double)c->y, (double)c->x + (double)c->w, (double)c->y + (double)c->h};
    if (turned != NULL) {
        gate_turned_bounds(turned, bounds[0], bounds[1], bounds[2], bounds[3], bounds);
    }
    float margin = disp_m + (radius + 2.0f) * (float)f;
    uint64_t cost = gate_snap_region(bounds, margin, f, copy_only ? 8u : 16u, max_w, max_h);
    if (cost == UINT64_MAX || legacy_sizing || !(lens->band > 0.0f) || !isfinite(rim_softness) ||
        !(rim_softness > 0.0f)) {
        return cost;
    }
    double rim_dev = hypot(deviation, (double)rim_softness);
    if (!isfinite(rim_dev)) {
        return UINT64_MAX;
    }
    int rf = 1;
    float rim_sigma = 0.0f;
    float rim_radius = 0.0f;
    gate_blur_kernel(rim_dev, glass_mode, &rf, &rim_sigma, &rim_radius);
    float rim_margin = disp_m + (rim_radius + 2.0f) * (float)rf;
    if (glass_mode != UMBER_GLASS_REDUCED) {
        float full_m = gate_take_margin(c->w, c->h, c->radii, -lens->reach, lens->band, lens->scatter, rim_softness,
                                        bulge, lens->waist, lens->span, mitred);
        rim_margin = fmaxf(rim_margin, full_m);
    }
    uint64_t rim_cost = gate_snap_region(bounds, rim_margin, rf, 16u, max_w, max_h);
    if (rim_cost == UINT64_MAX || rim_cost > UINT64_MAX - cost) {
        return UINT64_MAX;
    }
    return cost + rim_cost;
}

static bool gate_admit_candidate(uint32_t k, const umber_command *c, const float clip[4], const umber_lens *lens,
                                 const gate_turn *turned, float bulge, float rim_softness, bool legacy_sizing,
                                 bool mitred, int glass_mode, uint32_t max_w, uint32_t max_h,
                                 umber_gate_lens_summary *s) {
    if (!isfinite(lens->opacity) || lens->opacity <= 0.0f) {
        return false;
    }
    if (glass_mode == UMBER_GLASS_FALLBACK) {
        s->candidate_count++;
        return false;
    }
    if (!gate_shape_visible(c, clip, turned)) {
        return true;
    }
    s->candidate_count++;
    uint64_t cost =
        gate_plan_lens_cost(c, lens, turned, bulge, rim_softness, legacy_sizing, mitred, glass_mode, max_w, max_h);
    s->total_bytes = gate_sat_add_u64(s->total_bytes, cost);
    bool is_screen = lens->backdrop == UMBER_BACKDROP_SCREEN;
    if (s->admitted_count == (uint32_t)UMBER_GATE_MAX_LENSES || cost > UMBER_GATE_LENS_BUDGET_BYTES ||
        s->admitted_bytes > UMBER_GATE_LENS_BUDGET_BYTES - cost || (!is_screen && lens->backdrop > k)) {
        s->dropped_count++;
        return false;
    }
    s->admitted_count++;
    s->admitted_bytes += cost;
    return true;
}

static umber_lens gate_material_lens_view(const umber_material *m, const umber_material_placement *p, float opacity) {
    bool folded = isfinite(p->fold) && isfinite(p->waist) && isfinite(p->span) && p->waist > 0.0f && p->span > 0.0f;
    return (umber_lens){
        .deviation = gate_san_nonneg(m->frost),
        .reach = -gate_san_finite(m->refraction, 0.0f),
        .band = gate_san_nonneg(m->rim_band),
        .scatter = gate_san_nonneg(m->rim_scatter),
        .vivid = gate_san_finite(m->vivid, 0.0f),
        .opacity = opacity,
        .fold = folded ? p->fold : 0.0f,
        .waist = folded ? p->waist : 0.0f,
        .span = folded ? p->span : 1.0f,
        .backdrop = p->backdrop,
        .fallbacks = p->fallbacks,
        .rim_curve = gate_san_clamp(m->rim_curve, 0.0f, 1.0f, 0.0f),
        .reflect_sources = p->reflect_sources,
    };
}

bool umber_gate_lens_charge_frame(const umber_frame *frame, int width, int height, int glass_mode,
                                  uint32_t max_render_width, uint32_t max_render_height, umber_gate_lens_summary *out) {
    if (frame == NULL || out == NULL || width < 0 || height < 0 || (frame->count > 0u && frame->commands == NULL)) {
        return false;
    }
    if (glass_mode != UMBER_GLASS_FULL && glass_mode != UMBER_GLASS_REDUCED && glass_mode != UMBER_GLASS_FALLBACK) {
        return false;
    }
    umber_gate_lens_summary s = {0};
    uint32_t skip = 0u;
    gate_frame_turns turns_state = {0};
    for (uint32_t k = 0u; k < frame->count; k++) {
        if (k < skip) {
            continue;
        }
        const umber_command *c = &frame->commands[k];
        const gate_turn *turned = gate_frame_turn_at(&turns_state, frame, c, k);
        if (c->kind == UMBER_LENS) {
            const umber_lens *lens = gate_lens_of(frame, c);
            if (lens == NULL) {
                continue;
            }
            float clip[4];
            gate_clip_of(frame->clips, frame->clip_count, c->clip, clip);
            if (gate_admit_candidate(k, c, clip, lens, turned, 0.0f, 0.0f, true, false, glass_mode, max_render_width,
                                     max_render_height, &s)) {
                uint32_t end = gate_span_end(k, frame->count, lens->fallbacks);
                skip = end > skip ? end : skip;
            }
        } else if (c->kind == UMBER_MATERIAL) {
            const umber_material_placement *p = gate_placement_of(frame, c);
            const umber_material *m = gate_material_of(frame, p);
            if (p == NULL || m == NULL) {
                continue;
            }
            float opacity = gate_san_clamp(p->opacity, 0.0f, 1.0f, 0.0f);
            if (!gate_material_transmissive(m)) {
                if (opacity > 0.0f) {
                    uint32_t end = gate_span_end(k, frame->count, p->fallbacks);
                    skip = end > skip ? end : skip;
                }
                continue;
            }
            float clip[4];
            gate_clip_of(frame->clips, frame->clip_count, c->clip, clip);
            umber_lens view = gate_material_lens_view(m, p, opacity);
            float bulge = gate_san_finite(m->bulge, 0.0f);
            float rim_soft = gate_san_nonneg(m->rim_softness);
            bool mitred = (m->flags & UMBER_MATERIAL_FLAG_MITRED_CORNERS) != 0u;
            if (gate_admit_candidate(k, c, clip, &view, turned, bulge, rim_soft, false, mitred, glass_mode,
                                     max_render_width, max_render_height, &s)) {
                uint32_t end = gate_span_end(k, frame->count, p->fallbacks);
                skip = end > skip ? end : skip;
            }
        }
    }
    s.over_count = s.candidate_count > (uint32_t)UMBER_GATE_MAX_LENSES;
    s.over_budget = s.total_bytes > UMBER_GATE_LENS_BUDGET_BYTES;
    *out = s;
    return true;
}

umber_gate_governor_config umber_gate_governor_default_config(void) {
    return (umber_gate_governor_config){
        .budget_ns = UINT64_C(1000000),
        .demote_ns = UINT64_C(850000),
        .promote_ns = UINT64_C(550000),
        .demote_frames = 3u,
        .promote_frames = 60u,
    };
}

void umber_gate_governor_init(umber_gate_governor *gov, const umber_gate_governor_config *cfg) {
    if (gov == NULL) {
        return;
    }
    umber_gate_governor_config def = umber_gate_governor_default_config();
    umber_gate_governor_config c = cfg != NULL ? *cfg : def;
    if (c.budget_ns == 0u) {
        c.budget_ns = def.budget_ns;
    }
    if (c.demote_ns == 0u || c.demote_ns > c.budget_ns) {
        c.demote_ns = c.demote_ns == 0u ? (c.budget_ns * 85u) / 100u : c.budget_ns;
    }
    if (c.promote_ns == 0u || c.promote_ns >= c.demote_ns) {
        c.promote_ns = (c.demote_ns * 65u) / 100u;
    }
    if (c.demote_frames == 0u) {
        c.demote_frames = 1u;
    }
    if (c.promote_frames == 0u) {
        c.promote_frames = 1u;
    }
    *gov = (umber_gate_governor){
        .cfg = c,
        .mode = UMBER_GLASS_FULL,
        .promote_backoff = 1u,
    };
}

static uint32_t gate_governor_promote_need(const umber_gate_governor *gov) {
    uint32_t mult = gov->promote_backoff > 0u ? gov->promote_backoff : 1u;
    uint64_t need = (uint64_t)gov->cfg.promote_frames * (uint64_t)mult;
    return need > (uint64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)need;
}

static void gate_governor_note_demote(umber_gate_governor *gov) {
    if (gov->last_promote_obs != 0u && gov->observations - gov->last_promote_obs <= (uint64_t)gov->cfg.promote_frames) {
        uint32_t mult = gov->promote_backoff > 0u ? gov->promote_backoff : 1u;
        gov->promote_backoff = mult < 32u ? mult * 2u : 32u;
    }
    gov->last_promote_obs = 0u;
    gov->over_streak = 0u;
    gov->under_streak = 0u;
    gov->transitions++;
}

static void gate_governor_note_promote(umber_gate_governor *gov) {
    gov->last_promote_obs = gov->observations;
    gov->under_streak = 0u;
    gov->over_streak = 0u;
    gov->transitions++;
}

umber_glass umber_gate_governor_observe(umber_gate_governor *gov, uint64_t gpu_ns, uint32_t lens_count) {
    if (gov == NULL) {
        return UMBER_GLASS_FULL;
    }
    if (gpu_ns == 0u) {
        return gov->mode;
    }
    gov->observations++;
    gov->ema_ns = gov->observations == 1u ? gpu_ns : (gov->ema_ns - gov->ema_ns / 8u + gpu_ns / 8u);
    if (gov->last_promote_obs != 0u && gov->observations - gov->last_promote_obs > (uint64_t)gov->cfg.promote_frames) {
        gov->promote_backoff = 1u;
        gov->last_promote_obs = 0u;
    }
    if (gov->mode != UMBER_GLASS_FALLBACK && lens_count == 0u) {
        return gov->mode;
    }
    uint32_t promote_need = gate_governor_promote_need(gov);
    switch (gov->mode) {
    case UMBER_GLASS_FULL:
        if (gpu_ns >= gov->cfg.demote_ns) {
            gov->over_streak++;
            gov->under_streak = 0u;
            if (gov->over_streak >= gov->cfg.demote_frames) {
                gov->mode = UMBER_GLASS_REDUCED;
                gate_governor_note_demote(gov);
            }
        } else {
            gov->over_streak = 0u;
        }
        return gov->mode;
    case UMBER_GLASS_REDUCED:
        if (gpu_ns >= gov->cfg.demote_ns) {
            gov->over_streak++;
            gov->under_streak = 0u;
            if (gov->over_streak >= gov->cfg.demote_frames) {
                gov->mode = UMBER_GLASS_FALLBACK;
                gate_governor_note_demote(gov);
            }
        } else if (gpu_ns <= gov->cfg.promote_ns) {
            gov->under_streak++;
            gov->over_streak = 0u;
            if (gov->under_streak >= promote_need) {
                gov->mode = UMBER_GLASS_FULL;
                gate_governor_note_promote(gov);
            }
        } else {
            gov->over_streak = 0u;
            gov->under_streak = 0u;
        }
        return gov->mode;
    case UMBER_GLASS_FALLBACK:
        if (gpu_ns <= gov->cfg.promote_ns) {
            gov->under_streak++;
            gov->over_streak = 0u;
            if (gov->under_streak >= promote_need) {
                gov->mode = UMBER_GLASS_REDUCED;
                gate_governor_note_promote(gov);
            }
        } else {
            gov->under_streak = 0u;
            gov->over_streak = 0u;
        }
        return gov->mode;
    }
    return gov->mode;
}
