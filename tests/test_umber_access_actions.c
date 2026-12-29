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

/* The Queue command stands for every bindable command that also has a menu item. */
static bool queue_opened(void) {
    bool opened = ui->view == MZT_VIEW_QUEUE;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    draw();
    return opened;
}

static void menu_command(void) {
    const mzt_ipc_state *state = mzt_ipc_get_state(ipc);
    mzt_keybinds saved_kb = ui->kb;
    int menu = -1;
    const mzt_menu_entry *entry = NULL;
    const mzt_menu_def *def;
    for (int m = 0; !entry && (def = mzt_get_menu_def(m)) != NULL; ++m) {
        for (int i = 0; i < def->count; ++i) {
            if (!def->entries[i].is_sep && def->entries[i].action_id == MZT_ACT_QUEUE_SHOW) {
                entry = &def->entries[i];
                menu = m;
            }
        }
    }
    CHECK(entry != NULL && strcmp(entry->label, "Show queue") == 0);
    char bar_id[64], menu_id[64], compact_id[64];
    snprintf(bar_id, sizeof(bar_id), "frame/menu[%d]", menu);
    snprintf(menu_id, sizeof(menu_id), "menu/action[%d,%d]", menu, (int)MZT_ACT_QUEUE_SHOW);
    snprintf(compact_id, sizeof(compact_id), "menu/item[%" PRIu64 ",%d]", (uint64_t)MZT_OVERLAY_COMPACT_MENU, menu);

    /* The menu item shows its key and works from the full and compact menus. */
    (void)queue_opened();
    const char *hint = mzt_menu_key_hint(ui, state, entry);
    CHECK(hint != NULL && strcmp(hint, "1") == 0);
    ACT(.op="act.activate", .node=bar_id);
    CHECK(ui->open_menu_idx == menu);
    const ush_access_node *item = find(menu_id);
    CHECK(strcmp(item->role, "menuitem") == 0 && strcmp(item->name, "Show queue") == 0);
    CHECK((item->flags & USH_ACCESS_ENABLED) != 0 && (item->actions & USH_ACCESS_ACTIVATE) != 0);
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    CHECK(ui->open_menu_idx == menu && ui->view == MZT_VIEW_LIBRARY);
    ACT(.op="act.activate", .node=menu_id);
    CHECK(ui->open_menu_idx == -1 && queue_opened());

    ui->menu_compact_menu = true;
    draw();
    ACT(.op="act.activate", .node="frame/compact-menu");
    CHECK(ui->compact_menu_open);
    ACT(.op="act.activate", .node=compact_id);
    CHECK(ui->open_menu_idx == menu);
    ACT(.op="act.activate", .node=menu_id);
    CHECK(!ui->compact_menu_open && ui->open_menu_idx == -1 && queue_opened());
    ui->menu_compact_menu = false;
    draw();

    /* The key belongs to the navigation scope and stays out of text, dialogs and sheets. */
    mzt_keybinds probe = ui->kb;
    mzt_kb_cancel_chord(&probe);
    mzt_kb_match_result match = mzt_kb_match(&probe, MZT_KB_SCOPE_NAVIGATION, SDLK_1, SDL_KMOD_NONE, 0.0);
    CHECK(match.consumed && match.action_id != NULL && strcmp(match.action_id, "open_queue") == 0);
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    CHECK(queue_opened());

    send_sdl_key(SDLK_F, SDL_KMOD_LCTRL, false);
    CHECK(ui->psb_open && ui->psb_input.focused);
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    CHECK(ui->view == MZT_VIEW_LIBRARY);
    send_sdl_key(SDLK_ESCAPE, SDL_KMOD_NONE, false);
    CHECK(!ui->psb_open);

    ACT(.op="act.activate", .node="frame/tab[search]");
    ACT(.op="act.focus", .node="search/query");
    CHECK(mzt_menu_key_hint(ui, state, entry) == NULL);
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    CHECK(ui->view == MZT_VIEW_SEARCH);
    ACT(.op="act.key", .key="Escape");

    ACT(.op="act.activate", .node="frame/tab[library]");
    ui->lib_active_filter_panel = 0;
    p6_text_input_set_focused(&ui->filter_artists_input, true, 0ULL);
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    CHECK(ui->view == MZT_VIEW_LIBRARY);
    p6_text_input_set_focused(&ui->filter_artists_input, false, 0ULL);
    ui->lib_active_filter_panel = -1;

    ui->active_modal = MZT_MODAL_ABOUT;
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    CHECK(ui->view == MZT_VIEW_LIBRARY);
    ui->active_modal = MZT_MODAL_NONE;

    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    CHECK(ui->view == MZT_VIEW_LIBRARY);
    mzt_dialogs_close(ui, NULL);

    const mzt_sheet sheets[] = {MZT_SHEET_SETTINGS, MZT_SHEET_AUTH};
    for (size_t i = 0; i < sizeof(sheets) / sizeof(sheets[0]); ++i) {
        mzt_ui_apply_sheet_demo_state(ui, sheets[i], ipc);
        mzt_view before = ui->view;
        send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
        CHECK(ui->view == before && ui->active_sheet == sheets[i]);
        mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
    }
    (void)queue_opened();

    /* A remapped command follows its new key through a save, an unbind and a reset. */
    mzt_key_seq custom;
    CHECK(mzt_kb_parse_seq("Ctrl+9", &custom));
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue", &custom, 1);
    hint = mzt_menu_key_hint(ui, state, entry);
    CHECK(hint != NULL && strcmp(hint, "Ctrl+9") == 0);
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    CHECK(ui->view == MZT_VIEW_LIBRARY);
    send_sdl_key(SDLK_9, SDL_KMOD_LCTRL, false);
    CHECK(queue_opened());

    char *dsl = NULL;
    size_t dsl_len = 0;
    CHECK(mzt_keybinds_format_dsl(&ui->kb, &dsl, &dsl_len) && dsl != NULL);
    CHECK(strstr(dsl, "bind open_queue \"Ctrl+9\"") != NULL);
    mzt_keybinds roundtrip;
    mzt_keybinds_init_defaults(&roundtrip);
    CHECK(mzt_keybinds_parse_dsl(&roundtrip, dsl, dsl_len, NULL, 0));
    char keys[64];
    mzt_kb_format_action_keys(&roundtrip, MZT_KB_SCOPE_NAVIGATION, "open_queue", keys, sizeof(keys));
    CHECK(strcmp(keys, "Ctrl+9") == 0);
    free(dsl);

    mzt_kb_unbind_action(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue");
    CHECK(mzt_menu_key_hint(ui, state, entry) == NULL);
    send_sdl_key(SDLK_1, SDL_KMOD_NONE, false);
    send_sdl_key(SDLK_9, SDL_KMOD_LCTRL, false);
    CHECK(ui->view == MZT_VIEW_LIBRARY);
    CHECK(mzt_ui_execute_menu_action(ui, MZT_ACT_QUEUE_SHOW, ipc, NULL) && queue_opened());

    mzt_kb_clear_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue");
    hint = mzt_menu_key_hint(ui, state, entry);
    CHECK(hint != NULL && strcmp(hint, "1") == 0);
    ui->kb = saved_kb;
    draw();
}

/* Key files can name commands this build does not have. Their lines neither
 * fail the file nor take a key away from a known command. */
static void unknown_commands(void) {
    static const char file[] = "umber-config 1\n\n[navigation]\n"
                               "bind open_now_playing \"1\" \"F11\"\n"
                               "unbind open_elsewhere\n"
                               "bind open_history \"Ctrl+8\"\n";
    mzt_keybinds kb;
    mzt_keybinds_init_defaults(&kb);
    char why[128] = "";
    CHECK(mzt_keybinds_parse_dsl(&kb, file, sizeof(file) - 1U, why, sizeof(why)));
    char keys[64];
    mzt_kb_format_action_keys(&kb, MZT_KB_SCOPE_NAVIGATION, "open_history", keys, sizeof(keys));
    CHECK(strcmp(keys, "Ctrl+8") == 0);
    mzt_kb_format_action_keys(&kb, MZT_KB_SCOPE_NAVIGATION, "open_queue", keys, sizeof(keys));
    CHECK(strcmp(keys, "1") == 0);
    CHECK(!mzt_kb_match(&kb, MZT_KB_SCOPE_NAVIGATION, SDLK_F11, SDL_KMOD_NONE, 0.0).consumed);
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
    menu_command();
    unknown_commands();
    mzt_access_destroy(accessibility);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber access actions passed");
    return 0;
}
