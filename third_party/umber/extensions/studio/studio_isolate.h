/* Component isolation workbench controls, 8 procedural pre-lens backdrops, atomic-refcounted
 * immutable backdrop command buffers, resident texture helper, and pass telemetry HUD. */
#ifndef UMBER_STUDIO_ISOLATE_H
#define UMBER_STUDIO_ISOLATE_H

#include "studio.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct umber_studio_isolate umber_studio_isolate;
typedef struct umber_studio_backdrop umber_studio_backdrop;
typedef struct umber_studio_backdrop_cache umber_studio_backdrop_cache;

enum {
    UMBER_STUDIO_STRIPE_PERIOD = 72,
    UMBER_STUDIO_TILE_X_PERIOD = 144,
    UMBER_STUDIO_TILE_Y_PERIOD = 96,
    UMBER_STUDIO_BACKDROP_COUNT = 8,
};

typedef enum umber_studio_iso_zoom {
    UMBER_STUDIO_ZOOM_1X = 0,
    UMBER_STUDIO_ZOOM_2X = 1,
    UMBER_STUDIO_ZOOM_3X = 2,
} umber_studio_iso_zoom;

typedef enum umber_studio_iso_state {
    UMBER_STUDIO_STATE_LIVE = 0,
    UMBER_STUDIO_STATE_REST = 1,
    UMBER_STUDIO_STATE_HOVER = 2,
    UMBER_STUDIO_STATE_PRESSED = 3,
    UMBER_STUDIO_STATE_SELECTED = 4,
    UMBER_STUDIO_STATE_DISABLED = 5,
} umber_studio_iso_state;

typedef enum umber_studio_iso_appearance {
    UMBER_STUDIO_APPEAR_LIVE = 0,
    UMBER_STUDIO_APPEAR_LIGHT = 1,
    UMBER_STUDIO_APPEAR_DARK = 2,
} umber_studio_iso_appearance;

typedef enum umber_studio_iso_backdrop {
    UMBER_STUDIO_BG_SOFT_CHECKER = 0,
    UMBER_STUDIO_BG_CHECKER = 1,
    UMBER_STUDIO_BG_GRID = 2,
    UMBER_STUDIO_BG_BARS = 3,
    UMBER_STUDIO_BG_TYPOGRAPHY = 4,
    UMBER_STUDIO_BG_SCROLLING = 5,
    UMBER_STUDIO_BG_DARK = 6,
    UMBER_STUDIO_BG_LIGHT = 7,
} umber_studio_iso_backdrop;

typedef struct umber_studio_backdrop_pan {
    float stripe_x;
    float tile_x;
    float tile_y;
} umber_studio_backdrop_pan;

/* Isolation workbench state lifecycle and controls. */
umber_studio_isolate *umber_studio_isolate_open(void);
void umber_studio_isolate_close(umber_studio_isolate *iso);
void umber_studio_isolate_reset(umber_studio_isolate *iso);

void umber_studio_isolate_set_active(umber_studio_isolate *iso, int active);
int umber_studio_isolate_active(const umber_studio_isolate *iso);
void umber_studio_isolate_set_zoom(umber_studio_isolate *iso, int zoom);
int umber_studio_isolate_zoom(const umber_studio_isolate *iso);
float umber_studio_isolate_zoom_scale(const umber_studio_isolate *iso);
void umber_studio_isolate_pan_by(umber_studio_isolate *iso, float dx, float dy);
void umber_studio_isolate_pan_reset(umber_studio_isolate *iso);
void umber_studio_isolate_pan_get(const umber_studio_isolate *iso, float *out_x, float *out_y);
void umber_studio_isolate_set_state(umber_studio_isolate *iso, int state);
int umber_studio_isolate_state(const umber_studio_isolate *iso);
void umber_studio_isolate_set_appearance(umber_studio_isolate *iso, int appearance);
int umber_studio_isolate_appearance(const umber_studio_isolate *iso);
void umber_studio_isolate_set_high_contrast(umber_studio_isolate *iso, int hc);
int umber_studio_isolate_high_contrast(const umber_studio_isolate *iso);
void umber_studio_isolate_set_backdrop(umber_studio_isolate *iso, int backdrop);
int umber_studio_isolate_backdrop(const umber_studio_isolate *iso);
void umber_studio_isolate_set_playing(umber_studio_isolate *iso, int playing);
int umber_studio_isolate_playing(const umber_studio_isolate *iso);
void umber_studio_isolate_set_overlays(umber_studio_isolate *iso, int show_boxes, int show_passes);
void umber_studio_isolate_overlays(const umber_studio_isolate *iso, int *show_boxes, int *show_passes);
/* Advances scrolling backdrop animation by DT_SECONDS when playing is enabled. */
void umber_studio_isolate_tick(umber_studio_isolate *iso, float dt_seconds);

/* Backdrop naming and procedural miniature swatch strip (1x8 or 2x4 + caption bar). */
const char *umber_studio_backdrop_name(int kind);
const char *umber_studio_backdrop_label(int kind);
int umber_studio_backdrop_from_name(const char *name);
int umber_studio_isolate_swatch_layout(float x, float y, float avail_w, float density,
                                       umber_rect out_swatches[UMBER_STUDIO_BACKDROP_COUNT],
                                       umber_rect *out_caption_rect, int *out_cols, int *out_rows);
float umber_studio_isolate_draw_swatches(const umber_studio_isolate *iso, umber_studio_ctx *st,
                                         const umber_studio_canvas_ops *ops, float x, float y, float avail_w,
                                         float density, int focused_index);

/* Atomic-refcounted immutable pre-lens backdrop command buffer. */
umber_studio_backdrop *umber_studio_backdrop_build(int kind, float stage_w, float stage_h, float pan_x, float pan_y,
                                                   uint32_t font_family, uint32_t revision, int max_commands);
umber_studio_backdrop *umber_studio_backdrop_retain(umber_studio_backdrop *bg);
void umber_studio_backdrop_release(umber_studio_backdrop *bg);
uint32_t umber_studio_backdrop_revision(const umber_studio_backdrop *bg);
int umber_studio_backdrop_count(const umber_studio_backdrop *bg);
int umber_studio_backdrop_stripes(const umber_studio_backdrop *bg);
void umber_studio_backdrop_size(const umber_studio_backdrop *bg, float *out_w, float *out_h);
int umber_studio_backdrop_command(const umber_studio_backdrop *bg, int index, umber_command *out_cmd);
umber_command umber_studio_backdrop_scale_cmd(umber_command cmd, float scale, float ox, float oy, uint16_t clip);
int umber_studio_backdrop_visible(const umber_studio_backdrop *bg, umber_studio_backdrop_pan pan, int index,
                                  umber_command *out_cmd);
umber_studio_backdrop_pan umber_studio_backdrop_scroll_phase(float pan_x, float pan_y);
/* Unpremultiplies and bleeds RGB into 1-texel transparent fringes for filtered scrolling tiles. */
void umber_studio_backdrop_bleed_fringe(uint8_t *rgba, int w, int h);

/* Resident pre-lens texture cache emitting 1 static or 2 scrolling UMBER_IMAGE commands. */
umber_studio_backdrop_cache *umber_studio_backdrop_cache_open(uint32_t static_ref, uint32_t stripes_ref,
                                                              uint32_t tiles_ref);
void umber_studio_backdrop_cache_close(umber_studio_backdrop_cache *cache, umber *g);
int umber_studio_backdrop_cache_emit(umber_studio_backdrop_cache *cache, umber *g, umber_backend *backend,
                                     umber_studio_backdrop *bg, umber_studio_backdrop_pan pan, float scale, float x,
                                     float y, uint16_t clip, umber_command *out_cmds, int out_cap);

/* Formats pass, lens, and CPU/GPU diagnostics HUD lines from umber_record and umber_diagnostics. */
int umber_studio_isolate_format_telemetry(const umber_record *rec, const umber_diagnostics *diag,
                                          const char *glass_tier, int backdrop_cmds, int elem_cmds, char lines[][128],
                                          int max_lines);

#ifdef __cplusplus
}
#endif

#endif
