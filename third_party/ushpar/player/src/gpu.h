#ifndef GW_GPU_H
#define GW_GPU_H
#include <stdbool.h>
#include <stdint.h>

#include <SDL3/SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Hosts use complete square cover tiers. The mobile harness keeps a smaller atlas. */
#ifndef GW_ART_SIDE_PX
#define GW_ART_SIDE_PX 512
#endif
enum {
    GW_PARAMS = 192,
    GW_BACKDROP_SCALE = 69,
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
typedef struct gw_gpu_pool gw_gpu_pool;
typedef bool (*gw_gpu_fallback)(int w, int h, const gw_uniforms *scene, const uint8_t *overlay, const uint8_t *art,
                                uint8_t *rgba);
typedef struct gw_gpu_stats {
    uint64_t draws;
    uint64_t backdrop_renders;
    uint64_t backdrop_reuses;
    uint64_t copy_only;
} gw_gpu_stats;

/* A null window selects a synchronous offscreen target. The caller owns window and source memory.
 * Top-left origin. Tightly packed RGBA8 UNORM for both samplers, premultiplied alpha on overlay only. */
gw_gpu *gw_gpu_open(SDL_Window *window);
/* A borrowed device remains alive across independent window lifetimes. */
gw_gpu *gw_gpu_open_on(SDL_Window *window, SDL_GPUDevice *device);
/* A pool borrows one device and caches pipelines for one SDR swapchain format. Serialize all public
 * calls on the window thread. Close all dependent views before closing the pool and then the device.
 * Pool close joins the compiler and can wait for a driver call in progress. */
gw_gpu_pool *gw_gpu_pool_open(SDL_GPUDevice *device);
void gw_gpu_pool_close(gw_gpu_pool *pool);
/* The live path requires a window and an RGBA8 painter. Supply both images through the first native draw.
 * A NULL pool selects a private pool joined at view close. A NULL device requires a NULL pool.
 * The painter runs on the caller thread and must remain callable until close. */
gw_gpu *gw_gpu_open_live(SDL_Window *window, SDL_GPUDevice *device, gw_gpu_pool *pool, gw_gpu_fallback paint);
/* A synchronous replay borrows a ready parent's pipelines and device. Close it before its parent. */
gw_gpu *gw_gpu_open_replay(const gw_gpu *parent);
/* Backend of the current frame, stable across worker completion. False for software and NULL. */
bool gw_gpu_ready(const gw_gpu *gpu);
/* True when the last draw submitted a complete target. A successful upload
 * with no available window image leaves this false. */
bool gw_gpu_submitted(const gw_gpu *gpu);
/* Poll on the host's ordinary visible ticks to redraw a paused frame when a requested pipeline becomes available. */
bool gw_gpu_redraw(const gw_gpu *gpu);
void gw_gpu_close(gw_gpu *gpu);
SDL_GPUDevice *gw_gpu_device(const gw_gpu *gpu);
/* Scale the optical backdrop only. Valid factors are 1 (default), .75 and .5. Failure preserves the current scale.
 * Draw and capture keep native dimensions and use the selected scale until the next successful change.
 * Live views return false while adaptive pipelines compile. Retry before each draw while the tier is wanted. */
bool gw_gpu_set_scale(gw_gpu *gpu, float scale);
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
/* Copy cumulative render counters since open or the last reset. NULL gpu or out returns false. */
bool gw_gpu_read_stats(const gw_gpu *gpu, gw_gpu_stats *out);
void gw_gpu_reset_stats(gw_gpu *gpu);

#ifdef __cplusplus
}
#endif
#endif
