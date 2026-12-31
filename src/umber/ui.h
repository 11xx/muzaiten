#ifndef MUZAITEN_UI_H
#define MUZAITEN_UI_H

#include "ipc.h"
#include "layout_config.h"
#include "mzt_paths.h"
#include "mzt_workspace_state.h"
#include "mzt_skin.h"
#include "renderer.h"

#include <SDL3/SDL.h>
#include <gishur.h>
#include <umber-shell/plat.h>
#include <umber.h>
#include <stdbool.h>
#include <stdint.h>

typedef enum mzt_sheet {
    MZT_SHEET_NONE = 0,
    MZT_SHEET_SETTINGS,
    MZT_SHEET_AUTH,
} mzt_sheet;

typedef struct mzt_ui mzt_ui;
typedef struct mzt_studio_bridge mzt_studio_bridge;

typedef enum mzt_theme_color_slot {
    MZT_TCOL_ACCENT = 0,
    MZT_TCOL_WINDOW_BASE,
    MZT_TCOL_SURFACE_CONTENT,
    MZT_TCOL_ROW_SELECTED,
    MZT_TCOL_SEEK_FILL,
    MZT_TCOL_COUNT,
} mzt_theme_color_slot;

mzt_ui *mzt_ui_create(umber *measure_core);
void mzt_ui_destroy(mzt_ui *ui);

/* Attaches the mutable renderer so UI can upload 2x supersampled icons & cover textures. */
void mzt_ui_attach_renderer(mzt_ui *ui, mzt_renderer *renderer);

/* Applies resolved AppPaths-compatible profile directories to UI state & default layout path. */
void mzt_ui_set_paths(mzt_ui *ui, const mzt_paths *paths);

/* Marks UI as running in offline/demo fixture mode (never writes to user ~/.config). */
void mzt_ui_set_demo_mode(mzt_ui *ui, bool demo_mode);

/* Loads base .layout, hash-aware workspace.state, user .skin overlay, and session.state. */
void mzt_ui_load_workspace_and_skin(mzt_ui *ui, const char *explicit_layout_path,
                                    bool has_preset_override, mzt_preset preset_override,
                                    bool update_view, const mzt_session_state *session);
void mzt_ui_update_session(mzt_ui *ui, const mzt_window_state *window, double now_ms, bool flush);
bool mzt_ui_save_layout_to_config(mzt_ui *ui, char *err, size_t err_cap);
bool mzt_ui_save_skin_to_config(mzt_ui *ui, char *err, size_t err_cap);
bool mzt_ui_reset_layout_to_base(mzt_ui *ui, char *err, size_t err_cap);
bool mzt_ui_load_skin_name(mzt_ui *ui, const char *name, char *err, size_t err_cap);
size_t mzt_ui_list_skins(const mzt_ui *ui, char (*out_names)[64], size_t max_names);

/* Advances active SmoothScroller animations, pumps async cover uploads, and expires notices.
 * Returns true if a redraw is needed (0% idle CPU when settled). */
bool mzt_ui_tick(mzt_ui *ui, double now_ms);

/* Updates window focus state used to gate hover prefetch (never freezes skeleton shimmer). */
void mzt_ui_set_window_focused(mzt_ui *ui, bool focused);

/* Returns ms until the next hover prefetch debounce or buffer expiration deadline. */
int mzt_prefetch_wait_ms(const mzt_ui *ui, int limit_ms);

/* Returns true while any smooth scroll, drag interaction, or active animation requires display-rate pacing. */
bool mzt_ui_is_animating(const mzt_ui *ui);

/* Returns true if background cover decodes are queued, in flight, or ready for GPU upload. */
bool mzt_ui_has_pending_async_work(mzt_ui *ui);

/* Returns true when a text input has focus and a blinking caret. */
bool mzt_ui_has_focused_text_input(const mzt_ui *ui);
/* True while leaving the page would interrupt what someone types. */
bool mzt_ui_text_entry_in_progress(const mzt_ui *ui);

/* Applies a deterministic sub-pixel scroll offset for benchmarking across views. */
void mzt_ui_bench_set_scroll(mzt_ui *ui, double main_y, double facet_y, double album_y,
                             double rs_queue_y, double pl_sb_y, double ext_y);

/* Consumes pending menu-bar requests to toggle Umber Studio or arm Pin drop. */
bool mzt_ui_take_studio_toggle_request(mzt_ui *ui);
bool mzt_ui_take_pin_arm_request(mzt_ui *ui);

/* Drives lazy/reactive IPC v2 queries for the active view, debounced search, and bounded artwork. */
void mzt_ui_sync_live_ipc(mzt_ui *ui, mzt_ipc *ipc, double now_ms);

/* Declarative layout configuration, presets & theme */
void mzt_ui_apply_preset(mzt_ui *ui, mzt_preset preset, bool update_view);
void mzt_ui_set_layout(mzt_ui *ui, const mzt_layout_config *cfg, bool update_view);
const mzt_layout_config *mzt_ui_get_layout(const mzt_ui *ui);
void mzt_ui_set_layout_path(mzt_ui *ui, const char *path);
const char *mzt_ui_get_layout_path(const mzt_ui *ui);
void mzt_ui_set_theme(mzt_ui *ui, mzt_theme_id theme);
mzt_theme_id mzt_ui_get_theme(const mzt_ui *ui);
void mzt_ui_set_system_dark(mzt_ui *ui, bool is_dark);
void mzt_ui_set_portal_appearance(mzt_ui *ui, const ush_portal_appearance *appearance);
bool mzt_ui_effective_is_dark(const mzt_ui *ui);
uint32_t mzt_ui_get_theme_color(const mzt_ui *ui, mzt_theme_color_slot slot);
uint32_t mzt_ui_get_base_theme_color(const mzt_ui *ui, mzt_theme_color_slot slot);
uint32_t mzt_ui_get_theme_color_for_mode(const mzt_ui *ui, mzt_theme_color_slot slot, bool is_dark);
const mzt_skin *mzt_ui_get_skin(const mzt_ui *ui);
void mzt_ui_set_skin(mzt_ui *ui, const mzt_skin *skin);
void mzt_ui_set_theme_color_override(mzt_ui *ui, mzt_theme_color_slot slot, bool enabled, uint32_t rgba);
bool mzt_ui_has_theme_color_override(const mzt_ui *ui, mzt_theme_color_slot slot);
void mzt_ui_clear_theme_overrides(mzt_ui *ui);
void mzt_ui_set_theme_compare_base(mzt_ui *ui, bool compare_base);

void mzt_ui_set_view(mzt_ui *ui, mzt_view view);
mzt_view mzt_ui_get_view(const mzt_ui *ui);
void mzt_ui_set_search_query(mzt_ui *ui, const char *query);

/* Deterministic submode / popup setters (used by CLI flags & verification harnesses). */
void mzt_ui_set_submode(mzt_ui *ui, const char *submode);
void mzt_ui_set_open_menu(mzt_ui *ui, int menu_idx);
void mzt_ui_set_open_popover(mzt_ui *ui, const char *popover_name);
bool mzt_ui_is_valid_dialog_name(const char *name);
bool mzt_ui_open_dialog_by_name(mzt_ui *ui, const char *name, mzt_ipc *ipc, SDL_Window *win);

/* Active Listening Sheet control (scrubs protected auth buffer when closing auth sheet). */
void mzt_ui_set_sheet(mzt_ui *ui, mzt_sheet sheet, SDL_Window *win);
mzt_sheet mzt_ui_get_sheet(const mzt_ui *ui);

/* Configures deterministic sheet visual state for offscreen screenshot captures. */
void mzt_ui_apply_sheet_demo_state(mzt_ui *ui, mzt_sheet sheet, mzt_ipc *ipc);

/* Sets logical-to-device UI scale (1/120-lattice isotropic text_scale from ush_geometry_snapshot). */
void mzt_ui_set_scale(mzt_ui *ui, float scale_x, float scale_y);

/* Solves ALL geometry via gishur and emits the Umber command list into out_frame.
 * Returned pointers inside out_frame remain valid until the next mzt_ui_build_frame or destroy. */
bool mzt_ui_build_frame(mzt_ui *ui, int width, int height,
                        const mzt_ipc_state *ipc_state,
                        const mzt_renderer *renderer,
                        umber_frame *out_frame);

/* Viewport-precision variant accepting unified isotropic float viewport_w/h (pixel / text_scale). */
bool mzt_ui_build_frame_viewport(mzt_ui *ui, float width, float height,
                                 const mzt_ipc_state *ipc_state,
                                 const mzt_renderer *renderer,
                                 umber_frame *out_frame);

/* Offsets all emitted commands and clips in FRAME by (dx, dy) for framed Studio canvases. */
void mzt_ui_offset_frame(mzt_ui *ui, umber_frame *frame, float dx, float dy);

/* Scrubs ui->text_arena with p6_secure_zero immediately after rendering a frame
 * that contained revealed auth token plaintext. Safe and cheap to call after every draw. */
void mzt_ui_post_draw_scrub(mzt_ui *ui);

/* Handles SDL3 input events (mouse clicks, wheel, hover, keyboard shortcuts, search & sheet input).
 * Dispatches IPC actions directly through ipc. Returns true if UI needs redraw. */
void mzt_ui_cancel_interaction(mzt_ui *ui, SDL_Window *win);
bool mzt_ui_overlay_active(const mzt_ui *ui);
bool mzt_ui_handle_event(mzt_ui *ui, const SDL_Event *ev, mzt_ipc *ipc, SDL_Window *win);

/* Deterministic wheel handler with explicit modifier flags (used by input and parity smoke tests). */
bool mzt_ui_handle_wheel(mzt_ui *ui, float mx, float my, float wheel_y,
                         bool ctrl, bool is_precise, mzt_ipc *ipc);

/* Shared pointer precision & inspection hooks (gishur_ctx_hit_test + umber_snap_rect). */
bool mzt_ui_hit_test_node(const mzt_ui *ui, float px, float py,
                          uint64_t *out_id, gishur_rect *out_rect);
bool mzt_ui_find_node_box(const mzt_ui *ui, uint64_t id, gishur_box *out_box);
const gishur_frame *mzt_ui_gishur_frame(const mzt_ui *ui);
int mzt_ui_node_ancestry(const mzt_ui *ui, uint64_t node_id, uint64_t *out_ids, int max_ids);
size_t mzt_ui_node_label(uint64_t id, char *out, size_t cap);

/* Studio / spatial-pin surface safety, targeting, and text-input restoration accessors. */
bool mzt_ui_surface_is_sensitive(const mzt_ui *ui);
bool mzt_ui_is_capturing_keybind(const mzt_ui *ui);
void mzt_ui_sync_text_input(mzt_ui *ui, SDL_Window *win);
/* Tells the window about a page change that moved the keyboard focus. */
void mzt_ui_apply_text_entry(mzt_ui *ui, SDL_Window *win);
size_t mzt_ui_pin_surface_name(const mzt_ui *ui, char *out, size_t cap);
bool mzt_ui_pin_hit_test(const mzt_ui *ui, float px, float py,
                         uint64_t *out_id, gishur_rect *out_rect,
                         char *out_label, size_t label_cap);
bool mzt_ui_pin_find_box(const mzt_ui *ui, uint64_t id, gishur_box *out_box);

/* Formats the semantic/diagnostic sheet state as single-line JSON into out.
 * Auth token plaintext is NEVER emitted even when reveal == true. */
size_t mzt_ui_format_sheet_snapshot_json(const mzt_ui *ui, char *out, size_t cap);

/* Deterministic end-to-end Stage 1B P6b + P6c verification harness (--smoke-sheets). */
bool mzt_ui_run_smoke_sheets(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd, int width, int height);

/* Deterministic declarative layout preset/toggle/reorder/JSON round-trip harness (--smoke-layout). */
bool mzt_ui_run_smoke_scrobblers(mzt_renderer *rnd);
bool mzt_ui_run_smoke_extension_trust(mzt_renderer *rnd);
bool mzt_ui_run_smoke_layout(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                             int width, int height, const char *layout_roundtrip_path);

/* Deterministic native pins + UMBF v4 readback + resize tracking harness (--smoke-pins). */
bool mzt_ui_run_smoke_pins(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                           mzt_studio_bridge *studio, int width, int height,
                           const char *offscreen_shot, const char *dump_umbf);

/* Deterministic Umber Studio panel + contract + live tweak harness (--smoke-studio). */
bool mzt_ui_run_smoke_studio(mzt_ui *ui, mzt_ipc *ipc, mzt_renderer *rnd,
                             mzt_studio_bridge *studio, int width, int height,
                             const char *offscreen_shot);

#endif
