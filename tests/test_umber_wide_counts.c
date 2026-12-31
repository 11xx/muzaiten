#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "wide-counts:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

enum { ARTISTS = 3, SONGS = 40, FIRST = 12340 };

static umber_frame frame;

static bool drew(uint32_t from, uint32_t to, const char *text) {
    bool found = false;
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind != UMBER_TEXT || c->element < from || c->element >= to) continue;
        if (c->length == strlen(text) && memcmp(c->text, text, c->length) == 0) found = true;
    }
    if (!found) fprintf(stderr, "%s was not drawn in full\n", text);
    return found;
}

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

    static const int albums[ARTISTS] = {7, 1000, 23456};
    st->lib_albums_loaded = st->lib_tracks_loaded = st->lib_artists_loaded = true;
    st->lib_artists = calloc(ARTISTS, sizeof(*st->lib_artists));
    CHECK(st->lib_artists);
    st->lib_artist_count = ARTISTS;
    for (int i = 0; i < ARTISTS; ++i) {
        snprintf(st->lib_artists[i].name, sizeof(st->lib_artists[i].name), "Invented Artist %d", i);
        snprintf(st->lib_artists[i].selection_key, sizeof(st->lib_artists[i].selection_key), "artist-%d", i);
        st->lib_artists[i].album_count = albums[i];
    }

    free(st->queue_items);
    st->queue_items = calloc(SONGS, sizeof(*st->queue_items));
    CHECK(st->queue_items);
    st->queue_count = st->queue_cap = SONGS;
    st->queue_total = 30000;
    st->queue_slice_offset = FIRST;
    for (int i = 0; i < SONGS; ++i) {
        st->queue_items[i].index = FIRST + i;
        snprintf(st->queue_items[i].title, sizeof(st->queue_items[i].title), "Song %d", FIRST + i + 1);
        snprintf(st->queue_items[i].path, sizeof(st->queue_items[i].path), "/music/%d.flac", FIRST + i + 1);
    }

    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->layout.show_artist_sidebar = true;
    ui->layout.show_right_queue = true;
    CHECK(mzt_ui_build_frame(ui, 1280, 700, st, renderer, &frame));
    CHECK(drew(ID_AS_ROW_BASE, ID_AS_ROW_BASE + ARTISTS, "7"));
    CHECK(drew(ID_AS_ROW_BASE, ID_AS_ROW_BASE + ARTISTS, "1000"));
    CHECK(drew(ID_AS_ROW_BASE, ID_AS_ROW_BASE + ARTISTS, "23456"));
    mzt_ui_post_draw_scrub(ui);

    st->initial_queue_done = true;
    ui->rs_queue_total = st->queue_total;
    ui->rs_queue_scroll_y = (double)mzt_rs_queue_row_height(ui) * (FIRST + 10);
    CHECK(mzt_ui_build_frame(ui, 1280, 700, st, renderer, &frame));
    CHECK(drew(ID_RS_QUEUE_ROW_BASE, ID_RS_QUEUE_ROW_BASE + 100, "12352"));

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber wide counts passed");
    return 0;
}
