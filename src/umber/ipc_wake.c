#include "ipc_wake.h"

#include <errno.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

static int SDLCALL watch_socket(void *arg) {
    const mzt_ipc_wake *w = arg;
    for (;;) {
        struct epoll_event edge;
        int n = epoll_wait(w->epoll_fd, &edge, 1, -1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || edge.data.fd == w->stop_fd) return 0;
        w->wake(w->data);
    }
}

bool mzt_ipc_wake_open(mzt_ipc_wake *w, void (*wake)(void *data), void *data) {
    *w = (mzt_ipc_wake){.wake = wake, .data = data,
                        .epoll_fd = epoll_create1(EPOLL_CLOEXEC), .stop_fd = eventfd(0, EFD_CLOEXEC)};
    struct epoll_event stop = {.events = EPOLLIN, .data.fd = w->stop_fd};
    if (w->epoll_fd >= 0 && w->stop_fd >= 0 && epoll_ctl(w->epoll_fd, EPOLL_CTL_ADD, w->stop_fd, &stop) == 0)
        w->watcher = SDL_CreateThread(watch_socket, "runtime-socket", w);
    if (!w->watcher) mzt_ipc_wake_close(w);
    return w->watcher != NULL;
}

bool mzt_ipc_wake_watch(mzt_ipc_wake *w, int fd) {
    if (!w->watcher || fd < 0) return false;
    /* Closing a socket removes its watch, and the next connection can reuse the
     * number. Adding again is the test for whether this one is watched. */
    struct epoll_event ready = {.events = EPOLLIN | EPOLLRDHUP | EPOLLET, .data.fd = fd};
    return epoll_ctl(w->epoll_fd, EPOLL_CTL_ADD, fd, &ready) == 0 || errno == EEXIST;
}

void mzt_ipc_wake_close(mzt_ipc_wake *w) {
    if (w->watcher) {
        while (eventfd_write(w->stop_fd, 1) < 0 && errno == EINTR) {}
        SDL_WaitThread(w->watcher, NULL);
    }
    if (w->stop_fd >= 0) close(w->stop_fd);
    if (w->epoll_fd >= 0) close(w->epoll_fd);
    *w = (mzt_ipc_wake){.epoll_fd = -1, .stop_fd = -1};
}
