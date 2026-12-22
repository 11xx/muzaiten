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
