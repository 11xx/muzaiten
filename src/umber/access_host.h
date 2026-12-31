#pragma once

#include "ui.h"
#include "ui_access.h"
#include <umber-shell/atspi.h>
#include <umber-shell/protocol.h>

/* Both transports address the last complete application frame on the UI thread. */
typedef struct mzt_access_host {
    mzt_ui *ui;
    mzt_ipc *ipc;
    SDL_Window *window;
    ush_atspi *atspi;
    ush_protocol *protocol;
    mzt_access *model;
    const ush_access_tree *tree;
    bool accepted;
    Uint32 wake_event;
    SDL_Thread *watcher;
    int epoll_fd, stop_fd, watched_fd;
} mzt_access_host;

bool mzt_access_host_open(mzt_access_host *host, mzt_ui *ui, mzt_ipc *ipc, SDL_Window *window,
                          const char *protocol_path);
void mzt_access_host_close(mzt_access_host *host);
void mzt_access_host_publish(mzt_access_host *host, const mzt_ipc_state *state,
                             int width, int height, int offset_x, int offset_y, bool at_rest,
                             const umber_frame *frame);
void mzt_access_host_withdraw(mzt_access_host *host);
bool mzt_access_host_pump(mzt_access_host *host);
int mzt_access_host_wait_ms(const mzt_access_host *host, int wait_ms);
