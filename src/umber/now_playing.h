#pragma once

#include "access_host.h"
#include "now_art.h"
#include "studio_bridge.h"

/* SDL and IPC share the desktop thread. The completed frame owns the presented
 * control identities until dispatch, withdrawal or the next successful draw. */
typedef struct mzt_now_player {
    mzt_access_host *host;
    mzt_studio_bridge *bridge;
    const mzt_paths *paths;
#if MUZAITEN_UMBER_DEV_TOOLS
    struct mzt_now_canvas *canvas;
    struct mzt_now_pins *pins;
    struct mzt_now_studio *studio;
#endif
    const mzt_renderer *renderer;
    SDL_Window *window;
    SDL_GPUDevice *device;
    gw_view *view;
    mzt_now_art *art;
    gw_frame shown;
    gw_style style;
    double next_ms, origin_ms, refresh, status_ms, first_ms;
    uint64_t frames, signals, last_signal;
    bool reduced, follow_system, visible, owns_access, closing, open_queue, redraw, restore, verbose, cpu;
} mzt_now_player;

bool mzt_now_player_event(mzt_now_player *p, const SDL_Event *e);
bool mzt_now_player_update(mzt_now_player *p, double now, bool ready);
int mzt_now_player_wait(const mzt_now_player *p, int timeout_ms);
void mzt_now_player_close(mzt_now_player *p);
/* Release the shared device after every window has stopped presenting. */
void mzt_now_player_shutdown(mzt_now_player *p);
