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

static void unencrypted_status(fixture *fx, const char *endpoint, bool unencrypted) {
    CHECK(mzt_ipc_fetch_scrobblers(fx->ipc));
    char body[1024];
    snprintf(body, sizeof(body),
             "\"ok\":true,\"destinations\":["
             "{\"id\":\"" KOITO "\",\"kind\":\"custom\",\"name\":\"Koito\",\"username\":\"listener\",\"enabled\":true,"
             "\"token_set\":true,\"status_text\":\"Ready\",\"endpoint\":\"%s\",\"unencrypted\":%s,"
             "\"storage_backend\":\"keyring\"},"
             "{\"id\":\"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb\",\"kind\":\"custom\",\"name\":\"Maloja\",\"enabled\":true,"
             "\"token_set\":true,\"status_text\":\"Ready\",\"endpoint\":\"https://maloja.test/1\",\"unencrypted\":false,"
             "\"storage_backend\":\"keyring\"}]", endpoint, unencrypted ? "true" : "false");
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
    CHECK(shows(fx, "The player did not answer") && control(fx, MZT_DHIT_BTN, "Save credentials") != NULL);
    CHECK(d->scrob_token_pw.byte_len == strlen(TOKEN "-next"));
}

static const mzt_dlg_hit *address_field(const fixture *fx) {
    const mzt_dialog_state *d = &fx->ui->dlg;
    for (int i = 0; i < d->hit_count; ++i) {
        if (d->hits[i].kind == MZT_DHIT_TEXT_INPUT && d->hits[i].index == 1) return &d->hits[i];
    }
    return NULL;
}

#define HOME_SERVER "http://192.168.1.10:4110"
#define NEEDS_CONSENT "\"ok\":false,\"code\":\"unencrypted-confirmation-required\",\"endpoint\":\"" HOME_SERVER "/1\"," \
                      "\"error\":\"" HOME_SERVER "/1 is not encrypted. To use it anyway, set allow_unencrypted to true.\""

/* A successful Add for the one destination that the player lists. */
#define ADDED "\"ok\":true,\"id\":\"" KOITO "\",\"token_set\":true,\"storage_backend\":\"keyring\""

static void start_add(fixture *fx) {
    status(fx, "none", "");
    open_dialog(fx, NULL);
    type_token(fx);
}

static void test_pending_add_keeps_its_service(fixture *fx) {
    start_add(fx);
    const mzt_dlg_hit *service = control(fx, MZT_DHIT_COMBO, "ListenBrainz");
    CHECK(service != NULL);
    const gishur_box box = service->rect;
    press(fx, "Save credentials");
    CHECK(control(fx, MZT_DHIT_COMBO, "ListenBrainz") == NULL);
    press_at(fx, box);
    CHECK(!fx->ui->dlg.combo.open);
    reply(fx, "scrobbler-add", ADDED);
}

/* An address changed after an Add was sent stays visible until it is saved. */
static void test_added_address(fixture *fx) {
    mzt_dialog_state *d = &fx->ui->dlg;
    start_add(fx);
    CHECK(p6_text_input_set_text(&d->inputs[1], ""));
    press(fx, "Save credentials");
    mzt_json *sent = request(fx, "scrobbler-add");
    CHECK(sent != NULL && strcmp(argument(sent, "endpoint"), "https://api.listenbrainz.org/1") == 0);
    mzt_json_free(sent);
    CHECK(address_field(fx) != NULL);
    press_at(fx, address_field(fx)->rect);
    CHECK(d->inputs[1].focused && p6_text_input_set_text(&d->inputs[1], "https://moved.test"));
    reply(fx, "scrobbler-add", ADDED);
    CHECK(address_field(fx) != NULL && d->inputs[1].focused);
    shot(fx, "added-address-changed");
    forget(fx);
    press(fx, "Save credentials");
    sent = request(fx, "scrobbler-credentials-set");
    CHECK(sent != NULL && strcmp(argument(sent, "endpoint"), "https://moved.test") == 0);
    mzt_json_free(sent);
    reply(fx, "scrobbler-credentials-set", "\"ok\":true,\"id\":\"" KOITO "\",\"token_set\":true");
    CHECK(address_field(fx) == NULL && !d->inputs[1].focused && d->scrob_token_pw.focused);

    /* The service's own address was sent, so an unchanged field is not a new address. */
    for (int field = 0; field < 2; ++field) {
        start_add(fx);
        CHECK(p6_text_input_set_text(&d->inputs[1], ""));
        press(fx, "Save credentials");
        mzt_dialogs_blur_inputs(fx->ui);
        p6_text_input_set_focused(&d->inputs[field], true, 0U);
        reply(fx, "scrobbler-add", ADDED);
        CHECK(address_field(fx) == NULL && !d->inputs[field].focused && d->scrob_token_pw.focused);
        forget(fx);
        press(fx, "Save credentials");
        sent = request(fx, "scrobbler-credentials-set");
        CHECK(sent != NULL && mzt_json_get(mzt_json_get(sent, "args"), "endpoint") == NULL);
        mzt_json_free(sent);
        reply(fx, "scrobbler-credentials-set", "\"ok\":true,\"id\":\"" KOITO "\"");
    }
}

/* The form opened before says nothing about the user of a new destination. */
static void test_partial_add_sends_the_user_again(fixture *fx) {
    static const char *const users[] = {"listener", ""};
    for (size_t i = 0U; i < 2U; ++i) {
        status(fx, "keyring", "");
        open_dialog(fx, KOITO);
        start_add(fx);
        CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[2], "listener"));
        press(fx, "Save credentials");
        reply(fx, "scrobbler-add", "\"ok\":false,\"id\":\"" KOITO "\",\"error\":\"Added without a token.\"");
        CHECK(p6_text_input_set_text(&fx->ui->dlg.inputs[2], users[i]));
        forget(fx);
        press(fx, "Save credentials");
        mzt_json *sent = request(fx, "scrobbler-credentials-set");
        CHECK(sent != NULL && mzt_json_get(mzt_json_get(sent, "args"), "username") != NULL);
        CHECK(strcmp(argument(sent, "username"), users[i]) == 0);
        mzt_json_free(sent);
        reply(fx, "scrobbler-credentials-set", ADDED);
        forget(fx);
        press(fx, "Save credentials");
        sent = request(fx, "scrobbler-credentials-set");
        CHECK(sent != NULL && mzt_json_get(mzt_json_get(sent, "args"), "username") == NULL);
        mzt_json_free(sent);
        reply(fx, "scrobbler-credentials-set", "\"ok\":true,\"id\":\"" KOITO "\"");
    }
}

static void test_refused_text_is_no_edit(fixture *fx) {
    static char full[sizeof(((mzt_dialog_state *)0)->scrob_token_buf)];
    p6_password_field *token = &fx->ui->dlg.scrob_token_pw;
    status(fx, "keyring", "");
    open_dialog(fx, KOITO);
    memset(full, 'x', sizeof(full));
    CHECK(p6_password_insert_utf8(token, full, token->backing_cap) == P6_OK);
    press(fx, "Save credentials");
    CHECK(mzt_dialogs_handle_text_input(fx->ui, "y", 1U) && token->byte_len == token->backing_cap);
    reply(fx, "scrobbler-credentials-set", ADDED);
    CHECK(token->byte_len == 0U);
}

static void test_paste(fixture *fx) {
    p6_password_field *token = &fx->ui->dlg.scrob_token_pw;
    status(fx, "keyring", "");
    open_dialog(fx, KOITO);
    type_token(fx);
    press(fx, "Save credentials");
    CHECK(SDL_InitSubSystem(SDL_INIT_VIDEO) && SDL_SetClipboardText("-pasted\n"));
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_V, SDL_KMOD_LCTRL, fx->ipc, NULL));
    reply(fx, "scrobbler-credentials-set", ADDED);
    CHECK(token->byte_len == strlen(TOKEN "-pasted"));
    CHECK(memcmp(token->backing_buf, TOKEN "-pasted", token->byte_len) == 0);
    /* Several lines are no token. */
    CHECK(SDL_SetClipboardText("one\ntwo"));
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_V, SDL_KMOD_LCTRL, fx->ipc, NULL));
    CHECK(token->byte_len == strlen(TOKEN "-pasted"));
}

/* A refused save changes nothing, so going back to the old address leaves nothing to send. */
static void test_back_to_the_old_address(fixture *fx) {
    mzt_dialog_state *d = &fx->ui->dlg;
    start_add(fx);
    CHECK(p6_text_input_set_text(&d->inputs[1], "https://first.test"));
    CHECK(p6_text_input_set_text(&d->inputs[2], "listener"));
    press(fx, "Save credentials");
    CHECK(p6_text_input_set_text(&d->inputs[1], "https://second.test"));
    CHECK(p6_text_input_set_text(&d->inputs[2], "another"));
    reply(fx, "scrobbler-add", ADDED);
    static const char *const address[] = {"https://second.test", "https://first.test"};
    static const char *const user[] = {"another", "listener"};
    for (int back = 0; back < 2; ++back) {
        CHECK(p6_text_input_set_text(&d->inputs[1], address[back]) && p6_text_input_set_text(&d->inputs[2], user[back]));
        p6_password_clear(&d->scrob_token_pw);
        type_token(fx);
        forget(fx);
        press(fx, "Save credentials");
        mzt_json *sent = request(fx, "scrobbler-credentials-set");
        CHECK(sent != NULL && strcmp(argument(sent, "token"), TOKEN) == 0);
        CHECK(strcmp(argument(sent, "endpoint"), back ? "" : address[0]) == 0);
        CHECK(strcmp(argument(sent, "username"), back ? "" : user[0]) == 0);
        mzt_json_free(sent);
        reply(fx, "scrobbler-credentials-set", back ? ADDED :
              "\"ok\":false,\"error\":\"Not saved in Passphrase vault. Credential storage is locked.\"");
    }
    CHECK(address_field(fx) == NULL && shows(fx, "Saved in System keyring."));
}

/* Consent compares whole addresses, so one that does not fit is never sent. */
static void test_long_text(fixture *fx) {
    mzt_dialog_state *d = &fx->ui->dlg;
    char text[301];
    memset(text, 'a', sizeof(text) - 1U);
    memcpy(text, HOME_SERVER "/", strlen(HOME_SERVER "/"));
    text[300] = '\0';
    start_add(fx);
    CHECK(p6_text_input_set_text(&d->inputs[1], text));
    press(fx, "Save credentials");
    mzt_json *sent = request(fx, "scrobbler-add");
    CHECK(sent == NULL);
    CHECK(shows(fx, "The address is too long. Use at most 255 characters.") && d->scrob_token_pw.byte_len > 0U);
    shot(fx, "address-too-long");

    text[255] = '\0';
    CHECK(p6_text_input_set_text(&d->inputs[1], text));
    press(fx, "Save credentials");
    sent = request(fx, "scrobbler-add");
    CHECK(sent != NULL && strcmp(argument(sent, "endpoint"), text) == 0);
    mzt_json_free(sent);
    reply(fx, "scrobbler-add", NEEDS_CONSENT);
    CHECK(control(fx, MZT_DHIT_BTN, "Use anyway") != NULL);
    text[255] = 'a';
    CHECK(p6_text_input_set_text(&d->inputs[1], text));
    draw(fx);
    CHECK(control(fx, MZT_DHIT_BTN, "Use anyway") == NULL);

    CHECK(p6_text_input_set_text(&d->inputs[1], "https://koito.test"));
    memset(text, 'u', 128U);
    text[128] = '\0';
    CHECK(p6_text_input_set_text(&d->inputs[2], text));
    draw(fx);
    forget(fx);
    press(fx, "Save credentials");
    sent = request(fx, "scrobbler-add");
    CHECK(sent == NULL && shows(fx, "The username is too long. Use at most 127 characters."));
}

/* Without a connection the outcome is open and the draft stays. */
static void test_lost_connection(fixture *fx) {
    p6_password_field *token = &fx->ui->dlg.scrob_token_pw;
    status(fx, "keyring", "");
    open_dialog(fx, KOITO);
    type_token(fx);
    press(fx, "Save credentials");
    receive(fx);
    close(fx->peer);
    (void)mzt_ipc_poll(fx->ipc, 0);
    CHECK(mzt_ipc_get_state(fx->ipc)->conn != MZT_CONN_CONNECTED);
    CHECK(shows(fx, "the change may or may not be saved") && !shows(fx, "Saving..."));
    shot(fx, "connection-lost");
    CHECK(token->byte_len == strlen(TOKEN));
    press(fx, "Save credentials");
    CHECK(fx->ui->dlg.active == MZT_DLG_SCROBBLE_CREDS && token->byte_len == strlen(TOKEN));

    /* The player may hold either address now, so the next save names it. */
    int pair[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(fx->ipc, pair[0]));
    fx->peer = pair[1];
    forget(fx);
    reply(fx, "hello", "\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true");
    press(fx, "Save credentials");
    mzt_json *sent = request(fx, "scrobbler-credentials-set");
    CHECK(sent != NULL && argument(sent, "endpoint")[0] != '\0' && strcmp(argument(sent, "username"), "listener") == 0);
    mzt_json_free(sent);
    close(fx->peer);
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

static bool consents(fixture *fx, const char *command) {
    mzt_json *sent = request(fx, command);
    CHECK(sent != NULL);
    const bool consent = mzt_json_bool(mzt_json_get(mzt_json_get(sent, "args"), "allow_unencrypted"), false);
    mzt_json_free(sent);
    return consent;
}

/* A plain http address in the dialog takes one more, separate press. */
static void test_add_asks_before_a_plain_http_address(fixture *fx) {
    status(fx, "none", "");
    open_dialog(fx, NULL);
    p6_text_input *address = &fx->ui->dlg.inputs[1];
    CHECK(p6_text_input_set_text(address, HOME_SERVER));
    type_token(fx);
    press(fx, "Save credentials");
    CHECK(!consents(fx, "scrobbler-add"));
    reply(fx, "scrobbler-add", NEEDS_CONSENT);
    CHECK(shows(fx, "This address is not encrypted.") && !shows(fx, "allow_unencrypted"));
    CHECK(fx->ui->dlg.scrob_token_pw.byte_len == strlen(TOKEN));
    CHECK(control(fx, MZT_DHIT_BTN, "Save credentials") == NULL);
    shot(fx, "add-not-encrypted");

    /* Enter saves as before, so it only gets the same refusal. It never consents. */
    mzt_dialog_state *d = &fx->ui->dlg;
    for (int field = 0; field < 6; ++field) {
        for (int i = 0; i < 3; ++i) p6_text_input_set_focused(&d->inputs[i], field == i, 0U);
        d->scrob_token_pw.focused = field == 3;
        d->scrob_vault_pass_pw.focused = field == 4; /* the last round has no focus */
        forget(fx);
        (void)mzt_dialogs_handle_key(fx->ui, SDLK_RETURN, SDL_KMOD_NONE, fx->ipc, NULL);
        mzt_json *entered = request(fx, "scrobbler-add");
        CHECK((entered != NULL) == (field < 4));
        mzt_json_free(entered);
        if (field < 4) {
            CHECK(!consents(fx, "scrobbler-add"));
            reply(fx, "scrobbler-add", NEEDS_CONSENT);
        }
        CHECK(shows(fx, "This address is not encrypted."));
    }

    /* Consent is for the address that was refused, not for one typed since. */
    CHECK(p6_text_input_set_text(address, "http://10.0.0.2"));
    draw(fx);
    forget(fx);
    press(fx, "Save credentials");
    CHECK(p6_text_input_set_text(address, "http://10.0.0.3"));
    reply(fx, "scrobbler-add", NEEDS_CONSENT);
    CHECK(control(fx, MZT_DHIT_BTN, "Use anyway") == NULL);
    CHECK(p6_text_input_set_text(address, "http://10.0.0.2"));
    draw(fx);
    CHECK(control(fx, MZT_DHIT_BTN, "Use anyway") != NULL);

    /* Another address starts over. */
    CHECK(p6_text_input_set_text(address, "https://koito.test"));
    CHECK(!shows(fx, "not encrypted") && control(fx, MZT_DHIT_BTN, "Save credentials") != NULL);
    CHECK(p6_text_input_set_text(address, HOME_SERVER));
    draw(fx);
    forget(fx);
    press(fx, "Save credentials");
    reply(fx, "scrobbler-add", NEEDS_CONSENT);
    forget(fx);
    press(fx, "Use anyway");
    CHECK(consents(fx, "scrobbler-add"));
    reply(fx, "scrobbler-add", "\"ok\":true,\"id\":\"" KOITO "\",\"token_set\":true,\"storage_backend\":\"keyring\"");
    CHECK(shows(fx, "Saved in System keyring.") && !shows(fx, "not encrypted"));
}

static void begin_edit(fixture *fx) {
    mzt_history_pane *pane = mzt_ui_active_history_pane(fx->ui);
    const mzt_ipc_state *st = mzt_ipc_get_state(fx->ipc);
    pane->inline_row = 0;
    pane->inline_field = 1;
    pane->inline_connection = st->connection_generation;
    pane->inline_revision = st->scrobblers_revision;
    snprintf(pane->inline_id, sizeof(pane->inline_id), "%s", st->scrobblers[0].id);
    snprintf(pane->inline_kind, sizeof(pane->inline_kind), "%s", st->scrobblers[0].kind);
    snprintf(pane->inline_original, sizeof(pane->inline_original), "%s", st->scrobblers[0].endpoint);
    CHECK(p6_text_input_set_text(&pane->inline_input, HOME_SERVER));
    p6_text_input_set_focused(&pane->inline_input, true, 0U);
    forget(fx);
    mzt_ui_commit_scrob_inline(fx->ui, fx->ipc, NULL);
    CHECK(!consents(fx, "scrobbler-credentials-set"));
}

static void edit_address(fixture *fx) {
    begin_edit(fx);
    reply(fx, "scrobbler-credentials-set", NEEDS_CONSENT);
    mzt_ui_sync_live_ipc(fx->ui, fx->ipc, 0.0);
    CHECK(fx->ui->dlg.active == MZT_DLG_CONFIRM_ACTION);
    CHECK(shows(fx, "Send listens to " HOME_SERVER "/1?") && shows(fx, "This address is not encrypted."));
}

/* An address edited in the list asks in a dialog that Enter cancels. */
static void test_list_asks_and_marks_the_address(fixture *fx) {
    mzt_dialogs_close(fx->ui, NULL);
    fx->ui->view = MZT_VIEW_HISTORY;
    fx->ui->history_subtab = 1;
    unencrypted_status(fx, "https://koito.test/1", false);
    CHECK(!shows(fx, "Not encrypted"));

    edit_address(fx);
    shot(fx, "edit-not-encrypted");
    forget(fx);
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_RETURN, SDL_KMOD_NONE, fx->ipc, NULL));
    CHECK(fx->ui->dlg.active == MZT_DLG_NONE);
    mzt_json *sent = request(fx, "scrobbler-credentials-set");
    CHECK(sent == NULL);
    /* The typed address is back in the list, ready for another edit. */
    const mzt_history_pane *pane = mzt_ui_active_history_pane(fx->ui);
    CHECK(pane->inline_row == 0 && pane->inline_field == 1 && pane->inline_input.focused);
    CHECK(strcmp(p6_text_input_text(&pane->inline_input), HOME_SERVER) == 0);
    shot(fx, "edit-kept");

    unencrypted_status(fx, "https://koito.test/1", false);
    edit_address(fx);
    forget(fx);
    press(fx, "Use anyway");
    sent = request(fx, "scrobbler-credentials-set");
    CHECK(sent != NULL && strcmp(argument(sent, "id"), KOITO) == 0);
    CHECK(strcmp(argument(sent, "endpoint"), HOME_SERVER "/1") == 0);
    mzt_json_free(sent);
    CHECK(consents(fx, "scrobbler-credentials-set"));
    reply(fx, "scrobbler-credentials-set", "\"ok\":true,\"id\":\"" KOITO "\"");
    CHECK(fx->ui->dlg.active == MZT_DLG_NONE && pane->inline_row < 0);

    /* The player's form of an address can be longer than the typed one. */
    unencrypted_status(fx, "https://koito.test/1", false);
    begin_edit(fx);
    char body[512];
    snprintf(body, sizeof(body), "\"ok\":false,\"code\":\"unencrypted-confirmation-required\","
             "\"endpoint\":\"http://%0250d/1\",\"error\":\"\"", 0);
    reply(fx, "scrobbler-credentials-set", body);
    mzt_ui_sync_live_ipc(fx->ui, fx->ipc, 0.0);
    CHECK(fx->ui->dlg.active == MZT_DLG_NONE);
    CHECK(strcmp(mzt_ipc_get_state(fx->ipc)->notice_text, "The address is too long. Use a shorter one.") == 0);

    unencrypted_status(fx, HOME_SERVER "/1", true);
    CHECK(shows(fx, "Not encrypted"));
    shot(fx, "list-not-encrypted");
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
    test_pending_add_keeps_its_service(&fx);
    test_added_address(&fx);
    test_partial_add_sends_the_user_again(&fx);
    test_refused_text_is_no_edit(&fx);
    test_paste(&fx);
    test_back_to_the_old_address(&fx);
    test_long_text(&fx);
    test_lastfm(&fx);
    test_add_asks_before_a_plain_http_address(&fx);
    test_list_asks_and_marks_the_address(&fx);
    test_lost_connection(&fx);

    mzt_ui_post_draw_scrub(fx.ui);
    mzt_ipc_destroy(fx.ipc);
    mzt_ui_destroy(fx.ui);
    mzt_renderer_destroy(fx.renderer);
    puts("test_umber_scrobbler_storage: PASS");
    return 0;
}
