#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "Queue paging line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

static mzt_ui *ui;
static mzt_renderer *renderer;
static mzt_ipc *ipc;
static mzt_access *accessibility;
static const ush_access_tree *tree;
static int peer;

static void push(const char *json) {
    CHECK(write(peer, json, strlen(json)) == (ssize_t)strlen(json));
    CHECK(write(peer, "\n", 1) == 1);
    (void)mzt_ipc_poll(ipc, 0);
    mzt_queue_page_sync(ui, ipc);
}

/* Separate viewport reads and acknowledgements from continuation commands. */
static uint64_t expect_more(int count, bool paging) {
    char wire[16384];
    (void)mzt_ipc_poll(ipc, 0);
    ssize_t n = recv(peer, wire, sizeof(wire) - 1, MSG_DONTWAIT);
    if (n < 0) n = 0;
    wire[n] = '\0';
    uint64_t id = 0;
    for (char *line = strtok(wire, "\n"); line; line = strtok(NULL, "\n")) {
        mzt_json *doc = mzt_json_parse(line, strlen(line));
        CHECK(doc);
        if (!strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "queue-load-more")) {
            const mzt_json *args = mzt_json_get(doc, "args");
            CHECK(args && args->type == MZT_JSON_OBJECT);
            CHECK(paging ? mzt_json_bool(mzt_json_get(args, "paging"), false) : !args->u.obj.len);
            id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0);
            CHECK(id);
            --count;
        }
        mzt_json_free(doc);
    }
    CHECK(!count);
    return id;
}

static void reply(uint64_t id, const char *fields) {
    char json[512];
    snprintf(json, sizeof(json), "{\"request_id\":%llu,%s}", (unsigned long long)id, fields);
    push(json);
}

static void key(SDL_Keycode code, SDL_Keymod mods) {
    SDL_Event ev = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mods}};
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static const ush_access_node *draw(bool sidebar) {
    umber_frame f;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &f));
    tree = mzt_access_build(accessibility, ui, st, 1280, 640, true);
    CHECK(tree);
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].id, sidebar ? "frame/load-queue" : "queue/load-more")) return &tree->nodes[i];
    return NULL;
}

static void wheel(gishur_box vp, float y) {
    CHECK(mzt_ui_handle_wheel(ui, vp.x + 15, vp.y + 15, y, false, true, ipc));
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    accessibility = mzt_access_create();
    CHECK(ui && ipc && accessibility);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    peer = pair[1];
    CHECK(mzt_ipc_attach_smoke_socket(ipc, pair[0]));
    expect_more(0, false);
    push("{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}");
    push("{\"ok\":true,\"subscribed\":true}");
    push("{\"ok\":true,\"queue_source\":{\"id\":\"a\"},\"queue\":{\"queue_can_generate\":true,\"autoplay\":false}}");
    push("{\"ok\":true,\"revision\":1,\"total\":2,\"tracks\":[{\"index\":0,\"occurrence_id\":\"first\"},"
         "{\"index\":1,\"occurrence_id\":\"second\"}]}");
    push("{\"ok\":true}");
    const ush_access_node *button = draw(false);
    CHECK(button && !strcmp(button->name, "Load more tracks") && button->actions);
    gishur_box vp, row;
    CHECK(mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &vp));
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE + 16, &row));
    CHECK(ui->last_table_total_rows == 2 && ui->vis_row_count == 2);
    CHECK(button->y >= row.y + row.height && button->y < row.y + row.height + 8);
    CHECK(fabs(button->x + button->width * 0.5 - vp.x - vp.width * 0.5) < 1);
    wheel(vp, -1);
    key(SDLK_END, SDL_KMOD_NONE);
    CHECK(ui->focused_row == 1);
    expect_more(0, false);
    CHECK(!mzt_access_action(ui, ipc, NULL, tree, &(ush_access_request){
        .op="act.activate", .node=button->id, .revision=tree->revision}));
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    uint64_t id = expect_more(1, false);
    button = draw(false);
    CHECK(button && !button->actions && !strcmp(button->name, "Loading more tracks..."));
    reply(id, "\"ok\":false,\"error\":\"fixture error\"");
    button = draw(false);
    CHECK(button && button->actions && !strcmp(button->name, "Retry loading tracks"));
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    reply(expect_more(1, false), "\"ok\":true,\"loading\":true");
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":3,\"queue_revision\":2,"
         "\"dynamic_queue_loading\":false,\"dynamic_queue_has_more\":true,\"queue_continuation_kind\":\"finite\"}");
    CHECK(draw(false));
    expect_more(0, false);
    wheel(vp, 1);
    expect_more(0, false);
    wheel(vp, -1);
    wheel(vp, -1);
    reply(expect_more(1, true), "\"ok\":true,\"loading\":true");
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":4,\"queue_revision\":3,\"dynamic_queue_loading\":false}");
    reply(expect_more(1, true), "\"ok\":true,\"loading\":true");
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":5,\"queue_revision\":4,\"dynamic_queue_loading\":false}");
    expect_more(0, false);
    ui->layout.show_right_sidebar = ui->layout.show_right_queue = true;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->lib_focus_panel = MZT_LP_QUEUE;
    button = draw(true);
    CHECK(button && !strcmp(button->name, "Load more tracks"));
    vp = ui->rs_queue_vp;
    CHECK(fabs(button->x + button->width * 0.5 - vp.x - vp.width * 0.5) < 1);
    CHECK(button->y >= vp.y + 5.0f * (float)mzt_rs_queue_row_height(ui));
    expect_more(0, false);
    wheel(vp, -1);
    reply(expect_more(1, true), "\"ok\":false,\"error\":\"fixture error\"");
    wheel(vp, -1);
    expect_more(0, false);
    CHECK(draw(true));
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    reply(expect_more(1, false), "\"ok\":true,\"loading\":true");
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":100,\"queue_revision\":5,"
         "\"dynamic_queue_loading\":false,\"queue_continuation_kind\":\"generated\",\"status\":{\"autoplay\":true}}");
    CHECK(!draw(true));
    key(SDLK_END, SDL_KMOD_NONE);
    CHECK(draw(true));
    wheel(vp, -1);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_continuation_kind\":\"unknown\"}");
    wheel(vp, -1);
    key(SDLK_END, SDL_KMOD_NONE);
    expect_more(0, false);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    CHECK(!draw(false));
    key(SDLK_END, SDL_KMOD_NONE);
    CHECK(draw(false) && ui->focused_row == 99 && ui->last_table_total_rows == 100);
    expect_more(0, false);
    ui->queue_scroll_y -= QUEUE_FOOTER_H * 0.5;
    button = draw(false);
    CHECK(button && button->height > 0 && button->height < 24);
    CHECK(mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &vp));
    CHECK(button->y + button->height <= vp.y + vp.height);
    CHECK(!mzt_access_action(ui, ipc, NULL, tree, &(ush_access_request){
        .op="act.activate", .node=button->id, .revision=tree->revision}));
    id = expect_more(1, false);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":101,\"queue_revision\":6,"
         "\"status\":{\"queue_source\":{\"id\":\"b\"},\"queue_continuation_kind\":\"finite\"}}");
    reply(id, "\"ok\":true,\"loading\":true,\"status\":{\"queue_revision\":5,\"queue_source\":{\"id\":\"a\"}}");
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(!mzt_queue_busy(st) && st->queue_revision == 6 && !strcmp(st->queue_session_id, "b"));
    expect_more(0, false);
    (void)draw(false);
    key(SDLK_END, SDL_KMOD_NONE);
    id = expect_more(1, true);
    wheel(vp, 1);
    reply(id, "\"ok\":true,\"loading\":true");
    double anchor = ui->queue_scroll_y;
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":102,\"queue_revision\":7,\"dynamic_queue_loading\":false}");
    (void)draw(false);
    CHECK(ui->queue_scroll_y == anchor);
    expect_more(0, false);
    key(SDLK_END, SDL_KMOD_NONE);
    reply(expect_more(1, true), "\"ok\":true,\"loading\":true");
    umber_frame resized;
    CHECK(mzt_ui_build_frame(ui, 1280, 655, st, renderer, &resized));
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":103,\"queue_revision\":8,\"dynamic_queue_loading\":false}");
    expect_more(0, false);
    key(SDLK_END, SDL_KMOD_NONE);
    reply(expect_more(1, true), "\"ok\":true,\"has_more\":false,\"queue_can_generate\":true,"
          "\"queue_continuation_kind\":\"none\",\"loading\":false");
    button = draw(false);
    CHECK(button && !strcmp(button->name, "Load more tracks"));
    key(SDLK_END, SDL_KMOD_NONE);
    expect_more(0, false);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_can_generate\":false}");
    CHECK(!draw(false));
    mzt_access_destroy(accessibility);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    puts("Umber Queue paging passed");
    return 0;
}
