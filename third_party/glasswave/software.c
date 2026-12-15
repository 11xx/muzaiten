#include "scene.h"

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct gw_rect {
    float x;
    float y;
    float w;
    float h;
} gw_rect;

typedef struct gw_rgb {
    float r;
    float g;
    float b;
} gw_rgb;

static inline float gw_finite(float v, float fallback) {
    return isfinite(v) ? v : fallback;
}

static inline float gw_minf(float a, float b) {
    return a < b ? a : b;
}

static inline float gw_maxf(float a, float b) {
    return a > b ? a : b;
}

static inline float gw_clampf(float v, float lo, float hi) {
    float t = v < lo ? lo : v;
    return t > hi ? hi : t;
}

static inline float gw_lerpf(float a, float b, float t) {
    return a + (b - a) * t;
}

static inline gw_rgb gw_rgb_lerp(gw_rgb a, gw_rgb b, float t) {
    gw_rgb out;
    out.r = gw_lerpf(a.r, b.r, t);
    out.g = gw_lerpf(a.g, b.g, t);
    out.b = gw_lerpf(a.b, b.b, t);
    return out;
}

static inline float gw_smoothstep(float e0, float e1, float x) {
    if (e1 <= e0) {
        return x >= e1 ? 1.0f : 0.0f;
    }
    float t = gw_clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline uint8_t gw_u8(float v) {
    float c = v < 0.0f ? 0.0f : (v > 255.0f ? 255.0f : v);
    return (uint8_t)(c + 0.5f);
}

static inline gw_rect gw_read_rect(const gw_uniforms *u, int idx) {
    gw_rect r;
    r.x = gw_finite(u->params[idx][0], 0.0f);
    r.y = gw_finite(u->params[idx][1], 0.0f);
    r.w = gw_finite(u->params[idx][2], 0.0f);
    r.h = gw_finite(u->params[idx][3], 0.0f);
    return r;
}

static inline bool gw_rect_valid(gw_rect r) {
    return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) && r.w > 0.5f && r.h > 0.5f;
}

static void gw_clip_bounds(float x0, float y0, float x1, float y1, int w, int h, int *ix0, int *iy0, int *ix1,
                           int *iy1) {
    float fw = (float)w;
    float fh = (float)h;
    float cx0 = gw_clampf(floorf(gw_finite(x0, 0.0f)), 0.0f, fw);
    float cy0 = gw_clampf(floorf(gw_finite(y0, 0.0f)), 0.0f, fh);
    float cx1 = gw_clampf(ceilf(gw_finite(x1, 0.0f)), 0.0f, fw);
    float cy1 = gw_clampf(ceilf(gw_finite(y1, 0.0f)), 0.0f, fh);
    *ix0 = (int)cx0;
    *iy0 = (int)cy0;
    *ix1 = (int)cx1;
    *iy1 = (int)cy1;
}

static inline void gw_blend_px(uint8_t *dst, float r, float g, float b, float a) {
    if (a <= 0.0f) {
        return;
    }
    if (a >= 1.0f) {
        dst[0] = gw_u8(r);
        dst[1] = gw_u8(g);
        dst[2] = gw_u8(b);
        dst[3] = 255u;
        return;
    }
    float inv = 1.0f - a;
    dst[0] = gw_u8((float)dst[0] * inv + r * a);
    dst[1] = gw_u8((float)dst[1] * inv + g * a);
    dst[2] = gw_u8((float)dst[2] * inv + b * a);
    dst[3] = 255u;
}

static inline void gw_add_px(uint8_t *dst, float r, float g, float b) {
    dst[0] = gw_u8((float)dst[0] + r);
    dst[1] = gw_u8((float)dst[1] + g);
    dst[2] = gw_u8((float)dst[2] + b);
    dst[3] = 255u;
}

static inline uint32_t gw_pack_rgba(uint32_t r, uint32_t g, uint32_t b) {
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return (r << 24) | (g << 16) | (b << 8) | 0xFFu;
#else
    return r | (g << 8) | (b << 16) | 0xFF000000u;
#endif
}

static inline int32_t gw_to_q16(float v) {
    return (int32_t)(gw_clampf(v, 0.0f, 255.0f) * 65536.0f);
}

static inline float gw_round_rect_sdf(float px, float py, float cx, float cy, float hw, float hh, float cr) {
    float qx = fabsf(px - cx) - (hw - cr);
    float qy = fabsf(py - cy) - (hh - cr);
    if (qx > 0.0f && qy > 0.0f) {
        return sqrtf(qx * qx + qy * qy) - cr;
    }
    return (qx > qy ? qx : qy) - cr;
}

enum { GW_BG_STEP = 16, GW_BG_CHUNK = 64 };

/* Emit n_full aligned 16-px spans plus an optional partial tail using Q8.16 interpolation and 4x4 Bayer dither. */
static void gw_bg_emit_chunk(uint8_t *row, int x, int y, int n_full, int tail, const int32_t *rq, const int32_t *gq,
                             const int32_t *bq) {
    static const int32_t bayer16_q16[4][16] = {
        {0, 32768, 8192, 40960, 0, 32768, 8192, 40960, 0, 32768, 8192, 40960, 0, 32768, 8192, 40960},
        {49152, 16384, 57344, 24576, 49152, 16384, 57344, 24576, 49152, 16384, 57344, 24576, 49152, 16384, 57344,
         24576},
        {12288, 45056, 4096, 36864, 12288, 45056, 4096, 36864, 12288, 45056, 4096, 36864, 12288, 45056, 4096, 36864},
        {61440, 28672, 53248, 20480, 61440, 28672, 53248, 20480, 61440, 28672, 53248, 20480, 61440, 28672, 53248,
         20480},
    };
    const int32_t *brow = bayer16_q16[y & 3];
    uint8_t *dst = row + (size_t)x * 4u;

    for (int i = 0; i < n_full; ++i, dst += 64) {
        int32_t r0 = rq[i], g0 = gq[i], b0 = bq[i];
        int32_t dr = (rq[i + 1] - r0) / 16;
        int32_t dg = (gq[i + 1] - g0) / 16;
        int32_t db = (bq[i + 1] - b0) / 16;
        uint32_t px[16];
        for (int k = 0; k < 16; ++k) {
            int32_t d = brow[k];
            px[k] = gw_pack_rgba((uint32_t)(r0 + k * dr + d) >> 16, (uint32_t)(g0 + k * dg + d) >> 16,
                                 (uint32_t)(b0 + k * db + d) >> 16);
        }
        memcpy(dst, px, sizeof(px));
    }
    if (tail > 0) {
        int xt = x + n_full * GW_BG_STEP;
        int32_t r0 = rq[n_full], g0 = gq[n_full], b0 = bq[n_full];
        int32_t dr = (rq[n_full + 1] - r0) / tail;
        int32_t dg = (gq[n_full + 1] - g0) / tail;
        int32_t db = (bq[n_full + 1] - b0) / tail;
        for (int k = 0; k < tail; ++k) {
            int32_t d = brow[(xt + k) & 3];
            uint32_t pk = gw_pack_rgba((uint32_t)(r0 + k * dr + d) >> 16, (uint32_t)(g0 + k * dg + d) >> 16,
                                       (uint32_t)(b0 + k * db + d) >> 16);
            memcpy(dst + (size_t)k * 4u, &pk, sizeof(pk));
        }
    }
}

typedef struct gw_bg_glass_ctx {
    float inv_w;
    float inv_h;
    float wave_y;
    float floor_y;
    float split_lo;
    float split_hi;
    float play_cx;
    float play_cy;
    float play_inv_rx;
    float play_inv_ry;
    bool has_play;
    float lens_x;
    float lens_floor_y;
    float lens_inv_r;
    bool has_lens;
    float footer_y;
    bool has_footer;
    float ambient;
    float play_boost;
    gw_rgb warm;
    gw_rgb cool;
} gw_bg_glass_ctx;

static void gw_draw_bg_glass(int w, int h, const gw_bg_glass_ctx *ctx, uint8_t *out) {
    float kx1 = 6.2831853f * 1.35f * ctx->inv_w, ky1 = 6.2831853f * 0.95f * ctx->inv_h;
    float kx2 = 6.2831853f * 2.60f * ctx->inv_w, ky2 = 6.2831853f * -1.45f * ctx->inv_h;
    float cd1 = cosf(kx1 * 16.0f), sd1 = sinf(kx1 * 16.0f);
    float cd2 = cosf(kx2 * 16.0f), sd2 = sinf(kx2 * 16.0f);
    float inv_split = (ctx->split_hi > ctx->split_lo) ? (1.0f / (ctx->split_hi - ctx->split_lo)) : 0.0f;
    float lens_kx = ctx->lens_inv_r * 0.46f;
    float lens_gain = ctx->has_lens ? 42.0f : 0.0f;
    float pool_gain = ctx->has_play ? (58.0f * ctx->play_boost) : 0.0f;
    float dc_r = ctx->cool.r - ctx->warm.r, dc_g = ctx->cool.g - ctx->warm.g, dc_b = ctx->cool.b - ctx->warm.b;

    for (int y = 0; y < h; ++y) {
        float fy = (float)y + 0.5f;
        float v = fy * ctx->inv_h;
        float dy_h = (fy - ctx->wave_y) * ctx->inv_h;
        float horizon = 1.0f / (1.0f + dy_h * dy_h * 18.0f);
        float vig_y = (v - 0.48f) * 2.0f;
        float vig_y_term = vig_y * vig_y * 0.55f;
        float base_r = 3.5f + 5.0f * horizon, base_g = 6.5f + 9.5f * horizon, base_b = 11.5f + 15.5f * horizon;
        float silk_v = 0.45f + 0.55f * (1.0f - fabsf(v - 0.45f));
        float floor_dy = (fy - ctx->floor_y) * ctx->inv_h;
        float band = 1.0f / (1.0f + floor_dy * floor_dy * 30.0f);
        float band_glow = band > 0.02f ? (band * band * 36.0f) : 0.0f;
        float ldy = (fy - ctx->lens_floor_y) * ctx->lens_inv_r * 1.12f, ldy2 = ldy * ldy;
        float pdy = (fy - ctx->play_cy) * ctx->play_inv_ry, pdy2 = pdy * pdy;
        float dim = 1.0f;
        if (ctx->has_footer && fy >= ctx->footer_y) {
            dim = 1.0f - 0.38f * gw_clampf((fy - ctx->footer_y) * ctx->inv_h * 14.0f, 0.0f, 1.0f);
        }

        float ph1 = ky1 * fy + ctx->ambient * 0.35f, ph2 = ky2 * fy - ctx->ambient * 0.25f;
        float c1 = cosf(ph1 + kx1 * 0.5f), s1 = sinf(ph1 + kx1 * 0.5f);
        float c2 = cosf(ph2 + kx2 * 0.5f), s2 = sinf(ph2 + kx2 * 0.5f);
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;

        for (int x = 0; x < w;) {
            int rem = w - x;
            int n_full = rem / GW_BG_STEP;
            if (n_full > GW_BG_CHUNK) {
                n_full = GW_BG_CHUNK;
            }
            int tail = (n_full < GW_BG_CHUNK) ? (rem - n_full * GW_BG_STEP) : 0;
            int n_pts = n_full + (tail > 0 ? 1 : 0) + 1;
            float gx[GW_BG_CHUNK + 2], s1_a[GW_BG_CHUNK + 2], s2_a[GW_BG_CHUNK + 2];
            int32_t rq[GW_BG_CHUNK + 2], gq[GW_BG_CHUNK + 2], bq[GW_BG_CHUNK + 2];

            gx[0] = (float)x + 0.5f;
            s1_a[0] = s1;
            s2_a[0] = s2;
            for (int i = 1; i <= n_full; ++i) {
                float nc1 = c1 * cd1 - s1 * sd1, ns1 = s1 * cd1 + c1 * sd1;
                float nc2 = c2 * cd2 - s2 * sd2, ns2 = s2 * cd2 + c2 * sd2;
                c1 = nc1;
                s1 = ns1;
                c2 = nc2;
                s2 = ns2;
                gx[i] = (float)(x + i * GW_BG_STEP) + 0.5f;
                s1_a[i] = s1;
                s2_a[i] = s2;
            }
            if (tail > 0) {
                float fx_end = (float)(x + n_full * GW_BG_STEP + tail) + 0.5f;
                gx[n_pts - 1] = fx_end;
                s1_a[n_pts - 1] = sinf(ph1 + kx1 * fx_end);
                s2_a[n_pts - 1] = sinf(ph2 + kx2 * fx_end);
            }
            for (int i = 0; i < n_pts; ++i) {
                float fx = gx[i];
                float vig_x = (fx * ctx->inv_w - 0.5f) * 2.0f;
                float vig = gw_clampf(1.0f - 0.28f * (vig_x * vig_x * 0.65f + vig_y_term), 0.55f, 1.0f);
                float silk = 0.5f + 0.30f * s1_a[i] + 0.20f * s2_a[i];
                float silk_ridge = silk * silk * silk_v;
                float ts = gw_clampf((fx - ctx->split_lo) * inv_split, 0.0f, 1.0f);
                float t_cool = ts * ts * (3.0f - 2.0f * ts);
                float glow = band_glow * (0.78f + 0.22f * s2_a[i]);
                float ldx = (fx - ctx->lens_x) * lens_kx;
                float lg = 1.0f / (1.0f + (ldx * ldx + ldy2) * 2.2f);
                float lval = lg * lg * lens_gain;
                float pdx = (fx - ctx->play_cx) * ctx->play_inv_rx;
                float pg = 1.0f / (1.0f + (pdx * pdx + pdy2) * 2.1f);
                float pool = pg * pg * pool_gain;
                rq[i] = gw_to_q16((base_r * vig + 4.5f * silk_ridge + (ctx->warm.r + dc_r * t_cool) * glow +
                                   ctx->warm.r * lval + pool) *
                                  dim);
                gq[i] = gw_to_q16((base_g * vig + 8.5f * silk_ridge + (ctx->warm.g + dc_g * t_cool) * glow +
                                   ctx->warm.g * lval + 0.46f * pool) *
                                  dim);
                bq[i] = gw_to_q16((base_b * vig + 14.0f * silk_ridge + (ctx->warm.b + dc_b * t_cool) * glow +
                                   ctx->warm.b * lval + 0.06f * pool) *
                                  dim);
            }
            gw_bg_emit_chunk(row, x, y, n_full, tail, rq, gq, bq);
            x += n_full * GW_BG_STEP + tail;
        }
    }
}

typedef struct gw_bg_sleeve_ctx {
    float inv_w;
    float inv_h;
    float art_cx;
    float art_cy;
    float art_inv_r;
    float footer_y;
    bool has_footer;
    gw_rgb accent;
} gw_bg_sleeve_ctx;

static void gw_draw_bg_sleeve(int w, int h, const gw_bg_sleeve_ctx *ctx, uint8_t *out) {
    for (int y = 0; y < h; ++y) {
        float fy = (float)y + 0.5f, v = fy * ctx->inv_h;
        float vig_y = (v - 0.45f) * 2.0f, vig_y_term = vig_y * vig_y * 0.65f;
        float base_r = 13.0f + 5.0f * (1.0f - v), base_g = 11.0f + 3.5f * (1.0f - v),
              base_b = 11.5f + 2.5f * (1.0f - v);
        float dy = (fy - ctx->art_cy) * ctx->art_inv_r, dy2 = dy * dy;
        float dim = 1.0f;
        if (ctx->has_footer && fy >= ctx->footer_y) {
            dim = 1.0f - 0.25f * gw_clampf((fy - ctx->footer_y) * ctx->inv_h * 12.0f, 0.0f, 1.0f);
        }
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = 0; x < w;) {
            int rem = w - x;
            int n_full = rem / GW_BG_STEP;
            if (n_full > GW_BG_CHUNK) {
                n_full = GW_BG_CHUNK;
            }
            int tail = (n_full < GW_BG_CHUNK) ? (rem - n_full * GW_BG_STEP) : 0;
            int n_pts = n_full + (tail > 0 ? 1 : 0) + 1;
            int32_t rq[GW_BG_CHUNK + 2], gq[GW_BG_CHUNK + 2], bq[GW_BG_CHUNK + 2];
            for (int i = 0; i < n_pts; ++i) {
                int xi = (i <= n_full) ? (x + i * GW_BG_STEP) : (x + n_full * GW_BG_STEP + tail);
                float fx = (float)xi + 0.5f;
                float vig_x = (fx * ctx->inv_w - 0.5f) * 2.0f;
                float vig = gw_clampf(1.0f - 0.34f * (vig_x * vig_x * 0.70f + vig_y_term), 0.48f, 1.0f);
                float dx = (fx - ctx->art_cx) * ctx->art_inv_r;
                float halo = 1.0f / (1.0f + (dx * dx + dy2) * 1.65f);
                float glow = 112.f * halo;
                rq[i] = gw_to_q16((base_r * vig + ctx->accent.r * glow) * dim);
                gq[i] = gw_to_q16((base_g * vig + ctx->accent.g * glow) * dim);
                bq[i] = gw_to_q16((base_b * vig + ctx->accent.b * glow) * dim);
            }
            gw_bg_emit_chunk(row, x, y, n_full, tail, rq, gq, bq);
            x += n_full * GW_BG_STEP + tail;
        }
    }
}

static void gw_draw_footer_line(int w, int h, gw_rect footer, bool sleeve, uint8_t *out) {
    if (!gw_rect_valid(footer)) {
        return;
    }
    if (footer.y < 0.0f || footer.y >= (float)h) {
        return;
    }
    int y = (int)footer.y;
    if (y < 0 || y >= h) {
        return;
    }
    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(footer.x, (float)y, footer.x + footer.w, (float)(y + 1), w, h, &ix0, &iy0, &ix1, &iy1);
    if (ix0 >= ix1 || iy0 >= iy1) {
        return;
    }
    float inv_fw = 1.0f / fmaxf(footer.w, 1.0f);
    uint8_t *row = out + (size_t)y * (size_t)w * 4u;
    float lr = sleeve ? 220.0f : 195.0f;
    float lg = sleeve ? 205.0f : 220.0f;
    float lb = sleeve ? 190.0f : 235.0f;
    for (int x = ix0; x < ix1; ++x) {
        float u = ((float)x + 0.5f - footer.x) * inv_fw;
        float edge = gw_smoothstep(0.0f, 0.06f, u) * (1.0f - gw_smoothstep(0.94f, 1.0f, u));
        gw_blend_px(row + (size_t)x * 4u, lr, lg, lb, 0.16f * edge);
    }
}

typedef struct gw_fin_col {
    float br_r, br_g, br_b, er_r, er_g, er_b;
} gw_fin_col;

typedef struct gw_fin_prep {
    float cy, inv_ry, rx, fx, lean;
    int iy0, iy1, ix_min, ix_max, col_idx;
} gw_fin_prep;

/* Three glass fin ribbons rendered back-to-front (layer 2 -> 1 -> 0) in horizontal planar-float scanline tiles. */
static void gw_draw_fins(int w, int h, const gw_uniforms *u, float split_x, gw_rgb accent, float accent_power,
                         uint8_t *out) {
    enum { GW_FIN_TILE = 512 };
    float fw = (float)w;
    float pitch = fw / (float)GW_FINS;
    float trans_w = gw_maxf(0.14f * fw, 24.0f);
    float split_lo = split_x - 0.55f * trans_w;
    float split_hi = split_x + 0.45f * trans_w;

    static const float layer_opacity[GW_LAYERS] = {0.95f, 0.72f, 0.48f};
    static const float layer_bright[GW_LAYERS] = {1.00f, 0.84f, 0.64f};

    gw_rgb warm_body = {1.00f, 0.50f, 0.12f};
    gw_rgb warm_edge = {1.00f, 0.87f, 0.58f};
    if (accent_power > 0.01f) {
        warm_body = gw_rgb_lerp(warm_body, accent, 0.25f * accent_power);
    }
    gw_rgb mid_body = {0.94f, 0.92f, 0.80f};
    gw_rgb mid_edge = {1.00f, 0.99f, 0.94f};
    gw_rgb cool_body = {0.14f, 0.76f, 0.95f};
    gw_rgb cool_edge = {0.76f, 0.96f, 1.00f};

    gw_fin_col cols[GW_FINS];
    for (int j = 0; j < GW_FINS; ++j) {
        float t_col = gw_smoothstep(split_lo, split_hi, ((float)j + 0.5f) * pitch);
        bool lo = t_col < 0.45f;
        float k = lo ? (t_col * (1.0f / 0.45f)) : ((t_col - 0.45f) * (1.0f / 0.55f));
        gw_rgb cb = gw_rgb_lerp(lo ? warm_body : mid_body, lo ? mid_body : cool_body, k);
        gw_rgb ce = gw_rgb_lerp(lo ? warm_edge : mid_edge, lo ? mid_edge : cool_edge, k);
        cols[j] = (gw_fin_col){cb.r * 255.0f,          cb.g * 255.0f,          cb.b * 255.0f,
                               (ce.r - cb.r) * 255.0f, (ce.g - cb.g) * 255.0f, (ce.b - cb.b) * 255.0f};
    }

    gw_fin_prep prep[GW_LAYERS][GW_FINS];
    int n_fins[GW_LAYERS] = {0};
    for (int layer = 0; layer < GW_LAYERS; ++layer) {
        int cnt = 0;
        for (int j = 0; j < GW_FINS; ++j) {
            float cy = u->fins[layer][j][0], ry = u->fins[layer][j][1];
            float rx = u->fins[layer][j][2], lean = u->fins[layer][j][3];
            if (!isfinite(cy) || !isfinite(ry) || !isfinite(rx) || !isfinite(lean) || ry <= 0.25f || rx <= 0.10f) {
                continue;
            }
            ry = gw_clampf(ry, 0.25f, (float)h * 2.0f);
            rx = gw_clampf(rx, 0.10f, fw * 0.5f);
            lean = gw_clampf(lean, -4.0f, 4.0f);
            float fx = ((float)j + 0.5f) * pitch;
            float max_shift = fabsf(lean) * ry + rx + 2.0f;
            if (fx + max_shift < 0.0f || fx - max_shift >= fw) {
                continue;
            }
            int ix_min, iy0, ix_max, iy1;
            gw_clip_bounds(fx - max_shift, cy - ry, fx + max_shift, cy + ry, w, h, &ix_min, &iy0, &ix_max, &iy1);
            if (iy0 < iy1 && ix_min < ix_max) {
                prep[layer][cnt++] = (gw_fin_prep){cy, 1.0f / ry, rx, fx, lean, iy0, iy1, ix_min, ix_max, j};
            }
        }
        n_fins[layer] = cnt;
    }

    for (int tx0 = 0; tx0 < w; tx0 += GW_FIN_TILE) {
        int tx1 = tx0 + GW_FIN_TILE < w ? tx0 + GW_FIN_TILE : w;
        int tw = tx1 - tx0;
        int t_idx[GW_LAYERS][GW_FINS];
        int t_cnt[GW_LAYERS] = {0};
        int ty0 = h, ty1 = 0;
        for (int layer = 0; layer < GW_LAYERS; ++layer) {
            int m = 0;
            for (int k = 0; k < n_fins[layer]; ++k) {
                const gw_fin_prep *g = &prep[layer][k];
                if (g->ix_max <= tx0 || g->ix_min >= tx1) {
                    continue;
                }
                t_idx[layer][m++] = k;
                if (g->iy0 < ty0) {
                    ty0 = g->iy0;
                }
                if (g->iy1 > ty1) {
                    ty1 = g->iy1;
                }
            }
            t_cnt[layer] = m;
        }
        for (int y = ty0; y < ty1; ++y) {
            float fy = (float)y + 0.5f;
            uint8_t *row = out + (size_t)y * (size_t)w * 4u;
            float rr[GW_FIN_TILE], rg[GW_FIN_TILE], rb[GW_FIN_TILE];
            bool unpacked = false;

            for (int layer = GW_LAYERS - 1; layer >= 0; --layer) {
                float l_op = layer_opacity[layer], l_br = layer_bright[layer];
                for (int m = 0; m < t_cnt[layer]; ++m) {
                    const gw_fin_prep *g = &prep[layer][t_idx[layer][m]];
                    if (y < g->iy0 || y >= g->iy1) {
                        continue;
                    }
                    float dy = fy - g->cy, ny = dy * g->inv_ry, ny2 = ny * ny;
                    if (ny2 >= 1.0f) {
                        continue;
                    }
                    float vy = sqrtf(1.0f - ny2);
                    float hw = g->rx * (0.28f + 0.72f * vy);
                    float xc = g->fx + dy * g->lean;
                    float fx0 = xc - hw, fx1 = xc + hw;
                    if (fx1 <= (float)tx0 || fx0 >= (float)tx1) {
                        continue;
                    }
                    int ix0 = fx0 <= (float)tx0 ? tx0 : (int)fx0;
                    int ix1 = fx1 >= (float)tx1 ? tx1 : (int)fx1 + 1;
                    if (ix1 > tx1) {
                        ix1 = tx1;
                    }
                    if (!unpacked) {
                        const uint8_t *src = row + (size_t)tx0 * 4u;
                        for (int i = 0; i < tw; ++i) {
                            rr[i] = (float)src[i * 4 + 0];
                            rg[i] = (float)src[i * 4 + 1];
                            rb[i] = (float)src[i * 4 + 2];
                        }
                        unpacked = true;
                    }
                    float tip = 1.0f - vy, crest = 0.42f * tip * tip, base_lum = 0.32f + crest;
                    float inv_hw = 1.0f / (hw > 0.5f ? hw : 0.5f), hw_p = hw + 0.5f;
                    const gw_fin_col *c = &cols[g->col_idx];
                    float br_r = c->br_r, br_g = c->br_g, br_b = c->br_b;
                    float er_r = c->er_r, er_g = c->er_g, er_b = c->er_b;
                    int n = ix1 - ix0;
                    float dx0 = ((float)ix0 + 0.5f) - xc;
                    float *pr = rr + (ix0 - tx0), *pg = rg + (ix0 - tx0), *pb = rb + (ix0 - tx0);
                    for (int i = 0; i < n; ++i) {
                        float dx = dx0 + (float)i, adx = fabsf(dx);
                        float cov = gw_minf(gw_maxf(hw_p - adx, 0.0f), 1.0f);
                        float u_edge = gw_minf(adx * inv_hw, 1.0f), rim = u_edge * u_edge;
                        float side_c = dx < 0.0f ? 0.34f : 0.10f;
                        float spec_mix = gw_minf((0.50f + side_c) * rim + crest, 1.0f);
                        float lum = (base_lum + (0.62f + side_c) * rim) * l_br;
                        float alpha = cov * l_op * (0.44f + 0.56f * rim);
                        float trans = 1.0f - alpha * 0.36f, w_add = alpha * lum;
                        pr[i] = gw_minf(pr[i] * trans + (br_r + er_r * spec_mix) * w_add, 255.0f);
                        pg[i] = gw_minf(pg[i] * trans + (br_g + er_g * spec_mix) * w_add, 255.0f);
                        pb[i] = gw_minf(pb[i] * trans + (br_b + er_b * spec_mix) * w_add, 255.0f);
                    }
                }
            }
            if (unpacked) {
                uint8_t *dst = row + (size_t)tx0 * 4u;
                for (int i = 0; i < tw; ++i) {
                    uint32_t pk =
                        gw_pack_rgba((uint32_t)(rr[i] + 0.5f), (uint32_t)(rg[i] + 0.5f), (uint32_t)(rb[i] + 0.5f));
                    memcpy(dst + (size_t)i * 4u, &pk, sizeof(pk));
                }
            }
        }
    }
}

/* Shade one pixel of the spherical seek lens, reading refracted source strictly from untouched region. */
static inline void gw_shade_lens_px(int x, int y, int w, float lx, float ly, float lr, float inv_lr, float boost,
                                    int min_sx, int max_sx, int min_sy, int max_sy, uint8_t *out) {
    float dx = ((float)x + 0.5f) - lx;
    float dy = ((float)y + 0.5f) - ly;
    float d2 = dx * dx + dy * dy;
    float r_pad = lr + 1.0f;
    if (d2 >= r_pad * r_pad) {
        return;
    }

    float cov = 1.0f;
    float r_in = gw_maxf(lr - 0.5f, 0.0f);
    float r2;
    if (d2 <= r_in * r_in) {
        r2 = d2 * (inv_lr * inv_lr);
    } else {
        float d = sqrtf(d2);
        cov = gw_clampf(lr + 0.5f - d, 0.0f, 1.0f);
        if (cov <= 0.0f) {
            return;
        }
        r2 = gw_minf(d2 * (inv_lr * inv_lr), 1.0f);
    }
    /* Smooth ~1.67x optical magnification at center tapering to 1.0 at rim */
    float mag = 0.60f + 0.40f * r2;
    float sx = gw_clampf(lx + dx * mag - 0.5f, (float)min_sx, (float)max_sx);
    float sy = gw_clampf(ly + dy * mag - 0.5f, (float)min_sy, (float)max_sy);

    int sx0 = (int)sx;
    int sy0 = (int)sy;
    int sx1 = sx0 + 1 <= max_sx ? sx0 + 1 : max_sx;
    int sy1 = sy0 + 1 <= max_sy ? sy0 + 1 : max_sy;
    float fx = sx - (float)sx0;
    float fy = sy - (float)sy0;

    const uint8_t *p00 = out + ((size_t)sy0 * (size_t)w + (size_t)sx0) * 4u;
    const uint8_t *p10 = out + ((size_t)sy0 * (size_t)w + (size_t)sx1) * 4u;
    const uint8_t *p01 = out + ((size_t)sy1 * (size_t)w + (size_t)sx0) * 4u;
    const uint8_t *p11 = out + ((size_t)sy1 * (size_t)w + (size_t)sx1) * 4u;

    float w00 = (1.0f - fx) * (1.0f - fy);
    float w10 = fx * (1.0f - fy);
    float w01 = (1.0f - fx) * fy;
    float w11 = fx * fy;

    float rr = (float)p00[0] * w00 + (float)p10[0] * w10 + (float)p01[0] * w01 + (float)p11[0] * w11;
    float rg = (float)p00[1] * w00 + (float)p10[1] * w10 + (float)p01[1] * w01 + (float)p11[1] * w11;
    float rb = (float)p00[2] * w00 + (float)p10[2] * w10 + (float)p01[2] * w01 + (float)p11[2] * w11;

    /* Spherical surface normal for crystal Fresnel rim and top-left specular crescent */
    float nx = dx * inv_lr;
    float ny = dy * inv_lr;
    float nz = sqrtf(gw_maxf(0.0f, 1.0f - r2));
    float fres = 1.0f - nz;
    float rim = fres * fres * fres;

    /* Warm left / cool right crystal rim tint */
    float side = gw_clampf(0.5f + 0.5f * nx, 0.0f, 1.0f);
    float rim_r = gw_lerpf(255.0f, 200.0f, side);
    float rim_g = gw_lerpf(210.0f, 240.0f, side);
    float rim_b = gw_lerpf(140.0f, 255.0f, side);

    float glass_tint = 1.06f - 0.14f * (fres * fres) + 0.08f * boost;
    rr *= glass_tint;
    rg *= glass_tint;
    rb *= glass_tint;

    float rim_w = 0.62f * rim + 0.14f * boost * fres * fres;
    rr += rim_r * rim_w;
    rg += rim_g * rim_w;
    rb += rim_b * rim_w;

    float spec_dot = gw_maxf(0.0f, -0.40f * nx - 0.68f * ny + 0.61f * nz);
    float spec2 = spec_dot * spec_dot;
    float spec4 = spec2 * spec2;
    float spec16 = spec4 * spec4 * spec4 * spec4;
    float spec = (0.55f * spec16 + 0.10f * spec4) * (1.0f + 0.25f * boost);
    rr += 255.0f * spec;
    rg += 248.0f * spec;
    rb += 235.0f * spec;

    if (ny > 0.45f) {
        float bot = (ny - 0.45f) * fres;
        rr += 255.0f * bot * 0.45f;
        rg += 190.0f * bot * 0.45f;
        rb += 110.0f * bot * 0.45f;
    }

    uint8_t *dst = out + ((size_t)y * (size_t)w + (size_t)x) * 4u;
    gw_blend_px(dst, rr, rg, rb, cov);
}

static void gw_draw_lens_and_beam(int w, int h, float lx, float ly, float lr, bool seeking, gw_rect track_box,
                                  float scale, uint8_t *out) {
    if (!isfinite(lx) || !isfinite(ly) || !isfinite(lr) || lr <= 0.5f) {
        return;
    }
    lr = gw_clampf(lr, 0.5f, (float)(w > h ? w : h) * 1.5f);
    float boost = seeking ? 0.55f : 0.0f;

    /* Soft outer halo around the crystal seek sphere */
    float outer_r = lr * 1.24f;
    float lr2 = lr * lr;
    float outer_r2 = outer_r * outer_r;
    int ox0, oy0, ox1, oy1;
    gw_clip_bounds(lx - outer_r, ly - outer_r, lx + outer_r, ly + outer_r, w, h, &ox0, &oy0, &ox1, &oy1);
    float inv_lr = 1.0f / lr;
    float inv_ring = 1.0f / (outer_r - lr);
    for (int y = oy0; y < oy1; ++y) {
        float dy = ((float)y + 0.5f) - ly;
        float dy2 = dy * dy;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = ox0; x < ox1; ++x) {
            float dx = ((float)x + 0.5f) - lx;
            float d2 = dx * dx + dy2;
            if (d2 <= lr2 || d2 >= outer_r2) {
                continue;
            }
            float t = (sqrtf(d2) - lr) * inv_ring;
            float g = (1.0f - t) * (1.0f - t) * (0.20f + 0.16f * boost);
            float side = gw_clampf(0.5f + 0.5f * dx * inv_lr, 0.0f, 1.0f);
            float hr = gw_lerpf(255.0f, 120.0f, side) * g;
            float hg = gw_lerpf(165.0f, 220.0f, side) * g;
            float hb = gw_lerpf(60.0f, 255.0f, side) * g;
            gw_add_px(row + (size_t)x * 4u, hr, hg, hb);
        }
    }

    /* Four-quadrant outside-in magnification pass (zero allocation, no read-after-write hazard) */
    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(lx - lr - 1.0f, ly - lr - 1.0f, lx + lr + 1.0f, ly + lr + 1.0f, w, h, &ix0, &iy0, &ix1, &iy1);
    if (ix0 < ix1 && iy0 < iy1) {
        int cx_s = (int)floorf(gw_clampf(lx - 0.5f, (float)(ix0 - 1), (float)(ix1 - 1)));
        int cy_s = (int)floorf(gw_clampf(ly - 0.5f, (float)(iy0 - 1), (float)(iy1 - 1)));

        for (int y = iy0; y <= cy_s; ++y) {
            for (int x = ix0; x <= cx_s; ++x) {
                gw_shade_lens_px(x, y, w, lx, ly, lr, inv_lr, boost, x, cx_s, y, cy_s, out);
            }
        }
        for (int y = iy0; y <= cy_s; ++y) {
            for (int x = ix1 - 1; x >= cx_s + 1; --x) {
                gw_shade_lens_px(x, y, w, lx, ly, lr, inv_lr, boost, cx_s + 1, x, y, cy_s, out);
            }
        }
        for (int y = iy1 - 1; y >= cy_s + 1; --y) {
            for (int x = ix0; x <= cx_s; ++x) {
                gw_shade_lens_px(x, y, w, lx, ly, lr, inv_lr, boost, x, cx_s, cy_s + 1, y, out);
            }
        }
        for (int y = iy1 - 1; y >= cy_s + 1; --y) {
            for (int x = ix1 - 1; x >= cx_s + 1; --x) {
                gw_shade_lens_px(x, y, w, lx, ly, lr, inv_lr, boost, cx_s + 1, x, cy_s + 1, y, out);
            }
        }
    }

    /* Vertical luminous playhead highlight line through lens down to track center Y */
    float y_top = ly - lr * 0.96f;
    float y_bot = ly + lr * 1.25f;
    if (gw_rect_valid(track_box)) {
        float tcy = track_box.y + 0.5f * track_box.h;
        if (tcy > y_top) {
            y_bot = tcy;
        }
    }
    if (y_bot <= y_top) {
        return;
    }

    float glow_hw = gw_clampf(6.0f * scale, 2.5f, 12.0f) * (1.0f + 0.25f * boost);
    float core_hw = gw_clampf(1.35f * scale, 0.75f, 2.8f);
    int bx0, by0, bx1, by1;
    gw_clip_bounds(lx - glow_hw - 1.0f, y_top - 2.0f, lx + glow_hw + 1.0f, y_bot + glow_hw, w, h, &bx0, &by0, &bx1,
                   &by1);
    float inv_glow = 1.0f / glow_hw;
    float span_y = fmaxf(y_bot - y_top, 1.0f);

    for (int y = by0; y < by1; ++y) {
        float fy = (float)y + 0.5f;
        float end_fade = 1.0f;
        if (fy < y_top) {
            end_fade = gw_clampf(1.0f - (y_top - fy) * 0.5f, 0.0f, 1.0f);
        } else if (fy > y_bot) {
            end_fade = gw_clampf(1.0f - (fy - y_bot) * inv_glow, 0.0f, 1.0f);
        }
        float v_t = gw_clampf((fy - y_top) / span_y, 0.0f, 1.0f);
        float tip_boost = gw_smoothstep(0.0f, 0.08f, v_t);
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = bx0; x < bx1; ++x) {
            float adx = fabsf(((float)x + 0.5f) - lx);
            if (adx >= glow_hw) {
                continue;
            }
            float g = 1.0f - adx * inv_glow;
            float halo = g * g * g * end_fade * tip_boost * (0.68f + 0.25f * boost);
            float core = gw_clampf(core_hw + 0.5f - adx, 0.0f, 1.0f) * end_fade * tip_boost;
            float cr = 255.0f * (0.85f * halo + 0.95f * core);
            float cg = 225.0f * (0.52f * halo + 0.92f * core);
            float cb = 165.0f * (0.16f * halo + 0.85f * core);
            gw_add_px(row + (size_t)x * 4u, cr, cg, cb);
        }
    }
}

static void gw_draw_track(int w, int h, gw_rect box, float pos, float scale, bool sleeve, gw_rgb accent,
                          float accent_power, uint8_t *out) {
    if (!gw_rect_valid(box)) {
        return;
    }
    float tcy = box.y + 0.5f * box.h;
    float split_x = box.x + box.w * pos;

    gw_rgb warm = sleeve ? gw_rgb_lerp((gw_rgb){0.94f, 0.78f, 0.56f}, accent, 0.35f * accent_power)
                         : (gw_rgb){1.00f, 0.68f, 0.24f};
    gw_rgb cool = sleeve ? (gw_rgb){0.42f, 0.39f, 0.38f} : (gw_rgb){0.36f, 0.58f, 0.68f};

    /* Subtle timeline tick marks in GW_GLASS */
    if (!sleeve && box.w >= 24.0f && box.h >= 6.0f) {
        float pitch = gw_clampf(14.0f * scale, 6.0f, 24.0f);
        float fn_ticks = box.w / pitch;
        int n_ticks = fn_ticks > 256.0f ? 256 : (int)fn_ticks;
        if (n_ticks == 256) {
            pitch = box.w / 256.0f;
        }
        float minor_hh = gw_clampf(2.4f * scale, 1.0f, fminf(4.5f, 0.30f * box.h));
        float major_hh = gw_clampf(5.0f * scale, 2.0f, fminf(8.0f, 0.45f * box.h));
        for (int i = 0; i <= n_ticks; ++i) {
            float tx = box.x + (float)i * pitch;
            if (tx < -1.0f || tx > (float)w + 1.0f) {
                continue;
            }
            int ix = (int)lroundf(tx - 0.5f);
            if (ix < 0 || ix >= w) {
                continue;
            }
            bool major = (i % 5) == 0;
            float hh = major ? major_hh : minor_hh;
            int iy0, iy1, d0, d1;
            gw_clip_bounds(0.0f, tcy - hh, 1.0f, tcy + hh, w, h, &d0, &iy0, &d1, &iy1);
            bool played = tx <= split_x;
            gw_rgb tc = played ? warm : cool;
            float ta = major ? (played ? 0.55f : 0.38f) : (played ? 0.30f : 0.20f);
            for (int y = iy0; y < iy1; ++y) {
                gw_blend_px(out + ((size_t)y * (size_t)w + (size_t)ix) * 4u, tc.r * 255.0f, tc.g * 255.0f,
                            tc.b * 255.0f, ta);
            }
        }
    }

    /* Main horizontal track rail */
    float rail_hh = sleeve ? gw_clampf(1.1f * scale, 0.65f, 2.2f) : gw_clampf(1.4f * scale, 0.75f, 3.0f);
    float glow_hh = sleeve ? rail_hh + 1.5f : rail_hh + gw_clampf(3.0f * scale, 1.5f, 6.0f);

    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(box.x, tcy - glow_hh - 1.0f, box.x + box.w, tcy + glow_hh + 1.0f, w, h, &ix0, &iy0, &ix1, &iy1);
    for (int y = iy0; y < iy1; ++y) {
        float ady = fabsf(((float)y + 0.5f) - tcy);
        float core_cov = gw_clampf(rail_hh + 0.5f - ady, 0.0f, 1.0f);
        float glow_t = gw_clampf(1.0f - ady / fmaxf(glow_hh, 1.0f), 0.0f, 1.0f);
        float glow_w = glow_t * glow_t * (sleeve ? 0.14f : 0.32f);
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = ix0; x < ix1; ++x) {
            float fx = (float)x + 0.5f;
            bool played = fx <= split_x;
            uint8_t *p = row + (size_t)x * 4u;
            if (played && glow_w > 0.0f) {
                gw_add_px(p, warm.r * 255.0f * glow_w, warm.g * 255.0f * glow_w, warm.b * 255.0f * glow_w);
            }
            if (core_cov > 0.0f) {
                gw_rgb c = played ? warm : cool;
                float a = core_cov * (played ? 0.94f : (sleeve ? 0.50f : 0.58f));
                gw_blend_px(p, c.r * 255.0f, c.g * 255.0f, c.b * 255.0f, a);
            }
        }
    }

    /* Cursor pip at split_x */
    float cur_r = sleeve ? gw_clampf(4.2f * scale, 2.0f, 8.0f) : gw_clampf(3.8f * scale, 1.8f, 7.5f);
    float halo_r = cur_r * 2.2f;
    int cx0, cy0, cx1, cy1;
    gw_clip_bounds(split_x - halo_r, tcy - halo_r, split_x + halo_r, tcy + halo_r, w, h, &cx0, &cy0, &cx1, &cy1);
    for (int y = cy0; y < cy1; ++y) {
        float dy = ((float)y + 0.5f) - tcy;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = cx0; x < cx1; ++x) {
            float dx = ((float)x + 0.5f) - split_x;
            float d = sqrtf(dx * dx + dy * dy);
            if (d >= halo_r) {
                continue;
            }
            uint8_t *p = row + (size_t)x * 4u;
            float ht = 1.0f - d / halo_r;
            float hw = ht * ht * (sleeve ? 0.35f : 0.65f);
            gw_add_px(p, warm.r * 255.0f * hw, warm.g * 255.0f * hw, warm.b * 255.0f * hw);
            float dot = gw_clampf(cur_r + 0.5f - d, 0.0f, 1.0f);
            if (dot > 0.0f) {
                gw_blend_px(p, 255.0f, sleeve ? 242.0f : 235.0f, sleeve ? 224.0f : 195.0f, dot);
            }
        }
    }
}

/* Polished golden-amber glass play orb inside GW_PLAY_BOX (black play/pause glyph is on overlay). */
static void gw_draw_play_orb(int w, int h, gw_rect box, bool playing, bool pressed, bool sleeve, bool enabled,
                             uint8_t *out) {
    if (!gw_rect_valid(box)) {
        return;
    }
    float cx = box.x + 0.5f * box.w;
    float cy = box.y + 0.5f * box.h;
    float r = 0.5f * fminf(box.w, box.h);
    if (r <= 0.5f) {
        return;
    }

    float inv_r = 1.0f / r;
    float halo_r = r * (sleeve ? 1.32f : 1.50f);
    float halo_r2 = halo_r * halo_r;
    float inv_halo = 1.0f / fmaxf(halo_r - r, 1.0f);
    float energy = 1.0f + (playing ? 0.08f : 0.0f) + (pressed ? 0.14f : 0.0f);

    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(cx - halo_r, cy - halo_r, cx + halo_r, cy + halo_r, w, h, &ix0, &iy0, &ix1, &iy1);

    for (int y = iy0; y < iy1; ++y) {
        float dy = ((float)y + 0.5f) - cy;
        float dy2 = dy * dy;
        float ny = dy * inv_r;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;

        for (int x = ix0; x < ix1; ++x) {
            float dx = ((float)x + 0.5f) - cx;
            float d2 = dx * dx + dy2;
            if (d2 >= halo_r2) {
                continue;
            }
            float d = sqrtf(d2);
            uint8_t *p = row + (size_t)x * 4u;

            if (enabled && d > r - 0.5f) {
                float ht = gw_clampf(1.0f - (d - r) * inv_halo, 0.0f, 1.0f);
                float glow = ht * ht * ht * (sleeve ? 0.30f : 0.52f) * energy;
                gw_add_px(p, 255.0f * glow, (sleeve ? 233.f : 132.f) * glow, (sleeve ? 212.f : 18.f) * glow);
            }

            float cov = gw_clampf(r + 0.5f - d, 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }

            if (!enabled) {
                gw_blend_px(p, 72.f, 73.f, 77.f, cov);
                continue;
            }
            if (sleeve) {
                float light = (pressed ? .84f : .94f) + .035f * ny;
                gw_blend_px(p, 255.f * light, 242.f * light, 224.f * light, cov);
                continue;
            }

            float nx = dx * inv_r;
            float rr = nx * nx + ny * ny;
            float nz = sqrtf(gw_maxf(0.0f, 1.0f - gw_minf(rr, 1.0f)));
            float fres = 1.0f - nz;

            /* Rich fiery amber glass interior with bright gold core for crisp black glyph legibility */
            float core_dx = nx * 0.92f;
            float core_dy = ny - 0.16f;
            float core_g = 1.0f / (1.0f + (core_dx * core_dx + core_dy * core_dy) * 2.4f);
            float depth_ring = gw_smoothstep(0.46f, 0.80f, rr) * (1.0f - gw_smoothstep(0.84f, 0.98f, rr));

            float cr = (202.0f + 54.0f * core_g - 68.0f * depth_ring) * energy;
            float cg = (94.0f + 86.0f * core_g - 56.0f * depth_ring) * energy;
            float cb = (12.0f + 40.0f * core_g - 10.0f * depth_ring) * energy;

            /* Bright internal caustic crescent near bottom of orb */
            float bot_dy = ny - 0.62f;
            float bot_c = 1.0f / (1.0f + (nx * nx * 2.6f + bot_dy * bot_dy * 14.0f));
            cr += 76.0f * bot_c;
            cg += 64.0f * bot_c;
            cb += 22.0f * bot_c;

            /* Incandescent Fresnel glass rim */
            float rim = fres * fres * fres;
            cr += 185.0f * rim;
            cg += 145.0f * rim;
            cb += 86.0f * rim;

            /* Sharp glossy top-left specular arc */
            float sd = gw_maxf(0.0f, -0.34f * nx - 0.68f * ny + 0.65f * nz);
            float sd2 = sd * sd;
            float sd4 = sd2 * sd2;
            float spec = sd4 * sd4 * sd4 * 0.95f + sd4 * 0.14f;
            cr += 255.0f * spec;
            cg += 234.0f * spec;
            cb += 188.0f * spec;

            gw_blend_px(p, cr, cg, cb, cov);
        }
    }
}

/* Sample opaque 3-by-2 cover atlas (row-major) with bilinear filtering clamped to slot bounds. */
static inline gw_rgb gw_sample_atlas_slot(const uint8_t *atlas, int slot, float u, float v) {
    int col = slot % 3;
    int row = slot / 3;
    int sx_base = col * GW_ART_SIDE;
    int sy_base = row * GW_ART_SIDE;

    float sx = gw_clampf(u, 0.0f, 1.0f) * (float)(GW_ART_SIDE - 1);
    float sy = gw_clampf(v, 0.0f, 1.0f) * (float)(GW_ART_SIDE - 1);

    int x0 = (int)sx;
    int y0 = (int)sy;
    int x1 = x0 + 1 < GW_ART_SIDE ? x0 + 1 : GW_ART_SIDE - 1;
    int y1 = y0 + 1 < GW_ART_SIDE ? y0 + 1 : GW_ART_SIDE - 1;
    float fx = sx - (float)x0;
    float fy = sy - (float)y0;

    const uint8_t *p00 = atlas + ((size_t)(sy_base + y0) * (size_t)GW_ART_W + (size_t)(sx_base + x0)) * 4u;
    const uint8_t *p10 = atlas + ((size_t)(sy_base + y0) * (size_t)GW_ART_W + (size_t)(sx_base + x1)) * 4u;
    const uint8_t *p01 = atlas + ((size_t)(sy_base + y1) * (size_t)GW_ART_W + (size_t)(sx_base + x0)) * 4u;
    const uint8_t *p11 = atlas + ((size_t)(sy_base + y1) * (size_t)GW_ART_W + (size_t)(sx_base + x1)) * 4u;

    float w00 = (1.0f - fx) * (1.0f - fy);
    float w10 = fx * (1.0f - fy);
    float w01 = (1.0f - fx) * fy;
    float w11 = fx * fy;

    gw_rgb out;
    out.r = (float)p00[0] * w00 + (float)p10[0] * w10 + (float)p01[0] * w01 + (float)p11[0] * w11;
    out.g = (float)p00[1] * w00 + (float)p10[1] * w10 + (float)p01[1] * w01 + (float)p11[1] * w11;
    out.b = (float)p00[2] * w00 + (float)p10[2] * w10 + (float)p01[2] * w01 + (float)p11[2] * w11;
    return out;
}

/* Fast integer bilinear row blit for the strictly opaque interior of a cover. */
static void gw_blit_atlas_span(uint8_t *dst_row, int x0, int x1, const uint8_t *atlas, int slot, float art_x0,
                               float inv_iw, float v_art) {
    int col = slot % 3;
    int row = slot / 3;
    int sx_base = col * GW_ART_SIDE;
    int sy_base = row * GW_ART_SIDE;

    float sy = gw_clampf(v_art, 0.0f, 1.0f) * (float)(GW_ART_SIDE - 1);
    int y0 = (int)sy;
    int y1 = y0 + 1 < GW_ART_SIDE ? y0 + 1 : GW_ART_SIDE - 1;
    uint32_t fy = (uint32_t)((sy - (float)y0) * 256.0f + 0.5f);
    uint32_t ify = 256u - fy;

    const uint8_t *srow0 = atlas + ((size_t)(sy_base + y0) * (size_t)GW_ART_W + (size_t)sx_base) * 4u;
    const uint8_t *srow1 = atlas + ((size_t)(sy_base + y1) * (size_t)GW_ART_W + (size_t)sx_base) * 4u;

    const float scale_u = (float)(GW_ART_SIDE - 1) * inv_iw;
    const int32_t max_q16 = (GW_ART_SIDE - 1) << 16;
    double sx_start = ((double)x0 + 0.5 - (double)art_x0) * (double)scale_u * 65536.0;
    int32_t sx_q = sx_start < 0.0 ? 0 : (sx_start > (double)max_q16 ? max_q16 : (int32_t)sx_start);
    double step_d = (double)scale_u * 65536.0;
    int32_t step_q = step_d > (double)max_q16 ? max_q16 : (int32_t)step_d;

    const uint32_t alpha_mask = gw_pack_rgba(0u, 0u, 0u);
    uint8_t *p = dst_row + (size_t)x0 * 4u;
    for (int x = x0; x < x1; ++x, p += 4, sx_q += step_q) {
        int32_t c_q = sx_q < 0 ? 0 : (sx_q > max_q16 ? max_q16 : sx_q);
        int ix0 = c_q >> 16;
        int ix1 = ix0 + 1 < GW_ART_SIDE ? ix0 + 1 : GW_ART_SIDE - 1;
        uint32_t fx = (uint32_t)((c_q >> 8) & 255), ifx = 256u - fx;
        uint32_t p00, p10, p01, p11;
        memcpy(&p00, srow0 + (size_t)ix0 * 4u, 4u);
        memcpy(&p10, srow0 + (size_t)ix1 * 4u, 4u);
        memcpy(&p01, srow1 + (size_t)ix0 * 4u, 4u);
        memcpy(&p11, srow1 + (size_t)ix1 * 4u, 4u);
        uint32_t rb0 = (((p00 & 0x00FF00FFu) * ifx + (p10 & 0x00FF00FFu) * fx + 0x00800080u) >> 8) & 0x00FF00FFu;
        uint32_t rb1 = (((p01 & 0x00FF00FFu) * ifx + (p11 & 0x00FF00FFu) * fx + 0x00800080u) >> 8) & 0x00FF00FFu;
        uint32_t rb = ((rb0 * ify + rb1 * fy + 0x00800080u) >> 8) & 0x00FF00FFu;
        uint32_t ga0 =
            ((((p00 >> 8) & 0x00FF00FFu) * ifx + ((p10 >> 8) & 0x00FF00FFu) * fx + 0x00800080u) >> 8) & 0x00FF00FFu;
        uint32_t ga1 =
            ((((p01 >> 8) & 0x00FF00FFu) * ifx + ((p11 >> 8) & 0x00FF00FFu) * fx + 0x00800080u) >> 8) & 0x00FF00FFu;
        uint32_t ga = (ga0 * ify + ga1 * fy + 0x00800080u) & 0xFF00FF00u;
        uint32_t out_px = rb | ga | alpha_mask;
        memcpy(p, &out_px, 4u);
    }
}

static inline void gw_darken_span(uint8_t *row, int x0, int x1, float sa) {
    uint32_t inv_q = (uint32_t)((1.0f - sa) * 256.0f + 0.5f), alpha_mask = gw_pack_rgba(0u, 0u, 0u);
    uint8_t *p = row + (size_t)x0 * 4u;
    for (int x = x0; x < x1; ++x, p += 4) {
        uint32_t px;
        memcpy(&px, p, 4u);
        uint32_t rb = (((px & 0x00FF00FFu) * inv_q + 0x00800080u) >> 8) & 0x00FF00FFu;
        uint32_t ga = (((px >> 8) & 0x00FF00FFu) * inv_q + 0x00800080u) & 0xFF00FF00u;
        px = rb | ga | alpha_mask;
        memcpy(p, &px, 4u);
    }
}

static void gw_draw_cover(int w, int h, gw_rect box, const uint8_t *atlas, int slot, float scale, bool sleeve,
                          bool is_main, bool elevated, uint8_t *out) {
    if (!gw_rect_valid(box)) {
        return;
    }

    float min_dim = fminf(box.w, box.h);
    float cr = min_dim >= 8.0f ? gw_clampf((sleeve && is_main ? 10.0f : 8.0f) * scale, 1.0f, 0.22f * min_dim) : 0.0f;
    float bezel = 0.0f;
    if (min_dim >= 10.0f) {
        if (sleeve) {
            bezel = gw_clampf(1.6f * scale, 1.0f, 3.0f);
        } else {
            bezel = gw_clampf((is_main ? 6.0f : 4.5f) * scale, 1.2f, 0.14f * min_dim);
        }
    }

    float shadow_pad = gw_clampf((elevated ? 18.0f : (sleeve && is_main ? 22.0f : 10.0f)) * scale, 2.0f, 28.0f);
    float shadow_dy = elevated ? 6.0f * scale : 3.0f * scale;
    float cx = box.x + 0.5f * box.w;
    float cy = box.y + 0.5f * box.h;
    float hw = 0.5f * box.w;
    float hh = 0.5f * box.h;

    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(box.x - shadow_pad, box.y - shadow_pad, box.x + box.w + shadow_pad,
                   box.y + box.h + shadow_pad + shadow_dy, w, h, &ix0, &iy0, &ix1, &iy1);
    if (ix0 >= ix1 || iy0 >= iy1) {
        return;
    }

    bool has_art = (atlas != NULL) && (slot >= 0) && (slot < GW_TRACKS);
    float inset = sleeve ? 0.0f : bezel * 0.72f;
    float art_x0 = box.x + inset;
    float art_y0 = box.y + inset;
    float inner_w = fmaxf(box.w - 2.0f * inset, 1.0f);
    float inner_h = fmaxf(box.h - 2.0f * inset, 1.0f);
    float inv_iw = 1.0f / inner_w, inv_ih = 1.0f / inner_h, inv_sp = 1.0f / gw_maxf(shadow_pad, 1.0f);
    float inv_hw_b = 1.0f / gw_maxf(hw, 1.0f), inv_hh_b = 1.0f / gw_maxf(hh, 1.0f);
    float shadow_k = elevated ? 0.55f : (sleeve && is_main ? 0.48f : 0.36f);

    /* Strict interior fast-path bounds: bezel-only margin on straight rows, corner margin near corners. */
    float bm = bezel + 1.0f, cm = gw_maxf(cr, bezel) + 1.5f;
    int bx0 = (int)ceilf(gw_clampf(box.x + bm, (float)ix0, (float)ix1));
    int bx1 = (int)floorf(gw_clampf(box.x + box.w - bm, (float)ix0, (float)ix1));
    int by0 = (int)ceilf(gw_clampf(box.y + bm, (float)iy0, (float)iy1));
    int by1 = (int)floorf(gw_clampf(box.y + box.h - bm, (float)iy0, (float)iy1));
    int cx0 = (int)ceilf(gw_clampf(box.x + cm, (float)ix0, (float)ix1));
    int cx1 = (int)floorf(gw_clampf(box.x + box.w - cm, (float)ix0, (float)ix1));
    int cy0 = (int)ceilf(gw_clampf(box.y + cr + 0.5f, (float)iy0, (float)iy1));
    int cy1 = (int)floorf(gw_clampf(box.y + box.h - cr - 0.5f, (float)iy0, (float)iy1));
    int sh_x0 = (int)ceilf(gw_clampf(box.x + cr + 0.5f, (float)ix0, (float)ix1));
    int sh_x1 = (int)floorf(gw_clampf(box.x + box.w - cr - 0.5f, (float)ix0, (float)ix1));
    bool use_fast = has_art && (bx0 < bx1) && (by0 < by1);

    for (int y = iy0; y < iy1; ++y) {
        float py = (float)y + 0.5f;
        float v_art = (py - art_y0) * inv_ih;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        int fx0 = ix1, fx1 = ix1;
        if (use_fast && y >= by0 && y < by1) {
            if (y >= cy0 && y < cy1) {
                fx0 = bx0;
                fx1 = bx1;
            } else if (cx0 < cx1) {
                fx0 = cx0;
                fx1 = cx1;
            }
        }
        bool pure_shadow_row = (py < box.y - 0.5f) || (py > box.y + box.h + 0.5f);

        int x = ix0;
        while (x < ix1) {
            if (x == fx0 && fx0 < fx1) {
                gw_blit_atlas_span(row, fx0, fx1, atlas, slot, art_x0, inv_iw, v_art);
                x = fx1;
                continue;
            }
            if (pure_shadow_row && x == sh_x0 && sh_x0 < sh_x1) {
                float s_sdf = fabsf(py - shadow_dy - cy) - hh;
                if (s_sdf < shadow_pad) {
                    float st = gw_clampf(1.0f - gw_maxf(s_sdf, 0.0f) * inv_sp, 0.0f, 1.0f);
                    gw_darken_span(row, sh_x0, sh_x1, st * st * shadow_k);
                }
                x = sh_x1;
                continue;
            }
            float px = (float)x + 0.5f;
            float sdf = gw_round_rect_sdf(px, py, cx, cy, hw, hh, cr);
            uint8_t *p = row + (size_t)x * 4u;

            if (sdf > 0.5f) {
                float s_sdf = gw_round_rect_sdf(px, py - shadow_dy, cx, cy, hw, hh, cr);
                if (s_sdf < shadow_pad) {
                    float st = gw_clampf(1.0f - gw_maxf(s_sdf, 0.0f) * inv_sp, 0.0f, 1.0f);
                    gw_darken_span(row, x, x + 1, st * st * shadow_k);
                }
                ++x;
                continue;
            }

            float cov = gw_clampf(0.5f - sdf, 0.0f, 1.0f);
            float u_art = (px - art_x0) * inv_iw;
            gw_rgb c;
            if (has_art) {
                c = gw_sample_atlas_slot(atlas, slot, u_art, v_art);
            } else {
                float g_t = gw_clampf(0.35f * u_art + 0.65f * v_art, 0.0f, 1.0f);
                float sheen = gw_smoothstep(0.36f, 0.50f, u_art + v_art * 0.6f) *
                              (1.0f - gw_smoothstep(0.50f, 0.66f, u_art + v_art * 0.6f));
                if (sleeve) {
                    c.r = gw_lerpf(30.0f, 18.0f, g_t) + 12.0f * sheen;
                    c.g = gw_lerpf(25.0f, 15.0f, g_t) + 10.0f * sheen;
                    c.b = gw_lerpf(24.0f, 15.0f, g_t) + 9.0f * sheen;
                } else {
                    c.r = gw_lerpf(22.0f, 12.0f, g_t) + 14.0f * sheen;
                    c.g = gw_lerpf(28.0f, 16.0f, g_t) + 18.0f * sheen;
                    c.b = gw_lerpf(38.0f, 22.0f, g_t) + 22.0f * sheen;
                }
            }

            if (bezel > 0.0f && sdf > -bezel) {
                float bt = gw_clampf(1.0f + sdf / bezel, 0.0f, 1.0f);
                float dx = (px - cx) * inv_hw_b;
                float dy = (py - cy) * inv_hh_b;
                float diag = -0.65f * dx - 0.75f * dy;
                if (sleeve) {
                    float rim_a = (0.16f + (elevated ? 0.20f : 0.0f)) * bt;
                    float hi = 225.0f + 25.0f * gw_clampf(diag, -1.0f, 1.0f);
                    c.r = gw_lerpf(c.r, hi, rim_a);
                    c.g = gw_lerpf(c.g, hi * 0.96f, rim_a);
                    c.b = gw_lerpf(c.b, hi * 0.90f, rim_a);
                } else {
                    float ridge = 1.0f - fabsf(bt * 2.0f - 1.0f);
                    float corner = gw_clampf(fabsf(dx) * fabsf(dy) * 1.4f, 0.0f, 1.0f);
                    float spec = gw_clampf(0.42f + 0.40f * fabsf(diag) + 0.35f * corner, 0.0f, 1.0f);
                    float glass_r = gw_lerpf(115.0f, 255.0f, spec) + (elevated ? 25.0f : 0.0f);
                    float glass_g = gw_lerpf(125.0f, 245.0f, spec) + (elevated ? 15.0f : 0.0f);
                    float glass_b = gw_lerpf(138.0f, 238.0f, spec);
                    float bevel_a = 0.34f + 0.44f * ridge + (bt > 0.80f ? 0.18f : 0.0f);
                    float ba = gw_clampf(bevel_a, 0.0f, 0.88f);
                    c.r = gw_lerpf(c.r * 0.78f, glass_r, ba);
                    c.g = gw_lerpf(c.g * 0.78f, glass_g, ba);
                    c.b = gw_lerpf(c.b * 0.78f, glass_b, ba);
                }
            }

            gw_blend_px(p, c.r, c.g, c.b, cov);
            ++x;
        }
    }
}

static void gw_draw_rect_outline(int w, int h, gw_rect box, float thickness, float halo, float r, float g, float b,
                                 float alpha, float fill_alpha, float scale, uint8_t *out) {
    if (!gw_rect_valid(box)) {
        return;
    }
    float min_dim = fminf(box.w, box.h);
    float cr = min_dim >= 10.0f ? gw_clampf(7.0f * scale, 1.0f, 0.15f * min_dim) : 0.0f;
    float cx = box.x + 0.5f * box.w;
    float cy = box.y + 0.5f * box.h;
    float hw = 0.5f * box.w;
    float hh = 0.5f * box.h;
    float pad = thickness + halo + 1.5f;

    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(box.x - pad, box.y - pad, box.x + box.w + pad, box.y + box.h + pad, w, h, &ix0, &iy0, &ix1, &iy1);
    if (ix0 >= ix1 || iy0 >= iy1) {
        return;
    }

    float half_t = 0.5f * thickness;
    float outer_d = half_t + halo;
    float inner_skip_x0 = box.x + cr + half_t + 2.0f;
    float inner_skip_x1 = box.x + box.w - cr - half_t - 2.0f;
    float inner_skip_y0 = box.y + cr + half_t + 2.0f;
    float inner_skip_y1 = box.y + box.h - cr - half_t - 2.0f;
    bool has_inner = (inner_skip_x1 > inner_skip_x0) && (inner_skip_y1 > inner_skip_y0);

    for (int y = iy0; y < iy1; ++y) {
        float py = (float)y + 0.5f;
        bool y_inside = has_inner && (py > inner_skip_y0) && (py < inner_skip_y1);
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;

        int x = ix0;
        while (x < ix1) {
            if (y_inside && (float)x + 0.5f >= inner_skip_x0 && (float)x + 0.5f < inner_skip_x1) {
                int jump = inner_skip_x1 >= (float)ix1 ? ix1 : (int)floorf(inner_skip_x1);
                if (jump > x) {
                    if (fill_alpha > 0.0f) {
                        for (int k = x; k < jump; ++k) {
                            gw_blend_px(row + (size_t)k * 4u, r, g, b, fill_alpha);
                        }
                    }
                    x = jump;
                    continue;
                }
            }
            float px = (float)x + 0.5f;
            float sdf = gw_round_rect_sdf(px, py, cx, cy, hw, hh, cr);
            float ad = fabsf(sdf);
            uint8_t *p = row + (size_t)x * 4u;

            if (fill_alpha > 0.0f && sdf < 0.0f) {
                float in_cov = gw_clampf(-sdf, 0.0f, 1.0f);
                gw_blend_px(p, r, g, b, fill_alpha * in_cov);
            }
            if (ad <= outer_d + 1.0f) {
                if (halo > 0.0f && ad > half_t) {
                    float ht = gw_clampf(1.0f - (ad - half_t) / halo, 0.0f, 1.0f);
                    float hw_a = ht * ht * alpha * 0.42f;
                    gw_add_px(p, r * hw_a, g * hw_a, b * hw_a);
                }
                float line_cov = gw_clampf(half_t + 0.5f - ad, 0.0f, 1.0f);
                if (line_cov > 0.0f) {
                    gw_blend_px(p, r, g, b, alpha * line_cov);
                }
            }
            ++x;
        }
    }
}

/* Composite premultiplied RGBA8 overlay over opaque RGBA8 output. */
static void gw_composite_overlay(int w, int h, const uint8_t *overlay, uint8_t *out) {
    if (overlay == NULL) {
        return;
    }
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n;) {
        if (i + 8u <= n) {
            uint64_t a, b, c, d;
            const uint8_t *sp = overlay + i * 4u;
            memcpy(&a, sp + 0u, 8u);
            memcpy(&b, sp + 8u, 8u);
            memcpy(&c, sp + 16u, 8u);
            memcpy(&d, sp + 24u, 8u);
            if ((a | b | c | d) == 0u) {
                i += 8u;
                continue;
            }
        }
        size_t off = i * 4u;
        ++i;
        uint32_t spx;
        memcpy(&spx, overlay + off, sizeof(spx));
        if (spx == 0u) {
            continue;
        }
        uint32_t sr = overlay[off + 0u];
        uint32_t sg = overlay[off + 1u];
        uint32_t sb = overlay[off + 2u];
        uint32_t sa = overlay[off + 3u];
        uint8_t *dst = out + off;
        if (sa == 255u) {
            dst[0] = (uint8_t)sr;
            dst[1] = (uint8_t)sg;
            dst[2] = (uint8_t)sb;
            dst[3] = 255u;
            continue;
        }
        uint32_t inv_a = 255u - sa;
        uint32_t tr = (uint32_t)dst[0] * inv_a + 127u;
        uint32_t tg = (uint32_t)dst[1] * inv_a + 127u;
        uint32_t tb = (uint32_t)dst[2] * inv_a + 127u;
        uint32_t dr = sr + ((tr + 1u + (tr >> 8)) >> 8);
        uint32_t dg = sg + ((tg + 1u + (tg >> 8)) >> 8);
        uint32_t db = sb + ((tb + 1u + (tb >> 8)) >> 8);
        dst[0] = dr > 255u ? 255u : (uint8_t)dr;
        dst[1] = dg > 255u ? 255u : (uint8_t)dg;
        dst[2] = db > 255u ? 255u : (uint8_t)db;
        dst[3] = 255u;
    }
}

static bool gw_rects_overlap(gw_rect a, gw_rect b) {
    if (!gw_rect_valid(a) || !gw_rect_valid(b)) {
        return false;
    }
    return (a.x < b.x + b.w) && (a.x + a.w > b.x) && (a.y < b.y + b.h) && (a.y + a.h > b.y);
}

bool gw_software(int w, int h, const gw_uniforms *u, const uint8_t *overlay, const uint8_t *atlas, uint8_t *out) {
    if (w <= 0 || h <= 0 || u == NULL || out == NULL) {
        return false;
    }
    if ((uint64_t)w > (uint64_t)SIZE_MAX / 4u || (uint64_t)h > ((uint64_t)SIZE_MAX / 4u) / (uint64_t)w) {
        return false;
    }

    float scale = gw_finite(u->params[GW_SIZE][2], 0.0f);
    if (scale <= 0.0f) {
        scale = gw_clampf(fminf((float)w / 1672.0f, (float)h / 941.0f), 0.25f, 4.0f);
    } else {
        scale = gw_clampf(scale, 0.20f, 8.0f);
    }
    float ambient = gw_finite(u->params[GW_SIZE][3], 0.0f);

    float pos = gw_clampf(gw_finite(u->params[GW_STATE][0], 0.0f), 0.0f, 1.0f);
    bool playing = gw_finite(u->params[GW_STATE][2], 0.0f) > 0.5f;
    bool sleeve = gw_finite(u->params[GW_STATE][3], 0.0f) >= 0.5f;

    gw_rect wave_box = gw_read_rect(u, GW_WAVE_BOX);
    gw_rect track_box = gw_read_rect(u, GW_TRACK_BOX);
    gw_rect main_art = gw_read_rect(u, GW_MAIN_ART);
    gw_rect play_box = gw_read_rect(u, GW_PLAY_BOX);
    gw_rect footer_box = gw_read_rect(u, GW_FOOTER_BOX);
    gw_rect hover_box = gw_read_rect(u, GW_HOVER);
    gw_rect focus_box = gw_read_rect(u, GW_FOCUS);
    gw_rect press_box = gw_read_rect(u, GW_PRESS);

    float wave_y = gw_finite(u->params[GW_INFO][0], -1.0f);
    if (wave_y <= 0.0f) {
        wave_y = gw_rect_valid(wave_box) ? (wave_box.y + 0.5f * wave_box.h) : (0.38f * (float)h);
    }
    float info_lens_r = gw_finite(u->params[GW_INFO][1], 0.0f);
    int vis_upcoming = (int)lroundf(gw_clampf(gw_finite(u->params[GW_INFO][2], 0.0f), 0.0f, (float)GW_NEXT));

    int total_count = (int)lroundf(gw_clampf(gw_finite(u->params[GW_FLAGS][0], 0.0f), 0.0f, 1000.0f));
    bool reduced = gw_finite(u->params[GW_FLAGS][2], 0.0f) > 0.5f;
    if (reduced) {
        ambient = 0.0f;
    }

    bool has_current = total_count > 0;
    int upcoming_count = 0;
    if (total_count > 1 && vis_upcoming > 0) {
        upcoming_count = total_count - 1;
        if (upcoming_count > vis_upcoming) {
            upcoming_count = vis_upcoming;
        }
        if (upcoming_count > GW_NEXT) {
            upcoming_count = GW_NEXT;
        }
    }

    float lens_x = gw_finite(u->params[GW_LENS][0], -1.0f);
    float lens_y = gw_finite(u->params[GW_LENS][1], wave_y);
    float lens_r = gw_finite(u->params[GW_LENS][2], 0.0f);
    if (lens_r <= 0.5f && info_lens_r > 0.5f && lens_x >= 0.0f) {
        lens_r = info_lens_r;
    }
    bool seeking = gw_finite(u->params[GW_LENS][3], 0.0f) > 0.5f;
    bool has_lens = !sleeve && lens_r > 0.5f && isfinite(lens_x) && isfinite(lens_y);

    gw_rgb accent = {
        gw_clampf(gw_finite(u->params[GW_ACCENT][0], 0.0f), 0.0f, 1.0f),
        gw_clampf(gw_finite(u->params[GW_ACCENT][1], 0.0f), 0.0f, 1.0f),
        gw_clampf(gw_finite(u->params[GW_ACCENT][2], 0.0f), 0.0f, 1.0f),
    };
    float accent_power = gw_clampf(gw_finite(u->params[GW_ACCENT][3], 0.0f), 0.0f, 1.0f);
    if (accent_power <= 0.001f || (accent.r + accent.g + accent.b) <= 0.01f) {
        accent = (gw_rgb){0.92f, 0.54f, 0.22f};
        accent_power = 0.35f;
    }

    float split_x =
        has_lens ? lens_x : (gw_rect_valid(track_box) ? (track_box.x + track_box.w * pos) : ((float)w * pos));

    /* 1. Background pass */
    if (sleeve) {
        gw_bg_sleeve_ctx sctx;
        sctx.inv_w = 1.0f / (float)w;
        sctx.inv_h = 1.0f / (float)h;
        if (gw_rect_valid(main_art)) {
            sctx.art_cx = main_art.x + 0.5f * main_art.w;
            sctx.art_cy = main_art.y + 0.5f * main_art.h;
            float art_r = fmaxf(fmaxf(main_art.w, main_art.h) * 0.85f, 40.0f);
            sctx.art_inv_r = 1.0f / art_r;
        } else {
            sctx.art_cx = 0.5f * (float)w;
            sctx.art_cy = 0.38f * (float)h;
            sctx.art_inv_r = 1.0f / fmaxf(0.45f * (float)(w < h ? w : h), 32.0f);
        }
        sctx.has_footer = gw_rect_valid(footer_box);
        sctx.footer_y = footer_box.y;
        /* Match the three positions in the fragment program. Only the
         * foreground record contributes to the light around its jacket. */
        sctx.accent = (gw_rgb){.54f, .45f, .37f};
        if (has_current && atlas) {
            gw_rgb a = gw_sample_atlas_slot(atlas, 0, .34f, .30f);
            gw_rgb b = gw_sample_atlas_slot(atlas, 0, .76f, .49f);
            gw_rgb c = gw_sample_atlas_slot(atlas, 0, .54f, .68f);
            gw_rgb rgb = gw_rgb_lerp(gw_rgb_lerp(a, b, .55f), c, .38f);
            sctx.accent = (gw_rgb){rgb.r / 255.f, rgb.g / 255.f, rgb.b / 255.f};
        }
        gw_draw_bg_sleeve(w, h, &sctx, out);
    } else {
        gw_bg_glass_ctx gctx;
        gctx.inv_w = 1.0f / (float)w;
        gctx.inv_h = 1.0f / (float)h;
        gctx.wave_y = wave_y;
        gctx.floor_y = wave_y + 0.085f * (float)h;
        float split_span = fmaxf(0.14f * (float)w, 24.0f);
        gctx.split_lo = split_x - split_span;
        gctx.split_hi = split_x + split_span;
        gctx.has_play = gw_rect_valid(play_box);
        if (gctx.has_play) {
            float pr = fmaxf(0.5f * fminf(play_box.w, play_box.h), 8.0f);
            gctx.play_cx = play_box.x + 0.5f * play_box.w;
            gctx.play_cy = play_box.y + 0.5f * play_box.h + 0.72f * pr;
            gctx.play_inv_rx = 1.0f / (pr * 2.4f);
            gctx.play_inv_ry = 1.0f / (pr * 0.95f);
        } else {
            gctx.play_cx = 0.0f;
            gctx.play_cy = 0.0f;
            gctx.play_inv_rx = 1.0f;
            gctx.play_inv_ry = 1.0f;
        }
        gctx.has_lens = has_lens;
        gctx.lens_x = lens_x;
        gctx.lens_floor_y = lens_y + 1.05f * fmaxf(lens_r, 8.0f);
        gctx.lens_inv_r = has_lens ? (1.0f / fmaxf(lens_r, 8.0f)) : 1.0f;
        gctx.has_footer = gw_rect_valid(footer_box);
        gctx.footer_y = footer_box.y;
        gctx.ambient = ambient;
        gctx.play_boost = playing ? 1.12f : 0.92f;
        gctx.warm = gw_rgb_lerp((gw_rgb){0.95f, 0.48f, 0.10f}, accent, 0.20f * accent_power);
        gctx.cool = (gw_rgb){0.12f, 0.64f, 0.80f};
        gw_draw_bg_glass(w, h, &gctx, out);
    }

    gw_draw_footer_line(w, h, footer_box, sleeve, out);

    /* 2. Glass fins and optical seek lens + playhead beam (GW_GLASS only) */
    if (!sleeve) {
        gw_draw_fins(w, h, u, split_x, accent, accent_power, out);
        if (has_lens) {
            gw_draw_lens_and_beam(w, h, lens_x, lens_y, lens_r, seeking, track_box, scale, out);
        }
    }

    /* 3. Time track */
    gw_draw_track(w, h, track_box, pos, scale, sleeve, accent, accent_power, out);

    /* 4. Play orb */
    bool play_pressed = gw_rects_overlap(press_box, play_box);
    gw_draw_play_orb(w, h, play_box, playing, play_pressed, sleeve, u->params[GW_AVAILABLE][0] > .5f, out);

    /* 5. Main cover (slot 0 or empty placeholder) */
    gw_draw_cover(w, h, main_art, atlas, has_current ? 0 : -1, scale, sleeve, true, false, out);

    /* 6. Upcoming covers (slots 1..upcoming_count) with drag offset and drop indicator */
    float drag_dx = gw_finite(u->params[GW_DRAG][0], 0.0f);
    float drag_dy = gw_finite(u->params[GW_DRAG][1], 0.0f);
    int drag_slot = (int)lroundf(gw_clampf(gw_finite(u->params[GW_DRAG][2], 0.0f), 0.0f, (float)GW_NEXT));
    int target_slot = (int)lroundf(gw_clampf(gw_finite(u->params[GW_DRAG][3], 0.0f), 0.0f, (float)GW_NEXT));
    int drag_idx = (drag_slot >= 1 && drag_slot <= upcoming_count) ? (drag_slot - 1) : -1;

    if (drag_idx >= 0) {
        gw_rect origin = gw_read_rect(u, GW_COVERS + drag_idx);
        gw_draw_rect_outline(w, h, origin, gw_clampf(1.4f * scale, 1.0f, 2.5f), 0.0f, 180.0f, 195.0f, 210.0f, 0.30f,
                             0.05f, scale, out);
    }

    for (int i = 0; i < upcoming_count; ++i) {
        if (i == drag_idx) {
            continue;
        }
        gw_rect cbox = gw_read_rect(u, GW_COVERS + i);
        gw_draw_cover(w, h, cbox, atlas, i + 1, scale, sleeve, false, false, out);
    }

    if (drag_idx >= 0 && target_slot >= 1 && target_slot <= upcoming_count && target_slot != drag_slot) {
        gw_rect gap = gw_read_rect(u, GW_DROP);
        if (gw_rect_valid(gap)) {
            float x = gap.x + (target_slot > drag_slot ? gap.w : 0) - 4.f * scale;
            float width = gw_maxf(2.f, scale * 2.f);
            gw_rect line = {x - .5f * width, gap.y + 7.f * scale, width, gap.h - 25.f * scale};
            gw_draw_rect_outline(w, h, line, 1.f, 5.f * scale, 255.f, 192.f, 96.f, 1.f, 1.f, scale, out);
        }
    }

    /* 7. Hover, press, and focus outlines behind overlay */
    if (gw_rect_valid(hover_box)) {
        float hr = sleeve ? 245.0f : 220.0f;
        float hg = sleeve ? 228.0f : 234.0f;
        float hb = sleeve ? 210.0f : 248.0f;
        gw_draw_rect_outline(w, h, hover_box, gw_clampf(1.5f * scale, 1.0f, 3.0f), 2.0f * scale, hr, hg, hb, 0.56f,
                             0.06f, scale, out);
    }

    if (gw_rect_valid(press_box)) {
        gw_draw_rect_outline(w, h, press_box, gw_clampf(1.8f * scale, 1.0f, 3.5f), 2.5f * scale, 255.0f, 182.0f, 82.0f,
                             0.68f, 0.08f, scale, out);
    }

    if (gw_rect_valid(focus_box)) {
        gw_draw_rect_outline(w, h, focus_box, gw_clampf(2.2f * scale, 1.5f, 4.0f), 3.5f * scale, 255.0f, 214.0f, 122.0f,
                             0.92f, 0.04f, scale, out);
    }

    /* 8. Composite premultiplied RGBA8 overlay */
    gw_composite_overlay(w, h, overlay, out);
    /* Held artwork floats above the labels at the destination. */
    if (drag_idx >= 0) {
        gw_rect dbox = gw_read_rect(u, GW_COVERS + drag_idx);
        dbox.x += drag_dx;
        dbox.y += drag_dy;
        gw_draw_cover(w, h, dbox, atlas, drag_idx + 1, scale, sleeve, false, true, out);
    }

    return true;
}
