/* The preference menu of the player bar keeps the song it was opened for. */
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

static void play(const char *name) {
    snprintf(state->current_path, sizeof(state->current_path), "/synthetic/%s.flac", name);
    snprintf(state->current_title, sizeof(state->current_title), "%s", name);
    snprintf(state->current_occurrence_id, sizeof(state->current_occurrence_id), "occ-%s", name);
    state->is_playing = state->current_is_personal = true;
    ++state->state_version;
}

static void click(float x, float y) {
    SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT, .down = true,
                                  .clicks = 1, .x = x, .y = y}};
    (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
    press.type = SDL_EVENT_MOUSE_BUTTON_UP;
    press.button.down = false;
    (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
}

static void open_menu(void) {
    draw();
    gishur_box heart = {0};
    assert(mzt_ui_find_node_box(ui, ID_PB_FAV_BTN, &heart));
    click(heart.x + 32.0f, heart.y + heart.height * 0.5f);
    assert(ui->heart_menu_open);
    draw();
    assert(ui->popup_heart_rect.visible);
}

/* Picks Dislike and copies the path of the song it was sent for. */
static void dislike(char *path, size_t size) {
    draw();
    click(ui->popup_heart_rect.x + 20.0f, ui->popup_heart_rect.y + 4.0f + 26.0f * 1.5f);
    path[0] = '\0';
    char line[8192];
    size_t used = 0U;
    (void)mzt_ipc_poll(ipc, 0);
    while (recv(peer, line + used, 1U, MSG_DONTWAIT) == 1) {
        assert(used + 1U < sizeof(line));
        if (line[used++] != '\n') continue;
        mzt_json *request = mzt_json_parse(line, used);
        used = 0U;
        assert(request != NULL);
        if (strcmp(mzt_json_str(mzt_json_get(request, "command"), ""), "prefer") == 0) {
            snprintf(path, size, "%s", mzt_json_str(mzt_json_get(mzt_json_get(request, "args"), "path"), "?"));
        }
        mzt_json_free(request);
    }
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
    int failures = 0;
    char path[512];

    /* The next song starts while the menu is open. */
    play("first");
    open_menu();
    play("second");
    dislike(path, sizeof(path));
    if (path[0] != '\0') {
        fprintf(stderr, "a menu opened for first disliked %s\n", path);
        ++failures;
    }
    if (ui->heart_menu_open) {
        fprintf(stderr, "the menu of the previous song stayed open\n");
        ++failures;
    }

    /* The menu still works for the song it was opened for. */
    open_menu();
    dislike(path, sizeof(path));
    if (strcmp(path, "/synthetic/second.flac") != 0) {
        fprintf(stderr, "Dislike was not sent for the playing song: %s\n", path);
        ++failures;
    }

    close(peer);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    if (failures == 0) puts("Preference menu checks passed");
    return failures == 0 ? 0 : 1;
}
