#include "ipc.h"
#include "ui_internal.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "page retry line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_ipc *ipc;
static mzt_ui *ui;
static int peer = -1;

/* Runs one pass of the window and returns the request for this command, or 0. */
static unsigned long long request(double now_ms, const char *command, int offset) {
    static char sent[1 << 18];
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
    char name[96], page[48];
    snprintf(name, sizeof(name), "\"command\":\"%s\"", command);
    snprintf(page, sizeof(page), "\"offset\":%d,", offset);
    for (char *line = strtok(sent, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        unsigned long long id = 0ULL;
        if (strstr(line, name) && strstr(line, page) && sscanf(line, "{\"request_id\":%llu", &id) == 1) return id;
    }
    return 0ULL;
}

static void answer(unsigned long long id, const char *fields) {
    CHECK(dprintf(peer, "{\"request_id\":%llu,%s}\n", id, fields) > 0);
    CHECK(mzt_ipc_poll(ipc, 100));
}

static void refuse(unsigned long long id) {
    answer(id, "\"ok\":false,\"error\":\"The library is busy.\",\"code\":\"library-busy\"");
}

/* The list shows its last loaded row, so the next page is wanted. */
static void show_last_row(int index) {
    ui->vis_rows[0] = (mzt_visible_row_meta){.global_index = index};
    ui->vis_row_count = 1;
}

static void check_retry(const char *command, double now_ms, int offset) {
    unsigned long long id = request(now_ms, command, offset);
    CHECK(id);
    refuse(id);
    CHECK(!request(now_ms + 1000.0, command, offset));
    id = request(now_ms + 3000.0, command, offset);
    if (!id) {
        fprintf(stderr, "%s: the page after row %d is never requested again\n", command, offset);
        abort();
    }
    /* Each further refusal waits longer. */
    refuse(id);
    CHECK(!request(now_ms + 6000.0, command, offset));
    id = request(now_ms + 8000.0, command, offset);
    CHECK(id);
    CHECK(!request(now_ms + 100000.0, command, offset));
    refuse(id);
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
    if (ui->vis_row_cap < 1) {
        ui->vis_rows = calloc(1U, sizeof(*ui->vis_rows));
        CHECK(ui->vis_rows);
        ui->vis_row_cap = 1;
    }

    int fd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    peer = fd[1];
    CHECK(mzt_ipc_attach_socket(ipc, fd[0]));
    unsigned long long id = request(0.0, "hello", 0);
    answer(1ULL, "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,\"store_generation\":\"one\"");
    CHECK(id == 0ULL && mzt_ipc_get_state(ipc)->multiplexed_requests);

    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    id = request(1000.0, "library-tracks", 0);
    CHECK(id);
    answer(id, "\"ok\":true,\"total_count\":600,\"tracks\":[{\"title\":\"One\",\"path\":\"/a/1.flac\"},"
               "{\"title\":\"Two\",\"path\":\"/a/2.flac\"}]");
    CHECK(mzt_ipc_get_state(ipc)->lib_track_count == 2U);
    show_last_row(1);
    check_retry("library-tracks", 2000.0, 2);

    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    (void)p6_text_input_set_text(&ui->search_input, "invented");
    ui->vis_row_count = 0;
    id = request(200000.0, "search-query", 0);
    CHECK(id);
    answer(id, "\"ok\":true,\"total_matches\":600,\"has_more\":true,"
               "\"results\":[{\"track\":{\"title\":\"One\",\"path\":\"/a/1.flac\"}}]");
    CHECK(mzt_ipc_get_state(ipc)->search_hit_count == 1U);
    show_last_row(0);
    check_retry("search-query", 201000.0, 1);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    return 0;
}
