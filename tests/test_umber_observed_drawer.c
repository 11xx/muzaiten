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
    mzt_access_destroy(accessibility);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Observed playlist drawer checks passed");
}
