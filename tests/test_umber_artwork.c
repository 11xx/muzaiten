#include "ui_internal.h"
#include "ui_access.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "artwork:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static int peer;
static mzt_ipc *ipc;
static const mzt_ipc_state *st;

static void push(const char *line) {
    CHECK(write(peer, line, strlen(line)) == (ssize_t)strlen(line));
    CHECK(write(peer, "\n", 1) == 1);
    (void)mzt_ipc_poll(ipc, 0);
}

static mzt_json *sync_command(void) {
    char wire[65536];
    (void)mzt_ipc_poll(ipc, 0);
    ssize_t n = recv(peer, wire, sizeof(wire) - 1, MSG_DONTWAIT);
    if (n <= 0) return NULL;
    wire[n] = 0;
    mzt_json *found = NULL;
    for (char *line = strtok(wire, "\n"); line; line = strtok(NULL, "\n")) {
        mzt_json *doc = mzt_json_parse(line, strlen(line));
        CHECK(doc);
        if (!strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "artwork-sync")) {
            CHECK(!found);
            found = doc;
        } else mzt_json_free(doc);
    }
    return found;
}

static void read_key(char out[288], bool forced) {
    mzt_json *doc = sync_command();
    CHECK(doc);
    const mzt_json *items = mzt_json_get(mzt_json_get(doc, "args"), "items");
    CHECK(mzt_json_len(items) == 1);
    const mzt_json *item = mzt_json_at(items, 0);
    CHECK(mzt_json_bool(mzt_json_get(item, "force_check"), false) == forced);
    CHECK(!mzt_json_bool(mzt_json_get(item, "resident"), true));
    CHECK(!mzt_json_bool(mzt_json_get(item, "prefer_release"), true));
    snprintf(out, 288, "%s", mzt_json_str(mzt_json_get(item, "key"), ""));
    CHECK(*out);
    mzt_json_free(doc);
}

static void result(const char *key, const char *fields) {
    char json[2048];
    snprintf(json, sizeof(json), "{\"type\":\"artwork-ready\",\"items\":[{\"key\":\"%s\",%s}]}", key, fields);
    push(json);
}

static void ownership(void) {
    mzt_ipc_state *route = calloc(1, sizeof(*route));
    CHECK(route);
    strcpy(route->ext_active_id, "music");
    strcpy(route->ext_route_id, "session");
    mzt_ext_item card = {.kind="album", .service="music", .key="item", .artwork_ref="same"};
    char a[384], b[384], public_key[384];
    mzt_ext_format_art_key(route, &card, public_key);
    strcpy(route->ext_connection_id, "A");
    mzt_ext_format_art_key(route, &card, a);
    strcpy(route->ext_connection_id, "B");
    mzt_ext_format_art_key(route, &card, b);
    CHECK(*a && *b && *public_key && strcmp(a, b) && strcmp(a, public_key) && strcmp(b, public_key));
    CHECK(mzt_ipc_artwork_apply_result(ipc, a, "same", "ready", true, "/a", 64, 64, 1));
    CHECK(!mzt_ipc_artwork_lookup(st, b, NULL, NULL) && !mzt_ipc_artwork_lookup(st, public_key, NULL, NULL));
    CHECK(mzt_ipc_artwork_apply_result(ipc, b, "same", "ready", true, "/b", 64, 64, 1));
    (void)mzt_ipc_artwork_handle_update(ipc, "same", "/foreign", false);
    CHECK(!strcmp(mzt_ipc_artwork_lookup(st, a, NULL, NULL), "/a"));
    CHECK(!strcmp(mzt_ipc_artwork_lookup(st, b, NULL, NULL), "/b"));
    route->ext_page_session.connection_generation++;
    mzt_ext_format_art_key(route, &card, a);
    CHECK(strcmp(a, b));
    route->ext_page_session.connection_generation--;
    strcpy(card.key, "other");
    mzt_ext_format_art_key(route, &card, a);
    CHECK(strcmp(a, b));
    strcpy(card.key, "item");
    strcpy(card.artwork_sha256, "updated");
    mzt_ext_format_art_key(route, &card, a);
    CHECK(strcmp(a, b));
    free(route);

    mzt_format_track_art_key("same", "music", "A", "same", "", "muzaiten-ext:music/i", "", "", "", a);
    mzt_format_track_art_key("same", "music", "B", "same", "", "muzaiten-ext:music/i", "", "", "", b);
    CHECK(strcmp(a, b));
    mzt_format_track_art_key("local:dir", "", "", "", "", "/album/1", "", "", "", a);
    mzt_format_track_art_key("local:dir", "", "", "", "", "/album/2", "", "", "", b);
    CHECK(strcmp(a, b));
}

static void generations(void) {
    mzt_art_sync_item item = {.key="local-owner", .source=MZT_ART_SRC_LOCAL, .tier=64, .file_path="/album/1"};
    char low[288], high[288], retry[288];
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(low, false);
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(high, false);
    CHECK(!strcmp(low, high));
    result(low, "\"status\":\"ready\",\"path\":\"/low\",\"tier\":64,\"content_id\":\"first\",\"palette\":\"01ffff000000000400\"");
    const mzt_art_entry *e = mzt_ipc_artwork_entry(st, item.key);
    CHECK(e && !strcmp(e->path, "/low") && e->palette_rgb == 0xffffff);
    item.tier = 512;
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(high, false);
    CHECK(strcmp(low, high));
    result(high, "\"status\":\"pending\",\"content_id\":\"other\"");
    result(low, "\"status\":\"definitive_missing\"");
    CHECK(e->status == MZT_ART_PENDING && !strcmp(e->path, "/low") && !strcmp(e->content_id, "first"));
    result(high, "\"status\":\"ready\",\"path\":\"/high\",\"tier\":512,\"content_id\":\"second\"");
    result(low, "\"status\":\"ready\",\"path\":\"/late\",\"tier\":64");
    CHECK(!strcmp(e->path, "/high") && e->palette_rgb < 0);
    item.tier = 64;
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(high, false);
    result(high, "\"status\":\"ready\",\"path\":\"/small\",\"tier\":64,\"content_id\":\"second\"");
    CHECK(e->status == MZT_ART_READY && e->delivered_tier == 512 && !strcmp(e->path, "/high"));
    CHECK(mzt_ipc_artwork_handle_update(ipc, item.key, "", true));
    result(high, "\"status\":\"ready\",\"path\":\"/late\",\"tier\":1024");
    CHECK(e->needs_recheck && !strcmp(e->path, "/high"));
    item.force_check = true;
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(retry, true);
    CHECK(strcmp(high, retry));
    CHECK(mzt_ipc_artwork_sync(ipc, 500, NULL, 0));
    mzt_json_free(sync_command());
    result(retry, "\"status\":\"missing\"");
    CHECK(!strcmp(e->path, "/high"));
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(high, true);
    result(retry, "\"status\":\"ready\",\"path\":\"/late\"");
    result(high, "\"status\":\"definitive_missing\"");
    CHECK(!*e->path && !*e->content_id && e->status == MZT_ART_DEFINITIVE_MISS);

    push("{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{\"track\":{\"path\":\"/album/1\"}}}");
    item = (mzt_art_sync_item){.key="__current__", .source=MZT_ART_SRC_CURRENT, .tier=256};
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(low, false);
    push("{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{\"artwork_path\":\"/old\",\"track\":{\"path\":\"/album/2\"}}}");
    result(low, "\"status\":\"ready\",\"path\":\"/stale\",\"tier\":256");
    CHECK(!*st->current_artwork_path && !mzt_ipc_artwork_lookup(st, item.key, NULL, NULL));
    push("{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{\"track\":{"
         "\"path\":\"muzaiten-ext:music/i\",\"extension_connection_id\":\"A\",\"extension_artwork_ref\":\"same\"}}}");
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(low, false);
    push("{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{\"track\":{"
         "\"path\":\"muzaiten-ext:music/i\",\"extension_connection_id\":\"B\",\"extension_artwork_ref\":\"same\"}}}");
    CHECK(mzt_ipc_artwork_sync(ipc, 500, &item, 1));
    read_key(high, false);
    result(high, "\"status\":\"ready\",\"path\":\"/account-b\",\"tier\":256");
    result(low, "\"status\":\"ready\",\"path\":\"/account-a\",\"tier\":512");
    CHECK(!strcmp(st->current_artwork_path, "/account-b"));
    push("{\"type\":\"delta\",\"domain\":\"playback\",\"status\":{\"track\":{"
         "\"path\":\"muzaiten-ext:music/i\",\"extension_artwork_ref\":\"same\"}}}");
    CHECK(!*st->current_artwork_path && !*st->current_ext_connection_id);
}

static void viewport(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    mzt_renderer *r = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &paths, 0, error, sizeof(error));
    CHECK(r);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(r));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, r);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    ui->layout.tracks_art_mode = MZT_ART_INLINE;
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, r, &frame));
    CHECK(ui->vis_row_count == 1 && ui->vis_rows[0].renders_artwork);
    char wire[288], second[288];
    mzt_ui_sync_live_ipc(ui, ipc, 1000);
    read_key(wire, false);
    result(wire, "\"status\":\"definitive_missing\"");
    mzt_ui_sync_live_ipc(ui, ipc, 1100);
    mzt_json_free(sync_command());
    mzt_ui_sync_live_ipc(ui, ipc, 60000);
    CHECK(!sync_command());
    mzt_access *accessibility = mzt_access_create();
    const ush_access_tree *tree = mzt_access_build(accessibility, ui, st, 1280, 640, true);
    CHECK(tree);
    bool described = false;
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].name, "Fixture") && strstr(tree->nodes[i].description, "No artwork found"))
            described = true;
    CHECK(described);
    CHECK(mzt_ui_execute_menu_action(ui, MZT_ACT_RETRY_ARTWORK, ipc, NULL));
    mzt_ui_sync_live_ipc(ui, ipc, 61000);
    read_key(second, true);
    CHECK(strcmp(wire, second));
    result(second, "\"status\":\"ready\",\"path\":\"/test-cover\",\"tier\":512");
    mzt_ui_sync_live_ipc(ui, ipc, 120000);
    CHECK(!sync_command());
    ui->vis_row_count = 0;
    mzt_ui_sync_live_ipc(ui, ipc, 121000);
    mzt_json_free(sync_command());
    ui->vis_row_count = 1;
    mzt_ui_sync_live_ipc(ui, ipc, 122000);
    read_key(wire, false);
    CHECK(strcmp(wire, second));
    CHECK(!strcmp(mzt_ipc_artwork_lookup(st, ui->vis_rows[0].artwork_key, NULL, NULL), "/test-cover"));
    char change[1024];
    snprintf(change, sizeof(change), "{\"type\":\"artwork-sources-changed\",\"keys\":[\"%s\",\"%s\"]}", second, wire);
    push(change);
    result(wire, "\"status\":\"ready\",\"path\":\"/obsolete\",\"tier\":512");
    CHECK(!strcmp(mzt_ipc_artwork_lookup(st, ui->vis_rows[0].artwork_key, NULL, NULL), "/test-cover"));
    mzt_ui_sync_live_ipc(ui, ipc, 123000);
    read_key(second, false);
    CHECK(strcmp(wire, second));
    result(second, "\"status\":\"definitive_missing\"");
    mzt_ui_sync_live_ipc(ui, ipc, 124000);
    mzt_json_free(sync_command());
    push(change);
    mzt_ui_sync_live_ipc(ui, ipc, 125000);
    CHECK(!sync_command());
    snprintf(change, sizeof(change), "{\"type\":\"artwork-sources-changed\",\"keys\":[\"%s\"]}", second);
    push(change);
    mzt_ui_sync_live_ipc(ui, ipc, 126000);
    read_key(wire, false);
    result(wire, "\"status\":\"ready\",\"path\":\"/recreated\",\"tier\":512");
    CHECK(!strcmp(mzt_ipc_artwork_lookup(st, ui->vis_rows[0].artwork_key, NULL, NULL), "/recreated"));
    mzt_access_destroy(accessibility);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(r);
}

int main(void) {
    int pair[2];
    ipc = mzt_ipc_create();
    CHECK(ipc && !socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    peer = pair[1];
    CHECK(mzt_ipc_attach_smoke_socket(ipc, pair[0]));
    st = mzt_ipc_get_state(ipc);
    push("{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}");
    push("{\"ok\":true,\"subscribed\":true}");
    push("{\"ok\":true,\"queue\":{}}");
    push("{\"ok\":true,\"revision\":1,\"total\":1,\"tracks\":[{\"index\":0,\"title\":\"Fixture\",\"path\":\"/album/1\",\"artwork_key\":\"local:dir\"}]}");
    push("{\"ok\":true}");
    ownership();
    viewport();
    generations();
    close(peer);
    mzt_ipc_destroy(ipc);
    puts("Umber artwork passed");
    return 0;
}
