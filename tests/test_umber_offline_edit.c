/* A playlist edit without a player keeps its dialog open and claims nothing. */
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mzt_ui *ui;
static mzt_ipc *ipc;
static int failures;

static void key(SDL_Keycode code) {
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .down = true}};
    (void)mzt_ui_handle_event(ui, &event, ipc, NULL);
}

static void type(const char *text) {
    SDL_Event event = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = text}};
    (void)mzt_ui_handle_event(ui, &event, ipc, NULL);
}

static void expect_kept(const char *step, mzt_modal_kind modal, size_t playlists) {
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    if (ui->active_modal == modal && state->playlist_count == playlists &&
        strncmp(ui->status_notice, "Not connected", 13U) == 0) return;
    fprintf(stderr, "%s while the player is gone: \"%s\", dialog %s, %zu playlist(s)\n", step, ui->status_notice,
            ui->active_modal == modal ? "open" : "closed", state->playlist_count);
    ++failures;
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
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ipc_state *state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    state->playlists = calloc(1U, sizeof(*state->playlists));
    assert(state->playlists != NULL);
    state->playlist_count = state->playlist_cap = 1U;
    state->playlists_loaded = true;
    state->playlists[0].id = 1;
    strcpy(state->playlists[0].name, "Kept");
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_select_playlist(ui, state, 0, NULL);

    static const mzt_conn_state lost[] = {MZT_CONN_DISCONNECTED, MZT_CONN_CONNECTING, MZT_CONN_ERROR};
    for (size_t i = 0U; i < sizeof(lost) / sizeof(lost[0]); ++i) {
        state->conn = lost[i];
        ui->status_notice[0] = '\0';
        key(SDLK_A);
        assert(ui->active_modal == MZT_MODAL_TEXT_PROMPT);
        type("Road trip");
        key(SDLK_RETURN);
        expect_kept("creating a playlist", MZT_MODAL_TEXT_PROMPT, 1U);
        mzt_close_all_popups(ui);
        ui->active_modal = MZT_MODAL_NONE;
    }

    const char *path = "/synthetic/one.flac";
    assert(mzt_ui_set_add_pl_paths(ui, &path, 1));
    state->conn = MZT_CONN_DISCONNECTED;
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    ui->status_notice[0] = '\0';
    mzt_add_pl_select_index(ui, state, 0);
    key(SDLK_RETURN);
    expect_kept("adding to a playlist", MZT_MODAL_ADD_TO_PLAYLIST, 1U);

    if (failures != 0) return 1;
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Offline edit checks passed");
    return 0;
}
