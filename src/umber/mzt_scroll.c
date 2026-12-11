#include "mzt_scroll.h"

double mzt_wheel_delta_px(float wheel, bool is_precise) {
    return (double)wheel * (is_precise ? 32.0 : USH_SCROLL_CALM_WHEEL_STEP_PX);
}

void mzt_smooth_init(mzt_smooth_scroller *sc) {
    if (sc == NULL) return;
    sc->core = NULL;
    if (ush_scroll_open(&sc->core) == USH_OK) {
        ush_scroll_set_max_steps(sc->core, USH_SCROLL_DEFAULT_MAX_STEPS);
    }
}

void mzt_smooth_deinit(mzt_smooth_scroller *sc) {
    if (sc == NULL) return;
    ush_scroll_close(sc->core);
    sc->core = NULL;
}

void mzt_smooth_cancel(mzt_smooth_scroller *sc) {
    if (sc != NULL) ush_scroll_cancel(sc->core);
}

bool mzt_smooth_apply_wheel(mzt_smooth_scroller *sc, double *io_pos,
                            double delta_px, bool immediate,
                            double max_scroll, double now_ms) {
    return sc != NULL && ush_scroll_apply_wheel(sc->core, io_pos, delta_px, immediate, max_scroll, now_ms);
}

bool mzt_smooth_tick(mzt_smooth_scroller *sc, double *io_pos,
                     double max_scroll, double now_ms) {
    return sc != NULL && ush_scroll_tick(sc->core, io_pos, max_scroll, now_ms);
}

static ush_rect scroll_rect(mzt_sb_rect rect) {
    return (ush_rect){rect.x, rect.y, rect.w, rect.h};
}

static bool handle_rect(mzt_sb_rect vp, double pos, double max_scroll, double page,
                        mzt_sb_rect *out, ush_scroll_axis axis) {
    ush_rect handle;
    if (out == NULL || !ush_overlay_scrollbar_handle_rect_axis(scroll_rect(vp),
                                                                pos, max_scroll, page, axis, NULL, &handle)) {
        return false;
    }
    *out = (mzt_sb_rect){handle.x, handle.y, handle.width, handle.height};
    return true;
}

bool mzt_overlay_sb_handle_rect(mzt_sb_rect vp, double pos, double max_scroll, double page,
                                mzt_sb_rect *out) {
    return handle_rect(vp, pos, max_scroll, page, out, USH_SCROLL_AXIS_VERTICAL);
}

bool mzt_overlay_sb_h_handle_rect(mzt_sb_rect vp, double pos, double max_scroll, double page,
                                  mzt_sb_rect *out) {
    return handle_rect(vp, pos, max_scroll, page, out, USH_SCROLL_AXIS_HORIZONTAL);
}

bool mzt_overlay_sb_in_ghost_zone(mzt_sb_rect vp, double max_scroll, float mx, float my) {
    return ush_overlay_scrollbar_in_ghost_zone_axis(scroll_rect(vp), max_scroll, mx, my, USH_SCROLL_AXIS_VERTICAL, NULL);
}

bool mzt_overlay_sb_h_in_ghost_zone(mzt_sb_rect vp, double max_scroll, float mx, float my) {
    return ush_overlay_scrollbar_in_ghost_zone_axis(scroll_rect(vp), max_scroll, mx, my, USH_SCROLL_AXIS_HORIZONTAL, NULL);
}

static void update_scrollbar_layout(mzt_overlay_scrollbar *sb, ush_scroll_axis axis) {
    ush_overlay_scrollbar_set_layout_axis(&sb->interaction, scroll_rect(sb->last_vp),
                                           sb->last_max_scroll, sb->last_page_h, axis);
    sb->interaction.hovered = sb->hovered;
    sb->interaction.dragging = sb->dragging;
}

static bool mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                       double *io_pos, float mx, float my, ush_scroll_axis axis) {
    if (sb == NULL) return false;
    update_scrollbar_layout(sb, axis);
    bool consumed = ush_overlay_scrollbar_mouse_down_axis(&sb->interaction, sc != NULL ? sc->core : NULL,
                                                           io_pos, mx, my, axis, NULL);
    sb->hovered = sb->interaction.hovered;
    sb->dragging = sb->interaction.dragging;
    return consumed;
}

static bool mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                       double *io_pos, float mx, float my, bool left_held,
                       bool *out_redraw, ush_scroll_axis axis) {
    if (sb == NULL) return false;
    update_scrollbar_layout(sb, axis);
    bool consumed = ush_overlay_scrollbar_mouse_move_axis(&sb->interaction, sc != NULL ? sc->core : NULL,
                                                           io_pos, mx, my, left_held, axis, NULL, out_redraw);
    sb->hovered = sb->interaction.hovered;
    sb->dragging = sb->interaction.dragging;
    return consumed;
}

bool mzt_overlay_sb_mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                               double *io_pos, float mx, float my) {
    return mouse_down(sb, sc, io_pos, mx, my, USH_SCROLL_AXIS_VERTICAL);
}

bool mzt_overlay_sb_h_mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                                 double *io_pos, float mx, float my) {
    return mouse_down(sb, sc, io_pos, mx, my, USH_SCROLL_AXIS_HORIZONTAL);
}

bool mzt_overlay_sb_mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                               double *io_pos, float mx, float my, bool left_held,
                               bool *out_redraw) {
    return mouse_move(sb, sc, io_pos, mx, my, left_held, out_redraw, USH_SCROLL_AXIS_VERTICAL);
}

bool mzt_overlay_sb_h_mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                                 double *io_pos, float mx, float my, bool left_held,
                                 bool *out_redraw) {
    return mouse_move(sb, sc, io_pos, mx, my, left_held, out_redraw, USH_SCROLL_AXIS_HORIZONTAL);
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
