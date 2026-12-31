#include "ui_internal.h"
#include "ui_files.h"
#include "ui_access_actions.h"
#include "p6/p6_shell.h"

#include <math.h>
#include <sys/stat.h>
#if MUZAITEN_HAVE_SDBUS
#include <systemd/sd-bus.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum mzt_ctx_action {
    CTX_NONE = 0,
    /* Table header */
    CTX_COL_TOGGLE,
    CTX_COL_PRIORITY,
    CTX_COL_OPTIONS,
    CTX_QUEUE_PLAY_NEXT_BADGE,
    CTX_QUEUE_PLAY_NEXT_TITLE,
    CTX_QUEUE_LIVE_MIRROR,
    CTX_ART_MODE_SEPARATE,
    CTX_ART_MODE_INLINE,
    CTX_ART_FIT,
    CTX_COL_RESET,
    /* Artists sidebar */
    CTX_ARTIST_PLAY_ALL,
    CTX_ARTIST_PLAY_NEXT,
    CTX_ARTIST_ADD_QUEUE,
    CTX_ARTIST_RADIO,
    CTX_GROUP_BY,
    CTX_ARTIST_SHOW_COUNTS,
    CTX_ARTIST_RESET_LAYOUT,
    /* Albums / Explorer */
    CTX_ALBUM_PLAY,
    CTX_ALBUM_PLAY_ALT,
    CTX_ALBUM_PLAY_NEXT,
    CTX_ALBUM_ADD_QUEUE,
    CTX_ALBUM_ADD_PLAYLIST,
    CTX_ALBUM_RADIO,
    CTX_ALBUM_SORT,
    CTX_ALBUM_SORT_DESC,
    CTX_ALBUM_REVERSE_GROUPS,
    CTX_ALBUM_ALIGN,
    CTX_ALBUM_MARK_ALL,
    CTX_ALBUM_UNMARK_ALL,
    CTX_ALBUM_CLEAR_RATING,
    /* Track rows */
    CTX_TRACK_PLAY,
    CTX_TRACK_PLAY_ALT,
    CTX_TRACK_PLAY_NEXT,
    CTX_TRACK_ADD_QUEUE,
    CTX_TRACK_ADD_PLAYLIST,
    CTX_TRACK_REMOVE_FROM_PL,
    CTX_TRACK_RADIO,
    CTX_TRACK_NEVER_RADIO,
    CTX_TRACK_NO_LEARN,
    CTX_TRACK_RATE,
    CTX_TRACK_LIKE,
    CTX_TRACK_DISLIKE,
    CTX_TRACK_COPY_PATH,
    CTX_TRACK_PROPERTIES,
    /* Search context actions */
    CTX_SEARCH_RANKING,
    CTX_SEARCH_REBUILD_INDEX,
    CTX_SEARCH_SEMANTIC,
    /* Queue rows / empty */
    CTX_Q_PLAY,
    CTX_Q_LOCATE_SOURCE,
    CTX_Q_GO_TO_ALBUM,
    CTX_Q_GO_TO_ARTIST,
    CTX_Q_EXT_RADIO,
    CTX_PL_WORKFLOW,
    CTX_PL_EDIT_MATCH,
    CTX_PL_EDIT_COMMENT,
    CTX_PL_INSPECT_MATCHES,
    CTX_PL_MOVE,
    CTX_Q_MOVE_TOP,
    CTX_Q_MOVE_BOTTOM,
    CTX_Q_MOVE_AFTER_PLAYING,
    CTX_Q_MOVE_UP,
    CTX_Q_MOVE_DOWN,
    CTX_Q_CUT,
    CTX_Q_COPY,
    CTX_Q_PASTE,
    CTX_Q_REMOVE,
    CTX_Q_TOGGLE_AUTOPLAY,
    CTX_Q_SET_AUTOPLAY_SOURCE,
    CTX_Q_OPEN_AUTOPLAY_SOURCES,
    CTX_Q_UNDO,
    CTX_Q_REDO,
    CTX_Q_DEDUP,
    CTX_Q_CLEAR_PN,
    CTX_Q_CLEAR,
    CTX_Q_SAVE_AS,
    MZT_CTX_QUEUE_HIDE_SEPARATOR,
    MZT_CTX_QUEUE_CANCEL_RADIO,
    MZT_CTX_QUEUE_RETRY_RADIO,
    /* Playlists sidebar */
    CTX_PL_PLAY,
    CTX_PL_PLAY_ALT,
    CTX_PL_PLAY_NEXT,
    CTX_PL_ADD_QUEUE,
    CTX_PL_NEW,
    CTX_PL_REMOTE_PUSH,
    CTX_PL_REMOTE_CREATE,
    CTX_PL_RENAME,
    CTX_PL_DELETE,
    CTX_PL_RESTORE_SNAP,
    CTX_PL_REMOVE_SNAP,
    CTX_PL_MULTI_PLAY,
    CTX_PL_MULTI_PLAY_NEXT,
    CTX_PL_MULTI_ADD_QUEUE,
    CTX_PL_MULTI_DELETE,
    /* Files explorer */
    CTX_FILES_SORT,
    CTX_FILES_SORT_DESC,
    CTX_FILES_SORT_REV_GROUPS,
    CTX_FILES_KB_PROFILE,
    CTX_FILES_SET_START_DIR,
    CTX_FILES_SCAN_DIR,
    CTX_FILES_REVIEW_RATINGS,
    CTX_RATING_SYNC,
    CTX_RATING_REVIEW,
    CTX_SCAN_POWER,
    CTX_AUDIO_ANALYSIS,
    CTX_DUPLICATE_COPIES,
    CTX_TRACK_CLEAR_PREF,
    CTX_TRACK_CLEAR_OVERRIDE,
    CTX_TRACK_ANNOTATION,
    CTX_TRACK_EPHEMERAL,
    CTX_REMOVE_MISSING_LIBRARY,
    /* RightSidebar TrackInfoPanel */
    CTX_RS_INFO_COPY,
    CTX_RS_INFO_CONFIGURE,
    /* NavigationBar */
    CTX_NAV_CUSTOMIZE,
    CTX_NAV_HIDE,
    /* PlayerBar & Radio */
    CTX_PB_GO_TO_ALBUM,
    CTX_PB_GO_TO_ARTIST,
    CTX_PB_FIND_LIBRARY,
    CTX_PB_OPEN_DIR,
    CTX_TRACK_BROWSE,
    CTX_TRACK_GO_TO_ARTIST,
    CTX_TRACK_GO_TO_ALBUM,
    CTX_Q_BROWSE,
    CTX_FILES_SHOW,
    CTX_FILES_PIN,
    CTX_FILES_PLAY_DIR,
    CTX_FILES_NEXT_DIR,
    CTX_FILES_QUEUE_DIR,
    CTX_HIST_SHOW_FILE,
    CTX_PB_RATING_PREF,
    CTX_PB_PROPERTIES,
    CTX_RADIO_ADVENTUROUS,
    CTX_RADIO_CUSTOMIZE,
    CTX_RADIO_TASTE_PROFILE,
    CTX_RADIO_RANKING,
    CTX_STOP_AFTER,
    /* Extensions catalogue items & hub/detail menus */
    CTX_EXT_PLAY,
    CTX_EXT_PLAY_ALT,
    CTX_EXT_PLAY_NEXT,
    CTX_EXT_ENQUEUE,
    CTX_EXT_ADD_TO_PLAYLIST,
    CTX_EXT_RADIO,
    CTX_EXT_DETAIL,
    CTX_EXT_GO_TO_ALBUM,
    CTX_EXT_GO_TO_ARTIST,
    CTX_EXT_COMP_ACTION,
    CTX_EXT_DETAIL_DIRECT,
    CTX_EXT_REFRESH_DETAIL,
    CTX_EXT_SAVE_PLAYLIST_COPY,
    CTX_EXT_RATE_DETAIL,
    CTX_EXT_HUB_REFRESH,
    CTX_EXT_HUB_CUSTOMIZE_TABS,
    CTX_EXT_HUB_CUSTOMIZE_SHELVES,
    CTX_EXT_HUB_EXT_ACTION,
    CTX_EXT_HUB_SWITCH_ACCOUNT,
    CTX_EXT_HUB_MANAGE,
    CTX_EXT_HUB_SIGN_OUT,
    CTX_EXT_SEC_TOGGLE,
    CTX_EXT_SEC_HIDE,
    CTX_EXT_COL_TOGGLE,
} mzt_ctx_action;

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void maybe_fetch_queue_slice(mzt_ui *ui, mzt_ipc *ipc) {
    mzt_ensure_queue_slice_coverage(ui, ipc);
}

static p6_text_input *lib_filter_input_at(mzt_ui *ui, int panel) {
    if (ui == NULL) return NULL;
    if (panel == 0) return &ui->filter_artists_input;
    if (panel == 1) return &ui->filter_albums_input;
    if (panel == 2) return &ui->filter_tracks_input;
    return NULL;
}

static void set_lib_filter_focus(mzt_ui *ui, int panel, SDL_Window *win) {
    if (ui == NULL) return;
    mzt_blur_all_text_inputs(ui);
    if (panel >= 0 && panel <= 2) {
        ui->lib_active_filter_panel = panel;
        ui->lib_last_panel = panel;
        p6_text_input *ti = lib_filter_input_at(ui, panel);
        if (ti != NULL) p6_text_input_set_focused(ti, true, (uint64_t)mzt_now_ms());
    }
    mzt_sync_text_input_mode(ui, win);
}

static void open_text_prompt_modal(mzt_ui *ui, mzt_prompt_action action,
                                   const char *title, const char *label,
                                   const char *placeholder, const char *ok_label,
                                   const char *initial_text, bool select_all,
                                   int64_t pl_id, const char *pl_core_id,
                                   SDL_Window *win) {
    if (ui == NULL) return;
    mzt_overlay_remember_focus(ui);
    mzt_close_all_popups(ui);
    mzt_blur_all_text_inputs(ui);
    ui->active_modal = MZT_MODAL_TEXT_PROMPT;
    ui->prompt_action = action;
    cat_copy(ui->prompt_title, sizeof(ui->prompt_title), title != NULL ? title : "Enter Name");
    cat_copy(ui->prompt_label, sizeof(ui->prompt_label), label != NULL ? label : "Name:");
    cat_copy(ui->prompt_placeholder, sizeof(ui->prompt_placeholder),
             placeholder != NULL ? placeholder : "Enter name...");
    cat_copy(ui->prompt_ok_label, sizeof(ui->prompt_ok_label), ok_label != NULL ? ok_label : "OK");
    ui->prompt_target_pl_id = pl_id;
    cat_copy(ui->prompt_target_pl_core_id, sizeof(ui->prompt_target_pl_core_id),
             pl_core_id != NULL ? pl_core_id : "");
    (void)p6_text_input_set_text(&ui->modal_text_input, initial_text != NULL ? initial_text : "");
    if (select_all) {
        p6_text_input_select_all(&ui->modal_text_input);
    }
    p6_text_input_set_focused(&ui->modal_text_input, true, (uint64_t)mzt_now_ms());
    mzt_sync_text_input_mode(ui, win);
}

static void close_text_prompt_modal(mzt_ui *ui, SDL_Window *win) {
    if (ui == NULL) return;
    p6_text_input_set_focused(&ui->modal_text_input, false, 0ULL);
    ui->prompt_action = MZT_PROMPT_NONE;
    if (ui->active_modal == MZT_MODAL_TEXT_PROMPT) {
        ui->active_modal = MZT_MODAL_NONE;
        mzt_ui_cancel_modal_sb_drags(ui);
    }
    mzt_sync_text_input_mode(ui, win);
}

/* Capture at menu opening or keypress. Marks follow model order, including offscreen tiles. */
static void capture_playlist_albums(mzt_ui *ui, const mzt_ipc_state *st, const mzt_cat_album *clicked) {
    ui->album_add.count = 0;
    if (!st || st->conn != MZT_CONN_CONNECTED || st->album_write_pending) return;
    const int cursor = clicked ? -1 : ui->album_cursor_idx;
    for (int i = 0; i < ui->album_marked_count; ++i) {
        const struct mzt_album_mark *mark = &ui->album_marked_keys[i];
        if (!mark->identified || mark->revision != st->lib_album_revision ||
            (mark->connection && mark->connection != st->connection_generation)) return;
    }
    const size_t wanted = ui->album_marked_count ? (size_t)ui->album_marked_count : 1U;
    mzt_playlist_album *albums = calloc(wanted, sizeof(*albums));
    if (!albums) return;
    free(ui->album_add.albums);
    ui->album_add.albums = albums;
    size_t count = 0;
    for (int i = 0; i < ui->catalog.album_count; ++i) {
        const mzt_cat_album *a = &ui->catalog.albums[i];
        if (ui->album_marked_count ? !mzt_album_is_marked(ui, a) :
            clicked ? a != clicked : i != cursor) continue;
        if (count >= wanted || !a->selection_key[0] || a->invalid_playlist_key ||
            a->library_revision != st->lib_album_revision) return;
        if (a->connection_generation && a->connection_generation != st->connection_generation) return;
        const char *artist = a->empty_album_artist ? "" : a->artist;
        cat_copy(albums[count].key, sizeof(albums[count].key), a->selection_key);
        cat_copy(albums[count].artist, sizeof(albums[count].artist), artist);
        ++count;
    }
    if (count != wanted) return;
    ui->album_add.count = count;
    ui->album_add.marks = ui->album_marked_count;
    ui->album_add.cursor = cursor;
    ui->album_add.connection = st->connection_generation;
    ui->album_add.revision = st->lib_album_revision;
    ui->album_add.push = st->library_push_rev;
    cat_copy(ui->album_add.generation, sizeof(ui->album_add.generation), st->store_generation);
}

static bool playlist_albums_current(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (!st || st->conn != MZT_CONN_CONNECTED || !ui->album_add.count ||
        ui->view != MZT_VIEW_LIBRARY || st->connection_generation != ui->album_add.connection ||
        strcmp(st->store_generation, ui->album_add.generation) || st->library_push_rev != ui->album_add.push ||
        st->lib_album_revision != ui->album_add.revision || ui->album_add.marks != ui->album_marked_count)
        return false;
    size_t n = 0;
    for (int i = 0; i < ui->catalog.album_count; ++i) {
        const mzt_cat_album *a = &ui->catalog.albums[i];
        if (ui->album_add.marks) {
            if (!mzt_album_is_marked(ui, a)) continue;
        } else if (ui->album_add.cursor >= 0) {
            if (ui->album_cursor_idx != ui->album_add.cursor) return false;
            if (i != ui->album_add.cursor) continue;
        } else if (strcmp(a->selection_key, ui->album_add.albums[0].key) ||
                   strcmp(a->empty_album_artist ? "" : a->artist, ui->album_add.albums[0].artist)) continue;
        if (n >= ui->album_add.count || a->invalid_playlist_key ||
            a->library_revision != ui->album_add.revision ||
            strcmp(a->selection_key, ui->album_add.albums[n].key) ||
            strcmp(a->empty_album_artist ? "" : a->artist, ui->album_add.albums[n].artist)) return false;
        ++n;
    }
    return n == ui->album_add.count;
}

static void activate_add_pl_modal(mzt_ui *ui, const mzt_ipc_state *st, SDL_Window *win) {
    if (ui == NULL) {
        return;
    }
    mzt_overlay_remember_focus(ui);
    mzt_blur_all_text_inputs(ui);
    mzt_add_pl_reset_state(ui, st);
    ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
    p6_text_input_set_focused(&ui->add_pl_search_input, true, (uint64_t)mzt_now_ms());
    mzt_sync_text_input_mode(ui, win);
}

static void open_album_playlist_picker(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st) {
    if (!playlist_albums_current(ui, st)) {
        mzt_ui_set_notice(ui, "Select complete, current albums before adding to a playlist.");
        return;
    }
    ui->modal_add_pl_path_count = 0;
    ui->modal_add_pl_item_count = 0;
    ui->modal_add_pl_path[0] = 0;
    const bool current = st->playlists_loaded && st->playlist_list_push == st->playlists_push_rev;
    ui->album_add.list_revision = current ? st->playlist_list_revision : 0;
    activate_add_pl_modal(ui, st, NULL);
    if (!current) mzt_ipc_fetch_playlists(ipc);
}

static void submit_playlist_albums(mzt_ui *ui, mzt_ipc *ipc, const mzt_playlist_info *target, const char *name) {
    const mzt_ipc_state *st = ipc ? mzt_ipc_get_state(ipc) : NULL;
    const bool sent = playlist_albums_current(ui, st) &&
        (!target || (st->playlists_loaded && st->playlist_list_push == st->playlists_push_rev &&
                     ui->album_add.list_revision == st->playlist_list_revision)) &&
        mzt_ipc_playlist_albums(ipc, ui->album_add.albums, ui->album_add.count, target, name);
    ui->album_add.count = 0;
    mzt_ui_set_notice(ui, sent ? "Adding albums to playlist..." : "Cannot add these albums. Refresh and try again.");
}

static void add_pl_scroll_selected_into_view(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL) {
        return;
    }
    int sel = mzt_add_pl_resolve_selected(ui, st);
    int vpos = mzt_add_pl_visible_pos(ui, st, sel);
    if (vpos < 0) {
        return;
    }
    double pitch = (double)MZT_ADD_PL_ROW_PITCH;
    double top = (double)vpos * pitch;
    double bot = top + pitch;
    double view_h = ui->popup_add_pl_list_rect.visible && ui->popup_add_pl_list_rect.h > 1.0f
        ? (double)ui->popup_add_pl_list_rect.h : 184.0;
    mzt_smooth_cancel(&ui->add_pl_smooth);
    if (top < ui->add_pl_scroll_y) {
        ui->add_pl_scroll_y = top;
    } else if (bot > ui->add_pl_scroll_y + view_h) {
        ui->add_pl_scroll_y = bot - view_h;
    }
    if (ui->add_pl_scroll_y < 0.0) {
        ui->add_pl_scroll_y = 0.0;
    }
    if (ui->add_pl_scroll_y > ui->add_pl_max_scroll) {
        ui->add_pl_scroll_y = ui->add_pl_max_scroll;
    }
}

static void open_new_playlist_from_add_modal(mzt_ui *ui, const mzt_ipc_state *st, SDL_Window *win) {
    if (ui == NULL || !mzt_add_pl_can_create_new(ui, st)) {
        return;
    }
    const char *raw = p6_text_input_text(&ui->add_pl_search_input);
    while (*raw == ' ' || *raw == '\t') {
        raw++;
    }
    size_t len = strlen(raw);
    while (len > 0U && (raw[len - 1U] == ' ' || raw[len - 1U] == '\t')) {
        len--;
    }
    char init[192] = "";
    if (len > 0U) {
        if (len >= sizeof(init)) {
            len = sizeof(init) - 1U;
        }
        memcpy(init, raw, len);
        init[len] = '\0';
    }
    open_text_prompt_modal(ui, MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS, "Add to playlist",
                           "New playlist name", "Playlist name", "Create and add",
                           init, init[0] != '\0', 0, NULL, win);
}

static void ensure_add_pl_lists_loaded(mzt_ipc *ipc, const mzt_ipc_state *st) {
    if (ipc == NULL || st == NULL || st->conn != MZT_CONN_CONNECTED) return;
    if (!st->playlists_loaded) {
        (void)mzt_ipc_fetch_playlists(ipc);
    }
    if (st->workflows[MZT_WORKFLOW_OBS_LIST].data == NULL &&
        !st->workflows[MZT_WORKFLOW_OBS_LIST].pending) {
        (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_OBS_LIST, "observed-playlists", "{\"action\":\"list\"}");
    }
}

static void add_pl_item_fill_from_track(mzt_playlist_add_item *out, const mzt_track *t) {
    if (out == NULL || t == NULL) return;
    if (out->path[0] == '\0' && t->path[0] != '\0') cat_copy(out->path, sizeof(out->path), t->path);
    if (out->ext_connection_id[0] == '\0' && t->ext_connection_id[0] != '\0')
        cat_copy(out->ext_connection_id, sizeof(out->ext_connection_id), t->ext_connection_id);
    if (out->recording_id[0] == '\0' && t->recording_id[0] != '\0')
        cat_copy(out->recording_id, sizeof(out->recording_id), t->recording_id);
    if (out->listing_id[0] == '\0' && t->listing_id[0] != '\0')
        cat_copy(out->listing_id, sizeof(out->listing_id), t->listing_id);
    if (out->title[0] == '\0' && t->title[0] != '\0') cat_copy(out->title, sizeof(out->title), t->title);
    if (out->artist[0] == '\0' && t->artist[0] != '\0') cat_copy(out->artist, sizeof(out->artist), t->artist);
    if (out->album[0] == '\0' && t->album[0] != '\0') cat_copy(out->album, sizeof(out->album), t->album);
    if (out->duration_sec <= 0.0 && t->duration_sec > 0.0) out->duration_sec = t->duration_sec;
}

static void add_pl_item_enrich_from_state(mzt_playlist_add_item *out, const mzt_ui *ui, const mzt_ipc_state *st) {
    if (out == NULL || out->path[0] == '\0') return;
    if (st != NULL) {
        if (st->properties_details.loaded && strcmp(st->properties_details.track.path, out->path) == 0) {
            add_pl_item_fill_from_track(out, &st->properties_details.track);
        }
        if (st->active_details.loaded && strcmp(st->active_details.track.path, out->path) == 0) {
            add_pl_item_fill_from_track(out, &st->active_details.track);
        }
        if (st->current_path[0] != '\0' && strcmp(st->current_path, out->path) == 0) {
            if (out->ext_connection_id[0] == '\0' && st->current_ext_connection_id[0] != '\0')
                cat_copy(out->ext_connection_id, sizeof(out->ext_connection_id), st->current_ext_connection_id);
            if (out->title[0] == '\0' && st->current_title[0] != '\0')
                cat_copy(out->title, sizeof(out->title), st->current_title);
            if (out->artist[0] == '\0' && st->current_artist[0] != '\0')
                cat_copy(out->artist, sizeof(out->artist), st->current_artist);
            if (out->album[0] == '\0' && st->current_album[0] != '\0')
                cat_copy(out->album, sizeof(out->album), st->current_album);
            if (out->duration_sec <= 0.0 && st->duration_sec > 0.0)
                out->duration_sec = st->duration_sec;
        }
        for (size_t i = 0U; i < st->queue_count; ++i) {
            if (strcmp(st->queue_items[i].path, out->path) == 0) {
                add_pl_item_fill_from_track(out, &st->queue_items[i]);
                break;
            }
        }
        for (size_t i = 0U; i < st->playlist_track_count; ++i) {
            if (strcmp(st->playlist_tracks[i].track.path, out->path) == 0) {
                add_pl_item_fill_from_track(out, &st->playlist_tracks[i].track);
                break;
            }
        }
        for (size_t i = 0U; i < st->search_hit_count; ++i) {
            if (strcmp(st->search_hits[i].track.path, out->path) == 0) {
                add_pl_item_fill_from_track(out, &st->search_hits[i].track);
                break;
            }
        }
        for (size_t i = 0U; i < st->lib_track_count; ++i) {
            if (strcmp(st->lib_tracks[i].path, out->path) == 0) {
                add_pl_item_fill_from_track(out, &st->lib_tracks[i]);
                break;
            }
        }
        for (size_t i = 0U; i < st->history_count; ++i) {
            if (strcmp(st->history_rows[i].track.path, out->path) == 0) {
                add_pl_item_fill_from_track(out, &st->history_rows[i].track);
                break;
            }
        }
    }
    if (ui != NULL && out->title[0] == '\0') {
        for (int i = 0; i < ui->catalog.track_count; ++i) {
            if (strcmp(ui->catalog.tracks[i].path, out->path) == 0) {
                cat_copy(out->title, sizeof(out->title), ui->catalog.tracks[i].title);
                if (out->artist[0] == '\0') cat_copy(out->artist, sizeof(out->artist), ui->catalog.tracks[i].artist);
                if (out->album[0] == '\0') cat_copy(out->album, sizeof(out->album), ui->catalog.tracks[i].album);
                if (out->duration_sec <= 0.0) out->duration_sec = ui->catalog.tracks[i].duration_sec;
                break;
            }
        }
    }
}

/* An edit without a player would only change this window until the next reply. */
static bool playlist_player_ready(mzt_ui *ui, const mzt_ipc_state *st) {
    if (st != NULL && (st->conn == MZT_CONN_CONNECTED || st->conn == MZT_CONN_DEMO)) return true;
    mzt_ui_set_notice(ui, "Not connected to the player. Try again once it is back.");
    return false;
}

static bool confirm_add_to_playlist(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->active_modal != MZT_MODAL_ADD_TO_PLAYLIST) {
        return false;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    bool use_ipc_pl = mzt_add_pl_use_live(ui, st);
    int idx = mzt_add_pl_resolve_selected(ui, st);
    if (idx < 0) {
        return false;
    }
    if (!playlist_player_ready(ui, st)) return true;
    if (ui->album_add.count > 0U) {
        if (use_ipc_pl && st != NULL && (size_t)idx < st->playlist_count) {
            submit_playlist_albums(ui, ipc, &st->playlists[idx], NULL);
        } else {
            mzt_ui_set_notice(ui, "Playlist unavailable");
        }
        p6_text_input_set_focused(&ui->add_pl_search_input, false, 0ULL);
        ui->active_modal = MZT_MODAL_NONE;
        mzt_ui_cancel_modal_sb_drags(ui);
        mzt_sync_text_input_mode(ui, win);
        return true;
    }
    const bool connected = st != NULL && st->conn == MZT_CONN_CONNECTED;
    const char *obs_id = NULL;
    bool sent = false;
    if (ipc != NULL && use_ipc_pl && st != NULL &&
        mzt_add_pl_is_observed(ui, st, idx, &obs_id, NULL, 0U) && obs_id != NULL && obs_id[0] != '\0') {
        if (ui->modal_add_pl_item_count > 0 && ui->modal_add_pl_items != NULL) {
            sent = mzt_ipc_observed_add_items(ipc, obs_id, ui->modal_add_pl_items,
                                              (size_t)ui->modal_add_pl_item_count);
        } else if (ui->modal_add_pl_path[0] != '\0') {
            mzt_playlist_add_item one = {0};
            cat_copy(one.path, sizeof(one.path), ui->modal_add_pl_path);
            one.catalogue_row = -1;
            add_pl_item_enrich_from_state(&one, ui, st);
            sent = mzt_ipc_observed_add_items(ipc, obs_id, &one, 1U);
        }
        if (!sent) {
            mzt_ui_set_notice(ui, "Could not add track to saved playlist draft");
        } else if (!connected) {
            mzt_ui_set_notice(ui, "Added to saved playlist draft (not synced upstream)");
        }
    } else if (ipc != NULL && use_ipc_pl && st != NULL && (size_t)idx < st->playlist_count) {
        if (ui->modal_add_pl_item_count > 0 && ui->modal_add_pl_items != NULL) {
            sent = mzt_ipc_playlist_add_track_items(ipc, st->playlists[idx].id,
                                                    st->playlists[idx].core_id,
                                                    ui->modal_add_pl_items,
                                                    (size_t)ui->modal_add_pl_item_count);
        } else if (ui->modal_add_pl_path_count > 0 && ui->modal_add_pl_paths != NULL) {
            size_t pc = (size_t)ui->modal_add_pl_path_count;
            const char **ptrs = malloc(pc * sizeof(*ptrs));
            if (ptrs != NULL) {
                for (size_t k = 0U; k < pc; ++k) {
                    ptrs[k] = ui->modal_add_pl_paths[k];
                }
                sent = mzt_ipc_playlist_add_items(ipc, st->playlists[idx].id,
                                                  st->playlists[idx].core_id, ptrs, pc);
                free((void *)ptrs);
            }
        } else if (ui->modal_add_pl_path[0] != '\0') {
            sent = mzt_ipc_playlist_add_item(ipc, st->playlists[idx].id,
                                             st->playlists[idx].core_id, ui->modal_add_pl_path);
        }
        if (!sent) {
            mzt_ui_set_notice(ui, "Could not send add-to-playlist request");
        } else if (!connected) {
            mzt_ui_set_notice(ui, ui->modal_add_pl_path_count > 1
                                  ? "Added selected tracks to playlist"
                                  : "Added track to playlist");
        }
    } else if (!connected) {
        mzt_ui_set_notice(ui, ui->modal_add_pl_path_count > 1
                              ? "Added selected tracks to playlist"
                              : "Added track to playlist");
    }
    p6_text_input_set_focused(&ui->add_pl_search_input, false, 0ULL);
    ui->active_modal = MZT_MODAL_NONE;
    mzt_ui_cancel_modal_sb_drags(ui);
    mzt_sync_text_input_mode(ui, win);
    return true;
}

static bool commit_text_prompt_modal(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->active_modal != MZT_MODAL_TEXT_PROMPT) return false;
    const char *raw = p6_text_input_text(&ui->modal_text_input);
    const char *s = raw;
    while (*s == ' ' || *s == '\t') s++;
    size_t len = strlen(s);
    while (len > 0U && (s[len - 1U] == ' ' || s[len - 1U] == '\t')) len--;
    if (len == 0U) {
        mzt_ui_set_notice(ui, ui->prompt_action == MZT_PROMPT_EXTENSION_ACTION ? "Enter text for the extension" : "Name cannot be empty");
        return true;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (!playlist_player_ready(ui, st)) return true;
    char *trimmed = (char *)malloc(len + 1U);
    if (trimmed == NULL) return false;
    memcpy(trimmed, s, len);
    trimmed[len] = '\0';

    mzt_prompt_action act = ui->prompt_action;
    int64_t pl_id = ui->prompt_target_pl_id;
    char pl_core[128];
    cat_copy(pl_core, sizeof(pl_core), ui->prompt_target_pl_core_id);
    const bool connected = st != NULL && st->conn == MZT_CONN_CONNECTED;

    switch (act) {
    case MZT_PROMPT_NEW_PLAYLIST: {
        bool sent = ipc != NULL && mzt_ipc_playlist_create(ipc, trimmed, "");
        if (!sent && connected) mzt_ui_set_notice(ui, "Could not create playlist");
        else if (!connected) mzt_ui_set_notice(ui, "Playlist created");
        break;
    }
    case MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS: {
        if (ui->album_add.count) {
            submit_playlist_albums(ui, ipc, NULL, trimmed);
            break;
        }
        bool sent = false;
        if (ipc != NULL) {
            if (ui->modal_add_pl_item_count > 0 && ui->modal_add_pl_items != NULL) {
                sent = mzt_ipc_playlist_create_with_items(ipc, trimmed, "",
                                                          ui->modal_add_pl_items,
                                                          (size_t)ui->modal_add_pl_item_count);
            } else {
                size_t pc = (size_t)(ui->modal_add_pl_path_count > 0 ? ui->modal_add_pl_path_count : 0);
                const char **ptrs = pc > 0U ? (const char **)malloc(pc * sizeof(*ptrs)) : NULL;
                if (ptrs != NULL) {
                    for (size_t k = 0U; k < pc; ++k) ptrs[k] = ui->modal_add_pl_paths[k];
                }
                sent = mzt_ipc_playlist_create_with_paths(ipc, trimmed, "", ptrs, ptrs != NULL ? pc : 0U);
                free((void *)ptrs);
            }
        }
        if (!sent && connected) mzt_ui_set_notice(ui, "Could not create playlist");
        else if (!connected) mzt_ui_set_notice(ui, "Playlist created");
        break;
    }
    case MZT_PROMPT_RENAME_PLAYLIST: {
        bool sent = ipc != NULL && mzt_ipc_playlist_rename(ipc, pl_id, pl_core, trimmed);
        if (!sent && connected) mzt_ui_set_notice(ui, "Could not rename playlist");
        else if (!connected) mzt_ui_set_notice(ui, "Playlist renamed");
        break;
    }
    case MZT_PROMPT_SAVE_QUEUE_AS: {
        bool sent = ipc != NULL && mzt_ipc_snapshot_save_as(ipc, trimmed);
        if (!sent && connected) mzt_ui_set_notice(ui, "Could not save current queue");
        else if (!connected) mzt_ui_set_notice(ui, "Saved current queue");
        break;
    }
    case MZT_PROMPT_FORK_QUEUE:
        if (!mzt_ipc_queue_diff_edit(ipc, "fork", pl_core, trimmed)) {
            mzt_ui_set_notice(ui, "The queue diff changed. Reopen it before forking.");
        }
        break;
    case MZT_PROMPT_EXTENSION_ACTION:
        if (!mzt_ipc_extensions_invoke(ipc, ui->prompt_extension_id, ui->prompt_extension_action, trimmed)) {
            mzt_ui_set_notice(ui, "Extension action is unavailable");
        }
        break;
    case MZT_PROMPT_NONE:
    default:
        break;
    }

    free(trimmed);
    close_text_prompt_modal(ui, win);
    return true;
}

static void apply_library_group_mode(mzt_ui *ui, const char *mode) {
    if (ui == NULL || mode == NULL || mode[0] == '\0') return;
    cat_copy(ui->layout.artists_group_by, sizeof(ui->layout.artists_group_by), mode);
    if (strcmp(mode, "genre") == 0) ui->sidebar_tab = MZT_SIDEBAR_GENRES;
    else if (strcmp(mode, "year") == 0) ui->sidebar_tab = MZT_SIDEBAR_YEARS;
    else ui->sidebar_tab = MZT_SIDEBAR_ARTISTS;
    ui->selected_facet[0] = '\0';
    ui->selected_album[0] = '\0';
    ui->selected_album_key[0] = '\0';
    ui->explorer_expanded_album[0] = '\0';
    ui->explorer_expanded_album_key[0] = '\0';
    ui->facet_scroll_y = 0.0;
    ui->album_scroll_y = 0.0;
    ui->library_scroll_y = 0.0;
    ui->live_lib_init_requested = false;
    ui->cat_cache_valid = false;
    mzt_ui_persist_workspace_runtime(ui);
}

static void apply_library_album_sort(mzt_ui *ui, const char *sort_key) {
    if (ui == NULL || sort_key == NULL || sort_key[0] == '\0') return;
    cat_copy(ui->layout.albums_sort, sizeof(ui->layout.albums_sort), sort_key);
    ui->album_scroll_y = 0.0;
    ui->live_lib_init_requested = false;
    mzt_ui_persist_workspace_runtime(ui);
}

static bool playlist_item_playable(const mzt_playlist_track *item) {
    return item->track.path[0] && strcmp(item->status, "pending") && strcmp(item->status, "missing") &&
           strcmp(item->status, "multi_match");
}

static const char *resolve_row_target(const mzt_ui *ui, const mzt_ipc_state *st, int row,
                                      const char **conn_id) {
    if (conn_id != NULL) *conn_id = NULL;
    if (ui == NULL || row < 0) return NULL;
    if (ui->view == MZT_VIEW_FILES) {
        if (row >= ui->files_entry_count || !ui->files_entries[row].is_audio || ui->files_restore_pending) return NULL;
        return ui->files_entries[row].full_path;
    }
    /* A rendered slot can belong to the previous playlist until the next frame. */
    bool live_playlist = ui->view == MZT_VIEW_PLAYLISTS && st && st->conn == MZT_CONN_CONNECTED;
    if (live_playlist && !mzt_playlist_rows_current(ui, st)) return NULL;
    for (int slot = 0; !live_playlist && slot < ui->vis_row_count; ++slot) {
        const mzt_visible_row_meta *visible = &ui->vis_rows[slot];
        if (visible->global_index == row && visible->path[0] != '\0') {
            if (conn_id != NULL) *conn_id = visible->ext_connection_id;
            return visible->path;
        }
    }
    bool live = st != NULL && st->conn == MZT_CONN_CONNECTED;
    const mzt_track *track = NULL;
    switch (ui->view) {
    case MZT_VIEW_LIBRARY:
        if (row < ui->catalog.filtered_count) {
            int ci = ui->catalog.filtered_indices[row];
            if (ci >= 0 && ci < ui->catalog.track_count) {
                if (conn_id != NULL && live && st->protocol_version >= 2 && !ui->library_music_explorer &&
                    (size_t)ci < st->lib_track_count) track = &st->lib_tracks[ci];
                else return ui->catalog.tracks[ci].path;
            }
        }
        break;
    case MZT_VIEW_QUEUE:
        if (live) track = mzt_ipc_queue_item_at(st, row);
        else if (row < ui->catalog.track_count) return ui->catalog.tracks[row].path;
        break;
    case MZT_VIEW_PLAYLISTS:
        if (live && ui->selected_is_snapshot) {
            if ((size_t)row < st->snapshot_track_count) track = &st->snapshot_tracks[row];
        } else if (live) {
            if ((size_t)row < st->playlist_track_count) {
                const mzt_playlist_track *item = &st->playlist_tracks[mzt_playlist_source_row(ui, st, row)];
                if (!playlist_item_playable(item)) return NULL;
                track = &item->track;
            }
        } else if (row < ui->catalog.track_count) return ui->catalog.tracks[row].path;
        break;
    case MZT_VIEW_SEARCH:
        if (live && st->protocol_version >= 2) {
            if ((size_t)row < st->search_hit_count) track = &st->search_hits[row].track;
        } else if (live && st->search_count > 0U) {
            if ((size_t)row < st->search_count) track = &st->search_items[row];
        } else if (row < ui->catalog.track_count) return ui->catalog.tracks[row].path;
        break;
    case MZT_VIEW_HISTORY:
        if (live && st->history_loaded) {
            if ((size_t)row < st->history_count) track = &st->history_rows[row].track;
        } else if (row < ui->catalog.track_count) return ui->catalog.tracks[row].path;
        break;
    default:
        break;
    }
    if (track == NULL || track->path[0] == '\0') return NULL;
    if (conn_id != NULL) *conn_id = track->ext_connection_id;
    return track->path;
}

static const char *resolve_row_path(const mzt_ui *ui, const mzt_ipc_state *st, int row) {
    return resolve_row_target(ui, st, row, NULL);
}

static void open_selected_properties(mzt_ui *ui, const mzt_ipc_state *st,
                                     mzt_ipc *ipc, SDL_Window *win) {
    if (ui->view == MZT_VIEW_EXTENSIONS) {
        char path[512] = "";
        int row = mzt_ext_sel_focus(ui);
        if (mzt_catalogue_saved_row(st, (size_t)row)) {
            mzt_ui_set_notice(ui, "Properties are available after confirmation.");
            return;
        }
        if (st != NULL && row >= 0 && (size_t)row < st->ext_item_count) {
            const mzt_ext_item *item = &st->ext_items[row];
            if (item->playable)
                mzt_ext_format_media_uri(st->ext_active_id,
                                         item->delivering_key[0] ? item->delivering_key : item->key,
                                         path, sizeof(path));
        }
        mzt_dialogs_open_track_properties_ex(ui, path, st != NULL ? st->ext_connection_id : NULL, ipc, win);
        return;
    }
    int row = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    if (row < 0) {
        mzt_dialogs_open(ui, MZT_DLG_TRACK_PROPERTIES, ipc, win);
        return;
    }
    const char *conn_id = NULL;
    const char *path = resolve_row_target(ui, st, row, &conn_id);
    mzt_dialogs_open_track_properties_ex(ui, path, conn_id, ipc, win);
}

static size_t collect_selected_paths(const mzt_ui *ui, const mzt_ipc_state *st,
                                     const char *fallback_path, const char ***out_paths) {
    *out_paths = NULL;
    if (ui == NULL) return 0U;
    size_t hist_n = 0U;
    const size_t *hist_sel = NULL;
    if (ui->view == MZT_VIEW_HISTORY && ui->history_view.selection != NULL) {
        hist_sel = ush_selection_indices(ui->history_view.selection, &hist_n);
    }
    size_t cap = hist_n > 0U ? hist_n : (size_t)(ui->selected_row_count > 0 ? ui->selected_row_count : 1);
    const char **arr = (const char **)malloc(cap * sizeof(*arr));
    if (arr == NULL) return 0U;
    size_t n = 0U;
    if (hist_n > 0U && hist_sel != NULL) {
        for (size_t i = 0U; i < hist_n; ++i) {
            const char *p = resolve_row_path(ui, st, (int)hist_sel[i]);
            if (p != NULL && p[0] != '\0') arr[n++] = p;
        }
    } else if (ui->selected_row_count > 0) {
        for (int i = 0; i < ui->selected_row_count; ++i) {
            const char *p = resolve_row_path(ui, st, ui->selected_rows[i]);
            if (p != NULL && p[0] != '\0') arr[n++] = p;
        }
    }
    if (n == 0U && fallback_path != NULL && fallback_path[0] != '\0') {
        arr[n++] = fallback_path;
    }
    if (n == 0U) {
        free((void *)arr);
        return 0U;
    }
    *out_paths = arr;
    return n;
}

static bool queue_start_remove(mzt_ui *ui, mzt_ipc *ipc,
                               const char *fallback_occ, int fallback_row);

static bool remove_selected_queue_rows(mzt_ui *ui, mzt_ipc *ipc,
                                       const char *fallback_occ, int fallback_row) {
    return queue_start_remove(ui, ipc, fallback_occ, fallback_row);
}

static bool sidebar_entry_current(const mzt_pl_sb_entry *entry, const mzt_ipc_state *st) {
    if (!st || entry->index < 0 || !mzt_pl_sb_selectable(entry)) return false;
    if (st->conn == MZT_CONN_DEMO && !st->playlist_count && !st->snapshot_count) return true;
    if (entry->kind == MZT_PL_SB_SNAPSHOT)
        return (size_t)entry->index < st->snapshot_count && entry->key[0] &&
               strcmp(entry->key, st->snapshots[entry->index].key) == 0;
    if ((size_t)entry->index >= st->playlist_count) return false;
    const mzt_playlist_info *pl = &st->playlists[entry->index];
    return (pl->id > 0 || pl->core_id[0]) && pl->id == entry->playlist_id &&
           strcmp(pl->core_id, entry->key) == 0;
}

static void confirm_sidebar_delete(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, SDL_Window *win) {
    if (!ipc || !st || ui->pl_sb_sel_count <= 0) return;
    size_t count = (size_t)ui->pl_sb_sel_count;
    mzt_confirm_playlist *items = calloc(count, sizeof(*items));
    if (!items) return;
    for (size_t i = 0; i < count; ++i) {
        int row = ui->pl_sb_sel_rows[i];
        if (row < 0 || row >= ui->pl_sb_count || !sidebar_entry_current(&ui->pl_sb_entries[row], st)) {
            free(items);
            mzt_ui_set_notice(ui, "Playlist selection changed. Select the entries again.");
            return;
        }
        const mzt_pl_sb_entry *entry = &ui->pl_sb_entries[row];
        items[i].snapshot = entry->kind == MZT_PL_SB_SNAPSHOT;
        items[i].id = entry->playlist_id;
        cat_copy(items[i].key, sizeof(items[i].key), entry->key);
    }
    mzt_dialogs_confirm_playlist_selection(ui, items, count, ipc, win);
}

static const mzt_playlist_info *active_playlist(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (st == NULL || ui->selected_is_snapshot || ui->selected_playlist < 0 ||
        (size_t)ui->selected_playlist >= st->playlist_count) return NULL;
    const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
    if (ui->selected_playlist_core_id[0] && strcmp(ui->selected_playlist_core_id, pl->core_id)) return NULL;
    if (!ui->selected_playlist_core_id[0] && ui->selected_playlist_id && ui->selected_playlist_id != pl->id)
        return NULL;
    return pl;
}

static const mzt_playlist_track *active_playlist_track(const mzt_ui *ui, const mzt_ipc_state *st, int row) {
    const mzt_playlist_info *playlist = active_playlist(ui, st);
    if (playlist == NULL || row < 0 || (size_t)row >= st->playlist_track_count) return NULL;
    if (st->conn == MZT_CONN_CONNECTED) {
        const bool same = playlist->core_id[0] ? strcmp(playlist->core_id, st->loaded_playlist_core_id) == 0
                                             : playlist->id == st->loaded_playlist_id;
        if (!same) return NULL;
    }
    int source = mzt_playlist_source_row(ui, st, row);
    return source >= 0 && (size_t)source < st->playlist_track_count ? &st->playlist_tracks[source] : NULL;
}

/* A menu stays open while the playlist changes. Find the entry it was opened
 * on, or -1 once that entry is gone. */
static int playlist_menu_row(const mzt_ui *ui, const mzt_ipc_state *st, int row,
                             int64_t item_id, const char *occ, const char *path) {
    const bool identified = item_id != 0 || occ[0] != '\0';
    const int count = identified && st != NULL ? (int)st->playlist_track_count : 0;
    for (int i = -1; i < count; ++i) {
        const int candidate = i < 0 ? row : i;
        const mzt_playlist_track *item = active_playlist_track(ui, st, candidate);
        if (item == NULL || (item_id != 0 && item->item_id != item_id) ||
            strcmp(item->occurrence_id, occ) != 0 ||
            (!identified && strcmp(item->track.path, path) != 0)) continue;
        return candidate;
    }
    return -1;
}

static bool remove_selected_playlist_rows(mzt_ui *ui, mzt_ipc *ipc, int fallback_row) {
    if (ui == NULL || ipc == NULL || ui->selected_is_snapshot) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!mzt_playlist_edits_allowed(ui, st)) return false;
    if (st == NULL || ui->selected_playlist < 0 || (size_t)ui->selected_playlist >= st->playlist_count) {
        return false;
    }
    const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
    int cnt = ui->selected_row_count > 0 ? ui->selected_row_count : (fallback_row >= 0 ? 1 : 0);
    if (cnt <= 0) return false;

    int64_t *iids = (int64_t *)calloc((size_t)cnt, sizeof(*iids));
    const char **occs = (const char **)calloc((size_t)cnt, sizeof(*occs));
    if (iids == NULL || occs == NULL) {
        free(iids);
        free((void *)occs);
        return false;
    }
    size_t n = 0U;
    for (int i = 0; i < cnt; ++i) {
        int r = (ui->selected_row_count > 0) ? ui->selected_rows[i] : fallback_row;
        r = mzt_playlist_source_row(ui, st, r);
        if (r < 0 || (size_t)r >= st->playlist_track_count) break;
        iids[n] = st->playlist_tracks[r].item_id;
        occs[n] = st->playlist_tracks[r].occurrence_id;
        n++;
    }
    bool ok = (n == (size_t)cnt) && mzt_ipc_playlist_remove_items(ipc, pl->id, pl->core_id, iids, occs, n);
    free(iids);
    free((void *)occs);
    if (ok) {
        mzt_sel_clear(ui);
        mzt_ui_set_notice(ui, n > 1U ? "Removed selected tracks from playlist" : "Removed track from playlist");
    }
    return ok;
}

/* A step swaps each selected row with its neighbour, in traversal order.
 * A drop moves one stable block into a gap in the original order. */
static bool commit_playlist_move(mzt_ui *ui, mzt_ipc *ipc, int source, int gap, int step) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const mzt_playlist_info *pl = active_playlist(ui, st);
    if (!pl || !mzt_playlist_edits_allowed(ui, st) || ui->view != MZT_VIEW_PLAYLISTS ||
        !ui->playlist_items_focused || !st->playlist_basis[0]) return false;
    if (ui->playlist_sort != MZT_PL_SAVED) {
        mzt_ui_set_notice(ui, "Switch to playlist order before moving tracks.");
        return false;
    }
    const int n = (int)st->playlist_track_count;
    if (n < 2 || source < 0 || source >= n || gap < 0 || gap > n) return false;
    int *order = calloc((size_t)n, sizeof(*order));
    bool *moving = calloc((size_t)n, sizeof(*moving));
    bool sent = false;
    if (!order || !moving) goto done;
    const int count = ui->selected_row_count ? ui->selected_row_count : 1;
    for (int i = 0; i < count; ++i) {
        const int row = ui->selected_row_count ? ui->selected_rows[i] : source;
        if (row < 0 || row >= n || moving[row]) goto done;
        moving[row] = true;
    }
    if (step) {
        if (moving[step < 0 ? 0 : n - 1]) goto done;
        for (int i = 0; i < n; ++i) order[i] = i;
        for (int i = step < 0 ? 1 : n - 2; i >= 0 && i < n; i -= step) {
            if (!moving[i]) continue;
            order[i] = order[i + step];
            order[i + step] = i;
        }
    } else {
        int w = 0;
        for (int i = 0; i < gap; ++i) if (!moving[i]) order[w++] = i;
        for (int i = 0; i < n; ++i) if (moving[i]) order[w++] = i;
        for (int i = gap; i < n; ++i) if (!moving[i]) order[w++] = i;
    }
    for (int i = 0; i < n; ++i) {
        if (order[i] == i) continue;
        sent = mzt_ipc_playlist_reorder_items(ipc, pl, order, (size_t)n);
        if (!sent) mzt_ui_set_notice(ui, "Cannot move tracks. Refresh the playlist.");
        break;
    }
done:
    free(order);
    free(moving);
    return sent;
}

static bool commit_playlist_row_reorder(mzt_ui *ui, mzt_ipc *ipc, int src_row, int dst_row) {
    if (ui == NULL || ipc == NULL || ui->selected_is_snapshot) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!mzt_playlist_edits_allowed(ui, st)) return false;
    if (ui->playlist_drag_serial != st->playlist_tracks_serial || !mzt_sel_contains(ui, src_row)) return false;
    return commit_playlist_move(ui, ipc, src_row, dst_row, 0);
}

/* Keep one whole row in common between pages, even when the bottom row is clipped. */
static int page_step(double height, double pitch) {
    int rows = pitch > 0.0 ? (int)(height / pitch) : 0;
    return rows > 1 ? rows - 1 : 1;
}

static int table_page_step(const mzt_ui *ui) {
    return page_step(ui->last_list_viewport_h, mzt_ui_current_row_height(ui));
}

static void table_ensure_row_visible(mzt_ui *ui, mzt_ipc *ipc, int row) {
    if (ui == NULL || row < 0) return;
    int rh = (ui->view == MZT_VIEW_SEARCH) ? mzt_ui_current_search_card_height(ui) : mzt_ui_current_row_height(ui);
    if (rh < 16) rh = 16;
    double *scroll_ref = mzt_table_scroll_ref(ui);
    double vp_h = fmax(1.0, ui->last_list_viewport_h);
    int vis_row = row;
    if (ui->view == MZT_VIEW_QUEUE) {
        int sep = (!ui->queue_sep_hidden && ui->queue_sep_index > 0 && ui->queue_sep_index < ui->last_table_total_rows)
            ? ui->queue_sep_index : -1;
        vis_row = mzt_queue_track_to_visual(sep, row);
    }
    double top = (double)vis_row * (double)rh;
    double bot = top + (double)rh;
    if (top < *scroll_ref) {
        *scroll_ref = top;
    } else if (bot > *scroll_ref + vp_h) {
        *scroll_ref = bot - vp_h;
    }
    if (*scroll_ref < 0.0) *scroll_ref = 0.0;
    if (*scroll_ref > ui->last_list_max_scroll) *scroll_ref = ui->last_list_max_scroll;
    mzt_smooth_cancel(&ui->list_smooth);
    if (ui->view == MZT_VIEW_QUEUE && ipc != NULL) {
        maybe_fetch_queue_slice(ui, ipc);
    }
}

static bool files_live(const mzt_ipc_state *st) {
    return st != NULL && st->conn == MZT_CONN_CONNECTED && st->protocol_version >= 2;
}

/* The service reads every absolute folder the same way, whether or not a
 * library root contains it. The demo keeps its virtual library apart. */
static bool files_target_freeroam(const mzt_ui *ui, const mzt_ipc_state *st, const char *path) {
    return (files_live(st) && path != NULL && path[0] == '/') || ui->files_freeroam;
}

static void files_state_save(mzt_ui *ui) {
    if (!ui->files_state_loaded) return;
    const mzt_files_explorer *x = &ui->files_x;
    const mzt_files_folders folders = {
        .pinned = x->places.pinned, .pinned_count = x->places.pinned_count,
        .recent = x->places.recent, .recent_count = x->places.recent_count,
        .expanded = x->expanded, .expanded_count = x->expanded_count,
    };
    if (!mzt_files_folders_save(&ui->paths, &folders))
        mzt_ui_set_notice(ui, "Could not save the explorer folders");
}

void mzt_files_state_load(mzt_ui *ui) {
    if (ui->files_state_loaded) return;
    ui->files_state_loaded = true;
    mzt_files_folders folders = {0};
    if (!mzt_files_folders_load(&ui->paths, &folders)) return;
    mzt_files_explorer *x = &ui->files_x;
    if (x->places.pinned == NULL) {
        x->places.pinned = folders.pinned;
        x->places.pinned_count = folders.pinned_count;
        folders.pinned = NULL;
        folders.pinned_count = 0;
    }
    if (x->places.recent == NULL) {
        x->places.recent = folders.recent;
        x->places.recent_count = folders.recent_count;
        folders.recent = NULL;
        folders.recent_count = 0;
    }
    for (int i = 0; i < folders.expanded_count; ++i) mzt_files_tree_set_expanded(ui, folders.expanded[i], true);
    mzt_files_folders_free(&folders);
}

static int files_folder_index(char *const *list, int count, const char *path) {
    for (int i = 0; i < count; ++i) {
        if (strcmp(list[i], path) == 0) return i;
    }
    return -1;
}

/* Puts a path at the front of a list, moving it when it is already there. */
static bool files_folder_front(char ***list, int *count, int max, const char *path) {
    int at = files_folder_index(*list, *count, path);
    if (at == 0) return false;
    char *item = NULL;
    if (at > 0) {
        item = (*list)[at];
    } else {
        item = strdup(path);
        if (item == NULL) return false;
        if (*count >= max) {
            at = *count - 1;
            free((*list)[at]);
        } else {
            char **grown = realloc(*list, (size_t)(*count + 1) * sizeof(*grown));
            if (grown == NULL) {
                free(item);
                return false;
            }
            *list = grown;
            at = (*count)++;
        }
    }
    memmove(&(*list)[1], &(*list)[0], (size_t)at * sizeof(**list));
    (*list)[0] = item;
    return true;
}

static void files_note_recent(mzt_ui *ui, const char *path) {
    if (path[0] != '/') return;
    mzt_files_state_load(ui);
    mzt_files_places *places = &ui->files_x.places;
    if (files_folder_front(&places->recent, &places->recent_count, MZT_FILES_RECENT_MAX, path)) files_state_save(ui);
}

static bool files_is_pinned(mzt_ui *ui, const char *path) {
    mzt_files_state_load(ui);
    return files_folder_index(ui->files_x.places.pinned, ui->files_x.places.pinned_count, path) >= 0;
}

static void files_set_pinned(mzt_ui *ui, const char *path, bool pinned) {
    if (path == NULL || path[0] != '/' || files_is_pinned(ui, path) == pinned) return;
    mzt_files_places *places = &ui->files_x.places;
    if (pinned) {
        if (places->pinned_count >= MZT_FILES_PINNED_MAX) {
            mzt_ui_set_notice(ui, "Unpin a folder before pinning another");
            return;
        }
        if (!files_folder_front(&places->pinned, &places->pinned_count, MZT_FILES_PINNED_MAX, path)) return;
    } else {
        int at = files_folder_index(places->pinned, places->pinned_count, path);
        free(places->pinned[at]);
        --places->pinned_count;
        memmove(&places->pinned[at], &places->pinned[at + 1],
                (size_t)(places->pinned_count - at) * sizeof(*places->pinned));
    }
    mzt_ui_set_notice(ui, pinned ? "Folder pinned" : "Folder unpinned");
    files_state_save(ui);
}

static mzt_files_visit files_current_visit(const mzt_ui *ui) {
    mzt_files_visit visit = {.scroll_y = ui->files_scroll_y, .freeroam = ui->files_freeroam,
                             .outside = mzt_files_outside_library(ui)};
    cat_copy(visit.directory, sizeof(visit.directory), ui->files_current_path);
    int row = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    visit.layout = ui->layout.files_layout;
    visit.row = row;
    visit.count = ui->files_entry_count;
    memcpy(visit.panes, ui->files_x.scroll, sizeof(visit.panes));
    if (ui->files_restore_pending) {
        cat_copy(visit.selection, sizeof(visit.selection), ui->files_restore_selection);
    } else if (row >= 0 && row < ui->files_entry_count &&
               strcmp(ui->files_loaded_dir, visit.directory) == 0 &&
               ui->files_loaded_freeroam == visit.freeroam) {
        cat_copy(visit.selection, sizeof(visit.selection), ui->files_entries[row].full_path);
    }
    return visit;
}

/* History and the last visit to each directory have independent lifetimes. */
static mzt_files_visit files_copy_visit(const mzt_files_visit *source) {
    mzt_files_visit copy = *source;
    if (copy.marked_count) {
        size_t bytes = copy.marked_count * sizeof(*copy.marked);
        copy.marked = malloc(bytes);
        if (copy.marked) {
            memcpy(copy.marked, source->marked, bytes);
        } else {
            copy.marked_count = 0;
            copy.marks_known = false;
        }
    } else {
        copy.marked = NULL;
    }
    return copy;
}

static void files_save_visit(mzt_ui *ui, mzt_files_visit *stored) {
    if (ui->files_restore_pending) return;
    mzt_files_visit visit = files_current_visit(ui);
    /* A selected row without marks is the focused row itself. */
    visit.marks_known = ui->selected_row_count == 0 && ui->selected_row < 0;
    if (ui->selected_row_count > 1 || (ui->selected_row_count == 1 &&
        (ui->selected_rows[0] != visit.row || ui->selection_anchor_row != visit.row))) {
        const int anchor = ui->selection_anchor_row;
        if (anchor >= 0 && anchor < ui->files_entry_count) {
            cat_copy(visit.anchor, sizeof(visit.anchor), ui->files_entries[anchor].full_path);
        }
        visit.marked = calloc((size_t)ui->selected_row_count, sizeof(*visit.marked));
        if (visit.marked != NULL) {
            visit.marks_known = true;
            for (int i = 0; i < ui->selected_row_count; ++i) {
                int row = ui->selected_rows[i];
                if (row < 0 || row >= ui->files_entry_count) continue;
                cat_copy(visit.marked[visit.marked_count++], PATH_MAX, ui->files_entries[row].full_path);
            }
        }
    }
    free(stored->marked);
    *stored = visit;
    if (stored != &ui->files_refresh) {
        mzt_files_visit *last = mzt_files_dir_memory(ui, visit.directory, true);
        if (last) {
            free(last->marked);
            *last = files_copy_visit(&visit);
        }
    }
}

void mzt_files_preserve_selection(mzt_ui *ui) {
    if (ui->files_restore_pending || !ui->files_entry_count || ui->view != MZT_VIEW_FILES) return;
    files_save_visit(ui, &ui->files_refresh);
    cat_copy(ui->files_restore_selection, sizeof(ui->files_restore_selection), ui->files_refresh.selection);
    ui->files_restore_from_history = false;
    ui->files_restore_pending = true;
    mzt_sel_clear(ui);
}

static void files_apply_visit(mzt_ui *ui, const mzt_ipc_state *st, const mzt_files_visit *visit) {
    free(ui->files_refresh.marked);
    ui->files_refresh = (mzt_files_visit){0};
    bool switched_mode = ui->files_freeroam != visit->freeroam;
    const bool was_outside = mzt_files_outside_library(ui);
    if (switched_mode) {
        char *old_path = ui->files_freeroam ? ui->files_freeroam_path : ui->files_lib_path;
        cat_copy(old_path, PATH_MAX, ui->files_current_path);
    } else if (files_live(st) && ui->files_current_path[0] == '/') {
        char *left = was_outside ? ui->files_freeroam_path : ui->files_lib_path;
        cat_copy(left, PATH_MAX, ui->files_current_path);
    }
    cat_copy(ui->files_current_path, sizeof(ui->files_current_path), visit->directory);
    cat_copy(ui->files_restore_selection, sizeof(ui->files_restore_selection), visit->selection);
    ui->files_freeroam = visit->freeroam;
    ui->files_outside = visit->outside;
    if (switched_mode || mzt_files_outside_library(ui) != was_outside) mzt_ui_persist_workspace_runtime(ui);
    ui->files_restore_pending = true;
    ui->files_restore_from_history = true;
    ui->files_rendered_revision = 0U;
    ui->live_files_list_requested = false;
    ui->files_scroll_y = visit->scroll_y;
    ui->files_x.filter[0] = '\0';
    const bool same_layout = visit->count && visit->layout == ui->layout.files_layout;
    if (same_layout) {
        memcpy(ui->files_x.scroll, visit->panes, sizeof(visit->panes));
    } else {
        ui->files_x.scroll[MZT_FILES_SCROLL_TILES] = 0.0;
    }
    ui->files_x.reset_column = !same_layout;
    ui->files_x.reveal_tree = !same_layout;
    ui->files_x.reveal_columns = !same_layout;
    ui->files_x.reveal_focus = false;
    mzt_smooth_cancel(&ui->list_smooth);
    mzt_sel_clear(ui);
    if (st == NULL || st->conn != MZT_CONN_CONNECTED || st->protocol_version < 2) {
        mzt_refresh_files_entries_live(ui, st);
        mzt_files_restore_selection(ui);
    } else {
        ui->files_entry_count = 0;
    }
}

static void files_visit_side(mzt_ui *ui, const mzt_ipc_state *st, const char *directory, bool freeroam,
                             bool outside, const char *selection, bool browse) {
    ui->files_browse_pending = browse;
    ui->files_browse_ms = mzt_now_ms();
    mzt_files_visit current = files_current_visit(ui);
    mzt_files_visit next = {.freeroam = freeroam, .outside = outside};
    cat_copy(next.directory, sizeof(next.directory), directory);
    cat_copy(next.selection, sizeof(next.selection), selection);
    if (current.freeroam == next.freeroam && strcmp(current.directory, next.directory) == 0) {
        /* The filter may hide the file to locate. The next frame reads the rows whole again. */
        const bool whole = ui->files_x.filter[0] == '\0' && ui->files_filter_applied[0] == '\0';
        if (browse) ui->files_x.filter[0] = '\0';
        if (next.selection[0] != '\0') {
            free(ui->files_refresh.marked);
            ui->files_refresh = (mzt_files_visit){0};
            cat_copy(ui->files_restore_selection, sizeof(ui->files_restore_selection), next.selection);
            ui->files_restore_pending = true;
            ui->files_restore_from_history = false;
            if (browse) mzt_sel_clear(ui);
            if ((whole || !browse) && ui->files_entry_count && ui->files_loaded_freeroam == freeroam &&
                !strcmp(ui->files_loaded_dir, next.directory))
                mzt_files_restore_selection(ui);
        }
        return;
    }
    size_t cursor = ui->files_history_count == 0U ? 0U : ui->files_history_cursor;
    if (cursor + 2U > ui->files_history_cap) {
        size_t cap = ui->files_history_cap == 0U ? 8U : ui->files_history_cap * 2U;
        mzt_files_visit *visits = realloc(ui->files_history, cap * sizeof(*visits));
        if (visits == NULL) return;
        ui->files_history = visits;
        ui->files_history_cap = cap;
    }
    if (ui->files_history_count == 0U) ui->files_history[cursor] = current;
    files_save_visit(ui, &ui->files_history[cursor]);
    for (size_t i = cursor + 1U; i < ui->files_history_count; ++i) free(ui->files_history[i].marked);
    const mzt_files_visit *last = selection ? NULL : mzt_files_dir_memory(ui, next.directory, false);
    if (last) {
        next = files_copy_visit(last);
        next.freeroam = freeroam;
        next.outside = outside;
    }
    ui->files_history[cursor + 1U] = next;
    ui->files_history_cursor = cursor + 1U;
    ui->files_history_count = cursor + 2U;
    files_apply_visit(ui, st, &next);
    files_note_recent(ui, next.directory);
}

static void files_visit_target(mzt_ui *ui, const mzt_ipc_state *st, const char *directory,
                               bool freeroam, const char *selection, bool browse) {
    const bool outside = files_live(st) && st->files_roots_loaded && directory[0] == '/'
        ? !mzt_files_in_library(st, directory) : mzt_files_outside_library(ui);
    files_visit_side(ui, st, directory, freeroam, outside, selection, browse);
}

static void files_visit_directory(mzt_ui *ui, const mzt_ipc_state *st, const char *directory,
                                  bool freeroam, const char *selection) {
    files_visit_target(ui, st, directory, freeroam, selection, false);
}

static void files_navigate_to(mzt_ui *ui, const mzt_ipc_state *st, const char *target) {
    char target_dir[PATH_MAX];
    cat_copy(target_dir, sizeof(target_dir), target);
    mzt_files_path_clean(target_dir);
    files_visit_directory(ui, st, target_dir, files_target_freeroam(ui, st, target_dir), NULL);
}

/* Opens the last folder inside the library, or the last one outside it. */
static void files_open_side(mzt_ui *ui, const mzt_ipc_state *st, bool library) {
    char dir[PATH_MAX];
    cat_copy(dir, sizeof(dir), library ? ui->files_lib_path : ui->files_freeroam_path);
    bool freeroam = !library;
    if (files_live(st)) {
        /* Without the roots, the folder remembered for this side cannot be checked. */
        if (dir[0] != '/' || (st->files_roots_loaded && mzt_files_in_library(st, dir) != library)) {
            cat_copy(dir, sizeof(dir), !library ? st->files_home_dir : st->files_root_count > 0U ? st->files_roots[0] : "");
        }
        if (dir[0] != '/') {
            mzt_ui_set_notice(ui, library ? "No library folder is set up" : "No other folder to open");
            return;
        }
        freeroam = true;
    }
    files_visit_side(ui, st, dir, freeroam, !library, NULL, false);
}

static void files_toggle_side(mzt_ui *ui, const mzt_ipc_state *st) {
    files_open_side(ui, st, files_live(st) ? mzt_files_outside_library(ui) : ui->files_freeroam);
}

static void files_navigate_history(mzt_ui *ui, const mzt_ipc_state *st, bool forward) {
    size_t cursor = ui->files_history_cursor;
    if (ui->files_history_count == 0U ||
        (forward ? cursor + 1U >= ui->files_history_count : cursor == 0U)) return;
    files_save_visit(ui, &ui->files_history[cursor]);
    ui->files_history_cursor = forward ? cursor + 1U : cursor - 1U;
    ui->files_browse_pending = false;
    files_apply_visit(ui, st, &ui->files_history[ui->files_history_cursor]);
}

static void files_navigate_up(mzt_ui *ui, const mzt_ipc_state *st) {
    const char *current = ui->files_current_path;
    if (current[0] == '\0' || strcmp(current, "/") == 0 || strcmp(current, "Library") == 0) return;
    char parent[PATH_MAX];
    cat_copy(parent, sizeof(parent), current);
    char *slash = strrchr(parent, '/');
    if (slash == NULL) parent[0] = '\0';
    else if (slash == parent && (ui->files_freeroam || (st != NULL && st->files_root_count > 0U))) parent[1] = '\0';
    else *slash = '\0';
    if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->files_loaded &&
        strcmp(st->files_directory, current) == 0 && st->files_parent_directory[0] == '/') {
        cat_copy(parent, sizeof(parent), st->files_parent_directory);
    }
    files_visit_directory(ui, st, parent, files_target_freeroam(ui, st, parent),
                          mzt_files_dir_memory(ui, parent, false) ? NULL : current);
}

static int files_row_of(const mzt_ui *ui, const char *path) {
    if (path == NULL) return -1;
    for (int i = 0; i < ui->files_entry_count; ++i) {
        if (strcmp(ui->files_entries[i].full_path, path) == 0) return i;
    }
    return -1;
}

static bool files_shows_unsupported(const mzt_ui *ui) {
    return ui->files_freeroam && ui->files_show_unsupported;
}

/* Plays or queues every audio file directly inside a folder, in the Files sort
 * order. The rows on show may be filtered or a first page, so they serve only the demo. */
static void files_folder_action(mzt_ui *ui, mzt_ipc *ipc, const char *path, mzt_files_hit_kind kind) {
    if (ipc == NULL || path == NULL || path[0] == '\0') return;
    const mzt_file_entry *entries = NULL;
    size_t count = 0U;
    if (!files_live(mzt_ipc_get_state(ipc))) {
        if (strcmp(path, ui->files_current_path) != 0) {
            mzt_ui_set_notice(ui, "Open the folder to play it");
            return;
        }
        entries = ui->files_entries;
        count = (size_t)ui->files_entry_count;
    } else {
        const mzt_files_listing *listing = mzt_ipc_files_cached(ipc, path, files_shows_unsupported(ui));
        if (listing == NULL || !listing->complete) {
            mzt_ipc_files_want(ipc, path, files_shows_unsupported(ui), true, mzt_now_ms());
            mzt_ui_set_notice(ui, "Reading the folder. Try again in a moment.");
            return;
        }
        entries = listing->entries;
        count = listing->count;
    }
    int *order = mzt_files_sort_order(ui, entries, (int)count);
    const char **paths = count > 0U ? (const char **)malloc(count * sizeof(*paths)) : NULL;
    if (count > 0U && (order == NULL || paths == NULL)) {
        free(order);
        free((void *)paths);
        mzt_ui_set_notice(ui, "Not enough memory to queue this folder");
        return;
    }
    size_t n = 0U;
    for (size_t i = 0U; i < count; ++i) {
        const mzt_file_entry *entry = &entries[order[i]];
        if (entry->is_audio && !entry->unavailable) paths[n++] = entry->full_path;
    }
    free(order);
    if (n == 0U) {
        mzt_ui_set_notice(ui, "No tracks directly inside this folder");
    } else {
        bool sent = kind == MZT_FILES_HIT_PLAY ? mzt_ipc_queue_search_paths(ipc, paths, n, true)
                  : kind == MZT_FILES_HIT_PLAY_NEXT ? mzt_ipc_queue_play_next_paths(ipc, paths, n)
                  : mzt_ipc_queue_append_paths(ipc, paths, n);
        mzt_ui_set_notice(ui, !sent ? "Could not send the folder to the queue"
                              : kind == MZT_FILES_HIT_PLAY ? "Playing the folder"
                              : kind == MZT_FILES_HIT_PLAY_NEXT ? "Queued to play next" : "Added to queue");
    }
    free((void *)paths);
}

static bool library_lists_group(const mzt_ui *ui, const char *label) {
    for (int i = 0; i < ui->catalog.facet_count; ++i) {
        if (strcmp(ui->catalog.facets[i].label, label) == 0) return true;
    }
    return false;
}

/* A filter left in a panel would hide the target. */
static void clear_library_filters(mzt_ui *ui) {
    (void)p6_text_input_set_text(&ui->filter_artists_input, "");
    (void)p6_text_input_set_text(&ui->filter_albums_input, "");
    (void)p6_text_input_set_text(&ui->filter_tracks_input, "");
}

static const char *playing_album_artist(const mzt_ipc_state *st) {
    const mzt_track *track = st != NULL ? mzt_ipc_queue_item_at(st, st->current_index) : NULL;
    return track != NULL && strcmp(track->occurrence_id, st->current_occurrence_id) == 0 ? track->album_artist : "";
}

static void navigate_to_artist(mzt_ui *ui, const char *artist) {
    if (ui == NULL || artist == NULL || artist[0] == '\0') return;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    /* Genres and years have no artists, and album artists lack those of a
     * compilation. Every artist of a song is a track artist. */
    const char *mode = mzt_effective_group_mode(ui);
    if (strcmp(mode, "track_artist") != 0 &&
        (strcmp(mode, "album_artist") != 0 || !library_lists_group(ui, artist))) {
        apply_library_group_mode(ui, "track_artist");
    }
    clear_library_filters(ui);
    cat_copy(ui->selected_facet, sizeof(ui->selected_facet), artist);
    ui->selected_album[0] = '\0';
    ui->selected_album_key[0] = '\0';
    ui->explorer_expanded_album[0] = '\0';
    ui->explorer_expanded_album_key[0] = '\0';
    ui->library_scroll_y = 0.0;
    ui->album_scroll_y = 0.0;
    ui->lib_focus_panel = MZT_LP_ARTISTS;
    ui->cat_cache_valid = false;
    mzt_sel_clear(ui);
}

/* The key names the album whatever the first panel shows. Without one, the
 * artist of the active grouping tells albums with the same title apart. The
 * panel may be filtered, so an artist that it does not list still counts. */
static void navigate_to_album(mzt_ui *ui, const char *artist, const char *album_artist, const char *album,
                              const char *key) {
    if (ui == NULL || album == NULL || album[0] == '\0') return;
    mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
    const char *mode = mzt_effective_group_mode(ui);
    const char *group = "";
    if (key[0] == '\0' && artist != NULL) {
        if (strcmp(mode, "track_artist") == 0) group = artist;
        else if (strcmp(mode, "album_artist") == 0) group = album_artist[0] != '\0' ? album_artist : artist;
        else if (strcmp(mode, "album_artist_combined") == 0 && library_lists_group(ui, artist)) group = artist;
    }
    clear_library_filters(ui);
    cat_copy(ui->selected_facet, sizeof(ui->selected_facet), group);
    cat_copy(ui->selected_album, sizeof(ui->selected_album), album);
    cat_copy(ui->selected_album_key, sizeof(ui->selected_album_key), key);
    cat_copy(ui->explorer_expanded_album, sizeof(ui->explorer_expanded_album), album);
    cat_copy(ui->explorer_expanded_album_key, sizeof(ui->explorer_expanded_album_key), key);
    ui->library_scroll_y = 0.0;
    ui->lib_focus_panel = MZT_LP_ALBUMS;
    ui->cat_cache_valid = false;
    mzt_sel_clear(ui);
}

/* A full row buffer can be a truncated prefix of another file name. */
static bool local_file_identity(const char *path, char *identity, size_t cap) {
    struct stat sb;
    if (path == NULL || path[0] != '/' || strlen(path) >= sizeof(((mzt_track *)0)->path) - 1U ||
        strstr(path, "//") || strstr(path, "/../") || strstr(path, "/./") ||
        lstat(path, &sb) != 0 || !S_ISREG(sb.st_mode)) return false;
    if (identity != NULL)
        snprintf(identity, cap, "%ju:%ju:%jd:%ld", (uintmax_t)sb.st_dev, (uintmax_t)sb.st_ino,
                 (intmax_t)sb.st_ctim.tv_sec, sb.st_ctim.tv_nsec);
    return true;
}

/* The bus itself says at once whether a file manager is running. The file
 * manager can take its time, so its reply is not awaited. */
static bool show_in_file_manager(const char *path) {
#if MUZAITEN_HAVE_SDBUS
    static const char hex[] = "0123456789ABCDEF";
    char uri[sizeof("file://") + 3U * sizeof(((mzt_track *)0)->path)] = "file://";
    size_t n = strlen(uri);
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || strchr("/-._~", *p)) {
            uri[n++] = (char)*p;
        } else {
            uri[n++] = '%';
            uri[n++] = hex[*p >> 4];
            uri[n++] = hex[*p & 15];
        }
    }
    uri[n] = '\0';
    sd_bus *bus = NULL;
    sd_bus_message *msg = NULL;
    sd_bus_message *owner = NULL;
    const char *service = "org.freedesktop.FileManager1";
    bool ok = sd_bus_open_user(&bus) >= 0 &&
        sd_bus_set_method_call_timeout(bus, 350000) >= 0 &&
        sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                           "GetNameOwner", NULL, &owner, "s", service) >= 0 &&
        sd_bus_message_new_method_call(bus, &msg, service, "/org/freedesktop/FileManager1",
                                       service, "ShowItems") >= 0 &&
        sd_bus_message_set_auto_start(msg, 0) >= 0 &&
        sd_bus_message_set_expect_reply(msg, 0) >= 0 &&
        sd_bus_message_append(msg, "ass", 1, uri, "") >= 0 &&
        sd_bus_send(bus, msg, NULL) >= 0;
    sd_bus_message_unref(owner);
    sd_bus_message_unref(msg);
    sd_bus_flush_close_unref(bus);
    return ok;
#else
    (void)path;
    return false;
#endif
}

static bool local_track(const mzt_track *tr) {
    return tr && !tr->missing && !tr->ext_id[0] && !tr->ext_connection_id[0];
}

static const char *queue_file(const mzt_ipc_state *st, int row, const char *occ) {
    const mzt_track *tr = mzt_ipc_queue_item_at(st, row);
    if (!local_track(tr) || tr->index != row || !tr->occurrence_id[0] ||
        (occ && strcmp(occ, tr->occurrence_id)) ||
        (st->conn != MZT_CONN_DEMO && (st->conn != MZT_CONN_CONNECTED ||
                                       st->queue_revision != st->queue_slice_revision))) return NULL;
    return tr->path;
}

static const char *focused_queue_file(const mzt_ui *ui, const mzt_ipc_state *st, int row, bool sidebar) {
    const mzt_visible_row_meta *rows = sidebar ? ui->vis_rs_rows : ui->vis_rows;
    int count = sidebar ? ui->vis_rs_row_count : ui->vis_row_count;
    for (int i = 0; i < count; ++i) {
        if (rows[i].global_index != row) continue;
        const char *file = queue_file(st, row, rows[i].occurrence_id);
        return file && !rows[i].ext_id[0] && !rows[i].ext_connection_id[0] &&
               !strcmp(file, rows[i].path) ? file : NULL;
    }
    return queue_file(st, row, NULL);
}

static const char *track_file(const mzt_ui *ui, const mzt_ipc_state *st, int row, int catalog,
                              const char *path) {
    if (!st || st->conn == MZT_CONN_DEMO) return path;
    if (st->conn != MZT_CONN_CONNECTED) return NULL;
    const mzt_track *tr = NULL;
    if (ui->view == MZT_VIEW_LIBRARY) {
        if (st->protocol_version < 2) return path;
        if ((size_t)catalog < st->lib_track_count) tr = &st->lib_tracks[catalog];
    } else if (ui->view == MZT_VIEW_PLAYLISTS && mzt_playlist_rows_current(ui, st)) {
        if (ui->selected_is_snapshot) {
            if ((size_t)row < st->snapshot_track_count) tr = &st->snapshot_tracks[row];
        } else {
            const int source = mzt_playlist_source_row(ui, st, row);
            if ((size_t)source < st->playlist_track_count && playlist_item_playable(&st->playlist_tracks[source]))
                tr = &st->playlist_tracks[source].track;
        }
    } else if (ui->view == MZT_VIEW_SEARCH && !st->search_pending) {
        if (st->protocol_version >= 2) {
            if ((size_t)row < st->search_hit_count) tr = &st->search_hits[row].track;
        } else if ((size_t)row < st->search_count) tr = &st->search_items[row];
    } else if (ui->view == MZT_VIEW_HISTORY && (size_t)row < st->history_count) {
        tr = &st->history_rows[row].track;
    }
    return local_track(tr) && !strcmp(tr->path, path) ? path : NULL;
}

static const char *player_file(const mzt_ipc_state *st) {
    if (!mzt_ipc_has_active_track(st) || st->current_ext_id[0] || st->current_ext_connection_id[0])
        return NULL;
    return st->current_path;
}

static const char *files_row_path(const mzt_ui *ui, const mzt_ipc_state *st, int row) {
    if (ui->view != MZT_VIEW_FILES || ui->files_restore_pending ||
        row < 0 || row >= ui->files_entry_count || ui->files_entries[row].is_dir ||
        ui->files_loaded_freeroam != ui->files_freeroam ||
        strcmp(ui->files_loaded_dir, ui->files_current_path)) return NULL;
    const char *path = ui->files_entries[row].full_path;
    if (st && st->conn == MZT_CONN_CONNECTED && st->protocol_version >= 2) {
        if (!st->files_loaded || strcmp(st->files_mode, ui->files_freeroam ? "system" : "library") ||
            strcmp(st->files_directory, ui->files_current_path)) return NULL;
        if (st->files_revision != ui->files_rendered_revision || ui->files_entries[row].unavailable) return NULL;
    }
    return path;
}

static void add_file_action(mzt_ui *ui, mzt_ctx_action action, const char *path, int catalog) {
    char identity[128];
    if (!local_file_identity(path, identity, sizeof(identity)) ||
        strcmp(path, ui->ctx_menu.target_path)) return;
    const char *label = action == CTX_FILES_SHOW ? "Show in File Manager" : "Browse in Muzaiten Files";
    mzt_ctx_menu_add_item(ui, label, NULL, action, catalog, identity);
}

static void open_containing_dir(mzt_ui *ui, const mzt_ipc_state *st, const char *file_path) {
    if (!local_file_identity(file_path, NULL, 0)) {
        mzt_ui_set_notice(ui, "Local file unavailable");
        return;
    }
    char dir[PATH_MAX];
    cat_copy(dir, sizeof(dir), file_path);
    char *sl = strrchr(dir, '/');
    if (sl != NULL) {
        if (sl == dir) dir[1] = '\0';
        else *sl = '\0';
    }
    mzt_ui_set_view(ui, MZT_VIEW_FILES);
    files_visit_target(ui, st, dir, true, file_path, true);
}

static void open_add_to_playlist_for_paths_ex(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                              const char *const *paths, size_t n,
                                              const char *fallback_conn, SDL_Window *win) {
    if (ui == NULL || paths == NULL || n == 0U) return;
    for (size_t i = 0U; i < n; ++i) {
        if (paths[i] == NULL || strlen(paths[i]) < sizeof(((mzt_playlist_add_item *)0)->path)) continue;
        mzt_ui_set_notice(ui, "A selected file's path is too long to add to a playlist");
        return;
    }
    mzt_playlist_add_item *items = (mzt_playlist_add_item *)calloc(n, sizeof(*items));
    if (items != NULL) {
        size_t out_n = 0U;
        for (size_t i = 0U; i < n; ++i) {
            if (paths[i] == NULL || paths[i][0] == '\0') continue;
            mzt_playlist_add_item *it = &items[out_n++];
            cat_copy(it->path, sizeof(it->path), paths[i]);
            it->catalogue_row = -1;
            if (fallback_conn != NULL && fallback_conn[0] != '\0') {
                cat_copy(it->ext_connection_id, sizeof(it->ext_connection_id), fallback_conn);
            }
            add_pl_item_enrich_from_state(it, ui, st);
        }
        (void)mzt_ui_set_add_pl_items(ui, items, (int)out_n);
        free(items);
    } else {
        (void)mzt_ui_set_add_pl_paths(ui, paths, (int)n);
    }
    activate_add_pl_modal(ui, st, win);
    ensure_add_pl_lists_loaded(ipc, st);
}

static void open_add_to_playlist_for_paths(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                           const char *const *paths, size_t n) {
    open_add_to_playlist_for_paths_ex(ui, ipc, st, paths, n, NULL, NULL);
}

/* Stage paths and removal identities together. Never publish a partial clipboard. */
static bool cut_selected_tracks(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, int fallback_row) {
    bool queue = ui->view == MZT_VIEW_QUEUE;
    if (queue) mzt_queue_cancel_action(ui);
    const mzt_playlist_info *pl = queue ? NULL : active_playlist(ui, st);
    if (!st || (!queue && (!pl || !mzt_playlist_edits_allowed(ui, st)))) return false;
    int count = ui->selected_row_count > 0 ? ui->selected_row_count : 1;
    char (*paths)[512] = calloc((size_t)count, sizeof(*paths));
    const char **occ = calloc((size_t)count, sizeof(*occ));
    int64_t *ids = queue ? NULL : calloc((size_t)count, sizeof(*ids));
    bool sent = false;
    if (!paths || !occ || (!queue && !ids)) goto done;
    for (int i = 0; i < count; ++i) {
        int row = ui->selected_row_count > 0 ? ui->selected_rows[i] : fallback_row;
        const char *path;
        if (queue) {
            const mzt_track *track = mzt_ipc_queue_item_at(st, row);
            if (!track || track->index != row || !track->occurrence_id[0] ||
                (st->conn == MZT_CONN_CONNECTED && st->queue_slice_revision != st->queue_revision)) goto done;
            path = track->path;
            occ[i] = track->occurrence_id;
        } else {
            const mzt_playlist_track *item = active_playlist_track(ui, st, row);
            if (!item || !playlist_item_playable(item) ||
                (pl->core_id[0] ? !item->occurrence_id[0] : item->item_id <= 0)) goto done;
            path = item->track.path;
            ids[i] = item->item_id;
            occ[i] = item->occurrence_id;
        }
        if (!path || !path[0] || strlen(path) >= sizeof(paths[i])) goto done;
        cat_copy(paths[i], sizeof(paths[i]), path);
    }
    sent = queue ? mzt_ipc_queue_remove_many(ipc, occ, NULL, (size_t)count)
                 : mzt_ipc_playlist_remove_items(ipc, pl->id, pl->core_id, ids, occ, (size_t)count);
done:
    free(occ);
    free(ids);
    if (!sent) {
        free(paths);
        mzt_ui_set_notice(ui, "Could not cut the full selection. Clipboard unchanged.");
        return false;
    }
    free(ui->track_clipboard);
    free(ui->track_clipboard_items);
    ui->track_clipboard_items = NULL;
    ui->track_clipboard = paths;
    ui->track_clipboard_count = ui->track_clipboard_cap = count;
    mzt_sel_clear(ui);
    mzt_ui_set_notice(ui, "Copied tracks and requested removal");
    return true;
}

static bool queue_copy_selected(mzt_ui *ui, const mzt_ipc_state *st, const char *fallback_path) {
    const char **paths = NULL;
    size_t n = collect_selected_paths(ui, st, fallback_path, &paths);
    if (n == 0U) return false;
    mzt_clipboard_set_paths(ui, paths, (int)n);
    free((void *)paths);
    mzt_ui_set_notice(ui, n > 1U ? "Copied selected tracks" : "Copied track");
    return true;
}

static bool queue_view_current(const mzt_ui *ui, const mzt_ipc_state *st);
static bool queue_start_paste(mzt_ui *ui, mzt_ipc *ipc, const char *const *paths,
                              size_t count, int destination);

static bool queue_paste_clipboard_at(mzt_ui *ui, mzt_ipc *ipc, int cur) {
    if (ui == NULL || ipc == NULL || ui->track_clipboard_count <= 0 || ui->track_clipboard == NULL) {
        return false;
    }
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st == NULL) return false;
    if (ui->view == MZT_VIEW_QUEUE) {
        mzt_queue_cancel_action(ui);
        if (!queue_view_current(ui, st)) {
            mzt_ui_set_notice(ui, "Queue changed. Select the insertion point again.");
            return false;
        }
        if (cur >= st->queue_total) {
            mzt_ui_set_notice(ui, "Queue insertion point or track unavailable");
            return false;
        }
    }
    size_t n = (size_t)ui->track_clipboard_count;
    const char **ptrs = (const char **)malloc(n * sizeof(*ptrs));
    if (ptrs == NULL) return false;
    for (size_t i = 0U; i < n; ++i) ptrs[i] = ui->track_clipboard[i];
    int insert_at = (cur >= 0) ? (cur + 1) : (ui->view == MZT_VIEW_QUEUE ? st->queue_total : -1);
    bool ok;
    if (ui->view == MZT_VIEW_QUEUE && st->conn == MZT_CONN_CONNECTED && insert_at > 0) {
        ok = queue_start_paste(ui, ipc, ptrs, n, insert_at);
    } else {
        ok = mzt_ipc_queue_insert_paths(ipc, ptrs, n, insert_at);
        if (!ok) mzt_ui_set_notice(ui, "Queue insertion point or track unavailable");
    }
    free((void *)ptrs);
    return ok;
}

static bool queue_paste_clipboard(mzt_ui *ui, mzt_ipc *ipc) {
    if (!ui || !ipc) return false;
    int row = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    if (row < 0 && ui->queue_focus_lost && mzt_ipc_get_state(ipc)->queue_total > 0) {
        mzt_ui_set_notice(ui, "Queue changed. Select the insertion point again.");
        return false;
    }
    return queue_paste_clipboard_at(ui, ipc, row);
}

typedef struct mzt_rs_queue_action {
    mzt_ctx_action action;
    size_t count;
    size_t filled;
    size_t *rows;
    const char **ids;
    const char **paths;
    int destination;
    double deadline_ms;
} mzt_rs_queue_action;

bool mzt_rs_queue_focused(const mzt_ui *ui) {
    return ui->view == MZT_VIEW_LIBRARY && ui->lib_focus_panel == MZT_LP_QUEUE &&
        ui->layout.show_right_queue && mzt_right_sidebar_active(&ui->layout, ui->view);
}

int mzt_rs_queue_row_height(const mzt_ui *ui) {
    return ui->layout.rs_queue_row_height >= RS_QUEUE_ROW_H ? ui->layout.rs_queue_row_height : RS_QUEUE_ROW_H;
}

static const mzt_track *rs_queue_track_at(const mzt_ipc_state *st, int row) {
    if (row < 0 || row >= st->queue_total || !mzt_queue_slice_current(st)) {
        return NULL;
    }
    const mzt_track *track = mzt_ipc_queue_item_at(st, row);
    return track != NULL && track->index == row ? track : NULL;
}

typedef struct mzt_queue_move {
    size_t count;
    int first, cursor;
    struct {
        int row;
        char id[sizeof(((mzt_track *)0)->occurrence_id)];
    } items[];
} mzt_queue_move;

enum { MZT_QUEUE_ACTION_MAX_FETCHES = 64 };

typedef enum mzt_queue_action_kind {
    MZT_QACT_REMOVE = 1,
    MZT_QACT_MOVE,
    MZT_QACT_PASTE,
} mzt_queue_action_kind;

typedef struct mzt_queue_action {
    mzt_queue_action_kind kind;
    uint64_t connection_generation;
    uint64_t incarnation;
    uint64_t queue_revision;
    int queue_total;
    bool from_selection;
    size_t count;
    size_t filled;
    int *rows;
    char **ids;
    char **paths;
    int destination;
    char anchor_id[sizeof(((mzt_track *)0)->occurrence_id)];
    char expected_occ[sizeof(((mzt_track *)0)->occurrence_id)];
    bool need_anchor;
    int move_first;
    int move_cursor;
    int fetches;
    int waiting_row;
    double deadline_ms;
} mzt_queue_action;

struct mzt_queue_row_key {
    int row;
    char id[sizeof(((mzt_track *)0)->occurrence_id)];
};

static int queue_key_cmp_id(const void *a, const void *b) {
    const struct mzt_queue_row_key *ka = (const struct mzt_queue_row_key *)a;
    const struct mzt_queue_row_key *kb = (const struct mzt_queue_row_key *)b;
    return strcmp(ka->id, kb->id);
}

static int queue_key_cmp_row(const void *a, const void *b) {
    const struct mzt_queue_row_key *ka = (const struct mzt_queue_row_key *)a;
    const struct mzt_queue_row_key *kb = (const struct mzt_queue_row_key *)b;
    return (ka->row > kb->row) - (ka->row < kb->row);
}

static struct mzt_queue_row_key *queue_snapshot_slice_keys(const mzt_ipc_state *st, size_t *out_count, bool by_id) {
    *out_count = 0U;
    if (st == NULL || st->queue_count == 0U || st->queue_items == NULL) return NULL;
    struct mzt_queue_row_key *keys =
        (struct mzt_queue_row_key *)calloc(st->queue_count, sizeof(*keys));
    if (keys == NULL) return NULL;
    size_t n = 0U;
    for (size_t i = 0U; i < st->queue_count; ++i) {
        const mzt_track *tr = &st->queue_items[i];
        if (tr->index < 0 || tr->occurrence_id[0] == '\0') continue;
        keys[n].row = tr->index;
        cat_copy(keys[n].id, sizeof(keys[n].id), tr->occurrence_id);
        ++n;
    }
    if (n == 0U) {
        free(keys);
        return NULL;
    }
    qsort(keys, n, sizeof(*keys), by_id ? queue_key_cmp_id : queue_key_cmp_row);
    *out_count = n;
    return keys;
}

static const char *queue_find_id_for_row(const struct mzt_queue_row_key *keys, size_t count, int row) {
    if (keys == NULL || count == 0U || row < 0) return NULL;
    struct mzt_queue_row_key target = {.row = row};
    const struct mzt_queue_row_key *hit =
        (const struct mzt_queue_row_key *)bsearch(&target, keys, count, sizeof(*keys), queue_key_cmp_row);
    return hit != NULL ? hit->id : NULL;
}

static int queue_find_row_for_id(const struct mzt_queue_row_key *sorted_by_id, size_t count, const char *id) {
    if (sorted_by_id == NULL || count == 0U || id == NULL || id[0] == '\0') return -1;
    struct mzt_queue_row_key target = {0};
    cat_copy(target.id, sizeof(target.id), id);
    const struct mzt_queue_row_key *hit =
        (const struct mzt_queue_row_key *)bsearch(&target, sorted_by_id, count, sizeof(*sorted_by_id), queue_key_cmp_id);
    return hit != NULL ? hit->row : -1;
}

static void rs_queue_clear_pending_sel(mzt_ui *ui) {
    if (ui == NULL) return;
    free(ui->rs_queue_pending_sel);
    ui->rs_queue_pending_sel = NULL;
    ui->rs_queue_pending_sel_count = 0U;
    ui->rs_queue_pending_anchor[0] = '\0';
    ui->rs_queue_pending_focus[0] = '\0';
    ui->rs_queue_has_pending_anchor = false;
    ui->rs_queue_has_pending_focus = false;
    ui->rs_queue_pending_sel_active = false;
}

static void rs_queue_capture_pending_sel(mzt_ui *ui) {
    rs_queue_clear_pending_sel(ui);
    if (ui == NULL || ui->rs_queue_sel == NULL || ui->rs_queue_keys == NULL || ui->rs_queue_keys_count == 0U) {
        return;
    }
    size_t sel_n = 0U;
    const size_t *sel = ush_selection_indices(ui->rs_queue_sel, &sel_n);
    if (sel != NULL && sel_n > 0U) {
        ui->rs_queue_pending_sel = calloc(sel_n, sizeof(*ui->rs_queue_pending_sel));
        if (ui->rs_queue_pending_sel != NULL) {
            for (size_t i = 0U; i < sel_n; ++i) {
                const char *id = queue_find_id_for_row(ui->rs_queue_keys, ui->rs_queue_keys_count, (int)sel[i]);
                if (id != NULL && id[0] != '\0') {
                    cat_copy(ui->rs_queue_pending_sel[ui->rs_queue_pending_sel_count++],
                             sizeof(*ui->rs_queue_pending_sel), id);
                }
            }
        }
    }
    size_t idx = 0U;
    if (ush_selection_anchor(ui->rs_queue_sel, &idx)) {
        const char *id = queue_find_id_for_row(ui->rs_queue_keys, ui->rs_queue_keys_count, (int)idx);
        if (id != NULL && id[0] != '\0') {
            cat_copy(ui->rs_queue_pending_anchor, sizeof(ui->rs_queue_pending_anchor), id);
            ui->rs_queue_has_pending_anchor = true;
        }
    }
    if (ush_selection_focus(ui->rs_queue_sel, &idx)) {
        const char *id = queue_find_id_for_row(ui->rs_queue_keys, ui->rs_queue_keys_count, (int)idx);
        if (id != NULL && id[0] != '\0') {
            cat_copy(ui->rs_queue_pending_focus, sizeof(ui->rs_queue_pending_focus), id);
            ui->rs_queue_has_pending_focus = true;
        }
    }
    ui->rs_queue_pending_sel_active = (ui->rs_queue_pending_sel_count > 0U);
}

static bool queue_view_current(const mzt_ui *ui, const mzt_ipc_state *st) {
    return ui->view == MZT_VIEW_QUEUE && ui->queue_frame_valid &&
           ui->queue_frame_connection == st->connection_generation &&
           ui->queue_frame_incarnation == st->incarnation && ui->queue_frame_revision == st->queue_revision &&
           (st->conn == MZT_CONN_DEMO || (st->conn == MZT_CONN_CONNECTED && st->initial_queue_done &&
                                         st->queue_revision == st->queue_slice_revision));
}

static bool queue_action_state_matches(const mzt_queue_action *op, const mzt_ipc_state *st) {
    if (op == NULL || st == NULL) return false;
    if (st->conn != MZT_CONN_DEMO && (st->conn != MZT_CONN_CONNECTED || !st->initial_queue_done)) {
        return false;
    }
    return st->connection_generation == op->connection_generation &&
           st->incarnation == op->incarnation &&
           st->queue_revision == op->queue_revision &&
           st->queue_total == op->queue_total;
}

static const char *queue_action_stale_notice(mzt_queue_action_kind kind) {
    return kind == MZT_QACT_PASTE
        ? "Queue changed. Select the insertion point again."
        : "Queue changed before edit completed. Select the tracks again.";
}

void mzt_queue_cancel_action(mzt_ui *ui) {
    if (ui == NULL || ui->queue_action == NULL) return;
    mzt_queue_action *op = ui->queue_action;
    if (op->ids != NULL) {
        for (size_t i = 0U; i < op->count; ++i) free(op->ids[i]);
        free(op->ids);
    }
    if (op->paths != NULL) {
        for (size_t i = 0U; i < op->count; ++i) free(op->paths[i]);
        free(op->paths);
    }
    free(op->rows);
    free(op);
    ui->queue_action = NULL;
}

/* Preserve selection across queue revisions by occurrence_id: use the fast path
 * for local reorders and remap surviving occurrences on appends/external edits. */
void mzt_queue_frame_sync(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui->view != MZT_VIEW_QUEUE) return;
    if (ui->queue_action != NULL && !queue_action_state_matches(ui->queue_action, st)) {
        const char *notice = queue_action_stale_notice(ui->queue_action->kind);
        mzt_queue_cancel_action(ui);
        mzt_ui_set_notice(ui, notice);
    }
    if (st->conn == MZT_CONN_CONNECTED && (!st->initial_queue_done ||
        st->queue_revision != st->queue_slice_revision)) return;
    if (queue_view_current(ui, st)) {
        if (ui->queue_frame_offset != st->queue_slice_offset || ui->queue_frame_count != st->queue_count ||
            (st->queue_count > 0U && ui->queue_frame_keys == NULL)) {
            free(ui->queue_frame_keys);
            ui->queue_frame_keys = queue_snapshot_slice_keys(st, &ui->queue_frame_keys_count, false);
            ui->queue_frame_offset = st->queue_slice_offset;
            ui->queue_frame_count = st->queue_count;
        }
        return;
    }
    if (ui->queue_frame_valid) {
        if (ui->queue_action != NULL) {
            const char *notice = queue_action_stale_notice(ui->queue_action->kind);
            mzt_queue_cancel_action(ui);
            mzt_ui_set_notice(ui, notice);
        }
        mzt_queue_move *op = ui->queue_moved;
        bool same_session = ui->queue_frame_connection == st->connection_generation &&
                            ui->queue_frame_incarnation == st->incarnation;
        bool restore = op && same_session && op->count == (size_t)ui->selected_row_count;
        for (size_t i = 0; restore && i < op->count; ++i) {
            const mzt_track *track = rs_queue_track_at(st, op->first + (int)i);
            restore = mzt_sel_contains(ui, op->items[i].row) && track &&
                      !strcmp(track->occurrence_id, op->items[i].id);
        }
        if (restore) {
            ui->queue_focus_lost = false;
            mzt_sel_clear(ui);
            mzt_sel_set_range(ui, op->first, op->first + (int)op->count - 1);
            ui->selected_row = ui->focused_row = op->first + op->cursor;
            table_ensure_row_visible(ui, NULL, ui->focused_row);
        } else if (same_session && ui->queue_frame_keys != NULL && ui->queue_frame_keys_count > 0U &&
                   (ui->selected_row_count > 0 || ui->focused_row >= 0 || ui->selected_row >= 0)) {
            size_t new_n = 0U;
            struct mzt_queue_row_key *new_by_id = queue_snapshot_slice_keys(st, &new_n, true);
            int old_count = ui->selected_row_count;
            int old_focus = ui->focused_row;
            int old_selected = ui->selected_row;
            int old_anchor = ui->selection_anchor_row;
            int *old_rows = old_count > 0 ? (int *)malloc((size_t)old_count * sizeof(*old_rows)) : NULL;
            if (old_rows != NULL) memcpy(old_rows, ui->selected_rows, (size_t)old_count * sizeof(*old_rows));

            const char *focus_id = queue_find_id_for_row(ui->queue_frame_keys, ui->queue_frame_keys_count, old_focus);
            const char *sel_id = queue_find_id_for_row(ui->queue_frame_keys, ui->queue_frame_keys_count, old_selected);
            const char *anchor_id = queue_find_id_for_row(ui->queue_frame_keys, ui->queue_frame_keys_count, old_anchor);
            int new_focus = queue_find_row_for_id(new_by_id, new_n, focus_id);
            int new_selected = queue_find_row_for_id(new_by_id, new_n, sel_id);
            int new_anchor = queue_find_row_for_id(new_by_id, new_n, anchor_id);

            mzt_sel_clear(ui);
            if (old_rows != NULL && new_by_id != NULL) {
                for (int i = 0; i < old_count; ++i) {
                    const char *id = queue_find_id_for_row(ui->queue_frame_keys, ui->queue_frame_keys_count, old_rows[i]);
                    int nrow = queue_find_row_for_id(new_by_id, new_n, id);
                    if (nrow >= 0) (void)mzt_sel_add(ui, nrow);
                }
            }
            if (new_selected < 0 && ui->selected_row_count > 0) new_selected = ui->selected_rows[0];
            if (new_anchor < 0) new_anchor = new_selected;
            ui->selected_row = new_selected;
            ui->focused_row = new_focus;
            ui->selection_anchor_row = new_anchor;
            ui->queue_focus_lost = (old_focus >= 0 && ui->focused_row < 0) ||
                                   (old_selected >= 0 && ui->selected_row < 0);
            free(old_rows);
            free(new_by_id);
        } else {
            if (ui->focused_row >= 0 || ui->selected_row >= 0) ui->queue_focus_lost = true;
            mzt_sel_clear(ui);
        }
        free(op);
        ui->queue_moved = NULL;
        free(ui->queue_drag);
        ui->queue_drag = NULL;
        ui->row_drag_active = ui->row_drag_armed = false;
        if (ui->ctx_menu.open && !ui->ctx_menu.rs_queue) mzt_ctx_menu_close(ui);
    }
    ui->queue_frame_valid = st->conn == MZT_CONN_DEMO || st->conn == MZT_CONN_CONNECTED;
    ui->queue_frame_revision = st->queue_revision;
    ui->queue_frame_connection = st->connection_generation;
    ui->queue_frame_incarnation = st->incarnation;
    free(ui->queue_frame_keys);
    ui->queue_frame_keys = queue_snapshot_slice_keys(st, &ui->queue_frame_keys_count, false);
    ui->queue_frame_offset = st->queue_slice_offset;
    ui->queue_frame_count = st->queue_count;
}

static mzt_queue_move *queue_capture_move(mzt_ui *ui, const mzt_ipc_state *st) {
    size_t count;
    const size_t *rows = ush_selection_indices(ui->row_selection, &count);
    if (!queue_view_current(ui, st) || !count || count != (size_t)ui->selected_row_count ||
        count > st->queue_count) return NULL;
    mzt_queue_move *op = calloc(1, sizeof(*op) + count * sizeof(*op->items));
    if (!op) return NULL;
    op->count = count;
    for (size_t i = 0; i < count; ++i) {
        int row = (int)rows[i];
        const mzt_track *track = rs_queue_track_at(st, row);
        if (!track || !track->occurrence_id[0]) {
            free(op);
            return NULL;
        }
        if (row == ui->focused_row) op->cursor = (int)i;
        op->items[i].row = row;
        cat_copy(op->items[i].id, sizeof(op->items[i].id), track->occurrence_id);
    }
    return op;
}

static void queue_action_fail(mzt_ui *ui, const char *notice) {
    mzt_queue_cancel_action(ui);
    if (notice != NULL && notice[0] != '\0') mzt_ui_set_notice(ui, notice);
}

static bool queue_action_try_anchor(mzt_queue_action *op, const mzt_ipc_state *st, bool *bad) {
    *bad = false;
    if (!op->need_anchor || op->destination <= 0) return true;
    const mzt_track *anchor = rs_queue_track_at(st, op->destination - 1);
    if (anchor == NULL) return false;
    if (anchor->occurrence_id[0] == '\0') { *bad = true; return false; }
    cat_copy(op->anchor_id, sizeof(op->anchor_id), anchor->occurrence_id);
    op->need_anchor = false;
    return true;
}

static void queue_action_request_row(mzt_ui *ui, mzt_ipc *ipc, mzt_queue_action *op,
                                     int row, int span, const char *fail_notice) {
    if (mzt_ipc_queue_window_inflight(ipc, row)) { op->waiting_row = row; return; }
    if (op->waiting_row == row) { queue_action_fail(ui, fail_notice); return; }
    if (op->fetches >= MZT_QUEUE_ACTION_MAX_FETCHES) {
        queue_action_fail(ui, "Selection spans too many unloaded queue pages.");
        return;
    }
    if (mzt_ipc_queue_window(ipc, row, span)) { ++op->fetches; op->waiting_row = row; return; }
    if (mzt_ipc_queue_window_inflight(ipc, row)) { op->waiting_row = row; return; }
    queue_action_fail(ui, fail_notice);
}

static bool queue_step_action_inner(mzt_ui *ui, mzt_ipc *ipc, double now_ms) {
    if (ui == NULL || ipc == NULL || ui->queue_action == NULL) return false;
    mzt_queue_action *op = ui->queue_action;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const char *fail_notice = op->kind == MZT_QACT_PASTE
        ? "Queue insertion point or track unavailable"
        : "Queue changed or rows unavailable. Select the tracks again.";
    if (ui->view != MZT_VIEW_QUEUE || mzt_has_any_overlay(ui)) { mzt_queue_cancel_action(ui); return false; }
    if (!queue_action_state_matches(op, st)) { queue_action_fail(ui, queue_action_stale_notice(op->kind)); return false; }
    if (op->from_selection) {
        if ((size_t)ui->selected_row_count != op->count) { mzt_queue_cancel_action(ui); return false; }
        for (size_t i = 0U; i < op->count; ++i)
            if (!mzt_sel_contains(ui, op->rows[i])) { mzt_queue_cancel_action(ui); return false; }
    }
    if (now_ms >= op->deadline_ms) { queue_action_fail(ui, fail_notice); return false; }

    bool bad_anchor = false;
    (void)queue_action_try_anchor(op, st, &bad_anchor);
    if (bad_anchor) { queue_action_fail(ui, fail_notice); return false; }

    if (op->kind != MZT_QACT_PASTE) {
        while (op->filled < op->count) {
            size_t i = op->filled;
            int row = op->rows[i];
            const mzt_track *track = rs_queue_track_at(st, row);
            if (track == NULL) {
                int last = row;
                for (size_t j = i + 1U; j < op->count && op->rows[j] - row < 256; ++j) last = op->rows[j];
                queue_action_request_row(ui, ipc, op, row, last - row + 1, fail_notice);
                return ui->queue_action != NULL;
            }
            if (track->occurrence_id[0] == '\0' ||
                (op->expected_occ[0] != '\0' && strcmp(track->occurrence_id, op->expected_occ) != 0) ||
                (op->ids[i] = strdup(track->occurrence_id)) == NULL) {
                queue_action_fail(ui, fail_notice);
                return false;
            }
            op->waiting_row = -1;
            ++op->filled;
        }
    }

    if (op->need_anchor) {
        if (!queue_action_try_anchor(op, st, &bad_anchor)) {
            if (bad_anchor) { queue_action_fail(ui, fail_notice); return false; }
            queue_action_request_row(ui, ipc, op, op->destination - 1, 1, fail_notice);
            return ui->queue_action != NULL;
        }
        op->waiting_row = -1;
    }

    bool sent = false;
    const char *anchor = op->destination > 0 ? op->anchor_id : NULL;
    if (op->kind == MZT_QACT_REMOVE) {
        size_t n = op->count;
        sent = mzt_ipc_queue_remove_many(ipc, (const char *const *)op->ids, NULL, n);
        mzt_queue_cancel_action(ui);
        if (sent) {
            mzt_sel_clear(ui);
            mzt_ui_set_notice(ui, n > 1U ? "Removing selected tracks from queue" : "Removing track from queue");
        } else {
            mzt_ui_set_notice(ui, fail_notice);
        }
        return sent;
    }
    if (op->kind == MZT_QACT_MOVE) {
        sent = mzt_ipc_queue_move_many_anchored(ipc, (const char *const *)op->ids, NULL,
                                                op->count, op->destination, anchor);
        if (sent) {
            mzt_queue_move *moved = calloc(1U, sizeof(*moved) + op->count * sizeof(*moved->items));
            if (moved != NULL) {
                moved->count = op->count;
                moved->first = op->move_first;
                moved->cursor = op->move_cursor;
                for (size_t i = 0U; i < op->count; ++i) {
                    moved->items[i].row = op->rows[i];
                    cat_copy(moved->items[i].id, sizeof(moved->items[i].id), op->ids[i]);
                }
                free(ui->queue_moved);
                ui->queue_moved = moved;
            }
        }
    } else if (op->kind == MZT_QACT_PASTE) {
        sent = mzt_ipc_queue_insert_paths_anchored(ipc, (const char *const *)op->paths,
                                                   op->count, op->destination, anchor);
    }
    mzt_queue_cancel_action(ui);
    if (!sent) mzt_ui_set_notice(ui, fail_notice);
    return sent;
}

void mzt_queue_step_action(mzt_ui *ui, mzt_ipc *ipc, double now_ms) {
    (void)queue_step_action_inner(ui, ipc, now_ms);
}

static mzt_queue_action *queue_action_alloc(mzt_ui *ui, const mzt_ipc_state *st,
                                            mzt_queue_action_kind kind, size_t count, double now_ms) {
    mzt_queue_action *op = calloc(1U, sizeof(*op));
    if (op == NULL) return NULL;
    op->kind = kind;
    op->connection_generation = st->connection_generation;
    op->incarnation = st->incarnation;
    op->queue_revision = st->queue_revision;
    op->queue_total = st->queue_total;
    op->count = count;
    op->destination = -1;
    op->waiting_row = -1;
    op->deadline_ms = now_ms + 5000.0;
    if (kind == MZT_QACT_PASTE) {
        op->paths = calloc(count, sizeof(*op->paths));
    } else {
        op->rows = malloc(count * sizeof(*op->rows));
        op->ids = calloc(count, sizeof(*op->ids));
    }
    if ((kind == MZT_QACT_PASTE && op->paths == NULL) ||
        (kind != MZT_QACT_PASTE && (op->rows == NULL || op->ids == NULL))) {
        free(op->paths);
        free(op->rows);
        free(op->ids);
        free(op);
        return NULL;
    }
    ui->queue_action = op;
    return op;
}

static bool queue_start_remove(mzt_ui *ui, mzt_ipc *ipc, const char *fallback_occ, int fallback_row) {
    if (ui == NULL || ipc == NULL) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st == NULL) return false;
    mzt_queue_cancel_action(ui);
    if (!queue_view_current(ui, st)) {
        mzt_ui_set_notice(ui, "Queue changed. Select the tracks again.");
        return false;
    }
    size_t count = 0U;
    const size_t *sel = NULL;
    bool from_selection = ui->selected_row_count > 0;
    if (from_selection) {
        sel = ush_selection_indices(ui->row_selection, &count);
        if (sel == NULL || count == 0U || count != (size_t)ui->selected_row_count) goto fail;
        for (size_t i = 0U; i < count; ++i) if (sel[i] >= (size_t)st->queue_total) goto fail;
    } else {
        if (fallback_row < 0 || fallback_row >= st->queue_total) return false;
        count = 1U;
    }
    double now_ms = mzt_now_ms();
    mzt_queue_action *op = queue_action_alloc(ui, st, MZT_QACT_REMOVE, count, now_ms);
    if (op == NULL) goto fail;
    op->from_selection = from_selection;
    if (from_selection) {
        for (size_t i = 0U; i < count; ++i) op->rows[i] = (int)sel[i];
    } else {
        op->rows[0] = fallback_row;
        if (fallback_occ != NULL && fallback_occ[0] != '\0')
            cat_copy(op->expected_occ, sizeof(op->expected_occ), fallback_occ);
    }
    return queue_step_action_inner(ui, ipc, now_ms);
fail:
    mzt_ui_set_notice(ui, "Queue changed or rows unavailable. Select the tracks again.");
    return false;
}

static bool queue_start_paste(mzt_ui *ui, mzt_ipc *ipc, const char *const *paths,
                              size_t count, int destination) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (st == NULL || paths == NULL || count == 0U || destination < 0 || destination > st->queue_total) goto fail;
    for (size_t i = 0U; i < count; ++i) if (paths[i] == NULL || paths[i][0] == '\0') goto fail;
    if (destination == 0 || rs_queue_track_at(st, destination - 1) != NULL) {
        bool ok = mzt_ipc_queue_insert_paths(ipc, paths, count, destination);
        if (!ok) mzt_ui_set_notice(ui, "Queue insertion point or track unavailable");
        return ok;
    }
    double now_ms = mzt_now_ms();
    mzt_queue_action *op = queue_action_alloc(ui, st, MZT_QACT_PASTE, count, now_ms);
    if (op == NULL) goto fail;
    for (size_t i = 0U; i < count; ++i) {
        if ((op->paths[i] = strdup(paths[i])) == NULL) { mzt_queue_cancel_action(ui); goto fail; }
    }
    op->destination = destination;
    op->need_anchor = true;
    return queue_step_action_inner(ui, ipc, now_ms);
fail:
    mzt_ui_set_notice(ui, "Queue insertion point or track unavailable");
    return false;
}

static void queue_move_selection(mzt_ui *ui, mzt_ipc *ipc, mzt_ctx_action action, int drop) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    mzt_queue_cancel_action(ui);
    mzt_queue_move *drag = action == CTX_NONE ? ui->queue_drag : NULL;
    if (action == CTX_NONE) ui->queue_drag = NULL;
    if (st == NULL || !queue_view_current(ui, st) || st->queue_total <= 0) goto refuse;
    size_t count = 0U;
    const size_t *sel = ush_selection_indices(ui->row_selection, &count);
    if (sel == NULL || count == 0U || count != (size_t)ui->selected_row_count) goto refuse;
    if (drag != NULL && drag->count != count) goto refuse;
    for (size_t i = 0U; i < count; ++i) {
        if (sel[i] >= (size_t)st->queue_total || (drag != NULL && drag->items[i].row != (int)sel[i])) goto refuse;
    }
    int first = (int)sel[0], last = (int)sel[count - 1U];
    if (action == CTX_Q_MOVE_TOP) drop = 0;
    if (action == CTX_Q_MOVE_BOTTOM) drop = st->queue_total;
    if (action == CTX_Q_MOVE_AFTER_PLAYING) drop = st->current_index + 1;
    if (action == CTX_Q_MOVE_UP) drop = first > 0 ? first - 1 : 0;
    if (action == CTX_Q_MOVE_DOWN) drop = last < st->queue_total - 1 ? last + 2 : st->queue_total;
    if (drop < 0 || drop > st->queue_total) goto refuse;

    /* A gap adjoining a selected row has the same position after lifting
     * the group as the gap following the preceding unselected occurrence. */
    while (drop > 0 && mzt_sel_contains(ui, drop - 1)) --drop;
    int move_first = drop, move_cursor = 0;
    for (size_t i = 0U; i < count; ++i) {
        int row = (int)sel[i];
        if (row == ui->focused_row) move_cursor = (int)i;
        if (row < drop) --move_first;
        if (drag != NULL) {
            const mzt_track *track = rs_queue_track_at(st, row);
            if (track != NULL && strcmp(track->occurrence_id, drag->items[i].id) != 0) goto refuse;
        }
    }
    if (move_first == first && last - first == (int)count - 1) { free(drag); return; }
    double now_ms = mzt_now_ms();
    mzt_queue_action *op = queue_action_alloc(ui, st, MZT_QACT_MOVE, count, now_ms);
    if (op == NULL) goto refuse;
    op->from_selection = true;
    op->destination = drop;
    op->need_anchor = drop > 0;
    op->move_first = move_first;
    op->move_cursor = move_cursor;
    for (size_t i = 0U; i < count; ++i) op->rows[i] = (int)sel[i];
    if (drag != NULL) {
        for (size_t i = 0U; i < count; ++i) {
            if ((op->ids[i] = strdup(drag->items[i].id)) == NULL) { mzt_queue_cancel_action(ui); goto refuse; }
        }
        op->filled = count;
    }
    free(drag);
    (void)queue_step_action_inner(ui, ipc, now_ms);
    return;
refuse:
    free(drag);
    mzt_ui_set_notice(ui, "Queue changed or rows unavailable. Select the tracks again.");
}

static int rs_queue_focus_row(const mzt_ui *ui) {
    size_t row;
    return ush_selection_focus(ui->rs_queue_sel, &row) ? (int)row : -1;
}

static void rs_queue_end_drag(mzt_ui *ui) {
    ui->rs_queue_drag_row = -1;
    ui->rs_queue_drop_row = -1;
    ui->rs_queue_drag_active = false;
    ui->rs_queue_drag_ms = 0.0;
}

void mzt_rs_queue_cancel_action(mzt_ui *ui) {
    mzt_rs_queue_action *op = ui->rs_queue_action;
    if (op == NULL) return;
    for (size_t i = 0U; i < op->count; ++i) {
        if (op->ids != NULL) free((void *)op->ids[i]);
        if (op->paths != NULL) free((void *)op->paths[i]);
    }
    free(op->ids);
    free(op->paths);
    free(op->rows);
    free(op);
    ui->rs_queue_action = NULL;
}

void mzt_rs_queue_sync(mzt_ui *ui, const mzt_ipc_state *st) {
    int total = mzt_queue_slice_owned(st) && st->queue_total > 0 ? st->queue_total : 0;
    bool slice_ready = mzt_queue_slice_current(st);
    bool changed = (ui->rs_queue_conn != st->conn || ui->rs_queue_incarnation != st->incarnation ||
                    ui->rs_queue_revision != st->queue_revision || ui->rs_queue_total != total);

    if (changed) {
        bool same_session = (ui->rs_queue_conn == st->conn && ui->rs_queue_incarnation == st->incarnation && total > 0);
        if (same_session && ush_selection_count(ui->rs_queue_sel) > 0U && ui->rs_queue_keys != NULL) {
            rs_queue_capture_pending_sel(ui);
        } else if (!same_session) {
            rs_queue_clear_pending_sel(ui);
        }
        /* Clear active row indices while the new slice is in flight so stale
         * positions cannot target mutations or drags against the new revision. */
        ush_selection_clear(ui->rs_queue_sel);
        rs_queue_end_drag(ui);
        mzt_rs_queue_cancel_action(ui);
        if (ui->ctx_menu.rs_queue && ui->ctx_menu.target_row >= 0) mzt_ctx_menu_close(ui);
        if (ui->rs_queue_conn != st->conn || ui->rs_queue_incarnation != st->incarnation || total == 0) {
            if (!ui->rs_queue_scroll_restore) ui->rs_queue_scroll_y = 0.0;
            mzt_smooth_cancel(&ui->rs_queue_smooth);
        }
        ui->rs_queue_conn = st->conn;
        ui->rs_queue_incarnation = st->incarnation;
        ui->rs_queue_revision = st->queue_revision;
        ui->rs_queue_total = total;
    }

    /* Only the initial queue may inherit a saved offset. */
    if (st->conn == MZT_CONN_DEMO || (st->conn == MZT_CONN_CONNECTED && st->initial_queue_done))
        ui->rs_queue_scroll_restore = false;

    if (slice_ready) {
        if (ui->rs_queue_pending_sel_active) {
            if (ush_selection_count(ui->rs_queue_sel) == 0U && total > 0 && st->queue_count > 0U) {
                size_t new_n = 0U;
                struct mzt_queue_row_key *new_by_id = queue_snapshot_slice_keys(st, &new_n, true);
                size_t *matched = (size_t *)malloc(ui->rs_queue_pending_sel_count * sizeof(*matched));
                size_t kept = 0U;
                if (new_by_id != NULL && matched != NULL) {
                    for (size_t i = 0U; i < ui->rs_queue_pending_sel_count; ++i) {
                        int nrow = queue_find_row_for_id(new_by_id, new_n, ui->rs_queue_pending_sel[i]);
                        if (nrow >= 0 && nrow < total) matched[kept++] = (size_t)nrow;
                    }
                    int new_anchor = ui->rs_queue_has_pending_anchor
                        ? queue_find_row_for_id(new_by_id, new_n, ui->rs_queue_pending_anchor)
                        : -1;
                    int new_focus = ui->rs_queue_has_pending_focus
                        ? queue_find_row_for_id(new_by_id, new_n, ui->rs_queue_pending_focus)
                        : -1;
                    if (kept > 0U) {
                        if (new_focus < 0) new_focus = (int)matched[0];
                        if (new_anchor < 0) new_anchor = new_focus;
                        mzt_ush_selection_restore(ui->rs_queue_sel, matched, kept, (size_t)total,
                                                  new_anchor, new_focus);
                    }
                }
                free(matched);
                free(new_by_id);
            }
            rs_queue_clear_pending_sel(ui);
        }
        if (ui->rs_queue_slice_rev != st->queue_slice_revision || ui->rs_queue_slice_offset != st->queue_slice_offset ||
            ui->rs_queue_slice_count != st->queue_count || (st->queue_count > 0U && ui->rs_queue_keys == NULL)) {
            free(ui->rs_queue_keys);
            ui->rs_queue_keys = queue_snapshot_slice_keys(st, &ui->rs_queue_keys_count, false);
            ui->rs_queue_slice_rev = st->queue_slice_revision;
            ui->rs_queue_slice_offset = st->queue_slice_offset;
            ui->rs_queue_slice_count = st->queue_count;
        }
    }
}

/* Acknowledging queue-load-more can precede the append. Keep the ticket
 * until both the command and the host's asynchronous preparation finish. */
static ush_paging_input queue_page_input(const mzt_ui *ui, const mzt_ipc_state *st, bool sidebar) {
    double viewport = sidebar ? ui->rs_queue_vp.height : ui->last_list_viewport_h;
    double position = sidebar ? ui->rs_queue_scroll_y : ui->queue_scroll_y;
    int pitch = sidebar ? mzt_rs_queue_row_height(ui) : mzt_ui_current_row_height(ui);
    int vis_total = mzt_queue_visual_total(ui, st);
    bool finite = mzt_queue_can_page(st);
    return (ush_paging_input){
        .content_id = st->connection_generation,
        .viewport_px = viewport,
        .remaining_px = fmax(0.0, (double)vis_total * pitch - viewport - position),
        .has_more = finite,
        .lead_viewports = finite ? 1.75 : 0.0,
        .max_lead_viewports = finite ? 3.75 : 0.0,
    };
}

void mzt_queue_page_passive(mzt_ui *ui) {
    if (!ui->queue_request.ticket) return;
    ush_paging *pages = ui->queue_request.sidebar ? &ui->rs_queue_pages : &ui->queue_pages;
    ush_paging_input in = {.content_id = pages->content_id};
    (void)ush_paging_update(pages, &in, USH_PAGING_PASSIVE);
}

static void send_queue_page(mzt_ui *ui, mzt_ipc *ipc, bool sidebar, uint64_t ticket, bool manual) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    ui->queue_request.ticket = ticket;
    ui->queue_request.sidebar = sidebar;
    ui->queue_request.had_cursor = st->dynamic_queue_has_more;
    ui->queue_request.total = st->queue_total;
    ui->queue_request.revision = st->queue_revision;
    ui->queue_request.connection = st->connection_generation;
    ui->queue_request.incarnation = st->incarnation;
    cat_copy(ui->queue_request.session, sizeof(ui->queue_request.session), st->queue_session_id);
    if (manual ? mzt_ipc_queue_load_more(ipc) : mzt_ipc_queue_page(ipc)) return;
    ush_paging_input in = queue_page_input(ui, st, sidebar);
    (void)ush_paging_settle(sidebar ? &ui->rs_queue_pages : &ui->queue_pages, &in, ticket, false);
    ui->queue_request.ticket = 0;
    mzt_ui_set_notice_ex(ui, "Could not request more tracks.", true, false, 3500);
}

void mzt_queue_page_sync(mzt_ui *ui, mzt_ipc *ipc) {
    if (!ui->queue_request.ticket && !ui->queue_pages.blocked && !ui->rs_queue_pages.blocked) return;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!mzt_queue_has_action(st) || st->connection_generation != ui->queue_request.connection ||
        st->incarnation != ui->queue_request.incarnation || strcmp(st->queue_session_id, ui->queue_request.session) ||
        (ui->queue_request.had_cursor && !st->dynamic_queue_has_more && !mzt_queue_busy(st)) ||
        st->queue_total < ui->queue_request.total ||
        (!ui->queue_request.ticket && st->queue_revision != ui->queue_request.revision)) {
        ush_paging_reset(&ui->queue_pages, st->connection_generation);
        ush_paging_reset(&ui->rs_queue_pages, st->connection_generation);
        ui->queue_request.ticket = 0;
        return;
    }
    if (!ui->queue_request.ticket) return;
    bool sidebar = ui->queue_request.sidebar;
    bool visible = sidebar ? mzt_right_sidebar_active(&ui->layout, ui->view) && ui->layout.show_right_queue
                           : ui->view == MZT_VIEW_QUEUE;
    if (!visible || mzt_has_any_overlay(ui)) mzt_queue_page_passive(ui);
    if (mzt_queue_busy(st)) return;
    bool progressed = st->queue_total > ui->queue_request.total;
    ush_paging_input in = queue_page_input(ui, st, sidebar);
    /* A follow-up requires evidence that the same finite queue grew. */
    in.has_more = in.has_more && st->queue_session_id[0] != '\0';
    ush_paging *pages = sidebar ? &ui->rs_queue_pages : &ui->queue_pages;
    uint64_t next = ush_paging_settle(pages, &in, ui->queue_request.ticket, progressed);
    ui->queue_request.ticket = 0;
    if (next) send_queue_page(ui, ipc, sidebar, next, false);
}

static void queue_intent(mzt_ui *ui, mzt_ipc *ipc, bool sidebar, ush_paging_event event, double velocity) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!st || !mzt_queue_has_action(st)) return;
    if (event == USH_PAGING_REVERSE) {
        mzt_queue_page_passive(ui);
        return;
    }
    if (mzt_queue_busy(st) || ui->queue_request.ticket) return;
    bool manual = event == USH_PAGING_MANUAL;
    ush_paging_input in = queue_page_input(ui, st, sidebar);
    if (manual) {
        if (ui->queue_button_connection != st->connection_generation ||
            ui->queue_button_incarnation != st->incarnation || ui->queue_button_revision != st->queue_revision) return;
        ush_paging_reset(sidebar ? &ui->queue_pages : &ui->rs_queue_pages, in.content_id);
        in.has_more = true;
    } else if (ui->queue_pages.blocked || ui->rs_queue_pages.blocked) return;
    in.velocity_px_per_sec = velocity;
    uint64_t ticket = ush_paging_update(sidebar ? &ui->rs_queue_pages : &ui->queue_pages, &in, event);
    if (ticket) send_queue_page(ui, ipc, sidebar, ticket, manual);
}

static void queue_motion(mzt_ui *ui, mzt_ipc *ipc, bool sidebar, double delta, double wheel_ms) {
    if (!delta) return;
    double velocity = 0.0;
    if (wheel_ms > 0.0) {
        double *previous = sidebar ? &ui->rs_queue_wheel_ms : &ui->queue_wheel_ms;
        double elapsed = wheel_ms - *previous;
        if (*previous > 0.0 && elapsed > 0.0 && elapsed < 250.0) velocity = fmax(0.0, delta * 1000.0 / elapsed);
        *previous = wheel_ms;
    }
    queue_intent(ui, ipc, sidebar, delta > 0.0 ? USH_PAGING_TOWARD_END : USH_PAGING_REVERSE, velocity);
}

static void rs_queue_keep_visible(mzt_ui *ui, mzt_ipc *ipc, int row) {
    double rh = (double)mzt_rs_queue_row_height(ui);
    int sep = (!ui->queue_sep_hidden && ui->queue_sep_index > 0 && ui->queue_sep_index < ui->rs_queue_total)
        ? ui->queue_sep_index : -1;
    double top = (double)mzt_queue_track_to_visual(sep, row) * rh;
    double height = (double)ui->rs_queue_vp.height;
    if (top < ui->rs_queue_scroll_y) ui->rs_queue_scroll_y = top;
    else if (top + rh > ui->rs_queue_scroll_y + height) ui->rs_queue_scroll_y = top + rh - height;
    ui->rs_queue_scroll_y = fmax(0.0, fmin(ui->rs_queue_scroll_y, ui->last_rs_queue_max_scroll));
    mzt_smooth_cancel(&ui->rs_queue_smooth);
    maybe_fetch_queue_slice(ui, ipc);
}

static void rs_queue_select(mzt_ui *ui, int row, uint32_t mods) {
    mzt_rs_queue_cancel_action(ui);
    (void)ush_selection_click(ui->rs_queue_sel, (size_t)row, (size_t)ui->rs_queue_total, mods);
}

static void rs_queue_nav(mzt_ui *ui, mzt_ipc *ipc, int delta, bool shift) {
    if (ui->rs_queue_total == 0) return;
    if (!mzt_queue_slice_current(mzt_ipc_get_state(ipc))) {
        /* Home and End can still reveal the header or footer without targeting a cached row. */
        if (delta == INT_MAX || delta == -INT_MAX) {
            mzt_smooth_cancel(&ui->rs_queue_smooth);
            ui->rs_queue_scroll_y = delta > 0 ? ui->last_rs_queue_real_max_scroll : 0.0;
        }
        return;
    }
    int cur = rs_queue_focus_row(ui);
    int64_t next_row = (int64_t)cur + delta;
    int next = next_row < 0 ? 0 : next_row >= ui->rs_queue_total ? ui->rs_queue_total - 1 : (int)next_row;
    rs_queue_select(ui, next, shift ? USH_MOD_SHIFT : USH_MOD_NONE);
    rs_queue_keep_visible(ui, ipc, next);
    if (next == ui->rs_queue_total - 1 && delta > 0) ui->rs_queue_scroll_y = ui->last_rs_queue_real_max_scroll;
    queue_motion(ui, ipc, true, delta, 0.0);
}

static bool point_hits_skeleton_row(const mzt_ui *ui, float x, float y, bool sidebar) {
    if (ui == NULL || !ui->has_gframe) return false;
    if (sidebar) {
        for (int i = 0; i < ui->vis_rs_row_count; ++i) {
            if (!ui->vis_rs_rows[i].is_skeleton) continue;
            gishur_box rb = {0};
            if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_RS_QUEUE_ROW_BASE + i), &rb) &&
                mzt_point_in_box(x, y, &rb)) {
                return true;
            }
        }
        return false;
    }
    for (int i = 0; i < ui->vis_row_count; ++i) {
        if (!ui->vis_rows[i].is_skeleton) continue;
        gishur_box rb = {0};
        if (mzt_find_box(&ui->last_gframe, (uint64_t)ID_ROW_BASE + (uint64_t)i * 16ULL, &rb) &&
            mzt_point_in_box(x, y, &rb)) {
            return true;
        }
    }
    return false;
}

bool mzt_rs_queue_drag_tick(mzt_ui *ui, double now_ms) {
    if (!ui->rs_queue_drag_active) return false;
    if (!mzt_rs_queue_focused(ui) || ui->rs_queue_vp.height <= 0.0f || mzt_has_any_overlay(ui)) {
        rs_queue_end_drag(ui);
        return true;
    }
    const gishur_box *vp = &ui->rs_queue_vp;
    double dt = fmax(0.0, fmin(0.05, (now_ms - ui->rs_queue_drag_ms) / 1000.0));
    ui->rs_queue_drag_ms = now_ms;
    int old_drop = ui->rs_queue_drop_row;
    double old_scroll = ui->rs_queue_scroll_y;
    ui->rs_queue_drop_row = -1;
    if (ui->mouse_x < vp->x || ui->mouse_x >= vp->x + vp->width) return old_drop >= 0;
    if (point_hits_skeleton_row(ui, ui->mouse_x, ui->mouse_y, true)) return old_drop >= 0;

    double y = ui->mouse_y - vp->y;
    double edge = fmin(32.0, (double)vp->height / 3.0);
    double speed = 0.0;
    if (y < edge) speed = -fmin(1.0, (edge - y) / edge);
    else if (y > vp->height - edge) speed = fmin(1.0, (y - (vp->height - edge)) / edge);
    ui->rs_queue_scroll_y = fmax(0.0, fmin(old_scroll + speed * 640.0 * dt, ui->last_rs_queue_max_scroll));
    double pos = ui->rs_queue_scroll_y + fmax(0.0, fmin(vp->height, y));
    int sep = (!ui->queue_sep_hidden && ui->queue_sep_index > 0 && ui->queue_sep_index < ui->rs_queue_total)
        ? ui->queue_sep_index : -1;
    int vis_total = ui->rs_queue_total + (sep > 0 ? 1 : 0);
    int vrow = clamp_int((int)llround(pos / mzt_rs_queue_row_height(ui)), 0, vis_total);
    int trow = (sep > 0 && vrow > sep) ? (vrow - 1) : vrow;
    ui->rs_queue_drop_row = clamp_int(trow, 0, ui->rs_queue_total);
    return ui->rs_queue_drop_row != old_drop || ui->rs_queue_scroll_y != old_scroll;
}

static void rs_queue_track_action(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                                  mzt_ctx_action action, const mzt_track *track) {
    switch (action) {
    case CTX_Q_PLAY:
        (void)mzt_ipc_queue_jump(ipc, track->occurrence_id, -1);
        break;
    case CTX_TRACK_PROPERTIES:
        if (track->path[0] != '\0') {
            mzt_dialogs_open_track_properties_ex(ui, track->path, track->ext_connection_id, ipc, win);
        }
        break;
    default:
        break;
    }
}

static bool rs_queue_single_action(mzt_ctx_action action) {
    return action == CTX_Q_PLAY || action == CTX_TRACK_PROPERTIES;
}

void mzt_rs_queue_step_action(mzt_ui *ui, mzt_ipc *ipc, double now_ms) {
    mzt_rs_queue_action *op = ui->rs_queue_action;
    if (op == NULL) return;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (now_ms >= op->deadline_ms || !mzt_rs_queue_focused(ui) || mzt_has_any_overlay(ui) ||
        !mzt_queue_slice_current(st)) {
        if (now_ms >= op->deadline_ms) mzt_ui_set_notice(ui, "Queue rows could not be loaded");
        mzt_rs_queue_cancel_action(ui);
        return;
    }

    /* Resolve the whole selection under one revision before sending a single edit. */
    while (op->filled < op->count) {
        size_t i = op->filled;
        int row = (int)op->rows[i];
        const mzt_track *track = rs_queue_track_at(st, row);
        if (track == NULL) {
            (void)mzt_ipc_queue_window(ipc, row, 1);
            return;
        }
        if (track->occurrence_id[0] == '\0') {
            mzt_ui_set_notice(ui, "Queue row has no occurrence ID");
            mzt_rs_queue_cancel_action(ui);
            return;
        }
        if (op->paths != NULL && track->path[0] == '\0') {
            mzt_ui_set_notice(ui, "A selected queue track has no media path");
            mzt_rs_queue_cancel_action(ui);
            return;
        }
        if (rs_queue_single_action(op->action)) {
            rs_queue_track_action(ui, ipc, NULL, op->action, track);
            mzt_rs_queue_cancel_action(ui);
            return;
        }
        if (op->ids != NULL) op->ids[i] = strdup(track->occurrence_id);
        if (op->paths != NULL) op->paths[i] = strdup(track->path);
        if ((op->ids != NULL && op->ids[i] == NULL) || (op->paths != NULL && op->paths[i] == NULL)) {
            mzt_ui_set_notice(ui, "Could not prepare the queue selection");
            mzt_rs_queue_cancel_action(ui);
            return;
        }
        ++op->filled;
    }

    if (op->destination >= 0) {
        if (op->destination > 0 && !rs_queue_track_at(st, op->destination - 1)) {
            (void)mzt_ipc_queue_window(ipc, op->destination - 1, 1);
            return;
        }
        if (mzt_ipc_queue_move_many(ipc, op->ids, NULL, op->count, op->destination)) {
            ush_selection_clear(ui->rs_queue_sel);
        }
    } else {
        if (op->action == CTX_Q_COPY || op->action == CTX_Q_CUT) {
            mzt_clipboard_set_paths(ui, op->paths, (int)op->count);
            if ((size_t)ui->track_clipboard_count != op->count) {
                mzt_ui_set_notice(ui, "Could not copy the queue selection");
                mzt_rs_queue_cancel_action(ui);
                return;
            }
        } else if (op->action == CTX_TRACK_ADD_PLAYLIST) {
            open_add_to_playlist_for_paths(ui, ipc, st, op->paths, op->count);
        }
        if (op->ids != NULL && mzt_ipc_queue_remove_many(ipc, op->ids, NULL, op->count)) {
            ush_selection_clear(ui->rs_queue_sel);
        }
    }
    mzt_rs_queue_cancel_action(ui);
}

static void rs_queue_start_action(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win,
                                  mzt_ctx_action action, int row, int destination) {
    size_t count = 1U;
    size_t single = (size_t)row;
    bool one = rs_queue_single_action(action);
    const size_t *rows = one ? &single : ush_selection_indices(ui->rs_queue_sel, &count);
    if (ipc == NULL || !mzt_queue_slice_current(mzt_ipc_get_state(ipc)) || count == 0U ||
        (one && (row < 0 || row >= ui->rs_queue_total))) {
        return;
    }
    mzt_rs_queue_cancel_action(ui);
    if (one) {
        const mzt_track *track = rs_queue_track_at(mzt_ipc_get_state(ipc), row);
        if (track != NULL && track->occurrence_id[0] != '\0') {
            rs_queue_track_action(ui, ipc, win, action, track);
            return;
        }
    }
    while (destination > 0 && ush_selection_contains(ui->rs_queue_sel, (size_t)(destination - 1))) --destination;
    if (destination >= 0 && rows[count - 1U] - rows[0] == count - 1U &&
        (size_t)destination >= rows[0] && (size_t)destination <= rows[count - 1U] + 1U) return;
    mzt_rs_queue_action *op = calloc(1U, sizeof(*op));
    if (op == NULL) return;
    ui->rs_queue_action = op;
    op->action = action;
    op->count = count;
    op->destination = destination;
    double now_ms = mzt_now_ms();
    op->deadline_ms = now_ms + 5000.0;
    op->rows = malloc(count * sizeof(*op->rows));
    if (destination >= 0 || action == CTX_Q_REMOVE || action == CTX_Q_CUT) {
        op->ids = calloc(count, sizeof(*op->ids));
    }
    if (action == CTX_Q_COPY || action == CTX_Q_CUT || action == CTX_TRACK_ADD_PLAYLIST) {
        op->paths = calloc(count, sizeof(*op->paths));
    }
    if (op->rows == NULL ||
        ((destination >= 0 || action == CTX_Q_REMOVE || action == CTX_Q_CUT) && op->ids == NULL) ||
        ((action == CTX_Q_COPY || action == CTX_Q_CUT || action == CTX_TRACK_ADD_PLAYLIST) && op->paths == NULL)) {
        mzt_rs_queue_cancel_action(ui);
        return;
    }
    memcpy(op->rows, rows, count * sizeof(*rows));
    mzt_rs_queue_step_action(ui, ipc, now_ms);
}

static void rs_queue_move_action(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                 mzt_ctx_action action) {
    size_t count;
    const size_t *rows = ush_selection_indices(ui->rs_queue_sel, &count);
    if (count == 0U) return;
    int first = (int)rows[0];
    int last = (int)rows[count - 1U];
    int destination = 0;
    if (action == CTX_Q_MOVE_BOTTOM) destination = ui->rs_queue_total;
    else if (action == CTX_Q_MOVE_AFTER_PLAYING) destination = st->current_index + 1;
    else if (action == CTX_Q_MOVE_UP) {
        if (first == 0) return;
        destination = first - 1;
    } else if (action == CTX_Q_MOVE_DOWN) {
        if (last >= ui->rs_queue_total - 1) return;
        destination = last + 2;
    }
    rs_queue_start_action(ui, ipc, NULL, action, -1, destination);
}

static int rs_queue_page_rows(const mzt_ui *ui) {
    return page_step(ui->rs_queue_vp.height, mzt_rs_queue_row_height(ui));
}

static bool rs_queue_handle_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod,
                                 mzt_ipc *ipc, SDL_Window *win) {
    if (!mzt_rs_queue_focused(ui) || mzt_has_any_overlay(ui)) return false;
    bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    bool ctrl = (mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    int delta;
    switch (key) {
    case SDLK_UP: delta = -1; break;
    case SDLK_DOWN: delta = 1; break;
    case SDLK_PAGEUP: delta = -rs_queue_page_rows(ui); break;
    case SDLK_PAGEDOWN: delta = rs_queue_page_rows(ui); break;
    case SDLK_HOME: delta = -INT_MAX; break;
    case SDLK_END: delta = INT_MAX; break;
    case SDLK_A:
        if (!ctrl || shift) return false;
        if (!mzt_queue_slice_current(mzt_ipc_get_state(ipc))) {
            return true;
        }
        rs_queue_end_drag(ui);
        mzt_rs_queue_cancel_action(ui);
        (void)ush_selection_select_all(ui->rs_queue_sel, (size_t)ui->rs_queue_total);
        if (ui->rs_queue_total > 0) rs_queue_keep_visible(ui, ipc, ui->rs_queue_total - 1);
        return true;
    case SDLK_RETURN:
    case SDLK_KP_ENTER: {
        rs_queue_end_drag(ui);
        int row = rs_queue_focus_row(ui);
        rs_queue_start_action(ui, ipc, win, (mod & SDL_KMOD_ALT) ? CTX_TRACK_PROPERTIES : CTX_Q_PLAY, row, -1);
        return true;
    }
    default:
        return false;
    }
    rs_queue_end_drag(ui);
    rs_queue_nav(ui, ipc, delta, shift);
    return true;
}

static mzt_psb_target panel_search_target_for_view(const mzt_ui *ui) {
    if (ui == NULL) return MZT_PSB_NONE;
    switch (ui->view) {
    case MZT_VIEW_LIBRARY:
        if (ui->lib_focus_panel == MZT_LP_ARTISTS) return MZT_PSB_LIB_ARTISTS;
        if (ui->lib_focus_panel == MZT_LP_ALBUMS) return MZT_PSB_LIB_ALBUMS;
        if (ui->lib_focus_panel == MZT_LP_QUEUE) return MZT_PSB_LIB_QUEUE;
        return MZT_PSB_LIB_TRACKS;
    case MZT_VIEW_QUEUE:
        return MZT_PSB_QUEUE;
    case MZT_VIEW_PLAYLISTS:
        return MZT_PSB_PLAYLISTS;
    case MZT_VIEW_FILES:
        return MZT_PSB_FILES;
    default:
        return MZT_PSB_NONE;
    }
}

static bool play_row_in_active_view(mzt_ui *ui, mzt_ipc *ipc, int row) {
    if (ui == NULL || ipc == NULL || row < 0) return false;
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (ui->view == MZT_VIEW_QUEUE) {
        const char *occ = NULL;
        for (int s = 0; s < ui->vis_row_count; ++s) {
            if (ui->vis_rows[s].global_index == row) {
                occ = ui->vis_rows[s].occurrence_id;
                break;
            }
        }
        if ((occ == NULL || occ[0] == '\0') && st != NULL) {
            const mzt_track *qt = mzt_ipc_queue_item_at(st, row);
            if (qt != NULL) occ = qt->occurrence_id;
        }
        return mzt_ipc_queue_jump(ipc, occ, row);
    }
    if (ui->view == MZT_VIEW_PLAYLISTS && st != NULL && st->conn == MZT_CONN_CONNECTED) {
        if (ui->selected_is_snapshot) {
            const char *skey = ui->selected_snapshot_key;
            if (skey[0] == '\0' && ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->snapshot_count) {
                skey = st->snapshots[ui->selected_playlist].key;
            }
            if (skey[0] != '\0') return mzt_ipc_snapshot_restore(ipc, skey, row);
        } else if (ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            const mzt_playlist_info *playlist = &st->playlists[ui->selected_playlist];
            bool loaded = playlist->core_id[0] != '\0'
                ? strcmp(st->loaded_playlist_core_id, playlist->core_id) == 0
                : st->loaded_playlist_id == playlist->id;
            if (!loaded || (size_t)row >= st->playlist_track_count) {
                mzt_ui_set_notice(ui, "Playlist item is still loading");
                return true;
            }
            const mzt_playlist_track *item = &st->playlist_tracks[mzt_playlist_source_row(ui, st, row)];
            if (!playlist_item_playable(item)) {
                mzt_ui_set_notice(ui, "This playlist item is missing or unresolved");
                return true;
            }
            return mzt_ipc_playlist_play(ipc, playlist->id, playlist->core_id, item->ordinal);
        }
    }
    if (ui->view == MZT_VIEW_FILES && row < ui->files_entry_count) {
        if (ui->files_restore_pending) return true;
        if (ui->files_entries[row].is_dir) {
            files_navigate_to(ui, st, ui->files_entries[row].full_path);
            return true;
        }
        if (!ui->files_entries[row].is_audio) return true;
        return mzt_ipc_play_file(ipc, ui->files_entries[row].full_path);
    }
    const char *path = resolve_row_path(ui, st, row);
    if (path != NULL && path[0] != '\0') {
        if (st != NULL && st->conn == MZT_CONN_DEMO) {
            for (size_t i = 0U; i < st->queue_count; ++i) {
                if (strcmp(st->queue_items[i].path, path) == 0) {
                    return mzt_ipc_queue_jump(ipc, st->queue_items[i].occurrence_id, (int)i);
                }
            }
        }
        return mzt_ipc_play_file(ipc, path);
    }
    return false;
}

void mzt_ui_activate_tab(mzt_ui *ui, const mzt_ipc_state *st, SDL_Window *win, mzt_view target) {
    if (target == MZT_VIEW_LIBRARY && ui->view == MZT_VIEW_LIBRARY) {
        ui->library_music_explorer = !ui->library_music_explorer;
        mzt_ui_persist_workspace_runtime(ui);
    } else if (target == MZT_VIEW_FILES && ui->view == MZT_VIEW_FILES) {
        files_toggle_side(ui, st);
    } else {
        mzt_ui_set_view(ui, target);
    }
    mzt_sel_clear(ui);
    set_lib_filter_focus(ui, -1, win);
    if (target == MZT_VIEW_SEARCH) mzt_search_take_keyboard(ui);
    mzt_ui_apply_text_entry(ui, win);
}

bool mzt_ui_target_row(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, int row, bool activate) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (mzt_has_any_overlay(ui) || row < 0 || row >= ui->last_table_total_rows) return false;
    if (ui->view == MZT_VIEW_QUEUE && !queue_view_current(ui, st)) return false;
    if (ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0]) {
        if (!mzt_observed_frame_current(ui, st)) return false;
        ui->player_focus = 0;
        ui->playlist_items_focused = true;
        mzt_sel_set_single(ui, row);
        ush_focus_modality_on_key(&ui->marquees.focus);
        return !activate || mzt_observed_play(ui, ipc, row);
    }
    if (ui->view == MZT_VIEW_PLAYLISTS) {
        if (!mzt_playlist_rows_current(ui, st) ||
            (ui->playlist_frame_serial && ui->playlist_frame_serial != st->playlist_tracks_serial)) return false;
        ui->playlist_items_focused = true;
    }
    if (ui->view == MZT_VIEW_LIBRARY) {
        ui->lib_focus_panel = MZT_LP_TRACKS;
        ui->lib_last_panel = 2;
    }
    ui->player_focus = 0;
    set_lib_filter_focus(ui, -1, win);
    mzt_sel_set_single(ui, row);
    ush_focus_modality_on_key(&ui->marquees.focus);
    if (activate) (void)play_row_in_active_view(ui, ipc, row);
    return true;
}

static void toggle_tracks_art_separate(mzt_ui *ui) {
    if (ui == NULL) return;
    if (ui->layout.tracks_art_mode == MZT_ART_INLINE) {
        ui->layout.tracks_art_mode = MZT_ART_BOTH;
    } else {
        ui->layout.tracks_art_mode = MZT_ART_INLINE;
    }
    int ci = mzt_col_table_find_kind(&ui->layout.track_cols, MZT_CK_COVER);
    if (ci >= 0) {
        ui->layout.track_cols.cols[ci].visible =
            (ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
    }
    mzt_layout_sync_cols_from_table(&ui->layout);
    mzt_ui_persist_workspace_runtime(ui);
}

static void toggle_tracks_art_inline(mzt_ui *ui) {
    if (ui == NULL) return;
    if (ui->layout.tracks_art_mode == MZT_ART_SEPARATE) {
        ui->layout.tracks_art_mode = MZT_ART_BOTH;
    } else {
        ui->layout.tracks_art_mode = MZT_ART_SEPARATE;
    }
    int ci = mzt_col_table_find_kind(&ui->layout.track_cols, MZT_CK_COVER);
    if (ci >= 0) {
        ui->layout.track_cols.cols[ci].visible =
            (ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH);
    }
    mzt_layout_sync_cols_from_table(&ui->layout);
    mzt_ui_persist_workspace_runtime(ui);
}

static void source_unavailable(mzt_ui *ui) {
    mzt_ui_set_notice(ui, "Track source unavailable or changed");
}

static bool same_source(const mzt_local_source *a, const mzt_local_source *b) {
    return !strcmp(a->file, b->file) && !strcmp(a->version, b->version) &&
           !strcmp(a->album, b->album) && !strcmp(a->track, b->track);
}

static bool same_entity(const mzt_entity_link *a, const mzt_entity_link *b) {
    return !strcmp(a->session.extension_id, b->session.extension_id) &&
           !strcmp(a->session.connection_id, b->session.connection_id) &&
           a->session.connection_generation == b->session.connection_generation &&
           a->session.process_generation == b->session.process_generation &&
           !strcmp(a->destination, b->destination) && !strcmp(a->service, b->service) &&
           !strcmp(a->item, b->item) && !strcmp(a->key, b->key) && !strcmp(a->kind, b->kind);
}

static void cancel_source_lookup(mzt_ui *ui, mzt_ipc *ipc) {
    ui->locate_serial = 0;
    ui->locate_loading = false;
    mzt_ipc_cancel_track_link(ipc);
}

/* FNV-1a. An occurrence names one queue row for as long as the row exists. */
static uint64_t occurrence_hash(const char *occ) {
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)occ; *p != '\0'; ++p) {
        hash = (hash ^ *p) * UINT64_C(1099511628211);
    }
    return hash;
}

static bool lookup_row(const mzt_ui *ui, const char *occ, const mzt_local_source *source) {
    return occ[0] != '\0' && occurrence_hash(occ) == ui->locate_queue_row &&
           strcmp(source->file, ui->locate_source.file) == 0 &&
           strcmp(source->version, ui->locate_source.version) == 0;
}

/* Edits elsewhere in the queue leave a lookup alone. */
static bool lookup_row_kept(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (lookup_row(ui, st->current_occurrence_id, &st->current_navigation.source)) return true;
    for (size_t i = 0U; i < st->queue_count; ++i) {
        const mzt_track *track = &st->queue_items[i];
        if (!track->missing && lookup_row(ui, track->occurrence_id, &track->navigation.source)) return true;
    }
    return false;
}

/* Keep the original view until the file has a unique, current catalogue placement. */
static void locate_source(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                          const mzt_track_navigation *nav, const char *occ, const char *ext,
                          const char *account, bool queue) {
    cancel_source_lookup(ui, ipc);
    if (!st || st->conn != MZT_CONN_CONNECTED || !nav || (queue && !occ[0])) {
        source_unavailable(ui);
        return;
    }
    if (ext[0] || account[0] || nav->album.key[0]) {
        const mzt_entity_link *link = &nav->album;
        if (!queue || !link->key[0] || !link->session.connection_id[0] ||
            !link->session.connection_generation || !link->session.process_generation ||
            (ext[0] && strcmp(ext, link->session.extension_id)) ||
            (account[0] && strcmp(account, link->session.connection_id)) ||
            !mzt_ipc_open_track_entity(ipc, occ, true, link)) source_unavailable(ui);
        return;
    }
    const mzt_local_source *source = &nav->source;
    char file[800], album[1200], args[2200];
    if (!source->file[0] || !mzt_json_quote(source->file, file, sizeof(file)) ||
        !mzt_json_quote(source->album, album, sizeof(album))) {
        source_unavailable(ui);
        return;
    }
    snprintf(args, sizeof(args), "{\"source_file\":%s,\"albums\":[%s],\"limit\":2}",
             file, source->album[0] ? album : "");
    if (!mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_TRACK_SOURCE, "library-tracks", args)) {
        source_unavailable(ui);
        return;
    }
    ui->locate_source = *source;
    ui->locate_serial = st->workflows[MZT_WORKFLOW_TRACK_SOURCE].serial;
    ui->locate_connection = st->connection_generation;
    ui->locate_library_rev = st->library_push_rev;
    ui->locate_queue_row = queue ? occurrence_hash(occ) : 0U;
    ui->locate_queue_rev = st->queue_slice_revision;
    ui->locate_queue = queue;
}

void mzt_sync_track_source(mzt_ui *ui, const mzt_ipc_state *st) {
    if (!ui->locate_serial && !ui->locate_loading) return;
    const bool same_library = ui->locate_connection == st->connection_generation &&
                              ui->locate_library_rev == st->library_push_rev;
    /* The rows of a new queue revision arrive after its number. */
    if (same_library && ui->locate_queue && st->queue_slice_revision != st->queue_revision) return;
    /* Another page of the same revision cannot remove the row. */
    const bool same_queue = !ui->locate_queue || ui->locate_queue_rev == st->queue_revision ||
                            lookup_row_kept(ui, st);
    if (same_queue) ui->locate_queue_rev = st->queue_revision;
    if (!same_library || !same_queue) {
        ui->locate_serial = 0;
        ui->locate_loading = false;
        source_unavailable(ui);
        return;
    }
    if (ui->locate_serial) {
        if (mzt_has_any_overlay(ui) || mzt_ui_text_entry_in_progress(ui)) return;
        const mzt_workflow_reply *reply = &st->workflows[MZT_WORKFLOW_TRACK_SOURCE];
        if (reply->pending) return;
        bool current = reply->serial == ui->locate_serial;
        ui->locate_serial = 0;
        const mzt_json *rows = mzt_json_get(reply->data, "tracks");
        const mzt_json *row = mzt_json_at(rows, 0);
        mzt_local_source source;
        if (!current || !mzt_json_bool(mzt_json_get(reply->data, "ok"), false) ||
            mzt_json_i64(mzt_json_get(reply->data, "total_count"), -1) != 1 ||
            mzt_json_len(rows) != 1 || !mzt_ipc_local_source(row, &source) || !source.album[0] ||
            strcmp(ui->locate_source.file, source.file) || strcmp(ui->locate_source.version, source.version) ||
            (ui->locate_source.album[0] && !same_source(&ui->locate_source, &source))) {
            source_unavailable(ui);
            return;
        }
        mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        ui->library_music_explorer = false;
        ui->selected_facet[0] = '\0';
        mzt_album_mark_clear(ui);
        (void)p6_text_input_set_text(&ui->filter_albums_input, "");
        (void)p6_text_input_set_text(&ui->filter_tracks_input, "");
        cat_copy(ui->selected_album, sizeof(ui->selected_album), mzt_json_str(mzt_json_get(row, "album"), ""));
        cat_copy(ui->selected_album_key, sizeof(ui->selected_album_key), source.album);
        ui->lib_focus_panel = MZT_LP_TRACKS;
        ui->library_scroll_y = 0.0;
        mzt_smooth_cancel(&ui->list_smooth);
        mzt_sel_clear(ui);
        ui->cat_cache_valid = false;
        ui->live_lib_init_requested = false;
        ui->locate_source = source;
        ui->locate_loading = true;
        return;
    }

    if (ui->view != MZT_VIEW_LIBRARY || strcmp(ui->selected_album_key, ui->locate_source.album) ||
        ui->selected_row >= 0 || ui->lib_focus_panel != MZT_LP_TRACKS) {
        ui->locate_loading = false;
        return;
    }
    if (st->lib_tracks_loading) return;
    ui->locate_loading = false;
    int found = -1;
    if (st->lib_tracks_loaded && !st->read_failures[MZT_READ_SCOPE_TRACKS].failed_request &&
        st->lib_track_count == (size_t)st->lib_track_total) {
        for (size_t i = 0; i < st->lib_track_count; ++i) {
            const mzt_track *track = &st->lib_tracks[i];
            if (!same_source(&track->navigation.source, &ui->locate_source)) continue;
            if (track->missing || found >= 0) {
                source_unavailable(ui);
                return;
            }
            found = (int)i;
        }
    }
    if (found < 0) {
        source_unavailable(ui);
        return;
    }
    mzt_sel_set_single(ui, found);
    ui->library_scroll_y = (double)found * mzt_ui_current_row_height(ui);
}

static void locate_playing(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st) {
    if (!mzt_ipc_has_active_track(st)) {
        cancel_source_lookup(ui, ipc);
        mzt_ui_set_notice(ui, "No playing track");
        return;
    }
    locate_source(ui, ipc, st, &st->current_navigation, st->current_occurrence_id,
                  st->current_ext_id, st->current_ext_connection_id, true);
}

static void locate_highlight(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st) {
    bool sidebar = mzt_rs_queue_focused(ui);
    bool queue = sidebar || ui->view == MZT_VIEW_QUEUE;
    int row = sidebar ? rs_queue_focus_row(ui) : ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    if (ui->view == MZT_VIEW_HISTORY) {
        size_t focus;
        row = ui->history_subtab == 0 && ush_selection_focus(ui->history_view.selection, &focus) ? (int)focus : -1;
    } else if (ui->view == MZT_VIEW_EXTENSIONS) {
        row = mzt_ext_sel_focus(ui);
    } else if ((ui->view == MZT_VIEW_LIBRARY && !sidebar && ui->lib_focus_panel != MZT_LP_TRACKS) ||
               (ui->view == MZT_VIEW_PLAYLISTS && !ui->playlist_items_focused) ||
               (ui->view == MZT_VIEW_FILES && (row >= ui->files_entry_count ||
                (row >= 0 && ui->files_entries[row].is_dir)))) {
        row = -1;
    }
    if (row < 0) {
        cancel_source_lookup(ui, ipc);
        mzt_ui_set_notice(ui, "Select a track to find at its source");
        return;
    }
    const mzt_track *track = NULL;
    if (st && st->conn == MZT_CONN_CONNECTED) {
        if (queue && st->queue_slice_revision == st->queue_revision) {
            track = mzt_ipc_queue_item_at(st, row);
            if (track && (track->index != row || !track->occurrence_id[0])) track = NULL;
        } else if (ui->view == MZT_VIEW_SEARCH && !ui->live_search_dirty && !st->search_pending &&
                   !strcmp(st->search_query, p6_text_input_text(&ui->search_input)) &&
                   (size_t)row < st->search_hit_count) {
            track = &st->search_hits[row].track;
        } else if (ui->view == MZT_VIEW_PLAYLISTS && mzt_playlist_rows_current(ui, st)) {
            if (ui->selected_is_snapshot && (size_t)row < st->snapshot_track_count)
                track = &st->snapshot_tracks[row];
            else if (!ui->selected_is_snapshot) {
                const mzt_playlist_track *item = active_playlist_track(ui, st, row);
                if (item && playlist_item_playable(item)) track = &item->track;
            }
        } else if (ui->view == MZT_VIEW_LIBRARY && !sidebar && !ui->library_music_explorer &&
                   !st->lib_tracks_loading && row < ui->catalog.filtered_count) {
            int idx = ui->catalog.filtered_indices[row];
            if (idx >= 0 && (size_t)idx < st->lib_track_count) track = &st->lib_tracks[idx];
        } else if (ui->view == MZT_VIEW_FILES && row < ui->files_entry_count) {
            const mzt_file_entry *entry = &ui->files_entries[row];
            if (entry->is_audio && files_row_path(ui, st, row) && entry->source.file[0]) {
                const mzt_track_navigation nav = {.source = entry->source};
                locate_source(ui, ipc, st, &nav, "", "", "", false);
                return;
            }
        } else if (ui->view == MZT_VIEW_HISTORY && mzt_history_rows_current(ui, &ui->history_view, st) &&
                   (size_t)row < st->history_count) {
            track = &st->history_rows[row].track;
        }
    }
    const mzt_visible_row_meta *rows = sidebar ? ui->vis_rs_rows : ui->vis_rows;
    int count = sidebar ? ui->vis_rs_row_count : ui->vis_row_count;
    if (ui->view == MZT_VIEW_HISTORY) count = 0;
    for (int i = 0; track && i < count; ++i) {
        if (rows[i].global_index != row) continue;
        if (strcmp(rows[i].path, track->path) || strcmp(rows[i].ext_connection_id, track->ext_connection_id) ||
            (queue && strcmp(rows[i].occurrence_id, track->occurrence_id))) track = NULL;
        break;
    }
    if (!track || track->missing) {
        cancel_source_lookup(ui, ipc);
        source_unavailable(ui);
        return;
    }
    locate_source(ui, ipc, st, &track->navigation, track->occurrence_id,
                  track->ext_id, track->ext_connection_id, queue);
}

static void lookup_track_flags(const mzt_ipc_state *st, const char *path,
                               bool *out_never_radio, bool *out_no_learn) {
    if (out_never_radio != NULL) *out_never_radio = false;
    if (out_no_learn != NULL) *out_no_learn = false;
    if (st == NULL || path == NULL || path[0] == '\0') return;
    for (size_t i = 0U; i < st->lib_track_count; ++i) {
        if (strcmp(st->lib_tracks[i].path, path) == 0) {
            if (out_never_radio != NULL) *out_never_radio = st->lib_tracks[i].never_radio;
            if (out_no_learn != NULL) *out_no_learn = st->lib_tracks[i].no_learn;
            return;
        }
    }
    for (size_t i = 0U; i < st->queue_count; ++i) {
        if (strcmp(st->queue_items[i].path, path) == 0) {
            if (out_never_radio != NULL) *out_never_radio = st->queue_items[i].never_radio;
            if (out_no_learn != NULL) *out_no_learn = st->queue_items[i].no_learn;
            return;
        }
    }
    for (size_t i = 0U; i < st->search_hit_count; ++i) {
        if (strcmp(st->search_hits[i].track.path, path) == 0) {
            if (out_never_radio != NULL) *out_never_radio = st->search_hits[i].track.never_radio;
            if (out_no_learn != NULL) *out_no_learn = st->search_hits[i].track.no_learn;
            return;
        }
    }
    for (size_t i = 0U; i < st->playlist_track_count; ++i) {
        if (strcmp(st->playlist_tracks[i].track.path, path) == 0) {
            if (out_never_radio != NULL) *out_never_radio = st->playlist_tracks[i].track.never_radio;
            if (out_no_learn != NULL) *out_no_learn = st->playlist_tracks[i].track.no_learn;
            return;
        }
    }
    for (size_t i = 0U; i < st->snapshot_track_count; ++i) {
        if (strcmp(st->snapshot_tracks[i].path, path) == 0) {
            if (out_never_radio != NULL) *out_never_radio = st->snapshot_tracks[i].never_radio;
            if (out_no_learn != NULL) *out_no_learn = st->snapshot_tracks[i].no_learn;
            return;
        }
    }
}

static void scroll_by_rows(mzt_ui *ui, mzt_ipc *ipc, double delta_rows) {
    int rh = (ui->view == MZT_VIEW_SEARCH) ? mzt_ui_current_search_card_height(ui) : mzt_ui_current_row_height(ui);
    double delta_px = delta_rows * (double)rh;
    if (ui->view == MZT_VIEW_LIBRARY) {
        gishur_box asb = {0};
        if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &asb) &&
            mzt_point_in_box(ui->mouse_x, ui->mouse_y, &asb)) {
            int frh = ui->layout.artists_row_height >= 18 ? ui->layout.artists_row_height : 18;
            ui->facet_scroll_y += delta_rows * (double)frh;
            if (ui->facet_scroll_y < 0.0) ui->facet_scroll_y = 0.0;
            if (ui->facet_scroll_y > ui->last_facet_max_scroll) ui->facet_scroll_y = ui->last_facet_max_scroll;
            return;
        }
        ui->library_scroll_y += delta_px;
        if (ui->library_scroll_y < 0.0) ui->library_scroll_y = 0.0;
        if (ui->library_scroll_y > ui->last_list_max_scroll) ui->library_scroll_y = ui->last_list_max_scroll;
    } else if (ui->view == MZT_VIEW_QUEUE) {
        ui->queue_scroll_y += delta_px;
        if (ui->queue_scroll_y < 0.0) ui->queue_scroll_y = 0.0;
        if (ui->queue_scroll_y > ui->last_list_max_scroll) ui->queue_scroll_y = ui->last_list_max_scroll;
        maybe_fetch_queue_slice(ui, ipc);
    } else if (ui->view == MZT_VIEW_SEARCH) {
        ui->search_scroll_y += delta_px;
        if (ui->search_scroll_y < 0.0) ui->search_scroll_y = 0.0;
        if (ui->search_scroll_y > ui->last_list_max_scroll) ui->search_scroll_y = ui->last_list_max_scroll;
    } else if (ui->view == MZT_VIEW_EXTENSIONS) {
        ui->ext_scroll_y += delta_px;
        if (ui->ext_scroll_y < 0.0) ui->ext_scroll_y = 0.0;
        if (ui->ext_scroll_y > ui->last_ext_max_scroll) ui->ext_scroll_y = ui->last_ext_max_scroll;
    } else {
        double *scroll = mzt_table_scroll_ref(ui);
        *scroll = fmin(fmax(0.0, *scroll + delta_px), ui->last_list_max_scroll);
    }
}

static void set_search_focus(mzt_ui *ui, bool focus, SDL_Window *win) {
    if (ui == NULL) return;
    if (focus) {
        mzt_blur_all_text_inputs(ui);
        p6_text_input_set_focused(&ui->search_input, true, (uint64_t)mzt_now_ms());
    } else {
        p6_text_input_set_focused(&ui->search_input, false, 0ULL);
    }
    mzt_sync_text_input_mode(ui, win);
}

static void set_ext_search_focus(mzt_ui *ui, bool focus, SDL_Window *win) {
    if (ui == NULL) return;
    double now = mzt_now_ms();
    if (focus) {
        ui->ext_search_open = true;
        mzt_blur_all_text_inputs(ui);
        p6_text_input_set_focused(&ui->ext_search_input, true, (uint64_t)now);
    } else {
        p6_text_input_set_focused(&ui->ext_search_input, false, 0ULL);
    }
    mzt_ext_search_sync_target(ui, ui->ext_search_open || focus ||
                               p6_text_input_text(&ui->ext_search_input)[0] != '\0', now);
    mzt_sync_text_input_mode(ui, win);
}

static void ext_secure_zero_local(void *ptr, size_t n) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (n-- > 0U) *p++ = 0U;
}

static void ext_select_destination(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                   const char *ext_id, int dest_idx, const char *dest_id) {
    if (ui == NULL) return;
    const mzt_ext_info *target_ext = NULL;
    if (st != NULL) {
        if (ext_id != NULL && ext_id[0] != '\0') {
            for (size_t i = 0U; i < st->extension_count; ++i) {
                if (strcmp(st->extensions[i].id, ext_id) == 0) {
                    target_ext = &st->extensions[i];
                    break;
                }
            }
        }
        if (target_ext == NULL) target_ext = mzt_pick_browsable_ext(st);
    }
    int resolved_idx = dest_idx;
    const char *resolved_dest = (dest_id != NULL && dest_id[0] != '\0') ? dest_id : "home";
    if (target_ext != NULL && target_ext->destination_count > 0) {
        if (dest_id != NULL && dest_id[0] != '\0') {
            int found = mzt_ext_find_dest_index(target_ext, dest_id);
            if (found >= 0) resolved_idx = found;
        }
        if (resolved_idx < 0 || resolved_idx >= target_ext->destination_count) resolved_idx = 0;
        if (dest_id == NULL || dest_id[0] == '\0') {
            resolved_dest = target_ext->destinations[resolved_idx].id;
        }
    } else if (resolved_idx < 0) {
        resolved_idx = 0;
    }

    const char *id = target_ext != NULL ? target_ext->id : (ext_id != NULL ? ext_id : "");
    mzt_ext_visit_destination(ui, ipc, st, id, resolved_idx, resolved_dest, dest_id == NULL || dest_id[0] == '\0');
}

static bool ext_item_is_collection_class(const mzt_ext_item *it) {
    if (it == NULL) return false;
    return strcasecmp(it->kind, "playlist") == 0 ||
           strcasecmp(it->kind, "mix") == 0 ||
           strcasecmp(it->item_type, "playlist") == 0 ||
           strcasecmp(it->item_type, "mix") == 0;
}

static const char *queue_play_alt_mode(const mzt_ipc_state *st, bool is_collection) {
    if (is_collection) {
        bool is_append = (st != NULL && strcasecmp(st->queue_play_collections, "append") == 0);
        return is_append ? "replace" : "append";
    }
    bool is_replace = (st != NULL && strcasecmp(st->queue_play_items, "replace") == 0);
    return is_replace ? "append" : "replace";
}

static const char *queue_play_alt_label(const mzt_ipc_state *st, const char *base, bool is_collection) {
    const char *alt = queue_play_alt_mode(st, is_collection);
    bool replace = (strcmp(alt, "replace") == 0);
    if (strcmp(base, "Play Album") == 0) {
        return replace ? "Play Album (replace queue)" : "Play Album (append to queue)";
    }
    return replace ? "Play (replace queue)" : "Play (append to queue)";
}

static bool ext_play_loaded_tracks_from_ex(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                           int clicked_item_idx, const char *placement) {
    if (ui == NULL || ipc == NULL || st == NULL || !st->ext_route_open || st->ext_item_count == 0U) {
        return false;
    }
    int *rows = (int *)malloc(st->ext_item_count * sizeof(*rows));
    if (rows == NULL) return false;
    size_t count = 0U;
    int start_idx = 0;
    bool found_start = false;
    if (ui->ext_vis_order_count > 0 &&
        ((st->ext_in_detail && !st->ext_detail_has_shelves) ||
         (!st->ext_in_detail && strcasecmp(st->ext_destination, "liked") == 0))) {
        for (int i = 0; i < ui->ext_vis_order_count; ++i) {
            int ri = ui->ext_vis_order[i];
            if (ri < 0 || (size_t)ri >= st->ext_item_count) continue;
            if (!st->ext_items[ri].playable || mzt_catalogue_saved_row(st, (size_t)ri)) continue;
            if (ri == clicked_item_idx) {
                start_idx = (int)count;
                found_start = true;
            }
            if (count < st->ext_item_count) {
                rows[count++] = st->ext_items[ri].row_index >= 0 ? st->ext_items[ri].row_index : ri;
            }
        }
    }
    if (count == 0U) {
        for (size_t i = 0U; i < st->ext_item_count; ++i) {
            if (!st->ext_items[i].playable || mzt_catalogue_saved_row(st, i)) continue;
            if ((int)i == clicked_item_idx) {
                start_idx = (int)count;
                found_start = true;
            }
            rows[count++] = st->ext_items[i].row_index >= 0 ? st->ext_items[i].row_index : (int)i;
        }
    }
    if (clicked_item_idx >= 0 && !found_start) count = 0;
    bool ok = false;
    if (count > 0U) {
        ok = mzt_ipc_ext_catalogue_direct_action_rows_ex(ipc, "play_now", rows, count,
                                                         st->ext_in_detail, start_idx, true, placement);
    }
    free(rows);
    return ok;
}

static bool ext_play_loaded_tracks_from(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                        int clicked_item_idx) {
    return ext_play_loaded_tracks_from_ex(ui, ipc, st, clicked_item_idx, NULL);
}

static bool ext_check_before_action(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, int row) {
    if (ui->ext_item_keys_rev != st->ext_items_rev || ui->ext_item_keys_content != st->ext_content_id) {
        mzt_ui_set_notice(ui, "Catalogue changed. Select the item again.");
        return true;
    }
    if (!mzt_catalogue_saved_row(st, (size_t)row)) return false;
    if (mzt_ipc_catalogue_check_row(ipc, (size_t)row)) {
        mzt_ui_set_notice(ui, "Checking saved tracks. Select a confirmed track to play.");
    } else {
        mzt_ui_set_notice(ui, "Saved item only. Wait for confirmation or retry the refresh.");
    }
    return true;
}

static void ext_trigger_quick_play_ex(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                      int item_idx, const char *placement) {
    if (ui == NULL) return;
    if (st == NULL || item_idx < 0 || (size_t)item_idx >= st->ext_item_count) {
        mzt_ui_set_notice(ui, "Playing item");
        return;
    }
    if (ext_check_before_action(ui, ipc, st, item_idx)) return;
    const mzt_ext_item *it = &st->ext_items[item_idx];
    if (it->playable) {
        if (ipc != NULL && st->ext_route_open) {
            if ((st->ext_in_detail && !st->ext_detail_has_shelves &&
                 ext_item_is_collection_class(&st->ext_detail_root)) ||
                (!st->ext_in_detail && strcmp(st->ext_destination, "liked") == 0)) {
                if (ext_play_loaded_tracks_from_ex(ui, ipc, st, item_idx, placement)) {
                    mzt_ui_set_notice(ui, "Playing item");
                    return;
                }
            }
            (void)mzt_ipc_ext_catalogue_direct_action_item_ex(ipc, "play_now", it, st->ext_in_detail, placement);
        }
        mzt_ui_set_notice(ui, "Playing item");
        return;
    }
    if (mzt_ext_item_is_playable_collection(it)) {
        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
        if (aext == NULL || mzt_ext_has_catalogue_action(aext, "play-collection")) {
            if (ipc != NULL && st->ext_route_open) {
                (void)mzt_ipc_ext_catalogue_direct_action_item_ex(ipc, "play-collection", it,
                                                                  st->ext_in_detail, placement);
            }
            mzt_ui_set_notice(ui, "Playing collection");
        }
    }
}

static void ext_trigger_quick_play(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, int item_idx) {
    ext_trigger_quick_play_ex(ui, ipc, st, item_idx, NULL);
}

static void ext_trigger_detail_primary_fallback(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st) {
    if (ui == NULL || st == NULL || !st->ext_in_detail) return;
    if (!st->ext_detail_has_shelves && ext_play_loaded_tracks_from(ui, ipc, st, -1)) {
        mzt_ui_set_notice(ui, "Playing collection");
        return;
    }
    if (ipc != NULL && st->ext_route_open) {
        if (st->ext_detail_root.playable) {
            (void)mzt_ipc_ext_catalogue_direct_action_root(ipc, "play_now");
            mzt_ui_set_notice(ui, "Playing item");
        } else if (mzt_ext_item_is_playable_collection(&st->ext_detail_root)) {
            (void)mzt_ipc_ext_catalogue_direct_action_root(ipc, "play-collection");
            mzt_ui_set_notice(ui, "Playing collection");
        }
    }
}

static void ext_invoke_component_action(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                        const mzt_ext_comp_action *act) {
    if (ui == NULL || act == NULL) return;
    if (strcmp(act->action, "open_destination") == 0 || strcmp(act->action, "open-destination") == 0) {
        if (act->target[0] != '\0') {
            ext_select_destination(ui, ipc, st, NULL, -1, act->target);
        }
        return;
    }
    if (strcmp(act->action, "search") == 0) {
        if (act->target[0] != '\0') {
            mzt_ext_visit_search(ui, ipc, st, act->target);
        }
        return;
    }
    if (ipc != NULL && st != NULL && st->ext_route_open) {
        /* Qt fast-path (ExtensionCatalogueView.cpp:3307-3332): instant play from loaded tracks. */
        if (st->ext_in_detail && !st->ext_detail_has_shelves && st->ext_item_count > 0U &&
            strcmp(act->action, "invoke") == 0 && strcmp(act->target, "play-collection") == 0) {
            if (ext_play_loaded_tracks_from(ui, ipc, st, -1)) {
                mzt_ui_set_notice(ui, "Playing collection");
                return;
            }
        }
        if (act->action[0] != '\0' &&
            (strcmp(act->action, "play_now") == 0 || strcmp(act->action, "play_next") == 0 ||
             strcmp(act->action, "enqueue") == 0 || strcmp(act->action, "start-radio") == 0 ||
             strcmp(act->action, "play-collection") == 0 ||
             strcmp(act->action, "play-collection-next") == 0 ||
             strcmp(act->action, "enqueue-collection") == 0)) {
            if (st->ext_in_detail && st->ext_has_detail_root) {
                (void)mzt_ipc_ext_catalogue_direct_action_root(ipc, act->action);
            } else if (act->action_row >= 0 && (size_t)act->action_row < st->ext_item_count) {
                (void)mzt_ipc_ext_catalogue_direct_action_item(ipc, act->action,
                                                               &st->ext_items[act->action_row],
                                                               st->ext_in_detail);
            } else {
                (void)mzt_ipc_ext_catalogue_direct_action(ipc, act->action,
                                                          act->action_row >= 0 ? act->action_row : 0,
                                                          st->ext_in_detail);
            }
            return;
        }
        /* Match ExtensionCatalogueView.cpp:4625-4626:
         * action_row < 0 -> empty subject ref;
         * action_row >= 0 -> detail root in detail view, else ext_items[action_row]. */
        const mzt_ext_item *ref_it = NULL;
        if (act->action_row >= 0) {
            if (st->ext_in_detail && st->ext_has_detail_root) {
                ref_it = &st->ext_detail_root;
            } else if (!st->ext_in_detail && (size_t)act->action_row < st->ext_item_count) {
                ref_it = &st->ext_items[act->action_row];
            }
        }
        uint64_t ser = act->serial != 0ULL ? act->serial
                     : (st->ext_in_detail ? st->ext_detail_serial : st->ext_page_serial);
        (void)mzt_ipc_ext_catalogue_action(ipc, st->ext_in_detail, ser, act->action_index,
                                           ref_it != NULL ? ref_it->service : NULL,
                                           ref_it != NULL ? ref_it->item_type : NULL,
                                           ref_it != NULL ? ref_it->key : NULL);
    }
}

static void focus_auth_sheet_input(mzt_ui *ui, int which, SDL_Window *win) {
    if (ui == NULL) return;
    p6_password_set_focused(&ui->auth_password, which == 0);
    p6_toggle_set_focused(&ui->auth_reveal_toggle, false);
    p6_text_input_set_focused(&ui->ext_install_input, which == 1, which == 1 ? (uint64_t)mzt_now_ms() : 0ULL);
    p6_text_input_set_focused(&ui->ext_signin_text_input, which == 2, which == 2 ? (uint64_t)mzt_now_ms() : 0ULL);
    p6_text_input_set_focused(&ui->ext_prefs_input, which == 3, which == 3 ? (uint64_t)mzt_now_ms() : 0ULL);
    if (which != 3) {
        ui->ext_mgr_prefs_focus_field = -1;
        ui->ext_mgr_prefs_focus_edited = false;
    }
    mzt_sync_text_input_mode(ui, win);
}

static bool ext_mgr_prefs_busy(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL || st == NULL) return true;
    return st->ext_settings.loading || (st->ext_settings.saving && ui->ext_mgr_prefs_inflight_reset);
}

static void ext_mgr_prefs_revert_field(mzt_ui *ui, const mzt_ipc_state *st, int idx) {
    if (ui == NULL || st == NULL || !st->ext_settings.loaded) return;
    if (idx < 0 || idx >= st->ext_settings.field_count || idx >= ui->ext_mgr_prefs_field_count) return;
    const mzt_ext_setting_field *f = &st->ext_settings.fields[idx];
    const mzt_ext_setting_value *v = &st->ext_settings.values[idx];
    mzt_ext_pref_draft_val *dv = &ui->ext_mgr_prefs_draft[idx];
    dv->err[0] = '\0';
    if (f->type == MZT_EXT_SETTING_BOOL) {
        dv->b = v->b;
    } else if (f->type == MZT_EXT_SETTING_CHOICE) {
        int ci = mzt_ext_settings_find_choice(f, v->s);
        dv->choice_idx = ci >= 0 ? ci : 0;
    } else if (f->type == MZT_EXT_SETTING_INT) {
        snprintf(dv->text, sizeof(dv->text), "%lld", (long long)v->i);
    } else if (f->type == MZT_EXT_SETTING_TEXT) {
        cat_copy(dv->text, sizeof(dv->text), v->s);
    }
}

static void ext_mgr_prefs_sync_active_input(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL || st == NULL) return;
    int idx = ui->ext_mgr_prefs_focus_field;
    if (idx < 0 || idx >= ui->ext_mgr_prefs_field_count || idx >= st->ext_settings.field_count) return;
    cat_copy(ui->ext_mgr_prefs_draft[idx].text, sizeof(ui->ext_mgr_prefs_draft[idx].text),
             p6_text_input_text(&ui->ext_prefs_input));
    (void)mzt_ext_mgr_prefs_validate_field(ui, st, idx);
    mzt_ext_mgr_prefs_recompute_dirty(ui, st);
}

static void ext_mgr_prefs_revert_active_input(mzt_ui *ui, const mzt_ipc_state *st, SDL_Window *win) {
    if (ui == NULL) return;
    int idx = ui->ext_mgr_prefs_focus_field;
    if (st != NULL && idx >= 0 && idx < ui->ext_mgr_prefs_field_count && idx < st->ext_settings.field_count) {
        ext_mgr_prefs_revert_field(ui, st, idx);
        if (ui->ext_mgr_prefs_notice_is_error) {
            ui->ext_mgr_prefs_notice[0] = '\0';
            ui->ext_mgr_prefs_notice_is_error = false;
        }
    }
    focus_auth_sheet_input(ui, -1, win);
    mzt_ext_mgr_prefs_recompute_dirty(ui, st);
}

static bool ext_mgr_prefs_build_value(const mzt_ext_setting_field *f, const mzt_ext_pref_draft_val *dv,
                                      mzt_ext_setting_value *out) {
    memset(out, 0, sizeof(*out));
    out->type = f->type;
    if (f->type == MZT_EXT_SETTING_BOOL) {
        out->b = dv->b;
        return true;
    }
    if (f->type == MZT_EXT_SETTING_CHOICE) {
        if (dv->choice_idx < 0 || dv->choice_idx >= f->option_count) return false;
        cat_copy(out->s, sizeof(out->s), f->options[dv->choice_idx].id);
        return true;
    }
    if (f->type == MZT_EXT_SETTING_INT) {
        int64_t parsed = 0;
        if (!mzt_ext_settings_validate_int_str(f, dv->text, &parsed, NULL, 0U)) return false;
        out->i = parsed;
        return true;
    }
    if (f->type == MZT_EXT_SETTING_TEXT) {
        if (!mzt_ext_settings_validate_text(f, dv->text, NULL, 0U)) return false;
        cat_copy(out->s, sizeof(out->s), dv->text);
        return true;
    }
    return false;
}

static bool ext_mgr_prefs_send_fields(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                      uint32_t new_mask, uint32_t text_mask) {
    if (ui == NULL || ipc == NULL || st == NULL || st->extension_count == 0U || new_mask == 0U) return false;
    int sel_idx = ui->ext_mgr_selected;
    if (sel_idx < 0 || (size_t)sel_idx >= st->extension_count) sel_idx = 0;
    const mzt_ext_info *sel = &st->extensions[sel_idx];
    const mzt_ext_settings_state *es = &st->ext_settings;
    if (!mzt_ext_mgr_has_declared_prefs(st, sel) || ext_mgr_prefs_busy(ui, st)) return false;

    int fc = es->field_count;
    if (fc > ui->ext_mgr_prefs_field_count) fc = ui->ext_mgr_prefs_field_count;
    uint32_t prev_mask = ui->ext_mgr_prefs_inflight_reset ? 0U : ui->ext_mgr_prefs_inflight_mask;
    uint32_t req_mask = new_mask | prev_mask;
    const char *keys[MZT_EXT_SETTINGS_MAX_FIELDS];
    mzt_ext_setting_value vals[MZT_EXT_SETTINGS_MAX_FIELDS];
    int count = 0;
    uint32_t sent_mask = 0U;

    for (int i = 0; i < fc; ++i) {
        uint32_t bit = UINT32_C(1) << (unsigned)i;
        if ((req_mask & bit) == 0U) continue;
        if (!ext_mgr_prefs_build_value(&es->fields[i], &ui->ext_mgr_prefs_draft[i], &vals[count])) continue;
        keys[count] = es->fields[i].key;
        sent_mask |= bit;
        count++;
    }
    if (count <= 0) return false;

    if (mzt_ipc_ext_settings_set(ipc, es->extension_id, keys, vals, count)) {
        ui->ext_mgr_prefs_inflight_mask = sent_mask;
        ui->ext_mgr_prefs_inflight_text_mask =
            ((ui->ext_mgr_prefs_inflight_text_mask & ~new_mask) | text_mask) & sent_mask;
        ui->ext_mgr_prefs_inflight_reset = false;
        snprintf(ui->ext_mgr_prefs_notice, sizeof(ui->ext_mgr_prefs_notice), "Saving preferences...");
        ui->ext_mgr_prefs_notice_is_error = false;
        mzt_ext_mgr_prefs_recompute_dirty(ui, st);
        return true;
    }

    for (int i = 0; i < fc; ++i) {
        uint32_t bit = UINT32_C(1) << (unsigned)i;
        if ((new_mask & bit) == 0U) continue;
        if ((text_mask & bit) != 0U) {
            cat_copy(ui->ext_mgr_prefs_draft[i].err, sizeof(ui->ext_mgr_prefs_draft[i].err),
                     "Could not send extension preferences.");
        } else {
            ext_mgr_prefs_revert_field(ui, st, i);
        }
    }
    snprintf(ui->ext_mgr_prefs_notice, sizeof(ui->ext_mgr_prefs_notice),
             "Could not send extension preferences.");
    ui->ext_mgr_prefs_notice_is_error = true;
    mzt_ext_mgr_prefs_recompute_dirty(ui, st);
    return false;
}

static void ext_mgr_prefs_prepare_active_commit(mzt_ui *ui, const mzt_ipc_state *st,
                                                int *out_commit_idx, bool *out_invalid) {
    *out_commit_idx = -1;
    *out_invalid = false;
    if (ui == NULL || st == NULL || !ui->ext_mgr_prefs_open || !ui->ext_prefs_input.focused) return;
    int idx = ui->ext_mgr_prefs_focus_field;
    if (idx < 0 || idx >= ui->ext_mgr_prefs_field_count || idx >= st->ext_settings.field_count) return;
    if (!st->ext_settings.loaded || strcmp(st->ext_settings.extension_id, ui->ext_mgr_prefs_ext_id) != 0) return;

    const mzt_ext_setting_field *f = &st->ext_settings.fields[idx];
    const mzt_ext_setting_value *sv = &st->ext_settings.values[idx];
    mzt_ext_pref_draft_val *dv = &ui->ext_mgr_prefs_draft[idx];
    cat_copy(dv->text, sizeof(dv->text), p6_text_input_text(&ui->ext_prefs_input));

    if (!mzt_ext_mgr_prefs_validate_field(ui, st, idx)) {
        *out_invalid = true;
        snprintf(ui->ext_mgr_prefs_notice, sizeof(ui->ext_mgr_prefs_notice), "%s: %s", f->label, dv->err);
        ui->ext_mgr_prefs_notice_is_error = true;
        mzt_ext_mgr_prefs_recompute_dirty(ui, st);
        return;
    }

    uint32_t bit = UINT32_C(1) << (unsigned)idx;
    bool in_flight = !ui->ext_mgr_prefs_inflight_reset && (ui->ext_mgr_prefs_inflight_mask & bit) != 0U;
    bool changed = false;
    if (f->type == MZT_EXT_SETTING_INT) {
        int64_t parsed = 0;
        if (mzt_ext_settings_validate_int_str(f, dv->text, &parsed, NULL, 0U)) {
            snprintf(dv->text, sizeof(dv->text), "%lld", (long long)parsed);
            changed = (parsed != sv->i) || in_flight;
        }
    } else if (f->type == MZT_EXT_SETTING_TEXT) {
        changed = (strcmp(dv->text, sv->s) != 0) || in_flight;
    }

    if (changed) {
        *out_commit_idx = idx;
    } else if (ui->ext_mgr_prefs_notice_is_error) {
        ui->ext_mgr_prefs_notice[0] = '\0';
        ui->ext_mgr_prefs_notice_is_error = false;
    }
    mzt_ext_mgr_prefs_recompute_dirty(ui, st);
}

bool mzt_ext_mgr_prefs_flush_active(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, bool keep_focus_on_error) {
    if (ui == NULL || !ui->ext_mgr_prefs_open || ui->ext_mgr_prefs_focus_field < 0 ||
        !ui->ext_prefs_input.focused) {
        return true;
    }
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    int commit_idx = -1;
    bool invalid = false;
    ext_mgr_prefs_prepare_active_commit(ui, st, &commit_idx, &invalid);
    if (invalid) {
        if (!keep_focus_on_error) focus_auth_sheet_input(ui, -1, win);
        return false;
    }
    focus_auth_sheet_input(ui, -1, win);
    if (commit_idx >= 0) {
        uint32_t bit = UINT32_C(1) << (unsigned)commit_idx;
        (void)ext_mgr_prefs_send_fields(ui, ipc, st, bit, bit);
    }
    return true;
}

bool mzt_ext_mgr_prefs_focus_field(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, int idx) {
    if (ui == NULL) return false;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, false);
    if (st != NULL && st->ext_settings.loaded && idx >= 0 &&
        idx < ui->ext_mgr_prefs_field_count && idx < st->ext_settings.field_count &&
        (st->ext_settings.fields[idx].type == MZT_EXT_SETTING_INT ||
         st->ext_settings.fields[idx].type == MZT_EXT_SETTING_TEXT)) {
        ui->ext_mgr_prefs_focus_field = idx;
        ui->ext_mgr_prefs_focus_edited = false;
        (void)p6_text_input_set_text(&ui->ext_prefs_input, ui->ext_mgr_prefs_draft[idx].text);
        focus_auth_sheet_input(ui, 3, win);
        return true;
    }
    focus_auth_sheet_input(ui, -1, win);
    return false;
}

static void ext_mgr_prefs_step_int(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                   int idx, int dir, SDL_Window *win) {
    if (ui == NULL || st == NULL || !st->ext_settings.loaded || ext_mgr_prefs_busy(ui, st)) return;
    if (idx < 0 || idx >= st->ext_settings.field_count || idx >= ui->ext_mgr_prefs_field_count) return;
    const mzt_ext_setting_field *f = &st->ext_settings.fields[idx];
    if (f->type != MZT_EXT_SETTING_INT) return;

    int blur_idx = -1;
    bool blur_invalid = false;
    if (ui->ext_mgr_prefs_focus_field >= 0 && ui->ext_prefs_input.focused) {
        if (ui->ext_mgr_prefs_focus_field == idx) {
            ext_mgr_prefs_sync_active_input(ui, st);
        } else {
            ext_mgr_prefs_prepare_active_commit(ui, st, &blur_idx, &blur_invalid);
            focus_auth_sheet_input(ui, -1, win);
        }
    }

    int64_t cur = st->ext_settings.values[idx].i;
    int64_t parsed = 0;
    if (mzt_ext_settings_validate_int_str(f, ui->ext_mgr_prefs_draft[idx].text, &parsed, NULL, 0U)) {
        cur = parsed;
    } else {
        char *end = NULL;
        errno = 0;
        long long raw_v = strtoll(ui->ext_mgr_prefs_draft[idx].text, &end, 10);
        if (end != ui->ext_mgr_prefs_draft[idx].text && errno != ERANGE) {
            cur = (int64_t)raw_v;
        }
    }
    int64_t step = (f->has_step && f->step_val > 0) ? f->step_val : 1;
    int64_t next = cur;
    if (dir > 0) {
        if (next <= 9007199254740991LL - step) next += step;
        else next = 9007199254740991LL;
    } else if (dir < 0) {
        if (next >= -9007199254740991LL + step) next -= step;
        else next = -9007199254740991LL;
    }
    if (f->has_min && next < f->min_val) next = f->min_val;
    if (f->has_max && next > f->max_val) next = f->max_val;

    snprintf(ui->ext_mgr_prefs_draft[idx].text, sizeof(ui->ext_mgr_prefs_draft[idx].text),
             "%lld", (long long)next);
    if (ui->ext_mgr_prefs_focus_field == idx && ui->ext_prefs_input.focused) {
        (void)p6_text_input_set_text(&ui->ext_prefs_input, ui->ext_mgr_prefs_draft[idx].text);
        ui->ext_mgr_prefs_focus_edited = false;
    }
    (void)mzt_ext_mgr_prefs_validate_field(ui, st, idx);

    uint32_t step_bit = UINT32_C(1) << (unsigned)idx;
    bool step_in_flight = !ui->ext_mgr_prefs_inflight_reset &&
        (ui->ext_mgr_prefs_inflight_mask & step_bit) != 0U;
    uint32_t new_mask = 0U;
    uint32_t text_mask = 0U;
    if (blur_idx >= 0) {
        uint32_t blur_bit = UINT32_C(1) << (unsigned)blur_idx;
        new_mask |= blur_bit;
        text_mask |= blur_bit;
    }
    if (next != st->ext_settings.values[idx].i || step_in_flight) {
        new_mask |= step_bit;
    }
    if (new_mask != 0U) {
        (void)ext_mgr_prefs_send_fields(ui, ipc, st, new_mask, text_mask);
    } else {
        mzt_ext_mgr_prefs_recompute_dirty(ui, st);
        if (!blur_invalid && ui->ext_mgr_prefs_notice_is_error) {
            ui->ext_mgr_prefs_notice[0] = '\0';
            ui->ext_mgr_prefs_notice_is_error = false;
        }
    }
}

static void ext_mgr_prefs_submit_reset(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, SDL_Window *win) {
    if (ui == NULL || ipc == NULL || st == NULL || st->extension_count == 0U) return;
    int sel_idx = ui->ext_mgr_selected;
    if (sel_idx < 0 || (size_t)sel_idx >= st->extension_count) sel_idx = 0;
    const mzt_ext_info *sel = &st->extensions[sel_idx];
    const mzt_ext_settings_state *es = &st->ext_settings;
    if (!mzt_ext_mgr_has_declared_prefs(st, sel) || ext_mgr_prefs_busy(ui, st)) return;
    ui->ext_mgr_prefs_choice_open = -1;
    focus_auth_sheet_input(ui, -1, win);
    if (mzt_ipc_ext_settings_reset(ipc, es->extension_id)) {
        ui->ext_mgr_prefs_inflight_reset = true;
        ui->ext_mgr_prefs_inflight_mask = 0U;
        ui->ext_mgr_prefs_inflight_text_mask = 0U;
        snprintf(ui->ext_mgr_prefs_notice, sizeof(ui->ext_mgr_prefs_notice),
                 "Resetting preferences to defaults...");
        ui->ext_mgr_prefs_notice_is_error = false;
    } else {
        snprintf(ui->ext_mgr_prefs_notice, sizeof(ui->ext_mgr_prefs_notice),
                 "Could not reset extension preferences.");
        ui->ext_mgr_prefs_notice_is_error = true;
    }
}

static void dismiss_ext_installer(mzt_ui *ui, SDL_Window *win) {
    if (ui == NULL) return;
    ui->picker_epoch++;
    ui->ext_mgr_install_open = false;
    p6_text_input_set_focused(&ui->ext_install_input, false, 0ULL);
    p6_text_input_reset(&ui->ext_install_input);
    mzt_sync_text_input_mode(ui, win);
}

static void submit_ext_installer(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, SDL_Window *win) {
    const char *source = p6_text_input_text(&ui->ext_install_input);
    SDL_PathInfo info;
    if (source[0] == '\0') {
        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Enter an extension archive path first.");
        ui->auth_notice_is_error = true;
        focus_auth_sheet_input(ui, 1, win);
        return;
    }
    if (source[0] == '/' && SDL_GetPathInfo(source, &info) && info.type == SDL_PATHTYPE_DIRECTORY) {
        (void)mzt_native_picker_open(ui, win, -1, MZT_PICKER_EXTENSION_FILE);
        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Choose an extension archive from the folder.");
        ui->auth_notice_is_error = false;
        return;
    }
    if (st != NULL) ui->ext_mgr_notice_seen_rev = st->ext_manager_notice_rev;
    if (ipc != NULL && mzt_ipc_ext_install(ipc, source)) {
        dismiss_ext_installer(ui, win);
        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Installing extension...");
        ui->auth_notice_is_error = false;
    }
}

static void report_control(mzt_ui *ui, mzt_ipc *ipc, const mzt_ext_mgr_hit *hit) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    bool confirmed = hit->kind == MZT_MGR_HIT_REPORT_CONFIRM &&
                     !strcmp(hit->report_target, ui->report_confirm);
    ui->report_confirm[0] = ui->report_focus[0] = '\0';
    if (hit->kind == MZT_MGR_HIT_REPORT_CANCEL) return;
    const mzt_ext_info *ext = st && (size_t)hit->ext_index < st->extension_count ?
        &st->extensions[hit->ext_index] : NULL;
    if (!ext || (size_t)hit->aux_index >= ext->report_count ||
        strcmp(ext->reports[hit->aux_index].target, hit->report_target) ||
        mzt_ext_storage_waiting(st) || st->conn != MZT_CONN_CONNECTED) {
        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Reports changed. Review the current list.");
        ui->auth_notice_is_error = true;
        return;
    }
    if (hit->kind == MZT_MGR_HIT_REPORT_DISCARD) {
        cat_copy(ui->report_confirm, sizeof(ui->report_confirm), hit->report_target);
        cat_copy(ui->report_focus, sizeof(ui->report_focus), hit->report_target);
        ui->report_focus_kind = MZT_MGR_HIT_REPORT_CANCEL;
        return;
    }
    const char *action = hit->kind == MZT_MGR_HIT_REPORT_HIDE ? "hide" :
                         hit->kind == MZT_MGR_HIT_REPORT_RETRY ? "retry" : "discard";
    if (!mzt_ipc_ext_reports(ipc, ext->id, hit->report_target, action, confirmed)) {
        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Report action unavailable. Review the current list.");
        ui->auth_notice_is_error = true;
    }
}

static bool report_key(mzt_ui *ui, mzt_ipc *ipc, SDL_Keycode key, SDL_Keymod mod) {
    if (key == SDLK_ESCAPE && ui->report_confirm[0]) {
        ui->report_confirm[0] = ui->report_focus[0] = '\0';
        return true;
    }
    const bool tab = key == SDLK_TAB;
    if (!tab && key != SDLK_RETURN && key != SDLK_KP_ENTER && key != SDLK_SPACE) return false;
    const mzt_ext_mgr_hit *first = NULL, *next = NULL, *focus = NULL;
    for (int i = 0; i < ui->ext_mgr_hit_count; ++i) {
        int j = (mod & SDL_KMOD_SHIFT) ? ui->ext_mgr_hit_count - i - 1 : i;
        const mzt_ext_mgr_hit *hit = &ui->ext_mgr_hits[j];
        if (hit->kind < MZT_MGR_HIT_REPORT_RETRY || hit->kind > MZT_MGR_HIT_REPORT_CONFIRM ||
            (ui->report_confirm[0] && strcmp(ui->report_confirm, hit->report_target))) continue;
        if (!first) first = hit;
        if (focus && !next) next = hit;
        if (hit->kind == ui->report_focus_kind && !strcmp(ui->report_focus, hit->report_target)) focus = hit;
    }
    if (tab && first) {
        if (!next) next = first;
        cat_copy(ui->report_focus, sizeof(ui->report_focus), next->report_target);
        ui->report_focus_kind = next->kind;
        p6_password_set_focused(&ui->auth_password, false);
        return true;
    }
    if (focus) {
        report_control(ui, ipc, focus);
        return true;
    }
    if (ui->report_confirm[0]) {
        ui->report_confirm[0] = ui->report_focus[0] = '\0';
        return true;
    }
    return false;
}

static void request_extension_toggle(mzt_ui *ui, mzt_ipc *ipc, const mzt_ext_info *ext) {
    if (ipc == NULL || ext == NULL) return;
    if (mzt_ext_storage_waiting(mzt_ipc_get_state(ipc))) return;
    bool has_pending = ext->outbox_backlog > 0;
    for (int i = 0; i < ext->connection_count && !has_pending; ++i) {
        has_pending = ext->connections[i].work_pending > 0;
    }
    if (ext->enabled && has_pending) {
        cat_copy(ui->ext_disable_target, sizeof(ui->ext_disable_target), ext->id);
        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "%s has pending work. Pause delivery by disabling it?", ext->name);
        ui->auth_notice_is_error = false;
    } else {
        (void)mzt_ipc_ext_set_enabled(ipc, ext->id, !ext->enabled, false);
    }
}

static void cycle_repeat(mzt_ui *ui, mzt_ipc *ipc, bool reset_off) {
    uint32_t next = reset_off ? 0U : ((ui->repeat_select.selected_index + 1U) % 3U);
    ui->repeat_select.selected_index = next;
    ui->repeat_select.highlighted_index = next;
    snprintf(ui->last_synced_repeat, sizeof(ui->last_synced_repeat), "%s", MZT_REPEAT_MODES[next]);
    mzt_ipc_repeat(ipc, MZT_REPEAT_MODES[next]);
}

static void cycle_shuffle(mzt_ui *ui, mzt_ipc *ipc, bool reset_off) {
    uint32_t next = reset_off ? 0U : ((ui->shuffle_select.selected_index + 1U) % 4U);
    ui->shuffle_select.selected_index = next;
    ui->shuffle_select.highlighted_index = next;
    snprintf(ui->last_synced_shuffle, sizeof(ui->last_synced_shuffle), "%s", MZT_SHUFFLE_MODES[next]);
    mzt_ipc_shuffle(ipc, MZT_SHUFFLE_MODES[next]);
}

/* ==================== Wheel & All 10 Ctrl+Scroll Zoom Handlers ==================== */

static bool files_pane_wheel(mzt_ui *ui, float mx, float my, double dx, double dy);

static bool handle_wheel(mzt_ui *ui, float mx, float my, float wheel_y,
                         bool ctrl, bool is_precise, mzt_ipc *ipc, uint64_t overlay) {
    if (fabsf(wheel_y) < 1e-4f) return mzt_has_any_overlay(ui);
    ui->mouse_x = mx;
    ui->mouse_y = my;

    double delta_px = mzt_wheel_delta_px(-wheel_y, is_precise);
    bool immediate = is_precise || ui->system_reduced_motion;
    double now = mzt_now_ms();
    if (overlay == MZT_OVERLAY_EXT_MANAGER_MENU) {
        if (ui->ext_mgr_prefs_choice_open >= 0 && ui->ext_mgr_prefs_choice_max_scroll > 0.0 &&
            mzt_point_in_box(mx, my, &ui->ext_mgr_prefs_choice_rect)) {
            ui->ext_mgr_prefs_choice_scroll_y += delta_px;
            if (ui->ext_mgr_prefs_choice_scroll_y < 0.0) ui->ext_mgr_prefs_choice_scroll_y = 0.0;
            if (ui->ext_mgr_prefs_choice_scroll_y > ui->ext_mgr_prefs_choice_max_scroll) {
                ui->ext_mgr_prefs_choice_scroll_y = ui->ext_mgr_prefs_choice_max_scroll;
            }
        }
        return true;
    }
    if (overlay == MZT_OVERLAY_SHEET_BASE + MZT_SHEET_AUTH) {
        if (ctrl || !ui->has_sheet_gframe) return true;
        gishur_box sb = {0};
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_LIST_VP, &sb) && mzt_point_in_box(mx, my, &sb)) {
            if (ui->ext_mgr_list_sb.dragging) return true;
            (void)mzt_smooth_apply_wheel(&ui->ext_mgr_list_smooth, &ui->ext_mgr_list_scroll_y,
                                         delta_px, immediate, ui->ext_mgr_list_max_scroll, now);
        } else if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_DETAIL_VP, &sb) && mzt_point_in_box(mx, my, &sb)) {
            if (ui->ext_mgr_prefs_open) {
                if (ui->ext_mgr_prefs_sb.dragging) return true;
                (void)mzt_smooth_apply_wheel(&ui->ext_mgr_prefs_smooth, &ui->ext_mgr_prefs_scroll_y,
                                             delta_px, immediate, ui->ext_mgr_prefs_max_scroll, now);
            } else {
                if (ui->ext_mgr_detail_sb.dragging) return true;
                (void)mzt_smooth_apply_wheel(&ui->ext_mgr_detail_smooth, &ui->ext_mgr_detail_scroll_y,
                                             delta_px, immediate, ui->ext_mgr_detail_max_scroll, now);
            }
        }
        return true;
    }
    if (overlay == MZT_OVERLAY_DIALOG_COMBO ||
        (ui->dlg.active != MZT_DLG_NONE && overlay == (uint64_t)(MZT_OVERLAY_DIALOG_BASE + ui->dlg.active))) {
        return mzt_dialogs_handle_wheel(ui, mx, my, delta_px, immediate, now);
    }
    if (overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_ADD_TO_PLAYLIST) {
        if (!ui->add_pl_sb.dragging && mzt_point_in_popup(mx, my, &ui->popup_add_pl_list_rect)) {
            (void)mzt_smooth_apply_wheel(&ui->add_pl_smooth, &ui->add_pl_scroll_y,
                                         delta_px, immediate, ui->add_pl_max_scroll, now);
        }
        return true;
    }
    if (overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_QUEUE_DIFF || overlay == MZT_OVERLAY_QUEUE_DIFF) {
        if (!ui->diff_modal_sb.dragging && mzt_point_in_popup(mx, my, &ui->popup_diff_list_rect)) {
            (void)mzt_smooth_apply_wheel(&ui->diff_modal_smooth, &ui->diff_modal_scroll_y,
                                         delta_px, immediate, ui->diff_modal_max_scroll, now);
        }
        return true;
    }
    if (overlay == MZT_OVERLAY_FILES_ROOT) {
        if (mzt_point_in_popup(mx, my, &ui->popup_files_root_rect)) {
            (void)mzt_smooth_apply_wheel(&ui->files_root_smooth, &ui->files_root_scroll_y,
                                         delta_px, immediate, ui->files_root_max_scroll, now);
        }
        return true;
    }
    const uint64_t popup_layers[MZT_POPUP_SCROLL_COUNT] = {
        [MZT_POPUP_SCROLL_CONTEXT_SUB] = MZT_OVERLAY_CONTEXT,
        [MZT_POPUP_SCROLL_CONTEXT] = MZT_OVERLAY_CONTEXT,
        [MZT_POPUP_SCROLL_HISTORY_DEST] = MZT_OVERLAY_HISTORY_DEST,
        [MZT_POPUP_SCROLL_MENU] = MZT_OVERLAY_MENU,
        [MZT_POPUP_SCROLL_COMPACT_MENU] = MZT_OVERLAY_COMPACT_MENU,
        [MZT_POPUP_SCROLL_EXTENSIONS] = MZT_OVERLAY_EXTENSIONS,
        [MZT_POPUP_SCROLL_EXT_ACCOUNT] = MZT_OVERLAY_EXT_ACCOUNT,
        [MZT_POPUP_SCROLL_EXT_DEST] = MZT_OVERLAY_EXT_DEST,
        [MZT_POPUP_SCROLL_GROUP_BY] = MZT_OVERLAY_GROUP_BY,
        [MZT_POPUP_SCROLL_ALBUM_SORT] = MZT_OVERLAY_ALBUM_SORT,
        [MZT_POPUP_SCROLL_TRACK_COLUMNS] = MZT_OVERLAY_TRACK_COLUMNS,
        [MZT_POPUP_SCROLL_MODAL_LIST] = (uint64_t)(MZT_OVERLAY_MODAL_BASE + ui->active_modal),
    };
    for (int i = 0; overlay != 0U && i < MZT_POPUP_SCROLL_COUNT; ++i) {
        if (overlay != popup_layers[i]) continue;
        const mzt_popup_rect *vp = mzt_popup_scroll_viewport(ui, (mzt_popup_scroll_id)i);
        if (vp != NULL && mzt_point_in_popup(mx, my, vp)) {
            mzt_popup_scroll *scroll = &ui->popup_scroll[i];
            (void)mzt_smooth_apply_wheel(&scroll->smooth, &scroll->y, delta_px, immediate, scroll->max, now);
            if (i == MZT_POPUP_SCROLL_CONTEXT || i == MZT_POPUP_SCROLL_CONTEXT_SUB) {
                mzt_ctx_menu_update_hover(ui, mx, my);
            }
            return true;
        }
    }
    mzt_history_pane *history = mzt_ui_active_history_pane(ui);
    if (history != NULL &&
        (overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_SCROBBLING || (!ctrl && !mzt_has_any_overlay(ui)))) {
        if (mzt_ui_handle_scrob_threshold_wheel(ui, ipc, NULL, mx, my, wheel_y)) return true;
        mzt_history_scroll *scroll = &history->tabs[mzt_ui_active_history_subtab(ui)];
        if (mzt_point_in_box(mx, my, &scroll->viewport)) {
            if (scroll->sb.dragging) return true;
            (void)mzt_smooth_apply_wheel(&scroll->smooth, &scroll->y, delta_px, immediate,
                                         scroll->max, now);
            return true;
        }
    }
    if (mzt_has_any_overlay(ui)) return true;

    if (ctrl) {
        /* Ctrl+Scroll NEVER enters SmoothScroller; adjust exact Qt density bounds and persist to workspace.state. */
        int dir = (wheel_y > 0.0f) ? 1 : -1;
        gishur_box b = {0};
        mzt_layout_config *cfg = &ui->layout;

        if (ui->view == MZT_VIEW_LIBRARY && ui->has_gframe &&
            mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &b) && mzt_point_in_box(mx, my, &b)) {
            cfg->artists_row_height = clamp_int(cfg->artists_row_height + dir * 2, 18, 40);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }
        if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_RS_QUEUE_PANE, &b) &&
            mzt_point_in_box(mx, my, &b)) {
            cfg->rs_queue_row_height = clamp_int(cfg->rs_queue_row_height + dir * 2, 18, 48);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }
        if (ui->view == MZT_VIEW_LIBRARY && ui->has_gframe &&
            mzt_find_box(&ui->last_gframe, ID_EXPLORER_DRAWER, &b) && mzt_point_in_box(mx, my, &b)) {
            cfg->tracks_row_height = clamp_int(cfg->tracks_row_height + dir * 2, 18, 48);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }
        if (ui->view == MZT_VIEW_LIBRARY && ui->has_gframe &&
            mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &b) && mzt_point_in_box(mx, my, &b)) {
            cfg->albums_art_size = clamp_int(cfg->albums_art_size + dir * 12, 96, 260);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }
        if (ui->view == MZT_VIEW_PLAYLISTS && ui->has_gframe &&
            mzt_find_box(&ui->last_gframe, ID_SEC_SIDEBAR, &b) && mzt_point_in_box(mx, my, &b)) {
            cfg->playlists_list_row_height = clamp_int(cfg->playlists_list_row_height + dir * 2, 18, 48);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }

        switch (ui->view) {
        case MZT_VIEW_LIBRARY:
            cfg->tracks_row_height = clamp_int(cfg->tracks_row_height + dir * 2, 18, 48);
            break;
        case MZT_VIEW_QUEUE:
            cfg->queue_row_height = clamp_int(cfg->queue_row_height + dir * 2, 18, 48);
            break;
        case MZT_VIEW_PLAYLISTS:
            cfg->playlists_row_height = clamp_int(cfg->playlists_row_height + dir * 2, 18, 48);
            break;
        case MZT_VIEW_FILES:
            cfg->files_row_height = clamp_int(cfg->files_row_height + dir * 2, 16, 40);
            break;
        case MZT_VIEW_SEARCH:
            cfg->search_row_pad = clamp_int(cfg->search_row_pad + dir * 2, 6, 40);
            break;
        case MZT_VIEW_HISTORY:
            cfg->history_row_height = clamp_int(cfg->history_row_height + dir * 2, 18, 48);
            break;
        case MZT_VIEW_EXTENSIONS: {
            bool over_list = false;
            const mzt_ext_hit *eh = mzt_ext_hit_at(ui, mx, my);
            if (eh != NULL && (eh->kind == MZT_EXT_HIT_LIST_HDR ||
                               eh->kind == MZT_EXT_HIT_LIST_COL_HDR ||
                               eh->kind == MZT_EXT_HIT_LIST_ROW ||
                               eh->kind == MZT_EXT_HIT_LIST_RATING)) {
                over_list = true;
            }
            if (over_list) {
                cfg->ext_list_row_height = clamp_int(cfg->ext_list_row_height + dir * 2, 18, 64);
            } else {
                cfg->ext_grid_cover = clamp_int(cfg->ext_grid_cover + dir * 12, 72, 240);
            }
            break;
        }
        default:
            cfg->tracks_row_height = clamp_int(cfg->tracks_row_height + dir * 2, 18, 48);
            break;
        }
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    }
    if (files_pane_wheel(ui, mx, my, 0.0, delta_px)) return true;

    gishur_box b = {0};

    if (ui->view == MZT_VIEW_LIBRARY && ui->has_gframe &&
        mzt_find_box(&ui->last_gframe, ID_ARTIST_SIDEBAR, &b) && mzt_point_in_box(mx, my, &b)) {
        if (ui->facet_sb.dragging) return true;
        (void)mzt_smooth_apply_wheel(&ui->facet_smooth, &ui->facet_scroll_y, delta_px, immediate,
                                     ui->last_facet_max_scroll, now);
        return true;
    }
    if (ui->view == MZT_VIEW_LIBRARY && ui->has_gframe &&
        mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &b) && mzt_point_in_box(mx, my, &b)) {
        if (ui->album_sb.dragging) return true;
        (void)mzt_smooth_apply_wheel(&ui->album_smooth, &ui->album_scroll_y, delta_px, immediate,
                                     ui->last_album_max_scroll, now);
        return true;
    }
    if (ui->view == MZT_VIEW_PLAYLISTS && ui->has_gframe &&
        mzt_find_box(&ui->last_gframe, ID_SEC_SIDEBAR, &b) && mzt_point_in_box(mx, my, &b)) {
        if (ui->pl_sb_sb.dragging) return true;
        (void)mzt_smooth_apply_wheel(&ui->pl_sb_smooth, &ui->playlist_sidebar_scroll_y, delta_px, immediate,
                                     ui->last_playlist_sidebar_max_scroll, now);
        return true;
    }
    if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_RS_QUEUE_PANE, &b) &&
        mzt_point_in_box(mx, my, &b)) {
        if (ui->rs_queue_sb.dragging) return true;
        (void)mzt_smooth_apply_wheel(&ui->rs_queue_smooth, &ui->rs_queue_scroll_y, delta_px, immediate,
                                     ui->last_rs_queue_max_scroll, now);
        if (mzt_point_in_box(mx, my, &ui->rs_queue_vp)) queue_motion(ui, ipc, true, delta_px, now);
        return true;
    }

    if (ui->view == MZT_VIEW_EXTENSIONS) {
        if (ui->ext_sb.dragging) return true;
        if (!ui->has_gframe || !mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &b) ||
            !mzt_point_in_box(mx, my, &b)) return false;
        (void)mzt_smooth_apply_wheel(&ui->ext_smooth, &ui->ext_scroll_y, delta_px, immediate,
                                     ui->last_ext_max_scroll, now);
        mzt_ext_page_input(ui, ipc, -1, delta_px, false);
        return true;
    }
    if (ui->view == MZT_VIEW_HISTORY) return false;

    double *list_ref = mzt_table_scroll_ref(ui);
    if (ui->list_sb.dragging) return true;
    (void)mzt_smooth_apply_wheel(&ui->list_smooth, list_ref, delta_px, immediate,
                                 ui->last_list_max_scroll, now);
    if (ui->view == MZT_VIEW_QUEUE) {
        if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &b) && mzt_point_in_box(mx, my, &b))
            queue_motion(ui, ipc, false, delta_px, now);
        maybe_fetch_queue_slice(ui, ipc);
    } else if (ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0] && ui->has_gframe &&
               mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &b) && mzt_point_in_box(mx, my, &b)) {
        mzt_observed_page_input(ui, ipc, delta_px);
    }
    return true;
}

bool mzt_ui_handle_wheel(mzt_ui *ui, float mx, float my, float wheel_y,
                         bool ctrl, bool is_precise, mzt_ipc *ipc) {
    if (ui == NULL) return false;
    return handle_wheel(ui, mx, my, wheel_y, ctrl, is_precise, ipc, mzt_sync_overlays(ui, NULL));
}

/* ==================== Splitters, Column Resize/Reorder, Tab Drag ==================== */

static mzt_splitter_id hit_splitter_at(const mzt_ui *ui, float mx, float my) {
    for (int i = 1; i < MZT_SPLIT_COUNT; ++i) {
        if (mzt_point_in_popup(mx, my, &ui->split_rects[i])) {
            return (mzt_splitter_id)i;
        }
    }
    return MZT_SPLIT_NONE;
}

static bool splitter_is_horizontal_bar(mzt_splitter_id sid) {
    return sid == MZT_SPLIT_CENTER_V || sid == MZT_SPLIT_RS_Q_INFO || sid == MZT_SPLIT_RS_INFO_ART;
}

static void begin_splitter_drag(mzt_ui *ui, mzt_splitter_id sid, float mx, float my) {
    ui->drag_splitter = sid;
    ui->drag_split_start_pos = splitter_is_horizontal_bar(sid) ? my : mx;
    ui->drag_split_start_vals[0] = 0.0f;
    ui->drag_split_start_vals[1] = 0.0f;
    ui->drag_split_start_vals[2] = 0.0f;
    ui->drag_split_total_span = 0.0f;
    gishur_box b = {0};
    switch (sid) {
    case MZT_SPLIT_LIB_LEFT:
    case MZT_SPLIT_LIB_RIGHT:
        ui->drag_split_start_vals[0] = ui->layout.artist_sidebar_width;
        ui->drag_split_start_vals[1] = ui->layout.right_sidebar_width;
        if (mzt_find_box(&ui->last_gframe, ID_BODY, &b)) ui->drag_split_total_span = b.width;
        break;
    case MZT_SPLIT_CENTER_V:
        if (mzt_find_box(&ui->last_gframe, ID_ALBUM_PANE, &b)) ui->drag_split_start_vals[0] = b.height;
        if (mzt_find_box(&ui->last_gframe, ID_TABLE_PANE, &b)) ui->drag_split_start_vals[1] = b.height;
        break;
    case MZT_SPLIT_RS_Q_INFO:
    case MZT_SPLIT_RS_INFO_ART:
        if (mzt_find_box(&ui->last_gframe, ID_RS_QUEUE_PANE, &b)) ui->drag_split_start_vals[0] = b.height;
        if (mzt_find_box(&ui->last_gframe, ID_RS_INFO_PANE, &b)) ui->drag_split_start_vals[1] = b.height;
        if (mzt_find_box(&ui->last_gframe, ID_RS_ART_PANE, &b)) ui->drag_split_start_vals[2] = b.height;
        break;
    case MZT_SPLIT_PLAYLISTS_H:
        if (mzt_find_box(&ui->last_gframe, ID_SEC_SIDEBAR, &b)) ui->drag_split_start_vals[0] = b.width;
        if (mzt_find_box(&ui->last_gframe, ID_CENTER_PANE, &b)) ui->drag_split_start_vals[1] = b.width;
        break;
    default:
        break;
    }
}

static void update_splitter_drag(mzt_ui *ui, float mx, float my) {
    mzt_layout_config *cfg = &ui->layout;
    float delta = (splitter_is_horizontal_bar(ui->drag_splitter) ? my : mx) - ui->drag_split_start_pos;

    switch (ui->drag_splitter) {
    case MZT_SPLIT_LIB_LEFT: {
        float total = ui->drag_split_total_span > 100.0f ? ui->drag_split_total_span : ui->last_vw;
        float right_w = mzt_right_sidebar_active(cfg, ui->view) ? cfg->right_sidebar_width : 0.0f;
        float max_a = total - right_w - cfg->lib_split_mins[1];
        if (max_a < cfg->lib_split_mins[0]) max_a = cfg->lib_split_mins[0];
        float nw = ui->drag_split_start_vals[0] + delta;
        if (nw < cfg->lib_split_mins[0]) nw = cfg->lib_split_mins[0];
        if (nw > max_a) nw = max_a;
        cfg->artist_sidebar_width = floorf(nw + 0.5f);
        cfg->lib_split_sizes[0] = cfg->artist_sidebar_width;
        cfg->lib_split_sizes[1] = floorf((total - cfg->artist_sidebar_width - right_w) + 0.5f);
        break;
    }
    case MZT_SPLIT_LIB_RIGHT: {
        float total = ui->drag_split_total_span > 100.0f ? ui->drag_split_total_span : ui->last_vw;
        float left_w = (ui->view == MZT_VIEW_LIBRARY && cfg->show_artist_sidebar) ? cfg->artist_sidebar_width : 0.0f;
        float max_r = total - left_w - cfg->lib_split_mins[1];
        if (max_r < cfg->lib_split_mins[2]) max_r = cfg->lib_split_mins[2];
        float nr = ui->drag_split_start_vals[1] - delta;
        if (nr < cfg->lib_split_mins[2]) nr = cfg->lib_split_mins[2];
        if (nr > max_r) nr = max_r;
        cfg->right_sidebar_width = floorf(nr + 0.5f);
        cfg->lib_split_sizes[2] = cfg->right_sidebar_width;
        cfg->lib_split_sizes[1] = floorf((total - left_w - cfg->right_sidebar_width) + 0.5f);
        break;
    }
    case MZT_SPLIT_CENTER_V: {
        float total = ui->drag_split_start_vals[0] + ui->drag_split_start_vals[1];
        float min0 = cfg->center_split_mins[0];
        float min1 = cfg->center_split_mins[1];
        if (total < min0 + min1) break;
        float na = ui->drag_split_start_vals[0] + delta;
        if (na < min0) na = min0;
        if (na > total - min1) na = total - min1;
        cfg->center_split_sizes[0] = floorf(na + 0.5f);
        cfg->center_split_sizes[1] = floorf((total - na) + 0.5f);
        if (total > 1.0f) {
            cfg->album_grid_ratio = cfg->center_split_sizes[0] / total;
        }
        break;
    }
    case MZT_SPLIT_RS_Q_INFO: {
        if (cfg->show_right_track_info) {
            float pair = ui->drag_split_start_vals[0] + ui->drag_split_start_vals[1];
            float min0 = cfg->right_split_mins[0];
            float min1 = cfg->right_split_mins[1];
            if (pair >= min0 + min1) {
                float na = ui->drag_split_start_vals[0] + delta;
                if (na < min0) na = min0;
                if (na > pair - min1) na = pair - min1;
                cfg->right_split_sizes[0] = floorf(na + 0.5f);
                cfg->right_split_sizes[1] = floorf((pair - na) + 0.5f);
                if (cfg->show_right_album_art && ui->drag_split_start_vals[2] > 0.0f) {
                    cfg->right_split_sizes[2] = floorf(ui->drag_split_start_vals[2] + 0.5f);
                }
            }
        } else if (cfg->show_right_album_art) {
            float pair = ui->drag_split_start_vals[0] + ui->drag_split_start_vals[2];
            float min0 = cfg->right_split_mins[0];
            float min2 = cfg->right_split_mins[2];
            if (pair >= min0 + min2) {
                float na = ui->drag_split_start_vals[0] + delta;
                if (na < min0) na = min0;
                if (na > pair - min2) na = pair - min2;
                cfg->right_split_sizes[0] = floorf(na + 0.5f);
                cfg->right_split_sizes[2] = floorf((pair - na) + 0.5f);
            }
        }
        break;
    }
    case MZT_SPLIT_RS_INFO_ART: {
        float pair = ui->drag_split_start_vals[1] + ui->drag_split_start_vals[2];
        float min1 = cfg->right_split_mins[1];
        float min2 = cfg->right_split_mins[2];
        if (pair >= min1 + min2) {
            float nb = ui->drag_split_start_vals[1] + delta;
            if (nb < min1) nb = min1;
            if (nb > pair - min2) nb = pair - min2;
            if (cfg->show_right_queue && ui->drag_split_start_vals[0] > 0.0f) {
                cfg->right_split_sizes[0] = floorf(ui->drag_split_start_vals[0] + 0.5f);
            }
            cfg->right_split_sizes[1] = floorf(nb + 0.5f);
            cfg->right_split_sizes[2] = floorf((pair - nb) + 0.5f);
        }
        break;
    }
    case MZT_SPLIT_PLAYLISTS_H: {
        float total = ui->drag_split_start_vals[0] + ui->drag_split_start_vals[1];
        float min0 = cfg->playlists_split_mins[0];
        float min1 = cfg->playlists_split_mins[1];
        if (total < min0 + min1) break;
        float na = ui->drag_split_start_vals[0] + delta;
        if (na < min0) na = min0;
        if (na > total - min1) na = total - min1;
        cfg->playlists_split_sizes[0] = floorf(na + 0.5f);
        cfg->playlists_split_sizes[1] = floorf((total - na) + 0.5f);
        break;
    }
    default:
        break;
    }
}

static void commit_splitter_drag(mzt_ui *ui) {
    mzt_splitter_id sid = ui->drag_splitter;
    ui->drag_splitter = MZT_SPLIT_NONE;
    const mzt_layout_config *cfg = &ui->layout;
    bool stable = false;
    switch (sid) {
    case MZT_SPLIT_LIB_LEFT:
    case MZT_SPLIT_LIB_RIGHT:
        stable = mzt_layout_split_stable(cfg->lib_split_sizes, cfg->lib_split_mins, 3, 800.0f);
        break;
    case MZT_SPLIT_CENTER_V:
        stable = mzt_layout_split_stable(cfg->center_split_sizes, cfg->center_split_mins, 2, 300.0f);
        break;
    case MZT_SPLIT_RS_Q_INFO:
    case MZT_SPLIT_RS_INFO_ART:
        stable = mzt_layout_split_stable(cfg->right_split_sizes, cfg->right_split_mins, 3, 300.0f);
        break;
    case MZT_SPLIT_PLAYLISTS_H:
        stable = mzt_layout_split_stable(cfg->playlists_split_sizes, cfg->playlists_split_mins, 2, 600.0f);
        break;
    default:
        break;
    }
    if (stable) {
        mzt_ui_persist_workspace_runtime(ui);
    }
}

/* ==================== Right-Click Context Menus (All 8 Targets) ==================== */

static void open_table_header_ctx_menu(mzt_ui *ui, float mx, float my) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_col_table *ctbl = mzt_ui_col_table_for_view(ui, ui->view);
    if (ctbl == NULL) ctbl = &ui->layout.track_cols;
    /* If right-clicked over a specific column header, offer responsive priority directly. */
    int hit_col_kind = -1;
    for (int c = 0; c < ui->active_col_count; ++c) {
        if (mx >= ui->last_col_x[c] && mx <= ui->last_col_x[c] + ui->last_col_w[c]) {
            if (c < ui->last_solved_cols.count &&
                ui->last_solved_cols.col_indices[c] >= 0 &&
                ui->last_solved_cols.col_indices[c] < ctbl->count) {
                hit_col_kind = (int)ctbl->cols[ui->last_solved_cols.col_indices[c]].kind;
            } else {
                hit_col_kind = ui->active_cols[c].col_kind;
            }
            break;
        }
    }
    if (hit_col_kind >= 0) {
        int ti = mzt_col_table_find_kind(ctbl, (mzt_col_kind)hit_col_kind);
        if (ti >= 0) {
            const mzt_col_spec *cs = &ctbl->cols[ti];
            char hdr[64];
            snprintf(hdr, sizeof(hdr), "Responsive priority (%s)", cs->label[0] ? cs->label : cs->key);
            mzt_ctx_menu_add_header(ui, hdr);
            mzt_ctx_menu_add_check(ui, "Keep visible", cs->priority == MZT_COL_KEEP,
                                   CTX_COL_PRIORITY, hit_col_kind * 4 + MZT_COL_KEEP, NULL);
            mzt_ctx_menu_add_check(ui, "Normal", cs->priority == MZT_COL_NORMAL,
                                   CTX_COL_PRIORITY, hit_col_kind * 4 + MZT_COL_NORMAL, NULL);
            mzt_ctx_menu_add_check(ui, "Hide early", cs->priority == MZT_COL_HIDE_EARLY,
                                   CTX_COL_PRIORITY, hit_col_kind * 4 + MZT_COL_HIDE_EARLY, NULL);
            mzt_ctx_menu_add_sep(ui);
        }
    }
    if (ui->view == MZT_VIEW_QUEUE) {
        mzt_ctx_menu_add_check(ui, "Play-Next badge in #", !ui->hide_queue_play_next_badge,
                               CTX_QUEUE_PLAY_NEXT_BADGE, 0, NULL);
        mzt_ctx_menu_add_check(ui, "Play-Next ordinal in Title", ui->show_queue_play_next_title,
                               CTX_QUEUE_PLAY_NEXT_TITLE, 0, NULL);
        if (ui->queue_linked) {
            mzt_ctx_menu_add_check(ui, "Live Mirror", ui->queue_live_mirror, CTX_QUEUE_LIVE_MIRROR, 0, NULL);
        }
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_header(ui, "Visible columns");
    for (int i = 0; i < ctbl->count; ++i) {
        const mzt_col_spec *cs = &ctbl->cols[i];
        mzt_ctx_menu_add_check(ui, cs->label[0] ? cs->label : cs->key, cs->visible,
                               CTX_COL_TOGGLE, (int)cs->kind, NULL);
    }
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_header(ui, "Artwork placement");
    mzt_ctx_menu_add_check(ui, "Separate Art column",
                           ui->layout.tracks_art_mode == MZT_ART_SEPARATE || ui->layout.tracks_art_mode == MZT_ART_BOTH,
                           CTX_ART_MODE_SEPARATE, 0, NULL);
    mzt_ctx_menu_add_check(ui, "Art inline in Title",
                           ui->layout.tracks_art_mode == MZT_ART_INLINE || ui->layout.tracks_art_mode == MZT_ART_BOTH,
                           CTX_ART_MODE_INLINE, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_header(ui, "Artwork display");
    static const struct {
        mzt_art_fit fit;
        const char *label;
    } fit_defs[4] = {
        {MZT_ART_FIT,         "Fit inside cell"},
        {MZT_ART_FILL_CELL,   "Fill cell (crop)"},
        {MZT_ART_FILL_WIDTH,  "Fill width"},
        {MZT_ART_FILL_HEIGHT, "Fill height"},
    };
    for (int i = 0; i < 4; ++i) {
        mzt_ctx_menu_add_check(ui, fit_defs[i].label, ui->layout.tracks_art_fit == fit_defs[i].fit,
                               CTX_ART_FIT, (int)fit_defs[i].fit, NULL);
    }
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Responsive column options...", NULL, CTX_COL_OPTIONS, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Reset table layout to defaults", NULL, CTX_COL_RESET, 0, NULL);
}

static void open_artist_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_cat_facet *facet) {
    mzt_ctx_menu_begin(ui, mx, my);
    if (facet != NULL && facet->label[0] != '\0') {
        const char *artist_label = facet->label;
        cat_copy(ui->ctx_menu.target_library_key, sizeof(ui->ctx_menu.target_library_key),
                 facet->selection_key[0] ? facet->selection_key : artist_label);
        cat_copy(ui->ctx_menu.target_artist, sizeof(ui->ctx_menu.target_artist), artist_label);
        /* The panel can also list genres, labels, years, folders and ratings. */
        const bool artists = strstr(mzt_effective_group_mode(ui), "artist") != NULL;
        mzt_ctx_menu_add_item(ui, artists ? "Play all by artist" : "Play all", NULL, CTX_ARTIST_PLAY_ALL, 0,
                              artist_label);
        mzt_ctx_menu_add_item(ui, "Play all next", NULL, CTX_ARTIST_PLAY_NEXT, 0, artist_label);
        mzt_ctx_menu_add_item(ui, "Add all to queue", NULL, CTX_ARTIST_ADD_QUEUE, 0, artist_label);
        mzt_ctx_menu_add_sep(ui);
        if (artists) {
            mzt_ctx_menu_add_item(ui, "Start Artist Radio", NULL, CTX_ARTIST_RADIO, 0, artist_label);
            mzt_ctx_menu_add_sep(ui);
        }
    }
    mzt_ctx_menu_add_header(ui, "Group by");
    static const struct { const char *mode; const char *label; } grp[8] = {
        {"album_artist", "Album Artist"},
        {"track_artist", "Artist"},
        {"genre",        "Genre"},
        {"label",        "Label"},
        {"year",         "Year"},
        {"directory",    "Directory"},
        {"rating",       "Rating"},
        {"unrated",      "Unrated"},
    };
    for (int i = 0; i < 8; ++i) {
        bool chk = (strcmp(ui->layout.artists_group_by, grp[i].mode) == 0) ||
                   (i == 0 && strcmp(ui->layout.artists_group_by, "album_artist_combined") == 0) ||
                   (i == 1 && strcmp(ui->layout.artists_group_by, "artist") == 0);
        mzt_ctx_menu_add_check(ui, grp[i].label, chk, CTX_GROUP_BY, 0, grp[i].mode);
    }
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_check(ui, "Show album count", ui->layout.artists_show_counts, CTX_ARTIST_SHOW_COUNTS, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Reset sidebar layout", NULL, CTX_ARTIST_RESET_LAYOUT, 0, NULL);
}

static void open_album_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_cat_album *al,
                                const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    if (al != NULL) {
        cat_copy(ui->ctx_menu.target_artist, sizeof(ui->ctx_menu.target_artist), al->artist);
        cat_copy(ui->ctx_menu.target_album, sizeof(ui->ctx_menu.target_album), al->album);
        cat_copy(ui->ctx_menu.target_library_key, sizeof(ui->ctx_menu.target_library_key),
                 al->selection_key[0] ? al->selection_key : al->album);
        cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), al->sample_path);
        mzt_ctx_menu_add_item(ui, "Play Album", NULL, CTX_ALBUM_PLAY, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Play Next", NULL, CTX_ALBUM_PLAY_NEXT, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Add to Queue", NULL, CTX_ALBUM_ADD_QUEUE, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Add to Playlist...", NULL, CTX_ALBUM_ADD_PLAYLIST, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, queue_play_alt_label(st, "Play Album", false), NULL,
                              CTX_ALBUM_PLAY_ALT, 0, queue_play_alt_mode(st, false));
        mzt_ctx_menu_add_item(ui, "Start Radio from Album", NULL, CTX_ALBUM_RADIO, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_header(ui, "Sort by");
    static const struct { const char *key; const char *label; } srts[6] = {
        {"artist", "Artist"},
        {"year",   "Year"},
        {"title",  "Title"},
        {"added",  "Added"},
        {"rating", "Rating"},
        {"plays",  "Plays"},
    };
    for (int i = 0; i < 6; ++i) {
        bool chk = strcmp(ui->layout.albums_sort, srts[i].key) == 0;
        mzt_ctx_menu_add_check(ui, srts[i].label, chk, CTX_ALBUM_SORT, 0, srts[i].key);
    }
    mzt_ctx_menu_add_check(ui, "Descending", ui->layout.albums_sort_desc, CTX_ALBUM_SORT_DESC, 0, NULL);
    mzt_ctx_menu_add_check(ui, "Reverse groups too", ui->layout.albums_reverse_groups, CTX_ALBUM_REVERSE_GROUPS, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_header(ui, "Text alignment");
    bool is_left = (strcasecmp(ui->layout.albums_text_align, "left") == 0);
    mzt_ctx_menu_add_check(ui, "Left", is_left, CTX_ALBUM_ALIGN, 0, "left");
    mzt_ctx_menu_add_check(ui, "Center", !is_left, CTX_ALBUM_ALIGN, 0, "center");
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Mark all albums", "M", CTX_ALBUM_MARK_ALL, 0, NULL);
    if (ui->album_marked_count > 0) {
        mzt_ctx_menu_add_item(ui, "Unmark all albums", "U", CTX_ALBUM_UNMARK_ALL, 0, NULL);
    }
    if (al != NULL) {
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Clear album rating override", NULL, CTX_ALBUM_CLEAR_RATING, 0, NULL);
    }
}

static bool is_track_flag_item(const mzt_ctx_item *item) {
    return item->action_id == CTX_TRACK_NEVER_RADIO || item->action_id == CTX_TRACK_NO_LEARN;
}

static void sync_ctx_item_flags(mzt_ctx_item *item, const mzt_ipc_state *st, bool matches) {
    if (item->action_id == CTX_STOP_AFTER && item->arg_int == MZT_ACT_PB_STOP_AFTER_CANCEL)
        item->disabled = !st->stop_after_active;
    if (!is_track_flag_item(item)) return;
    item->disabled = !matches;
    item->checked = matches && (item->action_id == CTX_TRACK_NEVER_RADIO
        ? st->track_flags_never_radio : st->track_flags_no_learn);
    item->arg_int = item->checked ? 0 : 1;
}

void mzt_ctx_sync_track_flags(mzt_ui *ui, const mzt_ipc_state *st) {
    if (!ui->ctx_menu.open || st == NULL || st->conn != MZT_CONN_CONNECTED) return;
    bool matches = st->track_flags_ready && strcmp(ui->ctx_menu.target_path, st->track_flags_path) == 0;
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        sync_ctx_item_flags(&ui->ctx_menu.items[i], st, matches);
    }
    for (int s = 0; s < ui->ctx_menu.submenu_count; ++s) {
        mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[s];
        for (int j = 0; j < sub->count; ++j) {
            sync_ctx_item_flags(&sub->items[j], st, matches);
        }
    }
}

static void playlist_workflow_item(mzt_ui *ui, const char *label, const char *key, mzt_menu_action action) {
    mzt_ctx_menu_add_item(ui, label, key, CTX_PL_WORKFLOW, (int)action, NULL);
}

static void add_ephemeral_queue_actions(mzt_ui *ui, const char *path) {
    if (path == NULL || !path[0]) return;
    if (ui->queue_linked && ui->queue_live_mirror) {
        mzt_ctx_menu_add_item(ui, "Play Next (don't save to playlist)", NULL, CTX_TRACK_EPHEMERAL, 1, NULL);
        mzt_ctx_menu_add_item(ui, "Add to Queue (don't save to playlist)", NULL, CTX_TRACK_EPHEMERAL, 0, NULL);
    }
}

static int collect_track_nav_artists(const mzt_track_navigation *nav, int out_indices[MZT_TRACK_MAX_NAV_ARTISTS]) {
    if (nav == NULL) return 0;
    int count = 0;
    int limit = nav->nav_artist_count;
    if (limit > MZT_TRACK_MAX_NAV_ARTISTS) limit = MZT_TRACK_MAX_NAV_ARTISTS;
    for (int i = 0; i < limit; ++i) {
        const mzt_nav_artist *na = &nav->nav_artists[i];
        if (na->key[0] == '\0') continue;
        bool dup = false;
        for (int j = 0; j < count; ++j) {
            const mzt_nav_artist *prev = &nav->nav_artists[out_indices[j]];
            if (strcmp(prev->key, na->key) == 0 &&
                strcmp(prev->service, na->service) == 0 &&
                strcmp(prev->item, na->item) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) out_indices[count++] = i;
    }
    return count;
}

static bool add_track_nav_go_to_artist_menu(mzt_ui *ui, const mzt_track_navigation *nav,
                                            bool allow_local_fallback, mzt_ctx_action action_id) {
    int idxs[MZT_TRACK_MAX_NAV_ARTISTS];
    int count = collect_track_nav_artists(nav, idxs);
    if (count == 0 && nav != NULL && nav->artist.key[0] != '\0') {
        mzt_ctx_menu_add_item(ui, "Go to artist", NULL, action_id, -1, NULL);
        return true;
    }
    if (count == 0) {
        if (!allow_local_fallback) return false;
        mzt_ctx_menu_add_item(ui, "Go to artist", NULL, action_id, -1, NULL);
        return true;
    }
    if (count == 1) {
        mzt_ctx_menu_add_item(ui, "Go to artist", NULL, action_id, idxs[0], NULL);
        return true;
    }
    int sub = mzt_ctx_add_submenu(ui, "Go to artist");
    if (sub < 0) {
        mzt_ctx_menu_add_item(ui, "Go to artist", NULL, action_id, idxs[0], NULL);
        return true;
    }
    for (int k = 0; k < count; ++k) {
        const mzt_nav_artist *na = &nav->nav_artists[idxs[k]];
        char fallback[32];
        const char *lbl = na->name[0] != '\0' ? na->name : (snprintf(fallback, sizeof(fallback), "Artist %d", k + 1), fallback);
        mzt_ctx_sub_add_item(ui, sub, lbl, NULL, action_id, idxs[k], NULL);
    }
    return true;
}

static bool resolve_track_nav_artist_link(const mzt_track_navigation *nav, int nav_artist_idx,
                                          mzt_entity_link *out_link) {
    if (nav == NULL || out_link == NULL) return false;
    if (nav_artist_idx >= 0 && nav_artist_idx < nav->nav_artist_count &&
        nav_artist_idx < MZT_TRACK_MAX_NAV_ARTISTS &&
        nav->nav_artists[nav_artist_idx].key[0] != '\0') {
        const mzt_nav_artist *na = &nav->nav_artists[nav_artist_idx];
        *out_link = nav->artist;
        if (na->destination[0] != '\0') cat_copy(out_link->destination, sizeof(out_link->destination), na->destination);
        cat_copy(out_link->service, sizeof(out_link->service), na->service);
        cat_copy(out_link->item, sizeof(out_link->item), na->item);
        cat_copy(out_link->key, sizeof(out_link->key), na->key);
        cat_copy(out_link->kind, sizeof(out_link->kind), "artist");
        cat_copy(out_link->name, sizeof(out_link->name), na->name);
        return true;
    }
    if (nav->artist.key[0] != '\0') {
        *out_link = nav->artist;
        return true;
    }
    return false;
}

static int collect_ext_item_artists(const mzt_ext_item *src, int out_indices[MZT_EXT_MAX_CREDITS]) {
    if (src == NULL) return 0;
    int count = 0;
    int limit = src->credit_count;
    if (limit > MZT_EXT_MAX_CREDITS) limit = MZT_EXT_MAX_CREDITS;
    for (int i = 0; i < limit; ++i) {
        const mzt_ext_credit *cr = &src->credits[i];
        if (!cr->has_artist || cr->artist_key[0] == '\0') continue;
        bool dup = false;
        for (int j = 0; j < count; ++j) {
            const mzt_ext_credit *prev = &src->credits[out_indices[j]];
            if (strcmp(prev->artist_key, cr->artist_key) == 0 &&
                strcmp(prev->artist_service, cr->artist_service) == 0 &&
                strcmp(prev->artist_item, cr->artist_item) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) out_indices[count++] = i;
    }
    return count;
}

static bool ext_item_has_linked_artist(const mzt_ext_item *src) {
    if (src == NULL) return false;
    int idxs[MZT_EXT_MAX_CREDITS];
    if (collect_ext_item_artists(src, idxs) > 0) return true;
    return src->artist_key[0] != '\0';
}

static bool add_ext_item_go_to_artist_menu(mzt_ui *ui, const mzt_ext_item *src, int item_idx) {
    if (src == NULL) return false;
    int idxs[MZT_EXT_MAX_CREDITS];
    int count = collect_ext_item_artists(src, idxs);
    if (count == 0) {
        if (src->artist_key[0] == '\0') return false;
        mzt_ctx_menu_add_item(ui, "Go to artist", NULL, CTX_EXT_GO_TO_ARTIST, item_idx, src->artist_key);
        return true;
    }
    if (count == 1) {
        const mzt_ext_credit *cr = &src->credits[idxs[0]];
        mzt_ctx_menu_add_item(ui, "Go to artist", NULL, CTX_EXT_GO_TO_ARTIST, item_idx, cr->artist_key);
        return true;
    }
    int sub = mzt_ctx_add_submenu(ui, "Go to artist");
    if (sub < 0) {
        const mzt_ext_credit *cr = &src->credits[idxs[0]];
        mzt_ctx_menu_add_item(ui, "Go to artist", NULL, CTX_EXT_GO_TO_ARTIST, item_idx, cr->artist_key);
        return true;
    }
    for (int k = 0; k < count; ++k) {
        const mzt_ext_credit *cr = &src->credits[idxs[k]];
        char fallback[32];
        const char *lbl = cr->name[0] != '\0' ? cr->name : (snprintf(fallback, sizeof(fallback), "Artist %d", k + 1), fallback);
        mzt_ctx_sub_add_item(ui, sub, lbl, NULL, CTX_EXT_GO_TO_ARTIST, item_idx, cr->artist_key);
    }
    return true;
}

static void add_rating_submenu(mzt_ui *ui, const mzt_ipc_state *st, const char *path,
                               bool include_review_file_ratings) {
    if (path == NULL || !path[0]) return;
    int sub = mzt_ctx_add_submenu(ui, "Rating");
    if (sub < 0) return;
    mzt_ctx_sub_add_item(ui, sub, "Clear rating", NULL, CTX_TRACK_CLEAR_OVERRIDE, 0, NULL);
    mzt_ctx_sub_add_item(ui, sub, "1 star", NULL, CTX_TRACK_RATE, 20, NULL);
    mzt_ctx_sub_add_item(ui, sub, "2 stars", NULL, CTX_TRACK_RATE, 40, NULL);
    mzt_ctx_sub_add_item(ui, sub, "3 stars", NULL, CTX_TRACK_RATE, 60, NULL);
    mzt_ctx_sub_add_item(ui, sub, "4 stars", NULL, CTX_TRACK_RATE, 80, NULL);
    mzt_ctx_sub_add_item(ui, sub, "5 stars", NULL, CTX_TRACK_RATE, 100, NULL);
    mzt_ctx_sub_add_sep(ui, sub);
    mzt_ctx_sub_add_item(ui, sub, "Like", NULL, CTX_TRACK_LIKE, 0, NULL);
    mzt_ctx_sub_add_item(ui, sub, "Dislike", NULL, CTX_TRACK_DISLIKE, 0, NULL);
    mzt_ctx_sub_add_item(ui, sub, "Clear preference", NULL, CTX_TRACK_CLEAR_PREF, 0, NULL);
    if (st != NULL && st->portable_annotations) {
        mzt_ctx_sub_add_sep(ui, sub);
        mzt_ctx_sub_add_item(ui, sub, "Inspect conflict...", NULL, CTX_TRACK_ANNOTATION, 0, NULL);
    }
    if (include_review_file_ratings) {
        mzt_ctx_sub_add_sep(ui, sub);
        mzt_ctx_sub_add_item(ui, sub, "Review file ratings...", NULL, CTX_FILES_REVIEW_RATINGS, 0, NULL);
    }
}

static void resolve_track_meta_for_ctx(const mzt_ui *ui, const mzt_ipc_state *st,
                                       const mzt_visible_row_meta *rm,
                                       mzt_track_navigation *out_nav,
                                       char *out_artist, size_t artist_cap,
                                       char *out_album_artist, size_t album_artist_cap,
                                       char *out_album, size_t album_cap) {
    if (out_nav != NULL) memset(out_nav, 0, sizeof(*out_nav));
    if (out_artist != NULL && artist_cap > 0U) out_artist[0] = '\0';
    out_album_artist[0] = '\0';
    if (out_album != NULL && album_cap > 0U) out_album[0] = '\0';
    if (ui == NULL || rm == NULL) return;

    const mzt_track *tr = NULL;
    bool live = st != NULL && st->conn == MZT_CONN_CONNECTED;
    if (ui->view == MZT_VIEW_LIBRARY) {
        if (live && st->protocol_version >= 2 && !ui->library_music_explorer &&
            rm->catalog_index >= 0 && (size_t)rm->catalog_index < st->lib_track_count) {
            tr = &st->lib_tracks[rm->catalog_index];
        }
    } else if (ui->view == MZT_VIEW_SEARCH) {
        if (live && st->protocol_version >= 2 && rm->global_index >= 0 &&
            (size_t)rm->global_index < st->search_hit_count) {
            tr = &st->search_hits[rm->global_index].track;
        } else if (live && rm->global_index >= 0 && (size_t)rm->global_index < st->search_count) {
            tr = &st->search_items[rm->global_index];
        }
    } else if (ui->view == MZT_VIEW_PLAYLISTS && live) {
        if (ui->selected_is_snapshot) {
            if (rm->global_index >= 0 && (size_t)rm->global_index < st->snapshot_track_count) {
                tr = &st->snapshot_tracks[rm->global_index];
            }
        } else {
            const mzt_playlist_track *pt = active_playlist_track(ui, st, rm->global_index);
            if (pt != NULL) tr = &pt->track;
        }
    }
    if (tr != NULL) {
        if (out_nav != NULL) *out_nav = tr->navigation;
        if (out_artist != NULL) cat_copy(out_artist, artist_cap, tr->artist);
        cat_copy(out_album_artist, album_artist_cap, tr->album_artist);
        if (out_album != NULL) cat_copy(out_album, album_cap, tr->album);
        return;
    }
    if (rm->catalog_index >= 0 && rm->catalog_index < ui->catalog.track_count) {
        const mzt_cat_track *ct = &ui->catalog.tracks[rm->catalog_index];
        if (out_artist != NULL) cat_copy(out_artist, artist_cap, ct->artist);
        if (out_album != NULL) cat_copy(out_album, album_cap, ct->album);
    }
}

static bool ext_action_is_host_playback_duplicate(const char *action_id) {
    if (action_id == NULL || action_id[0] == '\0') return false;
    return strcasecmp(action_id, "play") == 0 ||
           strcasecmp(action_id, "play_now") == 0 ||
           strcasecmp(action_id, "play-now") == 0 ||
           strcasecmp(action_id, "play-collection") == 0 ||
           strcasecmp(action_id, "play_collection") == 0 ||
           strcasecmp(action_id, "play-collection-now") == 0 ||
           strcasecmp(action_id, "play_collection_now") == 0 ||
           strcasecmp(action_id, "play_next") == 0 ||
           strcasecmp(action_id, "play-next") == 0 ||
           strcasecmp(action_id, "play-collection-next") == 0 ||
           strcasecmp(action_id, "play_collection_next") == 0 ||
           strcasecmp(action_id, "enqueue") == 0 ||
           strcasecmp(action_id, "enqueue-all") == 0 ||
           strcasecmp(action_id, "enqueue_all") == 0 ||
           strcasecmp(action_id, "enqueue-collection") == 0 ||
           strcasecmp(action_id, "enqueue_collection") == 0 ||
           strcasecmp(action_id, "add-to-queue") == 0 ||
           strcasecmp(action_id, "add_to_queue") == 0 ||
           strcasecmp(action_id, "start-radio") == 0 ||
           strcasecmp(action_id, "start_radio") == 0 ||
           strcasecmp(action_id, "start-song-radio") == 0 ||
           strcasecmp(action_id, "start-artist-radio") == 0 ||
           strcasecmp(action_id, "start-collection-radio") == 0;
}

static bool ext_comp_action_is_host_playback_duplicate(const mzt_ext_comp_action *act) {
    if (act == NULL) return false;
    if (ext_action_is_host_playback_duplicate(act->action)) return true;
    if (strcasecmp(act->action, "invoke") == 0 &&
        ext_action_is_host_playback_duplicate(act->target)) return true;
    return false;
}

static void open_track_ctx_menu(mzt_ui *ui, float mx, float my,
                                const mzt_visible_row_meta *rm, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    bool cur_never_radio = false;
    bool cur_no_learn = false;
    if (rm != NULL) {
        ui->ctx_menu.target_row = rm->global_index;
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), rm->occurrence_id);
        cat_copy(ui->ctx_menu.target_title, sizeof(ui->ctx_menu.target_title), rm->title);
        cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), rm->path);
        cat_copy(ui->ctx_menu.target_conn_id, sizeof(ui->ctx_menu.target_conn_id), rm->ext_connection_id);
        resolve_track_meta_for_ctx(ui, st, rm, &ui->ctx_menu.target_navigation,
                                   ui->ctx_menu.target_artist, sizeof(ui->ctx_menu.target_artist),
                                   ui->ctx_menu.target_album_artist, sizeof(ui->ctx_menu.target_album_artist),
                                   ui->ctx_menu.target_album, sizeof(ui->ctx_menu.target_album));
        lookup_track_flags(st, rm->path, &cur_never_radio, &cur_no_learn);
    }
    int sel_n = ui->selected_row_count;
    char lbl_pn[48], lbl_aq[48], lbl_ap[48];
    if (sel_n > 1) {
        snprintf(lbl_pn, sizeof(lbl_pn), "Play Next (%d)", sel_n);
        snprintf(lbl_aq, sizeof(lbl_aq), "Add to Queue (%d)", sel_n);
        snprintf(lbl_ap, sizeof(lbl_ap), "Add to Playlist... (%d)", sel_n);
    } else {
        snprintf(lbl_pn, sizeof(lbl_pn), "Play Next");
        snprintf(lbl_aq, sizeof(lbl_aq), "Add to Queue");
        snprintf(lbl_ap, sizeof(lbl_ap), "Add to Playlist...");
    }

    /* 1. Primary playback & queue */
    mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_TRACK_PLAY, 0, NULL);
    mzt_ctx_menu_add_item(ui, lbl_pn, "Alt+Space", CTX_TRACK_PLAY_NEXT, 0, NULL);
    mzt_ctx_menu_add_item(ui, lbl_aq, "Space", CTX_TRACK_ADD_QUEUE, 0, NULL);
    add_ephemeral_queue_actions(ui, ui->ctx_menu.target_path);

    /* 2. Playlist membership & playlist editing */
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, lbl_ap, "a", CTX_TRACK_ADD_PLAYLIST, 0, NULL);
    if (ui->view == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot && mzt_playlist_edits_allowed(ui, st)) {
        mzt_ctx_menu_add_item(ui, sel_n > 1 ? "Remove selected from Playlist" : "Remove from Playlist",
                              "Del", CTX_TRACK_REMOVE_FROM_PL, 0, NULL);
        const mzt_playlist_track *item = rm != NULL ? active_playlist_track(ui, st, rm->global_index) : NULL;
        if (item != NULL) {
            ui->ctx_menu.target_playlist_item_id = item->item_id;
            ui->ctx_menu.target_playlist_serial = st->playlist_tracks_serial;
            cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), item->occurrence_id);
            mzt_ctx_menu_add_item(ui, "Edit match...", "e", CTX_PL_EDIT_MATCH, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Edit comment...", "c", CTX_PL_EDIT_COMMENT, 0, NULL);
            if (item->recording_id[0])
                mzt_ctx_menu_add_item(ui, "Inspect recording matches...", NULL, CTX_PL_INSPECT_MATCHES, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Move up", NULL, CTX_PL_MOVE, -1, NULL);
            mzt_ctx_menu_add_item(ui, "Move down", NULL, CTX_PL_MOVE, 1, NULL);
            mzt_ctx_menu_add_item(ui, "Move to top", NULL, CTX_PL_MOVE, -2, NULL);
            mzt_ctx_menu_add_item(ui, "Move to bottom", NULL, CTX_PL_MOVE, 2, NULL);
        }
        playlist_workflow_item(ui, "Remove missing tracks from playlist", NULL, MZT_ACT_PL_REMOVE_MISSING);
        playlist_workflow_item(ui, "Remove duplicates", "Ctrl+U", MZT_ACT_PL_DEDUPE);
        playlist_workflow_item(ui, "Undo", "Ctrl+Z", MZT_ACT_PL_UNDO);
        playlist_workflow_item(ui, "Redo", "Ctrl+Shift+Z", MZT_ACT_PL_REDO);
    }

    /* 3. Queue-replacing playback & radio */
    mzt_ctx_menu_add_sep(ui);
    {
        bool is_coll = (ui->view == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot);
        mzt_ctx_menu_add_item(ui, queue_play_alt_label(st, "Play", is_coll), NULL,
                              CTX_TRACK_PLAY_ALT, 0, queue_play_alt_mode(st, is_coll));
    }
    mzt_ctx_menu_add_item(ui, "Start Radio", NULL, CTX_TRACK_RADIO, 0, NULL);

    /* 4. Navigation */
    mzt_ctx_menu_add_sep(ui);
    (void)add_track_nav_go_to_artist_menu(ui, &ui->ctx_menu.target_navigation,
                                          ui->ctx_menu.target_artist[0] != '\0',
                                          CTX_TRACK_GO_TO_ARTIST);
    if (ui->ctx_menu.target_navigation.album.key[0] != '\0' || ui->ctx_menu.target_album[0] != '\0') {
        mzt_ctx_menu_add_item(ui, "Go to album", NULL, CTX_TRACK_GO_TO_ALBUM, 0, NULL);
    }
    if (rm && !rm->ext_id[0] && !rm->ext_connection_id[0] && !rm->is_dir)
        add_file_action(ui, CTX_TRACK_BROWSE,
                        track_file(ui, st, rm->global_index, rm->catalog_index, rm->path), rm->catalog_index);
    mzt_ctx_menu_add_item(ui, "Copy path", NULL, CTX_TRACK_COPY_PATH, 0, NULL);

    /* 5. Rating & preference */
    mzt_ctx_menu_add_sep(ui);
    add_rating_submenu(ui, st, ui->ctx_menu.target_path, false);
    mzt_ctx_menu_add_check(ui, "Never pick in radio", cur_never_radio, CTX_TRACK_NEVER_RADIO,
                           cur_never_radio ? 0 : 1, NULL);
    mzt_ctx_menu_add_check(ui, "Don't learn from this track", cur_no_learn, CTX_TRACK_NO_LEARN,
                           cur_no_learn ? 0 : 1, NULL);
    if (ui->view == MZT_VIEW_SEARCH) {
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Search ranking...", NULL, CTX_SEARCH_RANKING, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Semantic search...", "Ctrl+S", CTX_SEARCH_SEMANTIC, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Rebuild search index", "F5", CTX_SEARCH_REBUILD_INDEX, 0, NULL);
    }

    /* 6. Inspection */
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Properties...", ui->view == MZT_VIEW_SEARCH ? NULL : "Alt+Enter",
                          CTX_TRACK_PROPERTIES, 0, NULL);
}

/* folder: whole path of a target that is no row of the open folder, or NULL. */
static void open_files_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_visible_row_meta *rm,
                                const char *folder, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    if (rm != NULL) {
        ui->ctx_menu.target_row = rm->global_index;
        cat_copy(ui->ctx_menu.target_title, sizeof(ui->ctx_menu.target_title), rm->title);
        cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), rm->path);
        cat_copy(ui->ctx_menu.target_conn_id, sizeof(ui->ctx_menu.target_conn_id), rm->ext_connection_id);
        int row = rm->global_index;
        /* A visible row holds only the first part of a long path. */
        bool current = row >= 0 && row < ui->files_entry_count &&
                       !strncmp(ui->files_entries[row].full_path, rm->path, sizeof(rm->path) - 1U);
        if (folder == NULL) folder = current ? ui->files_entries[row].full_path : rm->path;
        cat_copy(ui->ctx_menu.files_path, sizeof(ui->ctx_menu.files_path), folder);
        folder = ui->ctx_menu.files_path;
        bool audio = current && ui->files_entries[row].is_audio;
        if (rm->is_dir && folder[0] == '/') {
            mzt_ctx_menu_add_item(ui, "Play folder", NULL, CTX_FILES_PLAY_DIR, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Play folder next", NULL, CTX_FILES_NEXT_DIR, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Add folder to queue", NULL, CTX_FILES_QUEUE_DIR, 0, NULL);
            mzt_ctx_menu_add_item(ui, files_is_pinned(ui, folder) ? "Unpin folder" : "Pin folder", NULL,
                                  CTX_FILES_PIN, 0, NULL);
            mzt_ctx_menu_add_sep(ui);
        }

        /* 1. Primary playback & queue */
        if (current && (rm->is_dir || audio))
            mzt_ctx_menu_add_item(ui, rm->is_dir ? "Open directory" : "Play", "Enter", CTX_TRACK_PLAY, 0, NULL);
        if (audio) {
            mzt_ctx_menu_add_item(ui, "Play Next", NULL, CTX_TRACK_PLAY_NEXT, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Add to Queue", NULL, CTX_TRACK_ADD_QUEUE, 0, NULL);
            add_ephemeral_queue_actions(ui, rm->path);

            /* 2. Playlist membership */
            mzt_ctx_menu_add_sep(ui);
            mzt_ctx_menu_add_item(ui, "Add to Playlist...", "a", CTX_TRACK_ADD_PLAYLIST, 0, NULL);

            /* 3. Queue-replacing playback & radio */
            mzt_ctx_menu_add_sep(ui);
            mzt_ctx_menu_add_item(ui, queue_play_alt_label(st, "Play", false), NULL,
                                  CTX_TRACK_PLAY_ALT, 0, queue_play_alt_mode(st, false));
            mzt_ctx_menu_add_item(ui, "Start Radio", NULL, CTX_TRACK_RADIO, 0, NULL);
        }

        /* 4. Navigation */
        if (!rm->is_dir && !rm->ext_id[0] && !rm->ext_connection_id[0]) {
            mzt_ctx_menu_add_sep(ui);
            add_file_action(ui, CTX_FILES_SHOW, files_row_path(ui, st, row), -1);
        }

        /* 5. Rating & preference */
        if (audio) {
            mzt_ctx_menu_add_sep(ui);
            add_rating_submenu(ui, st, rm->path, true);

            /* 6. Inspection */
            mzt_ctx_menu_add_sep(ui);
            mzt_ctx_menu_add_item(ui, "Properties...", NULL, CTX_TRACK_PROPERTIES, 0, NULL);
        }
        mzt_ctx_menu_add_sep(ui);
    } else if (ui->files_current_path[0] == '/') {
        cat_copy(ui->ctx_menu.files_path, sizeof(ui->ctx_menu.files_path), ui->files_current_path);
        mzt_ctx_menu_add_item(ui, files_is_pinned(ui, ui->files_current_path) ? "Unpin folder" : "Pin folder", NULL,
                              CTX_FILES_PIN, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_header(ui, "Sort by");
    const char *sf = ui->layout.files_sort_field[0] ? ui->layout.files_sort_field : "name";
    mzt_ctx_menu_add_check(ui, "Name", strcasecmp(sf, "name") == 0, CTX_FILES_SORT, 0, "name");
    mzt_ctx_menu_add_check(ui, "Size", strcasecmp(sf, "size") == 0, CTX_FILES_SORT, 0, "size");
    mzt_ctx_menu_add_check(ui, "Rating", strcasecmp(sf, "rating") == 0, CTX_FILES_SORT, 0, "rating");
    mzt_ctx_menu_add_check(ui, "Descending", ui->layout.files_sort_desc, CTX_FILES_SORT_DESC, 0, NULL);
    mzt_ctx_menu_add_check(ui, "Reverse groups too", ui->layout.files_sort_reverse_groups, CTX_FILES_SORT_REV_GROUPS, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_header(ui, "Key bindings");
    const char *ep = ui->kb.scopes[MZT_KB_SCOPE_EXPLORER].profile;
    mzt_ctx_menu_add_check(ui, "Vim (hjkl / gg / G)", strcmp(ep, "vim") == 0, CTX_FILES_KB_PROFILE, 0, "vim");
    mzt_ctx_menu_add_check(ui, "Dired (n / p)", strcmp(ep, "dired") == 0, CTX_FILES_KB_PROFILE, 0, "dired");
    mzt_ctx_menu_add_check(ui, "Dired + hjkl", strcmp(ep, "dired_hjkl") == 0, CTX_FILES_KB_PROFILE, 0, "dired_hjkl");
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Set as start directory", NULL, CTX_FILES_SET_START_DIR, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Import directory into library", "i", CTX_FILES_SCAN_DIR, rm != NULL && rm->is_dir ? 1 : 0, NULL);
}

static void open_files_row_menu(mzt_ui *ui, float mx, float my, int row, const mzt_ipc_state *st) {
    const mzt_file_entry *entry = &ui->files_entries[row];
    if (!mzt_sel_contains(ui, row)) mzt_sel_set_single(ui, row);
    mzt_visible_row_meta rm = {.global_index = row, .catalog_index = -1, .is_dir = entry->is_dir};
    cat_copy(rm.path, sizeof(rm.path), entry->full_path);
    cat_copy(rm.title, sizeof(rm.title), entry->name);
    open_files_ctx_menu(ui, mx, my, &rm, entry->full_path, st);
}

static void open_history_ctx_menu(mzt_ui *ui, float mx, float my, int row, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    ui->ctx_menu.target_row = row;

    const mzt_track *tr = NULL;
    const mzt_cat_track *ct = NULL;
    bool live = st != NULL && st->conn == MZT_CONN_CONNECTED && st->history_loaded;
    if (live && row >= 0 && (size_t)row < st->history_count) {
        tr = &st->history_rows[row].track;
    } else if (row >= 0 && row < ui->catalog.track_count) {
        ct = &ui->catalog.tracks[row];
    }

    const char *path = tr != NULL ? tr->path : (ct != NULL ? ct->path : "");
    const char *conn_id = tr != NULL ? tr->ext_connection_id : "";
    const char *ext_id = tr != NULL ? tr->ext_id : "";
    const char *title = tr != NULL ? tr->title : (ct != NULL ? ct->title : "");
    const char *artist = tr != NULL ? tr->artist : (ct != NULL ? ct->artist : "");
    const char *album = tr != NULL ? tr->album : (ct != NULL ? ct->album : "");
    cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), path);
    cat_copy(ui->ctx_menu.target_conn_id, sizeof(ui->ctx_menu.target_conn_id), conn_id);
    cat_copy(ui->ctx_menu.target_title, sizeof(ui->ctx_menu.target_title), title);
    cat_copy(ui->ctx_menu.target_artist, sizeof(ui->ctx_menu.target_artist), artist);
    cat_copy(ui->ctx_menu.target_album_artist, sizeof(ui->ctx_menu.target_album_artist),
             tr != NULL ? tr->album_artist : "");
    cat_copy(ui->ctx_menu.target_album, sizeof(ui->ctx_menu.target_album), album);
    if (tr != NULL) {
        ui->ctx_menu.target_navigation = tr->navigation;
    }

    bool has_path = path[0] != '\0';
    int sel_n = live ? (int)ush_selection_count(ui->history_view.selection) : 1;
    char lbl_pn[48], lbl_aq[48], lbl_ap[48];
    if (sel_n > 1) {
        snprintf(lbl_pn, sizeof(lbl_pn), "Play Next (%d)", sel_n);
        snprintf(lbl_aq, sizeof(lbl_aq), "Add to Queue (%d)", sel_n);
        snprintf(lbl_ap, sizeof(lbl_ap), "Add to Playlist... (%d)", sel_n);
    } else {
        snprintf(lbl_pn, sizeof(lbl_pn), "Play Next");
        snprintf(lbl_aq, sizeof(lbl_aq), "Add to Queue");
        snprintf(lbl_ap, sizeof(lbl_ap), "Add to Playlist...");
    }

    /* 1. Primary playback & queue */
    if (has_path) {
        mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_TRACK_PLAY, 0, NULL);
        mzt_ctx_menu_add_item(ui, lbl_pn, NULL, CTX_TRACK_PLAY_NEXT, 0, NULL);
        mzt_ctx_menu_add_item(ui, lbl_aq, NULL, CTX_TRACK_ADD_QUEUE, 0, NULL);
        add_ephemeral_queue_actions(ui, path);

        /* 2. Playlist membership */
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, lbl_ap, NULL, CTX_TRACK_ADD_PLAYLIST, 0, NULL);

        /* 3. Queue-replacing playback & radio */
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, queue_play_alt_label(st, "Play", false), NULL,
                              CTX_TRACK_PLAY_ALT, 0, queue_play_alt_mode(st, false));
        mzt_ctx_menu_add_item(ui, "Start Radio", NULL, CTX_TRACK_RADIO, 0, NULL);
    }

    /* 4. Navigation */
    {
        bool has_artist = (tr != NULL && (tr->navigation.artist.key[0] != '\0' || tr->navigation.nav_artist_count > 0)) ||
                          artist[0] != '\0';
        bool has_album = (tr != NULL && tr->navigation.album.key[0] != '\0') || album[0] != '\0';
        char file_id[128] = "";
        bool has_local = has_path && !ext_id[0] && !conn_id[0] &&
                         local_file_identity(path, file_id, sizeof(file_id));
        if (has_artist || has_album || has_local || has_path) {
            mzt_ctx_menu_add_sep(ui);
            if (has_artist) {
                (void)add_track_nav_go_to_artist_menu(ui, tr ? &tr->navigation : NULL,
                                                      artist[0] != '\0', CTX_TRACK_GO_TO_ARTIST);
            }
            if (has_album) {
                mzt_ctx_menu_add_item(ui, "Go to album", NULL, CTX_TRACK_GO_TO_ALBUM, 0, NULL);
            }
            if (has_local) {
                mzt_ctx_menu_add_item(ui, "Show in File Manager", NULL, CTX_HIST_SHOW_FILE, -1, file_id);
                if (live) {
                    add_file_action(ui, CTX_TRACK_BROWSE, track_file(ui, st, row, -1, path), -1);
                }
            }
            if (has_path) {
                mzt_ctx_menu_add_item(ui, "Copy path", NULL, CTX_TRACK_COPY_PATH, 0, NULL);
            }
        }
    }

    /* 5. Rating & preference */
    if (has_path) {
        mzt_ctx_menu_add_sep(ui);
        add_rating_submenu(ui, st, path, false);

        /* 6. Inspection */
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Properties...", NULL, CTX_TRACK_PROPERTIES, 0, NULL);
    }
}

static const char *autoplay_source_pref_label(const mzt_ipc_state *st) {
    if (st == NULL || st->queue_autoplay_preference[0] == '\0' ||
        strcmp(st->queue_autoplay_preference, "auto") == 0) {
        return "Automatic";
    }
    for (size_t i = 0U; i < st->queue_autoplay_source_count; ++i) {
        if (strcmp(st->queue_autoplay_sources[i].id, st->queue_autoplay_preference) == 0 &&
            st->queue_autoplay_sources[i].label[0] != '\0') {
            return st->queue_autoplay_sources[i].label;
        }
    }
    if (strcmp(st->queue_autoplay_preference, "local") == 0) return "Local Radio";
    if (strncmp(st->queue_autoplay_preference, "extension:", 10U) == 0)
        return st->queue_autoplay_preference + 10U;
    return st->queue_autoplay_preference;
}

static void populate_autoplay_source_menu(mzt_ui *ui, const mzt_ipc_state *st) {
    const char *pref = (st != NULL && st->queue_autoplay_preference[0] != '\0')
        ? st->queue_autoplay_preference : "auto";
    if (st != NULL && st->queue_autoplay_source_count > 0U) {
        for (size_t i = 0U; i < st->queue_autoplay_source_count; ++i) {
            const mzt_autoplay_source *src = &st->queue_autoplay_sources[i];
            if (src->id[0] == '\0') continue;
            bool checked = src->selected || (strcmp(src->id, pref) == 0);
            mzt_ctx_menu_add_check(ui, src->label[0] != '\0' ? src->label : src->id,
                                   checked, CTX_Q_SET_AUTOPLAY_SOURCE, 0, src->id);
            if (ui->ctx_menu.count > 0) {
                mzt_ctx_item *it = &ui->ctx_menu.items[ui->ctx_menu.count - 1];
                if (!src->available && src->reason[0] != '\0') {
                    cat_copy(it->shortcut, sizeof(it->shortcut), src->reason);
                } else if (src->recommendation_label[0] != '\0' &&
                           strcasecmp(src->recommendation_label, it->label) != 0) {
                    cat_copy(it->shortcut, sizeof(it->shortcut), src->recommendation_label);
                }
            }
        }
    } else {
        mzt_ctx_menu_add_check(ui, "Automatic", strcmp(pref, "auto") == 0,
                               CTX_Q_SET_AUTOPLAY_SOURCE, 0, "auto");
        mzt_ctx_menu_add_check(ui, "Local Radio", strcmp(pref, "local") == 0,
                               CTX_Q_SET_AUTOPLAY_SOURCE, 0, "local");
    }
    if (st != NULL && st->queue_autoplay_reason[0] != '\0') {
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_header(ui, st->queue_autoplay_reason);
    }
}

static bool queue_retry_failed_radio(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                     int64_t expected_request_id) {
    if (ui == NULL || ipc == NULL || st == NULL) return false;
    if (!mzt_queue_radio_start_failed(st)) return false;
    if (expected_request_id > 0 && st->queue_radio_start.id != expected_request_id) return false;
    const char *seed_occ = st->queue_radio_start.seed_occurrence_id;
    if (seed_occ[0] == '\0') {
        mzt_ui_set_notice_ex(ui, "Could not request Extension Radio", true, false, 3500);
        return false;
    }
    const mzt_track *seed = NULL;
    if (st->queue_items != NULL) {
        for (size_t i = 0U; i < st->queue_count; ++i) {
            if (strcmp(st->queue_items[i].occurrence_id, seed_occ) == 0) {
                seed = &st->queue_items[i];
                break;
            }
        }
    }
    const mzt_extension_session *sess = NULL;
    if (seed != NULL && seed->navigation.radio.extension_id[0] != '\0') {
        sess = &seed->navigation.radio;
    } else if (strcmp(st->current_occurrence_id, seed_occ) == 0 &&
               st->current_navigation.radio.extension_id[0] != '\0') {
        sess = &st->current_navigation.radio;
    } else if (ui->last_ext_radio_session.extension_id[0] != '\0') {
        sess = &ui->last_ext_radio_session;
    }
    if (sess == NULL) {
        mzt_ui_set_notice_ex(ui, "Could not request Extension Radio", true, false, 3500);
        return false;
    }
    if (!mzt_ipc_start_extension_radio(ipc, seed_occ, sess)) {
        mzt_ui_set_notice_ex(ui, "Could not request Extension Radio", true, false, 3500);
        return false;
    }
    return true;
}

static void open_queue_separator_ctx_menu(mzt_ui *ui, float mx, float my,
                                          const mzt_ipc_state *st, bool sidebar) {
    mzt_ctx_menu_begin(ui, mx, my);
    ui->ctx_menu.rs_queue = sidebar;
    const mzt_queue_radio_start *eff_rs = mzt_ui_effective_radio_start(ui, st, NULL);
    ui->ctx_menu.radio_request_id = (eff_rs != NULL) ? eff_rs->id : 0;
    if (mzt_ui_radio_start_is_pending(ui, st, NULL)) {
        mzt_ctx_menu_add_item(ui, "Cancel radio", NULL, MZT_CTX_QUEUE_CANCEL_RADIO, 0, NULL);
    } else if (mzt_ui_radio_start_is_failed(ui, st)) {
        mzt_ctx_menu_add_item(ui, "Retry", NULL, MZT_CTX_QUEUE_RETRY_RADIO, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Cancel radio", NULL, MZT_CTX_QUEUE_CANCEL_RADIO, 0, NULL);
    } else {
        mzt_ctx_menu_add_item(ui, "Hide separator", NULL, MZT_CTX_QUEUE_HIDE_SEPARATOR, 0, NULL);
    }
}

static void open_queue_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_visible_row_meta *rm,
                                const mzt_ipc_state *st, bool sidebar) {
    mzt_ctx_menu_begin(ui, mx, my);
    ui->ctx_menu.rs_queue = sidebar;
    int sel_n = sidebar ? (int)ush_selection_count(ui->rs_queue_sel) : ui->selected_row_count;
    if (rm != NULL) {
        ui->ctx_menu.target_row = rm->global_index;
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), rm->occurrence_id);
        cat_copy(ui->ctx_menu.target_title, sizeof(ui->ctx_menu.target_title), rm->title);
        cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), rm->path);
        cat_copy(ui->ctx_menu.target_conn_id, sizeof(ui->ctx_menu.target_conn_id), rm->ext_connection_id);
        const mzt_track *track = st != NULL ? mzt_ipc_queue_item_at(st, rm->global_index) : NULL;
        bool track_ok = track != NULL && rm->occurrence_id[0] != '\0' &&
                        strcmp(track->occurrence_id, rm->occurrence_id) == 0;
        const mzt_track_navigation *nav = track_ok ? &track->navigation : NULL;
        if (track_ok) {
            ui->ctx_menu.target_navigation = *nav;
        }

        /* 1. Primary playback & queue */
        mzt_ctx_menu_add_item(ui, "Play", "Enter", CTX_Q_PLAY, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Play Next", sidebar ? NULL : "m", CTX_Q_MOVE_AFTER_PLAYING, 0, NULL);
        add_ephemeral_queue_actions(ui, rm->path);

        /* 2. Playlist / queue membership & reorder */
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, sel_n > 1 ? "Add selected to Playlist..." : "Add to Playlist...",
                              sidebar ? NULL : "a", CTX_TRACK_ADD_PLAYLIST, 0, NULL);
        mzt_ctx_menu_add_item(ui, sel_n > 1 ? "Remove selected" : "Remove", "Del", CTX_Q_REMOVE, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Move to top", sidebar ? NULL : "<", CTX_Q_MOVE_TOP, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Move to bottom", sidebar ? NULL : ">", CTX_Q_MOVE_BOTTOM, 0, NULL);
        if (sidebar) {
            mzt_ctx_menu_add_item(ui, "Move up", NULL, CTX_Q_MOVE_UP, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Move down", NULL, CTX_Q_MOVE_DOWN, 0, NULL);
        }
        mzt_ctx_menu_add_item(ui, "Cut", sidebar ? NULL : "Ctrl+W", CTX_Q_CUT, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Copy", sidebar ? NULL : "Alt+W", CTX_Q_COPY, 0, NULL);
        if (ui->track_clipboard_count > 0) {
            mzt_ctx_menu_add_item(ui, "Paste", sidebar ? NULL : "y", CTX_Q_PASTE, 0, NULL);
        }
        if (track != NULL && track->missing) {
            mzt_ctx_menu_add_item(ui, "Remove missing track", NULL, CTX_Q_REMOVE, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Remove all missing tracks from library...", NULL, CTX_REMOVE_MISSING_LIBRARY, 0, NULL);
        }

        /* 3. Radio */
        if (nav != NULL && nav->radio.extension_id[0] != '\0') {
            mzt_ctx_menu_add_sep(ui);
            mzt_ctx_menu_add_item(ui, "Start Extension Radio", NULL, CTX_Q_EXT_RADIO, 0, NULL);
        } else if (rm->path[0] != '\0' && (!rm->ext_id[0] || (nav != NULL && nav->local_library))) {
            mzt_ctx_menu_add_sep(ui);
            mzt_ctx_menu_add_item(ui, "Start Radio", NULL, CTX_TRACK_RADIO, 0, NULL);
        }

        /* 4. Navigation */
        if (track_ok) {
            mzt_ctx_menu_add_sep(ui);
            (void)add_track_nav_go_to_artist_menu(ui, nav, nav->local_library && track->artist[0] != '\0',
                                                  CTX_Q_GO_TO_ARTIST);
            if ((nav->local_library && track->album[0] != '\0') || nav->album.key[0] != '\0')
                mzt_ctx_menu_add_item(ui, "Go to album", NULL, CTX_Q_GO_TO_ALBUM, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Find track at source", NULL, CTX_Q_LOCATE_SOURCE, 0, NULL);
            if (!rm->ext_id[0] && !rm->ext_connection_id[0])
                add_file_action(ui, CTX_Q_BROWSE, queue_file(st, rm->global_index, rm->occurrence_id), -1);
        }

        /* 5. Rating & preference */
        if (rm->path[0] != '\0') {
            mzt_ctx_menu_add_sep(ui);
            add_rating_submenu(ui, st, rm->path, false);
        }

        /* 6. Inspection */
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Properties...", "Alt+Enter", CTX_TRACK_PROPERTIES, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    } else if (ui->track_clipboard_count > 0) {
        mzt_ctx_menu_add_item(ui, "Paste", sidebar ? NULL : "y", CTX_Q_PASTE, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_check(ui, "Autoplay", ui->autoplay_enabled, CTX_Q_TOGGLE_AUTOPLAY, 0, NULL);
    {
        char src_lbl[192];
        snprintf(src_lbl, sizeof(src_lbl), "Autoplay source: %s...", autoplay_source_pref_label(st));
        mzt_ctx_menu_add_item(ui, src_lbl, NULL, CTX_Q_OPEN_AUTOPLAY_SOURCES, 0, NULL);
    }
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Undo queue edit", "Ctrl+Z", CTX_Q_UNDO, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Redo queue edit", "Ctrl+Shift+Z", CTX_Q_REDO, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Remove duplicates", sidebar ? NULL : "D", CTX_Q_DEDUP, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Clear play next priority", sidebar ? NULL : "x", CTX_Q_CLEAR_PN, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Clear queue", sidebar ? NULL : "c", CTX_Q_CLEAR, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Save queue as...", NULL, CTX_Q_SAVE_AS, 0, NULL);
}

static void open_playlist_ctx_menu(mzt_ui *ui, float mx, float my, bool is_snap,
                                   int pl_idx, const char *snap_key, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    ui->ctx_menu.target_playlist_idx = pl_idx;
    if (snap_key != NULL) {
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), snap_key);
    }
    if (!is_snap && st != NULL && pl_idx >= 0 && (size_t)pl_idx < st->playlist_count) {
        ui->ctx_menu.target_playlist_item_id = st->playlists[pl_idx].id;
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), st->playlists[pl_idx].core_id);
    }
    if (ui->pl_sb_sel_count > 1) {
        char lbl[48];
        snprintf(lbl, sizeof(lbl), "Play (%d selected)", ui->pl_sb_sel_count);
        mzt_ctx_menu_add_item(ui, lbl, NULL, CTX_PL_MULTI_PLAY, 0, NULL);
        snprintf(lbl, sizeof(lbl), "Play Next (%d)", ui->pl_sb_sel_count);
        mzt_ctx_menu_add_item(ui, lbl, NULL, CTX_PL_MULTI_PLAY_NEXT, 0, NULL);
        snprintf(lbl, sizeof(lbl), "Add to Queue (%d)", ui->pl_sb_sel_count);
        mzt_ctx_menu_add_item(ui, lbl, NULL, CTX_PL_MULTI_ADD_QUEUE, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
        snprintf(lbl, sizeof(lbl), "Delete (%d selected)", ui->pl_sb_sel_count);
        mzt_ctx_menu_add_item(ui, lbl, "Del", CTX_PL_MULTI_DELETE, 0, NULL);
        return;
    }
    if (is_snap) {
        mzt_ctx_menu_add_item(ui, "Load into Queue", NULL, CTX_PL_RESTORE_SNAP, pl_idx, snap_key);
        mzt_ctx_menu_add_item(ui, "Delete Snapshot", NULL, CTX_PL_REMOVE_SNAP, pl_idx, snap_key);
    } else {
        mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_PL_PLAY, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Play Next", NULL, CTX_PL_PLAY_NEXT, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Add to Queue", NULL, CTX_PL_ADD_QUEUE, pl_idx, NULL);
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, queue_play_alt_label(st, "Play", true), NULL,
                              CTX_PL_PLAY_ALT, pl_idx, queue_play_alt_mode(st, true));
        mzt_ctx_menu_add_sep(ui);
        playlist_workflow_item(ui, "Add song...", NULL, MZT_ACT_PL_ADD_SONG);
        playlist_workflow_item(ui, "Import playlist...", NULL, MZT_ACT_PL_IMPORT);
        playlist_workflow_item(ui, "Import portable data...", NULL, MZT_ACT_PL_IMPORT_PORTABLE);
        playlist_workflow_item(ui, "Export playlist...", NULL, MZT_ACT_PL_EXPORT);
        playlist_workflow_item(ui, "Export listener history (.mhm)...", NULL, MZT_ACT_PL_EXPORT_HISTORY);
        playlist_workflow_item(ui, "Export library bundle (.mlb)...", NULL, MZT_ACT_PL_EXPORT_LIBRARY);
        playlist_workflow_item(ui, "Edit playlist comment...", NULL, MZT_ACT_PL_COMMENT);
        playlist_workflow_item(ui, "Resolve multi-matches (best guess)", NULL, MZT_ACT_PL_RESOLVE_MULTI);
        playlist_workflow_item(ui, "Remove missing tracks", NULL, MZT_ACT_PL_REMOVE_MISSING);
        playlist_workflow_item(ui, "Remove duplicates", "Ctrl+U", MZT_ACT_PL_DEDUPE);
        mzt_ctx_menu_add_sep(ui);
        if (mzt_has_writable_playlist_extension(st)) {
            mzt_ctx_menu_add_item(ui, "Review upstream...", NULL, CTX_PL_REMOTE_PUSH, pl_idx, NULL);
            mzt_ctx_menu_add_item(ui, "New service playlist...", NULL, CTX_PL_REMOTE_CREATE, 0, NULL);
            mzt_ctx_menu_add_sep(ui);
        }
        mzt_ctx_menu_add_item(ui, "New Playlist...", NULL, CTX_PL_NEW, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Rename", "F2", CTX_PL_RENAME, pl_idx, NULL);
        mzt_ctx_menu_add_item(ui, "Delete", "Del", CTX_PL_DELETE, pl_idx, NULL);
    }
}

static void open_navbar_ctx_menu(mzt_ui *ui, float mx, float my) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_ctx_menu_add_item(ui, "Customize tabs...", NULL, CTX_NAV_CUSTOMIZE, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Hide tab bar", NULL, CTX_NAV_HIDE, 0, NULL);
}

static void open_playerbar_info_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    if (st) {
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), st->current_occurrence_id);
        ui->ctx_menu.target_navigation = st->current_navigation;
    }
    (void)add_track_nav_go_to_artist_menu(ui, st ? &st->current_navigation : NULL, true, CTX_PB_GO_TO_ARTIST);
    mzt_ctx_menu_add_item(ui, "Go to album", NULL, CTX_PB_GO_TO_ALBUM, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Find playing track at source", NULL, CTX_PB_FIND_LIBRARY, 0, NULL);
    const char *file = player_file(st);
    if (file) {
        cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), file);
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), st->current_occurrence_id);
        add_file_action(ui, CTX_PB_OPEN_DIR, file, -1);
    }
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Rating and preference", NULL, CTX_PB_RATING_PREF, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Properties", NULL, CTX_PB_PROPERTIES, 0, NULL);
}

static void open_playerbar_radio_ctx_menu(mzt_ui *ui, float mx, float my) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_ctx_menu_add_header(ui, "Radio options");
    mzt_ctx_menu_add_check(ui, "Adventurous (this session)", ui->menu_adventurous, CTX_RADIO_ADVENTUROUS, 0, NULL);
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Customize radio...", NULL, CTX_RADIO_CUSTOMIZE, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Taste profile...", NULL, CTX_RADIO_TASTE_PROFILE, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Radio & search ranking...", NULL, CTX_RADIO_RANKING, 0, NULL);
}

static void open_rs_info_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_active_track_labels labels = mzt_get_active_track_labels(st);
    if (labels.title[0] != '\0' || labels.artist[0] != '\0') {
        mzt_ctx_menu_add_item(ui, "Copy", NULL, CTX_RS_INFO_COPY, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
    }
    mzt_ctx_menu_add_item(ui, "Configure track information...", NULL, CTX_RS_INFO_CONFIGURE, 0, NULL);
}

static void open_playerbar_timeline_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_ctx_menu_add_header(ui, "Stop after");
    const mzt_menu_def *menu = mzt_stop_after_menu(st);
    for (int i = 0; i < menu->count; ++i) {
        const mzt_menu_entry *item = &menu->entries[i];
        if (item->is_sep) mzt_ctx_menu_add_sep(ui);
        else mzt_ctx_menu_add_item(ui, item->label, NULL, CTX_STOP_AFTER, item->action_id, NULL);
    }
}

static void open_ext_columns_ctx_menu(mzt_ui *ui, float mx, float my) {
    mzt_ctx_menu_begin(ui, mx, my);
    mzt_ctx_menu_add_header(ui, "Track columns");
    static const struct {
        mzt_col_kind kind;
        const char *label;
    } cols[8] = {
        {MZT_CK_TRACK,    "#"},
        {MZT_CK_COVER,    "Art"},
        {MZT_CK_TITLE,    "Title"},
        {MZT_CK_ARTIST,   "Artist"},
        {MZT_CK_ALBUM,    "Album"},
        {MZT_CK_DATE,     "Date"},
        {MZT_CK_RATING,   "Rating"},
        {MZT_CK_DURATION, "Duration"},
    };
    for (int i = 0; i < 8; ++i) {
        int ti = mzt_col_table_find_kind(&ui->layout.ext_track_cols, cols[i].kind);
        bool vis = (ti >= 0) ? ui->layout.ext_track_cols.cols[ti].visible : true;
        mzt_ctx_menu_add_check(ui, cols[i].label, vis, CTX_EXT_COL_TOGGLE, (int)cols[i].kind, NULL);
    }
}

static void open_ext_section_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st, int sec_idx) {
    mzt_ctx_menu_begin(ui, mx, my);
    bool collapsed = mzt_ext_sec_is_collapsed(ui, sec_idx);
    mzt_ctx_menu_add_item(ui, collapsed ? "Expand shelf" : "Collapse shelf", NULL,
                          CTX_EXT_SEC_TOGGLE, sec_idx, NULL);
    if (st == NULL || !st->ext_in_detail) {
        const char *title = NULL;
        if (st != NULL && sec_idx >= 0 && (size_t)sec_idx < st->ext_section_count &&
            st->ext_sections[sec_idx].title[0] != '\0') {
            title = st->ext_sections[sec_idx].title;
        } else if (sec_idx >= 0 && sec_idx < ui->ext_disc_shelf_count) {
            title = ui->ext_disc_shelves[sec_idx].title;
        }
        char lbl[96];
        if (title != NULL && title[0] != '\0') {
            snprintf(lbl, sizeof(lbl), "Hide \"%.48s\"", title);
        } else {
            snprintf(lbl, sizeof(lbl), "Hide shelf");
        }
        mzt_ctx_menu_add_item(ui, lbl, NULL, CTX_EXT_SEC_HIDE, sec_idx, NULL);
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Customize page shelves...", NULL, CTX_EXT_HUB_CUSTOMIZE_SHELVES, 0, NULL);
    }
}

static bool ext_has_live_connection(const mzt_ipc_state *st, const mzt_ext_info *aext) {
    if (st == NULL || st->conn != MZT_CONN_CONNECTED || aext == NULL) return false;
    for (int ci = 0; ci < aext->connection_count; ++ci) {
        if (aext->connections[ci].connected && !aext->connections[ci].retired) return true;
    }
    return false;
}

static void populate_ext_hub_accounts_submenu(mzt_ui *ui, int asub, mzt_ipc *ipc,
                                              const mzt_ipc_state *st, const mzt_ext_info *aext) {
    if (ui == NULL || asub < 0 || asub >= ui->ctx_menu.submenu_count || aext == NULL) return;
    mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[asub];
    sub->count = 0;
    sub->hover_idx = -1;
    sub->is_account_picker = true;

    bool has_sign_out = ext_has_live_connection(st, aext);
    bool accts_match = (st != NULL && (st->ext_accounts_ext_id[0] == '\0' ||
                                       strcmp(st->ext_accounts_ext_id, aext->id) == 0));
    size_t acnt = (st != NULL && accts_match) ? st->ext_account_count : 0U;
    if (acnt > 0U) {
        size_t footer_slots = has_sign_out ? 3U : 2U;
        size_t max_rows = (size_t)MZT_CTX_SUB_MAX_ITEMS - footer_slots;
        for (size_t ai = 0U; ai < acnt && ai < max_rows; ++ai) {
            const mzt_ext_account *acc = &st->ext_accounts[ai];
            const char *albl = acc->label[0] ? acc->label : (acc->handle[0] ? acc->handle : acc->id);
            mzt_ctx_sub_add_check(ui, asub, albl, acc->active, CTX_EXT_HUB_SWITCH_ACCOUNT, (int)ai, acc->id);
            if (sub->count > 0) sub->items[sub->count - 1].is_account_row = true;
        }
    } else {
        char acct_lbl[128] = "", acct_hdl[128] = "";
        (void)mzt_ext_active_account_info(st, aext, NULL, 0U, NULL,
                                          acct_lbl, sizeof(acct_lbl),
                                          acct_hdl, sizeof(acct_hdl),
                                          NULL, 0U, NULL, 0U);
        bool needs_signin = (strcasecmp(aext->state, "needs-sign-in") == 0 ||
                             strcasecmp(aext->state, "needs_sign_in") == 0);
        if (acct_lbl[0] != '\0' || acct_hdl[0] != '\0') {
            const char *cur_lbl = acct_lbl[0] ? acct_lbl : acct_hdl;
            mzt_ctx_sub_add_check(ui, asub, cur_lbl, true, CTX_NONE, -1, NULL);
            if (sub->count > 0) {
                sub->items[sub->count - 1].is_account_row = true;
                sub->items[sub->count - 1].disabled = true;
            }
        } else {
            mzt_ctx_sub_add_item(ui, asub, needs_signin ? "Not signed in" : "Loading accounts...",
                                 NULL, CTX_NONE, -1, NULL);
            if (sub->count > 0) {
                sub->items[sub->count - 1].disabled = true;
            }
        }
        if (ipc != NULL && st != NULL && st->conn == MZT_CONN_CONNECTED &&
            !needs_signin && aext->id[0] != '\0') {
            char pconn[96] = "";
            int64_t pgen = 0;
            (void)mzt_ext_active_account_info(st, aext, pconn, sizeof(pconn), &pgen,
                                              NULL, 0U, NULL, 0U, NULL, 0U, NULL, 0U);
            bool probed = (strcmp(ui->live_ext_avatar_probe_ext, aext->id) == 0 &&
                           strcmp(ui->live_ext_avatar_probe_conn, pconn) == 0 &&
                           ui->live_ext_avatar_probe_gen == pgen &&
                           ui->live_ext_avatar_probe_ipc_gen == st->connection_generation);
            if (!probed) {
                cat_copy(ui->live_ext_avatar_probe_ext, sizeof(ui->live_ext_avatar_probe_ext), aext->id);
                cat_copy(ui->live_ext_avatar_probe_conn, sizeof(ui->live_ext_avatar_probe_conn), pconn);
                ui->live_ext_avatar_probe_gen = pgen;
                ui->live_ext_avatar_probe_ipc_gen = st->connection_generation;
                (void)mzt_ipc_ext_accounts_list(ipc, aext->id);
            }
        }
    }
    mzt_ctx_sub_add_sep(ui, asub);
    mzt_ctx_sub_add_item(ui, asub, "Manage accounts", NULL, CTX_EXT_HUB_MANAGE, 0, NULL);
    if (has_sign_out) {
        mzt_ctx_sub_add_item(ui, asub, "Sign out", NULL, CTX_EXT_HUB_SIGN_OUT, 0, NULL);
    }
}

void mzt_ext_hub_sync_accounts_submenu(mzt_ui *ui, const mzt_ipc_state *st) {
    if (ui == NULL || !ui->ctx_menu.open || !ui->ctx_menu.is_ext_hub || st == NULL) return;
    const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
    if (aext == NULL) return;
    cat_copy(ui->ctx_menu.hub_ext_id, sizeof(ui->ctx_menu.hub_ext_id),
             aext->id[0] != '\0' ? aext->id : st->ext_active_id);
    (void)mzt_ext_active_account_info(st, aext,
                                      ui->ctx_menu.hub_conn_id, sizeof(ui->ctx_menu.hub_conn_id), NULL,
                                      ui->ctx_menu.hub_acct_label, sizeof(ui->ctx_menu.hub_acct_label),
                                      ui->ctx_menu.hub_acct_handle, sizeof(ui->ctx_menu.hub_acct_handle),
                                      ui->ctx_menu.hub_avatar_ref, sizeof(ui->ctx_menu.hub_avatar_ref),
                                      ui->ctx_menu.hub_avatar_sha, sizeof(ui->ctx_menu.hub_avatar_sha));
    for (int s = 0; s < ui->ctx_menu.submenu_count; ++s) {
        if (ui->ctx_menu.submenus[s].is_account_picker) {
            populate_ext_hub_accounts_submenu(ui, s, NULL, st, aext);
            break;
        }
    }
    ui->ctx_menu.hub_accounts_rev = st->ext_accounts_rev;
}

static void open_ext_hub_overflow_menu(mzt_ui *ui, mzt_ipc *ipc, float mx, float my, const mzt_ipc_state *st) {
    mzt_ctx_menu_begin(ui, mx, my);
    ui->ctx_menu.is_ext_hub = true;
    ui->ctx_menu.hub_accounts_rev = st != NULL ? st->ext_accounts_rev : 0ULL;

    const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
    mzt_ext_acct_btn_mode acct_mode = mzt_ext_acct_button_mode(ui, st, aext);
    bool has_sign_out = ext_has_live_connection(st, aext);

    if (aext != NULL) {
        cat_copy(ui->ctx_menu.hub_ext_id, sizeof(ui->ctx_menu.hub_ext_id),
                 aext->id[0] != '\0' ? aext->id : (st != NULL ? st->ext_active_id : ""));
        (void)mzt_ext_active_account_info(st, aext,
                                          ui->ctx_menu.hub_conn_id, sizeof(ui->ctx_menu.hub_conn_id), NULL,
                                          ui->ctx_menu.hub_acct_label, sizeof(ui->ctx_menu.hub_acct_label),
                                          ui->ctx_menu.hub_acct_handle, sizeof(ui->ctx_menu.hub_acct_handle),
                                          ui->ctx_menu.hub_avatar_ref, sizeof(ui->ctx_menu.hub_avatar_ref),
                                          ui->ctx_menu.hub_avatar_sha, sizeof(ui->ctx_menu.hub_avatar_sha));
        if (acct_mode == MZT_EXT_ACCT_BTN_AVATAR) {
            ui->ctx_menu.has_hub_account_card = true;
        }
    }

    if (aext != NULL && mzt_ext_supports_accounts(aext, st)) {
        const char *acct_row_lbl = (acct_mode == MZT_EXT_ACCT_BTN_AVATAR) ? "Switch account" : "Account";
        int asub = mzt_ctx_add_submenu(ui, acct_row_lbl);
        if (asub >= 0) {
            populate_ext_hub_accounts_submenu(ui, asub, ipc, st, aext);
        }
        mzt_ctx_menu_add_sep(ui);
    }

    mzt_ctx_menu_add_item(ui, "Refresh", NULL, CTX_EXT_HUB_REFRESH, 0, NULL);
    mzt_ctx_menu_add_item(ui, "Customize extension tabs...", NULL, CTX_EXT_HUB_CUSTOMIZE_TABS, 0, NULL);
    if ((st == NULL || !st->ext_in_detail) && ui->ext_disc_shelf_count > 0) {
        mzt_ctx_menu_add_item(ui, "Customize page shelves...", NULL, CTX_EXT_HUB_CUSTOMIZE_SHELVES, 0, NULL);
    }
    if (aext != NULL && aext->action_count > 0) {
        cat_copy(ui->ctx_menu.target_occ, sizeof(ui->ctx_menu.target_occ), aext->id);
        bool added_sep = false;
        for (int ai = 0; ai < aext->action_count; ++ai) {
            const mzt_ext_action_def *ad = &aext->actions[ai];
            if (ad->label[0] == '\0') continue;
            if (mzt_ext_action_can_invoke(aext, ad)) {
                if (!added_sep) {
                    mzt_ctx_menu_add_sep(ui);
                    added_sep = true;
                }
                mzt_ctx_menu_add_item(ui, ad->label, NULL, CTX_EXT_HUB_EXT_ACTION, ad->needs_input, ad->id);
            }
        }
    }
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Manage extensions...", NULL, CTX_EXT_HUB_MANAGE, 0, NULL);
    if (has_sign_out) {
        mzt_ctx_menu_add_item(ui, "Sign out", NULL, CTX_EXT_HUB_SIGN_OUT, 0, NULL);
    }
    ui->art_sync_dirty = true;
}

static void open_ext_detail_overflow_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    ui->ext_menu_content = st ? st->ext_content_id : 0;
    ui->ext_menu_cached = st && st->ext_cached;
    ui->ext_menu_items_rev = st ? st->ext_items_rev : 0;
    mzt_ctx_menu_begin(ui, mx, my);
    if (st == NULL || !st->ext_in_detail) {
        mzt_ctx_menu_add_item(ui, "Refresh", NULL, CTX_EXT_REFRESH_DETAIL, 0, NULL);
        return;
    }
    const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
    int hero_acts[16];
    int hero_count = 0;
    for (size_t ai = 0U; ai < st->ext_action_count && hero_count < 16; ++ai) {
        if (st->ext_actions[ai].section_index < 0 && st->ext_actions[ai].label[0] != '\0') {
            hero_acts[hero_count++] = (int)ai;
        }
    }
    if (hero_count > 0) {
        for (int i = 1; i < hero_count; ++i) {
            const mzt_ext_comp_action *act = &st->ext_actions[hero_acts[i]];
            const char *lbl = (strcmp(act->label, "Enqueue all") == 0) ? "Add to queue" : act->label;
            mzt_ctx_menu_add_item(ui, lbl, NULL, CTX_EXT_COMP_ACTION, hero_acts[i], act->action);
        }
    } else if (st->ext_detail_root.playable) {
        mzt_ctx_menu_add_item(ui, "Play next", NULL, CTX_EXT_DETAIL_DIRECT, 0, "play_next");
        mzt_ctx_menu_add_item(ui, "Add to queue", NULL, CTX_EXT_DETAIL_DIRECT, 0, "enqueue");
        if (aext == NULL || mzt_ext_has_catalogue_action(aext, "start-radio")) {
            mzt_ctx_menu_add_sep(ui);
            mzt_ctx_menu_add_item(ui, "Start song radio", NULL, CTX_EXT_DETAIL_DIRECT, 0, "start-radio");
        }
    } else if (mzt_ext_item_is_playable_collection(&st->ext_detail_root)) {
        if (aext == NULL || mzt_ext_has_catalogue_action(aext, "play-collection-next")) {
            mzt_ctx_menu_add_item(ui, "Play next", NULL, CTX_EXT_DETAIL_DIRECT, 0, "play-collection-next");
        }
        if (aext == NULL || mzt_ext_has_catalogue_action(aext, "enqueue-collection")) {
            mzt_ctx_menu_add_item(ui, "Add to queue", NULL, CTX_EXT_DETAIL_DIRECT, 0, "enqueue-collection");
        }
        if (aext == NULL || mzt_ext_has_catalogue_action(aext, "start-radio")) {
            if (ui->ctx_menu.count > 0) mzt_ctx_menu_add_sep(ui);
            mzt_ctx_menu_add_item(ui, "Start radio", NULL, CTX_EXT_DETAIL_DIRECT, 0, "start-radio");
        }
    }
    if (st->ext_detail_root.release_key[0] != '\0' || ext_item_has_linked_artist(&st->ext_detail_root)) {
        if (ui->ctx_menu.count > 0) mzt_ctx_menu_add_sep(ui);
        (void)add_ext_item_go_to_artist_menu(ui, &st->ext_detail_root, -1);
        if (st->ext_detail_root.release_key[0] != '\0') {
            mzt_ctx_menu_add_item(ui, "Go to album", NULL, CTX_EXT_GO_TO_ALBUM, -1, NULL);
        }
    }
    if (st->ext_detail_root.playable) {
        if (ui->ctx_menu.count > 0) mzt_ctx_menu_add_sep(ui);
        int rsub = mzt_ctx_add_submenu(ui, "Rating");
        if (rsub >= 0) {
            mzt_ctx_sub_add_item(ui, rsub, "Clear rating", NULL, CTX_EXT_RATE_DETAIL, 0, NULL);
            mzt_ctx_sub_add_item(ui, rsub, "1 star", NULL, CTX_EXT_RATE_DETAIL, 20, NULL);
            mzt_ctx_sub_add_item(ui, rsub, "2 stars", NULL, CTX_EXT_RATE_DETAIL, 40, NULL);
            mzt_ctx_sub_add_item(ui, rsub, "3 stars", NULL, CTX_EXT_RATE_DETAIL, 60, NULL);
            mzt_ctx_sub_add_item(ui, rsub, "4 stars", NULL, CTX_EXT_RATE_DETAIL, 80, NULL);
            mzt_ctx_sub_add_item(ui, rsub, "5 stars", NULL, CTX_EXT_RATE_DETAIL, 100, NULL);
        }
    }
    if (!st->ext_cached && st->ext_route_open && st->ext_detail_serial > 0 &&
        st->ext_has_detail_root && strcmp(st->ext_detail_root.kind, "playlist") == 0 &&
        !*mzt_observed_extension_id(st)) {
        if (ui->ctx_menu.count > 0) mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_item(ui, "Save local copy", NULL, CTX_EXT_SAVE_PLAYLIST_COPY, 0, NULL);
    }
    if (ui->ctx_menu.count > 0) mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Refresh", NULL, CTX_EXT_REFRESH_DETAIL, 0, NULL);
}

static void open_ext_item_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st, int item_idx) {
    if (st && (st->ext_cached || st->ext_saved_tail)) {
        size_t count = 0;
        const size_t *selected = ush_selection_indices(ui->ext_sel, &count);
        if (mzt_catalogue_saved_row(st, (size_t)item_idx) ||
            (count && mzt_catalogue_saved_row(st, selected[count - 1]))) {
            mzt_ui_set_notice(ui, "Select confirmed items for actions. Double-click a saved track to check it.");
            return;
        }
    }
    ui->ext_menu_content = st ? st->ext_content_id : 0;
    ui->ext_menu_cached = st && st->ext_cached;
    ui->ext_menu_items_rev = st ? st->ext_items_rev : 0;
    mzt_ctx_menu_begin(ui, mx, my);
    ui->ctx_menu.target_row = item_idx;
    const mzt_ext_item *it = (st != NULL && item_idx >= 0 && (size_t)item_idx < st->ext_item_count)
        ? &st->ext_items[item_idx] : NULL;
    if (it != NULL) {
        cat_copy(ui->ctx_menu.target_title, sizeof(ui->ctx_menu.target_title), it->title);
    }
    size_t sel_n = mzt_ext_sel_count(ui);
    bool multi = sel_n > 1U;
    if (multi) {
        char hdr[64];
        snprintf(hdr, sizeof(hdr), "%zu items selected", sel_n);
        mzt_ctx_menu_add_header(ui, hdr);
    }

    bool has_track_uri = false;
    if (!multi && st != NULL && mzt_ext_item_is_track_like(it) && it->deliverable) {
        char uri[1664];
        mzt_ext_format_media_uri(st->ext_active_id, it->delivering_key, uri, sizeof(uri));
        if (uri[0] && strlen(uri) < sizeof(ui->ctx_menu.target_path)) {
            cat_copy(ui->ctx_menu.target_path, sizeof(ui->ctx_menu.target_path), uri);
            cat_copy(ui->ctx_menu.target_conn_id, sizeof(ui->ctx_menu.target_conn_id), st->ext_connection_id);
            has_track_uri = true;
        }
    }

    /* 1. Primary playback & queue */
    mzt_ctx_menu_add_item(ui, "Play", NULL, CTX_EXT_PLAY, item_idx, NULL);
    mzt_ctx_menu_add_item(ui, "Play Next", NULL, CTX_EXT_PLAY_NEXT, item_idx, NULL);
    mzt_ctx_menu_add_item(ui, "Add to Queue", NULL, CTX_EXT_ENQUEUE, item_idx, NULL);
    if (has_track_uri) {
        add_ephemeral_queue_actions(ui, ui->ctx_menu.target_path);
    }

    /* 2. Playlist membership */
    mzt_ctx_menu_add_sep(ui);
    mzt_ctx_menu_add_item(ui, "Add to Playlist...", NULL, CTX_EXT_ADD_TO_PLAYLIST, item_idx, NULL);

    /* 3. Queue-replacing playback & radio */
    mzt_ctx_menu_add_sep(ui);
    {
        bool is_coll = ext_item_is_collection_class(it);
        mzt_ctx_menu_add_item(ui, queue_play_alt_label(st, "Play", is_coll), NULL,
                              CTX_EXT_PLAY_ALT, item_idx, queue_play_alt_mode(st, is_coll));
    }
    mzt_ctx_menu_add_item(ui, "Start Radio", NULL, CTX_EXT_RADIO, item_idx, NULL);

    /* 4. Navigation */
    {
        bool has_artist = !multi && ext_item_has_linked_artist(it);
        bool has_album = !multi && it != NULL && it->release_key[0] != '\0';
        bool has_detail = !multi && (it == NULL || mzt_ext_item_is_browsable(it));
        if (has_artist || has_album || has_detail) {
            mzt_ctx_menu_add_sep(ui);
            if (has_artist) {
                (void)add_ext_item_go_to_artist_menu(ui, it, item_idx);
            }
            if (has_album) {
                mzt_ctx_menu_add_item(ui, "Go to album", NULL, CTX_EXT_GO_TO_ALBUM, item_idx, NULL);
            }
            if (has_detail) {
                mzt_ctx_menu_add_item(ui, "Open Details", NULL, CTX_EXT_DETAIL, item_idx, NULL);
            }
        }
    }

    /* 5. Rating & preference */
    if (has_track_uri) {
        mzt_ctx_menu_add_sep(ui);
        add_rating_submenu(ui, st, ui->ctx_menu.target_path, false);
    }

    /* 6. Unique extension-declared actions (suppressing playback/queue/radio duplicates) */
    if (!multi && st != NULL) {
        bool added_ext_sep = false;
        const char *emitted_ids[MZT_CTX_MAX_ITEMS];
        int emitted_count = 0;
        for (size_t ai = 0U; ai < st->ext_action_count; ++ai) {
            const mzt_ext_comp_action *act = &st->ext_actions[ai];
            if (act->action_row != item_idx || act->label[0] == '\0') continue;
            if (ext_comp_action_is_host_playback_duplicate(act)) continue;
            if (!added_ext_sep) {
                mzt_ctx_menu_add_sep(ui);
                added_ext_sep = true;
            }
            mzt_ctx_menu_add_item(ui, act->label, NULL, CTX_EXT_COMP_ACTION, (int)ai, act->action);
            if (emitted_count < MZT_CTX_MAX_ITEMS) {
                emitted_ids[emitted_count++] = act->target[0] ? act->target : act->action;
            }
        }
        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
        if (aext != NULL && aext->action_count > 0) {
            for (int ai = 0; ai < aext->action_count; ++ai) {
                const mzt_ext_action_def *ad = &aext->actions[ai];
                if (ad->id[0] == '\0' || ad->label[0] == '\0') continue;
                if (strcmp(ad->placement, "item") != 0 && strcmp(ad->placement, "context") != 0 &&
                    strcmp(ad->placement, "catalogue") != 0 && strcmp(ad->placement, "catalogue-item") != 0) {
                    continue;
                }
                if (ext_action_is_host_playback_duplicate(ad->id)) continue;
                bool dup_id = false;
                for (int ei = 0; ei < emitted_count; ++ei) {
                    if (emitted_ids[ei] != NULL && strcasecmp(emitted_ids[ei], ad->id) == 0) {
                        dup_id = true;
                        break;
                    }
                }
                if (dup_id) continue;
                if (!added_ext_sep) {
                    mzt_ctx_menu_add_sep(ui);
                    added_ext_sep = true;
                }
                mzt_ctx_menu_add_item(ui, ad->label, NULL, CTX_EXT_COMP_ACTION, -1, ad->id);
            }
        }
    }
}

void mzt_open_ext_item_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st, int item_idx) {
    open_ext_item_ctx_menu(ui, mx, my, st, item_idx);
}

void mzt_open_ext_hub_overflow_menu(mzt_ui *ui, mzt_ipc *ipc, float mx, float my, const mzt_ipc_state *st) {
    open_ext_hub_overflow_menu(ui, ipc, mx, my, st);
}

void mzt_open_ext_detail_overflow_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    open_ext_detail_overflow_menu(ui, mx, my, st);
}

void mzt_open_playerbar_info_ctx_menu(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    open_playerbar_info_ctx_menu(ui, mx, my, st);
}

bool mzt_ui_open_context_menu_at(mzt_ui *ui, float mx, float my, const mzt_ipc_state *st) {
    if (ui == NULL || !ui->has_gframe || mzt_has_any_overlay(ui)) return false;

    /* 0. Extensions catalogue cards, track rows, shelves, destination bar, and list headers */
    if (ui->view == MZT_VIEW_EXTENSIONS) {
        const mzt_ext_hit *eh = mzt_ext_hit_at(ui, mx, my);
        if (eh != NULL) {
            if (eh->kind == MZT_EXT_HIT_CARD || eh->kind == MZT_EXT_HIT_CARD_PLAY ||
                eh->kind == MZT_EXT_HIT_LIST_ROW || eh->kind == MZT_EXT_HIT_LIST_RATING) {
                size_t total = (st != NULL && st->ext_item_count > 0U) ? st->ext_item_count : 32U;
                /* Preserve existing multi-selection if right-clicking an already-selected item. */
                if (!mzt_ext_sel_contains(ui, eh->index)) {
                    mzt_ext_sel_set_single(ui, eh->index, total);
                    ui->ext_sel_section = eh->aux;
                }
                open_ext_item_ctx_menu(ui, mx, my, st, eh->index);
                return true;
            }
            if (eh->kind == MZT_EXT_HIT_SEC_HDR) {
                open_ext_section_ctx_menu(ui, mx, my, st, eh->index);
                return true;
            }
            if (eh->kind == MZT_EXT_HIT_LIST_HDR || eh->kind == MZT_EXT_HIT_LIST_COL_HDR) {
                open_ext_columns_ctx_menu(ui, mx, my);
                return true;
            }
            if (eh->kind == MZT_EXT_HIT_DEST_PILL || eh->kind == MZT_EXT_HIT_DEST_OVERFLOW) {
                mzt_ctx_menu_begin(ui, mx, my);
                mzt_ctx_menu_add_item(ui, "Customize extension tabs...", NULL,
                                      CTX_EXT_HUB_CUSTOMIZE_TABS, 0, NULL);
                return true;
            }
        }
        gishur_box db = {0};
        if (mzt_find_box_ui(ui, &ui->last_gframe, ID_EXT_DEST_BAR, &db) &&
            mzt_point_in_box(mx, my, &db)) {
            mzt_ctx_menu_begin(ui, mx, my);
            mzt_ctx_menu_add_item(ui, "Customize extension tabs...", NULL,
                                  CTX_EXT_HUB_CUSTOMIZE_TABS, 0, NULL);
            return true;
        }
    }

    uint64_t rhit = 0ULL;
    (void)mzt_ui_hit_test_node(ui, mx, my, &rhit, NULL);

    /* 1. Table Headers (TrackTable, QueueTable, Playlists, Files, History, Extensions catalogue) */
    if (rhit == ID_TABLE_HEADER || (rhit >= ID_TH_BASE && rhit < ID_TH_BASE + 12U) ||
        rhit == ID_EXPLORER_HDR || rhit == ID_EXT_MIX_HDR ||
        (ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 0 &&
         mzt_point_in_box(mx, my, &ui->last_hist_hdr_box))) {
        open_table_header_ctx_menu(ui, mx, my);
        return true;
    }

    /* 1b. History log rows (live and demo) */
    if (ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 0) {
        const mzt_hist_hit *hh = mzt_hist_hit_at(ui, mx, my);
        if (hh != NULL && hh->kind == MZT_HHIT_ROW && hh->index >= 0) {
            if (mzt_history_rows_current(ui, &ui->history_view, st)) {
                if (!ush_selection_contains(ui->history_view.selection, (size_t)hh->index)) {
                    (void)ush_selection_click(ui->history_view.selection, (size_t)hh->index, st->history_count, 0U);
                }
                open_history_ctx_menu(ui, mx, my, hh->index, st);
                return true;
            }
        }
        if (st != NULL && st->conn == MZT_CONN_DEMO && ui->catalog.track_count > 0) {
            const mzt_history_scroll *scroll = &ui->history_view.tabs[0];
            if (mzt_point_in_box(mx, my, &scroll->viewport)) {
                int rh = ui->layout.history_row_height >= 18 ? ui->layout.history_row_height : 20;
                int row = (int)floor(((double)(my - scroll->viewport.y) + scroll->y) / (double)rh);
                if (row >= 0 && row < ui->catalog.track_count) {
                    open_history_ctx_menu(ui, mx, my, row, st);
                    return true;
                }
            }
        }
    }

    /* 2. NavigationBar */
    if (rhit == ID_NAV_BAR || (rhit >= ID_NAV_TAB_BASE && rhit < ID_NAV_TAB_BASE + MZT_NAV_TAB_COUNT)) {
        open_navbar_ctx_menu(ui, mx, my);
        return true;
    }

    /* 3. PlayerBar */
    if (rhit == ID_BTN_RADIO_IND) {
        open_playerbar_radio_ctx_menu(ui, mx, my);
        return true;
    }
    if (rhit == ID_BTN_AUTOPLAY) {
        mzt_ctx_menu_begin(ui, mx, my);
        mzt_ctx_menu_add_check(ui, "Autoplay", ui->autoplay_enabled, CTX_Q_TOGGLE_AUTOPLAY, 0, NULL);
        mzt_ctx_menu_add_sep(ui);
        mzt_ctx_menu_add_header(ui, "Autoplay source");
        populate_autoplay_source_menu(ui, st);
        ui->ctx_menu.open = true;
        return true;
    }
    if (rhit == ID_SEEK_TRACK || rhit == ID_PB_TIMELINE_ROW ||
        rhit == ID_TIME_ELAPSED || rhit == ID_TIME_TOTAL) {
        open_playerbar_timeline_ctx_menu(ui, mx, my, st);
        return true;
    }
    if (rhit == ID_PB_MINI_ART || rhit == ID_PB_TITLE_GRP || rhit == ID_PB_META_ROW ||
        rhit == ID_PB_TITLE || rhit == ID_PB_SUBTITLE || rhit == ID_PLAYER_BAR) {
        open_playerbar_info_ctx_menu(ui, mx, my, st);
        return true;
    }

    /* 4. Library Artists sidebar */
    if (ui->view == MZT_VIEW_LIBRARY &&
        rhit >= ID_AS_ROW_BASE && rhit < ID_AS_ROW_BASE + (uint64_t)ui->vis_facet_count) {
        int i = (int)(rhit - ID_AS_ROW_BASE);
        int fidx = ui->vis_facet_indices[i];
        const mzt_cat_facet *facet = (fidx >= 0 && fidx < ui->catalog.facet_count)
            ? &ui->catalog.facets[fidx] : NULL;
        open_artist_ctx_menu(ui, mx, my, facet);
        return true;
    }
    if (ui->view == MZT_VIEW_LIBRARY && (rhit == ID_ARTIST_SIDEBAR || rhit == ID_AS_VIEWPORT)) {
        open_artist_ctx_menu(ui, mx, my, NULL);
        return true;
    }

    /* 5. Library Albums / Explorer */
    if (ui->view == MZT_VIEW_LIBRARY &&
        rhit >= ID_ALBUM_TILE_BASE && rhit < ID_ALBUM_TILE_BASE + (uint64_t)ui->vis_album_count) {
        int i = (int)(rhit - ID_ALBUM_TILE_BASE);
        int aidx = ui->vis_album_indices[i];
        const mzt_cat_album *al = (aidx >= 0 && aidx < ui->catalog.album_count) ? &ui->catalog.albums[aidx] : NULL;
        if (al) capture_playlist_albums(ui, st, al);
        open_album_ctx_menu(ui, mx, my, al, st);
        return true;
    }
    if (ui->view == MZT_VIEW_LIBRARY && (rhit == ID_ALBUM_PANE || rhit == ID_ALBUM_GRID)) {
        open_album_ctx_menu(ui, mx, my, NULL, st);
        return true;
    }

    /* 6. Playlists sidebar (uncapped virtualized playlists + 3-group saved queues drawer) */
    if (ui->view == MZT_VIEW_PLAYLISTS &&
        rhit >= ID_PL_SB_ROW_BASE && rhit < ID_PL_SB_ROW_BASE + (uint64_t)ui->vis_pl_sb_count) {
        int slot = (int)(rhit - ID_PL_SB_ROW_BASE);
        int eidx = ui->vis_pl_sb_indices[slot];
        if (eidx >= 0 && eidx < ui->pl_sb_count) {
            const mzt_pl_sb_entry *ent = &ui->pl_sb_entries[eidx];
            if (!sidebar_entry_current(ent, st)) return false;
            ui->playlist_items_focused = false;
            if (!mzt_pl_sb_sel_contains(ui, eidx)) mzt_pl_sb_sel_click(ui, eidx, false, false);
            ui->pl_sb_focus_row = eidx;
            mzt_sel_clear(ui);
            if (ent->kind == MZT_PL_SB_PLAYLIST) {
                mzt_ui_select_playlist(ui, st, ent->index, NULL);
                open_playlist_ctx_menu(ui, mx, my, false, ent->index, NULL, st);
                return true;
            }
            if (ent->kind == MZT_PL_SB_SNAPSHOT) {
                mzt_ui_select_playlist(ui, st, ent->index, ent->key);
                open_playlist_ctx_menu(ui, mx, my, true, ent->index, ent->key, st);
                return true;
            }
        }
        return false;
    }
    if (ui->view == MZT_VIEW_PLAYLISTS && (rhit == ID_SEC_SIDEBAR || rhit == ID_PL_SB_VIEWPORT)) {
        open_playlist_ctx_menu(ui, mx, my, ui->selected_is_snapshot, ui->selected_playlist,
                               ui->selected_is_snapshot ? ui->selected_snapshot_key : NULL, st);
        return true;
    }

    /* 7. RightSidebar compact queue & TrackInfoPanel */
    if (rhit == ID_RS_INFO_PANE || (rhit >= ID_RS_INFO_ROW_BASE && rhit < ID_RS_INFO_ROW_BASE + 8U)) {
        open_rs_info_ctx_menu(ui, mx, my, st);
        return true;
    }
    if (rhit >= ID_RS_QUEUE_ROW_BASE && rhit < ID_RS_QUEUE_ROW_BASE + (uint64_t)ui->vis_rs_row_count) {
        int i = (int)(rhit - ID_RS_QUEUE_ROW_BASE);
        const mzt_visible_row_meta *rm = &ui->vis_rs_rows[i];
        if (st == NULL) return false;
        if (rm->is_skeleton || rm->is_held) return false;
        if (rm->is_separator || rm->global_index < 0) {
            ui->lib_focus_panel = MZT_LP_QUEUE;
            mzt_blur_all_text_inputs(ui);
            rs_queue_end_drag(ui);
            mzt_rs_queue_cancel_action(ui);
            if (rm->is_separator) {
                open_queue_separator_ctx_menu(ui, mx, my, st, true);
            } else {
                open_queue_ctx_menu(ui, mx, my, NULL, st, true);
            }
            return true;
        }
        mzt_rs_queue_sync(ui, st);
        const mzt_track *track = rs_queue_track_at(st, rm->global_index);
        if (track == NULL || rm->occurrence_id[0] == '\0' ||
            strcmp(rm->occurrence_id, track->occurrence_id) != 0) return false;
        ui->lib_focus_panel = MZT_LP_QUEUE;
        mzt_blur_all_text_inputs(ui);
        rs_queue_end_drag(ui);
        mzt_rs_queue_cancel_action(ui);
        if (!ush_selection_contains(ui->rs_queue_sel, (size_t)rm->global_index)) {
            rs_queue_select(ui, rm->global_index, USH_MOD_NONE);
        }
        open_queue_ctx_menu(ui, mx, my, rm, st, true);
        return true;
    }
    if (rhit == ID_RS_QUEUE_PANE || rhit == ID_RS_QUEUE_LIST || rhit == ID_RS_QUEUE_HDR) {
        ui->lib_focus_panel = MZT_LP_QUEUE;
        mzt_blur_all_text_inputs(ui);
        rs_queue_end_drag(ui);
        mzt_rs_queue_cancel_action(ui);
        open_queue_ctx_menu(ui, mx, my, NULL, st, true);
        return true;
    }

    /* 8. Explorer drawer rows */
    if (ui->view == MZT_VIEW_LIBRARY &&
        rhit >= ID_EXPLORER_ROW_BASE && rhit < ID_EXPLORER_ROW_BASE + (uint64_t)ui->vis_drawer_row_count) {
        int dt = (int)(rhit - ID_EXPLORER_ROW_BASE);
        /* The drawer shows no selection. One left in the hidden table is not meant. */
        mzt_sel_clear(ui);
        open_track_ctx_menu(ui, mx, my, &ui->vis_drawer_rows[dt], st);
        return true;
    }

    if (ui->view == MZT_VIEW_FILES) {
        const mzt_files_hit *hit = mzt_files_hit_at(ui, mx, my);
        bool row_hit = hit != NULL && (hit->kind == MZT_FILES_HIT_TILE || hit->kind == MZT_FILES_HIT_COLUMN_ROW);
        bool folder_hit = hit != NULL && hit->path != NULL &&
            (hit->kind == MZT_FILES_HIT_PLACE || hit->kind == MZT_FILES_HIT_TREE_OPEN ||
             hit->kind == MZT_FILES_HIT_CRUMB || hit->kind == MZT_FILES_HIT_UNPIN ||
             hit->kind == MZT_FILES_HIT_TREE_TOGGLE);
        if (row_hit || folder_hit) {
            int row = !row_hit || ui->files_restore_pending ? -1
                    : hit->kind == MZT_FILES_HIT_TILE ? hit->index : files_row_of(ui, hit->path);
            if (row >= 0 && row < ui->files_entry_count) {
                open_files_row_menu(ui, mx, my, row, st);
            } else if (hit->path != NULL && (folder_hit || hit->is_dir)) {
                mzt_visible_row_meta rm = {.global_index = -1, .catalog_index = -1, .is_dir = true};
                cat_copy(rm.path, sizeof(rm.path), hit->path);
                cat_copy(rm.title, sizeof(rm.title), hit->path);
                open_files_ctx_menu(ui, mx, my, &rm, hit->path, st);
            } else if (hit->path != NULL && hit->dir != NULL) {
                files_visit_directory(ui, st, hit->dir, files_target_freeroam(ui, st, hit->dir), hit->path);
            }
            return true;
        }
        if (rhit == ID_FILES_CANVAS || rhit == ID_FILES_SIDE || rhit == ID_FILES_PREVIEW) {
            open_files_ctx_menu(ui, mx, my, NULL, NULL, st);
            return true;
        }
    }

    /* 9. Main rows (Queue vs Files vs Track views; preserve multi-select if right-clicked row is selected) */
    if (ui->vis_row_count > 0 && rhit >= ID_ROW_BASE && rhit < ID_ROW_BASE + (uint64_t)ui->vis_row_count * UINT64_C(16)) {
        if (ui->view == MZT_VIEW_PLAYLISTS) {
            if (!mzt_playlist_rows_current(ui, st) ||
                (ui->playlist_frame_serial && ui->playlist_frame_serial != st->playlist_tracks_serial)) return false;
            ui->playlist_items_focused = true;
        }
        int slot = (int)((rhit - ID_ROW_BASE) / 16ULL);
        const mzt_visible_row_meta *rm = (slot >= 0 && slot < ui->vis_row_count) ? &ui->vis_rows[slot] : NULL;
        if (rm != NULL && (rm->is_skeleton || rm->is_held)) return false;
        if (rm != NULL && (rm->is_separator || rm->global_index < 0)) {
            if (ui->view == MZT_VIEW_QUEUE) {
                if (rm->is_separator) {
                    open_queue_separator_ctx_menu(ui, mx, my, st, false);
                } else {
                    open_queue_ctx_menu(ui, mx, my, NULL, st, false);
                }
            }
            return true;
        }
        if (rm != NULL && rm->global_index >= 0 && !mzt_sel_contains(ui, rm->global_index)) {
            mzt_sel_set_single(ui, rm->global_index);
        }
        if (ui->view == MZT_VIEW_QUEUE) {
            open_queue_ctx_menu(ui, mx, my, rm, st, false);
        } else if (ui->view == MZT_VIEW_FILES) {
            open_files_ctx_menu(ui, mx, my, rm, NULL, st);
        } else {
            open_track_ctx_menu(ui, mx, my, rm, st);
        }
        return true;
    }
    if (rhit == ID_LIST_VIEWPORT || rhit == ID_LIST_ROW_AREA || rhit == ID_TABLE_PANE) {
        if (ui->view == MZT_VIEW_QUEUE) {
            open_queue_ctx_menu(ui, mx, my, NULL, st, false);
            return true;
        }
        if (ui->view == MZT_VIEW_FILES) {
            open_files_ctx_menu(ui, mx, my, NULL, NULL, st);
            return true;
        }
        if (ui->view == MZT_VIEW_SEARCH) {
            mzt_ctx_menu_begin(ui, mx, my);
            mzt_ctx_menu_add_item(ui, "Search ranking...", NULL, CTX_SEARCH_RANKING, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Semantic search...", "Ctrl+S", CTX_SEARCH_SEMANTIC, 0, NULL);
            mzt_ctx_menu_add_item(ui, "Rebuild search index", "F5", CTX_SEARCH_REBUILD_INDEX, 0, NULL);
            return true;
        }
    }

    return false;
}

static bool demo_library_group_matches(const mzt_cat_track *track, const char *mode, const char *label) {
    if (strcmp(mode, "genre") == 0) return strcmp(track->genre, label) == 0;
    if (strcmp(mode, "year") == 0) return strcmp(track->year, label) == 0;
    if (strcmp(mode, "label") == 0) return strcmp(track->label, label) == 0;
    if (strcmp(mode, "directory") == 0) return strcmp(track->parent_dir, label) == 0;
    if (strcmp(mode, "album_artist") == 0 || strcmp(mode, "album_artist_combined") == 0) {
        const char *artist = track->album_artist[0] ? track->album_artist : track->artist;
        return strcmp(artist, label) == 0;
    }
    return strcmp(track->artist, label) == 0;
}

static bool queue_library_selection_ex(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                       mzt_library_queue_action action, const char *facet_key,
                                       const char *artist, const mzt_cat_album *albums, size_t count,
                                       const char *placement) {
    if (ipc == NULL || st == NULL) return false;
    const char *mode = mzt_effective_group_mode(ui);
    if (st->conn == MZT_CONN_CONNECTED) {
        const char **keys = count > 0U ? malloc(count * sizeof(*keys)) : NULL;
        if (count > 0U && keys == NULL) return false;
        for (size_t i = 0; i < count; ++i) {
            keys[i] = albums[i].selection_key[0] ? albums[i].selection_key : albums[i].album;
        }
        bool ok = mzt_ipc_queue_library_ex(ipc, action, mode, facet_key, keys, count, placement);
        free(keys);
        if (ok) mzt_ui_set_notice(ui, "Loading library tracks");
        return ok;
    }
    if (st->conn != MZT_CONN_DEMO || ui->catalog.track_count <= 0) return false;

    const char **paths = malloc((size_t)ui->catalog.track_count * sizeof(*paths));
    if (paths == NULL) return false;
    size_t n = 0;
    for (int i = 0; i < ui->catalog.track_count; ++i) {
        const mzt_cat_track *track = &ui->catalog.tracks[i];
        if (track->path[0] == '\0') continue;
        bool matches = count == 0U && demo_library_group_matches(track, mode, artist);
        for (size_t j = 0; j < count && !matches; ++j) {
            matches = strcmp(albums[j].album, track->album) == 0 &&
                demo_library_group_matches(track, "album_artist", albums[j].artist);
        }
        if (matches) paths[n++] = track->path;
    }
    bool ok = mzt_ipc_queue_library_paths_ex(ipc, action, paths, n, placement);
    if (n == 0U) mzt_ui_set_notice(ui, "No playable tracks in the selected library items");
    free(paths);
    return ok;
}

static bool queue_library_selection(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                    mzt_library_queue_action action, const char *facet_key,
                                    const char *artist, const mzt_cat_album *albums, size_t count) {
    return queue_library_selection_ex(ui, ipc, st, action, facet_key, artist, albums, count, NULL);
}

/* Runs an action from a menu, after a prompt when it takes text. */
static void run_extension_action(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, const char *extension_id,
                                 const char *action_id, const char *label, bool needs_input) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    for (size_t i = 0; st && i < st->extension_count; ++i) {
        const mzt_ext_info *ext = &st->extensions[i];
        if (strcmp(ext->id, extension_id)) continue;
        for (int j = 0; j < ext->action_count; ++j) {
            const mzt_ext_action_def *action = &ext->actions[j];
            if (strcmp(action->id, action_id) || action->needs_input != needs_input ||
                !mzt_ext_action_can_invoke(ext, action)) continue;
            if (needs_input) {
                open_text_prompt_modal(ui, MZT_PROMPT_EXTENSION_ACTION, label, "Action input",
                                       "Enter text", "Run", "", false, 0, NULL, win);
                cat_copy(ui->prompt_extension_id, sizeof(ui->prompt_extension_id), extension_id);
                cat_copy(ui->prompt_extension_action, sizeof(ui->prompt_extension_action), action_id);
                return;
            }
            if (mzt_ipc_extensions_invoke(ipc, extension_id, action_id, NULL)) return;
        }
    }
    mzt_ui_set_notice(ui, "Extension action is unavailable");
}

static void import_files_directory(mzt_ui *ui, mzt_ipc *ipc, const char *target) {
    if (mzt_ipc_files_import_directory(ipc, target)) {
        mzt_ui_set_notice(ui, "Importing directory into library");
    }
}

/* Playlists come and go while a sidebar menu is open. Find the one it was
 * opened on, or -1 once it is gone. */
static int playlist_menu_index(const mzt_ipc_state *st, int index, int64_t id, const char *core_id) {
    if (st == NULL || st->conn != MZT_CONN_CONNECTED) return index;
    for (int i = -1; i < (int)st->playlist_count; ++i) {
        const int candidate = i < 0 ? index : i;
        if (candidate < 0 || (size_t)candidate >= st->playlist_count) continue;
        const mzt_playlist_info *pl = &st->playlists[candidate];
        if (pl->id == id && strcmp(pl->core_id, core_id) == 0) return candidate;
    }
    return -1;
}

static bool exec_ctx_item(mzt_ui *ui, const mzt_ctx_item *item_ptr, mzt_ipc *ipc, SDL_Window *win) {
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;

    if (ui == NULL || !ui->ctx_menu.open || item_ptr == NULL) return false;
    const mzt_ctx_item it = *item_ptr;
    if (it.is_sep || it.is_header || it.disabled) return false;

    char t_path[PATH_MAX], t_conn[128], t_title[192], t_occ[128], t_artist[192], t_album_artist[192], t_album[192];
    cat_copy(t_path, sizeof(t_path), ui->ctx_menu.files_path[0] ? ui->ctx_menu.files_path : ui->ctx_menu.target_path);
    cat_copy(t_conn, sizeof(t_conn), ui->ctx_menu.target_conn_id);
    cat_copy(t_title, sizeof(t_title), ui->ctx_menu.target_title);
    cat_copy(t_occ, sizeof(t_occ), ui->ctx_menu.target_occ);
    cat_copy(t_artist, sizeof(t_artist), ui->ctx_menu.target_artist);
    cat_copy(t_album_artist, sizeof(t_album_artist), ui->ctx_menu.target_album_artist);
    cat_copy(t_album, sizeof(t_album), ui->ctx_menu.target_album);
    int t_row = ui->ctx_menu.target_row;
    int t_pl = ui->ctx_menu.target_playlist_idx;
    int64_t t_item = ui->ctx_menu.target_playlist_item_id;
    const uint64_t playlist_serial = ui->ctx_menu.target_playlist_serial;
    const float ctx_ax = ui->ctx_menu.anchor_x;
    const float ctx_ay = ui->ctx_menu.anchor_y;

    mzt_ctx_menu_close(ui);
    if (ui->open_menu_idx >= 0) mzt_close_all_popups(ui);

    switch ((mzt_ctx_action)it.action_id) {
    case CTX_PL_PLAY:
    case CTX_PL_PLAY_ALT:
    case CTX_PL_PLAY_NEXT:
    case CTX_PL_ADD_QUEUE:
    case CTX_PL_REMOTE_PUSH:
    case CTX_PL_RENAME:
    case CTX_PL_DELETE:
        t_pl = playlist_menu_index(st, t_pl, t_item, t_occ);
        if (t_pl < 0) {
            mzt_ui_set_notice(ui, "This playlist no longer exists");
            return true;
        }
        break;
    default: break;
    }

    if (ui->ctx_menu.rs_queue &&
        (mzt_ctx_action)it.action_id != MZT_CTX_QUEUE_HIDE_SEPARATOR &&
        (mzt_ctx_action)it.action_id != MZT_CTX_QUEUE_CANCEL_RADIO &&
        (mzt_ctx_action)it.action_id != MZT_CTX_QUEUE_RETRY_RADIO) {
        if (st != NULL && ((t_row >= 0 && !mzt_queue_slice_current(st)) || ui->rs_queue_conn != st->conn ||
            ui->rs_queue_incarnation != st->incarnation || ui->rs_queue_revision != st->queue_revision)) {
            mzt_rs_queue_sync(ui, st);
            return true;
        }
        mzt_ctx_action action = (mzt_ctx_action)it.action_id;
        if (rs_queue_single_action(action) || action == CTX_Q_REMOVE || action == CTX_Q_COPY ||
            action == CTX_Q_CUT || action == CTX_TRACK_ADD_PLAYLIST) {
            rs_queue_start_action(ui, ipc, win, action, t_row, -1);
            return true;
        }
        if (action == CTX_Q_MOVE_TOP || action == CTX_Q_MOVE_BOTTOM || action == CTX_Q_MOVE_AFTER_PLAYING ||
            action == CTX_Q_MOVE_UP || action == CTX_Q_MOVE_DOWN) {
            if (st != NULL) rs_queue_move_action(ui, ipc, st, action);
            return true;
        }
        if (action == CTX_Q_PASTE) {
            (void)queue_paste_clipboard_at(ui, ipc, t_row);
            return true;
        }
    }

    /* These entries read the playing song, which can change while the menu is open. */
    if ((it.action_id == CTX_PB_GO_TO_ARTIST || it.action_id == CTX_PB_GO_TO_ALBUM ||
         it.action_id == CTX_PB_RATING_PREF || it.action_id == CTX_PB_PROPERTIES) &&
        st != NULL && strcmp(t_occ, st->current_occurrence_id) != 0) {
        mzt_ui_set_notice(ui, "Menu item changed. Open the menu again.");
        return true;
    }

    if (it.action_id >= CTX_EXT_PLAY && it.action_id <= CTX_EXT_RATE_DETAIL &&
        st && (ui->ext_menu_content != st->ext_content_id || ui->ext_menu_cached != st->ext_cached ||
               ui->ext_menu_items_rev != st->ext_items_rev)) {
        mzt_ui_set_notice(ui, "Catalogue changed. Select the item again.");
        return true;
    }
    switch ((mzt_ctx_action)it.action_id) {
    case CTX_COL_TOGGLE: {
        mzt_col_table *ctbl = mzt_ui_col_table_for_view(ui, ui->view);
        if (ctbl == NULL) ctbl = &ui->layout.track_cols;
        int ti = mzt_col_table_find_kind(ctbl, (mzt_col_kind)it.arg_int);
        if (ti >= 0) {
            ctbl->cols[ti].visible = !ctbl->cols[ti].visible;
            if (ctbl == &ui->layout.track_cols) mzt_layout_sync_cols_from_table(&ui->layout);
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    }
    case CTX_COL_PRIORITY: {
        int ck = it.arg_int / 4;
        int pr = it.arg_int % 4;
        mzt_col_table *ctbl = mzt_ui_col_table_for_view(ui, ui->view);
        if (ctbl == NULL) ctbl = &ui->layout.track_cols;
        int ti = mzt_col_table_find_kind(ctbl, (mzt_col_kind)ck);
        if (ti >= 0 && pr >= MZT_COL_KEEP && pr <= MZT_COL_HIDE_EARLY) {
            ctbl->cols[ti].priority = (mzt_col_priority)pr;
            mzt_ui_persist_workspace_runtime(ui);
        }
        return true;
    }
    case CTX_QUEUE_PLAY_NEXT_BADGE:
        ui->hide_queue_play_next_badge = !ui->hide_queue_play_next_badge;
        return true;
    case CTX_QUEUE_PLAY_NEXT_TITLE:
        ui->show_queue_play_next_title = !ui->show_queue_play_next_title;
        return true;
    case CTX_QUEUE_LIVE_MIRROR:
        if (ui->queue_linked) (void)mzt_ipc_set_live_mirror(ipc, !ui->queue_live_mirror);
        return true;
    case CTX_COL_OPTIONS:
        mzt_dialogs_open(ui, MZT_DLG_COLUMN_OPTIONS, ipc, win);
        return true;
    case CTX_ART_MODE_SEPARATE:
        toggle_tracks_art_separate(ui);
        return true;
    case CTX_ART_MODE_INLINE:
        toggle_tracks_art_inline(ui);
        return true;
    case CTX_ART_FIT:
        ui->layout.tracks_art_fit = (mzt_art_fit)it.arg_int;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_COL_RESET:
        mzt_ui_reset_col_table_for_view(ui, ui->view);
        ui->layout.tracks_art_mode = MZT_ART_SEPARATE;
        ui->layout.tracks_art_fit = MZT_ART_FIT;
        mzt_ui_persist_workspace_runtime(ui);
        mzt_ui_set_notice(ui, "Reset table columns to defaults");
        return true;

    case CTX_ARTIST_PLAY_ALL:
    case CTX_ARTIST_PLAY_NEXT:
    case CTX_ARTIST_ADD_QUEUE: {
        mzt_library_queue_action action = it.action_id == CTX_ARTIST_PLAY_ALL ? MZT_LIBRARY_QUEUE_PLAY
            : it.action_id == CTX_ARTIST_PLAY_NEXT ? MZT_LIBRARY_QUEUE_NEXT : MZT_LIBRARY_QUEUE_APPEND;
        (void)queue_library_selection(ui, ipc, st, action, ui->ctx_menu.target_library_key,
                                      t_artist, NULL, 0U);
        return true;
    }
    case CTX_ARTIST_RADIO:
        if (ipc != NULL && t_artist[0] != '\0') mzt_ipc_start_artist_radio(ipc, t_artist);
        return true;
    case CTX_GROUP_BY:
        apply_library_group_mode(ui, it.arg_str);
        return true;
    case CTX_ARTIST_SHOW_COUNTS:
        ui->layout.artists_show_counts = !ui->layout.artists_show_counts;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_ARTIST_RESET_LAYOUT:
        ui->layout.artist_sidebar_width = 197.0f;
        ui->layout.artists_row_height = 18;
        ui->layout.artists_show_counts = true;
        /* A selected genre or year does not name an album artist. */
        if (strcmp(mzt_effective_group_mode(ui), "album_artist") != 0) apply_library_group_mode(ui, "album_artist");
        else mzt_ui_persist_workspace_runtime(ui);
        return true;

    case CTX_ALBUM_PLAY:
    case CTX_ALBUM_PLAY_ALT:
    case CTX_ALBUM_PLAY_NEXT:
    case CTX_ALBUM_ADD_QUEUE: {
        mzt_library_queue_action action = (it.action_id == CTX_ALBUM_PLAY || it.action_id == CTX_ALBUM_PLAY_ALT)
            ? MZT_LIBRARY_QUEUE_PLAY
            : it.action_id == CTX_ALBUM_PLAY_NEXT ? MZT_LIBRARY_QUEUE_NEXT : MZT_LIBRARY_QUEUE_APPEND;
        const char *placement = (it.action_id == CTX_ALBUM_PLAY_ALT && it.arg_str[0] != '\0') ? it.arg_str : NULL;
        mzt_cat_album album = {0};
        cat_copy(album.album, sizeof(album.album), t_album);
        cat_copy(album.artist, sizeof(album.artist), t_artist);
        cat_copy(album.selection_key, sizeof(album.selection_key), ui->ctx_menu.target_library_key);
        (void)queue_library_selection_ex(ui, ipc, st, action, "", "", &album, 1U, placement);
        return true;
    }
    case CTX_ALBUM_ADD_PLAYLIST:
        open_album_playlist_picker(ui, ipc, st);
        return true;
    case CTX_ALBUM_RADIO:
        if (ipc != NULL) mzt_ipc_start_radio(ipc, t_path[0] ? t_path : NULL);
        return true;
    case CTX_ALBUM_SORT:
        apply_library_album_sort(ui, it.arg_str);
        return true;
    case CTX_ALBUM_SORT_DESC:
        ui->layout.albums_sort_desc = !ui->layout.albums_sort_desc;
        ui->live_lib_init_requested = false;
        ui->cat_cache_valid = false;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_ALBUM_REVERSE_GROUPS:
        ui->layout.albums_reverse_groups = !ui->layout.albums_reverse_groups;
        ui->live_lib_init_requested = false;
        ui->cat_cache_valid = false;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_ALBUM_ALIGN:
        cat_copy(ui->layout.albums_text_align, sizeof(ui->layout.albums_text_align),
                 it.arg_str[0] ? it.arg_str : "center");
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_ALBUM_MARK_ALL:
        mzt_album_mark_all(ui);
        return true;
    case CTX_ALBUM_UNMARK_ALL:
        mzt_album_mark_clear(ui);
        return true;
    case CTX_ALBUM_CLEAR_RATING:
        if (ipc != NULL && t_album[0] != '\0') {
            mzt_ipc_rate_album(ipc, t_artist, t_album, ui->ctx_menu.target_library_key, 0, true);
        }
        return true;

    case CTX_TRACK_PLAY:
    case CTX_TRACK_PLAY_ALT: {
        const char *placement = (it.action_id == CTX_TRACK_PLAY_ALT && it.arg_str[0] != '\0') ? it.arg_str : NULL;
        if (ui->view == MZT_VIEW_PLAYLISTS) {
            if (st != NULL && st->conn == MZT_CONN_CONNECTED && !ui->selected_is_snapshot) {
                t_row = playlist_menu_row(ui, st, t_row, t_item, t_occ, t_path);
                if (t_row < 0) {
                    mzt_ui_set_notice(ui, "This track is no longer in the playlist");
                    return true;
                }
            }
            if (placement != NULL && !ui->selected_is_snapshot) {
                const mzt_playlist_info *pl = active_playlist(ui, st);
                const mzt_playlist_track *pt = active_playlist_track(ui, st, t_row);
                if (pl != NULL && pt != NULL && playlist_item_playable(pt)) {
                    (void)mzt_ipc_playlist_play_ex(ipc, pl->id, pl->core_id, pt->ordinal, placement);
                }
                return true;
            }
            (void)play_row_in_active_view(ui, ipc, t_row);
            return true;
        }
        if (ui->view == MZT_VIEW_FILES) {
            if (t_row >= 0 && t_row < ui->files_entry_count &&
                !strcmp(t_path, ui->files_entries[t_row].full_path)) {
                if (placement != NULL && !ui->files_entries[t_row].is_dir && ui->files_entries[t_row].is_audio) {
                    (void)mzt_ipc_play_file_ex(ipc, t_path, placement);
                } else {
                    (void)play_row_in_active_view(ui, ipc, t_row);
                }
            }
            return true;
        }
        if (ipc != NULL) {
            if (t_path[0] != '\0') mzt_ipc_play_file_ex(ipc, t_path, placement);
            else if (t_occ[0] != '\0' || t_row >= 0) mzt_ipc_queue_jump(ipc, t_occ, t_row);
        }
        return true;
    }
    case CTX_TRACK_PLAY_NEXT: {
        const char **paths = NULL;
        size_t n = collect_selected_paths(ui, st, t_path, &paths);
        if (ipc != NULL && n > 0U) {
            mzt_ipc_queue_play_next_paths(ipc, paths, n);
            mzt_ui_set_notice(ui, n > 1U ? "Queued selected tracks next" : "Queued track next");
        }
        free((void *)paths);
        return true;
    }
    case CTX_TRACK_ADD_QUEUE: {
        const char **paths = NULL;
        size_t n = collect_selected_paths(ui, st, t_path, &paths);
        if (ipc != NULL && n > 0U) {
            mzt_ipc_queue_append_paths(ipc, paths, n);
            mzt_ui_set_notice(ui, n > 1U ? "Added selected tracks to queue" : "Added to queue");
        }
        free((void *)paths);
        return true;
    }
    case CTX_TRACK_ADD_PLAYLIST: {
        const char **paths = NULL;
        size_t n = collect_selected_paths(ui, st, t_path, &paths);
        if (n > 0U) {
            open_add_to_playlist_for_paths_ex(ui, ipc, st, paths, n, t_conn, win);
        }
        free((void *)paths);
        return true;
    }
    case CTX_TRACK_REMOVE_FROM_PL:
        /* A refresh that drops a selected entry clears the selection. */
        if (ui->selected_row_count == 0 && st != NULL && playlist_serial != st->playlist_tracks_serial) {
            mzt_ui_set_notice(ui, "Playlist changed. Select the tracks again.");
            return true;
        }
        (void)remove_selected_playlist_rows(ui, ipc, t_row);
        return true;
    case CTX_TRACK_RADIO:
        if (ipc != NULL) mzt_ipc_start_radio(ipc, t_path[0] ? t_path : NULL);
        return true;
    case CTX_TRACK_NEVER_RADIO:
        if (ipc != NULL && t_path[0] != '\0') {
            mzt_ipc_track_flags_set(ipc, t_path, "never_radio", it.arg_int != 0);
        }
        return true;
    case CTX_TRACK_NO_LEARN:
        if (ipc != NULL && t_path[0] != '\0') {
            mzt_ipc_track_flags_set(ipc, t_path, "no_learn", it.arg_int != 0);
        }
        return true;
    case CTX_TRACK_RATE: {
        if (t_title[0] != '\0') cat_set_rating(&ui->catalog, t_title, it.arg_int);
        const char *rp = t_path[0] ? t_path : (st != NULL && st->current_path[0] ? st->current_path : NULL);
        const char *rc = t_conn[0] ? t_conn : (t_path[0] == '\0' && st != NULL && st->current_ext_connection_id[0] ? st->current_ext_connection_id : NULL);
        if (ipc != NULL) mzt_ipc_rate_track_ex(ipc, rp, rc, it.arg_int, it.arg_int == 0);
        return true;
    }
    case CTX_TRACK_LIKE: {
        ui->track_preference = 1;
        const char *rp = t_path[0] ? t_path : (st != NULL && st->current_path[0] ? st->current_path : NULL);
        const char *rc = t_conn[0] ? t_conn : (t_path[0] == '\0' && st != NULL && st->current_ext_connection_id[0] ? st->current_ext_connection_id : NULL);
        if (ipc != NULL) mzt_ipc_prefer_track_ex(ipc, rp, rc, "like");
        return true;
    }
    case CTX_TRACK_DISLIKE: {
        ui->track_preference = -1;
        const char *rp = t_path[0] ? t_path : (st != NULL && st->current_path[0] ? st->current_path : NULL);
        const char *rc = t_conn[0] ? t_conn : (t_path[0] == '\0' && st != NULL && st->current_ext_connection_id[0] ? st->current_ext_connection_id : NULL);
        if (ipc != NULL) mzt_ipc_prefer_track_ex(ipc, rp, rc, "dislike");
        return true;
    }
    case CTX_TRACK_COPY_PATH:
        if (t_path[0] != '\0') {
            (void)SDL_SetClipboardText(t_path);
            mzt_ui_set_notice(ui, "Copied path to clipboard");
        }
        return true;
    case CTX_TRACK_PROPERTIES: {
        mzt_dialogs_open_track_properties_ex(ui, t_path, t_conn, ipc, win);
        return true;
    }
    case CTX_SEARCH_RANKING:
        mzt_dialogs_open(ui, MZT_DLG_RANKING, ipc, win);
        return true;
    case CTX_SEARCH_SEMANTIC:
        mzt_dialogs_open(ui, MZT_DLG_SEMANTIC_SEARCH, ipc, win);
        return true;
    case CTX_SEARCH_REBUILD_INDEX:
        if (ipc != NULL) (void)mzt_ipc_search_rebuild_index(ipc);
        ui->live_search_dirty = true;
        ui->live_search_dirty_ms = 0.0;
        mzt_ui_set_notice(ui, "Rebuilding search index...");
        return true;

    case CTX_Q_PLAY:
        if (ipc != NULL) mzt_ipc_queue_jump(ipc, t_occ, t_row);
        return true;
    case CTX_Q_LOCATE_SOURCE: {
        const mzt_track *track = st ? mzt_ipc_queue_item_at(st, t_row) : NULL;
        const mzt_track_navigation *held = &ui->ctx_menu.target_navigation;
        if (!track || track->index != t_row || track->missing || st->queue_slice_revision != st->queue_revision ||
            strcmp(t_occ, track->occurrence_id) || strcmp(t_conn, track->ext_connection_id) ||
            strcmp(t_path, track->path) || !same_source(&held->source, &track->navigation.source) ||
            !same_entity(&held->album, &track->navigation.album)) source_unavailable(ui);
        else locate_source(ui, ipc, st, held, t_occ, track->ext_id, t_conn, true);
        return true;
    }
    case CTX_Q_GO_TO_ALBUM:
    case CTX_Q_GO_TO_ARTIST: {
        const bool album = it.action_id == CTX_Q_GO_TO_ALBUM;
        const mzt_track_navigation *nav = &ui->ctx_menu.target_navigation;
        mzt_entity_link link;
        bool has_link = false;
        if (album) {
            if (nav->album.key[0] != '\0') {
                link = nav->album;
                has_link = true;
            }
        } else {
            has_link = resolve_track_nav_artist_link(nav, it.arg_int, &link);
        }
        if (has_link) {
            (void)mzt_ipc_open_track_entity(ipc, t_occ, album, &link);
        } else if (nav->local_library) {
            const mzt_track *track = st != NULL ? mzt_ipc_queue_item_at(st, t_row) : NULL;
            if (track != NULL && track->navigation.local_library && strcmp(track->occurrence_id, t_occ) == 0) {
                if (album) navigate_to_album(ui, track->artist, track->album_artist, track->album,
                                             track->navigation.source.album);
                else navigate_to_artist(ui, track->artist);
            }
        }
        return true;
    }
    case CTX_Q_EXT_RADIO:
        ui->last_ext_radio_session = ui->ctx_menu.target_navigation.radio;
        if (!mzt_ipc_start_extension_radio(ipc, t_occ, &ui->ctx_menu.target_navigation.radio))
            mzt_ui_set_notice_ex(ui, "Could not request Extension Radio", true, false, 3500);
        return true;
    case CTX_Q_MOVE_TOP:
    case CTX_Q_MOVE_BOTTOM:
    case CTX_Q_MOVE_AFTER_PLAYING:
        if (ipc != NULL) queue_move_selection(ui, ipc, (mzt_ctx_action)it.action_id, -1);
        return true;
    case CTX_Q_CUT:
        (void)cut_selected_tracks(ui, ipc, st, t_row);
        return true;
    case CTX_Q_COPY:
        (void)queue_copy_selected(ui, st, t_path);
        return true;
    case CTX_Q_PASTE:
        (void)queue_paste_clipboard_at(ui, ipc, t_row);
        return true;
    case CTX_Q_REMOVE:
        (void)remove_selected_queue_rows(ui, ipc, t_occ, t_row);
        return true;
    case CTX_Q_TOGGLE_AUTOPLAY:
        ui->autoplay_enabled = !ui->autoplay_enabled;
        if (ipc != NULL) mzt_ipc_queue_set_autoplay(ipc, ui->autoplay_enabled);
        mzt_ui_set_notice(ui, ui->autoplay_enabled ? "Autoplay enabled" : "Autoplay disabled");
        return true;
    case CTX_Q_OPEN_AUTOPLAY_SOURCES:
        mzt_ctx_menu_begin(ui, ctx_ax, ctx_ay);
        mzt_ctx_menu_add_header(ui, "Autoplay source");
        populate_autoplay_source_menu(ui, st);
        return true;
    case CTX_Q_SET_AUTOPLAY_SOURCE: {
        const char *src_id = it.arg_str[0] != '\0' ? it.arg_str : "auto";
        if (ipc != NULL) mzt_ipc_queue_set_autoplay_source(ipc, src_id);
        char notice_buf[320];
        snprintf(notice_buf, sizeof(notice_buf), "Autoplay source: %s", it.label[0] != '\0' ? it.label : src_id);
        mzt_ui_set_notice(ui, notice_buf);
        return true;
    }
    case CTX_Q_UNDO:
        if (ipc != NULL) mzt_ipc_queue_undo(ipc);
        return true;
    case CTX_Q_REDO:
        if (ipc != NULL) mzt_ipc_queue_redo(ipc);
        return true;
    case CTX_Q_DEDUP:
        if (ipc != NULL) mzt_ipc_queue_deduplicate(ipc);
        return true;
    case CTX_Q_CLEAR_PN:
        if (ipc != NULL) mzt_ipc_queue_collapse_play_next(ipc);
        return true;
    case CTX_Q_CLEAR:
        mzt_dialogs_confirm(ui, MZT_CONFIRM_CLEAR_QUEUE, NULL, ipc, win);
        return true;
    case CTX_Q_SAVE_AS:
        open_text_prompt_modal(ui, MZT_PROMPT_SAVE_QUEUE_AS, "Save queue as",
                               "Saved queue name", "Saved queue name",
                               "Save", "", false, 0, NULL, win);
        return true;
    case MZT_CTX_QUEUE_HIDE_SEPARATOR:
        if (st != NULL && ui->queue_sep_index > 0 && ui->queue_sep_index < st->queue_total) {
            ui->queue_sep_hidden = true;
            ui->queue_sep_hidden_connection = st->connection_generation;
            ui->queue_sep_hidden_incarnation = st->incarnation;
            cat_copy(ui->queue_sep_hidden_session, sizeof(ui->queue_sep_hidden_session), st->queue_session_id);
            cat_copy(ui->queue_sep_hidden_run, sizeof(ui->queue_sep_hidden_run), st->queue_autoplay_run);
            ui->queue_sep_hidden_gen_count = st->queue_total - ui->queue_sep_index;
        }
        return true;
    case MZT_CTX_QUEUE_CANCEL_RADIO:
        if (ipc != NULL && ui->ctx_menu.radio_request_id > 0) {
            (void)mzt_ipc_queue_radio_cancel(ipc, ui->ctx_menu.radio_request_id);
        }
        return true;
    case MZT_CTX_QUEUE_RETRY_RADIO:
        if (ui->ctx_menu.radio_request_id > 0) {
            (void)queue_retry_failed_radio(ui, ipc, st, ui->ctx_menu.radio_request_id);
        }
        return true;

    case CTX_PL_WORKFLOW:
        return mzt_ui_execute_menu_action(ui, (mzt_menu_action)it.arg_int, ipc, win);
    case CTX_PL_EDIT_MATCH:
    case CTX_PL_EDIT_COMMENT:
    case CTX_PL_INSPECT_MATCHES:
    case CTX_PL_MOVE: {
        if (it.action_id != CTX_PL_INSPECT_MATCHES && !mzt_playlist_edits_allowed(ui, st)) return true;
        const mzt_playlist_info *playlist = active_playlist(ui, st);
        const mzt_playlist_track *item = active_playlist_track(ui, st, t_row);
        if (item == NULL || item->item_id != t_item || strcmp(item->occurrence_id, t_occ) != 0) return true;
        if (it.action_id == CTX_PL_EDIT_MATCH) mzt_dialogs_open_playlist_add(ui, playlist, item, ipc, win);
        else if (it.action_id == CTX_PL_EDIT_COMMENT)
            mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EDIT_COMMENT, playlist, item, NULL, ipc, win);
        else if (it.action_id == CTX_PL_INSPECT_MATCHES)
            mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_MATCHES, playlist, item, NULL, ipc, win);
        else {
            if (playlist_serial != st->playlist_tracks_serial) return true;
            const int gap = it.arg_int == 2 ? (int)st->playlist_track_count : 0;
            (void)commit_playlist_move(ui, ipc, t_row, gap, abs(it.arg_int) == 1 ? it.arg_int : 0);
        }
        return true;
    }
    case CTX_PL_PLAY:
    case CTX_PL_PLAY_ALT:
        if (ipc != NULL && st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            const char *placement = (it.action_id == CTX_PL_PLAY_ALT && it.arg_str[0] != '\0') ? it.arg_str : NULL;
            mzt_ipc_playlist_play_ex(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id, -1, placement);
        }
        return true;
    case CTX_PL_PLAY_NEXT:
        if (ipc != NULL && st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id, true);
        }
        return true;
    case CTX_PL_ADD_QUEUE:
        if (ipc != NULL && st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[t_pl].id, st->playlists[t_pl].core_id, false);
        }
        return true;
    case CTX_PL_NEW:
        open_text_prompt_modal(ui, MZT_PROMPT_NEW_PLAYLIST, "New playlist",
                               "Playlist name", "Playlist name",
                               "Create", "", false, 0, NULL, win);
        return true;
    case CTX_PL_REMOTE_PUSH:
        if (ipc != NULL && st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            const mzt_playlist_info *pl = &st->playlists[t_pl];
            mzt_dialogs_open_remote_push_playlist(ui, pl->id, pl->core_id, pl->name, ipc, win);
        }
        return true;
    case CTX_PL_REMOTE_CREATE:
        if (ipc != NULL) mzt_dialogs_open_remote_create(ui, ipc, win);
        return true;
    case CTX_PL_RENAME:
        if (st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            const mzt_playlist_info *tpl = &st->playlists[t_pl];
            bool target_stale = st->conn == MZT_CONN_CONNECTED &&
                (ui->pl_switch_holding ||
                 (st->playlist_tracks_stale &&
                  (tpl->core_id[0] ? strcmp(tpl->core_id, st->loaded_playlist_core_id) == 0
                                   : tpl->id > 0 && tpl->id == st->loaded_playlist_id)));
            if (target_stale) {
                mzt_ui_set_notice(ui, "Playlist is refreshing. Wait before editing.");
                return true;
            }
            open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename playlist",
                                   "Playlist name", "Playlist name",
                                   "Rename", tpl->name, true,
                                   tpl->id, tpl->core_id, win);
        } else if (t_pl >= 0 && t_pl < 5) {
            open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename playlist",
                                   "Playlist name", "Playlist name",
                                   "Rename", mzt_demo_playlist_name(t_pl), true,
                                   (int64_t)(t_pl + 1), NULL, win);
        }
        return true;
    case CTX_PL_DELETE:
        if (ipc != NULL && st != NULL && t_pl >= 0 && (size_t)t_pl < st->playlist_count) {
            const mzt_playlist_info *tpl = &st->playlists[t_pl];
            bool target_stale = st->conn == MZT_CONN_CONNECTED &&
                (ui->pl_switch_holding ||
                 (st->playlist_tracks_stale &&
                  (tpl->core_id[0] ? strcmp(tpl->core_id, st->loaded_playlist_core_id) == 0
                                   : tpl->id > 0 && tpl->id == st->loaded_playlist_id)));
            if (target_stale) {
                mzt_ui_set_notice(ui, "Playlist is refreshing. Wait before editing.");
                return true;
            }
            mzt_dialogs_confirm(ui, MZT_CONFIRM_DELETE_PLAYLIST, tpl, ipc, win);
        }
        return true;
    case CTX_PL_RESTORE_SNAP: {
        const char *skey = it.arg_str[0] != '\0' ? it.arg_str : t_occ;
        if (skey[0] == '\0' && st != NULL && t_pl >= 0 && (size_t)t_pl < st->snapshot_count) {
            skey = st->snapshots[t_pl].key;
        }
        if (ipc != NULL && skey[0] != '\0') {
            mzt_ipc_snapshot_restore(ipc, skey, -1);
            mzt_ui_set_notice(ui, "Loaded snapshot into queue");
        }
        return true;
    }
    case CTX_PL_REMOVE_SNAP: {
        const char *skey = it.arg_str[0] != '\0' ? it.arg_str : t_occ;
        if (skey[0] == '\0' && st != NULL && t_pl >= 0 && (size_t)t_pl < st->snapshot_count) {
            skey = st->snapshots[t_pl].key;
        }
        mzt_confirm_playlist *saved = ipc != NULL && skey[0] != '\0' ? calloc(1U, sizeof(*saved)) : NULL;
        if (saved != NULL) {
            saved->snapshot = true;
            cat_copy(saved->key, sizeof(saved->key), skey);
            mzt_dialogs_confirm_playlist_selection(ui, saved, 1U, ipc, win);
        }
        return true;
    }
    case CTX_PL_MULTI_DELETE:
        confirm_sidebar_delete(ui, ipc, st, win);
        return true;
    case CTX_PL_MULTI_PLAY:
    case CTX_PL_MULTI_PLAY_NEXT:
    case CTX_PL_MULTI_ADD_QUEUE: {
        if (ipc != NULL && st != NULL) {
            bool first_played = false;
            for (int k = 0; k < ui->pl_sb_sel_count; ++k) {
                int eidx = ui->pl_sb_sel_rows[k];
                if (eidx < 0 || eidx >= ui->pl_sb_count) continue;
                const mzt_pl_sb_entry *ent = &ui->pl_sb_entries[eidx];
                if (ent->kind == MZT_PL_SB_PLAYLIST && ent->index >= 0 && (size_t)ent->index < st->playlist_count) {
                    const mzt_playlist_info *pl = &st->playlists[ent->index];
                    if (it.action_id == CTX_PL_MULTI_PLAY) {
                        if (!first_played) {
                            mzt_ipc_playlist_play(ipc, pl->id, pl->core_id, -1);
                            first_played = true;
                        } else {
                            mzt_ipc_playlist_enqueue(ipc, pl->id, pl->core_id, false);
                        }
                    } else if (it.action_id == CTX_PL_MULTI_PLAY_NEXT) {
                        mzt_ipc_playlist_enqueue(ipc, pl->id, pl->core_id, true);
                    } else if (it.action_id == CTX_PL_MULTI_ADD_QUEUE) {
                        mzt_ipc_playlist_enqueue(ipc, pl->id, pl->core_id, false);
                    }
                } else if (ent->kind == MZT_PL_SB_SNAPSHOT && ent->key[0] != '\0') {
                    if (it.action_id == CTX_PL_MULTI_PLAY && !first_played) {
                        mzt_ipc_snapshot_restore(ipc, ent->key, -1);
                        first_played = true;
                    }
                }
            }
        }
        return true;
    }

    case CTX_FILES_REVIEW_RATINGS:
        mzt_dialogs_open_rating_review(ui, t_path, ipc, win);
        return true;
    case CTX_RATING_REVIEW:
        mzt_dialogs_open_rating_review(ui, NULL, ipc, win);
        return true;
    case CTX_RATING_SYNC: {
        const char *scope = it.arg_int == 0 ? "track" : it.arg_int == 1 ? "artist" : "all";
        char artist[1156], args[1230];
        const char *name = ui->selected_facet[0] ? ui->selected_facet : st != NULL ? st->current_artist : "";
        if (!mzt_json_quote(name, artist, sizeof(artist))) return true;
        snprintf(args, sizeof(args), "{\"scope\":\"%s\",\"artist\":%s}", scope, artist);
        const bool sent = mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "rating-tags-sync", args);
        if (sent && st != NULL && st->portable_annotations) {
            mzt_dialogs_open_rating_review(ui, it.arg_int == 0 ? st->current_path : NULL, ipc, win);
        } else if (sent) {
            mzt_ui_set_notice(ui, "Rating tag sync requested");
        }
        return true;
    }
    case CTX_SCAN_POWER: {
        char args[64];
        snprintf(args, sizeof(args), "{\"power\":\"%.16s\"}", it.arg_str);
        (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SCAN_CONFIG, "library-scan-config", args);
        return true;
    }
    case CTX_AUDIO_ANALYSIS:
        mzt_dialogs_open(ui, MZT_DLG_AUDIO_ANALYSIS, ipc, win);
        return true;
    case CTX_DUPLICATE_COPIES:
        mzt_dialogs_open(ui, MZT_DLG_DUPLICATE_COPIES, ipc, win);
        return true;
    case CTX_TRACK_CLEAR_PREF:
        (void)mzt_ipc_prefer_track_ex(ipc, t_path, t_conn, "clear");
        return true;
    case CTX_TRACK_CLEAR_OVERRIDE:
        if (st != NULL && st->portable_annotations) {
            char path[3076], conn[772], args[3920];
            if (!mzt_json_quote(t_path, path, sizeof(path)) || !mzt_json_quote(t_conn, conn, sizeof(conn))) return true;
            snprintf(args, sizeof(args), "{\"path\":%s,\"extension_connection_id\":%s}", path, conn);
            (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_ACTION, "personal-annotation-clear-rating", args);
        } else {
            if (t_title[0] != '\0') cat_set_rating(&ui->catalog, t_title, 0);
            if (t_path[0]) (void)mzt_ipc_rate_track_ex(ipc, t_path, t_conn, 0, true);
        }
        return true;
    case CTX_TRACK_ANNOTATION:
        mzt_dialogs_open_annotation(ui, t_path, t_conn, ipc, win);
        return true;
    case CTX_TRACK_EPHEMERAL:
        (void)mzt_ipc_queue_ephemeral(ipc, t_path, t_conn, it.arg_int != 0);
        return true;
    case CTX_REMOVE_MISSING_LIBRARY:
        mzt_dialogs_confirm(ui, MZT_CONFIRM_REMOVE_MISSING, NULL, ipc, win);
        return true;
    case CTX_FILES_SORT:
        cat_copy(ui->layout.files_sort_field, sizeof(ui->layout.files_sort_field),
                 it.arg_str[0] ? it.arg_str : "name");
        mzt_files_preserve_selection(ui);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_FILES_SORT_DESC:
        ui->layout.files_sort_desc = !ui->layout.files_sort_desc;
        mzt_files_preserve_selection(ui);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_FILES_SORT_REV_GROUPS:
        ui->layout.files_sort_reverse_groups = !ui->layout.files_sort_reverse_groups;
        mzt_files_preserve_selection(ui);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case CTX_FILES_KB_PROFILE:
        if (it.arg_str[0] != '\0') {
            mzt_kb_set_profile(&ui->kb, MZT_KB_SCOPE_EXPLORER, it.arg_str);
            mzt_ui_save_keybinds(ui);
            mzt_ui_set_notice(ui, "Updated file explorer key bindings");
        }
        return true;
    case CTX_FILES_SET_START_DIR:
        if (strlen(ui->files_current_path) >= sizeof(ui->layout.files_start_dir)) {
            mzt_ui_set_notice(ui, "This folder's path is too long for a start directory");
            return true;
        }
        cat_copy(ui->layout.files_start_dir, sizeof(ui->layout.files_start_dir), ui->files_current_path);
        mzt_ui_persist_workspace_runtime(ui);
        mzt_ui_set_notice(ui, "Set current directory as start directory");
        return true;
    case CTX_FILES_PIN:
        files_set_pinned(ui, t_path, !files_is_pinned(ui, t_path));
        return true;
    case CTX_FILES_PLAY_DIR:
        files_folder_action(ui, ipc, t_path, MZT_FILES_HIT_PLAY);
        return true;
    case CTX_FILES_NEXT_DIR:
        files_folder_action(ui, ipc, t_path, MZT_FILES_HIT_PLAY_NEXT);
        return true;
    case CTX_FILES_QUEUE_DIR:
        files_folder_action(ui, ipc, t_path, MZT_FILES_HIT_QUEUE);
        return true;
    case CTX_FILES_SCAN_DIR:
        import_files_directory(ui, ipc, it.arg_int != 0 && t_path[0] ? t_path : ui->files_current_path);
        return true;

    case CTX_RS_INFO_COPY: {
        mzt_active_track_labels labels = mzt_get_active_track_labels(st);
        if (labels.title[0] != '\0' || labels.artist[0] != '\0') {
            char text[384];
            snprintf(text, sizeof(text), "%s%s%s", labels.artist,
                     labels.artist[0] && labels.title[0] ? " - " : "", labels.title);
            (void)SDL_SetClipboardText(text);
            mzt_ui_set_notice(ui, "Copied track information");
        }
        return true;
    }
    case CTX_RS_INFO_CONFIGURE:
        mzt_dialogs_open(ui, MZT_DLG_TRACK_INFO_CFG, ipc, win);
        return true;

    case CTX_NAV_CUSTOMIZE:
        ui->active_modal = MZT_MODAL_CUSTOMIZE_TABS;
        return true;
    case CTX_NAV_HIDE:
        ui->layout.show_nav_bar = false;
        mzt_ui_persist_workspace_runtime(ui);
        return true;

    case CTX_PB_GO_TO_ALBUM:
    case CTX_PB_GO_TO_ARTIST: {
        bool album = it.action_id == CTX_PB_GO_TO_ALBUM;
        if (st != NULL) {
            const mzt_track_navigation *nav = &st->current_navigation;
            mzt_entity_link link;
            bool has_link = false;
            if (album) {
                if (nav->album.key[0] != '\0') {
                    link = nav->album;
                    has_link = true;
                }
            } else {
                has_link = resolve_track_nav_artist_link(nav, it.arg_int, &link);
            }
            if (has_link) {
                (void)mzt_ipc_open_track_entity(ipc, st->current_occurrence_id, album, &link);
                return true;
            }
            if (st->current_ext_id[0] != '\0' && !nav->local_library) {
                mzt_ui_set_notice(ui, album ? "Album link is unavailable" : "Artist link is unavailable");
                return true;
            }
        }
        mzt_active_track_labels labels = mzt_get_active_track_labels(st);
        if (album && labels.album[0] != '\0')
            navigate_to_album(ui, labels.artist, playing_album_artist(st), labels.album,
                              st != NULL ? st->current_navigation.source.album : "");
        if (!album && labels.artist[0] != '\0') navigate_to_artist(ui, labels.artist);
        return true;
    }
    case CTX_PB_FIND_LIBRARY:
        if (!st || strcmp(t_occ, st->current_occurrence_id) ||
            !same_source(&ui->ctx_menu.target_navigation.source, &st->current_navigation.source) ||
            !same_entity(&ui->ctx_menu.target_navigation.album, &st->current_navigation.album))
            source_unavailable(ui);
        else locate_playing(ui, ipc, st);
        return true;
    case CTX_TRACK_GO_TO_ALBUM:
    case CTX_TRACK_GO_TO_ARTIST: {
        const bool album = it.action_id == CTX_TRACK_GO_TO_ALBUM;
        const mzt_track_navigation *nav = &ui->ctx_menu.target_navigation;
        mzt_entity_link link;
        bool has_link = false;
        if (album) {
            if (nav->album.key[0] != '\0') {
                link = nav->album;
                has_link = true;
            }
        } else {
            has_link = resolve_track_nav_artist_link(nav, it.arg_int, &link);
        }
        if (has_link) {
            (void)mzt_ipc_open_track_entity(ipc, t_occ, album, &link);
        } else if (album && t_album[0] != '\0') {
            navigate_to_album(ui, t_artist, t_album_artist, t_album, nav->source.album);
        } else if (!album && t_artist[0] != '\0') {
            navigate_to_artist(ui, t_artist);
        }
        return true;
    }
    case CTX_TRACK_BROWSE:
    case CTX_Q_BROWSE:
    case CTX_FILES_SHOW:
    case CTX_HIST_SHOW_FILE:
    case CTX_PB_OPEN_DIR: {
        const char *file = t_path;
        if (it.action_id == CTX_TRACK_BROWSE) file = track_file(ui, st, t_row, it.arg_int, t_path);
        if (it.action_id == CTX_Q_BROWSE) file = queue_file(st, t_row, t_occ);
        if (it.action_id == CTX_FILES_SHOW) file = files_row_path(ui, st, t_row);
        if (it.action_id == CTX_HIST_SHOW_FILE && st != NULL && st->conn == MZT_CONN_CONNECTED)
            file = track_file(ui, st, t_row, it.arg_int, t_path);
        if (it.action_id == CTX_PB_OPEN_DIR)
            file = st && !strcmp(t_occ, st->current_occurrence_id) ? player_file(st) : NULL;
        char identity[128];
        if (!file || strcmp(file, t_path) || !local_file_identity(file, identity, sizeof(identity)) ||
            strcmp(identity, it.arg_str)) {
            mzt_ui_set_notice(ui, "Local file changed or unavailable");
        } else if (it.action_id == CTX_FILES_SHOW || it.action_id == CTX_HIST_SHOW_FILE) {
            if (!show_in_file_manager(file)) mzt_ui_set_notice(ui, "File manager unavailable");
        } else {
            open_containing_dir(ui, st, file);
        }
        return true;
    }
    case CTX_PB_RATING_PREF:
        mzt_dialogs_open(ui, MZT_DLG_ANNOTATION_DETAILS, ipc, win);
        return true;
    case CTX_PB_PROPERTIES:
        mzt_dialogs_open(ui, MZT_DLG_TRACK_PROPERTIES, ipc, win);
        return true;
    case CTX_RADIO_ADVENTUROUS:
        ui->menu_adventurous = !ui->menu_adventurous;
        if (ipc != NULL) mzt_ipc_radio_set_adventurous(ipc, ui->menu_adventurous);
        return true;
    case CTX_RADIO_CUSTOMIZE:
        mzt_dialogs_open(ui, MZT_DLG_RADIO_CUSTOM, ipc, win);
        return true;
    case CTX_RADIO_TASTE_PROFILE:
        mzt_dialogs_open(ui, MZT_DLG_TASTE_PROFILE, ipc, win);
        return true;
    case CTX_RADIO_RANKING:
        mzt_dialogs_open(ui, MZT_DLG_RANKING, ipc, win);
        return true;
    case CTX_STOP_AFTER:
        return mzt_ui_execute_menu_action(ui, (mzt_menu_action)it.arg_int, ipc, win);

    case CTX_EXT_PLAY:
    case CTX_EXT_PLAY_ALT:
    case CTX_EXT_PLAY_NEXT:
    case CTX_EXT_ENQUEUE:
    case CTX_EXT_RADIO: {
        const char *act_name = "play_now";
        const char *notice = "Playing item";
        const char *placement = (it.action_id == CTX_EXT_PLAY_ALT && it.arg_str[0] != '\0') ? it.arg_str : NULL;
        if (it.action_id == CTX_EXT_PLAY_NEXT) { act_name = "play_next"; notice = "Queued item to play next"; }
        else if (it.action_id == CTX_EXT_ENQUEUE) { act_name = "enqueue"; notice = "Added item to queue"; }
        else if (it.action_id == CTX_EXT_RADIO) { act_name = "start-radio"; notice = "Started radio from item"; }
        int idx = it.arg_int >= 0 ? it.arg_int : t_row;
        size_t sel_n = mzt_ext_sel_count(ui);
        if (sel_n > 1U && st != NULL && st->ext_item_count > 0U) {
            int *sel_rows = (int *)malloc(sel_n * sizeof(*sel_rows));
            int *ipc_rows = (int *)malloc(sel_n * sizeof(*ipc_rows));
            if (sel_rows != NULL && ipc_rows != NULL) {
                size_t got = mzt_ext_sel_copy_rows(ui, sel_rows, sel_n);
                size_t out_n = 0U;
                for (size_t k = 0U; k < got; ++k) {
                    int r = sel_rows[k];
                    if (r >= 0 && (size_t)r < st->ext_item_count) {
                        ipc_rows[out_n++] = st->ext_items[r].row_index >= 0 ? st->ext_items[r].row_index : r;
                    }
                }
                if (ipc != NULL && st->ext_route_open && out_n > 0U) {
                    (void)mzt_ipc_ext_catalogue_direct_action_rows_ex(ipc, act_name, ipc_rows, out_n,
                                                                      st->ext_in_detail, 0, false, placement);
                }
            }
            free(sel_rows);
            free(ipc_rows);
            mzt_ui_set_notice(ui, notice);
            return true;
        }
        int target_idx = idx;
        if (sel_n == 1U) {
            int one = -1;
            if (mzt_ext_sel_copy_rows(ui, &one, 1U) == 1U && one >= 0) target_idx = one;
        }
        if (it.action_id == CTX_EXT_PLAY || it.action_id == CTX_EXT_PLAY_ALT) {
            ext_trigger_quick_play_ex(ui, ipc, st, target_idx, placement);
            return true;
        }
        if (ipc != NULL && st != NULL && st->ext_route_open &&
            target_idx >= 0 && (size_t)target_idx < st->ext_item_count) {
            const mzt_ext_item *eitem = &st->ext_items[target_idx];
            const char *eff_act = act_name;
            if (!eitem->playable && mzt_ext_item_is_playable_collection(eitem)) {
                if (it.action_id == CTX_EXT_PLAY_NEXT) eff_act = "play-collection-next";
                else if (it.action_id == CTX_EXT_ENQUEUE) eff_act = "enqueue-collection";
            }
            (void)mzt_ipc_ext_catalogue_direct_action_item(ipc, eff_act, eitem, st->ext_in_detail);
        }
        mzt_ui_set_notice(ui, notice);
        return true;
    }
    case CTX_EXT_ADD_TO_PLAYLIST: {
        if (st != NULL && st->ext_item_count > 0U) {
            const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
            const char *eid = (st->ext_active_id[0] != '\0') ? st->ext_active_id
                            : (aext != NULL ? aext->id : "");
            const char *conn = st->ext_connection_id[0] != '\0' ? st->ext_connection_id
                             : st->ext_page_session.connection_id;
            size_t sel_n = mzt_ext_sel_count(ui);
            size_t cap = sel_n > 0U ? sel_n : 1U;
            int *rows = (int *)malloc(cap * sizeof(*rows));
            size_t n_rows = 0U;
            if (rows != NULL) {
                if (sel_n > 0U) {
                    n_rows = mzt_ext_sel_copy_rows(ui, rows, cap);
                } else {
                    int idx = it.arg_int >= 0 ? it.arg_int : t_row;
                    if (idx >= 0 && (size_t)idx < st->ext_item_count) rows[n_rows++] = idx;
                }
                mzt_playlist_add_item *items = (mzt_playlist_add_item *)calloc(
                    n_rows > 0U ? n_rows : 1U, sizeof(*items));
                size_t n_items = 0U;
                if (items != NULL) {
                    for (size_t k = 0U; k < n_rows; ++k) {
                        int r = rows[k];
                        if (r < 0 || (size_t)r >= st->ext_item_count) continue;
                        const mzt_ext_item *eitem = &st->ext_items[r];
                        const char *dk = eitem->delivering_key[0] != '\0' ? eitem->delivering_key : eitem->key;
                        if (eid[0] != '\0' && dk[0] != '\0') {
                            mzt_playlist_add_item *dst = &items[n_items];
                            mzt_ext_format_media_uri(eid, dk, dst->path, sizeof(dst->path));
                            if (dst->path[0] != '\0') {
                                if (conn[0] != '\0')
                                    cat_copy(dst->ext_connection_id, sizeof(dst->ext_connection_id), conn);
                                cat_copy(dst->recording_id, sizeof(dst->recording_id), eitem->recording_id);
                                cat_copy(dst->title, sizeof(dst->title), eitem->title);
                                cat_copy(dst->artist, sizeof(dst->artist), eitem->artist);
                                cat_copy(dst->album, sizeof(dst->album), eitem->album);
                                dst->duration_sec = eitem->duration_sec;
                                dst->catalogue_row = eitem->row_index >= 0 ? eitem->row_index : r;
                                uint64_t serial = eitem->item_serial > 0U ? eitem->item_serial
                                    : (st->ext_in_detail ? st->ext_detail_serial : st->ext_page_serial);
                                if (st->ext_route_open && !st->ext_cached &&
                                    st->ext_route_id[0] != '\0' && serial > 0U) {
                                    cat_copy(dst->catalogue_route, sizeof(dst->catalogue_route), st->ext_route_id);
                                    dst->catalogue_serial = serial;
                                    dst->catalogue_detail = st->ext_in_detail;
                                    dst->has_catalogue_coords = true;
                                }
                                n_items++;
                            }
                        }
                    }
                    if (n_items > 0U) {
                        (void)mzt_ui_set_add_pl_items(ui, items, (int)n_items);
                        activate_add_pl_modal(ui, st, win);
                        ensure_add_pl_lists_loaded(ipc, st);
                    } else {
                        mzt_ui_set_notice(ui, "No playable items in selection");
                    }
                }
                free(items);
                free(rows);
            }
        }
        return true;
    }
    case CTX_EXT_DETAIL: {
        int idx = it.arg_int >= 0 ? it.arg_int : t_row;
        if (st != NULL && idx >= 0 && (size_t)idx < st->ext_item_count) {
            mzt_ext_visit_detail(ui, ipc, st, &st->ext_items[idx]);
        } else {
            mzt_ext_item demo_it;
            memset(&demo_it, 0, sizeof(demo_it));
            cat_copy(demo_it.title, sizeof(demo_it.title), t_title[0] != '\0' ? t_title : "Details");
            cat_copy(demo_it.kind, sizeof(demo_it.kind), "album");
            mzt_ext_visit_detail(ui, ipc, st, &demo_it);
        }
        return true;
    }
    case CTX_EXT_GO_TO_ALBUM:
    case CTX_EXT_GO_TO_ARTIST: {
        if (st != NULL) {
            const mzt_ext_item *src = (it.arg_int < 0)
                ? (st->ext_has_detail_root ? &st->ext_detail_root : NULL)
                : ((size_t)it.arg_int < st->ext_item_count ? &st->ext_items[it.arg_int] : NULL);
            if (src != NULL) {
                mzt_ext_item nav_it;
                memset(&nav_it, 0, sizeof(nav_it));
                if (it.action_id == CTX_EXT_GO_TO_ALBUM && src->release_key[0] != '\0') {
                    cat_copy(nav_it.service, sizeof(nav_it.service), src->release_service);
                    cat_copy(nav_it.item_type, sizeof(nav_it.item_type), src->release_item);
                    cat_copy(nav_it.key, sizeof(nav_it.key), src->release_key);
                    cat_copy(nav_it.kind, sizeof(nav_it.kind), "album");
                    cat_copy(nav_it.title, sizeof(nav_it.title),
                             src->release_title[0] != '\0' ? src->release_title : "Album");
                    mzt_ext_visit_detail(ui, ipc, st, &nav_it);
                } else if (it.action_id == CTX_EXT_GO_TO_ARTIST) {
                    const mzt_ext_credit *chosen = NULL;
                    int limit = src->credit_count < MZT_EXT_MAX_CREDITS ? src->credit_count : MZT_EXT_MAX_CREDITS;
                    if (it.arg_str[0] != '\0') {
                        for (int ci = 0; ci < limit; ++ci) {
                            if (src->credits[ci].has_artist &&
                                strcmp(src->credits[ci].artist_key, it.arg_str) == 0) {
                                chosen = &src->credits[ci];
                                break;
                            }
                        }
                    }
                    if (chosen == NULL) {
                        for (int ci = 0; ci < limit; ++ci) {
                            if (src->credits[ci].has_artist && src->credits[ci].artist_key[0] != '\0') {
                                chosen = &src->credits[ci];
                                break;
                            }
                        }
                    }
                    if (chosen != NULL) {
                        cat_copy(nav_it.service, sizeof(nav_it.service), chosen->artist_service);
                        cat_copy(nav_it.item_type, sizeof(nav_it.item_type), chosen->artist_item);
                        cat_copy(nav_it.key, sizeof(nav_it.key), chosen->artist_key);
                        cat_copy(nav_it.kind, sizeof(nav_it.kind), "artist");
                        cat_copy(nav_it.title, sizeof(nav_it.title),
                                 chosen->name[0] != '\0' ? chosen->name : "Artist");
                        mzt_ext_visit_detail(ui, ipc, st, &nav_it);
                    } else if (src->artist_key[0] != '\0') {
                        cat_copy(nav_it.service, sizeof(nav_it.service), src->artist_service);
                        cat_copy(nav_it.item_type, sizeof(nav_it.item_type), src->artist_item);
                        cat_copy(nav_it.key, sizeof(nav_it.key), src->artist_key);
                        cat_copy(nav_it.kind, sizeof(nav_it.kind), "artist");
                        cat_copy(nav_it.title, sizeof(nav_it.title),
                                 src->artist_name[0] != '\0' ? src->artist_name : "Artist");
                        mzt_ext_visit_detail(ui, ipc, st, &nav_it);
                    }
                }
            }
        }
        return true;
    }
    case CTX_EXT_COMP_ACTION:
        if (st != NULL && it.arg_int >= 0 && (size_t)it.arg_int < st->ext_action_count) {
            ext_invoke_component_action(ui, ipc, st, &st->ext_actions[it.arg_int]);
        } else if (ipc != NULL && st != NULL && st->ext_route_open && it.arg_str[0] != '\0') {
            const mzt_ext_item *ref_it = (t_row >= 0 && (size_t)t_row < st->ext_item_count)
                ? &st->ext_items[t_row] : NULL;
            (void)mzt_ipc_ext_catalogue_direct_action_item(ipc, it.arg_str, ref_it, st->ext_in_detail);
        }
        return true;
    case CTX_EXT_DETAIL_DIRECT:
        if (ipc != NULL && st != NULL && st->ext_route_open && it.arg_str[0] != '\0') {
            (void)mzt_ipc_ext_catalogue_direct_action_root(ipc, it.arg_str);
            mzt_ui_set_notice(ui, "Action queued");
        }
        return true;
    case CTX_EXT_REFRESH_DETAIL:
        if (ipc != NULL && st != NULL && st->ext_route_open) {
            if (st->ext_in_detail && st->ext_detail_root.key[0] != '\0') {
                (void)mzt_ipc_ext_catalogue_detail(ipc, st->ext_detail_root.service,
                                                   st->ext_detail_root.item_type,
                                                   st->ext_detail_root.key,
                                                   st->ext_detail_root.kind);
            } else if (ui->ext_nav_count > 0) {
                const mzt_ext_nav_entry *top = &ui->ext_nav_stack[ui->ext_nav_count - 1];
                (void)mzt_ipc_ext_catalogue_detail(ipc, top->service, top->item_type,
                                                   top->key, top->kind);
            }
        }
        return true;
    case CTX_EXT_SAVE_PLAYLIST_COPY:
        if (ipc != NULL && st != NULL && st->ext_route_open && !st->ext_cached &&
            st->ext_in_detail && st->ext_detail_serial > 0) {
            if (mzt_ipc_observed_save(ipc, st->ext_route_id, st->ext_detail_serial)) {
                ui->observed.save_serial = st->workflows[MZT_WORKFLOW_OBS_SAVE].serial;
            } else {
                mzt_ui_set_notice(ui, st->workflows[MZT_WORKFLOW_OBS_SAVE].pending
                                      ? "Already saving playlist copy"
                                      : "Could not save playlist copy");
            }
        }
        return true;
    case CTX_EXT_RATE_DETAIL:
        if (ipc != NULL && st != NULL && st->ext_in_detail && st->ext_has_detail_root) {
            const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
            const char *eid = (st->ext_active_id[0] != '\0') ? st->ext_active_id
                            : (aext != NULL ? aext->id : "");
            const char *dk = st->ext_detail_root.delivering_key[0] != '\0'
                ? st->ext_detail_root.delivering_key : st->ext_detail_root.key;
            char uri[512];
            mzt_ext_format_media_uri(eid, dk, uri, sizeof(uri));
            if (uri[0] != '\0') {
                const char *ecid = st->ext_connection_id[0] != '\0' ? st->ext_connection_id : NULL;
                (void)mzt_ipc_rate_track_ex(ipc, uri, ecid, it.arg_int, it.arg_int == 0);
                mzt_ui_set_notice(ui, it.arg_int == 0 ? "Rating cleared" : "Rating updated");
            }
        }
        return true;
    case CTX_EXT_HUB_REFRESH:
        if (ipc != NULL && st != NULL && st->ext_route_open) {
            if (st->ext_in_detail && st->ext_detail_root.key[0] != '\0') {
                (void)mzt_ipc_ext_catalogue_detail(ipc, st->ext_detail_root.service,
                                                   st->ext_detail_root.item_type,
                                                   st->ext_detail_root.key,
                                                   st->ext_detail_root.kind);
            } else if (st->ext_search_active_query[0] != '\0') {
                (void)mzt_ipc_ext_catalogue_search(ipc, st->ext_search_active_query, NULL);
            } else {
                const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest
                                : (st->ext_destination[0] != '\0' ? st->ext_destination : "home");
                (void)mzt_ipc_ext_catalogue_browse(ipc, dst, NULL);
            }
        }
        mzt_ui_set_notice(ui, "Refreshed");
        return true;
    case CTX_EXT_HUB_CUSTOMIZE_TABS:
        ui->active_modal = MZT_MODAL_EXT_CUSTOMIZE_TABS;
        return true;
    case CTX_EXT_HUB_CUSTOMIZE_SHELVES:
        ui->active_modal = MZT_MODAL_EXT_CUSTOMIZE_SHELVES;
        return true;
    case CTX_EXT_HUB_EXT_ACTION:
        run_extension_action(ui, ipc, win, t_occ, it.arg_str, it.label, it.arg_int != 0);
        return true;
    case CTX_EXT_HUB_SWITCH_ACCOUNT:
        if (ipc != NULL && st != NULL && it.arg_int >= 0 && (size_t)it.arg_int < st->ext_account_count) {
            const mzt_ext_account *acc = &st->ext_accounts[it.arg_int];
            const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
            const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : st->ext_active_id;
            if (eid[0] != '\0' && acc->id[0] != '\0') {
                (void)mzt_ipc_ext_account_switch(ipc, eid, acc->id, acc->label, acc->handle);
            }
        }
        return true;
    case CTX_EXT_HUB_MANAGE:
        mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
        return true;
    case CTX_EXT_HUB_SIGN_OUT:
        if (ipc != NULL && st != NULL && st->conn == MZT_CONN_CONNECTED) {
            const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
            if (aext != NULL) {
                for (int ci = 0; ci < aext->connection_count; ++ci) {
                    if (aext->connections[ci].connected && !aext->connections[ci].retired) {
                        if (mzt_ipc_ext_remove_connection(ipc, aext->id,
                                                          aext->connections[ci].connection,
                                                          aext->connections[ci].generation)) {
                            mzt_ui_set_notice(ui, "Signing out...");
                        }
                        break;
                    }
                }
            }
        }
        return true;
    case CTX_EXT_SEC_TOGGLE:
        mzt_ext_sec_toggle_collapsed(ui, it.arg_int);
        return true;
    case CTX_EXT_SEC_HIDE: {
        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
        const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : "demo";
        const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest : "home";
        char skey[128] = "";
        if (st != NULL && it.arg_int >= 0 && (size_t)it.arg_int < st->ext_section_count) {
            mzt_ext_normalize_shelf_key(st->ext_sections[it.arg_int].title, it.arg_int, skey, sizeof(skey));
        } else if (it.arg_int >= 0 && it.arg_int < ui->ext_disc_shelf_count) {
            cat_copy(skey, sizeof(skey), ui->ext_disc_shelves[it.arg_int].key);
        }
        if (skey[0] != '\0') {
            mzt_ext_shelf_set_hidden(ui, eid, dst, skey, true);
            mzt_ext_prefs_save(ui);
            mzt_ui_set_notice(ui, "Shelf hidden");
        }
        return true;
    }
    case CTX_EXT_COL_TOGGLE: {
        mzt_col_kind ck = (mzt_col_kind)it.arg_int;
        if (ck != MZT_CK_TITLE) {
            int ti = mzt_col_table_find_kind(&ui->layout.ext_track_cols, ck);
            if (ti >= 0) {
                ui->layout.ext_track_cols.cols[ti].visible = !ui->layout.ext_track_cols.cols[ti].visible;
                mzt_ui_persist_workspace_runtime(ui);
            }
        }
        return true;
    }

    default:
        return false;
    }
}

bool mzt_ui_invoke_ctx_action(mzt_ui *ui, int item_idx, mzt_ipc *ipc, SDL_Window *win) {
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (ui == NULL || !ui->ctx_menu.open || item_idx < 0 || item_idx >= ui->ctx_menu.count) return false;
    mzt_ctx_sync_track_flags(ui, st);
    const mzt_ctx_item *it = &ui->ctx_menu.items[item_idx];
    if (it->is_sep || it->is_header || it->disabled) return false;
    if (it->has_submenu) {
        if (ui->ctx_menu.open_submenu_parent != item_idx) {
            mzt_ctx_sub_close(ui);
            ui->ctx_menu.open_submenu_parent = item_idx;
        }
        ui->ctx_menu.hover_idx = item_idx;
        return true;
    }
    return exec_ctx_item(ui, it, ipc, win);
}

bool mzt_ui_invoke_ctx_sub_action(mzt_ui *ui, int sub_idx, int item_idx, mzt_ipc *ipc, SDL_Window *win) {
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (ui == NULL || !ui->ctx_menu.open || sub_idx < 0 || sub_idx >= ui->ctx_menu.submenu_count) return false;
    mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[sub_idx];
    if (item_idx < 0 || item_idx >= sub->count) return false;
    mzt_ctx_sync_track_flags(ui, st);
    return exec_ctx_item(ui, &sub->items[item_idx], ipc, win);
}

/* Menus describe the workspace after dismissal. The overlay itself hides
 * editor focus from mzt_active_text_input while it owns the keyboard. */
static bool hint_editor(const mzt_ui *ui) {
    return ui->player_focus != 0 || ui->overlay_opener_input != NULL || (ui->psb_open && ui->psb_input.focused) ||
           ui->lib_active_filter_panel >= 0 ||
           ui->ext_search_input.focused || (ui->view == MZT_VIEW_SEARCH && ui->search_input.focused) ||
           (ui->view == MZT_VIEW_HISTORY &&
            (ui->history_view.inline_input.focused || ui->history_view.thresh_input.focused)) ||
           ui->active_sheet != MZT_SHEET_NONE || ui->active_modal != MZT_MODAL_NONE;
}

static bool before_keymap(const mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod) {
    bool ctrl = (mod & SDL_KMOD_CTRL) != 0, shift = (mod & SDL_KMOD_SHIFT) != 0;
#if MUZAITEN_UMBER_DEV_TOOLS
    if (key == SDLK_F9 || key == SDLK_F12) return true;
#endif
    if (ctrl && ((key == SDLK_Q && !(mod & SDL_KMOD_ALT)) || (!shift && key == SDLK_COMMA) ||
                 (shift && (key == SDLK_A || key == SDLK_T)))) return true;
    if ((ui->view == MZT_VIEW_FILES || ui->view == MZT_VIEW_EXTENSIONS) &&
        mod == SDL_KMOD_ALT && (key == SDLK_LEFT || key == SDLK_RIGHT)) return true;
    bool enter = key == SDLK_RETURN || key == SDLK_KP_ENTER;
    bool move = key == SDLK_UP || key == SDLK_DOWN || key == SDLK_PAGEUP ||
                key == SDLK_PAGEDOWN || key == SDLK_HOME || key == SDLK_END;
    switch (ui->view) {
    case MZT_VIEW_HISTORY: return enter || move || (ctrl && key == SDLK_A);
    case MZT_VIEW_SEARCH:
        return enter || move || key == SDLK_F5 || key == SDLK_TAB || key == SDLK_ESCAPE ||
               key == SDLK_A || key == SDLK_SLASH || (ctrl && (key == SDLK_F || key == SDLK_S ||
               key == SDLK_SPACE || key == SDLK_G || key == SDLK_N || key == SDLK_P));
    case MZT_VIEW_PLAYLISTS:
        /* Sidebar, item and saved-queue commands precede Navigation. */
        if (enter || move || key == SDLK_ESCAPE || key == SDLK_DELETE || key == SDLK_BACKSPACE ||
            key == SDLK_SPACE || key == SDLK_SLASH || key == SDLK_LESS || key == SDLK_GREATER) return true;
        if (ctrl) return key == SDLK_D || key == SDLK_W || key == SDLK_U || key == SDLK_Z ||
                         key == SDLK_G || key == SDLK_A || key == SDLK_S || key == SDLK_F;
        if (mod & SDL_KMOD_ALT) return key == SDLK_W || key == SDLK_N || key == SDLK_P;
        if (key == SDLK_J || key == SDLK_K || key == SDLK_N || key == SDLK_P) return true;
        if (mod) return false;
        if (key == SDLK_A || key == SDLK_C || key == SDLK_I) return true;
        if (ui->playlist_items_focused)
            return key == SDLK_E || key == SDLK_H || key == SDLK_LEFT || key == SDLK_Y;
        return key == SDLK_F2 || key == SDLK_INSERT || key == SDLK_L || key == SDLK_R ||
               key == SDLK_RIGHT || key == SDLK_X || key == SDLK_Z;
    default: return false;
    }
}

/* Rehearse the real matcher, including retired presets and chord prefixes,
 * without starting or completing a chord in the listener's keymap. */
static bool hint_matches(const mzt_ui *ui, const mzt_key_seq *seq, mzt_kb_scope want, const char *action) {
    mzt_keybinds kb = ui->kb;
    mzt_kb_scope local = ui->view == MZT_VIEW_QUEUE ? MZT_KB_SCOPE_QUEUE :
                         ui->view == MZT_VIEW_LIBRARY ? MZT_KB_SCOPE_LIBRARY :
                         ui->view == MZT_VIEW_FILES ? MZT_KB_SCOPE_EXPLORER : MZT_KB_SCOPE_COUNT;
    for (int i = 0; i < seq->count; ++i) {
        SDL_Keycode k = seq->key[i];
        SDL_Keymod m = seq->mod[i];
        if (before_keymap(ui, k, m)) return false;
        mzt_kb_scope scope = i && kb.chord_scope == MZT_KB_SCOPE_NAVIGATION ?
            MZT_KB_SCOPE_NAVIGATION : local;
        mzt_kb_match_result hit = {0};
        if (scope != MZT_KB_SCOPE_COUNT) hit = mzt_kb_match(&kb, scope, k, m, 0);
        if (!hit.consumed && local == MZT_KB_SCOPE_EXPLORER &&
            (k == SDLK_QUESTION || k == SDLK_SLASH ||
             ((m & SDL_KMOD_ALT) && (k == SDLK_N || k == SDLK_P)))) return false;
        if (!hit.consumed && mzt_rs_queue_focused(ui)) {
            mzt_kb_match_result edit = mzt_kb_match(&kb, MZT_KB_SCOPE_QUEUE, k, m, 0);
            if (edit.action_id && (!strcmp(edit.action_id, "remove_selected") ||
                !strcmp(edit.action_id, "undo_edit") || !strcmp(edit.action_id, "redo_edit"))) return false;
        }
        if (!hit.consumed && local == MZT_KB_SCOPE_QUEUE && k == SDLK_O && !m &&
            mzt_kb_action_is_customized(&kb, MZT_KB_SCOPE_QUEUE, "jump_playing") &&
            !mzt_kb_action_is_customized(&kb, MZT_KB_SCOPE_NAVIGATION, "locate_playing")) return false;
        if (!hit.consumed) {
            scope = MZT_KB_SCOPE_NAVIGATION;
            hit = mzt_kb_match(&kb, scope, k, m, 0);
        }
        if (!action) return !hit.consumed;
        if (scope != want) return false;
        if (i + 1 == seq->count) return hit.action_id && !strcmp(hit.action_id, action);
        if (!hit.chord_started) return false;
    }
    return false;
}

static const char *bound_hint(mzt_ui *ui, mzt_kb_scope scope, const char *action) {
    mzt_key_seq keys[MZT_KB_MAX_KEYS_PER_ACTION];
    int n = mzt_kb_effective_keys(&ui->kb, scope, action, keys, MZT_KB_MAX_KEYS_PER_ACTION);
    for (int i = 0; i < n; ++i) {
        if (!hint_matches(ui, &keys[i], scope, action)) continue;
        char text[100];
        mzt_kb_format_seq(&keys[i], text, sizeof(text));
        return mzt_arena_printf(ui, "%s", text);
    }
    return NULL;
}

static bool fallback_available(const mzt_ui *ui, const char *text) {
    mzt_key_seq key;
    return text && mzt_kb_parse_seq(text, &key) && hint_matches(ui, &key, MZT_KB_SCOPE_COUNT, NULL);
}

bool mzt_reference_key_visible(const mzt_ui *ui, int tab, const char *key) {
    if (!key || tab == 4) return true;
    if (tab == 5) {
        if (strcmp(key, "s")) return true;
        mzt_keybinds kb = ui->kb;
        mzt_kb_cancel_chord(&kb);
        return !mzt_kb_match(&kb, MZT_KB_SCOPE_NAVIGATION, SDLK_S, SDL_KMOD_NONE, 0).consumed;
    }
    if (!strcmp(key, "Ctrl+,") || !strcmp(key, "Ctrl+Shift+A") || !strcmp(key, "Ctrl+Shift+T")) return true;
    if (!strcmp(key, "S") && ui->view == MZT_VIEW_PLAYLISTS &&
        ui->playlist_items_focused && !ui->selected_is_snapshot) return false;
    return fallback_available(ui, key);
}

static const char *playlist_hint(const mzt_ui *ui, const mzt_ipc_state *st, mzt_menu_action action) {
    if (ui->view != MZT_VIEW_PLAYLISTS) return NULL;
    if (action == MZT_ACT_PL_NEW) return ui->playlist_items_focused ? NULL : "A";
    if (!active_playlist(ui, st)) return NULL;
    if (action == MZT_ACT_PL_UNDO) return "Ctrl+Z";
    if (action == MZT_ACT_PL_REDO) return "Ctrl+Shift+Z";
    if (ui->playlist_items_focused)
        return action == MZT_ACT_PL_DEDUPE && mzt_playlist_rows_current(ui, st) ? "Ctrl+U" : NULL;
    int row = ui->pl_sb_focus_row;
    if (row < 0 || row >= ui->pl_sb_count || !sidebar_entry_current(&ui->pl_sb_entries[row], st) ||
        ui->pl_sb_entries[row].index != ui->selected_playlist) return NULL;
    if (action == MZT_ACT_PL_RENAME) return "F2";
    return action == MZT_ACT_PL_DELETE && ui->pl_sb_sel_count == 1 && mzt_pl_sb_sel_contains(ui, row)
        ? "Del" : NULL;
}

const char *mzt_menu_key_hint(mzt_ui *ui, const mzt_ipc_state *st, const mzt_menu_entry *e) {
    if (hint_editor(ui)) return NULL;
    switch (e->action_id) {
    case MZT_ACT_QUEUE_SHOW: return bound_hint(ui, MZT_KB_SCOPE_NAVIGATION, "open_queue");
    case MZT_ACT_PL_SHOW: return bound_hint(ui, MZT_KB_SCOPE_NAVIGATION, "open_playlists");
    case MZT_ACT_PB_FIND_LIBRARY: return bound_hint(ui, MZT_KB_SCOPE_NAVIGATION, "locate_playing");
    case MZT_ACT_PL_NEW: case MZT_ACT_PL_RENAME: case MZT_ACT_PL_DELETE:
    case MZT_ACT_PL_UNDO: case MZT_ACT_PL_REDO: case MZT_ACT_PL_DEDUPE:
        return playlist_hint(ui, st, e->action_id);
    case MZT_ACT_SET_PREFS: case MZT_ACT_EXT_MANAGE: case MZT_ACT_SET_STUDIO:
        return e->shortcut;
    case MZT_ACT_LIB_SEMANTIC_SEARCH:
        if (ui->view == MZT_VIEW_SEARCH) return "Ctrl+S";
        return fallback_available(ui, e->shortcut) ? e->shortcut : NULL;
    case MZT_ACT_LIB_SCAN: case MZT_ACT_PB_PLAY_PAUSE: case MZT_ACT_PB_NEXT: case MZT_ACT_PB_PREV:
        return fallback_available(ui, e->shortcut) ? e->shortcut : NULL;
    default: return NULL;
    }
}

const char *mzt_context_key_hint(mzt_ui *ui, const mzt_ipc_state *st, const mzt_ctx_item *it) {
    if (it->disabled || hint_editor(ui)) return NULL;
    int target = ui->ctx_menu.target_row;
    int focus = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    bool items = ui->view == MZT_VIEW_PLAYLISTS && ui->playlist_items_focused && mzt_playlist_rows_current(ui, st);
    bool tracks = ui->view == MZT_VIEW_LIBRARY && ui->lib_focus_panel == MZT_LP_TRACKS && !ui->library_music_explorer;
    if (ui->ctx_menu.rs_queue) {
        if (!mzt_rs_queue_focused(ui) || target != rs_queue_focus_row(ui)) return NULL;
        mzt_key_seq alt_return = {.count = 1, .key = {SDLK_RETURN}, .mod = {SDL_KMOD_ALT}};
        if (it->action_id == CTX_TRACK_PROPERTIES &&
            !mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_LIBRARY, "play_now") &&
            hint_matches(ui, &alt_return, MZT_KB_SCOPE_LIBRARY, "play_now")) return "Alt+Enter";
        return NULL;
    }
    const char *queue = NULL;
    switch (it->action_id) {
    case CTX_PB_FIND_LIBRARY: return bound_hint(ui, MZT_KB_SCOPE_NAVIGATION, "locate_playing");
    case CTX_Q_PLAY: if (target == focus) queue = "play_selected"; break;
    case CTX_Q_MOVE_AFTER_PLAYING: queue = "promote_play_next"; break;
    case CTX_Q_MOVE_TOP: if (focus > 0) queue = "move_item_top"; break;
    case CTX_Q_MOVE_BOTTOM: queue = "move_item_bottom"; break;
    case CTX_Q_CUT: queue = "cut_selected"; break;
    case CTX_Q_COPY: queue = "copy_selected"; break;
    case CTX_Q_PASTE: if (target == focus) queue = "paste_tracks"; break;
    case CTX_Q_REMOVE: if (*it->shortcut) queue = "remove_selected"; break;
    case CTX_Q_UNDO: queue = "undo_edit"; break;
    case CTX_Q_REDO: queue = "redo_edit"; break;
    case CTX_Q_DEDUP: queue = "deduplicate_queue"; break;
    case CTX_Q_CLEAR_PN: queue = "clear_play_next"; break;
    case CTX_Q_CLEAR: queue = "clear_queue"; break;
    case CTX_ALBUM_MARK_ALL: case CTX_ALBUM_UNMARK_ALL:
        return ui->lib_focus_panel == MZT_LP_ALBUMS ? bound_hint(ui, MZT_KB_SCOPE_LIBRARY,
            it->action_id == CTX_ALBUM_MARK_ALL ? "mark_all" : "unmark_all") : NULL;
    case CTX_TRACK_PLAY:
        return ui->view == MZT_VIEW_FILES && target == focus ?
            bound_hint(ui, MZT_KB_SCOPE_EXPLORER, "navigate_in") : NULL;
    case CTX_FILES_SCAN_DIR:
        return it->arg_int && target == focus ? bound_hint(ui, MZT_KB_SCOPE_EXPLORER, "import_directory") : NULL;
    case CTX_TRACK_ADD_PLAYLIST: case CTX_TRACK_PLAY_NEXT: case CTX_TRACK_ADD_QUEUE: {
        const char *act = it->action_id == CTX_TRACK_ADD_PLAYLIST ? "add_to_playlist" :
                          it->action_id == CTX_TRACK_PLAY_NEXT ? "play_next" : "add_to_queue";
        if (tracks) return bound_hint(ui, MZT_KB_SCOPE_LIBRARY, act);
        if (ui->view == MZT_VIEW_FILES) return bound_hint(ui, MZT_KB_SCOPE_EXPLORER, act);
        if (items) return it->shortcut[0] ? it->shortcut : NULL;
        if (it->action_id != CTX_TRACK_ADD_PLAYLIST) return NULL;
        if (ui->view == MZT_VIEW_SEARCH) return "A";
        queue = act;
        break;
    }
    case CTX_TRACK_PROPERTIES:
        if (target != focus) return NULL;
        if (items) return "I";
        return (tracks || ui->view == MZT_VIEW_QUEUE) && fallback_available(ui, "Alt+Return") ? "Alt+Enter" : NULL;
    case CTX_SEARCH_SEMANTIC: case CTX_SEARCH_REBUILD_INDEX:
        return ui->view == MZT_VIEW_SEARCH ? it->shortcut : NULL;
    case CTX_PL_WORKFLOW: return playlist_hint(ui, st, (mzt_menu_action)it->arg_int);
    case CTX_PL_DELETE: return playlist_hint(ui, st, MZT_ACT_PL_DELETE);
    case CTX_PL_RENAME: return playlist_hint(ui, st, MZT_ACT_PL_RENAME);
    case CTX_PL_MULTI_DELETE: return ui->playlist_items_focused ? NULL : "Del";
    case CTX_PL_EDIT_COMMENT: case CTX_PL_EDIT_MATCH: return items && target == focus ? it->shortcut : NULL;
    case CTX_TRACK_REMOVE_FROM_PL: return items ? it->shortcut : NULL;
    default: return NULL;
    }
    return queue && ui->view == MZT_VIEW_QUEUE ? bound_hint(ui, MZT_KB_SCOPE_QUEUE, queue) : NULL;
}

/* ==================== Top 10 Menus Action Dispatch ==================== */

static void set_stop_after(mzt_ui *ui, mzt_ipc *ipc, const char *mode, int value) {
    if (!mzt_ipc_stop_after_set_mode(ipc, mode, value))
        mzt_ui_set_notice(ui, "Could not send Stop After update.");
}

bool mzt_ui_execute_menu_action(mzt_ui *ui, mzt_menu_action action_id, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || action_id == MZT_ACT_NONE) return false;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    if (!mzt_menu_action_enabled(ui, st, action_id)) return false;
    char err[160] = "";
    switch (action_id) {
    /* Library */
    case MZT_ACT_LIB_SCAN:
        if (ipc != NULL) mzt_ipc_library_scan_start(ipc, false);
        mzt_ui_set_notice(ui, "Library scan started");
        break;
    case MZT_ACT_LIB_STOP_SCAN:
        if (ipc != NULL) mzt_ipc_library_scan_cancel(ipc);
        mzt_ui_set_notice(ui, "Library scan stop requested");
        break;
    case MZT_ACT_LIB_FORCE_RESCAN:
        if (ipc != NULL) mzt_ipc_library_scan_start(ipc, true);
        mzt_ui_set_notice(ui, "Full library rescan started");
        break;
    case MZT_ACT_LIB_SOURCE_DIRS:
        mzt_dialogs_open(ui, MZT_DLG_SOURCE_DIRS, ipc, win);
        break;
    case MZT_ACT_LIB_LINK_ROOTS:
        mzt_dialogs_open(ui, MZT_DLG_LINK_ROOTS, ipc, win);
        break;
    case MZT_ACT_LIB_GENRE_CURATION:
        mzt_dialogs_open(ui, MZT_DLG_GENRE_CURATION, ipc, win);
        break;
    case MZT_ACT_LIB_AUDIO_ANALYSIS:
        mzt_ctx_submenu_begin(ui);
        mzt_ctx_menu_add_item(ui, "Analysis settings...", NULL, CTX_AUDIO_ANALYSIS, 0, NULL);
        mzt_ctx_menu_add_item(ui, "Duplicate copies...", NULL, CTX_DUPLICATE_COPIES, 0, NULL);
        return true;
    case MZT_ACT_LIB_SEMANTIC_SEARCH:
        mzt_dialogs_open(ui, MZT_DLG_SEMANTIC_SEARCH, ipc, win);
        break;
    case MZT_ACT_LIB_CHECKPOINTS:
        mzt_dialogs_open(ui, MZT_DLG_CHECKPOINT_RESTORE, ipc, win);
        break;
    case MZT_ACT_LIB_LEGACY_ADOPTION:
        mzt_dialogs_open(ui, MZT_DLG_LEGACY_ADOPTION, ipc, win);
        break;
    case MZT_ACT_LIB_GUESSED_META:
        ui->menu_show_guessed_meta = !ui->menu_show_guessed_meta;
        (void)mzt_ipc_workflow_request(ipc, MZT_WORKFLOW_SCAN_CONFIG, "library-scan-config",
            ui->menu_show_guessed_meta ? "{\"show_placeholders\":true}" : "{\"show_placeholders\":false}");
        return true;
    case MZT_ACT_LIB_OPEN_DIR:
        if (!mzt_native_scan_picker_open(ui, win, st))
            mzt_ui_set_notice(ui, "Cannot open the library directory picker.");
        break;
    case MZT_ACT_LIB_RATING_TAGS: {
        const bool has_track = mzt_ipc_has_active_track(st);
        const bool has_artist = (ui->selected_facet[0] != '\0') || (st != NULL && st->current_artist[0] != '\0');
        mzt_ctx_submenu_begin(ui);
        mzt_ctx_menu_add_item(ui, "Sync current track", NULL, CTX_RATING_SYNC, 0, NULL);
        if (ui->ctx_menu.count > 0) ui->ctx_menu.items[ui->ctx_menu.count - 1].disabled = !has_track;
        mzt_ctx_menu_add_item(ui, "Sync artist", NULL, CTX_RATING_SYNC, 1, NULL);
        if (ui->ctx_menu.count > 0) ui->ctx_menu.items[ui->ctx_menu.count - 1].disabled = !has_artist;
        mzt_ctx_menu_add_item(ui, "Sync all", NULL, CTX_RATING_SYNC, 2, NULL);
        mzt_ctx_menu_add_item(ui, "Review pending ratings...", NULL, CTX_RATING_REVIEW, 0, NULL);
        return true;
    }
    case MZT_ACT_LIB_SCAN_POWER: {
        const char *power = st != NULL && st->scan_power[0] ? st->scan_power : "balanced";
        mzt_ctx_submenu_begin(ui);
        mzt_ctx_menu_add_check(ui, "Background", strcmp(power, "background") == 0, CTX_SCAN_POWER, 0, "background");
        mzt_ctx_menu_add_check(ui, "Balanced", strcmp(power, "balanced") == 0, CTX_SCAN_POWER, 0, "balanced");
        mzt_ctx_menu_add_check(ui, "Turbo", strcmp(power, "turbo") == 0, CTX_SCAN_POWER, 0, "turbo");
        return true;
    }
    case MZT_ACT_LIB_REMOVE_MISSING:
        mzt_dialogs_confirm(ui, MZT_CONFIRM_REMOVE_MISSING, NULL, ipc, win);
        break;
    case MZT_ACT_LIB_MPD:
        mzt_dialogs_open(ui, MZT_DLG_MPD_CONFIG, ipc, win);
        break;

    /* View */
    case MZT_ACT_VIEW_TAB_BAR:
        ui->layout.show_nav_bar = !ui->layout.show_nav_bar;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_VIEW_CUSTOMIZE_TABS:
        ui->active_modal = MZT_MODAL_CUSTOMIZE_TABS;
        break;
    case MZT_ACT_VIEW_PANEL_ORDER:
        mzt_dialogs_open(ui, MZT_DLG_PANEL_ORDER, ipc, win);
        break;
    case MZT_ACT_VIEW_PLAYLIST_METADATA:
        mzt_dialogs_open(ui, MZT_DLG_PLAYLIST_METADATA, ipc, win);
        break;
    case MZT_ACT_VIEW_COLUMN_OPTIONS:
        mzt_dialogs_open(ui, MZT_DLG_COLUMN_OPTIONS, ipc, win);
        break;
    case MZT_ACT_VIEW_TRACK_INFO:
        ui->layout.show_right_track_info = !ui->layout.show_right_track_info;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_VIEW_TRACK_INFO_PANEL:
        mzt_dialogs_open(ui, MZT_DLG_TRACK_INFO_CFG, ipc, win);
        break;
    case MZT_ACT_VIEW_ART_RES:
        ui->active_modal = MZT_MODAL_ART_RES;
        break;
    case MZT_ACT_RETRY_ARTWORK:
        ui->art_retry_visible = true;
        ui->art_sync_dirty = true;
        break;
    case MZT_ACT_VIEW_ARTWORK_CACHE:
        mzt_dialogs_open(ui, MZT_DLG_ARTWORK_CACHE, ipc, win);
        break;
    case MZT_ACT_VIEW_RESET_PANEL_ORDER:
        for (int i = 0; i < 4; ++i) ui->layout.panel_order[i] = i;
        mzt_ui_persist_workspace_runtime(ui);
        mzt_ui_set_notice(ui, mzt_kb_has_explicit_focus_order(&ui->kb)
            ? "Reset panel order to default (Keybindings focus-order still overrides traversal)"
            : "Reset panel order to default");
        break;
    case MZT_ACT_VIEW_ART_SEPARATE:
        toggle_tracks_art_separate(ui);
        return true;
    case MZT_ACT_VIEW_UNSUPPORTED_FILES:
        ui->files_show_unsupported = !ui->files_show_unsupported;
        if (ui->files_freeroam) {
            mzt_files_preserve_selection(ui);
            ui->files_entry_count = 0;
            ui->files_rendered_revision = 0U;
            ui->files_loaded_dir[0] = '\0';
            ui->live_files_list_requested = false;
        }
        return true;
    case MZT_ACT_VIEW_ART_INLINE:
        toggle_tracks_art_inline(ui);
        return true;
    case MZT_ACT_VIEW_SAVE_LAYOUT:
        if (!mzt_ui_save_layout_to_config(ui, err, sizeof(err))) {
            mzt_ui_set_notice(ui, err[0] ? err : "Save layout failed");
        }
        break;
    case MZT_ACT_VIEW_SAVE_SKIN:
        if (!mzt_ui_save_skin_to_config(ui, err, sizeof(err))) {
            mzt_ui_set_notice(ui, err[0] ? err : "Save skin failed");
        }
        break;
    case MZT_ACT_VIEW_RESET_LAYOUT:
        if (!mzt_ui_reset_layout_to_base(ui, err, sizeof(err))) {
            mzt_ui_set_notice(ui, err[0] ? err : "Reset layout failed");
        }
        break;
    case MZT_ACT_VIEW_RESET_ALL:
        mzt_ui_apply_preset(ui, MZT_PRESET_CLASSIC, false);
        ui->menu_compact_menu = false;
        ui->library_music_explorer = false;
        ui->files_show_unsupported = false;
        files_open_side(ui, st, true);
        mzt_ui_persist_workspace_runtime(ui);
        mzt_ui_set_notice(ui, "Reset all view preferences");
        break;

    /* Queue */
    case MZT_ACT_QUEUE_SHOW:
        mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
        break;
    case MZT_ACT_QUEUE_CLEAR_PLAY_NEXT:
        if (ipc != NULL) mzt_ipc_queue_collapse_play_next(ipc);
        break;
    case MZT_ACT_QUEUE_DEDUPE:
        if (ipc != NULL) mzt_ipc_queue_deduplicate(ipc);
        break;
    case MZT_ACT_QUEUE_CLEAR:
        mzt_dialogs_confirm(ui, MZT_CONFIRM_CLEAR_QUEUE, NULL, ipc, win);
        break;
    case MZT_ACT_QUEUE_SAVE_AS:
        open_text_prompt_modal(ui, MZT_PROMPT_SAVE_QUEUE_AS, "Save queue as",
                               "Saved queue name", "Saved queue name",
                               "Save", "", false, 0, NULL, win);
        break;
    case MZT_ACT_QUEUE_RESTORE:
        mzt_dialogs_open(ui, MZT_DLG_SAVED_QUEUE_CHOOSER, ipc, win);
        break;

    /* Playlists */
    case MZT_ACT_PL_SHOW:
        mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
        break;
    case MZT_ACT_PL_NEW:
        open_text_prompt_modal(ui, MZT_PROMPT_NEW_PLAYLIST, "New playlist",
                               "Playlist name", "Playlist name",
                               "Create", "", false, 0, NULL, win);
        break;
    case MZT_ACT_PL_REMOTE_CREATE:
        if (ipc != NULL) mzt_dialogs_open_remote_create(ui, ipc, win);
        break;
    case MZT_ACT_PL_REMOTE_PUSH:
        if (ipc != NULL && st != NULL) {
            if (ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0] != '\0') {
                mzt_dialogs_open_observed_edit(ui, ui->observed.id, ipc, win);
            } else {
                const mzt_playlist_info *pl = active_playlist(ui, st);
                if (pl != NULL) {
                    mzt_dialogs_open_remote_push_playlist(ui, pl->id, pl->core_id, pl->name, ipc, win);
                } else {
                    mzt_ui_set_notice(ui, "Select a playlist first");
                }
            }
        }
        break;
    case MZT_ACT_PL_IMPORT:
        mzt_dialogs_open(ui, MZT_DLG_PLAYLIST_IMPORT, ipc, win);
        break;
    case MZT_ACT_PL_IMPORT_PORTABLE:
    case MZT_ACT_PL_EXPORT_HISTORY:
    case MZT_ACT_PL_EXPORT_LIBRARY:
        mzt_dialogs_open_playlist_action(ui,
            action_id == MZT_ACT_PL_IMPORT_PORTABLE ? MZT_PLAYLIST_DIALOG_IMPORT_PORTABLE
            : action_id == MZT_ACT_PL_EXPORT_HISTORY ? MZT_PLAYLIST_DIALOG_EXPORT_HISTORY
            : MZT_PLAYLIST_DIALOG_EXPORT_LIBRARY, NULL, NULL, NULL, ipc, win);
        break;
    case MZT_ACT_PL_ADD_SONG:
    case MZT_ACT_PL_EXPORT:
    case MZT_ACT_PL_COMMENT:
    case MZT_ACT_PL_RESOLVE_MULTI:
    case MZT_ACT_PL_REMOVE_MISSING:
    case MZT_ACT_PL_DEDUPE:
    case MZT_ACT_PL_UNDO:
    case MZT_ACT_PL_REDO: {
        if (action_id == MZT_ACT_PL_EXPORT && ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0]) {
            mzt_observed_action(ui, ipc, win, ID_OBS_EXPORT);
            break;
        }
        const mzt_playlist_info *playlist = active_playlist(ui, st);
        if (playlist == NULL || ipc == NULL) {
            mzt_ui_set_notice(ui, action_id == MZT_ACT_PL_UNDO ? "Playlist undo is unavailable"
                : action_id == MZT_ACT_PL_REDO ? "Playlist redo is unavailable" : "Select a playlist first");
            break;
        }
        if (action_id != MZT_ACT_PL_EXPORT && st != NULL && st->conn == MZT_CONN_CONNECTED &&
            ((st->playlist_tracks_stale && mzt_playlist_rows_current(ui, st)) || ui->pl_switch_holding)) {
            mzt_ui_set_notice(ui, "Playlist is refreshing. Wait before editing.");
            break;
        }
        if (action_id == MZT_ACT_PL_ADD_SONG) {
            mzt_dialogs_open_playlist_add(ui, playlist, NULL, ipc, win);
        } else if (action_id == MZT_ACT_PL_EXPORT || action_id == MZT_ACT_PL_COMMENT) {
            mzt_dialogs_open_playlist_action(ui, action_id == MZT_ACT_PL_EXPORT ? MZT_PLAYLIST_DIALOG_EXPORT
                : MZT_PLAYLIST_DIALOG_EDIT_COMMENT, playlist, NULL, NULL, ipc, win);
        } else {
            const int64_t id = playlist->id;
            const char *core_id = playlist->core_id;
            bool sent = action_id == MZT_ACT_PL_RESOLVE_MULTI ? mzt_ipc_playlist_resolve_multi(ipc, id, core_id)
                : action_id == MZT_ACT_PL_REMOVE_MISSING ? mzt_ipc_playlist_remove_missing(ipc, id, core_id)
                : action_id == MZT_ACT_PL_DEDUPE ? mzt_ipc_playlist_remove_duplicates(ipc, id, core_id)
                : mzt_ipc_playlist_history(ipc, id, core_id, action_id == MZT_ACT_PL_REDO);
            if (!sent) mzt_ui_set_notice(ui, "Could not send the playlist action");
        }
        break;
    }
    case MZT_ACT_PL_PLAY:
        if (ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0]) {
            mzt_observed_action(ui, ipc, win, ID_OBS_PLAY);
            break;
        }
        if (ipc != NULL && st != NULL && !ui->selected_is_snapshot &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                  st->playlists[ui->selected_playlist].core_id, -1);
        }
        break;
    case MZT_ACT_PL_PLAY_NEXT:
        if (ipc != NULL && st != NULL && !ui->selected_is_snapshot &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[ui->selected_playlist].id,
                                     st->playlists[ui->selected_playlist].core_id, true);
        }
        break;
    case MZT_ACT_PL_ENQUEUE:
        if (ipc != NULL && st != NULL && !ui->selected_is_snapshot &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_ipc_playlist_enqueue(ipc, st->playlists[ui->selected_playlist].id,
                                     st->playlists[ui->selected_playlist].core_id, false);
        }
        break;
    case MZT_ACT_PL_RENAME:
        if (st != NULL && st->conn == MZT_CONN_CONNECTED &&
            ((st->playlist_tracks_stale && mzt_playlist_rows_current(ui, st)) || ui->pl_switch_holding)) {
            mzt_ui_set_notice(ui, "Playlist is refreshing. Wait before editing.");
            break;
        }
        if (!ui->selected_is_snapshot && st != NULL &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename playlist",
                                   "Playlist name", "Playlist name",
                                   "Rename", st->playlists[ui->selected_playlist].name, true,
                                   st->playlists[ui->selected_playlist].id,
                                   st->playlists[ui->selected_playlist].core_id, win);
        } else if (!ui->selected_is_snapshot && ui->selected_playlist >= 0 && ui->selected_playlist < 5) {
            open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename playlist",
                                   "Playlist name", "Playlist name",
                                   "Rename", mzt_demo_playlist_name(ui->selected_playlist), true,
                                   (int64_t)(ui->selected_playlist + 1), NULL, win);
        }
        break;
    case MZT_ACT_PL_DELETE:
        if (st != NULL && st->conn == MZT_CONN_CONNECTED &&
            ((st->playlist_tracks_stale && mzt_playlist_rows_current(ui, st)) || ui->pl_switch_holding)) {
            mzt_ui_set_notice(ui, "Playlist is refreshing. Wait before editing.");
            break;
        }
        if (ipc != NULL && st != NULL && !ui->selected_is_snapshot &&
            ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
            mzt_dialogs_confirm(ui, MZT_CONFIRM_DELETE_PLAYLIST, &st->playlists[ui->selected_playlist], ipc, win);
        }
        break;

    /* Playback */
    case MZT_ACT_PB_FIND_LIBRARY:
        locate_playing(ui, ipc, st);
        break;
    case MZT_ACT_PB_PLAY_PAUSE:
        if (ipc != NULL) mzt_ipc_play_pause(ipc);
        break;
    case MZT_ACT_PB_NEXT:
        if (ipc != NULL) mzt_ipc_next(ipc);
        break;
    case MZT_ACT_PB_PREV:
        if (ipc != NULL) mzt_ipc_prev(ipc);
        break;
    case MZT_ACT_PB_STOP:
        if (ipc != NULL) mzt_ipc_stop(ipc);
        break;
    case MZT_ACT_PB_PROFILE:
        mzt_dialogs_open(ui, MZT_DLG_PLAYBACK_PROFILE, ipc, win);
        break;
    case MZT_ACT_PB_RELEASE_DEVICE:
        if (ipc != NULL) (void)mzt_ipc_audio_device_release(ipc, NULL);
        mzt_ui_set_notice(ui, "Released output device");
        break;
    case MZT_ACT_PB_STOP_AFTER_DLG:
        mzt_dialogs_open(ui, MZT_DLG_STOP_AFTER, ipc, win);
        break;
    case MZT_ACT_PB_RESUME:
        mzt_dialogs_open(ui, MZT_DLG_PLAYBACK_RESUME, ipc, win);
        break;
    case MZT_ACT_PB_STOP_AFTER_1: set_stop_after(ui, ipc, "current", 1); break;
    case MZT_ACT_PB_STOP_AFTER_3: set_stop_after(ui, ipc, "count", 3); break;
    case MZT_ACT_PB_STOP_AFTER_5: set_stop_after(ui, ipc, "count", 5); break;
    case MZT_ACT_PB_STOP_AFTER_10: set_stop_after(ui, ipc, "count", 10); break;
    case MZT_ACT_PB_STOP_AFTER_15M: set_stop_after(ui, ipc, "minutes", 15); break;
    case MZT_ACT_PB_STOP_AFTER_30M: set_stop_after(ui, ipc, "minutes", 30); break;
    case MZT_ACT_PB_STOP_AFTER_60M: set_stop_after(ui, ipc, "minutes", 60); break;
    case MZT_ACT_PB_STOP_AFTER_120M: set_stop_after(ui, ipc, "minutes", 120); break;
    case MZT_ACT_PB_STOP_AFTER_CANCEL:
        if (st && st->stop_after_active) set_stop_after(ui, ipc, "off", 0);
        break;
    case MZT_ACT_PB_AUTOPLAY:
        ui->autoplay_enabled = !ui->autoplay_enabled;
        mzt_ipc_queue_set_autoplay(ipc, ui->autoplay_enabled);
        mzt_ui_set_notice(ui, ui->autoplay_enabled ? "Autoplay enabled" : "Autoplay disabled");
        break;
    case MZT_ACT_PB_AUTOPLAY_SOURCE:
        mzt_ctx_submenu_begin(ui);
        populate_autoplay_source_menu(ui, st);
        return true;

    /* Radio */
    case MZT_ACT_RADIO_FROM_TRACK:
        ui->shuffle_select.selected_index = 3U;
        if (ipc != NULL) mzt_ipc_start_radio(ipc, st != NULL ? st->current_path : NULL);
        break;
    case MZT_ACT_RADIO_ARTIST:
        ui->shuffle_select.selected_index = 3U;
        if (ipc != NULL) {
            if (st != NULL && st->current_artist[0] != '\0') mzt_ipc_start_artist_radio(ipc, st->current_artist);
            else mzt_ipc_start_radio(ipc, st != NULL ? st->current_path : NULL);
        }
        break;
    case MZT_ACT_RADIO_REDISCOVERY:
        if (ipc != NULL) mzt_ipc_start_mix(ipc, "rediscovery");
        mzt_ui_set_notice(ui, "Started Rediscovery mix");
        break;
    case MZT_ACT_RADIO_DEEPCUTS:
        if (ipc != NULL) mzt_ipc_start_mix(ipc, "deepcuts");
        mzt_ui_set_notice(ui, "Started Deep cuts mix");
        break;
    case MZT_ACT_RADIO_STOP:
        if (ipc != NULL) {
            mzt_ipc_stop_radio(ipc);
            cycle_shuffle(ui, ipc, true);
        }
        break;
    case MZT_ACT_RADIO_ADVENTUROUS:
        ui->menu_adventurous = !ui->menu_adventurous;
        if (ipc != NULL) mzt_ipc_radio_set_adventurous(ipc, ui->menu_adventurous);
        return true;
    case MZT_ACT_RADIO_CUSTOMIZE:
        mzt_dialogs_open(ui, MZT_DLG_RADIO_CUSTOM, ipc, win);
        break;
    case MZT_ACT_RADIO_TASTE_PROFILE:
        mzt_dialogs_open(ui, MZT_DLG_TASTE_PROFILE, ipc, win);
        break;
    case MZT_ACT_RADIO_RANKING:
        mzt_dialogs_open(ui, MZT_DLG_RANKING, ipc, win);
        break;
    case MZT_ACT_RADIO_GENRE_CURATION:
        mzt_dialogs_open(ui, MZT_DLG_GENRE_CURATION, ipc, win);
        break;

    /* History & Scrobblers (Menu bar opens the same tabbed UI as an in-window modal overlay) */
    case MZT_ACT_HIST_LOG:
    case MZT_ACT_HIST_SCROBBLERS:
        mzt_ui_commit_scrob_inline(ui, ipc, win);
        mzt_ui_commit_scrob_threshold(ui, ipc, win);
        mzt_overlay_remember_focus(ui);
        mzt_close_all_popups(ui);
        ui->history_modal_subtab = action_id == MZT_ACT_HIST_LOG ? 0 : 1;
        ui->active_modal = MZT_MODAL_SCROBBLING;
        ui->live_history_dirty = true;
        mzt_ui_sync_history(ui, ipc, mzt_now_ms());
        break;
    case MZT_ACT_HIST_ADD_SCROBBLER:
        mzt_ui_commit_scrob_inline(ui, ipc, win);
        mzt_ui_commit_scrob_threshold(ui, ipc, win);
        mzt_dialogs_open_scrobble_creds(ui, NULL, ipc, win);
        break;
    case MZT_ACT_HIST_BACKFILL:
        mzt_ui_commit_scrob_inline(ui, ipc, win);
        mzt_ui_commit_scrob_threshold(ui, ipc, win);
        mzt_close_all_popups(ui);
        ui->history_modal_subtab = 1;
        ui->active_modal = MZT_MODAL_SCROBBLING;
        mzt_ui_sync_history(ui, ipc, mzt_now_ms());
        if (ipc != NULL) {
            if (st == NULL || !st->scrobbler_backfill.running) {
                (void)mzt_ipc_scrobbler_backfill_start(ipc, ui->scrobbler_backfill_svc_idx == 1 ? "lastfm" : "listenbrainz");
            }
        }
        break;
    case MZT_ACT_HIST_OFFLINE:
        (void)mzt_ipc_toggle_scrobbler(ipc, NULL);
        return true;

    /* Extensions */
    case MZT_ACT_EXT_CATALOGUE:
        ext_select_destination(ui, ipc, st, NULL, 0, "home");
        break;
    case MZT_ACT_EXT_MANAGE:
        mzt_ipc_clear_ext_manager_notice(ipc);
        mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
        break;
    /* Settings */
    case MZT_ACT_SET_PREFS:
        mzt_settings_open(ui, win);
        break;
    case MZT_ACT_SET_KEYBINDINGS:
        mzt_dialogs_open(ui, MZT_DLG_KEYBINDINGS, ipc, win);
        break;
    case MZT_ACT_SET_ARTWORK_CACHE:
        mzt_dialogs_open(ui, MZT_DLG_ARTWORK_CACHE, ipc, win);
        break;
    case MZT_ACT_SET_SEARCH_RANKING:
        mzt_dialogs_open(ui, MZT_DLG_RANKING, ipc, win);
        break;
    case MZT_ACT_SET_CHECKPOINTS:
        mzt_dialogs_open(ui, MZT_DLG_CHECKPOINT_RESTORE, ipc, win);
        break;
    case MZT_ACT_SET_LEGACY_ADOPTION:
        mzt_dialogs_open(ui, MZT_DLG_LEGACY_ADOPTION, ipc, win);
        break;
    case MZT_ACT_SET_THEME:
        mzt_ui_set_theme(ui, mzt_ui_effective_is_dark(ui) ? MZT_THEME_LIGHT : MZT_THEME_DARK);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_SET_THEME_SYSTEM:
        mzt_ui_set_theme(ui, MZT_THEME_SYSTEM);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_SET_THEME_LIGHT:
        mzt_ui_set_theme(ui, MZT_THEME_LIGHT);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_SET_THEME_DARK:
        mzt_ui_set_theme(ui, MZT_THEME_DARK);
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_SET_SKIN:
        ui->active_modal = MZT_MODAL_SKIN_PICKER;
        break;
    case MZT_ACT_SET_COMPACT_MENU:
        ui->menu_compact_menu = !ui->menu_compact_menu;
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_COMPACT_MENU);
        ui->compact_menu_open = false;
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MENU);
        ui->open_menu_idx = -1;
        mzt_ui_persist_workspace_runtime(ui);
        return true;
    case MZT_ACT_SET_STUDIO:
        ui->request_toggle_studio = true;
        break;
    case MZT_ACT_SET_PIN:
        ui->request_arm_pin = true;
        break;

    /* Help */
    case MZT_ACT_HELP_DIAG:
        mzt_ui_set_view(ui, MZT_VIEW_DIAGNOSTICS);
        if (ipc != NULL) mzt_ipc_fetch_diagnostics(ipc);
        break;
    case MZT_ACT_HELP_QUIT:
        ui->requested_tray_action = MZT_TRAY_ACT_QUIT;
        break;
    case MZT_ACT_HELP_ABOUT:
        ui->active_modal = MZT_MODAL_ABOUT;
        break;
    case MZT_ACT_NONE:
    default:
        return false;
    }
    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MENU);
    ui->open_menu_idx = -1;
    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_COMPACT_MENU);
    ui->compact_menu_open = false;
    return true;
}

static bool handle_modal_click(mzt_ui *ui, float mx, float my, uint8_t clicks,
                               mzt_ipc *ipc, SDL_Window *win) {
    if (ui->active_modal == MZT_MODAL_NONE && !ui->diff_modal_open) return false;
    mzt_modal_kind mk = (ui->active_modal != MZT_MODAL_NONE) ? ui->active_modal : MZT_MODAL_QUEUE_DIFF;
    if (mk == MZT_MODAL_TEXT_PROMPT) {
        if (mzt_point_in_popup(mx, my, &ui->popup_prompt_close_x_rect)) {
            close_text_prompt_modal(ui, win);
            return true;
        }
        if (ui->prompt_action == MZT_PROMPT_NEW_PLAYLIST_WITH_PATHS &&
            mzt_point_in_popup(mx, my, &ui->popup_prompt_back_rect)) {
            p6_text_input_set_focused(&ui->modal_text_input, false, 0ULL);
            ui->prompt_action = MZT_PROMPT_NONE;
            ui->active_modal = MZT_MODAL_ADD_TO_PLAYLIST;
            p6_text_input_set_focused(&ui->add_pl_search_input, true, (uint64_t)mzt_now_ms());
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_prompt_ok_rect)) {
            if (mzt_prompt_is_playlist_action(ui->prompt_action) && !mzt_prompt_has_trimmed_text(ui)) {
                return true;
            }
            return commit_text_prompt_modal(ui, ipc, win);
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_prompt_cancel_rect) ||
            !mzt_point_in_popup(mx, my, &ui->popup_modal_rect)) {
            close_text_prompt_modal(ui, win);
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_prompt_input_rect)) {
            gishur_box tb = ui->last_prompt_text_box;
            if (tb.width <= 1.0f) {
                tb = (gishur_box){ui->popup_prompt_input_rect.x + 8.0f, ui->popup_prompt_input_rect.y,
                                  ui->popup_prompt_input_rect.w - 16.0f, ui->popup_prompt_input_rect.h,
                                  gishur_attach_idx_invalid(), 0U};
            }
            bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            (void)p6_text_input_mouse_down(&ui->modal_text_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        return true;
    }

    if (mk == MZT_MODAL_CONFIRM_FORGET) {
        if (mzt_point_in_popup(mx, my, &ui->forget_imported_rect)) {
            ui->forget_include_imported = !ui->forget_include_imported;
        } else if (mzt_point_in_popup(mx, my, &ui->popup_confirm_ok_rect)) {
            mzt_ui_finish_history_forget(ui, ipc, true);
        } else if (mzt_point_in_popup(mx, my, &ui->popup_confirm_cancel_rect) ||
                   !mzt_point_in_popup(mx, my, &ui->popup_modal_rect)) {
            mzt_ui_finish_history_forget(ui, ipc, false);
        }
        return true;
    }

    if (mk == MZT_MODAL_SCROBBLING) {
        if (mzt_point_in_popup(mx, my, &ui->popup_modal_close_rect) ||
            !mzt_point_in_popup(mx, my, &ui->popup_modal_rect)) {
            mzt_ui_commit_scrob_inline(ui, ipc, win);
            mzt_ui_commit_scrob_threshold(ui, ipc, win);
            mzt_ui_cancel_scrob_threshold_drag(ui, win);
            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_HISTORY_DEST);
            ui->hist_dest_popover_open = false;
            ui->active_modal = MZT_MODAL_NONE;
            mzt_ui_cancel_modal_sb_drags(ui);
            mzt_ui_sync_history(ui, ipc, mzt_now_ms());
            return true;
        }
        mzt_history_scroll *scroll = &ui->history_modal.tabs[ui->history_modal_subtab];
        if (mzt_overlay_sb_mouse_down(&scroll->sb, &scroll->smooth, &scroll->y, mx, my)) return true;
        const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
        const mzt_hist_hit *hh = mzt_hist_hit_at(ui, mx, my);
        if (hh != NULL) {
            (void)mzt_ui_handle_history_hit(ui, hh, st, ipc, win);
            return true;
        }
        if (ui->history_modal.inline_row >= 0 && !mzt_point_in_box(mx, my, &ui->history_modal.inline_box)) {
            mzt_ui_commit_scrob_inline(ui, ipc, win);
        }
        if (ui->history_modal.thresh_field != MZT_THRESH_NONE &&
            !mzt_point_in_box(mx, my, &ui->history_modal.thresh_box)) {
            mzt_ui_commit_scrob_threshold(ui, ipc, win);
        }
        return true;
    }

    if (mzt_point_in_popup(mx, my, &ui->popup_modal_close_rect) ||
        !mzt_point_in_popup(mx, my, &ui->popup_modal_rect)) {
        ui->active_modal = MZT_MODAL_NONE;
        ui->diff_modal_open = false;
        mzt_ui_cancel_modal_sb_drags(ui);
        return true;
    }

    float bx = ui->popup_modal_rect.x;
    float by = ui->popup_modal_rect.y;
    float bw = ui->popup_modal_rect.w;

    bool over_modal_list = mzt_point_in_popup(mx, my, &ui->popup_modal_scroll_rect);
    float modal_offset = (float)ui->popup_scroll[MZT_POPUP_SCROLL_MODAL_LIST].y;

    if (ui->active_modal == MZT_MODAL_SKIN_PICKER) {
        char skins[32][64];
        size_t sn = mzt_ui_list_skins(ui, skins, 32U);
        float rx = bx + 16.0f;
        float rw = bw - 32.0f;
        float ry = by + 60.0f - modal_offset;
        for (int i = 0; (size_t)i < sn && over_modal_list; ++i) {
            gishur_box row = {rx, ry, rw, 30.0f, gishur_attach_idx_invalid(), 0U};
            if (mzt_point_in_box(mx, my, &row)) {
                char serr[160] = "";
                (void)mzt_ui_load_skin_name(ui, skins[i], serr, sizeof(serr));
                mzt_ui_persist_workspace_runtime(ui);
                mzt_ui_set_notice(ui, serr[0] ? serr :
                                      mzt_arena_printf(ui, "Switched skin to %s",
                                                       strcasecmp(skins[i], "classic") == 0 ? "Classic" : skins[i]));
                ui->active_modal = MZT_MODAL_NONE;
                mzt_ui_cancel_modal_sb_drags(ui);
                return true;
            }
            ry += 34.0f;
        }
        return true;
    }

    if (ui->active_modal == MZT_MODAL_CUSTOMIZE_TABS) {
        float ry = by + 48.0f - modal_offset;
        for (int i = 0; i < MZT_NAV_TAB_COUNT && over_modal_list; ++i) {
            mzt_view tv = ui->layout.tab_order[i];
            if ((int)tv < 0 || (int)tv >= MZT_NAV_TAB_COUNT) continue;
            float rx = bx + 16.0f, rw = bw - 32.0f;
            if (my >= ry && my < ry + 32.0f) {
                if (mx >= rx + 8.0f && mx < rx + 208.0f) {
                    /* Keep at least 1 tab visible. */
                    int vis_cnt = 0;
                    for (int k = 0; k < MZT_NAV_TAB_COUNT; ++k) if (ui->layout.tab_visible[k]) vis_cnt++;
                    if (!ui->layout.tab_visible[(int)tv] || vis_cnt > 1) {
                        ui->layout.tab_visible[(int)tv] = !ui->layout.tab_visible[(int)tv];
                        mzt_ui_persist_workspace_runtime(ui);
                    }
                    return true;
                }
                if (mx >= rx + rw - 72.0f && mx < rx + rw - 40.0f && i > 0) {
                    (void)mzt_layout_swap_tabs(&ui->layout, i, i - 1);
                    mzt_ui_persist_workspace_runtime(ui);
                    return true;
                }
                if (mx >= rx + rw - 36.0f && mx < rx + rw - 4.0f && i + 1 < MZT_NAV_TAB_COUNT) {
                    (void)mzt_layout_swap_tabs(&ui->layout, i, i + 1);
                    mzt_ui_persist_workspace_runtime(ui);
                    return true;
                }
            }
            ry += 34.0f;
        }
        return true;
    }

    if (ui->active_modal == MZT_MODAL_EXT_CUSTOMIZE_TABS) {
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
        static const char *const demo_ids[7] = {
            "home", "mixes", "explore", "library", "playlists", "liked", "history"
        };
        const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : "demo";
        int ord[64];
        int n = mzt_ext_build_ordered_dests(ui, aext, ord, 64, true);
        float bh = ui->popup_modal_rect.h;
        float ry = by + 48.0f - modal_offset;
        for (int i = 0; i < n && over_modal_list; ++i) {
            int di = ord[i];
            const char *did = (aext != NULL && aext->destination_count > 0 && di < aext->destination_count)
                ? aext->destinations[di].id : demo_ids[di % 7];
            float rx = bx + 16.0f, rw = bw - 32.0f;
            if (my >= ry && my < ry + 32.0f) {
                if (mx >= rx + 8.0f && mx < rx + 228.0f) {
                    bool is_hidden = mzt_ext_dest_is_hidden(ui, eid, did);
                    int vis_cnt = 0;
                    for (int k = 0; k < n; ++k) {
                        const char *kid = (aext != NULL && aext->destination_count > 0 && ord[k] < aext->destination_count)
                            ? aext->destinations[ord[k]].id : demo_ids[ord[k] % 7];
                        if (!mzt_ext_dest_is_hidden(ui, eid, kid)) vis_cnt++;
                    }
                    if (is_hidden || vis_cnt > 1) {
                        mzt_ext_dest_set_hidden(ui, eid, did, !is_hidden);
                        mzt_ext_prefs_save(ui);
                    }
                    return true;
                }
                if (mx >= rx + rw - 72.0f && mx < rx + rw - 40.0f && i > 0) {
                    mzt_ext_dest_move(ui, aext, did, -1);
                    mzt_ext_prefs_save(ui);
                    return true;
                }
                if (mx >= rx + rw - 36.0f && mx < rx + rw - 4.0f && i + 1 < n) {
                    mzt_ext_dest_move(ui, aext, did, +1);
                    mzt_ext_prefs_save(ui);
                    return true;
                }
            }
            ry += 34.0f;
        }
        if (mx >= bx + 16.0f && mx < bx + 108.0f && my >= by + bh - 40.0f && my < by + bh - 14.0f) {
            mzt_ext_dest_reset(ui, eid);
            mzt_ext_prefs_save(ui);
            return true;
        }
        return true;
    }

    if (ui->active_modal == MZT_MODAL_EXT_CUSTOMIZE_SHELVES) {
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
        const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : "demo";
        const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest : "home";
        int n = ui->ext_disc_shelf_count;
        float bh = ui->popup_modal_rect.h;
        float ry = by + 48.0f - modal_offset;
        for (int i = 0; i < n && over_modal_list; ++i) {
            if (my >= ry && my < ry + 32.0f && mx >= bx + 16.0f && mx < bx + bw - 16.0f) {
                bool is_hidden = mzt_ext_shelf_is_hidden(ui, eid, dst, ui->ext_disc_shelves[i].key);
                mzt_ext_shelf_set_hidden(ui, eid, dst, ui->ext_disc_shelves[i].key, !is_hidden);
                mzt_ext_prefs_save(ui);
                return true;
            }
            ry += 34.0f;
        }
        if (mx >= bx + 16.0f && mx < bx + 108.0f && my >= by + bh - 40.0f && my < by + bh - 14.0f) {
            mzt_ext_shelves_show_all(ui, eid, dst);
            mzt_ext_prefs_save(ui);
            return true;
        }
        return true;
    }

    if (ui->active_modal == MZT_MODAL_ART_RES) {
        if (my >= by + 84.0f && my < by + 110.0f) {
            if (mx >= bx + 18.0f && mx < bx + 72.0f) {
                ui->layout.album_art_resolution = clamp_int(ui->layout.album_art_resolution - 64, 128, 4096);
                mzt_ui_persist_workspace_runtime(ui);
                return true;
            }
            if (mx >= bx + 78.0f && mx < bx + 132.0f) {
                ui->layout.album_art_resolution = clamp_int(ui->layout.album_art_resolution + 64, 128, 4096);
                mzt_ui_persist_workspace_runtime(ui);
                return true;
            }
            static const int presets[4] = {256, 512, 1024, 2048};
            for (int i = 0; i < 4; ++i) {
                float px0 = bx + 146.0f + (float)i * 58.0f;
                if (mx >= px0 && mx < px0 + 52.0f) {
                    ui->layout.album_art_resolution = presets[i];
                    mzt_ui_persist_workspace_runtime(ui);
                    return true;
                }
            }
        }
        return true;
    }

    if (mk == MZT_MODAL_ADD_TO_PLAYLIST) {
        if (mzt_point_in_popup(mx, my, &ui->popup_add_pl_close_x_rect)) {
            p6_text_input_set_focused(&ui->add_pl_search_input, false, 0ULL);
            ui->active_modal = MZT_MODAL_NONE;
            mzt_ui_cancel_modal_sb_drags(ui);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_overlay_sb_mouse_down(&ui->add_pl_sb, &ui->add_pl_smooth, &ui->add_pl_scroll_y, mx, my)) {
            return true;
        }
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        if (mzt_point_in_popup(mx, my, &ui->popup_add_pl_search_clear_rect)) {
            (void)p6_text_input_clear(&ui->add_pl_search_input);
            mzt_smooth_cancel(&ui->add_pl_smooth);
            ui->add_pl_scroll_y = 0.0;
            (void)mzt_add_pl_resolve_selected(ui, st);
            p6_text_input_set_focused(&ui->add_pl_search_input, true, (uint64_t)mzt_now_ms());
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_add_pl_search_rect)) {
            gishur_box tb = ui->last_add_pl_search_text_box;
            if (tb.width <= 1.0f) {
                tb = (gishur_box){ui->popup_add_pl_search_rect.x + 28.0f, ui->popup_add_pl_search_rect.y,
                                  ui->popup_add_pl_search_rect.w - 38.0f, ui->popup_add_pl_search_rect.h,
                                  gishur_attach_idx_invalid(), 0U};
            }
            bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            (void)p6_text_input_mouse_down(&ui->add_pl_search_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_add_pl_new_rect)) {
            open_new_playlist_from_add_modal(ui, st, win);
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_add_pl_confirm_rect)) {
            (void)confirm_add_to_playlist(ui, ipc, win);
            return true;
        }
        int vis_n = mzt_add_pl_visible_count(ui, st, NULL);
        if (mzt_point_in_popup(mx, my, &ui->popup_add_pl_list_rect) && vis_n > 0) {
            double rel_y = (double)(my - ui->popup_add_pl_list_rect.y) + ui->add_pl_scroll_y;
            int vis_idx = (int)floor(rel_y / (double)MZT_ADD_PL_ROW_PITCH);
            int orig_idx = mzt_add_pl_visible_at(ui, st, vis_idx);
            if (orig_idx >= 0) {
                mzt_add_pl_select_index(ui, st, orig_idx);
                if (clicks >= 2U) {
                    (void)confirm_add_to_playlist(ui, ipc, win);
                }
                return true;
            }
        }
        return true;
    }

    if (mk == MZT_MODAL_QUEUE_DIFF) {
        if (mzt_point_in_popup(mx, my, &ui->popup_diff_include_rect)) {
            ui->diff_include_ephemeral = !ui->diff_include_ephemeral;
            mzt_smooth_cancel(&ui->diff_modal_smooth);
            ui->diff_modal_scroll_y = 0.0;
            (void)mzt_ipc_fetch_queue_playlist_diff(ipc, ui->diff_include_ephemeral);
            return true;
        }
        if (mzt_overlay_sb_mouse_down(&ui->diff_modal_sb, &ui->diff_modal_smooth, &ui->diff_modal_scroll_y, mx, my)) {
            return true;
        }
        const mzt_ipc_state *state = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
        if (state != NULL && !state->diff_loading && mzt_point_in_popup(mx, my, &ui->popup_diff_list_rect)) {
            const double relative = (double)(my - ui->popup_diff_list_rect.y) + ui->diff_modal_scroll_y;
            if (relative >= 0.0) (void)mzt_ipc_queue_diff_toggle(ipc, (size_t)floor(relative / 26.0));
            return true;
        }
        if (state != NULL && !state->diff_loading && mzt_point_in_popup(mx, my, &ui->popup_diff_remote_rect)) {
            ui->diff_modal_open = false;
            ui->active_modal = MZT_MODAL_NONE;
            mzt_dialogs_open_remote_push(ui, ipc, win);
            return true;
        }
        if (state != NULL && !state->diff_loading && mzt_point_in_popup(mx, my, &ui->popup_diff_fork_rect)) {
            ui->diff_modal_open = false;
            open_text_prompt_modal(ui, MZT_PROMPT_FORK_QUEUE, "Fork as new playlist",
                "New playlist name", "Playlist name", "Fork", "", false, 0,
                state->diff_token, win);
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_diff_btn_update_rect)) {
            if (state == NULL || state->diff_loading || state->diff_entry_count == 0U) return true;
            if (state->diff_token[0]) (void)mzt_ipc_queue_diff_edit(ipc, "apply", state->diff_token, NULL);
            else (void)mzt_ipc_queue_playlist_sync(ipc, "queue_to_playlist");
            ui->active_modal = MZT_MODAL_NONE;
            ui->diff_modal_open = false;
            mzt_ui_cancel_modal_sb_drags(ui);
            return true;
        }
        if (mzt_point_in_popup(mx, my, &ui->popup_diff_btn_reset_rect)) {
            if (state == NULL || state->diff_loading || state->diff_entry_count == 0U) return true;
            if (state->diff_token[0]) (void)mzt_ipc_queue_diff_edit(ipc,
                state->diff_selected_count ? "revert" : "reset", state->diff_token, NULL);
            else (void)mzt_ipc_queue_playlist_sync(ipc, "playlist_to_queue");
            ui->active_modal = MZT_MODAL_NONE;
            ui->diff_modal_open = false;
            mzt_ui_cancel_modal_sb_drags(ui);
            return true;
        }
        return true;
    }

    return true;
}

static void toggle_mute(mzt_ui *ui, mzt_ipc *ipc) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    double cur = (st != NULL && (st->conn == MZT_CONN_CONNECTED || st->conn == MZT_CONN_DEMO))
        ? st->volume_percent : ui->volume_numeric.value;
    double next_v = (cur > 0.5) ? 0.0 : (ui->last_nonzero_volume > 1.0 ? ui->last_nonzero_volume : 76.0);
    if (cur > 0.5) ui->last_nonzero_volume = cur;
    (void)p6_numeric_set_value(&ui->volume_numeric, next_v);
    ui->last_synced_volume = next_v;
    mzt_ipc_volume(ipc, next_v);
}

static void toggle_files_roots(mzt_ui *ui, mzt_ipc *ipc) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    bool was_open = ui->files_root_dropdown_open;
    mzt_close_all_popups(ui);
    ui->files_root_dropdown_open = !was_open &&
        st && (st->files_root_count || st->files_home_dir[0] || st->conn == MZT_CONN_DEMO);
    if (!was_open && !ui->files_root_dropdown_open)
        mzt_ui_set_notice(ui, "No file roots available");
    ui->files_root_scroll_y = 0.0;
    if (!was_open && st && st->conn == MZT_CONN_CONNECTED && !st->files_roots_loaded)
        mzt_ipc_fetch_files_roots(ipc);
}

static int root_count(const mzt_ipc_state *st) {
    int n = st ? (int)st->files_root_count + (st->files_home_dir[0] != '\0') : 0;
    return n == 0 && st && st->conn == MZT_CONN_DEMO ? 2 : n;
}

static const char *root_path(const mzt_ipc_state *st, int row) {
    if (row < 0 || row >= root_count(st)) return NULL;
    if (st && (st->files_root_count || st->files_home_dir[0]))
        return (size_t)row < st->files_root_count ? st->files_roots[row] : st->files_home_dir;
    return row == 0 ? "Library/music" : "/music";
}

static void choose_root(mzt_ui *ui, const mzt_ipc_state *st, int row) {
    const char *path = root_path(st, row);
    ui->files_root_dropdown_open = false;
    mzt_smooth_cancel(&ui->files_root_smooth);
    if (path && path[0]) files_navigate_to(ui, st, path);
}

static bool menu_target(mzt_ui *ui, uint64_t owner, int row, const mzt_menu_def *md,
                        const mzt_ipc_state *st, bool activating);

static void choose_preference(mzt_ui *ui, mzt_ipc *ipc, int row) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    static const char *const names[] = {"like", "dislike", "clear"};
    if (row >= 0 && row < 3 && st) {
        ui->track_preference = row == 0 ? 1 : row == 1 ? -1 : 0;
        mzt_ipc_prefer_track_ex(ipc, st->current_path[0] ? st->current_path : NULL,
                                st->current_ext_connection_id[0] ? st->current_ext_connection_id : NULL, names[row]);
    }
    ui->heart_menu_open = false;
}

static void choose_extension(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, int row) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const mzt_ext_drop_item *di = &ui->ext_drop_items[row];
    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXTENSIONS);
    ui->ext_dropdown_open = false;
    if (di->is_manage) {
        mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
        return;
    }
    if (!di->extension_id[0] && st && !st->extensions_loaded && !st->extension_count) {
        ext_select_destination(ui, ipc, st, NULL, row, di->destination_id);
        return;
    }
    for (size_t i = 0; st && i < st->extension_count; ++i) {
        const mzt_ext_info *ext = &st->extensions[i];
        if (strcmp(di->extension_id, ext->id) || !mzt_ext_can_browse(ext)) continue;
        int dest = mzt_ext_find_dest_index(ext, di->destination_id);
        if (di->destination_id[0] && dest < 0 && ext->destination_count) break;
        ext_select_destination(ui, ipc, st, ext->id, dest, di->destination_id);
        return;
    }
    mzt_ui_set_notice(ui, "Extension destination is unavailable");
}

static const char *overflow_destination(const mzt_ui *ui, const mzt_ext_info *ext, int row) {
    static const char *const demo[] = {"home", "mixes", "explore", "library", "playlists", "liked", "history"};
    if (row < 0 || row >= ui->ext_dest_overflow_count) return NULL;
    int i = ui->ext_dest_overflow_ids[row];
    if (i < 0) return NULL;
    if (ext) return i < ext->destination_count ? ext->destinations[i].id : NULL;
    return i < 7 ? demo[i] : NULL;
}

static void choose_overflow(mzt_ui *ui, mzt_ipc *ipc, int row) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    const mzt_ext_info *ext = mzt_pick_browsable_ext(st);
    const char *dest = overflow_destination(ui, ext, row);
    if (dest) ext_select_destination(ui, ipc, st, ext ? ext->id : NULL, ui->ext_dest_overflow_ids[row], dest);
    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_DEST);
    ui->ext_dest_overflow_open = false;
}

static void choose_top_extension(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win, size_t index) {
    if (index >= ui->top_extension_count) return;
    mzt_top_extension_item item = ui->top_extension_items[index];
    mzt_close_all_popups(ui);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (item.invoke) {
        run_extension_action(ui, ipc, win, item.extension_id, item.target, item.label, item.needs_input);
        return;
    }
    for (size_t i = 0; st && i < st->extension_count; ++i) {
        const mzt_ext_info *ext = &st->extensions[i];
        if (strcmp(ext->id, item.extension_id)) continue;
        if (mzt_ext_can_browse(ext)) {
            if (item.target[0] && mzt_ext_find_dest_index(ext, item.target) < 0) break;
            ext_select_destination(ui, ipc, st, item.extension_id, -1, item.target);
            return;
        }
    }
    mzt_ui_set_notice(ui, "Extension destination is unavailable");
}

static bool handle_floating_popups_click(mzt_ui *ui, float mx, float my, uint8_t clicks,
                                         mzt_ipc *ipc, SDL_Window *win) {
    /* Dismiss bottom-left floating toast bubble on click */
    if (ui->popup_toast_rect.visible && mzt_point_in_popup(mx, my, &ui->popup_toast_rect)) {
        if (!ui->status_notice[0] && ui->link_notice != NULL) mzt_ipc_revive_runtime(ipc);
        ui->status_notice[0] = '\0';
        ui->status_notice_until_ms = 0.0;
        ui->status_notice_is_error = false;
        ui->status_notice_is_warning = false;
        ui->popup_toast_rect.visible = false;
        return true;
    }

    /* 0. Anchored right-click context menu (including active cascading submenu) */
    if (ui->ctx_menu.open) {
        if (!ui->ctx_menu.rect.visible) {
            mzt_ctx_menu_close(ui);
            return true;
        } else {
            int sub_idx = -1;
            mzt_ctx_submenu *sub = mzt_ctx_active_submenu(ui, &sub_idx);
            if (sub != NULL && sub->rect.visible && mzt_point_in_popup(mx, my, &sub->rect)) {
                float cy = sub->rect.y + mzt_ctx_sub_top_offset(sub) -
                           (float)ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT_SUB].y;
                for (int i = 0; i < sub->count; ++i) {
                    const mzt_ctx_item *sit = &sub->items[i];
                    float h = mzt_ctx_sub_item_height(sub, sit);
                    if (!sit->is_sep && !sit->is_header && my >= cy && my < cy + h) {
                        (void)mzt_ui_invoke_ctx_sub_action(ui, sub_idx, i, ipc, win);
                        return true;
                    }
                    cy += h;
                }
                return true;
            }
            if (mzt_point_in_popup(mx, my, &ui->ctx_menu.rect)) {
                float cy = ui->ctx_menu.rect.y + mzt_ctx_menu_top_offset(&ui->ctx_menu) -
                           (float)ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT].y;
                for (int i = 0; i < ui->ctx_menu.count; ++i) {
                    const mzt_ctx_item *it = &ui->ctx_menu.items[i];
                    float h = mzt_ctx_menu_item_height(&ui->ctx_menu, it);
                    if (!it->is_sep && !it->is_header && my >= cy && my < cy + h) {
                        (void)mzt_ui_invoke_ctx_action(ui, i, ipc, win);
                        return true;
                    }
                    cy += h;
                }
                return true;
            }
            mzt_ctx_menu_close(ui);
            return true;
        }
    }

    /* 0a. Multi-select Listening History Destination popover (sticky, drawn over both view & modal) */
    if (ui->hist_dest_popover_open && ui->popup_hist_dest_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_hist_dest_rect)) {
            const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            if (!mzt_hist_dest_current(ui, st)) {
                mzt_ui_set_notice_ex(ui, "Check the destinations after status refreshes.", true, false, 5000);
                return true;
            }
            float py = ui->popup_hist_dest_rect.y - (float)ui->popup_scroll[MZT_POPUP_SCROLL_HISTORY_DEST].y;
            if (my >= py + 4.0f && my < py + 28.0f) {
                mzt_hist_dest_clear(ui);
                mzt_ui_sync_history(ui, ipc, mzt_now_ms());
                return true;
            }
            if (st != NULL && my >= py + 37.0f) {
                int idx = (int)floorf((my - (py + 37.0f)) / 24.0f);
                if (idx >= 0 && (size_t)idx < st->scrobbler_count &&
                    mzt_scrobbler_target(st, st->scrobblers[idx].id)) {
                    mzt_hist_dest_toggle(ui, st->scrobblers[idx].id);
                    mzt_ui_sync_history(ui, ipc, mzt_now_ms());
                }
            }
            return true;
        }
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_HISTORY_DEST);
        ui->hist_dest_popover_open = false;
        return true;
    }

    /* 0b. Local modal */
    if (ui->active_modal != MZT_MODAL_NONE || ui->diff_modal_open) {
        return handle_modal_click(ui, mx, my, clicks, ipc, win);
    }

    /* 0c. Library Artists Floating Corner Popover (8 group modes + Show counts + Filter shortcut) */
    if (ui->group_by_dropdown_open && ui->popup_group_by_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_group_by_rect)) {
            static const char *const gkeys[8] = {
                "album_artist", "track_artist", "genre", "label", "year", "directory", "rating", "unrated"
            };
            float py = ui->popup_group_by_rect.y - (float)ui->popup_scroll[MZT_POPUP_SCROLL_GROUP_BY].y;
            if (my >= py + 24.0f && my < py + 24.0f + 8.0f * 24.0f) {
                int row = (int)floorf((my - (py + 24.0f)) / 24.0f);
                if (row >= 0 && row < 8) {
                    ui->group_by_dropdown_open = false;
                    apply_library_group_mode(ui, gkeys[row]);
                }
            } else if (my >= py + 225.0f && my < py + 249.0f) {
                ui->layout.artists_show_counts = !ui->layout.artists_show_counts;
                mzt_ui_persist_workspace_runtime(ui);
            } else if (my >= py + 249.0f && my < py + 273.0f) {
                mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_GROUP_BY);
                ui->group_by_dropdown_open = false;
                ui->lib_focus_panel = MZT_LP_ARTISTS;
                mzt_psb_open(ui, MZT_PSB_LIB_ARTISTS, win);
                return true;
            }
        }
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_GROUP_BY);
        ui->group_by_dropdown_open = false;
        return true;
    }

    /* 0d. Library Albums Floating Corner Popover (6 sorts, Desc, Reverse groups, Alignment, Filter) */
    if (ui->album_sort_dropdown_open && ui->popup_album_sort_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_album_sort_rect)) {
            static const char *const skeys[6] = {"artist", "year", "title", "added", "rating", "plays"};
            float px = ui->popup_album_sort_rect.x;
            float pw = ui->popup_album_sort_rect.w;
            float py = ui->popup_album_sort_rect.y - (float)ui->popup_scroll[MZT_POPUP_SCROLL_ALBUM_SORT].y;
            if (my >= py + 24.0f && my < py + 24.0f + 6.0f * 24.0f) {
                int row = (int)floorf((my - (py + 24.0f)) / 24.0f);
                if (row >= 0 && row < 6) {
                    ui->album_sort_dropdown_open = false;
                    apply_library_album_sort(ui, skeys[row]);
                }
            } else if (my >= py + 177.0f && my < py + 201.0f) {
                ui->layout.albums_sort_desc = !ui->layout.albums_sort_desc;
                ui->live_lib_init_requested = false;
                ui->cat_cache_valid = false;
                mzt_ui_persist_workspace_runtime(ui);
                return true; /* Keep open so user can also toggle Reverse groups too */
            } else if (my >= py + 201.0f && my < py + 225.0f) {
                if (ui->layout.albums_sort_desc) {
                    ui->layout.albums_reverse_groups = !ui->layout.albums_reverse_groups;
                    ui->live_lib_init_requested = false;
                    ui->cat_cache_valid = false;
                    mzt_ui_persist_workspace_runtime(ui);
                }
                return true;
            } else if (my >= py + 254.0f && my < py + 278.0f) {
                cat_copy(ui->layout.albums_text_align, sizeof(ui->layout.albums_text_align),
                         (mx < px + pw * 0.5f) ? "left" : "center");
                mzt_ui_persist_workspace_runtime(ui);
                return true;
            } else if (my >= py + 287.0f && my < py + 311.0f) {
                mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_ALBUM_SORT);
                ui->album_sort_dropdown_open = false;
                ui->lib_focus_panel = MZT_LP_ALBUMS;
                mzt_psb_open(ui, MZT_PSB_LIB_ALBUMS, win);
                return true;
            }
        }
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_ALBUM_SORT);
        ui->album_sort_dropdown_open = false;
        return true;
    }

    /* 0d2. Library Tracks Floating Corner Popover (Columns visibility, priority cycle, Options, Filter) */
    if (ui->track_cols_popover_open && ui->popup_track_cols_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_track_cols_rect)) {
            int ccnt = ui->layout.track_cols.count;
            float px = ui->popup_track_cols_rect.x;
            float pw = ui->popup_track_cols_rect.w;
            float py = ui->popup_track_cols_rect.y - (float)ui->popup_scroll[MZT_POPUP_SCROLL_TRACK_COLUMNS].y;
            float cols_top = py + 24.0f;
            float cols_bot = cols_top + (float)ccnt * 24.0f;
            if (my >= cols_top && my < cols_bot) {
                int idx = (int)floorf((my - cols_top) / 24.0f);
                if (idx >= 0 && idx < ccnt) {
                    mzt_col_spec *cs = &ui->layout.track_cols.cols[idx];
                    if (mx >= px + pw - 60.0f) {
                        cs->priority = (mzt_col_priority)(((int)cs->priority + 1) % 3);
                    } else {
                        cs->visible = !cs->visible;
                        mzt_layout_sync_cols_from_table(&ui->layout);
                    }
                    mzt_ui_persist_workspace_runtime(ui);
                }
                return true; /* Sticky so multiple column toggles/priorities can be adjusted */
            }
            float opt_y = cols_bot + 9.0f;
            if (my >= opt_y && my < opt_y + 24.0f) {
                mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_TRACK_COLUMNS);
                ui->track_cols_popover_open = false;
                mzt_dialogs_open(ui, MZT_DLG_COLUMN_OPTIONS, ipc, win);
                return true;
            }
            if (my >= opt_y + 24.0f && my < opt_y + 48.0f) {
                mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_TRACK_COLUMNS);
                ui->track_cols_popover_open = false;
                ui->lib_focus_panel = MZT_LP_TRACKS;
                mzt_psb_open(ui, MZT_PSB_LIB_TRACKS, win);
                return true;
            }
        }
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_TRACK_COLUMNS);
        ui->track_cols_popover_open = false;
        return true;
    }

    /* 0e. Files Root Selector dropdown */
    if (ui->files_root_dropdown_open && ui->popup_files_root_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_files_root_rect)) {
            const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            double rel_y = (double)(my - (ui->popup_files_root_rect.y + 4.0f)) + ui->files_root_scroll_y;
            choose_root(ui, st, (int)floor(rel_y / 24.0));
            return true;
        }
        mzt_smooth_cancel(&ui->files_root_smooth);
        ui->files_root_dropdown_open = false;
        return true;
    }

    /* 2. Open top menu dropdown and/or compact menu picker */
    if ((ui->open_menu_idx >= 0 && ui->popup_menu_rect.visible) ||
        (ui->compact_menu_open && ui->popup_compact_picker_rect.visible)) {
        if (ui->open_menu_idx >= 0 && ui->popup_menu_rect.visible &&
            mzt_point_in_popup(mx, my, &ui->popup_menu_rect)) {
            const mzt_ipc_state *mst = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
            const mzt_menu_def *md = mzt_visible_menu_def(ui->open_menu_idx, mst);
            if (md != NULL) {
                float cy = ui->popup_menu_rect.y + 4.0f - (float)ui->popup_scroll[MZT_POPUP_SCROLL_MENU].y;
                for (int i = 0; i < md->count; ++i) {
                    if (md->entries[i].is_sep) {
                        cy += 9.0f;
                        continue;
                    }
                    if (my >= cy && my < cy + 24.0f) {
                        if (!mzt_menu_action_enabled(ui, mst, md->entries[i].action_id)) {
                            return true;
                        }
                        if (md->entries[i].has_submenu) {
                            ui->menu_cursor.owner = MZT_OVERLAY_MENU;
                            ui->menu_cursor.row = i;
                            ui->menu_cursor.top = cy - ui->popup_menu_rect.y - 4.0f + ui->popup_scroll[MZT_POPUP_SCROLL_MENU].y;
                        }
                        (void)mzt_ui_execute_menu_action(ui, md->entries[i].action_id, ipc, win);
                        return true;
                    }
                    cy += 24.0f;
                }
                if (ui->open_menu_idx == 7 && my >= cy) {
                    size_t index = (size_t)floorf((my - cy) / 24.0f);
                    choose_top_extension(ui, ipc, win, index);
                }
            }
            return true;
        }
        if (ui->compact_menu_open && ui->popup_compact_picker_rect.visible &&
            mzt_point_in_popup(mx, my, &ui->popup_compact_picker_rect)) {
            int row = (int)floorf((my - (ui->popup_compact_picker_rect.y + 4.0f) + (float)ui->popup_scroll[MZT_POPUP_SCROLL_COMPACT_MENU].y) / 24.0f);
            if (row >= 0 && row < 10) {
                ui->open_menu_idx = row;
                ui->compact_picker_hover = row;
            }
            return true;
        }
        /* Allow clicking directly onto menu bar to switch/close */
        gishur_box mb = {0};
        if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_MENU_STRIP, &mb) &&
            mzt_point_in_box(mx, my, &mb)) {
            if (ui->menu_compact_menu) {
                mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_COMPACT_MENU);
                ui->compact_menu_open = false;
                mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MENU);
                ui->open_menu_idx = -1;
                return true;
            }
            for (int i = 0; i < 10; ++i) {
                gishur_box ib = {0};
                if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_MENU_ITEM_BASE + i), &ib) &&
                    mzt_point_in_box(mx, my, &ib)) {
                    ui->open_menu_idx = (ui->open_menu_idx == i) ? -1 : i;
                    return true;
                }
            }
        }
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MENU);
        ui->open_menu_idx = -1;
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_COMPACT_MENU);
        ui->compact_menu_open = false;
        return true;
    }

    /* 3. NavigationBar Extensions dynamic uncapped dropdown */
    if (ui->ext_dropdown_open && ui->popup_ext_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_ext_rect)) {
            float cy = ui->popup_ext_rect.y + 4.0f - (float)ui->popup_scroll[MZT_POPUP_SCROLL_EXTENSIONS].y;
            for (int i = 0; i < ui->ext_drop_count; ++i) {
                const mzt_ext_drop_item *di = &ui->ext_drop_items[i];
                if (di->is_sep) { cy += 9.0f; continue; }
                if (di->is_header) { cy += 20.0f; continue; }
                if (my >= cy && my < cy + 26.0f) {
                    choose_extension(ui, ipc, win, i);
                    return true;
                }
                cy += 26.0f;
            }
            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXTENSIONS);
            ui->ext_dropdown_open = false;
            return true;
        }
        mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXTENSIONS);
        ui->ext_dropdown_open = false;
        return true;
    }

    /* 3b. Extensions Account Picker popover */
    if (ui->ext_acct_popover_open) {
        if (!ui->popup_ext_acct_rect.visible) {
            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_ACCOUNT);
            ui->ext_acct_popover_open = false;
        } else {
            if (mzt_point_in_popup(mx, my, &ui->popup_ext_acct_rect)) {
                const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
                const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
                bool accts_match = (st != NULL && (st->ext_accounts_ext_id[0] == '\0' || aext == NULL ||
                                                   strcmp(st->ext_accounts_ext_id, aext->id) == 0));
                size_t acnt = (st != NULL && accts_match) ? st->ext_account_count : 0U;
                float cy = ui->popup_ext_acct_rect.y + 4.0f - (float)ui->popup_scroll[MZT_POPUP_SCROLL_EXT_ACCOUNT].y;
                float row_h = 38.0f;
                if (acnt == 0U) {
                    cy += row_h;
                } else {
                    for (size_t ai = 0U; ai < acnt; ++ai) {
                        if (my >= cy && my < cy + row_h) {
                            const mzt_ext_account *acc = &st->ext_accounts[ai];
                            const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : st->ext_active_id;
                            if (ipc != NULL && eid[0] != '\0') {
                                (void)mzt_ipc_ext_account_switch(ipc, eid, acc->id, acc->label, acc->handle);
                            }
                            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_ACCOUNT);
                            ui->ext_acct_popover_open = false;
                            return true;
                        }
                        cy += row_h;
                    }
                }
                cy += 9.0f;
                if (my >= cy && my < cy + 28.0f) {
                    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_ACCOUNT);
                    ui->ext_acct_popover_open = false;
                    mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                    return true;
                }
                cy += 28.0f;
                if (st != NULL && st->conn == MZT_CONN_CONNECTED && aext != NULL &&
                    my >= cy && my < cy + 28.0f) {
                    for (int ci = 0; ci < aext->connection_count; ++ci) {
                        if (aext->connections[ci].connected && !aext->connections[ci].retired) {
                            if (mzt_ipc_ext_remove_connection(ipc, aext->id,
                                                              aext->connections[ci].connection,
                                                              aext->connections[ci].generation)) {
                                mzt_ui_set_notice(ui, "Signing out...");
                            }
                            break;
                        }
                    }
                    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_ACCOUNT);
                    ui->ext_acct_popover_open = false;
                    return true;
                }
                mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_ACCOUNT);
                ui->ext_acct_popover_open = false;
                return true;
            }
            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_ACCOUNT);
            ui->ext_acct_popover_open = false;
            return true;
        }
    }

    /* 3c. Extensions Destination Overflow popover */
    if (ui->ext_dest_overflow_open) {
        if (!ui->popup_ext_dest_overflow_rect.visible) {
            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_DEST);
            ui->ext_dest_overflow_open = false;
        } else {
            if (mzt_point_in_popup(mx, my, &ui->popup_ext_dest_overflow_rect)) {
                int row = (int)floorf((my - (ui->popup_ext_dest_overflow_rect.y + 4.0f) +
                                       (float)ui->popup_scroll[MZT_POPUP_SCROLL_EXT_DEST].y) / 26.0f);
                choose_overflow(ui, ipc, row);
                return true;
            }
            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_EXT_DEST);
            ui->ext_dest_overflow_open = false;
            return true;
        }
    }

    /* 4. Heart preference menu */
    if (ui->heart_menu_open && ui->popup_heart_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_heart_rect)) {
            int row = (int)floorf((my - (ui->popup_heart_rect.y + 4.0f)) / 26.0f);
            if (menu_target(ui, MZT_OVERLAY_HEART, row, NULL, mzt_ipc_get_state(ipc), true)) {
                choose_preference(ui, ipc, row);
            } else {
                ui->heart_menu_open = false;
                mzt_ui_set_notice(ui, "Menu item changed. Open the menu again.");
            }
            return true;
        }
        ui->heart_menu_open = false;
        return true;
    }

    /* 5. Vertical volume slider popover */
    if (ui->volume_popover_open && ui->popup_vol_rect.visible) {
        if (mzt_point_in_popup(mx, my, &ui->popup_vol_rect)) {
            float ty0 = ui->popup_vol_rect.y + 14.0f;
            float th_len = ui->popup_vol_rect.h - 28.0f;
            float frac = 1.0f - (my - ty0) / (th_len > 1.0f ? th_len : 1.0f);
            if (frac < 0.0f) frac = 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            double pct = floor((double)frac * 100.0 + 0.5);
            if (pct > 0.5) ui->last_nonzero_volume = pct;
            (void)p6_numeric_set_value(&ui->volume_numeric, pct);
            ui->last_synced_volume = pct;
            mzt_ipc_volume(ipc, pct);
            return true;
        }
        gishur_box vb = {0};
        if (ui->has_gframe && mzt_find_box(&ui->last_gframe, ID_BTN_VOL_ICON, &vb) &&
            mzt_point_in_box(mx, my, &vb)) {
            toggle_mute(ui, ipc);
            return true;
        }
        ui->volume_popover_open = false;
        return true;
    }

    return false;
}

static p6_key_event sdl_to_p6_key_event(SDL_Keycode key, SDL_Keymod mod) {
    uint32_t mods = 0U;
    if (mod & SDL_KMOD_SHIFT) mods |= P6_MOD_SHIFT;
    if (mod & SDL_KMOD_CTRL)  mods |= P6_MOD_CTRL;
    if (mod & SDL_KMOD_ALT)   mods |= P6_MOD_ALT;
    if (mod & SDL_KMOD_GUI)   mods |= P6_MOD_SUPER;

    p6_key pk = P6_KEY_NONE;
    switch (key) {
    case SDLK_LEFT:      pk = P6_KEY_LEFT; break;
    case SDLK_RIGHT:     pk = P6_KEY_RIGHT; break;
    case SDLK_UP:        pk = P6_KEY_UP; break;
    case SDLK_DOWN:      pk = P6_KEY_DOWN; break;
    case SDLK_HOME:      pk = P6_KEY_HOME; break;
    case SDLK_END:       pk = P6_KEY_END; break;
    case SDLK_PLUS:
    case SDLK_EQUALS:
    case SDLK_KP_PLUS:   pk = P6_KEY_PLUS; break;
    case SDLK_MINUS:
    case SDLK_KP_MINUS:  pk = P6_KEY_MINUS; break;
    case SDLK_BACKSPACE: pk = P6_KEY_BACKSPACE; break;
    case SDLK_DELETE:    pk = P6_KEY_DELETE; break;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:  pk = P6_KEY_ENTER; break;
    case SDLK_ESCAPE:    pk = P6_KEY_ESCAPE; break;
    case SDLK_TAB:       pk = P6_KEY_TAB; break;
    case SDLK_SPACE:     pk = P6_KEY_SPACE; break;
    case SDLK_A:         pk = P6_KEY_A; break;
    case SDLK_C:         pk = P6_KEY_C; break;
    case SDLK_V:         pk = P6_KEY_V; break;
    case SDLK_X:         pk = P6_KEY_X; break;
    default:             break;
    }
    return (p6_key_event){.key = pk, .mods = mods};
}

static bool handle_sheet_pointer_down(mzt_ui *ui, float mx, float my, mzt_ipc *ipc, SDL_Window *win) {
    if (!ui->has_sheet_gframe) return false;
    gishur_box b = {0};

    if (ui->active_sheet == MZT_SHEET_AUTH) {
        const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;

        /* Top-most popovers (Manage v / Credential storage combo / Preference choice) intercept clicks first */
        if (ui->ext_mgr_manage_open || ui->ext_mgr_storage_open || ui->ext_mgr_prefs_choice_open >= 0) {
            const mzt_ext_mgr_hit *ph = mzt_ext_mgr_hit_at(ui, mx, my);
            if (ui->ext_mgr_prefs_choice_open >= 0) {
                int open_field = ui->ext_mgr_prefs_choice_open;
                ui->ext_mgr_prefs_choice_open = -1;
                if (ph != NULL && ph->kind == MZT_MGR_HIT_PREF_CHOICE_ITEM &&
                    ph->ext_index == open_field && st != NULL && st->ext_settings.loaded &&
                    !ext_mgr_prefs_busy(ui, st) &&
                    open_field < st->ext_settings.field_count && open_field < ui->ext_mgr_prefs_field_count) {
                    const mzt_ext_setting_field *cf = &st->ext_settings.fields[open_field];
                    if (cf->type == MZT_EXT_SETTING_CHOICE && ph->aux_index >= 0 &&
                        ph->aux_index < cf->option_count) {
                        int saved_ci = mzt_ext_settings_find_choice(cf, st->ext_settings.values[open_field].s);
                        uint32_t bit = UINT32_C(1) << (unsigned)open_field;
                        bool in_flight = !ui->ext_mgr_prefs_inflight_reset &&
                            (ui->ext_mgr_prefs_inflight_mask & bit) != 0U;
                        ui->ext_mgr_prefs_draft[open_field].choice_idx = ph->aux_index;
                        (void)mzt_ext_mgr_prefs_validate_field(ui, st, open_field);
                        if (ph->aux_index != saved_ci || in_flight) {
                            (void)ext_mgr_prefs_send_fields(ui, ipc, st, bit, 0U);
                        } else {
                            mzt_ext_mgr_prefs_recompute_dirty(ui, st);
                            if (ui->ext_mgr_prefs_notice_is_error) {
                                ui->ext_mgr_prefs_notice[0] = '\0';
                                ui->ext_mgr_prefs_notice_is_error = false;
                            }
                        }
                    }
                }
                return true;
            }
            if (ui->ext_mgr_manage_open) {
                ui->ext_mgr_manage_open = false;
                if (ph != NULL && ph->kind == MZT_MGR_HIT_MANAGE_ITEM && st != NULL &&
                    ph->ext_index >= 0 && (size_t)ph->ext_index < st->extension_count) {
                    const mzt_ext_info *ext = &st->extensions[ph->ext_index];
                    switch (ph->aux_index) {
                    case 0: { /* Sign in / Re-sign in */
                        const char *cid = NULL;
                        int64_t gen = 0;
                        for (int ci = 0; ci < ext->connection_count; ++ci) {
                            if (ext->connections[ci].connected && !ext->connections[ci].retired) {
                                cid = ext->connections[ci].connection;
                                gen = ext->connections[ci].generation;
                                break;
                            }
                        }
                        if (cid == NULL && ext->connection_count > 0) {
                            cid = ext->connections[0].connection;
                            gen = ext->connections[0].generation;
                        }
                        if (ipc != NULL) (void)mzt_ipc_ext_signin_begin(ipc, ext->id, cid, gen, NULL);
                        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Starting sign-in for %s...",
                                 ext->name[0] ? ext->name : ext->id);
                        ui->auth_notice_is_error = false;
                        break;
                    }
                    case 1: /* Accounts & retired (N) */
                        ui->ext_mgr_show_retired = !ui->ext_mgr_show_retired;
                        ui->ext_mgr_detail_scroll_y = 0.0;
                        mzt_smooth_cancel(&ui->ext_mgr_detail_smooth);
                        break;
                    case 2: /* Approve local changes / Enable / Disable */
                        if (strcasecmp(ext->state, "needs-approval") == 0 ||
                            strcasecmp(ext->state, "needs_approval") == 0) {
                            if (ipc != NULL) (void)mzt_ipc_ext_approve_update(ipc, ext->id);
                            snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                                     "Approving updated binary for %s...",
                                     ext->name[0] ? ext->name : ext->id);
                            ui->auth_notice_is_error = false;
                        } else {
                            request_extension_toggle(ui, ipc, ext);
                        }
                        break;
                    case 3: /* Check for updates */
                        if (ipc != NULL) (void)mzt_ipc_ext_check_updates(ipc, ext->id);
                        snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Checking for extension updates...");
                        ui->auth_notice_is_error = false;
                        break;
                    case 4: /* Install from path or URL... */
                        ui->ext_mgr_install_open = true;
                        focus_auth_sheet_input(ui, 1, win);
                        break;
                    case 5:
                    case 6:
                    case 7:
                        mzt_dialogs_open_extension_workflow(ui, ext->id, ph->aux_index - 5, ipc, win);
                        break;
                    case 8: /* Preferences... */
                        if (mzt_ext_mgr_has_declared_prefs(st, ext)) {
                            mzt_ext_mgr_prefs_sync_draft(ui, st);
                            ui->ext_mgr_prefs_open = true;
                            ui->ext_mgr_prefs_choice_open = -1;
                            if (!ui->ext_mgr_prefs_notice_is_error) ui->ext_mgr_prefs_notice[0] = '\0';
                            ui->ext_mgr_prefs_scroll_y = 0.0;
                            mzt_smooth_cancel(&ui->ext_mgr_prefs_smooth);
                            focus_auth_sheet_input(ui, -1, win);
                        }
                        break;
                    default:
                        if (ph->aux_index >= 100 && ipc != NULL) {
                            int ci = ph->aux_index - 100;
                            if (ci >= 0 && ci < ext->connection_count) {
                                const mzt_ext_conn *cn = &ext->connections[ci];
                                char clbl_copy[192];
                                if (cn->account_label[0] && cn->account_handle[0] &&
                                    strcmp(cn->account_label, cn->account_handle) != 0) {
                                    snprintf(clbl_copy, sizeof(clbl_copy), "%s (%s)",
                                             cn->account_label, cn->account_handle);
                                } else if (cn->account_label[0]) {
                                    snprintf(clbl_copy, sizeof(clbl_copy), "%s", cn->account_label);
                                } else if (cn->account_handle[0]) {
                                    snprintf(clbl_copy, sizeof(clbl_copy), "%s", cn->account_handle);
                                } else {
                                    snprintf(clbl_copy, sizeof(clbl_copy), "%s", cn->connection);
                                }
                                ui->ext_mgr_notice_seen_rev = st->ext_manager_notice_rev;
                                if (mzt_ipc_ext_remove_connection(ipc, ext->id, cn->connection, cn->generation)) {
                                    snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                                             "Removing connection %.150s...", clbl_copy);
                                    ui->auth_notice_is_error = false;
                                } else {
                                    snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                                             "Could not request removal of %.150s.", clbl_copy);
                                    ui->auth_notice_is_error = true;
                                }
                            }
                        }
                        break;
                    }
                }
                return true;
            }
            if (ui->ext_mgr_storage_open) {
                ui->ext_mgr_storage_open = false;
                if (ph != NULL && ph->kind == MZT_MGR_HIT_STORAGE_ITEM) {
                    static const char *const BKS[3] = {"keyring", "memory", "passphrase"};
                    static const char *const BK_MSGS[3] = {
                        "Selected OS Keyring credential storage.",
                        "Selected session-only Memory storage.",
                        "Selected Passphrase Vault credential storage.",
                    };
                    int idx = (ph->aux_index >= 0 && ph->aux_index < 3) ? ph->aux_index : 0;
                    if (ipc != NULL) (void)mzt_ipc_ext_vault_select_backend(ipc, BKS[idx]);
                    if (idx == 2) ui->ext_mgr_vault_expanded = true;
                    snprintf(ui->auth_notice, sizeof(ui->auth_notice), "%s", BK_MSGS[idx]);
                    ui->auth_notice_is_error = false;
                }
                return true;
            }
        }

        /* Commit an active preference text/number field on any blur click outside controls that batch or reset it. */
        if (ui->ext_mgr_prefs_open && ui->ext_mgr_prefs_focus_field >= 0 && ui->ext_prefs_input.focused) {
            const mzt_ext_mgr_hit *pre_h = mzt_ext_mgr_hit_at(ui, mx, my);
            bool skip_flush = (pre_h != NULL &&
                (pre_h->kind == MZT_MGR_HIT_PREF_BOOL ||
                 pre_h->kind == MZT_MGR_HIT_PREF_INT_DEC ||
                 pre_h->kind == MZT_MGR_HIT_PREF_INT_INC ||
                 pre_h->kind == MZT_MGR_HIT_PREF_RESET ||
                 (pre_h->kind == MZT_MGR_HIT_PREF_TEXT &&
                  pre_h->aux_index == ui->ext_mgr_prefs_focus_field)));
            if (!skip_flush) {
                (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, false);
            }
        }

        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_CLOSE, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_CARD, &b) && !mzt_point_in_box(mx, my, &b)) {
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win); return true;
        }

        if (ui->ext_disable_target[0] != '\0') {
            bool confirm = mzt_point_in_box(mx, my, &ui->ext_disable_confirm_box);
            if (confirm || mzt_point_in_box(mx, my, &ui->ext_disable_cancel_box)) {
                if (confirm && mzt_ext_storage_waiting(st)) return true;
                if (confirm) (void)mzt_ipc_ext_set_enabled(ipc, ui->ext_disable_target, false, true);
                ui->ext_disable_target[0] = '\0';
                ui->auth_notice[0] = '\0';
                return true;
            }
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_INSTALL_BROWSE, &b) &&
            mzt_point_in_box(mx, my, &b)) {
            (void)mzt_native_picker_open(ui, win, -1, MZT_PICKER_EXTENSION_FILE);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_INSTALL_FOLDER, &b) &&
            mzt_point_in_box(mx, my, &b)) {
            (void)mzt_native_picker_open(ui, win, -1, MZT_PICKER_FOLDER);
            return true;
        }

        /* Progressive-disclosure inline Install bar + Online release checks */
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_ONLINE_CHK, &b) && mzt_point_in_box(mx, my, &b)) {
            bool next_on = !(st != NULL && st->ext_online_checks);
            if (ipc != NULL) (void)mzt_ipc_ext_set_online_checks(ipc, next_on);
            snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                     next_on ? "Online release checks enabled." : "Online release checks disabled.");
            ui->auth_notice_is_error = false;
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_INSTALL_BOX, &b) && mzt_point_in_box(mx, my, &b)) {
            focus_auth_sheet_input(ui, 1, win);
            gishur_box tb = ui->last_ext_install_text_box;
            if (tb.width <= 1.0f) {
                tb = (gishur_box){b.x + 6.0f, b.y, b.width - 12.0f, b.height, gishur_attach_idx_invalid(), 0U};
            }
            bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            (void)p6_text_input_mouse_down(&ui->ext_install_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_INSTALL_BTN, &b) && mzt_point_in_box(mx, my, &b)) {
            submit_ext_installer(ui, ipc, st, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_EXT_INSTALL_CANCEL, &b) && mzt_point_in_box(mx, my, &b)) {
            dismiss_ext_installer(ui, win);
            return true;
        }

        /* Credential storage combo trigger & Vault options expander */
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_COMBO, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->ext_mgr_storage_open = !ui->ext_mgr_storage_open;
            ui->ext_mgr_manage_open = false;
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_TOGGLE, &b) && mzt_point_in_box(mx, my, &b)) {
            ui->ext_mgr_manage_open = false;
            ui->ext_mgr_storage_open = false;
            if (ui->ext_mgr_vault_expanded) {
                ui->ext_mgr_vault_expanded = false;
                mzt_scrub_auth_sheet_secret(ui, false);
                p6_password_set_focused(&ui->auth_password, false);
                p6_toggle_set_focused(&ui->auth_reveal_toggle, false);
                mzt_sync_text_input_mode(ui, win);
            } else {
                ui->ext_mgr_vault_expanded = true;
                focus_auth_sheet_input(ui, 0, win);
            }
            return true;
        }

        /* Secret Storage & Passphrase Vault controls */
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_KEYRING, &b) && mzt_point_in_box(mx, my, &b)) {
            if (ipc != NULL) (void)mzt_ipc_ext_vault_select_backend(ipc, "keyring");
            snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Selected OS Keyring credential storage.");
            ui->auth_notice_is_error = false;
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_PASS, &b) && mzt_point_in_box(mx, my, &b)) {
            if (ipc != NULL) (void)mzt_ipc_ext_vault_select_backend(ipc, "passphrase");
            snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Selected Passphrase Vault credential storage.");
            ui->auth_notice_is_error = false;
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_MEM, &b) && mzt_point_in_box(mx, my, &b)) {
            if (ipc != NULL) (void)mzt_ipc_ext_vault_select_backend(ipc, "memory");
            snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Selected session-only Memory storage.");
            ui->auth_notice_is_error = false;
            return true;
        }
        if ((mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_CREATE, &b) && mzt_point_in_box(mx, my, &b)) ||
            (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_UNLOCK, &b) && mzt_point_in_box(mx, my, &b))) {
            gishur_box cb = {0};
            bool is_create = mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_CREATE, &cb) &&
                             mzt_point_in_box(mx, my, &cb);
            if (ui->auth_password.byte_len == 0U) {
                snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                         "Enter a vault passphrase in the protected field below first.");
                ui->auth_notice_is_error = true;
                focus_auth_sheet_input(ui, 0, win);
            } else {
                char pass_tmp[sizeof(ui->auth_token_buf) + 1U];
                size_t plen = ui->auth_password.byte_len;
                if (plen > sizeof(ui->auth_token_buf)) plen = sizeof(ui->auth_token_buf);
                memcpy(pass_tmp, ui->auth_token_buf, plen);
                pass_tmp[plen] = '\0';
                if (ipc != NULL) (void)mzt_ipc_ext_vault_open(ipc, is_create, pass_tmp);
                ext_secure_zero_local(pass_tmp, sizeof(pass_tmp));
                mzt_scrub_auth_sheet_secret(ui, false);
                snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                         is_create ? "Vault creation requested and passphrase scrubbed."
                                   : "Vault unlock requested and passphrase scrubbed.");
                ui->auth_notice_is_error = false;
                mzt_sync_text_input_mode(ui, win);
            }
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_VAULT_LOCK, &b) && mzt_point_in_box(mx, my, &b)) {
            if (ipc != NULL) (void)mzt_ipc_ext_vault_lock(ipc);
            snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Passphrase vault locked.");
            ui->auth_notice_is_error = false;
            return true;
        }

        /* OverlayScrollBar grabs in Installed Extensions list and Detail pane */
        if (mzt_overlay_sb_mouse_down(&ui->ext_mgr_list_sb, &ui->ext_mgr_list_smooth,
                                      &ui->ext_mgr_list_scroll_y, mx, my)) {
            return true;
        }
        if (mzt_overlay_sb_mouse_down(&ui->ext_mgr_detail_sb, &ui->ext_mgr_detail_smooth,
                                      &ui->ext_mgr_detail_scroll_y, mx, my)) {
            return true;
        }
        if (ui->ext_mgr_prefs_open &&
            mzt_overlay_sb_mouse_down(&ui->ext_mgr_prefs_sb, &ui->ext_mgr_prefs_smooth,
                                      &ui->ext_mgr_prefs_scroll_y, mx, my)) {
            return true;
        }

        /* Dynamic hits inside Installed Extensions list, Connections inspector, Preferences, and Sign-In panel */
        const mzt_ext_mgr_hit *mh = mzt_ext_mgr_hit_at(ui, mx, my);
        if (mh != NULL) {
            if (mh->kind >= MZT_MGR_HIT_REPORT_RETRY && mh->kind <= MZT_MGR_HIT_REPORT_CONFIRM) {
                report_control(ui, ipc, mh);
                return true;
            }
            ui->report_confirm[0] = ui->report_focus[0] = '\0';
            const mzt_ext_info *ext = (st != NULL && mh->ext_index >= 0 &&
                                       (size_t)mh->ext_index < st->extension_count)
                ? &st->extensions[mh->ext_index] : NULL;
            switch (mh->kind) {
            case MZT_MGR_HIT_EXT_ROW:
                if (ui->ext_mgr_selected != mh->ext_index) {
                    ui->ext_mgr_selected = mh->ext_index;
                    ui->ext_mgr_detail_scroll_y = 0.0;
                    mzt_smooth_cancel(&ui->ext_mgr_detail_smooth);
                    mzt_ext_mgr_prefs_reset_ui(ui);
                    mzt_sync_text_input_mode(ui, win);
                    if (ipc != NULL && ext != NULL && ext->id[0] != '\0') {
                        if (ext->has_settings_known && !ext->has_settings) {
                            mzt_ipc_ext_settings_clear(ipc);
                            ui->live_ext_settings_id[0] = '\0';
                        } else {
                            cat_copy(ui->live_ext_settings_id, sizeof(ui->live_ext_settings_id), ext->id);
                            ui->live_ext_settings_conn = st != NULL ? st->connection_generation : 0ULL;
                            ui->live_seen_ext_settings_rev = st != NULL ? st->extensions_push_rev : 0ULL;
                            (void)mzt_ipc_ext_settings_get(ipc, ext->id);
                        }
                    }
                }
                return true;
            case MZT_MGR_HIT_EXT_TOGGLE:
                request_extension_toggle(ui, ipc, ext);
                return true;
            case MZT_MGR_HIT_EXT_AUTO_UPD:
                if (ipc != NULL && ext != NULL) {
                    (void)mzt_ipc_ext_set_auto_update(ipc, ext->id, !ext->auto_update);
                }
                return true;
            case MZT_MGR_HIT_EXT_UPDATE:
                if (ipc != NULL && ext != NULL) {
                    if (strcasecmp(ext->state, "needs-approval") == 0 || strcasecmp(ext->state, "needs_approval") == 0) {
                        (void)mzt_ipc_ext_approve_update(ipc, ext->id);
                    } else {
                        (void)mzt_ipc_ext_install_update(ipc, ext->id);
                    }
                }
                return true;
            case MZT_MGR_HIT_EXT_SIGNIN:
                if (ipc != NULL && ext != NULL) {
                    ui->ext_mgr_selected = mh->ext_index;
                    const char *cid = NULL;
                    int64_t gen = 0;
                    if (mh->aux_index >= 0 && mh->aux_index < ext->connection_count) {
                        cid = ext->connections[mh->aux_index].connection;
                        gen = ext->connections[mh->aux_index].generation;
                    } else {
                        for (int ci = 0; ci < ext->connection_count; ++ci) {
                            if (ext->connections[ci].connected && !ext->connections[ci].retired) {
                                cid = ext->connections[ci].connection;
                                gen = ext->connections[ci].generation;
                                break;
                            }
                        }
                        if (cid == NULL && ext->connection_count > 0) {
                            cid = ext->connections[0].connection;
                            gen = ext->connections[0].generation;
                        }
                    }
                    (void)mzt_ipc_ext_signin_begin(ipc, ext->id, cid, gen, NULL);
                    snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Starting sign-in for %s...",
                             ext->name[0] ? ext->name : ext->id);
                    ui->auth_notice_is_error = false;
                }
                return true;
            case MZT_MGR_HIT_EXT_CONNECT:
                if (ipc != NULL && ext != NULL) (void)mzt_ipc_ext_connect(ipc, ext->id);
                return true;
            case MZT_MGR_HIT_EXT_OPEN:
                if (ext != NULL) {
                    char eid_copy[96];
                    char dst_copy[64];
                    cat_copy(eid_copy, sizeof(eid_copy), ext->id);
                    cat_copy(dst_copy, sizeof(dst_copy),
                             ext->destination_count > 0 ? ext->destinations[0].id : "home");
                    mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
                    ext_select_destination(ui, ipc, st, eid_copy, 0, dst_copy);
                }
                return true;
            case MZT_MGR_HIT_CONN_REMOVE:
                if (ipc != NULL && ext != NULL && mh->aux_index >= 0 && mh->aux_index < ext->connection_count) {
                    const mzt_ext_conn *cn = &ext->connections[mh->aux_index];
                    const char *clbl = cn->account_label[0] ? cn->account_label
                                     : (cn->account_handle[0] ? cn->account_handle : cn->connection);
                    char clbl_copy[128];
                    snprintf(clbl_copy, sizeof(clbl_copy), "%s", clbl);
                    if (st != NULL) ui->ext_mgr_notice_seen_rev = st->ext_manager_notice_rev;
                    if (mzt_ipc_ext_remove_connection(ipc, ext->id, cn->connection, cn->generation)) {
                        snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                                 "Removing connection %s...", clbl_copy);
                        ui->auth_notice_is_error = false;
                    } else {
                        snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                                 "Could not request removal of %s.", clbl_copy);
                        ui->auth_notice_is_error = true;
                    }
                }
                return true;
            case MZT_MGR_HIT_TOGGLE_RETIRED:
                ui->ext_mgr_show_retired = !ui->ext_mgr_show_retired;
                ui->ext_mgr_detail_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_mgr_detail_smooth);
                return true;
            case MZT_MGR_HIT_SIGNIN_CHOICE:
                ui->ext_signin_selected_choice = mh->aux_index;
                return true;
            case MZT_MGR_HIT_SIGNIN_INPUT: {
                focus_auth_sheet_input(ui, 2, win);
                gishur_box tb = ui->last_ext_signin_text_box;
                if (tb.width <= 1.0f) {
                    tb = (gishur_box){mh->rect.x + 6.0f, mh->rect.y, mh->rect.width - 12.0f, mh->rect.height,
                                      gishur_attach_idx_invalid(), 0U};
                }
                bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                (void)p6_text_input_mouse_down(&ui->ext_signin_text_input, mx - tb.x, tb.width, shift,
                                               (uint64_t)mzt_now_ms(), &geom);
                return true;
            }
            case MZT_MGR_HIT_SIGNIN_COPY:
                if (st != NULL && st->ext_signin.user_code[0] != '\0') {
                    (void)SDL_SetClipboardText(st->ext_signin.user_code);
                    snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Copied sign-in code to clipboard.");
                    ui->auth_notice_is_error = false;
                }
                return true;
            case MZT_MGR_HIT_SIGNIN_LAUNCH:
                if (ipc != NULL && st != NULL && st->ext_signin.extension_id[0] != '\0') {
                    (void)mzt_ipc_ext_signin_launch(ipc, st->ext_signin.extension_id,
                                                    st->ext_signin.owner, st->ext_signin.ticket);
                    snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Launching browser for sign-in...");
                    ui->auth_notice_is_error = false;
                }
                return true;
            case MZT_MGR_HIT_SIGNIN_SUBMIT:
                if (ipc != NULL && st != NULL && st->ext_signin.extension_id[0] != '\0') {
                    const mzt_ext_signin_state *si = &st->ext_signin;
                    if (si->choice_count > 0) {
                        int cidx = clamp_int(ui->ext_signin_selected_choice, 0, si->choice_count - 1);
                        (void)mzt_ipc_ext_signin_answer(ipc, si->extension_id, si->owner, si->ticket,
                                                        si->choices[cidx].id, false);
                    } else if (si->prompt_secret) {
                        if (ui->auth_password.byte_len == 0U) {
                            snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                                     "Enter the credential in the protected field below first.");
                            ui->auth_notice_is_error = true;
                            focus_auth_sheet_input(ui, 0, win);
                        } else {
                            char sec_tmp[sizeof(ui->auth_token_buf) + 1U];
                            size_t slen = ui->auth_password.byte_len;
                            if (slen > sizeof(ui->auth_token_buf)) slen = sizeof(ui->auth_token_buf);
                            memcpy(sec_tmp, ui->auth_token_buf, slen);
                            sec_tmp[slen] = '\0';
                            (void)mzt_ipc_ext_signin_answer(ipc, si->extension_id, si->owner, si->ticket,
                                                            sec_tmp, true);
                            ext_secure_zero_local(sec_tmp, sizeof(sec_tmp));
                            mzt_scrub_auth_sheet_secret(ui, false);
                            snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                                     "Sign-in credential submitted and scrubbed.");
                            ui->auth_notice_is_error = false;
                        }
                    } else {
                        const char *ans = p6_text_input_text(&ui->ext_signin_text_input);
                        (void)mzt_ipc_ext_signin_answer(ipc, si->extension_id, si->owner, si->ticket, ans, false);
                        (void)p6_text_input_clear(&ui->ext_signin_text_input);
                    }
                }
                return true;
            case MZT_MGR_HIT_SIGNIN_CANCEL:
                if (ipc != NULL && st != NULL) {
                    (void)mzt_ipc_ext_signin_cancel(ipc, st->ext_signin.extension_id, st->ext_signin.owner);
                }
                mzt_scrub_auth_sheet_secret(ui, false);
                snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Sign-in cancelled.");
                ui->auth_notice_is_error = false;
                return true;
            case MZT_MGR_HIT_MANAGE_BTN:
                ui->ext_mgr_manage_open = !ui->ext_mgr_manage_open;
                ui->ext_mgr_storage_open = false;
                return true;
            case MZT_MGR_HIT_INSTALL_OPEN:
                ui->ext_mgr_install_open = true;
                ui->ext_mgr_manage_open = false;
                ui->ext_mgr_storage_open = false;
                focus_auth_sheet_input(ui, 1, win);
                return true;
            case MZT_MGR_HIT_EXT_PREFS_OPEN:
                if (st != NULL && ext != NULL && mzt_ext_mgr_has_declared_prefs(st, ext)) {
                    mzt_ext_mgr_prefs_sync_draft(ui, st);
                    ui->ext_mgr_prefs_open = true;
                    ui->ext_mgr_prefs_choice_open = -1;
                    if (!ui->ext_mgr_prefs_notice_is_error) ui->ext_mgr_prefs_notice[0] = '\0';
                    ui->ext_mgr_prefs_scroll_y = 0.0;
                    mzt_smooth_cancel(&ui->ext_mgr_prefs_smooth);
                    focus_auth_sheet_input(ui, -1, win);
                }
                return true;
            case MZT_MGR_HIT_PREF_BACK:
                (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, false);
                ui->ext_mgr_prefs_open = false;
                ui->ext_mgr_prefs_choice_open = -1;
                focus_auth_sheet_input(ui, -1, win);
                return true;
            case MZT_MGR_HIT_PREF_RESET:
                ext_mgr_prefs_submit_reset(ui, ipc, st, win);
                return true;
            case MZT_MGR_HIT_PREF_BOOL:
                if (st != NULL && st->ext_settings.loaded && !ext_mgr_prefs_busy(ui, st) &&
                    mh->aux_index >= 0 && mh->aux_index < st->ext_settings.field_count &&
                    mh->aux_index < ui->ext_mgr_prefs_field_count &&
                    st->ext_settings.fields[mh->aux_index].type == MZT_EXT_SETTING_BOOL) {
                    int blur_idx = -1;
                    bool blur_invalid = false;
                    ext_mgr_prefs_prepare_active_commit(ui, st, &blur_idx, &blur_invalid);
                    focus_auth_sheet_input(ui, -1, win);
                    ui->ext_mgr_prefs_draft[mh->aux_index].b = !ui->ext_mgr_prefs_draft[mh->aux_index].b;
                    uint32_t new_mask = UINT32_C(1) << (unsigned)mh->aux_index;
                    uint32_t text_mask = 0U;
                    if (blur_idx >= 0) {
                        uint32_t bbit = UINT32_C(1) << (unsigned)blur_idx;
                        new_mask |= bbit;
                        text_mask |= bbit;
                    }
                    (void)ext_mgr_prefs_send_fields(ui, ipc, st, new_mask, text_mask);
                    (void)blur_invalid;
                }
                return true;
            case MZT_MGR_HIT_PREF_CHOICE:
                if (st != NULL && st->ext_settings.loaded && !ext_mgr_prefs_busy(ui, st) &&
                    mh->aux_index >= 0 && mh->aux_index < st->ext_settings.field_count &&
                    st->ext_settings.fields[mh->aux_index].type == MZT_EXT_SETTING_CHOICE) {
                    (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, false);
                    focus_auth_sheet_input(ui, -1, win);
                    ui->ext_mgr_prefs_choice_open = (ui->ext_mgr_prefs_choice_open == mh->aux_index)
                        ? -1 : mh->aux_index;
                    ui->ext_mgr_prefs_choice_scroll_y = 0.0;
                    ui->ext_mgr_manage_open = false;
                    ui->ext_mgr_storage_open = false;
                }
                return true;
            case MZT_MGR_HIT_PREF_INT_DEC:
                ext_mgr_prefs_step_int(ui, ipc, st, mh->aux_index, -1, win);
                return true;
            case MZT_MGR_HIT_PREF_INT_INC:
                ext_mgr_prefs_step_int(ui, ipc, st, mh->aux_index, 1, win);
                return true;
            case MZT_MGR_HIT_PREF_TEXT: {
                if (st != NULL && st->ext_settings.loaded && !ext_mgr_prefs_busy(ui, st) &&
                    mh->aux_index >= 0 && mh->aux_index < st->ext_settings.field_count &&
                    mh->aux_index < ui->ext_mgr_prefs_field_count) {
                    bool was_same = (ui->ext_mgr_prefs_focus_field == mh->aux_index && ui->ext_prefs_input.focused);
                    if (!was_same) {
                        (void)mzt_ext_mgr_prefs_focus_field(ui, ipc, win, mh->aux_index);
                    }
                    gishur_box tb = was_same ? ui->last_ext_prefs_text_box : (gishur_box){0};
                    if (tb.width <= 1.0f) {
                        tb = (gishur_box){mh->rect.x + 6.0f, mh->rect.y, mh->rect.width - 12.0f,
                                          mh->rect.height, gishur_attach_idx_invalid(), 0U};
                    }
                    bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                    mzt_text_geom_ctx gctx;
                    p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                    (void)p6_text_input_mouse_down(&ui->ext_prefs_input, mx - tb.x, tb.width, shift,
                                                   (uint64_t)mzt_now_ms(), &geom);
                }
                return true;
            }
            case MZT_MGR_HIT_PREF_CHOICE_ITEM:
            case MZT_MGR_HIT_MANAGE_ITEM:
            case MZT_MGR_HIT_STORAGE_ITEM:
            case MZT_MGR_HIT_NONE:
            default:
                break;
            }
        }

        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_PW_FIELD, &b) && mzt_point_in_box(mx, my, &b)) {
            focus_auth_sheet_input(ui, 0, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_REVEAL_ROW, &b) &&
            p6_toggle_handle_pointer(&ui->auth_reveal_toggle, mzt_box_to_p6_rect(&b), mx, my, true)) {
            p6_password_set_focused(&ui->auth_password, false);
            p6_text_input_set_focused(&ui->ext_install_input, false, 0ULL);
            p6_text_input_set_focused(&ui->ext_signin_text_input, false, 0ULL);
            p6_text_input_set_focused(&ui->ext_prefs_input, false, 0ULL);
            ui->ext_mgr_prefs_focus_field = -1;
            p6_password_set_reveal(&ui->auth_password, ui->auth_reveal_toggle.checked);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_BTN_CANCEL, &b) && mzt_point_in_box(mx, my, &b)) {
            mzt_scrub_auth_sheet_secret(ui, true);
            mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
            return true;
        }
        if (mzt_find_box(&ui->last_sheet_gframe, ID_SH_BTN_SUBMIT, &b) && mzt_point_in_box(mx, my, &b)) {
            if (ui->auth_password.byte_len == 0U) {
                snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Enter a secret or passphrase before submitting.");
                ui->auth_notice_is_error = true;
            } else if (ipc != NULL && st != NULL && st->ext_signin.active &&
                       st->ext_signin.can_answer && st->ext_signin.prompt_secret) {
                char sec_tmp[sizeof(ui->auth_token_buf) + 1U];
                size_t slen = ui->auth_password.byte_len;
                if (slen > sizeof(ui->auth_token_buf)) slen = sizeof(ui->auth_token_buf);
                memcpy(sec_tmp, ui->auth_token_buf, slen);
                sec_tmp[slen] = '\0';
                (void)mzt_ipc_ext_signin_answer(ipc, st->ext_signin.extension_id, st->ext_signin.owner,
                                                st->ext_signin.ticket, sec_tmp, true);
                ext_secure_zero_local(sec_tmp, sizeof(sec_tmp));
                ui->auth_submitted = true;
                mzt_scrub_auth_sheet_secret(ui, false);
                snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Sign-in secret submitted and scrubbed from UI memory.");
                ui->auth_notice_is_error = false;
            } else {
                ui->auth_submitted = true;
                mzt_scrub_auth_sheet_secret(ui, false);
                snprintf(ui->auth_notice, sizeof(ui->auth_notice), "Service token accepted and scrubbed from UI memory.");
                ui->auth_notice_is_error = false;
            }
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (ui->ext_mgr_prefs_focus_field >= 0) {
            (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, false);
            focus_auth_sheet_input(ui, -1, win);
        }
        return true;
    }
    return false;
}

static bool ctx_open_submenu_keyboard(mzt_ui *ui, int parent_idx) {
    if (ui == NULL || parent_idx < 0 || parent_idx >= ui->ctx_menu.count) return false;
    const mzt_ctx_item *pit = &ui->ctx_menu.items[parent_idx];
    if (!pit->has_submenu || pit->disabled) return false;
    int sidx = pit->submenu_idx;
    if (sidx < 0 || sidx >= ui->ctx_menu.submenu_count) return false;
    mzt_ctx_submenu *sub = &ui->ctx_menu.submenus[sidx];
    int first = -1;
    for (int i = 0; i < sub->count; ++i) {
        const mzt_ctx_item *sit = &sub->items[i];
        if (!sit->is_sep && !sit->is_header && !sit->disabled) {
            first = i;
            break;
        }
    }
    if (ui->ctx_menu.open_submenu_parent != parent_idx) {
        mzt_ctx_sub_close(ui);
        ui->ctx_menu.open_submenu_parent = parent_idx;
    }
    ui->ctx_menu.hover_idx = parent_idx;
    ui->ctx_menu.focus_in_submenu = (first >= 0);
    ui->context_keyboard = true;
    sub->hover_idx = first;
    mzt_popup_scroll *sscroll = &ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT_SUB];
    mzt_smooth_cancel(&sscroll->smooth);
    sscroll->y = 0.0;
    return true;
}

static void navigate_context(mzt_ui *ui, ush_key_event event, mzt_ipc *ipc, SDL_Window *win) {
    mzt_ctx_menu *ctx = &ui->ctx_menu;
    mzt_ctx_sync_track_flags(ui, mzt_ipc_get_state(ipc));

    if (ctx->focus_in_submenu) {
        int sub_idx = -1;
        mzt_ctx_submenu *sub = mzt_ctx_active_submenu(ui, &sub_idx);
        if (sub == NULL || sub->count <= 0) {
            ctx->focus_in_submenu = false;
        } else {
            bool sdisabled[MZT_CTX_SUB_MAX_ITEMS];
            for (int i = 0; i < sub->count; ++i) {
                const mzt_ctx_item *sit = &sub->items[i];
                sdisabled[i] = sit->is_sep || sit->is_header || sit->disabled;
            }
            size_t srow = (size_t)sub->hover_idx;
            bool sactivate = false;
            if (!ush_menu_nav_key(event, sdisabled, (size_t)sub->count, &srow, &sactivate)) return;
            if (sactivate) {
                (void)mzt_ui_invoke_ctx_sub_action(ui, sub_idx, (int)srow, ipc, win);
                return;
            }
            if (srow >= (size_t)sub->count || sdisabled[srow]) {
                sub->hover_idx = -1;
                return;
            }
            ui->context_keyboard = true;
            sub->hover_idx = (int)srow;
            mzt_popup_scroll *sscroll = &ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT_SUB];
            mzt_smooth_cancel(&sscroll->smooth);
            double top = 0.0;
            for (size_t i = 0; i < srow; ++i)
                top += sub->items[i].is_sep ? 9.0 : sub->items[i].is_header ? 20.0 : 24.0;
            if (sub->rect.visible) {
                sscroll->y = fmin(sscroll->max, mzt_menu_reveal(sscroll->y, top, 24.0, sub->rect.h));
            }
            return;
        }
    }

    if (event.key == USH_KEY_RIGHT && ctx->hover_idx >= 0 && ctx->hover_idx < ctx->count) {
        if (ctx_open_submenu_keyboard(ui, ctx->hover_idx)) return;
    }

    bool disabled[MZT_CTX_MAX_ITEMS];
    for (int i = 0; i < ctx->count; ++i) {
        const mzt_ctx_item *it = &ctx->items[i];
        disabled[i] = it->is_sep || it->is_header || it->disabled;
    }
    size_t row = (size_t)ctx->hover_idx;
    bool activate = false;
    if (!ush_menu_nav_key(event, disabled, (size_t)ctx->count, &row, &activate)) return;
    if (activate) {
        if (row < (size_t)ctx->count && ctx->items[row].has_submenu && !ctx->items[row].disabled) {
            (void)ctx_open_submenu_keyboard(ui, (int)row);
            return;
        }
        (void)mzt_ui_invoke_ctx_action(ui, (int)row, ipc, win);
        return;
    }
    if (row >= (size_t)ctx->count || disabled[row]) {
        ctx->hover_idx = -1;
        return;
    }
    ui->context_keyboard = true;
    if (ctx->open_submenu_parent >= 0 && ctx->open_submenu_parent != (int)row) {
        mzt_ctx_sub_close(ui);
    }
    ctx->hover_idx = (int)row;
    mzt_popup_scroll *scroll = &ui->popup_scroll[MZT_POPUP_SCROLL_CONTEXT];
    mzt_smooth_cancel(&scroll->smooth);
    double top = 0.0;
    for (size_t i = 0; i < row; ++i)
        top += ctx->items[i].is_sep ? 9.0 : ctx->items[i].is_header ? 20.0 : 24.0;
    scroll->y = fmin(scroll->max, mzt_menu_reveal(scroll->y, top, 24.0, ctx->rect.h));
}

static bool open_context(mzt_ui *ui, float x, float y, mzt_ipc *ipc, SDL_Window *win) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (!mzt_ui_open_context_menu_at(ui, x, y, st)) return false;
    for (int i = 0; i < ui->ctx_menu.count; ++i) {
        if (is_track_flag_item(&ui->ctx_menu.items[i])) {
            (void)mzt_ipc_track_flags_get(ipc, ui->ctx_menu.target_path);
            mzt_ctx_sync_track_flags(ui, st);
            break;
        }
    }
    if (ui->ctx_menu.rs_queue) mzt_sync_text_input_mode(ui, win);
    return true;
}

static uint64_t keyboard_context_node(const mzt_ui *ui) {
    if (ui->player_focus) return ui->player_focus;
    if (ui->view == MZT_VIEW_PLAYLISTS && !ui->playlist_items_focused) {
        for (int i = 0; i < ui->vis_pl_sb_count; ++i)
            if (ui->vis_pl_sb_indices[i] == ui->pl_sb_focus_row) return ID_PL_SB_ROW_BASE + (uint64_t)i;
        return 0;
    }
    if (ui->view == MZT_VIEW_LIBRARY) {
        if (ui->lib_focus_panel == MZT_LP_QUEUE) {
            int focus = rs_queue_focus_row(ui);
            if (focus < 0) return 0;
            for (int i = 0; i < ui->vis_rs_row_count; ++i)
                if (ui->vis_rs_rows[i].global_index == focus) return ID_RS_QUEUE_ROW_BASE + (uint64_t)i;
            return 0;
        }
        if (ui->lib_focus_panel == MZT_LP_ARTISTS) {
            for (int i = 0; i < ui->vis_facet_count; ++i) {
                int k = ui->vis_facet_indices[i];
                if (k >= 0 && k < ui->catalog.facet_count &&
                    strcmp(ui->catalog.facets[k].label, ui->selected_facet) == 0) return ID_AS_ROW_BASE + (uint64_t)i;
            }
            return 0;
        }
        if (ui->lib_focus_panel == MZT_LP_ALBUMS) {
            for (int i = 0; i < ui->vis_album_count; ++i)
                if (ui->vis_album_indices[i] == ui->album_cursor_idx) return ID_ALBUM_TILE_BASE + (uint64_t)i;
            return 0;
        }
    }
    if (ui->view == MZT_VIEW_EXTENSIONS || ui->view == MZT_VIEW_HISTORY) return 0;
    if (ui->focused_row < 0) return 0;
    for (int i = 0; i < ui->vis_row_count; ++i)
        if (ui->vis_rows[i].global_index == ui->focused_row) return ID_ROW_BASE + (uint64_t)i * 16U;
    return 0;
}

static bool open_keyboard_context(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    uint64_t id = keyboard_context_node(ui);
    gishur_box box;
    if (id == 0 && ui->view == MZT_VIEW_FILES && !ui->files_restore_pending &&
        ui->focused_row >= 0 && ui->focused_row < ui->files_entry_count) {
        const char *path = ui->files_entries[ui->focused_row].full_path;
        for (int i = 0; i < ui->files_x.hit_count; ++i) {
            const mzt_files_hit *hit = &ui->files_x.hits[i];
            if ((hit->kind != MZT_FILES_HIT_TILE && hit->kind != MZT_FILES_HIT_COLUMN_ROW) ||
                hit->path == NULL || strcmp(hit->path, path) != 0) continue;
            const float x = hit->x + hit->w * 0.5f, y = hit->y + hit->h * 0.5f;
            if (mzt_files_hit_at(ui, x, y) == hit) return open_context(ui, x, y, ipc, win);
        }
        /* The focused row is scrolled out of view. */
        const bool places = ui->layout.files_layout == MZT_FILES_LAYOUT_PLACES;
        if (mzt_ui_find_node_box(ui, places ? ID_LIST_VIEWPORT : ID_FILES_CANVAS, &box)) {
            open_files_row_menu(ui, box.x + box.width * 0.5f, box.y + box.height * 0.5f, ui->focused_row,
                                mzt_ipc_get_state(ipc));
            return true;
        }
    }
    if (id == 0 && ui->view == MZT_VIEW_EXTENSIONS) {
        int row = mzt_ext_sel_focus(ui);
        for (int i = 0; i < ui->ext_hit_count; ++i) {
            const mzt_ext_hit *hit = &ui->ext_hits[i];
            if (hit->index != row || (hit->kind != MZT_EXT_HIT_CARD && hit->kind != MZT_EXT_HIT_LIST_ROW)) continue;
            box = hit->rect;
            float x = box.x + box.width * 0.5f, y = box.y + box.height * 0.5f;
            const mzt_ext_hit *actual = mzt_ext_hit_at(ui, x, y);
            if (actual && actual->index == row && (actual == hit || actual->kind == MZT_EXT_HIT_CARD_PLAY ||
                actual->kind == MZT_EXT_HIT_LIST_RATING)) return open_context(ui, x, y, ipc, win);
        }
        if (row < 0) {
            const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
            for (int i = 0; i < ui->ext_hit_count; ++i) {
                const mzt_ext_hit *hit = &ui->ext_hits[i];
                if (hit->kind != MZT_EXT_HIT_DETAIL_OVERFLOW) continue;
                open_ext_detail_overflow_menu(ui, hit->rect.x, hit->rect.y + hit->rect.height, st);
                return true;
            }
            if (mzt_ui_find_node_box(ui, ID_EXT_MORE_BTN, &box)) {
                open_ext_hub_overflow_menu(ui, ipc, box.x + box.width, box.y + box.height + 6.0f, st);
                ui->ctx_menu.align_right = true;
                return true;
            }
            if (mzt_ui_find_node_box(ui, ID_EXT_ACCT_BTN, &box) &&
                mzt_ext_acct_button_mode(ui, st, mzt_pick_browsable_ext(st)) == MZT_EXT_ACCT_BTN_AVATAR) {
                open_ext_hub_overflow_menu(ui, ipc, box.x + box.width, box.y + box.height + 6.0f, st);
                ui->ctx_menu.align_right = true;
                return true;
            }
        }
        return false;
    }
    if (id == 0 && ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 0) {
        size_t focus = 0U;
        if (ush_selection_focus(ui->history_view.selection, &focus)) {
            for (int i = 0; i < ui->hist_hit_count; ++i) {
                const mzt_hist_hit *hh = &ui->hist_hits[i];
                if (hh->kind == MZT_HHIT_ROW && hh->index == (int)focus) {
                    return open_context(ui, hh->rect.x + hh->rect.width * 0.5f,
                                        hh->rect.y + hh->rect.height * 0.5f, ipc, win);
                }
            }
        }
        return false;
    }
    if (!mzt_ui_find_node_box(ui, id, &box)) return false;
    if (id == ID_PB_FAV_BTN) {
        ui->heart_menu_open = menu_target(ui, MZT_OVERLAY_HEART, 0, NULL, mzt_ipc_get_state(ipc), false);
        return true;
    }
    float x = box.x + box.width * 0.5f, y = box.y + box.height * 0.5f;
    uint64_t hit;
    if (!mzt_ui_hit_test_node(ui, x, y, &hit, NULL)) return false;
    if (hit != id && !(id >= ID_ROW_BASE && id < ID_ROW_BASE + 16ULL * (uint64_t)ui->vis_row_count &&
                       hit >= id && hit < id + 16U)) return false;
    return open_context(ui, x, y, ipc, win);
}

/* Capture the command behind a dynamic row. A refresh can replace a destination
 * between the navigation key, the next paint and the activation key. */
static bool menu_target(mzt_ui *ui, uint64_t owner, int row, const mzt_menu_def *md,
                        const mzt_ipc_state *st, bool activating) {
    const char *source = "", *target = "";
    bool invoke = false, needs_input = false;
    if (owner == MZT_OVERLAY_MENU && md && row >= md->count) {
        const mzt_top_extension_item *item = &ui->top_extension_items[row - md->count];
        source = item->extension_id;
        target = item->target;
        invoke = item->invoke;
        needs_input = item->needs_input;
    } else if (owner == MZT_OVERLAY_EXTENSIONS) {
        const mzt_ext_drop_item *it = &ui->ext_drop_items[row];
        source = it->extension_id;
        target = it->destination_id;
        invoke = it->is_manage;
    } else if (owner == MZT_OVERLAY_EXT_DEST) {
        const mzt_ext_info *ext = mzt_pick_browsable_ext(st);
        source = ext ? ext->id : "";
        target = overflow_destination(ui, ext, row);
    } else if (owner == MZT_OVERLAY_FILES_ROOT) {
        target = root_path(st, row);
    } else if (owner == MZT_OVERLAY_HEART && st) {
        source = st->current_occurrence_id;
        target = st->current_path;
    }
    if (!target) return false;
    if (activating) {
        return ui->menu_cursor.invoke == invoke && ui->menu_cursor.needs_input == needs_input &&
            !strcmp(ui->menu_cursor.source, source) && !strcmp(ui->menu_cursor.target, target);
    }
    cat_copy(ui->menu_cursor.source, sizeof(ui->menu_cursor.source), source);
    cat_copy(ui->menu_cursor.target, sizeof(ui->menu_cursor.target), target);
    ui->menu_cursor.invoke = invoke;
    ui->menu_cursor.needs_input = needs_input;
    return true;
}

static void open_menu_column(mzt_ui *ui, int index, const mzt_ipc_state *st) {
    ui->open_menu_idx = index;
    if (ui->compact_menu_open) ui->compact_picker_hover = index;
    ui->menu_cursor.owner = 0;
    ui->popup_menu_rect.visible = false;
    mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MENU);
    if (index == 7) mzt_build_top_extension_items(ui, st);
}

static void navigate_menu(mzt_ui *ui, uint64_t owner, ush_key_event event, mzt_ipc *ipc, SDL_Window *win) {
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (event.key == USH_KEY_ESCAPE ||
        (event.key == USH_KEY_LEFT && (owner == MZT_OVERLAY_CONTEXT || ui->compact_menu_open))) {
        if (owner == MZT_OVERLAY_CONTEXT) {
            if (ui->ctx_menu.open_submenu_parent >= 0) {
                int parent_idx = ui->ctx_menu.open_submenu_parent;
                mzt_ctx_sub_close(ui);
                ui->ctx_menu.hover_idx = parent_idx;
                ui->context_keyboard = true;
            } else if (event.key == USH_KEY_ESCAPE || ui->open_menu_idx >= 0) {
                mzt_ctx_menu_close(ui);
            }
        } else if (owner == MZT_OVERLAY_MENU && ui->compact_menu_open) {
            ui->compact_picker_hover = ui->open_menu_idx;
            ui->open_menu_idx = -1;
            ui->popup_menu_rect.visible = false;
            mzt_popup_scroll_reset(ui, MZT_POPUP_SCROLL_MENU);
            ui->menu_cursor.owner = MZT_OVERLAY_COMPACT_MENU;
        } else {
            mzt_close_all_popups(ui);
        }
        return;
    }
    if (owner == MZT_OVERLAY_CONTEXT) {
        navigate_context(ui, event, ipc, win);
        return;
    }
    if (owner == MZT_OVERLAY_COMPACT_MENU) {
        if (event.key == USH_KEY_RIGHT) event.key = USH_KEY_ENTER;
        size_t pick = (size_t)ui->compact_picker_hover;
        bool activate = false;
        if (!ush_menu_nav_key(event, NULL, 10, &pick, &activate) || pick >= 10) return;
        mzt_smooth_cancel(&ui->popup_scroll[MZT_POPUP_SCROLL_COMPACT_MENU].smooth);
        ui->compact_picker_hover = (int)pick;
        ui->menu_cursor.owner = MZT_OVERLAY_COMPACT_MENU;
        if (!activate) return;
        open_menu_column(ui, (int)pick, st);
        owner = MZT_OVERLAY_MENU;
        event.key = USH_KEY_HOME;
    }
    const mzt_menu_def *md = NULL;
    int count = 0;
    if (owner == MZT_OVERLAY_MENU) {
        md = mzt_visible_menu_def(ui->open_menu_idx, st);
        if (!md) return;
        int current = ui->menu_cursor.owner == owner ? ui->menu_cursor.row : -1;
        if (event.key == USH_KEY_RIGHT && current >= 0 && current < md->count && md->entries[current].has_submenu) {
            event.key = USH_KEY_ENTER;
        } else if (event.key == USH_KEY_RIGHT || event.key == USH_KEY_LEFT) {
            if (ui->compact_menu_open) return;
            open_menu_column(ui, (ui->open_menu_idx + (event.key == USH_KEY_RIGHT ? 1 : 9)) % 10, st);
            md = mzt_visible_menu_def(ui->open_menu_idx, st);
            event.key = USH_KEY_HOME;
        }
        count = md->count + (ui->open_menu_idx == 7 ? (int)ui->top_extension_count : 0);
    } else if (owner == MZT_OVERLAY_EXTENSIONS) count = ui->ext_drop_count;
    else if (owner == MZT_OVERLAY_EXT_DEST) count = ui->ext_dest_overflow_count;
    else if (owner == MZT_OVERLAY_FILES_ROOT) count = root_count(st);
    else if (owner == MZT_OVERLAY_HEART) count = 3;
    if (count <= 0) return;

    bool local[MZT_CTX_MAX_ITEMS] = {0};
    bool *disabled = count <= MZT_CTX_MAX_ITEMS ? local : calloc((size_t)count, sizeof(bool));
    if (!disabled) return;
    if (md) {
        for (int i = 0; i < md->count; ++i) {
            disabled[i] = md->entries[i].is_sep || !mzt_menu_action_enabled(ui, st, md->entries[i].action_id);
        }
    } else if (owner == MZT_OVERLAY_EXTENSIONS) {
        for (int i = 0; i < count; ++i) disabled[i] = ui->ext_drop_items[i].is_sep || ui->ext_drop_items[i].is_header;
    }
    size_t pick = ui->menu_cursor.owner == owner ? (size_t)ui->menu_cursor.row : SIZE_MAX;
    bool activate = false;
    bool handled = ush_menu_nav_key(event, disabled, (size_t)count, &pick, &activate);
    if (disabled != local) free(disabled);
    if (!handled || pick >= (size_t)count) return;
    int row = (int)pick;
    if ((event.key == USH_KEY_ENTER || event.key == USH_KEY_SPACE) && !activate) return;
    if (!menu_target(ui, owner, row, md, st, activate)) {
        mzt_close_all_popups(ui);
        mzt_ui_set_notice(ui, "Menu item changed. Open the menu again.");
        return;
    }
    if (activate) {
        if (md && row < md->count) {
            (void)mzt_ui_execute_menu_action(ui, md->entries[row].action_id, ipc, win);
            if (ui->ctx_menu.open) navigate_context(ui, (ush_key_event){.key=USH_KEY_HOME}, ipc, win);
        } else if (md) choose_top_extension(ui, ipc, win, pick - (size_t)md->count);
        else if (owner == MZT_OVERLAY_EXTENSIONS) choose_extension(ui, ipc, win, row);
        else if (owner == MZT_OVERLAY_EXT_DEST) choose_overflow(ui, ipc, row);
        else if (owner == MZT_OVERLAY_FILES_ROOT) choose_root(ui, st, row);
        else if (owner == MZT_OVERLAY_HEART) choose_preference(ui, ipc, row);
        return;
    }
    ui->menu_cursor.owner = owner;
    ui->menu_cursor.row = row;
    double top = 0.0;
    if (md) {
        mzt_smooth_cancel(&ui->popup_scroll[MZT_POPUP_SCROLL_MENU].smooth);
        for (int i = 0; i < row; ++i) top += i < md->count && md->entries[i].is_sep ? 9.0 : 24.0;
    } else if (owner == MZT_OVERLAY_EXTENSIONS) {
        mzt_smooth_cancel(&ui->popup_scroll[MZT_POPUP_SCROLL_EXTENSIONS].smooth);
        for (int i = 0; i < row; ++i) {
            const mzt_ext_drop_item *it = &ui->ext_drop_items[i];
            top += it->is_sep ? 9.0 : it->is_header ? 20.0 : 26.0;
        }
    } else if (owner == MZT_OVERLAY_EXT_DEST) {
        mzt_smooth_cancel(&ui->popup_scroll[MZT_POPUP_SCROLL_EXT_DEST].smooth);
        top = 26.0 * row;
    } else if (owner == MZT_OVERLAY_FILES_ROOT) {
        mzt_smooth_cancel(&ui->files_root_smooth);
        top = 24.0 * row;
    }
    ui->menu_cursor.top = top;
}

static void open_keyboard_menu(mzt_ui *ui, mzt_ipc *ipc, SDL_Window *win) {
    mzt_kb_cancel_chord(&ui->kb);
    if (ui->menu_compact_menu || !ui->layout.show_menu_bar) {
        ui->compact_menu_open = true;
        navigate_menu(ui, MZT_OVERLAY_COMPACT_MENU, (ush_key_event){.key=USH_KEY_HOME}, ipc, win);
    } else {
        open_menu_column(ui, 0, mzt_ipc_get_state(ipc));
        navigate_menu(ui, MZT_OVERLAY_MENU, (ush_key_event){.key=USH_KEY_HOME}, ipc, win);
    }
}

static bool search_str_contains_ci(const char *hay, const char *needle) {
    if (needle == NULL || needle[0] == '\0') return true;
    if (hay == NULL || hay[0] == '\0') return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; ++p) {
        size_t i = 0U;
        while (i < nlen && p[i] != '\0') {
            unsigned char a = (unsigned char)p[i];
            unsigned char b = (unsigned char)needle[i];
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + 32U);
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + 32U);
            if (a != b) break;
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static int search_result_count(const mzt_ui *ui, const mzt_ipc_state *st) {
    if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->protocol_version >= 2) {
        return (int)st->search_hit_count;
    }
    if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->search_count > 0U) {
        return (int)st->search_count;
    }
    const char *sq = p6_text_input_text(&ui->search_input);
    int cnt = 0;
    for (int i = 0; i < ui->catalog.track_count; ++i) {
        const mzt_cat_track *tr = &ui->catalog.tracks[i];
        if (search_str_contains_ci(tr->title, sq) ||
            search_str_contains_ci(tr->artist, sq) ||
            search_str_contains_ci(tr->album, sq) ||
            search_str_contains_ci(tr->path, sq)) {
            cnt++;
        }
    }
    return cnt;
}

static const char *search_result_path_at(const mzt_ui *ui, const mzt_ipc_state *st, int idx) {
    if (idx < 0) return NULL;
    if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->protocol_version >= 2) {
        return ((size_t)idx < st->search_hit_count) ? st->search_hits[idx].track.path : NULL;
    }
    if (st != NULL && st->conn == MZT_CONN_CONNECTED && st->search_count > 0U) {
        return ((size_t)idx < st->search_count) ? st->search_items[idx].path : NULL;
    }
    for (int s = 0; s < ui->vis_row_count; ++s) {
        if (ui->vis_rows[s].global_index == idx && ui->vis_rows[s].path[0] != '\0') {
            return ui->vis_rows[s].path;
        }
    }
    const char *sq = p6_text_input_text(&ui->search_input);
    int cnt = 0;
    for (int i = 0; i < ui->catalog.track_count; ++i) {
        const mzt_cat_track *tr = &ui->catalog.tracks[i];
        if (search_str_contains_ci(tr->title, sq) ||
            search_str_contains_ci(tr->artist, sq) ||
            search_str_contains_ci(tr->album, sq) ||
            search_str_contains_ci(tr->path, sq)) {
            if (cnt == idx) return tr->path;
            cnt++;
        }
    }
    return NULL;
}

static void queue_search_selection(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, bool play) {
    if (!st || ui->search_input.preedit_len || ui->live_search_dirty || st->search_pending) return;
    const char *query = p6_text_input_text(&ui->search_input);
    if (st->conn != MZT_CONN_DEMO &&
        (st->conn != MZT_CONN_CONNECTED || !query[0] || strcmp(query, st->search_query) ||
         st->search_fuzzy != ui->live_search_fuzzy || st->read_failures[MZT_READ_SCOPE_SEARCH].failed_request)) return;

    int total = search_result_count(ui, st);
    if (total <= 0) return;
    int focus = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    if (ui->selected_row < 0 && !ui->selected_row_count) {
        /* The first result is the default, but only while the user can see it. */
        if (ui->search_scroll_y * 2.0 >= mzt_ui_current_search_card_height(ui)) return;
        focus = 0;
    }
    size_t count = ui->selected_row_count > 0 ? (size_t)ui->selected_row_count : 1U;
    const char **paths = calloc(count, sizeof(*paths));
    if (!paths) return;
    /* Rendered slots can still describe the previous query until the next frame. */
    for (size_t i = 0; i < count; ++i) {
        int row = ui->selected_row_count > 0 ? ui->selected_rows[i] : focus;
        paths[i] = search_result_path_at(ui, st, row);
        if (!paths[i] || !paths[i][0]) {
            mzt_ui_set_notice(ui, "Select available search results");
            free(paths);
            return;
        }
    }
    if (!mzt_ipc_queue_search_paths(ipc, paths, count, play))
        mzt_ui_set_notice(ui, "Wait for the queue to update");
    free(paths);
}

static void search_ensure_row_visible(mzt_ui *ui, int row) {
    if (ui == NULL || row < 0) return;
    int rh = mzt_ui_current_search_card_height(ui);
    double vp_h = fmax(1.0, ui->last_list_viewport_h);
    double top = (double)row * (double)rh;
    double bot = top + (double)rh;
    if (top < ui->search_scroll_y) {
        ui->search_scroll_y = top;
    } else if (bot > ui->search_scroll_y + vp_h) {
        ui->search_scroll_y = bot - vp_h;
    }
    if (ui->search_scroll_y < 0.0) ui->search_scroll_y = 0.0;
    if (ui->search_scroll_y > ui->last_list_max_scroll) ui->search_scroll_y = ui->last_list_max_scroll;
    mzt_smooth_cancel(&ui->list_smooth);
}

static int first_visible_row(const mzt_ui *ui) {
    if (ui->view == MZT_VIEW_FILES && ui->layout.files_layout != MZT_FILES_LAYOUT_PLACES) {
        for (int i = 0; i < ui->files_x.hit_count; ++i) {
            const mzt_files_hit *hit = &ui->files_x.hits[i];
            if (hit->kind == MZT_FILES_HIT_TILE ||
                (hit->kind == MZT_FILES_HIT_COLUMN_ROW && !strcmp(hit->dir, ui->files_current_path))) {
                return hit->index;
            }
        }
        return -1;
    }
    return ui->vis_row_count ? ui->vis_rows[0].global_index : -1;
}

/* A song highlighted with the arrow keys is already selected, so the first
 * mark keeps it. Later marks toggle. */
static void search_mark(mzt_ui *ui, int row) {
    if (ui->selected_row_count == 1 && mzt_sel_contains(ui, row)) return;
    mzt_sel_toggle(ui, row);
}

static bool handle_search_view_nav_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod,
                                       mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ui->view != MZT_VIEW_SEARCH) return false;
    const mzt_ipc_state *st = ipc != NULL ? mzt_ipc_get_state(ipc) : NULL;
    bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
    bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    bool alt = (mod & SDL_KMOD_ALT) != 0;
    int total = search_result_count(ui, st);
    int rh = mzt_ui_current_search_card_height(ui);
    int page = (int)(ui->last_list_viewport_h / (float)rh);
    if (page < 1) page = 1;

    const char *sq = p6_text_input_text(&ui->search_input);
    if (ctrl && !alt && key == SDLK_A) {
        if (total > 0) mzt_sel_select_all(ui, total);
        return true;
    }
    if (ctrl && key == SDLK_F) {
        ui->live_search_fuzzy = !ui->live_search_fuzzy;
        ui->live_search_dirty = false;
        (void)mzt_str_assign(&ui->live_search_sent, sq);
        ui->live_search_fuzzy_sent = ui->live_search_fuzzy;
        ui->live_search_req_off = 0;
        mzt_sel_clear(ui);
        ui->search_scroll_y = 0.0;
        if (ipc != NULL) {
            mzt_ipc_search_v2(ipc, sq, ui->live_search_fuzzy, 0, 200);
        }
        mzt_ui_set_notice(ui, ui->live_search_fuzzy ? "Search mode: Fuzzy" : "Search mode: Exact");
        return true;
    }
    if (ctrl && key == SDLK_S) {
        mzt_dialogs_open(ui, MZT_DLG_SEMANTIC_SEARCH, ipc, win);
        return true;
    }
    if (key == SDLK_F5) {
        if (ipc != NULL) (void)mzt_ipc_search_rebuild_index(ipc);
        ui->live_search_dirty = true;
        ui->live_search_dirty_ms = 0.0;
        mzt_ui_set_notice(ui, "Refreshing search index...");
        return true;
    }
    const bool selected = ui->selected_row >= 0;
    const int start = selected ? (ui->focused_row >= 0 ? ui->focused_row : ui->selected_row) : first_visible_row(ui);
    if (key == SDLK_TAB && !ctrl && !alt) {
        if (start >= 0 && start < total) {
            search_mark(ui, start);
            int next = (start + 1 < total) ? (start + 1) : start;
            ui->focused_row = next;
            ui->selected_row = next;
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (ctrl && key == SDLK_SPACE) {
        if (start >= 0 && start < total) {
            search_mark(ui, start);
        }
        return true;
    }
    if (!ui->search_input.focused && !ctrl && !alt && key == SDLK_SLASH) {
        set_search_focus(ui, true, win);
        return true;
    }
    if (!ui->search_input.focused && !ctrl && !alt && !shift && key == SDLK_A) {
        if (ui->selected_row >= 0 && ui->selected_row < total) {
            const char *fb = search_result_path_at(ui, st, ui->selected_row);
            const char **paths = NULL;
            size_t n = collect_selected_paths(ui, st, fb, &paths);
            if (n > 0U) open_add_to_playlist_for_paths(ui, ipc, st, paths, n);
            free((void *)paths);
        }
        return true;
    }
    if (key == SDLK_ESCAPE || (ctrl && key == SDLK_G)) {
        if (sq[0] != '\0') {
            (void)p6_text_input_clear(&ui->search_input);
            ui->live_search_dirty = false;
            (void)mzt_str_assign(&ui->live_search_sent, "");
            ui->live_search_req_off = 0;
            mzt_sel_clear(ui);
            ui->search_scroll_y = 0.0;
            if (ipc != NULL) mzt_ipc_search_v2(ipc, "", ui->live_search_fuzzy, 0, 200);
            return true;
        }
        if (ui->search_input.focused) {
            set_search_focus(ui, false, win);
            return true;
        }
        return false;
    }
    const bool letters = !ui->search_input.focused && !ctrl && !alt;
    const bool down = key == SDLK_DOWN || (ctrl && key == SDLK_N) || (letters && key == SDLK_J);
    if (down || key == SDLK_UP || (ctrl && key == SDLK_P) || (letters && key == SDLK_K)) {
        if (start >= 0 && start < total) {
            int next = selected ? clamp_int(start + (down ? 1 : -1), 0, total - 1) : start;
            if (shift) {
                mzt_sel_set_range(ui, ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : start, next);
            } else {
                mzt_sel_set_single(ui, next);
            }
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (key == SDLK_PAGEDOWN) {
        if (total > 0) {
            int cur = ui->focused_row >= 0 ? ui->focused_row : (ui->selected_row < 0 ? 0 : ui->selected_row);
            int next = cur + page;
            if (next >= total) next = total - 1;
            if (shift) {
                int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : cur;
                mzt_sel_set_range(ui, anchor, next);
            } else {
                mzt_sel_set_single(ui, next);
            }
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (key == SDLK_PAGEUP) {
        if (total > 0) {
            int cur = ui->focused_row >= 0 ? ui->focused_row : (ui->selected_row < 0 ? 0 : ui->selected_row);
            int next = cur - page;
            if (next < 0) next = 0;
            if (shift) {
                int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : cur;
                mzt_sel_set_range(ui, anchor, next);
            } else {
                mzt_sel_set_single(ui, next);
            }
            search_ensure_row_visible(ui, next);
        }
        return true;
    }
    if (!ctrl && key == SDLK_HOME) {
        if (total > 0) {
            if (shift) {
                int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : 0;
                mzt_sel_set_range(ui, anchor, 0);
            } else {
                mzt_sel_set_single(ui, 0);
            }
            search_ensure_row_visible(ui, 0);
        }
        return true;
    }
    if (!ctrl && key == SDLK_END) {
        if (total > 0) {
            if (shift) {
                int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : (total - 1);
                mzt_sel_set_range(ui, anchor, total - 1);
            } else {
                mzt_sel_set_single(ui, total - 1);
            }
            search_ensure_row_visible(ui, total - 1);
        }
        return true;
    }
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        if (ui->live_search_dirty) {
            ui->live_search_dirty = false;
            (void)mzt_str_assign(&ui->live_search_sent, sq);
            ui->live_search_fuzzy_sent = ui->live_search_fuzzy;
            ui->live_search_req_off = 0;
            if (ipc != NULL) {
                mzt_ipc_search_v2(ipc, sq, ui->live_search_fuzzy, 0, 200);
            }
            return true;
        }
        queue_search_selection(ui, ipc, st, alt);
        return true;
    }
    return false;
}

static void ext_activate_item(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, int item_idx) {
    if (ui == NULL) return;
    if (st == NULL || item_idx < 0 || (size_t)item_idx >= st->ext_item_count) {
        return;
    }
    const mzt_ext_item *it = &st->ext_items[item_idx];
    if (mzt_ext_item_is_browsable(it)) {
        if (!ext_check_before_action(ui, ipc, st, item_idx)) mzt_ext_visit_detail(ui, ipc, st, it);
    } else if (it->playable || mzt_catalogue_saved_row(st, (size_t)item_idx)) {
        ext_trigger_quick_play(ui, ipc, st, item_idx);
    }
}

/* The first detail row follows the collapsing hero and the sticky table header. */
static double ext_header_height(const mzt_ui *ui) {
    return ui->ext_last_hero_full_h > 0.0f
        ? ui->ext_vis_order_y[0] - ui->ext_last_hero_full_h : 0.0;
}

static int ext_page_position(const mzt_ui *ui, int current, int direction) {
    const float *y = ui->ext_vis_order_y;
    const float *h = ui->ext_vis_order_h;
    int n = ui->ext_vis_order_count;
    if (current < 0) current = 0;
    double height = ui->ext_last_vp_h - ext_header_height(ui) -
                    fmax(0.0, ui->ext_last_hero_full_h - ui->ext_scroll_y);
    int first = current;
    while (first > 0 && y[first - 1] == y[current]) --first;
    int column = current - first;
    int target = first;
    /* A shelf or a row of cards occupies a single vertical position. Include
     * inter-section gaps in the distance and keep the column when possible. */
    for (;;) {
        int next = target + direction;
        if (direction > 0) {
            while (next < n && y[next] == y[target]) ++next;
            if (next == n) break;
        } else {
            if (next < 0) break;
            while (next > 0 && y[next - 1] == y[next]) --next;
        }
        double span = direction > 0 ? y[next] + h[next] - y[current] : y[current] + h[current] - y[next];
        if (target != first && span > height) break;
        target = next;
    }
    if (target == first) return direction > 0 ? n - 1 : 0;
    while (column-- > 0 && target + 1 < n && y[target + 1] == y[target]) ++target;
    return target;
}

static bool ext_move_in_shelf(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, int direction, bool shift) {
    if (!st || !st->ext_route_open) return false;
    int row = mzt_ext_sel_focus(ui);
    for (int i = 0; i < ui->ext_carousel_count; ++i) {
        int section = ui->ext_carousels[i].sec_idx;
        if ((size_t)section >= st->ext_section_count || section >= ui->ext_sec_scroll_cap) continue;
        const mzt_ext_section *sec = &st->ext_sections[section];
        int k = 0;
        while (k < sec->row_count && sec->row_indices[k] != row) ++k;
        if (k == sec->row_count) continue;
        int next = clamp_int(k + direction, 0, sec->row_count - 1);
        int target = sec->row_indices[next];
        if (shift) mzt_ext_sel_range_visual(ui, mzt_ext_sel_anchor(ui), target, st->ext_item_count, false);
        else mzt_ext_sel_set_single(ui, target, st->ext_item_count);
        ui->ext_sel_section = section;
        mzt_ext_carousel_scroll *scroll = &ui->ext_sec_scroll[section];
        if (scroll->max > 0) {
            double left = scroll->pitch * next, right = left + scroll->card_width;
            double x = fmin(left, fmax(scroll->x, right - scroll->viewport));
            mzt_ext_sec_set_scroll_x(ui, section, x, scroll->max);
        }
        mzt_ext_page_input(ui, ipc, section, direction, false);
        return true;
    }
    return false;
}

static void ext_ensure_vis_pos_visible(mzt_ui *ui, int vis_pos) {
    if (ui == NULL || vis_pos < 0 || vis_pos >= ui->ext_vis_order_count) return;
    double iy = (double)ui->ext_vis_order_y[vis_pos];
    double ih = (double)ui->ext_vis_order_h[vis_pos];
    double vp_h = fmax(1.0, ui->ext_last_vp_h);
    double top_pad = ext_header_height(ui);
    if (iy < ui->ext_scroll_y + top_pad) {
        ui->ext_scroll_y = iy - top_pad;
    } else if (iy + ih > ui->ext_scroll_y + vp_h) {
        ui->ext_scroll_y = iy + ih - vp_h;
    }
    if (ui->ext_scroll_y < 0.0) ui->ext_scroll_y = 0.0;
    if (ui->ext_scroll_y > ui->last_ext_max_scroll) ui->ext_scroll_y = ui->last_ext_max_scroll;
    mzt_smooth_cancel(&ui->ext_smooth);
    mzt_ext_cancel_carousel_scrolls(ui);
}

/* ==================== PanelSearchBar & Pin #5 Per-Scope Key Dispatch ==================== */

static bool handle_psb_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod,
                           const mzt_ipc_state *st, SDL_Window *win) {
    if (ui == NULL || !ui->psb_open || !ui->psb_input.focused) return false;
    bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
    bool alt = (mod & SDL_KMOD_ALT) != 0;
    bool shift = (mod & SDL_KMOD_SHIFT) != 0;

    if (ui->psb_input.preedit_len > 0U) {
        if (key == SDLK_ESCAPE) p6_text_input_clear_preedit(&ui->psb_input);
        mzt_kb_cancel_chord(&ui->kb);
        return true;
    }

    bool queue = ui->psb_target == MZT_PSB_QUEUE;
    bool library = ui->psb_target == MZT_PSB_LIB_ARTISTS || ui->psb_target == MZT_PSB_LIB_ALBUMS ||
                   ui->psb_target == MZT_PSB_LIB_TRACKS || ui->psb_target == MZT_PSB_LIB_QUEUE;
    bool files = ui->psb_target == MZT_PSB_FILES;
    if (queue || library || files) {
        /* SDL delivers the actual text separately, including AltGr input. */
        bool typing = (key >= SDLK_SPACE && key != SDLK_DELETE && key <= 0x10ffffU) &&
                      ((!ctrl && !alt) || (ctrl && alt) || (mod & SDL_KMOD_MODE));
        if (typing) {
            mzt_kb_cancel_chord(&ui->kb);
            return true;
        }
        mzt_kb_scope scope = queue ? MZT_KB_SCOPE_QUEUE
                                   : (files ? MZT_KB_SCOPE_EXPLORER : MZT_KB_SCOPE_LIBRARY);
        mzt_kb_match_result match = mzt_kb_match_search(&ui->kb, scope, key, mod, mzt_now_ms());
        if (match.consumed) {
            if (match.action_id == NULL) return true;
            if (strcmp(match.action_id, "escape") == 0) mzt_psb_close(ui, win);
            else mzt_psb_step_match(ui, st, strcmp(match.action_id, "search_next") == 0 ? 1 : -1);
            return true;
        }
        if (files) {
            if (ctrl && !alt && key == SDLK_G) {
                mzt_psb_close(ui, win);
                return true;
            }
            if (ctrl && !alt && (key == SDLK_N || key == SDLK_P)) {
                mzt_psb_step_match(ui, st, key == SDLK_N ? 1 : -1);
                return true;
            }
        }
        if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) &&
            mzt_kb_action_is_customized(&ui->kb, scope, shift ? "search_previous" : "search_next"))
            return true;
    } else {
        if (key == SDLK_ESCAPE || (ctrl && key == SDLK_G)) {
            mzt_psb_close(ui, win);
            return true;
        }
        if (alt && (key == SDLK_N || key == SDLK_P)) {
            mzt_psb_step_match(ui, st, key == SDLK_N ? 1 : -1);
            return true;
        }
    }
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        mzt_psb_step_match(ui, st, shift ? -1 : +1);
        return true;
    }
    if (ctrl && key == SDLK_F) {
        ui->psb_fuzzy = !ui->psb_fuzzy;
        mzt_psb_recompute_matches(ui, st);
        mzt_psb_step_match(ui, st, 0);
        return true;
    }
    mzt_text_geom_ctx gctx;
    p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
    float vw_in = ui->last_psb_text_box.width > 1.0f ? ui->last_psb_text_box.width : 200.0f;
    bool changed = false;
    (void)p6_text_input_handle_key(&ui->psb_input, key, mod, (uint64_t)mzt_now_ms(), vw_in, &geom, &changed);
    if (changed) {
        mzt_psb_recompute_matches(ui, st);
        mzt_psb_step_match(ui, st, 0);
    }
    mzt_sync_text_input_mode(ui, win);
    return true;
}

static bool lib_panel_is_visible(const mzt_ui *ui, mzt_lib_panel_id p) {
    if (ui == NULL) return false;
    switch (p) {
    case MZT_LP_ARTISTS: return ui->layout.show_artist_sidebar;
    case MZT_LP_ALBUMS:  return ui->layout.show_album_grid || ui->library_music_explorer;
    case MZT_LP_TRACKS:  return !ui->library_music_explorer && ui->layout.show_tracks_pane;
    case MZT_LP_QUEUE:   return mzt_right_sidebar_active(&ui->layout, MZT_VIEW_LIBRARY) && ui->layout.show_right_queue;
    default:             return false;
    }
}

static size_t library_collect_panel_paths(const mzt_ui *ui, const mzt_ipc_state *st, const char ***out_paths) {
    *out_paths = NULL;
    if (ui == NULL) return 0U;
    if (ui->lib_focus_panel == MZT_LP_ARTISTS && ui->selected_facet[0] != '\0') {
        size_t cap = 32U, n = 0U;
        const char **arr = (const char **)malloc(cap * sizeof(*arr));
        if (arr == NULL) return 0U;
        for (int ti = 0; ti < ui->catalog.track_count; ++ti) {
            if (strcmp(ui->catalog.tracks[ti].artist, ui->selected_facet) == 0 && ui->catalog.tracks[ti].path[0] != '\0') {
                if (n >= cap) {
                    cap *= 2U;
                    const char **na = (const char **)realloc((void *)arr, cap * sizeof(*na));
                    if (na == NULL) break;
                    arr = na;
                }
                arr[n++] = ui->catalog.tracks[ti].path;
            }
        }
        if (n == 0U) { free((void *)arr); return 0U; }
        *out_paths = arr;
        return n;
    }
    int fb = (ui->focused_row >= 0) ? ui->focused_row : (ui->selected_row >= 0 ? ui->selected_row : 0);
    const char *fb_path = resolve_row_path(ui, st, fb);
    return collect_selected_paths(ui, st, fb_path, out_paths);
}

static void move_table_selection(mzt_ui *ui, mzt_ipc *ipc, int delta, bool page, bool extend) {
    if (ui == NULL || ui->last_table_total_rows <= 0) return;
    int last = ui->last_table_total_rows - 1;
    int cur = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    if (!page && ui->view == MZT_VIEW_FILES && ui->selected_row < 0) {
        int first = first_visible_row(ui);
        if (!ui->files_restore_pending && first >= 0 && first <= last) {
            mzt_sel_set_single(ui, first);
            table_ensure_row_visible(ui, ipc, first);
        }
        return;
    }
    int origin = clamp_int(cur, 0, last);
    int64_t target = (int64_t)origin + delta;
    if (!page && cur < 0) target = delta >= 0 ? 0 : last;
    int next = target < 0 ? 0 : target > last ? last : (int)target;
    if (extend) {
        int anchor = ui->selection_anchor_row;
        mzt_sel_set_range(ui, anchor >= 0 && anchor <= last ? anchor : origin, next);
    } else {
        mzt_sel_set_single(ui, next);
    }
    table_ensure_row_visible(ui, ipc, next);
    if (ui->view == MZT_VIEW_QUEUE) {
        if (next == last && delta > 0) ui->queue_scroll_y = ui->last_list_real_max_scroll;
        queue_motion(ui, ipc, false, delta, 0.0);
    }
}

static void step_table_selection(mzt_ui *ui, mzt_ipc *ipc, int delta, bool extend) {
    move_table_selection(ui, ipc, delta, false, extend);
}

static void page_table(mzt_ui *ui, mzt_ipc *ipc, int direction, bool extend) {
    move_table_selection(ui, ipc, direction * table_page_step(ui), true, extend);
}

static void queue_marked_albums(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                mzt_library_queue_action action) {
    int idx = clamp_int(ui->album_cursor_idx, 0, ui->catalog.album_count - 1);
    size_t capacity = ui->album_marked_count > 0 ? (size_t)ui->album_marked_count : 1U;
    mzt_cat_album *albums = malloc(capacity * sizeof(*albums));
    if (albums == NULL) return;
    size_t count = 0;
    if (ui->album_marked_count > 0) {
        for (int i = 0; i < ui->catalog.album_count && count < capacity; ++i) {
            const mzt_cat_album *album = &ui->catalog.albums[i];
            if (mzt_album_is_marked(ui, album)) {
                albums[count++] = *album;
            }
        }
    }
    if (count == 0U) albums[count++] = ui->catalog.albums[idx];
    (void)queue_library_selection(ui, ipc, st, action, "", "", albums, count);
    free(albums);
}

static void mark_album_range(mzt_ui *ui, int target) {
    int anchor = ui->album_shift_anchor;
    if (anchor < 0 || anchor >= ui->catalog.album_count) anchor = target;
    int lo = anchor < target ? anchor : target;
    int hi = anchor > target ? anchor : target;
    mzt_album_mark_clear(ui);
    for (int k = lo; k <= hi; ++k) {
        const mzt_cat_album *album = &ui->catalog.albums[k];
        (void)mzt_album_mark_add(ui, album);
    }
}

static void move_library_selection(mzt_ui *ui, mzt_ipc *ipc, int direction, bool page, bool extend) {
    if (page && !lib_panel_is_visible(ui, ui->lib_focus_panel)) return;
    if (ui->lib_focus_panel == MZT_LP_QUEUE) {
        rs_queue_end_drag(ui);
        rs_queue_nav(ui, ipc, direction * (page ? rs_queue_page_rows(ui) : 1), extend);
    } else if (ui->lib_focus_panel == MZT_LP_TRACKS) {
        if (page) page_table(ui, ipc, direction, extend);
        else step_table_selection(ui, ipc, direction, extend);
    } else if (ui->lib_focus_panel == MZT_LP_ARTISTS && ui->catalog.facet_count > 0) {
        gishur_box vp = {0};
        if (page && !mzt_ui_find_node_box(ui, ID_AS_VIEWPORT, &vp)) return;
        int pitch = ui->layout.artists_row_height >= 18 ? ui->layout.artists_row_height : 18;
        int current = page ? 0 : -1;
        for (int i = 0; i < ui->catalog.facet_count; ++i) {
            if (!strcmp(ui->catalog.facets[i].label, ui->selected_facet)) { current = i; break; }
        }
        int step = page ? page_step(vp.height, pitch) : 1;
        int next = current < 0 ? (direction > 0 ? 0 : ui->catalog.facet_count - 1)
                              : clamp_int(current + direction * step, 0, ui->catalog.facet_count - 1);
        cat_copy(ui->selected_facet, sizeof(ui->selected_facet), ui->catalog.facets[next].label);
        ui->selected_album[0] = ui->selected_album_key[0] = '\0';
        ui->cat_cache_valid = false;
        ui->facet_scroll_y = fmin(ui->last_facet_max_scroll, (double)next * pitch);
        mzt_smooth_cancel(&ui->facet_smooth);
    } else if (ui->lib_focus_panel == MZT_LP_ALBUMS && ui->catalog.album_count > 0) {
        const mzt_gishur_scroll_cache *grid = &ui->gishur_scroll_cache;
        gishur_box vp = {0};
        if (page && (!grid->valid || grid->album_cols < 1 || !mzt_ui_find_node_box(ui, ID_ALBUM_GRID, &vp))) return;
        double pitch = grid->tile_h + 8.0;
        double height = fmax(grid->tile_h, vp.height - 18.0 - grid->drawer_h);
        int current = ui->album_cursor_idx >= 0 ? ui->album_cursor_idx : 0;
        int step = page ? page_step(height, pitch) * grid->album_cols : 1;
        int next = !page && ui->album_cursor_idx < 0 ? 0
                  : clamp_int(current + direction * step, 0, ui->catalog.album_count - 1);
        ui->album_cursor_idx = next;
        if (extend) {
            if (ui->album_shift_anchor < 0) ui->album_shift_anchor = current;
            mark_album_range(ui, next);
            ui->album_marks_from_mouse = false;
        } else {
            ui->album_shift_anchor = next;
            const mzt_cat_album *al = &ui->catalog.albums[next];
            cat_copy(ui->selected_album, sizeof(ui->selected_album), al->album);
            cat_copy(ui->selected_album_key, sizeof(ui->selected_album_key),
                     al->selection_key[0] ? al->selection_key : al->album);
            ui->cat_cache_valid = false;
        }
        if (!page) return;
        double top = (next / grid->album_cols) * pitch;
        ui->album_scroll_y = fmin(top, fmax(ui->album_scroll_y, top + grid->tile_h - height));
        mzt_smooth_cancel(&ui->album_smooth);
    }
}

static bool dispatch_scope_library(mzt_ui *ui, const char *act, mzt_ipc *ipc,
                                   const mzt_ipc_state *st, SDL_Window *win) {
    if (ui == NULL || act == NULL) return false;
    if (strcmp(act, "find_file") == 0) {
        const char *file = NULL;
        int row = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
        if (mzt_rs_queue_focused(ui)) {
            file = focused_queue_file(ui, st, rs_queue_focus_row(ui), true);
        } else if (ui->lib_focus_panel == MZT_LP_TRACKS && row >= 0 && row < ui->catalog.filtered_count) {
            int ci = ui->catalog.filtered_indices[row];
            if (ci >= 0 && ci < ui->catalog.track_count) {
                const mzt_cat_track *tr = &ui->catalog.tracks[ci];
                if (!tr->ext_id[0] && !tr->ext_connection_id[0])
                    file = track_file(ui, st, row, ci, tr->path);
            }
        }
        open_containing_dir(ui, st, file);
        return true;
    }
    if (strcmp(act, "focus_previous") == 0 || strcmp(act, "focus_next") == 0) {
        int dir = (strcmp(act, "focus_next") == 0) ? +1 : -1;
        bool visible[MZT_LP_COUNT];
        for (int i = 0; i < MZT_LP_COUNT; ++i) {
            visible[i] = lib_panel_is_visible(ui, (mzt_lib_panel_id)i);
        }
        ui->lib_focus_panel = mzt_kb_effective_focus_order_step(
            &ui->kb, &ui->layout, visible, ui->lib_focus_panel, dir);
        return true;
    }
    if (strcmp(act, "focus_queue") == 0) {
        if (lib_panel_is_visible(ui, MZT_LP_QUEUE)) {
            ui->lib_focus_panel = MZT_LP_QUEUE;
        } else {
            mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
            mzt_sel_clear(ui);
        }
        return true;
    }
    if (strcmp(act, "focus_tracks") == 0) {
        if (lib_panel_is_visible(ui, MZT_LP_TRACKS)) ui->lib_focus_panel = MZT_LP_TRACKS;
        return true;
    }
    bool page = strcmp(act, "page_down") == 0 || strcmp(act, "page_up") == 0;
    if (page || strcmp(act, "move_down") == 0 || strcmp(act, "move_up") == 0) {
        int direction = strcmp(act, "move_up") == 0 || strcmp(act, "page_up") == 0 ? -1 : 1;
        move_library_selection(ui, ipc, direction, page, false);
        return true;
    }
    if (strcmp(act, "move_item_down") == 0 || strcmp(act, "move_item_up") == 0) {
        int dir = (strcmp(act, "move_item_down") == 0) ? +1 : -1;
        if (mzt_rs_queue_focused(ui)) {
            rs_queue_end_drag(ui);
            if (st != NULL) rs_queue_move_action(ui, ipc, st, dir > 0 ? CTX_Q_MOVE_DOWN : CTX_Q_MOVE_UP);
            return true;
        }
        return true;
    }
    if (strcmp(act, "mark") == 0) {
        if (mzt_rs_queue_focused(ui)) {
            int row = rs_queue_focus_row(ui);
            if (row >= 0 && !ush_selection_contains(ui->rs_queue_sel, (size_t)row)) {
                rs_queue_select(ui, row, USH_MOD_CTRL);
            }
            return true;
        }
        if (ui->lib_focus_panel == MZT_LP_ALBUMS && ui->catalog.album_count > 0) {
            int idx = clamp_int(ui->album_cursor_idx >= 0 ? ui->album_cursor_idx : 0, 0, ui->catalog.album_count - 1);
            const mzt_cat_album *al = &ui->catalog.albums[idx];
            (void)mzt_album_mark_add(ui, al);
            ui->album_marks_from_mouse = false;
            if (idx + 1 < ui->catalog.album_count) ui->album_cursor_idx = idx + 1;
            return true;
        }
        int cur = (ui->focused_row >= 0) ? ui->focused_row : (ui->selected_row >= 0 ? ui->selected_row : 0);
        if (cur >= 0 && cur < ui->last_table_total_rows) {
            (void)mzt_sel_add(ui, cur);
            int next = (cur + 1 < ui->last_table_total_rows) ? (cur + 1) : cur;
            ui->focused_row = next;
            ui->selected_row = next;
        }
        return true;
    }
    if (strcmp(act, "mark_all") == 0) {
        if (mzt_rs_queue_focused(ui)) {
            return rs_queue_handle_key(ui, SDLK_A, SDL_KMOD_CTRL, ipc, win);
        } else if (ui->lib_focus_panel == MZT_LP_ALBUMS) {
            mzt_album_mark_all(ui);
            ui->album_marks_from_mouse = false;
        } else if (ui->last_table_total_rows > 0) {
            mzt_sel_select_all(ui, ui->last_table_total_rows);
        }
        return true;
    }
    if (strcmp(act, "unmark") == 0) {
        if (mzt_rs_queue_focused(ui)) {
            int row = rs_queue_focus_row(ui);
            if (row >= 0 && ush_selection_contains(ui->rs_queue_sel, (size_t)row)) {
                rs_queue_select(ui, row, USH_MOD_CTRL);
            }
            return true;
        }
        if (ui->lib_focus_panel == MZT_LP_ALBUMS && ui->catalog.album_count > 0) {
            int idx = clamp_int(ui->album_cursor_idx >= 0 ? ui->album_cursor_idx : 0, 0, ui->catalog.album_count - 1);
            const mzt_cat_album *al = &ui->catalog.albums[idx];
            mzt_album_mark_remove(ui, al);
            if (idx + 1 < ui->catalog.album_count) ui->album_cursor_idx = idx + 1;
            return true;
        }
        int cur = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
        if (cur >= 0 && mzt_sel_contains(ui, cur)) {
            mzt_sel_toggle(ui, cur);
        }
        return true;
    }
    if (strcmp(act, "unmark_all") == 0) {
        if (mzt_rs_queue_focused(ui)) {
            rs_queue_end_drag(ui);
            mzt_rs_queue_cancel_action(ui);
            ush_selection_clear(ui->rs_queue_sel);
        } else if (ui->lib_focus_panel == MZT_LP_ALBUMS) mzt_album_mark_clear(ui);
        else mzt_sel_clear(ui);
        return true;
    }
    if (strcmp(act, "add_to_queue") == 0 || strcmp(act, "play_next") == 0 ||
        strcmp(act, "add_to_playlist") == 0) {
        if (mzt_rs_queue_focused(ui)) {
            if (!st || !mzt_queue_slice_current(st)) {
                return true;
            }
            if (strcmp(act, "add_to_playlist") == 0) {
                rs_queue_start_action(ui, ipc, win, CTX_TRACK_ADD_PLAYLIST, -1, -1);
            } else if (strcmp(act, "play_next") == 0 && st != NULL) {
                rs_queue_move_action(ui, ipc, st, CTX_Q_MOVE_AFTER_PLAYING);
            } else if (ipc != NULL) {
                mzt_ipc_play_pause(ipc);
            }
            return true;
        }
        if (ui->lib_focus_panel == MZT_LP_ALBUMS && !strcmp(act, "add_to_playlist")) {
            capture_playlist_albums(ui, st, NULL);
            open_album_playlist_picker(ui, ipc, st);
            return true;
        }
        if (ui->lib_focus_panel == MZT_LP_ALBUMS && ui->catalog.album_count > 0) {
            queue_marked_albums(ui, ipc, st, strcmp(act, "play_next") == 0 ? MZT_LIBRARY_QUEUE_NEXT : MZT_LIBRARY_QUEUE_APPEND);
            return true;
        }
        /* The loaded tracks are one page of one grouping. The library knows the whole group. */
        if (ui->lib_focus_panel == MZT_LP_ARTISTS && strcmp(act, "add_to_playlist") != 0) {
            for (int i = 0; i < ui->catalog.facet_count && ui->selected_facet[0] != '\0'; ++i) {
                const mzt_cat_facet *facet = &ui->catalog.facets[i];
                if (strcmp(facet->label, ui->selected_facet) != 0) continue;
                (void)queue_library_selection(ui, ipc, st, strcmp(act, "play_next") == 0
                                              ? MZT_LIBRARY_QUEUE_NEXT : MZT_LIBRARY_QUEUE_APPEND,
                                              facet->selection_key[0] ? facet->selection_key : facet->label,
                                              facet->label, NULL, 0U);
                return true;
            }
        }
        const char **paths = NULL;
        size_t n = library_collect_panel_paths(ui, st, &paths);
        if (n > 0U) {
            if (strcmp(act, "add_to_queue") == 0) {
                if (ipc != NULL) mzt_ipc_queue_append_paths(ipc, paths, n);
                mzt_ui_set_notice(ui, n > 1U ? "Added selected tracks to queue" : "Added to queue");
            } else if (strcmp(act, "play_next") == 0) {
                if (ipc != NULL) mzt_ipc_queue_play_next_paths(ipc, paths, n);
                mzt_ui_set_notice(ui, n > 1U ? "Queued selected tracks next" : "Queued track next");
            } else {
                open_add_to_playlist_for_paths(ui, ipc, st, paths, n);
            }
        }
        free((void *)paths);
        return true;
    }
    if (strcmp(act, "play_now") == 0 || strcmp(act, "activate") == 0) {
        if (ui->lib_focus_panel == MZT_LP_ALBUMS && ui->catalog.album_count > 0) {
            queue_marked_albums(ui, ipc, st, MZT_LIBRARY_QUEUE_PLAY);
            return true;
        }
        if (mzt_rs_queue_focused(ui)) {
            return rs_queue_handle_key(ui, SDLK_RETURN, SDL_KMOD_NONE, ipc, win);
        }
        int row = (ui->focused_row >= 0) ? ui->focused_row : (ui->selected_row >= 0 ? ui->selected_row : 0);
        if (row >= 0) (void)play_row_in_active_view(ui, ipc, row);
        return true;
    }
    if (strcmp(act, "search") == 0) {
        mzt_psb_open(ui, panel_search_target_for_view(ui), win);
        return true;
    }
    if (strcmp(act, "search_next") == 0) {
        if (ui->psb_open) mzt_psb_step_match(ui, st, +1);
        return true;
    }
    if (strcmp(act, "search_previous") == 0) {
        if (ui->psb_open) mzt_psb_step_match(ui, st, -1);
        return true;
    }
    if (strcmp(act, "escape") == 0) {
        if (mzt_rs_queue_focused(ui) && !ui->psb_open) {
            rs_queue_end_drag(ui);
            mzt_rs_queue_cancel_action(ui);
            ush_selection_clear(ui->rs_queue_sel);
        } else if (ui->psb_open) {
            mzt_psb_close(ui, win);
        } else if (ui->album_marked_count > 0) {
            mzt_album_mark_clear(ui);
        } else if (ui->selected_album[0] != '\0') {
            ui->selected_album[0] = '\0';
            ui->selected_album_key[0] = '\0';
            ui->cat_cache_valid = false;
        } else if (ui->selected_facet[0] != '\0') {
            ui->selected_facet[0] = '\0';
            ui->cat_cache_valid = false;
        } else {
            mzt_sel_clear(ui);
        }
        return true;
    }
    return false;
}

static bool dispatch_scope_queue(mzt_ui *ui, const char *act, mzt_ipc *ipc,
                                 const mzt_ipc_state *st, SDL_Window *win) {
    if (ui == NULL || act == NULL) return false;
    int cur = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
    int total = ui->last_table_total_rows;
    const char *cur_occ = "";
    const char *cur_path = (cur >= 0) ? resolve_row_path(ui, st, cur) : NULL;
    if (cur >= 0 && st != NULL) {
        const mzt_track *qt = mzt_ipc_queue_item_at(st, cur);
        if (qt != NULL) cur_occ = qt->occurrence_id;
    }

    if (strcmp(act, "move_down") == 0) { step_table_selection(ui, ipc, +1, false); return true; }
    if (strcmp(act, "move_up") == 0) { step_table_selection(ui, ipc, -1, false); return true; }
    if (strcmp(act, "page_down") == 0) { page_table(ui, ipc, 1, false); return true; }
    if (strcmp(act, "page_up") == 0) { page_table(ui, ipc, -1, false); return true; }
    if (strcmp(act, "jump_playing") == 0) {
        int idx = (st != NULL && st->current_index >= 0) ? st->current_index : 0;
        if (total > 0) {
            idx = clamp_int(idx, 0, total - 1);
            mzt_sel_set_single(ui, idx);
            table_ensure_row_visible(ui, ipc, idx);
        }
        return true;
    }
    if (strcmp(act, "play_selected") == 0) {
        int row = (cur >= 0) ? cur : 0;
        if (total > 0) (void)play_row_in_active_view(ui, ipc, row);
        return true;
    }
    mzt_ctx_action move = CTX_NONE;
    if (strcmp(act, "move_item_down") == 0) move = CTX_Q_MOVE_DOWN;
    if (strcmp(act, "move_item_up") == 0) move = CTX_Q_MOVE_UP;
    if (strcmp(act, "move_item_top") == 0) move = CTX_Q_MOVE_TOP;
    if (strcmp(act, "move_item_bottom") == 0) move = CTX_Q_MOVE_BOTTOM;
    if (strcmp(act, "promote_play_next") == 0) move = CTX_Q_MOVE_AFTER_PLAYING;
    if (move != CTX_NONE) {
        if (ipc != NULL) queue_move_selection(ui, ipc, move, -1);
        return true;
    }
    if (strcmp(act, "cut_selected") == 0) {
        (void)cut_selected_tracks(ui, ipc, st, cur);
        return true;
    }
    if (strcmp(act, "copy_selected") == 0) {
        (void)queue_copy_selected(ui, st, cur_path);
        return true;
    }
    if (strcmp(act, "paste_tracks") == 0) {
        (void)queue_paste_clipboard(ui, ipc);
        return true;
    }
    if (strcmp(act, "deduplicate_queue") == 0) {
        if (ipc != NULL) mzt_ipc_queue_deduplicate(ipc);
        mzt_ui_set_notice(ui, "Removed duplicate queue tracks");
        return true;
    }
    if (strcmp(act, "undo_edit") == 0) {
        if (ipc != NULL) mzt_ipc_queue_undo(ipc);
        return true;
    }
    if (strcmp(act, "redo_edit") == 0) {
        if (ipc != NULL) mzt_ipc_queue_redo(ipc);
        return true;
    }
    if (strcmp(act, "remove_selected") == 0) {
        (void)remove_selected_queue_rows(ui, ipc, cur_occ, cur);
        return true;
    }
    if (strcmp(act, "clear_queue") == 0) {
        mzt_dialogs_confirm(ui, MZT_CONFIRM_CLEAR_QUEUE, NULL, ipc, win);
        return true;
    }
    if (strcmp(act, "clear_play_next") == 0) {
        if (ipc != NULL) mzt_ipc_queue_collapse_play_next(ipc);
        mzt_ui_set_notice(ui, "Cleared play-next priority");
        return true;
    }
    if (strcmp(act, "add_to_playlist") == 0) {
        const char **paths = NULL;
        size_t n = collect_selected_paths(ui, st, cur_path, &paths);
        if (n > 0U) open_add_to_playlist_for_paths(ui, ipc, st, paths, n);
        free((void *)paths);
        return true;
    }
    if (strcmp(act, "search") == 0) {
        mzt_psb_open(ui, MZT_PSB_QUEUE, win);
        return true;
    }
    if (strcmp(act, "search_next") == 0) {
        if (ui->psb_open) mzt_psb_step_match(ui, st, +1);
        return true;
    }
    if (strcmp(act, "search_previous") == 0) {
        if (ui->psb_open) mzt_psb_step_match(ui, st, -1);
        return true;
    }
    if (strcmp(act, "escape") == 0) {
        if (ui->psb_open) mzt_psb_close(ui, win);
        else mzt_sel_clear(ui);
        return true;
    }
    if (strcmp(act, "find_library") == 0) {
        locate_highlight(ui, ipc, st);
        return true;
    }
    if (strcmp(act, "find_file") == 0) {
        open_containing_dir(ui, st, focused_queue_file(ui, st, cur, false));
        return true;
    }
    return false;
}

static void files_text_stop(mzt_ui *ui, SDL_Window *win) {
    if (!ui->files_x.path_editing && !ui->files_x.filter_focused) return;
    ui->files_x.path_editing = false;
    ui->files_x.filter_focused = false;
    mzt_sync_text_input_mode(ui, win);
}

/* A negative caret marks the whole path as selected. */
enum { FILES_PATH_ALL = -1 };

static void files_path_reset(mzt_ui *ui) {
    mzt_files_explorer *x = &ui->files_x;
    cat_copy(x->path_edit, sizeof(x->path_edit), ui->files_current_path);
    x->path_caret = (int)strlen(x->path_edit);
}

static void files_text_start(mzt_ui *ui, SDL_Window *win, bool path) {
    mzt_files_explorer *x = &ui->files_x;
    const bool editing = x->path_editing;
    if (ui->psb_open) mzt_psb_close(ui, win);
    mzt_blur_all_text_inputs(ui);
    if (path && !editing) files_path_reset(ui);
    x->path_editing = path;
    x->filter_focused = !path;
    ui->player_focus = 0;
    mzt_sync_text_input_mode(ui, win);
}

bool mzt_files_focus_text(mzt_ui *ui, SDL_Window *win, bool path, bool set_focus) {
    if (ui->view != MZT_VIEW_FILES || mzt_has_any_overlay(ui)) return false;
    if (set_focus) files_text_start(ui, win, path);
    return path ? ui->files_x.path_editing : ui->files_x.filter_focused;
}

static void files_filter_changed(mzt_ui *ui) {
    ui->files_scroll_y = 0.0;
    ui->files_x.scroll[MZT_FILES_SCROLL_TILES] = 0.0;
    mzt_smooth_cancel(&ui->list_smooth);
}

static void files_text_insert(mzt_ui *ui, const char *text) {
    mzt_files_explorer *x = &ui->files_x;
    size_t add = strcspn(text, "\r\n");
    if (add == 0U) return;
    if (x->path_editing) {
        if (x->path_caret < 0 && add < sizeof(x->path_edit)) x->path_edit[0] = '\0';
        size_t len = strlen(x->path_edit);
        size_t caret = (size_t)clamp_int(x->path_caret, 0, (int)len);
        if (len + add >= sizeof(x->path_edit)) return;
        memmove(x->path_edit + caret + add, x->path_edit + caret, len - caret + 1U);
        memcpy(x->path_edit + caret, text, add);
        x->path_caret = (int)(caret + add);
        return;
    }
    size_t len = strlen(x->filter);
    if (len + add >= sizeof(x->filter)) return;
    memcpy(x->filter + len, text, add);
    x->filter[len + add] = '\0';
    files_filter_changed(ui);
}

/* Byte offset of the character before or after an offset in UTF-8 text. */
static int files_text_step(const char *text, int at, int direction) {
    int len = (int)strlen(text);
    at = clamp_int(at, 0, len);
    if (direction < 0) {
        if (at > 0) --at;
        while (at > 0 && ((unsigned char)text[at] & 0xc0U) == 0x80U) --at;
    } else {
        if (at < len) ++at;
        while (at < len && ((unsigned char)text[at] & 0xc0U) == 0x80U) ++at;
    }
    return at;
}

/* A typed path with a leading ~ replaced and, when absolute, cleaned up. */
static bool files_path_expand(const mzt_ipc_state *st, const char *typed, char out[PATH_MAX]) {
    const char *home = st != NULL && st->files_home_dir[0] != '\0' ? st->files_home_dir : getenv("HOME");
    const bool tilde = typed[0] == '~' && (typed[1] == '/' || typed[1] == '\0') && home != NULL;
    int n = snprintf(out, PATH_MAX, "%s%s", tilde ? home : "", tilde ? typed + 1 : typed);
    if (n < 0 || n >= PATH_MAX) return false;
    mzt_files_path_clean(out);
    return true;
}

static void files_path_complete(mzt_ui *ui, mzt_ipc *ipc) {
    mzt_files_explorer *x = &ui->files_x;
    const char *slash = strrchr(x->path_edit, '/');
    if (slash == NULL || ipc == NULL) return;
    char typed_dir[PATH_MAX], parent[PATH_MAX];
    cat_copy(typed_dir, sizeof(typed_dir), x->path_edit);
    size_t cut = (size_t)(slash - x->path_edit);
    typed_dir[cut > 0U ? cut : 1U] = '\0';
    if (!files_path_expand(mzt_ipc_get_state(ipc), typed_dir, parent)) return;
    char prefix[256];
    cat_copy(prefix, sizeof(prefix), slash + 1);
    size_t typed = strlen(prefix);
    const mzt_files_listing *listing = mzt_ipc_files_cached(ipc, parent, files_shows_unsupported(ui));
    if (listing == NULL) {
        mzt_ipc_files_want(ipc, parent, files_shows_unsupported(ui), true, mzt_now_ms());
        return;
    }
    const char *first = NULL;
    size_t common = 0U;
    int matches = 0;
    for (size_t i = 0U; i < listing->count; ++i) {
        const mzt_file_entry *entry = &listing->entries[i];
        if (!entry->is_dir || strncmp(entry->name, prefix, typed) != 0) continue;
        if (matches++ == 0) {
            first = entry->name;
            common = strlen(first);
            continue;
        }
        size_t same = 0U;
        while (same < common && first[same] == entry->name[same]) ++same;
        common = same;
    }
    if (first == NULL) return;
    while (common > typed && ((unsigned char)first[common] & 0xc0U) == 0x80U) --common;
    size_t head = cut + 1U;
    if (common < typed || head + common + 2U > sizeof(x->path_edit)) return;
    memcpy(x->path_edit + head, first, common);
    size_t end = head + common;
    if (matches == 1) x->path_edit[end++] = '/';
    x->path_edit[end] = '\0';
    x->path_caret = (int)end;
}

static void files_path_commit(mzt_ui *ui, const mzt_ipc_state *st, SDL_Window *win) {
    char path[PATH_MAX];
    if (!files_path_expand(st, ui->files_x.path_edit, path)) return;
    if (path[0] != '/') {
        for (size_t len = strlen(path); len > 1U && path[len - 1U] == '/'; --len) path[len - 1U] = '\0';
    }
    if (path[0] != '/' && strncmp(path, "Library", 7U) != 0) {
        mzt_ui_set_notice(ui, "Enter a full folder path");
        return;
    }
    files_text_stop(ui, win);
    files_navigate_to(ui, st, path);
}

/* Returns false for keys that keep their meaning while text is being typed. */
static bool files_text_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod, mzt_ipc *ipc,
                           const mzt_ipc_state *st, SDL_Window *win) {
    mzt_files_explorer *x = &ui->files_x;
    const bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
    if ((mod & (SDL_KMOD_ALT | SDL_KMOD_GUI)) != 0 || (key >= SDLK_F1 && key <= SDLK_F12)) return false;
    if (ctrl) {
        if (x->path_editing && key == SDLK_A) {
            if (x->path_edit[0] != '\0') x->path_caret = FILES_PATH_ALL;
            return true;
        }
        if (x->path_editing && key == SDLK_L) {
            files_path_reset(ui);
            return true;
        }
        if (key == SDLK_V) {
            char *text = SDL_GetClipboardText();
            if (text != NULL) files_text_insert(ui, text);
            SDL_free(text);
            return true;
        }
        if (key == SDLK_BACKSPACE || key == SDLK_U) {
            if (x->path_editing) {
                x->path_edit[0] = '\0';
                x->path_caret = 0;
            } else {
                x->filter[0] = '\0';
                files_filter_changed(ui);
            }
            return true;
        }
        return false;
    }
    if (key == SDLK_ESCAPE) {
        if (x->filter_focused && x->filter[0] != '\0') {
            x->filter[0] = '\0';
            files_filter_changed(ui);
        }
        files_text_stop(ui, win);
        return true;
    }
    if (x->path_editing) {
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            files_path_commit(ui, st, win);
        } else if (key == SDLK_TAB) {
            files_path_complete(ui, ipc);
        } else if (x->path_caret < 0 && (key == SDLK_LEFT || key == SDLK_RIGHT)) {
            x->path_caret = key == SDLK_LEFT ? 0 : (int)strlen(x->path_edit);
        } else if (x->path_caret < 0 && (key == SDLK_BACKSPACE || key == SDLK_DELETE)) {
            x->path_edit[0] = '\0';
            x->path_caret = 0;
        } else if (key == SDLK_LEFT || key == SDLK_RIGHT) {
            x->path_caret = files_text_step(x->path_edit, x->path_caret, key == SDLK_LEFT ? -1 : 1);
        } else if (key == SDLK_HOME) {
            x->path_caret = 0;
        } else if (key == SDLK_END) {
            x->path_caret = (int)strlen(x->path_edit);
        } else if (key == SDLK_BACKSPACE || key == SDLK_DELETE) {
            int other = files_text_step(x->path_edit, x->path_caret, key == SDLK_BACKSPACE ? -1 : 1);
            int from = other < x->path_caret ? other : x->path_caret;
            int to = other < x->path_caret ? x->path_caret : other;
            memmove(x->path_edit + from, x->path_edit + to, strlen(x->path_edit + to) + 1U);
            x->path_caret = from;
        }
        return true;
    }
    if (key == SDLK_BACKSPACE) {
        x->filter[files_text_step(x->filter, (int)strlen(x->filter), -1)] = '\0';
        files_filter_changed(ui);
    } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_DOWN || key == SDLK_TAB) {
        files_text_stop(ui, win);
        if (ui->selected_row < 0 && ui->files_entry_count > 0) mzt_sel_set_single(ui, 0);
    }
    return true;
}

static void files_set_layout(mzt_ui *ui, int layout) {
    if (layout < 0 || layout >= MZT_FILES_LAYOUT_COUNT || ui->layout.files_layout == layout) return;
    ui->layout.files_layout = layout;
    ui->files_x.reveal_tree = true;
    ui->files_x.reveal_columns = true;
    ui->files_x.reveal_focus = layout != MZT_FILES_LAYOUT_PLACES;
    ui->files_drag_scroll = 0;
    if (!mzt_ui_persist_workspace_runtime(ui)) mzt_ui_set_notice(ui, "Could not save the Files layout");
}

static void files_scroll_to(mzt_ui *ui, int id, double value) {
    if (id < 0 || id >= MZT_FILES_SCROLL_COUNT) return;
    /* The user's own scrolling ends any that still waits for a listing. */
    ui->files_x.reveal_focus = false;
    if (id == MZT_FILES_SCROLL_COLUMNS || id >= MZT_FILES_SCROLL_COLUMN_0) ui->files_x.reveal_columns = false;
    if (id == MZT_FILES_SCROLL_SIDE) ui->files_x.reveal_tree = false;
    ui->files_x.scroll[id] = fmax(0.0, fmin(value, fmax(0.0, ui->files_x.scroll_max[id])));
}

static void files_scrollbar_drag(mzt_ui *ui, float mx, float my) {
    int id = ui->files_drag_scroll - 1;
    for (int i = 0; i < ui->files_x.hit_count; ++i) {
        const mzt_files_hit *hit = &ui->files_x.hits[i];
        if (hit->index != id || hit->kind != MZT_FILES_HIT_SCROLLBAR) continue;
        const gishur_box track = {.x = hit->x, .y = hit->y, .width = hit->w, .height = hit->h};
        const double max = ui->files_x.scroll_max[id];
        float first = 0.0f, last = 0.0f, length = 0.0f;
        if (!mzt_files_scroll_geometry(ui, id, &track, 0.0, &first, &length) ||
            !mzt_files_scroll_geometry(ui, id, &track, max, &last, &length) || last <= first) return;
        const float at = (id == MZT_FILES_SCROLL_COLUMNS ? mx : my) - ui->files_drag_grab;
        files_scroll_to(ui, id, (double)((at - first) / (last - first)) * max);
        return;
    }
}

/* The thumb stays under the pointer; a press beside it centres it there first. */
static void files_scrollbar_press(mzt_ui *ui, const mzt_files_hit *hit, float mx, float my) {
    const gishur_box track = {.x = hit->x, .y = hit->y, .width = hit->w, .height = hit->h};
    float start = 0.0f, length = 0.0f;
    if (!mzt_files_scroll_geometry(ui, hit->index, &track, ui->files_x.scroll[hit->index], &start, &length)) return;
    const float at = (hit->index == MZT_FILES_SCROLL_COLUMNS ? mx : my) - start;
    ui->files_drag_scroll = hit->index + 1;
    ui->files_drag_grab = at >= 0.0f && at < length ? at : length * 0.5f;
    files_scrollbar_drag(ui, mx, my);
}

/* Scrolls the explorer pane under the pointer. The details list keeps the
 * table's own scrolling, so it reports false there. */
static bool files_pane_wheel(mzt_ui *ui, float mx, float my, double dx, double dy) {
    if (ui->view != MZT_VIEW_FILES || !ui->has_gframe) return false;
    gishur_box side = {0}, canvas = {0}, preview = {0};
    bool in_side = mzt_find_box(&ui->last_gframe, ID_FILES_SIDE, &side) && mzt_point_in_box(mx, my, &side);
    bool in_canvas = mzt_find_box(&ui->last_gframe, ID_FILES_CANVAS, &canvas) && mzt_point_in_box(mx, my, &canvas);
    bool in_preview = mzt_find_box(&ui->last_gframe, ID_FILES_PREVIEW, &preview) && mzt_point_in_box(mx, my, &preview);
    if (!in_side && !in_canvas) return in_preview;
    const bool columns = in_canvas && ui->layout.files_layout == MZT_FILES_LAYOUT_COLUMNS;
    if (columns && dx != 0.0)
        files_scroll_to(ui, MZT_FILES_SCROLL_COLUMNS, ui->files_x.scroll[MZT_FILES_SCROLL_COLUMNS] + dx);
    if (dy == 0.0) return true;
    int id = in_side ? MZT_FILES_SCROLL_SIDE : columns ? -1 : MZT_FILES_SCROLL_TILES;
    for (int i = ui->files_x.hit_count - 1; columns && i >= 0; --i) {
        const mzt_files_hit *hit = &ui->files_x.hits[i];
        if (hit->kind == MZT_FILES_HIT_SCROLL && hit->index >= MZT_FILES_SCROLL_COLUMN_0 &&
            mx >= hit->x && mx < hit->x + hit->w && my >= hit->y && my < hit->y + hit->h) {
            id = hit->index;
            break;
        }
    }
    if (id >= 0) files_scroll_to(ui, id, ui->files_x.scroll[id] + dy);
    return true;
}

/* The covers layout draws folders before files whichever way they are sorted.
 * A place counts entries in drawing order. */
static int files_place_of_row(const mzt_files_spans *s, int row) {
    return row >= s->dir_from && row < s->dir_from + s->dir_count ? row - s->dir_from
                                                                 : s->dir_count + row - s->file_from;
}

static int files_row_at_place(const mzt_files_spans *s, int place) {
    return place < s->dir_count ? s->dir_from + place : s->file_from + place - s->dir_count;
}

static int files_covers_per_row(const mzt_ui *ui) {
    gishur_box canvas = {0};
    if (!ui->has_gframe || !mzt_find_box(&ui->last_gframe, ID_FILES_CANVAS, &canvas)) return 1;
    int n = mzt_files_tiles_per_row(ui, canvas.width);
    return n > 0 ? n : 1;
}

/* Moves through the folder tiles by row or column and through the files below
 * them one at a time. */
static void files_tile_step(mzt_ui *ui, int across, int down) {
    int total = ui->files_restore_pending ? 0 : ui->files_entry_count;
    if (total <= 0) return;
    const mzt_files_spans spans = mzt_files_entry_spans(ui);
    int cur = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    int next = 0;
    if (ui->selected_row < 0) {
        int first = first_visible_row(ui);
        if (first < 0 || first >= total) return;
        next = files_place_of_row(&spans, first);
    } else if (cur >= 0 && cur < total) {
        cur = files_place_of_row(&spans, cur);
        const int dirs = spans.dir_count;
        const int per = files_covers_per_row(ui);
        next = cur + across;
        if (down != 0 && cur < dirs) {
            next = cur + down * per;
            if (next < 0) next = cur;
            else if (next >= dirs) next = cur / per < (dirs - 1) / per ? dirs - 1 : dirs;
        } else if (down != 0) {
            next = cur + down;
        } else if (cur >= dirs) {
            return;
        }
        next = clamp_int(next, 0, total - 1);
    }
    mzt_sel_set_single(ui, files_row_at_place(&spans, next));
    ui->files_x.reveal_focus = true;
}

/* First, last, or one screen further in the covers layout. */
static void files_tile_jump(mzt_ui *ui, const char *act) {
    int total = ui->files_restore_pending ? 0 : ui->files_entry_count;
    if (total <= 0) return;
    const mzt_files_spans spans = mzt_files_entry_spans(ui);
    if (strcmp(act, "page_down") == 0 || strcmp(act, "page_up") == 0) {
        gishur_box canvas = {0};
        if (!ui->has_gframe || !mzt_find_box(&ui->last_gframe, ID_FILES_CANVAS, &canvas)) return;
        const int down = strcmp(act, "page_down") == 0 ? 1 : -1;
        const int row = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
        const bool tile = row < 0 || row >= total || ui->files_entries[row].is_dir;
        const float pitch = tile ? canvas.width / (float)files_covers_per_row(ui) + (float)MZT_FILES_TILE_TEXT_H
                                 : (float)MZT_FILES_ROW_H;
        for (int left = page_step(canvas.height, pitch); left > 0; --left) files_tile_step(ui, 0, down);
        return;
    }
    mzt_sel_set_single(ui, files_row_at_place(&spans, strcmp(act, "scroll_to_top") == 0 ? 0 : total - 1));
    ui->files_x.reveal_focus = true;
}

static void files_click_select(mzt_ui *ui, int row, SDL_Keymod mods) {
    if ((mods & SDL_KMOD_SHIFT) != 0) {
        const int anchor = ui->selection_anchor_row;
        if (anchor < 0 || anchor >= ui->files_entry_count || ui->layout.files_layout != MZT_FILES_LAYOUT_COVERS) {
            mzt_sel_set_range(ui, anchor >= 0 ? anchor : row, row);
            return;
        }
        const mzt_files_spans spans = mzt_files_entry_spans(ui);
        int from = files_place_of_row(&spans, anchor), to = files_place_of_row(&spans, row);
        if (from > to) {
            const int first = to;
            to = from;
            from = first;
        }
        mzt_sel_clear(ui);
        for (int place = from; place <= to; ++place) (void)mzt_sel_add(ui, files_row_at_place(&spans, place));
        ui->selection_anchor_row = anchor;
        ui->selected_row = ui->focused_row = row;
    } else if ((mods & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0) {
        mzt_sel_toggle(ui, row);
    } else {
        mzt_sel_set_single(ui, row);
    }
}

static bool files_path_is_audio(const mzt_ui *ui, const mzt_ipc *ipc, const char *dir, const char *path) {
    int row = files_row_of(ui, path);
    if (row >= 0) return ui->files_entries[row].is_audio;
    const mzt_files_listing *listing = dir != NULL ? mzt_ipc_files_cached(ipc, dir, files_shows_unsupported(ui)) : NULL;
    for (size_t i = 0U; listing != NULL && i < listing->count; ++i) {
        if (strcmp(listing->entries[i].full_path, path) == 0) return listing->entries[i].is_audio;
    }
    return false;
}

static void files_column_click(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                               const mzt_files_hit *hit, int clicks, SDL_Keymod mods) {
    if (hit->path == NULL || hit->dir == NULL) return;
    const bool marking = (mods & (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_SHIFT)) != 0;
    int row = strcmp(hit->dir, ui->files_current_path) == 0 && !ui->files_restore_pending
        ? files_row_of(ui, hit->path) : -1;
    if (marking && row >= 0) {
        files_click_select(ui, row, mods);
    } else if (hit->is_dir) {
        if (row >= 0) {
            mzt_sel_set_single(ui, row);
        }
        files_navigate_to(ui, st, hit->path);
    } else if (clicks >= 2) {
        if (row >= 0) mzt_sel_set_single(ui, row);
        if (files_path_is_audio(ui, ipc, hit->dir, hit->path)) (void)mzt_ipc_play_file(ipc, hit->path);
    } else if (row >= 0) {
        mzt_sel_set_single(ui, row);
    } else {
        files_visit_directory(ui, st, hit->dir, files_target_freeroam(ui, st, hit->dir), hit->path);
    }
}

static bool files_click(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, SDL_Window *win,
                        float mx, float my, int clicks) {
    if (ui->view != MZT_VIEW_FILES) return false;
    const mzt_files_hit *hit = mzt_files_hit_at(ui, mx, my);
    mzt_files_hit_kind kind = hit != NULL ? hit->kind : MZT_FILES_HIT_NONE;
    if (kind != MZT_FILES_HIT_PATH_EDIT && kind != MZT_FILES_HIT_FILTER) files_text_stop(ui, win);
    if (hit == NULL) return false;
    const SDL_Keymod mods = SDL_GetModState();
    switch (kind) {
    case MZT_FILES_HIT_BACK: files_navigate_history(ui, st, false); break;
    case MZT_FILES_HIT_FORWARD: files_navigate_history(ui, st, true); break;
    case MZT_FILES_HIT_UP: files_navigate_up(ui, st); break;
    case MZT_FILES_HIT_CRUMB:
    case MZT_FILES_HIT_PLACE:
    case MZT_FILES_HIT_TREE_OPEN:
        if (hit->path != NULL) files_navigate_to(ui, st, hit->path);
        break;
    case MZT_FILES_HIT_PATH_EDIT: files_text_start(ui, win, true); break;
    case MZT_FILES_HIT_FILTER: files_text_start(ui, win, false); break;
    case MZT_FILES_HIT_LAYOUT: files_set_layout(ui, hit->index); break;
    case MZT_FILES_HIT_UNPIN: files_set_pinned(ui, hit->path, false); break;
    case MZT_FILES_HIT_TREE_TOGGLE:
        if (hit->path != NULL) {
            mzt_files_state_load(ui);
            mzt_files_tree_set_expanded(ui, hit->path, !mzt_files_tree_is_expanded(ui, hit->path));
            files_state_save(ui);
        }
        break;
    case MZT_FILES_HIT_COLUMN_ROW: files_column_click(ui, ipc, st, hit, clicks, mods); break;
    case MZT_FILES_HIT_TILE:
        if (hit->index < 0 || hit->index >= ui->files_entry_count) break;
        if (clicks >= 2) {
            mzt_sel_set_single(ui, hit->index);
            (void)play_row_in_active_view(ui, ipc, hit->index);
        } else {
            files_click_select(ui, hit->index, mods);
        }
        break;
    case MZT_FILES_HIT_PLAY:
    case MZT_FILES_HIT_PLAY_NEXT:
    case MZT_FILES_HIT_QUEUE:
        if (hit->path == NULL) break;
        if (hit->is_dir) {
            files_folder_action(ui, ipc, hit->path, kind);
        } else if (kind == MZT_FILES_HIT_PLAY) {
            (void)mzt_ipc_play_file(ipc, hit->path);
        } else if (kind == MZT_FILES_HIT_PLAY_NEXT) {
            if (mzt_ipc_queue_play_next_path(ipc, hit->path)) mzt_ui_set_notice(ui, "Queued to play next");
        } else if (mzt_ipc_queue_append_path(ipc, hit->path)) {
            mzt_ui_set_notice(ui, "Added to queue");
        }
        break;
    case MZT_FILES_HIT_SCROLLBAR: files_scrollbar_press(ui, hit, mx, my); break;
    case MZT_FILES_HIT_SCROLL: break;
    case MZT_FILES_HIT_NONE: return false;
    }
    return true;
}

static bool dispatch_scope_explorer(mzt_ui *ui, const char *act, mzt_ipc *ipc,
                                    const mzt_ipc_state *st, SDL_Window *win) {
    if (ui == NULL || act == NULL) return false;
    int cur = ui->selected_row >= 0 && ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    int total = ui->files_restore_pending ? 0 : ui->files_entry_count;

    if (ui->layout.files_layout == MZT_FILES_LAYOUT_COVERS &&
        (strcmp(act, "move_down") == 0 || strcmp(act, "move_up") == 0)) {
        files_tile_step(ui, 0, strcmp(act, "move_down") == 0 ? 1 : -1);
        return true;
    }
    if (ui->layout.files_layout == MZT_FILES_LAYOUT_COVERS &&
        (strcmp(act, "page_down") == 0 || strcmp(act, "page_up") == 0 ||
         strcmp(act, "scroll_to_top") == 0 || strcmp(act, "scroll_to_bottom") == 0)) {
        files_tile_jump(ui, act);
        return true;
    }
    if (strcmp(act, "move_down") == 0) { step_table_selection(ui, ipc, +1, false); return true; }
    if (strcmp(act, "move_up") == 0) { step_table_selection(ui, ipc, -1, false); return true; }
    if (strcmp(act, "page_down") == 0) { page_table(ui, ipc, 1, false); return true; }
    if (strcmp(act, "page_up") == 0) { page_table(ui, ipc, -1, false); return true; }
    if (strcmp(act, "scroll_to_top") == 0) {
        if (total > 0) {
            mzt_sel_set_single(ui, 0);
            table_ensure_row_visible(ui, ipc, 0);
        }
        return true;
    }
    if (strcmp(act, "scroll_to_bottom") == 0) {
        if (total > 0) {
            mzt_sel_set_single(ui, total - 1);
            table_ensure_row_visible(ui, ipc, total - 1);
        }
        return true;
    }
    if (strcmp(act, "navigate_in") == 0) {
        if (cur >= 0 && cur < total) {
            if (ui->files_entries[cur].is_dir) {
                files_navigate_to(ui, st, ui->files_entries[cur].full_path);
            } else if (ipc != NULL && ui->files_entries[cur].is_audio) {
                mzt_ipc_play_file(ipc, ui->files_entries[cur].full_path);
            }
        }
        return true;
    }
    if (strcmp(act, "navigate_up") == 0) {
        files_navigate_up(ui, st);
        return true;
    }
    if (strcmp(act, "escape") == 0) {
        if (ui->psb_open) mzt_psb_close(ui, win);
        else files_navigate_up(ui, st);
        return true;
    }
    if (strcmp(act, "go_home") == 0) {
        const char *home = (st != NULL && st->files_home_dir[0] != '\0') ? st->files_home_dir
                         : (ui->files_freeroam ? getenv("HOME") : "");
        files_navigate_to(ui, st, home != NULL ? home : "");
        return true;
    }
    if (strcmp(act, "go_to_start") == 0) {
        files_navigate_to(ui, st, ui->layout.files_start_dir);
        return true;
    }
    if (strcmp(act, "play_selected") == 0) {
        if (cur >= 0 && cur < total) (void)play_row_in_active_view(ui, ipc, cur);
        return true;
    }
    if (strcmp(act, "add_to_queue") == 0 || strcmp(act, "play_next") == 0 ||
        strcmp(act, "add_to_playlist") == 0) {
        const char *fb = (cur >= 0 && cur < total && ui->files_entries[cur].is_audio)
            ? ui->files_entries[cur].full_path : NULL;
        const char **paths = NULL;
        size_t n = collect_selected_paths(ui, st, fb, &paths);
        if (n > 0U) {
            if (strcmp(act, "add_to_queue") == 0) {
                if (ipc != NULL) mzt_ipc_queue_append_paths(ipc, paths, n);
                mzt_ui_set_notice(ui, "Added to queue");
            } else if (strcmp(act, "play_next") == 0) {
                if (ipc != NULL) mzt_ipc_queue_play_next_paths(ipc, paths, n);
                mzt_ui_set_notice(ui, "Queued to play next");
            } else {
                open_add_to_playlist_for_paths(ui, ipc, st, paths, n);
            }
        }
        free((void *)paths);
        return true;
    }
    if (strcmp(act, "import_directory") == 0) {
        if (cur >= 0 && cur < total && mzt_sel_contains(ui, cur) &&
            ui->files_entries[cur].is_dir && ui->files_entries[cur].full_path[0])
            import_files_directory(ui, ipc, ui->files_entries[cur].full_path);
        else mzt_ui_set_notice(ui, "Select a directory to import");
        return true;
    }
    if (strcmp(act, "show_in_file_manager") == 0) {
        const char *file = cur >= 0 && mzt_sel_contains(ui, cur) ? files_row_path(ui, st, cur) : NULL;
        for (int i = 0; file && i < ui->vis_row_count; ++i) {
            const mzt_visible_row_meta *rm = &ui->vis_rows[i];
            if (rm->global_index == cur && (rm->is_dir || rm->ext_id[0] || rm->ext_connection_id[0] ||
                                            strcmp(rm->path, file))) file = NULL;
        }
        if (!local_file_identity(file, NULL, 0)) mzt_ui_set_notice(ui, "Local file unavailable");
        else if (!show_in_file_manager(file)) mzt_ui_set_notice(ui, "File manager unavailable");
        return true;
    }
    if (strcmp(act, "find_file") == 0) {
        mzt_psb_open(ui, MZT_PSB_FILES, win);
        return true;
    }
    if (strcmp(act, "search_next") == 0) {
        if (ui->psb_open) mzt_psb_step_match(ui, st, +1);
        return true;
    }
    if (strcmp(act, "search_previous") == 0) {
        if (ui->psb_open) mzt_psb_step_match(ui, st, -1);
        return true;
    }
    return false;
}

static bool dispatch_scope_navigation(mzt_ui *ui, const char *act, mzt_ipc *ipc,
                                      const mzt_ipc_state *st, SDL_Window *win) {
    (void)win;
    if (ui == NULL || act == NULL) return false;
    if (strcmp(act, "locate_playing") == 0) {
        locate_playing(ui, ipc, st);
        return true;
    }
    if (strcmp(act, "locate_selected") == 0) {
        locate_highlight(ui, ipc, st);
        return true;
    }
    if (strcmp(act, "open_queue") == 0) {
        if (ui->view == MZT_VIEW_QUEUE) {
            int idx = (st != NULL && st->current_index >= 0) ? st->current_index : 0;
            if (ui->last_table_total_rows > 0) {
                idx = clamp_int(idx, 0, ui->last_table_total_rows - 1);
                mzt_sel_set_single(ui, idx);
                table_ensure_row_visible(ui, ipc, idx);
            }
        } else {
            mzt_ui_set_view(ui, MZT_VIEW_QUEUE);
            mzt_sel_clear(ui);
        }
        return true;
    }
    if (strcmp(act, "open_library") == 0) {
        if (ui->view == MZT_VIEW_LIBRARY) {
            ui->library_music_explorer = !ui->library_music_explorer;
            mzt_ui_persist_workspace_runtime(ui);
        } else {
            mzt_ui_set_view(ui, MZT_VIEW_LIBRARY);
        }
        mzt_sel_clear(ui);
        return true;
    }
    if (strcmp(act, "open_playlists") == 0) {
        mzt_ui_set_view(ui, MZT_VIEW_PLAYLISTS);
        mzt_sel_clear(ui);
        return true;
    }
    if (strcmp(act, "open_search") == 0) {
        if (ui->view == MZT_VIEW_SEARCH && ipc != NULL) {
            (void)mzt_ipc_search_rebuild_index(ipc);
        } else {
            mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
            mzt_sel_clear(ui);
        }
        return true;
    }
    if (strcmp(act, "open_files") == 0) {
        if (ui->view == MZT_VIEW_FILES) {
            files_toggle_side(ui, st);
        } else {
            mzt_ui_set_view(ui, MZT_VIEW_FILES);
        }
        mzt_sel_clear(ui);
        return true;
    }
    if (strcmp(act, "open_history") == 0) {
        mzt_ui_set_view(ui, MZT_VIEW_HISTORY);
        mzt_sel_clear(ui);
        return true;
    }
    if (strcmp(act, "open_extensions") == 0) {
        mzt_ui_set_view(ui, MZT_VIEW_EXTENSIONS);
        mzt_sel_clear(ui);
        return true;
    }
    return false;
}

static void select_sidebar_entry(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                                 int row, bool shift, bool ctrl) {
    const mzt_pl_sb_entry *entry = &ui->pl_sb_entries[row];
    if (entry->kind == MZT_PL_SB_OBSERVED) {
        (void)mzt_observed_select(ui, ipc, row);
        return;
    }
    if (!sidebar_entry_current(entry, st)) return;
    ui->playlist_items_focused = false;
    mzt_pl_sb_sel_click(ui, row, shift, ctrl);
    const char *snapshot = entry->kind == MZT_PL_SB_SNAPSHOT ? entry->key : NULL;
    mzt_ui_select_playlist(ui, st, entry->index, snapshot);
    mzt_sel_clear(ui);
    if (snapshot) {
        ui->library_scroll_y = 0.0;
        mzt_smooth_cancel(&ui->list_smooth);
        ui->pl_reset_scroll_on_load = false;
        ui->pl_switch_since_ms = 0.0;
        if (strcmp(snapshot, ui->live_snapshot_key_sent) != 0 &&
            mzt_ipc_fetch_queue_snapshot_tracks(ipc, snapshot, 0, 0))
            cat_copy(ui->live_snapshot_key_sent, sizeof(ui->live_snapshot_key_sent), snapshot);
    } else {
        mzt_playlist_begin_switch(ui, ipc, st, mzt_now_ms());
    }
}

static void move_sidebar(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st,
                         int direction, int steps, bool extend) {
    int row = ui->pl_sb_focus_row;
    if (row < 0 && direction < 0) row = ui->pl_sb_count;
    int target = -1;
    for (row += direction; row >= 0 && row < ui->pl_sb_count; row += direction) {
        if (mzt_pl_sb_selectable(&ui->pl_sb_entries[row]) ||
            ui->pl_sb_entries[row].kind == MZT_PL_SB_OBSERVED) target = row;
        if (--steps <= 0 && target >= 0) break;
    }
    if (target < 0) return;
    select_sidebar_entry(ui, ipc, st, target, extend, false);
    gishur_box vp;
    if (!mzt_ui_find_node_box(ui, ID_PL_SB_VIEWPORT, &vp)) return;
    int pitch = ui->layout.playlists_list_row_height >= 24 ? ui->layout.playlists_list_row_height : 32;
    double top = (double)target * pitch; /* A spacer exists only when the entire list fits. */
    mzt_smooth_cancel(&ui->pl_sb_smooth);
    if (top < ui->playlist_sidebar_scroll_y) ui->playlist_sidebar_scroll_y = top;
    if (top + pitch > ui->playlist_sidebar_scroll_y + vp.height)
        ui->playlist_sidebar_scroll_y = top + pitch - vp.height;
}

static bool dispatch_playlist_sidebar(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod,
                                       mzt_ipc *ipc, const mzt_ipc_state *st, SDL_Window *win) {
    bool shift = mod == SDL_KMOD_SHIFT;
    if (mod == SDL_KMOD_CTRL && key == SDLK_A) {
        int first = 0, last = ui->pl_sb_count - 1;
        while (first <= last && !mzt_pl_sb_selectable(&ui->pl_sb_entries[first])) ++first;
        while (last >= first && !mzt_pl_sb_selectable(&ui->pl_sb_entries[last])) --last;
        if (first <= last) {
            ui->pl_sb_sel_anchor = first;
            select_sidebar_entry(ui, ipc, st, last, true, false);
        }
        return true;
    }
    if ((mod == SDL_KMOD_CTRL && key == SDLK_D) || (!mod && key == SDLK_DELETE)) {
        confirm_sidebar_delete(ui, ipc, st, win);
        return true;
    }
    if (!mod || shift) {
        bool down = key == SDLK_J || key == SDLK_N || key == SDLK_DOWN || key == SDLK_PAGEDOWN || key == SDLK_END;
        bool up = key == SDLK_K || key == SDLK_P || key == SDLK_UP || key == SDLK_PAGEUP || key == SDLK_HOME;
        if (down || up) {
            int steps = 1;
            if (key == SDLK_HOME || key == SDLK_END) steps = ui->pl_sb_count;
            if (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN) {
                gishur_box vp;
                int pitch = ui->layout.playlists_list_row_height >= 24 ? ui->layout.playlists_list_row_height : 32;
                if (mzt_ui_find_node_box(ui, ID_PL_SB_VIEWPORT, &vp)) steps = page_step(vp.height, pitch);
            }
            move_sidebar(ui, ipc, st, down ? 1 : -1, steps, shift);
            return true;
        }
    }
    if (!mod && (key == SDLK_A || key == SDLK_INSERT))
        return mzt_ui_execute_menu_action(ui, MZT_ACT_PL_NEW, ipc, win);
    if (!mod && key == SDLK_I)
        return mzt_ui_execute_menu_action(ui, MZT_ACT_PL_IMPORT, ipc, win);
    if (!mod && key == SDLK_Z) {
        int group = 0;
        if (ui->selected_is_snapshot && st && ui->selected_playlist >= 0 &&
            (size_t)ui->selected_playlist < st->snapshot_count)
            group = mzt_snapshot_group_index(st->snapshots[ui->selected_playlist].kind);
        if (group >= 0 && group < 3) ui->saved_queue_group_open[group] = !ui->saved_queue_group_open[group];
        return true;
    }
    int row = ui->pl_sb_focus_row;
    bool current = row >= 0 && row < ui->pl_sb_count && sidebar_entry_current(&ui->pl_sb_entries[row], st);
    if (!mod && (key == SDLK_L || key == SDLK_RIGHT)) {
        if (current) {
            ui->playlist_items_focused = true;
            if (ui->focused_row < 0 && mzt_playlist_rows_current(ui, st) && ui->last_table_total_rows > 0)
                mzt_sel_set_single(ui, 0);
        }
        return true;
    }
    if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE) {
        if (!current || (mod && !(mod == SDL_KMOD_ALT && key == SDLK_SPACE))) return true;
        const mzt_pl_sb_entry *entry = &ui->pl_sb_entries[row];
        if (entry->kind == MZT_PL_SB_SNAPSHOT) {
            if (key != SDLK_SPACE) mzt_ipc_snapshot_restore(ipc, entry->key, 0);
            else if (!mod) mzt_ipc_snapshot_merge(ipc, entry->key);
        } else if (key == SDLK_SPACE) {
            mzt_ipc_playlist_enqueue(ipc, entry->playlist_id, entry->key, mod == SDL_KMOD_ALT);
        } else {
            mzt_ipc_playlist_play(ipc, entry->playlist_id, entry->key, -1);
        }
        return true;
    }
    if (!mod && current && (key == SDLK_R || key == SDLK_F2 || key == SDLK_C || key == SDLK_X))
        return mzt_ui_execute_menu_action(ui, key == SDLK_C ? MZT_ACT_PL_COMMENT :
            key == SDLK_X ? MZT_ACT_PL_EXPORT : MZT_ACT_PL_RENAME, ipc, win);
    return key == SDLK_UP || key == SDLK_DOWN || key == SDLK_PAGEUP || key == SDLK_PAGEDOWN ||
           key == SDLK_HOME || key == SDLK_END || key == SDLK_DELETE || key == SDLK_BACKSPACE;
}

static void cycle_playlist_sort(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st) {
    if (!mzt_playlist_rows_current(ui, st) || ui->row_drag_armed || ui->row_drag_active) return;
    int count = ui->selected_row_count;
    int focus = mzt_playlist_source_row(ui, st, ui->focused_row);
    int selected = mzt_playlist_source_row(ui, st, ui->selected_row);
    int anchor = mzt_playlist_source_row(ui, st, ui->selection_anchor_row);
    for (int i = 0; i < count; ++i)
        ui->selected_rows[i] = mzt_playlist_source_row(ui, st, ui->selected_rows[i]);

    ui->playlist_sort = ui->playlist_sort == MZT_PL_SAVED ? MZT_PL_NEWEST :
                        ui->playlist_sort == MZT_PL_NEWEST ? MZT_PL_OLDEST : MZT_PL_SAVED;
    mzt_sel_clear(ui);
    for (int i = 0; i < count; ++i) {
        int row = mzt_playlist_display_row(ui, st, ui->selected_rows[i]);
        if (!mzt_sel_add(ui, row)) {
            mzt_sel_clear(ui);
            mzt_ui_set_notice(ui, "Playlist selection could not be restored");
            return;
        }
    }
    ui->focused_row = mzt_playlist_display_row(ui, st, focus);
    ui->selected_row = mzt_playlist_display_row(ui, st, selected);
    ui->selection_anchor_row = mzt_playlist_display_row(ui, st, anchor);
    if (ui->focused_row >= 0) table_ensure_row_visible(ui, ipc, ui->focused_row);
    if (ui->psb_open) mzt_psb_recompute_matches(ui, st);
    mzt_ui_set_notice(ui, ui->playlist_sort == MZT_PL_NEWEST ? "Newest additions first" :
                          ui->playlist_sort == MZT_PL_OLDEST ? "Oldest additions first" : "Saved playlist order");
}

static bool dispatch_playlists_key(mzt_ui *ui, SDL_Keycode key, SDL_Keymod mod,
                                   mzt_ipc *ipc, const mzt_ipc_state *st, SDL_Window *win) {
    mod = mzt_kb_norm_mod(key, mod);
    bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
    bool alt = (mod & SDL_KMOD_ALT) != 0;
    bool shift = (mod & SDL_KMOD_SHIFT) != 0;
    if (key == SDLK_ESCAPE || (mod == SDL_KMOD_CTRL && key == SDLK_G)) {
        if (ui->psb_open) mzt_psb_close(ui, win);
        else if (ui->playlist_items_focused) mzt_sel_clear(ui);
        else mzt_pl_sb_sel_clear(ui);
        return true;
    }
    if ((!mod && key == SDLK_SLASH) || (mod == SDL_KMOD_CTRL && (key == SDLK_S || key == SDLK_F))) {
        mzt_psb_open(ui, MZT_PSB_PLAYLISTS, win);
        return true;
    }
    if (ui->observed.id[0] && !mod) {
        if (key == SDLK_X || key == SDLK_O) {
            mzt_observed_action(ui, ipc, win, key == SDLK_X ? ID_OBS_EXPORT : ID_OBS_OPEN);
            return true;
        }
        if (key == SDLK_E || key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            if (key != SDLK_E && ui->playlist_items_focused && ui->focused_row >= 0)
                (void)mzt_observed_play(ui, ipc, ui->focused_row);
            else mzt_observed_action(ui, ipc, win, key == SDLK_E ? ID_OBS_EDIT : ID_OBS_PLAY);
            return true;
        }
        if (key == SDLK_Z && !ui->playlist_items_focused) {
            const mzt_json *r = mzt_observed_record(ui, st);
            int group = r ? mzt_observed_group_index(ui, r) : -1;
            if (group >= 0) (void)mzt_observed_toggle(ui, group, ui->observed.groups[group].digest);
            return true;
        }
        if (key == SDLK_RIGHT || key == SDLK_L) {
            ui->playlist_items_focused = true;
            if (ui->focused_row < 0 && ui->last_table_total_rows) mzt_sel_set_single(ui, 0);
            return true;
        }
        if (ui->playlist_items_focused) {
            if (key == SDLK_UP || key == SDLK_K || key == SDLK_DOWN || key == SDLK_J) {
                step_table_selection(ui, ipc, key == SDLK_UP || key == SDLK_K ? -1 : 1, false);
                if (key == SDLK_DOWN || key == SDLK_J) mzt_observed_page_input(ui, ipc, 1);
                return true;
            }
            if (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN || key == SDLK_HOME || key == SDLK_END) {
                int step = key == SDLK_HOME || key == SDLK_END ? ui->last_table_total_rows : table_page_step(ui);
                move_table_selection(ui, ipc, key == SDLK_HOME || key == SDLK_PAGEUP ? -step : step, true, false);
                if (key == SDLK_END || key == SDLK_PAGEDOWN) mzt_observed_page_input(ui, ipc, 1);
                return true;
            }
            if (key == SDLK_DELETE || key == SDLK_SPACE || key == SDLK_BACKSPACE) return true;
        }
    }
    if (!alt && ctrl && key == SDLK_Z) {
        if (!mzt_ui_execute_menu_action(ui, shift ? MZT_ACT_PL_REDO : MZT_ACT_PL_UNDO, ipc, win)) {
            mzt_ui_set_notice(ui, shift ? "Playlist redo is unavailable" : "Playlist undo is unavailable");
        }
        return true;
    }
    if (!ui->playlist_items_focused) return dispatch_playlist_sidebar(ui, key, mod, ipc, st, win);
    if (!mod && (key == SDLK_H || key == SDLK_LEFT)) {
        ui->playlist_items_focused = false;
        return true;
    }
    if (!mzt_playlist_rows_current(ui, st)) {
        if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE || key == SDLK_DELETE ||
            key == SDLK_BACKSPACE || (ctrl && (key == SDLK_D || key == SDLK_W || key == SDLK_A))) {
            mzt_ui_set_notice(ui, "Playlist items are still loading");
            return true;
        }
        return false;
    }
    int cur = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
    if (!mod && (key == SDLK_RETURN || key == SDLK_KP_ENTER)) {
        if (cur >= 0 && cur < ui->last_table_total_rows) (void)play_row_in_active_view(ui, ipc, cur);
        return true;
    }
    const char *cur_path = cur >= 0 ? resolve_row_path(ui, st, cur) : NULL;
    if (mod == SDL_KMOD_CTRL && key == SDLK_U)
        return mzt_ui_execute_menu_action(ui, MZT_ACT_PL_DEDUPE, ipc, win);
    if (!alt && !ctrl && !shift && (key == SDLK_E || key == SDLK_C)) {
        if (!mzt_playlist_edits_allowed(ui, st)) return true;
        const mzt_playlist_track *item = active_playlist_track(ui, st, cur);
        const mzt_playlist_info *playlist = active_playlist(ui, st);
        if (item == NULL) return false;
        if (key == SDLK_E) mzt_dialogs_open_playlist_add(ui, playlist, item, ipc, win);
        else mzt_dialogs_open_playlist_action(ui, MZT_PLAYLIST_DIALOG_EDIT_COMMENT, playlist, item, NULL, ipc, win);
        return true;
    }

    if (alt && key == SDLK_N) { if (ui->psb_open) mzt_psb_step_match(ui, st, +1); return true; }
    if (alt && key == SDLK_P) { if (ui->psb_open) mzt_psb_step_match(ui, st, -1); return true; }
    if ((!mod || mod == SDL_KMOD_SHIFT) && (key == SDLK_J || key == SDLK_N || key == SDLK_K || key == SDLK_P)) {
        int delta = key == SDLK_J || key == SDLK_N ? 1 : -1;
        if (!shift) step_table_selection(ui, ipc, delta, false);
        else if (!ui->selected_is_snapshot && cur >= 0)
            (void)commit_playlist_move(ui, ipc, cur, 0, delta);
        return true;
    }
    if (!ctrl && !alt && (key == SDLK_LESS || key == SDLK_GREATER) && !ui->selected_is_snapshot) {
        if (cur >= 0 && ui->last_table_total_rows > 0) {
            int dst = (key == SDLK_LESS) ? 0 : ui->last_table_total_rows;
            (void)commit_playlist_move(ui, ipc, cur, dst, 0);
        }
        return true;
    }
    if (!ctrl && !alt && !shift && key == SDLK_SPACE) {
        const char **paths = NULL;
        size_t n = collect_selected_paths(ui, st, cur_path, &paths);
        if (n > 0U && ipc != NULL) {
            mzt_ipc_queue_append_paths(ipc, paths, n);
            mzt_ui_set_notice(ui, "Added playlist tracks to queue");
        }
        free((void *)paths);
        return true;
    }
    if (!ctrl && alt && key == SDLK_SPACE) {
        const char **paths = NULL;
        size_t n = collect_selected_paths(ui, st, cur_path, &paths);
        if (n > 0U && ipc != NULL) {
            mzt_ipc_queue_play_next_paths(ipc, paths, n);
            mzt_ui_set_notice(ui, "Queued playlist tracks next");
        }
        free((void *)paths);
        return true;
    }
    if (!mod && key == SDLK_A) {
        const char **paths = NULL;
        size_t n = collect_selected_paths(ui, st, cur_path, &paths);
        if (n > 0U) open_add_to_playlist_for_paths(ui, ipc, st, paths, n);
        free((void *)paths);
        return true;
    }
    if ((mod == SDL_KMOD_CTRL && key == SDLK_D) || (!mod && (key == SDLK_DELETE || key == SDLK_BACKSPACE))) {
        if (!ui->selected_is_snapshot && ui->selected_row_count > 0)
            (void)remove_selected_playlist_rows(ui, ipc, cur);
        return true;
    }
    if (mod == SDL_KMOD_CTRL && key == SDLK_W) {
        if (!ui->selected_is_snapshot && ui->selected_row_count > 0 && mzt_playlist_edits_allowed(ui, st))
            (void)cut_selected_tracks(ui, ipc, st, cur);
        return true;
    }
    if (alt && !ctrl && key == SDLK_W) {
        const int count = ui->selected_row_count ? ui->selected_row_count : 1;
        char (*paths)[512] = calloc((size_t)count, sizeof(*paths));
        mzt_playlist_add_item *items = calloc((size_t)count, sizeof(*items));
        if (!paths || !items) {
            free(paths);
            free(items);
            return true;
        }
        int copied = 0;
        for (int i = 0; i < ui->last_table_total_rows && copied < count; ++i) {
            if (ui->selected_row_count ? !mzt_sel_contains(ui, i) : i != cur) continue;
            const char *conn_id = NULL;
            const char *path = resolve_row_target(ui, st, i, &conn_id);
            if (!path || strlen(path) >= sizeof(paths[copied])) break;
            cat_copy(paths[copied], sizeof(*paths), path);
            items[copied].catalogue_row = -1;
            cat_copy(items[copied].path, sizeof(items[copied].path), path);
            if (conn_id != NULL && conn_id[0] != '\0') {
                cat_copy(items[copied].ext_connection_id, sizeof(items[copied].ext_connection_id), conn_id);
            }
            add_pl_item_enrich_from_state(&items[copied], ui, st);
            copied++;
        }
        if (copied != count) {
            free(paths);
            free(items);
            mzt_ui_set_notice(ui, "Could not copy the full selection. Clipboard unchanged.");
        } else {
            free(ui->track_clipboard);
            free(ui->track_clipboard_items);
            ui->track_clipboard = paths;
            ui->track_clipboard_items = items;
            ui->track_clipboard_count = ui->track_clipboard_cap = count;
            mzt_ui_set_notice(ui, "Copied playlist tracks");
        }
        return true;
    }
    if (!ctrl && !alt && !shift && key == SDLK_Y && !ui->selected_is_snapshot &&
        ui->track_clipboard_count > 0 && ui->track_clipboard) {
        if (!mzt_playlist_edits_allowed(ui, st)) return true;
        const int after = cur < 0 ? -1 : mzt_playlist_source_row(ui, st, cur);
        bool ok_paste = false;
        if (!((cur >= 0 && after < 0) || (cur < 0 && ui->playlist_anchor_lost))) {
            if (ui->track_clipboard_items != NULL) {
                ok_paste = mzt_ipc_playlist_insert_track_items(
                    ipc, active_playlist(ui, st), after,
                    ui->track_clipboard_items, (size_t)ui->track_clipboard_count);
            } else {
                ok_paste = mzt_ipc_playlist_insert_items(
                    ipc, active_playlist(ui, st), after,
                    ui->track_clipboard, (size_t)ui->track_clipboard_count);
            }
        }
        if (!ok_paste)
            mzt_ui_set_notice(ui, "Cannot paste here. Refresh the playlist and select a track.");
        return true;
    }
    if (!ctrl && !alt && !shift && key == SDLK_I) {
        open_selected_properties(ui, st, ipc, win);
        return true;
    }
    return false;
}

static bool release_text_drags(mzt_ui *ui) {
    bool handled = false;
    if (p6_text_input_mouse_up(&ui->search_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->ext_search_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->ext_install_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->ext_signin_text_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->ext_prefs_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->filter_artists_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->filter_albums_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->filter_tracks_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->psb_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->history_view.inline_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->history_modal.inline_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->history_view.thresh_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->history_modal.thresh_input)) handled = true;
    if (p6_text_input_mouse_up(&ui->modal_text_input)) handled = true;
    if (mzt_dialogs_handle_mouse_up(ui)) handled = true;
    return handled;
}

static bool release_scrollbar_drags(mzt_ui *ui) {
    bool handled = false;
    for (int i = 0; i < 2; ++i) {
        if (mzt_overlay_sb_mouse_up(&ui->history_view.tabs[i].sb)) handled = true;
        if (mzt_overlay_sb_mouse_up(&ui->history_modal.tabs[i].sb)) handled = true;
    }
    if (mzt_overlay_sb_mouse_up(&ui->list_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->facet_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->pl_sb_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->album_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->rs_queue_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->ext_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->add_pl_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->diff_modal_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->ext_mgr_list_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->ext_mgr_detail_sb)) handled = true;
    if (mzt_overlay_sb_mouse_up(&ui->ext_mgr_prefs_sb)) handled = true;
    for (int ci = 0; ci < ui->ext_sec_scroll_cap; ++ci) {
        if (mzt_overlay_sb_h_mouse_up(&ui->ext_sec_scroll[ci].sb)) {
            handled = true;
        }
    }
    return handled;
}

bool mzt_hover_clear(mzt_ui *ui) {
    bool redraw = ui->hover_visible;
    ui->hover_deadline_ms = 0.0;
    ui->hover_visible = false;
    ui->hover_target = false;
    ui->hover_text = NULL;
    return redraw;
}

void mzt_ui_cancel_interaction(mzt_ui *ui, SDL_Window *win) {
    if (ui == NULL) return;
    ush_drop_batch_cancel(&ui->drop);
    ui->player_focus = 0;
    (void)mzt_hover_clear(ui);
    ui->marquees.focus = (ush_focus_modality){0};
    ui->marquees.pointer = false;
    ui->marquees.touch_down = ui->marquees.tapped = false;
    ui->marquees.tap_id = 0;
    (void)release_text_drags(ui);
    (void)release_scrollbar_drags(ui);
    mzt_ui_cancel_modal_sb_drags(ui);
    mzt_ui_cancel_scrob_threshold_drag(ui, win);
    rs_queue_end_drag(ui);
    ui->seek_dragging = false;
    free(ui->queue_drag);
    ui->queue_drag = NULL;
    ui->row_drag_armed = false;
    ui->row_drag_active = false;
    ui->row_drag_src_row = -1;
    ui->row_drag_drop_row = -1;
    ui->drag_splitter = MZT_SPLIT_NONE;
    ui->drag_col_handle = -1;
    ui->drag_col_is_ext = false;
    ui->drag_col_reorder_vis = -1;
    ui->drag_col_reorder_active = false;
    ui->drag_col_reorder_is_ext = false;
    ui->drag_col_last_swap_dir = 0;
    ui->drag_tab_view = -1;
    ui->drag_tab_active = false;
    ui->drag_tab_last_swap_dir = 0;
    ui->pl_sb_press_row = -1;
    mzt_prefetch_cancel_hover(ui);
    if (win != NULL) (void)SDL_CaptureMouse(false);
    mzt_ui_sync_cursor(ui, 0);
}

static int table_drop_row(mzt_ui *ui, float x, float y) {
    gishur_box viewport = {0};
    if (!ui->has_gframe || !mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &viewport) ||
        !mzt_point_in_box(x, y, &viewport)) return -1;
    if (point_hits_skeleton_row(ui, x, y, false)) return -1;
    double scroll = ui->view == MZT_VIEW_QUEUE ? ui->queue_scroll_y : ui->library_scroll_y;
    int height = mzt_ui_current_row_height(ui);
    if (height <= 0) return -1;
    if (ui->view == MZT_VIEW_QUEUE) {
        int sep = (!ui->queue_sep_hidden && ui->queue_sep_index > 0 && ui->queue_sep_index < ui->last_table_total_rows)
            ? ui->queue_sep_index : -1;
        int vis_total = ui->last_table_total_rows + (sep > 0 ? 1 : 0);
        int vrow = clamp_int((int)llround(((double)(y - viewport.y) + scroll) / (double)height), 0, vis_total);
        int trow = (sep > 0 && vrow > sep) ? (vrow - 1) : vrow;
        return clamp_int(trow, 0, ui->last_table_total_rows);
    }
    int row = (int)llround(((double)(y - viewport.y) + scroll) / (double)height);
    return clamp_int(row, 0, ui->last_table_total_rows);
}

static bool activate_player(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, SDL_Window *win,
                            uint64_t hit_id, bool open_preferences) {
    const bool has_track = mzt_ipc_has_active_track(st);
    const bool has_transport = has_track || (st != NULL && st->queue_total > 0);
    if (hit_id == ID_PB_STOP_AFTER)
        return mzt_ui_execute_menu_action(ui, MZT_ACT_PB_STOP_AFTER_CANCEL, ipc, win);
    if (hit_id == ID_PB_FAV_BTN) {
        if (!has_track) return true;
        if (open_preferences) {
            ui->heart_menu_open = !ui->heart_menu_open &&
                menu_target(ui, MZT_OVERLAY_HEART, 0, NULL, st, false);
        } else {
            const char *cp = (st != NULL && st->current_path[0] != '\0') ? st->current_path : NULL;
            const char *cc = (st != NULL && st->current_ext_connection_id[0] != '\0') ? st->current_ext_connection_id : NULL;
            ui->track_preference = (ui->track_preference > 0) ? 0 : 1;
            mzt_ipc_prefer_track_ex(ipc, cp, cc, ui->track_preference > 0 ? "like" : "clear");
        }
        return true;
    }
    if (hit_id == ID_PB_DISLIKE_BTN) {
        if (!has_track) return true;
        const char *cp = (st != NULL && st->current_path[0] != '\0') ? st->current_path : NULL;
        const char *cc = (st != NULL && st->current_ext_connection_id[0] != '\0') ? st->current_ext_connection_id : NULL;
        ui->track_preference = 0;
        mzt_ipc_prefer_track_ex(ipc, cp, cc, "clear");
        return true;
    }
    if (hit_id == ID_BTN_PLAY) { if (has_transport) mzt_ipc_play_pause(ipc); return true; }
    if (hit_id == ID_BTN_PREV) { if (has_transport) mzt_ipc_prev(ipc); return true; }
    if (hit_id == ID_BTN_NEXT) { if (has_transport) mzt_ipc_next(ipc); return true; }
    if (hit_id == ID_BTN_SHUFFLE) { cycle_shuffle(ui, ipc, false); return true; }
    if (hit_id == ID_BTN_REPEAT) { cycle_repeat(ui, ipc, false); return true; }
    if (hit_id == ID_BTN_RADIO_IND) {
        mzt_ipc_radio_toggle(ipc, NULL, st != NULL ? st->current_path : NULL);
        return true;
    }
    if (hit_id == ID_BTN_AUTOPLAY)
        return mzt_ui_execute_menu_action(ui, MZT_ACT_PB_AUTOPLAY, ipc, win);
    if (hit_id == ID_BTN_VOL_ICON) {
        if (mzt_ui_shows_player_volume(st)) toggle_mute(ui, ipc);
        return true;
    }
    return false;
}

static bool step_player(mzt_ui *ui, const mzt_ipc_state *st, bool backwards) {
    /* Zero is the original workspace pane. Include it once in both directions. */
    uint64_t order[] = {0, ID_BTN_PREV, ID_BTN_PLAY, ID_BTN_NEXT,
                        ID_PB_FAV_BTN, ID_PB_DISLIKE_BTN, ID_SEEK_TRACK,
                        ID_PB_STOP_AFTER, ID_BTN_VOL_ICON, ID_BTN_REPEAT, ID_BTN_SHUFFLE,
                        ID_BTN_RADIO_IND, ID_BTN_AUTOPLAY};
    size_t count = 1;
    for (size_t j = 1; j < sizeof(order) / sizeof(order[0]); ++j) {
        gishur_box box;
        if (mzt_player_control_box(ui, st, order[j], &box)) order[count++] = order[j];
    }
    if (count == 1 && !ui->player_focus) return false;
    ush_key_event tab = {USH_KEY_TAB, backwards ? USH_MOD_SHIFT : 0U};
    if (!ush_focus_trap_step(tab, order, count, ui->player_focus, &ui->player_focus)) return false;
    ush_focus_modality_on_key(&ui->marquees.focus);
    return true;
}

static bool player_key(mzt_ui *ui, mzt_ipc *ipc, const mzt_ipc_state *st, SDL_Window *win,
                       const SDL_KeyboardEvent *ev) {
    SDL_Keycode key = ev->key;
    SDL_Keymod mods = mzt_kb_norm_mod(key, ev->mod);
    if (key == SDLK_TAB && (mods == SDL_KMOD_NONE || mods == SDL_KMOD_SHIFT))
        return step_player(ui, st, mods == SDL_KMOD_SHIFT);
    if (mods != SDL_KMOD_NONE) return false;
    bool activate = key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE;
    if (activate) ui->player_activation = key;
    uint64_t id = ui->player_focus;
    gishur_box box;
    if (key == SDLK_ESCAPE || !mzt_player_control_box(ui, st, id, &box)) {
        ui->player_focus = 0;
        ush_focus_modality_on_key(&ui->marquees.focus);
        return true;
    }
    if (activate) {
        if (!ev->repeat) (void)activate_player(ui, ipc, st, win, id, false);
        return true;
    }
    if (id != ID_SEEK_TRACK) return false;
    double elapsed = mzt_ipc_interpolated_elapsed_sec(st, mzt_now_ms());
    if (!isfinite(elapsed)) return true;
    switch (key) {
    case SDLK_LEFT: case SDLK_DOWN: elapsed -= 5; break;
    case SDLK_RIGHT: case SDLK_UP: elapsed += 5; break;
    case SDLK_HOME: elapsed = 0; break;
    case SDLK_END: elapsed = st->duration_sec; break;
    default: return false;
    }
    elapsed = fmax(0, fmin(st->duration_sec, elapsed));
    mzt_ipc_seek_ms(ipc, (int64_t)llround(elapsed * 1000.0));
    return true;
}

static bool handle_event(mzt_ui *ui, const SDL_Event *ev, mzt_ipc *ipc, SDL_Window *win,
                         uint64_t overlay) {
    bool contained = overlay != 0U || mzt_has_any_overlay(ui);
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    if (ev->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        mzt_ui_cancel_scrob_threshold_drag(ui, win);
        if (ui->active_sheet == MZT_SHEET_AUTH && ui->ext_mgr_prefs_open &&
            ui->ext_mgr_prefs_focus_field >= 0 && ui->ext_prefs_input.focused) {
            (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, false);
        }
    }
    if (ui->row_drag_armed && (contained || ev->type == SDL_EVENT_WINDOW_FOCUS_LOST ||
        ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev->type == SDL_EVENT_KEY_DOWN)) {
        ui->row_drag_armed = ui->row_drag_active = false;
        free(ui->queue_drag);
        ui->queue_drag = NULL;
        if (ev->type == SDL_EVENT_KEY_DOWN && ev->key.key == SDLK_ESCAPE) return true;
    }
    if (!contained) mzt_rs_queue_sync(ui, st);

    switch (ev->type) {
    case SDL_EVENT_MOUSE_MOTION: {
        float mx = ev->motion.x;
        float my = ev->motion.y;
        ui->mouse_x = mx;
        ui->mouse_y = my;

        if (ui->files_drag_scroll > 0) {
            if (contained || ui->view != MZT_VIEW_FILES) ui->files_drag_scroll = 0;
            else files_scrollbar_drag(ui, mx, my);
            return true;
        }

        /* 0. Active p6_text_input drag selection */
        {
            uint32_t ti_style = STYLE_SMALL;
            gishur_box ti_tb = {0};
            p6_text_input *active_ti = mzt_active_text_input(ui, &ti_style, &ti_tb);
            if (active_ti != NULL && ti_tb.width > 1.0f) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, ti_style);
                if (p6_text_input_mouse_move(active_ti, mx - ti_tb.x, ti_tb.width, &geom)) {
                    mzt_ui_sync_cursor(ui, 3);
                    return true;
                }
            }
        }

        const bool lmb_held = (ev->motion.state & SDL_BUTTON_LMASK) != 0U;

        if (ui->rs_queue_drag_row >= 0) {
            if (!lmb_held || !mzt_rs_queue_focused(ui) || mzt_has_any_overlay(ui)) {
                rs_queue_end_drag(ui);
            } else if (!ui->rs_queue_drag_active && fabsf(my - ui->rs_queue_drag_start_y) > 5.0f) {
                ui->rs_queue_drag_active = true;
                ui->rs_queue_dragged_click = true;
                ui->rs_queue_drag_ms = mzt_now_ms();
                mzt_smooth_cancel(&ui->rs_queue_smooth);
            }
            if (ui->rs_queue_drag_active) {
                (void)mzt_rs_queue_drag_tick(ui, mzt_now_ms());
                return true;
            }
        }

        if (overlay == MZT_OVERLAY_DIALOG_COMBO ||
            (ui->dlg.active != MZT_DLG_NONE && overlay == (uint64_t)(MZT_OVERLAY_DIALOG_BASE + ui->dlg.active))) {
            if (mzt_dialogs_handle_mouse_move(ui, mx, my, lmb_held)) return true;
        } else if (ui->dlg.sb.dragging) {
            ui->dlg.sb.dragging = false;
            ui->dlg.sb.hovered = false;
        }

        mzt_history_pane *history = mzt_ui_active_history_pane(ui);
        if (history != NULL && (overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_SCROBBLING || !contained)) {
            if (mzt_ui_handle_scrob_threshold_motion(ui, st, win, mx, lmb_held)) return true;
            mzt_history_scroll *scroll = &history->tabs[mzt_ui_active_history_subtab(ui)];
            bool redraw = false;
            if (mzt_overlay_sb_mouse_move(&scroll->sb, &scroll->smooth, &scroll->y, mx, my, lmb_held, &redraw) ||
                redraw) return true;
        }

        /* 0a. Active Seek bar drag scrubbing (tracks horizontally even outside bar height) */
        if (ui->seek_dragging && ui->has_last_seek_box && ui->last_seek_box.width > 1.0f) {
            double frac = (double)(mx - ui->last_seek_box.x) / (double)ui->last_seek_box.width;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            ui->seek_drag_ratio = frac;
            return true;
        }

        /* 0b. Active row drag-to-reorder in Queue or user Playlists */
        if (ui->row_drag_armed) {
            if (!ui->row_drag_active && fabsf(my - ui->row_drag_start_y) > 5.0f) {
                ui->row_drag_active = true;
            }
            if (ui->row_drag_active) ui->row_drag_drop_row = table_drop_row(ui, mx, my);
            return true;
        }

        /* 1. Active OverlayScrollBar thumb drag */
        {
            bool sb_redraw = false;
            const bool no_overlay = !mzt_has_any_overlay(ui);
            if (ui->list_sb.dragging) {
                if (!lmb_held || !no_overlay) {
                    ui->list_sb.dragging = false;
                    ui->list_sb.hovered = false;
                } else {
                    double *ref = mzt_table_scroll_ref(ui);
                    (void)mzt_overlay_sb_mouse_move(&ui->list_sb, &ui->list_smooth, ref, mx, my, true, &sb_redraw);
                    if (ui->view == MZT_VIEW_QUEUE) queue_motion(ui, ipc, false, ev->motion.yrel, 0.0);
                    else if (ui->view == MZT_VIEW_PLAYLISTS) mzt_observed_page_input(ui, ipc, ev->motion.yrel);
                    if (ui->view == MZT_VIEW_QUEUE) maybe_fetch_queue_slice(ui, ipc);
                    return true;
                }
            }
            if (ui->facet_sb.dragging) {
                if (!lmb_held || !no_overlay) {
                    ui->facet_sb.dragging = false;
                    ui->facet_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->facet_sb, &ui->facet_smooth, &ui->facet_scroll_y, mx, my, true, &sb_redraw);
                    return true;
                }
            }
            if (ui->pl_sb_sb.dragging) {
                if (!lmb_held || !no_overlay) {
                    ui->pl_sb_sb.dragging = false;
                    ui->pl_sb_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->pl_sb_sb, &ui->pl_sb_smooth,
                                                    &ui->playlist_sidebar_scroll_y, mx, my, true, &sb_redraw);
                    return true;
                }
            }
            if (ui->album_sb.dragging) {
                if (!lmb_held || !no_overlay) {
                    ui->album_sb.dragging = false;
                    ui->album_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->album_sb, &ui->album_smooth, &ui->album_scroll_y, mx, my, true, &sb_redraw);
                    return true;
                }
            }
            if (ui->rs_queue_sb.dragging) {
                if (!lmb_held || !no_overlay) {
                    ui->rs_queue_sb.dragging = false;
                    ui->rs_queue_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->rs_queue_sb, &ui->rs_queue_smooth, &ui->rs_queue_scroll_y, mx, my, true, &sb_redraw);
                    queue_motion(ui, ipc, true, ev->motion.yrel, 0.0);
                    maybe_fetch_queue_slice(ui, ipc);
                    return true;
                }
            }
            if (ui->ext_sb.dragging) {
                if (!lmb_held || !no_overlay) {
                    ui->ext_sb.dragging = false;
                    ui->ext_sb.hovered = false;
                } else {
                    double old_y = ui->ext_scroll_y;
                    (void)mzt_overlay_sb_mouse_move(&ui->ext_sb, &ui->ext_smooth, &ui->ext_scroll_y, mx, my, true, &sb_redraw);
                    double dy = ui->ext_scroll_y - old_y;
                    mzt_ext_page_input(ui, ipc, -1, dy ? dy : ev->motion.yrel, false);
                    return true;
                }
            }
            if (ui->add_pl_sb.dragging) {
                if (!lmb_held || overlay != MZT_OVERLAY_MODAL_BASE + MZT_MODAL_ADD_TO_PLAYLIST) {
                    ui->add_pl_sb.dragging = false;
                    ui->add_pl_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->add_pl_sb, &ui->add_pl_smooth, &ui->add_pl_scroll_y, mx, my, true, &sb_redraw);
                    return true;
                }
            }
            if (ui->diff_modal_sb.dragging) {
                if (!lmb_held || (overlay != MZT_OVERLAY_MODAL_BASE + MZT_MODAL_QUEUE_DIFF &&
                                  overlay != MZT_OVERLAY_QUEUE_DIFF)) {
                    ui->diff_modal_sb.dragging = false;
                    ui->diff_modal_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->diff_modal_sb, &ui->diff_modal_smooth, &ui->diff_modal_scroll_y, mx, my, true, &sb_redraw);
                    return true;
                }
            }
            if (ui->ext_mgr_list_sb.dragging) {
                if (!lmb_held || overlay != MZT_OVERLAY_SHEET_BASE + MZT_SHEET_AUTH) {
                    ui->ext_mgr_list_sb.dragging = false;
                    ui->ext_mgr_list_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->ext_mgr_list_sb, &ui->ext_mgr_list_smooth,
                                                    &ui->ext_mgr_list_scroll_y, mx, my, true, &sb_redraw);
                    return true;
                }
            }
            if (ui->ext_mgr_detail_sb.dragging) {
                if (!lmb_held || overlay != MZT_OVERLAY_SHEET_BASE + MZT_SHEET_AUTH) {
                    ui->ext_mgr_detail_sb.dragging = false;
                    ui->ext_mgr_detail_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->ext_mgr_detail_sb, &ui->ext_mgr_detail_smooth,
                                                    &ui->ext_mgr_detail_scroll_y, mx, my, true, &sb_redraw);
                    return true;
                }
            }
            if (ui->ext_mgr_prefs_sb.dragging) {
                if (!lmb_held || overlay != MZT_OVERLAY_SHEET_BASE + MZT_SHEET_AUTH || !ui->ext_mgr_prefs_open) {
                    ui->ext_mgr_prefs_sb.dragging = false;
                    ui->ext_mgr_prefs_sb.hovered = false;
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->ext_mgr_prefs_sb, &ui->ext_mgr_prefs_smooth,
                                                    &ui->ext_mgr_prefs_scroll_y, mx, my, true, &sb_redraw);
                    return true;
                }
            }
            for (int ci = 0; ci < ui->ext_sec_scroll_cap; ++ci) {
                if (ui->ext_sec_scroll[ci].sb.dragging) {
                    if (!lmb_held || !no_overlay || ui->view != MZT_VIEW_EXTENSIONS) {
                        ui->ext_sec_scroll[ci].sb.dragging = false;
                        ui->ext_sec_scroll[ci].sb.hovered = false;
                    } else {
                        double old_x = ui->ext_sec_scroll[ci].x;
                        (void)mzt_overlay_sb_h_mouse_move(&ui->ext_sec_scroll[ci].sb, &ui->ext_sec_scroll[ci].smooth,
                                                          &ui->ext_sec_scroll[ci].x, mx, my, true, &sb_redraw);
                        double dx = ui->ext_sec_scroll[ci].x - old_x;
                        mzt_ext_page_input(ui, ipc, ci, dx ? dx : ev->motion.xrel, false);
                        return true;
                    }
                }
            }

            /* Update hover expansion state for all active overlay scrollbars (vertical + horizontal carousels). */
            double *list_ref = mzt_table_scroll_ref(ui);
            if (!mzt_has_any_overlay(ui)) {
                (void)mzt_overlay_sb_mouse_move(&ui->list_sb, &ui->list_smooth, list_ref, mx, my, false, &sb_redraw);
                (void)mzt_overlay_sb_mouse_move(&ui->facet_sb, &ui->facet_smooth, &ui->facet_scroll_y, mx, my, false, &sb_redraw);
                (void)mzt_overlay_sb_mouse_move(&ui->pl_sb_sb, &ui->pl_sb_smooth, &ui->playlist_sidebar_scroll_y, mx, my, false, &sb_redraw);
                (void)mzt_overlay_sb_mouse_move(&ui->album_sb, &ui->album_smooth, &ui->album_scroll_y, mx, my, false, &sb_redraw);
                (void)mzt_overlay_sb_mouse_move(&ui->rs_queue_sb, &ui->rs_queue_smooth, &ui->rs_queue_scroll_y, mx, my, false, &sb_redraw);
                if (ui->view == MZT_VIEW_EXTENSIONS) {
                    (void)mzt_overlay_sb_mouse_move(&ui->ext_sb, &ui->ext_smooth, &ui->ext_scroll_y, mx, my, false, &sb_redraw);
                    for (int ci = 0; ci < ui->ext_sec_scroll_cap; ++ci) {
                        if (ui->ext_sec_scroll[ci].sb.last_max_scroll > 0.5) {
                            (void)mzt_overlay_sb_h_mouse_move(&ui->ext_sec_scroll[ci].sb, &ui->ext_sec_scroll[ci].smooth,
                                                              &ui->ext_sec_scroll[ci].x, mx, my, false, &sb_redraw);
                        }
                    }
                }
            } else if (overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_ADD_TO_PLAYLIST) {
                (void)mzt_overlay_sb_mouse_move(&ui->add_pl_sb, &ui->add_pl_smooth, &ui->add_pl_scroll_y, mx, my, false, &sb_redraw);
            } else if (overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_QUEUE_DIFF || overlay == MZT_OVERLAY_QUEUE_DIFF) {
                (void)mzt_overlay_sb_mouse_move(&ui->diff_modal_sb, &ui->diff_modal_smooth, &ui->diff_modal_scroll_y, mx, my, false, &sb_redraw);
            } else if (overlay == MZT_OVERLAY_SHEET_BASE + MZT_SHEET_AUTH) {
                (void)mzt_overlay_sb_mouse_move(&ui->ext_mgr_list_sb, &ui->ext_mgr_list_smooth,
                                                &ui->ext_mgr_list_scroll_y, mx, my, false, &sb_redraw);
                if (ui->ext_mgr_prefs_open) {
                    (void)mzt_overlay_sb_mouse_move(&ui->ext_mgr_prefs_sb, &ui->ext_mgr_prefs_smooth,
                                                    &ui->ext_mgr_prefs_scroll_y, mx, my, false, &sb_redraw);
                } else {
                    (void)mzt_overlay_sb_mouse_move(&ui->ext_mgr_detail_sb, &ui->ext_mgr_detail_smooth,
                                                    &ui->ext_mgr_detail_scroll_y, mx, my, false, &sb_redraw);
                }
            }
            (void)sb_redraw;
        }

        /* 2. Active splitter drag */
        if (ui->drag_splitter != MZT_SPLIT_NONE) {
            update_splitter_drag(ui, mx, my);
            mzt_ui_sync_cursor(ui, splitter_is_horizontal_bar(ui->drag_splitter) ? 2 : 1);
            return true;
        }

        /* 3. Active NeighborColumnResizer trade drag (1:1 from drag-start solved snapshot) */
        if (ui->drag_col_handle >= 0) {
            mzt_col_table *ctbl = ui->drag_col_is_ext
                ? &ui->layout.ext_track_cols
                : mzt_ui_col_table_for_view(ui, ui->view);
            if (ctbl != NULL) {
                *ctbl = ui->drag_col_start_table;
                mzt_col_solved tmp_solved = ui->drag_col_start_solved;
                (void)mzt_columns_trade_resize(ctbl, &tmp_solved,
                                               ui->drag_col_handle, mx - ui->drag_col_start_x);
            }
            mzt_ui_sync_cursor(ui, 1);
            return true;
        }

        /* 4. Active column header drag-to-reorder with hysteresis */
        if (ui->drag_col_reorder_vis >= 0) {
            if (!ui->drag_col_reorder_active && fabsf(mx - ui->drag_col_reorder_start_x) > 8.0f) {
                ui->drag_col_reorder_active = true;
                if (ui->drag_col_reorder_is_ext) {
                    /* Revert the speculative click-to-sort toggle once a real reorder drag starts. */
                    ui->ext_sort_col = ui->ext_sort_prev_col;
                    ui->ext_sort_desc = ui->ext_sort_prev_desc;
                }
            }
            if (ui->drag_col_reorder_active) {
                mzt_col_table *ctbl = ui->drag_col_reorder_is_ext
                    ? &ui->layout.ext_track_cols
                    : mzt_ui_col_table_for_view(ui, ui->view);
                int vis_cnt = ui->drag_col_reorder_is_ext ? ui->last_solved_cols.count : ui->active_col_count;
                int idx = ui->drag_col_reorder_vis;
                bool allow_left = (ui->drag_col_last_swap_dir != 1) || (mx <= ui->drag_col_last_swap_x - 14.0f);
                bool allow_right = (ui->drag_col_last_swap_dir != -1) || (mx >= ui->drag_col_last_swap_x + 14.0f);
                if (ctbl != NULL && idx > 0 && allow_left &&
                    mx < ui->last_col_x[idx - 1] + ui->last_col_w[idx - 1] * 0.35f) {
                    int ta = ui->last_solved_cols.col_indices[idx];
                    int tb = ui->last_solved_cols.col_indices[idx - 1];
                    if (mzt_col_table_swap(ctbl, ta, tb)) {
                        ui->last_solved_cols.col_indices[idx] = tb;
                        ui->last_solved_cols.col_indices[idx - 1] = ta;
                        float wa = ui->last_col_w[idx];
                        float wb = ui->last_col_w[idx - 1];
                        ui->last_col_w[idx - 1] = wa;
                        ui->last_col_w[idx] = wb;
                        ui->last_col_x[idx] = ui->last_col_x[idx - 1] + wa + 6.0f;
                        ui->drag_col_reorder_vis = idx - 1;
                        ui->drag_col_last_swap_x = mx;
                        ui->drag_col_last_swap_dir = -1;
                    }
                } else if (ctbl != NULL && idx + 1 < vis_cnt && allow_right &&
                           mx > ui->last_col_x[idx + 1] + ui->last_col_w[idx + 1] * 0.65f) {
                    int ta = ui->last_solved_cols.col_indices[idx];
                    int tb = ui->last_solved_cols.col_indices[idx + 1];
                    if (mzt_col_table_swap(ctbl, ta, tb)) {
                        ui->last_solved_cols.col_indices[idx] = tb;
                        ui->last_solved_cols.col_indices[idx + 1] = ta;
                        float wa = ui->last_col_w[idx];
                        float wb = ui->last_col_w[idx + 1];
                        ui->last_col_w[idx] = wb;
                        ui->last_col_w[idx + 1] = wa;
                        ui->last_col_x[idx + 1] = ui->last_col_x[idx] + wb + 6.0f;
                        ui->drag_col_reorder_vis = idx + 1;
                        ui->drag_col_last_swap_x = mx;
                        ui->drag_col_last_swap_dir = 1;
                    }
                }
            }
            return true;
        }

        /* 5. Active nav tab drag-to-reorder with adjacent-neighbor far-half hysteresis */
        if (ui->drag_tab_view >= 0) {
            if (!ui->drag_tab_active && fabsf(mx - ui->drag_tab_start_x) > 8.0f) {
                ui->drag_tab_active = true;
            }
            if (ui->drag_tab_active && ui->has_gframe) {
                int pos = -1;
                for (int i = 0; i < MZT_NAV_TAB_COUNT; ++i) {
                    if ((int)ui->layout.tab_order[i] == ui->drag_tab_view) { pos = i; break; }
                }
                gishur_box cur_b = {0};
                if (pos >= 0 && mzt_find_box(&ui->last_gframe, (uint64_t)(ID_NAV_TAB_BASE + ui->drag_tab_view), &cur_b)) {
                    int prev_i = -1;
                    for (int i = pos - 1; i >= 0; --i) {
                        if (ui->layout.tab_visible[(int)ui->layout.tab_order[i]]) { prev_i = i; break; }
                    }
                    int next_i = -1;
                    for (int i = pos + 1; i < MZT_NAV_TAB_COUNT; ++i) {
                        if (ui->layout.tab_visible[(int)ui->layout.tab_order[i]]) { next_i = i; break; }
                    }
                    bool allow_left = (ui->drag_tab_last_swap_dir != 1) || (mx <= ui->drag_tab_last_swap_x - 14.0f);
                    bool allow_right = (ui->drag_tab_last_swap_dir != -1) || (mx >= ui->drag_tab_last_swap_x + 14.0f);
                    bool swapped = false;
                    if (prev_i >= 0 && allow_left) {
                        gishur_box pb = {0};
                        mzt_view pv = ui->layout.tab_order[prev_i];
                        if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_NAV_TAB_BASE + (int)pv), &pb) &&
                            pb.x < cur_b.x && mx < pb.x + pb.width * 0.35f) {
                            if (mzt_layout_swap_tabs(&ui->layout, pos, prev_i)) {
                                ui->drag_tab_last_swap_x = mx;
                                ui->drag_tab_last_swap_dir = -1;
                                swapped = true;
                            }
                        }
                    }
                    if (!swapped && next_i >= 0 && allow_right) {
                        gishur_box nb = {0};
                        mzt_view nv = ui->layout.tab_order[next_i];
                        if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_NAV_TAB_BASE + (int)nv), &nb) &&
                            nb.x > cur_b.x && mx > nb.x + nb.width * 0.65f) {
                            if (mzt_layout_swap_tabs(&ui->layout, pos, next_i)) {
                                ui->drag_tab_last_swap_x = mx;
                                ui->drag_tab_last_swap_dir = 1;
                            }
                        }
                    }
                }
            }
            return true;
        }

        /* 6. Hover cursor & handle tracking (suppressed when any overlay is open, except text prompt input) */
        ui->hover_splitter = MZT_SPLIT_NONE;
        ui->hover_col_handle = -1;
        int want_cursor = 0;
        if ((ui->active_modal == MZT_MODAL_TEXT_PROMPT &&
             mzt_point_in_popup(mx, my, &ui->popup_prompt_input_rect)) ||
            (ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST &&
             mzt_point_in_popup(mx, my, &ui->popup_add_pl_search_rect) &&
             !mzt_point_in_popup(mx, my, &ui->popup_add_pl_search_clear_rect))) {
            want_cursor = 3;
        } else if (ui->active_modal == MZT_MODAL_SCROBBLING && history != NULL &&
                   history->thresh_field != MZT_THRESH_NONE && history->thresh_input.focused &&
                   mzt_point_in_box(mx, my, &history->thresh_input_box)) {
            want_cursor = 3;
        } else if (!mzt_has_any_overlay(ui) && ui->has_gframe) {
            mzt_splitter_id hs = hit_splitter_at(ui, mx, my);
            if (hs != MZT_SPLIT_NONE) {
                ui->hover_splitter = hs;
                want_cursor = splitter_is_horizontal_bar(hs) ? 2 : 1;
            } else if (ui->view == MZT_VIEW_EXTENSIONS) {
                for (int zi = 0; zi < ui->ext_hdr_zone_count; ++zi) {
                    const mzt_ext_hdr_zone *hz = &ui->ext_hdr_zones[zi];
                    if (mzt_point_in_box(mx, my, &hz->rect)) {
                        int hh = mzt_columns_hit_handle(hz->col_x, hz->col_w, hz->solved.count, mx);
                        if (hh >= 0) {
                            ui->hover_col_handle = hh;
                            want_cursor = 1;
                        }
                        break;
                    }
                }
            } else if (mzt_ui_is_col_table_responsive_view(ui->view)) {
                gishur_box thb = {0};
                bool in_hdr = false;
                if (ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 0) {
                    thb = ui->last_hist_hdr_box;
                    in_hdr = mzt_point_in_box(mx, my, &thb);
                } else if (mzt_find_box(&ui->last_gframe, ID_TABLE_HEADER, &thb)) {
                    in_hdr = mzt_point_in_box(mx, my, &thb);
                }
                if (in_hdr) {
                    int hh = mzt_columns_hit_handle(ui->last_col_x, ui->last_col_w,
                                                    ui->active_col_count, mx);
                    if (hh >= 0) {
                        ui->hover_col_handle = hh;
                        want_cursor = 1;
                    }
                }
            }
            if (want_cursor == 0) {
                if (history != NULL && history->thresh_field != MZT_THRESH_NONE && history->thresh_input.focused &&
                    mzt_point_in_box(mx, my, &history->thresh_input_box)) {
                    want_cursor = 3;
                } else if (ui->view == MZT_VIEW_EXTENSIONS &&
                           ui->ext_search_clear_box.width > 0.0f &&
                           mzt_point_in_box(mx, my, &ui->ext_search_clear_box)) {
                    want_cursor = 0;
                } else if (ui->view == MZT_VIEW_EXTENSIONS &&
                           ui->ext_search_pill_box.width > 34.0f &&
                           mzt_point_in_box(mx, my, &ui->ext_search_pill_box)) {
                    want_cursor = 3;
                } else {
                    uint64_t hover_id = 0ULL;
                    if (mzt_ui_hit_test_node(ui, mx, my, &hover_id, NULL) &&
                        (hover_id == ID_SEARCH_BOX ||
                         (hover_id == ID_EXT_SEARCH_BOX && ui->ext_search_pill_box.width > 34.0f) ||
                         hover_id == ID_AS_FILTER_BOX || hover_id == ID_ALBUM_FILTER_BOX ||
                         hover_id == ID_TRACK_FILTER_BOX)) {
                        want_cursor = 3;
                    }
                }
            }
        }
        mzt_ui_sync_cursor(ui, want_cursor);

        /* Context menu hover tracking: preserve previously hovered actionable item across
         * dividers/headers/padding while inside ctx_menu.rect; clear only when leaving rect. */
        if (ui->ctx_menu.open) {
            if (!ui->context_keyboard) mzt_ctx_menu_update_hover(ui, mx, my);
            return true;
        }

        /* Hover-across menu switching while a top menu dropdown or compact picker is open */
        if (ui->menu_cursor.owner == 0 && ui->active_sheet == MZT_SHEET_NONE && ui->compact_menu_open &&
            ui->popup_compact_picker_rect.visible &&
            mzt_point_in_popup(mx, my, &ui->popup_compact_picker_rect)) {
            int row = (int)floorf((my - (ui->popup_compact_picker_rect.y + 4.0f) + (float)ui->popup_scroll[MZT_POPUP_SCROLL_COMPACT_MENU].y) / 24.0f);
            if (row >= 0 && row < 10) {
                ui->compact_picker_hover = row;
                ui->open_menu_idx = row;
            }
        } else if (ui->menu_cursor.owner == 0 && ui->active_sheet == MZT_SHEET_NONE && ui->open_menu_idx >= 0 &&
                   !ui->menu_compact_menu && ui->has_gframe) {
            for (int i = 0; i < 10; ++i) {
                gishur_box mb = {0};
                if (mzt_find_box(&ui->last_gframe, (uint64_t)(ID_MENU_ITEM_BASE + i), &mb) &&
                    mzt_point_in_box(mx, my, &mb)) {
                    ui->open_menu_idx = i;
                    break;
                }
            }
        }
        /* Hover-to-open vertical volume slider popover (blocked while other overlays are open) */
        {
            if ((!contained || overlay == MZT_OVERLAY_VOLUME) && !lmb_held && ui->has_gframe) {
                gishur_box vb = {0};
                if (!mzt_ui_shows_player_volume(st)) {
                    ui->volume_popover_open = false;
                } else if (mzt_find_box(&ui->last_gframe, ID_BTN_VOL_ICON, &vb)) {
                    bool on_btn = mzt_point_in_box(mx, my, &vb);
                    bool on_pop = ui->volume_popover_open && mzt_point_in_popup(mx, my, &ui->popup_vol_rect);
                    if (on_btn) ui->volume_popover_open = true;
                    else if (ui->volume_popover_open && !on_pop) {
                        bool in_bridge = (mx >= vb.x - 4.0f && mx <= vb.x + vb.width + 4.0f &&
                                          my >= vb.y && my <= vb.y + vb.height + 8.0f);
                        if (!in_bridge) ui->volume_popover_open = false;
                    }
                }
            }
        }
        return true;
    }

    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (ev->button.button == SDL_BUTTON_LEFT && ui->files_drag_scroll > 0) {
            ui->files_drag_scroll = 0;
            return true;
        }
        if (ev->button.button == SDL_BUTTON_LEFT &&
            (!contained || overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_SCROBBLING) &&
            mzt_ui_handle_scrob_threshold_mouse_up(ui, ipc, win)) {
            return true;
        }
        if (contained) {
            if (ev->button.button == SDL_BUTTON_LEFT) {
                (void)release_text_drags(ui);
                (void)release_scrollbar_drags(ui);
            }
            return true;
        }

        if (ev->button.button != SDL_BUTTON_LEFT) return false;
        if (ui->rs_queue_drag_row >= 0) {
            int row = ui->rs_queue_drag_row;
            if (ui->rs_queue_drag_active) {
                ui->mouse_x = ev->button.x;
                ui->mouse_y = ev->button.y;
                (void)mzt_rs_queue_drag_tick(ui, mzt_now_ms());
                if (ui->rs_queue_drop_row >= 0 && mzt_point_in_box(ui->mouse_x, ui->mouse_y, &ui->rs_queue_vp)) {
                    rs_queue_start_action(ui, ipc, win, CTX_Q_MOVE_TOP, -1, ui->rs_queue_drop_row);
                }
            } else if (mzt_rs_queue_focused(ui) && !mzt_has_any_overlay(ui)) {
                rs_queue_select(ui, row, USH_MOD_NONE);
            }
            rs_queue_end_drag(ui);
            return true;
        }
        bool handled = false;

        handled = release_text_drags(ui);

        if (ui->seek_dragging) {
            ui->seek_dragging = false;
            double dur = (st != NULL && st->duration_sec > 0.0) ? st->duration_sec : 0.0;
            if (dur <= 0.0) {
                const mzt_cat_track *act = mzt_resolve_active_track(ui, st);
                if (act != NULL && act->duration_sec > 0.0) dur = act->duration_sec;
            }
            if (dur > 0.0) {
                mzt_ipc_seek_ms(ipc, (int64_t)llround(dur * ui->seek_drag_ratio * 1000.0));
            }
            handled = true;
        }
        if (ui->row_drag_armed) {
            bool active = ui->row_drag_active;
            mzt_view dv = ui->row_drag_view;
            int src = ui->row_drag_src_row;
            int drop = ui->row_drag_drop_row;
            ui->row_drag_armed = false;
            ui->row_drag_active = false;
            ui->row_drag_src_row = -1;
            ui->row_drag_drop_row = -1;
            int released = table_drop_row(ui, ev->button.x, ev->button.y);
            if (ui->view == dv && src >= 0 && released >= 0 && (!active || released == drop)) {
                if (!active) {
                    mzt_sel_set_single(ui, src);
                } else if (dv == MZT_VIEW_QUEUE) {
                    queue_move_selection(ui, ipc, CTX_NONE, drop);
                } else if (dv == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot) {
                    (void)commit_playlist_row_reorder(ui, ipc, src, drop);
                }
            }
            free(ui->queue_drag);
            ui->queue_drag = NULL;
            handled = true;
        }

        if (release_scrollbar_drags(ui)) handled = true;

        if (ui->drag_splitter != MZT_SPLIT_NONE) {
            commit_splitter_drag(ui);
            mzt_ui_sync_cursor(ui, 0);
            handled = true;
        }
        if (ui->drag_col_handle >= 0) {
            ui->drag_col_handle = -1;
            ui->drag_col_is_ext = false;
            mzt_ui_sync_cursor(ui, 0);
            mzt_ui_persist_workspace_runtime(ui);
            handled = true;
        }
        if (ui->drag_col_reorder_vis >= 0) {
            int clicked_vis = ui->drag_col_reorder_vis;
            bool moved = ui->drag_col_reorder_active;
            bool was_ext = ui->drag_col_reorder_is_ext;
            ui->drag_col_reorder_vis = -1;
            ui->drag_col_reorder_is_ext = false;
            ui->drag_col_reorder_active = false;
            ui->drag_col_last_swap_dir = 0;
            if (moved) {
                mzt_ui_persist_workspace_runtime(ui);
            } else if (was_ext) {
                /* Extensions header click-to-sort already applied on mouse-down. */
            } else if (ui->view == MZT_VIEW_LIBRARY && clicked_vis >= 0 && clicked_vis < ui->active_col_count) {
                /* Click without drag on TrackTable header toggles column sorting (skipping Art column). */
                int ck = ui->active_cols[clicked_vis].col_kind;
                if (ck != MZT_CK_COVER) {
                    if (ui->track_sort_col == ck) {
                        if (!ui->track_sort_desc) ui->track_sort_desc = true;
                        else { ui->track_sort_col = -1; ui->track_sort_desc = false; }
                    } else {
                        ui->track_sort_col = ck;
                        ui->track_sort_desc = false;
                    }
                    ui->cat_cache_valid = false;
                    ui->live_lib_init_requested = false;
                    ui->library_scroll_y = 0.0;
                }
            }
            handled = true;
        }
        if (ui->pl_sb_press_row >= 0) {
            int press_row = ui->pl_sb_press_row;
            bool press_shift = ui->pl_sb_press_shift;
            bool press_ctrl = ui->pl_sb_press_ctrl;
            ui->pl_sb_press_row = -1;
            if (ui->view == MZT_VIEW_PLAYLISTS && press_row < ui->pl_sb_count && ui->has_gframe) {
                uint64_t up_hit = 0ULL;
                gishur_rect up_rect = {0};
                if (mzt_ui_hit_test_node(ui, ev->button.x, ev->button.y, &up_hit, &up_rect) &&
                    up_hit >= ID_PL_SB_ROW_BASE &&
                    up_hit < ID_PL_SB_ROW_BASE + (uint64_t)ui->vis_pl_sb_count) {
                    int slot = (int)(up_hit - ID_PL_SB_ROW_BASE);
                    int eidx = ui->vis_pl_sb_indices[slot];
                    if (eidx == press_row) {
                        select_sidebar_entry(ui, ipc, st, eidx, press_shift, press_ctrl);
                    }
                }
            }
            handled = true;
        }
        if (ui->drag_tab_view >= 0) {
            int tv_i = ui->drag_tab_view;
            bool moved = ui->drag_tab_active;
            ui->drag_tab_view = -1;
            ui->drag_tab_active = false;
            ui->drag_tab_last_swap_dir = 0;
            if (moved) {
                mzt_ui_persist_workspace_runtime(ui);
            } else {
                mzt_ui_activate_tab(ui, st, win, (mzt_view)tv_i);
            }
            handled = true;
        }
        return handled;
    }

    case SDL_EVENT_MOUSE_WHEEL: {
        SDL_Keymod mod = SDL_GetModState();
        bool ctrl = (mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
        bool shift = (mod & SDL_KMOD_SHIFT) != 0;
        float wx = ev->wheel.x;
        float wy = ev->wheel.y;
        bool is_precise = (fabsf(wy - roundf(wy)) > 0.01f) || (fabsf(wx - roundf(wx)) > 0.01f);
        if (ui->view == MZT_VIEW_EXTENSIONS && !ctrl && !mzt_has_any_overlay(ui)) {
            int csec = mzt_ext_carousel_at(ui, ev->wheel.mouse_x, ev->wheel.mouse_y);
            if (csec >= 0 && (fabsf(wx) > 0.01f || (shift && fabsf(wy) > 0.01f))) {
                double dx = mzt_wheel_delta_px(fabsf(wx) > 0.01f ? wx : -wy, is_precise);
                mzt_ext_carousel_scroll_by(ui, csec, dx, is_precise, mzt_now_ms());
                mzt_ext_page_input(ui, ipc, csec, dx, false);
                return true;
            }
        }
        if (ui->view == MZT_VIEW_FILES && ui->layout.files_layout == MZT_FILES_LAYOUT_COLUMNS && !ctrl &&
            !mzt_has_any_overlay(ui) && (fabsf(wx) > 0.01f || (shift && fabsf(wy) > 0.01f)) &&
            files_pane_wheel(ui, ev->wheel.mouse_x, ev->wheel.mouse_y,
                             mzt_wheel_delta_px(fabsf(wx) > 0.01f ? wx : -wy, is_precise), 0.0)) return true;
        return handle_wheel(ui, ev->wheel.mouse_x, ev->wheel.mouse_y, wy, ctrl, is_precise, ipc, overlay);
    }

    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        float mx = ev->button.x;
        float my = ev->button.y;
        ui->mouse_x = mx;
        ui->mouse_y = my;

        if (contained && ev->button.button != SDL_BUTTON_LEFT) {
            if (ev->button.button == SDL_BUTTON_RIGHT && overlay == MZT_OVERLAY_VOLUME) {
                ui->volume_popover_open = false;
            }
            return true;
        }

        /* Right-click handling: direct Reset on Repeat/Shuffle, toggle Volume, or open anchored Context Menu */
        if (ev->button.button == SDL_BUTTON_RIGHT) {
            if (ui->active_sheet != MZT_SHEET_NONE || ui->dlg.active != MZT_DLG_NONE ||
                ui->active_modal != MZT_MODAL_NONE || ui->diff_modal_open || !ui->has_gframe) {
                return false;
            }
            uint64_t rhit = 0ULL;
            if (mzt_ui_hit_test_node(ui, mx, my, &rhit, NULL)) {
                if (rhit == ID_BTN_REPEAT) { mzt_close_all_popups(ui); cycle_repeat(ui, ipc, true); return true; }
                if (rhit == ID_BTN_SHUFFLE) { mzt_close_all_popups(ui); cycle_shuffle(ui, ipc, true); return true; }
                if (rhit == ID_BTN_VOL_ICON && mzt_ui_shows_player_volume(st)) {
                    ui->volume_popover_open = !ui->volume_popover_open;
                    return true;
                }
            }
            return open_context(ui, mx, my, ipc, win);
        }

        if (ev->button.button == SDL_BUTTON_X1 || ev->button.button == SDL_BUTTON_X2) {
            bool forward = ev->button.button == SDL_BUTTON_X2;
            if (ui->view == MZT_VIEW_EXTENSIONS) {
                mzt_ext_visit_step(ui, ipc, st, forward);
                return true;
            }
            if (ui->view == MZT_VIEW_FILES) {
                files_navigate_history(ui, st, forward);
                return true;
            }
            return false;
        }

        if (ev->button.button != SDL_BUTTON_LEFT) return false;

        if (ui->active_sheet != MZT_SHEET_NONE) {
            (void)handle_sheet_pointer_down(ui, mx, my, ipc, win);
            return true;
        }
        if (ui->dlg.active != MZT_DLG_NONE) {
            if (ui->dlg.active == MZT_DLG_CONFIRM_ACTION &&
                mzt_confirm_is_final(ui->dlg.confirm_action) && ev->button.clicks > 1) return true;
            (void)mzt_dialogs_handle_pointer_down(ui, mx, my, ipc, win);
            return true;
        }
        if (handle_floating_popups_click(ui, mx, my, ev->button.clicks, ipc, win)) return true;
        if (contained && mzt_has_any_overlay(ui)) return true;
        if (!ui->has_gframe) return false;

        /* Library floating corner icon buttons (checked before underlying scrollbars/rows) */
        if (ui->view == MZT_VIEW_LIBRARY) {
            if (ui->last_as_corner_box.width > 1.0f && mzt_point_in_box(mx, my, &ui->last_as_corner_box)) {
                bool was = ui->group_by_dropdown_open;
                mzt_close_all_popups(ui);
                ui->group_by_dropdown_open = !was;
                ui->lib_focus_panel = MZT_LP_ARTISTS;
                ui->lib_last_panel = 0;
                return true;
            }
            if (ui->last_album_corner_box.width > 1.0f && mzt_point_in_box(mx, my, &ui->last_album_corner_box)) {
                bool was = ui->album_sort_dropdown_open;
                mzt_close_all_popups(ui);
                ui->album_sort_dropdown_open = !was;
                ui->lib_focus_panel = MZT_LP_ALBUMS;
                ui->lib_last_panel = 1;
                return true;
            }
            if (!ui->library_music_explorer && ui->last_track_corner_box.width > 1.0f &&
                mzt_point_in_box(mx, my, &ui->last_track_corner_box)) {
                bool was = ui->track_cols_popover_open;
                mzt_close_all_popups(ui);
                ui->track_cols_popover_open = !was;
                ui->lib_focus_panel = MZT_LP_TRACKS;
                ui->lib_last_panel = 2;
                return true;
            }
        }

        /* On-demand bottom PanelSearchBar hit targets */
        if (ui->psb_open && ui->last_psb_bar_box.width > 1.0f &&
            mzt_point_in_box(mx, my, &ui->last_psb_bar_box)) {
            if (ui->last_psb_close_box.width > 1.0f && mzt_point_in_box(mx, my, &ui->last_psb_close_box)) {
                mzt_psb_close(ui, win);
                return true;
            }
            if (ui->last_psb_prev_box.width > 1.0f && mzt_point_in_box(mx, my, &ui->last_psb_prev_box)) {
                if (ui->psb_match_count > 0) mzt_psb_step_match(ui, st, -1);
                return true;
            }
            if (ui->last_psb_next_box.width > 1.0f && mzt_point_in_box(mx, my, &ui->last_psb_next_box)) {
                if (ui->psb_match_count > 0) mzt_psb_step_match(ui, st, +1);
                return true;
            }
            mzt_blur_all_text_inputs(ui);
            p6_text_input_set_focused(&ui->psb_input, true, (uint64_t)mzt_now_ms());
            if (ui->last_psb_text_box.width > 1.0f) {
                bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                (void)p6_text_input_mouse_down(&ui->psb_input, mx - ui->last_psb_text_box.x,
                                               ui->last_psb_text_box.width, shift,
                                               (uint64_t)mzt_now_ms(), &geom);
            }
            mzt_sync_text_input_mode(ui, win);
            return true;
        }

        /* Full-window History & Scrobblers view shares the exact same hit targets as MZT_MODAL_SCROBBLING */
        if (ui->view == MZT_VIEW_HISTORY) {
            mzt_history_scroll *scroll = &ui->history_view.tabs[ui->history_subtab];
            if (mzt_overlay_sb_mouse_down(&scroll->sb, &scroll->smooth, &scroll->y, mx, my)) return true;
            const mzt_hist_hit *hh = mzt_hist_hit_at(ui, mx, my);
            if (hh != NULL) {
                (void)mzt_ui_handle_history_hit(ui, hh, st, ipc, win);
                return true;
            }
            if (ui->history_view.inline_row >= 0 && !mzt_point_in_box(mx, my, &ui->history_view.inline_box)) {
                mzt_ui_commit_scrob_inline(ui, ipc, win);
            }
            if (ui->history_view.thresh_field != MZT_THRESH_NONE &&
                !mzt_point_in_box(mx, my, &ui->history_view.thresh_box)) {
                mzt_ui_commit_scrob_threshold(ui, ipc, win);
            }
        }

        if (mzt_point_in_box(mx, my, &ui->output_warning_box) && ui->output_warning_box.width > 0.0f) {
            mzt_dialogs_open(ui, MZT_DLG_PLAYBACK_PROFILE, ipc, win);
            return true;
        }
        if (ui->dsd_drawn_id != 0ULL && st != NULL && mzt_dsd_seconds(st, mzt_now_ms()) > 0) {
            bool take = mzt_point_in_box(mx, my, &ui->dsd_accept_box);
            if (take || mzt_point_in_box(mx, my, &ui->dsd_decline_box)) {
                (void)mzt_ipc_resolve_dsd_prompt(ipc, ui->dsd_drawn_id, take);
                return true;
            }
        }
        if (st != NULL) {
            for (unsigned i = 1U; i < MZT_READ_SCOPE_COUNT; ++i) {
                if (ui->read_retry_boxes[i].width <= 0.0f) continue;
                if (mzt_point_in_box(mx, my, &ui->read_retry_boxes[i])) {
                    if (mzt_ipc_retry_read(ipc, (mzt_read_scope)i)) {
                        ui->read_dismissed[i] = st->read_failures[i].failed_request;
                    }
                    return true;
                }
                if (mzt_point_in_box(mx, my, &ui->read_dismiss_boxes[i])) {
                    ui->read_dismissed[i] = st->read_failures[i].failed_request;
                    return true;
                }
            }
        }

        if (st && ui->report_warning_box.width > 0 && mzt_point_in_box(mx, my, &ui->report_warning_box)) {
            for (size_t i = 0; i < st->extension_count; ++i) {
                if (strcmp(st->extensions[i].id, ui->report_warning_id)) continue;
                ui->ext_mgr_selected = (int)i;
                ui->ext_mgr_detail_scroll_y = 0.0;
                mzt_smooth_cancel(&ui->ext_mgr_detail_smooth);
                mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                p6_password_set_focused(&ui->auth_password, false);
                mzt_sync_text_input_mode(ui, win);
                break;
            }
            return true;
        }
        /* PlayerBar clickable StopAfter indicator & NavBar Extension Attention pill */
        if (ui->last_pb_stop_after_box.width > 1.0f &&
            mzt_point_in_box(mx, my, &ui->last_pb_stop_after_box)) {
            return mzt_ui_execute_menu_action(ui, MZT_ACT_PB_STOP_AFTER_CANCEL, ipc, win);
        }
        if (ui->last_nav_ext_attn_box.width > 1.0f &&
            mzt_point_in_box(mx, my, &ui->last_nav_ext_attn_box)) {
            if (st != NULL && ui->nav_ext_attn_id[0] != '\0') {
                for (size_t ei = 0U; ei < st->extension_count; ++ei) {
                    if (strcmp(st->extensions[ei].id, ui->nav_ext_attn_id) == 0) {
                        ui->ext_mgr_selected = (int)ei;
                        break;
                    }
                }
            }
            mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
            return true;
        }

        /* Extension Radio tuner chips and dismiss action. */
        if (ui->view == MZT_VIEW_QUEUE && ui->last_tuner_bar_box.width > 1.0f &&
            mzt_point_in_box(mx, my, &ui->last_tuner_bar_box)) {
            if (ui->last_tuner_close_box.width > 1.0f && mzt_point_in_box(mx, my, &ui->last_tuner_close_box)) {
                (void)mzt_ipc_radio_tuner_dismiss(ipc);
                return true;
            }
            for (int ci = 0; ci < ui->tuner_chip_box_count; ++ci) {
                if (mzt_point_in_box(mx, my, &ui->tuner_chip_boxes[ci])) {
                    (void)mzt_ipc_radio_tuner_toggle_chip(ipc, ci);
                    return true;
                }
            }
            return true;
        }

        /* RightSidebar TrackInfoPanel clickable Artist / Album / File links & Queue Load more */
        bool rs_ap_act = ui->last_rs_autoplay_action_box.width > 0 &&
                         mzt_point_in_box(mx, my, &ui->last_rs_autoplay_action_box);
        if (rs_ap_act || (ui->last_queue_autoplay_action_box.width > 0 &&
                          mzt_point_in_box(mx, my, &ui->last_queue_autoplay_action_box))) {
            if (mzt_queue_autoplay_is_pinned(st)) {
                if (ipc != NULL) mzt_ipc_queue_set_autoplay_source(ipc, "auto");
                mzt_ui_set_notice(ui, "Autoplay source: Automatic");
            } else {
                mzt_ctx_menu_begin(ui, mx, my);
                mzt_ctx_menu_add_header(ui, "Autoplay source");
                populate_autoplay_source_menu(ui, st);
            }
            return true;
        }
        bool rs_radio_retry_hit = ui->last_rs_radio_retry_box.width > 0 &&
                                  mzt_point_in_box(mx, my, &ui->last_rs_radio_retry_box);
        if (rs_radio_retry_hit ||
            (ui->last_queue_radio_retry_box.width > 0 &&
             mzt_point_in_box(mx, my, &ui->last_queue_radio_retry_box))) {
            int64_t expected_id = rs_radio_retry_hit
                ? ui->last_rs_radio_retry_req_id
                : ui->last_queue_radio_retry_req_id;
            if (expected_id > 0) {
                (void)queue_retry_failed_radio(ui, ipc, st, expected_id);
            }
            return true;
        }
        bool rs_more_hit = ui->last_rs_load_more_box.width > 0 && mzt_point_in_box(mx, my, &ui->last_rs_load_more_box);
        if (rs_more_hit || (ui->last_queue_load_more_box.width > 0 && mzt_point_in_box(mx, my, &ui->last_queue_load_more_box))) {
            queue_intent(ui, ipc, rs_more_hit, USH_PAGING_MANUAL, 0.0);
            return true;
        }
        if (mzt_ipc_has_active_track(st) && ui->rs_info_track_gen == st->current_track_gen &&
            mzt_right_sidebar_active(&ui->layout, ui->view) && ui->layout.show_right_track_info) {
            mzt_active_track_labels labels = mzt_get_active_track_labels(st);
            const mzt_track_navigation *nav = &ui->rs_info_navigation;
            for (int field = 1; field <= 2; ++field) {
                if (!ui->rs_info_link_valid[field] ||
                    !mzt_point_in_box(mx, my, &ui->rs_info_link_boxes[field])) continue;
                const bool album = field == 2;
                const mzt_entity_link *link = album ? &nav->album : &nav->artist;
                if (link->key[0] != '\0') {
                    (void)mzt_ipc_open_track_entity(ipc, st->current_occurrence_id, album, link);
                } else if (nav->local_library) {
                    if (album) navigate_to_album(ui, labels.artist, playing_album_artist(st), labels.album,
                                                 nav->source.album);
                    else navigate_to_artist(ui, labels.artist);
                }
                return true;
            }
            if (ui->rs_info_link_valid[5] && mzt_point_in_box(mx, my, &ui->rs_info_link_boxes[5])) {
                open_containing_dir(ui, st, st->current_path);
                return true;
            }
        }

        /* Files bottom key hint bar dismiss button */
        if (ui->view == MZT_VIEW_FILES && ui->kb.explorer_show_hints &&
            ui->last_files_hint_close_box.width > 1.0f &&
            mzt_point_in_box(mx, my, &ui->last_files_hint_close_box)) {
            ui->kb.explorer_show_hints = false;
            mzt_ui_save_keybinds(ui);
            return true;
        }

        /* Check Splitter handle drag BEFORE OverlayScrollBar so scrollbar ghost zones never steal splitter grabs */
        mzt_splitter_id hit_sp = hit_splitter_at(ui, mx, my);
        if (hit_sp != MZT_SPLIT_NONE) {
            begin_splitter_drag(ui, hit_sp, mx, my);
            mzt_ui_sync_cursor(ui, splitter_is_horizontal_bar(hit_sp) ? 2 : 1);
            return true;
        }

        if (files_click(ui, ipc, st, win, mx, my, ev->button.clicks)) return true;

        /* Check OverlayScrollBar thumb drag or track click-jump */
        {
            double *list_ref = mzt_table_scroll_ref(ui);
            double list_before = *list_ref, rs_before = ui->rs_queue_scroll_y;
            if (mzt_overlay_sb_mouse_down(&ui->list_sb, &ui->list_smooth, list_ref, mx, my)) {
                if (ui->view == MZT_VIEW_QUEUE) queue_motion(ui, ipc, false, *list_ref - list_before, 0.0);
                else if (ui->view == MZT_VIEW_PLAYLISTS) mzt_observed_page_input(ui, ipc, *list_ref - list_before);
                if (ui->view == MZT_VIEW_QUEUE) maybe_fetch_queue_slice(ui, ipc);
                return true;
            }
            if (mzt_overlay_sb_mouse_down(&ui->facet_sb, &ui->facet_smooth, &ui->facet_scroll_y, mx, my)) {
                return true;
            }
            if (mzt_overlay_sb_mouse_down(&ui->pl_sb_sb, &ui->pl_sb_smooth, &ui->playlist_sidebar_scroll_y, mx, my)) {
                return true;
            }
            if (mzt_overlay_sb_mouse_down(&ui->album_sb, &ui->album_smooth, &ui->album_scroll_y, mx, my)) {
                return true;
            }
            if (mzt_overlay_sb_mouse_down(&ui->rs_queue_sb, &ui->rs_queue_smooth, &ui->rs_queue_scroll_y, mx, my)) {
                queue_motion(ui, ipc, true, ui->rs_queue_scroll_y - rs_before, 0.0);
                ui->lib_focus_panel = MZT_LP_QUEUE;
                mzt_blur_all_text_inputs(ui);
                mzt_sync_text_input_mode(ui, win);
                maybe_fetch_queue_slice(ui, ipc);
                return true;
            }
            double ext_before = ui->ext_scroll_y;
            if (ui->view == MZT_VIEW_EXTENSIONS &&
                mzt_overlay_sb_mouse_down(&ui->ext_sb, &ui->ext_smooth, &ui->ext_scroll_y, mx, my)) {
                mzt_ext_page_input(ui, ipc, -1, ui->ext_scroll_y - ext_before, false);
                return true;
            }
            if (ui->view == MZT_VIEW_EXTENSIONS && ui->ext_sec_scroll != NULL) {
                gishur_box evp = {0};
                bool in_evp = !ui->has_gframe || !mzt_find_box(&ui->last_gframe, ID_LIST_VIEWPORT, &evp) ||
                              mzt_point_in_box(mx, my, &evp);
                if (in_evp) {
                    for (int ci = 0; ci < ui->ext_sec_scroll_cap; ++ci) {
                        double old_x = ui->ext_sec_scroll[ci].x;
                        if (mzt_overlay_sb_h_mouse_down(&ui->ext_sec_scroll[ci].sb, &ui->ext_sec_scroll[ci].smooth,
                                                        &ui->ext_sec_scroll[ci].x, mx, my)) {
                            mzt_ext_page_input(ui, ipc, ci, ui->ext_sec_scroll[ci].x - old_x, false);
                            return true;
                        }
                    }
                }
            }
        }

        /* Check Table Header handle resize or column reorder (ALL track tables including Extensions & History) */
        if (ui->view == MZT_VIEW_EXTENSIONS) {
            for (int zi = 0; zi < ui->ext_hdr_zone_count; ++zi) {
                const mzt_ext_hdr_zone *hz = &ui->ext_hdr_zones[zi];
                if (!mzt_point_in_box(mx, my, &hz->rect)) continue;
                int hh = mzt_columns_hit_handle(hz->col_x, hz->col_w, hz->solved.count, mx);
                if (hh >= 0) {
                    ui->drag_col_handle = hh;
                    ui->drag_col_is_ext = true;
                    ui->drag_col_start_x = mx;
                    ui->drag_col_start_table = ui->layout.ext_track_cols;
                    ui->drag_col_start_solved = hz->solved;
                    mzt_ui_sync_cursor(ui, 1);
                    return true;
                }
                for (int c = 0; c < hz->solved.count; ++c) {
                    if (mx >= hz->col_x[c] && mx <= hz->col_x[c] + hz->col_w[c]) {
                        ui->ext_sort_prev_col = ui->ext_sort_col;
                        ui->ext_sort_prev_desc = ui->ext_sort_desc;
                        int tidx = hz->solved.col_indices[c];
                        if (tidx >= 0 && tidx < ui->layout.ext_track_cols.count) {
                            int ck = (int)ui->layout.ext_track_cols.cols[tidx].kind;
                            if (ck != MZT_CK_COVER) {
                                if (ui->ext_sort_col == ck) {
                                    if (!ui->ext_sort_desc) ui->ext_sort_desc = true;
                                    else { ui->ext_sort_col = -1; ui->ext_sort_desc = false; }
                                } else {
                                    ui->ext_sort_col = ck;
                                    ui->ext_sort_desc = false;
                                }
                            }
                        }
                        ui->drag_col_reorder_vis = c;
                        ui->drag_col_reorder_is_ext = true;
                        ui->drag_col_reorder_start_x = mx;
                        ui->drag_col_reorder_active = false;
                        ui->drag_col_last_swap_dir = 0;
                        ui->last_solved_cols = hz->solved;
                        for (int k = 0; k < hz->solved.count && k < MAX_ACTIVE_COLS; ++k) {
                            ui->last_col_x[k] = hz->col_x[k];
                            ui->last_col_w[k] = hz->col_w[k];
                        }
                        return true;
                    }
                }
                break;
            }
        } else if (mzt_ui_is_col_table_responsive_view(ui->view)) {
            gishur_box thb = {0};
            bool in_hdr = false;
            if (ui->view == MZT_VIEW_HISTORY && ui->history_subtab == 0) {
                thb = ui->last_hist_hdr_box;
                in_hdr = mzt_point_in_box(mx, my, &thb);
            } else if (mzt_find_box(&ui->last_gframe, ID_TABLE_HEADER, &thb)) {
                in_hdr = mzt_point_in_box(mx, my, &thb);
            }
            mzt_col_table *ctbl = mzt_ui_col_table_for_view(ui, ui->view);
            if (in_hdr && ctbl != NULL) {
                int hh = mzt_columns_hit_handle(ui->last_col_x, ui->last_col_w, ui->active_col_count, mx);
                if (hh >= 0) {
                    ui->drag_col_handle = hh;
                    ui->drag_col_is_ext = false;
                    ui->drag_col_start_x = mx;
                    ui->drag_col_start_table = *ctbl;
                    ui->drag_col_start_solved = ui->last_solved_cols;
                    mzt_ui_sync_cursor(ui, 1);
                    return true;
                }
                for (int c = 0; c < ui->active_col_count; ++c) {
                    if (mx >= ui->last_col_x[c] && mx <= ui->last_col_x[c] + ui->last_col_w[c]) {
                        ui->drag_col_reorder_vis = c;
                        ui->drag_col_reorder_is_ext = false;
                        ui->drag_col_reorder_start_x = mx;
                        ui->drag_col_reorder_active = false;
                        ui->drag_col_last_swap_dir = 0;
                        return true;
                    }
                }
            }
        }

        uint64_t hit_id = 0ULL;
        gishur_rect hit_rect = {0};
        bool have_hit = mzt_ui_hit_test_node(ui, mx, my, &hit_id, &hit_rect);
        if (ui->view == MZT_VIEW_EXTENSIONS) {
            if (ui->ext_search_clear_box.width > 0.0f &&
                mzt_point_in_box(mx, my, &ui->ext_search_clear_box)) {
                hit_id = ID_EXT_SEARCH_CLEAR;
                hit_rect = (gishur_rect){ui->ext_search_clear_box.x, ui->ext_search_clear_box.y,
                                         ui->ext_search_clear_box.width, ui->ext_search_clear_box.height};
                have_hit = true;
            } else if (ui->ext_search_pill_box.width > 0.0f &&
                       mzt_point_in_box(mx, my, &ui->ext_search_pill_box)) {
                hit_id = ID_EXT_SEARCH_BOX;
                hit_rect = (gishur_rect){ui->ext_search_pill_box.x, ui->ext_search_pill_box.y,
                                         ui->ext_search_pill_box.width, ui->ext_search_pill_box.height};
                have_hit = true;
            }
        }
        if (!have_hit) {
            if (p6_text_input_text(&ui->ext_search_input)[0] == '\0') ui->ext_search_open = false;
            set_search_focus(ui, false, win);
            set_ext_search_focus(ui, false, win);
            set_lib_filter_focus(ui, -1, win);
            return false;
        }

        if (hit_id == ID_SEARCH_FUZZY_BTN) {
            ui->live_search_fuzzy = !ui->live_search_fuzzy;
            ui->live_search_dirty = false;
            const char *sq = p6_text_input_text(&ui->search_input);
            (void)mzt_str_assign(&ui->live_search_sent, sq);
            ui->live_search_fuzzy_sent = ui->live_search_fuzzy;
            ui->live_search_req_off = 0;
            mzt_sel_clear(ui);
            ui->search_scroll_y = 0.0;
            mzt_ipc_search_v2(ipc, sq, ui->live_search_fuzzy, 0, 200);
            mzt_ui_set_notice(ui, ui->live_search_fuzzy ? "Search mode: Fuzzy" : "Search mode: Exact");
            return true;
        }
        if (hit_id == ID_SEARCH_CLEAR) {
            (void)p6_text_input_clear(&ui->search_input);
            ui->live_search_dirty = false;
            (void)mzt_str_assign(&ui->live_search_sent, "");
            ui->live_search_req_off = 0;
            mzt_sel_clear(ui);
            ui->search_scroll_y = 0.0;
            if (ui->view == MZT_VIEW_SEARCH) {
                mzt_ipc_search_v2(ipc, "", ui->live_search_fuzzy, 0, 200);
            }
            set_search_focus(ui, true, win);
            return true;
        }
        if (hit_id == ID_SEARCH_BOX) {
            set_search_focus(ui, true, win);
            gishur_box tb = ui->last_search_text_box;
            if (tb.width <= 1.0f) {
                tb = (gishur_box){hit_rect.x + 8.0f, hit_rect.y, hit_rect.width - 16.0f, hit_rect.height,
                                  gishur_attach_idx_invalid(), 0U};
            }
            bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            (void)p6_text_input_mouse_down(&ui->search_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (hit_id == ID_EXT_SEARCH_BOX) {
            bool was_collapsed = (ui->ext_search_anim_t < 0.08f && !ui->ext_search_open &&
                                  !ui->ext_search_input.focused &&
                                  p6_text_input_text(&ui->ext_search_input)[0] == '\0');
            set_ext_search_focus(ui, true, win);
            if (!was_collapsed) {
                gishur_box tb = ui->last_ext_search_text_box;
                if (tb.width <= 1.0f) {
                    tb = (gishur_box){hit_rect.x + 26.0f, hit_rect.y, fmaxf(4.0f, hit_rect.width - 36.0f),
                                      hit_rect.height, gishur_attach_idx_invalid(), 0U};
                }
                bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                (void)p6_text_input_mouse_down(&ui->ext_search_input, mx - tb.x, tb.width, shift,
                                               (uint64_t)mzt_now_ms(), &geom);
                mzt_sync_text_input_mode(ui, win);
            }
            return true;
        }
        if (hit_id == ID_AS_FILTER_CLEAR) {
            (void)p6_text_input_clear(&ui->filter_artists_input);
            ui->lib_filter_dirty = true;
            ui->lib_filter_dirty_ms = 0.0;
            ui->cat_cache_valid = false;
            ui->facet_scroll_y = 0.0;
            set_lib_filter_focus(ui, 0, win);
            return true;
        }
        if (hit_id == ID_AS_FILTER_BOX) {
            set_lib_filter_focus(ui, 0, win);
            gishur_box tb = ui->last_filter_text_box[0];
            if (tb.width <= 1.0f) {
                tb = (gishur_box){hit_rect.x + 5.0f, hit_rect.y, hit_rect.width - 10.0f, hit_rect.height,
                                  gishur_attach_idx_invalid(), 0U};
            }
            bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
            (void)p6_text_input_mouse_down(&ui->filter_artists_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (hit_id == ID_ALBUM_FILTER_CLEAR) {
            (void)p6_text_input_clear(&ui->filter_albums_input);
            ui->lib_filter_dirty = true;
            ui->lib_filter_dirty_ms = 0.0;
            ui->cat_cache_valid = false;
            ui->album_scroll_y = 0.0;
            set_lib_filter_focus(ui, 1, win);
            return true;
        }
        if (hit_id == ID_ALBUM_FILTER_BOX) {
            set_lib_filter_focus(ui, 1, win);
            gishur_box tb = ui->last_filter_text_box[1];
            if (tb.width <= 1.0f) {
                tb = (gishur_box){hit_rect.x + 6.0f, hit_rect.y, hit_rect.width - 12.0f, hit_rect.height,
                                  gishur_attach_idx_invalid(), 0U};
            }
            bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
            (void)p6_text_input_mouse_down(&ui->filter_albums_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if (hit_id == ID_TRACK_FILTER_CLEAR) {
            (void)p6_text_input_clear(&ui->filter_tracks_input);
            ui->lib_filter_dirty = true;
            ui->lib_filter_dirty_ms = 0.0;
            ui->cat_cache_valid = false;
            ui->library_scroll_y = 0.0;
            set_lib_filter_focus(ui, 2, win);
            return true;
        }
        if (hit_id == ID_TRACK_FILTER_BOX) {
            set_lib_filter_focus(ui, 2, win);
            gishur_box tb = ui->last_filter_text_box[2];
            if (tb.width <= 1.0f) {
                tb = (gishur_box){hit_rect.x + 6.0f, hit_rect.y, hit_rect.width - 12.0f, hit_rect.height,
                                  gishur_attach_idx_invalid(), 0U};
            }
            bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
            (void)p6_text_input_mouse_down(&ui->filter_tracks_input, mx - tb.x, tb.width, shift,
                                           (uint64_t)mzt_now_ms(), &geom);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        {
            gishur_box subhdr_b = {0};
            bool in_ext_subhdr = (ui->view == MZT_VIEW_EXTENSIONS &&
                                  mzt_find_box_ui(ui, &ui->last_gframe, ID_EXT_SUBHDR, &subhdr_b) &&
                                  mzt_point_in_box(mx, my, &subhdr_b));
            if (!in_ext_subhdr && p6_text_input_text(&ui->ext_search_input)[0] == '\0') {
                ui->ext_search_open = false;
            }
        }
        mzt_blur_all_text_inputs(ui);
        mzt_sync_text_input_mode(ui, win);

        /* Library Group By & Album Sort header controls */
        if (hit_id == ID_AS_GROUP_BTN) {
            bool was_open = ui->group_by_dropdown_open;
            mzt_close_all_popups(ui);
            ui->group_by_dropdown_open = !was_open;
            ui->lib_last_panel = 0;
            return true;
        }
        if (hit_id == ID_ALBUM_SORT_BTN) {
            bool was_open = ui->album_sort_dropdown_open;
            mzt_close_all_popups(ui);
            ui->album_sort_dropdown_open = !was_open;
            ui->lib_last_panel = 1;
            return true;
        }
        if (hit_id == ID_ALBUM_SORT_DIR_BTN) {
            ui->layout.albums_sort_desc = !ui->layout.albums_sort_desc;
            ui->cat_cache_valid = false;
            ui->album_scroll_y = 0.0;
            ui->lib_last_panel = 1;
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }

        /* Interactive 10-menu top bar (or compact Menu picker button) */
        if (hit_id >= ID_MENU_ITEM_BASE && hit_id < ID_MENU_ITEM_BASE + 10U) {
            if (ui->menu_compact_menu) {
                bool was_open = ui->compact_menu_open;
                mzt_close_all_popups(ui);
                ui->compact_menu_open = !was_open;
            } else {
                int i = (int)(hit_id - ID_MENU_ITEM_BASE);
                mzt_close_all_popups(ui);
                ui->open_menu_idx = i;
            }
            return true;
        }

        /* NavigationBar tabs (arm drag-to-reorder + mouse-down prefetch head start; activation on release) */
        if (hit_id >= ID_NAV_TAB_BASE && hit_id < ID_NAV_TAB_BASE + MZT_NAV_TAB_COUNT) {
            mzt_view target = (mzt_view)(hit_id - ID_NAV_TAB_BASE);
            if (target == MZT_VIEW_EXTENSIONS && mx >= hit_rect.x + hit_rect.width - 22.0f) {
                ui->ext_dropdown_open = !ui->ext_dropdown_open;
                return true;
            }
            if (ev->button.which != SDL_TOUCH_MOUSEID) {
                mzt_prefetch_kind pkind = MZT_PREFETCH_NONE;
                if (target == MZT_VIEW_PLAYLISTS) pkind = MZT_PREFETCH_NAV_PLAYLISTS;
                else if (target == MZT_VIEW_HISTORY) pkind = MZT_PREFETCH_NAV_HISTORY;
                else if (target == MZT_VIEW_FILES) pkind = MZT_PREFETCH_NAV_FILES;
                else if (target == MZT_VIEW_EXTENSIONS) pkind = MZT_PREFETCH_NAV_EXTENSIONS;
                if (pkind != MZT_PREFETCH_NONE) {
                    mzt_prefetch_head_start(ui, ipc, pkind, 0, NULL, mzt_now_ms());
                }
            }
            ui->drag_tab_view = (int)target;
            ui->drag_tab_start_x = mx;
            ui->drag_tab_active = false;
            ui->drag_tab_last_swap_dir = 0;
            return true;
        }

        /* PlayerBar controls */
        if (hit_id == ID_STATUS_LAYOUT) {
            mzt_settings_open(ui, win);
            return true;
        }
        if (activate_player(ui, ipc, st, win, hit_id, mx >= hit_rect.x + 28.0f)) return true;
        if (hit_id == ID_PB_RATING_STRIP) {
            if (!mzt_ipc_has_active_track(st)) return true;
            int half_step = (int)floorf((mx - (hit_rect.x + 5.0f)) / 9.0f) + 1;
            if (half_step < 1) half_step = 1;
            if (half_step > 10) half_step = 10;
            if (st == NULL || st->conn != MZT_CONN_CONNECTED) {
                const mzt_cat_track *act = mzt_resolve_active_track(ui, st);
                if (act != NULL) cat_set_rating(&ui->catalog, act->title, half_step * 10);
            }
            const char *cp = (st != NULL && st->current_path[0] != '\0') ? st->current_path : NULL;
            const char *cc = (st != NULL && st->current_ext_connection_id[0] != '\0') ? st->current_ext_connection_id : NULL;
            mzt_ipc_rate_track_ex(ipc, cp, cc, half_step * 10, false);
            return true;
        }
        if (hit_id == ID_SEEK_TRACK && hit_rect.width > 1.0f) {
            if (!mzt_ipc_has_active_track(st)) return true;
            double frac = (double)(mx - hit_rect.x) / (double)hit_rect.width;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            ui->seek_dragging = true;
            ui->seek_drag_ratio = frac;
            return true;
        }

        /* Queue & RightSidebar controls */
        if (hit_id == ID_CHK_LIVE_MIRROR) {
            ui->queue_live_mirror = !ui->queue_live_mirror;
            mzt_ipc_set_live_mirror(ipc, ui->queue_live_mirror);
            return true;
        }
        if (hit_id == ID_BTN_QUEUE_DIFF) {
            if (st && st->queue_observed_id[0]) {
                mzt_dialogs_open_observed_edit(ui, NULL, ipc, win);
                return true;
            }
            mzt_close_all_popups(ui);
            ui->active_modal = MZT_MODAL_QUEUE_DIFF;
            ui->diff_modal_open = true;
            mzt_smooth_cancel(&ui->diff_modal_smooth);
            ui->diff_modal_scroll_y = 0.0;
            ui->diff_include_ephemeral = false;
            (void)mzt_ipc_fetch_queue_playlist_diff(ipc, false);
            return true;
        }

        /* Extension Catalogue controls (strictly guarded by MZT_VIEW_EXTENSIONS) */
        if (ui->view == MZT_VIEW_EXTENSIONS) {
            if (hit_id == ID_EXT_BACK || hit_id == ID_EXT_FORWARD) {
                mzt_ext_visit_step(ui, ipc, st, hit_id == ID_EXT_FORWARD);
                return true;
            }
            if (hit_id == ID_EXT_RETRY_BTN) {
                ui->live_ext_opened_id[0] = '\0';
                ui->live_ext_retry_rev = st != NULL ? (st->extensions_push_rev - 1ULL) : 0ULL;
                mzt_ipc_fetch_extensions_status(ipc);
                if (st != NULL) {
                    const mzt_ext_info *pick = mzt_pick_browsable_ext(st);
                    if (pick != NULL) {
                        const char *dst = ui->ext_active_dest[0] != '\0' ? ui->ext_active_dest
                            : ((pick->destination_count > 0 && ui->ext_subtab >= 0 &&
                                ui->ext_subtab < pick->destination_count)
                               ? pick->destinations[ui->ext_subtab].id
                               : (pick->destination_count > 0 ? pick->destinations[0].id : "home"));
                        cat_copy(ui->live_ext_opened_id, sizeof(ui->live_ext_opened_id), pick->id);
                        cat_copy(ui->live_ext_dest_sent, sizeof(ui->live_ext_dest_sent), dst);
                        (void)mzt_ipc_ext_catalogue_open(ipc, pick->id, dst);
                        (void)mzt_ipc_ext_accounts_list(ipc, pick->id);
                    }
                }
                return true;
            }
            if (hit_id == ID_EXT_SEARCH_CLEAR) {
                mzt_ext_visit_search(ui, ipc, st, "");
                set_ext_search_focus(ui, true, win);
                return true;
            }
            if (hit_id == ID_EXT_ACCT_BTN) {
                const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
                mzt_ext_acct_btn_mode amode = mzt_ext_acct_button_mode(ui, st, aext);
                if (amode == MZT_EXT_ACCT_BTN_SIGN_IN) {
                    mzt_close_all_popups(ui);
                    mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                    return true;
                }
                gishur_box ab = {0};
                if (mzt_find_box_ui(ui, &ui->last_gframe, ID_EXT_ACCT_BTN, &ab)) {
                    open_ext_hub_overflow_menu(ui, ipc, ab.x + ab.width, ab.y + ab.height + 6.0f, st);
                    ui->ctx_menu.align_right = true;
                } else {
                    open_ext_hub_overflow_menu(ui, ipc, mx, my, st);
                }
                if (st != NULL && st->conn == MZT_CONN_CONNECTED) {
                    const char *eid = (aext != NULL && aext->id[0] != '\0') ? aext->id : st->ext_active_id;
                    if (eid[0] != '\0') (void)mzt_ipc_ext_accounts_list(ipc, eid);
                }
                return true;
            }
            if (hit_id == ID_EXT_MANAGE_BTN) {
                mzt_ui_set_sheet(ui, MZT_SHEET_AUTH, win);
                return true;
            }
            if (hit_id == ID_EXT_MORE_BTN) {
                gishur_box mb = {0};
                if (mzt_find_box_ui(ui, &ui->last_gframe, ID_EXT_MORE_BTN, &mb)) {
                    open_ext_hub_overflow_menu(ui, ipc, mb.x + mb.width, mb.y + mb.height + 6.0f, st);
                    ui->ctx_menu.align_right = true;
                } else {
                    open_ext_hub_overflow_menu(ui, ipc, mx, my, st);
                }
                return true;
            }
            if (hit_id == ID_EXT_NEXT_PAGE) {
                mzt_ext_page_input(ui, ipc, -1, 0.0, true);
                return true;
            }

            /* Dynamic uncapped Extensions hits (destinations, breadcrumbs, sections, cards, rows, actions, load more) */
            const mzt_ext_hit *eh = mzt_ext_hit_at(ui, mx, my);
            if (eh != NULL) {
                switch (eh->kind) {
                case MZT_EXT_HIT_DEST_PILL: {
                    const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
                    const char *did = NULL;
                    if (aext != NULL && eh->index >= 0 && eh->index < aext->destination_count) {
                        did = aext->destinations[eh->index].id;
                    } else {
                        static const char *const demo_ids[7] = {
                            "home", "mixes", "explore", "library", "playlists", "liked", "history"
                        };
                        if (eh->index >= 0 && eh->index < 7) did = demo_ids[eh->index];
                    }
                    ext_select_destination(ui, ipc, st, aext != NULL ? aext->id : NULL, eh->index, did);
                    return true;
                }
                case MZT_EXT_HIT_DEST_OVERFLOW: {
                    bool was_open = ui->ext_dest_overflow_open;
                    mzt_close_all_popups(ui);
                    ui->ext_dest_overflow_open = !was_open;
                    return true;
                }
                case MZT_EXT_HIT_BREADCRUMB:
                    mzt_ext_visit_crumb(ui, ipc, st, eh->index);
                    return true;
                case MZT_EXT_HIT_SEC_HDR:
                    mzt_ext_sec_toggle_collapsed(ui, eh->index);
                    return true;
                case MZT_EXT_HIT_COMP_ACTION:
                    if (eh->index == -2) {
                        ext_trigger_detail_primary_fallback(ui, ipc, st);
                    } else if (st != NULL && eh->index >= 0 && (size_t)eh->index < st->ext_action_count) {
                        ext_invoke_component_action(ui, ipc, st, &st->ext_actions[eh->index]);
                    }
                    return true;
                case MZT_EXT_HIT_DETAIL_OVERFLOW:
                    open_ext_detail_overflow_menu(ui, eh->rect.x, eh->rect.y + eh->rect.height + 2.0f, st);
                    return true;
                case MZT_EXT_HIT_DETAIL_CREDIT:
                    if (st != NULL && st->ext_has_detail_root) {
                        mzt_ext_item nav_it;
                        memset(&nav_it, 0, sizeof(nav_it));
                        if (eh->index >= 0 && eh->index < st->ext_detail_root.credit_count) {
                            const mzt_ext_credit *cr = &st->ext_detail_root.credits[eh->index];
                            if (cr->has_artist && cr->artist_key[0] != '\0') {
                                cat_copy(nav_it.service, sizeof(nav_it.service), cr->artist_service);
                                cat_copy(nav_it.item_type, sizeof(nav_it.item_type), cr->artist_item);
                                cat_copy(nav_it.key, sizeof(nav_it.key), cr->artist_key);
                                cat_copy(nav_it.kind, sizeof(nav_it.kind), "artist");
                                cat_copy(nav_it.title, sizeof(nav_it.title), cr->name[0] ? cr->name : "Artist");
                                mzt_ext_visit_detail(ui, ipc, st, &nav_it);
                            }
                        } else if (eh->index == -1 && st->ext_detail_root.artist_key[0] != '\0') {
                            cat_copy(nav_it.service, sizeof(nav_it.service), st->ext_detail_root.artist_service);
                            cat_copy(nav_it.item_type, sizeof(nav_it.item_type), st->ext_detail_root.artist_item);
                            cat_copy(nav_it.key, sizeof(nav_it.key), st->ext_detail_root.artist_key);
                            cat_copy(nav_it.kind, sizeof(nav_it.kind), "artist");
                            cat_copy(nav_it.title, sizeof(nav_it.title),
                                     st->ext_detail_root.artist_name[0] ? st->ext_detail_root.artist_name : "Artist");
                            mzt_ext_visit_detail(ui, ipc, st, &nav_it);
                        }
                    }
                    return true;
                case MZT_EXT_HIT_EDIT_OBSERVED:
                    if (ui->observed.edit_id[0] &&
                        !strcmp(ui->observed.edit_id, mzt_observed_extension_id(st)))
                        mzt_dialogs_open_observed_edit(ui, ui->observed.edit_id, ipc, win);
                    return true;
                case MZT_EXT_HIT_CAROUSEL_PREV:
                case MZT_EXT_HIT_CAROUSEL_NEXT: {
                    double dx = eh->kind == MZT_EXT_HIT_CAROUSEL_PREV ? -420.0 : 420.0;
                    mzt_ext_carousel_scroll_by(ui, eh->index, dx, false, mzt_now_ms());
                    mzt_ext_page_input(ui, ipc, eh->index, dx, false);
                    return true;
                }
                case MZT_EXT_HIT_EMPTY_RESTORE_SHELVES:
                    ui->active_modal = MZT_MODAL_EXT_CUSTOMIZE_SHELVES;
                    return true;
                case MZT_EXT_HIT_SEC_LOAD_MORE:
                    if (st != NULL && eh->index >= 0 && (size_t)eh->index < st->ext_section_count) {
                        mzt_ext_page_input(ui, ipc, eh->index, 0.0, true);
                    }
                    return true;
                case MZT_EXT_HIT_PAGE_LOAD_MORE:
                    mzt_ext_page_input(ui, ipc, -1, 0.0, true);
                    return true;
                case MZT_EXT_HIT_CARD_PLAY:
                    ext_trigger_quick_play(ui, ipc, st, eh->index);
                    return true;
                case MZT_EXT_HIT_LIST_COL_HDR:
                    if (ui->ext_sort_col == eh->aux) {
                        ui->ext_sort_desc = !ui->ext_sort_desc;
                    } else {
                        ui->ext_sort_col = eh->aux;
                        ui->ext_sort_desc = false;
                    }
                    return true;
                case MZT_EXT_HIT_LIST_RATING: {
                    float rel_x = mx - (eh->rect.x + 4.0f);
                    int half_steps = (int)floorf(rel_x / 5.5f + 0.5f);
                    if (half_steps < 0) half_steps = 0;
                    if (half_steps > 10) half_steps = 10;
                    int new_rating = half_steps * 10;
                    if (st != NULL && eh->index >= 0 && (size_t)eh->index < st->ext_item_count) {
                        if (ext_check_before_action(ui, ipc, st, eh->index)) return true;
                        if (st->ext_items[eh->index].rating == new_rating) new_rating = 0;
                        const mzt_ext_info *aext = mzt_pick_browsable_ext(st);
                        const char *eid = (st->ext_active_id[0] != '\0') ? st->ext_active_id
                                        : (aext != NULL ? aext->id : "");
                        const char *dk = st->ext_items[eh->index].delivering_key[0] != '\0'
                            ? st->ext_items[eh->index].delivering_key : st->ext_items[eh->index].key;
                        const char *ecid = st->ext_connection_id[0] != '\0' ? st->ext_connection_id : NULL;
                        char uri[512];
                        mzt_ext_format_media_uri(eid, dk, uri, sizeof(uri));
                        if (uri[0] != '\0') {
                            (void)mzt_ipc_rate_track_ex(ipc, uri, ecid, new_rating, new_rating == 0);
                        } else {
                            mzt_ipc_ext_item_set_rating(ipc, eh->index, new_rating);
                        }
                    }
                    return true;
                }
                case MZT_EXT_HIT_CARD:
                case MZT_EXT_HIT_LIST_ROW: {
                    SDL_Keymod mod = SDL_GetModState();
                    bool shift = (mod & SDL_KMOD_SHIFT) != 0;
                    bool ctrl = (mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
                    size_t total = (st != NULL && st->ext_item_count > 0U) ? st->ext_item_count : 32U;
                    mzt_ext_sel_click(ui, eh->index, total, shift, ctrl);
                    ui->ext_sel_section = eh->aux;
                    /* NEVER auto-play or navigate on single click; activate on double-click only. */
                    if (ev->button.clicks >= 2 && !shift && !ctrl) {
                        ext_activate_item(ui, ipc, st, eh->index);
                    }
                    return true;
                }
                case MZT_EXT_HIT_LIST_HDR:
                case MZT_EXT_HIT_NONE:
                default:
                    break;
                }
            }
        }

        /* Playlists toolbar actions (strictly guarded by MZT_VIEW_PLAYLISTS) */
        if (ui->view == MZT_VIEW_PLAYLISTS && hit_id >= ID_OBS_PLAY && hit_id <= ID_OBS_RECOVER) {
            mzt_observed_action(ui, ipc, win, hit_id);
            return true;
        }
        if (ui->view == MZT_VIEW_PLAYLISTS && hit_id == ID_PL_REMOTE_REVIEW) {
            if (ipc != NULL && st != NULL && !ui->selected_is_snapshot &&
                ui->selected_playlist >= 0 && (size_t)ui->selected_playlist < st->playlist_count) {
                const mzt_playlist_info *pl = &st->playlists[ui->selected_playlist];
                mzt_dialogs_open_remote_push_playlist(ui, pl->id, pl->core_id, pl->name, ipc, win);
            }
            return true;
        }
        if (ui->view == MZT_VIEW_PLAYLISTS && hit_id == ID_PL_REMOTE_CREATE) {
            if (ipc != NULL) mzt_dialogs_open_remote_create(ui, ipc, win);
            return true;
        }
        if (ui->view == MZT_VIEW_PLAYLISTS && hit_id >= ID_PL_BTN_BASE && hit_id < ID_PL_BTN_BASE + 4U) {
            int act = (int)(hit_id - ID_PL_BTN_BASE);
            bool is_snap = ui->selected_is_snapshot;
            const char *skey = ui->selected_snapshot_key;
            if (is_snap && skey[0] == '\0' && st != NULL && ui->selected_playlist >= 0 &&
                (size_t)ui->selected_playlist < st->snapshot_count) {
                skey = st->snapshots[ui->selected_playlist].key;
            }
            if (act == 0) {
                if (!is_snap && st != NULL && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < st->playlist_count) {
                    mzt_ipc_playlist_play(ipc, st->playlists[ui->selected_playlist].id,
                                          st->playlists[ui->selected_playlist].core_id, -1);
                } else if (is_snap && skey[0] != '\0') {
                    mzt_ipc_snapshot_restore(ipc, skey, -1);
                }
            } else if (act == 1) {
                open_text_prompt_modal(ui, MZT_PROMPT_NEW_PLAYLIST, "New playlist",
                                       "Playlist name", "Playlist name",
                                       "Create", "", false, 0, NULL, win);
            } else if (act == 2) {
                if (!is_snap && st != NULL && st->conn == MZT_CONN_CONNECTED &&
                    ((st->playlist_tracks_stale && mzt_playlist_rows_current(ui, st)) || ui->pl_switch_holding)) {
                    mzt_ui_set_notice(ui, "Playlist is refreshing. Wait before editing.");
                } else if (!is_snap && st != NULL && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < st->playlist_count) {
                    open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename playlist",
                                           "Playlist name", "Playlist name",
                                           "Rename", st->playlists[ui->selected_playlist].name, true,
                                           st->playlists[ui->selected_playlist].id,
                                           st->playlists[ui->selected_playlist].core_id, win);
                } else if (!is_snap && ui->selected_playlist >= 0 && ui->selected_playlist < 5) {
                    open_text_prompt_modal(ui, MZT_PROMPT_RENAME_PLAYLIST, "Rename playlist",
                                           "Playlist name", "Playlist name",
                                           "Rename", mzt_demo_playlist_name(ui->selected_playlist), true,
                                           (int64_t)(ui->selected_playlist + 1), NULL, win);
                }
            } else if (act == 3) {
                if (!is_snap && st != NULL && st->conn == MZT_CONN_CONNECTED &&
                    ((st->playlist_tracks_stale && mzt_playlist_rows_current(ui, st)) || ui->pl_switch_holding)) {
                    mzt_ui_set_notice(ui, "Playlist is refreshing. Wait before editing.");
                } else if (!is_snap && st != NULL && ui->selected_playlist >= 0 &&
                    (size_t)ui->selected_playlist < st->playlist_count) {
                    mzt_ipc_playlist_delete(ipc, st->playlists[ui->selected_playlist].id,
                                            st->playlists[ui->selected_playlist].core_id);
                } else if (is_snap && skey[0] != '\0') {
                    mzt_ipc_snapshot_remove(ipc, skey);
                }
            }
            return true;
        }

        if (hit_id == ID_BTN_ACTION_AUX) {
            if (ui->view == MZT_VIEW_DIAGNOSTICS) mzt_ipc_fetch_diagnostics(ipc);
            return true;
        }

        /* ArtistSidebar rows */
        if (ui->view == MZT_VIEW_LIBRARY &&
            hit_id >= ID_AS_ROW_BASE && hit_id < ID_AS_ROW_BASE + (uint64_t)ui->vis_facet_count) {
            ui->lib_focus_panel = MZT_LP_ARTISTS;
            ui->lib_last_panel = 0;
            int i = (int)(hit_id - ID_AS_ROW_BASE);
            int fidx = ui->vis_facet_indices[i];
            if (fidx >= 0 && fidx < ui->catalog.facet_count) {
                const char *lbl = ui->catalog.facets[fidx].label;
                if (strcmp(ui->selected_facet, lbl) == 0) ui->selected_facet[0] = '\0';
                else cat_copy(ui->selected_facet, sizeof(ui->selected_facet), lbl);
            }
            ui->selected_album[0] = '\0';
            ui->selected_album_key[0] = '\0';
            ui->explorer_expanded_album[0] = '\0';
            ui->explorer_expanded_album_key[0] = '\0';
            ui->library_scroll_y = 0.0;
            ui->album_scroll_y = 0.0;
            mzt_sel_clear(ui);
            return true;
        }

        /* Uncapped scrollable Playlists & 3-group Saved Queues sidebar (with Shift/Ctrl multi-select) */
        if (ui->view == MZT_VIEW_PLAYLISTS &&
            hit_id >= ID_PL_SB_ROW_BASE && hit_id < ID_PL_SB_ROW_BASE + (uint64_t)ui->vis_pl_sb_count) {
            SDL_Keymod pl_mods = SDL_GetModState();
            bool pl_shift = (pl_mods & SDL_KMOD_SHIFT) != 0;
            bool pl_ctrl = (pl_mods & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
            int slot = (int)(hit_id - ID_PL_SB_ROW_BASE);
            int eidx = ui->vis_pl_sb_indices[slot];
            if (eidx >= 0 && eidx < ui->pl_sb_count) {
                const mzt_pl_sb_entry *ent = &ui->pl_sb_entries[eidx];
                ui->playlist_items_focused = false;
                if (ent->kind == MZT_PL_SB_PROVIDER) {
                    (void)mzt_observed_toggle(ui, ent->index, ent->key);
                } else if (ent->kind == MZT_PL_SB_GROUP_HDR) {
                    if (ent->index >= 0 && ent->index < 3) {
                        ui->saved_queue_group_open[ent->index] = !ui->saved_queue_group_open[ent->index];
                    }
                } else if (ent->kind == MZT_PL_SB_PLAYLIST) {
                    if (ev->button.which != SDL_TOUCH_MOUSEID) {
                        mzt_prefetch_head_start(ui, ipc, MZT_PREFETCH_SIDEBAR_PLAYLIST,
                                                ent->playlist_id, ent->key, mzt_now_ms());
                    }
                    ui->pl_sb_press_row = eidx;
                    ui->pl_sb_press_shift = pl_shift;
                    ui->pl_sb_press_ctrl = pl_ctrl;
                } else {
                    select_sidebar_entry(ui, ipc, st, eidx, pl_shift, pl_ctrl);
                }
            }
            return true;
        }

        /* AlbumGrid tiles (Shift/Ctrl multi-select + inline star rating + select/expand) */
        if (ui->view == MZT_VIEW_LIBRARY &&
            hit_id >= ID_ALBUM_TILE_BASE && hit_id < ID_ALBUM_TILE_BASE + (uint64_t)ui->vis_album_count) {
            ui->lib_focus_panel = MZT_LP_ALBUMS;
            ui->lib_last_panel = 1;
            int i = (int)(hit_id - ID_ALBUM_TILE_BASE);
            int aidx = ui->vis_album_indices[i];
            if (aidx >= 0 && aidx < ui->catalog.album_count) {
                const mzt_cat_album *al = &ui->catalog.albums[aidx];
                gishur_box tile_b = {0};
                if (!mzt_find_box(&ui->last_gframe, hit_id, &tile_b)) {
                    tile_b = (gishur_box){hit_rect.x, hit_rect.y, hit_rect.width, hit_rect.height,
                                          gishur_attach_idx_invalid(), 0U};
                }
                if (my >= tile_b.y + tile_b.height - 20.0f) {
                    bool is_left = (strcasecmp(ui->layout.albums_text_align, "left") == 0);
                    bool is_right = (strcasecmp(ui->layout.albums_text_align, "right") == 0);
                    float star_x0 = is_left ? (tile_b.x + 6.0f)
                                  : (is_right ? (tile_b.x + tile_b.width - 86.0f)
                                              : floorf(tile_b.x + (tile_b.width - 80.0f) * 0.5f));
                    int half_step = (int)floorf((mx - star_x0) / 8.0f) + 1;
                    if (half_step >= 1 && half_step <= 10) {
                        ui->catalog.albums[aidx].avg_rating = half_step * 10;
                        mzt_ipc_rate_album(ipc, al->artist, al->album, al->selection_key, half_step * 10, false);
                        return true;
                    }
                }
                if (ui->hover_album_play_idx == aidx &&
                    mzt_point_in_box(mx, my, &ui->hover_album_play_box)) {
                    (void)queue_library_selection_ex(ui, ipc, st, MZT_LIBRARY_QUEUE_PLAY,
                                                     "", "", al, 1U, NULL);
                    return true;
                }
                const char *alb = al->album;
                const char *akey = al->selection_key[0] ? al->selection_key : al->album;
                SDL_Keymod amods = SDL_GetModState();
                bool actrl = (amods & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
                bool ashift = (amods & SDL_KMOD_SHIFT) != 0;
                ui->album_cursor_idx = aidx;
                if (actrl) {
                    mzt_album_mark_toggle(ui, al);
                    ui->album_shift_anchor = aidx;
                    ui->album_marks_from_mouse = true;
                    return true;
                }
                if (ashift) {
                    mark_album_range(ui, aidx);
                    ui->album_marks_from_mouse = true;
                    return true;
                }
                if (ui->album_marks_from_mouse) {
                    mzt_album_mark_clear(ui);
                    ui->album_marks_from_mouse = false;
                }
                ui->album_shift_anchor = aidx;
                if (ui->library_music_explorer) {
                    bool same = (akey[0] != '\0' && ui->explorer_expanded_album_key[0] != '\0')
                        ? (strcmp(ui->explorer_expanded_album_key, akey) == 0)
                        : (strcmp(ui->explorer_expanded_album, alb) == 0);
                    if (same) {
                        ui->explorer_expanded_album[0] = '\0';
                        ui->explorer_expanded_album_key[0] = '\0';
                    } else {
                        cat_copy(ui->explorer_expanded_album, sizeof(ui->explorer_expanded_album), alb);
                        cat_copy(ui->explorer_expanded_album_key, sizeof(ui->explorer_expanded_album_key), akey);
                    }
                } else {
                    bool same = (akey[0] != '\0' && ui->selected_album_key[0] != '\0')
                        ? (strcmp(ui->selected_album_key, akey) == 0)
                        : (strcmp(ui->selected_album, alb) == 0);
                    if (same) {
                        ui->selected_album[0] = '\0';
                        ui->selected_album_key[0] = '\0';
                    } else {
                        cat_copy(ui->selected_album, sizeof(ui->selected_album), alb);
                        cat_copy(ui->selected_album_key, sizeof(ui->selected_album_key), akey);
                    }
                    ui->library_scroll_y = 0.0;
                }
            }
            return true;
        }

        /* LibraryMusicExplorer drawer track rows */
        if (ui->view == MZT_VIEW_LIBRARY &&
            hit_id >= ID_EXPLORER_ROW_BASE && hit_id < ID_EXPLORER_ROW_BASE + (uint64_t)ui->vis_drawer_row_count) {
            ui->lib_focus_panel = MZT_LP_TRACKS;
            int dt = (int)(hit_id - ID_EXPLORER_ROW_BASE);
            if (ev->button.clicks >= 2) {
                const mzt_visible_row_meta *row = &ui->vis_drawer_rows[dt];
                const mzt_track *queued = st != NULL ? mzt_ipc_queue_item_at(st, row->global_index) : NULL;
                if (row->occurrence_id[0] != '\0' &&
                    (row->path[0] == '\0' || (queued != NULL &&
                     strcmp(queued->path, row->path) == 0 &&
                     strcmp(queued->occurrence_id, row->occurrence_id) == 0 &&
                     strcmp(queued->ext_connection_id, row->ext_connection_id) == 0))) {
                    (void)mzt_ipc_queue_jump(ipc, row->occurrence_id, -1);
                } else if (row->path[0] != '\0') {
                    (void)mzt_ipc_play_file(ipc, row->path);
                }
            }
            return true;
        }

        /* RightSidebar compact queue rows */
        if (hit_id >= ID_RS_QUEUE_ROW_BASE && hit_id < ID_RS_QUEUE_ROW_BASE + (uint64_t)ui->vis_rs_row_count) {
            ui->lib_focus_panel = MZT_LP_QUEUE;
            rs_queue_end_drag(ui);
            mzt_rs_queue_cancel_action(ui);
            const mzt_visible_row_meta *rm = &ui->vis_rs_rows[hit_id - ID_RS_QUEUE_ROW_BASE];
            if (rm->is_skeleton || rm->is_held || rm->is_separator || rm->global_index < 0) return true;
            int row = rm->global_index;
            const mzt_track *track = rs_queue_track_at(st, row);
            if (track == NULL || rm->occurrence_id[0] == '\0' ||
                strcmp(rm->occurrence_id, track->occurrence_id) != 0) return true;
            SDL_Keymod mod = SDL_GetModState();
            uint32_t mods = (mod & SDL_KMOD_SHIFT) ? USH_MOD_SHIFT : USH_MOD_NONE;
            if ((mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0) mods |= USH_MOD_CTRL;
            if (ev->button.clicks >= 2) {
                rs_queue_select(ui, row, mods);
                if (!ui->rs_queue_dragged_click && mods == USH_MOD_NONE) {
                    rs_queue_track_action(ui, ipc, win, CTX_Q_PLAY, track);
                }
            } else {
                ui->rs_queue_dragged_click = false;
                if (mods != USH_MOD_NONE || !ush_selection_contains(ui->rs_queue_sel, (size_t)row)) {
                    rs_queue_select(ui, row, mods);
                }
                /* A plain press inside a selection keeps the group until release or drag. */
                if (mods == USH_MOD_NONE) {
                    ui->rs_queue_drag_row = row;
                    ui->rs_queue_drag_start_y = my;
                }
            }
            return true;
        }
        if (hit_id == ID_RS_QUEUE_LIST || hit_id == ID_RS_QUEUE_PANE || hit_id == ID_RS_QUEUE_HDR) {
            ui->lib_focus_panel = MZT_LP_QUEUE;
            return true;
        }

        /* Main table / Search / Files rows (single click selects / arms drag; double click plays or navigates) */
        if (ui->vis_row_count > 0 && hit_id >= ID_ROW_BASE && hit_id < ID_ROW_BASE + (uint64_t)ui->vis_row_count * UINT64_C(16)) {
            uint64_t off = hit_id - ID_ROW_BASE;
            int slot = (int)(off / 16ULL);
            int col_off = (int)(off % 16ULL);
            bool is_dbl = (ev->button.clicks >= 2);
            SDL_Keymod row_mods = SDL_GetModState();
            bool row_ctrl = (row_mods & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
            bool row_shift = (row_mods & SDL_KMOD_SHIFT) != 0;
            if (slot >= 0 && slot < ui->vis_row_count) {
                if (ui->vis_rows[slot].is_skeleton || ui->vis_rows[slot].is_held ||
                    ui->vis_rows[slot].is_separator || ui->vis_rows[slot].global_index < 0) return true;
                int gidx = ui->vis_rows[slot].global_index;
                if (ui->view == MZT_VIEW_PLAYLISTS && ui->observed.id[0]) {
                    (void)mzt_ui_target_row(ui, ipc, win, gidx, is_dbl);
                    return true;
                }
                if (ui->view == MZT_VIEW_PLAYLISTS) {
                    if (!mzt_playlist_rows_current(ui, st)) return true;
                    ui->playlist_items_focused = true;
                    if (ui->playlist_frame_serial && ui->playlist_frame_serial != st->playlist_tracks_serial)
                        return true;
                    ui->playlist_drag_serial = st->playlist_tracks_serial;
                }
                if (ui->view == MZT_VIEW_FILES) {
                    if (gidx >= 0 && gidx < ui->files_entry_count) {
                        if (ui->files_entries[gidx].is_dir) {
                            if (is_dbl) {
                                files_navigate_to(ui, st, ui->files_entries[gidx].full_path);
                            } else if (row_shift) {
                                int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : gidx;
                                mzt_sel_set_range(ui, anchor, gidx);
                            } else if (row_ctrl) {
                                mzt_sel_toggle(ui, gidx);
                            } else {
                                mzt_sel_set_single(ui, gidx);
                            }
                        } else {
                            if (is_dbl) {
                                mzt_sel_set_single(ui, gidx);
                                if (ui->files_entries[gidx].is_audio)
                                    mzt_ipc_play_file(ipc, ui->files_entries[gidx].full_path);
                            } else if (row_shift) {
                                int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : gidx;
                                mzt_sel_set_range(ui, anchor, gidx);
                            } else if (row_ctrl) {
                                mzt_sel_toggle(ui, gidx);
                            } else {
                                mzt_sel_set_single(ui, gidx);
                            }
                        }
                    }
                    return true;
                }
                if (ui->view == MZT_VIEW_LIBRARY) {
                    ui->lib_focus_panel = MZT_LP_TRACKS;
                    ui->lib_last_panel = 2;
                }
                /* Without a path the request would name the playing song. */
                if (ui->rating_col_slot >= 0 && col_off == ui->rating_col_slot + 1 &&
                    ui->vis_rows[slot].path[0] != '\0') {
                    gishur_box cell_b = {0};
                    float cell_x = mzt_find_box(&ui->last_gframe, hit_id, &cell_b) ? cell_b.x : hit_rect.x;
                    int half_step = (int)floorf((mx - (cell_x + 6.0f)) / 9.0f) + 1;
                    if (half_step < 1) half_step = 1;
                    if (half_step > 10) half_step = 10;
                    if (st == NULL || st->conn != MZT_CONN_CONNECTED) {
                        cat_set_rating(&ui->catalog, ui->vis_rows[slot].title, half_step * 10);
                    }
                    const char *rc = ui->vis_rows[slot].ext_connection_id[0] != '\0'
                        ? ui->vis_rows[slot].ext_connection_id : NULL;
                    mzt_ipc_rate_track_ex(ipc, ui->vis_rows[slot].path, rc, half_step * 10, false);
                    return true;
                }
                if (!is_dbl) {
                    if (row_shift) {
                        int anchor = ui->selection_anchor_row >= 0 ? ui->selection_anchor_row : gidx;
                        mzt_sel_set_range(ui, anchor, gidx);
                    } else if (row_ctrl) {
                        mzt_sel_toggle(ui, gidx);
                    } else {
                        bool movable = ui->view == MZT_VIEW_QUEUE ||
                                       (ui->view == MZT_VIEW_PLAYLISTS && !ui->selected_is_snapshot &&
                                        mzt_playlist_edits_allowed(ui, st));
                        if (!movable || !mzt_sel_contains(ui, gidx)) mzt_sel_set_single(ui, gidx);
                        if (movable) {
                            if (ui->view == MZT_VIEW_QUEUE) ui->queue_drag = queue_capture_move(ui, st);
                            ui->row_drag_armed = true;
                            ui->row_drag_active = false;
                            ui->row_drag_view = ui->view;
                            ui->row_drag_src_row = gidx;
                            ui->row_drag_start_x = mx;
                            ui->row_drag_start_y = my;
                            ui->row_drag_drop_row = gidx;
                        }
                    }
                    return true;
                }
                mzt_sel_set_single(ui, gidx);
                if (ui->view == MZT_VIEW_QUEUE) {
                    if (ui->vis_rows[slot].occurrence_id[0] != '\0' || gidx >= 0) {
                        mzt_ipc_queue_jump(ipc, ui->vis_rows[slot].occurrence_id, gidx);
                    }
                } else if (ui->view == MZT_VIEW_PLAYLISTS && st != NULL && st->conn == MZT_CONN_CONNECTED) {
                    (void)play_row_in_active_view(ui, ipc, gidx);
                } else if (st != NULL && st->conn == MZT_CONN_CONNECTED && ui->vis_rows[slot].path[0] != '\0') {
                    mzt_ipc_play_file(ipc, ui->vis_rows[slot].path);
                } else if (ui->vis_rows[slot].occurrence_id[0] != '\0' || gidx >= 0) {
                    mzt_ipc_queue_jump(ipc, ui->vis_rows[slot].occurrence_id, gidx);
                }
                return true;
            }
        }
        return true;
    }

    case SDL_EVENT_TEXT_EDITING: {
        uint32_t ti_style = STYLE_SMALL;
        gishur_box ti_tb = {0};
        p6_text_input *active_ti = mzt_active_text_input(ui, &ti_style, &ti_tb);
        if (active_ti == NULL) return false;
        mzt_text_geom_ctx gctx;
        p6_text_geom geom = mzt_make_text_geom(&gctx, ui, ti_style);
        float vw_in = ti_tb.width > 1.0f ? ti_tb.width : 240.0f;
        (void)p6_text_input_set_preedit(active_ti, ev->edit.text, ev->edit.start, ev->edit.length,
                                        vw_in, &geom);
        mzt_sync_text_input_mode(ui, win);
        return true;
    }

    case SDL_EVENT_TEXT_INPUT: {
        if (ev->text.text == NULL || ev->text.text[0] == '\0') return false;
        size_t add = strlen(ev->text.text);
        if (!contained && mzt_files_text_active(ui)) {
            files_text_insert(ui, ev->text.text);
            return true;
        }
        if (ui->active_sheet == MZT_SHEET_AUTH) {
            if (ui->ext_mgr_manage_open || ui->ext_mgr_storage_open || ui->ext_mgr_prefs_choice_open >= 0) return true;
            if (ui->auth_password.focused) {
                ui->ext_mgr_vault_expanded = true;
                p6_status ps = p6_password_insert_utf8(&ui->auth_password, ev->text.text, add);
                if (ps == P6_ERR_NO_CAPACITY) {
                    snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                             "Token buffer reached capacity (%zu bytes).", sizeof(ui->auth_token_buf));
                    ui->auth_notice_is_error = true;
                }
                return true;
            }
            if (ui->ext_mgr_install_open && ui->ext_install_input.focused) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
                float vw_in = ui->last_ext_install_text_box.width > 1.0f ? ui->last_ext_install_text_box.width : 200.0f;
                return p6_text_input_insert_utf8(&ui->ext_install_input, ev->text.text, add,
                                                 (uint64_t)mzt_now_ms(), vw_in, &geom);
            }
            if (ui->ext_signin_text_input.focused) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                float vw_in = ui->last_ext_signin_text_box.width > 1.0f ? ui->last_ext_signin_text_box.width : 200.0f;
                return p6_text_input_insert_utf8(&ui->ext_signin_text_input, ev->text.text, add,
                                                 (uint64_t)mzt_now_ms(), vw_in, &geom);
            }
            if (ui->ext_mgr_prefs_open && ui->ext_mgr_prefs_focus_field >= 0 && ui->ext_prefs_input.focused) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                float vw_in = ui->last_ext_prefs_text_box.width > 1.0f ? ui->last_ext_prefs_text_box.width : 200.0f;
                bool ins = p6_text_input_insert_utf8(&ui->ext_prefs_input, ev->text.text, add,
                                                     (uint64_t)mzt_now_ms(), vw_in, &geom);
                if (ins) {
                    ui->ext_mgr_prefs_focus_edited = true;
                    ext_mgr_prefs_sync_active_input(ui, st);
                    ui->ext_mgr_prefs_notice[0] = '\0';
                    ui->ext_mgr_prefs_notice_is_error = false;
                }
                return ins;
            }
            return false;
        }
        if (ui->active_sheet == MZT_SHEET_SETTINGS) return true;
        if (ui->dlg.active != MZT_DLG_NONE) {
            bool handled = mzt_dialogs_handle_text_input(ui, ev->text.text, add);
            if (handled && (ui->dlg.active == MZT_DLG_PLAYLIST_IMPORT || ui->dlg.active == MZT_DLG_PLAYLIST_ADD))
                mzt_dialogs_playlist_query_changed(ui, ipc);
            return handled;
        }
        uint32_t ti_style = STYLE_SMALL;
        gishur_box ti_tb = {0};
        p6_text_input *active_ti = mzt_active_text_input(ui, &ti_style, &ti_tb);
        if (active_ti == NULL) return false;

        mzt_text_geom_ctx gctx;
        p6_text_geom geom = mzt_make_text_geom(&gctx, ui, ti_style);
        float vw_in = ti_tb.width > 1.0f ? ti_tb.width : 240.0f;
        uint64_t now_u = (uint64_t)mzt_now_ms();
        if (!p6_text_input_insert_utf8(active_ti, ev->text.text, add, now_u, vw_in, &geom)) {
            return false;
        }
        if (active_ti == &ui->filter_artists_input ||
            active_ti == &ui->filter_albums_input ||
            active_ti == &ui->filter_tracks_input) {
            ui->lib_filter_dirty = true;
            ui->lib_filter_dirty_ms = mzt_now_ms();
            ui->cat_cache_valid = false;
            if (active_ti == &ui->filter_artists_input) ui->facet_scroll_y = 0.0;
            else if (active_ti == &ui->filter_albums_input) ui->album_scroll_y = 0.0;
            else ui->library_scroll_y = 0.0;
        } else if (active_ti == &ui->search_input) {
            mzt_sel_clear(ui);
            ui->search_scroll_y = 0.0;
            ui->live_search_dirty = true;
            ui->live_search_dirty_ms = mzt_now_ms();
        } else if (active_ti == &ui->psb_input) {
            mzt_psb_recompute_matches(ui, st);
            mzt_psb_step_match(ui, st, 0);
        } else if (active_ti == &ui->add_pl_search_input) {
            mzt_smooth_cancel(&ui->add_pl_smooth);
            ui->add_pl_scroll_y = 0.0;
            (void)mzt_add_pl_resolve_selected(ui, st);
        }
        mzt_sync_text_input_mode(ui, win);
        return true;
    }

    case SDL_EVENT_KEY_DOWN: {
        SDL_Keycode key = ev->key.key;
        SDL_Keymod mod = ev->key.mod;
        bool ctrl = (mod & SDL_KMOD_CTRL) != 0;
        bool shift = (mod & SDL_KMOD_SHIFT) != 0;

        if (ev->key.repeat && ui->menu_release == key) return true;
        if (!ev->key.repeat) ui->menu_release = 0;
        if (!contained && mzt_files_text_active(ui) && files_text_key(ui, key, mod, ipc, st, win)) return true;
        if (!contained && key == SDLK_F10 && mzt_kb_norm_mod(key, mod) == SDL_KMOD_NONE) {
            p6_text_input *input = mzt_active_text_input(ui, NULL, NULL);
            if (input) {
                if (!input->preedit_len && !ev->key.repeat) open_keyboard_menu(ui, ipc, win);
                return true;
            }
        }
        if (!contained && ui->player_focus) {
            if (mzt_ui_has_focused_text_input(ui)) ui->player_focus = 0;
            else if (player_key(ui, ipc, st, win, &ev->key)) return true;
        }
        if (!contained && ui->psb_open && ui->psb_input.focused)
            return handle_psb_key(ui, key, mod, st, win);
        if (!contained && ui->view == MZT_VIEW_SEARCH && ui->search_input.focused &&
            ui->search_input.preedit_len > 0U) {
            if (key == SDLK_ESCAPE) p6_text_input_clear_preedit(&ui->search_input);
            return true;
        }

        bool settings_top = mzt_settings_hosted(ui) &&
                            !ui->dlg.combo.open &&
                            !(ui->dlg.active == MZT_DLG_KEYBINDINGS &&
                              (ui->dlg.kb_capturing || ui->dlg.kb_find_key_mode || ui->dlg.kb_conflict_idx >= 0)) &&
                            !ui->hist_dest_popover_open &&
                            (overlay == MZT_OVERLAY_SHEET_BASE + MZT_SHEET_SETTINGS ||
                             (overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_SCROBBLING && ui->dlg.active == MZT_DLG_NONE) ||
                             (ui->dlg.active != MZT_DLG_NONE &&
                              overlay == (uint64_t)(MZT_OVERLAY_DIALOG_BASE + ui->dlg.active)));
        bool auth_top = (ui->active_sheet == MZT_SHEET_AUTH &&
                         overlay == MZT_OVERLAY_SHEET_BASE + MZT_SHEET_AUTH &&
                         !ui->ext_mgr_manage_open && !ui->ext_mgr_storage_open &&
                         !ui->ext_mgr_install_open && ui->ext_mgr_prefs_choice_open < 0 &&
                         !(st && st->ext_signin.active));
        bool sheet_shortcut_ok = !contained || settings_top || auth_top;
        if (sheet_shortcut_ok && ctrl && !shift && key == SDLK_COMMA) {
            if (ui->active_sheet == MZT_SHEET_AUTH) (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, false);
            if (settings_top || ui->active_sheet == MZT_SHEET_SETTINGS) {
                if (ui->hub.open && ui->hub.page == MZT_SETTINGS_SCROBBLING) {
                    mzt_ui_commit_scrob_threshold(ui, ipc, win);
                    mzt_ui_commit_scrob_inline(ui, ipc, win);
                }
                mzt_close_all_popups(ui);
                mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
            } else {
                mzt_settings_open(ui, win);
            }
            return true;
        }
        if (sheet_shortcut_ok && ctrl && shift && key == SDLK_A) {
            if (ui->active_sheet == MZT_SHEET_AUTH) (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, false);
            if (ui->active_sheet != MZT_SHEET_AUTH) mzt_ipc_clear_ext_manager_notice(ipc);
            mzt_ui_set_sheet(ui, ui->active_sheet == MZT_SHEET_AUTH ? MZT_SHEET_NONE : MZT_SHEET_AUTH, win);
            return true;
        }
        if (!contained && ctrl && shift && key == SDLK_T) {
            mzt_ui_set_theme(ui, mzt_ui_effective_is_dark(ui) ? MZT_THEME_LIGHT : MZT_THEME_DARK);
            mzt_ui_persist_workspace_runtime(ui);
            return true;
        }

        if (ui->active_sheet == MZT_SHEET_AUTH) {
            p6_key_event pev = sdl_to_p6_key_event(key, mod);
            if (!ui->ext_mgr_manage_open && !ui->ext_mgr_storage_open && !ui->ext_mgr_vault_expanded &&
                !ui->ext_mgr_prefs_open && ui->ext_mgr_prefs_choice_open < 0 &&
                !ui->ext_install_input.focused && !ui->ext_signin_text_input.focused &&
                !ui->ext_prefs_input.focused &&
                !(st && st->ext_signin.active) && report_key(ui, ipc, key, mod)) return true;
            if (key == SDLK_ESCAPE) {
                if (ui->ext_mgr_manage_open || ui->ext_mgr_storage_open || ui->ext_mgr_prefs_choice_open >= 0) {
                    ui->ext_mgr_manage_open = false;
                    ui->ext_mgr_storage_open = false;
                    ui->ext_mgr_prefs_choice_open = -1;
                    return true;
                }
                if (ui->ext_mgr_prefs_open && ui->ext_mgr_prefs_focus_field >= 0 && ui->ext_prefs_input.focused) {
                    ext_mgr_prefs_revert_active_input(ui, st, win);
                    return true;
                }
                if (ui->ext_mgr_prefs_open) {
                    ui->ext_mgr_prefs_open = false;
                    focus_auth_sheet_input(ui, -1, win);
                    return true;
                }
                mzt_ui_set_sheet(ui, MZT_SHEET_NONE, win);
                return true;
            }
            if (ui->ext_mgr_manage_open || ui->ext_mgr_storage_open || ui->ext_mgr_prefs_choice_open >= 0) return true;
            if (ui->ext_mgr_prefs_open && ui->ext_mgr_prefs_focus_field >= 0 && ui->ext_prefs_input.focused) {
                int fidx = ui->ext_mgr_prefs_focus_field;
                bool is_int = (st != NULL && st->ext_settings.loaded && fidx >= 0 &&
                               fidx < st->ext_settings.field_count &&
                               st->ext_settings.fields[fidx].type == MZT_EXT_SETTING_INT);
                if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                    (void)mzt_ext_mgr_prefs_flush_active(ui, ipc, win, true);
                    return true;
                }
                if (is_int && (key == SDLK_UP || key == SDLK_DOWN)) {
                    ext_mgr_prefs_step_int(ui, ipc, st, fidx, key == SDLK_UP ? 1 : -1, win);
                    return true;
                }
                if (key == SDLK_TAB && st != NULL && st->ext_settings.loaded && st->ext_settings.field_count > 0) {
                    int fc = st->ext_settings.field_count;
                    int dir = shift ? -1 : 1;
                    int next = -1;
                    for (int step_i = 1; step_i <= fc; ++step_i) {
                        int cand = (fidx + dir * step_i + fc * 4) % fc;
                        mzt_ext_setting_type t = st->ext_settings.fields[cand].type;
                        if (t == MZT_EXT_SETTING_INT || t == MZT_EXT_SETTING_TEXT) {
                            next = cand;
                            break;
                        }
                    }
                    (void)mzt_ext_mgr_prefs_focus_field(ui, ipc, win, next);
                    return true;
                }
                if (key != SDLK_TAB) {
                    mzt_text_geom_ctx gctx;
                    p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                    float vw_in = ui->last_ext_prefs_text_box.width > 1.0f ? ui->last_ext_prefs_text_box.width : 200.0f;
                    bool changed = false;
                    (void)p6_text_input_handle_key(&ui->ext_prefs_input, key, mod,
                                                   (uint64_t)mzt_now_ms(), vw_in, &geom, &changed);
                    if (changed) {
                        ui->ext_mgr_prefs_focus_edited = true;
                        ext_mgr_prefs_sync_active_input(ui, st);
                        ui->ext_mgr_prefs_notice[0] = '\0';
                        ui->ext_mgr_prefs_notice_is_error = false;
                    }
                    return true;
                }
            }
            if (ui->ext_mgr_install_open && ui->ext_install_input.focused) {
                if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                    submit_ext_installer(ui, ipc, st, win);
                    return true;
                }
                if (key != SDLK_TAB) {
                    mzt_text_geom_ctx gctx;
                    p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
                    float vw_in = ui->last_ext_install_text_box.width > 1.0f ? ui->last_ext_install_text_box.width : 200.0f;
                    bool changed = false;
                    (void)p6_text_input_handle_key(&ui->ext_install_input, key, mod,
                                                   (uint64_t)mzt_now_ms(), vw_in, &geom, &changed);
                    return true;
                }
            }
            if (ui->ext_signin_text_input.focused) {
                if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                    if (st != NULL && st->ext_signin.extension_id[0] != '\0') {
                        const char *ans = p6_text_input_text(&ui->ext_signin_text_input);
                        (void)mzt_ipc_ext_signin_answer(ipc, st->ext_signin.extension_id, st->ext_signin.owner,
                                                        st->ext_signin.ticket, ans, false);
                        (void)p6_text_input_clear(&ui->ext_signin_text_input);
                    }
                    return true;
                }
                if (key != SDLK_TAB) {
                    mzt_text_geom_ctx gctx;
                    p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                    float vw_in = ui->last_ext_signin_text_box.width > 1.0f ? ui->last_ext_signin_text_box.width : 200.0f;
                    bool changed = false;
                    (void)p6_text_input_handle_key(&ui->ext_signin_text_input, key, mod,
                                                   (uint64_t)mzt_now_ms(), vw_in, &geom, &changed);
                    return true;
                }
            }
            if (key == SDLK_TAB) {
                bool secret_signin = (st != NULL && st->ext_signin.active &&
                                      st->ext_signin.can_answer && st->ext_signin.prompt_secret);
                if (ui->ext_mgr_vault_expanded || secret_signin) {
                    bool next_pw = !ui->auth_password.focused;
                    p6_text_input_set_focused(&ui->ext_install_input, false, 0ULL);
                    p6_text_input_set_focused(&ui->ext_signin_text_input, false, 0ULL);
                    p6_text_input_set_focused(&ui->ext_prefs_input, false, 0ULL);
                    ui->ext_mgr_prefs_focus_field = -1;
                    p6_password_set_focused(&ui->auth_password, next_pw);
                    p6_toggle_set_focused(&ui->auth_reveal_toggle, !next_pw);
                    mzt_sync_text_input_mode(ui, win);
                }
                return true;
            }
            if (ui->auth_reveal_toggle.focused && p6_toggle_handle_key(&ui->auth_reveal_toggle, pev)) {
                p6_password_set_reveal(&ui->auth_password, ui->auth_reveal_toggle.checked);
                return true;
            }
            if (ui->auth_password.focused) {
                if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                    if (ui->auth_password.byte_len > 0U) {
                        if (st != NULL && st->ext_signin.active && st->ext_signin.can_answer &&
                            st->ext_signin.prompt_secret) {
                            char sec_tmp[sizeof(ui->auth_token_buf) + 1U];
                            size_t slen = ui->auth_password.byte_len;
                            if (slen > sizeof(ui->auth_token_buf)) slen = sizeof(ui->auth_token_buf);
                            memcpy(sec_tmp, ui->auth_token_buf, slen);
                            sec_tmp[slen] = '\0';
                            (void)mzt_ipc_ext_signin_answer(ipc, st->ext_signin.extension_id, st->ext_signin.owner,
                                                            st->ext_signin.ticket, sec_tmp, true);
                            ext_secure_zero_local(sec_tmp, sizeof(sec_tmp));
                        }
                        ui->auth_submitted = true;
                        mzt_scrub_auth_sheet_secret(ui, false);
                        snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                                 "Service token accepted and scrubbed from UI memory.");
                        ui->auth_notice_is_error = false;
                    }
                    return true;
                }
                char clip_unused[16] = {0};
                size_t clip_len = 0U;
                p6_status ps = p6_password_handle_key(&ui->auth_password, pev,
                                                      clip_unused, sizeof(clip_unused), &clip_len);
                if (ps == P6_ERR_PROTECTED) {
                    ui->auth_clipboard_blocked_count++;
                    snprintf(ui->auth_notice, sizeof(ui->auth_notice),
                             "Protected field: clipboard export refused (Ctrl+C/Ctrl+X blocked).");
                    ui->auth_notice_is_error = true;
                }
                return true;
            }
            return true;
        }

        /* Active modular dialog owns keyboard input before menus/workspace shortcuts */
        if (ui->dlg.active != MZT_DLG_NONE) {
            if (ui->dlg.active == MZT_DLG_KEYBINDINGS && ui->dlg.kb_capturing && ev->key.repeat)
                return true;
            /* A key held since before the question decides nothing. */
            if (ui->dlg.active == MZT_DLG_CONFIRM_ACTION && mzt_confirm_is_final(ui->dlg.confirm_action) && ev->key.repeat)
                return true;
            return mzt_dialogs_handle_key(ui, key, mod, ipc, win);
        }

        if (overlay == MZT_OVERLAY_MENU || overlay == MZT_OVERLAY_COMPACT_MENU ||
            overlay == MZT_OVERLAY_CONTEXT || overlay == MZT_OVERLAY_FILES_ROOT ||
            overlay == MZT_OVERLAY_EXTENSIONS || overlay == MZT_OVERLAY_EXT_DEST || overlay == MZT_OVERLAY_HEART) {
            if (key == SDLK_ESCAPE || key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE) {
                if (ev->key.repeat) return true;
                ui->menu_release = key;
            }
            if (key == SDLK_ESCAPE || !(mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL | SDL_KMOD_GUI)))
                navigate_menu(ui, overlay, p6_shell_key(sdl_to_p6_key_event(key, mod)), ipc, win);
            return true;
        }

        /* Text-prompt modal owns all keys while open (Enter commits, Esc cancels) */
        if (ui->active_modal == MZT_MODAL_TEXT_PROMPT) {
            if (key == SDLK_ESCAPE) {
                if (ui->modal_text_input.preedit_len > 0U) {
                    p6_text_input_clear_preedit(&ui->modal_text_input);
                } else {
                    close_text_prompt_modal(ui, win);
                }
                return true;
            }
            if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) &&
                !(mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL | SDL_KMOD_GUI))) {
                return commit_text_prompt_modal(ui, ipc, win);
            }
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            float vw_in = ui->last_prompt_text_box.width > 1.0f ? ui->last_prompt_text_box.width : 360.0f;
            bool changed = false;
            (void)p6_text_input_handle_key(&ui->modal_text_input, key, mod,
                                           (uint64_t)mzt_now_ms(), vw_in, &geom, &changed);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }

        if (ui->active_modal == MZT_MODAL_ADD_TO_PLAYLIST) {
            bool no_mods = !(mod & (SDL_KMOD_ALT | SDL_KMOD_CTRL | SDL_KMOD_GUI));
            if (key == SDLK_ESCAPE) {
                if (ui->add_pl_search_input.preedit_len > 0U) {
                    p6_text_input_clear_preedit(&ui->add_pl_search_input);
                } else if (ui->add_pl_search_input.len > 0U) {
                    (void)p6_text_input_clear(&ui->add_pl_search_input);
                    mzt_smooth_cancel(&ui->add_pl_smooth);
                    ui->add_pl_scroll_y = 0.0;
                    (void)mzt_add_pl_resolve_selected(ui, st);
                } else {
                    mzt_close_all_popups(ui);
                    mzt_sync_text_input_mode(ui, win);
                }
                return true;
            }
            if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && no_mods) {
                (void)confirm_add_to_playlist(ui, ipc, win);
                return true;
            }
            if (ctrl && (key == SDLK_F || key == SDLK_L)) {
                p6_text_input_set_focused(&ui->add_pl_search_input, true, (uint64_t)mzt_now_ms());
                p6_text_input_select_all(&ui->add_pl_search_input);
                mzt_sync_text_input_mode(ui, win);
                return true;
            }
            if (ctrl && key == SDLK_N && mzt_add_pl_can_create_new(ui, st)) {
                open_new_playlist_from_add_modal(ui, st, win);
                return true;
            }
            if (no_mods && (key == SDLK_UP || key == SDLK_DOWN ||
                            key == SDLK_PAGEUP || key == SDLK_PAGEDOWN ||
                            key == SDLK_HOME || key == SDLK_END)) {
                int vis_n = mzt_add_pl_visible_count(ui, st, NULL);
                if (vis_n > 0) {
                    int sel = mzt_add_pl_resolve_selected(ui, st);
                    int pos = mzt_add_pl_visible_pos(ui, st, sel);
                    if (pos < 0) {
                        pos = 0;
                    }
                    int next = pos;
                    if (key == SDLK_UP) {
                        next = pos > 0 ? pos - 1 : 0;
                    } else if (key == SDLK_DOWN) {
                        next = pos + 1 < vis_n ? pos + 1 : vis_n - 1;
                    } else if (key == SDLK_PAGEUP) {
                        next = pos > 4 ? pos - 4 : 0;
                    } else if (key == SDLK_PAGEDOWN) {
                        next = pos + 4 < vis_n ? pos + 4 : vis_n - 1;
                    } else if (key == SDLK_HOME) {
                        next = 0;
                    } else if (key == SDLK_END) {
                        next = vis_n - 1;
                    }
                    int orig = mzt_add_pl_visible_at(ui, st, next);
                    if (orig >= 0) {
                        mzt_add_pl_select_index(ui, st, orig);
                        add_pl_scroll_selected_into_view(ui, st);
                    }
                }
                return true;
            }
            if (ui->add_pl_search_input.focused) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
                float vw_in = ui->last_add_pl_search_text_box.width > 1.0f
                    ? ui->last_add_pl_search_text_box.width : 340.0f;
                bool changed = false;
                (void)p6_text_input_handle_key(&ui->add_pl_search_input, key, mod,
                                               (uint64_t)mzt_now_ms(), vw_in, &geom, &changed);
                if (changed) {
                    mzt_smooth_cancel(&ui->add_pl_smooth);
                    ui->add_pl_scroll_y = 0.0;
                    (void)mzt_add_pl_resolve_selected(ui, st);
                }
                mzt_sync_text_input_mode(ui, win);
            }
            return true;
        }

        if (ui->hist_dest_popover_open) {
            if (key == SDLK_ESCAPE) {
                ui->hist_dest_popover_open = false;
                mzt_sync_text_input_mode(ui, win);
            }
            return true;
        }

        /* Inline Scrobbler Name/URL editor (in both History view and Scrobbling modal) */
        mzt_history_pane *history = mzt_ui_active_history_pane(ui);
        if ((!contained || ui->active_modal == MZT_MODAL_SCROBBLING) &&
            history != NULL && history->inline_row >= 0 && history->inline_input.focused) {
            if (key == SDLK_ESCAPE) {
                mzt_ui_cancel_scrob_inline(ui, win);
                return true;
            }
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                mzt_ui_commit_scrob_inline(ui, ipc, win);
                return true;
            }
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui,
                                                   history->inline_field == 0 ? STYLE_SMALL_BOLD : STYLE_SMALL);
            float vw_in = history->inline_box.width > 1.0f ? history->inline_box.width : 160.0f;
            bool changed = false;
            (void)p6_text_input_handle_key(&history->inline_input, key, mod,
                                           (uint64_t)mzt_now_ms(), vw_in, &geom, &changed);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }
        if ((!contained || ui->active_modal == MZT_MODAL_SCROBBLING) && history != NULL) {
            if (history->thresh_drag_armed && key == SDLK_ESCAPE) {
                mzt_ui_cancel_scrob_threshold_drag(ui, win);
                return true;
            }
            if (history->thresh_field != MZT_THRESH_NONE && history->thresh_input.focused) {
                return mzt_ui_handle_scrob_threshold_key(ui, ipc, win, key, mod);
            }
        }

        if (ui->active_modal == MZT_MODAL_CONFIRM_FORGET) {
            if (key == SDLK_ESCAPE) mzt_ui_finish_history_forget(ui, ipc, false);
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) mzt_ui_finish_history_forget(ui, ipc, true);
            return true;
        }

        /* Escape closes local modals or any floating popup / dropdown */
        if (key == SDLK_ESCAPE && mzt_has_any_overlay(ui)) {
            mzt_close_all_popups(ui);
            mzt_sync_text_input_mode(ui, win);
            return true;
        }

        if (!ui->hist_dest_popover_open &&
            (ui->active_modal == MZT_MODAL_SCROBBLING || (!ui->player_focus && !mzt_has_any_overlay(ui) && !ui->psb_input.focused)) &&
            mzt_ui_handle_history_selection_key(ui, ipc, key, mod)) return true;
        if (contained) return true;

        if ((key == SDLK_LEFT || key == SDLK_RIGHT) && mzt_kb_norm_mod(key, mod) == SDL_KMOD_ALT) {
            bool forward = key == SDLK_RIGHT;
            if (ui->view == MZT_VIEW_EXTENSIONS) {
                if (!ev->key.repeat) mzt_ext_visit_step(ui, ipc, st, forward);
                return true;
            }
            if (ui->view == MZT_VIEW_FILES) {
                if (!ev->key.repeat) files_navigate_history(ui, st, forward);
                return true;
            }
        }
        if (ui->view == MZT_VIEW_FILES && !ui->psb_input.focused) {
            if (key == SDLK_UP && mzt_kb_norm_mod(key, mod) == SDL_KMOD_ALT) {
                if (!ev->key.repeat) files_navigate_up(ui, st);
                return true;
            }
            if (key == SDLK_L && mzt_kb_norm_mod(key, mod) == SDL_KMOD_CTRL) {
                files_text_start(ui, win, true);
                return true;
            }
        }

        if (ui->lib_active_filter_panel >= 0 && ui->lib_active_filter_panel <= 2) {
            int fp = ui->lib_active_filter_panel;
            p6_text_input *ti = lib_filter_input_at(ui, fp);
            if (key == SDLK_ESCAPE) {
                if (ti != NULL && ti->preedit_len > 0U) {
                    p6_text_input_clear_preedit(ti);
                } else if (ti != NULL && ti->len > 0U) {
                    (void)p6_text_input_clear(ti);
                    ui->lib_filter_dirty = true;
                    ui->lib_filter_dirty_ms = 0.0;
                    ui->cat_cache_valid = false;
                    if (fp == 0) ui->facet_scroll_y = 0.0;
                    else if (fp == 1) ui->album_scroll_y = 0.0;
                    else ui->library_scroll_y = 0.0;
                } else {
                    set_lib_filter_focus(ui, -1, win);
                }
                return true;
            }
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                ui->lib_filter_dirty_ms = 0.0;
                set_lib_filter_focus(ui, -1, win);
                return true;
            }
            if (ctrl && key == SDLK_F && ti != NULL) {
                p6_text_input_select_all(ti);
                return true;
            }
            if (ti != NULL) {
                mzt_text_geom_ctx gctx;
                p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_CAPTION);
                float vw_in = ui->last_filter_text_box[fp].width > 1.0f ? ui->last_filter_text_box[fp].width : 160.0f;
                bool changed = false;
                if (p6_text_input_handle_key(ti, key, mod, (uint64_t)mzt_now_ms(), vw_in, &geom, &changed)) {
                    if (changed) {
                        ui->lib_filter_dirty = true;
                        ui->lib_filter_dirty_ms = mzt_now_ms();
                        ui->cat_cache_valid = false;
                        if (fp == 0) ui->facet_scroll_y = 0.0;
                        else if (fp == 1) ui->album_scroll_y = 0.0;
                        else ui->library_scroll_y = 0.0;
                    }
                    mzt_sync_text_input_mode(ui, win);
                    return true;
                }
            }
            return false;
        }

        if (ui->view == MZT_VIEW_EXTENSIONS && key == SDLK_ESCAPE && mzt_kb_norm_mod(key, mod) == SDL_KMOD_NONE) {
            if (ev->key.repeat) return true;
            if (!ui->ext_search_input.focused) {
                if (ui->ext_search_open && p6_text_input_text(&ui->ext_search_input)[0] == '\0') {
                    ui->ext_search_open = false;
                    mzt_ext_search_sync_target(ui, false, mzt_now_ms());
                    return true;
                }
                mzt_ext_visit_step(ui, ipc, st, false);
                return true;
            }
        }
        if (ui->ext_search_input.focused) {
            if (key == SDLK_ESCAPE) {
                if (ui->ext_search_input.preedit_len > 0U) {
                    p6_text_input_clear_preedit(&ui->ext_search_input);
                } else {
                    if (ui->ext_search_input.len > 0U) {
                        (void)p6_text_input_clear(&ui->ext_search_input);
                    }
                    ui->ext_search_open = false;
                    set_ext_search_focus(ui, false, win);
                }
                return true;
            }
            if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                const char *q = p6_text_input_text(&ui->ext_search_input);
                mzt_ext_visit_search(ui, ipc, st, q);
                if (q[0] == '\0') ui->ext_search_open = false;
                set_ext_search_focus(ui, false, win);
                return true;
            }
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            float vw_in = ui->last_ext_search_text_box.width > 1.0f ? ui->last_ext_search_text_box.width : 200.0f;
            bool changed = false;
            if (p6_text_input_handle_key(&ui->ext_search_input, key, mod,
                                         (uint64_t)mzt_now_ms(), vw_in, &geom, &changed)) {
                mzt_sync_text_input_mode(ui, win);
                return true;
            }
            return false;
        }

        if (ui->view == MZT_VIEW_SEARCH && ev->key.repeat &&
            (key == SDLK_RETURN || key == SDLK_KP_ENTER)) return true;
        if (ui->view == MZT_VIEW_SEARCH && ui->search_input.focused) {
            if (ctrl && (mod & SDL_KMOD_ALT)) return true;
            if (handle_search_view_nav_key(ui, key, mod, ipc, win)) return true;
            mzt_text_geom_ctx gctx;
            p6_text_geom geom = mzt_make_text_geom(&gctx, ui, STYLE_SMALL);
            float vw_in = ui->last_search_text_box.width > 1.0f ? ui->last_search_text_box.width : 360.0f;
            bool changed = false;
            if (p6_text_input_handle_key(&ui->search_input, key, mod,
                                         (uint64_t)mzt_now_ms(), vw_in, &geom, &changed)) {
                if (changed) {
                    mzt_sel_clear(ui);
                    ui->search_scroll_y = 0.0;
                    ui->live_search_dirty = true;
                    ui->live_search_dirty_ms = mzt_now_ms();
                }
                mzt_sync_text_input_mode(ui, win);
                return true;
            }
            return false;
        }

        if (ui->view == MZT_VIEW_SEARCH && handle_search_view_nav_key(ui, key, mod, ipc, win)) {
            return true;
        }

        /* Resolve effective bindings and retired preset keys before workspace defaults. */
        if (!ui->player_focus && !mzt_has_any_overlay(ui)) {
            double now_kb = mzt_now_ms();
            /* Complete an accepted navigation prefix before probing a different scope. */
            const char *nav = mzt_kb_finish_navigation_chord(&ui->kb, key, mod, now_kb);
            if (nav != NULL) {
                (void)dispatch_scope_navigation(ui, nav, ipc, st, win);
                return true;
            }
            if (ui->view == MZT_VIEW_LIBRARY) {
                mzt_kb_match_result mr = mzt_kb_match(&ui->kb, MZT_KB_SCOPE_LIBRARY, key, mod, now_kb);
                if (mr.consumed) {
                    if (mr.action_id && mzt_rs_queue_focused(ui) && (mod & SDL_KMOD_ALT) &&
                        (key == SDLK_RETURN || key == SDLK_KP_ENTER) && strcmp(mr.action_id, "play_now") == 0 &&
                        !mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_LIBRARY, "play_now"))
                        return rs_queue_handle_key(ui, key, mod, ipc, win);
                    if (mr.action_id != NULL) (void)dispatch_scope_library(ui, mr.action_id, ipc, st, win);
                    return true;
                }
                if (mzt_rs_queue_focused(ui)) {
                    mzt_kb_match_result edit = mzt_kb_match(&ui->kb, MZT_KB_SCOPE_QUEUE, key, mod, now_kb);
                    if (edit.action_id && strcmp(edit.action_id, "remove_selected") == 0 &&
                        (key == SDLK_DELETE || key == SDLK_BACKSPACE ||
                         mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, edit.action_id))) {
                        rs_queue_end_drag(ui);
                        rs_queue_start_action(ui, ipc, win, CTX_Q_REMOVE, -1, -1);
                        return true;
                    }
                    if (edit.action_id && (strcmp(edit.action_id, "undo_edit") == 0 ||
                                           strcmp(edit.action_id, "redo_edit") == 0) &&
                        (key == SDLK_Z || mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, edit.action_id)))
                        return dispatch_scope_queue(ui, edit.action_id, ipc, st, win);
                }
            } else if (ui->view == MZT_VIEW_QUEUE) {
                mzt_kb_match_result mr = mzt_kb_match(&ui->kb, MZT_KB_SCOPE_QUEUE, key, mod, now_kb);
                if (mr.consumed) {
                    if (mr.action_id != NULL) (void)dispatch_scope_queue(ui, mr.action_id, ipc, st, win);
                    return true;
                }
            } else if (ui->view == MZT_VIEW_FILES) {
                mzt_kb_match_result mr = mzt_kb_match(&ui->kb, MZT_KB_SCOPE_EXPLORER, key, mod, now_kb);
                const bool plain = mzt_kb_norm_mod(key, mod) == SDL_KMOD_NONE;
                const bool covers = ui->layout.files_layout == MZT_FILES_LAYOUT_COVERS;
                const bool canvas = ui->layout.files_layout != MZT_FILES_LAYOUT_PLACES;
                if (mr.consumed) {
                    const char *act = mr.action_id;
                    if (act == NULL || (ev->key.repeat && !strcmp(act, "show_in_file_manager"))) return true;
                    bool in = strcmp(act, "navigate_in") == 0;
                    if (plain && key == SDLK_SLASH && strcmp(act, "find_file") == 0) {
                        files_text_start(ui, win, false);
                        return true;
                    }
                    if (plain && covers && ((key == SDLK_RIGHT && in) ||
                                            (key == SDLK_LEFT && strcmp(act, "navigate_up") == 0))) {
                        files_tile_step(ui, in ? 1 : -1, 0);
                        return true;
                    }
                    if (plain && key == SDLK_RIGHT && in && canvas) {
                        int row = ui->focused_row >= 0 ? ui->focused_row : ui->selected_row;
                        if (row < 0 || row >= ui->files_entry_count || !ui->files_entries[row].is_dir) return true;
                    }
                    if (canvas) ui->files_x.reveal_focus = true;
                    (void)dispatch_scope_explorer(ui, act, ipc, st, win);
                    return true;
                }
                if (plain && (key == SDLK_UP || key == SDLK_DOWN)) {
                    int down = key == SDLK_DOWN ? 1 : -1;
                    if (covers) files_tile_step(ui, 0, down);
                    else step_table_selection(ui, ipc, down, false);
                    if (canvas) ui->files_x.reveal_focus = true;
                    return true;
                }
                if ((mod & SDL_KMOD_ALT) != 0 && key == SDLK_N) {
                    if (ui->psb_open) mzt_psb_step_match(ui, st, +1);
                    return true;
                }
                if ((mod & SDL_KMOD_ALT) != 0 && key == SDLK_P) {
                    if (ui->psb_open) mzt_psb_step_match(ui, st, -1);
                    return true;
                }
                if (key == SDLK_QUESTION || (shift && key == SDLK_SLASH)) {
                    ui->kb.explorer_show_hints = !ui->kb.explorer_show_hints;
                    mzt_ui_save_keybinds(ui);
                    return true;
                }
            } else if (ui->view == MZT_VIEW_PLAYLISTS) {
                if (dispatch_playlists_key(ui, key, mod, ipc, st, win)) {
                    return true;
                }
            }
        }

        /* Navigation bindings remain available while the player has focus. */
        if (!mzt_has_any_overlay(ui)) {
            /* A retired Queue O remains retired after the navigation preset changes. */
            if (ui->view == MZT_VIEW_QUEUE && key == SDLK_O && mzt_kb_norm_mod(key, mod) == SDL_KMOD_NONE &&
                mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_QUEUE, "jump_playing") &&
                !mzt_kb_action_is_customized(&ui->kb, MZT_KB_SCOPE_NAVIGATION, "locate_playing")) return true;

            mzt_kb_match_result nmr = mzt_kb_match(&ui->kb, MZT_KB_SCOPE_NAVIGATION, key, mod, mzt_now_ms());
            if (nmr.consumed) {
                if (nmr.action_id != NULL) (void)dispatch_scope_navigation(ui, nmr.action_id, ipc, st, win);
                return true;
            }
        }

        if (!ui->player_focus && !mzt_has_any_overlay(ui) && (key == SDLK_RETURN || key == SDLK_KP_ENTER) &&
            mzt_kb_norm_mod(key, mod) == SDL_KMOD_CTRL &&
            ((ui->view == MZT_VIEW_QUEUE && ui->last_queue_load_more_box.height > 0) ||
             (mzt_rs_queue_focused(ui) && ui->last_rs_load_more_box.height > 0))) {
            if (!ev->key.repeat) queue_intent(ui, ipc, mzt_rs_queue_focused(ui), USH_PAGING_MANUAL, 0.0);
            return true;
        }
        if (!ui->player_focus && rs_queue_handle_key(ui, key, mod, ipc, win)) return true;

        if ((mod & SDL_KMOD_ALT) != 0 && (key == SDLK_RETURN || key == SDLK_KP_ENTER) &&
            !mzt_has_any_overlay(ui)) {
            open_selected_properties(ui, st, ipc, win);
            return true;
        }
        if (ctrl && shift && key == SDLK_F && !mzt_has_any_overlay(ui)) {
            mzt_dialogs_open(ui, MZT_DLG_SEMANTIC_SEARCH, ipc, win);
            return true;
        }
        if (!mzt_has_any_overlay(ui)) {
            const char *kb_act = mzt_dialogs_match_keybinding(ui, key, mod);
            if (kb_act != NULL) {
                if (strcmp(kb_act, "track.properties") == 0) {
                    if (mzt_rs_queue_focused(ui)) {
                        rs_queue_start_action(ui, ipc, win, CTX_TRACK_PROPERTIES, rs_queue_focus_row(ui), -1);
                        return true;
                    }
                    open_selected_properties(ui, st, ipc, win);
                    return true;
                }
                if (strcmp(kb_act, "search.semantic") == 0) {
                    mzt_dialogs_open(ui, MZT_DLG_SEMANTIC_SEARCH, ipc, win);
                    return true;
                }
                if (strcmp(kb_act, "library.scan") == 0) {
                    return mzt_ui_execute_menu_action(ui, MZT_ACT_LIB_SCAN, ipc, win);
                }
            }
        }


        if (ui->view == MZT_VIEW_EXTENSIONS && !ui->player_focus && !mzt_has_any_overlay(ui) &&
            (key == SDLK_RETURN || key == SDLK_KP_ENTER) && mzt_kb_norm_mod(key, mod) == SDL_KMOD_CTRL) {
            int section = ui->ext_sel_section;
            if (section < 0 || !st || (size_t)section >= st->ext_section_count ||
                !st->ext_sections[section].has_more) section = -1;
            if (!ev->key.repeat) mzt_ext_page_input(ui, ipc, section, 0.0, true);
            return true;
        }

        if (!ui->player_focus && ctrl && !shift && key == SDLK_A && !mzt_has_any_overlay(ui)) {
            if (ui->view == MZT_VIEW_EXTENSIONS) {
                size_t total = (st != NULL && st->ext_item_count > 0U)
                    ? st->ext_item_count : (size_t)(ui->ext_vis_order_count > 0 ? ui->ext_vis_order_count : 0);
                if (st != NULL && st->ext_section_count > 1U && ui->ext_sel_section >= 0 &&
                    (size_t)ui->ext_sel_section < st->ext_section_count &&
                    st->ext_sections[ui->ext_sel_section].row_count > 0) {
                    const mzt_ext_section *sec = &st->ext_sections[ui->ext_sel_section];
                    mzt_ext_sel_select_rows(ui, sec->row_indices, (size_t)sec->row_count, total);
                    return true;
                }
                if (ui->ext_vis_order_count > 0) {
                    mzt_ext_sel_select_rows(ui, ui->ext_vis_order, (size_t)ui->ext_vis_order_count, total);
                    return true;
                }
            } else if (ui->last_table_total_rows > 0) {
                mzt_sel_select_all(ui, ui->last_table_total_rows);
                return true;
            }
        }

        if (key == SDLK_TAB && !(mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) &&
            !ui->seek_dragging && !mzt_ui_has_focused_text_input(ui))
            return step_player(ui, st, shift);
        if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && mzt_kb_norm_mod(key, mod) == SDL_KMOD_NONE) {
            if (ui->view == MZT_VIEW_EXTENSIONS && !mzt_has_any_overlay(ui)) {
                int frow = mzt_ext_sel_focus(ui);
                if (frow < 0 && ui->ext_vis_order_count > 0) frow = ui->ext_vis_order[0];
                if (frow >= 0) {
                    if (!ev->key.repeat) ext_activate_item(ui, ipc, st, frow);
                    return true;
                }
            }
            int row = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
            if (ui->view == MZT_VIEW_FILES && ui->selected_row < 0) return true;
            if (row < 0 && ui->last_table_total_rows > 0) row = 0;
            if (row >= 0 && play_row_in_active_view(ui, ipc, row)) return true;
        }

        if (key == SDLK_F && mzt_kb_norm_mod(key, mod) == SDL_KMOD_CTRL) {
            if (ui->view == MZT_VIEW_EXTENSIONS) {
                set_ext_search_focus(ui, true, win);
                p6_text_input_select_all(&ui->ext_search_input);
                return true;
            }
            mzt_psb_target pt = panel_search_target_for_view(ui);
            if (pt != MZT_PSB_NONE) {
                mzt_psb_open(ui, pt, win);
                return true;
            }
            mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
            set_search_focus(ui, true, win);
            p6_text_input_select_all(&ui->search_input);
            return true;
        }
        if (key == SDLK_SLASH && !ctrl && !shift && !(mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) {
            if (ui->view == MZT_VIEW_EXTENSIONS) {
                set_ext_search_focus(ui, true, win);
                return true;
            }
            mzt_psb_target pt = panel_search_target_for_view(ui);
            if (pt != MZT_PSB_NONE) {
                mzt_psb_open(ui, pt, win);
                return true;
            }
            mzt_ui_set_view(ui, MZT_VIEW_SEARCH);
            set_search_focus(ui, true, win);
            return true;
        }
        if (key == SDLK_F5) {
            return mzt_ui_execute_menu_action(ui, MZT_ACT_LIB_SCAN, ipc, win);
        }
        if (key == SDLK_SPACE && mzt_kb_norm_mod(key, mod) == SDL_KMOD_NONE) { mzt_ipc_play_pause(ipc); return true; }
        if (key == SDLK_LEFTBRACKET) { mzt_ipc_prev(ipc); return true; }
        if (key == SDLK_RIGHTBRACKET) { mzt_ipc_next(ipc); return true; }
        if (key == SDLK_R && mzt_kb_norm_mod(key, mod) == SDL_KMOD_NONE) { cycle_repeat(ui, ipc, false); return true; }
        if (key == SDLK_S && mzt_kb_norm_mod(key, mod) == SDL_KMOD_NONE) {
            if (!ui->player_focus && ui->view == MZT_VIEW_PLAYLISTS && ui->playlist_items_focused && !ui->selected_is_snapshot) {
                if (!mzt_has_any_overlay(ui) && !ev->key.repeat) cycle_playlist_sort(ui, ipc, st);
            } else {
                cycle_shuffle(ui, ipc, false);
            }
            return true;
        }
        SDL_Keymod chord = mzt_kb_norm_mod(key, mod);
        if (key == SDLK_F10 && chord == SDL_KMOD_NONE) {
            if (!ev->key.repeat) open_keyboard_menu(ui, ipc, win);
            return true;
        }
        if ((key == SDLK_F10 && chord == SDL_KMOD_SHIFT) ||
            ((key == SDLK_APPLICATION || key == SDLK_MENU) && chord == SDL_KMOD_NONE)) {
            if (!ev->key.repeat && open_keyboard_context(ui, ipc, win)) {
                navigate_menu(ui, ui->heart_menu_open ? MZT_OVERLAY_HEART : MZT_OVERLAY_CONTEXT,
                              (ush_key_event){.key=USH_KEY_HOME}, ipc, win);
            }
            return true;
        }
        if (ui->player_focus) return true;
        if (key == SDLK_DOWN && chord == SDL_KMOD_ALT) {
            gishur_box anchor;
            if (ui->view == MZT_VIEW_FILES && mzt_ui_find_node_box(ui, ID_FILES_BODY, &anchor)) {
                toggle_files_roots(ui, ipc);
                navigate_menu(ui, MZT_OVERLAY_FILES_ROOT, (ush_key_event){.key=USH_KEY_HOME}, ipc, win);
                return true;
            }
            if (ui->view == MZT_VIEW_EXTENSIONS &&
                mzt_ui_find_node_box(ui, ID_NAV_TAB_BASE + MZT_VIEW_EXTENSIONS, &anchor)) {
                mzt_ext_drop_clear(ui);
                ui->ext_dropdown_open = true;
                return true;
            }
        }

        if (ui->view == MZT_VIEW_EXTENSIONS && !mzt_has_any_overlay(ui) &&
            (key == SDLK_LEFT || key == SDLK_RIGHT) && (chord == SDL_KMOD_NONE || chord == SDL_KMOD_SHIFT) &&
            ext_move_in_shelf(ui, ipc, st, key == SDLK_RIGHT ? 1 : -1, shift)) return true;

        if ((key == SDLK_UP || key == SDLK_DOWN || key == SDLK_PAGEUP ||
             key == SDLK_PAGEDOWN || (!ctrl && key == SDLK_HOME) || (!ctrl && key == SDLK_END)) &&
            ui->view == MZT_VIEW_EXTENSIONS && !mzt_has_any_overlay(ui) &&
            ui->ext_vis_order_count > 0) {
            int n = ui->ext_vis_order_count;
            int cur_row = mzt_ext_sel_focus(ui);
            int cur_pos = -1;
            for (int i = 0; i < n; ++i) {
                if (ui->ext_vis_order[i] == cur_row) { cur_pos = i; break; }
            }
            int next_pos = cur_pos;
            if (key == SDLK_DOWN) next_pos = (cur_pos < 0) ? 0 : (cur_pos + 1);
            else if (key == SDLK_UP) next_pos = (cur_pos < 0) ? 0 : (cur_pos - 1);
            else if (key == SDLK_PAGEDOWN) next_pos = ext_page_position(ui, cur_pos, 1);
            else if (key == SDLK_PAGEUP) next_pos = ext_page_position(ui, cur_pos, -1);
            else if (key == SDLK_HOME) next_pos = 0;
            else if (key == SDLK_END) next_pos = n - 1;
            if (next_pos < 0) next_pos = 0;
            if (next_pos >= n) next_pos = n - 1;
            int next_row = ui->ext_vis_order[next_pos];
            ui->ext_sel_section = -1;
            if (st && st->ext_section_count > 1U) {
                for (size_t s = 0; s < st->ext_section_count && ui->ext_sel_section < 0; ++s) {
                    const mzt_ext_section *sec = &st->ext_sections[s];
                    for (int j = 0; j < sec->row_count; ++j) {
                        if (sec->row_indices[j] != next_row) continue;
                        ui->ext_sel_section = (int)s;
                        break;
                    }
                }
            }
            size_t total = (st != NULL && st->ext_item_count > 0U) ? st->ext_item_count : (size_t)n;
            if (shift) {
                int anchor = mzt_ext_sel_anchor(ui);
                if (anchor < 0) anchor = (cur_row >= 0) ? cur_row : ui->ext_vis_order[0];
                mzt_ext_sel_range_visual(ui, anchor, next_row, total, false);
            } else {
                mzt_ext_sel_set_single(ui, next_row, total);
            }
            ext_ensure_vis_pos_visible(ui, next_pos);
            bool forward = key == SDLK_DOWN || key == SDLK_PAGEDOWN || key == SDLK_END;
            if (key == SDLK_END) ui->ext_scroll_y = ui->last_ext_real_max_scroll;
            mzt_ext_page_input(ui, ipc, -1, forward ? 1.0 : -1.0, false);
            return true;
        }
        if (ui->view == MZT_VIEW_EXTENSIONS && !mzt_has_any_overlay(ui) && !ctrl &&
            (key == SDLK_DOWN || key == SDLK_UP || key == SDLK_END || key == SDLK_HOME)) {
            bool forward = key == SDLK_DOWN || key == SDLK_END;
            mzt_ext_page_input(ui, ipc, -1, forward ? 1.0 : -1.0, false);
            return true;
        }
        if (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN) {
            int direction = key == SDLK_PAGEDOWN ? 1 : -1;
            if (ui->view == MZT_VIEW_LIBRARY) move_library_selection(ui, ipc, direction, true, shift);
            else if (ui->view == MZT_VIEW_QUEUE || ui->view == MZT_VIEW_PLAYLISTS || ui->view == MZT_VIEW_FILES)
                page_table(ui, ipc, direction, shift);
            else if (ui->view == MZT_VIEW_EXTENSIONS) {
                double next = ui->ext_scroll_y + (double)direction * ui->ext_last_vp_h;
                ui->ext_scroll_y = fmin(ui->last_ext_max_scroll, fmax(0.0, next));
                mzt_smooth_cancel(&ui->ext_smooth);
                mzt_ext_page_input(ui, ipc, -1, direction, false);
            } else scroll_by_rows(ui, ipc, direction * table_page_step(ui));
            return true;
        }
        if ((key == SDLK_UP || key == SDLK_DOWN || (!ctrl && key == SDLK_HOME) || (!ctrl && key == SDLK_END)) &&
            ui->last_table_total_rows > 0 &&
            (ui->view == MZT_VIEW_LIBRARY || ui->view == MZT_VIEW_QUEUE ||
             ui->view == MZT_VIEW_PLAYLISTS || ui->view == MZT_VIEW_HISTORY ||
             ui->view == MZT_VIEW_FILES)) {
            int total = ui->last_table_total_rows;
            int cur = (ui->focused_row >= 0) ? ui->focused_row : ui->selected_row;
            int next = cur;
            if (key == SDLK_DOWN) next = (cur < 0) ? 0 : (cur + 1);
            else if (key == SDLK_UP) next = (cur < 0) ? 0 : (cur - 1);
            else if (key == SDLK_HOME) next = 0;
            else if (key == SDLK_END) next = total - 1;
            if (next < 0) next = 0;
            if (next >= total) next = total - 1;
            if (shift) {
                int anchor = (ui->selection_anchor_row >= 0) ? ui->selection_anchor_row : (cur >= 0 ? cur : 0);
                mzt_sel_set_range(ui, anchor, next);
            } else {
                mzt_sel_set_single(ui, next);
            }
            table_ensure_row_visible(ui, ipc, next);
            if (ui->view == MZT_VIEW_QUEUE) {
                bool forward = key == SDLK_DOWN || key == SDLK_END;
                if (forward && next == total - 1) ui->queue_scroll_y = ui->last_list_real_max_scroll;
                queue_motion(ui, ipc, false, forward ? 1 : -1, 0.0);
            }
            return true;
        }
        if (key == SDLK_UP) { scroll_by_rows(ui, ipc, -1.0); return true; }
        if (key == SDLK_DOWN) { scroll_by_rows(ui, ipc, 1.0); return true; }
        return false;
    }

    default:
        return false;
    }
}

/* Follow the focus changed by dispatch, including remapped navigation. A
 * playback shortcut or a selection restored from disk cannot start a run. */
static int keyboard_row(const mzt_ui *ui) {
    if (ui->view == MZT_VIEW_EXTENSIONS) return mzt_ext_sel_focus(ui);
    if (ui->view == MZT_VIEW_HISTORY) {
        size_t row;
        return ush_selection_focus(ui->history_view.selection, &row) ? (int)row : -1;
    }
    if (ui->view == MZT_VIEW_LIBRARY) {
        if (ui->lib_focus_panel == MZT_LP_QUEUE) return rs_queue_focus_row(ui);
        if (ui->lib_focus_panel == MZT_LP_ALBUMS) return ui->album_cursor_idx;
    }
    return ui->focused_row;
}

bool mzt_ui_handle_event(mzt_ui *ui, const SDL_Event *ev, mzt_ipc *ipc, SDL_Window *win) {
    if (ui == NULL || ev == NULL || ipc == NULL) return false;
    if (ui->tray_prompt_until) {
        if (ev->type == SDL_EVENT_MOUSE_MOTION) {
            ui->mouse_x = ev->motion.x;
            ui->mouse_y = ev->motion.y;
        } else if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN && ev->button.button == SDL_BUTTON_LEFT) {
            if (mzt_point_in_popup(ev->button.x, ev->button.y, &ui->tray_hide)) {
                ui->requested_tray_action = MZT_TRAY_ACT_HIDE;
            } else if (mzt_point_in_popup(ev->button.x, ev->button.y, &ui->tray_quit)) {
                ui->requested_tray_action = MZT_TRAY_ACT_QUIT;
            }
        } else if (ev->type == SDL_EVENT_KEY_DOWN && !ev->key.repeat) {
            SDL_Keycode key = ev->key.key;
            if (key == SDLK_ESCAPE) {
                ui->tray_prompt_until = 0;
            } else if (key == SDLK_TAB || key == SDLK_LEFT || key == SDLK_RIGHT) {
                ui->tray_quit_selected = !ui->tray_quit_selected;
            } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_SPACE) {
                ui->requested_tray_action = ui->tray_quit_selected ? MZT_TRAY_ACT_QUIT : MZT_TRAY_ACT_HIDE;
            }
        }
        return true;
    }
    ui->files_ipc = ipc;
    mzt_playlist_sync_marks(ui, mzt_ipc_get_state(ipc));
    /* A button can disappear or open a dialog on activation. Held Enter
     * and Space must not activate the next recipient of keyboard focus. */
    if (ui->player_activation && (ev->type == SDL_EVENT_KEY_UP || ev->type == SDL_EVENT_KEY_DOWN) &&
        ev->key.key == ui->player_activation) {
        if (ev->type == SDL_EVENT_KEY_DOWN && ev->key.repeat) return true;
        ui->player_activation = 0;
    }
    bool hover_redraw = false;
    mzt_marquees *m = &ui->marquees;
    switch (ev->type) {
    case SDL_EVENT_MOUSE_MOTION:
        m->pointer = ev->motion.which != SDL_TOUCH_MOUSEID && ev->motion.state == 0;
        if (m->touch_down && (fabsf(ev->motion.x - m->touch_x) > 6 || fabsf(ev->motion.y - m->touch_y) > 6))
            m->touch_down = false;
        if (ev->motion.x != ui->mouse_x || ev->motion.y != ui->mouse_y) {
            hover_redraw = mzt_hover_clear(ui);
            if (m->pointer) {
                ui->hover_deadline_ms = mzt_now_ms() + 450.0;
                hover_redraw = true;
            }
        }
        if (ev->motion.which == SDL_TOUCH_MOUSEID || ev->motion.state != 0U) {
            mzt_prefetch_cancel_hover(ui);
        } else {
            mzt_prefetch_update_hover(ui, mzt_ipc_get_state(ipc), ev->motion.x, ev->motion.y, mzt_now_ms());
        }
        break;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_MOTION:
    case SDL_EVENT_FINGER_UP:
        mzt_prefetch_cancel_hover(ui);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (!mzt_has_any_overlay(ui)) ui->player_focus = 0;
        ush_focus_modality_on_pointer(&m->focus);
        m->pointer = m->tapped = false;
        m->tap_id = 0;
        m->touch_down = ev->button.which == SDL_TOUCH_MOUSEID && ev->button.button == SDL_BUTTON_LEFT &&
                        !mzt_has_any_overlay(ui);
        m->touch_x = ev->button.x;
        m->touch_y = ev->button.y;
        hover_redraw = mzt_hover_clear(ui) || m->count != 0;
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (ui->album_sb.dragging || ui->list_sb.dragging || ui->ext_sb.dragging || ui->rs_queue_sb.dragging) {
            mzt_ui_note_scroll_settled(ui, mzt_now_ms());
        }
        m->tapped = m->touch_down && ev->button.which == SDL_TOUCH_MOUSEID &&
                    fabsf(ev->button.x - m->touch_x) <= 6 && fabsf(ev->button.y - m->touch_y) <= 6 &&
                    !mzt_has_any_overlay(ui);
        m->touch_down = false;
        hover_redraw = m->tapped;
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        hover_redraw = mzt_hover_clear(ui) || m->pointer;
        m->pointer = false;
        mzt_prefetch_cancel_hover(ui);
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        mzt_ui_set_window_focused(ui, true);
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        mzt_ui_set_window_focused(ui, false);
        ui->pl_sb_press_row = -1;
        ui->menu_opener_keyboard = false;
        ui->player_focus = 0;
        m->focus = (ush_focus_modality){0};
        m->pointer = m->touch_down = m->tapped = false;
        m->tap_id = 0;
        hover_redraw = mzt_hover_clear(ui) || m->count != 0;
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        m->touch_down = false;
        hover_redraw = mzt_hover_clear(ui);
        ui->last_wheel_ms = mzt_now_ms();
        mzt_prefetch_cancel_hover(ui);
        mzt_ui_note_scroll_input(ui, ev->wheel.y < 0.0f ? 1.0 : (ev->wheel.y > 0.0f ? -1.0 : 0.0), mzt_now_ms());
        break;
    case SDL_EVENT_KEY_DOWN:
        m->touch_down = false;
        hover_redraw = mzt_hover_clear(ui);
        if (!mzt_ui_has_focused_text_input(ui)) {
            SDL_Keycode sk = ev->key.key;
            if (sk == SDLK_PAGEDOWN || sk == SDLK_DOWN || sk == SDLK_END) {
                mzt_ui_note_scroll_input(ui, 1.0, mzt_now_ms());
            } else if (sk == SDLK_PAGEUP || sk == SDLK_UP || sk == SDLK_HOME) {
                mzt_ui_note_scroll_input(ui, -1.0, mzt_now_ms());
            }
        }
        break;
    case SDL_EVENT_KEY_UP:
        if (ev->key.key == SDLK_PAGEDOWN || ev->key.key == SDLK_PAGEUP) {
            mzt_ui_note_scroll_settled(ui, mzt_now_ms());
        }
        break;
    default: break;
    }
    uint64_t overlay = mzt_sync_overlays(ui, win);
    if ((ev->type == SDL_EVENT_MOUSE_MOTION &&
         (ev->motion.x != ui->mouse_x || ev->motion.y != ui->mouse_y)) ||
        ev->type == SDL_EVENT_MOUSE_WHEEL || ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        if (overlay == MZT_OVERLAY_CONTEXT) ui->context_keyboard = false;
        else ui->menu_cursor.owner = 0;
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) ui->menu_opener_keyboard = false;
    }
    if (ev->type == SDL_EVENT_MOUSE_MOTION && (ev->motion.state & ui->overlay_pressed) != 0U &&
        !mzt_has_any_overlay(ui)) {
        mzt_ui_cancel_modal_sb_drags(ui);
        return true;
    }
    if ((ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev->type == SDL_EVENT_MOUSE_BUTTON_UP) &&
        ev->button.button > 0U && ev->button.button <= SDL_BUTTON_X2) {
        SDL_MouseButtonFlags mask = SDL_BUTTON_MASK(ev->button.button);
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            if (mzt_has_any_overlay(ui)) ui->overlay_pressed |= mask;
            else ui->overlay_pressed &= ~mask;
        } else {
            bool pressed_in_overlay = (ui->overlay_pressed & mask) != 0U;
            ui->overlay_pressed &= ~mask;
            if (pressed_in_overlay && !mzt_has_any_overlay(ui)) return true;
        }
    }
    mzt_overlay_remember_focus(ui);
    const bool navigation = ev->type == SDL_EVENT_KEY_DOWN && !overlay && !mzt_ui_has_focused_text_input(ui);
    const int prior_row = navigation ? keyboard_row(ui) : -1;
    char prior_facet[sizeof(ui->selected_facet)];
    if (navigation) memcpy(prior_facet, ui->selected_facet, sizeof(prior_facet));
    const int prior_playlist = ui->pl_sb_focus_row;
    const bool prior_items = ui->playlist_items_focused;
    const mzt_view prior_view = ui->view;
    const mzt_lib_panel_id prior_panel = ui->lib_focus_panel;
    const bool pending_link = mzt_ipc_get_state(ipc)->ext_track_link_pending;
    const uint64_t prior_lookup = ui->locate_serial;
    bool handled = ((overlay == MZT_OVERLAY_SHEET_BASE + MZT_SHEET_SETTINGS ||
         (overlay == MZT_OVERLAY_MODAL_BASE + MZT_MODAL_SCROBBLING && ui->dlg.active == MZT_DLG_NONE) ||
         (ui->dlg.active != MZT_DLG_NONE && overlay == (uint64_t)(MZT_OVERLAY_DIALOG_BASE + ui->dlg.active) &&
          ui->hub.page != MZT_SETTINGS_SCROBBLING)) && mzt_settings_handle(ui, ev, ipc, win));
    if (!handled) handled = handle_event(ui, ev, ipc, win, overlay);
    mzt_playlist_sync_marks(ui, mzt_ipc_get_state(ipc));
    if (prior_view != ui->view || (navigation && prior_row != keyboard_row(ui)) ||
        (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN && handled)) {
        if (pending_link) mzt_ipc_cancel_track_link(ipc);
        if (prior_lookup == ui->locate_serial) ui->locate_serial = 0;
    }
    if (navigation && handled && ui->view == prior_view && !mzt_has_any_overlay(ui)) {
        bool playlist = ui->view == MZT_VIEW_PLAYLISTS &&
            (prior_playlist != ui->pl_sb_focus_row || prior_items != ui->playlist_items_focused);
        if (playlist || prior_row != keyboard_row(ui) || prior_panel != ui->lib_focus_panel ||
            strcmp(prior_facet, ui->selected_facet) != 0) {
            ush_focus_modality_on_key(&m->focus);
        }
    }
    uint64_t after = mzt_sync_overlays(ui, win);
    return handled || hover_redraw || overlay != after;
}
