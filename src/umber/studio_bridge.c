#include "studio_bridge.h"

#if MUZAITEN_UMBER_DEV_TOOLS

#include "layout_config.h"
#include "ui_theme.h"

#include <umber-shell/host.h>
#include <umber/studio_sdl.h>

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
    H_ELEM_VIEW = 101,
    H_ELEM_NOTICE = 102,

    H_THEME_MODE = 201,
    H_THEME_ACCENT = 202,
    H_THEME_CHROME = 203,
    H_THEME_SURFACE = 204,
    H_THEME_SELECTION = 205,
    H_THEME_SEEK = 206,
    H_THEME_STATUS_BAR = 207,

    H_LAY_PRESET = 301,
    H_LAY_ARTIST_W = 302,
    H_LAY_RIGHT_W = 303,
    H_LAY_MENU_BAR = 304,
    H_LAY_NAV_BAR = 305,
    H_LAY_ARTIST_SB = 306,
    H_LAY_ALBUM_GRID = 307,
    H_LAY_RIGHT_SB = 308,
    H_LAY_STATUS_BAR = 309,
    H_LAY_PB_BOTTOM = 310,
    H_LAY_COL_ALBUM = 311,
    H_LAY_COL_RATING = 312,

    H_INSP_CAPTURE = 401,
    H_INSP_GLASS = 402,
    H_INSP_HEAT_METRIC = 403,
    H_INSP_OKLCH_BOXES = 404,
    H_INSP_BOXES = 405,
    H_INSP_HEAT = 406,
    H_INSP_LENSES = 407,
    H_INSP_TOTALS = 408,
    H_INSP_EVENTS = 409,
};

enum {
    MZT_STUDIO_UNDO_CAP = 16,
};

typedef struct mzt_studio_snapshot {
    mzt_layout_config layout;
    bool ov_enabled[MZT_TCOL_COUNT];
    uint32_t ov_rgba[MZT_TCOL_COUNT];
} mzt_studio_snapshot;

struct mzt_studio_bridge {
    umber_studio_ctx *studio;
    umber_studio_pins *pins;
    umber_studio_isolate *isolate;
    umber_studio_thumb *thumb;
    umber_studio_sdl_popout popout;
    umber_studio_sdl_cursors cursors;

    const umber_target *overlay_target;

    bool active;
    bool boxes_on;
    bool help_open;
    bool info_open;
    bool comparing;
    bool popout_open;
    int dock;
    float float_x;
    float float_y;
    char frame_id[32];
    char active_tab[32];
    uint64_t tab_selected[4];
    int dirty_count;
    char diagnostic[160];

    /* Unified inspector & glass tier mirrors */
    uint32_t inspector_parts;
    umber_inspector_heat inspector_heat;
    umber_glass glass_tier;
    bool glass_explicit_fallback;
    uint32_t umbf_capture_seq;

    /* Selected gishur node & stamped breadcrumb table */
    uint64_t selected_node_id;
    uint64_t tree_stamp;
    uint64_t crumb_ids[UMBER_STUDIO_MAX_CRUMBS];
    int crumb_count;

    /* Layout box cache to avoid unnecessary O(N^2) OKLCH recoloring */
    uint64_t last_boxes_seq;
    mzt_view last_boxes_view;
    int last_boxes_w;
    int last_boxes_h;

    /* Current computed workspace/canvas/panel layout */
    umber_studio_layout layout;
    int last_win_w;
    int last_win_h;
    float scale_x;
    float scale_y;

    /* Undo / compare / bypass state */
    bool has_baseline;
    mzt_studio_snapshot baseline;
    bool has_compare_saved;
    mzt_studio_snapshot compare_saved;
    mzt_studio_snapshot undo_ring[MZT_STUDIO_UNDO_CAP];
    int undo_count;
    bool colour_bypassed[MZT_TCOL_COUNT];
    uint32_t colour_bypass_saved[MZT_TCOL_COUNT];

    /* Pins & capture persistence metadata */
    mzt_paths paths;
    char pins_json_path[PATH_MAX];
    bool pins_visible;
    bool pins_dirty_save;
    bool swallow_app_mouse_up;
};

static const umber_studio_tab MZT_STUDIO_TABS[4] = {
    {"element", "Element"},
    {"theme", "Theme"},
    {"layout", "Layout"},
    {"inspector", "Inspector"},
};

static const umber_studio_frame_preset MZT_STUDIO_PRESETS[5] = {
    {"unframed", "Full", 0.0f, 0.0f},
    {"1440x900", "1440", 1440.0f, 900.0f},
    {"1280x800", "1280", 1280.0f, 800.0f},
    {"1024x640", "1024", 1024.0f, 640.0f},
    {"412x892", "Phone", 412.0f, 892.0f},
};

static const char *const MZT_WIDGET_NAMES[UMBER_STUDIO_W_COUNT] = {
    "slider", "toggle", "choice", "bitmask", "colour", "compound", "text", "notice",
};

static const char *const MZT_TAB_IDS[4] = {
    "element", "theme", "layout", "inspector",
};

static void mkdir_parent(const char *path) {
    if (path == NULL) return;
    const char *slash = strrchr(path, '/');
    if (slash == NULL || slash == path) return;
    char tmp[PATH_MAX];
    size_t len = (size_t)(slash - path);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, path, len);
    tmp[len] = '\0';
    for (size_t i = 1U; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0755);
}

static size_t studio_inspector_name_cb(void *data, uint32_t element, char *out, size_t cap) {
    (void)data;
    return mzt_ui_node_label((uint64_t)element, out, cap);
}

static size_t count_utf8_codepoints(const char *s, size_t len) {
    size_t n = 0U;
    for (size_t i = 0U; i < len; ++i) {
        if (((unsigned char)s[i] & 0xC0U) != 0x80U) n++;
    }
    return n;
}

static int tab_index_from_id(const char *tab_id) {
    if (tab_id == NULL) return 0;
    for (int i = 0; i < 4; ++i) {
        if (strcmp(tab_id, MZT_TAB_IDS[i]) == 0) return i;
    }
    return 0;
}

static void preset_dims_for_id(const char *frame_id, float *out_w, float *out_h) {
    *out_w = 0.0f;
    *out_h = 0.0f;
    if (frame_id == NULL) return;
    for (size_t i = 0U; i < sizeof(MZT_STUDIO_PRESETS) / sizeof(*MZT_STUDIO_PRESETS); ++i) {
        if (strcmp(frame_id, MZT_STUDIO_PRESETS[i].id) == 0) {
            *out_w = MZT_STUDIO_PRESETS[i].width;
            *out_h = MZT_STUDIO_PRESETS[i].height;
            return;
        }
    }
}

static void capture_snapshot(const mzt_ui *ui, mzt_studio_snapshot *out) {
    memset(out, 0, sizeof(*out));
    const mzt_layout_config *lay = mzt_ui_get_layout(ui);
    if (lay != NULL) out->layout = *lay;
    for (int i = 0; i < (int)MZT_TCOL_COUNT; ++i) {
        out->ov_enabled[i] = mzt_ui_has_theme_color_override(ui, (mzt_theme_color_slot)i);
        out->ov_rgba[i] = mzt_ui_get_theme_color(ui, (mzt_theme_color_slot)i);
    }
}

static void restore_snapshot(mzt_ui *ui, const mzt_studio_snapshot *snap) {
    if (ui == NULL || snap == NULL) return;
    mzt_ui_set_layout(ui, &snap->layout, false);
    mzt_ui_set_theme(ui, snap->layout.theme);
    for (int i = 0; i < (int)MZT_TCOL_COUNT; ++i) {
        mzt_ui_set_theme_color_override(ui, (mzt_theme_color_slot)i, snap->ov_enabled[i], snap->ov_rgba[i]);
    }
}

static void push_undo(mzt_studio_bridge *b, const mzt_ui *ui) {
    if (b == NULL || ui == NULL) return;
    if (!b->has_baseline) {
        capture_snapshot(ui, &b->baseline);
        b->has_baseline = true;
    }
    if (b->undo_count >= MZT_STUDIO_UNDO_CAP) {
        memmove(&b->undo_ring[0], &b->undo_ring[1],
                (size_t)(MZT_STUDIO_UNDO_CAP - 1) * sizeof(b->undo_ring[0]));
        b->undo_count = MZT_STUDIO_UNDO_CAP - 1;
    }
    capture_snapshot(ui, &b->undo_ring[b->undo_count++]);
}

static void derive_pin_shot_paths(const mzt_studio_bridge *b, int number,
                                  char png_out[UMBER_STUDIO_PIN_PATH_MAX],
                                  char umbf_out[UMBER_STUDIO_PIN_PATH_MAX]) {
    char dir[UMBER_STUDIO_PIN_PATH_MAX - 32];
    const char *slash = strrchr(b->pins_json_path, '/');
    if (slash != NULL && slash > b->pins_json_path) {
        size_t n = (size_t)(slash - b->pins_json_path);
        if (n >= sizeof(dir)) n = sizeof(dir) - 1U;
        memcpy(dir, b->pins_json_path, n);
        dir[n] = '\0';
    } else {
        snprintf(dir, sizeof(dir), ".");
    }
    snprintf(png_out, UMBER_STUDIO_PIN_PATH_MAX, "%s/pin-%02d.jxl", dir, number);
    snprintf(umbf_out, UMBER_STUDIO_PIN_PATH_MAX, "%s/pin-%02d.umbf", dir, number);
}

/* ==================== Lifecycle ==================== */

bool mzt_studio_bridge_is_enabled(void) {
    return true;
}

static bool pins_effective_visible(const mzt_studio_bridge *b) {
    if (b == NULL || b->pins == NULL) return false;
    return b->pins_visible || b->active ||
           umber_studio_pins_armed(b->pins) != 0 ||
           umber_studio_pins_open_index(b->pins) >= 0;
}

static void open_pins_mode(mzt_studio_bridge *b) {
    if (b == NULL || b->pins == NULL) return;
    b->pins_visible = true;
    umber_studio_pins_set_armed(b->pins, 1);
    umber_studio_pins_set_banner(b->pins,
        "PIN MODE (F9 exit) - Click element to pin - Enter saves - Shift+Enter newline - Esc closes");
}

static void close_pins_overlay(mzt_studio_bridge *b, SDL_Window *main_win) {
    if (b == NULL) return;
    b->pins_visible = false;
    b->swallow_app_mouse_up = false;
    if (b->pins != NULL) {
        umber_studio_pins_set_armed(b->pins, 0);
        (void)umber_studio_pins_set_open(b->pins, -1);
        umber_studio_pins_focus_lost(b->pins);
    }
    umber_studio_sdl_apply_cursor(&b->cursors, UMBER_STUDIO_CURSOR_DEFAULT);
    if (main_win != NULL) SDL_StopTextInput(main_win);
    if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
}

mzt_studio_bridge *mzt_studio_bridge_create(umber *measure_core, const mzt_paths *paths,
                                            const char *pins_json_path) {
    mzt_studio_bridge *b = (mzt_studio_bridge *)calloc(1U, sizeof(*b));
    if (b == NULL) return NULL;

    umber_studio_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.measure_core = measure_core;
    cfg.ui_family = MZT_STUDIO_UI_FAMILY;
    cfg.mono_family = MZT_STUDIO_MONO_FAMILY;
    cfg.inspector_family = MZT_STUDIO_INSPECTOR_FAMILY;
    cfg.thumb_image_ref = MZT_STUDIO_THUMB_IMAGE_REF;
    cfg.title = "Umber Studio";
    cfg.features = UMBER_STUDIO_FEAT_ALL;
    cfg.overlay_target = NULL;

    b->studio = umber_studio_open(&cfg);
    b->pins = umber_studio_pins_open();
    b->isolate = umber_studio_isolate_open();
    b->thumb = umber_studio_thumb_open();
    if (b->studio == NULL || b->pins == NULL || b->isolate == NULL || b->thumb == NULL) {
        mzt_studio_bridge_destroy(b);
        return NULL;
    }

    umber_inspector *ins = umber_studio_inspector_get(b->studio);
    if (ins != NULL) {
        umber_inspector_names(ins, studio_inspector_name_cb, NULL);
    }

    (void)umber_studio_set_tabs(b->studio, MZT_STUDIO_TABS, 4);
    (void)umber_studio_set_frame_presets(b->studio, MZT_STUDIO_PRESETS, 5);

    b->dock = UMBER_STUDIO_DOCK_RIGHT;
    b->float_x = 40.0f;
    b->float_y = 40.0f;
    snprintf(b->frame_id, sizeof(b->frame_id), "unframed");
    snprintf(b->active_tab, sizeof(b->active_tab), "element");
    b->tab_selected[0] = H_ELEM_VIEW;
    b->tab_selected[1] = H_THEME_ACCENT;
    b->tab_selected[2] = H_LAY_ARTIST_W;
    b->tab_selected[3] = H_INSP_CAPTURE;
    b->inspector_parts = 0U;
    b->inspector_heat = UMBER_HEAT_GPU;
    b->glass_tier = UMBER_GLASS_FULL;
    b->selected_node_id = 1ULL;
    b->tree_stamp = 1ULL;
    b->last_win_w = 1280;
    b->last_win_h = 800;
    b->scale_x = 1.0f;
    b->scale_y = 1.0f;

    if (paths != NULL) {
        b->paths = *paths;
    } else {
        (void)mzt_paths_resolve(NULL, &b->paths);
    }

    if (pins_json_path != NULL && pins_json_path[0] != '\0') {
        snprintf(b->pins_json_path, sizeof(b->pins_json_path), "%s", pins_json_path);
    } else {
        mzt_paths_pins_file(&b->paths, b->pins_json_path, sizeof(b->pins_json_path));
    }

    return b;
}

void mzt_studio_bridge_destroy(mzt_studio_bridge *b) {
    if (b == NULL) return;
    if (b->pins_dirty_save && b->pins != NULL) {
        (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
    }
    umber_studio_sdl_popout_close(&b->popout);
    umber_studio_sdl_cursors_free(&b->cursors);
    umber_studio_thumb_close(b->thumb);
    umber_studio_isolate_close(b->isolate);
    umber_studio_pins_close(b->pins);
    umber_studio_close(b->studio);
    free(b);
}

umber_studio_ctx *mzt_studio_bridge_ctx(mzt_studio_bridge *b) {
    return b != NULL ? b->studio : NULL;
}

umber_studio_pins *mzt_studio_bridge_pins(mzt_studio_bridge *b) {
    return b != NULL ? b->pins : NULL;
}

umber_studio_isolate *mzt_studio_bridge_isolate(mzt_studio_bridge *b) {
    return b != NULL ? b->isolate : NULL;
}

umber_studio_thumb *mzt_studio_bridge_thumb(mzt_studio_bridge *b) {
    return b != NULL ? b->thumb : NULL;
}

/* ==================== Studio State Accessors ==================== */

void mzt_studio_bridge_set_active(mzt_studio_bridge *b, bool active) {
    if (b == NULL) return;
    b->active = active;
    if (!active) {
        if (b->popout_open) {
            umber_studio_sdl_popout_close(&b->popout);
            b->popout_open = false;
        }
        umber_studio_sdl_apply_cursor(&b->cursors, UMBER_STUDIO_CURSOR_DEFAULT);
        if (!b->pins_visible && b->pins != NULL) {
            umber_studio_pins_set_armed(b->pins, 0);
            (void)umber_studio_pins_set_open(b->pins, -1);
            umber_studio_pins_focus_lost(b->pins);
            if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
        }
    }
}

void mzt_studio_bridge_set_pins_visible(mzt_studio_bridge *b, bool visible) {
    if (b == NULL) return;
    if (visible) {
        b->pins_visible = true;
    } else {
        close_pins_overlay(b, NULL);
    }
}

bool mzt_studio_bridge_pins_visible(const mzt_studio_bridge *b) {
    return b != NULL && b->pins_visible;
}

void mzt_studio_bridge_arm_pin_mode(mzt_studio_bridge *b, bool armed) {
    if (b == NULL || b->pins == NULL) return;
    if (armed) {
        open_pins_mode(b);
    } else {
        umber_studio_pins_set_armed(b->pins, 0);
        umber_studio_sdl_apply_cursor(&b->cursors, UMBER_STUDIO_CURSOR_DEFAULT);
    }
}

void mzt_studio_bridge_toggle_pins(mzt_studio_bridge *b, SDL_Window *main_win) {
    if (b == NULL || b->pins == NULL) return;
    if (b->pins_visible) {
        close_pins_overlay(b, main_win);
    } else {
        open_pins_mode(b);
    }
}

bool mzt_studio_bridge_open_pin(mzt_studio_bridge *b, int index) {
    if (b == NULL || b->pins == NULL) return false;
    int ok = umber_studio_pins_set_open(b->pins, index);
    if (ok != 0 && index >= 0) {
        b->pins_visible = true;
    }
    return ok != 0;
}

bool mzt_studio_bridge_is_dragging(const mzt_studio_bridge *b) {
    if (b == NULL) return false;
    return (b->studio != NULL && umber_studio_dragging(b->studio) != 0) ||
           (b->pins != NULL && umber_studio_pins_dragging(b->pins) != 0);
}

bool mzt_studio_bridge_flash_active(const mzt_studio_bridge *b, uint64_t now_ms) {
    if (b == NULL || b->studio == NULL) return false;
    return umber_studio_flash_active(b->studio, now_ms) != 0;
}

bool mzt_studio_bridge_active(const mzt_studio_bridge *b) {
    return b != NULL && b->active;
}

void mzt_studio_bridge_set_tab(mzt_studio_bridge *b, const char *tab_id) {
    if (b == NULL || tab_id == NULL) return;
    int idx = tab_index_from_id(tab_id);
    snprintf(b->active_tab, sizeof(b->active_tab), "%s", MZT_TAB_IDS[idx]);
    if (b->studio != NULL) {
        umber_studio_set_selected(b->studio, b->tab_selected[idx]);
    }
}

const char *mzt_studio_bridge_tab(const mzt_studio_bridge *b) {
    return b != NULL ? b->active_tab : "element";
}

void mzt_studio_bridge_set_boxes(mzt_studio_bridge *b, bool on) {
    if (b == NULL) return;
    b->boxes_on = on;
    if (b->studio != NULL) {
        umber_studio_set_toggles(b->studio, b->boxes_on ? 1 : 0, b->help_open ? 1 : 0);
    }
}

bool mzt_studio_bridge_boxes(const mzt_studio_bridge *b) {
    return b != NULL && b->boxes_on;
}

void mzt_studio_bridge_set_frame_preset(mzt_studio_bridge *b, const char *frame_id) {
    if (b == NULL || frame_id == NULL) return;
    for (size_t i = 0U; i < sizeof(MZT_STUDIO_PRESETS) / sizeof(*MZT_STUDIO_PRESETS); ++i) {
        if (strcmp(frame_id, MZT_STUDIO_PRESETS[i].id) == 0) {
            snprintf(b->frame_id, sizeof(b->frame_id), "%s", MZT_STUDIO_PRESETS[i].id);
            return;
        }
    }
    snprintf(b->frame_id, sizeof(b->frame_id), "unframed");
}

void mzt_studio_bridge_set_inspector_parts(mzt_studio_bridge *b, uint32_t parts, umber_inspector_heat heat) {
    if (b == NULL || b->studio == NULL) return;
    b->inspector_parts = parts & (uint32_t)UMBER_INSPECT_ALL;
    b->inspector_heat = heat;
    umber_studio_inspector_show(b->studio, b->inspector_parts, b->inspector_heat);
}

uint32_t mzt_studio_bridge_inspector_parts(const mzt_studio_bridge *b) {
    if (b == NULL || b->studio == NULL) return 0U;
    return umber_studio_inspector_parts(b->studio);
}

bool mzt_studio_bridge_needs_recording(const mzt_studio_bridge *b) {
    if (b == NULL) return false;
    return b->active || mzt_studio_bridge_inspector_parts(b) != 0U;
}

void mzt_studio_bridge_set_overlay_target(mzt_studio_bridge *b, const umber_target *target) {
    if (b == NULL) return;
    b->overlay_target = target;
    if (b->studio != NULL) {
        umber_studio_set_overlay_target(b->studio, target);
    }
}

void mzt_studio_bridge_set_glass_tier(mzt_studio_bridge *b, mzt_renderer *rnd,
                                      umber_glass tier, bool explicit_fallback) {
    if (b == NULL) return;
    b->glass_tier = tier;
    b->glass_explicit_fallback = explicit_fallback;
    if (b->studio != NULL) {
        umber_studio_set_glass_tier(b->studio, tier, explicit_fallback ? 1 : 0);
    }
    if (rnd != NULL) {
        mzt_renderer_set_glass_mode(rnd, tier);
    }
}

void mzt_studio_bridge_compute_layout(mzt_studio_bridge *b, int win_w, int win_h, umber_studio_layout *out_layout) {
    float ww = (float)(win_w > 1 ? win_w : 1);
    float wh = (float)(win_h > 1 ? win_h : 1);
    umber_studio_layout lay;
    memset(&lay, 0, sizeof(lay));
    lay.window_w = ww;
    lay.window_h = wh;
    lay.canvas_rect = (umber_rect){0.0f, 0.0f, ww, wh};
    if (b != NULL && b->active) {
        float rw = 0.0f, rh = 0.0f;
        preset_dims_for_id(b->frame_id, &rw, &rh);
        (void)umber_studio_compute_layout(rw, rh, b->dock, b->float_x, b->float_y, ww, wh, &lay);
        b->layout = lay;
        b->last_win_w = win_w;
        b->last_win_h = win_h;
    } else if (b != NULL) {
        b->layout = lay;
        b->last_win_w = win_w;
        b->last_win_h = win_h;
    }
    if (out_layout != NULL) {
        *out_layout = lay;
    }
}

umber_rect mzt_studio_bridge_canvas_rect(const mzt_studio_bridge *b, int win_w, int win_h) {
    if (b != NULL && b->active && b->layout.canvas_rect.w > 0.0f && b->layout.canvas_rect.h > 0.0f) {
        return b->layout.canvas_rect;
    }
    return (umber_rect){0.0f, 0.0f, (float)(win_w > 1 ? win_w : 1), (float)(win_h > 1 ? win_h : 1)};
}

/* ==================== Syncing App State -> libumber_studio ==================== */

static void sync_layout_boxes(mzt_studio_bridge *b, const mzt_ui *ui, int win_w, int win_h) {
    if (b == NULL || b->studio == NULL || ui == NULL) return;
    if (!b->boxes_on) {
        if (b->last_boxes_seq != 0ULL) {
            umber_studio_set_layout_boxes(b->studio, NULL, 0);
            b->last_boxes_seq = 0ULL;
        }
        return;
    }
    const gishur_frame *gf = mzt_ui_gishur_frame(ui);
    if (gf == NULL || gf->boxes == NULL || gf->ids == NULL || gf->node_count == 0U) return;

    mzt_view v = mzt_ui_get_view(ui);
    if (gf->sequence == b->last_boxes_seq && v == b->last_boxes_view &&
        win_w == b->last_boxes_w && win_h == b->last_boxes_h) {
        return;
    }

    int cap = (int)(gf->node_count < (uint32_t)UMBER_STUDIO_MAX_BOXES ? gf->node_count : (uint32_t)UMBER_STUDIO_MAX_BOXES);
    umber_studio_layout_box *boxes = (umber_studio_layout_box *)calloc((size_t)cap, sizeof(*boxes));
    if (boxes == NULL) return;

    int count = 0;
    for (uint32_t i = 0U; i < gf->node_count && count < cap; ++i) {
        const gishur_box *gb = &gf->boxes[i];
        if (gb->width < 2.0f || gb->height < 2.0f) continue;
        uint64_t pid = 0ULL;
        float best_area = 1e30f;
        for (int j = (int)i - 1; j >= 0; --j) {
            const gishur_box *pb = &gf->boxes[j];
            if (pb->width < 2.0f || pb->height < 2.0f) continue;
            if (pb->x <= gb->x + 0.5f && pb->y <= gb->y + 0.5f &&
                pb->x + pb->width >= gb->x + gb->width - 0.5f &&
                pb->y + pb->height >= gb->y + gb->height - 0.5f) {
                float area = pb->width * pb->height;
                if (area < best_area) {
                    best_area = area;
                    pid = gf->ids[j].value;
                }
            }
        }
        boxes[count].id = gf->ids[i].value;
        boxes[count].parent_id = pid;
        boxes[count].box = (umber_rect){gb->x, gb->y, gb->width, gb->height};
        boxes[count].fill_rgb = 0U;
        boxes[count].edge_rgb = 0U;
        count++;
    }

    umber_studio_set_layout_boxes(b->studio, boxes, count);
    free(boxes);

    b->last_boxes_seq = gf->sequence;
    b->last_boxes_view = v;
    b->last_boxes_w = win_w;
    b->last_boxes_h = win_h;
}

static void sync_tab_element(mzt_studio_bridge *b, const mzt_ui *ui) {
    static const char *const VIEW_VALS[8] = {
        "queue", "library", "playlists", "search", "files", "history", "extensions", "diagnostics",
    };
    static const char *const VIEW_LABELS[8] = {
        "Queue", "Library", "Playlists", "Search", "Files", "History", "Extensions", "Diag",
    };
    int view_active[8] = {0};
    mzt_view cur_v = mzt_ui_get_view(ui);
    if ((int)cur_v >= 0 && (int)cur_v < 8) view_active[(int)cur_v] = 1;

    uint64_t nid = b->selected_node_id != 0ULL ? b->selected_node_id : 1ULL;
    gishur_box nb = {0};
    if (!mzt_ui_find_node_box(ui, nid, &nb)) {
        nid = 1ULL;
        (void)mzt_ui_find_node_box(ui, nid, &nb);
    }

    uint64_t chain[UMBER_STUDIO_MAX_CRUMBS];
    int nchain = mzt_ui_node_ancestry(ui, nid, chain, UMBER_STUDIO_MAX_CRUMBS);
    char crumb_bufs[UMBER_STUDIO_MAX_CRUMBS][64];
    const char *crumb_ptrs[UMBER_STUDIO_MAX_CRUMBS];
    b->crumb_count = nchain;
    for (int i = 0; i < nchain; ++i) {
        b->crumb_ids[i] = chain[i];
        (void)mzt_ui_node_label(chain[i], crumb_bufs[i], sizeof(crumb_bufs[i]));
        crumb_ptrs[i] = crumb_bufs[i];
    }
    b->tree_stamp++;
    umber_studio_set_selection_tree(b->studio, b->tree_stamp, nchain, crumb_ptrs, 0, NULL, NULL, NULL);

    const gishur_frame *gf = mzt_ui_gishur_frame(ui);
    int total_nodes = gf != NULL ? (int)gf->node_count : 0;
    char scope_buf[96];
    snprintf(scope_buf, sizeof(scope_buf), "%s · %s",
             mzt_view_label(cur_v), mzt_theme_label(mzt_ui_get_theme(ui)));
    umber_studio_set_scope(b->studio, scope_buf, "gishur nodes", total_nodes, 0, NULL, NULL, NULL);

    char nlabel[64] = "root";
    (void)mzt_ui_node_label(nid, nlabel, sizeof(nlabel));
    char summary[192];
    snprintf(summary, sizeof(summary),
             "Click any element in the Muzaiten canvas to inspect its gishur node bounds, ancestry breadcrumbs, and layout attributes.");

    umber_studio_item_desc items[2];
    memset(items, 0, sizeof(items));

    items[0].handle = H_ELEM_VIEW;
    items[0].label = "Active View";
    items[0].subtitle = "Switch live Muzaiten Classic workspace view";
    items[0].group = "Workspace";
    items[0].value = mzt_view_name(cur_v);
    items[0].summary = "Changes the live gishur workspace tree immediately.";
    items[0].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[0].choice_count = 8;
    items[0].choice_values = VIEW_VALS;
    items[0].choice_labels = VIEW_LABELS;
    items[0].choice_active = view_active;

    items[1].handle = H_ELEM_NOTICE;
    items[1].label = nlabel;
    items[1].subtitle = "Selected gishur layout node";
    items[1].group = "Selection";
    items[1].value = "gishur";
    items[1].summary = summary;
    items[1].disabled_reason = summary;
    items[1].widget_kind = UMBER_STUDIO_W_NOTICE;

    (void)umber_studio_set_items(b->studio, items, 2);

    const char *keys[9] = {"id", "label", "x", "y", "w", "h", "view", "theme", "preset"};
    char vals_buf[9][64];
    const char *vals[9];
    snprintf(vals_buf[0], sizeof(vals_buf[0]), "%llu", (unsigned long long)nid);
    snprintf(vals_buf[1], sizeof(vals_buf[1]), "%s", nlabel);
    snprintf(vals_buf[2], sizeof(vals_buf[2]), "%.1f px", (double)nb.x);
    snprintf(vals_buf[3], sizeof(vals_buf[3]), "%.1f px", (double)nb.y);
    snprintf(vals_buf[4], sizeof(vals_buf[4]), "%.1f px", (double)nb.width);
    snprintf(vals_buf[5], sizeof(vals_buf[5]), "%.1f px", (double)nb.height);
    snprintf(vals_buf[6], sizeof(vals_buf[6]), "%s", mzt_view_label(cur_v));
    snprintf(vals_buf[7], sizeof(vals_buf[7]), "%s", mzt_theme_label(mzt_ui_get_theme(ui)));
    const mzt_layout_config *lay = mzt_ui_get_layout(ui);
    snprintf(vals_buf[8], sizeof(vals_buf[8]), "%s", lay != NULL ? mzt_preset_label(lay->preset) : "Classic");
    for (int i = 0; i < 9; ++i) vals[i] = vals_buf[i];
    umber_studio_set_box_attrs(b->studio, 9, keys, vals);
}

static void sync_tab_theme(mzt_studio_bridge *b, const mzt_ui *ui) {
    umber_studio_set_selection_tree(b->studio, b->tree_stamp, 0, NULL, 0, NULL, NULL, NULL);
    umber_studio_set_scope(b->studio, "", "", 0, 0, NULL, NULL, NULL);
    umber_studio_set_box_attrs(b->studio, 0, NULL, NULL);

    static const char *const THEME_VALS[3] = {"system", "light", "dark"};
    static const char *const THEME_LABELS[3] = {"System", "Light", "Dark"};
    int theme_active[3] = {
        mzt_ui_get_theme(ui) == MZT_THEME_SYSTEM ? 1 : 0,
        mzt_ui_get_theme(ui) == MZT_THEME_LIGHT ? 1 : 0,
        mzt_ui_get_theme(ui) == MZT_THEME_DARK ? 1 : 0,
    };

    const mzt_layout_config *lay = mzt_ui_get_layout(ui);
    char hex_bufs[MZT_TCOL_COUNT][16];
    uint32_t cols[MZT_TCOL_COUNT];
    for (int i = 0; i < (int)MZT_TCOL_COUNT; ++i) {
        cols[i] = mzt_ui_get_theme_color(ui, (mzt_theme_color_slot)i);
        umber_studio_format_hex_rgba(cols[i], 0, hex_bufs[i], sizeof(hex_bufs[i]));
    }

    umber_studio_item_desc items[7];
    memset(items, 0, sizeof(items));

    items[0].handle = H_THEME_MODE;
    items[0].label = "Color Theme";
    items[0].subtitle = "Qt Adwaita Light / KvLibadwaitaDark base palette";
    items[0].group = "Appearance";
    items[0].value = mzt_theme_name(mzt_ui_get_theme(ui));
    items[0].summary = "Switches Muzaiten Classic between exact sampled Adwaita Light and Dark themes.";
    items[0].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[0].choice_count = 3;
    items[0].choice_values = THEME_VALS;
    items[0].choice_labels = THEME_LABELS;
    items[0].choice_active = theme_active;

    static const struct {
        uint64_t handle;
        mzt_theme_color_slot slot;
        const char *label;
        const char *subtitle;
        const char *group;
    } cspecs[5] = {
        {H_THEME_ACCENT,    MZT_TCOL_ACCENT,          "Accent Colour",   "Primary Adwaita accent (#3584e4)",        "Palette"},
        {H_THEME_CHROME,    MZT_TCOL_WINDOW_BASE,     "Chrome Surface",  "Menu, player, navigation & sidebar fill", "Palette"},
        {H_THEME_SURFACE,   MZT_TCOL_SURFACE_CONTENT, "Content Surface", "Track table & list viewport background",  "Palette"},
        {H_THEME_SELECTION, MZT_TCOL_ROW_SELECTED,    "Selection Tint",  "Selected track row & album tile highlight", "Palette"},
        {H_THEME_SEEK,      MZT_TCOL_SEEK_FILL,       "Seek Fill",       "Playback timeline progress bar fill",     "Palette"},
    };

    for (int i = 0; i < 5; ++i) {
        int idx = i + 1;
        items[idx].handle = cspecs[i].handle;
        items[idx].label = cspecs[i].label;
        items[idx].subtitle = cspecs[i].subtitle;
        items[idx].group = cspecs[i].group;
        items[idx].value = hex_bufs[cspecs[i].slot];
        items[idx].summary = "Live HSVA preview and tweak for Muzaiten Classic theme token. Reset restores base palette.";
        items[idx].widget_kind = UMBER_STUDIO_W_COLOUR;
        items[idx].has_resolved_colour = 1;
        items[idx].resolved_colour = cols[cspecs[i].slot];
        if (mzt_ui_has_theme_color_override(ui, cspecs[i].slot)) {
            items[idx].flags |= UMBER_STUDIO_ITEM_MODIFIED;
        }
        if (b->colour_bypassed[cspecs[i].slot]) {
            items[idx].flags |= UMBER_STUDIO_ITEM_BYPASSED;
        }
    }

    items[6].handle = H_THEME_STATUS_BAR;
    items[6].label = "Status Bar";
    items[6].subtitle = "Show bottom runtime/backend status strip";
    items[6].group = "Chrome";
    items[6].value = (lay != NULL && lay->show_status_bar) ? "true" : "false";
    items[6].summary = "Toggles the 24 px bottom status strip showing connection, track counts, and backend.";
    items[6].widget_kind = UMBER_STUDIO_W_TOGGLE;

    (void)umber_studio_set_items(b->studio, items, 7);
}

static void sync_tab_layout(mzt_studio_bridge *b, const mzt_ui *ui) {
    umber_studio_set_selection_tree(b->studio, b->tree_stamp, 0, NULL, 0, NULL, NULL, NULL);
    umber_studio_set_scope(b->studio, "", "", 0, 0, NULL, NULL, NULL);
    umber_studio_set_box_attrs(b->studio, 0, NULL, NULL);

    const mzt_layout_config *lay = mzt_ui_get_layout(ui);
    if (lay == NULL) return;

    static const char *const PRESET_VALS[3] = {"classic", "queue-focus", "compact"};
    static const char *const PRESET_LABELS[3] = {"Classic", "Queue Focus", "Compact"};
    int preset_active[3] = {
        lay->preset == MZT_PRESET_CLASSIC ? 1 : 0,
        lay->preset == MZT_PRESET_QUEUE_FOCUS ? 1 : 0,
        lay->preset == MZT_PRESET_COMPACT ? 1 : 0,
    };

    char artist_w_buf[24];
    char right_w_buf[24];
    snprintf(artist_w_buf, sizeof(artist_w_buf), "%d", (int)lroundf(lay->artist_sidebar_width));
    snprintf(right_w_buf, sizeof(right_w_buf), "%d", (int)lroundf(lay->right_sidebar_width));

    umber_studio_item_desc items[12];
    memset(items, 0, sizeof(items));

    items[0].handle = H_LAY_PRESET;
    items[0].label = "Layout Preset";
    items[0].subtitle = "Declarative workspace configuration";
    items[0].group = "Preset";
    items[0].value = mzt_preset_name(lay->preset);
    items[0].summary = "Applies Classic 3-pane, Queue Focus, or Compact layout preset immediately.";
    items[0].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[0].choice_count = 3;
    items[0].choice_values = PRESET_VALS;
    items[0].choice_labels = PRESET_LABELS;
    items[0].choice_active = preset_active;

    items[1].handle = H_LAY_ARTIST_W;
    items[1].label = "Artist Sidebar Width";
    items[1].subtitle = "Left Artist/Album facet column width (px)";
    items[1].group = "Sizing";
    items[1].value = artist_w_buf;
    items[1].summary = "Drag live at 60 fps or click readout to type an exact pixel width.";
    items[1].widget_kind = UMBER_STUDIO_W_SLIDER;
    items[1].slider_format = UMBER_STUDIO_FMT_INT;
    items[1].min_val = 160.0f;
    items[1].max_val = 320.0f;
    items[1].step = 2.0f;
    items[1].default_val = 198.0f;
    if (fabsf(lay->artist_sidebar_width - 198.0f) > 0.5f) {
        items[1].flags |= UMBER_STUDIO_ITEM_MODIFIED;
    }

    items[2].handle = H_LAY_RIGHT_W;
    items[2].label = "Right Sidebar Width";
    items[2].subtitle = "Right Queue / Track Info / Cover Art width (px)";
    items[2].group = "Sizing";
    items[2].value = right_w_buf;
    items[2].summary = "Adjusts the right sidebar width live; Save persists to layout JSON.";
    items[2].widget_kind = UMBER_STUDIO_W_SLIDER;
    items[2].slider_format = UMBER_STUDIO_FMT_INT;
    items[2].min_val = 220.0f;
    items[2].max_val = 420.0f;
    items[2].step = 2.0f;
    items[2].default_val = 294.0f;
    if (fabsf(lay->right_sidebar_width - 294.0f) > 0.5f) {
        items[2].flags |= UMBER_STUDIO_ITEM_MODIFIED;
    }

    const struct {
        uint64_t handle;
        const char *label;
        const char *subtitle;
        const char *group;
        bool val;
    } tspecs[9] = {
        {H_LAY_MENU_BAR,   "Menu Bar",          "Top 10-menu application strip",       "Panes",   lay->show_menu_bar},
        {H_LAY_NAV_BAR,    "Navigation Bar",    "Workspace view tab strip",            "Panes",   lay->show_nav_bar},
        {H_LAY_ARTIST_SB,  "Artist Sidebar",    "Left library artist facet list",      "Panes",   lay->show_artist_sidebar},
        {H_LAY_ALBUM_GRID, "Album Grid",        "Center album cover art grid",         "Panes",   lay->show_album_grid},
        {H_LAY_RIGHT_SB,   "Right Sidebar",     "Right queue, metadata & album art",   "Panes",   lay->show_right_sidebar},
        {H_LAY_STATUS_BAR, "Status Bar",        "Bottom status & backend telemetry",   "Panes",   lay->show_status_bar},
        {H_LAY_PB_BOTTOM,  "Player Bar Bottom", "Dock transport bar at window bottom", "Panes",   lay->player_bar_bottom},
        {H_LAY_COL_ALBUM,  "Album Column",      "Show Album column in track tables",   "Columns", lay->col_album},
        {H_LAY_COL_RATING, "Rating Column",     "Show 5-star half-step Rating column", "Columns", lay->col_rating},
    };

    for (int i = 0; i < 9; ++i) {
        int idx = 3 + i;
        items[idx].handle = tspecs[i].handle;
        items[idx].label = tspecs[i].label;
        items[idx].subtitle = tspecs[i].subtitle;
        items[idx].group = tspecs[i].group;
        items[idx].value = tspecs[i].val ? "true" : "false";
        items[idx].summary = "Live declarative mzt_layout_config toggle. Use Save to persist JSON.";
        items[idx].widget_kind = UMBER_STUDIO_W_TOGGLE;
    }

    (void)umber_studio_set_items(b->studio, items, 12);
}

static void sync_tab_inspector(mzt_studio_bridge *b, const mzt_renderer *rnd) {
    umber_studio_set_selection_tree(b->studio, b->tree_stamp, 0, NULL, 0, NULL, NULL, NULL);
    umber_studio_set_scope(b->studio, "", "", 0, 0, NULL, NULL, NULL);

    uint32_t parts = umber_studio_inspector_parts(b->studio);
    umber_inspector_heat hm = umber_studio_inspector_heat_mode(b->studio);
    b->inspector_parts = parts;
    b->inspector_heat = hm;

    static const char *const GLASS_VALS[3] = {"full", "reduced", "fallback"};
    static const char *const GLASS_LABELS[3] = {"Full", "Reduced", "Fallback"};
    int glass_active[3] = {
        b->glass_tier == UMBER_GLASS_FULL ? 1 : 0,
        b->glass_tier == UMBER_GLASS_REDUCED ? 1 : 0,
        b->glass_tier == UMBER_GLASS_FALLBACK ? 1 : 0,
    };

    static const char *const HEAT_VALS[2] = {"cpu", "gpu"};
    static const char *const HEAT_LABELS[2] = {"CPU", "GPU"};
    int heat_active[2] = {
        hm == UMBER_HEAT_CPU ? 1 : 0,
        hm == UMBER_HEAT_GPU ? 1 : 0,
    };

    const char *glass_str = (b->glass_tier == UMBER_GLASS_FALLBACK) ? "fallback"
                          : (b->glass_tier == UMBER_GLASS_REDUCED ? "reduced" : "full");

    umber_studio_item_desc items[9];
    memset(items, 0, sizeof(items));

    items[0].handle = H_INSP_CAPTURE;
    items[0].label = "Capture .umbf";
    items[0].subtitle = "Self-contained Umber UMBF v4 frame + fonts + images";
    items[0].group = "Capture";
    items[0].value = "v4";
    items[0].summary = "Writes the active frame, semantic gishur element names, and resident icon/cover textures to a standalone .umbf archive for offline autopsy.";
    items[0].disabled_reason = "Snapshot the current Muzaiten frame as a self-contained UMBF v4 capture for autopsy inspection.";
    items[0].notice_action_label = "Capture .umbf";
    items[0].notice_action_value = "capture_umbf";
    items[0].widget_kind = UMBER_STUDIO_W_NOTICE;

    items[1].handle = H_INSP_GLASS;
    items[1].label = "Glass Quality Tier";
    items[1].subtitle = "Umber backdrop refraction / blur tier";
    items[1].group = "Renderer";
    items[1].value = glass_str;
    items[1].summary = "Controls umber_glass_mode() and Studio live-glass bypass telemetry.";
    items[1].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[1].choice_count = 3;
    items[1].choice_values = GLASS_VALS;
    items[1].choice_labels = GLASS_LABELS;
    items[1].choice_active = glass_active;

    items[2].handle = H_INSP_HEAT_METRIC;
    items[2].label = "Heat Metric";
    items[2].subtitle = "Element heatmap attribution domain";
    items[2].group = "Inspector";
    items[2].value = hm == UMBER_HEAT_GPU ? "gpu" : "cpu";
    items[2].summary = "Switches umber_inspector heatmap between per-element CPU and GPU timings.";
    items[2].widget_kind = UMBER_STUDIO_W_CHOICE;
    items[2].choice_count = 2;
    items[2].choice_values = HEAT_VALS;
    items[2].choice_labels = HEAT_LABELS;
    items[2].choice_active = heat_active;

    items[3].handle = H_INSP_OKLCH_BOXES;
    items[3].label = "OKLCH Layout Boxes";
    items[3].subtitle = "Persistent 72-hue graph-colored gishur boxes (Ctrl+B)";
    items[3].group = "Overlays";
    items[3].value = b->boxes_on ? "true" : "false";
    items[3].widget_kind = UMBER_STUDIO_W_TOGGLE;

    const struct {
        uint64_t handle;
        const char *label;
        const char *subtitle;
        uint32_t bit;
    } layers[5] = {
        {H_INSP_BOXES,  "Inspector: Boxes",  "Umber element bounding boxes",    UMBER_INSPECT_BOXES},
        {H_INSP_HEAT,   "Inspector: Heat",   "Per-element CPU/GPU cost tint",   UMBER_INSPECT_HEAT},
        {H_INSP_LENSES, "Inspector: Lenses", "Glass backdrop & fallback audit", UMBER_INSPECT_LENSES},
        {H_INSP_TOTALS, "Inspector: Totals", "Frame draws, batches & timings",  UMBER_INSPECT_TOTALS},
        {H_INSP_EVENTS, "Inspector: Events", "Recovery & overflow indicators",  UMBER_INSPECT_EVENTS},
    };
    for (int i = 0; i < 5; ++i) {
        int idx = 4 + i;
        items[idx].handle = layers[i].handle;
        items[idx].label = layers[i].label;
        items[idx].subtitle = layers[i].subtitle;
        items[idx].group = "Overlays";
        items[idx].value = (parts & layers[i].bit) != 0U ? "true" : "false";
        items[idx].widget_kind = UMBER_STUDIO_W_TOGGLE;
    }

    (void)umber_studio_set_items(b->studio, items, 9);

    const mzt_render_timings *tm = rnd != NULL ? mzt_renderer_timings(rnd) : NULL;
    const char *keys[5] = {"backend", "frames", "last_draw", "glass_tier", "status"};
    char vals_buf[5][168];
    const char *vals[5];
    snprintf(vals_buf[0], sizeof(vals_buf[0]), "%s", rnd != NULL ? mzt_renderer_badge(rnd) : "CPU");
    snprintf(vals_buf[1], sizeof(vals_buf[1]), "%llu (vk %llu / cpu %llu)",
             tm != NULL ? (unsigned long long)tm->frames_presented : 0ULL,
             tm != NULL ? (unsigned long long)tm->vk_frames : 0ULL,
             tm != NULL ? (unsigned long long)tm->cpu_frames : 0ULL);
    snprintf(vals_buf[2], sizeof(vals_buf[2]), "%.2f ms", tm != NULL ? tm->last_draw_ms : 0.0);
    snprintf(vals_buf[3], sizeof(vals_buf[3]), "%s%s", glass_str,
             umber_studio_live_glass_bypassed(b->studio) ? " [live-bypass]" : "");
    snprintf(vals_buf[4], sizeof(vals_buf[4]), "%s",
             b->diagnostic[0] != '\0' ? b->diagnostic : "ready");
    for (int i = 0; i < 5; ++i) vals[i] = vals_buf[i];
    umber_studio_set_box_attrs(b->studio, 5, keys, vals);
}

void mzt_studio_bridge_sync(mzt_studio_bridge *b, const mzt_ui *ui, const mzt_renderer *rnd,
                            int win_w, int win_h) {
    if (b == NULL || b->studio == NULL || ui == NULL) return;
    if (!b->has_baseline) {
        capture_snapshot(ui, &b->baseline);
        b->has_baseline = true;
    }

    float sx = 1.0f, sy = 1.0f;
    if (rnd != NULL) {
        mzt_renderer_scale(rnd, &sx, &sy);
    }
    b->scale_x = sx;
    b->scale_y = sy;

    umber_studio_layout lay;
    mzt_studio_bridge_compute_layout(b, win_w, win_h, &lay);

    char elem_label[64] = "root";
    (void)mzt_ui_node_label(b->selected_node_id != 0ULL ? b->selected_node_id : 1ULL,
                            elem_label, sizeof(elem_label));

    int in_win_panel = b->popout_open ? 0 : 1;
    umber_studio_set_frame(b->studio,
                           b->active ? 1 : 0,
                           in_win_panel,
                           lay.is_framed,
                           lay.canvas_rect,
                           lay.panel_rect,
                           b->frame_id,
                           b->dock,
                           b->dirty_count,
                           b->comparing ? 1 : 0,
                           b->info_open ? 1 : 0,
                           0,
                           b->popout_open ? 1 : 0,
                           b->active_tab,
                           elem_label,
                           b->diagnostic);
    umber_studio_set_toggles(b->studio, b->boxes_on ? 1 : 0, b->help_open ? 1 : 0);
    umber_studio_set_clock_and_density(b->studio, (uint64_t)mzt_now_ms(), sy);
    umber_studio_set_surface_scale(b->studio, 0, sx, sy);

    if (b->active) {
        int tidx = tab_index_from_id(b->active_tab);
        if (tidx == 0) {
            sync_tab_element(b, ui);
        } else if (tidx == 1) {
            sync_tab_theme(b, ui);
        } else if (tidx == 2) {
            sync_tab_layout(b, ui);
        } else {
            sync_tab_inspector(b, rnd);
        }
        umber_studio_set_selected(b->studio, b->tab_selected[tidx]);
        sync_layout_boxes(b, ui, win_w, win_h);
    }

    if (b->pins != NULL &&
        (umber_studio_pins_armed(b->pins) != 0 || umber_studio_pins_open_index(b->pins) >= 0)) {
        b->pins_visible = true;
    }

    if (pins_effective_visible(b)) {
        int cw = (int)lroundf(lay.canvas_rect.w > 1.0f ? lay.canvas_rect.w : (float)win_w);
        int ch = (int)lroundf(lay.canvas_rect.h > 1.0f ? lay.canvas_rect.h : (float)win_h);
        mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    }
}

/* ==================== Action Queue Drain ==================== */

static bool parse_bool_val(const char *val) {
    return val != NULL &&
           (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcmp(val, "on") == 0);
}

static mzt_theme_color_slot theme_slot_for_handle(uint64_t handle) {
    switch (handle) {
    case H_THEME_ACCENT:    return MZT_TCOL_ACCENT;
    case H_THEME_CHROME:    return MZT_TCOL_WINDOW_BASE;
    case H_THEME_SURFACE:   return MZT_TCOL_SURFACE_CONTENT;
    case H_THEME_SELECTION: return MZT_TCOL_ROW_SELECTED;
    case H_THEME_SEEK:      return MZT_TCOL_SEEK_FILL;
    default:                return MZT_TCOL_COUNT;
    }
}

static void capture_studio_umbf(mzt_studio_bridge *b, const mzt_ui *ui,
                                mzt_renderer *rnd, const umber_frame *frame) {
    if (b == NULL || rnd == NULL || frame == NULL || frame->commands == NULL || frame->count == 0U) {
        if (b != NULL) snprintf(b->diagnostic, sizeof(b->diagnostic), "UMBF capture unavailable (no frame)");
        return;
    }
    char path[PATH_MAX];
    b->umbf_capture_seq++;
    mzt_paths_studio_capture_file(&b->paths, b->umbf_capture_seq, path, sizeof(path));
    char why[160] = "";
    if (mzt_renderer_save_umbf(rnd, frame, ui, path, why, sizeof(why))) {
        snprintf(b->diagnostic, sizeof(b->diagnostic), "Captured studio-capture-%03u.umbf", b->umbf_capture_seq);
    } else {
        snprintf(b->diagnostic, sizeof(b->diagnostic), "UMBF failed: %.120s", why);
    }
}

bool mzt_studio_bridge_apply_actions(mzt_studio_bridge *b, mzt_ui *ui, mzt_renderer *rnd,
                                     const umber_frame *last_frame, int win_w, int win_h) {
    if (b == NULL || b->studio == NULL || ui == NULL) return false;
    bool changed = false;
    umber_studio_action act;

    while (umber_studio_poll_action(b->studio, &act) != UMBER_STUDIO_ACT_NONE) {
        changed = true;
        switch (act.kind) {
        case UMBER_STUDIO_ACT_SELECT_TAB:
            mzt_studio_bridge_set_tab(b, act.val[0] != '\0' ? act.val : act.sec);
            break;
        case UMBER_STUDIO_ACT_SELECT_ITEM: {
            int tidx = tab_index_from_id(b->active_tab);
            b->tab_selected[tidx] = act.item;
            break;
        }
        case UMBER_STUDIO_ACT_SET_FRAME:
            mzt_studio_bridge_set_frame_preset(b, act.val);
            b->last_boxes_seq = 0ULL;
            break;
        case UMBER_STUDIO_ACT_SET_DOCK:
            if (strcmp(act.val, "float") == 0) {
                b->dock = UMBER_STUDIO_DOCK_FLOAT;
                b->float_x = (float)strtod(act.sec, NULL);
                b->float_y = (float)strtod(act.name, NULL);
            } else if (strcmp(act.val, "left") == 0) {
                b->dock = UMBER_STUDIO_DOCK_LEFT;
            } else {
                b->dock = UMBER_STUDIO_DOCK_RIGHT;
            }
            break;
        case UMBER_STUDIO_ACT_TOGGLE_POPOUT:
            if (b->popout_open || act.flag == 0) {
                umber_studio_sdl_popout_close(&b->popout);
                b->popout_open = false;
            } else {
                if (umber_studio_sdl_popout_open(&b->popout, "Umber Studio - Muzaiten Classic", 420, 860)) {
                    b->popout_open = true;
                } else {
                    snprintf(b->diagnostic, sizeof(b->diagnostic), "Pop-out unavailable in offscreen driver");
                }
            }
            break;
        case UMBER_STUDIO_ACT_TOGGLE_BOXES:
            b->boxes_on = act.flag != 0;
            break;
        case UMBER_STUDIO_ACT_TOGGLE_HELP:
            b->help_open = act.flag != 0;
            break;
        case UMBER_STUDIO_ACT_TOGGLE_INFO:
            b->info_open = act.flag != 0;
            break;
        case UMBER_STUDIO_ACT_INSPECTOR_TOGGLE:
            b->inspector_parts = umber_studio_inspector_parts(b->studio);
            if (rnd != NULL) mzt_renderer_sync_studio_recording(rnd);
            break;
        case UMBER_STUDIO_ACT_INSPECTOR_HEAT:
            b->inspector_heat = (act.flag == (int)UMBER_HEAT_GPU) ? UMBER_HEAT_GPU : UMBER_HEAT_CPU;
            umber_studio_inspector_show(b->studio, b->inspector_parts, b->inspector_heat);
            break;
        case UMBER_STUDIO_ACT_CAPTURE_UMBF:
            capture_studio_umbf(b, ui, rnd, last_frame);
            break;
        case UMBER_STUDIO_ACT_NOTICE_ACTION:
            if (strcmp(act.val, "capture_umbf") == 0) {
                capture_studio_umbf(b, ui, rnd, last_frame);
            }
            break;
        case UMBER_STUDIO_ACT_SELECT_NODE:
            if (strcmp(act.sec, "crumb") == 0 && act.item == b->tree_stamp &&
                act.flag >= 0 && act.flag < b->crumb_count) {
                mzt_studio_bridge_select_node(b, ui, b->crumb_ids[act.flag], true);
            }
            break;
        case UMBER_STUDIO_ACT_COMPARE:
            if (act.flag != 0 && !b->comparing) {
                capture_snapshot(ui, &b->compare_saved);
                b->has_compare_saved = true;
                b->comparing = true;
                if (b->has_baseline) {
                    restore_snapshot(ui, &b->baseline);
                }
                mzt_ui_set_theme_compare_base(ui, true);
            } else if (act.flag == 0 && b->comparing) {
                b->comparing = false;
                mzt_ui_set_theme_compare_base(ui, false);
                if (b->has_compare_saved) {
                    restore_snapshot(ui, &b->compare_saved);
                }
            }
            break;
        case UMBER_STUDIO_ACT_UNDO:
            if (b->undo_count > 0) {
                b->undo_count--;
                restore_snapshot(ui, &b->undo_ring[b->undo_count]);
                if (b->dirty_count > 0) b->dirty_count--;
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Undid last edit");
            }
            break;
        case UMBER_STUDIO_ACT_SAVE: {
            char err[160] = "";
            bool ok = false;
            if (strcmp(b->active_tab, "theme") == 0) {
                ok = mzt_ui_save_skin_to_config(ui, err, sizeof(err));
                if (ok) {
                    snprintf(b->diagnostic, sizeof(b->diagnostic), "Saved skin to config");
                }
            } else {
                ok = mzt_ui_save_layout_to_config(ui, err, sizeof(err));
                if (ok) {
                    snprintf(b->diagnostic, sizeof(b->diagnostic), "Saved layout to config");
                }
            }
            if (ok) {
                capture_snapshot(ui, &b->baseline);
                b->has_baseline = true;
                b->dirty_count = 0;
            } else {
                snprintf(b->diagnostic, sizeof(b->diagnostic), "Save failed: %.120s", err);
            }
            break;
        }
        case UMBER_STUDIO_ACT_TOGGLE_BYPASS: {
            mzt_theme_color_slot slot = theme_slot_for_handle(act.item);
            if (slot < MZT_TCOL_COUNT) {
                if (!b->colour_bypassed[slot]) {
                    if (mzt_ui_has_theme_color_override(ui, slot)) {
                        b->colour_bypass_saved[slot] = mzt_ui_get_theme_color(ui, slot);
                        b->colour_bypassed[slot] = true;
                        mzt_ui_set_theme_color_override(ui, slot, false, 0U);
                    }
                } else {
                    b->colour_bypassed[slot] = false;
                    mzt_ui_set_theme_color_override(ui, slot, true, b->colour_bypass_saved[slot]);
                }
            }
            break;
        }
        case UMBER_STUDIO_ACT_RESET_ITEM: {
            mzt_theme_color_slot slot = theme_slot_for_handle(act.item);
            if (slot < MZT_TCOL_COUNT) {
                push_undo(b, ui);
                b->colour_bypassed[slot] = false;
                mzt_ui_set_theme_color_override(ui, slot, false, 0U);
                b->dirty_count++;
            } else if (act.item == H_LAY_ARTIST_W || act.item == H_LAY_RIGHT_W) {
                push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                if (act.item == H_LAY_ARTIST_W) cfg.artist_sidebar_width = 198.0f;
                else cfg.right_sidebar_width = 294.0f;
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
            } else if (act.item == H_LAY_PRESET) {
                push_undo(b, ui);
                mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, false);
                b->dirty_count++;
            } else if (act.item == H_THEME_MODE) {
                push_undo(b, ui);
                mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
                b->dirty_count++;
            }
            break;
        }
        case UMBER_STUDIO_ACT_SNAP: {
            if (act.item == H_LAY_ARTIST_W || act.item == H_LAY_RIGHT_W) {
                push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                float lo = act.item == H_LAY_ARTIST_W ? 160.0f : 220.0f;
                float def = act.item == H_LAY_ARTIST_W ? 198.0f : 294.0f;
                float hi = act.item == H_LAY_ARTIST_W ? 320.0f : 420.0f;
                float v = strcmp(act.val, "min") == 0 ? lo : (strcmp(act.val, "max") == 0 ? hi : def);
                if (act.item == H_LAY_ARTIST_W) cfg.artist_sidebar_width = v;
                else cfg.right_sidebar_width = v;
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
                char vbuf[24];
                snprintf(vbuf, sizeof(vbuf), "%d", (int)lroundf(v));
                (void)umber_studio_patch_value(b->studio, act.item, vbuf, b->dirty_count,
                                               fabsf(v - def) > 0.5f ? 1 : 0, 0);
            }
            break;
        }
        case UMBER_STUDIO_ACT_SET_VALUE:
        case UMBER_STUDIO_ACT_SET_PART: {
            mzt_theme_color_slot slot = theme_slot_for_handle(act.item);
            if (slot < MZT_TCOL_COUNT) {
                uint32_t rgba = 0U;
                int has_a = 0;
                if (umber_studio_parse_hex_rgba(act.val, &rgba, &has_a)) {
                    if (!umber_studio_value_gesture(b->studio)) push_undo(b, ui);
                    b->colour_bypassed[slot] = false;
                    mzt_ui_set_theme_color_override(ui, slot, true, rgba);
                    b->dirty_count++;
                    (void)umber_studio_patch_value(b->studio, act.item, act.val, b->dirty_count, 1, 0);
                }
                break;
            }
            if (act.item == H_ELEM_VIEW) {
                mzt_view v = MZT_VIEW_LIBRARY;
                if (mzt_view_from_name(act.val, &v)) {
                    mzt_ui_set_view(ui, v);
                    b->last_boxes_seq = 0ULL;
                }
            } else if (act.item == H_THEME_MODE) {
                mzt_theme_id tid = MZT_THEME_LIGHT;
                if (mzt_theme_from_name(act.val, &tid)) {
                    push_undo(b, ui);
                    mzt_ui_set_theme(ui, tid);
                    b->dirty_count++;
                }
            } else if (act.item == H_LAY_PRESET) {
                mzt_preset pr = MZT_PRESET_CLASSIC;
                if (mzt_preset_from_name(act.val, &pr)) {
                    push_undo(b, ui);
                    mzt_ui_apply_preset(ui, pr, false);
                    b->dirty_count++;
                    b->last_boxes_seq = 0ULL;
                }
            } else if (act.item == H_LAY_ARTIST_W || act.item == H_LAY_RIGHT_W) {
                float lo = act.item == H_LAY_ARTIST_W ? 160.0f : 220.0f;
                float def = act.item == H_LAY_ARTIST_W ? 198.0f : 294.0f;
                float hi = act.item == H_LAY_ARTIST_W ? 320.0f : 420.0f;
                float raw = (float)strtod(act.val, NULL);
                float v = raw;
                if (v < lo) {
                    v = lo;
                    umber_studio_set_clamp_notice(b->studio, "Clamped to minimum width");
                } else if (v > hi) {
                    v = hi;
                    umber_studio_set_clamp_notice(b->studio, "Clamped to maximum width");
                } else {
                    umber_studio_set_clamp_notice(b->studio, "");
                }
                if (!umber_studio_value_gesture(b->studio)) push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                if (act.item == H_LAY_ARTIST_W) cfg.artist_sidebar_width = v;
                else cfg.right_sidebar_width = v;
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
                char vbuf[24];
                snprintf(vbuf, sizeof(vbuf), "%d", (int)lroundf(v));
                (void)umber_studio_patch_value(b->studio, act.item, vbuf, b->dirty_count,
                                               fabsf(v - def) > 0.5f ? 1 : 0, 0);
            } else if (act.item >= H_LAY_MENU_BAR && act.item <= H_LAY_COL_RATING) {
                push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                bool on = parse_bool_val(act.val);
                switch (act.item) {
                case H_LAY_MENU_BAR:   cfg.show_menu_bar = on; break;
                case H_LAY_NAV_BAR:    cfg.show_nav_bar = on; break;
                case H_LAY_ARTIST_SB:  cfg.show_artist_sidebar = on; break;
                case H_LAY_ALBUM_GRID: cfg.show_album_grid = on; break;
                case H_LAY_RIGHT_SB:   cfg.show_right_sidebar = on; break;
                case H_LAY_STATUS_BAR: cfg.show_status_bar = on; break;
                case H_LAY_PB_BOTTOM:  cfg.player_bar_bottom = on; break;
                case H_LAY_COL_ALBUM:  cfg.col_album = on; mzt_layout_sync_table_from_legacy_cols(&cfg); break;
                case H_LAY_COL_RATING: cfg.col_rating = on; mzt_layout_sync_table_from_legacy_cols(&cfg); break;
                default: break;
                }
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
                b->last_boxes_seq = 0ULL;
            } else if (act.item == H_THEME_STATUS_BAR) {
                push_undo(b, ui);
                mzt_layout_config cfg = *mzt_ui_get_layout(ui);
                cfg.show_status_bar = parse_bool_val(act.val);
                mzt_ui_set_layout(ui, &cfg, false);
                b->dirty_count++;
            } else if (act.item == H_INSP_GLASS) {
                umber_glass tier = UMBER_GLASS_FULL;
                bool fb = false;
                if (strcmp(act.val, "reduced") == 0) tier = UMBER_GLASS_REDUCED;
                else if (strcmp(act.val, "fallback") == 0) { tier = UMBER_GLASS_FALLBACK; fb = true; }
                mzt_studio_bridge_set_glass_tier(b, rnd, tier, fb);
            } else if (act.item == H_INSP_HEAT_METRIC) {
                b->inspector_heat = strcmp(act.val, "gpu") == 0 ? UMBER_HEAT_GPU : UMBER_HEAT_CPU;
                umber_studio_inspector_show(b->studio, b->inspector_parts, b->inspector_heat);
            } else if (act.item == H_INSP_OKLCH_BOXES) {
                b->boxes_on = parse_bool_val(act.val);
            } else if (act.item >= H_INSP_BOXES && act.item <= H_INSP_EVENTS) {
                uint32_t bit = 0U;
                switch (act.item) {
                case H_INSP_BOXES:  bit = UMBER_INSPECT_BOXES; break;
                case H_INSP_HEAT:   bit = UMBER_INSPECT_HEAT; break;
                case H_INSP_LENSES: bit = UMBER_INSPECT_LENSES; break;
                case H_INSP_TOTALS: bit = UMBER_INSPECT_TOTALS; break;
                case H_INSP_EVENTS: bit = UMBER_INSPECT_EVENTS; break;
                default: break;
                }
                if (parse_bool_val(act.val)) b->inspector_parts |= bit;
                else b->inspector_parts &= ~bit;
                umber_studio_inspector_show(b->studio, b->inspector_parts, b->inspector_heat);
                if (rnd != NULL) mzt_renderer_sync_studio_recording(rnd);
            }
            break;
        }
        default:
            break;
        }
    }

    if (changed) {
        mzt_studio_bridge_sync(b, ui, rnd, win_w, win_h);
        if (b->popout_open) {
            umber_studio_sdl_popout_draw(&b->popout, b->studio, NULL);
        }
    }
    return changed;
}

/* ==================== Spatial Pins Adapter ==================== */

bool mzt_studio_bridge_load_pins(mzt_studio_bridge *b, const char *path, char *err, size_t err_cap) {
    if (b == NULL || b->pins == NULL) return false;
    const char *src = (path != NULL && path[0] != '\0') ? path : b->pins_json_path;
    if (src == NULL || src[0] == '\0') return false;
    if (path != NULL && path[0] != '\0') {
        snprintf(b->pins_json_path, sizeof(b->pins_json_path), "%s", path);
    }
    return umber_studio_pins_load_json(b->pins, src, err, err_cap) != 0;
}

bool mzt_studio_bridge_save_pins(mzt_studio_bridge *b, const char *path, char *err, size_t err_cap) {
    if (b == NULL || b->pins == NULL) return false;
    const char *dst = (path != NULL && path[0] != '\0') ? path : b->pins_json_path;
    if (dst == NULL || dst[0] == '\0') return false;
    mkdir_parent(dst);
    int ok = umber_studio_pins_save_json(b->pins, dst, UMBER_STUDIO_PINS_FMT_UMBER, err, err_cap);
    if (ok != 0) b->pins_dirty_save = false;
    return ok != 0;
}

const char *mzt_studio_bridge_pins_path(const mzt_studio_bridge *b) {
    return b != NULL ? b->pins_json_path : "";
}

int mzt_studio_bridge_drop_pin_at(mzt_studio_bridge *b, const mzt_ui *ui, float cx, float cy, int cw, int ch) {
    if (b == NULL || b->pins == NULL || ui == NULL) return -1;
    uint64_t nid = 0ULL;
    gishur_rect nr = {0};
    if (!mzt_ui_hit_test_node(ui, cx, cy, &nid, &nr)) {
        nid = 1ULL;
        nr = (gishur_rect){0.0f, 0.0f, (float)cw, (float)ch};
    }

    float u = nr.width > 0.5f ? (cx - nr.x) / nr.width : 0.5f;
    float v = nr.height > 0.5f ? (cy - nr.y) / nr.height : 0.5f;
    if (u < 0.0f) u = 0.0f;
    if (u > 1.0f) u = 1.0f;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;

    int next_num = 1;
    int cnt = umber_studio_pins_count(b->pins);
    for (int i = 0; i < cnt; ++i) {
        const umber_studio_pin *ep = umber_studio_pins_get(b->pins, i);
        if (ep != NULL && ep->number >= next_num) next_num = ep->number + 1;
    }

    umber_studio_pin desc;
    memset(&desc, 0, sizeof(desc));
    desc.number = next_num;
    snprintf(desc.view, sizeof(desc.view), "%s", mzt_view_name(mzt_ui_get_view(ui)));
    snprintf(desc.theme, sizeof(desc.theme), "%s", mzt_theme_name(mzt_ui_get_theme(ui)));
    desc.node_id = nid;
    (void)mzt_ui_node_label(nid, desc.node_label, sizeof(desc.node_label));
    desc.u = u;
    desc.v = v;
    desc.shot_w = cw;
    desc.shot_h = ch;
    derive_pin_shot_paths(b, desc.number, desc.shot_png, desc.shot_umbf);

    int idx = umber_studio_pins_add(b->pins, &desc);
    if (idx >= 0) {
        umber_rect nb = umber_snap_rect(nr.x, nr.y, nr.width, nr.height, 1.0f, 1.0f);
        umber_rect vclip = {0.0f, 0.0f, (float)cw, (float)ch};
        (void)umber_studio_pins_set_resolved(b->pins, idx, 1,
                                             floorf(nb.x + u * nb.w + 0.5f),
                                             floorf(nb.y + v * nb.h + 0.5f),
                                             nb, vclip);
        b->pins_visible = true;
        b->pins_dirty_save = true;
    }
    return idx;
}

void mzt_studio_bridge_resolve_pins(mzt_studio_bridge *b, const mzt_ui *ui, int cw, int ch) {
    if (b == NULL || b->pins == NULL || ui == NULL) return;
    int n = umber_studio_pins_count(b->pins);
    if (n <= 0) return;

    const char *cur_view = mzt_view_name(mzt_ui_get_view(ui));
    umber_rect vclip = {0.0f, 0.0f, (float)(cw > 1 ? cw : 1), (float)(ch > 1 ? ch : 1)};
    for (int i = 0; i < n; ++i) {
        const umber_studio_pin *pin = umber_studio_pins_get(b->pins, i);
        if (pin == NULL) continue;
        if (pin->view[0] != '\0' && strcmp(pin->view, cur_view) != 0) {
            (void)umber_studio_pins_set_resolved(b->pins, i, 0, 0.0f, 0.0f, (umber_rect){0}, (umber_rect){0});
            continue;
        }
        gishur_box gb = {0};
        if (!mzt_ui_find_node_box(ui, pin->node_id, &gb)) {
            (void)umber_studio_pins_set_resolved(b->pins, i, 0, 0.0f, 0.0f, (umber_rect){0}, (umber_rect){0});
            continue;
        }
        umber_rect sr = umber_snap_rect(gb.x, gb.y, gb.width, gb.height, 1.0f, 1.0f);
        float rx = floorf(sr.x + pin->u * sr.w + 0.5f);
        float ry = floorf(sr.y + pin->v * sr.h + 0.5f);
        (void)umber_studio_pins_set_resolved(b->pins, i, 1, rx, ry, sr, vclip);
    }
}

static void reanchor_moved_pin(mzt_studio_bridge *b, const mzt_ui *ui, int idx, int cw, int ch) {
    const umber_studio_pin *oldp = umber_studio_pins_get(b->pins, idx);
    if (oldp == NULL) return;
    float cx = oldp->resolved_x;
    float cy = oldp->resolved_y;
    uint64_t nid = 0ULL;
    gishur_rect nr = {0};
    if (!mzt_ui_hit_test_node(ui, cx, cy, &nid, &nr)) {
        nid = 1ULL;
        nr = (gishur_rect){0.0f, 0.0f, (float)cw, (float)ch};
    }
    if (nid == oldp->node_id) {
        b->pins_dirty_save = true;
        (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
        return;
    }

    umber_studio_pin copy = *oldp;
    int was_open = umber_studio_pins_open_index(b->pins);
    copy.node_id = nid;
    (void)mzt_ui_node_label(nid, copy.node_label, sizeof(copy.node_label));
    copy.u = nr.width > 0.5f ? (cx - nr.x) / nr.width : 0.5f;
    copy.v = nr.height > 0.5f ? (cy - nr.y) / nr.height : 0.5f;
    if (copy.u < 0.0f) copy.u = 0.0f;
    if (copy.u > 1.0f) copy.u = 1.0f;
    if (copy.v < 0.0f) copy.v = 0.0f;
    if (copy.v > 1.0f) copy.v = 1.0f;

    (void)umber_studio_pins_remove(b->pins, idx);
    int nidx = umber_studio_pins_add(b->pins, &copy);
    if (nidx >= 0) {
        umber_studio_pins_complete_shot(b->pins, nidx, copy.shot_png, copy.shot_umbf, copy.shot_w, copy.shot_h);
        if (was_open != idx) {
            int restored = was_open > idx ? was_open - 1 : was_open;
            (void)umber_studio_pins_set_open(b->pins, restored);
        }
    }
    mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    b->pins_dirty_save = true;
    (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
}

bool mzt_studio_bridge_process_pending_shot(mzt_studio_bridge *b, const mzt_ui *ui,
                                            mzt_renderer *rnd, const umber_frame *frame) {
    if (b == NULL || b->pins == NULL || rnd == NULL || frame == NULL) return false;
    int pending = umber_studio_pins_pending_shot(b->pins);
    if (pending < 0 || pending >= umber_studio_pins_count(b->pins)) return false;

    const umber_studio_pin *pin = umber_studio_pins_get(b->pins, pending);
    if (pin == NULL) return false;

    char png_path[UMBER_STUDIO_PIN_PATH_MAX];
    char umbf_path[UMBER_STUDIO_PIN_PATH_MAX];
    if (pin->shot_png[0] != '\0' && pin->shot_umbf[0] != '\0') {
        snprintf(png_path, sizeof(png_path), "%s", pin->shot_png);
        snprintf(umbf_path, sizeof(umbf_path), "%s", pin->shot_umbf);
    } else {
        derive_pin_shot_paths(b, pin->number, png_path, umbf_path);
    }

    bool ok = false;
    if (mzt_renderer_draw_clean(rnd, frame, true)) {
        ok = mzt_renderer_save_image(rnd, png_path, NULL, 0U) &&
             mzt_renderer_save_umbf(rnd, frame, ui, umbf_path, NULL, 0U);
    }
    umber_studio_pins_complete_shot(b->pins, pending, png_path, umbf_path, b->last_win_w, b->last_win_h);
    (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
    return ok;
}

/* ==================== Interactive Selection & Events ==================== */

void mzt_studio_bridge_select_node(mzt_studio_bridge *b, const mzt_ui *ui, uint64_t node_id, bool flash) {
    if (b == NULL || b->studio == NULL || ui == NULL || node_id == 0ULL) return;
    b->selected_node_id = node_id;
    gishur_box gb = {0};
    if (flash && mzt_ui_find_node_box(ui, node_id, &gb)) {
        umber_rect fr = {gb.x, gb.y, gb.width, gb.height};
        char lbl[64] = "";
        (void)mzt_ui_node_label(node_id, lbl, sizeof(lbl));
        umber_studio_flash_boxes(b->studio, &fr, 1, lbl, 0, (uint64_t)mzt_now_ms(), 750);
    }
}

static int sdl_mods_to_studio(SDL_Keymod mod) {
    return ((mod & SDL_KMOD_SHIFT) != 0 ? UMBER_STUDIO_MOD_SHIFT : 0) |
           ((mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0 ? UMBER_STUDIO_MOD_CTRL : 0) |
           ((mod & SDL_KMOD_ALT) != 0 ? UMBER_STUDIO_MOD_ALT : 0);
}

static void paste_clipboard_to_pin(mzt_studio_bridge *b) {
    if (b == NULL || b->pins == NULL || umber_studio_pins_open_index(b->pins) < 0) return;
    char *clip = SDL_GetClipboardText();
    if (clip == NULL) return;
    char clean[UMBER_STUDIO_PIN_TEXT_MAX];
    size_t out = 0U;
    for (size_t i = 0U; clip[i] != '\0' && out + 1U < sizeof(clean); ++i) {
        unsigned char c = (unsigned char)clip[i];
        if (c == '\r') {
            if (clip[i + 1U] == '\n') i++;
            clean[out++] = '\n';
        } else if (c >= 0x20U || c == '\n' || c == '\t') {
            clean[out++] = (char)c;
        }
    }
    clean[out] = '\0';
    SDL_free(clip);
    if (clean[0] != '\0' && umber_studio_pins_text_input(b->pins, clean) != UMBER_STUDIO_PIN_EV_NONE) {
        b->pins_dirty_save = true;
    }
}

static bool dispatch_pin_pointer(mzt_studio_bridge *b, const mzt_ui *ui, int ptr_kind,
                                 float mx, float my, float lx, float ly, int cw, int ch,
                                 SDL_Window *main_win) {
    int pin_idx = -1;
    int pev = umber_studio_pins_pointer(b->pins, b->studio, ptr_kind, mx, my, &pin_idx);
    if (pev == UMBER_STUDIO_PIN_EV_NONE) {
        return false;
    }
    if (pev == UMBER_STUDIO_PIN_EV_DROP_REQUEST) {
        int idx = mzt_studio_bridge_drop_pin_at(b, ui, lx, ly, cw, ch);
        if (idx >= 0 && main_win != NULL) SDL_StartTextInput(main_win);
    } else if (pev == UMBER_STUDIO_PIN_EV_REMOVED) {
        if (main_win != NULL) SDL_StopTextInput(main_win);
        (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
    } else if (pev == UMBER_STUDIO_PIN_EV_MOVED && pin_idx >= 0) {
        reanchor_moved_pin(b, ui, pin_idx, cw, ch);
    } else if (pev == UMBER_STUDIO_PIN_EV_OPENED) {
        b->pins_visible = true;
        if (main_win != NULL) SDL_StartTextInput(main_win);
    } else if (pev == UMBER_STUDIO_PIN_EV_CLOSED) {
        if (main_win != NULL) SDL_StopTextInput(main_win);
        if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
    }
    return true;
}

bool mzt_studio_bridge_handle_event(mzt_studio_bridge *b, mzt_ui *ui, mzt_renderer *rnd,
                                    const umber_frame *last_frame, const SDL_Event *ev,
                                    int win_w, int win_h, SDL_Window *main_win, bool *out_consumed) {
    if (out_consumed != NULL) *out_consumed = false;
    if (b == NULL || ev == NULL) return false;

    /* 1. Pop-out OS window receives its own SDL events first (Alt/Alt+Arrows pass through). */
    if (b->popout_open && umber_studio_sdl_popout_filter_event(&b->popout, b->studio, ev)) {
        if (out_consumed != NULL) *out_consumed = true;
        (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
        return true;
    }

    /* 2. Window focus loss / mouse leave always clears drags cleanly without stealing event. */
    if (ev->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        b->swallow_app_mouse_up = false;
        umber_studio_focus_lost(b->studio);
        umber_studio_pins_focus_lost(b->pins);
        return false;
    }
    if (ev->type == SDL_EVENT_WINDOW_MOUSE_LEAVE) {
        b->swallow_app_mouse_up = false;
        (void)umber_studio_pointer(b->studio, 0, UMBER_STUDIO_PTR_LEAVE, 0.0f, 0.0f, 0.0f);
        (void)umber_studio_pins_pointer(b->pins, b->studio, UMBER_STUDIO_PTR_LEAVE, 0.0f, 0.0f, NULL);
        return false;
    }

    /* 3. Global Studio & Pin visibility toggle hotkeys (F12 / F9). */
    if (ev->type == SDL_EVENT_KEY_DOWN) {
        if (ev->key.key == SDLK_F12) {
            mzt_studio_bridge_set_active(b, !b->active);
            if (rnd != NULL) mzt_renderer_sync_studio_recording(rnd);
            mzt_studio_bridge_sync(b, ui, rnd, win_w, win_h);
            if (out_consumed != NULL) *out_consumed = true;
            return true;
        }
        if (ev->key.key == SDLK_F9) {
            mzt_studio_bridge_toggle_pins(b, main_win);
            if (out_consumed != NULL) *out_consumed = true;
            return true;
        }
    } else if (ev->type == SDL_EVENT_KEY_UP) {
        if (ev->key.key == SDLK_F12 || ev->key.key == SDLK_F9) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
    }

    bool pins_vis = pins_effective_visible(b);
    bool pin_card_open = pins_vis && (umber_studio_pins_open_index(b->pins) >= 0);
    bool pins_armed = pins_vis && (umber_studio_pins_armed(b->pins) != 0);

    /* 4. Open Pin card keyboard / text / IME / paste swallow unconditionally. */
    if (pin_card_open) {
        if (ev->type == SDL_EVENT_TEXT_INPUT) {
            if (ev->text.text != NULL &&
                umber_studio_pins_text_input(b->pins, ev->text.text) != UMBER_STUDIO_PIN_EV_NONE) {
                b->pins_dirty_save = true;
            }
            if (out_consumed != NULL) *out_consumed = true;
            return true;
        }
        if (ev->type == SDL_EVENT_TEXT_EDITING) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
        if (ev->type == SDL_EVENT_KEY_DOWN) {
            bool redraw = false;
            bool ctrl = (ev->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
            if (ctrl && ev->key.key == SDLK_V) {
                paste_clipboard_to_pin(b);
                redraw = true;
            } else {
                int mods = sdl_mods_to_studio(ev->key.mod);
                int k = umber_studio_sdl_map_key(ev->key.key, ev->key.mod);
                if (k != UMBER_STUDIO_KEY_NONE) {
                    int pev = umber_studio_pins_key(b->pins, k, mods);
                    if (pev == UMBER_STUDIO_PIN_EV_SAVED) {
                        (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
                        (void)umber_studio_pins_set_open(b->pins, -1);
                        if (main_win != NULL) SDL_StopTextInput(main_win);
                        redraw = true;
                    } else if (pev == UMBER_STUDIO_PIN_EV_CLOSED) {
                        if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
                        if (main_win != NULL) SDL_StopTextInput(main_win);
                        redraw = true;
                    } else if (pev == UMBER_STUDIO_PIN_EV_CONSUMED) {
                        b->pins_dirty_save = true;
                        redraw = true;
                    }
                }
            }
            if (out_consumed != NULL) *out_consumed = true;
            return redraw;
        }
        if (ev->type == SDL_EVENT_KEY_UP) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
    }

    /* 5. Armed pin placement mode: Escape cancels cleanly, all other keys swallowed. */
    if (pins_armed) {
        if (ev->type == SDL_EVENT_KEY_DOWN) {
            if (out_consumed != NULL) *out_consumed = true;
            if (ev->key.key == SDLK_ESCAPE) {
                close_pins_overlay(b, main_win);
                return true;
            }
            return false;
        }
        if (ev->type == SDL_EVENT_KEY_UP ||
            ev->type == SDL_EVENT_TEXT_INPUT ||
            ev->type == SDL_EVENT_TEXT_EDITING) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
    }

    /* 6. Studio keyboard / inline readout text input / help modal. */
    if (b->active) {
        bool st_text = (umber_studio_text_focused(b->studio) != 0);
        bool st_help = (umber_studio_help_open(b->studio) != 0);
        if (ev->type == SDL_EVENT_TEXT_INPUT) {
            if (st_text) {
                bool redraw = false;
                if (ev->text.text != NULL && umber_studio_text_input(b->studio, ev->text.text)) {
                    (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                    redraw = true;
                }
                if (out_consumed != NULL) *out_consumed = true;
                return redraw;
            }
            if (ev->text.text != NULL && strcmp(ev->text.text, "?") == 0 && !pins_armed) {
                if (umber_studio_text_input(b->studio, ev->text.text)) {
                    (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            }
            if (st_help) {
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            }
        }
        if (ev->type == SDL_EVENT_TEXT_EDITING && (st_text || st_help)) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
        if (ev->type == SDL_EVENT_KEY_DOWN) {
            int mods = sdl_mods_to_studio(ev->key.mod);
            int k = umber_studio_sdl_map_key(ev->key.key, ev->key.mod);
            if (st_text || st_help) {
                bool redraw = false;
                if (k != UMBER_STUDIO_KEY_NONE && umber_studio_key(b->studio, k, mods)) {
                    if (main_win != NULL && !umber_studio_text_focused(b->studio)) {
                        SDL_StopTextInput(main_win);
                    }
                    (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                    redraw = true;
                }
                if (out_consumed != NULL) *out_consumed = true;
                return redraw;
            }
            if (k != UMBER_STUDIO_KEY_NONE) {
                bool is_studio_shortcut =
                    (k == UMBER_STUDIO_KEY_HELP || k == UMBER_STUDIO_KEY_BOXES ||
                     k == UMBER_STUDIO_KEY_SAVE || k == UMBER_STUDIO_KEY_UNDO ||
                     k == UMBER_STUDIO_KEY_POPOUT || k == UMBER_STUDIO_KEY_ISOLATE);
                if (umber_studio_key_focused(b->studio) || is_studio_shortcut) {
                    if (umber_studio_key(b->studio, k, mods)) {
                        if (main_win != NULL && !umber_studio_text_focused(b->studio)) {
                            SDL_StopTextInput(main_win);
                        }
                        (void)mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
                        if (out_consumed != NULL) *out_consumed = true;
                        return true;
                    }
                }
            }
        }
        if (ev->type == SDL_EVENT_KEY_UP && (st_text || st_help)) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
    }

    /* 7. Pointer events: ALL buttons (left/right/middle), wheel, and motion. */
    bool is_mouse_ev = false;
    bool is_other_btn = false;
    int ptr_kind = 0;
    float mx = 0.0f, my = 0.0f, wheel_dy = 0.0f;
    if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        is_mouse_ev = true;
        mx = ev->button.x;
        my = ev->button.y;
        if (ev->button.button == SDL_BUTTON_LEFT) {
            ptr_kind = UMBER_STUDIO_PTR_DOWN;
        } else {
            is_other_btn = true;
        }
    } else if (ev->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        is_mouse_ev = true;
        mx = ev->button.x;
        my = ev->button.y;
        if (ev->button.button == SDL_BUTTON_LEFT) {
            if (b->swallow_app_mouse_up) {
                b->swallow_app_mouse_up = false;
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            }
            ptr_kind = UMBER_STUDIO_PTR_UP;
        } else {
            is_other_btn = true;
        }
    } else if (ev->type == SDL_EVENT_MOUSE_MOTION) {
        is_mouse_ev = true;
        ptr_kind = UMBER_STUDIO_PTR_MOVE;
        mx = ev->motion.x;
        my = ev->motion.y;
    } else if (ev->type == SDL_EVENT_MOUSE_WHEEL) {
        is_mouse_ev = true;
        ptr_kind = UMBER_STUDIO_PTR_WHEEL;
        mx = ev->wheel.mouse_x;
        my = ev->wheel.mouse_y;
        wheel_dy = -ev->wheel.y;
    }
    if (!is_mouse_ev) return false;

    umber_studio_layout lay;
    mzt_studio_bridge_compute_layout(b, win_w, win_h, &lay);
    int in_win_panel = (b->active && !b->popout_open) ? 1 : 0;
    float lx = mx, ly = my;
    int target = umber_studio_window_to_canvas(&lay, in_win_panel, mx, my, &lx, &ly);
    int cw = (int)lroundf(lay.canvas_rect.w > 1.0f ? lay.canvas_rect.w : (float)win_w);
    int ch = (int)lroundf(lay.canvas_rect.h > 1.0f ? lay.canvas_rect.h : (float)win_h);

    bool over_open_card = false;
    if (pin_card_open) {
        umber_studio_pin_card_view cv;
        if (umber_studio_pins_card_view(b->pins, &cv) &&
            umber_rect_contains_pixel(cv.card_box, mx, my)) {
            over_open_card = true;
        }
    }
    bool pin_dragging = pins_vis && (umber_studio_pins_dragging(b->pins) != 0);
    bool in_studio_panel = (in_win_panel != 0 && target == UMBER_STUDIO_TARGET_PANEL);

    /* 7a. Armed pin mode: swallow ALL mouse buttons, wheel, and motion outside Studio panel. */
    if (pins_armed) {
        if (!in_studio_panel || over_open_card || pin_dragging) {
            bool redraw = false;
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN || ptr_kind == UMBER_STUDIO_PTR_UP ||
                ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                redraw = dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win);
            }
            umber_studio_sdl_apply_cursor(&b->cursors,
                                          over_open_card ? UMBER_STUDIO_CURSOR_DEFAULT : UMBER_STUDIO_CURSOR_CROSSHAIR);
            if (out_consumed != NULL) *out_consumed = true;
            return redraw || (over_open_card && ptr_kind == UMBER_STUDIO_PTR_MOVE);
        }
    }

    /* 7b. Open pin card (when visible and not armed): swallow wheel, non-left buttons,
     * card interactions, and close cleanly on outside canvas click without leaking to app. */
    if (pin_card_open) {
        if (is_other_btn || ptr_kind == UMBER_STUDIO_PTR_WHEEL) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }
        if (over_open_card) {
            bool redraw = false;
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN || ptr_kind == UMBER_STUDIO_PTR_UP ||
                ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                redraw = dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win);
            }
            if (out_consumed != NULL) *out_consumed = true;
            return redraw || (ptr_kind == UMBER_STUDIO_PTR_MOVE);
        }
        if (!in_studio_panel || pin_dragging) {
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN || ptr_kind == UMBER_STUDIO_PTR_UP ||
                ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                if (dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win)) {
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            }
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN) {
                (void)umber_studio_pins_set_open(b->pins, -1);
                if (main_win != NULL) SDL_StopTextInput(main_win);
                if (b->pins_dirty_save) (void)mzt_studio_bridge_save_pins(b, NULL, NULL, 0U);
                b->swallow_app_mouse_up = true;
                if (out_consumed != NULL) *out_consumed = true;
                return true;
            }
        }
    }

    /* 7c. Visible pin badges & active badge drag (gated on pins_vis). */
    if (pins_vis && (pin_dragging || umber_studio_pins_count(b->pins) > 0)) {
        if (pin_dragging) {
            if (ptr_kind == UMBER_STUDIO_PTR_UP || ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                (void)dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win);
            }
            if (out_consumed != NULL) *out_consumed = true;
            return true;
        }
        if (!in_studio_panel) {
            if (ptr_kind == UMBER_STUDIO_PTR_DOWN || ptr_kind == UMBER_STUDIO_PTR_UP ||
                ptr_kind == UMBER_STUDIO_PTR_MOVE) {
                if (dispatch_pin_pointer(b, ui, ptr_kind, mx, my, lx, ly, cw, ch, main_win)) {
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            } else if (is_other_btn && umber_studio_pins_hit_test(b->pins, mx, my) >= 0) {
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            }
        }
    }

    /* 7d. Studio panel pointer routing (all buttons + wheel inside panel/help/drag swallowed). */
    if (b->active) {
        bool route_to_studio = umber_studio_dragging(b->studio) ||
                               umber_studio_help_open(b->studio) ||
                               in_studio_panel;
        if (route_to_studio) {
            if (is_other_btn) {
                if (out_consumed != NULL) *out_consumed = true;
                return false;
            }
            int hit_redraw = umber_studio_pointer(b->studio, 0, ptr_kind, mx, my, wheel_dy);
            umber_studio_sdl_apply_cursor(&b->cursors, umber_studio_cursor_hint(b->studio));
            if (main_win != NULL) {
                if (umber_studio_text_focused(b->studio)) SDL_StartTextInput(main_win);
                else if (ptr_kind == UMBER_STUDIO_PTR_DOWN) SDL_StopTextInput(main_win);
            }
            bool act_changed = mzt_studio_bridge_apply_actions(b, ui, rnd, last_frame, win_w, win_h);
            if (out_consumed != NULL) *out_consumed = true;
            return hit_redraw != 0 || act_changed;
        }

        if (target == UMBER_STUDIO_TARGET_WORKSPACE && ev->type != SDL_EVENT_MOUSE_MOTION) {
            if (out_consumed != NULL) *out_consumed = true;
            return false;
        }

        /* Interactive element picking in the app canvas while Studio is open. */
        if (ptr_kind == UMBER_STUDIO_PTR_DOWN && target == UMBER_STUDIO_TARGET_CANVAS && !pins_armed) {
            uint64_t nid = 0ULL;
            gishur_rect nr = {0};
            if (mzt_ui_hit_test_node(ui, lx, ly, &nid, &nr)) {
                mzt_studio_bridge_select_node(b, ui, nid, true);
                mzt_studio_bridge_sync(b, ui, rnd, win_w, win_h);
                if (b->popout_open) umber_studio_sdl_popout_draw(&b->popout, b->studio, NULL);
                /* On the Element tab, clicking inspects without accidentally mutating app state. */
                if (strcmp(b->active_tab, "element") == 0) {
                    if (out_consumed != NULL) *out_consumed = true;
                    return true;
                }
            }
        }
    }

    return false;
}

void mzt_studio_bridge_draw_popout(mzt_studio_bridge *b) {
    if (b == NULL || !b->popout_open || b->studio == NULL) return;
    (void)umber_studio_sdl_popout_draw(&b->popout, b->studio, NULL);
}

/* ==================== Vulkan Overlay Sink Canvas Adapter ==================== */

typedef struct vk_canvas_sink {
    umber_studio_ctx *st;
    umber_overlay_sink *sink;
    uint16_t clip;
} vk_canvas_sink;

static umber_command *vk_sink_cmd(vk_canvas_sink *s, uint16_t kind, float x, float y, float w, float h,
                                  float radius, uint32_t rgba) {
    if (w <= 0.0f || h <= 0.0f) return NULL;
    umber_command *c = umber_overlay_command(s->sink);
    if (c == NULL) return NULL;
    float max_r = 0.5f * fminf(w, h);
    float r = radius > max_r ? max_r : (radius > 0.0f ? radius : 0.0f);
    c->kind = kind;
    c->clip = s->clip;
    c->x = floorf(x + 0.5f);
    c->y = floorf(y + 0.5f);
    c->w = floorf(x + w + 0.5f) - c->x;
    c->h = floorf(y + h + 0.5f) - c->y;
    c->radii[0] = c->radii[1] = c->radii[2] = c->radii[3] = r;
    c->colour = rgba;
    c->plane = UINT16_MAX;
    c->reflect = UMBER_UNREFLECTED;
    return c;
}

static void vk_sink_clip(void *user, const int32_t *rect) {
    vk_canvas_sink *s = (vk_canvas_sink *)user;
    if (rect == NULL) {
        s->clip = 0U;
        return;
    }
    int32_t w = rect[2] > 0 ? rect[2] : 0;
    int32_t h = rect[3] > 0 ? rect[3] : 0;
    s->clip = umber_overlay_clip(s->sink, rect[0], rect[1], w, h);
}

static void vk_sink_fill(void *user, float x, float y, float w, float h, float radius, uint32_t rgba) {
    (void)vk_sink_cmd((vk_canvas_sink *)user, UMBER_FILL, x, y, w, h, radius, rgba);
}

static void vk_sink_border(void *user, float x, float y, float w, float h, float band, float radius, uint32_t rgba) {
    umber_command *c = vk_sink_cmd((vk_canvas_sink *)user, UMBER_BORDER, x, y, w, h, radius, rgba);
    if (c != NULL) c->p[0] = band;
}

static void vk_sink_shadow(void *user, float x, float y, float w, float h, float radius, float blur, uint32_t rgba) {
    umber_command *c = vk_sink_cmd((vk_canvas_sink *)user, UMBER_SHADOW, x, y, w, h, radius, rgba);
    if (c != NULL) c->p[0] = blur;
}

static void vk_sink_gradient(void *user, float x, float y, float w, float h, float radius,
                             uint32_t from, uint32_t to, float angle) {
    umber_command *c = vk_sink_cmd((vk_canvas_sink *)user, UMBER_GRADIENT, x, y, w, h, radius, from);
    if (c != NULL) {
        c->colour2 = to;
        c->p[0] = angle;
    }
}

static void vk_sink_text_impl(void *user, float x, float y, float h, float size, int weight,
                              uint32_t rgba, const char *utf8, uint32_t len, int is_mono) {
    vk_canvas_sink *s = (vk_canvas_sink *)user;
    if (utf8 == NULL || len == 0U || size <= 0.0f) return;
    const char *kept = umber_overlay_text(s->sink, utf8, len);
    if (kept == NULL) return;
    float snapped = ush_snap_font_px(size, 1.0f);
    float w = is_mono
        ? (float)count_utf8_codepoints(utf8, len) * umber_studio_mono_advance(s->st, (int)lroundf(snapped), weight)
        : umber_studio_measure_ui(s->st, (int)lroundf(snapped), weight, utf8, (int)len);
    umber_command *c = vk_sink_cmd(s, UMBER_TEXT, x, y, ceilf(w) + 4.0f, h, 0.0f, rgba);
    if (c == NULL) return;
    c->text = kept;
    c->length = len;
    c->ref = is_mono ? MZT_STUDIO_MONO_FAMILY : MZT_STUDIO_UI_FAMILY;
    c->p[0] = snapped;
    c->p[1] = (float)weight;
    c->p[2] = is_mono ? 1.0f : 0.0f;
}

static void vk_sink_text_ui(void *user, float x, float y, float h, float size, int weight,
                            uint32_t rgba, const char *utf8, uint32_t len) {
    vk_sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 0);
}

static void vk_sink_text_mono(void *user, float x, float y, float h, float size, int weight,
                              uint32_t rgba, const char *utf8, uint32_t len) {
    vk_sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 1);
}

static void vk_sink_image(void *user, float x, float y, float w, float h, uint32_t ref, uint32_t tint) {
    umber_command *c = vk_sink_cmd((vk_canvas_sink *)user, UMBER_IMAGE, x, y, w, h, 0.0f, tint);
    if (c != NULL) c->ref = ref;
}

static umber_studio_canvas_ops make_vk_sink_ops(vk_canvas_sink *state) {
    return (umber_studio_canvas_ops){
        .clip = vk_sink_clip,
        .fill = vk_sink_fill,
        .border = vk_sink_border,
        .shadow = vk_sink_shadow,
        .gradient = vk_sink_gradient,
        .text_ui = vk_sink_text_ui,
        .text_mono = vk_sink_text_mono,
        .image = vk_sink_image,
        .user = state,
    };
}

bool mzt_studio_bridge_has_overlay(const mzt_studio_bridge *b) {
    if (b == NULL) return false;
    if (b->active || mzt_studio_bridge_inspector_parts(b) != 0U) return true;
    if (!pins_effective_visible(b)) return false;
    return umber_studio_pins_armed(b->pins) != 0 ||
           umber_studio_pins_count(b->pins) > 0 ||
           umber_studio_pins_open_index(b->pins) >= 0;
}

void mzt_studio_bridge_draw_vk_overlay(mzt_studio_bridge *b, const mzt_ui *ui,
                                       const umber_overlay_view *view, umber_overlay_sink *sink) {
    if (b == NULL || view == NULL || sink == NULL) return;
    if (b->overlay_target != NULL && view->target != b->overlay_target) return;
    if (!mzt_studio_bridge_has_overlay(b)) return;

    bool pins_vis = pins_effective_visible(b);
    float sx = b->scale_x > 0.0f ? b->scale_x : 1.0f;
    float d = b->scale_y > 0.0f ? b->scale_y : 1.0f;
    int log_w = b->last_win_w > 0 ? b->last_win_w : (int)lroundf((float)view->width / sx);
    int log_h = b->last_win_h > 0 ? b->last_win_h : (int)lroundf((float)view->height / d);
    umber_rect canvas = mzt_studio_bridge_canvas_rect(b, log_w, log_h);
    if (ui != NULL && pins_vis) {
        int cw = (int)lroundf(canvas.w > 1.0f ? canvas.w : (float)log_w);
        int ch = (int)lroundf(canvas.h > 1.0f ? canvas.h : (float)log_h);
        mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    }

    vk_canvas_sink vk_state = {.st = b->studio, .sink = sink, .clip = 0U};
    umber_studio_canvas_ops ops = make_vk_sink_ops(&vk_state);

    /* Stage 1: Pin marks & edge tabs UNDER Studio panel. */
    if (pins_vis && umber_studio_pins_count(b->pins) > 0) {
        umber_studio_pins_draw_marks(b->pins, b->studio, &ops, canvas, view->width, view->height, d);
    }

    /* Stage 2: Studio workspace + embedded Inspector (or standalone Inspector if Studio closed). */
    umber_studio_set_clock_and_density(b->studio, (uint64_t)mzt_now_ms(), d);
    if (b->active) {
        umber_studio_draw_overlay(b->studio, view, sink);
    } else if (mzt_studio_bridge_inspector_parts(b) != 0U) {
        umber_inspector *ins = umber_studio_inspector_get(b->studio);
        if (ins != NULL) {
            umber_inspector_style(ins, MZT_STUDIO_INSPECTOR_FAMILY, d);
            umber_inspector_draw(ins, view, sink);
        }
    }

    /* Stage 3: Open pin note card (re-drawing open badge over shadow & under card) + armed banner OVER panel. */
    if (pins_vis && (umber_studio_pins_open_index(b->pins) >= 0 || umber_studio_pins_armed(b->pins))) {
        umber_studio_pins_draw_card(b->pins, b->studio, &ops, canvas, view->width, view->height, d);
    }
}

/* ==================== CPU Fallback Command-Buffer Canvas Adapter ==================== */

typedef struct cpu_canvas_sink {
    umber_studio_ctx *st;
    umber_command **cmds;
    uint32_t *cmd_count;
    uint32_t *cmd_cap;
    int32_t **clips;
    uint32_t *clip_count;
    uint32_t *clip_cap;
    char **text;
    size_t *text_used;
    size_t *text_cap;
    /* Track command indices that hold text offsets into *text for post-realloc fixup. */
    uint32_t *txt_cmd_indices;
    size_t *txt_offsets;
    uint32_t txt_fixup_count;
    uint32_t txt_fixup_cap;
    uint16_t cur_clip;
    bool oom;
} cpu_canvas_sink;

static umber_command *cpu_sink_alloc_cmd(cpu_canvas_sink *s, uint16_t kind, float x, float y, float w, float h,
                                         float radius, uint32_t rgba) {
    if (s->oom || w <= 0.0f || h <= 0.0f) return NULL;
    if (*s->cmd_count >= *s->cmd_cap) {
        uint32_t ncap = (*s->cmd_cap == 0U) ? 512U : (*s->cmd_cap * 2U);
        umber_command *nc = (umber_command *)realloc(*s->cmds, (size_t)ncap * sizeof(*nc));
        if (nc == NULL) { s->oom = true; return NULL; }
        *s->cmds = nc;
        *s->cmd_cap = ncap;
    }
    umber_command *c = &(*s->cmds)[(*s->cmd_count)++];
    memset(c, 0, sizeof(*c));
    float max_r = 0.5f * fminf(w, h);
    float r = radius > max_r ? max_r : (radius > 0.0f ? radius : 0.0f);
    c->kind = kind;
    c->clip = s->cur_clip;
    c->x = floorf(x + 0.5f);
    c->y = floorf(y + 0.5f);
    c->w = floorf(x + w + 0.5f) - c->x;
    c->h = floorf(y + h + 0.5f) - c->y;
    c->radii[0] = c->radii[1] = c->radii[2] = c->radii[3] = r;
    c->colour = rgba;
    c->plane = UINT16_MAX;
    c->reflect = UMBER_UNREFLECTED;
    return c;
}

static void cpu_sink_clip(void *user, const int32_t *rect) {
    cpu_canvas_sink *s = (cpu_canvas_sink *)user;
    if (s->oom) return;
    if (rect == NULL) {
        s->cur_clip = 0U;
        return;
    }
    if (*s->clip_count >= *s->clip_cap) {
        uint32_t ncap = (*s->clip_cap == 0U) ? 64U : (*s->clip_cap * 2U);
        if (ncap > 65534U) ncap = 65534U;
        if (*s->clip_count >= ncap) return;
        int32_t *nb = (int32_t *)realloc(*s->clips, (size_t)ncap * 4U * sizeof(int32_t));
        if (nb == NULL) { s->oom = true; return; }
        *s->clips = nb;
        *s->clip_cap = ncap;
    }
    uint32_t idx = (*s->clip_count)++;
    (*s->clips)[idx * 4U + 0U] = rect[0];
    (*s->clips)[idx * 4U + 1U] = rect[1];
    (*s->clips)[idx * 4U + 2U] = rect[2] > 0 ? rect[2] : 0;
    (*s->clips)[idx * 4U + 3U] = rect[3] > 0 ? rect[3] : 0;
    s->cur_clip = (uint16_t)(idx + 1U);
}

static void cpu_sink_fill(void *user, float x, float y, float w, float h, float radius, uint32_t rgba) {
    (void)cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_FILL, x, y, w, h, radius, rgba);
}

static void cpu_sink_border(void *user, float x, float y, float w, float h, float band, float radius, uint32_t rgba) {
    umber_command *c = cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_BORDER, x, y, w, h, radius, rgba);
    if (c != NULL) c->p[0] = band;
}

static void cpu_sink_shadow(void *user, float x, float y, float w, float h, float radius, float blur, uint32_t rgba) {
    umber_command *c = cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_SHADOW, x, y, w, h, radius, rgba);
    if (c != NULL) c->p[0] = blur;
}

static void cpu_sink_gradient(void *user, float x, float y, float w, float h, float radius,
                              uint32_t from, uint32_t to, float angle) {
    umber_command *c = cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_GRADIENT, x, y, w, h, radius, from);
    if (c != NULL) {
        c->colour2 = to;
        c->p[0] = angle;
    }
}

static void cpu_sink_text_impl(void *user, float x, float y, float h, float size, int weight,
                               uint32_t rgba, const char *utf8, uint32_t len, int is_mono) {
    cpu_canvas_sink *s = (cpu_canvas_sink *)user;
    if (s->oom || utf8 == NULL || len == 0U || size <= 0.0f) return;

    if (*s->text_used + (size_t)len + 1U > *s->text_cap) {
        size_t ncap = (*s->text_cap == 0U) ? 16384U : (*s->text_cap * 2U);
        while (ncap < *s->text_used + (size_t)len + 1U) ncap *= 2U;
        char *nt = (char *)realloc(*s->text, ncap);
        if (nt == NULL) { s->oom = true; return; }
        *s->text = nt;
        *s->text_cap = ncap;
    }
    if (s->txt_fixup_count >= s->txt_fixup_cap) {
        uint32_t ncap = (s->txt_fixup_cap == 0U) ? 256U : (s->txt_fixup_cap * 2U);
        uint32_t *ni = (uint32_t *)realloc(s->txt_cmd_indices, (size_t)ncap * sizeof(*ni));
        size_t *no = (size_t *)realloc(s->txt_offsets, (size_t)ncap * sizeof(*no));
        if (ni == NULL || no == NULL) {
            if (ni != NULL) s->txt_cmd_indices = ni;
            if (no != NULL) s->txt_offsets = no;
            s->oom = true;
            return;
        }
        s->txt_cmd_indices = ni;
        s->txt_offsets = no;
        s->txt_fixup_cap = ncap;
    }

    size_t off = *s->text_used;
    memcpy(*s->text + off, utf8, (size_t)len);
    (*s->text)[off + (size_t)len] = '\0';
    *s->text_used += (size_t)len + 1U;

    float snapped = ush_snap_font_px(size, 1.0f);
    float w = is_mono
        ? (float)count_utf8_codepoints(utf8, len) * umber_studio_mono_advance(s->st, (int)lroundf(snapped), weight)
        : umber_studio_measure_ui(s->st, (int)lroundf(snapped), weight, utf8, (int)len);
    uint32_t cmd_idx = *s->cmd_count;
    umber_command *c = cpu_sink_alloc_cmd(s, UMBER_TEXT, x, y, ceilf(w) + 4.0f, h, 0.0f, rgba);
    if (c == NULL) return;
    c->length = len;
    c->ref = is_mono ? MZT_STUDIO_MONO_FAMILY : MZT_STUDIO_UI_FAMILY;
    c->p[0] = snapped;
    c->p[1] = (float)weight;
    c->p[2] = is_mono ? 1.0f : 0.0f;

    s->txt_cmd_indices[s->txt_fixup_count] = cmd_idx;
    s->txt_offsets[s->txt_fixup_count] = off;
    s->txt_fixup_count++;
}

static void cpu_sink_text_ui(void *user, float x, float y, float h, float size, int weight,
                             uint32_t rgba, const char *utf8, uint32_t len) {
    cpu_sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 0);
}

static void cpu_sink_text_mono(void *user, float x, float y, float h, float size, int weight,
                               uint32_t rgba, const char *utf8, uint32_t len) {
    cpu_sink_text_impl(user, x, y, h, size, weight, rgba, utf8, len, 1);
}

static void cpu_sink_image(void *user, float x, float y, float w, float h, uint32_t ref, uint32_t tint) {
    umber_command *c = cpu_sink_alloc_cmd((cpu_canvas_sink *)user, UMBER_IMAGE, x, y, w, h, 0.0f, tint);
    if (c != NULL) c->ref = ref;
}

bool mzt_studio_bridge_emit_cpu_overlay(mzt_studio_bridge *b, const mzt_ui *ui, int vw, int vh,
                                        umber_command **io_cmds, uint32_t *io_cmd_count, uint32_t *io_cmd_cap,
                                        int32_t **io_clips, uint32_t *io_clip_count, uint32_t *io_clip_cap,
                                        char **io_text, size_t *io_text_used, size_t *io_text_cap) {
    if (b == NULL || !mzt_studio_bridge_has_overlay(b)) return false;

    bool pins_vis = pins_effective_visible(b);
    float sx = b->scale_x > 0.0f ? b->scale_x : 1.0f;
    float d = b->scale_y > 0.0f ? b->scale_y : 1.0f;
    int log_w = b->last_win_w > 0 ? b->last_win_w : (int)lroundf((float)vw / sx);
    int log_h = b->last_win_h > 0 ? b->last_win_h : (int)lroundf((float)vh / d);
    umber_rect canvas = mzt_studio_bridge_canvas_rect(b, log_w, log_h);
    if (ui != NULL && pins_vis) {
        int cw = (int)lroundf(canvas.w > 1.0f ? canvas.w : (float)log_w);
        int ch = (int)lroundf(canvas.h > 1.0f ? canvas.h : (float)log_h);
        mzt_studio_bridge_resolve_pins(b, ui, cw, ch);
    }

    cpu_canvas_sink cs;
    memset(&cs, 0, sizeof(cs));
    cs.st = b->studio;
    cs.cmds = io_cmds;
    cs.cmd_count = io_cmd_count;
    cs.cmd_cap = io_cmd_cap;
    cs.clips = io_clips;
    cs.clip_count = io_clip_count;
    cs.clip_cap = io_clip_cap;
    cs.text = io_text;
    cs.text_used = io_text_used;
    cs.text_cap = io_text_cap;

    umber_studio_canvas_ops ops = {
        .clip = cpu_sink_clip,
        .fill = cpu_sink_fill,
        .border = cpu_sink_border,
        .shadow = cpu_sink_shadow,
        .gradient = cpu_sink_gradient,
        .text_ui = cpu_sink_text_ui,
        .text_mono = cpu_sink_text_mono,
        .image = cpu_sink_image,
        .user = &cs,
    };

    if (pins_vis && umber_studio_pins_count(b->pins) > 0) {
        umber_studio_pins_draw_marks(b->pins, b->studio, &ops, canvas, vw, vh, d);
    }
    if (b->active) {
        umber_studio_draw_canvas(b->studio, &ops, vw, vh, d, (uint64_t)mzt_now_ms());
    }
    if (pins_vis && (umber_studio_pins_open_index(b->pins) >= 0 || umber_studio_pins_armed(b->pins))) {
        umber_studio_pins_draw_card(b->pins, b->studio, &ops, canvas, vw, vh, d);
    }

    /* Resolve final text pointers after all text buffer reallocs have settled. */
    if (!cs.oom && *io_text != NULL && *io_cmds != NULL) {
        for (uint32_t i = 0U; i < cs.txt_fixup_count; ++i) {
            uint32_t idx = cs.txt_cmd_indices[i];
            if (idx < *io_cmd_count) {
                (*io_cmds)[idx].text = *io_text + cs.txt_offsets[i];
            }
        }
    }
    free(cs.txt_cmd_indices);
    free(cs.txt_offsets);
    return !cs.oom;
}

bool mzt_studio_bridge_verify_contract(const mzt_studio_bridge *b, char *err, size_t err_cap) {
    if (b == NULL || b->studio == NULL) {
        if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "NULL Studio bridge");
        return false;
    }
    return umber_studio_verify_contract(b->studio, UMBER_STUDIO_W_COUNT, MZT_WIDGET_NAMES,
                                        4, MZT_TAB_IDS, err, err_cap) != 0;
}

#else /* !MUZAITEN_UMBER_DEV_TOOLS */

typedef int mzt_studio_bridge_disabled_tu;

#endif /* MUZAITEN_UMBER_DEV_TOOLS */
