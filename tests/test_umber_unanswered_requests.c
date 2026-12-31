/* A request the player never answers has to end like a refused one. Otherwise
 * its page loads forever and its control stays blocked. */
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

static int connect_player(mzt_ipc *ipc) {
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(ipc, pair[0]));
    answer(pair[1], ipc, request_id(pair[1], ipc, "hello"),
           "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true");
    CHECK(mzt_ipc_get_state(ipc)->hello_done);
    return pair[1];
}

int main(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int peer = connect_player(ipc);
    CHECK(mzt_ipc_fetch_library_tracks(ipc, "album_artist", "", "", "", "title", "asc", 0, 512));
    CHECK(mzt_ipc_fetch_library_artists(ipc, "album_artist", "", "name", "asc", 0, 0));
    CHECK(mzt_ipc_fetch_history(ipc, 0, 200, "", NULL, 0U));
    CHECK(mzt_ipc_search_v2(ipc, "example song", true, 0, 200));
    CHECK(mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_MPD, "library-mpd", "{}"));
    CHECK(st->lib_tracks_loading && st->lib_artists_loading && st->search_pending);
    CHECK(st->history_read == MZT_READ_LOADING);

    mzt_ipc_smoke_advance_expiry(ipc, 119000.0);
    for (int i = 0; i < 4; ++i) (void)mzt_ipc_poll(ipc, 0);
    CHECK(st->lib_tracks_loading && st->search_pending);

    mzt_ipc_smoke_advance_expiry(ipc, 121000.0);
    for (int i = 0; i < 4; ++i) (void)mzt_ipc_poll(ipc, 0);
    CHECK(!st->lib_tracks_loading);
    CHECK(!st->lib_artists_loading);
    CHECK(!st->search_pending);
    CHECK(st->history_read == MZT_READ_ERROR);
    CHECK(st->read_failures[MZT_READ_SCOPE_HISTORY].message[0] != '\0');
    CHECK(!st->workflows[MZT_WORKFLOW_MPD].pending);
    CHECK(st->notice_is_error);

    close(peer);
    mzt_ipc_destroy(ipc);
    return 0;
}
