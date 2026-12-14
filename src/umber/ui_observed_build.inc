static const char *observed_group_name(mzt_ui *ui, const mzt_ipc_state *ipc,
                                       const mzt_json *r, const char *digest) {
    if (mzt_json_bool(mzt_json_get(r, "independent"), false)) return "Local copies";
    const char *provider = mzt_obs_text(r, "service");
    const char *account = mzt_obs_text(r, "live_connection");
    for (size_t i = 0; i < ipc->extension_count; ++i) {
        const mzt_ext_info *ext = &ipc->extensions[i];
        if (strcmp(mzt_obs_text(r, "extension"), ext->id)) continue;
        if (ext->name[0]) provider = ext->name;
        for (int j = 0; j < ext->connection_count; ++j) {
            const mzt_ext_conn *c = &ext->connections[j];
            if (!*account || strcmp(c->connection, account) || !c->account_label[0]) continue;
            return mzt_arena_printf(ui, "%s · %s", provider, c->account_label);
        }
    }
    return mzt_arena_printf(ui, "%s · Account %.6s", provider, digest);
}

static const char *observed_coverage(const mzt_json *r) {
    if (!strcmp(mzt_obs_text(r, "collection_kind"), "generated")) return "Saved segment";
    if (!mzt_json_bool(mzt_json_get(r, "complete"), false)) return "Partial";
    return "Complete";
}

static void observed_sidebar(mzt_ui *ui, const mzt_ipc_state *ipc) {
    mzt_observed_view *o = &ui->observed;
    const mzt_workflow_reply *list = &ipc->workflows[MZT_WORKFLOW_OBS_LIST];
    const mzt_json *rows = mzt_json_get(list->data, "playlists");
    const size_t n = mzt_json_len(rows);
    if (!n || n > INT_MAX || !mzt_json_bool(mzt_json_get(list->data, "ok"), false)) return;
    /* The workflow slot keeps its previous reply until the replacement arrives. */
    if (!o->next || list->pending || o->indexed_serial != list->serial) {
        int *next = realloc(o->next, n * sizeof(*next));
        if (!next) return;
        o->next = next;
        for (size_t g = 0; g < o->group_count; ++g) o->groups[g].count = 0;
        for (int i = 0; i < (int)n; ++i) {
            const mzt_json *r = mzt_json_at(rows, (size_t)i);
            const char *id = mzt_obs_text(r, "id");
            if (!*id || strlen(id) >= sizeof(o->id)) continue;
            int index = mzt_observed_group_index(ui, r);
            if (index < 0) continue;
            mzt_observed_group *group = &o->groups[index];
            if (group->count) next[group->last] = i;
            else group->first = i;
            group->last = i;
            ++group->count;
            next[i] = -1;
        }
        o->indexed_serial = list->pending ? 0 : list->serial;
    }
    for (size_t g = 0; g < o->group_count; ++g) {
        const mzt_observed_group *group = &o->groups[g];
        if (!group->count) continue;
        const mzt_json *first = mzt_json_at(rows, (size_t)group->first);
        const char *name = observed_group_name(ui, ipc, first, group->digest);
        const char *public_name = mzt_json_bool(mzt_json_get(first, "independent"), false) ? "Local copies" :
            mzt_arena_printf(ui, "%s · Account %.6s", mzt_obs_text(first, "service"), group->digest);
        if (!push_pl_sb_entry(ui, MZT_PL_SB_PROVIDER, (int)g, 0, group->count, name, public_name, group->digest)) break;
        if (group->folded) continue;
        for (int i = group->first; i >= 0; i = o->next[i]) {
            const mzt_json *r = mzt_json_at(rows, (size_t)i);
            char sub[256];
            snprintf(sub, sizeof(sub), "%s%s", mzt_json_bool(mzt_json_get(r, "local"), false) ?
                     "Local · " : "", observed_coverage(r));
            if (!push_pl_sb_entry(ui, MZT_PL_SB_OBSERVED, i, 0, (int)mzt_json_i64(mzt_json_get(r, "count"), 0),
                                  mzt_obs_text(r, "title"), sub, mzt_obs_text(r, "id"))) return;
        }
    }
}

static void observed_summary(mzt_ui *ui, const mzt_ipc_state *ipc, const mzt_json *record) {
    mzt_observed_view *o = &ui->observed;
    const char *revision = mzt_obs_text(record, "revision");
    if (strcmp(o->id, o->frame_id) || (strcmp(o->frame_revision, revision) &&
        (!o->page_revision[0] || strcmp(o->page_revision, revision)))) mzt_sel_clear(ui);
    if (!ipc->workflows[MZT_WORKFLOW_OBS_READ].pending) o->page_revision[0] = '\0';
    cat_copy(o->frame_id, sizeof(o->frame_id), o->id);
    cat_copy(o->frame_revision, sizeof(o->frame_revision), revision);
    if (!record) {
        cat_copy(o->summary, sizeof(o->summary), ipc->workflows[MZT_WORKFLOW_OBS_READ].pending ?
                 "Opening saved playlist..." : "Saved playlist unavailable");
        return;
    }
    char date[64], total[48] = "";
    playlist_date(date, sizeof(date), "%Y-%m-%d %H:%M:%S", mzt_json_i64(mzt_json_get(record, "observed_at_ms"), 0));
    int64_t count = mzt_json_i64(mzt_json_get(record, "total_count"), -1);
    if (count >= 0 && !mzt_json_bool(mzt_json_get(record, "complete"), false))
        snprintf(total, sizeof(total), " of %lld", (long long)count);
    const char *order = mzt_obs_text(record, "ordering");
    snprintf(o->summary, sizeof(o->summary), "%s · %s · %zu%s tracks%s%s · %s · %s",
             o->revision[0] ? "History" : mzt_json_bool(mzt_json_get(record, "local"), false) ?
             "Local" : "Saved", observed_coverage(record), mzt_json_len(mzt_json_get(record, "items")),
             total, *order ? " · " : "", order, date, mzt_obs_text(record, "title"));
}

static void observed_toolbar(mzt_ui *ui, const mzt_ipc_state *ipc, gishur_node_idx parent) {
    gishur_decl summary = gishur_decl_default(gishur_id_make(ID_TOOLBAR_SUMMARY), parent);
    summary.width = gishur_size_grow(0, 0);
    summary.height = gishur_size_fixed(28);
    mzt_push_node(ui->gctx, &summary);
    gishur_decl bar = gishur_decl_default(gishur_id_make(ID_VIEW_TOOLBAR), parent);
    bar.axis = GISHUR_AXIS_HORIZONTAL;
    bar.cross_align = GISHUR_ALIGN_CENTER;
    bar.width = gishur_size_grow(0, 0);
    bar.height = gishur_size_fixed(34);
    bar.gap = 6;
    bar.padding = gishur_edges_xy(6, 4);
    gishur_node_idx buttons = mzt_push_node(ui->gctx, &bar);
    for (uint64_t action = ID_OBS_PLAY; action <= ID_OBS_RECOVER; ++action) {
        const char *label = mzt_observed_label(ui, ipc, action);
        if (!label) continue;
        gishur_decl b = gishur_decl_default(gishur_id_make(action), buttons);
        b.width = gishur_size_grow(0, mzt_measure_text_w(ui, label, STYLE_SMALL_BOLD) + 24);
        b.height = gishur_size_fixed(26);
        mzt_push_node(ui->gctx, &b);
    }
}

static void observed_track(const mzt_json *row, mzt_track *tr) {
    *tr = (mzt_track){.effective_rating = -1};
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
    tr->duration_sec = mzt_json_num(mzt_json_get(row, "duration_ms"), 0) / 1000.0;
}

static void observed_edit_button(mzt_ui *ui, const mzt_ipc_state *ipc, gishur_box b,
                                 const gishur_box *vp, uint16_t clip, bool hover) {
    const char *id = mzt_observed_extension_id(ipc);
    if (!*id) {
        ui->observed.edit_id[0] = '\0';
        return;
    }
    b.x += b.width + 8;
    b.width = mzt_measure_text_w(ui, "Edit playlist", STYLE_SMALL_BOLD) + 24;
    if (b.x + b.width > vp->x + vp->width) return;
    cat_copy(ui->observed.edit_id, sizeof(ui->observed.edit_id), id);
    mzt_emit_kv_button(ui, ID_LIST_VIEWPORT, &b, "Edit playlist", false, false,
                       hover && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &b), clip);
    (void)mzt_ext_hits_push_clipped(ui, MZT_EXT_HIT_EDIT_OBSERVED, &b, vp, 0, 0);
}
