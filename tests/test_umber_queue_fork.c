#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "queue-fork:%d: %s\n", __LINE__, #e); exit(1); } } while (0)

static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc *ipc;
static mzt_ipc_state *st;

static bool overlap(const mzt_popup_rect *a, const mzt_popup_rect *b) {
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

static void click(const mzt_popup_rect *r) {
    SDL_Event ev = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN};
    ev.button.button = SDL_BUTTON_LEFT;
    ev.button.clicks = 1;
    ev.button.x = r->x + r->w * 0.5f;
    ev.button.y = r->y + r->h * 0.5f;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
    ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

/* The button is drawn, stays clear of its neighbours and asks for a name. */
static void forks(int width, int height) {
    ui->active_modal = MZT_MODAL_QUEUE_DIFF;
    ui->diff_modal_open = true;
    umber_frame frame;
    CHECK(mzt_ui_build_frame(ui, width, height, st, renderer, &frame));
    const mzt_popup_rect fork = ui->popup_diff_fork_rect;
    CHECK(fork.visible);
    CHECK(!overlap(&fork, &ui->popup_modal_close_rect));
    CHECK(!overlap(&fork, &ui->popup_diff_btn_update_rect));
    CHECK(!overlap(&fork, &ui->popup_diff_btn_reset_rect));
    CHECK(!overlap(&fork, &ui->popup_diff_list_rect));
    mzt_ui_post_draw_scrub(ui);
    click(&fork);
    CHECK(ui->active_modal == MZT_MODAL_TEXT_PROMPT && ui->prompt_action == MZT_PROMPT_FORK_QUEUE);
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
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->diff_loaded = true;
    strcpy(st->diff_playlist_name, "Invented playlist");
    strcpy(st->diff_token, "token");

    forks(1280, 800);
    forks(600, 500);

    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    puts("Umber queue fork passed");
    return 0;
}
