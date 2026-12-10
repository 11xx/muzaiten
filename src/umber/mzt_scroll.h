#ifndef MUZAITEN_MZT_SCROLL_H
#define MUZAITEN_MZT_SCROLL_H

#include <stdbool.h>
#include <stdint.h>

enum {
    MZT_SCROLL_MAX_STEPS = 32,
};

/* Exact Qt SmoothScroller physics constants. */
#define MZT_SCROLL_WHEEL_STEP_PX    192.0
#define MZT_SCROLL_FRICTION_PER_SEC 10.0
#define MZT_SCROLL_STOP_SEC         0.30
#define MZT_SCROLL_INITIAL_NUDGE    0.008
#define MZT_SCROLL_MIN_STEP_PX      0.25

/* Exact Qt OverlayScrollBar geometry constants. */
#define MZT_OVERLAY_SB_GHOST_ZONE   16.0f
#define MZT_OVERLAY_SB_HANDLE_W     10.0f
#define MZT_OVERLAY_SB_IDLE_W       2.0f
#define MZT_OVERLAY_SB_HANDLE_RAD   4.0f
#define MZT_OVERLAY_SB_MIN_LEN      28.0f

typedef struct mzt_scroll_step {
    double elapsed_sec;
    double distance;
    double gone;
} mzt_scroll_step;

typedef struct mzt_smooth_scroller {
    mzt_scroll_step steps[MZT_SCROLL_MAX_STEPS];
    int step_count;
    double position;
    double last_tick_ms;
    double friction;
    double stop_sec;
    bool active;
} mzt_smooth_scroller;

typedef struct mzt_sb_rect {
    float x, y, w, h;
} mzt_sb_rect;

typedef struct mzt_overlay_scrollbar {
    bool hovered;
    bool dragging;
    float drag_start_x;
    float drag_start_y;
    double drag_start_val;
    float drag_track;
    mzt_sb_rect last_vp;
    double last_max_scroll;
    double last_page_h;
} mzt_overlay_scrollbar;

/* Exact Qt glide curve progress in [0, 1] for elapsed_sec in [0, stop_sec]. */
double mzt_smooth_step_progress(double friction_per_sec, double stop_sec, double elapsed_sec);

void mzt_smooth_init(mzt_smooth_scroller *sc);
void mzt_smooth_cancel(mzt_smooth_scroller *sc);
double mzt_smooth_pending_distance(const mzt_smooth_scroller *sc);

/* Feeds a wheel delta (positive = down, negative = up). When immediate is true
 * (precision touchpad pixel delta), cancels active steps and applies 1:1.
 * Updates *io_pos clamped to [0, max_scroll]. Returns true if position or
 * active glide changed. */
bool mzt_smooth_apply_wheel(mzt_smooth_scroller *sc, double *io_pos,
                            double delta_px, bool immediate,
                            double max_scroll, double now_ms);

/* Advances active glide by dt_sec (deterministic for tests) or from now_ms. */
bool mzt_smooth_advance(mzt_smooth_scroller *sc, double *io_pos,
                        double dt_sec, double max_scroll);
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
