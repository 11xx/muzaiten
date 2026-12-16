#ifndef USP_GESTURE_H
#define USP_GESTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Portable deterministic gesture reducer and damped spring helper.
 *
 * Standing rules:
 * - Zero dynamic allocation and zero shared mutable state; distinct instances
 *   are thread-safe. Caller owns all structs and borrowed pointers for the call.
 * - Coordinates are in caller display pixels (+x right, +y down); angles are in
 *   radians with clockwise positive; times and durations are in monotonic seconds.
 * - Domain values (e.g. track seconds) are doubles bounded by target [min, max].
 * - Passing NULL for an optional out_intent discards the emitted intent safely.
 * - Invalid or non-finite external inputs never corrupt internal state; config
 *   setters reject invalid configs and leave existing state unchanged.
 * - When reduced_motion is true, springs snap immediately and kinetic coasting
 *   is bypassed so drags commit immediately on release. */

enum {
    USP_GESTURE_HISTORY_CAPACITY = 8,
};

#define USP_GESTURE_MOD_SHIFT (UINT32_C(1) << 0)
#define USP_GESTURE_MOD_CTRL (UINT32_C(1) << 1)
#define USP_GESTURE_MOD_ALT (UINT32_C(1) << 2)

typedef struct usp_spring_config {
    double angular_freq;
    double damping_ratio;
    double rest_epsilon;
    double velocity_epsilon;
} usp_spring_config;

typedef struct usp_spring {
    double value;
    double velocity;
    double target;
    bool settled;
} usp_spring;

typedef struct usp_spring_sample {
    double value;
    double velocity;
    bool settled;
} usp_spring_sample;

typedef struct usp_gesture_circle {
    double center_x;
    double center_y;
    double inner_radius;
    double outer_radius;
} usp_gesture_circle;

typedef struct usp_gesture_config {
    double drag_distance_px;
    double drag_angle_rad;
    double touch_slop_scale;
    double tap_max_duration_sec;
    double center_deadzone_px;
    double seconds_per_turn;
    double fine_min_scale;
    double shift_gear_scale;
    double detent_step;
    double detent_offset;
    double detent_strength;
    bool kinetic_enabled;
    double coast_friction;
    double coast_max_duration_sec;
    double coast_min_velocity_rad_s;
    double coast_max_velocity_rad_s;
    double coast_stop_velocity_rad_s;
    double velocity_window_sec;
    double coast_stop_dwell_sec;
    double key_step_units;
    double key_coarse_step_units;
    double external_seek_tolerance;
    usp_spring_config angle_spring;
    usp_spring_config lift_spring;
} usp_gesture_config;

typedef struct usp_gesture_target {
    uint32_t id;
    uint64_t epoch;
    uint64_t seek_epoch;
    usp_gesture_circle area;
    double viewport_width;
    double viewport_height;
    double min_value;
    double max_value;
    double host_value;
    double host_rate;
    bool enabled;
    bool has_ownership;
    bool can_scrub;
} usp_gesture_target;

typedef enum usp_gesture_event_kind {
    USP_GESTURE_EVENT_POINTER_DOWN,
    USP_GESTURE_EVENT_POINTER_MOVE,
    USP_GESTURE_EVENT_POINTER_UP,
    USP_GESTURE_EVENT_POINTER_CANCEL,
    USP_GESTURE_EVENT_CANCEL,
} usp_gesture_event_kind;

typedef enum usp_gesture_pointer_kind {
    USP_GESTURE_POINTER_MOUSE,
    USP_GESTURE_POINTER_TOUCH,
    USP_GESTURE_POINTER_PEN,
} usp_gesture_pointer_kind;

typedef struct usp_gesture_event {
    usp_gesture_event_kind kind;
    usp_gesture_pointer_kind pointer_kind;
    uint64_t pointer_id;
    double x;
    double y;
    double time_sec;
    uint32_t modifiers;
} usp_gesture_event;

typedef enum usp_gesture_nudge_mode {
    USP_GESTURE_NUDGE_STEP,
    USP_GESTURE_NUDGE_COARSE,
    USP_GESTURE_NUDGE_UNITS,
} usp_gesture_nudge_mode;

typedef enum usp_gesture_phase {
    USP_GESTURE_IDLE = 0,
    USP_GESTURE_ARMED,
    USP_GESTURE_DRAGGING,
    USP_GESTURE_COASTING,
} usp_gesture_phase;

typedef enum usp_gesture_intent_kind {
    USP_GESTURE_INTENT_NONE = 0,
    USP_GESTURE_INTENT_ACTIVATE,
    USP_GESTURE_INTENT_COMMIT,
    USP_GESTURE_INTENT_CANCEL,
} usp_gesture_intent_kind;

typedef enum usp_gesture_cancel_reason {
    USP_GESTURE_CANCEL_NONE = 0,
    USP_GESTURE_CANCEL_EXPLICIT,
    USP_GESTURE_CANCEL_POINTER,
    USP_GESTURE_CANCEL_OWNERSHIP,
    USP_GESTURE_CANCEL_TARGET_LOST,
    USP_GESTURE_CANCEL_EPOCH,
    USP_GESTURE_CANCEL_SEEK,
    USP_GESTURE_CANCEL_RESIZE,
    USP_GESTURE_CANCEL_BOUNDS,
    USP_GESTURE_CANCEL_INVALID_INPUT,
} usp_gesture_cancel_reason;

typedef struct usp_gesture_intent {
    usp_gesture_intent_kind kind;
    uint32_t target_id;
    uint64_t target_epoch;
    double value;
    double delta;
    double normalized;
    usp_gesture_cancel_reason cancel_reason;
} usp_gesture_intent;

typedef struct usp_gesture_sample {
    usp_gesture_phase phase;
    bool active;
    bool previewing;
    bool coasting;
    bool detent_active;
    double preview_value;
    double normalized_value;
    double detent_value;
    double raw_angle_rad;
    double scrub_angle_rad;
    double visual_angle_rad;
    double angular_velocity_rad_s;
    double lift;
    double press;
    double gear_scale;
} usp_gesture_sample;

typedef struct usp_gesture_history_entry {
    double time_sec;
    double angle_rad;
} usp_gesture_history_entry;

/* Treat fields as private; inspect live state via usp_gesture_sample_at. */
typedef struct usp_gesture {
    usp_gesture_config config;
    usp_gesture_phase phase;
    bool initialized;
    bool has_host_state;
    bool has_valid_angle;
    bool caught_coast;
    uint32_t active_target_id;
    uint64_t active_epoch;
    uint64_t active_seek_epoch;
    uint64_t pointer_id;
    usp_gesture_pointer_kind pointer_kind;
    usp_gesture_circle active_area;
    double active_viewport_width;
    double active_viewport_height;
    double active_min_value;
    double active_max_value;
    double last_time_sec;
    double last_host_time_sec;
    double last_host_value;
    double last_host_rate;
    double last_min_value;
    double last_max_value;
    double press_time_sec;
    double press_x;
    double press_y;
    double last_pointer_angle;
    double last_move_time_sec;
    double raw_angle_rad;
    double scrub_angle_rad;
    double anchor_value;
    double current_gear_scale;
    double drag_velocity_rad_s;
    double coast_start_time_sec;
    double coast_duration_sec;
    double coast_start_angle_rad;
    double coast_velocity_rad_s;
    double coast_friction;
    uint32_t history_head;
    uint32_t history_count;
    usp_gesture_history_entry history[USP_GESTURE_HISTORY_CAPACITY];
    usp_spring angle_offset_spring;
    usp_spring lift_spring;
    usp_spring press_spring;
} usp_gesture;

usp_spring_config usp_spring_default_config(void);
bool usp_spring_config_valid(const usp_spring_config *config);
void usp_spring_reset(usp_spring *spring, double value);
void usp_spring_set_target(usp_spring *spring, double target, bool reduced_motion);
void usp_spring_impulse(usp_spring *spring, double delta_velocity, bool reduced_motion);

/* Advances spring by dt_sec using closed-form analytic flow. Returns true while unsettled. */
bool usp_spring_step(usp_spring *spring, const usp_spring_config *config, double dt_sec, bool reduced_motion);

/* Pure read-only evaluation at dt_sec ahead of current state without mutation. */
usp_spring_sample usp_spring_eval(const usp_spring *spring, const usp_spring_config *config, double dt_sec,
                                  bool reduced_motion);

usp_gesture_config usp_gesture_default_config(void);
bool usp_gesture_config_valid(const usp_gesture_config *config);

/* Initializes reducer with config (or defaults if NULL). Unchanged on invalid config. */
bool usp_gesture_init(usp_gesture *gesture, const usp_gesture_config *config);

/* Updates document config for subsequent interactions. Unchanged on invalid config. */
bool usp_gesture_set_config(usp_gesture *gesture, const usp_gesture_config *config);

void usp_gesture_reset(usp_gesture *gesture);

/* Reduces one pointer or cancel event. Returns true when an intent is emitted. */
bool usp_gesture_reduce(usp_gesture *gesture, const usp_gesture_target *target, const usp_gesture_event *event,
                        bool reduced_motion, usp_gesture_intent *out_intent);

/* Validates target invariants and advances coasting/springs to time_sec. */
bool usp_gesture_advance(usp_gesture *gesture, const usp_gesture_target *target, double time_sec, bool reduced_motion,
                         usp_gesture_intent *out_intent);

/* Explicitly cancels any active gesture or coast. Returns true if an active gesture cancelled. */
bool usp_gesture_cancel(usp_gesture *gesture, double time_sec, bool reduced_motion, usp_gesture_intent *out_intent);

/* Generic keyboard/discrete nudge parity. Commits clamped delta and drives visual spring. */
bool usp_gesture_nudge(usp_gesture *gesture, const usp_gesture_target *target, usp_gesture_nudge_mode mode,
                       double amount, uint32_t modifiers, double time_sec, bool reduced_motion,
                       usp_gesture_intent *out_intent);

/* Keyboard activation parity for focused target (e.g. Enter/Space). */
bool usp_gesture_activate(usp_gesture *gesture, const usp_gesture_target *target, double time_sec, bool reduced_motion,
                          usp_gesture_intent *out_intent);

/* Pure presentation-time interpolation decoupled from input/advance timestamps. */
usp_gesture_sample usp_gesture_sample_at(const usp_gesture *gesture, double sample_time_sec, bool reduced_motion);

/* Returns true while dragging, coasting, or any visual spring remains unsettled. */
bool usp_gesture_needs_frame(const usp_gesture *gesture);

#ifdef __cplusplus
}
#endif

#endif
