#pragma once

#include <SDL3/SDL.h>
#include <stdbool.h>

/* Wakes the UI thread when the runtime socket has something to read.
 *
 * SDL waits only on its own queue. A watcher thread forwards readiness edges
 * as wake calls and never reads the socket, so replies are still parsed on the
 * UI thread. */
typedef struct mzt_ipc_wake {
    void (*wake)(void *data);
    void *data;
    SDL_Thread *watcher;
    int epoll_fd, stop_fd;
} mzt_ipc_wake;

/* `wake` runs on the watcher thread until mzt_ipc_wake_close returns. */
bool mzt_ipc_wake_open(mzt_ipc_wake *w, void (*wake)(void *data), void *data);
/* Follows the current connection. Call before each wait. `fd` is -1 without one.
 * Returns false when readiness has to be polled for. */
bool mzt_ipc_wake_watch(mzt_ipc_wake *w, int fd);
void mzt_ipc_wake_close(mzt_ipc_wake *w);
