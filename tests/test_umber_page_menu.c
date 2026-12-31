/* The menu of an extension's page runs the extension's own actions. */
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { WIDTH = 1280, HEIGHT = 720 };

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *state;
static int peer;

static void draw(void) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, WIDTH, HEIGHT, state, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

/* Opens the page menu, chooses an entry and copies the request it sends. */
static void choose(const char *label, char *request, size_t size) {
    draw();
    gishur_box more = {0};
    assert(mzt_ui_find_node_box(ui, ID_EXT_MORE_BTN, &more));
    SDL_Event press = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT, .down = true,
                                  .clicks = 1, .x = more.x + more.width * 0.5f, .y = more.y + more.height * 0.5f}};
    (void)mzt_ui_handle_event(ui, &press, ipc, NULL);
    assert(ui->ctx_menu.open);
    draw();
    int item = -1;
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (strcmp(ui->ctx_menu.items[i].label, label) == 0) item = i;
    }
    assert(item >= 0);
    (void)mzt_ipc_poll(ipc, 0);
    char line[8192];
    while (recv(peer, line, sizeof(line), MSG_DONTWAIT) > 0) {}
    assert(mzt_ui_invoke_ctx_action(ui, item, ipc, NULL));
    (void)mzt_ipc_poll(ipc, 0);
    request[0] = '\0';
    size_t used = 0U;
    while (recv(peer, line + used, 1U, MSG_DONTWAIT) == 1) {
        assert(used + 1U < sizeof(line));
        if (line[used++] != '\n') continue;
        mzt_json *sent = mzt_json_parse(line, used);
        used = 0U;
        assert(sent != NULL);
        const mzt_json *args = mzt_json_get(sent, "args");
        snprintf(request, size, "%s %s %s", mzt_json_str(mzt_json_get(sent, "command"), ""),
                 mzt_json_str(mzt_json_get(args, "id"), ""), mzt_json_str(mzt_json_get(args, "action"), ""));
        mzt_json_free(sent);
    }
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, WIDTH, HEIGHT, true, false, NULL, &paths, 0,
                                   error, sizeof(error));
    assert(renderer != NULL);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    assert(ui != NULL && ipc != NULL);
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    peer = pair[1];
    state->conn = MZT_CONN_CONNECTED;
    state->hello_done = state->multiplexed_requests = true;
    state->protocol_version = 2;
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    state->extensions = calloc(1U, sizeof(*state->extensions));
    assert(state->extensions != NULL);
    state->extension_count = state->extension_cap = 1U;
    state->extensions_loaded = true;
    mzt_ext_info *ext = &state->extensions[0];
    strcpy(ext->id, "org.example.service");
    strcpy(ext->name, "Example");
    ext->enabled = ext->can_invoke_actions = ext->has_can_invoke_actions = ext->has_catalogue = true;
    ext->granted = calloc(1U, sizeof(*ext->granted));
    ext->actions = calloc(3U, sizeof(*ext->actions));
    assert(ext->granted != NULL && ext->actions != NULL);
    ext->granted_count = ext->granted_cap = 1;
    ext->action_count = ext->action_cap = 3;
    strcpy(ext->granted[0], "actions");
    ext->actions[0] = (mzt_ext_action_def){"favorites", "Favorites", "extensions-menu", false, false};
    ext->actions[1] = (mzt_ext_action_def){"find", "Find by name", "extensions-menu", false, true};
    ext->actions[2] = (mzt_ext_action_def){"share", "Share song", "catalogue", true, false};
    strcpy(state->ext_active_id, ext->id);
    strcpy(state->ext_route_id, "route");
    state->ext_route_open = true;
    state->ext_items = calloc(1U, sizeof(*state->ext_items));
    assert(state->ext_items != NULL);
    state->ext_item_count = state->ext_item_cap = 1U;
    strcpy(state->ext_items[0].title, "First song");
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    int failures = 0;
    char request[256];

    choose("Favorites", request, sizeof(request));
    if (strcmp(request, "extensions-invoke org.example.service favorites") != 0) {
        fprintf(stderr, "Favorites sent \"%s\"\n", request);
        ++failures;
    }

    choose("Find by name", request, sizeof(request));
    if (request[0] != '\0' || ui->active_modal != MZT_MODAL_TEXT_PROMPT) {
        fprintf(stderr, "Find by name sent \"%s\" without asking for its text\n", request);
        ++failures;
    }
    ui->active_modal = MZT_MODAL_NONE;

    close(peer);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    if (failures == 0) puts("Extension page menu checks passed");
    return failures == 0 ? 0 : 1;
}
