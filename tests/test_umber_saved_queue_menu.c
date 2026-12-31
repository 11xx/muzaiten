/* Deleting a saved queue from its menu asks first, like every other way to delete one. */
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

static void open_menu(void) {
    (void)draw();
    for (int slot = 0; slot < ui->vis_pl_sb_count; ++slot) {
        if (ui->pl_sb_entries[ui->vis_pl_sb_indices[slot]].kind != MZT_PL_SB_SNAPSHOT) continue;
        gishur_box row = {0};
        assert(mzt_ui_find_node_box(ui, ID_PL_SB_ROW_BASE + (uint64_t)slot, &row));
        SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_RIGHT, .down = true,
                                      .clicks = 1, .x = row.x + 20.0f, .y = row.y + row.height * 0.5f}};
        (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
        assert(ui->ctx_menu.open);
        mzt_json_free(sent("queue-snapshots-remove"));
        return;
    }
    assert(0);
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
    state->snapshots = calloc(1U, sizeof(*state->snapshots));
    assert(state->snapshots != NULL);
    state->snapshot_count = state->snapshot_cap = 1U;
    state->snapshots_loaded = true;
    strcpy(state->snapshots[0].key, "saved-1");
    strcpy(state->snapshots[0].kind, "saved");
    strcpy(state->snapshots[0].name, "Sunday");

    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    for (int i = 0; i < 3; ++i) ui->saved_queue_group_open[i] = true;

    open_menu();
    activate("Delete Snapshot");
    mzt_json *request = sent("queue-snapshots-remove");
    if (request != NULL || ui->dlg.active != MZT_DLG_CONFIRM_ACTION) {
        fprintf(stderr, "Delete Snapshot %s\n", request != NULL ? "deleted the saved queue without a question"
                                                               : "asked nothing");
        return 1;
    }
    SDL_Event key = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_ESCAPE, .down = true}};
    (void)mzt_ui_handle_event(ui, &key, ipc, NULL);
    assert(ui->dlg.active == MZT_DLG_NONE);
    assert(sent("queue-snapshots-remove") == NULL);

    open_menu();
    activate("Delete Snapshot");
    activate("Delete selected");
    request = sent("queue-snapshots-remove");
    assert(request != NULL);
    assert(strcmp(mzt_json_str(mzt_json_at(mzt_json_get(mzt_json_get(request, "args"), "keys"), 0U), ""),
                  "saved-1") == 0);
    mzt_json_free(request);

    mzt_access_destroy(access_state);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_renderer_destroy(renderer);
    puts("Saved queue menu checks passed");
    return 0;
}
