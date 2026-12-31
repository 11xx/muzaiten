/* Space and Alt+Space on the first Library panel queue the whole selected group. */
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
static mzt_renderer *renderer;
static int peer;

static void draw(void) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, 1280, 720, state, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

/* Presses the key and reports which group the player was asked for. */
static void press(SDL_Keymod mod, char *group, size_t cap) {
    char line[8192];
    size_t used = 0U;
    (void)mzt_ipc_poll(ipc, 0);
    while (recv(peer, line, sizeof(line), MSG_DONTWAIT) > 0) {}
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_SPACE, .mod = mod, .down = true}};
    (void)mzt_ui_handle_event(ui, &event, ipc, NULL);
    (void)mzt_ipc_poll(ipc, 0);
    group[0] = '\0';
    while (recv(peer, line + used, 1U, MSG_DONTWAIT) == 1) {
        assert(used + 1U < sizeof(line));
        if (line[used++] != '\n') continue;
        mzt_json *request = mzt_json_parse(line, used);
        used = 0U;
        assert(request != NULL);
        const mzt_json *args = mzt_json_get(request, "args");
        const char *command = mzt_json_str(mzt_json_get(request, "command"), "");
        if (strcmp(command, "library-tracks") == 0) {
            snprintf(group, cap, "%s/%s", mzt_json_str(mzt_json_get(args, "group_mode"), ""),
                     mzt_json_str(mzt_json_get(args, "artist"), ""));
        } else if (strncmp(command, "queue-", 6U) == 0) {
            snprintf(group, cap, "%zu loaded song(s)", mzt_json_len(mzt_json_get(args, "paths")));
        }
        mzt_json_free(request);
    }
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, error, sizeof(error));
    assert(renderer != NULL);
    int failures = 0;
    static const struct {
        const char *mode, *label, *key, *expected;
        SDL_Keymod mod;
    } cases[] = {
        {"genre", "Jazz", "genre-jazz", "genre/genre-jazz", SDL_KMOD_NONE},
        {"genre", "Jazz", "genre-jazz", "genre/genre-jazz", SDL_KMOD_LALT},
        {"album_artist", "Various Artists", "artist-va", "album_artist/artist-va", SDL_KMOD_NONE},
        {"album_artist", "Mira", "artist-mira", "album_artist/artist-mira", SDL_KMOD_NONE},
    };
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); ++i) {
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
        state->lib_artists = calloc(1U, sizeof(*state->lib_artists));
        state->lib_tracks = calloc(1U, sizeof(*state->lib_tracks));
        assert(state->lib_artists != NULL && state->lib_tracks != NULL);
        state->lib_artist_count = state->lib_artist_cap = 1U;
        state->lib_artists_loaded = state->lib_tracks_loaded = true;
        snprintf(state->lib_artists[0].name, sizeof(state->lib_artists[0].name), "%s", cases[i].label);
        snprintf(state->lib_artists[0].selection_key, sizeof(state->lib_artists[0].selection_key), "%s", cases[i].key);
        /* One page of the group's songs. */
        state->lib_track_count = state->lib_track_cap = 1U;
        state->lib_track_total = 300;
        strcpy(state->lib_tracks[0].path, "/synthetic/one.flac");
        strcpy(state->lib_tracks[0].artist, "Mira");
        mzt_ui_attach_renderer(ui, renderer);
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
        mzt_ui_set_paths(ui, &paths);
        snprintf(ui->layout.artists_group_by, sizeof(ui->layout.artists_group_by), "%s", cases[i].mode);
        ui->sidebar_tab = strcmp(cases[i].mode, "genre") == 0 ? MZT_SIDEBAR_GENRES : MZT_SIDEBAR_ARTISTS;
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        draw();
        assert(ui->catalog.facet_count == 1);
        ui->lib_focus_panel = MZT_LP_ARTISTS;
        snprintf(ui->selected_facet, sizeof(ui->selected_facet), "%s", cases[i].label);

        char group[256];
        press(cases[i].mod, group, sizeof(group));
        if (strcmp(group, cases[i].expected) != 0) {
            fprintf(stderr, "%s on %s \"%s\" asked for \"%s\"\n",
                    cases[i].mod != SDL_KMOD_NONE ? "Alt+Space" : "Space", cases[i].mode, cases[i].label, group);
            ++failures;
        }
        /* A second key press keeps the group that is still loading. */
        char again[256];
        press(cases[i].mod, again, sizeof(again));
        if (again[0] != '\0') {
            fprintf(stderr, "a second key press replaced the first group with \"%s\"\n", again);
            ++failures;
        }
        mzt_ui_destroy(ui);
        mzt_ipc_destroy(ipc);
        close(peer);
    }
    mzt_renderer_destroy(renderer);
    if (failures != 0) return 1;
    puts("Artist panel key checks passed");
    return 0;
}
