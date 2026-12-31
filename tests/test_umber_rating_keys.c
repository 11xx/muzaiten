#include "json.h"
#include "renderer.h"
#include "ui_internal.h"

#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *st;
static int peer = -1;

static void draw(void) {
    umber_frame frame = {0};
    CHECK(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

static void key(SDL_Keycode code, SDL_Keymod mod, bool repeat) {
    SDL_Event ev = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mod, .down = true, .repeat = repeat}};
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

/* The last request with this command that waits on the wire, and how many there are. */
static int sent(const char *command, mzt_json **last) {
    static char wire[65536];
    size_t used = 0;
    int count = 0;
    *last = NULL;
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
        if (!msg || strcmp(mzt_json_str(mzt_json_get(msg, "command"), ""), command)) {
            mzt_json_free(msg);
            continue;
        }
        mzt_json_free(*last);
        *last = msg;
        ++count;
    }
    return count;
}

static void drain(void) {
    mzt_json *last;
    (void)sent("", &last);
    mzt_json_free(last);
}

/* The songs of the fixture belong to a window that never met a runtime. A connected one shows what the
 * runtime sent, so the library has to come over the wire. */
static void load_library(void) {
    drain();
    CHECK(mzt_ipc_fetch_library_tracks(ipc, "artist", "", "", "", "title", "asc", 0, 200));
    mzt_json *msg;
    CHECK(sent("library-tracks", &msg) == 1);
    uint64_t id = mzt_json_u64(mzt_json_get(msg, "request_id"), 0U);
    mzt_json_free(msg);
    CHECK(id && dprintf(peer, "{\"request_id\":%llu,\"ok\":true,\"offset\":0,\"total_count\":6,\"revision\":1,\"tracks\":[",
                        (unsigned long long)id) > 0);
    for (int i = 0; i < 6; ++i)
        CHECK(dprintf(peer, "%s{\"path\":\"/invented/%d.flac\",\"title\":\"Song %d\",\"artist\":\"Quartet\","
                      "\"album\":\"First\",\"duration_ms\":60000}", i ? "," : "", i, i) > 0);
    CHECK(dprintf(peer, "]}\n") > 0);
    for (int i = 0; i < 10 && !st->lib_tracks_loaded; ++i) (void)mzt_ipc_poll(ipc, 20);
    CHECK(st->lib_tracks_loaded && st->lib_track_count == 6U);
}

static void expect_rating(const char *path, int rating) {
    mzt_json *msg;
    CHECK(sent("rate", &msg) == 1);
    const mzt_json *args = mzt_json_get(msg, "args");
    CHECK(!strcmp(mzt_json_str(mzt_json_get(args, "path"), ""), path));
    if (rating == 0) CHECK(mzt_json_bool(mzt_json_get(args, "clear"), false));
    else CHECK(!mzt_json_get(args, "clear") && (int)mzt_json_num(mzt_json_get(args, "rating"), -1) == rating);
    mzt_json_free(msg);
}

static void highlight(mzt_view view, int row) {
    mzt_ui_set_view(ui, view);
    ui->player_focus = 0;
    if (view == MZT_VIEW_LIBRARY) ui->lib_focus_panel = MZT_LP_TRACKS;
    draw();
    if (row >= 0) mzt_sel_set_single(ui, row);
    else mzt_sel_clear(ui);
    draw();
    CHECK(ui->focused_row == row);
}

static const char *path_of(int row) {
    for (int i = 0; i < ui->vis_row_count; ++i)
        if (ui->vis_rows[i].global_index == row) return ui->vis_rows[i].path;
    return "";
}

static void test_rating(void) {
    static const mzt_view views[] = {MZT_VIEW_QUEUE, MZT_VIEW_LIBRARY};
    CHECK(mzt_ipc_has_active_track(st) && st->current_path[0]);
    for (size_t v = 0; v < SDL_arraysize(views); ++v) {
        highlight(views[v], 3);
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s", path_of(3));
        CHECK(path[0] && strcmp(path, st->current_path));
        CHECK(views[v] != MZT_VIEW_LIBRARY || !strcmp(path, "/invented/3.flac"));
        drain();
        key(SDLK_4, SDL_KMOD_CTRL, false);
        CHECK(!ui->ctx_menu.open && ui->focused_row == 3 && ui->view == views[v]);
        expect_rating(path, 80);
        /* A held key rates once. */
        key(SDLK_4, SDL_KMOD_CTRL, true);
        mzt_json *none;
        CHECK(sent("rate", &none) == 0);
        key(SDLK_0, SDL_KMOD_CTRL, false);
        expect_rating(path, 0);
    }

    /* Nothing highlighted, or the keyboard in the player: the playing song, which the runtime names. */
    highlight(MZT_VIEW_QUEUE, -1);
    drain();
    key(SDLK_1, SDL_KMOD_CTRL, false);
    expect_rating(st->current_path, 20);
    highlight(MZT_VIEW_QUEUE, 3);
    ui->player_focus = ID_BTN_PLAY;
    drain();
    key(SDLK_5, SDL_KMOD_CTRL, false);
    expect_rating(st->current_path, 100);
    ui->player_focus = 0;

    /* A highlighted row that is scrolled away is not swapped for the playing song. */
    highlight(MZT_VIEW_QUEUE, 3);
    ui->focused_row = 100000;
    drain();
    key(SDLK_2, SDL_KMOD_CTRL, false);
    mzt_json *none;
    CHECK(sent("rate", &none) == 0);
    mzt_sel_clear(ui);
}

static void expect_volume(double percent) {
    mzt_json *msg;
    CHECK(sent("volume", &msg) >= 1);
    CHECK(fabs(mzt_json_num(mzt_json_get(mzt_json_get(msg, "args"), "percent"), -1.0) - percent) < 0.01);
    mzt_json_free(msg);
}

static void test_volume(void) {
    static const mzt_view views[] = {MZT_VIEW_QUEUE, MZT_VIEW_LIBRARY, MZT_VIEW_PLAYLISTS, MZT_VIEW_SEARCH, MZT_VIEW_HISTORY};
    for (size_t v = 0; v < SDL_arraysize(views); ++v) {
        mzt_ui_set_view(ui, views[v]);
        draw();
        ui->volume_step_ms = -1e9;
        st->volume_percent = 50.0;
        drain();
        key(SDLK_UP, SDL_KMOD_CTRL, false);
        expect_volume(55.0);
        /* The player has not answered yet. */
        key(SDLK_UP, SDL_KMOD_CTRL, true);
        key(SDLK_UP, SDL_KMOD_CTRL, true);
        expect_volume(65.0);
        key(SDLK_DOWN, SDL_KMOD_CTRL, false);
        expect_volume(60.0);
    }
    ui->volume_step_ms = -1e9;
    st->volume_percent = 98.0;
    ui->player_focus = ID_BTN_VOL_ICON;
    draw();
    CHECK(ui->player_focus == ID_BTN_VOL_ICON);
    drain();
    key(SDLK_UP, SDL_KMOD_NONE, false);
    expect_volume(100.0);
    ui->player_focus = 0;
}

/* The Rating menu of the highlighted song teaches the keys. Another song's menu does not. */
static void test_menu_hints(void) {
    highlight(MZT_VIEW_QUEUE, 3);
    gishur_box row;
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE + 3U * 16U, &row));
    CHECK(mzt_ui_open_context_menu_at(ui, row.x + 80.0f, row.y + 4.0f, st));
    for (int on = 1; on >= 0; --on) {
        if (!on) ui->ctx_menu.target_row = 5;
        int hints = 0;
        for (int i = 0; i < ui->ctx_menu.submenu_count; ++i)
            for (int j = 0; j < ui->ctx_menu.submenus[i].count; ++j) {
                const mzt_ctx_item *item = &ui->ctx_menu.submenus[i].items[j];
                const char *hint = mzt_context_key_hint(ui, st, item);
                if (!hint || strncmp(hint, "Ctrl+", 5U)) continue;
                CHECK((item->label[0] == 'C' && hint[5] == '0') || item->label[0] == hint[5]);
                ++hints;
            }
        CHECK(hints == (on ? 6 : 0));
    }
    mzt_ctx_menu_close(ui);
}

static void test_own_binding_wins(void) {
    mzt_key_seq mine;
    CHECK(mzt_kb_parse_seq("Ctrl+4", &mine));
    highlight(MZT_VIEW_QUEUE, 3);
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_history", &mine, 1);
    drain();
    key(SDLK_4, SDL_KMOD_CTRL, false);
    mzt_json *none;
    CHECK(ui->view == MZT_VIEW_HISTORY && sent("rate", &none) == 0);
}

int main(void) {
    mzt_paths paths = {0};
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
    ui = renderer ? mzt_ui_create(mzt_renderer_measure_core(renderer)) : NULL;
    ipc = mzt_ipc_create();
    CHECK(renderer && ui && ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ipc_load_demo_fixture(ipc);
    st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    draw();
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->hello_done = true;
    load_library();

    test_rating();
    test_volume();
    test_menu_hints();
    test_own_binding_wins();

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    return 0;
}
