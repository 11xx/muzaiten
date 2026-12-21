/* Saved playlist identities and live catalogue visits have separate lifetimes.
 * Only a freshly matched route can resolve a saved reference for playback. */
const char *mzt_obs_text(const mzt_json *row, const char *key) {
    const mzt_json *v = mzt_json_get(row, key);
    const char *s = mzt_json_str(v, "");
    return strlen(s) == mzt_json_len(v) ? s : "";
}

static bool observed_id(const char *id) {
    return id[0] && strlen(id) < sizeof(((mzt_observed_view *)0)->id);
}

int mzt_observed_group_index(mzt_ui *ui, const mzt_json *summary) {
    mzt_observed_view *o = &ui->observed;
    const char *service = mzt_obs_text(summary, "service");
    const char *account = mzt_obs_text(summary, "account");
    const bool local = mzt_json_bool(mzt_json_get(summary, "independent"), false);
    if (!local && (!*service || !*account)) return -1;
    char key[256], digest[65];
    int n = local ? snprintf(key, sizeof(key), "local") :
        snprintf(key, sizeof(key), "%zu:%s%s", strlen(service), service, account);
    if (n < 0 || (size_t)n >= sizeof(key)) return -1;
    mzt_sha256_hex((const uint8_t *)key, (size_t)n, digest);
    for (size_t i = 0; i < o->group_count; ++i)
        if (!strcmp(o->groups[i].digest, digest)) return (int)i;
    if (o->group_count >= INT_MAX) return -1;
    mzt_observed_group *groups = realloc(o->groups, (o->group_count + 1) * sizeof(*groups));
    if (!groups) return -1;
    o->groups = groups;
    mzt_observed_group *group = &groups[o->group_count];
    strcpy(group->digest, digest);
    group->folded = false;
    group->count = 0;
    return (int)o->group_count++;
}

bool mzt_observed_toggle(mzt_ui *ui, int group, const char *digest) {
    if ((size_t)group >= ui->observed.group_count) return false;
    mzt_observed_group *g = &ui->observed.groups[group];
    if (strcmp(g->digest, digest)) return false;
    g->folded = !g->folded;
    return true;
}

const mzt_json *mzt_observed_record(const mzt_ui *ui, const mzt_ipc_state *st) {
    const mzt_observed_view *o = &ui->observed;
    if (!st || !o->id[0]) return NULL;
    if (!o->frame_revision[0] && st->workflows[MZT_WORKFLOW_OBS_READ].pending) return NULL;
    const mzt_json *record = st->workflows[MZT_WORKFLOW_OBS_READ].data;
    const char *rev = mzt_obs_text(record, "revision");
    if (!mzt_json_bool(mzt_json_get(record, "ok"), false) ||
        strcmp(mzt_obs_text(record, "id"), o->id) || !observed_id(rev) ||
        (o->revision[0] && strcmp(rev, o->revision))) return NULL;
    return record;
}

bool mzt_observed_frame_current(const mzt_ui *ui, const mzt_ipc_state *st) {
    const mzt_json *record = mzt_observed_record(ui, st);
    return record && !strcmp(ui->observed.frame_id, ui->observed.id) &&
        !strcmp(ui->observed.frame_revision, mzt_obs_text(record, "revision"));
}

static bool live_playlist(const mzt_ipc_state *st) {
    return st && !st->ext_cached && st->ext_route_open && st->ext_in_detail && st->ext_has_detail_root &&
        !strcmp(st->ext_detail_root.kind, "playlist") && st->ext_detail_serial &&
        st->ext_session_route[0] && !strcmp(st->ext_session_route, st->ext_route_id) &&
        !strcmp(st->ext_page_session.extension_id, st->ext_active_id) &&
        st->ext_connection_id[0] && !strcmp(st->ext_page_session.connection_id, st->ext_connection_id);
}

const char *mzt_observed_extension_id(const mzt_ipc_state *st) {
    if (!live_playlist(st)) return "";
    const mzt_json *rows = mzt_json_get(st->workflows[MZT_WORKFLOW_OBS_LIST].data, "playlists");
    for (size_t i = 0; i < mzt_json_len(rows); ++i) {
        const mzt_json *r = mzt_json_at(rows, i);
        const mzt_json *source = mzt_json_get(mzt_json_get(r, "item"), "source");
        if (!strcmp(mzt_obs_text(r, "extension"), st->ext_active_id) &&
            !strcmp(mzt_obs_text(r, "live_connection"), st->ext_connection_id) &&
            !strcmp(mzt_obs_text(r, "service"), st->ext_detail_root.service) &&
            !strcmp(mzt_obs_text(r, "key"), st->ext_detail_root.key) &&
            !strcmp(mzt_obs_text(source, "item"), st->ext_detail_root.item_type) &&
            observed_id(mzt_obs_text(r, "id"))) return mzt_obs_text(r, "id");
    }
    return "";
}

static bool observed_request(mzt_ui *ui, mzt_ipc *ipc, mzt_workflow slot,
                             const char *playlist, const char *revision) {
    const char *action = slot == MZT_WORKFLOW_OBS_RECOVER ? "recover" :
                         slot == MZT_WORKFLOW_OBS_HISTORY ? "history" : "read";
    char id[800], rev[800], title[1600] = "", args[3500];
    if (!mzt_json_quote(playlist, id, sizeof(id)) ||
        !mzt_json_quote(revision, rev, sizeof(rev))) return false;
    if (slot == MZT_WORKFLOW_OBS_RECOVER) {
        const mzt_json *record = mzt_observed_record(ui, mzt_ipc_get_state(ipc));
        const char *name = mzt_arena_printf(ui, "Recovered %s", mzt_obs_text(record, "title"));
        if (!name || !name[0] || !mzt_json_quote(name, title, sizeof(title)))
            strcpy(title, "\"Recovered playlist\"");
    }
    int n = snprintf(args, sizeof(args), "{\"action\":\"%s\",\"id\":%s%s%s%s%s}", action, id,
                     *revision ? ",\"revision\":" : "", *revision ? rev : "",
                     *title ? ",\"title\":" : "", title);
    if (n > 0 && (size_t)n < sizeof(args) && mzt_ipc_workflow_request(ipc, slot, "observed-playlists", args))
        return true;
    mzt_ui_set_notice(ui, "Could not request the saved playlist. Try again.");
    return false;
}

static bool observed_read(mzt_ui *ui, mzt_ipc *ipc, const char *id, const char *revision) {
    if (!observed_request(ui, ipc, MZT_WORKFLOW_OBS_READ, id, revision)) return false;
    cat_copy(ui->observed.revision, sizeof(ui->observed.revision), revision);
    ui->observed.frame_revision[0] = '\0';
    ui->observed.page_serial = 0;
    ui->observed.page_revision[0] = '\0';
    mzt_sel_clear(ui);
    ui->library_scroll_y = 0;
    mzt_smooth_cancel(&ui->list_smooth);
    return true;
}

bool mzt_observed_select(mzt_ui *ui, mzt_ipc *ipc, int row) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!st || row < 0 || row >= ui->pl_sb_count) return false;
    const mzt_pl_sb_entry *entry = &ui->pl_sb_entries[row];
    const mzt_json *list = mzt_json_get(st->workflows[MZT_WORKFLOW_OBS_LIST].data, "playlists");
    const mzt_json *summary = mzt_json_at(list, (size_t)entry->index);
    if (entry->kind != MZT_PL_SB_OBSERVED || !entry->key[0] ||
        strcmp(entry->key, mzt_obs_text(summary, "id"))) return false;
    if (!observed_read(ui, ipc, entry->key, "")) return false;
    mzt_ui_select_playlist(ui, st, -1, NULL);
    mzt_pl_sb_sel_clear(ui);
    ui->pl_sb_sel_anchor = -1;
    ui->pl_sb_focus_row = row;
    ui->playlist_items_focused = false;
    strcpy(ui->observed.id, entry->key);
    observed_request(ui, ipc, MZT_WORKFLOW_OBS_HISTORY, entry->key, "");
    return true;
}

static void observed_sync(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st) {
    mzt_observed_view *o = &ui->observed;
    const mzt_workflow_reply *copy = &st->workflows[MZT_WORKFLOW_OBS_RECOVER];
    if (o->recover_serial && !copy->pending) {
        if (o->recover_serial == copy->serial && mzt_json_bool(mzt_json_get(copy->data, "ok"), false)) {
            ++o->refresh;
            mzt_ui_set_notice(ui, "Restored a separate playlist in Local copies.");
        }
        o->recover_serial = 0;
    }
    const mzt_workflow_reply *saved_reply = &st->workflows[MZT_WORKFLOW_OBS_SAVE];
    if (o->save_serial && !saved_reply->pending) {
        if (o->save_serial == saved_reply->serial) {
            if (mzt_json_bool(mzt_json_get(saved_reply->data, "ok"), false)) {
                ++o->refresh;
                mzt_ui_set_notice(ui, mzt_json_bool(mzt_json_get(saved_reply->data, "independent"), false)
                                      ? "Saved local copy of playlist"
                                      : "Saved playlist");
            } else {
                const char *err = mzt_obs_text(saved_reply->data, "error");
                mzt_ui_set_notice(ui, *err ? err : "Could not save playlist copy");
            }
        }
        o->save_serial = 0;
    }
    const bool saved = ui->view == MZT_VIEW_PLAYLISTS;
    if (o->page_serial && !st->ext_loading) {
        if (saved && live_playlist(st) && st->ext_detail_serial != o->page_serial &&
            !strcmp(o->id, mzt_observed_extension_id(st)) && st->ext_observed_revision[0]) {
            cat_copy(o->page_revision, sizeof(o->page_revision), st->ext_observed_revision);
            ++o->refresh;
        }
        o->page_serial = 0;
    }
    const bool live = ui->view == MZT_VIEW_EXTENSIONS && live_playlist(st) && !st->ext_loading;
    if (!saved && !live) return;
    const bool new_detail = live && (o->detail_serial != st->ext_detail_serial ||
                                      strcmp(o->route, st->ext_route_id));
    if (o->requested && !new_detail && o->connection == st->connection_generation &&
        o->push == st->playlists_push_rev && o->extensions_push == st->extensions_push_rev &&
        o->seen_refresh == o->refresh) return;
    o->requested = true;
    o->connection = st->connection_generation;
    o->push = st->playlists_push_rev;
    o->extensions_push = st->extensions_push_rev;
    o->seen_refresh = o->refresh;
    if (live) {
        o->detail_serial = st->ext_detail_serial;
        cat_copy(o->route, sizeof(o->route), st->ext_route_id);
    }
    if (!mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_OBS_LIST, "observed-playlists", "{\"action\":\"list\"}"))
        mzt_ui_set_notice(ui, "Saved playlists unavailable. Reopen Playlists to retry.");
    if (saved && o->id[0]) {
        observed_request(ui, ipc, MZT_WORKFLOW_OBS_READ, o->id, o->revision);
        observed_request(ui, ipc, MZT_WORKFLOW_OBS_HISTORY, o->id, "");
    }
}

static bool observed_visit(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, const mzt_json *record) {
    const char *ext = mzt_obs_text(record, "extension");
    const char *account = mzt_obs_text(record, "live_connection");
    const mzt_json *root = mzt_json_get(record, "item");
    const mzt_json *source = mzt_json_get(root, "source");
    const char *service = mzt_obs_text(source, "service");
    const char *item = mzt_obs_text(source, "item");
    const char *key = mzt_obs_text(source, "key");
    mzt_ext_nav_entry target = {.is_detail = true};
    if (!*ext || !*account || !*service || !*item || !*key ||
        strcmp(mzt_obs_text(root, "kind"), "playlist") || strcmp(service, mzt_obs_text(record, "service")) ||
        strcmp(key, mzt_obs_text(record, "key")) || strlen(ext) >= sizeof(target.extension_id) ||
        strlen(account) >= sizeof(target.observed_account) || strlen(service) >= sizeof(target.service) ||
        strlen(item) >= sizeof(target.item_type) || strlen(key) >= sizeof(target.key)) return false;
    if (st->ext_route_open && !strcmp(st->ext_active_id, ext) &&
        st->ext_connection_id[0] && strcmp(account, st->ext_connection_id)) return false;
    /* Preserve the route's accepted prefix and its opaque cursor on return.
     * Paging still needs directional input or an explicit request. */
    mzt_ext_history *h = ui->ext_history;
    if (h && h->count && !strcmp(h->extension_id, ext) && !st->ext_loading && st->ext_has_more &&
        !strcmp(mzt_observed_extension_id(st), ui->observed.id)) {
        mzt_ext_visit *current = &h->visits[h->cursor];
        if (current->entry.is_detail && !strcmp(current->entry.service, service) &&
            !strcmp(current->entry.item_type, item) && !strcmp(current->entry.key, key)) {
            strcpy(current->entry.observed_account, account);
            current->scroll_y = ui->ext_scroll_y;
            ext_show_visit(ui, ipc, st, false);
            return true;
        }
    }
    const mzt_ext_info *provider = NULL;
    for (size_t i = 0; i < st->extension_count; ++i)
        if (!strcmp(st->extensions[i].id, ext)) provider = &st->extensions[i];
    int dest = mzt_ext_find_dest_index(provider, "playlists");
    if (dest < 0) dest = 0;
    h = ext_history_for(ui, ext);
    if (!h) return false;
    ext_save_visit_scroll(ui);
    mzt_ext_visit base = ext_base_visit(ext, dest, resolve_ext_dest_id(provider, dest), NULL);
    if (!ext_append_visit(h, &base)) return false;
    target = base.entry;
    target.is_detail = true;
    strcpy(target.observed_account, account);
    strcpy(target.service, service);
    strcpy(target.item_type, item);
    strcpy(target.key, key);
    strcpy(target.kind, "playlist");
    cat_copy(target.title, sizeof(target.title), mzt_obs_text(record, "title"));
    mzt_ext_visit detail = {.entry = target, .destination_index = dest, .parent = h->cursor};
    if (!ext_append_visit(h, &detail)) return false;
    ui->ext_history = h;
    ext_show_visit(ui, ipc, st, true);
    return true;
}

static const char *observed_neighbor(const mzt_ui *ui, const mzt_ipc_state *st, int delta) {
    const mzt_workflow_reply *reply = &st->workflows[MZT_WORKFLOW_OBS_HISTORY];
    const mzt_json *rows = mzt_json_get(reply->data, "playlists");
    const char *rev = mzt_obs_text(mzt_observed_record(ui, st), "revision");
    if (reply->pending) return NULL;
    for (size_t i = 0; i < mzt_json_len(rows); ++i) {
        const mzt_json *row = mzt_json_at(rows, i);
        if (strcmp(mzt_obs_text(row, "id"), ui->observed.id) || strcmp(mzt_obs_text(row, "revision"), rev)) continue;
        if (!i && delta < 0) return NULL;
        const mzt_json *next = mzt_json_at(rows, delta < 0 ? i - 1 : i + 1);
        const char *target = mzt_obs_text(next, "revision");
        if (!strcmp(mzt_obs_text(next, "id"), ui->observed.id) && observed_id(target)) return target;
    }
    return NULL;
}

const char *mzt_observed_label(const mzt_ui *ui, const mzt_ipc_state *st, uint64_t action) {
    const mzt_json *r = mzt_observed_record(ui, st);
    bool historical = ui->observed.revision[0] != '\0';
    if (action == ID_OBS_CURRENT && !st->workflows[MZT_WORKFLOW_OBS_READ].pending)
        return historical ? "Current" : "Reload";
    if (!r) return NULL;
    if (action == ID_OBS_OPEN && !historical && !mzt_json_bool(mzt_json_get(r, "independent"), false))
        return mzt_json_bool(mzt_json_get(r, "complete"), false) ? "Open online" : "Continue online";
    if (action == ID_OBS_PLAY && !historical && mzt_json_len(mzt_json_get(r, "items"))) return "Play";
    if (action == ID_OBS_EXPORT) return "Export MZT";
    if (action == ID_OBS_EDIT && !historical) return "Edit playlist";
    if (action == ID_OBS_OLDER && observed_neighbor(ui, st, 1)) return "Older";
    if (action == ID_OBS_NEWER && observed_neighbor(ui, st, -1)) return "Newer";
    if (action == ID_OBS_RECOVER && !st->workflows[MZT_WORKFLOW_OBS_RECOVER].pending) return "Restore copy";
    return NULL;
}

void mzt_observed_action(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, uint64_t action) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!st || !ui->observed.id[0] || !mzt_observed_label(ui, st, action)) return;
    if (action == ID_OBS_CURRENT) {
        observed_read(ui, ipc, ui->observed.id, "");
        observed_request(ui, ipc, MZT_WORKFLOW_OBS_HISTORY, ui->observed.id, "");
        return;
    }
    if (!mzt_observed_frame_current(ui, st)) return;
    const mzt_json *record = mzt_observed_record(ui, st);
    if (action == ID_OBS_PLAY) {
        (void)mzt_observed_play(ui, ipc, -1);
    } else if (action == ID_OBS_EXPORT) {
        mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EXPORT_OBSERVED, NULL, NULL, NULL, ipc, win);
        cat_copy(ui->dlg.pl_observed_id, sizeof(ui->dlg.pl_observed_id), ui->observed.frame_id);
        cat_copy(ui->dlg.pl_observed_revision, sizeof(ui->dlg.pl_observed_revision), ui->observed.frame_revision);
    } else if (action == ID_OBS_OPEN) {
        if (!observed_visit(ui, ipc, st, record))
            mzt_ui_set_notice(ui, "Open the matching provider account in Extensions and try again.");
    } else if (action == ID_OBS_EDIT) {
        mzt_dialogs_open_observed_edit(ui, ui->observed.id, ipc, win);
    } else if (action == ID_OBS_RECOVER) {
        if (observed_request(ui, ipc, MZT_WORKFLOW_OBS_RECOVER, ui->observed.id, mzt_obs_text(record, "revision")))
            ui->observed.recover_serial = st->workflows[MZT_WORKFLOW_OBS_RECOVER].serial;
    } else {
        const char *revision = observed_neighbor(ui, st, action == ID_OBS_OLDER ? 1 : -1);
        if (revision) observed_read(ui, ipc, ui->observed.id, revision);
    }
}

bool mzt_observed_play(mzt_ui *ui, mzt_ipc *ipc, int row) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const mzt_observed_view *o = &ui->observed;
    if (!st || o->revision[0] || !mzt_observed_frame_current(ui, st) ||
        st->workflows[MZT_WORKFLOW_OBS_PLAY].pending || st->workflows[MZT_WORKFLOW_OBS_READ].pending) return false;
    char id[800], rev[800], occurrence[800], args[2600];
    if (!mzt_json_quote(o->frame_id, id, sizeof(id)) ||
        !mzt_json_quote(o->frame_revision, rev, sizeof(rev))) return false;
    if (row >= 0) {
        const mzt_json *items = mzt_json_get(mzt_observed_record(ui, st), "items");
        const mzt_json *item = mzt_json_at(items, (size_t)row);
        const char *oid = mzt_obs_text(item, "occurrence_id");
        const char *status = mzt_obs_text(item, "playable");
        if (!observed_id(oid) || !mzt_json_quote(oid, occurrence, sizeof(occurrence)) ||
            !strcmp(status, "unplayable") || !strcmp(status, "unavailable") ||
            !mzt_json_bool(mzt_json_get(item, "playable"), true)) {
            mzt_ui_set_notice(ui, "This saved track is unavailable.");
            return false;
        }
    }
    int n = snprintf(args, sizeof(args), "{\"action\":\"play\",\"id\":%s,\"revision\":%s%s%s}",
                     id, rev, row >= 0 ? ",\"occurrence_id\":" : "", row >= 0 ? occurrence : "");
    if (n > 0 && (size_t)n < sizeof(args) &&
        mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_OBS_PLAY, "observed-playlists", args)) return true;
    mzt_ui_set_notice(ui, "Could not request playback. Check the connection.");
    return false;
}

/* A cursor is reusable only for the exact saved prefix its live route admitted.
 * Let the ordinary catalogue append publish the next saved revision in place. */
void mzt_observed_page_input(mzt_ui *ui, mzt_ipc *ipc, double delta) {
    const mzt_ipc_state *st = ipc ? mzt_ipc_get_state(ipc) : NULL;
    mzt_observed_view *o = &ui->observed;
    if (delta <= 0 || ui->view != MZT_VIEW_PLAYLISTS || !o->id[0] || o->revision[0] ||
        !live_playlist(st) || st->ext_loading || st->ext_detail_load_failed || st->ext_cursor_expired ||
        st->ext_detail_dynamic || !st->ext_has_more || !st->ext_next_cursor[0] ||
        strcmp(st->ext_collection_kind, "finite") || o->page_serial || ui->ext_page_ticket ||
        !mzt_observed_frame_current(ui, st) || st->workflows[MZT_WORKFLOW_OBS_READ].pending ||
        strcmp(st->ext_observed_revision, o->frame_revision) || strcmp(mzt_observed_extension_id(st), o->id) ||
        mzt_has_any_overlay(ui)) return;
    const mzt_json *r = mzt_observed_record(ui, st);
    if (mzt_json_bool(mzt_json_get(r, "complete"), true) || mzt_json_bool(mzt_json_get(r, "local"), false) ||
        mzt_json_bool(mzt_json_get(r, "independent"), false) || strcmp(mzt_obs_text(r, "collection_kind"), "finite") ||
        mzt_json_u64(mzt_json_get(r, "generation"), 0) != st->ext_page_session.connection_generation ||
        mzt_json_len(mzt_json_get(r, "items")) != st->ext_item_count) return;
    double pending = ui->list_smooth.core ? ush_scroll_pending_distance(ui->list_smooth.core) : 0.0;
    ush_paging paging = {0};
    ush_paging_input input = {
        .remaining_px = fmax(0.0, ui->last_list_max_scroll - ui->library_scroll_y - fmax(0.0, pending)),
        .viewport_px = ui->last_list_viewport_h, .has_more = true
    };
    if (!ush_paging_update(&paging, &input, USH_PAGING_TOWARD_END)) return;
    if (mzt_ipc_ext_catalogue_more(ipc, -1)) o->page_serial = st->ext_detail_serial;
    else mzt_ui_set_notice(ui, "Could not load more. Try Continue online.");
}

static bool obs_extract_ext_id_from_uri(const char *uri, char *out, size_t out_cap) {
    if (out == NULL || out_cap == 0U) return false;
    out[0] = '\0';
    if (uri == NULL || strncmp(uri, "muzaiten-ext:", 13U) != 0) return false;
    const char *p = uri + 13U;
    while (*p == '/') p++;
    const char *end = p;
    while (*end != '\0' && *end != '/' && *end != '?' && *end != '#') end++;
    size_t len = (size_t)(end - p);
    if (len == 0U) return false;
    if (len >= out_cap) len = out_cap - 1U;
    memcpy(out, p, len);
    out[len] = '\0';
    return true;
}

void mzt_observed_track(const mzt_json *row, mzt_track *tr) {
    *tr = (mzt_track){.effective_rating = -1};
    if (row == NULL) return;
    const char *title = mzt_obs_text(row, "title");
    if (!*title) title = mzt_obs_text(row, "name");
    const mzt_json *playable = mzt_json_get(row, "playable");
    bool unavailable = (playable && playable->type == MZT_JSON_BOOL && !playable->u.b) ||
                       !strcmp(mzt_obs_text(row, "playable"), "unplayable") ||
                       !strcmp(mzt_obs_text(row, "playable"), "unavailable");
    snprintf(tr->title, sizeof(tr->title), "%s%s", unavailable ? "[Unavailable] " : "", *title ? title : "Untitled");
    cat_copy(tr->artist, sizeof(tr->artist), mzt_obs_text(row, "artist"));
    const char *album = mzt_obs_text(mzt_json_get(row, "release"), "title");
    cat_copy(tr->album, sizeof(tr->album), *album ? album : mzt_obs_text(row, "album"));
    cat_copy(tr->date, sizeof(tr->date), mzt_obs_text(row, "released"));
    cat_copy(tr->occurrence_id, sizeof(tr->occurrence_id), mzt_obs_text(row, "occurrence_id"));
    cat_copy(tr->path, sizeof(tr->path), mzt_obs_text(row, "path"));
    cat_copy(tr->artwork_key, sizeof(tr->artwork_key), mzt_obs_text(row, "artwork_key"));
    const char *eid = mzt_obs_text(row, "extension_id");
    if (!*eid) eid = mzt_obs_text(row, "ext_id");
    cat_copy(tr->ext_id, sizeof(tr->ext_id), eid);
    if (!tr->ext_id[0] && strncmp(tr->path, "muzaiten-ext:", 13U) == 0) {
        (void)obs_extract_ext_id_from_uri(tr->path, tr->ext_id, sizeof(tr->ext_id));
    }
    cat_copy(tr->ext_connection_id, sizeof(tr->ext_connection_id),
             mzt_obs_text(row, "extension_connection_id"));
    const char *ear = mzt_obs_text(row, "extension_artwork_ref");
    if (!*ear) ear = mzt_obs_text(row, "ext_artwork_ref");
    cat_copy(tr->ext_artwork_ref, sizeof(tr->ext_artwork_ref), ear);
    cat_copy(tr->ext_artwork_sha256, sizeof(tr->ext_artwork_sha256),
             mzt_obs_text(row, "extension_artwork_sha256"));
    cat_copy(tr->recording_id, sizeof(tr->recording_id), mzt_obs_text(row, "recording_id"));
    cat_copy(tr->release_id, sizeof(tr->release_id), mzt_obs_text(row, "release_id"));
    const char *lid = mzt_obs_text(row, "listing_id");
    if (!*lid) lid = mzt_obs_text(row, "extension_listing_id");
    cat_copy(tr->listing_id, sizeof(tr->listing_id), lid);
    tr->duration_sec = mzt_json_num(mzt_json_get(row, "duration_ms"), 0) / 1000.0;
}
