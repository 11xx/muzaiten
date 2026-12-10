#include "mzt_scroll.h"

#include <math.h>
#include <string.h>

static double clamp_d(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

void mzt_smooth_init(mzt_smooth_scroller *sc) {
    if (sc == NULL) return;
    memset(sc, 0, sizeof(*sc));
    sc->friction = MZT_SCROLL_FRICTION_PER_SEC;
    sc->stop_sec = MZT_SCROLL_STOP_SEC;
}

void mzt_smooth_cancel(mzt_smooth_scroller *sc) {
    if (sc == NULL) return;
    sc->step_count = 0;
    sc->active = false;
}

static double pending_distance(const mzt_smooth_scroller *sc) {
    double sum = 0.0;
    for (int i = 0; i < sc->step_count; ++i) {
        sum += sc->steps[i].distance * (1.0 - sc->steps[i].gone);
    }
    return sum;
}

static bool advance_glide(mzt_smooth_scroller *sc, double *io_pos,
                        double dt_sec, double max_scroll) {
    if (sc == NULL || io_pos == NULL) return false;
    if (max_scroll <= 0.0) {
        mzt_smooth_cancel(sc);
        if (*io_pos != 0.0) {
            *io_pos = 0.0;
            return true;
        }
        return false;
    }
    if (!sc->active || sc->step_count <= 0 || dt_sec <= 0.0) {
        sc->active = false;
        return false;
    }

    double friction = sc->friction > 0.0 ? sc->friction : MZT_SCROLL_FRICTION_PER_SEC;
    double stop_sec = sc->stop_sec > 0.0 ? sc->stop_sec : MZT_SCROLL_STOP_SEC;

    double delta = 0.0;
    int write_idx = 0;
    for (int i = 0; i < sc->step_count; ++i) {
        mzt_scroll_step s = sc->steps[i];
        s.elapsed_sec += dt_sec;
        double next_gone = ush_scroll_step_progress(friction, stop_sec, s.elapsed_sec);
        delta += s.distance * (next_gone - s.gone);
        s.gone = next_gone;
        if (s.elapsed_sec < stop_sec && s.gone < 1.0 - 1e-9) {
            sc->steps[write_idx++] = s;
        }
    }
    sc->step_count = write_idx;
    sc->position = clamp_d(sc->position + delta, 0.0, max_scroll);
    if (sc->step_count == 0) {
        sc->active = false;
        /* Snap cleanly to integer pixel only once glide has completely settled. */
        sc->position = clamp_d(floor(sc->position + 0.5), 0.0, max_scroll);
    }

    double next = clamp_d(sc->position, 0.0, max_scroll);
    bool changed = (fabs(next - *io_pos) >= 1e-3);
    *io_pos = next;
    return changed || sc->active;
}

bool mzt_smooth_apply_wheel(mzt_smooth_scroller *sc, double *io_pos,
                            double delta_px, bool immediate,
                            double max_scroll, double now_ms) {
    if (sc == NULL || io_pos == NULL || delta_px == 0.0) return false;
    if (max_scroll <= 0.0) {
        mzt_smooth_cancel(sc);
        *io_pos = 0.0;
        return false;
    }

    double live = clamp_d(*io_pos, 0.0, max_scroll);
    if (immediate) {
        mzt_smooth_cancel(sc);
        double next = clamp_d(live + delta_px, 0.0, max_scroll);
        if (fabs(next - live) < 1e-3) return false;
        sc->position = next;
        *io_pos = next;
        return true;
    }

    bool was_active = sc->active && sc->step_count > 0;
    if (!was_active) {
        sc->position = live;
        sc->step_count = 0;
        sc->last_tick_ms = now_ms;
    } else {
        double elapsed_sec = clamp_d((now_ms - sc->last_tick_ms) / 1000.0, 0.0, 0.050);
        sc->last_tick_ms = now_ms;
        if (elapsed_sec > 0.0) {
            (void)advance_glide(sc, io_pos, elapsed_sec, max_scroll);
        }
        sc->position = clamp_d(sc->position, 0.0, max_scroll);
    }

    double projected = sc->position + pending_distance(sc);
    double clamped_target = clamp_d(projected + delta_px, 0.0, max_scroll);
    double clamped_delta = clamped_target - projected;
    if (fabs(clamped_delta) < USH_SCROLL_MIN_STEP_PX) {
        return sc->step_count > 0;
    }

    if (sc->step_count >= MZT_SCROLL_MAX_STEPS) {
        /* Fold the oldest remainder in immediately at the wheel burst limit. */
        double rem = sc->steps[0].distance * (1.0 - sc->steps[0].gone);
        sc->position = clamp_d(sc->position + rem, 0.0, max_scroll);
        memmove(&sc->steps[0], &sc->steps[1],
                (size_t)(MZT_SCROLL_MAX_STEPS - 1) * sizeof(sc->steps[0]));
        sc->step_count = MZT_SCROLL_MAX_STEPS - 1;
    }
    sc->steps[sc->step_count++] = (mzt_scroll_step){0.0, clamped_delta, 0.0};
    sc->active = true;
    sc->last_tick_ms = now_ms;

    if (!was_active) {
        (void)advance_glide(sc, io_pos, USH_SCROLL_INITIAL_NUDGE, max_scroll);
    }
    return true;
}

bool mzt_smooth_tick(mzt_smooth_scroller *sc, double *io_pos,
                     double max_scroll, double now_ms) {
    if (sc == NULL || !sc->active || sc->step_count <= 0) return false;
    double elapsed_sec = (now_ms - sc->last_tick_ms) / 1000.0;
    if (elapsed_sec <= 0.0) {
        return sc->active;
    }
    double dt = clamp_d(elapsed_sec, 0.0, 0.050);
    sc->last_tick_ms = now_ms;
    return advance_glide(sc, io_pos, dt, max_scroll);
}

static ush_rect scroll_viewport(mzt_sb_rect vp, bool horizontal) {
    return horizontal ? (ush_rect){vp.y, vp.x, vp.h, vp.w}
                      : (ush_rect){vp.x, vp.y, vp.w, vp.h};
}

static bool handle_rect(mzt_sb_rect vp, double pos, double max_scroll, double page,
                        mzt_sb_rect *out, bool horizontal) {
    ush_rect handle;
    if (out == NULL || !ush_overlay_scrollbar_handle_rect(scroll_viewport(vp, horizontal),
                                                           pos, max_scroll, page, &handle)) return false;
    *out = horizontal ? (mzt_sb_rect){handle.y, handle.x, handle.height, handle.width}
                      : (mzt_sb_rect){handle.x, handle.y, handle.width, handle.height};
    return true;
}

bool mzt_overlay_sb_handle_rect(mzt_sb_rect vp, double pos, double max_scroll, double page,
                                mzt_sb_rect *out) {
    return handle_rect(vp, pos, max_scroll, page, out, false);
}

bool mzt_overlay_sb_h_handle_rect(mzt_sb_rect vp, double pos, double max_scroll, double page,
                                  mzt_sb_rect *out) {
    return handle_rect(vp, pos, max_scroll, page, out, true);
}

bool mzt_overlay_sb_in_ghost_zone(mzt_sb_rect vp, double max_scroll, float mx, float my) {
    return ush_overlay_scrollbar_in_ghost_zone(scroll_viewport(vp, false), max_scroll, mx, my);
}

bool mzt_overlay_sb_h_in_ghost_zone(mzt_sb_rect vp, double max_scroll, float mx, float my) {
    return ush_overlay_scrollbar_in_ghost_zone(scroll_viewport(vp, true), max_scroll, my, mx);
}

static void update_scrollbar_layout(mzt_overlay_scrollbar *sb, bool horizontal) {
    ush_overlay_scrollbar_set_layout(&sb->interaction, scroll_viewport(sb->last_vp, horizontal),
                                      sb->last_max_scroll, sb->last_page_h);
    sb->interaction.hovered = sb->hovered;
    sb->interaction.dragging = sb->dragging;
}

static bool mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                       double *io_pos, float mx, float my, bool horizontal) {
    if (sb == NULL) return false;
    update_scrollbar_layout(sb, horizontal);
    bool consumed = ush_overlay_scrollbar_mouse_down(&sb->interaction, NULL, io_pos,
                                                      horizontal ? my : mx, horizontal ? mx : my);
    if (consumed) {
        mzt_smooth_cancel(sc);
        sb->hovered = true;
        sb->dragging = true;
    }
    return consumed;
}

static bool mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                       double *io_pos, float mx, float my, bool left_held,
                       bool *out_redraw, bool horizontal) {
    if (sb == NULL) return false;
    update_scrollbar_layout(sb, horizontal);
    bool consumed = ush_overlay_scrollbar_mouse_move(&sb->interaction, NULL, io_pos,
                                                      horizontal ? my : mx, horizontal ? mx : my,
                                                      left_held, out_redraw);
    if (sc != NULL && consumed && sb->interaction.drag_track > 0.5f && sb->last_max_scroll > 0.5) {
        mzt_smooth_cancel(sc);
        sc->position = *io_pos;
    }
    sb->hovered = sb->interaction.hovered;
    sb->dragging = sb->interaction.dragging;
    return consumed;
}

bool mzt_overlay_sb_mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                               double *io_pos, float mx, float my) {
    return mouse_down(sb, sc, io_pos, mx, my, false);
}

bool mzt_overlay_sb_h_mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                                 double *io_pos, float mx, float my) {
    return mouse_down(sb, sc, io_pos, mx, my, true);
}

bool mzt_overlay_sb_mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                               double *io_pos, float mx, float my, bool left_held,
                               bool *out_redraw) {
    return mouse_move(sb, sc, io_pos, mx, my, left_held, out_redraw, false);
}

bool mzt_overlay_sb_h_mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                                 double *io_pos, float mx, float my, bool left_held,
                                 bool *out_redraw) {
    return mouse_move(sb, sc, io_pos, mx, my, left_held, out_redraw, true);
}

bool mzt_overlay_sb_mouse_up(mzt_overlay_scrollbar *sb) {
    if (sb == NULL) return false;
    sb->interaction.dragging = sb->dragging;
    bool consumed = ush_overlay_scrollbar_mouse_up(&sb->interaction);
    sb->dragging = sb->interaction.dragging;
    return consumed;
}

bool mzt_overlay_sb_h_mouse_up(mzt_overlay_scrollbar *sb) {
    return mzt_overlay_sb_mouse_up(sb);
}
