#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static umber_frame frame;

static void draw(int width) {
    for (int i = 0; i < 2; ++i) {
        assert(mzt_ui_build_frame(ui, width, 480, mzt_ipc_get_state(ipc), renderer, &frame));
        mzt_ui_post_draw_scrub(ui);
    }
}

static bool box(uint64_t id, gishur_box *b) {
    return mzt_ui_find_node_box(ui, id, b) && b->width > 0;
}

/* Menus, tabs, player buttons and corner buttons that end beyond the window. */
static int cut_off(int width) {
    static const uint64_t player[] = {ID_BTN_PREV, ID_BTN_PLAY, ID_BTN_NEXT, ID_SEEK_TRACK, ID_BTN_VOL_ICON,
                                      ID_BTN_REPEAT, ID_BTN_SHUFFLE};
    int cut = 0;
    gishur_box b;
    for (int i = 0; i < 10; ++i) cut += box(ID_MENU_ITEM_BASE + (uint64_t)i, &b) && b.x + b.width > (float)width + 0.5f;
    for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
        assert(box(ID_NAV_TAB_BASE + (uint64_t)i, &b));
        cut += b.x + b.width > (float)width + 0.5f;
    }
    for (size_t i = 0; i < sizeof(player) / sizeof(player[0]); ++i) {
        assert(box(player[i], &b));
        cut += b.x + b.width > (float)width + 0.5f;
    }
    return cut;
}

static void key(SDL_Keycode code, int width) {
    SDL_Event e = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .down = true}};
    (void)mzt_ui_handle_event(ui, &e, ipc, NULL);
    e.type = SDL_EVENT_KEY_UP;
    e.key.down = false;
    (void)mzt_ui_handle_event(ui, &e, ipc, NULL);
    draw(width);
}

static bool drawn(const char *text) {
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind == UMBER_TEXT && c->text && c->length == strlen(text) && !memcmp(c->text, text, c->length)) return true;
    }
    return false;
}

static void press(uint64_t id, int width) {
    gishur_box b;
    assert(box(id, &b));
    for (int up = 0; up < 2; ++up) {
        SDL_Event e = {.button = {.type = up ? SDL_EVENT_MOUSE_BUTTON_UP : SDL_EVENT_MOUSE_BUTTON_DOWN,
            .button = SDL_BUTTON_LEFT, .down = !up, .clicks = 1, .x = b.x + b.width / 2, .y = b.y + b.height / 2}};
        (void)mzt_ui_handle_event(ui, &e, ipc, NULL);
    }
    draw(width);
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT"));
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 480, true, false, NULL, &paths, 0, error, sizeof(error));
    assert(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    assert(ui);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    ipc = mzt_ipc_create();
    mzt_ipc_load_demo_fixture(ipc);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);

    int cut = 0;
    static const int widths[] = {1280, 1000, 800, 700, 640, 600, 560, 520, 480, 440, 400, 360};
    for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); ++i) {
        draw(widths[i]);
        int here = cut_off(widths[i]);
        if (here) printf("%d wide: %d controls beyond the edge\n", widths[i], here);
        cut += here;
    }
    fflush(stdout);
    assert(!cut);

    /* No view for listeners is wider than its window. Below 440 the lists on the left keep their width. */
    int wide = 0;
    for (int view = MZT_VIEW_QUEUE; view < MZT_VIEW_DIAGNOSTICS; ++view) {
        mzt_ui_set_view(ui, (mzt_view)view);
        for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]) && widths[i] >= 440; ++i) {
            draw(widths[i]);
            static const uint64_t parts[] = {ID_BODY, ID_VIEW_TOOLBAR, ID_LIST_VIEWPORT, ID_TABLE_HEADER};
            for (size_t j = 0; j < sizeof(parts) / sizeof(parts[0]); ++j) {
                gishur_box b;
                if (!box(parts[j], &b) || b.x + b.width <= (float)widths[i] + 0.5f) continue;
                printf("%s at %d: part %zu ends at %.0f\n", mzt_view_name((mzt_view)view), widths[i], j, b.x + b.width);
                ++wide;
            }
        }
    }
    fflush(stdout);
    assert(!wide);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);

    /* A wide window keeps everything, also after a narrow one. */
    draw(480);
    assert(!mzt_right_sidebar_active(&ui->layout, ui->view));
    draw(1280);
    assert(mzt_right_sidebar_active(&ui->layout, ui->view) && ui->layout.show_right_sidebar);
    assert(drawn("Settings") && drawn("History") && !drawn("Menu"));

    /* In a narrow one the menus open from one button, by pointer and by key. */
    draw(480);
    assert(drawn("Menu") && !drawn("Settings") && !ui->menu_compact_menu);
    press(ID_MENU_ITEM_BASE, 480);
    assert(mzt_has_any_overlay(ui) && drawn("Settings") && drawn("Help"));
    key(SDLK_ESCAPE, 480);
    assert(!mzt_has_any_overlay(ui));
    key(SDLK_F10, 480);
    assert(mzt_has_any_overlay(ui) && drawn("Settings"));
    key(SDLK_ESCAPE, 480);
    press(ID_NAV_TAB_BASE + MZT_VIEW_HISTORY, 480);
    assert(ui->view == MZT_VIEW_HISTORY);

    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Narrow window checks passed");
    return 0;
}
