#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif
#ifdef __FAST_MATH__
#error "ushpar/quality.c requires IEEE-754 floating point without fast-math"
#endif

#include <ushpar/quality.h>

#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <string.h>

enum {
    QUALITY_MAX_BACKOFF_LEVEL = 5,
    QUALITY_SWITCH_GRACE_FRAMES = 3,
    QUALITY_WAKE_GRACE_FRAMES = 2,
};

static const float tier_scales[] = {
    [USP_QUALITY_HALF] = 0.5f,
    [USP_QUALITY_THREE_QUARTER] = 0.75f,
    [USP_QUALITY_FULL] = 1.0f,
};
static_assert(sizeof tier_scales / sizeof *tier_scales == USP_QUALITY_TIER_COUNT, "tier_scales length");

static const char *const tier_names[] = {
    [USP_QUALITY_HALF] = "half",
    [USP_QUALITY_THREE_QUARTER] = "three_quarter",
    [USP_QUALITY_FULL] = "full",
};
static_assert(sizeof tier_names / sizeof *tier_names == USP_QUALITY_TIER_COUNT, "tier_names length");

static double min_d(double a, double b) {
    return a < b ? a : b;
}

static double max_d(double a, double b) {
    return a > b ? a : b;
}

static double clamp_d(double value, double lo, double hi) {
    return min_d(max_d(value, lo), hi);
}

static uint32_t max_u32(uint32_t a, uint32_t b) {
    return a > b ? a : b;
}

static uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

static usp_quality_tier sanitize_tier(usp_quality_tier tier) {
    if ((int)tier <= (int)USP_QUALITY_HALF) {
        return USP_QUALITY_HALF;
    }
    if ((int)tier >= (int)USP_QUALITY_FULL) {
        return USP_QUALITY_FULL;
    }
    return USP_QUALITY_THREE_QUARTER;
}

static usp_quality_thermal sanitize_thermal(usp_quality_thermal thermal) {
    if ((int)thermal <= (int)USP_QUALITY_THERMAL_NOMINAL) {
        return USP_QUALITY_THERMAL_NOMINAL;
    }
    if ((int)thermal >= (int)USP_QUALITY_THERMAL_CRITICAL) {
        return USP_QUALITY_THERMAL_CRITICAL;
    }
    return thermal;
}

static double sanitize_positive(double value, double fallback, double lo, double hi) {
    if (!isfinite(value) || value <= 0.0) {
        return fallback;
    }
    return clamp_d(value, lo, hi);
}

static double sanitize_nonneg(double value, double fallback, double hi) {
    if (!isfinite(value) || value < 0.0) {
        return fallback;
    }
    return min_d(value, hi);
}

static usp_quality_config sanitize_config(const usp_quality_config *in) {
    usp_quality_config def = usp_quality_config_default();
    if (in == NULL) {
        return def;
    }

    usp_quality_config c = *in;
    c.refresh_hz = sanitize_positive(c.refresh_hz, def.refresh_hz, 15.0, 1000.0);
    c.reduced_playing_hz = sanitize_positive(c.reduced_playing_hz, def.reduced_playing_hz, 1.0, 60.0);
    c.low_power_max_hz =
        (!isfinite(c.low_power_max_hz) || c.low_power_max_hz <= 0.0) ? 0.0 : clamp_d(c.low_power_max_hz, 15.0, 1000.0);
    c.floor = sanitize_tier(c.floor);
    c.ceiling = sanitize_tier(c.ceiling);
    if (c.floor > c.ceiling) {
        c.ceiling = c.floor;
    }
    c.initial_tier = sanitize_tier(c.initial_tier);
    if (c.initial_tier < c.floor) {
        c.initial_tier = c.floor;
    }
    if (c.initial_tier > c.ceiling) {
        c.initial_tier = c.ceiling;
    }
    c.low_power_ceiling = sanitize_tier(c.low_power_ceiling);
    c.thermal_serious_ceiling = sanitize_tier(c.thermal_serious_ceiling);
    c.thermal_critical_ceiling = sanitize_tier(c.thermal_critical_ceiling);
    c.jitter_margin_ms = sanitize_nonneg(c.jitter_margin_ms, def.jitter_margin_ms, 20.0);
    c.gap_overload_ratio = sanitize_positive(c.gap_overload_ratio, def.gap_overload_ratio, 1.05, 2.50);
    c.gpu_drop_ratio = sanitize_positive(c.gpu_drop_ratio, def.gpu_drop_ratio, 0.50, 1.50);
    c.gpu_restore_ratio = sanitize_positive(c.gpu_restore_ratio, def.gpu_restore_ratio, 0.20, 1.00);
    if (c.gpu_restore_ratio > c.gpu_drop_ratio - 0.10) {
        c.gpu_restore_ratio = max_d(0.20, c.gpu_drop_ratio - 0.10);
    }
    c.drop_hold_ms = sanitize_positive(c.drop_hold_ms, def.drop_hold_ms, 50.0, 30000.0);
    c.restore_hold_ms = sanitize_positive(c.restore_hold_ms, def.restore_hold_ms, 100.0, 300000.0);
    c.max_restore_hold_ms =
        sanitize_positive(c.max_restore_hold_ms, def.max_restore_hold_ms, c.restore_hold_ms, 600000.0);
    c.probe_window_ms = sanitize_positive(c.probe_window_ms, def.probe_window_ms, 100.0, 120000.0);
    c.stall_cutoff_ms = sanitize_positive(c.stall_cutoff_ms, def.stall_cutoff_ms, 50.0, 10000.0);
    c.min_overload_frames = c.min_overload_frames == 0 ? def.min_overload_frames : c.min_overload_frames;
    c.min_restore_frames = c.min_restore_frames == 0 ? def.min_restore_frames : c.min_restore_frames;
    return c;
}

static void reset_transients(usp_quality *q) {
    q->overload_ms = 0.0;
    q->recovery_ms = 0.0;
    q->probe_age_ms = 0.0;
    q->stable_at_tier_ms = 0.0;
    q->overload_frames = 0;
    q->recovery_frames = 0;
    q->consecutive_huge_gaps = 0;
    q->gap_ewma_valid = false;
    q->work_ewma_valid = false;
    q->in_probe = false;
}

static double effective_target_hz(const usp_quality *q, bool low_power) {
    double hz = q->current_hz;
    if (low_power && q->config.low_power_max_hz > 0.0 && q->config.low_power_max_hz < hz) {
        hz = q->config.low_power_max_hz;
    }
    return hz;
}

static void update_budget(usp_quality *q, double new_hz, bool low_power) {
    double prev_effective = effective_target_hz(q, q->last_low_power);
    q->current_hz = new_hz;
    double next_effective = effective_target_hz(q, low_power);
    q->frame_budget_ms = 1000.0 / next_effective;

    if (prev_effective > 0.0 && fabs(next_effective - prev_effective) / prev_effective > 0.05) {
        reset_transients(q);
        for (size_t i = 0; i < USP_QUALITY_TIER_COUNT; i++) {
            q->backoff_level[i] = 0;
        }
        q->grace_frames = max_u32(q->grace_frames, q->config.discontinuity_grace_frames);
    }
}

static usp_quality_tier thermal_ceiling_for(const usp_quality_config *c, usp_quality_thermal thermal) {
    switch (thermal) {
    case USP_QUALITY_THERMAL_NOMINAL:
    case USP_QUALITY_THERMAL_FAIR:
        return USP_QUALITY_FULL;
    case USP_QUALITY_THERMAL_SERIOUS:
        return c->thermal_serious_ceiling;
    case USP_QUALITY_THERMAL_CRITICAL:
        return c->thermal_critical_ceiling;
    }
    return USP_QUALITY_FULL;
}

static void apply_bounds(usp_quality *q, usp_quality_thermal thermal, bool low_power) {
    usp_quality_tier ceil_tier = q->config.ceiling;
    usp_quality_reason cap_reason = USP_QUALITY_REASON_POLICY;

    usp_quality_tier t_cap = thermal_ceiling_for(&q->config, thermal);
    if (t_cap < ceil_tier) {
        ceil_tier = t_cap;
        cap_reason = USP_QUALITY_REASON_THERMAL;
    }
    if (low_power && q->config.low_power_ceiling < ceil_tier) {
        ceil_tier = q->config.low_power_ceiling;
        cap_reason = USP_QUALITY_REASON_LOW_POWER;
    }
    if (ceil_tier < q->config.floor) {
        ceil_tier = q->config.floor;
    }

    q->effective_floor = q->config.floor;
    q->effective_ceiling = ceil_tier;

    if (q->forced_enabled) {
        q->tier = q->forced_tier;
        q->reason = USP_QUALITY_REASON_FORCED;
        return;
    }
    if (q->tier > q->effective_ceiling) {
        q->tier = q->effective_ceiling;
        q->reason = cap_reason;
        reset_transients(q);
    } else if (q->tier < q->effective_floor) {
        q->tier = q->effective_floor;
        q->reason = USP_QUALITY_REASON_POLICY;
        reset_transients(q);
    }
}

static double restore_hold_for_tier(const usp_quality *q, usp_quality_tier target) {
    uint32_t level = q->backoff_level[target];
    if (level > QUALITY_MAX_BACKOFF_LEVEL) {
        level = QUALITY_MAX_BACKOFF_LEVEL;
    }
    double mult = (double)(UINT32_C(1) << level);
    return min_d(q->config.restore_hold_ms * mult, q->config.max_restore_hold_ms);
}

static void step_down(usp_quality *q) {
    usp_quality_tier failed = q->tier;
    q->tier = (usp_quality_tier)((int)q->tier - 1);
    if ((q->in_probe && q->probe_tier == failed) ||
        (q->probe_tier == failed && q->stable_at_tier_ms < q->config.probe_window_ms * 2.0)) {
        if (q->backoff_level[failed] < QUALITY_MAX_BACKOFF_LEVEL) {
            q->backoff_level[failed]++;
        }
    }
    q->reason = USP_QUALITY_REASON_OVERLOAD;
    q->stats.drops++;
    reset_transients(q);
    q->grace_frames = min_u32(QUALITY_SWITCH_GRACE_FRAMES, max_u32(1, q->config.discontinuity_grace_frames));
}

static void step_up(usp_quality *q, usp_quality_tier next_tier) {
    q->tier = next_tier;
    q->reason = USP_QUALITY_REASON_RECOVERED;
    q->stats.restores++;
    reset_transients(q);
    q->in_probe = true;
    q->probe_tier = next_tier;
    q->grace_frames = min_u32(QUALITY_SWITCH_GRACE_FRAMES, max_u32(1, q->config.discontinuity_grace_frames));
}

static void classify_sample(const usp_quality *q, const usp_quality_sample *sample, double cadence_budget, bool has_gap,
                            double gap_ms, bool has_work, bool *overloaded, bool *clean) {
    double budget = q->frame_budget_ms;
    double jitter = q->config.jitter_margin_ms;
    double gap_over = max_d(cadence_budget * q->config.gap_overload_ratio, cadence_budget + jitter);
    double gap_ok_lim = max_d(cadence_budget * 1.10, cadence_budget + 0.75 * jitter);
    double sub_over = max_d(budget * q->config.gap_overload_ratio, budget + jitter);
    double sub_ok_lim = max_d(budget * 1.10, budget + 0.75 * jitter);

    *overloaded = false;
    *clean = false;

    switch (sample->timing) {
    case USP_QUALITY_TIMING_UNKNOWN:
        return;
    case USP_QUALITY_TIMING_CADENCE:
        *overloaded = has_gap && q->gap_ewma_ms > gap_over;
        *clean = has_gap && q->gap_ewma_ms <= gap_ok_lim && gap_ms <= gap_over;
        return;
    case USP_QUALITY_TIMING_SUBMIT: {
        bool gap_bad = has_gap && q->gap_ewma_ms > gap_over;
        bool work_bad = has_work && q->work_ewma_ms > sub_over;
        bool gap_good = has_gap && q->gap_ewma_ms <= gap_ok_lim && gap_ms <= gap_over;
        bool work_good = !has_work || (q->work_ewma_ms <= sub_ok_lim && sample->work_ms <= sub_over);
        *overloaded = gap_bad || work_bad;
        *clean = gap_good && work_good;
        return;
    }
    case USP_QUALITY_TIMING_GPU: {
        bool gap_bad = has_gap && q->gap_ewma_ms > gap_over;
        bool work_bad = has_work && q->work_ewma_ms > budget * q->config.gpu_drop_ratio;
        double restore_ratio =
            (q->tier == USP_QUALITY_HALF) ? (q->config.gpu_restore_ratio * 0.90) : q->config.gpu_restore_ratio;
        bool gap_good = !has_gap || (q->gap_ewma_ms <= gap_ok_lim && gap_ms <= gap_over);
        bool work_good = has_work && q->work_ewma_ms <= budget * restore_ratio &&
                         sample->work_ms <= budget * q->config.gpu_drop_ratio;
        *overloaded = gap_bad || work_bad;
        *clean = gap_good && work_good;
        return;
    }
    }
}

static void advance_adaptation(usp_quality *q, double dt_ms, bool overloaded, bool clean) {
    if (overloaded) {
        q->overload_ms += dt_ms;
        q->overload_frames++;
        q->recovery_ms = 0.0;
        q->recovery_frames = 0;
        q->stable_at_tier_ms = 0.0;

        double needed_ms = q->in_probe ? (q->config.drop_hold_ms * 0.75) : q->config.drop_hold_ms;
        uint32_t needed_frames =
            q->in_probe ? max_u32(4, q->config.min_overload_frames / 2) : q->config.min_overload_frames;
        if (q->overload_ms >= needed_ms && q->overload_frames >= needed_frames) {
            if (q->tier > q->effective_floor) {
                step_down(q);
            } else {
                q->overload_ms = needed_ms;
            }
        }
        return;
    }

    q->overload_ms = max_d(0.0, q->overload_ms - dt_ms * 1.5);
    if (q->overload_ms <= 0.0) {
        q->overload_frames = 0;
    }
    q->stable_at_tier_ms += dt_ms;

    if (q->in_probe) {
        q->probe_age_ms += dt_ms;
        if (q->probe_age_ms >= q->config.probe_window_ms) {
            q->in_probe = false;
            if (q->reason == USP_QUALITY_REASON_RECOVERED) {
                q->reason = USP_QUALITY_REASON_NOMINAL;
            }
        }
    }
    if (!q->in_probe && q->stable_at_tier_ms >= q->config.restore_hold_ms * 2.0) {
        q->backoff_level[q->tier] = 0;
    }

    bool promo_allowed =
        q->tier < q->effective_ceiling && q->last_thermal != USP_QUALITY_THERMAL_FAIR && q->overload_ms <= 0.0;
    if (promo_allowed && clean) {
        q->recovery_ms += dt_ms;
        q->recovery_frames++;
        usp_quality_tier next_tier = (usp_quality_tier)((int)q->tier + 1);
        if (q->recovery_ms >= restore_hold_for_tier(q, next_tier) &&
            q->recovery_frames >= q->config.min_restore_frames) {
            step_up(q, next_tier);
        }
    } else {
        q->recovery_ms = max_d(0.0, q->recovery_ms - dt_ms);
        if (q->recovery_ms <= 0.0) {
            q->recovery_frames = 0;
        }
    }
}

static void plan_pacing(usp_quality *q, double now_ms, const usp_quality_scene *s, bool *render, bool *ambient,
                        bool *wait_for_event, double *wait_ms) {
    double reduced_interval = 1000.0 / q->config.reduced_playing_hz;
    bool valid_now = isfinite(now_ms);
    *render = false;
    *ambient = false;
    *wait_for_event = false;
    *wait_ms = 0.0;

    if (s->hidden) {
        *wait_for_event = true;
        q->was_paused_or_hidden = true;
        return;
    }
    if (s->reduced_motion) {
        if (s->dirty || !q->has_rendered_once) {
            *render = true;
            *wait_for_event = !s->playing;
            *wait_ms = s->playing ? reduced_interval : 0.0;
        } else if (s->playing) {
            double elapsed = (valid_now && q->has_last_plan_ms) ? (now_ms - q->last_plan_ms) : reduced_interval;
            if (elapsed < 0.0 || elapsed + 0.25 >= reduced_interval) {
                *render = true;
                *wait_ms = reduced_interval;
            } else {
                *wait_ms = reduced_interval - elapsed;
            }
        } else {
            *wait_for_event = true;
            q->was_paused_or_hidden = true;
        }
        return;
    }

    *ambient = s->ambient;
    if (s->dirty || s->ambient || s->playing || !q->has_rendered_once) {
        *render = true;
        *wait_for_event = !s->ambient && !s->playing;
    } else {
        *wait_for_event = true;
        q->was_paused_or_hidden = true;
    }
}

static bool extract_gap_ms(usp_quality *q, const usp_quality_sample *sample, double *out_gap) {
    bool has_gap = false;
    double gap = 0.0;
    if (isfinite(sample->frame_gap_ms) && sample->frame_gap_ms > 0.0) {
        gap = sample->frame_gap_ms;
        has_gap = true;
    } else if (q->has_last_sample_ms && isfinite(sample->timestamp_ms) && sample->timestamp_ms > q->last_sample_ms) {
        gap = sample->timestamp_ms - q->last_sample_ms;
        has_gap = true;
    }
    if (isfinite(sample->timestamp_ms)) {
        q->last_sample_ms = sample->timestamp_ms;
        q->has_last_sample_ms = true;
    }
    *out_gap = gap;
    return has_gap;
}

float usp_quality_scale(usp_quality_tier tier) {
    return tier_scales[sanitize_tier(tier)];
}

const char *usp_quality_tier_name(usp_quality_tier tier) {
    return tier_names[sanitize_tier(tier)];
}

usp_quality_config usp_quality_config_default(void) {
    usp_quality_config cfg = {
        .refresh_hz = 60.0,
        .reduced_playing_hz = 15.0,
        .low_power_max_hz = 0.0,
        .initial_tier = USP_QUALITY_FULL,
        .floor = USP_QUALITY_HALF,
        .ceiling = USP_QUALITY_FULL,
        .low_power_ceiling = USP_QUALITY_THREE_QUARTER,
        .thermal_serious_ceiling = USP_QUALITY_THREE_QUARTER,
        .thermal_critical_ceiling = USP_QUALITY_HALF,
        .jitter_margin_ms = 1.25,
        .gap_overload_ratio = 1.18,
        .gpu_drop_ratio = 0.90,
        .gpu_restore_ratio = 0.55,
        .drop_hold_ms = 600.0,
        .restore_hold_ms = 5000.0,
        .max_restore_hold_ms = 60000.0,
        .probe_window_ms = 4000.0,
        .stall_cutoff_ms = 200.0,
        .warmup_frames = 8,
        .discontinuity_grace_frames = 4,
        .min_overload_frames = 8,
        .min_restore_frames = 30,
    };
    return cfg;
}

void usp_quality_init(usp_quality *q, const usp_quality_config *config) {
    if (q == NULL) {
        return;
    }
    usp_quality_config cfg = sanitize_config(config);
    memset(q, 0, sizeof *q);
    q->config = cfg;
    q->current_hz = cfg.refresh_hz;
    q->frame_budget_ms = 1000.0 / cfg.refresh_hz;
    q->intentional_interval_ms = q->frame_budget_ms;
    q->tier = cfg.initial_tier;
    q->effective_floor = cfg.floor;
    q->effective_ceiling = cfg.ceiling;
    q->forced_tier = cfg.initial_tier;
    q->probe_tier = USP_QUALITY_HALF;
    q->reason = USP_QUALITY_REASON_NOMINAL;
    q->last_thermal = USP_QUALITY_THERMAL_NOMINAL;
    q->warmup_remaining = cfg.warmup_frames;
}

void usp_quality_reset(usp_quality *q) {
    if (q == NULL) {
        return;
    }
    usp_quality_config cfg = q->config;
    usp_quality_init(q, &cfg);
}

void usp_quality_set_refresh_hz(usp_quality *q, double refresh_hz) {
    if (q == NULL || !isfinite(refresh_hz) || refresh_hz <= 0.0) {
        return;
    }
    update_budget(q, clamp_d(refresh_hz, 15.0, 1000.0), q->last_low_power);
}

void usp_quality_set_bounds(usp_quality *q, usp_quality_tier floor, usp_quality_tier ceiling) {
    if (q == NULL) {
        return;
    }
    floor = sanitize_tier(floor);
    ceiling = sanitize_tier(ceiling);
    if (floor > ceiling) {
        ceiling = floor;
    }
    q->config.floor = floor;
    q->config.ceiling = ceiling;
    apply_bounds(q, q->last_thermal, q->last_low_power);
}

void usp_quality_set_forced(usp_quality *q, bool enabled, usp_quality_tier tier) {
    if (q == NULL) {
        return;
    }
    if (enabled) {
        q->forced_enabled = true;
        q->forced_tier = sanitize_tier(tier);
        q->tier = q->forced_tier;
        q->reason = USP_QUALITY_REASON_FORCED;
        return;
    }
    if (q->forced_enabled) {
        q->forced_enabled = false;
        q->reason = USP_QUALITY_REASON_NOMINAL;
        reset_transients(q);
        q->grace_frames = max_u32(q->grace_frames, q->config.discontinuity_grace_frames);
        apply_bounds(q, q->last_thermal, q->last_low_power);
    }
}

void usp_quality_note_discontinuity(usp_quality *q) {
    if (q == NULL) {
        return;
    }
    q->overload_ms = 0.0;
    q->overload_frames = 0;
    q->consecutive_huge_gaps = 0;
    q->gap_ewma_valid = false;
    q->work_ewma_valid = false;
    q->grace_frames = max_u32(q->grace_frames, q->config.discontinuity_grace_frames);
}

usp_quality_decision usp_quality_plan(usp_quality *q, double now_ms, const usp_quality_scene *scene) {
    if (q == NULL) {
        usp_quality_decision fallback = {
            .tier = USP_QUALITY_FULL,
            .effective_floor = USP_QUALITY_HALF,
            .effective_ceiling = USP_QUALITY_FULL,
            .reason = USP_QUALITY_REASON_NOMINAL,
            .optical_scale = 1.0f,
            .render = true,
            .ambient = false,
            .wait_for_event = false,
            .frame_budget_ms = 1000.0 / 60.0,
            .wait_ms = 0.0,
        };
        return fallback;
    }

    usp_quality_scene s = {
        .hidden = false,
        .reduced_motion = false,
        .playing = true,
        .ambient = true,
        .dirty = false,
        .low_power = false,
        .thermal = USP_QUALITY_THERMAL_NOMINAL,
        .refresh_hz = 0.0,
    };
    if (scene != NULL) {
        s = *scene;
        s.thermal = sanitize_thermal(s.thermal);
    }

    double next_hz =
        (isfinite(s.refresh_hz) && s.refresh_hz > 0.0) ? clamp_d(s.refresh_hz, 15.0, 1000.0) : q->current_hz;
    update_budget(q, next_hz, s.low_power);
    q->last_thermal = s.thermal;
    q->last_low_power = s.low_power;
    apply_bounds(q, s.thermal, s.low_power);

    bool render = false;
    bool ambient = false;
    bool wait_for_event = false;
    double wait_ms = 0.0;
    plan_pacing(q, now_ms, &s, &render, &ambient, &wait_for_event, &wait_ms);

    q->stats.frames_planned++;
    if (render) {
        q->stats.frames_rendered++;
        if (q->was_paused_or_hidden || (q->last_reduced && !s.reduced_motion)) {
            q->was_paused_or_hidden = false;
            q->expect_idle_gap = true;
            q->grace_frames = max_u32(q->grace_frames, QUALITY_WAKE_GRACE_FRAMES);
        }
        /* Event-driven single redraws sleep indefinitely before the next frame. */
        if (wait_for_event) {
            q->was_paused_or_hidden = true;
        }
        q->last_reduced = s.reduced_motion;
        q->intentional_interval_ms =
            (s.reduced_motion && s.playing) ? (1000.0 / q->config.reduced_playing_hz) : q->frame_budget_ms;
        if (isfinite(now_ms)) {
            q->last_plan_ms = now_ms;
            q->has_last_plan_ms = true;
        }
        q->has_rendered_once = true;
    } else {
        q->stats.frames_skipped++;
    }

    usp_quality_decision out = {
        .tier = q->tier,
        .effective_floor = q->effective_floor,
        .effective_ceiling = q->effective_ceiling,
        .reason = q->reason,
        .optical_scale = usp_quality_scale(q->tier),
        .render = render,
        .ambient = ambient,
        .wait_for_event = wait_for_event,
        .frame_budget_ms = q->frame_budget_ms,
        .wait_ms = wait_ms,
    };
    return out;
}

void usp_quality_record(usp_quality *q, const usp_quality_sample *sample) {
    if (q == NULL || sample == NULL) {
        return;
    }
    q->stats.samples_recorded++;

    double gap_ms = 0.0;
    bool has_gap = extract_gap_ms(q, sample, &gap_ms);

    if ((int)sample->timing <= (int)USP_QUALITY_TIMING_UNKNOWN ||
        (int)sample->timing >= (int)USP_QUALITY_TIMING_COUNT || q->forced_enabled) {
        q->expect_idle_gap = false;
        q->stats.samples_ignored++;
        return;
    }
    if ((sample->flags & USP_QUALITY_SAMPLE_DISCONTINUITY) != 0) {
        usp_quality_note_discontinuity(q);
        q->expect_idle_gap = false;
        q->stats.samples_ignored++;
        return;
    }
    if ((sample->flags & USP_QUALITY_SAMPLE_STALL) != 0) {
        q->consecutive_huge_gaps = 0;
        q->expect_idle_gap = false;
        q->stats.samples_ignored++;
        return;
    }

    bool idle_gap = ((sample->flags & USP_QUALITY_SAMPLE_IDLE) != 0) || q->expect_idle_gap;
    q->expect_idle_gap = false;
    if (idle_gap) {
        has_gap = false;
        q->consecutive_huge_gaps = 0;
        if (sample->timing != USP_QUALITY_TIMING_GPU) {
            q->stats.samples_ignored++;
            return;
        }
    }
    if (q->warmup_remaining > 0 || q->grace_frames > 0) {
        if (q->warmup_remaining > 0) {
            q->warmup_remaining--;
        } else {
            q->grace_frames--;
        }
        q->consecutive_huge_gaps = 0;
        q->stats.samples_ignored++;
        return;
    }

    double cadence_budget = (q->last_reduced && q->intentional_interval_ms > q->frame_budget_ms * 1.05)
                                ? q->intentional_interval_ms
                                : q->frame_budget_ms;
    double stall_cutoff = max_d(q->config.stall_cutoff_ms, 4.5 * cadence_budget);
    if (has_gap && gap_ms > stall_cutoff) {
        q->consecutive_huge_gaps++;
        if (q->consecutive_huge_gaps <= 2) {
            has_gap = false;
            if (sample->timing != USP_QUALITY_TIMING_GPU) {
                q->stats.samples_ignored++;
                return;
            }
        }
    } else if (has_gap) {
        q->consecutive_huge_gaps = 0;
    }

    bool has_work = (sample->timing == USP_QUALITY_TIMING_GPU || sample->timing == USP_QUALITY_TIMING_SUBMIT) &&
                    isfinite(sample->work_ms) && sample->work_ms >= 0.0;
    if (!has_gap && !has_work) {
        q->stats.samples_ignored++;
        return;
    }

    double dt_ms = has_gap ? clamp_d(gap_ms, 0.25 * cadence_budget, 2.0 * cadence_budget) : cadence_budget;
    if (has_gap) {
        double clamped_gap = clamp_d(gap_ms, 0.5 * cadence_budget, 2.5 * cadence_budget);
        q->gap_ewma_ms = q->gap_ewma_valid ? (0.80 * q->gap_ewma_ms + 0.20 * clamped_gap) : clamped_gap;
        q->gap_ewma_valid = true;
        q->stats.smoothed_gap_ms = q->gap_ewma_ms;
    }
    if (has_work) {
        double clamped_work = clamp_d(sample->work_ms, 0.0, 2.5 * q->frame_budget_ms);
        q->work_ewma_ms = q->work_ewma_valid ? (0.75 * q->work_ewma_ms + 0.25 * clamped_work) : clamped_work;
        q->work_ewma_valid = true;
        q->stats.smoothed_work_ms = q->work_ewma_ms;
    }

    bool overloaded = false;
    bool clean = false;
    classify_sample(q, sample, cadence_budget, has_gap, gap_ms, has_work, &overloaded, &clean);
    advance_adaptation(q, dt_ms, overloaded, clean);
}

usp_quality_tier usp_quality_current_tier(const usp_quality *q) {
    if (q == NULL) {
        return USP_QUALITY_FULL;
    }
    return q->tier;
}

usp_quality_stats usp_quality_snapshot(const usp_quality *q) {
    if (q == NULL) {
        usp_quality_stats empty = {0};
        return empty;
    }
    usp_quality_stats out = q->stats;
    if (q->tier < USP_QUALITY_FULL) {
        out.next_backoff_level = q->backoff_level[(int)q->tier + 1];
    } else {
        out.next_backoff_level = 0;
    }
    return out;
}
