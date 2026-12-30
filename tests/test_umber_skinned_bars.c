#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "skinned-bars:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

enum { PLAYLISTS = 60 };

int main(void) {
    mzt_paths paths;
    char why[256] = "";
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 700, true, false, NULL, &paths, 0,
                                                 why, sizeof(why));
    CHECK(renderer);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ui && ipc);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->playlists_loaded = st->snapshots_loaded = true;
    st->playlists = calloc(PLAYLISTS, sizeof(*st->playlists));
    CHECK(st->playlists);
    st->playlist_count = st->playlist_cap = PLAYLISTS;
    for (int i = 0; i < PLAYLISTS; ++i) {
        st->playlists[i].id = i + 1;
        snprintf(st->playlists[i].name, sizeof(st->playlists[i].name), "Playlist %02d", i + 1);
    }
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);

    /* Scrolled to its end, the sidebar ends with its last row, whatever heights a skin gives the bars. */
    const float bars[][3] = {{22, 34, 62}, {36, 48, 96}, {18, 24, 48}};
    for (size_t i = 0; i < sizeof(bars) / sizeof(bars[0]); ++i) {
        ui->skin.geometry.menu_height = bars[i][0];
        ui->skin.geometry.nav_height = bars[i][1];
        ui->skin.geometry.player_height = bars[i][2];
        ui->skin_rev++;
        ui->playlist_sidebar_scroll_y = 1e6;
        umber_frame frame;
        CHECK(mzt_ui_build_frame(ui, 1280, 700, st, renderer, &frame));
        gishur_box view, last;
        CHECK(mzt_ui_find_node_box(ui, ID_PL_SB_VIEWPORT, &view));
        CHECK(ui->vis_pl_sb_count > 0 && ui->vis_pl_sb_indices[ui->vis_pl_sb_count - 1] == ui->pl_sb_count - 1);
        CHECK(mzt_ui_find_node_box(ui, ID_PL_SB_ROW_BASE + (uint64_t)(ui->vis_pl_sb_count - 1), &last));
        const float past = last.y + last.height - (view.y + view.height);
        if (fabsf(past) > 1.0f) {
            fprintf(stderr, "bars %g, %g, %g: the last row ends %g pixels past the sidebar\n",
                    bars[i][0], bars[i][1], bars[i][2], past);
            return 1;
        }
        mzt_ui_post_draw_scrub(ui);
    }

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber skinned bars passed");
    return 0;
}
