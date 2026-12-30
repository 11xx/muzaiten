#include "json.h"
#include "renderer.h"
#include "ui_access.h"
#include "ui_internal.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

static mzt_renderer *renderer;
static mzt_access *access_tree;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *st;
static int peer = -1;

static void draw(int w, int h) {
    umber_frame frame = {0};
    mzt_welcome_sync(ui, ipc);
    CHECK(mzt_ui_build_frame(ui, w, h, st, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

static const ush_access_node *node(const ush_access_tree *tree, const char *id) {
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].id, id)) return &tree->nodes[i];
    return NULL;
}

static bool press(SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event ev = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .mod = mod, .down = true}};
    bool handled = mzt_ui_handle_event(ui, &ev, ipc, NULL);
    ev.key.type = SDL_EVENT_KEY_UP;
    ev.key.down = false;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
    return handled;
}

static void click(const gishur_box *b) {
    SDL_Event ev = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT, .clicks = 1, .down = true,
                               .x = b->x + b->width * 0.5f, .y = b->y + b->height * 0.5f}};
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
    ev.button.type = SDL_EVENT_MOUSE_BUTTON_UP;
    ev.button.down = false;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

/* How many of the requests waiting on the wire have this command, and the last one's root. */
static int sent(const char *command, char root[PATH_MAX]) {
    static char wire[65536];
    size_t used = 0;
    int count = 0;
    root[0] = '\0';
    for (int i = 0; i < 4 && used < sizeof(wire) - 1U; ++i) {
        (void)mzt_ipc_poll(ipc, 0);
        struct pollfd wait = {.fd = peer, .events = POLLIN};
        if (poll(&wait, 1, 10) <= 0) continue;
        ssize_t n = recv(peer, wire + used, sizeof(wire) - 1U - used, MSG_DONTWAIT);
        if (n > 0) used += (size_t)n;
    }
    wire[used] = '\0';
    for (char *line = strtok(wire, "\n"); line; line = strtok(NULL, "\n")) {
        mzt_json *msg = mzt_json_parse(line, strlen(line));
        if (msg && !strcmp(mzt_json_str(mzt_json_get(msg, "command"), ""), command)) {
            ++count;
            snprintf(root, PATH_MAX, "%s", mzt_json_str(mzt_json_get(mzt_json_get(msg, "args"), "root"), ""));
        }
        mzt_json_free(msg);
    }
    return count;
}

static void empty_library(void) {
    st->conn = MZT_CONN_CONNECTED;
    st->hello_done = true;
    st->last_error[0] = '\0';
    st->lib_artists_loaded = st->lib_albums_loaded = st->lib_tracks_loaded = true;
    st->lib_artist_total = st->lib_album_total = st->lib_track_total = 0;
    st->lib_roots_loaded = true;
    st->lib_root_count = 0;
    st->scan_running = false;
    ui->live_seen_lib_rev = st->library_push_rev;
}

static void test_when_it_shows(void) {
    empty_library();
    draw(1280, 800);
    CHECK(ui->welcome.visible && !strcmp(ui->welcome.title, "Add your music"));

    st->lib_tracks_loaded = false;
    draw(1280, 800);
    CHECK(!ui->welcome.visible);
    st->lib_tracks_loaded = true;
    snprintf(st->last_error, sizeof(st->last_error), "The library is damaged.");
    draw(1280, 800);
    CHECK(!ui->welcome.visible);
    st->last_error[0] = '\0';
    st->lib_track_total = 1;
    draw(1280, 800);
    CHECK(!ui->welcome.visible);
    st->lib_track_total = 0;
    CHECK(mzt_str_assign(&ui->live_lib_track_filter_sent, "no such song"));
    draw(1280, 800);
    CHECK(!ui->welcome.visible);
    CHECK(mzt_str_assign(&ui->live_lib_track_filter_sent, ""));
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    draw(1280, 800);
    CHECK(!ui->welcome.visible && !mzt_welcome_click(ui, ipc, NULL, 640, 400));
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
}

static void test_actions(void) {
    char root[PATH_MAX];
    empty_library();
    draw(1280, 800);
    const mzt_welcome *w = &ui->welcome;
    CHECK(w->button_count == 3 && w->focus == 0);
    CHECK(!strcmp(w->buttons[0].label, "Use ~/Music") && w->buttons[0].action == MZT_WELCOME_MUSIC_DIR);
    CHECK(w->buttons[1].action == MZT_WELCOME_CHOOSE && w->buttons[2].action == MZT_WELCOME_FILES);
    (void)sent("", root);

    /* Tab walks the buttons, then leaves for the player. Arrows stop at the ends. */
    CHECK(press(SDLK_UP, SDL_KMOD_NONE) && w->focus == 0);
    CHECK(press(SDLK_TAB, SDL_KMOD_NONE) && w->focus == 1);
    CHECK(press(SDLK_DOWN, SDL_KMOD_NONE) && w->focus == 2);
    CHECK(press(SDLK_DOWN, SDL_KMOD_NONE) && w->focus == 2 && !ui->player_focus);
    CHECK(press(SDLK_TAB, SDL_KMOD_NONE) && w->focus == 2 && ui->player_focus);
    ui->player_focus = 0;
    CHECK(press(SDLK_TAB, SDL_KMOD_SHIFT) && press(SDLK_UP, SDL_KMOD_NONE) && w->focus == 0);

    const ush_access_tree *tree = mzt_access_build(access_tree, ui, st, 1280, 800, true);
    const ush_access_node *panel = node(tree, "library/welcome"), *first = node(tree, "library/welcome[0]");
    CHECK(panel && !strcmp(panel->name, "Add your music") && panel->description && *panel->description);
    CHECK(first && !strcmp(first->name, "Use ~/Music") && (first->flags & USH_ACCESS_FOCUSED));

    char music[PATH_MAX];
    snprintf(music, sizeof(music), "%s/Music", getenv("HOME"));
    CHECK(press(SDLK_RETURN, SDL_KMOD_NONE));
    CHECK(sent("library-scan-start", root) == 1 && !strcmp(root, music));

    draw(1280, 800);
    click(&w->buttons[2].box);
    CHECK(ui->view == MZT_VIEW_FILES);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
}

static void test_scanning(void) {
    char root[PATH_MAX];
    empty_library();
    st->scan_running = true;
    st->scan_progress = 0.5;
    snprintf(st->scan_text, sizeof(st->scan_text), "Indexed 40 of 80");
    draw(1280, 800);
    CHECK(!strcmp(ui->welcome.title, "Reading your music") && !strcmp(ui->welcome.text, "Indexed 40 of 80"));
    CHECK(ui->welcome.button_count == 0);
    CHECK(!mzt_welcome_key(ui, ipc, NULL, SDLK_RETURN, SDL_KMOD_NONE, false));

    /* The library is read again after a scan. Until then nothing can be said to be missing. */
    st->scan_running = false;
    st->library_push_rev++;
    draw(1280, 800);
    CHECK(!strcmp(ui->welcome.title, "Reading your music"));
    (void)sent("", root);
    ui->live_seen_lib_rev = st->library_push_rev;
    draw(1280, 800);
    CHECK(!strcmp(ui->welcome.title, "No songs found"));
    CHECK(sent("library-roots-list", root) == 1);

    static mzt_library_root folders[2] = {{.id = 1, .path = "/srv/songs"}, {.id = 2, .path = "/srv/more"}};
    mzt_library_root *saved = st->lib_roots;
    st->lib_roots = folders;
    st->lib_root_count = 1;
    draw(1280, 800);
    CHECK(!strcmp(ui->welcome.text, "There is no playable music in /srv/songs."));
    st->lib_root_count = 2;
    draw(1280, 800);
    CHECK(!strcmp(ui->welcome.text, "There is no playable music in your 2 library folders."));
    CHECK(ui->welcome.buttons[1].action == MZT_WELCOME_RESCAN);
    click(&ui->welcome.buttons[1].box);
    CHECK(sent("library-scan-start", root) == 1 && !root[0]);

    static const int sizes[][2] = {{1280, 800}, {640, 480}, {420, 340}};
    for (size_t i = 0; i < SDL_arraysize(sizes); ++i) {
        draw(sizes[i][0], sizes[i][1]);
        for (int k = 0; k < ui->welcome.button_count; ++k) {
            const gishur_box *b = &ui->welcome.buttons[k].box, *area = &ui->welcome.box;
            CHECK(b->x >= area->x && b->x + b->width <= area->x + area->width);
        }
    }
    st->lib_roots = saved;
    st->lib_root_count = 0;
}

int main(void) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.config", getenv("HOME"));
    (void)mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/.config/user-dirs.dirs", getenv("HOME"));
    FILE *dirs = fopen(path, "w");
    CHECK(dirs && fputs("XDG_MUSIC_DIR=\"$HOME/Music\"\n", dirs) >= 0 && fclose(dirs) == 0);
    snprintf(path, sizeof(path), "%s/Music", getenv("HOME"));
    (void)mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/Music/Paper Harbour", getenv("HOME"));
    (void)mkdir(path, 0700);

    mzt_paths paths = {0};
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
    ui = renderer ? mzt_ui_create(mzt_renderer_measure_core(renderer)) : NULL;
    ipc = mzt_ipc_create();
    access_tree = mzt_access_create();
    CHECK(renderer && ui && ipc && access_tree);
    mzt_ui_set_demo_mode(ui, false);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);

    test_when_it_shows();
    test_actions();
    test_scanning();

    mzt_access_destroy(access_tree);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    return 0;
}
