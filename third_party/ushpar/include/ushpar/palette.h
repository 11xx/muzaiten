#ifndef USP_PALETTE_H
#define USP_PALETTE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Colors are linear sRGB triples in [0, 1]. Input pixel buffers are straight
   8-bit sRGB RGBA borrowed for the call; zero stride means tightly packed
   (width * 4 bytes). Output remains unchanged on failure. Calls are
   deterministic, reentrant, and perform no heap allocation. */

typedef struct usp_palette {
    float dusk[3];
    float warm[3];
    float cool[3];
    float glint[3];
    float chroma;
    float warmth;
    float luminance;
    float coverage;
    bool monochrome;
} usp_palette;

/* Returns a neutral charcoal-dusk fallback palette in linear sRGB. */
usp_palette usp_palette_default(void);

/* Derives an art-directed four-tone light palette from an RGBA8 image.
   Returns false when rgba or out is null, dimensions are non-positive, or
   stride is nonzero and smaller than one row. Fully transparent images succeed
   with coverage zero and the default charcoal palette. */
bool usp_palette_from_rgba(const uint8_t *rgba, int width, int height, size_t stride, usp_palette *out);

#ifdef __cplusplus
}
#endif
#endif
