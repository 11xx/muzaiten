#ifndef MUZAITEN_DESKTOP_CONTROL_H
#define MUZAITEN_DESKTOP_CONTROL_H

#include "mzt_paths.h"
#include <SDL3/SDL_video.h>

typedef enum {
    MZT_DESKTOP_OWNER,
    MZT_DESKTOP_RAISED,
    MZT_DESKTOP_REFUSED,
} mzt_desktop_result;

/* Acquire once before video and runtime startup. Ownership lasts until process exit. */
mzt_desktop_result mzt_desktop_acquire(const mzt_paths *paths);

/* Service bounded, nonblocking raise requests on the SDL main thread. */
bool mzt_desktop_dispatch(SDL_Window *window, const char *generation);

#endif
