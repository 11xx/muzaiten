/* The find box above the listening history: opening it, sending the text, paging, clearing and its place in the toolbar. */
#include "json.h"
#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "history find line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static mzt_ui *ui;
static mzt_ipc *client;
static const mzt_ipc_state *state;
static mzt_renderer *renderer;
static umber_frame frame;
static int peer, lists;
static double now = 1000.0;
static struct { uint64_t id; int offset; char filter[128]; } last;

/* Answers everything except the history list, whose latest request stays in `last`. */
static void serve(void) {
    static char wire[65536];
    size_t used = 0U;
    (void)mzt_ipc_poll(client, 0);
    for (;;) {
        ssize_t n = recv(peer, wire + used, sizeof(wire) - used - 1U, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        CHECK(n > 0);
        used += (size_t)n;
        (void)mzt_ipc_poll(client, 0);
    }
    wire[used] = '\0';
    for (char *line = strtok(wire, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        mzt_json *msg = mzt_json_parse(line, strlen(line));
        CHECK(msg);
        uint64_t id = mzt_json_u64(mzt_json_get(msg, "request_id"), 0U);
        const char *command = mzt_json_str(mzt_json_get(msg, "command"), "");
        const mzt_json *args = mzt_json_get(msg, "args");
        if (!strcmp(command, "history-list")) {
            ++lists;
            last.id = id;
            last.offset = (int)mzt_json_i64(mzt_json_get(args, "offset"), -1);
            snprintf(last.filter, sizeof(last.filter), "%s", mzt_json_str(mzt_json_get(args, "filter"), "missing"));
        } else {
            char out[160];
            int n = snprintf(out, sizeof(out), "{\"request_id\":%llu,\"ok\":true,\"protocol_version\":2,"
                             "\"multiplexed_requests\":true,\"tracks\":[],\"total_listens\":900,\"destinations\":[]}\n", (unsigned long long)id);
            CHECK(write(peer, out, (size_t)n) == n);
        }
        mzt_json_free(msg);
    }
    (void)mzt_ipc_poll(client, 5);
}

static void rows(int offset, int count, int total) {
    static char out[65536];
    int n = snprintf(out, sizeof(out), "{\"request_id\":%llu,\"ok\":true,\"offset\":%d,\"total_listens\":%d,\"has_more\":%s,\"rows\":[",
                     (unsigned long long)last.id, offset, total, offset + count < total ? "true" : "false");
    for (int i = 0; i < count; ++i)
        n += snprintf(out + n, sizeof(out) - (size_t)n, "%s{\"id\":%d,\"listened_at_secs\":1700000000,\"track\":"
                      "{\"path\":\"/music/%d.flac\",\"title\":\"Listen %d\"}}", i ? "," : "", offset + i + 1, offset + i, offset + i);
    n += snprintf(out + n, sizeof(out) - (size_t)n, "]}\n");
    CHECK(n < (int)sizeof(out) && write(peer, out, (size_t)n) == n);
    (void)mzt_ipc_poll(client, 5);
}

static void draw(int width) {
    CHECK(mzt_ui_build_frame(ui, width, 640, state, renderer, &frame));
}

static void step(double ms) {
    now += ms;
    mzt_ui_sync_live_ipc(ui, client, now);
    serve();
    draw(1280);
}

static void key(SDL_Keycode code, SDL_Keymod mod) {
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mod, .down = true}};
    (void)mzt_ui_handle_event(ui, &event, client, NULL);
}

static void type(const char *text) {
    SDL_Event event = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = text}};
    CHECK(mzt_ui_handle_event(ui, &event, client, NULL));
}

static const mzt_hist_hit *hit(mzt_hist_hit_kind kind) {
    for (int i = 0; i < ui->hist_hit_count; ++i)
        if (ui->hist_hits[i].kind == kind) return &ui->hist_hits[i];
    return NULL;
}

static void click(const gishur_box *box) {
    float x = box->x + box->width * 0.5f, y = box->y + box->height * 0.5f;
    SDL_Event event = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = x, .y = y}};
    (void)mzt_ui_handle_event(ui, &event, client, NULL);
    event = (SDL_Event){.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT, .down = true, .clicks = 1, .x = x, .y = y}};
    (void)mzt_ui_handle_event(ui, &event, client, NULL);
    event = (SDL_Event){.button = {.type = SDL_EVENT_MOUSE_BUTTON_UP, .button = SDL_BUTTON_LEFT, .clicks = 1, .x = x, .y = y}};
    (void)mzt_ui_handle_event(ui, &event, client, NULL);
}

static bool shows(const char *text) {
    for (uint32_t i = 0U; i < frame.count; ++i)
        if (frame.commands[i].kind == UMBER_TEXT && frame.commands[i].text != NULL &&
            strstr(frame.commands[i].text, text) != NULL) return true;
    return false;
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    client = mzt_ipc_create();
    CHECK(ui && client);
    state = mzt_ipc_get_state(client);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    peer = pair[1];
    CHECK(mzt_ipc_attach_socket(client, pair[0]));
    for (int i = 0; i < 3; ++i) serve();
    CHECK(state->hello_done && state->protocol_version == 2);

    mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
    ui->history_subtab = 0;
    step(0);
    CHECK(lists == 1 && last.offset == 0 && last.filter[0] == '\0');
    rows(0, 200, 900);
    step(16);
    CHECK(state->history_count == 200U && shows("900 total listens") && shows("Find in history..."));

    /* Ctrl+F and the slash stay in the view and focus the box. */
    key(SDLK_F, SDL_KMOD_LCTRL);
    CHECK(ui->view == MZT_VIEW_HISTORY && ui->history_view.find_input.focused);
    key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(!ui->history_view.find_input.focused);
    key(SDLK_SLASH, SDL_KMOD_NONE);
    CHECK(ui->view == MZT_VIEW_HISTORY && ui->history_view.find_input.focused);

    /* Letters typed together make one request, and keys that act on the player are only text here. */
    type("r");
    step(16);
    type("a");
    key(SDLK_SPACE, SDL_KMOD_NONE);
    type(" ");
    type("\"n");
    step(16);
    CHECK(lists == 1);
    step(200);
    CHECK(lists == 2 && last.offset == 0 && !strcmp(last.filter, "ra \"n"));
    rows(0, 200, 210);
    step(16);
    CHECK(shows("210 matching listens") && shows("Listen 0"));

    /* The next page asks for the text whose rows are on screen, even while the box already holds more. */
    ui->history_view.tabs[0].y = 1.0e9;
    draw(1280);
    type("x");
    step(1);
    CHECK(lists == 3 && last.offset == 200 && !strcmp(last.filter, "ra \"n"));
    rows(200, 10, 210);
    step(200);
    CHECK(lists == 4 && last.offset == 0 && !strcmp(last.filter, "ra \"nx"));
    CHECK(ui->history_view.tabs[0].y == 0.0);
    rows(0, 0, 0);
    step(16);
    CHECK(shows("No listens match \"ra \"nx\"."));

    /* The button and Escape both bring everything back. */
    const mzt_hist_hit *clear = hit(MZT_HHIT_FIND_CLEAR);
    CHECK(clear);
    gishur_box box = clear->rect;
    click(&box);
    CHECK(ui->history_view.find_input.len == 0U);
    step(16);
    step(200);
    CHECK(lists == 5 && last.filter[0] == '\0');
    rows(0, 200, 900);
    step(16);
    box = hit(MZT_HHIT_FIND)->rect;
    click(&box);
    CHECK(ui->history_view.find_input.focused);
    type("sun");
    step(16);
    step(200);
    CHECK(lists == 6 && !strcmp(last.filter, "sun"));
    rows(0, 3, 3);
    step(16);

    /* Down leaves the box for the first row, and a finished search survives a look at another view. */
    key(SDLK_DOWN, SDL_KMOD_NONE);
    CHECK(!ui->history_view.find_input.focused && ush_selection_count(ui->history_view.selection) == 1U);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    step(16);
    mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
    step(16);
    CHECK(!strcmp(last.filter, "sun"));
    rows(0, 3, 3);
    step(16);
    CHECK(shows("3 matching listens"));
    ui->live_history_dirty = true;
    step(16);
    rows(0, 1, 1);
    step(16);
    CHECK(shows("1 matching listen, 1 shown"));

    /* Tab does not stay caught in the box. */
    key(SDLK_F, SDL_KMOD_LCTRL);
    key(SDLK_TAB, SDL_KMOD_NONE);
    CHECK(!ui->history_view.find_input.focused && !strcmp(p6_text_input_text(&ui->history_view.find_input), "sun"));

    /* A click outside the box ends typing. */
    key(SDLK_F, SDL_KMOD_LCTRL);
    CHECK(ui->history_view.find_input.focused);
    box = hit(MZT_HHIT_ROW)->rect;
    click(&box);
    CHECK(!ui->history_view.find_input.focused);

    /* The scrobblers have no such box, and neither shortcut reaches a hidden one. */
    ui->history_subtab = 1;
    step(16);
    CHECK(!hit(MZT_HHIT_FIND));
    key(SDLK_SLASH, SDL_KMOD_NONE);
    CHECK(!ui->history_view.find_input.focused);
    mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
    ui->history_subtab = 0;
    step(16);
    rows(0, 3, 3);

    /* The box never leaves its toolbar or covers the destinations. */
    for (int width = 360; width <= 1600; width += 40) {
        draw(width);
        const mzt_hist_hit *find = hit(MZT_HHIT_FIND), *dest = hit(MZT_HHIT_DEST_BTN);
        CHECK(find && dest);
        CHECK(find->rect.x >= dest->rect.x + dest->rect.width && find->rect.width >= 100.0f);
        CHECK(find->rect.x + find->rect.width <= (float)width);
    }

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(client);
    mzt_renderer_destroy(renderer);
    close(peer);
    puts("test_umber_history_find: PASS");
    return 0;
}
