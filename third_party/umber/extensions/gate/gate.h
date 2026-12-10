/* App-agnostic material quality gate, lens backdrop charge estimator, and GPU frame-budget governor.
 * Built against public umber.h and material_ref.h; zero mutable globals. */
#ifndef UMBER_GATE_H
#define UMBER_GATE_H

#include "umber.h"

#if defined(__has_include)
#if __has_include("material_ref.h")
#include "material_ref.h"
#elif __has_include(<umber/material_ref.h>)
#include <umber/material_ref.h>
#else
#include "../material_ref/material_ref.h"
#endif
#else
#include "material_ref.h"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UMBER_GATE_BANDING_MAX 0.25
#define UMBER_GATE_BLOCKINESS_MAX 1.0
#define UMBER_GATE_SHIMMER_MAX 1.0
#define UMBER_GATE_SHIMMER_STEP 0.25
#define UMBER_GATE_LENS_BUDGET_BYTES (UINT64_C(128) << 20)

enum {
    UMBER_GATE_SHIMMER_FRAMES = 8,
    UMBER_GATE_MAX_LENSES = 64,
};

typedef enum umber_gate_test {
    UMBER_GATE_TEST_BANDING = 0,
    UMBER_GATE_TEST_BLOCKINESS,
    UMBER_GATE_TEST_SHIMMER,
} umber_gate_test;

typedef struct umber_gate_layout {
    int width, height;
    int x, y, w, h;
} umber_gate_layout;

typedef struct umber_gate_result {
    double banding, blockiness, shimmer;
    bool banding_ok, blockiness_ok, shimmer_ok, pass;
} umber_gate_result;

typedef struct umber_gate_lens_summary {
    uint32_t candidate_count, admitted_count, dropped_count;
    uint64_t total_bytes, admitted_bytes;
    bool over_count, over_budget;
} umber_gate_lens_summary;

typedef struct umber_gate_governor_config {
    uint64_t budget_ns;
    uint64_t demote_ns;
    uint64_t promote_ns;
    uint32_t demote_frames;
    uint32_t promote_frames;
} umber_gate_governor_config;

typedef struct umber_gate_governor {
    umber_gate_governor_config cfg;
    umber_glass mode;
    uint32_t over_streak;
    uint32_t under_streak;
    uint64_t ema_ns;
    uint64_t observations;
    uint32_t transitions;
    uint32_t promote_backoff;
    uint64_t last_promote_obs;
} umber_gate_governor;

/* Computes canvas and 96x48 (or taller for folded span) surface layout with safe blur/rim margins. */
umber_gate_layout umber_gate_layout_for(const umber_ref_material *mat, float radius, float waist, float span);

/* Generates a deterministic opaque RGBA8 backdrop (gradient, hard checkerboard, or 0.25px chirp). */
void umber_gate_backdrop(umber_gate_test test, int frame, const umber_gate_layout *layout, uint8_t *rgba);

/* Evaluates the undithered scalar reference over the surface (w * h * 3 doubles in [0, 255]). */
bool umber_gate_reference(const uint8_t *backdrop_rgba, const umber_gate_layout *layout, const umber_ref_material *mat,
                          const umber_ref_studio *studio, float radius, double *out_rgb);

/* Evaluates banding (line-averaged gradient error), blockiness (3x3 max), and shimmer (8x8 drift). */
double umber_gate_banding(const uint8_t *drawn_rgba, const double *ref_rgb, const umber_gate_layout *layout);
double umber_gate_blockiness(const uint8_t *drawn_rgba, const double *ref_rgb, const umber_gate_layout *layout);
double umber_gate_shimmer(const uint8_t *drawn_frames_rgba, const double *ref_frames_rgb,
                          const umber_gate_layout *layout, int frames);

/* Judges the three quality metrics against UMBER_GATE_*_MAX thresholds. */
umber_gate_result umber_gate_judge(double banding, double blockiness, double shimmer);

/* Draws all 3 gate tests into caller-supplied BG_TARGET on CORE and judges MAT against reference. */
bool umber_gate_verify_material(umber *core, umber_target *bg_target, const umber_material *mat,
                                const umber_studio *studio, float radius, umber_gate_result *out);

/* Estimates 64-lens / 128 MiB backdrop allocation charges directly across an umber_frame. */
bool umber_gate_lens_charge_frame(const umber_frame *frame, int width, int height, int glass_mode,
                                  uint32_t max_render_width, uint32_t max_render_height, umber_gate_lens_summary *out);

/* Returns default live GPU frame-budget governor config targeting <= 1.0 ms/frame. */
umber_gate_governor_config umber_gate_governor_default_config(void);

/* Initializes GOV to UMBER_GLASS_FULL with CFG (or defaults when CFG is NULL). */
void umber_gate_governor_init(umber_gate_governor *gov, const umber_gate_governor_config *cfg);

/* Observes one frame's GPU time and active lens count, returning the recommended glass tier. */
umber_glass umber_gate_governor_observe(umber_gate_governor *gov, uint64_t gpu_ns, uint32_t lens_count);

#ifdef __cplusplus
}
#endif

#endif
