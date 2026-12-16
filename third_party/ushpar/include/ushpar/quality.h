#ifndef USP_QUALITY_H
#define USP_QUALITY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Adaptive optical-surface quality and frame-pacing controller.
   - Caller owns usp_quality storage; no heap allocation or teardown is needed.
   - Instances carry no shared mutable state; serialize calls per instance.
   - NULL controller pointers are safe no-ops returning conservative defaults.
   - NULL config selects usp_quality_config_default(). NULL scene defaults to
     visible, active, full-motion, nominal thermal, non-low-power state.
   - All timestamps and durations are monotonic milliseconds (double); refresh
     rates are Hz (double). Non-finite or out-of-range inputs are sanitized.
   - Optical tiers emit exact floats 0.5f, 0.75f, or 1.0f for the optical
     surface only; text and artwork always remain native (1.0f). */

typedef enum usp_quality_tier {
    USP_QUALITY_HALF = 0,
    USP_QUALITY_THREE_QUARTER = 1,
    USP_QUALITY_FULL = 2,
} usp_quality_tier;

enum {
    USP_QUALITY_TIER_COUNT = USP_QUALITY_FULL + 1,
};

typedef enum usp_quality_thermal {
    USP_QUALITY_THERMAL_NOMINAL = 0,
    USP_QUALITY_THERMAL_FAIR = 1,
    USP_QUALITY_THERMAL_SERIOUS = 2,
    USP_QUALITY_THERMAL_CRITICAL = 3,
} usp_quality_thermal;

enum {
    USP_QUALITY_THERMAL_COUNT = USP_QUALITY_THERMAL_CRITICAL + 1,
};

typedef enum usp_quality_timing {
    USP_QUALITY_TIMING_UNKNOWN = 0,
    USP_QUALITY_TIMING_CADENCE = 1,
    USP_QUALITY_TIMING_SUBMIT = 2,
    USP_QUALITY_TIMING_GPU = 3,
} usp_quality_timing;

enum {
    USP_QUALITY_TIMING_COUNT = USP_QUALITY_TIMING_GPU + 1,
};

typedef enum usp_quality_reason {
    USP_QUALITY_REASON_NOMINAL = 0,
    USP_QUALITY_REASON_FORCED = 1,
    USP_QUALITY_REASON_THERMAL = 2,
    USP_QUALITY_REASON_LOW_POWER = 3,
    USP_QUALITY_REASON_OVERLOAD = 4,
    USP_QUALITY_REASON_RECOVERED = 5,
    USP_QUALITY_REASON_POLICY = 6,
} usp_quality_reason;

enum {
    USP_QUALITY_REASON_COUNT = USP_QUALITY_REASON_POLICY + 1,
};

enum {
    USP_QUALITY_SAMPLE_NONE = 0,
    USP_QUALITY_SAMPLE_IDLE = 1 << 0,
    USP_QUALITY_SAMPLE_STALL = 1 << 1,
    USP_QUALITY_SAMPLE_DISCONTINUITY = 1 << 2,
};

/* Start from usp_quality_config_default() and override only desired fields.
   Non-positive or non-finite numeric fields fall back to their defaults. */
typedef struct usp_quality_config {
    double refresh_hz;
    double reduced_playing_hz;
    double low_power_max_hz;
    usp_quality_tier initial_tier;
    usp_quality_tier floor;
    usp_quality_tier ceiling;
    usp_quality_tier low_power_ceiling;
    usp_quality_tier thermal_serious_ceiling;
    usp_quality_tier thermal_critical_ceiling;
    double jitter_margin_ms;
    double gap_overload_ratio;
    double gpu_drop_ratio;
    double gpu_restore_ratio;
    double drop_hold_ms;
    double restore_hold_ms;
    double max_restore_hold_ms;
    double probe_window_ms;
    double stall_cutoff_ms;
    uint32_t warmup_frames;
    uint32_t discontinuity_grace_frames;
    uint32_t min_overload_frames;
    uint32_t min_restore_frames;
} usp_quality_config;

/* Per-frame scene and host environment snapshot. Set refresh_hz to 0 to keep
   the controller's current refresh rate. */
typedef struct usp_quality_scene {
    bool hidden;
    bool reduced_motion;
    bool playing;
    bool ambient;
    bool dirty;
    bool low_power;
    usp_quality_thermal thermal;
    double refresh_hz;
} usp_quality_scene;

/* Frame completion feedback. When frame_gap_ms > 0 it is used directly;
   otherwise the gap is derived from consecutive timestamp_ms values. */
typedef struct usp_quality_sample {
    double timestamp_ms;
    double frame_gap_ms;
    double work_ms;
    usp_quality_timing timing;
    uint32_t flags;
} usp_quality_sample;

typedef struct usp_quality_decision {
    usp_quality_tier tier;
    usp_quality_tier effective_floor;
    usp_quality_tier effective_ceiling;
    usp_quality_reason reason;
    float optical_scale;
    bool render;
    bool ambient;
    bool wait_for_event;
    double frame_budget_ms;
    double wait_ms;
} usp_quality_decision;

typedef struct usp_quality_stats {
    uint64_t frames_planned;
    uint64_t frames_rendered;
    uint64_t frames_skipped;
    uint64_t samples_recorded;
    uint64_t samples_ignored;
    uint64_t drops;
    uint64_t restores;
    double smoothed_gap_ms;
    double smoothed_work_ms;
    uint32_t next_backoff_level;
} usp_quality_stats;

/* Internal controller state; interact through usp_quality_* functions only. */
typedef struct usp_quality {
    usp_quality_config config;
    double current_hz;
    double frame_budget_ms;
    double intentional_interval_ms;
    usp_quality_tier tier;
    usp_quality_tier effective_floor;
    usp_quality_tier effective_ceiling;
    usp_quality_tier forced_tier;
    usp_quality_tier probe_tier;
    usp_quality_reason reason;
    usp_quality_thermal last_thermal;
    bool forced_enabled;
    bool last_low_power;
    bool last_reduced;
    bool has_rendered_once;
    bool has_last_plan_ms;
    bool has_last_sample_ms;
    bool was_paused_or_hidden;
    bool expect_idle_gap;
    bool gap_ewma_valid;
    bool work_ewma_valid;
    bool in_probe;
    double last_plan_ms;
    double last_sample_ms;
    double gap_ewma_ms;
    double work_ewma_ms;
    double overload_ms;
    double recovery_ms;
    double probe_age_ms;
    double stable_at_tier_ms;
    uint32_t warmup_remaining;
    uint32_t grace_frames;
    uint32_t overload_frames;
    uint32_t recovery_frames;
    uint32_t consecutive_huge_gaps;
    uint32_t backoff_level[USP_QUALITY_TIER_COUNT];
    usp_quality_stats stats;
} usp_quality;

/* Returns exact optical scale float: 0.5f, 0.75f, or 1.0f. */
float usp_quality_scale(usp_quality_tier tier);
const char *usp_quality_tier_name(usp_quality_tier tier);
usp_quality_config usp_quality_config_default(void);

void usp_quality_init(usp_quality *q, const usp_quality_config *config);
void usp_quality_reset(usp_quality *q);

void usp_quality_set_refresh_hz(usp_quality *q, double refresh_hz);
void usp_quality_set_bounds(usp_quality *q, usp_quality_tier floor, usp_quality_tier ceiling);
void usp_quality_set_forced(usp_quality *q, bool enabled, usp_quality_tier tier);
void usp_quality_note_discontinuity(usp_quality *q);

usp_quality_decision usp_quality_plan(usp_quality *q, double now_ms, const usp_quality_scene *scene);
void usp_quality_record(usp_quality *q, const usp_quality_sample *sample);

usp_quality_tier usp_quality_current_tier(const usp_quality *q);
usp_quality_stats usp_quality_snapshot(const usp_quality *q);

#ifdef __cplusplus
}
#endif

#endif
