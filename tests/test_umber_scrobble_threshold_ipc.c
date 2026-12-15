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

static int connect_peer(mzt_ipc *ipc, const char *hello_body) {
    int pair[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(ipc, pair[0]));
    char wire[4096];
    CHECK(peer_drain_raw(pair[1], ipc, wire, sizeof(wire)));
    mzt_json *hello = peer_find_command(wire, "hello");
    CHECK(hello != NULL);
    uint64_t hello_id = mzt_json_u64(mzt_json_get(hello, "request_id"), 0ULL);
    mzt_json_free(hello);
    CHECK(hello_id > 0ULL);
    CHECK(peer_reply(pair[1], ipc, hello_id, hello_body));
    (void)peer_drain_raw(pair[1], ipc, wire, sizeof(wire));
    return pair[1];
}

int main(void) {
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(st != NULL);

    /* Initial defaults match runtime: 50% and 240s. */
    CHECK(st->scrobble_percent == 50);
    CHECK(st->scrobble_min_secs == 240);
    CHECK(!st->scrobble_threshold_pending);
    CHECK(!st->scrobble_threshold_unsupported);

    /* Disconnected refusal. */
    CHECK(!mzt_ipc_scrobblers_set_threshold(ipc, 75, 120));
    CHECK(st->scrobbler_notice_is_error);
    CHECK(st->scrobble_percent == 50 && st->scrobble_min_secs == 240);

    /* Demo defaults match runtime (50%, 240s), valid edits apply locally, invalids rejected. */
    mzt_ipc_load_demo_fixture(ipc);
    CHECK(st->scrobble_percent == 50);
    CHECK(st->scrobble_min_secs == 240);
    CHECK(!st->scrobble_threshold_unsupported);
    CHECK(mzt_ipc_scrobblers_set_threshold(ipc, 80, 120));
    CHECK(st->scrobble_percent == 80 && st->scrobble_min_secs == 120);
    CHECK(!st->scrobbler_notice_is_error);
    CHECK(!mzt_ipc_scrobblers_set_threshold(ipc, 0, 120));
    CHECK(!mzt_ipc_scrobblers_set_threshold(ipc, 101, 120));
    CHECK(!mzt_ipc_scrobblers_set_threshold(ipc, 50, 0));
    CHECK(!mzt_ipc_scrobblers_set_threshold(ipc, 50, 3601));
    CHECK(st->scrobble_percent == 80 && st->scrobble_min_secs == 120);
    CHECK(st->scrobbler_notice_is_error);

    /* Old-runtime refusal via v2_capabilities omitting scrobble-threshold. */
    mzt_ipc_destroy(ipc);
    ipc = mzt_ipc_create();
    st = mzt_ipc_get_state(ipc);
    int peer = connect_peer(ipc,
        "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,"
        "\"v2_capabilities\":[\"scrobble\",\"history\"]");
    CHECK(st->scrobble_threshold_unsupported);
    char wire[4096];
    CHECK(!mzt_ipc_scrobblers_set_threshold(ipc, 60, 180));
    CHECK(!peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    CHECK(st->scrobbler_notice_is_error);
    CHECK(!st->scrobble_threshold_pending);
    CHECK(st->scrobble_percent == 50 && st->scrobble_min_secs == 240);
    close(peer);

    /* Old-runtime refusal when hello omits v2_capabilities and runtime answers unknown command. */
    mzt_ipc_destroy(ipc);
    ipc = mzt_ipc_create();
    st = mzt_ipc_get_state(ipc);
    peer = connect_peer(ipc, "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true");
    CHECK(!st->scrobble_threshold_unsupported);
    CHECK(mzt_ipc_scrobblers_set_threshold(ipc, 60, 180));
    CHECK(st->scrobble_threshold_pending);
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    mzt_json *req = peer_find_command(wire, "scrobblers-set-threshold");
    CHECK(req != NULL);
    uint64_t req_id = mzt_json_u64(mzt_json_get(req, "request_id"), 0ULL);
    mzt_json_free(req);
    CHECK(peer_reply(peer, ipc, req_id,
                     "\"ok\":false,\"error\":\"unknown command \\\"scrobblers-set-threshold\\\"\""));
    CHECK(!st->scrobble_threshold_pending);
    CHECK(st->scrobble_threshold_unsupported);
    CHECK(st->scrobbler_notice_is_error);
    CHECK(st->scrobble_percent == 50 && st->scrobble_min_secs == 240);
    (void)peer_drain_raw(peer, ipc, wire, sizeof(wire));
    /* Subsequent call refuses locally without wire traffic. */
    CHECK(!mzt_ipc_scrobblers_set_threshold(ipc, 60, 180));
    CHECK(!peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    close(peer);
    (void)mzt_ipc_poll(ipc, 5);

    /* Reconnect to upgraded runtime: clears unsupported flag, sends wire args, confirms, refreshes. */
    peer = connect_peer(ipc,
        "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,"
        "\"v2_capabilities\":[\"scrobble\",\"scrobble-threshold\"]");
    CHECK(!st->scrobble_threshold_unsupported);
    CHECK(st->scrobble_percent == 50 && st->scrobble_min_secs == 240);

    CHECK(mzt_ipc_scrobblers_set_threshold(ipc, 65, 180));
    CHECK(st->scrobble_threshold_pending);
    /* No optimistic mutation before runtime confirmation. */
    CHECK(st->scrobble_percent == 50 && st->scrobble_min_secs == 240);
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    req = peer_find_command(wire, "scrobblers-set-threshold");
    CHECK(req != NULL);
    const mzt_json *args = mzt_json_get(req, "args");
    CHECK(mzt_json_i64(mzt_json_get(args, "scrobble_percent"), 0) == 65);
    CHECK(mzt_json_i64(mzt_json_get(args, "scrobble_min_secs"), 0) == 180);
    req_id = mzt_json_u64(mzt_json_get(req, "request_id"), 0ULL);
    mzt_json_free(req);

    CHECK(peer_reply(peer, ipc, req_id, "\"ok\":true,\"scrobble_percent\":65,\"scrobble_min_secs\":180"));
    CHECK(!st->scrobble_threshold_pending);
    CHECK(!st->scrobbler_notice_is_error);
    CHECK(st->scrobble_percent == 65 && st->scrobble_min_secs == 180);

    /* Authoritative status refresh is scheduled automatically. */
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    mzt_json *status_req = peer_find_command(wire, "scrobblers-status");
    CHECK(status_req != NULL);
    uint64_t status_id = mzt_json_u64(mzt_json_get(status_req, "request_id"), 0ULL);
    mzt_json_free(status_req);
    CHECK(peer_reply(peer, ipc, status_id,
                     "\"ok\":true,\"offline\":false,\"scrobble_percent\":65,\"scrobble_min_secs\":180,\"destinations\":[]"));
    CHECK(st->scrobble_percent == 65 && st->scrobble_min_secs == 180);

    /* Domain push event updates threshold immediately. */
    CHECK(peer_send_line(peer, ipc,
        "{\"type\":\"delta\",\"domain\":\"scrobble\",\"changed_keys\":[\"threshold\"],"
        "\"scrobble_percent\":35,\"scrobble_min_secs\":90}"));
    CHECK(st->scrobble_percent == 35 && st->scrobble_min_secs == 90);

    /* Storage refusal does not mutate threshold and surfaces error notice. */
    CHECK(mzt_ipc_scrobblers_set_threshold(ipc, 90, 300));
    CHECK(st->scrobble_threshold_pending);
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    req = peer_find_command(wire, "scrobblers-set-threshold");
    CHECK(req != NULL);
    req_id = mzt_json_u64(mzt_json_get(req, "request_id"), 0ULL);
    mzt_json_free(req);
    CHECK(peer_reply(peer, ipc, req_id,
                     "\"ok\":false,\"code\":\"storage-error\",\"error\":\"Disk full\""));
    CHECK(!st->scrobble_threshold_pending);
    CHECK(st->scrobbler_notice_is_error);
    CHECK(strstr(st->scrobbler_notice, "Disk full") != NULL);
    CHECK(st->scrobble_percent == 35 && st->scrobble_min_secs == 90);
    (void)peer_drain_raw(peer, ipc, wire, sizeof(wire));

    /* Back-to-back calls supersede the earlier request so a late reply cannot overwrite newer state. */
    CHECK(mzt_ipc_scrobblers_set_threshold(ipc, 20, 60));
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    req = peer_find_command(wire, "scrobblers-set-threshold");
    CHECK(req != NULL);
    uint64_t first_id = mzt_json_u64(mzt_json_get(req, "request_id"), 0ULL);
    mzt_json_free(req);
    CHECK(mzt_ipc_scrobblers_set_threshold(ipc, 70, 150));
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    req = peer_find_command(wire, "scrobblers-set-threshold");
    CHECK(req != NULL);
    uint64_t second_id = mzt_json_u64(mzt_json_get(req, "request_id"), 0ULL);
    mzt_json_free(req);
    CHECK(second_id != first_id);
    CHECK(peer_reply(peer, ipc, second_id, "\"ok\":true,\"scrobble_percent\":70,\"scrobble_min_secs\":150"));
    CHECK(peer_reply(peer, ipc, first_id, "\"ok\":true,\"scrobble_percent\":20,\"scrobble_min_secs\":60"));
    CHECK(!st->scrobble_threshold_pending);
    CHECK(!st->scrobbler_notice_is_error);
    CHECK(st->scrobble_percent == 70 && st->scrobble_min_secs == 150);
    (void)peer_drain_raw(peer, ipc, wire, sizeof(wire));

    /* Mismatched acknowledgement refuses to apply unconfirmed values. */
    CHECK(mzt_ipc_scrobblers_set_threshold(ipc, 55, 110));
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    req = peer_find_command(wire, "scrobblers-set-threshold");
    CHECK(req != NULL);
    req_id = mzt_json_u64(mzt_json_get(req, "request_id"), 0ULL);
    mzt_json_free(req);
    CHECK(peer_reply(peer, ipc, req_id, "\"ok\":true,\"scrobble_percent\":99,\"scrobble_min_secs\":110"));
    CHECK(!st->scrobble_threshold_pending);
    CHECK(st->scrobbler_notice_is_error);
    CHECK(st->scrobble_percent == 70 && st->scrobble_min_secs == 150);
    (void)peer_drain_raw(peer, ipc, wire, sizeof(wire));

    /* Disconnect mid-flight clears pending state with notice, and reconnect recovers cleanly. */
    CHECK(mzt_ipc_scrobblers_set_threshold(ipc, 45, 200));
    CHECK(st->scrobble_threshold_pending);
    (void)peer_drain_raw(peer, ipc, wire, sizeof(wire));
    close(peer);
    (void)mzt_ipc_poll(ipc, 5);
    CHECK(!st->scrobble_threshold_pending);
    CHECK(st->scrobbler_notice_is_error);
    CHECK(st->scrobble_percent == 70 && st->scrobble_min_secs == 150);

    peer = connect_peer(ipc,
        "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,"
        "\"v2_capabilities\":[\"scrobble\",\"scrobble-threshold\"]");
    CHECK(mzt_ipc_fetch_scrobblers(ipc));
    CHECK(peer_drain_raw(peer, ipc, wire, sizeof(wire)));
    status_req = peer_find_command(wire, "scrobblers-status");
    CHECK(status_req != NULL);
    status_id = mzt_json_u64(mzt_json_get(status_req, "request_id"), 0ULL);
    mzt_json_free(status_req);
    CHECK(peer_reply(peer, ipc, status_id,
                     "\"ok\":true,\"offline\":false,\"scrobble_percent\":45,\"scrobble_min_secs\":200,\"destinations\":[]"));
    CHECK(st->scrobble_percent == 45 && st->scrobble_min_secs == 200);

    close(peer);
    mzt_ipc_destroy(ipc);
    return 0;
}
