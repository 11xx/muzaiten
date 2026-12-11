#ifndef MUZAITEN_MZT_SCROLL_H
#define MUZAITEN_MZT_SCROLL_H

#include <stdbool.h>
#include <umber-shell/controls.h>

#define MZT_SCROLL_WHEEL_STEP_PX    USH_SCROLL_WHEEL_STEP_PX

/* Exact Qt OverlayScrollBar geometry constants. */
#define MZT_OVERLAY_SB_HANDLE_W     USH_OVERLAY_SB_HANDLE_W
#define MZT_OVERLAY_SB_IDLE_W       USH_OVERLAY_SB_IDLE_W
#define MZT_OVERLAY_SB_HANDLE_RAD   USH_OVERLAY_SB_HANDLE_RAD

typedef struct mzt_smooth_scroller {
    ush_scroll *core;
} mzt_smooth_scroller;

typedef struct mzt_sb_rect {
    float x, y, w, h;
} mzt_sb_rect;

typedef struct mzt_overlay_scrollbar {
    bool hovered;
    bool dragging;
    ush_overlay_scrollbar interaction;
    mzt_sb_rect last_vp;
    double last_max_scroll;
    double last_page_h;
} mzt_overlay_scrollbar;

void mzt_smooth_init(mzt_smooth_scroller *sc);
void mzt_smooth_deinit(mzt_smooth_scroller *sc);
void mzt_smooth_cancel(mzt_smooth_scroller *sc);

/* Feeds a wheel delta (positive = down, negative = up). When immediate is true
 * (precision touchpad pixel delta), cancels active steps and applies 1:1.
 * Updates *io_pos clamped to [0, max_scroll]. Returns true if position or
 * active glide changed. */
bool mzt_smooth_apply_wheel(mzt_smooth_scroller *sc, double *io_pos,
                            double delta_px, bool immediate,
                            double max_scroll, double now_ms);

/* Advances active glide from now_ms. */
bool mzt_smooth_tick(mzt_smooth_scroller *sc, double *io_pos,
                     double max_scroll, double now_ms);

/* OverlayScrollBar geometry and interaction helpers. */
bool mzt_overlay_sb_handle_rect(mzt_sb_rect vp, double scroll_y,
                                double max_scroll, double page_h,
                                mzt_sb_rect *out_handle);
bool mzt_overlay_sb_in_ghost_zone(mzt_sb_rect vp, double max_scroll, float mx, float my);

/* Handles pointer press / move / release on the overlay scrollbar.
 * Returns true if the event was consumed by the scrollbar thumb. */
bool mzt_overlay_sb_mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                               double *io_pos, float mx, float my);
bool mzt_overlay_sb_mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                               double *io_pos, float mx, float my, bool left_held,
                               bool *out_redraw);
bool mzt_overlay_sb_mouse_up(mzt_overlay_scrollbar *sb);

/* Horizontal OverlayScrollBar geometry and interaction helpers (identical metrics/behavior). */
bool mzt_overlay_sb_h_handle_rect(mzt_sb_rect vp, double scroll_x,
                                  double max_scroll, double page_w,
                                  mzt_sb_rect *out_handle);
bool mzt_overlay_sb_h_in_ghost_zone(mzt_sb_rect vp, double max_scroll, float mx, float my);
bool mzt_overlay_sb_h_mouse_down(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                                 double *io_pos, float mx, float my);
bool mzt_overlay_sb_h_mouse_move(mzt_overlay_scrollbar *sb, mzt_smooth_scroller *sc,
                                 double *io_pos, float mx, float my, bool left_held,
                                 bool *out_redraw);
bool mzt_overlay_sb_h_mouse_up(mzt_overlay_scrollbar *sb);

#endif
