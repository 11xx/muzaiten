#include "studio_bridge.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "studio tabs:%d: %s\n", __LINE__, #e); exit(1); } } while (0)
enum { CONTROL_RADIUS = 210 }; /* its handle in the Theme tab */

static mzt_ui *ui;
static mzt_studio_bridge *studio;
static char skin_path[PATH_MAX];

static void radius(const char *to) {
    umber_studio_push_action(mzt_studio_bridge_ctx(studio), UMBER_STUDIO_ACT_SNAP, CONTROL_RADIUS, "", "", "", to, 0);
    CHECK(mzt_studio_bridge_apply_actions(studio, ui, NULL, NULL, 1280, 720));
}

static void key(int code) {
    CHECK(umber_studio_key(mzt_studio_bridge_ctx(studio), code, 0));
    CHECK(mzt_studio_bridge_apply_actions(studio, ui, NULL, NULL, 1280, 720));
}

/* What the next start reads, or -1 without a file. */
static float saved_radius(void) {
    char err[160] = "";
    mzt_skin skin;
    if (access(skin_path, F_OK) != 0) return -1.0f;
    mzt_skin_init_defaults(&skin);
    CHECK(mzt_skin_load_file(&skin, skin_path, err, sizeof(err)));
    return skin.radius.control_r;
}

int main(void) {
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char err[512] = "";
    mzt_renderer *rnd = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0,
                                            err, sizeof(err));
    CHECK(rnd);
    ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    studio = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &paths, NULL, true);
    CHECK(studio);
    mzt_paths_skin_file(&paths, "classic", skin_path, sizeof(skin_path));
    mzt_studio_bridge_set_active(studio, true);
    mzt_studio_bridge_set_tab(studio, "layout");
    mzt_studio_bridge_sync(studio, ui, rnd, 1280, 720);

    /* A skin nobody edited gets no file. */
    key(UMBER_STUDIO_KEY_SAVE);
    CHECK(saved_radius() == -1.0f);

    mzt_studio_bridge_set_tab(studio, "theme");
    radius("max");
    mzt_studio_bridge_set_tab(studio, "layout");
    key(UMBER_STUDIO_KEY_SAVE);
    CHECK(saved_radius() == 12.0f);

    /* Undo goes back past the save, so the file is behind again. */
    key(UMBER_STUDIO_KEY_UNDO);
    CHECK(mzt_ui_get_skin(ui)->radius.control_r == 4.0f);
    key(UMBER_STUDIO_KEY_SAVE);
    CHECK(saved_radius() == 4.0f);

    mzt_studio_bridge_destroy(studio);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(rnd);
    return 0;
}
