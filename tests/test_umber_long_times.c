#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "long-times:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *st;

/* Plays a song of that length and requires both times in full. */
static void shows(double length) {
    char want[2][32];
    st->duration_sec = length;
    st->elapsed_sec = length - 4.0;
    mzt_format_duration(st->elapsed_sec, want[0]);
    mzt_format_duration(st->duration_sec, want[1]);
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
    unsigned seen = 0;
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind != UMBER_TEXT || (c->element != ID_TIME_ELAPSED && c->element != ID_TIME_TOTAL)) continue;
        const char *text = want[c->element == ID_TIME_TOTAL];
        if (c->length != strlen(text) || memcmp(c->text, text, c->length) != 0) {
            fprintf(stderr, "drew \"%.*s\" for %s\n", (int)c->length, c->text, text);
            exit(1);
        }
        ++seen;
    }
    CHECK(seen == 2);
    mzt_ui_post_draw_scrub(ui);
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
    st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    strcpy(st->current_title, "Invented mix");
    strcpy(st->current_path, "/music/mix.flac");
    st->queue_total = 1;

    /* Queue and Library keep a layout between frames, History does not. */
    const mzt_view views[] = {MZT_VIEW_QUEUE, MZT_VIEW_LIBRARY, MZT_VIEW_HISTORY};
    for (size_t v = 0; v < sizeof(views) / sizeof(views[0]); ++v) {
        mzt_ui_set_view(ui, views[v]);
        const double lengths[] = {215, 3599, 3603, 7384, 215, 36005, 360010};
        for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
            shows(lengths[i]);
            shows(lengths[i]);
        }
    }

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber long times passed");
    return 0;
}
