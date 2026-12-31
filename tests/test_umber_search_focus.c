/* Opening Search puts the caret in its box, whichever way the page opens. */
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 1280, HEIGHT = 720 };

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *state;
static SDL_Window *window;

static void draw(void) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, WIDTH, HEIGHT, state, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

/* A keyboard sends the text of a key only while the window accepts text. */
static void type(SDL_Keycode key, SDL_Keymod mod, const char *text) {
    const bool accepts = SDL_TextInputActive(window);
    SDL_Event down = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .mod = mod, .down = true}};
    (void)mzt_ui_handle_event(ui, &down, ipc, window);
    if (text != NULL && accepts) {
        SDL_Event entry = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = text}};
        (void)mzt_ui_handle_event(ui, &entry, ipc, window);
    }
    mzt_ui_apply_text_entry(ui, window);
    draw();
}

static void expect(bool condition, const char *what) {
    if (condition) return;
    fprintf(stderr, "failed: %s (page %d, box \"%s\", focused %d, text %d)\n", what, (int)ui->view,
            p6_text_input_text(&ui->search_input), ui->search_input.focused, SDL_TextInputActive(window));
    exit(1);
}

static bool in_box(const char *text) {
    return ui->view == MZT_VIEW_SEARCH && ui->search_input.focused && SDL_TextInputActive(window) &&
           strcmp(p6_text_input_text(&ui->search_input), text) == 0;
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT") != NULL);
    assert(SDL_Init(SDL_INIT_VIDEO));
    window = SDL_CreateWindow("search focus", WIDTH, HEIGHT, SDL_WINDOW_HIDDEN);
    assert(window != NULL);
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
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_ui_apply_text_entry(ui, window);
    draw();
    expect(!SDL_TextInputActive(window), "the library does not take text");

    type(SDLK_4, SDL_KMOD_NONE, "4");
    expect(in_box(""), "4 opens Search with the caret in the box and types nothing");
    expect(!mzt_ui_text_entry_in_progress(ui), "an idle box does not hold back a page change");
    type(SDLK_B, SDL_KMOD_NONE, "b");
    type(SDLK_1, SDL_KMOD_NONE, "1");
    expect(in_box("b1"), "letters and digits go to the box");

    type(SDLK_ESCAPE, SDL_KMOD_NONE, NULL);
    expect(in_box(""), "Escape clears the text first");
    type(SDLK_ESCAPE, SDL_KMOD_NONE, NULL);
    expect(ui->view == MZT_VIEW_SEARCH && !ui->search_input.focused && !SDL_TextInputActive(window),
           "a second Escape gives the keyboard back");
    type(SDLK_1, SDL_KMOD_NONE, "1");
    expect(ui->view == MZT_VIEW_QUEUE, "1 then opens the queue");

    mzt_ui_activate_tab(ui, state, window, MZT_VIEW_SEARCH);
    expect(in_box(""), "a click on the tab focuses the box");
    type(SDLK_A, SDL_KMOD_NONE, "a");
    mzt_ui_activate_tab(ui, state, window, MZT_VIEW_LIBRARY);
    expect(!ui->search_input.focused && !SDL_TextInputActive(window), "leaving releases the keyboard");
    mzt_ui_activate_tab(ui, state, window, MZT_VIEW_SEARCH);
    expect(in_box("a") && ui->search_input.caret == 1U && !p6_text_input_has_selection(&ui->search_input),
           "coming back keeps the text with the caret at its end");

    /* The page can change beneath a dialog. The dialog keeps the keyboard. */
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_ui_set_sheet(ui, MZT_SHEET_SETTINGS, window);
    draw();
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    mzt_ui_apply_text_entry(ui, window);
    draw();
    expect(!SDL_TextInputActive(window), "a page change beneath a dialog takes no text");
    type(SDLK_ESCAPE, SDL_KMOD_NONE, NULL);
    expect(ui->active_sheet == MZT_SHEET_NONE && in_box("a"), "closing the dialog leaves the caret in the box");

    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    puts("Search focus checks passed");
    return 0;
}
