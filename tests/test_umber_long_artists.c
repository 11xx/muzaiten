#include "ipc.h"
#include "ui_internal.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "long artists line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_ipc *ipc;
static mzt_ui *ui;
static int peer = -1;
static char sent[1 << 18];

static unsigned long long request_id(const char *command) {
    char text[96];
    snprintf(text, sizeof(text), "\"command\":\"%s\"", command);
    const char *at = strstr(sent, text);
    unsigned long long id = 0ULL;
    if (at == NULL) return 0ULL;
    while (at > sent && at[-1] != '\n') --at;
    CHECK(sscanf(at, "{\"request_id\":%llu", &id) == 1);
    return id;
}

static void receive(void) {
    size_t used = 0U;
    struct pollfd pfd = {.fd = peer, .events = POLLIN};
    while (poll(&pfd, 1, 20) > 0) {
        ssize_t n = recv(peer, sent + used, sizeof(sent) - used - 1U, MSG_DONTWAIT);
        CHECK(n > 0);
        used += (size_t)n;
    }
    sent[used] = '\0';
}

/* Everything the window asks for in one pass. */
static void requests(double now_ms) {
    mzt_ui_sync_live_ipc(ui, ipc, now_ms);
    (void)mzt_ipc_poll(ipc, 0);
    receive();
}

static void answer(const char *command, const char *result) {
    unsigned long long id = request_id(command);
    CHECK(id != 0ULL);
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":true,%s}\n", id, result) > 0);
    (void)mzt_ipc_poll(ipc, 100);
}

int main(void) {
    /* The first and the last start alike, and only the longer ones are cut in the list. */
    static const int lengths[] = {60, 127, 128, 150, 190};
    enum { COUNT = sizeof(lengths) / sizeof(lengths[0]) };
    char names[COUNT][192], rows[4096] = "\"artists\":[", why[512] = "";
    for (int i = 0; i < COUNT; ++i) {
        for (int c = 0; c < lengths[i]; ++c) names[i][c] = "Invented Quartet; "[(c + i % 4) % 18];
        names[i][lengths[i] - 1] = (char)('A' + i);
        names[i][lengths[i]] = '\0';
        size_t used = strlen(rows);
        snprintf(rows + used, sizeof(rows) - used, "%s{\"id\":%d,\"name\":\"%s\",\"selection_key\":\"%s\",\"album_count\":1}",
                 i ? "," : "", i + 1, names[i], names[i]);
    }
    strcat(rows, "],\"total_count\":5,\"offset\":0,\"has_more\":false");

    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, &paths, 0,
                                                 why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    CHECK(ui && ipc);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);

    int fd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    peer = fd[1];
    CHECK(mzt_ipc_attach_socket(ipc, fd[0]));
    receive();
    answer("hello", "\"protocol_version\":2,\"multiplexed_requests\":true,\"store_generation\":\"one\"");
    requests(1000.0);
    answer("library-artists", rows);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(st->lib_artist_count == COUNT);
    cat_rebuild(&ui->catalog, st, ui->sidebar_tab, "", "");
    CHECK(ui->catalog.facet_count == COUNT);

    for (int i = 0; i < COUNT; ++i) {
        cat_copy(ui->selected_facet, sizeof(ui->selected_facet), ui->catalog.facets[i].label);
        requests(2000.0 + 1000.0 * i);
        char want[256];
        snprintf(want, sizeof(want), "\"%s\"", names[i]);
        if (request_id("library-albums") == 0ULL || strstr(sent, want) == NULL) {
            fprintf(stderr, "an artist of %d bytes was asked for by another name\n", lengths[i]);
            abort();
        }
        requests(2500.0 + 1000.0 * i);
        CHECK(request_id("library-albums") == 0ULL);
    }

    /* The choice comes back whole after a restart. */
    mzt_session_state saved = {0}, loaded;
    cat_copy(saved.selected_facet, sizeof(saved.selected_facet), names[4]);
    CHECK(mzt_session_save(&paths, &saved) && mzt_session_load(&paths, &loaded));
    CHECK(strcmp(loaded.selected_facet, names[4]) == 0);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    return 0;
}
