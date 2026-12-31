/* A new player numbers its notices from one again. The first ones after a
 * reconnect must not be taken for notices of the old player. */
#include "ipc.h"
#include "json.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

/* Reads what the desktop sent and returns the newest request ID of a command. */
static uint64_t request_id(int peer, mzt_ipc *ipc, const char *command) {
    static char wire[65536];
    size_t used = 0U;
    for (int i = 0; i < 20; ++i) {
        (void)mzt_ipc_poll(ipc, 0);
        struct pollfd pfd = {.fd = peer, .events = POLLIN};
        if (poll(&pfd, 1, 5) <= 0) break;
        ssize_t n = recv(peer, wire + used, sizeof(wire) - used - 1U, MSG_DONTWAIT);
        if (n <= 0) break;
        used += (size_t)n;
    }
    wire[used] = '\0';
    uint64_t id = 0ULL;
    for (char *line = strtok(wire, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        mzt_json *request = mzt_json_parse(line, strlen(line));
        if (strcmp(mzt_json_str(mzt_json_get(request, "command"), ""), command) == 0)
            id = mzt_json_u64(mzt_json_get(request, "request_id"), 0ULL);
        mzt_json_free(request);
    }
    return id;
}

static void answer(int peer, mzt_ipc *ipc, uint64_t id, const char *body) {
    char line[1024];
    CHECK(id != 0ULL);
    int n = snprintf(line, sizeof(line), "{\"request_id\":%llu,%s}\n", (unsigned long long)id, body);
    CHECK(n > 0 && (size_t)n < sizeof(line));
    CHECK(send(peer, line, (size_t)n, MSG_NOSIGNAL) == n);
    for (int i = 0; i < 4; ++i) (void)mzt_ipc_poll(ipc, 5);
}

/* Sends one line from the player and lets the desktop read it. */
static void tell(int peer, mzt_ipc *ipc, const char *line) {
    CHECK(send(peer, line, strlen(line), MSG_NOSIGNAL) == (ssize_t)strlen(line));
    CHECK(send(peer, "\n", 1U, MSG_NOSIGNAL) == 1);
    for (int i = 0; i < 4; ++i) (void)mzt_ipc_poll(ipc, 5);
}

static int connect_player(mzt_ipc *ipc) {
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(ipc, pair[0]));
    answer(pair[1], ipc, request_id(pair[1], ipc, "hello"),
           "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true");
    CHECK(mzt_ipc_get_state(ipc)->hello_done);
    return pair[1];
}

static void lose_player(int peer, mzt_ipc *ipc) {
    close(peer);
    for (int i = 0; i < 4; ++i) (void)mzt_ipc_poll(ipc, 5);
    CHECK(mzt_ipc_get_state(ipc)->conn != MZT_CONN_CONNECTED);
}

int main(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = connect_player(ipc);
    tell(peer, ipc, "{\"type\":\"delta\",\"domain\":\"notices\",\"revision\":9,\"notice_id\":7,"
                    "\"severity\":\"error\",\"message\":\"Old player notice\"}");
    CHECK(strcmp(st->notice_text, "Old player notice") == 0);
    uint64_t seen = st->notice_seq;
    /* The same notice arriving again on this connection is still ignored. */
    tell(peer, ipc, "{\"type\":\"delta\",\"domain\":\"notices\",\"revision\":10,\"notice_id\":7,"
                    "\"severity\":\"error\",\"message\":\"Old player notice\"}");
    CHECK(st->notice_seq == seen);

    lose_player(peer, ipc);
    peer = connect_player(ipc);
    tell(peer, ipc, "{\"type\":\"delta\",\"domain\":\"playback\",\"event\":\"playback_error\",\"revision\":1,"
                    "\"notice_id\":1,\"severity\":\"error\",\"message\":\"Example song could not be played\"}");
    CHECK(strcmp(st->notice_text, "Example song could not be played") == 0);
    CHECK(st->notice_is_error);

    close(peer);
    mzt_ipc_destroy(ipc);
    return 0;
}
