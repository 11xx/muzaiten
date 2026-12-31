/* Tab and Ctrl+Space in Search mark the highlighted song. */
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

static void press(SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .mod = mod, .down = true}};
    assert(mzt_ui_handle_event(ui, &event, ipc, NULL));
    draw();
}

/* Presses Enter and compares the songs sent to the queue with the expected names. */
static int queued(const char *what, const char *expected) {
    press(SDLK_RETURN, SDL_KMOD_NONE);
    char names[64] = "";
    char line[8192];
    size_t used = 0U;
    (void)mzt_ipc_poll(ipc, 0);
    while (recv(peer, line + used, 1U, MSG_DONTWAIT) == 1) {
        assert(used + 1U < sizeof(line));
        if (line[used++] != '\n') continue;
        mzt_json *request = mzt_json_parse(line, used);
        used = 0U;
        assert(request != NULL);
        const mzt_json *paths = mzt_json_get(mzt_json_get(request, "args"), "paths");
        for (size_t i = 0U; i < mzt_json_len(paths); ++i) {
            const char *path = mzt_json_str(mzt_json_at(paths, i), "");
            strncat(names, &path[strlen("/synthetic/")], 1U);
        }
        char reply[160];
        const int size = snprintf(reply, sizeof(reply), "{\"request_id\":%lld,\"ok\":false,\"error\":\"refused\"}\n",
                                  (long long)mzt_json_i64(mzt_json_get(request, "request_id"), 0));
        assert(send(peer, reply, (size_t)size, 0) == size);
        mzt_json_free(request);
    }
    (void)mzt_ipc_poll(ipc, 100);
    mzt_sel_clear(ui);
    ui->focused_row = -1;
    if (strcmp(names, expected) == 0) return 0;
    fprintf(stderr, "%s: Enter queued \"%s\", expected \"%s\"\n", what, names, expected);
    return 1;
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
    state->hello_done = state->multiplexed_requests = true;
    state->protocol_version = 2;
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    (void)p6_text_input_set_text(&ui->search_input, "song");
    snprintf(state->search_query, sizeof(state->search_query), "song");
    ui->live_search_dirty = false;
    state->search_pending = false;
    state->search_fuzzy = ui->live_search_fuzzy;
    state->search_hits = calloc(5U, sizeof(*state->search_hits));
    assert(state->search_hits != NULL);
    state->search_hit_count = state->search_hit_cap = 5U;
    state->search_total_matches = 5;
    for (int i = 0; i < 5; ++i) {
        mzt_track *track = &state->search_hits[i].track;
        snprintf(track->title, sizeof(track->title), "Song %c", 'A' + i);
        snprintf(track->path, sizeof(track->path), "/synthetic/%c.flac", 'A' + i);
    }
    draw();
    int failures = 0;

    press(SDLK_TAB, SDL_KMOD_NONE);
    press(SDLK_TAB, SDL_KMOD_NONE);
    failures += queued("Tab, Tab", "AB");

    press(SDLK_DOWN, SDL_KMOD_NONE);
    press(SDLK_TAB, SDL_KMOD_NONE);
    press(SDLK_TAB, SDL_KMOD_NONE);
    failures += queued("Down, Tab, Tab", "AB");

    press(SDLK_DOWN, SDL_KMOD_NONE);
    press(SDLK_DOWN, SDL_KMOD_NONE);
    press(SDLK_SPACE, SDL_KMOD_LCTRL);
    failures += queued("Down, Down, Ctrl+Space", "B");

    /* A second mark on the same song still removes it. */
    press(SDLK_TAB, SDL_KMOD_NONE);
    press(SDLK_SPACE, SDL_KMOD_LCTRL);
    press(SDLK_SPACE, SDL_KMOD_LCTRL);
    failures += queued("Tab, Ctrl+Space twice", "A");

    close(peer);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    if (failures == 0) puts("Search mark checks passed");
    return failures == 0 ? 0 : 1;
}
