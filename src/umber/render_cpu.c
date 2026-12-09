#include "render_cpu.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb.h>
#include <hb-ft.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

enum {
    CPU_MAX_FACES = 48,
    GLYPH_CACHE_SLOTS = 2048,
    CPU_MAX_IMAGES = 512,
};

typedef struct cpu_image_entry {
    int width;
    int height;
    uint8_t *rgba;
} cpu_image_entry;

typedef struct cpu_face_entry {
    FT_Face ft_face;
    int family;
    int weight;
    uint16_t group;
    int current_px;
    float strike_scale;
    hb_font_t *hb_font;
} cpu_face_entry;

typedef struct glyph_entry {
    uint64_t key; /* packed: face_idx(8) | px(16) | glyph_id(32) */
    bool used;
    bool is_color;
    int width;
    int height;
    int left;
    int top;
    uint8_t *bitmap;
} glyph_entry;

struct mzt_cpu_raster {
    FT_Library ft;
    cpu_face_entry faces[CPU_MAX_FACES];
    int face_count;
    hb_buffer_t *hb_buf;
    glyph_entry cache[GLYPH_CACHE_SLOTS];
    cpu_image_entry images[CPU_MAX_IMAGES + 1];
};

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline void unpack_rgba(uint32_t c, uint8_t out[4]) {
    out[0] = (uint8_t)(c & 0xFFU);
    out[1] = (uint8_t)((c >> 8) & 0xFFU);
    out[2] = (uint8_t)((c >> 16) & 0xFFU);
    out[3] = (uint8_t)((c >> 24) & 0xFFU);
}

static inline void blend_pixel(uint8_t *dst, uint8_t sr, uint8_t sg, uint8_t sb, uint32_t sa) {
    if (sa == 0U) return;
    if (sa >= 255U) {
        dst[0] = sr;
        dst[1] = sg;
        dst[2] = sb;
        dst[3] = 255U;
        return;
    }
    uint32_t inv = 255U - sa;
    dst[0] = (uint8_t)((sr * sa + dst[0] * inv + 127U) / 255U);
    dst[1] = (uint8_t)((sg * sa + dst[1] * inv + 127U) / 255U);
    dst[2] = (uint8_t)((sb * sa + dst[2] * inv + 127U) / 255U);
    uint32_t out_a = sa + (dst[3] * inv + 127U) / 255U;
    dst[3] = (uint8_t)(out_a > 255U ? 255U : out_a);
}

static inline float sd_rounded_box(float px, float py, float bx, float by, const float r[4]) {
    /* Quadrant corner radius: r[0]=TL, r[1]=TR, r[2]=BR, r[3]=BL */
    float rad;
    if (px >= 0.0f) {
        rad = (py < 0.0f) ? r[1] : r[2];
    } else {
        rad = (py < 0.0f) ? r[0] : r[3];
    }
    float max_r = bx < by ? bx : by;
    if (rad > max_r) rad = max_r;
    if (rad < 0.0f) rad = 0.0f;

    float qx = fabsf(px) - bx + rad;
    float qy = fabsf(py) - by + rad;
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float inside = qx > qy ? qx : qy;
    if (inside > 0.0f) inside = 0.0f;
    return sqrtf(ox * ox + oy * oy) + inside - rad;
}

static void intersect_clip(const umber_frame *frame, uint16_t clip_idx, int w, int h,
                           int *x0, int *y0, int *x1, int *y1) {
    int cx0 = 0, cy0 = 0, cx1 = w, cy1 = h;
    if (clip_idx > 0U && frame->clips != NULL && (uint32_t)clip_idx <= frame->clip_count) {
        const int32_t *cl = &frame->clips[(size_t)(clip_idx - 1U) * 4U];
        if (cl[0] > cx0) cx0 = cl[0];
        if (cl[1] > cy0) cy0 = cl[1];
        if (cl[0] + cl[2] < cx1) cx1 = cl[0] + cl[2];
        if (cl[1] + cl[3] < cy1) cy1 = cl[1] + cl[3];
    }
    if (*x0 < cx0) *x0 = cx0;
    if (*y0 < cy0) *y0 = cy0;
    if (*x1 > cx1) *x1 = cx1;
    if (*y1 > cy1) *y1 = cy1;
}

static void draw_fill_or_gradient(uint8_t *rgba, int w, int h, const umber_frame *frame,
                                  const umber_command *cmd, bool is_grad) {
    if (cmd->w <= 0.0f || cmd->h <= 0.0f) return;
    int x0 = (int)floorf(cmd->x);
    int y0 = (int)floorf(cmd->y);
    int x1 = (int)ceilf(cmd->x + cmd->w);
    int y1 = (int)ceilf(cmd->y + cmd->h);
    intersect_clip(frame, cmd->clip, w, h, &x0, &y0, &x1, &y1);
    if (x0 >= x1 || y0 >= y1) return;

    uint8_t c0[4], c1[4];
    unpack_rgba(cmd->colour, c0);
    unpack_rgba(cmd->colour2, c1);

    bool sharp = (cmd->radii[0] <= 0.01f && cmd->radii[1] <= 0.01f &&
                  cmd->radii[2] <= 0.01f && cmd->radii[3] <= 0.01f);

    if (!is_grad && sharp && cmd->x == floorf(cmd->x) && cmd->y == floorf(cmd->y) &&
        cmd->w == floorf(cmd->w) && cmd->h == floorf(cmd->h)) {
        if (c0[3] == 255U) {
            uint32_t packed = cmd->colour;
            for (int y = y0; y < y1; ++y) {
                uint32_t *row = (uint32_t *)(void *)(rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4U);
                int count = x1 - x0;
                for (int i = 0; i < count; ++i) {
                    row[i] = packed;
                }
            }
        } else if (c0[3] > 0U) {
            for (int y = y0; y < y1; ++y) {
                uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4U;
                for (int x = x0; x < x1; ++x, p += 4) {
                    blend_pixel(p, c0[0], c0[1], c0[2], c0[3]);
                }
            }
        }
        return;
    }

    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;

    float gdx = 1.0f, gdy = 0.0f, ginv = 1.0f;
    if (is_grad) {
        float rad = cmd->p[0] * (float)(M_PI / 180.0);
        gdx = cosf(rad);
        gdy = sinf(rad);
        float span = fabsf(gdx) * cmd->w + fabsf(gdy) * cmd->h;
        ginv = span > 1e-4f ? (1.0f / span) : 0.0f;
    }

    for (int y = y0; y < y1; ++y) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4U;
        for (int x = x0; x < x1; ++x, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float d = sd_rounded_box(px, py, hx, hy, cmd->radii);
            float cov = clampf(0.5f - d, 0.0f, 1.0f);
            if (cov <= 0.0f) continue;

            uint8_t r, g, b, a;
            if (is_grad) {
                float t = clampf((px * gdx + py * gdy) * ginv + 0.5f, 0.0f, 1.0f);
                r = (uint8_t)(c0[0] + (c1[0] - c0[0]) * t + 0.5f);
                g = (uint8_t)(c0[1] + (c1[1] - c0[1]) * t + 0.5f);
                b = (uint8_t)(c0[2] + (c1[2] - c0[2]) * t + 0.5f);
                a = (uint8_t)(c0[3] + (c1[3] - c0[3]) * t + 0.5f);
            } else {
                r = c0[0]; g = c0[1]; b = c0[2]; a = c0[3];
            }
            uint32_t sa = (uint32_t)((float)a * cov + 0.5f);
            blend_pixel(p, r, g, b, sa);
        }
    }
}

static void draw_border(uint8_t *rgba, int w, int h, const umber_frame *frame, const umber_command *cmd) {
    float bw = cmd->p[0];
    if (cmd->w <= 0.0f || cmd->h <= 0.0f || bw <= 0.0f) return;
    int x0 = (int)floorf(cmd->x);
    int y0 = (int)floorf(cmd->y);
    int x1 = (int)ceilf(cmd->x + cmd->w);
    int y1 = (int)ceilf(cmd->y + cmd->h);
    intersect_clip(frame, cmd->clip, w, h, &x0, &y0, &x1, &y1);
    if (x0 >= x1 || y0 >= y1) return;

    uint8_t c0[4], c1[4];
    unpack_rgba(cmd->colour, c0);
    unpack_rgba(cmd->colour2, c1);
    bool grad = cmd->p[2] > 0.5f;
    float rad = cmd->p[1] * (float)(M_PI / 180.0);
    float gdx = cosf(rad), gdy = sinf(rad);
    float span = fabsf(gdx) * cmd->w + fabsf(gdy) * cmd->h;
    float ginv = span > 1e-4f ? (1.0f / span) : 0.0f;

    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;

    for (int y = y0; y < y1; ++y) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4U;
        for (int x = x0; x < x1; ++x, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float d = sd_rounded_box(px, py, hx, hy, cmd->radii);
            /* Fast skip deep interior pixels */
            if (d < -(bw + 1.0f) || d > 1.0f) continue;
            float outer_cov = clampf(0.5f - d, 0.0f, 1.0f);
            float inner_cov = clampf(0.5f - (d + bw), 0.0f, 1.0f);
            float cov = outer_cov - inner_cov;
            if (cov <= 0.0f) continue;

            uint8_t r = c0[0], g = c0[1], b = c0[2], a = c0[3];
            if (grad) {
                float t = clampf((px * gdx + py * gdy) * ginv + 0.5f, 0.0f, 1.0f);
                r = (uint8_t)(c0[0] + (c1[0] - c0[0]) * t + 0.5f);
                g = (uint8_t)(c0[1] + (c1[1] - c0[1]) * t + 0.5f);
                b = (uint8_t)(c0[2] + (c1[2] - c0[2]) * t + 0.5f);
                a = (uint8_t)(c0[3] + (c1[3] - c0[3]) * t + 0.5f);
            }
            blend_pixel(p, r, g, b, (uint32_t)((float)a * cov + 0.5f));
        }
    }
}

static void draw_shadow(uint8_t *rgba, int w, int h, const umber_frame *frame, const umber_command *cmd) {
    if (cmd->w <= 0.0f || cmd->h <= 0.0f) return;
    float blur = cmd->p[0] > 0.0f ? cmd->p[0] : 1.0f;
    float sigma = blur * 0.5f;
    float pad = ceilf(sigma * 2.5f);

    int x0 = (int)floorf(cmd->x - pad);
    int y0 = (int)floorf(cmd->y - pad);
    int x1 = (int)ceilf(cmd->x + cmd->w + pad);
    int y1 = (int)ceilf(cmd->y + cmd->h + pad);
    intersect_clip(frame, cmd->clip, w, h, &x0, &y0, &x1, &y1);
    if (x0 >= x1 || y0 >= y1) return;

    uint8_t c0[4];
    unpack_rgba(cmd->colour, c0);
    if (c0[3] == 0U) return;

    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;
    float inv_s = 1.0f / (sigma * 1.41421356f);

    for (int y = y0; y < y1; ++y) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4U;
        for (int x = x0; x < x1; ++x, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float d = sd_rounded_box(px, py, hx, hy, cmd->radii);
            float cov = 0.5f * erfcf(d * inv_s);
            if (cov <= 0.002f) continue;
            blend_pixel(p, c0[0], c0[1], c0[2], (uint32_t)((float)c0[3] * cov + 0.5f));
        }
    }
}

static void draw_arc(uint8_t *rgba, int w, int h, const umber_frame *frame, const umber_command *cmd) {
    if (cmd->w <= 0.0f || cmd->h <= 0.0f || cmd->p[0] <= 0.0f) return;
    int x0 = (int)floorf(cmd->x);
    int y0 = (int)floorf(cmd->y);
    int x1 = (int)ceilf(cmd->x + cmd->w);
    int y1 = (int)ceilf(cmd->y + cmd->h);
    intersect_clip(frame, cmd->clip, w, h, &x0, &y0, &x1, &y1);
    if (x0 >= x1 || y0 >= y1) return;

    uint8_t c0[4];
    unpack_rgba(cmd->colour, c0);
    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float outer_r = (cmd->w < cmd->h ? cmd->w : cmd->h) * 0.5f;
    float inner_r = outer_r - cmd->p[0];
    if (inner_r < 0.0f) inner_r = 0.0f;
    float start_turn = cmd->p[1];
    float sweep_turn = cmd->p[2];

    for (int y = y0; y < y1; ++y) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4U;
        for (int x = x0; x < x1; ++x, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float dist = sqrtf(px * px + py * py);
            float cov = clampf(0.5f - (dist - outer_r), 0.0f, 1.0f) -
                        clampf(0.5f - (dist - inner_r), 0.0f, 1.0f);
            if (cov <= 0.0f) continue;
            if (sweep_turn < 0.999f) {
                float ang = atan2f(py, px) / (float)(2.0 * M_PI);
                float rel = ang - start_turn;
                rel = rel - floorf(rel);
                if (rel > sweep_turn) continue;
            }
            blend_pixel(p, c0[0], c0[1], c0[2], (uint32_t)((float)c0[3] * cov + 0.5f));
        }
    }
}

static void draw_image(const mzt_cpu_raster *r, uint8_t *rgba, int w, int h,
                       const umber_frame *frame, const umber_command *cmd) {
    if (cmd->w <= 0.0f || cmd->h <= 0.0f) return;
    if (cmd->ref < 1U || cmd->ref > (uint32_t)CPU_MAX_IMAGES) return;
    const cpu_image_entry *img = &r->images[cmd->ref];
    if (img->rgba == NULL || img->width <= 0 || img->height <= 0) return;

    int x0 = (int)floorf(cmd->x);
    int y0 = (int)floorf(cmd->y);
    int x1 = (int)ceilf(cmd->x + cmd->w);
    int y1 = (int)ceilf(cmd->y + cmd->h);
    intersect_clip(frame, cmd->clip, w, h, &x0, &y0, &x1, &y1);
    if (x0 >= x1 || y0 >= y1) return;

    uint8_t tint[4];
    unpack_rgba(cmd->colour, tint);
    if (tint[3] == 0U) return;

    bool sharp = (cmd->radii[0] <= 0.01f && cmd->radii[1] <= 0.01f &&
                  cmd->radii[2] <= 0.01f && cmd->radii[3] <= 0.01f);
    bool unit_tint = (tint[0] == 255U && tint[1] == 255U && tint[2] == 255U && tint[3] == 255U);

    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;
    float inv_w = (float)img->width / cmd->w;
    float inv_h = (float)img->height / cmd->h;
    int iw = img->width;
    int ih = img->height;
    int max_ix = iw - 1;
    int max_iy = ih - 1;
    const uint8_t *src = img->rgba;

    for (int y = y0; y < y1; ++y) {
        float py_abs = (float)y + 0.5f;
        float py = py_abs - cy;
        float sy = (py_abs - cmd->y) * inv_h - 0.5f;
        if (sy < 0.0f) sy = 0.0f;
        if (sy > (float)max_iy) sy = (float)max_iy;
        int iy0 = (int)floorf(sy);
        int iy1 = iy0 < max_iy ? (iy0 + 1) : max_iy;
        uint32_t wy1 = (uint32_t)lroundf((sy - (float)iy0) * 256.0f);
        uint32_t wy0 = 256U - wy1;

        const uint8_t *row0 = src + (size_t)iy0 * (size_t)iw * 4U;
        const uint8_t *row1 = src + (size_t)iy1 * (size_t)iw * 4U;
        uint8_t *dst = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4U;

        float y_edge_cov = 1.0f;
        if (sharp) {
            float dy = fabsf(py) - hy;
            y_edge_cov = clampf(0.5f - dy, 0.0f, 1.0f);
            if (y_edge_cov <= 0.0f) continue;
        }

        for (int x = x0; x < x1; ++x, dst += 4) {
            float px_abs = (float)x + 0.5f;
            float px = px_abs - cx;
            float cov;
            if (sharp) {
                float dx = fabsf(px) - hx;
                float xc = clampf(0.5f - dx, 0.0f, 1.0f);
                cov = xc < y_edge_cov ? xc : y_edge_cov;
            } else {
                float d = sd_rounded_box(px, py, hx, hy, cmd->radii);
                cov = clampf(0.5f - d, 0.0f, 1.0f);
            }
            if (cov <= 0.0f) continue;

            float sx = (px_abs - cmd->x) * inv_w - 0.5f;
            if (sx < 0.0f) sx = 0.0f;
            if (sx > (float)max_ix) sx = (float)max_ix;
            int ix0 = (int)floorf(sx);
            int ix1 = ix0 < max_ix ? (ix0 + 1) : max_ix;
            uint32_t wx1 = (uint32_t)lroundf((sx - (float)ix0) * 256.0f);
            uint32_t wx0 = 256U - wx1;

            const uint8_t *p00 = row0 + (size_t)ix0 * 4U;
            const uint8_t *p10 = row0 + (size_t)ix1 * 4U;
            const uint8_t *p01 = row1 + (size_t)ix0 * 4U;
            const uint8_t *p11 = row1 + (size_t)ix1 * 4U;

            uint32_t w00 = wx0 * wy0;
            uint32_t w10 = wx1 * wy0;
            uint32_t w01 = wx0 * wy1;
            uint32_t w11 = wx1 * wy1;

            uint32_t ta = (p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11 + 32768U) >> 16;
            if (ta == 0U) continue;
            uint32_t tr = (p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768U) >> 16;
            uint32_t tg = (p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768U) >> 16;
            uint32_t tb = (p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768U) >> 16;

            if (!unit_tint) {
                tr = (tr * tint[0] + 127U) / 255U;
                tg = (tg * tint[1] + 127U) / 255U;
                tb = (tb * tint[2] + 127U) / 255U;
                ta = (ta * tint[3] + 127U) / 255U;
                if (ta == 0U) continue;
            }
            uint32_t sa = (cov >= 0.999f) ? ta : (uint32_t)((float)ta * cov + 0.5f);
            blend_pixel(dst, (uint8_t)tr, (uint8_t)tg, (uint8_t)tb, sa);
        }
    }
}

bool mzt_cpu_raster_set_image(mzt_cpu_raster *r, uint32_t slot, int w, int h, const uint8_t *rgba) {
    if (r == NULL || slot < 1U || slot > (uint32_t)CPU_MAX_IMAGES || w <= 0 || h <= 0 || rgba == NULL) {
        return false;
    }
    size_t bytes = (size_t)w * (size_t)h * 4U;
    uint8_t *copy = (uint8_t *)malloc(bytes);
    if (copy == NULL) return false;
    memcpy(copy, rgba, bytes);
    free(r->images[slot].rgba);
    r->images[slot].rgba = copy;
    r->images[slot].width = w;
    r->images[slot].height = h;
    return true;
}

static int pick_face_idx(const mzt_cpu_raster *r, uint32_t family, int weight) {
    if (r->face_count <= 0) return -1;
    int best = -1;
    int best_score = 1000000;
    for (int i = 0; i < r->face_count; ++i) {
        int fam_pen = (r->faces[i].family == (int)family) ? 0 : 10000;
        int wt_pen = abs(r->faces[i].weight - weight);
        int score = fam_pen + wt_pen;
        if (score < best_score) {
            best_score = score;
            best = i;
        }
    }
    return best;
}

static bool ensure_face_px(cpu_face_entry *fe, int px) {
    if (fe == NULL || fe->ft_face == NULL) return false;
    if (fe->current_px == px) return true;
    if (FT_IS_SCALABLE(fe->ft_face)) {
        if (FT_Set_Pixel_Sizes(fe->ft_face, 0U, (FT_UInt)px) != 0) return false;
        fe->strike_scale = 1.0f;
    } else if (fe->ft_face->num_fixed_sizes > 0 && fe->ft_face->available_sizes != NULL) {
        int best = 0;
        int best_diff = abs((int)fe->ft_face->available_sizes[0].height - px);
        for (int si = 1; si < fe->ft_face->num_fixed_sizes; ++si) {
            int diff = abs((int)fe->ft_face->available_sizes[si].height - px);
            if (diff < best_diff) {
                best_diff = diff;
                best = si;
            }
        }
        if (FT_Select_Size(fe->ft_face, best) != 0) return false;
        float strike_h = fe->ft_face->size->metrics.y_ppem > 0
            ? (float)fe->ft_face->size->metrics.y_ppem
            : (float)fe->ft_face->available_sizes[best].height;
        fe->strike_scale = (strike_h > 0.5f) ? ((float)px / strike_h) : 1.0f;
    } else {
        return false;
    }
    hb_ft_font_changed(fe->hb_font);
    fe->current_px = px;
    return true;
}

static const glyph_entry *get_cached_glyph(mzt_cpu_raster *r, int face_idx, int px, uint32_t gid) {
    uint64_t key = ((uint64_t)(uint32_t)face_idx << 48) | ((uint64_t)(uint32_t)px << 32) | (uint64_t)gid;
    uint32_t slot = (uint32_t)((key * 11400714819323198485ULL) >> 53) & (GLYPH_CACHE_SLOTS - 1U);
    glyph_entry *e = &r->cache[slot];
    if (e->used && e->key == key) return e;

    cpu_face_entry *fe = &r->faces[face_idx];
    if (!ensure_face_px(fe, px)) return NULL;

    FT_Int32 load_flags = FT_IS_SCALABLE(fe->ft_face)
        ? (FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)
        : (FT_LOAD_COLOR | FT_LOAD_RENDER);
    if (FT_Load_Glyph(fe->ft_face, gid, load_flags) != 0) {
        return NULL;
    }

    free(e->bitmap);
    e->bitmap = NULL;
    e->is_color = false;
    FT_GlyphSlot g = fe->ft_face->glyph;
    int bw = (int)g->bitmap.width;
    int bh = (int)g->bitmap.rows;
    int pitch = g->bitmap.pitch;
    int abs_pitch = abs(pitch);
    if (bw > 0 && bh > 0 && g->bitmap.buffer != NULL) {
        if (g->bitmap.pixel_mode == FT_PIXEL_MODE_BGRA) {
            float sc = fe->strike_scale > 0.0f ? fe->strike_scale : 1.0f;
            int dw = (int)lroundf((float)bw * sc);
            int dh = (int)lroundf((float)bh * sc);
            if (dw < 1) dw = 1;
            if (dh < 1) dh = 1;
            e->bitmap = (uint8_t *)malloc((size_t)dw * (size_t)dh * 4U);
            if (e->bitmap == NULL) {
                e->used = false;
                return NULL;
            }
            for (int dy = 0; dy < dh; ++dy) {
                int sy = (int)floorf(((float)dy + 0.5f) * (float)bh / (float)dh);
                if (sy < 0) sy = 0;
                if (sy >= bh) sy = bh - 1;
                int src_row = pitch >= 0 ? sy : (bh - 1 - sy);
                const uint8_t *srow = g->bitmap.buffer + (size_t)src_row * (size_t)abs_pitch;
                uint8_t *drow = e->bitmap + (size_t)dy * (size_t)dw * 4U;
                for (int dx = 0; dx < dw; ++dx) {
                    int sx = (int)floorf(((float)dx + 0.5f) * (float)bw / (float)dw);
                    if (sx < 0) sx = 0;
                    if (sx >= bw) sx = bw - 1;
                    const uint8_t *sp = srow + (size_t)sx * 4U;
                    uint8_t a = sp[3];
                    uint8_t cr = sp[2], cg = sp[1], cb = sp[0];
                    if (a > 0U && a < 255U) {
                        uint32_t ur = ((uint32_t)cr * 255U + (uint32_t)a / 2U) / (uint32_t)a;
                        uint32_t ug = ((uint32_t)cg * 255U + (uint32_t)a / 2U) / (uint32_t)a;
                        uint32_t ub = ((uint32_t)cb * 255U + (uint32_t)a / 2U) / (uint32_t)a;
                        cr = (uint8_t)(ur > 255U ? 255U : ur);
                        cg = (uint8_t)(ug > 255U ? 255U : ug);
                        cb = (uint8_t)(ub > 255U ? 255U : ub);
                    }
                    drow[(size_t)dx * 4U + 0U] = cr;
                    drow[(size_t)dx * 4U + 1U] = cg;
                    drow[(size_t)dx * 4U + 2U] = cb;
                    drow[(size_t)dx * 4U + 3U] = a;
                }
            }
            e->is_color = true;
            e->width = dw;
            e->height = dh;
            e->left = (int)lroundf((float)g->bitmap_left * sc);
            e->top = (int)lroundf((float)g->bitmap_top * sc);
            e->key = key;
            e->used = true;
            return e;
        }
        e->bitmap = (uint8_t *)malloc((size_t)bw * (size_t)bh);
        if (e->bitmap == NULL) {
            e->used = false;
            return NULL;
        }
        if (g->bitmap.pixel_mode == FT_PIXEL_MODE_MONO) {
            for (int row = 0; row < bh; ++row) {
                int src_row = pitch >= 0 ? row : (bh - 1 - row);
                const uint8_t *srow = g->bitmap.buffer + (size_t)src_row * (size_t)abs_pitch;
                uint8_t *drow = e->bitmap + (size_t)row * (size_t)bw;
                for (int col = 0; col < bw; ++col) {
                    drow[col] = ((srow[col >> 3] >> (7 - (col & 7))) & 1U) ? 255U : 0U;
                }
            }
        } else {
            for (int row = 0; row < bh; ++row) {
                int src_row = pitch >= 0 ? row : (bh - 1 - row);
                memcpy(e->bitmap + (size_t)row * (size_t)bw,
                       g->bitmap.buffer + (size_t)src_row * (size_t)abs_pitch,
                       (size_t)bw);
            }
        }
    }
    e->key = key;
    e->used = true;
    e->width = bw;
    e->height = bh;
    e->left = g->bitmap_left;
    e->top = g->bitmap_top;
    return e;
}

static size_t decode_utf8_cp(const char *s, size_t avail, uint32_t *out_cp) {
    if (avail == 0U) {
        *out_cp = 0xFFFDu;
        return 0U;
    }
    unsigned char b0 = (unsigned char)s[0];
    if (b0 < 0x80U) {
        *out_cp = (uint32_t)b0;
        return 1U;
    }
    if ((b0 & 0xE0U) == 0xC0U && avail >= 2U) {
        unsigned char b1 = (unsigned char)s[1];
        if ((b1 & 0xC0U) == 0x80U) {
            uint32_t cp = ((uint32_t)(b0 & 0x1FU) << 6) | (uint32_t)(b1 & 0x3FU);
            if (cp >= 0x80U) {
                *out_cp = cp;
                return 2U;
            }
        }
    } else if ((b0 & 0xF0U) == 0xE0U && avail >= 3U) {
        unsigned char b1 = (unsigned char)s[1];
        unsigned char b2 = (unsigned char)s[2];
        if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U) {
            uint32_t cp = ((uint32_t)(b0 & 0x0FU) << 12) |
                          ((uint32_t)(b1 & 0x3FU) << 6) |
                          (uint32_t)(b2 & 0x3FU);
            if (cp >= 0x800U && (cp < 0xD800U || cp > 0xDFFFU)) {
                *out_cp = cp;
                return 3U;
            }
        }
    } else if ((b0 & 0xF8U) == 0xF0U && avail >= 4U) {
        unsigned char b1 = (unsigned char)s[1];
        unsigned char b2 = (unsigned char)s[2];
        unsigned char b3 = (unsigned char)s[3];
        if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U && (b3 & 0xC0U) == 0x80U) {
            uint32_t cp = ((uint32_t)(b0 & 0x07U) << 18) |
                          ((uint32_t)(b1 & 0x3FU) << 12) |
                          ((uint32_t)(b2 & 0x3FU) << 6) |
                          (uint32_t)(b3 & 0x3FU);
            if (cp >= 0x10000U && cp <= 0x10FFFFU) {
                *out_cp = cp;
                return 4U;
            }
        }
    }
    *out_cp = 0xFFFDu;
    return 1U;
}

static bool shared_script(hb_script_t script) {
    return script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED || script == HB_SCRIPT_UNKNOWN;
}

static bool same_shaping(hb_script_t a, hb_script_t b) {
    bool alpha_a = (a == HB_SCRIPT_LATIN || a == HB_SCRIPT_GREEK || a == HB_SCRIPT_CYRILLIC);
    bool alpha_b = (b == HB_SCRIPT_LATIN || b == HB_SCRIPT_GREEK || b == HB_SCRIPT_CYRILLIC);
    return a == b || (alpha_a && alpha_b);
}

/* Resolves CP's face index: primary face first, then previous run's face, then the
 * lowest higher-numbered family in the same font group (preferring closest weight). */
static int resolve_cp_face_idx(const mzt_cpu_raster *r, int primary_idx, int prev_idx,
                               int weight, uint32_t cp, bool inherited) {
    const cpu_face_entry *primary = &r->faces[primary_idx];
    if ((cp == 0x200DU || cp == 0x200CU) && prev_idx >= 0) {
        return prev_idx;
    }
    if (inherited && prev_idx >= 0 &&
        FT_Get_Char_Index(r->faces[prev_idx].ft_face, cp) != 0U) {
        return prev_idx;
    }
    if (FT_Get_Char_Index(primary->ft_face, cp) != 0U) {
        return primary_idx;
    }
    if (prev_idx >= 0 && prev_idx != primary_idx &&
        FT_Get_Char_Index(r->faces[prev_idx].ft_face, cp) != 0U) {
        return prev_idx;
    }

    int best = -1;
    int best_fam = 0;
    int best_wt_diff = 0;
    for (int i = 0; i < r->face_count; ++i) {
        const cpu_face_entry *cand = &r->faces[i];
        if (cand->group != primary->group || cand->family <= primary->family) {
            continue;
        }
        if (FT_Get_Char_Index(cand->ft_face, cp) == 0U) {
            continue;
        }
        int wt_diff = abs(cand->weight - weight);
        if (best < 0 || cand->family < best_fam ||
            (cand->family == best_fam && wt_diff < best_wt_diff)) {
            best = i;
            best_fam = cand->family;
            best_wt_diff = wt_diff;
        }
    }
    return best >= 0 ? best : primary_idx;
}

typedef struct cpu_run_iter {
    const mzt_cpu_raster *r;
    const char *text;
    size_t total_len;
    size_t pos;
    int primary_idx;
    int weight;
    hb_unicode_funcs_t *unicode;
    bool has_pending;
    int pend_fidx;
    hb_script_t pend_script;
    size_t pend_start;
    size_t pend_end;
} cpu_run_iter;

typedef struct cpu_text_run {
    int face_idx;
    size_t start;
    size_t end;
} cpu_text_run;

static void cpu_run_iter_init(cpu_run_iter *it, const mzt_cpu_raster *r,
                              const char *text, size_t total_len,
                              int primary_idx, int weight) {
    memset(it, 0, sizeof(*it));
    it->r = r;
    it->text = text;
    it->total_len = total_len;
    it->primary_idx = primary_idx;
    it->weight = weight;
    it->unicode = hb_unicode_funcs_get_default();
    it->pend_fidx = -1;
    it->pend_script = HB_SCRIPT_INVALID;
}

static bool cpu_run_iter_next(cpu_run_iter *it, cpu_text_run *out_run) {
    int run_fidx = -1;
    hb_script_t run_script = HB_SCRIPT_INVALID;
    size_t run_start = 0U;
    size_t run_end = 0U;

    if (it->has_pending) {
        run_fidx = it->pend_fidx;
        run_script = it->pend_script;
        run_start = it->pend_start;
        run_end = it->pend_end;
        it->has_pending = false;
    }

    while (it->pos < it->total_len) {
        size_t cp_start = it->pos;
        uint32_t cp = 0U;
        size_t step = decode_utf8_cp(it->text + it->pos, it->total_len - it->pos, &cp);
        if (step == 0U) break;
        it->pos += step;

        if (it->pos < it->total_len) {
            uint32_t sel = 0U;
            size_t sel_step = decode_utf8_cp(it->text + it->pos, it->total_len - it->pos, &sel);
            if (sel == 0xFE0Fu || sel == 0xFE0Eu) {
                it->pos += sel_step;
            }
        }

        hb_script_t script = hb_unicode_script(it->unicode, cp);
        int cp_fidx = resolve_cp_face_idx(it->r, it->primary_idx, run_fidx, it->weight, cp,
                                          script == HB_SCRIPT_INHERITED);

        bool joins = (run_fidx >= 0 && run_fidx == cp_fidx &&
                      (shared_script(script) || run_script == HB_SCRIPT_INVALID ||
                       same_shaping(run_script, script)));
        if (joins) {
            run_end = it->pos;
            if (run_script == HB_SCRIPT_INVALID && !shared_script(script)) {
                run_script = script;
            }
            continue;
        }

        if (run_fidx >= 0 && run_end > run_start) {
            it->has_pending = true;
            it->pend_fidx = cp_fidx;
            it->pend_script = shared_script(script) ? HB_SCRIPT_INVALID : script;
            it->pend_start = cp_start;
            it->pend_end = it->pos;
            out_run->face_idx = run_fidx;
            out_run->start = run_start;
            out_run->end = run_end;
            return true;
        }

        run_fidx = cp_fidx;
        run_script = shared_script(script) ? HB_SCRIPT_INVALID : script;
        run_start = cp_start;
        run_end = it->pos;
    }

    if (run_fidx >= 0 && run_end > run_start) {
        out_run->face_idx = run_fidx;
        out_run->start = run_start;
        out_run->end = run_end;
        return true;
    }
    return false;
}

static bool draw_text_run(mzt_cpu_raster *r, uint8_t *rgba, int w,
                          int x0, int y0, int x1, int y1,
                          int face_idx, int px, const char *run_text, size_t run_len,
                          float baseline, const uint8_t c[4], float *io_pen_x) {
    if (run_len == 0U) return true;
    cpu_face_entry *fe = &r->faces[face_idx];
    if (!ensure_face_px(fe, px)) return true;
    float sc = fe->strike_scale > 0.0f ? fe->strike_scale : 1.0f;

    hb_buffer_clear_contents(r->hb_buf);
    hb_buffer_add_utf8(r->hb_buf, run_text, (int)run_len, 0U, (int)run_len);
    hb_buffer_guess_segment_properties(r->hb_buf);
    hb_shape(fe->hb_font, r->hb_buf, NULL, 0U);

    unsigned int count = 0U;
    hb_glyph_info_t *infos = hb_buffer_get_glyph_infos(r->hb_buf, &count);
    hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(r->hb_buf, &count);

    float pen_x = *io_pen_x;
    for (unsigned int i = 0U; i < count; ++i) {
        uint32_t gid = infos[i].codepoint;
        float gx = pen_x + ((float)pos[i].x_offset / 64.0f) * sc;
        float gy = baseline - ((float)pos[i].y_offset / 64.0f) * sc;
        pen_x += ((float)pos[i].x_advance / 64.0f) * sc;

        if (gx > (float)x1 + 16.0f) {
            *io_pen_x = pen_x;
            return false;
        }

        const glyph_entry *ge = get_cached_glyph(r, face_idx, px, gid);
        if (ge == NULL || ge->bitmap == NULL || ge->width <= 0 || ge->height <= 0) continue;

        int dst_x = (int)floorf(gx) + ge->left;
        int dst_y = (int)floorf(gy) - ge->top;

        int rx0 = dst_x < x0 ? (x0 - dst_x) : 0;
        int ry0 = dst_y < y0 ? (y0 - dst_y) : 0;
        int rx1 = (dst_x + ge->width > x1) ? (x1 - dst_x) : ge->width;
        int ry1 = (dst_y + ge->height > y1) ? (y1 - dst_y) : ge->height;
        if (rx0 >= rx1 || ry0 >= ry1) continue;

        if (ge->is_color) {
            for (int row = ry0; row < ry1; ++row) {
                const uint8_t *src = ge->bitmap + ((size_t)row * (size_t)ge->width + (size_t)rx0) * 4U;
                uint8_t *dst = rgba + ((size_t)(dst_y + row) * (size_t)w + (size_t)(dst_x + rx0)) * 4U;
                for (int col = rx0; col < rx1; ++col, src += 4, dst += 4) {
                    if (src[3] == 0U) continue;
                    uint32_t sa = (c[3] == 255U)
                        ? (uint32_t)src[3]
                        : (((uint32_t)c[3] * (uint32_t)src[3] + 127U) / 255U);
                    blend_pixel(dst, src[0], src[1], src[2], sa);
                }
            }
        } else {
            for (int row = ry0; row < ry1; ++row) {
                const uint8_t *src = ge->bitmap + (size_t)row * (size_t)ge->width + (size_t)rx0;
                uint8_t *dst = rgba + ((size_t)(dst_y + row) * (size_t)w + (size_t)(dst_x + rx0)) * 4U;
                for (int col = rx0; col < rx1; ++col, ++src, dst += 4) {
                    uint8_t cov = *src;
                    if (cov == 0U) continue;
                    uint32_t sa = (c[3] == 255U)
                        ? (uint32_t)cov
                        : (((uint32_t)c[3] * (uint32_t)cov + 127U) / 255U);
                    blend_pixel(dst, c[0], c[1], c[2], sa);
                }
            }
        }
    }

    *io_pen_x = pen_x;
    return pen_x <= (float)x1 + 16.0f;
}

static void draw_text(mzt_cpu_raster *r, uint8_t *rgba, int w, int h,
                      const umber_frame *frame, const umber_command *cmd) {
    if (cmd->text == NULL || cmd->length == 0U || r->face_count <= 0) return;

    uint8_t c[4];
    unpack_rgba(cmd->colour, c);
    if (c[3] == 0U) return;

    int px = (int)lroundf(cmd->p[0]);
    if (px < 6) px = 6;
    if (px > 256) px = 256;
    int weight = cmd->p[1] > 0.0f ? (int)lroundf(cmd->p[1]) : 400;

    int primary_idx = pick_face_idx(r, cmd->ref, weight);
    if (primary_idx < 0) return;

    int x0 = (int)floorf(cmd->x);
    int y0 = (int)floorf(cmd->y);
    int x1 = (int)ceilf(cmd->x + cmd->w);
    int y1 = (int)ceilf(cmd->y + cmd->h);
    intersect_clip(frame, cmd->clip, w, h, &x0, &y0, &x1, &y1);
    if (x0 >= x1 || y0 >= y1) return;

    cpu_face_entry *primary_fe = &r->faces[primary_idx];
    if (!ensure_face_px(primary_fe, px)) return;

    float asc = (float)primary_fe->ft_face->size->metrics.ascender / 64.0f;
    float desc = (float)primary_fe->ft_face->size->metrics.descender / 64.0f;
    float line_h = asc - desc;
    float baseline = floorf(cmd->y + (cmd->h - line_h) * 0.5f + asc);
    float pen_x = floorf(cmd->x);

    cpu_run_iter it;
    cpu_run_iter_init(&it, r, cmd->text, (size_t)cmd->length, primary_idx, weight);
    cpu_text_run run;
    while (cpu_run_iter_next(&it, &run)) {
        if (!draw_text_run(r, rgba, w, x0, y0, x1, y1, run.face_idx, px,
                           cmd->text + run.start, run.end - run.start,
                           baseline, c, &pen_x)) {
            return;
        }
    }
}

static int clamp_text_px(float size) {
    int px = (int)lroundf(size);
    if (px < 6) px = 6;
    if (px > 256) px = 256;
    return px;
}

static float primary_line_height(mzt_cpu_raster *r, int primary_idx, int px) {
    cpu_face_entry *fe = &r->faces[primary_idx];
    if (!ensure_face_px(fe, px)) return (float)px * 1.2f;
    float asc = (float)fe->ft_face->size->metrics.ascender / 64.0f;
    float desc = (float)fe->ft_face->size->metrics.descender / 64.0f;
    float lh = asc - desc;
    return lh > 1.0f ? lh : (float)px * 1.2f;
}

typedef struct cpu_cluster_span {
    float vis_x0;
    float vis_x1;
    uint32_t byte_start;
    uint32_t byte_end;
    bool rtl;
} cpu_cluster_span;

typedef bool (*cpu_cluster_cb)(const cpu_cluster_span *cl, void *ud);

/* Streams visual left-to-right shaped cluster spans across all multi-script runs. */
static float cpu_walk_shaped_clusters(mzt_cpu_raster *r, const char *text, uint32_t length,
                                      int px, int weight, int primary_idx,
                                      cpu_cluster_cb cb, void *ud) {
    float pen_x = 0.0f;
    if (text == NULL || length == 0U) return 0.0f;

    cpu_run_iter it;
    cpu_run_iter_init(&it, r, text, (size_t)length, primary_idx, weight);
    cpu_text_run run;
    while (cpu_run_iter_next(&it, &run)) {
        cpu_face_entry *fe = &r->faces[run.face_idx];
        if (!ensure_face_px(fe, px)) continue;
        float sc = fe->strike_scale > 0.0f ? fe->strike_scale : 1.0f;

        hb_buffer_clear_contents(r->hb_buf);
        hb_buffer_set_cluster_level(r->hb_buf, HB_BUFFER_CLUSTER_LEVEL_MONOTONE_GRAPHEMES);
        hb_buffer_add_utf8(r->hb_buf, text + run.start, (int)(run.end - run.start),
                           0U, (int)(run.end - run.start));
        hb_buffer_guess_segment_properties(r->hb_buf);
        bool rtl = (hb_buffer_get_direction(r->hb_buf) == HB_DIRECTION_RTL);
        hb_shape(fe->hb_font, r->hb_buf, NULL, 0U);

        unsigned int count = 0U;
        hb_glyph_info_t *infos = hb_buffer_get_glyph_infos(r->hb_buf, &count);
        hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(r->hb_buf, &count);

        unsigned int gi = 0U;
        uint32_t prev_rtl_start = (uint32_t)run.end;
        while (gi < count) {
            uint32_t cl_off = infos[gi].cluster;
            float cx0 = pen_x;
            while (gi < count && infos[gi].cluster == cl_off) {
                pen_x += ((float)pos[gi].x_advance / 64.0f) * sc;
                gi++;
            }
            float cx1 = pen_x;
            uint32_t b_start = (uint32_t)run.start + cl_off;
            uint32_t b_end = (uint32_t)run.end;
            if (!rtl) {
                if (gi < count) {
                    b_end = (uint32_t)run.start + infos[gi].cluster;
                }
            } else {
                b_end = prev_rtl_start;
                prev_rtl_start = b_start;
            }
            if (b_start > length) b_start = length;
            if (b_end > length) b_end = length;
            if (b_end < b_start) b_end = b_start;

            cpu_cluster_span span = {
                .vis_x0 = cx0,
                .vis_x1 = cx1,
                .byte_start = b_start,
                .byte_end = b_end,
                .rtl = rtl,
            };
            if (cb != NULL && !cb(&span, ud)) {
                return pen_x;
            }
        }
    }
    return pen_x;
}

typedef struct cpu_hit_ctx {
    float target_x;
    bool found;
    bool has_any;
    cpu_cluster_span last;
    umber_text_hit_result res;
} cpu_hit_ctx;

static bool cpu_hit_cb(const cpu_cluster_span *cl, void *ud) {
    cpu_hit_ctx *ctx = (cpu_hit_ctx *)ud;
    if (!ctx->has_any) {
        ctx->has_any = true;
        if (ctx->target_x <= cl->vis_x0) {
            ctx->res.byte_offset = cl->rtl ? cl->byte_end : cl->byte_start;
            ctx->res.caret_x = cl->vis_x0;
            ctx->res.trailing = cl->rtl;
            ctx->found = true;
            return false;
        }
    }
    ctx->last = *cl;
    if (ctx->target_x < cl->vis_x1) {
        float mid = 0.5f * (cl->vis_x0 + cl->vis_x1);
        if (!cl->rtl) {
            if (ctx->target_x < mid) {
                ctx->res.byte_offset = cl->byte_start;
                ctx->res.caret_x = cl->vis_x0;
                ctx->res.trailing = false;
            } else {
                ctx->res.byte_offset = cl->byte_end;
                ctx->res.caret_x = cl->vis_x1;
                ctx->res.trailing = true;
            }
        } else {
            if (ctx->target_x < mid) {
                ctx->res.byte_offset = cl->byte_end;
                ctx->res.caret_x = cl->vis_x0;
                ctx->res.trailing = true;
            } else {
                ctx->res.byte_offset = cl->byte_start;
                ctx->res.caret_x = cl->vis_x1;
                ctx->res.trailing = false;
            }
        }
        ctx->found = true;
        return false;
    }
    return true;
}

bool mzt_cpu_raster_text_hit(mzt_cpu_raster *r, const char *text, uint32_t length, float size,
                             int weight, uint32_t family, float x, umber_text_hit_result *out) {
    if (r == NULL || out == NULL || r->face_count <= 0) return false;
    memset(out, 0, sizeof(*out));
    if (text == NULL || length == 0U) {
        out->byte_offset = 0U;
        out->caret_x = 0.0f;
        out->trailing = false;
        return true;
    }
    int px = clamp_text_px(size);
    int wt = weight > 0 ? weight : 400;
    int primary_idx = pick_face_idx(r, family, wt);
    if (primary_idx < 0) return false;

    cpu_hit_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.target_x = x;
    float total_w = cpu_walk_shaped_clusters(r, text, length, px, wt, primary_idx, cpu_hit_cb, &ctx);
    if (ctx.found) {
        *out = ctx.res;
        return true;
    }
    if (ctx.has_any) {
        out->byte_offset = ctx.last.rtl ? ctx.last.byte_start : ctx.last.byte_end;
        out->caret_x = ctx.last.vis_x1;
        out->trailing = !ctx.last.rtl;
    } else {
        out->byte_offset = length;
        out->caret_x = total_w;
        out->trailing = true;
    }
    return true;
}

typedef struct cpu_caret_ctx {
    uint32_t byte_offset;
    bool found;
    float caret_x;
} cpu_caret_ctx;

static bool cpu_caret_cb(const cpu_cluster_span *cl, void *ud) {
    cpu_caret_ctx *ctx = (cpu_caret_ctx *)ud;
    if (ctx->byte_offset == cl->byte_start) {
        ctx->caret_x = cl->rtl ? cl->vis_x1 : cl->vis_x0;
        ctx->found = true;
        return false;
    }
    if (ctx->byte_offset > cl->byte_start && ctx->byte_offset < cl->byte_end) {
        float t = (float)(ctx->byte_offset - cl->byte_start) / (float)(cl->byte_end - cl->byte_start);
        ctx->caret_x = cl->rtl
            ? (cl->vis_x1 - t * (cl->vis_x1 - cl->vis_x0))
            : (cl->vis_x0 + t * (cl->vis_x1 - cl->vis_x0));
        ctx->found = true;
        return false;
    }
    if (ctx->byte_offset == cl->byte_end) {
        ctx->caret_x = cl->rtl ? cl->vis_x0 : cl->vis_x1;
        ctx->found = true;
    }
    return true;
}

bool mzt_cpu_raster_text_caret(mzt_cpu_raster *r, const char *text, uint32_t length, float size,
                               int weight, uint32_t family, uint32_t byte_offset,
                               umber_text_caret_rect *out) {
    if (r == NULL || out == NULL || r->face_count <= 0) return false;
    int px = clamp_text_px(size);
    int wt = weight > 0 ? weight : 400;
    int primary_idx = pick_face_idx(r, family, wt);
    if (primary_idx < 0) return false;
    float lh = primary_line_height(r, primary_idx, px);
    out->x = 0.0f;
    out->y = 0.0f;
    out->height = lh;
    if (text == NULL || length == 0U) return true;
    if (byte_offset > length) byte_offset = length;

    cpu_caret_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.byte_offset = byte_offset;
    float total_w = cpu_walk_shaped_clusters(r, text, length, px, wt, primary_idx, cpu_caret_cb, &ctx);
    out->x = ctx.found ? ctx.caret_x : (byte_offset == 0U ? 0.0f : total_w);
    return true;
}

typedef struct cpu_sel_ctx {
    uint32_t start_byte;
    uint32_t end_byte;
    float line_h;
    umber_text_sel_rect *out_rects;
    uint32_t capacity;
    uint32_t count;
    bool open;
    float cur_x0;
    float cur_x1;
} cpu_sel_ctx;

static void cpu_sel_flush(cpu_sel_ctx *ctx) {
    if (!ctx->open) return;
    float w = ctx->cur_x1 - ctx->cur_x0;
    if (w > 0.0f) {
        if (ctx->out_rects != NULL && ctx->count < ctx->capacity) {
            ctx->out_rects[ctx->count].x = ctx->cur_x0;
            ctx->out_rects[ctx->count].y = 0.0f;
            ctx->out_rects[ctx->count].width = w;
            ctx->out_rects[ctx->count].height = ctx->line_h;
        }
        ctx->count++;
    }
    ctx->open = false;
}

static bool cpu_sel_cb(const cpu_cluster_span *cl, void *ud) {
    cpu_sel_ctx *ctx = (cpu_sel_ctx *)ud;
    if (cl->byte_end <= ctx->start_byte || cl->byte_start >= ctx->end_byte) {
        return true;
    }
    uint32_t ov_s = cl->byte_start > ctx->start_byte ? cl->byte_start : ctx->start_byte;
    uint32_t ov_e = cl->byte_end < ctx->end_byte ? cl->byte_end : ctx->end_byte;
    if (ov_e <= ov_s) return true;

    float rx0 = cl->vis_x0;
    float rx1 = cl->vis_x1;
    if (cl->byte_end > cl->byte_start && (ov_s > cl->byte_start || ov_e < cl->byte_end)) {
        float span_b = (float)(cl->byte_end - cl->byte_start);
        float t0 = (float)(ov_s - cl->byte_start) / span_b;
        float t1 = (float)(ov_e - cl->byte_start) / span_b;
        float w = cl->vis_x1 - cl->vis_x0;
        if (!cl->rtl) {
            rx0 = cl->vis_x0 + t0 * w;
            rx1 = cl->vis_x0 + t1 * w;
        } else {
            rx0 = cl->vis_x1 - t1 * w;
            rx1 = cl->vis_x1 - t0 * w;
        }
    }
    if (rx1 <= rx0) return true;

    if (ctx->open && fabsf(rx0 - ctx->cur_x1) < 0.75f) {
        if (rx1 > ctx->cur_x1) ctx->cur_x1 = rx1;
    } else {
        cpu_sel_flush(ctx);
        ctx->open = true;
        ctx->cur_x0 = rx0;
        ctx->cur_x1 = rx1;
    }
    return true;
}

uint32_t mzt_cpu_raster_text_selection_rects(mzt_cpu_raster *r, const char *text, uint32_t length,
                                             float size, int weight, uint32_t family,
                                             uint32_t start_byte, uint32_t end_byte,
                                             umber_text_sel_rect *out_rects, uint32_t capacity) {
    if (r == NULL || text == NULL || length == 0U || r->face_count <= 0) return 0U;
    if (start_byte > end_byte) {
        uint32_t tmp = start_byte;
        start_byte = end_byte;
        end_byte = tmp;
    }
    if (start_byte > length) start_byte = length;
    if (end_byte > length) end_byte = length;
    if (start_byte >= end_byte) return 0U;

    int px = clamp_text_px(size);
    int wt = weight > 0 ? weight : 400;
    int primary_idx = pick_face_idx(r, family, wt);
    if (primary_idx < 0) return 0U;

    cpu_sel_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.start_byte = start_byte;
    ctx.end_byte = end_byte;
    ctx.line_h = primary_line_height(r, primary_idx, px);
    ctx.out_rects = out_rects;
    ctx.capacity = capacity;
    (void)cpu_walk_shaped_clusters(r, text, length, px, wt, primary_idx, cpu_sel_cb, &ctx);
    cpu_sel_flush(&ctx);
    return ctx.count;
}

mzt_cpu_raster *mzt_cpu_raster_create(const umber_face *faces, int face_count, char *why, size_t why_size) {
    mzt_cpu_raster *r = (mzt_cpu_raster *)calloc(1U, sizeof(*r));
    if (r == NULL) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "out of memory");
        return NULL;
    }
    if (FT_Init_FreeType(&r->ft) != 0) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "FT_Init_FreeType failed");
        free(r);
        return NULL;
    }
    r->hb_buf = hb_buffer_create();
    if (r->hb_buf == NULL) {
        if (why != NULL && why_size > 0U) snprintf(why, why_size, "hb_buffer_create failed");
        FT_Done_FreeType(r->ft);
        free(r);
        return NULL;
    }

    for (int i = 0; i < face_count && r->face_count < CPU_MAX_FACES; ++i) {
        if (faces[i].path == NULL) continue;
        FT_Face f = NULL;
        if (FT_New_Face(r->ft, faces[i].path, faces[i].index, &f) != 0) continue;
        hb_font_t *hbf = hb_ft_font_create(f, NULL);
        if (hbf == NULL) {
            FT_Done_Face(f);
            continue;
        }
        cpu_face_entry *e = &r->faces[r->face_count];
        memset(e, 0, sizeof(*e));
        e->ft_face = f;
        e->family = faces[i].family;
        e->weight = faces[i].weight > 0 ? faces[i].weight : 400;
        e->group = (uint16_t)(faces[i].group >= 0 ? faces[i].group : 0);
        e->current_px = 0;
        e->strike_scale = 1.0f;
        e->hb_font = hbf;
        if (!ensure_face_px(e, 14)) {
            hb_font_destroy(hbf);
            FT_Done_Face(f);
            continue;
        }
        r->face_count++;
    }
    return r;
}

void mzt_cpu_raster_destroy(mzt_cpu_raster *r) {
    if (r == NULL) return;
    for (int i = 1; i <= CPU_MAX_IMAGES; ++i) {
        free(r->images[i].rgba);
    }
    for (int i = 0; i < GLYPH_CACHE_SLOTS; ++i) {
        free(r->cache[i].bitmap);
    }
    for (int i = 0; i < r->face_count; ++i) {
        if (r->faces[i].hb_font != NULL) hb_font_destroy(r->faces[i].hb_font);
        if (r->faces[i].ft_face != NULL) FT_Done_Face(r->faces[i].ft_face);
    }
    if (r->hb_buf != NULL) hb_buffer_destroy(r->hb_buf);
    if (r->ft != NULL) FT_Done_FreeType(r->ft);
    free(r);
}

bool mzt_cpu_raster_draw(mzt_cpu_raster *r, const umber_frame *frame, uint8_t *rgba, int w, int h) {
    if (r == NULL || frame == NULL || rgba == NULL || w <= 0 || h <= 0) return false;

    uint32_t clear_px = frame->clear;
    uint32_t *pix = (uint32_t *)(void *)rgba;
    size_t total = (size_t)w * (size_t)h;
    for (size_t i = 0; i < total; ++i) {
        pix[i] = clear_px;
    }

    for (uint32_t i = 0; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        switch (cmd->kind) {
        case UMBER_FILL:
            draw_fill_or_gradient(rgba, w, h, frame, cmd, false);
            break;
        case UMBER_GRADIENT:
            draw_fill_or_gradient(rgba, w, h, frame, cmd, true);
            break;
        case UMBER_BORDER:
            draw_border(rgba, w, h, frame, cmd);
            break;
        case UMBER_SHADOW:
            draw_shadow(rgba, w, h, frame, cmd);
            break;
        case UMBER_ARC:
            draw_arc(rgba, w, h, frame, cmd);
            break;
        case UMBER_TEXT:
            draw_text(r, rgba, w, h, frame, cmd);
            break;
        case UMBER_IMAGE:
            draw_image(r, rgba, w, h, frame, cmd);
            break;
        case UMBER_MATERIAL:
            if (frame->placements != NULL && cmd->ref < frame->placement_count) {
                const umber_material_placement *pl = &frame->placements[cmd->ref];
                if (frame->materials != NULL && pl->material < frame->material_count) {
                    const umber_material *mat = &frame->materials[pl->material];
                    umber_command fb = *cmd;
                    fb.kind = UMBER_FILL;
                    uint8_t cr = (uint8_t)(clampf(mat->fallback_colour[0], 0.0f, 1.0f) * 255.0f + 0.5f);
                    uint8_t cg = (uint8_t)(clampf(mat->fallback_colour[1], 0.0f, 1.0f) * 255.0f + 0.5f);
                    uint8_t cb = (uint8_t)(clampf(mat->fallback_colour[2], 0.0f, 1.0f) * 255.0f + 0.5f);
                    uint8_t ca = (uint8_t)(clampf(mat->fallback_colour[3], 0.0f, 1.0f) * 255.0f + 0.5f);
                    fb.colour = (uint32_t)cr | ((uint32_t)cg << 8U) | ((uint32_t)cb << 16U) | ((uint32_t)ca << 24U);
                    draw_fill_or_gradient(rgba, w, h, frame, &fb, false);
                }
            }
            break;
        default:
            break;
        }
    }
    return true;
}
