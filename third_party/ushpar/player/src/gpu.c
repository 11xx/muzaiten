#include "gpu.h"

#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t glass_vert[] = {
#include "glass_vert.inc"
};

static const uint32_t glass_frag[] = {
#include "glass_frag.inc"
};

static const uint32_t backdrop_frag[] = {
#include "backdrop_frag.inc"
};

static const uint32_t resolve_frag[] = {
#include "resolve_frag.inc"
};

static const SDL_GPUTextureFormat backdrop_format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
static const SDL_GPUTextureUsageFlags backdrop_usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;

enum {
    GW_ART_BYTES = GW_ART_W * GW_ART_H * 4,
    GW_FOLD_START = 24,
    GW_FOLD_COUNT = 40,
    GW_MODES_START = 72,
    GW_MODES_COUNT = 48,
    /* Hero text shields, local optics and moving queue cards are resolved at native size. */
    GW_BACKDROP_EXT_START = 163,
    GW_BACKDROP_EXT_COUNT = GW_PARAMS - GW_BACKDROP_EXT_START,
};

typedef enum backdrop_kind {
    BACKDROP_GLASS = 0,
    BACKDROP_PRINT,
    BACKDROP_AURORA,
} backdrop_kind;

typedef struct backdrop_key {
    int w;
    int h;
    uint32_t backdrop_w;
    uint32_t backdrop_h;
    uint32_t scale_quarters;
    backdrop_kind kind;
    uint64_t art_revision;
    float size[4];
    float style;
    float lens_x;
    float light[3][4];
    float optics_flags[4];
    float ext[GW_BACKDROP_EXT_COUNT][4];
    union {
        struct {
            float progress;
            float wave_box[4];
            float track_box[4];
            float play_box[4];
            float footer_y;
            float line_y;
            float lens_yz[2];
            float available;
            float fold[GW_FOLD_COUNT][4];
            float surface[3];
            float amber, finish;
            float contact_zw[2];
            float modes[GW_MODES_COUNT][4];
            float fins[GW_LAYERS][GW_FINS][4];
        } glass;
        struct {
            float main_art[4];
            float tint;
        } print;
        struct {
            float main_art[4];
            float aurora[6][4];
        } aurora;
    } data;
} backdrop_key;

static_assert(GW_LAYERS * GW_FINS == 570, "scene fins count");
static_assert(offsetof(gw_uniforms, params) == 0 && offsetof(gw_uniforms, fins) == (size_t)GW_PARAMS * 16u &&
                  sizeof(gw_uniforms) == (size_t)(GW_PARAMS + GW_LAYERS * GW_FINS) * 16u,
              "scene std140 layout");

typedef enum pipeline_state {
    COLD,
    FAILED,
    NATIVE,
    NATIVE_ONLY,
    ADAPTIVE,
} pipeline_state;

struct gw_gpu_pool {
    SDL_GPUDevice *device;
    SDL_GPUTextureFormat target_format;
    SDL_GPUGraphicsPipeline *pipeline;
    SDL_GPUGraphicsPipeline *backdrop_pipeline;
    SDL_GPUGraphicsPipeline *resolve_pipeline;
    SDL_Thread *worker;
    SDL_Semaphore *request;
    _Atomic(pipeline_state) state;
    atomic_bool closing;
    bool requested;
    bool configured;
};

struct gw_gpu {
    SDL_Window *window;
    SDL_GPUDevice *device;
    gw_gpu_pool *pool;
    gw_gpu_fallback paint;
    bool owns_pool;
    bool ready;
    bool request_scale;
    bool await_scale;
    SDL_GPUTexture *backdrop;
    uint32_t backdrop_w;
    uint32_t backdrop_h;
    uint32_t scale_quarters;
    SDL_GPUSampler *sampler;
    SDL_GPUTexture *art;
    SDL_GPUTexture *overlay;
    SDL_GPUTransferBuffer *overlay_upload;
    SDL_GPUTransferBuffer *dirty_upload;
    SDL_GPUTexture *output;
    SDL_GPUTransferBuffer *download;
    SDL_GPUFence *overlay_fences[4];
    uint32_t dirty_upload_bytes;
    int overlay_w;
    int overlay_h;
    int output_w;
    int output_h;
    uint64_t art_revision;
    uint64_t overlay_revision;
    uint8_t overlay_fence_count;
    bool borrowed;
    bool art_resident;
    bool overlay_resident;
    bool backdrop_valid, submitted;
    backdrop_key cached_backdrop;
    gw_gpu_stats stats;
};

typedef struct draw_plan {
    int w;
    int h;
    uint32_t bytes;
    SDL_Rect upload_rect;
    uint32_t upload_bytes;
    uint64_t overlay_revision;
    uint64_t art_revision;
    bool need_art;
    bool need_overlay;
    bool overlay_resize;
    bool overlay_partial;
    bool want_present;
} draw_plan;

static SDL_GPUGraphicsPipeline *create_pipeline(SDL_GPUDevice *device, SDL_GPUTextureFormat format,
                                                const uint32_t *code, size_t code_bytes, uint32_t samplers) {
    SDL_GPUShaderCreateInfo vertex = {
        .code = (const Uint8 *)glass_vert,
        .code_size = sizeof glass_vert,
        .entrypoint = "main",
        .format = SDL_GPU_SHADERFORMAT_SPIRV,
        .stage = SDL_GPU_SHADERSTAGE_VERTEX,
    };
    SDL_GPUShaderCreateInfo fragment = {
        .code = (const Uint8 *)code,
        .code_size = code_bytes,
        .entrypoint = "main",
        .format = SDL_GPU_SHADERFORMAT_SPIRV,
        .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
        .num_samplers = samplers,
        .num_uniform_buffers = GW_LAYERS + 1,
    };
    SDL_GPUShader *vs = SDL_CreateGPUShader(device, &vertex);
    if (!vs) {
        return NULL;
    }
    SDL_GPUShader *fs = SDL_CreateGPUShader(device, &fragment);
    if (!fs) {
        SDL_ReleaseGPUShader(device, vs);
        return NULL;
    }
    SDL_GPUColorTargetDescription target = {
        .format = format,
    };
    SDL_GPUGraphicsPipelineCreateInfo info = {
        .vertex_shader = vs,
        .fragment_shader = fs,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info =
            {
                .color_target_descriptions = &target,
                .num_color_targets = 1,
            },
    };
    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    SDL_ReleaseGPUShader(device, fs);
    SDL_ReleaseGPUShader(device, vs);
    return pipeline;
}

static SDL_GPUTexture *create_texture(SDL_GPUDevice *device, uint32_t w, uint32_t h, SDL_GPUTextureUsageFlags usage,
                                      SDL_GPUTextureFormat format) {
    SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = format,
        .usage = usage,
        .width = w,
        .height = h,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    return SDL_CreateGPUTexture(device, &info);
}

static SDL_GPUTransferBuffer *create_transfer(SDL_GPUDevice *device, uint32_t bytes, SDL_GPUTransferBufferUsage usage) {
    SDL_GPUTransferBufferCreateInfo info = {
        .usage = usage,
        .size = bytes,
    };
    return SDL_CreateGPUTransferBuffer(device, &info);
}

static bool claim_window(gw_gpu *g, SDL_Window *window) {
    if (!g->pool->configured && !SDL_SetGPUAllowedFramesInFlight(g->device, 1)) {
        return false;
    }
    g->pool->configured = true;
    if (!SDL_ClaimWindowForGPUDevice(g->device, window)) {
        return false;
    }
    g->window = window;
    if (SDL_WindowSupportsGPUPresentMode(g->device, window, SDL_GPU_PRESENTMODE_MAILBOX) &&
        !SDL_SetGPUSwapchainParameters(g->device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR,
                                       SDL_GPU_PRESENTMODE_MAILBOX)) {
        return false;
    }
    return true;
}

static void release_overlay_fences(gw_gpu *g) {
    for (uint8_t i = 0; i < g->overlay_fence_count; ++i) {
        SDL_ReleaseGPUFence(g->device, g->overlay_fences[i]);
    }
    g->overlay_fence_count = 0;
}

static bool drain_overlay_fences(gw_gpu *g) {
    if (g->overlay_fence_count == 0) {
        return true;
    }
    bool done = SDL_WaitForGPUFences(g->device, true, g->overlay_fences, g->overlay_fence_count);
    release_overlay_fences(g);
    return done;
}

static bool track_overlay_fence(gw_gpu *g, SDL_GPUFence *fence) {
    uint8_t live = 0;
    for (uint8_t i = 0; i < g->overlay_fence_count; ++i) {
        if (SDL_QueryGPUFence(g->device, g->overlay_fences[i])) {
            SDL_ReleaseGPUFence(g->device, g->overlay_fences[i]);
        } else {
            g->overlay_fences[live++] = g->overlay_fences[i];
        }
    }
    g->overlay_fence_count = live;
    if (g->overlay_fence_count == 4u) {
        bool done = SDL_WaitForGPUFences(g->device, true, &g->overlay_fences[0], 1);
        SDL_ReleaseGPUFence(g->device, g->overlay_fences[0]);
        memmove(&g->overlay_fences[0], &g->overlay_fences[1], 3u * sizeof g->overlay_fences[0]);
        g->overlay_fence_count = 3u;
        if (!done) {
            SDL_ReleaseGPUFence(g->device, fence);
            return false;
        }
    }
    g->overlay_fences[g->overlay_fence_count++] = fence;
    return true;
}

static void release_overlay(gw_gpu *g) {
    release_overlay_fences(g);
    if (g->overlay_upload) {
        SDL_ReleaseGPUTransferBuffer(g->device, g->overlay_upload);
        g->overlay_upload = NULL;
    }
    if (g->overlay) {
        SDL_ReleaseGPUTexture(g->device, g->overlay);
        g->overlay = NULL;
    }
    g->overlay_w = 0;
    g->overlay_h = 0;
    g->overlay_resident = false;
}

static void release_offscreen(gw_gpu *g) {
    if (g->download) {
        SDL_ReleaseGPUTransferBuffer(g->device, g->download);
        g->download = NULL;
    }
    if (g->output) {
        SDL_ReleaseGPUTexture(g->device, g->output);
        g->output = NULL;
    }
    g->output_w = 0;
    g->output_h = 0;
}

gw_gpu_pool *gw_gpu_pool_open(SDL_GPUDevice *device) {
    if (!device) {
        SDL_SetError("Missing GPU device");
        return NULL;
    }
    gw_gpu_pool *pool = calloc(1, sizeof *pool);
    if (!pool) {
        SDL_OutOfMemory();
        return NULL;
    }
    pool->device = device;
    atomic_init(&pool->state, COLD);
    atomic_init(&pool->closing, false);
    return pool;
}

void gw_gpu_pool_close(gw_gpu_pool *pool) {
    if (!pool) {
        return;
    }
    if (pool->worker) {
        atomic_store(&pool->closing, true);
        SDL_SignalSemaphore(pool->request);
        SDL_WaitThread(pool->worker, NULL);
    }
    if (pool->request) {
        SDL_DestroySemaphore(pool->request);
    }
    if (pool->resolve_pipeline) {
        SDL_ReleaseGPUGraphicsPipeline(pool->device, pool->resolve_pipeline);
    }
    if (pool->backdrop_pipeline) {
        SDL_ReleaseGPUGraphicsPipeline(pool->device, pool->backdrop_pipeline);
    }
    if (pool->pipeline) {
        SDL_ReleaseGPUGraphicsPipeline(pool->device, pool->pipeline);
    }
    free(pool);
}

static bool compile_native(gw_gpu_pool *pool) {
    pool->pipeline = create_pipeline(pool->device, pool->target_format, glass_frag, sizeof glass_frag, 2);
    atomic_store(&pool->state, pool->pipeline ? NATIVE : FAILED);
    return pool->pipeline != NULL;
}

static bool compile_adaptive(gw_gpu_pool *pool) {
    SDL_GPUDevice *device = pool->device;
    if (!SDL_GPUTextureSupportsFormat(device, backdrop_format, SDL_GPU_TEXTURETYPE_2D, backdrop_usage)) {
        return SDL_SetError("GPU cannot render and sample an RGBA16F backdrop");
    }
    SDL_GPUGraphicsPipeline *backdrop =
        create_pipeline(device, backdrop_format, backdrop_frag, sizeof backdrop_frag, 2);
    if (!backdrop) {
        return false;
    }
    if (atomic_load(&pool->closing)) {
        SDL_ReleaseGPUGraphicsPipeline(device, backdrop);
        return false;
    }
    SDL_GPUGraphicsPipeline *resolve =
        create_pipeline(device, pool->target_format, resolve_frag, sizeof resolve_frag, 3);
    if (!resolve) {
        SDL_ReleaseGPUGraphicsPipeline(device, backdrop);
        return false;
    }
    pool->backdrop_pipeline = backdrop;
    pool->resolve_pipeline = resolve;
    atomic_store(&pool->state, ADAPTIVE);
    return true;
}

/* Each published state makes its pipeline handles immutable until the owner joins this worker. */
static int SDLCALL compile_live(void *data) {
    gw_gpu_pool *pool = data;
    if (atomic_load(&pool->closing)) {
        return 0;
    }
    if (!compile_native(pool)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_GPU, "Using software rendering: %s", SDL_GetError());
        return 1;
    }
    SDL_WaitSemaphore(pool->request);
    if (!atomic_load(&pool->closing) && !compile_adaptive(pool)) {
        atomic_store(&pool->state, NATIVE_ONLY);
        if (!atomic_load(&pool->closing)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_GPU, "Keeping native resolution: %s", SDL_GetError());
        }
    }
    return 0;
}

static void warm(gw_gpu_pool *pool, bool adaptive) {
    if (!pool->worker && atomic_load(&pool->state) == COLD) {
        pool->request = SDL_CreateSemaphore(0);
        if (pool->request) {
            pool->worker = SDL_CreateThread(compile_live, "gw-pipelines", pool);
        }
        if (!pool->worker) {
            atomic_store(&pool->state, FAILED);
            SDL_LogWarn(SDL_LOG_CATEGORY_GPU, "Using software rendering: %s", SDL_GetError());
        }
    }
    if (adaptive && pool->worker && !pool->requested) {
        pool->requested = true;
        SDL_SignalSemaphore(pool->request);
    }
}

static bool native_ready(const gw_gpu_pool *pool) {
    pipeline_state state = atomic_load(&pool->state);
    return state == NATIVE || state == NATIVE_ONLY || state == ADAPTIVE;
}

bool gw_gpu_ready(const gw_gpu *gpu) {
    return gpu && gpu->ready;
}

bool gw_gpu_submitted(const gw_gpu *gpu) {
    return gpu && gpu->submitted;
}

bool gw_gpu_redraw(const gw_gpu *gpu) {
    return gpu && ((!gpu->ready && native_ready(gpu->pool)) ||
                   (gpu->await_scale && atomic_load(&gpu->pool->state) == ADAPTIVE));
}

static gw_gpu *open_target(SDL_Window *window, SDL_GPUDevice *device, gw_gpu_pool *pool, gw_gpu_fallback paint) {
    gw_gpu *g = calloc(1, sizeof *g);
    if (!g) {
        SDL_OutOfMemory();
        return NULL;
    }
    g->borrowed = device != NULL;
    g->device = device ? device : SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, "vulkan");
    if (!g->device) {
        goto fail;
    }
    g->owns_pool = pool == NULL;
    g->pool = pool ? pool : gw_gpu_pool_open(g->device);
    if (!g->pool || (window && !claim_window(g, window))) {
        goto fail;
    }
    g->scale_quarters = 4;
    g->paint = paint;
    if (window) {
        SDL_GPUTextureFormat format = SDL_GetGPUSwapchainTextureFormat(g->device, window);
        if ((format != SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM && format != SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM) ||
            (g->pool->target_format && g->pool->target_format != format)) {
            SDL_SetError("Incompatible SDR swapchain format");
            goto fail;
        }
        if (!g->pool->target_format) {
            g->pool->target_format = format;
        }
    } else if (!pool) {
        g->pool->target_format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    }
    if (!paint && !pool && !compile_native(g->pool)) {
        goto fail;
    }
    g->ready = native_ready(g->pool);
    SDL_GPUSamplerCreateInfo sampler = {
        .min_filter = SDL_GPU_FILTER_LINEAR,
        .mag_filter = SDL_GPU_FILTER_LINEAR,
        .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
    };
    g->sampler = SDL_CreateGPUSampler(g->device, &sampler);
    if (!g->sampler) {
        goto fail;
    }
    g->art = create_texture(g->device, GW_ART_W, GW_ART_H, SDL_GPU_TEXTUREUSAGE_SAMPLER,
                            SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    if (!g->art) {
        goto fail;
    }
    return g;
fail:
    gw_gpu_close(g);
    return NULL;
}

gw_gpu *gw_gpu_open(SDL_Window *window) {
    return gw_gpu_open_on(window, NULL);
}

gw_gpu *gw_gpu_open_on(SDL_Window *window, SDL_GPUDevice *device) {
    return open_target(window, device, NULL, NULL);
}

gw_gpu *gw_gpu_open_live(SDL_Window *window, SDL_GPUDevice *device, gw_gpu_pool *pool, gw_gpu_fallback paint) {
    if (!window || !paint || (pool && pool->device != device)) {
        SDL_SetError("Invalid live GPU configuration");
        return NULL;
    }
    return open_target(window, device, pool, paint);
}

gw_gpu *gw_gpu_open_replay(const gw_gpu *parent) {
    if (!gw_gpu_ready(parent)) {
        SDL_SetError("GPU replay requires a native frame");
        return NULL;
    }
    return open_target(NULL, parent->device, parent->pool, NULL);
}

void gw_gpu_close(gw_gpu *gpu) {
    if (!gpu) {
        return;
    }
    if (gpu->device) {
        release_offscreen(gpu);
        release_overlay(gpu);
        if (gpu->dirty_upload) {
            SDL_ReleaseGPUTransferBuffer(gpu->device, gpu->dirty_upload);
            gpu->dirty_upload = NULL;
            gpu->dirty_upload_bytes = 0;
        }
        if (gpu->art) {
            SDL_ReleaseGPUTexture(gpu->device, gpu->art);
        }
        if (gpu->sampler) {
            SDL_ReleaseGPUSampler(gpu->device, gpu->sampler);
        }
        if (gpu->backdrop) {
            SDL_ReleaseGPUTexture(gpu->device, gpu->backdrop);
        }
        if (gpu->owns_pool) {
            gw_gpu_pool_close(gpu->pool);
        }
        if (gpu->window) {
            SDL_ReleaseWindowFromGPUDevice(gpu->device, gpu->window);
        }
        if (!gpu->borrowed) {
            SDL_DestroyGPUDevice(gpu->device);
        }
    }
    free(gpu);
}

bool gw_gpu_set_scale(gw_gpu *gpu, float scale) {
    if (!gpu || (scale != 1.f && scale != .75f && scale != .5f)) {
        return SDL_SetError("Invalid GPU backdrop scale");
    }
    gw_gpu_pool *pool = gpu->pool;
    gpu->request_scale = false;
    if (scale != 1.f && (!gpu->ready || atomic_load(&pool->state) != ADAPTIVE)) {
        if (gpu->paint || pool->worker) {
            gpu->request_scale = true;
            return false;
        }
        if (!compile_adaptive(pool)) {
            return false;
        }
    }
    gpu->await_scale = false;
    uint32_t quarters = (uint32_t)(scale * 4.f);
    if (gpu->scale_quarters != quarters) {
        gpu->scale_quarters = quarters;
        gpu->backdrop_valid = false;
    }
    return true;
}

static bool same_bytes(const void *a, const void *b, size_t n) {
    return memcmp(a, b, n) == 0;
}

static backdrop_kind classify_backdrop(float style) {
    if (style > 2.5f) {
        return BACKDROP_AURORA;
    }
    if (style < .5f) {
        return BACKDROP_GLASS;
    }
    return BACKDROP_PRINT;
}

static void invalidate_backdrop(gw_gpu *g, bool release) {
    g->backdrop_valid = false;
    if (release && g->backdrop) {
        SDL_ReleaseGPUTexture(g->device, g->backdrop);
        g->backdrop = NULL;
        g->backdrop_w = 0;
        g->backdrop_h = 0;
    }
}

static bool capture_backdrop_key(const gw_gpu *g, const draw_plan *plan, const gw_uniforms *scene, backdrop_key *out) {
    float style = scene->params[1][3];
    if (!isfinite(style)) {
        return false;
    }
    *out = (backdrop_key){
        .w = plan->w,
        .h = plan->h,
        .backdrop_w = g->backdrop_w,
        .backdrop_h = g->backdrop_h,
        .scale_quarters = g->scale_quarters,
        .kind = classify_backdrop(style),
        .art_revision = plan->art_revision,
        .style = style,
        .lens_x = scene->params[18][0],
    };
    memcpy(out->size, scene->params[0], sizeof out->size);
    memcpy(out->light, &scene->params[122], sizeof out->light);
    memcpy(out->optics_flags, scene->params[137], sizeof out->optics_flags);
    memcpy(out->ext, &scene->params[GW_BACKDROP_EXT_START], sizeof out->ext);
    switch (out->kind) {
    case BACKDROP_GLASS:
        out->data.glass.progress = scene->params[1][0];
        memcpy(out->data.glass.wave_box, scene->params[2], sizeof out->data.glass.wave_box);
        memcpy(out->data.glass.track_box, scene->params[3], sizeof out->data.glass.track_box);
        memcpy(out->data.glass.play_box, scene->params[5], sizeof out->data.glass.play_box);
        out->data.glass.footer_y = scene->params[7][1];
        out->data.glass.line_y = scene->params[8][0];
        memcpy(out->data.glass.lens_yz, &scene->params[18][1], sizeof out->data.glass.lens_yz);
        out->data.glass.available = scene->params[22][0];
        memcpy(out->data.glass.fold, &scene->params[GW_FOLD_START], sizeof out->data.glass.fold);
        memcpy(out->data.glass.surface, scene->params[64], sizeof out->data.glass.surface);
        out->data.glass.amber = scene->params[65][0];
        out->data.glass.finish = scene->params[136][3];
        memcpy(out->data.glass.contact_zw, &scene->params[67][2], sizeof out->data.glass.contact_zw);
        memcpy(out->data.glass.modes, &scene->params[GW_MODES_START], sizeof out->data.glass.modes);
        memcpy(out->data.glass.fins, scene->fins, sizeof out->data.glass.fins);
        return true;
    case BACKDROP_PRINT:
        memcpy(out->data.print.main_art, scene->params[4], sizeof out->data.print.main_art);
        out->data.print.tint = scene->params[65][2];
        return true;
    case BACKDROP_AURORA:
        memcpy(out->data.aurora.main_art, scene->params[4], sizeof out->data.aurora.main_art);
        memcpy(out->data.aurora.aurora, &scene->params[128], sizeof out->data.aurora.aurora);
        return true;
    }
    return false;
}

static bool backdrop_matches(const gw_gpu *g, const draw_plan *plan, const gw_uniforms *scene) {
    if (!g->backdrop_valid || !g->backdrop || plan->need_art || g->scale_quarters == 4) {
        return false;
    }
    float style = scene->params[1][3];
    if (!isfinite(style)) {
        return false;
    }
    const backdrop_key *k = &g->cached_backdrop;
    if (k->w != plan->w || k->h != plan->h || k->backdrop_w != g->backdrop_w || k->backdrop_h != g->backdrop_h ||
        k->scale_quarters != g->scale_quarters || k->kind != classify_backdrop(style) ||
        k->art_revision != plan->art_revision || !same_bytes(&k->style, &style, sizeof k->style) ||
        (style != 2.f && !same_bytes(&k->lens_x, &scene->params[18][0], sizeof k->lens_x)) ||
        !same_bytes(k->size, scene->params[0], style == 2.f ? 3 * sizeof(float) : sizeof k->size) ||
        !same_bytes(k->light, &scene->params[122], sizeof k->light) ||
        !same_bytes(k->optics_flags, scene->params[137], sizeof k->optics_flags) ||
        !same_bytes(k->ext, &scene->params[GW_BACKDROP_EXT_START], sizeof k->ext)) {
        return false;
    }
    switch (k->kind) {
    case BACKDROP_GLASS:
        return same_bytes(&k->data.glass.progress, &scene->params[1][0], sizeof k->data.glass.progress) &&
               same_bytes(k->data.glass.wave_box, scene->params[2], sizeof k->data.glass.wave_box) &&
               same_bytes(k->data.glass.track_box, scene->params[3], sizeof k->data.glass.track_box) &&
               same_bytes(k->data.glass.play_box, scene->params[5], sizeof k->data.glass.play_box) &&
               same_bytes(&k->data.glass.footer_y, &scene->params[7][1], sizeof k->data.glass.footer_y) &&
               same_bytes(&k->data.glass.line_y, &scene->params[8][0], sizeof k->data.glass.line_y) &&
               same_bytes(k->data.glass.lens_yz, &scene->params[18][1], sizeof k->data.glass.lens_yz) &&
               same_bytes(&k->data.glass.available, &scene->params[22][0], sizeof k->data.glass.available) &&
               same_bytes(k->data.glass.fold, &scene->params[GW_FOLD_START], sizeof k->data.glass.fold) &&
               same_bytes(k->data.glass.surface, scene->params[64], sizeof k->data.glass.surface) &&
               same_bytes(&k->data.glass.amber, &scene->params[65][0], sizeof k->data.glass.amber) &&
               same_bytes(&k->data.glass.finish, &scene->params[136][3], sizeof k->data.glass.finish) &&
               same_bytes(k->data.glass.contact_zw, &scene->params[67][2], sizeof k->data.glass.contact_zw) &&
               same_bytes(k->data.glass.modes, &scene->params[GW_MODES_START], sizeof k->data.glass.modes) &&
               same_bytes(k->data.glass.fins, scene->fins, sizeof k->data.glass.fins);
    case BACKDROP_PRINT:
        return same_bytes(k->data.print.main_art, scene->params[4], sizeof k->data.print.main_art) &&
               same_bytes(&k->data.print.tint, &scene->params[65][2], sizeof k->data.print.tint);
    case BACKDROP_AURORA:
        return same_bytes(k->data.aurora.main_art, scene->params[4], sizeof k->data.aurora.main_art) &&
               same_bytes(k->data.aurora.aurora, &scene->params[128], sizeof k->data.aurora.aurora);
    }
    return false;
}

static bool ensure_backdrop(gw_gpu *g, const draw_plan *plan) {
    if (g->scale_quarters == 4 || (g->window && !plan->want_present)) {
        return true;
    }
    /* The validated native pixel count fits UINT32_MAX / 4, including single-row targets. */
    uint32_t w = ((uint32_t)plan->w * g->scale_quarters + 3u) / 4u;
    uint32_t h = ((uint32_t)plan->h * g->scale_quarters + 3u) / 4u;
    if (g->backdrop && g->backdrop_w == w && g->backdrop_h == h) {
        return true;
    }
    SDL_GPUTexture *texture = create_texture(g->device, w, h, backdrop_usage, backdrop_format);
    if (!texture) {
        return false;
    }
    if (g->backdrop) {
        SDL_ReleaseGPUTexture(g->device, g->backdrop);
    }
    g->backdrop = texture;
    g->backdrop_w = w;
    g->backdrop_h = h;
    g->backdrop_valid = false;
    return true;
}

static bool ensure_art(gw_gpu *g) {
    if (g->art) {
        return true;
    }
    g->art = create_texture(g->device, GW_ART_W, GW_ART_H, SDL_GPU_TEXTUREUSAGE_SAMPLER,
                            SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    g->art_resident = false;
    return g->art != NULL;
}

static bool ensure_overlay(gw_gpu *g, int w, int h, uint32_t bytes) {
    if (g->overlay && g->overlay_upload && g->overlay_w == w && g->overlay_h == h) {
        return true;
    }
    SDL_GPUTexture *tex = create_texture(g->device, (uint32_t)w, (uint32_t)h, SDL_GPU_TEXTUREUSAGE_SAMPLER,
                                         SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    if (!tex) {
        return false;
    }
    SDL_GPUTransferBuffer *upload = create_transfer(g->device, bytes, SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD);
    if (!upload) {
        SDL_ReleaseGPUTexture(g->device, tex);
        return false;
    }
    release_overlay(g);
    g->overlay = tex;
    g->overlay_upload = upload;
    g->overlay_w = w;
    g->overlay_h = h;
    g->overlay_resident = false;
    return true;
}

static bool ensure_offscreen(gw_gpu *g, int w, int h, uint32_t bytes, bool need_download) {
    if (!g->output || g->output_w != w || g->output_h != h) {
        SDL_GPUTexture *out = create_texture(g->device, (uint32_t)w, (uint32_t)h, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
                                             g->pool->target_format);
        if (!out) {
            return false;
        }
        release_offscreen(g);
        g->output = out;
        g->output_w = w;
        g->output_h = h;
    }
    if (need_download && !g->download) {
        g->download = create_transfer(g->device, bytes, SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD);
        if (!g->download) {
            return false;
        }
    }
    return true;
}

static bool stage_pixels(SDL_GPUDevice *device, SDL_GPUTransferBuffer *buf, const uint8_t *src, size_t bytes,
                         bool cycle) {
    void *dst = SDL_MapGPUTransferBuffer(device, buf, cycle);
    if (!dst) {
        return false;
    }
    memcpy(dst, src, bytes);
    SDL_UnmapGPUTransferBuffer(device, buf);
    return true;
}

static SDL_GPUTransferBuffer *select_overlay_upload(gw_gpu *g, const draw_plan *p) {
    if (!p->overlay_partial || p->upload_bytes >= p->bytes / 2u) {
        return g->overlay_upload;
    }
    if (g->dirty_upload && g->dirty_upload_bytes >= p->upload_bytes) {
        return g->dirty_upload;
    }
    uint32_t cap = g->dirty_upload_bytes ? g->dirty_upload_bytes : 4096u;
    while (cap < p->upload_bytes && cap <= UINT32_MAX / 2u) {
        cap *= 2u;
    }
    if (cap < p->upload_bytes) {
        cap = p->upload_bytes;
    }
    if (cap > p->bytes) {
        cap = p->bytes;
    }
    SDL_GPUTransferBuffer *buf = create_transfer(g->device, cap, SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD);
    if (!buf) {
        return g->overlay_upload;
    }
    if (g->dirty_upload) {
        SDL_ReleaseGPUTransferBuffer(g->device, g->dirty_upload);
    }
    g->dirty_upload = buf;
    g->dirty_upload_bytes = cap;
    return buf;
}

static bool stage_overlay(SDL_GPUDevice *device, SDL_GPUTransferBuffer *buf, const uint8_t *overlay, int full_w,
                          SDL_Rect rect, uint32_t bytes) {
    uint8_t *dst = SDL_MapGPUTransferBuffer(device, buf, true);
    if (!dst) {
        return false;
    }
    if (rect.w == full_w) {
        const size_t offset = (size_t)rect.y * (size_t)full_w * 4u;
        memcpy(dst, overlay + offset, bytes);
    } else {
        const size_t src_stride = (size_t)full_w * 4u;
        const size_t dst_stride = (size_t)rect.w * 4u;
        const uint8_t *src = overlay + (size_t)rect.y * src_stride + (size_t)rect.x * 4u;
        for (int row = 0; row < rect.h; ++row) {
            memcpy(dst, src, dst_stride);
            src += src_stride;
            dst += dst_stride;
        }
    }
    SDL_UnmapGPUTransferBuffer(device, buf);
    return true;
}

static bool prepare_uploads(gw_gpu *g, const draw_plan *p, const uint8_t *overlay, const uint8_t *art, bool need_out,
                            SDL_GPUTransferBuffer **art_stage_out, SDL_GPUTransferBuffer **overlay_stage_out) {
    *art_stage_out = NULL;
    *overlay_stage_out = NULL;
    if ((p->overlay_partial && !drain_overlay_fences(g)) || (p->need_art && !ensure_art(g)) ||
        (p->overlay_resize && !ensure_overlay(g, p->w, p->h, p->bytes)) ||
        (!g->window && !ensure_offscreen(g, p->w, p->h, p->bytes, need_out))) {
        return false;
    }
    SDL_GPUTransferBuffer *art_stage = NULL;
    if (p->need_art) {
        art_stage = create_transfer(g->device, GW_ART_BYTES, SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD);
        if (!art_stage || !stage_pixels(g->device, art_stage, art, GW_ART_BYTES, false)) {
            if (art_stage) {
                SDL_ReleaseGPUTransferBuffer(g->device, art_stage);
            }
            return false;
        }
    }
    SDL_GPUTransferBuffer *overlay_stage = NULL;
    if (p->need_overlay) {
        overlay_stage = select_overlay_upload(g, p);
        if (!stage_overlay(g->device, overlay_stage, overlay, p->w, p->upload_rect, p->upload_bytes)) {
            if (art_stage) {
                SDL_ReleaseGPUTransferBuffer(g->device, art_stage);
            }
            return false;
        }
    }
    *art_stage_out = art_stage;
    *overlay_stage_out = overlay_stage;
    return true;
}

static bool record_uploads(gw_gpu *g, SDL_GPUCommandBuffer *cmd, SDL_GPUTransferBuffer *art_stage,
                           SDL_GPUTransferBuffer *overlay_stage, const draw_plan *p) {
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy) {
        return false;
    }
    if (art_stage) {
        SDL_GPUTextureTransferInfo src = {
            .transfer_buffer = art_stage,
        };
        SDL_GPUTextureRegion dst = {
            .texture = g->art,
            .w = GW_ART_W,
            .h = GW_ART_H,
            .d = 1,
        };
        SDL_UploadToGPUTexture(copy, &src, &dst, true);
    }
    if (overlay_stage) {
        SDL_GPUTextureTransferInfo src = {
            .transfer_buffer = overlay_stage,
            .pixels_per_row = (Uint32)p->upload_rect.w,
            .rows_per_layer = (Uint32)p->upload_rect.h,
        };
        SDL_GPUTextureRegion dst = {
            .texture = g->overlay,
            .x = (Uint32)p->upload_rect.x,
            .y = (Uint32)p->upload_rect.y,
            .w = (Uint32)p->upload_rect.w,
            .h = (Uint32)p->upload_rect.h,
            .d = 1,
        };
        SDL_UploadToGPUTexture(copy, &src, &dst, !p->overlay_partial);
    }
    SDL_EndGPUCopyPass(copy);
    return true;
}

static bool record_pass(gw_gpu *g, SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *target,
                        SDL_GPUGraphicsPipeline *pipeline) {
    SDL_GPUColorTargetInfo destination = {
        .texture = target,
        .load_op = SDL_GPU_LOADOP_DONT_CARE,
        .store_op = SDL_GPU_STOREOP_STORE,
        .cycle = target == g->backdrop,
    };
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &destination, 1, NULL);
    if (!pass) {
        return false;
    }
    SDL_GPUTextureSamplerBinding bindings[] = {
        {.texture = g->overlay, .sampler = g->sampler},
        {.texture = g->art, .sampler = g->sampler},
        {.texture = g->backdrop, .sampler = g->sampler},
    };
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_BindGPUFragmentSamplers(pass, 0, bindings, g->scale_quarters != 4 && target != g->backdrop ? 3 : 2);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    return true;
}

static bool record_draw(gw_gpu *g, SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *target, const gw_uniforms *scene,
                        bool reuse_backdrop) {
    /* Uniforms persist across passes on one command buffer. Each slot has a portable limit of 4 KiB. */
    static_assert(sizeof scene->params <= 4096 && sizeof scene->fins[0] <= 4096, "uniform slot size");
    for (Uint32 bank = 0; bank < GW_LAYERS; ++bank) {
        SDL_PushGPUFragmentUniformData(cmd, bank + 1, scene->fins[bank], (Uint32)sizeof scene->fins[bank]);
    }
    if (g->scale_quarters == 4) {
        SDL_PushGPUFragmentUniformData(cmd, 0, scene->params, (Uint32)sizeof scene->params);
        return record_pass(g, cmd, target, g->pool->pipeline);
    }

    float params[GW_PARAMS][4];
    memcpy(params, scene->params, sizeof params);
    params[GW_BACKDROP_SCALE][0] = (float)g->overlay_w / (float)g->backdrop_w;
    params[GW_BACKDROP_SCALE][1] = (float)g->overlay_h / (float)g->backdrop_h;
    SDL_PushGPUFragmentUniformData(cmd, 0, params, (Uint32)sizeof params);
    if (!reuse_backdrop && !record_pass(g, cmd, g->backdrop, g->pool->backdrop_pipeline)) {
        return false;
    }
    return record_pass(g, cmd, target, g->pool->resolve_pipeline);
}

static bool record_download(gw_gpu *g, SDL_GPUCommandBuffer *cmd, uint32_t w, uint32_t h) {
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy) {
        return false;
    }
    SDL_GPUTextureRegion region = {
        .texture = g->output,
        .w = w,
        .h = h,
        .d = 1,
    };
    SDL_GPUTextureTransferInfo dst = {
        .transfer_buffer = g->download,
    };
    SDL_DownloadFromGPUTexture(copy, &region, &dst);
    SDL_EndGPUCopyPass(copy);
    return true;
}

static void invalidate_uploads(gw_gpu *g, bool art_uploaded, bool overlay_uploaded) {
    if (art_uploaded && g->art) {
        SDL_ReleaseGPUTexture(g->device, g->art);
        g->art = NULL;
        g->art_resident = false;
    }
    if (overlay_uploaded) {
        release_overlay(g);
    }
}

static bool submit_and_wait(gw_gpu *g, SDL_GPUCommandBuffer *cmd, bool tracks_overlay, bool cycled_overlay) {
    if (g->window) {
        if (!tracks_overlay) {
            return SDL_SubmitGPUCommandBuffer(cmd);
        }
        SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (!fence) {
            return false;
        }
        if (cycled_overlay) {
            release_overlay_fences(g);
        }
        return track_overlay_fence(g, fence);
    }
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) {
        return false;
    }
    bool done = SDL_WaitForGPUFences(g->device, true, &fence, 1);
    SDL_ReleaseGPUFence(g->device, fence);
    return done;
}

static bool window_ready(SDL_Window *window, int w, int h) {
    SDL_WindowFlags hidden = SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED;
    if ((SDL_GetWindowFlags(window) & hidden) != 0) {
        return false;
    }
    int win_w = 0;
    int win_h = 0;
    return SDL_GetWindowSizeInPixels(window, &win_w, &win_h) && win_w == w && win_h == h;
}

static bool is_partial_rect(const SDL_Rect *dirty, int w, int h) {
    if (!dirty || dirty->w <= 0 || dirty->h <= 0 || dirty->x < 0 || dirty->y < 0) {
        return false;
    }
    if (dirty->w > w || dirty->h > h || dirty->x > w - dirty->w || dirty->y > h - dirty->h) {
        return false;
    }
    return dirty->x != 0 || dirty->y != 0 || dirty->w != w || dirty->h != h;
}

static bool build_plan(const gw_gpu *g, int w, int h, const gw_uniforms *scene, const uint8_t *overlay,
                       uint64_t overlay_revision, const uint8_t *art, uint64_t art_revision, const uint8_t *out,
                       const SDL_Rect *dirty, draw_plan *plan) {
    if (!g || !scene || w <= 0 || h <= 0) {
        return SDL_SetError("Invalid GPU draw arguments");
    }
    uint64_t pixels = (uint64_t)w * (uint64_t)h;
    if (pixels > UINT32_MAX / 4u || pixels > SIZE_MAX / 4u) {
        return SDL_SetError("GPU image dimensions overflow");
    }
    if (g->window && out) {
        return SDL_SetError("GPU readback requires offscreen target");
    }
    bool need_art = !g->art_resident || !g->art || g->art_revision != art_revision;
    bool overlay_resize = !g->overlay || !g->overlay_upload || g->overlay_w != w || g->overlay_h != h;
    bool need_overlay = !g->overlay_resident || overlay_resize || g->overlay_revision != overlay_revision;
    if ((need_art && !art) || (need_overlay && !overlay)) {
        return SDL_SetError("Missing GPU image for unresident revision");
    }
    bool overlay_partial = need_overlay && g->overlay_resident && !overlay_resize &&
                           overlay_revision == g->overlay_revision + 1u && is_partial_rect(dirty, w, h);
    SDL_Rect upload_rect = overlay_partial ? *dirty : (SDL_Rect){0, 0, w, h};
    *plan = (draw_plan){
        .w = w,
        .h = h,
        .bytes = (uint32_t)(pixels * 4u),
        .upload_rect = upload_rect,
        .upload_bytes = (uint32_t)((uint64_t)upload_rect.w * (uint64_t)upload_rect.h * 4u),
        .overlay_revision = overlay_revision,
        .art_revision = art_revision,
        .need_art = need_art,
        .need_overlay = need_overlay,
        .overlay_resize = overlay_resize,
        .overlay_partial = overlay_partial,
        .want_present = g->window ? window_ready(g->window, w, h) : false,
    };
    return true;
}

static bool read_offscreen(gw_gpu *g, uint8_t *out, size_t bytes) {
    const void *mapped = SDL_MapGPUTransferBuffer(g->device, g->download, false);
    if (!mapped) {
        return false;
    }
    memcpy(out, mapped, bytes);
    if (g->pool->target_format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM) {
        for (size_t i = 0; i < bytes; i += 4) {
            uint8_t red = out[i + 2];
            out[i + 2] = out[i];
            out[i] = red;
        }
    }
    SDL_UnmapGPUTransferBuffer(g->device, g->download);
    return true;
}

static void presented(gw_gpu *g) {
    g->submitted = true;
    if (g->paint) {
        warm(g->pool, g->request_scale);
        g->await_scale = g->request_scale;
        g->request_scale = false;
    }
}

static bool paint_live(gw_gpu *g, const draw_plan *plan, const gw_uniforms *scene, const uint8_t *overlay,
                       const uint8_t *art) {
    if (!plan->want_present) {
        return true;
    }
    if (!ensure_overlay(g, plan->w, plan->h, plan->bytes)) {
        return false;
    }
    /* The staging image is always complete. Leave both revisions unresident so the native handoff
     * replaces this texture even when the caller has supplied an unchanged or partial overlay. */
    uint8_t *pixels = SDL_MapGPUTransferBuffer(g->device, g->overlay_upload, true);
    if (!pixels) {
        return false;
    }
    bool painted = g->paint(plan->w, plan->h, scene, overlay, art, pixels);
    SDL_UnmapGPUTransferBuffer(g->device, g->overlay_upload);
    if (!painted || !window_ready(g->window, plan->w, plan->h)) {
        return painted;
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(g->device);
    if (!cmd) {
        return false;
    }
    if (!record_uploads(g, cmd, NULL, g->overlay_upload, plan)) {
        SDL_CancelGPUCommandBuffer(cmd);
        return false;
    }
    SDL_GPUTexture *target = NULL;
    uint32_t w, h;
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd, g->window, &target, &w, &h)) {
        SDL_CancelGPUCommandBuffer(cmd);
        return false;
    }
    if (!target) {
        return SDL_CancelGPUCommandBuffer(cmd);
    }
    SDL_GPUBlitInfo blit = {
        .source = {.texture = g->overlay, .w = (uint32_t)plan->w, .h = (uint32_t)plan->h},
        .destination = {.texture = target, .w = w, .h = h},
        .load_op = SDL_GPU_LOADOP_DONT_CARE,
        .filter = SDL_GPU_FILTER_NEAREST,
    };
    SDL_BlitGPUTexture(cmd, &blit);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return false;
    }
    g->stats.draws++;
    presented(g);
    return true;
}

static void commit_draw(gw_gpu *gpu, const draw_plan *plan, const gw_uniforms *scene, bool target,
                        bool reuse_backdrop) {
    if (plan->need_art) {
        gpu->art_revision = plan->art_revision;
        gpu->art_resident = true;
    }
    if (plan->need_overlay) {
        gpu->overlay_revision = plan->overlay_revision;
        gpu->overlay_resident = true;
    }
    if (!target) {
        gpu->backdrop_valid = false;
        gpu->stats.copy_only++;
    } else {
        gpu->ready = true;
        presented(gpu);
        gpu->stats.draws++;
        if (reuse_backdrop) {
            gpu->stats.backdrop_reuses++;
        } else if (gpu->scale_quarters != 4) {
            gpu->stats.backdrop_renders++;
            gpu->backdrop_valid = capture_backdrop_key(gpu, plan, scene, &gpu->cached_backdrop);
        } else {
            gpu->backdrop_valid = false;
        }
    }
}

bool gw_gpu_draw_region(gw_gpu *gpu, int w, int h, const gw_uniforms *scene, const uint8_t *overlay,
                        uint64_t overlay_revision, const uint8_t *art, uint64_t art_revision, uint8_t *out,
                        const SDL_Rect *dirty) {
    if (gpu) {
        gpu->submitted = false;
    }
    draw_plan plan = {0};
    if (!build_plan(gpu, w, h, scene, overlay, overlay_revision, art, art_revision, out, dirty, &plan)) {
        return false;
    }
    if (!gpu->ready && (!plan.want_present || !native_ready(gpu->pool))) {
        return paint_live(gpu, &plan, scene, overlay, art);
    }
    if (gpu->window && !plan.want_present && !plan.need_art && !plan.need_overlay) {
        return true;
    }
    SDL_GPUTransferBuffer *art_stage = NULL;
    SDL_GPUTransferBuffer *overlay_stage = NULL;
    if (!ensure_backdrop(gpu, &plan) ||
        !prepare_uploads(gpu, &plan, overlay, art, out != NULL, &art_stage, &overlay_stage)) {
        return false;
    }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(gpu->device);
    if (!cmd) {
        if (art_stage) {
            SDL_ReleaseGPUTransferBuffer(gpu->device, art_stage);
        }
        return false;
    }
    SDL_GPUTexture *target = gpu->output;
    bool owns_swapchain = false;
    if (gpu->window) {
        target = NULL;
        if (plan.want_present && !SDL_WaitAndAcquireGPUSwapchainTexture(cmd, gpu->window, &target, NULL, NULL)) {
            if (art_stage) {
                SDL_ReleaseGPUTransferBuffer(gpu->device, art_stage);
            }
            SDL_CancelGPUCommandBuffer(cmd);
            return false;
        }
        owns_swapchain = target != NULL;
        if (!owns_swapchain && !plan.need_art && !plan.need_overlay) {
            SDL_CancelGPUCommandBuffer(cmd);
            return true;
        }
    }
    bool uploaded = false;
    bool scaled = gpu->scale_quarters != 4;
    bool reuse_backdrop = false;
    bool backdrop_rendered = false;
    if (plan.need_art || plan.need_overlay) {
        uploaded = record_uploads(gpu, cmd, art_stage, overlay_stage, &plan);
        if (art_stage) {
            SDL_ReleaseGPUTransferBuffer(gpu->device, art_stage);
        }
        if (!uploaded) {
            goto abort_cmd;
        }
    }
    if (target) {
        reuse_backdrop = scaled && backdrop_matches(gpu, &plan, scene);
        backdrop_rendered = scaled && !reuse_backdrop;
    }
    if ((target && !record_draw(gpu, cmd, target, scene, reuse_backdrop)) ||
        (!gpu->window && out && !record_download(gpu, cmd, (uint32_t)plan.w, (uint32_t)plan.h))) {
        goto abort_cmd;
    }
    bool tracks_overlay = plan.need_overlay || target != NULL;
    bool cycled_overlay = plan.need_overlay && !plan.overlay_partial;
    if (!submit_and_wait(gpu, cmd, tracks_overlay, cycled_overlay)) {
        if (uploaded) {
            invalidate_uploads(gpu, plan.need_art, plan.need_overlay);
        }
        invalidate_backdrop(gpu, backdrop_rendered);
        return false;
    }
    commit_draw(gpu, &plan, scene, target != NULL, reuse_backdrop);
    return (!gpu->window && out) ? read_offscreen(gpu, out, plan.bytes) : true;

abort_cmd:
    /* A command buffer owning a swapchain image cannot be cancelled. */
    if (owns_swapchain) {
        SDL_SubmitGPUCommandBuffer(cmd);
    } else {
        SDL_CancelGPUCommandBuffer(cmd);
    }
    if (uploaded) {
        invalidate_uploads(gpu, plan.need_art, plan.need_overlay);
    }
    invalidate_backdrop(gpu, backdrop_rendered);
    return false;
}

bool gw_gpu_draw(gw_gpu *gpu, int w, int h, const gw_uniforms *scene, const uint8_t *overlay, uint64_t overlay_revision,
                 const uint8_t *art, uint64_t art_revision, uint8_t *out) {
    return gw_gpu_draw_region(gpu, w, h, scene, overlay, overlay_revision, art, art_revision, out, NULL);
}

bool gw_gpu_capture(gw_gpu *g, int w, int h, const gw_uniforms *u, const uint8_t *labels, const uint8_t *art,
                    uint8_t *rgba) {
    if (!g || !rgba) {
        return SDL_SetError("Invalid GPU capture arguments");
    }
    /* Replay on the same device without touching the live swapchain, its upload
     * revisions, or any in-flight overlay. No device teardown on pin capture. */
    if (!g->ready) {
        if (!u || !labels || !art || w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > UINT32_MAX / 4u) {
            return SDL_SetError("Invalid software capture arguments");
        }
        return g->paint(w, h, u, labels, art, rgba);
    }
    gw_gpu *off = gw_gpu_open_replay(g);
    if (!off) {
        return false;
    }
    bool ok =
        gw_gpu_set_scale(off, (float)g->scale_quarters * .25f) && gw_gpu_draw(off, w, h, u, labels, 1, art, 1, rgba);
    gw_gpu_close(off);
    return ok;
}

SDL_GPUDevice *gw_gpu_device(const gw_gpu *gpu) {
    return gpu ? gpu->device : NULL;
}

bool gw_gpu_read_stats(const gw_gpu *gpu, gw_gpu_stats *out) {
    if (!gpu || !out) {
        return false;
    }
    *out = gpu->stats;
    return true;
}

void gw_gpu_reset_stats(gw_gpu *gpu) {
    if (!gpu) {
        return;
    }
    gpu->stats = (gw_gpu_stats){0};
}
