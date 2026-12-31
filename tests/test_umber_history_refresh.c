#include "ipc.h"
#include "ui_internal.h"

#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "history refresh line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

enum { LISTENS = 700 };

static mzt_ipc *ipc;
static mzt_ui *ui;
static mzt_renderer *renderer;
static int peer = -1;
static int newest = LISTENS; /* Listens have the ids 1 to newest, the latest first. */
static double now_ms = 1000.0;

static void history_page(unsigned long long id, int offset, int limit) {
    static char line[1 << 17];
    size_t used = (size_t)snprintf(line, sizeof(line), "{\"request_id\":%llu,\"ok\":true,\"offset\":%d,"
                                   "\"total_listens\":%d,\"has_more\":%s,\"rows\":[",
                                   id, offset, newest, offset + limit < newest ? "true" : "false");
    for (int row = offset; row < offset + limit && row < newest; ++row) {
        used += (size_t)snprintf(line + used, sizeof(line) - used,
                                 "%s{\"id\":%d,\"listened_at_secs\":%d,\"track\":{\"title\":\"Song %d\",\"path\":\"/a/%d\"}}",
                                 row == offset ? "" : ",", newest - row, 1000000 - row, newest - row, newest - row);
        CHECK(used < sizeof(line) - 256U);
    }
    used += (size_t)snprintf(line + used, sizeof(line) - used, "]}\n");
    CHECK(write(peer, line, used) == (ssize_t)used);
}

/* One turn of the window. The runtime answers History and leaves the rest open. */
static void turn(void) {
    static char sent[1 << 18];
    now_ms += 16.0;
    mzt_ui_sync_live_ipc(ui, ipc, now_ms);
    umber_frame frame = {0};
    CHECK(mzt_ui_build_frame(ui, 1000, 600, mzt_ipc_get_state(ipc), renderer, &frame));
    (void)mzt_ipc_poll(ipc, 0);
    size_t used = 0U;
    struct pollfd pfd = {.fd = peer, .events = POLLIN};
    while (poll(&pfd, 1, 0) > 0) {
        ssize_t n = recv(peer, sent + used, sizeof(sent) - used - 1U, MSG_DONTWAIT);
        CHECK(n > 0);
        used += (size_t)n;
    }
    sent[used] = '\0';
    for (char *line = strtok(sent, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        unsigned long long id = 0ULL;
        int offset = 0, limit = 0;
        const char *args = strstr(line, "\"command\":\"history-list\",\"args\":{");
        CHECK(sscanf(line, "{\"request_id\":%llu", &id) == 1);
        if (strstr(line, "\"command\":\"hello\"")) {
            CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true,"
                                "\"store_generation\":\"one\"}\n", id) > 0);
        } else if (args != NULL) {
            CHECK(sscanf(strchr(args, '{') + 1, "\"offset\":%d,\"limit\":%d", &offset, &limit) == 2);
            history_page(id, offset, limit);
        }
    }
    (void)mzt_ipc_poll(ipc, 0);
}

static int top_id(void) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    int height = ui->layout.history_row_height >= 18 ? ui->layout.history_row_height : 20;
    size_t row = (size_t)(ui->history_view.tabs[0].y / (double)height);
    return row < st->history_count ? (int)st->history_rows[row].id : 0;
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1000, 600, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    CHECK(ui && ipc);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
    int fd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    peer = fd[1];
    CHECK(mzt_ipc_attach_socket(ipc, fd[0]));

    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_history_pane *pane = &ui->history_view;
    for (int i = 0; i < 6; ++i) turn();
    CHECK(st->history_count == 200U);
    while (st->history_count < 600U) {
        pane->tabs[0].y = 1.0e6;
        for (int i = 0; i < 4; ++i) turn();
    }

    /* Read somewhere past the first page, with one listen selected. */
    int height = ui->layout.history_row_height >= 18 ? ui->layout.history_row_height : 20;
    pane->tabs[0].y = 420.0 * height;
    turn();
    CHECK(top_id() == LISTENS - 420);
    CHECK(ush_selection_click(pane->selection, 430U, st->history_count, USH_MOD_NONE) == USH_OK);

    /* A song ends and is added to the top. */
    ++newest;
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"scrobble\",\"changed_keys\":[\"history\"]}\n") > 0);
    for (int i = 0; i < 12; ++i) turn();
    CHECK((int)st->history_rows[0].id == newest);
    if (abs(top_id() - (LISTENS - 420)) > 2) {
        fprintf(stderr, "a new listen moved the list from listen %d to listen %d\n", LISTENS - 420, top_id());
        abort();
    }
    size_t focus = 0U;
    CHECK(ush_selection_count(pane->selection) == 1U && ush_selection_focus(pane->selection, &focus));
    CHECK((int)st->history_rows[focus].id == LISTENS - 430);

    /* The selection also returns when the list has been scrolled away from it. */
    pane->tabs[0].y = 0.0;
    turn();
    ++newest;
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"scrobble\",\"changed_keys\":[\"history\"]}\n") > 0);
    for (int i = 0; i < 12; ++i) turn();
    CHECK(pane->tabs[0].y < 1.0);
    CHECK(ush_selection_count(pane->selection) == 1U && ush_selection_focus(pane->selection, &focus));
    CHECK((int)st->history_rows[focus].id == LISTENS - 430);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    return 0;
}
