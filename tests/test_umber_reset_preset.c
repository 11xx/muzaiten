#include "ui_internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "reset preset line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_paths paths;
static mzt_renderer *renderer;

static mzt_ui *start(mzt_preset preset) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, true, preset, true, NULL);
    return ui;
}

int main(void) {
    char why[512] = "", err[256] = "";
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);

    for (int preset = MZT_PRESET_CLASSIC; preset <= MZT_PRESET_COMPACT; ++preset) {
        mzt_layout_config want;
        mzt_layout_apply_preset(&want, (mzt_preset)preset);
        mzt_ui *ui = start((mzt_preset)preset);
        CHECK(ui->layout.preset == (mzt_preset)preset);
        ui->layout.artist_sidebar_width += 40.0f;
        ui->layout.queue_row_height += 6;
        CHECK(mzt_ui_persist_workspace_runtime(ui));

        CHECK(mzt_ui_reset_layout_to_base(ui, err, sizeof(err)));
        if (ui->layout.preset != (mzt_preset)preset) {
            fprintf(stderr, "a window started with %s was reset to %s\n",
                    mzt_preset_name((mzt_preset)preset), mzt_preset_name(ui->layout.preset));
            abort();
        }
        CHECK(fabsf(ui->layout.artist_sidebar_width - want.artist_sidebar_width) < 0.5f);
        CHECK(ui->layout.queue_row_height == want.queue_row_height);

        /* Later adjustments belong to the same preset, so its next start finds them. */
        ui->layout.queue_row_height += 4;
        CHECK(mzt_ui_persist_workspace_runtime(ui));
        mzt_ui_destroy(ui);
        ui = start((mzt_preset)preset);
        CHECK(ui->layout.queue_row_height == want.queue_row_height + 4);
        mzt_ui_destroy(ui);
    }
    mzt_renderer_destroy(renderer);
    return 0;
}
