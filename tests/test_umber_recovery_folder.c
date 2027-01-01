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
            fprintf(stderr, "test_umber_recovery_folder line %d: %s\n", __LINE__, #expr); \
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

static const char *folder(const fixture *fx) {
    return p6_text_input_text(&fx->ui->dlg.inputs[0]);
}

static void test_folder_can_be_emptied(fixture *fx) {
    mzt_dialogs_open(fx->ui, MZT_DLG_CHECKPOINT_RESTORE, fx->ipc, NULL);
    draw(fx);
    CHECK(folder(fx)[0] == '\0');
    reply(fx, last_request(fx, "checkpoints-list"), "\"recovery_folder\":\"/old/recovery\",\"checkpoints\":[]");
    draw(fx);
    CHECK(strcmp(folder(fx), "/old/recovery") == 0);

    const gishur_box field = fx->ui->dlg.input_boxes[0];
    CHECK(mzt_dialogs_handle_pointer_down(fx->ui, field.x + 40.0f, field.y + field.height * 0.5f, fx->ipc, NULL));
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_A, SDL_KMOD_CTRL, fx->ipc, NULL));
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_BACKSPACE, SDL_KMOD_NONE, fx->ipc, NULL));
    draw(fx);
    CHECK(folder(fx)[0] == '\0');

    CHECK(mzt_dialogs_handle_text_input(fx->ui, "/new/recovery", 13U));
    draw(fx);
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_RETURN, SDL_KMOD_NONE, fx->ipc, NULL));
    mzt_json *sent = last_request(fx, "recovery-folder-set");
    CHECK(strcmp(mzt_json_str(mzt_json_get(mzt_json_get(sent, "args"), "path"), ""), "/new/recovery") == 0);
    mzt_json_free(sent);
    mzt_dialogs_close(fx->ui, NULL);
}

/* A reply that arrives late never replaces what was typed in the meantime. */
static void test_late_folder_keeps_draft(fixture *fx) {
    mzt_dialogs_open(fx->ui, MZT_DLG_CHECKPOINT_RESTORE, fx->ipc, NULL);
    CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[0], "/draft"));
    reply(fx, last_request(fx, "checkpoints-list"), "\"recovery_folder\":\"/new/recovery\",\"checkpoints\":[]");
    draw(fx);
    CHECK(strcmp(folder(fx), "/draft") == 0);
    CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[0], ""));
    draw(fx);
    CHECK(folder(fx)[0] == '\0');
    mzt_dialogs_close(fx->ui, NULL);
}

/* A library without automatic copies says so instead of only keeping the folder. */
static void test_library_without_copies(fixture *fx) {
    mzt_dialogs_open(fx->ui, MZT_DLG_CHECKPOINT_RESTORE, fx->ipc, NULL);
    reply(fx, last_request(fx, "checkpoints-list"),
          "\"recovery_folder\":\"/new/recovery\",\"checkpoints\":[],"
          "\"recovery_status\":{\"no_copies\":true,\"error\":\"Back up your data folder.\"}");
    draw(fx);
    const mzt_recovery_status *status = &mzt_ipc_get_state(fx->ipc)->recovery_status;
    CHECK(status->known && status->no_copies && !status->current);
    CHECK(strcmp(status->error, "Back up your data folder.") == 0);
    mzt_dialogs_close(fx->ui, NULL);
}

#define STATUS(FOLDER, FLAGS) "\"recovery_status\":{\"folder\":\"" FOLDER "\"," FLAGS "}"
#define POINT(ID) "\"checkpoints\":[{\"id\":\"" ID "\",\"path\":\"/drive\",\"kind\":\"retained\"}]"

/* Status, path and points on the page belong to one folder, also when another window chooses. */
static void test_page_shows_one_folder(fixture *fx) {
    const mzt_ipc_state *st = mzt_ipc_get_state(fx->ipc);
    mzt_dialogs_open(fx->ui, MZT_DLG_CHECKPOINT_RESTORE, fx->ipc, NULL);
    reply(fx, last_request(fx, "checkpoints-list"),
          "\"recovery_folder\":\"/a\"," STATUS("/a", "\"newer\":true") "," POINT("point-a"));
    CHECK(st->checkpoint_count == 1U && strcmp(st->recovery_folder, "/a") == 0);
    CHECK(mzt_ipc_checkpoints_list(fx->ipc));
    mzt_json *late = last_request(fx, "checkpoints-list");

    CHECK(dprintf(fx->peer, "{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"recovery_folder\"],%s}\n",
                  STATUS("/b", "\"current\":true")) > 0);
    mzt_json *asked = last_request(fx, "checkpoints-list");
    CHECK(asked != NULL);
    CHECK(strcmp(st->recovery_folder, "/b") == 0 && st->recovery_status.current);
    CHECK(st->checkpoint_count == 0U && !st->checkpoints_loaded);

    /* The search of the former folder ends after the change. */
    reply(fx, late, "\"recovery_folder\":\"/a\"," STATUS("/b", "\"current\":true") "," POINT("point-a"));
    CHECK(strcmp(st->recovery_folder, "/b") == 0 && st->checkpoint_count == 0U && !st->checkpoints_loaded);
    CHECK(last_request(fx, "checkpoints-list") == NULL);
    draw(fx);
    reply(fx, asked, "\"recovery_folder\":\"/b\"," STATUS("/b", "\"current\":true") "," POINT("point-b"));
    CHECK(st->checkpoints_loaded && st->checkpoint_count == 1U && strcmp(st->checkpoints[0].id, "point-b") == 0);
    CHECK(strcmp(st->recovery_folder, "/b") == 0 && st->recovery_status.current);

    /* The reply can be the first to tell of the change. */
    CHECK(mzt_ipc_checkpoints_list(fx->ipc));
    reply(fx, last_request(fx, "checkpoints-list"),
          "\"recovery_folder\":\"/b\"," STATUS("/c", "\"busy\":true") "," POINT("point-b"));
    CHECK(strcmp(st->recovery_folder, "/c") == 0 && st->checkpoint_count == 0U);
    reply(fx, last_request(fx, "checkpoints-list"), "\"recovery_folder\":\"/c\"," STATUS("/c", "\"busy\":true") ",\"checkpoints\":[]");
    CHECK(st->checkpoints_loaded && st->checkpoint_count == 0U);
    mzt_dialogs_close(fx->ui, NULL);
}

static bool shows(fixture *fx, const char *text) {
    umber_frame frame = {0};
    CHECK(mzt_ui_build_frame(fx->ui, 1280, 720, mzt_ipc_get_state(fx->ipc), fx->renderer, &frame));
    bool found = false;
    const size_t length = strlen(text);
    for (uint32_t i = 0U; i < frame.count && !found; ++i) {
        const umber_command *cmd = &frame.commands[i];
        for (size_t at = 0U; cmd->kind == UMBER_TEXT && cmd->text != NULL && at + length <= cmd->length && !found; ++at)
            found = memcmp(cmd->text + at, text, length) == 0;
    }
    mzt_ui_post_draw_scrub(fx->ui);
    return found;
}

static void event(fixture *fx, const char *status) {
    CHECK(dprintf(fx->peer, "{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"recovery_folder\"],%s}\n", status) > 0);
    (void)mzt_ipc_poll(fx->ipc, 0);
}

#define LAST(ID) "\"current\":true,\"last\":{\"generation\":\"" ID "\"}"
#define COPY(ID, KIND) "{\"id\":\"" ID "\",\"generation\":\"" ID "\",\"path\":\"/a\",\"kind\":\"" KIND "\",\"label\":\"" ID " " KIND "\"}"

static mzt_json *asked_again(fixture *fx) {
    mzt_ui_sync_live_ipc(fx->ui, fx->ipc, mzt_now_ms());
    return last_request(fx, "checkpoints-list");
}

/* The open page lists a copy that ends, once, and keeps the choice of a point. */
static void test_finished_copy_is_listed(fixture *fx) {
    const mzt_ipc_state *st = mzt_ipc_get_state(fx->ipc);
    mzt_dialogs_open(fx->ui, MZT_DLG_CHECKPOINT_RESTORE, fx->ipc, NULL);
    reply(fx, last_request(fx, "checkpoints-list"),
          "\"recovery_folder\":\"/a\"," STATUS("/a", "\"busy\":true") ",\"checkpoints\":[]");
    CHECK(asked_again(fx) == NULL);

    event(fx, STATUS("/a", LAST("first")));
    reply(fx, asked_again(fx), "\"recovery_folder\":\"/a\"," STATUS("/a", LAST("first")) ",\"checkpoints\":["
          COPY("first", "current") "," COPY("other", "retained") "]");
    CHECK(shows(fx, "first current"));
    event(fx, STATUS("/a", LAST("first")));
    CHECK(asked_again(fx) == NULL);

    fx->ui->dlg.ckpt_selected_idx = 1;
    CHECK(shows(fx, "other retained"));
    event(fx, STATUS("/a", LAST("second")));
    reply(fx, asked_again(fx), "\"recovery_folder\":\"/a\"," STATUS("/a", LAST("second")) ",\"checkpoints\":["
          COPY("second", "current") "," COPY("first", "prefix") "," COPY("other", "retained") "]");
    CHECK(shows(fx, "other retained") && fx->ui->dlg.ckpt_selected_idx == 2);

    /* The chosen point is gone, and the last copy is not among the points that verify. */
    event(fx, STATUS("/a", LAST("third")));
    reply(fx, asked_again(fx), "\"recovery_folder\":\"/a\"," STATUS("/a", LAST("third")) ",\"checkpoints\":["
          COPY("first", "prefix") "]");
    CHECK(shows(fx, "first prefix") && fx->ui->dlg.ckpt_selected_idx == 0);
    CHECK(asked_again(fx) == NULL && st->checkpoint_count == 1U);

    mzt_dialogs_close(fx->ui, NULL);
    event(fx, STATUS("/a", LAST("fourth")));
    CHECK(asked_again(fx) == NULL);
}

/* Another window chooses a folder. The status names the folder that it is about,
 * and the field follows until something was typed into it. */
static void test_status_names_its_folder(fixture *fx) {
    const mzt_ipc_state *st = mzt_ipc_get_state(fx->ipc);
    mzt_dialogs_open(fx->ui, MZT_DLG_CHECKPOINT_RESTORE, fx->ipc, NULL);
    reply(fx, last_request(fx, "checkpoints-list"), "\"recovery_folder\":\"\",\"checkpoints\":[]");
    draw(fx);
    event(fx, STATUS("/drive-a", "\"current\":true"));
    CHECK(strcmp(st->recovery_folder, "/drive-a") == 0);
    reply(fx, last_request(fx, "checkpoints-list"),
          "\"recovery_folder\":\"/drive-a\"," STATUS("/drive-a", "\"current\":true") ",\"checkpoints\":[]");
    CHECK(shows(fx, "Folder: /drive-a"));
    CHECK(strcmp(folder(fx), "/drive-a") == 0);

    event(fx, STATUS("/drive-b", "\"current\":true"));
    CHECK(shows(fx, "Current work protected") && shows(fx, "Folder: /drive-b"));
    CHECK(strcmp(folder(fx), "/drive-b") == 0);

    CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[0], "/draft"));
    event(fx, STATUS("/drive-c", "\"current\":true,\"newer\":true"));
    CHECK(shows(fx, "Folder: /drive-c") && shows(fx, "Newer work is unprotected"));
    CHECK(strcmp(folder(fx), "/draft") == 0);
    mzt_dialogs_close(fx->ui, NULL);
}

/* Types a folder and saves it from the page. */
static void save(fixture *fx, const char *typed) {
    const gishur_box field = fx->ui->dlg.input_boxes[0];
    CHECK(mzt_dialogs_handle_pointer_down(fx->ui, field.x + 40.0f, field.y + field.height * 0.5f, fx->ipc, NULL));
    CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[0], typed));
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_RETURN, SDL_KMOD_NONE, fx->ipc, NULL));
    draw(fx);
    CHECK(strcmp(folder(fx), typed) == 0);
}

/* After a save the field shows the archive, so that saving it again means the same one,
 * however the folder around it was written. */
static void test_saved_folder_is_shown(fixture *fx) {
    mzt_dialogs_open(fx->ui, MZT_DLG_CHECKPOINT_RESTORE, fx->ipc, NULL);
    reply(fx, last_request(fx, "checkpoints-list"), "\"recovery_folder\":\"/drive/Muzaiten Recovery\",\"checkpoints\":[]");
    draw(fx);
    static const char *const spellings[] = {"/drive/", "/drive/.", "/alias"};
    for (size_t i = 0U; i < sizeof(spellings) / sizeof(spellings[0]); ++i) {
        save(fx, spellings[i]);
        reply(fx, last_request(fx, "recovery-folder-set"), "\"recovery_folder\":\"/drive/Muzaiten Recovery\",\"checkpoints\":[]");
        draw(fx);
        CHECK(strcmp(folder(fx), "/drive/Muzaiten Recovery") == 0);
    }

    save(fx, "/drive/");
    CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[0], "/draft"));
    reply(fx, last_request(fx, "recovery-folder-set"), "\"recovery_folder\":\"/drive/Muzaiten Recovery\",\"checkpoints\":[]");
    draw(fx);
    CHECK(strcmp(folder(fx), "/draft") == 0);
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

    test_folder_can_be_emptied(&fx);
    test_late_folder_keeps_draft(&fx);
    test_library_without_copies(&fx);
    test_page_shows_one_folder(&fx);
    test_finished_copy_is_listed(&fx);
    test_status_names_its_folder(&fx);
    test_saved_folder_is_shown(&fx);

    mzt_ipc_destroy(fx.ipc);
    close(fx.peer);
    mzt_ui_destroy(fx.ui);
    mzt_renderer_destroy(fx.renderer);
    puts("test_umber_recovery_folder: PASS");
    return 0;
}
