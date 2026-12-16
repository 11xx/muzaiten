#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif
#ifdef __FAST_MATH__
#error "loupe.c requires IEEE-compliant floating point without -ffast-math"
#endif

#include "loupe.h"

#include <math.h>
#include <stddef.h>

static const float LP_PI = 3.14159265f;
static const float LP_TAU = 6.28318531f;

enum { LP_MAX = 4, LP_COUNT_SLOT = 140, LP_CRYSTAL_BASE = 141, LP_KNOB_BASE = 149 };

typedef struct lp_rgb {
    float r, g, b;
} lp_rgb;

typedef struct lp_rig {
    float lkx, lky, lkz, lfx, lfy, lfz, yaw, rough, gain;
    lp_rgb c_key, c_fill;
} lp_rig;

typedef struct lp_crystal {
    float cx, cy, rad, mag, rim, disp, tint;
} lp_crystal;

typedef struct lp_knob {
    float cx, cy, rad, ang, brush, hov, prs, theta, dx, dy;
} lp_knob;

static inline float lp_fin(float v, float fb) {
    return isfinite(v) ? v : fb;
}
static inline float lp_clamp(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float lp_bell(float v) {
    return exp2f(-(v * v));
}
static inline float lp_peak(float v) {
    return 1.0f / (1.0f + v * v);
}
static inline float lp_pow5(float v) {
    float v2 = v * v;
    return v2 * v2 * v;
}
static inline float lp_pow(float b, float e) {
    return b > 1e-5f ? powf(b, e) : 0.0f;
}
static inline float lp_sstep(float e0, float e1, float x) {
    if (e1 <= e0) {
        return x >= e1 ? 1.0f : 0.0f;
    }
    float t = lp_clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
static inline lp_rgb lp_mix(lp_rgb a, lp_rgb b, float t) {
    return (lp_rgb){a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}
static inline lp_rgb lp_mul(lp_rgb a, float s) {
    return (lp_rgb){a.r * s, a.g * s, a.b * s};
}
static inline lp_rgb lp_madd(lp_rgb a, lp_rgb b, float s) {
    return (lp_rgb){a.r + b.r * s, a.g + b.g * s, a.b + b.b * s};
}
static inline int lp_cnt(float v) {
    return (!isfinite(v) || v < 0.5f) ? 0 : (v >= (float)LP_MAX ? LP_MAX : (int)(v + 0.5f));
}
static inline bool lp_ok(const float p[4]) {
    return isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]) && p[2] > 1.0f;
}
static inline float lp_rad(float d, float max_dim) {
    return lp_clamp(0.5f * d, 0.5f, (max_dim > 64.0f ? max_dim : 64.0f) * 2.0f);
}

/* Exact inverse/forward pair for glass.frag shoulder + sqrt tonemap. */
static inline float lp_u8_lin(uint8_t v) {
    float s = ((float)v * (1.0f / 255.0f));
    s *= s;
    return s <= 0.65f ? s : 0.65f - 0.35f * logf(fmaxf((1.0f - s) * (1.0f / 0.35f), 1e-4f));
}
static inline uint8_t lp_lin_u8(float c) {
    if (c <= 0.0f) {
        return 0u;
    }
    float m = c <= 0.65f ? c : (0.65f + 0.35f * (1.0f - expf(-(c - 0.65f) * (1.0f / 0.35f))));
    float y = sqrtf(fmaxf(m, 0.0f)) * 255.0f;
    return y >= 255.0f ? 255u : (uint8_t)(y + 0.5f);
}
static inline lp_rgb lp_read(const uint8_t *p) {
    return (lp_rgb){lp_u8_lin(p[0]), lp_u8_lin(p[1]), lp_u8_lin(p[2])};
}
static inline void lp_put(uint8_t *rgba, int w, int x, int y, const uint8_t px[4]) {
    uint8_t *d = rgba + ((size_t)y * (size_t)w + (size_t)x) * 4u;
    d[0] = px[0];
    d[1] = px[1];
    d[2] = px[2];
    d[3] = 255u;
}
static inline void lp_pack(lp_rgb c, uint8_t px[4]) {
    px[0] = lp_lin_u8(c.r);
    px[1] = lp_lin_u8(c.g);
    px[2] = lp_lin_u8(c.b);
    px[3] = 255u;
}
static void lp_clip(float x0, float y0, float x1, float y1, int w, int h, int b[4]) {
    b[0] = (int)lp_clamp(floorf(x0), 0.0f, (float)w);
    b[1] = (int)lp_clamp(floorf(y0), 0.0f, (float)h);
    b[2] = (int)lp_clamp(ceilf(x1), 0.0f, (float)w);
    b[3] = (int)lp_clamp(ceilf(y1), 0.0f, (float)h);
}

static lp_rgb lp_sat_rgb(const float v[4], float sk, float gain) {
    float r = fmaxf(0.0f, lp_fin(v[0], 0.0f)), g = fmaxf(0.0f, lp_fin(v[1], 0.0f)), b = fmaxf(0.0f, lp_fin(v[2], 0.0f));
    float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    return (lp_rgb){fmaxf(0.0f, l + (r - l) * sk) * gain, fmaxf(0.0f, l + (g - l) * sk) * gain,
                    fmaxf(0.0f, l + (b - l) * sk) * gain};
}

static lp_rig lp_light_rig(const gw_uniforms *u) {
    lp_rig r = {.c_key = {1.0f, 0.58f, 0.26f}, .c_fill = {0.24f, 0.58f, 0.88f}, .rough = 1.0f, .gain = 1.0f};
    float ki = lp_fin(u->params[122][3], 0.0f), el = 0.6632f;
    if (ki > 1e-4f) {
        r.gain = lp_clamp(ki, 0.0f, 2.0f);
        float sk = lp_clamp(lp_fin(u->params[123][3], 1.0f), 0.0f, 2.0f);
        r.c_key = lp_sat_rgb(u->params[122], sk, r.gain);
        r.c_fill = lp_sat_rgb(u->params[123], sk, r.gain);
        r.yaw = lp_clamp(lp_fin(u->params[124][0], 0.0f), -LP_TAU, LP_TAU);
        float er = lp_fin(u->params[124][1], 0.6632f), rr = lp_fin(u->params[124][2], 1.0f);
        el = lp_clamp(er > 1e-4f ? er : 0.6632f, 0.25f, 1.35f);
        r.rough = lp_clamp(rr > 1e-4f ? rr : 1.0f, 0.25f, 2.0f);
    }
    float az = -2.25f + r.yaw, ce = cosf(el);
    float kx = cosf(az) * ce, ky = sinf(az) * ce, kz = sinf(el);
    float ik = 1.0f / sqrtf(kx * kx + ky * ky + kz * kz);
    r.lkx = kx * ik;
    r.lky = ky * ik;
    r.lkz = kz * ik;
    float fx = -r.lkx * 0.85f, fy = -r.lky * 0.65f, fz = fmaxf(0.35f, r.lkz * 0.85f);
    float ilf = 1.0f / sqrtf(fx * fx + fy * fy + fz * fz);
    r.lfx = fx * ilf;
    r.lfy = fy * ilf;
    r.lfz = fz * ilf;
    return r;
}

static inline float lp_dome_scale(float r2, float mag) {
    float m = lp_clamp(lp_fin(mag, 0.0f), 0.0f, 2.0f);
    if (m <= 1e-5f || r2 >= 1.0f) {
        return 1.0f;
    }
    float eta = 1.0f / (1.0f + 0.55f * m);
    return eta / fmaxf(eta, eta * r2 + sqrtf(fmaxf(0.0f, 1.0f - r2)) * sqrtf(fmaxf(0.0f, 1.0f - eta * eta * r2)));
}

static lp_rgb lp_bilerp(const uint8_t *rgba, int w, int h, float sx, float sy) {
    sx = lp_clamp(sx, 0.0f, (float)(w - 1));
    sy = lp_clamp(sy, 0.0f, (float)(h - 1));
    int x0 = (int)floorf(sx), y0 = (int)floorf(sy);
    float fx = sx - (float)x0, fy = sy - (float)y0;
    int x1 = (fx > 0.0f && x0 + 1 < w) ? x0 + 1 : x0, y1 = (fy > 0.0f && y0 + 1 < h) ? y0 + 1 : y0;
    lp_rgb a = lp_mix(lp_read(rgba + ((size_t)y0 * (size_t)w + (size_t)x0) * 4u),
                      lp_read(rgba + ((size_t)y0 * (size_t)w + (size_t)x1) * 4u), fx);
    lp_rgb b = lp_mix(lp_read(rgba + ((size_t)y1 * (size_t)w + (size_t)x0) * 4u),
                      lp_read(rgba + ((size_t)y1 * (size_t)w + (size_t)x1) * 4u), fx);
    return lp_mix(a, b, fy);
}

static lp_rgb lp_crystal_outer(lp_rgb bg, float qx, float qy, float r, float rim_g, const lp_rig *rig) {
    float ux = r > 1e-4f ? qx / r : 0.0f, uy = r > 1e-4f ? qy / r : -1.0f;
    float sd = lp_clamp(1.0f - fmaxf(0.0f, r - 1.0f) * (1.0f / 0.16f), 0.0f, 1.0f);
    lp_rgb out =
        lp_mul(bg, 1.0f - 0.42f * sd * sd * (0.45f + 0.55f * lp_clamp(-(ux * rig->lkx + uy * rig->lky), 0.0f, 1.0f)));
    lp_rgb sp = lp_mix(rig->c_fill, rig->c_key, lp_clamp(0.5f + 0.5f * (ux * rig->lkx + uy * rig->lky), 0.0f, 1.0f));
    return lp_madd(out, sp, 0.045f * lp_bell((r - 1.02f) * 14.0f) * (1.0f - lp_sstep(1.09f, 1.18f, r)) * rim_g);
}

static lp_rgb lp_crystal_inner(lp_rgb bi, lp_rgb bo, float qx, float qy, float r, const lp_crystal *c,
                               const lp_rig *rig) {
    lp_rgb out = lp_crystal_outer(bo, qx, qy, r, c->rim, rig);
    float rc = fminf(r, 1.0f), nz = sqrtf(fmaxf(0.0f, 1.0f - rc * rc)), in = r > 1.0f ? (1.0f / r) : 1.0f;
    float nx = qx * in, ny = qy * in, fres = 0.045f + 0.955f * lp_pow5(1.0f - nz);
    float dep = (0.94f + 0.09f * nz - 0.14f * lp_bell((rc - 0.86f) * 9.0f)) * (1.0f - 0.36f * fres);
    lp_rgb g = {bi.r * (1.0f + 0.025f * c->tint) * dep, bi.g * (1.0f + 0.010f * c->tint) * dep,
                bi.b * (1.0f - 0.010f * c->tint) * dep};
    float rx = 2.0f * nz * nx, ry = 2.0f * nz * ny, rz = 2.0f * nz * nz - 1.0f;
    float rk = fmaxf(0.0f, rx * rig->lkx + ry * rig->lky + rz * rig->lkz);
    float rf = fmaxf(0.0f, rx * rig->lfx + ry * rig->lfy + rz * rig->lfz);
    float sk = lp_pow(rk, 38.0f / rig->rough) * 0.65f + lp_pow(rk, 6.0f) * 0.08f;
    float sf = lp_pow(rf, 16.0f / rig->rough) * 0.22f;
    float kl = sqrtf(rig->lkx * rig->lkx + rig->lky * rig->lky), khx = rig->lkx / kl, khy = rig->lky / kl;
    float qu = qx * (-khy) + qy * khx, qv = qx * khx + qy * khy;
    float cr = lp_bell((qv - 0.72f + 0.42f * qu * qu) * 16.0f) * lp_bell(qu * 2.3f) * (0.30f + 0.70f * fres);
    g = lp_madd(g, (lp_rgb){1.0f, 0.95f, 0.88f}, rig->gain * (sk * (0.35f + 0.65f * fres) + cr * 0.50f));
    g = lp_madd(lp_madd(g, rig->c_key, 0.06f * fres + 0.20f * sk * c->tint), rig->c_fill, sf * (0.3f + 0.7f * fres));
    float o_r = lp_peak((rc - 0.968f) * 58.0f), i_r = lp_peak((rc - 0.905f) * 34.0f);
    float rm = lp_clamp(0.5f + 0.5f * (qx * rig->lkx + qy * rig->lky), 0.0f, 1.0f);
    g = lp_madd(g, lp_mix(rig->c_fill, rig->c_key, rm), c->rim * (0.38f * o_r + 0.12f * i_r));
    g = lp_madd(g, (lp_rgb){1.0f, 0.94f, 0.86f}, c->rim * o_r * (0.24f + 0.36f * rm));
    float ez = c->disp * lp_sstep(0.74f, 0.98f, rc);
    g = lp_madd(g, (lp_rgb){1.05f, 0.34f, 0.05f}, ez * 0.26f * lp_peak((rc - 0.958f) * 44.0f) * (0.35f + 0.65f * rm));
    g = lp_madd(g, (lp_rgb){0.08f, 0.58f, 1.05f}, ez * 0.24f * lp_peak((rc - 0.922f) * 40.0f) * (1.0f - 0.65f * rm));
    return lp_mix(out, g, lp_sstep(-0.75f, 0.75f, (1.0f - r) * c->rad));
}

static bool lp_crystal_px(const uint8_t *rgba, int w, int h, int x, int y, const lp_crystal *c, const lp_rig *rig,
                          uint8_t px[4]) {
    float qx = ((float)x + 0.5f - c->cx) / c->rad, qy = ((float)y + 0.5f - c->cy) / c->rad;
    float r2 = qx * qx + qy * qy, r = sqrtf(r2);
    if ((r - 1.0f) * c->rad > 0.85f) {
        return false;
    }
    float k = lp_dome_scale(r2, c->mag), cxf = c->cx - 0.5f, cyf = c->cy - 0.5f;
    float sx = lp_clamp(cxf + k * ((float)x - cxf), fminf(cxf, (float)x), fmaxf(cxf, (float)x));
    float sy = lp_clamp(cyf + k * ((float)y - cyf), fminf(cyf, (float)y), fmaxf(cyf, (float)y));
    lp_pack(lp_crystal_inner(lp_bilerp(rgba, w, h, sx, sy), lp_read(rgba + ((size_t)y * (size_t)w + (size_t)x) * 4u),
                             qx, qy, r, c, rig),
            px);
    return true;
}

static void lp_sweep(uint8_t *rgba, int w, int h, int x, int y, int dx, int dy, int n, const lp_crystal *c,
                     const lp_rig *rig) {
    uint8_t px[4];
    for (int i = 0; i < n; ++i, x += dx, y += dy) {
        if (lp_crystal_px(rgba, w, h, x, y, c, rig, px)) {
            lp_put(rgba, w, x, y, px);
        }
    }
}

static void lp_pair(uint8_t *rgba, int w, int h, int x0, int y0, int x1, int y1, const int b[4], const lp_crystal *c,
                    const lp_rig *rig) {
    uint8_t c0[4], c1[4];
    bool ok0 = x0 >= b[0] && x0 < b[2] && y0 >= b[1] && y0 < b[3] && lp_crystal_px(rgba, w, h, x0, y0, c, rig, c0);
    bool ok1 = x1 >= b[0] && x1 < b[2] && y1 >= b[1] && y1 < b[3] && lp_crystal_px(rgba, w, h, x1, y1, c, rig, c1);
    if (ok0) {
        lp_put(rgba, w, x0, y0, c0);
    }
    if (ok1) {
        lp_put(rgba, w, x1, y1, c1);
    }
}

static void lp_crystal_pass(uint8_t *rgba, int w, int h, const lp_crystal *c, const lp_rig *rig) {
    int b[4];
    lp_clip(c->cx - c->rad - 1.0f, c->cy - c->rad - 1.0f, c->cx + c->rad + 1.0f, c->cy + c->rad + 1.0f, w, h, b);
    if (b[0] < b[2] && b[1] < b[3]) {
        int cxs = (int)floorf(c->cx - 0.5f), cys = (int)floorf(c->cy - 0.5f);
        int rx = (cxs - b[0]) > (b[2] - 2 - cxs) ? (cxs - b[0]) : (b[2] - 2 - cxs);
        int ry = (cys - b[1]) > (b[3] - 2 - cys) ? (cys - b[1]) : (b[3] - 2 - cys);
        /* Concentric square shells outside-in around the 2x2 core prevent feedback. */
        for (int r = (rx > ry ? rx : ry); r >= 1; --r) {
            int ye[2] = {cys - r, cys + 1 + r}, xe[2] = {cxs - r, cxs + 1 + r};
            for (int e = 0; e < 2; ++e) {
                if (ye[e] >= b[1] && ye[e] < b[3]) {
                    int lx0 = (cxs - r) > b[0] ? (cxs - r) : b[0];
                    int lx1 = (cxs - 1) < (b[2] - 1) ? (cxs - 1) : (b[2] - 1);
                    int rx0 = (cxs + 2) > b[0] ? (cxs + 2) : b[0];
                    int rx1 = (cxs + 1 + r) < (b[2] - 1) ? (cxs + 1 + r) : (b[2] - 1);
                    lp_sweep(rgba, w, h, lx0, ye[e], 1, 0, lx1 - lx0 + 1, c, rig);
                    lp_sweep(rgba, w, h, rx1, ye[e], -1, 0, rx1 - rx0 + 1, c, rig);
                    lp_pair(rgba, w, h, cxs, ye[e], cxs + 1, ye[e], b, c, rig);
                }
            }
            for (int e = 0; e < 2; ++e) {
                if (xe[e] >= b[0] && xe[e] < b[2]) {
                    int ty0 = (cys - r + 1) > b[1] ? (cys - r + 1) : b[1];
                    int ty1 = (cys - 1) < (b[3] - 1) ? (cys - 1) : (b[3] - 1);
                    int by0 = (cys + 2) > b[1] ? (cys + 2) : b[1];
                    int by1 = (cys + r) < (b[3] - 1) ? (cys + r) : (b[3] - 1);
                    lp_sweep(rgba, w, h, xe[e], ty0, 0, 1, ty1 - ty0 + 1, c, rig);
                    lp_sweep(rgba, w, h, xe[e], by1, 0, -1, by1 - by0 + 1, c, rig);
                    lp_pair(rgba, w, h, xe[e], cys, xe[e], cys + 1, b, c, rig);
                }
            }
        }
        uint8_t core[4][4];
        bool ok[4];
        int cx4[4] = {cxs, cxs + 1, cxs, cxs + 1}, cy4[4] = {cys, cys, cys + 1, cys + 1};
        for (int k = 0; k < 4; ++k) {
            ok[k] = cx4[k] >= b[0] && cx4[k] < b[2] && cy4[k] >= b[1] && cy4[k] < b[3] &&
                    lp_crystal_px(rgba, w, h, cx4[k], cy4[k], c, rig, core[k]);
        }
        for (int k = 0; k < 4; ++k) {
            if (ok[k]) {
                lp_put(rgba, w, cx4[k], cy4[k], core[k]);
            }
        }
    }
    lp_clip(c->cx - c->rad * 1.18f, c->cy - c->rad * 1.18f, c->cx + c->rad * 1.18f, c->cy + c->rad * 1.18f, w, h, b);
    for (int y = b[1]; y < b[3]; ++y) {
        float qy = ((float)y + 0.5f - c->cy) / c->rad;
        for (int x = b[0]; x < b[2]; ++x) {
            float qx = ((float)x + 0.5f - c->cx) / c->rad, r2 = qx * qx + qy * qy;
            float r = r2 < 1.18f * 1.18f ? sqrtf(r2) : 2.0f;
            if (r >= 1.18f || (r - 1.0f) * c->rad <= 0.85f) {
                continue;
            }
            uint8_t px[4];
            lp_pack(lp_crystal_outer(lp_read(rgba + ((size_t)y * (size_t)w + (size_t)x) * 4u), qx, qy, r, c->rim, rig),
                    px);
            lp_put(rgba, w, x, y, px);
        }
    }
}

static lp_rgb lp_knob_dial(lp_rgb bg, float qx, float qy, float r, float rel, lp_rgb wc, const lp_knob *k,
                           const lp_rig *rig) {
    float arc_t = (rel + 0.75f * LP_PI) / (1.5f * LP_PI);
    float sx = qx + rig->lkx * 0.09f, sy = qy + rig->lky * 0.09f;
    float sh = 1.0f - lp_sstep(0.94f, 1.26f, sqrtf(sx * sx + sy * sy));
    float act = (1.0f - lp_sstep(0.73f * LP_PI, 0.78f * LP_PI, fabsf(rel))) *
                (1.0f - lp_sstep(k->ang - 0.06f, k->ang + 0.03f, arc_t));
    lp_rgb col = lp_madd(lp_mul(bg, 1.0f - (0.62f - 0.10f * k->prs) * sh * sh), wc,
                         lp_bell((r - 1.04f) * 6.5f) * (1.0f - lp_sstep(1.24f, 1.42f, r)) *
                             (0.045f + 0.065f * act + 0.09f * k->hov + 0.14f * k->prs));
    if (fabsf(rel) <= 0.75f * LP_PI) {
        float tm = 1.0f - lp_sstep(0.008f, 0.028f + 1.0f / k->rad, fabsf(r - 1.15f));
        lp_rgb tc = lp_mix((lp_rgb){0.06f, 0.065f, 0.075f}, lp_mul(wc, 0.65f + 0.35f * k->hov + 0.45f * k->prs),
                           1.0f - lp_sstep(k->ang - 0.005f, k->ang + 0.015f, arc_t));
        col = lp_mix(col, tc, tm * 0.85f);
    }
    float idx = lp_clamp(floorf(arc_t * 10.0f + 0.5f), 0.0f, 10.0f);
    float maj = (idx < 0.5f || fabsf(idx - 5.0f) < 0.5f || idx > 9.5f) ? 1.0f : 0.0f;
    float thw = fmaxf(0.75f, (0.018f + 0.009f * maj) * k->rad), r_out = 1.29f + 0.06f * maj;
    float tm = (1.0f - lp_sstep(thw - 0.6f, thw + 0.6f, fabsf(rel - (-0.75f + 0.15f * idx) * LP_PI) * r * k->rad)) *
               lp_sstep(1.16f, 1.20f, r) * (1.0f - lp_sstep(r_out - 0.02f, r_out + 0.02f, r));
    if (tm > 0.001f) {
        lp_rgb lc = lp_mul(lp_mix(wc, (lp_rgb){1.0f, 0.94f, 0.84f}, 0.45f), 0.95f + 0.35f * k->hov + 0.45f * k->prs);
        col = lp_mix(col, lp_mix((lp_rgb){0.22f, 0.24f, 0.28f}, lc, idx * 0.1f <= k->ang + 0.005f ? 1.0f : 0.0f), tm);
    }
    return col;
}

static lp_rgb lp_knob_body(lp_rgb col, float qx, float qy, float r, float phi, lp_rgb wc, const lp_knob *k,
                           const lp_rig *rig) {
    float urx = r > 1e-4f ? qx / r : 0.0f, ury = r > 1e-4f ? qy / r : -1.0f;
    float bc = fabsf(cosf(phi - (-2.25f + rig->yaw))), bfly = bc * bc * bc, nx, ny, nz, sp, sg0;
    lp_rgb alb;
    if (r >= 0.90f) {
        float kn = 0.5f + 0.5f * cosf(42.0f * (phi - k->theta)) * lp_sstep(10.0f, 26.0f, k->rad);
        nx = urx * (0.78f + 0.12f * kn);
        ny = ury * (0.78f + 0.12f * kn);
        nz = 0.52f;
        alb = lp_mul((lp_rgb){0.022f, 0.024f, 0.028f}, 0.78f + 0.44f * kn);
        sp = 18.0f / rig->rough;
        sg0 = 0.18f;
    } else if (r >= 0.79f) {
        float bt = (r - 0.79f) * (1.0f / 0.11f);
        nx = urx * (0.30f + 0.42f * bt);
        ny = ury * (0.30f + 0.42f * bt);
        nz = 0.84f - 0.16f * bt;
        alb = (lp_rgb){0.055f, 0.060f, 0.068f};
        sp = 42.0f / rig->rough;
        sg0 = 0.62f;
    } else {
        nx = qx * (0.14f - 0.06f * k->prs);
        ny = qy * (0.14f - 0.06f * k->prs);
        nz = 0.985f;
        float bm = (0.88f + 0.18f * (1.0f - r)) *
                   (1.0f + k->brush * (0.32f * bfly + 0.035f * sinf(r * fminf(96.0f, k->rad * 1.4f))));
        alb = lp_mul((lp_rgb){0.028f, 0.031f, 0.036f}, bm);
        sp = 18.0f / rig->rough;
        sg0 = 0.16f + 0.14f * k->brush * bfly;
    }
    float in = 1.0f / sqrtf(nx * nx + ny * ny + nz * nz);
    nx *= in;
    ny *= in;
    nz *= in;
    float ihk = 1.0f / sqrtf(rig->lkx * rig->lkx + rig->lky * rig->lky + (rig->lkz + 1.0f) * (rig->lkz + 1.0f));
    float ihf = 1.0f / sqrtf(rig->lfx * rig->lfx + rig->lfy * rig->lfy + (rig->lfz + 1.0f) * (rig->lfz + 1.0f));
    float nl_k = fmaxf(0.0f, nx * rig->lkx + ny * rig->lky + nz * rig->lkz);
    float nl_f = fmaxf(0.0f, nx * rig->lfx + ny * rig->lfy + nz * rig->lfz);
    float nh_k = fmaxf(0.0f, (nx * rig->lkx + ny * rig->lky + nz * (rig->lkz + 1.0f)) * ihk);
    float nh_f = fmaxf(0.0f, (nx * rig->lfx + ny * rig->lfy + nz * (rig->lfz + 1.0f)) * ihf);
    float sg = sg0 * (1.0f + 0.25f * k->hov);
    lp_rgb met = {alb.r * (0.28f + 0.95f * nl_k * rig->c_key.r + 0.55f * nl_f * rig->c_fill.r),
                  alb.g * (0.28f + 0.95f * nl_k * rig->c_key.g + 0.55f * nl_f * rig->c_fill.g),
                  alb.b * (0.28f + 0.95f * nl_k * rig->c_key.b + 0.55f * nl_f * rig->c_fill.b)};
    met = lp_madd(lp_madd(met, rig->c_key, lp_pow(nh_k, sp) * sg), rig->c_fill, lp_pow(nh_f, sp) * 0.45f * sg);
    float bev = (lp_bell((r - 0.80f) * 38.0f) * 0.26f + lp_bell((r - 0.90f) * 34.0f) * 0.18f) *
                (0.45f + 0.55f * nl_k + 0.45f * k->hov + 0.55f * k->prs);
    met = lp_madd(met, lp_mix((lp_rgb){0.85f, 0.88f, 0.94f}, wc, 0.35f + 0.35f * k->prs), bev);
    met = lp_madd(met, wc,
                  (0.08f + 0.92f * lp_pow5(1.0f - fmaxf(0.0f, nz))) * (0.045f + 0.08f * k->hov + 0.12f * k->prs));
    float proj = qx * k->dx + qy * k->dy, dp = proj - lp_clamp(proj, 0.24f, 0.72f);
    float lat = fabsf(qx * (-k->dy) + qy * k->dx), d_ind = sqrtf(dp * dp + lat * lat) * k->rad;
    float ihw = fmaxf(1.1f, 0.048f * k->rad);
    met = lp_mul(met, 1.0f - 0.72f * (1.0f - lp_sstep(ihw + 0.4f, ihw + 2.0f, d_ind)));
    lp_rgb ic = lp_mul(lp_mix((lp_rgb){1.0f, 0.94f, 0.84f}, wc, 0.32f + 0.38f * k->prs),
                       0.95f + 0.35f * k->hov + 0.45f * k->prs);
    return lp_mix(col, lp_mix(met, ic, 1.0f - lp_sstep(ihw - 0.65f, ihw + 0.65f, d_ind)),
                  lp_sstep(-0.75f, 0.75f, (1.0f - r) * k->rad));
}

static void lp_knob_pass(uint8_t *rgba, int w, int h, const float p0[4], const float p1[4], const lp_rig *rig) {
    if (!lp_ok(p0)) {
        return;
    }
    float rad = lp_rad(p0[2], (float)(w > h ? w : h)), pad = rad * 1.42f;
    if (p0[0] + pad < 0.0f || p0[0] - pad >= (float)w || p0[1] + pad < 0.0f || p0[1] - pad >= (float)h) {
        return;
    }
    float ang = lp_clamp(lp_fin(p0[3], 0.5f), 0.0f, 1.0f), theta = (-1.25f + 1.5f * ang) * LP_PI;
    lp_knob k = {p0[0],
                 p0[1],
                 rad,
                 ang,
                 lp_clamp(lp_fin(p1[0], 0.0f), 0.0f, 2.0f),
                 lp_clamp(lp_fin(p1[1], 0.0f), 0.0f, 1.0f),
                 lp_clamp(lp_fin(p1[2], 0.0f), 0.0f, 1.0f),
                 theta,
                 cosf(theta),
                 sinf(theta)};
    lp_rgb wc = lp_mix((lp_rgb){1.0f, 0.44f, 0.12f}, rig->c_key, 0.45f);
    int b[4];
    lp_clip(k.cx - pad, k.cy - pad, k.cx + pad, k.cy + pad, w, h, b);
    for (int y = b[1]; y < b[3]; ++y) {
        float qy = ((float)y + 0.5f - k.cy) / k.rad;
        for (int x = b[0]; x < b[2]; ++x) {
            float qx = ((float)x + 0.5f - k.cx) / k.rad, r2 = qx * qx + qy * qy;
            if (r2 >= 1.42f * 1.42f) {
                continue;
            }
            float r = sqrtf(r2), phi = atan2f(qy, qx), rel = phi + 0.5f * LP_PI;
            rel = rel > LP_PI ? rel - LP_TAU : (rel < -LP_PI ? rel + LP_TAU : rel);
            lp_rgb c =
                lp_knob_dial(lp_read(rgba + ((size_t)y * (size_t)w + (size_t)x) * 4u), qx, qy, r, rel, wc, &k, rig);
            if ((r - 1.0f) * k.rad <= 0.85f) {
                c = lp_knob_body(c, qx, qy, r, phi, wc, &k, rig);
            }
            uint8_t px[4];
            lp_pack(c, px);
            lp_put(rgba, w, x, y, px);
        }
    }
}

bool gw_loupe_point(const gw_uniforms *u, float px, float py, float *out_x, float *out_y) {
    float wx = px, wy = py;
    bool hit = false;
    if (u != NULL && isfinite(px) && isfinite(py)) {
        int nc = lp_cnt(u->params[LP_COUNT_SLOT][0]);
        float sx = lp_fin(u->params[0][0], 0.0f), sy = lp_fin(u->params[0][1], 0.0f);
        float max_dim = (sx > sy ? sx : sy) > 64.0f ? (sx > sy ? sx : sy) : 1920.0f;
        for (int i = nc - 1; i >= 0; --i) {
            const float *p0 = u->params[LP_CRYSTAL_BASE + i * 2];
            if (!lp_ok(p0)) {
                continue;
            }
            float rad = lp_rad(p0[2], max_dim), dx = wx - p0[0], dy = wy - p0[1];
            float r2 = (dx * dx + dy * dy) / (rad * rad);
            if (r2 < 1.0f) {
                float k = lp_dome_scale(r2, p0[3]);
                if (k < 1.0f) {
                    wx = p0[0] + dx * k;
                    wy = p0[1] + dy * k;
                    hit = true;
                }
            }
        }
        if (hit && sx > 1.0f && sy > 1.0f) {
            wx = lp_clamp(wx, 0.5f, sx - 0.5f);
            wy = lp_clamp(wy, 0.5f, sy - 0.5f);
        }
    }
    if (out_x != NULL) {
        *out_x = wx;
    }
    if (out_y != NULL) {
        *out_y = wy;
    }
    return hit;
}

void gw_loupe(int w, int h, const gw_uniforms *u, uint8_t *rgba) {
    if (w <= 0 || h <= 0 || u == NULL || rgba == NULL || (uint64_t)w > (uint64_t)SIZE_MAX / 4u ||
        (uint64_t)h > ((uint64_t)SIZE_MAX / 4u) / (uint64_t)w) {
        return;
    }
    int nc = lp_cnt(u->params[LP_COUNT_SLOT][0]), nk = lp_cnt(u->params[LP_COUNT_SLOT][1]);
    if (nc == 0 && nk == 0) {
        return;
    }
    lp_rig rig = lp_light_rig(u);
    float max_dim = (float)(w > h ? w : h);
    for (int i = 0; i < nc; ++i) {
        const float *p0 = u->params[LP_CRYSTAL_BASE + i * 2], *p1 = u->params[LP_CRYSTAL_BASE + i * 2 + 1];
        if (!lp_ok(p0)) {
            continue;
        }
        float rad = lp_rad(p0[2], max_dim), pad = rad * 1.18f;
        if (p0[0] + pad < 0.0f || p0[0] - pad >= (float)w || p0[1] + pad < 0.0f || p0[1] - pad >= (float)h) {
            continue;
        }
        lp_crystal c = {p0[0],
                        p0[1],
                        rad,
                        lp_clamp(lp_fin(p0[3], 0.0f), 0.0f, 2.0f),
                        lp_clamp(lp_fin(p1[0], 0.0f), 0.0f, 2.0f),
                        lp_clamp(lp_fin(p1[1], 0.0f), 0.0f, 2.0f),
                        lp_clamp(lp_fin(p1[2], 0.0f), 0.0f, 2.0f)};
        lp_crystal_pass(rgba, w, h, &c, &rig);
    }
    for (int i = 0; i < nk; ++i) {
        lp_knob_pass(rgba, w, h, u->params[LP_KNOB_BASE + i * 2], u->params[LP_KNOB_BASE + i * 2 + 1], &rig);
    }
}
