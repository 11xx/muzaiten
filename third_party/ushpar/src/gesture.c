#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif
#ifdef __FAST_MATH__
#error "usp_gesture requires IEEE-754 arithmetic without -ffast-math"
#endif

#include <ushpar/gesture.h>

#include <math.h>
#include <string.h>

static const double USP_PI = 3.14159265358979323846;
static const double USP_TAU = 6.28318530717958647692;
static const double USP_GEOM_EPS = 1e-3;
static const double USP_BOUND_EPS = 1e-6;
static const double USP_MAX_IDLE_EXTRAP_SEC = 0.25;

static double clamp_d(double value, double lo, double hi) {
    if (value < lo) {
        return lo;
    }
    if (value > hi) {
        return hi;
    }
    return value;
}

static double wrap_pi(double delta) {
    double turns = floor((delta + USP_PI) / USP_TAU);
    double wrapped = delta - turns * USP_TAU;
    if (wrapped <= -USP_PI) {
        wrapped += USP_TAU;
    }
    return wrapped;
}

static double normalize_value(double value, double min_val, double max_val) {
    if (max_val <= min_val) {
        return 0.0;
    }
    return clamp_d((value - min_val) / (max_val - min_val), 0.0, 1.0);
}

static double angle_from_value(const usp_gesture_config *cfg, double min_val, double value) {
    return (value - min_val) * (USP_TAU / cfg->seconds_per_turn);
}

static double value_from_angle_delta(const usp_gesture_config *cfg, double angle_delta) {
    return angle_delta * (cfg->seconds_per_turn / USP_TAU);
}

static double angle_from_value_delta(const usp_gesture_config *cfg, double value_delta) {
    return value_delta * (USP_TAU / cfg->seconds_per_turn);
}

static bool point_in_circle(const usp_gesture_circle *c, double x, double y) {
    double dx = x - c->center_x;
    double dy = y - c->center_y;
    double dist = hypot(dx, dy);
    return dist >= c->inner_radius && dist <= c->outer_radius;
}

static bool circle_changed(const usp_gesture_circle *a, const usp_gesture_circle *b) {
    return fabs(a->center_x - b->center_x) > USP_GEOM_EPS || fabs(a->center_y - b->center_y) > USP_GEOM_EPS ||
           fabs(a->inner_radius - b->inner_radius) > USP_GEOM_EPS ||
           fabs(a->outer_radius - b->outer_radius) > USP_GEOM_EPS;
}

static bool target_valid(const usp_gesture_target *t) {
    if (t == NULL || t->id == 0) {
        return false;
    }
    if (!isfinite(t->area.center_x) || !isfinite(t->area.center_y) || !isfinite(t->area.inner_radius) ||
        !isfinite(t->area.outer_radius)) {
        return false;
    }
    if (t->area.inner_radius < 0.0 || t->area.outer_radius <= t->area.inner_radius) {
        return false;
    }
    if (!isfinite(t->viewport_width) || !isfinite(t->viewport_height) || t->viewport_width < 0.0 ||
        t->viewport_height < 0.0) {
        return false;
    }
    if (!isfinite(t->min_value) || !isfinite(t->max_value) || t->max_value < t->min_value) {
        return false;
    }
    return isfinite(t->host_value) && isfinite(t->host_rate);
}

static void write_intent(usp_gesture_intent *out, usp_gesture_intent intent) {
    if (out != NULL) {
        *out = intent;
    }
}

static void clear_intent(usp_gesture_intent *out) {
    write_intent(out, (usp_gesture_intent){0});
}

usp_spring_config usp_spring_default_config(void) {
    return (usp_spring_config){
        .angular_freq = 24.0,
        .damping_ratio = 1.0,
        .rest_epsilon = 1e-4,
        .velocity_epsilon = 1e-4,
    };
}

bool usp_spring_config_valid(const usp_spring_config *config) {
    if (config == NULL) {
        return false;
    }
    return isfinite(config->angular_freq) && config->angular_freq > 0.0 && isfinite(config->damping_ratio) &&
           config->damping_ratio > 0.0 && isfinite(config->rest_epsilon) && config->rest_epsilon > 0.0 &&
           isfinite(config->velocity_epsilon) && config->velocity_epsilon > 0.0;
}

void usp_spring_reset(usp_spring *spring, double value) {
    if (spring == NULL) {
        return;
    }
    double safe = isfinite(value) ? value : 0.0;
    *spring = (usp_spring){
        .value = safe,
        .velocity = 0.0,
        .target = safe,
        .settled = true,
    };
}

void usp_spring_set_target(usp_spring *spring, double target, bool reduced_motion) {
    if (spring == NULL || !isfinite(target)) {
        return;
    }
    if (!isfinite(spring->value) || !isfinite(spring->velocity)) {
        usp_spring_reset(spring, target);
        return;
    }
    spring->target = target;
    if (reduced_motion) {
        spring->value = target;
        spring->velocity = 0.0;
        spring->settled = true;
    } else if (spring->value != target || spring->velocity != 0.0) {
        spring->settled = false;
    }
}

void usp_spring_impulse(usp_spring *spring, double delta_velocity, bool reduced_motion) {
    if (spring == NULL || !isfinite(delta_velocity) || reduced_motion || delta_velocity == 0.0) {
        return;
    }
    if (!isfinite(spring->value) || !isfinite(spring->target) || !isfinite(spring->velocity)) {
        usp_spring_reset(spring, 0.0);
        return;
    }
    spring->velocity += delta_velocity;
    spring->settled = false;
}

usp_spring_sample usp_spring_eval(const usp_spring *spring, const usp_spring_config *config, double dt_sec,
                                  bool reduced_motion) {
    if (spring == NULL) {
        return (usp_spring_sample){.settled = true};
    }
    double target = isfinite(spring->target) ? spring->target : 0.0;
    if (!isfinite(spring->value) || !isfinite(spring->velocity) || reduced_motion || spring->settled) {
        return (usp_spring_sample){.value = target, .velocity = 0.0, .settled = true};
    }
    usp_spring_config cfg = usp_spring_config_valid(config) ? *config : usp_spring_default_config();
    double x0 = spring->value - target;
    double v0 = spring->velocity;
    if (!isfinite(dt_sec) || dt_sec <= 0.0) {
        if (fabs(x0) <= cfg.rest_epsilon && fabs(v0) <= cfg.velocity_epsilon) {
            return (usp_spring_sample){.value = target, .velocity = 0.0, .settled = true};
        }
        return (usp_spring_sample){.value = spring->value, .velocity = v0, .settled = false};
    }

    double w = cfg.angular_freq;
    double z = cfg.damping_ratio;
    double x = 0.0;
    double v = 0.0;
    if (fabs(z - 1.0) <= 1e-6) {
        if (w * dt_sec > 40.0) {
            return (usp_spring_sample){.value = target, .velocity = 0.0, .settled = true};
        }
        double e = exp(-w * dt_sec);
        double c = v0 + w * x0;
        x = e * (x0 + c * dt_sec);
        v = e * (v0 - c * w * dt_sec);
    } else if (z < 1.0) {
        if (z * w * dt_sec > 40.0) {
            return (usp_spring_sample){.value = target, .velocity = 0.0, .settled = true};
        }
        double wd = w * sqrt(1.0 - z * z);
        double e = exp(-z * w * dt_sec);
        double b = (v0 + z * w * x0) / wd;
        double cs = cos(wd * dt_sec);
        double sn = sin(wd * dt_sec);
        x = e * (x0 * cs + b * sn);
        v = e * ((b * wd - z * w * x0) * cs - (x0 * wd + z * w * b) * sn);
    } else {
        double s = w * sqrt(z * z - 1.0);
        double r1 = -z * w + s;
        double r2 = -z * w - s;
        if (-r1 * dt_sec > 40.0) {
            return (usp_spring_sample){.value = target, .velocity = 0.0, .settled = true};
        }
        double e1 = exp(r1 * dt_sec);
        double e2 = (-r2 * dt_sec > 40.0) ? 0.0 : exp(r2 * dt_sec);
        double c1 = (v0 - r2 * x0) / (2.0 * s);
        double c2 = (r1 * x0 - v0) / (2.0 * s);
        x = c1 * e1 + c2 * e2;
        v = c1 * r1 * e1 + c2 * r2 * e2;
    }

    if (fabs(x) <= cfg.rest_epsilon && fabs(v) <= cfg.velocity_epsilon) {
        return (usp_spring_sample){.value = target, .velocity = 0.0, .settled = true};
    }
    return (usp_spring_sample){.value = target + x, .velocity = v, .settled = false};
}

bool usp_spring_step(usp_spring *spring, const usp_spring_config *config, double dt_sec, bool reduced_motion) {
    if (spring == NULL) {
        return false;
    }
    usp_spring_sample s = usp_spring_eval(spring, config, dt_sec, reduced_motion);
    spring->value = s.value;
    spring->velocity = s.velocity;
    spring->settled = s.settled;
    return !spring->settled;
}

usp_gesture_config usp_gesture_default_config(void) {
    return (usp_gesture_config){
        .drag_distance_px = 6.0,
        .drag_angle_rad = 0.06,
        .touch_slop_scale = 1.5,
        .tap_max_duration_sec = 0.0,
        .center_deadzone_px = 8.0,
        .seconds_per_turn = 30.0,
        .fine_min_scale = 0.20,
        .shift_gear_scale = 0.25,
        .detent_step = 0.0,
        .detent_offset = 0.0,
        .detent_strength = 0.0,
        .kinetic_enabled = true,
        .coast_friction = 6.0,
        .coast_max_duration_sec = 0.65,
        .coast_min_velocity_rad_s = 0.75,
        .coast_max_velocity_rad_s = 40.0,
        .coast_stop_velocity_rad_s = 0.08,
        .velocity_window_sec = 0.08,
        .coast_stop_dwell_sec = 0.06,
        .key_step_units = 5.0,
        .key_coarse_step_units = 15.0,
        .external_seek_tolerance = 1.5,
        .angle_spring =
            {
                .angular_freq = 28.0,
                .damping_ratio = 1.0,
                .rest_epsilon = 1e-4,
                .velocity_epsilon = 1e-4,
            },
        .lift_spring =
            {
                .angular_freq = 26.0,
                .damping_ratio = 1.0,
                .rest_epsilon = 1e-4,
                .velocity_epsilon = 1e-4,
            },
    };
}

bool usp_gesture_config_valid(const usp_gesture_config *cfg) {
    if (cfg == NULL) {
        return false;
    }
    if (!isfinite(cfg->drag_distance_px) || cfg->drag_distance_px < 0.0 || !isfinite(cfg->drag_angle_rad) ||
        cfg->drag_angle_rad < 0.0 || !isfinite(cfg->touch_slop_scale) || cfg->touch_slop_scale < 1.0 ||
        !isfinite(cfg->tap_max_duration_sec) || cfg->tap_max_duration_sec < 0.0 || !isfinite(cfg->center_deadzone_px) ||
        cfg->center_deadzone_px < 0.0) {
        return false;
    }
    if (!isfinite(cfg->seconds_per_turn) || cfg->seconds_per_turn <= 0.0 || !isfinite(cfg->fine_min_scale) ||
        cfg->fine_min_scale <= 0.0 || cfg->fine_min_scale > 1.0 || !isfinite(cfg->shift_gear_scale) ||
        cfg->shift_gear_scale <= 0.0 || cfg->shift_gear_scale > 1.0) {
        return false;
    }
    if (!isfinite(cfg->detent_step) || cfg->detent_step < 0.0 || !isfinite(cfg->detent_offset) ||
        !isfinite(cfg->detent_strength) || cfg->detent_strength < 0.0 || cfg->detent_strength > 1.0) {
        return false;
    }
    if (!isfinite(cfg->coast_friction) || cfg->coast_friction <= 0.0 || !isfinite(cfg->coast_max_duration_sec) ||
        cfg->coast_max_duration_sec < 0.0 || !isfinite(cfg->coast_min_velocity_rad_s) ||
        cfg->coast_min_velocity_rad_s < 0.0 || !isfinite(cfg->coast_max_velocity_rad_s) ||
        cfg->coast_max_velocity_rad_s < cfg->coast_min_velocity_rad_s || !isfinite(cfg->coast_stop_velocity_rad_s) ||
        cfg->coast_stop_velocity_rad_s <= 0.0 || !isfinite(cfg->velocity_window_sec) ||
        cfg->velocity_window_sec <= 0.0 || !isfinite(cfg->coast_stop_dwell_sec) || cfg->coast_stop_dwell_sec < 0.0) {
        return false;
    }
    if (!isfinite(cfg->key_step_units) || cfg->key_step_units <= 0.0 || !isfinite(cfg->key_coarse_step_units) ||
        cfg->key_coarse_step_units < cfg->key_step_units || !isfinite(cfg->external_seek_tolerance) ||
        cfg->external_seek_tolerance < 0.0) {
        return false;
    }
    return usp_spring_config_valid(&cfg->angle_spring) && usp_spring_config_valid(&cfg->lift_spring);
}

static void ensure_initialized(usp_gesture *g) {
    if (!g->initialized) {
        usp_gesture_config cfg = usp_gesture_default_config();
        *g = (usp_gesture){0};
        g->config = cfg;
        g->initialized = true;
        g->current_gear_scale = 1.0;
        usp_spring_reset(&g->angle_offset_spring, 0.0);
        usp_spring_reset(&g->lift_spring, 0.0);
        usp_spring_reset(&g->press_spring, 0.0);
    }
}

bool usp_gesture_init(usp_gesture *gesture, const usp_gesture_config *config) {
    if (gesture == NULL) {
        return false;
    }
    usp_gesture_config chosen = usp_gesture_default_config();
    if (config != NULL) {
        if (!usp_gesture_config_valid(config)) {
            return false;
        }
        chosen = *config;
    }
    *gesture = (usp_gesture){0};
    gesture->config = chosen;
    gesture->initialized = true;
    gesture->current_gear_scale = 1.0;
    usp_spring_reset(&gesture->angle_offset_spring, 0.0);
    usp_spring_reset(&gesture->lift_spring, 0.0);
    usp_spring_reset(&gesture->press_spring, 0.0);
    return true;
}

bool usp_gesture_set_config(usp_gesture *gesture, const usp_gesture_config *config) {
    if (gesture == NULL || !usp_gesture_config_valid(config)) {
        return false;
    }
    ensure_initialized(gesture);
    gesture->config = *config;
    return true;
}

void usp_gesture_reset(usp_gesture *gesture) {
    if (gesture == NULL) {
        return;
    }
    usp_gesture_config cfg = gesture->initialized ? gesture->config : usp_gesture_default_config();
    (void)usp_gesture_init(gesture, &cfg);
}

static double apply_detent(const usp_gesture_config *cfg, double raw_val, double min_val, double max_val,
                           bool *detent_active, double *detent_val) {
    *detent_active = false;
    *detent_val = 0.0;
    if (raw_val <= min_val) {
        return min_val;
    }
    if (raw_val >= max_val) {
        return max_val;
    }
    if (cfg->detent_step <= 0.0 || cfg->detent_strength <= 0.0) {
        return raw_val;
    }
    double step = cfg->detent_step;
    double half = 0.5 * step;
    double idx = floor((raw_val - cfg->detent_offset) / step + 0.5);
    double center = cfg->detent_offset + idx * step;
    if (center < min_val || center > max_val) {
        return raw_val;
    }
    double u = (raw_val - center) / half;
    double a = fabs(u);
    double s = cfg->detent_strength;
    double z = 0.35 * s;
    *detent_val = center;
    if (a <= z) {
        *detent_active = true;
        return clamp_d(center, min_val, max_val);
    }
    double q = (a - z) / (1.0 - z);
    double warped = q * (1.0 - 0.5 * s + 0.5 * s * q);
    return clamp_d(center + copysign(warped * half, u), min_val, max_val);
}

static double compute_gear_scale(const usp_gesture_config *cfg, const usp_gesture_circle *area, double x, double y,
                                 uint32_t modifiers) {
    double dist = hypot(x - area->center_x, y - area->center_y);
    double radial = 1.0;
    if (dist > area->outer_radius && area->outer_radius > 0.0) {
        radial = clamp_d(area->outer_radius / dist, cfg->fine_min_scale, 1.0);
    }
    double shift = (modifiers & USP_GESTURE_MOD_SHIFT) != 0 ? cfg->shift_gear_scale : 1.0;
    return radial * shift;
}

static void history_clear(usp_gesture *g) {
    g->history_head = 0;
    g->history_count = 0;
}

static void history_push(usp_gesture *g, double time_sec, double angle_rad) {
    double min_slot_dt = g->config.velocity_window_sec / (double)(USP_GESTURE_HISTORY_CAPACITY - 1);
    if (g->history_count > 0) {
        uint32_t newest = (g->history_head + USP_GESTURE_HISTORY_CAPACITY - 1u) % USP_GESTURE_HISTORY_CAPACITY;
        if (time_sec <= g->history[newest].time_sec) {
            g->history[newest].angle_rad = angle_rad;
            return;
        }
        if (g->history_count >= 2) {
            uint32_t prev = (g->history_head + USP_GESTURE_HISTORY_CAPACITY - 2u) % USP_GESTURE_HISTORY_CAPACITY;
            if (time_sec - g->history[prev].time_sec < min_slot_dt) {
                g->history[newest].time_sec = time_sec;
                g->history[newest].angle_rad = angle_rad;
                return;
            }
        }
    }
    g->history[g->history_head] = (usp_gesture_history_entry){
        .time_sec = time_sec,
        .angle_rad = angle_rad,
    };
    g->history_head = (g->history_head + 1u) % USP_GESTURE_HISTORY_CAPACITY;
    if (g->history_count < USP_GESTURE_HISTORY_CAPACITY) {
        g->history_count++;
    }
}

static double history_velocity(const usp_gesture *g, double now_sec) {
    if (g->history_count < 2) {
        return 0.0;
    }
    uint32_t newest_idx = (g->history_head + USP_GESTURE_HISTORY_CAPACITY - 1u) % USP_GESTURE_HISTORY_CAPACITY;
    usp_gesture_history_entry newest = g->history[newest_idx];
    if (now_sec - newest.time_sec > g->config.coast_stop_dwell_sec) {
        return 0.0;
    }
    usp_gesture_history_entry chosen = newest;
    bool found = false;
    for (uint32_t i = 1; i < g->history_count; ++i) {
        uint32_t idx = (newest_idx + USP_GESTURE_HISTORY_CAPACITY - i) % USP_GESTURE_HISTORY_CAPACITY;
        usp_gesture_history_entry candidate = g->history[idx];
        double span = newest.time_sec - candidate.time_sec;
        if (span <= g->config.velocity_window_sec) {
            chosen = candidate;
            found = true;
        } else if (!found && span <= 2.0 * g->config.velocity_window_sec) {
            chosen = candidate;
            found = true;
            break;
        } else {
            break;
        }
    }
    double dt = newest.time_sec - chosen.time_sec;
    if (!found || dt <= 1e-6) {
        return 0.0;
    }
    double vel = (newest.angle_rad - chosen.angle_rad) / dt;
    return clamp_d(vel, -g->config.coast_max_velocity_rad_s, g->config.coast_max_velocity_rad_s);
}

static void step_springs(usp_gesture *g, double time_sec, bool reduced_motion) {
    double dt = time_sec > g->last_time_sec ? (time_sec - g->last_time_sec) : 0.0;
    usp_spring_step(&g->angle_offset_spring, &g->config.angle_spring, dt, reduced_motion);
    usp_spring_step(&g->lift_spring, &g->config.lift_spring, dt, reduced_motion);
    usp_spring_step(&g->press_spring, &g->config.lift_spring, dt, reduced_motion);
    if (time_sec > g->last_time_sec) {
        g->last_time_sec = time_sec;
    }
}

static void sync_host_state(usp_gesture *g, const usp_gesture_target *t, double time_sec) {
    if (!target_valid(t)) {
        return;
    }
    bool had = g->has_host_state;
    g->has_host_state = true;
    g->last_host_value = clamp_d(t->host_value, t->min_value, t->max_value);
    g->last_host_rate = t->host_rate;
    g->last_min_value = t->min_value;
    g->last_max_value = t->max_value;
    if (!had || time_sec >= g->last_host_time_sec) {
        g->last_host_time_sec = time_sec;
    }
}

static usp_gesture_cancel_reason check_invariants(const usp_gesture *g, const usp_gesture_target *t, double time_sec) {
    if (t == NULL || !target_valid(t)) {
        return USP_GESTURE_CANCEL_TARGET_LOST;
    }
    if (!t->has_ownership) {
        return USP_GESTURE_CANCEL_OWNERSHIP;
    }
    if (!t->enabled || t->id != g->active_target_id) {
        return USP_GESTURE_CANCEL_TARGET_LOST;
    }
    if (t->epoch != g->active_epoch) {
        return USP_GESTURE_CANCEL_EPOCH;
    }
    if (t->seek_epoch != g->active_seek_epoch) {
        return USP_GESTURE_CANCEL_SEEK;
    }
    if (circle_changed(&g->active_area, &t->area) ||
        fabs(g->active_viewport_width - t->viewport_width) > USP_GEOM_EPS ||
        fabs(g->active_viewport_height - t->viewport_height) > USP_GEOM_EPS) {
        return USP_GESTURE_CANCEL_RESIZE;
    }
    if (fabs(g->active_min_value - t->min_value) > USP_BOUND_EPS ||
        fabs(g->active_max_value - t->max_value) > USP_BOUND_EPS) {
        return USP_GESTURE_CANCEL_BOUNDS;
    }
    if ((g->phase == USP_GESTURE_DRAGGING || g->phase == USP_GESTURE_COASTING) && !t->can_scrub) {
        return USP_GESTURE_CANCEL_TARGET_LOST;
    }
    if (g->config.external_seek_tolerance > 0.0 && g->has_host_state) {
        double dt = time_sec > g->last_host_time_sec ? (time_sec - g->last_host_time_sec) : 0.0;
        double expected = clamp_d(g->last_host_value + g->last_host_rate * dt, t->min_value, t->max_value);
        if (fabs(t->host_value - expected) > g->config.external_seek_tolerance) {
            return USP_GESTURE_CANCEL_SEEK;
        }
    }
    return USP_GESTURE_CANCEL_NONE;
}

static void eval_coast_angles(const usp_gesture *g, double elapsed, double *out_scrub, double *out_vel) {
    double t = clamp_d(elapsed, 0.0, g->coast_duration_sec);
    double disp = (g->coast_velocity_rad_s / g->coast_friction) * (1.0 - exp(-g->coast_friction * t));
    *out_scrub = g->coast_start_angle_rad + disp;
    *out_vel = (t < g->coast_duration_sec) ? (g->coast_velocity_rad_s * exp(-g->coast_friction * t)) : 0.0;
}

static bool perform_cancel(usp_gesture *g, const usp_gesture_target *target, usp_gesture_cancel_reason reason,
                           double time_sec, bool reduced_motion, usp_gesture_intent *out_intent) {
    if (g->phase == USP_GESTURE_IDLE) {
        clear_intent(out_intent);
        return false;
    }
    usp_gesture_sample before = usp_gesture_sample_at(g, time_sec, reduced_motion);
    uint32_t tid = g->active_target_id;
    uint64_t epoch = g->active_epoch;

    g->phase = USP_GESTURE_IDLE;
    g->has_valid_angle = false;
    g->caught_coast = false;
    g->raw_angle_rad = 0.0;
    g->scrub_angle_rad = 0.0;
    g->drag_velocity_rad_s = 0.0;
    g->current_gear_scale = 1.0;
    history_clear(g);

    if (target != NULL && target_valid(target)) {
        sync_host_state(g, target, time_sec);
    }
    double base_angle = g->has_host_state ? angle_from_value(&g->config, g->last_min_value, g->last_host_value) : 0.0;
    double offset = clamp_d(before.visual_angle_rad - base_angle, -USP_TAU, USP_TAU);
    if (reduced_motion) {
        usp_spring_reset(&g->angle_offset_spring, 0.0);
    } else {
        usp_spring_reset(&g->angle_offset_spring, offset);
        usp_spring_set_target(&g->angle_offset_spring, 0.0, false);
    }
    usp_spring_set_target(&g->lift_spring, 0.0, reduced_motion);
    usp_spring_set_target(&g->press_spring, 0.0, reduced_motion);

    write_intent(out_intent, (usp_gesture_intent){
                                 .kind = USP_GESTURE_INTENT_CANCEL,
                                 .target_id = tid,
                                 .target_epoch = epoch,
                                 .cancel_reason = reason,
                             });
    return true;
}

static bool emit_commit(usp_gesture *g, double final_value, double time_sec, bool reduced_motion,
                        usp_gesture_intent *out_intent) {
    double clamped = clamp_d(final_value, g->active_min_value, g->active_max_value);
    double delta = clamped - g->anchor_value;
    usp_gesture_intent intent = {
        .kind = USP_GESTURE_INTENT_COMMIT,
        .target_id = g->active_target_id,
        .target_epoch = g->active_epoch,
        .value = clamped,
        .delta = delta,
        .normalized = normalize_value(clamped, g->active_min_value, g->active_max_value),
    };
    g->phase = USP_GESTURE_IDLE;
    g->has_valid_angle = false;
    g->caught_coast = false;
    g->raw_angle_rad = 0.0;
    g->scrub_angle_rad = 0.0;
    g->drag_velocity_rad_s = 0.0;
    g->current_gear_scale = 1.0;
    history_clear(g);
    g->has_host_state = true;
    g->last_host_value = clamped;
    g->last_host_time_sec = time_sec;
    usp_spring_reset(&g->angle_offset_spring, 0.0);
    usp_spring_set_target(&g->lift_spring, 0.0, reduced_motion);
    usp_spring_set_target(&g->press_spring, 0.0, reduced_motion);
    write_intent(out_intent, intent);
    return true;
}

static void start_capture(usp_gesture *g, const usp_gesture_target *t, const usp_gesture_event *ev, double anchor,
                          bool caught_coast, bool reduced_motion) {
    g->phase = USP_GESTURE_ARMED;
    g->caught_coast = caught_coast;
    g->active_target_id = t->id;
    g->active_epoch = t->epoch;
    g->active_seek_epoch = t->seek_epoch;
    g->pointer_id = ev->pointer_id;
    g->pointer_kind = ev->pointer_kind;
    g->active_area = t->area;
    g->active_viewport_width = t->viewport_width;
    g->active_viewport_height = t->viewport_height;
    g->active_min_value = t->min_value;
    g->active_max_value = t->max_value;
    g->press_time_sec = ev->time_sec;
    g->last_move_time_sec = ev->time_sec;
    g->press_x = ev->x;
    g->press_y = ev->y;
    g->raw_angle_rad = 0.0;
    g->scrub_angle_rad = 0.0;
    g->anchor_value = clamp_d(anchor, t->min_value, t->max_value);
    g->drag_velocity_rad_s = 0.0;
    g->current_gear_scale = compute_gear_scale(&g->config, &t->area, ev->x, ev->y, ev->modifiers);
    history_clear(g);

    double dx = ev->x - t->area.center_x;
    double dy = ev->y - t->area.center_y;
    if (hypot(dx, dy) >= g->config.center_deadzone_px) {
        g->has_valid_angle = true;
        g->last_pointer_angle = atan2(dy, dx);
    } else {
        g->has_valid_angle = false;
        g->last_pointer_angle = 0.0;
    }

    usp_spring_reset(&g->angle_offset_spring, 0.0);
    usp_spring_set_target(&g->press_spring, 1.0, reduced_motion);
    if (caught_coast) {
        usp_spring_set_target(&g->lift_spring, 1.0, reduced_motion);
    }
}

static bool handle_pointer_down(usp_gesture *g, const usp_gesture_target *t, const usp_gesture_event *ev,
                                bool reduced_motion, usp_gesture_intent *out_intent) {
    clear_intent(out_intent);
    if (g->phase == USP_GESTURE_ARMED || g->phase == USP_GESTURE_DRAGGING) {
        return false;
    }
    if (!target_valid(t) || !t->enabled || !t->has_ownership) {
        return false;
    }
    if (!point_in_circle(&t->area, ev->x, ev->y)) {
        return false;
    }
    double anchor = t->host_value;
    bool caught = false;
    if (g->phase == USP_GESTURE_COASTING) {
        usp_gesture_sample s = usp_gesture_sample_at(g, ev->time_sec, reduced_motion);
        anchor = s.preview_value;
        caught = true;
    }
    sync_host_state(g, t, ev->time_sec);
    start_capture(g, t, ev, anchor, caught, reduced_motion);
    return false;
}

static void handle_pointer_move(usp_gesture *g, const usp_gesture_target *t, const usp_gesture_event *ev,
                                bool reduced_motion) {
    double gear = compute_gear_scale(&g->config, &g->active_area, ev->x, ev->y, ev->modifiers);
    g->current_gear_scale = gear;
    double dx = ev->x - g->active_area.center_x;
    double dy = ev->y - g->active_area.center_y;
    double radius = hypot(dx, dy);
    double d_angle = 0.0;
    if (radius >= g->config.center_deadzone_px) {
        double angle = atan2(dy, dx);
        if (g->has_valid_angle) {
            d_angle = wrap_pi(angle - g->last_pointer_angle);
        }
        g->last_pointer_angle = angle;
        g->has_valid_angle = true;
    }

    if (!t->can_scrub) {
        return;
    }
    g->raw_angle_rad += d_angle;
    g->scrub_angle_rad += d_angle * gear;
    g->last_move_time_sec = ev->time_sec;

    if (g->phase == USP_GESTURE_ARMED) {
        double slop = g->config.drag_distance_px;
        if (g->pointer_kind == USP_GESTURE_POINTER_TOUCH) {
            slop *= g->config.touch_slop_scale;
        }
        double moved = hypot(ev->x - g->press_x, ev->y - g->press_y);
        if (moved < slop && fabs(g->raw_angle_rad) < g->config.drag_angle_rad) {
            return;
        }
        g->phase = USP_GESTURE_DRAGGING;
        if (!g->caught_coast) {
            g->anchor_value = clamp_d(t->host_value, g->active_min_value, g->active_max_value);
        }
        history_clear(g);
        history_push(g, g->press_time_sec, 0.0);
        usp_spring_set_target(&g->lift_spring, 1.0, reduced_motion);
    }

    history_push(g, ev->time_sec, g->scrub_angle_rad);
    g->drag_velocity_rad_s = history_velocity(g, ev->time_sec);
}

static bool begin_coast_or_commit(usp_gesture *g, const usp_gesture_event *ev, bool reduced_motion,
                                  usp_gesture_intent *out_intent) {
    bool detent_active = false;
    double detent_val = 0.0;
    double raw_val = g->anchor_value + value_from_angle_delta(&g->config, g->scrub_angle_rad);
    double current_val =
        apply_detent(&g->config, raw_val, g->active_min_value, g->active_max_value, &detent_active, &detent_val);
    double vel = history_velocity(g, ev->time_sec);
    if (!g->config.kinetic_enabled || reduced_motion || g->config.coast_max_duration_sec <= 0.0 ||
        fabs(vel) < g->config.coast_min_velocity_rad_s || fabs(vel) <= g->config.coast_stop_velocity_rad_s) {
        return emit_commit(g, current_val, ev->time_sec, reduced_motion, out_intent);
    }

    double min_angle = angle_from_value_delta(&g->config, g->active_min_value - g->anchor_value);
    double max_angle = angle_from_value_delta(&g->config, g->active_max_value - g->anchor_value);
    double start_angle = clamp_d(g->scrub_angle_rad, min_angle, max_angle);
    double room = vel > 0.0 ? (max_angle - start_angle) : (start_angle - min_angle);
    if (room <= 1e-9) {
        return emit_commit(g, current_val, ev->time_sec, reduced_motion, out_intent);
    }

    double lambda = g->config.coast_friction;
    double t_stop = log(fabs(vel) / g->config.coast_stop_velocity_rad_s) / lambda;
    double duration = fmin(t_stop, g->config.coast_max_duration_sec);
    double dist = (fabs(vel) / lambda) * (1.0 - exp(-lambda * duration));
    if (dist > room) {
        double ratio = clamp_d((room * lambda) / fabs(vel), 0.0, 1.0 - 1e-12);
        duration = fmin(duration, -log(1.0 - ratio) / lambda);
    }
    if (!isfinite(duration) || duration <= 1e-6) {
        return emit_commit(g, current_val, ev->time_sec, reduced_motion, out_intent);
    }

    g->phase = USP_GESTURE_COASTING;
    g->coast_start_time_sec = ev->time_sec;
    g->coast_duration_sec = duration;
    g->coast_start_angle_rad = start_angle;
    g->coast_velocity_rad_s = vel;
    g->coast_friction = lambda;
    usp_spring_set_target(&g->press_spring, 0.0, reduced_motion);
    usp_spring_set_target(&g->lift_spring, 1.0, reduced_motion);
    clear_intent(out_intent);
    return false;
}

static bool handle_pointer_up(usp_gesture *g, const usp_gesture_event *ev, bool reduced_motion,
                              usp_gesture_intent *out_intent) {
    if (g->phase == USP_GESTURE_DRAGGING) {
        return begin_coast_or_commit(g, ev, reduced_motion, out_intent);
    }
    if (g->phase != USP_GESTURE_ARMED) {
        clear_intent(out_intent);
        return false;
    }
    if (g->caught_coast) {
        return emit_commit(g, g->anchor_value, ev->time_sec, reduced_motion, out_intent);
    }
    bool inside = point_in_circle(&g->active_area, ev->x, ev->y);
    double held = ev->time_sec - g->press_time_sec;
    bool within_tap = g->config.tap_max_duration_sec <= 0.0 || held <= g->config.tap_max_duration_sec;
    uint32_t tid = g->active_target_id;
    uint64_t epoch = g->active_epoch;

    g->phase = USP_GESTURE_IDLE;
    g->has_valid_angle = false;
    g->raw_angle_rad = 0.0;
    g->scrub_angle_rad = 0.0;
    g->current_gear_scale = 1.0;
    history_clear(g);
    usp_spring_set_target(&g->press_spring, 0.0, reduced_motion);
    usp_spring_set_target(&g->lift_spring, 0.0, reduced_motion);

    if (inside && within_tap) {
        write_intent(out_intent, (usp_gesture_intent){
                                     .kind = USP_GESTURE_INTENT_ACTIVATE,
                                     .target_id = tid,
                                     .target_epoch = epoch,
                                 });
        return true;
    }
    clear_intent(out_intent);
    return false;
}

bool usp_gesture_reduce(usp_gesture *gesture, const usp_gesture_target *target, const usp_gesture_event *event,
                        bool reduced_motion, usp_gesture_intent *out_intent) {
    clear_intent(out_intent);
    if (gesture == NULL || event == NULL) {
        return false;
    }
    ensure_initialized(gesture);
    if (!isfinite(event->time_sec)) {
        return perform_cancel(gesture, target, USP_GESTURE_CANCEL_INVALID_INPUT, gesture->last_time_sec, reduced_motion,
                              out_intent);
    }
    double now = event->time_sec >= gesture->last_time_sec ? event->time_sec : gesture->last_time_sec;
    step_springs(gesture, now, reduced_motion);

    if (event->kind == USP_GESTURE_EVENT_CANCEL) {
        return perform_cancel(gesture, target, USP_GESTURE_CANCEL_EXPLICIT, now, reduced_motion, out_intent);
    }
    if (event->kind == USP_GESTURE_EVENT_POINTER_CANCEL) {
        if ((gesture->phase == USP_GESTURE_ARMED || gesture->phase == USP_GESTURE_DRAGGING) &&
            event->pointer_id == gesture->pointer_id) {
            return perform_cancel(gesture, target, USP_GESTURE_CANCEL_POINTER, now, reduced_motion, out_intent);
        }
        return false;
    }
    if (!isfinite(event->x) || !isfinite(event->y)) {
        return perform_cancel(gesture, target, USP_GESTURE_CANCEL_INVALID_INPUT, now, reduced_motion, out_intent);
    }
    if (gesture->phase != USP_GESTURE_IDLE) {
        usp_gesture_cancel_reason reason = check_invariants(gesture, target, now);
        if (reason != USP_GESTURE_CANCEL_NONE) {
            return perform_cancel(gesture, target, reason, now, reduced_motion, out_intent);
        }
        sync_host_state(gesture, target, now);
    }

    usp_gesture_event clean = *event;
    clean.time_sec = now;
    if (clean.kind == USP_GESTURE_EVENT_POINTER_DOWN) {
        return handle_pointer_down(gesture, target, &clean, reduced_motion, out_intent);
    }
    if ((gesture->phase != USP_GESTURE_ARMED && gesture->phase != USP_GESTURE_DRAGGING) ||
        clean.pointer_id != gesture->pointer_id) {
        return false;
    }
    if (clean.kind == USP_GESTURE_EVENT_POINTER_MOVE) {
        handle_pointer_move(gesture, target, &clean, reduced_motion);
        return false;
    }
    if (clean.kind == USP_GESTURE_EVENT_POINTER_UP) {
        return handle_pointer_up(gesture, &clean, reduced_motion, out_intent);
    }
    return false;
}

bool usp_gesture_advance(usp_gesture *gesture, const usp_gesture_target *target, double time_sec, bool reduced_motion,
                         usp_gesture_intent *out_intent) {
    clear_intent(out_intent);
    if (gesture == NULL || !isfinite(time_sec)) {
        return false;
    }
    ensure_initialized(gesture);
    double now = time_sec >= gesture->last_time_sec ? time_sec : gesture->last_time_sec;
    step_springs(gesture, now, reduced_motion);

    if (gesture->phase != USP_GESTURE_IDLE) {
        usp_gesture_cancel_reason reason = check_invariants(gesture, target, now);
        if (reason != USP_GESTURE_CANCEL_NONE) {
            return perform_cancel(gesture, target, reason, now, reduced_motion, out_intent);
        }
    }
    if (target != NULL && target_valid(target)) {
        sync_host_state(gesture, target, now);
    }
    if (gesture->phase == USP_GESTURE_COASTING) {
        double elapsed = now - gesture->coast_start_time_sec;
        if (reduced_motion || elapsed >= gesture->coast_duration_sec) {
            double final_scrub = 0.0;
            double final_vel = 0.0;
            double sample_t =
                reduced_motion ? clamp_d(elapsed, 0.0, gesture->coast_duration_sec) : gesture->coast_duration_sec;
            eval_coast_angles(gesture, sample_t, &final_scrub, &final_vel);
            bool detent_active = false;
            double detent_val = 0.0;
            double raw_val = gesture->anchor_value + value_from_angle_delta(&gesture->config, final_scrub);
            double final_val = apply_detent(&gesture->config, raw_val, gesture->active_min_value,
                                            gesture->active_max_value, &detent_active, &detent_val);
            return emit_commit(gesture, final_val, now, reduced_motion, out_intent);
        }
    }
    return false;
}

bool usp_gesture_cancel(usp_gesture *gesture, double time_sec, bool reduced_motion, usp_gesture_intent *out_intent) {
    clear_intent(out_intent);
    if (gesture == NULL) {
        return false;
    }
    ensure_initialized(gesture);
    double now = isfinite(time_sec) && time_sec >= gesture->last_time_sec ? time_sec : gesture->last_time_sec;
    step_springs(gesture, now, reduced_motion);
    return perform_cancel(gesture, NULL, USP_GESTURE_CANCEL_EXPLICIT, now, reduced_motion, out_intent);
}

bool usp_gesture_nudge(usp_gesture *gesture, const usp_gesture_target *target, usp_gesture_nudge_mode mode,
                       double amount, uint32_t modifiers, double time_sec, bool reduced_motion,
                       usp_gesture_intent *out_intent) {
    clear_intent(out_intent);
    if (gesture == NULL || !target_valid(target) || !target->enabled || !target->has_ownership || !target->can_scrub ||
        !isfinite(amount) || amount == 0.0 || !isfinite(time_sec)) {
        return false;
    }
    ensure_initialized(gesture);
    double now = time_sec >= gesture->last_time_sec ? time_sec : gesture->last_time_sec;
    step_springs(gesture, now, reduced_motion);

    if (gesture->phase == USP_GESTURE_ARMED || gesture->phase == USP_GESTURE_DRAGGING) {
        return false;
    }

    double base_val = clamp_d(target->host_value, target->min_value, target->max_value);
    if (gesture->phase == USP_GESTURE_COASTING) {
        if (check_invariants(gesture, target, now) == USP_GESTURE_CANCEL_NONE) {
            usp_gesture_sample s = usp_gesture_sample_at(gesture, now, reduced_motion);
            base_val = s.preview_value;
        }
        gesture->phase = USP_GESTURE_IDLE;
        gesture->caught_coast = false;
        gesture->raw_angle_rad = 0.0;
        gesture->scrub_angle_rad = 0.0;
        history_clear(gesture);
        usp_spring_set_target(&gesture->lift_spring, 0.0, reduced_motion);
        usp_spring_set_target(&gesture->press_spring, 0.0, reduced_motion);
    }

    double unit_step = 1.0;
    switch (mode) {
    case USP_GESTURE_NUDGE_STEP:
        unit_step = gesture->config.key_step_units;
        break;
    case USP_GESTURE_NUDGE_COARSE:
        unit_step = gesture->config.key_coarse_step_units;
        break;
    case USP_GESTURE_NUDGE_UNITS:
        unit_step = 1.0;
        break;
    }
    double scale = (modifiers & USP_GESTURE_MOD_SHIFT) != 0 ? gesture->config.shift_gear_scale : 1.0;
    double next_val = clamp_d(base_val + amount * unit_step * scale, target->min_value, target->max_value);
    double actual_delta = next_val - base_val;

    sync_host_state(gesture, target, now);
    gesture->last_host_value = next_val;
    gesture->last_host_time_sec = now;

    if (reduced_motion) {
        usp_spring_reset(&gesture->angle_offset_spring, 0.0);
    } else {
        double angle_delta = angle_from_value_delta(&gesture->config, actual_delta);
        gesture->angle_offset_spring.value =
            clamp_d(gesture->angle_offset_spring.value - angle_delta, -USP_TAU, USP_TAU);
        gesture->angle_offset_spring.target = 0.0;
        gesture->angle_offset_spring.settled = false;
    }

    write_intent(out_intent, (usp_gesture_intent){
                                 .kind = USP_GESTURE_INTENT_COMMIT,
                                 .target_id = target->id,
                                 .target_epoch = target->epoch,
                                 .value = next_val,
                                 .delta = actual_delta,
                                 .normalized = normalize_value(next_val, target->min_value, target->max_value),
                             });
    return true;
}

bool usp_gesture_activate(usp_gesture *gesture, const usp_gesture_target *target, double time_sec, bool reduced_motion,
                          usp_gesture_intent *out_intent) {
    clear_intent(out_intent);
    if (gesture == NULL || !target_valid(target) || !target->enabled || !target->has_ownership || !isfinite(time_sec)) {
        return false;
    }
    ensure_initialized(gesture);
    double now = time_sec >= gesture->last_time_sec ? time_sec : gesture->last_time_sec;
    step_springs(gesture, now, reduced_motion);
    if (gesture->phase == USP_GESTURE_ARMED || gesture->phase == USP_GESTURE_DRAGGING) {
        return false;
    }
    if (gesture->phase == USP_GESTURE_COASTING) {
        gesture->phase = USP_GESTURE_IDLE;
        gesture->caught_coast = false;
        history_clear(gesture);
        usp_spring_set_target(&gesture->lift_spring, 0.0, reduced_motion);
        usp_spring_set_target(&gesture->press_spring, 0.0, reduced_motion);
    }
    sync_host_state(gesture, target, now);
    write_intent(out_intent, (usp_gesture_intent){
                                 .kind = USP_GESTURE_INTENT_ACTIVATE,
                                 .target_id = target->id,
                                 .target_epoch = target->epoch,
                             });
    return true;
}

static void fill_idle_sample(const usp_gesture *g, double dt, bool reduced_motion, usp_gesture_sample *out) {
    double extrap = fmin(dt, USP_MAX_IDLE_EXTRAP_SEC);
    double host_v = g->has_host_state
                        ? clamp_d(g->last_host_value + g->last_host_rate * extrap, g->last_min_value, g->last_max_value)
                        : 0.0;
    double base_angle = g->has_host_state ? angle_from_value(&g->config, g->last_min_value, host_v) : 0.0;
    usp_spring_sample off = usp_spring_eval(&g->angle_offset_spring, &g->config.angle_spring, dt, reduced_motion);
    double host_vel = g->has_host_state ? angle_from_value_delta(&g->config, g->last_host_rate) : 0.0;
    out->preview_value = host_v;
    out->normalized_value = g->has_host_state ? normalize_value(host_v, g->last_min_value, g->last_max_value) : 0.0;
    out->visual_angle_rad = base_angle + off.value;
    out->angular_velocity_rad_s = host_vel + off.velocity;
}

static void fill_armed_sample(const usp_gesture *g, double dt, usp_gesture_sample *out) {
    out->active = true;
    out->raw_angle_rad = g->raw_angle_rad;
    out->scrub_angle_rad = g->scrub_angle_rad;
    if (g->caught_coast) {
        out->previewing = true;
        out->preview_value = g->anchor_value;
        out->normalized_value = normalize_value(g->anchor_value, g->active_min_value, g->active_max_value);
        out->visual_angle_rad = angle_from_value(&g->config, g->active_min_value, g->anchor_value);
        out->angular_velocity_rad_s = 0.0;
        return;
    }
    double extrap = fmin(dt, USP_MAX_IDLE_EXTRAP_SEC);
    double host_v = clamp_d(g->last_host_value + g->last_host_rate * extrap, g->active_min_value, g->active_max_value);
    out->preview_value = g->anchor_value;
    out->normalized_value = normalize_value(host_v, g->active_min_value, g->active_max_value);
    out->visual_angle_rad = angle_from_value(&g->config, g->active_min_value, host_v);
    out->angular_velocity_rad_s = angle_from_value_delta(&g->config, g->last_host_rate);
}

static void fill_preview_sample(const usp_gesture *g, double scrub_angle, double raw_angle, double vel, bool coasting,
                                usp_gesture_sample *out) {
    double raw_val = g->anchor_value + value_from_angle_delta(&g->config, scrub_angle);
    double pv = apply_detent(&g->config, raw_val, g->active_min_value, g->active_max_value, &out->detent_active,
                             &out->detent_value);
    out->active = true;
    out->previewing = true;
    out->coasting = coasting;
    out->preview_value = pv;
    out->normalized_value = normalize_value(pv, g->active_min_value, g->active_max_value);
    out->raw_angle_rad = raw_angle;
    out->scrub_angle_rad = scrub_angle;
    out->visual_angle_rad = angle_from_value(&g->config, g->active_min_value, pv);
    out->angular_velocity_rad_s = vel;
}

usp_gesture_sample usp_gesture_sample_at(const usp_gesture *gesture, double sample_time_sec, bool reduced_motion) {
    if (gesture == NULL || !gesture->initialized) {
        return (usp_gesture_sample){.gear_scale = 1.0};
    }
    double now = isfinite(sample_time_sec) && sample_time_sec >= gesture->last_time_sec ? sample_time_sec
                                                                                        : gesture->last_time_sec;
    double dt = now - gesture->last_time_sec;
    usp_spring_sample lift = usp_spring_eval(&gesture->lift_spring, &gesture->config.lift_spring, dt, reduced_motion);
    usp_spring_sample press = usp_spring_eval(&gesture->press_spring, &gesture->config.lift_spring, dt, reduced_motion);

    usp_gesture_sample out = {
        .phase = gesture->phase,
        .lift = clamp_d(lift.value, 0.0, 1.0),
        .press = clamp_d(press.value, 0.0, 1.0),
        .gear_scale = gesture->current_gear_scale > 0.0 ? gesture->current_gear_scale : 1.0,
    };

    switch (gesture->phase) {
    case USP_GESTURE_IDLE:
        fill_idle_sample(gesture, dt, reduced_motion, &out);
        break;
    case USP_GESTURE_ARMED:
        fill_armed_sample(gesture, dt, &out);
        break;
    case USP_GESTURE_DRAGGING:
        fill_preview_sample(gesture, gesture->scrub_angle_rad, gesture->raw_angle_rad, gesture->drag_velocity_rad_s,
                            false, &out);
        break;
    case USP_GESTURE_COASTING: {
        double cur_scrub = 0.0;
        double cur_vel = 0.0;
        eval_coast_angles(gesture, now - gesture->coast_start_time_sec, &cur_scrub, &cur_vel);
        double cur_raw = gesture->raw_angle_rad + (cur_scrub - gesture->coast_start_angle_rad);
        fill_preview_sample(gesture, cur_scrub, cur_raw, cur_vel, true, &out);
        break;
    }
    }
    return out;
}

bool usp_gesture_needs_frame(const usp_gesture *gesture) {
    if (gesture == NULL || !gesture->initialized) {
        return false;
    }
    if (gesture->phase == USP_GESTURE_DRAGGING || gesture->phase == USP_GESTURE_COASTING) {
        return true;
    }
    return !gesture->angle_offset_spring.settled || !gesture->lift_spring.settled || !gesture->press_spring.settled;
}
