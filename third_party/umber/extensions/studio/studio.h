/* App-agnostic proportional Studio workspace, schema-driven inspector, and overlay extension.
 * Built strictly against public umber.h, inspector.h, and autopsy.h with zero mutable globals. */
#ifndef UMBER_STUDIO_H
#define UMBER_STUDIO_H

#include "umber.h"

#if defined(__has_include)
#if __has_include("inspector.h")
#include "inspector.h"
#elif __has_include(<umber/inspector.h>)
#include <umber/inspector.h>
#else
#include "../inspector/inspector.h"
#endif
#if __has_include("autopsy.h")
#include "autopsy.h"
#elif __has_include(<umber/autopsy.h>)
#include <umber/autopsy.h>
#else
#include "../autopsy/autopsy.h"
#endif
#else
#include "inspector.h"
#include "autopsy.h"
#endif

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct umber_studio_ctx umber_studio_ctx;

enum {
    UMBER_STUDIO_ACTION_QUEUE_CAP = 64,
    UMBER_STUDIO_MAX_TABS = 16,
    UMBER_STUDIO_MAX_PRESETS = 12,
    UMBER_STUDIO_MAX_CHOICES = 12,
    UMBER_STUDIO_MAX_COMPOUND_PARTS = 6,
    UMBER_STUDIO_MAX_COLOUR_SLOTS = 4,
    UMBER_STUDIO_MAX_BOXES = 4096,
    UMBER_STUDIO_MAX_TREE_STEPS = 4,
    UMBER_STUDIO_MAX_FLASH_BOXES = 64,
    UMBER_STUDIO_MAX_GHOSTS = 32,
    UMBER_STUDIO_MAX_CRUMBS = 16,
    UMBER_STUDIO_MAX_PARTS = 24,
    UMBER_STUDIO_MAX_ATTRS = 64,
    UMBER_STUDIO_MAX_MATERIALS = 64,
    UMBER_STUDIO_MAX_ITEMS = 512,
};

typedef enum umber_studio_widget_kind {
    UMBER_STUDIO_W_SLIDER = 0,
    UMBER_STUDIO_W_TOGGLE = 1,
    UMBER_STUDIO_W_CHOICE = 2,
    UMBER_STUDIO_W_BITMASK = 3,
    UMBER_STUDIO_W_COLOUR = 4,
    UMBER_STUDIO_W_COMPOUND = 5,
    UMBER_STUDIO_W_TEXT = 6,
    UMBER_STUDIO_W_NOTICE = 7,
    UMBER_STUDIO_W_COUNT = 8,
} umber_studio_widget_kind;

typedef enum umber_studio_slider_format {
    UMBER_STUDIO_FMT_FLOAT = 0,
    UMBER_STUDIO_FMT_INT = 1,
    UMBER_STUDIO_FMT_FRACTION = 2,
    UMBER_STUDIO_FMT_HEX_BYTE = 3,
} umber_studio_slider_format;

typedef enum umber_studio_feature_flags {
    UMBER_STUDIO_FEAT_INSPECTOR = 1u << 0,
    UMBER_STUDIO_FEAT_PINS = 1u << 1,
    UMBER_STUDIO_FEAT_ISOLATE = 1u << 2,
    UMBER_STUDIO_FEAT_FRAMING = 1u << 3,
    UMBER_STUDIO_FEAT_CAPTURE = 1u << 4,
    UMBER_STUDIO_FEAT_ALL = 0x1fu,
    UMBER_STUDIO_FEAT_QUESTIONS = 1u << 5, /* optional question-pin/card overlay, off by default */
} umber_studio_feature_flags;

typedef enum umber_studio_item_flags {
    UMBER_STUDIO_ITEM_GLOBAL = 1u << 0,
    UMBER_STUDIO_ITEM_MODIFIED = 1u << 1,
    UMBER_STUDIO_ITEM_BYPASSED = 1u << 2,
    UMBER_STUDIO_ITEM_DISABLED = 1u << 3,
    UMBER_STUDIO_ITEM_HAS_ANGLE = 1u << 4,
    UMBER_STUDIO_ITEM_HAS_UNIFORM_SPLIT = 1u << 5,
    UMBER_STUDIO_ITEM_HAS_COLOUR_CHIP = 1u << 6,
    UMBER_STUDIO_ITEM_HAS_FALLBACK_SLIDER = 1u << 7,
} umber_studio_item_flags;

typedef enum umber_studio_dock {
    UMBER_STUDIO_DOCK_RIGHT = 0,
    UMBER_STUDIO_DOCK_LEFT = 1,
    UMBER_STUDIO_DOCK_FLOAT = 2,
} umber_studio_dock;

typedef enum umber_studio_pointer_target {
    UMBER_STUDIO_TARGET_WORKSPACE = 0,
    UMBER_STUDIO_TARGET_CANVAS = 1,
    UMBER_STUDIO_TARGET_PANEL = 2,
} umber_studio_pointer_target;

typedef enum umber_studio_pointer_kind {
    UMBER_STUDIO_PTR_DOWN = 1,
    UMBER_STUDIO_PTR_WHEEL = 2,
    UMBER_STUDIO_PTR_MOVE = 11,
    UMBER_STUDIO_PTR_LEAVE = 12,
    UMBER_STUDIO_PTR_UP = 14,
} umber_studio_pointer_kind;

typedef enum umber_studio_key_code {
    UMBER_STUDIO_KEY_NONE = 0,
    UMBER_STUDIO_KEY_ESCAPE = 1,
    UMBER_STUDIO_KEY_ENTER = 2,
    UMBER_STUDIO_KEY_BACKSPACE = 3,
    UMBER_STUDIO_KEY_DELETE = 4,
    UMBER_STUDIO_KEY_TAB = 5,
    UMBER_STUDIO_KEY_LEFT = 6,
    UMBER_STUDIO_KEY_RIGHT = 7,
    UMBER_STUDIO_KEY_UP = 8,
    UMBER_STUDIO_KEY_DOWN = 9,
    UMBER_STUDIO_KEY_HOME = 10,
    UMBER_STUDIO_KEY_END = 11,
    UMBER_STUDIO_KEY_SPACE = 12,
    UMBER_STUDIO_KEY_HELP = 13,
    UMBER_STUDIO_KEY_SAVE = 14,
    UMBER_STUDIO_KEY_UNDO = 15,
    UMBER_STUDIO_KEY_BOXES = 16,
    UMBER_STUDIO_KEY_POPOUT = 17,
    UMBER_STUDIO_KEY_ISOLATE = 18,
    UMBER_STUDIO_KEY_PINS = 19,
} umber_studio_key_code;

typedef enum umber_studio_key_mod {
    UMBER_STUDIO_MOD_SHIFT = 1,
    UMBER_STUDIO_MOD_CTRL = 2,
    UMBER_STUDIO_MOD_ALT = 4,
} umber_studio_key_mod;

typedef enum umber_studio_cursor {
    UMBER_STUDIO_CURSOR_DEFAULT = 0,
    UMBER_STUDIO_CURSOR_POINTER = 1,
    UMBER_STUDIO_CURSOR_TEXT = 2,
    UMBER_STUDIO_CURSOR_EW_RESIZE = 3,
    UMBER_STUDIO_CURSOR_CROSSHAIR = 4,
    UMBER_STUDIO_CURSOR_MOVE = 5,
} umber_studio_cursor;

typedef enum umber_studio_action_kind {
    UMBER_STUDIO_ACT_NONE = 0,
    UMBER_STUDIO_ACT_SET_VALUE = 1,
    UMBER_STUDIO_ACT_SET_PART = 2,
    UMBER_STUDIO_ACT_SNAP = 3,
    UMBER_STUDIO_ACT_TOGGLE_BYPASS = 4,
    UMBER_STUDIO_ACT_COMPARE = 5,
    UMBER_STUDIO_ACT_UNDO = 6,
    UMBER_STUDIO_ACT_RESET_ITEM = 7,
    UMBER_STUDIO_ACT_RESET_ALL = 8,
    UMBER_STUDIO_ACT_SAVE = 9,
    UMBER_STUDIO_ACT_SELECT_TAB = 10,
    UMBER_STUDIO_ACT_SELECT_ITEM = 11,
    UMBER_STUDIO_ACT_TOGGLE_INFO = 12,
    UMBER_STUDIO_ACT_SET_FRAME = 13,
    UMBER_STUDIO_ACT_SET_DOCK = 14,
    UMBER_STUDIO_ACT_TOGGLE_POPOUT = 15,
    UMBER_STUDIO_ACT_TOGGLE_CONSUMERS = 16,
    UMBER_STUDIO_ACT_TOGGLE_BOXES = 17,
    UMBER_STUDIO_ACT_TOGGLE_HELP = 18,
    UMBER_STUDIO_ACT_SELECT_NODE = 19,
    UMBER_STUDIO_ACT_ELEMENT_SCOPE = 20,
    UMBER_STUDIO_ACT_PICK_MATERIAL = 21,
    UMBER_STUDIO_ACT_NOTICE_ACTION = 22,
    UMBER_STUDIO_ACT_CAPTURE_UMBF = 23,
    UMBER_STUDIO_ACT_INSPECTOR_TOGGLE = 24,
    UMBER_STUDIO_ACT_INSPECTOR_HEAT = 25,
    UMBER_STUDIO_ACT_ISOLATE_TOGGLE = 26,
    UMBER_STUDIO_ACT_ISOLATE_ZOOM = 27,
    UMBER_STUDIO_ACT_ISOLATE_STATE = 28,
    UMBER_STUDIO_ACT_ISOLATE_APPEARANCE = 29,
    UMBER_STUDIO_ACT_ISOLATE_HC = 30,
    UMBER_STUDIO_ACT_ISOLATE_BACKDROP = 31,
    UMBER_STUDIO_ACT_ISOLATE_PLAY = 32,
    UMBER_STUDIO_ACT_ISOLATE_PAN = 33,
    UMBER_STUDIO_ACT_ISOLATE_OVERLAY = 34,
    UMBER_STUDIO_ACT_TOGGLE_COMPACT = 35,
    UMBER_STUDIO_ACT_ISOLATE_KIND = 36,
} umber_studio_action_kind;

typedef enum umber_studio_tree_toward {
    UMBER_STUDIO_TOWARD_PARENT = 0,
    UMBER_STUDIO_TOWARD_CHILD = 1,
    UMBER_STUDIO_TOWARD_PREV_SIBLING = 2,
    UMBER_STUDIO_TOWARD_NEXT_SIBLING = 3,
} umber_studio_tree_toward;

/* Studio context configuration; dedicated font families isolate dev chrome from app faces. */
typedef struct umber_studio_config {
    umber *measure_core;
    uint32_t ui_family;
    uint32_t mono_family;
    uint32_t inspector_family;
    uint32_t thumb_image_ref;
    const char *title;
    uint32_t features;
    const umber_target *overlay_target;
} umber_studio_config;

/* Pluggable low-level 2D drawing sink in whole device pixels (straight RGBA, red low). */
typedef struct umber_studio_canvas_ops {
    void (*clip)(void *user, const int32_t *rect);
    void (*fill)(void *user, float x, float y, float w, float h, float radius, uint32_t rgba);
    void (*border)(void *user, float x, float y, float w, float h, float band, float radius, uint32_t rgba);
    void (*shadow)(void *user, float x, float y, float w, float h, float radius, float blur, uint32_t rgba);
    void (*gradient)(void *user, float x, float y, float w, float h, float radius, uint32_t from, uint32_t to,
                     float angle);
    void (*text_ui)(void *user, float x, float y, float h, float size, int weight, uint32_t rgba, const char *utf8,
                    uint32_t len);
    void (*text_mono)(void *user, float x, float y, float h, float size, int weight, uint32_t rgba, const char *utf8,
                      uint32_t len);
    void (*image)(void *user, float x, float y, float w, float h, uint32_t ref, uint32_t tint);
    void *user;
} umber_studio_canvas_ops;

typedef struct umber_studio_layout {
    float window_w, window_h;
    umber_rect canvas_rect;
    umber_rect panel_rect;
    int is_framed;
} umber_studio_layout;

typedef struct umber_studio_tab {
    const char *id;
    const char *label;
} umber_studio_tab;

typedef struct umber_studio_frame_preset {
    const char *id;
    const char *label;
    float width;
    float height;
} umber_studio_frame_preset;

typedef struct umber_studio_compound_part {
    const char *key;
    const char *label;
    float min_val, max_val, step, value;
    int format;
} umber_studio_compound_part;

/* Schema-driven item descriptor covering all 8 generic Studio widget primitives. */
typedef struct umber_studio_item_desc {
    uint64_t handle;
    const char *label;
    const char *subtitle;
    const char *group;
    const char *subgroup;
    const char *value;
    const char *badge;
    const char *summary;
    const char *consumers;
    const char *used_by;
    const char *disabled_reason;
    const char *clamp_reason;
    const char *notice_action_label;
    const char *notice_action_value;
    int widget_kind;
    int slider_format;
    uint32_t flags;
    float min_val, max_val, step, default_val;
    int choice_count;
    const char *const *choice_values;
    const char *const *choice_labels;
    const int *choice_active;
    int colour_slot_count;
    const char *const *colour_slot_keys;
    const char *const *colour_slot_labels;
    const uint32_t *colour_slot_rgba;
    int colour_slot_active;
    float colour_angle;
    int compound_count;
    const umber_studio_compound_part *compound_parts;
    int compound_split;
    uint32_t compound_colour;
    int has_resolved_colour;
    uint32_t resolved_colour;
    int has_resolved_light;
    uint32_t resolved_light;
    int has_resolved_dark;
    uint32_t resolved_dark;
} umber_studio_item_desc;

typedef struct umber_studio_action {
    int kind;
    uint64_t item;
    int flag;
    char sec[64];
    char name[64];
    char part[64];
    char val[128];
} umber_studio_action;

/* Layout box descriptor; zero fill_rgb/edge_rgb triggers OKLCH 72-hue graph coloring. */
typedef struct umber_studio_layout_box {
    uint64_t id;
    uint64_t parent_id;
    umber_rect box;
    uint32_t fill_rgb;
    uint32_t edge_rgb;
} umber_studio_layout_box;

typedef struct umber_studio_tree_step {
    umber_rect box;
    int toward;
    const char *label;
} umber_studio_tree_step;

typedef struct umber_studio_ghost_mark {
    umber_rect box;
    float alpha;
    uint32_t rgba;
    const char *label;
} umber_studio_ghost_mark;

typedef struct umber_studio_card_metrics {
    float card_top;
    float card_bottom;
    float list_top;
    float max_card_hit_bottom;
} umber_studio_card_metrics;

/* Opens a caller-owned Studio context from CONFIG (NULL uses defaults); NULL on OOM. */
umber_studio_ctx *umber_studio_open(const umber_studio_config *config);
/* Frees ST and its embedded umber_inspector. Safe on NULL. */
void umber_studio_close(umber_studio_ctx *st);
/* Resets transient interaction, selection, overlays, and action queue state. */
void umber_studio_reset(umber_studio_ctx *st);
/* Updates the target filter for umber_studio_draw_overlay (NULL draws on every target). */
void umber_studio_set_overlay_target(umber_studio_ctx *st, const umber_target *target);
/* Invalidates the 512-slot proportional width cache and 32-slot monospace advance cache. */
void umber_studio_invalidate_text_cache(umber_studio_ctx *st);

/* Measures proportional UI text width in device pixels using the 512-slot FNV-1a cache. */
float umber_studio_measure_ui(umber_studio_ctx *st, int size, int weight, const char *utf8, int len);
/* Returns monospace glyph advance in device pixels using the 32-slot advance cache. */
float umber_studio_mono_advance(umber_studio_ctx *st, int size, int weight);

/* Computes collision-free canvas and panel rectangles for a window of (WIN_W, WIN_H). */
int umber_studio_compute_layout(float req_w, float req_h, int dock, float float_x, float float_y, float win_w,
                                float win_h, umber_studio_layout *out);
/* Routes window logical (WX, WY) to panel, canvas, or workspace and writes local coordinates. */
int umber_studio_window_to_canvas(const umber_studio_layout *layout, int panel_in_window, float wx, float wy,
                                  float *out_x, float *out_y);
/* Sets per-axis surface scale (pw/ww, ph/wh) for main (0) or pop-out (1) surface. */
void umber_studio_set_surface_scale(umber_studio_ctx *st, int in_popout, float sx, float sy);
/* Returns 1 if Studio is active and has a framed/workspace canvas rectangle, writing OUT. */
int umber_studio_canvas_rect(const umber_studio_ctx *st, umber_rect *out);

/* Configures dynamic tabs (up to UMBER_STUDIO_MAX_TABS); returns 1 on success. */
int umber_studio_set_tabs(umber_studio_ctx *st, const umber_studio_tab *tabs, int count);
/* Configures viewport frame presets (up to UMBER_STUDIO_MAX_PRESETS); returns 1 on success. */
int umber_studio_set_frame_presets(umber_studio_ctx *st, const umber_studio_frame_preset *presets, int count);
/* Syncs Studio framing, panel rect, dirty/compare/info/popout flags, active tab, and notices. */
void umber_studio_set_frame(umber_studio_ctx *st, int active, int in_window_panel, int framed, umber_rect canvas_rect,
                            umber_rect panel_rect, const char *frame_id, int dock, int dirty_count, int comparing,
                            int info_open, int expanded_consumers, int popout_open, const char *active_tab,
                            const char *element_label, const char *diagnostic);
/* Syncs toolbar toggle states (persistent layout boxes and keyboard help modal). */
void umber_studio_set_toggles(umber_studio_ctx *st, int boxes_on, int help_open);
/* Sets or clears a non-fatal one-line clamp notice shown beneath active slider controls. */
void umber_studio_set_clamp_notice(umber_studio_ctx *st, const char *notice);
const char *umber_studio_clamp_notice(const umber_studio_ctx *st);

/* Replaces the current schema-driven item list (up to UMBER_STUDIO_MAX_ITEMS); returns count kept. */
int umber_studio_set_items(umber_studio_ctx *st, const umber_studio_item_desc *items, int count);
/* Sets the active selected item by monotonic handle. */
void umber_studio_set_selected(umber_studio_ctx *st, uint64_t handle);
/* Updates a dragged item in place; returns 1 iff displayed pixels changed. */
int umber_studio_patch_value(umber_studio_ctx *st, uint64_t handle, const char *value, int dirty_count, int modified,
                             int bypassed);

/* Syncs stamped element ancestry breadcrumbs and anatomy part chips. */
void umber_studio_set_selection_tree(umber_studio_ctx *st, uint64_t stamp, int crumb_count,
                                     const char *const *crumb_labels, int part_count, const char *const *part_labels,
                                     const int *part_active, const int *part_painted);
/* Syncs scope banner text and element scope choice chips. */
void umber_studio_set_scope(umber_studio_ctx *st, const char *scope_label, const char *visible_label, int visible_count,
                            int choice_count, const char *const *choice_values, const char *const *choice_labels,
                            const int *choice_active);
/* Syncs the named material picker using monotonic 64-bit handles separate from display labels. */
void umber_studio_set_material_picker(umber_studio_ctx *st, int available, int open, const char *current_label,
                                      int count, const uint64_t *handles, const char *const *labels, const int *active);
/* Syncs selected element box layout attribute key=value rows. */
void umber_studio_set_box_attrs(umber_studio_ctx *st, int count, const char *const *keys, const char *const *vals);

/* Verifies widget-kind and tab lists match host expectations in exact count and order. */
int umber_studio_verify_contract(const umber_studio_ctx *st, int widget_count, const char *const *widget_names,
                                 int tab_count, const char *const *tab_names, char *err_out, size_t err_cap);
/* Returns 1 and writes the last laid-out inspector card bounds and list start (device px). */
int umber_studio_last_card_metrics(const umber_studio_ctx *st, umber_studio_card_metrics *out);

/* Configures glass tier and live-glass bypass reporting; returns 1 when async gates are bypassed. */
void umber_studio_set_glass_tier(umber_studio_ctx *st, umber_glass tier, int explicit_fallback);
int umber_studio_live_glass_bypassed(const umber_studio_ctx *st);

/* Embedded umber_inspector accessors and live diagnostics ingestion. */
umber_inspector *umber_studio_inspector_get(umber_studio_ctx *st);
void umber_studio_inspector_show(umber_studio_ctx *st, uint32_t parts, umber_inspector_heat heat);
uint32_t umber_studio_inspector_parts(const umber_studio_ctx *st);
umber_inspector_heat umber_studio_inspector_heat_mode(const umber_studio_ctx *st);
void umber_studio_update_diagnostics(umber_studio_ctx *st, const umber_record *rec, const umber_diagnostics *diag,
                                     uint32_t overflow_count);

/* Converts OKLCH (L, C, hue radians) to packed 0xRRGGBB with gamut chroma bisection. */
uint32_t umber_studio_oklch_to_rgb(double lightness, double chroma, double hue_rad);
/* Assigns OKLCH 72-hue graph-colored pastel/edge RGB pairs to BOXES with non-colliding neighbors. */
void umber_studio_color_layout_boxes(umber_studio_layout_box *boxes, int count);
/* Sets persistent layout boxes, Alt tree-step outlines, transient flash pulses, and motion ghosts. */
void umber_studio_set_layout_boxes(umber_studio_ctx *st, const umber_studio_layout_box *boxes, int count);
void umber_studio_set_tree_steps(umber_studio_ctx *st, const umber_studio_tree_step *steps, int count);
void umber_studio_flash_boxes(umber_studio_ctx *st, const umber_rect *rects, int count, const char *label, int is_reach,
                              uint64_t now_ms, int duration_ms);
int umber_studio_flash_active(const umber_studio_ctx *st, uint64_t now_ms);
void umber_studio_set_ghosts(umber_studio_ctx *st, const umber_studio_ghost_mark *ghosts, int count);

/* HSVA and hex colour helpers (straight RGBA, red in low byte). */
void umber_studio_rgb_to_hsva(uint32_t rgba, float *h, float *s, float *v, float *a);
uint32_t umber_studio_hsva_to_rgba(float h, float s, float v, float a);
int umber_studio_parse_hex_rgba(const char *hex, uint32_t *out_rgba, int *out_has_alpha);
void umber_studio_format_hex_rgba(uint32_t rgba, int include_alpha, char *out, size_t cap);

/* Action queue (64-slot ring with in-place tail coalescing for continuous drag actions). */
void umber_studio_push_action(umber_studio_ctx *st, int kind, uint64_t item, const char *sec, const char *name,
                              const char *part, const char *val, int flag);
int umber_studio_poll_action(umber_studio_ctx *st, umber_studio_action *out);

/* Native umber_overlay_draw callback; pass umber_studio_ctx* as DATA. */
void umber_studio_draw_overlay(void *data, const umber_overlay_view *view, umber_overlay_sink *sink);
/* Sets clock timestamp (ms) and density for subsequent overlay draws. */
void umber_studio_set_clock_and_density(umber_studio_ctx *st, uint64_t now_ms, float density);
/* Draws overlays and in-window panel through any pluggable canvas sink. */
void umber_studio_draw_canvas(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, int width, int height,
                              float density, uint64_t now_ms);
/* Draws only the Studio panel inside BOUNDS (device pixels) for in-window or pop-out hosts. */
void umber_studio_draw_panel(umber_studio_ctx *st, const umber_studio_canvas_ops *ops, umber_rect bounds, float density,
                             int in_popout);

/* Pointer, keyboard, text, and focus-loss input handlers; return 1 if consumed / redraw needed. */
int umber_studio_pointer(umber_studio_ctx *st, int in_popout, int kind, float x, float y, float wheel_dy);
int umber_studio_key(umber_studio_ctx *st, int key_code, int mods);
int umber_studio_text_input(umber_studio_ctx *st, const char *utf8);
void umber_studio_focus_lost(umber_studio_ctx *st);

/* Query active status, drag/gesture state, text focus, help modal, and semantic cursor hint. */
int umber_studio_active(const umber_studio_ctx *st);
int umber_studio_dragging(const umber_studio_ctx *st);
int umber_studio_value_gesture(const umber_studio_ctx *st);
int umber_studio_text_focused(const umber_studio_ctx *st);
int umber_studio_key_focused(const umber_studio_ctx *st);
int umber_studio_help_open(const umber_studio_ctx *st);
int umber_studio_cursor_hint(const umber_studio_ctx *st);

#ifdef __cplusplus
}
#endif

#endif
