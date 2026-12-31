/* The menu of a song in an open album acts on that song. */
#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { WIDTH = 1280, HEIGHT = 720 };

static mzt_renderer *renderer;
static mzt_access *access_state;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *state;
static int peer;

static const ush_access_tree *draw(void) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, WIDTH, HEIGHT, state, renderer, &frame));
    const ush_access_tree *tree = mzt_access_build(access_state, ui, state, WIDTH, HEIGHT, true);
    assert(tree != NULL);
    mzt_ui_post_draw_scrub(ui);
    return tree;
}

static void activate(const char *label) {
    const ush_access_tree *tree = draw();
    for (size_t i = 0U; i < tree->count; ++i) {
        if (strcmp(tree->nodes[i].name, label) != 0) continue;
        ush_access_request request = {.revision = tree->revision, .op = "act.activate", .node = tree->nodes[i].id};
        assert(mzt_access_action(ui, ipc, NULL, tree, &request) == NULL);
        return;
    }
    fprintf(stderr, "missing menu item: %s\n", label);
    exit(1);
}

/* Returns the last request with this command, or NULL. */
static mzt_json *sent(const char *command) {
    mzt_json *found = NULL;
    char line[8192];
    size_t used = 0U;
    (void)mzt_ipc_poll(ipc, 0);
    while (recv(peer, line + used, 1U, MSG_DONTWAIT) == 1) {
        assert(used + 1U < sizeof(line));
        if (line[used++] != '\n') continue;
        mzt_json *request = mzt_json_parse(line, used);
        used = 0U;
        assert(request != NULL);
        if (strcmp(mzt_json_str(mzt_json_get(request, "command"), ""), command) == 0) {
            mzt_json_free(found);
            found = request;
        } else {
            mzt_json_free(request);
        }
    }
    return found;
}

static void click(int row, Uint8 button) {
    (void)draw();
    assert(row < ui->vis_drawer_row_count);
    const gishur_rect rect = ui->vis_drawer_rows[row].hit_rect;
    SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = button, .down = true, .clicks = 1,
                                  .x = rect.x + 20.0f, .y = rect.y + rect.height * 0.5f}};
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
    access_state = mzt_access_create();
    assert(ui != NULL && ipc != NULL && access_state != NULL);
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    state->conn = MZT_CONN_CONNECTED;
    state->hello_done = state->multiplexed_requests = state->playlists_loaded = true;
    state->protocol_version = 2;
    state->lib_albums = calloc(1U, sizeof(*state->lib_albums));
    state->lib_tracks = calloc(3U, sizeof(*state->lib_tracks));
    assert(state->lib_albums != NULL && state->lib_tracks != NULL);
    state->lib_album_count = state->lib_album_cap = 1U;
    state->lib_track_count = state->lib_track_cap = 3U;
    state->lib_track_total = 3;
    state->lib_albums_loaded = state->lib_tracks_loaded = true;
    strcpy(state->lib_albums[0].title, "Album");
    strcpy(state->lib_albums[0].album_artist, "Mira");
    strcpy(state->lib_albums[0].selection_key, "album");
    for (int i = 0; i < 3; ++i) {
        mzt_track *track = &state->lib_tracks[i];
        track->index = i;
        snprintf(track->title, sizeof(track->title), "Song %d", i + 1);
        snprintf(track->path, sizeof(track->path), "/synthetic/%d.flac", i + 1);
        strcpy(track->album, "Album");
        strcpy(track->artist, "Mira");
        strcpy(track->album_artist, "Mira");
    }

    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->library_music_explorer = true;
    strcpy(ui->explorer_expanded_album, "Album");
    strcpy(ui->explorer_expanded_album_key, "album");
    (void)draw();
    assert(ui->vis_drawer_row_count == 3);

    /* The arrow key moves through the song table, which the album view hides. */
    click(0, SDL_BUTTON_LEFT);
    SDL_Event down = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_DOWN, .down = true}};
    (void)mzt_ui_handle_event(ui, &down, ipc, NULL);

    click(2, SDL_BUTTON_RIGHT);
    assert(ui->ctx_menu.open && strcmp(ui->ctx_menu.target_path, "/synthetic/3.flac") == 0);
    mzt_json_free(sent("queue-append"));
    activate("Add to Queue");
    mzt_json *request = sent("queue-append");
    const char *path = mzt_json_str(mzt_json_at(mzt_json_get(mzt_json_get(request, "args"), "paths"), 0U), "");
    if (strcmp(path, "/synthetic/3.flac") != 0) {
        fprintf(stderr, "the menu of song 3 added \"%s\"\n", path);
        return 1;
    }
    mzt_json_free(request);

    mzt_access_destroy(access_state);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_renderer_destroy(renderer);
    puts("Album song menu checks passed");
    return 0;
}
