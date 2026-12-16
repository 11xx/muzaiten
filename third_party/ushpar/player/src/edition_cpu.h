#ifndef GW_EDITION_CPU_H
#define GW_EDITION_CPU_H

#include <stdint.h>

#include "scene.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Software edition renderers targeting opaque straight RGBA8 sRGB buffers in
 * top-left pixel order (w * h * 4 bytes). All inputs are borrowed for the call
 * duration only; calls are stateless, reentrant, allocate no heap memory, and
 * ignore non-positive dimensions or null required pointers safely. */

/* Paint the full opaque dark cosmic sky with artwork-colored volumetric woven
 * aurora sheets, silk filaments, starfield, stardust, and framed orbital ring
 * driven by scene uniforms params[128..135]. */
void gw_soft_aurora(int w, int h, const gw_uniforms *u, uint8_t *out);

/* Paint only inside the hero square params[GW_MAIN_ART] clipped to [0..w)x[0..h):
 * dark brushed aluminum plinth, rotating 33 RPM vinyl platter with center-print
 * label sampled from atlas slot 0, articulated tonearm, and cyan/amber stereo VU.
 * A null atlas renders a procedural center label fallback. */
void gw_soft_groove(int w, int h, const gw_uniforms *u, const uint8_t *atlas, uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif
