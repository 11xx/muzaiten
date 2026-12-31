#include "studio_bridge.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "studio undo:%d: %s\n", __LINE__, #e); exit(1); } } while (0)
enum { W = 1280, H = 720 };

static mzt_ui *ui;
static mzt_studio_bridge *studio;

static bool pointer(int kind, float x, float y) {
    (void)umber_studio_pointer(mzt_studio_bridge_ctx(studio), 0, kind, x, y, 0.0f);
    return mzt_studio_bridge_apply_actions(studio, ui, NULL, NULL, W, H);
}

static void undo(void) {
    CHECK(umber_studio_key(mzt_studio_bridge_ctx(studio), UMBER_STUDIO_KEY_UNDO, 0));
    CHECK(mzt_studio_bridge_apply_actions(studio, ui, NULL, NULL, W, H));
}

/* Presses at x, moves right in steps and lets go. */
static void drag(float x, float y) {
    CHECK(pointer(UMBER_STUDIO_PTR_DOWN, x, y));
    for (float to = x + 6.0f; to <= x + 30.0f; to += 6.0f) (void)pointer(UMBER_STUDIO_PTR_MOVE, to, y);
    (void)pointer(UMBER_STUDIO_PTR_UP, x + 30.0f, y);
}

/* Draws the panel and finds a slider the way the mouse does. */
static void find_slider(float *x, float *y) {
    umber_command *cmds = NULL;
    int32_t *clips = NULL;
    char *text = NULL;
    uint32_t n_cmds = 0, cap_cmds = 0, n_clips = 0, cap_clips = 0;
    size_t used = 0, cap_text = 0;
    CHECK(mzt_studio_bridge_emit_canvas_overlay(studio, ui, W, H, &cmds, &n_cmds, &cap_cmds, &clips, &n_clips,
                                                &cap_clips, &text, &used, &cap_text));
    free(cmds);
    free(clips);
    free(text);
    for (*y = 0.0f; *y < H; *y += 3.0f) {
        for (*x = 0.0f; *x < W; *x += 3.0f) {
            (void)pointer(UMBER_STUDIO_PTR_MOVE, *x, *y);
            if (umber_studio_cursor_hint(mzt_studio_bridge_ctx(studio)) == UMBER_STUDIO_CURSOR_EW_RESIZE) return;
        }
    }
    CHECK(!"a slider in the panel");
}

int main(void) {
    mzt_paths paths;
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char err[512] = "";
    mzt_renderer *rnd = mzt_renderer_create(MZT_BACKEND_CPU, W, H, true, false, NULL, &paths, 0, err, sizeof(err));
    CHECK(rnd);
    ui = mzt_ui_create(mzt_renderer_measure_core(rnd));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    studio = mzt_studio_bridge_create(mzt_renderer_measure_core(rnd), &paths, NULL, true);
    CHECK(studio);
    mzt_studio_bridge_set_active(studio, true);
    mzt_studio_bridge_set_tab(studio, "layout");
    mzt_studio_bridge_sync(studio, ui, rnd, W, H);

    float x, y;
    find_slider(&x, &y);
    const mzt_layout_config *now = mzt_ui_get_layout(ui);
    const float artist = now->artist_sidebar_width, right = now->right_sidebar_width;
#define SAME(a, r) (now->artist_sidebar_width == (a) && now->right_sidebar_width == (r))

    /* Many values, one edit, one undo. */
    drag(x, y);
    const float artist1 = now->artist_sidebar_width, right1 = now->right_sidebar_width;
    CHECK(!SAME(artist, right));
    undo();
    CHECK(SAME(artist, right));

    /* Two drags take two. */
    drag(x, y);
    drag(x + 20.0f, y);
    CHECK(!SAME(artist1, right1));
    undo();
    CHECK(SAME(artist1, right1));
    undo();
    CHECK(SAME(artist, right));

    mzt_studio_bridge_destroy(studio);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(rnd);
    return 0;
}
