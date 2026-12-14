/* Internal core-to-backend plan contract; not a public stable interface.
 * Texture slots: 0 atlas, 1..UMBER_IMAGES images, then per-frame lens blurs. */
#ifndef UMBER_BACKEND_H
#define UMBER_BACKEND_H

#include "umber.h"

#include <stdbool.h>
#include <stddef.h>

enum {
    UMBER_ATLAS = 0,
    UMBER_IMAGES = UMBER_MAX_IMAGES,
    UMBER_MAX_LENSES = 64,
    UMBER_ATLAS_SIDE = 2048,
    UMBER_ATLAS_DIRTY_MAX = 16,
};

typedef struct umber_instance {
    float quad[4];
    float box[4];
    float radii[4];
    float clip[4];
    float c0[4];
    float c1[4];
    float p0[4];
    float p1[4];
    float p2[4];
    uint32_t meta[4]; /* kind, texture, element, flags */
} umber_instance;

_Static_assert(sizeof(umber_instance) == 160 && offsetof(umber_instance, meta) == 144,
               "umber_instance must match shaders/shapes.slang Instance");

enum {
    UMBER_I_FILL = 1,
    UMBER_I_GRADIENT,
    UMBER_I_BORDER,
    UMBER_I_ARC,
    UMBER_I_SHADOW,
    UMBER_I_IMAGE,
    UMBER_I_GLYPH,
    UMBER_I_LENS,
    UMBER_I_MATERIAL,
};

enum {
    UMBER_COLOUR_GLYPH = 1,
    UMBER_INST_RIM_SOFT = 2,
    UMBER_TURNED = 4,
    UMBER_INST_FORCE_FALLBACK = 8,
    UMBER_INST_GLASS = 16,
    UMBER_INST_GLOW = 64,
    UMBER_INST_SHADOW = 128,
};

enum {
    UMBER_GPU_MAT_FLAG_LEGACY = 1u << 16,
};

/* Packed GPU material row (12 float4/uint4 rows = 192 bytes; matches GpuMaterial in shapes.slang). */
typedef struct umber_gpu_material {
    float base_colour[4]; /* linear rgb when shaded/transmissive, sRGB when unshaded opaque; straight a */
    float emission[4]; /* linear emission rgb * strength; w = strength */
    float absorption_glow[4]; /* absorption rgb + emission_glow */
    float tint[4]; /* premultiplied linear/sRGB tint (straight for legacy compat) + tint alpha */
    float rim_light_colour[4];
    float rim_light_colour2[4];
    float fallback_tail[4]; /* linear fallback rgb when shaded fallback, sRGB otherwise; w = rim_light_tail */
    float surface[4]; /* metallic, inv_2soft, transmission, ior */
    float optics[4]; /* f0_d (normal-incidence dielectric Fresnel), refraction, rim_band, rim_curve */
    float grade[4]; /* edge_gain, rim_scatter, vivid, studio_gain */
    float depth_rim[4]; /* elevation, bulge, rim_light_width, rim_light_angle */
    uint32_t meta[4]; /* flags (+ UMBER_GPU_MAT_FLAG_LEGACY), rim_softness bits, dome_rb bits, inv_rough_norm bits */
} umber_gpu_material;

_Static_assert(sizeof(umber_gpu_material) == 192, "umber_gpu_material must match shaders/shapes.slang GpuMaterial");

typedef struct umber_gpu_studio_light {
    float dir_hx[4]; /* dir.xyz, half_angle_x trig (+sin if <= pi/4, else -cos) */
    float right_hy[4]; /* ldexp-scaled right.xyz, half_angle_y trig (+sin if <= pi/4, else -cos) */
    float radiance[4]; /* radiance.rgb, lights[0].radiance[3] holds shadow_alpha */
} umber_gpu_studio_light;

/* Packed GPU studio block (16 float4/uint4 rows = 256 bytes; matches GpuStudio in shapes.slang). */
typedef struct umber_gpu_studio {
    umber_gpu_studio_light lights[UMBER_MAX_STUDIO_LIGHTS];
    float ambient_zenith[4]; /* rgb, shadow_dir[0] */
    float ambient_horizon[4]; /* rgb, shadow_dir[1] */
    float ambient_nadir[4]; /* rgb, shadow_blur_scale */
    uint32_t meta[4]; /* light_count, precomputed diffuse_env.rgb float bits */
} umber_gpu_studio;

_Static_assert(sizeof(umber_gpu_studio) == 256, "umber_gpu_studio must match shaders/shapes.slang GpuStudio");

typedef struct umber_take {
    uint32_t lens;
    uint32_t element;
    int32_t region[4];
    int factor;
    float sigma;
    float radius;
    bool aliased;
    bool copy_only;
    bool linear_light;
    bool has_rim;
    bool scratch;
    int32_t rim_region[4];
    int rim_factor;
    float rim_sigma;
    float rim_radius;
} umber_take;

typedef enum umber_pipeline {
    UMBER_PIPE_FLAT = 0, /* UMBER_I_FILL, UMBER_I_GRADIENT, flat UMBER_I_BORDER */
    UMBER_PIPE_SOLID, /* UMBER_I_ARC, UMBER_I_SHADOW */
    UMBER_PIPE_TEXTURED, /* UMBER_I_IMAGE, UMBER_I_GLYPH */
    UMBER_PIPE_LENS, /* UMBER_I_LENS */
    UMBER_PIPE_PUNCH, /* UMBER_PUNCH (UMBER_I_FILL with PUNCH blend) */
    UMBER_PIPE_LIT_BORDER, /* directional/specular UMBER_I_BORDER (p[2] > 0) */
    UMBER_PIPE_MATERIAL_OPAQUE, /* opaque and fallback UMBER_I_MATERIAL */
    UMBER_PIPE_MATERIAL_GLASS, /* transmissive UMBER_I_MATERIAL and lowered UMBER_LENS */
    UMBER_PIPE_MATERIAL_GLOW, /* additive outer emission glow for UMBER_I_MATERIAL */
    UMBER_PIPE_COUNT,
} umber_pipeline;

typedef struct umber_op {
    enum { UMBER_OP_DRAW, UMBER_OP_TAKE, UMBER_OP_COMPOSE } kind;
    uint32_t first, count;
    umber_pipeline pipe;
    int32_t area[4];
    umber_take take;
} umber_op;

typedef struct umber_plan {
    uint64_t frame;
    uint64_t plan_generation; /* non-zero monotonic id for live core plans; 0 for external/replay/prepare */
    uint64_t image_loss_generation; /* backend volatile image loss generation seen when planning */
    uint32_t recording;
    bool no_lenses; /* capability used when planning a live frame */
    bool no_blur; /* blur capability used when planning a live frame */
    bool split_pipelines; /* pipeline split mode used when planning a live frame */
    uint32_t max_render_width; /* render width limit used when planning a live frame */
    uint32_t max_render_height; /* render height limit used when planning a live frame */
    bool replay; /* uses the kept frame's original ops */
    bool replay_presented; /* replay captures the presented swapchain image */
    bool fold_first_fill; /* instance 0 is an opaque sharp fill covering [0, 0, fold_cover] */
    int replay_w; /* exact target width required for replay */
    int replay_h; /* exact target height required for replay */
    uint32_t replay_swap_format; /* exact swapchain VkFormat required for presented replay */
    bool (*replan)(void *data, struct umber_plan *out); /* rebuilds live plan for a recovered backend */
    void *replan_data;
    const umber_instance *instances;
    const uint8_t *inst_kinds; /* optional UMBER_STAT_* per instance (NULL for external plans) */
    uint32_t instance_count;
    const umber_op *ops;
    uint32_t op_count;
    uint32_t main_op;
    float clear[4]; /* premultiplied RGBA */
    float folded_clear[4]; /* premultiplied RGBA when instance 0 folds into clear */
    float scratch_clear[4]; /* premultiplied RGBA for screen-space backdrop scratch clears */
    float fold_cover[2]; /* max [x1, y1] extent covered by instance 0 and its clip */
    const uint8_t *atlas; /* R8, UMBER_ATLAS_SIDE bytes per row */
    int32_t atlas_dirty[4];
    int32_t atlas_dirty_rects[UMBER_ATLAS_DIRTY_MAX][4];
    uint32_t atlas_dirty_count;
    const umber_gpu_material *materials;
    uint32_t material_count;
    umber_gpu_studio studio;
    bool has_materials;
    float text_inv_gamma; /* reciprocal text gamma (<= 0 defaults to 1.0 identity) */
    float text_contrast; /* [0.0, 1.0] dark-on-light text edge contrast */
} umber_plan;

enum {
    UMBER_FRAME_DRAWN = 1,
    UMBER_FRAME_SKIPPED,
    UMBER_FRAME_BUSY, /* window acquire or in-flight slot wait timed out */
    UMBER_FRAME_STALE, /* target stale check fired before acquire */
    UMBER_FRAME_PRESENT_OUT_OF_DATE,
    UMBER_FRAME_REPLAN, /* device recovery changed the lens capability */
};

static inline bool umber_frame_submitted(int result) {
    return result == UMBER_FRAME_DRAWN || result == UMBER_FRAME_PRESENT_OUT_OF_DATE;
}

typedef struct umber_backend_ops {
    int (*image)(umber_backend *b, uint32_t slot, int w, int h, const uint8_t *rgba);
    int (*image_ex)(umber_backend *b, uint32_t slot, int w, int h, const uint8_t *rgba, uint32_t flags);
    int (*image_take)(umber_backend *b, uint32_t slot, int w, int h, uint8_t *rgba,
                      void (*free_fn)(void *ctx, uint8_t *rgba), void *free_ctx, uint32_t flags);
    int (*image_subrect)(umber_backend *b, uint32_t slot, int x, int y, int w, int h, const uint8_t *rgba,
                         uint32_t flags);
    int (*image_lost)(const umber_backend *b, uint32_t slot);
    void (*drop_image)(umber_backend *b, uint32_t slot);
    umber_target *(*offscreen)(umber_backend *b, int w, int h, int background, char *why, size_t why_size);
    int (*resize)(umber_target *t, int w, int h);
    void (*size)(const umber_target *t, int *w, int *h);
    void (*capture)(umber_target *t);
    int (*captured)(const umber_target *t, int *w, int *h);
    int (*read)(umber_target *t, uint8_t *rgba, size_t capacity);
    int (*done)(umber_target *t);
    void (*close_target)(umber_target *t);
    int (*frame)(umber_backend *b, umber_target *t, const umber_plan *plan, umber_record *record);
    int (*apart)(umber_backend *b);
    int (*lost)(umber_backend *b);
    int (*ready)(umber_target *t);
    int (*wait_presents)(umber_target *t, uint32_t max_in_flight, uint64_t timeout_ns);
    int (*finish)(umber_backend *b, umber_record *record);
    int (*finished)(umber_backend *b, umber_record *record);
    void (*info)(const umber_backend *b, umber_backend_info *out);
    int (*prepare)(umber_backend *b, const umber_plan *plan);
    uint64_t (*memory)(umber_backend *b);
    int (*device_identity)(umber_backend *b, umber_device_identity *out);
    const char *(*error)(umber_backend *b);
    void (*destroy)(umber_backend *b);
} umber_backend_ops;

struct umber_backend {
    const umber_backend_ops *ops;
    umber *core;
    uint64_t next_frame;
    uint64_t atlas_generation;
    uint64_t image_loss_generation;
    bool no_lenses; /* skips UMBER_OP_TAKE and draws lens fallbacks */
    bool no_blur; /* skips blurred UMBER_OP_TAKE while allowing copy-only takes */
    bool split_pipelines; /* splits flat/solid/textured/lens into separate draw ops */
    bool compact_batch; /* separates compact-eligible fills/glyphs when split_pipelines is false */
    uint32_t max_render_width; /* 0 if unbounded; caps target and lens texture width */
    uint32_t max_render_height; /* 0 if unbounded; caps target and lens texture height */
    uint64_t last_slot_wait_ns; /* ring slot fence settle wait on the most recent frame */
};

uint64_t umber_atlas_generation(umber_backend *b);
const uint8_t *umber_atlas_pixels(umber_backend *b, int32_t dirty[4], int32_t rects[UMBER_ATLAS_DIRTY_MAX][4],
                                  uint32_t *rect_count);

struct umber_target {
    umber_backend *backend;
    int background;
    bool dynamic_extent; /* extent may change during swapchain acquire */
    bool folded_clear; /* backend applied deferred fold_first_fill on last frame */
    bool last_drawn;
    bool last_busy;
    umber_stale_check stale_check;
    void *stale_ctx;
    int submitted_width; /* physical target width submitted on last frame, or 0 if unverified */
    int submitted_height; /* physical target height submitted on last frame, or 0 if unverified */
};

#endif
