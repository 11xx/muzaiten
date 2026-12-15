#ifndef GW_GPU_H
#define GW_GPU_H
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

/* Hosts use complete square cover tiers. The mobile harness keeps a smaller atlas. */
#ifndef GW_ART_SIDE_PX
#define GW_ART_SIDE_PX 512
#endif
enum {
    GW_PARAMS = 120,
    GW_FINS = 190,
    GW_LAYERS = 3,
    GW_ART_SIDE = GW_ART_SIDE_PX,
    GW_ART_W = 3 * GW_ART_SIDE,
    GW_ART_H = 2 * GW_ART_SIDE
};
typedef struct gw_uniforms {
    float params[GW_PARAMS][4];
    float fins[GW_LAYERS][GW_FINS][4];
} gw_uniforms;
typedef struct gw_gpu gw_gpu;

/* A null window selects a synchronous offscreen target. The caller owns window and source memory.
 * Top-left origin. Tightly packed RGBA8 UNORM for both samplers, premultiplied alpha on overlay only. */
gw_gpu *gw_gpu_open(SDL_Window *window);
/* A borrowed device remains alive across independent window lifetimes. */
gw_gpu *gw_gpu_open_on(SDL_Window *window, SDL_GPUDevice *device);
void gw_gpu_close(gw_gpu *gpu);
/* First draw supplies both images. A changed revision replaces its whole image. The overlay has w*h pixels.
 * Art has GW_ART_W * GW_ART_H pixels. NULL pointers require a matching resident revision.
 * Offscreen output, when requested, has w*h RGBA8 pixels. The offscreen path always waits for completion. */
bool gw_gpu_draw(gw_gpu *gpu, int w, int h, const gw_uniforms *scene, const uint8_t *overlay, uint64_t overlay_revision,
                 const uint8_t *art, uint64_t art_revision, uint8_t *out);
/* Like gw_gpu_draw, except a non-NULL in-bounds dirty rectangle uploads only that subregion of the full w*h
 * overlay when the previous overlay revision is resident at the same size and overlay_revision == prev + 1.
 * NULL, nonconsecutive revisions, unresident state, size changes, or invalid rectangles upload the full overlay. */
bool gw_gpu_draw_region(gw_gpu *gpu, int w, int h, const gw_uniforms *scene, const uint8_t *overlay,
                        uint64_t overlay_revision, const uint8_t *art, uint64_t art_revision, uint8_t *out,
                        const SDL_Rect *dirty);
bool gw_gpu_capture(gw_gpu *g, int w, int h, const gw_uniforms *u, const uint8_t *labels, const uint8_t *art,
                    uint8_t *rgba);
#endif
