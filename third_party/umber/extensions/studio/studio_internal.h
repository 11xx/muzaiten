/* Shared private definitions for libumber_studio translation units; never installed publicly. */
#ifndef UMBER_STUDIO_INTERNAL_H
#define UMBER_STUDIO_INTERNAL_H

#include "studio.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    ST_UI_WIDTH_SLOTS = 512,
    ST_UI_WIDTH_TEXT = 96,
    ST_MONO_KNOWN = 32,
    ST_MAX_HITS = 2048,
    ST_EDIT_CAP = 128,
};

typedef enum st_hit_kind {
    ST_HIT_NONE = 0,
    ST_HIT_TAB = 1,
    ST_HIT_FRAME_PRESET = 2,
    ST_HIT_DOCK_BTN = 3,
    ST_HIT_POPOUT_BTN = 4,
    ST_HIT_SAVE_BTN = 5,
    ST_HIT_UNDO_BTN = 6,
    ST_HIT_RESET_ALL_BTN = 7,
    ST_HIT_COMPARE_BTN = 8,
    ST_HIT_BOXES_BTN = 9,
    ST_HIT_HELP_BTN = 10,
    ST_HIT_CAPTURE_BTN = 11,
    ST_HIT_INSPECT_PART = 12,
    ST_HIT_INSPECT_HEAT = 13,
    ST_HIT_INFO_BTN = 14,
    ST_HIT_BYPASS_BTN = 15,
    ST_HIT_RESET_ITEM_BTN = 16,
    ST_HIT_SNAP_BTN = 17,
    ST_HIT_SLIDER = 18,
    ST_HIT_TOGGLE = 19,
    ST_HIT_CHOICE = 20,
    ST_HIT_BITMASK = 21,
    ST_HIT_PICKER_SV = 22,
    ST_HIT_PICKER_HUE = 23,
    ST_HIT_PICKER_ALPHA = 24,
    ST_HIT_COLOUR_SLOT = 25,
    ST_HIT_COLOUR_ANGLE = 26,
    ST_HIT_COMPOUND_SLIDER = 27,
    ST_HIT_COMPOUND_SPLIT = 28,
    ST_HIT_READOUT_EDIT = 29,
    ST_HIT_NOTICE_ACTION = 30,
    ST_HIT_ITEM_ROW = 31,
    ST_HIT_CRUMB = 32,
    ST_HIT_PART_CHIP = 33,
    ST_HIT_SCOPE_CHOICE = 34,
    ST_HIT_MATERIAL_TOGGLE = 35,
    ST_HIT_MATERIAL_PICK = 36,
    ST_HIT_PANEL_DRAG = 37,
    ST_HIT_CONSUMERS_TOGGLE = 38,
    ST_HIT_HELP_CLOSE = 39,
} st_hit_kind;

typedef struct st_ui_width_entry {
    uint64_t hash;
    int size;
    int weight;
    uint16_t len;
    float width;
    char text[ST_UI_WIDTH_TEXT];
} st_ui_width_entry;

typedef struct st_mono_entry {
    int size;
    int weight;
    float advance;
} st_mono_entry;

typedef struct st_hit_region {
    int kind;
    umber_rect box;
    float track_x;
    float track_w;
    int index;
    uint64_t handle;
    float lo, hi, step;
    char arg[64];
    char arg2[64];
} st_hit_region;

typedef struct st_item_storage {
    uint64_t handle;
    char label[96];
    char subtitle[128];
    char group[64];
    char subgroup[64];
    char value[128];
    char badge[32];
    char summary[256];
    char consumers[256];
    char used_by[128];
    char disabled_reason[128];
    char clamp_reason[128];
    char notice_action_label[64];
    char notice_action_value[64];
    int widget_kind;
    int slider_format;
    uint32_t flags;
    float min_val, max_val, step, default_val;
    int choice_count;
    char choice_values[UMBER_STUDIO_MAX_CHOICES][48];
    char choice_labels[UMBER_STUDIO_MAX_CHOICES][48];
    int choice_active[UMBER_STUDIO_MAX_CHOICES];
    int colour_slot_count;
    char colour_slot_keys[UMBER_STUDIO_MAX_COLOUR_SLOTS][32];
    char colour_slot_labels[UMBER_STUDIO_MAX_COLOUR_SLOTS][32];
    uint32_t colour_slot_rgba[UMBER_STUDIO_MAX_COLOUR_SLOTS];
    int colour_slot_active;
    float colour_angle;
    int compound_count;
    char compound_keys[UMBER_STUDIO_MAX_COMPOUND_PARTS][32];
    char compound_labels[UMBER_STUDIO_MAX_COMPOUND_PARTS][48];
    float compound_min[UMBER_STUDIO_MAX_COMPOUND_PARTS];
    float compound_max[UMBER_STUDIO_MAX_COMPOUND_PARTS];
    float compound_step[UMBER_STUDIO_MAX_COMPOUND_PARTS];
    float compound_val[UMBER_STUDIO_MAX_COMPOUND_PARTS];
    int compound_fmt[UMBER_STUDIO_MAX_COMPOUND_PARTS];
    int compound_split;
    uint32_t compound_colour;
    int has_resolved_colour;
    uint32_t resolved_colour;
    int has_resolved_light;
    uint32_t resolved_light;
    int has_resolved_dark;
    uint32_t resolved_dark;
} st_item_storage;

struct umber_studio_ctx {
    umber_studio_config cfg;
    char title[64];
    umber_inspector *inspector;
    st_ui_width_entry ui_cache[ST_UI_WIDTH_SLOTS];
    st_mono_entry mono_cache[ST_MONO_KNOWN];
    int mono_count;

    int active;
    int in_window_panel;
    int framed;
    umber_rect canvas_rect;
    umber_rect panel_rect;
    char frame_id[32];
    int dock;
    int dirty_count;
    int comparing;
    int info_open;
    int expanded_consumers;
    int popout_open;
    char active_tab[32];
    char element_label[128];
    char diagnostic[256];
    char clamp_notice[160];
    int boxes_on;
    int help_open;

    umber_glass glass_tier;
    int glass_explicit_fallback;

    int has_diag;
    umber_record last_rec;
    umber_diagnostics last_diag;
    uint32_t last_overflow;
    uint64_t clock_ms;
    float density;

    float scale_x[2];
    float scale_y[2];

    int tab_count;
    char tab_ids[UMBER_STUDIO_MAX_TABS][32];
    char tab_labels[UMBER_STUDIO_MAX_TABS][32];

    int preset_count;
    char preset_ids[UMBER_STUDIO_MAX_PRESETS][32];
    char preset_labels[UMBER_STUDIO_MAX_PRESETS][32];
    float preset_w[UMBER_STUDIO_MAX_PRESETS];
    float preset_h[UMBER_STUDIO_MAX_PRESETS];

    st_item_storage *items;
    int item_count;
    int item_cap;
    uint64_t sel_handle;
    float list_scroll;
    float list_content_h;
    float list_view_h;
    umber_rect list_view_rect[2];

    uint64_t tree_stamp;
    int crumb_count;
    char crumb_labels[UMBER_STUDIO_MAX_CRUMBS][48];
    int part_count;
    char part_labels[UMBER_STUDIO_MAX_PARTS][48];
    int part_active[UMBER_STUDIO_MAX_PARTS];
    int part_painted[UMBER_STUDIO_MAX_PARTS];

    char scope_label[96];
    char visible_label[96];
    int visible_count;
    int scope_choice_count;
    char scope_values[UMBER_STUDIO_MAX_CHOICES][48];
    char scope_labels[UMBER_STUDIO_MAX_CHOICES][48];
    int scope_active[UMBER_STUDIO_MAX_CHOICES];

    int mat_available;
    int mat_open;
    char mat_current[64];
    int mat_count;
    uint64_t mat_handles[UMBER_STUDIO_MAX_MATERIALS];
    char mat_labels[UMBER_STUDIO_MAX_MATERIALS][64];
    int mat_active[UMBER_STUDIO_MAX_MATERIALS];

    int attr_count;
    char attr_keys[UMBER_STUDIO_MAX_ATTRS][48];
    char attr_vals[UMBER_STUDIO_MAX_ATTRS][96];

    umber_studio_layout_box *layout_boxes;
    int layout_box_count;
    int tree_step_count;
    umber_rect tree_step_boxes[UMBER_STUDIO_MAX_TREE_STEPS];
    int tree_step_toward[UMBER_STUDIO_MAX_TREE_STEPS];
    char tree_step_labels[UMBER_STUDIO_MAX_TREE_STEPS][32];
    int flash_count;
    umber_rect flash_rects[UMBER_STUDIO_MAX_FLASH_BOXES];
    char flash_label[96];
    int flash_is_reach;
    uint64_t flash_start_ms;
    uint64_t flash_until_ms;
    int ghost_count;
    umber_rect ghost_rects[UMBER_STUDIO_MAX_GHOSTS];
    float ghost_alpha[UMBER_STUDIO_MAX_GHOSTS];
    uint32_t ghost_rgba[UMBER_STUDIO_MAX_GHOSTS];
    char ghost_labels[UMBER_STUDIO_MAX_GHOSTS][32];

    float hsv_h, hsv_s, hsv_v, hsv_a;
    int hsv_has_alpha;
    uint64_t hsv_item;
    int hsv_slot;

    int editing_text;
    uint64_t edit_handle;
    char edit_part[64];
    char edit_buf[ST_EDIT_CAP];
    size_t edit_len;

    int dragging_kind;
    int dragging_surface;
    int dragging_index;
    uint64_t dragging_handle;
    umber_rect dragging_box;
    float dragging_track_x;
    float dragging_track_w;
    float dragging_lo, dragging_hi, dragging_step;
    char dragging_arg[64];
    float drag_anchor_x, drag_anchor_y;
    float drag_panel_x0, drag_panel_y0;
    char last_emitted[128];

    int hover_surface;
    float hover_x, hover_y;
    int hover_kind;
    int hover_index;
    char hover_arg[64];
    int cursor_hint;

    int has_card_metrics;
    umber_studio_card_metrics card_metrics;

    int active_clip_set;
    int32_t active_clip[4];
    int card_recording;

    st_hit_region hits[2][ST_MAX_HITS];
    int hit_count[2];

    umber_studio_action actions[UMBER_STUDIO_ACTION_QUEUE_CAP];
    int act_head;
    int act_tail;
};

static inline uint32_t st_rgba(unsigned r, unsigned g, unsigned b, unsigned a) {
    return (r & 0xffu) | ((g & 0xffu) << 8) | ((b & 0xffu) << 16) | ((a & 0xffu) << 24);
}

static inline float st_clampf(float lo, float hi, float v) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline void st_strlcpy(char *dst, const char *src, size_t cap) {
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Shared internal helpers across studio_core.c, studio_panel.c, and studio_input.c. */
st_item_storage *umber_studio_priv_find_item(umber_studio_ctx *st, uint64_t handle);
const st_item_storage *umber_studio_priv_find_item_const(const umber_studio_ctx *st, uint64_t handle);
void umber_studio_priv_sync_hsv(umber_studio_ctx *st, const st_item_storage *it);
float umber_studio_priv_parse_item_float(const st_item_storage *it);
void umber_studio_priv_format_slider_val(int fmt, float v, char *out, size_t cap);
void umber_studio_priv_set_clip(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, const int32_t *rect);
void umber_studio_priv_record_hit(umber_studio_ctx *st, int in_popout, int kind, umber_rect box, float track_x,
                                  float track_w, int index, uint64_t handle, float lo, float hi, float step,
                                  const char *arg, const char *arg2);
int umber_studio_priv_is_hovered(const umber_studio_ctx *st, int in_popout, int kind, int index, const char *arg);
void umber_studio_priv_draw_overlays(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, int width, int height,
                                     float density, uint64_t now_ms);
void umber_studio_priv_draw_help_modal(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, int width, int height,
                                       float density);
void umber_studio_priv_make_umber_sink_ops(umber_studio_ctx *st, umber_overlay_sink *sink,
                                           umber_studio_canvas_ops *out_ops, void *state_buf, size_t state_size);
size_t umber_studio_priv_utf8_decode_one(const char *s, size_t len, uint32_t *out_cp);

#endif
