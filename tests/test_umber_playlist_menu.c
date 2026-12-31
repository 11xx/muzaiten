/* A playlist row menu keeps its song while another client edits the playlist. */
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

/* The rows of a reply: items keep their identity, ordinals follow the order. */
static void set_items(const char *ids) {
    state->playlist_track_count = strlen(ids);
    state->playlists[0].track_count = (int)strlen(ids);
    for (size_t i = 0U; i < state->playlist_track_count; ++i) {
        mzt_playlist_track *item = &state->playlist_tracks[i];
        memset(item, 0, sizeof(*item));
        item->item_id = ids[i];
        item->ordinal = (int)i;
        item->added_rank = item->added_source = (int)i;
        snprintf(item->track.title, sizeof(item->track.title), "Song %c", ids[i]);
        snprintf(item->track.path, sizeof(item->track.path), "/synthetic/%c.flac", ids[i]);
    }
    ++state->playlist_tracks_serial;
}

static void open_menu(int slot) {
    (void)draw();
    gishur_box row = {0};
    assert(mzt_ui_find_node_box(ui, ID_ROW_BASE + (uint64_t)slot * 16U, &row));
    SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_RIGHT, .down = true,
                                  .clicks = 1, .x = row.x + 20.0f, .y = row.y + row.height * 0.5f}};
    (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
    assert(ui->ctx_menu.open && ui->ctx_menu.target_row == slot);
    mzt_json_free(sent("playlist-play"));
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
    state->playlists = calloc(1U, sizeof(*state->playlists));
    state->playlist_tracks = calloc(8U, sizeof(*state->playlist_tracks));
    assert(state->playlists != NULL && state->playlist_tracks != NULL);
    state->playlist_count = state->playlist_cap = 1U;
    state->playlist_track_cap = 8U;
    state->playlists[0].id = state->loaded_playlist_id = 1;
    strcpy(state->playlists[0].name, "Shared");
    set_items("ABC");

    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_select_playlist(ui, state, 0, NULL);
    ui->playlist_sort = MZT_PL_SAVED;
    int failures = 0;

    /* B leaves the playlist while its menu is open. C must stay. */
    open_menu(1);
    set_items("AC");
    activate("Remove from Playlist");
    mzt_json *request = sent("playlist-remove-items");
    if (request != NULL) {
        fprintf(stderr, "removing a song that is gone sent a removal for another one\n");
        ++failures;
    }
    mzt_json_free(request);

    /* The same menu must not start C in place of B. */
    set_items("ABC");
    open_menu(1);
    set_items("AC");
    activate("Play");
    request = sent("playlist-play");
    if (request != NULL) {
        fprintf(stderr, "playing a song that is gone started another one\n");
        ++failures;
    }
    mzt_json_free(request);

    /* A song added above moves B down. Play still means B. */
    set_items("ABC");
    open_menu(1);
    set_items("AXBC");
    activate("Play");
    request = sent("playlist-play");
    const int64_t ordinal = mzt_json_i64(mzt_json_get(mzt_json_get(request, "args"), "index"), -1);
    if (ordinal != 2) {
        fprintf(stderr, "playing a song that moved to position 2 started position %d\n", (int)ordinal);
        ++failures;
    }
    mzt_json_free(request);

    /* An unchanged playlist still removes the song. */
    set_items("ABC");
    open_menu(1);
    activate("Remove from Playlist");
    request = sent("playlist-remove-items");
    if (request == NULL) {
        fprintf(stderr, "an unchanged playlist sent no removal\n");
        ++failures;
    }
    mzt_json_free(request);

    if (failures != 0) return 1;
    mzt_access_destroy(access_state);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_renderer_destroy(renderer);
    puts("Playlist row menu checks passed");
    return 0;
}
