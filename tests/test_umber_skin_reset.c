#include "ipc.h"
#include "mzt_layout_dsl.h"
#include "ui_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "skin reset line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_paths paths;
static mzt_renderer *renderer;

static mzt_ui *start(void) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, true, NULL);
    return ui;
}

/* The next start has to show the skin that is on screen now. */
static mzt_ui *restart(mzt_ui *ui, const char *after) {
    char shown[64];
    snprintf(shown, sizeof(shown), "%s", ui->skin.name);
    uint32_t accent = ui->skin.dark.accent;
    CHECK(mzt_ui_persist_workspace_runtime(ui));
    mzt_ui_destroy(ui);
    ui = start();
    if (strcmp(ui->skin.name, shown) != 0 || ui->skin.dark.accent != accent) {
        fprintf(stderr, "after %s the window showed \"%s\", and \"%s\" at the next start\n", after, shown, ui->skin.name);
        abort();
    }
    return ui;
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    static const char night[] = "[dark]\naccent bg #aa5500\n";
    char file[PATH_MAX], why[512] = "", err[256] = "";
    mzt_paths_skin_file(&paths, "night", file, sizeof(file));
    CHECK(mzt_atomic_write_file(file, night, sizeof(night) - 1U, err, sizeof(err)));
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, &paths, 0, why, sizeof(why));
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(renderer && ipc);

    mzt_ui *ui = start();
    CHECK(mzt_ui_load_skin_name(ui, "night", err, sizeof(err)));
    ui = restart(ui, "choosing a skin");
    CHECK(strcmp(ui->skin.name, "night") == 0);

    /* A preset arranges panels. Like the choice in Settings, it keeps theme and skin. */
    mzt_ui_apply_preset(ui, MZT_PRESET_COMPACT, false);
    ui = restart(ui, "a preset");
    CHECK(strcmp(ui->skin.name, "night") == 0);

    /* The base layout names its own skin, so a reset brings that one to the screen. */
    CHECK(mzt_ui_reset_layout_to_base(ui, err, sizeof(err)));
    ui = restart(ui, "a reset");
    CHECK(strcmp(ui->skin.name, "classic") == 0);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    return 0;
}
