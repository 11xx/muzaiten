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
};

static const double GATE_PI = 3.14159265358979323846;
static const float GATE_PI_F = 3.14159265358979323846f;
static const float GATE_SQRT2_F = 1.41421356237309504880f;

static float gate_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static float gate_lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static float gate_san_nonneg(float x) {
    return isfinite(x) && x > 0.0f ? x : 0.0f;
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

bool umber_gate_lens_charge_frame(const umber_frame *frame, int width, int height, int glass_mode,
                                  uint32_t max_render_width, uint32_t max_render_height, umber_gate_lens_summary *out) {
    if (frame == NULL || out == NULL || width < 0 || height < 0 || (frame->count > 0u && frame->commands == NULL)) {
        return false;
    }
    if (glass_mode != UMBER_GLASS_FULL && glass_mode != UMBER_GLASS_REDUCED && glass_mode != UMBER_GLASS_FALLBACK) {
        return false;
    }
    umber_frame_lens_summary s = umber_estimate_frame_lenses(frame, (umber_glass)glass_mode, max_render_width,
                                                             max_render_height, NULL, 0u, NULL);
    *out = (umber_gate_lens_summary){
        .candidate_count = s.candidate_count,
        .admitted_count = s.admitted_count,
        .dropped_count = s.dropped_count,
        .total_bytes = s.total_bytes,
        .admitted_bytes = s.admitted_bytes,
        .over_count = s.over_count,
        .over_budget = s.over_budget,
    };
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
