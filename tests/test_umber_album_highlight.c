#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "album-highlight:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

enum { ALBUMS = 200 };

/* The album whose whole tile is filled, or -1. The mouse is outside, so none is hovered. */
static int highlighted(mzt_ui *ui, const mzt_ipc_state *st, mzt_renderer *renderer) {
    static umber_frame frame;
    int found = -1;
    CHECK(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
    CHECK(ui->vis_album_count > 0);
    for (int i = 0; i < ui->vis_album_count; ++i) {
        gishur_box tile;
        CHECK(mzt_ui_find_node_box(ui, ID_ALBUM_TILE_BASE + i, &tile));
        for (uint32_t c = 0; c < frame.count; ++c) {
            const umber_command *cmd = &frame.commands[c];
            if (cmd->kind != UMBER_FILL || cmd->element != (uint32_t)(ID_ALBUM_TILE_BASE + i) ||
                fabsf(cmd->w - tile.width) > 2.0f || fabsf(cmd->h - tile.height) > 2.0f) continue;
            CHECK(found < 0 || found == ui->vis_album_indices[i]);
            found = ui->vis_album_indices[i];
        }
    }
    mzt_ui_post_draw_scrub(ui);
    return found;
}

int main(void) {
    mzt_paths paths;
    char why[256] = "";
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0,
                                                 why, sizeof(why));
    CHECK(renderer);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    mzt_ipc_state *st = calloc(1, sizeof(*st));
    CHECK(ui && st);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->lib_albums_loaded = st->lib_tracks_loaded = st->lib_artists_loaded = true;
    st->lib_albums = calloc(ALBUMS, sizeof(*st->lib_albums));
    CHECK(st->lib_albums);
    st->lib_album_count = ALBUMS;
    for (int i = 0; i < ALBUMS; ++i) {
        mzt_lib_album *a = &st->lib_albums[i];
        snprintf(a->title, sizeof(a->title), "Album %03d", i);
        snprintf(a->selection_key, sizeof(a->selection_key), "album-%03d", i);
        snprintf(a->album_artist, sizeof(a->album_artist), "Invented Artist");
        a->track_count = 1;
    }
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->layout.show_album_grid = true;

    CHECK(highlighted(ui, st, renderer) == 0);
    CHECK(ui->last_album_max_scroll > 2000.0);
    ui->album_scroll_y = 2000.0;
    CHECK(highlighted(ui, st, renderer) == -1);
    CHECK(ui->vis_album_indices[0] > 0);
    ui->album_scroll_y = 0.0;
    CHECK(highlighted(ui, st, renderer) == 0);

    mzt_ui_destroy(ui);
    free(st->lib_albums);
    free(st);
    mzt_renderer_destroy(renderer);
    puts("Umber album highlight passed");
    return 0;
}
