#include "ipc.h"
#include "json.h"

#include <errno.h>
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

static bool peer_drain_raw(int peer, mzt_ipc *ipc, char *out, size_t out_cap) {
    if (out != NULL && out_cap > 0U) out[0] = '\0';
    size_t used = 0U;
    for (int iter = 0; iter < 8; ++iter) {
        (void)mzt_ipc_poll(ipc, 0);
        struct pollfd pfd = {.fd = peer, .events = POLLIN};
        if (poll(&pfd, 1, 5) <= 0) break;
        char chunk[1024];
        ssize_t n = recv(peer, chunk, sizeof(chunk) - 1U, MSG_DONTWAIT);
        if (n <= 0) break;
        if (out != NULL && out_cap > 1U) {
            size_t avail = out_cap - 1U - used;
            size_t copy = (size_t)n < avail ? (size_t)n : avail;
            memcpy(out + used, chunk, copy);
            used += copy;
            out[used] = '\0';
        }
    }
    return used > 0U;
}

static mzt_json *peer_find_command(const char *wire, const char *command) {
    if (wire == NULL || command == NULL) return NULL;
    const char *line = wire;
    while (*line != '\0') {
        const char *nl = strchr(line, '\n');
        size_t len = nl != NULL ? (size_t)(nl - line) : strlen(line);
        if (len > 0U) {
            mzt_json *obj = mzt_json_parse(line, len);
            if (obj != NULL) {
                const char *cmd = mzt_json_str(mzt_json_get(obj, "command"), "");
                if (strcmp(cmd, command) == 0) return obj;
                mzt_json_free(obj);
            }
        }
        if (nl == NULL) break;
        line = nl + 1;
    }
    return NULL;
}

static bool peer_send_line(int peer, mzt_ipc *ipc, const char *line) {
    size_t len = strlen(line);
    if (send(peer, line, len, MSG_NOSIGNAL) != (ssize_t)len) return false;
    if (send(peer, "\n", 1U, MSG_NOSIGNAL) != 1) return false;
    for (int i = 0; i < 6; ++i) {
        (void)mzt_ipc_poll(ipc, 5);
    }
    return true;
}

static bool peer_reply(int peer, mzt_ipc *ipc, uint64_t req_id, const char *body) {
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "{\"request_id\":%llu,%s}", (unsigned long long)req_id, body);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;
    return peer_send_line(peer, ipc, buf);
}

/* Answers every request on the wire with an empty success. */
static void answer_all(int peer, mzt_ipc *ipc, const char *wire) {
    for (const char *line = wire; *line;) {
        const char *nl = strchr(line, '\n');
        const size_t len = nl ? (size_t)(nl - line) : strlen(line);
        mzt_json *request = mzt_json_parse(line, len);
        const uint64_t id = mzt_json_u64(mzt_json_get(request, "request_id"), 0ULL);
        const char *command = mzt_json_str(mzt_json_get(request, "command"), "");
        const char *body = !strcmp(command, "hello")
                               ? "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true"
                         : !strcmp(command, "status")    ? "\"ok\":true,\"playback\":{\"state\":\"stopped\"}"
                         : !strcmp(command, "subscribe") ? "\"ok\":true,\"subscribed\":true"
                         : strstr(command, "queue")      ? "\"ok\":true,\"tracks\":[],\"count\":0,\"total\":0,\"offset\":0"
                                                         : "\"ok\":true";
        if (id) CHECK(peer_reply(peer, ipc, id, body));
        mzt_json_free(request);
        if (!nl) break;
        line = nl + 1;
    }
}

static int connect_peer(mzt_ipc *ipc) {
    int pair[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(ipc, pair[0]));
    char wire[65536];
    while (peer_drain_raw(pair[1], ipc, wire, sizeof(wire))) answer_all(pair[1], ipc, wire);
    return pair[1];
}

int main(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    CHECK(!mzt_ipc_player_silent(ipc));
    int peer = connect_peer(ipc);
    char wire[65536];
    CHECK(mzt_ipc_handshake_ready(mzt_ipc_get_state(ipc)));
    CHECK(!mzt_ipc_player_silent(ipc));

    /* A quiet player that owes nothing is not silent. */
    mzt_ipc_smoke_advance_expiry(ipc, 60000.0);
    CHECK(!mzt_ipc_player_silent(ipc));
    CHECK(!peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    mzt_ipc_smoke_advance_expiry(ipc, 0.0);

    /* A request without an answer leads to one more question. */
    CHECK(mzt_ipc_fetch_scrobblers(ipc));
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    CHECK(!mzt_ipc_player_silent(ipc));
    CHECK(!peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    mzt_ipc_smoke_advance_expiry(ipc, 2500.0);
    CHECK(!mzt_ipc_player_silent(ipc));
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    mzt_json *probe = peer_find_command(wire, "status");
    CHECK(probe != NULL);
    const uint64_t probe_id = mzt_json_u64(mzt_json_get(probe, "request_id"), 0ULL);
    mzt_json_free(probe);

    /* One slow answer is fine as long as the player answers the question. */
    mzt_ipc_smoke_advance_expiry(ipc, 0.0);
    CHECK(peer_reply(peer, ipc, probe_id, "\"ok\":true,\"playback\":{\"state\":\"stopped\"}"));
    CHECK(!mzt_ipc_player_silent(ipc));

    /* Silence after the question counts, and any sign of life ends it. */
    mzt_ipc_smoke_advance_expiry(ipc, 10000.0);
    CHECK(!mzt_ipc_player_silent(ipc));
    mzt_ipc_smoke_advance_expiry(ipc, 12000.0);
    CHECK(!mzt_ipc_player_silent(ipc));
    mzt_ipc_smoke_advance_expiry(ipc, 14000.0);
    CHECK(mzt_ipc_player_silent(ipc));
    CHECK(mzt_ipc_player_silent(ipc));
    mzt_ipc_smoke_advance_expiry(ipc, 0.0);
    CHECK(peer_send_line(peer, ipc, "{\"event\":\"none\"}"));
    CHECK(!mzt_ipc_player_silent(ipc));

    /* A lost connection has a notice of its own. */
    close(peer);
    (void)mzt_ipc_poll(ipc, 5);
    mzt_ipc_smoke_advance_expiry(ipc, 60000.0);
    CHECK(!mzt_ipc_player_silent(ipc));
    mzt_ipc_destroy(ipc);
    return 0;
}
