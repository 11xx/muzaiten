/* The runtime socket wakes the UI thread, also after a reconnect. */
#include "ipc_wake.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "test_umber_ipc_wake line %d: %s\n", __LINE__, #expr);          \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

static _Atomic int wakes;

static void count_wake(void *data) {
    (void)data;
    atomic_fetch_add(&wakes, 1);
}

static bool woken(int before) {
    for (int i = 0; i < 2000 && atomic_load(&wakes) == before; ++i) SDL_Delay(1);
    return atomic_load(&wakes) > before;
}

int main(void) {
    mzt_ipc_wake wake;
    CHECK(mzt_ipc_wake_open(&wake, count_wake, NULL));
    CHECK(!mzt_ipc_wake_watch(&wake, -1));

    int first[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, first) == 0);
    const int number = first[0];
    CHECK(mzt_ipc_wake_watch(&wake, number));
    CHECK(mzt_ipc_wake_watch(&wake, number));

    for (int i = 0; i < 3; ++i) {
        int before = atomic_load(&wakes);
        CHECK(write(first[1], "x", 1) == 1);
        CHECK(woken(before));
        char byte;
        CHECK(read(number, &byte, 1) == 1);
    }

    /* An unread byte is one edge. It must not keep waking the window. */
    int before = atomic_load(&wakes);
    CHECK(write(first[1], "x", 1) == 1);
    CHECK(woken(before));
    int settled = atomic_load(&wakes);
    SDL_Delay(50);
    CHECK(atomic_load(&wakes) == settled);

    before = atomic_load(&wakes);
    close(first[1]);
    CHECK(woken(before));
    close(number);

    /* The next connection usually gets the old number. */
    int second[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, second) == 0);
    int fd = second[0] == number ? second[0] : dup2(second[0], number);
    CHECK(fd == number && mzt_ipc_wake_watch(&wake, fd));
    before = atomic_load(&wakes);
    CHECK(write(second[1], "x", 1) == 1);
    CHECK(woken(before));

    mzt_ipc_wake_close(&wake);
    before = atomic_load(&wakes);
    CHECK(write(second[1], "x", 1) == 1);
    SDL_Delay(20);
    CHECK(atomic_load(&wakes) == before);
    CHECK(!mzt_ipc_wake_watch(&wake, fd));
    puts("ipc wake: ok");
    return 0;
}
