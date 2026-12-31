#include "ui_access.h"
#include "ui_access_actions.h"
#include "ui_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static mzt_renderer *g_renderer;
static mzt_access *g_access;

static void send_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Keycode key, SDL_Keymod mod) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.key = key;
    ev.key.mod = mod;
    (void)mzt_ui_handle_event(ui, &ev, ipc, NULL);
}

static const ush_access_tree *build_tree(mzt_ui *ui, const mzt_ipc_state *st, umber_frame *out_frame) {
    umber_frame local;
    umber_frame *fp = out_frame != NULL ? out_frame : &local;
    assert(mzt_ui_build_frame(ui, 1280, 720, st, g_renderer, fp));
    const ush_access_tree *tree = mzt_access_build(g_access, ui, st, 1280, 720, true);
    assert(tree != NULL);
    mzt_ui_post_draw_scrub(ui);
    return tree;
}

static void activate_label(mzt_ui *ui, mzt_ipc *ipc, const char *role, const char *label) {
    const ush_access_tree *tree = build_tree(ui, mzt_ipc_get_state(ipc), NULL);
    for (size_t i = 0U; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        if (role != NULL && strcmp(n->role, role) != 0) continue;
        if (strcmp(n->name, label) != 0) continue;
        ush_access_request req = {.revision = tree->revision, .op = "act.activate", .node = n->id};
        assert(mzt_access_action(ui, ipc, NULL, tree, &req) == NULL);
        return;
    }
    fprintf(stderr, "missing accessible node role=%s label=%s\n", role ? role : "*", label);
    assert(0);
}

static bool tree_has_label_substr(const ush_access_tree *tree, const char *role, const char *substr) {
    for (size_t i = 0U; i < tree->count; ++i) {
        const ush_access_node *n = &tree->nodes[i];
        if (role != NULL && strcmp(n->role, role) != 0) continue;
        if (strstr(n->name, substr) != NULL) return true;
    }
    return false;
}

static bool frame_has_em_dash(const umber_frame *frame) {
    static const char em[3] = {'\xE2', '\x80', '\x94'};
    for (uint32_t i = 0U; i < frame->count; ++i) {
        const umber_command *cmd = &frame->commands[i];
        if (cmd->kind != UMBER_TEXT || cmd->text == NULL || cmd->length < 3U) continue;
        for (size_t j = 0U; j + 3U <= cmd->length; ++j) {
            if (memcmp(cmd->text + j, em, 3U) == 0) return true;
        }
    }
    return false;
}

static char *read_file_text(const char *path) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz >= 0);
    rewind(fp);
    char *buf = (char *)malloc((size_t)sz + 1U);
    assert(buf != NULL);
    size_t got = fread(buf, 1U, (size_t)sz, fp);
    assert(got == (size_t)sz);
    buf[got] = '\0';
    fclose(fp);
    return buf;
}

static void write_file_text(const char *path, const char *text) {
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    size_t len = strlen(text);
    assert(fwrite(text, 1U, len, fp) == len);
    fclose(fp);
}

static mzt_ui *create_ui(const mzt_paths *paths) {
    mzt_ui *ui = mzt_ui_create(mzt_renderer_measure_core(g_renderer));
    assert(ui != NULL);
    mzt_ui_attach_renderer(ui, g_renderer);
    mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, true);
    mzt_ui_set_paths(ui, paths);
    mzt_ui_load_workspace_and_skin(ui, NULL, false, MZT_PRESET_CLASSIC, false, NULL);
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    return ui;
}

static void check_source_navigation(const mzt_paths *paths) {
    mzt_ipc *ipc = mzt_ipc_create();
    assert(ipc);
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    st->conn = MZT_CONN_CONNECTED;
    st->protocol_version = 2;
    st->playlists = calloc(1, sizeof(*st->playlists));
    st->playlist_tracks = calloc(2, sizeof(*st->playlist_tracks));
    assert(st->playlists && st->playlist_tracks);
    st->playlists_loaded = true;
    st->playlist_count = st->playlist_cap = 1;
    st->playlist_track_count = st->playlist_track_cap = 2;
    st->playlists[0].id = st->loaded_playlist_id = 1;
    st->playlists[0].track_count = 2;
    strcpy(st->playlists[0].name, "Local files");
    for (int i = 0; i < 2; ++i) {
        mzt_playlist_track *item = &st->playlist_tracks[i];
        item->added_rank = item->added_source = i;
        item->item_id = i + 1;
        mzt_track_init(&item->track);
        item->track.path = mzt_textf(st->text, "%s/%d.ogg", getenv("MUZAITEN_STATE_ROOT"), i);
        write_file_text(item->track.path, "fixture");
    }
    mzt_ui *ui = create_ui(paths);
    mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
    mzt_ui_select_playlist(ui, st, 0, NULL);
    ui->playlist_items_focused = true;
    ui->playlist_sort = MZT_PL_NEWEST;
    (void)build_tree(ui, st, NULL);
    gishur_box row = {0};
    assert(mzt_ui_find_node_box(ui, ID_ROW_BASE, &row));
    assert(mzt_ui_open_context_menu_at(ui, row.x + 20.0f, row.y + row.height * 0.5f, st));
    assert(!strcmp(ui->ctx_menu.target_path, st->playlist_tracks[1].track.path));
    bool browse = false;
    for (int i = 0; i < ui->ctx_menu.count; ++i)
        if (!strcmp(ui->ctx_menu.items[i].label, "Browse in Muzaiten Files")) browse = true;
    assert(browse);
    mzt_close_all_popups(ui);

    st->lib_tracks = calloc(2, sizeof(*st->lib_tracks));
    assert(st->lib_tracks);
    st->lib_track_total = 2;
    st->lib_track_count = st->lib_track_cap = 2;
    st->lib_tracks_loaded = true;
    for (size_t i = 0; i < 2; ++i) mzt_track_init(&st->lib_tracks[i]);
    st->lib_tracks[0].missing = true;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    ui->lib_focus_panel = MZT_LP_TRACKS;
    ui->locate_connection = st->connection_generation;
    ui->locate_library_rev = st->library_push_rev;
    strcpy(ui->selected_album_key, "album");
    strcpy(ui->locate_source.album, "album");
    strcpy(ui->locate_source.file, "file");
    strcpy(ui->locate_source.version, "v1");
    const mzt_track_navigation located = {.source = ui->locate_source};
    mzt_track_set_navigation(&st->lib_tracks[1], st->text, &located);
    for (int pass = 0; pass < 3; ++pass) {
        mzt_sel_clear(ui);
        ui->locate_loading = true;
        st->lib_tracks[1].missing = pass == 1;
        if (pass == 2) {
            st->lib_tracks[0].missing = false;
            mzt_track_set_navigation(&st->lib_tracks[0], st->text, &located);
        }
        mzt_sync_track_source(ui, st);
        assert(!ui->locate_loading && ui->selected_row == (pass == 0 ? 1 : -1));
    }
    mzt_ui_destroy(ui);
    mzt_ipc_destroy(ipc);
}

int main(void) {
    assert(getenv("MUZAITEN_STATE_ROOT") != NULL);
    mzt_paths paths;
    assert(mzt_paths_resolve(&(mzt_paths_cli){0}, &paths));

    char error[512] = "";
    g_renderer = mzt_renderer_create(MZT_BACKEND_CPU, 1280, 720, true, false, NULL, &paths, 0, error, sizeof(error));
    assert(g_renderer != NULL);
    g_access = mzt_access_create();
    assert(g_access != NULL);
    check_source_navigation(&paths);

    mzt_ipc *ipc = mzt_ipc_create();
    assert(ipc != NULL);
    mzt_ipc_state *st = (mzt_ipc_state *)mzt_ipc_get_state(ipc);
    int pair[2] = {-1, -1};
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && mzt_ipc_attach_socket(ipc, pair[0]));
    st->conn = MZT_CONN_CONNECTED;
    st->hello_done = true;
    st->multiplexed_requests = true;
    st->protocol_version = 2;

    mzt_ui *ui = create_ui(&paths);
    assert(!mzt_kb_has_explicit_focus_order(&ui->kb));
    ui->lib_focus_panel = MZT_LP_TRACKS;

    /* 1. Default automatic order: Artists, Albums, Tracks, Queue. */
    (void)build_tree(ui, st, NULL);
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ALBUMS);
    send_key(ui, ipc, SDLK_SLASH, SDL_KMOD_NONE);
    assert(ui->psb_open && ui->psb_target == MZT_PSB_LIB_ALBUMS);
    send_key(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    assert(!ui->psb_open);
    send_key(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_TRACKS);

    /* 2. Swap Artists and Albums via View > Panel order...; automatic traversal follows immediately. */
    mzt_dialogs_open(ui, MZT_DLG_PANEL_ORDER, ipc, NULL);
    umber_frame panel_frame;
    const ush_access_tree *ptree = build_tree(ui, st, &panel_frame);
    assert(!frame_has_em_dash(&panel_frame));
    assert(tree_has_label_substr(ptree, "label", "follows visible Panel Order"));
    activate_label(ui, ipc, "button", "Move down");
    activate_label(ui, ipc, "button", "Close");
    assert(ui->dlg.active == MZT_DLG_NONE);
    assert(ui->layout.panel_order[0] == MZT_LP_ALBUMS && ui->layout.panel_order[1] == MZT_LP_ARTISTS);
    assert(!mzt_kb_has_explicit_focus_order(&ui->kb));

    /* Isolate traversal from the empty fixture frame that clamps scroll positions. */
    ui->facet_scroll_y = 111.0;
    ui->album_scroll_y = 222.0;
    ui->library_scroll_y = 333.0;
    ui->rs_queue_scroll_y = 444.0;
    snprintf(ui->selected_facet, sizeof(ui->selected_facet), "Artist0042");
    ui->album_cursor_idx = 5;
    ui->focused_row = 7;
    (void)ush_selection_click(ui->rs_queue_sel, 3U, 10U, USH_MOD_NONE);

    /* From Tracks, h now lands on Artists and / searches Artists; scroll and anchors stay intact. */
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ARTISTS);
    send_key(ui, ipc, SDLK_SLASH, SDL_KMOD_NONE);
    assert(ui->psb_open && ui->psb_target == MZT_PSB_LIB_ARTISTS);
    send_key(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ALBUMS);
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_QUEUE);
    send_key(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ALBUMS);
    send_key(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ARTISTS);
    send_key(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_TRACKS);
    assert(ui->facet_scroll_y == 111.0 && ui->album_scroll_y == 222.0 &&
           ui->library_scroll_y == 333.0 && ui->rs_queue_scroll_y == 444.0);
    size_t rs_focus = 0U;
    assert(ush_selection_focus(ui->rs_queue_sel, &rs_focus) && rs_focus == 3U);
    assert(strcmp(ui->selected_facet, "Artist0042") == 0 &&
           ui->album_cursor_idx == 5 && ui->focused_row == 7);

    /* 3. Hidden panes are skipped (Artists, Tracks via show_tracks_pane, Queue via show_right_queue / sidebar, Explorer). */
    ui->layout.show_artist_sidebar = false;
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ALBUMS);
    ui->layout.show_artist_sidebar = true;

    ui->lib_focus_panel = MZT_LP_ARTISTS;
    ui->layout.show_tracks_pane = false;
    send_key(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_QUEUE);
    ui->layout.show_tracks_pane = true;

    ui->lib_focus_panel = MZT_LP_TRACKS;
    ui->layout.show_right_queue = false;
    send_key(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ALBUMS);
    ui->layout.show_right_queue = true;

    ui->lib_focus_panel = MZT_LP_ARTISTS;
    ui->library_music_explorer = true;
    send_key(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_QUEUE);
    ui->library_music_explorer = false;

    ui->layout.show_artist_sidebar = false;
    ui->layout.show_album_grid = false;
    ui->layout.show_tracks_pane = false;
    ui->layout.show_right_sidebar = false;
    ui->lib_focus_panel = MZT_LP_TRACKS;
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_TRACKS);
    ui->layout.show_artist_sidebar = true;
    ui->layout.show_album_grid = true;
    ui->layout.show_tracks_pane = true;
    ui->layout.show_right_sidebar = true;

    /* Navigation cannot steal the Queue's down key; captured keys do not trigger workspace commands. */
    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    const ush_access_tree *nav_tree = build_tree(ui, st, NULL);
    assert(!tree_has_label_substr(nav_tree, "button", "Save"));
    assert(!tree_has_label_substr(nav_tree, "button", "Cancel"));
    assert(tree_has_label_substr(nav_tree, "button", "Close"));
    ui->dlg.kb_tab = MZT_KB_SCOPE_NAVIGATION;
    ui->dlg.kb_selected_action = 0;
    ui->dlg.kb_capturing = true;
    ui->dlg.kb_chord = false;
    send_key(ui, ipc, SDLK_J, SDL_KMOD_NONE);
    assert(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    assert(ui->dlg.notice_is_error && strstr(ui->dlg.notice, "Queue"));
    assert(!mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue"));
    assert(ui->view == MZT_VIEW_LIBRARY && ui->lib_focus_panel == MZT_LP_TRACKS);
    activate_label(ui, ipc, "button", "Close");
    assert(ui->dlg.active == MZT_DLG_NONE);

    /* 4. Immediate key-only edits (remapping focus_previous/focus_next + non-layout entries) stay automatic across restart. */
    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    activate_label(ui, ipc, "tab", "Library");
    umber_frame kb_auto_frame;
    const ush_access_tree *kbtree = build_tree(ui, st, &kb_auto_frame);
    assert(!frame_has_em_dash(&kb_auto_frame));
    assert(tree_has_label_substr(kbtree, "label", "Automatic (follows View > Panel order)"));
    assert(tree_has_label_substr(kbtree, "label", "Albums, Artists, Tracks, Queue"));
    assert(!tree_has_label_substr(kbtree, "button", "Follow Panel Order"));
    assert(!tree_has_label_substr(kbtree, "button", "Save"));
    assert(!tree_has_label_substr(kbtree, "button", "Cancel"));

    ui->dlg.scroll_y = 80.0;
    activate_label(ui, ipc, "row", "Previous panel");
    activate_label(ui, ipc, "button", "H  x");
    assert(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    activate_label(ui, ipc, "button", "Add key");
    send_key(ui, ipc, SDLK_LEFT, SDL_KMOD_ALT);
    assert(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    assert(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_LIBRARY, "focus_previous"));
    assert(!mzt_kb_has_explicit_focus_order(&ui->kb));

    activate_label(ui, ipc, "row", "Next panel");
    activate_label(ui, ipc, "button", "L  x");
    activate_label(ui, ipc, "button", "Add key");
    send_key(ui, ipc, SDLK_RIGHT, SDL_KMOD_ALT);
    assert(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    assert(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_LIBRARY, "focus_next"));
    assert(!mzt_kb_has_explicit_focus_order(&ui->kb));

    activate_label(ui, ipc, "tab", "Navigation");
    activate_label(ui, ipc, "row", "Queue (again reveals playing track)");
    activate_label(ui, ipc, "button", "Add key");
    send_key(ui, ipc, SDLK_Q, SDL_KMOD_CTRL | SDL_KMOD_SHIFT);
    assert(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    assert(ui->view == MZT_VIEW_LIBRARY);
    assert(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue"));

    activate_label(ui, ipc, "tab", "File explorer");
    activate_label(ui, ipc, "combobox", "Vim-style (j/k/h/l)");
    activate_label(ui, ipc, "menuitem", "Dired-style + hjkl arrows");
    assert(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    assert(strcmp(ui->kb.scopes[MZT_KB_SCOPE_EXPLORER].profile, "dired_hjkl") == 0);
    activate_label(ui, ipc, "checkbox", "Show keyboard hints in File explorer");
    assert(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    assert(ui->kb.explorer_show_hints);
    assert(!mzt_kb_has_explicit_focus_order(&ui->kb));

    /* Durability is already on disk before closing the editor. */
    char *dsl_key_only = read_file_text(ui->keybinds_path);
    assert(strstr(dsl_key_only, "focus-order") == NULL);
    assert(strstr(dsl_key_only, "bind focus_previous") != NULL);
    assert(strstr(dsl_key_only, "bind focus_next") != NULL);
    assert(strstr(dsl_key_only, "bind open_queue") != NULL);
    assert(strstr(dsl_key_only, "profile dired_hjkl") != NULL);
    assert(strstr(dsl_key_only, "show-hints yes") != NULL);
    free(dsl_key_only);

    activate_label(ui, ipc, "button", "Close");
    assert(ui->dlg.active == MZT_DLG_NONE);

    /* Simulate process restart: fresh UI loads workspace.state + keybindings.dsl. */
    mzt_ui_destroy(ui);
    ui = create_ui(&paths);
    assert(!mzt_kb_has_explicit_focus_order(&ui->kb));
    assert(ui->layout.panel_order[0] == MZT_LP_ALBUMS && ui->layout.panel_order[1] == MZT_LP_ARTISTS);
    ui->lib_focus_panel = MZT_LP_TRACKS;
    (void)build_tree(ui, st, NULL);
    send_key(ui, ipc, SDLK_LEFT, SDL_KMOD_ALT);
    assert(ui->lib_focus_panel == MZT_LP_ARTISTS);
    send_key(ui, ipc, SDLK_RIGHT, SDL_KMOD_ALT);
    assert(ui->lib_focus_panel == MZT_LP_TRACKS);
    /* An unbound H leaves focus unchanged. */
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_TRACKS);

    /* 5. Deliberately specified focus-order equal to default WINS over reordered layout.panel_order. */
    write_file_text(ui->keybinds_path,
                    "[navigation]\nprofile default\nbind open_queue \"Ctrl+Shift+Q\"\n\n"
                    "[queue]\nprofile dired_hjkl\n\n"
                    "[library]\nprofile dired_hjkl\nfocus-order artists albums tracks queue\n\n"
                    "[explorer]\nprofile dired_hjkl\nshow-hints yes\n");
    mzt_ui_destroy(ui);
    ui = create_ui(&paths);
    assert(mzt_kb_has_explicit_focus_order(&ui->kb));
    assert(ui->layout.panel_order[0] == MZT_LP_ALBUMS && ui->layout.panel_order[1] == MZT_LP_ARTISTS);
    ui->lib_focus_panel = MZT_LP_TRACKS;
    (void)build_tree(ui, st, NULL);
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ALBUMS);
    send_key(ui, ipc, SDLK_SLASH, SDL_KMOD_NONE);
    assert(ui->psb_open && ui->psb_target == MZT_PSB_LIB_ALBUMS);
    send_key(ui, ipc, SDLK_ESCAPE, SDL_KMOD_NONE);
    send_key(ui, ipc, SDLK_L, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_TRACKS);

    /* Both editors surface the active keyboard override; Panel Order OK/Reset never overwrites it. */
    mzt_dialogs_open(ui, MZT_DLG_PANEL_ORDER, ipc, NULL);
    ptree = build_tree(ui, st, &panel_frame);
    assert(!frame_has_em_dash(&panel_frame));
    assert(tree_has_label_substr(ptree, "label", "Overridden by Keybindings focus-order"));
    assert(tree_has_label_substr(ptree, "label", "Artists, Albums, Tracks, Queue"));
    activate_label(ui, ipc, "button", "Close");
    assert(mzt_kb_has_explicit_focus_order(&ui->kb));
    char *dsl_after_panel = read_file_text(ui->keybinds_path);
    assert(strstr(dsl_after_panel, "focus-order artists albums tracks queue") != NULL);
    free(dsl_after_panel);

    /* Keybindings Library tab shows override; Follow Panel Order applies immediately while preserving other entries. */
    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    activate_label(ui, ipc, "tab", "Library");
    umber_frame kb_exp_frame;
    kbtree = build_tree(ui, st, &kb_exp_frame);
    assert(!frame_has_em_dash(&kb_exp_frame));
    assert(tree_has_label_substr(kbtree, "label", "Custom keyboard focus-order"));
    assert(tree_has_label_substr(kbtree, "label", "Artists, Albums, Tracks, Queue"));
    assert(!tree_has_label_substr(kbtree, "button", "Save"));
    assert(!tree_has_label_substr(kbtree, "button", "Cancel"));
    activate_label(ui, ipc, "button", "Follow Panel Order");
    assert(ui->dlg.active == MZT_DLG_KEYBINDINGS);
    assert(!mzt_kb_has_explicit_focus_order(&ui->kb));
    assert(mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "open_queue"));
    assert(strcmp(ui->kb.scopes[MZT_KB_SCOPE_EXPLORER].profile, "dired_hjkl") == 0);
    assert(ui->kb.explorer_show_hints);
    kbtree = build_tree(ui, st, NULL);
    assert(tree_has_label_substr(kbtree, "label", "Automatic (follows View > Panel order)"));
    assert(tree_has_label_substr(kbtree, "label", "Albums, Artists, Tracks, Queue"));
    assert(!tree_has_label_substr(kbtree, "button", "Follow Panel Order"));

    char *dsl_after_auto = read_file_text(ui->keybinds_path);
    assert(strstr(dsl_after_auto, "focus-order") == NULL);
    assert(strstr(dsl_after_auto, "bind open_queue") != NULL);
    assert(strstr(dsl_after_auto, "profile dired_hjkl") != NULL);
    assert(strstr(dsl_after_auto, "show-hints yes") != NULL);
    free(dsl_after_auto);

    activate_label(ui, ipc, "button", "Close");
    assert(ui->dlg.active == MZT_DLG_NONE);
    mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, NULL);
    activate_label(ui, ipc, "tab", "Library");
    kbtree = build_tree(ui, st, NULL);
    assert(tree_has_label_substr(kbtree, "label", "Automatic (follows View > Panel order)"));
    assert(!tree_has_label_substr(kbtree, "button", "Follow Panel Order"));
    activate_label(ui, ipc, "button", "Close");
    assert(ui->dlg.active == MZT_DLG_NONE);

    /* Traversal immediately follows layout.panel_order again, and Panel Order reflects automatic mode. */
    ui->lib_focus_panel = MZT_LP_TRACKS;
    send_key(ui, ipc, SDLK_H, SDL_KMOD_NONE);
    assert(ui->lib_focus_panel == MZT_LP_ARTISTS);
    mzt_dialogs_open(ui, MZT_DLG_PANEL_ORDER, ipc, NULL);
    ptree = build_tree(ui, st, &panel_frame);
    assert(!frame_has_em_dash(&panel_frame));
    assert(tree_has_label_substr(ptree, "label", "follows visible Panel Order"));
    assert(!tree_has_label_substr(ptree, "label", "Overridden by Keybindings"));
    activate_label(ui, ipc, "button", "Close");

    /* 6. Legacy state.sqlite JSON migration distinguishes explicit mainPanel.focusOrder from absent order,
     * and hand-edited `focus-order auto` parses back to automatic. */
    mzt_keybinds kb_mig_auto, kb_mig_default, kb_auto_dsl;
    mzt_legacy_view_prefs vp;
    mzt_keybinds_init_defaults(&kb_mig_auto);
    assert(mzt_keybinds_migrate_legacy_json(
        &kb_mig_auto,
        "{\"fileExplorer.keyBindingProfile\":\"dired_hjkl\","
        "\"navigation.keyBindingOverrides\":\"{\\\"open_queue\\\":[\\\"Ctrl+1\\\"]}\"}",
        &vp));
    assert(!mzt_kb_has_explicit_focus_order(&kb_mig_auto));

    mzt_keybinds_init_defaults(&kb_mig_default);
    assert(mzt_keybinds_migrate_legacy_json(
        &kb_mig_default,
        "{\"mainPanel.focusOrder\":\"[\\\"artists\\\",\\\"albums\\\",\\\"tracks\\\",\\\"queue\\\"]\"}",
        &vp));
    assert(mzt_kb_has_explicit_focus_order(&kb_mig_default));

    static const char k_auto_dsl[] =
        "[library]\nprofile dired_hjkl\nfocus-order albums artists\nfocus-order auto\nbind focus_next \"]\"\n";
    mzt_keybinds_init_defaults(&kb_auto_dsl);
    assert(mzt_keybinds_parse_dsl(&kb_auto_dsl, k_auto_dsl, strlen(k_auto_dsl), NULL, 0U));
    assert(!mzt_kb_has_explicit_focus_order(&kb_auto_dsl));
    assert(mzt_kb_action_is_customized(&kb_auto_dsl, MZT_KB_SCOPE_LIBRARY, "focus_next"));

    mzt_ui_destroy(ui);
    close(pair[1]);
    mzt_ipc_destroy(ipc);
    mzt_access_destroy(g_access);
    mzt_renderer_destroy(g_renderer);
    puts("test_umber_panel_traversal: PASS");
    return 0;
}
