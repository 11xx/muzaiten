#include "ipc.h"
#include "ui_internal.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "library selection line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_ipc *ipc;
static mzt_ui *ui;
static mzt_renderer *renderer;
static int peer = -1;
static char sent[1 << 18];
static char list[1 << 20];
static double now_ms = 1000.0;
static const char *step = "the start";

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
    (void)mzt_ipc_poll(ipc, 0);
    while (poll(&pfd, 1, 20) > 0) {
        ssize_t n = recv(peer, sent + used, sizeof(sent) - used - 1U, MSG_DONTWAIT);
        CHECK(n > 0);
        used += (size_t)n;
    }
    sent[used] = '\0';
}

static void answer(unsigned long long id, const char *result) {
    CHECK(id != 0ULL);
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":true,%s}\n", id, result) > 0);
    (void)mzt_ipc_poll(ipc, 100);
}

/* One pass of the window: its requests, then the picture. */
static void pass(void) {
    umber_frame frame = {0};
    now_ms += 20000.0;
    mzt_ui_sync_live_ipc(ui, ipc, now_ms);
    receive();
    CHECK(mzt_ui_build_frame(ui, 1280, 800, mzt_ipc_get_state(ipc), renderer, &frame));
}

/* Each letter is a song. The rows start at offset, in a table of total songs. */
static void answer_tracks(const char *songs, int offset, int total) {
    size_t used = (size_t)snprintf(list, sizeof(list), "\"offset\":%d,\"total_count\":%d,\"revision\":1,\"tracks\":[",
                                   offset, total);
    for (const char *c = songs; *c; ++c)
        used += (size_t)snprintf(list + used, sizeof(list) - used,
                                 "%s{\"path\":\"/invented/%c.flac\",\"title\":\"Song %c\",\"artist\":\"Quartet\","
                                 "\"album\":\"First\",\"duration_ms\":60000}", c == songs ? "" : ",", *c, *c);
    snprintf(list + used, sizeof(list) - used, "]");
    if (request_id("library-tracks") == 0ULL) {
        fprintf(stderr, "after %s the table was not requested\n", step);
        abort();
    }
    answer(request_id("library-tracks"), list);
    if (request_id("library-artists") != 0ULL)
        answer(request_id("library-artists"), "\"offset\":0,\"total_count\":0,\"artists\":[]");
    if (request_id("library-albums") != 0ULL)
        answer(request_id("library-albums"), "\"offset\":0,\"total_count\":0,\"albums\":[]");
}

static void table(const char *songs) {
    answer_tracks(songs, 0, (int)strlen(songs));
    pass();
}

static void library_changed(void) {
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"library\"]}\n") > 0);
    (void)mzt_ipc_poll(ipc, 100);
    pass();
}

static char song(int row) {
    if (row < 0) return '-';
    if (row >= ui->catalog.filtered_count) return '?';
    const char *path = ui->catalog.tracks[ui->catalog.filtered_indices[row]].path;
    return path[strlen("/invented/")];
}

static void expect(const char *marked, char selected, char focused) {
    char got[64] = "";
    for (int i = 0; i < ui->selected_row_count; ++i) got[i] = song(ui->selected_rows[i]);
    if (strcmp(got, marked) != 0 || song(ui->selected_row) != selected || song(ui->focused_row) != focused) {
        fprintf(stderr, "after %s the selection is \"%s\" with %c selected and %c focused, not \"%s\" with %c and %c\n",
                step, got, song(ui->selected_row), song(ui->focused_row), marked, selected, focused);
        abort();
    }
}

static void press(SDL_Keycode key) {
    SDL_Event down = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .down = true}};
    SDL_Event up = {.key = {.type = SDL_EVENT_KEY_UP, .key = key}};
    (void)mzt_ui_handle_event(ui, &down, ipc, NULL);
    (void)mzt_ui_handle_event(ui, &up, ipc, NULL);
    receive();
}

static void connect_runtime(void) {
    int fd[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    peer = fd[1];
    CHECK(mzt_ipc_attach_socket(ipc, fd[0]));
    receive();
    answer(request_id("hello"), "\"protocol_version\":2,\"multiplexed_requests\":true,\"store_generation\":\"one\"");
}

int main(void) {
    mzt_paths paths;
    char why[512] = "";
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    CHECK(ui && ipc);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->lib_focus_panel = MZT_LP_TRACKS;
    connect_runtime();
    pass();
    table("BCDE");

    step = "a scan that adds a song";
    mzt_sel_set_single(ui, 1);
    pass();
    library_changed();
    table("ABCDE");
    expect("C", 'C', 'C');
    press(SDLK_SPACE);
    if (strstr(sent, "/invented/C.flac") == NULL || strstr(sent, "/invented/B.flac") != NULL) {
        fprintf(stderr, "Space acts on another song than the selected one\n");
        abort();
    }

    step = "a sort";
    ui->track_sort_col = COL_KIND_TITLE;
    ui->track_sort_desc = true;
    pass();
    expect("C", 'C', 'C');
    table("EDCBA");
    expect("C", 'C', 'C');

    step = "a sort of several marked songs";
    mzt_sel_set_single(ui, 0);
    mzt_sel_toggle(ui, 3);
    mzt_sel_toggle(ui, 1);
    pass();
    expect("EBD", 'D', 'D');
    ui->track_sort_desc = false;
    pass();
    table("ABCDE");
    expect("EBD", 'D', 'D');
    CHECK(song(ui->selection_anchor_row) == 'E');

    step = "a scan that removes a marked song";
    library_changed();
    table("ACDE");
    expect("ED", 'D', 'D');

    step = "a scan that removes the focused song";
    library_changed();
    table("ACE");
    expect("E", 'E', 'E');

    step = "a filter";
    (void)p6_text_input_set_text(&ui->filter_tracks_input, "invented");
    pass();
    table("CE");
    expect("E", 'E', 'E');
    (void)p6_text_input_set_text(&ui->filter_tracks_input, "");
    pass();
    table("ACE");
    expect("E", 'E', 'E');

    step = "a scan that removes every selected song";
    library_changed();
    table("AC");
    expect("", '-', '-');
    library_changed();
    table("ACE");
    expect("", '-', '-');

    step = "a table that comes in pages";
    mzt_sel_set_single(ui, 1);
    mzt_sel_toggle(ui, 2);
    pass();
    expect("CE", 'E', 'E');
    library_changed();
    answer_tracks("AB", 0, 6);
    pass();
    expect("", '-', '-');
    if (request_id("library-tracks") == 0ULL) {
        fprintf(stderr, "the page with the selected songs was not requested\n");
        abort();
    }
    answer_tracks("CD", 2, 6);
    pass();
    expect("C", 'C', 'C');
    answer_tracks("EF", 4, 6);
    pass();
    expect("CE", 'E', 'E');

    step = "a new selection while pages are missing";
    library_changed();
    answer_tracks("AB", 0, 6);
    pass();
    mzt_sel_set_single(ui, 0);
    answer_tracks("CDEF", 2, 6);
    pass();
    expect("A", 'A', 'A');

    step = "a clear while pages are missing";
    mzt_sel_set_single(ui, 4);
    pass();
    library_changed();
    answer_tracks("AB", 0, 6);
    pass();
    mzt_sel_clear(ui);
    answer_tracks("CDEF", 2, 6);
    pass();
    expect("", '-', '-');

    step = "a reconnect";
    mzt_sel_set_single(ui, 2);
    mzt_sel_toggle(ui, 4);
    pass();
    close(peer);
    for (int i = 0; i < 20 && mzt_ipc_get_state(ipc)->conn == MZT_CONN_CONNECTED; ++i) (void)mzt_ipc_poll(ipc, 10);
    CHECK(mzt_ipc_get_state(ipc)->conn != MZT_CONN_CONNECTED);
    {
        umber_frame frame = {0};
        mzt_ui_sync_live_ipc(ui, ipc, now_ms);
        CHECK(mzt_ui_build_frame(ui, 1280, 800, mzt_ipc_get_state(ipc), renderer, &frame));
    }
    expect("", '-', '-');
    connect_runtime();
    pass();
    if (request_id("library-tracks") == 0ULL) library_changed();
    table("XABDEC");
    expect("CE", 'E', 'E');

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    return 0;
}
