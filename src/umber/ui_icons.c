#include "ui_icons.h"

#include <umber-shell/media.h>

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float minf(float a, float b) {
    return a < b ? a : b;
}

static inline float maxf(float a, float b) {
    return a > b ? a : b;
}

static inline uint8_t f_to_u8(float v) {
    float c = clampf(v, 0.0f, 1.0f) * 255.0f + 0.5f;
    return (uint8_t)(c > 255.0f ? 255.0f : c);
}

static inline void unpack_u32(uint32_t col, float out[4]) {
    out[0] = (float)(col & 0xFFU) / 255.0f;
    out[1] = (float)((col >> 8) & 0xFFU) / 255.0f;
    out[2] = (float)((col >> 16) & 0xFFU) / 255.0f;
    out[3] = (float)((col >> 24) & 0xFFU) / 255.0f;
}

/* ==================== Analytical 2D SDF Primitives ==================== */

static inline float sd_circle(float px, float py, float cx, float cy, float r) {
    float dx = px - cx;
    float dy = py - cy;
    return sqrtf(dx * dx + dy * dy) - r;
}

static inline float sd_ellipse_approx(float px, float py, float cx, float cy, float rx, float ry) {
    float dx = (px - cx) / rx;
    float dy = (py - cy) / ry;
    float k0 = sqrtf(dx * dx + dy * dy);
    if (k0 < 1e-6f) return -minf(rx, ry);
    float gx = dx / rx;
    float gy = dy / ry;
    float k1 = sqrtf(gx * gx + gy * gy);
    return k0 * (k0 - 1.0f) / (k1 > 1e-6f ? k1 : 1.0f);
}

static inline float sd_segment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = denom > 1e-8f ? clampf((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

static inline float sd_rrect(float px, float py, float x, float y, float w, float h, float r) {
    float hx = w * 0.5f;
    float hy = h * 0.5f;
    float cx = x + hx;
    float cy = y + hy;
    float rad = minf(r, minf(hx, hy));
    float qx = fabsf(px - cx) - hx + rad;
    float qy = fabsf(py - cy) - hy + rad;
    float ox = maxf(qx, 0.0f);
    float oy = maxf(qy, 0.0f);
    return sqrtf(ox * ox + oy * oy) + minf(maxf(qx, qy), 0.0f) - rad;
}

/* Exact signed distance to a simple closed polygon (negative inside, positive outside). */
static float sd_polygon(float px, float py, const float *vx, const float *vy, int n) {
    float d2 = 1e18f;
    float sign = 1.0f;
    for (int i = 0, j = n - 1; i < n; j = i, ++i) {
        float ex = vx[j] - vx[i];
        float ey = vy[j] - vy[i];
        float wx = px - vx[i];
        float wy = py - vy[i];
        float denom = ex * ex + ey * ey;
        float t = denom > 1e-8f ? clampf((wx * ex + wy * ey) / denom, 0.0f, 1.0f) : 0.0f;
        float bx = wx - ex * t;
        float by = wy - ey * t;
        float cand = bx * bx + by * by;
        if (cand < d2) d2 = cand;

        bool c1 = (py >= vy[i]);
        bool c2 = (py < vy[j]);
        bool c3 = (ex * wy > ey * wx);
        if ((c1 && c2 && c3) || (!c1 && !c2 && !c3)) {
            sign = -sign;
        }
    }
    return sign * sqrtf(d2);
}

/* Qt drawArc convention: start_deg CCW from +X (3 o'clock), sweep_deg CCW positive, screen Y down. */
static float sd_arc_ccw(float px, float py, float cx, float cy, float r,
                        float start_deg, float sweep_deg) {
    float dx = px - cx;
    float dy = -(py - cy); /* flip to mathematical Y-up for Qt CCW convention */
    float ang = atan2f(dy, dx) * (float)(180.0 / M_PI);
    float rel = fmodf(ang - start_deg, 360.0f);
    if (rel < 0.0f) rel += 360.0f;

    if (rel <= sweep_deg) {
        return fabsf(sqrtf(dx * dx + dy * dy) - r);
    }
    float a0 = start_deg * (float)(M_PI / 180.0);
    float a1 = (start_deg + sweep_deg) * (float)(M_PI / 180.0);
    float x0 = cx + cosf(a0) * r, y0 = cy - sinf(a0) * r;
    float x1 = cx + cosf(a1) * r, y1 = cy - sinf(a1) * r;
    float d0 = hypotf(px - x0, py - y0);
    float d1 = hypotf(px - x1, py - y1);
    return minf(d0, d1);
}

static float sd_quad_bezier(float px, float py,
                            float x0, float y0, float x1, float y1, float x2, float y2) {
    float best = 1e18f;
    float prev_x = x0, prev_y = y0;
    const int steps = 12;
    for (int i = 1; i <= steps; ++i) {
        float t = (float)i / (float)steps;
        float it = 1.0f - t;
        float nx = it * it * x0 + 2.0f * it * t * x1 + t * t * x2;
        float ny = it * it * y0 + 2.0f * it * t * y1 + t * t * y2;
        float d = sd_segment(px, py, prev_x, prev_y, nx, ny);
        if (d < best) best = d;
        prev_x = nx;
        prev_y = ny;
    }
    return best;
}

static float sd_cubic_bezier(float px, float py,
                             float x0, float y0, float x1, float y1,
                             float x2, float y2, float x3, float y3) {
    float best = 1e18f;
    float prev_x = x0, prev_y = y0;
    const int steps = 16;
    for (int i = 1; i <= steps; ++i) {
        float t = (float)i / (float)steps;
        float it = 1.0f - t;
        float it2 = it * it;
        float t2 = t * t;
        float nx = it2 * it * x0 + 3.0f * it2 * t * x1 + 3.0f * it * t2 * x2 + t2 * t * x3;
        float ny = it2 * it * y0 + 3.0f * it2 * t * y1 + 3.0f * it * t2 * y2 + t2 * t * y3;
        float d = sd_segment(px, py, prev_x, prev_y, nx, ny);
        if (d < best) best = d;
        prev_x = nx;
        prev_y = ny;
    }
    return best;
}

/* Smooth analytical heart SDF (IQ), centered at (cx, cy) with optical height ~scale. */
static float sd_heart(float px, float py, float cx, float cy, float scale) {
    float x = fabsf((px - cx) / scale);
    float y = (cy - py) / scale + 0.55f;
    float d;
    if (y + x > 1.0f) {
        float dx = x - 0.25f;
        float dy = y - 0.75f;
        d = sqrtf(dx * dx + dy * dy) - 0.35355339f;
    } else {
        float d1x = x, d1y = y - 1.0f;
        float m = 0.5f * maxf(x + y, 0.0f);
        float d2x = x - m, d2y = y - m;
        float l1 = d1x * d1x + d1y * d1y;
        float l2 = d2x * d2x + d2y * d2y;
        d = sqrtf(minf(l1, l2)) * ((x - y) >= 0.0f ? 1.0f : -1.0f);
    }
    return d * scale;
}

/* Exact 10-vertex 5-pointed star polygon matching StarRating.cpp:
 * outerRadius = min(w, h) / 2, innerRadius = outerRadius * 0.48, angles (-90 + i * 36) deg. */
static void make_star_verts(float cx, float cy, float outer_r, float vx[10], float vy[10]) {
    float inner_r = outer_r * 0.48f;
    for (int i = 0; i < 10; ++i) {
        float ang = (-90.0f + (float)i * 36.0f) * (float)(M_PI / 180.0);
        float rad = (i % 2 == 0) ? outer_r : inner_r;
        vx[i] = cx + cosf(ang) * rad;
        vy[i] = cy + sinf(ang) * rad;
    }
}

/* Premultiplied Porter-Duff over on float4 (r,g,b straight, a alpha) for clean multi-layer compositing. */
static inline void over_straight(float dst[4], float sr, float sg, float sb, float sa) {
    if (sa <= 0.0f) return;
    float da = dst[3];
    float out_a = sa + da * (1.0f - sa);
    if (out_a <= 1e-6f) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
        return;
    }
    dst[0] = (sr * sa + dst[0] * da * (1.0f - sa)) / out_a;
    dst[1] = (sg * sa + dst[1] * da * (1.0f - sa)) / out_a;
    dst[2] = (sb * sa + dst[2] * da * (1.0f - sa)) / out_a;
    dst[3] = out_a;
}

/* Upload a single-channel alpha mask as pure white RGB + alpha (prevents bilinear dark halos!). */
static void upload_white_mask(mzt_renderer *r, uint32_t slot, int sz, const float *alpha_buf) {
    uint8_t *rgba = (uint8_t *)malloc((size_t)sz * (size_t)sz * 4U);
    if (rgba == NULL) return;
    int n = sz * sz;
    for (int i = 0; i < n; ++i) {
        rgba[i * 4 + 0] = 255U;
        rgba[i * 4 + 1] = 255U;
        rgba[i * 4 + 2] = 255U;
        rgba[i * 4 + 3] = f_to_u8(alpha_buf[i]);
    }
    (void)mzt_renderer_set_image(r, slot, sz, sz, rgba);
    free(rgba);
}

/* ==================== Exact DPI Physical Pixel & Bar Helpers ==================== */

int mzt_icon_phys_px(float logical_px, float dpi_scale) {
    if (!isfinite(logical_px) || logical_px <= 0.0f) return 1;
    float s = (isfinite(dpi_scale) && dpi_scale > 0.0f) ? dpi_scale : 1.0f;
    int px = (int)floorf(logical_px * s + 0.5f);
    return px < 1 ? 1 : px;
}

int mzt_cover_bucket_px(int phys_px) {
    if (phys_px <= 0) return 256;
    if (phys_px <= 24) return 24;
    if (phys_px <= 32) return 32;
    if (phys_px <= 48) return 48;
    if (phys_px <= 64) return 64;
    if (phys_px <= 96) return 96;
    if (phys_px <= 192) return 192;
    if (phys_px <= 256) return 256;
    return 512;
}

/* Axis-aligned horizontal capsule covering exact integer pixel rows [y_row, y_row + bar_h). */
static inline float sd_hbar_phys(float px, float py, float x0, float x1, int y_row, int bar_h) {
    float hy = (float)bar_h * 0.5f;
    float cy = (float)y_row + hy;
    float ax = x0 + hy;
    float bx = x1 - hy;
    if (bx < ax) {
        ax = bx = (x0 + x1) * 0.5f;
    }
    return sd_segment(px, py, ax, cy, bx, cy) - hy;
}

/* Axis-aligned vertical capsule covering exact integer pixel cols [x_col, x_col + bar_w). */
static inline float sd_vbar_phys(float px, float py, int x_col, int bar_w, float y0, float y1) {
    float hx = (float)bar_w * 0.5f;
    float cx = (float)x_col + hx;
    float ay = y0 + hx;
    float by = y1 - hx;
    if (by < ay) {
        ay = by = (y0 + y1) * 0.5f;
    }
    return sd_segment(px, py, cx, ay, cx, by) - hx;
}

/* ==================== Individual DPI-Exact Icon Rasterizers ==================== */

/* Helper: analytical SDF to coverage in [0, 1] for a shape rasterized at DPR = sz / logical. */
static inline float sdf_cov(float d_logical, float dpr) {
    return clampf(0.5f - d_logical * dpr, 0.0f, 1.0f);
}

static void upload_white_mask_u8(mzt_renderer *r, uint32_t slot, int w, int h, const uint8_t *alpha) {
    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4U);
    if (rgba == NULL) return;
    int n = w * h;
    for (int i = 0; i < n; ++i) {
        rgba[i * 4 + 0] = 255U;
        rgba[i * 4 + 1] = 255U;
        rgba[i * 4 + 2] = 255U;
        rgba[i * 4 + 3] = alpha[i];
    }
    (void)mzt_renderer_set_image(r, slot, w, h, rgba);
    free(rgba);
}

void mzt_icon_raster_nav_queue_alpha(int sz, uint8_t *out_alpha) {
    if (sz <= 0 || out_alpha == NULL) return;
    int bar_h = (int)floorf((float)sz * (1.45f / 16.0f) + 0.5f);
    if (bar_h < 1) bar_h = 1;
    int pitch = (int)floorf((float)sz * (4.2f / 16.0f) + 0.5f);
    if (pitch < bar_h + 1) pitch = bar_h + 1;
    while (2 * pitch + bar_h > sz && pitch > bar_h + 1) {
        pitch--;
    }
    int total_span = 2 * pitch + bar_h;
    int y0 = (sz - total_span) / 2;
    if (y0 < 0) y0 = 0;
    int y1 = y0 + pitch;
    int y2 = y0 + 2 * pitch;

    int pad_x = (int)floorf((float)sz * (1.6f / 16.0f) + 0.5f);
    if (pad_x < 1 && sz >= 8) pad_x = 1;
    float x_left = (float)pad_x;
    float x_right = (float)(sz - pad_x);
    float x_short = (float)floorf((float)sz * (10.2f / 16.0f) + 0.5f);
    if (x_short <= x_left + (float)bar_h) x_short = x_right;

    for (int y = 0; y < sz; ++y) {
        float py = (float)y + 0.5f;
        for (int x = 0; x < sz; ++x) {
            float px = (float)x + 0.5f;
            float d = minf(sd_hbar_phys(px, py, x_left, x_right, y0, bar_h),
                      minf(sd_hbar_phys(px, py, x_left, x_right, y1, bar_h),
                           sd_hbar_phys(px, py, x_left, x_short, y2, bar_h)));
            out_alpha[y * sz + x] = f_to_u8(clampf(0.5f - d, 0.0f, 1.0f));
        }
    }
}

static void raster_star_mask(mzt_renderer *r, uint32_t slot, int sz) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    float vx[10], vy[10];
    float half = (float)sz * 0.5f;
    float outer_r = (float)sz * 0.485f;
    make_star_verts(half, half, outer_r, vx, vy);
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float px = (float)x + off[sx];
                    float py = (float)y + off[sy];
                    float d = sd_polygon(px, py, vx, vy, 10);
                    cov += clampf(0.5f - d, 0.0f, 1.0f);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, sz, buf);
    free(buf);
}

static void raster_star_half_colored(mzt_renderer *r, uint32_t slot, int sz, uint32_t fill_col, uint32_t empty_col) {
    if (sz <= 0) return;
    uint8_t *rgba = (uint8_t *)calloc((size_t)sz * (size_t)sz, 4U);
    if (rgba == NULL) return;
    float fc[4], ec[4];
    unpack_u32(fill_col, fc);
    unpack_u32(empty_col, ec);
    float vx[10], vy[10];
    float half = (float)sz * 0.5f;
    float outer_r = (float)sz * 0.485f;
    make_star_verts(half, half, outer_r, vx, vy);
    static const float off[2] = {0.25f, 0.75f};

    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float pr = 0.0f, pg = 0.0f, pb = 0.0f, pa = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float px = (float)x + off[sx];
                    float py = (float)y + off[sy];
                    float d = sd_polygon(px, py, vx, vy, 10);
                    float c = clampf(0.5f - d, 0.0f, 1.0f);
                    if (c <= 0.0f) continue;
                    const float *sc = (px < half) ? fc : ec;
                    float a = sc[3] * c;
                    pr += sc[0] * a;
                    pg += sc[1] * a;
                    pb += sc[2] * a;
                    pa += a;
                }
            }
            pa *= 0.25f;
            int idx = (y * sz + x) * 4;
            if (pa > 1e-5f) {
                rgba[idx + 0] = f_to_u8((pr * 0.25f) / pa);
                rgba[idx + 1] = f_to_u8((pg * 0.25f) / pa);
                rgba[idx + 2] = f_to_u8((pb * 0.25f) / pa);
                rgba[idx + 3] = f_to_u8(pa);
            } else {
                const float *bc = ((float)x + 0.5f < half) ? fc : ec;
                rgba[idx + 0] = f_to_u8(bc[0]);
                rgba[idx + 1] = f_to_u8(bc[1]);
                rgba[idx + 2] = f_to_u8(bc[2]);
                rgba[idx + 3] = 0U;
            }
        }
    }
    (void)mzt_renderer_set_image(r, slot, sz, sz, rgba);
    free(rgba);
}

static void raster_star_strips(mzt_renderer *r, uint32_t base_slot, int step_px, int sz,
                               uint32_t fill_col, uint32_t empty_col) {
    if (r == NULL || sz <= 0 || step_px < sz) return;
    int strip_w = 4 * step_px + sz;
    size_t tile_bytes = (size_t)sz * (size_t)sz * 4U;
    uint8_t *t_full = (uint8_t *)calloc(1U, tile_bytes);
    uint8_t *t_half = (uint8_t *)calloc(1U, tile_bytes);
    uint8_t *t_empty = (uint8_t *)calloc(1U, tile_bytes);
    uint8_t *strip = (uint8_t *)calloc((size_t)strip_w * (size_t)sz, 4U);
    if (t_full == NULL || t_half == NULL || t_empty == NULL || strip == NULL) {
        free(strip);
        free(t_empty);
        free(t_half);
        free(t_full);
        return;
    }

    float fc[4], ec[4];
    unpack_u32(fill_col, fc);
    unpack_u32(empty_col, ec);
    uint8_t fr = f_to_u8(fc[0]), fg = f_to_u8(fc[1]), fb = f_to_u8(fc[2]);
    uint8_t er = f_to_u8(ec[0]), eg = f_to_u8(ec[1]), eb = f_to_u8(ec[2]);

    float vx[10], vy[10];
    float half = (float)sz * 0.5f;
    float outer_r = (float)sz * 0.485f;
    make_star_verts(half, half, outer_r, vx, vy);
    static const float off[2] = {0.25f, 0.75f};

    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            float pr = 0.0f, pg = 0.0f, pb = 0.0f, pa = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float px = (float)x + off[sx];
                    float py = (float)y + off[sy];
                    float d = sd_polygon(px, py, vx, vy, 10);
                    float c = clampf(0.5f - d, 0.0f, 1.0f);
                    cov += c;
                    if (c > 0.0f) {
                        const float *sc = (px < half) ? fc : ec;
                        float a = sc[3] * c;
                        pr += sc[0] * a;
                        pg += sc[1] * a;
                        pb += sc[2] * a;
                        pa += a;
                    }
                }
            }
            cov *= 0.25f;
            pa *= 0.25f;
            int idx = (y * sz + x) * 4;

            uint8_t ca = f_to_u8(cov);
            float qcov = (float)ca / 255.0f;

            t_full[idx + 0] = fr;
            t_full[idx + 1] = fg;
            t_full[idx + 2] = fb;
            t_full[idx + 3] = f_to_u8(qcov * fc[3]);

            t_empty[idx + 0] = er;
            t_empty[idx + 1] = eg;
            t_empty[idx + 2] = eb;
            t_empty[idx + 3] = f_to_u8(qcov * ec[3]);

            if (pa > 1e-5f) {
                t_half[idx + 0] = f_to_u8((pr * 0.25f) / pa);
                t_half[idx + 1] = f_to_u8((pg * 0.25f) / pa);
                t_half[idx + 2] = f_to_u8((pb * 0.25f) / pa);
                t_half[idx + 3] = f_to_u8(pa);
            } else {
                const float *bc = ((float)x + 0.5f < half) ? fc : ec;
                t_half[idx + 0] = f_to_u8(bc[0]);
                t_half[idx + 1] = f_to_u8(bc[1]);
                t_half[idx + 2] = f_to_u8(bc[2]);
                t_half[idx + 3] = 0U;
            }
        }
    }

    for (int hs = 0; hs <= 10; ++hs) {
        memset(strip, 0, (size_t)strip_w * (size_t)sz * 4U);
        for (int s = 0; s < 5; ++s) {
            const uint8_t *src = (hs >= (s + 1) * 2) ? t_full
                               : ((hs >= s * 2 + 1) ? t_half : t_empty);
            int x0 = s * step_px;
            for (int y = 0; y < sz; ++y) {
                memcpy(strip + ((size_t)y * (size_t)strip_w + (size_t)x0) * 4U,
                       src + (size_t)y * (size_t)sz * 4U,
                       (size_t)sz * 4U);
            }
        }
        (void)mzt_renderer_set_image(r, base_slot + (uint32_t)hs, strip_w, sz, strip);
    }

    free(strip);
    free(t_empty);
    free(t_half);
    free(t_full);
}

static void raster_heart(mzt_renderer *r, uint32_t slot, int sz, bool filled) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    float dpr = (float)sz / 18.0f;
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float d = sd_heart(lx, ly, 9.0f, 9.2f, 11.4f);
                    float dist = filled ? d : (fabsf(d) - 0.68f);
                    cov += sdf_cov(dist, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, sz, buf);
    free(buf);
}

static void raster_dislike(mzt_renderer *r, uint32_t slot, int sz) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    float dpr = (float)sz / 18.0f;
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float ring = fabsf(sd_circle(lx, ly, 9.0f, 9.0f, 6.2f)) - 0.68f;
                    float slash = sd_segment(lx, ly, 4.7f, 13.3f, 13.3f, 4.7f) - 0.68f;
                    cov += sdf_cov(minf(ring, slash), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, sz, buf);
    free(buf);
}

static void raster_chevron(mzt_renderer *r, uint32_t slot, int sz, int dir) {
    /* dir: 0=down, 1=right, 2=up_arrow, 3=up, 4=left */
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    float dpr = (float)sz / 14.0f;
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float d = 1e6f;
                    if (dir == 0) {
                        d = minf(sd_segment(lx, ly, 3.2f, 5.2f, 7.0f, 9.0f),
                                 sd_segment(lx, ly, 7.0f, 9.0f, 10.8f, 5.2f)) - 0.78f;
                    } else if (dir == 1) {
                        d = minf(sd_segment(lx, ly, 5.2f, 3.2f, 9.0f, 7.0f),
                                 sd_segment(lx, ly, 9.0f, 7.0f, 5.2f, 10.8f)) - 0.78f;
                    } else if (dir == 3) {
                        d = minf(sd_segment(lx, ly, 3.2f, 8.8f, 7.0f, 5.0f),
                                 sd_segment(lx, ly, 7.0f, 5.0f, 10.8f, 8.8f)) - 0.78f;
                    } else if (dir == 4) {
                        d = minf(sd_segment(lx, ly, 8.8f, 3.2f, 5.0f, 7.0f),
                                 sd_segment(lx, ly, 5.0f, 7.0f, 8.8f, 10.8f)) - 0.78f;
                    } else {
                        d = minf(sd_segment(lx, ly, 3.2f, 9.0f, 7.0f, 5.0f),
                                 sd_segment(lx, ly, 7.0f, 5.0f, 10.8f, 9.0f)) - 0.78f;
                    }
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, sz, buf);
    free(buf);
}

static void raster_close_x(mzt_renderer *r, uint32_t slot, int sz) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    float dpr = (float)sz / 14.0f;
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float x1 = sd_segment(lx, ly, 3.5f, 3.5f, 10.5f, 10.5f) - 0.84f;
                    float x2 = sd_segment(lx, ly, 10.5f, 3.5f, 3.5f, 10.5f) - 0.84f;
                    cov += sdf_cov(minf(x1, x2), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, sz, buf);
    free(buf);
}

static void raster_check(mzt_renderer *r, uint32_t slot, int sz) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    float dpr = (float)sz / 14.0f;
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float d = minf(sd_segment(lx, ly, 2.8f, 7.4f, 5.8f, 10.4f),
                                   sd_segment(lx, ly, 5.8f, 10.4f, 11.4f, 3.8f)) - 0.92f;
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, sz, buf);
    free(buf);
}

static void raster_clear_x(mzt_renderer *r, uint32_t slot, int sz) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    float dpr = (float)sz / 16.0f;
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float circ = sd_circle(lx, ly, 8.0f, 8.0f, 6.2f);
                    float x1 = sd_segment(lx, ly, 5.5f, 5.5f, 10.5f, 10.5f) - 0.85f;
                    float x2 = sd_segment(lx, ly, 10.5f, 5.5f, 5.5f, 10.5f) - 0.85f;
                    float cutout = minf(x1, x2);
                    float d = maxf(circ, -cutout);
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, sz, buf);
    free(buf);
}

static void raster_tri_disclosure(mzt_renderer *r, uint32_t slot, int sz, bool down) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    float dpr = (float)sz / 12.0f;
    float vx[3], vy[3];
    if (down) {
        vx[0] = 2.6f; vy[0] = 4.0f;
        vx[1] = 9.4f; vy[1] = 4.0f;
        vx[2] = 6.0f; vy[2] = 8.5f;
    } else {
        vx[0] = 4.0f; vy[0] = 2.6f;
        vx[1] = 8.5f; vy[1] = 6.0f;
        vx[2] = 4.0f; vy[2] = 9.4f;
    }
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    cov += sdf_cov(sd_polygon(lx, ly, vx, vy, 3), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, sz, buf);
    free(buf);
}

/* DPI-exact NavigationBar icons (drawn at 14x14 logical -> sz = mzt_icon_phys_px(14, scale)).
 * Axis-aligned multi-bar & grid icons snap stroke thickness and spacing to exact integer physical pixels. */
static void raster_nav_icons(mzt_renderer *r, int sz) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    uint8_t *alpha = (uint8_t *)calloc((size_t)sz * (size_t)sz, 1U);
    if (buf == NULL || alpha == NULL) {
        free(buf);
        free(alpha);
        return;
    }
    const float dpr = (float)sz / 16.0f;
    const float hr = 1.35f * 0.5f;
    static const float off[2] = {0.25f, 0.75f};

    /* 1. Queue: 3 horizontal bars with identical integer thickness and symmetric integer row spacing */
    mzt_icon_raster_nav_queue_alpha(sz, alpha);
    upload_white_mask_u8(r, MZT_IMG_NAV_QUEUE, sz, sz, alpha);

    /* 2. Library: 2x2 grid of rounded squares with symmetric integer coordinates & stroke width */
    {
        int sw = (int)floorf((float)sz * (1.35f / 16.0f) + 0.5f);
        if (sw < 1) sw = 1;
        int margin = (int)floorf((float)sz * (1.5f / 16.0f) + 0.5f);
        if (margin < 1 && sz >= 10) margin = 1;
        int gap = (int)floorf((float)sz * (1.8f / 16.0f) + 0.5f);
        if (gap < 1) gap = 1;
        int cell = (sz - 2 * margin - gap) / 2;
        if (cell < sw * 2 + 1) cell = sw * 2 + 1;
        int used = 2 * cell + gap;
        int m0 = (sz - used) / 2;
        if (m0 < 0) m0 = 0;
        int m1 = m0 + cell + gap;
        float r_out = fminf((float)cell * 0.25f, maxf(1.0f, (float)sw * 0.85f));
        float r_in = maxf(0.0f, r_out - (float)sw);
        for (int y = 0; y < sz; ++y) {
            float py = (float)y + 0.5f;
            for (int x = 0; x < sz; ++x) {
                float px = (float)x + 0.5f;
                float best = 1e6f;
                int xs[2] = {m0, m1};
                int ys[2] = {m0, m1};
                for (int gy = 0; gy < 2; ++gy) {
                    for (int gx = 0; gx < 2; ++gx) {
                        float outer = sd_rrect(px, py, (float)xs[gx], (float)ys[gy],
                                               (float)cell, (float)cell, r_out);
                        float inner = sd_rrect(px, py, (float)(xs[gx] + sw), (float)(ys[gy] + sw),
                                               (float)(cell - 2 * sw), (float)(cell - 2 * sw), r_in);
                        float ring = maxf(outer, -inner);
                        if (ring < best) best = ring;
                    }
                }
                buf[y * sz + x] = clampf(0.5f - best, 0.0f, 1.0f);
            }
        }
        upload_white_mask(r, MZT_IMG_NAV_LIBRARY, sz, buf);
    }

    /* 3. Playlists: 3 integer-snapped horizontal bars + integer-snapped eighth note stem & crisp head */
    {
        int bar_h = (int)floorf((float)sz * (1.45f / 16.0f) + 0.5f);
        if (bar_h < 1) bar_h = 1;
        int pitch = (int)floorf((float)sz * (3.9f / 16.0f) + 0.5f);
        if (pitch < bar_h + 1) pitch = bar_h + 1;
        while (2 * pitch + bar_h > sz && pitch > bar_h + 1) pitch--;
        int y0 = (sz - (2 * pitch + bar_h)) / 2;
        if (y0 < 0) y0 = 0;
        int y1 = y0 + pitch;
        int y2 = y0 + 2 * pitch;
        int pad_x = (int)floorf((float)sz * (1.6f / 16.0f) + 0.5f);
        if (pad_x < 1 && sz >= 8) pad_x = 1;
        float bx0 = (float)pad_x;
        float bx1 = floorf((float)sz * (9.0f / 16.0f) + 0.5f);
        float bx2 = floorf((float)sz * (6.6f / 16.0f) + 0.5f);
        int stem_x = (int)floorf((float)sz * (11.2f / 16.0f) + 0.5f);
        float stem_y0 = (float)y0;
        float stem_y1 = (float)(y2 + bar_h);
        float flag_x0 = (float)stem_x + (float)bar_h * 0.5f;
        float flag_y0 = stem_y0 + (float)bar_h * 0.5f;
        float flag_x1 = (float)(sz - pad_x);
        float flag_y1 = flag_y0 + (float)sz * (1.2f / 16.0f);
        float head_cx = (float)stem_x - (float)sz * (0.9f / 16.0f);
        float head_cy = stem_y1 - (float)sz * (0.2f / 16.0f);
        float head_rx = maxf(1.2f, (float)sz * (1.85f / 16.0f));
        float head_ry = maxf(1.0f, (float)sz * (1.50f / 16.0f));

        for (int y = 0; y < sz; ++y) {
            float py = (float)y + 0.5f;
            for (int x = 0; x < sz; ++x) {
                float px = (float)x + 0.5f;
                float bars = minf(sd_hbar_phys(px, py, bx0, bx1, y0, bar_h),
                             minf(sd_hbar_phys(px, py, bx0, bx1, y1, bar_h),
                                  sd_hbar_phys(px, py, bx0, bx2, y2, bar_h)));
                float stem = sd_vbar_phys(px, py, stem_x, bar_h, stem_y0, stem_y1);
                float flag = sd_segment(px, py, flag_x0, flag_y0, flag_x1, flag_y1) - (float)bar_h * 0.5f;
                float head = sd_ellipse_approx(px, py, head_cx, head_cy, head_rx, head_ry);
                float d = minf(minf(bars, stem), minf(flag, head));
                buf[y * sz + x] = clampf(0.5f - d, 0.0f, 1.0f);
            }
        }
        upload_white_mask(r, MZT_IMG_NAV_PLAYLISTS, sz, buf);
    }

    /* 4. Search: magnifying glass circle + handle (2x2 supersampled at exact physical size) */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float c = fabsf(sd_circle(lx, ly, 7.0f, 7.0f, 4.2f)) - hr;
                    float h = sd_segment(lx, ly, 10.2f, 10.2f, 13.8f, 13.8f) - hr;
                    cov += sdf_cov(minf(c, h), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_SEARCH, sz, buf);

    /* Crisp outlined Home glyph (roof chevron + house walls) for breadcrumbs */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float r1 = sd_segment(lx, ly, 2.2f, 8.2f, 8.0f, 3.0f) - hr;
                    float r2 = sd_segment(lx, ly, 8.0f, 3.0f, 13.8f, 8.2f) - hr;
                    float wl = sd_segment(lx, ly, 4.0f, 6.8f, 4.0f, 13.0f) - hr;
                    float wr = sd_segment(lx, ly, 12.0f, 6.8f, 12.0f, 13.0f) - hr;
                    float wb = sd_segment(lx, ly, 4.0f, 13.0f, 12.0f, 13.0f) - hr;
                    float dl = sd_segment(lx, ly, 6.8f, 13.0f, 6.8f, 9.6f) - (hr * 0.85f);
                    float dr = sd_segment(lx, ly, 9.2f, 13.0f, 9.2f, 9.6f) - (hr * 0.85f);
                    float dt = sd_segment(lx, ly, 6.8f, 9.6f, 9.2f, 9.6f) - (hr * 0.85f);
                    float d = minf(minf(minf(r1, r2), minf(wl, wr)), minf(minf(wb, dl), minf(dr, dt)));
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_HOME, sz, buf);

    /* 5. Files: folder outline with integer-snapped top/bottom/side strokes */
    {
        int sw = (int)floorf((float)sz * (1.35f / 16.0f) + 0.5f);
        if (sw < 1) sw = 1;
        int xl = (int)floorf((float)sz * (1.8f / 16.0f) + 0.5f);
        int xr = sz - xl - sw;
        int yt = (int)floorf((float)sz * (3.6f / 16.0f) + 0.5f);
        int ym = (int)floorf((float)sz * (5.4f / 16.0f) + 0.5f);
        if (ym <= yt) ym = yt + sw;
        int yb = (int)floorf((float)sz * (12.4f / 16.0f) + 0.5f) - sw;
        if (yb < ym + sw + 2) yb = sz - xl - sw;
        float tab_x1 = floorf((float)sz * (6.2f / 16.0f) + 0.5f);
        float tab_x2 = floorf((float)sz * (7.8f / 16.0f) + 0.5f);
        float hs = (float)sw * 0.5f;
        for (int y = 0; y < sz; ++y) {
            float py = (float)y + 0.5f;
            for (int x = 0; x < sz; ++x) {
                float px = (float)x + 0.5f;
                float d = sd_hbar_phys(px, py, (float)xl, tab_x1 + hs, yt, sw);
                d = minf(d, sd_segment(px, py, tab_x1, (float)yt + hs, tab_x2, (float)ym + hs) - hs);
                d = minf(d, sd_hbar_phys(px, py, tab_x2 - hs, (float)(xr + sw), ym, sw));
                d = minf(d, sd_vbar_phys(px, py, xr, sw, (float)ym, (float)(yb + sw)));
                d = minf(d, sd_hbar_phys(px, py, (float)xl, (float)(xr + sw), yb, sw));
                d = minf(d, sd_vbar_phys(px, py, xl, sw, (float)yt, (float)(yb + sw)));
                buf[y * sz + x] = clampf(0.5f - d, 0.0f, 1.0f);
            }
        }
        upload_white_mask(r, MZT_IMG_NAV_FILES, sz, buf);
    }

    /* 6. History: 300-deg clock arc + 2 hands (2x2 supersampled) */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float arc = sd_arc_ccw(lx, ly, 8.0f, 8.0f, 5.4f, 30.0f, 300.0f) - hr;
                    float h1 = sd_segment(lx, ly, 8.0f, 5.0f, 8.0f, 8.2f) - hr;
                    float h2 = sd_segment(lx, ly, 8.0f, 8.2f, 10.4f, 9.6f) - hr;
                    cov += sdf_cov(minf(arc, minf(h1, h2)), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_HISTORY, sz, buf);

    /* 7. Extension: circle + filled right-pointing play triangle (2x2 supersampled) */
    static const float tx[3] = {6.6f, 11.2f, 6.6f};
    static const float ty[3] = {5.4f, 8.0f, 10.6f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float c = fabsf(sd_circle(lx, ly, 8.0f, 8.0f, 5.6f)) - hr;
                    float tri = sd_polygon(lx, ly, tx, ty, 3);
                    cov += sdf_cov(minf(c, tri), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_EXTENSION, sz, buf);

    free(alpha);
    free(buf);
}

/* Crisp DPI-exact transport & mode icons (drawn at 20x20 logical -> sz = mzt_icon_phys_px(20, scale)). */
static float sd_headphones_vinyl_raw(float lx, float ly) {
    /* Exact geometry from drawHeadphonesVinylGlyph() in PlayerBar.cpp (24x24 space) */
    float band = sd_arc_ccw(lx, ly, 12.0f, 13.5f, 9.6f, 20.0f, 140.0f) - 1.2f;
    float ear_l = sd_rrect(lx, ly, 0.8f, 10.5f, 4.0f, 8.6f, 1.8f);
    float ear_r = sd_rrect(lx, ly, 19.2f, 10.5f, 4.0f, 8.6f, 1.8f);
    float phones = minf(band, minf(ear_l, ear_r));
    /* Carve 8.2 gap around record */
    float gap = sd_circle(lx, ly, 12.0f, 14.0f, 8.2f);
    phones = maxf(phones, -gap);

    /* Record disc (r=7.2) minus label hole (r=3.0) minus grooves, plus spindle dot (r=1.1) */
    float disc = sd_circle(lx, ly, 12.0f, 14.0f, 7.2f);
    float hole = sd_circle(lx, ly, 12.0f, 14.0f, 3.0f);
    float gr1 = sd_arc_ccw(lx, ly, 12.0f, 14.0f, 5.2f, 115.0f, 55.0f) - 0.5f;
    float gr2 = sd_arc_ccw(lx, ly, 12.0f, 14.0f, 5.2f, 295.0f, 55.0f) - 0.5f;
    disc = maxf(disc, -hole);
    disc = maxf(disc, -minf(gr1, gr2));
    float dot = sd_circle(lx, ly, 12.0f, 14.0f, 1.15f);
    return minf(phones, minf(disc, dot));
}

static void raster_transport_and_mode_icons(mzt_renderer *r, int sz) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    const float dpr = (float)sz / 24.0f;
    static const float off[2] = {0.25f, 0.75f};

    /* Play: crisp solid right-pointing triangle */
    {
        static const float px[3] = {7.0f, 18.5f, 7.0f};
        static const float py[3] = {5.0f, 12.0f, 19.0f};
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        cov += sdf_cov(sd_polygon(lx, ly, px, py, 3), dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, MZT_IMG_PLAY, sz, buf);
    }

    /* Pause: two crisp symmetric integer-snapped vertical bars */
    {
        int bw = (int)floorf((float)sz * (3.8f / 24.0f) + 0.5f);
        if (bw < 2) bw = 2;
        int gap = (int)floorf((float)sz * (4.0f / 24.0f) + 0.5f);
        if (gap < 2) gap = 2;
        int x0 = (sz - (2 * bw + gap)) / 2;
        int x1 = x0 + bw + gap;
        int bh = (int)floorf((float)sz * (13.6f / 24.0f) + 0.5f);
        int y0 = (sz - bh) / 2;
        float rad = maxf(0.6f, (float)sz * (0.7f / 24.0f));
        for (int y = 0; y < sz; ++y) {
            float py = (float)y + 0.5f;
            for (int x = 0; x < sz; ++x) {
                float px = (float)x + 0.5f;
                float d = minf(sd_rrect(px, py, (float)x0, (float)y0, (float)bw, (float)bh, rad),
                               sd_rrect(px, py, (float)x1, (float)y0, (float)bw, (float)bh, rad));
                buf[y * sz + x] = clampf(0.5f - d, 0.0f, 1.0f);
            }
        }
        upload_white_mask(r, MZT_IMG_PAUSE, sz, buf);
    }

    /* Previous: vertical bar + two crisp left-pointing triangles */
    {
        static const float t1x[3] = {12.5f, 6.6f, 12.5f};
        static const float t1y[3] = {6.2f, 12.0f, 17.8f};
        static const float t2x[3] = {18.6f, 12.5f, 18.6f};
        static const float t2y[3] = {6.2f, 12.0f, 17.8f};
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        float bar = sd_rrect(lx, ly, 4.4f, 6.2f, 2.2f, 11.6f, 0.4f);
                        float d = minf(bar, minf(sd_polygon(lx, ly, t1x, t1y, 3),
                                                 sd_polygon(lx, ly, t2x, t2y, 3)));
                        cov += sdf_cov(d, dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, MZT_IMG_PREV, sz, buf);
    }

    /* Next: two crisp right-pointing triangles + vertical bar */
    {
        static const float t1x[3] = {5.4f, 11.5f, 5.4f};
        static const float t1y[3] = {6.2f, 12.0f, 17.8f};
        static const float t2x[3] = {11.5f, 17.4f, 11.5f};
        static const float t2y[3] = {6.2f, 12.0f, 17.8f};
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        float bar = sd_rrect(lx, ly, 17.4f, 6.2f, 2.2f, 11.6f, 0.4f);
                        float d = minf(bar, minf(sd_polygon(lx, ly, t1x, t1y, 3),
                                                 sd_polygon(lx, ly, t2x, t2y, 3)));
                        cov += sdf_cov(d, dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, MZT_IMG_NEXT, sz, buf);
    }

    /* Volume levels: 0=mute (X), 1=low (1 wave), 2=med (2 waves), 3=high (3 waves) */
    static const float spkx[6] = {4.0f, 7.6f, 12.2f, 12.2f, 7.6f, 4.0f};
    static const float spky[6] = {9.0f, 9.0f, 5.0f, 19.0f, 15.0f, 15.0f};
    for (int lvl = 0; lvl < 4; ++lvl) {
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        float d = sd_polygon(lx, ly, spkx, spky, 6);
                        if (lvl == 0) {
                            float x1 = sd_segment(lx, ly, 14.8f, 9.2f, 20.2f, 14.8f) - 0.85f;
                            float x2 = sd_segment(lx, ly, 20.2f, 9.2f, 14.8f, 14.8f) - 0.85f;
                            d = minf(d, minf(x1, x2));
                        } else {
                            if (lvl >= 1) d = minf(d, sd_arc_ccw(lx, ly, 11.8f, 12.0f, 3.2f, -45.0f, 90.0f) - 0.78f);
                            if (lvl >= 2) d = minf(d, sd_arc_ccw(lx, ly, 11.8f, 12.0f, 5.8f, -48.0f, 96.0f) - 0.78f);
                            if (lvl >= 3) d = minf(d, sd_arc_ccw(lx, ly, 11.8f, 12.0f, 8.4f, -50.0f, 100.0f) - 0.78f);
                        }
                        cov += sdf_cov(d, dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, (uint32_t)(MZT_IMG_VOL_MUTE + lvl), sz, buf);
    }

    /* Repeat & Repeat-One */
    for (int is_one = 0; is_one < 2; ++is_one) {
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        float d = sd_segment(lx, ly, 15.0f, 5.0f, 8.0f, 5.0f);
                        d = minf(d, sd_quad_bezier(lx, ly, 8.0f, 5.0f, 4.0f, 5.0f, 4.0f, 9.0f));
                        d = minf(d, sd_segment(lx, ly, 4.0f, 9.0f, 4.0f, 15.0f));
                        d = minf(d, sd_quad_bezier(lx, ly, 4.0f, 15.0f, 4.0f, 19.0f, 8.0f, 19.0f));
                        d = minf(d, sd_segment(lx, ly, 8.0f, 19.0f, 16.0f, 19.0f));
                        d = minf(d, sd_quad_bezier(lx, ly, 16.0f, 19.0f, 20.0f, 19.0f, 20.0f, 15.0f));
                        d = minf(d, sd_segment(lx, ly, 20.0f, 15.0f, 20.0f, 12.0f));
                        d = minf(d, sd_segment(lx, ly, 15.0f, 5.0f, 11.5f, 2.5f));
                        d = minf(d, sd_segment(lx, ly, 15.0f, 5.0f, 11.5f, 7.5f));
                        d -= 0.90f;
                        if (is_one) {
                            float one_s = sd_segment(lx, ly, 12.2f, 9.2f, 12.2f, 15.6f) - 0.85f;
                            float one_t = sd_segment(lx, ly, 10.4f, 10.6f, 12.2f, 9.2f) - 0.72f;
                            float one_b = sd_segment(lx, ly, 10.4f, 15.6f, 14.0f, 15.6f) - 0.72f;
                            d = minf(d, minf(one_s, minf(one_t, one_b)));
                        }
                        cov += sdf_cov(d, dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, is_one ? MZT_IMG_REPEAT_ONE : MZT_IMG_REPEAT, sz, buf);
    }

    /* Shuffle & Shuffle Library */
    for (int is_lib = 0; is_lib < 2; ++is_lib) {
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        float d = sd_segment(lx, ly, 4.0f, 7.0f, 9.0f, 7.0f);
                        d = minf(d, sd_cubic_bezier(lx, ly, 9.0f, 7.0f, 13.0f, 7.0f, 14.0f, 17.0f, 19.0f, 17.0f));
                        d = minf(d, sd_segment(lx, ly, 16.0f, 14.0f, 20.0f, 17.0f));
                        d = minf(d, sd_segment(lx, ly, 16.0f, 20.0f, 20.0f, 17.0f));

                        d = minf(d, sd_segment(lx, ly, 4.0f, 17.0f, 9.0f, 17.0f));
                        d = minf(d, sd_cubic_bezier(lx, ly, 9.0f, 17.0f, 13.0f, 17.0f, 14.0f, 7.0f, 19.0f, 7.0f));
                        d = minf(d, sd_segment(lx, ly, 16.0f, 4.0f, 20.0f, 7.0f));
                        d = minf(d, sd_segment(lx, ly, 16.0f, 10.0f, 20.0f, 7.0f));
                        d -= 0.90f;

                        if (is_lib) {
                            float p1 = sd_segment(lx, ly, 21.0f, 1.5f, 21.0f, 6.5f) - 0.80f;
                            float p2 = sd_segment(lx, ly, 18.5f, 4.0f, 23.5f, 4.0f) - 0.80f;
                            d = minf(d, minf(p1, p2));
                        }
                        cov += sdf_cov(d, dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, is_lib ? MZT_IMG_SHUFFLE_LIB : MZT_IMG_SHUFFLE, sz, buf);
    }

    /* Shuffle Radio */
    {
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        float hx = (lx + 0.1f) / 0.66f;
                        float hy = (ly + 0.2f) / 0.66f;
                        float rad = sd_headphones_vinyl_raw(hx, hy) * 0.66f;

                        float a = sd_segment(lx, ly, 7.7f, 14.3f, 10.4f, 14.3f);
                        a = minf(a, sd_cubic_bezier(lx, ly, 10.4f, 14.3f, 13.4f, 14.3f, 14.4f, 20.3f, 17.4f, 20.3f));
                        a = minf(a, sd_segment(lx, ly, 17.4f, 20.3f, 22.0f, 20.3f));
                        a = minf(a, sd_segment(lx, ly, 20.1f, 18.5f, 22.0f, 20.3f));
                        a = minf(a, sd_segment(lx, ly, 22.0f, 20.3f, 20.1f, 22.1f));

                        a = minf(a, sd_segment(lx, ly, 7.7f, 20.3f, 10.4f, 20.3f));
                        a = minf(a, sd_cubic_bezier(lx, ly, 10.4f, 20.3f, 13.4f, 20.3f, 14.4f, 14.3f, 17.4f, 14.3f));
                        a = minf(a, sd_segment(lx, ly, 17.4f, 14.3f, 22.0f, 14.3f));
                        a = minf(a, sd_segment(lx, ly, 20.1f, 12.5f, 22.0f, 14.3f));
                        a = minf(a, sd_segment(lx, ly, 22.0f, 14.3f, 20.1f, 16.1f));

                        float halo = a - 1.7f;
                        rad = maxf(rad, -halo);
                        float d = minf(rad, a - 0.90f);
                        cov += sdf_cov(d, dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, MZT_IMG_SHUFFLE_RADIO, sz, buf);
    }

    /* Radio active indicator */
    {
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        cov += sdf_cov(sd_headphones_vinyl_raw(lx, ly), dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, MZT_IMG_RADIO, sz, buf);
    }

    /* Autoplay indicator: crisp continuous infinity loop + subtle play triangle inside right loop */
    {
        static const float ptx[3] = {15.4f, 19.2f, 15.4f};
        static const float pty[3] = {9.9f, 12.0f, 14.1f};
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        float lx = ((float)x + off[sx]) / dpr;
                        float ly = ((float)y + off[sy]) / dpr;
                        float l_arc = sd_arc_ccw(lx, ly, 7.4f, 12.0f, 4.4f, 42.0f, 276.0f);
                        float r_arc = sd_arc_ccw(lx, ly, 16.6f, 12.0f, 4.4f, 222.0f, 276.0f);
                        float x_up = sd_segment(lx, ly, 10.6f, 15.0f, 13.4f, 9.0f);
                        float x_dn = sd_segment(lx, ly, 10.6f, 9.0f, 13.4f, 15.0f);
                        float loop = minf(minf(l_arc, r_arc), minf(x_up, x_dn)) - 0.92f;
                        float tri = sd_polygon(lx, ly, ptx, pty, 3);
                        cov += sdf_cov(minf(loop, tri), dpr);
                    }
                }
                buf[y * sz + x] = cov * 0.25f;
            }
        }
        upload_white_mask(r, MZT_IMG_AUTOPLAY, sz, buf);
    }

    free(buf);
}

/* Crisp DPI-exact view icons (drawn at ~13-16px logical -> sz = mzt_icon_phys_px(16, scale)). */
static void raster_view_icons(mzt_renderer *r, int sz) {
    if (sz <= 0) return;
    float *buf = (float *)calloc((size_t)sz * (size_t)sz, sizeof(*buf));
    if (buf == NULL) return;
    const float dpr = (float)sz / 16.0f;
    const float hr = 0.62f;
    static const float off[2] = {0.25f, 0.75f};

    /* Music note */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float s1 = sd_segment(lx, ly, 6.2f, 11.4f, 6.2f, 3.6f) - hr;
                    float s2 = sd_segment(lx, ly, 12.6f, 10.2f, 12.6f, 2.4f) - hr;
                    float bm = sd_segment(lx, ly, 6.2f, 3.6f, 12.6f, 2.4f) - 0.85f;
                    float h1 = fabsf(sd_ellipse_approx(lx, ly, 4.4f, 11.8f, 1.85f, 1.45f)) - hr;
                    float h2 = fabsf(sd_ellipse_approx(lx, ly, 10.8f, 10.6f, 1.85f, 1.45f)) - hr;
                    float d = minf(minf(s1, s2), minf(bm, minf(h1, h2)));
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_MUSIC_NOTE, sz, buf);

    /* Person */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float head = fabsf(sd_circle(lx, ly, 8.0f, 5.2f, 2.6f)) - hr;
                    float sh = sd_arc_ccw(lx, ly, 8.0f, 14.0f, 5.2f, 18.0f, 144.0f) - hr;
                    float base = sd_segment(lx, ly, 3.1f, 12.5f, 12.9f, 12.5f) - hr;
                    cov += sdf_cov(minf(head, minf(sh, base)), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_PERSON, sz, buf);

    /* Optical disc */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float outer = fabsf(sd_circle(lx, ly, 8.0f, 8.0f, 5.8f)) - hr;
                    float inner = fabsf(sd_circle(lx, ly, 8.0f, 8.0f, 2.0f)) - hr;
                    float dot = sd_circle(lx, ly, 8.0f, 8.0f, 0.7f);
                    cov += sdf_cov(minf(outer, minf(inner, dot)), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_DISC, sz, buf);

    /* Folder outline */
    static const float fx[6] = {2.0f, 6.2f, 7.5f, 14.0f, 14.0f, 2.0f};
    static const float fy[6] = {4.0f, 4.0f, 5.6f, 5.6f, 12.6f, 12.6f};
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float d = 1e6f;
                    for (int i = 0; i < 6; ++i) {
                        int j = (i + 1) % 6;
                        d = minf(d, sd_segment(lx, ly, fx[i], fy[i], fx[j], fy[j]));
                    }
                    cov += sdf_cov(d - hr, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_FOLDER_OUTLINE, sz, buf);

    /* Filled folder silhouette */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float tab = sd_rrect(lx, ly, 1.8f, 3.0f, 5.8f, 3.6f, 1.0f);
                    float body = sd_rrect(lx, ly, 1.8f, 5.0f, 12.4f, 8.2f, 1.4f);
                    cov += sdf_cov(minf(tab, body), dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_FOLDER_FILLED, sz, buf);

    /* Document outline */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float d = sd_segment(lx, ly, 3.6f, 2.2f, 9.6f, 2.2f);
                    d = minf(d, sd_segment(lx, ly, 9.6f, 2.2f, 12.4f, 5.0f));
                    d = minf(d, sd_segment(lx, ly, 12.4f, 5.0f, 12.4f, 13.8f));
                    d = minf(d, sd_segment(lx, ly, 12.4f, 13.8f, 3.6f, 13.8f));
                    d = minf(d, sd_segment(lx, ly, 3.6f, 13.8f, 3.6f, 2.2f));
                    d = minf(d, sd_segment(lx, ly, 9.4f, 2.4f, 9.4f, 5.2f));
                    d = minf(d, sd_segment(lx, ly, 9.4f, 5.2f, 12.2f, 5.2f));
                    cov += sdf_cov(d - hr, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_DOCUMENT, sz, buf);

    /* Trash can outline */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float lid = sd_segment(lx, ly, 2.6f, 4.4f, 13.4f, 4.4f);
                    float hdl = fabsf(sd_rrect(lx, ly, 6.2f, 2.2f, 3.6f, 2.2f, 0.7f));
                    float bin = minf(sd_segment(lx, ly, 4.0f, 4.4f, 4.8f, 13.6f),
                                minf(sd_segment(lx, ly, 4.8f, 13.6f, 11.2f, 13.6f),
                                     sd_segment(lx, ly, 11.2f, 13.6f, 12.0f, 4.4f)));
                    float r1 = sd_segment(lx, ly, 6.8f, 6.8f, 6.8f, 11.4f);
                    float r2 = sd_segment(lx, ly, 9.2f, 6.8f, 9.2f, 11.4f);
                    float d = minf(minf(lid, hdl), minf(bin, minf(r1, r2))) - hr;
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_TRASH, sz, buf);

    /* Filter / Group funnel icon */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float top = sd_segment(lx, ly, 2.4f, 3.2f, 13.6f, 3.2f);
                    float l_side = sd_segment(lx, ly, 2.4f, 3.2f, 6.8f, 8.2f);
                    float r_side = sd_segment(lx, ly, 13.6f, 3.2f, 9.2f, 8.2f);
                    float l_stem = sd_segment(lx, ly, 6.8f, 8.2f, 6.8f, 13.0f);
                    float r_stem = sd_segment(lx, ly, 9.2f, 8.2f, 9.2f, 11.6f);
                    float bot = sd_segment(lx, ly, 6.8f, 13.0f, 9.2f, 11.6f);
                    float d = minf(minf(top, minf(l_side, r_side)), minf(l_stem, minf(r_stem, bot))) - hr;
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_FILTER, sz, buf);

    /* Sort arrows icon */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float l_line = sd_segment(lx, ly, 5.2f, 3.2f, 5.2f, 12.8f);
                    float l_h1 = sd_segment(lx, ly, 5.2f, 3.2f, 2.8f, 5.6f);
                    float l_h2 = sd_segment(lx, ly, 5.2f, 3.2f, 7.6f, 5.6f);
                    float r_line = sd_segment(lx, ly, 10.8f, 3.2f, 10.8f, 12.8f);
                    float r_h1 = sd_segment(lx, ly, 10.8f, 12.8f, 8.4f, 10.4f);
                    float r_h2 = sd_segment(lx, ly, 10.8f, 12.8f, 13.2f, 10.4f);
                    float d = minf(minf(l_line, minf(l_h1, l_h2)), minf(r_line, minf(r_h1, r_h2))) - hr;
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_SORT, sz, buf);

    /* Columns icon: integer-snapped outer frame + header line + 2 vertical dividers */
    {
        int sw = (int)floorf((float)sz * (1.25f / 16.0f) + 0.5f);
        if (sw < 1) sw = 1;
        int xl = (int)floorf((float)sz * (2.0f / 16.0f) + 0.5f);
        int xr = sz - xl - sw;
        int yt = (int)floorf((float)sz * (2.8f / 16.0f) + 0.5f);
        int yb = sz - yt - sw;
        int yh = yt + (yb - yt) / 3;
        int xc1 = xl + (xr - xl) / 3;
        int xc2 = xl + (2 * (xr - xl)) / 3;
        for (int y = 0; y < sz; ++y) {
            float py = (float)y + 0.5f;
            for (int x = 0; x < sz; ++x) {
                float px = (float)x + 0.5f;
                float d = sd_hbar_phys(px, py, (float)xl, (float)(xr + sw), yt, sw);
                d = minf(d, sd_hbar_phys(px, py, (float)xl, (float)(xr + sw), yh, sw));
                d = minf(d, sd_hbar_phys(px, py, (float)xl, (float)(xr + sw), yb, sw));
                d = minf(d, sd_vbar_phys(px, py, xl, sw, (float)yt, (float)(yb + sw)));
                d = minf(d, sd_vbar_phys(px, py, xc1, sw, (float)yt, (float)(yb + sw)));
                d = minf(d, sd_vbar_phys(px, py, xc2, sw, (float)yt, (float)(yb + sw)));
                d = minf(d, sd_vbar_phys(px, py, xr, sw, (float)yt, (float)(yb + sw)));
                buf[y * sz + x] = clampf(0.5f - d, 0.0f, 1.0f);
            }
        }
        upload_white_mask(r, MZT_IMG_COLUMNS, sz, buf);
    }

    /* Alert / attention triangle icon */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float s1 = sd_segment(lx, ly, 8.0f, 2.4f, 14.0f, 13.2f);
                    float s2 = sd_segment(lx, ly, 14.0f, 13.2f, 2.0f, 13.2f);
                    float s3 = sd_segment(lx, ly, 2.0f, 13.2f, 8.0f, 2.4f);
                    float bang = sd_segment(lx, ly, 8.0f, 6.0f, 8.0f, 9.6f);
                    float dot = sd_circle(lx, ly, 8.0f, 11.4f, 0.72f);
                    float d = minf(minf(minf(s1, s2), minf(s3, bang)) - hr, dot);
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_ALERT, sz, buf);

    /* Edit pencil icon */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float upper = sd_segment(lx, ly, 3.4f, 10.6f, 11.2f, 2.8f);
                    float lower = sd_segment(lx, ly, 5.4f, 12.6f, 13.2f, 4.8f);
                    float cap = sd_segment(lx, ly, 11.2f, 2.8f, 13.2f, 4.8f);
                    float collar = sd_segment(lx, ly, 9.5f, 4.5f, 11.5f, 6.5f);
                    float nib_l = sd_segment(lx, ly, 2.4f, 13.6f, 3.4f, 10.6f);
                    float nib_r = sd_segment(lx, ly, 2.4f, 13.6f, 5.4f, 12.6f);
                    float d = minf(minf(minf(upper, lower), minf(cap, collar)), minf(nib_l, nib_r)) - 0.58f;
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_PENCIL, sz, buf);

    /* Credentials key icon */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float bow = fabsf(sd_circle(lx, ly, 10.8f, 5.0f, 2.7f));
                    float shaft = sd_segment(lx, ly, 8.9f, 6.9f, 2.8f, 13.0f);
                    float tooth1 = sd_segment(lx, ly, 3.6f, 12.2f, 5.2f, 13.8f);
                    float tooth2 = sd_segment(lx, ly, 5.6f, 10.2f, 7.0f, 11.6f);
                    float d = minf(minf(bow, shaft), minf(tooth1, tooth2)) - hr;
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_KEY, sz, buf);

    /* Custom server stack icon */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float top = fabsf(sd_rrect(lx, ly, 2.4f, 2.8f, 11.2f, 4.4f, 1.0f)) - hr;
                    float bot = fabsf(sd_rrect(lx, ly, 2.4f, 8.8f, 11.2f, 4.4f, 1.0f)) - hr;
                    float led1 = sd_circle(lx, ly, 4.8f, 5.0f, 0.72f);
                    float led2 = sd_circle(lx, ly, 4.8f, 11.0f, 0.72f);
                    float vent1 = sd_segment(lx, ly, 7.4f, 5.0f, 11.2f, 5.0f) - 0.50f;
                    float vent2 = sd_segment(lx, ly, 7.4f, 11.0f, 11.2f, 11.0f) - 0.50f;
                    float d = minf(minf(top, bot), minf(minf(led1, led2), minf(vent1, vent2)));
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_SERVER, sz, buf);

    /* Waveform badge icon */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float b0 = sd_segment(lx, ly, 3.0f, 6.4f, 3.0f, 9.6f);
                    float b1 = sd_segment(lx, ly, 5.5f, 4.2f, 5.5f, 11.8f);
                    float b2 = sd_segment(lx, ly, 8.0f, 2.6f, 8.0f, 13.4f);
                    float b3 = sd_segment(lx, ly, 10.5f, 4.8f, 10.5f, 11.2f);
                    float b4 = sd_segment(lx, ly, 13.0f, 6.2f, 13.0f, 9.8f);
                    float d = minf(minf(minf(b0, b1), minf(b2, b3)), b4) - 0.72f;
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_WAVE, sz, buf);

    /* Plus icon */
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) / dpr;
                    float ly = ((float)y + off[sy]) / dpr;
                    float hbar = sd_segment(lx, ly, 3.2f, 8.0f, 12.8f, 8.0f);
                    float vbar = sd_segment(lx, ly, 8.0f, 3.2f, 8.0f, 12.8f);
                    float d = minf(hbar, vbar) - 0.75f;
                    cov += sdf_cov(d, dpr);
                }
            }
            buf[y * sz + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, MZT_IMG_PLUS, sz, buf);

    free(buf);
}

/* Circular Adwaita blue play overlay with subtle drop shadow & white play triangle (44x44 logical). */
static void raster_play_overlay(mzt_renderer *r, uint32_t slot, int sz, uint32_t accent_col) {
    if (sz <= 0) return;
    uint8_t *rgba = (uint8_t *)calloc((size_t)sz * (size_t)sz, 4U);
    if (rgba == NULL) return;
    float ac[4];
    unpack_u32(accent_col, ac);
    float s = (float)sz / 64.0f;
    float inv_s = 1.0f / s;
    static const float tx[3] = {25.5f, 43.5f, 25.5f};
    static const float ty[3] = {20.0f, 31.0f, 42.0f};

    for (int y = 0; y < sz; ++y) {
        float py = ((float)y + 0.5f) * inv_s;
        for (int x = 0; x < sz; ++x) {
            float px = ((float)x + 0.5f) * inv_s;
            float pix[4] = {ac[0], ac[1], ac[2], 0.0f};
            float sd_sh = sd_circle(px, py, 32.0f, 33.0f, 25.0f);
            float sh_a = 0.28f * clampf(1.0f - maxf(sd_sh, 0.0f) / 6.0f, 0.0f, 1.0f);
            if (sh_a > 0.0f) over_straight(pix, 0.0f, 0.0f, 0.0f, sh_a);
            float dc = sd_circle(px, py, 32.0f, 31.0f, 24.75f);
            float cc = clampf(0.5f - dc * s, 0.0f, 1.0f);
            if (cc > 0.0f) over_straight(pix, ac[0], ac[1], ac[2], cc);
            float dt = sd_polygon(px, py, tx, ty, 3);
            float tc = clampf(0.5f - dt * s, 0.0f, 1.0f);
            if (tc > 0.0f) over_straight(pix, 1.0f, 1.0f, 1.0f, tc);

            int idx = (y * sz + x) * 4;
            rgba[idx + 0] = f_to_u8(pix[0]);
            rgba[idx + 1] = f_to_u8(pix[1]);
            rgba[idx + 2] = f_to_u8(pix[2]);
            rgba[idx + 3] = f_to_u8(pix[3]);
        }
    }
    (void)mzt_renderer_set_image(r, slot, sz, sz, rgba);
    free(rgba);
}

/* Crisp upward triangular pointer mask for MusicExplorer inline drawer (24x12 logical). */
static void raster_pointer_up(mzt_renderer *r, uint32_t slot, int w, int h) {
    if (w <= 0 || h <= 0) return;
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * (size_t)h, 4U);
    if (rgba == NULL) return;
    float vx[3] = {(float)w * (2.0f / 32.0f), (float)w * 0.5f, (float)w * (30.0f / 32.0f)};
    float vy[3] = {(float)h, (float)h * (1.5f / 16.0f), (float)h};
    for (int y = 0; y < h; ++y) {
        float py = (float)y + 0.5f;
        for (int x = 0; x < w; ++x) {
            float px = (float)x + 0.5f;
            float d = sd_polygon(px, py, vx, vy, 3);
            float cov = clampf(0.5f - d, 0.0f, 1.0f);
            int idx = (y * w + x) * 4;
            rgba[idx + 0] = 255U;
            rgba[idx + 1] = 255U;
            rgba[idx + 2] = 255U;
            rgba[idx + 3] = f_to_u8(cov);
        }
    }
    (void)mzt_renderer_set_image(r, slot, w, h, rgba);
    free(rgba);
}

/* Faithful analytical-SDF rasterization of resources/album-fallback-light.svg & album-fallback-dark.svg!
 * Uses exact 512x512 SVG coordinates scaled onto a crisp 160x160 texture. */
static void raster_album_fallback(mzt_renderer *r, uint32_t slot, bool dark) {
    enum { SZ = 160 };
    uint8_t *rgba = (uint8_t *)malloc((size_t)SZ * (size_t)SZ * 4U);
    if (rgba == NULL) return;

    const float scale = 512.0f / (float)SZ; /* 3.2 SVG units per pixel */
    const float inv_scale = 1.0f / scale;

    const float bg_c[3]      = { dark ? 0.118f : 0.961f, dark ? 0.118f : 0.961f, dark ? 0.118f : 0.961f };
    const float frm0[3]      = { dark ? 0.155f : 0.933f, dark ? 0.155f : 0.933f, dark ? 0.165f : 0.933f };
    const float frm1[3]      = { dark ? 0.176f : 0.945f, dark ? 0.176f : 0.945f, dark ? 0.188f : 0.945f };
    const float rec0[3]      = { dark ? 0.302f : 0.769f, dark ? 0.302f : 0.769f, dark ? 0.302f : 0.769f };
    const float rec1[3]      = { dark ? 0.075f : 0.937f, dark ? 0.075f : 0.937f, dark ? 0.075f : 0.937f };
    const float grv_c[3]     = { dark ? 0.294f : 1.000f, dark ? 0.294f : 1.000f, dark ? 0.294f : 1.000f };
    const float slv0[3]      = { dark ? 0.125f : 0.985f, dark ? 0.125f : 0.985f, dark ? 0.132f : 0.985f };
    const float slv1[3]      = { dark ? 0.298f : 0.769f, dark ? 0.298f : 0.769f, dark ? 0.310f : 0.769f };
    const float cut_c[3]     = { dark ? 0.060f : 0.957f, dark ? 0.060f : 0.957f, dark ? 0.064f : 0.957f };
    const float hole_c[3]    = { dark ? 0.294f : 0.878f, dark ? 0.294f : 0.878f, dark ? 0.294f : 0.878f };

    static const float groove_r[5] = {35.0f, 41.0f, 47.0f, 53.0f, 59.0f};

    for (int y = 0; y < SZ; ++y) {
        float sy = ((float)y + 0.5f) * scale;
        for (int x = 0; x < SZ; ++x) {
            float sx = ((float)x + 0.5f) * scale;
            float pix[4] = {bg_c[0], bg_c[1], bg_c[2], 1.0f};

            /* Inner frame rect(36, 44, 440, 424, rx=11) */
            float df = sd_rrect(sx, sy, 36.0f, 44.0f, 440.0f, 424.0f, 11.0f);
            float cf = clampf(0.5f - df * inv_scale, 0.0f, 1.0f);
            if (cf > 0.0f) {
                float tf = clampf(((sx - 98.6f) + (sy - 98.6f)) / 629.5f, 0.0f, 1.0f);
                over_straight(pix,
                              frm0[0] + (frm1[0] - frm0[0]) * tf,
                              frm0[1] + (frm1[1] - frm0[1]) * tf,
                              frm0[2] + (frm1[2] - frm0[2]) * tf, cf);
            }

            /* Record peeking right of sleeve (clip x >= 301) */
            if (sx >= 296.0f) {
                float clip_cov = clampf((sx - 301.0f) * inv_scale + 0.5f, 0.0f, 1.0f);
                float dr = sd_circle(sx, sy, 288.0f, 255.0f, 67.0f);
                float cr = clampf(0.5f - dr * inv_scale, 0.0f, 1.0f) * clip_cov;
                if (cr > 0.0f) {
                    float tr = clampf(((sx - 221.0f) + (sy - 188.0f)) / 268.0f, 0.0f, 1.0f);
                    over_straight(pix,
                                  rec0[0] + (rec1[0] - rec0[0]) * tr,
                                  rec0[1] + (rec1[1] - rec0[1]) * tr,
                                  rec0[2] + (rec1[2] - rec0[2]) * tr, cr);
                    /* Concentric grooves */
                    float dist_c = hypotf(sx - 288.0f, sy - 255.0f);
                    for (int g = 0; g < 5; ++g) {
                        float dg = fabsf(dist_c - groove_r[g]) - 0.96f;
                        float cg = clampf(0.5f - dg * inv_scale, 0.0f, 1.0f) * 0.72f * cr;
                        if (cg > 0.0f) over_straight(pix, grv_c[0], grv_c[1], grv_c[2], cg);
                    }
                    /* Inner vinyl label r=24 */
                    float dl = sd_circle(sx, sy, 288.0f, 255.0f, 24.0f);
                    float cl = clampf(0.5f - dl * inv_scale, 0.0f, 1.0f) * clip_cov;
                    if (cl > 0.0f) over_straight(pix, cut_c[0], cut_c[1], cut_c[2], cl);
                }
            }

            /* Front sleeve rect(166, 184, 135, 142, rx=7) */
            float ds = sd_rrect(sx, sy, 166.0f, 184.0f, 135.0f, 142.0f, 7.0f);
            float cs = clampf(0.5f - ds * inv_scale, 0.0f, 1.0f);
            if (cs > 0.0f) {
                float ts = clampf(((sx - 166.0f) + (sy - 184.0f)) / 277.0f, 0.0f, 1.0f);
                over_straight(pix,
                              slv0[0] + (slv1[0] - slv0[0]) * ts,
                              slv0[1] + (slv1[1] - slv0[1]) * ts,
                              slv0[2] + (slv1[2] - slv0[2]) * ts, cs);
            }

            /* Sleeve circular cutout (234, 255) r=29 + spindle r=10 */
            float dcut = sd_circle(sx, sy, 234.0f, 255.0f, 29.0f);
            float ccut = clampf(0.5f - dcut * inv_scale, 0.0f, 1.0f);
            if (ccut > 0.0f) {
                over_straight(pix, cut_c[0], cut_c[1], cut_c[2], ccut);
            }
            float dhole = sd_circle(sx, sy, 234.0f, 255.0f, 10.0f);
            float chole = clampf(0.5f - dhole * inv_scale, 0.0f, 1.0f);
            if (chole > 0.0f) {
                over_straight(pix, hole_c[0], hole_c[1], hole_c[2], chole);
            }

            int idx = (y * SZ + x) * 4;
            rgba[idx + 0] = f_to_u8(pix[0]);
            rgba[idx + 1] = f_to_u8(pix[1]);
            rgba[idx + 2] = f_to_u8(pix[2]);
            rgba[idx + 3] = 255U;
        }
    }
    (void)mzt_renderer_set_image(r, slot, SZ, SZ, rgba);
    free(rgba);
}

/* ==================== Real Local JPEG/PNG Cover Loader & Downscaler ==================== */

static char *icon_dup_str(const char *s) {
    if (s == NULL || s[0] == '\0') return NULL;
    size_t len = strlen(s) + 1U;
    char *copy = (char *)malloc(len);
    if (copy != NULL) memcpy(copy, s, len);
    return copy;
}

static bool has_cover_image_ext(const char *path, size_t len) {
    if (path == NULL) return false;
    if (len > 4U && (strcasecmp(path + len - 4U, ".png") == 0 ||
                     strcasecmp(path + len - 4U, ".jpg") == 0)) {
        return true;
    }
    if (len > 5U && strcasecmp(path + len - 5U, ".jpeg") == 0) {
        return true;
    }
    return false;
}

static void icon_bank_record_enoent(mzt_icon_bank *bank, const char *path) {
    if (bank == NULL || path == NULL || path[0] == '\0') return;
    for (size_t i = 0U; i < bank->enoent_count; ++i) {
        if (bank->enoent_paths[i] != NULL && strcmp(bank->enoent_paths[i], path) == 0) {
            return;
        }
    }
    if (bank->enoent_count >= 256U) return;
    if (bank->enoent_count >= bank->enoent_cap) {
        size_t ncap = bank->enoent_cap == 0U ? 16U : bank->enoent_cap * 2U;
        if (ncap > 256U) ncap = 256U;
        char **grown = (char **)realloc(bank->enoent_paths, ncap * sizeof(*grown));
        if (grown == NULL) return;
        bank->enoent_paths = grown;
        bank->enoent_cap = ncap;
    }
    char *copy = icon_dup_str(path);
    if (copy == NULL) return;
    bank->enoent_paths[bank->enoent_count++] = copy;
}

static bool rgba_pixels_all_opaque(const uint8_t *rgba, int w, int h) {
    if (rgba == NULL || w <= 0 || h <= 0) return false;
    size_t count = (size_t)w * (size_t)h;
    for (size_t i = 0U; i < count; ++i) {
        if (rgba[i * 4U + 3U] != 255U) return false;
    }
    return true;
}

static inline uint32_t cover_upload_flags(bool is_opaque) {
    return (uint32_t)UMBER_IMAGE_VOLATILE |
           (is_opaque ? (uint32_t)UMBER_IMAGE_OPAQUE : (uint32_t)UMBER_IMAGE_TRANSPARENT);
}

static bool decode_image_rgba_raw(const char *path, uint8_t **out_rgba, int *out_w, int *out_h,
                                  ush_image_format *out_format, bool *out_enoent) {
    if (out_format != NULL) *out_format = USH_IMAGE_FORMAT_UNKNOWN;
    if (out_enoent != NULL) *out_enoent = false;
    if (path == NULL || path[0] == '\0') return false;

    const ush_image_limits lim = {
        .max_width = 4096U,
        .max_height = 4096U,
        .max_pixels = 4096ULL * 4096ULL,
        .max_file_bytes = 64U * 1024U * 1024U,
    };
    ush_image img = {0};
    errno = 0;
    ush_status st = ush_image_decode_file(path, &lim, &img);
    if (st != USH_OK || img.rgba == NULL || img.width == 0U || img.height == 0U) {
        if (out_enoent != NULL && st == USH_ERR_IO) {
            if (errno == ENOENT) {
                *out_enoent = true;
            } else {
                struct stat sb;
                if (stat(path, &sb) != 0 && errno == ENOENT) {
                    *out_enoent = true;
                }
            }
        }
        ush_image_deinit(&img);
        return false;
    }

    *out_rgba = (uint8_t *)img.rgba;
    *out_w = (int)img.width;
    *out_h = (int)img.height;
    if (out_format != NULL) *out_format = img.format;
    return true;
}

static bool load_image_downscaled(const char *path, int max_dim,
                                  uint8_t **out_rgba, int *out_w, int *out_h,
                                  uint8_t *avg_r, uint8_t *avg_g, uint8_t *avg_b,
                                  bool *out_opaque, bool *out_enoent) {
    uint8_t *src_rgba = NULL;
    int sw_i = 0, sh_i = 0;
    ush_image_format fmt = USH_IMAGE_FORMAT_UNKNOWN;
    if (!decode_image_rgba_raw(path, &src_rgba, &sw_i, &sh_i, &fmt, out_enoent)) return false;

    int dw = sw_i;
    int dh = sh_i;
    uint8_t *dst_rgba = NULL;
    if (max_dim > 0 && (dw > max_dim || dh > max_dim)) {
        if (dw >= dh) {
            dh = (int)lroundf((float)dh * (float)max_dim / (float)dw);
            dw = max_dim;
        } else {
            dw = (int)lroundf((float)dw * (float)max_dim / (float)dh);
            dh = max_dim;
        }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        dst_rgba = (uint8_t *)malloc((size_t)dw * (size_t)dh * 4U);
        if (dst_rgba == NULL) {
            free(src_rgba);
            return false;
        }
        /* Exact integer pixel-area overlap downsampler (in-memory only; never modifies files on disk). */
        if (ush_image_resample_rgba(src_rgba, (uint32_t)sw_i, (uint32_t)sh_i,
                                    (uint32_t)dw, (uint32_t)dh, dst_rgba) != USH_OK) {
            free(dst_rgba);
            free(src_rgba);
            return false;
        }
        free(src_rgba);
    } else {
        dst_rgba = src_rgba;
    }

    uint8_t ar = 96U, ag = 124U, ab = 158U;
    ush_image_average_rgb(dst_rgba, (uint32_t)dw, (uint32_t)dh, &ar, &ag, &ab);
    if (avg_r != NULL) *avg_r = ar;
    if (avg_g != NULL) *avg_g = ag;
    if (avg_b != NULL) *avg_b = ab;
    if (out_opaque != NULL) {
        *out_opaque = (fmt == USH_IMAGE_FORMAT_JPEG) ? true : rgba_pixels_all_opaque(dst_rgba, dw, dh);
    }

    *out_rgba = dst_rgba;
    *out_w = dw;
    *out_h = dh;
    return true;
}

static bool find_sidecar_image(const char *audio_path, char out_path[PATH_MAX]) {
    if (audio_path == NULL || audio_path[0] == '\0') return false;
    size_t len = strlen(audio_path);
    if (has_cover_image_ext(audio_path, len) && access(audio_path, R_OK) == 0) {
        snprintf(out_path, PATH_MAX, "%s", audio_path);
        return true;
    }
    const char *slash = strrchr(audio_path, '/');
    if (slash == NULL || slash == audio_path) return false;
    size_t dlen = (size_t)(slash - audio_path);
    if (dlen + 20U >= PATH_MAX) return false;

    /* Check directory existence once before probing candidate cover filenames. */
    memcpy(out_path, audio_path, dlen);
    out_path[dlen] = '\0';
    if (access(out_path, X_OK) != 0) return false;

    static const char *const names[] = {
        "cover.png", "cover.jpg", "cover.jpeg",
        "folder.png", "folder.jpg",
        "front.png", "front.jpg",
        "album.png", "album.jpg",
        "Cover.png", "Cover.jpg",
        "Folder.png", "Folder.jpg",
    };
    for (size_t i = 0U; i < sizeof(names) / sizeof(names[0]); ++i) {
        size_t nlen = strlen(names[i]);
        out_path[dlen] = '/';
        memcpy(out_path + dlen + 1U, names[i], nlen + 1U);
        if (access(out_path, R_OK) == 0) {
            return true;
        }
    }
    return false;
}

static uint64_t icon_fnv1a64_bytes(const char *s, size_t len) {
    uint64_t h = UINT64_C(14695981039346656037);
    if (s == NULL) return h;
    for (size_t i = 0U; i < len; ++i) {
        h ^= (uint64_t)(unsigned char)s[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static bool sidecar_miss_sample_match(const char sample[64], const char *s, size_t len) {
    if (len <= 64U) return len == 0U || memcmp(sample, s, len) == 0;
    return memcmp(sample, s, 48U) == 0 && memcmp(sample + 48U, s + (len - 16U), 16U) == 0;
}

static void sidecar_miss_sample_fill(char sample[64], const char *s, size_t len) {
    if (len <= 64U) {
        if (len > 0U) memcpy(sample, s, len);
    } else {
        memcpy(sample, s, 48U);
        memcpy(sample + 48U, s + (len - 16U), 16U);
    }
}

static bool sidecar_miss_lookup(const mzt_icon_bank *bank, int bucket, const char *dir, size_t dlen) {
    if (bank == NULL || dir == NULL || dlen == 0U) return false;
    uint64_t h = icon_fnv1a64_bytes(dir, dlen) ^ ((uint64_t)(uint32_t)bucket * UINT64_C(0x9e3779b97f4a7c15));
    uint32_t base = (uint32_t)(h & (uint64_t)(MZT_SIDECAR_MISS_MASK & ~1U));
    for (uint32_t w = 0U; w < 2U; ++w) {
        const mzt_sidecar_miss_entry *e = &bank->sidecar_misses[base + w];
        if (e->valid && e->hash == h && e->bucket == bucket && e->len == (uint32_t)dlen &&
            sidecar_miss_sample_match(e->sample, dir, dlen)) {
            return true;
        }
    }
    return false;
}

static void sidecar_miss_record(mzt_icon_bank *bank, int bucket, const char *dir, size_t dlen) {
    if (bank == NULL || dir == NULL || dlen == 0U) return;
    uint64_t h = icon_fnv1a64_bytes(dir, dlen) ^ ((uint64_t)(uint32_t)bucket * UINT64_C(0x9e3779b97f4a7c15));
    uint32_t base = (uint32_t)(h & (uint64_t)(MZT_SIDECAR_MISS_MASK & ~1U));
    uint32_t w = !bank->sidecar_misses[base].valid ? 0U
               : (!bank->sidecar_misses[base + 1U].valid ? 1U : (uint32_t)(bank->lru_clock & 1ULL));
    mzt_sidecar_miss_entry *e = &bank->sidecar_misses[base + w];
    e->hash = h;
    e->bucket = bucket;
    e->len = (uint32_t)dlen;
    sidecar_miss_sample_fill(e->sample, dir, dlen);
    e->valid = true;
}

static void sidecar_miss_clear(mzt_icon_bank *bank, int bucket, const char *dir, size_t dlen) {
    if (bank == NULL || dir == NULL || dlen == 0U) return;
    uint64_t h = icon_fnv1a64_bytes(dir, dlen) ^ ((uint64_t)(uint32_t)bucket * UINT64_C(0x9e3779b97f4a7c15));
    uint32_t base = (uint32_t)(h & (uint64_t)(MZT_SIDECAR_MISS_MASK & ~1U));
    for (uint32_t w = 0U; w < 2U; ++w) {
        mzt_sidecar_miss_entry *e = &bank->sidecar_misses[base + w];
        if (e->valid && e->hash == h && e->bucket == bucket && e->len == (uint32_t)dlen &&
            sidecar_miss_sample_match(e->sample, dir, dlen)) {
            e->valid = false;
        }
    }
}

/* ==================== O(1) Tombstone Cover Hash, Fallback Index & Worker Pool ==================== */

enum {
    MZT_COVER_HASH_EMPTY = -1,
    MZT_COVER_HASH_TOMB = -2,
    MZT_UPLOAD_BYTE_BUDGET = 4U * 1024U * 1024U,
};

#define MZT_UPLOAD_TIME_BUDGET_MS 1.5
#define MZT_COVER_RETRY_MS 5000.0

static uint64_t icon_fnv1a64(const char *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    if (s == NULL) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p != 0U; ++p) {
        h ^= (uint64_t)(*p);
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static bool icon_bank_ensure_covers(mzt_icon_bank *bank) {
    if (bank == NULL) return false;
    if (bank->covers != NULL) return true;
    bank->covers = (mzt_cover_entry *)calloc((size_t)MZT_COVER_CACHE_SLOTS, sizeof(*bank->covers));
    return bank->covers != NULL;
}

static void cover_fallback_reset(mzt_icon_bank *bank) {
    for (int i = 0; i < MZT_COVER_FALLBACK_BUCKETS; ++i) {
        bank->cover_cid_heads[i] = -1;
        bank->cover_id_heads[i] = -1;
    }
    for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
        bank->cover_cid_next[i] = -1;
        bank->cover_id_next[i] = -1;
    }
}

static void cover_fallback_unlink(mzt_icon_bank *bank, int slot_idx) {
    if (bank == NULL || bank->covers == NULL || slot_idx < 0 || slot_idx >= MZT_COVER_CACHE_SLOTS) return;
    const mzt_cover_entry *e = &bank->covers[slot_idx];
    if (e->content_id[0] != '\0') {
        uint32_t b = (uint32_t)(icon_fnv1a64(e->content_id) & (uint64_t)(MZT_COVER_FALLBACK_BUCKETS - 1));
        int16_t *cur = &bank->cover_cid_heads[b];
        while (*cur >= 0) {
            if (*cur == (int16_t)slot_idx) {
                *cur = bank->cover_cid_next[slot_idx];
                break;
            }
            cur = &bank->cover_cid_next[*cur];
        }
        bank->cover_cid_next[slot_idx] = -1;
    }
    if (e->identity_hash != 0ULL) {
        uint32_t b = (uint32_t)(e->identity_hash & (uint64_t)(MZT_COVER_FALLBACK_BUCKETS - 1));
        int16_t *cur = &bank->cover_id_heads[b];
        while (*cur >= 0) {
            if (*cur == (int16_t)slot_idx) {
                *cur = bank->cover_id_next[slot_idx];
                break;
            }
            cur = &bank->cover_id_next[*cur];
        }
        bank->cover_id_next[slot_idx] = -1;
    }
}

static void cover_fallback_link(mzt_icon_bank *bank, int slot_idx) {
    if (bank == NULL || bank->covers == NULL || slot_idx < 0 || slot_idx >= MZT_COVER_CACHE_SLOTS) return;
    const mzt_cover_entry *e = &bank->covers[slot_idx];
    if (!e->occupied || e->slot == 0U) return;
    if (e->content_id[0] != '\0') {
        uint32_t b = (uint32_t)(icon_fnv1a64(e->content_id) & (uint64_t)(MZT_COVER_FALLBACK_BUCKETS - 1));
        bank->cover_cid_next[slot_idx] = bank->cover_cid_heads[b];
        bank->cover_cid_heads[b] = (int16_t)slot_idx;
    }
    if (e->identity_hash != 0ULL) {
        uint32_t b = (uint32_t)(e->identity_hash & (uint64_t)(MZT_COVER_FALLBACK_BUCKETS - 1));
        bank->cover_id_next[slot_idx] = bank->cover_id_heads[b];
        bank->cover_id_heads[b] = (int16_t)slot_idx;
    }
}

static void cover_hash_rebuild(mzt_icon_bank *bank) {
    for (int i = 0; i < MZT_COVER_HASH_CAP; ++i) {
        bank->cover_hash[i] = MZT_COVER_HASH_EMPTY;
    }
    bank->cover_hash_live = 0;
    bank->cover_hash_tombstones = 0;
    cover_fallback_reset(bank);
    if (bank->covers == NULL) return;
    uint32_t mask = (uint32_t)(MZT_COVER_HASH_CAP - 1);
    for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
        if (!bank->covers[i].occupied) continue;
        uint32_t idx = (uint32_t)(icon_fnv1a64(bank->covers[i].key) & (uint64_t)mask);
        while (bank->cover_hash[idx] >= 0) {
            idx = (idx + 1U) & mask;
        }
        bank->cover_hash[idx] = (int16_t)i;
        bank->cover_hash_live++;
        cover_fallback_link(bank, i);
    }
}

static int cover_hash_find(const mzt_icon_bank *bank, const char *key) {
    if (bank == NULL || bank->covers == NULL || key == NULL) return -1;
    uint32_t mask = (uint32_t)(MZT_COVER_HASH_CAP - 1);
    uint32_t idx = (uint32_t)(icon_fnv1a64(key) & (uint64_t)mask);
    for (int probes = 0; probes < MZT_COVER_HASH_CAP; ++probes) {
        int16_t slot = bank->cover_hash[idx];
        if (slot == MZT_COVER_HASH_EMPTY) return -1;
        if (slot >= 0 && slot < MZT_COVER_CACHE_SLOTS && bank->covers[slot].occupied &&
            strcmp(bank->covers[slot].key, key) == 0) {
            return (int)slot;
        }
        idx = (idx + 1U) & mask;
    }
    return -1;
}

static void cover_hash_remove(mzt_icon_bank *bank, int slot_idx) {
    if (bank == NULL || bank->covers == NULL || slot_idx < 0 || slot_idx >= MZT_COVER_CACHE_SLOTS) return;
    if (!bank->covers[slot_idx].occupied) return;
    uint32_t mask = (uint32_t)(MZT_COVER_HASH_CAP - 1);
    uint32_t idx = (uint32_t)(icon_fnv1a64(bank->covers[slot_idx].key) & (uint64_t)mask);
    for (int probes = 0; probes < MZT_COVER_HASH_CAP; ++probes) {
        int16_t slot = bank->cover_hash[idx];
        if (slot == MZT_COVER_HASH_EMPTY) return;
        if (slot == (int16_t)slot_idx) {
            bank->cover_hash[idx] = MZT_COVER_HASH_TOMB;
            if (bank->cover_hash_live > 0) bank->cover_hash_live--;
            bank->cover_hash_tombstones++;
            return;
        }
        idx = (idx + 1U) & mask;
    }
}

static void cover_hash_insert(mzt_icon_bank *bank, int slot_idx) {
    if (bank == NULL || bank->covers == NULL || slot_idx < 0 || slot_idx >= MZT_COVER_CACHE_SLOTS ||
        !bank->covers[slot_idx].occupied) {
        return;
    }
    if ((bank->cover_hash_live + bank->cover_hash_tombstones) > (MZT_COVER_HASH_CAP * 7) / 10 ||
        bank->cover_hash_tombstones > MZT_COVER_HASH_CAP / 4) {
        cover_hash_rebuild(bank);
        return;
    }
    uint32_t mask = (uint32_t)(MZT_COVER_HASH_CAP - 1);
    uint32_t idx = (uint32_t)(icon_fnv1a64(bank->covers[slot_idx].key) & (uint64_t)mask);
    int first_tomb = -1;
    for (int probes = 0; probes < MZT_COVER_HASH_CAP; ++probes) {
        int16_t cur = bank->cover_hash[idx];
        if (cur == (int16_t)slot_idx) {
            return;
        }
        if (cur == MZT_COVER_HASH_TOMB) {
            if (first_tomb < 0) first_tomb = (int)idx;
        } else if (cur == MZT_COVER_HASH_EMPTY) {
            if (first_tomb >= 0) {
                bank->cover_hash[first_tomb] = (int16_t)slot_idx;
                if (bank->cover_hash_tombstones > 0) bank->cover_hash_tombstones--;
            } else {
                bank->cover_hash[idx] = (int16_t)slot_idx;
            }
            bank->cover_hash_live++;
            cover_fallback_link(bank, slot_idx);
            return;
        }
        idx = (idx + 1U) & mask;
    }
    cover_hash_rebuild(bank);
}

static void cover_clear_entry(mzt_icon_bank *bank, mzt_renderer *r, int slot_idx, bool drop_gpu) {
    if (bank == NULL || bank->covers == NULL || slot_idx < 0 || slot_idx >= MZT_COVER_CACHE_SLOTS) return;
    mzt_cover_entry *e = &bank->covers[slot_idx];
    if (!e->occupied) return;
    if (e->pixel_bytes > 0U) {
        bank->resident_bytes = (bank->resident_bytes >= (size_t)e->pixel_bytes)
            ? (bank->resident_bytes - (size_t)e->pixel_bytes) : 0U;
    }
    uint32_t old_slot = e->slot;
    cover_fallback_unlink(bank, slot_idx);
    cover_hash_remove(bank, slot_idx);
    memset(e, 0, sizeof(*e));
    if (drop_gpu && r != NULL && old_slot != 0U) {
        mzt_renderer_drop_image(r, old_slot);
    }
}

static int cover_pick_lru_slot(const mzt_icon_bank *bank, bool allow_evict_loaded) {
    if (bank == NULL || bank->covers == NULL) return -1;
    int empty_idx = -1;
    int miss_lru_idx = -1;
    uint64_t miss_lru_min = UINT64_MAX;
    int noncrit_lru_idx = -1;
    uint64_t noncrit_lru_min = UINT64_MAX;
    int lru_idx = 0;
    uint64_t lru_min = UINT64_MAX;
    for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
        const mzt_cover_entry *e = &bank->covers[i];
        if (!e->occupied) {
            if (empty_idx < 0) empty_idx = i;
            continue;
        }
        if (e->slot == 0U && e->last_used < miss_lru_min) {
            miss_lru_min = e->last_used;
            miss_lru_idx = i;
        }
        if (e->critical_frame != bank->frame_epoch && e->last_used < noncrit_lru_min) {
            noncrit_lru_min = e->last_used;
            noncrit_lru_idx = i;
        }
        if (e->last_used < lru_min) {
            lru_min = e->last_used;
            lru_idx = i;
        }
    }
    if (empty_idx >= 0) return empty_idx;
    if (miss_lru_idx >= 0) return miss_lru_idx;
    if (!allow_evict_loaded) return -1;
    return noncrit_lru_idx >= 0 ? noncrit_lru_idx : lru_idx;
}

static void cover_enforce_byte_budget(mzt_icon_bank *bank, mzt_renderer *r,
                                      int exclude_idx, size_t incoming_bytes) {
    if (bank == NULL || bank->covers == NULL || incoming_bytes == 0U) return;
    size_t replaced_bytes = 0U;
    if (exclude_idx >= 0 && exclude_idx < MZT_COVER_CACHE_SLOTS && bank->covers[exclude_idx].occupied) {
        replaced_bytes = (size_t)bank->covers[exclude_idx].pixel_bytes;
    }
    for (;;) {
        size_t base_bytes = bank->resident_bytes >= replaced_bytes
            ? (bank->resident_bytes - replaced_bytes) : 0U;
        if (base_bytes + incoming_bytes <= (size_t)MZT_COVER_RESIDENT_BUDGET_BYTES) break;
        int victim_noncrit = -1;
        uint64_t noncrit_min = UINT64_MAX;
        int victim_any = -1;
        uint64_t any_min = UINT64_MAX;
        for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
            if (i == exclude_idx) continue;
            const mzt_cover_entry *e = &bank->covers[i];
            if (!e->occupied || e->slot == 0U || e->pixel_bytes == 0U) continue;
            if (e->critical_frame != bank->frame_epoch && e->last_used < noncrit_min) {
                noncrit_min = e->last_used;
                victim_noncrit = i;
            }
            if (e->last_used < any_min) {
                any_min = e->last_used;
                victim_any = i;
            }
        }
        int victim = victim_noncrit >= 0 ? victim_noncrit : victim_any;
        if (victim < 0) break;
        cover_clear_entry(bank, r, victim, true);
    }
}

static void cover_attach_identity(mzt_icon_bank *bank, int slot_idx,
                                  const char *content_id, uint64_t identity_hash, bool is_critical) {
    if (bank == NULL || bank->covers == NULL || slot_idx < 0 || slot_idx >= MZT_COVER_CACHE_SLOTS) return;
    mzt_cover_entry *e = &bank->covers[slot_idx];
    if (!e->occupied || e->slot == 0U) return;
    bool need_relink = false;
    bool want_cid = (content_id != NULL && content_id[0] != '\0' && strcmp(e->content_id, content_id) != 0);
    bool want_id = (identity_hash != 0ULL && e->identity_hash != identity_hash);
    if (is_critical) e->critical_frame = bank->frame_epoch;
    if (!want_cid && !want_id) return;
    need_relink = true;
    if (need_relink) cover_fallback_unlink(bank, slot_idx);
    if (want_cid) {
        snprintf(e->content_id, sizeof(e->content_id), "%s", content_id);
    }
    if (want_id) {
        e->identity_hash = identity_hash;
    }
    if (need_relink) cover_fallback_link(bank, slot_idx);
}

static int cover_fallback_score_better(int cand_bucket, int best_bucket, int target_bucket) {
    if (best_bucket <= 0) return 1;
    bool adequate = cand_bucket >= target_bucket;
    if (adequate != (best_bucket >= target_bucket)) return adequate;
    return adequate ? cand_bucket < best_bucket : cand_bucket > best_bucket;
}

uint32_t mzt_icon_bank_find_resident_fallback(mzt_icon_bank *bank, const char *content_id,
                                              const char *identity_key, int target_phys_px,
                                              uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    if (bank == NULL || bank->covers == NULL) return 0U;
    int target_bucket = mzt_cover_bucket_px(target_phys_px);
    int best_idx = -1;
    int best_bucket = 0;

    if (content_id != NULL && content_id[0] != '\0') {
        uint32_t b = (uint32_t)(icon_fnv1a64(content_id) & (uint64_t)(MZT_COVER_FALLBACK_BUCKETS - 1));
        for (int16_t cur = bank->cover_cid_heads[b]; cur >= 0; cur = bank->cover_cid_next[cur]) {
            const mzt_cover_entry *e = &bank->covers[cur];
            if (!e->occupied || e->slot == 0U || strcmp(e->content_id, content_id) != 0) continue;
            int eb = e->bucket_px > 0U ? (int)e->bucket_px : 256;
            if (cover_fallback_score_better(eb, best_bucket, target_bucket)) {
                best_idx = (int)cur;
                best_bucket = eb;
            }
        }
    }
    if (best_idx < 0 && identity_key != NULL && identity_key[0] != '\0') {
        uint64_t ih = icon_fnv1a64(identity_key);
        if (ih != 0ULL) {
            uint32_t b = (uint32_t)(ih & (uint64_t)(MZT_COVER_FALLBACK_BUCKETS - 1));
            for (int16_t cur = bank->cover_id_heads[b]; cur >= 0; cur = bank->cover_id_next[cur]) {
                const mzt_cover_entry *e = &bank->covers[cur];
                if (!e->occupied || e->slot == 0U || e->identity_hash != ih) continue;
                int eb = e->bucket_px > 0U ? (int)e->bucket_px : 256;
                if (cover_fallback_score_better(eb, best_bucket, target_bucket)) {
                    best_idx = (int)cur;
                    best_bucket = eb;
                }
            }
        }
    }
    if (best_idx < 0) return 0U;
    mzt_cover_entry *hit = &bank->covers[best_idx];
    hit->last_used = ++bank->lru_clock;
    if (out_r != NULL) *out_r = hit->avg_r;
    if (out_g != NULL) *out_g = hit->avg_g;
    if (out_b != NULL) *out_b = hit->avg_b;
    return hit->slot;
}

static bool stat_png_file(const char *path, int64_t *out_mtime_sec,
                          int64_t *out_mtime_nsec, int64_t *out_size) {
    if (path == NULL || path[0] == '\0') return false;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (out_mtime_sec != NULL) *out_mtime_sec = (int64_t)st.st_mtim.tv_sec;
    if (out_mtime_nsec != NULL) *out_mtime_nsec = (int64_t)st.st_mtim.tv_nsec;
    if (out_size != NULL) *out_size = (int64_t)st.st_size;
    return true;
}

/* "<kind>:<bucket>:<path>". A path that does not fit keeps its beginning and
 * ends in a hash of the whole path, so distinct paths keep distinct keys. */
static void cover_cache_key(char out[MZT_COVER_KEY_CAP], const char *kind, int bucket,
                            const char *path, size_t path_len) {
    int prefix = snprintf(out, MZT_COVER_KEY_CAP, "%s:%d:", kind, bucket);
    size_t room = (size_t)MZT_COVER_KEY_CAP - (size_t)prefix - 1U;
    if (path_len <= room) {
        memcpy(out + prefix, path, path_len);
        out[(size_t)prefix + path_len] = '\0';
        return;
    }
    char tail[18];
    (void)snprintf(tail, sizeof(tail), "#%016llx",
                   (unsigned long long)icon_fnv1a64_bytes(path, path_len));
    size_t keep = room - (sizeof(tail) - 1U);
    memcpy(out + prefix, path, keep);
    memcpy(out + (size_t)prefix + keep, tail, sizeof(tail));
}

/* Empty when the whole path does not fit: part of a path names another file. */
static void cover_file_path(char out[MZT_COVER_PATH_CAP], const char *path) {
    size_t len = strlen(path);
    if (len < (size_t)MZT_COVER_PATH_CAP) memcpy(out, path, len + 1U);
    else out[0] = '\0';
}

uint8_t *mzt_icon_bank_rehydrate_cover_rgba(void *ctx, uint32_t slot, int *out_w, int *out_h) {
    if (out_w != NULL) *out_w = 0;
    if (out_h != NULL) *out_h = 0;
    const mzt_icon_bank *bank = (const mzt_icon_bank *)ctx;
    if (bank == NULL) return NULL;
    if (slot >= (uint32_t)MZT_IMG_PLACEHOLDER_BASE && slot <= (uint32_t)MZT_IMG_PLACEHOLDER_MAX) {
        uint32_t pidx = slot - (uint32_t)MZT_IMG_PLACEHOLDER_BASE;
        if (pidx >= (uint32_t)MZT_PLACEHOLDER_POOL_SLOTS) return NULL;
        const mzt_placeholder_pool_slot *ps = &bank->placeholder_pool[pidx];
        if (!ps->used || ps->len == 0U) return NULL;
        uint8_t *rgba = NULL;
        int w = 0, h = 0;
        if (!mzt_placeholder1_decode_rgba(ps->bytes, (size_t)ps->len, &rgba, &w, &h)) return NULL;
        if (out_w != NULL) *out_w = w;
        if (out_h != NULL) *out_h = h;
        return rgba;
    }
    if (bank->covers == NULL ||
        slot < (uint32_t)MZT_IMG_COVER_BASE || slot > (uint32_t)MZT_IMG_COVER_MAX) {
        return NULL;
    }
    int idx = (int)(slot - (uint32_t)MZT_IMG_COVER_BASE);
    if (idx < 0 || idx >= MZT_COVER_CACHE_SLOTS) return NULL;
    const mzt_cover_entry *e = &bank->covers[idx];
    if (!e->occupied || e->slot != slot) return NULL;
    const char *path = e->file_path;
    if (path[0] == '\0' || e->stale) return NULL;
    int max_dim = e->bucket_px > 0U ? (int)e->bucket_px : 256;
    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    if (!load_image_downscaled(path, max_dim, &rgba, &w, &h, NULL, NULL, NULL, NULL, NULL)) {
        return NULL;
    }
    /* A replacement at the same path must pass through normal resolution
     * before it can inherit a slot, its alpha flags or a display identity. */
    int64_t sec, nsec, bytes;
    if (!e->has_file_stat || !stat_png_file(path, &sec, &nsec, &bytes) ||
        e->file_mtime_sec != sec || e->file_mtime_nsec != nsec || e->file_size != bytes) {
        free(rgba);
        return NULL;
    }
    if (out_w != NULL) *out_w = w;
    if (out_h != NULL) *out_h = h;
    return rgba;
}

/* Reserve the largest possible downscaled payload (or one missing-file path)
 * before starting I/O. The same reservation follows a result across a busy upload. */
static size_t decode_charge(int bucket) {
    size_t pixels = (size_t)bucket * (size_t)bucket * 4U;
    return pixels < PATH_MAX ? PATH_MAX : pixels;
}

static void release_decode(mzt_icon_bank *bank, int bucket) {
    --bank->reserved_count;
    bank->reserved_bytes -= decode_charge(bucket);
    if (bank->pending_count != 0U) pthread_cond_signal(&bank->cv);
}

/* Preserve FIFO within each class. After a burst, let one ordinary visible
 * request use the next available reservation, even under sustained pressure. */
static bool prefer_decode(bool critical, uint64_t frame, bool best_critical,
                          uint64_t best_frame, unsigned burst) {
    if (frame != best_frame) return frame > best_frame;
    return critical != best_critical && critical == (burst < 3U);
}

static size_t next_decode(const mzt_icon_bank *bank) {
    size_t best = SIZE_MAX;
    for (size_t i = 0; i < bank->pending_count; ++i) {
        const mzt_icon_decode_job *j = &bank->pending[i];
        /* During display-list construction, wait for an actual consumer to
         * renew previous-frame demand before committing another worker. */
        if (j->last_requested_frame != bank->frame_epoch) continue;
        size_t reserve = j->is_critical || bank->critical_dispatches >= 3U
            ? 0U : MZT_DECODE_CRITICAL_RESERVE;
        if (bank->reserved_count + reserve >= MZT_DECODE_RESULT_LIMIT ||
            bank->reserved_bytes + decode_charge(j->max_dim) + reserve * decode_charge(512) >
                MZT_DECODE_RESULT_BYTES) continue;
        if (best == SIZE_MAX || prefer_decode(j->is_critical, j->last_requested_frame,
                bank->pending[best].is_critical, bank->pending[best].last_requested_frame,
                bank->critical_dispatches)) best = i;
    }
    return best;
}

static void *icon_decode_worker(void *arg) {
    mzt_icon_worker_arg *warg = (mzt_icon_worker_arg *)arg;
    mzt_icon_bank *bank = warg->bank;
    int widx = warg->worker_idx;
    for (;;) {
        pthread_mutex_lock(&bank->mu);
        size_t best_idx;
        while (!bank->worker_stop && (best_idx = next_decode(bank)) == SIZE_MAX) {
            pthread_cond_wait(&bank->cv, &bank->mu);
        }
        if (bank->worker_stop) {
            bank->has_inflight[widx] = false;
            bank->inflight_keys[widx][0] = '\0';
            bank->inflight_requested_frames[widx] = 0ULL;
            bank->inflight_critical[widx] = false;
            pthread_mutex_unlock(&bank->mu);
            break;
        }
        mzt_icon_decode_job job = bank->pending[best_idx];
        if (best_idx + 1U < bank->pending_count) {
            memmove(&bank->pending[best_idx], &bank->pending[best_idx + 1U],
                    (bank->pending_count - best_idx - 1U) * sizeof(bank->pending[0]));
        }
        bank->pending_count--;

        bank->reserved_count++;
        bank->reserved_bytes += decode_charge(job.max_dim);
        bank->critical_dispatches = job.is_critical ? bank->critical_dispatches + 1U : 0U;
        snprintf(bank->inflight_keys[widx], sizeof(bank->inflight_keys[widx]), "%s", job.cache_key);
        bank->inflight_requested_frames[widx] = job.last_requested_frame;
        bank->inflight_critical[widx] = job.is_critical;
        bank->has_inflight[widx] = true;
        pthread_mutex_unlock(&bank->mu);

        double started = job.trace_id ? mzt_now_ms() : 0.0;
        uint8_t *rgba = NULL;
        int w = 0, h = 0;
        uint8_t ar = 96U, ag = 124U, ab = 158U;
        int64_t fms = 0, fmn = 0, fsz = 0;
        bool has_stat = false;
        bool ok = false;
        bool is_opaque = false;
        bool enoent = false;
        char resolved_path[MZT_COVER_PATH_CAP];
        resolved_path[0] = '\0';
        int target_dim = job.max_dim > 0 ? job.max_dim : 256;
        if (job.is_sidecar) {
            char sidecar_path[PATH_MAX];
            if (find_sidecar_image(job.path, sidecar_path)) {
                cover_file_path(resolved_path, sidecar_path);
                has_stat = stat_png_file(sidecar_path, &fms, &fmn, &fsz);
                ok = load_image_downscaled(sidecar_path, target_dim, &rgba, &w, &h, &ar, &ag, &ab,
                                           &is_opaque, NULL);
            }
        } else {
            cover_file_path(resolved_path, job.path);
            has_stat = stat_png_file(job.path, &fms, &fmn, &fsz);
            ok = load_image_downscaled(job.path, target_dim, &rgba, &w, &h, &ar, &ag, &ab,
                                       &is_opaque, &enoent);
        }

        double decoded = job.trace_id ? mzt_now_ms() : 0.0;
        pthread_mutex_lock(&bank->mu);
        bool cancelled = bank->worker_stop || !bank->inflight_keys[widx][0];
        bank->has_inflight[widx] = false;
        bank->inflight_keys[widx][0] = '\0';
        uint32_t wake = 0U;
        if (cancelled) {
            free(rgba);
            release_decode(bank, target_dim);
        } else {
            if (!bank->completed_count) wake = bank->ready_event;
            mzt_icon_decode_result *res = &bank->completed[bank->completed_count++];
            *res = (mzt_icon_decode_result){
                .identity_hash = job.identity_hash, .rgba = rgba,
                .enoent = !ok && !job.is_sidecar && enoent,
                .width = w, .height = h, .bucket_px = target_dim,
                .avg_r = ar, .avg_g = ag, .avg_b = ab,
                .file_mtime_sec = fms, .file_mtime_nsec = fmn, .file_size = fsz,
                .has_file_stat = has_stat, .ok = ok, .is_opaque = is_opaque,
                .is_sidecar = job.is_sidecar, .is_critical = bank->inflight_critical[widx],
                .last_requested_frame = bank->inflight_requested_frames[widx],
                .trace_id = job.trace_id, .queued_ms = job.queued_ms,
            };
            snprintf(res->cache_key, sizeof(res->cache_key), "%s", job.cache_key);
            snprintf(res->file_path, sizeof(res->file_path), "%s", resolved_path);
            snprintf(res->content_id, sizeof(res->content_id), "%s", job.content_id);
            if (res->enoent) res->enoent_path = icon_dup_str(job.path);
        }
        pthread_mutex_unlock(&bank->mu);
        if (wake) {
            SDL_Event event = {.type = wake};
            (void)SDL_PushEvent(&event);
        }
        if (job.trace_id) {
            fprintf(stderr, "art-render id=%llu queue_ms=%.3f decode_ms=%.3f result=%s\n",
                    (unsigned long long)job.trace_id, started - job.queued_ms, decoded - started,
                    cancelled ? "obsolete" : ok ? "ready" : enoent ? "missing" : "failed");
        }
    }
    return NULL;
}

static void icon_bank_enqueue_async(mzt_icon_bank *bank, const char *cache_key,
                                    const char *path, const char *content_id,
                                    uint64_t identity_hash, int max_dim,
                                    bool is_sidecar, bool is_critical) {
    if (bank == NULL || !bank->sync_inited || cache_key == NULL || path == NULL) return;
    pthread_mutex_lock(&bank->mu);
    if (bank->worker_stop) {
        pthread_mutex_unlock(&bank->mu);
        return;
    }
    uint64_t req_frame = bank->frame_epoch;
    for (int w = 0; w < bank->worker_count; ++w) {
        if (bank->has_inflight[w] && strcmp(bank->inflight_keys[w], cache_key) == 0) {
            bank->inflight_critical[w] = is_critical ||
                (bank->inflight_requested_frames[w] == req_frame && bank->inflight_critical[w]);
            bank->inflight_requested_frames[w] = req_frame;
            pthread_mutex_unlock(&bank->mu);
            return;
        }
    }
    for (size_t i = 0U; i < bank->pending_count; ++i) {
        if (strcmp(bank->pending[i].cache_key, cache_key) == 0) {
            bank->pending[i].is_critical = is_critical ||
                (bank->pending[i].last_requested_frame == req_frame && bank->pending[i].is_critical);
            if (is_critical || bank->pending[i].last_requested_frame != req_frame) pthread_cond_signal(&bank->cv);
            bank->pending[i].last_requested_frame = req_frame;
            if (content_id != NULL && content_id[0] != '\0' && bank->pending[i].content_id[0] == '\0') {
                snprintf(bank->pending[i].content_id, sizeof(bank->pending[i].content_id), "%s", content_id);
            }
            if (identity_hash != 0ULL && bank->pending[i].identity_hash == 0ULL) {
                bank->pending[i].identity_hash = identity_hash;
            }
            pthread_mutex_unlock(&bank->mu);
            return;
        }
    }
    for (size_t i = 0U; i < bank->completed_count; ++i) {
        if (strcmp(bank->completed[i].cache_key, cache_key) == 0) {
            bank->completed[i].is_critical = is_critical ||
                (bank->completed[i].last_requested_frame == req_frame && bank->completed[i].is_critical);
            bank->completed[i].last_requested_frame = req_frame;
            if (content_id != NULL && content_id[0] != '\0' && bank->completed[i].content_id[0] == '\0') {
                snprintf(bank->completed[i].content_id, sizeof(bank->completed[i].content_id), "%s", content_id);
            }
            if (identity_hash != 0ULL && bank->completed[i].identity_hash == 0ULL) {
                bank->completed[i].identity_hash = identity_hash;
            }
            pthread_mutex_unlock(&bank->mu);
            return;
        }
    }

    if (!bank->worker_started) {
        if (!bank->pending) bank->pending = calloc(MZT_DECODE_PENDING_LIMIT, sizeof(*bank->pending));
        if (!bank->completed) bank->completed = calloc(MZT_DECODE_RESULT_LIMIT, sizeof(*bank->completed));
        if (!bank->pending || !bank->completed) {
            pthread_mutex_unlock(&bank->mu);
            return;
        }
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        int target_workers = (ncpu > 0L) ? (int)(ncpu / 2L) : 2;
        if (target_workers < 2) target_workers = 2;
        if (target_workers > MZT_ICON_MAX_WORKERS) target_workers = MZT_ICON_MAX_WORKERS;
        int created = 0;
        for (int w = 0; w < target_workers; ++w) {
            bank->worker_args[w].bank = bank;
            bank->worker_args[w].worker_idx = w;
            if (pthread_create(&bank->worker_threads[w], NULL, icon_decode_worker, &bank->worker_args[w]) == 0) {
                created++;
            } else {
                break;
            }
        }
        if (created > 0) {
            bank->worker_count = created;
            bank->worker_started = true;
        } else {
            pthread_mutex_unlock(&bank->mu);
            return;
        }
    }

    size_t idx = bank->pending_count;
    if (idx == MZT_DECODE_PENDING_LIMIT) {
        /* A fresh frame can displace old demand. Within a frame only a
         * critical request can displace an ordinary one, newest first. */
        for (size_t i = idx; i-- > 0U;) {
            const mzt_icon_decode_job *p = &bank->pending[i];
            if (p->last_requested_frame != req_frame) {
                idx = i;
                break;
            }
            if (idx == bank->pending_count && is_critical && !p->is_critical) idx = i;
        }
        if (idx == bank->pending_count) {
            pthread_mutex_unlock(&bank->mu);
            return;
        }
    } else {
        bank->pending_count++;
    }
    mzt_icon_decode_job *j = &bank->pending[idx];
    memset(j, 0, sizeof(*j));
    snprintf(j->cache_key, sizeof(j->cache_key), "%s", cache_key);
    snprintf(j->path, sizeof(j->path), "%s", path);
    if (content_id != NULL && content_id[0] != '\0') {
        snprintf(j->content_id, sizeof(j->content_id), "%s", content_id);
    }
    j->identity_hash = identity_hash;
    j->max_dim = max_dim > 0 ? max_dim : 256;
    j->is_sidecar = is_sidecar;
    j->is_critical = is_critical;
    if (bank->trace_enabled) {
        static _Atomic uint64_t serial;
        j->trace_id = atomic_fetch_add_explicit(&serial, 1U, memory_order_relaxed) + 1U;
        j->queued_ms = mzt_now_ms();
    }
    j->last_requested_frame = req_frame;
    pthread_cond_signal(&bank->cv);
    pthread_mutex_unlock(&bank->mu);
}

/* ==================== Public API ==================== */

void mzt_icon_bank_init(mzt_icon_bank *bank) {
    if (bank == NULL) return;
    memset(bank, 0, sizeof(*bank));
    bank->sync_decode = true;
    bank->frame_epoch = 1ULL;
    const char *trace = getenv("MUZAITEN_ARTWORK_TIMING");
    bank->trace_enabled = trace != NULL && strcmp(trace, "1") == 0;
    (void)icon_bank_ensure_covers(bank);
    cover_hash_rebuild(bank);
    if (pthread_mutex_init(&bank->mu, NULL) == 0) {
        if (pthread_cond_init(&bank->cv, NULL) == 0) {
            bank->sync_inited = true;
        } else {
            pthread_mutex_destroy(&bank->mu);
        }
    }
}

void mzt_icon_bank_destroy(mzt_icon_bank *bank) {
    if (bank == NULL) return;
    if (bank->sync_inited) {
        pthread_mutex_lock(&bank->mu);
        bank->worker_stop = true;
        int njoin = bank->worker_started ? bank->worker_count : 0;
        pthread_cond_broadcast(&bank->cv);
        pthread_mutex_unlock(&bank->mu);

        for (int w = 0; w < njoin; ++w) {
            (void)pthread_join(bank->worker_threads[w], NULL);
        }
        for (size_t i = 0U; i < bank->completed_count; ++i) {
            free(bank->completed[i].rgba);
            free(bank->completed[i].enoent_path);
        }
        free(bank->completed);
        free(bank->pending);
        pthread_cond_destroy(&bank->cv);
        pthread_mutex_destroy(&bank->mu);
    }
    for (size_t i = 0U; i < bank->enoent_count; ++i) {
        free(bank->enoent_paths[i]);
    }
    free(bank->enoent_paths);
    free(bank->covers);
    memset(bank, 0, sizeof(*bank));
    cover_hash_rebuild(bank);
}

void mzt_icon_bank_set_sync_decode(mzt_icon_bank *bank, bool sync_decode) {
    if (bank == NULL) return;
    bank->sync_decode = sync_decode;
}

void mzt_icon_bank_begin_frame(mzt_icon_bank *bank) {
    if (bank == NULL) return;
    if (bank->sync_inited) {
        pthread_mutex_lock(&bank->mu);
        bank->frame_epoch++;
        pthread_mutex_unlock(&bank->mu);
    } else {
        bank->frame_epoch++;
    }
}

static bool visible_image(const umber_frame *frame, const umber_command *cmd, int w, int h) {
    if (!(cmd->colour >> 24) || !(cmd->w > 0 && cmd->h > 0)) return false;
    float x = 0, y = 0, right = (float)w, bottom = (float)h;
    if (cmd->clip) {
        if (!frame->clips || cmd->clip > frame->clip_count) return false;
        const int32_t *clip = frame->clips + (size_t)(cmd->clip - 1U) * 4U;
        x = fmaxf(x, (float)clip[0]);
        y = fmaxf(y, (float)clip[1]);
        right = fminf(right, (float)clip[0] + (float)clip[2]);
        bottom = fminf(bottom, (float)clip[1] + (float)clip[3]);
    }
    return right > x && bottom > y && cmd->x < right && cmd->y < bottom &&
           cmd->x + cmd->w > x && cmd->y + cmd->h > y;
}

void mzt_icon_bank_trace_submission(mzt_icon_bank *bank, const umber_frame *frame, int width, int height) {
    if (!bank || !bank->trace_enabled || !bank->covers || !frame || !frame->commands) return;
    double now = mzt_now_ms();
    for (uint32_t i = 0; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_IMAGE || cmd->ref < MZT_IMG_COVER_BASE || cmd->ref > MZT_IMG_COVER_MAX) continue;
        mzt_cover_entry *e = &bank->covers[cmd->ref - MZT_IMG_COVER_BASE];
        if (!e->trace_id || e->slot != cmd->ref || !visible_image(frame, cmd, width, height)) continue;
        if (now - e->uploaded_ms <= 30000.0) {
            fprintf(stderr, "art-render id=%llu first_submit_ms=%.3f upload_to_submit_ms=%.3f\n",
                    (unsigned long long)e->trace_id, now - e->queued_ms, now - e->uploaded_ms);
        }
        e->trace_id = 0;
    }
}

bool mzt_icon_bank_has_pending(mzt_icon_bank *bank) {
    if (bank == NULL || !bank->sync_inited) return false;
    pthread_mutex_lock(&bank->mu);
    bool inflight_any = false;
    for (int w = 0; w < bank->worker_count; ++w) {
        if (bank->has_inflight[w]) {
            inflight_any = true;
            break;
        }
    }
    bool busy = (bank->pending_count > 0U || bank->completed_count > 0U || inflight_any);
    pthread_mutex_unlock(&bank->mu);
    return busy;
}

bool mzt_icon_bank_pump_decoded(mzt_icon_bank *bank, mzt_renderer *r, int max_uploads_per_frame) {
    if (bank == NULL || r == NULL || !bank->sync_inited || !icon_bank_ensure_covers(bank)) return false;

    bool uploaded_any = false;
    int uploaded_count = 0;
    size_t uploaded_bytes = 0U;
    double start_ms = mzt_now_ms();

    while (!mzt_renderer_image_backpressured(r)) {
        if (uploaded_count >= 1) {
            if (uploaded_bytes >= (size_t)MZT_UPLOAD_BYTE_BUDGET) break;
            if ((mzt_now_ms() - start_ms) >= MZT_UPLOAD_TIME_BUDGET_MS) break;
            if (max_uploads_per_frame > 0 && uploaded_count >= max_uploads_per_frame) break;
        }
        pthread_mutex_lock(&bank->mu);
        if (bank->completed_count == 0U) {
            pthread_mutex_unlock(&bank->mu);
            break;
        }
        size_t best_idx = 0U;
        for (size_t i = 1U; i < bank->completed_count; ++i) {
            if (prefer_decode(bank->completed[i].is_critical, bank->completed[i].last_requested_frame,
                              bank->completed[best_idx].is_critical, bank->completed[best_idx].last_requested_frame,
                              bank->critical_uploads)) {
                best_idx = i;
            }
        }
        mzt_icon_decode_result res = bank->completed[best_idx];
        if (uploaded_count && uploaded_bytes + decode_charge(res.bucket_px) > MZT_UPLOAD_BYTE_BUDGET) {
            pthread_mutex_unlock(&bank->mu);
            break;
        }
        bank->completed_count--;
        if (best_idx < bank->completed_count) {
            memmove(&bank->completed[best_idx], &bank->completed[best_idx + 1U],
                    (bank->completed_count - best_idx) * sizeof(bank->completed[0]));
        }
        pthread_mutex_unlock(&bank->mu);

        bool decoded = res.ok && res.rgba != NULL && res.width > 0 && res.height > 0;
        int existing = cover_hash_find(bank, res.cache_key);
        int target = decoded ? (existing >= 0 ? existing : cover_pick_lru_slot(bank, true)) : -1;
        size_t img_bytes = (decoded && (size_t)res.width <= SIZE_MAX / 4U / (size_t)res.height)
            ? ((size_t)res.width * (size_t)res.height * 4U) : 0U;
        if (target >= 0 && img_bytes > 0U) {
            cover_enforce_byte_budget(bank, r, target, img_bytes);
        }
        uint32_t slot = target >= 0 ? (uint32_t)(MZT_IMG_COVER_BASE + target) : 0U;
        uint64_t next_stamp = bank->lru_clock + 1ULL;
        double upload_start = res.trace_id ? mzt_now_ms() : 0.0;
        bool uploaded = slot != 0U &&
            mzt_renderer_set_cover_image_ex(r, slot, res.width, res.height, res.rgba,
                                            next_stamp, cover_upload_flags(res.is_opaque));
        double upload_end = res.trace_id ? mzt_now_ms() : 0.0;
        if (!uploaded && mzt_renderer_image_backpressured(r)) {
            /* Re-queue until the renderer retires an upload. */
            pthread_mutex_lock(&bank->mu);
            bank->completed[bank->completed_count++] = res;
            pthread_mutex_unlock(&bank->mu);
            break;
        }
        bank->critical_uploads = res.is_critical ? bank->critical_uploads + 1U : 0U;
        if (decoded) {
            if (uploaded) {
                mzt_cover_entry *e = &bank->covers[target];
                char keep_cid[65];
                keep_cid[0] = '\0';
                uint64_t keep_id_hash = 0ULL;
                if (existing >= 0) {
                    snprintf(keep_cid, sizeof(keep_cid), "%s", e->content_id);
                    keep_id_hash = e->identity_hash;
                }
                if (e->occupied) {
                    cover_clear_entry(bank, NULL, target, false);
                }
                uint64_t stamp = ++bank->lru_clock;
                *e = (mzt_cover_entry){
                    .identity_hash = res.identity_hash != 0ULL ? res.identity_hash : keep_id_hash,
                    .slot = slot,
                    .pixel_bytes = (uint32_t)img_bytes,
                    .bucket_px = (uint16_t)(res.bucket_px > 0 ? res.bucket_px : 256),
                    .avg_r = res.avg_r,
                    .avg_g = res.avg_g,
                    .avg_b = res.avg_b,
                    .last_used = stamp,
                    .resident_id = stamp,
                    .file_mtime_sec = res.file_mtime_sec,
                    .file_mtime_nsec = res.file_mtime_nsec,
                    .file_size = res.file_size,
                    .has_file_stat = res.has_file_stat,
                    .occupied = true,
                    .critical_frame = res.is_critical ? res.last_requested_frame : 0ULL,
                    .is_sidecar = res.is_sidecar,
                };
                if (res.trace_id) {
                    e->trace_id = res.trace_id;
                    e->queued_ms = res.queued_ms;
                    e->uploaded_ms = upload_end;
                    fprintf(stderr, "art-render id=%llu upload_ms=%.3f queued_to_upload_ms=%.3f bytes=%zu\n",
                            (unsigned long long)e->trace_id, e->uploaded_ms - upload_start,
                            e->uploaded_ms - e->queued_ms, img_bytes);
                }
                snprintf(e->key, sizeof(e->key), "%s", res.cache_key);
                snprintf(e->file_path, sizeof(e->file_path), "%s", res.file_path);
                if (res.content_id[0] != '\0') {
                    snprintf(e->content_id, sizeof(e->content_id), "%s", res.content_id);
                } else if (keep_cid[0] != '\0') {
                    snprintf(e->content_id, sizeof(e->content_id), "%s", keep_cid);
                }
                bank->resident_bytes += img_bytes;
                cover_hash_insert(bank, target);
                uploaded_any = true;
                uploaded_bytes += img_bytes;
                uploaded_count++;
            }
            free(res.rgba);
            free(res.enoent_path);
        } else {
            free(res.rgba);
            if (res.is_sidecar) {
                bank->lru_clock++;
                int miss_target = existing >= 0 ? existing : cover_pick_lru_slot(bank, false);
                if (miss_target >= 0) {
                    if (bank->covers[miss_target].occupied) {
                        cover_clear_entry(bank, r, miss_target, true);
                    }
                    mzt_cover_entry *e = &bank->covers[miss_target];
                    memset(e, 0, sizeof(*e));
                    snprintf(e->key, sizeof(e->key), "%s", res.cache_key);
                    e->last_used = bank->lru_clock;
                    e->occupied = true;
                    e->is_sidecar = true;
                    e->slot = 0U;
                    e->avg_r = 96U;
                    e->avg_g = 124U;
                    e->avg_b = 158U;
                    cover_hash_insert(bank, miss_target);
                }
            } else {
                if (res.enoent && res.enoent_path != NULL) {
                    icon_bank_record_enoent(bank, res.enoent_path);
                    if (existing >= 0) {
                        cover_clear_entry(bank, r, existing, true);
                    }
                    uploaded_any = true;
                } else {
                    /* A file that is there but cannot be read as a picture. Every failed
                     * read wakes the window, so asking again on the next frame would
                     * never end. */
                    if (existing >= 0 && bank->covers[existing].slot != 0U) uploaded_any = true;
                    int failed = existing >= 0 ? existing : cover_pick_lru_slot(bank, true);
                    if (failed >= 0) {
                        if (bank->covers[failed].occupied) cover_clear_entry(bank, r, failed, true);
                        mzt_cover_entry *e = &bank->covers[failed];
                        *e = (mzt_cover_entry){
                            .last_used = ++bank->lru_clock,
                            .retry_ms = mzt_now_ms() + MZT_COVER_RETRY_MS,
                            .file_mtime_sec = res.file_mtime_sec,
                            .file_mtime_nsec = res.file_mtime_nsec,
                            .file_size = res.file_size,
                            .has_file_stat = res.has_file_stat,
                            .occupied = true,
                        };
                        snprintf(e->key, sizeof(e->key), "%s", res.cache_key);
                        cover_hash_insert(bank, failed);
                    }
                }
            }
            free(res.enoent_path);
        }
        pthread_mutex_lock(&bank->mu);
        release_decode(bank, res.bucket_px);
        pthread_mutex_unlock(&bank->mu);
    }
    return uploaded_any;
}

bool mzt_icon_bank_pop_enoent(mzt_icon_bank *bank, char out_path[PATH_MAX]) {
    if (out_path != NULL) out_path[0] = '\0';
    if (bank == NULL || bank->enoent_count == 0U) return false;
    char *p = bank->enoent_paths[--bank->enoent_count];
    bank->enoent_paths[bank->enoent_count] = NULL;
    if (p == NULL) return false;
    if (out_path != NULL) {
        snprintf(out_path, PATH_MAX, "%s", p);
    }
    free(p);
    return true;
}

static bool png_cache_key_matches(const char *cache_key, const char *png_path) {
    if (cache_key == NULL || strncmp(cache_key, "png:", 4U) != 0) return false;
    if (png_path == NULL || png_path[0] == '\0') return true;
    const char *path = strchr(cache_key + 4U, ':');
    if (path == NULL) return false;
    if (strcmp(path + 1, png_path) == 0) return true;
    /* Only a key that fills its buffer can stand for a longer path. */
    if (strlen(cache_key) != (size_t)MZT_COVER_KEY_CAP - 1U) return false;
    char key[MZT_COVER_KEY_CAP];
    cover_cache_key(key, "png", atoi(cache_key + 4U), png_path, strlen(png_path));
    return strcmp(cache_key, key) == 0;
}

void mzt_icon_bank_sync(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th) {
    if (bank == NULL || r == NULL || th == NULL || mzt_renderer_image_backpressured(r)) return;

    float sx = 1.0f, sy = 1.0f;
    mzt_renderer_scale(r, &sx, &sy);
    float scale = fmaxf(sx, sy);
    if (!isfinite(scale) || scale < 0.5f) scale = 1.0f;
    if (scale > 4.0f) scale = 4.0f;
    int scale_key = (int)floorf(scale * 64.0f + 0.5f);

    bool scale_changed = (!bank->static_uploaded || bank->uploaded_scale_key != scale_key);
    int star_sz = mzt_icon_phys_px(16.0f, scale);
    int play_ov_sz = mzt_icon_phys_px(44.0f, scale);

    if (scale_changed) {
        int heart_sz = mzt_icon_phys_px(18.0f, scale);
        int chev_sz = mzt_icon_phys_px(12.0f, scale);
        int nav_sz = mzt_icon_phys_px(14.0f, scale);
        int trans_sz = mzt_icon_phys_px(20.0f, scale);
        int view_sz = mzt_icon_phys_px(16.0f, scale);
        int tri_sz = mzt_icon_phys_px(10.0f, scale);
        int ptr_w = mzt_icon_phys_px(24.0f, scale);
        int ptr_h = mzt_icon_phys_px(12.0f, scale);

        raster_star_mask(r, MZT_IMG_STAR_FULL, star_sz);
        raster_star_mask(r, MZT_IMG_STAR_EMPTY, star_sz);
        raster_star_half_colored(r, MZT_IMG_STAR_HALF_SEL, star_sz,
                                 MZT_RGBA(255, 255, 255, 255), MZT_RGBA(255, 255, 255, 64));
        raster_heart(r, MZT_IMG_HEART_OUTLINE, heart_sz, false);
        raster_heart(r, MZT_IMG_HEART_FILLED, heart_sz, true);
        raster_dislike(r, MZT_IMG_DISLIKE, heart_sz);
        raster_chevron(r, MZT_IMG_CHEVRON_DOWN, chev_sz, 0);
        raster_chevron(r, MZT_IMG_CHEVRON_RIGHT, chev_sz, 1);
        raster_chevron(r, MZT_IMG_UP_ARROW, chev_sz, 2);
        raster_chevron(r, MZT_IMG_CHEVRON_UP, chev_sz, 3);
        raster_chevron(r, MZT_IMG_CHEVRON_LEFT, chev_sz, 4);
        raster_check(r, MZT_IMG_CHECK, chev_sz);
        raster_clear_x(r, MZT_IMG_CLEAR_X, chev_sz);
        raster_close_x(r, MZT_IMG_CLOSE_X, chev_sz);
        raster_nav_icons(r, nav_sz);
        raster_transport_and_mode_icons(r, trans_sz);
        raster_view_icons(r, view_sz);
        raster_tri_disclosure(r, MZT_IMG_TRI_DOWN, tri_sz, true);
        raster_tri_disclosure(r, MZT_IMG_TRI_RIGHT, tri_sz, false);
        raster_pointer_up(r, MZT_IMG_POINTER_UP, ptr_w, ptr_h);
        if (!bank->static_uploaded) {
            raster_album_fallback(r, MZT_IMG_ALBUM_FALLBACK_LIGHT, false);
            raster_album_fallback(r, MZT_IMG_ALBUM_FALLBACK_DARK, true);
        }
        if (mzt_renderer_image_backpressured(r)) return;
        bank->static_uploaded = true;
        bank->uploaded_scale_key = scale_key;
    }

    if (scale_changed || !bank->theme_uploaded || bank->uploaded_theme != th->id ||
        bank->uploaded_star_filled != th->star_filled ||
        bank->uploaded_star_empty != th->star_empty ||
        bank->uploaded_accent != th->accent) {
        raster_star_half_colored(r, MZT_IMG_STAR_HALF, star_sz, th->star_filled, th->star_empty);
        raster_star_strips(r, MZT_IMG_STAR_STRIP_TABLE_BASE,
                           mzt_icon_phys_px(18.0f, scale), star_sz,
                           th->star_filled, th->star_empty);
        raster_play_overlay(r, MZT_IMG_PLAY_OVERLAY, play_ov_sz, th->accent);
        if (mzt_renderer_image_backpressured(r)) {
            bank->theme_uploaded = false;
            return;
        }
        bank->uploaded_theme = th->id;
        bank->uploaded_star_filled = th->star_filled;
        bank->uploaded_star_empty = th->star_empty;
        bank->uploaded_accent = th->accent;
        bank->theme_uploaded = true;
    }
}

uint32_t mzt_icon_bank_resolve_cover_sized(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                           const char *audio_path, const char *album_key,
                                           int target_phys_px,
                                           uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    uint32_t fallback = (th != NULL && th->is_dark)
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    /* Default subtle slate-blue accent for vinyl fallback covers */
    uint8_t def_r = 96U, def_g = 124U, def_b = 158U;
    if (out_r != NULL) *out_r = def_r;
    if (out_g != NULL) *out_g = def_g;
    if (out_b != NULL) *out_b = def_b;

    if (bank == NULL || r == NULL || audio_path == NULL || audio_path[0] == '\0' ||
        !icon_bank_ensure_covers(bank)) {
        return fallback;
    }

    const char *key = audio_path;
    uint64_t id_hash = (album_key != NULL && album_key[0] != '\0') ? icon_fnv1a64(album_key) : 0ULL;
    size_t key_len = strlen(key);
    bool key_is_img = has_cover_image_ext(key, key_len);
    const char *slash = strrchr(key, '/');
    size_t dir_len = (slash != NULL && slash > key) ? (size_t)(slash - key) : key_len;

    int bucket = mzt_cover_bucket_px(target_phys_px);

    /* Check O(1) LRU cache by (bucket, audio directory/path) FIRST so positive entries always win. */
    char dir_key[MZT_COVER_KEY_CAP];
    cover_cache_key(dir_key, "dir", bucket, key, dir_len);

    bank->lru_clock++;
    int found = cover_hash_find(bank, dir_key);
    if (found >= 0) {
        mzt_cover_entry *e = &bank->covers[found];
        e->last_used = bank->lru_clock;
        if (e->slot != 0U) {
            if (mzt_renderer_get_image(r, e->slot, NULL, NULL, NULL)) {
                if (id_hash != 0ULL) cover_attach_identity(bank, found, NULL, id_hash, false);
                if (out_r != NULL) *out_r = e->avg_r;
                if (out_g != NULL) *out_g = e->avg_g;
                if (out_b != NULL) *out_b = e->avg_b;
                return e->slot;
            }
            cover_clear_entry(bank, r, found, true);
        } else {
            return fallback;
        }
    }

    if (!key_is_img && slash != NULL && slash > key && sidecar_miss_lookup(bank, bucket, key, dir_len)) {
        return fallback;
    }

    if (!bank->sync_decode) {
        icon_bank_enqueue_async(bank, dir_key, audio_path, NULL, id_hash, bucket, true, false);
        return fallback;
    }

    char img_path[PATH_MAX];
    if (!find_sidecar_image(audio_path, img_path)) {
        if (!key_is_img && slash != NULL && slash > key) {
            sidecar_miss_record(bank, bucket, key, dir_len);
        }
        return fallback;
    }

    int target = cover_pick_lru_slot(bank, true);
    if (target < 0) return fallback;
    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    uint8_t ar = def_r, ag = def_g, ab = def_b;
    bool is_opaque = false;
    int64_t sec = 0, nsec = 0, bytes = 0;
    bool have_stat = stat_png_file(img_path, &sec, &nsec, &bytes);
    if (!load_image_downscaled(img_path, bucket, &rgba, &w, &h, &ar, &ag, &ab, &is_opaque, NULL)) {
        return fallback;
    }
    size_t img_bytes = (size_t)w * (size_t)h * 4U;
    cover_enforce_byte_budget(bank, r, target, img_bytes);
    uint32_t slot = (uint32_t)(MZT_IMG_COVER_BASE + target);
    uint64_t stamp = ++bank->lru_clock;
    bool uploaded = mzt_renderer_set_cover_image_ex(r, slot, w, h, rgba, stamp,
                                                    cover_upload_flags(is_opaque));
    free(rgba);
    if (!uploaded) return fallback;

    if (bank->covers[target].occupied) {
        cover_clear_entry(bank, NULL, target, false);
    }
    mzt_cover_entry *e = &bank->covers[target];
    *e = (mzt_cover_entry){
        .identity_hash = id_hash,
        .slot = slot,
        .pixel_bytes = (uint32_t)img_bytes,
        .bucket_px = (uint16_t)bucket,
        .avg_r = ar,
        .avg_g = ag,
        .avg_b = ab,
        .last_used = stamp,
        .resident_id = stamp,
        .has_file_stat = have_stat,
        .file_mtime_sec = sec,
        .file_mtime_nsec = nsec,
        .file_size = bytes,
        .occupied = true,
        .is_sidecar = true,
    };
    snprintf(e->key, sizeof(e->key), "%s", dir_key);
    cover_file_path(e->file_path, img_path);
    bank->resident_bytes += img_bytes;
    if (slash != NULL && slash > key) sidecar_miss_clear(bank, bucket, key, dir_len);
    cover_hash_insert(bank, target);
    if (out_r != NULL) *out_r = ar;
    if (out_g != NULL) *out_g = ag;
    if (out_b != NULL) *out_b = ab;
    return slot;
}

uint32_t mzt_icon_bank_resolve_cover(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                     const char *audio_path, const char *album_key,
                                     uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    return mzt_icon_bank_resolve_cover_sized(bank, r, th, audio_path, album_key, 0, out_r, out_g, out_b);
}

/* Only the UI thread invalidates work or borrows completed results.
 * Clearing a worker's key detaches its stale result immediately, so fresh
 * demand can enqueue even while the old read is still in progress. */
static void scrub_decodes(mzt_icon_bank *bank, bool frame_end, const char *path) {
    if (!bank->sync_inited) return;
    pthread_mutex_lock(&bank->mu);
    for (int w = 0; w < bank->worker_count; ++w) {
        if (frame_end ? bank->inflight_requested_frames[w] != bank->frame_epoch
                      : png_cache_key_matches(bank->inflight_keys[w], path)) {
            bank->inflight_keys[w][0] = '\0';
        }
    }
    size_t keep = 0;
    for (size_t i = 0; i < bank->pending_count; ++i) {
        mzt_icon_decode_job *p = &bank->pending[i];
        if (frame_end ? p->last_requested_frame != bank->frame_epoch
                      : png_cache_key_matches(p->cache_key, path)) continue;
        if (i != keep) bank->pending[keep] = *p;
        ++keep;
    }
    bank->pending_count = keep;
    keep = 0;
    for (size_t i = 0; i < bank->completed_count; ++i) {
        mzt_icon_decode_result *p = &bank->completed[i];
        if (frame_end ? p->last_requested_frame != bank->frame_epoch
                      : png_cache_key_matches(p->cache_key, path)) {
            free(p->rgba);
            free(p->enoent_path);
            release_decode(bank, p->bucket_px);
            continue;
        }
        if (i != keep) bank->completed[keep] = *p;
        ++keep;
    }
    bank->completed_count = keep;
    pthread_mutex_unlock(&bank->mu);
}

void mzt_icon_bank_end_frame(mzt_icon_bank *bank) {
    if (bank && !bank->sync_decode) scrub_decodes(bank, true, NULL);
}

void mzt_icon_bank_invalidate_png(mzt_icon_bank *bank, const char *png_path) {
    if (bank == NULL) return;
    memset(bank->sidecar_misses, 0, sizeof(bank->sidecar_misses));
    bool all = (png_path == NULL || png_path[0] == '\0');
    const char *match_path = all ? NULL : png_path;
    bool need_worker_scrub = false;

    if (bank->covers != NULL) {
        if (!all) {
            int64_t fms = 0, fmn = 0, fsz = 0;
            bool have_stat = stat_png_file(png_path, &fms, &fmn, &fsz);
            bool matched_cached = false;
            for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
                mzt_cover_entry *e = &bank->covers[i];
                if (!e->occupied || !png_cache_key_matches(e->key, match_path)) continue;
                matched_cached = true;
                if (have_stat && e->slot != 0U && e->has_file_stat &&
                    e->file_mtime_sec == fms && e->file_mtime_nsec == fmn && e->file_size == fsz) {
                    e->stale = false;
                    continue;
                }
                /* Keep existing GPU slot visible while a background re-decode refreshes it. */
                e->stale = true;
                need_worker_scrub = true;
            }
            if (!matched_cached) {
                need_worker_scrub = true;
            }
        } else {
            for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
                mzt_cover_entry *e = &bank->covers[i];
                if (!e->occupied || !png_cache_key_matches(e->key, NULL)) continue;
                int64_t fms = 0, fmn = 0, fsz = 0;
                if (e->file_path[0] == '\0') {
                    e->stale = true;
                } else if (!stat_png_file(e->file_path, &fms, &fmn, &fsz)) {
                    cover_clear_entry(bank, NULL, i, false);
                } else {
                    e->stale = !e->has_file_stat || e->file_mtime_sec != fms ||
                               e->file_mtime_nsec != fmn || e->file_size != fsz;
                }
            }
            need_worker_scrub = true;
        }
    }

    if (need_worker_scrub) scrub_decodes(bank, false, match_path);
}

static uint32_t resolve_png_file_internal(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                          const char *png_path, const char *content_id,
                                          uint64_t identity_hash, bool is_critical,
                                          int target_phys_px,
                                          uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    uint32_t fallback = (th != NULL && th->is_dark)
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    uint8_t def_r = 96U, def_g = 124U, def_b = 158U;
    if (out_r != NULL) *out_r = def_r;
    if (out_g != NULL) *out_g = def_g;
    if (out_b != NULL) *out_b = def_b;

    if (bank == NULL || r == NULL || png_path == NULL || png_path[0] == '\0' ||
        !icon_bank_ensure_covers(bank)) {
        return fallback;
    }

    int bucket = mzt_cover_bucket_px(target_phys_px);
    char cache_key[MZT_COVER_KEY_CAP];
    cover_cache_key(cache_key, "png", bucket, png_path, strlen(png_path));

    bank->lru_clock++;
    int found = cover_hash_find(bank, cache_key);
    if (found >= 0) {
        mzt_cover_entry *e = &bank->covers[found];
        e->last_used = bank->lru_clock;
        if (e->slot != 0U && !mzt_renderer_get_image(r, e->slot, NULL, NULL, NULL)) {
            cover_clear_entry(bank, r, found, true);
            found = -1;
        }
    }
    if (found >= 0) {
        mzt_cover_entry *e = &bank->covers[found];
        if (e->stale) {
            if (!bank->sync_decode) {
                icon_bank_enqueue_async(bank, cache_key, png_path, content_id, identity_hash,
                                        bucket, false, is_critical);
                if (e->slot != 0U) {
                    /* The previous pixels still belong to the previous digest. */
                    if (is_critical) e->critical_frame = bank->frame_epoch;
                    if (out_r != NULL) *out_r = e->avg_r;
                    if (out_g != NULL) *out_g = e->avg_g;
                    if (out_b != NULL) *out_b = e->avg_b;
                    return e->slot;
                }
                return fallback;
            }
            int64_t fms = 0, fmn = 0, fsz = 0;
            bool has_stat = stat_png_file(png_path, &fms, &fmn, &fsz);
            uint8_t *rgba = NULL;
            int w = 0, h = 0;
            uint8_t ar = def_r, ag = def_g, ab = def_b;
            bool is_opaque = false;
            bool enoent = false;
            if (load_image_downscaled(png_path, bucket, &rgba, &w, &h, &ar, &ag, &ab,
                                      &is_opaque, &enoent)) {
                size_t img_bytes = (size_t)w * (size_t)h * 4U;
                cover_enforce_byte_budget(bank, r, found, img_bytes);
                uint32_t slot = e->slot != 0U ? e->slot : (uint32_t)(MZT_IMG_COVER_BASE + found);
                uint64_t ver = ++bank->lru_clock;
                if (mzt_renderer_set_cover_image_ex(r, slot, w, h, rgba, ver,
                                                    cover_upload_flags(is_opaque))) {
                    bank->resident_bytes = (bank->resident_bytes >= (size_t)e->pixel_bytes)
                        ? (bank->resident_bytes - (size_t)e->pixel_bytes) : 0U;
                    e->slot = slot;
                    e->resident_id = ver;
                    e->trace_id = 0;
                    e->pixel_bytes = (uint32_t)img_bytes;
                    e->bucket_px = (uint16_t)bucket;
                    cover_file_path(e->file_path, png_path);
                    e->avg_r = ar;
                    e->avg_g = ag;
                    e->avg_b = ab;
                    e->file_mtime_sec = fms;
                    e->file_mtime_nsec = fmn;
                    e->file_size = fsz;
                    e->has_file_stat = has_stat;
                    e->stale = false;
                    bank->resident_bytes += img_bytes;
                    cover_attach_identity(bank, found, content_id, identity_hash, is_critical);
                    if (out_r != NULL) *out_r = e->avg_r;
                    if (out_g != NULL) *out_g = e->avg_g;
                    if (out_b != NULL) *out_b = e->avg_b;
                    free(rgba);
                    return e->slot;
                }
                free(rgba);
            } else if (enoent) {
                icon_bank_record_enoent(bank, png_path);
            }
            cover_clear_entry(bank, r, found, true);
            return fallback;
        }
        if (e->slot != 0U) {
            cover_attach_identity(bank, found, content_id, identity_hash, is_critical);
            if (out_r != NULL) *out_r = e->avg_r;
            if (out_g != NULL) *out_g = e->avg_g;
            if (out_b != NULL) *out_b = e->avg_b;
            return e->slot;
        }
        if (bank->sync_decode || mzt_now_ms() < e->retry_ms) return fallback;
    }

    if (!bank->sync_decode) {
        icon_bank_enqueue_async(bank, cache_key, png_path, content_id, identity_hash,
                                bucket, false, is_critical);
        return fallback;
    }

    int64_t fms = 0, fmn = 0, fsz = 0;
    bool has_stat = stat_png_file(png_path, &fms, &fmn, &fsz);
    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    uint8_t ar = def_r, ag = def_g, ab = def_b;
    bool is_opaque = false;
    bool enoent = false;
    if (!load_image_downscaled(png_path, bucket, &rgba, &w, &h, &ar, &ag, &ab, &is_opaque, &enoent)) {
        if (enoent) icon_bank_record_enoent(bank, png_path);
        /* Never permanently cache a runtime artwork load failure: allow retry when file becomes ready. */
        return fallback;
    }

    int target = cover_pick_lru_slot(bank, true);
    if (target < 0) {
        free(rgba);
        return fallback;
    }
    size_t img_bytes = (size_t)w * (size_t)h * 4U;
    cover_enforce_byte_budget(bank, r, target, img_bytes);
    uint32_t slot = (uint32_t)(MZT_IMG_COVER_BASE + target);
    uint64_t stamp = ++bank->lru_clock;
    bool uploaded = mzt_renderer_set_cover_image_ex(r, slot, w, h, rgba, stamp,
                                                    cover_upload_flags(is_opaque));
    free(rgba);
    if (!uploaded) return fallback;

    if (bank->covers[target].occupied) {
        cover_clear_entry(bank, NULL, target, false);
    }
    mzt_cover_entry *e = &bank->covers[target];
    *e = (mzt_cover_entry){
        .identity_hash = identity_hash,
        .slot = slot,
        .pixel_bytes = (uint32_t)img_bytes,
        .bucket_px = (uint16_t)bucket,
        .avg_r = ar,
        .avg_g = ag,
        .avg_b = ab,
        .last_used = stamp,
        .resident_id = stamp,
        .file_mtime_sec = fms,
        .file_mtime_nsec = fmn,
        .file_size = fsz,
        .has_file_stat = has_stat,
        .occupied = true,
        .critical_frame = is_critical ? bank->frame_epoch : 0ULL,
    };
    snprintf(e->key, sizeof(e->key), "%s", cache_key);
    cover_file_path(e->file_path, png_path);
    if (content_id != NULL && content_id[0] != '\0') {
        snprintf(e->content_id, sizeof(e->content_id), "%s", content_id);
    }
    bank->resident_bytes += img_bytes;
    cover_hash_insert(bank, target);
    if (out_r != NULL) *out_r = ar;
    if (out_g != NULL) *out_g = ag;
    if (out_b != NULL) *out_b = ab;
    return slot;
}

uint32_t mzt_icon_bank_resolve_png_file_sized(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                              const char *png_path, int target_phys_px,
                                              uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    return resolve_png_file_internal(bank, r, th, png_path, NULL, 0ULL, false, target_phys_px,
                                     out_r, out_g, out_b);
}

uint32_t mzt_icon_bank_resolve_png_file(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                        const char *png_path,
                                        uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    return mzt_icon_bank_resolve_png_file_sized(bank, r, th, png_path, 0, out_r, out_g, out_b);
}

uint32_t mzt_icon_bank_resolve_png_presented_ex(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                                const char *png_path, const char *display_key,
                                                const char *content_id, bool is_critical,
                                                int target_phys_px,
                                                uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    uint64_t identity_hash = (display_key != NULL && display_key[0] != '\0')
        ? icon_fnv1a64(display_key) : 0ULL;
    uint32_t slot = resolve_png_file_internal(bank, r, th, png_path, content_id, identity_hash,
                                              is_critical, target_phys_px, out_r, out_g, out_b);
    if (bank == NULL || bank->covers == NULL) return slot;

    if (display_key != NULL && display_key[0] != '\0') {
        uint64_t key_hash = identity_hash ^
            ((uint64_t)mzt_cover_bucket_px(target_phys_px) * UINT64_C(0x9e3779b97f4a7c15));
        mzt_png_presentation *bucket = bank->png_presentations[key_hash % MZT_PNG_PRESENTATION_BUCKETS];
        mzt_png_presentation *oldest = &bucket[0];
        mzt_png_presentation *visible = NULL;
        for (size_t i = 0U; i < MZT_PNG_PRESENTATION_WAYS; ++i) {
            mzt_png_presentation *entry = &bucket[i];
            if (entry->slot != 0U && entry->key_hash == key_hash) {
                visible = entry;
                break;
            }
            if (entry->last_used < oldest->last_used) oldest = entry;
        }
        if (slot >= (uint32_t)MZT_IMG_COVER_BASE && slot <= (uint32_t)MZT_IMG_COVER_MAX) {
            mzt_cover_entry *cover = &bank->covers[slot - (uint32_t)MZT_IMG_COVER_BASE];
            if (visible == NULL) visible = oldest;
            *visible = (mzt_png_presentation){key_hash, cover->resident_id, bank->lru_clock, slot};
            return slot;
        }
        if (visible != NULL) {
            mzt_cover_entry *cover = &bank->covers[visible->slot - (uint32_t)MZT_IMG_COVER_BASE];
            if (png_path == NULL || png_path[0] == '\0' ||
                cover->slot != visible->slot || cover->resident_id != visible->resident_id ||
                !mzt_renderer_get_image(r, visible->slot, NULL, NULL, NULL)) {
                *visible = (mzt_png_presentation){0};
            } else {
                cover->last_used = visible->last_used = ++bank->lru_clock;
                if (out_r != NULL) *out_r = cover->avg_r;
                if (out_g != NULL) *out_g = cover->avg_g;
                if (out_b != NULL) *out_b = cover->avg_b;
                return cover->slot;
            }
        }
    }

    /* Frame-0 cross-tier fallback: draw any resident tier for this content_id/identity while target tier decodes. */
    if ((png_path != NULL && png_path[0] != '\0') || (content_id != NULL && content_id[0] != '\0')) {
        uint32_t fb_slot = mzt_icon_bank_find_resident_fallback(bank, content_id, display_key,
                                                                target_phys_px, out_r, out_g, out_b);
        if (fb_slot >= (uint32_t)MZT_IMG_COVER_BASE && fb_slot <= (uint32_t)MZT_IMG_COVER_MAX &&
            mzt_renderer_get_image(r, fb_slot, NULL, NULL, NULL)) {
            return fb_slot;
        }
    }
    return slot;
}

uint32_t mzt_icon_bank_resolve_png_presented(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                             const char *png_path, const char *display_key, int target_phys_px,
                                             uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    return mzt_icon_bank_resolve_png_presented_ex(bank, r, th, png_path, display_key, NULL, false,
                                                  target_phys_px, out_r, out_g, out_b);
}

uint32_t mzt_icon_slot_for_nav(mzt_view view) {
    switch (view) {
    case MZT_VIEW_QUEUE:      return MZT_IMG_NAV_QUEUE;
    case MZT_VIEW_LIBRARY:    return MZT_IMG_NAV_LIBRARY;
    case MZT_VIEW_PLAYLISTS:  return MZT_IMG_NAV_PLAYLISTS;
    case MZT_VIEW_SEARCH:     return MZT_IMG_NAV_SEARCH;
    case MZT_VIEW_FILES:      return MZT_IMG_NAV_FILES;
    case MZT_VIEW_HISTORY:    return MZT_IMG_NAV_HISTORY;
    case MZT_VIEW_EXTENSIONS: return MZT_IMG_NAV_EXTENSION;
    default:                  return MZT_IMG_NAV_LIBRARY;
    }
}

/* ==================== Music Data palette/1 & placeholder/1 Decoders ==================== */

/* sRGB transfer table T[v] = round(65535 * linear(v / 255)) per music-data/spec/artwork.md. */
static const uint16_t k_srgb_linear_u16[256] = {
    0U, 20U, 40U, 60U, 80U, 99U, 119U, 139U, 159U, 179U, 199U, 219U,
    241U, 264U, 288U, 313U, 340U, 367U, 396U, 427U, 458U, 491U, 526U, 562U,
    599U, 637U, 677U, 718U, 761U, 805U, 851U, 898U, 947U, 997U, 1048U, 1101U,
    1156U, 1212U, 1270U, 1330U, 1391U, 1453U, 1517U, 1583U, 1651U, 1720U, 1790U, 1863U,
    1937U, 2013U, 2090U, 2170U, 2250U, 2333U, 2418U, 2504U, 2592U, 2681U, 2773U, 2866U,
    2961U, 3058U, 3157U, 3258U, 3360U, 3464U, 3570U, 3678U, 3788U, 3900U, 4014U, 4129U,
    4247U, 4366U, 4488U, 4611U, 4736U, 4864U, 4993U, 5124U, 5257U, 5392U, 5530U, 5669U,
    5810U, 5953U, 6099U, 6246U, 6395U, 6547U, 6700U, 6856U, 7014U, 7174U, 7335U, 7500U,
    7666U, 7834U, 8004U, 8177U, 8352U, 8528U, 8708U, 8889U, 9072U, 9258U, 9445U, 9635U,
    9828U, 10022U, 10219U, 10417U, 10619U, 10822U, 11028U, 11235U, 11446U, 11658U, 11873U, 12090U,
    12309U, 12530U, 12754U, 12980U, 13209U, 13440U, 13673U, 13909U, 14146U, 14387U, 14629U, 14874U,
    15122U, 15371U, 15623U, 15878U, 16135U, 16394U, 16656U, 16920U, 17187U, 17456U, 17727U, 18001U,
    18277U, 18556U, 18837U, 19121U, 19407U, 19696U, 19987U, 20281U, 20577U, 20876U, 21177U, 21481U,
    21787U, 22096U, 22407U, 22721U, 23038U, 23357U, 23678U, 24002U, 24329U, 24658U, 24990U, 25325U,
    25662U, 26001U, 26344U, 26688U, 27036U, 27386U, 27739U, 28094U, 28452U, 28813U, 29176U, 29542U,
    29911U, 30282U, 30656U, 31033U, 31412U, 31794U, 32179U, 32567U, 32957U, 33350U, 33745U, 34143U,
    34544U, 34948U, 35355U, 35764U, 36176U, 36591U, 37008U, 37429U, 37852U, 38278U, 38706U, 39138U,
    39572U, 40009U, 40449U, 40891U, 41337U, 41785U, 42236U, 42690U, 43147U, 43606U, 44069U, 44534U,
    45002U, 45473U, 45947U, 46423U, 46903U, 47385U, 47871U, 48359U, 48850U, 49344U, 49841U, 50341U,
    50844U, 51349U, 51858U, 52369U, 52884U, 53401U, 53921U, 54445U, 54971U, 55500U, 56032U, 56567U,
    57105U, 57646U, 58190U, 58737U, 59287U, 59840U, 60396U, 60955U, 61517U, 62082U, 62650U, 63221U,
    63795U, 64372U, 64952U, 65535U,
};

/* Cosine table C(k) = round(16384 * cos(pi * k / 128)) for k = 0..64. */
static const int16_t k_cos_q14[65] = {
    16384, 16379, 16364, 16340, 16305, 16261, 16207, 16143,
    16069, 15986, 15893, 15791, 15679, 15557, 15426, 15286,
    15137, 14978, 14811, 14635, 14449, 14256, 14053, 13842,
    13623, 13395, 13160, 12916, 12665, 12406, 12140, 11866,
    11585, 11297, 11003, 10702, 10394, 10080,  9760,  9434,
     9102,  8765,  8423,  8076,  7723,  7366,  7005,  6639,
     6270,  5897,  5520,  5139,  4756,  4370,  3981,  3590,
     3196,  2801,  2404,  2006,  1606,  1205,   804,   402,
        0,
};

static int64_t oklab_floor_div64(int64_t n, int64_t d) {
    int64_t q = n / d;
    int64_t r = n % d;
    if (r != 0 && ((r < 0) != (d < 0))) q--;
    return q;
}

static int64_t oklab_round_div64(int64_t n, int64_t d) {
    /* round(n / d) = floor((2*n + d) / (2*d)) for positive d, rounding halves up. */
    return oklab_floor_div64(2 * n + d, 2 * d);
}

static int32_t oklab_wave(int64_t k) {
    int64_t m = k % 256;
    if (m < 0) m += 256;
    if (m > 128) m = 256 - m;
    if (m <= 64) return (int32_t)k_cos_q14[m];
    return -(int32_t)k_cos_q14[128 - m];
}

static uint8_t linear_u16_to_srgb_u8(int64_t x) {
    if (x <= 0) return 0U;
    if (x >= 65535) return 255U;
    int64_t two_x = 2 * x;
    int lo = 0;
    int hi = 255;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if ((int64_t)k_srgb_linear_u16[mid - 1] + (int64_t)k_srgb_linear_u16[mid] < two_x) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return (uint8_t)lo;
}

static void oklab_u16_to_srgb(int64_t L, int64_t a, int64_t b,
                              uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    int64_t lp = oklab_floor_div64(65536 * L + 25974 * a + 14143 * b + 32768, 65536);
    int64_t mp = oklab_floor_div64(65536 * L -  6918 * a -  4185 * b + 32768, 65536);
    int64_t sp = oklab_floor_div64(65536 * L -  5864 * a - 84639 * b + 32768, 65536);
    if (lp < -262144) lp = -262144;
    else if (lp > 262144) lp = 262144;
    if (mp < -262144) mp = -262144;
    else if (mp > 262144) mp = 262144;
    if (sp < -262144) sp = -262144;
    else if (sp > 262144) sp = 262144;

    const int64_t d2 = INT64_C(65535) * INT64_C(65535);
    int64_t l = oklab_round_div64(lp * lp * lp, d2);
    int64_t m = oklab_round_div64(mp * mp * mp, d2);
    int64_t s = oklab_round_div64(sp * sp * sp, d2);

    int64_t r_lin = oklab_floor_div64( 267173 * l - 216774 * m +  15137 * s + 32768, 65536);
    int64_t g_lin = oklab_floor_div64( -83128 * l + 171033 * m -  22369 * s + 32768, 65536);
    int64_t b_lin = oklab_floor_div64(   -275 * l -  46099 * m + 111910 * s + 32768, 65536);

    if (out_r != NULL) *out_r = linear_u16_to_srgb_u8(r_lin);
    if (out_g != NULL) *out_g = linear_u16_to_srgb_u8(g_lin);
    if (out_b != NULL) *out_b = linear_u16_to_srgb_u8(b_lin);
}

bool mzt_palette1_dominant_rgb(const uint8_t *bytes, size_t len, uint8_t *r, uint8_t *g, uint8_t *b) {
    if (bytes == NULL || len < 9U) return false;
    uint8_t n = bytes[0];
    if (n < 1U || n > 5U || len != 1U + 8U * (size_t)n) return false;
    uint32_t cells_sum = 0U;
    for (uint8_t i = 0U; i < n; ++i) {
        size_t off = 1U + 8U * (size_t)i;
        uint32_t c = ((uint32_t)bytes[off + 6U] << 8) | (uint32_t)bytes[off + 7U];
        cells_sum += c;
    }
    if (cells_sum != 1024U) return false;

    uint32_t uL = ((uint32_t)bytes[1] << 8) | (uint32_t)bytes[2];
    uint32_t ua = ((uint32_t)bytes[3] << 8) | (uint32_t)bytes[4];
    uint32_t ub = ((uint32_t)bytes[5] << 8) | (uint32_t)bytes[6];
    int64_t sa = (ua >= 0x8000U) ? ((int64_t)ua - 65536) : (int64_t)ua;
    int64_t sb = (ub >= 0x8000U) ? ((int64_t)ub - 65536) : (int64_t)ub;
    oklab_u16_to_srgb((int64_t)uL, sa, sb, r, g, b);
    return true;
}

static bool placeholder1_parse_header(const uint8_t *bytes, size_t len,
                                      uint32_t *out_hdr24, uint16_t *out_hdr16,
                                      bool *out_landscape, int *out_nx, int *out_ny,
                                      int *out_l_ac_count) {
    if (bytes == NULL || len < 6U || len > 48U) return false;
    uint32_t hdr24 = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16);
    if ((hdr24 & (1U << 23)) != 0U) return false;
    uint16_t hdr16 = (uint16_t)((uint32_t)bytes[3] | ((uint32_t)bytes[4] << 8));
    bool landscape = (hdr16 & 0x8000U) != 0U;
    int stored_l = (int)(hdr16 & 7U);
    int minor_l = stored_l < 3 ? 3 : stored_l;
    int nx = landscape ? 7 : minor_l;
    int ny = landscape ? minor_l : 7;

    int l_terms = 0;
    for (int cy = 0; cy < ny; ++cy) {
        for (int cx = 0; cx < nx; ++cx) {
            if (cx * ny < nx * (ny - cy)) l_terms++;
        }
    }
    int l_ac = l_terms - 1;
    if (l_ac < 0 || l_ac > 32) return false;
    int total_ac = l_ac + 10;
    size_t expected_len = 6U + (size_t)((total_ac + 1) / 2);
    if (len != expected_len) return false;

    if (out_hdr24 != NULL) *out_hdr24 = hdr24;
    if (out_hdr16 != NULL) *out_hdr16 = hdr16;
    if (out_landscape != NULL) *out_landscape = landscape;
    if (out_nx != NULL) *out_nx = nx;
    if (out_ny != NULL) *out_ny = ny;
    if (out_l_ac_count != NULL) *out_l_ac_count = l_ac;
    return true;
}

bool mzt_placeholder1_validate(const uint8_t *bytes, size_t len) {
    return placeholder1_parse_header(bytes, len, NULL, NULL, NULL, NULL, NULL, NULL);
}

bool mzt_placeholder1_decode_rgba(const uint8_t *bytes, size_t len,
                                  uint8_t **out_rgba, int *out_w, int *out_h) {
    if (out_rgba != NULL) *out_rgba = NULL;
    if (out_w != NULL) *out_w = 0;
    if (out_h != NULL) *out_h = 0;
    if (bytes == NULL || out_rgba == NULL || out_w == NULL || out_h == NULL) return false;

    uint32_t hdr24 = 0U;
    uint16_t hdr16 = 0U;
    bool landscape = false;
    int nx = 0, ny = 0, l_ac_count = 0;
    if (!placeholder1_parse_header(bytes, len, &hdr24, &hdr16, &landscape, &nx, &ny, &l_ac_count)) {
        return false;
    }

    const int64_t R = 26214; /* 0.4 in OKLab units of 1/65535 */
    int64_t q_ldc = (int64_t)(hdr24 & 63U);
    int64_t q_adc = (int64_t)((hdr24 >> 6) & 63U);
    int64_t q_bdc = (int64_t)((hdr24 >> 12) & 63U);
    int64_t q_ls  = (int64_t)((hdr24 >> 18) & 31U);
    int64_t q_as  = (int64_t)((hdr16 >> 3) & 63U);
    int64_t q_bs  = (int64_t)((hdr16 >> 9) & 63U);

    int64_t L_dc = oklab_round_div64(q_ldc * 65535, 63);
    int64_t L_scale = oklab_round_div64(q_ls * 65535, 31);
    int64_t a_dc = oklab_round_div64((2 * q_adc - 63) * R, 63);
    int64_t b_dc = oklab_round_div64((2 * q_bdc - 63) * R, 63);
    int64_t a_scale = oklab_round_div64(5 * q_as * R, 252);
    int64_t b_scale = oklab_round_div64(5 * q_bs * R, 252);

    int l_cx[32];
    int l_cy[32];
    int64_t l_ac[32];
    int li = 0;
    int nib = 0;
    for (int cy = 0; cy < ny; ++cy) {
        for (int cx = 0; cx < nx; ++cx) {
            if (cx * ny >= nx * (ny - cy)) continue;
            if (cx == 0 && cy == 0) continue;
            int64_t q = (int64_t)((bytes[5 + nib / 2] >> ((nib & 1) ? 4 : 0)) & 0xFU);
            l_cx[li] = cx;
            l_cy[li] = cy;
            l_ac[li] = oklab_round_div64((2 * q - 15) * L_scale, 15);
            li++;
            nib++;
        }
    }
    static const int k_ab_cx[5] = {1, 2, 0, 1, 0};
    static const int k_ab_cy[5] = {0, 0, 1, 1, 2};
    int64_t a_ac[5];
    int64_t b_ac[5];
    for (int i = 0; i < 5; ++i) {
        int64_t q = (int64_t)((bytes[5 + nib / 2] >> ((nib & 1) ? 4 : 0)) & 0xFU);
        a_ac[i] = oklab_round_div64((2 * q - 15) * a_scale, 15);
        nib++;
    }
    for (int i = 0; i < 5; ++i) {
        int64_t q = (int64_t)((bytes[5 + nib / 2] >> ((nib & 1) ? 4 : 0)) & 0xFU);
        b_ac[i] = oklab_round_div64((2 * q - 15) * b_scale, 15);
        nib++;
    }

    int short_side = (int)oklab_round_div64(32 * (int64_t)bytes[len - 1U], 255);
    if (short_side < 1) short_side = 1;
    if (short_side > 32) short_side = 32;
    int w = landscape ? 32 : short_side;
    int h = landscape ? short_side : 32;

    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4U);
    if (rgba == NULL) return false;

    int max_cx = nx > 3 ? nx : 3;
    int max_cy = ny > 3 ? ny : 3;
    int32_t fx[32][7];
    int32_t fy[32][7];
    for (int x = 0; x < w; ++x) {
        for (int cx = 0; cx < max_cx; ++cx) {
            int64_t arg = oklab_round_div64(64 * (int64_t)cx * (int64_t)(2 * x + 1), (int64_t)w);
            fx[x][cx] = oklab_wave(arg);
        }
    }
    for (int y = 0; y < h; ++y) {
        for (int cy = 0; cy < max_cy; ++cy) {
            int64_t arg = oklab_round_div64(64 * (int64_t)cy * (int64_t)(2 * y + 1), (int64_t)h);
            fy[y][cy] = oklab_wave(arg);
        }
    }

    const int64_t denom = INT64_C(1) << 28;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int64_t sum_L = 0;
            for (int i = 0; i < l_ac_count; ++i) {
                sum_L += 2 * l_ac[i] * (int64_t)fx[x][l_cx[i]] * (int64_t)fy[y][l_cy[i]];
            }
            int64_t sum_a = 0;
            int64_t sum_b = 0;
            for (int i = 0; i < 5; ++i) {
                int64_t wxy = (int64_t)fx[x][k_ab_cx[i]] * (int64_t)fy[y][k_ab_cy[i]];
                sum_a += 2 * a_ac[i] * wxy;
                sum_b += 2 * b_ac[i] * wxy;
            }
            int64_t L = L_dc + oklab_round_div64(sum_L, denom);
            int64_t a = a_dc + oklab_round_div64(sum_a, denom);
            int64_t b = b_dc + oklab_round_div64(sum_b, denom);

            size_t px = ((size_t)y * (size_t)w + (size_t)x) * 4U;
            oklab_u16_to_srgb(L, a, b, &rgba[px], &rgba[px + 1U], &rgba[px + 2U]);
            rgba[px + 3U] = 255U;
        }
    }

    *out_rgba = rgba;
    *out_w = w;
    *out_h = h;
    return true;
}

uint32_t mzt_icon_bank_resolve_placeholder(mzt_icon_bank *bank, mzt_renderer *r,
                                           const uint8_t *bytes, size_t len) {
    if (bank == NULL || r == NULL || bytes == NULL ||
        len < 5U || len > sizeof(bank->placeholder_pool[0].bytes)) {
        return 0U;
    }

    uint64_t h = icon_fnv1a64_bytes((const char *)bytes, len);
    for (uint32_t i = 0U; i < (uint32_t)MZT_PLACEHOLDER_POOL_SLOTS; ++i) {
        mzt_placeholder_pool_slot *ps = &bank->placeholder_pool[i];
        if (ps->used && ps->hash == h && (size_t)ps->len == len &&
            memcmp(ps->bytes, bytes, len) == 0) {
            uint32_t slot_id = (uint32_t)MZT_IMG_PLACEHOLDER_BASE + i;
            if (mzt_renderer_get_image(r, slot_id, NULL, NULL, NULL)) {
                ps->last_used = ++bank->placeholder_tick;
                ps->last_frame = bank->frame_epoch;
                return slot_id;
            }
            ps->used = false;
            break;
        }
    }

    uint32_t victim = 0U;
    uint64_t best_lru = UINT64_MAX;
    for (uint32_t i = 0U; i < (uint32_t)MZT_PLACEHOLDER_POOL_SLOTS; ++i) {
        if (!bank->placeholder_pool[i].used) {
            victim = i;
            break;
        }
        if (bank->placeholder_pool[i].last_used < best_lru) {
            best_lru = bank->placeholder_pool[i].last_used;
            victim = i;
        }
    }

    /* A slot used in this frame is already part of a drawing. */
    if (bank->placeholder_pool[victim].used && bank->placeholder_pool[victim].last_frame == bank->frame_epoch) {
        return 0U;
    }

    uint8_t *rgba = NULL;
    int w = 0, h_px = 0;
    if (!mzt_placeholder1_decode_rgba(bytes, len, &rgba, &w, &h_px)) {
        return 0U;
    }

    uint32_t slot_id = (uint32_t)MZT_IMG_PLACEHOLDER_BASE + victim;
    bool ok = mzt_renderer_set_image_ex(r, slot_id, w, h_px, rgba,
                                        (uint32_t)UMBER_IMAGE_VOLATILE | (uint32_t)UMBER_IMAGE_OPAQUE);
    free(rgba);
    if (!ok) return 0U;

    mzt_placeholder_pool_slot *ps = &bank->placeholder_pool[victim];
    ps->hash = h;
    memcpy(ps->bytes, bytes, len);
    ps->len = (uint8_t)len;
    ps->last_used = ++bank->placeholder_tick;
    ps->last_frame = bank->frame_epoch;
    ps->used = true;
    return slot_id;
}
