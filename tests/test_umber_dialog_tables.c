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
            fprintf(stderr, "test_umber_dialog_tables line %d: %s\n", __LINE__, #expr); \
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

enum { ROWS = 40 };

static void appendf(char *body, size_t size, const char *text) {
    size_t used = strlen(body);
    CHECK(strlen(text) < size - used);
    memcpy(body + used, text, strlen(text) + 1U);
}

/* Every row hit lies inside the table and above the controls under it. */
static int count_rows(const fixture *fx, float bottom) {
    int rows = 0;
    for (int i = 0; i < fx->ui->dlg.hit_count; ++i) {
        const mzt_dlg_hit *hit = &fx->ui->dlg.hits[i];
        if (hit->kind != MZT_DHIT_ROW) continue;
        CHECK(hit->rect.y + hit->rect.height <= bottom + 0.5f);
        ++rows;
    }
    return rows;
}

/* Turn the wheel over the table until the last row can be pressed. */
static void press_last_row(fixture *fx, const char *first, const char *last, float bottom) {
    const mzt_dialog_state *d = &fx->ui->dlg;
    CHECK(control(fx, MZT_DHIT_ROW, first) != NULL && control(fx, MZT_DHIT_ROW, last) == NULL);
    const int rows = count_rows(fx, bottom);
    CHECK(rows > 3 && rows < ROWS);
    const gishur_box body = d->body_rect;
    CHECK(mzt_dialogs_handle_wheel(fx->ui, body.x + body.width * 0.5f, body.y + body.height * 0.5f,
                                   100000.0, true, 0.0));
    draw(fx);
    (void)count_rows(fx, bottom);
    CHECK(control(fx, MZT_DHIT_ROW, first) == NULL);
    press(fx, MZT_DHIT_ROW, last);
}

static void test_semantic_results(fixture *fx) {
    static char body[16384];
    mzt_dialog_state *d = &fx->ui->dlg;
    mzt_dialogs_open(fx->ui, MZT_DLG_SEMANTIC_SEARCH, fx->ipc, NULL);
    CHECK(p6_text_input_set_text(&d->inputs[0], "quiet piano"));
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_RETURN, SDL_KMOD_NONE, fx->ipc, NULL));
    snprintf(body, sizeof(body), "\"results\":[");
    for (int i = 0; i < ROWS; ++i) {
        char row[160];
        snprintf(row, sizeof(row), "%s{\"path\":\"/music/%d.flac\",\"title\":\"Song %d\",\"similarity\":0.5}",
                 i ? "," : "", i, i);
        appendf(body, sizeof(body), row);
    }
    appendf(body, sizeof(body), "]");
    reply(fx, last_request(fx, "semantic-search-query"), body);
    draw(fx);
    press_last_row(fx, "Song 0", "Song 39", d->body_rect.y + d->body_rect.height);
    CHECK(d->sem_selected_idx == ROWS - 1);

    /* The next search shows its best match again. */
    p6_text_input_set_focused(&d->inputs[0], true, 0U);
    CHECK(mzt_dialogs_handle_key(fx->ui, SDLK_RETURN, SDL_KMOD_NONE, fx->ipc, NULL));
    draw(fx);
    CHECK(d->sem_selected_idx == 0 && d->scroll_y < 0.5);
    mzt_dialogs_close(fx->ui, NULL);
}

static void test_genre_aliases(fixture *fx) {
    static char body[16384];
    mzt_dialogs_open(fx->ui, MZT_DLG_GENRE_CURATION, fx->ipc, NULL);
    snprintf(body, sizeof(body), "\"genres\":[");
    for (int i = 0; i < ROWS; ++i) {
        char row[160];
        snprintf(row, sizeof(row), "%s{\"name\":\"genre %d\",\"canonical\":\"rock\",\"hidden\":true}", i ? "," : "", i);
        appendf(body, sizeof(body), row);
    }
    appendf(body, sizeof(body), "]");
    reply(fx, last_request(fx, "genre-curation-status"), body);
    draw(fx);
    press_last_row(fx, "genre 0", "genre 39", control(fx, MZT_DHIT_BTN, "Add")->rect.y);
    CHECK(fx->ui->dlg.selected_genre_idx == ROWS - 1);
    press(fx, MZT_DHIT_TAB, "Ignored radio genres");
    press_last_row(fx, "genre 0", "genre 39", control(fx, MZT_DHIT_BTN, "Add")->rect.y);
    CHECK(fx->ui->dlg.selected_genre_idx == ROWS - 1);
    mzt_dialogs_close(fx->ui, NULL);
}

static void test_link_roots(fixture *fx) {
    static char body[16384];
    const mzt_dialog_state *d = &fx->ui->dlg;
    mzt_dialogs_open(fx->ui, MZT_DLG_LINK_ROOTS, fx->ipc, NULL);
    snprintf(body, sizeof(body), "\"link_roots\":[");
    for (int i = 0; i < ROWS; ++i) {
        char row[160];
        snprintf(row, sizeof(row), "%s{\"old_prefix\":\"/old/%d\",\"new_prefix\":\"/new/%d\"}", i ? "," : "", i, i);
        appendf(body, sizeof(body), row);
    }
    appendf(body, sizeof(body), "]");
    reply(fx, last_request(fx, "library-link-roots-list"), body);
    draw(fx);
    press_last_row(fx, "/old/0", "/old/39", d->body_rect.y + d->body_rect.height);
    CHECK(d->link_selected_idx == ROWS - 1);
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

    test_semantic_results(&fx);
    test_genre_aliases(&fx);
    test_link_roots(&fx);

    mzt_ipc_destroy(fx.ipc);
    close(fx.peer);
    mzt_ui_destroy(fx.ui);
    mzt_renderer_destroy(fx.renderer);
    puts("test_umber_dialog_tables: PASS");
    return 0;
}
