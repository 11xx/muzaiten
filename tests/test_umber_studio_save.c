#include "studio_bridge.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "studio save:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static void radius(mzt_ui *ui, float value) {
    mzt_skin skin = *mzt_ui_get_skin(ui);
    skin.radius.control_r = value;
    mzt_ui_set_skin(ui, &skin);
}

/* Ctrl+S in Studio, then what the next start reads. */
static float saved_radius(mzt_studio_bridge *studio, mzt_ui *ui, const char *path) {
    CHECK(umber_studio_key(mzt_studio_bridge_ctx(studio), UMBER_STUDIO_KEY_SAVE, 0));
    CHECK(mzt_studio_bridge_apply_actions(studio, ui, NULL, NULL, 1280, 720));
    char err[160] = "";
    mzt_skin skin;
    mzt_skin_init_defaults(&skin);
    CHECK(mzt_skin_load_file(&skin, path, err, sizeof(err)));
    return skin.radius.control_r;
}

static void compare(mzt_studio_bridge *studio, mzt_ui *ui, int held) {
    umber_studio_push_action(mzt_studio_bridge_ctx(studio), UMBER_STUDIO_ACT_COMPARE, 0, "", "", "", "", held);
    CHECK(mzt_studio_bridge_apply_actions(studio, ui, NULL, NULL, 1280, 720));
}

int main(void) {
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char err[512] = "", path[PATH_MAX];
    mzt_renderer *rnd = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0,
                                            err, sizeof(err));
    CHECK(rnd);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_studio_bridge *studio = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &paths, NULL, true);
    CHECK(studio);
    mzt_paths_skin_file(&paths, "classic", path, sizeof(path));

    mzt_studio_bridge_set_active(studio, true);
    mzt_studio_bridge_set_tab(studio, "theme");
    radius(ui, 5.0f);
    mzt_studio_bridge_sync(studio, ui, rnd, 1280, 720);
    CHECK(saved_radius(studio, ui, path) == 5.0f);

    /* Compare shows the saved look while it is held. */
    radius(ui, 9.0f);
    compare(studio, ui, 1);
    CHECK(mzt_ui_get_skin(ui)->radius.control_r == 5.0f);
    CHECK(saved_radius(studio, ui, path) == 9.0f);
    compare(studio, ui, 0);
    CHECK(mzt_ui_get_skin(ui)->radius.control_r == 9.0f);

    /* What was saved is the look the next Compare shows. */
    radius(ui, 3.0f);
    compare(studio, ui, 1);
    CHECK(mzt_ui_get_skin(ui)->radius.control_r == 9.0f);
    compare(studio, ui, 0);
    CHECK(mzt_ui_get_skin(ui)->radius.control_r == 3.0f);

    mzt_studio_bridge_destroy(studio);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(rnd);
    return 0;
}
