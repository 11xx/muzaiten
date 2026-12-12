/* umber autopsy extension: self-contained .umbf frame captures, leave-one-out
 * ablation profiler, JSON serialization and report diffing. Built against umber.h alone. */
#ifndef UMBER_AUTOPSY_H
#define UMBER_AUTOPSY_H

#include "umber.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UMBER_CAPTURE_MAGIC "UMBF"
#define UMBER_CAPTURE_VERSION 1u
#define UMBER_CAPTURE_VERSION_V2 2u
#define UMBER_CAPTURE_VERSION_V3 3u
#define UMBER_CAPTURE_VERSION_V4 4u
#define UMBER_CAPTURE_FLAG_FACE_DEDUP (1u << 0)

typedef enum umber_autopsy_pass_kind {
    UMBER_AUTOPSY_PASS_UPLOAD = 0,
    UMBER_AUTOPSY_PASS_MAIN,
    UMBER_AUTOPSY_PASS_LENS_DOWN,
    UMBER_AUTOPSY_PASS_LENS_BLUR_X,
    UMBER_AUTOPSY_PASS_LENS_BLUR_Y,
    UMBER_AUTOPSY_PASS_PRESENT,
    UMBER_AUTOPSY_PASS_READBACK,
    UMBER_AUTOPSY_PASS_OTHER,
    UMBER_AUTOPSY_PASS_COUNT,
} umber_autopsy_pass_kind;

typedef struct umber_capture_image {
    uint32_t ref; /* image slot 1..UMBER_MAX_IMAGES */
    int width;
    int height;
    const uint8_t *rgba; /* straight RGBA8 pixels, width * height * 4 bytes */
} umber_capture_image;

typedef struct umber_capture_name {
    uint32_t element;
    const char *name; /* NUL-terminated UTF-8 label */
} umber_capture_name;

/* Self-contained frame sequence capture; owned is NULL for caller-assembled captures. */
typedef struct umber_capture {
    int width;
    int height;
    const umber_face *faces;
    uint32_t face_count;
    const umber_capture_image *images;
    uint32_t image_count;
    const umber_capture_name *names;
    uint32_t name_count;
    const umber_frame *frames;
    uint32_t frame_count;
    void *owned;
} umber_capture;

typedef struct umber_autopsy_stats {
    double p50_ns;
    double p95_ns;
    double p99_ns;
    double min_ns;
    double max_ns;
    double iqr_ns;
    double mad_ns;
} umber_autopsy_stats;

/* Command-list filter applied before baseline and ablation runs. */
typedef struct umber_autopsy_filter {
    uint32_t without_kinds; /* bitmask of (1u << umber_kind) excluded */
    uint32_t only_kinds; /* non-zero: bitmask of (1u << umber_kind) kept */
    const uint32_t *without_elements;
    uint32_t without_element_count;
    const uint32_t *only_elements;
    uint32_t only_element_count;
} umber_autopsy_filter;

typedef enum umber_autopsy_material_ablation {
    UMBER_ABLATE_NO_SPECULAR = 1u << 0, /* zero studio_gain and set ior = 1.0 */
    UMBER_ABLATE_NO_DOME = 1u << 1, /* zero bulge */
    UMBER_ABLATE_NO_RIM_LIGHT = 1u << 2, /* zero rim_light_width and rim_light_colour/2 alpha */
    UMBER_ABLATE_FORCE_FALLBACK = 1u << 3, /* force glass fallback mode (UMBER_GLASS_FALLBACK) */
} umber_autopsy_material_ablation;

typedef struct umber_autopsy_options {
    uint32_t rounds; /* measurement rounds (0 -> default 7) */
    uint32_t warmup; /* warmup frames before timing (0 -> default 3 unless warmup_disabled) */
    bool warmup_disabled;
    uint32_t top_elements; /* max tagged elements to ablate (0 -> default 16 unless all_elements) */
    bool all_elements; /* ablate every tagged non-zero element in the scene */
    bool no_primitives; /* skip primitive-kind ablations */
    bool no_elements; /* skip element ablations */
    uint64_t seed; /* deterministic PRNG seed for round shuffling (0 -> default) */
    umber_glass glass; /* glass tier applied for this autopsy run */
    uint32_t material_ablation; /* bitmask of umber_autopsy_material_ablation */
    uint32_t optimizer_disable; /* bitmask of umber_optimizer_disable */
    bool verify_optimizer_pixels; /* verify rendered RGBA pixels match full optimization */
    umber_autopsy_filter filter;
    const char *profile_name; /* optional profile label recorded in report */
    const char *backend_desc; /* optional backend description recorded in report */
    const char *gpu_clock_path; /* optional operator clock path override; NULL or "" uses env then bound auto */
} umber_autopsy_options;

typedef struct umber_autopsy_baseline {
    umber_autopsy_stats gpu;
    umber_autopsy_stats cpu;
    umber_autopsy_stats cpu_spans[UMBER_SPANS];
    umber_autopsy_stats passes[UMBER_AUTOPSY_PASS_COUNT];
    uint32_t commands;
    uint32_t instances;
    uint32_t draws;
    uint32_t pipeline_binds;
    uint32_t descriptor_binds;
    uint32_t pass_breaks;
    uint32_t lenses;
    uint32_t lens_fallbacks;
    uint32_t glyphs_drawn;
    uint64_t bytes_uploaded;
    uint64_t instance_bytes;
    uint64_t glyph_bytes;
    uint64_t image_bytes;
    uint64_t material_bytes;
    uint64_t total_pixels;
    uint64_t memory_allocated;
    uint32_t kind_instances[UMBER_STAT_KINDS];
    uint64_t kind_pixels[UMBER_STAT_KINDS];
    bool viewport_pixels_available; /* true when viewport-intersected quad area was measured at capture extent */
    uint64_t viewport_total_pixels; /* viewport-intersected surviving scene quad area per frame */
    uint64_t viewport_kind_pixels[UMBER_STAT_KINDS]; /* viewport-intersected quad area per instance kind */
} umber_autopsy_baseline;

typedef struct umber_autopsy_primitive {
    uint16_t kind; /* umber_kind */
    uint32_t commands_removed;
    uint32_t instances;
    int32_t draws_delta;
    int32_t pass_breaks_delta;
    uint64_t pixels;
    bool viewport_pixels_available; /* true when viewport_pixels was measured at capture extent */
    uint64_t viewport_pixels; /* viewport-intersected quad area for this kind per frame */
    umber_autopsy_stats without_gpu;
    umber_autopsy_stats without_cpu;
    double delta_gpu_ns;
    double delta_gpu_mad_ns;
    double delta_cpu_ns;
    double delta_cpu_mad_ns;
    double pass_delta_gpu_ns[UMBER_AUTOPSY_PASS_COUNT];
} umber_autopsy_primitive;

typedef struct umber_autopsy_element {
    uint32_t element;
    char name[96];
    uint32_t commands;
    uint32_t instances;
    uint32_t glyphs;
    int32_t draws_delta;
    int32_t pass_breaks_delta;
    uint64_t pixels;
    uint64_t owned_gpu_ns;
    umber_autopsy_stats without_gpu;
    umber_autopsy_stats without_cpu;
    double delta_gpu_ns;
    double delta_gpu_mad_ns;
    double delta_cpu_ns;
    double delta_cpu_mad_ns;
    double pass_delta_gpu_ns[UMBER_AUTOPSY_PASS_COUNT];
} umber_autopsy_element;

typedef struct umber_autopsy_audit {
    double scene_gpu_ns;
    double scene_cpu_ns;
    double prim_sum_gpu_ns;
    double prim_sum_cpu_ns;
    double prim_accounted_gpu;
    double prim_accounted_cpu;
    double elem_sum_gpu_ns;
    double elem_sum_cpu_ns;
    double elem_accounted_gpu;
    double elem_accounted_cpu;
    double median_rel_mad_gpu;
    double median_rel_iqr_gpu;
    double median_rel_mad_cpu;
    double median_rel_iqr_cpu;
    bool noisy;
} umber_autopsy_audit;

typedef struct umber_autopsy_report {
    int width;
    int height;
    uint32_t frame_count;
    uint32_t rounds;
    uint32_t warmup;
    uint64_t seed;
    umber_glass glass;
    uint32_t optimizer_disable; /* bitmask of umber_optimizer_disable active for this report */
    bool optimizer_pixels_verified; /* true when rendered pixels were verified equal to full optimization */
    bool gpu_available; /* true when backend provided synchronous GPU timestamps for all samples */
    uint32_t gpu_samples; /* measured full-baseline rounds with valid GPU timestamps */
    bool elements_truncated; /* true if any frame exceeded UMBER_MAX_ELEMENTS during probe */
    bool has_tagged_elements; /* true if any frame had a command with non-zero element id */
    bool clock_available; /* true when GPU clock frequency was sampled for all full rounds */
    bool paired_cycles; /* true when full/scene cycle metrics came from per-observation clock pairing */
    bool scene_cycles_available; /* true when GPU timestamps and clocks were sampled for all full and floor rounds */
    bool dvfs_drift; /* true when sampled GPU clock drifted > 10% across rounds */
    double gpu_clock_p50_mhz;
    double gpu_clock_min_mhz;
    double gpu_clock_max_mhz;
    double full_gpu_cycles; /* median paired full GPU cycles across rounds */
    double scene_gpu_cycles; /* median paired (full - floor) GPU cycles across rounds */
    char profile[64];
    char backend[512];
    umber_autopsy_baseline full;
    umber_autopsy_baseline floor;
    umber_autopsy_primitive *primitives;
    uint32_t primitive_count;
    umber_autopsy_element *elements;
    uint32_t element_count;
    umber_autopsy_audit audit;
} umber_autopsy_report;

typedef struct umber_autopsy_delta {
    double base_ns;
    double candidate_ns;
    double delta_ns;
    double delta_pct;
    bool has_pct; /* false when base_ns is zero (relative change undefined) */
} umber_autopsy_delta;

typedef struct umber_autopsy_prim_diff {
    uint16_t kind;
    bool in_base;
    bool in_candidate;
    umber_autopsy_delta gpu;
    umber_autopsy_delta cpu;
    uint32_t instances_base;
    uint32_t instances_candidate;
    uint64_t pixels_base;
    uint64_t pixels_candidate;
} umber_autopsy_prim_diff;

typedef struct umber_autopsy_elem_diff {
    uint32_t element;
    char name[96];
    bool in_base;
    bool in_candidate;
    umber_autopsy_delta gpu;
    umber_autopsy_delta cpu;
    uint64_t pixels_base;
    uint64_t pixels_candidate;
} umber_autopsy_elem_diff;

typedef struct umber_autopsy_diff_report {
    bool base_gpu_available; /* true when base report has valid GPU timestamps */
    bool candidate_gpu_available; /* true when candidate report has valid GPU timestamps */
    bool gpu_available; /* true when both base and candidate reports have GPU timestamps */
    bool clock_available; /* true when both reports sampled GPU clock frequency */
    bool base_full_cycles_available; /* true when base full GPU cycles are comparable */
    bool candidate_full_cycles_available; /* true when candidate full GPU cycles are comparable */
    bool full_cycles_available; /* true when both reports share cycle method and have full GPU cycles */
    bool base_scene_cycles_available; /* true when base scene GPU cycles are comparable */
    bool candidate_scene_cycles_available; /* true when candidate scene GPU cycles are comparable */
    bool scene_cycles_available; /* true when both reports share cycle method and have scene GPU cycles */
    bool dvfs_warning; /* true when clock drifted > 8% between reports or inside either run */
    double clock_base_mhz;
    double clock_candidate_mhz;
    double clock_drift_pct;
    umber_autopsy_delta full_gpu_cycles;
    umber_autopsy_delta scene_gpu_cycles;
    char base_profile[64];
    char candidate_profile[64];
    char base_backend[512];
    char candidate_backend[512];
    umber_autopsy_delta full_gpu;
    umber_autopsy_delta full_cpu;
    umber_autopsy_delta floor_gpu;
    umber_autopsy_delta floor_cpu;
    umber_autopsy_delta scene_gpu;
    umber_autopsy_delta scene_cpu;
    umber_autopsy_delta cpu_spans[UMBER_SPANS];
    umber_autopsy_delta passes[UMBER_AUTOPSY_PASS_COUNT];
    int64_t draws_delta;
    int64_t pipeline_binds_delta;
    int64_t descriptor_binds_delta;
    int64_t pass_breaks_delta;
    umber_autopsy_prim_diff *primitives;
    uint32_t primitive_count;
    umber_autopsy_elem_diff *elements;
    uint32_t element_count;
} umber_autopsy_diff_report;

/* Writes CAPTURE to PATH as a self-contained .umbf file, embedding face files by path.
 * Returns 1 on success, or 0 on failure writing a reason into WHY. */
int umber_capture_write(const char *path, const umber_capture *capture, char *why, size_t why_size);

/* Reads and validates a .umbf file from PATH into OUT; free OUT with umber_capture_free.
 * Returns 1 on success, or 0 on failure leaving OUT zeroed and writing WHY. */
int umber_capture_read(const char *path, umber_capture *out, char *why, size_t why_size);

/* Frees allocations owned by CAPTURE and zeroes it. Safe on NULL or caller-built captures. */
void umber_capture_free(umber_capture *capture);

typedef struct umber_autopsy_slot {
    umber *core;
    umber_target *target;
    umber_autopsy_options options;
} umber_autopsy_slot;

/* Standalone device-less GPU frequency read in MHz from CLOCK_PATH, env, or legacy unscoped sysfs;
 * 0.0 if unreadable. Does not verify renderer ownership; profiled runs use verified device binding. */
double umber_autopsy_sample_gpu_mhz(const char *clock_path);

/* Runs shuffled multi-round baseline, floor and leave-one-out ablation on CAPTURE via G and TARGET.
 * Returns 1 on success (free OUT with umber_autopsy_free), or 0 writing WHY. */
int umber_autopsy_run(umber *g, umber_target *target, const umber_capture *capture,
                      const umber_autopsy_options *options, umber_autopsy_report *out, char *why, size_t why_size);

/* Runs slots on CAPTURE with rounds interleaved across slots to reduce thermal and DVFS skew.
 * Shared core/target slots are valid but share writable renderer state and live backend residency;
 * pass separate backend, core, and target owners per slot to isolate steady-state tier costs. */
int umber_autopsy_run_interleaved(const umber_autopsy_slot *slots, uint32_t slot_count, const umber_capture *capture,
                                  umber_autopsy_report *out_reports, char *why, size_t why_size);

/* Frees heap arrays inside REPORT and zeroes it. Safe on NULL. */
void umber_autopsy_free(umber_autopsy_report *report);

/* Formats REPORT as JSON into OUT; returns required length excluding NUL. */
size_t umber_autopsy_json(const umber_autopsy_report *report, char *out, size_t capacity);

/* Parses JSON produced by umber_autopsy_json into OUT; free OUT with umber_autopsy_free.
 * Returns 1 on success, or 0 leaving OUT zeroed and writing WHY. */
int umber_autopsy_parse_json(const char *json, size_t length, umber_autopsy_report *out, char *why, size_t why_size);

/* Computes per-pass, per-primitive and per-element deltas from BASE to CANDIDATE.
 * Returns 1 on success (free OUT with umber_autopsy_diff_free), or 0 writing WHY. */
int umber_autopsy_diff(const umber_autopsy_report *base, const umber_autopsy_report *candidate,
                       umber_autopsy_diff_report *out, char *why, size_t why_size);

/* Frees heap arrays inside DIFF and zeroes it. Safe on NULL. */
void umber_autopsy_diff_free(umber_autopsy_diff_report *diff);

/* Formats DIFF as JSON into OUT; returns required length excluding NUL. */
size_t umber_autopsy_diff_json(const umber_autopsy_diff_report *diff, char *out, size_t capacity);

/* Returns the canonical name for command KIND (e.g. "fill", "text", "lens"), or "unknown". */
const char *umber_autopsy_kind_name(uint16_t kind);
/* Parses a primitive kind name ("fill".."punch", "material", "text" or "glyph") into *OUT; returns 1 if valid. */
int umber_autopsy_parse_kind(const char *name, uint16_t *out);
/* Returns the canonical pass bucket name for PASS. */
const char *umber_autopsy_pass_name(umber_autopsy_pass_kind pass);
/* Returns the canonical name for glass tier GLASS ("full", "reduced", "fallback"). */
const char *umber_autopsy_glass_name(umber_glass glass);
/* Parses a glass tier name into *OUT; returns 1 if valid. */
int umber_autopsy_parse_glass(const char *name, umber_glass *out);
/* Parses an optimizer preset or '+'-joined disable tokens ("all", "none", "no-batch", "no-occlusion",
 * "no-coalesce", "no-material-compact") into a umber_optimizer_disable mask; returns 1 if valid. */
int umber_autopsy_parse_optimizer(const char *name, uint32_t *out_mask);
/* Verifies rendered RGBA pixels of CAPTURE under OPTIONS->optimizer_disable match full optimization.
 * Returns 1 when every frame matches bit-for-bit, or 0 writing mismatch or error detail into WHY. */
int umber_autopsy_verify_optimizer_pixels(umber *g, umber_target *target, const umber_capture *capture,
                                          const umber_autopsy_options *options, char *why, size_t why_size);

#ifdef __cplusplus
}
#endif

#endif
