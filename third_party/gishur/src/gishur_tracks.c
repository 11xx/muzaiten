#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

#ifdef __FAST_MATH__
#error "gishur requires IEEE-754 floating-point arithmetic; disable -ffast-math"
#endif

#include "src/gishur_private.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static bool tracks_f32_is_finite(float v) {
    return (v - v) == 0.0f;
}

static bool tracks_f64_is_finite(double v) {
    return (v - v) == 0.0;
}

static float track_weight_of(const gishur_track_spec *spec) {
    return (spec->weight > 0.0f) ? spec->weight : 1.0f;
}

static bool validate_track_specs(const gishur_track_spec *tracks, uint32_t track_count) {
    if (track_count > 0U && tracks == NULL) {
        return false;
    }
    for (uint32_t i = 0U; i < track_count; i++) {
        const gishur_track_spec *t = &tracks[i];
        if (!tracks_f32_is_finite(t->min_size) || !tracks_f32_is_finite(t->preferred_size) ||
            !tracks_f32_is_finite(t->max_size) || !tracks_f32_is_finite(t->weight)) {
            return false;
        }
        if (t->min_size < 0.0f || t->preferred_size < 0.0f || t->max_size < 0.0f || t->weight < 0.0f) {
            return false;
        }
    }
    return true;
}

gishur_status gishur_tracks_solve_weighted(const gishur_track_spec *tracks, uint32_t track_count, float available_size,
                                           float gap, float *out_sizes) {
    if (!validate_track_specs(tracks, track_count) || (track_count > 0U && out_sizes == NULL)) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (!tracks_f32_is_finite(available_size) || available_size < 0.0f || !tracks_f32_is_finite(gap) || gap < 0.0f) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (track_count == 0U) {
        return GISHUR_OK;
    }

    uint32_t visible_count = 0U;
    for (uint32_t i = 0U; i < track_count; i++) {
        if ((tracks[i].flags & GISHUR_TRACK_VISIBLE) == 0U) {
            out_sizes[i] = 0.0f;
        } else if (tracks[i].kind == GISHUR_TRACK_FIXED) {
            out_sizes[i] = tracks[i].preferred_size;
            visible_count++;
        } else {
            /* Negative sentinel marks unlocked tracks without extra workspace. */
            out_sizes[i] = -1.0f;
            visible_count++;
        }
    }

    float total_gaps = (visible_count > 1U) ? (gap * (float)(visible_count - 1U)) : 0.0f;
    float budget = (available_size > total_gaps) ? (available_size - total_gaps) : 0.0f;

    for (uint32_t iter = 0U; iter <= track_count; iter++) {
        float used_locked = 0.0f;
        float total_weight = 0.0f;
        uint32_t active = 0U;
        for (uint32_t i = 0U; i < track_count; i++) {
            if (out_sizes[i] >= 0.0f) {
                used_locked += out_sizes[i];
            } else {
                total_weight += track_weight_of(&tracks[i]);
                active++;
            }
        }
        if (active == 0U) {
            break;
        }
        float rem = budget - used_locked;
        if (rem <= 0.0f || total_weight <= 0.0f) {
            for (uint32_t i = 0U; i < track_count; i++) {
                if (out_sizes[i] < 0.0f) {
                    out_sizes[i] = tracks[i].min_size;
                }
            }
            break;
        }
        bool saturated = false;
        for (uint32_t i = 0U; i < track_count; i++) {
            if (out_sizes[i] >= 0.0f) {
                continue;
            }
            float share = rem * (track_weight_of(&tracks[i]) / total_weight);
            float lo = tracks[i].min_size;
            float hi = tracks[i].max_size;
            if (share < lo) {
                out_sizes[i] = lo;
                saturated = true;
            } else if (hi > 0.0f && share > hi) {
                out_sizes[i] = hi;
                saturated = true;
            }
        }
        if (!saturated) {
            for (uint32_t i = 0U; i < track_count; i++) {
                if (out_sizes[i] < 0.0f) {
                    out_sizes[i] = rem * (track_weight_of(&tracks[i]) / total_weight);
                }
            }
            break;
        }
    }
    return GISHUR_OK;
}

typedef struct responsive_totals {
    int64_t base_total;
    int64_t min_total;
    int64_t absorber_shrink;
    uint32_t absorber;
    uint32_t last_visible;
    bool all_keep;
} responsive_totals;

static void responsive_measure(const gishur_track_spec *tracks, const bool *shown, uint32_t count,
                               responsive_totals *out) {
    responsive_totals t = {
        .base_total = 0,
        .min_total = 0,
        .absorber_shrink = 0,
        .absorber = UINT32_MAX,
        .last_visible = UINT32_MAX,
        .all_keep = true,
    };
    for (uint32_t i = 0U; i < count; i++) {
        if (!shown[i]) {
            continue;
        }
        int32_t pref = (int32_t)tracks[i].preferred_size;
        int32_t min_w = (int32_t)tracks[i].min_size;
        t.base_total += (int64_t)pref;
        t.min_total += (int64_t)min_w;
        if ((tracks[i].flags & GISHUR_TRACK_ABSORBER) != 0U) {
            t.absorber_shrink += (int64_t)(pref - min_w);
            if (t.absorber == UINT32_MAX) {
                t.absorber = i;
            }
        }
        if (tracks[i].priority != GISHUR_TRACK_KEEP) {
            t.all_keep = false;
        }
        t.last_visible = i;
    }
    *out = t;
}

static uint32_t responsive_next_drop(const gishur_track_spec *tracks, const bool *shown, uint32_t count) {
    uint32_t best = UINT32_MAX;
    uint32_t best_pri = UINT32_MAX;
    uint32_t best_rank = UINT32_MAX;
    for (uint32_t i = 0U; i < count; i++) {
        if (!shown[i] || tracks[i].priority == GISHUR_TRACK_KEEP) {
            continue;
        }
        uint32_t pri = (tracks[i].priority == GISHUR_TRACK_HIDE_EARLY) ? 0U : 1U;
        if (pri < best_pri || (pri == best_pri && tracks[i].drop_rank < best_rank)) {
            best = i;
            best_pri = pri;
            best_rank = tracks[i].drop_rank;
        }
    }
    return best;
}

static bool responsive_find_next_rank(const gishur_track_spec *tracks, const bool *shown, uint32_t count,
                                      uint32_t cur_rank, bool has_prev, uint32_t xor_mask, uint32_t *out_rank) {
    uint32_t best_key = UINT32_MAX;
    uint32_t cur_key = cur_rank ^ xor_mask;
    bool found = false;
    for (uint32_t i = 0U; i < count; i++) {
        if (!shown[i]) {
            continue;
        }
        uint32_t key = tracks[i].drop_rank ^ xor_mask;
        if (has_prev && key <= cur_key) {
            continue;
        }
        if (!found || key < best_key) {
            best_key = key;
            found = true;
        }
    }
    if (found) {
        *out_rank = best_key ^ xor_mask;
    }
    return found;
}

static void responsive_shrink_widths(const gishur_track_spec *tracks, const bool *shown, uint32_t count,
                                     uint32_t absorber, int32_t base_total, int32_t target, int32_t *widths) {
    int32_t cur_total = base_total;
    for (uint32_t i = 0U; i < count; i++) {
        widths[i] = shown[i] ? (int32_t)tracks[i].preferred_size : 0;
    }
    if (absorber != UINT32_MAX) {
        int32_t room = (int32_t)tracks[absorber].preferred_size - (int32_t)tracks[absorber].min_size;
        int32_t shrink = (cur_total - target < room) ? (cur_total - target) : room;
        if (shrink > 0) {
            widths[absorber] -= shrink;
            cur_total -= shrink;
        }
    }
    if (cur_total <= target) {
        return;
    }
    int32_t excess = cur_total - target;
    int32_t total_shrinkable = 0;
    for (uint32_t i = 0U; i < count; i++) {
        if (shown[i] && widths[i] > (int32_t)tracks[i].min_size) {
            total_shrinkable += widths[i] - (int32_t)tracks[i].min_size;
        }
    }
    if (total_shrinkable <= 0 || excess >= total_shrinkable) {
        for (uint32_t i = 0U; i < count; i++) {
            widths[i] = shown[i] ? (int32_t)tracks[i].min_size : 0;
        }
        return;
    }

    int32_t rem = excess;
    uint32_t phase = 0U;
    uint32_t cur_rank = 0U;
    bool has_prev = false;
    while (rem > 0 && phase < 3U) {
        uint32_t xor_mask = (phase == 0U) ? 0U : UINT32_MAX;
        if (!responsive_find_next_rank(tracks, shown, count, cur_rank, has_prev, xor_mask, &cur_rank)) {
            has_prev = false;
            phase++;
            continue;
        }
        has_prev = true;
        for (uint32_t i = 0U; i < count && rem > 0; i++) {
            if (!shown[i] || tracks[i].drop_rank != cur_rank) {
                continue;
            }
            int32_t room = widths[i] - (int32_t)tracks[i].min_size;
            if (room <= 0) {
                continue;
            }
            int32_t cut = 1;
            if (phase == 0U) {
                int64_t scaled = ((int64_t)excess * (int64_t)room) / (int64_t)total_shrinkable;
                cut = (scaled < (int64_t)room) ? (int32_t)scaled : room;
            }
            widths[i] -= cut;
            rem -= cut;
        }
    }
}

gishur_status gishur_tracks_solve_responsive(const gishur_track_spec *tracks, uint32_t track_count,
                                             int32_t available_width, int32_t *out_widths, bool *out_shown,
                                             bool *out_needs_hscroll) {
    if (!validate_track_specs(tracks, track_count) || out_needs_hscroll == NULL || available_width < 0) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (track_count > 0U && (out_widths == NULL || out_shown == NULL)) {
        return GISHUR_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0U; i < track_count; i++) {
        if (tracks[i].min_size > 1073741824.0f || tracks[i].preferred_size > 1073741824.0f) {
            return GISHUR_ERR_OVERFLOW;
        }
    }
    for (uint32_t i = 0U; i < track_count; i++) {
        out_shown[i] = (tracks[i].flags & GISHUR_TRACK_VISIBLE) != 0U;
    }

    responsive_totals tot;
    for (;;) {
        responsive_measure(tracks, out_shown, track_count, &tot);
        if (tot.base_total - tot.absorber_shrink <= (int64_t)available_width ||
            (tot.all_keep && tot.min_total <= (int64_t)available_width)) {
            break;
        }
        uint32_t drop = responsive_next_drop(tracks, out_shown, track_count);
        if (drop == UINT32_MAX) {
            break;
        }
        out_shown[drop] = false;
    }

    int32_t base_total = (int32_t)tot.base_total;
    int32_t min_total = (int32_t)tot.min_total;
    int32_t target = (available_width > min_total) ? available_width : min_total;
    if (base_total <= target) {
        int32_t extra = target - base_total;
        uint32_t grow_idx = (tot.absorber != UINT32_MAX) ? tot.absorber : tot.last_visible;
        for (uint32_t i = 0U; i < track_count; i++) {
            if (!out_shown[i]) {
                out_widths[i] = 0;
                continue;
            }
            int32_t w = (int32_t)tracks[i].preferred_size + ((i == grow_idx) ? extra : 0);
            int32_t lo = (int32_t)tracks[i].min_size;
            out_widths[i] = (w > lo) ? w : lo;
        }
    } else {
        responsive_shrink_widths(tracks, out_shown, track_count, tot.absorber, base_total, target, out_widths);
    }

    *out_needs_hscroll = min_total > available_width;
    return GISHUR_OK;
}

gishur_status gishur_tracks_resize_pair(int32_t left_width, int32_t left_min, int32_t right_width, int32_t right_min,
                                        int32_t requested_left, int32_t *out_left, int32_t *out_right) {
    if (out_left == NULL || out_right == NULL || left_width < 0 || left_min < 0 || right_width < 0 || right_min < 0) {
        return GISHUR_ERR_INVALID_ARG;
    }
    int64_t pair_total = (int64_t)left_width + (int64_t)right_width;
    int64_t lo = (int64_t)left_min;
    int64_t hi = pair_total - (int64_t)right_min;
    if (hi < lo) {
        hi = lo;
    }
    int64_t clamped = (int64_t)requested_left;
    if (clamped < lo) {
        clamped = lo;
    } else if (clamped > hi) {
        clamped = hi;
    }
    int64_t right_next = pair_total - clamped;
    if (clamped > INT32_MAX || right_next < 0 || right_next > INT32_MAX) {
        return GISHUR_ERR_OVERFLOW;
    }
    *out_left = (int32_t)clamped;
    *out_right = (int32_t)right_next;
    return GISHUR_OK;
}

static uint64_t f64_floor_u64(double x, uint64_t cap) {
    if (x <= 0.0) {
        return 0U;
    }
    if (x >= (double)cap) {
        return cap;
    }
    return (uint64_t)x;
}

static uint64_t f64_ceil_u64(double x, uint64_t cap) {
    if (x <= 0.0) {
        return 0U;
    }
    if (x >= (double)cap) {
        return cap;
    }
    uint64_t i = (uint64_t)x;
    return ((double)i < x) ? (i + 1U) : i;
}

gishur_status gishur_sliver_compute_window(const gishur_sliver_spec *spec, gishur_sliver_window *out_window) {
    if (spec == NULL || out_window == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if (!tracks_f64_is_finite(spec->item_extent) || spec->item_extent <= 0.0 ||
        !tracks_f64_is_finite(spec->viewport_origin) || !tracks_f32_is_finite(spec->viewport_extent) ||
        spec->viewport_extent < 0.0f) {
        return GISHUR_ERR_INVALID_ARG;
    }

    double total_extent = (double)spec->total_items * spec->item_extent;
    double vp_h = (double)spec->viewport_extent;
    double max_origin = (total_extent > vp_h) ? (total_extent - vp_h) : 0.0;
    double clamped = spec->viewport_origin;
    if (clamped < 0.0) {
        clamped = 0.0;
    } else if (clamped > max_origin) {
        clamped = max_origin;
    }

    uint64_t first_vis = f64_floor_u64(clamped / spec->item_extent, spec->total_items);
    uint64_t last_vis = f64_ceil_u64((clamped + vp_h) / spec->item_extent, spec->total_items);
    uint64_t overscan = (uint64_t)spec->overscan;
    uint64_t first_item = (first_vis > overscan) ? (first_vis - overscan) : 0U;
    uint64_t last_item = (spec->total_items - last_vis > overscan) ? (last_vis + overscan) : spec->total_items;
    uint64_t span = (last_item > first_item) ? (last_item - first_item) : 0U;
    if (span > (uint64_t)UINT32_MAX) {
        return GISHUR_ERR_OVERFLOW;
    }

    *out_window = (gishur_sliver_window){
        .first_item = first_item,
        .last_item = last_item,
        .visible_count = (uint32_t)span,
        .reserved = 0U,
        .clamped_origin = clamped,
        .total_extent = total_extent,
    };
    return GISHUR_OK;
}

float gishur_sliver_item_offset(uint64_t item_index, double item_extent, double clamped_origin) {
    /* Subtract viewport origin in f64 before narrowing to f32 past 2^24 px. */
    return (float)((double)item_index * item_extent - clamped_origin);
}

gishur_status gishur_sliver_emit_grid(const gishur_sliver_spec *spec, const float *track_sizes, uint32_t track_count,
                                      float track_gap, gishur_sliver_cell *out_cells, uint32_t cell_cap,
                                      gishur_sliver_window *out_window, uint32_t *out_cell_count,
                                      uint64_t *out_work_units) {
    if (spec == NULL || out_window == NULL || out_cell_count == NULL || out_work_units == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }
    if ((track_count > 0U && track_sizes == NULL) || !tracks_f32_is_finite(track_gap) || track_gap < 0.0f) {
        return GISHUR_ERR_INVALID_ARG;
    }
    uint32_t visible_tracks = 0U;
    for (uint32_t c = 0U; c < track_count; c++) {
        if (!tracks_f32_is_finite(track_sizes[c]) || track_sizes[c] < 0.0f) {
            return GISHUR_ERR_INVALID_ARG;
        }
        if (track_sizes[c] > 0.0f) {
            visible_tracks++;
        }
    }

    gishur_sliver_window win = {0};
    gishur_status status = gishur_sliver_compute_window(spec, &win);
    if (status != GISHUR_OK) {
        return status;
    }
    if (visible_tracks > 0U && win.visible_count > cell_cap / visible_tracks) {
        return GISHUR_ERR_NO_CAPACITY;
    }
    if (visible_tracks > 0U && win.visible_count > 0U && out_cells == NULL) {
        return GISHUR_ERR_INVALID_ARG;
    }

    uint32_t emitted = 0U;
    uint64_t work = (uint64_t)track_count;
    float item_h = (float)spec->item_extent;
    for (uint64_t r = win.first_item; r < win.last_item; r++) {
        float y_local = gishur_sliver_item_offset(r, spec->item_extent, win.clamped_origin);
        float cursor_x = 0.0f;
        uint32_t vis_seen = 0U;
        for (uint32_t c = 0U; c < track_count; c++) {
            float w = track_sizes[c];
            if (w <= 0.0f) {
                continue;
            }
            if (vis_seen > 0U) {
                cursor_x += track_gap;
            }
            out_cells[emitted++] = (gishur_sliver_cell){
                .item_index = r,
                .track_index = c,
                .x = cursor_x,
                .y = y_local,
                .width = w,
                .height = item_h,
            };
            cursor_x += w;
            vis_seen++;
            work++;
        }
    }

    *out_window = win;
    *out_cell_count = emitted;
    *out_work_units = work;
    return GISHUR_OK;
}
