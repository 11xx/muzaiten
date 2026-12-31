#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "explorer-drawer:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

enum { WIDTH = 1000, ALBUMS = 24, SONGS = 60, SCREEN_MAX = 1200 };

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc_state *st;

static void library(void) {
    st = calloc(1, sizeof(*st));
    CHECK(st);
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->lib_albums_loaded = st->lib_tracks_loaded = st->lib_artists_loaded = true;
    st->lib_albums = calloc(ALBUMS, sizeof(*st->lib_albums));
    st->lib_tracks = calloc(SONGS, sizeof(*st->lib_tracks));
    CHECK(st->lib_albums && st->lib_tracks);
    st->lib_album_count = ALBUMS;
    st->lib_track_count = SONGS;
    for (int i = 0; i < ALBUMS; ++i) {
        mzt_lib_album *a = &st->lib_albums[i];
        snprintf(a->title, sizeof(a->title), "Album %02d", i);
        snprintf(a->selection_key, sizeof(a->selection_key), "album-%02d", i);
        strcpy(a->album_artist, "Invented Artist");
        a->track_count = SONGS;
    }
}

/* Gives every song to one album and opens it. */
static void expand(int album) {
    for (int i = 0; i < SONGS; ++i) {
        mzt_track *t = &st->lib_tracks[i];
        snprintf(t->title, sizeof(t->title), "Song %02d", i + 1);
        snprintf(t->path, sizeof(t->path), "/music/%02d-%02d.flac", album, i + 1);
        snprintf(t->album, sizeof(t->album), "Album %02d", album);
        strcpy(t->artist, "Invented Artist");
        t->track_number = i + 1;
    }
    st->lib_revision++;
    snprintf(ui->explorer_expanded_album, sizeof(ui->explorer_expanded_album), "Album %02d", album);
    snprintf(ui->explorer_expanded_album_key, sizeof(ui->explorer_expanded_album_key), "album-%02d", album);
    ui->cat_cache_valid = false;
}

static void draw(int height) {
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, WIDTH, height, st, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

static float tile_y(int album) {
    for (int i = 0; i < ui->vis_album_count; ++i) {
        gishur_box b;
        if (strcmp(ui->catalog.albums[ui->vis_album_indices[i]].selection_key,
                   st->lib_albums[album].selection_key) == 0 &&
            mzt_ui_find_node_box(ui, ID_ALBUM_TILE_BASE + (uint64_t)i, &b)) return b.y;
    }
    return -1.0f;
}

/* Scrolls from the top to the end in small steps. Every song must show in full
 * at some step, and no step may move an album by much more than it scrolls. */
static void read_to_the_end(int album, int height) {
    bool seen[SONGS] = {false};
    expand(album);
    ui->album_scroll_y = 0.0;
    draw(height);
    float row_h = 0.0f, last_next = -1.0f, step_max = 0.0f;
    const int next = album + ui->gishur_scroll_cache.album_cols;
    gishur_box grid;
    CHECK(mzt_ui_find_node_box(ui, ID_ALBUM_GRID, &grid));
    for (double y = 0.0;; y += 4.0) {
        ui->album_scroll_y = y;
        draw(height);
        for (int i = 0; i < ui->vis_drawer_row_count; ++i) {
            const mzt_visible_row_meta *r = &ui->vis_drawer_rows[i];
            row_h = fmaxf(row_h, r->hit_rect.height);
            int song = 0;
            CHECK(sscanf(r->title, "Song %d", &song) == 1);
            if (r->hit_rect.height >= row_h - 0.5f) seen[song - 1] = true;
        }
        float at = next < ALBUMS ? tile_y(next) : -1.0f;
        if (at > -0.5f && last_next > -0.5f) step_max = fmaxf(step_max, last_next - at);
        last_next = at;
        if (y > ui->last_album_max_scroll) break;
    }
    int missing = 0;
    for (int i = 0; i < SONGS; ++i) missing += !seen[i];
    if (missing) fprintf(stderr, "album %d at height %d: %d of %d songs never shown\n", album, height, missing, SONGS);
    CHECK(missing == 0);
    CHECK(step_max < 40.0f);
}

int main(void) {
    mzt_paths paths;
    char why[256] = "";
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, WIDTH, SCREEN_MAX, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    CHECK(ui);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    library();
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    mzt_ui_set_submode(ui, "explorer");

    /* An album in any row on screen keeps its cover and its songs when it opens. */
    expand(0);
    draw(SCREEN_MAX);
    const int cols = ui->gishur_scroll_cache.album_cols;
    CHECK(cols >= 2 && ALBUMS > cols * 3);
    for (int row = 0; row < 3; ++row) {
        expand(row * cols);
        ui->album_scroll_y = 0.0;
        draw(SCREEN_MAX);
        CHECK(tile_y(row * cols) > 0.0f);
        CHECK(ui->vis_drawer_row_count > 0);
    }

    read_to_the_end(0, 700);
    read_to_the_end(cols, 700);
    read_to_the_end(ALBUMS - 1, 700);
    read_to_the_end(cols, SCREEN_MAX);

    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    free(st->lib_albums);
    free(st->lib_tracks);
    free(st);
    puts("Umber explorer drawer passed");
    return 0;
}
