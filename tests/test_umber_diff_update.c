#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "diff-update:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *st;

static void show(void) {
    ui->active_modal = MZT_MODAL_QUEUE_DIFF;
    ui->diff_modal_open = true;
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 800, st, renderer, &frame));
    mzt_ui_post_draw_scrub(ui);
}

static void click_update(void) {
    const mzt_popup_rect *r = &ui->popup_diff_btn_update_rect;
    SDL_Event ev = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN};
    ev.button.button = SDL_BUTTON_LEFT;
    ev.button.clicks = 1;
    ev.button.x = r->x + r->w * 0.5f;
    ev.button.y = r->y + r->h * 0.5f;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
    ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

/* Update Playlist from Queue takes a click only when the review has a change to apply. */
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
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->diff_loaded = true;
    strcpy(st->diff_playlist_name, "Invented playlist");
    strcpy(st->diff_token, "token");
    st->diff_entries = calloc(2U, sizeof(*st->diff_entries));
    CHECK(st->diff_entries);
    st->diff_entry_cap = st->diff_entry_count = 2U;
    for (size_t i = 0U; i < 2U; ++i) {
        strcpy(st->diff_entries[i].kind, "keep");
        strcpy(st->diff_entries[i].title, "Glass Harbour");
        st->diff_entries[i].old_index = st->diff_entries[i].new_index = (int)i;
    }

    /* Only songs that stay as they are: a temporary song is left out of the review. */
    show();
    CHECK(!ui->popup_diff_btn_update_rect.visible);
    CHECK(ui->popup_diff_btn_reset_rect.visible);
    click_update();
    CHECK(ui->active_modal == MZT_MODAL_QUEUE_DIFF && ui->diff_modal_open);

    strcpy(st->diff_entries[1].kind, "removed");
    st->diff_entries[1].hunk_id = 1;
    st->diff_entries[1].selectable = true;
    show();
    CHECK(ui->popup_diff_btn_update_rect.visible);
    click_update();
    CHECK(ui->active_modal == MZT_MODAL_NONE && !ui->diff_modal_open);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber diff update passed");
    return 0;
}
