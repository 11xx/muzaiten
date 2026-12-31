/* The path field in Files: select all, start over, and what has to stay. */
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mzt_ui *ui;
static mzt_ipc *ipc;
static int failures;

static void key(SDL_Keycode code, SDL_Keymod mod) {
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mod, .down = true}};
    (void)mzt_ui_handle_event(ui, &event, ipc, NULL);
}

static void type(const char *text) {
    SDL_Event event = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = text}};
    (void)mzt_ui_handle_event(ui, &event, ipc, NULL);
}

static void expect(const char *step, const char *path) {
    if (ui->files_x.path_editing && strcmp(ui->files_x.path_edit, path) == 0) return;
    fprintf(stderr, "%s: expected \"%s\", got \"%s\"\n", step, path, ui->files_x.path_edit);
    ++failures;
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0,
                                                 error, sizeof(error));
    assert(renderer != NULL);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    assert(ui != NULL && ipc != NULL);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    strcpy(ui->files_current_path, "/synthetic/music");

    key(SDLK_L, SDL_KMOD_CTRL);
    expect("open", "/synthetic/music");
    type("/new");
    expect("type at the end", "/synthetic/music/new");

    key(SDLK_L, SDL_KMOD_CTRL);
    expect("Ctrl+L while editing", "/synthetic/music");

    key(SDLK_A, SDL_KMOD_CTRL);
    type("/other");
    expect("type over the selection", "/other");
    type("/x");
    expect("type after replacing", "/other/x");

    assert(SDL_SetClipboardText("/pasted"));
    key(SDLK_A, SDL_KMOD_CTRL);
    key(SDLK_V, SDL_KMOD_CTRL);
    expect("paste over the selection", "/pasted");
    key(SDLK_V, SDL_KMOD_CTRL);
    expect("paste at the caret", "/pasted/pasted");

    key(SDLK_A, SDL_KMOD_CTRL);
    key(SDLK_RIGHT, SDL_KMOD_NONE);
    type("/end");
    expect("Right leaves the selection", "/pasted/pasted/end");
    key(SDLK_A, SDL_KMOD_CTRL);
    key(SDLK_LEFT, SDL_KMOD_NONE);
    type("/start");
    expect("Left leaves the selection", "/start/pasted/pasted/end");
    key(SDLK_A, SDL_KMOD_CTRL);
    key(SDLK_BACKSPACE, SDL_KMOD_NONE);
    expect("Backspace clears the selection", "");

    type("/again");
    key(SDLK_U, SDL_KMOD_CTRL);
    expect("Ctrl+U", "");
    key(SDLK_ESCAPE, SDL_KMOD_NONE);
    assert(!ui->files_x.path_editing && ui->selected_row_count == 0);
    assert(strcmp(ui->files_current_path, "/synthetic/music") == 0);

    if (failures != 0) return 1;
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Files path field checks passed");
    return 0;
}
