#ifndef GW_LOUPE_H
#define GW_LOUPE_H

#include <stdbool.h>
#include <stdint.h>

#include "gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Physical crystal magnifier and machined rotary knob overlay operating on
 * opaque RGBA8 buffers in top-left pixel order (w * h * 4 bytes). Inputs are
 * borrowed for the call duration only; calls are stateless, reentrant, allocate
 * no heap memory, and ignore non-positive dimensions or null pointers safely. */

/* Apply up to 4 magnifying crystals (params[141..148]) and 4 machined knobs
 * (params[149..156]) in place sequentially after artwork and before labels.
 * Returns immediately with zero pixel writes when both counts in params[140]
 * are zero or non-finite. */
void gw_loupe(int w, int h, const gw_uniforms *u, uint8_t *rgba);

/* Evaluate the composed crystal sightline warp for native pixel (px, py),
 * matching GPU loupePoint(). Returns true when any crystal displaced the point;
 * otherwise writes (px, py) unchanged and returns false. */
bool gw_loupe_point(const gw_uniforms *u, float px, float py, float *out_x, float *out_y);

#ifdef __cplusplus
}
#endif

#endif
