#include "ipc.h"
#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_catalogue_cache.h"
#include "ui_internal.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "catalogue cache line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

#define BINDING "\"route_id\":\"route\",\"session\":{\"extension_id\":\"fixture\",\"connection_id\":\"one\"," \
                "\"connection_generation\":1,\"process_generation\":42},"
#define SESSION BINDING "\"collection_kind\":\"finite\","
#define FIRST "{\"title\":\"First\",\"playable\":true,\"source\":{\"service\":\"svc\",\"item\":\"track\",\"key\":\"opaque-secret\"}," \
              "\"artwork\":{\"handle\":\"art-secret\",\"ref\":\"art-secret\"},\"occurrence_key\":\"occ-secret\"}"
#define ROOT "\"item\":{\"title\":\"Record\",\"kind\":\"playlist\",\"source\":{\"service\":\"svc\",\"item\":\"playlist\",\"key\":\"list\"}},"
#define FULL SESSION "\"serial\":3,\"total_count\":2,\"items\":[" FIRST ",{\"title\":\"Second\"}]"
#define SHELF ",\"presentation\":{\"components\":[{\"kind\":\"shelf\",\"title\":\"Featured\",\"rows\":[1,0]," \
              "\"next_cursor\":\"shelf-secret\"},{\"kind\":\"action\",\"action\":\"act-secret\",\"title\":\"Play\"}]}"

static mzt_ipc *client;
static const mzt_ipc_state *state;
static int peer;
static mzt_paths paths;

static unsigned long long command(const char *expected, const char *part) {
    (void)mzt_ipc_poll(client, 0);
    char line[8192];
    size_t n = 0;
    while (n < sizeof(line) - 1) {
        CHECK(recv(peer, &line[n], 1, MSG_DONTWAIT) == 1);
        if (line[n++] == '\n') break;
    }
    line[n] = 0;
    CHECK(!expected || strstr(line, expected));
    CHECK(!part || strstr(line, part));
    mzt_json *parsed = mzt_json_parse(line, n);
    unsigned long long id = mzt_json_u64(mzt_json_get(parsed, "request_id"), 0);
    mzt_json_free(parsed);
    CHECK(id);
    return id;
}

static void reply(unsigned long long id, const char *fields) {
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":true,%s}\n", id, fields) > 0);
    CHECK(mzt_ipc_poll(client, 0));
}

static void start(const char *connection, const char *brand) {
    int sockets[2];
    client = mzt_ipc_create();
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    peer = sockets[1];
    CHECK(client && mzt_ipc_attach_socket(client, sockets[0]));
    state = mzt_ipc_get_state(client);
    for (int i = 0; i < 5; ++i) command(NULL, NULL);
    mzt_ipc_catalogue_tick(client, &paths, 0, true);
    CHECK(mzt_ipc_ext_catalogue_open(client, "fixture", "home"));
    CHECK(mzt_ipc_ext_accounts_list(client, "fixture"));
    unsigned long long open_id = command("catalogue-open", NULL);
    unsigned long long accounts = command("accounts-list", NULL);
    char fields[512];
    snprintf(fields, sizeof(fields), "\"route_id\":\"route\",\"extension_id\":\"fixture\",\"destination\":\"home\","
             "\"connection_id\":\"%s\",\"connection_generation\":1", connection);
    reply(open_id, fields);
    CHECK(!state->ext_cached);
    snprintf(fields, sizeof(fields), "\"extension_id\":\"fixture\",\"accounts\":[{\"active\":true,\"id\":\"%s\"}]", brand);
    reply(accounts, fields);
}

static void stop(void) {
    mzt_ipc_destroy(client);
    close(peer);
}

static void quiet(void) {
    char b;
    (void)mzt_ipc_poll(client, 0);
    CHECK(recv(peer, &b, 1, MSG_DONTWAIT) < 0);
}

static void check_storage(const char *directory) {
    DIR *dir = opendir(directory);
    CHECK(dir);
    size_t count = 0;
    for (struct dirent *e; (e = readdir(dir)); ) {
        if (e->d_name[0] == '.') continue;
        ++count;
        char file[PATH_MAX + 512];
        snprintf(file, sizeof(file), "%s/%s", directory, e->d_name);
        FILE *f = fopen(file, "rb");
        CHECK(f);
        char data[16384];
        size_t n = fread(data, 1, sizeof(data), f);
        CHECK(n && feof(f));
        fclose(f);
        for (size_t i = 0; i + 6 <= n; ++i) CHECK(memcmp(data + i, "secret", 6));
        CHECK(!truncate(file, 9));
    }
    closedir(dir);
    CHECK(count > 0 && count <= 64);
}

static void anchor(void) {
    mzt_ui *ui = calloc(1, sizeof(*ui));
    mzt_ipc_state *st = calloc(1, sizeof(*st));
    CHECK(ui && st);
    mzt_ext_item items[] = {{.key = "repeat", .occurrence_key = "left"},
                            {.key = "repeat", .occurrence_key = "right"}, {.key = "inserted"}};
    int order[] = {0, 1, 2};
    float y[] = {10, 35, 60};
    st->ext_items = items;
    st->ext_item_count = 2;
    st->ext_cached = true;
    st->ext_content_id = 1;
    ui->ext_vis_order = order;
    ui->ext_vis_order_count = 2;
    ui->ext_vis_order_y = y;
    ui->ext_scroll_y = 12;
    ui->ext_last_vp_h = 40;
    ui->last_ext_max_scroll = 100;
    mzt_ext_cache_layout(ui, st);
    st->ext_cached = false;
    st->ext_item_count = 3;
    ui->ext_vis_order_count = 3;
    order[1] = 2;
    order[2] = 1;
    mzt_ext_cache_layout(ui, st);
    CHECK(ui->ext_cache_repaint && ui->ext_scroll_y == 37);
    mzt_ext_cache_layout(ui, st);
    CHECK(!ui->ext_cache_repaint && ui->ext_scroll_y == 37);
    st->ext_saved_tail = 2;
    mzt_ext_cache_layout(ui, st);
    st->ext_saved_tail = 0;
    order[1] = 1;
    order[2] = 2;
    mzt_ext_cache_layout(ui, st);
    CHECK(ui->ext_cache_repaint && ui->ext_scroll_y == 12);
    free(st);
    free(ui);
}

static void partial_feed(bool search) {
    start("one", search ? "search-paged" : "home-paged");
    if (search) {
        reply(command("catalogue-browse", NULL), FULL);
        CHECK(mzt_ipc_ext_catalogue_search(client, "query", NULL));
    }
    const char *cmd = search ? "catalogue-search" : "catalogue-browse";
    reply(command(cmd, NULL), BINDING "\"serial\":4,\"collection_kind\":\"unknown\","
          "\"next_cursor\":\"second\",\"items\":[" FIRST "]");
    CHECK(mzt_ipc_ext_catalogue_more(client, -1));
    reply(command(cmd, "second"), BINDING "\"serial\":5,\"collection_kind\":\"unknown\","
          "\"next_cursor\":\"third\",\"items\":[{\"title\":\"Anchor\"}]");
    mzt_ipc_catalogue_tick(client, &paths, 180001, true);
    mzt_ipc_catalogue_tick(client, &paths, 190000, false);
    mzt_ipc_catalogue_tick(client, &paths, 230000, true);
    quiet();
    CHECK(!state->ext_cached && state->ext_item_count == 2 && !strcmp(state->ext_items[1].title, "Anchor"));
    CHECK(state->ext_page_serial == 5 && mzt_ipc_ext_catalogue_more(client, -1));
    reply(command(cmd, "third"), BINDING "\"serial\":6,\"items\":[{}]");
    CHECK(state->ext_item_count == 3);
    stop();
}

static void reject_page(const char *part, const char *code) {
    unsigned long long id = command("catalogue-detail", part);
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":false,\"error\":\"offline\",\"code\":\"%s\"}\n", id, code) > 0);
    CHECK(mzt_ipc_poll(client, 0) && !state->ext_loading && state->ext_detail_load_failed);
}

static void finite_page(unsigned serial, unsigned count, const char *next) {
    char page[65536];
    int n = snprintf(page, sizeof(page), ROOT SESSION "\"serial\":%u,\"total_count\":700,"
                     "\"next_cursor\":\"%s\",\"items\":[", serial, next);
    CHECK(n > 0 && (size_t)n < sizeof(page));
    for (unsigned i = 0; i < count; ++i) {
        int written = snprintf(page + n, sizeof(page) - (size_t)n, "%s{\"title\":\"Track %u-%u\",\"playable\":true}",
                               i ? "," : "", serial, i);
        CHECK(written > 0 && (size_t)(n + written) + 2 < sizeof(page));
        n += written;
    }
    strcpy(page + n, "]");
    reply(command("catalogue-detail", NULL), page);
}

static void long_playlist(void) {
    start("one", "long");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "list", "playlist"));
    finite_page(10, 700, "");
    mzt_ext_item previous = state->ext_items[1];
    int rows[] = {0, 1};
    CHECK(mzt_ipc_ext_catalogue_direct_action_rows(client, "play_now", rows, 2, true, 1, true));
    reply(command("catalogue-direct-action", "\"serial\":10"), "\"accepted\":true");
    mzt_ipc_catalogue_tick(client, &paths, 5001, true);
    quiet();
    CHECK(!state->ext_cached && state->ext_detail_serial == 10);
    mzt_ipc_catalogue_tick(client, &paths, 180001, true);
    CHECK(!state->ext_cached && state->ext_quiet_refresh && state->ext_detail_serial == 10 &&
          state->ext_items[0].playable);
    finite_page(11, 50, "second");
    CHECK(!state->ext_cached && state->ext_item_count == 700 && state->ext_items[49].playable);
    CHECK(!state->ext_items[50].item_serial);
    CHECK(!mzt_ipc_ext_catalogue_direct_action_item(client, "play_now", &previous, true));
    CHECK(!mzt_ipc_ext_catalogue_action(client, true, 10, 0, "svc", "track", "stale"));
    CHECK(!mzt_ipc_ext_catalogue_direct_action(client, "play_now", 50, true));
    int mixed[] = {0, 50};
    CHECK(!mzt_ipc_ext_catalogue_direct_action_rows(client, "play_now", mixed, 2, true, 0, true));
    quiet();
    CHECK(mzt_ipc_ext_catalogue_direct_action_rows(client, "play_now", rows, 2, true, 1, true));
    reply(command("catalogue-direct-action", "\"serial\":11"), "\"accepted\":true");
    mzt_ipc_catalogue_tick(client, &paths, 181502, true);
    reject_page("second", "upstream_unavailable");
    CHECK(state->ext_item_count == 700 && state->ext_detail_serial == 11 && state->ext_has_more);
    CHECK(mzt_ipc_ext_catalogue_direct_action_item(client, "play_now", &state->ext_items[1], true));
    reply(command("catalogue-direct-action", "\"serial\":11"), "\"accepted\":true");
    CHECK(mzt_ipc_ext_catalogue_more(client, -1));
    CHECK(!mzt_ipc_ext_catalogue_more(client, -1));
    finite_page(12, 50, "third");
    CHECK(state->ext_items[0].item_serial == 12 && state->ext_items[99].item_serial == 12);
    CHECK(!state->ext_items[100].item_serial && !state->ext_detail_load_failed);
    CHECK(mzt_ipc_ext_catalogue_more(client, -1));
    reject_page("third", "stale_cursor");
    CHECK(mzt_ipc_ext_catalogue_more(client, -1));
    CHECK(state->ext_cached && !state->ext_detail_serial && !state->ext_has_more);
    finite_page(13, 50, "new");
    CHECK(mzt_ipc_ext_catalogue_more(client, -1));
    finite_page(14, 50, "");
    CHECK(state->ext_item_count == 700 && state->ext_cached && state->ext_cached_complete);
    CHECK(!strcmp(state->ext_items[0].title, "Track 10-0") && !strcmp(state->ext_items[699].title, "Track 10-699"));
    CHECK(!mzt_ipc_ext_catalogue_direct_action(client, "play_now", 0, true));
    CHECK(mzt_ipc_ext_catalogue_more(client, -1));
    finite_page(15, 700, "");
    CHECK(state->ext_item_count == 700 && state->ext_detail_serial == 15 && !state->ext_cached);
    stop();
    start("one", "long");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "list", "playlist"));
    CHECK(state->ext_cached && state->ext_item_count == 700 && !state->ext_detail_serial);
    finite_page(16, 50, "disk-page");
    CHECK(state->ext_items[49].item_serial == 16 && !state->ext_items[50].item_serial);
    CHECK(mzt_ipc_ext_catalogue_more(client, -1));
    finite_page(17, 50, "disk-page");
    CHECK(state->ext_cached && !state->ext_detail_serial && state->ext_item_count == 700);
    CHECK(mzt_ipc_ext_catalogue_more(client, -1));
    reply(command("catalogue-detail", "\"refresh\":true"), ROOT SESSION "\"serial\":18,\"total_count\":1,\"items\":[" FIRST "]");
    CHECK(!state->ext_cached && state->ext_detail_serial == 18 && state->ext_item_count == 1);
    stop();
}

static mzt_ui *catalogue_ui(mzt_renderer **out) {
    mzt_paths config;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &config));
    char why[512] = "";
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &config, 0, why, sizeof(why));
    CHECK(renderer);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_paths(ui, &config);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    *out = renderer;
    return ui;
}

static bool frame_has(const umber_frame *frame, const char *text) {
    for (uint32_t i = 0; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->text && cmd->length == strlen(text) && !memcmp(cmd->text, text, cmd->length)) return true;
    }
    return false;
}

static void refresh_gestures(void) {
    start("one", "gestures");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "list", "playlist"));
    finite_page(20, 700, "");
    mzt_renderer *renderer;
    mzt_ui *ui = catalogue_ui(&renderer);
    mzt_access *accessibility = mzt_access_create();
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
    mzt_ipc_catalogue_tick(client, &paths, 180001, true);
    finite_page(21, 50, "cursor-50");
    const int rows[] = {150, 348, 699};
    unsigned confirmed = 50;
    double now = 180002;
    for (int i = 0; i < 3; ++i) {
        int row = rows[i];
        ui->ext_scroll_y = fmin(ui->last_ext_max_scroll, ui->ext_vis_order_y[row] - 100);
        double anchor = ui->ext_scroll_y;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
        char label[80];
        snprintf(label, sizeof(label), "Refreshing...");
        CHECK(frame_has(&frame, label));
        CHECK(!frame_has(&frame, "confirmed"));
        CHECK(frame_has(&frame, "Saved"));
        mzt_ui_post_draw_scrub(ui);
        const ush_access_tree *tree = mzt_access_build(accessibility, ui, state, 1280, 640, true);
        CHECK(tree);
        const ush_access_node *target = NULL;
        bool progress = false;
        for (size_t j = 0; j < tree->count; ++j) {
            const ush_access_node *node = &tree->nodes[j];
            if (!strcmp(node->id, "extensions/refresh") && !strcmp(node->name, label)) progress = true;
            if (!strcmp(node->role, "row") && strstr(node->name, state->ext_items[row].title)) target = node;
        }
        CHECK(progress && target && strstr(target->name, "Saved"));
        CHECK(!mzt_ipc_ext_catalogue_direct_action(client, "play_now", row, true));
        SDL_Event enter = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_RETURN, .down = true}};
        if (i == 0) {
            mzt_ext_sel_set_single(ui, row, state->ext_item_count);
            CHECK(mzt_ui_handle_event(ui, &enter, client, NULL));
        } else if (i == 1) {
            SDL_Event click = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                .down = true, .clicks = 2, .x = target->x + 12, .y = target->y + target->height / 2}};
            CHECK(mzt_ui_handle_event(ui, &click, client, NULL));
        } else {
            CHECK(!mzt_access_action(ui, client, NULL, tree, &(ush_access_request){
                .op = "act.activate", .node = target->id, .revision = tree->revision}));
        }
        CHECK(mzt_ext_sel_focus(ui) == row && strstr(ui->status_notice, "confirm"));
        if (i == 0) {
            mzt_ipc_catalogue_tick(client, &paths, ++now, false);
            mzt_ipc_catalogue_tick(client, &paths, ++now, true);
            quiet();
            CHECK(mzt_ui_handle_event(ui, &enter, client, NULL));
        }
        while (confirmed <= (unsigned)row) {
            mzt_ipc_catalogue_tick(client, &paths, ++now, true);
            CHECK(state->ext_loading);
            mzt_ipc_catalogue_tick(client, &paths, ++now, true);
            confirmed += 50;
            char next[32] = "";
            if (confirmed < 700) snprintf(next, sizeof(next), "cursor-%u", confirmed);
            finite_page(20 + confirmed / 50, 50, next);
            quiet();
        }
        CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
        CHECK(ui->ext_scroll_y == anchor && state->ext_items[row].item_serial);
        if (i == 2) CHECK(!frame_has(&frame, "Saved"));
        if (i == 0) {
            tree = mzt_access_build(accessibility, ui, state, 1280, 640, true);
            bool available = false;
            CHECK(tree);
            for (size_t j = 0; j < tree->count; ++j) {
                const ush_access_node *node = &tree->nodes[j];
                if (strstr(node->name, "Track 24-0, Confirmed")) available = true;
            }
            CHECK(available);
            mzt_ext_sel_set_single(ui, row, state->ext_item_count);
            CHECK(mzt_ui_handle_event(ui, &enter, client, NULL));
            reply(command("catalogue-direct-action", "\"start_index\":150,\"with_continuation\":true"),
                  "\"accepted\":true");
        }
        enter.key.repeat = true;
        (void)mzt_ui_handle_event(ui, &enter, client, NULL);
        quiet();
        mzt_ui_post_draw_scrub(ui);
        mzt_ipc_catalogue_tick(client, &paths, ++now, true);
        quiet();
    }
    stop();

    start("one", "gestures");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "list", "playlist"));
    CHECK(state->ext_cached && state->ext_item_count == 700);
    reject_page("list", "upstream_unavailable");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
    CHECK(frame_has(&frame, "Saved view only") && frame_has(&frame, "Retry"));
    mzt_ui_post_draw_scrub(ui);
    mzt_ext_sel_set_single(ui, 699, state->ext_item_count);
    SDL_Event enter = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_RETURN, .down = true}};
    CHECK(mzt_ui_handle_event(ui, &enter, client, NULL));
    reply(command("catalogue-detail", "\"refresh\":true"), ROOT SESSION
          "\"serial\":40,\"total_count\":1,\"items\":[" FIRST "]");
    CHECK(state->ext_item_count == 1 && !state->ext_cached && !strcmp(state->ext_items[0].title, "First"));
    CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
    CHECK(!frame_has(&frame, "Saved") && !frame_has(&frame, "Retry"));
    mzt_ui_post_draw_scrub(ui);
    mzt_ipc_catalogue_tick(client, &paths, 1.0, true);
    quiet();
    mzt_access_destroy(accessibility);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    stop();
}

static void retry_saved_view(void) {
    mzt_renderer *renderer;
    mzt_ui *ui = catalogue_ui(&renderer);
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
    mzt_ext_page_input(ui, client, -1, 3.0, false);
    quiet();
    mzt_access *accessibility = mzt_access_create();
    const ush_access_tree *tree = mzt_access_build(accessibility, ui, state, 1280, 640, true);
    CHECK(tree);
    const ush_access_node *retry = NULL;
    for (size_t i = 0; i < tree->count; ++i) {
        const ush_access_node *node = &tree->nodes[i];
        if (!strncmp(node->id, "extensions/control", 18) && !strcmp(node->name, "Retry")) retry = node;
    }
    CHECK(retry && (retry->actions & USH_ACCESS_ACTIVATE));
    CHECK(!mzt_access_action(ui, client, NULL, tree, &(ush_access_request){
        .op = "act.activate", .node = retry->id, .revision = tree->revision}));
    mzt_access_destroy(accessibility);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
}

static void disconnected_prefetch(void) {
    int sockets[2];
    client = mzt_ipc_create();
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    peer = sockets[1];
    CHECK(client && mzt_ipc_attach_socket(client, sockets[0]));
    state = mzt_ipc_get_state(client);
    for (int i = 0; i < 5; ++i) command(NULL, NULL);
    mzt_ipc_catalogue_tick(client, &paths, 0, true);
    CHECK(mzt_ipc_ext_catalogue_open(client, "fixture", "home"));
    CHECK(mzt_ipc_ext_accounts_list(client, "fixture"));
    unsigned long long open_id = command("catalogue-open", NULL);
    unsigned long long accounts = command("accounts-list", NULL);
    reply(open_id, "\"route_id\":\"route\",\"extension_id\":\"fixture\",\"destination\":\"home\","
                   "\"connection_id\":\"one\",\"connection_generation\":1");
    reply(accounts, "\"extension_id\":\"fixture\",\"accounts\":[]");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(!state->ext_cached && state->ext_item_count == 2);
    stop();

    client = mzt_ipc_create();
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    peer = sockets[1];
    CHECK(client && mzt_ipc_attach_socket(client, sockets[0]));
    state = mzt_ipc_get_state(client);
    for (int i = 0; i < 5; ++i) command(NULL, NULL);
    CHECK(mzt_ipc_prefetch_ext_saved_view(client, &paths, "fixture", "one", 1, "home"));
    CHECK(state->ext_cached && state->ext_item_count == 2);
    CHECK(mzt_ipc_fetch_extensions_status(client));
    reply(command("extensions-status", NULL),
          "\"extensions\":[{\"id\":\"fixture\",\"name\":\"Fixture\",\"enabled\":true,"
          "\"has_catalogue\":true,\"connected\":true,\"connections\":["
          "{\"connection\":\"one\",\"generation\":1,\"connected\":false,\"retired\":false},"
          "{\"connection\":\"two\",\"generation\":2,\"connected\":true,\"retired\":false}]}]");
    CHECK(mzt_ipc_ext_catalogue_open(client, "fixture", "home"));
    CHECK(!state->ext_cached && state->ext_item_count == 0);
    stop();
}

int main(void) {
    anchor();
    const char *root = getenv("MUZAITEN_STATE_ROOT");
    CHECK(root && *root);
    char dir[PATH_MAX];
    int n = snprintf(dir, sizeof(dir), "%s/cache-test-XXXXXX", root);
    CHECK(n > 0 && (size_t)n < sizeof(dir) && mkdtemp(dir));
    strcpy(paths.cache_dir, dir);
    /* Keep the direct-mapped browse and detail slots distinct across runs. */
    strcpy(paths.state_dir, "catalogue-fixture");
    char storage[PATH_MAX + 64];
    snprintf(storage, sizeof(storage), "%s/umber/catalogue-v1", dir);
    start("one", "brand-secret");
    CHECK(access(storage, F_OK) != 0 && !state->ext_cached);
    reply(command("catalogue-browse", NULL), FULL SHELF);
    CHECK(state->ext_item_count == 2 && state->ext_action_count == 1);
    stop();
    strcpy(paths.state_dir, "other-profile");
    start("one", "brand-secret");
    CHECK(!state->ext_cached && !state->ext_item_count);
    stop();
    strcpy(paths.state_dir, "catalogue-fixture");
    start("two", "brand-secret");
    CHECK(!state->ext_cached && !state->ext_item_count);
    stop();
    start("one", "other-brand");
    CHECK(!state->ext_cached && !state->ext_item_count);
    stop();
    start("one", "brand-secret");
    CHECK(state->ext_cached && state->ext_loading && !state->ext_has_more && !state->ext_page_serial);
    CHECK(state->ext_section_count == 1 && state->ext_sections[0].row_indices[0] == 1 &&
          !state->ext_sections[0].has_more && !state->ext_sections[0].next_cursor[0]);
    CHECK(!state->ext_action_count && !state->ext_items[0].playable && !state->ext_items[0].key[0] &&
          !state->ext_items[0].artwork_handle[0] && !state->ext_items[0].artwork_ref[0] &&
          !state->ext_items[0].item_serial && !state->ext_session_route[0]);
    CHECK(!mzt_ipc_ext_catalogue_direct_action(client, "play_now", 0, false));
    CHECK(!mzt_ipc_ext_catalogue_action(client, false, 3, 1, "svc", "track", "stale"));
    mzt_ext_item stale = state->ext_items[0];
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(!state->ext_cached && state->ext_items[0].playable);
    CHECK(!mzt_ipc_ext_catalogue_direct_action_item(client, "play_now", &stale, false));
    CHECK(mzt_ipc_ext_catalogue_search(client, "query-secret", NULL));
    reply(command("catalogue-search", "query-secret"), FULL);
    CHECK(mzt_ipc_ext_catalogue_search(client, "other", NULL));
    CHECK(!state->ext_cached && !state->ext_item_count);
    unsigned long long late = command("catalogue-search", "other");
    CHECK(mzt_ipc_ext_catalogue_search(client, "query-secret", NULL) && state->ext_cached);
    reply(late, SESSION "\"serial\":9,\"items\":[]");
    CHECK(state->ext_cached && state->ext_item_count == 2);
    reply(command("catalogue-search", "query-secret"), FULL);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "list", "playlist"));
    reply(command("catalogue-detail", "list"), ROOT FULL);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "list", "playlist"));
    CHECK(state->ext_cached && state->ext_cached_complete && !state->ext_detail_serial);
    reply(command("catalogue-detail", NULL), ROOT SESSION "\"serial\":4,\"total_count\":2,\"items\":[{\"title\":\"Short\"}]");
    CHECK(state->ext_cached && state->ext_item_count == 2 && !strcmp(state->ext_items[0].title, "First"));
    mzt_ipc_catalogue_tick(client, &paths, 400000, false);
    quiet();
    mzt_ipc_catalogue_tick(client, &paths, 400001, true);
    unsigned long long refresh = command("catalogue-detail", "\"refresh\":true");
    mzt_ipc_catalogue_tick(client, &paths, 401000, true);
    quiet();
    reply(refresh, ROOT SESSION "\"serial\":5,\"total_count\":2,\"next_cursor\":\"fresh-secret\",\"items\":[{\"title\":\"New\"}]");
    CHECK(!state->ext_cached && state->ext_has_more && !strcmp(state->ext_next_cursor, "fresh-secret"));
    CHECK(state->ext_detail_serial == 5 && state->ext_item_count == 2 && !state->ext_items[1].item_serial);
    mzt_ipc_catalogue_tick(client, &paths, 402000, true);
    quiet();
    mzt_ipc_catalogue_tick(client, &paths, 403000, true);
    reply(command("catalogue-detail", "fresh-secret"), ROOT SESSION "\"serial\":6,\"total_count\":2,\"items\":[{\"title\":\"Last\"}]");
    CHECK(!state->ext_cached && state->ext_item_count == 2 && !strcmp(state->ext_items[0].title, "New"));
    CHECK(state->ext_detail_serial == 6 && state->ext_items[0].item_serial == 6);
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"extensions\",\"fields\":[\"extensions\"]}\n") > 0);
    CHECK(mzt_ipc_poll(client, 0));
    mzt_ipc_catalogue_tick(client, &paths, 409000, true);
    quiet();
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"extensions\",\"connection_id\":\"two\"}\n") > 0);
    CHECK(mzt_ipc_poll(client, 0));
    mzt_ipc_catalogue_tick(client, &paths, 409500, true);
    quiet();
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"extensions\",\"fields\":[\"signin\"],\"extension_id\":\"fixture\",\"connection_id\":\"one\"}\n") > 0);
    CHECK(mzt_ipc_poll(client, 0));
    mzt_ipc_catalogue_tick(client, &paths, 410000, true);
    unsigned long long failed = command("catalogue-detail", "list");
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":false,\"error\":\"offline\"}\n", failed) > 0);
    CHECK(mzt_ipc_poll(client, 0) && !state->ext_cached && state->ext_item_count == 2 && state->ext_detail_serial == 6);
    mzt_ipc_catalogue_tick(client, &paths, 416000, true);
    unsigned long long fatal = command("catalogue-detail", "list");
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":false,\"error\":\"Sign in required\",\"code\":\"auth_expired\",\"route_closed\":true}\n", fatal) > 0);
    CHECK(mzt_ipc_poll(client, 0) && state->ext_cached && state->ext_item_count == 2 && !state->ext_route_open);
    CHECK(!mzt_ipc_ext_catalogue_direct_action_root(client, "play_now"));
    retry_saved_view();
    unsigned long long reopen = command("catalogue-open", "fixture");
    CHECK(mzt_ipc_ext_accounts_list(client, "fixture"));
    unsigned long long accounts = command("accounts-list", NULL);
    reply(reopen, "\"route_id\":\"route\",\"extension_id\":\"fixture\",\"destination\":\"home\",\"connection_id\":\"one\",\"connection_generation\":1");
    reply(accounts, "\"extension_id\":\"fixture\",\"accounts\":[{\"active\":true,\"id\":\"brand-secret\"}]");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "list", "playlist"));
    CHECK(state->ext_cached && state->ext_item_count == 2);
    reply(command("catalogue-detail", "list"), ROOT FULL);
    CHECK(!state->ext_cached && state->ext_route_open && state->ext_item_count == 2);
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"extensions\",\"fields\":[\"catalogue_route_closed\"],\"route_id\":\"route\",\"extension_id\":\"fixture\"}\n") > 0);
    CHECK(mzt_ipc_poll(client, 0) && !state->ext_route_open && !state->ext_cached && state->ext_item_count == 2);
    CHECK(mzt_ipc_ext_catalogue_open(client, "fixture", "home"));
    reopen = command("catalogue-open", "fixture");
    CHECK(mzt_ipc_ext_accounts_list(client, "fixture"));
    accounts = command("accounts-list", NULL);
    reply(reopen, "\"route_id\":\"route\",\"extension_id\":\"fixture\",\"destination\":\"home\",\"connection_id\":\"one\",\"connection_generation\":1");
    reply(accounts, "\"extension_id\":\"fixture\",\"accounts\":[{\"active\":true,\"id\":\"brand-secret\"}]");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "list", "playlist"));
    reply(command("catalogue-detail", "list"), ROOT FULL);
    mzt_ipc_catalogue_tick(client, &paths, 446000, false);
    mzt_ipc_catalogue_tick(client, &paths, 447000, true);
    reply(command("catalogue-detail", "list"), ROOT FULL);
    mzt_ipc_catalogue_tick(client, &paths, 627001, true);
    reply(command("catalogue-detail", "list"), ROOT FULL);
    CHECK(!state->ext_cached && state->ext_item_count == 2);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "playlist", "mix", "playlist"));
    reply(command("catalogue-detail", "mix"), "\"item\":{\"source\":{\"service\":\"svc\",\"item\":\"playlist\",\"key\":\"mix\"}},"
          "\"detail_dynamic\":true,\"next_cursor\":\"generated-secret\"," FULL);
    mzt_ipc_catalogue_tick(client, &paths, 900000, true);
    quiet();
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "album", "lp", "release"));
    const char *album = "\"item\":{\"kind\":\"release\",\"title\":\"LP\",\"source\":{\"service\":\"svc\","
                        "\"item\":\"album\",\"key\":\"lp\"}}," FULL;
    reply(command("catalogue-detail", "lp"), album);
    CHECK(mzt_ipc_ext_catalogue_detail(client, "svc", "album", "lp", "release"));
    CHECK(state->ext_cached && !strcmp(state->ext_detail_title, "LP"));
    reply(command("catalogue-detail", "lp"), "\"route_id\":\"route\",\"serial\":8,\"session\":{\"extension_id\":\"fixture\","
          "\"connection_id\":\"one\",\"connection_generation\":2,\"process_generation\":42},\"items\":[]");
    CHECK(!state->ext_cached && !state->ext_item_count && !state->ext_route_open);
    stop();
    start("one", "brand-secret");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(mzt_ipc_ext_catalogue_search(client, "new", NULL));
    unsigned long long old = command("catalogue-search", "new");
    CHECK(mzt_ipc_ext_account_switch(client, "fixture", "other", NULL, NULL));
    reply(command("account-switch", NULL), "\"extension_id\":\"fixture\",\"account_id\":\"other\"");
    reply(command("accounts-list", NULL), "\"extension_id\":\"fixture\",\"accounts\":[{\"active\":true,\"id\":\"other\"}]");
    reply(old, FULL);
    CHECK(!state->ext_cached && !state->ext_item_count && state->ext_loading);
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(!state->ext_cached && state->ext_item_count == 2);
    for (unsigned i = 0; i < 80; ++i) {
        char term[64];
        snprintf(term, sizeof(term), "search-secret-%u", i);
        CHECK(mzt_ipc_ext_catalogue_search(client, term, NULL));
        CHECK(!state->ext_cached);
        reply(command("catalogue-search", term), FULL);
    }
    check_storage(storage);
    stop();
    start("one", "other");
    reply(command("catalogue-browse", NULL), FULL);
    CHECK(mzt_ipc_ext_catalogue_search(client, "search-secret-79", NULL));
    CHECK(!state->ext_cached && !state->ext_item_count);
    stop();
    partial_feed(false);
    partial_feed(true);
    long_playlist();
    refresh_gestures();
    disconnected_prefetch();
    return 0;
}
