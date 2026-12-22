#include "ui_access.h"
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mzt_access *access_state;
static const ush_access_tree *tree;
static mzt_renderer *renderer;
static mzt_ui *ui;
static mzt_ipc_state *state;

static const ush_access_node *find(const char *id) {
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].id, id)) return &tree->nodes[i];
    return NULL;
}

static const ush_access_node *get(const char *id) {
    const ush_access_node *n = find(id);
    if (!n) fprintf(stderr, "Missing %s on %s\n", id, tree->screen);
    assert(n);
    return n;
}

static const ush_access_node *row(int index) {
    for (size_t i = 0; i < tree->count; ++i)
        if (mzt_access_table_row(ui, tree->nodes[i].id) == index) return &tree->nodes[i];
    return NULL;
}

static void build_sized(int width, int height) {
    umber_frame frame;
    assert(mzt_ui_build_frame(ui, width, height, state, renderer, &frame));
    tree = mzt_access_build(access_state, ui, state, width, height, true);
    assert(tree && tree->count && tree->revision && tree->at_rest);
    assert(!strcmp(tree->nodes[0].role, "window") && !*tree->nodes[0].parent_id);
    int focus = 0;
    for (size_t i = 0; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        assert(n->width > 0 && n->height > 0 && n->x >= 0 && n->y >= 0);
        assert(n->x + n->width <= tree->width && n->y + n->height <= tree->height);
        assert(find(n->id) == n);
        if (!*n->name) fprintf(stderr, "Empty label %s\n", n->id);
        assert(*n->name);
        if (i) assert(get(n->parent_id) < n);
        if (n->flags & USH_ACCESS_FOCUSED) ++focus;
        if (n->flags & USH_ACCESS_PROTECTED) assert(!*n->value && !n->actions);
        if (!(n->flags & USH_ACCESS_ENABLED)) assert(!n->actions);
        const char *fields[] = {n->id, n->parent_id, n->name, n->role, n->description, n->value};
        for (size_t j = 0; j < sizeof(fields) / sizeof(*fields); ++j) {
            assert(!strstr(fields[j], "demo-service-token-masked"));
            assert(!strstr(fields[j], "private-canary"));
        }
    }
    assert(focus <= 1);
    mzt_ui_post_draw_scrub(ui);
}

static void build(int height) { build_sized(1280, height); }

static void queue(void) {
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    strcpy(state->queue_items[1].title, state->queue_items[0].title);
    strcpy(state->queue_items[1].path, state->queue_items[0].path);
    build(480);
    assert(get("frame/tab[queue]")->flags & USH_ACCESS_SELECTED);
    assert(get("queue/list")->actions & USH_ACCESS_SCROLL);
    assert(get("frame/play-pause")->actions & USH_ACCESS_ACTIVATE);
    assert(!strcmp(row(0)->name, row(1)->name) && strcmp(row(0)->id, row(1)->id));
    char first[128], retained[128];
    strcpy(first, row(0)->id);
    strcpy(retained, row(7)->id);
    uint64_t rev = tree->revision;
    build(480);
    assert(tree->revision == rev);
    char old_occurrence[128];
    strcpy(old_occurrence, state->queue_items[1].occurrence_id);
    strcpy(state->queue_items[1].occurrence_id, state->queue_items[0].occurrence_id);
    build(480);
    assert(row(0) && row(1) && strstr(row(1)->id, "#2"));
    strcpy(state->queue_items[1].occurrence_id, old_occurrence);
    mzt_ui_bench_set_scroll(ui, 100, 0, 0, 0, 0, 0);
    build(480);
    assert(tree->revision != rev && !find(first) && mzt_access_table_row(ui, retained) == 7);
    mzt_sel_set_single(ui, 7);
    build(480);
    assert(get(retained)->flags & USH_ACCESS_SELECTED);
    ui->player_focus = ID_BTN_PLAY;
    build(480);
    assert(get("frame/play-pause")->flags & USH_ACCESS_FOCUSED);
    assert(!(get(retained)->flags & USH_ACCESS_FOCUSED));
    state->duration_sec = 0;
    build(480);
    assert(!(get("frame/seek")->flags & USH_ACCESS_ENABLED));
    state->duration_sec = 337;
}

static void editors(mzt_ipc *ipc) {
    mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
    mzt_ui_set_search_query(ui, "Blue");
    p6_text_input_set_focused(&ui->search_input, true, 0);
    build(800);
    const ush_access_node *query = get("search/query");
    assert((query->flags & USH_ACCESS_FOCUSED) && (query->actions & USH_ACCESS_TEXT));
    mzt_ui_set_search_query(ui, "Giant");
    assert(!strcmp(query->value, "Blue"));
    build(800);
    assert(!strcmp(get("search/query")->value, "Giant"));
    mzt_ui_set_open_menu(ui, 8);
    build(800);
    assert(tree->nodes[1].flags & USH_ACCESS_MODAL);
    assert(!find("search/query") && !find("frame/play-pause"));
    assert(tree->count > 3 && !strcmp(tree->nodes[2].role, "menuitem"));
    mzt_ui_set_open_menu(ui, -1);
    mzt_ui_apply_sheet_demo_state(ui, MZT_SHEET_SETTINGS, ipc);
    build(800);
    assert(get("settings/find")->actions & USH_ACCESS_TEXT);
    assert(get("settings/category[0]")->flags & USH_ACCESS_SELECTED);
    assert(!find("settings/category[2]") && !find("settings/volume") && !find("settings/slice"));
    assert(get("settings/action[104]")->actions & USH_ACCESS_ACTIVATE);
    mzt_ui_apply_sheet_demo_state(ui, MZT_SHEET_AUTH, ipc);
    p6_password_set_reveal(&ui->auth_password, true);
    strcpy(state->ext_signin.message, "private-canary");
    build(800);
    assert(get("extensions-manager/password")->flags & USH_ACCESS_PROTECTED);
    strcpy(state->ext_vault.backend, "session-memory");
    ui->ext_mgr_storage_open = true;
    build(800);
    const char *labels[] = {"OS keyring", "Memory for this session", "Passphrase vault"};
    for (int i = 0; i < 3; ++i) {
        char id[80];
        snprintf(id, sizeof id, "extensions-manager/control[%d,0,%d]", MZT_MGR_HIT_STORAGE_ITEM, i);
        assert(!strcmp(get(id)->name, labels[i]));
        assert(!!(get(id)->flags & USH_ACCESS_SELECTED) == (i == 1));
    }
    ui->ext_mgr_storage_open = false;
    assert(mzt_ipc_fetch_extensions_status(ipc) && state->extension_count);
    ui->ext_mgr_selected = 0;
    ui->ext_mgr_manage_open = true;
    char toggle[80];
    snprintf(toggle, sizeof toggle, "extensions-manager/control[%d,0,2]", MZT_MGR_HIT_MANAGE_ITEM);
    const bool enabled = state->extensions[0].enabled;
    build(800);
    assert(get(toggle)->actions & USH_ACCESS_ACTIVATE);
    state->ext_storage_reported = true;
    state->ext_storage_ready = false;
    build(800);
    assert(!(get(toggle)->flags & USH_ACCESS_ENABLED));
    assert(!strcmp(get(toggle)->name, "Waiting for storage..."));
    assert(!mzt_ipc_ext_set_enabled(ipc, state->extensions[0].id, !enabled, false));
    assert(state->extensions[0].enabled == enabled);
    strcpy(state->ext_storage_error, "private-canary");
    build(800);
    assert(!strcmp(get(toggle)->name, "Storage unavailable"));
    state->ext_storage_error[0] = 0;
    state->ext_storage_ready = true;
    build(800);
    assert(!strcmp(get(toggle)->name, enabled ? "Disable" : "Enable"));
    assert(get(toggle)->actions & USH_ACCESS_ACTIVATE);
    ui->ext_mgr_manage_open = false;
    mzt_ui_set_sheet(ui, MZT_SHEET_NONE, NULL);
    mzt_dialogs_open(ui, MZT_DLG_SCROBBLE_CREDS, ipc, NULL);
    assert(p6_text_input_set_text(&ui->dlg.inputs[2], "private-canary"));
    build(800);
    assert(!find("frame/navigation"));
    bool protected = false;
    for (size_t i = 0; i < tree->count; ++i)
        if (!strcmp(tree->nodes[i].role, "entry") && (tree->nodes[i].flags & USH_ACCESS_PROTECTED)) protected = true;
    assert(protected);
    mzt_dialogs_close(ui, NULL);
}

static void overlays(mzt_ipc *ipc) {
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    for (int i = 0; i < 10; ++i) {
        mzt_ui_set_open_menu(ui, i);
        build(480);
        assert(tree->count > 2 && (tree->nodes[1].flags & USH_ACCESS_MODAL));
        assert(!find("frame/player"));
    }
    mzt_ctx_menu_begin(ui, 100, 100);
    mzt_ctx_menu_add_item(ui, "Unavailable", NULL, 1, 0, NULL);
    ui->ctx_menu.items[0].disabled = true;
    mzt_ctx_menu_add_check(ui, "Checked", true, 2, 0, NULL);
    build(800);
    assert(!(get("menu/context[1,0]")->flags & USH_ACCESS_ENABLED));
    assert(get("menu/context[2,0]")->flags & USH_ACCESS_CHECKED);
    mzt_ctx_menu_close(ui);
    for (int i = MZT_DLG_SOURCE_DIRS; i < MZT_DLG_COUNT; ++i) {
        mzt_dialogs_open(ui, (mzt_dialog_id)i, ipc, NULL);
        build(800);
        assert(tree->count > 2 && (tree->nodes[1].flags & USH_ACCESS_MODAL));
        assert(!find("frame/player"));
        if (i == MZT_DLG_PANEL_ORDER) {
            bool disabled = false;
            for (size_t j = 0; j < tree->count; ++j) {
                const ush_access_node *n = &tree->nodes[j];
                if (!strcmp(n->role, "button") && !(n->flags & USH_ACCESS_ENABLED)) disabled = true;
            }
            assert(disabled);
        }
        mzt_dialogs_close(ui, NULL);
    }
    for (int i = MZT_MODAL_CUSTOMIZE_TABS; i <= MZT_MODAL_SKIN_PICKER; ++i) {
        ui->active_modal = (mzt_modal_kind)i;
        strcpy(ui->prompt_label, "Test prompt");
        strcpy(ui->prompt_title, "Test");
        build(800);
        assert(tree->count > 2 && (tree->nodes[1].flags & USH_ACCESS_MODAL));
        ui->active_modal = MZT_MODAL_NONE;
    }
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    mzt_ext_account account = {.id="private-canary", .handle="private-canary", .label="private-canary"};
    mzt_ext_account *saved = state->ext_accounts;
    size_t count = state->ext_account_count;
    state->ext_accounts = &account;
    state->ext_account_count = 1;
    ui->ext_acct_popover_open = true;
    build(800);
    assert(tree->nodes[2].flags & USH_ACCESS_PROTECTED);
    ui->ext_acct_popover_open = false;
    state->ext_accounts = saved;
    state->ext_account_count = count;
}

static void scrobblers_access(mzt_ipc *ipc) {
    static const int dims[2][2] = {{1280, 800}, {520, 640}};
    for (int modal = 0; modal < 2; ++modal) {
        if (modal) {
            mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
            assert(mzt_ui_execute_menu_action(ui, MZT_ACT_HIST_SCROBBLERS, ipc, NULL));
        } else {
            ui->active_modal = MZT_MODAL_NONE;
            mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
            ui->history_subtab = 1;
        }
        for (size_t d = 0; d < 2; ++d) {
            build_sized(dims[d][0], dims[d][1]);
            assert(!find("history/control[11,0]") && !find("history/control[12,0]") && !find("history/control[16,0]"));
            assert(!find("history/control[11,2]") && !find("history/control[12,2]") && !find("history/control[16,2]"));
            assert(get("history/control[10,0]") && get("history/control[14,0]") && get("history/control[13,0]"));
            assert(get("history/control[10,2]") && get("history/control[14,2]") && get("history/control[13,2]"));
            const ush_access_node *name = get("history/control[11,1]");
            const ush_access_node *url = get("history/control[12,1]");
            assert((name->flags & USH_ACCESS_PROTECTED) && (url->flags & USH_ACCESS_PROTECTED));
            assert(name->y + name->height <= url->y || url->y + url->height <= name->y);
            assert(get("history/control[14,1]") && get("history/control[13,1]") && get("history/control[16,1]"));
            assert(get("history/control[17,0]") && get("history/control[18,1]") && get("history/control[19,2]"));
        }
        build_sized(1280, 800);
        const ush_access_node *name = get("history/control[11,1]");
        SDL_Event click = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT, .down = true,
            .clicks = 1, .x = (float)name->x + (float)name->width * 0.5f,
            .y = (float)name->y + (float)name->height * 0.5f}};
        assert(mzt_ui_handle_event(ui, &click, ipc, NULL));
        build_sized(1280, 800);
        assert((get("history/control[11,1]")->flags & USH_ACCESS_FOCUSED) &&
               !(get("history/control[12,1]")->flags & USH_ACCESS_FOCUSED));
        const ush_access_node *url = get("history/control[12,1]");
        click.button.x = (float)url->x + (float)url->width * 0.5f;
        click.button.y = (float)url->y + (float)url->height * 0.5f;
        assert(mzt_ui_handle_event(ui, &click, ipc, NULL));
        build_sized(1280, 800);
        assert((get("history/control[12,1]")->flags & USH_ACCESS_FOCUSED) &&
               !(get("history/control[11,1]")->flags & USH_ACCESS_FOCUSED));
        mzt_ui_cancel_scrob_inline(ui, NULL);
    }
    ui->active_modal = MZT_MODAL_NONE;
    ui->history_subtab = 0;
}

static void scrobbler_threshold(void) {
    int saved_pct = state->scrobble_percent;
    int saved_secs = state->scrobble_min_secs;
    mzt_conn_state saved_conn = state->conn;
    state->scrobble_percent = 50;
    state->scrobble_min_secs = 240;

    const uint32_t want_flags = USH_ACCESS_ENABLED | USH_ACCESS_EDITABLE | USH_ACCESS_FOCUSABLE;
    const uint32_t want_acts = USH_ACCESS_ACTIVATE | USH_ACCESS_FOCUS | USH_ACCESS_TEXT | USH_ACCESS_SCROLL;
    for (int modal = 0; modal < 2; ++modal) {
        mzt_ui_set_view(ui, modal ? MZT_VIEW_LIBRARY : MZT_VIEW_HISTORY);
        ui->active_modal = modal ? MZT_MODAL_SCROBBLING : MZT_MODAL_NONE;
        if (modal) ui->history_modal_subtab = 1;
        else ui->history_subtab = 1;
        const int widths[2] = {1280, modal ? 548 : 500};
        for (int wi = 0; wi < 2; ++wi) {
            build_sized(widths[wi], 600);
            const ush_access_node *pct = get("history/threshold-percent");
            const ush_access_node *secs = get("history/threshold-seconds");
            assert(!strcmp(pct->role, "entry") && !strcmp(secs->role, "entry"));
            assert(!strcmp(pct->value, "50%") && !strcmp(secs->value, "240 s"));
            assert(strstr(pct->description, "unknown duration") && strstr(secs->description, "unknown duration"));
            assert((pct->flags & want_flags) == want_flags && (secs->flags & want_flags) == want_flags);
            assert((pct->actions & want_acts) == want_acts && (secs->actions & want_acts) == want_acts);
        }
    }
    state->conn = MZT_CONN_DISCONNECTED;
    build(800);
    assert(!(get("history/threshold-percent")->flags & USH_ACCESS_ENABLED));
    assert(!(get("history/threshold-seconds")->flags & USH_ACCESS_ENABLED));
    ui->active_modal = MZT_MODAL_NONE;
    ui->history_subtab = 0;
    ui->history_modal_subtab = 0;
    state->conn = saved_conn;
    state->scrobble_percent = saved_pct;
    state->scrobble_min_secs = saved_secs;
}

static void playerbar_and_files_search(mzt_ipc *ipc) {
    gishur_box b = {0};

    /* Pin #17 & #18: volume visibility tracks shared_software_volume/exclusive_mode,
     * and player.details is removed while the PlayerBar info context menu retains
     * Rating and preference plus Properties. */
    bool orig_personal = state->current_is_personal;
    bool orig_swv = state->audio_profile.shared_software_volume;
    bool orig_excl = state->audio_profile.exclusive_mode;

    state->current_is_personal = true;
    state->audio_profile.shared_software_volume = true;
    state->audio_profile.exclusive_mode = false;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    build(800);
    assert(find("frame/volume") != NULL);
    assert(mzt_find_box(&ui->last_gframe, ID_BTN_VOL_ICON, &b));
    assert(find("frame/details") == NULL);
    assert(!mzt_find_box(&ui->last_gframe, ID_PB_DETAILS_BTN, &b));
    assert(mzt_find_box(&ui->last_gframe, ID_PB_FAV_BTN, &b));

    /* Right-clicking PlayerBar title retains Rating and preference and Properties. */
    assert(mzt_find_box(&ui->last_gframe, ID_PB_TITLE_GRP, &b));
    SDL_Event rclick = {0};
    rclick.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    rclick.button.button = SDL_BUTTON_RIGHT;
    rclick.button.x = b.x + 8.0f;
    rclick.button.y = b.y + 8.0f;
    assert(mzt_ui_handle_event(ui, &rclick, ipc, NULL));
    assert(ui->ctx_menu.open);
    bool has_rating_pref = false;
    bool has_props = false;
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (strcmp(ui->ctx_menu.items[i].label, "Rating and preference") == 0) has_rating_pref = true;
        if (strcmp(ui->ctx_menu.items[i].label, "Properties") == 0) has_props = true;
    }
    assert(has_rating_pref && has_props);
    mzt_close_all_popups(ui);

    /* Disabling software volume hides player.volume and closes any open volume popover. */
    ui->volume_popover_open = true;
    state->audio_profile.shared_software_volume = false;
    build(800);
    assert(find("frame/volume") == NULL);
    assert(!mzt_find_box(&ui->last_gframe, ID_BTN_VOL_ICON, &b));
    assert(!ui->volume_popover_open);

    /* Exclusive mode also hides player.volume. */
    state->audio_profile.shared_software_volume = true;
    state->audio_profile.exclusive_mode = true;
    build(800);
    assert(find("frame/volume") == NULL);
    assert(!mzt_find_box(&ui->last_gframe, ID_BTN_VOL_ICON, &b));

    state->current_is_personal = orig_personal;
    state->audio_profile.shared_software_volume = orig_swv;
    state->audio_profile.exclusive_mode = orig_excl;

    /* Pin #20: Files panel search jumps ui->files_scroll_y and steps matches cleanly. */
    mzt_conn_state saved_conn = state->conn;
    int saved_proto = state->protocol_version;
    bool saved_files_loaded = state->files_loaded;
    uint64_t saved_files_rev = state->files_revision;
    mzt_file_entry *saved_files = state->files_entries;
    size_t saved_files_count = state->files_entry_count;
    char saved_files_mode[sizeof(state->files_mode)];
    char saved_files_dir[sizeof(state->files_directory)];
    memcpy(saved_files_mode, state->files_mode, sizeof(saved_files_mode));
    memcpy(saved_files_dir, state->files_directory, sizeof(saved_files_dir));

    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    mzt_keybinds_init_defaults(&ui->kb);
    mzt_kb_set_profile(&ui->kb, MZT_KB_SCOPE_EXPLORER, "vim");
    const int n_files = 60;
    mzt_file_entry *mock_files = (mzt_file_entry *)calloc((size_t)n_files, sizeof(*mock_files));
    assert(mock_files != NULL);
    for (int i = 0; i < n_files; ++i) {
        if (i == 35 || i == 50) {
            snprintf(mock_files[i].name, sizeof(mock_files[i].name), "track_%02d_needle.flac", i);
        } else {
            snprintf(mock_files[i].name, sizeof(mock_files[i].name), "track_%02d.flac", i);
        }
        snprintf(mock_files[i].full_path, sizeof(mock_files[i].full_path), "/music/%s",
                 mock_files[i].name);
        mock_files[i].is_audio = true;
    }
    state->conn = MZT_CONN_CONNECTED;
    state->protocol_version = 2;
    state->files_loaded = true;
    state->files_revision = saved_files_rev + 1ULL;
    state->files_entries = mock_files;
    state->files_entry_count = (size_t)n_files;
    snprintf(state->files_mode, sizeof(state->files_mode), "library");
    state->files_directory[0] = '\0';
    ui->files_freeroam = false;
    ui->files_current_path[0] = '\0';
    ui->files_restore_pending = false;
    ui->library_scroll_y = 0.0;
    ui->files_scroll_y = 0.0;
    build(800);
    assert(ui->files_entry_count == n_files);
    assert(ui->last_list_max_scroll > 100.0);

    mzt_psb_open(ui, MZT_PSB_FILES, NULL);
    p6_text_input_set_text(&ui->psb_input, "needle");
    mzt_psb_recompute_matches(ui, state);
    assert(ui->psb_match_count == 2);
    mzt_psb_step_match(ui, state, 0);
    assert(ui->selected_row == 35);
    assert(ui->files_scroll_y > 0.0);
    assert(ui->library_scroll_y == 0.0);
    double first_scroll = ui->files_scroll_y;

    /* Ctrl+N while search input focused steps to next match (row 50). */
    SDL_Event kev = {0};
    kev.type = SDL_EVENT_KEY_DOWN;
    kev.key.key = SDLK_N;
    kev.key.mod = SDL_KMOD_CTRL;
    assert(mzt_ui_handle_event(ui, &kev, ipc, NULL));
    assert(ui->selected_row == 50);
    assert(ui->files_scroll_y >= first_scroll);

    /* Shift+F3 steps back to previous match (row 35). */
    kev.key.key = SDLK_F3;
    kev.key.mod = SDL_KMOD_SHIFT;
    assert(mzt_ui_handle_event(ui, &kev, ipc, NULL));
    assert(ui->selected_row == 35);

    /* Unfocus search box and test vim 'n' / 'N' stepping while psb_open. */
    ui->psb_input.focused = false;
    kev.key.key = SDLK_N;
    kev.key.mod = SDL_KMOD_NONE;
    assert(mzt_ui_handle_event(ui, &kev, ipc, NULL));
    assert(ui->selected_row == 50);
    kev.key.key = SDLK_N;
    kev.key.mod = SDL_KMOD_SHIFT;
    assert(mzt_ui_handle_event(ui, &kev, ipc, NULL));
    assert(ui->selected_row == 35);

    /* In Dired profile, bare 'n' still moves down instead of hijacking navigation,
     * while Alt+N steps to the next match. */
    mzt_kb_set_profile(&ui->kb, MZT_KB_SCOPE_EXPLORER, "dired");
    kev.key.key = SDLK_N;
    kev.key.mod = SDL_KMOD_NONE;
    assert(mzt_ui_handle_event(ui, &kev, ipc, NULL));
    assert(ui->selected_row == 36);
    kev.key.key = SDLK_N;
    kev.key.mod = SDL_KMOD_ALT;
    assert(mzt_ui_handle_event(ui, &kev, ipc, NULL));
    assert(ui->selected_row == 50);

    mzt_psb_close(ui, NULL);
    state->conn = saved_conn;
    state->protocol_version = saved_proto;
    state->files_loaded = saved_files_loaded;
    state->files_revision = saved_files_rev;
    state->files_entries = saved_files;
    state->files_entry_count = saved_files_count;
    memcpy(state->files_mode, saved_files_mode, sizeof(saved_files_mode));
    memcpy(state->files_directory, saved_files_dir, sizeof(saved_files_dir));
    free(mock_files);
}

static void extensions_chrome_access(void) {
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
    ui->ext_search_input.focused = false;
    (void)p6_text_input_clear(&ui->ext_search_input);
    ui->ext_search_anim_t = 0.0f;
    ui->ext_search_anim_target = 0.0f;
    ui->ext_search_anim_active = false;
    build(800);
    assert(!strcmp(get("extensions/back")->name, "Back"));
    assert(!strcmp(get("extensions/forward")->name, "Forward"));
    assert(get("extensions/query") != NULL);
    assert(find("extensions/search") == NULL);
    assert(find("extensions/clear") == NULL);

    /* Non-empty query expands the pill and exposes clear button */
    assert(p6_text_input_set_text(&ui->ext_search_input, "jazz"));
    ui->system_reduced_motion = true;
    build(800);
    assert(get("extensions/clear") != NULL);
    assert(find("extensions/search") == NULL);
    (void)p6_text_input_clear(&ui->ext_search_input);
    ui->ext_search_input.focused = false;
    ui->system_reduced_motion = false;
}

static int ctx_find_label(const char *label) {
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (!ui->ctx_menu.items[i].is_sep && !ui->ctx_menu.items[i].is_header &&
            strcmp(ui->ctx_menu.items[i].label, label) == 0) {
            return i;
        }
    }
    return -1;
}

static int ctx_sub_find_label(int sub_idx, const char *label) {
    assert(sub_idx >= 0 && sub_idx < ui->ctx_menu.submenu_count);
    const mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[sub_idx];
    for (int i = 0; i < sub->count; ++i) {
        if (!sub->items[i].is_sep && !sub->items[i].is_header &&
            strcmp(sub->items[i].label, label) == 0) {
            return i;
        }
    }
    return -1;
}

static void assert_full_rating_submenu(int parent_idx, bool expect_review_files) {
    assert(parent_idx >= 0 && parent_idx < ui->ctx_menu.count);
    assert(ui->ctx_menu.items[parent_idx].has_submenu);
    int sub = ui->ctx_menu.items[parent_idx].submenu_idx;
    assert(ctx_sub_find_label(sub, "Clear rating") >= 0);
    assert(ctx_sub_find_label(sub, "1 star") >= 0);
    assert(ctx_sub_find_label(sub, "2 stars") >= 0);
    assert(ctx_sub_find_label(sub, "3 stars") >= 0);
    assert(ctx_sub_find_label(sub, "4 stars") >= 0);
    assert(ctx_sub_find_label(sub, "5 stars") >= 0);
    assert(ctx_sub_find_label(sub, "Like") >= 0);
    assert(ctx_sub_find_label(sub, "Dislike") >= 0);
    assert(ctx_sub_find_label(sub, "Clear preference") >= 0);
    if (expect_review_files) {
        assert(ctx_sub_find_label(sub, "Review file ratings...") >= 0);
    }
}

static void submenus_and_context_menus(mzt_ipc *ipc) {
    SDL_Event ev;
    gishur_box b = {0};

    /* 1. Cascading submenu engine: hover open, safe corridor, sibling close,
     * viewport flip, keyboard navigation, click handling, and accessibility. */
    mzt_ctx_menu_begin(ui, 100.0f, 100.0f);
    mzt_ctx_menu_add_item(ui, "Play", NULL, 10, 0, NULL);
    int rsub = mzt_ctx_add_submenu(ui, "Rating");
    assert(rsub == 0);
    mzt_ctx_sub_add_item(ui, rsub, "Clear rating", NULL, 20, 0, NULL);
    mzt_ctx_sub_add_item(ui, rsub, "1 star", NULL, 21, 20, NULL);
    mzt_ctx_sub_add_item(ui, rsub, "5 stars", NULL, 21, 100, NULL);
    mzt_ctx_menu_add_item(ui, "Properties...", NULL, 30, 0, NULL);
    build_sized(800, 600);
    assert(ui->ctx_menu.rect.visible);
    assert(ui->ctx_menu.open_submenu_parent == -1);
    assert(get("menu/context-sub[0]") != NULL);
    assert(find("menu/context[21,100]") == NULL);

    /* Hovering the submenu trigger opens its child submenu on the right. */
    float p_cx = ui->ctx_menu.rect.x + 24.0f;
    float row1_y = ui->ctx_menu.rect.y + 4.0f + 24.0f + 12.0f;
    float row2_y = ui->ctx_menu.rect.y + 4.0f + 48.0f + 12.0f;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_MOUSE_MOTION;
    ev.motion.x = p_cx;
    ev.motion.y = row1_y;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open_submenu_parent == 1);
    build_sized(800, 600);
    const mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[rsub];
    assert(sub->rect.visible && !sub->flipped_left);
    assert(sub->rect.x >= ui->ctx_menu.rect.x + ui->ctx_menu.rect.w - 3.0f);
    assert(get("menu/context[21,100]") != NULL);

    /* Diagonal movement toward the open child stays in the safe corridor. */
    ev.motion.x = ui->ctx_menu.rect.x + ui->ctx_menu.rect.w * 0.65f;
    ev.motion.y = row2_y;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open_submenu_parent == 1);

    /* Moving into the child submenu highlights the child item and keeps it open. */
    ev.motion.x = sub->rect.x + 20.0f;
    ev.motion.y = sub->rect.y + 4.0f + 48.0f + 12.0f;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open_submenu_parent == 1 && sub->hover_idx == 2);

    /* Moving straight back onto a non-submenu sibling row closes the child submenu. */
    ev.motion.x = p_cx;
    ev.motion.y = row2_y;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open_submenu_parent == -1 && ui->ctx_menu.hover_idx == 2);

    /* Clicking the submenu trigger opens/keeps open the submenu without closing the menu. */
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    ev.button.button = SDL_BUTTON_LEFT;
    ev.button.down = true;
    ev.button.clicks = 1;
    ev.button.x = p_cx;
    ev.button.y = row1_y;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open && ui->ctx_menu.open_submenu_parent == 1);

    /* Clicking outside both parent and child closes the whole menu. */
    ev.button.x = 8.0f;
    ev.button.y = 8.0f;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(!ui->ctx_menu.open);

    /* Near the right edge of the viewport, the cascading submenu flips left. */
    mzt_ctx_menu_begin(ui, 760.0f, 100.0f);
    mzt_ctx_menu_add_item(ui, "Play", NULL, 10, 0, NULL);
    rsub = mzt_ctx_add_submenu(ui, "Rating");
    mzt_ctx_sub_add_item(ui, rsub, "Clear rating", NULL, 20, 0, NULL);
    mzt_ctx_sub_add_item(ui, rsub, "1 star", NULL, 21, 20, NULL);
    mzt_ctx_sub_add_item(ui, rsub, "5 stars", NULL, 21, 100, NULL);
    mzt_ctx_menu_add_item(ui, "Properties...", NULL, 30, 0, NULL);
    ui->ctx_menu.open_submenu_parent = 1;
    build_sized(800, 600);
    sub = &ui->ctx_menu.submenus[rsub];
    assert(sub->rect.visible && sub->flipped_left);
    assert(sub->rect.x >= 4.0f && sub->rect.x + sub->rect.w <= ui->ctx_menu.rect.x + 3.0f);

    /* Keyboard navigation: Right/Enter opens and focuses child, Up/Down moves in active level,
     * Left returns to parent, Escape closes child first then whole menu. */
    mzt_ctx_sub_close(ui);
    ui->ctx_menu.hover_idx = 0;
    ui->context_keyboard = true;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.down = true;
    ev.key.key = SDLK_DOWN;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.hover_idx == 1 && ui->ctx_menu.open_submenu_parent == -1);

    ev.key.key = SDLK_RIGHT;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open_submenu_parent == 1 && ui->ctx_menu.focus_in_submenu && sub->hover_idx == 0);
    build_sized(800, 600);
    assert(get("menu/context[20,0]")->flags & USH_ACCESS_FOCUSED);
    assert(!(get("menu/context-sub[0]")->flags & USH_ACCESS_FOCUSED));

    ev.key.key = SDLK_DOWN;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.focus_in_submenu && sub->hover_idx == 1);

    ev.key.key = SDLK_LEFT;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open && ui->ctx_menu.open_submenu_parent == -1 &&
           !ui->ctx_menu.focus_in_submenu && ui->ctx_menu.hover_idx == 1);

    ev.key.key = SDLK_RETURN;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open && ui->ctx_menu.open_submenu_parent == 1 &&
           ui->ctx_menu.focus_in_submenu && sub->hover_idx == 0);

    ev.key.key = SDLK_ESCAPE;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(ui->ctx_menu.open && ui->ctx_menu.open_submenu_parent == -1 && ui->ctx_menu.hover_idx == 1);

    ev.key.key = SDLK_ESCAPE;
    assert(mzt_ui_handle_event(ui, &ev, ipc, NULL));
    assert(!ui->ctx_menu.open);

    /* 2. Pin #21: Main Queue has Play Next, Rating submenu, and Properties... */
    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    build_sized(1280, 800);
    assert(mzt_ui_find_node_box(ui, ID_ROW_BASE + 16U, &b));
    assert(mzt_ui_open_context_menu_at(ui, b.x + 20.0f, b.y + b.height * 0.5f, state));
    assert(ui->ctx_menu.open && !ui->ctx_menu.rs_queue);
    assert(ctx_find_label("Play") == 0);
    int q_pn = ctx_find_label("Play Next");
    int q_props = ctx_find_label("Properties...");
    int q_rate = ctx_find_label("Rating");
    assert(q_pn == 1 && q_props > q_pn);
    assert_full_rating_submenu(q_rate, false);
    assert(mzt_ui_invoke_ctx_action(ui, q_props, ipc, NULL));
    assert(!ui->ctx_menu.open && ui->dlg.active == MZT_DLG_TRACK_PROPERTIES);
    mzt_dialogs_close(ui, NULL);

    /* Clicking a child item in a real Rating submenu executes the rating action and closes the menu. */
    assert(mzt_ui_open_context_menu_at(ui, b.x + 20.0f, b.y + b.height * 0.5f, state));
    q_rate = ctx_find_label("Rating");
    assert(mzt_ui_invoke_ctx_action(ui, q_rate, ipc, NULL));
    assert(ui->ctx_menu.open && ui->ctx_menu.open_submenu_parent == q_rate);
    build_sized(1280, 800);
    int q_sub = ui->ctx_menu.items[q_rate].submenu_idx;
    int star5 = ctx_sub_find_label(q_sub, "5 stars");
    assert(star5 >= 0);
    assert(mzt_ui_invoke_ctx_sub_action(ui, q_sub, star5, ipc, NULL));
    assert(!ui->ctx_menu.open);

    /* 3. Pin #22: Play (replace queue) positioned right above Start Radio (NOT position #2). */
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->library_music_explorer = false;
    build_sized(1280, 800);
    /* Library Albums */
    assert(mzt_ui_find_node_box(ui, ID_ALBUM_TILE_BASE, &b));
    assert(mzt_ui_open_context_menu_at(ui, b.x + 20.0f, b.y + 20.0f, state));
    int alb_play = ctx_find_label("Play Album");
    int alb_pn = ctx_find_label("Play Next");
    int alb_aq = ctx_find_label("Add to Queue");
    int alb_rep = ctx_find_label("Play Album (replace queue)");
    int alb_rad = ctx_find_label("Start Radio from Album");
    assert(alb_play == 0 && alb_pn == 1 && alb_aq == 2);
    assert(alb_rep > 2 && ui->ctx_menu.items[alb_rep - 1].is_sep && alb_rep + 1 == alb_rad);
    mzt_ctx_menu_close(ui);

    /* Library Tracks */
    assert(mzt_ui_find_node_box(ui, ID_ROW_BASE, &b));
    assert(mzt_ui_open_context_menu_at(ui, b.x + 20.0f, b.y + b.height * 0.5f, state));
    int trk_play = ctx_find_label("Play");
    int trk_pn = ctx_find_label("Play Next");
    int trk_aq = ctx_find_label("Add to Queue");
    int trk_rep = ctx_find_label("Play (replace queue)");
    int trk_rad = ctx_find_label("Start Radio");
    assert(trk_play == 0 && trk_pn == 1 && trk_aq == 2);
    assert(trk_rep > 2 && ui->ctx_menu.items[trk_rep - 1].is_sep && trk_rep + 1 == trk_rad);
    assert_full_rating_submenu(ctx_find_label("Rating"), false);
    mzt_ctx_menu_close(ui);

    /* Playlists sidebar */
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    char saved_qplay_coll[24];
    memcpy(saved_qplay_coll, state->queue_play_collections, sizeof(saved_qplay_coll));
    snprintf(state->queue_play_collections, sizeof(state->queue_play_collections), "append");
    build_sized(1280, 800);
    assert(mzt_ui_find_node_box(ui, ID_PL_SB_ROW_BASE, &b));
    assert(mzt_ui_open_context_menu_at(ui, b.x + 20.0f, b.y + b.height * 0.5f, state));
    int pl_play = ctx_find_label("Play");
    int pl_pn = ctx_find_label("Play Next");
    int pl_aq = ctx_find_label("Add to Queue");
    int pl_rep = ctx_find_label("Play (replace queue)");
    assert(pl_play == 0 && pl_pn == 1 && pl_aq == 2);
    assert(pl_rep > 2 && ui->ctx_menu.items[pl_rep - 1].is_sep);
    mzt_ctx_menu_close(ui);
    memcpy(state->queue_play_collections, saved_qplay_coll, sizeof(saved_qplay_coll));

    /* 4. Extensions: Play (replace queue) above Start Radio + duplicate collection action suppression. */
    {
        mzt_ext_item ext_items[2];
        memset(ext_items, 0, sizeof(ext_items));
        snprintf(ext_items[0].kind, sizeof(ext_items[0].kind), "album");
        snprintf(ext_items[0].title, sizeof(ext_items[0].title), "Sample Collection");
        snprintf(ext_items[0].artist_key, sizeof(ext_items[0].artist_key), "artist-1");
        snprintf(ext_items[0].release_key, sizeof(ext_items[0].release_key), "release-1");
        snprintf(ext_items[1].kind, sizeof(ext_items[1].kind), "track");
        snprintf(ext_items[1].title, sizeof(ext_items[1].title), "Sample Track");
        snprintf(ext_items[1].delivering_key, sizeof(ext_items[1].delivering_key), "track-1");
        ext_items[1].playable = true;
        ext_items[1].deliverable = true;

        mzt_ext_action_def ext_defs[6];
        memset(ext_defs, 0, sizeof(ext_defs));
        snprintf(ext_defs[0].id, sizeof(ext_defs[0].id), "play-collection");
        snprintf(ext_defs[0].label, sizeof(ext_defs[0].label), "Play collection now");
        snprintf(ext_defs[0].placement, sizeof(ext_defs[0].placement), "catalogue-item");
        snprintf(ext_defs[1].id, sizeof(ext_defs[1].id), "play-collection-next");
        snprintf(ext_defs[1].label, sizeof(ext_defs[1].label), "Play collection next");
        snprintf(ext_defs[1].placement, sizeof(ext_defs[1].placement), "catalogue-item");
        snprintf(ext_defs[2].id, sizeof(ext_defs[2].id), "enqueue-collection");
        snprintf(ext_defs[2].label, sizeof(ext_defs[2].label), "Enqueue collection");
        snprintf(ext_defs[2].placement, sizeof(ext_defs[2].placement), "catalogue-item");
        snprintf(ext_defs[3].id, sizeof(ext_defs[3].id), "start-radio");
        snprintf(ext_defs[3].label, sizeof(ext_defs[3].label), "Start collection radio");
        snprintf(ext_defs[3].placement, sizeof(ext_defs[3].placement), "catalogue-item");
        snprintf(ext_defs[4].id, sizeof(ext_defs[4].id), "library-add");
        snprintf(ext_defs[4].label, sizeof(ext_defs[4].label), "Add to library");
        snprintf(ext_defs[4].placement, sizeof(ext_defs[4].placement), "catalogue-item");
        snprintf(ext_defs[5].id, sizeof(ext_defs[5].id), "open-in-browser");
        snprintf(ext_defs[5].label, sizeof(ext_defs[5].label), "Open in browser");
        snprintf(ext_defs[5].placement, sizeof(ext_defs[5].placement), "item");

        mzt_ext_info ext_info;
        memset(&ext_info, 0, sizeof(ext_info));
        snprintf(ext_info.id, sizeof(ext_info.id), "org.example.catalogue");
        snprintf(ext_info.name, sizeof(ext_info.name), "Example Catalogue");
        ext_info.enabled = true;
        ext_info.has_can_invoke_actions = true;
        ext_info.can_invoke_actions = true;
        ext_info.has_catalogue = true;
        ext_info.actions = ext_defs;
        ext_info.action_count = 6;

        mzt_ext_comp_action comp_acts[2];
        memset(comp_acts, 0, sizeof(comp_acts));
        snprintf(comp_acts[0].label, sizeof(comp_acts[0].label), "Play collection now");
        snprintf(comp_acts[0].action, sizeof(comp_acts[0].action), "invoke");
        snprintf(comp_acts[0].target, sizeof(comp_acts[0].target), "play-collection");
        comp_acts[0].action_row = 0;
        snprintf(comp_acts[1].label, sizeof(comp_acts[1].label), "Save local copy");
        snprintf(comp_acts[1].action, sizeof(comp_acts[1].action), "invoke");
        snprintf(comp_acts[1].target, sizeof(comp_acts[1].target), "save-local-copy");
        comp_acts[1].action_row = 0;

        mzt_ipc_state ext_st = *state;
        snprintf(ext_st.queue_play_items, sizeof(ext_st.queue_play_items), "append");
        snprintf(ext_st.queue_play_collections, sizeof(ext_st.queue_play_collections), "replace");
        snprintf(ext_st.ext_active_id, sizeof(ext_st.ext_active_id), "org.example.catalogue");
        ext_st.extensions = &ext_info;
        ext_st.extension_count = 1U;
        ext_st.ext_items = ext_items;
        ext_st.ext_item_count = 2U;
        ext_st.ext_actions = comp_acts;
        ext_st.ext_action_count = 2U;

        mzt_open_ext_item_ctx_menu(ui, 120.0f, 120.0f, &ext_st, 0);
        int ext_play = ctx_find_label("Play");
        int ext_pn = ctx_find_label("Play Next");
        int ext_aq = ctx_find_label("Add to Queue");
        int ext_rep = ctx_find_label("Play (replace queue)");
        int ext_rad = ctx_find_label("Start Radio");
        assert(ext_play == 0 && ext_pn == 1 && ext_aq == 2);
        assert(ext_rep > 2 && ui->ctx_menu.items[ext_rep - 1].is_sep && ext_rep + 1 == ext_rad);
        assert(ctx_find_label("Play collection now") < 0);
        assert(ctx_find_label("Play collection next") < 0);
        assert(ctx_find_label("Enqueue collection") < 0);
        assert(ctx_find_label("Start collection radio") < 0);
        assert(ctx_find_label("Save local copy") >= 0);
        assert(ctx_find_label("Add to library") >= 0);
        assert(ctx_find_label("Open in browser") >= 0);
        mzt_ctx_menu_close(ui);

        mzt_open_ext_item_ctx_menu(ui, 120.0f, 120.0f, &ext_st, 1);
        assert_full_rating_submenu(ctx_find_label("Rating"), false);
        mzt_ctx_menu_close(ui);
    }

    /* 5. Files view: unified Rating submenu with full star ratings and no flat 3/4/5 items. */
    {
        mzt_conn_state saved_conn = state->conn;
        int saved_proto = state->protocol_version;
        bool saved_loaded = state->files_loaded;
        uint64_t saved_rev = state->files_revision;
        mzt_file_entry *saved_entries = state->files_entries;
        size_t saved_count = state->files_entry_count;
        char saved_mode[16];
        char saved_dir[512];
        memcpy(saved_mode, state->files_mode, sizeof(saved_mode));
        memcpy(saved_dir, state->files_directory, sizeof(saved_dir));

        mzt_file_entry mock_audio;
        memset(&mock_audio, 0, sizeof(mock_audio));
        snprintf(mock_audio.name, sizeof(mock_audio.name), "01 - Sample.flac");
        snprintf(mock_audio.full_path, sizeof(mock_audio.full_path), "/tmp/nonexistent-sample.flac");
        mock_audio.is_audio = true;

        state->conn = MZT_CONN_CONNECTED;
        state->protocol_version = 2;
        state->files_loaded = true;
        state->files_revision = 88U;
        snprintf(state->files_mode, sizeof(state->files_mode), "library");
        snprintf(state->files_directory, sizeof(state->files_directory), "Library/music");
        state->files_entries = &mock_audio;
        state->files_entry_count = 1U;
        ui->files_freeroam = false;
        snprintf(ui->files_current_path, sizeof(ui->files_current_path), "Library/music");
        mzt_ui_set_view(ui, MZT_VIEW_FILES);
        build_sized(1280, 800);
        assert(mzt_ui_find_node_box(ui, ID_ROW_BASE, &b));
        assert(mzt_ui_open_context_menu_at(ui, b.x + 20.0f, b.y + b.height * 0.5f, state));
        assert(ctx_find_label("Play") == 0);
        assert(ctx_find_label("Play Next") == 1);
        assert(ctx_find_label("Add to Queue") == 2);
        int f_rep = ctx_find_label("Play (replace queue)");
        int f_rad = ctx_find_label("Start Radio");
        assert(f_rep > 2 && ui->ctx_menu.items[f_rep - 1].is_sep && f_rep + 1 == f_rad);
        assert(ctx_find_label("3 stars") < 0 && ctx_find_label("4 stars") < 0 && ctx_find_label("5 stars") < 0);
        assert_full_rating_submenu(ctx_find_label("Rating"), true);
        assert(ctx_find_label("Properties...") >= 0);
        mzt_ctx_menu_close(ui);

        state->conn = saved_conn;
        state->protocol_version = saved_proto;
        state->files_loaded = saved_loaded;
        state->files_revision = saved_rev;
        state->files_entries = saved_entries;
        state->files_entry_count = saved_count;
        memcpy(state->files_mode, saved_mode, sizeof(saved_mode));
        memcpy(state->files_directory, saved_dir, sizeof(saved_dir));
    }

    /* 6. History row context menu (demo and live). */
    mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
    ui->history_subtab = 0;
    build_sized(1280, 800);
    const gishur_box hvp = ui->history_view.tabs[0].viewport;
    assert(hvp.height > 20.0f);
    assert(mzt_ui_open_context_menu_at(ui, hvp.x + 24.0f, hvp.y + 10.0f, state));
    assert(ctx_find_label("Play") == 0);
    assert(ctx_find_label("Play Next") == 1);
    assert(ctx_find_label("Add to Queue") == 2);
    assert(ctx_find_label("Add to Playlist...") >= 0);
    int h_rep = ctx_find_label("Play (replace queue)");
    int h_rad = ctx_find_label("Start Radio");
    assert(h_rep > 2 && ui->ctx_menu.items[h_rep - 1].is_sep && h_rep + 1 == h_rad);
    int h_art = ctx_find_label("Go to artist");
    int h_alb = ctx_find_label("Go to album");
    assert(h_art >= 0 && h_alb == h_art + 1);
    assert_full_rating_submenu(ctx_find_label("Rating"), false);
    assert(ctx_find_label("Properties...") >= 0);
    assert(mzt_ui_invoke_ctx_action(ui, h_art, ipc, NULL));
    assert(!ui->ctx_menu.open && ui->view == MZT_VIEW_LIBRARY && ui->selected_facet[0] != '\0');

    /* Live History row with real local file includes Show in File Manager and dispatches Properties... */
    {
        char probe_path[512];
        const char *state_root = getenv("MUZAITEN_STATE_ROOT");
        int pn = snprintf(probe_path, sizeof(probe_path), "%.480s/history-ctx-probe.flac", state_root);
        assert(pn > 0 && (size_t)pn < sizeof(probe_path));
        FILE *fp = fopen(probe_path, "wb");
        assert(fp != NULL);
        fputs("mock", fp);
        fclose(fp);

        mzt_conn_state saved_conn = state->conn;
        bool saved_hloaded = state->history_loaded;
        mzt_read_state saved_hread = state->history_read;
        mzt_history_row *saved_hrows = state->history_rows;
        size_t saved_hcount = state->history_count;
        uint64_t saved_hqserial = state->history_query_serial;
        bool saved_hdirty = ui->live_history_dirty;
        int saved_hsurf = ui->live_history_surface;
        int saved_hsub = ui->live_history_subtab;
        uint64_t saved_hconn = ui->live_history_connection;
        uint64_t saved_hpush = ui->live_seen_scrobble_rev;
        uint64_t saved_hdrawn = ui->history_view.drawn_query_serial;

        mzt_history_row hrow;
        memset(&hrow, 0, sizeof(hrow));
        hrow.id = 1;
        snprintf(hrow.listen_id, sizeof(hrow.listen_id), "listen-1");
        hrow.time_known = true;
        hrow.listened_at_secs = 1765210000;
        hrow.locally_recorded = true;
        snprintf(hrow.track.title, sizeof(hrow.track.title), "History Track");
        snprintf(hrow.track.artist, sizeof(hrow.track.artist), "History Artist");
        snprintf(hrow.track.album, sizeof(hrow.track.album), "History Album");
        snprintf(hrow.track.path, sizeof(hrow.track.path), "%s", probe_path);

        state->conn = MZT_CONN_CONNECTED;
        state->history_loaded = true;
        state->history_read = MZT_READ_READY;
        state->history_rows = &hrow;
        state->history_count = 1U;
        state->history_query_serial = 7U;
        ui->live_history_dirty = false;
        ui->live_history_surface = 1;
        ui->live_history_subtab = 0;
        ui->live_history_connection = state->connection_generation;
        ui->live_seen_scrobble_rev = state->scrobble_push_rev;
        ui->history_view.drawn_query_serial = 7U;
        mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
        ui->history_subtab = 0;
        build_sized(1280, 800);
        const mzt_hist_hit *row_hit = NULL;
        for (int i = 0; i < ui->hist_hit_count; ++i) {
            if (ui->hist_hits[i].kind == MZT_HHIT_ROW && ui->hist_hits[i].index == 0) {
                row_hit = &ui->hist_hits[i];
                break;
            }
        }
        assert(row_hit != NULL);
        assert(mzt_ui_open_context_menu_at(ui, row_hit->rect.x + 20.0f,
                                           row_hit->rect.y + row_hit->rect.height * 0.5f, state));
        assert(ctx_find_label("Show in File Manager") >= 0);
        assert(ctx_find_label("Browse in Muzaiten Files") >= 0);
        int h_props = ctx_find_label("Properties...");
        assert(h_props >= 0);
        assert(mzt_ui_invoke_ctx_action(ui, h_props, ipc, NULL));
        assert(!ui->ctx_menu.open && ui->dlg.active == MZT_DLG_TRACK_PROPERTIES);
        mzt_dialogs_close(ui, NULL);

        remove(probe_path);
        state->conn = saved_conn;
        state->history_loaded = saved_hloaded;
        state->history_read = saved_hread;
        state->history_rows = saved_hrows;
        state->history_count = saved_hcount;
        state->history_query_serial = saved_hqserial;
        ui->live_history_dirty = saved_hdirty;
        ui->live_history_surface = saved_hsurf;
        ui->live_history_subtab = saved_hsub;
        ui->live_history_connection = saved_hconn;
        ui->live_seen_scrobble_rev = saved_hpush;
        ui->history_view.drawn_query_serial = saved_hdrawn;
    }
}

static void account_avatars_and_go_to_artist_submenus(mzt_ipc *ipc) {
    /* 1. Initials helper and account avatar button states (hidden, sign-in CTA, circular monogram). */
    char init[4];
    mzt_account_initials("Alice Smith", "@alice", init);
    assert(strcmp(init, "AS") == 0);
    mzt_account_initials("", "@lobo", init);
    assert(strcmp(init, "L") == 0);
    mzt_account_initials("...", "", init);
    assert(init[0] == '\0');

    mzt_conn_state saved_conn = state->conn;
    mzt_ext_info *saved_exts = state->extensions;
    size_t saved_ext_count = state->extension_count;
    bool saved_ext_loaded = state->extensions_loaded;
    mzt_ext_account *saved_accts = state->ext_accounts;
    size_t saved_acct_count = state->ext_account_count;
    char saved_accts_ext[96];
    memcpy(saved_accts_ext, state->ext_accounts_ext_id, sizeof(saved_accts_ext));
    bool saved_demo = ui->demo_mode;

    state->conn = MZT_CONN_CONNECTED;
    state->extensions_loaded = true;
    mzt_ui_set_demo_mode(ui, false);
    mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);

    /* 1a. Accountless extension hides ID_EXT_ACCT_BTN completely and omits Account submenu. */
    char no_acct_grants[1][64] = {"catalogue"};
    mzt_ext_info no_acct = {0};
    strcpy(no_acct.id, "ext.public");
    strcpy(no_acct.name, "Public Catalogue");
    strcpy(no_acct.state, "ready");
    no_acct.enabled = true;
    no_acct.connected = true;
    no_acct.has_catalogue = true;
    no_acct.granted = no_acct_grants;
    no_acct.granted_count = 1;
    state->extensions = &no_acct;
    state->extension_count = 1U;
    state->ext_accounts = NULL;
    state->ext_account_count = 0U;
    strcpy(state->ext_accounts_ext_id, "ext.public");
    build_sized(1280, 800);
    gishur_box ab = {0}, mb = {0};
    assert(!mzt_ui_find_node_box(ui, ID_EXT_ACCT_BTN, &ab));
    assert(mzt_ui_find_node_box(ui, ID_EXT_MORE_BTN, &mb));
    assert(!find("extensions/accounts"));
    assert(find("extensions/more") != NULL);
    mzt_open_ext_hub_overflow_menu(ui, ipc, 200.0f, 80.0f, state);
    assert(ui->ctx_menu.is_ext_hub && !ui->ctx_menu.has_hub_account_card);
    assert(ctx_find_label("Account") < 0 && ctx_find_label("Switch account") < 0);
    mzt_ctx_menu_close(ui);

    /* 1b. Needs-sign-in extension renders Sign-in CTA alongside More button. */
    char acct_grants[2][64] = {"catalogue", "connections"};
    mzt_ext_info signin_ext = {0};
    strcpy(signin_ext.id, "ext.auth");
    strcpy(signin_ext.name, "Auth Service");
    strcpy(signin_ext.state, "needs-sign-in");
    signin_ext.enabled = true;
    signin_ext.has_catalogue = true;
    signin_ext.sign_in_available = true;
    signin_ext.granted = acct_grants;
    signin_ext.granted_count = 2;
    state->extensions = &signin_ext;
    state->extension_count = 1U;
    build_sized(1280, 800);
    assert(mzt_ui_find_node_box(ui, ID_EXT_ACCT_BTN, &ab));
    assert(mzt_ui_find_node_box(ui, ID_EXT_MORE_BTN, &mb));
    assert(ab.width > 50.0f);
    assert(find("extensions/accounts") != NULL && !strcmp(find("extensions/accounts")->name, "Sign in"));
    assert(find("extensions/more") != NULL);

    /* 1c. Authenticated account-capable extension consolidates into 28x28 circular avatar button
     * (hiding separate ID_EXT_MORE_BTN), opens the overhauled Extensions Hub Popover with top account
     * header card and cascading Switch account > Account Picker submenu. */
    mzt_ext_conn live_conn = {.connection = "c-1", .generation = 1, .connected = true, .retired = false,
                              .account_label = "Alice Smith", .account_handle = "@alice"};
    mzt_ext_info auth_ext = {0};
    strcpy(auth_ext.id, "ext.auth");
    strcpy(auth_ext.name, "Auth Service");
    strcpy(auth_ext.state, "ready");
    strcpy(auth_ext.account_label, "Alice Smith");
    strcpy(auth_ext.account_handle, "@alice");
    auth_ext.enabled = true;
    auth_ext.connected = true;
    auth_ext.has_catalogue = true;
    auth_ext.granted = acct_grants;
    auth_ext.granted_count = 2;
    auth_ext.connections = &live_conn;
    auth_ext.connection_count = 1;
    mzt_ext_account accts[2] = {
        {.id = "acct-1", .label = "Alice Smith", .handle = "@alice", .active = true},
        {.id = "acct-2", .label = "Studio Channel", .handle = "@studio", .active = false, .is_brand = true},
    };
    state->extensions = &auth_ext;
    state->extension_count = 1U;
    state->ext_accounts = accts;
    state->ext_account_count = 2U;
    strcpy(state->ext_accounts_ext_id, "ext.auth");

    build_sized(1280, 800);
    assert(mzt_ui_find_node_box(ui, ID_EXT_ACCT_BTN, &ab));
    assert(!mzt_ui_find_node_box(ui, ID_EXT_MORE_BTN, &mb));
    assert(ab.width == 28.0f && ab.height == 28.0f);
    assert(find("extensions/accounts") != NULL && !strcmp(find("extensions/accounts")->name, "Account"));
    assert(!find("extensions/more"));

    /* Open overhauled Extensions Hub Popover via click on circular avatar button */
    SDL_Event click_av = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
        .down = true, .clicks = 1, .x = ab.x + ab.width * 0.5f, .y = ab.y + ab.height * 0.5f}};
    assert(mzt_ui_handle_event(ui, &click_av, ipc, NULL));
    assert(ui->ctx_menu.open && ui->ctx_menu.is_ext_hub && ui->ctx_menu.has_hub_account_card);
    int acct_idx = ctx_find_label("Switch account");
    assert(acct_idx >= 0 && ui->ctx_menu.items[acct_idx].has_submenu);
    assert(ctx_find_label("Refresh") >= 0);
    assert(ctx_find_label("Customize extension tabs...") >= 0);
    assert(ctx_find_label("Manage extensions...") >= 0);
    assert(ctx_find_label("Sign out") >= 0);

    int asub = ui->ctx_menu.items[acct_idx].submenu_idx;
    assert(asub >= 0 && asub < ui->ctx_menu.submenu_count);
    assert(ui->ctx_menu.submenus[asub].is_account_picker);
    assert(ui->ctx_menu.submenus[asub].count == 5);
    assert(ui->ctx_menu.submenus[asub].items[0].is_account_row && ui->ctx_menu.submenus[asub].items[0].checked);
    assert(ui->ctx_menu.submenus[asub].items[1].is_account_row && !ui->ctx_menu.submenus[asub].items[1].checked);
    assert(ui->ctx_menu.submenus[asub].items[2].is_sep);
    assert(!strcmp(ui->ctx_menu.submenus[asub].items[3].label, "Manage accounts"));
    assert(!strcmp(ui->ctx_menu.submenus[asub].items[4].label, "Sign out"));

    ui->ctx_menu.open_submenu_parent = acct_idx;
    build_sized(1280, 800);
    assert(find("menu/context-sub[0]") != NULL);
    bool found_sub_manage = false, found_sub_signout = false, found_protected_acct = false;
    for (size_t i = 0; i < tree->count; ++i) {
        if (!strcmp(tree->nodes[i].role, "menuitem")) {
            if (!strcmp(tree->nodes[i].name, "Manage accounts")) found_sub_manage = true;
            if (!strcmp(tree->nodes[i].name, "Sign out")) found_sub_signout = true;
            if (!strcmp(tree->nodes[i].name, "Account") && (tree->nodes[i].flags & USH_ACCESS_PROTECTED)) {
                found_protected_acct = true;
            }
        }
    }
    assert(found_sub_manage && found_sub_signout && found_protected_acct);
    mzt_ctx_menu_close(ui);

    /* 2. Pin #23 Part 2: "Go to artist" leaf (1 artist) vs cascading submenu (2+ distinct artists, deduped). */
    mzt_ext_item *saved_items = state->ext_items;
    size_t saved_item_count = state->ext_item_count;
    bool saved_in_det = state->ext_in_detail;
    bool saved_has_root = state->ext_has_detail_root;
    mzt_ext_item saved_root = state->ext_detail_root;

    mzt_ext_item ext_items[2];
    memset(ext_items, 0, sizeof(ext_items));
    strcpy(ext_items[0].kind, "track");
    strcpy(ext_items[0].title, "Solo Track");
    ext_items[0].credit_count = 1;
    strcpy(ext_items[0].credits[0].name, "Solo Artist");
    ext_items[0].credits[0].has_artist = true;
    strcpy(ext_items[0].credits[0].artist_service, "svc");
    strcpy(ext_items[0].credits[0].artist_item, "artist");
    strcpy(ext_items[0].credits[0].artist_key, "art-solo");

    strcpy(ext_items[1].kind, "track");
    strcpy(ext_items[1].title, "Collab Track");
    ext_items[1].credit_count = 4;
    strcpy(ext_items[1].credits[0].name, "Alice");
    ext_items[1].credits[0].has_artist = true;
    strcpy(ext_items[1].credits[0].artist_service, "svc");
    strcpy(ext_items[1].credits[0].artist_item, "artist");
    strcpy(ext_items[1].credits[0].artist_key, "art-alice");
    /* Duplicate key should be deduplicated */
    strcpy(ext_items[1].credits[1].name, "Alice Dup");
    ext_items[1].credits[1].has_artist = true;
    strcpy(ext_items[1].credits[1].artist_service, "svc");
    strcpy(ext_items[1].credits[1].artist_item, "artist");
    strcpy(ext_items[1].credits[1].artist_key, "art-alice");
    /* Empty name falls back to "Artist 2" */
    ext_items[1].credits[2].name[0] = '\0';
    ext_items[1].credits[2].has_artist = true;
    strcpy(ext_items[1].credits[2].artist_service, "svc");
    strcpy(ext_items[1].credits[2].artist_item, "artist");
    strcpy(ext_items[1].credits[2].artist_key, "art-bob");
    /* Unlinked credit is ignored */
    strcpy(ext_items[1].credits[3].name, "Unlinked");
    ext_items[1].credits[3].has_artist = false;

    state->ext_items = ext_items;
    state->ext_item_count = 2U;

    /* 2a. Extensions item menu: 1 artist -> leaf, 2+ artists -> submenu */
    mzt_open_ext_item_ctx_menu(ui, 120.0f, 120.0f, state, 0);
    int g0 = ctx_find_label("Go to artist");
    assert(g0 >= 0 && !ui->ctx_menu.items[g0].has_submenu);
    mzt_ctx_menu_close(ui);

    mzt_open_ext_item_ctx_menu(ui, 120.0f, 120.0f, state, 1);
    int g1 = ctx_find_label("Go to artist");
    assert(g1 >= 0 && ui->ctx_menu.items[g1].has_submenu);
    int gsub = ui->ctx_menu.items[g1].submenu_idx;
    assert(gsub >= 0 && ui->ctx_menu.submenus[gsub].count == 2);
    assert(!strcmp(ui->ctx_menu.submenus[gsub].items[0].label, "Alice"));
    assert(!strcmp(ui->ctx_menu.submenus[gsub].items[1].label, "Artist 2"));
    mzt_ctx_menu_close(ui);

    /* 2b. Extensions detail overflow menu: 1 artist -> leaf, 2+ artists -> submenu */
    state->ext_in_detail = true;
    state->ext_has_detail_root = true;
    state->ext_detail_root = ext_items[0];
    mzt_open_ext_detail_overflow_menu(ui, 120.0f, 120.0f, state);
    g0 = ctx_find_label("Go to artist");
    assert(g0 >= 0 && !ui->ctx_menu.items[g0].has_submenu);
    mzt_ctx_menu_close(ui);

    state->ext_detail_root = ext_items[1];
    strcpy(state->ext_detail_root.credits[2].name, "Bob");
    mzt_open_ext_detail_overflow_menu(ui, 120.0f, 120.0f, state);
    g1 = ctx_find_label("Go to artist");
    assert(g1 >= 0 && ui->ctx_menu.items[g1].has_submenu);
    gsub = ui->ctx_menu.items[g1].submenu_idx;
    assert(gsub >= 0 && ui->ctx_menu.submenus[gsub].count == 2);
    assert(!strcmp(ui->ctx_menu.submenus[gsub].items[0].label, "Alice"));
    assert(!strcmp(ui->ctx_menu.submenus[gsub].items[1].label, "Bob"));
    mzt_ctx_menu_close(ui);

    /* 2c. PlayerBar info menu: 1 artist -> leaf, 2+ artists -> submenu */
    mzt_track_navigation saved_cur_nav = state->current_navigation;
    memset(&state->current_navigation, 0, sizeof(state->current_navigation));
    state->current_navigation.nav_artist_count = 1;
    strcpy(state->current_navigation.nav_artists[0].name, "Solo Act");
    strcpy(state->current_navigation.nav_artists[0].key, "art-solo");
    mzt_open_playerbar_info_ctx_menu(ui, 120.0f, 700.0f, state);
    g0 = ctx_find_label("Go to artist");
    assert(g0 >= 0 && !ui->ctx_menu.items[g0].has_submenu);
    mzt_ctx_menu_close(ui);

    state->current_navigation.nav_artist_count = 2;
    strcpy(state->current_navigation.nav_artists[0].name, "Artist One");
    strcpy(state->current_navigation.nav_artists[0].key, "art-1");
    strcpy(state->current_navigation.nav_artists[1].name, "Artist Two");
    strcpy(state->current_navigation.nav_artists[1].key, "art-2");
    mzt_open_playerbar_info_ctx_menu(ui, 120.0f, 700.0f, state);
    g1 = ctx_find_label("Go to artist");
    assert(g1 >= 0 && ui->ctx_menu.items[g1].has_submenu);
    gsub = ui->ctx_menu.items[g1].submenu_idx;
    assert(gsub >= 0 && ui->ctx_menu.submenus[gsub].count == 2);
    assert(!strcmp(ui->ctx_menu.submenus[gsub].items[0].label, "Artist One"));
    assert(!strcmp(ui->ctx_menu.submenus[gsub].items[1].label, "Artist Two"));
    mzt_ctx_menu_close(ui);
    state->current_navigation = saved_cur_nav;

    /* Restore state cleanly */
    state->ext_items = saved_items;
    state->ext_item_count = saved_item_count;
    state->ext_in_detail = saved_in_det;
    state->ext_has_detail_root = saved_has_root;
    state->ext_detail_root = saved_root;
    state->conn = saved_conn;
    state->extensions = saved_exts;
    state->extension_count = saved_ext_count;
    state->extensions_loaded = saved_ext_loaded;
    state->ext_accounts = saved_accts;
    state->ext_account_count = saved_acct_count;
    memcpy(state->ext_accounts_ext_id, saved_accts_ext, sizeof(saved_accts_ext));
    mzt_ui_set_demo_mode(ui, saved_demo);
}

static void long_format_label_no_collapse(void) {
    bool saved_known = state->queue_generated_start_known;
    int saved_idx = state->queue_generated_start_index;
    char saved_label[sizeof(state->queue_autoplay_label)];
    char saved_source[sizeof(state->queue_autoplay_source)];
    memcpy(saved_label, state->queue_autoplay_label, sizeof(saved_label));
    memcpy(saved_source, state->queue_autoplay_source, sizeof(saved_source));

    state->queue_generated_start_known = true;
    state->queue_generated_start_index = 1;
    memset(state->queue_autoplay_label, 'L', sizeof(state->queue_autoplay_label) - 1U);
    state->queue_autoplay_label[sizeof(state->queue_autoplay_label) - 1U] = '\0';
    memset(state->queue_autoplay_source, 'S', sizeof(state->queue_autoplay_source) - 1U);
    state->queue_autoplay_source[sizeof(state->queue_autoplay_source) - 1U] = '\0';

    mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
    build(800);
    assert(tree != NULL && tree->count >= 2);
    const ush_access_node *sep = find("queue/list-separator");
    assert(sep != NULL && strlen(sep->name) > 180U);

    state->queue_generated_start_known = saved_known;
    state->queue_generated_start_index = saved_idx;
    memcpy(state->queue_autoplay_label, saved_label, sizeof(saved_label));
    memcpy(state->queue_autoplay_source, saved_source, sizeof(saved_source));
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT"));
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));
    char error[512] = "";
    renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 800, true, false, NULL, &paths, 0, error, sizeof(error));
    assert(renderer);
    ui = mzt_ui_create(mzt_renderer_measure_core(renderer));
    assert(ui);
    mzt_ui_set_demo_mode(ui, true);
    mzt_ui_set_paths(ui, &paths);
    mzt_ui_attach_renderer(ui, renderer);
    mzt_ipc *ipc = mzt_ipc_create();
    mzt_ipc_load_demo_fixture(ipc);
    state = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    access_state = mzt_access_create();
    assert(access_state && !mzt_access_build(access_state, ui, state, 1280, 800, true));
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    queue();
    editors(ipc);
    overlays(ipc);
    scrobblers_access(ipc);
    scrobbler_threshold();
    playerbar_and_files_search(ipc);
    extensions_chrome_access();
    submenus_and_context_menus(ipc);
    account_avatars_and_go_to_artist_submenus(ipc);
    long_format_label_no_collapse();
    for (int i = MZT_VIEW_QUEUE; i <= MZT_VIEW_DIAGNOSTICS; ++i) {
        mzt_ui_set_view(ui, (mzt_view)i);
        build(800);
        assert(!strcmp(tree->screen, mzt_view_name((mzt_view)i)));
        assert(find("frame/navigation"));
    }
    mzt_access_destroy(access_state);
    mzt_ipc_destroy(ipc);
    mzt_ui_destroy(ui);
    mzt_renderer_destroy(renderer);
    puts("Desktop semantics checks passed");
}
