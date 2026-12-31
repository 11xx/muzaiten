#include "json.h"
#include "ui_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr)                                                                                  \
    do {                                                                                             \
        if (!(expr)) {                                                                               \
            fprintf(stderr, "test_umber_scrobbler_storage line %d: %s\n", __LINE__, #expr);          \
            exit(1);                                                                                 \
        }                                                                                            \
    } while (0)

#define KOITO "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa"
#define TOKEN "synthetic-dialog-token"

typedef struct fixture {
    mzt_renderer *renderer;
    mzt_ui *ui;
    mzt_ipc *ipc;
    umber_frame frame;
    int peer;
    char wire[1 << 18]; /* every request since the last forget() */
    size_t used;
} fixture;

static void draw(fixture *fx) {
    fx->frame = (umber_frame){0};
    (void)mzt_dialogs_tick(fx->ui, 0.0);
    CHECK(mzt_ui_build_frame(fx->ui, 1280, 720, mzt_ipc_get_state(fx->ipc), fx->renderer, &fx->frame));
}

/* Saves the current dialog when SHOTS names a directory. */
static void shot(fixture *fx, const char *name) {
    draw(fx);
    const char *dir = getenv("SHOTS");
    if (dir != NULL && dir[0] != '\0') {
        char path[512], why[256] = "";
        snprintf(path, sizeof(path), "%s/%s.png", dir, name);
        CHECK(mzt_renderer_draw(fx->renderer, &fx->frame, true, true));
        CHECK(mzt_renderer_save_png(fx->renderer, path, why, sizeof(why)));
    }
}

static bool shows(fixture *fx, const char *needle) {
    draw(fx);
    const size_t len = strlen(needle);
    for (uint32_t i = 0U; i < fx->frame.count; ++i) {
        const umber_command *cmd = &fx->frame.commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL) continue;
        for (size_t at = 0U; at + len <= cmd->length; ++at) {
            if (memcmp(cmd->text + at, needle, len) == 0) return true;
        }
    }
    return false;
}

static void forget(fixture *fx) {
    fx->used = 0U;
    fx->wire[0] = '\0';
}

static void receive(fixture *fx) {
    (void)mzt_ipc_poll(fx->ipc, 0);
    ssize_t got;
    while ((got = recv(fx->peer, fx->wire + fx->used, sizeof(fx->wire) - fx->used - 1U, MSG_DONTWAIT)) > 0) {
        fx->used += (size_t)got;
    }
    fx->wire[fx->used] = '\0';
}

/* The last request for a command, or NULL. The caller frees it. */
static mzt_json *request(fixture *fx, const char *command) {
    receive(fx);
    mzt_json *found = NULL;
    const char *line = fx->wire;
    for (const char *end = strchr(line, '\n'); end != NULL; line = end + 1, end = strchr(line, '\n')) {
        mzt_json *parsed = mzt_json_parse(line, (size_t)(end - line));
        CHECK(parsed != NULL);
        if (strcmp(mzt_json_str(mzt_json_get(parsed, "command"), ""), command) == 0) {
            mzt_json_free(found);
            found = parsed;
        } else {
            mzt_json_free(parsed);
        }
    }
    return found;
}

static const char *argument(const mzt_json *sent, const char *name) {
    return mzt_json_str(mzt_json_get(mzt_json_get(sent, "args"), name), "");
}

static void reply(fixture *fx, const char *command, const char *body) {
    mzt_json *sent = request(fx, command);
    CHECK(sent != NULL);
    CHECK(dprintf(fx->peer, "{\"request_id\":%llu,%s}\n",
                  (unsigned long long)mzt_json_u64(mzt_json_get(sent, "request_id"), 0U), body) > 0);
    mzt_json_free(sent);
    (void)mzt_ipc_poll(fx->ipc, 0);
    draw(fx);
}

static void status(fixture *fx, const char *storage, const char *leftover) {
    CHECK(mzt_ipc_fetch_scrobblers(fx->ipc));
    char body[1024];
    snprintf(body, sizeof(body),
             "\"ok\":true,\"destinations\":["
             "{\"id\":\"lastfm\",\"kind\":\"lastfm\",\"name\":\"Last.fm\",\"reserved\":true,\"token_set\":true,"
             "\"username\":\"listener\",\"storage_backend\":\"keyring\"},"
             "{\"id\":\"" KOITO "\",\"kind\":\"custom\",\"name\":\"Koito\",\"username\":\"listener\",\"token_set\":%s,"
             "\"endpoint\":\"https://koito.test/1\",\"storage_backend\":\"%s\",\"storage_leftover\":\"%s\"}]",
             strcmp(storage, "none") != 0 ? "true" : "false", storage, leftover);
    reply(fx, "scrobblers-status", body);
}

static const mzt_dlg_hit *control(const fixture *fx, mzt_dlg_hit_kind kind, const char *label) {
    const mzt_dialog_state *d = &fx->ui->dlg;
    for (int i = 0; i < d->hit_count; ++i) {
        if (d->hits[i].kind == kind && strcmp(d->hits[i].label, label) == 0) return &d->hits[i];
    }
    return NULL;
}

static void press_at(fixture *fx, gishur_box box) {
    CHECK(mzt_dialogs_handle_pointer_down(fx->ui, box.x + box.width * 0.5f, box.y + box.height * 0.5f, fx->ipc, NULL));
    draw(fx);
}

static void press(fixture *fx, const char *label) {
    const mzt_dlg_hit *hit = control(fx, MZT_DHIT_BTN, label);
    CHECK(hit != NULL);
    press_at(fx, hit->rect);
}

static void choose_storage(fixture *fx, int row) {
    static const char *const labels[] = {"System keyring", "Passphrase vault", "Session memory"};
    const mzt_dlg_hit *combo = NULL;
    for (size_t i = 0U; combo == NULL && i < sizeof(labels) / sizeof(labels[0]); ++i) {
        combo = control(fx, MZT_DHIT_COMBO, labels[i]);
    }
    CHECK(combo != NULL);
    press_at(fx, combo->rect);
    const mzt_dlg_combo_popup *popup = &fx->ui->dlg.combo;
    CHECK(popup->open && popup->count == 3);
    press_at(fx, (gishur_box){.x = popup->rect.x, .y = popup->rect.y + 4.0f + 26.0f * (float)row,
                              .width = popup->rect.width, .height = 26.0f});
    CHECK(!popup->open);
}

static void type_token(fixture *fx) {
    CHECK(p6_password_insert_utf8(&fx->ui->dlg.scrob_token_pw, TOKEN, strlen(TOKEN)) == P6_OK);
}

static void open_dialog(fixture *fx, const char *id) {
    forget(fx);
    mzt_dialogs_open_scrobble_creds(fx->ui, id != NULL ? mzt_scrobbler_target(mzt_ipc_get_state(fx->ipc), id) : NULL,
                                    fx->ipc, NULL);
    draw(fx);
}

/* The storage on display is the one that the request names. */
static void test_save_uses_the_displayed_storage(fixture *fx) {
    status(fx, "keyring", "");
    open_dialog(fx, KOITO);
    CHECK(shows(fx, "Koito: sign-in saved in System keyring"));
    shot(fx, "saved-in-keyring");

    choose_storage(fx, 1);
    CHECK(control(fx, MZT_DHIT_COMBO, "Passphrase vault") != NULL);
    press(fx, "Save credentials");
    CHECK(shows(fx, "To change the storage, enter a new token or choose Move to vault."));
    shot(fx, "save-without-token");
    type_token(fx);
    press(fx, "Save credentials");

    /* The choice belongs to this scrobbler, never to the shared default. */
    mzt_json *sent = request(fx, "extension-vault-select-backend");
    CHECK(sent == NULL);
    sent = request(fx, "scrobbler-credentials-set");
    CHECK(sent != NULL);
    CHECK(strcmp(argument(sent, "id"), KOITO) == 0);
    CHECK(strcmp(argument(sent, "backend"), "passphrase") == 0);
    CHECK(strcmp(argument(sent, "token"), TOKEN) == 0);
    mzt_json_free(sent);
    CHECK(shows(fx, "Saving..."));
    CHECK(control(fx, MZT_DHIT_BTN, "Save credentials") == NULL);

    /* A refusal keeps the dialog and the typed token for another try. */
    reply(fx, "scrobbler-credentials-set",
          "\"ok\":false,\"code\":\"credential-storage-error\","
          "\"error\":\"Not saved in Passphrase vault. Credential storage is locked.\"");
    CHECK(fx->ui->dlg.active == MZT_DLG_SCROBBLE_CREDS && fx->ui->dlg.notice_is_error);
    CHECK(shows(fx, "Not saved in Passphrase vault. Credential storage is locked."));
    CHECK(fx->ui->dlg.scrob_token_pw.byte_len == strlen(TOKEN));
    shot(fx, "save-refused-locked");

    forget(fx);
    press(fx, "Save credentials");
    reply(fx, "scrobbler-credentials-set",
          "\"ok\":true,\"id\":\"" KOITO "\",\"token_set\":true,\"storage_backend\":\"passphrase\"");
    CHECK(shows(fx, "Saved in Passphrase vault.") && !fx->ui->dlg.notice_is_error);
    CHECK(mzt_dialogs_secret_is_zeroed(fx->ui));
    status(fx, "passphrase", "");
    CHECK(shows(fx, "Koito: sign-in saved in Passphrase vault"));
    CHECK(control(fx, MZT_DHIT_COMBO, "Passphrase vault") != NULL);
    CHECK(control(fx, MZT_DHIT_BTN, "Move to vault") == NULL);
    shot(fx, "saved-in-vault");
}

/* Whatever storage the player reports is the one on display. */
static void test_fallback_is_shown(fixture *fx) {
    status(fx, "none", "");
    open_dialog(fx, KOITO);
    CHECK(shows(fx, "Koito: no saved sign-in"));
    type_token(fx);
    press(fx, "Save credentials");
    reply(fx, "scrobbler-credentials-set", "\"ok\":true,\"id\":\"" KOITO "\",\"storage_backend\":\"memory\"");
    CHECK(shows(fx, "Saved in Session memory."));
    status(fx, "memory", "");
    CHECK(shows(fx, "Koito: sign-in saved in Session memory"));
    CHECK(control(fx, MZT_DHIT_COMBO, "Session memory") != NULL);
    shot(fx, "fallback-memory");
}

static void test_move(fixture *fx) {
    status(fx, "keyring", "");
    open_dialog(fx, KOITO);
    press(fx, "Move to vault");
    mzt_json *sent = request(fx, "scrobbler-credential-action");
    CHECK(sent != NULL);
    CHECK(strcmp(argument(sent, "id"), KOITO) == 0);
    CHECK(strcmp(argument(sent, "action"), "move") == 0);
    CHECK(strcmp(argument(sent, "backend"), "passphrase") == 0);
    mzt_json_free(sent);
    sent = request(fx, "extension-vault-select-backend");
    CHECK(sent == NULL);
    CHECK(!shows(fx, "Moved"));
    reply(fx, "scrobbler-credential-action",
          "\"ok\":false,\"error\":\"Not moved to Passphrase vault. Credential storage is locked.\"");
    CHECK(shows(fx, "Not moved to Passphrase vault.") && fx->ui->dlg.notice_is_error);
    CHECK(shows(fx, "Koito: sign-in saved in System keyring"));
    shot(fx, "move-refused-locked");

    forget(fx);
    press(fx, "Move to vault");
    reply(fx, "scrobbler-credential-action",
          "\"ok\":false,\"code\":\"credential-cleanup-incomplete\",\"id\":\"" KOITO "\",\"storage_backend\":\"passphrase\","
          "\"storage_leftover\":\"keyring\",\"error\":\"The sign-in is in Passphrase vault, but an old copy is still in "
          "System keyring. Unlock that storage and try again.\"");
    status(fx, "passphrase", "keyring");
    CHECK(shows(fx, "Koito: sign-in saved in Passphrase vault") && fx->ui->dlg.notice_is_error);
    CHECK(shows(fx, "An old copy is still in System keyring."));
    shot(fx, "move-left-old-copy");

    /* The same button finishes the move. */
    forget(fx);
    press(fx, "Move to vault");
    reply(fx, "scrobbler-credential-action",
          "\"ok\":true,\"moved\":true,\"id\":\"" KOITO "\",\"storage_backend\":\"passphrase\"");
    status(fx, "passphrase", "");
    CHECK(shows(fx, "Moved to Passphrase vault.") && !fx->ui->dlg.notice_is_error);
    CHECK(!shows(fx, "An old copy"));
    shot(fx, "moved");
}

/* A destination that was added without its token is edited, not added twice. */
static void test_add_retries_the_same_destination(fixture *fx) {
    status(fx, "none", "");
    open_dialog(fx, NULL);
    CHECK(control(fx, MZT_DHIT_BTN, "Move to vault") == NULL);
    choose_storage(fx, 1);
    type_token(fx);
    shot(fx, "add");
    press(fx, "Save credentials");
    mzt_json *sent = request(fx, "scrobbler-add");
    CHECK(sent != NULL && strcmp(argument(sent, "backend"), "passphrase") == 0);
    mzt_json_free(sent);
    reply(fx, "scrobbler-add",
          "\"ok\":false,\"id\":\"" KOITO "\",\"error\":\"Added without a token. Not saved in Passphrase vault. "
          "Credential storage is locked.\"");
    CHECK(shows(fx, "Added without a token."));
    shot(fx, "add-refused-locked");
    forget(fx);
    press(fx, "Save credentials");
    sent = request(fx, "scrobbler-add");
    CHECK(sent == NULL);
    sent = request(fx, "scrobbler-credentials-set");
    CHECK(sent != NULL && strcmp(argument(sent, "id"), KOITO) == 0);
    CHECK(strcmp(argument(sent, "backend"), "passphrase") == 0);
    mzt_json_free(sent);
}

/* A reply settles what was sent, never what was typed or chosen after that. */
static void test_edits_while_waiting(fixture *fx) {
    mzt_dialog_state *d = &fx->ui->dlg;
    status(fx, "keyring", "");
    open_dialog(fx, KOITO);
    type_token(fx);
    press(fx, "Save credentials");
    CHECK(mzt_dialogs_handle_text_input(fx->ui, "-next", 5U));
    CHECK(p6_text_input_set_text(&d->inputs[2], "someone else"));
    choose_storage(fx, 1);
    reply(fx, "scrobbler-credentials-set", "\"ok\":true,\"id\":\"" KOITO "\",\"storage_backend\":\"keyring\"");
    CHECK(shows(fx, "Saved in System keyring."));
    CHECK(d->scrob_token_pw.byte_len == strlen(TOKEN "-next"));
    CHECK(control(fx, MZT_DHIT_COMBO, "Passphrase vault") != NULL);
    forget(fx);
    press(fx, "Save credentials");
    mzt_json *sent = request(fx, "scrobbler-credentials-set");
    CHECK(sent != NULL && strcmp(argument(sent, "username"), "someone else") == 0);
    CHECK(strcmp(argument(sent, "token"), TOKEN "-next") == 0 && strcmp(argument(sent, "backend"), "passphrase") == 0);
    mzt_json_free(sent);

    /* A request that will never be answered does not lock the dialog. */
    CHECK(control(fx, MZT_DHIT_BTN, "Save credentials") == NULL);
    CHECK(mzt_ipc_workflow_request(fx->ipc, MZT_WORKFLOW_ACTION, "scrobblers-status", "{}"));
    CHECK(shows(fx, "The player did not answer.") && control(fx, MZT_DHIT_BTN, "Save credentials") != NULL);
    CHECK(d->scrob_token_pw.byte_len == strlen(TOKEN "-next"));
}

static void test_lastfm(fixture *fx) {
    status(fx, "keyring", "");
    open_dialog(fx, "lastfm");
    CHECK(shows(fx, "Last.fm: sign-in saved in System keyring"));
    CHECK(shows(fx, "The API key and secret stay in player settings."));
    /* The key field starts empty, so saving a user name keeps the stored key. */
    choose_storage(fx, 1);
    press(fx, "Save credentials");
    mzt_json *sent = request(fx, "scrobbler-credentials-set");
    CHECK(sent != NULL && strcmp(argument(sent, "id"), "lastfm") == 0);
    CHECK(mzt_json_get(mzt_json_get(sent, "args"), "api_key") == NULL);
    CHECK(mzt_json_get(mzt_json_get(sent, "args"), "api_secret") == NULL);
    mzt_json_free(sent);
    reply(fx, "scrobbler-credentials-set", "\"ok\":true,\"id\":\"lastfm\",\"token_set\":true");
    CHECK(shows(fx, "Saved."));
    /* Saving the API settings says nothing about the storage that is chosen for the sign-in. */
    CHECK(control(fx, MZT_DHIT_COMBO, "Passphrase vault") != NULL);
    press(fx, "Last.fm sign in");
    sent = request(fx, "scrobbler-lastfm-auth-begin");
    CHECK(sent != NULL && strcmp(argument(sent, "backend"), "passphrase") == 0);
    mzt_json_free(sent);
    shot(fx, "lastfm");
    press(fx, "Move to vault");
    sent = request(fx, "scrobbler-credential-action");
    CHECK(sent != NULL && strcmp(argument(sent, "id"), "lastfm") == 0 && strcmp(argument(sent, "action"), "move") == 0);
    mzt_json_free(sent);
}

int main(void) {
    static fixture fx;
    mzt_paths paths = {0};
    CHECK(getenv("MUZAITEN_STATE_ROOT") != NULL && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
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
    reply(&fx, "hello", "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true");
    CHECK(mzt_ipc_get_state(fx.ipc)->conn == MZT_CONN_CONNECTED);

    test_save_uses_the_displayed_storage(&fx);
    test_fallback_is_shown(&fx);
    test_move(&fx);
    test_add_retries_the_same_destination(&fx);
    test_edits_while_waiting(&fx);
    test_lastfm(&fx);

    mzt_ui_post_draw_scrub(fx.ui);
    mzt_ipc_destroy(fx.ipc);
    close(fx.peer);
    mzt_ui_destroy(fx.ui);
    mzt_renderer_destroy(fx.renderer);
    puts("test_umber_scrobbler_storage: PASS");
    return 0;
}
