#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static umber_frame frame;

static void draw(int width) {
    for (int i = 0; i < 2; ++i) {
        assert(mzt_ui_build_frame(ui, width, 800, mzt_ipc_get_state(ipc), renderer, &frame));
        mzt_ui_post_draw_scrub(ui);
    }
}

static void click(float x, float y, int width) {
    for (int up = 0; up < 2; ++up) {
        SDL_Event e = {.button = {.type = up ? SDL_EVENT_MOUSE_BUTTON_UP : SDL_EVENT_MOUSE_BUTTON_DOWN,
            .button = SDL_BUTTON_LEFT, .down = !up, .clicks = 1, .x = x, .y = y}};
        (void)mzt_ui_handle_event(ui, &e, ipc, NULL);
    }
    draw(width);
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT"));
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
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
    static const int widths[] = {1280, 1000, 800};
    for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); ++i) {
        draw(widths[i]);
        gishur_box header, rows, first;
        assert(mzt_ui_find_node_box(ui, ID_TABLE_HEADER, &header) && mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &rows));
        const gishur_box button = ui->last_track_corner_box;
        assert(button.width >= 20 && button.x >= header.x && button.x + button.width <= header.x + header.width);
        assert(button.y >= header.y && button.y + button.height <= rows.y);

        /* The end of the first songs belongs to the songs, down to the last star. */
        for (uint64_t row = 0; row < 3; ++row) {
            assert(mzt_ui_find_node_box(ui, ID_ROW_BASE + row * 16U, &first));
            click(button.x + 4, first.y + first.height / 2, widths[i]);
            assert(!ui->track_cols_popover_open);
        }
        click(button.x + button.width / 2, button.y + button.height / 2, widths[i]);
        assert(ui->track_cols_popover_open && ui->popup_track_cols_rect.visible);
        assert(ui->popup_track_cols_rect.y >= button.y + button.height ||
               ui->popup_track_cols_rect.y + ui->popup_track_cols_rect.h <= button.y);
        click(button.x + button.width / 2, button.y + button.height / 2, widths[i]);
        assert(!ui->track_cols_popover_open);
    }
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Columns button checks passed");
    return 0;
}
