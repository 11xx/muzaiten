/* umber's WebGPU backend for wasm32-wasi, paired with web/umber-webgpu.mjs.
 * Never blocks for GPU work; see DEVELOPMENT.md for async settle() and error holding. */
#ifndef UMBER_WEBGPU_H
#define UMBER_WEBGPU_H

#include "umber.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Opens the WebGPU backend on the JS bridge's device (one open backend per bridge).
 * Returns NULL and writes WHY (non-NULL when why_size > 0) on failure. */
umber_backend *umber_webgpu_open(char *why, size_t why_size);

/* Returns a description of B's adapter, timestamp support and lens mode. */
const char *umber_webgpu_describe(umber_backend *b);

/* Returns why B declined glass lenses (falling back), or NULL if glass is active. */
const char *umber_webgpu_declined(umber_backend *b);

/* Returns B's last error message, or "" if none; valid until the next call on B. */
const char *umber_webgpu_error(umber_backend *b);

/* Creates a canvas-presenting target of W x H pixels for CANVAS from UmberWebGPU.canvas().
 * Returns NULL and writes WHY (non-NULL when why_size > 0) on failure. */
umber_target *umber_webgpu_canvas_target(umber_backend *b, uint32_t canvas, int w, int h, char *why, size_t why_size);

#ifdef __cplusplus
}
#endif

#endif
