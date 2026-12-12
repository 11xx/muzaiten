#include "ipc.h"
#include "ui_catalogue_cache.h"
#include "ui_internal.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "catalogue cache line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

#define SESSION "\"route_id\":\"route\",\"session\":{\"extension_id\":\"fixture\",\"connection_id\":\"one\"," \
                "\"connection_generation\":1,\"process_generation\":42},\"collection_kind\":\"finite\","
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
    free(st);
    free(ui);
}

int main(void) {
    anchor();
    const char *root = getenv("MUZAITEN_STATE_ROOT");
    CHECK(root && *root);
    char dir[PATH_MAX];
    int n = snprintf(dir, sizeof(dir), "%s/cache-test-XXXXXX", root);
    CHECK(n > 0 && (size_t)n < sizeof(dir) && mkdtemp(dir));
    strcpy(paths.cache_dir, dir);
    strcpy(paths.state_dir, dir);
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
    strcpy(paths.state_dir, dir);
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
    CHECK(state->ext_cached && !state->ext_has_more && !state->ext_next_cursor[0]);
    mzt_ipc_catalogue_tick(client, &paths, 402000, true);
    quiet();
    mzt_ipc_catalogue_tick(client, &paths, 403000, true);
    reply(command("catalogue-detail", "fresh-secret"), ROOT SESSION "\"serial\":6,\"total_count\":2,\"items\":[{\"title\":\"Last\"}]");
    CHECK(!state->ext_cached && state->ext_item_count == 2 && !strcmp(state->ext_items[0].title, "New"));
    CHECK(state->ext_detail_serial == 6 && state->ext_items[0].item_serial == 6);
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"extensions\",\"connection_id\":\"two\"}\n") > 0);
    CHECK(mzt_ipc_poll(client, 0));
    mzt_ipc_catalogue_tick(client, &paths, 409000, true);
    quiet();
    CHECK(dprintf(peer, "{\"type\":\"delta\",\"domain\":\"extensions\",\"connection_id\":\"one\"}\n") > 0);
    CHECK(mzt_ipc_poll(client, 0));
    mzt_ipc_catalogue_tick(client, &paths, 410000, true);
    unsigned long long failed = command("catalogue-detail", "list");
    CHECK(dprintf(peer, "{\"request_id\":%llu,\"ok\":false,\"error\":\"offline\"}\n", failed) > 0);
    CHECK(mzt_ipc_poll(client, 0) && state->ext_cached && state->ext_item_count == 2);
    CHECK(!mzt_ipc_ext_catalogue_direct_action_root(client, "play_now"));
    mzt_ipc_catalogue_tick(client, &paths, 440000, false);
    mzt_ipc_catalogue_tick(client, &paths, 441000, true);
    reply(command("catalogue-detail", "list"), ROOT FULL);
    mzt_ipc_catalogue_tick(client, &paths, 621001, true);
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
    return 0;
}
