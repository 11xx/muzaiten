/* A click on the stars rates the row under the pointer and nothing else. */
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { WIDTH = 1280, HEIGHT = 720 };

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *state;
static int peer;

static void draw(void) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, WIDTH, HEIGHT, state, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

/* Counts the rating requests on the wire and keeps the path of the last one. */
static int rating_requests(char *path, size_t cap) {
    int count = 0;
    char line[8192];
    size_t used = 0U;
    path[0] = '\0';
    (void)mzt_ipc_poll(ipc, 0);
    while (recv(peer, line + used, 1U, MSG_DONTWAIT) == 1) {
        assert(used + 1U < sizeof(line));
        if (line[used++] != '\n') continue;
        mzt_json *request = mzt_json_parse(line, used);
        used = 0U;
        assert(request != NULL);
        if (strcmp(mzt_json_str(mzt_json_get(request, "command"), ""), "rate") == 0) {
            const mzt_json *args = mzt_json_get(request, "args");
            snprintf(path, cap, "%s", mzt_json_str(mzt_json_get(args, "path"), ""));
            ++count;
        }
        mzt_json_free(request);
    }
    return count;
}

static void click_stars(int slot) {
    draw();
    assert(ui->rating_col_slot >= 0 && slot < ui->vis_row_count);
    gishur_box cell = {0};
    const uint64_t id = ID_ROW_BASE + (uint64_t)slot * 16U + (uint64_t)ui->rating_col_slot + 1U;
    assert(mzt_ui_find_node_box(ui, id, &cell));
    SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                  .down = true, .clicks = 1, .x = cell.x + 20.0f,
                                  .y = cell.y + cell.height * 0.5f}};
    (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
    SDL_Event release = press;
    release.button.type = SDL_EVENT_MOUSE_BUTTON_UP;
    release.button.down = false;
    (void)mzt_ui_handle_event(ui, &release, ipc, NULL);
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, WIDTH, HEIGHT, true, false, NULL, &paths, 0,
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
    state->hello_done = state->multiplexed_requests = state->playlists_loaded = true;
    state->protocol_version = 2;
    state->playlists = calloc(1U, sizeof(*state->playlists));
    state->playlist_tracks = calloc(2U, sizeof(*state->playlist_tracks));
    assert(state->playlists != NULL && state->playlist_tracks != NULL);
    state->playlist_count = state->playlist_cap = 1U;
    state->playlist_track_count = state->playlist_track_cap = 2U;
    state->playlists[0].id = state->loaded_playlist_id = 1;
    state->playlists[0].track_count = 2;
    strcpy(state->playlists[0].name, "Imported");
    for (int i = 0; i < 2; ++i) {
        mzt_playlist_track *item = &state->playlist_tracks[i];
        item->item_id = i + 1;
        item->added_rank = item->added_source = i;
        item->track.effective_rating = -1;
        snprintf(item->track.title, sizeof(item->track.title), "Song %d", i + 1);
    }
    strcpy(state->playlist_tracks[0].track.path, "/synthetic/one.flac");
    strcpy(state->playlist_tracks[1].status, "missing");
    strcpy(state->current_path, "/synthetic/playing.flac");
    strcpy(state->current_title, "Playing");
    state->current_rating = 80;

    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_select_playlist(ui, state, 0, NULL);
    ui->playlist_sort = MZT_PL_SAVED;

    char path[512];
    click_stars(0);
    assert(rating_requests(path, sizeof(path)) == 1);
    assert(strcmp(path, "/synthetic/one.flac") == 0);

    /* A song without a file has nothing to rate, so the click selects its row. */
    click_stars(1);
    const int sent = rating_requests(path, sizeof(path));
    if (sent != 0 || state->current_rating != 80) {
        fprintf(stderr, "stars of a missing song: %d rating request(s), playing song now %d\n",
                sent, state->current_rating);
        return 1;
    }
    assert(ui->selected_row == 1);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_renderer_destroy(renderer);
    puts("Row rating checks passed");
    return 0;
}
