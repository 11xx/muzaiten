/* Studio pointer, wheel, drag, keyboard, inline-edit, focus-loss, and cursor controller. */
#include "studio_internal.h"

static const st_hit_region *hit_at(const umber_studio_ctx *st, int surf, float px, float py) {
    for (int i = st->hit_count[surf] - 1; i >= 0; i--) {
        if (umber_rect_contains_pixel(st->hits[surf][i].box, px, py)) {
            return &st->hits[surf][i];
        }
    }
    return NULL;
}

static int cursor_for_hit(int kind) {
    switch (kind) {
    case ST_HIT_SLIDER:
    case ST_HIT_COMPOUND_SLIDER:
    case ST_HIT_PICKER_HUE:
    case ST_HIT_PICKER_ALPHA:
    case ST_HIT_COLOUR_ANGLE:
        return UMBER_STUDIO_CURSOR_EW_RESIZE;
    case ST_HIT_PICKER_SV:
        return UMBER_STUDIO_CURSOR_CROSSHAIR;
    case ST_HIT_READOUT_EDIT:
        return UMBER_STUDIO_CURSOR_TEXT;
    case ST_HIT_PANEL_DRAG:
        return UMBER_STUDIO_CURSOR_MOVE;
    case ST_HIT_NONE:
        return UMBER_STUDIO_CURSOR_DEFAULT;
    default:
        return UMBER_STUDIO_CURSOR_POINTER;
    }
}

static float quantize_step(float v, float lo, float hi, float step) {
    if (step > 0.0f) {
        v = lo + roundf((v - lo) / step) * step;
    }
    return st_clampf(lo, hi, v);
}

static int emit_dedup_value(umber_studio_ctx *st, int act_kind, uint64_t handle, const char *part, const char *val) {
    if (strcmp(st->last_emitted, val) == 0) {
        return 0;
    }
    st_strlcpy(st->last_emitted, val, sizeof st->last_emitted);
    umber_studio_push_action(st, act_kind, handle, "", "", part, val, 0);
    return 1;
}

static int emit_slider_val(umber_studio_ctx *st, float px) {
    float t =
        st->dragging_track_w > 0.0f ? st_clampf(0.0f, 1.0f, (px - st->dragging_track_x) / st->dragging_track_w) : 0.0f;
    float v = quantize_step(st->dragging_lo + t * (st->dragging_hi - st->dragging_lo), st->dragging_lo, st->dragging_hi,
                            st->dragging_step);
    st_item_storage *it = umber_studio_priv_find_item(st, st->dragging_handle);
    char buf[64];
    if (st->dragging_kind == ST_HIT_COMPOUND_SLIDER && it != NULL && st->dragging_index >= 0 &&
        st->dragging_index < it->compound_count) {
        it->compound_val[st->dragging_index] = v;
        umber_studio_priv_format_slider_val(it->compound_fmt[st->dragging_index], v, buf, sizeof buf);
        return emit_dedup_value(st, UMBER_STUDIO_ACT_SET_PART, st->dragging_handle, st->dragging_arg, buf);
    }
    if (st->dragging_kind == ST_HIT_COLOUR_ANGLE && it != NULL) {
        it->colour_angle = v;
        umber_studio_priv_format_slider_val(UMBER_STUDIO_FMT_INT, v, buf, sizeof buf);
        return emit_dedup_value(st, UMBER_STUDIO_ACT_SET_PART, st->dragging_handle, "angle", buf);
    }
    int fmt = it != NULL ? it->slider_format : UMBER_STUDIO_FMT_FLOAT;
    umber_studio_priv_format_slider_val(fmt, v, buf, sizeof buf);
    if (it != NULL) {
        st_strlcpy(it->value, buf, sizeof it->value);
    }
    return emit_dedup_value(st, UMBER_STUDIO_ACT_SET_VALUE, st->dragging_handle, "", buf);
}

static int emit_hsv_drag(umber_studio_ctx *st, float px, float py) {
    if (st->dragging_kind == ST_HIT_PICKER_SV) {
        float w = st->dragging_box.w > 0.0f ? st->dragging_box.w : 1.0f;
        float h = st->dragging_box.h > 0.0f ? st->dragging_box.h : 1.0f;
        st->hsv_s = st_clampf(0.0f, 1.0f, (px - st->dragging_box.x) / w);
        st->hsv_v = st_clampf(0.0f, 1.0f, 1.0f - (py - st->dragging_box.y) / h);
    } else if (st->dragging_kind == ST_HIT_PICKER_HUE) {
        float tw = st->dragging_track_w > 0.0f ? st->dragging_track_w : 1.0f;
        st->hsv_h = st_clampf(0.0f, 359.5f, 360.0f * (px - st->dragging_track_x) / tw);
    } else if (st->dragging_kind == ST_HIT_PICKER_ALPHA) {
        float tw = st->dragging_track_w > 0.0f ? st->dragging_track_w : 1.0f;
        st->hsv_a = st_clampf(0.0f, 1.0f, (px - st->dragging_track_x) / tw);
        st->hsv_has_alpha = st->hsv_a < 0.999f ? 1 : st->hsv_has_alpha;
    }
    uint32_t rgba = umber_studio_hsva_to_rgba(st->hsv_h, st->hsv_s, st->hsv_v, st->hsv_a);
    char hex[32];
    umber_studio_format_hex_rgba(rgba, st->hsv_has_alpha || st->hsv_a < 0.999f, hex, sizeof hex);
    st_item_storage *it = umber_studio_priv_find_item(st, st->dragging_handle);
    if (it != NULL) {
        if (it->colour_slot_count > 0 && it->colour_slot_active >= 0 &&
            it->colour_slot_active < it->colour_slot_count) {
            it->colour_slot_rgba[it->colour_slot_active] = rgba;
        }
        st_strlcpy(it->value, hex, sizeof it->value);
        it->has_resolved_colour = 1;
        it->resolved_colour = rgba;
    }
    int act = st->dragging_arg[0] != '\0' ? UMBER_STUDIO_ACT_SET_PART : UMBER_STUDIO_ACT_SET_VALUE;
    return emit_dedup_value(st, act, st->dragging_handle, st->dragging_arg, hex);
}

static void release_compare_and_drag(umber_studio_ctx *st) {
    if (st->comparing && st->dragging_kind == ST_HIT_COMPARE_BTN) {
        st->comparing = 0;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_COMPARE, 0, "", "", "", "", 0);
    }
    st->dragging_kind = ST_HIT_NONE;
    st->last_emitted[0] = '\0';
}

static void begin_drag(umber_studio_ctx *st, int surf, const st_hit_region *h, float px, float py) {
    st->dragging_kind = h->kind;
    st->dragging_surface = surf;
    st->dragging_index = h->index;
    st->dragging_handle = h->handle;
    st->dragging_box = h->box;
    st->dragging_track_x = h->track_x;
    st->dragging_track_w = h->track_w;
    st->dragging_lo = h->lo;
    st->dragging_hi = h->hi;
    st->dragging_step = h->step;
    st_strlcpy(st->dragging_arg, h->arg, sizeof st->dragging_arg);
    st->drag_anchor_x = px;
    st->drag_anchor_y = py;
    st->drag_panel_x0 = st->panel_rect.x;
    st->drag_panel_y0 = st->panel_rect.y;
    st->last_emitted[0] = '\0';
}

static int handle_chrome_click(umber_studio_ctx *st, int surf, const st_hit_region *h, float px, float py) {
    switch (h->kind) {
    case ST_HIT_TAB:
        st_strlcpy(st->active_tab, h->arg, sizeof st->active_tab);
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SELECT_TAB, 0, h->arg, "", "", h->arg, h->index);
        return 1;
    case ST_HIT_FRAME_PRESET:
        st_strlcpy(st->frame_id, h->arg, sizeof st->frame_id);
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SET_FRAME, 0, "", "", "", h->arg, h->index);
        return 1;
    case ST_HIT_POPOUT_BTN:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_POPOUT, 0, "", "", "", "", -1);
        return 1;
    case ST_HIT_SAVE_BTN:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SAVE, 0, "", "", "", "", 0);
        return 1;
    case ST_HIT_UNDO_BTN:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_UNDO, 0, "", "", "", "", 0);
        return 1;
    case ST_HIT_COMPARE_BTN:
        begin_drag(st, surf, h, px, py);
        st->comparing = 1;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_COMPARE, 0, "", "", "", "", 1);
        return 1;
    case ST_HIT_BOXES_BTN:
        st->boxes_on = !st->boxes_on;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_BOXES, 0, "", "", "", "", st->boxes_on);
        return 1;
    case ST_HIT_HELP_BTN:
    case ST_HIT_HELP_CLOSE:
        st->help_open = h->kind == ST_HIT_HELP_CLOSE ? 0 : !st->help_open;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_HELP, 0, "", "", "", "", st->help_open);
        return 1;
    case ST_HIT_CAPTURE_BTN:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_CAPTURE_UMBF, 0, "", "", "", "capture", 0);
        return 1;
    case ST_HIT_INSPECT_PART: {
        uint32_t bit = (uint32_t)h->handle;
        uint32_t next = umber_studio_inspector_parts(st) ^ bit;
        umber_studio_inspector_show(st, next, umber_studio_inspector_heat_mode(st));
        umber_studio_push_action(st, UMBER_STUDIO_ACT_INSPECTOR_TOGGLE, bit, "", "", "", h->arg, (next & bit) != 0);
        return 1;
    }
    case ST_HIT_INSPECT_HEAT: {
        umber_inspector_heat next = strcmp(h->arg, "gpu") == 0 ? UMBER_HEAT_GPU : UMBER_HEAT_CPU;
        umber_studio_inspector_show(st, umber_studio_inspector_parts(st), next);
        umber_studio_push_action(st, UMBER_STUDIO_ACT_INSPECTOR_HEAT, 0, "", "", "", h->arg, (int)next);
        return 1;
    }
    default:
        return 0;
    }
}

static int handle_click_hit(umber_studio_ctx *st, int surf, const st_hit_region *h, float px, float py) {
    if (handle_chrome_click(st, surf, h, px, py)) {
        return 1;
    }
    switch (h->kind) {
    case ST_HIT_INFO_BTN:
        st->info_open = !st->info_open;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_INFO, h->handle, "", "", "", "", st->info_open);
        return 1;
    case ST_HIT_BYPASS_BTN:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_BYPASS, h->handle, "", "", "", "", 0);
        return 1;
    case ST_HIT_RESET_ITEM_BTN:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_RESET_ITEM, h->handle, "", "", "", "", 0);
        return 1;
    case ST_HIT_SNAP_BTN:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SNAP, h->handle, "", "", "", h->arg, h->index);
        return 1;
    case ST_HIT_TOGGLE:
    case ST_HIT_CHOICE:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SET_VALUE, h->handle, "", "", "", h->arg, h->index);
        return 1;
    case ST_HIT_BITMASK:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SET_PART, h->handle, "", "", h->arg, "toggle", h->index);
        return 1;
    case ST_HIT_COLOUR_SLOT: {
        st_item_storage *it = umber_studio_priv_find_item(st, h->handle);
        if (it != NULL) {
            it->colour_slot_active = h->index;
            st->hsv_item = 0;
            umber_studio_priv_sync_hsv(st, it);
        }
        return 1;
    }
    case ST_HIT_COMPOUND_SPLIT: {
        st_item_storage *it = umber_studio_priv_find_item(st, h->handle);
        if (it != NULL) {
            it->compound_split = h->index != 0;
        }
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SET_PART, h->handle, "", "", "mode", h->arg, h->index);
        return 1;
    }
    case ST_HIT_NOTICE_ACTION:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_NOTICE_ACTION, h->handle, "", "", "", h->arg, 0);
        return 1;
    case ST_HIT_ITEM_ROW:
        umber_studio_set_selected(st, h->handle);
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SELECT_ITEM, h->handle, "", "", "", "", h->index);
        return 1;
    case ST_HIT_CRUMB:
    case ST_HIT_PART_CHIP: {
        char stamp_buf[32];
        snprintf(stamp_buf, sizeof stamp_buf, "%llu", (unsigned long long)h->handle);
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SELECT_NODE, h->handle, h->arg, h->arg2, "", stamp_buf, h->index);
        return 1;
    }
    case ST_HIT_SCOPE_CHOICE:
        umber_studio_push_action(st, UMBER_STUDIO_ACT_ELEMENT_SCOPE, 0, "", "", "", h->arg, h->index);
        return 1;
    case ST_HIT_MATERIAL_TOGGLE:
        st->mat_open = !st->mat_open;
        return 1;
    case ST_HIT_MATERIAL_PICK:
        st->mat_open = 0;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_PICK_MATERIAL, h->handle, "", "", "", "", h->index);
        return 1;
    case ST_HIT_READOUT_EDIT: {
        const st_item_storage *it = umber_studio_priv_find_item_const(st, h->handle);
        st->editing_text = 1;
        st->edit_handle = h->handle;
        st_strlcpy(st->edit_part, h->arg, sizeof st->edit_part);
        st_strlcpy(st->edit_buf, it != NULL ? it->value : "", sizeof st->edit_buf);
        st->edit_len = strlen(st->edit_buf);
        return 1;
    }
    default:
        return 0;
    }
}

static int handle_wheel(umber_studio_ctx *st, int surf, float px, float py, float dy) {
    const st_hit_region *h = hit_at(st, surf, px, py);
    float dir = dy > 0.0f ? -1.0f : (dy < 0.0f ? 1.0f : 0.0f);
    if (dir == 0.0f) {
        return 0;
    }
    if (h != NULL && (h->kind == ST_HIT_SLIDER || h->kind == ST_HIT_COMPOUND_SLIDER || h->kind == ST_HIT_PICKER_HUE ||
                      h->kind == ST_HIT_PICKER_ALPHA || h->kind == ST_HIT_COLOUR_ANGLE)) {
        st_item_storage *it = umber_studio_priv_find_item(st, h->handle);
        if (h->kind == ST_HIT_PICKER_HUE) {
            st->hsv_h = fmodf(st->hsv_h + dir * 5.0f + 360.0f, 360.0f);
            begin_drag(st, surf, h, px, py);
            emit_hsv_drag(st, h->track_x + (st->hsv_h / 360.0f) * h->track_w, py);
            st->dragging_kind = ST_HIT_NONE;
            return 1;
        }
        if (h->kind == ST_HIT_PICKER_ALPHA) {
            float a = st_clampf(0.0f, 1.0f, st->hsv_a + dir * 0.05f);
            begin_drag(st, surf, h, px, py);
            emit_hsv_drag(st, h->track_x + a * h->track_w, py);
            st->dragging_kind = ST_HIT_NONE;
            return 1;
        }
        if (it != NULL) {
            float step = h->step > 0.0f ? h->step : 1.0f;
            float cur =
                h->kind == ST_HIT_COMPOUND_SLIDER && h->index >= 0 && h->index < it->compound_count
                    ? it->compound_val[h->index]
                    : (h->kind == ST_HIT_COLOUR_ANGLE ? it->colour_angle : umber_studio_priv_parse_item_float(it));
            float nv = quantize_step(cur + dir * step, h->lo, h->hi, step);
            char buf[64];
            int fmt = h->kind == ST_HIT_COMPOUND_SLIDER && h->index >= 0 && h->index < it->compound_count
                          ? it->compound_fmt[h->index]
                          : (h->kind == ST_HIT_COLOUR_ANGLE ? UMBER_STUDIO_FMT_INT : it->slider_format);
            umber_studio_priv_format_slider_val(fmt, nv, buf, sizeof buf);
            if (h->kind == ST_HIT_COMPOUND_SLIDER && h->index >= 0 && h->index < it->compound_count) {
                it->compound_val[h->index] = nv;
                umber_studio_push_action(st, UMBER_STUDIO_ACT_SET_PART, h->handle, "", "", h->arg, buf, h->index);
            } else if (h->kind == ST_HIT_COLOUR_ANGLE) {
                it->colour_angle = nv;
                umber_studio_push_action(st, UMBER_STUDIO_ACT_SET_PART, h->handle, "", "", "angle", buf, 0);
            } else {
                st_strlcpy(it->value, buf, sizeof it->value);
                umber_studio_push_action(st, UMBER_STUDIO_ACT_SET_VALUE, h->handle, "", "", "", buf, 0);
            }
            return 1;
        }
    }
    if (umber_rect_contains_pixel(st->list_view_rect[surf], px, py)) {
        float max_s = fmaxf(0.0f, st->list_content_h - st->list_view_h);
        st->list_scroll = st_clampf(0.0f, max_s, st->list_scroll + dy * 36.0f * st->scale_y[surf]);
        return 1;
    }
    return 0;
}

int umber_studio_pointer(umber_studio_ctx *st, int in_popout, int kind, float x, float y, float wheel_dy) {
    if (st == NULL || !st->active) {
        return 0;
    }
    int surf = in_popout != 0 ? 1 : 0;
    float px = 0.0f;
    float py = 0.0f;
    umber_logical_to_pixel(x, y, st->scale_x[surf], st->scale_y[surf], &px, &py);
    if (kind == UMBER_STUDIO_PTR_LEAVE) {
        int had = st->hover_kind != ST_HIT_NONE || st->comparing || st->dragging_kind != ST_HIT_NONE;
        st->hover_kind = ST_HIT_NONE;
        st->cursor_hint = UMBER_STUDIO_CURSOR_DEFAULT;
        release_compare_and_drag(st);
        return had ? 1 : 0;
    }
    if (kind == UMBER_STUDIO_PTR_UP) {
        int was = st->dragging_kind != ST_HIT_NONE || st->comparing;
        release_compare_and_drag(st);
        return was ? 1 : 0;
    }
    if (kind == UMBER_STUDIO_PTR_WHEEL) {
        return handle_wheel(st, surf, px, py, wheel_dy);
    }
    if (kind == UMBER_STUDIO_PTR_MOVE) {
        if (st->dragging_kind != ST_HIT_NONE && st->dragging_surface == surf) {
            if (st->dragging_kind == ST_HIT_SLIDER || st->dragging_kind == ST_HIT_COMPOUND_SLIDER ||
                st->dragging_kind == ST_HIT_COLOUR_ANGLE) {
                return emit_slider_val(st, px);
            }
            if (st->dragging_kind == ST_HIT_PICKER_SV || st->dragging_kind == ST_HIT_PICKER_HUE ||
                st->dragging_kind == ST_HIT_PICKER_ALPHA) {
                return emit_hsv_drag(st, px, py);
            }
            if (st->dragging_kind == ST_HIT_PANEL_DRAG && !in_popout) {
                float dx = (px - st->drag_anchor_x) / st->scale_x[0];
                float dy = (py - st->drag_anchor_y) / st->scale_y[0];
                char sx_buf[24];
                char sy_buf[24];
                snprintf(sx_buf, sizeof sx_buf, "%.1f", (double)(st->drag_panel_x0 + dx));
                snprintf(sy_buf, sizeof sy_buf, "%.1f", (double)(st->drag_panel_y0 + dy));
                umber_studio_push_action(st, UMBER_STUDIO_ACT_SET_DOCK, 0, sx_buf, sy_buf, "", "float", 0);
                return 1;
            }
            return 1;
        }
        const st_hit_region *h = hit_at(st, surf, px, py);
        int nk = h != NULL ? h->kind : ST_HIT_NONE;
        int ni = h != NULL ? h->index : -1;
        int changed = (st->hover_surface != surf || st->hover_kind != nk || st->hover_index != ni);
        st->hover_surface = surf;
        st->hover_x = px;
        st->hover_y = py;
        st->hover_kind = nk;
        st->hover_index = ni;
        st_strlcpy(st->hover_arg, h != NULL ? h->arg : "", sizeof st->hover_arg);
        st->cursor_hint = cursor_for_hit(nk);
        return changed ? 1 : 0;
    }
    if (kind == UMBER_STUDIO_PTR_DOWN) {
        const st_hit_region *h = hit_at(st, surf, px, py);
        if (h == NULL) {
            if (st->editing_text) {
                st->editing_text = 0;
                return 1;
            }
            return 0;
        }
        if (h->kind != ST_HIT_READOUT_EDIT) {
            st->editing_text = 0;
        }
        if (h->kind == ST_HIT_SLIDER || h->kind == ST_HIT_COMPOUND_SLIDER || h->kind == ST_HIT_COLOUR_ANGLE) {
            begin_drag(st, surf, h, px, py);
            emit_slider_val(st, px);
            return 1;
        }
        if (h->kind == ST_HIT_PICKER_SV || h->kind == ST_HIT_PICKER_HUE || h->kind == ST_HIT_PICKER_ALPHA) {
            begin_drag(st, surf, h, px, py);
            emit_hsv_drag(st, px, py);
            return 1;
        }
        if (h->kind == ST_HIT_PANEL_DRAG) {
            begin_drag(st, surf, h, px, py);
            return 1;
        }
        return handle_click_hit(st, surf, h, px, py);
    }
    return 0;
}

void umber_studio_focus_lost(umber_studio_ctx *st) {
    if (st == NULL) {
        return;
    }
    release_compare_and_drag(st);
    st->editing_text = 0;
    st->hover_kind = ST_HIT_NONE;
    st->cursor_hint = UMBER_STUDIO_CURSOR_DEFAULT;
}

int umber_studio_text_input(umber_studio_ctx *st, const char *utf8) {
    if (st == NULL || !st->active || utf8 == NULL || utf8[0] == '\0') {
        return 0;
    }
    if (!st->editing_text && strcmp(utf8, "?") == 0) {
        st->help_open = !st->help_open;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_HELP, 0, "", "", "", "", st->help_open);
        return 1;
    }
    if (!st->editing_text) {
        return 0;
    }
    size_t add = strlen(utf8);
    if (st->edit_len + add >= sizeof st->edit_buf) {
        add = sizeof st->edit_buf - 1 - st->edit_len;
    }
    if (add == 0) {
        return 0;
    }
    memcpy(st->edit_buf + st->edit_len, utf8, add);
    st->edit_len += add;
    st->edit_buf[st->edit_len] = '\0';
    return 1;
}

int umber_studio_key(umber_studio_ctx *st, int key_code, int mods) {
    if (st == NULL || !st->active) {
        return 0;
    }
    if (st->editing_text) {
        if (key_code == UMBER_STUDIO_KEY_ESCAPE) {
            st->editing_text = 0;
            return 1;
        }
        if (key_code == UMBER_STUDIO_KEY_BACKSPACE) {
            while (st->edit_len > 0) {
                st->edit_len--;
                if (((unsigned char)st->edit_buf[st->edit_len] & 0xc0u) != 0x80u) {
                    break;
                }
            }
            st->edit_buf[st->edit_len] = '\0';
            return 1;
        }
        if (key_code == UMBER_STUDIO_KEY_ENTER) {
            int act = st->edit_part[0] != '\0' ? UMBER_STUDIO_ACT_SET_PART : UMBER_STUDIO_ACT_SET_VALUE;
            umber_studio_push_action(st, act, st->edit_handle, "", "", st->edit_part, st->edit_buf, 0);
            st->editing_text = 0;
            return 1;
        }
        return 0;
    }
    if (key_code == UMBER_STUDIO_KEY_HELP) {
        st->help_open = !st->help_open;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_HELP, 0, "", "", "", "", st->help_open);
        return 1;
    }
    if (key_code == UMBER_STUDIO_KEY_ESCAPE && st->help_open) {
        st->help_open = 0;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_HELP, 0, "", "", "", "", 0);
        return 1;
    }
    if (key_code == UMBER_STUDIO_KEY_BOXES) {
        st->boxes_on = !st->boxes_on;
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_BOXES, 0, "", "", "", "", st->boxes_on);
        return 1;
    }
    if (key_code == UMBER_STUDIO_KEY_SAVE) {
        umber_studio_push_action(st, UMBER_STUDIO_ACT_SAVE, 0, "", "", "", "", 0);
        return 1;
    }
    if (key_code == UMBER_STUDIO_KEY_UNDO) {
        umber_studio_push_action(st, UMBER_STUDIO_ACT_UNDO, 0, "", "", "", "", 0);
        return 1;
    }
    if (key_code == UMBER_STUDIO_KEY_POPOUT) {
        umber_studio_push_action(st, UMBER_STUDIO_ACT_TOGGLE_POPOUT, 0, "", "", "", "", -1);
        return 1;
    }
    if (key_code == UMBER_STUDIO_KEY_ISOLATE) {
        umber_studio_push_action(st, UMBER_STUDIO_ACT_ISOLATE_TOGGLE, 0, "", "", "", "", -1);
        return 1;
    }
    (void)mods;
    return 0;
}
