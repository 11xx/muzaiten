#include "ipc.h"
#include "ui_internal.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "reconnect line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_ipc *ipc;
static mzt_ui *ui;
static int peer = -1;
static char sent[1 << 18];

static void connect_runtime(void) {
    int fd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    peer = fd[1];
    CHECK(mzt_ipc_attach_socket(ipc, fd[0]));
    static const char hello[] = "{\"request_id\":%llu,\"ok\":true,\"protocol_version\":2,"
                                "\"multiplexed_requests\":true,\"store_generation\":\"one\"}\n";
    char line[8192];
    ssize_t n = recv(peer, line, sizeof(line) - 1U, 0);
    CHECK(n > 0);
    line[n] = '\0';
    unsigned long long id = 0ULL;
    CHECK(strstr(line, "\"command\":\"hello\"") && sscanf(line, "{\"request_id\":%llu", &id) == 1);
    CHECK(dprintf(peer, hello, id) > 0);
    (void)mzt_ipc_poll(ipc, 100);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(st->hello_done && st->protocol_version == 2 && st->multiplexed_requests);
}

static void lose_runtime(void) {
    close(peer);
    for (int i = 0; i < 20 && mzt_ipc_get_state(ipc)->conn == MZT_CONN_CONNECTED; ++i) (void)mzt_ipc_poll(ipc, 10);
    CHECK(mzt_ipc_get_state(ipc)->conn != MZT_CONN_CONNECTED);
}

/* Everything the window asks for in one pass. */
static void requests(double now_ms) {
    mzt_ui_sync_live_ipc(ui, ipc, now_ms);
    (void)mzt_ipc_poll(ipc, 0);
    size_t used = 0U;
    struct pollfd pfd = {.fd = peer, .events = POLLIN};
    while (poll(&pfd, 1, 20) > 0) {
        ssize_t n = recv(peer, sent + used, sizeof(sent) - used - 1U, MSG_DONTWAIT);
        CHECK(n > 0);
        used += (size_t)n;
    }
    sent[used] = '\0';
}

static bool asked(const char *command) {
    char text[96];
    snprintf(text, sizeof(text), "\"command\":\"%s\"", command);
    return strstr(sent, text) != NULL;
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, &paths, 0,
                                                 why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    CHECK(ui && ipc);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);

    connect_runtime();
    requests(1000.0);
    CHECK(asked("library-tracks") && asked("library-artists") && asked("library-albums"));
    requests(2000.0);
    CHECK(!asked("library-tracks"));

    /* The runtime goes away before it answers, and its successor sends no library event. */
    lose_runtime();
    connect_runtime();
    requests(3000.0);
    if (!asked("library-tracks") || !asked("library-artists") || !asked("library-albums")) {
        fprintf(stderr, "the library was not requested again after a reconnect\n");
        abort();
    }
    requests(4000.0);
    CHECK(!asked("library-tracks"));

    /* A search without an answer is asked again too, also when another view was open. */
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    (void)p6_text_input_set_text(&ui->search_input, "invented");
    requests(5000.0);
    CHECK(asked("search-query"));
    lose_runtime();
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    connect_runtime();
    requests(6000.0);
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    requests(7000.0);
    if (!asked("search-query")) {
        fprintf(stderr, "the search was not sent again after a reconnect\n");
        abort();
    }
    requests(8000.0);
    CHECK(!asked("search-query"));

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    return 0;
}
