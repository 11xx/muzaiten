/* Pure zero-dependency lens backdrop planner and public pre-build charge estimator. */
#include "lens_plan.h"

#include <limits.h>
#include <math.h>
#include <string.h>

static const double DOME_SLOPE_K = 1.53960071783900203869; /* 8 / (3 * sqrt(3)) */

static float san_finite(float x, float def) {
    return isfinite(x) ? x : def;
}

static float san_clamp(float x, float lo, float hi, float def) {
    return isfinite(x) ? fminf(fmaxf(x, lo), hi) : def;
}

static float san_nonneg(float x) {
    return isfinite(x) && x > 0.0f ? x : 0.0f;
}

static uint64_t sat_add_u64(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

static bool turn_is_non_identity(const umber_lens_turn *t) {
    return t != NULL && t->active && !(t->sine == 0.0f && t->cosine == 1.0f);
}

/* Shared turn-angle conversion matching core.c: multiply by pi before dividing by 180, and
 * return identity without invoking libm when the radian product is non-finite. */
umber_lens_turn umber_lens_turn_from_angle(float degrees, float cx, float cy) {
    float a = degrees * 3.14159265358979f / 180.0f;
    if (!isfinite(a)) {
        return (umber_lens_turn){.active = true, .cosine = 1.0f, .sine = 0.0f, .cx = cx, .cy = cy};
    }
    return (umber_lens_turn){.active = true, .cosine = cosf(a), .sine = sinf(a), .cx = cx, .cy = cy};
}

void umber_lens_turned_bounds_f64(const umber_lens_turn *t, double x0, double y0, double x1, double y1, double out[4]) {
    double cx = (double)t->cx;
    double cy = (double)t->cy;
    double cs = (double)t->cosine;
    double sn = (double)t->sine;
    double dx0 = x0 - cx;
    double dy0 = y0 - cy;
    out[0] = out[2] = cx + cs * dx0 - sn * dy0;
    out[1] = out[3] = cy + sn * dx0 + cs * dy0;
    for (int corner = 1; corner < 4; corner++) {
        double dx = ((corner & 1) ? x1 : x0) - cx;
        double dy = ((corner & 2) ? y1 : y0) - cy;
        double x = cx + cs * dx - sn * dy;
        double y = cy + sn * dx + cs * dy;
        out[0] = fmin(out[0], x);
        out[1] = fmin(out[1], y);
        out[2] = fmax(out[2], x);
        out[3] = fmax(out[3], y);
    }
}

/* Maximum distance past a legacy lens box its rim may sample; folded lenses read full reach + scatter. */
static float legacy_rim_reads(const umber_lens *lens, float thick) {
    if (lens->band <= 0.0f) {
        return 0.0f;
    }
    if (lens->waist > 0.0f && lens->span > 0.0f) {
        return fabsf(lens->reach) + lens->scatter;
    }
    float most = fmaxf(lens->reach, 0.0f);
    float deepest = fminf(lens->band, thick / 2.0f);
    for (int i = 0; i <= 64; i++) {
        float d = deepest * (float)i / 64.0f;
        float k = 1.0f - d / lens->band;
        most = fmaxf(most, -lens->reach * k * k + lens->scatter * k + d - thick);
    }
    return ceilf(most);
}

/* Closed-form conservative backdrop sample margin covering rim, scatter, softness, and dome. */
static float take_margin(float w, float h, const float radii[4], float refraction, float rim_band, float rim_scatter,
                         float rim_softness, float bulge, float waist, float span, bool mitred) {
    if (!(w > 0.0f && h > 0.0f)) {
        return 0.0f;
    }
    double rho0 = 0.5 * fmin((double)w, (double)h);
    double band_eff = fmin(fmax((double)rim_band, 0.0), rho0);
    bool has_tight_corner = false;
    if (band_eff > 0.0 && !mitred) {
        for (int k = 0; k < 4; k++) {
            float r_in = radii != NULL ? radii[k] : 0.0f;
            double rk = isfinite(r_in) ? fmin(fmax((double)r_in, 0.0), rho0) : 0.0;
            if (rk < band_eff) {
                has_tight_corner = true;
                break;
            }
        }
    }
    double abs_ref = fabs((double)refraction);
    double pos_scat = fmax((double)rim_scatter, 0.0);
    double pos_soft = isfinite(rim_softness) && rim_softness > 0.0f ? (double)rim_softness : 0.0;
    double rim_disp =
        rim_band > 0.0f
            ? ((has_tight_corner ? (1.70 * abs_ref + 1.35 * pos_scat) : (abs_ref + pos_scat)) + 3.5 * pos_soft)
            : 0.0;
    double dome_disp = 0.0;
    if (abs_ref > 0.0 && bulge != 0.0f && rho0 > 0.0) {
        double prod = (double)refraction * (double)bulge;
        if (!isfinite((float)prod)) {
            return INFINITY;
        }
        double rb = abs_ref * fabs((double)bulge);
        dome_disp = DOME_SLOPE_K * rb;
        if (waist > 0.0f && span > 0.0f) {
            double wr = fmin(fmax((double)waist / rho0, 0.0), 1.0);
            double alpha = wr * (2.0 - wr);
            dome_disp += 2.0 * rho0 * alpha * (2.0 * DOME_SLOPE_K) * rb / (double)span;
        }
    }
    double total = ceil(rim_disp + dome_disp);
    if (!isfinite(total) || total > 1e9) {
        return INFINITY;
    }
    return (float)total;
}

bool umber_lens_take_is_copy_only(const umber_lens *lens, bool legacy_sizing, uint32_t faults) {
    double deviation = (faults & UMBER_FAULT_UNBLURRED) ? 0.0 : lens->deviation;
    if (!isfinite(deviation) || deviation < 0.0) {
        deviation = 0.0;
    }
    return !legacy_sizing && !(deviation > 0.0);
}

bool umber_lens_take_has_rim_blur(const umber_lens *lens, float rim_softness, bool legacy_sizing, uint32_t faults) {
    return !legacy_sizing && (faults & UMBER_FAULT_UNBLURRED) == 0 && lens->band > 0.0f && isfinite(rim_softness) &&
           rim_softness > 0.0f;
}

bool umber_lens_take_needs_blur(const umber_lens *lens, float rim_softness, bool legacy_sizing, uint32_t faults) {
    return !umber_lens_take_is_copy_only(lens, legacy_sizing, faults) ||
           umber_lens_take_has_rim_blur(lens, rim_softness, legacy_sizing, faults);
}

static uint64_t snap_take_region(const double bounds[4], float margin, int f, uint64_t per_texel, uint32_t max_w,
                                 uint32_t max_h, int32_t out_region[4]) {
    if (!isfinite(margin)) {
        return UINT64_MAX;
    }
    double fx0 = floor((bounds[0] - margin) / f);
    double fy0 = floor((bounds[1] - margin) / f);
    double fx1 = ceil((bounds[2] + margin) / f);
    double fy1 = ceil((bounds[3] + margin) / f);
    if (!isfinite(fx0) || !isfinite(fy0) || !isfinite(fx1) || !isfinite(fy1)) {
        return UINT64_MAX;
    }
    double lim = (double)(INT32_MAX / (4 * f));
    if (fx0 < -lim || fy0 < -lim || fx1 > lim || fy1 > lim || fx1 <= fx0 || fy1 <= fy0) {
        return UINT64_MAX;
    }
    int64_t x0 = (int64_t)fx0 * f;
    int64_t y0 = (int64_t)fy0 * f;
    int64_t rw = (int64_t)fx1 * f - x0;
    int64_t rh = (int64_t)fy1 * f - y0;
    if (x0 < INT32_MIN || y0 < INT32_MIN || x0 > INT32_MAX || y0 > INT32_MAX || rw > INT32_MAX || rh > INT32_MAX) {
        return UINT64_MAX;
    }
    out_region[0] = (int32_t)x0;
    out_region[1] = (int32_t)y0;
    out_region[2] = (int32_t)rw;
    out_region[3] = (int32_t)rh;
    uint64_t lw = (uint64_t)(rw / f);
    uint64_t lh = (uint64_t)(rh / f);
    if ((max_w != 0 && lw > max_w) || (max_h != 0 && lh > max_h) || (lw > 0 && lh > UINT64_MAX / per_texel / lw)) {
        return UINT64_MAX;
    }
    return lw * lh * per_texel;
}

static void blur_kernel_params(double deviation, uint32_t faults, umber_glass glass, int *out_f, float *out_sigma,
                               float *out_radius) {
    int f = 1;
    while (f * 2 <= UMBER_LENS_LARGEST_FACTOR && f * 2 <= deviation / 2.5) {
        f *= 2;
    }
    if (faults & UMBER_FAULT_COARSE) {
        f *= 4;
    }
    /* tent downsample and linear reconstruction each contribute f^2 / 6 variance */
    double left = deviation * deviation / ((double)f * f) - (f > 1 ? 1.0 / 3.0 : 0.0);
    *out_f = f;
    *out_sigma = (float)sqrt(fmax(left, 0.25));
    *out_radius = ceilf((glass == UMBER_GLASS_REDUCED ? 2.0f : 3.5f) * (*out_sigma));
}

uint64_t umber_lens_plan_geometry(float x, float y, float w, float h, const float radii[4], const umber_lens *lens,
                                  const umber_lens_turn *turned, float bulge, float rim_softness, bool legacy_sizing,
                                  bool mitred, uint32_t faults, umber_glass glass, uint32_t max_w, uint32_t max_h,
                                  umber_lens_estimate *out) {
    memset(out, 0, sizeof *out);
    double deviation = (faults & UMBER_FAULT_UNBLURRED) ? 0.0 : lens->deviation;
    if (!isfinite(deviation) || deviation < 0.0) {
        deviation = 0.0;
    }
    bool copy_only = umber_lens_take_is_copy_only(lens, legacy_sizing, faults);
    out->copy_only = copy_only;
    int f = 1;
    if (copy_only) {
        out->factor = 1;
    } else {
        blur_kernel_params(deviation, faults, glass, &f, &out->sigma, &out->radius);
        out->factor = f;
    }
    bool has_turn = turn_is_non_identity(turned);
    float disp_m = legacy_sizing ? legacy_rim_reads(lens, fminf(w, h))
                                 : take_margin(w, h, radii, -lens->reach, lens->band, lens->scatter, 0.0f, bulge,
                                               lens->waist, lens->span, mitred);
    if (legacy_sizing && has_turn && lens->band > 0.0f) {
        disp_m = fabsf(lens->reach) + fabsf(lens->scatter);
    }
    if (!isfinite(disp_m) || !isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) || w < 0.0f || h < 0.0f) {
        out->bytes = UINT64_MAX;
        return UINT64_MAX;
    }
    double bounds[4] = {(double)x, (double)y, (double)x + (double)w, (double)y + (double)h};
    if (has_turn) {
        umber_lens_turned_bounds_f64(turned, bounds[0], bounds[1], bounds[2], bounds[3], bounds);
    }
    float margin = disp_m + (out->radius + 2.0f) * (float)f;
    uint64_t cost = snap_take_region(bounds, margin, f, copy_only ? 8u : 16u, max_w, max_h, out->region);
    if (cost == UINT64_MAX || !umber_lens_take_has_rim_blur(lens, rim_softness, legacy_sizing, faults)) {
        out->bytes = cost;
        return cost;
    }
    double rim_dev = hypot(deviation, (double)rim_softness);
    if (!isfinite(rim_dev)) {
        out->bytes = UINT64_MAX;
        return UINT64_MAX;
    }
    int rf = 1;
    blur_kernel_params(rim_dev, faults, glass, &rf, &out->rim_sigma, &out->rim_radius);
    out->rim_factor = rf;
    float rim_margin = disp_m + (out->rim_radius + 2.0f) * (float)rf;
    if (glass != UMBER_GLASS_REDUCED) {
        float full_m = take_margin(w, h, radii, -lens->reach, lens->band, lens->scatter, rim_softness, bulge,
                                   lens->waist, lens->span, mitred);
        rim_margin = fmaxf(rim_margin, full_m);
    }
    uint64_t rim_cost = snap_take_region(bounds, rim_margin, rf, 16u, max_w, max_h, out->rim_region);
    if (rim_cost == UINT64_MAX || rim_cost > UINT64_MAX - cost) {
        out->bytes = UINT64_MAX;
        return UINT64_MAX;
    }
    out->has_rim = true;
    out->bytes = cost + rim_cost;
    return out->bytes;
}

umber_lens_estimate umber_estimate_lens(const umber_lens_estimate_input *input) {
    umber_lens_estimate est = {0};
    if (input == NULL) {
        est.outcome = UMBER_LENS_UNNAMED;
        return est;
    }
    if (!isfinite(input->lens.opacity) || input->lens.opacity <= 0.0f) {
        est.outcome = UMBER_LENS_UNSEEN;
        return est;
    }
    if (input->glass == UMBER_GLASS_FALLBACK) {
        est.outcome = UMBER_LENS_DISABLED;
        return est;
    }
    if (input->unseen || !isfinite(input->x) || !isfinite(input->y) || !isfinite(input->w) || !isfinite(input->h) ||
        !(input->w > 0.0f && input->h > 0.0f)) {
        est.outcome = UMBER_LENS_UNSEEN;
        return est;
    }
    uint64_t cost = umber_lens_plan_geometry(input->x, input->y, input->w, input->h, input->radii, &input->lens,
                                             input->turn.active ? &input->turn : NULL, input->bulge,
                                             input->rim_softness, input->legacy_sizing, input->mitred, input->faults,
                                             input->glass, input->max_render_width, input->max_render_height, &est);
    est.outcome = cost > UMBER_LENS_BUDGET_BYTES ? UMBER_LENS_PAST_BUDGET : UMBER_LENS_GLASS;
    return est;
}

umber_frame_lens_summary umber_estimate_lenses(const umber_lens_estimate_input *inputs, uint32_t count,
                                               umber_lens_estimate *out_items, uint32_t out_capacity,
                                               uint32_t *out_count) {
    umber_frame_lens_summary s = {0};
    uint32_t written = 0u;
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (count > 0u && inputs == NULL) {
        return s;
    }
    for (uint32_t i = 0u; i < count; i++) {
        umber_lens_estimate item = umber_estimate_lens(&inputs[i]);
        item.command_index = i;
        if (item.outcome == UMBER_LENS_UNSEEN) {
            if (out_items != NULL && written < out_capacity) {
                out_items[written++] = item;
            }
            continue;
        }
        if (item.outcome == UMBER_LENS_DISABLED) {
            s.candidate_count++;
            if (out_items != NULL && written < out_capacity) {
                out_items[written++] = item;
            }
            continue;
        }
        s.candidate_count++;
        s.total_bytes = sat_add_u64(s.total_bytes, item.bytes);
        if (s.admitted_count == (uint32_t)UMBER_LENS_MAX_COUNT) {
            item.outcome = UMBER_LENS_TOO_MANY;
            s.dropped_count++;
        } else if (item.bytes > UMBER_LENS_BUDGET_BYTES || s.admitted_bytes > UMBER_LENS_BUDGET_BYTES - item.bytes) {
            item.outcome = UMBER_LENS_PAST_BUDGET;
            s.dropped_count++;
        } else {
            item.outcome = UMBER_LENS_GLASS;
            s.admitted_count++;
            s.admitted_bytes += item.bytes;
        }
        if (out_items != NULL && written < out_capacity) {
            out_items[written++] = item;
        }
    }
    s.over_count = s.candidate_count > (uint32_t)UMBER_LENS_MAX_COUNT;
    s.over_budget = s.total_bytes > UMBER_LENS_BUDGET_BYTES;
    if (out_count != NULL) {
        *out_count = written;
    }
    return s;
}

typedef struct frame_turn_state {
    uint32_t until;
    umber_lens_turn turn;
    uint32_t unturned;
} frame_turn_state;

static uint32_t span_end(uint32_t k, uint32_t count, uint32_t span) {
    if (k >= count) {
        return count;
    }
    uint32_t rem = count - k - 1u;
    return span >= rem ? count : k + 1u + span;
}

static bool material_transmissive(const umber_material *m) {
    return m != NULL && san_clamp(m->transmission, 0.0f, 1.0f, 0.0f) > 0.0f;
}

static const umber_lens *frame_lens_of(const umber_frame *frame, const umber_command *c) {
    return frame->lenses != NULL && c->ref < frame->lens_count ? &frame->lenses[c->ref] : NULL;
}

static const umber_material_placement *frame_placement_of(const umber_frame *frame, const umber_command *c) {
    return frame->placements != NULL && c->ref < frame->placement_count ? &frame->placements[c->ref] : NULL;
}

static const umber_material *frame_material_of(const umber_frame *frame, const umber_material_placement *p) {
    return p != NULL && frame->materials != NULL && p->material < frame->material_count ? &frame->materials[p->material]
                                                                                        : NULL;
}

static uint32_t frame_unturned_end(const umber_frame *frame, const umber_command *c, uint32_t k) {
    if (c->kind == UMBER_LENS) {
        const umber_lens *lens = frame_lens_of(frame, c);
        return span_end(k, frame->count, lens != NULL ? lens->fallbacks : 0u);
    }
    if (c->kind == UMBER_MATERIAL) {
        const umber_material_placement *p = frame_placement_of(frame, c);
        const umber_material *m = frame_material_of(frame, p);
        if (p == NULL || m == NULL) {
            return span_end(k, frame->count, 0u);
        }
        if (material_transmissive(m)) {
            return span_end(k, frame->count, p->fallbacks);
        }
    }
    return 0u;
}

static const umber_lens_turn *frame_turn_at(frame_turn_state *st, const umber_frame *frame, const umber_command *c,
                                            uint32_t k) {
    if (c->kind == UMBER_TURN) {
        st->until = span_end(k, frame->count, c->ref);
        st->turn = umber_lens_turn_from_angle(c->p[0], c->x + 0.5f * c->w, c->y + 0.5f * c->h);
    }
    bool active = k < st->until && k >= st->unturned && c->kind != UMBER_TURN && c->kind != UMBER_TEXT;
    uint32_t fb_end = frame_unturned_end(frame, c, k);
    if (fb_end > st->unturned) {
        st->unturned = fb_end;
    }
    bool identity = fb_end != 0u && st->turn.sine == 0.0f && st->turn.cosine == 1.0f;
    return active && !identity ? &st->turn : NULL;
}

static void frame_clip_of(const int32_t *clips, uint32_t count, uint16_t n, float out[4]) {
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

static bool frame_shape_visible(const umber_command *c, const float clip[4], const umber_lens_turn *turned) {
    if (!isfinite(c->x) || !isfinite(c->y) || !isfinite(c->w) || !isfinite(c->h) || !(c->w > 0.0f && c->h > 0.0f)) {
        return false;
    }
    double bounds[4] = {(double)c->x - 1.0, (double)c->y - 1.0, (double)c->x + (double)c->w + 1.0,
                        (double)c->y + (double)c->h + 1.0};
    if (turn_is_non_identity(turned)) {
        umber_lens_turned_bounds_f64(turned, bounds[0], bounds[1], bounds[2], bounds[3], bounds);
    }
    double cx0 = fmax(bounds[0], (double)clip[0]);
    double cy0 = fmax(bounds[1], (double)clip[1]);
    double cx1 = fmin(bounds[2], (double)clip[2]);
    double cy1 = fmin(bounds[3], (double)clip[3]);
    return cx1 > cx0 && cy1 > cy0;
}

static umber_lens material_lens_view(const umber_material *m, const umber_material_placement *p, float opacity) {
    bool folded = isfinite(p->fold) && isfinite(p->waist) && isfinite(p->span) && p->waist > 0.0f && p->span > 0.0f;
    return (umber_lens){
        .deviation = san_nonneg(m->frost),
        .reach = -san_finite(m->refraction, 0.0f),
        .band = san_nonneg(m->rim_band),
        .scatter = san_nonneg(m->rim_scatter),
        .vivid = san_finite(m->vivid, 0.0f),
        .opacity = opacity,
        .fold = folded ? p->fold : 0.0f,
        .waist = folded ? p->waist : 0.0f,
        .span = folded ? p->span : 1.0f,
        .backdrop = p->backdrop,
        .fallbacks = p->fallbacks,
        .rim_curve = san_clamp(m->rim_curve, 0.0f, 1.0f, 0.0f),
        .reflect_sources = p->reflect_sources,
    };
}

static bool frame_admit_one(uint32_t k, const umber_command *c, const float clip[4], const umber_lens *lens,
                            const umber_lens_turn *turned, float bulge, float rim_softness, bool legacy_sizing,
                            bool mitred, umber_glass glass, uint32_t max_w, uint32_t max_h, umber_frame_lens_summary *s,
                            umber_lens_estimate *out_items, uint32_t out_capacity, uint32_t *written) {
    umber_lens_estimate item = {.command_index = k};
    bool skip_fallbacks = false;
    if (!isfinite(lens->opacity) || lens->opacity <= 0.0f) {
        item.outcome = UMBER_LENS_UNSEEN;
    } else if (glass == UMBER_GLASS_FALLBACK) {
        item.outcome = UMBER_LENS_DISABLED;
        s->candidate_count++;
    } else if (!frame_shape_visible(c, clip, turned)) {
        item.outcome = UMBER_LENS_UNSEEN;
        skip_fallbacks = true;
    } else {
        s->candidate_count++;
        uint64_t cost = umber_lens_plan_geometry(c->x, c->y, c->w, c->h, c->radii, lens, turned, bulge, rim_softness,
                                                 legacy_sizing, mitred, 0u, glass, max_w, max_h, &item);
        item.command_index = k;
        s->total_bytes = sat_add_u64(s->total_bytes, cost);
        bool is_screen = lens->backdrop == UMBER_BACKDROP_SCREEN;
        if (s->admitted_count == (uint32_t)UMBER_LENS_MAX_COUNT) {
            item.outcome = UMBER_LENS_TOO_MANY;
            s->dropped_count++;
        } else if (cost > UMBER_LENS_BUDGET_BYTES || s->admitted_bytes > UMBER_LENS_BUDGET_BYTES - cost) {
            item.outcome = UMBER_LENS_PAST_BUDGET;
            s->dropped_count++;
        } else if (!is_screen && lens->backdrop > k) {
            item.outcome = UMBER_LENS_BACKDROP_AFTER;
            s->dropped_count++;
        } else {
            item.outcome = UMBER_LENS_GLASS;
            s->admitted_count++;
            s->admitted_bytes += cost;
            skip_fallbacks = true;
        }
    }
    if (out_items != NULL && *written < out_capacity) {
        out_items[(*written)++] = item;
    }
    return skip_fallbacks;
}

umber_frame_lens_summary umber_estimate_frame_lenses(const umber_frame *frame, umber_glass glass,
                                                     uint32_t max_render_width, uint32_t max_render_height,
                                                     umber_lens_estimate *out_items, uint32_t out_capacity,
                                                     uint32_t *out_count) {
    umber_frame_lens_summary s = {0};
    uint32_t written = 0u;
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (frame == NULL || (frame->count > 0u && frame->commands == NULL)) {
        return s;
    }
    if (glass != UMBER_GLASS_FULL && glass != UMBER_GLASS_REDUCED && glass != UMBER_GLASS_FALLBACK) {
        return s;
    }
    uint32_t skip = 0u;
    frame_turn_state turns_state = {0};
    for (uint32_t k = 0u; k < frame->count; k++) {
        if (k < skip) {
            continue;
        }
        const umber_command *c = &frame->commands[k];
        const umber_lens_turn *turned = frame_turn_at(&turns_state, frame, c, k);
        if (c->kind == UMBER_LENS) {
            const umber_lens *lens = frame_lens_of(frame, c);
            if (lens == NULL) {
                if (out_items != NULL && written < out_capacity) {
                    out_items[written++] = (umber_lens_estimate){.command_index = k, .outcome = UMBER_LENS_UNNAMED};
                }
                continue;
            }
            float clip[4];
            frame_clip_of(frame->clips, frame->clip_count, c->clip, clip);
            if (frame_admit_one(k, c, clip, lens, turned, 0.0f, 0.0f, true, false, glass, max_render_width,
                                max_render_height, &s, out_items, out_capacity, &written)) {
                uint32_t end = span_end(k, frame->count, lens->fallbacks);
                skip = end > skip ? end : skip;
            }
        } else if (c->kind == UMBER_MATERIAL) {
            const umber_material_placement *p = frame_placement_of(frame, c);
            const umber_material *m = frame_material_of(frame, p);
            if (p == NULL || m == NULL) {
                if (out_items != NULL && written < out_capacity) {
                    out_items[written++] = (umber_lens_estimate){.command_index = k, .outcome = UMBER_LENS_UNNAMED};
                }
                continue;
            }
            float opacity = san_clamp(p->opacity, 0.0f, 1.0f, 0.0f);
            if (!material_transmissive(m)) {
                if (opacity > 0.0f) {
                    uint32_t end = span_end(k, frame->count, p->fallbacks);
                    skip = end > skip ? end : skip;
                }
                continue;
            }
            float clip[4];
            frame_clip_of(frame->clips, frame->clip_count, c->clip, clip);
            umber_lens view = material_lens_view(m, p, opacity);
            bool mitred = (m->flags & UMBER_MATERIAL_FLAG_MITRED_CORNERS) != 0u;
            if (frame_admit_one(k, c, clip, &view, turned, san_finite(m->bulge, 0.0f), san_nonneg(m->rim_softness),
                                false, mitred, glass, max_render_width, max_render_height, &s, out_items, out_capacity,
                                &written)) {
                uint32_t end = span_end(k, frame->count, p->fallbacks);
                skip = end > skip ? end : skip;
            }
        }
    }
    s.over_count = s.candidate_count > (uint32_t)UMBER_LENS_MAX_COUNT;
    s.over_budget = s.total_bytes > UMBER_LENS_BUDGET_BYTES;
    if (out_count != NULL) {
        *out_count = written;
    }
    return s;
}
