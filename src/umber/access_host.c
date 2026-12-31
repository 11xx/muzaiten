#include "access_host.h"
#include "ui_access_actions.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#ifdef __linux__
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

/* SDL waits on its own queue. Forward readiness edges without reading the bus
 * off the UI thread or polling on a timer. Only a registered desktop needs
 * this waiter. Closing the watcher always precedes destroying the window. */
static int SDLCALL watch_bus(void *arg) {
    const mzt_access_host *host = arg;
    for (;;) {
        struct epoll_event edge;
        int n = epoll_wait(host->epoll_fd, &edge, 1, -1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || !edge.data.u32) return 0;
        SDL_Event wake = {0};
        wake.type = host->wake_event;
        (void)SDL_PushEvent(&wake);
        if (edge.events & (EPOLLHUP | EPOLLERR)) return 0;
    }
}

static void stop_watch(mzt_access_host *host) {
    if (host->watcher) {
        while (eventfd_write(host->stop_fd, 1) < 0 && errno == EINTR) {}
        SDL_WaitThread(host->watcher, NULL);
        host->watcher = NULL;
    }
    if (host->stop_fd >= 0) close(host->stop_fd);
    if (host->epoll_fd >= 0) close(host->epoll_fd);
    host->epoll_fd = host->stop_fd = -1;
}

static void sync_watch(mzt_access_host *host) {
    int fd = ush_atspi_active(host->atspi) ? ush_atspi_fd(host->atspi) : -1;
    if (fd == host->watched_fd) return;
    stop_watch(host);
    host->watched_fd = fd;
    if (fd < 0) return;
    if (!host->wake_event) host->wake_event = SDL_RegisterEvents(1);
    if (!host->wake_event || host->wake_event == (Uint32)-1) return;
    host->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    host->stop_fd = eventfd(0, EFD_CLOEXEC);
    struct epoll_event stop = {.events = EPOLLIN};
    struct epoll_event ready = {.events = EPOLLIN | EPOLLET, .data.u32 = 1};
    if (host->epoll_fd >= 0 && host->stop_fd >= 0 &&
        epoll_ctl(host->epoll_fd, EPOLL_CTL_ADD, host->stop_fd, &stop) == 0 &&
        epoll_ctl(host->epoll_fd, EPOLL_CTL_ADD, fd, &ready) == 0) {
        host->watcher = SDL_CreateThread(watch_bus, "accessibility", host);
    }
    if (!host->watcher) stop_watch(host);
}
#else
static void stop_watch(mzt_access_host *host) { (void)host; }
static void sync_watch(mzt_access_host *host) { (void)host; }
#endif

static const char *dispatch(void *data, const ush_access_request *request) {
    mzt_access_host *host = data;
    if (!host->tree || host->accepted) return "unavailable";
    const char *error = mzt_access_action(host->ui, host->ipc, host->window, host->tree, request);
    if (!error) host->accepted = true;
    return error;
}

bool mzt_access_host_open(mzt_access_host *host, mzt_ui *ui, mzt_ipc *ipc, SDL_Window *window,
                          const char *protocol_path) {
    *host = (mzt_access_host){.ui = ui, .ipc = ipc, .window = window,
                             .epoll_fd = -1, .stop_fd = -1, .watched_fd = -1};
    if (protocol_path) {
        host->protocol = ush_protocol_open(protocol_path, dispatch, host);
        if (!host->protocol) {
            fprintf(stderr, "muzaiten-umber: cannot start agent protocol: %s\n", strerror(errno));
            return false;
        }
    }
    if (window) host->atspi = ush_atspi_open(dispatch, host);
    return true;
}

void mzt_access_host_close(mzt_access_host *host) {
    if (!host) return;
    stop_watch(host);
    if (host->protocol) ush_protocol_close(host->protocol);
    if (host->atspi) ush_atspi_close(host->atspi);
    if (host->model) mzt_access_destroy(host->model);
    *host = (mzt_access_host){.epoll_fd = -1, .stop_fd = -1, .watched_fd = -1};
}

void mzt_access_host_withdraw(mzt_access_host *host) {
    if (host->tree && host->atspi) (void)ush_atspi_publish(host->atspi, NULL);
    host->tree = NULL;
    host->accepted = false;
}

void mzt_access_host_publish(mzt_access_host *host, const mzt_ipc_state *state,
                             int width, int height, int offset_x, int offset_y, bool at_rest,
                             const umber_frame *frame) {
    bool native = host->atspi && ush_atspi_active(host->atspi);
    if (!native && !host->protocol) {
        if (host->tree) mzt_access_host_withdraw(host);
        return;
    }
    if (!host->model) host->model = mzt_access_create();
    /* Studio moves the drawn commands, and nobody listens to a mock window. */
    if (host->model && !offset_x && !offset_y) mzt_access_use_frame(host->model, frame);
    host->tree = host->model ? mzt_access_build(host->model, host->ui, state, width, height, at_rest) : NULL;
    host->accepted = false;
    if (native) {
        sync_watch(host);
        int x = 0, y = 0;
        if (host->window) (void)SDL_GetWindowPosition(host->window, &x, &y);
        ush_atspi_set_origin(host->atspi, x + offset_x, y + offset_y);
        (void)ush_atspi_publish(host->atspi, host->tree);
    }
}

bool mzt_access_host_pump(mzt_access_host *host) {
    /* A dispatch invalidates the tree until the next completed frame. */
    if (host->accepted) return true;
    bool again = host->atspi && ush_atspi_pump(host->atspi);
    if (host->atspi) sync_watch(host);
    if (host->accepted) return true;
    if (host->protocol && ush_protocol_pump(host->protocol, host->tree)) return true;
    return again || host->accepted;
}

int mzt_access_host_wait_ms(const mzt_access_host *host, int wait_ms) {
    if (!host->protocol) return wait_ms;
    int deadline = ush_protocol_timeout_ms(host->protocol);
    return deadline >= 0 && deadline < wait_ms ? deadline : wait_ms;
}
