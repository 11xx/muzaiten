#ifndef GW_TUNING_H
#define GW_TUNING_H
#include "glasswave.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Multipliers are in [0,2]. Motion changes the ambient rate, response
 * changes the gain on sound-driven displacement independently. */
typedef struct gw_material {
    float water, reflection, caustics, motion, amber, edge, tint, lens, response;
} gw_material;
#ifdef __cplusplus
#define GW_DEFAULT_MATERIAL gw_material{1, 1, 1, 1, 1, 1, 1, 1, 1}
#else
#define GW_DEFAULT_MATERIAL ((gw_material){1, 1, 1, 1, 1, 1, 1, 1, 1})
#endif
typedef enum gw_kind {
    GW_BACKGROUND,
    GW_WATER,
    GW_WAVE,
    GW_CRYSTAL,
    GW_ORB,
    GW_BEAD,
    GW_COVER,
    GW_LABEL,
    GW_BUTTON
} gw_kind;
typedef struct gw_target {
    uint64_t id;
    gw_kind kind;
    gw_box box;
    char label[96];
} gw_target;
/* Picking uses the last completed frame in physical pixels. Card IDs
 * are local annotation anchors and convey no playback authority. */
bool gw_pick(const gw_view *v, float x, float y, gw_target *out);
bool gw_resolve(const gw_view *v, uint64_t id, gw_target *out);
void gw_tune(gw_view *v, const gw_material *m, bool frozen);
/* Re-render the clean scene for a pin. The caller supplies a w*h RGBA8
 * buffer matching the completed frame. No Studio overlays are included. */
bool gw_capture(gw_view *v, uint8_t *rgba, int w, int h);
/* The overlay is borrowed for the next draw only. A revision identifies identical pixels. */
void gw_overlay(gw_view *v, const uint8_t *rgba, int width, int height, uint64_t revision);
void gw_cancel_input(gw_view *v);

#ifdef __cplusplus
}
#endif
#endif
