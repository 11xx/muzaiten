/* Two-pass measure-then-place Studio panel, 8 schema-driven widget renderers,
 * virtualized grouped item list, unified Inspector/Diagnostics HUD, and Help modal. */
#include "studio_internal.h"

static umber_rect clip_rect_from_i32(const int32_t c[4]) {
    return (umber_rect){(float)c[0], (float)c[1], (float)(c[2] > 0 ? c[2] : 0), (float)(c[3] > 0 ? c[3] : 0)};
}

static umber_rect rect_intersect(umber_rect a, umber_rect b) {
    float x0 = fmaxf(a.x, b.x);
    float y0 = fmaxf(a.y, b.y);
    float x1 = fminf(a.x + a.w, b.x + b.w);
    float y1 = fminf(a.y + a.h, b.y + b.h);
    return (umber_rect){x0, y0, fmaxf(0.0f, x1 - x0), fmaxf(0.0f, y1 - y0)};
}

void umber_studio_priv_set_clip(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, const int32_t *rect) {
    if (rect != NULL) {
        st->active_clip_set = 1;
        memcpy(st->active_clip, rect, 4 * sizeof(int32_t));
    } else {
        st->active_clip_set = 0;
        memset(st->active_clip, 0, sizeof st->active_clip);
    }
    if (ops != NULL && ops->clip != NULL) {
        ops->clip(ops->user, rect);
    }
}

void umber_studio_priv_record_hit(umber_studio_ctx *st, int in_popout, int kind, umber_rect box, float track_x,
                                  float track_w, int index, uint64_t handle, float lo, float hi, float step,
                                  const char *arg, const char *arg2) {
    if (st == NULL || kind == ST_HIT_NONE) {
        return;
    }
    int surf = in_popout != 0 ? 1 : 0;
    if (st->hit_count[surf] >= ST_MAX_HITS) {
        return;
    }
    umber_rect eff = box;
    if (st->active_clip_set) {
        eff = rect_intersect(box, clip_rect_from_i32(st->active_clip));
    }
    if (eff.w <= 0.0f || eff.h <= 0.0f) {
        return;
    }
    if (st->card_recording) {
        float bot = eff.y + eff.h;
        if (bot > st->card_metrics.max_card_hit_bottom) {
            st->card_metrics.max_card_hit_bottom = bot;
        }
    }
    st_hit_region *h = &st->hits[surf][st->hit_count[surf]++];
    *h = (st_hit_region){
        .kind = kind,
        .box = eff,
        .track_x = track_w > 0.0f ? track_x : eff.x,
        .track_w = track_w > 0.0f ? track_w : eff.w,
        .index = index,
        .handle = handle,
        .lo = lo,
        .hi = hi,
        .step = step,
    };
    st_strlcpy(h->arg, arg, sizeof h->arg);
    st_strlcpy(h->arg2, arg2, sizeof h->arg2);
}

int umber_studio_priv_is_hovered(const umber_studio_ctx *st, int in_popout, int kind, int index, const char *arg) {
    int surf = in_popout != 0 ? 1 : 0;
    if (st == NULL || st->hover_surface != surf || st->hover_kind != kind || st->hover_index != index) {
        return 0;
    }
    if (arg != NULL && arg[0] != '\0' && strcmp(st->hover_arg, arg) != 0) {
        return 0;
    }
    return 1;
}

static int wrap_ui_lines(umber_studio_ctx *st, int sz, int weight, float max_w, const char *src, char out[][160],
                         int max_lines) {
    if (src == NULL || src[0] == '\0' || max_lines <= 0) {
        return 0;
    }
    int count = 0;
    const char *p = src;
    while (*p != '\0' && count < max_lines) {
        while (*p == ' ') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        char line[160] = "";
        size_t len = 0;
        while (*p != '\0' && *p != '\n') {
            const char *ws = p;
            while (*p != '\0' && *p != ' ' && *p != '\n') {
                p++;
            }
            size_t wlen = (size_t)(p - ws);
            char cand[160];
            size_t clen = 0;
            if (len > 0 && len + 1 < sizeof cand) {
                memcpy(cand, line, len);
                cand[len] = ' ';
                clen = len + 1;
            }
            size_t copy = wlen < sizeof cand - 1 - clen ? wlen : sizeof cand - 1 - clen;
            memcpy(cand + clen, ws, copy);
            clen += copy;
            cand[clen] = '\0';
            if (len > 0 && umber_studio_measure_ui(st, sz, weight, cand, (int)clen) > max_w) {
                p = ws;
                break;
            }
            memcpy(line, cand, clen + 1);
            len = clen;
            while (*p == ' ') {
                p++;
            }
        }
        if (*p == '\n') {
            p++;
        }
        if (len > 0) {
            st_strlcpy(out[count++], line, 160);
        }
    }
    return count;
}

static void draw_chip(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout, umber_rect box,
                      const char *label, int active, int accent, int hit_kind, int idx, uint64_t handle,
                      const char *arg, const char *arg2) {
    int hov = st->dragging_kind == ST_HIT_NONE && umber_studio_priv_is_hovered(st, in_popout, hit_kind, idx, arg);
    float hair = fmaxf(1.0f, roundf(d));
    uint32_t bg = st_rgba(hov ? 46 : 34, hov ? 53 : 39, hov ? 67 : 49, 255);
    uint32_t bd = st_rgba(hov ? 104 : 66, hov ? 120 : 74, hov ? 148 : 88, 255);
    uint32_t fg = st_rgba(hov ? 234 : 206, hov ? 240 : 214, hov ? 250 : 228, 255);
    if (accent) {
        bg = st_rgba(hov ? 232 : 214, hov ? 136 : 118, hov ? 68 : 52, 255);
        bd = bg;
        fg = st_rgba(18, 20, 24, 255);
    } else if (active) {
        bg = st_rgba(hov ? 66 : 54, hov ? 88 : 72, hov ? 118 : 98, 255);
        bd = st_rgba(hov ? 162 : 134, hov ? 202 : 178, hov ? 255 : 242, 255);
        fg = st_rgba(244, 248, 254, 255);
    }
    ops->fill(ops->user, box.x, box.y, box.w, box.h, 5.0f * d, bg);
    if (!accent) {
        ops->border(ops->user, box.x, box.y, box.w, box.h, hair, 5.0f * d, bd);
    }
    int sz = (int)lroundf(11.5f * d);
    int wt = (active || accent) ? 600 : 400;
    float tw = umber_studio_measure_ui(st, sz, wt, label, -1);
    float tx = box.x + fmaxf(4.0f * d, (box.w - tw) * 0.5f);
    ops->text_ui(ops->user, tx, box.y, box.h, (float)sz, wt, fg, label, (uint32_t)strlen(label));
    if (hit_kind != ST_HIT_NONE) {
        umber_studio_priv_record_hit(st, in_popout, hit_kind, box, 0.0f, 0.0f, idx, handle, 0.0f, 0.0f, 0.0f, arg,
                                     arg2);
    }
}

static float slider_row_height(float d) {
    return roundf(38.0f * d);
}

static void draw_slider_row(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout, float x,
                            float y, float w, const char *label, const char *val_str, float val, float lo, float hi,
                            float step, int hit_kind, int idx, uint64_t handle, const char *part_arg, int editable) {
    int lbl_sz = (int)lroundf(12.0f * d);
    int val_sz = (int)lroundf(11.5f * d);
    float row_h = roundf(18.0f * d);
    float hair = fmaxf(1.0f, roundf(d));
    ops->text_ui(ops->user, x, y, row_h, (float)lbl_sz, 500, st_rgba(206, 214, 228, 255), label,
                 (uint32_t)strlen(label));
    int is_edit = editable && st->editing_text && st->edit_handle == handle &&
                  strcmp(st->edit_part, part_arg != NULL ? part_arg : "") == 0;
    const char *shown = is_edit ? st->edit_buf : (val_str != NULL ? val_str : "");
    float rw = fmaxf(54.0f * d, (float)strlen(shown) * umber_studio_mono_advance(st, val_sz, 400) + 12.0f * d);
    umber_rect rbox = {x + w - rw, y, rw, row_h};
    ops->fill(ops->user, rbox.x, rbox.y, rbox.w, rbox.h, 4.0f * d,
              is_edit ? st_rgba(42, 54, 74, 255) : st_rgba(28, 33, 42, 255));
    ops->border(ops->user, rbox.x, rbox.y, rbox.w, rbox.h, hair, 4.0f * d,
                is_edit ? st_rgba(245, 196, 70, 255) : st_rgba(64, 72, 86, 255));
    ops->text_mono(ops->user, rbox.x + 6.0f * d, rbox.y, rbox.h, (float)val_sz, 400, st_rgba(240, 244, 250, 255), shown,
                   (uint32_t)strlen(shown));
    if (editable) {
        umber_studio_priv_record_hit(st, in_popout, ST_HIT_READOUT_EDIT, rbox, 0.0f, 0.0f, idx, handle, lo, hi, step,
                                     part_arg, "");
    }
    int hot =
        (st->dragging_kind == hit_kind && st->dragging_index == idx) ||
        (st->dragging_kind == ST_HIT_NONE && umber_studio_priv_is_hovered(st, in_popout, hit_kind, idx, part_arg));
    float ty = y + row_h + roundf(6.0f * d);
    float th = roundf(6.0f * d);
    umber_rect track = umber_snap_rect(x, ty, w, th, 1.0f, 1.0f);
    ops->fill(ops->user, track.x, track.y, track.w, track.h, track.h * 0.5f,
              hot ? st_rgba(54, 62, 78, 255) : st_rgba(44, 50, 62, 255));
    float t = hi > lo ? st_clampf(0.0f, 1.0f, (val - lo) / (hi - lo)) : 0.0f;
    ops->fill(ops->user, track.x, track.y, fmaxf(track.h, t * track.w), track.h, track.h * 0.5f,
              hot ? st_rgba(148, 198, 255, 255) : st_rgba(118, 174, 246, 255));
    float hr = roundf((hot ? 8.5f : 6.5f) * d);
    float hx = track.x + t * track.w;
    float hy = track.y + track.h * 0.5f;
    ops->fill(ops->user, hx - hr - d, hy - hr - d, (hr + d) * 2.0f, (hr + d) * 2.0f, hr + d, st_rgba(20, 23, 29, 255));
    ops->fill(ops->user, hx - hr, hy - hr, hr * 2.0f, hr * 2.0f, hr, st_rgba(248, 250, 255, 255));
    float pad_x = roundf(7.0f * d);
    float hit_top = fmaxf(rbox.y + rbox.h, track.y - roundf(6.0f * d));
    float hit_bot = fminf(y + slider_row_height(d), track.y + track.h + roundf(6.0f * d));
    umber_rect hit = {track.x - pad_x, hit_top, track.w + 2.0f * pad_x, fmaxf(track.h, hit_bot - hit_top)};
    umber_studio_priv_record_hit(st, in_popout, hit_kind, hit, track.x, track.w, idx, handle, lo, hi, step, part_arg,
                                 "");
}

static float hsv_picker_height(float d) {
    return roundf(108.0f * d) + 3.0f * roundf(8.0f * d) + 2.0f * roundf(13.0f * d) + roundf(20.0f * d);
}

static void draw_hsv_bars(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout, float x,
                          float hy, float w, uint64_t handle, const char *part_key, uint32_t cur_rgba) {
    float bar_h = roundf(13.0f * d);
    umber_rect hue_bar = umber_snap_rect(x, hy, w, bar_h, 1.0f, 1.0f);
    float seg_w = hue_bar.w / 6.0f;
    for (int i = 0; i < 6; i++) {
        uint32_t c0 = umber_studio_hsva_to_rgba(60.0f * (float)i, 1.0f, 1.0f, 1.0f);
        uint32_t c1 = umber_studio_hsva_to_rgba(60.0f * (float)(i + 1), 1.0f, 1.0f, 1.0f);
        ops->gradient(ops->user, hue_bar.x + seg_w * (float)i, hue_bar.y, seg_w + 1.0f, hue_bar.h, 0.0f, c0, c1, 0.0f);
    }
    float hx = hue_bar.x + st_clampf(0.0f, 1.0f, st->hsv_h / 360.0f) * hue_bar.w;
    float hr = roundf(7.0f * d);
    ops->border(ops->user, hx - hr, hue_bar.y + hue_bar.h * 0.5f - hr, hr * 2.0f, hr * 2.0f, 1.5f * d, hr,
                st_rgba(255, 255, 255, 255));
    umber_studio_priv_record_hit(
        st, in_popout, ST_HIT_PICKER_HUE,
        (umber_rect){hue_bar.x - 7.0f * d, hue_bar.y - 3.0f * d, hue_bar.w + 14.0f * d, hue_bar.h + 6.0f * d},
        hue_bar.x, hue_bar.w, 0, handle, 0.0f, 360.0f, 1.0f, part_key, "");
    float ay = hue_bar.y + hue_bar.h + roundf(8.0f * d);
    umber_rect alpha_bar = umber_snap_rect(x, ay, w, bar_h, 1.0f, 1.0f);
    float tw = alpha_bar.w / 16.0f;
    float th = alpha_bar.h * 0.5f;
    for (int r = 0; r < 2; r++) {
        for (int c = 0; c < 16; c++) {
            unsigned g = (r + c) % 2 ? 210u : 145u;
            ops->fill(ops->user, alpha_bar.x + tw * (float)c, alpha_bar.y + th * (float)r, tw + 0.5f, th + 0.5f, 0.0f,
                      st_rgba(g, g, g, 255));
        }
    }
    ops->gradient(ops->user, alpha_bar.x, alpha_bar.y, alpha_bar.w, alpha_bar.h, 0.0f, cur_rgba & 0x00ffffffu,
                  cur_rgba | 0xff000000u, 0.0f);
    float ax = alpha_bar.x + st_clampf(0.0f, 1.0f, st->hsv_a) * alpha_bar.w;
    ops->border(ops->user, ax - hr, alpha_bar.y + alpha_bar.h * 0.5f - hr, hr * 2.0f, hr * 2.0f, 1.5f * d, hr,
                st_rgba(255, 255, 255, 255));
    umber_studio_priv_record_hit(
        st, in_popout, ST_HIT_PICKER_ALPHA,
        (umber_rect){alpha_bar.x - 7.0f * d, alpha_bar.y - 3.0f * d, alpha_bar.w + 14.0f * d, alpha_bar.h + 6.0f * d},
        alpha_bar.x, alpha_bar.w, 0, handle, 0.0f, 1.0f, 0.01f, part_key, "");
}

static float draw_hsv_picker(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout, float x,
                             float y, float w, uint64_t handle, const char *part_key) {
    float sv_h = roundf(108.0f * d);
    umber_rect sv = umber_snap_rect(x, y, w, sv_h, 1.0f, 1.0f);
    uint32_t pure_hue = umber_studio_hsva_to_rgba(st->hsv_h, 1.0f, 1.0f, 1.0f);
    uint32_t cur_rgba = umber_studio_hsva_to_rgba(st->hsv_h, st->hsv_s, st->hsv_v, st->hsv_a);
    ops->fill(ops->user, sv.x, sv.y, sv.w, sv.h, 0.0f, pure_hue);
    ops->gradient(ops->user, sv.x, sv.y, sv.w, sv.h, 0.0f, st_rgba(255, 255, 255, 255), st_rgba(255, 255, 255, 0),
                  0.0f);
    ops->gradient(ops->user, sv.x, sv.y, sv.w, sv.h, 0.0f, st_rgba(0, 0, 0, 0), st_rgba(0, 0, 0, 255), 90.0f);
    ops->border(ops->user, sv.x, sv.y, sv.w, sv.h, fmaxf(1.0f, roundf(d)), 0.0f, st_rgba(74, 82, 98, 255));
    float sx = sv.x + st_clampf(0.0f, 1.0f, st->hsv_s) * sv.w;
    float sy = sv.y + (1.0f - st_clampf(0.0f, 1.0f, st->hsv_v)) * sv.h;
    float rr = roundf(6.0f * d);
    ops->border(ops->user, sx - rr, sy - rr, rr * 2.0f, rr * 2.0f, 1.5f * d, rr, st_rgba(255, 255, 255, 255));
    umber_studio_priv_record_hit(st, in_popout, ST_HIT_PICKER_SV, sv, sv.x, sv.w, 0, handle, 0.0f, 1.0f, 0.0f, part_key,
                                 "");
    draw_hsv_bars(st, ops, d, in_popout, x, sv.y + sv.h + roundf(8.0f * d), w, handle, part_key, cur_rgba);
    float ry = sv.y + sv.h + 3.0f * roundf(8.0f * d) + 2.0f * roundf(13.0f * d);
    float rh = roundf(20.0f * d);
    float hair = fmaxf(1.0f, roundf(d));
    ops->fill(ops->user, x, ry, rh, rh, 4.0f * d, cur_rgba);
    ops->border(ops->user, x, ry, rh, rh, hair, 4.0f * d, st_rgba(120, 128, 142, 255));
    char hex[32];
    umber_studio_format_hex_rgba(cur_rgba, st->hsv_has_alpha || st->hsv_a < 0.999f, hex, sizeof hex);
    char lbl[48];
    snprintf(lbl, sizeof lbl, "%s  %d%%", hex, (int)lroundf(st->hsv_a * 100.0f));
    int is_edit = st->editing_text && st->edit_handle == handle;
    const char *shown = is_edit ? st->edit_buf : lbl;
    umber_rect rbox = {x + rh + 8.0f * d, ry, w - rh - 8.0f * d, rh};
    ops->fill(ops->user, rbox.x, rbox.y, rbox.w, rbox.h, 4.0f * d,
              is_edit ? st_rgba(42, 54, 74, 255) : st_rgba(28, 33, 42, 255));
    ops->border(ops->user, rbox.x, rbox.y, rbox.w, rbox.h, hair, 4.0f * d,
                is_edit ? st_rgba(245, 196, 70, 255) : st_rgba(64, 72, 86, 255));
    ops->text_mono(ops->user, rbox.x + 6.0f * d, rbox.y, rbox.h, 11.5f * d, 400, st_rgba(240, 244, 250, 255), shown,
                   (uint32_t)strlen(shown));
    umber_studio_priv_record_hit(st, in_popout, ST_HIT_READOUT_EDIT, rbox, 0.0f, 0.0f, 0, handle, 0.0f, 0.0f, 0.0f,
                                 part_key, "");
    return hsv_picker_height(d);
}

static float layout_choice_row(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                               float x, float y, float w, const st_item_storage *sel, int hit_kind, int include_all,
                               int draw_pass) {
    float ch = roundf(22.0f * d);
    float gap = roundf(4.0f * d);
    float cx = x;
    float cy = y;
    int sz = (int)lroundf(11.5f * d);
    int total = sel->choice_count + (include_all ? 1 : 0);
    for (int i = 0; i < total; i++) {
        int is_all = include_all && i == 0;
        int ci = include_all ? i - 1 : i;
        const char *lbl = is_all ? "All" : sel->choice_labels[ci];
        const char *val = is_all ? "all" : sel->choice_values[ci];
        int active = is_all ? 0 : sel->choice_active[ci];
        float cw = fminf(w, ceilf(umber_studio_measure_ui(st, sz, active ? 600 : 400, lbl, -1)) + 16.0f * d);
        if (cx > x && cx + cw > x + w) {
            cx = x;
            cy += ch + gap;
        }
        if (draw_pass) {
            draw_chip(st, ops, d, in_popout, (umber_rect){cx, cy, cw, ch}, lbl, active, 0, hit_kind, is_all ? -1 : ci,
                      sel->handle, val, lbl);
        }
        cx += cw + gap;
    }
    return (cy + ch) - y;
}

static float layout_colour_widget(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                                  float x, float y, float w, const st_item_storage *sel, int draw_pass) {
    float cur_y = y;
    float gap = roundf(6.0f * d);
    float ch = roundf(22.0f * d);
    if (sel->colour_slot_count > 0) {
        float sw = floorf((w - gap * (float)(sel->colour_slot_count - 1)) / (float)sel->colour_slot_count);
        for (int i = 0; i < sel->colour_slot_count; i++) {
            if (draw_pass) {
                draw_chip(st, ops, d, in_popout, (umber_rect){x + (sw + gap) * (float)i, cur_y, sw, ch},
                          sel->colour_slot_labels[i], i == sel->colour_slot_active, 0, ST_HIT_COLOUR_SLOT, i,
                          sel->handle, sel->colour_slot_keys[i], "");
            }
        }
        cur_y += ch + gap;
    }
    const char *pk =
        (sel->colour_slot_count > 0 && sel->colour_slot_active >= 0 && sel->colour_slot_active < sel->colour_slot_count)
            ? sel->colour_slot_keys[sel->colour_slot_active]
            : "";
    if (draw_pass) {
        umber_studio_priv_sync_hsv(st, sel);
        cur_y += draw_hsv_picker(st, ops, d, in_popout, x, cur_y, w, sel->handle, pk);
    } else {
        cur_y += hsv_picker_height(d);
    }
    if ((sel->flags & UMBER_STUDIO_ITEM_HAS_ANGLE) != 0) {
        cur_y += gap;
        if (draw_pass) {
            char abuf[24];
            snprintf(abuf, sizeof abuf, "%d deg", (int)lroundf(sel->colour_angle));
            draw_slider_row(st, ops, d, in_popout, x, cur_y, w, "Angle", abuf, sel->colour_angle, 0.0f, 360.0f, 1.0f,
                            ST_HIT_COLOUR_ANGLE, 0, sel->handle, "angle", 0);
        }
        cur_y += slider_row_height(d);
    }
    return cur_y - y;
}

static float layout_compound_widget(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                                    float x, float y, float w, const st_item_storage *sel, int draw_pass) {
    float cur_y = y;
    float gap = roundf(6.0f * d);
    float ch = roundf(22.0f * d);
    if ((sel->flags & UMBER_STUDIO_ITEM_HAS_UNIFORM_SPLIT) != 0) {
        if (draw_pass) {
            float hw = floorf((w - gap) * 0.5f);
            draw_chip(st, ops, d, in_popout, (umber_rect){x, cur_y, hw, ch}, "Uniform", !sel->compound_split, 0,
                      ST_HIT_COMPOUND_SPLIT, 0, sel->handle, "uniform", "");
            draw_chip(st, ops, d, in_popout, (umber_rect){x + hw + gap, cur_y, hw, ch}, "Split", sel->compound_split, 0,
                      ST_HIT_COMPOUND_SPLIT, 1, sel->handle, "split", "");
        }
        cur_y += ch + gap;
    }
    for (int i = 0; i < sel->compound_count; i++) {
        if (draw_pass) {
            char vb[32];
            umber_studio_priv_format_slider_val(sel->compound_fmt[i], sel->compound_val[i], vb, sizeof vb);
            draw_slider_row(st, ops, d, in_popout, x, cur_y, w, sel->compound_labels[i], vb, sel->compound_val[i],
                            sel->compound_min[i], sel->compound_max[i], sel->compound_step[i], ST_HIT_COMPOUND_SLIDER,
                            i, sel->handle, sel->compound_keys[i], 0);
        }
        cur_y += slider_row_height(d) + (i + 1 < sel->compound_count ? gap : 0.0f);
    }
    return cur_y - y;
}

static float layout_notice_widget(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                                  float x, float y, float w, const st_item_storage *sel, int draw_pass) {
    float cur_y = y;
    float gap = roundf(6.0f * d);
    float ch = roundf(22.0f * d);
    char lines[4][160];
    int nl = wrap_ui_lines(st, (int)lroundf(11.5f * d), 400, w - 12.0f * d,
                           sel->disabled_reason[0] != '\0' ? sel->disabled_reason : sel->summary, lines, 4);
    float lh = roundf(15.0f * d);
    float nh = fmaxf(roundf(26.0f * d), (float)nl * lh + 10.0f * d);
    if (draw_pass) {
        ops->fill(ops->user, x, cur_y, w, nh, 5.0f * d, st_rgba(38, 34, 28, 255));
        ops->border(ops->user, x, cur_y, w, nh, fmaxf(1.0f, roundf(d)), 5.0f * d, st_rgba(168, 128, 66, 255));
        for (int i = 0; i < nl; i++) {
            ops->text_ui(ops->user, x + 6.0f * d, cur_y + 5.0f * d + (float)i * lh, lh, 11.5f * d, 400,
                         st_rgba(242, 224, 188, 255), lines[i], (uint32_t)strlen(lines[i]));
        }
    }
    cur_y += nh;
    if (sel->notice_action_label[0] != '\0') {
        cur_y += gap;
        if (draw_pass) {
            draw_chip(st, ops, d, in_popout, (umber_rect){x, cur_y, w, ch}, sel->notice_action_label, 0, 1,
                      ST_HIT_NOTICE_ACTION, 0, sel->handle, sel->notice_action_value, sel->notice_action_label);
        }
        cur_y += ch;
    }
    return cur_y - y;
}

static float layout_card_widget(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                                float x, float y, float w, const st_item_storage *sel, int draw_pass) {
    float cur_y = y;
    float gap = roundf(6.0f * d);
    float ch = roundf(22.0f * d);
    switch (sel->widget_kind) {
    case UMBER_STUDIO_W_SLIDER: {
        if (draw_pass) {
            draw_slider_row(st, ops, d, in_popout, x, cur_y, w, "Value", sel->value,
                            umber_studio_priv_parse_item_float(sel), sel->min_val, sel->max_val, sel->step,
                            ST_HIT_SLIDER, 0, sel->handle, "", 1);
        }
        cur_y += slider_row_height(d) + gap;
        if (draw_pass) {
            float bw = floorf((w - 2.0f * gap) / 3.0f);
            draw_chip(st, ops, d, in_popout, (umber_rect){x, cur_y, bw, ch}, "Min", 0, 0, ST_HIT_SNAP_BTN, 0,
                      sel->handle, "min", "");
            draw_chip(st, ops, d, in_popout, (umber_rect){x + bw + gap, cur_y, bw, ch}, "Def", 0, 0, ST_HIT_SNAP_BTN, 1,
                      sel->handle, "default", "");
            draw_chip(st, ops, d, in_popout, (umber_rect){x + 2.0f * (bw + gap), cur_y, bw, ch}, "Max", 0, 0,
                      ST_HIT_SNAP_BTN, 2, sel->handle, "max", "");
        }
        return (cur_y + ch) - y;
    }
    case UMBER_STUDIO_W_TOGGLE: {
        int on = strcmp(sel->value, "true") == 0 || strcmp(sel->value, "1") == 0 || strcmp(sel->value, "on") == 0;
        if (draw_pass) {
            draw_chip(st, ops, d, in_popout, (umber_rect){x, cur_y, roundf(96.0f * d), ch}, on ? "Enabled" : "Disabled",
                      on, 0, ST_HIT_TOGGLE, 0, sel->handle, on ? "false" : "true", "");
        }
        return ch;
    }
    case UMBER_STUDIO_W_CHOICE:
        return layout_choice_row(st, ops, d, in_popout, x, cur_y, w, sel, ST_HIT_CHOICE, 0, draw_pass);
    case UMBER_STUDIO_W_BITMASK:
        return layout_choice_row(st, ops, d, in_popout, x, cur_y, w, sel, ST_HIT_BITMASK, 1, draw_pass);
    case UMBER_STUDIO_W_COLOUR:
        return layout_colour_widget(st, ops, d, in_popout, x, cur_y, w, sel, draw_pass);
    case UMBER_STUDIO_W_COMPOUND:
        return layout_compound_widget(st, ops, d, in_popout, x, cur_y, w, sel, draw_pass);
    case UMBER_STUDIO_W_TEXT: {
        float rh = roundf(24.0f * d);
        if (draw_pass) {
            int is_edit = st->editing_text && st->edit_handle == sel->handle;
            const char *shown = is_edit ? st->edit_buf : sel->value;
            umber_rect box = {x, cur_y, w, rh};
            ops->fill(ops->user, box.x, box.y, box.w, box.h, 4.0f * d,
                      is_edit ? st_rgba(42, 54, 74, 255) : st_rgba(26, 30, 38, 255));
            ops->border(ops->user, box.x, box.y, box.w, box.h, fmaxf(1.0f, roundf(d)), 4.0f * d,
                        is_edit ? st_rgba(245, 196, 70, 255) : st_rgba(72, 82, 98, 255));
            ops->text_mono(ops->user, box.x + 6.0f * d, box.y, box.h, 11.5f * d, 400, st_rgba(240, 244, 250, 255),
                           shown, (uint32_t)strlen(shown));
            umber_studio_priv_record_hit(st, in_popout, ST_HIT_READOUT_EDIT, box, 0.0f, 0.0f, 0, sel->handle, 0.0f,
                                         0.0f, 0.0f, "", "");
        }
        return rh;
    }
    case UMBER_STUDIO_W_NOTICE:
    default:
        return layout_notice_widget(st, ops, d, in_popout, x, cur_y, w, sel, draw_pass);
    }
}

static float layout_inspector_card(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                                   const st_item_storage *sel, float x, float y, float w, int draw_pass) {
    float pad = roundf(10.0f * d);
    float gap = roundf(6.0f * d);
    float ix = x + pad;
    float iw = fmaxf(40.0f * d, w - 2.0f * pad);
    float cy = y + pad;
    float head_h = roundf(22.0f * d);
    if (draw_pass) {
        ops->text_ui(ops->user, ix, cy, head_h, 13.0f * d, 600, st_rgba(244, 248, 255, 255), sel->label,
                     (uint32_t)strlen(sel->label));
        float bw = roundf(48.0f * d);
        float iw_btn = roundf(22.0f * d);
        draw_chip(st, ops, d, in_popout, (umber_rect){ix + iw - bw, cy, bw, head_h}, "Reset", 0, 0,
                  ST_HIT_RESET_ITEM_BTN, 0, sel->handle, "", "");
        draw_chip(st, ops, d, in_popout, (umber_rect){ix + iw - 2.0f * bw - gap, cy, bw, head_h}, "Byp",
                  (sel->flags & UMBER_STUDIO_ITEM_BYPASSED) != 0, 0, ST_HIT_BYPASS_BTN, 0, sel->handle, "", "");
        draw_chip(st, ops, d, in_popout, (umber_rect){ix + iw - 2.0f * bw - 2.0f * gap - iw_btn, cy, iw_btn, head_h},
                  "i", st->info_open, 0, ST_HIT_INFO_BTN, 0, sel->handle, "", "");
    }
    cy += head_h + gap;
    if (sel->subtitle[0] != '\0') {
        char sub[2][160];
        int nl = wrap_ui_lines(st, (int)lroundf(11.0f * d), 400, iw, sel->subtitle, sub, 2);
        float lh = roundf(14.0f * d);
        for (int i = 0; i < nl; i++) {
            if (draw_pass) {
                ops->text_ui(ops->user, ix, cy, lh, 11.0f * d, 400, st_rgba(148, 160, 180, 255), sub[i],
                             (uint32_t)strlen(sub[i]));
            }
            cy += lh;
        }
        cy += gap;
    }
    if (st->info_open && sel->summary[0] != '\0') {
        char doc[4][160];
        int nl = wrap_ui_lines(st, (int)lroundf(11.0f * d), 400, iw, sel->summary, doc, 4);
        float lh = roundf(14.0f * d);
        for (int i = 0; i < nl; i++) {
            if (draw_pass) {
                ops->text_ui(ops->user, ix, cy, lh, 11.0f * d, 400, st_rgba(180, 198, 224, 255), doc[i],
                             (uint32_t)strlen(doc[i]));
            }
            cy += lh;
        }
        cy += gap;
    }
    cy += layout_card_widget(st, ops, d, in_popout, ix, cy, iw, sel, draw_pass);
    const char *clamp = st->clamp_notice[0] != '\0' ? st->clamp_notice : sel->clamp_reason;
    if (clamp[0] != '\0') {
        cy += gap;
        float lh = roundf(14.0f * d);
        if (draw_pass) {
            ops->text_ui(ops->user, ix, cy, lh, 10.5f * d, 400, st_rgba(244, 192, 92, 255), clamp,
                         (uint32_t)strlen(clamp));
        }
        cy += lh;
    }
    return (cy + pad) - y;
}

static float draw_inspector_toolbar(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                                    float x, float y, float w) {
    if ((st->cfg.features & UMBER_STUDIO_FEAT_INSPECTOR) == 0) {
        return 0.0f;
    }
    float cur_y = y;
    float gap = roundf(4.0f * d);
    float ch = roundf(20.0f * d);
    uint32_t parts = umber_studio_inspector_parts(st);
    static const char *const PLABELS[5] = {"Boxes", "Heat", "Lenses", "Totals", "Events"};
    static const uint32_t PBITS[5] = {UMBER_INSPECT_BOXES, UMBER_INSPECT_HEAT, UMBER_INSPECT_LENSES,
                                      UMBER_INSPECT_TOTALS, UMBER_INSPECT_EVENTS};
    float cw = floorf((w - 5.0f * gap) / 6.0f);
    for (int i = 0; i < 5; i++) {
        draw_chip(st, ops, d, in_popout, (umber_rect){x + (cw + gap) * (float)i, cur_y, cw, ch}, PLABELS[i],
                  (parts & PBITS[i]) != 0, 0, ST_HIT_INSPECT_PART, i, (uint64_t)PBITS[i], PLABELS[i], "");
    }
    umber_inspector_heat hm = umber_studio_inspector_heat_mode(st);
    draw_chip(st, ops, d, in_popout, (umber_rect){x + (cw + gap) * 5.0f, cur_y, cw, ch},
              hm == UMBER_HEAT_GPU ? "GPU" : "CPU", hm == UMBER_HEAT_GPU, 0, ST_HIT_INSPECT_HEAT, 0, 0,
              hm == UMBER_HEAT_GPU ? "cpu" : "gpu", "");
    cur_y += ch + gap;
    char diag_line[160] = "";
    if (st->has_diag) {
        double overdraw = 0.0;
        if ((st->last_rec.flags & UMBER_RECORD_VIEWPORT_EXTENT) != 0 && st->last_rec.viewport_width > 0 &&
            st->last_rec.viewport_height > 0) {
            uint64_t vp = 0;
            for (int k = 0; k < UMBER_STAT_KINDS; k++) {
                vp += st->last_rec.viewport_kind_pixels[k];
            }
            overdraw = (double)vp / ((double)st->last_rec.viewport_width * (double)st->last_rec.viewport_height);
        }
        snprintf(diag_line, sizeof diag_line, "opt %u->%u | ovd %.2fx | ovf %u | %s",
                 st->last_diag.instances_before_optimization, st->last_diag.instances_after_optimization, overdraw,
                 st->last_overflow,
                 st->glass_tier == UMBER_GLASS_FALLBACK  ? "fb"
                 : st->glass_tier == UMBER_GLASS_REDUCED ? "red"
                 : umber_studio_live_glass_bypassed(st)  ? "live"
                                                         : "full");
    } else {
        snprintf(diag_line, sizeof diag_line, "glass %s",
                 st->glass_tier == UMBER_GLASS_FALLBACK ? "fallback"
                 : umber_studio_live_glass_bypassed(st) ? "live"
                                                        : "full");
    }
    float cap_w = (st->cfg.features & UMBER_STUDIO_FEAT_CAPTURE) != 0 ? roundf(62.0f * d) : 0.0f;
    float text_w = w - (cap_w > 0.0f ? cap_w + gap : 0.0f);
    float adv = fmaxf(1.0f, umber_studio_mono_advance(st, (int)lroundf(10.0f * d), 400));
    size_t max_chars = text_w > adv ? (size_t)floorf(text_w / adv) : 0;
    size_t dlen = strlen(diag_line);
    if (dlen > max_chars) {
        dlen = max_chars;
    }
    if (dlen > 0) {
        ops->text_mono(ops->user, x, cur_y, ch, 10.0f * d, 400, st_rgba(164, 186, 214, 255), diag_line, (uint32_t)dlen);
    }
    if (cap_w > 0.0f) {
        draw_chip(st, ops, d, in_popout, (umber_rect){x + w - cap_w, cur_y, cap_w, ch}, ".umbf", 0, 1,
                  ST_HIT_CAPTURE_BTN, 0, 0, "capture", "");
    }
    return (cur_y + ch + gap) - y;
}

static float draw_element_context(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                                  float x, float y, float w) {
    float cur_y = y;
    float gap = roundf(4.0f * d);
    float ch = roundf(20.0f * d);
    int sz = (int)lroundf(11.0f * d);
    if (st->crumb_count > 0) {
        float cx = x;
        for (int i = 0; i < st->crumb_count; i++) {
            float cw = fminf(w, ceilf(umber_studio_measure_ui(st, sz, 500, st->crumb_labels[i], -1)) + 12.0f * d);
            if (cx > x && cx + cw > x + w) {
                cx = x;
                cur_y += ch + gap;
            }
            draw_chip(st, ops, d, in_popout, (umber_rect){cx, cur_y, cw, ch}, st->crumb_labels[i],
                      i == st->crumb_count - 1, 0, ST_HIT_CRUMB, i, st->tree_stamp, "crumb", st->crumb_labels[i]);
            cx += cw + gap;
        }
        cur_y += ch + gap;
    }
    if (st->part_count > 0) {
        float cx = x;
        for (int i = 0; i < st->part_count; i++) {
            float cw = fminf(w, ceilf(umber_studio_measure_ui(st, sz, 500, st->part_labels[i], -1)) + 12.0f * d);
            if (cx > x && cx + cw > x + w) {
                cx = x;
                cur_y += ch + gap;
            }
            draw_chip(st, ops, d, in_popout, (umber_rect){cx, cur_y, cw, ch}, st->part_labels[i], st->part_active[i], 0,
                      ST_HIT_PART_CHIP, i, st->tree_stamp, "part", st->part_labels[i]);
            cx += cw + gap;
        }
        cur_y += ch + gap;
    }
    if (st->scope_label[0] != '\0' || st->scope_choice_count > 0) {
        if (st->scope_label[0] != '\0') {
            char sb[160];
            snprintf(sb, sizeof sb, "%s (%d)", st->scope_label, st->visible_count);
            ops->text_ui(ops->user, x, cur_y, roundf(15.0f * d), 11.0f * d, 500, st_rgba(160, 178, 206, 255), sb,
                         (uint32_t)strlen(sb));
            cur_y += roundf(17.0f * d);
        }
        if (st->scope_choice_count > 0) {
            float cx = x;
            for (int i = 0; i < st->scope_choice_count; i++) {
                float cw = fminf(w, ceilf(umber_studio_measure_ui(st, sz, 500, st->scope_labels[i], -1)) + 12.0f * d);
                if (cx > x && cx + cw > x + w) {
                    cx = x;
                    cur_y += ch + gap;
                }
                draw_chip(st, ops, d, in_popout, (umber_rect){cx, cur_y, cw, ch}, st->scope_labels[i],
                          st->scope_active[i], 0, ST_HIT_SCOPE_CHOICE, i, 0, st->scope_values[i], "");
                cx += cw + gap;
            }
            cur_y += ch + gap;
        }
    }
    if (st->mat_available) {
        draw_chip(st, ops, d, in_popout, (umber_rect){x, cur_y, w, ch},
                  st->mat_current[0] != '\0' ? st->mat_current : "Material", st->mat_open, 0, ST_HIT_MATERIAL_TOGGLE, 0,
                  0, "", "");
        cur_y += ch + gap;
        if (st->mat_open) {
            for (int i = 0; i < st->mat_count && i < 6; i++) {
                draw_chip(st, ops, d, in_popout, (umber_rect){x + 8.0f * d, cur_y, w - 8.0f * d, ch}, st->mat_labels[i],
                          st->mat_active[i], 0, ST_HIT_MATERIAL_PICK, i, st->mat_handles[i], "", "");
                cur_y += ch + gap;
            }
        }
    }
    return cur_y - y;
}

static void draw_item_list(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout, float x,
                           float y, float w, float h, const int32_t panel_clip[4]) {
    if (h <= 4.0f * d) {
        return;
    }
    int surf = in_popout != 0 ? 1 : 0;
    st->list_view_rect[surf] = (umber_rect){x, y, w, h};
    st->list_view_h = h;
    float row_h = roundf(26.0f * d);
    float grp_h = roundf(18.0f * d);
    float total_h = 0.0f;
    const char *prev_grp = "";
    for (int i = 0; i < st->item_count; i++) {
        if (st->items[i].group[0] != '\0' && strcmp(prev_grp, st->items[i].group) != 0) {
            total_h += grp_h;
            prev_grp = st->items[i].group;
        }
        total_h += row_h;
    }
    for (int i = 0; i < st->attr_count; i++) {
        total_h += roundf(18.0f * d);
    }
    st->list_content_h = total_h;
    float max_scroll = fmaxf(0.0f, total_h - h);
    st->list_scroll = st_clampf(0.0f, max_scroll, st->list_scroll);
    int32_t lclip[4] = {(int32_t)floorf(x), (int32_t)floorf(y), (int32_t)ceilf(w), (int32_t)ceilf(h)};
    umber_studio_priv_set_clip(st, ops, lclip);
    float cy = y - st->list_scroll;
    prev_grp = "";
    for (int i = 0; i < st->item_count; i++) {
        const st_item_storage *it = &st->items[i];
        if (it->group[0] != '\0' && strcmp(prev_grp, it->group) != 0) {
            if (cy + grp_h >= y && cy < y + h) {
                ops->text_ui(ops->user, x + 2.0f * d, cy, grp_h, 10.5f * d, 600, st_rgba(128, 144, 168, 255), it->group,
                             (uint32_t)strlen(it->group));
            }
            cy += grp_h;
            prev_grp = it->group;
        }
        if (cy + row_h >= y && cy < y + h) {
            int sel = it->handle == st->sel_handle;
            int hov =
                st->dragging_kind == ST_HIT_NONE && umber_studio_priv_is_hovered(st, in_popout, ST_HIT_ITEM_ROW, i, "");
            uint32_t bg = sel ? st_rgba(52, 68, 94, 255) : (hov ? st_rgba(36, 42, 54, 255) : st_rgba(26, 30, 38, 255));
            ops->fill(ops->user, x, cy + 1.0f, w - 6.0f * d, row_h - 2.0f, 4.0f * d, bg);
            float lx = x + 6.0f * d;
            if ((it->flags & UMBER_STUDIO_ITEM_MODIFIED) != 0) {
                ops->fill(ops->user, lx, cy + row_h * 0.5f - 3.0f * d, 6.0f * d, 6.0f * d, 3.0f * d,
                          st_rgba(245, 178, 62, 255));
                lx += 10.0f * d;
            }
            if (it->has_resolved_light && it->has_resolved_dark) {
                float sw = row_h - 10.0f * d;
                float half_sw = floorf(sw * 0.5f);
                ops->fill(ops->user, lx, cy + 5.0f * d, half_sw, sw, 2.0f * d, it->resolved_light);
                ops->fill(ops->user, lx + half_sw, cy + 5.0f * d, sw - half_sw, sw, 2.0f * d, it->resolved_dark);
                lx += row_h - 6.0f * d;
            } else if (it->has_resolved_colour || it->has_resolved_light || it->has_resolved_dark) {
                uint32_t sw_col = it->has_resolved_colour
                                      ? it->resolved_colour
                                      : (it->has_resolved_light ? it->resolved_light : it->resolved_dark);
                ops->fill(ops->user, lx, cy + 5.0f * d, row_h - 10.0f * d, row_h - 10.0f * d, 3.0f * d, sw_col);
                lx += row_h - 6.0f * d;
            }
            ops->text_ui(ops->user, lx, cy, row_h, 11.5f * d, sel ? 600 : 400, st_rgba(232, 238, 248, 255), it->label,
                         (uint32_t)strlen(it->label));
            float vw = (float)strlen(it->value) * umber_studio_mono_advance(st, (int)lroundf(10.5f * d), 400);
            ops->text_mono(ops->user, x + w - 12.0f * d - vw, cy, row_h, 10.5f * d, 400, st_rgba(164, 178, 200, 255),
                           it->value, (uint32_t)strlen(it->value));
            umber_studio_priv_record_hit(st, in_popout, ST_HIT_ITEM_ROW, (umber_rect){x, cy, w - 6.0f * d, row_h}, 0.0f,
                                         0.0f, i, it->handle, 0.0f, 0.0f, 0.0f, "", "");
        }
        cy += row_h;
    }
    for (int i = 0; i < st->attr_count; i++) {
        float ah = roundf(18.0f * d);
        if (cy + ah >= y && cy < y + h) {
            char kv[160];
            snprintf(kv, sizeof kv, "%s = %s", st->attr_keys[i], st->attr_vals[i]);
            ops->text_mono(ops->user, x + 4.0f * d, cy, ah, 10.5f * d, 400, st_rgba(168, 184, 206, 255), kv,
                           (uint32_t)strlen(kv));
        }
        cy += ah;
    }
    if (max_scroll > 0.5f) {
        float th = fmaxf(18.0f * d, h * (h / total_h));
        float ty = y + (h - th) * (st->list_scroll / max_scroll);
        ops->fill(ops->user, x + w - 4.0f * d, ty, 3.0f * d, th, 1.5f * d, st_rgba(110, 124, 148, 200));
    }
    umber_studio_priv_set_clip(st, ops, panel_clip);
}

static float draw_panel_header(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float d, int in_popout,
                               float x, float y, float w) {
    float cur_y = y;
    float gap = roundf(4.0f * d);
    float hh = roundf(24.0f * d);
    ops->text_ui(ops->user, x, cur_y, hh, 13.0f * d, 700, st_rgba(244, 248, 255, 255), st->title,
                 (uint32_t)strlen(st->title));
    umber_studio_priv_record_hit(st, in_popout, ST_HIT_PANEL_DRAG, (umber_rect){x, cur_y, w * 0.45f, hh}, 0.0f, 0.0f, 0,
                                 0, 0.0f, 0.0f, 0.0f, "", "");
    float bw = roundf(24.0f * d);
    float rx = x + w;
    rx -= bw;
    draw_chip(st, ops, d, in_popout, (umber_rect){rx, cur_y, bw, hh}, "?", st->help_open, 0, ST_HIT_HELP_BTN, 0, 0, "",
              "");
    rx -= bw + gap;
    draw_chip(st, ops, d, in_popout, (umber_rect){rx, cur_y, bw, hh}, "B", st->boxes_on, 0, ST_HIT_BOXES_BTN, 0, 0, "",
              "");
    rx -= roundf(36.0f * d) + gap;
    draw_chip(st, ops, d, in_popout, (umber_rect){rx, cur_y, roundf(36.0f * d), hh}, "Pop", st->popout_open, 0,
              ST_HIT_POPOUT_BTN, 0, 0, "", "");
    rx -= roundf(42.0f * d) + gap;
    draw_chip(st, ops, d, in_popout, (umber_rect){rx, cur_y, roundf(42.0f * d), hh}, "Save", 0, st->dirty_count > 0,
              ST_HIT_SAVE_BTN, 0, 0, "", "");
    rx -= roundf(42.0f * d) + gap;
    draw_chip(st, ops, d, in_popout, (umber_rect){rx, cur_y, roundf(42.0f * d), hh}, "Cmp", st->comparing, 0,
              ST_HIT_COMPARE_BTN, 0, 0, "", "");
    cur_y += hh + gap;
    if ((st->cfg.features & UMBER_STUDIO_FEAT_FRAMING) != 0 && st->preset_count > 0) {
        float pw = floorf((w - gap * (float)(st->preset_count - 1)) / (float)st->preset_count);
        float ph = roundf(20.0f * d);
        for (int i = 0; i < st->preset_count; i++) {
            draw_chip(st, ops, d, in_popout, (umber_rect){x + (pw + gap) * (float)i, cur_y, pw, ph},
                      st->preset_labels[i], strcmp(st->frame_id, st->preset_ids[i]) == 0, 0, ST_HIT_FRAME_PRESET, i, 0,
                      st->preset_ids[i], "");
        }
        cur_y += ph + gap;
    }
    if (st->tab_count > 0) {
        float tw = floorf((w - gap * (float)(st->tab_count - 1)) / (float)st->tab_count);
        float th = roundf(22.0f * d);
        for (int i = 0; i < st->tab_count; i++) {
            draw_chip(st, ops, d, in_popout, (umber_rect){x + (tw + gap) * (float)i, cur_y, tw, th}, st->tab_labels[i],
                      strcmp(st->active_tab, st->tab_ids[i]) == 0, 0, ST_HIT_TAB, i, 0, st->tab_ids[i], "");
        }
        cur_y += th + gap;
    }
    return cur_y - y;
}

void umber_studio_draw_panel(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, umber_rect bounds, float density,
                             int in_popout) {
    if (st == NULL || ops == NULL || bounds.w <= 0.0f || bounds.h <= 0.0f) {
        return;
    }
    float d = (isfinite(density) && density > 0.0f) ? density : 1.0f;
    int surf = in_popout != 0 ? 1 : 0;
    st->hit_count[surf] = 0;
    st->has_card_metrics = 0;
    float hair = fmaxf(1.0f, roundf(d));
    float rad = in_popout ? 0.0f : roundf(10.0f * d);
    if (!in_popout && ops->shadow != NULL) {
        ops->shadow(ops->user, bounds.x, bounds.y + 4.0f * d, bounds.w, bounds.h, rad, 18.0f * d,
                    st_rgba(0, 0, 0, 140));
    }
    ops->fill(ops->user, bounds.x, bounds.y, bounds.w, bounds.h, rad, st_rgba(20, 23, 29, 248));
    if (!in_popout) {
        ops->border(ops->user, bounds.x, bounds.y, bounds.w, bounds.h, hair, rad, st_rgba(68, 78, 96, 255));
    }
    int32_t pclip[4] = {(int32_t)floorf(bounds.x), (int32_t)floorf(bounds.y), (int32_t)ceilf(bounds.w),
                        (int32_t)ceilf(bounds.h)};
    umber_studio_priv_set_clip(st, ops, pclip);
    float pad = roundf(10.0f * d);
    float ix = bounds.x + pad;
    float iy = bounds.y + pad;
    float iw = fmaxf(40.0f * d, bounds.w - 2.0f * pad);
    iy += draw_panel_header(st, ops, d, in_popout, ix, iy, iw);
    iy += draw_inspector_toolbar(st, ops, d, in_popout, ix, iy, iw);
    iy += draw_element_context(st, ops, d, in_popout, ix, iy, iw);
    const st_item_storage *sel = umber_studio_priv_find_item_const(st, st->sel_handle);
    if (sel != NULL) {
        /* Two-pass measure-then-place: Pass 1 computes exact height with zero emission. */
        float card_h = layout_inspector_card(st, ops, d, in_popout, sel, ix, iy, iw, 0);
        float card_y = iy;
        ops->fill(ops->user, ix, card_y, iw, card_h, roundf(8.0f * d), st_rgba(28, 32, 41, 255));
        ops->border(ops->user, ix, card_y, iw, card_h, hair, roundf(8.0f * d), st_rgba(74, 86, 108, 255));
        st->card_metrics = (umber_studio_card_metrics){
            .card_top = card_y,
            .card_bottom = card_y + card_h,
            .list_top = card_y + card_h + roundf(8.0f * d),
            .max_card_hit_bottom = card_y,
        };
        st->card_recording = 1;
        int32_t cclip[4] = {(int32_t)floorf(ix), (int32_t)floorf(card_y), (int32_t)ceilf(iw), (int32_t)ceilf(card_h)};
        umber_studio_priv_set_clip(st, ops, cclip);
        (void)layout_inspector_card(st, ops, d, in_popout, sel, ix, card_y, iw, 1);
        umber_studio_priv_set_clip(st, ops, pclip);
        st->card_recording = 0;
        st->has_card_metrics = 1;
        iy = st->card_metrics.list_top;
    }
    float rem_h = (bounds.y + bounds.h - pad) - iy;
    draw_item_list(st, ops, d, in_popout, ix, iy, iw, rem_h, pclip);
    umber_studio_priv_set_clip(st, ops, NULL);
}

void umber_studio_priv_draw_help_modal(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, int width, int height,
                                       float d) {
    static const char *const ROWS[] = {
        "? / Ctrl+H   Toggle this keyboard help modal",
        "Ctrl+B       Toggle OKLCH layout boxes overlay",
        "Ctrl+S       Save draft edits",
        "Ctrl+Z       Undo last edit",
        "Alt+Arrows   Step parent / child / sibling",
        "Wheel        Step hovered slider / hue / alpha",
        "Shift+Enter  Insert newline in pin note",
        "Esc          Close modal or cancel inline edit",
    };
    float mw = fminf((float)width - 32.0f * d, roundf(420.0f * d));
    float lh = roundf(18.0f * d);
    float pad = roundf(16.0f * d);
    float mh = 2.0f * pad + roundf(28.0f * d) + (float)(sizeof ROWS / sizeof *ROWS) * lh;
    float mx = floorf(((float)width - mw) * 0.5f);
    float my = floorf(((float)height - mh) * 0.5f);
    ops->fill(ops->user, 0.0f, 0.0f, (float)width, (float)height, 0.0f, st_rgba(8, 10, 14, 150));
    if (ops->shadow != NULL) {
        ops->shadow(ops->user, mx, my + 4.0f * d, mw, mh, 10.0f * d, 20.0f * d, st_rgba(0, 0, 0, 170));
    }
    ops->fill(ops->user, mx, my, mw, mh, 10.0f * d, st_rgba(22, 26, 34, 252));
    ops->border(ops->user, mx, my, mw, mh, fmaxf(1.0f, roundf(d)), 10.0f * d, st_rgba(116, 168, 240, 255));
    const char *hdr = "Studio Keyboard Shortcuts";
    ops->text_ui(ops->user, mx + pad, my + pad, roundf(22.0f * d), 14.0f * d, 700, st_rgba(244, 248, 255, 255), hdr,
                 (uint32_t)strlen(hdr));
    draw_chip(st, ops, d, 0, (umber_rect){mx + mw - pad - roundf(50.0f * d), my + pad, roundf(50.0f * d), 22.0f * d},
              "Close", 0, 0, ST_HIT_HELP_CLOSE, 0, 0, "", "");
    float ry = my + pad + roundf(28.0f * d);
    for (size_t i = 0; i < sizeof ROWS / sizeof *ROWS; i++) {
        ops->text_mono(ops->user, mx + pad, ry + (float)i * lh, lh, 11.0f * d, 400, st_rgba(216, 224, 238, 255),
                       ROWS[i], (uint32_t)strlen(ROWS[i]));
    }
}
