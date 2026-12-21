#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_dialogs.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            fprintf(stderr, "playlist dialogs check failed line %d: %s\n", __LINE__, #expr); \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *state;
static mzt_access *access_state;
static const ush_access_tree *tree;
static umber_frame last_frame;

static bool frame_has_text(const umber_frame *frame, const char *needle) {
    size_t nlen = strlen(needle);
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL || cmd->length < nlen) {
            continue;
        }
        for (size_t off = 0U; off + nlen <= cmd->length; ++off) {
            if (memcmp(cmd->text + off, needle, nlen) == 0) {
                return true;
            }
        }
    }
    return false;
}

static const ush_access_node *find_node(const char *id) {
    for (size_t i = 0U; i < tree->count; ++i) {
        if (strcmp(tree->nodes[i].id, id) == 0) {
            return &tree->nodes[i];
        }
    }
    return NULL;
}

static const ush_access_node *require_node(const char *id) {
    const ush_access_node *n = find_node(id);
    if (n == NULL) {
        fprintf(stderr, "Missing accessibility node: %s\n", id);
        exit(1);
    }
    return n;
}

static void draw_and_audit(void) {
    CHECK(mzt_ui_build_frame(ui, 1280, 800, state, renderer, &last_frame));
    tree = mzt_access_build(access_state, ui, state, 1280, 800, true);
    CHECK(tree != NULL && tree->count > 0U);
    int focused = 0;
    for (size_t i = 0U; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        CHECK(n->width > 0 && n->height > 0 && n->x >= 0 && n->y >= 0);
        CHECK(n->x + n->width <= tree->width && n->y + n->height <= tree->height);
        CHECK(find_node(n->id) == n);
        CHECK(n->name[0] != '\0');
        if (n->flags & USH_ACCESS_FOCUSED) {
            focused++;
        }
        if (!(n->flags & USH_ACCESS_ENABLED)) {
            CHECK(n->actions == 0U);
        }
    }
    CHECK(focused <= 1);
    mzt_ui_post_draw_scrub(ui);
}

static void send_key(SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event ev = {0};
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.key = key;
    ev.key.mod = mod;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void send_text(const char *text) {
    SDL_Event ev = {0};
    ev.type = SDL_EVENT_TEXT_INPUT;
    ev.text.text = text;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void send_click(float x, float y, uint8_t clicks) {
    SDL_Event down = {0};
    down.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    down.button.button = SDL_BUTTON_LEFT;
    down.button.clicks = clicks;
    down.button.x = x;
    down.button.y = y;
    (void)mzt_ui_handle_event(ui, &down, ipc, NULL);

    SDL_Event up = {0};
    up.type = SDL_EVENT_MOUSE_BUTTON_UP;
    up.button.button = SDL_BUTTON_LEFT;
    up.button.clicks = clicks;
    up.button.x = x;
    up.button.y = y;
    (void)mzt_ui_handle_event(ui, &up, ipc, NULL);
}

static void act_expect(ush_access_request req, const char *expected_err) {
    req.revision = tree->revision;
    const char *actual = mzt_access_action(ui, ipc, NULL, tree, &req);
    if ((!actual != !expected_err) || (expected_err != NULL && strcmp(actual, expected_err) != 0)) {
        fprintf(stderr, "access %s %s expected %s, got %s\n", req.op, req.node ? req.node : "",
                expected_err ? expected_err : "ok", actual ? actual : "ok");
        exit(1);
    }
    if (actual == NULL) {
        draw_and_audit();
    }
}

static void seed_playlists(void) {
    free(state->playlists);
    state->playlist_count = 4U;
    state->playlist_cap = 4U;
    state->playlists_loaded = true;
    state->playlist_list_push = ++state->playlists_push_rev;
    state->playlists = calloc(4U, sizeof(*state->playlists));
    CHECK(state->playlists != NULL);

    state->playlists[0].id = 10;
    snprintf(state->playlists[0].name, sizeof(state->playlists[0].name), "Late night jazz");
    state->playlists[0].track_count = 42;
    state->playlists[0].is_core = false;

    state->playlists[1].id = 11;
    snprintf(state->playlists[1].core_id, sizeof(state->playlists[1].core_id), "core-jazz");
    snprintf(state->playlists[1].name, sizeof(state->playlists[1].name), "Late night jazz");
    state->playlists[1].track_count = 18;
    state->playlists[1].is_core = true;

    state->playlists[2].id = 12;
    snprintf(state->playlists[2].name, sizeof(state->playlists[2].name), "Sunday morning");
    state->playlists[2].track_count = 1;

    state->playlists[3].id = 13;
    snprintf(state->playlists[3].core_id, sizeof(state->playlists[3].core_id), "core-piano");
    snprintf(state->playlists[3].name, sizeof(state->playlists[3].name), "Piano recordings");
    state->playlists[3].track_count = 26;
    state->playlists[3].is_core = true;
}

static void test_add_to_playlist_selector(void) {
    seed_playlists();
    snprintf(state->current_path, sizeof(state->current_path), "/music/blue-in-green.flac");
    snprintf(state->current_title, sizeof(state->current_title), "Blue in Green");
    snprintf(state->current_artist, sizeof(state->current_artist), "Miles Davis");
    snprintf(state->current_album, sizeof(state->current_album), "Kind of Blue");
    state->duration_sec = 337.0;

    const char *paths[1] = {"/music/blue-in-green.flac"};
    CHECK(mzt_ui_set_add_pl_paths(ui, paths, 1));
    mzt_add_pl_reset_state(ui, state);
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    p6_text_input_set_focused(&ui->add_pl_search_input, true, 1ULL);

    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
    draw_and_audit();
    CHECK(frame_has_text(&last_frame, "Add to playlist"));
    CHECK(frame_has_text(&last_frame, "Blue in Green"));
    CHECK(frame_has_text(&last_frame, "Miles Davis"));
    CHECK(frame_has_text(&last_frame, "5:37"));
    CHECK(frame_has_text(&last_frame, "42 songs"));
    CHECK(frame_has_text(&last_frame, "1 song"));
    CHECK(frame_has_text(&last_frame, "Local playlist"));
    CHECK(frame_has_text(&last_frame, "Synced playlist"));
    CHECK(find_node("modal/playlist[10]") != NULL);
    CHECK(find_node("modal/playlist[core-jazz]") != NULL);
    CHECK(require_node("modal/add")->flags & USH_ACCESS_ENABLED);
    CHECK(require_node("modal/new")->flags & USH_ACCESS_ENABLED);

    mzt_ui_set_theme(ui, MZT_THEME_DARK);
    draw_and_audit();
    CHECK(frame_has_text(&last_frame, "Late night jazz"));
    mzt_ui_set_theme(ui, MZT_THEME_LIGHT);

    /* Keyboard selection tracks core_id across reorder of duplicate names. */
    send_key(SDLK_DOWN, SDL_KMOD_NONE);
    CHECK(ui->add_pl_selected_idx == 1);
    CHECK(strcmp(ui->add_pl_selected_core_id, "core-jazz") == 0);
    mzt_playlist_info tmp = state->playlists[0];
    state->playlists[0] = state->playlists[1];
    state->playlists[1] = tmp;
    CHECK(mzt_add_pl_resolve_selected(ui, state) == 0);
    CHECK(strcmp(ui->add_pl_selected_core_id, "core-jazz") == 0);
    draw_and_audit();

    mzt_playlist_info saved = state->playlists[0];
    state->playlists[0] = state->playlists[2];
    CHECK(mzt_add_pl_resolve_selected(ui, state) == -1);
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST);
    state->playlists[0] = saved;
    CHECK(mzt_add_pl_resolve_selected(ui, state) == 0);

    /* Live search filtering via accessibility text action and empty state. */
    act_expect((ush_access_request){.op = "act.text", .node = "modal/playlist-search", .text = "piano"}, NULL);
    CHECK(mzt_add_pl_visible_count(ui, state, NULL) == 1);
    CHECK(ui->add_pl_selected_idx == 3);
    CHECK(find_node("modal/playlist[core-piano]") != NULL);
    CHECK(find_node("modal/playlist[12]") == NULL);
    CHECK(require_node("modal/playlist-search-clear")->flags & USH_ACCESS_ENABLED);

    act_expect((ush_access_request){.op = "act.text", .node = "modal/playlist-search", .text = "zzz"}, NULL);
    CHECK(mzt_add_pl_visible_count(ui, state, NULL) == 0);
    CHECK(frame_has_text(&last_frame, "No playlist found. Create one below."));
    CHECK(!(require_node("modal/add")->flags & USH_ACCESS_ENABLED));

    /* + New playlist prefills trimmed query and Existing playlists returns cleanly. */
    act_expect((ush_access_request){.op = "act.activate", .node = "modal/new"}, NULL);
    CHECK(ui->active_modal == MZT_MODAL_TEXT_PROMPT);
    CHECK(ui->prompt_action == MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS);
    CHECK(strcmp(p6_text_input_text(&ui->modal_text_input), "pianozzz") == 0);
    CHECK(frame_has_text(&last_frame, "will be the first song."));
    CHECK(require_node("modal/back")->flags & USH_ACCESS_ENABLED);

    act_expect((ush_access_request){.op = "act.activate", .node = "modal/back"}, NULL);
    CHECK(ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST);
    CHECK(ui->modal_add_pl_path_count == 1);

    /* First Escape clears search query; second Escape closes modal. */
    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST);
    CHECK(ui->add_pl_search_input.len == 0U);
    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->active_modal == MZT_MODAL_NONE);

    /* Album add without playlist_editions hides + New playlist affordance. */
    mzt_playlist_album album = {.key = "Kind of Blue", .artist = "Miles Davis"};
    ui->album_add.albums = calloc(1U, sizeof(album));
    CHECK(ui->album_add.albums != NULL);
    ui->album_add.albums[0] = album;
    ui->album_add.count = 1U;
    state->playlist_editions = false;
    mzt_add_pl_reset_state(ui, state);
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    draw_and_audit();
    CHECK(!ui->popup_add_pl_new_rect.visible);
    CHECK(find_node("modal/new") == NULL);

    state->playlist_editions = true;
    draw_and_audit();
    CHECK(ui->popup_add_pl_new_rect.visible);
    CHECK(find_node("modal/new") != NULL);
    ui->album_add.count = 0U;
    free(ui->album_add.albums);
    ui->album_add.albums = NULL;

    /* Double-click confirms selected row and closes modal. */
    CHECK(mzt_ui_set_add_pl_paths(ui, paths, 1));
    mzt_add_pl_reset_state(ui, state);
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    draw_and_audit();
    send_click(ui->popup_add_pl_list_rect.x + 20.0f, ui->popup_add_pl_list_rect.y + 16.0f, 2U);
    CHECK(ui->active_modal == MZT_MODAL_NONE);
}

static void test_add_to_playlist_observed_and_extension(void) {
    seed_playlists();
    mzt_json_free(state->workflows[MZT_WORKFLOW_OBS_LIST].data);
    const char *obs_json =
        "{\"ok\":true,\"playlists\":["
        "{\"id\":\"obs-ytm-1\",\"title\":\"YTM Favorites\",\"count\":14,"
        "\"extension\":\"ytm\",\"service\":\"youtube-music\",\"collection_kind\":\"finite\",\"independent\":false},"
        "{\"id\":\"obs-gen-1\",\"title\":\"Auto Mix\",\"count\":25,"
        "\"extension\":\"ytm\",\"service\":\"youtube-music\",\"collection_kind\":\"generated\",\"independent\":false}"
        "]}";
    state->workflows[MZT_WORKFLOW_OBS_LIST].data = mzt_json_parse(obs_json, strlen(obs_json));
    CHECK(state->workflows[MZT_WORKFLOW_OBS_LIST].data != NULL);

    mzt_playlist_add_item ext_item = {0};
    snprintf(ext_item.path, sizeof(ext_item.path), "muzaiten-ext:ytm/vid-77");
    snprintf(ext_item.ext_connection_id, sizeof(ext_item.ext_connection_id), "conn-1");
    snprintf(ext_item.title, sizeof(ext_item.title), "Midnight Stream");
    snprintf(ext_item.artist, sizeof(ext_item.artist), "Stream Artist");
    snprintf(ext_item.album, sizeof(ext_item.album), "Stream Album");
    ext_item.duration_sec = 212.0;
    ext_item.catalogue_row = 2;
    ext_item.has_catalogue_coords = true;
    snprintf(ext_item.catalogue_route, sizeof(ext_item.catalogue_route), "route-abc");
    ext_item.catalogue_serial = 9U;

    CHECK(mzt_ui_set_add_pl_items(ui, &ext_item, 1));
    mzt_add_pl_reset_state(ui, state);
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    p6_text_input_set_focused(&ui->add_pl_search_input, true, 1ULL);
    draw_and_audit();

    /* Extension track metadata renders in song bar and finite observed playlist appears (generated mix excluded). */
    CHECK(frame_has_text(&last_frame, "Midnight Stream"));
    CHECK(frame_has_text(&last_frame, "Stream Artist"));
    CHECK(frame_has_text(&last_frame, "3:32"));
    CHECK(mzt_add_pl_total_count(ui, state, NULL) == 5);
    CHECK(find_node("modal/observed[obs-ytm-1]") != NULL);
    CHECK(find_node("modal/observed[obs-gen-1]") == NULL);
    CHECK(frame_has_text(&last_frame, "YTM Favorites"));
    CHECK(frame_has_text(&last_frame, "youtube-music (draft)"));

    /* Filtering for observed playlist selects it and tracks observed_id cleanly. */
    act_expect((ush_access_request){.op = "act.text", .node = "modal/playlist-search", .text = "ytm"}, NULL);
    CHECK(mzt_add_pl_visible_count(ui, state, NULL) == 1);
    CHECK(strcmp(ui->add_pl_selected_observed_id, "obs-ytm-1") == 0);
    const char *obs_id = NULL;
    char origin[128] = "";
    CHECK(mzt_add_pl_is_observed(ui, state, ui->add_pl_selected_idx, &obs_id, origin, sizeof(origin)));
    CHECK(obs_id != NULL && strcmp(obs_id, "obs-ytm-1") == 0);

    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->active_modal == MZT_MODAL_NONE);
    mzt_json_free(state->workflows[MZT_WORKFLOW_OBS_LIST].data);
    state->workflows[MZT_WORKFLOW_OBS_LIST].data = NULL;
}

static void test_delete_playlist_confirmation(void) {
    seed_playlists();
    mzt_playlist_info target = state->playlists[0];
    mzt_dialogs_confirm(ui, MZT_CONFIRM_DELETE_PLAYLIST, &target, ipc, NULL);
    draw_and_audit();
    CHECK(frame_has_text(&last_frame, "Delete playlist?"));
    CHECK(frame_has_text(&last_frame, "Late night jazz"));
    CHECK(frame_has_text(&last_frame, "All 42 songs"));
    CHECK(frame_has_text(&last_frame, "stay in your library."));
    CHECK(frame_has_text(&last_frame, "Delete playlist"));
    char win_id[48];
    snprintf(win_id, sizeof(win_id), "dialog/window[%d]", (int)MZT_DLG_CONFIRM_ACTION);
    CHECK(strcmp(require_node(win_id)->name, "Delete playlist?") == 0);

    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_NONE);

    mzt_confirm_playlist *items = calloc(3U, sizeof(*items));
    CHECK(items != NULL);
    items[0].id = 10;
    items[1].id = 11;
    snprintf(items[1].key, sizeof(items[1].key), "core-jazz");
    items[2].snapshot = true;
    snprintf(items[2].key, sizeof(items[2].key), "snap-1");
    mzt_dialogs_confirm_playlist_selection(ui, items, 3U, ipc, NULL);
    draw_and_audit();
    CHECK(frame_has_text(&last_frame, "Delete selected items?"));
    CHECK(frame_has_text(&last_frame, "2 playlists and 1 saved queue"));
    CHECK(frame_has_text(&last_frame, "Delete selected"));

    /* Connection generation change prevents stale deletion while closing cleanly. */
    state->connection_generation++;
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_NONE);
}

static void test_playlist_prompts(void) {
    seed_playlists();
    CHECK(mzt_ui_execute_menu_action(ui, MZT_ACT_PL_NEW, ipc, NULL));
    CHECK(ui->active_modal == MZT_MODAL_TEXT_PROMPT);
    draw_and_audit();
    CHECK(!(require_node("modal/accept")->flags & USH_ACCESS_ENABLED));

    /* Empty Enter stays open with notice; duplicate name shows non-blocking warning. */
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(ui->active_modal == MZT_MODAL_TEXT_PROMPT);
    send_text("Sunday morning");
    draw_and_audit();
    CHECK(require_node("modal/accept")->flags & USH_ACCESS_ENABLED);
    CHECK(frame_has_text(&last_frame, "Another playlist already uses this name."));

    send_key(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->active_modal == MZT_MODAL_NONE);

    /* Rename playlist ignores its own existing name when checking duplicates. */
    ui->selected_is_snapshot = false;
    ui->selected_playlist = 2;
    CHECK(mzt_ui_execute_menu_action(ui, MZT_ACT_PL_RENAME, ipc, NULL));
    draw_and_audit();
    CHECK(strcmp(p6_text_input_text(&ui->modal_text_input), "Sunday morning") == 0);
    CHECK(!frame_has_text(&last_frame, "Another playlist already uses this name."));
    send_text("Late night jazz");
    draw_and_audit();
    CHECK(frame_has_text(&last_frame, "Another playlist already uses this name."));
    send_key(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(ui->active_modal == MZT_MODAL_NONE);
    CHECK(strcmp(state->playlists[2].name, "Late night jazz") == 0);

    /* Non-playlist extension prompt remains protected. */
    ui->active_modal = MZT_MODAL_TEXT_PROMPT;
    ui->prompt_action = MZT_PROMPT_EXTENSION_ACTION;
    snprintf(ui->prompt_title, sizeof(ui->prompt_title), "Secret");
    snprintf(ui->prompt_label, sizeof(ui->prompt_label), "Token");
    (void)p6_text_input_set_text(&ui->modal_text_input, "");
    draw_and_audit();
    CHECK(require_node("modal/prompt")->flags & USH_ACCESS_PROTECTED);
    CHECK(require_node("modal/accept")->flags & USH_ACCESS_ENABLED);
    mzt_close_all_popups(ui);
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
    CHECK(renderer != NULL);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui != NULL);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    ipc = mzt_ipc_create();
    CHECK(ipc != NULL);
    mzt_ipc_load_demo_fixture(ipc);
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    access_state = mzt_access_create();
    CHECK(access_state != NULL);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);

    test_add_to_playlist_selector();
    test_add_to_playlist_observed_and_extension();
    test_delete_playlist_confirmation();
    test_playlist_prompts();

    mzt_access_destroy(access_state);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Umber playlist dialogs checks passed");
    return 0;
}
