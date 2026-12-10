#include "mzt_scroll.h"

#include <math.h>
#include <string.h>

static double clamp_d(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static double glide_path(double friction, double stop_sec, double t) {
    double held = stop_sec < (1.0 / friction) ? stop_sec : (1.0 / friction);
    double knee = stop_sec - held;
    double t1 = t < knee ? t : knee;
    double tc = t < stop_sec ? t : stop_sec;
    double u = tc - knee;
    if (u < 0.0) u = 0.0;
    return (1.0 - exp(-friction * t1)) / friction +
           exp(-friction * knee) * (u - (u * u) / (2.0 * held));
}

double mzt_smooth_step_progress(double friction_per_sec, double stop_sec, double elapsed_sec) {
    if (elapsed_sec <= 0.0) return 0.0;
    if (stop_sec <= 0.0 || elapsed_sec >= stop_sec) return 1.0;
    if (friction_per_sec <= 0.0) return clamp_d(elapsed_sec / stop_sec, 0.0, 1.0);
    double full = glide_path(friction_per_sec, stop_sec, stop_sec);
    if (full <= 0.0) return 1.0;
    return clamp_d(glide_path(friction_per_sec, stop_sec, elapsed_sec) / full, 0.0, 1.0);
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

double mzt_smooth_pending_distance(const mzt_smooth_scroller *sc) {
    if (sc == NULL) return 0.0;
    double sum = 0.0;
    for (int i = 0; i < sc->step_count; ++i) {
        sum += sc->steps[i].distance * (1.0 - sc->steps[i].gone);
    }
    return sum;
}

bool mzt_smooth_advance(mzt_smooth_scroller *sc, double *io_pos,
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
        double next_gone = mzt_smooth_step_progress(friction, stop_sec, s.elapsed_sec);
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
            (void)mzt_smooth_advance(sc, io_pos, elapsed_sec, max_scroll);
        }
        sc->position = clamp_d(sc->position, 0.0, max_scroll);
    }

    double projected = sc->position + mzt_smooth_pending_distance(sc);
    double clamped_target = clamp_d(projected + delta_px, 0.0, max_scroll);
    double clamped_delta = clamped_target - projected;
    if (fabs(clamped_delta) < MZT_SCROLL_MIN_STEP_PX) {
        return sc->step_count > 0;
    }

    if (sc->step_count >= MZT_SCROLL_MAX_STEPS) {
        /* Merge oldest step into position so we never drop wheel notches. */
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
        (void)mzt_smooth_advance(sc, io_pos, MZT_SCROLL_INITIAL_NUDGE, max_scroll);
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
    return mzt_smooth_advance(sc, io_pos, dt, max_scroll);
}

bool mzt_overlay_sb_handle_rect(mzt_sb_rect vp, double scroll_y,
                                double max_scroll, double page_h,
                                mzt_sb_rect *out_handle) {
    if (out_handle == NULL || max_scroll <= 0.5 || vp.h <= 4.0f || vp.w <= 4.0f) {
        return false;
    }
    double page = page_h > 1.0 ? page_h : (double)vp.h;
    double full = max_scroll + page;
    float len = (float)((double)vp.h * (page / full));
    if (len < MZT_OVERLAY_SB_MIN_LEN) len = MZT_OVERLAY_SB_MIN_LEN;
    if (len > vp.h) len = vp.h;
    float track = vp.h - len;
    double frac = clamp_d(scroll_y / max_scroll, 0.0, 1.0);
    float off = track > 0.0f ? (float)(frac * (double)track) : 0.0f;

    out_handle->x = vp.x + vp.w - MZT_OVERLAY_SB_HANDLE_W;
    out_handle->y = vp.y + off;
    out_handle->w = MZT_OVERLAY_SB_HANDLE_W;
    out_handle->h = len;
    return true;
}

bool mzt_overlay_sb_in_ghost_zone(mzt_sb_rect vp, double max_scroll, float mx, float my) {
    if (max_scroll <= 0.5 || vp.w <= 1.0f || vp.h <= 1.0f) return false;
    return mx >= (vp.x + vp.w - MZT_OVERLAY_SB_GHOST_ZONE) &&
           mx <= (vp.x + vp.w) &&
           my >= vp.y &&
           my <= (vp.y + vp.h);
}

bool mzt_overlay_sb_mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                               double *io_pos, float mx, float my) {
    if (sb == NULL || io_pos == NULL || sb->last_max_scroll <= 0.5) return false;
    if (!mzt_overlay_sb_in_ghost_zone(sb->last_vp, sb->last_max_scroll, mx, my)) {
        return false;
    }
    mzt_sb_rect hr;
    if (!mzt_overlay_sb_handle_rect(sb->last_vp, *io_pos, sb->last_max_scroll, sb->last_page_h, &hr)) {
        return false;
    }
    /* Expand hit area horizontally to full ghost zone for comfortable thumb grabbing. */
    bool on_thumb = (my >= hr.y && my <= hr.y + hr.h);
    if (!on_thumb) {
        /* Jump thumb center directly to click position on track. */
        float track = sb->last_vp.h - hr.h;
        if (track > 0.5f) {
            double frac = clamp_d((double)(my - sb->last_vp.y - hr.h * 0.5f) / (double)track, 0.0, 1.0);
            if (sc != NULL) mzt_smooth_cancel(sc);
            *io_pos = floor(frac * sb->last_max_scroll + 0.5);
            if (sc != NULL) sc->position = *io_pos;
        }
    }
    if (sc != NULL) mzt_smooth_cancel(sc);
    sb->hovered = true;
    sb->dragging = true;
    sb->drag_start_y = my;
    sb->drag_start_val = *io_pos;
    sb->drag_track = sb->last_vp.h - hr.h;
    return true;
}

bool mzt_overlay_sb_mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                               double *io_pos, float mx, float my, bool left_held,
                               bool *out_redraw) {
    if (sb == NULL || io_pos == NULL) return false;
    if (sb->dragging) {
        if (!left_held) {
            sb->dragging = false;
            if (out_redraw != NULL) *out_redraw = true;
            return false;
        }
        if (sb->drag_track > 0.5f && sb->last_max_scroll > 0.5) {
            double delta = (double)(my - sb->drag_start_y);
            double next = clamp_d(
                sb->drag_start_val + (delta * sb->last_max_scroll / (double)sb->drag_track),
                0.0, sb->last_max_scroll);
            *io_pos = next;
            if (sc != NULL) {
                mzt_smooth_cancel(sc);
                sc->position = *io_pos;
            }
        }
        if (out_redraw != NULL) *out_redraw = true;
        return true;
    }

    bool in_zone = mzt_overlay_sb_in_ghost_zone(sb->last_vp, sb->last_max_scroll, mx, my);
    if (in_zone != sb->hovered) {
        sb->hovered = in_zone;
        if (out_redraw != NULL) *out_redraw = true;
    }
    return false;
}

bool mzt_overlay_sb_mouse_up(mzt_overlay_scrollbar *sb) {
    if (sb == NULL || !sb->dragging) return false;
    sb->dragging = false;
    return true;
}

bool mzt_overlay_sb_h_handle_rect(mzt_sb_rect vp, double scroll_x,
                                  double max_scroll, double page_w,
                                  mzt_sb_rect *out_handle) {
    if (out_handle == NULL || max_scroll <= 0.5 || vp.w <= 4.0f || vp.h <= 4.0f) {
        return false;
    }
    double page = page_w > 1.0 ? page_w : (double)vp.w;
    double full = max_scroll + page;
    float len = (float)((double)vp.w * (page / full));
    if (len < MZT_OVERLAY_SB_MIN_LEN) len = MZT_OVERLAY_SB_MIN_LEN;
    if (len > vp.w) len = vp.w;
    float track = vp.w - len;
    double frac = clamp_d(scroll_x / max_scroll, 0.0, 1.0);
    float off = track > 0.0f ? (float)(frac * (double)track) : 0.0f;

    out_handle->x = vp.x + off;
    out_handle->y = vp.y + vp.h - MZT_OVERLAY_SB_HANDLE_W;
    out_handle->w = len;
    out_handle->h = MZT_OVERLAY_SB_HANDLE_W;
    return true;
}

bool mzt_overlay_sb_h_in_ghost_zone(mzt_sb_rect vp, double max_scroll, float mx, float my) {
    if (max_scroll <= 0.5 || vp.w <= 1.0f || vp.h <= 1.0f) return false;
    return mx >= vp.x &&
           mx <= (vp.x + vp.w) &&
           my >= (vp.y + vp.h - MZT_OVERLAY_SB_GHOST_ZONE) &&
           my <= (vp.y + vp.h);
}

bool mzt_overlay_sb_h_mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                                 double *io_pos, float mx, float my) {
    if (sb == NULL || io_pos == NULL || sb->last_max_scroll <= 0.5) return false;
    if (!mzt_overlay_sb_h_in_ghost_zone(sb->last_vp, sb->last_max_scroll, mx, my)) {
        return false;
    }
    mzt_sb_rect hr;
    if (!mzt_overlay_sb_h_handle_rect(sb->last_vp, *io_pos, sb->last_max_scroll, sb->last_page_h, &hr)) {
        return false;
    }
    bool on_thumb = (mx >= hr.x && mx <= hr.x + hr.w);
    if (!on_thumb) {
        float track = sb->last_vp.w - hr.w;
        if (track > 0.5f) {
            double frac = clamp_d((double)(mx - sb->last_vp.x - hr.w * 0.5f) / (double)track, 0.0, 1.0);
            if (sc != NULL) mzt_smooth_cancel(sc);
            *io_pos = floor(frac * sb->last_max_scroll + 0.5);
            if (sc != NULL) sc->position = *io_pos;
        }
    }
    if (sc != NULL) mzt_smooth_cancel(sc);
    sb->hovered = true;
    sb->dragging = true;
    sb->drag_start_x = mx;
    sb->drag_start_val = *io_pos;
    sb->drag_track = sb->last_vp.w - hr.w;
    return true;
}

bool mzt_overlay_sb_h_mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                                 double *io_pos, float mx, float my, bool left_held,
                                 bool *out_redraw) {
    if (sb == NULL || io_pos == NULL) return false;
    if (sb->dragging) {
        if (!left_held) {
            sb->dragging = false;
            if (out_redraw != NULL) *out_redraw = true;
            return false;
        }
        if (sb->drag_track > 0.5f && sb->last_max_scroll > 0.5) {
            double delta = (double)(mx - sb->drag_start_x);
            double next = clamp_d(
                sb->drag_start_val + (delta * sb->last_max_scroll / (double)sb->drag_track),
                0.0, sb->last_max_scroll);
            *io_pos = next;
            if (sc != NULL) {
                mzt_smooth_cancel(sc);
                sc->position = *io_pos;
            }
        }
        if (out_redraw != NULL) *out_redraw = true;
        return true;
    }

    bool in_zone = mzt_overlay_sb_h_in_ghost_zone(sb->last_vp, sb->last_max_scroll, mx, my);
    if (in_zone != sb->hovered) {
        sb->hovered = in_zone;
        if (out_redraw != NULL) *out_redraw = true;
    }
    return false;
}

bool mzt_overlay_sb_h_mouse_up(mzt_overlay_scrollbar *sb) {
    return mzt_overlay_sb_mouse_up(sb);
}
