/* Shared playlist dialog. Only controls from the current reply may issue an edit. */
typedef enum edit_page {
    EDIT_CHANGES, EDIT_TRACKS, EDIT_QUEUE, EDIT_RESET, EDIT_DETACH, EDIT_FOLLOW, EDIT_SAVED, EDIT_DETACHED,
    EDIT_ACCOUNTS, EDIT_TARGETS, EDIT_REVIEW, EDIT_LOSS, EDIT_RESULT
} edit_page;

enum edit_operation {
    EDIT_CHECK, EDIT_RECOMMEND, EDIT_SHOW, EDIT_READ, EDIT_APPLY, EDIT_REVERT,
    EDIT_FORK, EDIT_RENAME, EDIT_UNDO, EDIT_RESUME, EDIT_DISCARD, EDIT_UNLINK,
    EDIT_UP, EDIT_DOWN, EDIT_REMOVE, EDIT_ADD, EDIT_REMOTE, EDIT_ACCOUNT, EDIT_TARGET,
    EDIT_NEXT, EDIT_MODE, EDIT_CONFIRM, EDIT_READD, EDIT_BACK, EDIT_GENERATED, EDIT_SELECTED,
    EDIT_SYNC, EDIT_CREATE
};

typedef struct mzt_playlist_editor {
    edit_page page;
    char *id, *core_playlist_id, *source_title, *extension, *connection, *account, *target;
    int64_t playlist_id;
    const char *mode, *action;
    bool queue, recommendations, *selected;
    bool standalone, create_only, queue_bound, source_complete, source_independent, create_prefilled;
    size_t count;
    uint64_t generation, local_serial, remote_serial, shown, queue_revision, slice_revision;
    double resume_scroll;
    int focus_op, focus_index;
    bool settled;
} mzt_playlist_editor;

static void edit_destroy(mzt_dialog_state *d) {
    mzt_playlist_editor *e = d->editor;
    if (!e) return;
    free(e->id);
    free(e->core_playlist_id);
    free(e->source_title);
    free(e->extension);
    free(e->connection);
    free(e->account);
    free(e->target);
    free(e->selected);
    free(e);
    d->editor = NULL;
    d->editor_remote = false;
}

static bool edit_flag(const mzt_json *row, const char *key) {
    return mzt_json_bool(mzt_json_get(row, key), false);
}

static void edit_page_show(mzt_ui *ui, edit_page page) {
    mzt_dialog_state *d = &ui->dlg;
    d->editor->page = page;
    d->editor_remote = page >= EDIT_ACCOUNTS;
    d->editor->focus_op = -1;
    d->editor_focus = -1;
    d->scroll_y = 0;
    mzt_smooth_cancel(&d->smooth);
    dlg_hits_clear(d);
}

static const mzt_json *edit_reply(const mzt_playlist_editor *e, const mzt_ipc_state *st, bool remote) {
    if (!st || st->connection_generation != e->generation) return NULL;
    mzt_workflow slot = remote ? MZT_WORKFLOW_REMOTE : MZT_WORKFLOW_DRAFT;
    uint64_t serial = remote ? e->remote_serial : e->local_serial;
    return serial && st->workflows[slot].serial == serial ? workflow_data(st, slot) : NULL;
}

static void edit_request(mzt_ui *ui, edit_page page, mzt_playlist_edit_request r) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_playlist_editor *e = d->editor;
    const mzt_ipc_state *st = mzt_ipc_get_state(d->workflow_ipc);
    e->resume_scroll = page == EDIT_TRACKS && page == e->page ? d->scroll_y : 0;
    edit_page_show(ui, page);
    e->action = r.action;
    e->settled = false;
    e->shown = 0;
    uint64_t *serial = r.remote ? &e->remote_serial : &e->local_serial;
    *serial = 0;
    d->notice[0] = 0;
    if (!st || st->connection_generation != e->generation || !mzt_ipc_playlist_edit(d->workflow_ipc, &r)) {
        dlg_playlist_error(d, "Could not send the request. Reopen after reconnecting or finishing a pending edit.");
        return;
    }
    *serial = st->workflows[r.remote ? MZT_WORKFLOW_REMOTE : MZT_WORKFLOW_DRAFT].serial;
}

static void edit_read(mzt_ui *ui) {
    mzt_playlist_editor *e = ui->dlg.editor;
    edit_request(ui, EDIT_CHANGES, (mzt_playlist_edit_request){.action="read", .id=e->queue ? NULL : e->id});
}

static void edit_destinations(mzt_ui *ui) {
    mzt_playlist_editor *e = ui->dlg.editor;
    e->create_prefilled = false;
    edit_request(ui, EDIT_ACCOUNTS, (mzt_playlist_edit_request){
        .remote=true, .action="destinations", .id=e->id,
        .playlist_id=e->playlist_id, .core_playlist_id=e->core_playlist_id,
        .standalone=e->standalone});
}

static mzt_playlist_editor *edit_open(mzt_ui *ui, mzt_dialog_id kind, mzt_ipc *ipc, SDL_Window *win) {
    if (!ui || !ipc) return NULL;
    mzt_dialogs_open(ui, kind, ipc, win);
    mzt_playlist_editor *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    ui->dlg.editor = e;
    e->generation = mzt_ipc_get_state(ipc)->connection_generation;
    e->source_complete = true;
    return e;
}

void mzt_dialogs_open_observed_edit(mzt_ui *ui, const char *id, mzt_ipc *ipc, SDL_Window *win) {
    if (!ipc) return;
    const char *source = id ? id : mzt_ipc_get_state(ipc)->queue_observed_id;
    if (!source || !*source) return;
    char *copy = strdup(source);
    if (!copy) return;
    mzt_playlist_editor *e = edit_open(ui, MZT_DLG_OBSERVED_EDIT, ipc, win);
    if (!e) { free(copy); return; }
    e->queue = !id;
    e->id = copy;
    edit_read(ui);
}

void mzt_dialogs_open_remote_push(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    mzt_playlist_editor *e = edit_open(ui, MZT_DLG_REMOTE_PUSH, ipc, win);
    if (!e) return;
    e->queue_bound = true;
    edit_destinations(ui);
}

void mzt_dialogs_open_remote_push_playlist(mzt_ui *ui, int64_t playlist_id, const char *core_id,
                                           const char *name, mzt_ipc *ipc, SDL_Window *win) {
    if (!ipc || (playlist_id <= 0 && (!core_id || !*core_id))) return;
    mzt_playlist_editor *e = edit_open(ui, MZT_DLG_REMOTE_PUSH, ipc, win);
    if (!e) return;
    e->playlist_id = playlist_id;
    if (core_id && *core_id) e->core_playlist_id = strdup(core_id);
    if (name && *name) e->source_title = strdup(name);
    e->source_complete = true;
    e->queue_bound = false;
    edit_destinations(ui);
}

void mzt_dialogs_open_remote_create(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    mzt_playlist_editor *e = edit_open(ui, MZT_DLG_REMOTE_PUSH, ipc, win);
    if (!e) return;
    e->standalone = true;
    e->create_only = true;
    e->source_complete = true;
    e->queue_bound = false;
    edit_destinations(ui);
}

static bool edit_prepare(mzt_ui *ui, const mzt_json *data) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_playlist_editor *e = d->editor;
    if (e->settled) return true;
    if (e->page < EDIT_SAVED) {
        const mzt_json *hunks = mzt_json_get(data, "hunks");
        if (!hunks || hunks->type != MZT_JSON_ARRAY || !*workflow_text(data, "diff_token") ||
            strcmp(workflow_text(data, "id"), e->id) || (e->queue && !edit_flag(data, "linked"))) return false;
        size_t count = mzt_json_len(hunks);
        bool *selected = calloc(count ? count : 1, sizeof(*selected));
        if (!selected) return false;
        for (size_t i = 0; i < count; ++i) {
            const mzt_json *h = mzt_json_at(hunks, i);
            selected[i] = !edit_flag(h, "recommendation") && edit_flag(h, "selected");
        }
        free(e->selected);
        e->selected = selected;
        e->count = count;
        e->source_complete = edit_flag(data, "complete");
        e->source_independent = edit_flag(data, "independent");
        const char *title = workflow_text(data, "title");
        if (*title) {
            free(e->source_title);
            e->source_title = strdup(title);
        }
        d->scroll_y = e->resume_scroll;
    } else if (e->page == EDIT_ACCOUNTS) {
        if (mzt_json_get(data, "queue_bound")) e->queue_bound = edit_flag(data, "queue_bound");
        else e->queue_bound = !e->id && !e->core_playlist_id && !e->playlist_id && !e->standalone;
        if (mzt_json_get(data, "source_complete")) e->source_complete = edit_flag(data, "source_complete");
        else if (!e->id) e->source_complete = true;
        if (mzt_json_get(data, "source_independent")) e->source_independent = edit_flag(data, "source_independent");
        const char *stitle = workflow_text(data, "source_title");
        if (*stitle && (!e->source_title || !*e->source_title)) {
            free(e->source_title);
            e->source_title = strdup(stitle);
        }
    } else if (e->page == EDIT_TARGETS && !e->create_prefilled) {
        (void)p6_text_input_set_text(&d->inputs[0], e->source_title ? e->source_title : "");
        e->create_prefilled = true;
    }
    e->settled = true;
    return true;
}

static bool edit_is_readd(const mzt_json *review) {
    return edit_flag(review, "confirmation_required") || mzt_json_i64(mzt_json_get(review, "readded"), 0) > 0;
}

static bool edit_selected_changes(const mzt_playlist_editor *e, const mzt_json *hunks, bool *picks) {
    if (!e->id || !e->selected || e->count != mzt_json_len(hunks)) return false;
    bool any = false;
    for (size_t i = 0; i < e->count; ++i) {
        const char *kind = workflow_text(mzt_json_at(hunks, i), "kind");
        bool include = e->selected[i] && (!strcmp(kind, "remove") || !strcmp(kind, "rename"));
        if (picks) picks[i] = include;
        any |= include;
    }
    return any;
}

static bool edit_review_valid(const mzt_playlist_editor *e, const mzt_json *data) {
    if (!e->mode || !edit_flag(data, "ok") || !edit_flag(data, "can_commit") ||
        !*workflow_text(data, "review_id") ||
        strcmp(e->mode, workflow_text(data, "mode"))) return false;
    if (e->queue_bound &&
        mzt_json_u64(mzt_json_get(data, "queue_revision"), UINT64_MAX) != e->queue_revision) return false;
    if (!strcmp(e->mode, "create")) {
        return edit_flag(data, "create") && *workflow_text(data, "title") && *workflow_text(data, "summary");
    }
    if (!e->target || !*workflow_text(data, "remote_revision") ||
        strcmp(e->target, workflow_text(data, "remote_playlist"))) return false;
    if (!strcmp(e->mode, "sync")) {
        int64_t added = mzt_json_i64(mzt_json_get(data, "added"), 0);
        int64_t removed = mzt_json_i64(mzt_json_get(data, "removed"), 0);
        int64_t moved = mzt_json_i64(mzt_json_get(data, "moved"), 0);
        if (edit_is_readd(data) || (!added && !removed && !moved && !*workflow_text(data, "new_title")) ||
            !*workflow_text(data, "summary")) return false;
        return true;
    }
    if (!strcmp(e->mode, "selected")) {
        const mzt_json *rows = mzt_json_get(data, "affected");
        int64_t removed = mzt_json_i64(mzt_json_get(data, "removed"), -1);
        if (!e->id || edit_is_readd(data) || removed < 0 || (size_t)removed != mzt_json_len(rows) ||
            (!removed && !*workflow_text(data, "new_title")) || !*workflow_text(data, "summary")) return false;
        for (size_t i = 0; i < mzt_json_len(rows); ++i) {
            const mzt_json *row = mzt_json_at(rows, i);
            if (!*workflow_text(row, "item") || !*workflow_text(row, "occurrence_key") ||
                mzt_json_i64(mzt_json_get(row, "position"), 0) <= 0) return false;
        }
        return true;
    }
    if (!edit_is_readd(data)) return strcmp(e->mode, "readd") || mzt_json_i64(mzt_json_get(data, "readded"), -1) == 0;
    if (strcmp(e->mode, "readd")) return false;
    const mzt_json *affected = mzt_json_get(data, "affected");
    int64_t count = mzt_json_i64(mzt_json_get(data, "readded"), 0);
    if (count <= 0 || mzt_json_len(affected) < (size_t)count) return false;
    for (size_t i = 0; i < mzt_json_len(affected); ++i) {
        const mzt_json *row = mzt_json_at(affected, i);
        if (!*workflow_text(row, "title") && !*workflow_text(row, "item")) return false;
    }
    return true;
}

static const char *const edit_modes[] = {"add", "sync", "manual", "switch-manual", "readd"};

static void edit_remote_action(mzt_ui *ui, const mzt_dlg_hit *h, const mzt_json *data, const mzt_json *draft) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_playlist_editor *e = d->editor;
    mzt_playlist_edit_request r = {
        .remote=true, .action="list", .id=e->id,
        .playlist_id=e->playlist_id, .core_playlist_id=e->core_playlist_id,
        .standalone=e->standalone
    };
    size_t i = (size_t)h->index;
    switch (h->aux) {
    case EDIT_GENERATED:
        if (e->queue_bound && e->page == EDIT_ACCOUNTS) e->recommendations = !e->recommendations;
        return;
    case EDIT_ACCOUNT: {
        if (e->page != EDIT_ACCOUNTS) return;
        const mzt_json *row = mzt_json_at(mzt_json_get(data, "destinations"), i);
        e->queue_revision = mzt_json_u64(mzt_json_get(data, "queue_revision"), e->queue_bound ? UINT64_MAX : 0);
        if (!row || (e->queue_bound && e->queue_revision == UINT64_MAX)) return;
        free(e->extension);
        free(e->connection);
        free(e->account);
        e->extension = strdup(workflow_text(row, "extension"));
        e->connection = strdup(workflow_text(row, "connection"));
        e->account = strdup(workflow_text(row, "label"));
        e->create_prefilled = false;
        if (!e->extension || !*e->extension || !e->connection || !*e->connection || !e->account) return;
        break;
    }
    case EDIT_NEXT:
        if (e->page != EDIT_TARGETS) return;
        r.cursor = workflow_text(data, "next_cursor");
        if (!*r.cursor) return;
        break;
    case EDIT_CREATE: {
        if (e->page != EDIT_TARGETS) return;
        const char *title = p6_text_input_text(&d->inputs[0]);
        while (*title == ' ' || *title == '\t') ++title;
        if (!*title) {
            dlg_playlist_error(d, "Enter a playlist title.");
            return;
        }
        free(e->target);
        e->target = strdup("");
        if (!e->target) return;
        r.mode = "create";
        r.title = title;
        break;
    }
    case EDIT_SELECTED:
    case EDIT_SYNC:
    case EDIT_TARGET: {
        if (e->page != EDIT_TARGETS) return;
        const mzt_json *row = mzt_json_at(mzt_json_get(data, "playlists"), i);
        free(e->target);
        e->target = strdup(workflow_text(row, "id"));
        if (!e->target || !*e->target) return;
        if (h->aux == EDIT_SELECTED) {
            r.mode = "selected";
        } else if (h->aux == EDIT_SYNC) {
            r.mode = "sync";
        } else if (!e->source_complete) {
            r.mode = "add";
        } else if ((e->id && e->count == 0) || e->core_playlist_id || e->playlist_id > 0) {
            r.mode = "sync";
        } else {
            r.mode = "add";
        }
        break;
    }
    case EDIT_MODE:
        if (e->page != EDIT_REVIEW || i >= sizeof(edit_modes)/sizeof(*edit_modes)) return;
        r.mode = edit_modes[i];
        break;
    case EDIT_CONFIRM:
    case EDIT_READD: {
        if (!edit_review_valid(e, data)) return;
        bool readd = edit_is_readd(data);
        if (h->aux == EDIT_CONFIRM && e->page == EDIT_REVIEW) {
            if (readd) { edit_page_show(ui, EDIT_LOSS); return; }
        } else if (h->aux != EDIT_READD || e->page != EDIT_LOSS || !readd) return;
        edit_request(ui, EDIT_RESULT, (mzt_playlist_edit_request){
            .remote=true, .action="commit", .review_id=workflow_text(data, "review_id"), .confirm_readd=readd});
        return;
    }
    default: return;
    }
    r.extension = e->extension;
    r.connection = e->connection;
    r.queue_revision = e->queue_revision;
    bool *picks = NULL;
    if (r.mode) {
        r.action = "review";
        r.target = strcmp(r.mode, "create") == 0 ? "" : e->target;
        r.include_ephemeral = e->recommendations;
        if (e->id) {
            if (draft && !strcmp(workflow_text(draft, "id"), e->id)) {
                r.token = workflow_text(draft, "diff_token");
                r.hunks = mzt_json_get(draft, "hunks");
                r.selected = e->selected;
                if (h->aux == EDIT_SELECTED) {
                    picks = calloc(e->count ? e->count : 1, sizeof(*picks));
                    if (!picks || !edit_selected_changes(e, r.hunks, picks)) { free(picks); return; }
                    r.selected = picks;
                }
            } else if (h->aux == EDIT_SELECTED) {
                return;
            }
        }
        e->mode = r.mode;
    }
    edit_request(ui, r.mode ? EDIT_REVIEW : EDIT_TARGETS, r);
    free(picks);
}

static void edit_activate(mzt_ui *ui, const mzt_dlg_hit *h, const mzt_ipc_state *st, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_playlist_editor *e = d->editor;
    if (!e || !st || st->conn != MZT_CONN_CONNECTED || st->connection_generation != e->generation) return;
    bool remote = e->page >= EDIT_ACCOUNTS;
    const mzt_json *data = edit_reply(e, st, remote);
    const mzt_json *draft = edit_reply(e, st, false);
    dlg_focus_input(ui, -1, win);
    if (h->aux == EDIT_READ) { edit_read(ui); return; }
    if (h->aux == EDIT_BACK) { e->create_prefilled = false; edit_page_show(ui, EDIT_CHANGES); return; }
    if (h->aux == EDIT_REMOTE) { edit_destinations(ui); return; }
    if (!data || !edit_flag(data, "ok") || !e->settled ||
        e->shown != (remote ? e->remote_serial : e->local_serial)) return;
    if (remote) {
        if (e->queue_bound && (e->page == EDIT_REVIEW || e->page == EDIT_LOSS) &&
            st->queue_revision && st->queue_revision != e->queue_revision) return;
        edit_remote_action(ui, h, data, draft);
        return;
    }
    if (!draft || e->page >= EDIT_SAVED) return;
    size_t i = (size_t)h->index;
    size_t n = mzt_json_len(mzt_json_get(data, "items"));
    const mzt_json *hunks = mzt_json_get(data, "hunks");
    mzt_playlist_edit_request r = {.id=e->queue ? NULL : e->id, .token=workflow_text(draft, "diff_token")};
    edit_page page = EDIT_CHANGES;
    switch (h->aux) {
    case EDIT_CHECK:
        if (i < e->count) e->selected[i] = !e->selected[i];
        return;
    case EDIT_RECOMMEND:
        for (size_t j = 0; j < e->count; ++j)
            if (edit_flag(mzt_json_at(hunks, j), "recommendation")) e->selected[j] = true;
        return;
    case EDIT_SHOW:
        edit_page_show(ui, (edit_page)h->index);
        return;
    case EDIT_REVERT:
    case EDIT_APPLY:
    case EDIT_FORK:
        r.hunks = hunks;
        r.selected = e->selected;
        r.action = h->aux == EDIT_APPLY ? "apply" : h->aux == EDIT_REVERT ? "revert" : "fork";
        if (h->aux == EDIT_FORK) {
            r.name = p6_text_input_text(&d->inputs[0]);
            page = EDIT_SAVED;
        }
        break;
    case EDIT_RENAME:
        r.name = p6_text_input_text(&d->inputs[0]);
        r.action = "rename";
        break;
    case EDIT_UNDO: r.action = "undo"; break;
    case EDIT_RESUME:
        if (e->page != EDIT_FOLLOW) return;
        r.action = "follow";
        r.target = workflow_text(draft, "follow_observation");
        if (!*r.target) return;
        break;
    case EDIT_DISCARD:
        if (e->page != EDIT_RESET) return;
        r.action = "reset";
        break;
    case EDIT_UNLINK:
        if (e->page != EDIT_DETACH) return;
        r.action = "detach";
        page = EDIT_DETACHED;
        break;
    case EDIT_UP:
    case EDIT_DOWN:
    case EDIT_REMOVE:
        if (e->page != EDIT_TRACKS || i >= n) return;
        r.action = h->aux == EDIT_REMOVE ? "remove" : "move";
        r.index = h->index;
        r.to = h->index + (h->aux == EDIT_UP ? -1 : 1);
        if (h->aux != EDIT_REMOVE && (size_t)r.to >= n) return;
        page = EDIT_TRACKS;
        break;
    case EDIT_ADD:
        if (e->page != EDIT_QUEUE || e->slice_revision != st->queue_revision ||
            st->queue_slice_revision != st->queue_revision) return;
        r.action = "add";
        r.index = h->index;
        break;
    default: return;
    }
    if (r.name && !*r.name) { dlg_playlist_error(d, "Enter a playlist name."); return; }
    edit_request(ui, page, r);
}

typedef struct edit_layout {
    mzt_ui *ui;
    float x, y, w;
    uint32_t elem;
    uint16_t clip;
} edit_layout;

static bool edit_visible(edit_layout *l) {
    gishur_box b = l->ui->dlg.body_rect;
    return l->y + 32 > b.y && l->y < b.y + b.height;
}

static void edit_note(edit_layout *l, const char *message, bool warning) {
    mzt_ui *ui = l->ui;
    while (message && *message) {
        size_t len = strlen(message), end = len, next = len;
        mzt_wrap_two_lines(ui, message, len, l->w, STYLE_SMALL, &end, &next);
        if (edit_visible(l)) {
            gishur_box box = playlist_box(l->x, l->y, l->w, 21);
            const char *line = mzt_arena_printf(ui, "%.*s", (int)end, message);
            mzt_emit_text(ui, l->elem, &box, line, STYLE_SMALL,
                          warning ? ui->theme->err_red : ui->theme->text_primary, false, false, l->clip);
            (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_INFO, &box, DACT_REMOTE_PUSH,
                                        (int)l->elem++, -1, line, false, false);
        }
        l->y += 22;
        if (!next || next >= len) break;
        message += next;
    }
    l->y += 3;
}

static void edit_button_at(edit_layout *l, float offset, float width, const char *label,
                           int op, int index, bool enabled) {
    if (!edit_visible(l)) return;
    mzt_ui *ui = l->ui;
    gishur_box box = playlist_box(l->x + offset, l->y, width, 27);
    int before = ui->dlg.hit_count;
    dlg_emit_btn_ex(ui, l->elem++, &box, mzt_arena_ellipsize(ui, label, width - 12, STYLE_SMALL),
                    op == EDIT_APPLY, false, enabled, l->clip, DACT_REMOTE_PUSH, index, op, true);
    if (ui->dlg.hit_count > before && (op == EDIT_ACCOUNT || op == EDIT_TARGET)) {
        mzt_dlg_hit *h = &ui->dlg.hits[before];
        snprintf(h->label, sizeof(h->label), "%s %d", op == EDIT_ACCOUNT ? "Extension account" : "Remote playlist", index + 1);
    }
}

static void edit_button(edit_layout *l, const char *label, int op, int index) {
    edit_button_at(l, 0, l->w, label, op, index, true);
    l->y += 33;
}

static void edit_pair(edit_layout *l, const char *a, int op1, int i1, const char *b, int op2, int i2) {
    if (l->w < 390) {
        edit_button(l, a, op1, i1);
        edit_button(l, b, op2, i2);
        return;
    }
    float half = (l->w - 6) / 2;
    edit_button_at(l, 0, half, a, op1, i1, true);
    edit_button_at(l, half + 6, half, b, op2, i2, true);
    l->y += 33;
}

static void edit_tracks(edit_layout *l, const mzt_json *data, const mzt_ipc_state *st) {
    mzt_ui *ui = l->ui;
    mzt_playlist_editor *e = ui->dlg.editor;
    edit_button(l, "Review changes", EDIT_SHOW, EDIT_CHANGES);
    if (e->page == EDIT_QUEUE) {
        e->slice_revision = st->queue_slice_revision;
        if (!st->queue_count || st->queue_revision != e->slice_revision) {
            edit_note(l, "No current Queue rows available.", false);
            return;
        }
        edit_note(l, "Choose a track from the loaded part of Queue.", false);
        for (size_t i = 0; i < st->queue_count; ++i) {
            if (!edit_visible(l)) { l->y += 33; continue; }
            const mzt_track *track = &st->queue_items[i];
            int index = st->queue_slice_offset + (int)i;
            edit_button(l, mzt_arena_printf(ui, "Add #%d   %s   %s", index + 1, track->title, track->artist),
                        EDIT_ADD, index);
        }
        return;
    }
    edit_button(l, "Add from Queue", EDIT_SHOW, EDIT_QUEUE);
    const mzt_json *items = mzt_json_get(data, "items");
    size_t n = mzt_json_len(items);
    edit_note(l, mzt_arena_printf(ui, "%zu tracks. %s", n, edit_flag(data, "linked") ?
        "Moves and removals also change Queue." : "Moves and removals edit the draft."), false);
    for (size_t i = 0; i < n; ++i) {
        bool compact = l->w < 420;
        if (edit_visible(l)) {
            const mzt_json *row = mzt_json_at(items, i);
            const char *title = workflow_text(row, "title");
            const char *label = mzt_arena_printf(ui, "%zu   %s%s   %s", i + 1,
                edit_flag(row, "playable") ? "" : "(Unavailable) ", *title ? title : "Untitled",
                workflow_text(row, "artist"));
            gishur_box text = playlist_box(l->x, l->y, compact ? l->w : l->w - 208, 27);
            dlg_emit_playlist_line(ui, l->elem++, &text, label, ui->theme->text_primary, l->clip);
            (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_INFO, &text, DACT_REMOTE_PUSH,
                                        (int)i, -2, label, false, false);
        }
        if (compact) l->y += 29;
        float x = l->w - 202;
        edit_button_at(l, x, 50, "Up", EDIT_UP, (int)i, i > 0);
        edit_button_at(l, x + 56, 60, "Down", EDIT_DOWN, (int)i, i + 1 < n);
        edit_button_at(l, x + 122, 80, "Remove", EDIT_REMOVE, (int)i, true);
        l->y += 33;
    }
}

static void edit_local_view(edit_layout *l, const mzt_json *data, const mzt_ipc_state *st) {
    mzt_ui *ui = l->ui;
    mzt_playlist_editor *e = ui->dlg.editor;
    if (e->page == EDIT_SAVED || e->page == EDIT_DETACHED) {
        edit_note(l, e->page == EDIT_SAVED ? "Saved an independent local playlist." : "Queue detached.", false);
        return;
    }
    edit_note(l, mzt_arena_printf(ui, "%s   %s", workflow_text(data, "title"),
        edit_flag(data, "linked") ? "Linked to Queue" : "Local draft"), false);
    if (e->page == EDIT_FOLLOW) {
        edit_note(l, mzt_arena_printf(ui, "Use %s (%d tracks) and follow future service changes?",
            workflow_text(data, "follow_title"), (int)mzt_json_i64(mzt_json_get(data, "follow_count"), 0)), true);
        edit_note(l, "Your saved version stays in History. Nothing is sent to the service.", false);
        edit_button(l, "Cancel", EDIT_SHOW, EDIT_CHANGES);
        edit_button(l, "Follow service", EDIT_RESUME, 0);
        return;
    }
    if (e->page == EDIT_RESET || e->page == EDIT_DETACH) {
        bool reset = e->page == EDIT_RESET;
        edit_note(l, reset ? "Discard all draft changes and reload the latest saved playlist?"
                           : "Keep Queue independent of this playlist?", true);
        edit_button(l, "Cancel", EDIT_SHOW, EDIT_CHANGES);
        edit_button(l, reset ? "Discard draft" : "Detach Queue", reset ? EDIT_DISCARD : EDIT_UNLINK, 0);
        return;
    }
    if (e->page == EDIT_TRACKS || e->page == EDIT_QUEUE) { edit_tracks(l, data, st); return; }
    bool stale = edit_flag(data, "stale");
    if (stale) edit_note(l, "The saved revision changed. Save a copy or reset to the latest revision.", true);
    if (!edit_flag(data, "complete")) edit_note(l, "Partial playlist. Only the observed tracks are shown.", true);
    if (!strcmp(e->action, "apply")) edit_note(l, "Saved locally. Upstream is unchanged.", false);
    const mzt_json *hunks = mzt_json_get(data, "hunks");
    size_t picked = 0, recommendations = 0;
    for (size_t i = 0; i < e->count; ++i) {
        if (e->selected[i]) ++picked;
        if (edit_flag(mzt_json_at(hunks, i), "recommendation")) ++recommendations;
    }
    edit_note(l, mzt_arena_printf(ui, "%zu of %zu changes selected. Temporary detours are excluded.",
                                  picked, e->count), false);
    if (recommendations) edit_button(l, "Include recommendations", EDIT_RECOMMEND, 0);
    if (stale) edit_button(l, "Reload draft", EDIT_READ, 0);
    else edit_pair(l, "Edit tracks", EDIT_SHOW, EDIT_TRACKS, "Reload draft", EDIT_READ, 0);
    if (picked && !stale)
        edit_pair(l, "Commit selected locally", EDIT_APPLY, 0, "Revert selected", EDIT_REVERT, 0);
    if (!stale && !strcmp(workflow_text(data, "collection_kind"), "finite"))
        edit_button(l, "Review upstream...", EDIT_REMOTE, 0);
    float rows_y = l->y;
    for (size_t i = 0; i < e->count; ++i) {
        l->y = rows_y + 30 * (float)i;
        if (!edit_visible(l)) continue;
        const mzt_json *h = mzt_json_at(hunks, i);
        int64_t from = mzt_json_i64(mzt_json_get(h, "from"), -1);
        int64_t to = mzt_json_i64(mzt_json_get(h, "to"), -1);
        const char *pos = from >= 0 && to >= 0 ? mzt_arena_printf(ui, "#%" PRId64 " to #%" PRId64, from+1, to+1)
            : from >= 0 || to >= 0 ? mzt_arena_printf(ui, "#%" PRId64, (from >= 0 ? from : to)+1) : "";
        const char *artist = workflow_text(h, "artist");
        const char *label = mzt_arena_printf(ui, "%s%s %s   %s%s%s",
            edit_flag(h, "recommendation") ? "Recommendation   " : "", workflow_text(h, "kind"),
            pos, workflow_text(h, "title"), *artist ? "   " : "", artist);
        gishur_box box = playlist_box(l->x, l->y, l->w, 27);
        mzt_emit_adwaita_checkbox_row(ui, l->elem++, &box, mzt_arena_ellipsize(ui, label, l->w - 34, STYLE_SMALL),
            e->selected[i], mzt_point_in_box(ui->mouse_x, ui->mouse_y, &box), l->clip);
        (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_TOGGLE, &box, DACT_REMOTE_PUSH,
                                    (int)i, EDIT_CHECK, label, e->selected[i], true);
    }
    l->y = rows_y + 30 * (float)e->count + 7;
    gishur_box name = playlist_box(l->x, l->y, l->w, 28);
    dlg_emit_input_field(ui, l->elem++, &name, 0, "Playlist name", l->clip);
    l->y += 34;
    if (stale) edit_button(l, "Save selected as new", EDIT_FORK, 0);
    else edit_pair(l, "Save selected as new", EDIT_FORK, 0, "Rename draft", EDIT_RENAME, 0);
    if (!stale && edit_flag(data, "can_undo")) edit_button(l, "Undo last edit", EDIT_UNDO, 0);
    edit_button(l, "Reset draft...", EDIT_SHOW, EDIT_RESET);
    if (*workflow_text(data, "follow_observation"))
        edit_button(l, "Follow service again...", EDIT_SHOW, EDIT_FOLLOW);
    if (edit_flag(data, "linked")) edit_button(l, "Detach Queue...", EDIT_SHOW, EDIT_DETACH);
}

static void edit_remote_view(edit_layout *l, const mzt_json *data, const mzt_json *draft) {
    mzt_ui *ui = l->ui;
    mzt_playlist_editor *e = ui->dlg.editor;
    if (e->page == EDIT_RESULT) {
        bool verified = edit_flag(data, "verified");
        bool created = edit_flag(data, "create") || edit_flag(data, "created");
        edit_note(l, verified ? (created ? "Created playlist verified." : "Upstream changes verified.")
                              : "Outcome uncertain. Check the service before retrying.", !verified);
        edit_note(l, workflow_text(data, "summary"), false);
        if (edit_flag(data, "replan_required"))
            edit_note(l, "Manual order is now visible. Start a fresh review before moving tracks.", true);
        edit_button(l, "Start a fresh review", EDIT_REMOTE, 0);
        if (e->id) edit_button(l, "Reload local draft", EDIT_READ, 0);
        return;
    }
    if (e->page == EDIT_ACCOUNTS || e->page == EDIT_TARGETS) {
        bool account = e->page == EDIT_ACCOUNTS;
        if (e->create_only) {
            edit_note(l, "Create a new playlist on a connected service account.", false);
        } else if (e->core_playlist_id || e->playlist_id > 0) {
            edit_note(l, mzt_arena_printf(ui, "Review \"%s\" against an editable service playlist or create a new one.",
                e->source_title && *e->source_title ? e->source_title : "Playlist"), false);
        } else if (e->id) {
            edit_note(l, e->source_complete
                ? "Choose a playlist to sync or add tracks, or create a new playlist on the service."
                : "Partial local read: additions and new playlist creation are available. Removals require a complete local read.",
                !e->source_complete);
        } else {
            edit_note(l, e->recommendations
                ? "Review Queue including recommendations. Temporary detours are excluded."
                : "Review Queue without recommendations or temporary detours.", false);
        }
        if (e->queue_bound && account)
            edit_button(l, e->recommendations ? "Exclude recommendations" : "Include recommendations", EDIT_GENERATED, 0);
        if (!account) {
            edit_note(l, "Create a new service playlist", false);
            gishur_box title_box = playlist_box(l->x, l->y, l->w, 28);
            dlg_emit_input_field(ui, l->elem++, &title_box, 0, "New playlist title", l->clip);
            l->y += 34;
            edit_button(l, mzt_arena_printf(ui, "Create new playlist on %s...",
                e->account && *e->account ? e->account : "account"), EDIT_CREATE, 0);
        }
        if (account || !e->create_only) {
            edit_note(l, account ? "Choose an account" : "Choose an editable playlist", false);
            const mzt_json *rows = mzt_json_get(data, account ? "destinations" : "playlists");
            bool selected = !account && !e->source_independent &&
                            edit_selected_changes(e, mzt_json_get(draft, "hunks"), NULL);
            if (!mzt_json_len(rows)) edit_note(l, account ? "No writable destinations on this page."
                : "No editable playlists on this page.", false);
            for (size_t i = 0; i < mzt_json_len(rows); ++i) {
                const mzt_json *row = mzt_json_at(rows, i);
                edit_button(l, workflow_text(row, account ? "label" : "title"), account ? EDIT_ACCOUNT : EDIT_TARGET, (int)i);
                if (!account && e->source_complete && (e->id && e->count > 0))
                    edit_button(l, "Preview full sync", EDIT_SYNC, (int)i);
                if (selected) edit_button(l, "Preview selected removals and rename only", EDIT_SELECTED, (int)i);
            }
            if (!account && *workflow_text(data, "next_cursor")) edit_button(l, "Next page", EDIT_NEXT, 0);
        }
        if (!account) edit_button(l, "Change account", EDIT_REMOTE, 0);
        if (e->id) edit_button(l, "Back to local changes", EDIT_BACK, 0);
        return;
    }
    bool loss = e->page == EDIT_LOSS;
    bool creating = !strcmp(e->mode, "create");
    bool selected = !strcmp(e->mode, "selected");
    bool syncing = !strcmp(e->mode, "sync");
    if (creating) {
        edit_note(l, mzt_arena_printf(ui, "New playlist: %s", workflow_text(data, "title")), false);
    } else {
        edit_note(l, mzt_arena_printf(ui, "%s   %s", workflow_text(data, "title"), workflow_text(data, "ordering")), false);
    }
    if (edit_visible(l)) {
        gishur_box box = playlist_box(l->x, l->y, l->w, 24);
        dlg_emit_playlist_line(ui, l->elem++, &box, e->account, ui->theme->text_secondary, l->clip);
    }
    l->y += 26;
    edit_note(l, workflow_text(data, "summary"), false);
    if (creating) {
        edit_note(l, mzt_arena_printf(ui, "Add %" PRId64 "   Skip %" PRId64,
            mzt_json_i64(mzt_json_get(data, "added"), 0),
            mzt_json_i64(mzt_json_get(data, "skipped"), 0)), false);
    } else if (syncing) {
        edit_note(l, mzt_arena_printf(ui, "Add %" PRId64 "   Remove %" PRId64 "   Move %" PRId64 "   Skip %" PRId64,
            mzt_json_i64(mzt_json_get(data, "added"), 0), mzt_json_i64(mzt_json_get(data, "removed"), 0),
            mzt_json_i64(mzt_json_get(data, "moved"), 0), mzt_json_i64(mzt_json_get(data, "skipped"), 0)), false);
        const char *nt = workflow_text(data, "new_title");
        if (*nt) edit_note(l, mzt_arena_printf(ui, "Rename playlist to \"%s\".", nt), false);
    } else if (!selected) {
        edit_note(l, mzt_arena_printf(ui, "Add %" PRId64 "   Move %" PRId64 "   Re-add %" PRId64 "   Skip %" PRId64,
            mzt_json_i64(mzt_json_get(data, "added"), 0), mzt_json_i64(mzt_json_get(data, "moved"), 0),
            mzt_json_i64(mzt_json_get(data, "readded"), 0), mzt_json_i64(mzt_json_get(data, "skipped"), 0)), false);
    }
    static const char *const labels[] = {"Add missing tracks", "Sync all changes", "Move tracks in Manual order",
                                         "Switch to Manual", "Rebuild newest tracks"};
    static const char *const capabilities[] = {NULL, "can_sync", "can_manual", "can_switch_manual", "can_readd"};
    if (!loss && !selected && !creating) {
        for (size_t i = 0; i < sizeof(edit_modes)/sizeof(*edit_modes); ++i) {
            if (strcmp(e->mode, edit_modes[i]) && (!i || edit_flag(data, capabilities[i])))
                edit_button(l, mzt_arena_printf(ui, "Preview: %s", labels[i]), EDIT_MODE, (int)i);
        }
    }
    edit_note(l, workflow_text(data, "warning"), true);
    bool conversion = !strcmp(e->mode, "switch-manual");
    if (creating) {
        const mzt_json *items = mzt_json_get(data, "items");
        size_t n = mzt_json_len(items);
        if (!n) edit_note(l, "Creates an empty playlist on the service.", false);
        for (size_t i = 0; i < n; ++i) {
            const mzt_json *row = mzt_json_at(items, i);
            const char *title = workflow_text(row, "title");
            if (edit_visible(l)) {
                gishur_box box = playlist_box(l->x, l->y, l->w, 24);
                const char *line = mzt_arena_printf(ui, "%zu   %s", i + 1, *title ? title : workflow_text(row, "item"));
                dlg_emit_playlist_line(ui, l->elem++, &box, line, ui->theme->text_primary, l->clip);
                (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_INFO, &box, DACT_REMOTE_PUSH, (int)i, -3, line, false, false);
            }
            l->y += 24;
        }
    } else if (selected) {
        edit_note(l, "All other entries keep their positions relative to one another. Additions and moves stay local.", false);
    } else if (syncing) {
        edit_note(l, edit_flag(data, "partial_source")
            ? "Partial local read: additions and renames are included; removals require a complete local read."
            : "Applies additions, removals, moves, and rename in one verified service update.", false);
    } else if (conversion) {
        edit_note(l, "Switching to Manual changes the service sort and can reveal a different order. Review that order separately.", true);
    } else if (edit_is_readd(data)) {
        if (!*workflow_text(data, "warning"))
            edit_note(l, "Re-adding replaces upstream dates and may lose item metadata. Local recovery cannot restore service dates or metadata.", true);
    } else {
        edit_note(l, !strcmp(e->mode, "manual") ? "Move existing tracks only. Add missing tracks separately."
            : "Add missing tracks only. Keep existing membership and sort.", false);
    }
    const mzt_json *affected = mzt_json_get(data, "affected");
    for (size_t i = 0; i < mzt_json_len(affected); ++i) {
        const mzt_json *row = mzt_json_at(affected, i);
        const char *title = workflow_text(row, "title");
        int64_t ms = mzt_json_i64(mzt_json_get(row, "added_at_ms"), -1);
        char date[32] = "Date unknown";
        struct tm utc;
        time_t seconds = (time_t)(ms / 1000);
        if (ms > 0 && gmtime_r(&seconds, &utc)) strftime(date, sizeof(date), "%Y-%m-%d %H:%M UTC", &utc);
        if (edit_visible(l)) {
            gishur_box box = playlist_box(l->x, l->y, l->w, 24);
            const char *line = (selected || syncing) ? mzt_arena_printf(ui, "Remove #%" PRId64 "   %s",
                mzt_json_i64(mzt_json_get(row, "position"), 0), *title ? title : workflow_text(row, "item"))
                : mzt_arena_printf(ui, "%zu   %s", i + 1, *title ? title : workflow_text(row, "item"));
            dlg_emit_playlist_line(ui, l->elem++, &box, line, ui->theme->text_primary, l->clip);
            (void)dlg_hits_push_clipped(&ui->dlg, MZT_DHIT_INFO, &box, DACT_REMOTE_PUSH, (int)i, -3, line, false, false);
        }
        l->y += 23;
        if (edit_visible(l)) edit_note(l, date, false);
        else l->y += 25;
    }
    if (edit_review_valid(e, data)) {
        if (loss) {
            edit_note(l, "Confirm permanent loss of the original dates for these tracks.", true);
            edit_button(l, "Re-add and lose original dates", EDIT_READD, 0);
        } else if (creating) {
            edit_button(l, "Confirm create playlist", EDIT_CONFIRM, 0);
        } else if (selected) {
            edit_note(l, "Verified changes also update this local playlist if the draft is unchanged.", false);
            edit_button(l, !mzt_json_len(affected) ? "Confirm service rename"
                : *workflow_text(data, "new_title") ? "Confirm service removals and rename"
                : "Confirm service removals", EDIT_CONFIRM, 0);
        } else if (syncing) {
            edit_button(l, "Confirm upstream sync", EDIT_CONFIRM, 0);
        } else edit_button(l, edit_is_readd(data) ? "Continue to date loss confirmation..."
            : conversion ? "Confirm switch to Manual" : "Confirm upstream changes", EDIT_CONFIRM, 0);
    } else edit_note(l, "No changes ready to apply.", false);
    edit_button(l, "Choose another destination", EDIT_REMOTE, 0);
    if (e->id) edit_button(l, "Back to local changes", EDIT_BACK, 0);
}

static float edit_emit(mzt_ui *ui, const mzt_ipc_state *st, float y, uint32_t *elem, uint16_t clip) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_playlist_editor *e = d->editor;
    edit_layout l = {ui, d->body_rect.x, y, d->body_rect.width - 10, *elem, clip};
    d->editor_focus = -1;
    if (!e || !st || e->generation != st->connection_generation || st->conn != MZT_CONN_CONNECTED) {
        edit_note(&l, "Reopen the playlist after reconnecting.", true);
    } else {
        bool remote = e->page >= EDIT_ACCOUNTS;
        uint64_t serial = remote ? e->remote_serial : e->local_serial;
        const mzt_workflow_reply *reply = &st->workflows[remote ? MZT_WORKFLOW_REMOTE : MZT_WORKFLOW_DRAFT];
        const mzt_json *data = edit_reply(e, st, remote);
        if (serial && reply->serial == serial && reply->pending) {
            edit_note(&l, e->page == EDIT_RESULT ? "Waiting for upstream verification..." : "Loading...", false);
        } else if (!data || !edit_flag(data, "ok") || !edit_prepare(ui, data)) {
            const char *message = workflow_text(data, "message");
            if (!*message) message = workflow_text(data, "error");
            edit_note(&l, *message ? message : "The review is unavailable. Read the current version again.", true);
            if (e->page == EDIT_RESULT)
                edit_note(&l, "Check actual changes on the service before retrying. Local edits are kept.", true);
            if (remote) edit_button(&l, "Start a fresh review", EDIT_REMOTE, 0);
            if (e->id) edit_button(&l, "Reload local draft", EDIT_READ, 0);
        } else {
            e->shown = serial;
            l.y = d->body_rect.y - (float)d->scroll_y;
            if (e->queue_bound && (e->page == EDIT_REVIEW || e->page == EDIT_LOSS) &&
                st->queue_revision && st->queue_revision != e->queue_revision) {
                edit_note(&l, "Queue changed. Read the current version before reviewing again.", true);
                edit_button(&l, e->id ? "Reload local draft" : "Start a fresh review", e->id ? EDIT_READ : EDIT_REMOTE, 0);
            } else if (remote) edit_remote_view(&l, data, edit_reply(e, st, false));
            else edit_local_view(&l, data, st);
            for (int i = 0; i < d->hit_count; ++i) {
                const mzt_dlg_hit *h = &d->hits[i];
                if (h->kind != MZT_DHIT_NONE && h->action_id == DACT_REMOTE_PUSH &&
                    h->aux == e->focus_op && h->index == e->focus_index) {
                    d->editor_focus = i;
                    mzt_emit_border(ui, l.elem++, &h->rect, 4, 2, ui->theme->accent, clip);
                    break;
                }
            }
        }
    }
    *elem = l.elem;
    return l.y;
}

static bool edit_keyboard(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod, mzt_ipc *ipc, SDL_Window *win) {
    mzt_dialog_state *d = &ui->dlg;
    mzt_playlist_editor *e = d->editor;
    if (!e || (d->inputs[0].focused && key != SDLK_TAB)) return false;
    if (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN || key == SDLK_HOME || key == SDLK_END) {
        double delta = fmax(28, d->body_rect.height - 40);
        mzt_smooth_cancel(&d->smooth);
        d->scroll_y = key == SDLK_HOME ? 0 : key == SDLK_END ? d->max_scroll :
            fmax(0, fmin(d->max_scroll, d->scroll_y + (key == SDLK_PAGEUP ? -delta : delta)));
        d->editor_focus = e->focus_op = -1;
        return true;
    }
    if (key == SDLK_TAB || key == SDLK_UP || key == SDLK_DOWN) {
        int step = (key == SDLK_UP || (key == SDLK_TAB && (mod & SDL_KMOD_SHIFT))) ? -1 : 1;
        int index = d->editor_focus;
        if (d->inputs[0].focused) {
            for (int i = 0; i < d->hit_count; ++i) if (d->hits[i].kind == MZT_DHIT_TEXT_INPUT) index = i;
        }
        if (index < 0 && step < 0) index = d->hit_count;
        for (int i = 0; i < d->hit_count; ++i) {
            index = (index + d->hit_count + step) % d->hit_count;
            const mzt_dlg_hit *h = &d->hits[index];
            if (h->kind == MZT_DHIT_NONE || h->kind == MZT_DHIT_CLOSE) continue;
            dlg_focus_input(ui, h->kind == MZT_DHIT_TEXT_INPUT ? h->index : -1, win);
            e->focus_op = h->kind == MZT_DHIT_TEXT_INPUT ? -1 : h->aux;
            e->focus_index = h->index;
            d->editor_focus = index;
            break;
        }
        return true;
    }
    if (key == SDLK_SPACE || key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        if (d->editor_focus >= 0 && d->editor_focus < d->hit_count) {
            const mzt_dlg_hit *h = &d->hits[d->editor_focus];
            if (h->kind != MZT_DHIT_NONE && h->action_id == DACT_REMOTE_PUSH)
                edit_activate(ui, h, mzt_ipc_get_state(ipc), win);
        }
        return true;
    }
    return false;
}
