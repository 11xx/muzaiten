#include "ui_internal.h"

#include "p6/p6_utf8.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "extension-bio:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

/* Draws the page and returns how often the description shows, with every letter whole. */
static int described(mzt_ui *ui, const mzt_ipc_state *st, mzt_renderer *renderer, const char *start) {
    static umber_frame frame;
    int found = 0;
    CHECK(mzt_ui_build_frame(ui, 1900, 900, st, renderer, &frame));
    for (uint32_t i = 0; i < frame.count; ++i) {
        const umber_command *c = &frame.commands[i];
        if (c->kind != UMBER_TEXT || c->length < strlen(start) || memcmp(c->text, start, strlen(start)) != 0) continue;
        ++found;
        for (size_t at = 0; at < c->length;) {
            uint32_t letter = 0;
            if (!p6_utf8_decode_next(c->text, c->length, at, &letter, &at)) {
                fprintf(stderr, "half a letter at byte %zu of %u\n", at, c->length);
                CHECK(false);
            }
        }
    }
    mzt_ui_post_draw_scrub(ui);
    return found;
}

int main(void) {
    mzt_paths paths;
    char why[256] = "";
    CHECK(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    mzt_renderer *renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1900, 900, true, false, NULL, &paths, 0,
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
    char granted[1][64] = {"catalogue"};
    mzt_ext_info extension = {.id = "ext.invented", .name = "Invented Catalogue", .state = "ready", .enabled = true,
                              .connected = true, .has_catalogue = true, .granted = granted, .granted_count = 1};
    st->extensions = &extension;
    st->extension_count = 1;
    strcpy(st->ext_active_id, "ext.invented");
    st->ext_route_open = st->ext_in_detail = true;
    strcpy(st->ext_detail_title, "Invented Artist");
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);

    /* Two bytes for each letter, so byte 237 is inside one. */
    for (int i = 0; i < 200; ++i) strcat(st->ext_detail_bio, "\u0436");
    CHECK(described(ui, st, renderer, "\u0436\u0436\u0436") > 0);
    strcpy(st->ext_detail_bio, "Short text");
    CHECK(described(ui, st, renderer, "Short text") > 0);

    st->extensions = NULL;
    st->extension_count = 0;
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber extension bio passed");
    return 0;
}
