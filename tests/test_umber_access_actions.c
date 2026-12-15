#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "access actions line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_access *accessibility;
static const ush_access_tree *tree;

static void draw(void) {
    umber_frame frame;
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    CHECK(mzt_ui_build_frame(ui, 1280, 640, state, renderer, &frame));
    CHECK(mzt_renderer_draw(renderer, &frame, false, true));
    mzt_ui_post_draw_scrub(ui);
    tree = mzt_access_build(accessibility, ui, state, 1280, 640, true);
    CHECK(tree && tree->count);
}

static void expect(ush_access_request r, const char *error) {
    r.revision = tree->revision;
    const char *actual = mzt_access_action(ui, ipc, NULL, tree, &r);
    if ((!actual != !error) || (error && strcmp(actual, error))) {
        fprintf(stderr, "%s %s expected %s, got %s\n", r.op, r.node ? r.node : "",
                error ? error : "success", actual ? actual : "success");
        exit(1);
    }
    if (!actual) draw();
}

#define ACT(...) expect((ush_access_request){__VA_ARGS__}, NULL)
#define REFUSE(error, ...) expect((ush_access_request){__VA_ARGS__}, error)

static const ush_access_node *find(const char *prefix) {
    for (size_t i = 0; i < tree->count; ++i)
        if (!strncmp(tree->nodes[i].id, prefix, strlen(prefix))) return &tree->nodes[i];
    fprintf(stderr, "missing %s on %s\n", prefix, tree->screen);
    exit(1);
}

static void editing(void) {
    uint64_t previous = tree->revision;
    ACT(.op="act.activate", .node="frame/tab[search]");
    CHECK(ui->view == MZT_VIEW_SEARCH);
    ush_access_request stale = {.op="act.activate", .node="frame/tab[queue]", .revision=previous};
    const char *why = mzt_access_action(ui, ipc, NULL, tree, &stale);
    CHECK(why && !strcmp(why, "unavailable") && ui->view == MZT_VIEW_SEARCH);
    ACT(.op="act.focus", .node="search/query");
    CHECK(find("search/query")->flags & USH_ACCESS_FOCUSED);
    ACT(.op="act.text", .text="é");
    ACT(.op="act.key", .key="Shift+Left");
    ACT(.op="act.text", .node="search/query", .text="東京");
    CHECK(!strcmp(p6_text_input_text(&ui->search_input), "東京"));
    ACT(.op="act.key", .key="Shift+Left", .physical=true);
    ACT(.op="act.text", .node="search/query", .text="!", .physical=true);
    CHECK(!strcmp(p6_text_input_text(&ui->search_input), "東京!"));
    ACT(.op="act.activate", .node="frame/tab[queue]", .physical=true);
    CHECK(ui->view == MZT_VIEW_QUEUE);
    REFUSE("unknown-node", .op="act.text", .node="search/query", .text="stale");
}

static void playback(void) {
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    bool playing = state->is_playing;
    ACT(.op="act.focus", .node="frame/play-pause");
    CHECK(state->is_playing == playing && ui->player_focus == ID_BTN_PLAY);
    ACT(.op="act.key", .key="Enter");
    CHECK(state->is_playing != playing && !ui->player_activation);
    const ush_access_node *play = find("frame/play-pause");
    ACT(.op="act.activate", .has_point=true, .x=play->x + 2, .y=play->y + 2);
    CHECK(state->is_playing == playing);
    ACT(.op="act.pointer", .node="frame/play-pause", .action="move");
    CHECK(ui->marquees.pointer);
    ACT(.op="act.pointer", .action="leave");
    CHECK(!ui->marquees.pointer);
    REFUSE("bad-argument", .op="act.key", .key="Unrecognized");
    int prior = state->current_index;
    const ush_access_node *row = find("queue/row[");
    int index = mzt_access_table_row(ui, row->id);
    CHECK(index >= 0 && prior != index);
    ui->queue_frame_revision++;
    REFUSE("inactive", .op="act.activate", .node=row->id);
    CHECK(state->current_index == prior);
    ui->queue_frame_revision--;
    ACT(.op="act.activate", .node=row->id, .physical=true);
    CHECK(ui->focused_row == index && state->current_index == prior);
    ACT(.op="act.activate", .node=find("queue/row[")->id);
    CHECK(state->current_index == index);
    REFUSE("inactive", .op="act.activate", .node="queue/list");
    REFUSE("bad-argument", .op="act.pointer", .node="queue/list", .action="drag", .moves=201);
    ACT(.op="act.pointer", .node=find("queue/row[")->id, .action="drag", .moves=5, .dy=64, .lose_focus=true);
    CHECK(!ui->row_drag_armed && !ui->row_drag_active && !ui->queue_drag);
    CHECK(ui->last_list_max_scroll >= 20.0);
    ACT(.op="act.scroll", .node="queue/list", .dy=20);
    CHECK(fabs(ui->queue_scroll_y - 20.0) < .01);
    ACT(.op="act.scroll", .node="queue/list", .dy=-20, .physical=true);
    double now = mzt_now_ms();
    for (int i = 0; i < 200; ++i) (void)mzt_ui_tick(ui, now + 10.0 * i);
    CHECK(fabs(ui->queue_scroll_y) < .01);
    draw();
    ACT(.op="act.pointer", .node=find("queue/row[")->id, .action="down");
    CHECK(ui->row_drag_armed);
    ACT(.op="act.pointer", .node=find("queue/row[")->id, .action="up");
    CHECK(!ui->row_drag_armed);
}

static void boundaries(void) {
    ACT(.op="act.activate", .node="frame/menu[0]");
    CHECK(ui->open_menu_idx == 0);
    REFUSE("unknown-node", .op="act.activate", .node="frame/play-pause");
    ACT(.op="act.key", .key="Escape");
    CHECK(ui->open_menu_idx == -1);
    CHECK(mzt_ui_open_dialog_by_name(ui, "semantic-search", ipc, NULL));
    draw();
    ACT(.op="act.text", .node=find("dialog/entry[")->id, .text="music");
    CHECK(strstr(p6_text_input_text(&ui->dlg.inputs[0]), "music"));
    ACT(.op="act.key", .key="Escape");
    CHECK(ui->dlg.active == MZT_DLG_NONE);
    mzt_ui_apply_sheet_demo_state(ui, MZT_SHEET_SETTINGS, ipc);
    const char *why = mzt_access_action(ui, ipc, NULL, tree, &(ush_access_request){
        .op="act.activate", .node="frame/tab[search]", .revision=tree->revision});
    CHECK(why && !strcmp(why, "unavailable"));
    draw();
    REFUSE("unknown-node", .op="act.activate", .node="frame/tab[search]");
    REFUSE("unknown-node", .op="act.focus", .node="settings/slice");
    CHECK(ui->hub.page == MZT_SETTINGS_APPEARANCE);
    int height = ui->layout.tracks_row_height;
    char dir[sizeof(ui->paths.state_dir)];
    memcpy(dir, ui->paths.state_dir, sizeof(dir));
    snprintf(ui->paths.state_dir, sizeof(dir), "/dev/null/unwritable");
    ACT(.op="act.activate", .node="settings/action[106]");
    CHECK(ui->layout.tracks_row_height == height && ui->hub.error[0]);
    memcpy(ui->paths.state_dir, dir, sizeof(dir));
    ACT(.op="act.activate", .node="settings/action[106]");
    CHECK(ui->layout.tracks_row_height == height + 1 && mzt_settings_hosted(ui));
    ACT(.op="act.activate", .node="settings/action[104]");
    CHECK(ui->layout.theme == MZT_THEME_DARK && mzt_ui_effective_is_dark(ui));
    ACT(.op="act.activate", .node="settings/category[4]");
    CHECK(ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE && ui->layout.tracks_row_height == height + 1);
    ACT(.op="act.text", .node="settings/find", .text="history");
    ACT(.op="act.key", .key="Enter");
    CHECK(ui->active_modal == MZT_MODAL_SCROBBLING && ui->history_modal_subtab == 0);
    ACT(.op="act.activate", .node="settings/category[3]");
    CHECK(ui->hub.page == MZT_SETTINGS_QUEUE);
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    bool autoplay = state->queue_autoplay;
    CHECK(!strcmp(find("settings/action[116]")->name, "Append"));
    ACT(.op="act.activate", .node="settings/action[116]");
    CHECK(!strcmp(state->queue_play_collections, "append") && state->queue_autoplay == autoplay);
    ACT(.op="act.activate", .node="settings/action[117]");
    CHECK(!strcmp(state->queue_play_collections, "replace") && state->queue_autoplay == autoplay);
    ACT(.op="act.activate", .node="settings/action[115]");
    CHECK(!strcmp(state->queue_play_items, "replace") && !strcmp(state->queue_play_collections, "replace"));
    ACT(.op="act.activate", .node="settings/action[114]");
    CHECK(!strcmp(state->queue_play_items, "append") && state->queue_autoplay == autoplay);
    ACT(.op="act.key", .key="Control+Tab");
    CHECK(ui->dlg.active == MZT_DLG_PLAYBACK_PROFILE);
    ACT(.op="act.key", .key="Escape");
    mzt_ui_apply_sheet_demo_state(ui, MZT_SHEET_AUTH, ipc);
    draw();
    REFUSE("inactive", .op="act.text", .text="blocked");
    REFUSE("inactive", .op="act.key", .key="Control+v");
    const ush_access_node *secret = find("extensions-manager/password");
    CHECK((secret->flags & USH_ACCESS_PROTECTED) && !*secret->value);
    REFUSE("inactive", .op="act.activate", .node=secret->id);
    REFUSE("inactive", .op="act.text", .node=secret->id, .text="blocked", .physical=true);
    REFUSE("inactive", .op="act.pointer", .has_point=true, .x=secret->x + 1, .y=secret->y + 1, .clicks=1);
    ACT(.op="act.key", .key="Escape");
    CHECK(ui->active_sheet == MZT_SHEET_NONE);
    ACT(.op="act.activate", .node="frame/tab[extensions]");
    REFUSE("inactive", .op="act.activate", .node="extensions/back");
    REFUSE("inactive", .op="act.pointer", .node="extensions/back", .action="click", .clicks=1);
}

static void scrobbler_threshold(void) {
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    ACT(.op="act.activate", .node="frame/tab[history]");
    CHECK(ui->view == MZT_VIEW_HISTORY);
    ACT(.op="act.activate", .node="history/control[2,1]");
    CHECK(ui->history_subtab == 1);

    int before_pct = mzt_scrob_threshold_percent(state);
    int before_secs = mzt_scrob_threshold_seconds(state);
    ACT(.op="act.focus", .node="history/threshold-percent");
    CHECK((find("history/threshold-percent")->flags & USH_ACCESS_FOCUSED) &&
          ui->history_view.thresh_field == MZT_THRESH_PERCENT);
    ACT(.op="act.text", .text="72");
    ACT(.op="act.key", .key="Up");
    CHECK(!strcmp(find("history/threshold-percent")->value, "73") &&
          mzt_scrob_threshold_percent(state) == before_pct);
    ACT(.op="act.key", .key="Enter");
    CHECK(state->scrobble_percent == 73 && !strcmp(find("history/threshold-percent")->value, "73%"));

    ACT(.op="act.focus", .node="history/threshold-percent");
    ACT(.op="act.key", .key="Tab");
    CHECK((find("history/threshold-seconds")->flags & USH_ACCESS_FOCUSED) &&
          ui->history_view.thresh_field == MZT_THRESH_SECONDS);
    ACT(.op="act.text", .text="180");
    ACT(.op="act.key", .key="Escape");
    CHECK(ui->history_view.thresh_field == MZT_THRESH_NONE &&
          mzt_scrob_threshold_seconds(state) == before_secs);

    ACT(.op="act.pointer", .node="history/threshold-percent", .action="drag", .moves=5, .dx=20);
    CHECK(state->scrobble_percent == 83);
    ACT(.op="act.pointer", .node="history/threshold-percent", .action="drag", .moves=5, .dx=-20, .lose_focus=true);
    CHECK(state->scrobble_percent == 83 && !ui->history_view.thresh_drag_armed);

    double one_detent = mzt_wheel_delta_px(1, true);
    int expected_secs = before_secs < 3600 ? before_secs + 1 : 3600;
    ACT(.op="act.scroll", .node="history/threshold-seconds", .dy=-one_detent);
    CHECK(state->scrobble_min_secs == expected_secs && ui->history_view.tabs[1].y == 0.0);
}

static void send_sdl_key(SDL_Keycode key, SDL_Keymod mod, bool repeat) {
    SDL_Event down = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .mod = mod, .down = true, .repeat = repeat}};
    (void)mzt_ui_handle_event(ui, &down, ipc, NULL);
    if (!repeat) {
        SDL_Event up = {.key = {.type = SDL_EVENT_KEY_UP, .key = key, .mod = mod, .down = false}};
        (void)mzt_ui_handle_event(ui, &up, ipc, NULL);
    }
}

static void now_playing_command(void) {
    mzt_ipc_state *state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    mzt_keybinds saved_kb = ui->kb;
    char menu_id[64];
    snprintf(menu_id, sizeof(menu_id), "menu/action[1,%d]", (int)MZT_ACT_VIEW_NOW_PLAYING);

    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    draw();
    CHECK(!ui->now_playing_requested && !mzt_ui_take_now_playing_request(ui));
    CHECK(ui->layout.preset == MZT_PRESET_CLASSIC);

    /* 1. Native View > Now Playing menu item, accessible node, F11 hint, and semantic activation. */
    const mzt_menu_def *view_menu = mzt_get_menu_def(1);
    CHECK(view_menu != NULL && view_menu->count > 0);
    const mzt_menu_entry *np_entry = NULL;
    for (int i = 0; i < view_menu->count; ++i) {
        if (!view_menu->entries[i].is_sep && view_menu->entries[i].action_id == MZT_ACT_VIEW_NOW_PLAYING) {
            np_entry = &view_menu->entries[i];
            break;
        }
    }
    CHECK(np_entry != NULL && strcmp(np_entry->label, "Now Playing") == 0);
    const char *hint = mzt_menu_key_hint(ui, state, np_entry);
    CHECK(hint != NULL && strcmp(hint, "F11") == 0);

    ACT(.op="act.activate", .node="frame/menu[1]");
    CHECK(ui->open_menu_idx == 1);
    const ush_access_node *item = find(menu_id);
    CHECK(strcmp(item->role, "menuitem") == 0 && strcmp(item->name, "Now Playing") == 0);
    CHECK((item->flags & USH_ACCESS_ENABLED) != 0 && (item->actions & USH_ACCESS_ACTIVATE) != 0);

    /* F11 must not trigger while the menu overlay is open. */
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);

    ACT(.op="act.activate", .node=menu_id);
    CHECK(ui->open_menu_idx == -1 && ui->view == MZT_VIEW_QUEUE);
    CHECK(ui->now_playing_requested);
    CHECK(mzt_ui_take_now_playing_request(ui));
    CHECK(!ui->now_playing_requested && !mzt_ui_take_now_playing_request(ui));

    /* 2. Default F11 key via semantic act.key, collision-free across scopes, plus auto-repeat suppression. */
    for (int sc = 0; sc < MZT_KB_SCOPE_COUNT; ++sc) {
        mzt_keybinds probe = ui->kb;
        mzt_kb_cancel_chord(&probe);
        mzt_kb_match_result mr = mzt_kb_match(&probe, (mzt_kb_scope)sc, SDLK_F11, SDL_KMOD_NONE, 0.0);
        if (sc == MZT_KB_SCOPE_NAVIGATION) {
            CHECK(mr.consumed && mr.action_id != NULL && strcmp(mr.action_id, "open_now_playing") == 0);
        } else {
            CHECK(!mr.consumed && mr.action_id == NULL);
        }
    }
    ACT(.op="act.key", .key="F11");
    CHECK(mzt_ui_take_now_playing_request(ui));
    CHECK(!mzt_ui_take_now_playing_request(ui));
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, true);
    CHECK(!ui->now_playing_requested);

    /* 2b. Compact menu and keyboard menu navigation (F10 -> Right -> Enter on View > Now Playing). */
    ui->menu_compact_menu = true;
    draw();
    ACT(.op="act.activate", .node="frame/compact-menu");
    CHECK(ui->compact_menu_open);
    char compact_view_id[64];
    snprintf(compact_view_id, sizeof(compact_view_id), "menu/item[%" PRIu64 ",1]", (uint64_t)MZT_OVERLAY_COMPACT_MENU);
    ACT(.op="act.activate", .node=compact_view_id);
    CHECK(ui->open_menu_idx == 1);
    ACT(.op="act.activate", .node=menu_id);
    CHECK(!ui->compact_menu_open && ui->open_menu_idx == -1 && mzt_ui_take_now_playing_request(ui));
    ui->menu_compact_menu = false;
    draw();
    ACT(.op="act.key", .key="F10");
    ACT(.op="act.key", .key="Right");
    CHECK(ui->open_menu_idx == 1);
    ACT(.op="act.key", .key="Enter");
    CHECK(ui->open_menu_idx == -1 && mzt_ui_take_now_playing_request(ui));

    /* 3. Empty queue: both View > Now Playing and F11 remain available. */
    int saved_q_total = state->queue_total;
    size_t saved_q_count = state->queue_count;
    int saved_cur_idx = state->current_index;
    bool saved_playing = state->is_playing;
    char saved_title[sizeof(state->current_title)];
    char saved_artist[sizeof(state->current_artist)];
    char saved_path[sizeof(state->current_path)];
    memcpy(saved_title, state->current_title, sizeof(saved_title));
    memcpy(saved_artist, state->current_artist, sizeof(saved_artist));
    memcpy(saved_path, state->current_path, sizeof(saved_path));

    state->queue_total = 0;
    state->queue_count = 0;
    state->current_index = -1;
    state->is_playing = false;
    state->current_title[0] = '\0';
    state->current_artist[0] = '\0';
    state->current_path[0] = '\0';
    draw();

    CHECK(mzt_menu_action_enabled(ui, state, MZT_ACT_VIEW_NOW_PLAYING));
    ACT(.op="act.activate", .node="frame/menu[1]");
    ACT(.op="act.activate", .node=menu_id);
    CHECK(mzt_ui_take_now_playing_request(ui));
    ACT(.op="act.key", .key="F11");
    CHECK(mzt_ui_take_now_playing_request(ui));

    state->queue_total = saved_q_total;
    state->queue_count = saved_q_count;
    state->current_index = saved_cur_idx;
    state->is_playing = saved_playing;
    memcpy(state->current_title, saved_title, sizeof(saved_title));
    memcpy(state->current_artist, saved_artist, sizeof(saved_artist));
    memcpy(state->current_path, saved_path, sizeof(saved_path));
    draw();

    /* 4. Protect focused text inputs, modals, dialogs, and sheets. */
    send_sdl_key(SDLK_F, SDL_KMOD_LCTRL, false);
    CHECK(ui->psb_open && ui->psb_input.focused);
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);
    send_sdl_key(SDLK_ESCAPE, SDL_KMOD_NONE, false);
    CHECK(!ui->psb_open);

    ACT(.op="act.activate", .node="frame/tab[search]");
    ACT(.op="act.focus", .node="search/query");
    CHECK(mzt_menu_key_hint(ui, state, np_entry) == NULL);
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);
    ACT(.op="act.key", .key="Escape");

    ACT(.op="act.activate", .node="frame/tab[library]");
    ui->lib_active_filter_panel = 0;
    p6_text_input_set_focused(&ui->filter_artists_input, true, 0ULL);
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);
    p6_text_input_set_focused(&ui->filter_artists_input, false, 0ULL);
    ui->lib_active_filter_panel = -1;

    ui->active_modal = MZT_MODAL_ABOUT;
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);
    ui->active_modal = MZT_MODAL_NONE;

    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);
    mzt_dialogs_close(ui, NULL);

    mzt_ui_apply_sheet_demo_state(ui, MZT_SHEET_SETTINGS, ipc);
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);
    mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);

    mzt_ui_apply_sheet_demo_state(ui, MZT_SHEET_AUTH, ipc);
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);
    mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    draw();

    /* 5. Remap, retired preset suppression, unbind, DSL round-trip, and reset. */
    mzt_key_seq custom;
    CHECK(mzt_kb_parse_seq("Ctrl+9", &custom));
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_now_playing", &custom, 1);
    hint = mzt_menu_key_hint(ui, state, np_entry);
    CHECK(hint != NULL && strcmp(hint, "Ctrl+9") == 0);
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    CHECK(!ui->now_playing_requested);
    send_sdl_key(SDLK_9, SDL_KMOD_LCTRL, false);
    CHECK(mzt_ui_take_now_playing_request(ui));

    char *dsl = NULL;
    size_t dsl_len = 0;
    CHECK(mzt_keybinds_format_dsl(&ui->kb, &dsl, &dsl_len) && dsl != NULL);
    CHECK(strstr(dsl, "bind open_now_playing \"Ctrl+9\"") != NULL);
    mzt_keybinds roundtrip;
    mzt_keybinds_init_defaults(&roundtrip);
    CHECK(mzt_keybinds_parse_dsl(&roundtrip, dsl, dsl_len, NULL, 0));
    char fmt[64];
    mzt_kb_format_action_keys(&roundtrip, MZT_KB_SCOPE_NAVIGATION, "open_now_playing", fmt, sizeof(fmt));
    CHECK(strcmp(fmt, "Ctrl+9") == 0);
    free(dsl);

    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_now_playing");
    CHECK(mzt_menu_key_hint(ui, state, np_entry) == NULL);
    send_sdl_key(SDLK_F11, SDL_KMOD_NONE, false);
    send_sdl_key(SDLK_9, SDL_KMOD_LCTRL, false);
    CHECK(!ui->now_playing_requested);
    CHECK(mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_NOW_PLAYING, ipc, NULL));
    CHECK(mzt_ui_take_now_playing_request(ui));

    mzt_kb_clear_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_now_playing");
    hint = mzt_menu_key_hint(ui, state, np_entry);
    CHECK(hint != NULL && strcmp(hint, "F11") == 0);
    ui->kb = saved_kb;
    draw();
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
    mzt_ipc_load_demo_fixture(ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    ui->layout.queue_row_height = 44;
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    draw();
    editing();
    playback();
    boundaries();
    scrobbler_threshold();
    now_playing_command();
    mzt_access_destroy(accessibility);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber access actions passed");
    return 0;
}
