#include "ui_internal.h"
#include "ui_access.h"
#include "json.h"

#include <poll.h>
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

static void pin7_menu_and_prefetch(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    mzt_renderer *r = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &paths, 0, error, sizeof(error));
    CHECK(r);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(r));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, r);

    /* 1. Active background smooth scroll must NOT spin continuous frames while an overlay/menu is open. */
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    ui->last_ext_max_scroll = 1200.0;
    ui->ext_scroll_y = 0.0;
    mzt_smooth_apply_wheel(&ui->ext_smooth, &ui->ext_scroll_y, 240.0, false, 1200.0, 1000.0);
    CHECK(mzt_ui_needs_continuous_frames(ui));
    ui->ext_dropdown_open = true;
    CHECK(!mzt_ui_needs_continuous_frames(ui));
    ui->ext_dropdown_open = false;
    ui->ctx_menu.open = true;
    CHECK(!mzt_ui_needs_continuous_frames(ui));
    ui->ctx_menu.open = false;
    mzt_smooth_cancel(&ui->ext_smooth);

    /* 2. Opening extensions dropdown when already loaded and rev unchanged does NOT refetch extensions-status
     *    or spin artwork-sync, and a cosmetic extensions push with unchanged readiness does NOT bump ext_ready_gen. */
    mzt_ipc_state *mut = (mzt_ipc_state *)st;
    mut->extensions_loaded = true;
    ui->live_ext_list_requested = false;
    ui->live_seen_ext_rev = st->extensions_push_rev;
    ui->live_seen_ext_ready_gen = st->ext_ready_gen;
    ui->live_art_current_requested = true;
    ui->live_art_current_gen_sent = st->current_track_gen;
    /* Settle initial one-shot library sync, then verify opening dropdown emits zero IPC traffic. */
    mzt_ui_sync_live_ipc(ui, ipc, 199000.0);
    {
        char drain_buf[4096];
        struct pollfd dpfd = {.fd = peer, .events = POLLIN};
        while (poll(&dpfd, 1, 10) > 0) {
            if (recv(peer, drain_buf, sizeof(drain_buf), MSG_DONTWAIT) <= 0) break;
        }
    }
    ui->live_ext_list_requested = false;
    ui->ext_dropdown_open = true;
    mzt_ui_sync_live_ipc(ui, ipc, 200000.0);
    mzt_json *cmd = NULL;
    struct pollfd pfd = {.fd = peer, .events = POLLIN};
    CHECK(poll(&pfd, 1, 20) == 0);
    ui->ext_dropdown_open = false;

    uint64_t ready_before = st->ext_ready_gen;
    push("{\"type\":\"delta\",\"domain\":\"extensions\",\"fields\":[\"extensions\"]}");
    CHECK(st->ext_ready_gen == ready_before);

    /* 3. Detail hero 512px (item_index == -1) must NOT bleed into P2 row prefetch tier. */
    mzt_ext_item items[2];
    memset(items, 0, sizeof(items));
    snprintf(items[0].key, sizeof(items[0].key), "track-0");
    snprintf(items[0].artwork_ref, sizeof(items[0].artwork_ref), "ref-0");
    snprintf(items[1].key, sizeof(items[1].key), "track-1");
    snprintf(items[1].artwork_ref, sizeof(items[1].artwork_ref), "ref-1");

    mzt_ext_item *saved_items = mut->ext_items;
    size_t saved_item_count = mut->ext_item_count;
    bool saved_open = mut->ext_route_open;
    bool saved_detail = mut->ext_in_detail;
    char saved_active[sizeof(mut->ext_active_id)];
    memcpy(saved_active, mut->ext_active_id, sizeof(saved_active));

    mzt_ext_vis_art vis_arr[2] = {
        {.item_index = -1, .size_px = 512, .is_detail = true},
        {.item_index = 0, .size_px = 64, .is_detail = true},
    };
    mzt_ext_vis_art *saved_vis_art = ui->ext_vis_art;
    int saved_vis_art_cap = ui->ext_vis_art_cap;
    int saved_vis_art_count = ui->ext_vis_art_count;

    mut->ext_route_open = true;
    mut->ext_in_detail = true;
    mut->ext_has_detail_root = false;
    snprintf(mut->ext_active_id, sizeof(mut->ext_active_id), "ext.test");
    mut->ext_items = items;
    mut->ext_item_count = 2U;
    ui->ext_vis_art = vis_arr;
    ui->ext_vis_art_cap = 2;
    ui->ext_vis_art_count = 2;
    ui->vis_row_count = 0;
    ui->vis_rs_row_count = 0;
    ui->art_scroll_velocity_vps = 0.0;
    ui->art_scroll_dir = 1.0;
    ui->live_seen_ext_rev = st->extensions_push_rev;
    ui->live_ext_list_requested = true;
    ui->live_seen_ext_ready_gen = st->ext_ready_gen;
    ui->art_sync_last_sent_ms = 0.0;

    mzt_ui_sync_live_ipc(ui, ipc, 210000.0);
    cmd = sync_command();
    CHECK(cmd != NULL);
    const mzt_json *arr = mzt_json_get(mzt_json_get(cmd, "args"), "items");
    CHECK(arr && mzt_json_len(arr) >= 2U);
    bool saw_prefetch_row1 = false;
    int row1_tier = 0;
    char row1_wire[288] = "";
    for (size_t i = 0U; i < mzt_json_len(arr); ++i) {
        const mzt_json *it = mzt_json_at(arr, i);
        const char *ref = mzt_json_str(mzt_json_get(it, "artwork_ref"), "");
        if (strcmp(ref, "ref-1") == 0) {
            saw_prefetch_row1 = true;
            row1_tier = (int)mzt_json_i64(mzt_json_get(it, "tier"), 0);
            snprintf(row1_wire, sizeof(row1_wire), "%s", mzt_json_str(mzt_json_get(it, "key"), ""));
        }
    }
    mzt_json_free(cmd);
    CHECK(saw_prefetch_row1);
    CHECK(row1_tier == 64);

    /* 4. Superseded artwork status applies a cooldown so it does not re-send 100ms later. */
    CHECK(row1_wire[0] != '\0');
    CHECK(mzt_ipc_artwork_apply_result_ex(ipc, row1_wire, "", "superseded", false, "", 0, 0, "", 0, false, -1, 210050.0));
    const mzt_art_entry *sup = mzt_ipc_artwork_entry(st, row1_wire);
    CHECK(sup != NULL && sup->status == MZT_ART_NONE && sup->next_retry_ms >= 210500.0);

    ui->ext_vis_art = saved_vis_art;
    ui->ext_vis_art_cap = saved_vis_art_cap;
    ui->ext_vis_art_count = saved_vis_art_count;
    mut->ext_items = saved_items;
    mut->ext_item_count = saved_item_count;
    mut->ext_route_open = saved_open;
    mut->ext_in_detail = saved_detail;
    memcpy(mut->ext_active_id, saved_active, sizeof(saved_active));

    mzt_ui_destroy(ui);
    mzt_renderer_destroy(r);
}

static void drain_wire_commands(int *out_art_sync_count, int *out_acct_list_count,
                                bool *out_saw_active_av, bool *out_saw_listed_av2,
                                bool *out_all_acct_avatar_flag) {
    char wire[65536];
    (void)mzt_ipc_poll(ipc, 0);
    ssize_t n = recv(peer, wire, sizeof(wire) - 1, MSG_DONTWAIT);
    if (n <= 0) return;
    wire[n] = 0;
    for (char *line = strtok(wire, "\n"); line; line = strtok(NULL, "\n")) {
        mzt_json *doc = mzt_json_parse(line, strlen(line));
        CHECK(doc);
        const char *cmd = mzt_json_str(mzt_json_get(doc, "command"), "");
        if (!strcmp(cmd, "artwork-sync")) {
            if (out_art_sync_count) (*out_art_sync_count)++;
            const mzt_json *items = mzt_json_get(mzt_json_get(doc, "args"), "items");
            for (size_t i = 0U; i < mzt_json_len(items); ++i) {
                const mzt_json *it = mzt_json_at(items, i);
                const char *ref = mzt_json_str(mzt_json_get(it, "artwork_ref"), "");
                bool is_av = mzt_json_bool(mzt_json_get(it, "account_avatar"), false);
                if (!strcmp(ref, "av-active")) {
                    if (out_saw_active_av) *out_saw_active_av = true;
                    if (!is_av && out_all_acct_avatar_flag) *out_all_acct_avatar_flag = false;
                }
                if (!strcmp(ref, "av-other")) {
                    if (out_saw_listed_av2) *out_saw_listed_av2 = true;
                    if (!is_av && out_all_acct_avatar_flag) *out_all_acct_avatar_flag = false;
                }
            }
        } else if (!strcmp(cmd, "extension-accounts-list")) {
            if (out_acct_list_count) (*out_acct_list_count)++;
        }
        mzt_json_free(doc);
    }
}

static void account_avatar_sync_and_oneshot_probe(void) {
    /* 1. Avatar key identity scopes by extension, connection, ref, and sha256. */
    char k1[384], k2[384], k3[384];
    mzt_ext_format_avatar_key("ext.a", "conn-1", "av-1", "sha-a", k1);
    mzt_ext_format_avatar_key("ext.a", "conn-2", "av-1", "sha-a", k2);
    mzt_ext_format_avatar_key("ext.a", "conn-1", "av-1", "sha-b", k3);
    CHECK(k1[0] != '\0' && strcmp(k1, k2) != 0 && strcmp(k1, k3) != 0);

    mzt_paths paths = {0};
    char err[256] = "";
    mzt_renderer *r = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, err, sizeof(err));
    CHECK(r != NULL);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(r));
    CHECK(ui != NULL);
    mzt_ui_attach_renderer(ui, r);
    mzt_ui_set_demo_mode(ui, false);
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);

    /* Drain any prior wire traffic. */
    drain_wire_commands(NULL, NULL, NULL, NULL, NULL);

    mzt_ipc_state *mut = (mzt_ipc_state *)st;
    mzt_ext_info *saved_exts = mut->extensions;
    size_t saved_ext_count = mut->extension_count;
    bool saved_ext_loaded = mut->extensions_loaded;
    mzt_ext_account *saved_accts = mut->ext_accounts;
    size_t saved_acct_count = mut->ext_account_count;
    bool saved_route_open = mut->ext_route_open;
    char saved_active_id[96];
    memcpy(saved_active_id, mut->ext_active_id, sizeof(saved_active_id));

    char granted[2][64] = {"catalogue", "connections"};
    mzt_ext_conn conn = {.connection = "conn-av-1", .generation = 1, .connected = true, .retired = false,
                         .account_label = "Alice"};
    mzt_ext_info ext = {0};
    strcpy(ext.id, "ext.av");
    strcpy(ext.name, "Avatar Service");
    strcpy(ext.state, "ready");
    strcpy(ext.account_label, "Alice");
    ext.enabled = true;
    ext.connected = true;
    ext.has_catalogue = true;
    ext.granted = granted;
    ext.granted_count = 2;
    ext.connections = &conn;
    ext.connection_count = 1;

    mut->extensions = &ext;
    mut->extension_count = 1U;
    mut->extensions_loaded = true;
    mut->ext_route_open = true;
    strcpy(mut->ext_active_id, "ext.av");
    strcpy(mut->ext_connection_id, "conn-av-1");
    mut->ext_accounts = NULL;
    mut->ext_account_count = 0U;
    mut->ext_accounts_ext_id[0] = '\0';
    mut->ext_active_avatar_ref[0] = '\0';
    mut->ext_active_avatar_sha256[0] = '\0';

    ui->live_ext_list_requested = true;
    ui->live_seen_ext_rev = st->extensions_push_rev;
    ui->live_seen_ext_ready_gen = st->ext_ready_gen;
    strcpy(ui->live_ext_opened_id, "ext.av");
    strcpy(ui->live_ext_dest_sent, "home");
    strcpy(ui->ext_active_dest, "home");

    /* 2. Authenticated extension with no account_avatar triggers AT MOST ONE extension-accounts-list per generation. */
    int acct_reqs = 0;
    mzt_ui_sync_live_ipc(ui, ipc, 300000.0);
    drain_wire_commands(NULL, &acct_reqs, NULL, NULL, NULL);
    CHECK(acct_reqs == 1);
    mzt_ui_sync_live_ipc(ui, ipc, 300500.0);
    mzt_ui_sync_live_ipc(ui, ipc, 301000.0);
    drain_wire_commands(NULL, &acct_reqs, NULL, NULL, NULL);
    CHECK(acct_reqs == 1);

    /* Generation bump triggers at most one new probe. */
    conn.generation = 2;
    mzt_ui_sync_live_ipc(ui, ipc, 301500.0);
    drain_wire_commands(NULL, &acct_reqs, NULL, NULL, NULL);
    CHECK(acct_reqs == 2);
    mzt_ui_sync_live_ipc(ui, ipc, 302000.0);
    drain_wire_commands(NULL, &acct_reqs, NULL, NULL, NULL);
    CHECK(acct_reqs == 2);

    /* 3. Active avatar is requested in artwork-sync; opening popover requests listed accounts without idle spam. */
    strcpy(conn.account_avatar_ref, "av-active");
    strcpy(ext.account_avatar_ref, "av-active");
    mzt_ext_account accts[2] = {
        {.id = "a1", .label = "Alice", .handle = "@alice", .avatar_ref = "av-active", .active = true},
        {.id = "a2", .label = "Bob", .handle = "@bob", .avatar_ref = "av-other", .active = false},
    };
    mut->ext_accounts = accts;
    mut->ext_account_count = 2U;
    strcpy(mut->ext_accounts_ext_id, "ext.av");

    int syncs = 0;
    bool saw_active = false, saw_other = false, all_av_flag = true;
    ui->art_sync_last_sent_ms = 0.0;
    mzt_ui_sync_live_ipc(ui, ipc, 303000.0);
    drain_wire_commands(&syncs, NULL, &saw_active, &saw_other, &all_av_flag);
    CHECK(syncs == 1 && saw_active && !saw_other && all_av_flag);

    /* Opening Extensions Hub Popover sends ONE sync including av-other, then idle frames emit zero spam. */
    mzt_open_ext_hub_overflow_menu(ui, ipc, 1200.0f, 60.0f, st);
    CHECK(ui->ctx_menu.open && ui->ctx_menu.is_ext_hub);
    syncs = 0;
    saw_active = false;
    saw_other = false;
    all_av_flag = true;
    mzt_ui_sync_live_ipc(ui, ipc, 303200.0);
    drain_wire_commands(&syncs, NULL, &saw_active, &saw_other, &all_av_flag);
    CHECK(syncs == 1 && saw_active && saw_other && all_av_flag);

    syncs = 0;
    mzt_ui_sync_live_ipc(ui, ipc, 303400.0);
    mzt_ui_sync_live_ipc(ui, ipc, 303600.0);
    drain_wire_commands(&syncs, NULL, NULL, NULL, NULL);
    CHECK(syncs == 0);
    mzt_ctx_menu_close(ui);

    mut->extensions = saved_exts;
    mut->extension_count = saved_ext_count;
    mut->extensions_loaded = saved_ext_loaded;
    mut->ext_accounts = saved_accts;
    mut->ext_account_count = saved_acct_count;
    mut->ext_route_open = saved_route_open;
    memcpy(mut->ext_active_id, saved_active_id, sizeof(saved_active_id));

    mzt_ui_destroy(ui);
    mzt_renderer_destroy(r);
}

static void all_pending_eviction_bounds(void) {
    mzt_ipc *local_ipc = mzt_ipc_create();
    CHECK(local_ipc != NULL);
    const mzt_ipc_state *lst = mzt_ipc_get_state(local_ipc);
    CHECK(lst != NULL);
    char key[64];
    for (size_t i = 0U; i < (size_t)MZT_ART_CACHE_MAX_ENTRIES; ++i) {
        snprintf(key, sizeof(key), "pend:%zu", i);
        CHECK(mzt_ipc_artwork_apply_result(local_ipc, key, "", "pending", false, "", 0, 0, 1));
    }
    CHECK(lst->art_cache_count == (size_t)MZT_ART_CACHE_MAX_ENTRIES);
    CHECK(lst->art_cache_count <= lst->art_cache_cap);

    /* Inserting beyond capacity when all 16,384 slots are pending must evict oldest
     * pending entries instead of writing past art_cache[MZT_ART_CACHE_MAX_ENTRIES]. */
    CHECK(mzt_ipc_artwork_apply_result(local_ipc, "pend:overflow", "", "ready", true, "/ok", 64, 64, 1));
    CHECK(lst->art_cache_count < (size_t)MZT_ART_CACHE_MAX_ENTRIES);
    CHECK(lst->art_cache_count <= lst->art_cache_cap);
    CHECK(mzt_ipc_artwork_entry(lst, "pend:0") == NULL);
    const mzt_art_entry *added = mzt_ipc_artwork_entry(lst, "pend:overflow");
    CHECK(added != NULL && added->status == MZT_ART_READY && strcmp(added->path, "/ok") == 0);
    mzt_ipc_destroy(local_ipc);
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
    pin7_menu_and_prefetch();
    account_avatar_sync_and_oneshot_probe();
    all_pending_eviction_bounds();
    close(peer);
    mzt_ipc_destroy(ipc);
    puts("Umber artwork passed");
    return 0;
}
