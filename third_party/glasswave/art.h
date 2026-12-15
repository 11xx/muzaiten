#ifndef GLASSWAVE_ART_H
#define GLASSWAVE_ART_H

#include <stdbool.h>
#include <stdint.h>

#include "glasswave.h"
#include "gpu.h"

typedef struct gw_art gw_art;

/* Synchronous mode renders fallback artwork inline for offscreen and probe paths.
 * Async mode installs an immediate palette placeholder and renders fallback sleeves
 * on a single background worker thread without per-frame allocations. */
gw_art *gw_art_open(bool synchronous);
void gw_art_close(gw_art *art);

/* Updates the 3x2 opaque RGBA8 atlas (GW_ART_W x GW_ART_H, slot 0 top-left) from frame.
 * Source image pointers are consumed synchronously and never retained after return.
 * Returns true on success. */
bool gw_art_update(gw_art *art, const gw_frame *frame);

/* Contiguous RGBA8 opaque atlas buffer owned by art, stable between gw_art_update calls. */
const uint8_t *gw_art_pixels(const gw_art *art);

/* Monotonic revision incremented only when visible atlas bytes change. */
uint64_t gw_art_revision(const gw_art *art);

/* True while any visible slot in the latest frame still awaits final artwork in the atlas. */
bool gw_art_pending(const gw_art *art);

#endif
