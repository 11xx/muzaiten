#include "scene.h"
#include "edition_cpu.h"
#include "loupe.h"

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

typedef struct gw_ext {
    float water;
    float reflection;
    float caustic;
    float orb_amber;
    float cover_edge;
    float cover_tint;
    float seek_mag;
    float ptr_x;
    float ptr_y;
    bool has_ptr;
    int hover_action;
    int held_action;
    float hover_mix;
    float press_mix;
    float play_disp;
    float play_age;
    int hover_slot;
    int held_slot;
    bool vol_enabled;
    bool has_materials;
} gw_ext;

static gw_ext gw_read_ext(const gw_uniforms *u) {
    gw_ext e = {
        .water = 1.0f,
        .reflection = 1.0f,
        .caustic = 1.0f,
        .orb_amber = 1.0f,
        .cover_edge = 1.0f,
        .cover_tint = 1.0f,
        .seek_mag = 1.0f,
        .ptr_x = 0.0f,
        .ptr_y = 0.0f,
        .has_ptr = false,
        .hover_action = GW_NONE,
        .held_action = GW_NONE,
        .hover_mix = 0.0f,
        .press_mix = 0.0f,
        .play_disp = 0.0f,
        .play_age = 100.0f,
        .hover_slot = 0,
        .held_slot = 0,
        .vol_enabled = true,
        .has_materials = false,
    };
    const float *surface = u->params[GW_SURFACE], *material = u->params[GW_MATERIAL];
    const float *pointer = u->params[GW_POINTER], *contact = u->params[GW_CONTACT], *slots = u->params[GW_SLOTS];
    bool all_zero = true;
    for (int i = 0; i < 4; ++i) {
        if (surface[i] != 0.0f || material[i] != 0.0f || pointer[i] != 0.0f || contact[i] != 0.0f || slots[i] != 0.0f) {
            all_zero = false;
            break;
        }
    }
    if (all_zero) {
        return e;
    }
    e.has_materials = true;
    e.water = gw_clampf(gw_finite(surface[0], 1.0f), 0.0f, 2.0f);
    e.reflection = gw_clampf(gw_finite(surface[1], 1.0f), 0.0f, 2.0f);
    e.caustic = gw_clampf(gw_finite(surface[2], 1.0f), 0.0f, 2.0f);
    e.orb_amber = gw_clampf(gw_finite(material[0], 1.0f), 0.0f, 2.0f);
    e.cover_edge = gw_clampf(gw_finite(material[1], 1.0f), 0.0f, 2.0f);
    e.cover_tint = gw_clampf(gw_finite(material[2], 1.0f), 0.0f, 2.0f);
    e.seek_mag = gw_clampf(gw_finite(material[3], 1.0f), 0.0f, 2.0f);
    e.ptr_x = gw_finite(pointer[0], 0.0f);
    e.ptr_y = gw_finite(pointer[1], 0.0f);
    e.has_ptr = isfinite(pointer[0]) && isfinite(pointer[1]) && (pointer[0] > 0.0f || pointer[1] > 0.0f);
    e.hover_action = (int)lroundf(gw_clampf(gw_finite(pointer[2], 0.0f), 0.0f, 32.0f));
    e.held_action = (int)lroundf(gw_clampf(gw_finite(pointer[3], 0.0f), 0.0f, 32.0f));
    e.hover_mix = gw_clampf(gw_finite(contact[0], 0.0f), 0.0f, 1.0f);
    e.press_mix = gw_clampf(gw_finite(contact[1], 0.0f), 0.0f, 1.0f);
    e.play_disp = gw_clampf(gw_finite(contact[2], 0.0f), 0.0f, 1.0f);
    e.play_age = gw_clampf(gw_finite(contact[3], 100.0f), 0.0f, 100.0f);
    e.hover_slot = (int)lroundf(gw_clampf(gw_finite(slots[0], 0.0f), 0.0f, (float)GW_NEXT));
    e.held_slot = (int)lroundf(gw_clampf(gw_finite(slots[1], 0.0f), 0.0f, (float)GW_NEXT));
    e.vol_enabled = gw_finite(slots[2], 1.0f) > 0.5f;
    return e;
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
    float refl_gain;
    float caustic_gain;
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
    float lens_gain = ctx->has_lens ? (16.0f * ctx->refl_gain) : 0.0f;
    float pool_gain = ctx->has_play ? (20.0f * ctx->play_boost * ctx->caustic_gain) : 0.0f;
    float dc_r = ctx->cool.r - ctx->warm.r, dc_g = ctx->cool.g - ctx->warm.g, dc_b = ctx->cool.b - ctx->warm.b;

    for (int y = 0; y < h; ++y) {
        float fy = (float)y + 0.5f;
        float v = fy * ctx->inv_h;
        float dy_h = (fy - ctx->wave_y) * ctx->inv_h;
        float horizon = 1.0f / (1.0f + dy_h * dy_h * 18.0f);
        float vig_y = (v - 0.48f) * 2.0f;
        float vig_y_term = vig_y * vig_y * 0.55f;
        float base_r = 3.0f + 4.5f * horizon, base_g = 5.5f + 8.5f * horizon, base_b = 10.0f + 14.0f * horizon;
        float silk_v = 0.45f + 0.55f * (1.0f - fabsf(v - 0.45f));
        float floor_dy = (fy - ctx->floor_y) * ctx->inv_h;
        float band = 1.0f / (1.0f + floor_dy * floor_dy * 34.0f);
        float band_glow = band > 0.02f ? (band * band * 14.0f * ctx->refl_gain) : 0.0f;
        float ldy = (fy - ctx->lens_floor_y) * ctx->lens_inv_r * 1.12f, ldy2 = ldy * ldy;
        float pdy = (fy - ctx->play_cy) * ctx->play_inv_ry, pdy2 = pdy * pdy;
        float dim = 1.0f;
        if (ctx->has_footer && fy >= ctx->footer_y) {
            dim = 1.0f - 0.40f * gw_clampf((fy - ctx->footer_y) * ctx->inv_h * 14.0f, 0.0f, 1.0f);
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
                rq[i] = gw_to_q16((base_r * vig + 3.8f * silk_ridge + (ctx->warm.r + dc_r * t_cool) * glow +
                                   ctx->warm.r * lval + pool) *
                                  dim);
                gq[i] = gw_to_q16((base_g * vig + 7.2f * silk_ridge + (ctx->warm.g + dc_g * t_cool) * glow +
                                   ctx->warm.g * lval + 0.42f * pool) *
                                  dim);
                bq[i] = gw_to_q16((base_b * vig + 12.0f * silk_ridge + (ctx->warm.b + dc_b * t_cool) * glow +
                                   ctx->warm.b * lval + 0.05f * pool) *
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
    float glow_scale;
    gw_rgb accent;
} gw_bg_sleeve_ctx;

static void gw_draw_bg_sleeve(int w, int h, const gw_bg_sleeve_ctx *ctx, uint8_t *out) {
    float base_glow = 112.0f * ctx->glow_scale;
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
                float glow = base_glow * halo;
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

/* Evaluate the two scene lamps once per pass. The CPU painter blends
 * display intensities, so convert the authored linear RGB at this boundary. */
static gw_rgb gw_lamp(const gw_uniforms *u, int index, gw_rgb fallback) {
    if (!(u->params[137][2] > 0)) {
        return fallback;
    }
    const float *color = u->params[index];
    float sat = gw_clampf(gw_finite(u->params[123][3], 1), 0, 2);
    float power = gw_clampf(gw_finite(u->params[122][3], 1), 0, 2);
    float luma = gw_finite(.2126f * color[0] + .7152f * color[1] + .0722f * color[2], 0);
    float rgb[3];
    for (int j = 0; j < 3; j++) {
        float value = gw_finite(gw_lerpf(luma, color[j], sat), 0);
        rgb[j] = sqrtf(gw_clampf(value * power, 0, 1.45f));
    }
    return (gw_rgb){rgb[0], rgb[1], rgb[2]};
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

    float gain = 1, skew = 1, bias = .12f;
    if (u->params[137][2] > 0) {
        warm_body = gw_lamp(u, 122, warm_body);
        cool_body = gw_lamp(u, 123, cool_body);
        warm_edge = gw_rgb_lerp(warm_body, mid_edge, .67f);
        cool_edge = gw_rgb_lerp(cool_body, mid_edge, .66f);
        float glow = gw_clampf(gw_finite(u->params[137][1], 1), 0, 2);
        float bend = gw_clampf(gw_finite(u->params[137][0], 1), 0, 2);
        float yaw = gw_finite(u->params[124][0], 0);
        float elevation = gw_finite(u->params[124][1], .66f);
        float rough = gw_clampf(gw_finite(u->params[124][2], 1), 0, 2);
        gain = (.35f + .65f * glow) * (.9f + .16f * sinf(elevation));
        skew = .54f + .46f * bend;
        bias = .12f * cosf(yaw + .42f) * (1.28f - .28f * rough);
    }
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
            lean = gw_clampf(lean * skew, -4.0f, 4.0f);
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
                float l_op = layer_opacity[layer], l_br = layer_bright[layer] * gain;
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
                        float side_c = dx < 0.0f ? .22f + bias : .22f - bias;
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
                                    float mag_strength, int min_sx, int max_sx, int min_sy, int max_sy, uint8_t *out) {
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
    /* Smooth optical magnification controlled by seek_mag (default 1.0 -> ~1.67x at center, 1.0 at rim). */
    float mag = (1.0f - mag_strength) + mag_strength * r2;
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

static void gw_draw_lens_and_beam(int w, int h, float lx, float ly, float lr, bool seeking, float seek_hover,
                                  float seek_mag, gw_rect track_box, float scale, uint8_t *out) {
    if (!isfinite(lx) || !isfinite(ly) || !isfinite(lr) || lr <= 0.5f) {
        return;
    }
    lr = gw_clampf(lr, 0.5f, (float)(w > h ? w : h) * 1.5f);
    float boost = (seeking ? 0.55f : 0.0f) + 0.24f * seek_hover;
    float mag_strength = gw_clampf(0.40f * seek_mag, 0.0f, 0.72f);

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
                gw_shade_lens_px(x, y, w, lx, ly, lr, inv_lr, boost, mag_strength, x, cx_s, y, cy_s, out);
            }
        }
        for (int y = iy0; y <= cy_s; ++y) {
            for (int x = ix1 - 1; x >= cx_s + 1; --x) {
                gw_shade_lens_px(x, y, w, lx, ly, lr, inv_lr, boost, mag_strength, cx_s + 1, x, y, cy_s, out);
            }
        }
        for (int y = iy1 - 1; y >= cy_s + 1; --y) {
            for (int x = ix0; x <= cx_s; ++x) {
                gw_shade_lens_px(x, y, w, lx, ly, lr, inv_lr, boost, mag_strength, x, cx_s, cy_s + 1, y, out);
            }
        }
        for (int y = iy1 - 1; y >= cy_s + 1; --y) {
            for (int x = ix1 - 1; x >= cx_s + 1; --x) {
                gw_shade_lens_px(x, y, w, lx, ly, lr, inv_lr, boost, mag_strength, cx_s + 1, x, cy_s + 1, y, out);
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

/* Solstice reflective water pool with pre-filtered live fin/lens reflection mip, optically filtered
 * multi-band ripples, expanding play-hit disturbance ring, and subtle waterline seek caustic. */
static void gw_draw_water_pool(int w, int h, float wave_y, gw_rect track_box, gw_rect footer_box, gw_rect play_box,
                               float lens_x, float lens_r, bool has_lens, float split_x, float ambient, float scale,
                               const gw_ext *ext, bool reduced, gw_rgb warm, gw_rgb cool, uint8_t *out) {
    if (ext->reflection <= 0.001f && ext->water <= 0.001f && ext->caustic <= 0.001f) {
        return;
    }
    float water_y = gw_rect_valid(track_box) ? (track_box.y - 2.0f * scale) : (wave_y + 0.14f * (float)h);
    water_y = gw_clampf(water_y, wave_y + 4.0f, (float)h - 1.0f);
    int iy0 = (int)ceilf(water_y);
    if (iy0 < 2 || iy0 >= h) {
        return;
    }
    float pool_end = gw_rect_valid(footer_box) ? fminf((float)h, footer_box.y) : (float)h;
    int iy1 = (int)ceilf(pool_end);
    if (iy1 > h) {
        iy1 = h;
    }
    if (iy1 <= iy0 + 1) {
        return;
    }

    float pool_h = fmaxf(pool_end - water_y, 16.0f);
    float inv_pool_h = 1.0f / pool_h;
    float inv_w = 1.0f / (float)w;
    float water_eff = ext->water * (reduced ? 0.35f : 1.0f);

    /* Build a cache-resident 256x64 pre-filtered reflection mip strictly from untouched rows < iy0. */
    enum { GW_REFL_W = 256, GW_REFL_H = 64, GW_WATER_STEP = 4, GW_WATER_CHUNK = 128 };
    uint8_t mip[GW_REFL_H][GW_REFL_W][4];
    float src_y0_f = gw_clampf(water_y - pool_h * 0.74f - 24.0f * scale, 0.0f, (float)(iy0 - 1));
    float src_span_y = fmaxf((float)(iy0 - 1) - src_y0_f, 1.0f);
    float inv_src_span_y = 1.0f / src_span_y;
    bool build_mip = ext->reflection > 0.001f;

    if (build_mip) {
        int sx_taps[GW_REFL_W][3];
        float cell_w = (float)w / (float)GW_REFL_W;
        for (int mx = 0; mx < GW_REFL_W; ++mx) {
            float xbase = (float)mx * cell_w;
            for (int t = 0; t < 3; ++t) {
                int xi = (int)(xbase + cell_w * ((float)t * (1.0f / 3.0f) + (1.0f / 6.0f)));
                if (xi < 0) {
                    xi = 0;
                } else if (xi >= w) {
                    xi = w - 1;
                }
                sx_taps[mx][t] = xi;
            }
        }
        float cell_h = src_span_y / (float)GW_REFL_H;
        for (int my = 0; my < GW_REFL_H; ++my) {
            float ybase = src_y0_f + (float)my * cell_h;
            int ya = (int)(ybase + 0.25f * cell_h);
            int yb = (int)(ybase + 0.75f * cell_h);
            if (ya < 0) {
                ya = 0;
            } else if (ya >= iy0) {
                ya = iy0 - 1;
            }
            if (yb < 0) {
                yb = 0;
            } else if (yb >= iy0) {
                yb = iy0 - 1;
            }
            const uint8_t *row_a = out + (size_t)ya * (size_t)w * 4u;
            const uint8_t *row_b = out + (size_t)yb * (size_t)w * 4u;
            for (int mx = 0; mx < GW_REFL_W; ++mx) {
                int x0 = sx_taps[mx][0] * 4, x1 = sx_taps[mx][1] * 4, x2 = sx_taps[mx][2] * 4;
                uint32_t r = (uint32_t)row_a[x0 + 0] + row_a[x1 + 0] + row_a[x2 + 0] + row_b[x0 + 0] + row_b[x1 + 0] +
                             row_b[x2 + 0];
                uint32_t g = (uint32_t)row_a[x0 + 1] + row_a[x1 + 1] + row_a[x2 + 1] + row_b[x0 + 1] + row_b[x1 + 1] +
                             row_b[x2 + 1];
                uint32_t b = (uint32_t)row_a[x0 + 2] + row_a[x1 + 2] + row_a[x2 + 2] + row_b[x0 + 2] + row_b[x1 + 2] +
                             row_b[x2 + 2];
                /* Subtract dark ambient backdrop so luminous fins & lens shine cleanly on obsidian water. */
                int sr = (int)(r / 6u) - 5;
                int sg = (int)(g / 6u) - 8;
                int sb = (int)(b / 6u) - 12;
                mip[my][mx][0] = (uint8_t)(sr > 0 ? sr : 0);
                mip[my][mx][1] = (uint8_t)(sg > 0 ? sg : 0);
                mip[my][mx][2] = (uint8_t)(sb > 0 ? sb : 0);
                mip[my][mx][3] = 255u;
            }
            /* Single [1, 2, 1]/4 horizontal liquid softening pass. */
            uint8_t prev_r = mip[my][0][0], prev_g = mip[my][0][1], prev_b = mip[my][0][2];
            for (int mx = 1; mx < GW_REFL_W - 1; ++mx) {
                uint8_t cur_r = mip[my][mx][0], cur_g = mip[my][mx][1], cur_b = mip[my][mx][2];
                mip[my][mx][0] = (uint8_t)((prev_r + 2u * cur_r + mip[my][mx + 1][0] + 2u) >> 2);
                mip[my][mx][1] = (uint8_t)((prev_g + 2u * cur_g + mip[my][mx + 1][1] + 2u) >> 2);
                mip[my][mx][2] = (uint8_t)((prev_b + 2u * cur_b + mip[my][mx + 1][2] + 2u) >> 2);
                prev_r = cur_r;
                prev_g = cur_g;
                prev_b = cur_b;
            }
        }
    }

    float disp_mx = 18.0f * scale * water_eff * ((float)(GW_REFL_W - 1) * inv_w);
    float disp_my = 24.0f * scale * water_eff * (inv_src_span_y * (float)(GW_REFL_H - 1));
    float mx_step = (float)(GW_REFL_W - 1) * inv_w;
    float split_span = fmaxf(0.14f * (float)w, 24.0f);
    float split_lo = split_x - split_span;
    float inv_split = 1.0f / (2.0f * split_span);
    float dc_r = cool.r - warm.r, dc_g = cool.g - warm.g, dc_b = cool.b - warm.b;

    /* Four multi-directional Solstice wave bands (long swell -> capillary ripples). */
    static const float wk_x[4] = {10.5f, -18.0f, 34.0f, -56.0f};
    static const float wk_y[4] = {9.5f, 16.0f, 28.0f, 44.0f};
    static const float w_ax[4] = {0.32f, 0.25f, 0.19f, 0.12f};
    static const float w_ay[4] = {0.42f, 0.33f, 0.25f, 0.16f};
    static const float w_spd[4] = {1.55f, -2.05f, 2.85f, -3.75f};

    /* Expanding disturbance ring emitted from beneath the play orb on hit. */
    bool has_ring = !reduced && water_eff > 0.001f && ext->play_age < 4.2f && gw_rect_valid(play_box);
    float ring_cx = 0.0f, ring_cy = 0.0f, ring_inv_r = 1.0f, ring_wave = 0.0f, ring_inv_w = 1.0f;
    float ring_amp = 0.0f, ring_k = 1.0f, ring_max_dx = 0.0f, ring_max_dy = 0.0f;
    if (has_ring) {
        float pr = fmaxf(0.5f * fminf(play_box.w, play_box.h), 8.0f);
        float age = ext->play_age;
        ring_cx = play_box.x + 0.5f * play_box.w;
        ring_cy = play_box.y + 0.5f * play_box.h + 0.52f * pr;
        ring_inv_r = 1.0f / pr;
        ring_wave = 0.72f + 1.45f * age;
        float r_width = 0.28f + 0.24f * age;
        ring_inv_w = 1.0f / r_width;
        ring_amp = water_eff * expf(-1.35f * age) * gw_smoothstep(0.0f, 0.07f, age) * 1.15f;
        ring_k = 1.0f / (0.095f + 0.015f * age);
        float r_outer = (ring_wave + 2.5f * r_width) * pr;
        ring_max_dx = r_outer;
        ring_max_dy = r_outer * (1.0f / 2.45f);
        if (ring_amp <= 0.002f) {
            has_ring = false;
        }
    }

    const int32_t max_mx_q = (GW_REFL_W - 1) << 8;
    const int32_t max_my_q = (GW_REFL_H - 1) << 8;

    for (int y = iy0; y < iy1; ++y) {
        float fy = (float)y + 0.5f;
        float v = (fy - water_y) * inv_pool_h;
        float persp_y = 0.16f + 0.84f * v;
        float z = 0.72f / persp_y;
        float step_z = z * inv_pool_h / persp_y;

        /* Perspective Fresnel reflectance and smooth depth fade toward footer edge. */
        float lip_fade = gw_smoothstep(0.0f, 0.045f, v);
        float foot_fade = 1.0f - gw_smoothstep(0.70f, 0.99f, v);
        float fresnel = 0.32f + 0.58f * expf(-v * 2.4f);
        float refl_w = fresnel * lip_fade * foot_fade * 0.72f * ext->reflection;
        float sheen_gain = lip_fade * foot_fade * 26.0f * water_eff * (0.35f + 0.65f * ext->reflection);
        float mirror_y = water_y - (fy - water_y) * 0.68f - 1.5f * scale;
        float my_base = (mirror_y - src_y0_f) * inv_src_span_y * (float)(GW_REFL_H - 1);
        uint32_t lip_q = (uint32_t)((0.86f + 0.14f * gw_smoothstep(0.0f, 0.055f, v)) * 256.0f + 0.5f);
        uint32_t rw_q = (uint32_t)(gw_clampf(refl_w, 0.0f, 2.0f) * 256.0f + 0.5f);

        /* Precompute per-row wave step rotations for zero-trig inner loop. */
        float c[4], s[4], cd[4], sd[4], gx[4], gy[4], dkx_a[4], ph0_a[4];
        for (int m = 0; m < 4; ++m) {
            float filt = 1.0f - gw_smoothstep(1.1f, 3.2f, step_z * fabsf(wk_y[m]) * 1.4f);
            float dkx = wk_x[m] * z * inv_w;
            float ph0 = wk_y[m] * z + ambient * w_spd[m];
            dkx_a[m] = dkx;
            ph0_a[m] = ph0;
            c[m] = cosf(ph0 + dkx * 0.5f);
            s[m] = sinf(ph0 + dkx * 0.5f);
            float step_a = dkx * (float)GW_WATER_STEP;
            cd[m] = cosf(step_a);
            sd[m] = sinf(step_a);
            gx[m] = w_ax[m] * filt;
            gy[m] = w_ay[m] * filt;
        }

        bool row_ring = has_ring && fabsf(fy - ring_cy) <= ring_max_dy;
        float rdy_s = (fy - ring_cy) * 2.45f * ring_inv_r;
        float rdy_s2 = rdy_s * rdy_s;

        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = 0; x < w;) {
            int rem = w - x;
            int n_full = rem / GW_WATER_STEP;
            if (n_full > GW_WATER_CHUNK) {
                n_full = GW_WATER_CHUNK;
            }
            int tail = (n_full < GW_WATER_CHUNK) ? (rem - n_full * GW_WATER_STEP) : 0;
            int n_pts = n_full + (tail > 0 ? 1 : 0) + 1;
            int32_t ar_q[GW_WATER_CHUNK + 2], ag_q[GW_WATER_CHUNK + 2], ab_q[GW_WATER_CHUNK + 2];

            for (int i = 0; i < n_pts; ++i) {
                float fx;
                float sx, sy;
                if (i == 0 && x == 0) {
                    fx = 0.5f;
                    sx = gx[0] * c[0] + gx[1] * c[1] + gx[2] * c[2] + gx[3] * c[3];
                    sy = gy[0] * c[0] + gy[1] * c[1] + gy[2] * c[2] + gy[3] * c[3];
                } else if (i == 0) {
                    fx = (float)x + 0.5f;
                    sx = gx[0] * c[0] + gx[1] * c[1] + gx[2] * c[2] + gx[3] * c[3];
                    sy = gy[0] * c[0] + gy[1] * c[1] + gy[2] * c[2] + gy[3] * c[3];
                } else if (i <= n_full) {
                    for (int m = 0; m < 4; ++m) {
                        float nc = c[m] * cd[m] - s[m] * sd[m];
                        float ns = s[m] * cd[m] + c[m] * sd[m];
                        c[m] = nc;
                        s[m] = ns;
                    }
                    fx = (float)(x + i * GW_WATER_STEP) + 0.5f;
                    sx = gx[0] * c[0] + gx[1] * c[1] + gx[2] * c[2] + gx[3] * c[3];
                    sy = gy[0] * c[0] + gy[1] * c[1] + gy[2] * c[2] + gy[3] * c[3];
                } else {
                    fx = (float)(x + n_full * GW_WATER_STEP + tail) + 0.5f;
                    sx = 0.0f;
                    sy = 0.0f;
                    for (int m = 0; m < 4; ++m) {
                        float cm = cosf(ph0_a[m] + dkx_a[m] * fx);
                        sx += gx[m] * cm;
                        sy += gy[m] * cm;
                    }
                }

                float add_r = 0.0f, add_g = 0.0f, add_b = 0.0f;
                if (row_ring) {
                    float rdx_px = fx - ring_cx;
                    if (fabsf(rdx_px) <= ring_max_dx) {
                        float rdx = rdx_px * ring_inv_r;
                        float r = sqrtf(rdx * rdx + rdy_s2);
                        float dist = r - ring_wave;
                        float env_t = dist * ring_inv_w;
                        if (env_t * env_t < 6.0f) {
                            float env = 1.0f / (1.0f + env_t * env_t * 2.2f);
                            env *= env;
                            float wave_v = sinf(dist * ring_k);
                            float inv_rn = 1.0f / fmaxf(r, 0.08f);
                            float w_mag = ring_amp * env * wave_v;
                            sx += w_mag * rdx * inv_rn;
                            sy += w_mag * rdy_s * inv_rn;
                            if (wave_v > 0.0f) {
                                float rg = wave_v * env * ring_amp * 36.0f * (0.4f + 0.6f * ext->orb_amber);
                                add_r += rg;
                                add_g += rg * 0.56f;
                                add_b += rg * 0.16f;
                            }
                        }
                    }
                }

                if (build_mip && rw_q > 0u) {
                    int32_t my_q = (int32_t)((my_base + sy * disp_my) * 256.0f);
                    if (my_q >= 0) {
                        if (my_q > max_my_q) {
                            my_q = max_my_q;
                        }
                        int32_t mx_q = (int32_t)((fx * mx_step + sx * disp_mx) * 256.0f);
                        if (mx_q < 0) {
                            mx_q = 0;
                        } else if (mx_q > max_mx_q) {
                            mx_q = max_mx_q;
                        }
                        int ix0 = mx_q >> 8;
                        int iy_m0 = my_q >> 8;
                        int ix1 = ix0 + 1 < GW_REFL_W ? ix0 + 1 : GW_REFL_W - 1;
                        int iy_m1 = iy_m0 + 1 < GW_REFL_H ? iy_m0 + 1 : GW_REFL_H - 1;
                        uint32_t fx_q = (uint32_t)(mx_q & 255), ifx_q = 256u - fx_q;
                        uint32_t fy_q = (uint32_t)(my_q & 255), ify_q = 256u - fy_q;

                        const uint8_t *p00 = mip[iy_m0][ix0];
                        const uint8_t *p10 = mip[iy_m0][ix1];
                        const uint8_t *p01 = mip[iy_m1][ix0];
                        const uint8_t *p11 = mip[iy_m1][ix1];
                        uint32_t w00 = (ifx_q * ify_q) >> 8;
                        uint32_t w10 = (fx_q * ify_q) >> 8;
                        uint32_t w01 = (ifx_q * fy_q) >> 8;
                        uint32_t w11 = (fx_q * fy_q) >> 8;

                        uint32_t sr = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11) >> 8;
                        uint32_t sg = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11) >> 8;
                        uint32_t sb = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11) >> 8;
                        uint32_t eff_w = iy_m0 < 3 ? ((rw_q * (uint32_t)(iy_m0 + 1)) >> 2) : rw_q;
                        add_r += (float)((sr * eff_w) >> 8);
                        add_g += (float)((sg * eff_w) >> 8);
                        add_b += (float)((sb * eff_w) >> 8);
                    }
                }

                if (sy > 0.02f) {
                    float g2 = sy * sy * sheen_gain;
                    float ts = gw_clampf((fx - split_lo) * inv_split, 0.0f, 1.0f);
                    float tc = ts * ts * (3.0f - 2.0f * ts);
                    add_r += (warm.r + dc_r * tc) * g2;
                    add_g += (warm.g + dc_g * tc) * g2;
                    add_b += (warm.b + dc_b * tc) * g2;
                }

                ar_q[i] = (int32_t)(gw_clampf(add_r, 0.0f, 255.0f) * 256.0f);
                ag_q[i] = (int32_t)(gw_clampf(add_g, 0.0f, 255.0f) * 256.0f);
                ab_q[i] = (int32_t)(gw_clampf(add_b, 0.0f, 255.0f) * 256.0f);
            }

            uint8_t *dst = row + (size_t)x * 4u;
            for (int i = 0; i < n_full; ++i, dst += 16) {
                int32_t r0 = ar_q[i], g0 = ag_q[i], b0 = ab_q[i];
                int32_t dr = (ar_q[i + 1] - r0) / 4;
                int32_t dg = (ag_q[i + 1] - g0) / 4;
                int32_t db = (ab_q[i + 1] - b0) / 4;
                for (int k = 0; k < 4; ++k) {
                    uint32_t or_ = ((uint32_t)dst[k * 4 + 0] * lip_q + (uint32_t)(r0 + k * dr)) >> 8;
                    uint32_t og_ = ((uint32_t)dst[k * 4 + 1] * lip_q + (uint32_t)(g0 + k * dg)) >> 8;
                    uint32_t ob_ = ((uint32_t)dst[k * 4 + 2] * lip_q + (uint32_t)(b0 + k * db)) >> 8;
                    dst[k * 4 + 0] = or_ > 255u ? 255u : (uint8_t)or_;
                    dst[k * 4 + 1] = og_ > 255u ? 255u : (uint8_t)og_;
                    dst[k * 4 + 2] = ob_ > 255u ? 255u : (uint8_t)ob_;
                    dst[k * 4 + 3] = 255u;
                }
            }
            if (tail > 0) {
                int32_t r0 = ar_q[n_full], g0 = ag_q[n_full], b0 = ab_q[n_full];
                int32_t dr = (ar_q[n_full + 1] - r0) / tail;
                int32_t dg = (ag_q[n_full + 1] - g0) / tail;
                int32_t db = (ab_q[n_full + 1] - b0) / tail;
                for (int k = 0; k < tail; ++k) {
                    uint32_t or_ = ((uint32_t)dst[k * 4 + 0] * lip_q + (uint32_t)(r0 + k * dr)) >> 8;
                    uint32_t og_ = ((uint32_t)dst[k * 4 + 1] * lip_q + (uint32_t)(g0 + k * dg)) >> 8;
                    uint32_t ob_ = ((uint32_t)dst[k * 4 + 2] * lip_q + (uint32_t)(b0 + k * db)) >> 8;
                    dst[k * 4 + 0] = or_ > 255u ? 255u : (uint8_t)or_;
                    dst[k * 4 + 1] = og_ > 255u ? 255u : (uint8_t)og_;
                    dst[k * 4 + 2] = ob_ > 255u ? 255u : (uint8_t)ob_;
                    dst[k * 4 + 3] = 255u;
                }
            }
            x += n_full * GW_WATER_STEP + tail;
        }
    }

    /* Subtle displaced caustic arc directly under the seek lens along the waterline. */
    if (has_lens && ext->caustic > 0.001f) {
        float l_rx = fmaxf(lens_r * 1.45f, 20.0f);
        float l_ry = fmaxf(lens_r * 0.42f, 8.0f);
        float l_cy = water_y + l_ry * 0.48f;
        int lx0, ly0, lx1, ly1;
        gw_clip_bounds(lens_x - l_rx, water_y, lens_x + l_rx, fminf(pool_end - 2.0f, l_cy + l_ry), w, h, &lx0, &ly0,
                       &lx1, &ly1);
        float inv_lrx = 1.0f / l_rx;
        float inv_lry = 1.0f / l_ry;
        float cg = 36.0f * ext->caustic;
        float ph_t = ambient * 1.6f;
        for (int y = ly0; y < ly1; ++y) {
            float fy = (float)y + 0.5f;
            float ny = (fy - l_cy) * inv_lry;
            float ny2 = ny * ny;
            float env_y = gw_smoothstep(water_y, water_y + 6.0f * scale, fy) * (1.0f / (1.0f + ny2 * 3.5f));
            uint8_t *row = out + (size_t)y * (size_t)w * 4u;
            for (int x = lx0; x < lx1; ++x) {
                float nx = (((float)x + 0.5f) - lens_x) * inv_lrx;
                float r2 = nx * nx + ny2;
                if (r2 >= 1.25f) {
                    continue;
                }
                float r = sqrtf(r2);
                float rip = 0.06f * water_eff * sinf(nx * 13.0f + ny * 6.0f + ph_t);
                float d1 = (r + rip - 0.54f) * 9.5f;
                float d2 = (r - rip - 0.30f) * 11.0f;
                float fold =
                    (1.0f / (1.0f + d1 * d1) + 0.55f / (1.0f + d2 * d2)) * env_y * (1.0f - gw_minf(r2 * 0.8f, 1.0f));
                float side = gw_clampf(0.5f + 0.5f * nx, 0.0f, 1.0f);
                float cr = gw_lerpf(1.0f, 0.38f, side) * fold * cg;
                float cgg = gw_lerpf(0.56f, 0.82f, side) * fold * cg;
                float cb = gw_lerpf(0.18f, 1.0f, side) * fold * cg;
                gw_add_px(row + (size_t)x * 4u, cr, cgg, cb);
            }
        }
    }
}

/* Opaque faces form a mirror image and a contact shadow. Only a
 * transmissive finish can project a bright caustic through the surface. */
static void gw_cap_reflection(int w, int h, gw_rect b, gw_rect footer, int finish, float disp, float ambient,
                              const gw_ext *e, uint8_t *out) {
    if (!gw_rect_valid(b)) {
        return;
    }
    float r = gw_maxf(.5f * gw_minf(b.w, b.h), 1);
    float cx = b.x + b.w * .5f;
    float cy = b.y + b.h * .5f + (.91f + .05f * disp) * r;
    float end = gw_rect_valid(footer) ? footer.y : (float)h;
    int x0, y0, x1, y1;
    gw_clip_bounds(cx - 1.6f * r, cy - .25f * r, cx + 1.6f * r, gw_minf(cy + .78f * r, end), w, h, &x0, &y0, &x1, &y1);
    gw_rgb face = finish == 1 ? (gw_rgb){169, 184, 216} : (gw_rgb){249, 230, 200};
    float rough = finish == 1 ? 19 : 11;
    for (int y = y0; y < y1; y++) {
        float v = (y + .5f - cy) / r;
        float fade = gw_smoothstep(-.10f, .12f, v) * (1 - gw_smoothstep(.1f, .7f, v)) * e->reflection;
        float shear = .055f * e->water * sinf(31 * v + ambient * 1.5f);
        for (int x = x0; x < x1; x++) {
            float u = (x + .5f - cx) / r + shear;
            float d = u * u + (v - 1) * (v - 1);
            float edge = (d - 1) * rough;
            float mask = 1 - gw_smoothstep(1.2f, 2.4f, d);
            float light = fade * mask * (.16f + .45f / (1 + edge * edge));
            uint8_t *pixel = out + 4 * ((size_t)y * w + x);
            gw_blend_px(pixel, 0, 0, 0, .48f * (1 - gw_smoothstep(.04f, .83f, u * u + v * v * 9)));
            gw_add_px(pixel, face.r * light, face.g * light, face.b * light);
        }
    }
}
static void gw_draw_play_caustic(int w, int h, gw_rect play_box, gw_rect footer_box, bool playing, bool enabled,
                                 float play_hover, float play_press, float play_disp, float play_age, float ambient,
                                 float scale, const gw_ext *ext, bool reduced, bool crystal, uint8_t *out) {
    if (!gw_rect_valid(play_box) || !enabled || ext->caustic <= 0.001f) {
        return;
    }
    float pr = fmaxf(0.5f * fminf(play_box.w, play_box.h), 8.0f);
    float orb_cx = play_box.x + 0.5f * play_box.w;
    float orb_cy = play_box.y + 0.5f * play_box.h;
    float cx = orb_cx;
    float cy = orb_cy + 0.80f * pr;
    float rx = pr * (2.65f + 0.32f * play_hover + 0.25f * play_disp);
    float ry = pr * (1.05f + 0.12f * play_hover);
    float y_lim = gw_rect_valid(footer_box) ? (footer_box.y - 1.0f) : (float)h;

    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(cx - rx, cy - ry, cx + rx, fminf(cy + ry, y_lim), w, h, &ix0, &iy0, &ix1, &iy1);
    if (ix0 >= ix1 || iy0 >= iy1) {
        return;
    }

    float inv_pr = 1.0f / pr;
    float occ_r2 = (pr * 0.90f) * (pr * 0.90f);
    float press_k = gw_maxf(play_press, play_disp);
    float amber = crystal ? 1.f : ext->orb_amber;
    float energy = ext->caustic * (0.45f + 0.55f * amber) * (playing ? 1.08f : 0.88f) *
                   (1.0f + 0.24f * play_hover + 0.42f * press_k);
    float ripple_w = reduced ? 0.0f : (0.14f * ext->water);
    float phase_c = cosf(ambient * 0.55f);
    float phase_s = sinf(ambient * 0.55f);
    bool hit_ring = !reduced && play_age < 2.2f;
    float hit_r = 0.82f + 1.20f * play_age;
    float hit_gain = hit_ring ? (expf(-1.85f * play_age) * gw_smoothstep(0.0f, 0.05f, play_age) * 1.15f) : 0.0f;
    float foot_fade_h = fmaxf(14.0f * scale, 4.0f);

    float col_r = gw_lerpf(210.0f, 255.0f, gw_minf(amber, 1.0f));
    float col_g = gw_lerpf(205.0f, 118.0f, gw_minf(amber, 1.0f)) * gw_lerpf(1.0f, 0.86f, gw_maxf(amber - 1.0f, 0.0f));
    float col_b = gw_lerpf(185.0f, 18.0f, gw_minf(amber, 1.0f)) * gw_lerpf(1.0f, 0.50f, gw_maxf(amber - 1.0f, 0.0f));

    if (crystal) {
        col_r = 164;
        col_g = 87;
        col_b = 255;
        energy *= .58f;
    }
    for (int y = iy0; y < iy1; ++y) {
        float fy = (float)y + 0.5f;
        float gy = (fy - cy) * inv_pr * 2.85f;
        float gy2 = gy * gy;
        float orb_dy2 = (fy - orb_cy) * (fy - orb_cy);
        float foot_fade = gw_rect_valid(footer_box) ? gw_clampf((y_lim - fy) / foot_fade_h, 0.0f, 1.0f) : 1.0f;
        if (foot_fade <= 0.001f) {
            continue;
        }
        float row_e = foot_fade * energy;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = ix0; x < ix1; ++x) {
            float dx_px = ((float)x + 0.5f) - cx;
            if (dx_px * dx_px + orb_dy2 < occ_r2) {
                continue;
            }
            float gx = dx_px * inv_pr;
            float rho2 = gx * gx + gy2;
            if (rho2 >= 7.2f) {
                continue;
            }
            float rho = sqrtf(rho2);
            float inv_rho = 1.0f / fmaxf(rho, 0.001f);
            float ux = gx * inv_rho;
            float uy = gy * inv_rho;

            float sin3 = 3.0f * uy - 4.0f * uy * uy * uy;
            float cos3 = 4.0f * ux * ux * ux - 3.0f * ux;
            float rot3 = sin3 * phase_c + cos3 * phase_s;
            float cos2 = ux * ux - uy * uy;
            float warp = ripple_w * (rot3 * 0.65f + cos2 * 0.35f);

            float r_w = rho + warp;
            float d_outer = (r_w - (1.42f - 0.14f * press_k)) * 5.2f;
            float d_inner = (r_w - (0.98f - 0.10f * press_k)) * 6.8f;
            float arc = 0.72f / (1.0f + d_outer * d_outer) + 0.52f / (1.0f + d_inner * d_inner);

            float ray_mod = 0.24f + 0.76f * (rot3 * rot3);
            float base_pool = 0.28f / (1.0f + rho2 * 0.92f);
            float contact = (0.34f + 0.44f * press_k) / (1.0f + gx * gx * 2.2f + gy2 * 3.8f);
            float halo_env = 1.0f - gw_smoothstep(3.2f, 7.2f, rho2);

            float pulse = 0.0f;
            if (hit_ring) {
                float dp = (rho - hit_r) * 5.8f;
                pulse = hit_gain / (1.0f + dp * dp);
            }

            float val = (base_pool + arc * ray_mod * 0.58f + contact + pulse * 0.65f) * halo_env * row_e;
            if (val > 0.002f) {
                uint8_t *p = row + (size_t)x * 4u;
                uint32_t dr = (uint32_t)p[0] + (uint32_t)(col_r * val + 0.5f);
                uint32_t dg = (uint32_t)p[1] + (uint32_t)(col_g * val + 0.5f);
                uint32_t db = (uint32_t)p[2] + (uint32_t)(col_b * val + 0.5f);
                p[0] = dr > 255u ? 255u : (uint8_t)dr;
                p[1] = dg > 255u ? 255u : (uint8_t)dg;
                p[2] = db > 255u ? 255u : (uint8_t)db;
                p[3] = 255u;
            }
        }
    }
}

static void gw_draw_track(int w, int h, gw_rect box, float pos, float scale, bool sleeve, gw_rgb accent,
                          float accent_power, float seek_hover, float seek_press, float orb_amber, uint8_t *out) {
    if (!gw_rect_valid(box)) {
        return;
    }
    float tcy = box.y + 0.5f * box.h;
    float split_x = box.x + box.w * pos;
    float seek_act = gw_maxf(seek_hover * 0.65f, seek_press);
    float amber_t = gw_clampf(orb_amber, 0.0f, 1.5f);

    gw_rgb warm =
        sleeve ? gw_rgb_lerp((gw_rgb){0.94f, 0.78f, 0.56f}, accent, 0.35f * accent_power)
               : gw_rgb_lerp((gw_rgb){0.88f, 0.84f, 0.78f}, (gw_rgb){1.00f, 0.66f, 0.22f}, gw_minf(amber_t, 1.0f));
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
    float rail_hh = sleeve ? gw_clampf(1.15f * scale, 0.65f, 2.3f) : gw_clampf(1.4f * scale, 0.75f, 3.0f);
    rail_hh += 0.35f * scale * seek_act;
    float glow_hh = sleeve ? (rail_hh + 1.8f + 1.6f * scale * seek_act)
                           : (rail_hh + gw_clampf(3.0f * scale, 1.5f, 6.0f) * (1.0f + 0.35f * seek_act));

    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(box.x, tcy - glow_hh - 1.0f, box.x + box.w, tcy + glow_hh + 1.0f, w, h, &ix0, &iy0, &ix1, &iy1);
    for (int y = iy0; y < iy1; ++y) {
        float ady = fabsf(((float)y + 0.5f) - tcy);
        float core_cov = gw_clampf(rail_hh + 0.5f - ady, 0.0f, 1.0f);
        float glow_t = gw_clampf(1.0f - ady / fmaxf(glow_hh, 1.0f), 0.0f, 1.0f);
        float glow_w = glow_t * glow_t * (sleeve ? (0.14f + 0.16f * seek_act) : (0.32f + 0.18f * seek_act));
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

    /* Cursor bead at split_x (especially prominent in Sleeve) */
    float cur_r = sleeve ? gw_clampf(4.6f * scale, 2.0f, 9.0f) : gw_clampf(3.8f * scale, 1.8f, 7.5f);
    cur_r *= 1.0f + 0.14f * seek_hover + 0.10f * seek_press;
    float halo_r = cur_r * (2.2f + 0.45f * seek_act);
    float inv_cur_r = 1.0f / fmaxf(cur_r, 0.5f);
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
            float hw = ht * ht * ((sleeve ? 0.36f : 0.65f) + 0.34f * seek_act);
            gw_add_px(p, warm.r * 255.0f * hw, warm.g * 255.0f * hw, warm.b * 255.0f * hw);
            float dot = gw_clampf(cur_r + 0.5f - d, 0.0f, 1.0f);
            if (dot > 0.0f) {
                float nx = dx * inv_cur_r;
                float ny = dy * inv_cur_r;
                float nz = sqrtf(gw_maxf(0.0f, 1.0f - gw_minf(nx * nx + ny * ny, 1.0f)));
                float spec = gw_maxf(0.0f, -0.38f * nx - 0.62f * ny + 0.68f * nz);
                spec = spec * spec * spec * spec;
                float br = sleeve ? (245.0f + 10.0f * spec) : (255.0f);
                float bg = sleeve ? (228.0f + 22.0f * spec - 16.0f * seek_press) : (226.0f + 24.0f * spec);
                float bb = sleeve ? (206.0f + 28.0f * spec - 36.0f * seek_press) : (175.0f + 45.0f * spec);
                gw_blend_px(p, br, bg, bb, dot);
            }
        }
    }
}

/* Volume rail and physical amber/glass bead matching volume_mark geometry in both Glasswave and Sleeve. */
static void gw_draw_volume(int w, int h, gw_rect box, float volume, float scale, bool sleeve, bool enabled,
                           float hover_mix, float press_mix, float tint, float edge, bool has_ptr, float ptr_x,
                           float ptr_y, uint8_t *out) {
    if (!gw_rect_valid(box)) {
        return;
    }
    float x0 = box.x;
    float x1 = box.x + box.w;
    float cy = box.y + 0.5f * box.h;
    float vol = gw_clampf(volume, 0.0f, 1.0f);
    float kx = x0 + box.w * vol;
    float vis = enabled ? 1.0f : 0.30f;
    float act = enabled ? gw_maxf(hover_mix * 0.7f, press_mix) : 0.0f;
    float amber = gw_clampf(tint, 0.0f, 2.0f);
    float amber_c = gw_minf(amber, 1.0f);

    /* Rail geometry matches labels.c volume_mark (3 * s stroke from l->volume.x to x + w). */
    float rail_hh = gw_clampf(1.5f * scale, 0.75f, 3.6f) + 0.25f * scale * act;
    float glow_hh = rail_hh + gw_clampf(3.2f * scale, 1.4f, 6.5f) * (0.45f + 0.65f * act);
    int rx0, ry0, rx1, ry1;
    gw_clip_bounds(x0 - rail_hh - 1.0f, cy - glow_hh - 1.0f, x1 + rail_hh + 1.0f, cy + glow_hh + 1.0f, w, h, &rx0, &ry0,
                   &rx1, &ry1);

    float fill_r =
        sleeve ? gw_lerpf(232.0f, 255.0f, act * 0.65f) : gw_lerpf(224.0f, 255.0f, 0.55f * amber_c + 0.45f * act);
    float fill_g =
        sleeve ? gw_lerpf(220.0f, 198.0f, act * 0.65f) : gw_lerpf(226.0f, 174.0f, 0.55f * amber_c + 0.45f * act);
    float fill_b =
        sleeve ? gw_lerpf(208.0f, 128.0f, act * 0.65f) : gw_lerpf(236.0f, 76.0f, 0.55f * amber_c + 0.45f * act);
    float empty_r = sleeve ? 92.0f : 86.0f;
    float empty_g = sleeve ? 88.0f : 94.0f;
    float empty_b = sleeve ? 86.0f : 104.0f;

    for (int y = ry0; y < ry1; ++y) {
        float fy = (float)y + 0.5f;
        float dy = fy - cy;
        float ady = fabsf(dy);
        float glow_t = gw_clampf(1.0f - ady / fmaxf(glow_hh, 1.0f), 0.0f, 1.0f);
        float glow_w = enabled ? (glow_t * glow_t * (0.14f + 0.28f * act) * (0.45f + 0.55f * amber_c)) : 0.0f;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = rx0; x < rx1; ++x) {
            float fx = (float)x + 0.5f;
            float cx_clamped = gw_clampf(fx, x0, x1);
            float d = hypotf(fx - cx_clamped, dy);
            uint8_t *p = row + (size_t)x * 4u;
            bool filled = fx <= kx;
            if (filled && fx >= x0 && glow_w > 0.002f) {
                gw_add_px(p, 255.0f * glow_w, (sleeve ? 205.0f : 158.0f) * glow_w, (sleeve ? 120.0f : 42.0f) * glow_w);
            }
            float cov = gw_clampf(rail_hh + 0.5f - d, 0.0f, 1.0f);
            if (cov > 0.0f) {
                if (!enabled) {
                    /* Opaque muted values keep the level distinct through bright artwork. */
                    float level = filled ? 96.0f : 48.0f;
                    gw_blend_px(p, level, level + 2.0f, level + 6.0f, cov);
                } else if (filled) {
                    gw_blend_px(p, fill_r, fill_g, fill_b, cov * 0.94f);
                } else {
                    float groove = dy > 0.0f ? 1.12f : 0.88f;
                    gw_blend_px(p, empty_r * groove, empty_g * groove, empty_b * groove, cov * 0.72f);
                }
            }
        }
    }

    /* Physical glass/amber bead matching volume_mark outer diameter (~21-23 * s). */
    float r = gw_clampf((11.0f + 1.6f * (enabled ? hover_mix : 0.0f) + 0.9f * (enabled ? press_mix : 0.0f)) * scale,
                        3.0f, 24.0f);
    float inv_r = 1.0f / r;
    float halo_r = r * (1.42f + 0.34f * (enabled ? hover_mix : 0.0f) + 0.30f * (enabled ? press_mix : 0.0f));
    float halo_r2 = halo_r * halo_r;
    float inv_halo = 1.0f / fmaxf(halo_r - r, 1.0f);

    /* Subtle pointer-guided specular direction when hovered or pressed. */
    float lx = -0.34f;
    float ly = -0.66f;
    if (has_ptr && act > 0.01f) {
        float pdx = gw_clampf((ptr_x - kx) * inv_r * 0.35f, -0.35f, 0.35f);
        float pdy = gw_clampf((ptr_y - cy) * inv_r * 0.35f, -0.35f, 0.35f);
        lx = gw_lerpf(lx, lx + pdx, act);
        ly = gw_lerpf(ly, ly + pdy, act);
    }
    float l_inv = 1.0f / sqrtf(lx * lx + ly * ly + 0.66f * 0.66f);
    lx *= l_inv;
    ly *= l_inv;
    float lz = 0.66f * l_inv;

    int bx0, by0, bx1, by1;
    gw_clip_bounds(kx - halo_r, cy - halo_r, kx + halo_r, cy + halo_r + 2.0f * scale, w, h, &bx0, &by0, &bx1, &by1);

    for (int y = by0; y < by1; ++y) {
        float dy = ((float)y + 0.5f) - cy;
        float dy2 = dy * dy;
        float ny = dy * inv_r;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = bx0; x < bx1; ++x) {
            float dx = ((float)x + 0.5f) - kx;
            float d2 = dx * dx + dy2;
            uint8_t *p = row + (size_t)x * 4u;

            /* Soft contact drop shadow behind bead */
            if (d2 > r * r * 0.72f) {
                float sdy = dy - 1.5f * scale;
                float sd = sqrtf(dx * dx + sdy * sdy);
                if (sd > r * 0.85f && sd < r * 1.45f) {
                    float st = 1.0f - (sd - r * 0.85f) / (r * 0.60f);
                    gw_darken_span(row, x, x + 1, st * st * 0.36f * vis);
                }
            }

            if (d2 >= halo_r2) {
                continue;
            }
            float d = sqrtf(d2);

            /* Warm amber outer halo on hover/press (and subtle rest sheen) */
            if (enabled && d > r - 0.5f) {
                float ht = gw_clampf(1.0f - (d - r) * inv_halo, 0.0f, 1.0f);
                float h_gain = (sleeve ? 0.14f : 0.22f) + 0.34f * hover_mix + 0.44f * press_mix;
                float glow = ht * ht * h_gain * (0.45f + 0.55f * amber);
                gw_add_px(p, 255.0f * glow, (sleeve ? 202.0f : 146.0f) * glow, (sleeve ? 124.0f : 36.0f) * glow);
            }

            float cov = gw_clampf(r + 0.5f - d, 0.0f, 1.0f) * vis;
            if (cov <= 0.0f) {
                continue;
            }

            float nx = dx * inv_r;
            float rr = nx * nx + ny * ny;
            float nz = sqrtf(gw_maxf(0.0f, 1.0f - gw_minf(rr, 1.0f)));
            float fres = 1.0f - nz;
            float rim = edge * fres * fres * fres;

            /* Internal bottom amber caustic crescent */
            float bot_dy = ny - 0.56f;
            float bot_c = 1.0f / (1.0f + nx * nx * 3.0f + bot_dy * bot_dy * 11.0f);

            float warm_boost = (0.35f + 0.65f * amber) *
                               (0.45f + 0.40f * (enabled ? hover_mix : 0.0f) + 0.65f * (enabled ? press_mix : 0.0f));
            float cr, cg, cb;
            if (sleeve) {
                /* Warm dark-bronze satin glass bead with ivory-gold Fresnel rim & amber core glow */
                cr = 62.0f + 56.0f * nz + 145.0f * bot_c * warm_boost + 175.0f * rim;
                cg = 54.0f + 48.0f * nz + 98.0f * bot_c * warm_boost + 162.0f * rim;
                cb = 50.0f + 42.0f * nz + 34.0f * bot_c * warm_boost + 144.0f * rim;
            } else {
                /* Smoked crystal & amber jewel bead matching Solstice/Glasswave palette */
                float core_g = 1.0f / (1.0f + (nx * nx + (ny - 0.12f) * (ny - 0.12f)) * 2.6f);
                cr = 46.0f + (92.0f + 110.0f * warm_boost) * core_g + 150.0f * bot_c * warm_boost;
                cg = 44.0f + (58.0f + 62.0f * warm_boost) * core_g + 86.0f * bot_c * warm_boost;
                cb = 48.0f + (34.0f + 12.0f * warm_boost) * core_g + 20.0f * bot_c * warm_boost;
                /* Cool-silver to warm-gold Fresnel bezel rim */
                float rim_warm = gw_clampf(0.35f + 0.65f * act, 0.0f, 1.0f);
                cr += gw_lerpf(165.0f, 255.0f, rim_warm) * rim;
                cg += gw_lerpf(192.0f, 198.0f, rim_warm) * rim;
                cb += gw_lerpf(224.0f, 118.0f, rim_warm) * rim;
            }

            /* Crisp glossy specular highlight */
            float sd = gw_maxf(0.0f, lx * nx + ly * ny + lz * nz);
            float sd2 = sd * sd;
            float sd4 = sd2 * sd2;
            float spec = edge * (sd4 * sd4 * 0.92f + sd4 * 0.14f);
            cr += 255.0f * spec;
            cg += 242.0f * spec;
            cb += 216.0f * spec;

            gw_blend_px(p, cr, cg, cb, cov);
        }
    }
}

static float gw_highlight(float x) {
    return 1.f / (1.f + x * x);
}

static void gw_key_face(int w, int h, gw_rect b, int finish, const gw_uniforms *u, float hover, float press,
                        uint8_t *out) {
    if (!gw_rect_valid(b)) {
        return;
    }
    float r = .5f * gw_minf(b.w, b.h) * (1 + .013f * hover - .025f * press);
    float cx = b.x + .5f * b.w, cy = b.y + .5f * b.h + .02f * press * r;
    if (!(r > .5f && r < 32768)) {
        return;
    }
    int left, top, right, bottom;
    gw_clip_bounds(cx - 1.3f * r, cy - 1.3f * r, cx + 1.3f * r, cy + 1.3f * r, w, h, &left, &top, &right, &bottom);
    float yaw = gw_finite(u->params[124][0], 0);
    float tx = gw_clampf((gw_finite(u->params[66][0], 0) - cx) / r, -1, 1);
    float ty = gw_clampf((gw_finite(u->params[66][1], 0) - cy) / r, -1, 1);
    float lx = cosf(yaw - 2.2f) + hover * .45f * tx;
    float ly = sinf(yaw - 2.2f) + hover * .45f * ty;
    float rough = gw_clampf(gw_finite(u->params[124][2], 1), .15f, 2);
    for (int y = top; y < bottom; y++) {
        float v = (y + .5f - cy) / r;
        uint8_t *dst = out + 4 * ((size_t)y * w + left);
        for (int x = left; x < right; x++, dst += 4) {
            float a = (x + .5f - cx) / r, d = sqrtf(a * a + v * v);
            if (d > 1.28f) {
                continue;
            }
            float light = a * lx + v * ly;
            float streak = gw_highlight((a * ly - v * lx) * 9.f / rough);
            float shade = gw_highlight((d - 1) * 10);
            bool gem = finish == 3;
            gw_blend_px(dst, gem ? 125 : 0, gem ? 63 : 0, gem ? 173 : 0, shade * .60f);
            if ((d - 1) * r > .8f) {
                continue;
            }
            float bevel = gw_highlight((d - .95f) * 56);
            float glint = bevel * (.2f + streak);
            gw_rgb rgb;
            if (gem) {
                float line = gw_highlight((d - .89f) * 27);
                float lamp = gw_highlight((d - .96f) * 90);
                rgb = (gw_rgb){32 + 157 * line + 186 * lamp + 146 * glint, 20 + 71 * line + 175 * lamp + 224 * glint,
                               51 + 199 * line + 187 * lamp + 178 * glint};
            } else if (finish == 2) {
                float shine = 206 + 20 * light + 32 * gw_highlight((v + .6f + .18f * a) * 16) + 40 * streak;
                float rim = d > .902f ? .66f + .4f * glint : 1.f;
                rgb = (gw_rgb){shine * rim, .951f * shine * rim, .873f * shine * rim};
            } else {
                float metal = 185 + 17 * light + 39 * streak + 5 * cosf(d * 2.97f * r);
                float ridge = 102 + 17 * cosf(94 * atan2f(v, a + .0001f)) + 104 * glint;
                float tone = d < .78f ? metal : d < .86f ? 43 + 52 * streak : ridge;
                rgb = (gw_rgb){tone * 1.03f, tone * .99f, tone * .95f};
            }
            float shade_factor = 1 + .10f * hover - .14f * press;
            gw_blend_px(dst, rgb.r * shade_factor, rgb.g * shade_factor, rgb.b * shade_factor,
                        gw_clampf(.5f + (1 - d) * r, 0, 1));
        }
    }
}

/* Polished golden-amber glass play orb inside GW_PLAY_BOX (black play/pause glyph is on overlay). */
static void gw_draw_play_orb(int w, int h, gw_rect box, bool playing, float hover_mix, float press_mix, float play_disp,
                             float play_age, float orb_amber, bool has_ptr, float ptr_x, float ptr_y, float scale,
                             bool sleeve, bool enabled, uint8_t *out) {
    if (!gw_rect_valid(box)) {
        return;
    }
    float press_k = gw_maxf(press_mix, play_disp);
    float cx = box.x + 0.5f * box.w;
    float cy = box.y + 0.5f * box.h + 1.4f * scale * play_disp;
    float r = 0.5f * fminf(box.w, box.h) * (1.0f + 0.022f * hover_mix - 0.036f * press_k);
    if (r <= 0.5f) {
        return;
    }

    float inv_r = 1.0f / r;
    float halo_r =
        r * (sleeve ? (1.32f + 0.14f * hover_mix + 0.12f * press_k) : (1.50f + 0.18f * hover_mix + 0.16f * press_k));
    float halo_r2 = halo_r * halo_r;
    float inv_halo = 1.0f / fmaxf(halo_r - r, 1.0f);
    float hit_pulse = (play_age < 0.8f) ? (expf(-5.2f * play_age) * 0.22f) : 0.0f;
    float energy = 1.0f + (playing ? 0.08f : 0.0f) + 0.12f * hover_mix + 0.18f * press_k + hit_pulse;
    float amber = gw_clampf(orb_amber, 0.0f, 2.0f);
    float amber_lo = gw_minf(amber, 1.0f);
    float amber_hi = gw_maxf(amber - 1.0f, 0.0f);

    /* Pointer-guided glossy light vector when hovering or pressing */
    float lx = -0.34f;
    float ly = -0.68f + 0.14f * press_k;
    if (has_ptr && (hover_mix > 0.01f || press_k > 0.01f)) {
        float act = gw_maxf(hover_mix, press_k);
        float pdx = gw_clampf((ptr_x - cx) * inv_r * 0.35f, -0.36f, 0.36f);
        float pdy = gw_clampf((ptr_y - cy) * inv_r * 0.35f, -0.36f, 0.36f);
        lx = gw_lerpf(lx, lx + pdx, act);
        ly = gw_lerpf(ly, ly + pdy, act);
    }
    float l_inv = 1.0f / sqrtf(lx * lx + ly * ly + 0.65f * 0.65f);
    lx *= l_inv;
    ly *= l_inv;
    float lz = 0.65f * l_inv;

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
                float glow = ht * ht * ht *
                             (sleeve ? (0.30f + 0.20f * hover_mix + 0.24f * press_k)
                                     : (0.52f + 0.22f * hover_mix + 0.28f * press_k)) *
                             energy * (0.45f + 0.55f * amber);
                float hr = 255.0f * glow;
                float hg =
                    (sleeve ? gw_lerpf(233.0f, 184.0f, press_k * 0.65f) : gw_lerpf(192.0f, 132.0f, amber_lo)) * glow;
                float hb =
                    (sleeve ? gw_lerpf(212.0f, 112.0f, press_k * 0.65f) : gw_lerpf(145.0f, 18.0f, amber_lo)) * glow;
                gw_add_px(p, hr, hg, hb);
            }

            float cov = gw_clampf(r + 0.5f - d, 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }

            if (!enabled) {
                gw_blend_px(p, 72.f, 73.f, 77.f, cov);
                continue;
            }
            float nx = dx * inv_r;
            float rr = nx * nx + ny * ny;
            float nz = sqrtf(gw_maxf(0.0f, 1.0f - gw_minf(rr, 1.0f)));
            float fres = 1.0f - nz;
            float rim = fres * fres * fres;

            if (sleeve) {
                float light = (0.94f + 0.04f * hover_mix - 0.10f * press_k) + 0.035f * ny;
                float sd = gw_maxf(0.0f, lx * nx + ly * ny + lz * nz);
                float spec = sd * sd * sd * sd * (0.06f + 0.06f * hover_mix);
                float sr = 255.0f * light + 18.0f * spec + 26.0f * rim * (hover_mix + press_k) * amber_lo;
                float sg = 242.0f * light + 16.0f * spec + 14.0f * rim * (hover_mix + press_k) * amber_lo;
                float sb = 224.0f * light + 12.0f * spec - 18.0f * rim * press_k * amber_lo;
                gw_blend_px(p, sr, sg, sb, cov);
                continue;
            }

            /* Rich fiery amber glass interior with bright gold core for crisp black glyph legibility */
            float core_dx = nx * 0.92f;
            float core_dy = ny - (0.16f - 0.06f * press_k);
            float core_g = 1.0f / (1.0f + (core_dx * core_dx + core_dy * core_dy) * 2.4f);
            float depth_ring = gw_smoothstep(0.46f, 0.80f, rr) * (1.0f - gw_smoothstep(0.84f, 0.98f, rr));

            float base_r = gw_lerpf(188.0f, 202.0f + 22.0f * amber_hi, amber_lo);
            float base_g = gw_lerpf(186.0f, 94.0f - 10.0f * amber_hi, amber_lo);
            float base_b = gw_lerpf(182.0f, 12.0f, amber_lo);
            float cr = (base_r + 54.0f * core_g - 68.0f * depth_ring) * energy;
            float cg = (base_g + gw_lerpf(42.0f, 86.0f, amber_lo) * core_g - 56.0f * depth_ring) * energy;
            float cb = (base_b + gw_lerpf(46.0f, 40.0f, amber_lo) * core_g - 10.0f * depth_ring) * energy;

            /* Bright internal caustic crescent near bottom of orb, intensifying on hover & press */
            float bot_dy = ny - 0.62f;
            float bot_c = 1.0f / (1.0f + (nx * nx * 2.6f + bot_dy * bot_dy * 14.0f));
            float bot_gain = 1.0f + 0.35f * hover_mix + 0.65f * press_k + 0.50f * hit_pulse;
            cr += 76.0f * bot_c * bot_gain;
            cg += 64.0f * bot_c * bot_gain;
            cb += 22.0f * bot_c * bot_gain;

            /* Incandescent Fresnel glass rim */
            float rim_gain = 1.0f + 0.28f * hover_mix + 0.38f * press_k;
            cr += 185.0f * rim * rim_gain;
            cg += gw_lerpf(185.0f, 145.0f, amber_lo) * rim * rim_gain;
            cb += gw_lerpf(192.0f, 86.0f, amber_lo) * rim * rim_gain;

            /* Sharp glossy specular arc tracking pointer on hover */
            float sd = gw_maxf(0.0f, lx * nx + ly * ny + lz * nz);
            float sd2 = sd * sd;
            float sd4 = sd2 * sd2;
            float spec = (sd4 * sd4 * sd4 * 0.95f + sd4 * 0.14f) * (1.0f + 0.18f * hover_mix - 0.12f * press_k);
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

static void gw_draw_cover(int w, int h, gw_rect box, const uint8_t *atlas, int slot, float scale, bool sleeve,
                          bool is_main, bool elevated, float cover_edge, float cover_tint, float hover_mix,
                          float press_mix, bool has_ptr, float ptr_x, float ptr_y, float turn, uint8_t *out) {
    if (!gw_rect_valid(box)) {
        return;
    }

    float min_dim = fminf(box.w, box.h);
    float cr = min_dim >= 8.0f ? gw_clampf((sleeve && is_main ? 10.0f : 8.0f) * scale, 1.0f, 0.22f * min_dim) : 0.0f;
    float act = gw_maxf(hover_mix, press_mix);
    float bezel = 0.0f;
    if (min_dim >= 10.0f) {
        if (sleeve) {
            bezel = gw_clampf((1.8f + 1.0f * act) * scale, 1.0f, 4.0f);
        } else {
            bezel = gw_clampf((is_main ? 6.0f : 4.5f) * scale, 1.2f, 0.14f * min_dim);
        }
    }

    float shadow_pad =
        gw_clampf((elevated ? 18.0f : (sleeve && is_main ? 22.0f : 10.0f + 4.0f * act)) * scale, 2.0f, 28.0f);
    float shadow_dy = (elevated ? 6.0f : (3.0f + 1.2f * hover_mix - 0.8f * press_mix)) * scale;
    float cx = box.x + 0.5f * box.w;
    float cy = box.y + 0.5f * box.h;
    float hw = 0.5f * box.w;
    float hh = 0.5f * box.h;

    int ix0, iy0, ix1, iy1;
    float co = 1.0f, si = 0.0f;
    bool turned = turn != 0.0f;
    if (turned) {
        co = cosf(turn);
        si = sinf(turn);
        float rx = fabsf(co) * hw + fabsf(si) * hh + shadow_pad;
        float ry = fabsf(si) * hw + fabsf(co) * hh + shadow_pad;
        float sx = -si * shadow_dy;
        float sy = co * shadow_dy;
        gw_clip_bounds(cx - rx + gw_minf(sx, 0), cy - ry + gw_minf(sy, 0), cx + rx + gw_maxf(sx, 0),
                       cy + ry + gw_maxf(sy, 0), w, h, &ix0, &iy0, &ix1, &iy1);
    } else {
        gw_clip_bounds(box.x - shadow_pad, box.y - shadow_pad, box.x + box.w + shadow_pad,
                       box.y + box.h + shadow_pad + shadow_dy, w, h, &ix0, &iy0, &ix1, &iy1);
    }
    if (ix0 >= ix1 || iy0 >= iy1) {
        return;
    }

    bool has_art = (atlas != NULL) && (slot >= 0) && (slot < GW_TRACKS);
    gw_rgb art_tint = sleeve ? (gw_rgb){228.0f, 214.0f, 198.0f} : (gw_rgb){190.0f, 208.0f, 224.0f};
    if (has_art) {
        gw_rgb a = gw_sample_atlas_slot(atlas, slot, 0.26f, 0.30f);
        gw_rgb b = gw_sample_atlas_slot(atlas, slot, 0.74f, 0.46f);
        gw_rgb c = gw_sample_atlas_slot(atlas, slot, 0.50f, 0.72f);
        art_tint.r = (a.r + b.r + c.r) * (1.0f / 3.0f);
        art_tint.g = (a.g + b.g + c.g) * (1.0f / 3.0f);
        art_tint.b = (a.b + b.b + c.b) * (1.0f / 3.0f);
    }

    float edge_k = gw_clampf(cover_edge, 0.0f, 2.0f);
    float tint_k = gw_clampf(cover_tint, 0.0f, 2.0f);
    float bleed_pad = gw_clampf((4.5f + 5.5f * act) * scale, 2.0f, shadow_pad);
    float inv_bp = 1.0f / fmaxf(bleed_pad, 1.0f);
    float bleed_strength =
        ((sleeve ? 0.08f : 0.14f) * tint_k + 0.26f * hover_mix + 0.34f * press_mix) * (0.35f + 0.65f * edge_k);
    float bleed_r = gw_lerpf(238.0f, art_tint.r, gw_minf(tint_k, 1.0f) * 0.65f);
    float bleed_g = gw_lerpf(218.0f, art_tint.g, gw_minf(tint_k, 1.0f) * 0.65f);
    float bleed_b = gw_lerpf(192.0f, art_tint.b, gw_minf(tint_k, 1.0f) * 0.65f);
    if (press_mix > 0.01f) {
        bleed_r = gw_lerpf(bleed_r, 255.0f, 0.45f * press_mix);
        bleed_g = gw_lerpf(bleed_g, 184.0f, 0.45f * press_mix);
        bleed_b = gw_lerpf(bleed_b, 92.0f, 0.45f * press_mix);
    }

    float ptr_dx = 0.0f, ptr_dy = 0.0f;
    bool track_ptr = has_ptr && act > 0.01f;
    if (track_ptr) {
        ptr_dx = gw_clampf((ptr_x - cx) / fmaxf(hw, 1.0f), -1.5f, 1.5f);
        ptr_dy = gw_clampf((ptr_y - cy) / fmaxf(hh, 1.0f), -1.5f, 1.5f);
    }

    float inset = sleeve ? 0.0f : bezel * 0.72f;
    float art_x0 = box.x + inset;
    float art_y0 = box.y + inset;
    float inner_w = fmaxf(box.w - 2.0f * inset, 1.0f);
    float inner_h = fmaxf(box.h - 2.0f * inset, 1.0f);
    float inv_iw = 1.0f / inner_w, inv_ih = 1.0f / inner_h, inv_sp = 1.0f / gw_maxf(shadow_pad, 1.0f);
    float inv_hw_b = 1.0f / gw_maxf(hw, 1.0f), inv_hh_b = 1.0f / gw_maxf(hh, 1.0f);
    float shadow_k = elevated ? 0.55f : (sleeve && is_main ? 0.48f : (0.36f + 0.08f * hover_mix));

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
    bool use_fast = !turned && has_art && (bx0 < bx1) && (by0 < by1);

    for (int y = iy0; y < iy1; ++y) {
        float row_y = (float)y + 0.5f;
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
        bool pure_shadow_row =
            !turned && (row_y < box.y - bleed_pad - 0.5f || row_y > box.y + box.h + bleed_pad + 0.5f);

        int x = ix0;
        while (x < ix1) {
            if (x == fx0 && fx0 < fx1) {
                gw_blit_atlas_span(row, fx0, fx1, atlas, slot, art_x0, inv_iw, (row_y - art_y0) * inv_ih);
                x = fx1;
                continue;
            }
            if (pure_shadow_row && x == sh_x0 && sh_x0 < sh_x1) {
                float s_sdf = fabsf(row_y - shadow_dy - cy) - hh;
                if (s_sdf < shadow_pad) {
                    float st = gw_clampf(1.0f - gw_maxf(s_sdf, 0.0f) * inv_sp, 0.0f, 1.0f);
                    gw_darken_span(row, sh_x0, sh_x1, st * st * shadow_k);
                }
                x = sh_x1;
                continue;
            }
            float px = (float)x + 0.5f;
            float py = row_y;
            if (turned) {
                float dx = px - cx;
                float dy = py - cy;
                px = cx + (co * dx + si * dy);
                py = cy + (co * dy - si * dx);
            }
            float sdf = gw_round_rect_sdf(px, py, cx, cy, hw, hh, cr);
            uint8_t *p = row + (size_t)x * 4u;

            if (sdf > 0.5f) {
                float s_sdf = gw_round_rect_sdf(px, py - shadow_dy, cx, cy, hw, hh, cr);
                if (s_sdf < shadow_pad) {
                    float st = gw_clampf(1.0f - gw_maxf(s_sdf, 0.0f) * inv_sp, 0.0f, 1.0f);
                    gw_darken_span(row, x, x + 1, st * st * shadow_k);
                }
                if (bleed_strength > 0.005f && sdf < bleed_pad) {
                    float bt = 1.0f - sdf * inv_bp;
                    float bg_a = bt * bt * bleed_strength;
                    if (track_ptr) {
                        float dx = (px - cx) * inv_hw_b;
                        float dy = (py - cy) * inv_hh_b;
                        float align = gw_clampf(0.55f + 0.45f * (dx * ptr_dx + dy * ptr_dy), 0.25f, 1.35f);
                        bg_a *= align;
                    }
                    gw_add_px(p, bleed_r * bg_a, bleed_g * bg_a, bleed_b * bg_a);
                }
                ++x;
                continue;
            }

            float cov = gw_clampf(0.5f - sdf, 0.0f, 1.0f);
            float u_art = (px - art_x0) * inv_iw;
            float v_art = (py - art_y0) * inv_ih;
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

            if (bezel > 0.0f && sdf > -bezel && (edge_k > 0.001f || act > 0.001f)) {
                float bt = gw_clampf(1.0f + sdf / bezel, 0.0f, 1.0f);
                float dx = (px - cx) * inv_hw_b;
                float dy = (py - cy) * inv_hh_b;
                float diag = -0.65f * dx - 0.75f * dy;
                float ptr_spot = 0.0f;
                if (track_ptr) {
                    float pd2 = (dx - ptr_dx) * (dx - ptr_dx) + (dy - ptr_dy) * (dy - ptr_dy);
                    ptr_spot = act / (1.0f + pd2 * 2.2f);
                }
                if (sleeve) {
                    float rim_a = gw_clampf((0.16f * edge_k + (elevated ? 0.20f : 0.0f) + 0.42f * hover_mix +
                                             0.52f * press_mix + 0.28f * ptr_spot) *
                                                bt,
                                            0.0f, 0.92f);
                    float hi = 225.0f + 25.0f * gw_clampf(diag, -1.0f, 1.0f) + 24.0f * ptr_spot;
                    float tr = gw_lerpf(hi, bleed_r, 0.30f * gw_minf(tint_k, 1.0f));
                    float tg = gw_lerpf(hi * 0.96f, bleed_g, 0.30f * gw_minf(tint_k, 1.0f));
                    float tb = gw_lerpf(hi * 0.90f, bleed_b, 0.30f * gw_minf(tint_k, 1.0f));
                    c.r = gw_lerpf(c.r, tr, rim_a);
                    c.g = gw_lerpf(c.g, tg, rim_a);
                    c.b = gw_lerpf(c.b, tb, rim_a);
                } else {
                    float ridge = 1.0f - fabsf(bt * 2.0f - 1.0f);
                    float corner = gw_clampf(fabsf(dx) * fabsf(dy) * 1.4f, 0.0f, 1.0f);
                    float spec =
                        gw_clampf(0.42f + 0.40f * fabsf(diag) + 0.35f * corner + 0.32f * hover_mix + 0.42f * ptr_spot,
                                  0.0f, 1.0f);
                    float base_gr = gw_lerpf(115.0f, 255.0f, spec) + (elevated ? 25.0f : 0.0f);
                    float base_gg = gw_lerpf(125.0f, 245.0f, spec) + (elevated ? 15.0f : 0.0f);
                    float base_gb = gw_lerpf(138.0f, 238.0f, spec);
                    float tint_mix = gw_clampf(0.32f * tint_k, 0.0f, 0.65f);
                    float glass_r = gw_lerpf(base_gr, gw_minf(art_tint.r * 1.25f + 30.0f, 255.0f), tint_mix);
                    float glass_g = gw_lerpf(base_gg, gw_minf(art_tint.g * 1.25f + 30.0f, 255.0f), tint_mix);
                    float glass_b = gw_lerpf(base_gb, gw_minf(art_tint.b * 1.25f + 30.0f, 255.0f), tint_mix);
                    if (press_mix > 0.01f) {
                        glass_r = gw_lerpf(glass_r, 255.0f, 0.40f * press_mix);
                        glass_g = gw_lerpf(glass_g, 195.0f, 0.40f * press_mix);
                        glass_b = gw_lerpf(glass_b, 110.0f, 0.40f * press_mix);
                    }
                    float bevel_a =
                        (0.34f + 0.44f * ridge + (bt > 0.80f ? 0.18f : 0.0f)) * gw_clampf(edge_k, 0.0f, 1.35f) +
                        (0.24f * hover_mix + 0.30f * press_mix) * bt;
                    float ba = gw_clampf(bevel_a, 0.0f, 0.90f);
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

/* Soft material-native radial/sheen response for icon and text controls (no generic grey hover rectangles). */
static void gw_draw_action_glow(int w, int h, gw_rect box, float mix, bool is_press, bool sleeve, float orb_amber,
                                float scale, uint8_t *out) {
    if (!gw_rect_valid(box) || mix <= 0.002f || box.w >= 0.5f * (float)w) {
        return;
    }
    float cx = box.x + 0.5f * box.w;
    float cy = box.y + 0.5f * box.h;
    float amber_c = gw_clampf(orb_amber, 0.0f, 1.5f);
    float r_col = is_press ? 255.0f : (sleeve ? 245.0f : 230.0f);
    float g_col = is_press ? gw_lerpf(210.0f, 174.0f, gw_minf(amber_c, 1.0f)) : (sleeve ? 228.0f : 236.0f);
    float b_col = is_press ? gw_lerpf(165.0f, 76.0f, gw_minf(amber_c, 1.0f)) : (sleeve ? 206.0f : 248.0f);

    bool wide_text = box.w > box.h * 1.65f;
    if (wide_text) {
        float rx = 0.52f * box.w;
        float ry = 0.45f * box.h;
        int ix0, iy0, ix1, iy1;
        gw_clip_bounds(cx - rx, cy - ry, cx + rx, cy + ry, w, h, &ix0, &iy0, &ix1, &iy1);
        float inv_rx = 1.0f / fmaxf(rx, 1.0f);
        float inv_ry = 1.0f / fmaxf(ry, 1.0f);
        float gain = mix * (is_press ? 0.16f : 0.09f);
        for (int y = iy0; y < iy1; ++y) {
            float dy = (((float)y + 0.5f) - cy) * inv_ry;
            float dy2 = dy * dy;
            uint8_t *row = out + (size_t)y * (size_t)w * 4u;
            for (int x = ix0; x < ix1; ++x) {
                float dx = (((float)x + 0.5f) - cx) * inv_rx;
                float d2 = dx * dx + dy2;
                if (d2 >= 1.0f) {
                    continue;
                }
                float g = (1.0f - d2) * (1.0f - d2) * gain;
                gw_add_px(row + (size_t)x * 4u, r_col * g, g_col * g, b_col * g);
            }
        }
        return;
    }

    float rad = 0.52f * fminf(box.w, box.h);
    if (rad < 2.0f) {
        return;
    }
    float inv_r = 1.0f / rad;
    float r2_lim = rad * rad;
    int ix0, iy0, ix1, iy1;
    gw_clip_bounds(cx - rad, cy - rad, cx + rad, cy + rad, w, h, &ix0, &iy0, &ix1, &iy1);
    float gain = mix * (is_press ? 0.24f : 0.13f);
    float rim_w = gw_clampf(1.2f * scale, 0.8f, 2.4f) * inv_r;
    for (int y = iy0; y < iy1; ++y) {
        float dy = ((float)y + 0.5f) - cy;
        float dy2 = dy * dy;
        uint8_t *row = out + (size_t)y * (size_t)w * 4u;
        for (int x = ix0; x < ix1; ++x) {
            float dx = ((float)x + 0.5f) - cx;
            float d2 = dx * dx + dy2;
            if (d2 >= r2_lim) {
                continue;
            }
            float u = sqrtf(d2) * inv_r;
            float core = (1.0f - u * u) * (1.0f - u * u) * gain;
            float ring = 0.0f;
            if (is_press && u > 0.72f) {
                float dr = fabsf(u - 0.88f) / fmaxf(rim_w, 0.06f);
                ring = (mix * 0.28f) / (1.0f + dr * dr);
            }
            float w_a = core + ring;
            gw_add_px(row + (size_t)x * 4u, r_col * w_a, g_col * w_a, b_col * w_a);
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

static bool gw_is_button_action(int action) {
    return action == GW_EXIT || action == GW_SWITCH || action == GW_MOTION || action == GW_QUEUE || action == GW_LIKE ||
           action == GW_SHUFFLE || action == GW_PREVIOUS || action == GW_FORWARD || action == GW_REPEAT;
}

bool gw_software(int w, int h, const gw_uniforms *u, const uint8_t *overlay, const uint8_t *atlas, uint8_t *out) {
    if (w <= 0 || h <= 0 || u == NULL || out == NULL) {
        return false;
    }
    if ((uint64_t)w > (uint64_t)SIZE_MAX / 4u || (uint64_t)h > ((uint64_t)SIZE_MAX / 4u) / (uint64_t)w) {
        return false;
    }

    gw_ext ext = gw_read_ext(u);
    int finish = (int)gw_clampf(gw_finite(u->params[136][3], 0) + .5f, 0, 3);

    float scale = gw_finite(u->params[GW_SIZE][2], 0.0f);
    if (scale <= 0.0f) {
        scale = gw_clampf(fminf((float)w / 1672.0f, (float)h / 941.0f), 0.25f, 4.0f);
    } else {
        scale = gw_clampf(scale, 0.20f, 8.0f);
    }
    float ambient = gw_finite(u->params[GW_SIZE][3], 0.0f);

    float pos = gw_clampf(gw_finite(u->params[GW_STATE][0], 0.0f), 0.0f, 1.0f);
    float volume = gw_clampf(gw_finite(u->params[GW_STATE][1], 0.0f), 0.0f, 1.0f);
    bool playing = gw_finite(u->params[GW_STATE][2], 0.0f) > 0.5f;
#ifdef GW_SINGLE_STYLE
    const float style = GW_SINGLE_STYLE;
#else
    const float style = gw_finite(u->params[GW_STATE][3], 0);
#endif
    bool sleeve = style >= .5f;

    gw_rect wave_box = gw_read_rect(u, GW_WAVE_BOX);
    gw_rect track_box = gw_read_rect(u, GW_TRACK_BOX);
    gw_rect main_art = gw_read_rect(u, GW_MAIN_ART);
    gw_rect play_box = gw_read_rect(u, GW_PLAY_BOX);
    gw_rect vol_box = gw_read_rect(u, GW_VOLUME_BOX);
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
    bool play_enabled = gw_finite(u->params[GW_AVAILABLE][0], 0.0f) > 0.5f;

    /* A zero-initialized material block uses the control boxes for interaction feedback. */
    float play_hover = ext.has_materials ? (ext.hover_action == GW_TOGGLE ? ext.hover_mix : 0.0f)
                                         : (gw_rects_overlap(hover_box, play_box) ? 1.0f : 0.0f);
    float play_press = ext.has_materials ? (ext.held_action == GW_TOGGLE ? ext.press_mix : 0.0f)
                                         : (gw_rects_overlap(press_box, play_box) ? 1.0f : 0.0f);
    float vol_hover = ext.has_materials ? (ext.hover_action == GW_VOLUME ? ext.hover_mix : 0.0f)
                                        : (gw_rects_overlap(hover_box, vol_box) ? 1.0f : 0.0f);
    float vol_press = ext.has_materials ? (ext.held_action == GW_VOLUME ? ext.press_mix : 0.0f)
                                        : (gw_rects_overlap(press_box, vol_box) ? 1.0f : 0.0f);
    float seek_hover = ext.has_materials ? (ext.hover_action == GW_SEEK ? ext.hover_mix : 0.0f)
                                         : (gw_rects_overlap(hover_box, track_box) ? 1.0f : 0.0f);
    float seek_press = ext.has_materials ? (ext.held_action == GW_SEEK ? ext.press_mix : (seeking ? 1.0f : 0.0f))
                                         : (seeking ? 1.0f : 0.0f);

    gw_rgb warm_pool = gw_rgb_lerp((gw_rgb){0.95f, 0.48f, 0.10f}, accent, 0.20f * accent_power);
    warm_pool = gw_lamp(u, 122, warm_pool);
    gw_rgb cool_pool = gw_lamp(u, 123, (gw_rgb){0.12f, 0.64f, 0.80f});

    /* 1. Background pass */
    if (style == GW_AURORA) {
        gw_soft_aurora(w, h, u, out);
    } else if (sleeve) {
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
        gw_rgb base_acc = {0.54f, 0.45f, 0.37f};
        sctx.accent = base_acc;
        sctx.glow_scale = 0.35f + 0.65f * ext.cover_tint;
        if (has_current && atlas) {
            gw_rgb a = gw_sample_atlas_slot(atlas, 0, .34f, .30f);
            gw_rgb b = gw_sample_atlas_slot(atlas, 0, .76f, .49f);
            gw_rgb c = gw_sample_atlas_slot(atlas, 0, .54f, .68f);
            gw_rgb rgb = gw_rgb_lerp(gw_rgb_lerp(a, b, .55f), c, .38f);
            gw_rgb sampled = {rgb.r / 255.f, rgb.g / 255.f, rgb.b / 255.f};
            sctx.accent = gw_rgb_lerp(base_acc, sampled, gw_clampf(ext.cover_tint, 0.0f, 1.0f));
        }
        if (style == GW_GROOVE) {
            sctx.glow_scale *= .25f;
            sctx.accent = gw_rgb_lerp((gw_rgb){.45f, .5f, .62f}, sctx.accent, .35f);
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
        gctx.has_play = !finish && play_enabled && gw_rect_valid(play_box);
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
        gctx.refl_gain = ext.reflection;
        gctx.caustic_gain = ext.caustic * (0.4f + 0.6f * ext.orb_amber);
        gctx.warm = warm_pool;
        gctx.cool = cool_pool;
        gw_draw_bg_glass(w, h, &gctx, out);
    }

    /* 2. Glass fins, seek lens + beam, live Solstice water reflection pool & dynamic play caustic (GW_GLASS only) */
    if (!sleeve) {
        gw_draw_fins(w, h, u, split_x, accent, accent_power, out);
        if (has_lens) {
            gw_draw_lens_and_beam(w, h, lens_x, lens_y, lens_r, seeking, seek_hover, ext.seek_mag, track_box, scale,
                                  out);
        }
        gw_draw_water_pool(w, h, wave_y, track_box, footer_box, play_box, lens_x, lens_r, has_lens, split_x, ambient,
                           scale, &ext, reduced, warm_pool, cool_pool, out);
        if (play_enabled && (finish == 1 || finish == 2)) {
            gw_cap_reflection(w, h, play_box, footer_box, finish, ext.play_disp, ambient, &ext, out);
        } else {
            gw_draw_play_caustic(w, h, play_box, footer_box, playing, play_enabled, play_hover, play_press,
                                 ext.play_disp, ext.play_age, ambient, scale, &ext, reduced, finish == 3, out);
        }
    }

    /* 5. Main cover (slot 0 or empty placeholder) */
    if (style == GW_GROOVE) {
        gw_soft_groove(w, h, u, atlas, out);
    } else {
        gw_draw_cover(w, h, main_art, atlas, has_current ? 0 : -1, scale, sleeve, true, false, ext.cover_edge,
                      ext.cover_tint, 0.0f, 0.0f, false, 0.0f, 0.0f, gw_finite(u->params[136][0], 0.0f), out);
    }
#if !defined(GW_SINGLE_LOUPE) || GW_SINGLE_LOUPE
    gw_loupe(w, h, u, out);
#endif
    gw_draw_footer_line(w, h, footer_box, sleeve, out);

    /* 3. Time track & volume rail + physical amber/glass bead (both Glasswave and Sleeve) */
    gw_draw_track(w, h, track_box, pos, scale, sleeve, accent, accent_power, seek_hover, seek_press, ext.orb_amber,
                  out);
    const float *bead = u->params[GW_VOLUME_MATERIAL];
    float bead_edge = bead[2] > .5f ? gw_clampf(gw_finite(bead[0], 1), 0, 2) : 1;
    float bead_tint = bead[2] > .5f ? gw_clampf(gw_finite(bead[1], 1), 0, 2) : ext.orb_amber;
    gw_draw_volume(w, h, vol_box, volume, scale, sleeve, ext.vol_enabled, vol_hover, vol_press, bead_tint, bead_edge,
                   ext.has_ptr, ext.ptr_x, ext.ptr_y, out);

    if (play_enabled && finish) {
        gw_key_face(w, h, play_box, finish, u, play_hover, gw_maxf(play_press, ext.play_disp), out);
    } else {
        gw_draw_play_orb(w, h, play_box, playing, play_hover, play_press, ext.play_disp, ext.play_age, ext.orb_amber,
                         ext.has_ptr, ext.ptr_x, ext.ptr_y, scale, sleeve, play_enabled, out);
    }

    if (u->params[137][2] > 0) {
        ext.cover_edge = gw_clampf(u->params[136][1], 0, 2);
        ext.cover_tint = gw_clampf(u->params[136][2], 0, 2);
    }
    /* 6. Upcoming covers (slots 1..upcoming_count) with drag offset, drop indicator & sleeve frame hover response */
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
        int slot_num = i + 1;
        float c_hover = ext.has_materials ? (ext.hover_slot == slot_num ? ext.hover_mix : 0.0f)
                                          : (gw_rects_overlap(hover_box, cbox) ? 1.0f : 0.0f);
        float c_press = ext.has_materials ? (ext.held_slot == slot_num ? ext.press_mix : 0.0f)
                                          : (gw_rects_overlap(press_box, cbox) ? 1.0f : 0.0f);
        gw_draw_cover(w, h, cbox, atlas, slot_num, scale, sleeve, false, false, ext.cover_edge, ext.cover_tint, c_hover,
                      c_press, ext.has_ptr, ext.ptr_x, ext.ptr_y, 0.0f, out);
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

    /* 7. Material-native button glow & keyboard focus ring (no generic grey hover rectangles) */
    if (ext.has_materials && gw_is_button_action(ext.hover_action) && ext.hover_mix > 0.002f) {
        gw_draw_action_glow(w, h, hover_box, ext.hover_mix, false, sleeve, ext.orb_amber, scale, out);
    }
    if (ext.has_materials && gw_is_button_action(ext.held_action) && ext.press_mix > 0.002f) {
        gw_draw_action_glow(w, h, press_box, ext.press_mix, true, sleeve, ext.orb_amber, scale, out);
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
        gw_draw_cover(w, h, dbox, atlas, drag_idx + 1, scale, sleeve, false, true, ext.cover_edge, ext.cover_tint,
                      0.45f, 0.35f, false, 0.0f, 0.0f, 0.0f, out);
    }

    return true;
}
