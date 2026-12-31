/* A finished connection test is acknowledged with "ok" whether the service
 * accepted the login or not. The listener has to see the result itself. */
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
    int n = snprintf(line, sizeof(line), "{\"request_id\":%llu,\"ok\":true,%s}\n", (unsigned long long)id, body);
    CHECK(n > 0 && (size_t)n < sizeof(line));
    CHECK(send(peer, line, (size_t)n, MSG_NOSIGNAL) == n);
    for (int i = 0; i < 4; ++i) (void)mzt_ipc_poll(ipc, 5);
}

int main(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(ipc, pair[0]));
    answer(pair[1], ipc, request_id(pair[1], ipc, "hello"), "\"protocol_version\":2,\"multiplexed_requests\":true");
    CHECK(mzt_ipc_fetch_scrobblers(ipc));
    answer(pair[1], ipc, request_id(pair[1], ipc, "scrobblers-status"),
           "\"offline\":false,\"destinations\":[{\"id\":\"lb\",\"name\":\"Example\",\"kind\":\"listenbrainz\","
           "\"enabled\":true,\"authenticated\":false,\"queued_count\":0}]");
    CHECK(st->scrobbler_count == 1U && !st->scrobblers[0].authenticated);

    CHECK(mzt_ipc_scrobbler_test(ipc, "lb"));
    answer(pair[1], ipc, request_id(pair[1], ipc, "scrobbler-test"),
           "\"id\":\"lb\",\"passed\":false,\"message\":\"Token rejected by server.\"");
    CHECK(strcmp(st->scrobbler_notice, "Token rejected by server.") == 0);
    CHECK(st->scrobbler_notice_is_error);
    CHECK(!st->scrobblers[0].authenticated);
    CHECK(strcmp(st->scrobblers[0].last_error, "Token rejected by server.") == 0);

    CHECK(mzt_ipc_scrobbler_test(ipc, "lb"));
    answer(pair[1], ipc, request_id(pair[1], ipc, "scrobbler-test"),
           "\"id\":\"lb\",\"passed\":true,\"username\":\"listener\",\"message\":\"Connected as listener\"");
    CHECK(!st->scrobbler_notice_is_error);
    CHECK(st->scrobblers[0].authenticated && st->scrobblers[0].last_error[0] == '\0');
    CHECK(strcmp(st->scrobblers[0].username, "listener") == 0);

    close(pair[1]);
    mzt_ipc_destroy(ipc);
    return 0;
}
