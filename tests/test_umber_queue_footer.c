#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "queue-footer:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

enum { SONGS = 3 };

static bool drew(mzt_ui *ui, const mzt_ipc_state *st, mzt_renderer *renderer, uint32_t element, const char *want) {
    static umber_frame frame;
    char got[256] = "";
    CHECK(mzt_ui_build_frame(ui, 1280, 700, st, renderer, &frame));
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind == UMBER_TEXT && c->element == element) snprintf(got, sizeof(got), "%.*s", (int)c->length, c->text);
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
    mzt_ipc *ipc = mzt_ipc_create();
    CHECK(ui && ipc);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->initial_queue_done = true;
    free(st->queue_items);
    st->queue_items = calloc(SONGS, sizeof(*st->queue_items));
    CHECK(st->queue_items);
    st->queue_count = st->queue_cap = st->queue_total = SONGS;
    for (int i = 0; i < SONGS; ++i) {
        st->queue_items[i].index = i;
        snprintf(st->queue_items[i].title, sizeof(st->queue_items[i].title), "Song %d", i + 1);
        snprintf(st->queue_items[i].path, sizeof(st->queue_items[i].path), "/music/%d.flac", i + 1);
    }

    /* The source of the recommended songs changes. */
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    st->queue_can_generate = true;
    strcpy(st->queue_autoplay_label, "Mix");
    CHECK(drew(ui, st, renderer, ID_BTN_LOAD_MORE, "Add Mix"));
    CHECK(drew(ui, st, renderer, ID_BTN_LOAD_MORE, "Add Mix"));
    strcpy(st->queue_autoplay_label, "Invented Service Discovery Mix");
    CHECK(drew(ui, st, renderer, ID_BTN_LOAD_MORE, "Add Invented Service Discovery Mix"));

    /* The reason that there are none changes, beside a button that changes too. */
    st->queue_can_generate = false;
    st->queue_autoplay = true;
    strcpy(st->queue_autoplay_preference, "invented");
    strcpy(st->queue_autoplay_reason, "Signed out.");
    CHECK(drew(ui, st, renderer, ID_QUEUE_AUTOPLAY_REASON, "Signed out."));
    CHECK(drew(ui, st, renderer, ID_QUEUE_AUTOPLAY_ACTION, "Use Automatic"));
    strcpy(st->queue_autoplay_reason, "The invented service has no more songs like this one.");
    CHECK(drew(ui, st, renderer, ID_QUEUE_AUTOPLAY_REASON, "The invented service has no more songs like this one."));
    strcpy(st->queue_autoplay_preference, "auto");
    CHECK(drew(ui, st, renderer, ID_QUEUE_AUTOPLAY_ACTION, "Autoplay source..."));

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber queue footer passed");
    return 0;
}
