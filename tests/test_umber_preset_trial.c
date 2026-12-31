#include "mzt_layout_dsl.h"
#include "ui_internal.h"

#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "preset trial line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static mzt_paths paths;
static mzt_renderer *renderer;
static char notice[256];

/* One session: start, read the panel width, set another one, close. */
static float session(const char *layout, int preset, float width) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, layout, preset >= 0, preset >= 0 ? (mzt_preset)preset : MZT_PRESET_CLASSIC,
                                   true, NULL);
    snprintf(notice, sizeof(notice), "%s", ui->status_notice);
    float shown = ui->layout.artist_sidebar_width;
    CHECK(preset < 0 || (int)ui->layout.preset == preset);
    if (width > 0.0f) ui->layout.artist_sidebar_width = width;
    CHECK(mzt_ui_persist_workspace_runtime(ui));
    mzt_ui_destroy(ui);
    return shown;
}

static void expect(const char *after, float shown, float width) {
    if (fabsf(shown - width) < 0.5f && notice[0] == '\0') return;
    fprintf(stderr, "after %s the panel is %.0f wide instead of %.0f, notice \"%s\"\n",
            after, (double)shown, (double)width, notice);
    abort();
}

int main(void) {
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "", err[256] = "", own_path[PATH_MAX], sub[PATH_MAX];
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 640, 480, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);

    float base_width = session(NULL, -1, 271.0f);
    expect("a restart", session(NULL, -1, 0.0f), 271.0f);

    /* Each base keeps its own adjustments, whichever comes in between. */
    (void)session(NULL, MZT_PRESET_COMPACT, 233.0f);
    expect("trying a preset", session(NULL, -1, 0.0f), 271.0f);
    expect("returning to the preset", session(NULL, MZT_PRESET_COMPACT, 0.0f), 233.0f);

    /* Adjustments saved against the former hash of a preset are parked under the present one. */
    {
        char base[PATH_MAX];
        mzt_paths_layout_file(&paths, base, sizeof(base));
        mzt_layout_config saved;
        mzt_layout_apply_preset(&saved, MZT_PRESET_COMPACT);
        saved.artist_sidebar_width = 241.0f;
        (void)session(NULL, MZT_PRESET_COMPACT, 0.0f);
        CHECK(mzt_workspace_save_runtime(&paths, base, "83b28b3602f17b0cb41132d88f16eeb2273561e92ed924baadbcbccac8f23e02",
                                         &saved, err, sizeof(err)));
        expect("an update between two bases", session(NULL, -1, 0.0f), 271.0f);
        expect("returning after an update", session(NULL, MZT_PRESET_COMPACT, 233.0f), 241.0f);
    }

    mzt_layout_config own;
    mzt_layout_apply_preset(&own, MZT_PRESET_QUEUE_FOCUS);
    mzt_paths_state_dir_umber(&paths, sub, sizeof(sub));
    CHECK(snprintf(own_path, sizeof(own_path), "%.3000s/own.layout", sub) > 0);
    own.artist_sidebar_width = 205.0f;
    CHECK(mzt_layout_dsl_save_file(&own, own_path, err, sizeof(err)));
    expect("opening a layout file", session(own_path, -1, 299.0f), 205.0f);
    expect("trying a layout file", session(NULL, -1, 0.0f), 271.0f);
    expect("returning to the file", session(own_path, -1, 0.0f), 299.0f);

    /* Adjustments that cannot be read are not replaced by those of another layout. */
    {
        char state[PATH_MAX];
        mzt_paths_workspace_state_file(&paths, state, sizeof(state));
        CHECK(chmod(state, 0) == 0);
        if (access(state, R_OK) != 0) {
            mzt_layout_config other;
            mzt_workspace_load_result loaded;
            CHECK(mzt_workspace_load(&paths, NULL, MZT_PRESET_CLASSIC, &other, &loaded, err, sizeof(err)));
            CHECK(loaded.workspace_locked);
        }
        CHECK(chmod(state, 0600) == 0);
        expect("a file that could not be read", session(own_path, -1, 0.0f), 299.0f);
    }

    /* An edited file still wins over adjustments made against its earlier contents. */
    own.artist_sidebar_width = 219.0f;
    CHECK(mzt_layout_dsl_save_file(&own, own_path, err, sizeof(err)));
    CHECK(fabsf(session(own_path, -1, 0.0f) - 219.0f) < 0.5f && strstr(notice, "Reloaded layout"));

    /* Resetting forgets the adjustments of the base for good. */
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    CHECK(mzt_ui_reset_layout_to_base(ui, err, sizeof(err)));
    CHECK(fabsf(ui->layout.artist_sidebar_width - base_width) < 0.5f);
    CHECK(mzt_ui_persist_workspace_runtime(ui));
    mzt_ui_destroy(ui);
    expect("a reset", session(NULL, -1, 0.0f), base_width);

    /* One file for each base at most. */
    int files = 0;
    DIR *dir = opendir(sub);
    CHECK(dir);
    for (struct dirent *e; (e = readdir(dir)) != NULL;) files += strncmp(e->d_name, "workspace.state", 15U) == 0;
    closedir(dir);
    CHECK(files <= 3);

    mzt_renderer_destroy(renderer);
    return 0;
}
