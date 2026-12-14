/* Private cross-TU definitions for libumber_cpu; never installed publicly. */
#ifndef UMBER_CPU_INTERNAL_H
#define UMBER_CPU_INTERNAL_H

#include "cpu.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb-ft.h>
#include <hb.h>

enum {
    CPU_GLYPH_CACHE_SLOTS = 2048,
};

typedef struct cpu_image_entry {
    int width;
    int height;
    uint8_t *rgba;
    void (*free_fn)(void *ctx, uint8_t *rgba);
    void *free_ctx;
} cpu_image_entry;

typedef struct cpu_face_entry {
    FT_Face ft_face;
    hb_font_t *hb_font;
    uint8_t *font_data;
    int family;
    int weight;
    uint16_t group;
    int default_load_flags;
    int current_px;
    float strike_scale;
} cpu_face_entry;

typedef struct cpu_glyph_entry {
    uint64_t key;
    bool used;
    bool is_color;
    bool embedded_bitmap;
    int width;
    int height;
    int left;
    int top;
    uint8_t *bitmap;
} cpu_glyph_entry;

struct umber_cpu {
    FT_Library ft;
    cpu_face_entry faces[UMBER_MAX_FACES];
    int face_count;
    hb_buffer_t *hb_buf;
    cpu_glyph_entry cache[CPU_GLYPH_CACHE_SLOTS];
    cpu_image_entry *images;
    uint32_t image_cap;
    umber_text_optics text_optics;
    bool text_quarter;
};

static inline float cpu_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline void cpu_unpack_rgba(uint32_t c, uint8_t out[4]) {
    out[0] = (uint8_t)(c & 0xFFu);
    out[1] = (uint8_t)((c >> 8) & 0xFFu);
    out[2] = (uint8_t)((c >> 16) & 0xFFu);
    out[3] = (uint8_t)((c >> 24) & 0xFFu);
}

static inline void cpu_blend_pixel(uint8_t *dst, uint8_t sr, uint8_t sg, uint8_t sb, uint32_t sa) {
    if (sa == 0u) {
        return;
    }
    if (sa >= 255u) {
        dst[0] = sr;
        dst[1] = sg;
        dst[2] = sb;
        dst[3] = 255u;
        return;
    }
    uint32_t inv = 255u - sa;
    dst[0] = (uint8_t)((sr * sa + dst[0] * inv + 127u) / 255u);
    dst[1] = (uint8_t)((sg * sa + dst[1] * inv + 127u) / 255u);
    dst[2] = (uint8_t)((sb * sa + dst[2] * inv + 127u) / 255u);
    uint32_t out_a = sa + (dst[3] * inv + 127u) / 255u;
    dst[3] = (uint8_t)(out_a > 255u ? 255u : out_a);
}

bool umber_cpu_priv_rect_bounds(const umber_frame *frame, uint16_t clip_idx, int w, int h, float fx0, float fy0,
                                float fx1, float fy1, int *x0, int *y0, int *x1, int *y1);
bool umber_cpu_priv_text_init(umber_cpu *c, const umber_face *faces, int face_count, char *why, size_t why_size);
void umber_cpu_priv_text_deinit(umber_cpu *c);
void umber_cpu_priv_draw_text(umber_cpu *c, uint8_t *rgba, int w, int h, const umber_frame *frame,
                              const umber_command *cmd);

#endif
