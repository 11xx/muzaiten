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
    if (host->showing_now) {
        if (request->revision != host->tree->revision) {
            return "unavailable";
        }
        /* Translate the shared transport revision into the player's sequence. */
        ush_access_request local = *request;
        ush_access_tree source = *host->tree;
        local.revision = host->source_revision;
        source.revision = host->source_revision;
        bool redraw = false;
        const char *error = mzt_now_access_action(host->now, &source, &local, &redraw);
        host->accepted = redraw;
        return error;
    }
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
    mzt_now_access_destroy(host->now);
    *host = (mzt_access_host){.epoll_fd = -1, .stop_fd = -1, .watched_fd = -1};
}

void mzt_access_host_withdraw(mzt_access_host *host) {
    if (host->tree && host->atspi) (void)ush_atspi_publish(host->atspi, NULL);
    if (host->showing_now) {
        mzt_now_access_withdraw(host->now);
    }
    host->tree = NULL;
    host->showing_now = false;
    host->native_current = false;
    host->accepted = false;
}

static bool listening(mzt_access_host *host) {
    if (host->atspi && ush_atspi_active(host->atspi)) return true;
    host->native_current = false;
    if (host->protocol) return true;
    if (host->tree) mzt_access_host_withdraw(host);
    return false;
}

/* The transports share one revision sequence. A request for one window must
 * never match another window that happens to have the same local revision. */
static void publish(mzt_access_host *host, const ush_access_tree *source, bool now, SDL_Window *window,
                    int offset_x, int offset_y) {
    if (!source) {
        mzt_access_host_withdraw(host);
        return;
    }
    if (host->showing_now && !now) {
        mzt_now_access_withdraw(host->now);
    }
    bool changed = !host->tree || now != host->showing_now || source->revision != host->source_revision;
    uint64_t revision = host->published.revision + (changed ? 1U : 0U);
    host->published = *source;
    host->published.revision = revision;
    host->tree = &host->published;
    host->source_revision = source->revision;
    host->showing_now = now;
    host->accepted = false;
    if (host->atspi && ush_atspi_active(host->atspi)) {
        sync_watch(host);
        int x = 0, y = 0;
        if (window) (void)SDL_GetWindowPosition(window, &x, &y);
        ush_atspi_set_origin(host->atspi, x + offset_x, y + offset_y);
        if (!now || changed || !host->native_current)
            host->native_current = ush_atspi_publish(host->atspi, host->tree);
    }
}

void mzt_access_host_publish(mzt_access_host *host, const mzt_ipc_state *state,
                             int width, int height, int offset_x, int offset_y, bool at_rest) {
    if (!listening(host)) return;
    if (!host->model) host->model = mzt_access_create();
    const ush_access_tree *tree = mzt_access_build(host->model, host->ui, state, width, height, at_rest);
    publish(host, tree, false, host->window, offset_x, offset_y);
}

void mzt_access_host_publish_now(mzt_access_host *host, SDL_Window *window, const gw_layout *layout,
                                 const gw_input *input, const gw_frame *frame, mzt_now_send_key send, void *context) {
    if (!listening(host)) return;
    if (!host->now) host->now = mzt_now_access_create();
    const ush_access_tree *tree = mzt_now_access_build(host->now, layout, input, frame, send, context);
    publish(host, tree, true, window, 0, 0);
}

void mzt_access_host_publish_picker(mzt_access_host *host, SDL_Window *window, mzt_now_picker *picker) {
    if (!listening(host)) {
        return;
    }
    if (!host->now) {
        host->now = mzt_now_access_create();
    }
    publish(host, mzt_now_access_build_picker(host->now, picker), true, window, 0, 0);
}

bool mzt_access_host_pump(mzt_access_host *host) {
    /* A dispatch invalidates both views until the next completed frame. */
    if (host->accepted) return true;
    if (host->showing_now && mzt_now_access_picker_stale(host->now)) {
        mzt_access_host_withdraw(host);
        return true;
    }
    bool again = host->atspi && ush_atspi_pump(host->atspi);
    if (again) host->native_current = false;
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
