#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "offline library:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static void rebuild(mzt_catalog *cat, const mzt_ipc_state *state) {
    cat_rebuild_ex(cat, state, "album_artist", "", "", "", "", "");
}

int main(void) {
    mzt_track queued = {.duration_sec = 200, .effective_rating = -1};
    snprintf(queued.title, sizeof(queued.title), "Umi");
    snprintf(queued.artist, sizeof(queued.artist), "Aoi");
    snprintf(queued.album, sizeof(queued.album), "Nami");
    snprintf(queued.path, sizeof(queued.path), "/music/umi.opus");
    mzt_track owned = queued;
    snprintf(owned.title, sizeof(owned.title), "Sora");
    snprintf(owned.path, sizeof(owned.path), "/music/sora.opus");

    mzt_ipc_state *state = calloc(1, sizeof(*state));
    CHECK(state);
    state->protocol_version = 2;
    state->queue_items = &queued;
    state->queue_count = 1;
    state->lib_tracks = &owned;
    state->lib_track_count = 1;
    mzt_catalog cat = {0};

    static const mzt_conn_state states[] = {
        MZT_CONN_CONNECTED, MZT_CONN_CONNECTING, MZT_CONN_DISCONNECTED, MZT_CONN_ERROR,
    };
    for (size_t i = 0; i < sizeof(states) / sizeof(*states); ++i) {
        state->conn = states[i];
        state->lib_track_count = 1;
        rebuild(&cat, state);
        /* The library as last read, with nothing made up. */
        CHECK(cat.track_count == 1 && !strcmp(cat.tracks[0].title, "Sora"));
        CHECK(!*cat.tracks[0].year && !*cat.tracks[0].genre && cat.tracks[0].rating < 0);
        /* Before the first answer it is empty. The queue is not the library. */
        state->lib_track_count = 0;
        rebuild(&cat, state);
        CHECK(cat.track_count == 0 && cat.album_count == 0 && cat.facet_count == 0);
    }
    mzt_catalog_free(&cat);
    free(state);
    return 0;
}
