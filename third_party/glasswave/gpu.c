#include "gpu.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t glass_vert[] = {
#include "glass_vert.inc"
};

static const uint32_t glass_frag[] = {
#include "glass_frag.inc"
};

enum {
    GW_ART_BYTES = GW_ART_W * GW_ART_H * 4,
};

static_assert(GW_LAYERS * GW_FINS == 570, "scene fins count");
static_assert(offsetof(gw_uniforms, params) == 0 && offsetof(gw_uniforms, fins) == (size_t)GW_PARAMS * 16u &&
                  sizeof(gw_uniforms) == (size_t)(GW_PARAMS + GW_LAYERS * GW_FINS) * 16u,
              "scene std140 layout");

struct gw_gpu {
    SDL_Window *window;
    SDL_GPUDevice *device;
    SDL_GPUGraphicsPipeline *pipeline;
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

static SDL_GPUGraphicsPipeline *create_pipeline(SDL_GPUDevice *device, SDL_GPUTextureFormat format) {
    SDL_GPUShaderCreateInfo vertex = {
        .code = (const Uint8 *)glass_vert,
        .code_size = sizeof glass_vert,
        .entrypoint = "main",
        .format = SDL_GPU_SHADERFORMAT_SPIRV,
        .stage = SDL_GPU_SHADERSTAGE_VERTEX,
    };
    SDL_GPUShaderCreateInfo fragment = {
        .code = (const Uint8 *)glass_frag,
        .code_size = sizeof glass_frag,
        .entrypoint = "main",
        .format = SDL_GPU_SHADERFORMAT_SPIRV,
        .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
        .num_samplers = 2,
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

static SDL_GPUTexture *create_texture(SDL_GPUDevice *device, uint32_t w, uint32_t h, SDL_GPUTextureUsageFlags usage) {
    SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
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
    if (!SDL_SetGPUAllowedFramesInFlight(g->device, 1) || !SDL_ClaimWindowForGPUDevice(g->device, window)) {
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

gw_gpu *gw_gpu_open(SDL_Window *window) {
    return gw_gpu_open_on(window, NULL);
}

gw_gpu *gw_gpu_open_on(SDL_Window *window, SDL_GPUDevice *device) {
    gw_gpu *g = calloc(1, sizeof *g);
    if (!g) {
        SDL_OutOfMemory();
        return NULL;
    }
    g->borrowed = device != NULL;
    g->device = device ? device : SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV, false, "vulkan");
    if (!g->device || (window && !claim_window(g, window))) {
        goto fail;
    }
    SDL_GPUTextureFormat format =
        window ? SDL_GetGPUSwapchainTextureFormat(g->device, window) : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    g->pipeline = create_pipeline(g->device, format);
    if (!g->pipeline) {
        goto fail;
    }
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
    g->art = create_texture(g->device, GW_ART_W, GW_ART_H, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (!g->art) {
        goto fail;
    }
    return g;
fail:
    gw_gpu_close(g);
    return NULL;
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
        if (gpu->pipeline) {
            SDL_ReleaseGPUGraphicsPipeline(gpu->device, gpu->pipeline);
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

static bool ensure_art(gw_gpu *g) {
    if (g->art) {
        return true;
    }
    g->art = create_texture(g->device, GW_ART_W, GW_ART_H, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    g->art_resident = false;
    return g->art != NULL;
}

static bool ensure_overlay(gw_gpu *g, int w, int h, uint32_t bytes) {
    if (g->overlay && g->overlay_upload && g->overlay_w == w && g->overlay_h == h) {
        return true;
    }
    SDL_GPUTexture *tex = create_texture(g->device, (uint32_t)w, (uint32_t)h, SDL_GPU_TEXTUREUSAGE_SAMPLER);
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
        SDL_GPUTexture *out = create_texture(g->device, (uint32_t)w, (uint32_t)h, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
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

static bool record_draw(gw_gpu *g, SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *target, const gw_uniforms *scene) {
    /* The portable SDL uniform range is 4 KiB per binding. Each row is independent. */
    static_assert(sizeof scene->params <= 4096 && sizeof scene->fins[0] <= 4096, "uniform slot size");
    SDL_PushGPUFragmentUniformData(cmd, 0, scene->params, (Uint32)sizeof scene->params);
    for (Uint32 bank = 0; bank < GW_LAYERS; ++bank) {
        SDL_PushGPUFragmentUniformData(cmd, bank + 1, scene->fins[bank], (Uint32)sizeof scene->fins[bank]);
    }
    SDL_GPUColorTargetInfo destination = {
        .texture = target,
        .load_op = SDL_GPU_LOADOP_DONT_CARE,
        .store_op = SDL_GPU_STOREOP_STORE,
    };
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(cmd, &destination, 1, NULL);
    if (!pass) {
        return false;
    }
    SDL_GPUTextureSamplerBinding bindings[2] = {
        {.texture = g->overlay, .sampler = g->sampler},
        {.texture = g->art, .sampler = g->sampler},
    };
    SDL_BindGPUGraphicsPipeline(pass, g->pipeline);
    SDL_BindGPUFragmentSamplers(pass, 0, bindings, 2);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    return true;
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
    SDL_UnmapGPUTransferBuffer(g->device, g->download);
    return true;
}

bool gw_gpu_draw_region(gw_gpu *gpu, int w, int h, const gw_uniforms *scene, const uint8_t *overlay,
                        uint64_t overlay_revision, const uint8_t *art, uint64_t art_revision, uint8_t *out,
                        const SDL_Rect *dirty) {
    draw_plan plan = {0};
    if (!build_plan(gpu, w, h, scene, overlay, overlay_revision, art, art_revision, out, dirty, &plan)) {
        return false;
    }
    if (gpu->window && !plan.want_present && !plan.need_art && !plan.need_overlay) {
        return true;
    }
    SDL_GPUTransferBuffer *art_stage = NULL;
    SDL_GPUTransferBuffer *overlay_stage = NULL;
    if (!prepare_uploads(gpu, &plan, overlay, art, out != NULL, &art_stage, &overlay_stage)) {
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
    if (plan.need_art || plan.need_overlay) {
        uploaded = record_uploads(gpu, cmd, art_stage, overlay_stage, &plan);
        if (art_stage) {
            SDL_ReleaseGPUTransferBuffer(gpu->device, art_stage);
        }
        if (!uploaded) {
            goto abort_cmd;
        }
    }
    if ((target && !record_draw(gpu, cmd, target, scene)) ||
        (!gpu->window && out && !record_download(gpu, cmd, (uint32_t)plan.w, (uint32_t)plan.h))) {
        goto abort_cmd;
    }
    bool tracks_overlay = plan.need_overlay || target != NULL;
    bool cycled_overlay = plan.need_overlay && !plan.overlay_partial;
    if (!submit_and_wait(gpu, cmd, tracks_overlay, cycled_overlay)) {
        if (uploaded) {
            invalidate_uploads(gpu, plan.need_art, plan.need_overlay);
        }
        return false;
    }
    if (plan.need_art) {
        gpu->art_revision = plan.art_revision;
        gpu->art_resident = true;
    }
    if (plan.need_overlay) {
        gpu->overlay_revision = plan.overlay_revision;
        gpu->overlay_resident = true;
    }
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
    return false;
}

bool gw_gpu_draw(gw_gpu *gpu, int w, int h, const gw_uniforms *scene, const uint8_t *overlay, uint64_t overlay_revision,
                 const uint8_t *art, uint64_t art_revision, uint8_t *out) {
    return gw_gpu_draw_region(gpu, w, h, scene, overlay, overlay_revision, art, art_revision, out, NULL);
}

bool gw_gpu_capture(gw_gpu *g, int w, int h, const gw_uniforms *u, const uint8_t *labels, const uint8_t *art,
                    uint8_t *rgba) {
    /* Replay on the same device without touching the live swapchain, its upload
     * revisions, or any in-flight overlay. No device teardown on pin capture. */
    gw_gpu *off = gw_gpu_open_on(NULL, g->device);
    if (!off) {
        return false;
    }
    bool ok = gw_gpu_draw(off, w, h, u, labels, 1, art, 1, rgba);
    gw_gpu_close(off);
    return ok;
}
