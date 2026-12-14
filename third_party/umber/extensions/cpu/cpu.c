/* CPU software rasterizer core: lifecycle, text optics, dynamic image slots, and shapes. */
#include "cpu.h"
#include "cpu_internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const float CPU_PI = 3.14159265358979323846f;
static const float CPU_SQRT2 = 1.41421356237309504880f;

static float sd_rounded_box(float px, float py, float bx, float by, const float r[4]) {
    float rad = px >= 0.0f ? (py < 0.0f ? r[1] : r[2]) : (py < 0.0f ? r[0] : r[3]);
    float max_r = bx < by ? bx : by;
    if (!isfinite(rad) || rad < 0.0f) {
        rad = 0.0f;
    } else if (rad > max_r) {
        rad = max_r;
    }
    float qx = fabsf(px) - bx + rad;
    float qy = fabsf(py) - by + rad;
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float inside = qx > qy ? qx : qy;
    if (inside > 0.0f) {
        inside = 0.0f;
    }
    return hypotf(ox, oy) + inside - rad;
}

static uint8_t lerp_u8(uint8_t a, uint8_t b, float t) {
    float v = (float)a + ((float)b - (float)a) * t + 0.5f;
    return v <= 0.0f ? 0u : (v >= 255.0f ? 255u : (uint8_t)v);
}

static bool radii_sharp(const float r[4]) {
    return r[0] <= 0.01f && r[1] <= 0.01f && r[2] <= 0.01f && r[3] <= 0.01f;
}

bool umber_cpu_priv_rect_bounds(const umber_frame *frame, uint16_t clip_idx, int w, int h, float fx0, float fy0,
                                float fx1, float fy1, int *x0, int *y0, int *x1, int *y1) {
    if (!isfinite(fx0) || !isfinite(fy0) || !isfinite(fx1) || !isfinite(fy1)) {
        return false;
    }
    double dx0 = floor((double)fx0);
    double dy0 = floor((double)fy0);
    double dx1 = ceil((double)fx1);
    double dy1 = ceil((double)fy1);
    int cx0 = 0;
    int cy0 = 0;
    int cx1 = w;
    int cy1 = h;
    if (clip_idx > 0u && frame->clips != NULL && (uint32_t)clip_idx <= frame->clip_count) {
        const int32_t *cl = &frame->clips[(size_t)(clip_idx - 1u) * 4u];
        int64_t rx0 = (int64_t)cl[0];
        int64_t ry0 = (int64_t)cl[1];
        int64_t rx1 = rx0 + (int64_t)cl[2];
        int64_t ry1 = ry0 + (int64_t)cl[3];
        if (rx0 > cx0) {
            cx0 = rx0 > w ? w : (int)rx0;
        }
        if (ry0 > cy0) {
            cy0 = ry0 > h ? h : (int)ry0;
        }
        if (rx1 < cx1) {
            cx1 = rx1 < 0 ? 0 : (int)rx1;
        }
        if (ry1 < cy1) {
            cy1 = ry1 < 0 ? 0 : (int)ry1;
        }
    }
    if (dx1 <= (double)cx0 || dy1 <= (double)cy0 || dx0 >= (double)cx1 || dy0 >= (double)cy1) {
        return false;
    }
    *x0 = dx0 > (double)cx0 ? (int)dx0 : cx0;
    *y0 = dy0 > (double)cy0 ? (int)dy0 : cy0;
    *x1 = dx1 < (double)cx1 ? (int)dx1 : cx1;
    *y1 = dy1 < (double)cy1 ? (int)dy1 : cy1;
    return *x0 < *x1 && *y0 < *y1;
}

static void draw_sharp_fill_fast(uint8_t *rgba, int w, int x0, int y0, int x1, int y1, const uint8_t c0[4]) {
    if (c0[3] == 255u) {
        for (int y = y0; y < y1; y++) {
            uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4u;
            for (int x = x0; x < x1; x++, p += 4) {
                p[0] = c0[0];
                p[1] = c0[1];
                p[2] = c0[2];
                p[3] = 255u;
            }
        }
    } else if (c0[3] > 0u) {
        for (int y = y0; y < y1; y++) {
            uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4u;
            for (int x = x0; x < x1; x++, p += 4) {
                cpu_blend_pixel(p, c0[0], c0[1], c0[2], c0[3]);
            }
        }
    }
}

static void draw_fill_or_gradient(uint8_t *rgba, int w, int h, const umber_frame *frame, const umber_command *cmd,
                                  bool is_grad) {
    if (!isfinite(cmd->w) || !isfinite(cmd->h) || cmd->w <= 0.0f || cmd->h <= 0.0f) {
        return;
    }
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    if (!umber_cpu_priv_rect_bounds(frame, cmd->clip, w, h, cmd->x, cmd->y, cmd->x + cmd->w, cmd->y + cmd->h, &x0, &y0,
                                    &x1, &y1)) {
        return;
    }
    uint8_t c0[4];
    uint8_t c1[4];
    cpu_unpack_rgba(cmd->colour, c0);
    cpu_unpack_rgba(cmd->colour2, c1);
    if (!is_grad && radii_sharp(cmd->radii) && cmd->x == floorf(cmd->x) && cmd->y == floorf(cmd->y) &&
        cmd->w == floorf(cmd->w) && cmd->h == floorf(cmd->h)) {
        draw_sharp_fill_fast(rgba, w, x0, y0, x1, y1, c0);
        return;
    }
    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;
    float gdx = 1.0f;
    float gdy = 0.0f;
    float ginv = 0.0f;
    if (is_grad) {
        float rad = (isfinite(cmd->p[0]) ? cmd->p[0] : 0.0f) * (CPU_PI / 180.0f);
        gdx = cosf(rad);
        gdy = sinf(rad);
        float span = fabsf(gdx) * cmd->w + fabsf(gdy) * cmd->h;
        ginv = span > 1e-4f ? (1.0f / span) : 0.0f;
    }
    for (int y = y0; y < y1; y++) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4u;
        for (int x = x0; x < x1; x++, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float cov = cpu_clampf(0.5f - sd_rounded_box(px, py, hx, hy, cmd->radii), 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }
            uint8_t r = c0[0];
            uint8_t g = c0[1];
            uint8_t b = c0[2];
            uint8_t a = c0[3];
            if (is_grad) {
                float t = cpu_clampf((px * gdx + py * gdy) * ginv + 0.5f, 0.0f, 1.0f);
                r = lerp_u8(c0[0], c1[0], t);
                g = lerp_u8(c0[1], c1[1], t);
                b = lerp_u8(c0[2], c1[2], t);
                a = lerp_u8(c0[3], c1[3], t);
            }
            cpu_blend_pixel(p, r, g, b, (uint32_t)((float)a * cov + 0.5f));
        }
    }
}

static void eval_border_colour(const uint8_t c0[4], const uint8_t c1[4], float mode, float tail, float t,
                               uint8_t out[4]) {
    if (mode < 0.5f) {
        memcpy(out, c0, 4u);
        return;
    }
    if (mode < 1.5f) {
        for (int k = 0; k < 4; k++) {
            out[k] = lerp_u8(c0[k], c1[k], t);
        }
        return;
    }
    float lo = cpu_clampf(t / 0.38f, 0.0f, 1.0f);
    float hi = cpu_clampf((t - 0.62f) / 0.38f, 0.0f, 1.0f);
    float clamped_tail = cpu_clampf(tail, 0.0f, 1.0f);
    for (int k = 0; k < 4; k++) {
        float a = (float)c0[k] + ((float)c1[k] - (float)c0[k]) * lo;
        float b = (float)c1[k] + ((float)c0[k] - (float)c1[k]) * clamped_tail;
        float v = a + (b - a) * hi + 0.5f;
        out[k] = v <= 0.0f ? 0u : (v >= 255.0f ? 255u : (uint8_t)v);
    }
}

static void draw_border(uint8_t *rgba, int w, int h, const umber_frame *frame, const umber_command *cmd) {
    float bw = cmd->p[0];
    if (!isfinite(cmd->w) || !isfinite(cmd->h) || !isfinite(bw) || cmd->w <= 0.0f || cmd->h <= 0.0f || bw <= 0.0f) {
        return;
    }
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    if (!umber_cpu_priv_rect_bounds(frame, cmd->clip, w, h, cmd->x, cmd->y, cmd->x + cmd->w, cmd->y + cmd->h, &x0, &y0,
                                    &x1, &y1)) {
        return;
    }
    uint8_t c0[4];
    uint8_t c1[4];
    cpu_unpack_rgba(cmd->colour, c0);
    cpu_unpack_rgba(cmd->colour2, c1);
    float mode = isfinite(cmd->p[2]) ? cmd->p[2] : 0.0f;
    float tail = isfinite(cmd->p[3]) ? cmd->p[3] : 0.0f;
    float rad = (isfinite(cmd->p[1]) ? cmd->p[1] : 0.0f) * (CPU_PI / 180.0f);
    float gdx = cosf(rad);
    float gdy = sinf(rad);
    float span = fabsf(gdx) * cmd->w + fabsf(gdy) * cmd->h;
    float ginv = span > 1e-4f ? (1.0f / span) : 0.0f;
    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;
    for (int y = y0; y < y1; y++) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4u;
        for (int x = x0; x < x1; x++, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float d = sd_rounded_box(px, py, hx, hy, cmd->radii);
            if (d < -(bw + 1.0f) || d > 1.0f) {
                continue;
            }
            float cov = cpu_clampf(0.5f - d, 0.0f, 1.0f) - cpu_clampf(0.5f - (d + bw), 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }
            uint8_t col[4];
            float t = cpu_clampf((px * gdx + py * gdy) * ginv + 0.5f, 0.0f, 1.0f);
            eval_border_colour(c0, c1, mode, tail, t, col);
            cpu_blend_pixel(p, col[0], col[1], col[2], (uint32_t)((float)col[3] * cov + 0.5f));
        }
    }
}

static void draw_shadow(uint8_t *rgba, int w, int h, const umber_frame *frame, const umber_command *cmd) {
    if (!isfinite(cmd->w) || !isfinite(cmd->h) || cmd->w <= 0.0f || cmd->h <= 0.0f) {
        return;
    }
    float blur = isfinite(cmd->p[0]) && cmd->p[0] > 0.0f ? cmd->p[0] : 1.0f;
    float sigma = blur * 0.5f;
    float pad = ceilf(sigma * 2.5f);
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    if (!umber_cpu_priv_rect_bounds(frame, cmd->clip, w, h, cmd->x - pad, cmd->y - pad, cmd->x + cmd->w + pad,
                                    cmd->y + cmd->h + pad, &x0, &y0, &x1, &y1)) {
        return;
    }
    uint8_t c0[4];
    cpu_unpack_rgba(cmd->colour, c0);
    if (c0[3] == 0u) {
        return;
    }
    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;
    float inv_s = 1.0f / (sigma * CPU_SQRT2);
    for (int y = y0; y < y1; y++) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4u;
        for (int x = x0; x < x1; x++, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float cov = 0.5f * erfcf(sd_rounded_box(px, py, hx, hy, cmd->radii) * inv_s);
            if (cov <= 0.002f) {
                continue;
            }
            cpu_blend_pixel(p, c0[0], c0[1], c0[2], (uint32_t)((float)c0[3] * cov + 0.5f));
        }
    }
}

static void draw_arc(uint8_t *rgba, int w, int h, const umber_frame *frame, const umber_command *cmd) {
    if (!isfinite(cmd->w) || !isfinite(cmd->h) || !isfinite(cmd->p[0]) || !isfinite(cmd->p[2]) || cmd->w <= 0.0f ||
        cmd->h <= 0.0f || cmd->p[0] <= 0.0f || cmd->p[2] <= 0.0f) {
        return;
    }
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    if (!umber_cpu_priv_rect_bounds(frame, cmd->clip, w, h, cmd->x, cmd->y, cmd->x + cmd->w, cmd->y + cmd->h, &x0, &y0,
                                    &x1, &y1)) {
        return;
    }
    uint8_t c0[4];
    cpu_unpack_rgba(cmd->colour, c0);
    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float outer_r = (cmd->w < cmd->h ? cmd->w : cmd->h) * 0.5f;
    float inner_r = outer_r - cmd->p[0];
    if (inner_r < 0.0f) {
        inner_r = 0.0f;
    }
    float start_turn = isfinite(cmd->p[1]) ? cmd->p[1] : 0.0f;
    float sweep_turn = cmd->p[2];
    for (int y = y0; y < y1; y++) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4u;
        for (int x = x0; x < x1; x++, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float dist = hypotf(px, py);
            float cov =
                cpu_clampf(0.5f - (dist - outer_r), 0.0f, 1.0f) - cpu_clampf(0.5f - (dist - inner_r), 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }
            if (sweep_turn < 1.0f) {
                float turn = atan2f(px, -py) / (2.0f * CPU_PI);
                float rel = turn - start_turn;
                rel = rel - floorf(rel);
                if (rel > sweep_turn) {
                    continue;
                }
            }
            cpu_blend_pixel(p, c0[0], c0[1], c0[2], (uint32_t)((float)c0[3] * cov + 0.5f));
        }
    }
}

static void draw_punch(uint8_t *rgba, int w, int h, const umber_frame *frame, const umber_command *cmd) {
    if (!isfinite(cmd->w) || !isfinite(cmd->h) || cmd->w <= 0.0f || cmd->h <= 0.0f) {
        return;
    }
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    if (!umber_cpu_priv_rect_bounds(frame, cmd->clip, w, h, cmd->x, cmd->y, cmd->x + cmd->w, cmd->y + cmd->h, &x0, &y0,
                                    &x1, &y1)) {
        return;
    }
    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;
    for (int y = y0; y < y1; y++) {
        float py = ((float)y + 0.5f) - cy;
        uint8_t *p = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4u;
        for (int x = x0; x < x1; x++, p += 4) {
            float px = ((float)x + 0.5f) - cx;
            float cov = cpu_clampf(0.5f - sd_rounded_box(px, py, hx, hy, cmd->radii), 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }
            if (cov >= 1.0f) {
                p[0] = p[1] = p[2] = p[3] = 0u;
            } else {
                uint32_t keep = (uint32_t)((1.0f - cov) * 255.0f + 0.5f);
                for (int k = 0; k < 4; k++) {
                    p[k] = (uint8_t)(((uint32_t)p[k] * keep + 127u) / 255u);
                }
            }
        }
    }
}

static void sample_bilinear_rgba(const uint8_t *row0, const uint8_t *row1, int max_ix, float sx, uint32_t wy0,
                                 uint32_t wy1, uint32_t out[4]) {
    float csx = cpu_clampf(sx, 0.0f, (float)max_ix);
    int ix0 = (int)floorf(csx);
    int ix1 = ix0 < max_ix ? (ix0 + 1) : max_ix;
    uint32_t wx1 = (uint32_t)lroundf((csx - (float)ix0) * 256.0f);
    uint32_t wx0 = 256u - wx1;
    const uint8_t *p00 = row0 + (size_t)ix0 * 4u;
    const uint8_t *p10 = row0 + (size_t)ix1 * 4u;
    const uint8_t *p01 = row1 + (size_t)ix0 * 4u;
    const uint8_t *p11 = row1 + (size_t)ix1 * 4u;
    uint32_t w00 = wx0 * wy0;
    uint32_t w10 = wx1 * wy0;
    uint32_t w01 = wx0 * wy1;
    uint32_t w11 = wx1 * wy1;
    for (int k = 0; k < 4; k++) {
        out[k] = (p00[k] * w00 + p10[k] * w10 + p01[k] * w01 + p11[k] * w11 + 32768u) >> 16;
    }
}

static void draw_image(const umber_cpu *c, uint8_t *rgba, int w, int h, const umber_frame *frame,
                       const umber_command *cmd) {
    if (!isfinite(cmd->w) || !isfinite(cmd->h) || cmd->w <= 0.0f || cmd->h <= 0.0f) {
        return;
    }
    if (cmd->ref < 1u || cmd->ref >= c->image_cap) {
        return;
    }
    const cpu_image_entry *img = &c->images[cmd->ref];
    if (img->rgba == NULL || img->width <= 0 || img->height <= 0) {
        return;
    }
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
    if (!umber_cpu_priv_rect_bounds(frame, cmd->clip, w, h, cmd->x, cmd->y, cmd->x + cmd->w, cmd->y + cmd->h, &x0, &y0,
                                    &x1, &y1)) {
        return;
    }
    uint8_t tint[4];
    cpu_unpack_rgba(cmd->colour, tint);
    if (tint[3] == 0u) {
        return;
    }
    bool sharp = radii_sharp(cmd->radii);
    bool unit_tint = tint[0] == 255u && tint[1] == 255u && tint[2] == 255u && tint[3] == 255u;
    float cx = cmd->x + cmd->w * 0.5f;
    float cy = cmd->y + cmd->h * 0.5f;
    float hx = cmd->w * 0.5f;
    float hy = cmd->h * 0.5f;
    bool has_uv = isfinite(cmd->p[0]) && isfinite(cmd->p[1]) && isfinite(cmd->p[2]) && isfinite(cmd->p[3]) &&
                  cmd->p[2] > cmd->p[0] && cmd->p[3] > cmd->p[1];
    float u0 = has_uv ? cmd->p[0] : 0.0f;
    float v0 = has_uv ? cmd->p[1] : 0.0f;
    float u_span = has_uv ? (cmd->p[2] - cmd->p[0]) : 1.0f;
    float v_span = has_uv ? (cmd->p[3] - cmd->p[1]) : 1.0f;
    float inv_w = ((float)img->width * u_span) / cmd->w;
    float inv_h = ((float)img->height * v_span) / cmd->h;
    float u_off = u0 * (float)img->width - 0.5f;
    float v_off = v0 * (float)img->height - 0.5f;
    int max_ix = img->width - 1;
    int max_iy = img->height - 1;
    for (int y = y0; y < y1; y++) {
        float py_abs = (float)y + 0.5f;
        float py = py_abs - cy;
        float y_cov = sharp ? cpu_clampf(0.5f - (fabsf(py) - hy), 0.0f, 1.0f) : 1.0f;
        if (y_cov <= 0.0f) {
            continue;
        }
        float sy = cpu_clampf(v_off + (py_abs - cmd->y) * inv_h, 0.0f, (float)max_iy);
        int iy0 = (int)floorf(sy);
        int iy1 = iy0 < max_iy ? (iy0 + 1) : max_iy;
        uint32_t wy1 = (uint32_t)lroundf((sy - (float)iy0) * 256.0f);
        uint32_t wy0 = 256u - wy1;
        const uint8_t *row0 = img->rgba + (size_t)iy0 * (size_t)img->width * 4u;
        const uint8_t *row1 = img->rgba + (size_t)iy1 * (size_t)img->width * 4u;
        uint8_t *dst = rgba + ((size_t)y * (size_t)w + (size_t)x0) * 4u;
        for (int x = x0; x < x1; x++, dst += 4) {
            float px_abs = (float)x + 0.5f;
            float px = px_abs - cx;
            float cov = sharp ? fminf(cpu_clampf(0.5f - (fabsf(px) - hx), 0.0f, 1.0f), y_cov)
                              : cpu_clampf(0.5f - sd_rounded_box(px, py, hx, hy, cmd->radii), 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }
            uint32_t tex[4];
            sample_bilinear_rgba(row0, row1, max_ix, u_off + (px_abs - cmd->x) * inv_w, wy0, wy1, tex);
            if (tex[3] == 0u) {
                continue;
            }
            if (!unit_tint) {
                for (int k = 0; k < 4; k++) {
                    tex[k] = (tex[k] * tint[k] + 127u) / 255u;
                }
                if (tex[3] == 0u) {
                    continue;
                }
            }
            uint32_t sa = cov >= 0.999f ? tex[3] : (uint32_t)((float)tex[3] * cov + 0.5f);
            cpu_blend_pixel(dst, (uint8_t)tex[0], (uint8_t)tex[1], (uint8_t)tex[2], sa);
        }
    }
}

static uint32_t pack_material_rgba(const float col[4], float opacity) {
    uint8_t r = (uint8_t)(cpu_clampf(isfinite(col[0]) ? col[0] : 0.0f, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint8_t g = (uint8_t)(cpu_clampf(isfinite(col[1]) ? col[1] : 0.0f, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint8_t b = (uint8_t)(cpu_clampf(isfinite(col[2]) ? col[2] : 0.0f, 0.0f, 1.0f) * 255.0f + 0.5f);
    float raw_a = isfinite(col[3]) ? cpu_clampf(col[3], 0.0f, 1.0f) : 1.0f;
    uint8_t a = (uint8_t)(cpu_clampf(raw_a * opacity, 0.0f, 1.0f) * 255.0f + 0.5f);
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

umber_cpu *umber_cpu_open(const umber_face *faces, int face_count, char *why, size_t why_size) {
    if (face_count < 0 || (face_count > 0 && faces == NULL)) {
        if (why != NULL && why_size > 0u) {
            snprintf(why, why_size, "invalid face array");
        }
        return NULL;
    }
    umber_cpu *c = calloc(1u, sizeof *c);
    if (c == NULL) {
        if (why != NULL && why_size > 0u) {
            snprintf(why, why_size, "out of memory");
        }
        return NULL;
    }
    c->text_optics = umber_text_optics_default();
    if (!umber_cpu_priv_text_init(c, faces, face_count, why, why_size)) {
        umber_cpu_close(c);
        return NULL;
    }
    return c;
}

static void release_cpu_rgba(uint8_t *rgba, void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx) {
    if (rgba == NULL) {
        return;
    }
    if (free_fn != NULL) {
        free_fn(free_ctx, rgba);
    } else {
        free(rgba);
    }
}

static bool ensure_cpu_image_cap(umber_cpu *c, uint32_t slot) {
    if (slot < c->image_cap) {
        return true;
    }
    uint32_t new_cap = c->image_cap == 0u ? 64u : c->image_cap;
    while (new_cap <= slot) {
        new_cap =
            new_cap <= ((uint32_t)UMBER_MAX_IMAGES + 1u) / 2u ? (new_cap * 2u) : ((uint32_t)UMBER_MAX_IMAGES + 1u);
    }
    if (new_cap > (uint32_t)UMBER_MAX_IMAGES + 1u) {
        new_cap = (uint32_t)UMBER_MAX_IMAGES + 1u;
    }
    cpu_image_entry *grown = realloc(c->images, (size_t)new_cap * sizeof *grown);
    if (grown == NULL) {
        return false;
    }
    memset(grown + c->image_cap, 0, (size_t)(new_cap - c->image_cap) * sizeof *grown);
    c->images = grown;
    c->image_cap = new_cap;
    return true;
}

void umber_cpu_close(umber_cpu *c) {
    if (c == NULL) {
        return;
    }
    if (c->images != NULL) {
        for (uint32_t i = 0u; i < c->image_cap; i++) {
            release_cpu_rgba(c->images[i].rgba, c->images[i].free_fn, c->images[i].free_ctx);
        }
        free(c->images);
    }
    umber_cpu_priv_text_deinit(c);
    free(c);
}

void umber_cpu_set_text_optics(umber_cpu *c, umber_text_optics optics) {
    if (c == NULL) {
        return;
    }
    umber_text_optics def = umber_text_optics_default();
    float gamma = isfinite(optics.gamma) ? fminf(fmaxf(optics.gamma, 1.0f), 3.0f) : def.gamma;
    float contrast = isfinite(optics.contrast) ? fminf(fmaxf(optics.contrast, 0.0f), 1.0f) : def.contrast;
    c->text_optics = (umber_text_optics){
        .gamma = gamma,
        .contrast = contrast == 0.0f ? 0.0f : contrast,
    };
}

umber_text_optics umber_cpu_text_optics_get(const umber_cpu *c) {
    return c != NULL ? c->text_optics : umber_text_optics_default();
}

static const uint32_t CPU_IMAGE_FLAG_MASK = UMBER_IMAGE_OPAQUE | UMBER_IMAGE_TRANSPARENT | UMBER_IMAGE_VOLATILE;

bool umber_cpu_set_image_ex(umber_cpu *c, uint32_t slot, int w, int h, const uint8_t *rgba, uint32_t flags) {
    if (c == NULL || slot < 1u || slot > (uint32_t)UMBER_MAX_IMAGES || w <= 0 || h <= 0 || rgba == NULL ||
        (flags & ~CPU_IMAGE_FLAG_MASK) != 0u) {
        return false;
    }
    if ((size_t)w > SIZE_MAX / 4u / (size_t)h) {
        return false;
    }
    size_t bytes = (size_t)w * (size_t)h * 4u;
    if (!ensure_cpu_image_cap(c, slot)) {
        return false;
    }
    cpu_image_entry *ent = &c->images[slot];
    if (ent->rgba != NULL && ent->width == w && ent->height == h && ent->free_fn == NULL) {
        memcpy(ent->rgba, rgba, bytes);
        return true;
    }
    uint8_t *copy = malloc(bytes);
    if (copy == NULL) {
        return false;
    }
    memcpy(copy, rgba, bytes);
    release_cpu_rgba(ent->rgba, ent->free_fn, ent->free_ctx);
    *ent = (cpu_image_entry){.width = w, .height = h, .rgba = copy};
    return true;
}

bool umber_cpu_set_image(umber_cpu *c, uint32_t slot, int w, int h, const uint8_t *rgba) {
    return umber_cpu_set_image_ex(c, slot, w, h, rgba, 0u);
}

bool umber_cpu_set_image_take(umber_cpu *c, uint32_t slot, int w, int h, uint8_t *rgba,
                              void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx, uint32_t flags) {
    if (c == NULL || slot < 1u || slot > (uint32_t)UMBER_MAX_IMAGES || w <= 0 || h <= 0 || rgba == NULL ||
        (flags & ~CPU_IMAGE_FLAG_MASK) != 0u || (size_t)w > SIZE_MAX / 4u / (size_t)h ||
        !ensure_cpu_image_cap(c, slot)) {
        release_cpu_rgba(rgba, free_fn, free_ctx);
        return false;
    }
    cpu_image_entry *ent = &c->images[slot];
    release_cpu_rgba(ent->rgba, ent->free_fn, ent->free_ctx);
    *ent = (cpu_image_entry){.width = w, .height = h, .rgba = rgba, .free_fn = free_fn, .free_ctx = free_ctx};
    return true;
}

bool umber_cpu_set_image_subrect(umber_cpu *c, uint32_t slot, int x, int y, int w, int h, const uint8_t *rgba,
                                 uint32_t flags) {
    if (c == NULL || slot < 1u || slot >= c->image_cap || rgba == NULL || (flags & ~CPU_IMAGE_FLAG_MASK) != 0u) {
        return false;
    }
    cpu_image_entry *ent = &c->images[slot];
    if (ent->rgba == NULL || x < 0 || y < 0 || w <= 0 || h <= 0 || (int64_t)x + (int64_t)w > (int64_t)ent->width ||
        (int64_t)y + (int64_t)h > (int64_t)ent->height) {
        return false;
    }
    size_t row_bytes = (size_t)w * 4u;
    for (int row = 0; row < h; row++) {
        uint8_t *dst = ent->rgba + ((size_t)(y + row) * (size_t)ent->width + (size_t)x) * 4u;
        memcpy(dst, rgba + (size_t)row * row_bytes, row_bytes);
    }
    return true;
}

void umber_cpu_drop_image(umber_cpu *c, uint32_t slot) {
    if (c == NULL || slot < 1u || slot >= c->image_cap) {
        return;
    }
    release_cpu_rgba(c->images[slot].rgba, c->images[slot].free_fn, c->images[slot].free_ctx);
    c->images[slot] = (cpu_image_entry){0};
}

bool umber_cpu_draw(umber_cpu *c, const umber_frame *frame, uint8_t *rgba, int w, int h) {
    if (c == NULL || frame == NULL || rgba == NULL || w <= 0 || h <= 0 ||
        (frame->count > 0u && frame->commands == NULL)) {
        return false;
    }
    uint8_t clear_c[4];
    cpu_unpack_rgba(frame->clear, clear_c);
    size_t total = (size_t)w * (size_t)h;
    for (size_t i = 0u; i < total; i++) {
        uint8_t *p = rgba + i * 4u;
        p[0] = clear_c[0];
        p[1] = clear_c[1];
        p[2] = clear_c[2];
        p[3] = clear_c[3];
    }
    uint32_t skip = 0u;
    for (uint32_t i = 0u; i < frame->count; i++) {
        if (i < skip) {
            continue;
        }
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
        case UMBER_PUNCH:
            draw_punch(rgba, w, h, frame, cmd);
            break;
        case UMBER_TEXT:
            umber_cpu_priv_draw_text(c, rgba, w, h, frame, cmd);
            break;
        case UMBER_IMAGE:
            draw_image(c, rgba, w, h, frame, cmd);
            break;
        case UMBER_MATERIAL:
            if (frame->placements != NULL && cmd->ref < frame->placement_count) {
                const umber_material_placement *pl = &frame->placements[cmd->ref];
                if (frame->materials != NULL && pl->material < frame->material_count) {
                    const umber_material *mat = &frame->materials[pl->material];
                    float op = isfinite(pl->opacity) ? cpu_clampf(pl->opacity, 0.0f, 1.0f) : 0.0f;
                    bool trans = isfinite(mat->transmission) && mat->transmission > 0.0f;
                    if (trans && pl->fallbacks > 0u) {
                        break;
                    }
                    if (op > 0.0f) {
                        umber_command fb = *cmd;
                        fb.kind = UMBER_FILL;
                        fb.colour = pack_material_rgba(trans ? mat->fallback_colour : mat->base_colour, op);
                        draw_fill_or_gradient(rgba, w, h, frame, &fb, false);
                    }
                    if (!trans && pl->fallbacks > 0u) {
                        uint32_t rem = frame->count - i - 1u;
                        uint32_t end = pl->fallbacks >= rem ? frame->count : i + 1u + pl->fallbacks;
                        skip = end > skip ? end : skip;
                    }
                }
            }
            break;
        default:
            break;
        }
    }
    return true;
}
