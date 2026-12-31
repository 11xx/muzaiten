#include "ipc.h"
#include "mzt_layout_dsl.h"
#include "ui_internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "refused files line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_paths paths;
static mzt_renderer *renderer;
static char layout_file[PATH_MAX], skin_file[PATH_MAX];

static mzt_ui *start(void) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, true, NULL);
    return ui;
}

static void write_text(const char *path, const char *text) {
    char err[256] = "";
    CHECK(mzt_atomic_write_file(path, text, strlen(text), err, sizeof(err)));
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_paths_layout_file(&paths, layout_file, sizeof(layout_file));
    mzt_paths_skin_file(&paths, "night", skin_file, sizeof(skin_file));
    char why[512] = "", err[256] = "", good[MZT_LAYOUT_DSL_CAP];
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);

    mzt_layout_config own;
    mzt_layout_apply_preset(&own, MZT_PRESET_CLASSIC);
    CHECK(mzt_layout_dsl_format(&own, good, sizeof(good)) > 0U);
    write_text(layout_file, good);
    mzt_ui *ui = start();
    const float adjusted = ui->layout.artist_sidebar_width + 57.0f;
    ui->layout.artist_sidebar_width = adjusted;
    CHECK(mzt_ui_persist_workspace_runtime(ui));
    mzt_ui_destroy(ui);

    /* A slip while editing the file. */
    char slip[MZT_LAYOUT_DSL_CAP + 32];
    snprintf(slip, sizeof(slip), "%s  panle queue\n", good);
    write_text(layout_file, slip);
    ui = start();
    if (fabsf(ui->layout.artist_sidebar_width - adjusted) > 0.5f) {
        fprintf(stderr, "a refused layout file replaced the last layout, notice \"%s\"\n", ui->status_notice);
        abort();
    }
    CHECK(ui->status_notice_is_error && strstr(ui->status_notice, "Layout file not loaded. "));
    CHECK(strstr(ui->status_notice, ".layout:") && strstr(ui->status_notice, "panle") &&
          !strstr(ui->status_notice, paths.config_dir));

    /* The connecting notice replaces it, so it returns with the first answer. */
    mzt_ui_set_notice(ui, NULL);
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ipc);
    mzt_ipc_load_demo_fixture(ipc);
    mzt_sync_ipc_to_settings(ui, mzt_ipc_get_state(ipc));
    CHECK(ui->status_notice_is_error && strstr(ui->status_notice, "panle"));
    CHECK(mzt_ui_persist_workspace_runtime(ui));
    mzt_ui_destroy(ui);

    /* Taking the slip back brings the adjustments back too. */
    write_text(layout_file, good);
    ui = start();
    CHECK(fabsf(ui->layout.artist_sidebar_width - adjusted) < 0.5f && !ui->status_notice[0]);
    mzt_ui_destroy(ui);

    /* A file that is repaired by a real edit wins, as before. */
    write_text(layout_file, slip);
    ui = start();
    CHECK(mzt_ui_persist_workspace_runtime(ui));
    mzt_ui_destroy(ui);
    own.artist_sidebar_width += 11.0f;
    CHECK(mzt_layout_dsl_save_file(&own, layout_file, err, sizeof(err)));
    ui = start();
    CHECK(fabsf(ui->layout.artist_sidebar_width - own.artist_sidebar_width) < 0.5f);

    /* The same slip in the chosen skin. */
    write_text(skin_file, "[dark]\nrow selected blue-ish\n");
    snprintf(ui->layout.skin_name, sizeof(ui->layout.skin_name), "night");
    CHECK(mzt_ui_persist_workspace_runtime(ui));
    mzt_ui_destroy(ui);
    ui = start();
    CHECK(ui->status_notice_is_error && strstr(ui->status_notice, "Skin file not loaded. night.skin:2"));
    CHECK(strcmp(ui->layout.skin_name, "night") == 0);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    return 0;
}
