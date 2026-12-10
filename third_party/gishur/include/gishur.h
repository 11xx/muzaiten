#ifndef GISHUR_H
#define GISHUR_H

/*
 * gishur public C11/C++26 interface.
 *
 * Standing defaults:
 * - Units: all coordinates, sizes, padding, gaps, and offsets are IEEE-754
 *   32-bit floats in caller-defined layout units.
 * - Ownership: the engine performs zero heap allocations and holds no hidden
 *   mutable global or thread-local state. All context storage comes from the
 *   caller-supplied gishur_mem_desc passed to gishur_init.
 * - Borrows: declaration arrays, attachment arrays, and UTF-8 text buffers
 *   passed to solve or push calls are borrowed only for the duration of the
 *   call. Declarations registered via gishur_retain_decls are copied into pinned
 *   context storage (excluding caller text buffers, which must outlive solves
 *   that reference them).
 * - Nullability & out-parameters: pointer arguments must be non-null unless
 *   explicitly marked nullable. Out-parameters remain unchanged on failure.
 * - Threading: a gishur_ctx is not internally synchronized; separate contexts
 *   may be used concurrently on separate threads.
 * - Sizing bounds: for gishur_axis_sizing, max <= 0 means unbounded, min <= 0
 *   means a zero floor, and weight <= 0 defaults to 1.0. When min > max and
 *   max > 0, min takes precedence.
 * - Atomic publication: any solve or frame-commit failure leaves the last
 *   committed gishur_frame intact and unmodified.
 */

#ifndef __cplusplus
#include <stdbool.h>
#endif
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define GISHUR_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define GISHUR_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define GISHUR_INVALID_NODE_VALUE UINT32_MAX
#define GISHUR_INVALID_ATTACH_VALUE UINT32_MAX

#define GISHUR_MODE_CORE (UINT32_C(1) << 0)
#define GISHUR_MODE_TRACKS (UINT32_C(1) << 1)
#define GISHUR_MODE_GRID (UINT32_C(1) << 2)
#define GISHUR_MODE_SLIVER (UINT32_C(1) << 3)
#define GISHUR_MODE_POPOVER (UINT32_C(1) << 4)
#define GISHUR_MODE_CUSTOM (UINT32_C(1) << 5)

#define GISHUR_DECL_HAS_TEXT (UINT32_C(1) << 0)
#define GISHUR_DECL_CLIP (UINT32_C(1) << 1)
#define GISHUR_DECL_RETAINED (UINT32_C(1) << 2)
#define GISHUR_DECL_MIN_WHOLE_X (UINT32_C(1) << 3)
#define GISHUR_DECL_MIN_WHOLE_Y (UINT32_C(1) << 4)
#define GISHUR_DECL_MIN_ZERO_X (UINT32_C(1) << 5)
#define GISHUR_DECL_MIN_ZERO_Y (UINT32_C(1) << 6)

#define GISHUR_SCROLL_CLIP_X (UINT32_C(1) << 0)
#define GISHUR_SCROLL_CLIP_Y (UINT32_C(1) << 1)

#define GISHUR_POPOVER_ANCHOR_VIEWPORT (UINT32_C(1) << 0)

#define GISHUR_TRACK_VISIBLE (UINT32_C(1) << 0)
#define GISHUR_TRACK_ABSORBER (UINT32_C(1) << 1)

#define GISHUR_BOX_HAS_ATTACH (UINT32_C(1) << 0)
#define GISHUR_BOX_HAS_TEXT (UINT32_C(1) << 1)
#define GISHUR_BOX_CLIPPED (UINT32_C(1) << 2)
#define GISHUR_BOX_OVERFLOW_X (UINT32_C(1) << 3)
#define GISHUR_BOX_OVERFLOW_Y (UINT32_C(1) << 4)

typedef struct gishur_ctx gishur_ctx;
typedef struct gishur_cache gishur_cache;

typedef enum gishur_status {
    GISHUR_OK = 0,
    GISHUR_ERR_INVALID_ARG,
    GISHUR_ERR_NO_CAPACITY,
    GISHUR_ERR_OVERFLOW,
    GISHUR_ERR_DEPTH_LIMIT,
    GISHUR_ERR_BUDGET_EXCEEDED,
    GISHUR_ERR_CYCLE,
    GISHUR_ERR_INVALID_TREE,
    GISHUR_ERR_TEXT_MEASURE,
    GISHUR_ERR_STATE,
} gishur_status;

enum {
    GISHUR_STATUS_COUNT = GISHUR_ERR_STATE + 1,
};

typedef enum gishur_storage_kind {
    GISHUR_STORAGE_RAW_BYTES = 0,
    GISHUR_STORAGE_ALLOCATED,
    GISHUR_STORAGE_TYPED_POOL,
} gishur_storage_kind;

typedef enum gishur_algo {
    GISHUR_ALGO_CORE = 0,
    GISHUR_ALGO_TRACKS,
    GISHUR_ALGO_GRID,
    GISHUR_ALGO_SLIVER,
    GISHUR_ALGO_POPOVER,
    GISHUR_ALGO_CUSTOM,
} gishur_algo;

enum {
    GISHUR_ALGO_COUNT = GISHUR_ALGO_CUSTOM + 1,
};

typedef enum gishur_axis {
    GISHUR_AXIS_HORIZONTAL = 0,
    GISHUR_AXIS_VERTICAL,
} gishur_axis;

typedef enum gishur_align {
    GISHUR_ALIGN_START = 0,
    GISHUR_ALIGN_CENTER,
    GISHUR_ALIGN_END,
    GISHUR_ALIGN_STRETCH,
} gishur_align;

typedef enum gishur_distribute_mode {
    GISHUR_DISTRIBUTE_WATERFILL = 0,
    GISHUR_DISTRIBUTE_PROPORTIONAL,
} gishur_distribute_mode;

typedef enum gishur_size_kind {
    GISHUR_SIZE_FIT = 0,
    GISHUR_SIZE_GROW,
    GISHUR_SIZE_FIXED,
    GISHUR_SIZE_PERCENT,
} gishur_size_kind;

typedef enum gishur_reason {
    GISHUR_REASON_NONE = 0,
    GISHUR_REASON_FIXED,
    GISHUR_REASON_FIT_CONTENT,
    GISHUR_REASON_FIT_TEXT,
    GISHUR_REASON_PERCENT,
    GISHUR_REASON_GROW_WATERFILL,
    GISHUR_REASON_GROW_PROPORTIONAL,
    GISHUR_REASON_SHRINK_WATERFILL,
    GISHUR_REASON_SHRINK_PROPORTIONAL,
    GISHUR_REASON_STRETCH,
    GISHUR_REASON_CLAMP_MIN,
    GISHUR_REASON_CLAMP_MAX,
    GISHUR_REASON_CACHED,
} gishur_reason;

enum {
    GISHUR_REASON_COUNT = GISHUR_REASON_CACHED + 1,
};

typedef enum gishur_attach_kind {
    GISHUR_ATTACH_NONE = 0,
    GISHUR_ATTACH_CLIP_SCROLL,
    GISHUR_ATTACH_POPOVER,
    GISHUR_ATTACH_TRACKS,
    GISHUR_ATTACH_GRID,
    GISHUR_ATTACH_SLIVER,
} gishur_attach_kind;

typedef enum gishur_anchor_point {
    GISHUR_ANCHOR_LEFT_TOP = 0,
    GISHUR_ANCHOR_LEFT_CENTER,
    GISHUR_ANCHOR_LEFT_BOTTOM,
    GISHUR_ANCHOR_CENTER_TOP,
    GISHUR_ANCHOR_CENTER_CENTER,
    GISHUR_ANCHOR_CENTER_BOTTOM,
    GISHUR_ANCHOR_RIGHT_TOP,
    GISHUR_ANCHOR_RIGHT_CENTER,
    GISHUR_ANCHOR_RIGHT_BOTTOM,
} gishur_anchor_point;

typedef enum gishur_track_kind {
    GISHUR_TRACK_FIXED = 0,
    GISHUR_TRACK_GROW,
} gishur_track_kind;

typedef enum gishur_track_priority {
    GISHUR_TRACK_KEEP = 0,
    GISHUR_TRACK_NORMAL,
    GISHUR_TRACK_HIDE_EARLY,
} gishur_track_priority;

typedef struct gishur_id {
    uint64_t value;
} gishur_id;

typedef struct gishur_rev {
    uint64_t value;
} gishur_rev;

typedef struct gishur_node_idx {
    uint32_t value;
} gishur_node_idx;

typedef struct gishur_attach_idx {
    uint32_t value;
} gishur_attach_idx;

typedef struct gishur_mem_desc {
    void *data;
    size_t size;
    size_t alignment;
    gishur_storage_kind kind;
} gishur_mem_desc;

typedef struct gishur_limits {
    uint32_t max_nodes;
    uint32_t max_attachments;
    uint32_t max_depth;
    uint32_t max_evals;
    uint32_t max_text_calls;
    uint32_t max_cache_entries;
} gishur_limits;

typedef struct gishur_edges {
    float left;
    float right;
    float top;
    float bottom;
} gishur_edges;

typedef struct gishur_axis_sizing {
    gishur_size_kind kind;
    float value;
    float min;
    float max;
    float weight;
} gishur_axis_sizing;

typedef struct gishur_paragraph_token {
    uint64_t handle;
    uint32_t version;
    uint32_t flags;
} gishur_paragraph_token;

typedef struct gishur_paragraph_result {
    gishur_paragraph_token token;
    float width;
    float height;
    float first_baseline;
    float last_baseline;
    float min_content_width;
    float max_content_width;
    uint32_t line_count;
    uint32_t flags;
} gishur_paragraph_result;

typedef struct gishur_paragraph_entry {
    gishur_node_idx node;
    uint32_t reserved;
    gishur_paragraph_result result;
} gishur_paragraph_entry;

typedef struct gishur_text_spec {
    const char *utf8;
    uint32_t len;
    uint32_t style_id;
    uint32_t flags;
} gishur_text_spec;

/* max_width <= 0 or max_height <= 0 means unconstrained on that axis. */
typedef struct gishur_text_constraint {
    float max_width;
    float max_height;
    gishur_rev env_rev;
    uint32_t flags;
} gishur_text_constraint;

typedef gishur_status (*gishur_text_measure_fn)(void *user_data, gishur_id node_id, const gishur_text_spec *text,
                                                const gishur_text_constraint *constraint,
                                                gishur_paragraph_result *out_result);

typedef struct gishur_text_host {
    gishur_text_measure_fn measure;
    void *user_data;
} gishur_text_host;

typedef struct gishur_topology {
    gishur_node_idx coord_space;
    gishur_node_idx clip_parent;
    gishur_node_idx anchor_target;
    gishur_node_idx sticky_region;
    gishur_node_idx collision_boundary;
} gishur_topology;

typedef struct gishur_scroll_attach {
    float scroll_x;
    float scroll_y;
    float content_width;
    float content_height;
} gishur_scroll_attach;

typedef struct gishur_scroll_update {
    gishur_id id;
    float offset_x;
    float offset_y;
} gishur_scroll_update;

typedef struct gishur_popover_attach {
    float offset_x;
    float offset_y;
    float expand_x;
    float expand_y;
    gishur_anchor_point element_point;
    gishur_anchor_point target_point;
    uint32_t placement_flags;
} gishur_popover_attach;

typedef struct gishur_tracks_attach {
    uint32_t track_count;
    float track_gap;
    float min_track_size;
} gishur_tracks_attach;

typedef struct gishur_grid_attach {
    uint32_t columns;
    uint32_t rows;
    float col_gap;
    float row_gap;
} gishur_grid_attach;

typedef struct gishur_sliver_attach {
    uint64_t item_count;
    double item_extent;
    double viewport_origin;
    uint32_t overscan;
    uint64_t first_item;
    uint64_t last_item;
    double clamped_origin;
} gishur_sliver_attach;

typedef struct gishur_track_spec {
    gishur_track_kind kind;
    gishur_track_priority priority;
    uint32_t drop_rank;
    float min_size;
    float preferred_size;
    float max_size;
    float weight;
    uint32_t flags;
} gishur_track_spec;

typedef struct gishur_sliver_spec {
    uint64_t total_items;
    double item_extent;
    double viewport_origin;
    float viewport_extent;
    uint32_t overscan;
} gishur_sliver_spec;

typedef struct gishur_sliver_window {
    uint64_t first_item;
    uint64_t last_item;
    uint32_t visible_count;
    uint32_t reserved;
    double clamped_origin;
    double total_extent;
} gishur_sliver_window;

typedef struct gishur_sliver_cell {
    uint64_t item_index;
    uint32_t track_index;
    float x;
    float y;
    float width;
    float height;
} gishur_sliver_cell;

typedef union gishur_attach_data {
    gishur_scroll_attach scroll;
    gishur_popover_attach popover;
    gishur_tracks_attach tracks;
    gishur_grid_attach grid;
    gishur_sliver_attach sliver;
} gishur_attach_data;

typedef struct gishur_attach {
    gishur_attach_kind kind;
    uint32_t flags;
    gishur_topology topology;
    gishur_attach_data data;
} gishur_attach;

typedef struct gishur_decl {
    gishur_id id;
    gishur_rev rev;
    gishur_node_idx parent;
    gishur_algo algo;
    gishur_axis axis;
    gishur_align main_align;
    gishur_align cross_align;
    gishur_distribute_mode distribute;
    gishur_axis_sizing width;
    gishur_axis_sizing height;
    gishur_edges padding;
    float gap;
    uint32_t flags;
    gishur_text_spec text;
    gishur_attach_idx attach;
} gishur_decl;

typedef struct gishur_box {
    float x;
    float y;
    float width;
    float height;
    gishur_attach_idx attach;
    uint32_t flags;
} gishur_box;

GISHUR_STATIC_ASSERT(sizeof(gishur_box) == 24, "gishur_box must remain 24 bytes");

typedef struct gishur_reasons {
    uint8_t x;
    uint8_t y;
} gishur_reasons;

GISHUR_STATIC_ASSERT(sizeof(gishur_reasons) == 2, "gishur_reasons must remain 2 bytes");

typedef struct gishur_solve_config {
    float viewport_width;
    float viewport_height;
    gishur_rev env_rev;
    uint32_t mode_flags;
    gishur_text_host text_host;
} gishur_solve_config;

typedef struct gishur_cache_stats {
    uint32_t entries;
    uint32_t capacity;
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
} gishur_cache_stats;

typedef struct gishur_frame {
    uint64_t sequence;
    float viewport_width;
    float viewport_height;
    uint32_t mode_flags;
    uint32_t node_count;
    uint32_t attach_count;
    uint32_t paragraph_count;
    const gishur_box *boxes;
    const gishur_reasons *reasons;
    const gishur_id *ids;
    const gishur_attach *attachments;
    const gishur_paragraph_entry *paragraphs;
} gishur_frame;

/* Axis-aligned rectangle with half-open bounds [x, x+width) x [y, y+height). */
typedef struct gishur_rect {
    float x;
    float y;
    float width;
    float height;
} gishur_rect;

/* Optional renderer snapping callback mapping logical rect at per-axis scale (scale_x, scale_y)
 * into snapped device-pixel rect. */
typedef gishur_rect (*gishur_snap_rect_fn)(void *user_data, gishur_rect logical_rect, float scale_x, float scale_y);

typedef struct gishur_hit_config {
    float scale_x; /* <= 0 treated as 1.0f */
    float scale_y; /* <= 0 treated as 1.0f */
    gishur_snap_rect_fn snap; /* nullable: NULL scales by (scale_x, scale_y) */
    void *snap_user_data; /* nullable */
    uint32_t flags; /* reserved, must be 0 */
} gishur_hit_config;

typedef struct gishur_hit_result {
    gishur_node_idx node;
    gishur_id id;
    gishur_rect visible_rect; /* clip-intersected rect in target space */
} gishur_hit_result;

/* Returns 0 if limits are invalid or required byte count overflows size_t. */
size_t gishur_required_memory(const gishur_limits *limits);
gishur_status gishur_init(gishur_mem_desc mem, const gishur_limits *limits, gishur_ctx **out_ctx);
void gishur_reset(gishur_ctx *ctx);

/* Direct declarative solve; attachments may be NULL when attach_count == 0. */
gishur_status gishur_solve_decls(gishur_ctx *ctx, const gishur_solve_config *config, const gishur_decl *decls,
                                 uint32_t decl_count, const gishur_attach *attachments, uint32_t attach_count,
                                 gishur_frame *out_frame);

/* Recomputes committed-frame positions after scroll updates with zero text callbacks.
 * updates may be NULL when update_count == 0; out_frame is nullable. */
gishur_status gishur_reposition_scrolls(gishur_ctx *ctx, const gishur_scroll_update *updates, uint32_t update_count,
                                        gishur_frame *out_frame);

/* Incremental staged frame builder; failed commits keep the prior frame intact. */
gishur_status gishur_frame_begin(gishur_ctx *ctx, const gishur_solve_config *config);
gishur_status gishur_node_push(gishur_ctx *ctx, const gishur_decl *decl, gishur_node_idx *out_idx);
gishur_status gishur_attach_push(gishur_ctx *ctx, const gishur_attach *attach, gishur_attach_idx *out_idx);
gishur_status gishur_frame_commit(gishur_ctx *ctx, gishur_frame *out_frame);
void gishur_frame_abort(gishur_ctx *ctx);

/* Pinned immutable declarations remain recomputable across geometry cache eviction. */
gishur_status gishur_retain_decls(gishur_ctx *ctx, const gishur_decl *decls, uint32_t decl_count,
                                  const gishur_attach *attachments, uint32_t attach_count);
gishur_status gishur_solve_retained(gishur_ctx *ctx, const gishur_solve_config *config, gishur_frame *out_frame);
uint32_t gishur_retained_count(const gishur_ctx *ctx);

gishur_frame gishur_committed_frame(const gishur_ctx *ctx);
const gishur_cache *gishur_ctx_cache(const gishur_ctx *ctx);
gishur_cache_stats gishur_cache_stats_of(const gishur_cache *cache);
void gishur_cache_clear(gishur_ctx *ctx);

/* out_idx and out_box are nullable; populated only when returning true. */
bool gishur_frame_find_box(const gishur_frame *frame, gishur_id id, gishur_node_idx *out_idx, gishur_box *out_box);
bool gishur_frame_find_paragraph(const gishur_frame *frame, gishur_node_idx node, gishur_paragraph_result *out_result);

/* Clip-aware, half-open, topmost-first hit-testing on the committed frame.
 * config, out_rect, out_hit, and out_hits (when out_cap == 0) are nullable. */
bool gishur_ctx_node_visible_rect(const gishur_ctx *ctx, gishur_node_idx node, const gishur_hit_config *config,
                                  gishur_rect *out_rect);
bool gishur_ctx_hit_test(const gishur_ctx *ctx, float px, float py, const gishur_hit_config *config,
                         gishur_hit_result *out_hit);
uint32_t gishur_ctx_hit_test_all(const gishur_ctx *ctx, float px, float py, const gishur_hit_config *config,
                                 gishur_hit_result *out_hits, uint32_t out_cap);

const char *gishur_status_name(gishur_status status);
const char *gishur_reason_name(gishur_reason reason);

/* Stateless weighted track-budget and responsive column policies. */
gishur_status gishur_tracks_solve_weighted(const gishur_track_spec *tracks, uint32_t track_count, float available_size,
                                           float gap, float *out_sizes);
gishur_status gishur_tracks_solve_responsive(const gishur_track_spec *tracks, uint32_t track_count,
                                             int32_t available_width, int32_t *out_widths, bool *out_shown,
                                             bool *out_needs_hscroll);
gishur_status gishur_tracks_resize_pair(int32_t left_width, int32_t left_min, int32_t right_width, int32_t right_min,
                                        int32_t requested_left, int32_t *out_left, int32_t *out_right);

/* O(visible) virtual viewport window and large-coordinate sliver emission. */
gishur_status gishur_sliver_compute_window(const gishur_sliver_spec *spec, gishur_sliver_window *out_window);
float gishur_sliver_item_offset(uint64_t item_index, double item_extent, double clamped_origin);
gishur_status gishur_sliver_emit_grid(const gishur_sliver_spec *spec, const float *track_sizes, uint32_t track_count,
                                      float track_gap, gishur_sliver_cell *out_cells, uint32_t cell_cap,
                                      gishur_sliver_window *out_window, uint32_t *out_cell_count,
                                      uint64_t *out_work_units);

static inline gishur_id gishur_id_make(uint64_t value) {
    gishur_id id;
    id.value = value;
    return id;
}

static inline bool gishur_id_equal(gishur_id a, gishur_id b) {
    return a.value == b.value;
}

static inline gishur_rev gishur_rev_make(uint64_t value) {
    gishur_rev rev;
    rev.value = value;
    return rev;
}

static inline bool gishur_rev_equal(gishur_rev a, gishur_rev b) {
    return a.value == b.value;
}

static inline gishur_node_idx gishur_node_idx_make(uint32_t value) {
    gishur_node_idx idx;
    idx.value = value;
    return idx;
}

static inline gishur_node_idx gishur_node_idx_invalid(void) {
    return gishur_node_idx_make(GISHUR_INVALID_NODE_VALUE);
}

static inline bool gishur_node_idx_is_valid(gishur_node_idx idx) {
    return idx.value != GISHUR_INVALID_NODE_VALUE;
}

static inline gishur_attach_idx gishur_attach_idx_make(uint32_t value) {
    gishur_attach_idx idx;
    idx.value = value;
    return idx;
}

static inline gishur_attach_idx gishur_attach_idx_invalid(void) {
    return gishur_attach_idx_make(GISHUR_INVALID_ATTACH_VALUE);
}

static inline bool gishur_attach_idx_is_valid(gishur_attach_idx idx) {
    return idx.value != GISHUR_INVALID_ATTACH_VALUE;
}

static inline gishur_edges gishur_edges_make(float left, float right, float top, float bottom) {
    gishur_edges edges;
    edges.left = left;
    edges.right = right;
    edges.top = top;
    edges.bottom = bottom;
    return edges;
}

static inline gishur_edges gishur_edges_all(float value) {
    return gishur_edges_make(value, value, value, value);
}

static inline gishur_edges gishur_edges_xy(float horizontal, float vertical) {
    return gishur_edges_make(horizontal, horizontal, vertical, vertical);
}

static inline gishur_axis_sizing gishur_size_fit(float min_val, float max_val) {
    gishur_axis_sizing s;
    s.kind = GISHUR_SIZE_FIT;
    s.value = 0.0f;
    s.min = min_val;
    s.max = max_val;
    s.weight = 1.0f;
    return s;
}

static inline gishur_axis_sizing gishur_size_fixed(float value) {
    gishur_axis_sizing s;
    s.kind = GISHUR_SIZE_FIXED;
    s.value = value;
    s.min = 0.0f;
    s.max = 0.0f;
    s.weight = 1.0f;
    return s;
}

static inline gishur_axis_sizing gishur_size_grow(float min_val, float max_val) {
    gishur_axis_sizing s;
    s.kind = GISHUR_SIZE_GROW;
    s.value = 0.0f;
    s.min = min_val;
    s.max = max_val;
    s.weight = 1.0f;
    return s;
}

static inline gishur_axis_sizing gishur_size_grow_weighted(float min_val, float max_val, float weight) {
    gishur_axis_sizing s;
    s.kind = GISHUR_SIZE_GROW;
    s.value = 0.0f;
    s.min = min_val;
    s.max = max_val;
    s.weight = weight;
    return s;
}

static inline gishur_axis_sizing gishur_size_percent(float ratio, float min_val, float max_val) {
    gishur_axis_sizing s;
    s.kind = GISHUR_SIZE_PERCENT;
    s.value = ratio;
    s.min = min_val;
    s.max = max_val;
    s.weight = 1.0f;
    return s;
}

static inline gishur_topology gishur_topology_empty(void) {
    gishur_topology topo;
    topo.coord_space = gishur_node_idx_invalid();
    topo.clip_parent = gishur_node_idx_invalid();
    topo.anchor_target = gishur_node_idx_invalid();
    topo.sticky_region = gishur_node_idx_invalid();
    topo.collision_boundary = gishur_node_idx_invalid();
    return topo;
}

static inline gishur_limits gishur_limits_default(void) {
    gishur_limits lim;
    lim.max_nodes = 256U;
    lim.max_attachments = 64U;
    lim.max_depth = 64U;
    lim.max_evals = 8192U;
    lim.max_text_calls = 256U;
    lim.max_cache_entries = 128U;
    return lim;
}

static inline gishur_hit_config gishur_hit_config_default(void) {
    gishur_hit_config cfg;
    cfg.scale_x = 1.0f;
    cfg.scale_y = 1.0f;
    cfg.snap = NULL;
    cfg.snap_user_data = NULL;
    cfg.flags = 0U;
    return cfg;
}

static inline gishur_decl gishur_decl_default(gishur_id id, gishur_node_idx parent) {
    gishur_decl d;
    d.id = id;
    d.rev = gishur_rev_make(1U);
    d.parent = parent;
    d.algo = GISHUR_ALGO_CORE;
    d.axis = GISHUR_AXIS_HORIZONTAL;
    d.main_align = GISHUR_ALIGN_START;
    d.cross_align = GISHUR_ALIGN_START;
    d.distribute = GISHUR_DISTRIBUTE_WATERFILL;
    d.width = gishur_size_fit(0.0f, 0.0f);
    d.height = gishur_size_fit(0.0f, 0.0f);
    d.padding = gishur_edges_all(0.0f);
    d.gap = 0.0f;
    d.flags = 0U;
    d.text.utf8 = NULL;
    d.text.len = 0U;
    d.text.style_id = 0U;
    d.text.flags = 0U;
    d.attach = gishur_attach_idx_invalid();
    return d;
}

#ifdef __cplusplus
}
#endif

#endif
