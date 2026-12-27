#ifndef MUZAITEN_DESKTOP_CONTROL_H
#define MUZAITEN_DESKTOP_CONTROL_H

#include "ui.h"

typedef enum {
    MZT_DESKTOP_OWNER,
    MZT_DESKTOP_RAISED,
    MZT_DESKTOP_REFUSED,
} mzt_desktop_result;

/* Acquire once before video and runtime startup. Ownership lasts until process exit. */
mzt_desktop_result mzt_desktop_acquire(const mzt_paths *paths);

typedef struct {
    SDL_Window *window;
    mzt_ui *ui;
    const mzt_ipc *ipc;
    const mzt_render_timings *timings;
    bool tray_icon;
    bool studio_overlay;
    bool input_busy;
} mzt_desktop_state;

typedef enum {
    MZT_DESKTOP_IDLE,
    MZT_DESKTOP_SHOW,
    MZT_DESKTOP_REDRAW,
    MZT_DESKTOP_QUIT,
} mzt_desktop_action;

/* Dispatch on the SDL thread once the first attachment settles, whether or not
 * a runtime is linked. At most one window mutation is accepted per pass. */
mzt_desktop_action mzt_desktop_dispatch(const mzt_desktop_state *desktop);
void mzt_desktop_frame(mzt_view view, bool meaningful);
void mzt_desktop_finish(int exit_code);

#endif
