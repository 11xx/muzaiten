/* Show in File Manager does not wait for a file manager that is slow to answer. */
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if MUZAITEN_HAVE_SDBUS
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

static mzt_ui *ui;
static mzt_ipc *ipc;

/* Reports the requested address on the pipe and never answers the caller. */
static void silent_file_manager(int ready, int calls) {
    sd_bus *bus = NULL;
    assert(sd_bus_open_user(&bus) >= 0);
    assert(sd_bus_request_name(bus, "org.freedesktop.FileManager1", 0) >= 0);
    assert(write(ready, "r", 1U) == 1);
    for (;;) {
        sd_bus_message *message = NULL;
        const int got = sd_bus_process(bus, &message);
        assert(got >= 0);
        if (message != NULL &&
            sd_bus_message_is_method_call(message, "org.freedesktop.FileManager1", "ShowItems") > 0) {
            const char *uri = NULL;
            assert(sd_bus_message_enter_container(message, 'a', "s") > 0);
            assert(sd_bus_message_read(message, "s", &uri) > 0);
            assert(write(calls, uri, strlen(uri)) == (ssize_t)strlen(uri));
            sd_bus_message_ref(message); /* Keeps the caller waiting. */
        }
        sd_bus_message_unref(message);
        if (got == 0) assert(sd_bus_wait(bus, UINT64_MAX) >= 0);
    }
}

static double show(void) {
    const uint64_t start = SDL_GetTicksNS();
    ui->status_notice[0] = '\0';
    SDL_Event event = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_F9, .down = true}};
    (void)mzt_ui_handle_event(ui, &event, ipc, NULL);
    return (double)(SDL_GetTicksNS() - start) / 1e6;
}

int main(void) {
    const char *root = getenv("MUZAITEN_STATE_ROOT");
    assert(root != NULL);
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
    const mzt_key_seq seq = {.count = 1U, .key = {SDLK_F9}};
    mzt_kb_set_action_override(&ui->kb, MZT_KB_SCOPE_EXPLORER, "show_in_file_manager", &seq, 1);

    assert(mzt_ui_ensure_files_entries(ui, 1));
    mzt_file_entry *entry = &ui->files_entries[0];
    memset(entry, 0, sizeof(*entry));
    entry->is_audio = true;
    snprintf(entry->full_path, sizeof(entry->full_path), "%s/a song.flac", root);
    FILE *file = fopen(entry->full_path, "wb");
    assert(file != NULL && fclose(file) == 0);
    ui->files_entry_count = 1;
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    ui->files_restore_pending = false;
    snprintf(ui->files_current_path, sizeof(ui->files_current_path), "%s", root);
    snprintf(ui->files_loaded_dir, sizeof(ui->files_loaded_dir), "%s", root);
    ui->files_loaded_freeroam = ui->files_freeroam;
    mzt_sel_set_single(ui, 0);

    (void)show();
    assert(strcmp(ui->status_notice, "File manager unavailable") == 0);

    int ready[2], calls[2];
    assert(pipe(ready) == 0 && pipe(calls) == 0);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (child == 0) silent_file_manager(ready[1], calls[1]);
    char byte;
    assert(read(ready[0], &byte, 1U) == 1);

    const double elapsed = show();
    struct pollfd incoming = {.fd = calls[0], .events = POLLIN};
    char uri[1024] = "";
    if (poll(&incoming, 1U, 5000) == 1) (void)!read(calls[0], uri, sizeof(uri) - 1U);
    const char *name = strrchr(uri, '/');
    assert(kill(child, SIGKILL) == 0 && waitpid(child, NULL, 0) == child);
    if (elapsed > 250.0 || ui->status_notice[0] != '\0') {
        fprintf(stderr, "a file manager that does not answer held the window for %.0f ms, notice \"%s\"\n",
                elapsed, ui->status_notice);
        return 1;
    }
    assert(strncmp(uri, "file:///", 8U) == 0 && name != NULL && strcmp(name, "/a%20song.flac") == 0);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("File manager checks passed");
    return 0;
}
#else
int main(void) {
    puts("File manager checks skipped: built without D-Bus");
    return 0;
}
#endif
