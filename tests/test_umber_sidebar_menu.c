/* A playlist's menu keeps its playlist while the list of playlists changes. */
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

/* One letter per playlist, in the order of the list. */
static void set_playlists(const char *ids) {
    state->playlist_count = strlen(ids);
    for (size_t i = 0U; i < state->playlist_count; ++i) {
        mzt_playlist_info *playlist = &state->playlists[i];
        memset(playlist, 0, sizeof(*playlist));
        playlist->id = ids[i];
        snprintf(playlist->name, sizeof(playlist->name), "Playlist %c", ids[i]);
    }
    state->playlist_list_push = ++state->playlists_push_rev;
}

static void open_menu(int index) {
    (void)draw();
    for (int slot = 0; slot < ui->vis_pl_sb_count; ++slot) {
        const mzt_pl_sb_entry *entry = &ui->pl_sb_entries[ui->vis_pl_sb_indices[slot]];
        if (entry->kind != MZT_PL_SB_PLAYLIST || entry->index != index) continue;
        gishur_box row = {0};
        assert(mzt_ui_find_node_box(ui, ID_PL_SB_ROW_BASE + (uint64_t)slot, &row));
        SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_RIGHT, .down = true,
                                      .clicks = 1, .x = row.x + 20.0f, .y = row.y + row.height * 0.5f}};
        (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
        assert(ui->ctx_menu.open && ui->ctx_menu.target_playlist_idx == index);
        mzt_json_free(sent("playlist-play"));
        return;
    }
    assert(0);
}

static int64_t played(void) {
    mzt_json *request = sent("playlist-play");
    const int64_t id = mzt_json_i64(mzt_json_get(mzt_json_get(request, "args"), "id"), 0);
    mzt_json_free(request);
    return id;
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
    state->playlists = calloc(4U, sizeof(*state->playlists));
    assert(state->playlists != NULL);
    state->playlist_cap = 4U;
    set_playlists("AB");

    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    int failures = 0;

    /* Another client adds a playlist above B while its menu is open. */
    open_menu(1);
    set_playlists("NAB");
    activate("Play");
    int64_t id = played();
    if (id != 'B') {
        fprintf(stderr, "Play in the menu of playlist B played playlist %c\n", id != 0 ? (int)id : '-');
        ++failures;
    }
    set_playlists("AB");
    open_menu(1);
    set_playlists("NAB");
    activate("Rename");
    if (ui->active_modal != MZT_MODAL_TEXT_PROMPT || ui->prompt_target_pl_id != 'B') {
        fprintf(stderr, "Rename in the menu of playlist B opened playlist %c\n", (int)ui->prompt_target_pl_id);
        ++failures;
    }
    mzt_close_all_popups(ui);

    /* B goes. Its menu must not reach the playlist that took its place. */
    set_playlists("ABC");
    open_menu(1);
    set_playlists("AC");
    activate("Play");
    id = played();
    if (id != 0) {
        fprintf(stderr, "Play in the menu of a deleted playlist played playlist %c\n", (int)id);
        ++failures;
    }

    if (failures != 0) return 1;
    mzt_access_destroy(access_state);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_renderer_destroy(renderer);
    puts("Sidebar menu checks passed");
    return 0;
}
