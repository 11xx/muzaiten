#pragma once

#include <umber/studio.h>

typedef struct mzt_now_canvas mzt_now_canvas;

/* Share a canvas across the view's tools for the lifetime of its overlay texture. */
mzt_now_canvas *mzt_now_canvas_create(const struct umber_face *faces, size_t count);
void mzt_now_canvas_destroy(mzt_now_canvas *c);

/* Record in device pixels. Text and clips are copied during each callback. */
const umber_studio_canvas_ops *mzt_now_canvas_begin(mzt_now_canvas *c, int w, int h);

/* Borrow tightly packed premultiplied RGBA8 until the next begin, or NULL on failure. */
const uint8_t *mzt_now_canvas_finish(mzt_now_canvas *c);

/* Per-canvas revision of the last successful raster, starting at one. */
uint64_t mzt_now_canvas_revision(const mzt_now_canvas *c);
