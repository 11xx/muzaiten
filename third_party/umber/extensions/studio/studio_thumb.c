/* Async cropped 72x48 thumbnail state machine, crop-intersecting CRC32 dirty detector
 * over umber_frame commands, and pure C11 bilinear aspect-fit + unpremultiply RGBA scaler. */
#include "studio_thumb.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

struct umber_studio_thumb {
    int wanted;
    umber_rect logical_rect;
    int32_t crop[4];
    int dirty;
    int urgent;
    int has_area;
    int suppressed;
    int flash_active;
    int flash_sample;
    uint64_t flash_until_ms;
    uint64_t key;
    uint64_t pending;
    uint64_t pending_key;
    uint64_t pending_since_ms;
    uint64_t next_seq;
    uint64_t sampled_at_ms;
    uint64_t pixels_key;
    uint64_t revision;
    uint32_t paint_crc;
    umber_studio_thumb_pixels pixels;
};

static uint32_t crc32_update(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = data;
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; i++) {
        c ^= p[i];
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(c & 1u));
        }
    }
    return ~c;
}

static int rects_intersect(umber_rect a, umber_rect b, umber_rect *out) {
    float x0 = fmaxf(a.x, b.x);
    float y0 = fmaxf(a.y, b.y);
    float x1 = fminf(a.x + a.w, b.x + b.w);
    float y1 = fminf(a.y + a.h, b.y + b.h);
    if (x1 <= x0 || y1 <= y0) {
        return 0;
    }
    if (out != NULL) {
        *out = (umber_rect){x0, y0, x1 - x0, y1 - y0};
    }
    return 1;
}

umber_studio_thumb *umber_studio_thumb_open(void) {
    umber_studio_thumb *th = calloc(1, sizeof *th);
    if (th != NULL) {
        th->next_seq = 1;
    }
    return th;
}

void umber_studio_thumb_close(umber_studio_thumb *th) {
    free(th);
}

void umber_studio_thumb_reset(umber_studio_thumb *th) {
    if (th == NULL) {
        return;
    }
    memset(th, 0, sizeof *th);
    th->next_seq = 1;
}

int umber_studio_thumb_set_target(umber_studio_thumb *th, int wanted, uint64_t key, umber_rect logical_rect) {
    if (th == NULL) {
        return 0;
    }
    int changed = (key != th->key) ? 1 : 0;
    if (changed) {
        th->key = key;
        th->pending = 0;
        th->flash_sample = 0;
        th->urgent = 1;
        th->dirty = 1;
    }
    if (wanted == 0) {
        th->pixels.width = 0;
        th->has_area = 0;
    }
    if (wanted == th->wanted && logical_rect.x == th->logical_rect.x && logical_rect.y == th->logical_rect.y &&
        logical_rect.w == th->logical_rect.w && logical_rect.h == th->logical_rect.h) {
        return changed;
    }
    th->wanted = wanted;
    th->logical_rect = logical_rect;
    th->dirty = 1;
    return 1;
}

void umber_studio_thumb_mark_dirty(umber_studio_thumb *th) {
    if (th != NULL) {
        th->dirty = 1;
    }
}

void umber_studio_thumb_set_suppressed(umber_studio_thumb *th, int suppressed) {
    if (th == NULL) {
        return;
    }
    int next = suppressed != 0;
    if (th->suppressed && !next) {
        th->dirty = 1;
    }
    th->suppressed = next;
}

void umber_studio_thumb_set_flash(umber_studio_thumb *th, uint64_t flash_until_ms, int flash_active) {
    if (th == NULL) {
        return;
    }
    th->flash_until_ms = flash_until_ms;
    th->flash_active = flash_active != 0;
}

int umber_studio_thumb_due_ms(umber_studio_thumb *th, int studio_active, uint64_t now_ms) {
    if (th == NULL || !studio_active || th->wanted == 0 || th->pending != 0 || !th->has_area || th->suppressed) {
        return -1;
    }
    if (th->flash_sample && !th->flash_active && now_ms >= th->flash_until_ms) {
        th->flash_sample = 0;
        th->dirty = 1;
    }
    if (!th->dirty && !th->flash_sample) {
        return -1;
    }
    uint64_t due = th->sampled_at_ms + UMBER_STUDIO_THUMB_INTERVAL_MS;
    if (!th->dirty && th->flash_until_ms > due) {
        due = th->flash_until_ms;
    }
    if (th->urgent || now_ms >= due) {
        return 0;
    }
    return (int)(due - now_ms);
}

static float command_reach(const umber_frame *frame, const umber_command *cmd) {
    if (cmd->kind == UMBER_SHADOW) {
        return 4.0f * fabsf(cmd->p[0]);
    }
    if (cmd->kind == UMBER_LENS && frame->lenses != NULL && cmd->ref < frame->lens_count) {
        const umber_lens *l = &frame->lenses[cmd->ref];
        return 4.0f * fmaxf(fabsf(l->reach), fabsf(l->deviation));
    }
    if (cmd->kind == UMBER_MATERIAL && frame->placements != NULL && cmd->ref < frame->placement_count &&
        frame->materials != NULL) {
        uint32_t m = frame->placements[cmd->ref].material;
        if (m < frame->material_count) {
            const umber_material *mat = &frame->materials[m];
            return 4.0f * fmaxf(fabsf(mat->frost), fmaxf(fabsf(mat->rim_band), fabsf(mat->elevation)));
        }
    }
    return 0.0f;
}

uint32_t umber_studio_thumb_hash_frame(const umber_frame *frame, umber_rect crop_px, uint32_t backdrop_rev,
                                       const float *backdrop_pan3) {
    uint32_t crc = 0;
    if (frame != NULL) {
        crc = crc32_update(crc, &frame->clear, sizeof frame->clear);
        uint32_t turn_end = 0;
        for (uint32_t i = 0; i < frame->count; i++) {
            const umber_command *c = &frame->commands[i];
            if (c->kind == UMBER_TURN) {
                uint32_t rem = frame->count - i - 1u;
                uint32_t span = c->ref < rem ? c->ref : rem;
                if (i + 1u + span > turn_end) {
                    turn_end = i + 1u + span;
                }
            }
            float reach = command_reach(frame, c);
            umber_rect box = {c->x - reach, c->y - reach, c->w + 2.0f * reach, c->h + 2.0f * reach};
            if (i >= turn_end && !rects_intersect(box, crop_px, NULL)) {
                continue;
            }
            crc = crc32_update(crc, &c->kind, sizeof c->kind);
            crc = crc32_update(crc, &c->clip, sizeof c->clip);
            crc = crc32_update(crc, &c->element, sizeof c->element);
            crc = crc32_update(crc, &c->x, 4 * sizeof(float));
            crc = crc32_update(crc, c->radii, sizeof c->radii);
            crc = crc32_update(crc, &c->colour, 2 * sizeof(uint32_t));
            crc = crc32_update(crc, c->p, sizeof c->p);
            crc = crc32_update(crc, &c->ref, sizeof c->ref);
            crc = crc32_update(crc, &c->plane, sizeof c->plane);
            crc = crc32_update(crc, &c->reflect, sizeof c->reflect);
            if (c->clip > 0 && frame->clips != NULL && c->clip <= frame->clip_count) {
                crc = crc32_update(crc, &frame->clips[4 * (c->clip - 1)], 4 * sizeof(int32_t));
            }
            if (c->kind == UMBER_TEXT && c->text != NULL && c->length > 0) {
                crc = crc32_update(crc, c->text, c->length);
            }
            if (c->kind == UMBER_LENS && frame->lenses != NULL && c->ref < frame->lens_count) {
                crc = crc32_update(crc, &frame->lenses[c->ref], sizeof *frame->lenses);
            }
            if (c->kind == UMBER_MATERIAL && frame->placements != NULL && c->ref < frame->placement_count) {
                const umber_material_placement *pl = &frame->placements[c->ref];
                crc = crc32_update(crc, pl, sizeof *pl);
                if (frame->materials != NULL && pl->material < frame->material_count) {
                    crc = crc32_update(crc, &frame->materials[pl->material], sizeof *frame->materials);
                }
            }
        }
    }
    if (backdrop_rev != 0u) {
        crc = crc32_update(crc, &backdrop_rev, sizeof backdrop_rev);
    }
    if (backdrop_pan3 != NULL) {
        crc = crc32_update(crc, backdrop_pan3, 3 * sizeof(float));
    }
    return crc;
}

int umber_studio_thumb_prepare(umber_studio_thumb *th, int studio_active, const umber_frame *frame,
                               const umber_rect *canvas_px, umber_rect bounds_px, float scale, uint32_t backdrop_rev,
                               const float *backdrop_pan3, uint64_t now_ms, umber_studio_thumb_crop *out_req) {
    if (th == NULL || !studio_active || th->wanted == 0) {
        return 0;
    }
    float s = scale > 0.0f ? scale : 1.0f;
    float ox = canvas_px != NULL ? canvas_px->x : 0.0f;
    float oy = canvas_px != NULL ? canvas_px->y : 0.0f;
    umber_rect rect = {ox + th->logical_rect.x * s, oy + th->logical_rect.y * s, th->logical_rect.w * s,
                       th->logical_rect.h * s};
    int visible = th->wanted == 2 && (canvas_px == NULL || rects_intersect(rect, *canvas_px, &rect)) &&
                  rects_intersect(rect, bounds_px, &rect);
    th->has_area = visible;
    if (!visible) {
        th->pixels.width = 0;
        return 0;
    }
    int32_t cx = (int32_t)floorf(rect.x);
    int32_t cy = (int32_t)floorf(rect.y);
    int32_t cw = (int32_t)ceilf(rect.x + rect.w) - cx;
    int32_t ch = (int32_t)ceilf(rect.y + rect.h) - cy;
    uint32_t paint = umber_studio_thumb_hash_frame(frame, rect, backdrop_rev, backdrop_pan3);
    if (cx != th->crop[0] || cy != th->crop[1] || cw != th->crop[2] || ch != th->crop[3] || paint != th->paint_crc) {
        th->crop[0] = cx;
        th->crop[1] = cy;
        th->crop[2] = cw;
        th->crop[3] = ch;
        th->paint_crc = paint;
        th->dirty = 1;
    }
    int due = umber_studio_thumb_due_ms(th, studio_active, now_ms) == 0;
    if ((due || th->pending != 0) && th->flash_active) {
        th->flash_sample = 1;
    }
    if (due && out_req != NULL) {
        *out_req = (umber_studio_thumb_crop){
            .seq = th->next_seq++,
            .key = th->key,
            .x = cx,
            .y = cy,
            .w = cw,
            .h = ch,
        };
    }
    return due ? 1 : 0;
}

void umber_studio_thumb_begin(umber_studio_thumb *th, uint64_t seq, uint64_t now_ms) {
    if (th == NULL || seq == 0) {
        return;
    }
    th->pending = seq;
    th->pending_key = th->key;
    th->pending_since_ms = now_ms;
    th->sampled_at_ms = now_ms;
    th->dirty = 0;
    th->urgent = 0;
}

void umber_studio_thumb_cancel(umber_studio_thumb *th, uint64_t seq) {
    if (th == NULL || th->pending == 0) {
        return;
    }
    if (seq == 0 || seq == th->pending) {
        th->pending = 0;
        th->dirty = 1;
    }
}

int umber_studio_thumb_on_record_flags(umber_studio_thumb *th, uint64_t seq, uint32_t record_flags) {
    if (th == NULL || seq == 0 || th->pending != seq) {
        return 0;
    }
    if ((record_flags & UMBER_RECORD_SKIPPED) != 0) {
        umber_studio_thumb_cancel(th, seq);
        return 1;
    }
    return 0;
}

int umber_studio_thumb_accepts(const umber_studio_thumb *th, const umber_studio_thumb_pixels *pixels) {
    if (th == NULL || pixels == NULL) {
        return 0;
    }
    return (pixels->seq == th->pending && th->pending_key == th->key && th->wanted != 0 && th->has_area &&
            pixels->width > 0 && pixels->height > 0)
               ? 1
               : 0;
}

int umber_studio_thumb_finish(umber_studio_thumb *th, const umber_studio_thumb_pixels *pixels, uint64_t now_ms) {
    if (th == NULL || pixels == NULL || pixels->seq != th->pending) {
        return 0;
    }
    int matches = (th->pending_key == th->key && th->wanted != 0 && th->has_area);
    int accepted = matches && pixels->width > 0 && pixels->height > 0;
    if (matches && !accepted) {
        th->dirty = 1;
    }
    th->pending = 0;
    th->sampled_at_ms = now_ms;
    if (accepted) {
        th->pixels = *pixels;
        th->pixels_key = th->pending_key;
        th->revision++;
    }
    return accepted ? 1 : 0;
}

int umber_studio_thumb_poll_target(umber_studio_thumb *th, umber_target *target, int32_t crop_x, int32_t crop_y,
                                   int32_t crop_w, int32_t crop_h, uint64_t now_ms) {
    if (th == NULL || target == NULL || th->pending == 0) {
        return 0;
    }
    if (!umber_target_done(target)) {
        if (now_ms >= th->pending_since_ms + UMBER_STUDIO_THUMB_POLL_TIMEOUT_MS) {
            umber_studio_thumb_cancel(th, th->pending);
        }
        return 0;
    }
    int tw = 0;
    int th_px = 0;
    if (!umber_target_captured(target, &tw, &th_px) || tw <= 0 || th_px <= 0) {
        umber_studio_thumb_cancel(th, th->pending);
        return 0;
    }
    size_t bytes = (size_t)tw * (size_t)th_px * 4u;
    uint8_t *rgba = malloc(bytes);
    if (rgba == NULL) {
        umber_studio_thumb_cancel(th, th->pending);
        return 0;
    }
    umber_studio_thumb_pixels scaled = {.seq = th->pending};
    if (umber_target_read(target, rgba, bytes)) {
        (void)umber_studio_thumb_scale_rgba(rgba, tw, th_px, tw * 4, crop_x, crop_y, crop_w, crop_h, 1, &scaled);
    }
    free(rgba);
    return umber_studio_thumb_finish(th, &scaled, now_ms);
}

int umber_studio_thumb_pixels_get(const umber_studio_thumb *th, umber_studio_thumb_pixels *out_pixels,
                                  uint64_t *out_revision) {
    if (th == NULL || th->pixels.width <= 0 || th->pixels.height <= 0) {
        return 0;
    }
    if (out_pixels != NULL) {
        *out_pixels = th->pixels;
    }
    if (out_revision != NULL) {
        *out_revision = th->revision;
    }
    return 1;
}

int umber_studio_thumb_scale_rgba(const uint8_t *src_rgba, int src_w, int src_h, int src_stride, int32_t crop_x,
                                  int32_t crop_y, int32_t crop_w, int32_t crop_h, int premultiplied,
                                  umber_studio_thumb_pixels *out) {
    if (src_rgba == NULL || out == NULL || src_w <= 0 || src_h <= 0 || src_stride < src_w * 4) {
        return 0;
    }
    int32_t x0 = crop_w > 0 ? (crop_x > 0 ? crop_x : 0) : 0;
    int32_t y0 = crop_h > 0 ? (crop_y > 0 ? crop_y : 0) : 0;
    int32_t x1 = crop_w > 0 ? (crop_x + crop_w < src_w ? crop_x + crop_w : src_w) : src_w;
    int32_t y1 = crop_h > 0 ? (crop_y + crop_h < src_h ? crop_y + crop_h : src_h) : src_h;
    int vis_w = (int)(x1 - x0);
    int vis_h = (int)(y1 - y0);
    if (vis_w <= 0 || vis_h <= 0) {
        return 0;
    }
    float fit = fminf((float)UMBER_STUDIO_THUMB_WIDTH / (float)vis_w, (float)UMBER_STUDIO_THUMB_HEIGHT / (float)vis_h);
    int dw = (int)lroundf((float)vis_w * fit);
    int dh = (int)lroundf((float)vis_h * fit);
    dw = dw < 1 ? 1 : (dw > UMBER_STUDIO_THUMB_WIDTH ? UMBER_STUDIO_THUMB_WIDTH : dw);
    dh = dh < 1 ? 1 : (dh > UMBER_STUDIO_THUMB_HEIGHT ? UMBER_STUDIO_THUMB_HEIGHT : dh);
    memset(out->rgba, 0, sizeof out->rgba);
    uint8_t *dst_bytes = (uint8_t *)out->rgba;
    for (int y = 0; y < dh; y++) {
        float sy = ((float)y + 0.5f) * (float)vis_h / (float)dh - 0.5f;
        int sy0 = (int)floorf(sy);
        float fy = sy - (float)sy0;
        int ry0 = y0 + (sy0 < 0 ? 0 : (sy0 >= vis_h ? vis_h - 1 : sy0));
        int ry1 = y0 + (sy0 + 1 < 0 ? 0 : (sy0 + 1 >= vis_h ? vis_h - 1 : sy0 + 1));
        const uint8_t *row0 = src_rgba + (size_t)ry0 * (size_t)src_stride;
        const uint8_t *row1 = src_rgba + (size_t)ry1 * (size_t)src_stride;
        for (int x = 0; x < dw; x++) {
            float sx = ((float)x + 0.5f) * (float)vis_w / (float)dw - 0.5f;
            int sx0 = (int)floorf(sx);
            float fx = sx - (float)sx0;
            int rx0 = x0 + (sx0 < 0 ? 0 : (sx0 >= vis_w ? vis_w - 1 : sx0));
            int rx1 = x0 + (sx0 + 1 < 0 ? 0 : (sx0 + 1 >= vis_w ? vis_w - 1 : sx0 + 1));
            const uint8_t *p00 = row0 + rx0 * 4;
            const uint8_t *p10 = row0 + rx1 * 4;
            const uint8_t *p01 = row1 + rx0 * 4;
            const uint8_t *p11 = row1 + rx1 * 4;
            uint8_t *dst = dst_bytes + 4 * (y * UMBER_STUDIO_THUMB_WIDTH + x);
            for (int c = 0; c < 4; c++) {
                float top = (float)p00[c] + ((float)p10[c] - (float)p00[c]) * fx;
                float bot = (float)p01[c] + ((float)p11[c] - (float)p01[c]) * fx;
                int v = (int)lroundf(top + (bot - top) * fy);
                dst[c] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
            }
            if (premultiplied && dst[3] > 0 && dst[3] < 255) {
                unsigned a = dst[3];
                for (int c = 0; c < 3; c++) {
                    unsigned u = ((unsigned)dst[c] * 255u + a / 2u) / a;
                    dst[c] = (uint8_t)(u > 255u ? 255u : u);
                }
            }
        }
    }
    out->width = dw;
    out->height = dh;
    return 1;
}
