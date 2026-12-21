#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static mzt_ui *ui;
static mzt_renderer *renderer;
static mzt_ipc *ipc;
static mzt_ipc_state *state;
static mzt_access *accessibility;
static const ush_access_tree *tree;

static int peer;

static unsigned long long command(const char *name, const char *action, const char *id, const char *rev) {
    (void)mzt_ipc_poll(ipc, 0);
    for (;;) {
        char line[8192];
        size_t n = 0;
        do {
            assert(n + 1 < sizeof(line) && recv(peer, line + n, 1, MSG_DONTWAIT) == 1);
        } while (line[n++] != '\n');
        mzt_json *request = mzt_json_parse(line, n);
        assert(request);
        const char *cmd = mzt_obs_text(request, "command");
        if (strcmp(cmd, name)) {
            assert(strcmp(cmd, "observed-playlists") && strcmp(cmd, "extension-catalogue-detail"));
            mzt_json_free(request);
            continue;
        }
        const mzt_json *args = mzt_json_get(request, "args");
        assert(!strcmp(mzt_obs_text(args, "action"), action));
        assert(!strcmp(mzt_obs_text(args, "id"), id));
        assert(!strcmp(mzt_obs_text(args, "revision"), rev));
        if (!strcmp(action, "recover")) assert(!strcmp(mzt_obs_text(args, "title"), "Recovered Past"));
        if (!strcmp(cmd, "extension-catalogue-detail")) {
            assert(!strcmp(mzt_obs_text(args, "route_id"), "route"));
            assert(!strcmp(mzt_obs_text(args, "service"), "svc"));
            assert(!strcmp(mzt_obs_text(args, "key"), "K"));
            assert(!strcmp(mzt_obs_text(args, "item"), "playlist"));
        }
        unsigned long long serial = mzt_json_u64(mzt_json_get(request, "request_id"), 0);
        mzt_json_free(request);
        assert(serial);
        return serial;
    }
}

static void reply(unsigned long long serial, const char *json) {
    assert(dprintf(peer, "{\"request_id\":%llu,%s\n", serial, json + 1) > 0);
    (void)mzt_ipc_poll(ipc, 0);
}

static void draw(void) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
    tree = mzt_access_build(accessibility, ui, state, 1280, 640, true);
    assert(tree && tree->count);
    mzt_ui_post_draw_scrub(ui);
}

static const ush_access_node *find(const char *prefix, int index) {
    for (size_t i = 0; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        if (!strncmp(n->id, prefix, strlen(prefix)) && !index--) return n;
    }
    return NULL;
}

static void activate(const char *prefix) {
    const ush_access_node *n = find(prefix, 0);
    assert(n);
    ush_access_request request = {.revision=tree->revision, .op="act.activate", .node=n->id};
    assert(!mzt_access_action(ui, ipc, NULL, tree, &request));
    draw();
}

#define ROOT "\"item\":{\"kind\":\"playlist\",\"source\":{\"service\":\"svc\",\"item\":\"playlist\",\"key\":\"K\"}}"
#define A "{\"id\":\"A\",\"account\":\"pin-a\",\"live_connection\":\"one\",\"service\":\"svc\",\"key\":\"K\",\"extension\":\"provider\",\"title\":\"Same\"," ROOT "}"
#define B "{\"id\":\"B\",\"account\":\"pin-b\",\"live_connection\":\"two\",\"service\":\"svc\",\"key\":\"K\",\"extension\":\"provider\",\"title\":\"Same\"," ROOT "}"
#define LIST(x, y) "{\"ok\":true,\"playlists\":[" x "," y ",{\"id\":\"copy\",\"independent\":true,\"title\":\"Local\"}]}"

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT"));
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &paths, 0, error, sizeof(error));
    assert(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    assert(ui);
    ipc = mzt_ipc_create();
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    state->hello_done = state->multiplexed_requests = true;
    state->protocol_version = 2;
    state->playlists_loaded = true;
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    accessibility = mzt_access_create();
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_sync_live_ipc(ui, ipc, 0);
    reply(command("observed-playlists", "list", "", ""), LIST(A, B));
    draw();
    assert(find("playlists/provider[", 2) && !find("playlists/provider[", 3));
    assert(find("playlists/observed[", 2));
    assert(strcmp(find("playlists/observed[", 0)->id, find("playlists/observed[", 1)->id));
    ++state->playlists_push_rev;
    mzt_ui_sync_live_ipc(ui, ipc, 1);
    reply(command("observed-playlists", "list", "", ""), LIST(B, A));
    assert(!mzt_observed_select(ui, ipc, 1));
    draw();
    activate("playlists/observed[");
    assert(!strcmp(ui->observed.id, "A") && ui->selected_playlist < 0 && !ui->pl_sb_sel_count);
    unsigned long long stale = command("observed-playlists", "read", "A", "");
    (void)command("observed-playlists", "history", "A", "");
    activate("playlists/observed[");
    reply(stale, "{\"ok\":true,\"id\":\"A\",\"revision\":\"wrong\",\"items\":[{}]}");
    draw();
    assert(!ui->vis_row_count && !find("playlists/recover", 0));
    reply(command("observed-playlists", "read", "A", ""), "{\"ok\":true,\"id\":\"A\",\"revision\":\"a2\",\"title\":\"Same\","
          "\"account\":\"pin-a\",\"live_connection\":\"one\",\"service\":\"svc\",\"extension\":\"provider\",\"key\":\"K\"," ROOT ","
          "\"total_count\":150,\"items\":[{\"title\":\"Song\",\"occurrence_id\":\"x\"},"
          "{\"title\":\"Song\",\"occurrence_id\":\"y\",\"playable\":\"unplayable\"}]}");
    reply(command("observed-playlists", "history", "A", ""), "{\"ok\":true,\"playlists\":[{\"id\":\"A\",\"revision\":\"a2\"},"
          "{\"id\":\"A\",\"revision\":\"a1\"}]}");
    draw();
    assert(ui->vis_row_count == 2 && strstr(ui->vis_rows[1].title, "Unavailable"));
    assert(strstr(find("playlists/saved", 0)->name, "2 of 150"));
    assert(!strcmp(find("playlists/online", 0)->name, "Continue online"));
    assert(!strcmp(find("playlists/edit", 0)->name, "Edit playlist"));
    assert(strcmp(find("playlists/row[", 0)->id, find("playlists/row[", 1)->id));
    activate("playlists/provider[");
    assert(!(find("playlists/provider[", 0)->flags & USH_ACCESS_EXPANDED));
    assert(!find("playlists/observed[", 2) && !strcmp(ui->observed.id, "A") && ui->vis_row_count == 2);
    activate("playlists/provider[");
    assert(find("playlists/observed[", 0)->flags & USH_ACCESS_SELECTED);
    state->ext_route_open = state->ext_in_detail = state->ext_has_detail_root = true;
    strcpy(state->ext_route_id, "route");
    strcpy(state->ext_destination, "home");
    strcpy(state->ext_session_route, "route");
    strcpy(state->ext_active_id, "provider");
    strcpy(state->ext_page_session.extension_id, "provider");
    strcpy(state->ext_connection_id, "two");
    strcpy(state->ext_page_session.connection_id, "two");
    state->ext_detail_serial = 1;
    state->ext_detail_root = (mzt_ext_item){.kind="playlist", .service="svc", .item_type="playlist", .key="K"};
    assert(!strcmp(mzt_observed_extension_id(state), "B"));
    activate("playlists/online");
    assert(ui->view == MZT_VIEW_PLAYLISTS);
    strcpy(state->ext_connection_id, "one");
    assert(!*mzt_observed_extension_id(state));
    strcpy(state->ext_page_session.connection_id, "one");
    assert(!strcmp(mzt_observed_extension_id(state), "A"));
    state->ext_cached = true;
    assert(!*mzt_observed_extension_id(state));
    state->ext_cached = false;
    mzt_observed_action(ui, ipc, NULL, ID_OBS_OPEN);
    unsigned long long detail = command("extension-catalogue-detail", "", "", "");
    assert(ui->view == MZT_VIEW_EXTENSIONS && ui->ext_nav_count == 1);
    const mzt_ext_nav_entry *link = &ui->ext_nav_stack[0];
    assert(!strcmp(link->observed_account, "one") && !strcmp(link->service, "svc") &&
           !strcmp(link->key, "K") && !strcmp(link->item_type, "playlist"));
    reply(detail, "{\"ok\":true,\"route_id\":\"route\",\"serial\":3,\"session\":{\"extension_id\":\"provider\","
          "\"connection_id\":\"one\",\"connection_generation\":1,\"process_generation\":1},"
          "\"kind\":\"item\"," ROOT ",\"collection_kind\":\"finite\",\"next_cursor\":\"cursor\","
          "\"items\":[{\"kind\":\"track\",\"title\":\"Online song\"}]}");
    assert(!strcmp(mzt_observed_extension_id(state), "A"));
    draw();
    assert(!strcmp(ui->observed.edit_id, "A"));
    gishur_box edit_rect_before = {0};
    bool found_edit_before = false;
    for (int i = 0; i < ui->ext_hit_count; ++i) {
        if (ui->ext_hits[i].kind == MZT_EXT_HIT_EDIT_OBSERVED) {
            edit_rect_before = ui->ext_hits[i].rect;
            found_edit_before = true;
            break;
        }
    }
    assert(found_edit_before);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    draw();
    activate("playlists/online");
    assert(ui->view == MZT_VIEW_EXTENSIONS && state->ext_item_count == 1 && !state->ext_loading);
    mzt_ext_page_input(ui, ipc, -1, 0.0, true);
    unsigned long long more = command("extension-catalogue-detail", "", "", "");
    assert(state->ext_loading && state->ext_item_count == 1);
    /* Edit playlist remains anchored at the same geometry during pagination loading (pin-01). */
    assert(!strcmp(mzt_observed_extension_id(state), "A"));
    draw();
    assert(!strcmp(ui->observed.edit_id, "A"));
    bool found_edit_loading = false;
    for (int i = 0; i < ui->ext_hit_count; ++i) {
        if (ui->ext_hits[i].kind == MZT_EXT_HIT_EDIT_OBSERVED) {
            assert(ui->ext_hits[i].rect.x == edit_rect_before.x &&
                   ui->ext_hits[i].rect.y == edit_rect_before.y &&
                   ui->ext_hits[i].rect.width == edit_rect_before.width &&
                   ui->ext_hits[i].rect.height == edit_rect_before.height);
            found_edit_loading = true;
            break;
        }
    }
    assert(found_edit_loading);
    reply(more, "{\"ok\":true,\"route_id\":\"route\",\"serial\":4,\"session\":{\"extension_id\":\"provider\","
          "\"connection_id\":\"one\",\"connection_generation\":1,\"process_generation\":1},"
          "\"kind\":\"item\"," ROOT ",\"collection_kind\":\"finite\","
          "\"items\":[{\"kind\":\"track\",\"title\":\"Second song\"}]}");
    assert(state->ext_item_count == 2 && !strcmp(state->ext_items[0].title, "Online song") &&
           !strcmp(state->ext_items[1].title, "Second song") && !state->ext_has_more);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    draw();
    activate("playlists/older");
    assert(!strcmp(ui->observed.revision, "a1") && !ui->vis_row_count);
    reply(command("observed-playlists", "read", "A", "a1"), "{\"ok\":true,\"id\":\"A\",\"revision\":\"a1\",\"title\":\"Past\",\"items\":[]}");
    draw();
    assert(find("playlists/newer", 0) && !find("playlists/edit", 0) && !find("playlists/online", 0));
    activate("playlists/recover");
    (void)command("observed-playlists", "recover", "A", "a1");
    assert(ui->observed.recover_serial && state->workflows[MZT_WORKFLOW_OBS_RECOVER].serial == ui->observed.recover_serial);
    activate("playlists/current");
    assert(!*ui->observed.revision);
    assert(state->workflows[MZT_WORKFLOW_OBS_READ].pending);
    assert(!mzt_observed_record(ui, state));
    mzt_ui_select_playlist(ui, state, -1, NULL);
    assert(!*ui->observed.id && !mzt_observed_frame_current(ui, state));

    /* Verify observed playlist artwork fields, artwork-sync emission, and directional prefetch. */
    ui->layout.tracks_art_mode = MZT_ART_INLINE;
    state->conn = MZT_CONN_CONNECTED;
    state->playlist_track_count = 32U;
    state->playlist_tracks = calloc(32U, sizeof(*state->playlist_tracks));
    assert(state->playlist_tracks);
    for (size_t i = 0U; i < 32U; ++i) {
        mzt_playlist_track *pt = &state->playlist_tracks[i];
        pt->item_id = (int64_t)(i + 1U);
        pt->added_source = (int)(31U - i);
        pt->added_rank = (int)(31U - i);
        snprintf(pt->track.path, sizeof(pt->track.path), "/poison/pl_%zu.flac", i);
        snprintf(pt->track.artwork_key, sizeof(pt->track.artwork_key), "poison_%zu", i);
        snprintf(pt->track.title, sizeof(pt->track.title), "Poison %zu", i);
    }
    char obs_items[20000];
    size_t pos = 0U;
    pos += (size_t)snprintf(obs_items + pos, sizeof(obs_items) - pos,
        "{\"ok\":true,\"id\":\"ART\",\"revision\":\"r1\",\"title\":\"Art List\",\"items\":[");
    for (int i = 0; i < 30; ++i) {
        pos += (size_t)snprintf(obs_items + pos, sizeof(obs_items) - pos,
            "%s{\"title\":\"Obs %d\",\"occurrence_id\":\"o%d\","
            "\"path\":\"muzaiten-ext:org.example.obs/trk-%d\","
            "\"extension_id\":\"org.example.obs\","
            "\"extension_connection_id\":\"conn-1\","
            "\"extension_artwork_ref\":\"obs-ref-%d\","
            "\"extension_artwork_sha256\":\"%064d\","
            "\"recording_id\":\"recording_obs_%d\","
            "\"release_id\":\"release_obs_%d\","
            "\"listing_id\":\"listing_obs_%d\","
            "\"artwork_key\":\"ext:obskey-%d\"}",
            i == 0 ? "" : ",", i, i, i, i, i, i, i, i, i);
    }
    pos += (size_t)snprintf(obs_items + pos, sizeof(obs_items) - pos, "]}");
    assert(pos < sizeof(obs_items));
    strcpy(ui->observed.id, "ART");
    ui->observed.revision[0] = '\0';
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    state->workflows[MZT_WORKFLOW_OBS_READ].pending = false;
    mzt_json_free(state->workflows[MZT_WORKFLOW_OBS_READ].data);
    state->workflows[MZT_WORKFLOW_OBS_READ].data = mzt_json_parse(obs_items, pos);
    assert(state->workflows[MZT_WORKFLOW_OBS_READ].data);
    ui->library_scroll_y = 0.0;
    ui->art_scroll_dir = 1.0;
    ui->art_scroll_velocity_vps = 0.0;
    draw();
    assert(ui->vis_row_count > 0 && ui->vis_row_count < 30);
    assert(!strcmp(ui->vis_rows[0].path, "muzaiten-ext:org.example.obs/trk-0"));
    assert(!strcmp(ui->vis_rows[0].ext_id, "org.example.obs"));
    assert(!strcmp(ui->vis_rows[0].ext_connection_id, "conn-1"));
    assert(!strcmp(ui->vis_rows[0].ext_artwork_ref, "obs-ref-0"));
    assert(!strcmp(ui->vis_rows[0].recording_id, "recording_obs_0"));
    assert(!strcmp(ui->vis_rows[0].release_id, "release_obs_0"));
    assert(!strcmp(ui->vis_rows[0].listing_id, "listing_obs_0"));
    assert(ui->vis_rows[0].artwork_key[0] != '\0');
    assert(ui->vis_rows[0].renders_artwork);

    /* Drain any prior queued socket writes before triggering artwork-sync. */
    char drain[65536];
    while (recv(peer, drain, sizeof(drain), MSG_DONTWAIT) > 0) {}
    ui->art_sync_last_hash = 0ULL;
    ui->art_sync_last_sent_ms = 0.0;
    ui->art_sync_dirty = true;
    mzt_ui_sync_live_ipc(ui, ipc, 1000.0);
    char wire[65536];
    ssize_t wn = recv(peer, wire, sizeof(wire) - 1U, MSG_DONTWAIT);
    assert(wn > 0);
    wire[wn] = '\0';
    bool saw_obs_visible = false;
    bool saw_obs_prefetch = false;
    bool saw_poison = false;
    int offscreen_idx = ui->vis_row_count;
    char want_offscreen[64];
    snprintf(want_offscreen, sizeof(want_offscreen), "obs-ref-%d", offscreen_idx);
    for (char *line = strtok(wire, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        mzt_json *doc = mzt_json_parse(line, strlen(line));
        if (!doc) continue;
        if (!strcmp(mzt_obs_text(doc, "command"), "artwork-sync")) {
            const mzt_json *arr = mzt_json_get(mzt_json_get(doc, "args"), "items");
            for (size_t i = 0U; i < mzt_json_len(arr); ++i) {
                const mzt_json *it = mzt_json_at(arr, i);
                const char *ref = mzt_obs_text(it, "artwork_ref");
                const char *path = mzt_obs_text(it, "file_path");
                if (!strcmp(ref, "obs-ref-0")) saw_obs_visible = true;
                if (!strcmp(ref, want_offscreen) && !strcmp(mzt_obs_text(it, "priority"), "prefetch"))
                    saw_obs_prefetch = true;
                if (strstr(path, "/poison/")) saw_poison = true;
            }
        }
        mzt_json_free(doc);
    }
    assert(saw_obs_visible && saw_obs_prefetch && !saw_poison);

    /* Verify regular playlist newest-first directional prefetch maps gidx through mzt_playlist_source_row. */
    ui->observed.id[0] = '\0';
    ui->selected_is_snapshot = false;
    ui->selected_playlist = 0;
    ui->selected_playlist_id = 42;
    ui->selected_playlist_core_id[0] = '\0';
    ui->playlist_sort = MZT_PL_NEWEST;
    state->playlist_count = 1U;
    state->playlists = calloc(1U, sizeof(*state->playlists));
    assert(state->playlists);
    state->playlists[0].id = 42;
    state->loaded_playlist_id = 42;
    state->loaded_playlist_core_id[0] = '\0';
    state->playlist_tracks_serial = 1ULL;
    /* With identity added_source, MZT_PL_NEWEST maps display rows 23..31 to sources 8..0,
     * completely disjoint from unmapped indices 23..31. */
    for (size_t i = 0U; i < 32U; ++i) {
        state->playlist_tracks[i].added_source = (int)i;
        state->playlist_tracks[i].added_rank = (int)i;
        snprintf(state->playlist_tracks[i].track.path, sizeof(state->playlist_tracks[i].track.path),
                 "/pl/src_%zu.flac", i);
        snprintf(state->playlist_tracks[i].track.artwork_key, sizeof(state->playlist_tracks[i].track.artwork_key),
                 "plkey_%zu", i);
    }
    ui->library_scroll_y = 0.0;
    draw();
    assert(ui->vis_row_count > 0 && ui->vis_row_count < 32);
    int pl_off_gidx = ui->vis_row_count;
    int pl_off_src = mzt_playlist_source_row(ui, state, pl_off_gidx);
    assert(pl_off_src >= 0 && pl_off_src != pl_off_gidx);
    char want_pl_path[64], wrong_pl_path[64];
    snprintf(want_pl_path, sizeof(want_pl_path), "/pl/src_%d.flac", pl_off_src);
    snprintf(wrong_pl_path, sizeof(wrong_pl_path), "/pl/src_%d.flac", pl_off_gidx);
    while (recv(peer, drain, sizeof(drain), MSG_DONTWAIT) > 0) {}
    ui->art_sync_last_hash = 0ULL;
    ui->art_sync_last_sent_ms = 0.0;
    ui->art_sync_dirty = true;
    mzt_ui_sync_live_ipc(ui, ipc, 2000.0);
    wn = recv(peer, wire, sizeof(wire) - 1U, MSG_DONTWAIT);
    assert(wn > 0);
    wire[wn] = '\0';
    bool saw_mapped_pl_prefetch = false;
    bool saw_unmapped_pl_prefetch = false;
    for (char *line = strtok(wire, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        mzt_json *doc = mzt_json_parse(line, strlen(line));
        if (!doc) continue;
        if (!strcmp(mzt_obs_text(doc, "command"), "artwork-sync")) {
            const mzt_json *arr = mzt_json_get(mzt_json_get(doc, "args"), "items");
            for (size_t i = 0U; i < mzt_json_len(arr); ++i) {
                const mzt_json *it = mzt_json_at(arr, i);
                if (strcmp(mzt_obs_text(it, "priority"), "prefetch") != 0) continue;
                const char *fp = mzt_obs_text(it, "file_path");
                if (!strcmp(fp, want_pl_path)) saw_mapped_pl_prefetch = true;
                if (!strcmp(fp, wrong_pl_path)) saw_unmapped_pl_prefetch = true;
            }
        }
        mzt_json_free(doc);
    }
    assert(saw_mapped_pl_prefetch && !saw_unmapped_pl_prefetch);

    /* Verify "Save local copy" overflow menu item on unsaved vs saved playlist details. */
    while (recv(peer, drain, sizeof(drain), MSG_DONTWAIT) > 0) {}
    state->ext_route_open = state->ext_in_detail = state->ext_has_detail_root = true;
    state->ext_cached = false;
    state->ext_loading = false;
    strcpy(state->ext_route_id, "route-save");
    strcpy(state->ext_session_route, "route-save");
    strcpy(state->ext_active_id, "provider");
    strcpy(state->ext_page_session.extension_id, "provider");
    strcpy(state->ext_connection_id, "one");
    strcpy(state->ext_page_session.connection_id, "one");
    state->ext_detail_serial = 7;
    state->ext_detail_root = (mzt_ext_item){
        .kind = "playlist", .service = "svc", .item_type = "playlist",
        .key = "COMM1", .title = "Community List",
    };
    state->ext_item_count = 1U;
    free(state->ext_items);
    state->ext_items = calloc(1U, sizeof(*state->ext_items));
    assert(state->ext_items);
    state->ext_items[0] = (mzt_ext_item){.kind = "track", .title = "Community Song", .playable = true};
    ++state->ext_items_rev;
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    mzt_ui_sync_live_ipc(ui, ipc, 3000.0);
    reply(command("observed-playlists", "list", "", ""), LIST(A, B));
    draw();
    assert(!ui->observed.edit_id[0]);
    for (int i = 0; i < ui->ext_hit_count; ++i) {
        assert(ui->ext_hits[i].kind != MZT_EXT_HIT_EDIT_OBSERVED);
    }
    gishur_box ov_rect = {0};
    bool found_ov = false;
    for (int i = 0; i < ui->ext_hit_count; ++i) {
        if (ui->ext_hits[i].kind == MZT_EXT_HIT_DETAIL_OVERFLOW) {
            ov_rect = ui->ext_hits[i].rect;
            found_ov = true;
            break;
        }
    }
    assert(found_ov);
    SDL_Event click = {0};
    click.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    click.button.button = SDL_BUTTON_LEFT;
    click.button.down = true;
    click.button.clicks = 1;
    click.button.x = ov_rect.x + ov_rect.width * 0.5f;
    click.button.y = ov_rect.y + ov_rect.height * 0.5f;
    assert(mzt_ui_handle_event(ui, &click, ipc, NULL));
    assert(ui->ctx_menu.open);
    int save_idx = -1;
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (!strcmp(ui->ctx_menu.items[i].label, "Save local copy")) {
            save_idx = i;
            break;
        }
    }
    assert(save_idx >= 0);
    assert(mzt_ui_invoke_ctx_action(ui, save_idx, ipc, NULL));
    unsigned long long save_serial = 0;
    {
        (void)mzt_ipc_poll(ipc, 0);
        for (;;) {
            char line[8192];
            size_t n = 0;
            do {
                assert(n + 1 < sizeof(line) && recv(peer, line + n, 1, MSG_DONTWAIT) == 1);
            } while (line[n++] != '\n');
            mzt_json *req = mzt_json_parse(line, n);
            assert(req);
            if (strcmp(mzt_obs_text(req, "command"), "observed-playlists") != 0) {
                mzt_json_free(req);
                continue;
            }
            const mzt_json *args = mzt_json_get(req, "args");
            assert(!strcmp(mzt_obs_text(args, "action"), "save"));
            assert(!strcmp(mzt_obs_text(args, "route_id"), "route-save"));
            assert(mzt_json_u64(mzt_json_get(args, "serial"), 0) == 7);
            save_serial = mzt_json_u64(mzt_json_get(req, "request_id"), 0);
            mzt_json_free(req);
            assert(save_serial);
            break;
        }
    }
    reply(save_serial, "{\"ok\":true,\"id\":\"C1\",\"revision\":\"c1\",\"independent\":true,\"title\":\"Community List\"}");
    mzt_ui_sync_live_ipc(ui, ipc, 3001.0);
    assert(!strcmp(ui->status_notice, "Saved local copy of playlist"));
    reply(command("observed-playlists", "list", "", ""), LIST(A, B));

    /* Error reply surfaces error toast cleanly. */
    assert(mzt_ui_handle_event(ui, &click, ipc, NULL));
    save_idx = -1;
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (!strcmp(ui->ctx_menu.items[i].label, "Save local copy")) save_idx = i;
    }
    assert(save_idx >= 0);
    assert(mzt_ui_invoke_ctx_action(ui, save_idx, ipc, NULL));
    {
        (void)mzt_ipc_poll(ipc, 0);
        for (;;) {
            char line[8192];
            size_t n = 0;
            do {
                assert(n + 1 < sizeof(line) && recv(peer, line + n, 1, MSG_DONTWAIT) == 1);
            } while (line[n++] != '\n');
            mzt_json *req = mzt_json_parse(line, n);
            assert(req);
            if (strcmp(mzt_obs_text(req, "command"), "observed-playlists") != 0) {
                mzt_json_free(req);
                continue;
            }
            const mzt_json *args = mzt_json_get(req, "args");
            assert(!strcmp(mzt_obs_text(args, "action"), "save"));
            save_serial = mzt_json_u64(mzt_json_get(req, "request_id"), 0);
            mzt_json_free(req);
            assert(save_serial);
            break;
        }
    }
    reply(save_serial, "{\"ok\":false,\"error\":\"Playlist view changed.\"}");
    mzt_ui_sync_live_ipc(ui, ipc, 3002.0);
    assert(!strcmp(ui->status_notice, "Playlist view changed."));

    /* Already-saved playlist hides "Save local copy" in overflow menu. */
    strcpy(state->ext_detail_root.key, "K");
    ++state->ext_items_rev;
    draw();
    assert(!strcmp(mzt_observed_extension_id(state), "A"));
    assert(!strcmp(ui->observed.edit_id, "A"));
    found_ov = false;
    for (int i = 0; i < ui->ext_hit_count; ++i) {
        if (ui->ext_hits[i].kind == MZT_EXT_HIT_DETAIL_OVERFLOW) {
            ov_rect = ui->ext_hits[i].rect;
            found_ov = true;
            break;
        }
    }
    assert(found_ov);
    click.button.x = ov_rect.x + ov_rect.width * 0.5f;
    click.button.y = ov_rect.y + ov_rect.height * 0.5f;
    assert(mzt_ui_handle_event(ui, &click, ipc, NULL));
    assert(ui->ctx_menu.open);
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        assert(strcmp(ui->ctx_menu.items[i].label, "Save local copy") != 0);
    }

    mzt_access_destroy(accessibility);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Observed playlist drawer checks passed");
}
