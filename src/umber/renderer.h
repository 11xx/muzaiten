#ifndef MUZAITEN_RENDERER_H
#define MUZAITEN_RENDERER_H

#include "mzt_paths.h"

#include <SDL3/SDL.h>
#include <umber-shell/host.h>
#include <umber.h>
#include <stdbool.h>
#include <stdint.h>

#ifndef MUZAITEN_UMBER_DEV_TOOLS
#define MUZAITEN_UMBER_DEV_TOOLS 1
#endif

#if MUZAITEN_UMBER_DEV_TOOLS
#include <umber/inspector.h>
#else
typedef enum umber_inspector_part {
    UMBER_INSPECT_BOXES = 1,
    UMBER_INSPECT_HEAT = 2,
    UMBER_INSPECT_LENSES = 4,
    UMBER_INSPECT_TOTALS = 8,
    UMBER_INSPECT_EVENTS = 16,
    UMBER_INSPECT_ALL = 31,
} umber_inspector_part;

typedef enum umber_inspector_heat {
    UMBER_HEAT_CPU = 0,
    UMBER_HEAT_GPU = 1,
} umber_inspector_heat;
#endif

typedef enum mzt_backend_pref {
    MZT_BACKEND_AUTO = 0,
    MZT_BACKEND_CPU,
    MZT_BACKEND_VULKAN,
} mzt_backend_pref;

typedef struct mzt_render_timings {
    double exec_start_ms;
    double sdl_ready_ms;
    double renderer_ready_ms;
    double first_frame_ms;
    double ipc_ready_ms;
    double first_meaningful_frame_ms;
    double vk_ready_ms;
    double vk_handoff_ms;
    double last_draw_ms;
    uint64_t frames_presented;
    uint64_t cpu_frames;
    uint64_t vk_frames;
} mzt_render_timings;

enum {
    MZT_RENDERER_MAX_IMAGES = 1600,
    MZT_RENDERER_COVER_BASE = 64,
    MZT_RENDERER_COVER_MAX = 1463,
};

typedef uint8_t *(*mzt_cover_rehydrate_fn)(void *ctx, uint32_t slot, int *out_w, int *out_h);

typedef struct mzt_renderer mzt_renderer;
typedef struct mzt_ui mzt_ui;
typedef struct mzt_studio_bridge mzt_studio_bridge;

double mzt_now_ms(void);
void mzt_format_wall_ts(char out[24]);

mzt_renderer *mzt_renderer_create(mzt_backend_pref pref, int width, int height,
                                  bool offscreen_only, bool hosted_offscreen, const char *font_override,
                                  const mzt_paths *paths,
                                  double exec_start_ms, char *why, size_t why_size);
void mzt_renderer_destroy(mzt_renderer *r);
/* Whether the graphics device or the window surface is gone for good. Nothing more is drawn. */
bool mzt_renderer_lost(const mzt_renderer *r);
/* Opens a new window of this size for a lost one. The window, the measuring core and the host all
 * change, and the wake callback is unset. Without a new window, only destroying R is valid. */
bool mzt_renderer_recover(mzt_renderer *r, int width, int height);
void mzt_renderer_set_verbose(mzt_renderer *r, bool verbose);

/* Starts async Vulkan initialization in MZT_BACKEND_AUTO after frame 0 is presented. */
void mzt_renderer_start_async_vulkan(mzt_renderer *r);

/* Checks if async Vulkan init finished and hands off rendering cleanly. Returns true on handoff. */
bool mzt_renderer_poll_handoff(mzt_renderer *r);

/* True while a started Vulkan init can still finish. A host window never hands off. */
bool mzt_renderer_handoff_pending(const mzt_renderer *r);

/* Waits up to timeout_ms for async Vulkan handoff in MZT_BACKEND_AUTO. */
bool mzt_renderer_wait_handoff(mzt_renderer *r, int timeout_ms);

/* Returns the Umber core handle for text measurement/ellipsize (never NULL on valid renderer). */
umber *mzt_renderer_measure_core(mzt_renderer *r);

/* Single-line shaped text hit-test, caret rect, and selection highlight rects across CPU and Vulkan. */
bool mzt_renderer_text_hit(mzt_renderer *r, const char *text, uint32_t length, float size,
                           int weight, uint32_t family, float x, umber_text_hit_result *out);
bool mzt_renderer_text_caret(mzt_renderer *r, const char *text, uint32_t length, float size,
                             int weight, uint32_t family, uint32_t byte_offset,
                             umber_text_caret_rect *out);
uint32_t mzt_renderer_text_selection_rects(mzt_renderer *r, const char *text, uint32_t length,
                                           float size, int weight, uint32_t family,
                                           uint32_t start_byte, uint32_t end_byte,
                                           umber_text_sel_rect *out_rects, uint32_t capacity);

SDL_Window *mzt_renderer_window(mzt_renderer *r);
void mzt_renderer_resize(mzt_renderer *r, int width, int height);
void mzt_renderer_size(const mzt_renderer *r, int *out_logical_w, int *out_logical_h,
                       int *out_pixel_w, int *out_pixel_h);
void mzt_renderer_scale(const mzt_renderer *r, float *out_scale_x, float *out_scale_y);
ush_geometry_snapshot mzt_renderer_geometry(const mzt_renderer *r);
bool mzt_renderer_begin_frame(mzt_renderer *r, ush_geometry_snapshot *out_geom);
void mzt_renderer_set_wake_callback(mzt_renderer *r, ush_host_wake_typed_fn fn, void *user_data);
bool mzt_renderer_service_host(mzt_renderer *r);
bool mzt_renderer_image_backpressured(const mzt_renderer *r);
bool mzt_renderer_studio_ready(const mzt_renderer *r);
double mzt_renderer_refresh_hz(const mzt_renderer *r);
void mzt_renderer_set_test_scale(mzt_renderer *r, float sx, float sy);
bool mzt_renderer_observe_window_event(mzt_renderer *r, const SDL_Event *ev, bool *out_needs_redraw);
bool mzt_renderer_is_drawable(const mzt_renderer *r);
bool mzt_renderer_has_pending_retry(const mzt_renderer *r);
bool mzt_renderer_last_was_busy(const mzt_renderer *r);
bool mzt_renderer_uses_render_thread(const mzt_renderer *r);
void mzt_renderer_set_hidden(mzt_renderer *r, bool hidden);
void mzt_renderer_poll_stats(mzt_renderer *r);
bool mzt_renderer_host_stats(const mzt_renderer *r, ush_host_stats *out_stats);
ush_host_config mzt_renderer_default_host_config(int width, int height, mzt_backend_pref pref);
struct ush_host;
struct umber_cpu;

umber_text_optics mzt_renderer_text_optics(const mzt_renderer *r);
int mzt_renderer_face_count(const mzt_renderer *r);
const umber_face *mzt_renderer_faces(const mzt_renderer *r, size_t *out_count);
struct ush_host *mzt_renderer_host(mzt_renderer *r);
umber_backend *mzt_renderer_vk_backend(mzt_renderer *r);
umber *mzt_renderer_vk_core(mzt_renderer *r);
struct umber_cpu *mzt_renderer_cpu(mzt_renderer *r);
#if MUZAITEN_UMBER_DEV_TOOLS
struct umber_cpu *mzt_renderer_studio_cpu(mzt_renderer *r);
#endif
bool mzt_renderer_captured_rgba(const mzt_renderer *r, const uint8_t **out_rgba, int *out_w, int *out_h);
bool mzt_renderer_last_record(const mzt_renderer *r, umber_record *out_rec);
const char *mzt_renderer_present_mode_name(const mzt_renderer *r);

/* Presents FRAME to window (if windowed) and/or captures RGBA into internal buffer if capture==true. */
bool mzt_renderer_draw(mzt_renderer *r, const umber_frame *frame, bool capture, bool is_meaningful);

/* Presents FRAME bound to a pre-captured geometry snapshot (enables pre-acquire stale-frame drop). */
bool mzt_renderer_draw_for_geometry(mzt_renderer *r, const umber_frame *frame,
                                    const ush_geometry_snapshot *geom,
                                    bool capture, bool is_meaningful);

/* Captures a clean pre-overlay frame (skipping pin/inspector overlays) into internal RGBA buffer. */
bool mzt_renderer_draw_clean(mzt_renderer *r, const umber_frame *frame, bool capture);

/* Uploads straight-RGBA8 image to slot (1..MZT_RENDERER_MAX_IMAGES) on CPU & Vulkan.
 * Non-volatile non-cover slots keep a CPU mirror for replay & UMBF; cover slots and
 * UMBER_IMAGE_VOLATILE slots omit the CPU mirror and rely on the registered rehydrator
 * or caller re-upload on loss. */
bool mzt_renderer_set_image(mzt_renderer *r, uint32_t slot, int w, int h, const uint8_t *rgba);

/* Uploads straight-RGBA8 image to slot with umber_image_flag hints (0 matches mzt_renderer_set_image). */
bool mzt_renderer_set_image_ex(mzt_renderer *r, uint32_t slot, int w, int h,
                               const uint8_t *rgba, uint32_t flags);

/* Uploads a cover-slot RGBA8 image without keeping a CPU mirror, using O(1) version dedup. */
bool mzt_renderer_set_cover_image(mzt_renderer *r, uint32_t slot, int w, int h,
                                  const uint8_t *rgba, uint64_t version);

/* Uploads a cover-slot RGBA8 image with umber_image_flag hints and O(1) version dedup. */
bool mzt_renderer_set_cover_image_ex(mzt_renderer *r, uint32_t slot, int w, int h,
                                     const uint8_t *rgba, uint64_t version, uint32_t flags);

/* Returns true if volatile slot SLOT was dropped by Vulkan on VRAM reclaim or device reset. */
bool mzt_renderer_image_was_lost(const mzt_renderer *r, uint32_t slot);

/* Drops an uploaded image slot from host/CPU/Vulkan and clears renderer metadata. */
void mzt_renderer_drop_image(mzt_renderer *r, uint32_t slot);

/* Registers on-demand cover/placeholder RGBA rehydration for backend replay and UMBF capture. */
void mzt_renderer_set_cover_rehydrator(mzt_renderer *r, mzt_cover_rehydrate_fn fn, void *ctx);

/* Read-only inspection of the image metadata (and CPU mirror RGBA for non-volatile slots).
 * Returns false if SLOT is empty or was reported lost via mzt_renderer_image_was_lost(). */
bool mzt_renderer_get_image(const mzt_renderer *r, uint32_t slot,
                            int *out_w, int *out_h, const uint8_t **out_rgba);

/* Attaches live UI & Umber Studio bridge for native overlay rendering (Studio + Inspector + Pins). */
void mzt_renderer_set_studio_hooks(mzt_renderer *r, const mzt_ui *ui, mzt_studio_bridge *studio);
void mzt_renderer_sync_studio_recording(mzt_renderer *r);
void mzt_renderer_set_inspector_parts(mzt_renderer *r, uint32_t parts, umber_inspector_heat heat);
void mzt_renderer_set_glass_mode(mzt_renderer *r, umber_glass mode);
void mzt_renderer_clear_glass_override(mzt_renderer *r);
void mzt_renderer_set_governor_enabled(mzt_renderer *r, bool enabled);
bool mzt_renderer_governor_enabled(const mzt_renderer *r);

/* Writes the most recently captured straight-RGBA frame to a PNG file via libpng. */
bool mzt_renderer_save_png(const mzt_renderer *r, const char *path, char *why, size_t why_size);

/* Writes the most recently captured straight-RGBA frame to a mathematically lossless JXL file via libjxl. */
bool mzt_renderer_save_jxl(const mzt_renderer *r, const char *path, char *why, size_t why_size);

/* Dispatches image capture by case-insensitive extension (.jxl -> lossless JXL, .png -> PNG). */
bool mzt_renderer_save_image(const mzt_renderer *r, const char *path, char *why, size_t why_size);

/* Writes FRAME as a standalone UMBF v4 capture file via libumber_autopsy. */
bool mzt_renderer_save_umbf(const mzt_renderer *r, const umber_frame *frame,
                            const mzt_ui *ui, const char *path, char *why, size_t why_size);

/* Human-readable active backend badge and detailed Vulkan device description. */
const char *mzt_renderer_badge(const mzt_renderer *r);
const char *mzt_renderer_device_desc(const mzt_renderer *r);
bool mzt_renderer_is_vulkan_active(const mzt_renderer *r);
bool mzt_renderer_is_wsi_active(const mzt_renderer *r);
bool mzt_renderer_is_wsi_vsync(const mzt_renderer *r);
bool mzt_renderer_is_offscreen(const mzt_renderer *r);
/* Accepted window submissions, excluding stale geometry and hidden-host no-ops. */
uint64_t mzt_renderer_window_submissions(const mzt_renderer *r);
void mzt_renderer_finish(mzt_renderer *r);
const mzt_render_timings *mzt_renderer_timings(const mzt_renderer *r);
void mzt_renderer_mark_ipc_ready(mzt_renderer *r);

#endif
