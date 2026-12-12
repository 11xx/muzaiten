#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int peer;
static mzt_ipc *ipc;
static mzt_ui *ui;
static mzt_ipc_state *state;
static mzt_renderer *renderer;
static mzt_access *accessibility;

static mzt_json *request(const char *name) {
    (void)mzt_ipc_poll(ipc, 0);
    for (;;) {
        char buf[8192];
        size_t n = 0;
        do {
            assert(n < sizeof(buf) && recv(peer, buf + n, 1, MSG_DONTWAIT) == 1);
        } while (buf[n++] != '\n');
        mzt_json *req = mzt_json_parse(buf, n);
        assert(req);
        const char *cmd = mzt_obs_text(req, "command");
        if (!strcmp(cmd, name)) return req;
        assert(strcmp(cmd, "observed-playlists") && strcmp(cmd, "extension-catalogue-detail"));
        mzt_json_free(req);
    }
}

static void reply(mzt_json *req, const char *body) {
    unsigned long long serial = mzt_json_u64(mzt_json_get(req, "request_id"), 0);
    assert(serial && dprintf(peer, "{\"ok\":true,\"request_id\":%llu,%s}\n", serial, body) > 0);
    mzt_json_free(req);
    (void)mzt_ipc_poll(ipc, 0);
}

static void activate(const char *prefix, int index) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
    const ush_access_tree *tree = mzt_access_build(accessibility, ui, state, 1280, 640, true);
    mzt_ui_post_draw_scrub(ui);
    for (size_t i = 0; i < tree->count; ++i) {
        const char *id = tree->nodes[i].id;
        if (strncmp(id, prefix, strlen(prefix)) || index--) continue;
        ush_access_request action = {.revision=tree->revision, .op="act.activate", .node=id};
        assert(!mzt_access_action(ui, ipc, NULL, tree, &action));
        return;
    }
    assert(0);
}

#define SOURCE "\"extension\":\"provider\",\"account\":\"pin-a\",\"live_connection\":\"one\",\"generation\":2,\"service\":\"svc\",\"key\":\"P\""
#define ROOT "\"item\":{\"kind\":\"playlist\",\"source\":{\"service\":\"svc\",\"item\":\"playlist\",\"key\":\"P\"}}"
#define RECORD "\"id\":\"saved\",\"title\":\"Songs\",\"revision\":\"r1\",\"collection_kind\":\"finite\",\"complete\":false," SOURCE "," ROOT
#define ROWS "\"items\":[{\"title\":\"Song\",\"occurrence_id\":\"first\"},{\"title\":\"Missing\",\"playable\":\"unplayable\",\"occurrence_id\":\"gone\"},{\"title\":\"Song\",\"occurrence_id\":\"last\"}]"
#define SESSION "\"route_id\":\"route\",\"kind\":\"item\",\"session\":{\"extension_id\":\"provider\",\"connection_id\":\"one\",\"process_generation\":1,\"connection_generation\":2}"

static void check_action(const char *name, const char *occurrence, const char *path) {
    mzt_json *req = request("observed-playlists");
    const mzt_json *args = mzt_json_get(req, "args");
    assert(!strcmp(mzt_obs_text(args, "action"), name));
    assert(!strcmp(mzt_obs_text(args, "id"), "saved"));
    assert(!strcmp(mzt_obs_text(args, "revision"), "r1"));
    assert(!strcmp(mzt_obs_text(args, "occurrence_id"), occurrence));
    assert(!strcmp(mzt_obs_text(args, "file"), path));
    assert(!mzt_json_get(args, "items") && !mzt_json_get(args, "session"));
    reply(req, "\"accepted\":true");
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT"));
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &paths, 0, error, sizeof(error));
    assert(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    state->hello_done = state->multiplexed_requests = state->playlists_loaded = true;
    state->protocol_version = 2;
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    accessibility = mzt_access_create();
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_sync_live_ipc(ui, ipc, 0);
    reply(request("observed-playlists"), "\"playlists\":[{" RECORD "}]");
    activate("playlists/observed[", 0);
    reply(request("observed-playlists"), RECORD "," ROWS);
    reply(request("observed-playlists"), "\"playlists\":[]");
    activate("playlists/play", 0);
    check_action("play", "", "");
    assert(!mzt_observed_play(ui, ipc, 1));
    activate("playlists/row[", 2);
    check_action("play", "last", "");
    strcpy(ui->observed.revision, "r1");
    assert(!mzt_observed_play(ui, ipc, 0) && !mzt_observed_label(ui, state, ID_OBS_PLAY));
    activate("playlists/export", 0);
    assert(ui->dlg.pl_action == MZT_PLAYLIST_DIALOG_EXPORT_OBSERVED);
    const char *file = "/synthetic/new.mzt";
    assert(p6_text_input_set_text(&ui->dlg.inputs[0], file));
    SDL_Event key = {.key={.type=SDL_EVENT_KEY_DOWN, .key=SDLK_RETURN, .down=true}};
    (void)mzt_ui_handle_event(ui, &key, ipc, NULL);
    check_action("export", "", file);
    ui->observed.revision[0] = 0;
    state->ext_route_open = true;
    strcpy(state->ext_active_id, "provider");
    strcpy(state->ext_route_id, "route");
    strcpy(state->ext_destination, "home");
    assert(mzt_ipc_ext_catalogue_detail(ipc, "svc", "playlist", "P", "playlist"));
    reply(request("extension-catalogue-detail"), SESSION "," ROOT "," ROWS ",\"serial\":1,\"observed_revision\":\"r1\","
          "\"collection_kind\":\"finite\",\"next_cursor\":\"more\"");
    assert(state->ext_has_more && state->ext_item_count == 3);
    ui->last_list_max_scroll = ui->library_scroll_y = 120;
    ui->last_list_viewport_h = 300;
    state->ext_cached = true;
    mzt_observed_page_input(ui, ipc, 1);
    state->ext_cached = false;
    state->ext_detail_dynamic = true;
    mzt_observed_page_input(ui, ipc, 1);
    state->ext_detail_dynamic = false;
    strcpy(state->ext_observed_revision, "stale");
    mzt_observed_page_input(ui, ipc, 1);
    strcpy(state->ext_observed_revision, "r1");
    mzt_observed_page_input(ui, ipc, -1);
    assert(!state->ext_loading);
    mzt_observed_page_input(ui, ipc, 1);
    assert(state->ext_loading && ui->view == MZT_VIEW_PLAYLISTS && ui->library_scroll_y == 120);
    mzt_json *page = request("extension-catalogue-detail");
    assert(!strcmp(mzt_obs_text(mzt_json_get(page, "args"), "cursor"), "more"));
    reply(page, SESSION "," ROOT ",\"serial\":2,\"observed_revision\":\"r2\",\"collection_kind\":\"finite\","
          "\"items\":[{\"title\":\"Another\",\"kind\":\"track\"}]");
    mzt_ui_sync_live_ipc(ui, ipc, 1);
    assert(state->ext_item_count == 4 && state->workflows[MZT_WORKFLOW_OBS_READ].pending);
    assert(ui->library_scroll_y == 120 && ui->view == MZT_VIEW_PLAYLISTS);
    reply(request("observed-playlists"), "\"playlists\":[{" RECORD "}]");
    reply(request("observed-playlists"), "\"id\":\"saved\",\"revision\":\"r2\",\"complete\":true,"
          "\"items\":[{\"title\":\"Song\",\"occurrence_id\":\"first\"},{\"title\":\"Missing\",\"occurrence_id\":\"gone\"},"
          "{\"title\":\"Song\",\"occurrence_id\":\"last\"},{\"title\":\"Another\",\"occurrence_id\":\"added\"}]");
    reply(request("observed-playlists"), "\"playlists\":[]");
    assert(!mzt_observed_play(ui, ipc, 0));
    activate("playlists/row[", 3);
    mzt_json *play = request("observed-playlists");
    const mzt_json *args = mzt_json_get(play, "args");
    assert(!strcmp(mzt_obs_text(args, "revision"), "r2") && !strcmp(mzt_obs_text(args, "occurrence_id"), "added"));
    mzt_json_free(play);
    mzt_access_destroy(accessibility);
    mzt_ipc_destroy(ipc);
    close(peer);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Saved playlist actions passed");
}
