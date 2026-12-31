#include "json.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr)                                                                \
    do {                                                                           \
        if (!(expr)) {                                                             \
            fprintf(stderr, "test_umber_mpd_source line %d: %s\n", __LINE__, #expr); \
            exit(1);                                                               \
        }                                                                          \
    } while (0)

typedef struct fixture {
    mzt_renderer *renderer;
    mzt_ui *ui;
    mzt_ipc *ipc;
    int peer;
} fixture;

static void draw(fixture *fx) {
    umber_frame frame = {0};
    (void)mzt_dialogs_tick(fx->ui, 0.0);
    CHECK(mzt_ui_build_frame(fx->ui, 1280, 720, mzt_ipc_get_state(fx->ipc), fx->renderer, &frame));
    mzt_ui_post_draw_scrub(fx->ui);
}

/* Read every request sent so far and return the last one for a command. */
static mzt_json *last_request(fixture *fx, const char *command) {
    static char wire[1 << 18];
    size_t used = 0U;
    ssize_t got;
    (void)mzt_ipc_poll(fx->ipc, 0);
    while ((got = recv(fx->peer, wire + used, sizeof(wire) - used - 1U, MSG_DONTWAIT)) > 0) used += (size_t)got;
    wire[used] = '\0';
    mzt_json *found = NULL;
    for (char *line = strtok(wire, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        mzt_json *request = mzt_json_parse(line, strlen(line));
        CHECK(request != NULL);
        if (strcmp(mzt_json_str(mzt_json_get(request, "command"), ""), command) == 0) {
            mzt_json_free(found);
            found = request;
        } else {
            mzt_json_free(request);
        }
    }
    return found;
}

static void reply(fixture *fx, mzt_json *request, const char *body) {
    CHECK(request != NULL);
    CHECK(dprintf(fx->peer, "{\"ok\":true,\"request_id\":%llu,%s}\n",
                  (unsigned long long)mzt_json_u64(mzt_json_get(request, "request_id"), 0U), body) > 0);
    mzt_json_free(request);
    (void)mzt_ipc_poll(fx->ipc, 0);
}

static const mzt_dlg_hit *control(const fixture *fx, mzt_dlg_hit_kind kind, const char *label) {
    const mzt_dialog_state *d = &fx->ui->dlg;
    for (int i = 0; i < d->hit_count; ++i) {
        if (d->hits[i].kind == kind && strcmp(d->hits[i].label, label) == 0) return &d->hits[i];
    }
    return NULL;
}

static void press(fixture *fx, mzt_dlg_hit_kind kind, const char *label) {
    const mzt_dlg_hit *hit = control(fx, kind, label);
    CHECK(hit != NULL);
    CHECK(mzt_dialogs_handle_pointer_down(fx->ui, hit->rect.x + hit->rect.width * 0.5f,
                                          hit->rect.y + hit->rect.height * 0.5f, fx->ipc, NULL));
    draw(fx);
}

static const char *field(const fixture *fx, int slot) {
    return p6_text_input_text(&fx->ui->dlg.inputs[slot]);
}

static void test_typed_values_stay(fixture *fx) {
    mzt_dialogs_open(fx->ui, MZT_DLG_MPD_CONFIG, fx->ipc, NULL);
    reply(fx, last_request(fx, "library-mpd"),
          "\"host\":\"old.example\",\"port\":6600,\"music_directory\":\"/music\",\"password_set\":false");
    draw(fx);
    CHECK(strcmp(field(fx, 0), "old.example") == 0);
    CHECK(strcmp(field(fx, 1), "6600") == 0);
    CHECK(strcmp(field(fx, 2), "/music") == 0);

    CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[0], "new.example"));
    CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[2], "/srv/music"));
    draw(fx);
    draw(fx);
    CHECK(strcmp(field(fx, 0), "new.example") == 0);
    CHECK(strcmp(field(fx, 2), "/srv/music") == 0);

    press(fx, MZT_DHIT_BTN, "Save");
    mzt_json *sent = last_request(fx, "library-mpd");
    const mzt_json *args = mzt_json_get(sent, "args");
    CHECK(strcmp(mzt_json_str(mzt_json_get(args, "action"), ""), "settings") == 0);
    CHECK(strcmp(mzt_json_str(mzt_json_get(args, "host"), ""), "new.example") == 0);
    CHECK(strcmp(mzt_json_str(mzt_json_get(args, "music_directory"), ""), "/srv/music") == 0);
    mzt_json_free(sent);
    mzt_dialogs_close(fx->ui, NULL);

    /* Opening the dialog again shows the saved source, not the last draft. */
    mzt_dialogs_open(fx->ui, MZT_DLG_MPD_CONFIG, fx->ipc, NULL);
    reply(fx, last_request(fx, "library-mpd"),
          "\"host\":\"saved.example\",\"port\":6601,\"music_directory\":\"/music\",\"password_set\":false");
    draw(fx);
    CHECK(strcmp(field(fx, 0), "saved.example") == 0);
    CHECK(strcmp(field(fx, 1), "6601") == 0);
    mzt_dialogs_close(fx->ui, NULL);
}

int main(void) {
    mzt_paths paths = {0};
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    fixture fx = {0};
    fx.renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(fx.renderer != NULL);
    fx.ui = mzt_ui_create(mzt_renderer_measure_core(fx.renderer));
    fx.ipc = mzt_ipc_create();
    CHECK(fx.ui != NULL && fx.ipc != NULL);
    mzt_ui_set_paths(fx.ui, &paths);
    mzt_ui_attach_renderer(fx.ui, fx.renderer);
    mzt_ui_apply_preset(fx.ui, MZT_PRESET_CLASSIC, true);

    int pair[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(mzt_ipc_attach_socket(fx.ipc, pair[0]));
    fx.peer = pair[1];
    reply(&fx, last_request(&fx, "hello"), "\"protocol_version\":2,\"multiplexed_requests\":true");
    CHECK(mzt_ipc_get_state(fx.ipc)->conn == MZT_CONN_CONNECTED);

    test_typed_values_stay(&fx);

    mzt_ipc_destroy(fx.ipc);
    close(fx.peer);
    mzt_ui_destroy(fx.ui);
    mzt_renderer_destroy(fx.renderer);
    puts("test_umber_mpd_source: PASS");
    return 0;
}
