#include "renderer.h"
#include "ui_access.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            abort();                                                                          \
        }                                                                                     \
    } while (0)

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *st;
static mzt_command_list found;

static void draw(int w, int h) {
    umber_frame frame = {0};
    CHECK(mzt_ui_build_frame(ui, w, h, st, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

static void key(SDL_Keycode code, SDL_Keymod mod, bool repeat) {
    SDL_Event ev = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mod, .down = true, .repeat = repeat}};
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void press(SDL_Keycode code, SDL_Keymod mod) {
    key(code, mod, false);
    SDL_Event ev = {.key = {.type = SDL_EVENT_KEY_UP, .key = code, .mod = mod}};
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void type(const char *text) {
    SDL_Event ev = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = text}};
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static void open_finder(const char *query) {
    press(SDLK_K, SDL_KMOD_CTRL);
    CHECK(ui->dlg.active == MZT_DLG_COMMANDS && ui->dlg.inputs[0].focused);
    if (*query) type(query);
    draw(1280, 800);
}

static const mzt_command *first(const char *query) {
    mzt_commands_find(ui, st, query, &found);
    return found.count ? &found.rows[0] : NULL;
}

/* A command added to a menu has to be found by its own name, with the menu's own state and keys. */
static void test_every_menu_entry(void) {
    int listed = 0;
    for (int m = 0; m < 10; ++m) {
        const mzt_menu_def *menu = mzt_visible_menu_def(m, st);
        for (int i = 0; i < menu->count; ++i) {
            const mzt_menu_entry *e = &menu->entries[i];
            if (e->is_sep || e->has_submenu || e->action_id == MZT_ACT_HELP_COMMANDS) continue;
            mzt_commands_find(ui, st, e->label, &found);
            int row = 0;
            while (row < found.count && strcmp(found.rows[row].label, e->label)) ++row;
            /* These four open the same page as an entry with another name or another menu. */
            bool twice = e->action_id == MZT_ACT_SET_CHECKPOINTS || e->action_id == MZT_ACT_SET_LEGACY_ADOPTION ||
                         e->action_id == MZT_ACT_SET_ARTWORK_CACHE || e->action_id == MZT_ACT_RADIO_GENRE_CURATION;
            CHECK(row < found.count || twice);
            if (twice) continue;
            while (found.rows[row].action != e->action_id) CHECK(++row < found.count);
            CHECK(found.rows[row].enabled == mzt_menu_action_enabled(ui, st, e->action_id));
            const char *hint = mzt_menu_key_hint(ui, st, e);
            CHECK(!hint == !found.rows[row].keys && (!hint || !strcmp(hint, found.rows[row].keys)));
            ++listed;
        }
    }
    CHECK(listed > 90);
    mzt_commands_find(ui, st, "", &found);
    CHECK(found.count > listed && found.count < MZT_COMMAND_MAX);
    CHECK(found.rows[0].kind == MZT_COMMAND_VIEW && found.rows[0].index == MZT_VIEW_QUEUE);
}

static void test_ranking(void) {
    CHECK(!strcmp(first("quit")->label, "Quit"));
    CHECK(!strcmp(first("theme dark")->label, "Theme: Dark"));
    CHECK(!strcmp(first("dark theme")->label, "Theme: Dark"));
    CHECK(!strcmp(first("  hist")->label, "History"));
    CHECK(first("alsa")->kind == MZT_COMMAND_SETTINGS && !strcmp(found.rows[0].label, "Audio output"));
    CHECK(first("playlists duplicates")->action == MZT_ACT_PL_DEDUPE);
    CHECK(first("queue duplicates")->action == MZT_ACT_QUEUE_DEDUPE);
    CHECK(first("no such command") == NULL);
}

static void test_running(void) {
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    draw(1280, 800);
    open_finder("files");
    key(SDLK_RETURN, SDL_KMOD_NONE, false);
    CHECK(ui->dlg.active == MZT_DLG_NONE && ui->view == MZT_VIEW_FILES);
    /* The key that ran the command does nothing else until it is let go. */
    int row = ui->selected_row;
    uint64_t version = st->state_version;
    for (int i = 0; i < 3; ++i) key(SDLK_RETURN, SDL_KMOD_NONE, true);
    CHECK(ui->dlg.active == MZT_DLG_NONE && ui->selected_row == row && st->state_version == version);

    open_finder("shortcuts");
    press(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_KEYBINDINGS && mzt_settings_hosted(ui));
    mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
    mzt_dialogs_close(ui, NULL);

    open_finder("theme");
    CHECK(ui->dlg.cmd_selected == 0);
    press(SDLK_DOWN, SDL_KMOD_NONE);
    press(SDLK_DOWN, SDL_KMOD_NONE);
    press(SDLK_UP, SDL_KMOD_NONE);
    char chosen[256];
    snprintf(chosen, sizeof(chosen), "%s", ui->dlg.cmd_label);
    CHECK(!strcmp(chosen, "Theme: Light"));
    draw(1280, 800);
    CHECK(ui->dlg.cmd_selected == 1 && !strcmp(ui->dlg.cmd_label, chosen));
    type(" dark");
    draw(1280, 800);
    CHECK(ui->dlg.cmd_selected == 0);
    press(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(mzt_ui_effective_is_dark(ui));

    /* A command that cannot run now stays listed and does nothing. */
    st->scan_running = false;
    open_finder("stop scan");
    press(SDLK_RETURN, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_COMMANDS);
    press(SDLK_ESCAPE, SDL_KMOD_NONE);
    CHECK(ui->dlg.active == MZT_DLG_NONE);
}

/* The selected row is the one that runs, also when a job ends and the rows move. */
static void test_rows_that_move(void) {
    st->scan_running = false;
    open_finder("scan");
    const mzt_command *c = first("scan");
    int target = 0;
    while (strcmp(c[target].label, "Force full rescan")) CHECK(++target < found.count);
    for (int i = 0; i < target; ++i) press(SDLK_DOWN, SDL_KMOD_NONE);
    draw(1280, 800);
    st->scan_running = true;
    draw(1280, 800);
    mzt_commands_find(ui, st, "scan", &found);
    CHECK(!strcmp(found.rows[ui->dlg.cmd_selected].label, "Force full rescan"));
    st->scan_running = false;
    press(SDLK_ESCAPE, SDL_KMOD_NONE);
}

static void test_layout(void) {
    static const int sizes[][2] = {{1280, 800}, {640, 480}, {420, 340}};
    mzt_access *access = mzt_access_create();
    CHECK(access);
    open_finder("");
    for (size_t s = 0; s < SDL_arraysize(sizes); ++s) {
        for (int i = 0; i < 300; ++i) press(SDLK_DOWN, SDL_KMOD_NONE);
        draw(sizes[s][0], sizes[s][1]);
        draw(sizes[s][0], sizes[s][1]);
        const mzt_dlg_hit *chosen = NULL;
        int rows = 0;
        for (int i = 0; i < ui->dlg.hit_count; ++i) {
            const mzt_dlg_hit *h = &ui->dlg.hits[i];
            if (h->control != MZT_DHIT_ROW) continue; /* commands that cannot run now included */
            ++rows;
            CHECK(h->rect.y >= ui->dlg.input_boxes[0].y + ui->dlg.input_boxes[0].height);
            if (h->index == ui->dlg.cmd_selected) chosen = h;
        }
        CHECK(rows > 1 && chosen && chosen->rect.height > 27.0f);
        const ush_access_tree *tree = mzt_access_build(access, ui, st, sizes[s][0], sizes[s][1], true);
        int selected = 0;
        for (size_t i = 0; i < tree->count; ++i)
            selected += !strcmp(tree->nodes[i].role, "row") && (tree->nodes[i].flags & USH_ACCESS_SELECTED) &&
                        !strcmp(tree->nodes[i].name, chosen->label);
        CHECK(selected == 1);
        for (int i = 0; i < 300; ++i) press(SDLK_UP, SDL_KMOD_NONE);
        CHECK(ui->dlg.cmd_selected == 0);
    }
    press(SDLK_ESCAPE, SDL_KMOD_NONE);
    mzt_access_destroy(access);
}

static void test_own_binding_wins(void) {
    mzt_key_seq mine;
    CHECK(mzt_kb_parse_seq("Ctrl+K", &mine));
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_history", &mine, 1);
    press(SDLK_K, SDL_KMOD_CTRL);
    CHECK(ui->dlg.active == MZT_DLG_NONE && ui->view == MZT_VIEW_HISTORY);
    mzt_kb_clear_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_history");
}

int main(void) {
    mzt_paths paths = {0};
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
    ui = renderer ? mzt_ui_create(mzt_renderer_measure_core(renderer)) : NULL;
    ipc = mzt_ipc_create();
    CHECK(renderer && ui && ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ipc_load_demo_fixture(ipc);
    st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    draw(1280, 800);

    test_every_menu_entry();
    test_ranking();
    test_running();
    test_rows_that_move();
    test_layout();
    test_own_binding_wins();

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    return 0;
}
