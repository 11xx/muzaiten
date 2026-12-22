#ifndef MUZAITEN_STUDIO_BRIDGE_H
#define MUZAITEN_STUDIO_BRIDGE_H

#include "mzt_paths.h"
#include "renderer.h"
#include "ui.h"

#include <SDL3/SDL.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef MUZAITEN_UMBER_DEV_TOOLS
#define MUZAITEN_UMBER_DEV_TOOLS 1
#endif

enum {
    MZT_STUDIO_UI_FAMILY = 2U,
    MZT_STUDIO_MONO_FAMILY = 3U,
    MZT_STUDIO_INSPECTOR_FAMILY = 3U,
    MZT_STUDIO_UI_GROUP = 1,
    MZT_STUDIO_MONO_GROUP = 2,
    MZT_STUDIO_THUMB_IMAGE_REF = 1464U,
};

/* Opaque Studio + Pins + Isolate + Thumb + Pop-out host adapter (zero mutable globals). */
typedef struct mzt_studio_bridge mzt_studio_bridge;

#if MUZAITEN_UMBER_DEV_TOOLS

#include <umber/studio.h>
#include <umber/studio_isolate.h>
#include <umber/studio_pins.h>
#include <umber/studio_thumb.h>

bool mzt_studio_bridge_is_enabled(void);

mzt_studio_bridge *mzt_studio_bridge_create(umber *measure_core, const mzt_paths *paths,
                                            const char *pins_json_path, bool smoke_pins);
void mzt_studio_bridge_destroy(mzt_studio_bridge *b);

/* Direct accessors for smoke tests and renderer integration. */
umber_studio_ctx *mzt_studio_bridge_ctx(mzt_studio_bridge *b);
umber_studio_pins *mzt_studio_bridge_pins(mzt_studio_bridge *b);
umber_studio_isolate *mzt_studio_bridge_isolate(mzt_studio_bridge *b);
umber_studio_thumb *mzt_studio_bridge_thumb(mzt_studio_bridge *b);

/* Studio workspace, pop-out, compact, isolate & inspector controls. */
void mzt_studio_bridge_set_active(mzt_studio_bridge *b, bool active);
bool mzt_studio_bridge_active(const mzt_studio_bridge *b);
bool mzt_studio_bridge_popout_open(const mzt_studio_bridge *b);
uint64_t mzt_studio_bridge_popout_presented_frames(const mzt_studio_bridge *b);
bool mzt_studio_bridge_compact(const mzt_studio_bridge *b);
void mzt_studio_bridge_set_compact(mzt_studio_bridge *b, bool compact);
bool mzt_studio_bridge_isolate_active(const mzt_studio_bridge *b);
const char *mzt_studio_bridge_isolate_kind(const mzt_studio_bridge *b);
void mzt_studio_bridge_set_tab(mzt_studio_bridge *b, const char *tab_id);
const char *mzt_studio_bridge_tab(const mzt_studio_bridge *b);
void mzt_studio_bridge_set_boxes(mzt_studio_bridge *b, bool on);
bool mzt_studio_bridge_boxes(const mzt_studio_bridge *b);
void mzt_studio_bridge_set_frame_preset(mzt_studio_bridge *b, const char *frame_id);
void mzt_studio_bridge_set_inspector_parts(mzt_studio_bridge *b, uint32_t parts, umber_inspector_heat heat);
uint32_t mzt_studio_bridge_inspector_parts(const mzt_studio_bridge *b);
bool mzt_studio_bridge_needs_recording(const mzt_studio_bridge *b);
void mzt_studio_bridge_set_overlay_target(mzt_studio_bridge *b, const umber_target *target);
void mzt_studio_bridge_set_glass_tier(mzt_studio_bridge *b, mzt_renderer *rnd, umber_glass tier, bool explicit_fallback);

/* Pin visibility, arming, refusal, open-card, drag, and flash helpers. */
void mzt_studio_bridge_set_pins_visible(mzt_studio_bridge *b, bool visible);
bool mzt_studio_bridge_pins_visible(const mzt_studio_bridge *b);
void mzt_studio_bridge_arm_pin_mode(mzt_studio_bridge *b, bool armed);
void mzt_studio_bridge_toggle_pins(mzt_studio_bridge *b, SDL_Window *main_win);
bool mzt_studio_bridge_toggle_pins_for_ui(mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win);
bool mzt_studio_bridge_pin_refusal_active(const mzt_studio_bridge *b, uint64_t now_ms);
const char *mzt_studio_bridge_pin_refusal(const mzt_studio_bridge *b);
bool mzt_studio_bridge_tick(mzt_studio_bridge *b, uint64_t now_ms);
int mzt_studio_bridge_wait_ms(const mzt_studio_bridge *b, uint64_t now_ms, int max_ms);
bool mzt_studio_bridge_open_pin(mzt_studio_bridge *b, int index);
bool mzt_studio_bridge_is_dragging(const mzt_studio_bridge *b);
bool mzt_studio_bridge_flash_active(const mzt_studio_bridge *b, uint64_t now_ms);
bool mzt_studio_bridge_is_animating(const mzt_studio_bridge *b, uint64_t now_ms);

/* Layout calculation for app canvas vs docked/floating Studio panel. */
void mzt_studio_bridge_compute_layout(mzt_studio_bridge *b, int win_w, int win_h, umber_studio_layout *out_layout);
umber_rect mzt_studio_bridge_canvas_rect(const mzt_studio_bridge *b, int win_w, int win_h);

/* Syncs Studio items, breadcrumbs, OKLCH layout boxes, and pin anchors from current UI + renderer state. */
void mzt_studio_bridge_sync(mzt_studio_bridge *b, const mzt_ui *ui, const mzt_renderer *rnd, int win_w, int win_h);

/* Drains queued Studio actions and applies them live to UI, renderer, and pop-out state.
 * Returns true if any action mutated state or requested a redraw. */
bool mzt_studio_bridge_apply_actions(mzt_studio_bridge *b, mzt_ui *ui, mzt_renderer *rnd,
                                     const umber_frame *last_frame, int win_w, int win_h);

/* Handles SDL3 events for pop-out window, Studio panel, element picking, and spatial pins.
 * Sets *out_consumed to true when the app should NOT process the event. Returns true if redraw needed. */
bool mzt_studio_bridge_handle_event(mzt_studio_bridge *b, mzt_ui *ui, mzt_renderer *rnd,
                                    const umber_frame *last_frame, const SDL_Event *ev,
                                    int win_w, int win_h, SDL_Window *main_win, bool *out_consumed);

/* Spatial pin helpers (JSON load/save, node-anchored drop, clean pre-overlay capture handoff). */
bool mzt_studio_bridge_load_pins(mzt_studio_bridge *b, const char *path, char *err, size_t err_cap);
bool mzt_studio_bridge_save_pins(mzt_studio_bridge *b, const char *path, char *err, size_t err_cap);
const char *mzt_studio_bridge_pins_path(const mzt_studio_bridge *b);
int mzt_studio_bridge_drop_pin_at(mzt_studio_bridge *b, const mzt_ui *ui, float cx, float cy, int cw, int ch);
void mzt_studio_bridge_resolve_pins(mzt_studio_bridge *b, const mzt_ui *ui, int cw, int ch);
bool mzt_studio_bridge_process_pending_shot(mzt_studio_bridge *b, const mzt_ui *ui,
                                            mzt_renderer *rnd, const umber_frame *frame);

/* Updates the live 72x48 cropped thumbnail (slot 511) only when Studio is active and crop changed. */
bool mzt_studio_bridge_update_thumb(mzt_studio_bridge *b, const mzt_ui *ui, mzt_renderer *rnd,
                                    const umber_frame *frame, int win_w, int win_h);

/* Pop-out OS window redraw helper (no-op when pop-out is closed or hidden). */
void mzt_studio_bridge_draw_popout(mzt_studio_bridge *b);
bool mzt_studio_bridge_retry_popout(mzt_studio_bridge *b);
bool mzt_studio_bridge_is_popout_event(const mzt_studio_bridge *b, const SDL_Event *ev);
void mzt_studio_bridge_cancel_interaction(mzt_studio_bridge *b);
void mzt_studio_bridge_on_window_hidden(mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win);

/* Main-thread preparation for Vulkan overlay callback (pins + isolate snapshot). */
void mzt_studio_bridge_prepare_vk_overlay(mzt_studio_bridge *b, const mzt_ui *ui, int view_w, int view_h);

/* Native Vulkan overlay callback body (draws marks -> Studio/Inspector -> open pin card). */
void mzt_studio_bridge_draw_vk_overlay(mzt_studio_bridge *b, const mzt_ui *ui,
                                       const umber_overlay_view *view, umber_overlay_sink *sink);

/* CPU fallback overlay emission through umber_studio_canvas_ops. */
bool mzt_studio_bridge_has_overlay(const mzt_studio_bridge *b);
bool mzt_studio_bridge_emit_canvas_overlay(mzt_studio_bridge *b, const mzt_ui *ui, int vw, int vh,
                                        umber_command **io_cmds, uint32_t *io_cmd_count, uint32_t *io_cmd_cap,
                                        int32_t **io_clips, uint32_t *io_clip_count, uint32_t *io_clip_cap,
                                        char **io_text, size_t *io_text_used, size_t *io_text_cap);

/* Contract verification helper (widget kinds + 4 Muzaiten Studio tabs). */
bool mzt_studio_bridge_verify_contract(const mzt_studio_bridge *b, char *err, size_t err_cap);

/* Theme tab descriptor audit helper (dual light/dark swatches, system theme, skin tokens). */
typedef struct mzt_studio_theme_audit {
    int dual_swatch_count;
    bool has_system_mode;
    bool system_has_follow_os_label;
    int skin_token_count;
    int total_items;
} mzt_studio_theme_audit;

bool mzt_studio_bridge_audit_theme(const mzt_studio_bridge *b, const mzt_ui *ui,
                                   mzt_studio_theme_audit *out);

/* Live smoke-test helpers: selects a gishur node and flashes cyan. */
void mzt_studio_bridge_select_node(mzt_studio_bridge *b, const mzt_ui *ui, uint64_t node_id, bool flash);

#else /* !MUZAITEN_UMBER_DEV_TOOLS */

#include <stdio.h>
#include <string.h>

typedef struct umber_studio_ctx umber_studio_ctx;
typedef struct umber_studio_pins umber_studio_pins;
typedef struct umber_studio_isolate umber_studio_isolate;
typedef struct umber_studio_thumb umber_studio_thumb;

typedef struct umber_studio_layout {
    float window_w, window_h;
    umber_rect canvas_rect;
    umber_rect panel_rect;
    int is_framed;
} umber_studio_layout;

static inline bool mzt_studio_bridge_is_enabled(void) {
    return false;
}

static inline mzt_studio_bridge *mzt_studio_bridge_create(umber *measure_core, const mzt_paths *paths,
                                                          const char *pins_json_path, bool smoke_pins) {
    static char stub_sentinel;
    (void)measure_core;
    (void)paths;
    (void)pins_json_path;
    (void)smoke_pins;
    return (mzt_studio_bridge *)(void *)&stub_sentinel;
}

static inline void mzt_studio_bridge_destroy(mzt_studio_bridge *b) {
    (void)b;
}

static inline umber_studio_ctx *mzt_studio_bridge_ctx(mzt_studio_bridge *b) {
    (void)b;
    return NULL;
}

static inline umber_studio_pins *mzt_studio_bridge_pins(mzt_studio_bridge *b) {
    (void)b;
    return NULL;
}

static inline umber_studio_isolate *mzt_studio_bridge_isolate(mzt_studio_bridge *b) {
    (void)b;
    return NULL;
}

static inline umber_studio_thumb *mzt_studio_bridge_thumb(mzt_studio_bridge *b) {
    (void)b;
    return NULL;
}

static inline void mzt_studio_bridge_set_active(mzt_studio_bridge *b, bool active) {
    (void)b;
    (void)active;
}

static inline bool mzt_studio_bridge_active(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline bool mzt_studio_bridge_popout_open(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline uint64_t mzt_studio_bridge_popout_presented_frames(const mzt_studio_bridge *b) {
    (void)b;
    return 0U;
}

static inline bool mzt_studio_bridge_compact(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline void mzt_studio_bridge_set_compact(mzt_studio_bridge *b, bool compact) {
    (void)b;
    (void)compact;
}

static inline bool mzt_studio_bridge_isolate_active(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline const char *mzt_studio_bridge_isolate_kind(const mzt_studio_bridge *b) {
    (void)b;
    return "";
}

static inline void mzt_studio_bridge_set_tab(mzt_studio_bridge *b, const char *tab_id) {
    (void)b;
    (void)tab_id;
}

static inline const char *mzt_studio_bridge_tab(const mzt_studio_bridge *b) {
    (void)b;
    return "element";
}

static inline void mzt_studio_bridge_set_boxes(mzt_studio_bridge *b, bool on) {
    (void)b;
    (void)on;
}

static inline bool mzt_studio_bridge_boxes(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline void mzt_studio_bridge_set_frame_preset(mzt_studio_bridge *b, const char *frame_id) {
    (void)b;
    (void)frame_id;
}

static inline void mzt_studio_bridge_set_inspector_parts(mzt_studio_bridge *b, uint32_t parts,
                                                         umber_inspector_heat heat) {
    (void)b;
    (void)parts;
    (void)heat;
}

static inline uint32_t mzt_studio_bridge_inspector_parts(const mzt_studio_bridge *b) {
    (void)b;
    return 0U;
}

static inline bool mzt_studio_bridge_needs_recording(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline void mzt_studio_bridge_set_overlay_target(mzt_studio_bridge *b, const umber_target *target) {
    (void)b;
    (void)target;
}

static inline void mzt_studio_bridge_set_glass_tier(mzt_studio_bridge *b, mzt_renderer *rnd,
                                                    umber_glass tier, bool explicit_fallback) {
    (void)b;
    (void)explicit_fallback;
    if (rnd != NULL) {
        mzt_renderer_set_glass_mode(rnd, tier);
    }
}

static inline void mzt_studio_bridge_set_pins_visible(mzt_studio_bridge *b, bool visible) {
    (void)b;
    (void)visible;
}

static inline bool mzt_studio_bridge_pins_visible(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline void mzt_studio_bridge_arm_pin_mode(mzt_studio_bridge *b, bool armed) {
    (void)b;
    (void)armed;
}

static inline void mzt_studio_bridge_toggle_pins(mzt_studio_bridge *b, SDL_Window *main_win) {
    (void)b;
    (void)main_win;
}

static inline bool mzt_studio_bridge_toggle_pins_for_ui(mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win) {
    (void)b;
    (void)ui;
    (void)main_win;
    return false;
}

static inline bool mzt_studio_bridge_pin_refusal_active(const mzt_studio_bridge *b, uint64_t now_ms) {
    (void)b;
    (void)now_ms;
    return false;
}

static inline const char *mzt_studio_bridge_pin_refusal(const mzt_studio_bridge *b) {
    (void)b;
    return "";
}

static inline bool mzt_studio_bridge_tick(mzt_studio_bridge *b, uint64_t now_ms) {
    (void)b;
    (void)now_ms;
    return false;
}

static inline int mzt_studio_bridge_wait_ms(const mzt_studio_bridge *b, uint64_t now_ms, int max_ms) {
    (void)b;
    (void)now_ms;
    return max_ms;
}

static inline bool mzt_studio_bridge_open_pin(mzt_studio_bridge *b, int index) {
    (void)b;
    (void)index;
    return false;
}

static inline bool mzt_studio_bridge_is_dragging(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline bool mzt_studio_bridge_flash_active(const mzt_studio_bridge *b, uint64_t now_ms) {
    (void)b;
    (void)now_ms;
    return false;
}

static inline bool mzt_studio_bridge_is_animating(const mzt_studio_bridge *b, uint64_t now_ms) {
    (void)b;
    (void)now_ms;
    return false;
}

static inline void mzt_studio_bridge_compute_layout(mzt_studio_bridge *b, int win_w, int win_h,
                                                    umber_studio_layout *out_layout) {
    (void)b;
    if (out_layout == NULL) return;
    float ww = (float)(win_w > 1 ? win_w : 1);
    float wh = (float)(win_h > 1 ? win_h : 1);
    memset(out_layout, 0, sizeof(*out_layout));
    out_layout->window_w = ww;
    out_layout->window_h = wh;
    out_layout->canvas_rect = (umber_rect){0.0f, 0.0f, ww, wh};
}

static inline umber_rect mzt_studio_bridge_canvas_rect(const mzt_studio_bridge *b, int win_w, int win_h) {
    (void)b;
    return (umber_rect){0.0f, 0.0f, (float)(win_w > 1 ? win_w : 1), (float)(win_h > 1 ? win_h : 1)};
}

static inline void mzt_studio_bridge_sync(mzt_studio_bridge *b, const mzt_ui *ui,
                                          const mzt_renderer *rnd, int win_w, int win_h) {
    (void)b;
    (void)ui;
    (void)rnd;
    (void)win_w;
    (void)win_h;
}

static inline bool mzt_studio_bridge_apply_actions(mzt_studio_bridge *b, mzt_ui *ui, mzt_renderer *rnd,
                                                   const umber_frame *last_frame, int win_w, int win_h) {
    (void)b;
    (void)ui;
    (void)rnd;
    (void)last_frame;
    (void)win_w;
    (void)win_h;
    return false;
}

static inline bool mzt_studio_bridge_handle_event(mzt_studio_bridge *b, mzt_ui *ui, mzt_renderer *rnd,
                                                  const umber_frame *last_frame, const SDL_Event *ev,
                                                  int win_w, int win_h, SDL_Window *main_win,
                                                  bool *out_consumed) {
    (void)b;
    (void)ui;
    (void)rnd;
    (void)last_frame;
    (void)ev;
    (void)win_w;
    (void)win_h;
    (void)main_win;
    if (out_consumed != NULL) *out_consumed = false;
    return false;
}

static inline bool mzt_studio_bridge_load_pins(mzt_studio_bridge *b, const char *path,
                                               char *err, size_t err_cap) {
    (void)b;
    (void)path;
    if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "dev tools disabled");
    return false;
}

static inline bool mzt_studio_bridge_save_pins(mzt_studio_bridge *b, const char *path,
                                               char *err, size_t err_cap) {
    (void)b;
    (void)path;
    if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "dev tools disabled");
    return false;
}

static inline const char *mzt_studio_bridge_pins_path(const mzt_studio_bridge *b) {
    (void)b;
    return "";
}

static inline int mzt_studio_bridge_drop_pin_at(mzt_studio_bridge *b, const mzt_ui *ui,
                                                float cx, float cy, int cw, int ch) {
    (void)b;
    (void)ui;
    (void)cx;
    (void)cy;
    (void)cw;
    (void)ch;
    return -1;
}

static inline void mzt_studio_bridge_resolve_pins(mzt_studio_bridge *b, const mzt_ui *ui, int cw, int ch) {
    (void)b;
    (void)ui;
    (void)cw;
    (void)ch;
}

static inline bool mzt_studio_bridge_process_pending_shot(mzt_studio_bridge *b, const mzt_ui *ui,
                                                          mzt_renderer *rnd, const umber_frame *frame) {
    (void)b;
    (void)ui;
    (void)rnd;
    (void)frame;
    return false;
}

static inline bool mzt_studio_bridge_update_thumb(mzt_studio_bridge *b, const mzt_ui *ui,
                                                  mzt_renderer *rnd, const umber_frame *frame,
                                                  int win_w, int win_h) {
    (void)b;
    (void)ui;
    (void)rnd;
    (void)frame;
    (void)win_w;
    (void)win_h;
    return false;
}

static inline bool mzt_studio_bridge_retry_popout(mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline bool mzt_studio_bridge_is_popout_event(const mzt_studio_bridge *b, const SDL_Event *ev) {
    (void)b;
    (void)ev;
    return false;
}

static inline void mzt_studio_bridge_cancel_interaction(mzt_studio_bridge *b) {
    (void)b;
}

static inline void mzt_studio_bridge_on_window_hidden(mzt_studio_bridge *b, mzt_ui *ui, SDL_Window *main_win) {
    (void)b;
    (void)ui;
    (void)main_win;
}

static inline void mzt_studio_bridge_draw_popout(mzt_studio_bridge *b) {
    (void)b;
}

static inline void mzt_studio_bridge_prepare_vk_overlay(mzt_studio_bridge *b, const mzt_ui *ui,
                                                        int view_w, int view_h) {
    (void)b;
    (void)ui;
    (void)view_w;
    (void)view_h;
}

static inline void mzt_studio_bridge_draw_vk_overlay(mzt_studio_bridge *b, const mzt_ui *ui,
                                                     const umber_overlay_view *view,
                                                     umber_overlay_sink *sink) {
    (void)b;
    (void)ui;
    (void)view;
    (void)sink;
}

static inline bool mzt_studio_bridge_has_overlay(const mzt_studio_bridge *b) {
    (void)b;
    return false;
}

static inline bool mzt_studio_bridge_emit_canvas_overlay(mzt_studio_bridge *b, const mzt_ui *ui, int vw, int vh,
                                                      umber_command **io_cmds, uint32_t *io_cmd_count,
                                                      uint32_t *io_cmd_cap, int32_t **io_clips,
                                                      uint32_t *io_clip_count, uint32_t *io_clip_cap,
                                                      char **io_text, size_t *io_text_used,
                                                      size_t *io_text_cap) {
    (void)b;
    (void)ui;
    (void)vw;
    (void)vh;
    (void)io_cmds;
    (void)io_cmd_count;
    (void)io_cmd_cap;
    (void)io_clips;
    (void)io_clip_count;
    (void)io_clip_cap;
    (void)io_text;
    (void)io_text_used;
    (void)io_text_cap;
    return false;
}

static inline bool mzt_studio_bridge_verify_contract(const mzt_studio_bridge *b, char *err, size_t err_cap) {
    (void)b;
    if (err != NULL && err_cap > 0U) snprintf(err, err_cap, "Umber Studio disabled in this build");
    return false;
}

typedef struct mzt_studio_theme_audit {
    int dual_swatch_count;
    bool has_system_mode;
    bool system_has_follow_os_label;
    int skin_token_count;
    int total_items;
} mzt_studio_theme_audit;

static inline bool mzt_studio_bridge_audit_theme(const mzt_studio_bridge *b, const mzt_ui *ui,
                                                 mzt_studio_theme_audit *out) {
    (void)b;
    (void)ui;
    if (out != NULL) memset(out, 0, sizeof(*out));
    return false;
}

static inline void mzt_studio_bridge_select_node(mzt_studio_bridge *b, const mzt_ui *ui,
                                                 uint64_t node_id, bool flash) {
    (void)b;
    (void)ui;
    (void)node_id;
    (void)flash;
}

#endif /* MUZAITEN_UMBER_DEV_TOOLS */

#endif
