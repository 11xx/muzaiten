#include "ui_icons.h"

#include <png.h>

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

/* ==================== Individual 2x Supersampled Icon Rasterizers ==================== */

/* Helper: analytical SDF to coverage in [0, 1] for a shape rasterized at DPR = sz / logical. */
static inline float sdf_cov(float d_logical, float dpr) {
    return clampf(0.5f - d_logical * dpr, 0.0f, 1.0f);
}

static void raster_star_mask(mzt_renderer *r, uint32_t slot) {
    enum { SZ = 32 };
    float buf[SZ * SZ];
    float vx[10], vy[10];
    make_star_verts(8.0f, 8.0f, 7.0f, vx, vy);
    /* 2x2 subpixel supersampling on top of 2x DPR = 4x effective AA! */
    static const float off[2] = {0.25f, 0.75f};
    for (int y = 0; y < SZ; ++y) {
        for (int x = 0; x < SZ; ++x) {
            float cov = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) * 0.5f;
                    float ly = ((float)y + off[sy]) * 0.5f;
                    float d = sd_polygon(lx, ly, vx, vy, 10);
                    cov += sdf_cov(d, 2.0f);
                }
            }
            buf[y * SZ + x] = cov * 0.25f;
        }
    }
    upload_white_mask(r, slot, SZ, buf);
}

static void raster_star_half_colored(mzt_renderer *r, uint32_t slot, uint32_t fill_col, uint32_t empty_col) {
    enum { SZ = 32 };
    uint8_t rgba[SZ * SZ * 4];
    float fc[4], ec[4];
    unpack_u32(fill_col, fc);
    unpack_u32(empty_col, ec);
    float vx[10], vy[10];
    make_star_verts(8.0f, 8.0f, 7.0f, vx, vy);
    static const float off[2] = {0.25f, 0.75f};

    for (int y = 0; y < SZ; ++y) {
        for (int x = 0; x < SZ; ++x) {
            float pr = 0.0f, pg = 0.0f, pb = 0.0f, pa = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    float lx = ((float)x + off[sx]) * 0.5f;
                    float ly = ((float)y + off[sy]) * 0.5f;
                    float d = sd_polygon(lx, ly, vx, vy, 10);
                    float c = sdf_cov(d, 2.0f);
                    if (c <= 0.0f) continue;
                    /* Clean vertical split at center x = 8.0: NO stray right-half outline! */
                    const float *sc = (lx < 8.0f) ? fc : ec;
                    float a = sc[3] * c;
                    pr += sc[0] * a;
                    pg += sc[1] * a;
                    pb += sc[2] * a;
                    pa += a;
                }
            }
            pa *= 0.25f;
            int idx = (y * SZ + x) * 4;
            if (pa > 1e-5f) {
                rgba[idx + 0] = f_to_u8((pr * 0.25f) / pa);
                rgba[idx + 1] = f_to_u8((pg * 0.25f) / pa);
                rgba[idx + 2] = f_to_u8((pb * 0.25f) / pa);
                rgba[idx + 3] = f_to_u8(pa);
            } else {
                /* Bleed side color into transparent margin so bilinear filtering has zero dark fringe */
                const float *bc = (x < SZ / 2) ? fc : ec;
                rgba[idx + 0] = f_to_u8(bc[0]);
                rgba[idx + 1] = f_to_u8(bc[1]);
                rgba[idx + 2] = f_to_u8(bc[2]);
                rgba[idx + 3] = 0U;
            }
        }
    }
    (void)mzt_renderer_set_image(r, slot, SZ, SZ, rgba);
}

static void raster_heart(mzt_renderer *r, uint32_t slot, bool filled) {
    enum { SZ = 36 };
    float buf[SZ * SZ];
    float dpr = 2.0f; /* 18x18 logical */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d = sd_heart(lx, ly, 9.0f, 9.2f, 11.4f);
            float dist = filled ? d : (fabsf(d) - 0.68f);
            buf[y * SZ + x] = sdf_cov(dist, dpr);
        }
    }
    upload_white_mask(r, slot, SZ, buf);
}

static void raster_dislike(mzt_renderer *r, uint32_t slot) {
    enum { SZ = 36 };
    float buf[SZ * SZ];
    float dpr = 2.0f;
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float ring = fabsf(sd_circle(lx, ly, 9.0f, 9.0f, 6.2f)) - 0.68f;
            float slash = sd_segment(lx, ly, 4.7f, 13.3f, 13.3f, 4.7f) - 0.68f;
            buf[y * SZ + x] = sdf_cov(minf(ring, slash), dpr);
        }
    }
    upload_white_mask(r, slot, SZ, buf);
}

static void raster_chevron(mzt_renderer *r, uint32_t slot, int dir) {
    /* dir: 0=down, 1=right, 2=up_arrow */
    enum { SZ = 28 };
    float buf[SZ * SZ];
    float dpr = 2.0f; /* 14x14 logical */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d = 1e6f;
            if (dir == 0) { /* v */
                d = minf(sd_segment(lx, ly, 3.2f, 5.2f, 7.0f, 9.0f),
                         sd_segment(lx, ly, 7.0f, 9.0f, 10.8f, 5.2f)) - 0.72f;
            } else if (dir == 1) { /* > */
                d = minf(sd_segment(lx, ly, 5.2f, 3.2f, 9.0f, 7.0f),
                         sd_segment(lx, ly, 9.0f, 7.0f, 5.2f, 10.8f)) - 0.72f;
            } else { /* ^ (go-up) */
                d = minf(sd_segment(lx, ly, 3.2f, 9.0f, 7.0f, 5.0f),
                         sd_segment(lx, ly, 7.0f, 5.0f, 10.8f, 9.0f)) - 0.78f;
            }
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, slot, SZ, buf);
}

static void raster_check(mzt_renderer *r, uint32_t slot) {
    enum { SZ = 28 };
    float buf[SZ * SZ];
    float dpr = 2.0f; /* 14x14 logical */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d = minf(sd_segment(lx, ly, 2.8f, 7.4f, 5.8f, 10.4f),
                           sd_segment(lx, ly, 5.8f, 10.4f, 11.4f, 3.8f)) - 0.92f;
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, slot, SZ, buf);
}

static void raster_clear_x(mzt_renderer *r, uint32_t slot) {
    /* Filled circle with clean cutout X (matching Search inline clear icon in 04-search-results.png) */
    enum { SZ = 32 };
    float buf[SZ * SZ];
    float dpr = 2.0f; /* 16x16 logical */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            /* Backspace/tag shape: rounded rectangle on right + left arrow tip, or clean badge circle */
            float circ = sd_circle(lx, ly, 8.0f, 8.0f, 6.2f);
            float x1 = sd_segment(lx, ly, 5.5f, 5.5f, 10.5f, 10.5f) - 0.85f;
            float x2 = sd_segment(lx, ly, 10.5f, 5.5f, 5.5f, 10.5f) - 0.85f;
            float cutout = minf(x1, x2);
            /* CSG subtract: max(circ, -cutout) */
            float d = maxf(circ, -cutout);
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, slot, SZ, buf);
}

static void raster_tri_disclosure(mzt_renderer *r, uint32_t slot, bool down) {
    enum { SZ = 24 };
    float buf[SZ * SZ];
    float dpr = 2.0f; /* 12x12 logical */
    float vx[3], vy[3];
    if (down) {
        vx[0] = 2.8f; vy[0] = 4.2f;
        vx[1] = 9.2f; vy[1] = 4.2f;
        vx[2] = 6.0f; vy[2] = 8.4f;
    } else {
        vx[0] = 4.2f; vy[0] = 2.8f;
        vx[1] = 8.4f; vy[1] = 6.0f;
        vx[2] = 4.2f; vy[2] = 9.2f;
    }
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            buf[y * SZ + x] = sdf_cov(sd_polygon(lx, ly, vx, vy, 3), dpr);
        }
    }
    upload_white_mask(r, slot, SZ, buf);
}

/* Exact 16x16 @ 2x DPR (32x32 px) NavigationBar icons from NavigationBar.cpp (1.35 px stroke). */
static void raster_nav_icons(mzt_renderer *r) {
    enum { SZ = 32 };
    float buf[SZ * SZ];
    const float dpr = 2.0f;
    const float hr = 1.35f * 0.5f;

    /* 1. Queue: 3 horizontal lines, bottom shorter */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d = minf(sd_segment(lx, ly, 2.2f, 3.8f, 13.8f, 3.8f),
                      minf(sd_segment(lx, ly, 2.2f, 8.0f, 13.8f, 8.0f),
                           sd_segment(lx, ly, 2.2f, 12.2f, 9.5f, 12.2f))) - hr;
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_QUEUE, SZ, buf);

    /* 2. Library: 2x2 grid of 4.6x4.6 rounded squares (r = 1.0) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d1 = fabsf(sd_rrect(lx, ly, 2.2f, 2.5f, 4.6f, 4.6f, 1.0f)) - hr;
            float d2 = fabsf(sd_rrect(lx, ly, 9.2f, 2.5f, 4.6f, 4.6f, 1.0f)) - hr;
            float d3 = fabsf(sd_rrect(lx, ly, 2.2f, 9.2f, 4.6f, 4.6f, 1.0f)) - hr;
            float d4 = fabsf(sd_rrect(lx, ly, 9.2f, 9.2f, 4.6f, 4.6f, 1.0f)) - hr;
            buf[y * SZ + x] = sdf_cov(minf(minf(d1, d2), minf(d3, d4)), dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_LIBRARY, SZ, buf);

    /* 3. Playlists: 3 short bars + eighth note */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d = minf(sd_segment(lx, ly, 2.2f, 4.0f, 9.0f, 4.0f),
                      minf(sd_segment(lx, ly, 2.2f, 7.8f, 9.0f, 7.8f),
                      minf(sd_segment(lx, ly, 2.2f, 11.6f, 6.5f, 11.6f),
                      minf(sd_segment(lx, ly, 11.6f, 3.8f, 11.6f, 11.2f),
                           sd_segment(lx, ly, 11.6f, 3.8f, 14.2f, 4.8f))))) - hr;
            float head = sd_ellipse_approx(lx, ly, 10.3f, 11.6f, 1.85f, 1.55f);
            buf[y * SZ + x] = sdf_cov(minf(d, head), dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_PLAYLISTS, SZ, buf);

    /* 4. Search: magnifying glass circle (7,7) r=4.2 + handle (10.2,10.2)-(13.8,13.8) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float c = fabsf(sd_circle(lx, ly, 7.0f, 7.0f, 4.2f)) - hr;
            float h = sd_segment(lx, ly, 10.2f, 10.2f, 13.8f, 13.8f) - hr;
            buf[y * SZ + x] = sdf_cov(minf(c, h), dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_SEARCH, SZ, buf);

    /* 5. Files: folder outline with top-left tab */
    static const float fx[6] = {2.0f, 6.2f, 7.5f, 14.0f, 14.0f, 2.0f};
    static const float fy[6] = {4.2f, 4.2f, 5.8f, 5.8f, 12.6f, 12.6f};
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d = 1e6f;
            for (int i = 0; i < 6; ++i) {
                int j = (i + 1) % 6;
                d = minf(d, sd_segment(lx, ly, fx[i], fy[i], fx[j], fy[j]));
            }
            buf[y * SZ + x] = sdf_cov(d - hr, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_FILES, SZ, buf);

    /* 6. History: 300-deg clock arc + 2 hands */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float arc = sd_arc_ccw(lx, ly, 8.0f, 8.0f, 5.4f, 30.0f, 300.0f) - hr;
            float h1 = sd_segment(lx, ly, 8.0f, 5.0f, 8.0f, 8.2f) - hr;
            float h2 = sd_segment(lx, ly, 8.0f, 8.2f, 10.4f, 9.6f) - hr;
            buf[y * SZ + x] = sdf_cov(minf(arc, minf(h1, h2)), dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_HISTORY, SZ, buf);

    /* 7. Extension: circle (8,8) r=5.6 + filled right-pointing play triangle */
    static const float tx[3] = {6.6f, 11.2f, 6.6f};
    static const float ty[3] = {5.4f, 8.0f, 10.6f};
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float c = fabsf(sd_circle(lx, ly, 8.0f, 8.0f, 5.6f)) - hr;
            float tri = sd_polygon(lx, ly, tx, ty, 3);
            buf[y * SZ + x] = sdf_cov(minf(c, tri), dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_NAV_EXTENSION, SZ, buf);
}

/* Crisp 24x24 @ 2x DPR (48x48 px) transport & mode icons matching Qt PlayerBar.cpp. */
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

static void raster_transport_and_mode_icons(mzt_renderer *r) {
    enum { SZ = 48 };
    float buf[SZ * SZ];
    const float dpr = 2.0f; /* 24x24 logical */

    /* Play: crisp solid right-pointing triangle */
    {
        static const float px[3] = {7.0f, 18.5f, 7.0f};
        static const float py[3] = {5.0f, 12.0f, 19.0f};
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
                buf[y * SZ + x] = sdf_cov(sd_polygon(lx, ly, px, py, 3), dpr);
            }
        }
        upload_white_mask(r, MZT_IMG_PLAY, SZ, buf);
    }

    /* Pause: two crisp vertical bars */
    {
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
                float d = minf(sd_rrect(lx, ly, 6.2f, 5.2f, 3.8f, 13.6f, 0.8f),
                               sd_rrect(lx, ly, 14.0f, 5.2f, 3.8f, 13.6f, 0.8f));
                buf[y * SZ + x] = sdf_cov(d, dpr);
            }
        }
        upload_white_mask(r, MZT_IMG_PAUSE, SZ, buf);
    }

    /* Previous: vertical bar + two crisp left-pointing triangles (matching Qt Adwaita media-skip-backward) */
    {
        static const float t1x[3] = {12.5f, 6.6f, 12.5f};
        static const float t1y[3] = {6.2f, 12.0f, 17.8f};
        static const float t2x[3] = {18.6f, 12.5f, 18.6f};
        static const float t2y[3] = {6.2f, 12.0f, 17.8f};
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
                float bar = sd_rrect(lx, ly, 4.4f, 6.2f, 2.2f, 11.6f, 0.4f);
                float d = minf(bar, minf(sd_polygon(lx, ly, t1x, t1y, 3),
                                         sd_polygon(lx, ly, t2x, t2y, 3)));
                buf[y * SZ + x] = sdf_cov(d, dpr);
            }
        }
        upload_white_mask(r, MZT_IMG_PREV, SZ, buf);
    }

    /* Next: two crisp right-pointing triangles + vertical bar */
    {
        static const float t1x[3] = {5.4f, 11.5f, 5.4f};
        static const float t1y[3] = {6.2f, 12.0f, 17.8f};
        static const float t2x[3] = {11.5f, 17.4f, 11.5f};
        static const float t2y[3] = {6.2f, 12.0f, 17.8f};
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
                float bar = sd_rrect(lx, ly, 17.4f, 6.2f, 2.2f, 11.6f, 0.4f);
                float d = minf(bar, minf(sd_polygon(lx, ly, t1x, t1y, 3),
                                         sd_polygon(lx, ly, t2x, t2y, 3)));
                buf[y * SZ + x] = sdf_cov(d, dpr);
            }
        }
        upload_white_mask(r, MZT_IMG_NEXT, SZ, buf);
    }

    /* Volume levels: 0=mute (X), 1=low (1 wave), 2=med (2 waves), 3=high (3 waves) */
    static const float spkx[6] = {4.0f, 7.6f, 12.2f, 12.2f, 7.6f, 4.0f};
    static const float spky[6] = {9.0f, 9.0f, 5.0f, 19.0f, 15.0f, 15.0f};
    for (int lvl = 0; lvl < 4; ++lvl) {
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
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
                buf[y * SZ + x] = sdf_cov(d, dpr);
            }
        }
        upload_white_mask(r, (uint32_t)(MZT_IMG_VOL_MUTE + lvl), SZ, buf);
    }

    /* Repeat & Repeat-One (exact path from repeatIcon() in PlayerBar.cpp) */
    for (int is_one = 0; is_one < 2; ++is_one) {
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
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
                    /* Bold centered "1" */
                    float one_s = sd_segment(lx, ly, 12.2f, 9.2f, 12.2f, 15.6f) - 0.85f;
                    float one_t = sd_segment(lx, ly, 10.4f, 10.6f, 12.2f, 9.2f) - 0.72f;
                    float one_b = sd_segment(lx, ly, 10.4f, 15.6f, 14.0f, 15.6f) - 0.72f;
                    d = minf(d, minf(one_s, minf(one_t, one_b)));
                }
                buf[y * SZ + x] = sdf_cov(d, dpr);
            }
        }
        upload_white_mask(r, is_one ? MZT_IMG_REPEAT_ONE : MZT_IMG_REPEAT, SZ, buf);
    }

    /* Shuffle & Shuffle Library (exact cubic Beziers from shuffleIcon() in PlayerBar.cpp) */
    for (int is_lib = 0; is_lib < 2; ++is_lib) {
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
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
                buf[y * SZ + x] = sdf_cov(d, dpr);
            }
        }
        upload_white_mask(r, is_lib ? MZT_IMG_SHUFFLE_LIB : MZT_IMG_SHUFFLE, SZ, buf);
    }

    /* Shuffle Radio (exact headphones-over-vinyl + lower-right crossing arrows from PlayerBar.cpp) */
    {
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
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
                buf[y * SZ + x] = sdf_cov(d, dpr);
            }
        }
        upload_white_mask(r, MZT_IMG_SHUFFLE_RADIO, SZ, buf);
    }

    /* Radio active indicator */
    {
        for (int y = 0; y < SZ; ++y) {
            float ly = ((float)y + 0.5f) / dpr;
            for (int x = 0; x < SZ; ++x) {
                float lx = ((float)x + 0.5f) / dpr;
                buf[y * SZ + x] = sdf_cov(sd_headphones_vinyl_raw(lx, ly), dpr);
            }
        }
        upload_white_mask(r, MZT_IMG_RADIO, SZ, buf);
    }
}

/* Crisp 32x32 (16x16 @ 2x DPR) view icons for Search 4-line cards, Files, Scrobblers. */
static void raster_view_icons(mzt_renderer *r) {
    enum { SZ = 32 };
    float buf[SZ * SZ];
    const float dpr = 2.0f;
    const float hr = 0.62f;

    /* Music note (beamed double-eighth outline matching 04-search-results.png) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float s1 = sd_segment(lx, ly, 6.2f, 11.4f, 6.2f, 3.6f) - hr;
            float s2 = sd_segment(lx, ly, 12.6f, 10.2f, 12.6f, 2.4f) - hr;
            float bm = sd_segment(lx, ly, 6.2f, 3.6f, 12.6f, 2.4f) - 0.85f;
            float h1 = fabsf(sd_ellipse_approx(lx, ly, 4.4f, 11.8f, 1.85f, 1.45f)) - hr;
            float h2 = fabsf(sd_ellipse_approx(lx, ly, 10.8f, 10.6f, 1.85f, 1.45f)) - hr;
            float d = minf(minf(s1, s2), minf(bm, minf(h1, h2)));
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_MUSIC_NOTE, SZ, buf);

    /* Person (outline head + shoulders matching 04-search-results.png) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float head = fabsf(sd_circle(lx, ly, 8.0f, 5.2f, 2.6f)) - hr;
            float sh = sd_arc_ccw(lx, ly, 8.0f, 14.0f, 5.2f, 18.0f, 144.0f) - hr;
            float base = sd_segment(lx, ly, 3.1f, 12.5f, 12.9f, 12.5f) - hr;
            buf[y * SZ + x] = sdf_cov(minf(head, minf(sh, base)), dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_PERSON, SZ, buf);

    /* Optical disc (outer ring + inner spindle ring matching 04-search-results.png) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float outer = fabsf(sd_circle(lx, ly, 8.0f, 8.0f, 5.8f)) - hr;
            float inner = fabsf(sd_circle(lx, ly, 8.0f, 8.0f, 2.0f)) - hr;
            float dot = sd_circle(lx, ly, 8.0f, 8.0f, 0.7f);
            buf[y * SZ + x] = sdf_cov(minf(outer, minf(inner, dot)), dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_DISC, SZ, buf);

    /* Folder outline (Search line 3) */
    static const float fx[6] = {2.0f, 6.2f, 7.5f, 14.0f, 14.0f, 2.0f};
    static const float fy[6] = {4.0f, 4.0f, 5.6f, 5.6f, 12.6f, 12.6f};
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d = 1e6f;
            for (int i = 0; i < 6; ++i) {
                int j = (i + 1) % 6;
                d = minf(d, sd_segment(lx, ly, fx[i], fy[i], fx[j], fy[j]));
            }
            buf[y * SZ + x] = sdf_cov(d - hr, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_FOLDER_OUTLINE, SZ, buf);

    /* Filled Adwaita folder silhouette (Files view rows) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float tab = sd_rrect(lx, ly, 1.8f, 3.0f, 5.8f, 3.6f, 1.0f);
            float body = sd_rrect(lx, ly, 1.8f, 5.0f, 12.4f, 8.2f, 1.4f);
            buf[y * SZ + x] = sdf_cov(minf(tab, body), dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_FOLDER_FILLED, SZ, buf);

    /* Document outline */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float d = sd_segment(lx, ly, 3.6f, 2.2f, 9.6f, 2.2f);
            d = minf(d, sd_segment(lx, ly, 9.6f, 2.2f, 12.4f, 5.0f));
            d = minf(d, sd_segment(lx, ly, 12.4f, 5.0f, 12.4f, 13.8f));
            d = minf(d, sd_segment(lx, ly, 12.4f, 13.8f, 3.6f, 13.8f));
            d = minf(d, sd_segment(lx, ly, 3.6f, 13.8f, 3.6f, 2.2f));
            d = minf(d, sd_segment(lx, ly, 9.4f, 2.4f, 9.4f, 5.2f));
            d = minf(d, sd_segment(lx, ly, 9.4f, 5.2f, 12.2f, 5.2f));
            buf[y * SZ + x] = sdf_cov(d - hr, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_DOCUMENT, SZ, buf);

    /* Trash can outline */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float lid = sd_segment(lx, ly, 2.6f, 4.4f, 13.4f, 4.4f);
            float hdl = fabsf(sd_rrect(lx, ly, 6.2f, 2.2f, 3.6f, 2.2f, 0.7f));
            float bin = minf(sd_segment(lx, ly, 4.0f, 4.4f, 4.8f, 13.6f),
                        minf(sd_segment(lx, ly, 4.8f, 13.6f, 11.2f, 13.6f),
                             sd_segment(lx, ly, 11.2f, 13.6f, 12.0f, 4.4f)));
            float r1 = sd_segment(lx, ly, 6.8f, 6.8f, 6.8f, 11.4f);
            float r2 = sd_segment(lx, ly, 9.2f, 6.8f, 9.2f, 11.4f);
            float d = minf(minf(lid, hdl), minf(bin, minf(r1, r2))) - hr;
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_TRASH, SZ, buf);

    /* Filter / Group funnel icon (Library Artists floating corner button) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float top = sd_segment(lx, ly, 2.4f, 3.2f, 13.6f, 3.2f);
            float l_side = sd_segment(lx, ly, 2.4f, 3.2f, 6.8f, 8.2f);
            float r_side = sd_segment(lx, ly, 13.6f, 3.2f, 9.2f, 8.2f);
            float l_stem = sd_segment(lx, ly, 6.8f, 8.2f, 6.8f, 13.0f);
            float r_stem = sd_segment(lx, ly, 9.2f, 8.2f, 9.2f, 11.6f);
            float bot = sd_segment(lx, ly, 6.8f, 13.0f, 9.2f, 11.6f);
            float d = minf(minf(top, minf(l_side, r_side)), minf(l_stem, minf(r_stem, bot))) - hr;
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_FILTER, SZ, buf);

    /* Sort arrows icon (Library Albums floating corner button) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float l_line = sd_segment(lx, ly, 5.2f, 3.2f, 5.2f, 12.8f);
            float l_h1 = sd_segment(lx, ly, 5.2f, 3.2f, 2.8f, 5.6f);
            float l_h2 = sd_segment(lx, ly, 5.2f, 3.2f, 7.6f, 5.6f);
            float r_line = sd_segment(lx, ly, 10.8f, 3.2f, 10.8f, 12.8f);
            float r_h1 = sd_segment(lx, ly, 10.8f, 12.8f, 8.4f, 10.4f);
            float r_h2 = sd_segment(lx, ly, 10.8f, 12.8f, 13.2f, 10.4f);
            float d = minf(minf(l_line, minf(l_h1, l_h2)), minf(r_line, minf(r_h1, r_h2))) - hr;
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_SORT, SZ, buf);

    /* Columns icon (Library Tracks floating corner button) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float box = fabsf(sd_rrect(lx, ly, 2.2f, 3.0f, 11.6f, 10.0f, 1.4f));
            float c1 = sd_segment(lx, ly, 6.0f, 3.0f, 6.0f, 13.0f);
            float c2 = sd_segment(lx, ly, 10.0f, 3.0f, 10.0f, 13.0f);
            float hdr = sd_segment(lx, ly, 2.2f, 6.0f, 13.8f, 6.0f);
            float d = minf(minf(box, hdr), minf(c1, c2)) - hr;
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_COLUMNS, SZ, buf);

    /* Alert / attention triangle icon (NavigationBar extension attention pill) */
    for (int y = 0; y < SZ; ++y) {
        float ly = ((float)y + 0.5f) / dpr;
        for (int x = 0; x < SZ; ++x) {
            float lx = ((float)x + 0.5f) / dpr;
            float s1 = sd_segment(lx, ly, 8.0f, 2.4f, 14.0f, 13.2f);
            float s2 = sd_segment(lx, ly, 14.0f, 13.2f, 2.0f, 13.2f);
            float s3 = sd_segment(lx, ly, 2.0f, 13.2f, 8.0f, 2.4f);
            float bang = sd_segment(lx, ly, 8.0f, 6.0f, 8.0f, 9.6f);
            float dot = sd_circle(lx, ly, 8.0f, 11.4f, 0.72f);
            float d = minf(minf(minf(s1, s2), minf(s3, bang)) - hr, dot);
            buf[y * SZ + x] = sdf_cov(d, dpr);
        }
    }
    upload_white_mask(r, MZT_IMG_ALERT, SZ, buf);
}

/* Circular Adwaita blue play overlay with subtle drop shadow & white play triangle (07-extensions-ytm.png). */
static void raster_play_overlay(mzt_renderer *r, uint32_t slot, uint32_t accent_col) {
    enum { SZ = 64 };
    uint8_t rgba[SZ * SZ * 4];
    float ac[4];
    unpack_u32(accent_col, ac);
    static const float tx[3] = {26.0f, 43.0f, 26.0f};
    static const float ty[3] = {20.5f, 31.0f, 41.5f};

    for (int y = 0; y < SZ; ++y) {
        float py = (float)y + 0.5f;
        for (int x = 0; x < SZ; ++x) {
            float px = (float)x + 0.5f;
            float pix[4] = {ac[0], ac[1], ac[2], 0.0f};
            /* Soft shadow underneath */
            float sd_sh = sd_circle(px, py, 32.0f, 33.5f, 24.5f);
            float sh_a = 0.28f * clampf(1.0f - maxf(sd_sh, 0.0f) / 6.5f, 0.0f, 1.0f);
            if (sh_a > 0.0f) over_straight(pix, 0.0f, 0.0f, 0.0f, sh_a);
            /* Accent circle */
            float dc = sd_circle(px, py, 32.0f, 31.0f, 24.0f);
            float cc = clampf(0.5f - dc, 0.0f, 1.0f);
            if (cc > 0.0f) over_straight(pix, ac[0], ac[1], ac[2], cc);
            /* Crisp white triangle */
            float dt = sd_polygon(px, py, tx, ty, 3);
            float tc = clampf(0.5f - dt, 0.0f, 1.0f);
            if (tc > 0.0f) over_straight(pix, 1.0f, 1.0f, 1.0f, tc);

            int idx = (y * SZ + x) * 4;
            rgba[idx + 0] = f_to_u8(pix[0]);
            rgba[idx + 1] = f_to_u8(pix[1]);
            rgba[idx + 2] = f_to_u8(pix[2]);
            rgba[idx + 3] = f_to_u8(pix[3]);
        }
    }
    (void)mzt_renderer_set_image(r, slot, SZ, SZ, rgba);
}

/* Crisp upward triangular pointer mask for MusicExplorer inline drawer (32x16 -> drawn at 16x8 or 24x12). */
static void raster_pointer_up(mzt_renderer *r, uint32_t slot) {
    enum { W = 32, H = 16 };
    uint8_t rgba[W * H * 4];
    static const float vx[3] = {2.0f, 16.0f, 30.0f};
    static const float vy[3] = {16.0f, 1.5f, 16.0f};
    for (int y = 0; y < H; ++y) {
        float py = (float)y + 0.5f;
        for (int x = 0; x < W; ++x) {
            float px = (float)x + 0.5f;
            float d = sd_polygon(px, py, vx, vy, 3);
            float cov = clampf(0.5f - d, 0.0f, 1.0f);
            int idx = (y * W + x) * 4;
            rgba[idx + 0] = 255U;
            rgba[idx + 1] = 255U;
            rgba[idx + 2] = 255U;
            rgba[idx + 3] = f_to_u8(cov);
        }
    }
    (void)mzt_renderer_set_image(r, slot, W, H, rgba);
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

/* ==================== Real Local PNG Cover Loader & Downscaler ==================== */

static bool decode_png_rgba_raw(const char *path, uint8_t **out_rgba, int *out_w, int *out_h) {
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) return false;

    uint8_t sig[8];
    if (fread(sig, 1U, 8U, fp) != 8U || png_sig_cmp(sig, 0, 8) != 0) {
        fclose(fp);
        return false;
    }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (png == NULL) {
        fclose(fp);
        return false;
    }
    png_infop info = png_create_info_struct(png);
    if (info == NULL) {
        png_destroy_read_struct(&png, NULL, NULL);
        fclose(fp);
        return false;
    }

    uint8_t *volatile src_rgba = NULL;
    png_bytep *volatile rows = NULL;
    if (setjmp(png_jmpbuf(png)) != 0) {
        free(rows);
        free(src_rgba);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return false;
    }

    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    png_uint_32 sw = png_get_image_width(png, info);
    png_uint_32 sh = png_get_image_height(png, info);
    int bit_depth = png_get_bit_depth(png, info);
    int color_type = png_get_color_type(png, info);

    if (sw == 0U || sh == 0U || sw > 4096U || sh > 4096U) {
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return false;
    }

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png, 0xFFU, PNG_FILLER_AFTER);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    png_read_update_info(png, info);

    uint8_t *buf = (uint8_t *)malloc((size_t)sw * (size_t)sh * 4U);
    png_bytep *row_ptrs = (png_bytep *)malloc((size_t)sh * sizeof(*row_ptrs));
    src_rgba = buf;
    rows = row_ptrs;
    if (buf == NULL || row_ptrs == NULL) {
        free(row_ptrs);
        free(buf);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return false;
    }
    for (png_uint_32 y = 0U; y < sh; ++y) {
        row_ptrs[y] = (png_bytep)(buf + (size_t)y * (size_t)sw * 4U);
    }
    png_read_image(png, row_ptrs);
    png_destroy_read_struct(&png, &info, NULL);
    free(row_ptrs);
    fclose(fp);

    *out_rgba = buf;
    *out_w = (int)sw;
    *out_h = (int)sh;
    return true;
}

static bool load_png_downscaled(const char *path, int max_dim,
                                uint8_t **out_rgba, int *out_w, int *out_h,
                                uint8_t *avg_r, uint8_t *avg_g, uint8_t *avg_b) {
    uint8_t *src_rgba = NULL;
    int sw_i = 0, sh_i = 0;
    if (!decode_png_rgba_raw(path, &src_rgba, &sw_i, &sh_i)) return false;
    png_uint_32 sw = (png_uint_32)sw_i;
    png_uint_32 sh = (png_uint_32)sh_i;

    int dw = sw_i;
    int dh = sh_i;
    uint8_t *dst_rgba = NULL;
    if (dw > max_dim || dh > max_dim) {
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
        /* Clean box/bilinear downscale */
        float sx_step = (float)sw / (float)dw;
        float sy_step = (float)sh / (float)dh;
        for (int y = 0; y < dh; ++y) {
            int y0 = (int)floorf((float)y * sy_step);
            int y1 = (int)ceilf((float)(y + 1) * sy_step);
            if (y1 <= y0) y1 = y0 + 1;
            if (y1 > (int)sh) y1 = (int)sh;
            for (int x = 0; x < dw; ++x) {
                int x0 = (int)floorf((float)x * sx_step);
                int x1 = (int)ceilf((float)(x + 1) * sx_step);
                if (x1 <= x0) x1 = x0 + 1;
                if (x1 > (int)sw) x1 = (int)sw;
                uint64_t sr = 0U, sg = 0U, sb = 0U, sa = 0U, cnt = 0U;
                for (int sy = y0; sy < y1; ++sy) {
                    const uint8_t *p = src_rgba + ((size_t)sy * (size_t)sw + (size_t)x0) * 4U;
                    for (int sx = x0; sx < x1; ++sx, p += 4) {
                        sr += p[0]; sg += p[1]; sb += p[2]; sa += p[3];
                        cnt++;
                    }
                }
                uint8_t *dp = dst_rgba + ((size_t)y * (size_t)dw + (size_t)x) * 4U;
                dp[0] = (uint8_t)(sr / cnt);
                dp[1] = (uint8_t)(sg / cnt);
                dp[2] = (uint8_t)(sb / cnt);
                dp[3] = (uint8_t)(sa / cnt);
            }
        }
        free(src_rgba);
    } else {
        dst_rgba = src_rgba;
    }

    uint64_t sum_r = 0U, sum_g = 0U, sum_b = 0U;
    size_t n = (size_t)dw * (size_t)dh;
    for (size_t i = 0U; i < n; ++i) {
        sum_r += dst_rgba[i * 4U + 0U];
        sum_g += dst_rgba[i * 4U + 1U];
        sum_b += dst_rgba[i * 4U + 2U];
    }
    if (avg_r != NULL) *avg_r = (uint8_t)(sum_r / n);
    if (avg_g != NULL) *avg_g = (uint8_t)(sum_g / n);
    if (avg_b != NULL) *avg_b = (uint8_t)(sum_b / n);

    *out_rgba = dst_rgba;
    *out_w = dw;
    *out_h = dh;
    return true;
}

static bool find_sidecar_png(const char *audio_path, char out_path[PATH_MAX]) {
    if (audio_path == NULL || audio_path[0] == '\0') return false;
    size_t len = strlen(audio_path);
    if (len > 4U && strcmp(audio_path + len - 4U, ".png") == 0 && access(audio_path, R_OK) == 0) {
        snprintf(out_path, PATH_MAX, "%s", audio_path);
        return true;
    }
    const char *slash = strrchr(audio_path, '/');
    if (slash == NULL || slash == audio_path) return false;
    size_t dlen = (size_t)(slash - audio_path);
    if (dlen + 20U >= PATH_MAX) return false;

    static const char *const names[] = {
        "cover.png", "folder.png", "front.png", "album.png", "Cover.png", "Folder.png",
    };
    for (size_t i = 0U; i < sizeof(names) / sizeof(names[0]); ++i) {
        int n = snprintf(out_path, PATH_MAX, "%.*s/%s", (int)dlen, audio_path, names[i]);
        if (n > 0 && n < PATH_MAX && access(out_path, R_OK) == 0) {
            return true;
        }
    }
    return false;
}

/* ==================== O(1) Cover Hash & Async Decode Worker ==================== */

static uint64_t icon_fnv1a64(const char *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    if (s == NULL) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p != 0U; ++p) {
        h ^= (uint64_t)(*p);
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static void cover_hash_rebuild(mzt_icon_bank *bank) {
    for (int i = 0; i < MZT_COVER_HASH_CAP; ++i) {
        bank->cover_hash[i] = -1;
    }
    for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
        if (!bank->covers[i].occupied) continue;
        uint32_t mask = (uint32_t)(MZT_COVER_HASH_CAP - 1);
        uint32_t idx = (uint32_t)(icon_fnv1a64(bank->covers[i].key) & (uint64_t)mask);
        while (bank->cover_hash[idx] >= 0) {
            idx = (idx + 1U) & mask;
        }
        bank->cover_hash[idx] = (int16_t)i;
    }
}

static int cover_hash_find(const mzt_icon_bank *bank, const char *key) {
    uint32_t mask = (uint32_t)(MZT_COVER_HASH_CAP - 1);
    uint32_t idx = (uint32_t)(icon_fnv1a64(key) & (uint64_t)mask);
    for (int probes = 0; probes < MZT_COVER_HASH_CAP; ++probes) {
        int16_t slot = bank->cover_hash[idx];
        if (slot < 0) return -1;
        if (slot < MZT_COVER_CACHE_SLOTS && bank->covers[slot].occupied &&
            strcmp(bank->covers[slot].key, key) == 0) {
            return (int)slot;
        }
        idx = (idx + 1U) & mask;
    }
    return -1;
}

static void cover_hash_insert(mzt_icon_bank *bank, int slot_idx) {
    if (slot_idx < 0 || slot_idx >= MZT_COVER_CACHE_SLOTS || !bank->covers[slot_idx].occupied) return;
    uint32_t mask = (uint32_t)(MZT_COVER_HASH_CAP - 1);
    uint32_t idx = (uint32_t)(icon_fnv1a64(bank->covers[slot_idx].key) & (uint64_t)mask);
    for (int probes = 0; probes < MZT_COVER_HASH_CAP; ++probes) {
        if (bank->cover_hash[idx] < 0) {
            bank->cover_hash[idx] = (int16_t)slot_idx;
            return;
        }
        if (bank->cover_hash[idx] == (int16_t)slot_idx) return;
        idx = (idx + 1U) & mask;
    }
    cover_hash_rebuild(bank);
}

static int cover_pick_lru_slot(const mzt_icon_bank *bank, bool allow_evict_loaded) {
    int empty_idx = -1;
    int miss_lru_idx = -1;
    uint64_t miss_lru_min = UINT64_MAX;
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
        if (e->last_used < lru_min) {
            lru_min = e->last_used;
            lru_idx = i;
        }
    }
    if (empty_idx >= 0) return empty_idx;
    if (miss_lru_idx >= 0) return miss_lru_idx;
    return allow_evict_loaded ? lru_idx : -1;
}

static void *icon_decode_worker(void *arg) {
    mzt_icon_bank *bank = (mzt_icon_bank *)arg;
    for (;;) {
        pthread_mutex_lock(&bank->mu);
        while (bank->pending_count == 0U && !bank->worker_stop) {
            pthread_cond_wait(&bank->cv, &bank->mu);
        }
        if (bank->worker_stop) {
            bank->has_inflight = false;
            pthread_mutex_unlock(&bank->mu);
            break;
        }
        mzt_icon_decode_job job = bank->pending[0];
        if (bank->pending_count > 1U) {
            memmove(&bank->pending[0], &bank->pending[1],
                    (bank->pending_count - 1U) * sizeof(bank->pending[0]));
        }
        bank->pending_count--;
        snprintf(bank->inflight_key, sizeof(bank->inflight_key), "%s", job.cache_key);
        bank->has_inflight = true;
        pthread_mutex_unlock(&bank->mu);

        uint8_t *rgba = NULL;
        int w = 0, h = 0;
        uint8_t ar = 96U, ag = 124U, ab = 158U;
        bool ok = false;
        if (job.is_sidecar) {
            char sidecar_path[PATH_MAX];
            if (find_sidecar_png(job.path, sidecar_path)) {
                ok = load_png_downscaled(sidecar_path, 160, &rgba, &w, &h, &ar, &ag, &ab);
            }
        } else {
            ok = load_png_downscaled(job.path, 160, &rgba, &w, &h, &ar, &ag, &ab);
        }

        pthread_mutex_lock(&bank->mu);
        bank->has_inflight = false;
        bank->inflight_key[0] = '\0';
        if (bank->worker_stop || job.generation != bank->invalidation_gen) {
            free(rgba);
        } else {
            if (bank->completed_count >= bank->completed_cap) {
                size_t ncap = bank->completed_cap == 0U ? 32U : bank->completed_cap * 2U;
                mzt_icon_decode_result *grown = (mzt_icon_decode_result *)realloc(
                    bank->completed, ncap * sizeof(*grown));
                if (grown != NULL) {
                    bank->completed = grown;
                    bank->completed_cap = ncap;
                }
            }
            if (bank->completed_count < bank->completed_cap) {
                mzt_icon_decode_result *res = &bank->completed[bank->completed_count++];
                memset(res, 0, sizeof(*res));
                snprintf(res->cache_key, sizeof(res->cache_key), "%s", job.cache_key);
                res->rgba = rgba;
                res->width = w;
                res->height = h;
                res->avg_r = ar;
                res->avg_g = ag;
                res->avg_b = ab;
                res->ok = ok;
                res->is_sidecar = job.is_sidecar;
                res->generation = job.generation;
            } else {
                free(rgba);
            }
        }
        pthread_mutex_unlock(&bank->mu);
    }
    return NULL;
}

static void icon_bank_enqueue_async(mzt_icon_bank *bank, const char *cache_key,
                                    const char *path, bool is_sidecar) {
    if (bank == NULL || !bank->sync_inited || cache_key == NULL || path == NULL) return;
    pthread_mutex_lock(&bank->mu);
    if (bank->worker_stop) {
        pthread_mutex_unlock(&bank->mu);
        return;
    }
    if (bank->has_inflight && strcmp(bank->inflight_key, cache_key) == 0) {
        pthread_mutex_unlock(&bank->mu);
        return;
    }
    for (size_t i = 0U; i < bank->pending_count; ++i) {
        if (strcmp(bank->pending[i].cache_key, cache_key) == 0) {
            pthread_mutex_unlock(&bank->mu);
            return;
        }
    }
    for (size_t i = 0U; i < bank->completed_count; ++i) {
        if (strcmp(bank->completed[i].cache_key, cache_key) == 0) {
            pthread_mutex_unlock(&bank->mu);
            return;
        }
    }

    if (!bank->worker_started) {
        if (pthread_create(&bank->worker_thread, NULL, icon_decode_worker, bank) == 0) {
            bank->worker_started = true;
        } else {
            pthread_mutex_unlock(&bank->mu);
            return;
        }
    }

    if (bank->pending_count >= bank->pending_cap) {
        size_t ncap = bank->pending_cap == 0U ? 32U : bank->pending_cap * 2U;
        mzt_icon_decode_job *grown = (mzt_icon_decode_job *)realloc(bank->pending, ncap * sizeof(*grown));
        if (grown == NULL) {
            pthread_mutex_unlock(&bank->mu);
            return;
        }
        bank->pending = grown;
        bank->pending_cap = ncap;
    }
    mzt_icon_decode_job *j = &bank->pending[bank->pending_count++];
    memset(j, 0, sizeof(*j));
    snprintf(j->cache_key, sizeof(j->cache_key), "%s", cache_key);
    snprintf(j->path, sizeof(j->path), "%s", path);
    j->is_sidecar = is_sidecar;
    j->generation = bank->invalidation_gen;
    pthread_cond_signal(&bank->cv);
    pthread_mutex_unlock(&bank->mu);
}

/* ==================== Public API ==================== */

void mzt_icon_bank_init(mzt_icon_bank *bank) {
    if (bank == NULL) return;
    memset(bank, 0, sizeof(*bank));
    bank->sync_decode = true;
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
        bool need_join = bank->worker_started;
        pthread_cond_broadcast(&bank->cv);
        pthread_mutex_unlock(&bank->mu);

        if (need_join) {
            (void)pthread_join(bank->worker_thread, NULL);
        }
        for (size_t i = 0U; i < bank->completed_count; ++i) {
            free(bank->completed[i].rgba);
        }
        free(bank->completed);
        free(bank->pending);
        pthread_cond_destroy(&bank->cv);
        pthread_mutex_destroy(&bank->mu);
    }
    memset(bank, 0, sizeof(*bank));
    cover_hash_rebuild(bank);
}

void mzt_icon_bank_set_sync_decode(mzt_icon_bank *bank, bool sync_decode) {
    if (bank == NULL) return;
    bank->sync_decode = sync_decode;
}

bool mzt_icon_bank_has_pending(mzt_icon_bank *bank) {
    if (bank == NULL || !bank->sync_inited) return false;
    pthread_mutex_lock(&bank->mu);
    bool busy = (bank->pending_count > 0U || bank->completed_count > 0U || bank->has_inflight);
    pthread_mutex_unlock(&bank->mu);
    return busy;
}

bool mzt_icon_bank_pump_decoded(mzt_icon_bank *bank, mzt_renderer *r, int max_uploads_per_frame) {
    if (bank == NULL || r == NULL || !bank->sync_inited) return false;
    if (max_uploads_per_frame <= 0) max_uploads_per_frame = 8;

    bool uploaded_any = false;
    int budget = max_uploads_per_frame;
    while (budget > 0) {
        mzt_icon_decode_result res;
        memset(&res, 0, sizeof(res));
        bool have_item = false;

        pthread_mutex_lock(&bank->mu);
        while (bank->completed_count > 0U) {
            res = bank->completed[0];
            if (bank->completed_count > 1U) {
                memmove(&bank->completed[0], &bank->completed[1],
                        (bank->completed_count - 1U) * sizeof(bank->completed[0]));
            }
            bank->completed_count--;
            if (res.generation != bank->invalidation_gen) {
                free(res.rgba);
                memset(&res, 0, sizeof(res));
                continue;
            }
            have_item = true;
            break;
        }
        pthread_mutex_unlock(&bank->mu);

        if (!have_item) break;

        if (res.ok && res.rgba != NULL && res.width > 0 && res.height > 0) {
            bank->lru_clock++;
            int existing = cover_hash_find(bank, res.cache_key);
            int target = existing >= 0 ? existing : cover_pick_lru_slot(bank, true);
            if (target >= 0) {
                bool replaced = (existing < 0 && bank->covers[target].occupied);
                mzt_cover_entry *e = &bank->covers[target];
                memset(e, 0, sizeof(*e));
                snprintf(e->key, sizeof(e->key), "%s", res.cache_key);
                e->last_used = bank->lru_clock;
                e->occupied = true;
                e->avg_r = res.avg_r;
                e->avg_g = res.avg_g;
                e->avg_b = res.avg_b;
                uint32_t slot = (uint32_t)(MZT_IMG_COVER_BASE + target);
                if (mzt_renderer_set_image(r, slot, res.width, res.height, res.rgba)) {
                    e->slot = slot;
                    uploaded_any = true;
                } else {
                    e->occupied = false;
                    e->slot = 0U;
                }
                if (replaced || !e->occupied) {
                    cover_hash_rebuild(bank);
                } else {
                    cover_hash_insert(bank, target);
                }
            }
            free(res.rgba);
            budget--;
        } else {
            free(res.rgba);
            if (res.is_sidecar) {
                bank->lru_clock++;
                int existing = cover_hash_find(bank, res.cache_key);
                int miss_target = existing >= 0 ? existing : cover_pick_lru_slot(bank, false);
                if (miss_target >= 0) {
                    bool replaced = (existing < 0 && bank->covers[miss_target].occupied);
                    mzt_cover_entry *e = &bank->covers[miss_target];
                    memset(e, 0, sizeof(*e));
                    snprintf(e->key, sizeof(e->key), "%s", res.cache_key);
                    e->last_used = bank->lru_clock;
                    e->occupied = true;
                    e->slot = 0U;
                    e->avg_r = 96U;
                    e->avg_g = 124U;
                    e->avg_b = 158U;
                    if (replaced) cover_hash_rebuild(bank);
                    else cover_hash_insert(bank, miss_target);
                }
            }
        }
    }
    return uploaded_any;
}

void mzt_icon_bank_sync(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th) {
    if (bank == NULL || r == NULL || th == NULL) return;

    if (!bank->static_uploaded) {
        raster_star_mask(r, MZT_IMG_STAR_FULL);
        raster_star_mask(r, MZT_IMG_STAR_EMPTY);
        raster_star_half_colored(r, MZT_IMG_STAR_HALF_SEL,
                                 MZT_RGBA(255, 255, 255, 255), MZT_RGBA(255, 255, 255, 96));
        raster_heart(r, MZT_IMG_HEART_OUTLINE, false);
        raster_heart(r, MZT_IMG_HEART_FILLED, true);
        raster_dislike(r, MZT_IMG_DISLIKE);
        raster_chevron(r, MZT_IMG_CHEVRON_DOWN, 0);
        raster_chevron(r, MZT_IMG_CHEVRON_RIGHT, 1);
        raster_chevron(r, MZT_IMG_UP_ARROW, 2);
        raster_check(r, MZT_IMG_CHECK);
        raster_clear_x(r, MZT_IMG_CLEAR_X);
        raster_nav_icons(r);
        raster_transport_and_mode_icons(r);
        raster_view_icons(r);
        raster_play_overlay(r, MZT_IMG_PLAY_OVERLAY, th->accent);
        raster_tri_disclosure(r, MZT_IMG_TRI_DOWN, true);
        raster_tri_disclosure(r, MZT_IMG_TRI_RIGHT, false);
        raster_pointer_up(r, MZT_IMG_POINTER_UP);
        raster_album_fallback(r, MZT_IMG_ALBUM_FALLBACK_LIGHT, false);
        raster_album_fallback(r, MZT_IMG_ALBUM_FALLBACK_DARK, true);
        bank->static_uploaded = true;
    }

    if (!bank->theme_uploaded || bank->uploaded_theme != th->id) {
        raster_star_half_colored(r, MZT_IMG_STAR_HALF, th->star_filled, th->star_empty);
        bank->uploaded_theme = th->id;
        bank->theme_uploaded = true;
    }
}

uint32_t mzt_icon_bank_resolve_cover(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                     const char *audio_path, const char *album_key,
                                     uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    uint32_t fallback = (th != NULL && th->is_dark)
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    /* Default subtle slate-blue accent for vinyl fallback covers */
    uint8_t def_r = 96U, def_g = 124U, def_b = 158U;
    if (out_r != NULL) *out_r = def_r;
    if (out_g != NULL) *out_g = def_g;
    if (out_b != NULL) *out_b = def_b;

    if (bank == NULL || r == NULL || audio_path == NULL || audio_path[0] == '\0') {
        return fallback;
    }

    const char *key = audio_path;
    (void)album_key;

    /* Check O(1) LRU cache by audio directory or path (namespaced with "dir:" so it never collides with "png:") */
    char dir_key[384];
    const char *slash = strrchr(key, '/');
    if (slash != NULL && slash > key) {
        size_t dlen = (size_t)(slash - key);
        if (dlen > sizeof(dir_key) - 5U) dlen = sizeof(dir_key) - 5U;
        memcpy(dir_key, "dir:", 4U);
        memcpy(dir_key + 4U, key, dlen);
        dir_key[4U + dlen] = '\0';
    } else {
        snprintf(dir_key, sizeof(dir_key), "dir:%s", key);
    }

    bank->lru_clock++;
    int found = cover_hash_find(bank, dir_key);
    if (found >= 0) {
        mzt_cover_entry *e = &bank->covers[found];
        e->last_used = bank->lru_clock;
        if (e->slot != 0U) {
            if (out_r != NULL) *out_r = e->avg_r;
            if (out_g != NULL) *out_g = e->avg_g;
            if (out_b != NULL) *out_b = e->avg_b;
            return e->slot;
        }
        return fallback;
    }

    if (!bank->sync_decode) {
        icon_bank_enqueue_async(bank, dir_key, audio_path, true);
        return fallback;
    }

    char png_path[PATH_MAX];
    if (!find_sidecar_png(audio_path, png_path)) {
        /* Sidecar miss: never evict a real loaded cover texture slot; only record miss if a free/miss slot exists. */
        int miss_target = cover_pick_lru_slot(bank, false);
        if (miss_target >= 0) {
            bool replaced = bank->covers[miss_target].occupied;
            mzt_cover_entry *e = &bank->covers[miss_target];
            memset(e, 0, sizeof(*e));
            snprintf(e->key, sizeof(e->key), "%s", dir_key);
            e->last_used = bank->lru_clock;
            e->occupied = true;
            e->slot = 0U;
            e->avg_r = def_r;
            e->avg_g = def_g;
            e->avg_b = def_b;
            if (replaced) cover_hash_rebuild(bank);
            else cover_hash_insert(bank, miss_target);
        }
        return fallback;
    }

    int target = cover_pick_lru_slot(bank, true);
    bool replaced = bank->covers[target].occupied;
    mzt_cover_entry *e = &bank->covers[target];
    memset(e, 0, sizeof(*e));
    snprintf(e->key, sizeof(e->key), "%s", dir_key);
    e->last_used = bank->lru_clock;
    e->occupied = true;
    e->avg_r = def_r;
    e->avg_g = def_g;
    e->avg_b = def_b;

    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    if (load_png_downscaled(png_path, 160, &rgba, &w, &h, &e->avg_r, &e->avg_g, &e->avg_b)) {
        uint32_t slot = (uint32_t)(MZT_IMG_COVER_BASE + target);
        if (mzt_renderer_set_image(r, slot, w, h, rgba)) {
            e->slot = slot;
            if (out_r != NULL) *out_r = e->avg_r;
            if (out_g != NULL) *out_g = e->avg_g;
            if (out_b != NULL) *out_b = e->avg_b;
        }
        free(rgba);
        if (e->slot != 0U) {
            if (replaced) cover_hash_rebuild(bank);
            else cover_hash_insert(bank, target);
            return e->slot;
        }
    }

    e->occupied = false;
    e->slot = 0U;
    if (replaced) cover_hash_rebuild(bank);
    return fallback;
}

void mzt_icon_bank_invalidate_png(mzt_icon_bank *bank, const char *png_path) {
    if (bank == NULL) return;
    bool all = (png_path == NULL || png_path[0] == '\0');
    char cache_key[384] = "";
    if (!all) {
        snprintf(cache_key, sizeof(cache_key), "png:%s", png_path);
    }
    if (all) {
        for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
            if (bank->covers[i].occupied && strncmp(bank->covers[i].key, "png:", 4U) == 0) {
                memset(&bank->covers[i], 0, sizeof(bank->covers[i]));
            }
        }
    } else {
        for (int i = 0; i < MZT_COVER_CACHE_SLOTS; ++i) {
            if (bank->covers[i].occupied && strcmp(bank->covers[i].key, cache_key) == 0) {
                memset(&bank->covers[i], 0, sizeof(bank->covers[i]));
            }
        }
    }
    cover_hash_rebuild(bank);

    if (bank->sync_inited) {
        pthread_mutex_lock(&bank->mu);
        bank->invalidation_gen++;
        size_t pw = 0U;
        for (size_t i = 0U; i < bank->pending_count; ++i) {
            bool drop = all ? (strncmp(bank->pending[i].cache_key, "png:", 4U) == 0)
                            : (strcmp(bank->pending[i].cache_key, cache_key) == 0);
            if (!drop) {
                bank->pending[i].generation = bank->invalidation_gen;
                bank->pending[pw++] = bank->pending[i];
            }
        }
        bank->pending_count = pw;

        size_t cw = 0U;
        for (size_t i = 0U; i < bank->completed_count; ++i) {
            bool drop = all ? (strncmp(bank->completed[i].cache_key, "png:", 4U) == 0)
                            : (strcmp(bank->completed[i].cache_key, cache_key) == 0);
            if (drop) {
                free(bank->completed[i].rgba);
            } else {
                bank->completed[i].generation = bank->invalidation_gen;
                bank->completed[cw++] = bank->completed[i];
            }
        }
        bank->completed_count = cw;
        pthread_mutex_unlock(&bank->mu);
    }
}

uint32_t mzt_icon_bank_resolve_png_file(mzt_icon_bank *bank, mzt_renderer *r, const mzt_theme *th,
                                        const char *png_path,
                                        uint8_t *out_r, uint8_t *out_g, uint8_t *out_b) {
    uint32_t fallback = (th != NULL && th->is_dark)
        ? (uint32_t)MZT_IMG_ALBUM_FALLBACK_DARK
        : (uint32_t)MZT_IMG_ALBUM_FALLBACK_LIGHT;
    uint8_t def_r = 96U, def_g = 124U, def_b = 158U;
    if (out_r != NULL) *out_r = def_r;
    if (out_g != NULL) *out_g = def_g;
    if (out_b != NULL) *out_b = def_b;

    if (bank == NULL || r == NULL || png_path == NULL || png_path[0] == '\0') {
        return fallback;
    }

    char cache_key[384];
    snprintf(cache_key, sizeof(cache_key), "png:%s", png_path);

    bank->lru_clock++;
    int found = cover_hash_find(bank, cache_key);
    if (found >= 0) {
        mzt_cover_entry *e = &bank->covers[found];
        e->last_used = bank->lru_clock;
        if (e->slot != 0U) {
            if (out_r != NULL) *out_r = e->avg_r;
            if (out_g != NULL) *out_g = e->avg_g;
            if (out_b != NULL) *out_b = e->avg_b;
            return e->slot;
        }
        return fallback;
    }

    if (!bank->sync_decode) {
        icon_bank_enqueue_async(bank, cache_key, png_path, false);
        return fallback;
    }

    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    uint8_t ar = def_r, ag = def_g, ab = def_b;
    if (!load_png_downscaled(png_path, 160, &rgba, &w, &h, &ar, &ag, &ab)) {
        /* Never permanently cache a runtime PNG load failure: allow retry when file becomes ready. */
        return fallback;
    }

    int target = cover_pick_lru_slot(bank, true);
    bool replaced = bank->covers[target].occupied;
    mzt_cover_entry *e = &bank->covers[target];
    memset(e, 0, sizeof(*e));
    snprintf(e->key, sizeof(e->key), "%s", cache_key);
    e->last_used = bank->lru_clock;
    e->occupied = true;
    e->avg_r = ar;
    e->avg_g = ag;
    e->avg_b = ab;

    uint32_t slot = (uint32_t)(MZT_IMG_COVER_BASE + target);
    if (mzt_renderer_set_image(r, slot, w, h, rgba)) {
        e->slot = slot;
        if (out_r != NULL) *out_r = e->avg_r;
        if (out_g != NULL) *out_g = e->avg_g;
        if (out_b != NULL) *out_b = e->avg_b;
    } else {
        e->occupied = false;
        e->slot = 0U;
    }
    free(rgba);
    if (replaced || !e->occupied) cover_hash_rebuild(bank);
    else cover_hash_insert(bank, target);
    return e->slot != 0U ? e->slot : fallback;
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
