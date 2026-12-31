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
            fprintf(stderr, "test_umber_excluded_folders line %d: %s\n", __LINE__, #expr); \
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

static size_t sent_folders(fixture *fx, const char *first) {
    mzt_json *sent = last_request(fx, "library-scan-config");
    if (sent == NULL) return 0U;
    const mzt_json *list = mzt_json_get(mzt_json_get(sent, "args"), "excluded_directories");
    const size_t count = mzt_json_len(list);
    CHECK(count == 0U || strcmp(mzt_json_str(mzt_json_at(list, 0U), ""), first) == 0);
    mzt_json_free(sent);
    return count;
}

static void add_folder(fixture *fx, const char *name) {
    CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[1], name));
    draw(fx);
    press(fx, MZT_DHIT_BTN, "Add");
}

static void test_waits_for_the_saved_list(fixture *fx) {
    const mzt_ipc_state *st = mzt_ipc_get_state(fx->ipc);
    mzt_dialogs_open(fx->ui, MZT_DLG_SOURCE_DIRS, fx->ipc, NULL);
    draw(fx);
    for (int i = 0; i < fx->ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *hit = &fx->ui->dlg.hits[i];
        if (hit->kind != MZT_DHIT_TAB || hit->index != 1) continue;
        CHECK(mzt_dialogs_handle_pointer_down(fx->ui, hit->rect.x + 10.0f, hit->rect.y + 10.0f, fx->ipc, NULL));
        break;
    }
    draw(fx);
    CHECK(fx->ui->dlg.src_tab == 1);
    mzt_json *loading = last_request(fx, "library-scan-config");
    CHECK(loading != NULL && !st->scan_excluded_dirs_loaded);

    /* The defaults shown while the saved list is loading are never sent back. */
    add_folder(fx, "drafts");
    CHECK(sent_folders(fx, "") == 0U && fx->ui->dlg.notice_is_error);
    CHECK(strcmp(p6_text_input_text(&fx->ui->dlg.inputs[1]), "drafts") == 0);
    reply(fx, loading, "\"excluded_directories\":[\"one\",\"two\",\"three\"]");
    draw(fx);
    CHECK(st->scan_excluded_dir_count == 3U);

    /* A second removal waits for the first one, so it cannot bring "one" back. */
    press(fx, MZT_DHIT_BTN, "Remove");
    mzt_json *removal = last_request(fx, "library-scan-config");
    CHECK(removal != NULL);
    CHECK(mzt_json_len(mzt_json_get(mzt_json_get(removal, "args"), "excluded_directories")) == 2U);
    press(fx, MZT_DHIT_BTN, "Remove");
    CHECK(sent_folders(fx, "") == 0U);
    reply(fx, removal, "\"excluded_directories\":[\"two\",\"three\"]");
    draw(fx);
    press(fx, MZT_DHIT_BTN, "Remove");
    CHECK(sent_folders(fx, "three") == 1U);

    /* The longest pattern that the player accepts goes back whole. */
    char longest[257], body[400];
    memset(longest, 'x', 256U);
    longest[256] = '\0';
    snprintf(body, sizeof(body), "\"excluded_directories\":[\"%s\",\"two\"]", longest);
    CHECK(mzt_ipc_workflow_request(fx->ipc, MZT_WORKFLOW_SCAN_CONFIG, "library-scan-config", "{}"));
    reply(fx, last_request(fx, "library-scan-config"), body);
    draw(fx);
    CHECK(st->scan_excluded_dir_count == 2U && strcmp(st->scan_excluded_dirs[0], longest) == 0);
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

    test_waits_for_the_saved_list(&fx);

    mzt_ipc_destroy(fx.ipc);
    close(fx.peer);
    mzt_ui_destroy(fx.ui);
    mzt_renderer_destroy(fx.renderer);
    puts("test_umber_excluded_folders: PASS");
    return 0;
}
