/* Core Studio state, text measurement caches, framing layout, HSVA/OKLCH math,
 * 64-slot coalescing action queue, Umber overlay sink adapter, and visual overlays. */
#include "studio_internal.h"

#include <limits.h>

static const char *const WIDGET_NAMES[UMBER_STUDIO_W_COUNT] = {
    "slider", "toggle", "choice", "bitmask", "colour", "compound", "text", "notice",
};

static const umber_studio_tab DEFAULT_TABS[] = {
    {"element", "Element"},
    {"tokens", "Tokens"},
    {"inspector", "Inspector"},
};

static const umber_studio_frame_preset DEFAULT_PRESETS[] = {
    {"unframed", "Full", 0.0f, 0.0f},      {"1460x1000", "1460", 1460.0f, 1000.0f},
    {"1280x800", "1280", 1280.0f, 800.0f}, {"1024x640", "1024", 1024.0f, 640.0f},
    {"412x892", "Phone", 412.0f, 892.0f},
};

size_t umber_studio_priv_utf8_decode_one(const char *s, size_t len, uint32_t *out_cp) {
    if (s == NULL || len == 0) {
        if (out_cp != NULL) {
            *out_cp = 0;
        }
        return 0;
    }
    const unsigned char *p = (const unsigned char *)s;
    unsigned char b0 = p[0];
    if (b0 < 0x80u) {
        if (out_cp != NULL) {
            *out_cp = b0;
        }
        return 1;
    }
    if ((b0 & 0xe0u) == 0xc0u && len >= 2 && (p[1] & 0xc0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x1fu) << 6) | (uint32_t)(p[1] & 0x3fu);
        if (cp >= 0x80u) {
            if (out_cp != NULL) {
                *out_cp = cp;
            }
            return 2;
        }
    } else if ((b0 & 0xf0u) == 0xe0u && len >= 3 && (p[1] & 0xc0u) == 0x80u && (p[2] & 0xc0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x0fu) << 12) | ((uint32_t)(p[1] & 0x3fu) << 6) | (uint32_t)(p[2] & 0x3fu);
        if (cp >= 0x800u && (cp < 0xd800u || cp > 0xdfffu)) {
            if (out_cp != NULL) {
                *out_cp = cp;
            }
            return 3;
        }
    } else if ((b0 & 0xf8u) == 0xf0u && len >= 4 && (p[1] & 0xc0u) == 0x80u && (p[2] & 0xc0u) == 0x80u &&
               (p[3] & 0xc0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3fu) << 12) |
                      ((uint32_t)(p[2] & 0x3fu) << 6) | (uint32_t)(p[3] & 0x3fu);
        if (cp >= 0x10000u && cp <= 0x10ffffu) {
            if (out_cp != NULL) {
                *out_cp = cp;
            }
            return 4;
        }
    }
    if (out_cp != NULL) {
        *out_cp = 0xfffdu;
    }
    return 1;
}

static size_t utf8_count(const char *s, size_t len) {
    size_t n = 0;
    size_t i = 0;
    while (i < len) {
        size_t step = umber_studio_priv_utf8_decode_one(s + i, len - i, NULL);
        i += step > 0 ? step : 1;
        n++;
    }
    return n;
}

static uint64_t fnv1a_text(int size, int weight, const char *s, size_t n) {
    uint64_t h = 14695981039346656037ull;
    h ^= (uint64_t)(uint32_t)size;
    h *= 1099511628211ull;
    h ^= (uint64_t)(uint32_t)weight;
    h *= 1099511628211ull;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ull;
    }
    return h != 0 ? h : 1ull;
}

void umber_studio_invalidate_text_cache(umber_studio_ctx *st) {
    if (st == NULL) {
        return;
    }
    memset(st->ui_cache, 0, sizeof st->ui_cache);
    st->mono_count = 0;
}

float umber_studio_mono_advance(umber_studio_ctx *st, int size, int weight) {
    if (size <= 0) {
        return 0.0f;
    }
    if (st != NULL) {
        for (int i = 0; i < st->mono_count; i++) {
            if (st->mono_cache[i].size == size && st->mono_cache[i].weight == weight) {
                return st->mono_cache[i].advance;
            }
        }
    }
    static const char spaces[65] = "                                                                ";
    float adv = 0.6f * (float)size;
    if (st != NULL && st->cfg.measure_core != NULL) {
        umber_extent ext =
            umber_measure(st->cfg.measure_core, spaces, 64, (float)size, weight, st->cfg.mono_family, 0.0f, NULL, 0);
        if (ext.width > 0.0f) {
            adv = ext.width / 64.0f;
        }
    }
    if (st != NULL) {
        if (st->mono_count == ST_MONO_KNOWN) {
            st->mono_count = 0;
        }
        st->mono_cache[st->mono_count++] = (st_mono_entry){size, weight, adv};
    }
    return adv;
}

float umber_studio_measure_ui(umber_studio_ctx *st, int size, int weight, const char *utf8, int len) {
    if (utf8 == NULL || size <= 0) {
        return 0.0f;
    }
    size_t n = len < 0 ? strlen(utf8) : (size_t)len;
    if (n == 0) {
        return 0.0f;
    }
    uint64_t hash = 0;
    st_ui_width_entry *slot = NULL;
    if (st != NULL && n < ST_UI_WIDTH_TEXT) {
        hash = fnv1a_text(size, weight, utf8, n);
        slot = &st->ui_cache[hash & (ST_UI_WIDTH_SLOTS - 1)];
        if (slot->hash == hash && slot->size == size && slot->weight == weight && slot->len == (uint16_t)n &&
            memcmp(slot->text, utf8, n) == 0) {
            return slot->width;
        }
    }
    float measured = 0.0f;
    if (st != NULL && st->cfg.measure_core != NULL) {
        umber_extent ext = umber_measure(st->cfg.measure_core, utf8, (uint32_t)n, (float)size, weight,
                                         st->cfg.ui_family, 0.0f, NULL, 0);
        if (ext.width > 0.0f) {
            measured = ext.width;
        }
    }
    if (measured <= 0.0f) {
        measured = (float)utf8_count(utf8, n) * (0.55f * (float)size);
    }
    if (slot != NULL) {
        slot->hash = hash;
        slot->size = size;
        slot->weight = weight;
        slot->len = (uint16_t)n;
        slot->width = measured;
        memcpy(slot->text, utf8, n);
        slot->text[n] = '\0';
    }
    return measured;
}

/* Native umber_overlay_sink adapter enforcing plane=UINT16_MAX and UMBER_UNREFLECTED. */
typedef struct st_umber_sink_state {
    umber_studio_ctx *st;
    umber_overlay_sink *sink;
    uint16_t clip;
} st_umber_sink_state;

static umber_command *sink_cmd(st_umber_sink_state *s, uint16_t kind, float x, float y, float w, float h, float radius,
                               uint32_t rgba) {
    if (w <= 0.0f || h <= 0.0f) {
        return NULL;
    }
    umber_command *c = umber_overlay_command(s->sink);
    if (c == NULL) {
        return NULL;
    }
    float max_r = 0.5f * fminf(w, h);
    float r = radius > max_r ? max_r : (radius > 0.0f ? radius : 0.0f);
    c->kind = kind;
    c->clip = s->clip;
    c->x = floorf(x + 0.5f);
    c->y = floorf(y + 0.5f);
    c->w = floorf(x + w + 0.5f) - c->x;
    c->h = floorf(y + h + 0.5f) - c->y;
    c->radii[0] = r;
    c->radii[1] = r;
    c->radii[2] = r;
    c->radii[3] = r;
    c->colour = rgba;
    c->plane = UINT16_MAX;
    c->reflect = UMBER_UNREFLECTED;
    return c;
}

static void sink_clip(void *user, const int32_t *rect) {
    st_umber_sink_state *s = user;
    if (rect == NULL) {
        s->clip = 0;
        return;
    }
    int32_t w = rect[2] > 0 ? rect[2] : 0;
    int32_t h = rect[3] > 0 ? rect[3] : 0;
    s->clip = umber_overlay_clip(s->sink, rect[0], rect[1], w, h);
}

static void sink_fill(void *user, float x, float y, float w, float h, float radius, uint32_t rgba) {
    (void)sink_cmd(user, UMBER_FILL, x, y, w, h, radius, rgba);
}

static void sink_border(void *user, float x, float y, float w, float h, float band, float radius, uint32_t rgba) {
    umber_command *c = sink_cmd(user, UMBER_BORDER, x, y, w, h, radius, rgba);
    if (c != NULL) {
        c->p[0] = band;
    }
}

static void sink_shadow(void *user, float x, float y, float w, float h, float radius, float blur, uint32_t rgba) {
    umber_command *c = sink_cmd(user, UMBER_SHADOW, x, y, w, h, radius, rgba);
    if (c != NULL) {
        c->p[0] = blur;
    }
}

static void sink_gradient(void *user, float x, float y, float w, float h, float radius, uint32_t from, uint32_t to,
                          float angle) {
    umber_command *c = sink_cmd(user, UMBER_GRADIENT, x, y, w, h, radius, from);
    if (c != NULL) {
        c->colour2 = to;
        c->p[0] = angle;
    }
}

static void sink_text_impl(void *user, float x, float y, float h, float size, int weight, uint32_t rgba,
                           const char *utf8, uint32_t len, int is_mono) {
    st_umber_sink_state *s = user;
    if (utf8 == NULL || len == 0 || size <= 0.0f) {
        return;
    }
    const char *kept = umber_overlay_text(s->sink, utf8, len);
    if (kept == NULL) {
        return;
    }
    float w = is_mono ? (float)utf8_count(utf8, len) * umber_studio_mono_advance(s->st, (int)lroundf(size), weight)
                      : umber_studio_measure_ui(s->st, (int)lroundf(size), weight, utf8, (int)len);
    umber_command *c = sink_cmd(s, UMBER_TEXT, x, y, ceilf(w) + 2.0f, h, 0.0f, rgba);
    if (c == NULL) {
        return;
    }
    c->text = kept;
    c->length = len;
    c->ref = is_mono ? s->st->cfg.mono_family : s->st->cfg.ui_family;
    c->p[0] = size;
    c->p[1] = (float)weight;
    c->p[2] = is_mono ? 1.0f : 0.0f;
}

static void sink_text_ui(void *user, float x, float y, float h, float size, int weight, uint32_t rgba, const char *utf8,
                         uint32_t len) {
    sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 0);
}

static void sink_text_mono(void *user, float x, float y, float h, float size, int weight, uint32_t rgba,
                           const char *utf8, uint32_t len) {
    sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 1);
}

static void sink_image(void *user, float x, float y, float w, float h, uint32_t ref, uint32_t tint) {
    umber_command *c = sink_cmd(user, UMBER_IMAGE, x, y, w, h, 0.0f, tint);
    if (c != NULL) {
        c->ref = ref;
    }
}

void umber_studio_priv_make_umber_sink_ops(umber_studio_ctx *st, umber_overlay_sink *sink,
                                           umber_studio_canvas_ops *out_ops, void *state_buf, size_t state_size) {
    if (state_size < sizeof(st_umber_sink_state)) {
        return;
    }
    st_umber_sink_state *state = state_buf;
    *state = (st_umber_sink_state){.st = st, .sink = sink, .clip = 0};
    *out_ops = (umber_studio_canvas_ops){
        .clip = sink_clip,
        .fill = sink_fill,
        .border = sink_border,
        .shadow = sink_shadow,
        .gradient = sink_gradient,
        .text_ui = sink_text_ui,
        .text_mono = sink_text_mono,
        .image = sink_image,
        .user = state,
    };
}

umber_studio_ctx *umber_studio_open(const umber_studio_config *config) {
    umber_studio_ctx *st = calloc(1, sizeof *st);
    if (st == NULL) {
        return NULL;
    }
    if (config != NULL) {
        st->cfg = *config;
    }
    if (st->cfg.features == 0) {
        st->cfg.features = UMBER_STUDIO_FEAT_ALL;
    }
    st_strlcpy(st->title, (st->cfg.title != NULL && st->cfg.title[0] != '\0') ? st->cfg.title : "Umber Studio",
               sizeof st->title);
    st->cfg.title = st->title;
    st->density = 1.0f;
    st->scale_x[0] = 1.0f;
    st->scale_y[0] = 1.0f;
    st->scale_x[1] = 1.0f;
    st->scale_y[1] = 1.0f;
    if (st->cfg.measure_core != NULL && (st->cfg.features & UMBER_STUDIO_FEAT_INSPECTOR) != 0) {
        st->inspector = umber_inspector_open(st->cfg.measure_core, st->cfg.inspector_family, 1.0f);
        if (st->inspector != NULL) {
            umber_inspector_show(st->inspector, 0, UMBER_HEAT_CPU);
        }
    }
    umber_studio_set_tabs(st, DEFAULT_TABS, (int)(sizeof DEFAULT_TABS / sizeof *DEFAULT_TABS));
    umber_studio_set_frame_presets(st, DEFAULT_PRESETS, (int)(sizeof DEFAULT_PRESETS / sizeof *DEFAULT_PRESETS));
    st_strlcpy(st->active_tab, st->tab_ids[0], sizeof st->active_tab);
    st_strlcpy(st->frame_id, "unframed", sizeof st->frame_id);
    return st;
}

void umber_studio_close(umber_studio_ctx *st) {
    if (st == NULL) {
        return;
    }
    umber_inspector_close(st->inspector);
    free(st->items);
    free(st->layout_boxes);
    free(st);
}

void umber_studio_reset(umber_studio_ctx *st) {
    if (st == NULL) {
        return;
    }
    st->active = 0;
    st->comparing = 0;
    st->help_open = 0;
    st->boxes_on = 0;
    st->item_count = 0;
    st->sel_handle = 0;
    st->list_scroll = 0.0f;
    st->crumb_count = 0;
    st->part_count = 0;
    st->scope_choice_count = 0;
    st->mat_available = 0;
    st->mat_open = 0;
    st->mat_count = 0;
    st->attr_count = 0;
    st->layout_box_count = 0;
    st->tree_step_count = 0;
    st->flash_count = 0;
    st->ghost_count = 0;
    st->editing_text = 0;
    st->dragging_kind = ST_HIT_NONE;
    st->hover_kind = ST_HIT_NONE;
    st->hit_count[0] = 0;
    st->hit_count[1] = 0;
    st->act_head = 0;
    st->act_tail = 0;
    st->has_card_metrics = 0;
    st->clamp_notice[0] = '\0';
    st->diagnostic[0] = '\0';
}

void umber_studio_set_overlay_target(umber_studio_ctx *st, const umber_target *target) {
    if (st != NULL) {
        st->cfg.overlay_target = target;
    }
}

int umber_studio_compute_layout(float req_w, float req_h, int dock, float float_x, float float_y, float win_w,
                                float win_h, umber_studio_layout *out) {
    if (out == NULL) {
        return 0;
    }
    float ww = fmaxf(1.0f, win_w);
    float wh = fmaxf(1.0f, win_h);
    float margin = 12.0f;
    float def_pw = st_clampf(320.0f, 420.0f, ww * 0.28f);
    float def_ph = fmaxf(200.0f, wh - 2.0f * margin);
    out->window_w = ww;
    out->window_h = wh;
    if (req_w <= 0.0f || req_h <= 0.0f) {
        float pw = fminf(def_pw, fmaxf(1.0f, ww - 2.0f * margin));
        out->canvas_rect = (umber_rect){0.0f, 0.0f, ww, wh};
        out->is_framed = 0;
        if (dock == UMBER_STUDIO_DOCK_LEFT) {
            out->panel_rect = (umber_rect){margin, margin, pw, def_ph};
        } else if (dock == UMBER_STUDIO_DOCK_FLOAT) {
            float fw = fminf(def_pw, fmaxf(240.0f, ww - 2.0f * margin));
            float fh = fminf(fminf(720.0f, wh - 2.0f * margin), def_ph);
            out->panel_rect = (umber_rect){st_clampf(0.0f, fmaxf(0.0f, ww - fw), float_x),
                                           st_clampf(0.0f, fmaxf(0.0f, wh - fh), float_y), fw, fh};
        } else {
            out->panel_rect = (umber_rect){fmaxf(margin, ww - def_pw - margin), margin, pw, def_ph};
        }
        return 1;
    }
    float app_w = fminf(fmaxf(240.0f, req_w), ww);
    float app_h = fminf(fmaxf(240.0f, req_h), wh);
    int framed = (ww > app_w + 0.5f || wh > app_h + 0.5f) ? 1 : 0;
    float avail_side = ww - app_w - 3.0f * margin;
    float dock_pw = avail_side >= 280.0f ? fminf(440.0f, avail_side) : fminf(def_pw, fmaxf(260.0f, ww - 2.0f * margin));
    float cx = 0.0f;
    float px = margin;
    float pw = dock_pw;
    if (dock == UMBER_STUDIO_DOCK_LEFT) {
        if (avail_side >= 280.0f) {
            float left_end = margin + dock_pw + margin;
            cx = left_end + fmaxf(0.0f, floorf((ww - left_end - margin - app_w) * 0.5f));
        } else {
            cx = fmaxf(0.0f, floorf((ww - app_w) * 0.5f));
        }
        px = margin;
    } else if (dock == UMBER_STUDIO_DOCK_FLOAT) {
        cx = fmaxf(0.0f, floorf((ww - app_w) * 0.5f));
        pw = fminf(def_pw, fmaxf(260.0f, ww - 2.0f * margin));
        px = st_clampf(0.0f, fmaxf(0.0f, ww - pw), float_x);
    } else {
        if (avail_side >= 280.0f) {
            float ws_w = ww - dock_pw - 2.0f * margin;
            cx = fmaxf(margin, floorf((ws_w - app_w) * 0.5f));
            px = ww - dock_pw - margin;
        } else {
            cx = fmaxf(0.0f, floorf((ww - app_w) * 0.5f));
            px = fmaxf(margin, ww - dock_pw - margin);
        }
    }
    float cy = fmaxf(0.0f, floorf((wh - app_h) * 0.5f));
    float py = margin;
    float ph = fmaxf(200.0f, wh - 2.0f * margin);
    if (dock == UMBER_STUDIO_DOCK_FLOAT) {
        ph = fminf(720.0f, fmaxf(240.0f, wh - 2.0f * margin));
        py = st_clampf(0.0f, fmaxf(0.0f, wh - ph), float_y);
    }
    out->canvas_rect = (umber_rect){cx, cy, app_w, app_h};
    out->panel_rect = (umber_rect){px, py, pw, ph};
    out->is_framed = framed;
    return 1;
}

int umber_studio_window_to_canvas(const umber_studio_layout *layout, int panel_in_window, float wx, float wy,
                                  float *out_x, float *out_y) {
    if (layout == NULL) {
        return UMBER_STUDIO_TARGET_WORKSPACE;
    }
    if (panel_in_window && umber_rect_contains_pixel(layout->panel_rect, wx, wy)) {
        if (out_x != NULL) {
            *out_x = wx - layout->panel_rect.x;
        }
        if (out_y != NULL) {
            *out_y = wy - layout->panel_rect.y;
        }
        return UMBER_STUDIO_TARGET_PANEL;
    }
    if (umber_rect_contains_pixel(layout->canvas_rect, wx, wy)) {
        if (out_x != NULL) {
            *out_x = wx - layout->canvas_rect.x;
        }
        if (out_y != NULL) {
            *out_y = wy - layout->canvas_rect.y;
        }
        return UMBER_STUDIO_TARGET_CANVAS;
    }
    if (out_x != NULL) {
        *out_x = wx;
    }
    if (out_y != NULL) {
        *out_y = wy;
    }
    return UMBER_STUDIO_TARGET_WORKSPACE;
}

void umber_studio_set_surface_scale(umber_studio_ctx *st, int in_popout, float sx, float sy) {
    if (st == NULL) {
        return;
    }
    int idx = in_popout != 0 ? 1 : 0;
    st->scale_x[idx] = isfinite(sx) && sx > 0.0f ? sx : 1.0f;
    st->scale_y[idx] = isfinite(sy) && sy > 0.0f ? sy : 1.0f;
}

int umber_studio_canvas_rect(const umber_studio_ctx *st, umber_rect *out) {
    if (st == NULL || !st->active || st->canvas_rect.w <= 0.0f || st->canvas_rect.h <= 0.0f) {
        return 0;
    }
    if (out != NULL) {
        *out = st->canvas_rect;
    }
    return 1;
}

int umber_studio_set_tabs(umber_studio_ctx *st, const umber_studio_tab *tabs, int count) {
    if (st == NULL || tabs == NULL || count <= 0) {
        return 0;
    }
    int n = count > UMBER_STUDIO_MAX_TABS ? UMBER_STUDIO_MAX_TABS : count;
    st->tab_count = n;
    for (int i = 0; i < n; i++) {
        st_strlcpy(st->tab_ids[i], tabs[i].id, sizeof st->tab_ids[i]);
        st_strlcpy(st->tab_labels[i], tabs[i].label != NULL ? tabs[i].label : tabs[i].id, sizeof st->tab_labels[i]);
    }
    return 1;
}

int umber_studio_set_frame_presets(umber_studio_ctx *st, const umber_studio_frame_preset *presets, int count) {
    if (st == NULL || presets == NULL || count <= 0) {
        return 0;
    }
    int n = count > UMBER_STUDIO_MAX_PRESETS ? UMBER_STUDIO_MAX_PRESETS : count;
    st->preset_count = n;
    for (int i = 0; i < n; i++) {
        st_strlcpy(st->preset_ids[i], presets[i].id, sizeof st->preset_ids[i]);
        st_strlcpy(st->preset_labels[i], presets[i].label != NULL ? presets[i].label : presets[i].id,
                   sizeof st->preset_labels[i]);
        st->preset_w[i] = presets[i].width;
        st->preset_h[i] = presets[i].height;
    }
    return 1;
}

void umber_studio_set_frame(umber_studio_ctx *st, int active, int in_window_panel, int framed, umber_rect canvas_rect,
                            umber_rect panel_rect, const char *frame_id, int dock, int dirty_count, int comparing,
                            int info_open, int expanded_consumers, int popout_open, const char *active_tab,
                            const char *element_label, const char *diagnostic) {
    if (st == NULL) {
        return;
    }
    st->active = active != 0;
    st->in_window_panel = in_window_panel != 0;
    st->framed = framed != 0;
    st->canvas_rect = canvas_rect;
    st->panel_rect = panel_rect;
    st_strlcpy(st->frame_id, frame_id != NULL ? frame_id : "unframed", sizeof st->frame_id);
    st->dock = dock;
    st->dirty_count = dirty_count;
    st->comparing = comparing != 0;
    st->info_open = info_open != 0;
    st->expanded_consumers = expanded_consumers != 0;
    st->popout_open = popout_open != 0;
    if (active_tab != NULL && active_tab[0] != '\0') {
        st_strlcpy(st->active_tab, active_tab, sizeof st->active_tab);
    }
    st_strlcpy(st->element_label, element_label, sizeof st->element_label);
    st_strlcpy(st->diagnostic, diagnostic, sizeof st->diagnostic);
}

void umber_studio_set_toggles(umber_studio_ctx *st, int boxes_on, int help_open) {
    if (st == NULL) {
        return;
    }
    st->boxes_on = boxes_on != 0;
    st->help_open = help_open != 0;
}

void umber_studio_set_clamp_notice(umber_studio_ctx *st, const char *notice) {
    if (st != NULL) {
        st_strlcpy(st->clamp_notice, notice, sizeof st->clamp_notice);
    }
}

const char *umber_studio_clamp_notice(const umber_studio_ctx *st) {
    return st != NULL ? st->clamp_notice : "";
}

static void copy_item_desc(st_item_storage *dst, const umber_studio_item_desc *src) {
    memset(dst, 0, sizeof *dst);
    dst->handle = src->handle;
    st_strlcpy(dst->label, src->label, sizeof dst->label);
    st_strlcpy(dst->subtitle, src->subtitle, sizeof dst->subtitle);
    st_strlcpy(dst->group, src->group, sizeof dst->group);
    st_strlcpy(dst->subgroup, src->subgroup, sizeof dst->subgroup);
    st_strlcpy(dst->value, src->value, sizeof dst->value);
    st_strlcpy(dst->badge, src->badge, sizeof dst->badge);
    st_strlcpy(dst->summary, src->summary, sizeof dst->summary);
    st_strlcpy(dst->consumers, src->consumers, sizeof dst->consumers);
    st_strlcpy(dst->used_by, src->used_by, sizeof dst->used_by);
    st_strlcpy(dst->disabled_reason, src->disabled_reason, sizeof dst->disabled_reason);
    st_strlcpy(dst->clamp_reason, src->clamp_reason, sizeof dst->clamp_reason);
    st_strlcpy(dst->notice_action_label, src->notice_action_label, sizeof dst->notice_action_label);
    st_strlcpy(dst->notice_action_value, src->notice_action_value, sizeof dst->notice_action_value);
    dst->widget_kind = src->widget_kind;
    dst->slider_format = src->slider_format;
    dst->flags = src->flags;
    dst->min_val = src->min_val;
    dst->max_val = src->max_val;
    dst->step = src->step > 0.0f ? src->step : 1.0f;
    dst->default_val = src->default_val;
    int nc = src->choice_count > UMBER_STUDIO_MAX_CHOICES ? UMBER_STUDIO_MAX_CHOICES : src->choice_count;
    dst->choice_count = nc > 0 ? nc : 0;
    for (int i = 0; i < dst->choice_count; i++) {
        st_strlcpy(dst->choice_values[i], src->choice_values != NULL ? src->choice_values[i] : "", 48);
        st_strlcpy(dst->choice_labels[i], src->choice_labels != NULL ? src->choice_labels[i] : dst->choice_values[i],
                   48);
        dst->choice_active[i] = src->choice_active != NULL ? (src->choice_active[i] != 0) : 0;
    }
    int ns =
        src->colour_slot_count > UMBER_STUDIO_MAX_COLOUR_SLOTS ? UMBER_STUDIO_MAX_COLOUR_SLOTS : src->colour_slot_count;
    dst->colour_slot_count = ns > 0 ? ns : 0;
    for (int i = 0; i < dst->colour_slot_count; i++) {
        st_strlcpy(dst->colour_slot_keys[i], src->colour_slot_keys != NULL ? src->colour_slot_keys[i] : "", 32);
        st_strlcpy(dst->colour_slot_labels[i],
                   src->colour_slot_labels != NULL ? src->colour_slot_labels[i] : dst->colour_slot_keys[i], 32);
        dst->colour_slot_rgba[i] = src->colour_slot_rgba != NULL ? src->colour_slot_rgba[i] : 0xffffffffu;
    }
    dst->colour_slot_active = src->colour_slot_active;
    dst->colour_angle = src->colour_angle;
    int np =
        src->compound_count > UMBER_STUDIO_MAX_COMPOUND_PARTS ? UMBER_STUDIO_MAX_COMPOUND_PARTS : src->compound_count;
    dst->compound_count = np > 0 ? np : 0;
    for (int i = 0; i < dst->compound_count && src->compound_parts != NULL; i++) {
        st_strlcpy(dst->compound_keys[i], src->compound_parts[i].key, 32);
        st_strlcpy(dst->compound_labels[i], src->compound_parts[i].label, 48);
        dst->compound_min[i] = src->compound_parts[i].min_val;
        dst->compound_max[i] = src->compound_parts[i].max_val;
        dst->compound_step[i] = src->compound_parts[i].step > 0.0f ? src->compound_parts[i].step : 1.0f;
        dst->compound_val[i] = src->compound_parts[i].value;
        dst->compound_fmt[i] = src->compound_parts[i].format;
    }
    dst->compound_split = src->compound_split != 0;
    dst->compound_colour = src->compound_colour;
    dst->has_resolved_colour = src->has_resolved_colour != 0;
    dst->resolved_colour = src->resolved_colour;
    dst->has_resolved_light = src->has_resolved_light != 0;
    dst->resolved_light = src->resolved_light;
    dst->has_resolved_dark = src->has_resolved_dark != 0;
    dst->resolved_dark = src->resolved_dark;
}

int umber_studio_set_items(umber_studio_ctx *st, const umber_studio_item_desc *items, int count) {
    if (st == NULL) {
        return 0;
    }
    int n = count < 0 ? 0 : (count > UMBER_STUDIO_MAX_ITEMS ? UMBER_STUDIO_MAX_ITEMS : count);
    if (n > st->item_cap) {
        st_item_storage *grown = realloc(st->items, (size_t)n * sizeof *grown);
        if (grown == NULL) {
            return st->item_count;
        }
        st->items = grown;
        st->item_cap = n;
    }
    st->item_count = n;
    for (int i = 0; i < n; i++) {
        copy_item_desc(&st->items[i], &items[i]);
    }
    const st_item_storage *sel = umber_studio_priv_find_item_const(st, st->sel_handle);
    if (sel != NULL) {
        umber_studio_priv_sync_hsv(st, sel);
    }
    return n;
}

void umber_studio_set_selected(umber_studio_ctx *st, uint64_t handle) {
    if (st == NULL) {
        return;
    }
    if (st->sel_handle != handle) {
        st->sel_handle = handle;
        st->editing_text = 0;
        st->hsv_item = 0;
        const st_item_storage *sel = umber_studio_priv_find_item_const(st, handle);
        if (sel != NULL) {
            umber_studio_priv_sync_hsv(st, sel);
        }
    }
}

st_item_storage *umber_studio_priv_find_item(umber_studio_ctx *st, uint64_t handle) {
    if (st == NULL || handle == 0) {
        return NULL;
    }
    for (int i = 0; i < st->item_count; i++) {
        if (st->items[i].handle == handle) {
            return &st->items[i];
        }
    }
    return NULL;
}

const st_item_storage *umber_studio_priv_find_item_const(const umber_studio_ctx *st, uint64_t handle) {
    if (st == NULL || handle == 0) {
        return NULL;
    }
    for (int i = 0; i < st->item_count; i++) {
        if (st->items[i].handle == handle) {
            return &st->items[i];
        }
    }
    return NULL;
}

int umber_studio_patch_value(umber_studio_ctx *st, uint64_t handle, const char *value, int dirty_count, int modified,
                             int bypassed) {
    if (st == NULL) {
        return 0;
    }
    int changed = st->dirty_count != dirty_count ? 1 : 0;
    st->dirty_count = dirty_count;
    st_item_storage *it = umber_studio_priv_find_item(st, handle);
    if (it == NULL) {
        return changed;
    }
    const char *v = value != NULL ? value : "";
    if (strcmp(it->value, v) != 0) {
        st_strlcpy(it->value, v, sizeof it->value);
        changed = 1;
    }
    uint32_t new_flags = it->flags & ~(UMBER_STUDIO_ITEM_MODIFIED | UMBER_STUDIO_ITEM_BYPASSED);
    if (modified != 0) {
        new_flags |= UMBER_STUDIO_ITEM_MODIFIED;
    }
    if (bypassed != 0) {
        new_flags |= UMBER_STUDIO_ITEM_BYPASSED;
    }
    if (it->flags != new_flags) {
        it->flags = new_flags;
        changed = 1;
    }
    if (it->widget_kind == UMBER_STUDIO_W_COLOUR && st->sel_handle == handle) {
        uint32_t parsed = 0;
        int has_alpha = 0;
        if (umber_studio_parse_hex_rgba(it->value, &parsed, &has_alpha)) {
            if (!it->has_resolved_colour || it->resolved_colour != parsed) {
                it->has_resolved_colour = 1;
                it->resolved_colour = parsed;
                changed = 1;
            }
        }
    }
    return changed;
}

void umber_studio_set_selection_tree(umber_studio_ctx *st, uint64_t stamp, int crumb_count,
                                     const char *const *crumb_labels, int part_count, const char *const *part_labels,
                                     const int *part_active, const int *part_painted) {
    if (st == NULL) {
        return;
    }
    st->tree_stamp = stamp;
    int nc = crumb_count < 0 ? 0 : (crumb_count > UMBER_STUDIO_MAX_CRUMBS ? UMBER_STUDIO_MAX_CRUMBS : crumb_count);
    st->crumb_count = nc;
    for (int i = 0; i < nc; i++) {
        st_strlcpy(st->crumb_labels[i], crumb_labels != NULL ? crumb_labels[i] : "", sizeof st->crumb_labels[i]);
    }
    int np = part_count < 0 ? 0 : (part_count > UMBER_STUDIO_MAX_PARTS ? UMBER_STUDIO_MAX_PARTS : part_count);
    st->part_count = np;
    for (int i = 0; i < np; i++) {
        st_strlcpy(st->part_labels[i], part_labels != NULL ? part_labels[i] : "", sizeof st->part_labels[i]);
        st->part_active[i] = part_active != NULL ? (part_active[i] != 0) : 0;
        st->part_painted[i] = part_painted != NULL ? (part_painted[i] != 0) : 1;
    }
}

void umber_studio_set_scope(umber_studio_ctx *st, const char *scope_label, const char *visible_label, int visible_count,
                            int choice_count, const char *const *choice_values, const char *const *choice_labels,
                            const int *choice_active) {
    if (st == NULL) {
        return;
    }
    st_strlcpy(st->scope_label, scope_label, sizeof st->scope_label);
    st_strlcpy(st->visible_label, visible_label, sizeof st->visible_label);
    st->visible_count = visible_count;
    int n = choice_count < 0 ? 0 : (choice_count > UMBER_STUDIO_MAX_CHOICES ? UMBER_STUDIO_MAX_CHOICES : choice_count);
    st->scope_choice_count = n;
    for (int i = 0; i < n; i++) {
        st_strlcpy(st->scope_values[i], choice_values != NULL ? choice_values[i] : "", sizeof st->scope_values[i]);
        st_strlcpy(st->scope_labels[i], choice_labels != NULL ? choice_labels[i] : st->scope_values[i],
                   sizeof st->scope_labels[i]);
        st->scope_active[i] = choice_active != NULL ? (choice_active[i] != 0) : 0;
    }
}

void umber_studio_set_material_picker(umber_studio_ctx *st, int available, int open, const char *current_label,
                                      int count, const uint64_t *handles, const char *const *labels,
                                      const int *active) {
    if (st == NULL) {
        return;
    }
    st->mat_available = available != 0;
    st->mat_open = open != 0;
    st_strlcpy(st->mat_current, current_label, sizeof st->mat_current);
    int n = count < 0 ? 0 : (count > UMBER_STUDIO_MAX_MATERIALS ? UMBER_STUDIO_MAX_MATERIALS : count);
    st->mat_count = n;
    for (int i = 0; i < n; i++) {
        st->mat_handles[i] = handles != NULL ? handles[i] : 0;
        st_strlcpy(st->mat_labels[i], labels != NULL ? labels[i] : "", sizeof st->mat_labels[i]);
        st->mat_active[i] = active != NULL ? (active[i] != 0) : 0;
    }
}

void umber_studio_set_box_attrs(umber_studio_ctx *st, int count, const char *const *keys, const char *const *vals) {
    if (st == NULL) {
        return;
    }
    int n = count < 0 ? 0 : (count > UMBER_STUDIO_MAX_ATTRS ? UMBER_STUDIO_MAX_ATTRS : count);
    st->attr_count = n;
    for (int i = 0; i < n; i++) {
        st_strlcpy(st->attr_keys[i], keys != NULL ? keys[i] : "", sizeof st->attr_keys[i]);
        st_strlcpy(st->attr_vals[i], vals != NULL ? vals[i] : "", sizeof st->attr_vals[i]);
    }
}

int umber_studio_verify_contract(const umber_studio_ctx *st, int widget_count, const char *const *widget_names,
                                 int tab_count, const char *const *tab_names, char *err_out, size_t err_cap) {
    if (err_out != NULL && err_cap > 0) {
        err_out[0] = '\0';
    }
    if (st == NULL) {
        if (err_out != NULL && err_cap > 0) {
            snprintf(err_out, err_cap, "Studio contract mismatch: NULL context");
        }
        return 0;
    }
    if (widget_count != UMBER_STUDIO_W_COUNT) {
        if (err_out != NULL && err_cap > 0) {
            snprintf(err_out, err_cap, "Studio contract mismatch: widget count C=%d host=%d", UMBER_STUDIO_W_COUNT,
                     widget_count);
        }
        return 0;
    }
    for (int i = 0; i < UMBER_STUDIO_W_COUNT; i++) {
        const char *hn = (widget_names != NULL && widget_names[i] != NULL) ? widget_names[i] : "";
        if (strcmp(WIDGET_NAMES[i], hn) != 0) {
            if (err_out != NULL && err_cap > 0) {
                snprintf(err_out, err_cap, "Studio contract mismatch: widget %d C=%s host=%s", i, WIDGET_NAMES[i], hn);
            }
            return 0;
        }
    }
    if (tab_count != st->tab_count) {
        if (err_out != NULL && err_cap > 0) {
            snprintf(err_out, err_cap, "Studio contract mismatch: tab count C=%d host=%d", st->tab_count, tab_count);
        }
        return 0;
    }
    for (int i = 0; i < st->tab_count; i++) {
        const char *ht = (tab_names != NULL && tab_names[i] != NULL) ? tab_names[i] : "";
        if (strcmp(st->tab_ids[i], ht) != 0) {
            if (err_out != NULL && err_cap > 0) {
                snprintf(err_out, err_cap, "Studio contract mismatch: tab %d C=%s host=%s", i, st->tab_ids[i], ht);
            }
            return 0;
        }
    }
    return 1;
}

int umber_studio_last_card_metrics(const umber_studio_ctx *st, umber_studio_card_metrics *out) {
    if (st == NULL || !st->has_card_metrics) {
        return 0;
    }
    if (out != NULL) {
        *out = st->card_metrics;
    }
    return 1;
}

void umber_studio_set_glass_tier(umber_studio_ctx *st, umber_glass tier, int explicit_fallback) {
    if (st == NULL) {
        return;
    }
    st->glass_tier = tier;
    st->glass_explicit_fallback = explicit_fallback != 0;
}

int umber_studio_live_glass_bypassed(const umber_studio_ctx *st) {
    if (st == NULL || !st->active) {
        return 0;
    }
    return (!st->glass_explicit_fallback && st->glass_tier != UMBER_GLASS_FALLBACK) ? 1 : 0;
}

umber_inspector *umber_studio_inspector_get(umber_studio_ctx *st) {
    return st != NULL ? st->inspector : NULL;
}

void umber_studio_inspector_show(umber_studio_ctx *st, uint32_t parts, umber_inspector_heat heat) {
    if (st != NULL && st->inspector != NULL) {
        umber_inspector_show(st->inspector, parts, heat);
    }
}

uint32_t umber_studio_inspector_parts(const umber_studio_ctx *st) {
    return (st != NULL && st->inspector != NULL) ? umber_inspector_parts(st->inspector) : 0u;
}

umber_inspector_heat umber_studio_inspector_heat_mode(const umber_studio_ctx *st) {
    if (st == NULL || st->inspector == NULL) {
        return UMBER_HEAT_CPU;
    }
    char buf[128] = "";
    size_t n = umber_inspector_json(st->inspector, buf, sizeof buf);
    if (n > 0 && strstr(buf, "\"heat\":\"gpu\"") != NULL) {
        return UMBER_HEAT_GPU;
    }
    return UMBER_HEAT_CPU;
}

void umber_studio_update_diagnostics(umber_studio_ctx *st, const umber_record *rec, const umber_diagnostics *diag,
                                     uint32_t overflow_count) {
    if (st == NULL) {
        return;
    }
    if (rec != NULL) {
        st->last_rec = *rec;
        st->has_diag = 1;
    }
    if (diag != NULL) {
        st->last_diag = *diag;
        st->has_diag = 1;
    }
    st->last_overflow = overflow_count;
}

void umber_studio_set_clock_and_density(umber_studio_ctx *st, uint64_t now_ms, float density) {
    if (st == NULL) {
        return;
    }
    st->clock_ms = now_ms;
    st->density = (isfinite(density) && density > 0.0f) ? density : 1.0f;
}

/* HSVA and hex colour helpers (straight RGBA, red low). */
void umber_studio_rgb_to_hsva(uint32_t rgba, float *h, float *s, float *v, float *a) {
    float r = (float)(rgba & 0xffu) / 255.0f;
    float g = (float)((rgba >> 8) & 0xffu) / 255.0f;
    float b = (float)((rgba >> 16) & 0xffu) / 255.0f;
    float alpha = (float)((rgba >> 24) & 0xffu) / 255.0f;
    float hi = fmaxf(r, fmaxf(g, b));
    float lo = fminf(r, fminf(g, b));
    float delta = hi - lo;
    float hue = 0.0f;
    if (delta > 0.0f) {
        if (hi == r) {
            hue = 60.0f * (g - b) / delta;
        } else if (hi == g) {
            hue = 60.0f * (2.0f + (b - r) / delta);
        } else {
            hue = 60.0f * (4.0f + (r - g) / delta);
        }
        if (hue < 0.0f) {
            hue += 360.0f;
        }
    }
    if (h != NULL) {
        *h = hue;
    }
    if (s != NULL) {
        *s = hi > 0.0f ? delta / hi : 0.0f;
    }
    if (v != NULL) {
        *v = hi;
    }
    if (a != NULL) {
        *a = alpha;
    }
}

uint32_t umber_studio_hsva_to_rgba(float h, float s, float v, float a) {
    float sector = fmodf(h, 360.0f) / 60.0f;
    if (sector < 0.0f) {
        sector += 6.0f;
    }
    float cs = st_clampf(0.0f, 1.0f, s);
    float cv = st_clampf(0.0f, 1.0f, v);
    float ca = st_clampf(0.0f, 1.0f, a);
    float chroma = cs * cv;
    float lo = cv - chroma;
    float mid = chroma * (1.0f - fabsf(fmodf(sector, 2.0f) - 1.0f));
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    switch ((int)sector) {
    case 0:
        r = chroma;
        g = mid;
        break;
    case 1:
        r = mid;
        g = chroma;
        break;
    case 2:
        g = chroma;
        b = mid;
        break;
    case 3:
        g = mid;
        b = chroma;
        break;
    case 4:
        r = mid;
        b = chroma;
        break;
    default:
        r = chroma;
        b = mid;
        break;
    }
    return st_rgba((unsigned)lroundf(255.0f * (r + lo)), (unsigned)lroundf(255.0f * (g + lo)),
                   (unsigned)lroundf(255.0f * (b + lo)), (unsigned)lroundf(255.0f * ca));
}

static int hex_digit(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

int umber_studio_parse_hex_rgba(const char *hex, uint32_t *out_rgba, int *out_has_alpha) {
    if (hex == NULL || hex[0] != '#') {
        return 0;
    }
    size_t n = strlen(hex + 1);
    if (n != 6 && n != 8) {
        return 0;
    }
    unsigned bytes[4] = {0, 0, 0, 255};
    for (size_t i = 0; i < n / 2; i++) {
        int hi = hex_digit(hex[1 + 2 * i]);
        int lo = hex_digit(hex[2 + 2 * i]);
        if (hi < 0 || lo < 0) {
            return 0;
        }
        bytes[i] = (unsigned)(hi * 16 + lo);
    }
    if (out_rgba != NULL) {
        *out_rgba = st_rgba(bytes[0], bytes[1], bytes[2], bytes[3]);
    }
    if (out_has_alpha != NULL) {
        *out_has_alpha = (n == 8) ? 1 : 0;
    }
    return 1;
}

void umber_studio_format_hex_rgba(uint32_t rgba, int include_alpha, char *out, size_t cap) {
    if (out == NULL || cap == 0) {
        return;
    }
    unsigned r = rgba & 0xffu;
    unsigned g = (rgba >> 8) & 0xffu;
    unsigned b = (rgba >> 16) & 0xffu;
    unsigned a = (rgba >> 24) & 0xffu;
    if (include_alpha || a != 255u) {
        snprintf(out, cap, "#%02x%02x%02x%02x", r, g, b, a);
    } else {
        snprintf(out, cap, "#%02x%02x%02x", r, g, b);
    }
}

void umber_studio_priv_sync_hsv(umber_studio_ctx *st, const st_item_storage *it) {
    if (st == NULL || it == NULL || it->widget_kind != UMBER_STUDIO_W_COLOUR) {
        return;
    }
    if (st->hsv_item == it->handle && st->hsv_slot == it->colour_slot_active) {
        return;
    }
    uint32_t col = 0xffffffffu;
    int has_alpha = 0;
    if (it->colour_slot_count > 0 && it->colour_slot_active >= 0 && it->colour_slot_active < it->colour_slot_count) {
        col = it->colour_slot_rgba[it->colour_slot_active];
        has_alpha = ((col >> 24) != 0xffu) ? 1 : 0;
    } else if (!umber_studio_parse_hex_rgba(it->value, &col, &has_alpha) && it->has_resolved_colour) {
        col = it->resolved_colour;
        has_alpha = ((col >> 24) != 0xffu) ? 1 : 0;
    }
    umber_studio_rgb_to_hsva(col, &st->hsv_h, &st->hsv_s, &st->hsv_v, &st->hsv_a);
    st->hsv_has_alpha = has_alpha;
    st->hsv_item = it->handle;
    st->hsv_slot = it->colour_slot_active;
}

float umber_studio_priv_parse_item_float(const st_item_storage *it) {
    if (it == NULL) {
        return 0.0f;
    }
    if (it->slider_format == UMBER_STUDIO_FMT_HEX_BYTE && it->value[0] == '#' && strlen(it->value) == 3) {
        int hi = hex_digit(it->value[1]);
        int lo = hex_digit(it->value[2]);
        if (hi >= 0 && lo >= 0) {
            return (float)(hi * 16 + lo);
        }
    }
    return (float)strtod(it->value, NULL);
}

void umber_studio_priv_format_slider_val(int fmt, float v, char *out, size_t cap) {
    if (fmt == UMBER_STUDIO_FMT_HEX_BYTE) {
        snprintf(out, cap, "#%02x", (int)lroundf(st_clampf(0.0f, 255.0f, v)));
        return;
    }
    if (fmt == UMBER_STUDIO_FMT_INT) {
        snprintf(out, cap, "%d", (int)lroundf(v));
        return;
    }
    float rounded = roundf(v);
    if (fabsf(v - rounded) < 1e-4f) {
        snprintf(out, cap, "%d", (int)rounded);
        return;
    }
    snprintf(out, cap, fmt == UMBER_STUDIO_FMT_FRACTION ? "%.3f" : "%.2f", (double)v);
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '0') {
        out[--n] = '\0';
    }
    if (n > 1 && out[n - 1] == '.') {
        out[--n] = '\0';
    }
}

/* OKLCH sRGB gamut projection and 72-hue layout box graph coloring. */
static double srgb_encode(double x) {
    double a = fabs(x);
    double e = a <= 0.0031308 ? 12.92 * a : 1.055 * pow(a, 1.0 / 2.4) - 0.055;
    return x < 0.0 ? -e : e;
}

static void oklch_unclipped(double lightness, double chroma, double hue, double rgb[3]) {
    double a = chroma * cos(hue);
    double b = chroma * sin(hue);
    double l = lightness + 0.3963377774 * a + 0.2158037573 * b;
    double m = lightness - 0.1055613458 * a - 0.0638541728 * b;
    double s = lightness - 0.0894841775 * a - 1.2914855480 * b;
    double l3 = l * l * l;
    double m3 = m * m * m;
    double s3 = s * s * s;
    rgb[0] = srgb_encode(4.0767416621 * l3 - 3.3077115913 * m3 + 0.2309699292 * s3);
    rgb[1] = srgb_encode(-1.2684380046 * l3 + 2.6097574011 * m3 - 0.3413193965 * s3);
    rgb[2] = srgb_encode(-0.0041960863 * l3 - 0.7034186147 * m3 + 1.7076147010 * s3);
}

static int rgb_in_gamut(const double rgb[3]) {
    return rgb[0] >= -0.0005 && rgb[0] <= 1.0005 && rgb[1] >= -0.0005 && rgb[1] <= 1.0005 && rgb[2] >= -0.0005 &&
           rgb[2] <= 1.0005;
}

uint32_t umber_studio_oklch_to_rgb(double lightness, double chroma, double hue_rad) {
    double rgb[3] = {0.0, 0.0, 0.0};
    oklch_unclipped(lightness, chroma, hue_rad, rgb);
    if (!rgb_in_gamut(rgb)) {
        double lo = 0.0;
        double hi = chroma;
        for (int i = 0; i < 24; i++) {
            double mid = 0.5 * (lo + hi);
            oklch_unclipped(lightness, mid, hue_rad, rgb);
            if (rgb_in_gamut(rgb)) {
                lo = mid;
            } else {
                hi = mid;
            }
        }
        oklch_unclipped(lightness, lo, hue_rad, rgb);
    }
    uint32_t r = (uint32_t)lround(255.0 * fmax(0.0, fmin(1.0, rgb[0])));
    uint32_t g = (uint32_t)lround(255.0 * fmax(0.0, fmin(1.0, rgb[1])));
    uint32_t b = (uint32_t)lround(255.0 * fmax(0.0, fmin(1.0, rgb[2])));
    return (r << 16) | (g << 8) | b;
}

static double hue_apart(double a, double b) {
    double d = fmod(fabs(a - b), 360.0);
    return d < 360.0 - d ? d : 360.0 - d;
}

static double own_box_hue(uint64_t id) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < 8; i++) {
        h ^= (uint32_t)((id >> (i * 8)) & 0xffu);
        h *= 16777619u;
    }
    return (double)(h % 360u);
}

static int boxes_linked(const umber_studio_layout_box *a, const umber_studio_layout_box *b) {
    if (a->id == b->id) {
        return 0;
    }
    if ((a->parent_id != 0 && a->parent_id == b->id) || (b->parent_id != 0 && b->parent_id == a->id)) {
        return 1;
    }
    float near_px = 4.0f;
    return a->box.x <= b->box.x + b->box.w + near_px && b->box.x <= a->box.x + a->box.w + near_px &&
           a->box.y <= b->box.y + b->box.h + near_px && b->box.y <= a->box.y + a->box.h + near_px;
}

void umber_studio_color_layout_boxes(umber_studio_layout_box *boxes, int count) {
    if (boxes == NULL || count <= 0) {
        return;
    }
    int *order = malloc((size_t)count * sizeof *order);
    double *hues = malloc((size_t)count * sizeof *hues);
    unsigned char *done = calloc((size_t)count, 1);
    if (order == NULL || hues == NULL || done == NULL) {
        free(order);
        free(hues);
        free(done);
        return;
    }
    for (int i = 0; i < count; i++) {
        order[i] = i;
        for (int j = i; j > 0 && boxes[order[j - 1]].id > boxes[order[j]].id; j--) {
            int tmp = order[j - 1];
            order[j - 1] = order[j];
            order[j] = tmp;
        }
    }
    static const double PI = 3.14159265358979323846;
    for (int k = 0; k < count; k++) {
        int idx = order[k];
        double own = own_box_hue(boxes[idx].id);
        int has_taken = 0;
        for (int j = 0; j < count; j++) {
            if (done[j] && boxes_linked(&boxes[idx], &boxes[j])) {
                has_taken = 1;
                break;
            }
        }
        double best_h = own;
        if (has_taken) {
            double best_min = -1.0;
            double best_own = 361.0;
            for (int step = 0; step < 72; step++) {
                double cand = (double)(step * 5);
                double min_d = 360.0;
                for (int j = 0; j < count; j++) {
                    if (done[j] && boxes_linked(&boxes[idx], &boxes[j])) {
                        double d = hue_apart(cand, hues[j]);
                        if (d < min_d) {
                            min_d = d;
                        }
                    }
                }
                double d_own = hue_apart(cand, own);
                if (min_d > best_min + 1e-9 || (fabs(min_d - best_min) <= 1e-9 && d_own < best_own)) {
                    best_min = min_d;
                    best_own = d_own;
                    best_h = cand;
                }
            }
        }
        hues[idx] = best_h;
        done[idx] = 1;
        if (boxes[idx].fill_rgb == 0 && boxes[idx].edge_rgb == 0) {
            double rad = best_h * PI / 180.0;
            boxes[idx].fill_rgb = umber_studio_oklch_to_rgb(0.82, 0.09, rad);
            boxes[idx].edge_rgb = umber_studio_oklch_to_rgb(0.45, 0.12, rad);
        }
    }
    free(order);
    free(hues);
    free(done);
}

void umber_studio_set_layout_boxes(umber_studio_ctx *st, const umber_studio_layout_box *boxes, int count) {
    if (st == NULL) {
        return;
    }
    int n = count < 0 ? 0 : (count > UMBER_STUDIO_MAX_BOXES ? UMBER_STUDIO_MAX_BOXES : count);
    if (n == 0 || boxes == NULL) {
        st->layout_box_count = 0;
        return;
    }
    umber_studio_layout_box *buf = realloc(st->layout_boxes, (size_t)n * sizeof *buf);
    if (buf == NULL) {
        return;
    }
    st->layout_boxes = buf;
    memcpy(st->layout_boxes, boxes, (size_t)n * sizeof *buf);
    st->layout_box_count = n;
    int need_color = 0;
    for (int i = 0; i < n; i++) {
        if (st->layout_boxes[i].fill_rgb == 0 && st->layout_boxes[i].edge_rgb == 0) {
            need_color = 1;
            break;
        }
    }
    if (need_color) {
        umber_studio_color_layout_boxes(st->layout_boxes, n);
    }
}

void umber_studio_set_tree_steps(umber_studio_ctx *st, const umber_studio_tree_step *steps, int count) {
    if (st == NULL) {
        return;
    }
    int n =
        (steps == NULL || count <= 0) ? 0 : (count > UMBER_STUDIO_MAX_TREE_STEPS ? UMBER_STUDIO_MAX_TREE_STEPS : count);
    st->tree_step_count = n;
    for (int i = 0; i < n; i++) {
        st->tree_step_boxes[i] = steps[i].box;
        st->tree_step_toward[i] = steps[i].toward;
        st_strlcpy(st->tree_step_labels[i], steps[i].label, sizeof st->tree_step_labels[i]);
    }
}

void umber_studio_flash_boxes(umber_studio_ctx *st, const umber_rect *rects, int count, const char *label, int is_reach,
                              uint64_t now_ms, int duration_ms) {
    if (st == NULL) {
        return;
    }
    int n = (rects == NULL || count <= 0)
                ? 0
                : (count > UMBER_STUDIO_MAX_FLASH_BOXES ? UMBER_STUDIO_MAX_FLASH_BOXES : count);
    st->flash_count = n;
    for (int i = 0; i < n; i++) {
        st->flash_rects[i] = rects[i];
    }
    st_strlcpy(st->flash_label, label, sizeof st->flash_label);
    st->flash_is_reach = is_reach != 0;
    uint64_t dur = (uint64_t)(duration_ms > 0 ? duration_ms : 750);
    st->flash_start_ms = now_ms;
    st->flash_until_ms = now_ms + dur;
}

int umber_studio_flash_active(const umber_studio_ctx *st, uint64_t now_ms) {
    if (st == NULL || !st->active || st->flash_count <= 0) {
        return 0;
    }
    return now_ms < st->flash_until_ms ? 1 : 0;
}

void umber_studio_set_ghosts(umber_studio_ctx *st, const umber_studio_ghost_mark *ghosts, int count) {
    if (st == NULL) {
        return;
    }
    int n = (ghosts == NULL || count <= 0) ? 0 : (count > UMBER_STUDIO_MAX_GHOSTS ? UMBER_STUDIO_MAX_GHOSTS : count);
    st->ghost_count = n;
    for (int i = 0; i < n; i++) {
        st->ghost_rects[i] = ghosts[i].box;
        st->ghost_alpha[i] = st_clampf(0.0f, 1.0f, ghosts[i].alpha);
        st->ghost_rgba[i] = ghosts[i].rgba;
        st_strlcpy(st->ghost_labels[i], ghosts[i].label, sizeof st->ghost_labels[i]);
    }
}

/* 64-slot coalescing action queue preserving ordering across non-drag boundaries. */
static int is_coalescable(int kind) {
    return kind == UMBER_STUDIO_ACT_SET_VALUE || kind == UMBER_STUDIO_ACT_SET_PART ||
           kind == UMBER_STUDIO_ACT_SET_DOCK || kind == UMBER_STUDIO_ACT_ISOLATE_PAN;
}

void umber_studio_push_action(umber_studio_ctx *st, int kind, uint64_t item, const char *sec, const char *name,
                              const char *part, const char *val, int flag) {
    if (st == NULL) {
        return;
    }
    const char *s = sec != NULL ? sec : "";
    const char *nm = name != NULL ? name : "";
    const char *pt = part != NULL ? part : "";
    const char *v = val != NULL ? val : "";
    if (st->act_head != st->act_tail && is_coalescable(kind)) {
        int prev = (st->act_tail + UMBER_STUDIO_ACTION_QUEUE_CAP - 1) % UMBER_STUDIO_ACTION_QUEUE_CAP;
        umber_studio_action *pa = &st->actions[prev];
        if (pa->kind == kind && pa->item == item) {
            if (kind == UMBER_STUDIO_ACT_ISOLATE_PAN) {
                if (pa->flag == 0 && flag == 0) {
                    float dx = (float)strtod(pa->sec, NULL) + (float)strtod(s, NULL);
                    float dy = (float)strtod(pa->name, NULL) + (float)strtod(nm, NULL);
                    snprintf(pa->sec, sizeof pa->sec, "%.2f", (double)dx);
                    snprintf(pa->name, sizeof pa->name, "%.2f", (double)dy);
                    return;
                }
            } else if (kind == UMBER_STUDIO_ACT_SET_DOCK ||
                       (strcmp(pa->sec, s) == 0 && strcmp(pa->name, nm) == 0 && strcmp(pa->part, pt) == 0)) {
                st_strlcpy(pa->sec, s, sizeof pa->sec);
                st_strlcpy(pa->name, nm, sizeof pa->name);
                st_strlcpy(pa->part, pt, sizeof pa->part);
                st_strlcpy(pa->val, v, sizeof pa->val);
                pa->flag = flag;
                return;
            }
        }
    }
    int next = (st->act_tail + 1) % UMBER_STUDIO_ACTION_QUEUE_CAP;
    if (next == st->act_head) {
        st->act_head = (st->act_head + 1) % UMBER_STUDIO_ACTION_QUEUE_CAP;
    }
    umber_studio_action *a = &st->actions[st->act_tail];
    a->kind = kind;
    a->item = item;
    a->flag = flag;
    st_strlcpy(a->sec, s, sizeof a->sec);
    st_strlcpy(a->name, nm, sizeof a->name);
    st_strlcpy(a->part, pt, sizeof a->part);
    st_strlcpy(a->val, v, sizeof a->val);
    st->act_tail = next;
}

int umber_studio_poll_action(umber_studio_ctx *st, umber_studio_action *out) {
    if (st == NULL || st->act_head == st->act_tail) {
        return UMBER_STUDIO_ACT_NONE;
    }
    umber_studio_action a = st->actions[st->act_head];
    st->act_head = (st->act_head + 1) % UMBER_STUDIO_ACTION_QUEUE_CAP;
    if (out != NULL) {
        *out = a;
    }
    return a.kind;
}

/* Overlay rendering: layout boxes, Alt tree steps, quadratic flash pulses, and motion ghosts. */
static uint32_t rgb_alpha(uint32_t rgb, unsigned alpha) {
    return st_rgba((rgb >> 16) & 0xffu, (rgb >> 8) & 0xffu, rgb & 0xffu, alpha);
}

static void draw_dashed(const umber_studio_canvas_ops *ops, umber_rect b, float dash, float gap, float thick,
                        uint32_t rgba) {
    for (float at = 0.0f; at < b.w; at += dash + gap) {
        float len = fminf(dash, b.w - at);
        ops->fill(ops->user, b.x + at, b.y, len, thick, 0.0f, rgba);
        ops->fill(ops->user, b.x + at, b.y + b.h - thick, len, thick, 0.0f, rgba);
    }
    for (float at = 0.0f; at < b.h; at += dash + gap) {
        float len = fminf(dash, b.h - at);
        ops->fill(ops->user, b.x, b.y + at, thick, len, 0.0f, rgba);
        ops->fill(ops->user, b.x + b.w - thick, b.y + at, thick, len, 0.0f, rgba);
    }
}

static void draw_step_arrow(const umber_studio_canvas_ops *ops, float x, float y, float cell, int toward,
                            uint32_t rgba) {
    float px = fmaxf(1.0f, floorf(cell / 8.0f));
    float ax = roundf(x + (cell - 8.0f * px) * 0.5f);
    float ay = roundf(y + (cell - 8.0f * px) * 0.5f);
    float sz = 8.0f * px;
    for (int i = 0; i < 4; i++) {
        float across = (float)(2 * i + 1) * px;
        float along = (float)i * px;
        if (toward == UMBER_STUDIO_TOWARD_PARENT) {
            ops->fill(ops->user, ax + sz * 0.5f - across * 0.5f, ay + px + along, across, px, 0.0f, rgba);
        } else if (toward == UMBER_STUDIO_TOWARD_CHILD) {
            ops->fill(ops->user, ax + sz * 0.5f - across * 0.5f, ay + sz - 2.0f * px - along, across, px, 0.0f, rgba);
        } else if (toward == UMBER_STUDIO_TOWARD_PREV_SIBLING) {
            ops->fill(ops->user, ax + px + along, ay + sz * 0.5f - across * 0.5f, px, across, 0.0f, rgba);
        } else {
            ops->fill(ops->user, ax + sz - 2.0f * px - along, ay + sz * 0.5f - across * 0.5f, px, across, 0.0f, rgba);
        }
    }
    if (toward <= UMBER_STUDIO_TOWARD_CHILD) {
        ops->fill(ops->user, ax + sz * 0.5f - px * 0.5f, ay + (toward == 0 ? 5.0f : 1.0f) * px, px, 2.0f * px, 0.0f,
                  rgba);
    } else {
        ops->fill(ops->user, ax + (toward == 2 ? 5.0f : 1.0f) * px, ay + sz * 0.5f - px * 0.5f, 2.0f * px, px, 0.0f,
                  rgba);
    }
}

static void draw_tree_steps(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, float ox, float oy, float sx,
                            float sy, float d) {
    static const uint32_t WAY_COLS[4] = {0xffab40u, 0xb388ffu, 0x51d6c3u, 0x51d6c3u};
    float hair = fmaxf(1.0f, roundf(d));
    int small_sz = (int)lroundf(11.0f * d);
    float adv = umber_studio_mono_advance(st, small_sz, 700);
    float pill_h = roundf(1.6f * (float)small_sz);
    float pad = roundf(6.0f * d);
    for (int i = 0; i < st->tree_step_count; i++) {
        umber_rect b = umber_snap_rect(st->tree_step_boxes[i].x, st->tree_step_boxes[i].y, st->tree_step_boxes[i].w,
                                       st->tree_step_boxes[i].h, sx, sy);
        b.x += ox;
        b.y += oy;
        if (b.w < 4.0f * hair) {
            b.x -= 2.0f * hair;
            b.w = 4.0f * hair;
        }
        if (b.h < 4.0f * hair) {
            b.y -= 2.0f * hair;
            b.h = 4.0f * hair;
        }
        int tw = st->tree_step_toward[i];
        tw = tw < 0 ? 0 : (tw > 3 ? 3 : tw);
        uint32_t col = rgb_alpha(WAY_COLS[tw], 255);
        umber_rect halo = {b.x - hair, b.y - hair, b.w + 2.0f * hair, b.h + 2.0f * hair};
        draw_dashed(ops, halo, 6.0f * d, 4.0f * d, 3.0f * hair, st_rgba(16, 19, 24, 200));
        draw_dashed(ops, b, 6.0f * d, 4.0f * d, 2.0f * hair, col);
        size_t letters = strlen(st->tree_step_labels[i]);
        float lx = roundf(b.x + 3.0f * hair);
        float ly = roundf(b.y + 3.0f * hair);
        float lw = ceilf((float)small_sz + pad * 0.5f + (float)letters * adv) + 2.0f * pad;
        for (int j = 0; j < i; j++) {
            if (fabsf(st->tree_step_boxes[j].x - st->tree_step_boxes[i].x) < 1.0f &&
                fabsf(st->tree_step_boxes[j].y - st->tree_step_boxes[i].y) < 1.0f) {
                ly += pill_h + hair;
            }
        }
        ops->fill(ops->user, lx, ly, lw, pill_h, pill_h * 0.5f, st_rgba(16, 19, 24, 225));
        draw_step_arrow(ops, lx + pad, ly + (pill_h - (float)small_sz) * 0.5f, (float)small_sz, tw, col);
        ops->text_mono(ops->user, lx + pad + (float)small_sz + pad * 0.5f, ly, pill_h, (float)small_sz, 700,
                       st_rgba(255, 255, 255, 255), st->tree_step_labels[i], (uint32_t)letters);
    }
}

static void draw_flashes(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, umber_rect stage, float sx, float sy,
                         float d, uint64_t now_ms) {
    if (!umber_studio_flash_active(st, now_ms)) {
        return;
    }
    uint64_t elapsed = now_ms >= st->flash_start_ms ? now_ms - st->flash_start_ms : 0;
    uint64_t total = st->flash_until_ms > st->flash_start_ms ? st->flash_until_ms - st->flash_start_ms : 750;
    uint64_t hold = total / 3;
    float alpha = 1.0f;
    if (elapsed > hold && total > hold) {
        float t = st_clampf(0.0f, 1.0f, (float)(elapsed - hold) / (float)(total - hold));
        alpha = (1.0f - t) * (1.0f - t);
    }
    if (alpha <= 0.01f) {
        return;
    }
    unsigned cr = st->flash_is_reach ? 182u : 96u;
    unsigned cg = st->flash_is_reach ? 142u : 204u;
    unsigned cb = 255u;
    unsigned fill_a = (unsigned)lroundf((st->flash_is_reach ? 34.0f : 38.0f) * alpha);
    unsigned edge_a = (unsigned)lroundf(235.0f * alpha);
    unsigned halo_a = (unsigned)lroundf(160.0f * alpha);
    float hair = fmaxf(1.0f, roundf(d));
    float bw = fmaxf(1.5f, roundf(1.8f * d));
    umber_rect primary = {0};
    for (int i = 0; i < st->flash_count; i++) {
        umber_rect b = umber_snap_rect(st->flash_rects[i].x, st->flash_rects[i].y, st->flash_rects[i].w,
                                       st->flash_rects[i].h, sx, sy);
        b.x += stage.x;
        b.y += stage.y;
        if (i == 0) {
            primary = b;
        }
        float rad = fminf(6.0f * d, fminf(b.w, b.h) * 0.25f);
        ops->fill(ops->user, b.x, b.y, b.w, b.h, rad, st_rgba(cr, cg, cb, fill_a));
        ops->border(ops->user, b.x - hair, b.y - hair, b.w + 2.0f * hair, b.h + 2.0f * hair, hair, rad + hair,
                    st_rgba(16, 20, 28, halo_a));
        ops->border(ops->user, b.x, b.y, b.w, b.h, bw, rad, st_rgba(cr, cg, cb, edge_a));
    }
    if (st->flash_label[0] != '\0' && primary.w > 0.0f && primary.h > 0.0f) {
        int lsz = (int)lroundf(11.0f * d);
        float tw = umber_studio_measure_ui(st, lsz, 600, st->flash_label, -1);
        float ph = roundf(20.0f * d);
        float pw = tw + 14.0f * d;
        float px =
            st_clampf(stage.x + 8.0f * d, fmaxf(stage.x + 8.0f * d, stage.x + stage.w - pw - 8.0f * d), primary.x);
        float py = primary.y >= stage.y + ph + 8.0f * d ? primary.y - ph - 5.0f * d : primary.y + primary.h + 5.0f * d;
        ops->fill(ops->user, px, py, pw, ph, 5.0f * d, st_rgba(18, 22, 30, (unsigned)lroundf(232.0f * alpha)));
        ops->border(ops->user, px, py, pw, ph, hair, 5.0f * d, st_rgba(cr, cg, cb, edge_a));
        ops->text_ui(ops->user, px + 7.0f * d, py, ph, (float)lsz, 600,
                     st_rgba(240, 245, 252, (unsigned)lroundf(255.0f * alpha)), st->flash_label,
                     (uint32_t)strlen(st->flash_label));
    }
}

void umber_studio_priv_draw_overlays(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, int width, int height,
                                     float density, uint64_t now_ms) {
    float sx = st->scale_x[0] > 0.0f ? st->scale_x[0] : density;
    float sy = st->scale_y[0] > 0.0f ? st->scale_y[0] : density;
    umber_rect stage = {0.0f, 0.0f, (float)width, (float)height};
    int clipped = 0;
    if (st->canvas_rect.w > 0.0f && st->canvas_rect.h > 0.0f) {
        stage = umber_snap_rect(st->canvas_rect.x, st->canvas_rect.y, st->canvas_rect.w, st->canvas_rect.h, sx, sy);
        int32_t cclip[4] = {0};
        umber_snap_clip(st->canvas_rect.x, st->canvas_rect.y, st->canvas_rect.w, st->canvas_rect.h, sx, sy, cclip);
        umber_studio_priv_set_clip(st, ops, cclip);
        clipped = 1;
    }
    float hair = fmaxf(1.0f, roundf(density));
    if (st->boxes_on) {
        for (int i = 0; i < st->layout_box_count; i++) {
            umber_rect b = umber_snap_rect(st->layout_boxes[i].box.x, st->layout_boxes[i].box.y,
                                           st->layout_boxes[i].box.w, st->layout_boxes[i].box.h, sx, sy);
            b.x += stage.x;
            b.y += stage.y;
            ops->fill(ops->user, b.x, b.y, b.w, b.h, 0.0f, rgb_alpha(st->layout_boxes[i].fill_rgb, 56));
            ops->border(ops->user, b.x, b.y, b.w, b.h, hair, 0.0f, rgb_alpha(st->layout_boxes[i].edge_rgb, 255));
            if (b.w > 2.0f * hair && b.h > 2.0f * hair) {
                ops->border(ops->user, b.x + hair, b.y + hair, b.w - 2.0f * hair, b.h - 2.0f * hair, hair, 0.0f,
                            rgb_alpha(st->layout_boxes[i].fill_rgb, 255));
            }
        }
    }
    if (st->tree_step_count > 0) {
        draw_tree_steps(st, ops, stage.x, stage.y, sx, sy, density);
    }
    for (int i = 0; i < st->ghost_count; i++) {
        umber_rect b = umber_snap_rect(st->ghost_rects[i].x, st->ghost_rects[i].y, st->ghost_rects[i].w,
                                       st->ghost_rects[i].h, sx, sy);
        b.x += stage.x;
        b.y += stage.y;
        uint32_t base = st->ghost_rgba[i] != 0 ? st->ghost_rgba[i] : st_rgba(120, 210, 255, 255);
        unsigned a = (unsigned)lroundf((float)((base >> 24) & 0xffu) * st->ghost_alpha[i]);
        uint32_t edge = (base & 0x00ffffffu) | (a << 24);
        uint32_t fill = (base & 0x00ffffffu) | ((a / 4u) << 24);
        ops->fill(ops->user, b.x, b.y, b.w, b.h, 3.0f * density, fill);
        ops->border(ops->user, b.x, b.y, b.w, b.h, hair, 3.0f * density, edge);
    }
    draw_flashes(st, ops, stage, sx, sy, density, now_ms);
    if (clipped) {
        umber_studio_priv_set_clip(st, ops, NULL);
    }
}

static void draw_workspace_surround(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, int width, int height,
                                    float d) {
    if (!st->framed || st->canvas_rect.w <= 0.0f || st->canvas_rect.h <= 0.0f) {
        return;
    }
    float sx = st->scale_x[0] > 0.0f ? st->scale_x[0] : d;
    float sy = st->scale_y[0] > 0.0f ? st->scale_y[0] : d;
    umber_rect c = umber_snap_rect(st->canvas_rect.x, st->canvas_rect.y, st->canvas_rect.w, st->canvas_rect.h, sx, sy);
    uint32_t mat = st_rgba(16, 18, 23, 255);
    float fw = (float)width;
    float fh = (float)height;
    if (c.y > 0.0f) {
        ops->fill(ops->user, 0.0f, 0.0f, fw, c.y, 0.0f, mat);
    }
    if (c.y + c.h < fh) {
        ops->fill(ops->user, 0.0f, c.y + c.h, fw, fh - (c.y + c.h), 0.0f, mat);
    }
    if (c.x > 0.0f) {
        ops->fill(ops->user, 0.0f, c.y, c.x, c.h, 0.0f, mat);
    }
    if (c.x + c.w < fw) {
        ops->fill(ops->user, c.x + c.w, c.y, fw - (c.x + c.w), c.h, 0.0f, mat);
    }
    float hair = fmaxf(1.0f, roundf(d));
    ops->border(ops->user, c.x - hair, c.y - hair, c.w + 2.0f * hair, c.h + 2.0f * hair, hair, 0.0f,
                st_rgba(74, 84, 102, 255));
}

void umber_studio_draw_canvas(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, int width, int height,
                              float density, uint64_t now_ms) {
    if (st == NULL || ops == NULL || !st->active || width <= 0 || height <= 0) {
        return;
    }
    float d = (isfinite(density) && density > 0.0f) ? density : 1.0f;
    st->hit_count[0] = 0;
    draw_workspace_surround(st, ops, width, height, d);
    umber_studio_priv_draw_overlays(st, ops, width, height, d, now_ms);
    if (st->in_window_panel && !st->popout_open && st->panel_rect.w > 0.0f && st->panel_rect.h > 0.0f) {
        float sx = st->scale_x[0] > 0.0f ? st->scale_x[0] : d;
        float sy = st->scale_y[0] > 0.0f ? st->scale_y[0] : d;
        umber_rect pb = umber_snap_rect(st->panel_rect.x, st->panel_rect.y, st->panel_rect.w, st->panel_rect.h, sx, sy);
        umber_studio_draw_panel(st, ops, pb, d, 0);
    }
    if (st->help_open) {
        umber_studio_priv_draw_help_modal(st, ops, width, height, d);
    }
}

void umber_studio_draw_overlay(void *data, const umber_overlay_view *view, umber_overlay_sink *sink) {
    umber_studio_ctx *st = data;
    if (st == NULL || view == NULL || sink == NULL) {
        return;
    }
    if (st->cfg.overlay_target != NULL && view->target != st->cfg.overlay_target) {
        return;
    }
    if (!st->active) {
        return;
    }
    if (view->finished != NULL) {
        st->last_rec = *view->finished;
        st->has_diag = 1;
    } else if (view->record != NULL) {
        st->last_rec = *view->record;
        st->has_diag = 1;
    }
    if ((st->cfg.features & UMBER_STUDIO_FEAT_INSPECTOR) != 0 && st->inspector != NULL &&
        umber_inspector_parts(st->inspector) != 0) {
        umber_inspector_style(st->inspector, st->cfg.inspector_family, st->density);
        umber_inspector_draw(st->inspector, view, sink);
    }
    st_umber_sink_state state = {0};
    umber_studio_canvas_ops ops = {0};
    umber_studio_priv_make_umber_sink_ops(st, sink, &ops, &state, sizeof state);
    umber_studio_draw_canvas(st, &ops, view->width, view->height, st->density, st->clock_ms);
}

int umber_studio_active(const umber_studio_ctx *st) {
    return st != NULL && st->active ? 1 : 0;
}

int umber_studio_dragging(const umber_studio_ctx *st) {
    return st != NULL && st->active && st->dragging_kind != ST_HIT_NONE ? 1 : 0;
}

int umber_studio_value_gesture(const umber_studio_ctx *st) {
    if (st == NULL || !st->active) {
        return 0;
    }
    int k = st->dragging_kind;
    return (k == ST_HIT_SLIDER || k == ST_HIT_PICKER_SV || k == ST_HIT_PICKER_HUE || k == ST_HIT_PICKER_ALPHA ||
            k == ST_HIT_COLOUR_ANGLE || k == ST_HIT_COMPOUND_SLIDER)
               ? 1
               : 0;
}

int umber_studio_text_focused(const umber_studio_ctx *st) {
    return st != NULL && st->active && st->editing_text ? 1 : 0;
}

int umber_studio_key_focused(const umber_studio_ctx *st) {
    return st != NULL && st->active && (st->editing_text || st->help_open) ? 1 : 0;
}

int umber_studio_help_open(const umber_studio_ctx *st) {
    return st != NULL && st->active && st->help_open ? 1 : 0;
}

int umber_studio_cursor_hint(const umber_studio_ctx *st) {
    return st != NULL ? st->cursor_hint : UMBER_STUDIO_CURSOR_DEFAULT;
}
