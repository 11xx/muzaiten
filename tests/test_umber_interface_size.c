#include "mzt_layout_dsl.h"
#include "renderer.h"
#include "ui_internal.h"

#include <math.h>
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

static mzt_paths paths;
static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;

static bool near(float a, float b) { return fabsf(a - b) < 0.01f; }

static ush_geometry_snapshot draw(umber_frame *frame) {
    mzt_renderer_set_interface_scale(renderer, (float)ui->layout.interface_percent / 100.0f);
    ush_geometry_snapshot g = mzt_renderer_geometry(renderer);
    CHECK(mzt_ui_build_frame_viewport(ui, g.viewport_w, g.viewport_h, mzt_ipc_get_state(ipc), renderer, frame));
    return g;
}

static void key(SDL_Keycode code, SDL_Keymod mod) {
    SDL_Event ev = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mod, .down = true}};
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static const umber_command *text(const umber_frame *f, const char *what) {
    for (uint32_t i = 0; i < f->count; ++i)
        if (f->commands[i].kind == UMBER_TEXT && f->commands[i].length == strlen(what) &&
            !memcmp(f->commands[i].text, what, strlen(what))) return &f->commands[i];
    return NULL;
}

static void test_steps(void) {
    CHECK(mzt_layout_interface_step(100, 1) == 110 && mzt_layout_interface_step(100, -1) == 90);
    CHECK(mzt_layout_interface_step(130, 1) == 150 && mzt_layout_interface_step(130, -1) == 125);
    CHECK(mzt_layout_interface_step(200, 1) == 200 && mzt_layout_interface_step(80, -1) == 80);
}

static void test_file(void) {
    static char plain[16384], sized[16384];
    char err[256] = "";
    mzt_layout_config cfg, back;
    mzt_layout_apply_preset(&cfg, MZT_PRESET_CLASSIC);
    CHECK(cfg.interface_percent == 100 && mzt_layout_dsl_format(&cfg, plain, sizeof(plain)));
    CHECK(strstr(plain, "  chrome\n"));
    cfg.interface_percent = 150;
    CHECK(mzt_layout_dsl_format(&cfg, sized, sizeof(sized)) && strstr(sized, "  chrome size=150\n"));
    CHECK(mzt_layout_dsl_parse(&back, sized, strlen(sized), "saved", err, sizeof(err)));
    CHECK(back.interface_percent == 150 && mzt_layout_equals(&cfg, &back));
    char *size = strstr(sized, "size=150");
    memcpy(size, "size=999", 8U);
    CHECK(!mzt_layout_dsl_parse(&back, sized, strlen(sized), "saved", err, sizeof(err)) && strstr(err, "size"));
}

/* Everything grows by the same factor, and a click lands where it is drawn. */
static void test_drawing(void) {
    umber_frame frame = {0};
    ush_geometry_snapshot g = draw(&frame);
    CHECK(near(g.viewport_w, 1600.0f) && near(g.text_scale, 1.0f));
    const umber_command *menu = text(&frame, "Playback");
    CHECK(menu);
    const float x = menu->x, h = menu->h;
    ui->layout.interface_percent = 200;
    g = draw(&frame);
    CHECK(near(g.viewport_w, 800.0f) && near(g.viewport_h, 500.0f) && near(g.text_scale, 2.0f));
    CHECK(g.pixel_w == 1600 && g.logical_w == 1600);
    menu = text(&frame, "Playback");
    CHECK(menu && fabsf(menu->x - 2.0f * x) <= 2.0f && fabsf(menu->h - 2.0f * h) <= 2.0f);
    gishur_box box;
    CHECK(mzt_ui_find_node_box(ui, ID_MENU_ITEM_BASE + 4U, &box));
    CHECK(menu->x >= box.x * 2.0f && menu->x < (box.x + box.width) * 2.0f);
    ui->layout.interface_percent = 100;
}

/* A size that fits a large window gives way in a small one, and comes back. */
static void test_small_window(void) {
    char error[256] = "";
    mzt_renderer *small = mzt_renderer_create(MZT_BACKEND_CPU, 800, 600, true, false, NULL, &paths, 0,
                                              error, sizeof(error));
    CHECK(small);
    mzt_renderer_set_interface_scale(small, 2.0f);
    ush_geometry_snapshot g = mzt_renderer_geometry(small);
    CHECK(near(g.viewport_w, 640.0f) && near(g.viewport_h, 480.0f));
    mzt_renderer_set_interface_scale(small, 0.8f);
    g = mzt_renderer_geometry(small);
    CHECK(near(g.viewport_w, 1000.0f));
    mzt_renderer_destroy(small);
    small = mzt_renderer_create(MZT_BACKEND_CPU, 480, 400, true, false, NULL, &paths, 0, error, sizeof(error));
    CHECK(small);
    mzt_renderer_set_interface_scale(small, 1.5f);
    g = mzt_renderer_geometry(small);
    CHECK(near(g.viewport_w, 480.0f) && near(g.text_scale, 1.0f));
    mzt_renderer_destroy(small);
}

static void test_keys(void) {
    umber_frame frame = {0};
    (void)draw(&frame);
    key(SDLK_EQUALS, SDL_KMOD_CTRL);
    CHECK(ui->layout.interface_percent == 110);
    key(SDLK_PLUS, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    CHECK(ui->layout.interface_percent == 125);
    mzt_dialogs_open(ui, MZT_DLG_COLUMN_OPTIONS, ipc, NULL);
    key(SDLK_KP_PLUS, SDL_KMOD_CTRL);
    CHECK(ui->layout.interface_percent == 150 && ui->dlg.active == MZT_DLG_COLUMN_OPTIONS);
    mzt_dialogs_close(ui, NULL);

    /* Saved at once, and kept by a layout preset. */
    mzt_ui *again = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(again);
    mzt_ui_set_paths(again, &paths);
    mzt_ui_load_workspace_and_skin(again, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    CHECK(again->layout.interface_percent == 150);
    mzt_ui_apply_preset(again, MZT_PRESET_COMPACT, false);
    CHECK(again->layout.interface_percent == 150);
    mzt_ui_destroy(again);

    key(SDLK_MINUS, SDL_KMOD_CTRL);
    CHECK(ui->layout.interface_percent == 125);
    CHECK(mzt_ui_execute_menu_action(ui, MZT_ACT_VIEW_NORMAL_SIZE, ipc, NULL) && ui->layout.interface_percent == 100);
    CHECK(!mzt_menu_action_enabled(ui, mzt_ipc_get_state(ipc), MZT_ACT_VIEW_NORMAL_SIZE));

    mzt_key_seq mine;
    CHECK(mzt_kb_parse_seq("Ctrl+-", &mine));
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_history", &mine, 1);
    key(SDLK_MINUS, SDL_KMOD_CTRL);
    CHECK(ui->layout.interface_percent == 100 && ui->view == MZT_VIEW_HISTORY);
}

int main(void) {
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1600, 1000, true, false, NULL, &paths, 0, error, sizeof(error));
    ui = renderer ? mzt_ui_create(mzt_renderer_measure_core(renderer)) : NULL;
    ipc = mzt_ipc_create();
    CHECK(renderer && ui && ipc);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ipc_load_demo_fixture(ipc);

    test_steps();
    test_file();
    test_drawing();
    test_small_window();
    test_keys();

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    return 0;
}
