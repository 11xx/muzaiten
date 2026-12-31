/* Find track at source follows its queue row while the rest of the queue changes. */
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *state;
static int peer;

/* One letter per row. The row and its file keep that letter wherever they move. */
static void set_queue(const char *rows) {
    state->queue_count = strlen(rows);
    state->queue_total = (int)strlen(rows);
    state->queue_slice_offset = 0;
    state->queue_slice_revision = ++state->queue_revision;
    for (size_t i = 0U; i < state->queue_count; ++i) {
        mzt_track *track = &state->queue_items[i];
        memset(track, 0, sizeof(*track));
        track->index = (int)i;
        snprintf(track->path, sizeof(track->path), "/synthetic/%c.flac", rows[i]);
        snprintf(track->occurrence_id, sizeof(track->occurrence_id), "row-%c", rows[i]);
        snprintf(track->navigation.source.file, sizeof(track->navigation.source.file), "file-%c", rows[i]);
        strcpy(track->navigation.source.version, "v1");
        snprintf(track->navigation.source.album, sizeof(track->navigation.source.album), "album-%c", rows[i]);
        snprintf(track->navigation.source.track, sizeof(track->navigation.source.track), "track-%c", rows[i]);
    }
}

/* Starts a lookup on B and returns the id of its request. */
static unsigned long long start(void) {
    set_queue("ABC");
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    ui->vis_row_count = 0;
    mzt_sel_set_single(ui, 1);
    ui->status_notice[0] = '\0';
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_O, .mod = SDL_KMOD_LCTRL, .down = true}};
    (void)mzt_ui_handle_event(ui, &event, ipc, NULL);
    assert(ui->locate_serial != 0U);
    (void)mzt_ipc_poll(ipc, 0);
    unsigned long long id = 0U;
    char line[8192];
    size_t used = 0U;
    while (recv(peer, line + used, 1U, MSG_DONTWAIT) == 1) {
        assert(used + 1U < sizeof(line));
        if (line[used++] != '\n') continue;
        mzt_json *request = mzt_json_parse(line, used);
        used = 0U;
        assert(request != NULL);
        if (strcmp(mzt_json_str(mzt_json_get(request, "command"), ""), "library-tracks") == 0)
            id = mzt_json_u64(mzt_json_get(request, "request_id"), 0U);
        mzt_json_free(request);
    }
    assert(id != 0U);
    return id;
}

static bool cancelled(void) {
    mzt_sync_track_source(ui, state);
    return ui->locate_serial == 0U && !ui->locate_loading && ui->view == MZT_VIEW_QUEUE &&
           ui->status_notice[0] != '\0';
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0,
                                                 error, sizeof(error));
    assert(renderer != NULL);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    assert(ui != NULL && ipc != NULL);
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    state->conn = MZT_CONN_CONNECTED;
    state->hello_done = state->multiplexed_requests = state->initial_queue_done = true;
    state->protocol_version = 2;
    free(state->queue_items);
    state->queue_items = calloc(8U, sizeof(*state->queue_items));
    assert(state->queue_items != NULL);
    state->queue_cap = 8U;
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);

    /* The row goes. */
    (void)start();
    set_queue("AC");
    assert(cancelled());

    /* The row stays but holds another version of the file. */
    (void)start();
    set_queue("ABC");
    strcpy(state->queue_items[1].navigation.source.version, "v2");
    assert(cancelled());

    /* The same file in another row is not the row. */
    (void)start();
    set_queue("ABC");
    strcpy(state->queue_items[1].occurrence_id, "row-other");
    assert(cancelled());

    (void)start();
    ++state->connection_generation;
    assert(cancelled());

    /* The sidebar can ask for a page of the same queue without the row. */
    (void)start();
    set_queue("XYZ");
    state->queue_slice_revision = --state->queue_revision;
    mzt_sync_track_source(ui, state);
    assert(ui->locate_serial != 0U && ui->status_notice[0] == '\0');
    /* A later change of the queue is checked again. */
    set_queue("XYZ");
    assert(cancelled());

    /* Radio adds songs above and below. The new rows follow the new revision. */
    const unsigned long long id = start();
    ++state->queue_revision;
    mzt_sync_track_source(ui, state);
    const bool waiting = ui->locate_serial != 0U;
    set_queue("XABCY");
    mzt_sync_track_source(ui, state);
    if (!waiting || ui->locate_serial == 0U) {
        fprintf(stderr, "songs added to the queue ended the lookup: \"%s\"\n", ui->status_notice);
        return 1;
    }
    assert(dprintf(peer, "{\"ok\":true,\"request_id\":%llu,\"total_count\":1,\"tracks\":[{\"path\":\"/synthetic/B.flac\","
                         "\"album\":\"Album\",\"source_file\":\"file-B\",\"source_version\":\"v1\","
                         "\"source_album\":\"album-B\",\"source_track\":\"track-B\"}]}\n", id) > 0);
    (void)mzt_ipc_poll(ipc, 100);
    mzt_sync_track_source(ui, state);
    assert(ui->view == MZT_VIEW_LIBRARY && strcmp(ui->selected_album_key, "album-B") == 0 && ui->locate_loading);

    /* The queue may change again while the album loads. */
    state->lib_tracks_loading = true;
    set_queue("ABCYZ");
    mzt_sync_track_source(ui, state);
    assert(ui->locate_loading && ui->status_notice[0] == '\0');

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_renderer_destroy(renderer);
    puts("Source lookup checks passed");
    return 0;
}
