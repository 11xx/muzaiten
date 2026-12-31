/* The menu of the playing song does not act on the next song. */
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

static void draw(void) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, WIDTH, HEIGHT, state, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

static void play(const char *name) {
    snprintf(state->current_path, sizeof(state->current_path), "/synthetic/%s.flac", name);
    snprintf(state->current_title, sizeof(state->current_title), "%s", name);
    snprintf(state->current_artist, sizeof(state->current_artist), "Artist of %s", name);
    snprintf(state->current_album, sizeof(state->current_album), "Album of %s", name);
    snprintf(state->current_occurrence_id, sizeof(state->current_occurrence_id), "occ-%s", name);
    state->is_playing = state->current_is_personal = true;
    ++state->state_version;
}

/* Right-clicks the title in the player bar and chooses an entry after a change of song. */
static void choose(const char *label, const char *next) {
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    draw();
    gishur_box title = {0};
    assert(mzt_ui_find_node_box(ui, ID_PB_TITLE_GRP, &title));
    SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_RIGHT, .down = true,
                                  .clicks = 1, .x = title.x + 10.0f, .y = title.y + title.height * 0.5f}};
    (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
    assert(ui->ctx_menu.open);
    play(next);
    draw();
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (strcmp(ui->ctx_menu.items[i].label, label) != 0) continue;
        assert(mzt_ui_invoke_ctx_action(ui, i, ipc, NULL));
        return;
    }
    fprintf(stderr, "missing menu item: %s\n", label);
    exit(1);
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
    state->conn = MZT_CONN_CONNECTED;
    state->hello_done = state->multiplexed_requests = true;
    state->protocol_version = 2;
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    int failures = 0;
    static const char *const entries[] = {"Go to artist", "Go to album", "Rating and preference", "Properties"};
    for (size_t i = 0U; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        for (int changed = 1; changed >= 0; --changed) {
            play("first");
            ui->selected_facet[0] = ui->selected_album[0] = '\0';
            choose(entries[i], changed ? "second" : "first");
            const bool acted = ui->view != MZT_VIEW_QUEUE || ui->dlg.active != MZT_DLG_NONE;
            if (acted == (changed != 0)) {
                fprintf(stderr, "%s %s\n", entries[i],
                        changed ? "opened the next song" : "did nothing for the same song");
                ++failures;
            }
            mzt_dialogs_close(ui, NULL);
        }
    }

    close(pair[1]);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    if (failures == 0) puts("Player bar menu checks passed");
    return failures == 0 ? 0 : 1;
}
