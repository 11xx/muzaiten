#ifndef MZT_NOW_CANVAS_H
#define MZT_NOW_CANVAS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if !defined(MUZAITEN_UMBER_DEV_TOOLS) || MUZAITEN_UMBER_DEV_TOOLS
#include <umber/studio.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct umber_face;
typedef struct umber_studio_canvas_ops umber_studio_canvas_ops;
typedef struct mzt_now_canvas mzt_now_canvas;

enum { MZT_NOW_CANVAS_THUMBNAILS = 4 };

/* Share a canvas across the view's tools for the lifetime of its overlay texture. */
mzt_now_canvas *mzt_now_canvas_create(const struct umber_face *faces, size_t count);
void mzt_now_canvas_destroy(mzt_now_canvas *c);

/* Record in device pixels. Text and clips are copied during each callback. */
const umber_studio_canvas_ops *mzt_now_canvas_begin(mzt_now_canvas *c, int w, int h);

/* The ops returned by begin accept straight RGBA8 thumbnails in one-based slots.
   Pixels are copied during upload and remain until replacement or destroy. */
bool mzt_now_canvas_upload(const umber_studio_canvas_ops *ops, uint32_t slot, int w, int h, const uint8_t *rgba);
float mzt_now_canvas_measure(const umber_studio_canvas_ops *ops, const char *utf8, float size, int weight);

/* Mark a final pass of transient highlights. Canvas-backed sinks can reuse
   the preceding pixels when hover and keyboard focus change. */
void mzt_now_canvas_highlights(const umber_studio_canvas_ops *ops);

/* Borrow tightly packed premultiplied RGBA8 until the next begin, or NULL on failure. */
const uint8_t *mzt_now_canvas_finish(mzt_now_canvas *c);

/* Per-canvas revision of the last successful raster, starting at one. */
uint64_t mzt_now_canvas_revision(const mzt_now_canvas *c);

#ifdef __cplusplus
}
#endif
#endif
