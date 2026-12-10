/* Async cropped 72x48 thumbnail state machine, crop-intersecting CRC32 dirty detector
 * directly over umber_frame commands, and pure C11 bilinear aspect-fit + unpremultiply scaler. */
#ifndef UMBER_STUDIO_THUMB_H
#define UMBER_STUDIO_THUMB_H

#include "umber.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct umber_studio_thumb umber_studio_thumb;

enum {
    UMBER_STUDIO_THUMB_WIDTH = 72,
    UMBER_STUDIO_THUMB_HEIGHT = 48,
    UMBER_STUDIO_THUMB_INTERVAL_MS = 200,
    UMBER_STUDIO_THUMB_POLL_TIMEOUT_MS = 40,
};

typedef struct umber_studio_thumb_crop {
    uint64_t seq;
    uint64_t key;
    int32_t x, y, w, h;
} umber_studio_thumb_crop;

typedef struct umber_studio_thumb_pixels {
    uint64_t seq;
    int width, height;
    uint32_t rgba[UMBER_STUDIO_THUMB_WIDTH * UMBER_STUDIO_THUMB_HEIGHT];
} umber_studio_thumb_pixels;

/* Opens and closes a caller-owned async cropped thumbnail state machine. */
umber_studio_thumb *umber_studio_thumb_open(void);
void umber_studio_thumb_close(umber_studio_thumb *th);
void umber_studio_thumb_reset(umber_studio_thumb *th);

/* Sets thumbnail target (wanted: 0=none, 1=empty, 2=crop); returns 1 if target changed. */
int umber_studio_thumb_set_target(umber_studio_thumb *th, int wanted, uint64_t key, umber_rect logical_rect);
void umber_studio_thumb_mark_dirty(umber_studio_thumb *th);
/* Suppresses capture readbacks while a value drag gesture is active and re-arms on release. */
void umber_studio_thumb_set_suppressed(umber_studio_thumb *th, int suppressed);
/* Schedules a clean trailing recapture after transient highlight flashes expire. */
void umber_studio_thumb_set_flash(umber_studio_thumb *th, uint64_t flash_until_ms, int flash_active);

/* Returns -1 if not due, 0 if due now, or positive milliseconds until next scheduled capture. */
int umber_studio_thumb_due_ms(umber_studio_thumb *th, int studio_active, uint64_t now_ms);

/* Computes crop-intersecting CRC32 over FRAME commands (expanding SHADOW/MATERIAL/LENS by 4*reach). */
uint32_t umber_studio_thumb_hash_frame(const umber_frame *frame, umber_rect crop_px, uint32_t backdrop_rev,
                                       const float *backdrop_pan3);

/* Evaluates crop bounds and paint hash; returns 1 and writes OUT_REQ when a capture is due now. */
int umber_studio_thumb_prepare(umber_studio_thumb *th, int studio_active, const umber_frame *frame,
                               const umber_rect *canvas_px, umber_rect bounds_px, float scale, uint32_t backdrop_rev,
                               const float *backdrop_pan3, uint64_t now_ms, umber_studio_thumb_crop *out_req);

void umber_studio_thumb_begin(umber_studio_thumb *th, uint64_t seq, uint64_t now_ms);
void umber_studio_thumb_cancel(umber_studio_thumb *th, uint64_t seq);
/* Handles UMBER_RECORD_SKIPPED ownership retention (cancels pending capture and marks dirty). */
int umber_studio_thumb_on_record_flags(umber_studio_thumb *th, uint64_t seq, uint32_t record_flags);
int umber_studio_thumb_accepts(const umber_studio_thumb *th, const umber_studio_thumb_pixels *pixels);
int umber_studio_thumb_finish(umber_studio_thumb *th, const umber_studio_thumb_pixels *pixels, uint64_t now_ms);

/* Non-blocking umber_target_done() poll with 40 ms timeout and automatic retry on expiry. */
int umber_studio_thumb_poll_target(umber_studio_thumb *th, umber_target *target, int32_t crop_x, int32_t crop_y,
                                   int32_t crop_w, int32_t crop_h, uint64_t now_ms);

/* Copies latest accepted pixels into OUT_PIXELS and writes monotonic revision; returns 1 if valid. */
int umber_studio_thumb_pixels_get(const umber_studio_thumb *th, umber_studio_thumb_pixels *out_pixels,
                                  uint64_t *out_revision);

/* Pure C11 bilinear aspect-fit scaler into 72x48 zero-padded buffer with optional unpremultiply. */
int umber_studio_thumb_scale_rgba(const uint8_t *src_rgba, int src_w, int src_h, int src_stride, int32_t crop_x,
                                  int32_t crop_y, int32_t crop_w, int32_t crop_h, int premultiplied,
                                  umber_studio_thumb_pixels *out);

#ifdef __cplusplus
}
#endif

#endif
