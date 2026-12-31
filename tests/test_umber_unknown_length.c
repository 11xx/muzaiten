#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "unknown-length:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *st;

/* An empty text stands for a label that draws nothing. */
static void shows(const char *elapsed, const char *total) {
    char drawn[2][64] = {"", ""};
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind != UMBER_TEXT || (c->element != ID_TIME_ELAPSED && c->element != ID_TIME_TOTAL)) continue;
        snprintf(drawn[c->element == ID_TIME_TOTAL], sizeof(drawn[0]), "%.*s", (int)c->length, c->text);
    }
    mzt_ui_post_draw_scrub(ui);
    if (strcmp(drawn[0], elapsed) != 0 || strcmp(drawn[1], total) != 0) {
        fprintf(stderr, "drew \"%s\" and \"%s\", expected \"%s\" and \"%s\"\n", drawn[0], drawn[1], elapsed, total);
        exit(1);
    }
}

int main(void) {
    mzt_paths paths;
    char why[256] = "";
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    CHECK(ui && ipc);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);

    shows("0:00", "0:00"); /* no player */
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    shows("0:00", "0:00"); /* nothing playing */

    strcpy(st->current_title, "Invented stream");
    strcpy(st->current_path, "/music/stream.flac");
    st->queue_total = 1;
    st->is_playing = true;
    st->elapsed_sec = 12;
    shows("0:12", "");
    st->elapsed_sec = 900;
    shows("15:00", "");
    st->duration_sec = 1000;
    shows("15:00", "16:40");
    st->elapsed_sec = 1200;
    shows("16:40", "16:40");
    st->is_playing = false; /* stopped, with the song still in place */
    st->elapsed_sec = 0;
    shows("0:00", "16:40");

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber unknown length passed");
    return 0;
}
