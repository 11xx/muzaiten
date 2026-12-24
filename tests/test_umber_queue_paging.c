#include "p6/p6_utf8.h"
#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "Queue paging line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

static mzt_ui *ui;
static mzt_renderer *renderer;
static mzt_ipc *ipc;
static mzt_access *accessibility;
static const ush_access_tree *tree;
static int peer;

static void push(const char *json) {
    CHECK(write(peer, json, strlen(json)) == (ssize_t)strlen(json));
    CHECK(write(peer, "\n", 1) == 1);
    (void)mzt_ipc_poll(ipc, 0);
    mzt_queue_page_sync(ui, ipc);
}

static void push_large(const char *json, size_t len) {
    size_t off = 0U;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > 8192U) chunk = 8192U;
        ssize_t w = send(peer, json + off, chunk, MSG_DONTWAIT);
        if (w > 0) {
            off += (size_t)w;
        }
        (void)mzt_ipc_poll(ipc, 0);
    }
    while (send(peer, "\n", 1U, MSG_DONTWAIT) != 1) {
        (void)mzt_ipc_poll(ipc, 0);
    }
    for (int i = 0; i < 64; ++i) {
        if (!mzt_ipc_poll(ipc, 0)) break;
    }
    mzt_queue_page_sync(ui, ipc);
}

static char *drain_wire_alloc(void) {
    size_t cap = 4096U;
    size_t len = 0U;
    char *buf = (char *)malloc(cap);
    CHECK(buf != NULL);
    buf[0] = '\0';
    for (int idle = 0; idle < 8; ) {
        (void)mzt_ipc_poll(ipc, 0);
        if (len + 4096U + 1U > cap) {
            cap *= 2U;
            char *nb = (char *)realloc(buf, cap);
            CHECK(nb != NULL);
            buf = nb;
        }
        ssize_t n = recv(peer, buf + len, cap - len - 1U, MSG_DONTWAIT);
        if (n > 0) {
            len += (size_t)n;
            buf[len] = '\0';
            idle = 0;
        } else {
            ++idle;
        }
    }
    return buf;
}

static mzt_json *find_wire_command(const char *wire, const char *want_cmd) {
    mzt_json *found = NULL;
    const char *p = wire;
    while (p != NULL && *p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl != NULL ? (size_t)(nl - p) : strlen(p);
        if (line_len > 0U) {
            mzt_json *doc = mzt_json_parse(p, line_len);
            CHECK(doc != NULL);
            if (!strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), want_cmd)) {
                mzt_json_free(found);
                found = doc;
            } else {
                mzt_json_free(doc);
            }
        }
        p = nl != NULL ? (nl + 1) : NULL;
    }
    return found;
}

/* Separate viewport reads and acknowledgements from continuation commands. */
static uint64_t expect_more(int count, bool paging) {
    char wire[16384];
    (void)mzt_ipc_poll(ipc, 0);
    ssize_t n = recv(peer, wire, sizeof(wire) - 1, MSG_DONTWAIT);
    if (n < 0) n = 0;
    wire[n] = '\0';
    uint64_t id = 0;
    for (char *line = strtok(wire, "\n"); line; line = strtok(NULL, "\n")) {
        mzt_json *doc = mzt_json_parse(line, strlen(line));
        CHECK(doc);
        if (!strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), "queue-load-more")) {
            const mzt_json *args = mzt_json_get(doc, "args");
            CHECK(args && args->type == MZT_JSON_OBJECT);
            CHECK(paging ? mzt_json_bool(mzt_json_get(args, "paging"), false) : !args->u.obj.len);
            id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0);
            CHECK(id);
            --count;
        }
        mzt_json_free(doc);
    }
    CHECK(!count);
    return id;
}

static void reply(uint64_t id, const char *fields) {
    char json[512];
    snprintf(json, sizeof(json), "{\"request_id\":%llu,%s}", (unsigned long long)id, fields);
    push(json);
}

static void key(SDL_Keycode code, SDL_Keymod mods) {
    SDL_Event ev = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = code, .mod = mods}};
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static const ush_access_node *draw(bool sidebar) {
    umber_frame f;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &f));
    tree = mzt_access_build(accessibility, ui, st, 1280, 640, true);
    CHECK(tree);
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].id, sidebar ? "frame/load-queue" : "queue/load-more")) return &tree->nodes[i];
    return NULL;
}

static uint64_t drain_cmd_id(const char *want_cmd) {
    char wire[16384];
    (void)mzt_ipc_poll(ipc, 0);
    ssize_t n = recv(peer, wire, sizeof(wire) - 1, MSG_DONTWAIT);
    if (n < 0) n = 0;
    wire[n] = '\0';
    uint64_t id = 0;
    for (char *line = strtok(wire, "\n"); line; line = strtok(NULL, "\n")) {
        mzt_json *doc = mzt_json_parse(line, strlen(line));
        CHECK(doc);
        if (want_cmd != NULL && !strcmp(mzt_json_str(mzt_json_get(doc, "command"), ""), want_cmd)) {
            id = mzt_json_u64(mzt_json_get(doc, "request_id"), 0);
        }
        mzt_json_free(doc);
    }
    return id;
}

static bool frame_has_text(const umber_frame *f, const char *needle) {
    if (!f || !needle) return false;
    size_t nlen = strlen(needle);
    for (uint32_t k = 0U; k < f->count; ++k) {
        const umber_command *cmd = &f->commands[k];
        if (cmd->kind != UMBER_TEXT || !cmd->text || cmd->length < nlen) continue;
        for (size_t i = 0U; i + nlen <= cmd->length; ++i) {
            if (memcmp(cmd->text + i, needle, nlen) == 0) return true;
        }
    }
    return false;
}

static void wheel(gishur_box vp, float y) {
    CHECK(mzt_ui_handle_wheel(ui, vp.x + 15, vp.y + 15, y, false, true, ipc));
}

static void push_queue_window(uint64_t req_id, uint64_t rev, int offset, int count, int total, int current_index) {
    size_t cap = (size_t)count * 128U + 512U;
    char *buf = (char *)malloc(cap);
    CHECK(buf != NULL);
    int n = 0;
    if (req_id != 0ULL) {
        n = snprintf(buf, cap,
                     "{\"request_id\":%llu,\"ok\":true,\"revision\":%llu,\"offset\":%d,\"total\":%d,"
                     "\"sliced\":true,\"index\":%d,\"tracks\":[",
                     (unsigned long long)req_id, (unsigned long long)rev, offset, total, current_index);
    } else {
        n = snprintf(buf, cap,
                     "{\"ok\":true,\"revision\":%llu,\"offset\":%d,\"total\":%d,"
                     "\"sliced\":true,\"index\":%d,\"tracks\":[",
                     (unsigned long long)rev, offset, total, current_index);
    }
    CHECK(n > 0 && (size_t)n < cap);
    size_t len = (size_t)n;
    for (int i = 0; i < count; ++i) {
        int idx = offset + i;
        int m = snprintf(buf + len, cap - len,
                         "%s{\"index\":%d,\"occurrence_id\":\"lq-%04d\",\"path\":\"/lib/lq-%04d.flac\","
                         "\"title\":\"LQ %d\",\"is_generated\":false}",
                         i ? "," : "", idx, idx, idx, idx);
        CHECK(m > 0 && len + (size_t)m + 4U < cap);
        len += (size_t)m;
    }
    buf[len++] = ']';
    buf[len++] = '}';
    buf[len] = '\0';
    push_large(buf, len);
    free(buf);
}

static uint64_t expect_queue_window_req(const char *wire, int want_row, int *out_offset, int *out_limit) {
    mzt_json *cmd = find_wire_command(wire, "queue");
    if (!cmd)
        fprintf(stderr, "Missing window for row %d, notice '%s', commands %.512s\n",
                want_row, ui->status_notice, wire);
    CHECK(cmd != NULL);
    uint64_t rid = mzt_json_u64(mzt_json_get(cmd, "request_id"), 0ULL);
    const mzt_json *args = mzt_json_get(cmd, "args");
    int off = (int)mzt_json_i64(mzt_json_get(args, "offset"), -1);
    int lim = (int)mzt_json_i64(mzt_json_get(args, "limit"), -1);
    CHECK(rid != 0ULL && off >= 0 && lim > 0);
    if (want_row >= 0) CHECK(want_row >= off && want_row < off + lim);
    if (out_offset != NULL) *out_offset = off;
    if (out_limit != NULL) *out_limit = lim;
    mzt_json_free(cmd);
    return rid;
}

static void load_large_queue_slice(uint64_t rev, int total, int current_index) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    char delta[256];
    snprintf(delta, sizeof(delta),
             "{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":%d,\"queue_revision\":%llu,"
             "\"status\":{\"queue_index\":%d,\"queue_source\":{\"id\":\"lq-sess\"}}}",
             total, (unsigned long long)rev, current_index);
    push(delta);
    char *w = drain_wire_alloc();
    mzt_json *cmd = find_wire_command(w, "queue");
    uint64_t qrid = 0ULL;
    if (cmd != NULL) {
        qrid = mzt_json_u64(mzt_json_get(cmd, "request_id"), 0ULL);
        mzt_json_free(cmd);
    }
    free(w);
    if (qrid == 0ULL) {
        CHECK(mzt_ipc_fetch_queue(ipc, 0, 512, false));
        w = drain_wire_alloc();
        qrid = expect_queue_window_req(w, 0, NULL, NULL);
        free(w);
    }
    push_queue_window(qrid, rev, 0, 512, total, current_index);
    umber_frame f;
    ui->queue_scroll_y = 0.0;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &f));
    CHECK(st->queue_total == total && st->queue_count == 512U &&
          st->queue_slice_revision == rev && st->current_index == current_index);
}

static int find_ctx_label(const char *label) {
    CHECK(ui->ctx_menu.open);
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (!strcmp(ui->ctx_menu.items[i].label, label)) return i;
    }
    return -1;
}

static void test_large_queue_edits(void) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const int total = 620;
    uint64_t rev = 30ULL;
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    free(drain_wire_alloc());

    /* Load a 620-row queue with only slice [0..511] resident and playing track off-screen at 580. */
    load_large_queue_slice(rev, total, 580);

    /* Direct IPC guard: mzt_ipc_queue_remove_many rejects NULL occurrence holes and raw-row fallback. */
    free(drain_wire_alloc());
    const char *hole_occs[2] = {"lq-0511", NULL};
    const int raw_rows[2] = {511, 512};
    CHECK(!mzt_ipc_queue_remove_many(ipc, hole_occs, raw_rows, 2U));
    CHECK(!mzt_ipc_queue_remove_many(ipc, NULL, raw_rows, 2U));
    CHECK(!mzt_ipc_queue_remove(ipc, NULL, 512));
    char *w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-remove") == NULL);
    free(w);

    /* D1a: Keyboard Delete across 511..512 resolves row 512 before sending a single revision-checked remove. */
    mzt_sel_set_range(ui, 511, 512);
    ui->status_notice[0] = '\0';
    key(SDLK_DELETE, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-remove") == NULL);
    CHECK(ui->selected_row_count == 2 && ui->queue_action != NULL);
    CHECK(strstr(ui->status_notice, "Removed") == NULL);
    int off = 0, lim = 0;
    uint64_t qrid = expect_queue_window_req(w, 512, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    mzt_json *rm = find_wire_command(w, "queue-remove");
    CHECK(rm != NULL && ui->queue_action == NULL && ui->selected_row_count == 0);
    const mzt_json *rm_args = mzt_json_get(rm, "args");
    const mzt_json *rm_occs = mzt_json_get(rm_args, "occurrences");
    CHECK(rm_occs != NULL && mzt_json_len(rm_occs) == 2U);
    CHECK(!strcmp(mzt_json_str(mzt_json_at(rm_occs, 0U), ""), "lq-0511"));
    CHECK(!strcmp(mzt_json_str(mzt_json_at(rm_occs, 1U), ""), "lq-0512"));
    CHECK(mzt_json_get(rm_args, "rows") == NULL);
    CHECK(mzt_json_u64(mzt_json_get(rm_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(rm);
    /* The sync that dispatches the removal also fetches the visible
     * window again. The next edit must reuse that outstanding read. */
    qrid = expect_queue_window_req(w, 10, &off, &lim);
    free(w);

    mzt_sel_set_range(ui, 10, 12);
    key(SDLK_D, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-remove") == NULL);
    CHECK(find_wire_command(w, "queue") == NULL);
    CHECK(ui->queue_action != NULL && ui->selected_row_count == 3);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    rm = find_wire_command(w, "queue-remove");
    CHECK(rm != NULL);
    rm_args = mzt_json_get(rm, "args");
    rm_occs = mzt_json_get(rm_args, "occurrences");
    CHECK(rm_occs != NULL && mzt_json_len(rm_occs) == 3U);
    CHECK(!strcmp(mzt_json_str(mzt_json_at(rm_occs, 0U), ""), "lq-0010"));
    CHECK(!strcmp(mzt_json_str(mzt_json_at(rm_occs, 2U), ""), "lq-0012"));
    CHECK(mzt_json_get(rm_args, "rows") == NULL);
    CHECK(mzt_json_u64(mzt_json_get(rm_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(rm);
    free(w);

    /* D1c: Context-menu Remove selected with 0 and 512 selected resolves 512 before sending. */
    rev = 31ULL;
    load_large_queue_slice(rev, total, 580);
    mzt_sel_set_single(ui, 0);
    mzt_sel_toggle(ui, 512);
    gishur_box row0_box;
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE, &row0_box));
    CHECK(mzt_ui_open_context_menu_at(ui, row0_box.x + 16.0f, row0_box.y + row0_box.height * 0.5f, st));
    int rm_idx = find_ctx_label("Remove selected");
    CHECK(rm_idx >= 0 && mzt_ui_invoke_ctx_action(ui, rm_idx, ipc, NULL));
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-remove") == NULL);
    qrid = expect_queue_window_req(w, 512, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    rm = find_wire_command(w, "queue-remove");
    CHECK(rm != NULL);
    rm_args = mzt_json_get(rm, "args");
    rm_occs = mzt_json_get(rm_args, "occurrences");
    CHECK(rm_occs != NULL && mzt_json_len(rm_occs) == 2U);
    CHECK(!strcmp(mzt_json_str(mzt_json_at(rm_occs, 0U), ""), "lq-0000"));
    CHECK(!strcmp(mzt_json_str(mzt_json_at(rm_occs, 1U), ""), "lq-0512"));
    CHECK(mzt_json_u64(mzt_json_get(rm_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(rm);
    free(w);

    /* D2a: Move to bottom via keyboard resolves off-slice destination anchor 619. */
    rev = 32ULL;
    load_large_queue_slice(rev, total, 580);
    mzt_sel_set_range(ui, 0, 1);
    key(SDLK_GREATER, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-move") == NULL && ui->queue_action != NULL);
    qrid = expect_queue_window_req(w, 619, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    mzt_json *mv = find_wire_command(w, "queue-move");
    CHECK(mv != NULL && ui->queue_action == NULL);
    const mzt_json *mv_args = mzt_json_get(mv, "args");
    const mzt_json *mv_occs = mzt_json_get(mv_args, "occurrences");
    CHECK(mv_occs != NULL && mzt_json_len(mv_occs) == 2U);
    CHECK(!strcmp(mzt_json_str(mzt_json_at(mv_occs, 0U), ""), "lq-0000"));
    CHECK(!strcmp(mzt_json_str(mzt_json_at(mv_occs, 1U), ""), "lq-0001"));
    CHECK(mzt_json_i64(mzt_json_get(mv_args, "destination"), -1) == 620);
    CHECK(!strcmp(mzt_json_str(mzt_json_get(mv_args, "after_occurrence"), ""), "lq-0619"));
    CHECK(mzt_json_u64(mzt_json_get(mv_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(mv);
    free(w);

    /* D2b: Play Next (move after playing, off-screen current_index 580) via context menu resolves anchor 580. */
    rev = 33ULL;
    load_large_queue_slice(rev, total, 580);
    mzt_sel_set_single(ui, 0);
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE, &row0_box));
    CHECK(mzt_ui_open_context_menu_at(ui, row0_box.x + 16.0f, row0_box.y + row0_box.height * 0.5f, st));
    int ap_idx = find_ctx_label("Play Next");
    CHECK(ap_idx >= 0 && mzt_ui_invoke_ctx_action(ui, ap_idx, ipc, NULL));
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-move") == NULL && ui->queue_action != NULL);
    qrid = expect_queue_window_req(w, 580, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    mv = find_wire_command(w, "queue-move");
    CHECK(mv != NULL);
    mv_args = mzt_json_get(mv, "args");
    CHECK(mzt_json_i64(mzt_json_get(mv_args, "destination"), -1) == 581);
    CHECK(!strcmp(mzt_json_str(mzt_json_get(mv_args, "after_occurrence"), ""), "lq-0580"));
    CHECK(mzt_json_u64(mzt_json_get(mv_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(mv);
    free(w);

    /* D2c: Multi-row move spanning 511..512 (anchor 509 cached from [0..511], one fetch for 512). */
    rev = 34ULL;
    load_large_queue_slice(rev, total, 580);
    mzt_sel_set_range(ui, 511, 512);
    key(SDLK_P, SDL_KMOD_SHIFT);
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-move") == NULL && ui->queue_action != NULL);
    qrid = expect_queue_window_req(w, 512, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    mv = find_wire_command(w, "queue-move");
    CHECK(mv != NULL);
    mv_args = mzt_json_get(mv, "args");
    mv_occs = mzt_json_get(mv_args, "occurrences");
    CHECK(mv_occs != NULL && mzt_json_len(mv_occs) == 2U);
    CHECK(!strcmp(mzt_json_str(mzt_json_at(mv_occs, 0U), ""), "lq-0511"));
    CHECK(!strcmp(mzt_json_str(mzt_json_at(mv_occs, 1U), ""), "lq-0512"));
    CHECK(mzt_json_i64(mzt_json_get(mv_args, "destination"), -1) == 510);
    CHECK(!strcmp(mzt_json_str(mzt_json_get(mv_args, "after_occurrence"), ""), "lq-0509"));
    CHECK(mzt_json_u64(mzt_json_get(mv_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(mv);
    free(w);

    /* D2d: End-of-queue Paste (cur < 0) resolves off-slice anchor 619. */
    rev = 35ULL;
    load_large_queue_slice(rev, total, 580);
    const char *clip_paths[1] = {"/lib/pasted-track.flac"};
    mzt_clipboard_set_paths(ui, clip_paths, 1);
    mzt_sel_clear(ui);
    ui->queue_focus_lost = false;
    key(SDLK_Y, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-insert") == NULL && ui->queue_action != NULL);
    qrid = expect_queue_window_req(w, 619, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    mzt_json *ins = find_wire_command(w, "queue-insert");
    CHECK(ins != NULL && ui->queue_action == NULL);
    const mzt_json *ins_args = mzt_json_get(ins, "args");
    CHECK(mzt_json_i64(mzt_json_get(ins_args, "destination"), -1) == 620);
    CHECK(!strcmp(mzt_json_str(mzt_json_get(ins_args, "after_occurrence"), ""), "lq-0619"));
    CHECK(mzt_json_u64(mzt_json_get(ins_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(ins);
    free(w);

    /* D2e: Off-screen focused_row = 512 Paste resolves anchor 512. */
    rev = 36ULL;
    load_large_queue_slice(rev, total, 580);
    mzt_sel_set_single(ui, 512);
    key(SDLK_Y, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-insert") == NULL && ui->queue_action != NULL);
    qrid = expect_queue_window_req(w, 512, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    ins = find_wire_command(w, "queue-insert");
    CHECK(ins != NULL);
    ins_args = mzt_json_get(ins, "args");
    CHECK(mzt_json_i64(mzt_json_get(ins_args, "destination"), -1) == 513);
    CHECK(!strcmp(mzt_json_str(mzt_json_get(ins_args, "after_occurrence"), ""), "lq-0512"));
    CHECK(mzt_json_u64(mzt_json_get(ins_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(ins);
    free(w);

    /* Stale controls: revision bump, stale view, incarnation change, and failed window reply. */
    rev = 37ULL;
    load_large_queue_slice(rev, total, 580);

    /* 1) Revision bump mid-resolve cancels pending remove with zero queue-remove emitted. */
    mzt_sel_set_range(ui, 511, 512);
    key(SDLK_DELETE, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    qrid = expect_queue_window_req(w, 512, &off, &lim);
    free(w);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":620,\"queue_revision\":38,"
         "\"status\":{\"queue_index\":580,\"queue_source\":{\"id\":\"lq-sess\"}}}");
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    CHECK(ui->queue_action == NULL && ui->status_notice[0] != '\0');
    push_queue_window(qrid, 38ULL, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-remove") == NULL);
    free(w);

    /* 2) Stale view before invoke (delta bumped rev without rebuild) refuses immediately. */
    rev = 39ULL;
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":620,\"queue_revision\":39,"
         "\"status\":{\"queue_index\":580,\"queue_source\":{\"id\":\"lq-sess\"}}}");
    free(drain_wire_alloc());
    mzt_sel_set_single(ui, 0);
    key(SDLK_DELETE, SDL_KMOD_NONE);
    key(SDLK_Y, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-remove") == NULL && find_wire_command(w, "queue-insert") == NULL);
    CHECK(ui->queue_action == NULL);
    free(w);

    /* 3) Incarnation change mid-resolve cancels pending Move to bottom without sending queue-move. */
    rev = 40ULL;
    load_large_queue_slice(rev, total, 580);
    mzt_sel_set_single(ui, 0);
    key(SDLK_GREATER, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    qrid = expect_queue_window_req(w, 619, &off, &lim);
    free(w);
    ((mzt_ipc_state *)st)->incarnation += 1ULL;
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    CHECK(ui->queue_action == NULL && ui->status_notice[0] != '\0');
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-move") == NULL);
    free(w);

    /* 4) Failed window fetch reply immediately aborts pending Paste without retry loop or silent success. */
    rev = 41ULL;
    load_large_queue_slice(rev, total, 580);
    mzt_sel_clear(ui);
    ui->queue_focus_lost = false;
    key(SDLK_Y, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    qrid = expect_queue_window_req(w, 619, NULL, NULL);
    free(w);
    reply(qrid, "\"ok\":false,\"error\":\"slice unavailable\"");
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    CHECK(ui->queue_action == NULL && !strcmp(ui->status_notice, "Queue insertion point or track unavailable"));
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-insert") == NULL);
    free(w);

    /* 5) Context-menu Move to bottom and Paste on row 0, plus sidebar Delete preservation across 511..512. */
    mzt_sel_set_single(ui, 0);
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE, &row0_box));
    CHECK(mzt_ui_open_context_menu_at(ui, row0_box.x + 16.0f, row0_box.y + row0_box.height * 0.5f, st));
    int mb_idx = find_ctx_label("Move to bottom");
    CHECK(mb_idx >= 0 && mzt_ui_invoke_ctx_action(ui, mb_idx, ipc, NULL));
    w = drain_wire_alloc();
    qrid = expect_queue_window_req(w, 619, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    mv = find_wire_command(w, "queue-move");
    CHECK(mv != NULL && mzt_json_i64(mzt_json_get(mzt_json_get(mv, "args"), "destination"), -1) == 620);
    mzt_json_free(mv);
    free(w);

    rev = 42ULL;
    load_large_queue_slice(rev, total, 580);
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE, &row0_box));
    CHECK(mzt_ui_open_context_menu_at(ui, row0_box.x + 16.0f, row0_box.y + row0_box.height * 0.5f, st));
    int paste_idx = find_ctx_label("Paste");
    CHECK(paste_idx >= 0 && mzt_ui_invoke_ctx_action(ui, paste_idx, ipc, NULL));
    w = drain_wire_alloc();
    ins = find_wire_command(w, "queue-insert");
    CHECK(ins != NULL && mzt_json_i64(mzt_json_get(mzt_json_get(ins, "args"), "destination"), -1) == 1);
    CHECK(!strcmp(mzt_json_str(mzt_json_get(mzt_json_get(ins, "args"), "after_occurrence"), ""), "lq-0000"));
    mzt_json_free(ins);
    free(w);

    ui->layout.show_right_sidebar = ui->layout.show_right_queue = true;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->lib_focus_panel = MZT_LP_QUEUE;
    umber_frame f;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &f));
    mzt_rs_queue_sync(ui, st);
    (void)ush_selection_click(ui->rs_queue_sel, 511U, (size_t)total, USH_MOD_NONE);
    (void)ush_selection_click(ui->rs_queue_sel, 512U, (size_t)total, USH_MOD_SHIFT);
    key(SDLK_DELETE, SDL_KMOD_NONE);
    w = drain_wire_alloc();
    CHECK(find_wire_command(w, "queue-remove") == NULL && ui->rs_queue_action != NULL);
    qrid = expect_queue_window_req(w, 512, &off, &lim);
    free(w);
    push_queue_window(qrid, rev, off, (off + lim > total) ? (total - off) : lim, total, 580);
    mzt_ui_sync_live_ipc(ui, ipc, mzt_now_ms());
    w = drain_wire_alloc();
    rm = find_wire_command(w, "queue-remove");
    CHECK(rm != NULL && ui->rs_queue_action == NULL);
    rm_args = mzt_json_get(rm, "args");
    rm_occs = mzt_json_get(rm_args, "occurrences");
    CHECK(rm_occs != NULL && mzt_json_len(rm_occs) == 2U);
    CHECK(!strcmp(mzt_json_str(mzt_json_at(rm_occs, 0U), ""), "lq-0511"));
    CHECK(!strcmp(mzt_json_str(mzt_json_at(rm_occs, 1U), ""), "lq-0512"));
    CHECK(mzt_json_u64(mzt_json_get(rm_args, "expected_queue_revision"), 0ULL) == rev);
    mzt_json_free(rm);
    free(w);
}

int main(void) {
    mzt_paths paths;
    CHECK(getenv("MUZAITEN_STATE_ROOT") && mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char why[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 640, true, false, NULL, &paths, 0, why, sizeof(why));
    CHECK(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    ipc = mzt_ipc_create();
    accessibility = mzt_access_create();
    CHECK(ui && ipc && accessibility);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    peer = pair[1];
    CHECK(mzt_ipc_attach_smoke_socket(ipc, pair[0]));
    expect_more(0, false);
    push("{\"ok\":true,\"protocol_version\":2,\"multiplexed_requests\":true}");
    push("{\"ok\":true,\"subscribed\":true}");
    push("{\"ok\":true,\"queue_source\":{\"id\":\"a\"},\"queue\":{\"queue_can_generate\":true,\"autoplay\":false}}");
    push("{\"ok\":true,\"revision\":1,\"total\":2,\"tracks\":[{\"index\":0,\"occurrence_id\":\"first\"},"
         "{\"index\":1,\"occurrence_id\":\"second\"}]}");
    push("{\"ok\":true}");
    const ush_access_node *button = draw(false);
    CHECK(button && !strcmp(button->name, "Add recommended tracks") && button->actions);
    gishur_box vp, row;
    CHECK(mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &vp));
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE + 16, &row));
    CHECK(ui->last_table_total_rows == 2 && ui->vis_row_count == 2);
    CHECK(button->y >= row.y + row.height && button->y < row.y + row.height + 8);
    CHECK(fabs(button->x + button->width * 0.5 - vp.x - vp.width * 0.5) < 1);
    wheel(vp, -1);
    key(SDLK_END, SDL_KMOD_NONE);
    CHECK(ui->focused_row == 1);
    expect_more(0, false);
    CHECK(!mzt_access_action(ui, ipc, NULL, tree, &(ush_access_request){
        .op="act.activate", .node=button->id, .revision=tree->revision}));
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    uint64_t id = expect_more(1, false);
    /* While loading more tracks, inline skeleton rows appear with one "Loading tracks" status node and no disabled button. */
    button = draw(false);
    CHECK(!button);
    bool found_loading_status = false;
    for (size_t i = 0; i < tree->count; ++i) {
        if (!strcmp(tree->nodes[i].role, "status") && !strcmp(tree->nodes[i].name, "Loading tracks")) {
            found_loading_status = true;
        }
    }
    CHECK(found_loading_status);
    reply(id, "\"ok\":false,\"error\":\"fixture error\"");
    button = draw(false);
    CHECK(button && button->actions && !strcmp(button->name, "Retry"));
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    reply(expect_more(1, false), "\"ok\":true,\"loading\":true");
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":3,\"queue_revision\":2,"
         "\"dynamic_queue_loading\":false,\"dynamic_queue_has_more\":true,\"queue_continuation_kind\":\"finite\"}");
    /* Healthy idle finite Queue reserves inline skeleton rows and hides the clickable footer button. */
    CHECK(!draw(false));
    expect_more(0, false);
    wheel(vp, 1);
    expect_more(0, false);
    wheel(vp, -1);
    wheel(vp, -1);
    reply(expect_more(1, true), "\"ok\":true,\"loading\":true");
    /* Healthy loading finite Queue shows inline skeleton rows without a clickable button. */
    CHECK(!draw(false));
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":4,\"queue_revision\":3,\"dynamic_queue_loading\":false}");
    reply(expect_more(1, true), "\"ok\":true,\"loading\":true");
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":5,\"queue_revision\":4,\"dynamic_queue_loading\":false}");
    expect_more(0, false);
    ui->layout.show_right_sidebar = ui->layout.show_right_queue = true;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->lib_focus_panel = MZT_LP_QUEUE;
    CHECK(!draw(true));
    vp = ui->rs_queue_vp;
    expect_more(0, false);
    wheel(vp, -1);
    reply(expect_more(1, true), "\"ok\":false,\"error\":\"fixture error\"");
    wheel(vp, -1);
    expect_more(0, false);
    /* Blocked finite Queue exposes a clickable Retry recovery button alongside error text. */
    button = draw(true);
    CHECK(button && button->actions && !strcmp(button->name, "Retry"));
    CHECK(button->x >= vp.x && button->x + button->width <= vp.x + vp.width + 1);
    CHECK(button->y >= vp.y + 5.0f * (float)mzt_rs_queue_row_height(ui));
    key(SDLK_RETURN, SDL_KMOD_CTRL);
    reply(expect_more(1, false), "\"ok\":true,\"loading\":true");
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":100,\"queue_revision\":5,"
         "\"dynamic_queue_loading\":false,\"queue_continuation_kind\":\"generated\",\"status\":{\"autoplay\":true}}");
    CHECK(!draw(true));
    key(SDLK_END, SDL_KMOD_NONE);
    button = draw(true);
    CHECK(button && !strcmp(button->name, "Add recommended tracks"));
    wheel(vp, -1);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_continuation_kind\":\"unknown\"}");
    wheel(vp, -1);
    key(SDLK_END, SDL_KMOD_NONE);
    expect_more(0, false);
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    CHECK(!draw(false));
    key(SDLK_END, SDL_KMOD_NONE);
    button = draw(false);
    CHECK(button && !strcmp(button->name, "Add recommended tracks") &&
          ui->focused_row == 99 && ui->last_table_total_rows == 100);
    expect_more(0, false);
    ui->queue_scroll_y -= QUEUE_FOOTER_H * 0.5;
    button = draw(false);
    CHECK(button && button->height > 0 && button->height < 24);
    CHECK(mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &vp));
    CHECK(button->y + button->height <= vp.y + vp.height);
    CHECK(!mzt_access_action(ui, ipc, NULL, tree, &(ush_access_request){
        .op="act.activate", .node=button->id, .revision=tree->revision}));
    id = expect_more(1, false);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":101,\"queue_revision\":6,"
         "\"status\":{\"queue_source\":{\"id\":\"b\"},\"queue_continuation_kind\":\"finite\"}}");
    reply(id, "\"ok\":true,\"loading\":true,\"status\":{\"queue_revision\":5,\"queue_source\":{\"id\":\"a\"}}");
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    CHECK(!mzt_queue_busy(st) && st->queue_revision == 6 && !strcmp(st->queue_session_id, "b"));
    expect_more(0, false);
    /* Tier C finite Queue wider lookahead (1.75 viewports): scrolling to ~1.4 viewports before last real row triggers paging. */
    CHECK(!draw(false));
    ui->queue_scroll_y = fmax(0.0, ui->last_list_real_max_scroll - ui->last_list_viewport_h * 1.4);
    (void)draw(false);
    CHECK(mzt_ui_find_node_box(ui, ID_LIST_VIEWPORT, &vp));
    wheel(vp, -1);
    id = expect_more(1, true);
    wheel(vp, 1);
    reply(id, "\"ok\":true,\"loading\":true");
    double anchor = ui->queue_scroll_y;
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":102,\"queue_revision\":7,\"dynamic_queue_loading\":false}");
    (void)draw(false);
    CHECK(ui->queue_scroll_y == anchor);
    expect_more(0, false);
    key(SDLK_END, SDL_KMOD_NONE);
    reply(expect_more(1, true), "\"ok\":true,\"loading\":true");
    umber_frame resized;
    CHECK(mzt_ui_build_frame(ui, 1280, 655, st, renderer, &resized));
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":103,\"queue_revision\":8,\"dynamic_queue_loading\":false}");
    expect_more(0, false);
    (void)draw(false);
    expect_more(0, false);
    key(SDLK_END, SDL_KMOD_NONE);
    reply(expect_more(1, true), "\"ok\":true,\"has_more\":false,\"queue_can_generate\":true,"
          "\"queue_continuation_kind\":\"none\",\"loading\":false");
    button = draw(false);
    CHECK(button && !strcmp(button->name, "Add recommended tracks"));
    key(SDLK_END, SDL_KMOD_NONE);
    expect_more(0, false);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_can_generate\":false}");
    CHECK(!draw(false));

    /* Generic Queue Autoplay separator: O(1) mapping, non-playable, keyboard skip, muted middle dot. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":4,\"queue_revision\":9,"
         "\"queue_autoplay_source\":\"Example Service\",\"queue_can_generate\":true,"
         "\"status\":{\"queue\":{\"queue_autoplay_source\":\"Example Service\"}}}");
    push("{\"ok\":true,\"revision\":9,\"offset\":0,\"total\":4,\"tracks\":["
         "{\"index\":0,\"occurrence_id\":\"m0\",\"title\":\"Manual 1\",\"is_generated\":false},"
         "{\"index\":1,\"occurrence_id\":\"m1\",\"title\":\"Manual 2\",\"is_generated\":false},"
         "{\"index\":2,\"occurrence_id\":\"g0\",\"title\":\"Rec 1\",\"is_generated\":true},"
         "{\"index\":3,\"occurrence_id\":\"g1\",\"title\":\"Rec 2\",\"is_generated\":true}]}");
    ui->queue_scroll_y = 0.0;
    umber_frame sep_frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(ui->last_table_total_rows == 4 && ui->vis_row_count == 5);
    CHECK(!ui->vis_rows[0].is_separator && ui->vis_rows[0].global_index == 0);
    CHECK(!ui->vis_rows[1].is_separator && ui->vis_rows[1].global_index == 1);
    CHECK(ui->vis_rows[2].is_separator && ui->vis_rows[2].global_index == -1);
    CHECK(!ui->vis_rows[3].is_separator && ui->vis_rows[3].global_index == 2);
    CHECK(!ui->vis_rows[4].is_separator && ui->vis_rows[4].global_index == 3);
    /* Verify middle dot is emitted in a separate draw call with lower alpha than "Autoplay". */
    uint32_t ap_alpha = 0U, dot_alpha = 255U, src_alpha = 0U;
    for (uint32_t k = 0U; k < sep_frame.count; ++k) {
        const umber_command *cmd = &sep_frame.commands[k];
        if (cmd->kind != UMBER_TEXT || !cmd->text) continue;
        if (cmd->length == 8U && memcmp(cmd->text, "Autoplay", 8U) == 0) ap_alpha = (cmd->colour >> 24) & 0xFFU;
        if (cmd->length == 4U && memcmp(cmd->text, " \xC2\xB7 ", 4U) == 0) dot_alpha = (cmd->colour >> 24) & 0xFFU;
        if (cmd->length == 15U && memcmp(cmd->text, "Example Service", 15U) == 0) src_alpha = (cmd->colour >> 24) & 0xFFU;
    }
    CHECK(ap_alpha > 0U && src_alpha == ap_alpha && dot_alpha > 0U && dot_alpha < ap_alpha);
    /* Accessibility exposes non-interactive separator node. */
    tree = mzt_access_build(accessibility, ui, st, 1280, 640, true);
    CHECK(tree);
    bool found_sep = false;
    for (size_t i = 0; i < tree->count; ++i) {
        if (!strcmp(tree->nodes[i].role, "separator") &&
            !strcmp(tree->nodes[i].name, "Autoplay \xC2\xB7 Example Service")) {
            CHECK(tree->nodes[i].actions == 0U);
            found_sep = true;
        }
    }
    CHECK(found_sep);
    /* Keyboard navigation skips separator seamlessly in both directions. */
    mzt_sel_set_single(ui, 1);
    CHECK(ui->focused_row == 1);
    key(SDLK_DOWN, SDL_KMOD_NONE);
    CHECK(ui->focused_row == 2);
    key(SDLK_UP, SDL_KMOD_NONE);
    CHECK(ui->focused_row == 1);
    key(SDLK_END, SDL_KMOD_NONE);
    CHECK(ui->focused_row == 3);
    /* Clicking the separator row does not select or change focus. */
    gishur_box sep_box;
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE + 2ULL * 16ULL, &sep_box));
    SDL_Event click_sep = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                      .clicks = 2, .x = sep_box.x + 12.0f, .y = sep_box.y + sep_box.height * 0.5f}};
    (void)mzt_ui_handle_event(ui, &click_sep, ipc, NULL);
    CHECK(ui->focused_row == 3);

    /* Workstream 3a: >512-row queue exact separator via queue_generated_start_index outside loaded slice. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":800,\"queue_revision\":10,"
         "\"status\":{\"queue\":{\"queue_generated_start_index\":600,\"queue_autoplay_source\":\"Radio\"}}}");
    push("{\"ok\":true,\"revision\":10,\"offset\":0,\"total\":800,\"sliced\":true,\"queue_generated_start_index\":600,"
         "\"tracks\":["
         "{\"index\":0,\"occurrence_id\":\"s0\",\"title\":\"M0\",\"is_generated\":false},"
         "{\"index\":1,\"occurrence_id\":\"s1\",\"title\":\"M1\",\"is_generated\":false}]}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(st->queue_generated_start_index == 600);
    CHECK(mzt_queue_sep_row(ui, st) == 600);
    CHECK(mzt_queue_visual_total(ui, st) == 801);
    /* Slice strictly above the boundary still keeps exact separator at 600. */
    push("{\"ok\":true,\"revision\":10,\"offset\":700,\"total\":800,\"sliced\":true,\"queue_generated_start_index\":600,"
         "\"tracks\":["
         "{\"index\":700,\"occurrence_id\":\"g700\",\"title\":\"G700\",\"is_generated\":true},"
         "{\"index\":701,\"occurrence_id\":\"g701\",\"title\":\"G701\",\"is_generated\":true}]}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(mzt_queue_sep_row(ui, st) == 600);
    /* Server clearing boundary (-1) clears separator even when slice doesn't cover full queue. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":800,\"queue_revision\":11,"
         "\"status\":{\"queue\":{\"queue_generated_start_index\":-1}}}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(st->queue_generated_start_index == -1);
    CHECK(mzt_queue_sep_row(ui, st) == -1);

    /* Workstream 3b (1b): Right-click "Hide separator" in Main Queue and Right Sidebar Queue. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":4,\"queue_revision\":12,"
         "\"status\":{\"queue_source\":{\"id\":\"sess-sep\"},\"queue\":{\"queue_generated_start_index\":2}}}");
    push("{\"ok\":true,\"revision\":12,\"offset\":0,\"total\":4,\"queue_generated_start_index\":2,\"tracks\":["
         "{\"index\":0,\"occurrence_id\":\"m0\",\"title\":\"Manual 1\",\"is_generated\":false},"
         "{\"index\":1,\"occurrence_id\":\"m1\",\"title\":\"Manual 2\",\"is_generated\":false},"
         "{\"index\":2,\"occurrence_id\":\"g0\",\"title\":\"Rec 1\",\"is_generated\":true},"
         "{\"index\":3,\"occurrence_id\":\"g1\",\"title\":\"Rec 2\",\"is_generated\":true}]}");
    ui->queue_scroll_y = 0.0;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(mzt_queue_sep_row(ui, st) == 2 && ui->vis_row_count == 5 && ui->vis_rows[2].is_separator);
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE + 2ULL * 16ULL, &sep_box));
    CHECK(mzt_ui_open_context_menu_at(ui, sep_box.x + 12.0f, sep_box.y + sep_box.height * 0.5f, st));
    CHECK(ui->ctx_menu.open && ui->ctx_menu.count == 1 && !strcmp(ui->ctx_menu.items[0].label, "Hide separator"));
    CHECK(mzt_ui_invoke_ctx_action(ui, 0, ipc, NULL));
    CHECK(mzt_queue_sep_row(ui, st) == -1);
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(ui->vis_row_count == 4 && !ui->vis_rows[2].is_separator && ui->vis_rows[2].global_index == 2);
    /* Detour provenance (is_generated) remains intact behind the scenes. */
    CHECK(st->queue_items[2].is_generated && st->queue_items[3].is_generated);
    /* Play Next insertion above boundary keeps generated_count (5 - 3 == 2) unchanged -> stays hidden. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":5,\"queue_revision\":13,"
         "\"status\":{\"queue_source\":{\"id\":\"sess-sep\"},\"queue\":{\"queue_generated_start_index\":3}}}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(mzt_queue_sep_row(ui, st) == -1);
    /* New Autoplay batch increases generated_count (7 - 3 == 4 > 2) -> separator re-appears. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":7,\"queue_revision\":14,"
         "\"status\":{\"queue_source\":{\"id\":\"sess-sep\"},\"queue\":{\"queue_generated_start_index\":3}}}");
    push("{\"ok\":true,\"revision\":14,\"offset\":0,\"total\":7,\"queue_generated_start_index\":3,\"tracks\":["
         "{\"index\":0,\"occurrence_id\":\"m0\",\"title\":\"M0\",\"is_generated\":false},"
         "{\"index\":1,\"occurrence_id\":\"m1\",\"title\":\"M1\",\"is_generated\":false},"
         "{\"index\":2,\"occurrence_id\":\"m2\",\"title\":\"M2\",\"is_generated\":false},"
         "{\"index\":3,\"occurrence_id\":\"g0\",\"title\":\"G0\",\"is_generated\":true},"
         "{\"index\":4,\"occurrence_id\":\"g1\",\"title\":\"G1\",\"is_generated\":true},"
         "{\"index\":5,\"occurrence_id\":\"g2\",\"title\":\"G2\",\"is_generated\":true},"
         "{\"index\":6,\"occurrence_id\":\"g3\",\"title\":\"G3\",\"is_generated\":true}]}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(mzt_queue_sep_row(ui, st) == 3);
    /* Right Sidebar Queue separator right-click opens "Hide separator" and does not trigger rs_queue_start_action. */
    ui->layout.show_right_sidebar = ui->layout.show_right_queue = true;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->rs_queue_scroll_y = 0.0;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(ui->vis_rs_row_count > 3 && ui->vis_rs_rows[3].is_separator);
    gishur_box rs_sep_box;
    CHECK(mzt_ui_find_node_box(ui, ID_RS_QUEUE_ROW_BASE + 3ULL, &rs_sep_box));
    CHECK(mzt_ui_open_context_menu_at(ui, rs_sep_box.x + 12.0f, rs_sep_box.y + rs_sep_box.height * 0.5f, st));
    CHECK(ui->ctx_menu.open && ui->ctx_menu.rs_queue && ui->ctx_menu.count == 1 &&
          !strcmp(ui->ctx_menu.items[0].label, "Hide separator"));
    CHECK(mzt_ui_invoke_ctx_action(ui, 0, ipc, NULL));
    CHECK(ui->rs_queue_action == NULL && mzt_queue_sep_row(ui, st) == -1);
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(ui->vis_rs_row_count == 7 && !ui->vis_rs_rows[3].is_separator);
    /* Queue session change un-hides the separator automatically. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":7,\"queue_revision\":15,"
         "\"status\":{\"queue_source\":{\"id\":\"sess-sep-2\"},\"queue\":{\"queue_generated_start_index\":3}}}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(mzt_queue_sep_row(ui, st) == 3);

    /* Run-keyed 1b separator dismissal: stays hidden across edits on same queue_autoplay_run,
     * and automatically re-appears when queue_autoplay_run changes to a new run ID. */
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":4,\"queue_revision\":16,"
         "\"queue_autoplay_run\":\"run_alpha\","
         "\"status\":{\"queue_source\":{\"id\":\"sess-run\"},\"queue\":{\"queue_generated_start_index\":2,\"queue_autoplay_run\":\"run_alpha\"}}}");
    push("{\"ok\":true,\"revision\":16,\"offset\":0,\"total\":4,\"queue_generated_start_index\":2,\"queue_autoplay_run\":\"run_alpha\",\"tracks\":["
         "{\"index\":0,\"occurrence_id\":\"rm0\",\"title\":\"M0\",\"is_generated\":false},"
         "{\"index\":1,\"occurrence_id\":\"rm1\",\"title\":\"M1\",\"is_generated\":false},"
         "{\"index\":2,\"occurrence_id\":\"rg0\",\"title\":\"G0\",\"is_generated\":true},"
         "{\"index\":3,\"occurrence_id\":\"rg1\",\"title\":\"G1\",\"is_generated\":true}]}");
    ui->queue_scroll_y = 0.0;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(!strcmp(st->queue_autoplay_run, "run_alpha") && mzt_queue_sep_row(ui, st) == 2);
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE + 2ULL * 16ULL, &sep_box));
    CHECK(mzt_ui_open_context_menu_at(ui, sep_box.x + 12.0f, sep_box.y + sep_box.height * 0.5f, st));
    CHECK(mzt_ui_invoke_ctx_action(ui, 0, ipc, NULL));
    CHECK(ui->queue_sep_hidden && !strcmp(ui->queue_sep_hidden_run, "run_alpha") && mzt_queue_sep_row(ui, st) == -1);
    /* Reorders/additions within the same run ID stay hidden even if generated tail count grows. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":8,\"queue_revision\":17,"
         "\"queue_autoplay_run\":\"run_alpha\","
         "\"status\":{\"queue_source\":{\"id\":\"sess-run\"},\"queue\":{\"queue_generated_start_index\":3,\"queue_autoplay_run\":\"run_alpha\"}}}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(ui->queue_sep_hidden && mzt_queue_sep_row(ui, st) == -1);
    /* New Autoplay run ID re-shows the separator even when boundary and tail count are unchanged. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":8,\"queue_revision\":18,"
         "\"queue_autoplay_run\":\"run_beta\","
         "\"status\":{\"queue_source\":{\"id\":\"sess-run\"},\"queue\":{\"queue_generated_start_index\":3,\"queue_autoplay_run\":\"run_beta\"}}}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &sep_frame));
    CHECK(!strcmp(st->queue_autoplay_run, "run_beta") && !ui->queue_sep_hidden && mzt_queue_sep_row(ui, st) == 3);

    /* Draft 5 comment/1 buffer safety (2a): exact 65,536-byte UTF-8 round-trip + WRITER-NO-TRUNCATED-SUPERSEDE. */
    {
        static const char utf8_unit[] = "Am\xC3\xA9lie \xE9\x9F\xB3 "; /* 12 bytes valid UTF-8 */
        const size_t unit_len = sizeof(utf8_unit) - 1U;
        char *comment_64k = (char *)malloc(MZT_COMMENT_MAX_BYTES + 1U);
        CHECK(comment_64k != NULL);
        size_t pos = 0U;
        while (pos + unit_len <= MZT_COMMENT_MAX_BYTES) {
            memcpy(comment_64k + pos, utf8_unit, unit_len);
            pos += unit_len;
        }
        while (pos < MZT_COMMENT_MAX_BYTES) comment_64k[pos++] = '!';
        comment_64k[MZT_COMMENT_MAX_BYTES] = '\0';
        CHECK(strlen(comment_64k) == MZT_COMMENT_MAX_BYTES);

        /* 1) Playlist summary 65,536-byte UTF-8 comment round-trip. */
        free(drain_wire_alloc());
        CHECK(mzt_ipc_fetch_playlists(ipc));
        char *w_pl = drain_wire_alloc();
        mzt_json *req_pl = find_wire_command(w_pl, "playlists-list");
        CHECK(req_pl != NULL);
        uint64_t pl_rid = mzt_json_u64(mzt_json_get(req_pl, "request_id"), 0U);
        CHECK(pl_rid != 0ULL);
        mzt_json_free(req_pl);
        free(w_pl);

        size_t qcap = MZT_COMMENT_MAX_BYTES * 2U + 16U;
        char *quoted_64k = (char *)malloc(qcap);
        CHECK(quoted_64k != NULL);
        size_t qlen = mzt_json_quote(comment_64k, quoted_64k, qcap);
        CHECK(qlen > MZT_COMMENT_MAX_BYTES);

        size_t resp_cap = qlen + 512U;
        char *resp_buf = (char *)malloc(resp_cap);
        CHECK(resp_buf != NULL);
        int rn = snprintf(resp_buf, resp_cap,
                          "{\"request_id\":%llu,\"ok\":true,\"playlists\":[{\"id\":701,\"core_id\":\"pl_64k\","
                          "\"is_core\":true,\"name\":\"Draft5 64K\",\"comment\":%s,\"track_count\":1}]}",
                          (unsigned long long)pl_rid, quoted_64k);
        CHECK(rn > 0 && (size_t)rn < resp_cap);
        push_large(resp_buf, (size_t)rn);
        CHECK(st->playlist_count == 1U);
        CHECK(!st->playlists[0].comment_truncated);
        CHECK(st->playlists[0].comment != NULL && strlen(st->playlists[0].comment) == MZT_COMMENT_MAX_BYTES);
        CHECK(memcmp(st->playlists[0].comment, comment_64k, MZT_COMMENT_MAX_BYTES) == 0);

        mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EDIT_COMMENT, &st->playlists[0], NULL, NULL, ipc, NULL);
        CHECK(ui->dlg.active == MZT_DLG_PLAYLIST_ACTION && !ui->dlg.comment_truncated);
        CHECK(ui->dlg.inputs[0].len == MZT_COMMENT_MAX_BYTES);
        CHECK(memcmp(p6_text_input_text(&ui->dlg.inputs[0]), comment_64k, MZT_COMMENT_MAX_BYTES) == 0);
        umber_frame cframe;
        CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &cframe));
        free(drain_wire_alloc());
        key(SDLK_RETURN, SDL_KMOD_NONE);
        CHECK(ui->dlg.active == MZT_DLG_NONE);
        char *w_edit_pl = drain_wire_alloc();
        mzt_json *cmd_edit_pl = find_wire_command(w_edit_pl, "playlist-edit-comment");
        CHECK(cmd_edit_pl != NULL);
        const mzt_json *pl_args = mzt_json_get(cmd_edit_pl, "args");
        const mzt_json *pl_cnode = mzt_json_get(pl_args, "comment");
        CHECK(mzt_json_len(pl_cnode) == MZT_COMMENT_MAX_BYTES);
        CHECK(memcmp(mzt_json_str(pl_cnode, ""), comment_64k, MZT_COMMENT_MAX_BYTES) == 0);
        mzt_json_free(cmd_edit_pl);
        free(w_edit_pl);

        /* 2) Playlist item 65,536-byte UTF-8 comment round-trip. */
        CHECK(mzt_ipc_fetch_playlist_tracks(ipc, 701, "pl_64k", 0, 0));
        char *w_pt = drain_wire_alloc();
        mzt_json *req_pt = find_wire_command(w_pt, "playlist-tracks");
        CHECK(req_pt != NULL);
        uint64_t pt_rid = mzt_json_u64(mzt_json_get(req_pt, "request_id"), 0U);
        CHECK(pt_rid != 0ULL);
        mzt_json_free(req_pt);
        free(w_pt);

        rn = snprintf(resp_buf, resp_cap,
                      "{\"request_id\":%llu,\"ok\":true,\"items\":[{\"item_id\":91,\"ordinal\":0,"
                      "\"occurrence_id\":\"occ_64k\",\"status\":\"matched\",\"comment\":%s,"
                      "\"track\":{\"path\":\"/music/64k.flac\",\"title\":\"Big Comment\"}}]}",
                      (unsigned long long)pt_rid, quoted_64k);
        CHECK(rn > 0 && (size_t)rn < resp_cap);
        push_large(resp_buf, (size_t)rn);
        CHECK(st->playlist_track_count == 1U);
        CHECK(!st->playlist_tracks[0].comment_truncated);
        CHECK(st->playlist_tracks[0].comment != NULL && strlen(st->playlist_tracks[0].comment) == MZT_COMMENT_MAX_BYTES);
        CHECK(memcmp(st->playlist_tracks[0].comment, comment_64k, MZT_COMMENT_MAX_BYTES) == 0);

        mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EDIT_COMMENT, &st->playlists[0],
                                         &st->playlist_tracks[0], NULL, ipc, NULL);
        CHECK(ui->dlg.active == MZT_DLG_PLAYLIST_ACTION && !ui->dlg.comment_truncated);
        CHECK(ui->dlg.inputs[0].len == MZT_COMMENT_MAX_BYTES);
        CHECK(memcmp(p6_text_input_text(&ui->dlg.inputs[0]), comment_64k, MZT_COMMENT_MAX_BYTES) == 0);
        free(drain_wire_alloc());
        key(SDLK_RETURN, SDL_KMOD_NONE);
        CHECK(ui->dlg.active == MZT_DLG_NONE);
        char *w_edit_it = drain_wire_alloc();
        mzt_json *cmd_edit_it = find_wire_command(w_edit_it, "playlist-edit-comment");
        CHECK(cmd_edit_it != NULL);
        const mzt_json *it_args = mzt_json_get(cmd_edit_it, "args");
        CHECK(!strcmp(mzt_json_str(mzt_json_get(it_args, "occurrence_id"), ""), "occ_64k"));
        const mzt_json *it_cnode = mzt_json_get(it_args, "comment");
        CHECK(mzt_json_len(it_cnode) == MZT_COMMENT_MAX_BYTES);
        CHECK(memcmp(mzt_json_str(it_cnode, ""), comment_64k, MZT_COMMENT_MAX_BYTES) == 0);
        mzt_json_free(cmd_edit_it);
        free(w_edit_it);

        /* 3) Oversized (100,000-byte) comment sets comment_truncated and refuses save-back (WRITER-NO-TRUNCATED-SUPERSEDE). */
        const size_t over_len = 100000U;
        char *comment_over = (char *)malloc(over_len + 1U);
        CHECK(comment_over != NULL);
        pos = 0U;
        while (pos + unit_len <= over_len) {
            memcpy(comment_over + pos, utf8_unit, unit_len);
            pos += unit_len;
        }
        while (pos < over_len) comment_over[pos++] = 'Z';
        comment_over[over_len] = '\0';

        size_t oqcap = over_len * 2U + 16U;
        char *quoted_over = (char *)malloc(oqcap);
        CHECK(quoted_over != NULL);
        size_t oqlen = mzt_json_quote(comment_over, quoted_over, oqcap);
        CHECK(oqlen > over_len);

        CHECK(mzt_ipc_fetch_playlist_tracks(ipc, 701, "pl_64k", 0, 0));
        char *w_ov = drain_wire_alloc();
        mzt_json *req_ov = find_wire_command(w_ov, "playlist-tracks");
        CHECK(req_ov != NULL);
        uint64_t ov_rid = mzt_json_u64(mzt_json_get(req_ov, "request_id"), 0U);
        CHECK(ov_rid != 0ULL);
        mzt_json_free(req_ov);
        free(w_ov);

        size_t ov_resp_cap = oqlen + 512U;
        char *ov_resp = (char *)malloc(ov_resp_cap);
        CHECK(ov_resp != NULL);
        rn = snprintf(ov_resp, ov_resp_cap,
                      "{\"request_id\":%llu,\"ok\":true,\"items\":[{\"item_id\":92,\"ordinal\":0,"
                      "\"occurrence_id\":\"occ_over\",\"status\":\"matched\",\"comment\":%s,"
                      "\"track\":{\"path\":\"/music/over.flac\",\"title\":\"Oversized Comment\"}}]}",
                      (unsigned long long)ov_rid, quoted_over);
        CHECK(rn > 0 && (size_t)rn < ov_resp_cap);
        push_large(ov_resp, (size_t)rn);
        CHECK(st->playlist_track_count == 1U);
        CHECK(st->playlist_tracks[0].comment_truncated);
        CHECK(st->playlist_tracks[0].comment != NULL);
        size_t trunc_len = strlen(st->playlist_tracks[0].comment);
        CHECK(trunc_len > 0U && trunc_len <= MZT_COMMENT_MAX_BYTES);
        CHECK(p6_utf8_validate_single_line(st->playlist_tracks[0].comment, trunc_len) == P6_OK);

        mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EDIT_COMMENT, &st->playlists[0],
                                         &st->playlist_tracks[0], NULL, ipc, NULL);
        CHECK(ui->dlg.active == MZT_DLG_PLAYLIST_ACTION && ui->dlg.comment_truncated);
        CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &cframe));
        CHECK(frame_has_text(&cframe, "Comment cannot be edited here without altering its text."));
        CHECK(!frame_has_text(&cframe, "\xE2\x80\x94"));
        gishur_box save_box = {0}, clear_box = {0};
        bool save_disabled = false, found_clear = false;
        for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
            const mzt_dlg_hit *h = &ui->dlg.hits[hi];
            if (h->control == MZT_DHIT_BTN && !strcmp(h->label, "Save")) {
                save_box = h->rect;
                save_disabled = (h->kind == MZT_DHIT_NONE);
            }
            if (h->kind == MZT_DHIT_BTN && !strcmp(h->label, "Clear comment")) {
                clear_box = h->rect;
                found_clear = true;
            }
        }
        CHECK(save_disabled && found_clear);
        free(drain_wire_alloc());
        /* Clicking disabled Save or pressing Return sends ZERO playlist-edit-comment mutations. */
        SDL_Event click_save = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                           .clicks = 1, .x = save_box.x + 12.0f, .y = save_box.y + 12.0f}};
        (void)mzt_ui_handle_event(ui, &click_save, ipc, NULL);
        key(SDLK_RETURN, SDL_KMOD_NONE);
        CHECK(ui->dlg.active == MZT_DLG_PLAYLIST_ACTION && ui->dlg.comment_truncated);
        char *w_refused = drain_wire_alloc();
        CHECK(find_wire_command(w_refused, "playlist-edit-comment") == NULL);
        free(w_refused);
        /* Explicit Clear comment is allowed and sends an empty string, never truncated text. */
        SDL_Event click_clear = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                            .clicks = 1, .x = clear_box.x + 12.0f, .y = clear_box.y + 12.0f}};
        (void)mzt_ui_handle_event(ui, &click_clear, ipc, NULL);
        CHECK(ui->dlg.active == MZT_DLG_NONE);
        char *w_clear = drain_wire_alloc();
        mzt_json *cmd_clear = find_wire_command(w_clear, "playlist-edit-comment");
        CHECK(cmd_clear != NULL);
        const mzt_json *clr_args = mzt_json_get(cmd_clear, "args");
        CHECK(!strcmp(mzt_json_str(mzt_json_get(clr_args, "occurrence_id"), ""), "occ_over"));
        CHECK(!strcmp(mzt_json_str(mzt_json_get(clr_args, "comment"), "nonempty"), ""));
        mzt_json_free(cmd_clear);
        free(w_clear);

        /* 4) Multi-line and tab comments fail single-line exact round-trip check (WRITER-NO-TRUNCATED-SUPERSEDE). */
        const char *const uneditable_comments[2] = { "line 1\nline 2", "a\tb" };
        const char *const uneditable_occs[2] = { "occ_multiline", "occ_tab" };
        for (int ui_case = 0; ui_case < 2; ++ui_case) {
            char q_unedit[128];
            size_t q_unedit_len = mzt_json_quote(uneditable_comments[ui_case], q_unedit, sizeof(q_unedit));
            CHECK(q_unedit_len > 0U && q_unedit_len < sizeof(q_unedit));
            CHECK(mzt_ipc_fetch_playlist_tracks(ipc, 701, "pl_64k", 0, 0));
            char *w_un = drain_wire_alloc();
            mzt_json *req_un = find_wire_command(w_un, "playlist-tracks");
            CHECK(req_un != NULL);
            uint64_t un_rid = mzt_json_u64(mzt_json_get(req_un, "request_id"), 0U);
            CHECK(un_rid != 0ULL);
            mzt_json_free(req_un);
            free(w_un);

            char un_resp[512];
            int un_rn = snprintf(un_resp, sizeof(un_resp),
                                 "{\"request_id\":%llu,\"ok\":true,\"items\":[{\"item_id\":%d,\"ordinal\":0,"
                                 "\"occurrence_id\":\"%s\",\"status\":\"matched\",\"comment\":%s,"
                                 "\"track\":{\"path\":\"/music/unedit.flac\",\"title\":\"Uneditable Comment\"}}]}",
                                 (unsigned long long)un_rid, 93 + ui_case, uneditable_occs[ui_case], q_unedit);
            CHECK(un_rn > 0 && (size_t)un_rn < sizeof(un_resp));
            push_large(un_resp, (size_t)un_rn);
            CHECK(st->playlist_track_count == 1U);
            CHECK(!st->playlist_tracks[0].comment_truncated);
            CHECK(st->playlist_tracks[0].comment != NULL &&
                  strcmp(st->playlist_tracks[0].comment, uneditable_comments[ui_case]) == 0);

            mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EDIT_COMMENT, &st->playlists[0],
                                             &st->playlist_tracks[0], NULL, ipc, NULL);
            CHECK(ui->dlg.active == MZT_DLG_PLAYLIST_ACTION && ui->dlg.comment_truncated);
            CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &cframe));
            CHECK(frame_has_text(&cframe, "Comment cannot be edited here without altering its text."));
            CHECK(!frame_has_text(&cframe, "\xE2\x80\x94"));
            gishur_box un_save_box = {0}, un_clear_box = {0};
            bool un_save_disabled = false, un_found_clear = false;
            for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
                const mzt_dlg_hit *h = &ui->dlg.hits[hi];
                if (h->control == MZT_DHIT_BTN && !strcmp(h->label, "Save")) {
                    un_save_box = h->rect;
                    un_save_disabled = (h->kind == MZT_DHIT_NONE);
                }
                if (h->kind == MZT_DHIT_BTN && !strcmp(h->label, "Clear comment")) {
                    un_clear_box = h->rect;
                    un_found_clear = true;
                }
            }
            CHECK(un_save_disabled && un_found_clear);
            free(drain_wire_alloc());
            SDL_Event click_un_save = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                                  .clicks = 1, .x = un_save_box.x + 12.0f, .y = un_save_box.y + 12.0f}};
            (void)mzt_ui_handle_event(ui, &click_un_save, ipc, NULL);
            key(SDLK_RETURN, SDL_KMOD_NONE);
            CHECK(ui->dlg.active == MZT_DLG_PLAYLIST_ACTION && ui->dlg.comment_truncated);
            char *w_un_refused = drain_wire_alloc();
            CHECK(find_wire_command(w_un_refused, "playlist-edit-comment") == NULL);
            free(w_un_refused);
            SDL_Event click_un_clear = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                                   .clicks = 1, .x = un_clear_box.x + 12.0f, .y = un_clear_box.y + 12.0f}};
            (void)mzt_ui_handle_event(ui, &click_un_clear, ipc, NULL);
            CHECK(ui->dlg.active == MZT_DLG_NONE);
            char *w_un_clear = drain_wire_alloc();
            mzt_json *cmd_un_clear = find_wire_command(w_un_clear, "playlist-edit-comment");
            CHECK(cmd_un_clear != NULL);
            const mzt_json *un_clr_args = mzt_json_get(cmd_un_clear, "args");
            CHECK(!strcmp(mzt_json_str(mzt_json_get(un_clr_args, "occurrence_id"), ""), uneditable_occs[ui_case]));
            CHECK(!strcmp(mzt_json_str(mzt_json_get(un_clr_args, "comment"), "nonempty"), ""));
            mzt_json_free(cmd_un_clear);
            free(w_un_clear);
        }

        free(ov_resp);
        free(quoted_over);
        free(comment_over);
        free(resp_buf);
        free(quoted_64k);
        free(comment_64k);
    }

    /* Multi-page playlists-list & playlist-tracks assembly: page boundaries, 64 KiB comments,
     * basis/reorder continuity, concurrent revision restart, and explicit incomplete-page failure. */
    {
        static const char basis_a[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        static const char basis_b[] = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
        char *pl_comments[3] = {NULL, NULL, NULL};
        char *pl_quoted[3] = {NULL, NULL, NULL};
        char *it_comments[3] = {NULL, NULL, NULL};
        char *it_quoted[3] = {NULL, NULL, NULL};
        const size_t qcap = MZT_COMMENT_MAX_BYTES * 2U + 64U;
        for (int idx = 0; idx < 3; ++idx) {
            pl_comments[idx] = (char *)malloc(MZT_COMMENT_MAX_BYTES + 1U);
            pl_quoted[idx] = (char *)malloc(qcap);
            it_comments[idx] = (char *)malloc(MZT_COMMENT_MAX_BYTES + 1U);
            it_quoted[idx] = (char *)malloc(qcap);
            CHECK(pl_comments[idx] != NULL && pl_quoted[idx] != NULL &&
                  it_comments[idx] != NULL && it_quoted[idx] != NULL);
            int pn = snprintf(pl_comments[idx], MZT_COMMENT_MAX_BYTES + 1U,
                              "Am\xC3\xA9lie playlist-page-%d \"quote\" \\slash\\ ", idx);
            CHECK(pn > 0 && (size_t)pn < MZT_COMMENT_MAX_BYTES);
            memset(pl_comments[idx] + pn, 'A' + idx, MZT_COMMENT_MAX_BYTES - (size_t)pn);
            pl_comments[idx][MZT_COMMENT_MAX_BYTES] = '\0';
            CHECK(mzt_json_quote(pl_comments[idx], pl_quoted[idx], qcap) > MZT_COMMENT_MAX_BYTES);

            int in = snprintf(it_comments[idx], MZT_COMMENT_MAX_BYTES + 1U,
                              "Am\xC3\xA9lie item-page-%d \"quote\" \\slash\\ ", idx);
            CHECK(in > 0 && (size_t)in < MZT_COMMENT_MAX_BYTES);
            memset(it_comments[idx] + in, 'a' + idx, MZT_COMMENT_MAX_BYTES - (size_t)in);
            it_comments[idx][MZT_COMMENT_MAX_BYTES] = '\0';
            CHECK(mzt_json_quote(it_comments[idx], it_quoted[idx], qcap) > MZT_COMMENT_MAX_BYTES);
        }

        const size_t page_cap = qcap + 1024U;
        char *page_buf = (char *)malloc(page_cap);
        CHECK(page_buf != NULL);

        /* 1) 3-page playlists-list assembly across page boundaries (no premature partial commit). */
        free(drain_wire_alloc());
        CHECK(mzt_ipc_fetch_playlists(ipc));
        uint64_t next_pl_rid = 0ULL;
        for (int p = 0; p < 3; ++p) {
            char *wire_p = drain_wire_alloc();
            mzt_json *req_p = find_wire_command(wire_p, "playlists-list");
            CHECK(req_p != NULL);
            const mzt_json *rargs = mzt_json_get(req_p, "args");
            CHECK(mzt_json_i64(mzt_json_get(rargs, "offset"), -1) == (int64_t)p);
            CHECK(mzt_json_i64(mzt_json_get(rargs, "limit"), -1) == 0);
            next_pl_rid = mzt_json_u64(mzt_json_get(req_p, "request_id"), 0ULL);
            CHECK(next_pl_rid != 0ULL);
            mzt_json_free(req_p);
            free(wire_p);

            int rn = snprintf(page_buf, page_cap,
                              "{\"request_id\":%llu,\"ok\":true,\"revision\":42,\"total_count\":3,"
                              "\"offset\":%d,\"limit\":0,\"has_more\":%s,\"playlists\":["
                              "{\"id\":%d,\"core_id\":\"pl_page_%d\",\"is_core\":true,"
                              "\"name\":\"Paged %d\",\"comment\":%s,\"track_count\":3}]}",
                              (unsigned long long)next_pl_rid, p, (p < 2 ? "true" : "false"),
                              801 + p, p, p, pl_quoted[p]);
            CHECK(rn > 0 && (size_t)rn < page_cap);
            push_large(page_buf, (size_t)rn);
            if (p < 2) {
                /* Earlier pages stay staged; state keeps the prior list instead of publishing a partial list. */
                CHECK(st->playlist_list_revision == 0ULL);
                CHECK(st->playlist_count == 1U && st->playlists[0].id == 701);
            }
        }
        CHECK(st->playlists_loaded && st->playlist_count == 3U && st->playlist_list_revision == 42ULL);
        for (int p = 0; p < 3; ++p) {
            CHECK(st->playlists[p].id == (int64_t)(801 + p));
            CHECK(!st->playlists[p].comment_truncated);
            CHECK(st->playlists[p].comment != NULL && strlen(st->playlists[p].comment) == MZT_COMMENT_MAX_BYTES);
            CHECK(memcmp(st->playlists[p].comment, pl_comments[p], MZT_COMMENT_MAX_BYTES) == 0);
        }
        /* Open Edit Playlist Comment on the entry from page 3 and verify exact 64 KiB round-trip. */
        mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EDIT_COMMENT, &st->playlists[2],
                                         NULL, NULL, ipc, NULL);
        CHECK(ui->dlg.active == MZT_DLG_PLAYLIST_ACTION && !ui->dlg.comment_truncated);
        CHECK(ui->dlg.inputs[0].len == MZT_COMMENT_MAX_BYTES);
        CHECK(memcmp(p6_text_input_text(&ui->dlg.inputs[0]), pl_comments[2], MZT_COMMENT_MAX_BYTES) == 0);
        mzt_dialogs_close(ui, NULL);

        /* 2) 3-page playlist-tracks assembly with basis, cross-page added_at ranks, and 64 KiB comments. */
        static const int64_t added_ts[3] = {300, 100, 200};
        free(drain_wire_alloc());
        CHECK(mzt_ipc_fetch_playlist_tracks(ipc, 803, "pl_page_2", 0, 0));
        for (int p = 0; p < 3; ++p) {
            char *wire_t = drain_wire_alloc();
            mzt_json *req_t = find_wire_command(wire_t, "playlist-tracks");
            CHECK(req_t != NULL);
            const mzt_json *rargs = mzt_json_get(req_t, "args");
            CHECK(!strcmp(mzt_json_str(mzt_json_get(rargs, "core_id"), ""), "pl_page_2"));
            CHECK(mzt_json_i64(mzt_json_get(rargs, "offset"), -1) == (int64_t)p);
            CHECK(mzt_json_i64(mzt_json_get(rargs, "limit"), -1) == 0);
            uint64_t rid_t = mzt_json_u64(mzt_json_get(req_t, "request_id"), 0ULL);
            CHECK(rid_t != 0ULL);
            mzt_json_free(req_t);
            free(wire_t);

            int rn = snprintf(page_buf, page_cap,
                              "{\"request_id\":%llu,\"ok\":true,\"revision\":42,\"total_count\":3,"
                              "\"offset\":%d,\"limit\":0,\"has_more\":%s,"
                              "\"playlist\":{\"id\":803,\"core_id\":\"pl_page_2\",\"name\":\"Paged 2\"},"
                              "\"playlist_basis\":\"%s\",\"items\":["
                              "{\"item_id\":%d,\"ordinal\":%d,\"added_at\":%lld,"
                              "\"occurrence_id\":\"occ_page_%d\",\"status\":\"matched\",\"comment\":%s,"
                              "\"track\":{\"path\":\"/music/page_%d.flac\",\"title\":\"Page %d\"}}]}",
                              (unsigned long long)rid_t, p, (p < 2 ? "true" : "false"),
                              basis_a, 901 + p, p, (long long)added_ts[p], p, it_quoted[p], p, p);
            CHECK(rn > 0 && (size_t)rn < page_cap);
            push_large(page_buf, (size_t)rn);
            if (p < 2) {
                CHECK(st->loaded_playlist_id != 803);
            }
        }
        CHECK(st->loaded_playlist_id == 803 && !strcmp(st->loaded_playlist_core_id, "pl_page_2"));
        CHECK(st->playlist_track_count == 3U && st->playlist_tracks_revision == 42ULL);
        CHECK(!strcmp(st->playlist_basis, basis_a));
        CHECK(st->playlist_tracks[1].added_rank == 0 && st->playlist_tracks[2].added_rank == 1 &&
              st->playlist_tracks[0].added_rank == 2);
        for (int p = 0; p < 3; ++p) {
            CHECK(!st->playlist_tracks[p].comment_truncated);
            CHECK(st->playlist_tracks[p].comment != NULL &&
                  strlen(st->playlist_tracks[p].comment) == MZT_COMMENT_MAX_BYTES);
            CHECK(memcmp(st->playlist_tracks[p].comment, it_comments[p], MZT_COMMENT_MAX_BYTES) == 0);
        }
        /* Open Edit Track Comment on the page-3 item and confirm exact 64 KiB body. */
        mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EDIT_COMMENT, &st->playlists[2],
                                         &st->playlist_tracks[2], NULL, ipc, NULL);
        CHECK(ui->dlg.active == MZT_DLG_PLAYLIST_ACTION && !ui->dlg.comment_truncated);
        CHECK(ui->dlg.inputs[0].len == MZT_COMMENT_MAX_BYTES);
        CHECK(memcmp(p6_text_input_text(&ui->dlg.inputs[0]), it_comments[2], MZT_COMMENT_MAX_BYTES) == 0);
        mzt_dialogs_close(ui, NULL);

        /* Guarded reorder works using the assembled multi-page basis and revision. */
        free(drain_wire_alloc());
        int move_order[3] = {2, 0, 1};
        CHECK(mzt_ipc_playlist_reorder_items(ipc, &st->playlists[2], move_order, 3U));
        char *wire_move = drain_wire_alloc();
        mzt_json *cmd_move = find_wire_command(wire_move, "playlist-move-items");
        CHECK(cmd_move != NULL);
        const mzt_json *margs = mzt_json_get(cmd_move, "args");
        CHECK(!strcmp(mzt_json_str(mzt_json_get(margs, "playlist_basis"), ""), basis_a));
        CHECK(mzt_json_i64(mzt_json_get(margs, "expected_playlist_revision"), 0) == 42);
        mzt_json_free(cmd_move);
        free(wire_move);

        /* 3) Concurrent revision/basis change mid-paging restarts cleanly from offset 0. */
        free(drain_wire_alloc());
        CHECK(mzt_ipc_fetch_playlist_tracks(ipc, 803, "pl_page_2", 0, 0));
        char *w_r0 = drain_wire_alloc();
        mzt_json *req_r0 = find_wire_command(w_r0, "playlist-tracks");
        CHECK(req_r0 != NULL);
        uint64_t rid_r0 = mzt_json_u64(mzt_json_get(req_r0, "request_id"), 0ULL);
        mzt_json_free(req_r0);
        free(w_r0);
        int rn_r0 = snprintf(page_buf, page_cap,
                             "{\"request_id\":%llu,\"ok\":true,\"revision\":42,\"total_count\":2,"
                             "\"offset\":0,\"limit\":0,\"has_more\":true,"
                             "\"playlist\":{\"id\":803,\"core_id\":\"pl_page_2\"},\"playlist_basis\":\"%s\","
                             "\"items\":[{\"item_id\":901,\"ordinal\":0,\"occurrence_id\":\"occ_old_0\","
                             "\"track\":{\"path\":\"/music/old0.flac\",\"title\":\"Old 0\"}}]}",
                             (unsigned long long)rid_r0, basis_a);
        CHECK(rn_r0 > 0 && (size_t)rn_r0 < page_cap);
        push_large(page_buf, (size_t)rn_r0);

        char *w_r1 = drain_wire_alloc();
        mzt_json *req_r1 = find_wire_command(w_r1, "playlist-tracks");
        CHECK(req_r1 != NULL);
        CHECK(mzt_json_i64(mzt_json_get(mzt_json_get(req_r1, "args"), "offset"), -1) == 1);
        uint64_t rid_r1 = mzt_json_u64(mzt_json_get(req_r1, "request_id"), 0ULL);
        mzt_json_free(req_r1);
        free(w_r1);
        /* Server reports revision 43 + basis_b on page 2 -> client discards stage and restarts at offset 0. */
        int rn_r1 = snprintf(page_buf, page_cap,
                             "{\"request_id\":%llu,\"ok\":true,\"revision\":43,\"total_count\":2,"
                             "\"offset\":1,\"limit\":0,\"has_more\":false,"
                             "\"playlist\":{\"id\":803,\"core_id\":\"pl_page_2\"},\"playlist_basis\":\"%s\","
                             "\"items\":[{\"item_id\":912,\"ordinal\":1,\"occurrence_id\":\"occ_new_1\","
                             "\"track\":{\"path\":\"/music/new1.flac\",\"title\":\"New 1\"}}]}",
                             (unsigned long long)rid_r1, basis_b);
        CHECK(rn_r1 > 0 && (size_t)rn_r1 < page_cap);
        push_large(page_buf, (size_t)rn_r1);
        CHECK(st->playlist_tracks_revision == 42ULL);

        for (int p = 0; p < 2; ++p) {
            char *w_fresh = drain_wire_alloc();
            mzt_json *req_fresh = find_wire_command(w_fresh, "playlist-tracks");
            CHECK(req_fresh != NULL);
            CHECK(mzt_json_i64(mzt_json_get(mzt_json_get(req_fresh, "args"), "offset"), -1) == (int64_t)p);
            uint64_t rid_f = mzt_json_u64(mzt_json_get(req_fresh, "request_id"), 0ULL);
            mzt_json_free(req_fresh);
            free(w_fresh);
            int rn_f = snprintf(page_buf, page_cap,
                                "{\"request_id\":%llu,\"ok\":true,\"revision\":43,\"total_count\":2,"
                                "\"offset\":%d,\"limit\":0,\"has_more\":%s,"
                                "\"playlist\":{\"id\":803,\"core_id\":\"pl_page_2\"},\"playlist_basis\":\"%s\","
                                "\"items\":[{\"item_id\":%d,\"ordinal\":%d,\"occurrence_id\":\"occ_new_%d\","
                                "\"comment\":%s,\"track\":{\"path\":\"/music/new%d.flac\",\"title\":\"New %d\"}}]}",
                                (unsigned long long)rid_f, p, (p == 0 ? "true" : "false"),
                                basis_b, 911 + p, p, p, it_quoted[p], p, p);
            CHECK(rn_f > 0 && (size_t)rn_f < page_cap);
            push_large(page_buf, (size_t)rn_f);
        }
        CHECK(st->playlist_tracks_revision == 43ULL && !strcmp(st->playlist_basis, basis_b));
        CHECK(st->playlist_track_count == 2U);
        CHECK(!strcmp(st->playlist_tracks[0].occurrence_id, "occ_new_0"));
        CHECK(!strcmp(st->playlist_tracks[1].occurrence_id, "occ_new_1"));
        CHECK(st->playlist_tracks[1].comment != NULL &&
              memcmp(st->playlist_tracks[1].comment, it_comments[1], MZT_COMMENT_MAX_BYTES) == 0);

        /* 4) Empty has_more:true reply records an explicit read failure rather than looping or silently truncating. */
        free(drain_wire_alloc());
        CHECK(mzt_ipc_fetch_playlists(ipc));
        char *w_bad = drain_wire_alloc();
        mzt_json *req_bad = find_wire_command(w_bad, "playlists-list");
        CHECK(req_bad != NULL);
        uint64_t rid_bad = mzt_json_u64(mzt_json_get(req_bad, "request_id"), 0ULL);
        mzt_json_free(req_bad);
        free(w_bad);
        int rn_bad = snprintf(page_buf, page_cap,
                              "{\"request_id\":%llu,\"ok\":true,\"revision\":44,\"total_count\":3,"
                              "\"offset\":0,\"limit\":0,\"has_more\":true,\"playlists\":[]}",
                              (unsigned long long)rid_bad);
        CHECK(rn_bad > 0 && (size_t)rn_bad < page_cap);
        push_large(page_buf, (size_t)rn_bad);
        CHECK(st->read_failures[MZT_READ_SCOPE_PLAYLISTS].failed_request == rid_bad);
        CHECK(st->playlist_count == 3U && st->playlist_list_revision == 42ULL);
        char *w_none = drain_wire_alloc();
        CHECK(find_wire_command(w_none, "playlists-list") == NULL);
        free(w_none);

        free(page_buf);
        for (int idx = 0; idx < 3; ++idx) {
            free(pl_comments[idx]);
            free(pl_quoted[idx]);
            free(it_comments[idx]);
            free(it_quoted[idx]);
        }
    }

    /* Workstream 1: scan_progress does NOT bump library_push_rev; artwork backpressure clears needs_recheck & no red toast. */
    uint64_t rev0 = st->library_push_rev;
    push("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"scan_progress\"],"
         "\"active_jobs\":{\"scan_running\":true,\"scan_text\":\"Scanning 10/100\",\"scan_progress\":0.1}}");
    CHECK(st->library_push_rev == rev0 && st->scan_running);
    push("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"scan_busy\"]}");
    push("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"active_jobs\"]}");
    push("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"analysis\"]}");
    CHECK(st->library_push_rev == rev0);
    /* Seed a ready local artwork entry and a missing local entry; during active scan, ready stays clean. */
    CHECK(mzt_ipc_artwork_apply_result(ipc, "art-ready", "art-ready", "ready", true, "/tmp/art.png", 64, 64, 1000.0));
    CHECK(mzt_ipc_artwork_apply_result(ipc, "art-miss", "art-miss", "definitive_missing", false, "", 0, 0, 1000.0));
    ((mzt_art_entry *)mzt_ipc_artwork_entry(st, "art-ready"))->local_source = true;
    ((mzt_art_entry *)mzt_ipc_artwork_entry(st, "art-miss"))->local_source = true;
    push("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"library\"]}");
    CHECK(st->library_push_rev == rev0 + 1ULL);
    CHECK(!mzt_ipc_artwork_entry(st, "art-ready")->needs_recheck);
    CHECK(mzt_ipc_artwork_entry(st, "art-miss")->needs_recheck);
    /* Coalescing in mzt_ui_sync_live_ipc: while a library refresh is in flight, rev bump does not fire overlapping reads. */
    (void)drain_cmd_id(NULL);
    mzt_ui_sync_live_ipc(ui, ipc, 1000.0);
    CHECK(st->lib_tracks_loading || st->lib_artists_loading || st->lib_albums_loading);
    (void)drain_cmd_id(NULL);
    push("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"library\"]}");
    uint64_t rev_during = st->library_push_rev;
    CHECK(rev_during == rev0 + 2ULL);
    mzt_ui_sync_live_ipc(ui, ipc, 1100.0);
    CHECK(ui->live_seen_lib_rev != rev_during);
    CHECK(drain_cmd_id("library-tracks") == 0ULL);
    /* Artwork backpressure reply: clears needs_recheck (no 0 ms retry loop) and never pops red toast. */
    uint64_t notice_seq_before = st->notice_seq;
    CHECK(mzt_ipc_artwork_resolve_local_ex(ipc, "art-bp", "/music", "/music/a.flac", 256, true));
    uint64_t art_req = drain_cmd_id("artwork-resolve");
    CHECK(art_req != 0ULL);
    CHECK(mzt_ipc_artwork_handle_update(ipc, "art-bp", "", true));
    CHECK(mzt_ipc_artwork_entry(st, "art-bp")->needs_recheck);
    reply(art_req, "\"ok\":false,\"code\":\"client-backpressure\",\"error\":\"client queue full\"");
    const mzt_art_entry *e_bp = mzt_ipc_artwork_entry(st, "art-bp");
    CHECK(e_bp != NULL && !e_bp->needs_recheck && e_bp->status == MZT_ART_TRANSIENT_MISS);
    CHECK(!mzt_ipc_artwork_needs_recheck(e_bp, e_bp->last_check_ms + 100.0, false));
    CHECK(mzt_ipc_artwork_needs_recheck(e_bp, e_bp->last_check_ms + 5500.0, false));
    CHECK(st->notice_seq == notice_seq_before);
    /* Scan completion transitions scan_running true -> false, triggers full local recheck, and parses paused fill state. */
    push("{\"type\":\"delta\",\"domain\":\"library\",\"changed_keys\":[\"scan_progress\"],"
         "\"active_jobs\":{\"scan_running\":false,\"scan_fill_paused\":true,"
         "\"scan_pending_fill_count\":42,\"scan_settling\":false}}");
    CHECK(!st->scan_running && st->scan_fill_paused && st->scan_pending_fill_count == 42 && !st->scan_settling);
    CHECK(mzt_ipc_artwork_entry(st, "art-ready")->needs_recheck);

    /* Workstream 2 (3a): Source Directories dialog paused fill state, buttons, IPC commands, and zero em-dashes. */
    mzt_dialogs_open(ui, MZT_DLG_SOURCE_DIRS, ipc, NULL);
    (void)drain_cmd_id(NULL);
    umber_frame dlg_frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &dlg_frame));
    CHECK(frame_has_text(&dlg_frame, "Metadata fill paused (42 tracks remaining)"));
    CHECK(frame_has_text(&dlg_frame, "Resume Fill"));
    CHECK(frame_has_text(&dlg_frame, "Discard Pending"));
    CHECK(!frame_has_text(&dlg_frame, "\xE2\x80\x94"));
    gishur_box res_box = {0}, dis_box = {0};
    bool found_res = false, found_dis = false;
    for (int hi = 0; hi < ui->dlg.hit_count; ++hi) {
        if (ui->dlg.hits[hi].kind != MZT_DHIT_BTN) continue;
        if (!strcmp(ui->dlg.hits[hi].label, "Resume Fill")) { res_box = ui->dlg.hits[hi].rect; found_res = true; }
        if (!strcmp(ui->dlg.hits[hi].label, "Discard Pending")) { dis_box = ui->dlg.hits[hi].rect; found_dis = true; }
    }
    CHECK(found_res && found_dis);
    SDL_Event click_res = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                      .clicks = 1, .x = res_box.x + 12.0f, .y = res_box.y + 12.0f}};
    (void)mzt_ui_handle_event(ui, &click_res, ipc, NULL);
    CHECK(drain_cmd_id("library-scan-resume") != 0ULL);
    SDL_Event click_dis = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                      .clicks = 1, .x = dis_box.x + 12.0f, .y = dis_box.y + 12.0f}};
    (void)mzt_ui_handle_event(ui, &click_dis, ipc, NULL);
    CHECK(drain_cmd_id("library-scan-discard") != 0ULL);
    mzt_dialogs_close(ui, NULL);

    /* Mixed-queue Autoplay source choice, custom recommendation_label, and visible skip reason recovery. */
    ui->view = MZT_VIEW_QUEUE;
    ui->queue_sep_hidden = false;
    ui->queue_sep_hidden_run[0] = '\0';
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":4,\"queue_revision\":30,"
         "\"queue_continuation_kind\":\"none\",\"queue_can_generate\":true,"
         "\"queue_autoplay_preference\":\"extension:fixture.ext.alpha\","
         "\"queue_autoplay_source\":\"Alpha Stream\","
         "\"queue_autoplay_source_id\":\"extension:fixture.ext.alpha\","
         "\"queue_autoplay_label\":\"Similar tracks\","
         "\"queue_autoplay_reason\":\"\","
         "\"queue_autoplay_sources\":["
         "{\"id\":\"auto\",\"label\":\"Automatic\",\"recommendation_label\":\"\",\"available\":true,\"selected\":false,\"reason\":\"\"},"
         "{\"id\":\"local\",\"label\":\"Local Radio\",\"recommendation_label\":\"\",\"available\":true,\"selected\":false,\"reason\":\"\"},"
         "{\"id\":\"extension:fixture.ext.alpha\",\"label\":\"Alpha Stream\",\"recommendation_label\":\"Similar tracks\",\"available\":true,\"selected\":true,\"reason\":\"\"},"
         "{\"id\":\"extension:fixture.ext.beta\",\"label\":\"Beta Wave\",\"recommendation_label\":\"\",\"available\":false,\"selected\":false,\"reason\":\"Disabled\"}"
         "],"
         "\"status\":{\"queue\":{\"queue_generated_start_index\":2,\"queue_autoplay_source\":\"Alpha Stream\","
         "\"queue_autoplay_label\":\"Similar tracks\",\"queue_autoplay_preference\":\"extension:fixture.ext.alpha\"}}}");
    push("{\"ok\":true,\"revision\":30,\"offset\":0,\"total\":4,\"queue_generated_start_index\":2,\"tracks\":["
         "{\"index\":0,\"occurrence_id\":\"a0\",\"title\":\"Explicit 1\",\"is_generated\":false},"
         "{\"index\":1,\"occurrence_id\":\"a1\",\"title\":\"Explicit 2\",\"is_generated\":false},"
         "{\"index\":2,\"occurrence_id\":\"ag0\",\"title\":\"Rec 1\",\"is_generated\":true},"
         "{\"index\":3,\"occurrence_id\":\"ag1\",\"title\":\"Rec 2\",\"is_generated\":true}]}");
    ui->queue_scroll_y = 0.0;
    umber_frame ap_frame;
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &ap_frame));
    CHECK(frame_has_text(&ap_frame, "Similar tracks"));
    CHECK(frame_has_text(&ap_frame, "Alpha Stream"));
    CHECK(frame_has_text(&ap_frame, "Add Similar tracks"));
    CHECK(!frame_has_text(&ap_frame, "\xE2\x80\x94"));
    tree = mzt_access_build(accessibility, ui, st, 1280, 640, true);
    CHECK(tree != NULL);
    bool found_custom_sep = false, found_custom_btn = false;
    for (size_t i = 0; i < tree->count; ++i) {
        if (!strcmp(tree->nodes[i].role, "separator") &&
            !strcmp(tree->nodes[i].name, "Similar tracks \xC2\xB7 Alpha Stream")) {
            found_custom_sep = true;
        }
        if (!strcmp(tree->nodes[i].id, "queue/load-more") &&
            !strcmp(tree->nodes[i].name, "Add Similar tracks")) {
            found_custom_btn = true;
        }
    }
    CHECK(found_custom_sep && found_custom_btn);

    /* Playback > Autoplay source submenu opens with checked state & hints, and dispatches queue-set-autoplay-source. */
    (void)drain_cmd_id(NULL);
    CHECK(mzt_ui_execute_menu_action(ui, MZT_ACT_PB_AUTOPLAY_SOURCE, ipc, NULL));
    CHECK(ui->ctx_menu.open && ui->ctx_menu.count == 4);
    CHECK(!strcmp(ui->ctx_menu.items[0].label, "Automatic") && !ui->ctx_menu.items[0].checked);
    CHECK(!strcmp(ui->ctx_menu.items[1].label, "Local Radio") && !ui->ctx_menu.items[1].checked);
    CHECK(!strcmp(ui->ctx_menu.items[2].label, "Alpha Stream") && ui->ctx_menu.items[2].checked &&
          !strcmp(ui->ctx_menu.items[2].shortcut, "Similar tracks"));
    CHECK(!strcmp(ui->ctx_menu.items[3].label, "Beta Wave") &&
          !strcmp(ui->ctx_menu.items[3].shortcut, "Disabled"));
    CHECK(mzt_ui_invoke_ctx_action(ui, 1, ipc, NULL));
    {
        char *wire = drain_wire_alloc();
        CHECK(strstr(wire, "\"command\":\"queue-set-autoplay-source\"") != NULL);
        CHECK(strstr(wire, "\"source\":\"local\"") != NULL);
        free(wire);
    }

    /* Queue context menu exposes Autoplay source picker and allows switching mid-session. */
    gishur_box q_row0 = {0};
    CHECK(mzt_ui_find_node_box(ui, ID_ROW_BASE, &q_row0));
    CHECK(mzt_ui_open_context_menu_at(ui, q_row0.x + 20.0f, q_row0.y + q_row0.height * 0.5f, st));
    int ap_src_item = -1;
    for (int ci = 0; ci < ui->ctx_menu.count; ++ci) {
        if (!strncmp(ui->ctx_menu.items[ci].label, "Autoplay source:", 16U)) {
            ap_src_item = ci;
            break;
        }
    }
    CHECK(ap_src_item >= 0);
    CHECK(mzt_ui_invoke_ctx_action(ui, ap_src_item, ipc, NULL));
    CHECK(ui->ctx_menu.open && ui->ctx_menu.count >= 5);
    CHECK(mzt_ui_invoke_ctx_action(ui, 3, ipc, NULL));
    {
        char *wire = drain_wire_alloc();
        CHECK(strstr(wire, "\"command\":\"queue-set-autoplay-source\"") != NULL);
        CHECK(strstr(wire, "\"source\":\"extension:fixture.ext.alpha\"") != NULL);
        free(wire);
    }

    /* Missing/ineligible pinned source displays visible reason and one-click Use Automatic recovery. */
    push("{\"type\":\"delta\",\"domain\":\"queue\",\"queue_size\":2,\"queue_revision\":31,"
         "\"dynamic_queue_has_more\":false,\"queue_can_generate\":false,\"queue_continuation_kind\":\"none\","
         "\"queue_autoplay_preference\":\"extension:fixture.ext.alpha\","
         "\"queue_autoplay_source\":\"\",\"queue_autoplay_label\":\"\","
         "\"queue_autoplay_reason\":\"No Alpha Stream track in the queue\","
         "\"status\":{\"queue\":{\"queue_generated_start_index\":-1,\"queue_can_generate\":false,"
         "\"queue_autoplay_preference\":\"extension:fixture.ext.alpha\","
         "\"queue_autoplay_reason\":\"No Alpha Stream track in the queue\"}}}");
    push("{\"ok\":true,\"revision\":31,\"offset\":0,\"total\":2,\"queue_generated_start_index\":-1,\"tracks\":["
         "{\"index\":0,\"occurrence_id\":\"l0\",\"title\":\"Local 1\",\"is_generated\":false},"
         "{\"index\":1,\"occurrence_id\":\"l1\",\"title\":\"Local 2\",\"is_generated\":false}]}");
    CHECK(mzt_ui_build_frame(ui, 1280, 640, st, renderer, &ap_frame));
    CHECK(frame_has_text(&ap_frame, "No Alpha Stream track in the queue"));
    CHECK(frame_has_text(&ap_frame, "Use Automatic"));
    tree = mzt_access_build(accessibility, ui, st, 1280, 640, true);
    CHECK(tree != NULL);
    const ush_access_node *reason_node = NULL, *recover_node = NULL;
    for (size_t i = 0; i < tree->count; ++i) {
        if (!strcmp(tree->nodes[i].id, "queue/autoplay-reason")) reason_node = &tree->nodes[i];
        if (!strcmp(tree->nodes[i].id, "queue/autoplay-action")) recover_node = &tree->nodes[i];
        CHECK(strcmp(tree->nodes[i].id, "queue/load-more") != 0);
    }
    CHECK(reason_node != NULL && !strcmp(reason_node->name, "No Alpha Stream track in the queue"));
    CHECK(recover_node != NULL && !strcmp(recover_node->name, "Use Automatic"));
    (void)drain_cmd_id(NULL);
    CHECK(!mzt_access_action(ui, ipc, NULL, tree, &(ush_access_request){
        .op = "act.activate", .node = recover_node->id, .revision = tree->revision}));
    {
        char *wire = drain_wire_alloc();
        CHECK(strstr(wire, "\"command\":\"queue-set-autoplay-source\"") != NULL);
        CHECK(strstr(wire, "\"source\":\"auto\"") != NULL);
        free(wire);
    }
    test_large_queue_edits();

    mzt_access_destroy(accessibility);
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
    mzt_renderer_destroy(renderer);
    close(peer);
    puts("Umber Queue paging passed");
    return 0;
}
