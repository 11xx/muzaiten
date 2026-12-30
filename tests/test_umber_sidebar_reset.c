/* Reset sidebar layout leaves a Library that shows songs. */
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

static void open_menu(const char *mode, const char *facet) {
    snprintf(ui->layout.artists_group_by, sizeof(ui->layout.artists_group_by), "%s", mode);
    snprintf(state->lib_artists[0].name, sizeof(state->lib_artists[0].name), "%s", facet);
    state->library_push_rev++;
    ui->cat_cache_valid = false;
    mzt_close_all_popups(ui);
    (void)draw();
    assert(ui->catalog.facet_count == 1 && strcmp(ui->catalog.facets[0].label, facet) == 0);
    gishur_box row = {0};
    assert(mzt_ui_find_node_box(ui, ID_AS_ROW_BASE, &row));
    SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_RIGHT, .down = true,
                                  .clicks = 1, .x = row.x + 20.0f, .y = row.y + row.height * 0.5f}};
    (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
    assert(ui->ctx_menu.open);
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
    state->lib_artists_loaded = true;
    state->lib_artists = calloc(1U, sizeof(*state->lib_artists));
    assert(state->lib_artists != NULL);
    state->lib_artist_count = state->lib_artist_cap = 1U;

    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    int failures = 0;
    open_menu("genre", "Jazz");
    snprintf(ui->selected_facet, sizeof(ui->selected_facet), "Jazz");
    activate("Reset sidebar layout");
    if (strcmp(mzt_effective_group_mode(ui), "album_artist") != 0 || ui->selected_facet[0] != '\0') {
        fprintf(stderr, "after the reset the Library shows %s \"%s\"\n", mzt_effective_group_mode(ui),
                ui->selected_facet);
        ++failures;
    }

    /* A selected artist survives. */
    open_menu("album_artist", "Mira");
    snprintf(ui->selected_facet, sizeof(ui->selected_facet), "Mira");
    activate("Reset sidebar layout");
    if (strcmp(ui->selected_facet, "Mira") != 0) {
        fprintf(stderr, "the reset dropped the selected artist\n");
        ++failures;
    }

    if (failures != 0) return 1;
    mzt_access_destroy(access_state);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_renderer_destroy(renderer);
    puts("Sidebar reset checks passed");
    return 0;
}
