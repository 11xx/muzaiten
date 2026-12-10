/* GPU-free C11 normative scalar reference for umber's principled 2D material model. */
#include "material_ref.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const float REF_PI = 3.14159265358979323846f;
static const float REF_SQRT2 = 1.41421356237309504880f;
static const float REF_DOME_SLOPE_K = 1.53960071783900203869f; /* 8 / (3 * sqrt(3)) */
enum { REF_MAX_FACTOR = 16 };

static float clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

static float lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static float smoothstep01(float x) {
    float t = clampf(x, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static float smoothstep_range(float e0, float e1, float x) {
    float denom = e1 - e0;
    if (fabsf(denom) < 1e-7f) {
        return x < e0 ? 0.0f : 1.0f;
    }
    return smoothstep01((x - e0) / denom);
}

static float srgb_to_linear(float c) {
    float x = clampf(c, 0.0f, 1.0f);
    if (x >= 1.0f) {
        return 1.0f;
    }
    return x <= 0.04045f ? x / 12.92f : powf((x + 0.055f) / 1.055f, 2.4f);
}

static float linear_to_srgb(float c) {
    float x = clampf(c, 0.0f, 1.0f);
    if (x >= 1.0f) {
        return 1.0f;
    }
    return x <= 0.0031308f ? x * 12.92f : 1.055f * powf(x, 1.0f / 2.4f) - 0.055f;
}

static uint8_t to_u8(float x) {
    float v = clampf(x, 0.0f, 1.0f) * 255.0f + 0.5f;
    return v >= 255.0f ? 255u : (uint8_t)v;
}

static float erf_approx(float x) {
    float ax = fabsf(x);
    float t = 1.0f / (1.0f + 0.3275911f * ax);
    float poly = ((((1.061405429f * t - 1.453152027f) * t + 1.421413741f) * t - 0.284496736f) * t + 0.254829592f) * t;
    float y = 1.0f - poly * expf(-ax * ax);
    return x < 0.0f ? -y : y;
}

static float span_over(float s, float lo, float hi) {
    return fmaxf(0.0f, fminf(s + 0.5f, hi) - fmaxf(s - 0.5f, lo));
}

static float band_cover(float s, float thick, float wide) {
    float sc = fminf(s, thick * 0.5f);
    float over = span_over(sc, 0.0f, thick);
    if (2.0f * wide < thick) {
        over -= span_over(sc, wide, thick - wide);
    }
    return clampf(over, 0.0f, 1.0f);
}

static float rounded_box_sdf(float lx, float ly, float hx, float hy, const float radii[4]) {
    float r = lx < 0.0f ? (ly < 0.0f ? radii[0] : radii[3]) : (ly < 0.0f ? radii[1] : radii[2]);
    r = clampf(r, 0.0f, fminf(hx, hy));
    float qx = fabsf(lx) - hx + r;
    float qy = fabsf(ly) - hy + r;
    return hypotf(fmaxf(qx, 0.0f), fmaxf(qy, 0.0f)) + fminf(fmaxf(qx, qy), 0.0f) - r;
}

static void rounded_box_grad(float lx, float ly, float hx, float hy, const float radii[4], float *out_d,
                             float out_g[2]) {
    float r = lx < 0.0f ? (ly < 0.0f ? radii[0] : radii[3]) : (ly < 0.0f ? radii[1] : radii[2]);
    r = clampf(r, 0.0f, fminf(hx, hy));
    float sx = lx < 0.0f ? -1.0f : 1.0f;
    float sy = ly < 0.0f ? -1.0f : 1.0f;
    float qx = fabsf(lx) - hx + r;
    float qy = fabsf(ly) - hy + r;
    if (qx > 0.0f && qy > 0.0f) {
        float len = hypotf(qx, qy);
        *out_d = len - r;
        if (len > 1e-7f) {
            out_g[0] = sx * (qx / len);
            out_g[1] = sy * (qy / len);
        } else {
            out_g[0] = sx * 0.70710678f;
            out_g[1] = sy * 0.70710678f;
        }
    } else if (qx > qy) {
        *out_d = qx - r;
        out_g[0] = sx;
        out_g[1] = 0.0f;
    } else if (qy > qx) {
        *out_d = qy - r;
        out_g[0] = 0.0f;
        out_g[1] = sy;
    } else {
        *out_d = qx - r;
        out_g[0] = sx * 0.70710678f;
        out_g[1] = sy * 0.70710678f;
    }
}

static float folded_outline_raw(const umber_ref_placement *place, const float radii[4], float px, float py) {
    float cx = place->box[0] + 0.5f * place->box[2];
    float cy = place->box[1] + 0.5f * place->box[3];
    float d = rounded_box_sdf(px - cx, py - cy, 0.5f * place->box[2], 0.5f * place->box[3], radii);
    if (place->waist > 0.0f && place->span > 0.0f) {
        float t = (py - place->fold) / place->span;
        if (fabsf(t) < 1.0f) {
            float b = 1.0f - t * t;
            d += place->waist * b * b;
        }
    }
    return d;
}

static double folded_row_dist(double px, double py, double y, double cx, double cy, double hx, double hy,
                              const float radii[4], double fold, double waist, double span) {
    double w = 0.0;
    double dt = (y - fold) / span;
    if (fabs(dt) < 1.0) {
        double omt2 = 1.0 - dt * dt;
        w = waist * omt2 * omt2;
    }
    double ly = y - cy;
    double ay = fabs(ly);
    if (ay > hy - w) {
        return 1e9;
    }
    double min_h = fmin(hx, hy);
    double r_l = fmin(fmax((double)(ly < 0.0 ? radii[0] : radii[3]), 0.0), min_h);
    double r_r = fmin(fmax((double)(ly < 0.0 ? radii[1] : radii[2]), 0.0), min_h);
    double ext_l = -1.0;
    if (ay <= hy - r_l) {
        if (hx >= w) {
            ext_l = hx - w;
        }
    } else {
        double qy = ay - (hy - r_l);
        double rw = r_l - w;
        if (rw >= qy) {
            double rem = rw * rw - qy * qy;
            ext_l = (hx - r_l) + sqrt(rem > 0.0 ? rem : 0.0);
        }
    }
    double ext_r = -1.0;
    if (ay <= hy - r_r) {
        if (hx >= w) {
            ext_r = hx - w;
        }
    } else {
        double qy = ay - (hy - r_r);
        double rw = r_r - w;
        if (rw >= qy) {
            double rem = rw * rw - qy * qy;
            ext_r = (hx - r_r) + sqrt(rem > 0.0 ? rem : 0.0);
        }
    }
    double lx = px - cx;
    double dx = 1e9;
    if (ext_l >= 0.0) {
        double dxl = lx < -ext_l ? -ext_l - lx : (lx > 0.0 ? lx : 0.0);
        if (dxl < dx) {
            dx = dxl;
        }
    }
    if (ext_r >= 0.0) {
        double dxr = lx < 0.0 ? -lx : (lx > ext_r ? lx - ext_r : 0.0);
        if (dxr < dx) {
            dx = dxr;
        }
    }
    if (dx >= 1e8) {
        return 1e9;
    }
    return hypot(dx, y - py);
}

static double folded_peak_t(double span, double waist) {
    double target = span / (4.0 * waist);
    const double t_mid = 0.5773502691896258;
    const double g_max = 0.3849001794597505;
    if (!(target > 0.0 && target < g_max)) {
        return 1.0;
    }
    double lo = t_mid;
    double hi = 1.0;
    for (int i = 0; i < 48; i++) {
        double mid = 0.5 * (lo + hi);
        double g = mid * (1.0 - mid * mid);
        if (g > target) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return 0.5 * (lo + hi);
}

static double folded_refine_bracket(double a, double b, double fa, double fb, double px, double py, double cx,
                                    double cy, double hx, double hy, const float radii[4], double fold, double waist,
                                    double span) {
    if (b - a <= 1e-12) {
        return fmin(fa, fb);
    }
    const double inv_phi = 0.6180339887498949;
    double c = b - inv_phi * (b - a);
    double d = a + inv_phi * (b - a);
    double fc = folded_row_dist(px, py, c, cx, cy, hx, hy, radii, fold, waist, span);
    double fd = folded_row_dist(px, py, d, cx, cy, hx, hy, radii, fold, waist, span);
    double best = fmin(fmin(fa, fb), fmin(fc, fd));
    for (int it = 0; it < 36; it++) {
        bool go_left = fc < fd || (fc >= 1e8 && fd >= 1e8 && fa < fb);
        if (go_left) {
            b = d;
            fb = fd;
            d = c;
            fd = fc;
            c = b - inv_phi * (b - a);
            fc = folded_row_dist(px, py, c, cx, cy, hx, hy, radii, fold, waist, span);
            if (fc < best) {
                best = fc;
            }
        } else {
            a = c;
            fa = fc;
            c = d;
            fc = fd;
            d = a + inv_phi * (b - a);
            fd = folded_row_dist(px, py, d, cx, cy, hx, hy, radii, fold, waist, span);
            if (fd < best) {
                best = fd;
            }
        }
    }
    return best;
}

static int folded_collect_crit(double py, double cy, double hx, double hy, const float radii[4], double fold,
                               double waist, double span, double out[19]) {
    double min_h = fmin(hx, hy);
    double t_peak = folded_peak_t(span, waist);
    double t_width = 1.0;
    if (waist > hx && hx >= 0.0) {
        double inner = 1.0 - sqrt(hx / waist);
        t_width = inner > 0.0 ? sqrt(inner) : 0.0;
    }
    double sh_y = hy > hx ? hy - hx : 0.0;
    double raw[19] = {
        py,
        cy,
        cy - hy,
        cy + hy,
        cy - sh_y,
        cy + sh_y,
        fold,
        fold - span,
        fold + span,
        fold - span * t_peak,
        fold + span * t_peak,
        fold - span * t_width,
        fold + span * t_width,
        fold - span * 0.5773502691896258,
        fold + span * 0.5773502691896258,
        cy - (hy - fmin(fmax((double)radii[0], 0.0), min_h)),
        cy - (hy - fmin(fmax((double)radii[1], 0.0), min_h)),
        cy + (hy - fmin(fmax((double)radii[2], 0.0), min_h)),
        cy + (hy - fmin(fmax((double)radii[3], 0.0), min_h)),
    };
    int n = 0;
    for (int i = 0; i < 19; i++) {
        if (isfinite(raw[i]) && raw[i] >= cy - hy && raw[i] <= cy + hy) {
            out[n++] = raw[i];
        }
    }
    return n;
}

static double folded_exterior_dist(double px, double py, double cx, double cy, double hx, double hy,
                                   const float radii[4], double fold, double waist, double span) {
    double crit[19];
    int cn = folded_collect_crit(py, cy, hx, hy, radii, fold, waist, span, crit);
    double best = 1e9;
    for (int i = 0; i < cn; i++) {
        double d = folded_row_dist(px, py, crit[i], cx, cy, hx, hy, radii, fold, waist, span);
        if (d < best) {
            best = d;
        }
    }
    double lo = best < 1e8 ? fmax(cy - hy, py - best) : cy - hy;
    double hi = best < 1e8 ? fmin(cy + hy, py + best) : cy + hy;
    double ys[64];
    int n = 0;
    for (int i = 0; i <= 24; i++) {
        ys[n++] = lo + (hi - lo) * ((double)i / 24.0);
    }
    double dlo = fmax(lo, py - 0.5);
    double dhi = fmin(hi, py + 0.5);
    if (dhi > dlo) {
        for (int i = 0; i <= 8; i++) {
            ys[n++] = dlo + (dhi - dlo) * ((double)i / 8.0);
        }
    }
    for (int i = 0; i < cn; i++) {
        if (crit[i] >= lo && crit[i] <= hi && n < 64) {
            ys[n++] = crit[i];
        }
    }
    for (int i = 1; i < n; i++) {
        double key = ys[i];
        int j = i - 1;
        while (j >= 0 && ys[j] > key) {
            ys[j + 1] = ys[j];
            j--;
        }
        ys[j + 1] = key;
    }
    int uniq = 0;
    for (int i = 0; i < n; i++) {
        if (uniq == 0 || ys[i] > ys[uniq - 1]) {
            ys[uniq++] = ys[i];
        }
    }
    double ds[64];
    best = 1e9;
    for (int i = 0; i < uniq; i++) {
        ds[i] = folded_row_dist(px, py, ys[i], cx, cy, hx, hy, radii, fold, waist, span);
        if (ds[i] < best) {
            best = ds[i];
        }
    }
    for (int i = 0; i < uniq - 1; i++) {
        if (ds[i] >= 1e8 && ds[i + 1] >= 1e8) {
            continue;
        }
        bool near_min = ds[i] <= best + 1.0 || ds[i + 1] <= best + 1.0;
        if (!near_min) {
            continue;
        }
        double fm =
            folded_refine_bracket(ys[i], ys[i + 1], ds[i], ds[i + 1], px, py, cx, cy, hx, hy, radii, fold, waist, span);
        if (fm < best) {
            best = fm;
        }
    }
    return best;
}

static void folded_outline_eval(const umber_ref_placement *place, const float radii[4], float px, float py,
                                bool legacy_fd, bool exact_exterior, float *out_d, float out_g[2], float *out_n) {
    if (legacy_fd) {
        float d = folded_outline_raw(place, radii, px, py);
        float gx = folded_outline_raw(place, radii, px + 0.5f, py) - folded_outline_raw(place, radii, px - 0.5f, py);
        float gy = folded_outline_raw(place, radii, px, py + 0.5f) - folded_outline_raw(place, radii, px, py - 0.5f);
        float n = hypotf(gx, gy);
        *out_d = n > 0.0f ? d / n : d;
        out_g[0] = gx;
        out_g[1] = gy;
        *out_n = n;
        return;
    }
    float cx = place->box[0] + 0.5f * place->box[2];
    float cy = place->box[1] + 0.5f * place->box[3];
    float hx = 0.5f * place->box[2];
    float hy = 0.5f * place->box[3];
    float d_box = 0.0f;
    float g[2] = {0.0f, 0.0f};
    rounded_box_grad(px - cx, py - cy, hx, hy, radii, &d_box, g);
    double gx = (double)g[0];
    double gy = (double)g[1];
    double d_fold = (double)d_box;
    bool has_fold = place->waist > 0.0f && place->span > 0.0f;
    if (has_fold) {
        double dt = ((double)py - (double)place->fold) / (double)place->span;
        if (fabs(dt) < 1.0) {
            double omt2 = 1.0 - dt * dt;
            d_fold += (double)place->waist * omt2 * omt2;
            gy += -4.0 * (double)place->waist * dt * omt2 / (double)place->span;
        }
    }
    double ugx = 0.0;
    double ugy = 0.0;
    float out_norm = 0.0f;
    double d_norm = 0.0;
    if (!isfinite(gy) || fabs(gy) > 1e100) {
        ugy = copysign(1.0, gy);
        out_norm = 1.0f;
    } else {
        double n = hypot(gx, gy);
        d_norm = isfinite(n) ? d_fold / fmax(n, 1.0) : 0.0;
        if (isfinite(n) && n > 1e-7) {
            ugx = gx / n;
            ugy = gy / n;
            out_norm = 1.0f;
        }
    }
    double d_out = d_norm;
    if (has_fold && d_fold > 0.0) {
        if (!exact_exterior) {
            d_out = fmax(d_norm, (double)d_box);
        } else {
            double d_ext = folded_exterior_dist((double)px, (double)py, (double)cx, (double)cy, (double)hx, (double)hy,
                                                radii, (double)place->fold, (double)place->waist, (double)place->span);
            d_out = d_ext < 1e8 ? d_ext : fmax(d_norm, (double)d_box);
        }
    }
    *out_d = isfinite(d_out) ? (float)d_out : d_box;
    out_g[0] = (float)ugx;
    out_g[1] = (float)ugy;
    *out_n = out_norm;
}

static bool placement_is_turned(const umber_ref_placement *place) {
    if (place == NULL || !place->turned || !isfinite(place->turn_angle)) {
        return false;
    }
    return fmodf(place->turn_angle, 360.0f) != 0.0f;
}

static void to_local(const umber_ref_placement *place, float px, float py, float *lx, float *ly) {
    if (!placement_is_turned(place)) {
        *lx = px;
        *ly = py;
        return;
    }
    float a = place->turn_angle * REF_PI / 180.0f;
    float c = cosf(a);
    float s = sinf(a);
    float dx = px - place->turn_pivot[0];
    float dy = py - place->turn_pivot[1];
    *lx = place->turn_pivot[0] + c * dx + s * dy;
    *ly = place->turn_pivot[1] + c * dy - s * dx;
}

static void local_vec_to_screen(const umber_ref_placement *place, float vx, float vy, float out[2]) {
    if (!placement_is_turned(place)) {
        out[0] = vx;
        out[1] = vy;
        return;
    }
    float a = place->turn_angle * REF_PI / 180.0f;
    float c = cosf(a);
    float s = sinf(a);
    out[0] = c * vx - s * vy;
    out[1] = s * vx + c * vy;
}

static float legacy_edge_taper(float lx, float ly, float hx, float hy, const float radii[4], float gain) {
    float r = lx < 0.0f ? (ly < 0.0f ? radii[0] : radii[3]) : (ly < 0.0f ? radii[1] : radii[2]);
    r = clampf(r, 0.0f, fminf(hx, hy));
    float ix = fmaxf(hx - r, 0.0f);
    float iy = fmaxf(hy - r, 0.0f);
    float edge_pos = 0.0f;
    if (ix >= iy) {
        if (ix > 0.0f && fabsf(lx) < ix) {
            edge_pos = clampf(1.0f - fabsf(lx) / fmaxf(ix, 1.0f), 0.0f, 1.0f);
        }
    } else if (iy > 0.0f && fabsf(ly) < iy) {
        edge_pos = clampf(1.0f - fabsf(ly) / fmaxf(iy, 1.0f), 0.0f, 1.0f);
    }
    return 1.0f - 0.45f * gain * smoothstep01(edge_pos);
}

static float side_edge_pos(double coord, double lo, double hi) {
    double half_span = 0.5 * (hi - lo);
    if (!(half_span > 0.0) || coord <= lo || coord >= hi) {
        return 0.0f;
    }
    double mid = 0.5 * (lo + hi);
    double u = 1.0 - fabs(coord - mid) / half_span;
    return clampf((float)u, 0.0f, 1.0f);
}

static float continuous_edge_taper(float lx, float ly, float hx, float hy, const float r[4], float nx, float ny,
                                   float gain) {
    float u_top = side_edge_pos((double)lx, -(double)hx + (double)r[0], (double)hx - (double)r[1]);
    float u_bot = side_edge_pos((double)lx, -(double)hx + (double)r[3], (double)hx - (double)r[2]);
    float u_left = side_edge_pos((double)ly, -(double)hy + (double)r[0], (double)hy - (double)r[3]);
    float u_right = side_edge_pos((double)ly, -(double)hy + (double)r[1], (double)hy - (double)r[2]);
    float w_top = fmaxf(-ny, 0.0f);
    float w_bot = fmaxf(ny, 0.0f);
    float w_left = fmaxf(-nx, 0.0f);
    float w_right = fmaxf(nx, 0.0f);
    float weight_pos = (w_top * w_top) * smoothstep01(u_top) + (w_bot * w_bot) * smoothstep01(u_bot) +
                       (w_left * w_left) * smoothstep01(u_left) + (w_right * w_right) * smoothstep01(u_right);
    return 1.0f - 0.45f * gain * clampf(weight_pos, 0.0f, 1.0f);
}

static void eval_dome(const umber_ref_material *mat, const umber_ref_placement *place, float lx, float ly, float py,
                      float hx, float hy, float rho0, umber_ref_height_sample *out) {
    if (mat->bulge == 0.0f || !(rho0 > 0.0f)) {
        return;
    }
    double dx = (double)lx;
    double dy = (double)ly;
    if (hx >= hy) {
        double half_spine = (double)hx - (double)hy;
        double c = dx < -half_spine ? -half_spine : (dx > half_spine ? half_spine : dx);
        dx -= c;
    } else {
        double half_spine = (double)hy - (double)hx;
        double c = dy < -half_spine ? -half_spine : (dy > half_spine ? half_spine : dy);
        dy -= c;
    }
    double r0 = (double)rho0;
    double nx = dx / r0;
    double ny = dy / r0;
    double u = nx * nx + ny * ny;
    double dux_r0 = 2.0 * nx;
    double duy_r0 = 2.0 * ny;
    if (place->waist > 0.0f && place->span > 0.0f) {
        double wr = (double)place->waist / r0;
        wr = wr < 0.0 ? 0.0 : (wr > 1.0 ? 1.0 : wr);
        double alpha = wr * (2.0 - wr);
        double t = ((double)py - (double)place->fold) / (double)place->span;
        if (fabs(t) < 1.0) {
            double omt2 = 1.0 - t * t;
            u += alpha * omt2 * omt2;
            duy_r0 += alpha * (-4.0 * t * omt2) * (r0 / (double)place->span);
        }
    }
    double m = u < 1.0 ? 1.0 - u : 0.0;
    if (m <= 0.0) {
        return;
    }
    double bulge = (double)mat->bulge;
    float hf = (float)(bulge * r0 * m * m);
    double scale = -2.0 * bulge * m;
    float gxf = (float)(scale * dux_r0);
    float gyf = (float)(scale * duy_r0);
    out->h_dome = isfinite(hf) ? hf : 0.0f;
    out->grad_dome[0] = isfinite(gxf) ? gxf : 0.0f;
    out->grad_dome[1] = isfinite(gyf) ? gyf : 0.0f;
}

static float rim_h_prof(float k, float c, float b) {
    float k3 = k * k * k;
    return b * ((1.0f - c) * (1.0f - k3) / 3.0f + c * (1.0f - k3 * k) / 4.0f);
}

static void smooth_box_grad(float lx, float ly, float hx, float hy, const float r_true[4], const float r_opt[4],
                            float band_eff, bool mitred, float *out_d, float out_g[2], bool *out_smooth, float out_q[2],
                            float *out_u, float *out_p) {
    float r_q_true = lx < 0.0f ? (ly < 0.0f ? r_true[0] : r_true[3]) : (ly < 0.0f ? r_true[1] : r_true[2]);
    float r_q_opt = lx < 0.0f ? (ly < 0.0f ? r_opt[0] : r_opt[3]) : (ly < 0.0f ? r_opt[1] : r_opt[2]);
    float r_use = mitred ? r_q_true : r_q_opt;
    float sx = lx < 0.0f ? -1.0f : 1.0f;
    float sy = ly < 0.0f ? -1.0f : 1.0f;
    float qx = fabsf(lx) - hx + r_use;
    float qy = fabsf(ly) - hy + r_use;
    *out_smooth = false;
    out_q[0] = qx;
    out_q[1] = qy;
    *out_u = 1.0f;
    *out_p = 2.0f;
    if (qx > 0.0f && qy > 0.0f) {
        if (!mitred && r_q_true < band_eff) {
            float u = clampf(r_q_true / band_eff, 0.0f, 1.0f);
            float p = 4.0f - 2.0f * u;
            float m = fmaxf(qx, qy);
            float rx = qx / m;
            float ry = qy / m;
            float rxp = rx > 0.0f ? powf(rx, p) : 0.0f;
            float ryp = ry > 0.0f ? powf(ry, p) : 0.0f;
            float norm_s = powf(rxp + ryp, 1.0f / p);
            float rp = m * norm_s;
            *out_d = rp - r_use;
            float ux = rx / norm_s;
            float uy = ry / norm_s;
            out_g[0] = sx * (ux > 0.0f ? powf(ux, p - 1.0f) : 0.0f);
            out_g[1] = sy * (uy > 0.0f ? powf(uy, p - 1.0f) : 0.0f);
            *out_smooth = true;
            *out_u = u;
            *out_p = p;
        } else {
            float len = hypotf(qx, qy);
            *out_d = len - r_use;
            out_g[0] = len > 1e-7f ? sx * (qx / len) : sx * 0.70710678f;
            out_g[1] = len > 1e-7f ? sy * (qy / len) : sy * 0.70710678f;
        }
    } else if (qx > qy) {
        *out_d = qx - r_use;
        out_g[0] = sx;
        out_g[1] = 0.0f;
    } else if (qy > qx) {
        *out_d = qy - r_use;
        out_g[0] = 0.0f;
        out_g[1] = sy;
    } else {
        *out_d = qx - r_use;
        out_g[0] = sx * 0.70710678f;
        out_g[1] = sy * 0.70710678f;
    }
}

static void apply_fold_rim(const umber_ref_placement *place, float py, float d_box, const float g_box[2], float *out_d,
                           float out_unit[2], float *out_has_grad) {
    double gx = (double)g_box[0];
    double gy = (double)g_box[1];
    double d_fold = (double)d_box;
    bool huge_gy = false;
    double huge_sign = 0.0;
    double dt = ((double)py - (double)place->fold) / (double)place->span;
    if (fabs(dt) < 1.0) {
        double omt2 = 1.0 - dt * dt;
        d_fold += (double)place->waist * omt2 * omt2;
        double dw_dy = -4.0 * (double)place->waist * dt * omt2 / (double)place->span;
        if (!isfinite(dw_dy) || fabs(dw_dy) >= 1e18) {
            huge_gy = true;
            huge_sign = dt > 0.0 ? -1.0 : 1.0;
        } else {
            gy += dw_dy;
        }
    }
    double d_norm = 0.0;
    out_unit[0] = 0.0f;
    out_unit[1] = 0.0f;
    *out_has_grad = 0.0f;
    if (huge_gy) {
        out_unit[1] = (float)huge_sign;
        *out_has_grad = 1.0f;
    } else {
        double n = hypot(gx, gy);
        d_norm = isfinite(n) ? d_fold / fmax(n, 1.0) : 0.0;
        if (isfinite(n) && n > 1e-7) {
            out_unit[0] = (float)(gx / n);
            out_unit[1] = (float)(gy / n);
            *out_has_grad = 1.0f;
        }
    }
    double d_out = d_fold > 0.0 ? fmax(d_norm, (double)d_box) : d_norm;
    *out_d = isfinite(d_out) ? (float)d_out : d_box;
}

static void eval_rim(const umber_ref_material *mat, const umber_ref_placement *place, float px, float py, float lx,
                     float ly, float hx, float hy, float rho0, float d_true, const float g_true[2], float n_true,
                     umber_ref_height_sample *out) {
    (void)px;
    float band_eff = (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_BAND) ? fmaxf(mat->rim_band, 0.0f)
                                                                        : fminf(fmaxf(mat->rim_band, 0.0f), rho0);
    if (band_eff <= 1e-18f) {
        return;
    }
    bool legacy_corners = (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_CORNERS) != 0;
    bool mitred = mat->mitred_corners || legacy_corners;
    bool folded = place->waist > 0.0f && place->span > 0.0f;
    bool legacy_fd = (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_FD_GRAD) != 0;
    float r_true[4], r_opt[4];
    for (int k = 0; k < 4; k++) {
        float rk = clampf(place->radii[k], 0.0f, rho0);
        r_true[k] = rk;
        r_opt[k] = fminf(fmaxf(rk, band_eff), rho0);
    }
    float d_rim = d_true;
    float n_unit[2] = {0.0f, 0.0f};
    float has_grad = 0.0f;
    bool in_smooth_corner = false;
    float q_corner[2] = {0.0f, 0.0f};
    float u_corner = 1.0f;
    float p_corner = 2.0f;
    if (legacy_fd) {
        float g_rim[2] = {g_true[0], g_true[1]};
        float n_rim = n_true;
        if (!folded) {
            d_rim = rounded_box_sdf(lx, ly, hx, hy, r_true);
            if (-d_rim < band_eff) {
                g_rim[0] =
                    rounded_box_sdf(lx + 0.5f, ly, hx, hy, r_true) - rounded_box_sdf(lx - 0.5f, ly, hx, hy, r_true);
                g_rim[1] =
                    rounded_box_sdf(lx, ly + 0.5f, hx, hy, r_true) - rounded_box_sdf(lx, ly - 0.5f, hx, hy, r_true);
                n_rim = hypotf(g_rim[0], g_rim[1]);
            }
        }
        if (n_rim > 1e-7f) {
            n_unit[0] = g_rim[0] / n_rim;
            n_unit[1] = g_rim[1] / n_rim;
            has_grad = 1.0f;
        }
    } else {
        float d_box = 0.0f;
        float g_box[2] = {0.0f, 0.0f};
        smooth_box_grad(lx, ly, hx, hy, r_true, r_opt, band_eff, mitred, &d_box, g_box, &in_smooth_corner, q_corner,
                        &u_corner, &p_corner);
        if (folded) {
            apply_fold_rim(place, py, d_box, g_box, &d_rim, n_unit, &has_grad);
        } else {
            d_rim = d_box;
            float n_rim = hypotf(g_box[0], g_box[1]);
            if (n_rim > 1e-7f) {
                n_unit[0] = g_box[0] / n_rim;
                n_unit[1] = g_box[1] / n_rim;
                has_grad = 1.0f;
            }
        }
    }
    float s_rim = -d_rim;
    out->s_rim = s_rim;
    float c = clampf(mat->rim_curve, 0.0f, 1.0f);
    if (s_rim >= band_eff) {
        out->h_rim = band_eff * ((1.0f - c) / 3.0f + c / 4.0f);
        return;
    }
    float k_cap = 1.0f;
    if (in_smooth_corner) {
        float k_corner = powf(2.0f, 1.0f / p_corner) * (1.0f - u_corner + u_corner * 0.7071067811865476f);
        float cwx = q_corner[0] >= 0.125f * band_eff ? 1.0f : smoothstep01((8.0f * q_corner[0]) / band_eff);
        float cwy = q_corner[1] >= 0.125f * band_eff ? 1.0f : smoothstep01((8.0f * q_corner[1]) / band_eff);
        k_cap = 1.0f + (cwx * cwy) * (k_corner - 1.0f);
    }
    float k = clampf(1.0f - s_rim / band_eff, 0.0f, k_cap);
    out->rim_k = k;
    float w = lerpf(k * k, k * k * k, c);
    out->h_rim = in_smooth_corner ? rim_h_prof(k, c, band_eff) : (s_rim >= 0.0f ? rim_h_prof(k, c, band_eff) : s_rim);
    if (has_grad <= 0.0f || k <= 0.0f) {
        return;
    }
    out->grad_rim[0] = -w * n_unit[0];
    out->grad_rim[1] = -w * n_unit[1];
    float gain = clampf(mat->edge_gain, 0.0f, 1.0f);
    float taper = 1.0f;
    if (gain > 0.0f) {
        const float *r_taper = legacy_corners ? r_true : r_opt;
        taper = (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_TAPER)
                    ? legacy_edge_taper(lx, ly, hx, hy, r_taper, gain)
                    : continuous_edge_taper(lx, ly, hx, hy, r_taper, n_unit[0], n_unit[1], gain);
    }
    out->edge_taper = taper;
    out->disp_rim[0] = out->grad_rim[0] * taper;
    out->disp_rim[1] = out->grad_rim[1] * taper;
    float scatter_k = lerpf(k, k * k, 0.5f * c) * taper;
    out->smear_dir[0] = -n_unit[0] * mat->rim_scatter * scatter_k;
    out->smear_dir[1] = -n_unit[1] * mat->rim_scatter * scatter_k;
}

umber_ref_material umber_ref_default_material(void) {
    return (umber_ref_material){
        .base_colour = {1.0f, 1.0f, 1.0f, 1.0f},
        .metallic = 0.0f,
        .roughness = 0.15f,
        .emission = {0.0f, 0.0f, 0.0f, 0.0f},
        .emission_glow = 0.0f,
        .transmission = 0.0f,
        .frost = 0.0f,
        .frost_space = UMBER_REF_FROST_LINEAR,
        .refraction = 0.0f,
        .ior = 1.5f,
        .absorption = {0.0f, 0.0f, 0.0f, 0.0f},
        .rim_band = 0.0f,
        .rim_curve = 0.0f,
        .edge_gain = 0.0f,
        .rim_scatter = 0.0f,
        .rim_softness = 0.0f,
        .vivid = 0.0f,
        .tint = {0.0f, 0.0f, 0.0f, 0.0f},
        .light_anchor = UMBER_REF_ANCHOR_SCREEN,
        .rim_light_colour = {0.0f, 0.0f, 0.0f, 0.0f},
        .rim_light_colour2 = {0.0f, 0.0f, 0.0f, 0.0f},
        .rim_light_width = 0.0f,
        .rim_light_angle = 60.0f,
        .rim_light_tail = 0.0f,
        .studio_gain = 1.0f,
        .elevation = 0.0f,
        .bulge = 0.0f,
        .fallback_colour = {0.9f, 0.9f, 0.92f, 1.0f},
        .mitred_corners = false,
        .compat_flags = UMBER_REF_COMPAT_NONE,
        .dither = 1.0f,
    };
}

umber_ref_studio umber_ref_default_studio(void) {
    return (umber_ref_studio){
        .count = 2,
        .boxes =
            {
                {
                    .dir = {-0.35f, -0.45f, 0.82f},
                    .right = {0.0f, 0.0f, 0.0f},
                    .half_angle_x = 0.42f,
                    .half_angle_y = 0.28f,
                    .radiance = {1.35f, 1.35f, 1.40f},
                },
                {
                    .dir = {0.48f, 0.32f, 0.82f},
                    .right = {0.0f, 0.0f, 0.0f},
                    .half_angle_x = 0.36f,
                    .half_angle_y = 0.24f,
                    .radiance = {0.55f, 0.58f, 0.65f},
                },
            },
        .ambient_zenith = {0.22f, 0.24f, 0.28f},
        .ambient_horizon = {0.14f, 0.15f, 0.17f},
        .ambient_nadir = {0.06f, 0.06f, 0.07f},
        .shadow_dir = {0.0f, 0.5f},
        .shadow_blur_scale = 2.0f,
        .shadow_alpha = 0.25f,
    };
}

void umber_ref_liquid_glass_preset(const umber_lens *lens, const float box[4], const float radii[4], float viewport_w,
                                   float viewport_h, bool exact_940f6864, umber_ref_material *out_mat,
                                   umber_ref_placement *out_place) {
    umber_ref_material m = umber_ref_default_material();
    umber_ref_placement p = {0};
    p.opacity = 1.0f;
    p.viewport[0] = viewport_w;
    p.viewport[1] = viewport_h;
    if (box != NULL) {
        memcpy(p.box, box, sizeof p.box);
    }
    if (radii != NULL) {
        memcpy(p.radii, radii, sizeof p.radii);
    }
    if (lens != NULL) {
        bool rim = lens->band > 0.0f;
        m.transmission = 1.0f;
        m.frost = lens->deviation;
        m.frost_space = exact_940f6864 ? UMBER_REF_FROST_EXACT : UMBER_REF_FROST_LINEAR;
        m.refraction = rim ? -lens->reach : 0.0f;
        m.ior = 1.0f;
        m.rim_band = rim ? lens->band : 0.0f;
        m.rim_curve = rim ? clampf(lens->rim_curve, 0.0f, 1.0f) : 0.0f;
        m.edge_gain = m.rim_curve;
        m.rim_scatter = rim ? lens->scatter : 0.0f;
        m.vivid = lens->vivid;
        memcpy(m.tint, lens->tint, sizeof m.tint);
        m.light_anchor = exact_940f6864 ? UMBER_REF_ANCHOR_ELEMENT : UMBER_REF_ANCHOR_SCREEN;
        m.studio_gain = 0.0f;
        m.compat_flags = exact_940f6864 ? UMBER_REF_COMPAT_LEGACY_940F6864 : UMBER_REF_COMPAT_NONE;
        p.opacity = lens->opacity;
        if (lens->waist > 0.0f && lens->span > 0.0f) {
            p.fold = lens->fold;
            p.waist = lens->waist;
            p.span = lens->span;
        }
    }
    if (out_mat != NULL) {
        *out_mat = m;
    }
    if (out_place != NULL) {
        *out_place = p;
    }
}

static float legacy_rim_reads(const umber_ref_material *mat, const umber_ref_placement *place) {
    if (mat->rim_band <= 0.0f) {
        return 0.0f;
    }
    float reach = -mat->refraction;
    if (place->waist > 0.0f && place->span > 0.0f) {
        return fabsf(reach) + mat->rim_scatter;
    }
    float thick = fminf(place->box[2], place->box[3]);
    float most = fmaxf(reach, 0.0f);
    float deepest = fminf(mat->rim_band, thick * 0.5f);
    for (int i = 0; i <= 64; i++) {
        float d = deepest * (float)i / 64.0f;
        float k = 1.0f - d / mat->rim_band;
        most = fmaxf(most, -reach * k * k + mat->rim_scatter * k + d - thick);
    }
    return ceilf(most);
}

static float take_margin_with_softness(const umber_ref_material *mat, const umber_ref_placement *place,
                                       float rim_softness) {
    if (mat == NULL || place == NULL || place->box[2] <= 0.0f || place->box[3] <= 0.0f) {
        return 0.0f;
    }
    double rho0 = 0.5 * fmin((double)place->box[2], (double)place->box[3]);
    double band_eff = fmin(fmax((double)mat->rim_band, 0.0), rho0);
    bool mitred = mat->mitred_corners || (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_CORNERS) != 0;
    bool has_tight_corner = false;
    if (band_eff > 0.0 && !mitred) {
        for (int k = 0; k < 4; k++) {
            double rk = isfinite(place->radii[k]) ? fmin(fmax((double)place->radii[k], 0.0), rho0) : 0.0;
            if (rk < band_eff) {
                has_tight_corner = true;
                break;
            }
        }
    }
    double abs_ref = fabs((double)mat->refraction);
    double pos_scat = fmax((double)mat->rim_scatter, 0.0);
    double pos_soft = isfinite(rim_softness) && rim_softness > 0.0f ? (double)rim_softness : 0.0;
    double rim_disp =
        mat->rim_band > 0.0f
            ? ((has_tight_corner ? (1.70 * abs_ref + 1.35 * pos_scat) : (abs_ref + pos_scat)) + 3.5 * pos_soft)
            : 0.0;
    double dome_slope = 0.0;
    if (mat->bulge != 0.0f && rho0 > 0.0) {
        double ab = fabs((double)mat->bulge);
        dome_slope = (double)REF_DOME_SLOPE_K * ab;
        if (place->waist > 0.0f && place->span > 0.0f) {
            double wr = fmin(fmax((double)place->waist / rho0, 0.0), 1.0);
            double alpha = wr * (2.0 - wr);
            dome_slope += 2.0 * rho0 * alpha * (2.0 * (double)REF_DOME_SLOPE_K) * ab / (double)place->span;
        }
    }
    return (float)ceil(rim_disp + abs_ref * dome_slope);
}

float umber_ref_take_margin(const umber_ref_material *mat, const umber_ref_placement *place) {
    return take_margin_with_softness(mat, place, mat != NULL ? mat->rim_softness : 0.0f);
}

static void sample_f4(const float *buf, int w, int h, float u, float v, float out[4]) {
    float fx = clampf(u * (float)w - 0.5f, 0.0f, (float)(w - 1));
    float fy = clampf(v * (float)h - 0.5f, 0.0f, (float)(h - 1));
    int x0 = (int)floorf(fx);
    int y0 = (int)floorf(fy);
    int x1 = x0 + 1 < w ? x0 + 1 : w - 1;
    int y1 = y0 + 1 < h ? y0 + 1 : h - 1;
    float ax = fx - (float)x0;
    float ay = fy - (float)y0;
    const float *p00 = &buf[(size_t)(y0 * w + x0) * 4];
    const float *p10 = &buf[(size_t)(y0 * w + x1) * 4];
    const float *p01 = &buf[(size_t)(y1 * w + x0) * 4];
    const float *p11 = &buf[(size_t)(y1 * w + x1) * 4];
    for (int c = 0; c < 4; c++) {
        float top = lerpf(p00[c], p10[c], ax);
        float bot = lerpf(p01[c], p11[c], ax);
        out[c] = lerpf(top, bot, ay);
    }
}

static void tent_tap(int k, float f, float *out_off, float *out_w) {
    float a = 2.0f * (float)(k >> 1) + 0.5f;
    float wa = 1.0f - a / f;
    float wb = 1.0f - (a + 1.0f) / f;
    float side = (k & 1) == 0 ? 1.0f : -1.0f;
    *out_off = side * (a + wb / (wa + wb));
    *out_w = wa + wb;
}

static void downsample_pass(const float *src, int sw, int sh, const int32_t region[4], int factor, float *dst, int lw,
                            int lh) {
    float tx = 1.0f / (float)sw;
    float ty = 1.0f / (float)sh;
    float f = (float)factor;
    for (int y = 0; y < lh; y++) {
        float v = ((float)region[1] + ((float)y + 0.5f) * f) * ty;
        for (int x = 0; x < lw; x++) {
            float u = ((float)region[0] + ((float)x + 0.5f) * f) * tx;
            float *out = &dst[(size_t)(y * lw + x) * 4];
            if (factor <= 1) {
                sample_f4(src, sw, sh, u, v, out);
                continue;
            }
            float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float total = 0.0f;
            for (int j = 0; j < factor; j++) {
                float oj = 0.0f, wj = 0.0f;
                tent_tap(j, f, &oj, &wj);
                for (int i = 0; i < factor; i++) {
                    float oi = 0.0f, wi = 0.0f;
                    tent_tap(i, f, &oi, &wi);
                    float s[4];
                    sample_f4(src, sw, sh, u + oi * tx, v + oj * ty, s);
                    float w = wi * wj;
                    for (int c = 0; c < 4; c++) {
                        sum[c] += s[c] * w;
                    }
                    total += w;
                }
            }
            for (int c = 0; c < 4; c++) {
                out[c] = sum[c] / total;
            }
        }
    }
}

static void blur_pass(const float *src, float *dst, int w, int h, float dx, float dy, float sigma, float radius) {
    int r = (int)(radius + 0.5f);
    float k = -0.5f / (sigma * sigma);
    float step = expf(k);
    float step2 = step * step;
    for (int y = 0; y < h; y++) {
        float v = ((float)y + 0.5f) / (float)h;
        for (int x = 0; x < w; x++) {
            float u = ((float)x + 0.5f) / (float)w;
            float sum[4];
            sample_f4(src, w, h, u, v, sum);
            float total = 1.0f;
            float wt = step;
            float d = step * step2;
            for (int i = 1; i <= r; i += 2) {
                float a = wt;
                wt *= d;
                d *= step2;
                float b = i + 1 <= r ? wt : 0.0f;
                wt *= d;
                d *= step2;
                float ab = a + b;
                float at = (float)i + b / ab;
                float sp[4], sm[4];
                sample_f4(src, w, h, u + dx * at, v + dy * at, sp);
                sample_f4(src, w, h, u - dx * at, v - dy * at, sm);
                for (int c = 0; c < 4; c++) {
                    sum[c] += (sp[c] + sm[c]) * ab;
                }
                total += 2.0f * ab;
            }
            float *out = &dst[(size_t)(y * w + x) * 4];
            for (int c = 0; c < 4; c++) {
                out[c] = sum[c] / total;
            }
        }
    }
}

static void placement_screen_bounds(const umber_ref_placement *place, float out[4]) {
    float x0 = place->box[0];
    float y0 = place->box[1];
    float x1 = x0 + place->box[2];
    float y1 = y0 + place->box[3];
    if (!placement_is_turned(place)) {
        out[0] = x0;
        out[1] = y0;
        out[2] = x1;
        out[3] = y1;
        return;
    }
    float a = place->turn_angle * REF_PI / 180.0f;
    float c = cosf(a);
    float s = sinf(a);
    out[0] = 1e30f;
    out[1] = 1e30f;
    out[2] = -1e30f;
    out[3] = -1e30f;
    for (int corner = 0; corner < 4; corner++) {
        float dx = ((corner & 1) ? x1 : x0) - place->turn_pivot[0];
        float dy = ((corner & 2) ? y1 : y0) - place->turn_pivot[1];
        float x = place->turn_pivot[0] + c * dx - s * dy;
        float y = place->turn_pivot[1] + s * dx + c * dy;
        out[0] = fminf(out[0], x);
        out[1] = fminf(out[1], y);
        out[2] = fmaxf(out[2], x);
        out[3] = fmaxf(out[3], y);
    }
}

static void decode_target_rgba(const uint8_t *src, int w, int h, bool linear, float *dst) {
    size_t count = (size_t)w * (size_t)h;
    for (size_t i = 0; i < count; i++) {
        float r = (float)src[4 * i + 0] / 255.0f;
        float g = (float)src[4 * i + 1] / 255.0f;
        float b = (float)src[4 * i + 2] / 255.0f;
        float a = (float)src[4 * i + 3] / 255.0f;
        if (linear) {
            if (a > 1e-6f) {
                r = srgb_to_linear(r / a) * a;
                g = srgb_to_linear(g / a) * a;
                b = srgb_to_linear(b / a) * a;
            } else {
                r = 0.0f;
                g = 0.0f;
                b = 0.0f;
            }
        }
        dst[4 * i + 0] = r;
        dst[4 * i + 1] = g;
        dst[4 * i + 2] = b;
        dst[4 * i + 3] = a;
    }
}

static void blur_kernel_params_ref(double dev, bool reduced_blur, int *out_f, float *out_sigma, float *out_radius) {
    int f = 1;
    while (f * 2 <= REF_MAX_FACTOR && f * 2 <= dev / 2.5) {
        f *= 2;
    }
    double left = dev * dev / ((double)f * f) - (f > 1 ? 1.0 / 3.0 : 0.0);
    *out_f = f;
    *out_sigma = (float)sqrt(fmax(left, 0.25));
    *out_radius = ceilf((reduced_blur ? 2.0f : 3.5f) * (*out_sigma));
}

static float *filter_region_take(const float *src, int target_w, int target_h, const float bounds[4], float margin,
                                 int f, float sigma, float radius, bool copy_only, int32_t out_region[4], int *out_w,
                                 int *out_h) {
    if (!isfinite(margin)) {
        return NULL;
    }
    int32_t x0 = (int32_t)floor(((double)bounds[0] - (double)margin) / (double)f) * f;
    int32_t y0 = (int32_t)floor(((double)bounds[1] - (double)margin) / (double)f) * f;
    int32_t x1 = (int32_t)ceil(((double)bounds[2] + (double)margin) / (double)f) * f;
    int32_t y1 = (int32_t)ceil(((double)bounds[3] + (double)margin) / (double)f) * f;
    int lw = (x1 - x0) / f;
    int lh = (y1 - y0) / f;
    if (lw <= 0 || lh <= 0) {
        return NULL;
    }
    float *low = calloc((size_t)lw * (size_t)lh * 4, sizeof *low);
    float *other = copy_only ? NULL : calloc((size_t)lw * (size_t)lh * 4, sizeof *other);
    if (low == NULL || (!copy_only && other == NULL)) {
        free(low);
        free(other);
        return NULL;
    }
    int32_t region[4] = {x0, y0, x1 - x0, y1 - y0};
    downsample_pass(src, target_w, target_h, region, f, low, lw, lh);
    if (!copy_only) {
        blur_pass(low, other, lw, lh, 1.0f / (float)lw, 0.0f, sigma, radius);
        blur_pass(other, low, lw, lh, 0.0f, 1.0f / (float)lh, sigma, radius);
    }
    free(other);
    memcpy(out_region, region, sizeof region);
    *out_w = lw;
    *out_h = lh;
    return low;
}

int umber_ref_take_filter(const uint8_t *target_rgba, int target_w, int target_h, const umber_ref_material *mat,
                          const umber_ref_placement *place, bool reduced_blur, umber_ref_take *out_take) {
    if (out_take == NULL) {
        return 0;
    }
    memset(out_take, 0, sizeof *out_take);
    if (target_rgba == NULL || target_w <= 0 || target_h <= 0 || mat == NULL || place == NULL ||
        place->box[2] <= 0.0f || place->box[3] <= 0.0f) {
        return 0;
    }
    double frost_dev = isfinite(mat->frost) && mat->frost > 0.0f ? (double)mat->frost : 0.0;
    bool copy_only = !(frost_dev > 0.0);
    int f = 1;
    float sigma = 0.0f;
    float radius = 0.0f;
    if (!copy_only) {
        blur_kernel_params_ref(frost_dev, reduced_blur, &f, &sigma, &radius);
    }
    bool use_legacy_margin =
        (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_BAND) != 0 && mat->bulge == 0.0f && !placement_is_turned(place);
    float disp_m = use_legacy_margin ? legacy_rim_reads(mat, place) : take_margin_with_softness(mat, place, 0.0f);
    float margin = disp_m + (radius + 2.0f) * (float)f;
    float bounds[4];
    placement_screen_bounds(place, bounds);
    bool linear = mat->frost_space == UMBER_REF_FROST_LINEAR;
    float *src = calloc((size_t)target_w * (size_t)target_h * 4, sizeof *src);
    if (src == NULL) {
        return 0;
    }
    decode_target_rgba(target_rgba, target_w, target_h, linear, src);
    int32_t region[4] = {0};
    int lw = 0, lh = 0;
    float *low =
        filter_region_take(src, target_w, target_h, bounds, margin, f, sigma, radius, copy_only, region, &lw, &lh);
    if (low == NULL) {
        free(src);
        return 0;
    }
    bool has_rim = !use_legacy_margin && isfinite(mat->rim_band) && mat->rim_band > 0.0f &&
                   isfinite(mat->rim_softness) && mat->rim_softness > 0.0f;
    int32_t rim_region[4] = {0};
    int rlw = 0, rlh = 0, rf = 0;
    float rim_sigma = 0.0f, rim_radius = 0.0f;
    float *rim_low = NULL;
    if (has_rim) {
        double rim_dev = hypot(frost_dev, (double)mat->rim_softness);
        blur_kernel_params_ref(rim_dev, reduced_blur, &rf, &rim_sigma, &rim_radius);
        float rim_margin = disp_m + (rim_radius + 2.0f) * (float)rf;
        if (!reduced_blur) {
            rim_margin = fmaxf(rim_margin, umber_ref_take_margin(mat, place));
        }
        rim_low = filter_region_take(src, target_w, target_h, bounds, rim_margin, rf, rim_sigma, rim_radius, false,
                                     rim_region, &rlw, &rlh);
        if (rim_low == NULL) {
            free(src);
            free(low);
            return 0;
        }
    }
    free(src);
    memcpy(out_take->region, region, sizeof region);
    out_take->width = lw;
    out_take->height = lh;
    out_take->factor = f;
    out_take->sigma = sigma;
    out_take->radius = radius;
    out_take->copy_only = copy_only;
    out_take->linear_light = linear;
    out_take->rgba = low;
    if (has_rim) {
        memcpy(out_take->rim_region, rim_region, sizeof rim_region);
        out_take->rim_width = rlw;
        out_take->rim_height = rlh;
        out_take->rim_factor = rf;
        out_take->rim_sigma = rim_sigma;
        out_take->rim_radius = rim_radius;
        out_take->has_rim = true;
        out_take->rim_rgba = rim_low;
    }
    return 1;
}

void umber_ref_take_free(umber_ref_take *take) {
    if (take == NULL) {
        return;
    }
    free(take->rgba);
    free(take->rim_rgba);
    memset(take, 0, sizeof *take);
}

umber_ref_height_sample umber_ref_eval_height(const umber_ref_material *mat, const umber_ref_placement *place, float px,
                                              float py) {
    umber_ref_height_sample out = {.sdf = 1e6f, .edge_taper = 1.0f, .dome_jacobian = 1.0f};
    if (mat == NULL || place == NULL || place->box[2] <= 0.0f || place->box[3] <= 0.0f) {
        return out;
    }
    float plx = 0.0f, ply = 0.0f;
    to_local(place, px, py, &plx, &ply);
    float cx = place->box[0] + 0.5f * place->box[2];
    float cy = place->box[1] + 0.5f * place->box[3];
    float hx = 0.5f * place->box[2];
    float hy = 0.5f * place->box[3];
    float rho0 = fminf(hx, hy);
    float lx = plx - cx;
    float ly = ply - cy;
    float d_true = 0.0f;
    float g_true[2] = {0.0f, 0.0f};
    float n_true = 0.0f;
    bool legacy_fd = (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_FD_GRAD) != 0;
    if (place->waist > 0.0f && place->span > 0.0f) {
        folded_outline_eval(place, place->radii, plx, ply, legacy_fd, true, &d_true, g_true, &n_true);
    } else {
        d_true = rounded_box_sdf(lx, ly, hx, hy, place->radii);
    }
    out.sdf = d_true;
    out.coverage = clampf(0.5f - d_true, 0.0f, 1.0f);
    if (mat->refraction != 0.0f && mat->bulge != 0.0f && rho0 > 0.0f) {
        double jac = 1.0 - 4.0 * (double)mat->refraction * (double)mat->bulge / (double)rho0;
        jac = jac < -1e30 ? -1e30 : (jac > 1e30 ? 1e30 : jac);
        out.dome_jacobian = isfinite(jac) ? (float)jac : 1.0f;
    }
    eval_rim(mat, place, plx, ply, lx, ly, hx, hy, rho0, d_true, g_true, n_true, &out);
    eval_dome(mat, place, lx, ly, ply, hx, hy, rho0, &out);
    out.height = out.h_rim + out.h_dome;
    out.grad_normal[0] = out.grad_rim[0] + out.grad_dome[0];
    out.grad_normal[1] = out.grad_rim[1] + out.grad_dome[1];
    out.grad_disp[0] = out.disp_rim[0] + out.grad_dome[0];
    out.grad_disp[1] = out.disp_rim[1] + out.grad_dome[1];
    return out;
}

static void norm3(const float v[3], float out[3]) {
    float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 1e-7f) {
        out[0] = v[0] / len;
        out[1] = v[1] / len;
        out[2] = v[2] / len;
    } else {
        out[0] = 0.0f;
        out[1] = 0.0f;
        out[2] = 1.0f;
    }
}

static void cross3(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1] * b[2] - a[2] * b[1];
    out[1] = a[2] * b[0] - a[0] * b[2];
    out[2] = a[0] * b[1] - a[1] * b[0];
}

static float dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void duff_onb(const float n[3], float right[3], float up[3]) {
    float s = n[2] >= 0.0f ? 1.0f : -1.0f;
    float a = -1.0f / (s + n[2]);
    float b = n[0] * n[1] * a;
    right[0] = 1.0f + s * n[0] * n[0] * a;
    right[1] = s * b;
    right[2] = -s * n[0];
    up[0] = b;
    up[1] = s + n[1] * n[1] * a;
    up[2] = -n[1];
}

static float eval_softbox_vis(const float R[3], const umber_ref_softbox *box, float ax, float ay, float roughness) {
    float shifted[3] = {box->dir[0] - 0.25f * ax, box->dir[1] - 0.25f * ay, box->dir[2]};
    float ldir[3];
    norm3(shifted, ldir);
    float lright[3], lup[3];
    double rhx = (double)box->right[0];
    double rhy = (double)box->right[1];
    double rhz = (double)box->right[2];
    double rh_len = hypot(hypot(rhx, rhy), rhz);
    if (!(rh_len > 0.0) || !isfinite(rh_len)) {
        duff_onb(ldir, lright, lup);
    } else {
        double ux = rhx / rh_len;
        double uy = rhy / rh_len;
        double uz = rhz / rh_len;
        double proj = ux * (double)ldir[0] + uy * (double)ldir[1] + uz * (double)ldir[2];
        double ox = ux - proj * (double)ldir[0];
        double oy = uy - proj * (double)ldir[1];
        double oz = uz - proj * (double)ldir[2];
        double olen = hypot(hypot(ox, oy), oz);
        if (!(olen > 1e-6) || !isfinite(olen)) {
            duff_onb(ldir, lright, lup);
        } else {
            lright[0] = (float)(ox / olen);
            lright[1] = (float)(oy / olen);
            lright[2] = (float)(oz / olen);
            cross3(ldir, lright, lup);
        }
    }
    float hx = clampf(box->half_angle_x, 0.01f, 0.49f * REF_PI);
    float hy = clampf(box->half_angle_y, 0.01f, 0.49f * REF_PI);
    float cx = cosf(hx), sx = sinf(hx);
    float cy = cosf(hy), sy = sinf(hy);
    float r_dot_d = dot3(R, ldir);
    float r_dot_r = dot3(R, lright);
    float r_dot_u = dot3(R, lup);
    float d_x = fmaxf(cx * r_dot_r - sx * r_dot_d, -cx * r_dot_r - sx * r_dot_d);
    float d_y = fmaxf(cy * r_dot_u - sy * r_dot_d, -cy * r_dot_u - sy * r_dot_d);
    float rough2 = roughness * roughness;
    float soft = 0.02f + 0.55f * rough2;
    float in_x = smoothstep_range(soft, -soft, d_x);
    float in_y = smoothstep_range(soft, -soft, d_y);
    return in_x * in_y / (1.0f + 2.5f * rough2);
}

void umber_ref_eval_studio(const umber_ref_material *mat, const umber_ref_studio *studio,
                           const umber_ref_placement *place, const float grad[2], float px, float py,
                           float out_rgb[3]) {
    out_rgb[0] = 0.0f;
    out_rgb[1] = 0.0f;
    out_rgb[2] = 0.0f;
    if (mat == NULL || studio == NULL || mat->studio_gain <= 0.0f) {
        return;
    }
    float g[2] = {grad != NULL ? grad[0] : 0.0f, grad != NULL ? grad[1] : 0.0f};
    if (place != NULL && placement_is_turned(place) && mat->light_anchor == UMBER_REF_ANCHOR_SCREEN) {
        local_vec_to_screen(place, g[0], g[1], g);
    }
    float g2 = g[0] * g[0] + g[1] * g[1];
    float inv = 1.0f / (1.0f + g2);
    float R[3] = {-2.0f * g[0] * inv, -2.0f * g[1] * inv, (1.0f - g2) * inv};
    float ax = 0.0f, ay = 0.0f;
    if (place != NULL) {
        if (mat->light_anchor == UMBER_REF_ANCHOR_ELEMENT) {
            float plx = 0.0f, ply = 0.0f;
            to_local(place, px, py, &plx, &ply);
            float cx = place->box[0] + 0.5f * place->box[2];
            float cy = place->box[1] + 0.5f * place->box[3];
            ax = clampf(2.0f * (plx - cx) / fmaxf(place->box[2], 1.0f), -1.0f, 1.0f);
            ay = clampf(2.0f * (ply - cy) / fmaxf(place->box[3], 1.0f), -1.0f, 1.0f);
        } else {
            ax = clampf(2.0f * px / fmaxf(place->viewport[0], 1.0f) - 1.0f, -1.0f, 1.0f);
            ay = clampf(2.0f * py / fmaxf(place->viewport[1], 1.0f) - 1.0f, -1.0f, 1.0f);
        }
    }
    for (int c = 0; c < 3; c++) {
        out_rgb[c] = R[2] >= 0.0f ? lerpf(studio->ambient_horizon[c], studio->ambient_zenith[c], R[2])
                                  : lerpf(studio->ambient_horizon[c], studio->ambient_nadir[c], -R[2]);
    }
    float rough = clampf(mat->roughness, 0.0f, 1.0f);
    uint32_t n = studio->count < UMBER_REF_MAX_SOFTBOXES ? studio->count : UMBER_REF_MAX_SOFTBOXES;
    for (uint32_t i = 0; i < n; i++) {
        float vis = eval_softbox_vis(R, &studio->boxes[i], ax, ay, rough);
        for (int c = 0; c < 3; c++) {
            out_rgb[c] += vis * studio->boxes[i].radiance[c];
        }
    }
    for (int c = 0; c < 3; c++) {
        out_rgb[c] *= mat->studio_gain;
    }
}

static void sample_region_with_smear(const float *rgba, int w, int h, const int32_t region[4], const float q[2],
                                     const float smear[2], float out[4]) {
    float rx = (float)region[0];
    float ry = (float)region[1];
    float rw = (float)region[2];
    float rh = (float)region[3];
    sample_f4(rgba, w, h, (q[0] - rx) / rw, (q[1] - ry) / rh, out);
    if (smear[0] * smear[0] + smear[1] * smear[1] > 0.0f) {
        for (int s = 1; s < 8; s++) {
            float t = (float)s / 7.0f;
            float tap[4];
            sample_f4(rgba, w, h, (q[0] + smear[0] * t - rx) / rw, (q[1] + smear[1] * t - ry) / rh, tap);
            for (int c = 0; c < 4; c++) {
                out[c] += tap[c];
            }
        }
        for (int c = 0; c < 4; c++) {
            out[c] /= 8.0f;
        }
    }
}

static void sample_backdrop_with_smear(const umber_ref_take *take, const float q[2], const float smear[2],
                                       float out[4]) {
    sample_region_with_smear(take->rgba, take->width, take->height, take->region, q, smear, out);
}

static float ig_dither_noise(float px, float py) {
    float fx = floorf(px);
    float fy = floorf(py);
    float dot = fx * 0.06711056f + fy * 0.00583715f;
    float f1 = dot - floorf(dot);
    float p = 52.9829189f * f1;
    return p - floorf(p);
}

static void apply_vivid_straight(float rgb[3], float vivid, bool clamp_hi) {
    float grey = 0.213f * rgb[0] + 0.715f * rgb[1] + 0.072f * rgb[2];
    for (int c = 0; c < 3; c++) {
        float v = grey + (rgb[c] - grey) * (1.0f + vivid);
        rgb[c] = clamp_hi ? clampf(v, 0.0f, 1.0f) : fmaxf(v, 0.0f);
    }
}

static void studio_diffuse_env(const umber_ref_material *mat, const umber_ref_studio *studio, float out[3]) {
    if (studio == NULL || mat->studio_gain <= 0.0f) {
        out[0] = 1.0f;
        out[1] = 1.0f;
        out[2] = 1.0f;
        return;
    }
    for (int c = 0; c < 3; c++) {
        out[c] = 0.5f * (studio->ambient_zenith[c] + studio->ambient_horizon[c]);
    }
    uint32_t n = studio->count < UMBER_REF_MAX_SOFTBOXES ? studio->count : UMBER_REF_MAX_SOFTBOXES;
    for (uint32_t i = 0; i < n; i++) {
        float ldir[3];
        norm3(studio->boxes[i].dir, ldir);
        float ndl = fmaxf(ldir[2], 0.0f);
        float solid =
            clampf((4.0f * studio->boxes[i].half_angle_x * studio->boxes[i].half_angle_y) / REF_PI, 0.0f, 1.0f);
        for (int c = 0; c < 3; c++) {
            out[c] += studio->boxes[i].radiance[c] * ndl * solid;
        }
    }
    for (int c = 0; c < 3; c++) {
        out[c] *= mat->studio_gain;
    }
}

static bool is_legacy_glass_fastpath(const umber_ref_material *mat, const umber_ref_placement *place) {
    return mat->frost_space == UMBER_REF_FROST_EXACT && (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_OVER) != 0 &&
           mat->transmission >= 1.0f && !place->force_fallback && mat->studio_gain <= 0.0f && mat->metallic <= 0.0f &&
           mat->ior <= 1.0f && mat->emission[3] <= 0.0f && mat->absorption[0] <= 0.0f && mat->absorption[1] <= 0.0f &&
           mat->absorption[2] <= 0.0f && !(mat->rim_softness > 0.0f);
}

static void eval_legacy_lens_pixel(const umber_ref_material *mat, const umber_ref_placement *place,
                                   const umber_ref_take *take, const umber_ref_height_sample *hs, const float tint[4],
                                   float px, float py, float out_src[4], float *out_cover) {
    float disp[2], smear[2];
    local_vec_to_screen(place, mat->refraction * hs->grad_disp[0], mat->refraction * hs->grad_disp[1], disp);
    local_vec_to_screen(place, hs->smear_dir[0], hs->smear_dir[1], smear);
    float q[2] = {px + disp[0], py + disp[1]};
    float sample[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (take != NULL && take->rgba != NULL) {
        sample_backdrop_with_smear(take, q, smear, sample);
    }
    float c[3] = {sample[0], sample[1], sample[2]};
    apply_vivid_straight(c, mat->vivid, true);
    for (int k = 0; k < 3; k++) {
        c[k] = lerpf(c[k], tint[k], tint[3]);
    }
    float noise = (ig_dither_noise(px, py) - 0.5f) * mat->dither / 255.0f;
    for (int k = 0; k < 3; k++) {
        out_src[k] = clampf(c[k] + noise, 0.0f, 1.0f);
    }
    out_src[3] = 1.0f;
    *out_cover = hs->coverage * clampf(place->opacity, 0.0f, 1.0f);
}

static void eval_transmitted_term(const umber_ref_material *mat, const umber_ref_placement *place,
                                  const umber_ref_take *take, const umber_ref_height_sample *hs, const float tint[4],
                                  const float atten[3], float px, float py, float out_rgb[3], float *out_a) {
    out_rgb[0] = out_rgb[1] = out_rgb[2] = 0.0f;
    if (place->force_fallback || take == NULL || take->rgba == NULL) {
        *out_a = 1.0f;
        for (int k = 0; k < 3; k++) {
            out_rgb[k] = srgb_to_linear(mat->fallback_colour[k]) * atten[k];
        }
        return;
    }
    float disp[2], smear[2], sample[4];
    local_vec_to_screen(place, mat->refraction * hs->grad_disp[0], mat->refraction * hs->grad_disp[1], disp);
    local_vec_to_screen(place, hs->smear_dir[0], hs->smear_dir[1], smear);
    float q[2] = {px + disp[0], py + disp[1]};
    float soft_px = isfinite(mat->rim_softness) && mat->rim_softness > 0.0f ? mat->rim_softness : 0.0f;
    if (take->has_rim && take->rim_rgba != NULL && soft_px > 0.0f && hs->rim_k > 0.0f) {
        float soft_w = smoothstep01(2.0f * hs->rim_k) * clampf(soft_px * 2.0f, 0.0f, 1.0f);
        if (soft_w >= 1.0f) {
            sample_region_with_smear(take->rim_rgba, take->rim_width, take->rim_height, take->rim_region, q, smear,
                                     sample);
        } else if (soft_w > 0.0f) {
            float rim_s[4];
            sample_backdrop_with_smear(take, q, smear, sample);
            sample_region_with_smear(take->rim_rgba, take->rim_width, take->rim_height, take->rim_region, q, smear,
                                     rim_s);
            for (int k = 0; k < 4; k++) {
                sample[k] = lerpf(sample[k], rim_s[k], soft_w);
            }
        } else {
            sample_backdrop_with_smear(take, q, smear, sample);
        }
    } else {
        sample_backdrop_with_smear(take, q, smear, sample);
    }
    float tra = clampf(sample[3], 0.0f, 1.0f);
    float ta = clampf(tint[3], 0.0f, 1.0f);
    if (mat->frost_space == UMBER_REF_FROST_EXACT) {
        float srgb[3] = {0.0f, 0.0f, 0.0f};
        if (tra > 1e-6f) {
            float st[3] = {clampf(sample[0] / tra, 0.0f, 1.0f), clampf(sample[1] / tra, 0.0f, 1.0f),
                           clampf(sample[2] / tra, 0.0f, 1.0f)};
            apply_vivid_straight(st, mat->vivid, true);
            for (int k = 0; k < 3; k++) {
                srgb[k] = st[k] * tra;
            }
        }
        for (int k = 0; k < 3; k++) {
            srgb[k] = clampf(tint[k], 0.0f, 1.0f) * ta + srgb[k] * (1.0f - ta);
        }
        tra = clampf(ta + tra * (1.0f - ta), 0.0f, 1.0f);
        if (tra > 1e-6f) {
            for (int k = 0; k < 3; k++) {
                out_rgb[k] = srgb_to_linear(srgb[k] / tra) * atten[k] * tra;
            }
        }
        *out_a = tra;
        return;
    }
    float trgb[3] = {0.0f, 0.0f, 0.0f};
    if (tra > 1e-6f) {
        float st[3] = {sample[0] / tra, sample[1] / tra, sample[2] / tra};
        apply_vivid_straight(st, mat->vivid, false);
        for (int k = 0; k < 3; k++) {
            trgb[k] = st[k] * atten[k] * tra;
        }
    }
    for (int k = 0; k < 3; k++) {
        out_rgb[k] = srgb_to_linear(tint[k]) * ta + trgb[k] * (1.0f - ta);
    }
    *out_a = clampf(ta + tra * (1.0f - ta), 0.0f, 1.0f);
}

static void eval_surface_pixel(const umber_ref_material *mat, const umber_ref_studio *studio,
                               const umber_ref_placement *place, const umber_ref_take *take,
                               const umber_ref_height_sample *hs, const float tint[4], float px, float py,
                               float out_src[4], float *out_cover) {
    *out_cover = hs->coverage * clampf(place->opacity, 0.0f, 1.0f);
    float base_lin[3] = {srgb_to_linear(mat->base_colour[0]), srgb_to_linear(mat->base_colour[1]),
                         srgb_to_linear(mat->base_colour[2])};
    float base_a = clampf(mat->base_colour[3], 0.0f, 1.0f);
    float thick = fmaxf(mat->elevation, 0.0f) + fmaxf(hs->height, 0.0f);
    float atten[3] = {expf(-fmaxf(mat->absorption[0], 0.0f) * thick), expf(-fmaxf(mat->absorption[1], 0.0f) * thick),
                      expf(-fmaxf(mat->absorption[2], 0.0f) * thick)};
    float diff_env[3];
    studio_diffuse_env(mat, studio, diff_env);
    float trans = clampf(mat->transmission, 0.0f, 1.0f);
    float body_rgb[3];
    float body_a = base_a;
    if (trans > 0.0f) {
        float f_a = (1.0f - trans) * base_a;
        float trgb[3], tra = 0.0f;
        eval_transmitted_term(mat, place, take, hs, tint, atten, px, py, trgb, &tra);
        for (int k = 0; k < 3; k++) {
            body_rgb[k] = base_lin[k] * diff_env[k] * f_a + (1.0f - f_a) * trgb[k];
        }
        body_a = place->force_fallback ? 1.0f : clampf(f_a + (1.0f - f_a) * tra, 0.0f, 1.0f);
    } else {
        for (int k = 0; k < 3; k++) {
            body_rgb[k] = base_lin[k] * diff_env[k] * base_a;
        }
    }
    float g2 = hs->grad_normal[0] * hs->grad_normal[0] + hs->grad_normal[1] * hs->grad_normal[1];
    float cos_th = 1.0f / sqrtf(1.0f + g2);
    float one_m = 1.0f - cos_th;
    float schlick = one_m * one_m * one_m * one_m * one_m;
    float ior = fmaxf(mat->ior, 1.0f);
    float f0_ratio = (ior - 1.0f) / (ior + 1.0f);
    float f0_d = f0_ratio * f0_ratio;
    float f_d = mat->studio_gain > 0.0f ? (f0_d + (1.0f - f0_d) * schlick) : 0.0f;
    float metal = clampf(mat->metallic, 0.0f, 1.0f);
    float lstudio[3];
    umber_ref_eval_studio(mat, studio, place, hs->grad_normal, px, py, lstudio);
    float em_str = fmaxf(mat->emission[3], 0.0f);
    float srgb_lin[3];
    for (int k = 0; k < 3; k++) {
        float f_m = base_lin[k] + (1.0f - base_lin[k]) * schlick;
        float f_eff = lerpf(f_d, f_m, metal);
        float em_k = srgb_to_linear(mat->emission[k]) * em_str;
        srgb_lin[k] = body_rgb[k] * (1.0f - metal) * (1.0f - f_d) + f_eff * lstudio[k] + em_k;
    }
    float spec_a = mat->studio_gain > 0.0f ? clampf(f_d, 0.0f, 1.0f) : 0.0f;
    float sa = clampf(body_a + (1.0f - body_a) * fmaxf(fmaxf(spec_a, metal), clampf(em_str, 0.0f, 1.0f)), 0.0f, 1.0f);
    float noise = (ig_dither_noise(px, py) - 0.5f) * mat->dither / 255.0f;
    for (int k = 0; k < 3; k++) {
        float enc = sa > 1e-6f ? linear_to_srgb(srgb_lin[k] / sa) * sa : 0.0f;
        out_src[k] = clampf(enc + noise * sa, 0.0f, sa);
    }
    out_src[3] = sa;
}

void umber_ref_eval_pixel(const umber_ref_material *mat, const umber_ref_studio *studio,
                          const umber_ref_placement *place, const umber_ref_take *take, float px, float py,
                          float out_src[4], float *out_cover) {
    float dummy_cov = 0.0f;
    if (out_cover == NULL) {
        out_cover = &dummy_cov;
    }
    if (out_src == NULL) {
        return;
    }
    out_src[0] = out_src[1] = out_src[2] = out_src[3] = 0.0f;
    *out_cover = 0.0f;
    if (mat == NULL || place == NULL) {
        return;
    }
    umber_ref_height_sample hs = umber_ref_eval_height(mat, place, px, py);
    if (hs.coverage <= 0.0f || place->opacity <= 0.0f) {
        return;
    }
    const float *tint = place->has_tint_override ? place->tint_override : mat->tint;
    if (is_legacy_glass_fastpath(mat, place)) {
        eval_legacy_lens_pixel(mat, place, take, &hs, tint, px, py, out_src, out_cover);
    } else {
        eval_surface_pixel(mat, studio, place, take, &hs, tint, px, py, out_src, out_cover);
    }
}

static void blend_over_u8(uint8_t *px, const float src[4]) {
    uint8_t sq[4] = {to_u8(src[0]), to_u8(src[1]), to_u8(src[2]), to_u8(src[3])};
    unsigned inv = 255u - (unsigned)sq[3];
    for (int c = 0; c < 4; c++) {
        unsigned v = (unsigned)sq[c] + ((unsigned)px[c] * inv + 127u) / 255u;
        px[c] = v > 255u ? 255u : (uint8_t)v;
    }
}

static void blend_replace_u8(uint8_t *px, const float src[4], float cover) {
    float dst[4] = {(float)px[0] / 255.0f, (float)px[1] / 255.0f, (float)px[2] / 255.0f, (float)px[3] / 255.0f};
    float inv = 1.0f - clampf(cover, 0.0f, 1.0f);
    for (int c = 0; c < 4; c++) {
        px[c] = to_u8(cover * src[c] + inv * dst[c]);
    }
}

static void composite_elevation_shadow(uint8_t *dst, int w, int h, const umber_ref_material *mat,
                                       const umber_ref_studio *studio, const umber_ref_placement *place) {
    if (mat->elevation <= 0.0f || studio == NULL || studio->shadow_alpha <= 0.0f || place->opacity <= 0.0f) {
        return;
    }
    float ox = studio->shadow_dir[0] * mat->elevation;
    float oy = studio->shadow_dir[1] * mat->elevation;
    float blur = fmaxf(studio->shadow_blur_scale * mat->elevation, 1.0f);
    float denom = blur * 0.5f * REF_SQRT2;
    float sa_base = clampf(studio->shadow_alpha * place->opacity, 0.0f, 1.0f);
    float cx = place->box[0] + 0.5f * place->box[2];
    float cy = place->box[1] + 0.5f * place->box[3];
    float hx = 0.5f * place->box[2];
    float hy = 0.5f * place->box[3];
    bool folded = place->waist > 0.0f && place->span > 0.0f;
    bool legacy_fd = (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_FD_GRAD) != 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float plx = 0.0f, ply = 0.0f;
            to_local(place, (float)x + 0.5f - ox, (float)y + 0.5f - oy, &plx, &ply);
            float d = 0.0f;
            if (folded) {
                float g[2], n = 0.0f;
                folded_outline_eval(place, place->radii, plx, ply, legacy_fd, true, &d, g, &n);
            } else {
                d = rounded_box_sdf(plx - cx, ply - cy, hx, hy, place->radii);
            }
            float cov = clampf(0.5f - 0.5f * erf_approx(d / denom), 0.0f, 1.0f);
            float a = sa_base * cov;
            if (a > 1e-5f) {
                float src[4] = {0.0f, 0.0f, 0.0f, a};
                blend_over_u8(&dst[(size_t)(y * w + x) * 4], src);
            }
        }
    }
}

static void composite_emission_glow(uint8_t *dst, int w, int h, const umber_ref_material *mat,
                                    const umber_ref_placement *place) {
    float em_str = fmaxf(mat->emission[3], 0.0f);
    if (mat->emission_glow <= 0.0f || em_str <= 0.0f || place->opacity <= 0.0f) {
        return;
    }
    float em_col[3] = {clampf(mat->emission[0], 0.0f, 1.0f), clampf(mat->emission[1], 0.0f, 1.0f),
                       clampf(mat->emission[2], 0.0f, 1.0f)};
    if (em_col[0] + em_col[1] + em_col[2] <= 0.0f) {
        return;
    }
    float em_base[3] = {
        srgb_to_linear(em_col[0]),
        srgb_to_linear(em_col[1]),
        srgb_to_linear(em_col[2]),
    };
    float denom = mat->emission_glow * 0.5f * REF_SQRT2;
    float cx = place->box[0] + 0.5f * place->box[2];
    float cy = place->box[1] + 0.5f * place->box[3];
    float hx = 0.5f * place->box[2];
    float hy = 0.5f * place->box[3];
    float op = clampf(place->opacity, 0.0f, 1.0f);
    bool folded = place->waist > 0.0f && place->span > 0.0f;
    bool legacy_fd = (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_FD_GRAD) != 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float plx = 0.0f, ply = 0.0f;
            to_local(place, (float)x + 0.5f, (float)y + 0.5f, &plx, &ply);
            float d = 0.0f;
            if (folded) {
                float g[2], n = 0.0f;
                folded_outline_eval(place, place->radii, plx, ply, legacy_fd, true, &d, g, &n);
            } else {
                d = rounded_box_sdf(plx - cx, ply - cy, hx, hy, place->radii);
            }
            float glow_cover = clampf(0.5f - 0.5f * erf_approx(d / denom), 0.0f, 1.0f);
            float scale = em_str * glow_cover * op;
            float glow_val[3], glow_srgb[3];
            float glow_peak = 0.0f;
            for (int c = 0; c < 3; c++) {
                glow_val[c] = em_base[c] * scale;
                glow_srgb[c] = linear_to_srgb(glow_val[c]);
                if (glow_srgb[c] > glow_peak) {
                    glow_peak = glow_srgb[c];
                }
            }
            float glow_a = fmaxf(clampf(scale, 0.0f, 1.0f), glow_peak);
            if (glow_a <= 1e-5f) {
                continue;
            }
            uint8_t *px = &dst[(size_t)(y * w + x) * 4];
            float dst_a = (float)px[3] / 255.0f;
            float out_a = clampf(dst_a + glow_a, 0.0f, 1.0f);
            px[3] = to_u8(out_a);
            for (int c = 0; c < 3; c++) {
                float dst_c = (float)px[c] / 255.0f;
                float out_c = linear_to_srgb(srgb_to_linear(dst_c) + glow_val[c]);
                px[c] = to_u8(clampf(out_c, 0.0f, out_a));
            }
        }
    }
}

static void composite_rim_light(uint8_t *dst, int w, int h, const umber_ref_material *mat,
                                const umber_ref_placement *place) {
    if (mat->rim_light_width <= 0.0f || place->opacity <= 0.0f) {
        return;
    }
    const float *c0 = place->has_rim_light_override ? place->rim_light_colour_override : mat->rim_light_colour;
    const float *c1 = place->has_rim_light_override ? place->rim_light_colour2_override : mat->rim_light_colour2;
    if (c0[3] <= 0.0f && c1[3] <= 0.0f) {
        return;
    }
    float angle = place->has_rim_light_override ? place->rim_light_angle_override : mat->rim_light_angle;
    float ux = cosf(angle * REF_PI / 180.0f);
    float uy = sinf(angle * REF_PI / 180.0f);
    bool screen_anchor = mat->light_anchor == UMBER_REF_ANCHOR_SCREEN;
    float ref_w = screen_anchor ? fmaxf(place->viewport[0], 1.0f) : place->box[2];
    float ref_h = screen_anchor ? fmaxf(place->viewport[1], 1.0f) : place->box[3];
    float ref_cx = screen_anchor ? 0.5f * ref_w : place->box[0] + 0.5f * place->box[2];
    float ref_cy = screen_anchor ? 0.5f * ref_h : place->box[1] + 0.5f * place->box[3];
    float len = fabsf(ref_w * ux) + fabsf(ref_h * uy);
    float dx = len > 0.0f ? ux / len : 0.0f;
    float dy = len > 0.0f ? uy / len : 0.0f;
    float tail = clampf(mat->rim_light_tail, 0.0f, 1.0f);
    float thick = fminf(place->box[2], place->box[3]);
    bool folded = place->waist > 0.0f && place->span > 0.0f;
    bool legacy_fd = (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_FD_GRAD) != 0;
    float cx = place->box[0] + 0.5f * place->box[2];
    float cy = place->box[1] + 0.5f * place->box[3];
    float hx = 0.5f * place->box[2];
    float hy = 0.5f * place->box[3];
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float sx = (float)x + 0.5f;
            float sy = (float)y + 0.5f;
            float plx = 0.0f, ply = 0.0f;
            to_local(place, sx, sy, &plx, &ply);
            float d = 0.0f;
            if (folded) {
                float g[2], n = 0.0f;
                folded_outline_eval(place, place->radii, plx, ply, legacy_fd, true, &d, g, &n);
            } else {
                d = rounded_box_sdf(plx - cx, ply - cy, hx, hy, place->radii);
            }
            float cov = band_cover(-d, thick, mat->rim_light_width);
            if (cov <= 0.0f) {
                continue;
            }
            float rx = (screen_anchor ? sx : plx) - ref_cx;
            float ry = (screen_anchor ? sy : ply) - ref_cy;
            float t = clampf(rx * dx + ry * dy + 0.5f, 0.0f, 1.0f);
            float lo = clampf(t / 0.38f, 0.0f, 1.0f);
            float hi = clampf((t - 0.62f) / 0.38f, 0.0f, 1.0f);
            float col[4];
            for (int k = 0; k < 4; k++) {
                col[k] = lerpf(lerpf(c0[k], c1[k], lo), lerpf(c1[k], c0[k], tail), hi);
            }
            float a = col[3] * cov * place->opacity;
            float premul[4] = {col[0] * a, col[1] * a, col[2] * a, a};
            blend_over_u8(&dst[(size_t)(y * w + x) * 4], premul);
        }
    }
}

int umber_ref_composite_rgba8(uint8_t *dst_rgba, int width, int height, const uint8_t *backdrop_rgba,
                              const umber_ref_material *mat, const umber_ref_studio *studio,
                              const umber_ref_placement *place, bool reduced_blur) {
    if (dst_rgba == NULL || width <= 0 || height <= 0 || mat == NULL || place == NULL) {
        return 0;
    }
    umber_ref_take take = {0};
    bool needs_take = mat->transmission > 0.0f && !place->force_fallback;
    if (needs_take) {
        const uint8_t *src_bg = backdrop_rgba != NULL ? backdrop_rgba : dst_rgba;
        if (!umber_ref_take_filter(src_bg, width, height, mat, place, reduced_blur, &take)) {
            return 0;
        }
    }
    composite_elevation_shadow(dst_rgba, width, height, mat, studio, place);
    composite_emission_glow(dst_rgba, width, height, mat, place);
    bool active_transmissive = needs_take && (mat->compat_flags & UMBER_REF_COMPAT_LEGACY_OVER) == 0;
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            float src[4], cov = 0.0f;
            umber_ref_eval_pixel(mat, studio, place, needs_take ? &take : NULL, (float)x + 0.5f, (float)y + 0.5f, src,
                                 &cov);
            if (cov <= 0.0f) {
                continue;
            }
            uint8_t *px = &dst_rgba[(size_t)(y * width + x) * 4];
            if (active_transmissive) {
                blend_replace_u8(px, src, cov);
            } else {
                float over_src[4] = {src[0] * cov, src[1] * cov, src[2] * cov, src[3] * cov};
                blend_over_u8(px, over_src);
            }
        }
    }
    composite_rim_light(dst_rgba, width, height, mat, place);
    umber_ref_take_free(&take);
    return 1;
}
