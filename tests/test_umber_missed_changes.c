/* The player publishes a change once. After a lost connection, or after the
 * player dropped changes for a slow desktop, every page has to be read again. */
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
    uint64_t library = st->library_push_rev, extensions = st->extensions_push_rev;
    lose_player(peer, ipc);
    peer = connect_player(ipc);
    CHECK(st->library_push_rev != library);
    CHECK(st->extensions_push_rev != extensions);

    library = st->library_push_rev;
    extensions = st->extensions_push_rev;
    uint64_t playlists = st->playlists_push_rev, scrobble = st->scrobble_push_rev;
    uint64_t radio = st->radio_push_rev, analysis = st->analysis_push_rev, ranking = st->search_ranking_rev;
    tell(peer, ipc, "{\"type\":\"rebase-required\",\"acknowledged_revision\":1,\"current_revision\":90,"
                    "\"dropped_deltas\":26}");
    answer(peer, ipc, request_id(peer, ipc, "sync"),
           "\"ok\":true,\"effect_watermark\":90,\"queue_revision\":1,\"status\":{\"effect_watermark\":90},\"tracks\":[]");
    CHECK(st->library_push_rev != library);
    CHECK(st->extensions_push_rev != extensions);
    CHECK(st->playlists_push_rev != playlists);
    CHECK(st->scrobble_push_rev != scrobble);
    CHECK(st->radio_push_rev != radio);
    CHECK(st->analysis_push_rev != analysis);
    CHECK(st->search_ranking_rev != ranking);

    close(peer);
    mzt_ipc_destroy(ipc);
    return 0;
}
