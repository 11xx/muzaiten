/* umber: C11 GPU renderer for Clay-style command lists (Vulkan and WebGPU).
 * Source-level API versioned with PVP; no stable ABI is promised yet.
 * Single-threaded per backend and its single core; full details in DEVELOPMENT.md. */
#ifndef UMBER_H
#define UMBER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UMBER_VERSION "0.1.4.0"
#define UMBER_VERSION_MAJOR 0
#define UMBER_VERSION_MINOR 1
#define UMBER_VERSION_PATCH 4
#define UMBER_VERSION_TWEAK 0

typedef struct umber umber;
typedef struct umber_backend umber_backend;
typedef struct umber_target umber_target;

typedef enum umber_kind {
    UMBER_FILL = 1, /* rounded box in colour */
    UMBER_GRADIENT, /* colour to colour2 at p[0] degrees (0 right, 90 down) */
    UMBER_BORDER, /* band p[0] px wide; p[2] mode (0 flat, 1 gradient, 2 specular), p[1] deg, p[3] tail */
    UMBER_ARC, /* band p[0] px wide in circle, p[1] start turns, p[2] sweep turns */
    UMBER_SHADOW, /* rounded box blurred with Gaussian sigma p[0] / 2 */
    UMBER_TEXT, /* UTF-8 text at p[0] px, weight p[1], pen-on-edge if p[2] != 0 */
    UMBER_IMAGE, /* image ref (1..UMBER_MAX_IMAGES) tinted by colour; optional UV crop p={u0,v0,u1,v1} */
    UMBER_LENS, /* blurred and bent backdrop from frame.lenses[ref] */
    UMBER_PUNCH, /* clears colour and alpha under the rounded box coverage */
    UMBER_TURN, /* rotates the next ref commands p[0] deg clockwise around box centre */
    UMBER_MATERIAL, /* material surface from frame.placements[ref] */
} umber_kind;

enum {
    UMBER_BORDER_FLAT = 0, /* uniform colour (default when p[2] == 0) */
    UMBER_BORDER_GRADIENT = 1, /* linear colour to colour2 at p[1] degrees */
    UMBER_BORDER_SPECULAR = 2, /* symmetric rim: colour to colour2 (0..0.38..0.62) to lerp(colour2, colour, p[3]) */
};

#define UMBER_BACKDROP_SCREEN UINT32_MAX

enum {
    UMBER_UNREFLECTED = 255, /* command.reflect value excluded from every glass backdrop */
};

/* Lens parameters referenced by UMBER_LENS; fallbacks follow the lens command. */
typedef struct umber_lens {
    float deviation, reach, band, scatter, vivid, opacity;
    float fold, waist, span;
    float tint[4];
    uint32_t backdrop;
    uint32_t fallbacks;
    float rim_curve; /* 0: uniform k^2 rim; (0..1]: convex meniscus with straight-edge taper */
    uint32_t reflect_sources; /* bitmask over command.reflect groups 0..31; 0 selects all */
} umber_lens;

enum {
    UMBER_MAX_STUDIO_LIGHTS = 4,
};

typedef enum umber_frost_space {
    UMBER_FROST_LINEAR = 0, /* default material frost space; shaders currently grade in encoded sRGB */
    UMBER_FROST_EXACT = 1, /* encoded-sRGB blur and exact Liquid Glass grade order */
} umber_frost_space;

typedef enum umber_light_anchor {
    UMBER_ANCHOR_SCREEN = 0, /* studio and rim lighting anchored to the full viewport */
    UMBER_ANCHOR_ELEMENT = 1, /* studio and rim lighting anchored to the element box */
} umber_light_anchor;

typedef enum umber_material_flags {
    UMBER_MATERIAL_FLAG_EXACT = 1u << 0, /* exact Liquid Glass mode (also via UMBER_FROST_EXACT) */
    UMBER_MATERIAL_FLAG_ANCHOR_ELEMENT = 1u << 1, /* box-anchored lighting (also via UMBER_ANCHOR_ELEMENT) */
    UMBER_MATERIAL_FLAG_TINT_OVERRIDE = 1u << 2, /* placement.tint overrides material.tint */
    UMBER_MATERIAL_FLAG_RIM_LIGHT_OVERRIDE = 1u << 3, /* placement rim light overrides material */
    UMBER_MATERIAL_FLAG_MITRED_CORNERS = 1u << 4, /* mitred 45-degree cut-glass corner bevel when r_i < rim_band */
} umber_material_flags;

/* Rectangular studio softbox evaluated by angular extent on the reflection sphere. */
typedef struct umber_material_light {
    float dir[3];
    float right[3];
    float half_angle_x;
    float half_angle_y;
    float radiance[3];
} umber_material_light;

/* Frame-level studio lighting rig and elevation shadow geometry parameters. */
typedef struct umber_studio {
    uint32_t light_count;
    umber_material_light lights[UMBER_MAX_STUDIO_LIGHTS];
    float ambient_zenith[3];
    float ambient_horizon[3];
    float ambient_nadir[3];
    float shadow_dir[2];
    float shadow_blur_scale;
    float shadow_alpha;
} umber_studio;

/* Shareable 2D surface material appearance; full property semantics in DEVELOPMENT.md. */
typedef struct umber_material {
    float base_colour[4];
    float metallic;
    float roughness;
    float emission[4];
    float emission_glow;
    float transmission;
    float frost;
    umber_frost_space frost_space;
    float refraction;
    float ior;
    float absorption[4];
    float rim_band;
    float rim_curve;
    float edge_gain;
    float rim_scatter;
    float rim_softness;
    float vivid;
    float tint[4];
    umber_light_anchor light_anchor;
    float rim_light_colour[4];
    float rim_light_colour2[4];
    float rim_light_width;
    float rim_light_angle;
    float rim_light_tail;
    float studio_gain;
    float elevation;
    float bulge;
    float fallback_colour[4];
    uint32_t flags;
} umber_material;

/* Per-draw material placement referenced by UMBER_MATERIAL via command.ref. */
typedef struct umber_material_placement {
    uint32_t material;
    uint32_t backdrop;
    uint32_t fallbacks;
    uint32_t flags;
    float opacity;
    float fold;
    float waist;
    float span;
    float tint[4];
    float rim_light_colour[4];
    float rim_light_colour2[4];
    float rim_light_angle;
    uint32_t reflect_sources; /* bitmask over command.reflect groups 0..31; 0 selects all */
} umber_material_placement;

/* One drawing command; positions are target pixels, colours straight RGBA (red low). */
typedef struct umber_command {
    uint16_t kind;
    uint16_t clip; /* 0 or 1-based index into umber_frame.clips */
    uint32_t element; /* caller element id for record attribution */
    float x, y, w, h;
    float radii[4]; /* top-left, top-right, bottom-right, bottom-left */
    uint32_t colour, colour2;
    float p[4]; /* per-kind parameters (see umber_kind) */
    uint32_t ref; /* image slot, font family, lens/placement index, or turn count */
    uint32_t length; /* byte length of text */
    const char *text; /* UTF-8 text; borrowed until umber_draw returns */
    uint16_t plane; /* elevation plane; screen-space glass reads commands with plane < glass.plane */
    uint8_t reflect; /* source group 0..31; UMBER_UNREFLECTED (255) and 32..254 are unreflected */
    uint8_t reserved;
} umber_command;

/* Frame command list; all arrays are borrowed until umber_draw / umber_prepare returns. */
typedef struct umber_frame {
    const umber_command *commands;
    uint32_t count;
    const int32_t *clips; /* x, y, width, height tuples in pixels */
    uint32_t clip_count;
    const umber_lens *lenses;
    uint32_t lens_count;
    uint32_t clear; /* straight RGBA clear colour */
    const umber_material *materials;
    uint32_t material_count;
    const umber_material_placement *placements;
    uint32_t placement_count;
    const umber_studio *studio;
} umber_frame;

enum {
    UMBER_MAX_FACES = 128,
    UMBER_MAX_IMAGES = 2048,
};

/* Font face descriptor; path or data bytes are copied by umber_open / umber_faces. */
typedef struct umber_face {
    const char *path;
    const void *data;
    size_t size;
    long index;
    int weight;
    int family;
    int group;
} umber_face;

enum {
    UMBER_SPANS = 7,
    UMBER_STAT_KINDS = 10,
    UMBER_MAX_PASSES = 320,
    UMBER_MAX_ELEMENTS = 512,
    UMBER_MAX_LENS_ROWS = 128,
};

typedef enum umber_stat_kind {
    UMBER_STAT_FILL,
    UMBER_STAT_GRADIENT,
    UMBER_STAT_BORDER,
    UMBER_STAT_ARC,
    UMBER_STAT_SHADOW,
    UMBER_STAT_IMAGE,
    UMBER_STAT_GLYPH,
    UMBER_STAT_LENS,
    UMBER_STAT_PUNCH,
    UMBER_STAT_MATERIAL,
} umber_stat_kind;

typedef enum umber_span {
    UMBER_SPAN_INTAKE,
    UMBER_SPAN_BATCH,
    UMBER_SPAN_UPLOAD,
    UMBER_SPAN_RECORD,
    UMBER_SPAN_SUBMIT,
    UMBER_SPAN_PRESENT,
    UMBER_SPAN_WAIT,
} umber_span;

typedef enum umber_record_what {
    UMBER_RECORD_ELEMENTS = 1, /* per-element and per-lens rows */
    UMBER_RECORD_PASSES = 2, /* per-pass GPU timestamps */
    UMBER_RECORD_LENSES = 4, /* per-lens rows without element rows */
    UMBER_RECORD_KINDS = 8, /* per-primitive-kind instance and pixel counts */
    UMBER_RECORD_VIEWPORT_AREA = 16, /* viewport-intersected per-kind quad pixel counts */
    UMBER_RECORD_DIAGNOSTICS = 32, /* per-text placement and measurement CPU sub-timings */
} umber_record_what;

typedef enum umber_record_flag {
    UMBER_RECORD_SKIPPED = 1, /* backend skipped drawing the frame */
    UMBER_RECORD_GPU_TIMED = 2, /* gpu_ns and passes came from backend timestamps */
    UMBER_RECORD_ELEMENTS_OVERFLOW = 4, /* frame had more distinct elements than UMBER_MAX_ELEMENTS */
    UMBER_RECORD_VIEWPORT_PIXELS = 8, /* viewport_kind_pixels matches submitted viewport extent */
    UMBER_RECORD_VIEWPORT_EXTENT = 16, /* viewport_width and viewport_height hold verified submitted extent */
    UMBER_RECORD_BUSY = 32, /* backend skipped drawing because window acquire or frame slot timed out */
    UMBER_RECORD_STALE = 64, /* backend skipped drawing because target stale check fired pre-acquire */
    UMBER_RECORD_OUT_OF_DATE = 128, /* frame submitted but window present was rejected as out of date */
} umber_record_flag;

typedef enum umber_poll_status {
    UMBER_POLL_ERROR = -1, /* invalid arguments, device/backend error, or lost backend */
    UMBER_POLL_PENDING = 0, /* frame is still executing on the backend */
    UMBER_POLL_COMPLETE = 1, /* frame finished; GPU timing fields populated when available */
    UMBER_POLL_EXPIRED = 2, /* record is from another core, skipped/forgotten, already settled, or evicted */
} umber_poll_status;

enum {
    UMBER_BACKEND_CACHE_ID_SIZE = 256,
};

/* Non-blocking snapshot of backend capabilities, recovery state, and stable cache identity. */
typedef struct umber_backend_info {
    uint32_t max_render_width; /* 0 if unbounded */
    uint32_t max_render_height; /* 0 if unbounded */
    bool no_lenses; /* true when backend omits glass backdrop takes */
    bool no_blur; /* true when backend omits blurred backdrop takes */
    bool background_apart; /* true when background targets run on a separate GPU queue */
    bool lost; /* true when backend suffered an unrecoverable loss */
    uint64_t device_generation; /* starts at 1 on open; increments on every device recovery or switch */
    uint32_t recovered_devices;
    uint32_t recovered_memory;
    uint32_t recovered_surfaces;
    uint32_t recovered_cpu;
    char cache_id[UMBER_BACKEND_CACHE_ID_SIZE]; /* stable machine-readable backend/driver identity */
} umber_backend_info;

typedef struct umber_pass_time {
    char name[24];
    uint32_t element;
    uint64_t gpu_ns;
} umber_pass_time;

typedef struct umber_element_cost {
    uint32_t element;
    uint32_t commands;
    uint32_t instances;
    uint32_t glyphs;
    uint64_t pixels; /* clipped instance quad area in pixels */
    uint64_t gpu_ns;
    uint64_t cpu_ns;
    float box[4]; /* x, y, width, height union clipped to each command's clip */
} umber_element_cost;

typedef enum umber_lens_outcome {
    UMBER_LENS_GLASS = 0,
    UMBER_LENS_NO_BACKDROPS,
    UMBER_LENS_TOO_MANY,
    UMBER_LENS_PAST_BUDGET,
    UMBER_LENS_BACKDROP_AFTER,
    UMBER_LENS_UNNAMED,
    UMBER_LENS_UNSEEN,
    UMBER_LENS_DISABLED,
} umber_lens_outcome;

typedef struct umber_lens_row {
    uint32_t element;
    uint32_t command;
    uint32_t outcome; /* umber_lens_outcome */
    float box[4]; /* x, y, width, height */
    int32_t region[4];
    uint32_t backdrop; /* resolved command index when taken in place, or UMBER_BACKDROP_SCREEN */
} umber_lens_row;

/* Per-frame timing and counts (times in nanoseconds); GPU times fill on umber_finish. */
typedef struct umber_record {
    uint64_t frame;
    uint64_t core_id; /* non-zero identity of the core that produced this record */
    uint32_t recorded; /* umber_record_what bitmask */
    uint32_t flags; /* umber_record_flag bitmask */
    uint64_t cpu_ns[UMBER_SPANS];
    uint64_t gpu_ns;
    uint32_t commands, instances, draws, pipeline_binds, descriptor_binds, pass_breaks;
    uint32_t kind_instances[UMBER_STAT_KINDS];
    uint64_t kind_pixels[UMBER_STAT_KINDS]; /* clipped quad pixel area per instance kind */
    int viewport_width; /* submitted physical target width when UMBER_RECORD_VIEWPORT_EXTENT is set */
    int viewport_height; /* submitted physical target height when UMBER_RECORD_VIEWPORT_EXTENT is set */
    uint64_t viewport_kind_pixels[UMBER_STAT_KINDS]; /* viewport-intersected quad area per instance kind */
    uint32_t lenses, lens_fallbacks;
    uint64_t bytes_uploaded, instance_bytes, glyph_bytes, image_bytes, material_bytes;
    uint32_t atlas_hits, atlas_misses, atlas_evictions;
    uint32_t runs_shaped, run_hits, glyphs_shaped, glyphs_drawn;
    uint32_t texts_past_box;
    uint32_t texts_measured, measure_runs_shaped, measure_run_hits;
    uint32_t recovered_devices, recovered_memory, recovered_surfaces, recovered_cpu;
    uint64_t memory_allocated;
    uint32_t overlay_commands, overlay_instances;
    uint64_t overlay_ns;
    uint32_t backdrop_passes, backdrop_instances;
    uint32_t pass_count;
    uint32_t lens_row_count;
    uint32_t element_count;
    umber_pass_time passes[UMBER_MAX_PASSES];
    umber_lens_row lens_rows[UMBER_MAX_LENS_ROWS];
    umber_element_cost elements[UMBER_MAX_ELEMENTS];
} umber_record;

/* Per-frame CPU optimizer and text sub-timings (ns) and pre-optimization counts. */
typedef struct umber_diagnostics {
    uint64_t frame;
    uint64_t measure_ns;
    uint64_t placement_ns;
    uint64_t lens_plan_ns;
    uint64_t coalesce_ns;
    uint64_t occlusion_ns;
    uint64_t batch_ns;
    uint64_t material_compact_ns;
    uint64_t slot_wait_ns;
    uint64_t atlas_dirty_texels;
    uint32_t instances_before_optimization;
    uint32_t instances_after_optimization;
} umber_diagnostics;

typedef enum umber_glass {
    UMBER_GLASS_FULL = 0, /* full Gaussian kernel and refraction */
    UMBER_GLASS_REDUCED, /* shorter Gaussian kernel, with refraction */
    UMBER_GLASS_FALLBACK, /* render fallbacks without sampling the backdrop */
} umber_glass;

/* Returns default opaque white dielectric material (UMBER_FROST_LINEAR, IOR 1.5, roughness 0.15). */
umber_material umber_default_material(void);
/* Returns default two-softbox studio rig and shadow geometry parameters. */
umber_studio umber_default_studio(void);
/* Returns default placement referencing MATERIAL with opacity 1.0 and no fold or overrides. */
umber_material_placement umber_default_placement(uint32_t material);

/* Selects glass quality for subsequent frames. Defaults to FULL. Invalid values are ignored.
 * Backends without glass support use caller fallbacks (or fallback_colour when fallbacks == 0). */
void umber_glass_mode(umber *g, umber_glass mode);

enum {
    UMBER_LENS_MAX_COUNT = 64, /* maximum admitted backdrop lenses per frame */
    UMBER_LENS_LARGEST_FACTOR = 16, /* maximum power-of-two downsample factor */
};

#define UMBER_LENS_BUDGET_BYTES (UINT64_C(128) << 20) /* 128 MiB per-frame lens blur texture budget */

/* Optional 2D clockwise turn (cosine, sine, pivot centre in target pixels) matching UMBER_TURN. */
typedef struct umber_lens_turn {
    bool active;
    float cosine;
    float sine;
    float cx;
    float cy;
} umber_lens_turn;

/* Pre-build input for side-effect-free lens backdrop planning and budget estimation. */
typedef struct umber_lens_estimate_input {
    float x, y, w, h;
    float radii[4];
    umber_lens_turn turn;
    umber_lens lens;
    float bulge;
    float rim_softness;
    bool legacy_sizing;
    bool linear_light;
    bool mitred;
    bool unseen;
    uint32_t faults;
    umber_glass glass;
    uint32_t max_render_width;
    uint32_t max_render_height;
} umber_lens_estimate_input;

/* Per-lens backdrop planning result and byte charge (outcome uses umber_lens_outcome). */
typedef struct umber_lens_estimate {
    uint32_t command_index;
    uint64_t bytes;
    int32_t region[4];
    int factor;
    float sigma;
    float radius;
    bool has_rim;
    int32_t rim_region[4];
    int rim_factor;
    float rim_sigma;
    float rim_radius;
    bool copy_only;
    uint8_t outcome;
} umber_lens_estimate;

/* Frame-level backdrop lens count and byte-budget admission summary. */
typedef struct umber_frame_lens_summary {
    uint32_t candidate_count;
    uint32_t admitted_count;
    uint32_t dropped_count;
    uint64_t total_bytes;
    uint64_t admitted_bytes;
    bool over_count;
    bool over_budget;
} umber_frame_lens_summary;

/* Side-effect-free pre-build estimator for one lens or transmissive material backdrop take.
 * Uses caller-supplied visibility (input->unseen, lens.opacity, positive finite w/h) and faults;
 * does not evaluate clip culling or frame command-order (UMBER_LENS_BACKDROP_AFTER). */
umber_lens_estimate umber_estimate_lens(const umber_lens_estimate_input *input);
/* Side-effect-free batch estimator applying the 64-lens and 128 MiB admission limits in order.
 * Uses per-item caller-supplied visibility and faults; does not check frame command order. */
umber_frame_lens_summary umber_estimate_lenses(const umber_lens_estimate_input *inputs, uint32_t count,
                                               umber_lens_estimate *out_items, uint32_t out_capacity,
                                               uint32_t *out_count);
/* Side-effect-free frame estimator matching core's plan_frame_lenses() over an umber_frame for a
 * blur- and lens-capable, fault-free (faults == 0) backend under the given glass tier and caps. */
umber_frame_lens_summary umber_estimate_frame_lenses(const umber_frame *frame, umber_glass glass,
                                                     uint32_t max_render_width, uint32_t max_render_height,
                                                     umber_lens_estimate *out_items, uint32_t out_capacity,
                                                     uint32_t *out_count);

/* Perceptual text gamma compensation and dark-on-light edge contrast tuning. */
typedef struct umber_text_optics {
    float gamma; /* [1.0, 3.0]; 1.0 disables gamma compensation */
    float contrast; /* [0.0, 1.0]; perceptual edge contrast for dark-on-light text */
} umber_text_optics;

/* Returns umber's calibrated default text optics. */
umber_text_optics umber_text_optics_default(void);
/* Sets G's text optics for subsequent frames, clamping finite out-of-range values. */
void umber_set_text_optics(umber *g, umber_text_optics optics);
/* Returns G's active text optics (or defaults when G is NULL). */
umber_text_optics umber_text_optics_get(const umber *g);
/* Enables continuous unhinted layout scaling (metrics, advances, carets, selections) across whole-pixel
 * and strike boundaries (default false keeps hinted integer sizes). */
void umber_set_text_continuous(umber *g, bool continuous);
/* Returns whether continuous-scale text mode is active on G (false when G is NULL). */
bool umber_text_continuous(const umber *g);

#define UMBER_HAS_TEXT_QUARTER 1
/* At hinted sizes, round horizontal glyph origins to quarter pixels for monochrome outlines
 * and whole pixels for other strikes. The default floors origins. Remeasure after changing
 * this setting, since ink bounds can change. Fractional and continuous sizes are unaffected. */
void umber_set_text_quarter(umber *g, bool enabled);

/* Opens one core on BACKEND (or NULL to measure only), copying FACES.
 * A backend accepts one live core at a time.
 * Returns NULL and writes WHY (non-NULL when why_size > 0) on failure. */
umber *umber_open(umber_backend *backend, const umber_face *faces, int face_count, char *why, size_t why_size);
/* Frees G; close before closing its backend. Safe on NULL. */
void umber_close(umber *g);

/* Replaces G's faces, copying FACES and clearing glyph/run caches.
 * Returns 0 on failure (reason in umber_error), leaving previous faces intact. */
int umber_faces(umber *g, const umber_face *faces, int face_count);

/* Closes BACKEND after its core and all its targets are closed. Safe on NULL. */
void umber_backend_close(umber_backend *backend);

/* Creates an offscreen target of W x H pixels on BACKEND.
 * Returns NULL and writes WHY (non-NULL when why_size > 0) on failure. */
umber_target *umber_offscreen_target(umber_backend *backend, int w, int h, char *why, size_t why_size);
/* Creates a background-lane offscreen target of W x H pixels on BACKEND.
 * Returns NULL and writes WHY (non-NULL when why_size > 0) on failure. */
umber_target *umber_background_target(umber_backend *backend, int w, int h, char *why, size_t why_size);
/* Returns non-zero if BACKEND runs background targets on a separate GPU queue. */
int umber_background_apart(umber_backend *backend);
/* Returns non-zero if BACKEND suffered an unrecoverable device loss. */
int umber_backend_lost(umber_backend *backend);
/* Populates *OUT with a side-effect-free snapshot of BACKEND; returns 1 on success, 0 on invalid args. */
int umber_backend_query_info(const umber_backend *backend, umber_backend_info *out);
/* Convenience wrapper querying the backend attached to core G; returns 0 if G has no backend or args are NULL. */
int umber_query_backend_info(const umber *g, umber_backend_info *out);

typedef enum umber_device_kind {
    UMBER_DEVICE_UNKNOWN = 0,
    UMBER_DEVICE_DISCRETE_GPU,
    UMBER_DEVICE_INTEGRATED_GPU,
    UMBER_DEVICE_VIRTUAL_GPU,
    UMBER_DEVICE_CPU,
    UMBER_DEVICE_OTHER,
} umber_device_kind;

typedef enum umber_device_id_flag {
    UMBER_DEVICE_ID_DRM_PRIMARY = 1u << 0, /* drm_primary_major / drm_primary_minor valid */
    UMBER_DEVICE_ID_DRM_RENDER = 1u << 1, /* drm_render_major / drm_render_minor valid */
    UMBER_DEVICE_ID_PCI_BDF = 1u << 2, /* pci_domain / pci_bus / pci_device / pci_function valid */
} umber_device_id_flag;

/* Kernel-level identity of the active rendering device; generation is 0 when inactive. */
typedef struct umber_device_identity {
    uint64_t generation; /* monotonic non-zero device generation on this backend */
    umber_device_kind kind;
    uint32_t flags; /* umber_device_id_flag bitmask */
    int64_t drm_primary_major;
    int64_t drm_primary_minor;
    int64_t drm_render_major;
    int64_t drm_render_minor;
    uint32_t pci_domain;
    uint32_t pci_bus;
    uint32_t pci_device;
    uint32_t pci_function;
} umber_device_identity;

/* Writes G's active rendering device identity into *OUT; returns 1 if available, else 0 leaving *OUT zeroed. */
int umber_device_info(const umber *g, umber_device_identity *out);
/* Resizes TARGET to W x H pixels without blocking; returns 0 on failure. */
int umber_target_resize(umber_target *target, int w, int h);
/* Writes TARGET's current pixel dimensions into *W and *H. */
void umber_target_size(const umber_target *target, int *w, int *h);
/* Requests that the next frame drawn into TARGET retain pixels for readback. */
void umber_target_capture(umber_target *target);
/* Writes the captured frame's pixel dimensions into *W and *H; returns 0 if none. */
int umber_target_captured(const umber_target *target, int *w, int *h);
/* Side-effect-free non-blocking query: returns non-zero when TARGET's captured frame is ready to read. */
int umber_target_done(umber_target *target);
/* Returns non-zero without blocking if TARGET's lane has a free frame slot now. */
int umber_target_ready(umber_target *target);
/* Waits until at most MAX_IN_FLIGHT presents remain unpresented on TARGET, bounded by TIMEOUT_NS.
 * Returns 1 when satisfied (or when unsupported / non-window target), 0 on timeout, -1 on error. */
int umber_target_wait_presents(umber_target *target, uint32_t max_in_flight, uint64_t timeout_ns);
typedef bool (*umber_stale_check)(void *ctx);
/* Registers an optional pre-acquire stale-frame callback on TARGET (NULL clears it).
 * Returning true before swapchain acquire skips the frame cleanly without acquiring or stalling. */
void umber_target_set_stale_check(umber_target *target, umber_stale_check check, void *ctx);
/* Copies TARGET's captured premultiplied RGBA pixels into RGBA; returns 0 on failure. */
int umber_target_read(umber_target *target, uint8_t *rgba, size_t capacity);
/* Closes TARGET; window targets block for pending presents. Safe on NULL. */
void umber_target_close(umber_target *target);

/* Flags for umber_image_ex/take/subrect; if OPAQUE and TRANSPARENT are both set, TRANSPARENT wins. */
typedef enum umber_image_flag {
    UMBER_IMAGE_OPAQUE = 1u << 0, /* caller guarantees all alpha == 255; skip CPU alpha scan */
    UMBER_IMAGE_TRANSPARENT = 1u << 1, /* caller guarantees image has alpha; skip CPU alpha scan */
    UMBER_IMAGE_VOLATILE = 1u << 2, /* caller owns rehydration; backend drops CPU pixel mirror */
} umber_image_flag;

/* Uploads straight RGBA pixels to slot REF (1..UMBER_MAX_IMAGES), copying RGBA.
 * W and H must fit the backend's texture limit and the pixel bytes must fit in size_t.
 * Returns 0 on failure (reason in umber_error), leaving REF without an image. */
int umber_image(umber *g, uint32_t ref, int w, int h, const uint8_t *rgba);
/* Uploads straight RGBA pixels to slot REF with umber_image_flag hints (0 matches umber_image).
 * Same-size resident updates reuse GPU storage in place; returns 0 on failure, leaving REF empty. */
int umber_image_ex(umber *g, uint32_t ref, int w, int h, const uint8_t *rgba, uint32_t flags);
/* Transfers ownership of caller-allocated RGBA to slot REF with umber_image_flag hints.
 * Releases non-NULL RGBA via FREE_FN(FREE_CTX, RGBA) (or free) on both success and failure. */
int umber_image_take(umber *g, uint32_t ref, int w, int h, uint8_t *rgba, void (*free_fn)(void *ctx, uint8_t *rgba),
                     void *free_ctx, uint32_t flags);
/* Updates bounded sub-rectangle (X, Y, W, H) of resident slot REF with straight RGBA pixels.
 * Rejects out-of-bounds or missing slots without dropping REF; returns 0 on failure. */
int umber_image_subrect(umber *g, uint32_t ref, int x, int y, int w, int h, const uint8_t *rgba, uint32_t flags);
/* Returns non-zero if slot REF currently holds a live image (0 if empty or volatile-lost). */
int umber_has_image(const umber *g, uint32_t ref);
/* Returns non-zero if volatile slot REF was dropped on VRAM reclaim or device reset.
 * Cleared on the next upload to REF or umber_image_drop(g, REF). */
int umber_image_was_lost(const umber *g, uint32_t ref);
/* Drops image REF (clearing any volatile-lost state); GPU storage frees after in-flight frames. */
void umber_image_drop(umber *g, uint32_t ref);

/* Sets optional record sections (umber_record_what mask) for subsequent frames. */
void umber_recording(umber *g, uint32_t what);

typedef enum umber_fault {
    UMBER_FAULT_UNDITHERED = 1,
    UMBER_FAULT_COARSE = 2,
    UMBER_FAULT_ALIASED = 4,
    UMBER_FAULT_UNBLURRED = 8,
} umber_fault;

/* Enables deliberate lens faults (umber_fault mask) for quality-gate testing. */
void umber_faults(umber *g, uint32_t faults);

typedef enum umber_optimizer_disable {
    UMBER_OPT_NO_BATCH = 1u << 0, /* disable cross-pipeline instance reordering */
    UMBER_OPT_NO_OCCLUSION = 1u << 1, /* disable clear-fill culling and opaque occlusion splitting */
    UMBER_OPT_NO_COALESCE = 1u << 2, /* disable lens backdrop take coalescing */
    UMBER_OPT_NO_MATERIAL_COMPACT = 1u << 3, /* disable unused GPU material row compaction */
} umber_optimizer_disable;

/* Disables CPU optimizer passes (umber_optimizer_disable mask) for ablation profiling. */
void umber_optimizer(umber *g, uint32_t disable_mask);
/* Returns G's currently active umber_optimizer_disable bitmask. */
uint32_t umber_optimizer_disabled(const umber *g);

/* Pre-warms text, textures and pipelines for FRAME out of sight; returns 0 on failure. */
int umber_prepare(umber *g, const umber_frame *frame);

/* Draws FRAME into TARGET, borrowing FRAME and text pointers until return (returns 1 on draw/skip, 0 on error).
 * A non-NULL RECORD passed to a visible draw must remain valid until umber_forget_record(g, RECORD)
 * is called or a subsequent visible umber_draw replaces it. */
int umber_draw(umber *g, umber_target *target, const umber_frame *frame, umber_record *record);

/* Completes GPU timing for RECORD (or last visible draw if NULL); returns 0 on failure. */
int umber_finish(umber *g, umber_record *record);

/* Non-blocking completion poll for RECORD; populates GPU timings on UMBER_POLL_COMPLETE and marks it settled. */
umber_poll_status umber_poll_record(umber *g, umber_record *record);

/* Detaches RECORD from core's implicit-finish tracking before freeing it; safe if NULL or not tracked. */
void umber_forget_record(umber *g, const umber_record *record);

/* Reports distinct non-zero element IDs dropped past UMBER_MAX_ELEMENTS for RECORD (or the last
 * visible draw if NULL), writing the array pointer to *IDS and its length to *COUNT.
 * Returns 1 if the set is complete, or 0 if tracking was incomplete or RECORD is not current. */
int umber_overflow_elements(const umber *g, const umber_record *record, const uint32_t **ids, uint32_t *count);

/* Copies per-frame CPU diagnostics for RECORD (or the last visible draw if NULL) into *OUT.
 * Returns 1 if diagnostics are available for that frame, or 0 leaving *OUT zeroed. */
int umber_frame_diagnostics(const umber *g, const umber_record *record, umber_diagnostics *out);

typedef struct umber_extent {
    float width; /* widest line in pixels */
    float line; /* line height in pixels */
    uint32_t lines;
    uint32_t breaks; /* number of line starts after the first */
} umber_extent;

/* Measures UTF-8 TEXT at SIZE px and WEIGHT in FAMILY; writes up to CAPACITY break offsets.
 * SIZE must be positive and fit in int pixels; WRAP must be finite. Returns a zero extent on failure.
 * Needs no backend; borrows TEXT until return. */
umber_extent umber_measure(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family,
                           float wrap, uint32_t *breaks, uint32_t capacity);

typedef enum umber_ellipsize_mode {
    UMBER_ELLIPSIZE_START, /* keep a suffix after U+2026 */
    UMBER_ELLIPSIZE_END, /* keep a prefix before U+2026 */
} umber_ellipsize_mode;

/* Fits caller-supplied valid UTF-8 without NUL, CR or LF to finite, nonnegative MAX_WIDTH px.
 * Keeps marks, ZWJ sequences, emoji modifiers/tags and regional indicator pairs together.
 * Uses limited cut rules; Hangul Jamo and Indic conjuncts can split (see DEVELOPMENT.md). */
/* Returns 1 and writes NUL-terminated OUT (empty if U+2026 cannot fit) and optional OUT_EXTENT.
 * Returns 0 on failure, including insufficient CAPACITY, leaving OUT and OUT_EXTENT untouched. */
int umber_ellipsize(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family,
                    float max_width, umber_ellipsize_mode mode, char *out, size_t capacity, umber_extent *out_extent);

typedef struct umber_text_hit_result {
    uint32_t byte_offset; /* UTF-8 byte offset in [0, length] snapped to cluster edge */
    float caret_x; /* x offset in px from run start for that caret position */
    bool trailing; /* true if hit fell on trailing half of cluster */
} umber_text_hit_result;

typedef struct umber_text_caret_rect {
    float x; /* x offset in px from run start */
    float y; /* y offset from line top (0 for single-line) */
    float height; /* line height in px */
} umber_text_caret_rect;

typedef struct umber_text_sel_rect {
    float x;
    float y;
    float width;
    float height;
} umber_text_sel_rect;

/* Hit-test pixel coordinate x (relative to run left edge) against a shaped single-line run.
 * Returns true on success and populates *out. */
bool umber_text_hit(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family, float x,
                    umber_text_hit_result *out);

/* Compute caret geometry at UTF-8 byte_offset in [0, length] for a shaped single-line run.
 * Returns true on success and populates *out. */
bool umber_text_caret(umber *g, const char *text, uint32_t length, float size, int weight, uint32_t family,
                      uint32_t byte_offset, umber_text_caret_rect *out);

/* Compute selection highlight rectangles for byte range [start_byte, end_byte) in a shaped
 * single-line run (handles RTL/bidi non-contiguous visual runs cleanly).
 * Writes up to capacity rects into out_rects (if non-NULL) and returns total rect count. */
uint32_t umber_text_selection_rects(umber *g, const char *text, uint32_t length, float size, int weight,
                                    uint32_t family, uint32_t start_byte, uint32_t end_byte,
                                    umber_text_sel_rect *out_rects, uint32_t capacity);

/* UAX #29 extended grapheme cluster and editor word boundary helpers (UTF-8 byte offsets). */
size_t umber_grapheme_next(const char *utf8, size_t len, size_t byte_offset);
size_t umber_grapheme_prev(const char *utf8, size_t len, size_t byte_offset);
size_t umber_grapheme_snap(const char *utf8, size_t len, size_t byte_offset);
size_t umber_word_next(const char *utf8, size_t len, size_t byte_offset);
size_t umber_word_prev(const char *utf8, size_t len, size_t byte_offset);
void umber_word_bounds(const char *utf8, size_t len, size_t byte_offset, size_t *out_start, size_t *out_end);

/* Overlay view passed to umber_overlay_draw; valid only during the callback. */
typedef struct umber_overlay_view {
    const umber_frame *frame;
    const umber_record *record;
    const umber_record *finished; /* newest completed frame record, or NULL */
    int width, height; /* target size in pixels */
    const umber_target *target; /* target currently being drawn */
} umber_overlay_view;

typedef struct umber_overlay_sink umber_overlay_sink;
typedef void (*umber_overlay_draw)(void *data, const umber_overlay_view *view, umber_overlay_sink *sink);

/* Registers DRAW (or NULL to clear) to emit overlay commands after each visible frame.
 * Returns 0 on allocation failure (reason in umber_error), leaving no overlay set. */
int umber_overlay(umber *g, umber_overlay_draw draw, void *data);

/* Allocates one zeroed overlay command in SINK; returns NULL on OOM (failing the frame). */
umber_command *umber_overlay_command(umber_overlay_sink *sink);
/* Adds a clip rectangle in SINK; returns its 1-based index, or 0 on overflow/OOM. */
uint16_t umber_overlay_clip(umber_overlay_sink *sink, int32_t x, int32_t y, int32_t w, int32_t h);
/* Copies LENGTH bytes of TEXT into SINK's frame arena; returns NULL on OOM. */
const char *umber_overlay_text(umber_overlay_sink *sink, const char *text, uint32_t length);

/* Whole device-pixel half-open [x, x + w) x [y, y + h) rectangle. */
typedef struct umber_rect {
    float x, y, w, h;
} umber_rect;

/* Snaps one logical edge at positive finite SCALE to ceilf(logical * scale - 0.5f).
 * Returns 0.0f on non-finite inputs, SCALE <= 0, or overflow, normalising -0.0f to +0.0f. */
float umber_snap_edge(float logical, float scale);

/* Snaps a pixel-density ratio to the nearest 1/120 Wayland fractional-scale lattice point when
 * within integer-buffer rounding error at MAX_LOGICAL_EXTENT > 120; preserves off-lattice scales. */
float umber_snap_text_scale(float raw_density, float max_logical_extent, float previous_scale);

/* Snaps [x, x + w) x [y, y + h) independently per edge at positive finite (SCALE_X, SCALE_Y).
 * Returns {0, 0, 0, 0} on non-finite inputs, non-positive sizes/scales, overflow, or empty result. */
umber_rect umber_snap_rect(float x, float y, float w, float h, float scale_x, float scale_y);

/* Snaps a logical clip rectangle into int32_t {x, y, w, h} suitable for frame/overlay clips.
 * Saturates cleanly to INT32_MIN..INT32_MAX without overflow; safe no-op if OUT_CLIP is NULL. */
void umber_snap_clip(float x, float y, float w, float h, float scale_x, float scale_y, int32_t out_clip[4]);

/* Converts logical coordinates to device pixels with explicit per-axis surface scale (pw/ww, ph/wh).
 * Writes 0.0f for invalid, non-finite, or overflowing axes; normalises -0.0f; NULL outputs are skipped. */
void umber_logical_to_pixel(float logical_x, float logical_y, float scale_x, float scale_y, float *out_x, float *out_y);

/* Returns 1 iff RECT and (PX, PY) are finite, RECT has positive extent, and (PX, PY) lies in
 * [rect.x, rect.x + rect.w) x [rect.y, rect.y + rect.h); returns 0 otherwise. */
int umber_rect_contains_pixel(umber_rect rect, float px, float py);

/* Formats RECORD as single-line JSON into OUT; returns required length excluding NUL. */
size_t umber_record_json(const umber_record *record, char *out, size_t capacity);

/* Returns G's last error message, or "" if none; valid until the next call on G. */
const char *umber_error(const umber *g);

#ifdef __cplusplus
}
#endif

#endif
