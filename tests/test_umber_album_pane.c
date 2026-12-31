#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "album-pane:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

enum { ALBUMS = 12 };

int main(void) {
    mzt_paths paths;
    char why[256] = "";
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1100, 1000, true, false, NULL, &paths, 0,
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
    mzt_lib_album albums[ALBUMS] = {0};
    st->lib_albums = albums;
    st->lib_album_count = ALBUMS;
    for (int i = 0; i < ALBUMS; ++i) {
        snprintf(albums[i].title, sizeof(albums[i].title), "Album %d", i);
        snprintf(albums[i].selection_key, sizeof(albums[i].selection_key), "album-%d", i);
        snprintf(albums[i].album_artist, sizeof(albums[i].album_artist), "Invented Artist");
        albums[i].track_count = 1;
    }
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->layout.show_album_grid = true;

    static umber_frame frame;
    int covers = 0;
    for (int step = 0; step < 31 * 3; ++step) {
        const int height = 400 + step % 31 * 20;
        ui->layout.albums_art_size = (int[]){96, 176, 260}[step / 31];
        CHECK(mzt_ui_build_frame(ui, 1100, (float)height, st, renderer, &frame));
        gishur_box tile;
        CHECK(ui->vis_album_count > 0 && mzt_ui_find_node_box(ui, ID_ALBUM_TILE_BASE, &tile));
        for (uint32_t i = 0; i < frame.count; ++i) {
            const umber_command *c = &frame.commands[i];
            if (c->kind != UMBER_IMAGE || c->element != (uint32_t)ID_ALBUM_TILE_BASE || c->w < 40.0f) continue;
            ++covers;
            if (c->x < tile.x || c->x + c->w > tile.x + tile.width) {
                fprintf(stderr, "window height %d: a cover %.0f wide leaves its tile of %.0f\n", height,
                        (double)c->w, (double)tile.width);
                CHECK(false);
            }
        }
        mzt_ui_post_draw_scrub(ui);
    }
    CHECK(covers > 0);

    mzt_ui_destroy(ui);
    free(st);
    mzt_renderer_destroy(renderer);
    puts("Umber album pane passed");
    return 0;
}
