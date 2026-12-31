#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "player-subtitle:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static bool reads(mzt_ui *ui, const mzt_ipc_state *st, mzt_renderer *renderer, const char *want) {
    static umber_frame frame;
    char got[256] = "";
    CHECK(mzt_ui_build_frame(ui, 1280, 700, st, renderer, &frame));
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind == UMBER_TEXT && c->element == ID_PB_SUBTITLE) {
            snprintf(got, sizeof(got), "%.*s", (int)c->length, c->text);
        }
    }
    mzt_ui_post_draw_scrub(ui);
    if (strcmp(got, want) != 0) fprintf(stderr, "drew \"%s\", not \"%s\"\n", got, want);
    return strcmp(got, want) == 0;
}

int main(void) {
    mzt_paths paths;
    char why[256] = "";
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 700, true, false, NULL, &paths, 0,
                                                 why, sizeof(why));
    CHECK(renderer);
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    mzt_ipc_state *st = calloc(1, sizeof(*st));
    CHECK(ui && st);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->current_index = 0;
    strcpy(st->current_path, "/music/a.flac");
    strcpy(st->current_title, "Song");

    strcpy(st->current_artist, "Artist");
    strcpy(st->current_album, "Album");
    CHECK(reads(ui, st, renderer, "Artist - Album"));
    strcpy(st->current_date, "2019");
    CHECK(reads(ui, st, renderer, "Artist - Album (2019)"));
    st->current_album[0] = '\0';
    CHECK(reads(ui, st, renderer, "Artist (2019)"));
    st->current_artist[0] = '\0';
    strcpy(st->current_album, "Album");
    CHECK(reads(ui, st, renderer, "Album (2019)"));

    mzt_ui_destroy(ui);
    free(st);
    mzt_renderer_destroy(renderer);
    puts("Umber player subtitle passed");
    return 0;
}
