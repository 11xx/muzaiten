#ifndef MUZAITEN_RENDER_CPU_H
#define MUZAITEN_RENDER_CPU_H

#include <umber.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct mzt_cpu_raster mzt_cpu_raster;

mzt_cpu_raster *mzt_cpu_raster_create(const umber_face *faces, int face_count, char *why, size_t why_size);
void mzt_cpu_raster_destroy(mzt_cpu_raster *r);

/* Uploads straight-alpha RGBA8888 pixels to image slot (1..256), copying RGBA. */
bool mzt_cpu_raster_set_image(mzt_cpu_raster *r, uint32_t slot, int w, int h, const uint8_t *rgba);

/* Rasterizes FRAME into straight-alpha RGBA8888 target buffer (w * h * 4 bytes, R low). */
bool mzt_cpu_raster_draw(mzt_cpu_raster *r, const umber_frame *frame, uint8_t *rgba, int w, int h);

/* Shaped single-line text geometry matching CPU rasterization. */
bool mzt_cpu_raster_text_hit(mzt_cpu_raster *r, const char *text, uint32_t length, float size,
                             int weight, uint32_t family, float x, umber_text_hit_result *out);
bool mzt_cpu_raster_text_caret(mzt_cpu_raster *r, const char *text, uint32_t length, float size,
                               int weight, uint32_t family, uint32_t byte_offset,
                               umber_text_caret_rect *out);
uint32_t mzt_cpu_raster_text_selection_rects(mzt_cpu_raster *r, const char *text, uint32_t length,
                                             float size, int weight, uint32_t family,
                                             uint32_t start_byte, uint32_t end_byte,
                                             umber_text_sel_rect *out_rects, uint32_t capacity);

#endif
